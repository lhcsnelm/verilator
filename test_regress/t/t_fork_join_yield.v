// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);

// A parent blocks at a join, so resumes after the processes already resumed in the same time
// step, also when its forked processes complete without blocking (IEEE 1800-2023 9.3.2)
module t;
  logic clk = 0;
  int q[$];
  int flag_any, flag_all, flag_late;
  int seen_any, seen_all, seen_late;

  initial begin
    @(posedge clk);
    fork
      wait (q.size() != 0);
      #5;
    join_any
    disable fork;
    seen_any = flag_any;
  end
  initial begin
    @(posedge clk);
    fork
      q.push_back(2);
      q.push_back(3);
    join
    seen_all = flag_all;
  end
  initial begin
    @(posedge clk);
    fork
      @(negedge clk);
    join
    seen_late = flag_late;
  end
  initial begin
    @(posedge clk);
    flag_any = 1;
    flag_all = 1;
    @(negedge clk);
    flag_late = 1;
  end

  initial begin
    q.push_back(1);
    #1 clk = 1;
    #1 clk = 0;
    #1;
    `checkd(seen_any, 1);
    `checkd(seen_all, 1);
    `checkd(seen_late, 1);
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
