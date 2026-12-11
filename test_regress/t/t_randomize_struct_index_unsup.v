// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

typedef struct {bit [3:0] tag;} TagStruct;

class C;
  rand int i;
  rand int j;
  rand TagStruct arr[4][2];
  constraint c {arr[i][j].tag == 4'h5;}
endclass

module t;
  initial begin
    automatic C obj = new;
    void'(obj.randomize());
  end
endmodule
