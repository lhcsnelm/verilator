// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
`define checks(gotv,expv) do if ((gotv) != (expv)) begin $write("%%Error: %s:%0d:  got='%s' exp='%s'\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
`define checkp(gotv,expv_s) do begin string gotv_s; gotv_s = $sformatf("%p", gotv); if ((gotv_s) != (expv_s)) begin $write("%%Error: %s:%0d:  got='%s' exp='%s'\n", `__FILE__,`__LINE__, (gotv_s), (expv_s)); `stop; end end while(0);
// verilog_format: on

// Integral keys are ordered as signed or unsigned per the key type (IEEE 1800-2023 7.8.4)
class Keys #(
    type K = int
);
  // Keys in foreach order
  static function string fwd(int a[K]);
    foreach (a[i]) fwd = {fwd, $sformatf(" %0d", i)};
  endfunction
  // Keys in last/prev order
  static function string rev(int a[K]);
    K k;
    if (a.last(k) != 0)
      do rev = {rev, $sformatf(" %0d", k)}; while (a.prev(k) != 0);
  endfunction
endclass

class Cls;
  int m_a[shortint];
endclass

module t;
  typedef logic signed [4:0] k5_t;
  typedef logic signed [38:0] k39_t;
  typedef logic signed [94:0] k95_t;
  typedef enum int {
    NEG = -2,
    ZERO = 0,
    POS = 5
  } e_t;

  initial begin
    // Test: int keys
    logic [7:0] bi[int];
    int jk;
    bi[2] = 8'h2;
    bi[-1] = 8'h1;
    void'(bi.first(jk));
    `checkd(jk, -1);
    void'(bi.last(jk));
    `checkd(jk, 2);
    jk = -1;
    `checkd(bi.next(jk), 1);
    `checkd(jk, 2);
    `checkd(bi.prev(jk), 1);
    `checkd(jk, -1);
    `checkd(bi.prev(jk), 0);
    `checkp(bi, "'{'hffffffff:'h1, 'h2:'h2}");
    `checkd(bi.exists(-1), 1);
    bi.delete(-1);
    `checkd(bi.exists(-1), 0);
    `checkd(bi.size(), 1);
  end

  initial begin
    // Test: native signed widths
    int ab[byte];
    int as[shortint];
    int ai[int];
    int al[longint];
    int ag[integer];
    ab[3] = 0;
    ab[-128] = 0;
    ab[-1] = 0;
    ab[127] = 0;
    `checks(Keys#(byte)::fwd(ab), " -128 -1 3 127");
    `checks(Keys#(byte)::rev(ab), " 127 3 -1 -128");
    as[3] = 0;
    as[-32768] = 0;
    as[-1] = 0;
    `checks(Keys#(shortint)::fwd(as), " -32768 -1 3");
    `checks(Keys#(shortint)::rev(as), " 3 -1 -32768");
    ai[3] = 0;
    ai[-2147483648] = 0;
    ai[-1] = 0;
    ai[2147483647] = 0;
    `checks(Keys#(int)::fwd(ai), " -2147483648 -1 3 2147483647");
    `checks(Keys#(int)::rev(ai), " 2147483647 3 -1 -2147483648");
    al[3] = 0;
    al[-64'sd5000000000] = 0;
    al[-1] = 0;
    `checks(Keys#(longint)::fwd(al), " -5000000000 -1 3");
    `checks(Keys#(longint)::rev(al), " 3 -1 -5000000000");
    ag[3] = 0;
    ag[-7] = 0;
    `checks(Keys#(integer)::fwd(ag), " -7 3");
    `checks(Keys#(integer)::rev(ag), " 3 -7");
  end

  initial begin
    // Test: odd signed widths
    int a5[k5_t];
    int a39[k39_t];
    int a95[k95_t];
    k95_t big;
    a5[5'sd3] = 0;
    a5[-5'sd16] = 0;
    a5[-5'sd1] = 0;
    a5[5'sd15] = 0;
    `checks(Keys#(k5_t)::fwd(a5), " -16 -1 3 15");
    `checks(Keys#(k5_t)::rev(a5), " 15 3 -1 -16");
    a39[39'sd3] = 0;
    a39[-39'sd274877906944] = 0;
    a39[-39'sd1] = 0;
    `checks(Keys#(k39_t)::fwd(a39), " -274877906944 -1 3");
    `checks(Keys#(k39_t)::rev(a39), " 3 -1 -274877906944");
    big = 1;
    big = big << 70;
    a95[big] = 0;
    a95[-big] = 0;
    a95[-1] = 0;
    a95[3] = 0;
    `checks(Keys#(k95_t)::fwd(a95), $sformatf(" %0d -1 3 %0d", -big, big));
    `checks(Keys#(k95_t)::rev(a95), $sformatf(" %0d 3 -1 %0d", big, -big));
  end

  initial begin
    // Test: enum keys with a signed base
    int a[e_t];
    a[POS] = 0;
    a[NEG] = 0;
    a[ZERO] = 0;
    `checks(Keys#(e_t)::fwd(a), " -2 0 5");
    `checks(Keys#(e_t)::rev(a), " 5 0 -2");
  end

  initial begin
    // Test: unsigned keys stay unsigned
    int a[int unsigned];
    a[3] = 0;
    a[32'hffffffff] = 0;
    `checks(Keys#(int unsigned)::fwd(a), " 3 4294967295");
  end

  initial begin
    // Test: assignment orders keys by the target's key type
    int au[bit [31:0]];
    int as[int];
    au[3] = 0;
    au[32'hffffffff] = 0;
    as = au;
    `checks(Keys#(int)::fwd(as), " -1 3");
    au = as;
    `checks(Keys#(bit [31:0])::fwd(au), " 3 4294967295");
  end

  initial begin
    // Test: assignment orders keys by the target's key type in nested arrays
    int au[bit [31:0]];
    au[3] = 0;
    au[32'hffffffff] = 0;
    begin
      int nu[string][bit [31:0]];
      int ns[string][int];
      nu["a"] = au;
      ns = nu;
      `checks(Keys#(int)::fwd(ns["a"]), " -1 3");
    end
    begin
      int qu[$][bit [31:0]];
      int qs[$][int];
      qu.push_back(au);
      qs = qu;
      `checks(Keys#(int)::fwd(qs[0]), " -1 3");
    end
    begin
      int qu[$:2][bit [31:0]];
      int qs[$:2][int];
      qu.push_back(au);
      qs = qu;
      `checks(Keys#(int)::fwd(qs[0]), " -1 3");
    end
    begin
      int du[][bit [31:0]];
      int ds[][int];
      du = new[1];
      du[0] = au;
      ds = du;
      `checks(Keys#(int)::fwd(ds[0]), " -1 3");
    end
    begin
      int uu[3:1][bit [31:0]];
      int us[3:1][int];
      uu[2] = au;
      us = uu;
      `checks(Keys#(int)::fwd(us[2]), " -1 3");
    end
    begin
      int uu[1:257][bit [31:0]];
      int us[1:257][int];
      uu[257] = au;
      us = uu;
      `checks(Keys#(int)::fwd(us[257]), " -1 3");
    end
    begin
      int qu[$][bit [31:0]];
      int aqu[string][$][bit [31:0]];
      int aqs[string][$][int];
      qu.push_back(au);
      aqu["a"] = qu;
      aqs = aqu;
      `checks(Keys#(int)::fwd(aqs["a"][0]), " -1 3");
    end
    begin
      int auu[string][2][bit [31:0]];
      int aus[string][2][int];
      auu["a"][1] = au;
      aus = auu;
      `checks(Keys#(int)::fwd(aus["a"][1]), " -1 3");
    end
  end

  initial begin
    // Test: class member
    Cls c;
    shortint k;
    c = new;
    c.m_a[7] = 0;
    c.m_a[-7] = 0;
    void'(c.m_a.first(k));
    `checkd(k, -7);
    void'(c.m_a.last(k));
    `checkd(k, 7);
  end

  initial begin
    #1;
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
