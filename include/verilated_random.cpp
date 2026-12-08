// -*- mode: C++; c-file-style: "cc-mode" -*-
//*************************************************************************
//
// Code available from: https://verilator.org
//
// This program is free software; you can redistribute it and/or modify it
// under the terms of either the GNU Lesser General Public License Version 3
// or the Perl Artistic License Version 2.0.
// SPDX-FileCopyrightText: 2001-2026 Wilson Snyder
// SPDX-License-Identifier: LGPL-3.0-only OR Artistic-2.0
//
//=========================================================================
///
/// \file
/// \brief Verilated randomization implementation code
///
/// This file must be compiled and linked against all Verilated objects
/// that use randomization features.
///
/// See the internals documentation docs/internals.rst for details.
///
//=========================================================================

#include "verilated_random.h"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <queue>
#include <sstream>
#include <streambuf>
#include <tuple>

// Diversity (scalar rand vars): tie each free bit to a random target via a
//   boolean assumption literal, then force the bits with (check-sat-assuming).
//   If UNSAT, (get-unsat-assumptions) names the literals clashing with the
//   feasible hard+soft base; drop one per round and recheck until SAT, which
//   keeps the maximal set of bits compatible with the constraints. Only these
//   private literals are assumed (never user constraints), and assumptions are
//   ephemeral, so hard/soft/randc semantics are untouched and rounds need no
//   push/pop or re-asserting. The surviving assumptions steer each free bit
//   from the random target, spreading a wide range uniformly (fixing the
//   boundary bias under `value < (1<<N)`, issue #7563) while keeping run-to-run
//   diversity on tightly coupled bits. Array/queue rand vars skip pinning
//   (per-element ranges aren't power-of-2 boundaries) and use the XOR rounds.
#define _VL_SOLVER_HASH_LEN 1
#define _VL_SOLVER_HASH_LEN_TOTAL 4

// clang-format off
#if defined(__unix__) || defined(__unix) || (defined(__APPLE__) && defined(__MACH__))
# define _VL_SOLVER_PIPE_UNIX  // Allow pipe SMT solving.  Needs fork()
#elif defined(_WIN32) || defined(__MINGW32__)
# define _VL_SOLVER_PIPE_WIN  // Allow pipe SMT solving.  Uses CreateProcess
#endif

#ifdef _VL_SOLVER_PIPE_UNIX
# include <sys/wait.h>
# include <csignal>
# include <fcntl.h>
#endif

#ifdef _VL_SOLVER_PIPE_WIN
// <windows.h> comes from verilatedos.h, with WIN32_LEAN_AND_MEAN and NOMINMAX
# include <fcntl.h>  // _O_BINARY, _O_WRONLY, _O_RDONLY
# include <io.h>  // _open_osfhandle, read, write, close
# include <cstdlib>
# include <cstring>
#endif
// clang-format on

#ifdef _VL_SOLVER_PIPE_WIN
// Quote one argument of a command line, following the MSVCRT parsing rules:
// a backslash is special only before a quote, so double every run of
// backslashes preceding a quote; quote the whole argument if it is empty or
// contains whitespace
static std::string winQuoteArg(const char* const arg) {
    if (VL_UNLIKELY(!*arg)) return "\"\""s;
    if (!strpbrk(arg, " \t\"")) return std::string{arg};
    std::string quoted = "\"";
    unsigned backslashes = 0;
    for (const char* p = arg; *p; ++p) {
        if (*p == '\\') {
            ++backslashes;
        } else if (*p == '"') {
            quoted.append(2 * backslashes + 1, '\\');
            quoted += '"';
            backslashes = 0;
        } else {
            quoted.append(backslashes, '\\');
            quoted += *p;
            backslashes = 0;
        }
    }
    quoted.append(2 * backslashes, '\\');  // Before our closing quote
    quoted += '"';
    return quoted;
}
#endif

class VlRProcess final : private std::streambuf, public std::iostream {
    static constexpr int BUFFER_SIZE = 4096;
    const char* const* m_cmd = nullptr;  // fork() process argv
#ifdef _VL_SOLVER_PIPE_UNIX
    pid_t m_pid = 0;  // fork() process id
#elif defined(_VL_SOLVER_PIPE_WIN)
    HANDLE m_pid = nullptr;  // Child process handle
#else
    int m_pid = 0;  // fork() process id - always zero as disabled
#endif
    bool m_pidExited = true;  // If subprocess has exited and can be opened
    int m_pidStatus = 0;  // fork() process exit status, valid if m_pidExited
    int m_writeFd = -1;  // File descriptor TO subprocess
    int m_readFd = -1;  // File descriptor FROM subprocess
    char m_readBuf[BUFFER_SIZE];
    char m_writeBuf[BUFFER_SIZE];

    bool m_logTried = false;  // Log file name looked up, at the first start
    std::unique_ptr<std::ofstream> m_logfp;  // Log file stream
    uint64_t m_logLastTime = ~0ULL;  // Last timestamp for logfile

public:
    typedef std::streambuf::traits_type traits_type;

protected:
    int overflow(int c = traits_type::eof()) override {
        const char c2 = static_cast<char>(c);
        if (pbase() == pptr()) return 0;
        const size_t size = pptr() - pbase();
        log("  ", std::string(pbase(), size));
        const ssize_t n = ::write(m_writeFd, pbase(), size);
        if (VL_UNLIKELY(n == -1)) perror("write");
        if (n <= 0) {
            wait_report();
            return traits_type::eof();
        }
        if (n == size)
            setp(m_writeBuf, m_writeBuf + sizeof(m_writeBuf));
        else
            setp(m_writeBuf + n, m_writeBuf + sizeof(m_writeBuf));
        if (c != traits_type::eof()) sputc(c2);
        return 0;
    }
    int underflow() override {
        sync();
        const ssize_t n = ::read(m_readFd, m_readBuf, sizeof(m_readBuf));
        if (VL_UNLIKELY(n == -1)) perror("read");
        if (n <= 0) {
            wait_report();
            return traits_type::eof();
        }
        log("< ", std::string(m_readBuf, n));
        setg(m_readBuf, m_readBuf, m_readBuf + n);
        return traits_type::to_int_type(m_readBuf[0]);
    }
    int sync() override {
        overflow();
        return 0;
    }

public:
    explicit VlRProcess(const char* const* const cmd = nullptr)
        : std::streambuf{}
        , std::iostream{this}
        , m_cmd{cmd} {
        open(cmd);
    }

    // Kill and reap a solver that is still running, so no child is left behind
    void terminate() {
        if (!m_pidExited && m_pid) {
#ifdef _VL_SOLVER_PIPE_UNIX
            ::kill(m_pid, SIGKILL);
            waitpid(m_pid, &m_pidStatus, 0);
#elif defined(_VL_SOLVER_PIPE_WIN)
            TerminateProcess(m_pid, EXIT_FAILURE);
            WaitForSingleObject(m_pid, INFINITE);
            CloseHandle(m_pid);
#endif
        }
        m_pidExited = true;
        m_pid = 0;  // Reaped pid, or null HANDLE
        closeFds();
    }

    // Report the subprocess' nonzero exit status or signal, if any
    void reportFailure(const std::string& reason) const {
        std::stringstream msg;
        msg << "Subprocess command `" << m_cmd[0];
        for (const char* const* arg = m_cmd + 1; *arg; ++arg) msg << ' ' << *arg;
        msg << "' failed: " << reason;
        const std::string str = msg.str();
        VL_WARN_MT("", 0, "VlRProcess", str.c_str());
    }

    void wait_report() {
        if (m_pidExited) return;
        bool reaped = true;
#ifdef _VL_SOLVER_PIPE_UNIX
        const pid_t rc = waitpid(m_pid, &m_pidStatus, WNOHANG);
        if (rc != m_pid) m_pidStatus = 0;
        reaped = rc != 0;  // Zero means still running, so terminate() reaps it
        if (m_pidStatus) {
            std::string reason;
            if (WIFSIGNALED(m_pidStatus)) {
                reason = strsignal(WTERMSIG(m_pidStatus));
                if (WCOREDUMP(m_pidStatus)) reason += " (core dumped)";
            } else if (WIFEXITED(m_pidStatus)) {
                reason = "exit status "s + std::to_string(WEXITSTATUS(m_pidStatus));
            }
            reportFailure(reason);
        }
#elif defined(_VL_SOLVER_PIPE_WIN)
        if (m_pid) {
            if (WaitForSingleObject(m_pid, 0) == WAIT_OBJECT_0) {
                DWORD exitCode = 0;
                GetExitCodeProcess(m_pid, &exitCode);
                m_pidStatus = static_cast<int>(exitCode);
                if (m_pidStatus) reportFailure("exit status "s + std::to_string(m_pidStatus));
                CloseHandle(m_pid);
                m_pid = 0;
            } else {
                reaped = false;  // Still running, so terminate() reaps it
            }
        }
#endif
        if (reaped) {
            m_pidExited = true;
            m_pid = 0;
        }
        closeFds();
    }

    void closeFds() {
        if (m_writeFd != -1) {
            close(m_writeFd);
            m_writeFd = -1;
        }
        if (m_readFd != -1) {
            close(m_readFd);
            m_readFd = -1;
        }
    }

