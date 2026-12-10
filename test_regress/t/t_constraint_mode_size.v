// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d (%s !== %s)\n", `__FILE__,`__LINE__, (gotv), (expv), `"gotv`", `"expv`"); `stop; end while(0);
// verilog_format: on

// A dynamic array or queue whose size no enabled constraint names keeps its size
// (IEEE 1800-2023 18.4), also where a constraint turned off by constraint_mode() names it.

class Item;
  rand bit [7:0] q[$];
  rand bit [7:0] d[];
  constraint q_c {q.size() inside {[2 : 10]};}
  constraint d_lo_c {d.size() > 1;}
  constraint d_hi_c {d.size() < 6;}
  constraint d_elem_c {
    foreach (d[i]) d[i] < 10;
    d.sum() with (int'(item)) < 20;
  }
endclass

class Derived extends Item;
  constraint derived_c {q.size() == 7;}
endclass

class Inner;
  rand bit [7:0] q[$];
endclass

class Outer;
  rand Inner h;
  constraint h_lo_c {h.q.size() > 1;}
  constraint h_hi_c {h.q.size() < 6;}
  function new;
    h = new;
  endfunction
endclass

class SizedInner;
  rand bit [7:0] q[$];
  constraint q_c {q.size() inside {[2 : 10]};}
endclass

class SizedOuter;
  rand SizedInner h;
  function new;
    h = new;
  endfunction
endclass

module t;
  initial begin
    Item it;
    Derived dr;
    Outer ou;
    SizedOuter so;
    int ok;
    it = new;
    dr = new;
    ou = new;
    so = new;

    // Test: the only constraint naming the size is off
    it.q = '{1, 2, 3};
    it.q_c.constraint_mode(0);
    repeat (20) begin
      ok = it.randomize();
      `checkd(ok, 1);
      `checkd(it.q.size(), 3);
    end
    it.q_c.constraint_mode(1);
    repeat (20) begin
      ok = it.randomize();
      `checkd(ok, 1);
      `checkd(it.q.size() inside {[2 : 10]}, 1);
    end

    // Test: a constraint naming the size is off, another is on
    it.d_lo_c.constraint_mode(0);
    repeat (20) begin
      ok = it.randomize();
      `checkd(ok, 1);
      `checkd(it.d.size() inside {[0 : 5]}, 1);
    end

    // Test: all constraints naming the size are off, others name the elements
    it.d = '{1, 2, 3, 4};
    it.d_hi_c.constraint_mode(0);
    repeat (20) begin
      ok = it.randomize();
      `checkd(ok, 1);
      `checkd(it.d.size(), 4);
      foreach (it.d[i]) `checkd(it.d[i] < 10, 1);
      `checkd(it.d.sum() with (int'(item)) < 20, 1);
    end

    // Test: an inline constraint names the size
    ok = it.randomize() with {d.size() == 2;};
    `checkd(ok, 1);
    `checkd(it.d.size(), 2);
    ok = it.randomize() with {d[0] == 5;};
    `checkd(ok, 1);
    `checkd(it.d.size(), 2);
    `checkd(it.d[0], 5);

    // Test: a derived class's constraint names the size
    dr.q_c.constraint_mode(0);
    ok = dr.randomize();
    `checkd(ok, 1);
    `checkd(dr.q.size(), 7);
    dr.derived_c.constraint_mode(0);
    repeat (20) begin
      ok = dr.randomize();
      `checkd(ok, 1);
      `checkd(dr.q.size(), 7);
    end

    // Test: constraints naming the size through a handle are off
    ou.h_lo_c.constraint_mode(0);
    repeat (20) begin
      ok = ou.randomize();
      `checkd(ok, 1);
      `checkd(ou.h.q.size() inside {[0 : 5]}, 1);
    end
    ou.h.q = '{1, 2, 3};
    ou.h_hi_c.constraint_mode(0);
    repeat (20) begin
      ok = ou.randomize();
      `checkd(ok, 1);
      `checkd(ou.h.q.size(), 3);
    end
    ok = ou.randomize() with {h.q.size() == 4;};
    `checkd(ok, 1);
    `checkd(ou.h.q.size(), 4);
    ok = ou.randomize();
    `checkd(ok, 1);
    `checkd(ou.h.q.size(), 4);
    ou.h_lo_c.constraint_mode(1);
    ou.h_hi_c.constraint_mode(1);
    ou.h.q = '{1};
    repeat (20) begin
      ok = ou.randomize();
      `checkd(ok, 1);
      `checkd(ou.h.q.size() inside {[2 : 5]}, 1);
    end

    // Test: a rand object's constraint names the size
    so.h.q = '{1};
    ok = so.randomize();
    `checkd(ok, 1);
    `checkd(so.h.q.size() inside {[2 : 10]}, 1);
    so.h = null;
    ok = so.randomize();
    `checkd(ok, 1);

    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
