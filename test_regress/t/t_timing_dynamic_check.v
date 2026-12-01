// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);

interface Bus;
  logic [3:0] sig = 0;
  logic clk = 0;
  clocking cb @(posedge clk);
  endclocking
endinterface

class Waiter;
  virtual Bus vif;
  int calls;
  event e;
  function new(virtual Bus vif);
    this.vif = vif;
  endfunction
  function bit is3();
    ++calls;
    return vif.sig == 3;
  endfunction
  task wait_level(output time t);
    wait (vif.sig == 3);
    t = $time;
  endtask
  task wait_edge(output time t);
    @(posedge vif.sig[2]);
    t = $time;
  endtask
  task wait_local(logic [3:0] lim, output time t);
    wait (vif.sig > lim);
    t = $time;
  endtask
  task wait_event(output time t);
    @(e);
    t = $time;
  endtask
  task wait_clocking(output time t);
    @(vif.cb);
    t = $time;
  endtask
  task wait_func();
    wait (is3());
  endtask
endclass

module t;
  Bus bus ();
  Waiter w;
  time t_level, t_edge, t_local, t_event1, t_event2, t_clocking;
  int calls_at_kill;
  process p;

  initial begin
    w = new(bus);
    fork
      w.wait_level(t_level);
      w.wait_edge(t_edge);
      w.wait_local(5, t_local);
      w.wait_event(t_event1);
      w.wait_event(t_event2);
      w.wait_clocking(t_clocking);
      begin
        p = process::self();
        w.wait_func();
        $stop;
      end
    join_none
    #1 bus.sig = 1;
    #1 bus.sig = 2;
    #1 p.kill();
    calls_at_kill = w.calls;
    #1 bus.sig = 4;
    #1 bus.sig = 3;
    #1 bus.sig = 6;
    #1 ->w.e;
    #1 bus.clk = 1;
    #1;
    `checkd(t_level, 5);
    `checkd(t_edge, 4);
    `checkd(t_local, 6);
    // Each waiter on an event sees it triggered
    `checkd(t_event1, 7);
    `checkd(t_event2, 7);
    `checkd(t_clocking, 8);
    // A killed process does not check its trigger
    `checkd(w.calls, calls_at_kill);
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
