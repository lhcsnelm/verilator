// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// A soft constraint holds where it can, whatever soft constraints of another class alike in
// variables and constraint counts could not

class Override;
  rand int x;
  constraint c_dist {soft x dist {5 := 1, 8 := 1};}
  constraint c_hard {x == 9;}
endclass

class Kept;
  rand int x;
  constraint c_soft {soft x == 5;}
  constraint c_dist {x dist {5 := 1, 8 := 1};}
endclass

module t;
  initial begin
    automatic Override o = new;
    automatic Kept k = new;
    int ok;
    repeat (40) begin
      ok = o.randomize();
      `checkd(ok, 1);
      `checkd(o.x, 9);
      ok = k.randomize();
      `checkd(ok, 1);
      `checkd(k.x, 5);
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
