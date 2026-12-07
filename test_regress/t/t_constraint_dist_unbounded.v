// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// A '$' bound of a dist range is the least or greatest value of the variable's type
class Cls;
  rand bit [7:0] u8;
  rand int s32;
  rand bit [63:0] u64;
  constraint c {
    u8 dist {[$ : 8'd20] := 1, [8'hf0 : $] :/ 1};
    s32 dist {[$ : -5] := 1, [5 : $] := 1};
    u64 dist {[64'h8000_0000_0000_0000 : $] :/ 1};
  }
endclass

module t;
  initial begin
    Cls c;
    int randomize_result;
    int low8;
    int neg32;
    c = new;
    low8 = 0;
    neg32 = 0;
    repeat (40) begin
      randomize_result = c.randomize();
      `checkd(randomize_result, 1);
      `checkd(c.u8 <= 8'd20 || c.u8 >= 8'hf0, 1);
      `checkd(c.s32 <= -5 || c.s32 >= 5, 1);
      `checkd(c.u64 >= 64'h8000_0000_0000_0000, 1);
      if (c.u8 <= 8'd20) ++low8;
      if (c.s32 < 0) ++neg32;
    end
    // Both ranges of each are picked
    `checkd(low8 > 0 && low8 < 40, 1);
    `checkd(neg32 > 0 && neg32 < 40, 1);
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
