// DESCRIPTION: Verilator: Verilog Test module
//
// An event expression comparing to an assignment pattern of each kind of aggregate
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

module t;
  typedef struct {
    logic [3:0] a;
    logic [7:0] b;
  } s_t;

  s_t s;
  int q[$];
  int d[];
  int aa[int];
  int w[*];
  int hits = 0;

  initial begin
    fork
      @(s == '{a: 4'h1, b: 8'h2}) ++hits;
      @(q == '{1, 2}) ++hits;
      @(d == '{3, 4}) ++hits;
      @(aa == '{5: 6, default: 0}) ++hits;
      @(w == '{7: 8}) ++hits;
    join_none
    #1 s = '{a: 4'h1, b: 8'h2};
    #1 q = '{1, 2};
    #1 d = '{3, 4};
    #1 aa = '{5: 6};
    #1 w = '{7: 8};
    #1;
    if (hits != 5) $stop;
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
