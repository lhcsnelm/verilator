// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// Constraints on members of the objects in an array of more than 16, and of objects in them,
// whose element names have a two-digit hex index

class Item;
  rand bit [7:0] v;
endclass

class Outer;
  rand Item o;
  function new();
    o = new;
  endfunction
endclass

class Holder;
  rand Item a[20];
  rand Outer n[20];
  constraint c {
    a[5].v == 3;
    a[17].v == 4;
    foreach (a[i]) a[i].v >= 3;
    n[5].o.v == 5;
    n[17].o.v == 6;
  }
  function new();
    foreach (a[i]) a[i] = new;
    foreach (n[i]) n[i] = new;
  endfunction
endclass

module t;
  Holder h;
  int randomize_result;
  initial begin
    h = new;
    repeat (4) begin
      randomize_result = h.randomize();
      `checkd(randomize_result, 1);
      `checkd(h.a[5].v, 3);
      `checkd(h.a[17].v, 4);
      `checkd(h.n[5].o.v, 5);
      `checkd(h.n[17].o.v, 6);
      foreach (h.a[i]) `checkd(h.a[i].v >= 3, 1'b1);
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
