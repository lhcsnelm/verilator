// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

typedef struct {
  rand bit [7:0] f;
  rand bit [3:0] g;
} pair_t;

// Arrays with rand_mode off keep their values, and constraints on them still hold
class Item;
  rand bit [7:0] a[4];
  rand bit [5:0] m[2][3];
  rand pair_t s[2];
  static rand bit [7:0] st[2];
  static rand bit [5:0] sm[2][3];
  static rand pair_t ss[2];
  rand bit [7:0] x;
  bit [1:0] idx;
  constraint c_a {
    foreach (a[i]) if (i > 0) a[i] > a[i-1];
    a[3] < 100;
    x > a[idx];
  }
  constraint c_m {foreach (m[i, j]) m[i][j] != x[5:0];}
  constraint c_s {s[0].f < s[1].f;}
  constraint c_st {
    st[0] != x;
    st[idx[0]] != x;
  }
  constraint c_sm {foreach (sm[i, j]) sm[i][j] != x[5:0];}
  constraint c_ss {ss[0].f < ss[1].f;}
endclass

module t;
  initial begin
    automatic Item it = new;
    automatic bit [7:0] a[4];
    automatic bit [5:0] m[2][3];
    automatic bit [5:0] sm[2][3];
    automatic bit [7:0] s0f, s1f, st0, st1, ss0f, ss1f;
    automatic int ok;
    for (int i = 0; i < 20; ++i) begin
      it.rand_mode(1);
      it.idx = 0;
      ok = it.randomize();
      `checkd(ok, 1);
      a = it.a;
      m = it.m;
      s0f = it.s[0].f;
      s1f = it.s[1].f;
      st0 = Item::st[0];
      st1 = Item::st[1];
      sm = Item::sm;
      ss0f = Item::ss[0].f;
      ss1f = Item::ss[1].f;
      it.a.rand_mode(0);
      it.m.rand_mode(0);
      it.s.rand_mode(0);
      it.st.rand_mode(0);
      it.sm.rand_mode(0);
      it.ss.rand_mode(0);
      it.idx = 2'(i % 3);
      ok = it.randomize();
      `checkd(ok, 1);
      foreach (a[j]) `checkd(it.a[j], a[j]);
      foreach (m[j, k]) begin
        `checkd(it.m[j][k], m[j][k]);
        `checkd(it.m[j][k] != it.x[5:0], 1'b1);
      end
      `checkd(it.s[0].f, s0f);
      `checkd(it.s[1].f, s1f);
      `checkd(Item::st[0], st0);
      `checkd(Item::st[1], st1);
      foreach (sm[j, k]) begin
        `checkd(Item::sm[j][k], sm[j][k]);
        `checkd(Item::sm[j][k] != it.x[5:0], 1'b1);
      end
      `checkd(Item::ss[0].f, ss0f);
      `checkd(Item::ss[1].f, ss1f);
      `checkd(it.x > it.a[it.idx], 1'b1);
      `checkd(it.x != Item::st[0], 1'b1);
      `checkd(it.x != Item::st[it.idx[0]], 1'b1);
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
