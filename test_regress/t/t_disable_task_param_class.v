// DESCRIPTION: Verilator: Verilog Test module
//
// Classes below a parameterized base class disable their own and inherited tasks by name.
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

class Base #(int W = 1);
endclass

class Mid extends Base #(2);
  int count;
  task rsp();
    forever begin
      #10;
      count++;
    end
  endtask
  task run_own();
    fork
      rsp();
    join_none
    #25;
    disable rsp;
  endtask
endclass

class Cls extends Mid;
  task run_inherited();
    fork
      rsp();
    join_none
    #25;
    disable rsp;
  endtask
endclass

module t;
  Cls c;
  initial begin
    c = new;
    c.run_own();
    #50;
    `checkd(c.count, 2);
    c.run_inherited();
    #50;
    `checkd(c.count, 4);
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
