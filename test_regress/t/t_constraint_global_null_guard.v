// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// Null checks of rand object handles guard the constraints on the objects' members

class Item;
  rand int v;
endclass

class Holder;
  rand Item x;
  rand Item y;
  rand Item n[];
  constraint c_x {if (x != null) x.v == 5;}
  constraint c_y {
    if (null == y) {
    } else {
      y.v == 6;
    }
  }
  constraint c_n {foreach (n[i]) if (n[i] != null) n[i].v inside {[1 : 3]};}
  function new();
    x = new;
    n = new[3];
    n[1] = new;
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
      `checkd(h.x.v, 5);
      `checkd(h.n[1].v inside {[1 : 3]}, 1'b1);
    end
    h.x = null;
    h.y = new;
    h.n[0] = new;
    repeat (4) begin
      randomize_result = h.randomize();
      `checkd(randomize_result, 1);
      `checkd(h.y.v, 6);
      `checkd(h.n[0].v inside {[1 : 3]}, 1'b1);
      `checkd(h.n[1].v inside {[1 : 3]}, 1'b1);
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