    bool open(const char* const* const cmd) {
        clear();
        setp(std::begin(m_writeBuf), std::end(m_writeBuf));
        setg(m_readBuf, m_readBuf, m_readBuf);
        if (VL_UNLIKELY(!cmd || !cmd[0])) return false;
        m_cmd = cmd;
        if (!m_logTried) {
            m_logTried = true;
            logOpen();
        }
#ifdef _VL_SOLVER_PIPE_UNIX
        int fd_stdin[2];  // Can't use std::array
        int fd_stdout[2];  // Can't use std::array
        constexpr int P_RD = 0;
        constexpr int P_WR = 1;

        if (VL_UNLIKELY(pipe(fd_stdin) != 0)) {
            perror("VlRProcess::open: pipe");
            return false;
        }
        if (VL_UNLIKELY(pipe(fd_stdout) != 0)) {
            perror("VlRProcess::open: pipe");
            close(fd_stdin[P_RD]);
            close(fd_stdin[P_WR]);
            return false;
        }

        if (fd_stdin[P_RD] <= 2 || fd_stdin[P_WR] <= 2 || fd_stdout[P_RD] <= 2
            || fd_stdout[P_WR] <= 2) {
            // We'd have to rearrange all of the FD usages in this case.
            // Too unlikely; verilator isn't a daemon.
            fprintf(stderr, "stdin/stdout closed before pipe opened\n");
            close(fd_stdin[P_RD]);
            close(fd_stdin[P_WR]);
            close(fd_stdout[P_RD]);
            close(fd_stdout[P_WR]);
            return false;
        }

        log("", "# Open: "s + cmd[0]);
        const pid_t pid = fork();
        if (VL_UNLIKELY(pid < 0)) {
            perror("VlRProcess::open: fork");
            close(fd_stdin[P_RD]);
            close(fd_stdin[P_WR]);
            close(fd_stdout[P_RD]);
            close(fd_stdout[P_WR]);
            return false;
        }
        if (pid == 0) {
            // Child
            close(fd_stdin[P_WR]);
            dup2(fd_stdin[P_RD], STDIN_FILENO);
            close(fd_stdin[P_RD]);
            close(fd_stdout[P_RD]);
            dup2(fd_stdout[P_WR], STDOUT_FILENO);
            close(fd_stdout[P_WR]);
            execvp(cmd[0], const_cast<char* const*>(cmd));
            std::stringstream msg;
            msg << "VlRProcess::open: execvp(" << cmd[0] << ")";
            const std::string str = msg.str();
            perror(str.c_str());
            _exit(127);
        }
        // Parent
        m_pid = pid;
        m_pidExited = false;
        m_pidStatus = 0;
        m_readFd = fd_stdout[P_RD];
        m_writeFd = fd_stdin[P_WR];

        close(fd_stdin[P_RD]);
        close(fd_stdout[P_WR]);

        return true;
#elif defined(_VL_SOLVER_PIPE_WIN)
        SECURITY_ATTRIBUTES sa;
        sa.nLength = sizeof(SECURITY_ATTRIBUTES);
        sa.lpSecurityDescriptor = nullptr;
        sa.bInheritHandle = TRUE;  // The child must inherit the pipe ends
        HANDLE fd_stdin_rd = nullptr;  // Pipe end the child reads (we write)
        HANDLE fd_stdin_wr = nullptr;
        HANDLE fd_stdout_rd = nullptr;  // Pipe end the child writes (we read)
        HANDLE fd_stdout_wr = nullptr;
        if (VL_UNLIKELY(!CreatePipe(&fd_stdin_rd, &fd_stdin_wr, &sa, 0))) {
            fprintf(stderr, "VlRProcess::open: CreatePipe failed\n");
            return false;
        }
        if (VL_UNLIKELY(!CreatePipe(&fd_stdout_rd, &fd_stdout_wr, &sa, 0))) {
            fprintf(stderr, "VlRProcess::open: CreatePipe failed\n");
            CloseHandle(fd_stdin_rd);
            CloseHandle(fd_stdin_wr);
            return false;
        }
        // The parent's pipe ends must not be inherited, else the child holds
        // copies of them and the pipes never reach EOF after we close our side
        SetHandleInformation(fd_stdin_wr, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(fd_stdout_rd, HANDLE_FLAG_INHERIT, 0);

        // Pass the parent's stderr through to the child, like the Unix version
        HANDLE stderrOrig = GetStdHandle(STD_ERROR_HANDLE);
        HANDLE stderrInheritable = nullptr;
        if (stderrOrig && (stderrOrig != INVALID_HANDLE_VALUE)) {
            DuplicateHandle(GetCurrentProcess(), stderrOrig, GetCurrentProcess(),
                            &stderrInheritable, 0, TRUE /* inheritable */, DUPLICATE_SAME_ACCESS);
        }

        // Build the command line string, quoting each argument
        std::string cmdline;
        for (const char* const* arg = cmd; *arg; ++arg) {
            if (arg != cmd) cmdline += ' ';
            cmdline += winQuoteArg(*arg);
        }

        STARTUPINFOA si;
        ZeroMemory(&si, sizeof(si));
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = fd_stdin_rd;
        si.hStdOutput = fd_stdout_wr;
        si.hStdError = stderrInheritable ? stderrInheritable : fd_stdout_wr;
        PROCESS_INFORMATION pi;
        ZeroMemory(&pi, sizeof(pi));
        log("", "# Open: "s + cmd[0]);
        const BOOL procOk
            = CreateProcessA(nullptr, &cmdline[0], nullptr, nullptr, TRUE /* inherit */,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        // The child's ends are consumed by the child; close our references
        CloseHandle(fd_stdin_rd);
        CloseHandle(fd_stdout_wr);
        if (stderrInheritable) CloseHandle(stderrInheritable);
        if (VL_UNLIKELY(!procOk)) {
            std::stringstream msg;
            msg << "VlRProcess::open: CreateProcess(" << cmd[0] << ") error " << GetLastError();
            const std::string str = msg.str();
            fprintf(stderr, "%s\n", str.c_str());
            CloseHandle(fd_stdin_wr);
            CloseHandle(fd_stdout_rd);
            return false;
        }
        CloseHandle(pi.hThread);  // Only the process handle is of interest
        m_pid = pi.hProcess;
        m_pidExited = false;
        m_pidStatus = 0;
        // Hand the pipe ends to the C runtime as file descriptors, so the
        // streambuf overflow/underflow read/write code is platform independent
        m_writeFd
            = _open_osfhandle(reinterpret_cast<intptr_t>(fd_stdin_wr), _O_WRONLY | _O_BINARY);
        m_readFd
            = _open_osfhandle(reinterpret_cast<intptr_t>(fd_stdout_rd), _O_RDONLY | _O_BINARY);
        if (VL_UNLIKELY(m_writeFd == -1 || m_readFd == -1)) {
            // A handle taken by _open_osfhandle is owned by its descriptor and
            // closed by closeFds; close only the one the CRT did not take
            if (m_writeFd == -1) CloseHandle(fd_stdin_wr);
            if (m_readFd == -1) CloseHandle(fd_stdout_rd);
            terminate();
            return false;
        }
        return true;
#else
        return false;
#endif
    }

private:
    void logOpen() {
        const std::string filename = Verilated::threadContextp()->solverLogFilename();
        if (filename.empty()) return;
        m_logfp = std::make_unique<std::ofstream>(filename);
        if (m_logfp.get() && m_logfp.get()->fail()) m_logfp = nullptr;
        if (!m_logfp) {
            const std::string msg = "%Error: Can't write '"s + filename + "'";
            VL_FATAL_MT("", 0, "", msg.c_str());
            return;
        }
        *m_logfp << "# Verilator solver log\n";
    }
    void log(const std::string& prefix, const std::string& text) {
        if (VL_LIKELY(!m_logfp.get()) || text.empty()) return;
        if (m_logLastTime != Verilated::threadContextp()->time()) {
            m_logLastTime = Verilated::threadContextp()->time();
            *m_logfp << "# [" << Verilated::threadContextp()->timeWithUnitString() << "]\n";
        }
        std::size_t startPos = 0;
        while (1) {
            const std::size_t endPos = text.find('\n', startPos);
            if (endPos == std::string::npos) break;
            *m_logfp << prefix << text.substr(startPos, endPos - startPos) << '\n';
            startPos = endPos + 1;
        }
        if (startPos < text.length()) *m_logfp << prefix << text.substr(startPos) << '\n';
    }
};

//======================================================================
// Solver reply protocol

enum class VlSolverStatus : uint8_t { SAT, UNSAT, UNKNOWN, FAIL };

static bool isSolverError(const std::string& reply) { return reply.compare(0, 6, "(error") == 0; }

// One non-blank reply line, trimmed; false once the solver stops answering
static bool readLine(std::istream& is, std::string& liner) {
    while (std::getline(is, liner)) {
        const size_t first = liner.find_first_not_of(" \t\r");
        if (first == std::string::npos) continue;
        const size_t last = liner.find_last_not_of(" \t\r");
        liner = liner.substr(first, last - first + 1);
        return true;
    }
    return false;
}

static bool scanParenDepth(const std::string& str, int& depthr, bool& inStringr) {
    for (const char c : str) {
        if (inStringr) {
            if (c == '"') inStringr = false;
        } else if (c == '"') {
            inStringr = true;
        } else if (c == '(') {
            ++depthr;
        } else if (c == ')') {
            if (depthr == 0) return false;
            --depthr;
        }
    }
    return true;
}

// Append lines until the error s-expression started in liner is paren-balanced
static void finishErrorReply(std::istream& is, std::string& liner) {
    int depth = 0;
    bool inString = false;
    if (!scanParenDepth(liner, depth, inString)) return;
    while (depth > 0) {
        std::string chunk;
        if (!readLine(is, chunk)) return;
        liner += ' ';
        liner += chunk;
        if (!scanParenDepth(chunk, depth, inString)) return;
    }
}

static void warnSolverReply(const std::string& reply) {
    static bool s_warned = false;
    if (s_warned) return;
    s_warned = true;
    const std::string msg
        = "Solver did not answer with a status, so randomize() returns 0; warned once: " + reply;
    VL_WARN_MT(__FILE__, __LINE__, "randomize", msg.c_str());
}

// Read one solver status; only a print-success echo may precede it
static VlSolverStatus readStatus(std::istream& is) {
    std::string line;
    while (readLine(is, line)) {
        if (line == "success") continue;
        if (line == "sat") return VlSolverStatus::SAT;
        if (line == "unsat") return VlSolverStatus::UNSAT;
        if (line == "unknown") {
            static bool s_warnedUnknown = false;
            if (!s_warnedUnknown) {
                s_warnedUnknown = true;
                VL_WARN_MT(__FILE__, __LINE__, "randomize",
                           "Solver returned unknown (timed out or incomplete), so randomize() "
                           "may return 0; warned once");
            }
            return VlSolverStatus::UNKNOWN;
        }
        // Consume the whole error, so the next read starts on a reply boundary
        if (isSolverError(line)) finishErrorReply(is, line);
        warnSolverReply(line);
        return VlSolverStatus::FAIL;
    }
    return VlSolverStatus::FAIL;
}

// Read one complete paren-balanced s-expression, which may span lines
static bool readSExpr(std::istream& is, std::string& outr) {
    outr.clear();
    std::string pre;
    int depth = 0;
    bool inString = false;
    char c = 0;
    while (is.get(c)) {
        if (depth == 0) {
            if (c == '(') {
                if (!pre.empty()) break;
                outr += c;
                depth = 1;
            } else if (c == '\n') {
                if (pre == "success") pre.clear();
                if (!pre.empty()) break;
            } else if (c != ' ' && c != '\t' && c != '\r') {
                pre += c;
            }
            continue;
        }
        outr += c;
        if (inString) {
            if (c == '"') inString = false;
        } else if (c == '"') {
            inString = true;
        } else if (c == '(') {
            ++depth;
        } else if (c == ')') {
            assert(depth > 0);
            if (--depth == 0) return true;
        }
    }
    return false;
}

//======================================================================
// Solver session lifecycle

// With +verilator+rand+sampler+solver the solver's model is the random result, so
// Verilator's own sampling (UniGen2 cells, diversity pins and XOR rounds) is skipped.
static bool solverSamples() {
    return Verilated::threadContextp()->randSampler() == VerilatedRandSampler::SAMPLER_SOLVER;
}

//======================================================================
// In-process solving of the constraints of a randomize() call, without the external solver.
//
// The constraints, as the SMT-LIB terms V3SolverSmt emits, are parsed once per constraint set
// into an expression graph of bit-vectors up to 64 bits. The variables are split into groups
// sharing no constraint, and each group's variables are assigned in solve-before order: a
// narrow variable takes a value uniformly among those satisfying the constraints it completes,
// a wider one is drawn from the intervals its own constraints allow, until those constraints
// hold. A dead end backtracks to the previous variable. A variable frozen by rand_mode keeps
// its value. Constraints of other forms, arrays, randc, or a search exceeding its budget,
// leave the call to the solver.

namespace {

enum class VlNativeOp : uint8_t {
    CONST,
    VAR,
    NOT,
    AND,
    OR,
    XOR,
    IMPLIES,
    ITE,
    EQ,
    DISTINCT,
    BVNOT,
    BVNEG,
    BVADD,
    BVSUB,
    BVMUL,
    BVUDIV,
    BVUREM,
    BVAND,
    BVOR,
    BVXOR,
    BVXNOR,
    BVSHL,
    BVLSHR,
    BVASHR,
    ULT,
    ULE,
    UGT,
    UGE,
    SLT,
    SLE,
    SGT,
    SGE,
    CONCAT,
    EXTRACT,
    ZEXT,
    SEXT,
    REPEAT
};

struct VlNativeNode final {
    VlNativeOp m_op;
    int m_width;  // Result width; 1 for a Boolean
    int m_args[3];  // Operand nodes, earlier in the graph
    uint64_t m_value;  // Constant value, variable index, or extract low bit / repeat count
};

static uint64_t vlNativeMask(int width) { return width >= 64 ? ~0ULL : ((1ULL << width) - 1); }
static int64_t vlNativeSigned(uint64_t value, int width) {
    if (width >= 64) return static_cast<int64_t>(value);
    const uint64_t sign = 1ULL << (width - 1);
    return static_cast<int64_t>((value ^ sign) - sign);
}

// Union of disjoint intervals of unsigned values, in order. As a search makes and drops these at
// every step, and most are one or two intervals, those are kept in place
class VlNativeIntervals final {
    using Interval = std::pair<uint64_t, uint64_t>;
    static constexpr size_t IN_PLACE = 2;
    Interval m_inPlace[IN_PLACE];
    size_t m_size = 0;  // Of those in place
    std::vector<Interval> m_more;  // Instead, all of them where more

public:
    VlNativeIntervals() = default;
    VlNativeIntervals(std::initializer_list<Interval> intervals) {
        for (const Interval& iv : intervals) push_back(iv);
    }
    size_t size() const { return m_more.empty() ? m_size : m_more.size(); }
    bool empty() const { return !size(); }
    Interval* begin() { return m_more.empty() ? m_inPlace : m_more.data(); }
    Interval* end() { return begin() + size(); }
    const Interval* begin() const { return m_more.empty() ? m_inPlace : m_more.data(); }
    const Interval* end() const { return begin() + size(); }
    const Interval& operator[](size_t i) const { return begin()[i]; }
    const Interval& front() const { return *begin(); }
    Interval& back() { return end()[-1]; }
    const Interval& back() const { return end()[-1]; }
    void push_back(const Interval& iv) {
        if (m_more.empty() && m_size < IN_PLACE) {
            m_inPlace[m_size++] = iv;
            return;
        }
        if (m_more.empty()) {
            m_more.assign(m_inPlace, m_inPlace + m_size);
            m_size = 0;
        }
        m_more.push_back(iv);
    }
    void emplace_back(uint64_t lo, uint64_t hi) { push_back({lo, hi}); }
    void clear() {  // Keeping the storage for more
        m_size = 0;
        m_more.clear();
    }
};

class VlNativeProgram final {
public:
    std::vector<VlNativeNode> m_nodes;
    std::vector<std::string> m_varNames;  // Per variable index
    std::vector<int> m_varWidths;
    std::vector<int> m_roots;  // Per constraint, its node; hard constraints, then soft
    size_t m_nhard = 0;  // Hard constraints, each conjunct of a hard one a constraint of its own
    std::vector<std::vector<int>> m_cones;  // Per constraint, its nodes in evaluation order
    std::vector<std::vector<int>> m_rootVars;  // Per constraint, the variables it reads
    bool m_ok = false;
    std::string m_failure;  // Where a constraint could not be parsed

private:
    std::vector<uint64_t> m_reads;  // Per node, a bit per variable it reads, modulo 64
    // Per node, whether no constraint it is in has two variables on one bit, so that for their
    // variables, a bit set is the variable read
    std::vector<bool> m_readsExact;
    std::vector<std::string> m_texts;  // The constraints as given
    // Per constraint as given, its first node and first constraint
    std::vector<std::pair<size_t, size_t>> m_firsts;
    const std::string* m_textp = nullptr;
    size_t m_pos = 0;
    std::unordered_map<std::string, int> m_varIndex;
    // While constructing, the element width of each array, by name
    const std::unordered_map<std::string, int>* m_arrayWidthsp = nullptr;

    int addVar(const std::string& name, int width) {
        m_varIndex.emplace(name, static_cast<int>(m_varNames.size()));
        m_varNames.push_back(name);
        m_varWidths.push_back(width);
        return static_cast<int>(m_varNames.size()) - 1;
    }
    void skipSpace() {
        while (m_pos < m_textp->size() && std::isspace((*m_textp)[m_pos])) ++m_pos;
    }
    std::string token() {
        skipSpace();
        const std::string& text = *m_textp;
        if (m_pos >= text.size()) return "";
        if (text[m_pos] == '(' || text[m_pos] == ')') return std::string(1, text[m_pos++]);
        const size_t start = m_pos;
        while (m_pos < text.size() && !std::isspace(text[m_pos]) && text[m_pos] != '('
               && text[m_pos] != ')') {
            ++m_pos;
        }
        return text.substr(start, m_pos - start);
    }
    int add(VlNativeOp op, int width, int a = -1, int b = -1, int c = -1, uint64_t value = 0) {
        if (width < 1 || width > 64) return -1;
        m_nodes.push_back({op, width, {a, b, c}, value});
        uint64_t reads = op == VlNativeOp::VAR ? 1ULL << (value % 64) : 0;
        for (const int arg : {a, b, c}) reads |= arg >= 0 ? m_reads[arg] : 0;
        m_reads.push_back(reads);
        m_readsExact.push_back(true);
        return static_cast<int>(m_nodes.size()) - 1;
    }
    int width(int node) const { return m_nodes[node].m_width; }
    int literal(const std::string& tok) {
        if (tok.size() < 3 || tok[0] != '#') return -1;
        const int bitsPerDigit = tok[1] == 'b' ? 1 : tok[1] == 'x' ? 4 : 0;
        const int bits = bitsPerDigit * static_cast<int>(tok.size() - 2);
        if (!bitsPerDigit || bits > 64) return -1;
        uint64_t value = 0;
        for (size_t i = 2; i < tok.size(); ++i) {
            const char ch = std::tolower(tok[i]);
            const int digit = std::isdigit(ch) ? ch - '0' : ch - 'a' + 10;
            if (digit < 0 || digit >= (1 << bitsPerDigit)) return -1;
            value = (value << bitsPerDigit) | static_cast<uint64_t>(digit);
        }
        return add(VlNativeOp::CONST, bits, -1, -1, -1, value);
    }
    // Fold an n-ary application into binary nodes
    int nary(VlNativeOp op, const std::vector<int>& args) {
        if (args.empty()) return -1;
        int node = args[0];
        for (size_t i = 1; i < args.size() && node >= 0; ++i) {
            if (width(args[i]) != width(node)) return -1;
            node = add(op, width(node), node, args[i]);
        }
        return node;
    }
    // The rest of '(select a i)' after its head, where 'a' may be a select itself and each 'i'
    // is constant, as the name of the element variable, as 'a[i]'; false where not so
    bool selectRest(std::string& namer) {
        const std::string tok = token();
        if (tok == "(") {
            if (token() != "select" || !selectRest(namer)) return false;
        } else if (tok.empty() || tok == ")") {
            return false;
        } else {
            namer = tok;
        }
        const int index = term();
        if (index < 0 || m_nodes[index].m_op != VlNativeOp::CONST || token() != ")") return false;
        namer += '[' + std::to_string(m_nodes[index].m_value) + ']';
        return true;
    }
    // Pass over one term
    void skipTerm() {
        int depth = 0;
        do {
            const std::string tok = token();
            if (tok.empty()) return;
            depth += (tok == "(") - (tok == ")");
        } while (depth > 0);
    }
    // One term; -1 where unsupported
    int term() {
        const std::string tok = token();
        if (tok.empty() || tok == ")") return -1;
        if (tok != "(") {
            if (tok == "true" || tok == "false") {
                return add(VlNativeOp::CONST, 1, -1, -1, -1, tok == "true");
            }
            if (tok[0] == '#') return literal(tok);
            const auto it = m_varIndex.find(tok);
            if (it == m_varIndex.end()) return -1;
            return add(VlNativeOp::VAR, m_varWidths[it->second], -1, -1, -1, it->second);
        }
        std::string head = token();
        std::vector<uint64_t> indices;
        if (head == "(") {  // Indexed operator, as ((_ extract 3 0) x)
            if (token() != "_") return -1;
            head = token();
            for (std::string idx = token(); idx != ")"; idx = token()) {
                if (idx.empty() || !std::isdigit(idx[0])) return -1;
                indices.push_back(std::stoull(idx));
            }
        } else if (head == "select") {
            std::string name;
            if (!selectRest(name)) return -1;
            const auto it = m_varIndex.find(name);
            if (it != m_varIndex.end()) {
                return add(VlNativeOp::VAR, m_varWidths[it->second], -1, -1, -1, it->second);
            }
            // An element the array does not have, as before its size is solved, is free, as in
            // the solver's theory of arrays
            const auto arrIt = m_arrayWidthsp->find(name.substr(0, name.find('[')));
            if (arrIt == m_arrayWidthsp->end()) return -1;
            return add(VlNativeOp::VAR, arrIt->second, -1, -1, -1, addVar(name, arrIt->second));
        } else if (head == "_") {  // Constant, as (_ bv5 8)
            const std::string value = token();
            const std::string bits = token();
            if (value.compare(0, 2, "bv") || bits.empty() || !std::isdigit(bits[0])
                || token() != ")") {
                return -1;
            }
            return add(VlNativeOp::CONST, std::stoi(bits), -1, -1, -1,
                       std::stoull(value.substr(2)));
        }
        std::vector<int> args;
        while (true) {
            skipSpace();
            if (m_pos < m_textp->size() && (*m_textp)[m_pos] == ')') {
                ++m_pos;
                break;
            }
            // The side a constant condition does not take is not read, as it may be of no
            // element: so where a foreach body's guard excludes an index
            if (args.size() == 1 && (head == "=>" || head == "ite")
                && m_nodes[args[0]].m_op == VlNativeOp::CONST) {
                const bool taken = m_nodes[args[0]].m_value;  // The first of the sides
                if (!taken) skipTerm();
                const int side
                    = !taken && head == "=>" ? add(VlNativeOp::CONST, 1, -1, -1, -1, 1) : term();
                if (taken && head == "ite") skipTerm();
                return side < 0 || token() != ")" ? -1 : side;
            }
            const int arg = term();
            if (arg < 0) return -1;
            args.push_back(arg);
        }
        if (args.empty()) return -1;
        const int a = args[0];
        const int b = args.size() > 1 ? args[1] : -1;
        const auto binary = [&](VlNativeOp op, int resultWidth) {
            if (args.size() != 2 || width(a) != width(b)) return -1;
            return add(op, resultWidth ? resultWidth : width(a), a, b);
        };
        if (head == "__Vbv" || head == "__Vbool") return args.size() == 1 ? a : -1;
        if (head == "not") return args.size() == 1 ? add(VlNativeOp::NOT, 1, a) : -1;
        if (head == "and") return nary(VlNativeOp::AND, args);
        if (head == "or") return nary(VlNativeOp::OR, args);
        if (head == "xor") return nary(VlNativeOp::XOR, args);
        if (head == "=>") return binary(VlNativeOp::IMPLIES, 1);
        if (head == "=") return binary(VlNativeOp::EQ, 1);
        if (head == "distinct") {
            // Pairwise, as for unique
            int node = -1;
            for (size_t i = 0; i < args.size(); ++i) {
                for (size_t j = i + 1; j < args.size(); ++j) {
                    if (width(args[i]) != width(args[j])) return -1;
                    const int pair = add(VlNativeOp::DISTINCT, 1, args[i], args[j]);
                    node = node < 0 ? pair : add(VlNativeOp::AND, 1, node, pair);
                }
            }
            return node;
        }
        if (head == "ite") {
            if (args.size() != 3 || width(args[1]) != width(args[2])) return -1;
            return add(VlNativeOp::ITE, width(args[1]), a, args[1], args[2]);
        }
        if (head == "bvnot") return args.size() == 1 ? add(VlNativeOp::BVNOT, width(a), a) : -1;
        if (head == "bvneg") return args.size() == 1 ? add(VlNativeOp::BVNEG, width(a), a) : -1;
        if (head == "bvadd") return nary(VlNativeOp::BVADD, args);
        if (head == "bvmul") return nary(VlNativeOp::BVMUL, args);
        if (head == "bvand") return nary(VlNativeOp::BVAND, args);
        if (head == "bvor") return nary(VlNativeOp::BVOR, args);
        if (head == "bvxor") return nary(VlNativeOp::BVXOR, args);
        if (head == "bvxnor") return binary(VlNativeOp::BVXNOR, 0);
        if (head == "bvsub") return binary(VlNativeOp::BVSUB, 0);
        if (head == "bvudiv") return binary(VlNativeOp::BVUDIV, 0);
        if (head == "bvurem") return binary(VlNativeOp::BVUREM, 0);
        if (head == "bvshl") return binary(VlNativeOp::BVSHL, 0);
        if (head == "bvlshr") return binary(VlNativeOp::BVLSHR, 0);
        if (head == "bvashr") return binary(VlNativeOp::BVASHR, 0);
        if (head == "bvult") return binary(VlNativeOp::ULT, 1);
        if (head == "bvule") return binary(VlNativeOp::ULE, 1);
        if (head == "bvugt") return binary(VlNativeOp::UGT, 1);
        if (head == "bvuge") return binary(VlNativeOp::UGE, 1);
        if (head == "bvslt") return binary(VlNativeOp::SLT, 1);
        if (head == "bvsle") return binary(VlNativeOp::SLE, 1);
        if (head == "bvsgt") return binary(VlNativeOp::SGT, 1);
        if (head == "bvsge") return binary(VlNativeOp::SGE, 1);
        if (head == "concat") {
            if (args.size() != 2) return -1;
            return add(VlNativeOp::CONCAT, width(a) + width(b), a, b);
        }
        if (head == "extract" && indices.size() == 2 && args.size() == 1
            && indices[0] >= indices[1] && indices[0] < static_cast<uint64_t>(width(a))) {
            return add(VlNativeOp::EXTRACT, static_cast<int>(indices[0] - indices[1] + 1), a, -1,
                       -1, indices[1]);
        }
        if ((head == "zero_extend" || head == "sign_extend") && indices.size() == 1
            && args.size() == 1) {
            return add(head[0] == 'z' ? VlNativeOp::ZEXT : VlNativeOp::SEXT,
                       width(a) + static_cast<int>(indices[0]), a);
        }
        if (head == "repeat" && indices.size() == 1 && indices[0] > 0 && args.size() == 1) {
            return add(VlNativeOp::REPEAT, width(a) * static_cast<int>(indices[0]), a, -1, -1,
                       indices[0]);
        }
        return -1;
    }
    void addCone(int root) {
        std::vector<int> cone;
        std::vector<int> vars;
        std::vector<bool> seen(m_nodes.size(), false);
        std::vector<int> stack{root};
        while (!stack.empty()) {
            const int node = stack.back();
            stack.pop_back();
            if (node < 0 || seen[node]) continue;
            seen[node] = true;
            cone.push_back(node);
            if (m_nodes[node].m_op == VlNativeOp::VAR) {
                vars.push_back(static_cast<int>(m_nodes[node].m_value));
            }
            for (const int arg : m_nodes[node].m_args) stack.push_back(arg);
        }
        // Operands precede their users in the graph
        std::sort(cone.begin(), cone.end());
        std::sort(vars.begin(), vars.end());
        vars.erase(std::unique(vars.begin(), vars.end()), vars.end());
        uint64_t bits = 0;
        for (const int v : vars) {
            const uint64_t bit = 1ULL << (v % 64);
            if (bits & bit) {
                for (const int n : cone) m_readsExact[n] = false;
                break;
            }
            bits |= bit;
        }
        m_cones.push_back(std::move(cone));
        m_rootVars.push_back(std::move(vars));
    }
    // Append constraint c as given to a program of the same variables, as parsing it would
    void copy(const VlNativeProgram& from, size_t c) {
        const bool last = c + 1 == from.m_firsts.size();
        const size_t nodeEnd = last ? from.m_nodes.size() : from.m_firsts[c + 1].first;
        const size_t rootEnd = last ? from.m_roots.size() : from.m_firsts[c + 1].second;
        const int offset = static_cast<int>(m_nodes.size() - from.m_firsts[c].first);
        for (size_t n = from.m_firsts[c].first; n < nodeEnd; ++n) {
            m_nodes.push_back(from.m_nodes[n]);
            for (int& arg : m_nodes.back().m_args) arg += arg >= 0 ? offset : 0;
            m_reads.push_back(from.m_reads[n]);
            m_readsExact.push_back(from.m_readsExact[n]);
        }
        for (size_t r = from.m_firsts[c].second; r < rootEnd; ++r) {
            m_roots.push_back(from.m_roots[r] + offset);
            m_cones.push_back(from.m_cones[r]);
            for (int& n : m_cones.back()) n += offset;
            m_rootVars.push_back(from.m_rootVars[r]);
        }
    }

public:
    // Constraints of the same text as in the program given, of the same variables, are copied
    // from it rather than parsed again
    VlNativeProgram(const std::vector<std::pair<std::string, int>>& vars,
                    const std::unordered_map<std::string, int>& arrayWidths,
                    std::vector<std::string> constraints, size_t nhard,
                    const VlNativeProgram* fromp) {
        m_arrayWidthsp = &arrayWidths;
        for (const auto& var : vars) addVar(var.first, var.second);
        // The free elements it added, which its copied constraints may read
        for (size_t v = vars.size(); fromp && v < fromp->m_varNames.size(); ++v) {
            addVar(fromp->m_varNames[v], fromp->m_varWidths[v]);
        }
        for (size_t c = 0; c < constraints.size(); ++c) {
            const std::string& text = constraints[c];
            m_firsts.emplace_back(m_nodes.size(), m_roots.size());
            if (fromp && c < fromp->m_texts.size() && fromp->m_texts[c] == text) {
                copy(*fromp, c);
                if (c < nhard) m_nhard = m_roots.size();
                continue;
            }
            m_textp = &text;
            m_pos = 0;
            const int root = term();
            skipSpace();
            if (root < 0 || width(root) != 1 || m_pos != text.size()) {
                const size_t from = m_pos > 60 ? m_pos - 60 : 0;
                m_failure = text.substr(from, 120);
                return;
            }
            if (c < nhard) {
                // Each conjunct checked once its own variables are assigned
                std::vector<int> stack{root};
                while (!stack.empty()) {
                    const int node = stack.back();
                    stack.pop_back();
                    const VlNativeNode& n = m_nodes[node];
                    if (n.m_op == VlNativeOp::AND || n.m_op == VlNativeOp::BVAND) {
                        stack.push_back(n.m_args[1]);
                        stack.push_back(n.m_args[0]);
                    } else {
                        m_roots.push_back(node);
                        addCone(node);
                    }
                }
                m_nhard = m_roots.size();
            } else {
                m_roots.push_back(root);
                addCone(root);
            }
        }
        m_texts = std::move(constraints);
        m_ok = true;
    }

    // The value of a node from those of its operands, and for a variable, its own
    uint64_t evalNode(int n, uint64_t a, uint64_t b, uint64_t c, uint64_t varValue) const {
        const VlNativeNode& node = m_nodes[n];
        const int aw = node.m_args[0] >= 0 ? m_nodes[node.m_args[0]].m_width : 0;
        const int bw = node.m_args[1] >= 0 ? m_nodes[node.m_args[1]].m_width : 0;
        uint64_t r = 0;
        switch (node.m_op) {
        case VlNativeOp::CONST: r = node.m_value; break;
        case VlNativeOp::VAR: r = varValue; break;
        case VlNativeOp::NOT: r = !a; break;
        case VlNativeOp::AND: r = a & b; break;
        case VlNativeOp::OR: r = a | b; break;
        case VlNativeOp::XOR: r = a ^ b; break;
        case VlNativeOp::IMPLIES: r = !a || b; break;
        case VlNativeOp::ITE: r = a ? b : c; break;
        case VlNativeOp::EQ: r = a == b; break;
        case VlNativeOp::DISTINCT: r = a != b; break;
        case VlNativeOp::BVNOT: r = ~a; break;
        case VlNativeOp::BVNEG: r = 0 - a; break;
        case VlNativeOp::BVADD: r = a + b; break;
        case VlNativeOp::BVSUB: r = a - b; break;
        case VlNativeOp::BVMUL: r = a * b; break;
        // SMT-LIB defines division by zero as all ones, remainder by zero as the dividend
        case VlNativeOp::BVUDIV: r = b ? a / b : ~0ULL; break;
        case VlNativeOp::BVUREM: r = b ? a % b : a; break;
        case VlNativeOp::BVAND: r = a & b; break;
        case VlNativeOp::BVOR: r = a | b; break;
        case VlNativeOp::BVXOR: r = a ^ b; break;
        case VlNativeOp::BVXNOR: r = ~(a ^ b); break;
        case VlNativeOp::BVSHL: r = b >= static_cast<uint64_t>(aw) ? 0 : a << b; break;
        case VlNativeOp::BVLSHR: r = b >= static_cast<uint64_t>(aw) ? 0 : a >> b; break;
        case VlNativeOp::BVASHR: {
            const int64_t sa = vlNativeSigned(a, aw);
            r = static_cast<uint64_t>(sa >> std::min<uint64_t>(b, aw - 1));
            break;
        }
        case VlNativeOp::ULT: r = a < b; break;
        case VlNativeOp::ULE: r = a <= b; break;
        case VlNativeOp::UGT: r = a > b; break;
        case VlNativeOp::UGE: r = a >= b; break;
        case VlNativeOp::SLT: r = vlNativeSigned(a, aw) < vlNativeSigned(b, bw); break;
        case VlNativeOp::SLE: r = vlNativeSigned(a, aw) <= vlNativeSigned(b, bw); break;
        case VlNativeOp::SGT: r = vlNativeSigned(a, aw) > vlNativeSigned(b, bw); break;
        case VlNativeOp::SGE: r = vlNativeSigned(a, aw) >= vlNativeSigned(b, bw); break;
        case VlNativeOp::CONCAT: r = (a << bw) | b; break;
        case VlNativeOp::EXTRACT: r = a >> node.m_value; break;
        case VlNativeOp::ZEXT: r = a; break;
        case VlNativeOp::SEXT: r = static_cast<uint64_t>(vlNativeSigned(a, aw)); break;
        case VlNativeOp::REPEAT:
            for (uint64_t i = 0; i < node.m_value; ++i) r = (r << aw) | a;
            break;
        }
        return r & vlNativeMask(node.m_width);
    }
    // Evaluate the cone; or with a variable given, the values of the nodes not reading it
    // being current, only those that may read it
    void eval(const std::vector<int>& cone, const std::vector<uint64_t>& varValues,
              std::vector<uint64_t>& values, int var = -1) const {
        for (const int n : cone) {
            if (var >= 0 && !(m_reads[n] & (1ULL << (var % 64)))) continue;
            const VlNativeNode& node = m_nodes[n];
            const uint64_t a = node.m_args[0] >= 0 ? values[node.m_args[0]] : 0;
            const uint64_t b = node.m_args[1] >= 0 ? values[node.m_args[1]] : 0;
            const uint64_t c = node.m_args[2] >= 0 ? values[node.m_args[2]] : 0;
            values[n]
                = evalNode(n, a, b, c, node.m_op == VlNativeOp::VAR ? varValues[node.m_value] : 0);
        }
    }

    // The bits of the variable a constraint fixes, as '(= ((_ extract h l) v) c)' or
    // '(= (bvand v m) c)' does, added to maskr and valuer; false if they contradict them
    bool fixedBits(int n, int var, uint64_t& maskr, uint64_t& valuer) const {
        const VlNativeNode& node = m_nodes[n];
        if (node.m_op == VlNativeOp::AND || node.m_op == VlNativeOp::BVAND) {
            return node.m_width != 1
                   || (fixedBits(node.m_args[0], var, maskr, valuer)
                       && fixedBits(node.m_args[1], var, maskr, valuer));
        }
        if (node.m_op != VlNativeOp::EQ) return true;
        int lhs = node.m_args[0];
        int rhs = node.m_args[1];
        if (m_nodes[lhs].m_op == VlNativeOp::CONST) std::swap(lhs, rhs);
        if (m_nodes[rhs].m_op != VlNativeOp::CONST) return true;
        const VlNativeNode& l = m_nodes[lhs];
        const auto isVar = [&](int arg) {
            return arg >= 0 && m_nodes[arg].m_op == VlNativeOp::VAR
                   && m_nodes[arg].m_value == static_cast<uint64_t>(var);
        };
        uint64_t mask;
        uint64_t value;
        if (l.m_op == VlNativeOp::EXTRACT && isVar(l.m_args[0])) {
            mask = vlNativeMask(l.m_width) << l.m_value;
            value = m_nodes[rhs].m_value << l.m_value;
        } else if (l.m_op == VlNativeOp::BVAND && isVar(l.m_args[0])
                   && m_nodes[l.m_args[1]].m_op == VlNativeOp::CONST) {
            mask = m_nodes[l.m_args[1]].m_value;
            value = m_nodes[rhs].m_value;
            if (value & ~mask) return false;
        } else if (l.m_op == VlNativeOp::BVUREM && isVar(l.m_args[0])
                   && m_nodes[l.m_args[1]].m_op == VlNativeOp::CONST
                   && m_nodes[l.m_args[1]].m_value
                   && !(m_nodes[l.m_args[1]].m_value & (m_nodes[l.m_args[1]].m_value - 1))) {
            // Remainder by a power of two: its low bits
            mask = m_nodes[l.m_args[1]].m_value - 1;
            value = m_nodes[rhs].m_value;
            if (value & ~mask) return false;
        } else {
            return true;
        }
        if ((valuer ^ value) & maskr & mask) return false;
        maskr |= mask;
        valuer = (valuer & ~mask) | (value & mask);
        return true;
    }
    // Whether the term reads the variable, one of a constraint the term is in
    bool reads(int n, int var) const {
        if (!(m_reads[n] & (1ULL << (var % 64)))) return false;
        if (m_readsExact[n]) return true;
        const VlNativeNode& node = m_nodes[n];
        if (node.m_op == VlNativeOp::VAR) return node.m_value == static_cast<uint64_t>(var);
        for (const int arg : node.m_args) {
            if (arg >= 0 && reads(arg, var)) return true;
        }
        return false;
    }
    // Values of the variable that a constraint allows, given the values of its other terms,
    // as evaluated with the other variables assigned; as far as its form shows, else all
    VlNativeIntervals allowed(int n, int var, const std::vector<uint64_t>& values) const {
        const VlNativeNode& node = m_nodes[n];
        const uint64_t all = vlNativeMask(m_varWidths[var]);
        const auto full = [all] { return VlNativeIntervals{{0, all}}; };  // Built if taken
        if (!reads(n, var)) return values[n] ? full() : VlNativeIntervals{};
        const int a = node.m_args[0];
        const int b = node.m_args[1];
        // Boolean, or as emitted, bitwise on single bits
        if (node.m_op == VlNativeOp::AND || node.m_op == VlNativeOp::BVAND) {
            return intersect(allowed(a, var, values), allowed(b, var, values));
        }
        if (node.m_op == VlNativeOp::OR || node.m_op == VlNativeOp::BVOR) {
            return unite(allowed(a, var, values), allowed(b, var, values));
        }
        if (node.m_op == VlNativeOp::IMPLIES && !reads(a, var)) {
            return values[a] ? allowed(b, var, values) : full();
        }
        if (node.m_op == VlNativeOp::ITE && !reads(a, var)) {
            return allowed(values[a] ? b : node.m_args[2], var, values);
        }
        const int op = static_cast<int>(node.m_op);
        if (op < static_cast<int>(VlNativeOp::EQ) || node.m_op == VlNativeOp::DISTINCT
            || (op > static_cast<int>(VlNativeOp::EQ) && op < static_cast<int>(VlNativeOp::ULT))
            || op > static_cast<int>(VlNativeOp::SGE)) {
            return full();
        }
        // Compare of the variable, maybe zero extended, with a term not reading it
        int lhs = a;
        int rhs = b;
        bool swapped = false;
        const auto isVar = [&](int arg) {
            while (m_nodes[arg].m_op == VlNativeOp::ZEXT) arg = m_nodes[arg].m_args[0];
            return m_nodes[arg].m_op == VlNativeOp::VAR
                   && m_nodes[arg].m_value == static_cast<uint64_t>(var);
        };
        // Or the variable plus or less a term not reading it, as 'v + e', 'e + v' or 'v - e'
        uint64_t offset = 0;
        bool minus = false;
        const auto isOffsetVar = [&](int arg) {
            const VlNativeNode& n = m_nodes[arg];
            if (n.m_op != VlNativeOp::BVADD && n.m_op != VlNativeOp::BVSUB) return isVar(arg);
            for (int k = 0; k < (n.m_op == VlNativeOp::BVADD ? 2 : 1); ++k) {
                const int x = n.m_args[k];
                const int e = n.m_args[1 - k];
                if (isVar(x) && !reads(e, var)) {
                    offset = values[e];
                    minus = n.m_op == VlNativeOp::BVSUB;
                    return true;
                }
            }
            return false;
        };
        if (!isOffsetVar(lhs)) {
            std::swap(lhs, rhs);
            swapped = true;
        }
        if (!isOffsetVar(lhs) || reads(rhs, var)) return full();
        const int cmpWidth = m_nodes[lhs].m_width;
        const bool zext = m_nodes[lhs].m_op != VlNativeOp::VAR;
        const uint64_t c = values[rhs];
        VlNativeOp cmp = node.m_op;
        if (swapped) {  // c OP v as v OP' c
            switch (cmp) {
            case VlNativeOp::ULT: cmp = VlNativeOp::UGT; break;
            case VlNativeOp::ULE: cmp = VlNativeOp::UGE; break;
            case VlNativeOp::UGT: cmp = VlNativeOp::ULT; break;
            case VlNativeOp::UGE: cmp = VlNativeOp::ULE; break;
            case VlNativeOp::SLT: cmp = VlNativeOp::SGT; break;
            case VlNativeOp::SLE: cmp = VlNativeOp::SGE; break;
            case VlNativeOp::SGT: cmp = VlNativeOp::SLT; break;
            case VlNativeOp::SGE: cmp = VlNativeOp::SLE; break;
            default: break;
            }
        }
        // Signed compares are taken on the variable's own width, so not through an extension
        const bool isSigned = cmp >= VlNativeOp::SLT;
        if (isSigned && zext) return full();
        // As an unsigned range of values of the compared width, [lo, hi]
        uint64_t lo = 0;
        uint64_t hi = vlNativeMask(cmpWidth);
        if (isSigned) {
            // Bias so signed order is unsigned order
            const uint64_t bias = 1ULL << (cmpWidth - 1);
            const uint64_t cb = (c ^ bias) & vlNativeMask(cmpWidth);
            uint64_t blo = 0;
            uint64_t bhi = vlNativeMask(cmpWidth);
            if (!rangeOf(cmp, cb, blo, bhi)) return {};
            // Unbias, which splits at the sign boundary
            VlNativeIntervals result;
            const auto addBiased = [&](uint64_t from, uint64_t to) {
                if (from <= to) result.emplace_back(from ^ bias, to ^ bias);
            };
            addBiased(std::max(blo, bias), bhi);  // Non-negative values
            addBiased(blo, std::min(bhi, bias - 1));  // Negative values
            std::sort(result.begin(), result.end());
            return result;
        }
        if (!rangeOf(cmp, c, lo, hi)) return {};
        // The variable's values: the range moved by the offset, wrapping around as the sum
        // does, then within the variable's own width. Only those not wrapping the sum around
        // where there are some, as wrapped ones are rarely meant, and need not all be allowed
        const uint64_t cmpMask = vlNativeMask(cmpWidth);
        if (hi - lo == cmpMask) return full();
        const uint64_t shift = (minus ? offset : 0 - offset) & cmpMask;
        const uint64_t from = (lo + shift) & cmpMask;
        const uint64_t to = (hi + shift) & cmpMask;
        VlNativeIntervals result;
        if (from > to) result.emplace_back(0, std::min(to, all));
        if (from <= all) result.emplace_back(from, std::min(from > to ? cmpMask : to, all));
        const VlNativeIntervals unwrapped
            = intersect(result, {{minus ? offset : 0, minus ? cmpMask : cmpMask - offset}});
        return unwrapped.empty() ? result : unwrapped;
    }
    // The values v of a compare 'v OP c', as [lo, hi], false if none
    static bool rangeOf(VlNativeOp cmp, uint64_t c, uint64_t& lo, uint64_t& hi) {
        switch (cmp) {
        case VlNativeOp::EQ: lo = hi = c; return true;
        case VlNativeOp::ULT:
        case VlNativeOp::SLT:
            if (!c) return false;
            hi = c - 1;
            return true;
        case VlNativeOp::ULE:
        case VlNativeOp::SLE: hi = c; return true;
        case VlNativeOp::UGT:
        case VlNativeOp::SGT:
            if (c == hi) return false;
            lo = c + 1;
            return true;
        case VlNativeOp::UGE:
        case VlNativeOp::SGE: lo = c; return true;
        default: return true;
        }
    }
    // Whether sorted disjoint intervals share a value within [lo, hi]
    static bool meet(const VlNativeIntervals& a, const VlNativeIntervals& b, uint64_t lo,
                     uint64_t hi) {
        size_t i = 0;
        size_t j = 0;
        while (i < a.size() && j < b.size()) {
            const uint64_t from = std::max({a[i].first, b[j].first, lo});
            if (from <= std::min({a[i].second, b[j].second, hi})) return true;
            if (a[i].second < b[j].second) {
                ++i;
            } else {
                ++j;
            }
        }
        return false;
    }
    // Of sorted disjoint intervals, as all these are
    static VlNativeIntervals intersect(const VlNativeIntervals& a, const VlNativeIntervals& b) {
        VlNativeIntervals result;
        intersect(a, b, result);
        return result;
    }
    static void intersect(const VlNativeIntervals& a, const VlNativeIntervals& b,
                          VlNativeIntervals& result) {
        result.clear();
        size_t i = 0;
        size_t j = 0;
        while (i < a.size() && j < b.size()) {
            const uint64_t lo = std::max(a[i].first, b[j].first);
            const uint64_t hi = std::min(a[i].second, b[j].second);
            if (lo <= hi) result.emplace_back(lo, hi);
            if (a[i].second < b[j].second) {
                ++i;
            } else {
                ++j;
            }
        }
    }
    static VlNativeIntervals unite(VlNativeIntervals a, const VlNativeIntervals& b) {
        for (const auto& iv : b) a.push_back(iv);
        std::sort(a.begin(), a.end());
        VlNativeIntervals result;
        for (const auto& x : a) {
            if (!result.empty()
                && (result.back().second == ~0ULL || x.first <= result.back().second + 1)) {
                result.back().second = std::max(result.back().second, x.second);
            } else {
                result.push_back(x);
            }
        }
        return result;
    }
};

// Bounds of the variables of a search, narrowed through the constraints by interval
// propagation (HC4): a constraint's terms get intervals from their operands, then the
// constraint holding narrows each operand to the values it allows. Terms whose arithmetic may
// wrap around are not narrowed through, so narrowing never excludes a solution.
static constexpr size_t NATIVE_NO_ORIGIN = ~static_cast<size_t>(0);  // Bound never narrowed

class VlNativeBounds final {
    using Interval = std::pair<uint64_t, uint64_t>;  // [lo, hi]; lo > hi when empty

    const VlNativeProgram& m_prog;
    std::vector<Interval> m_bounds;  // Per variable
    struct Narrowed final {
        int m_var;
        Interval m_prior;  // Its bound before
        size_t m_priorOrigin;  // Its origin before
    };
    std::vector<Narrowed> m_trail;  // Variables narrowed
    std::vector<size_t> m_origins;  // Per variable, the trail entry of its bound
    std::vector<int> m_culprits;  // Constraints that narrowed in the last propagation, or failed
    std::vector<int> m_queue;  // Constraints to revise, kept for its storage
    std::vector<Interval> m_fwd;  // Per node, its interval from its operands
    std::vector<Interval> m_target;  // Per node, the values the constraint allows it
    std::vector<std::vector<int>> m_varRoots;  // Per variable, the constraints reading it
    // Per constraint, the trail position from which it holds throughout the bounds, or
    // NATIVE_NO_ORIGIN; and those so, in that order, as undoing past it forgets it
    std::vector<size_t> m_holdsFrom;
    std::vector<int> m_holding;
    std::vector<bool> m_queued;  // Per constraint
    std::vector<bool> m_active;  // Per constraint, whether added
    std::vector<std::pair<uint64_t, uint64_t>> m_known;  // Per variable, bits fixed, values
    // Per constraint, its revisions in the last start, in order: as a revision depends only on
    // the bounds of the constraint's variables, and the starts of the searches of a call mostly
    // alike, each is taken again from the same bounds
    struct Revision final {
        bool m_made = false;
        std::vector<Interval> m_from;  // Its variables' bounds
        std::vector<std::pair<int, Interval>> m_narrowed;  // Variables narrowed, to what
        bool m_holds = false;
        bool m_ok = false;
    };
    std::vector<std::vector<Revision>> m_revisions;
    std::vector<size_t> m_revised;  // Per constraint, its revisions in this start
    int m_started = 0;  // Starts made
    std::vector<std::pair<int, Interval>>* m_narrowedp = nullptr;  // Recording into, if any

    static bool isEmpty(const Interval& iv) { return iv.first > iv.second; }
    static bool isOne(const Interval& iv, uint64_t v) { return iv.first == v && iv.second == v; }
    static Interval meet(const Interval& a, const Interval& b) {
        return {std::max(a.first, b.first), std::min(a.second, b.second)};
    }
    // Signed order as unsigned, for an interval not crossing the sign boundary
    static bool biased(const Interval& iv, int width, Interval& outr) {
        const uint64_t sign = 1ULL << (width - 1);
        if (iv.first < sign && iv.second >= sign) return false;
        outr = {iv.first ^ sign, iv.second ^ sign};
        return true;
    }

    Interval forward(int n) const {
        const VlNativeNode& node = m_prog.m_nodes[n];
        const uint64_t mask = vlNativeMask(node.m_width);
        if (node.m_op == VlNativeOp::CONST) return {node.m_value, node.m_value};
        if (node.m_op == VlNativeOp::VAR) return m_bounds[node.m_value];
        const Interval a = node.m_args[0] >= 0 ? m_fwd[node.m_args[0]] : Interval{0, 0};
        const Interval b = node.m_args[1] >= 0 ? m_fwd[node.m_args[1]] : Interval{0, 0};
        const Interval c = node.m_args[2] >= 0 ? m_fwd[node.m_args[2]] : Interval{0, 0};
        if (a.first == a.second && b.first == b.second && c.first == c.second) {
            const uint64_t r = m_prog.evalNode(n, a.first, b.first, c.first, 0);
            return {r, r};
        }
        const int aw = node.m_args[0] >= 0 ? m_prog.m_nodes[node.m_args[0]].m_width : 0;
        switch (node.m_op) {
        case VlNativeOp::NOT: return {1 - a.second, 1 - a.first};
        case VlNativeOp::AND:
        case VlNativeOp::BVAND:
            if (node.m_width == 1) return {a.first & b.first, a.second & b.second};
            return {0, std::min(a.second, b.second)};
        case VlNativeOp::OR:
        case VlNativeOp::BVOR:
            if (node.m_width == 1) return {a.first | b.first, a.second | b.second};
            return {std::max(a.first, b.first), mask};
        case VlNativeOp::IMPLIES:
            return {(a.second == 0 || b.first == 1) ? 1ULL : 0ULL,
                    (a.first == 1 && b.second == 0) ? 0ULL : 1ULL};
        case VlNativeOp::ITE:
            if (isOne(a, 1)) return b;
            if (isOne(a, 0)) return c;
            return {std::min(b.first, c.first), std::max(b.second, c.second)};
        case VlNativeOp::EQ:
        case VlNativeOp::DISTINCT: {
            const bool apart = a.second < b.first || b.second < a.first;
            if (node.m_op == VlNativeOp::EQ) return apart ? Interval{0, 0} : Interval{0, 1};
            return apart ? Interval{1, 1} : Interval{0, 1};
        }
        case VlNativeOp::ULT:
        case VlNativeOp::ULE:
        case VlNativeOp::UGT:
        case VlNativeOp::UGE: return compare(node.m_op, a, b);
        case VlNativeOp::SLT:
        case VlNativeOp::SLE:
        case VlNativeOp::SGT:
        case VlNativeOp::SGE: {
            Interval ba, bb;
            if (!biased(a, aw, ba) || !biased(b, aw, bb)) return {0, 1};
            const int off = static_cast<int>(VlNativeOp::SLT) - static_cast<int>(VlNativeOp::ULT);
            return compare(static_cast<VlNativeOp>(static_cast<int>(node.m_op) - off), ba, bb);
        }
        case VlNativeOp::BVADD:
            if (a.second > mask - b.second) return {0, mask};
            return {a.first + b.first, a.second + b.second};
        case VlNativeOp::BVSUB:
            if (a.first < b.second) return {0, mask};
            return {a.first - b.second, a.second - b.first};
        case VlNativeOp::BVMUL:
            if (b.second && a.second > mask / b.second) return {0, mask};
            return {a.first * b.first, a.second * b.second};
        case VlNativeOp::BVUDIV:
            if (b.first == 0) return {0, mask};
            return {a.first / b.second, a.second / b.first};
        case VlNativeOp::BVUREM:
            if (b.first == 0) return {0, mask};
            return {0, std::min(a.second, b.second - 1)};
        case VlNativeOp::BVLSHR:
            if (b.first != b.second || b.first >= static_cast<uint64_t>(aw)) return {0, mask};
            return {a.first >> b.first, a.second >> b.first};
        case VlNativeOp::BVSHL:
            if (b.first != b.second || b.first >= static_cast<uint64_t>(aw)
                || a.second > (mask >> b.first)) {
                return {0, mask};
            }
            return {a.first << b.first, a.second << b.first};
        case VlNativeOp::ZEXT: return a;
        case VlNativeOp::EXTRACT:
            if (node.m_value == 0 && a.second <= mask) return a;
            return {0, mask};
        case VlNativeOp::CONCAT: {
            const int bw = m_prog.m_nodes[node.m_args[1]].m_width;
            return {(a.first << bw) | b.first, (a.second << bw) | b.second};
        }
        default: return {0, mask};
        }
    }
    static Interval compare(VlNativeOp op, const Interval& a, const Interval& b) {
        switch (op) {
        case VlNativeOp::ULT:
            return {a.second < b.first ? 1ULL : 0ULL, a.first >= b.second ? 0ULL : 1ULL};
        case VlNativeOp::ULE:
            return {a.second <= b.first ? 1ULL : 0ULL, a.first > b.second ? 0ULL : 1ULL};
        case VlNativeOp::UGT: return compare(VlNativeOp::ULT, b, a);
        default: return compare(VlNativeOp::ULE, b, a);
        }
    }
    // Narrow the operands of a compare 'a OP b' known to hold
    static void narrowCompare(VlNativeOp op, Interval& a, Interval& b) {
        switch (op) {
        case VlNativeOp::ULT:
            if (b.second == 0) {
                a = {1, 0};
                return;
            }
            a.second = std::min(a.second, b.second - 1);
            if (a.first == ~0ULL) {
                b = {1, 0};
                return;
            }
            b.first = std::max(b.first, a.first + 1);
            return;
        case VlNativeOp::ULE:
            a.second = std::min(a.second, b.second);
            b.first = std::max(b.first, a.first);
            return;
        case VlNativeOp::UGT: narrowCompare(VlNativeOp::ULT, b, a); return;
        default: narrowCompare(VlNativeOp::ULE, b, a); return;
        }
    }
    static VlNativeOp negate(VlNativeOp op) {
        switch (op) {
        case VlNativeOp::ULT: return VlNativeOp::UGE;
        case VlNativeOp::ULE: return VlNativeOp::UGT;
        case VlNativeOp::UGT: return VlNativeOp::ULE;
        default: return VlNativeOp::ULT;
        }
    }
    // Narrow the operands' targets from the node's; false if one is left empty
    bool backward(int n) {
        const VlNativeNode& node = m_prog.m_nodes[n];
        const Interval t = m_target[n];
        if (isEmpty(t)) return false;
        const int an = node.m_args[0];
        const int bn = node.m_args[1];
        const int cn = node.m_args[2];
        const auto narrow = [&](int arg, const Interval& iv) {
            m_target[arg] = meet(m_target[arg], iv);
            return !isEmpty(m_target[arg]);
        };
        const uint64_t mask = vlNativeMask(node.m_width);
        switch (node.m_op) {
        case VlNativeOp::NOT: return narrow(an, {1 - t.second, 1 - t.first});
        case VlNativeOp::AND:
        case VlNativeOp::BVAND:
            if (node.m_width != 1) return true;
            if (isOne(t, 1)) return narrow(an, {1, 1}) && narrow(bn, {1, 1});
            if (isOne(t, 0) && isOne(m_target[an], 1)) return narrow(bn, {0, 0});
            if (isOne(t, 0) && isOne(m_target[bn], 1)) return narrow(an, {0, 0});
            return true;
        case VlNativeOp::OR:
        case VlNativeOp::BVOR:
            if (node.m_width != 1) return true;
            if (isOne(t, 0)) return narrow(an, {0, 0}) && narrow(bn, {0, 0});
            if (isOne(t, 1) && isOne(m_target[an], 0)) return narrow(bn, {1, 1});
            if (isOne(t, 1) && isOne(m_target[bn], 0)) return narrow(an, {1, 1});
            return true;
        case VlNativeOp::IMPLIES:
            if (isOne(t, 0)) return narrow(an, {1, 1}) && narrow(bn, {0, 0});
            if (isOne(t, 1) && isOne(m_target[an], 1)) return narrow(bn, {1, 1});
            if (isOne(t, 1) && isOne(m_target[bn], 0)) return narrow(an, {0, 0});
            return true;
        case VlNativeOp::ITE: {
            const Interval tb = meet(m_target[bn], t);
            const Interval tc = meet(m_target[cn], t);
            if (isEmpty(tb) && !narrow(an, {0, 0})) return false;
            if (isEmpty(tc) && !narrow(an, {1, 1})) return false;
            if (isOne(m_target[an], 1)) return narrow(bn, t);
            if (isOne(m_target[an], 0)) return narrow(cn, t);
            return true;
        }
        case VlNativeOp::EQ:
        case VlNativeOp::DISTINCT: {
            const bool equal = isOne(t, node.m_op == VlNativeOp::EQ ? 1 : 0);
            if (equal) {
                const Interval both = meet(m_target[an], m_target[bn]);
                return narrow(an, both) && narrow(bn, both);
            }
            if (!isOne(t, node.m_op == VlNativeOp::EQ ? 0 : 1)) return true;
            // Not equal: a single value excluded from an end of the other
            for (int k = 0; k < 2; ++k) {
                const Interval one = m_target[k ? bn : an];
                Interval& other = m_target[k ? an : bn];
                if (one.first != one.second) continue;
                if (other.first == one.first) {
                    if (other.first == ~0ULL) return false;
                    ++other.first;
                }
                if (other.second == one.first) {
                    if (other.second == 0) return false;
                    --other.second;
                }
                if (isEmpty(other)) return false;
            }
            return true;
        }
        case VlNativeOp::ULT:
        case VlNativeOp::ULE:
        case VlNativeOp::UGT:
        case VlNativeOp::UGE: {
            if (t.first != t.second) return true;
            Interval a = m_target[an];
            Interval b = m_target[bn];
            narrowCompare(t.first ? node.m_op : negate(node.m_op), a, b);
            return narrow(an, a) && narrow(bn, b);
        }
        case VlNativeOp::SLT:
        case VlNativeOp::SLE:
        case VlNativeOp::SGT:
        case VlNativeOp::SGE: {
            if (t.first != t.second) return true;
            const int aw = m_prog.m_nodes[an].m_width;
            Interval a, b;
            if (!biased(m_target[an], aw, a) || !biased(m_target[bn], aw, b)) return true;
            const int off = static_cast<int>(VlNativeOp::SLT) - static_cast<int>(VlNativeOp::ULT);
            const VlNativeOp op = static_cast<VlNativeOp>(static_cast<int>(node.m_op) - off);
            narrowCompare(t.first ? op : negate(op), a, b);
            if (isEmpty(a) || isEmpty(b)) return false;
            const uint64_t sign = 1ULL << (aw - 1);
            return narrow(an, {a.first ^ sign, a.second ^ sign})
                   && narrow(bn, {b.first ^ sign, b.second ^ sign});
        }
        // t = a + b and t = a - b modulo 2^width: an operand is t less or plus the other where
        // that cannot wrap, which holds whether or not the operation itself wraps
        case VlNativeOp::BVADD: {
            // Where the operands' sum cannot wrap either, t less the other is exact, and not
            // below 0, so an operand is bounded even while the other is not yet a value
            const bool exact = m_fwd[an].second <= mask - m_fwd[bn].second;
            const auto minus = [&](const Interval& o) {  // t - o, if it cannot go below 0
                if (exact && t.second < o.first) return Interval{1, 0};
                if (exact && t.first < o.second) return Interval{0, t.second - o.first};
                return t.first >= o.second ? Interval{t.first - o.second, t.second - o.first}
                                           : Interval{0, mask};
            };
            return narrow(an, minus(m_target[bn])) && narrow(bn, minus(m_target[an]));
        }
        case VlNativeOp::BVSUB: {
            const Interval b = m_target[bn];
            if (t.second <= mask - b.second
                && !narrow(an, {t.first + b.first, t.second + b.second})) {
                return false;
            }
            const Interval a = m_target[an];
            if (a.first >= t.second) return narrow(bn, {a.first - t.second, a.second - t.first});
            return true;
        }
        case VlNativeOp::BVMUL: {
            for (int k = 0; k < 2; ++k) {
                const Interval c = m_target[k ? an : bn];
                const Interval o = m_target[k ? bn : an];
                if (c.first != c.second || c.first == 0) continue;
                if (o.second && o.second > mask / c.first) continue;  // May wrap
                if (!narrow(k ? bn : an,
                            {(t.first + c.first - 1) / c.first, t.second / c.first})) {
                    return false;
                }
            }
            return true;
        }
        case VlNativeOp::BVLSHR: {
            // t = a >> k: a is t shifted back, with any low bits
            const Interval k = m_target[bn];
            if (k.first != k.second || k.first >= static_cast<uint64_t>(node.m_width)) {
                return true;
            }
            if (t.first > (mask >> k.first)) return false;
            const uint64_t hi = t.second > (mask >> k.first)
                                    ? mask
                                    : (t.second << k.first) | vlNativeMask(k.first);
            return narrow(an, {t.first << k.first, hi});
        }
        case VlNativeOp::ZEXT: {
            const uint64_t amask = vlNativeMask(m_prog.m_nodes[an].m_width);
            if (t.first > amask) return false;
            return narrow(an, {t.first, std::min(t.second, amask)});
        }
        case VlNativeOp::EXTRACT:
            if (node.m_value == 0 && m_target[an].second <= mask) return narrow(an, t);
            return true;
        default: return true;
        }
    }

public:
    explicit VlNativeBounds(const VlNativeProgram& prog)
        : m_prog{prog}
        , m_origins(prog.m_varWidths.size(), NATIVE_NO_ORIGIN)
        , m_fwd(prog.m_nodes.size())
        , m_target(prog.m_nodes.size())
        , m_varRoots(prog.m_varWidths.size())
        , m_holdsFrom(prog.m_roots.size(), NATIVE_NO_ORIGIN)
        , m_queued(prog.m_roots.size(), false)
        , m_active(prog.m_roots.size(), false)
        , m_known(prog.m_varWidths.size(), {0, 0})
        , m_revisions(prog.m_roots.size())
        , m_revised(prog.m_roots.size()) {
        for (const int width : prog.m_varWidths) m_bounds.emplace_back(0, vlNativeMask(width));
    }
    // As constructed, keeping the storage
    void reset() {
        for (size_t v = 0; v < m_bounds.size(); ++v) {
            m_bounds[v] = {0, vlNativeMask(m_prog.m_varWidths[v])};
            m_origins[v] = NATIVE_NO_ORIGIN;
            m_varRoots[v].clear();
            m_known[v] = {0, 0};
        }
        m_trail.clear();
        m_culprits.clear();
        std::fill(m_holdsFrom.begin(), m_holdsFrom.end(), NATIVE_NO_ORIGIN);
        m_holding.clear();
        std::fill(m_queued.begin(), m_queued.end(), false);
        std::fill(m_active.begin(), m_active.end(), false);
    }
    // A variable's bound before propagation, kept to the bits constraints fix; false if empty
    bool initial(int v, uint64_t mask, uint64_t value, const Interval& iv) {
        m_known[v] = {mask, value};
        m_bounds[v] = known(v, meet(m_bounds[v], iv));
        return !isEmpty(m_bounds[v]);
    }
    void addConstraint(int c) {
        m_active[c] = true;
        for (const int v : m_prog.m_rootVars[c]) m_varRoots[v].push_back(c);
    }
    const Interval& bound(int v) const { return m_bounds[v]; }
    const std::vector<int>& constraintsOf(int v) const { return m_varRoots[v]; }
    size_t mark() const { return m_trail.size(); }
    void undo(size_t mark) {
        while (m_trail.size() > mark) {
            const Narrowed& narrowed = m_trail.back();
            m_bounds[narrowed.m_var] = narrowed.m_prior;
            m_origins[narrowed.m_var] = narrowed.m_priorOrigin;
            m_trail.pop_back();
        }
        while (!m_holding.empty() && m_holdsFrom[m_holding.back()] > mark) {
            m_holdsFrom[m_holding.back()] = NATIVE_NO_ORIGIN;
            m_holding.pop_back();
        }
    }
    // The trail position where the variable's bound was last narrowed, or NATIVE_NO_ORIGIN
    size_t origin(int v) const { return m_origins[v]; }
    // The constraints that narrowed bounds in the last propagation, and the one at fault
    const std::vector<int>& culprits() const { return m_culprits; }
    // Narrow a variable and propagate; false on a wipe-out
    bool narrow(int v, const Interval& iv) {
        m_queue.clear();
        m_culprits.clear();
        if (!setBound(v, iv, m_queue)) return false;
        return run(m_queue, NATIVE_REVISIONS + static_cast<int>(m_queue.size()));
    }
    // Propagate through all the constraints added
    bool start() {
        std::vector<int> queue;
        for (size_t c = 0; c < m_queued.size(); ++c) {
            if (!m_active[c]) continue;
            m_queued[c] = true;
            queue.push_back(static_cast<int>(c));
        }
        std::fill(m_revised.begin(), m_revised.end(), 0);
        // Not recorded in the first, as most calls make one
        return run(queue, NATIVE_REVISIONS + static_cast<int>(queue.size()), m_started++ > 0);
    }
    static constexpr int NATIVE_REVISIONS = 4096;  // Revisions one narrowing requeues

private:
    // Revise the constraints queued, as they requeue others, up to the revisions given
    bool run(std::vector<int>& queue, int revisions, bool recalled = false) {
        for (size_t i = 0; i < queue.size(); ++i) {
            const int c = queue[i];
            m_queued[c] = false;
            if (--revisions < 0) continue;  // Enough: what is left is checked on assignment
            const size_t before = m_trail.size();
            const bool ok = recalled ? recall(c, queue) : revise(c, queue);
            if (!ok || m_trail.size() != before) m_culprits.push_back(c);
            if (!ok) {
                for (size_t j = i + 1; j < queue.size(); ++j) m_queued[queue[j]] = false;
                return false;
            }
        }
        return true;
    }
    // The bound kept to the variable's fixed bits: its ends moved to the nearest values
    // having them, with the free bits counted up or down past the fixed ones
    Interval known(int v, Interval iv) const {
        const uint64_t m = m_known[v].first;
        const uint64_t k = m_known[v].second;
        if (!m || isEmpty(iv)) return iv;
        const uint64_t vmask = vlNativeMask(m_prog.m_varWidths[v]);
        uint64_t lo = (iv.first & ~m) | k;
        if (lo < iv.first) {
            const uint64_t up = ((iv.first | m) + 1) & ~m & vmask;
            if (!up) return {1, 0};
            lo = up | k;
        }
        uint64_t hi = (iv.second & ~m) | k;
        if (hi > iv.second) {
            const uint64_t free = iv.second & ~m;
            if (!free) return {1, 0};
            hi = ((free - 1) & ~m) | k;
        }
        return {lo, hi};
    }
    bool setBound(int v, const Interval& iv, std::vector<int>& queue) {
        const Interval nb = known(v, meet(m_bounds[v], iv));
        if (isEmpty(nb)) return false;
        if (nb == m_bounds[v]) return true;
        if (m_narrowedp) m_narrowedp->emplace_back(v, nb);
        m_trail.push_back({v, m_bounds[v], m_origins[v]});
        m_origins[v] = m_trail.size() - 1;
        m_bounds[v] = nb;
        for (const int c : m_varRoots[v]) {
            if (!m_queued[c] && m_holdsFrom[c] == NATIVE_NO_ORIGIN) {
                m_queued[c] = true;
                queue.push_back(c);
            }
        }
        return true;
    }
    // Revise as recorded where from the same bounds, else revise and record it
    bool recall(int c, std::vector<int>& queue) {
        if (m_holdsFrom[c] != NATIVE_NO_ORIGIN) return true;  // Narrowing none
        std::vector<Revision>& revs = m_revisions[c];
        if (revs.size() <= m_revised[c]) revs.resize(m_revised[c] + 1);
        Revision& rev = revs[m_revised[c]++];
        const std::vector<int>& vars = m_prog.m_rootVars[c];
        bool same = rev.m_made;
        for (size_t k = 0; same && k < vars.size(); ++k) same = rev.m_from[k] == m_bounds[vars[k]];
        if (same) {
            if (rev.m_holds) {
                m_holdsFrom[c] = m_trail.size();
                m_holding.push_back(c);
            }
            for (const auto& narrowed : rev.m_narrowed) {
                setBound(narrowed.first, narrowed.second, queue);
            }
            return rev.m_ok;
        }
        rev.m_made = true;
        rev.m_from.clear();
        for (const int v : vars) rev.m_from.push_back(m_bounds[v]);
        rev.m_narrowed.clear();
        m_narrowedp = &rev.m_narrowed;
        rev.m_ok = revise(c, queue);
        m_narrowedp = nullptr;
        rev.m_holds = m_holdsFrom[c] != NATIVE_NO_ORIGIN;
        return rev.m_ok;
    }
    bool revise(int c, std::vector<int>& queue) {
        if (m_holdsFrom[c] != NATIVE_NO_ORIGIN) return true;  // Narrowing none
        const std::vector<int>& cone = m_prog.m_cones[c];
        for (const int n : cone) {
            m_fwd[n] = forward(n);
            m_target[n] = m_fwd[n];
        }
        const int root = m_prog.m_roots[c];
        if (isOne(m_fwd[root], 1)) {  // Holding throughout the bounds, which only narrow
            m_holdsFrom[c] = m_trail.size();
            m_holding.push_back(c);
            return true;
        }
        m_target[root] = meet(m_target[root], {1, 1});
        for (size_t i = cone.size(); i-- > 0;) {
            const int n = cone[i];
            if (!backward(n)) return false;
            if (m_prog.m_nodes[n].m_op == VlNativeOp::VAR
                && !setBound(static_cast<int>(m_prog.m_nodes[n].m_value), m_target[n], queue)) {
                return false;
            }
        }
        return true;
    }
};

static constexpr int NATIVE_ENUM_WIDTH = 8;  // Variables this narrow have all values tried
static constexpr int NATIVE_DRAWS = 64;  // Draws of a wider variable before backtracking
static constexpr int NATIVE_BUDGET = 4096;  // Value choices of one search before giving up
static constexpr int NATIVE_BUDGET_PER_VAR = 16;  // Further value choices per variable
static constexpr int NATIVE_RESTART_STEPS = 256;  // Steps before the first restart, plus 2/var
static constexpr int NATIVE_SOFT_SEARCHES = 32;  // Searches relaxing soft constraints
static constexpr int NATIVE_REPAIR_CHANGES = 128;  // Values a repair may change from the seed
static constexpr uint8_t NATIVE_SOFT_FAILS = 4;  // Failed repairs in a row before skipping
static constexpr uint32_t NATIVE_SOFT_RETRY_EVERY = 16;  // Skipped ones are tried this often
static constexpr size_t NATIVE_SOFT_RECORDS = 4096;  // Layouts remembered
static constexpr uint64_t NATIVE_EXACT_SPACE = 4096;  // Assignments enumerated for uniformity
static constexpr size_t NATIVE_CACHED_NODES = 1 << 20;  // Nodes of constraint sets remembered

// Uniform in [0, n], for any n
static uint64_t vlNativeBelowEq(VlRNG& rngr, uint64_t n) {
    if (n == ~0ULL) return rngr.rand64();
    const uint64_t range = n + 1;
    const uint64_t limit = ~0ULL - (~0ULL % range);
    uint64_t r;
    do { r = rngr.rand64(); } while (r >= limit);
    return r % range;
}
static uint64_t vlNativePick(VlRNG& rngr, const VlNativeIntervals& intervals) {
    uint64_t total = 0;  // Values in all intervals
    for (const auto& iv : intervals) {
        const uint64_t count = iv.second - iv.first + 1;  // 0 for all 2^64 values
        if (!count || total + count < total) {
            // Over 2^64 values, as only near a full 64-bit range: an interval, then within it
            const auto& pick = intervals[vlNativeBelowEq(rngr, intervals.size() - 1)];
            return pick.first + vlNativeBelowEq(rngr, pick.second - pick.first);
        }
        total += count;
    }
    uint64_t r = vlNativeBelowEq(rngr, total - 1);
    for (const auto& iv : intervals) {
        const uint64_t count = iv.second - iv.first + 1;
        if (r < count) return iv.first + r;
        r -= count;
    }
    return intervals.back().second;
}
static bool vlNativeContains(const VlNativeIntervals& intervals, uint64_t x) {
    return std::any_of(
        intervals.begin(), intervals.end(),
        [x](const std::pair<uint64_t, uint64_t>& iv) { return iv.first <= x && x <= iv.second; });
}
static uint64_t vlNativeCount(const VlNativeIntervals& intervals) {
    uint64_t total = 0;  // Saturating
    for (const auto& iv : intervals) {
        const uint64_t count = iv.second - iv.first + 1;
        if (!count || total + count < total) return ~0ULL;
        total += count;
    }
    return total;
}

}  // namespace

// Parsed constraint sets, by their text; accessed under the solver session's mutex
static std::unordered_map<size_t, std::shared_ptr<const VlNativeProgram>> s_nativePrograms;
static size_t s_nativeCachedNodes = 0;  // Their nodes
// Per layout of variables and constraints, the last of them parsed
static std::unordered_map<size_t, std::shared_ptr<const VlNativeProgram>> s_nativeLasts;
// Per layout of variables and constraints, the repairs of each soft constraint failed in a row,
// so one that keeps failing, as a dist pick the hard constraints exclude, is mostly not tried;
// and so the searches with all of them, as where dist picks are rarely all met
struct VlNativeSoftRecord final {
    std::vector<uint8_t> m_fails;  // Per soft constraint
    uint8_t m_allFails = 0;
    uint32_t m_calls = 0;
};
static std::unordered_map<size_t, VlNativeSoftRecord> s_nativeSoftRecords;
// Per layout, the last variable order made, and what it was made from
struct VlNativeOrder final {
    std::vector<int> m_from;
    std::vector<int> m_order;
};
static std::unordered_map<size_t, VlNativeOrder> s_nativeOrders;

// Whether VERILATOR_SOLVER_NATIVE leaves randomize() to the solver alone
static bool nativeDisabled() {
    static const bool disabled = [] {
        const char* const envp = std::getenv("VERILATOR_SOLVER_NATIVE");
        return envp && std::string{envp} == "0";
    }();
    return disabled;
}

static uint64_t readVarValueU64(const void* datap, int width);

static void writeVarValueU64(void* datap, int width, uint64_t value) {
    if (width <= VL_BYTESIZE) {
        *static_cast<CData*>(datap) = static_cast<CData>(value);
    } else if (width <= VL_SHORTSIZE) {
        *static_cast<SData*>(datap) = static_cast<SData>(value);
    } else if (width <= VL_IDATASIZE) {
        *static_cast<IData*>(datap) = static_cast<IData>(value);
    } else {
        *static_cast<QData*>(datap) = value;
    }
}

// With VERILATOR_SOLVER_NATIVE_TRACE set, why a randomize() went to the solver
static bool nativeTrace(const std::string& why) {
    static const bool trace = std::getenv("VERILATOR_SOLVER_NATIVE_TRACE");
    if (trace) VL_PRINTF_MT("%%Info: randomize() not solved in process: %s\n", why.c_str());
    return false;
}

bool VlRandomizer::nextNative(VlRNG& rngr) {
    if (nativeDisabled() || solverSamples()) return false;
    if (!m_randcVarNames.empty()) return nativeTrace("randc");
    // Scalars, and each element of an array as a variable of its own, named as 'a[i][j]'
    std::vector<std::pair<std::string, int>> vars;
    std::vector<std::string> bases;  // Per variable, the variable or array it is of
    std::vector<void*> datas;  // Per variable, its storage
    std::vector<bool> frozen;  // Keeping its value, as with rand_mode off
    std::unordered_map<std::string, int> arrayWidths;  // Per array, of its elements
    for (const auto& var : m_vars) {
        if (var.second->width() > 64) return nativeTrace("wide " + var.first);
        const bool isFrozen = isFrozenVar(var.first, *var.second);
        if (var.second->dimension() == 0) {
            vars.emplace_back(var.first, var.second->width());
            bases.push_back(var.first);
            datas.push_back(var.second->datap(0));
            frozen.push_back(isFrozen);
            continue;
        }
        arrayWidths.emplace(var.first, var.second->width());
        for (int i = 0;; ++i) {
            const auto it = m_arr_vars.find(generateKey(var.first, i));
            if (it == m_arr_vars.end()) break;
            const ArrayInfo& info = *it->second;
            std::string name = var.first;
            for (size_t d = 0; d < info.m_indices.size(); ++d) {
                if (info.m_idxWidths[d] > 32) return nativeTrace("wide index " + var.first);
                name += '[' + std::to_string(info.m_indices[d]) + ']';
            }
            vars.emplace_back(name, var.second->width());
            bases.push_back(var.first);
            datas.push_back(info.m_datap);
            frozen.push_back(isFrozen);
        }
    }
    std::vector<std::string> constraints = m_constraints;
    // Elements to be distinct, as named by unique constraints
    const std::vector<std::string> uniqueExprs = buildUniqueExprs();
    constraints.insert(constraints.end(), uniqueExprs.begin(), uniqueExprs.end());
    // Each enum variable, or element of an array of them, to one of the enum's names, unless
    // it keeps its value
    for (size_t v = 0; v < vars.size() && !m_enumRanges.empty(); ++v) {
        const auto rangeIt = m_enumRanges.find(bases[v]);
        if (rangeIt == m_enumRanges.end() || frozen[v]) continue;
        std::string range = rangeIt->second;
        const std::string& name = vars[v].first;
        for (size_t pos = 0; (pos = range.find("__Ve", pos)) != std::string::npos;
             pos += name.size()) {
            range.replace(pos, 4, name);
        }
        constraints.push_back(std::move(range));
    }
    const size_t nhard = constraints.size();
    constraints.insert(constraints.end(), m_softConstraints.begin(), m_softConstraints.end());
    size_t key = std::hash<size_t>{}(nhard);
    const auto mixNum
        = [&key](size_t num) { key ^= num + 0x9e3779b97f4a7c15ULL + (key << 6) + (key >> 2); };
    const auto mix = [&](const std::string& str) { mixNum(std::hash<std::string>{}(str)); };
    for (const auto& var : vars) mix(var.first + ':' + std::to_string(var.second));
    mix(std::to_string(m_softConstraints.size()));
    // Where the hard constraints were written, so classes alike in the rest share no records
    for (const ConstraintLine& line : m_constraints_line) {
        mixNum(std::hash<const char*>{}(line.m_filename) ^ line.m_linenum);
    }
    const size_t layout = key;  // Of the variables and constraints, alike across calls
    for (const std::string& constraint : constraints) mix(constraint);
    // State values in the text, as dist picks are, can make each call's set a new one, which
    // then takes what has not changed from the last one of the layout
    std::shared_ptr<const VlNativeProgram> progp;
    const auto it = s_nativePrograms.find(key);
    if (it != s_nativePrograms.end()) {
        progp = it->second;
    } else {
        const auto lastIt = s_nativeLasts.find(layout);
        progp = std::make_shared<const VlNativeProgram>(
            vars, arrayWidths, std::move(constraints), nhard,
            lastIt == s_nativeLasts.end() ? nullptr : lastIt->second.get());
        s_nativeCachedNodes += progp->m_nodes.size();
        if (s_nativeCachedNodes > NATIVE_CACHED_NODES) {
            s_nativePrograms.clear();
            s_nativeLasts.clear();
            s_nativeCachedNodes = progp->m_nodes.size();
        }
        s_nativePrograms.emplace(key, progp);
        if (progp->m_ok) s_nativeLasts[layout] = progp;
    }
    const VlNativeProgram& prog = *progp;
    if (!prog.m_ok) return nativeTrace("unsupported term near: " + prog.m_failure);
    // The free elements the constraints name, stored nowhere
    for (size_t v = vars.size(); v < prog.m_varNames.size(); ++v) {
        vars.emplace_back(prog.m_varNames[v], prog.m_varWidths[v]);
        bases.push_back(prog.m_varNames[v].substr(0, prog.m_varNames[v].find('[')));
        datas.push_back(nullptr);
        frozen.push_back(false);
    }
    const int nvars = static_cast<int>(vars.size());

    // Assignment order: solve-before layers, then narrower variables first
    std::vector<int> rank(nvars, 0);
    {
        std::vector<std::vector<std::string>> layers;
        if (!m_solveBefore.empty() && !buildSolveLayers(layers)) return false;
        // Each layer as late as the variables solved after it allow, so variables solved before
        // none, as those in no layer, go together in the last, after those they are defined by
        std::unordered_map<std::string, std::vector<std::string>> afters;
        for (const auto& pair : m_solveBefore) afters[pair.first].push_back(pair.second);
        const int last = std::max(static_cast<int>(layers.size()) - 1, 0);
        std::unordered_map<std::string, int> layerOf;
        for (size_t l = layers.size(); l-- > 0;) {
            for (const std::string& name : layers[l]) {
                int late = last;
                for (const std::string& after : afters[name]) {
                    const auto it = layerOf.find(after);
                    if (it != layerOf.end()) late = std::min(late, it->second - 1);
                }
                layerOf.emplace(name, late);
            }
        }
        for (int v = 0; v < nvars; ++v) {
            const auto it = layerOf.find(bases[v]);
            rank[v] = it == layerOf.end() ? last : it->second;
        }
    }
    // Within a layer, after the variables an equality defines it from, the variable sharing the
    // most constraints with those before it, then the narrowest, so that related variables are
    // assigned together, conflicts jump back only over them, and defined ones are found by
    // propagation rather than drawn
    // Groups of variables sharing constraints, by union-find; each is searched on its own, as
    // no constraint reads variables of two
    std::vector<int> groupOf(nvars);
    {
        for (int v = 0; v < nvars; ++v) groupOf[v] = v;
        const auto find = [&](int v) {
            while (groupOf[v] != v) v = groupOf[v] = groupOf[groupOf[v]];
            return v;
        };
        for (const std::vector<int>& cvars : prog.m_rootVars) {
            for (const int v : cvars) groupOf[find(v)] = find(cvars[0]);
        }
        for (int v = 0; v < nvars; ++v) groupOf[v] = find(v);
    }
    std::vector<int> order;
    order.reserve(nvars);
    {
        std::vector<int> pending(nvars, 0);  // Variables defining it not yet ordered
        std::vector<std::vector<int>> defines(nvars);  // Per variable, those it helps define
        // The variable an equality side is, maybe extended or plus or less a term, or -1
        const std::function<int(int)> sideVar = [&](int n) {
            const VlNativeNode& node = prog.m_nodes[n];
            if (node.m_op == VlNativeOp::VAR) return static_cast<int>(node.m_value);
            if (node.m_op == VlNativeOp::ZEXT || node.m_op == VlNativeOp::BVADD
                || node.m_op == VlNativeOp::BVSUB) {
                return sideVar(node.m_args[0]);
            }
            return -1;
        };
        // Equalities, also those implied and conjoined, define their first side's variable;
        // but for those of two variables, of which either follows from the other
        const std::function<void(int, int, int)> define = [&](int c, int n, int guard) {
            const VlNativeNode& node = prog.m_nodes[n];
            if (node.m_op == VlNativeOp::IMPLIES) {
                define(c, node.m_args[1], node.m_args[0]);
            } else if (node.m_op == VlNativeOp::AND || node.m_op == VlNativeOp::BVAND) {
                define(c, node.m_args[0], guard);
                define(c, node.m_args[1], guard);
            } else if (node.m_op == VlNativeOp::EQ) {
                const int v = sideVar(node.m_args[0]);
                if (v < 0 || prog.m_nodes[node.m_args[1]].m_op == VlNativeOp::VAR
                    || prog.reads(node.m_args[1], v)) {
                    return;
                }
                for (const int u : prog.m_rootVars[c]) {
                    if (u == v || !(prog.reads(n, u) || (guard >= 0 && prog.reads(guard, u)))) {
                        continue;
                    }
                    ++pending[v];
                    defines[u].push_back(v);
                }
            }
        };
        for (size_t c = 0; c < prog.m_nhard; ++c) define(static_cast<int>(c), prog.m_roots[c], -1);
        // What the order is made from, which the calls of a layout mostly share
        std::vector<int> from;
        for (int v = 0; v < nvars; ++v) {
            from.push_back(rank[v]);
            from.push_back(static_cast<int>(defines[v].size()));
            from.insert(from.end(), defines[v].begin(), defines[v].end());
        }
        for (const std::vector<int>& cvars : prog.m_rootVars) {
            from.push_back(static_cast<int>(cvars.size()));
            from.insert(from.end(), cvars.begin(), cvars.end());
        }
        if (s_nativeOrders.size() > NATIVE_SOFT_RECORDS) s_nativeOrders.clear();
        VlNativeOrder& last = s_nativeOrders[layout];
        if (last.m_from == from) {
            order = last.m_order;
        } else {
            std::vector<std::vector<int>> varConstraints(nvars);
            for (size_t c = 0; c < prog.m_rootVars.size(); ++c) {
                for (const int v : prog.m_rootVars[c]) {
                    varConstraints[v].push_back(static_cast<int>(c));
                }
            }
            std::vector<int> shared(nvars, 0);  // Constraints with a variable already ordered
            std::vector<bool> touched(prog.m_rootVars.size(), false);
            std::vector<bool> ordered(nvars, false);
            // Lowest first: group, layer, still to be defined, fewer shared, wider, later
            using Entry = std::tuple<int, int, bool, int, int, int>;
            std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> queue;
            const auto push = [&](int v) {
                queue.emplace(groupOf[v], rank[v], pending[v] > 0, -shared[v], vars[v].second, v);
            };
            for (int v = 0; v < nvars; ++v) push(v);
            while (!queue.empty()) {
                const Entry entry = queue.top();
                queue.pop();
                const int v = std::get<5>(entry);
                if (ordered[v] || std::get<2>(entry) != (pending[v] > 0)
                    || -std::get<3>(entry) != shared[v]) {
                    continue;  // Stale
                }
                ordered[v] = true;
                order.push_back(v);
                for (const int c : varConstraints[v]) {
                    if (touched[c]) continue;
                    touched[c] = true;
                    for (const int u : prog.m_rootVars[c]) {
                        if (ordered[u]) continue;
                        ++shared[u];
                        push(u);
                    }
                }
                for (const int u : defines[v]) {
                    if (!--pending[u] && !ordered[u]) push(u);
                }
            }
            last.m_from = std::move(from);
            last.m_order = order;
        }
    }
    std::vector<int> position(nvars);
    for (int i = 0; i < nvars; ++i) position[order[i]] = i;
    // Per group, its first level, then the end of the order
    std::vector<int> groupStarts;
    for (int i = 0; i < nvars; ++i) {
        if (!i || groupOf[order[i]] != groupOf[order[i - 1]]) groupStarts.push_back(i);
    }
    groupStarts.push_back(nvars);

    std::vector<uint64_t> values(prog.m_nodes.size());
    std::vector<uint64_t> varValues(nvars, 0);
    const auto holds = [&](int c) {
        prog.eval(prog.m_cones[c], varValues, values);
        return values[prog.m_roots[c]] != 0;
    };
    // While a variable's values are listed, only its value changes, so a constraint evaluated
    // once in the listing is evaluated again on just the nodes of its cone reading it
    int listings = 0;
    int listing = 0;  // The listing going on, else 0
    std::vector<int> listedIn(prog.m_roots.size(), 0);  // Per constraint, its listing
    const auto evalListed = [&](int c, int v) {
        if (listing && listedIn[c] == listing) {
            prog.eval(prog.m_cones[c], varValues, values, v);
            return;
        }
        prog.eval(prog.m_cones[c], varValues, values);
        if (listing) listedIn[c] = listing;
    };
    std::string deepest;  // Variable a failed search got stuck before
    using Completes = std::vector<std::vector<int>>;
    using Narrows = std::vector<std::vector<std::pair<int, int>>>;
    std::vector<uint64_t> knownMasks(nvars, 0);  // Per variable, its bits constraints fix
    std::vector<uint64_t> knownValues(nvars, 0);  // And their values
    // A constraint checked once the variable last in the order it reads is assigned, as one it
    // completes; narrowing the one before, as one leaving it that variable; and if it reads only
    // that one, narrowing its domain. False if it cannot hold
    const auto place = [&](int c, Completes& completes, Narrows& narrows,
                           std::vector<VlNativeIntervals>& domains) {
        const std::vector<int>& cvars = prog.m_rootVars[c];
        if (cvars.empty()) return holds(c);
        int last = cvars[0];
        int before = -1;  // Assigned just before the last one
        for (const int v : cvars) {
            if (position[v] > position[last]) {
                before = last;
                last = v;
            } else if (v != last && (before < 0 || position[v] > position[before])) {
                before = v;
            }
        }
        completes[last].push_back(c);
        if (before >= 0) narrows[before].emplace_back(c, last);
        if (cvars.size() > 1) return true;
        if (c < static_cast<int>(prog.m_nhard)
            && !prog.fixedBits(prog.m_roots[c], last, knownMasks[last], knownValues[last])) {
            return false;
        }
        prog.eval(prog.m_cones[c], varValues, values);
        domains[last] = VlNativeProgram::intersect(domains[last],
                                                   prog.allowed(prog.m_roots[c], last, values));
        return !domains[last].empty();
    };
    // Placed once for every search, the hard constraints, first in each variable's lists
    Completes hardCompletes(nvars);
    Narrows hardNarrows(nvars);
    std::vector<VlNativeIntervals> hardDomains(nvars);  // Per variable, its own values
    for (int v = 0; v < nvars; ++v) {
        if (frozen[v]) {
            const uint64_t value = readVarValueU64(datas[v], vars[v].second);
            hardDomains[v] = {{value, value}};
        } else {
            hardDomains[v] = {{0, vlNativeMask(vars[v].second)}};
        }
    }
    bool hardOk = true;
    for (size_t c = 0; c < prog.m_nhard && hardOk; ++c) {
        hardOk = place(static_cast<int>(c), hardCompletes, hardNarrows, hardDomains);
    }
    // Solve with the soft constraints that are on, and if prefer, the values that meet the
    // others tried first, within the budget of value choices, starting from the values seeded if
    // any, searching the one group given or else all; true if solved
    const int fullBudget = NATIVE_BUDGET + NATIVE_BUDGET_PER_VAR * nvars;
    // Bounds of every variable, narrowed through the constraints as values are assigned
    VlNativeBounds bounds{prog};
    const auto solve = [&](const std::vector<bool>& softOn, bool prefer, int& budget,
                           const std::vector<uint64_t>* seedp, int group) {
        if (!hardOk) return false;
        const size_t nconstraints = prog.m_roots.size();
        // Those of other groups are left out, as no constraint reads variables of two
        const auto searched = [&](size_t c) {
            const std::vector<int>& cvars = prog.m_rootVars[c];
            return group < 0 || cvars.empty() || groupOf[cvars[0]] == group;
        };
        // As the hard ones, the soft constraints on, and per variable, the others preferred
        Completes completes(nvars);
        Narrows narrows(nvars);
        std::vector<VlNativeIntervals> domains = hardDomains;
        std::vector<std::vector<int>> prefers(nvars);
        for (size_t c = prog.m_nhard; c < nconstraints; ++c) {
            const std::vector<int>& cvars = prog.m_rootVars[c];
            if (!searched(c)) continue;
            if (softOn[c - prog.m_nhard]) {
                if (!place(static_cast<int>(c), completes, narrows, domains)) return false;
            } else if (prefer && !cvars.empty()) {
                prefers[*std::max_element(cvars.begin(), cvars.end(), [&](int a, int b) {
                    return position[a] < position[b];
                })].push_back(static_cast<int>(c));
            }
        }
        bounds.reset();
        for (size_t c = 0; c < nconstraints; ++c) {
            if ((c < prog.m_nhard || softOn[c - prog.m_nhard]) && searched(c)) {
                bounds.addConstraint(static_cast<int>(c));
            }
        }
        for (int v = 0; v < nvars; ++v) {
            if (group >= 0 && groupOf[v] != group) continue;
            if (!bounds.initial(v, knownMasks[v], knownValues[v],
                                {domains[v].front().first, domains[v].back().second})) {
                return false;
            }
        }
        if (!bounds.start()) return false;
        const size_t startMark = bounds.mark();  // Before it, bounds before any assignment
        // The variable's own values within its bounds
        const auto boundedDomain
            = [&](int v) { return VlNativeProgram::intersect(domains[v], {bounds.bound(v)}); };
        // Per level, the earlier levels whose values its rejected values conflicted with
        std::vector<std::vector<int>> conflicts(nvars);
        std::vector<size_t> marks(nvars);  // Per level, the bounds before its assignment
        // A constraint's earlier variables, and the earlier levels whose assignments narrowed
        // the bounds of its later ones, as the conflict the level has with them
        const auto conflict = [&](int level, int c) {
            for (const int u : prog.m_rootVars[c]) {
                if (position[u] < level) {
                    conflicts[level].push_back(position[u]);
                    continue;
                }
                const size_t from = bounds.origin(u);
                if (from == NATIVE_NO_ORIGIN || from < startMark) continue;
                const int by
                    = static_cast<int>(std::upper_bound(marks.begin(), marks.begin() + level, from)
                                       - marks.begin())
                      - 1;
                if (by >= 0 && by < level) conflicts[level].push_back(by);
            }
        };
        // A value of a variable is kept only if the constraints it completes hold, and those
        // it leaves with one variable to assign still allow that variable some value
        const auto consistent = [&](int v, int level) {
            for (const Completes* const csp : {&hardCompletes, &completes}) {
                for (const int c : (*csp)[v]) {
                    evalListed(c, v);
                    if (!values[prog.m_roots[c]]) {
                        conflict(level, c);
                        return false;
                    }
                }
            }
            for (const Narrows* const nsp : {&hardNarrows, &narrows}) {
                for (const auto& cu : (*nsp)[v]) {
                    evalListed(cu.first, v);
                    const auto& bound = bounds.bound(cu.second);
                    if (!VlNativeProgram::meet(
                            domains[cu.second],
                            prog.allowed(prog.m_roots[cu.first], cu.second, values), bound.first,
                            bound.second)) {
                        conflict(level, cu.first);
                        return false;
                    }
                }
            }
            return true;
        };
        // Depth-first over the order; per level of an enumerated variable, its values not yet
        // tried, and those tried that only its preferences exclude. A level left without values
        // jumps back to the latest level it conflicted with, which takes on its other conflicts.
        std::vector<std::vector<uint64_t>> untried(nvars);
        std::vector<std::vector<uint64_t>> unpreferred(nvars);
        const auto preferred
            = [&](int v) { return std::all_of(prefers[v].begin(), prefers[v].end(), holds); };
        // Assign the value, narrowing the bounds through the constraints; false on a conflict.
        // Checked if found consistent already, at the bounds the level started with
        int changes = NATIVE_REPAIR_CHANGES;  // Of a repair, values other than the seed's
        const auto assign = [&](int v, int level, uint64_t x, bool checked) {
            --budget;  // Each value tried
            if (seedp && x != (*seedp)[v]) --changes;
            varValues[v] = x;
            if (!checked && !consistent(v, level)) return false;
            if (bounds.narrow(v, {x, x})) return true;
            // Each constraint narrowing on the way to the wipe-out took part in it
            for (const int c : bounds.culprits()) conflict(level, c);
            bounds.undo(marks[level]);
            return false;
        };
        int deepestLevel = -1;
        int level = 0;
        bool entering = true;
        // Per variable, its value when last assigned, which it takes again after a jump back
        // if it still can, so choices the conflict did not involve stay as they were
        std::vector<bool> hasSaved(nvars, seedp);
        std::vector<uint64_t> saved = seedp ? *seedp : std::vector<uint64_t>(nvars);
        int probes = 0;  // Probes made
        std::vector<int> sampledIn(nvars, 0);  // Per variable, the last probe sampling it
        if (seedp) varValues = *seedp;  // Of the groups not searched
        for (size_t g = 0; g + 1 < groupStarts.size(); ++g) {
            const int first = groupStarts[g];
            const int end = groupStarts[g + 1];
            if (group >= 0 && groupOf[order[first]] != group) continue;
            // Restarts from the group's first level, as a search that does not go through
            // quickly tends to stay stuck below an early choice; each after twice as many steps
            // as the last
            int window = NATIVE_RESTART_STEPS + 2 * (end - first);
            int restartAt = budget - window;
            level = first;
            entering = true;
            while (level < end) {
                if (--budget < 0 || changes < 0) return false;
                if (budget < restartAt) {
                    window *= 2;
                    restartAt = budget - window;
                    bounds.undo(marks[first]);
                    level = first;
                    entering = true;
                    for (int l = first; l < end; ++l) {
                        hasSaved[order[l]] = seedp;
                        if (seedp) saved[order[l]] = (*seedp)[order[l]];
                    }
                }
                const int v = order[level];
                if (entering) {
                    conflicts[level].clear();
                    marks[level] = bounds.mark();
                } else {
                    bounds.undo(marks[level]);
                }
                const VlNativeIntervals bounded = boundedDomain(v);
                const bool narrow = vlNativeCount(bounded) <= (1ULL << NATIVE_ENUM_WIDTH);
                bool found = false;
                // Within the values given, those the constraints with variables still to assign
                // allow at random values of those, where some value is, as values no later values
                // go with may be most of a domain, or the gap of a hull of far apart ranges
                const auto probe = [&](const VlNativeIntervals& given) {
                    VlNativeIntervals probed = given;
                    VlNativeIntervals narrowed;
                    ++probes;
                    for (const int c : bounds.constraintsOf(v)) {
                        bool later = false;
                        for (const int u : prog.m_rootVars[c]) {
                            if (u == v || position[u] < level) continue;
                            later = true;
                            if (sampledIn[u] == probes) continue;
                            sampledIn[u] = probes;
                            const VlNativeIntervals other = boundedDomain(u);
                            if (other.empty()) continue;
                            varValues[u]
                                = (vlNativePick(rngr, other) & ~knownMasks[u]) | knownValues[u];
                        }
                        if (!later) continue;
                        prog.eval(prog.m_cones[c], varValues, values);
                        VlNativeProgram::intersect(
                            probed, prog.allowed(prog.m_roots[c], v, values), narrowed);
                        if (!narrowed.empty()) std::swap(probed, narrowed);
                    }
                    return probed;
                };
                if (narrow) {
                    // Its values in random order, the saved one first, each checked only when
                    // drawn, as most levels take one of the first; those its constraints allow
                    // but its preferences do not are kept, in drawn order, for when none is left
                    std::vector<uint64_t>& xs = untried[v];
                    std::vector<uint64_t>& unpreferredXs = unpreferred[v];
                    if (entering) {
                        xs.clear();
                        unpreferredXs.clear();
                        for (const auto& iv : bounded) {
                            for (uint64_t x = iv.first;; ++x) {
                                if (((x ^ knownValues[v]) & knownMasks[v]) == 0) {
                                    xs.push_back(x);
                                }
                                if (x == iv.second) break;
                            }
                        }
                    }
                    listing = ++listings;
                    bool savedFirst = entering && hasSaved[v];
                    while (!found && !xs.empty()) {
                        auto it = xs.end();
                        if (savedFirst) {
                            savedFirst = false;
                            it = std::find(xs.begin(), xs.end(), saved[v]);
                        }
                        if (it == xs.end()) it = xs.begin() + vlNativeBelowEq(rngr, xs.size() - 1);
                        const uint64_t x = *it;
                        *it = xs.back();
                        xs.pop_back();
                        varValues[v] = x;
                        if (!consistent(v, level)) continue;
                        if (preferred(v)) {
                            found = assign(v, level, x, true);
                        } else {
                            unpreferredXs.push_back(x);
                        }
                    }
                    listing = 0;
                    while (!found && !unpreferredXs.empty()) {
                        const uint64_t x = unpreferredXs.front();
                        unpreferredXs.erase(unpreferredXs.begin());
                        found = assign(v, level, x, true);
                    }
                } else {
                    // The values the constraints allow given the other variables, where they are
                    // all assigned or fixed by their bounds
                    VlNativeIntervals domain = bounded;
                    for (const int c : bounds.constraintsOf(v)) {
                        const std::vector<int>& cvars = prog.m_rootVars[c];
                        if (!std::all_of(cvars.begin(), cvars.end(), [&](int u) {
                                if (u == v || position[u] < level) return true;
                                if (bounds.bound(u).first != bounds.bound(u).second) return false;
                                varValues[u] = bounds.bound(u).first;
                                return true;
                            })) {
                            continue;
                        }
                        prog.eval(prog.m_cones[c], varValues, values);
                        domain = VlNativeProgram::intersect(
                            domain, prog.allowed(prog.m_roots[c], v, values));
                        if (domain.empty()) {
                            conflict(level, c);
                            break;
                        }
                    }
                    // First within what its preferences allow, the higher priority, later, ones
                    // where they disagree
                    VlNativeIntervals preferredDomain;
                    if (!prefers[v].empty()) preferredDomain = domain;
                    for (auto it = prefers[v].rbegin(); it != prefers[v].rend(); ++it) {
                        prog.eval(prog.m_cones[*it], varValues, values);
                        VlNativeIntervals narrowed = VlNativeProgram::intersect(
                            preferredDomain, prog.allowed(prog.m_roots[*it], v, values));
                        if (!narrowed.empty()) preferredDomain = std::move(narrowed);
                    }
                    VlNativeIntervals probed;
                    if (entering && hasSaved[v] && vlNativeContains(domain, saved[v])) {
                        found = assign(v, level, saved[v], false);
                    }
                    for (const bool fromPreferred : {true, false}) {
                        const VlNativeIntervals& from = fromPreferred ? preferredDomain : domain;
                        // No more draws than values
                        const int draws = static_cast<int>(
                            std::min<uint64_t>(NATIVE_DRAWS, vlNativeCount(from)));
                        for (int draw = 0; draw < draws && !found; ++draw) {
                            const VlNativeIntervals& in
                                = fromPreferred || draw % 2 ? from : (probed = probe(from));
                            // With the bits constraints fix, if that stays in the domain
                            const uint64_t x
                                = (vlNativePick(rngr, in) & ~knownMasks[v]) | knownValues[v];
                            if (vlNativeContains(in, x)) found = assign(v, level, x, false);
                        }
                    }
                }
                if (found) {
                    hasSaved[v] = true;
                    saved[v] = varValues[v];
                    if (level > deepestLevel) {
                        deepestLevel = level;
                        deepest = level + 1 < nvars ? vars[order[level + 1]].first : "";
                    }
                    ++level;
                    entering = true;
                    continue;
                }
                std::vector<int>& mine = conflicts[level];
                // Without an earlier choice in the conflict, as where draws missed, the one before
                if (mine.empty() && level > first) mine.push_back(level - 1);
                if (mine.empty()) return false;
                const int target = *std::max_element(mine.begin(), mine.end());
                std::vector<int>& theirs = conflicts[target];
                for (const int l : mine) {
                    if (l != target) theirs.push_back(l);
                }
                std::sort(theirs.begin(), theirs.end());
                theirs.erase(std::unique(theirs.begin(), theirs.end()), theirs.end());
                level = target;
                entering = false;
            }
        }
        return true;
    };
    // A small space of assignments without soft constraints or solve-before order, which
    // weigh solutions unequally, is enumerated twice, to count its solutions and take one of
    // them at random, so all are as likely
    uint64_t space = 1;
    for (int v = 0; v < nvars && space <= NATIVE_EXACT_SPACE; ++v) {
        if (frozen[v]) continue;
        space = vars[v].second > 12 ? NATIVE_EXACT_SPACE + 1 : space << vars[v].second;
    }
    if (m_softConstraints.empty() && m_solveBefore.empty() && space <= NATIVE_EXACT_SPACE) {
        const auto solution = [&](uint64_t index) {
            for (int v = 0; v < nvars; ++v) {
                if (frozen[v]) {
                    varValues[v] = readVarValueU64(datas[v], vars[v].second);
                    continue;
                }
                varValues[v] = index & vlNativeMask(vars[v].second);
                index >>= vars[v].second;
            }
            for (size_t c = 0; c < prog.m_nhard; ++c) {
                if (!holds(static_cast<int>(c))) return false;
            }
            return true;
        };
        uint64_t count = 0;
        for (uint64_t index = 0; index < space; ++index) count += solution(index);
        if (!count) return nativeTrace("no solution");
        uint64_t k = vlNativeBelowEq(rngr, count - 1);
        for (uint64_t index = 0; !(solution(index) && !k--); ++index) {}
    } else {
        // Unless all soft constraints hold, a search preferring values that meet them; then from
        // the highest priority, latest, down, each soft constraint is kept if the solution meets
        // it, or else if a search finds one with it and those kept, while searches remain
        const size_t nsoft = m_softConstraints.size();
        if (s_nativeSoftRecords.size() > NATIVE_SOFT_RECORDS) s_nativeSoftRecords.clear();
        VlNativeSoftRecord& record = s_nativeSoftRecords[layout];
        record.m_fails.resize(nsoft);
        const bool retry = ++record.m_calls % NATIVE_SOFT_RETRY_EVERY == 0;
        std::vector<bool> softOn(nsoft, true);
        int budget = fullBudget;
        const bool allTried = nsoft == 0 || record.m_allFails < NATIVE_SOFT_FAILS || retry;
        const bool allMet = allTried && solve(softOn, false, budget, nullptr, -1);
        if (allTried) {
            record.m_allFails
                = allMet ? 0 : std::min<uint8_t>(record.m_allFails + 1, NATIVE_SOFT_FAILS);
        }
        if (!allMet) {
            std::fill(softOn.begin(), softOn.end(), false);
            // Preferences may lead the search astray where the hard constraints alone do not
            int preferBudget = fullBudget;
            int hardBudget = fullBudget;
            if (nsoft == 0
                || !(solve(softOn, true, preferBudget, nullptr, -1)
                     || solve(softOn, false, hardBudget, nullptr, -1))) {
                return nativeTrace("no solution found, deepest at " + deepest);
            }
            std::vector<uint64_t> solved = varValues;
            int searches = NATIVE_SOFT_SEARCHES;
            // Shared by these searches, which repair the solution so far: as much as finding
            // it took
            int keepBudget = NATIVE_BUDGET + 2 * fullBudget - preferBudget - hardBudget;
            for (size_t i = nsoft; i-- > 0;) {
                softOn[i] = holds(static_cast<int>(prog.m_nhard + i));
                // One reading no variable cannot be met by other values
                const std::vector<int>& svars = prog.m_rootVars[prog.m_nhard + i];
                uint8_t& fails = record.m_fails[i];
                if (softOn[i] || svars.empty() || (fails >= NATIVE_SOFT_FAILS && !retry)
                    || searches-- <= 0 || keepBudget <= 0) {
                    continue;
                }
                softOn[i] = true;
                if (solve(softOn, true, keepBudget, &solved, groupOf[svars[0]])) {
                    solved = varValues;
                    fails = 0;
                } else {
                    softOn[i] = false;
                    varValues = solved;
                    if (fails < NATIVE_SOFT_FAILS) ++fails;
                }
            }
        }
    }
    for (int v = 0; v < nvars; ++v) {
        if (!frozen[v] && datas[v]) writeVarValueU64(datas[v], vars[v].second, varValues[v]);
    }
    return true;
}

static constexpr uint8_t PIN_EXCLUDED_AFTER = 8;  // Drops, never kept, before a value is skipped
static constexpr uint8_t PIN_RETRY_EVERY = 32;  // A skipped value is pinned again this often
static constexpr size_t MAX_PIN_RECORDS = 4096;  // Constraint sets remembered
static constexpr int PIN_DRAWS = 4;  // Draws of a variable's pins before dropping conflicts

// Owns the solver process; serializes transactions and replaces a solver that
// died or was left out of step with the reply stream
class VlSolverSession final {
    friend class VlRandomizer;
    friend class VlSolverTxn;
    enum class State : uint8_t { UNSTARTED, LIVE, BROKEN, DISABLED };
    static constexpr int MAX_CONSEC_FAILS = 3;

    VerilatedMutex m_mutex;  // Serializes whole solver transactions
    VlRProcess m_proc VL_GUARDED_BY(m_mutex);  // Solver subprocess and its pipes
    State m_state VL_GUARDED_BY(m_mutex) = State::UNSTARTED;
    int m_consecFails VL_GUARDED_BY(m_mutex) = 0;  // Failed transactions in a row
    bool m_dirty VL_GUARDED_BY(m_mutex) = false;  // Transaction left the pipe out of step
    bool m_stale VL_GUARDED_BY(m_mutex) = false;  // Replies of later commands may be queued
    std::string m_program VL_GUARDED_BY(m_mutex);  // Storage backing m_argv
    std::vector<const char*> m_argv VL_GUARDED_BY(m_mutex);  // Solver argv
    bool m_warnedRestart VL_GUARDED_BY(m_mutex) = false;
    // Per constraint set, how each diversity pin fared, so a bit value constraints exclude
    // is not pinned again, as its conflict would cost a solver round each time
    struct PinRecord final {
        uint8_t m_dropped[2] = {0, 0};  // Times pinned to 0/1 and dropped as conflicting
        bool m_kept[2] = {false, false};  // Ever pinned to 0/1 in a solution
    };
    std::unordered_map<size_t, std::vector<PinRecord>> m_pinRecords VL_GUARDED_BY(m_mutex);

public:
    std::iostream& os() VL_REQUIRES(m_mutex) { return m_proc; }
    // The pipe may hold bytes of an abandoned reply, so replace the solver
    void abandon() VL_REQUIRES(m_mutex) { m_dirty = true; }

    // Read a check-sat status; once one fails, so does every later read until resync()
    VlSolverStatus readStatus() VL_REQUIRES(m_mutex) {
        // The failed read may have taken an error answering an earlier command of the batch
        // (SMT-LIB 2.6 section 4.1.2), so later replies cannot be matched to their commands
        if (m_stale) return VlSolverStatus::FAIL;
        const VlSolverStatus status = ::readStatus(m_proc);
        m_stale = status == VlSolverStatus::FAIL;
        return status;
    }
    // An unreadable reply means text of it may still be queued, so it is not
    // safe to read anything more from this solver
    bool readSExpr(std::string& outr) VL_REQUIRES(m_mutex) {
        if (::readSExpr(m_proc, outr)) return true;
        abandon();
        return false;
    }

    // Start a transaction, spawning or respawning the solver as needed
    bool begin() VL_REQUIRES(m_mutex) {
        m_dirty = false;
        if (m_state == State::BROKEN) {
            if (m_consecFails >= MAX_CONSEC_FAILS) {
                m_state = State::DISABLED;
                VL_WARN_MT(__FILE__, __LINE__, "randomize",
                           "Solver failed repeatedly, so randomize() returns 0 from now on");
            } else if (!m_warnedRestart) {
                m_warnedRestart = true;
                VL_WARN_MT(__FILE__, __LINE__, "randomize",
                           "Solver died or replied unreadably, so this randomize() returned 0; "
                           "restarting it, warned once");
            }
        }
        if (m_state == State::UNSTARTED || m_state == State::BROKEN) spawn();
        return m_state == State::LIVE;
    }

    // End a transaction; a solver left out of step or dead is replaced next time
    void end() VL_REQUIRES(m_mutex) {
        if (m_stale && !m_dirty) resync();
        bool healthy = !m_dirty && !m_proc.fail();
        if (healthy) {
            m_proc << "(reset)\n";
            m_proc.flush();
            healthy = !m_proc.fail();
        }
        if (healthy) {
            m_consecFails = 0;
        } else {
            m_proc.terminate();
            m_state = State::BROKEN;
            ++m_consecFails;
        }
        m_dirty = false;
        m_stale = false;
    }

private:
    // Skip queued replies up to an echoed marker; a solver that went away stays out of step
    void resync() VL_REQUIRES(m_mutex) {
        m_proc << "(echo \"vl_resync\")\n";
        std::string line;
        // SMT-LIB 2.6 section 4.2.9 echoes the string with its quotes, z3 without them
        while (readLine(m_proc, line) && line != "vl_resync" && line != "\"vl_resync\"") {
            // A queued error is read whole, as its text may hold a line like the marker
            if (isSolverError(line)) finishErrorReply(m_proc, line);
        }
        if (!m_proc.fail()) m_stale = false;
    }

    // A solver that will not start is not started again
    void spawn() VL_REQUIRES(m_mutex) {
        if (m_argv.empty()) {
            m_program = Verilated::threadContextp()->solverProgram();
            m_argv.emplace_back(&m_program[0]);
            for (char* argp = &m_program[0]; *argp; ++argp) {
                if (*argp == ' ') {
                    *argp = '\0';
                    m_argv.emplace_back(argp + 1);
                }
            }
            m_argv.emplace_back(nullptr);
        }
        m_proc.open(m_argv.data());
        // Names the sampler in the +verilator+solver+file log
        m_proc << "; sampler: " << (solverSamples() ? "solver" : "default") << "\n";
        m_proc << "(set-logic QF_ABV)\n";
        m_proc << "(check-sat)\n";
        m_proc << "(reset)\n";
        if (readStatus() == VlSolverStatus::SAT) {
            m_state = State::LIVE;
            m_dirty = false;
            return;
        }
        m_proc.terminate();
        m_state = State::DISABLED;
        std::stringstream msg;
        msg << "Unable to communicate with SAT solver, please check its installation or specify a "
               "different one in VERILATOR_SOLVER environment variable.\n";
        msg << " ... Tried: $";
        for (const char* const* argp = m_argv.data(); *argp; ++argp) msg << ' ' << *argp;
        msg << '\n';
        const std::string str = msg.str();
        VL_WARN_MT("", 0, "randomize", str.c_str());
    }
};

// Constructed before main(), so nothing here may touch the thread context
static VlSolverSession s_solverSession;

// One solver transaction; the caller holds the session mutex
class VlSolverTxn final {
    VlSolverSession& m_sess;
    const bool m_ok;  // Session transaction began successfully

public:
    explicit VlSolverTxn(VlSolverSession& sess) VL_REQUIRES(sess.m_mutex)
        : m_sess{sess}
        , m_ok{sess.begin()} {}
    // Analysis cannot see through the reference member back to the caller's lock
    ~VlSolverTxn() VL_NO_THREAD_SAFETY_ANALYSIS {
        if (m_ok) m_sess.end();
    }
    bool ok() const { return m_ok; }
};

static std::string readUntilBalanced(std::istream& stream) {
    std::string result;
    std::string token;
    int parenCount = 1;
    while (stream >> token) {
        for (const char c : token) {
            if (c == '(') {
                ++parenCount;
            } else if (c == ')') {
                --parenCount;
            }
        }
        result += token + " ";
        if (parenCount == 0) break;
    }
    return result;
}

static std::string parseNestedSelect(const std::string& nested_select_expr,
                                     std::vector<std::string>& indices) {
    std::istringstream nestedStream(nested_select_expr);
    std::string name;
    std::string idx;
    nestedStream >> name;
    if (name == "(select") {
        const std::string further_nested_expr = readUntilBalanced(nestedStream);
        name = parseNestedSelect(further_nested_expr, indices);
    }
    std::getline(nestedStream, idx, ')');
    indices.push_back(idx);
    return name;
}

//======================================================================
// VlRandomizer:: Methods

void VlRandomVar::emitGetValue(std::ostream& s) const { s << ' ' << m_name; }
void VlRandomVar::emitExtract(std::ostream& s, int i) const {
    s << " ((_ extract " << i << ' ' << i << ") " << m_name << ')';
}
void VlRandomVar::emitType(std::ostream& s) const { s << "(_ BitVec " << width() << ')'; }
// A scalar var IS its only element, so "element j" is just the whole var.
void VlRandomVar::emitElement(std::ostream& s, int /*j*/) const { s << ' ' << m_name; }
// Serialize the current runtime value as an SMT-LIB binary literal. Used by
// randomize(null) to pin a var via `(assert (= var #b...))`. Binary (#b)
// rather than hex (#x) sidesteps SMT-LIB's hex-width-multiple-of-4 rule.
void VlRandomVar::emitConcreteValue(std::ostream& s, const void* dp) const {
    const int w = width();
    s << "#b";
    for (int i = w - 1; i >= 0; --i) {
        int bit = 0;
        if (w <= VL_BYTESIZE) {
            bit = (*static_cast<const CData*>(dp) >> i) & 1;
        } else if (w <= VL_SHORTSIZE) {
            bit = (*static_cast<const SData*>(dp) >> i) & 1;
        } else if (w <= VL_IDATASIZE) {
            bit = (*static_cast<const IData*>(dp) >> i) & 1;
        } else if (w <= VL_QUADSIZE) {
            bit = (*static_cast<const QData*>(dp) >> i) & 1;
        } else {
            const WDataInP wp = WDataInP::external(static_cast<const EData*>(dp));
            bit = (wp[VL_BITWORD_E(i)] >> VL_BITBIT_E(i)) & 1;
        }
        s << (bit ? '1' : '0');
    }
}
int VlRandomVar::totalWidth() const { return m_width; }
// True if val is "#b/#o/#x/#h" followed by digits legal for that base
static bool validSMTNum(const std::string& val) {
    size_t i = val.find('#');
    if (i == std::string::npos || ++i >= val.size()) return false;
    int base;
    switch (val[i++]) {
    case 'b': base = 2; break;
    case 'o': base = 8; break;
    case 'h':  // FALLTHRU
    case 'x': base = 16; break;
    default: return false;
    }
    const size_t end = val.find_last_not_of(" \t\r");
    if (end < i) return false;
    for (; i <= end; ++i) {
        const char c = val[i];
        int digit;
        if (c >= '0' && c <= '9') {
            digit = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            digit = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            digit = c - 'A' + 10;
        } else {
            return false;
        }
        if (digit >= base) return false;
    }
    return true;
}

// val must have passed validSMTNum
static void parseSMTNum(int obits, WDataOutP owp, const std::string& val) {
    size_t i = val.find('#') + 1;
    switch (val[i++]) {
    case 'b': _vl_vsss_based(owp, obits, 1, &val[i], 0, val.size() - i); break;
    case 'o': _vl_vsss_based(owp, obits, 3, &val[i], 0, val.size() - i); break;
    default: _vl_vsss_based(owp, obits, 4, &val[i], 0, val.size() - i); break;
    }
}
void VlRandomVar::set(const std::string& idx, const std::string& val) const {
    VlWide<VL_WQ_WORDS_E> qowp;
    VL_SET_WQ(qowp, 0ULL);
    WDataOutP owp = qowp;
    const int obits = width();
    VlWide<VL_WQ_WORDS_E> qiwp;
    VL_SET_WQ(qiwp, 0ULL);
    if (!idx.empty()) parseSMTNum(64, qiwp, idx);
    const int nidx = qiwp[0];
    if (obits > VL_QUADSIZE) owp = WDataOutP::external(reinterpret_cast<EData*>(datap(nidx)));
    parseSMTNum(obits, owp, val);

    if (obits <= VL_BYTESIZE) {
        CData* const p = static_cast<CData*>(datap(nidx));
        *p = VL_CLEAN_II(obits, obits, owp[0]);
    } else if (obits <= VL_SHORTSIZE) {
        SData* const p = static_cast<SData*>(datap(nidx));
        *p = VL_CLEAN_II(obits, obits, owp[0]);
    } else if (obits <= VL_IDATASIZE) {
        IData* const p = static_cast<IData*>(datap(nidx));
        *p = VL_CLEAN_II(obits, obits, owp[0]);
    } else if (obits <= VL_QUADSIZE) {
        QData* const p = static_cast<QData*>(datap(nidx));
        *p = VL_CLEAN_QQ(obits, obits, VL_SET_QW(owp));
    } else {
        _vl_clean_inplace_w(obits, owp);
    }
}

void VlRandomizer::randomConstraint(std::ostream& os, VlRNG& rngr, int bits,
                                    const std::vector<std::string>* layerVarsp) {
    // layerVarsp scopes sampling to the current phase's own layer, so a
    // phased solve's diversity constraint can't be built entirely out of a
    // later phase's (still-unsolved) variable instead of this one's.
    std::vector<const VlRandomVar*>& vars = m_randomConstraintVars;
    vars.clear();
    int varBits = 0;
    if (layerVarsp) {
        for (const auto& name : *layerVarsp) {
            const auto it = m_vars.find(name);
            // buildSolveLayers() only ever adds a name after confirming
            // it's already in m_vars.
            assert(it != m_vars.end());
            vars.push_back(it->second.get());
            varBits += it->second->totalWidth();
        }
    } else {
        for (const auto& var : m_vars) {
            vars.push_back(var.second.get());
            varBits += var.second->totalWidth();
        }
    }

    if (varBits == 0) {
        // Nothing to sample (e.g. a still-unsized queue/dynamic array, in a
        // layer or the whole class) -- tautology instead of the degenerate
        // empty-operand expression the loop below would otherwise build.
        os << "(= #b1 #b1)";
        return;
    }
    const IData hash = VL_RANDOM_RNG_I(rngr) & ((1 << bits) - 1);
    os << "(= #b";
    for (int i = bits - 1; i >= 0; i--) os << (VL_BITISSET_I(hash, i) ? '1' : '0');
    if (bits > 1) os << " (concat";
    for (int i = 0; i < bits; ++i) {
        IData varBitsLeft = varBits;
        IData varBitsWant = (varBits + 1) / 2;
        if (varBits > 2) os << " (bvxor";
        for (const auto& varp : vars) {  // LCOV_EXCL_BR_LINE - reservoir-sampling below
                                         // always forces its last pick before exhausting vars
            for (int j = 0; j < varp->totalWidth(); j++, varBitsLeft--) {
                const bool doEmit = (VL_RANDOM_RNG_I(rngr) % varBitsLeft) < varBitsWant;
                if (doEmit) {
                    varp->emitExtract(os, j);
                    if (--varBitsWant == 0) break;
                }
            }
            if (varBitsWant == 0) break;
        }
        if (varBits > 2) os << ')';
    }
    if (bits > 1) os << ')';
    os << ')';
}

size_t VlRandomizer::hashConstraints(const std::vector<std::string>& extras) const {
    size_t h = 0;
    for (const auto& c : m_constraints) {
        h ^= std::hash<std::string>{}(c) + 0x9e3779b9 + (h << 6) + (h >> 2);
    }
    for (const auto& c : extras) {
        h ^= std::hash<std::string>{}(c) + 0x9e3779b9 + (h << 6) + (h >> 2);
    }
    for (const auto& var : m_vars) {
        h ^= std::hash<std::string>{}(var.first) + 0x9e3779b9 + (h << 6) + (h >> 2);
        h ^= std::hash<int>{}(var.second->width()) + 0x9e3779b9 + (h << 6) + (h >> 2);
        h ^= std::hash<int>{}(var.second->dimension()) + 0x9e3779b9 + (h << 6) + (h >> 2);
    }
    // Keys are one per array element, so a resized queue gets a different hash.
    for (const auto& elem : m_arr_vars) {
        h ^= std::hash<std::string>{}(elem.first) + 0x9e3779b9 + (h << 6) + (h >> 2);
    }
    return h;
}

void VlRandomizer::emitRandcExclusions(std::ostream& os) const {
    for (const auto& name : m_randcVarNames) {
        if (isFrozenVar(name, *m_vars.at(name))) continue;  // Kept at its value
        const auto usedIt = m_randcUsedValues.find(name);
        if (usedIt != m_randcUsedValues.end()) {
            const int w = m_vars.at(name)->width();
            for (const uint64_t val : usedIt->second) {
                os << "(assert (not (= " << name << " (_ bv" << val << " " << w << "))))\n";
            }
        }
    }
}

static uint64_t readVarValueU64(const void* datap, int width) {
    if (width <= VL_BYTESIZE) return *static_cast<const CData*>(datap);
    if (width <= VL_SHORTSIZE) return *static_cast<const SData*>(datap);
    if (width <= VL_IDATASIZE) return *static_cast<const IData*>(datap);
    if (width <= VL_QUADSIZE) return *static_cast<const QData*>(datap);
    return 0;
}

void VlRandomizer::recordRandcValues() {
    for (const auto& name : m_randcVarNames) {
        const auto varIt = m_vars.find(name);
        if (varIt == m_vars.end()) continue;
        const VlRandomVar& var = *varIt->second;
        m_randcUsedValues[name].insert(readVarValueU64(var.datap(0), var.width()));
    }
}

bool VlRandomizer::isFrozenVar(const std::string& name, const VlRandomVar& var) const {
    if (!var.randModeIdxNone()) {
        const VlQueue<CData>* const modep
            = m_staticVars.count(name) ? m_static_randmodep : m_randmodep;
        // modep is never null in practice, the fallthrough matches the return below
        if (VL_UNCOVERABLE(!modep)) return m_disabledVars.count(name) != 0;
        if (!modep->at(var.randModeIdx())) return true;
    }
    // Struct/nested members are disabled via m_disabledVars.
    // They have no randModeIdx of their own.
    return m_disabledVars.count(name) != 0;
}

bool VlRandomizer::hasFrozenVar() const {
    // A disabled var may be another class's static, with no rand_mode in this class
    const bool mayBeFrozen = m_randmodep || m_static_randmodep || !m_disabledVars.empty();
    if (!mayBeFrozen) return false;
    for (const auto& var : m_vars) {
        if (isFrozenVar(var.first, *var.second)) return true;
    }
    return false;
}

bool VlRandomizer::next_check_only(VlRNGReseeds& rngr) { return nextRandomize(rngr, true); }

bool VlRandomizer::next(VlRNGReseeds& rngr) { return nextRandomize(rngr, false); }

bool VlRandomizer::nextRandomize(VlRNGReseeds& rngr, bool checkOnly) {
    // No rand variables: randomize() still checks the constraints (IEEE 1800-2023 18.11.1)
    if (!checkOnly && m_vars.empty() && m_uniqueArrays.empty() && m_constraints.empty()) {
        return true;
    }
    if (checkOnly && m_vars.empty() && m_constraints.empty()) return true;
    VlSolverSession& sess = s_solverSession;
    const VerilatedLockGuard lock{sess.m_mutex};
    if (!checkOnly && nextNative(rngr)) {
        // With VERILATOR_SOLVER_NATIVE_CHECK set, the solver checks each solution
        static const bool check = std::getenv("VERILATOR_SOLVER_NATIVE_CHECK");
        if (check) {
            const bool ok = checkNative(sess);
            if (!ok) {
                VL_WARN_MT(__FILE__, __LINE__, "randomize",
                           "Solution found in process does not satisfy the constraints");
            }
        }
        return true;
    }
    m_checkOnly = checkOnly;
    const std::vector<std::string> uniqueExprs = buildUniqueExprs();

    // Randc exclusion-based cycling: exclude previously used values per randc var.
    // When solver returns unsat (all values exhausted), clear history for new cycle.
    if (!m_randcVarNames.empty()) {
        const size_t currentHash = hashConstraints(uniqueExprs);
        // Invalidate history if constraints changed (e.g., constraint_mode toggled)
        if (currentHash != m_randcConstraintHash) {
            m_randcUsedValues.clear();
            m_randcConstraintHash = currentHash;
        }
    }

    // Reseeded from outside, so everything cached came from the old seed.
    if (m_ug2.rngReseeds != rngr.reseeds()) m_ug2 = Unigen2State{};

    // Pinned vars make phase ordering moot; skip phased path in check-only.
    bool result;
    if (!m_checkOnly && !m_solveBefore.empty()) {
        result = nextPhased(rngr, sess, uniqueExprs);
    } else {
        result = nextFlat(rngr, sess, uniqueExprs);
    }
    m_ug2.rngReseeds = rngr.reseeds();
    m_checkOnly = false;
    return result;
}

std::vector<std::string> VlRandomizer::buildUniqueExprs() const {
    std::vector<std::string> exprs;
    if (m_uniqueArrays.empty()) return exprs;
    const auto arrVarsp = std::make_shared<const ArrayInfoMap>(m_arr_vars);
    for (const auto& keyArrNames : m_uniqueArrays) {
        uint32_t matchingElementsCount = 0;
        std::ostringstream varsString;

        for (const auto& baseName : keyArrNames.second) {
            const auto it = m_vars.find(baseName);
            if (it == m_vars.end()) continue;
            const VlRandomVar& var = *it->second;
            // Select the elements the array actually holds now, by their own index
            // or key, rather than by ordinal position
            var.setArrayInfo(arrVarsp);
            // 'distinct' needs at least two operands; fewer elements are trivially unique
            matchingElementsCount += var.countMatchingElements(*arrVarsp, baseName);
            var.emitGetValue(varsString);
        }

        if (matchingElementsCount < 2) continue;
        std::ostringstream os;
        os << "(__Vbv (distinct " << varsString.str() << "))";
        exprs.push_back(os.str());
    }
    return exprs;
}

// Seed the solver from the object's generator, so a solver-sampled result still
// follows +verilator+seed and the object's random stability.
static void emitSolverSeed(std::ostream& os, VlRNG& rngr) {
    os << "(set-option :random-seed " << (VL_RANDOM_RNG_I(rngr) & 0x7fffffffU) << ")\n";
}

// The runtime's own symbols (these, __Ve, the __Va<N> and __Vd<N> literals and the __Vcons<N>
// labels) use the __V prefix Verilator reserves, so no random variable shares them
void VlRandomizer::emitDefines(std::ostream& os) const {
    os << "(define-fun __Vbv ((b Bool)) (_ BitVec 1) (ite b #b1 #b0))\n";
    os << "(define-fun __Vbool ((v (_ BitVec 1))) Bool (= #b1 v))\n";
}

void VlRandomizer::emitDeclares(std::ostream& os, bool pinCurrent) const {
    for (const auto& var : m_vars) {
        if (var.second->dimension() > 0) {
            auto arrVarsp = std::make_shared<const ArrayInfoMap>(m_arr_vars);
            var.second->setArrayInfo(arrVarsp);
        }
        os << "(declare-fun " << var.first << " () ";
        var.second->emitType(os);
        os << ")\n";
        // A var with rand_mode off is state, so may hold a value its enum does not name
        const bool isFrozen = isFrozenVar(var.first, *var.second);
        const auto rangeIt = m_enumRanges.find(var.first);
        if (rangeIt != m_enumRanges.end() && !isFrozen) {
            const int elements = var.second->totalWidth() / var.second->width();
            for (int i = 0; i < elements; ++i) {
                os << "(assert (let ((__Ve";
                var.second->emitElement(os, i);
                os << ")) " << rangeIt->second << "))\n";
            }
        }
        // Pin each var to its current value, as one with rand_mode off keeps it
        if (pinCurrent || isFrozen) emitPin(os, var.first, *var.second);
    }
}

// Assert that a variable, or each element of an array, keeps its current value
void VlRandomizer::emitPin(std::ostream& os, const std::string& name,
                           const VlRandomVar& var) const {
    if (var.dimension() == 0) {
        os << "(assert (= " << name << ' ';
        var.emitConcreteValue(os, var.datap(0));
        os << "))\n";
        return;
    }
    // Each element's select, as the array emits them, in element order
    std::ostringstream selects;
    var.emitGetValue(selects);
    const std::string text = selects.str();
    int depth = 0;
    size_t start = 0;
    int element = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '(' && depth++ == 0) start = i;
        if (text[i] != ')' || --depth != 0) continue;
        const auto it = m_arr_vars.find(generateKey(name, element++));
        if (it == m_arr_vars.end()) break;
        os << "(assert (= " << text.substr(start, i + 1 - start) << ' ';
        var.emitConcreteValue(os, it->second->m_datap);
        os << "))\n";
    }
}

