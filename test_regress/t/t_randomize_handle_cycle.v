// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// Objects whose rand class handles lead back to themselves are each randomized once

typedef class CycB;

class CycA;
  rand bit [7:0] x;
  rand CycB b;
  int pre_count;
  int post_count;
  function void pre_randomize;
    pre_count++;
  endfunction
  function void post_randomize;
    post_count++;
  endfunction
endclass

class CycB;
  rand bit [7:0] y;
  rand CycA a;
  int pre_count;
  int post_count;
  function void pre_randomize;
    pre_count++;
  endfunction
  function void post_randomize;
    post_count++;
  endfunction
endclass

typedef class ConB;

class ConA;
  rand bit [7:0] x;
  rand ConB b;
  constraint c {b.y == x + 8'd1;}
endclass

class ConB;
  rand bit [7:0] y;
  rand ConA a;
endclass

typedef class DerivedA;

class Base;
  rand DerivedA a;
endclass

class Derived extends Base;
  rand bit [7:0] z;
endclass

class DerivedA;
  rand Derived d;
endclass

typedef class ArrB;

class ArrA;
  rand bit [6:0] x;
  rand ArrB bs[3:1];
  int pre_count;
  function void pre_randomize;
    pre_count++;
  endfunction
endclass

class ArrB;
  rand bit [6:0] y;
  rand ArrA a;
  int pre_count;
  function void pre_randomize;
    pre_count++;
  endfunction
endclass

typedef class QueB;

class QueA;
  rand QueB bs[$];
  int pre_count;
  function void pre_randomize;
    pre_count++;
  endfunction
endclass

class QueB;
  rand QueA objs[int];
  int pre_count;
  function void pre_randomize;
    pre_count++;
  endfunction
endclass

class Node;
  rand bit [6:0] v;
  rand Node kids[];
endclass

module t;
  // Test: two objects pointing to each other, randomized from either one
  task automatic test_pair;
    CycA a = new;
    int ok;
    int x_changed = 0;
    int y_changed = 0;
    bit [7:0] first_x;
    bit [7:0] first_y;
    a.b = new;
    a.b.a = a;
    first_x = a.x;
    first_y = a.b.y;
    repeat (20) begin
      ok = a.randomize();
      `checkd(ok, 1);
      if (a.x != first_x) x_changed = 1;
      if (a.b.y != first_y) y_changed = 1;
    end
    `checkd(x_changed, 1);
    `checkd(y_changed, 1);
    `checkd(a.pre_count, 20);
    `checkd(a.post_count, 20);
    `checkd(a.b.pre_count, 20);
    `checkd(a.b.post_count, 20);
    ok = a.b.randomize();
    `checkd(ok, 1);
    `checkd(a.pre_count, 21);
    `checkd(a.post_count, 21);
    `checkd(a.b.pre_count, 21);
    `checkd(a.b.post_count, 21);
  endtask

  // Test: an inline constraint
  task automatic test_inline;
    CycA a = new;
    int ok;
    a.b = new;
    a.b.a = a;
    ok = a.randomize() with {x == 8'd5;};
    `checkd(ok, 1);
    `checkd(a.x, 5);
    `checkd(a.pre_count, 1);
    `checkd(a.post_count, 1);
    `checkd(a.b.pre_count, 1);
    `checkd(a.b.post_count, 1);
  endtask

  // Test: a constraint through a handle of the cycle
  task automatic test_constraint;
    ConA a = new;
    int ok;
    a.b = new;
    a.b.a = a;
    repeat (10) begin
      ok = a.randomize();
      `checkd(ok, 1);
      `checkd(a.b.y, a.x + 8'd1);
    end
  endtask

  // Test: a cycle through a handle of a base class
  task automatic test_derived;
    Derived d = new;
    int ok;
    int z_changed = 0;
    bit [7:0] first_z;
    d.a = new;
    d.a.d = d;
    first_z = d.z;
    repeat (20) begin
      ok = d.randomize();
      `checkd(ok, 1);
      if (d.z != first_z) z_changed = 1;
    end
    `checkd(z_changed, 1);
  endtask

  // Test: handles in an array leading back
  task automatic test_array;
    ArrA a = new;
    int ok;
    int x_changed = 0;
    int y_changed = 0;
    bit [6:0] first_x;
    bit [6:0] first_y;
    foreach (a.bs[i]) begin
      a.bs[i] = new;
      a.bs[i].a = a;
    end
    first_x = a.x;
    first_y = a.bs[2].y;
    repeat (20) begin
      ok = a.randomize();
      `checkd(ok, 1);
      if (a.x != first_x) x_changed = 1;
      if (a.bs[2].y != first_y) y_changed = 1;
    end
    `checkd(x_changed, 1);
    `checkd(y_changed, 1);
    `checkd(a.pre_count, 20);
    foreach (a.bs[i]) `checkd(a.bs[i].pre_count, 20);
  endtask

  // Test: a cycle only through arrays
  task automatic test_arrays_only;
    QueA a = new;
    QueB b = new;
    int ok;
    a.bs.push_back(b);
    b.objs[7] = a;
    repeat (5) begin
      ok = a.randomize();
      `checkd(ok, 1);
    end
    `checkd(a.pre_count, 5);
    `checkd(b.pre_count, 5);
    ok = b.randomize();
    `checkd(ok, 1);
    `checkd(a.pre_count, 6);
    `checkd(b.pre_count, 6);
  endtask

  // Test: a tree of objects of one class, with an object among its own children
  task automatic test_tree;
    Node n = new;
    int ok;
    int v_changed = 0;
    int leaf_changed = 0;
    bit [6:0] first_v;
    bit [6:0] first_leaf;
    ok = n.randomize();
    `checkd(ok, 1);
    n.kids = new[3];
    n.kids[0] = n;
    n.kids[1] = new;
    n.kids[1].kids = new[1];
    n.kids[1].kids[0] = new;
    first_v = n.v;
    first_leaf = n.kids[1].kids[0].v;
    repeat (20) begin
      ok = n.randomize();
      `checkd(ok, 1);
      if (n.v != first_v) v_changed = 1;
      if (n.kids[1].kids[0].v != first_leaf) leaf_changed = 1;
    end
    `checkd(v_changed, 1);
    `checkd(leaf_changed, 1);
  endtask

  initial begin
    test_pair();
    test_inline();
    test_constraint();
    test_derived();
    test_array();
    test_arrays_only();
    test_tree();
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
