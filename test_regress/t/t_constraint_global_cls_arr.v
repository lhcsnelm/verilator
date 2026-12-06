// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Antmicro
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

class Foo;
  rand int abcd;
endclass

class Bar;
  rand Foo foo_arr[];

  function new();
    foo_arr = new[12];
    foreach (foo_arr[i]) foo_arr[i] = new;
  endfunction

  constraint c {
    foo_arr.size() == 10;
    foreach (foo_arr[i]) foo_arr[i].abcd < 8;
  }
endclass

class Elem;
  rand bit [6:0] e;
endclass

class Arrays;
  rand Elem fixed[2];
  rand Elem dyn[];
  rand Elem queue[$];
  rand Elem assoc[int];

  function new();
    foreach (fixed[i]) fixed[i] = new;
  endfunction

  constraint c {
    foreach (fixed[i]) fixed[i].e inside {[100 : 119]};
    foreach (dyn[i]) dyn[i].e inside {[100 : 119]};
    foreach (queue[i]) queue[i].e inside {[100 : 119]};
    foreach (assoc[i]) assoc[i].e inside {[100 : 119]};
  }

  function void check();
    foreach (fixed[i]) `checkd(fixed[i].e inside {[100 : 119]}, 1);
    foreach (dyn[i]) `checkd(dyn[i].e inside {[100 : 119]}, 1);
    foreach (queue[i]) `checkd(queue[i].e inside {[100 : 119]}, 1);
    foreach (assoc[i]) `checkd(assoc[i].e inside {[100 : 119]}, 1);
  endfunction
endclass

class ArraysMid extends Arrays;
  rand bit [2:0] mid;
endclass

class ArraysLeaf extends ArraysMid;
  rand bit [4:0] leaf;
endclass

class Held;
  rand Elem held[3];

  function new();
    foreach (held[i]) held[i] = new;
  endfunction
endclass

class HeldLow extends Held;
  constraint c_low {foreach (held[i]) held[i].e < 20;}
endclass

class HeldHigh extends Held;
  constraint c_high {foreach (held[i]) held[i].e > 100;}
endclass

module t;
  Bar bar;
  initial begin
    bar = new();
    bar.randomize();
    if (bar.foo_arr.size() != 10) $stop;
    foreach (bar.foo_arr[i]) begin
      if (bar.foo_arr[i].abcd >= 8) $stop;
    end
  end

  // Test: elements replaced, added or dropped since the previous randomize() are constrained,
  // in each class inheriting the constraint, and the elements dropped are left alone
  initial begin
    automatic ArraysLeaf arrs = new;
    automatic ArraysMid mids = new;
    automatic int randomize_result;
    for (int i = 0; i < 12; ++i) begin
      // Sizes 2, 3, 1, 2, ...: the arrays grow and shrink
      automatic int size = 1 + (i + 1) % 3;
      automatic Elem dropped[$] = arrs.queue;
      arrs.fixed[i % 2] = new;
      arrs.dyn = new[size];
      foreach (arrs.dyn[j]) arrs.dyn[j] = new;
      arrs.queue.delete();
      arrs.assoc.delete();
      for (int j = 0; j < size; ++j) begin
        automatic Elem qe = new;
        automatic Elem ae = new;
        arrs.queue.push_back(qe);
        arrs.assoc[j * 7 - 3] = ae;
      end
      foreach (dropped[j]) dropped[j].e = 0;
      randomize_result = arrs.randomize();
      `checkd(randomize_result, 1);
      arrs.check();
      foreach (dropped[j]) `checkd(dropped[j].e, 0);
      randomize_result = arrs.randomize() with {foreach (dyn[j]) dyn[j].e < 105;};
      `checkd(randomize_result, 1);
      arrs.check();
      foreach (arrs.dyn[j]) `checkd(arrs.dyn[j].e < 105, 1);
      mids.fixed[i % 2] = new;
      randomize_result = mids.randomize();
      `checkd(randomize_result, 1);
      mids.check();
    end
  end

  // Test: sibling classes constraining an inherited array
  initial begin
    automatic HeldLow low = new;
    automatic HeldHigh high = new;
    automatic int randomize_result;
    repeat (4) begin
      randomize_result = low.randomize();
      `checkd(randomize_result, 1);
      foreach (low.held[i]) `checkd(low.held[i].e < 20, 1);
      randomize_result = high.randomize();
      `checkd(randomize_result, 1);
      foreach (high.held[i]) `checkd(high.held[i].e > 100, 1);
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
