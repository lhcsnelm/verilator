// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// A rand member of the object randomized, reached through a handle, as from a policy object
// back to the object it constrains, is a random variable; of another object, a state variable

typedef class Policy;
typedef class BasePolicy;

class TxnBase;
  rand bit [31:0] addr;
endclass

class Txn extends TxnBase;
  rand bit [7:0] len;
  rand bit [7:0] sum;
  rand Policy pol;
  rand BasePolicy bpol;
  Txn self;
  Txn other;
  constraint self_c {self.len < 10;}
  constraint other_c {sum == other.len + 1;}
  function new;
    self = this;
    other = this;
    pol = new;
    pol.item = this;
    bpol = new;
    bpol.item = this;
  endfunction
endclass

class Policy;
  Txn item;
  constraint c {item.addr inside {[32'h100 : 32'h1ff]};}
endclass

class BasePolicy;
  TxnBase item;
  constraint c {item.addr[3:0] == 4'h5;}
endclass

module t;
  initial begin
    automatic Txn tx = new;
    automatic Txn tx2 = new;
    int ok;
    repeat (20) begin
      ok = tx.randomize();
      `checkd(ok, 1);
      `checkd(tx.addr inside {[32'h100 : 32'h1ff]}, 1);
      `checkd(tx.addr[3:0], 4'h5);
      `checkd(tx.len < 10, 1);
      `checkd(tx.sum, tx.len + 8'd1);
    end
    // Members of another object are state
    tx2.len = 20;
    tx2.addr = 32'h150;
    tx.other = tx2;
    tx.pol.item = tx2;
    repeat (20) begin
      ok = tx.randomize();
      `checkd(ok, 1);
      `checkd(tx.sum, 21);
      `checkd(tx.addr[3:0], 4'h5);
      `checkd(tx2.len, 20);
      `checkd(tx2.addr, 32'h150);
    end
    // Randomized alone, the policy's handle reaches a state variable
    tx.pol.item = tx;
    tx.addr = 32'h1a5;
    ok = tx.pol.randomize();
    `checkd(ok, 1);
    `checkd(tx.addr, 32'h1a5);
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
