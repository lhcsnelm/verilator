// DESCRIPTION: Verilator: Verilog Test module
//
// The size of an array of a rand sub-object, constrained by the owner, by an inline
// constraint or by the sub-object's own class, is solved before the array's elements, which
// are solved once it is resized; the array keeps its size while its rand_mode is off.
// Reductions of such arrays, with and without 'with', through one or two handles.
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d (%s !== %s)\n", `__FILE__,`__LINE__, (gotv), (expv), `"gotv`", `"expv`"); `stop; end while(0);
// verilog_format: on

class Sub;
  rand int arr[];
  rand int q[$];
endclass

class SizedSub;
  rand int arr[];
  constraint c_arr {
    arr.size() == 3;
    foreach (arr[i]) arr[i] == i + 2;
  }
endclass

class Owner;
  rand Sub a;
  rand Sub b;
  rand SizedSub d;
  rand int n;
  constraint c_size {
    a.arr.size() == 2;
    foreach (a.arr[i]) a.arr[i] == i + 7;
    b.arr.size() == 4;
    n inside {[1 : 5]};
    b.q.size() == n;
  }
  function new();
    a = new;
    b = new;
    d = new;
  endfunction
endclass

class Holder;
  rand Sub c;
  function new();
    c = new;
  endfunction
endclass

class Bits;
  rand bit [3:0] arr[];
  rand bit [4:0] q[$];
endclass

class BitsHolder;
  rand Bits c;
  function new();
    c = new;
  endfunction
endclass

class Reducer;
  rand Bits c;
  rand BitsHolder b;
  rand bit [3:0] s, p, a, o, x, ws, wx;
  rand bit [4:0] qs;
  constraint c_red {
    foreach (c.arr[i]) c.arr[i] > 2;
    s == c.arr.sum();
    p == c.arr.product();
    a == c.arr.and();
    o == c.arr.or();
    x == c.arr.xor();
    ws == c.arr.sum() with (4'(item + 1));
    wx == c.arr.xor() with (item ^ 4'(item.index));
    b.c.q.size() == 3;
    qs == b.c.q.sum() with (item);
    qs == 20;
  }
  function new();
    c = new;
    c.arr = new[3];
    b = new;
  endfunction
  function void check();
    bit [3:0] es = 0, ep = 1, ea = '1, eo = 0, ex = 0, ews = 0, ewx = 0;
    foreach (c.arr[i]) begin
      `checkd(c.arr[i] > 2, 1);
      es += c.arr[i];
      ep *= c.arr[i];
      ea &= c.arr[i];
      eo |= c.arr[i];
      ex ^= c.arr[i];
      ews += 4'(c.arr[i] + 1);
      ewx ^= c.arr[i] ^ 4'(i);
    end
    `checkd(s, es);
    `checkd(p, ep);
    `checkd(a, ea);
    `checkd(o, eo);
    `checkd(x, ex);
    `checkd(ws, ews);
    `checkd(wx, ewx);
    `checkd(b.c.q.size(), 3);
    `checkd(b.c.q.sum(), 20);
  endfunction
endclass

module t;
  initial begin
    automatic Owner o = new;
    automatic Holder h = new;
    automatic Reducer r = new;
    automatic BitsHolder bh = new;
    int randomize_result;
    repeat (5) begin
      randomize_result = o.randomize();
      `checkd(randomize_result, 1);
      `checkd(o.a.arr.size(), 2);
      `checkd(o.a.arr[0], 7);
      `checkd(o.a.arr[1], 8);
      `checkd(o.b.arr.size(), 4);
      `checkd(o.b.q.size(), o.n);
      `checkd(o.d.arr.size(), 3);
      foreach (o.d.arr[i]) `checkd(o.d.arr[i], i + 2);
    end
    // A frozen array keeps its size, which the size constraints then hold for
    o.b.q = '{1, 2};
    o.b.q.rand_mode(0);
    randomize_result = o.randomize();
    `checkd(randomize_result, 1);
    `checkd(o.n, 2);
    `checkd(o.b.q.size(), 2);
    o.b.q = {};
    randomize_result = o.randomize();
    `checkd(randomize_result, 0);
    `checkd(o.b.q.size(), 0);
    randomize_result = h.randomize() with {
      c.arr.size() == 2;
      foreach (c.arr[i]) c.arr[i] == i + 7;
    };
    `checkd(randomize_result, 1);
    `checkd(h.c.arr.size(), 2);
    `checkd(h.c.arr[0], 7);
    `checkd(h.c.arr[1], 8);
    repeat (5) begin
      randomize_result = r.randomize();
      `checkd(randomize_result, 1);
      r.check();
    end
    r.c.arr = '{3, 4, 5};
    r.c.arr.rand_mode(0);
    randomize_result = r.randomize();
    `checkd(randomize_result, 1);
    `checkd(r.c.arr == '{3, 4, 5}, 1);
    `checkd(r.s, 12);
    r.check();
    randomize_result = bh.randomize() with {
      c.q.size() == 2;
      c.q.sum() == 9;
    };
    `checkd(randomize_result, 1);
    `checkd(bh.c.q.size(), 2);
    `checkd(bh.c.q.sum(), 9);
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
