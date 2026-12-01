// DESCRIPTION: Verilator: Verilog Test module
//
// A range of inside is compared as the type of the value, signed, real or
// string, also where the inside is a condition.
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d (%s !== %s)\n", `__FILE__,`__LINE__, (gotv), (expv), `"gotv`", `"expv`"); `stop; end while(0);
// verilog_format: on

class Cls;
  bit signed [7:0] m;
  function int chk();
    if (!(m inside {[-128 : 0]})) return 1;
    return 0;
  endfunction
endclass

module t;
  // Test: condition of an if in a class method
  initial begin
    Cls c;
    c = new;
    c.m = 0;
    `checkd(c.chk(), 0);
    c.m = -128;
    `checkd(c.chk(), 0);
    c.m = 1;
    `checkd(c.chk(), 1);
  end

  // Test: each kind of condition
  initial begin
    bit signed [6:0] x;
    int hits;
    int exp;
    for (int v = -64; v <= 63; ++v) begin
      exp = (v >= -20 && v <= 20) ? 1 : 0;
      x = 7'(v);
      hits = 0;
      if (x inside {[-20 : 20]}) ++hits;
      `checkd(hits, exp);
      hits = 0;
      while (x inside {[-20 : 20]}) begin
        ++hits;
        x = 7'sd63;
      end
      `checkd(hits, exp);
      x = 7'(v);
      `checkd((x inside {[-20 : 20]}) ? 1 : 0, exp);
      `checkd(!(x inside {[-20 : 20]}) ? 0 : 1, exp);
      `checkd(((x inside {[-20 : 20]}) && hits == exp) ? 1 : 0, exp);
      hits = 0;
      assert (x inside {[-20 : 20]}) hits = 1;
      else hits = 0;
      `checkd(hits, exp);
    end
  end

  // Test: each kind of bound
  initial begin
    bit signed [6:0] x;
    bit signed [6:0] lo;
    bit signed [6:0] hi;
    lo = -7'sd20;
    hi = 7'sd20;
    for (int v = -64; v <= 63; ++v) begin
      x = 7'(v);
      `checkd((x inside {[-64 : 0]}) ? 1 : 0, v <= 0 ? 1 : 0);
      `checkd((x inside {[-5 : -2]}) ? 1 : 0, (v >= -5 && v <= -2) ? 1 : 0);
      `checkd((x inside {[20 : -20]}) ? 1 : 0, 0);
      `checkd((x inside {[lo : hi]}) ? 1 : 0, (v >= -20 && v <= 20) ? 1 : 0);
    end
  end

  // Test: each width
  initial begin
    int i;
    longint l;
    logic signed [64:0] w;
    bit [6:0] u;
    for (int v = -30; v <= 30; ++v) begin
      i = v;
      l = 64'(v);
      w = 65'(v);
      u = 7'(v);
      `checkd((i inside {[-20 : 20]}) ? 1 : 0, (v >= -20 && v <= 20) ? 1 : 0);
      `checkd((i inside {[$ : 20]}) ? 1 : 0, v <= 20 ? 1 : 0);
      `checkd((i inside {[-20 : $]}) ? 1 : 0, v >= -20 ? 1 : 0);
      `checkd((l inside {[-20 : 20]}) ? 1 : 0, (v >= -20 && v <= 20) ? 1 : 0);
      `checkd((w inside {[-20 : 20]}) ? 1 : 0, (v >= -20 && v <= 20) ? 1 : 0);
      `checkd((u inside {[7'd20 : 7'd120]}) ? 1 : 0, (v >= 20 || v <= -8) ? 1 : 0);
    end
  end

  // Test: real and string
  initial begin
    real r;
    string s;
    int hits;
    r = -1.5;
    s = "m";
    hits = 0;
    if (r inside {[-2.0 : -1.0]}) ++hits;
    if (r inside {[1.0 : 2.0]}) hits += 10;
    if (s inside {["a" : "z"]}) ++hits;
    if (s inside {["n" : "z"]}) hits += 10;
    `checkd(hits, 2);
  end

  // Test: case inside
  initial begin
    int i;
    int hits;
    for (int v = -30; v <= 30; ++v) begin
      i = v;
      hits = 0;
      case (i) inside
        [-20 : 20]: ++hits;
        default: ;
      endcase
      `checkd(hits, (v >= -20 && v <= 20) ? 1 : 0);
    end
  end

  initial begin
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
