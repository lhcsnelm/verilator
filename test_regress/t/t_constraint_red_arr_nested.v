// DESCRIPTION: Verilator: Verilog Test module
//
// Reductions of dynamic arrays inside an array or a struct, also indexed by a foreach
// variable or reached through an object handle, with and without 'with'.
//
// This file ONLY is placed under the Creative Commons Public Domain
// SPDX-FileCopyrightText: 2026 Antmicro
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d (%s !== %s)\n", `__FILE__,`__LINE__, (gotv), (expv), `"gotv`", `"expv`"); `stop; end while(0);
// verilog_format: on

class ReductionDynSubArr;
  rand int arr[5][];
  rand int a;

  typedef struct {rand int arr[];} Subcls;

  rand Subcls sc;

  function new();
    sc.arr = new[5];
    foreach (arr[i]) begin
      arr[i] = new[5];
    end
  endfunction

  constraint elems {
    a inside {[0 : 3]};
    foreach (arr[i, j]) arr[i][j] inside {[1 : 4]};
    foreach (sc.arr[j]) sc.arr[j] inside {[1 : 4]};
  }

  constraint red_a {
    a + arr[0].sum() == 15;
    arr[1].product() == 32;
    arr[2].xor() == 7;
    arr[3].or() == 7;
    arr[4].and() == 4;
  }

  constraint red_b {
    a + sc.arr.sum() == 12;
    sc.arr.sum() with (item * 2) == 24 - 2 * a;
  }
endclass : ReductionDynSubArr

class Loop;
  rand int arr[3][];
  function new();
    foreach (arr[i]) arr[i] = new[2];
  endfunction
  constraint c {
    foreach (arr[i, j]) arr[i][j] inside {[0 : 9]};
    foreach (arr[i]) arr[i].sum() == i + 5;
  }
endclass

class Queues;
  rand bit [7:0] qq[$][$];
  rand bit [7:0] dq[][$];
  function new();
    qq = '{'{0, 0}, '{0, 0, 0}};
    dq = new[2];
    dq[0] = '{0, 0};
    dq[1] = '{0};
  endfunction
  constraint c {
    foreach (qq[i, j]) qq[i][j] < 10;
    foreach (dq[i, j]) dq[i][j] < 10;
    qq[1].sum() == 12;
    dq[0].sum() with (int'(item)) == 11;
  }
endclass

class Nested;
  typedef struct {rand bit [7:0] arr[];} in_t;
  typedef struct {
    rand in_t in;
    rand bit [7:0] fix[3];
  } out_t;
  rand out_t s;
  function new();
    s.in.arr = new[3];
  endfunction
  constraint c {
    foreach (s.in.arr[j]) s.in.arr[j] < 10;
    foreach (s.fix[j]) s.fix[j] < 10;
    s.in.arr.sum() == 13;
    s.fix.sum() == 14;
  }
endclass

class Sub;
  typedef struct {rand bit [7:0] arr[];} st_t;
  rand st_t st;
  function new();
    st.arr = new[2];
  endfunction
endclass

class Handle;
  rand Sub s;
  function new();
    s = new;
  endfunction
  constraint c {
    foreach (s.st.arr[j]) s.st.arr[j] < 10;
    s.st.arr.sum() == 11;
  }
endclass

class Elem;
  rand bit [7:0] arr[];
  function new();
    arr = new[3];
  endfunction
endclass

class Objs;
  rand Elem objs[2];
  function new();
    foreach (objs[i]) objs[i] = new;
  endfunction
  constraint c {foreach (objs[i]) objs[i].arr.sum() == 8'(20 + i);}
endclass

module t;
  initial begin
    automatic ReductionDynSubArr sub = new();
    automatic Loop l = new;
    automatic Queues q = new;
    automatic Nested n = new;
    automatic Handle h = new;
    automatic Objs o = new;
    int randomize_result;
    repeat (5) begin
      randomize_result = sub.randomize();
      `checkd(randomize_result, 1);
      `checkd(sub.a + sub.arr[0].sum(), 15);
      `checkd(sub.arr[1].product(), 32);
      `checkd(sub.arr[2].xor(), 7);
      `checkd(sub.arr[3].or(), 7);
      `checkd(sub.arr[4].and(), 4);
      `checkd(sub.a + sub.sc.arr.sum(), 12);
      randomize_result = l.randomize();
      `checkd(randomize_result, 1);
      foreach (l.arr[i]) `checkd(l.arr[i].sum(), i + 5);
      randomize_result = q.randomize();
      `checkd(randomize_result, 1);
      `checkd(q.qq[1].sum(), 12);
      `checkd(q.dq[0].sum() with (int'(item)), 11);
      randomize_result = n.randomize();
      `checkd(randomize_result, 1);
      `checkd(n.s.in.arr.sum(), 13);
      `checkd(n.s.fix.sum(), 14);
      randomize_result = h.randomize();
      `checkd(randomize_result, 1);
      `checkd(h.s.st.arr.sum(), 11);
      randomize_result = o.randomize();
      `checkd(randomize_result, 1);
      foreach (o.objs[i]) `checkd(o.objs[i].arr.sum(), 8'(20 + i));
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule : t
