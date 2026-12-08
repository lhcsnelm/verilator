// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Antmicro
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// Constraints on the objects of arrays of more than one dimension, and the objects' own

class Foo;
  rand int abcd;
  constraint c {abcd >= 2;}
endclass

class Bar;
  rand Foo foo_arr[$][];

  function new();
    for (int i = 0; i < 3; i++) foo_arr[i] = new[5];
    foreach (foo_arr[i, j]) foo_arr[i][j] = new;
  endfunction

  constraint c {
    foo_arr.size() == 10;
    foreach (foo_arr[i, j]) foo_arr[i][j].abcd < 8;
  }
endclass

// Each kind of array dimension, one element null
class Baz;
  rand Foo f[2][3];
  rand Foo d[][3];
  rand Foo c[2][];
  rand Foo m[int][];
  rand Foo s[string];

  function new();
    foreach (f[i, j]) if (!(i == 1 && j == 1)) f[i][j] = new;
    d = new[2];
    foreach (d[i, j]) d[i][j] = new;
    foreach (c[i]) c[i] = new[i + 1];
    foreach (c[i, j]) c[i][j] = new;
    m[3] = new[2];
    m[7] = new[1];
    foreach (m[i, j]) m[i][j] = new;
    s["x"] = new;
    s["yy"] = new;
  endfunction

  constraint c_lim {
    foreach (f[i, j]) if (f[i][j] != null) f[i][j].abcd < 8;
    foreach (d[i, j]) d[i][j].abcd < 8;
    foreach (c[i, j]) c[i][j].abcd < 8;
    foreach (m[i, j]) m[i][j].abcd < 8;
    foreach (s[i]) s[i].abcd < 8;
  }
endclass

module t;
  Bar bar;
  Baz baz;
  int randomize_result;
  initial begin
    bar = new();
    randomize_result = bar.randomize();
    `checkd(randomize_result, 1);
    `checkd(bar.foo_arr.size(), 10);
    foreach (bar.foo_arr[i, j]) `checkd(bar.foo_arr[i][j].abcd inside {[2 : 7]}, 1'b1);
    for (int i = 3; i < 10; i++) `checkd(bar.foo_arr[i].size(), 0);

    baz = new();
    repeat (4) begin
      randomize_result = baz.randomize();
      `checkd(randomize_result, 1);
      foreach (baz.f[i, j]) begin
        if (baz.f[i][j] != null) `checkd(baz.f[i][j].abcd inside {[2 : 7]}, 1'b1);
      end
      foreach (baz.d[i, j]) `checkd(baz.d[i][j].abcd inside {[2 : 7]}, 1'b1);
      foreach (baz.c[i, j]) `checkd(baz.c[i][j].abcd inside {[2 : 7]}, 1'b1);
      foreach (baz.m[i, j]) `checkd(baz.m[i][j].abcd inside {[2 : 7]}, 1'b1);
      foreach (baz.s[i]) `checkd(baz.s[i].abcd inside {[2 : 7]}, 1'b1);
    end
    randomize_result = baz.randomize() with {
      f[1][2].abcd == 5;
      d[1][0].abcd == 6;
      m[7][0].abcd == 3;
    };
    `checkd(randomize_result, 1);
    `checkd(baz.f[1][2].abcd, 5);
    `checkd(baz.d[1][0].abcd, 6);
    `checkd(baz.m[7][0].abcd, 3);
    `checkd(baz.f[0][0].abcd inside {[2 : 7]}, 1'b1);

    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
