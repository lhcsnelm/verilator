// DESCRIPTION: Verilator: Verilog Test module
//
// A null rand object handle, directly or along a path of handles, is skipped by
// randomize(), with or without a list of variables, and its constraints apply
// once it is set.
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d (%s !== %s)\n", `__FILE__,`__LINE__, (gotv), (expv), `"gotv`", `"expv`"); `stop; end while(0);
// verilog_format: on

class Leaf;
  rand int x;
  constraint c { x inside {[1:4]}; }
endclass

class Mid;
  rand Leaf leaf;
  rand int y;
  constraint c { y inside {[10:14]}; }
endclass

class Base;
  rand Mid mid;
endclass

class Top extends Base;
  rand int n;
  rand Leaf leaf;
  constraint c { n inside {[1:2]}; }
endclass

module t;
  initial begin
    Top top;
    int randomize_result;
    top = new;
    repeat (5) begin
      randomize_result = top.randomize(n);
      `checkd(randomize_result, 1);
      `checkd(top.n inside {[1:2]}, 1'b1);
      randomize_result = top.randomize();
      `checkd(randomize_result, 1);
      `checkd(top.n inside {[1:2]}, 1'b1);
    end
    top.mid = new;
    top.leaf = new;
    repeat (5) begin
      randomize_result = top.randomize();
      `checkd(randomize_result, 1);
      `checkd(top.mid.y inside {[10:14]}, 1'b1);
      `checkd(top.leaf.x inside {[1:4]}, 1'b1);
    end
    top.mid.leaf = new;
    repeat (5) begin
      randomize_result = top.randomize();
      `checkd(randomize_result, 1);
      `checkd(top.mid.leaf.x inside {[1:4]}, 1'b1);
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
