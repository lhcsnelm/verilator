// DESCRIPTION: Verilator: Verilog Test module
//
// A class constraining a member of a rand sub-object and the size and elements of its own
// array keeps both: the sub-object's member is not basic-randomized after the solves. An array
// sized from another object's member gets random elements (#9315).
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

class Sub;
  rand int x;
endclass

class Owner;
  rand Sub s;
  rand int arr[];
  constraint c_sub {s.x == 5;}
  constraint c_arr {
    arr.size() == 3;
    foreach (arr[i]) arr[i] == i;
  }
  function new();
    s = new;
  endfunction
endclass

typedef enum bit [1:0] {
  A = 1,
  B = 2
} value_t;

class Config;
  int count = 4;
endclass

class Item;
  Config cfg = new;
  rand value_t values[];
  constraint size_c {values.size() == cfg.count;}
endclass

module t;
  initial begin
    automatic Owner o = new;
    automatic Item item = new;
    int randomize_result;
    repeat (5) begin
      randomize_result = o.randomize();
      `checkd(randomize_result, 1);
      `checkd(o.s.x, 5);
      `checkd(o.arr.size(), 3);
      foreach (o.arr[i]) `checkd(o.arr[i], i);
    end
    repeat (5) begin
      randomize_result = item.randomize();
      `checkd(randomize_result, 1);
      `checkd(item.values.size(), 4);
      foreach (item.values[i]) `checkd(item.values[i] inside {A, B}, 1);
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
