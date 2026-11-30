// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

class Base #(int W = 1);
  task rsp();
    forever #10;
  endtask
endclass

class Cls extends Base #(2);
  task run();
    disable rsp;
  endtask
endclass

module t;
  Cls c = new;
endmodule
