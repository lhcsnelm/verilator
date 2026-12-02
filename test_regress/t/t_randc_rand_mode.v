// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// A randc variable with rand_mode off keeps its value, though its cycle has used it, and the
// cycles of the others go on
class Item;
  randc bit [1:0] c;
  randc bit [1:0] d;
  rand bit [2:0] x;
  constraint c_x {
    x > {1'b0, c};
    x >= {1'b0, d};
  }
endclass

module t;
  initial begin
    automatic Item it = new;
    automatic bit [1:0] kept;
    automatic int seen[4];
    for (int i = 0; i < 8; ++i) begin
      `checkd(it.randomize(), 1);
      if (i == 0) begin
        kept = it.c;
        it.c.rand_mode(0);
      end
      `checkd(it.c, kept);
      ++seen[it.d];
      if (i % 4 == 3) begin
        foreach (seen[v]) begin
          `checkd(seen[v], 1);
          seen[v] = 0;
        end
      end
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