void VlRandomizer::emitAsserts(std::ostream& os, const std::vector<std::string>& extras,
                               bool named) const {
    int j = 0;
    for (const std::string& constraint : m_constraints) {
        if (named) {
            os << "(assert (! (= #b1 " << constraint << ") :named __Vcons" << j++ << "))\n";
        } else {
            os << "(assert (= #b1 " << constraint << "))\n";
        }
    }
    for (const std::string& extra : extras) {
        if (named) {
            os << "(assert (! (= #b1 " << extra << ") :named __Vcons" << j++ << "))\n";
        } else {
            os << "(assert (= #b1 " << extra << "))\n";
        }
    }
}

// Whether the solver finds the hard constraints hold with the variables at their values
bool VlRandomizer::checkNative(VlSolverSession& sess) VL_REQUIRES(sess.m_mutex) {
    VlSolverTxn txn{sess};
    if (!txn.ok()) return true;
    std::iostream& os = sess.os();
    os << "(set-logic QF_ABV)\n";
    emitDefines(os);
    emitDeclares(os, true);
    emitAsserts(os, buildUniqueExprs(), false);
    os << "(check-sat)\n";
    return sess.readStatus() == VlSolverStatus::SAT;
}

bool VlRandomizer::nextFlat(VlRNG& rngr, VlSolverSession& sess,
                            const std::vector<std::string>& uniqueExprs)
    VL_REQUIRES(sess.m_mutex) {
    if (!solverSamples() && m_randcVarNames.empty() && !m_checkOnly && !hasFrozenVar()
        && unigen2(rngr, sess, uniqueExprs)) {
        return true;
    }
    VlSolverTxn txn{sess};
    if (!txn.ok()) return false;
    std::iostream& os = sess.os();
    // Randc retry: if unsat due to randc exhaustion, clear history and retry once
    const bool hasRandc = !m_randcVarNames.empty();
    for (int attempt = 0; attempt < (hasRandc ? 2 : 1); ++attempt) {
        os << "(set-option :produce-models true)\n";
        if (!solverSamples()) {
            // Lets the scalar pin path learn which free-bit assumptions conflict.
            os << "(set-option :produce-unsat-assumptions true)\n";
        } else if (!m_checkOnly) {
            // Check-only results are not random, so leave the random state alone
            emitSolverSeed(os, rngr);
        }
        os << "(set-logic QF_ABV)\n";
        emitDefines(os);
        emitDeclares(os, m_checkOnly);
        emitAsserts(os, uniqueExprs, false);

        // randc exclusions vs. a pinned current value would make every check
        // trivially UNSAT after the first cycle.
        if (!m_checkOnly) emitRandcExclusions(os);

        const bool relaxedSat = relaxSoftConstraints(sess);
        if (!relaxedSat) os << "(check-sat)\n";
        const VlSolverStatus status = relaxedSat ? VlSolverStatus::SAT : sess.readStatus();

        if (status != VlSolverStatus::SAT) {
            if (status != VlSolverStatus::UNSAT) return false;
            os << "(reset)\n";
            // If randc vars have used values, this may be cycle exhaustion - retry
            if (hasRandc && !m_randcUsedValues.empty() && attempt == 0) {
                m_randcUsedValues.clear();
                continue;  // Retry without exclusions
            }
            // Skip the unsat-core path in check-only: it re-declares vars
            // without pinning, so the solver's free assignment would clobber
            // user state.
            if (m_checkOnly) return false;
            // Genuine unsat: report via unsat-core
            reportUnsatSetup(sess, uniqueExprs);
            return false;
        }
        if (!applyModel(sess)) return false;

        if (!m_checkOnly) {
            if (!solverSamples()) solveDiversity(rngr, sess);
            // Check-only must not advance randc cycle state.
            recordRandcValues();
        }
        return true;
    }
    return false;  // Should not reach here
}

