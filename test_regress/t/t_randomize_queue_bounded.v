// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// A bounded queue holds at most its bound + 1 elements (IEEE 1800-2023 7.10.5), so a solved
// size of one keeps to that, whether the queue is sized by a constraint of its own class,
// through a handle, inline, or by std::randomize.

typedef bit [7:0] q4_t[$:3];

class Inner;
  rand q4_t q;
endclass

class Item;
  rand bit [7:0] q[$:3];
  rand Inner h;
  rand bit [7:0] w[$:2];
  constraint q_c {
    q.size() >= 2;
    q.size() <= 10;
  }
  constraint h_c {
    h.q.size() >= 2;
    h.q.size() <= 10;
  }
  function new;
    h = new;
  endfunction
endclass

module t;
  // Test: a size constraint of the queue's class, and through a handle
  task automatic test_class;
    Item it = new;
    int ok;
    repeat (20) begin
      ok = it.randomize();
      `checkd(ok, 1);
      `checkd(it.q.size() inside {[2:4]}, 1);
      `checkd(it.h.q.size() inside {[2:4]}, 1);
    end
    ok = it.randomize() with {q.size() == 4;};
    `checkd(ok, 1);
    `checkd(it.q.size(), 4);
    ok = it.randomize() with {q.size() == 5;};
    `checkd(ok, 0);
  endtask

  // Test: an inline size constraint
  task automatic test_inline;
    Item it = new;
    int ok;
    repeat (20) begin
      ok = it.randomize() with {
        w.size() >= 1;
        w.size() <= 10;
      };
      `checkd(ok, 1);
      `checkd(it.w.size() inside {[1:3]}, 1);
    end
  endtask

  // Test: std::randomize of a queue
  task automatic test_std;
    bit [7:0] sq[$:4];
    int ok;
    repeat (20) begin
      ok = std::randomize(sq) with {
        sq.size() >= 1;
        sq.size() <= 10;
      };
      `checkd(ok, 1);
      `checkd(sq.size() inside {[1:5]}, 1);
    end
  endtask

  initial begin
    test_class();
    test_inline();
    test_std();
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
