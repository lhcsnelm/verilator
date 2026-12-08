// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// A soft constraint under an if/else or implication constraint stays soft
// (IEEE 1800-2023 18.5.14), each on its own

class Item;
  rand bit sel;
  rand bit mode;
  rand bit [3:0] x;
  rand bit [3:0] a;
  rand bit [3:0] b;
  rand bit [3:0] c;
  rand bit [3:0] d;
  rand bit [3:0] e;
  rand bit [3:0] arr[3];
  rand bit [3:0] arr2[3];
  rand bit q[4];
  rand bit p[4];
  bit cond = 1;
  constraint sel_c {sel == 1; mode == 0;}
  constraint x_c {
    if (cond) soft x == 1;
    else soft x == 2;
  }
  constraint ab_c {
    if (cond) {
      soft a == 3;
      soft b == 4;
    }
  }
  constraint c_c {
    if (sel) {
      if (!mode) soft c == 5;
    }
  }
  constraint d_c {sel -> {soft d == 6;}}
  constraint e_c {if (cond) soft e;}
  constraint arr_c {if (sel) foreach (arr[i]) soft arr[i] == 4'(i);}
  constraint arr2_c {foreach (arr2[i]) if (i > 0) soft arr2[i] == 7;}
  constraint q_c {foreach (q[i]) if (cond) q[i] dist {0 := 9, 1 := 1};}
  constraint p_c {if (cond) foreach (p[i]) p[i] dist {0 := 9, 1 := 1};}
endclass

class Weighted;
  rand bit sel;
  rand bit [3:0] x;
  constraint c {
    if (sel) {
      soft x == 5;
      x dist {1 :/ 90, 2 :/ 10};
    }
  }
endclass

module t;
  initial begin
    automatic Item it = new;
    automatic Weighted w = new;
    int ok;
    int ones;
    // Kept when nothing overrides them
    repeat (10) begin
      ok = it.randomize();
      `checkd(ok, 1);
      `checkd(it.x, 1);
      `checkd(it.a, 3);
      `checkd(it.b, 4);
      `checkd(it.c, 5);
      `checkd(it.d, 6);
      `checkd(it.e != 0, 1);
      foreach (it.arr[i]) `checkd(it.arr[i], 4'(i));
      `checkd(it.arr2[1], 7);
      `checkd(it.arr2[2], 7);
    end
    // Each overridden on its own
    repeat (10) begin
      ok = it.randomize() with {
        x > 10;
        b > 10;
        c == 0;
        d == 0;
        e == 0;
        arr[1] == 9;
        arr2[1] == 2;
        q[0] == 1;
        p[0] == 1;
      };
      `checkd(ok, 1);
      `checkd(it.x > 10, 1);
      `checkd(it.a, 3);
      `checkd(it.b > 10, 1);
      `checkd(it.arr[0], 0);
      `checkd(it.arr[1], 9);
      `checkd(it.arr[2], 2);
      `checkd(it.arr2[1], 2);
      `checkd(it.arr2[2], 7);
      `checkd(it.q[0], 1);
      `checkd(it.p[0], 1);
    end
    it.cond = 0;
    ok = it.randomize();
    `checkd(ok, 1);
    `checkd(it.x, 2);
    ok = it.randomize() with {x > 10;};
    `checkd(ok, 1);
    `checkd(it.x > 10, 1);
    // An inline soft under an if
    it.cond = 1;
    ok = it.randomize() with {
      if (sel) soft a == 8;
      a < 8;
    };
    `checkd(ok, 1);
    `checkd(it.a, 3);
    // A soft overridden leaves the weights of a dist beside it, as of 270 expected
    ones = 0;
    repeat (300) begin
      ok = w.randomize() with {sel == 1;};
      `checkd(ok, 1);
      ones += w.x == 1;
    end
    if (ones < 220) $stop;
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