// Enumerate one cell of the solution space, and cache the solutions in m_ug2.loThreshWitnesses.
// The next call with the same constraint set will drain the cache before running the full
// mechanism again.
bool VlRandomizer::unigen2(VlRNG& rngr, VlSolverSession& sess,
                           const std::vector<std::string>& uniqueExprs) VL_REQUIRES(sess.m_mutex) {
    if (!m_softConstraints.empty()) return false;

    const size_t currentHash = hashConstraints(uniqueExprs);
    // Params and batch are computed for specific constraint set, so drop them
    // once it changes.
    if (m_ug2.paramHash != currentHash) {
        m_ug2.loThreshWitnesses.clear();
        m_ug2.paramsValid = false;
        m_ug2.isLargeSpace = false;
        m_ug2.paramHash = currentHash;
        // First sighting of this constraint set.
        // Decline now and let the next call with the same set run UG2.
        return false;
    }

    // Nothing cached from a previous UG2 run, so refill the batch first.
    if (m_ug2.loThreshWitnesses.empty()) {
        VlSolverTxn txn{sess};
        if (!txn.ok()) return false;
        std::iostream& solver = sess.os();

        solver << "(set-option :produce-models true)\n";
        solver << "(set-logic QF_ABV)\n";
        emitDefines(solver);
        emitDeclares(solver, false);
        emitAsserts(solver, uniqueExprs, false);

        if (!m_ug2.paramsValid) {
            // Searches once per constraint set for how finely to cut the space, and
            // caches parameters
            if (!estimateParameters(sess, rngr)) return false;
            m_ug2.paramsValid = true;
            m_ug2.lastSuccessI = -1;  // new params, so the old hint no longer applies
        }

        // A failed enumeration, as after a solver error, falls back to the plain solve
        if (!generateSamples(sess, rngr)) return false;
    }

    // Cached or just refilled - there is a witness to write into the variables
    Witness witness = std::move(m_ug2.loThreshWitnesses.back());
    m_ug2.loThreshWitnesses.pop_back();
    writeBackWitness(witness);
    return true;
}

