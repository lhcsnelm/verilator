// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);

class Item;
  int n;
endclass

class Sb;
  // Automatic variables of a block are initialized on each entry (IEEE 1800-2023 6.21)
  function void run_func(int iters);
    for (int i = 0; i < iters; ++i) begin
      Item it;
      Item arr[2];
      `checkd(it == null, 1);
      `checkd(arr[1] == null, 1);
      it = new;
      arr[1] = it;
    end
  endfunction

  task run_task(int iters);
    for (int i = 0; i < iters; ++i) begin
      #1;
      begin
        Item it;
        `checkd(it == null, 1);
        it = new;
      end
    end
  endtask
endclass

module t;
  Sb sb;

  initial begin
    sb = new;
    sb.run_func(3);
    sb.run_task(3);
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
