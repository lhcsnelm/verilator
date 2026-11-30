// DESCRIPTION: Verilator: Verilog Test module
//
// A bind applies only from the compilation unit or a module in the design, so the bind in
// a module that is not a top or instantiated (IEEE 1800-2023 23.11) is ignored.
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

package pkg;
  int count;
endpackage

module probe;
  initial begin
    $display("bound: %m");
    pkg::count++;
  end
endmodule

module sub;
endmodule

// Bound in by the compilation unit, so in the design
module chain;
  bind sub probe u_chained ();
endmodule

bind sub chain u_chain ();

// Not a top, as --top-module selects t
module unused_bind;
  bind sub probe u_unused ();
endmodule

module mid;
  sub u_sub ();
  bind sub probe u_mid ();
endmodule

module t;
  mid u_mid ();
  initial begin
    #1;
    `checkd(pkg::count, 2);
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
