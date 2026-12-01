// DESCRIPTION: Verilator: Verilog Test module
//
// Waits on class members that come true in one time step resume in the order their conditions
// came true, not the order they started waiting, as a scoreboard must see a monitor's item
// before the sequence whose driver responded later in that time step checks it.
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

class Box;
  int q[$];
  int done_id = -1;
  int mirror = 0;
  int seen = 0;
  int seen_ref = 0;
  task seq_wait();
    wait (done_id == 1);
    seen = mirror;
  endtask
  task sb_wait();
    wait (q.size() > 0);
    mirror = q.pop_front();
  endtask
  static task set_ref(ref int a, ref int b);
    a = 1;
    b = 1;
  endtask
  task ref_wait();  // A variable waited on, written as a later argument by reference
    int unused = 0;
    int ready = 0;
    fork
      wait (ready == 1);
    join_none
    set_ref(unused, ready);
    wait fork;
    seen_ref = 1;
  endtask
endclass

module t;
  Box b;
  logic clk = 0;
  always #5 clk = ~clk;
  initial begin
    b = new;
    fork
      b.seq_wait();
      begin
        #2;
        b.sb_wait();
      end
      b.ref_wait();
    join_none
  end
  initial begin  // Like a monitor, then a driver, on one clock edge
    @(posedge clk);
    b.q.push_back(7);
  end
  initial begin
    @(posedge clk);
    b.done_id = 1;
  end
  initial begin
    #20;
    `checkd(b.seen, 7);
    `checkd(b.seen_ref, 1);
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
