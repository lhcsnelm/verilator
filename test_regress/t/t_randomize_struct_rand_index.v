// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// A random index selects an element of an array of structs in a constraint, so the constraint
// holds for the selected element's member, and an out of bounds read gives 0.

typedef struct {bit [3:0] tag;} TagStruct;

typedef struct {
  TagStruct inner;
  bit [6:0] sub[2];
} Outer;

class NestedStructMember;
  rand int idx;
  rand TagStruct arr[4];
  constraint c_idx {idx inside {[0:3]};}
  constraint c {arr[idx].tag == 4'h5;}
endclass

class NestedMember;
  rand int idx;
  rand bit j;
  rand Outer arr[3:1];
  constraint c_idx {idx inside {[1:3]};}
  constraint c {
    arr[idx].inner.tag == 4'h9;
    arr[idx].sub[j] == 7'h45;
  }
endclass

class StateArray;
  rand int idx;
  TagStruct arr[5];
  constraint c {
    idx inside {[0:4]};
    arr[idx].tag == 4'h0;
  }
  function new;
    foreach (arr[i]) arr[i].tag = 4'(i + 1);
    arr[3].tag = 0;
  endfunction
endclass

class DynamicArrays;
  rand int idx;
  rand TagStruct darr[];
  rand TagStruct q[$];
  rand TagStruct aa[int];
  constraint c_size {
    darr.size() == 5;
    q.size() == 3;
  }
  constraint c_idx {idx inside {[0:2]};}
  constraint c {
    darr[idx].tag == 4'h1;
    q[idx].tag == 4'h2;
    aa[idx].tag == 4'h3;
  }
  function new;
    for (int i = 0; i < 3; ++i) aa[i] = '{tag: 0};
  endfunction
endclass

class Holder;
  rand TagStruct arr[4];
endclass

class ThroughHandle;
  rand int idx;
  rand Holder h;
  constraint c {
    idx inside {[0:3]};
    h.arr[idx].tag == 4'hb;
  }
  function new;
    h = new;
  endfunction
endclass

class Plain;
  rand int idx;
  rand TagStruct arr[4];
  constraint c_idx {idx inside {[0:3]};}
endclass

module t;
  // Test: a random array of structs, whose selected element is constrained
  task automatic test_fixed;
    NestedStructMember obj = new;
    int seen = 0;
    int ok;
    repeat (20) begin
      ok = obj.randomize();
      `checkd(ok, 1);
      `checkd(obj.arr[obj.idx].tag, 4'h5);
      seen |= 1 << obj.idx;
    end
    // The index is random too
    `checkd(seen != 1 && seen != 2 && seen != 4 && seen != 8, 1);
  endtask

  // Test: members of structs nested in the elements, of an array declared [3:1]
  task automatic test_nested;
    NestedMember obj = new;
    int ok;
    repeat (20) begin
      ok = obj.randomize();
      `checkd(ok, 1);
      `checkd(obj.arr[obj.idx].inner.tag, 4'h9);
      `checkd(obj.arr[obj.idx].sub[obj.j], 7'h45);
    end
  endtask

  // Test: an array of structs that is not random, so the index selects the matching element
  task automatic test_state;
    StateArray obj = new;
    int ok;
    repeat (10) begin
      ok = obj.randomize();
      `checkd(ok, 1);
      `checkd(obj.idx, 3);
    end
  endtask

  // Test: dynamic arrays and a queue sized in the same randomize(), and an associative array
  task automatic test_dynamic;
    DynamicArrays obj = new;
    int ok;
    repeat (10) begin
      ok = obj.randomize();
      `checkd(ok, 1);
      `checkd(obj.darr.size(), 5);
      `checkd(obj.q.size(), 3);
      `checkd(obj.darr[obj.idx].tag, 4'h1);
      `checkd(obj.q[obj.idx].tag, 4'h2);
      `checkd(obj.aa[obj.idx].tag, 4'h3);
    end
  endtask

  // Test: an array of structs reached through a handle
  task automatic test_handle;
    ThroughHandle obj = new;
    int ok;
    repeat (10) begin
      ok = obj.randomize();
      `checkd(ok, 1);
      `checkd(obj.h.arr[obj.idx].tag, 4'hb);
    end
  endtask

  // Test: an inline constraint
  task automatic test_inline;
    Plain obj = new;
    int ok;
    repeat (10) begin
      ok = obj.randomize() with {arr[idx].tag == 4'hc;};
      `checkd(ok, 1);
      `checkd(obj.arr[obj.idx].tag, 4'hc);
    end
  endtask

  // Test: std::randomize() of the index into arrays that are not random
  task automatic test_std;
    TagStruct arr[5];
    TagStruct darr[];
    int idx;
    int ok;
    foreach (arr[i]) arr[i].tag = 4'(i + 1);
    repeat (10) begin
      ok = std::randomize(idx) with {
        idx inside {[0:4]};
        arr[idx].tag == 4'h4;
      };
      `checkd(ok, 1);
      `checkd(idx, 3);
    end
    // Out of bounds reads give 0
    darr = new[2];
    darr[0].tag = 1;
    darr[1].tag = 2;
    repeat (10) begin
      ok = std::randomize(idx) with {
        idx inside {[0:5]};
        darr[idx].tag == 4'h0;
      };
      `checkd(ok, 1);
      `checkd(idx >= 2, 1);
    end
  endtask

  initial begin
    test_fixed();
    test_nested();
    test_state();
    test_dynamic();
    test_handle();
    test_inline();
    test_std();
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