void VlRandomizer::writeBackWitness(const Witness& witness) {
    for (const auto& varEntry : witness) {
        const auto& varp = m_vars.at(varEntry.first);
        for (const auto& elemEntry : varEntry.second) {
            if (varp->dimension() > 0) {
                // set() needs current array info, and a witness from the
                // cached batch skips the solver, so nothing else sets it.
                auto arrVarsp = std::make_shared<const ArrayInfoMap>(m_arr_vars);
                varp->setArrayInfo(arrVarsp);
                std::ostringstream idxStream;
                idxStream << "#x" << std::hex << std::setw(8) << std::setfill('0')
                          << elemEntry.first;
                varp->set(idxStream.str(), elemEntry.second);
            } else {
                varp->set("", elemEntry.second);
            }
        }
    }
}

// Ask for a solution, block it, ask again - so every answer is a new one.
int VlRandomizer::bsat(VlSolverSession& sess, size_t bound, std::vector<Witness>& witnesses,
                       VlRNG* diversifyRngp) VL_REQUIRES(sess.m_mutex) {
    std::iostream& solver = sess.os();
    witnesses.clear();
    witnesses.reserve(bound);
    // get-value responses preserve request order, so build the (var,
    // element) order once and read results back positionally.
    std::vector<std::pair<std::string, int>>& order = m_ug2.bsatOrder;
    order.clear();
    for (const auto& var : m_vars) {
        const int elementCount = var.second->totalWidth() / var.second->width();
        for (int j = 0; j < elementCount; ++j) order.emplace_back(var.first, j);
    }

    int assumeNum = 0;
    while (witnesses.size() < bound) {
        VlSolverStatus status = VlSolverStatus::FAIL;
        if (diversifyRngp && !witnesses.empty()) {
            // To increase the randomization, add an assumption for one var in one specific call
            const Witness& prev = witnesses.back();
            const std::pair<std::string, int>& pick
                = order[VL_RANDOM_RNG_I(*diversifyRngp) % order.size()];
            solver << "(declare-fun __Vd" << assumeNum << " () Bool)\n";
            solver << "(assert (= __Vd" << assumeNum << " (not (=";
            m_vars.at(pick.first)->emitElement(solver, pick.second);
            solver << ' ' << prev.at(pick.first).at(pick.second) << "))))\n";
            solver << "(check-sat-assuming (__Vd" << assumeNum << "))\n";
            ++assumeNum;
            status = sess.readStatus();
            // The solver may not support assumptions; get back in step for the plain check
            if (status == VlSolverStatus::FAIL) sess.resync();
        }
        if (status != VlSolverStatus::SAT) {
            solver << "(check-sat)\n";
            status = sess.readStatus();
        }
        if (status != VlSolverStatus::SAT) {
            // "unsat" is the cell running out; anything else is the solver giving up
            if (VL_UNLIKELY(status != VlSolverStatus::UNSAT)) return -1;
            break;
        }

        solver << "(get-value (";
        for (const auto& entry : order) m_vars.at(entry.first)->emitElement(solver, entry.second);
        solver << "))\n";

        // Read the whole balanced reply first, so a malformed one cannot desync the pipe
        std::string reply;
        if (VL_UNLIKELY(!sess.readSExpr(reply))) return -1;
        std::istringstream is{reply};
        char c = 0;
        is >> c;  // readSExpr only returns a reply that opens with '('
        Witness witness;
        for (const auto& entry : order) {
            if (VL_UNLIKELY(!(is >> c) || c != '(')) return -1;  // LCOV_EXCL_BR_LINE
            std::string exprHead;
            is >> exprHead;  // bare var name, or literally "(select" if an array element
            const bool isSelect = exprHead == "(select";
            if (isSelect) readUntilBalanced(is);
            if (VL_UNLIKELY(!isSelect && exprHead != entry.first)) return -1;
            std::string value;
            std::getline(is, value, ')');
            // The batch outlives this call, so reject a bad value before it is cached
            if (VL_UNLIKELY(!validSMTNum(value))) return -1;
            witness[entry.first][entry.second] = value;
        }  // LCOV_EXCL_BR_LINE
        if (VL_UNLIKELY(!(is >> c) || c != ')')) return -1;  // LCOV_EXCL_BR_LINE

        // Forbid this exact assignment so the next
        // (check-sat) is forced to find a genuinely different witness.
        solver << "(assert (not (and";
        for (const auto& varEntry : witness) {
            for (const auto& elemEntry : varEntry.second) {
                solver << " (=";
                m_vars.at(varEntry.first)->emitElement(solver, elemEntry.first);
                solver << ' ' << elemEntry.second << ")";
            }
        }
        solver << ")))\n";
        witnesses.push_back(std::move(witness));
    }  // LCOV_EXCL_BR_LINE
    return static_cast<int>(witnesses.size());
}

