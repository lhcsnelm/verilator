// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// A '$' bound is the least or greatest value of the constrained variable's type
class Cls;
  rand bit [7:0] lo8;
  rand bit [7:0] hi8;
  rand bit [63:0] lo64;
  rand bit [63:0] hi64;
  constraint c {
    lo8 inside {[$ : 20]};
    hi8 inside {[8'hf0 : $]};
    lo64 inside {[$ : 64'h10]};
    hi64 inside {[64'h8000_0000_0000_0000 : $]};
  }
endclass

module t;
  initial begin
    Cls c;
    int randomize_result;
    c = new;
    repeat (20) begin
      randomize_result = c.randomize();
      `checkd(randomize_result, 1);
      `checkd(c.lo8 <= 20, 1);
      `checkd(c.hi8 >= 8'hf0, 1);
      `checkd(c.lo64 <= 64'h10, 1);
      `checkd(c.hi64 >= 64'h8000_0000_0000_0000, 1);
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
