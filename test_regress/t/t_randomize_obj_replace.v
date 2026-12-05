// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// Constraints hold for the objects a rand handle, or an element of a rand array of objects,
// refers to at the time of the randomize() call, also when replaced since the previous call

class Leaf;
  rand bit [6:0] z;
  constraint c_leaf {z inside {[90 : 99]};}
endclass

class Sub;
  rand bit [6:0] x;
  rand Leaf l;
  constraint c_sub {x > 100;}
  function new;
    l = new;
  endfunction
endclass

class Top;
  rand Sub s;
  constraint c_top {s.x < 110;}
  function new;
    s = new;
  endfunction
endclass

class Elem;
  rand bit [6:0] e;
endclass

class Arrays;
  rand Elem fixed[3];
  rand Elem dyn[];
  rand Elem queue[$];
  rand Elem assoc[int];
  constraint c_arrays {
    foreach (fixed[i]) fixed[i].e inside {[51 : 54]};
    foreach (dyn[i]) dyn[i].e inside {[51 : 54]};
    foreach (queue[i]) queue[i].e inside {[51 : 54]};
    foreach (assoc[i]) assoc[i].e inside {[51 : 54]};
  }
  function new;
    foreach (fixed[i]) fixed[i] = new;
  endfunction
endclass

class ArraysMid extends Arrays;
  rand bit [2:0] mid;
endclass

class ArraysLeaf extends ArraysMid;
  rand bit [4:0] leaf;
endclass

module t;
  initial begin
    automatic Top top = new;
    automatic int randomize_result;
    for (int i = 0; i < 20; ++i) begin
      if (i % 2 == 0) top.s = new;
      else top.s.l = new;
      randomize_result = top.randomize();
      `checkd(randomize_result, 1);
      `checkd(top.s.x inside {[101 : 109]}, 1);
      `checkd(top.s.l.z inside {[90 : 99]}, 1);
    end
  end

  initial begin
    automatic ArraysLeaf a = new;
    automatic int randomize_result;
    for (int i = 0; i < 20; ++i) begin
      // Sizes 2, 3, 1, 2, ...: the arrays grow and shrink
      automatic int size = 1 + (i + 1) % 3;
      foreach (a.fixed[j]) a.fixed[j] = new;
      a.dyn = new[size];
      foreach (a.dyn[j]) a.dyn[j] = new;
      a.queue.delete();
      a.assoc.delete();
      for (int j = 0; j < size; ++j) begin
        automatic Elem qe = new;
        automatic Elem ae = new;
        a.queue.push_back(qe);
        a.assoc[j * 7 - 3] = ae;
      end
      randomize_result = a.randomize();
      `checkd(randomize_result, 1);
      foreach (a.fixed[j]) `checkd(a.fixed[j].e inside {[51 : 54]}, 1);
      foreach (a.dyn[j]) `checkd(a.dyn[j].e inside {[51 : 54]}, 1);
      foreach (a.queue[j]) `checkd(a.queue[j].e inside {[51 : 54]}, 1);
      foreach (a.assoc[j]) `checkd(a.assoc[j].e inside {[51 : 54]}, 1);
    end
  end

  initial begin
    automatic Arrays a = new;
    automatic int randomize_result;
    for (int i = 0; i < 20; ++i) begin
      a.dyn = new[1 + i % 3];
      foreach (a.dyn[j]) a.dyn[j] = new;
      randomize_result = a.randomize() with {foreach (dyn[j]) dyn[j].e != 52;};
      `checkd(randomize_result, 1);
      foreach (a.dyn[j]) `checkd(a.dyn[j].e inside {51, 53, 54}, 1);
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
