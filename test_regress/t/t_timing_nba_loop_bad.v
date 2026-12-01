// DESCRIPTION: Verilator: Verilog Test module
//
// Logic that keeps changing in the NBA region without resuming a waiting process still fails
// to converge.
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

module t;
  logic x = 1'b0;
  always @(x) x <= ~x;
  initial #1 x = 1'b1;
endmodule