// Each equation selects a random subset of bits by a coin-flip for each bit, and then sets the XOR
// of those bits to a random value.
void VlRandomizer::unigenXors(std::iostream& solver, VlRNG& rngr, int bits) {
    if (bits <= 0) return;  // 0 hash constraints == no extra assertion needed at all
    std::vector<bool> target(bits);
    for (int k = 0; k < bits; ++k) target[k] = VL_RANDOM_RNG_I(rngr) & 1;

    solver << "(assert ";
    solver << "(= #b";
    for (int k = 0; k < bits; ++k) solver << (target[k] ? '1' : '0');
    if (bits > 1) solver << " (concat";
    for (int k = 0; k < bits; ++k) {
        // #b0 seeds the bvxor chain so it's always >=2 operands (valid even
        // if this equation's coin flips happen to select zero/one bits).
        // 0 xor 0 == 0, 0 xor 1 == 1, so the seed cannot change the result.
        solver << " (bvxor #b0";
        for (const auto& var : m_vars) {
            for (int j = 0; j < var.second->totalWidth(); ++j) {
                if (VL_RANDOM_RNG_I(rngr) & 1) var.second->emitExtract(solver, j);
            }
        }
        solver << ')';
    }
    if (bits > 1) solver << ')';
    solver << "))\n";
}

