// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// The objects in an array keep their own constraints when the class holding the array, or the
// with clause of its randomize(), constrains them

class Base;
  rand int v;
  int max_v = 6;
  constraint c_pos {v > 0;}
endclass

class Item extends Base;
  rand bit k;
  function int lim();
    return max_v;
  endfunction
  constraint c_range {v <= lim();}
  constraint c_order {solve k before v;}
  constraint c_soft {soft v == 1;}
  constraint c_k {if (k) v != 1;}
endclass

class Holder;
  rand Item a[3];
  rand Item d[];
  rand Item q[$];
  rand Item r[1:2];
  rand Item n[];
  rand Item f[2];  // Not constrained here, so each object is randomized on its own
  constraint c {
    a[1].v >= a[0].v;
    a[2].v >= a[1].v;
    soft a[2].v == 6;  // Over the object's own soft constraint
    foreach (d[i]) d[i].v > 2;
    foreach (q[i]) q[i].v < 3;
    r[2].v > r[1].v;
    n[0].v != 2;
  }
  function new();
    Item it;
    foreach (a[i]) a[i] = new;
    d = new[2];
    foreach (d[i]) d[i] = new;
    repeat (2) begin
      it = new;
      q.push_back(it);
    end
    foreach (r[i]) r[i] = new;
    r[2].max_v = 3;
    n = new[2];
    n[0] = new;
    foreach (f[i]) f[i] = new;
  endfunction
endclass

class Plain;
  rand Item p[2];
  function new();
    foreach (p[i]) p[i] = new;
  endfunction
endclass

module t;
  Holder h;
  Plain pl;
  task automatic check(Item it);
    if (it != null) begin
      `checkd(it.v inside {[1 : it.max_v]}, 1'b1);
      `checkd(it.k && it.v == 1, 1'b0);
    end
  endtask
  int randomize_result;
  initial begin
    h = new;
    pl = new;
    repeat (4) begin
      randomize_result = h.randomize();
      `checkd(randomize_result, 1);
      foreach (h.a[i]) check(h.a[i]);
      foreach (h.d[i]) check(h.d[i]);
      foreach (h.q[i]) check(h.q[i]);
      foreach (h.r[i]) check(h.r[i]);
      foreach (h.n[i]) check(h.n[i]);
      foreach (h.f[i]) check(h.f[i]);
      `checkd(h.a[0].v, 1);
      `checkd(h.a[2].v, 6);
      `checkd(h.d[0].v > 2 && h.d[1].v > 2, 1'b1);
      `checkd(h.q[0].v, 1);
      `checkd(h.r[2].v > h.r[1].v, 1'b1);
      `checkd(h.n[0].v, 1);
      randomize_result = pl.randomize() with {p[0].v == p[1].v + 3;};
      `checkd(randomize_result, 1);
      check(pl.p[0]);
      check(pl.p[1]);
      `checkd(pl.p[0].v, pl.p[1].v + 3);
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
