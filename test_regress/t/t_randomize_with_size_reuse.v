// DESCRIPTION: Verilator: Verilog Test module
//
// A randomize-with block constraining the size of a queue another one constrained first resizes
// and bounds it too.
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d (%s !== %s)\n", `__FILE__,`__LINE__, (gotv), (expv), `"gotv`", `"expv`"); `stop; end while(0);
// verilog_format: on

class Item;
  rand bit [7:0] q[$];
endclass

class First;
  task run(Item item);
    `checkd(item.randomize() with {q.size() == 2;}, 1);
    `checkd(item.q.size(), 2);
  endtask
endclass

module t;
  Item item = new;
  First first = new;
  bit [7:0] src[$] = '{8'h12, 8'h34, 8'h56};

  initial begin
    first.run(item);
    `checkd(item.randomize() with {
      q.size() == src.size();
      foreach (q[i]) q[i] == src[i];
    }, 1);
    `checkd(item.q.size(), 3);
    `checkd(item.q[2], 8'h56);
    repeat (20) begin
      `checkd(item.randomize() with {q.size() < 4;}, 1);
      if (item.q.size() > 3) $stop;
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
