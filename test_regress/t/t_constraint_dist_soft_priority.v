// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// The weights of a dist only distribute the solutions of the other constraints, soft ones
// included, however late the dist is (IEEE 1800-2023 18.5.4)

class Inner;
  rand bit [3:0] v;
  constraint c {soft v == 5;}
endclass

class Item;
  rand bit [3:0] x;
  rand bit [3:0] y;
  rand Inner inner = new;
  constraint soft_c {
    soft x == 5;
    soft y == 3;
  }
  constraint dist_c {
    x dist {5 := 1, 8 := 1};
    y dist {5 := 1, 8 := 1};
    inner.v dist {5 := 1, 8 := 1};
  }
endclass

module t;
  initial begin
    automatic Item it = new;
    int ok;
    int fives;
    fives = 0;
    repeat (100) begin
      ok = it.randomize();
      `checkd(ok, 1);
      `checkd(it.x, 5);
      `checkd(it.inner.v, 5);
      `checkd(it.y == 5 || it.y == 8, 1);
      fives += it.y == 5;
    end
    // A soft constraint the dist excludes leaves its weights, as of 50 expected
    if (fives < 20 || fives > 80) $stop;
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
