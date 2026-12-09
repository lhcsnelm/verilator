// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checks(gotv,expv) do if ((gotv) != (expv)) begin $write("%%Error: %s:%0d:  got='%s' exp='%s'\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// A string formatted in one branch of a conditional is not formatted when the other is taken

class Cls;
  string s = "x";
endclass

module t;
  initial begin
    Cls c;
    string r;
    r = (c != null) ? $sformatf("<%s>", c.s) : "null";
    `checks(r, "null");
    r = $sformatf("[%s]", (c != null) ? $sformatf("<%s>", c.s) : "null");
    `checks(r, "[null]");
    c = new;
    r = (c != null) ? $sformatf("<%s>", c.s) : "null";
    `checks(r, "<x>");
    r = $sformatf("[%s]", (c != null) ? $sformatf("<%s>", c.s) : "null");
    `checks(r, "[<x>]");
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
