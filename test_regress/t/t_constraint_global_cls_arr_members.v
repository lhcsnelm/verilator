// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// Constraints on array and struct members of the objects in an array

class Sub;
  typedef struct {rand bit [7:0] h;} inner_t;
  typedef struct {
    rand bit [7:0] f;
    rand bit [7:0] g;
    rand inner_t in;
  } st_t;
  rand bit [7:0] x;
  rand bit [7:0] arr[];
  rand bit [7:0] fix[3];
  rand bit [7:0] q[$];
  rand bit [7:0] aa[int];
  rand st_t st;
  rand st_t sts[2];
  rand st_t stq[$];
  rand st_t sta[int];
  function new();
    arr = new[2];
    q = '{0, 0, 0, 0};
    aa[3] = 0;
    aa[7] = 0;
    stq = '{st, st};
    sta[5] = st;
  endfunction
endclass

class Top;
  rand Sub objs[2];
  rand Sub items[];
  function new();
    foreach (objs[i]) objs[i] = new;
    items = new[3];
    foreach (items[i]) items[i] = new;
  endfunction
  constraint c_objs {
    foreach (objs[i]) {
      objs[i].x < 10;
      foreach (objs[i].arr[j]) objs[i].arr[j] == 8'(i * 16 + j);
      foreach (objs[i].fix[j]) objs[i].fix[j] == 8'(i * 16 + j + 4);
      foreach (objs[i].q[j]) objs[i].q[j] == 8'(i * 16 + j + 8);
      objs[i].st.f == 8'(i + 100);
      objs[i].st.g < 3;
      objs[i].st.in.h == 8'(i + 110);
      foreach (objs[i].aa[k]) objs[i].aa[k] == 8'(i * 16 + k);
      objs[i].sts[1].f == 8'(i + 20);
      objs[i].stq[1].g == 8'(i + 30);
      objs[i].sta[5].f == 8'(i + 40);
    }
  }
  constraint c_items {
    foreach (items[i]) {
      items[i].x == 8'(i + 50);
      foreach (items[i].arr[j]) items[i].arr[j] == 8'(i * 16 + j + 128);
      items[i].st.f == 8'(i + 200);
    }
  }
endclass

module t;
  initial begin
    Top o;
    int ok;
    o = new;
    o.objs[1].arr = new[3];
    repeat (3) begin
      ok = o.randomize();
      `checkd(ok, 1);
      foreach (o.objs[i]) begin
        `checkd(o.objs[i].x < 10, 1);
        foreach (o.objs[i].arr[j]) `checkd(o.objs[i].arr[j], 8'(i * 16 + j));
        foreach (o.objs[i].fix[j]) `checkd(o.objs[i].fix[j], 8'(i * 16 + j + 4));
        foreach (o.objs[i].q[j]) `checkd(o.objs[i].q[j], 8'(i * 16 + j + 8));
        `checkd(o.objs[i].st.f, 8'(i + 100));
        `checkd(o.objs[i].st.g < 3, 1);
        `checkd(o.objs[i].st.in.h, 8'(i + 110));
        foreach (o.objs[i].aa[k]) `checkd(o.objs[i].aa[k], 8'(i * 16 + k));
        `checkd(o.objs[i].sts[1].f, 8'(i + 20));
        `checkd(o.objs[i].stq[1].g, 8'(i + 30));
        `checkd(o.objs[i].sta[5].f, 8'(i + 40));
      end
      `checkd(o.objs[1].arr.size(), 3);
      foreach (o.items[i]) begin
        `checkd(o.items[i].x, 8'(i + 50));
        foreach (o.items[i].arr[j]) `checkd(o.items[i].arr[j], 8'(i * 16 + j + 128));
        `checkd(o.items[i].st.f, 8'(i + 200));
      end
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
