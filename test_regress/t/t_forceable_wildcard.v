// DESCRIPTION: Verilator: Verilog Test module
//
// A wildcard forceable makes the signals it can force forceable, and leaves out
// strings, parameters, unpacked arrays of non-bitwise types, class and
// package variables, and signals passed by reference.
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

package pkg;
  string pkg_name = "pkg";
  int pkg_count;
endpackage

class Cls;
  string name = "cls";
  int count;
  static function void set_inout(inout int r);
    r = 3;
  endfunction
endclass

module t;
  parameter string PNAME = "t";
  localparam int PWIDTH = 8;
  string str = "str";
  real reals[2];
  logic [PWIDTH-1:0] sig;
  logic [PWIDTH-1:0] arr[2];
  struct packed {
    logic valid;
    logic [6:0] data;
  } pstruct;
  Cls obj;
  int refd;

  assign sig = 8'h5a;
  assign pstruct = {1'b1, 7'h12};

  initial begin
    obj = new;
    arr[0] = sig;
    reals[0] = 1.5;
    pkg::pkg_count = 1;
    Cls::set_inout(refd);
    $display("%s %s %s %s %0d %0d %0d", PNAME, str, obj.name, pkg::pkg_name, arr[0], pstruct.data,
             refd);
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