// --- UniGen2 constants ---
static constexpr double ug2Kappa = 0.638;  // Parameter controlling the tolerance of the uniformity
                                           // guarantee. Set at the paper's default value.
// Values used in the large space mode:
static constexpr int ug2HiThreshLargeSpace = 16;  // Num of solutions to enumerate
static constexpr int ug2BatchLargeSpace = 16;  // Num of solutions to cache
static constexpr int ug2HashBitsLargeSpace
    = 10;  // Num of XORs to add to the solver, also cap of the bsat() search

bool VlRandomizer::estimateParameters(VlSolverSession& sess, VlRNG& rngr)
    VL_REQUIRES(sess.m_mutex) {
    std::iostream& solver = sess.os();
    // Below formulas are taken from the UniGen2 paper, Sec. 4, Algorithm 1
    const double pivot = ceil(4.03 * pow((1 + 1 / ug2Kappa), 2));
    m_ug2.hiThresh = static_cast<int>(ceil(1 + sqrt(2) * (1 + ug2Kappa) * pivot));
    m_ug2.loThresh = static_cast<int>(floor(pivot / (sqrt(2) * (1 + ug2Kappa))));

    // A space so small can never reach loThresh, so enumerate it whole instead.
    // push/pop keeps bsat() blocking clauses out of that search.
    solver << "(push 1)\n";
    std::vector<Witness> tinyWitnesses;
    const int tinyCellSize = bsat(sess, 61, tinyWitnesses);
    solver << "(pop 1)\n";
    if (tinyCellSize < 0) return false;
    if (tinyCellSize >= 1 && tinyCellSize <= 60) {
        m_ug2.hashBits = 0;
        m_ug2.loThresh = tinyCellSize;  // batch = the whole enumerated set
        m_ug2.hiThresh = tinyCellSize + 1;
        return true;
    }

    int totalBits = 0;
    for (const auto& var : m_vars) totalBits += var.second->totalWidth();
    int solCount = 0;
    // Cap the search with ug2HashBitsLargeSpace: Larger spaces cannot be hashed in useful
    // time, so stop and just use fixed number of XORs. Limit set empirically from measured solve
    // times.
    const int iMax = totalBits < ug2HashBitsLargeSpace ? totalBits : ug2HashBitsLargeSpace;
    std::vector<Witness> witnesses;  // Reused across trials; bsat() clears it
    for (int i = 1; i <= iMax; ++i) {
        solver << "(push 1)\n";
        unigenXors(solver, rngr, i);
        const int bound = 61;
        solCount = bsat(sess, bound, witnesses);
        if (solCount < 0) {
            solver << "(pop 1)\n";
            return false;
        }
        if (solCount >= 1 && solCount < bound) {
            m_ug2.hashBits
                = static_cast<int>(round(log2(solCount) + i + log2(1.8)
                                         - log2(pivot)));  // formula taken from the Unigen2 paper
            solver << "(pop 1)\n";
            return true;
        }
        solver << "(pop 1)\n";
    }
    m_ug2.isLargeSpace = true;
    m_ug2.hashBits = ug2HashBitsLargeSpace;
    m_ug2.hiThresh = ug2HiThreshLargeSpace;
    return true;
}

bool VlRandomizer::generateSamples(VlSolverSession& sess, VlRNG& rngr) VL_REQUIRES(sess.m_mutex) {
    std::iostream& solver = sess.os();
    // Try whichever of hashBits number worked last call first
    // (UniGen2 Sec. 4, "leapfrogging" in spirit but without weakening guarantees).
    // On a large space no cell was ever enumerable, so just try most hash bits first for the
    // smallest cell.
    const int lowestCount = m_ug2.hashBits - 2;
    int candidates[3] = {lowestCount, lowestCount + 1, lowestCount + 2};
    if (m_ug2.isLargeSpace) {
        candidates[0] = m_ug2.hashBits;
        candidates[1] = m_ug2.hashBits - 1;
        candidates[2] = m_ug2.hashBits - 2;
    } else if (m_ug2.lastSuccessI >= 0) {
        std::swap(candidates[0], candidates[m_ug2.lastSuccessI - lowestCount]);
    }

    std::vector<Witness> witnesses;  // Reused across candidates; bsat() clears it
    for (int t = 0; t < 3; ++t) {
        const int i = candidates[t];
        if (i < 0) continue;  // hashBits below 2 leaves fewer than three counts to try

        solver << "(push 1)\n";
        unigenXors(solver, rngr, i);
        const int solCount
            = bsat(sess, m_ug2.hiThresh, witnesses, m_ug2.isLargeSpace ? &rngr : nullptr);
        if (m_ug2.loThresh <= solCount && (solCount < m_ug2.hiThresh || m_ug2.isLargeSpace)) {
            m_ug2.lastSuccessI = i;
            const int take
                = m_ug2.isLargeSpace ? std::min(ug2BatchLargeSpace, solCount) : m_ug2.loThresh;
            // Pick them at random rather than the first ones enumerated -
            // partial Fisher-Yates, so the picks stay distinct.
            m_ug2.loThreshWitnesses.clear();
            std::vector<int> indices(witnesses.size());
            for (size_t k = 0; k < indices.size(); ++k) indices[k] = static_cast<int>(k);
            for (int k = 0; k < take; ++k) {
                const size_t pick
                    = static_cast<size_t>(k) + (VL_RANDOM_RNG_I(rngr) % (indices.size() - k));
                std::swap(indices[k], indices[pick]);
                m_ug2.loThreshWitnesses.push_back(std::move(witnesses[indices[k]]));
            }
            solver << "(pop 1)\n";
            return true;
        }
        solver << "(pop 1)\n";
    }
    m_ug2.lastSuccessI = -1;
    return false;
}

void VlRandomizer::solveDiversity(VlRNG& rngr, VlSolverSession& sess,
                                  const std::map<std::string, std::string>* solvedp)
    VL_REQUIRES(sess.m_mutex) {
    // The variables still free: not of an earlier phase, which pins them
    std::vector<const VlRandomVar*> vars;
    bool hasArray = false;
    for (const auto& var : m_vars) {
        if (solvedp && solvedp->count(var.first)) continue;
        vars.push_back(var.second.get());
        if (var.second->dimension() > 0) hasArray = true;
    }
    if (hasArray) {
        solveDiversityXor(rngr, sess);
    } else if (solveDiversityPins(rngr, sess, vars) == VlSolverStatus::SAT) {
        applyModel(sess);
    }
}

VlSolverStatus VlRandomizer::solveDiversityPins(VlRNG& rngr, VlSolverSession& sess,
                                                const std::vector<const VlRandomVar*>& vars)
    VL_REQUIRES(sess.m_mutex) {
    std::iostream& os = sess.os();
    // Constraint sets told apart by their text and variables
    size_t key = std::hash<size_t>{}(vars.size());
    const auto mix = [&key](const std::string& str) {
        key ^= std::hash<std::string>{}(str) + 0x9e3779b97f4a7c15ULL + (key << 6) + (key >> 2);
    };
    for (const std::string& constraint : m_constraints) mix(constraint);
    for (const std::string& constraint : m_softConstraints) mix(constraint);
    for (const VlRandomVar* const varp : vars) mix(varp->name());
    if (sess.m_pinRecords.size() > MAX_PIN_RECORDS) sess.m_pinRecords.clear();
    std::vector<VlSolverSession::PinRecord>& records = sess.m_pinRecords[key];
    // Tie each free bit to a random target via an assumption literal. A variable whose pins
    // conflict is drawn again, which samples its legal values uniformly, else a conflicting
    // pin is dropped, one per round until compatible.
    struct Pin final {
        const VlRandomVar* m_varp;  // Variable pinned
        int m_bit;  // Its bit pinned
        size_t m_var;  // Index of the variable, among vars
        int m_target;  // Value pinned to, or -1 where not pinned
        int m_lit;  // Assumption literal holding the pin
        bool m_dropped;  // Dropped as conflicting
    };
    std::vector<Pin> pins;
    std::vector<int> pinOfLit;  // Per assumption literal, its pin
    const auto pinTo = [&](Pin& pin, int target) {
        pin.m_target = target;
        pin.m_lit = static_cast<int>(pinOfLit.size());
        pinOfLit.push_back(static_cast<int>(&pin - pins.data()));
        os << "(declare-fun __Va" << pin.m_lit << " () Bool)\n";
        os << "(assert (= __Va" << pin.m_lit << " (=";
        pin.m_varp->emitExtract(os, pin.m_bit);
        os << " #b" << target << ")))\n";
    };
    for (size_t v = 0; v < vars.size(); ++v) {
        for (int b = 0; b < vars[v]->totalWidth(); ++b) {
            pins.push_back({vars[v], b, v, -1, -1, false});
        }
    }
    if (records.size() < pins.size()) records.resize(pins.size());
    const auto drawVar = [&](size_t var) {
        for (size_t k = 0; k < pins.size(); ++k) {
            Pin& pin = pins[k];
            if (pin.m_var != var || pin.m_dropped) continue;
            const int target = VL_RANDOM_RNG_I(rngr) & 1;
            const VlSolverSession::PinRecord& record = records[k];
            // A value constraints may exclude is tried again now and then
            if (!record.m_kept[target] && record.m_dropped[target] >= PIN_EXCLUDED_AFTER
                && (record.m_dropped[target] % PIN_RETRY_EVERY)) {
                pin.m_target = -1;
            } else {
                pinTo(pin, target);
            }
        }
    };
    for (size_t v = 0; v < vars.size(); ++v) drawVar(v);
    std::vector<int> draws(vars.size(), 1);
    const int maxRounds = static_cast<int>(pins.size() + vars.size() * PIN_DRAWS);
    for (int round = 0; round <= maxRounds; ++round) {
        os << "(check-sat-assuming (";
        for (const Pin& pin : pins) {
            if (pin.m_target >= 0 && !pin.m_dropped) os << " __Va" << pin.m_lit;
        }
        os << "))\n";
        const VlSolverStatus status = sess.readStatus();
        // On SAT the model is to be read; unknown or failure leaves the base solution
        if (status != VlSolverStatus::UNSAT) {
            if (status == VlSolverStatus::SAT) {
                for (size_t k = 0; k < pins.size(); ++k) {
                    const Pin& pin = pins[k];
                    if (pin.m_target < 0) continue;
                    VlSolverSession::PinRecord& record = records[k];
                    if (!pin.m_dropped) {
                        record.m_kept[pin.m_target] = true;
                    } else if (record.m_dropped[pin.m_target] < UINT8_MAX) {
                        ++record.m_dropped[pin.m_target];
                    }
                }
            }
            return status;
        }
        // The first literal of the core still assumed is a conflicting pin
        const std::vector<int> core = readUnsatAssumptions(sess);
        const auto it = std::find_if(core.begin(), core.end(), [&](int lit) {
            if (lit < 0 || lit >= static_cast<int>(pinOfLit.size())) return false;
            const Pin& pin = pins[pinOfLit[lit]];
            return pin.m_lit == lit && pin.m_target >= 0 && !pin.m_dropped;
        });
        if (it == core.end()) return VlSolverStatus::UNSAT;
        Pin& pin = pins[pinOfLit[*it]];
        // A value of the bit seen in a solution conflicts with the variable's other bits, so
        // the variable is drawn again; another may be excluded, so its pin is dropped
        const size_t k = &pin - pins.data();
        if (records[k].m_kept[pin.m_target] && draws[pin.m_var] < PIN_DRAWS) {
            ++draws[pin.m_var];
            drawVar(pin.m_var);
        } else {
            pin.m_dropped = true;
        }
    }
    return VlSolverStatus::UNSAT;
}

