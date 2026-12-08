// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// A class constraint on a reduction of an array that only a randomize() with sizes

class Sub;
  rand bit [7:0] arr[];
  rand bit [7:0] q[$];
  constraint c_q {q.sum() == 8'd20;}
endclass

class Own;
  rand bit [7:0] arr[];
  constraint c {arr.sum() == 8'd10;}
endclass

class Holder;
  rand Sub s;
  constraint c {s.arr.sum() == 8'd10;}
  function new;
    s = new;
  endfunction
endclass

module t;
  initial begin
    Own o;
    Holder h;
    int ok;
    o = new;
    h = new;
    repeat (3) begin
      ok = o.randomize() with {arr.size() == 3;};
      `checkd(ok, 1);
      `checkd(o.arr.size(), 3);
      `checkd(o.arr.sum(), 10);
      ok = h.randomize() with {
        s.arr.size() == 4;
        s.q.size() == 2;
      };
      `checkd(ok, 1);
      `checkd(h.s.arr.size(), 4);
      `checkd(h.s.arr.sum(), 10);
      `checkd(h.s.q.size(), 2);
      `checkd(h.s.q.sum(), 20);
    end
    // Without a randomize() with sizing them, the reductions hold for the current sizes
    ok = o.randomize();
    `checkd(ok, 1);
    `checkd(o.arr.size(), 3);
    `checkd(o.arr.sum(), 10);
    ok = h.randomize();
    `checkd(ok, 1);
    `checkd(h.s.arr.size(), 4);
    `checkd(h.s.arr.sum(), 10);
    `checkd(h.s.q.sum(), 20);
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
