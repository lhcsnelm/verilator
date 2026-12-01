// DESCRIPTION: Verilator: Verilog Test module
//
// Processes wait for the NBA region, as UVM's uvm_wait_for_nba_region does per sequence item,
// more times in one time step than the convergence limit for settling logic.
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d (%s !== %s)\n", `__FILE__,`__LINE__, (gotv), (expv), `"gotv`", `"expv`"); `stop; end while(0);
// verilog_format: on

class Waiter;
  int nba = 0;
  int next_nba = 0;
  task wait_for_nba_region();
    ++next_nba;
    nba <= next_nba;
    @(nba);
  endtask
endclass

module t;
  localparam int N = 30000;
  int nba = 0;
  int next_nba = 0;
  int resumed = 0;
  int class_resumed = 0;
  Waiter waiter = new;

  task automatic wait_for_nba_region();
    ++next_nba;
    nba <= next_nba;
    @(nba);
  endtask

  initial begin
    for (int i = 0; i < N; ++i) begin
      wait_for_nba_region();
      ++resumed;
    end
  end

  initial begin
    for (int i = 0; i < N; ++i) begin
      waiter.wait_for_nba_region();
      ++class_resumed;
    end
  end

  initial begin
    #1;
    `checkd(resumed, N);
    `checkd(class_resumed, N);
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