void VlRandomizer::solveDiversityXor(VlRNG& rngr, VlSolverSession& sess)
    VL_REQUIRES(sess.m_mutex) {
    std::iostream& os = sess.os();
    for (int i = 0; i < _VL_SOLVER_HASH_LEN_TOTAL; ++i) {
        os << "(assert ";
        randomConstraint(os, rngr, _VL_SOLVER_HASH_LEN);
        os << ")\n";
        os << "\n(check-sat)\n";
        if (sess.readStatus() != VlSolverStatus::SAT) break;
        if (!applyModel(sess)) break;
    }
}

// Re-add softs highest-priority first, dropping incompatible ones. Returns whether the
// assertions as left were last checked satisfiable, so need no check again.
bool VlRandomizer::relaxSoftConstraints(VlSolverSession& sess) VL_REQUIRES(sess.m_mutex) {
    if (m_softConstraints.empty()) return false;
    std::iostream& os = sess.os();
    os << "(push 1)\n";
    for (const auto& s : m_softConstraints) os << "(assert (= #b1 " << s << "))\n";
    os << "(check-sat)\n";
    const VlSolverStatus status = sess.readStatus();
    if (status == VlSolverStatus::SAT) return true;
    if (status == VlSolverStatus::FAIL) return false;
    os << "(pop 1)\n";
    for (auto it = m_softConstraints.rbegin(); it != m_softConstraints.rend(); ++it) {
        os << "(push 1)\n";
        os << "(assert (= #b1 " << *it << "))\n";
        os << "(check-sat)\n";
        const VlSolverStatus probe = sess.readStatus();
        if (probe == VlSolverStatus::FAIL) return false;
        if (probe != VlSolverStatus::SAT) os << "(pop 1)\n";
    }
    return false;
}

// Every complete run of digits in the reply, in order
static std::vector<int> scanIntRuns(const std::string& reply) {
    std::vector<int> idxs;
    std::string num;
    for (const char c : reply) {
        // Cap the run so a garbled reply cannot overflow std::stoi
        if (std::isdigit(static_cast<unsigned char>(c)) && num.size() < 9) {
            num += c;
        } else if (!num.empty()) {
            idxs.push_back(std::stoi(num));
            num.clear();
        }
    }
    if (!num.empty()) idxs.push_back(std::stoi(num));
    return idxs;
}

std::vector<int> VlRandomizer::readUnsatAssumptions(VlSolverSession& sess)
    VL_REQUIRES(sess.m_mutex) {
    sess.os() << "(get-unsat-assumptions)\n";
    std::string reply;
    if (!sess.readSExpr(reply)) return {};
    if (isSolverError(reply)) {
        warnSolverReply(reply);
        return {};
    }
    // The response lists only "__Va<N>" literals; collect each full integer run.
    return scanIntRuns(reply);
}

// Re-solve with named asserts so an unsat core can name the failing constraints
void VlRandomizer::reportUnsatSetup(VlSolverSession& sess,
                                    const std::vector<std::string>& uniqueExprs)
    VL_REQUIRES(sess.m_mutex) {
    std::iostream& os = sess.os();
    os << "(set-option :produce-unsat-cores true)\n";
    os << "(set-logic QF_ABV)\n";
    emitDefines(os);
    emitDeclares(os, false);
    emitAsserts(os, uniqueExprs, true);
    os << "(check-sat)\n";
    if (sess.readStatus() == VlSolverStatus::UNSAT) reportUnsatCore(sess);
}

void VlRandomizer::reportUnsatCore(VlSolverSession& sess) VL_REQUIRES(sess.m_mutex) {
    sess.os() << "(get-unsat-core)\n";
    std::string reply;
    if (!sess.readSExpr(reply)) return;
    if (isSolverError(reply)) {
        warnSolverReply(reply);
        return;
    }
    const std::vector<int> numbers = scanIntRuns(reply);
    if (Verilated::threadContextp()->warnUnsatConstr()) {
        for (const int n : numbers) {
            if (static_cast<size_t>(n) < m_constraints_line.size()) {
                const ConstraintLine& line = m_constraints_line[n];
                const std::string source = line.m_source;
                std::string msg = "UNSATCONSTR: Unsatisfied constraint";
                const size_t start = source.find_first_not_of(" \t");
                if (start != std::string::npos) msg += ": '" + source.substr(start) + "'";
                VL_WARN_MT(line.m_filename, static_cast<int>(line.m_linenum), "", msg.c_str());
            }
        }
    }
}

bool VlRandomizer::applyModel(VlSolverSession& sess) VL_REQUIRES(sess.m_mutex) {
    std::iostream& os = sess.os();
    size_t requested = 0;
    std::stringstream getValueStr;
    for (const auto& var : m_vars) {
        if (var.second->dimension() > 0) {
            auto arrVarsp = std::make_shared<const ArrayInfoMap>(m_arr_vars);
            var.second->setArrayInfo(arrVarsp);
            requested += var.second->countMatchingElements(m_arr_vars, var.second->name());
        } else {
            ++requested;
        }
        var.second->emitGetValue(getValueStr);
    }
    if (getValueStr.str() == "") {
        // Mark as m_checkOnly to skip generation of any subsequent solver calls
        m_checkOnly = true;
        return true;
    }
    os << "(get-value (" << getValueStr.str() << "))\n";
    std::string reply;
    if (!sess.readSExpr(reply)) return false;
    if (isSolverError(reply)) {
        warnSolverReply(reply);
        return false;
    }
    std::istringstream is{reply};
    return parseModel(is, requested);
}

bool VlRandomizer::parseModel(std::istream& is, size_t requested) {
    // Quasi-parse S-expression of the form ((x #xVALUE) (y #bVALUE) (z #xVALUE))
    char c = 0;
    is >> c;  // The '(' opening the readSExpr-balanced reply
    // Stage writes; commit only after the whole reply parses so failure keeps prior values
    std::vector<std::tuple<const VlRandomVar*, std::string, std::string>> staged;
    // Every requested term must come back exactly once, whether or not it is written
    std::set<std::string> answered;
    while (true) {
        if (VL_UNCOVERABLE(!(is >> c))) return false;  // Balanced reply breaks at ')' first
        if (c == ')') break;
        if (c != '(') {
            VL_WARN_MT(__FILE__, __LINE__, "randomize",
                       "Internal: Unable to parse solver's response: invalid S-expression");
            return false;
        }
        std::string name;
        std::string idx;
        std::string value;
        std::vector<std::string> indices;
        is >> name;
        indices.clear();
        if (name == "(select") {
            const std::string selectExpr = readUntilBalanced(is);
            name = parseNestedSelect(selectExpr, indices);
        }
        std::getline(is, value, ')');
        const auto it = m_vars.find(name);
        if (it == m_vars.end()) {
            VL_WARN_MT(__FILE__, __LINE__, "randomize",
                       "Internal: Unable to parse solver's response: unknown variable");
            return false;
        }
        const VlRandomVar& varr = *it->second;
        std::string key = name;
        for (const auto& index : indices) key += index;
        if (!answered.insert(key).second) {
            VL_WARN_MT(__FILE__, __LINE__, "randomize",
                       "Internal: Unable to parse solver's response: repeated variable");
            return false;
        }
        if (!varr.randModeIdxNone()) {
            // Static rand vars have their rand_mode in a class-package shared queue,
            // not the per-instance one.
            const VlQueue<CData>* const modep
                = m_staticVars.count(name) ? m_static_randmodep : m_randmodep;
            if (modep && !modep->at(varr.randModeIdx())) continue;
        }
        if (m_disabledVars.count(name)) continue;
        if (!indices.empty()) {
            std::ostringstream oss;
            oss << varr.name();
            for (const auto& hex_index : indices) {
                const size_t start = hex_index.find_first_not_of(" ");
                if (start == std::string::npos || hex_index.substr(start, 2) != "#x") {
                    VL_FATAL_MT(__FILE__, __LINE__, "randomize",
                                "hex_index contains invalid format");
                    continue;
                }
                std::string trimmed_hex = hex_index.substr(start + 2);
                if (!validSMTNum(hex_index)) {
                    VL_WARN_MT(__FILE__, __LINE__, "randomize",
                               "Internal: Unable to parse solver's response: invalid array index");
                    return false;
                }

                if (trimmed_hex.size() <= 8) {  // Small numbers: <= 32 bits
                    // Convert to decimal and output directly
                    oss << "[" << std::to_string(std::stoll(trimmed_hex, nullptr, 16)) << "]";
                } else {  // Large numbers: > 32 bits
                    // Trim leading zeros and handle empty case
                    trimmed_hex.erase(0, trimmed_hex.find_first_not_of('0'));
                    oss << "[" << (trimmed_hex.empty() ? "0" : trimmed_hex) << "]";
                }
            }
            const std::string indexed_name = oss.str();

            const auto iti = std::find_if(m_arr_vars.begin(), m_arr_vars.end(),
                                          [&indexed_name](const auto& entry) {
                                              return entry.second->m_name == indexed_name;
                                          });
            if (iti != m_arr_vars.end()) {
                std::ostringstream ss;
                ss << "#x" << std::hex << std::setw(8) << std::setfill('0')
                   << iti->second->m_index;
                idx = ss.str();
            } else {
                VL_FATAL_MT(__FILE__, __LINE__, "randomize",
                            "indexed_name not found in m_arr_vars");
            }
        }
        // Reject before any commit, so a bad value later in the reply cannot
        // leave earlier ones written
        if (!validSMTNum(value)) {
            VL_WARN_MT(__FILE__, __LINE__, "randomize",
                       "Internal: Unable to parse solver's response: invalid value");
            return false;
        }
        staged.emplace_back(&varr, idx, value);
    }
    if (answered.size() != requested) {
        VL_WARN_MT(__FILE__, __LINE__, "randomize",
                   "Internal: Unable to parse solver's response: incomplete model");
        return false;
    }
    for (const auto& entry : staged)
        std::get<0>(entry)->set(std::get<1>(entry), std::get<2>(entry));
    return true;
}

void VlRandomizer::hard(std::string constraint, std::initializer_list<const char*> varNames,
                        const char* filename, uint32_t linenum, const char* source) {
    m_constraints.emplace_back(std::move(constraint));
    // Stored for every constraint: a randomize() with clause registers its constraints
    // before markRandc() marks its randc variables, so whether the names are needed isn't
    // known yet here
    m_constraintVarNames.insert(m_constraintVarNames.end(), varNames.begin(), varNames.end());
    m_constraintVarEnds.push_back(m_constraintVarNames.size());
    if (filename[0] != '\0' || source[0] != '\0') {
        m_constraints_line.push_back({filename, linenum, source});
    }
}

void VlRandomizer::hard(const VlHardConstraint& row) {
    hard(row.constraint, row.varNames, row.filename, row.linenum, row.source);
}

void VlRandomizer::soft(std::string constraint, const char* /*filename*/, uint32_t /*linenum*/,
                        const char* /*source*/) {
    m_softConstraints.emplace_back(std::move(constraint));
}

void VlRandomizer::soft(const char* constraint, const char* filename, uint32_t linenum,
                        const char* source) {
    soft(std::string{constraint}, filename, linenum, source);
}

void VlRandomizer::soft_dist(std::string constraint, const char* /*filename*/,
                             uint32_t /*linenum*/, const char* /*source*/) {
    m_softConstraints.insert(m_softConstraints.begin() + m_nDistSofts++, std::move(constraint));
}

void VlRandomizer::disable_soft(const std::string& varName) {
    // IEEE 1800-2023 18.5.13: Remove all soft constraints referencing the variable
    const auto references
        = [&](const std::string& c) { return c.find(varName) != std::string::npos; };
    m_nDistSofts -= static_cast<int>(std::count_if(
        m_softConstraints.begin(), m_softConstraints.begin() + m_nDistSofts, references));
    m_softConstraints.erase(
        std::remove_if(m_softConstraints.begin(), m_softConstraints.end(), references),
        m_softConstraints.end());
}

void VlRandomizer::clearConstraints() {
    m_constraints.clear();
    m_constraintVarNames.clear();
    m_constraintVarEnds.clear();
    m_constraints_line.clear();
    m_solveBefore.clear();
    m_softConstraints.clear();
    m_nDistSofts = 0;
    m_uniqueArrays.clear();  // Re-registered by constraint setup
    // Keep m_vars for class member randomization
}

void VlRandomizer::forget_vars(const std::string& prefix) {
    auto it = m_vars.lower_bound(prefix);
    while (it != m_vars.end() && it->first.compare(0, prefix.size(), prefix) == 0) {
        it = m_vars.erase(it);
    }
}

void VlRandomizer::clearAll() {
    clearConstraints();
    m_vars.clear();
    m_enumRanges.clear();
    m_randcVarNames.clear();
    m_randcUsedValues.clear();
    m_randcConstraintHash = 0;
}

void VlRandomizer::markEnum(const std::string& name, const std::string& range) {
    m_enumRanges[name] = range;
}

void VlRandomizer::markRandc(const std::string& name) { m_randcVarNames.insert(name); }

void VlRandomizer::solveBefore(const std::string& beforeName, const std::string& afterName) {
    m_solveBefore.emplace_back(beforeName, afterName);
}

bool VlRandomizer::buildSolveLayers(std::vector<std::vector<std::string>>& layersr) {
    std::map<std::string, std::set<std::string>> graph;
    std::map<std::string, int> inDegree;
    std::set<std::string> solveBeforeVars;

    for (const auto& pair : m_solveBefore) {
        const std::string& before = pair.first;
        const std::string& after = pair.second;
        // Only consider variables that are actually registered
        if (m_vars.find(before) == m_vars.end() || m_vars.find(after) == m_vars.end()) continue;
        graph[before].insert(after);
        solveBeforeVars.insert(before);
        solveBeforeVars.insert(after);
        if (inDegree.find(before) == inDegree.end()) inDegree[before] = 0;
        if (inDegree.find(after) == inDegree.end()) inDegree[after] = 0;
    }

    // "solve x before y": edge x -> y, in-degree of y increases
    for (const auto& entry : graph) {
        for (const auto& to : entry.second) { inDegree[to]++; }
    }

    std::set<std::string> remaining = solveBeforeVars;
    while (!remaining.empty()) {
        std::vector<std::string> currentLayer;
        for (const auto& var : remaining) {
            if (inDegree[var] == 0) currentLayer.push_back(var);
        }
        if (currentLayer.empty()) {
            VL_WARN_MT("", 0, "randomize", "Circular dependency in solve-before constraints");
            return false;
        }
        std::sort(currentLayer.begin(), currentLayer.end());
        for (const auto& var : currentLayer) {
            remaining.erase(var);
            if (graph.count(var)) {
                for (const auto& to : graph[var]) { inDegree[to]--; }
            }
        }
        layersr.push_back(std::move(currentLayer));
    }
    return true;
}

const char* VlRandomizer::phasedLogic() const {
    for (const auto& var : m_vars) {
        if (var.second->dimension() == 0) continue;
        if (!var.second->hasMatchingElements(m_arr_vars, var.second->name())) return "ALL";
    }
    return "QF_ABV";
}

bool VlRandomizer::nextPhased(VlRNG& rngr, VlSolverSession& sess,
                              const std::vector<std::string>& uniqueExprs)
    VL_REQUIRES(sess.m_mutex) {
    // Solve layer by layer with ALL constraints, pinning earlier layers
    std::vector<std::vector<std::string>> layers;
    if (!buildSolveLayers(layers)) return false;

    // No layers means no solve_before pair survived
    if (layers.empty()) return nextFlat(rngr, sess, uniqueExprs);

    VlSolverTxn txn{sess};
    if (!txn.ok()) return false;
    // Retry once with the randc cycle cleared, as nextFlat does
    bool exhausted = false;
    if (solvePhases(rngr, sess, layers, uniqueExprs, exhausted)) return true;
    if (!exhausted) return false;
    m_randcUsedValues.clear();
    sess.os() << "(reset)\n";
    return solvePhases(rngr, sess, layers, uniqueExprs, exhausted);
}

bool VlRandomizer::solvePhases(VlRNG& rngr, VlSolverSession& sess,
                               const std::vector<std::vector<std::string>>& layers,
                               const std::vector<std::string>& uniqueExprs, bool& exhaustedr)
    VL_REQUIRES(sess.m_mutex) {
    std::iostream& os = sess.os();
    std::map<std::string, std::string> solvedValues;  // varName -> SMT value literal
    const char* const logicp = phasedLogic();

    for (size_t phase = 0; phase < layers.size(); phase++) {
        const bool isFinalPhase = (phase == layers.size() - 1);

        os << "(set-option :produce-models true)\n";
        if (!solverSamples()) {
            // Lets the scalar pin path learn which free-bit assumptions conflict.
            os << "(set-option :produce-unsat-assumptions true)\n";
        } else {
            emitSolverSeed(os, rngr);
        }
        os << "(set-logic " << logicp << ")\n";
        emitDefines(os);
        emitDeclares(os, false);

        for (const auto& entry : solvedValues) {
            os << "(assert (= " << entry.first << " " << entry.second << "))\n";
        }
        emitAsserts(os, uniqueExprs, false);

        // Randc: exclude previously used values
        emitRandcExclusions(os);

        // Soft constraints participate in every phase, priority-ordered.
        const bool relaxedSat = relaxSoftConstraints(sess);

        // Initial check-sat WITHOUT diversity (guaranteed sat if constraints are consistent)
        if (!relaxedSat) os << "(check-sat)\n";
        const VlSolverStatus status = relaxedSat ? VlSolverStatus::SAT : sess.readStatus();
        if (status != VlSolverStatus::SAT) {
            // Only exhausted randc values are worth a retry; a lost solver is not
            if (status == VlSolverStatus::UNSAT) exhaustedr = !m_randcUsedValues.empty();
            return false;
        }

        if (isFinalPhase) {
            if (!applyModel(sess)) return false;
            if (!solverSamples()) solveDiversity(rngr, sess, &solvedValues);
            // Record solved randc values for future exclusion
            recordRandcValues();
        } else {
            if (!solvePhaseValues(sess, rngr, layers[phase], solvedValues)) return false;
            os << "(reset)\n";
        }
    }

    return true;
}

// Intermediate phase: extract this layer's values, then optionally try one diversity round
bool VlRandomizer::solvePhaseValues(VlSolverSession& sess, VlRNG& rngr,
                                    const std::vector<std::string>& layerVars,
                                    std::map<std::string, std::string>& solvedValuesr)
    VL_REQUIRES(sess.m_mutex) {
    std::iostream& os = sess.os();
    const auto emitGetValueCmd = [&]() {
        os << "(get-value (";
        for (const auto& varName : layerVars) {
            const auto it = m_vars.find(varName);
            if (it->second->dimension() > 0) {
                auto arrVarsp = std::make_shared<const ArrayInfoMap>(m_arr_vars);
                it->second->setArrayInfo(arrVarsp);
                // Enumerable arrays: query each element for a QF_ABV-safe pin.
                if (it->second->hasMatchingElements(m_arr_vars, it->second->name())) {
                    it->second->emitGetValue(os);
                    continue;
                }
            }
            os << varName << " ";
        }
        os << "))\n";
    };
    // Get baseline values (deterministic, always valid)
    emitGetValueCmd();
    if (!readPhaseValues(sess, solvedValuesr)) return false;
    if (solverSamples()) return true;

    // Try diversity, scoped to this layer's own vars -- see randomConstraint's comment: pin
    // their bits, or for an array add a random constraint.  If sat, get updated (more
    // diverse) values, else keep baseline values.
    std::vector<const VlRandomVar*> vars;
    bool hasArray = false;
    for (const auto& varName : layerVars) {
        const VlRandomVar* const varp = m_vars.find(varName)->second.get();
        vars.push_back(varp);
        if (varp->dimension() > 0) hasArray = true;
    }
    VlSolverStatus status;
    if (hasArray) {
        os << "(assert ";
        randomConstraint(os, rngr, _VL_SOLVER_HASH_LEN, &layerVars);
        os << ")\n";
        os << "(check-sat)\n";
        status = sess.readStatus();
    } else {
        status = solveDiversityPins(rngr, sess, vars);
    }
    if (status == VlSolverStatus::SAT) {
        emitGetValueCmd();
        (void)readPhaseValues(sess, solvedValuesr);
    } else if (status == VlSolverStatus::FAIL) {
        // Only the diversity commands can be unanswered, and the next phase starts with a
        // (reset), so get back in step here and keep the baseline values
        sess.resync();
    }
    return true;
}

bool VlRandomizer::readPhaseValues(VlSolverSession& sess,
                                   std::map<std::string, std::string>& solvedValuesr)
    VL_REQUIRES(sess.m_mutex) {
    std::string reply;
    if (!sess.readSExpr(reply)) return false;
    if (isSolverError(reply)) {
        warnSolverReply(reply);
        return false;
    }
    std::istringstream is{reply};
    return parsePhaseValues(is, solvedValuesr);
}

bool VlRandomizer::parsePhaseValues(std::istream& is,
                                    std::map<std::string, std::string>& solvedValuesr) {
    // Parse ((name value) ...): one paren-depth counter drives every match.
    char c = 0;
    is >> c;  // outer '('
    if (c != '(') return false;
    int depth = 1;
    std::string tokens[2];
    std::string cur;
    int fields = 0;
    const auto flush = [&]() {
        if (cur.empty()) return;
        if (fields < 2) tokens[fields] = cur;
        ++fields;
        cur.clear();
    };
    while (depth > 0 && is.get(c)) {
        if (c == '(') {
            ++depth;
            if (depth >= 3) cur += c;
        } else if (c == ')') {
            --depth;
            if (depth >= 2) {
                cur += c;
            } else if (depth == 1) {
                flush();
                if (fields == 2) solvedValuesr[tokens[0]] = tokens[1];
                fields = 0;
            }
        } else if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (depth >= 3) {
                cur += c;
            } else {
                flush();
            }
        } else {
            cur += c;
        }
    }
    return true;
}

#ifdef VL_DEBUG
void VlRandomizer::dump() const {
    for (const auto& var : m_vars) {
        VL_PRINTF("Variable (%d): %s\n", var.second->width(), var.second->name().c_str());
    }
    for (const std::string& c : m_constraints) VL_PRINTF("Constraint: %s\n", c.c_str());
}
#endif
