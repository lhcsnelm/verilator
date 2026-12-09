// DESCRIPTION: Verilator: Verilog Test module
//
// Constraints on the sizes of the elements of a dynamic array or queue.
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d (%s !== %s)\n", `__FILE__,`__LINE__, (gotv), (expv), `"gotv`", `"expv`"); `stop; end while(0);
// verilog_format: on

class Cls;
  rand int unsigned dyn[][];
  rand bit [7:0] q[$][];
  constraint dyn_c {
    dyn.size() inside {[2 : 4]};
    foreach (dyn[i]) dyn[i].size() inside {[1 : 5]};
    foreach (dyn[i, j]) dyn[i][j] < dyn[i].size();
  }
  constraint q_c {
    q.size() == 3;
    foreach (q[i]) q[i].size() == i + 1;
    foreach (q[i, j]) q[i][j] == 8'(i * 10 + j);
  }
endclass

class Derived extends Cls;
  constraint derived_c {foreach (dyn[i]) dyn[i].size() == 2;}
endclass

// An element whose size no enabled constraint names keeps its size (IEEE 1800-2023 18.4)
class Named;
  rand bit [7:0] aq[][$];
  rand bit [7:0] cm[][];
  constraint aq_c {
    aq.size() == 3;
    aq[0].size() == 2;
  }
  constraint cm_size_c {cm.size() == 2;}
  constraint cm_elem_c {foreach (cm[i]) cm[i].size() inside {[1 : 3]};}
endclass

// An element of a bounded queue type holds at most its bound + 1 elements (IEEE 1800-2023 7.10.5)
class Bounded;
  rand bit [7:0] bq[][$:2];
  constraint bq_c {
    bq.size() == 3;
    foreach (bq[i]) bq[i].size() >= 2;
  }
endclass

class BoundedOver;
  rand bit [7:0] bq[][$:2];
  constraint bq_c {
    bq.size() == 1;
    bq[0].size() == 4;
  }
endclass

module t;
  initial begin
    Cls c;
    Derived d;
    Named n;
    Bounded b;
    BoundedOver bo;
    int ok;
    c = new;
    d = new;
    n = new;
    b = new;
    bo = new;
    repeat (10) begin
      ok = c.randomize();
      `checkd(ok, 1);
      `checkd(c.dyn.size() inside {[2 : 4]}, 1);
      foreach (c.dyn[i]) `checkd(c.dyn[i].size() inside {[1 : 5]}, 1);
      foreach (c.dyn[i, j]) `checkd(c.dyn[i][j] < c.dyn[i].size(), 1);
      `checkd(c.q.size(), 3);
      foreach (c.q[i]) `checkd(c.q[i].size(), i + 1);
      foreach (c.q[i, j]) `checkd(c.q[i][j], 8'(i * 10 + j));
      ok = d.randomize();
      `checkd(ok, 1);
      foreach (d.dyn[i]) `checkd(d.dyn[i].size(), 2);
      foreach (d.dyn[i, j]) `checkd(d.dyn[i][j] < 2, 1);
    end

    // Test: elements whose sizes no constraint names
    ok = n.randomize();
    `checkd(ok, 1);
    `checkd(n.aq.size(), 3);
    `checkd(n.aq[0].size(), 2);
    `checkd(n.aq[1].size(), 0);
    `checkd(n.aq[2].size(), 0);
    n.aq[1] = '{1, 2, 3, 4};
    ok = n.randomize();
    `checkd(ok, 1);
    `checkd(n.aq[0].size(), 2);
    `checkd(n.aq[1].size(), 4);
    `checkd(n.aq[2].size(), 0);
    `checkd(n.cm.size(), 2);
    foreach (n.cm[i]) `checkd(n.cm[i].size() inside {[1 : 3]}, 1);

    // Test: the constraint naming the elements' sizes is off
    n.cm[0] = new[5];
    n.cm[1] = new[6];
    n.cm_elem_c.constraint_mode(0);
    repeat (10) begin
      ok = n.randomize();
      `checkd(ok, 1);
      `checkd(n.cm[0].size(), 5);
      `checkd(n.cm[1].size(), 6);
    end

    // Test: elements of a bounded queue type
    repeat (10) begin
      ok = b.randomize();
      `checkd(ok, 1);
      `checkd(b.bq.size(), 3);
      foreach (b.bq[i]) `checkd(b.bq[i].size() inside {[2 : 3]}, 1);
    end
    ok = bo.randomize();
    `checkd(ok, 0);
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
