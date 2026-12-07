// DESCRIPTION: Verilator: Verilog Test module
//
// Constraints randomize() solves in process, without the solver; also those naming elements
// of an array whose size is solved first.
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d (%s !== %s)\n", `__FILE__,`__LINE__, (gotv), (expv), `"gotv`", `"expv`"); `stop; end while(0);
// verilog_format: on


typedef enum bit [2:0] {
  OP_GET = 4,
  OP_PUT_FULL = 0,
  OP_PUT_PARTIAL = 1
} op_e;

class Item;
  rand op_e op;
  rand bit [31:0] addr;
  rand bit [1:0] size;
  rand bit [3:0] mask;
  rand int delay;
  rand int unsigned len;
  rand bit sel;
  rand bit [15:0] word;
  rand bit [7:0] hi, lo;
  rand int unsigned pick;
  constraint c_addr {
    size <= 2;
    (addr & ((32'd1 << size) - 1)) == 0;
  }
  constraint c_mask {
    $countones(mask ^ {mask[2:0], 1'b0}) <= 2;
    op == OP_PUT_FULL -> $countones(mask) == (1 << size);
  }
  constraint c_delay {delay inside {[-20 : -5], [5 : 20]};}
  constraint c_len {
    solve sel before len;
    sel -> len == 1000000;
    !sel -> len inside {[1 : 10]};
  }
  constraint c_word {
    word == {hi, lo};
    hi > lo;
    (word >> 4) != 0;
  }
  constraint c_pick {pick dist {3 := 1, [100 : 103] :/ 1};}
  constraint c_soft {soft delay == 7;}
endclass

class Sized;
  rand bit [7:0] values[];
  constraint c_size {values.size() == 3;}
  constraint c_values {
    values[0] == 8'd0;
    values[2] == 8'd15;
    values[1] > values[2];
  }
endclass

module t;
  initial begin
    Item item;
    Sized sized;
    int ok;
    int sels;
    int sevens;
    item = new;
    sels = 0;
    sevens = 0;
    repeat (200) begin
      ok = item.randomize();
      `checkd(ok, 1);
      `checkd(item.op inside {OP_GET, OP_PUT_FULL, OP_PUT_PARTIAL}, 1);
      `checkd(item.size <= 2, 1);
      `checkd(item.addr & ((32'd1 << item.size) - 1), 0);
      `checkd($countones(item.mask ^ {item.mask[2:0], 1'b0}) <= 2, 1);
      if (item.op == OP_PUT_FULL) `checkd($countones(item.mask), 1 << item.size);
      `checkd(item.delay inside {[-20 : -5], [5 : 20]}, 1);
      `checkd(item.len, item.sel ? 1000000 : item.len);
      if (!item.sel) `checkd(item.len inside {[1 : 10]}, 1);
      `checkd(item.word, {item.hi, item.lo});
      `checkd(item.hi > item.lo, 1);
      `checkd(item.pick inside {3, [100 : 103]}, 1);
      sels += item.sel;
      sevens += item.delay == 7;
    end
    // Both values of a variable solved first, and the soft default
    `checkd(sels inside {[60 : 140]}, 1);
    `checkd(sevens, 200);
    // An inline constraint overrides the soft one
    ok = item.randomize() with {delay == -9;};
    `checkd(ok, 1);
    `checkd(item.delay, -9);
    sized = new;
    repeat (5) begin
      ok = sized.randomize();
      `checkd(ok, 1);
      `checkd(sized.values.size(), 3);
      `checkd(sized.values[0], 8'd0);
      `checkd(sized.values[2], 8'd15);
      `checkd(sized.values[1] > 8'd15, 1);
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
