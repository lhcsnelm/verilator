// DESCRIPTION: Verilator: Verilog Test module
//
// A constraint block and a class method larger than --output-split-cfuncs are split into
// functions, the method's locals and argument being used across them.
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d (%s !== %s)\n", `__FILE__,`__LINE__, (gotv), (expv), `"gotv`", `"expv`"); `stop; end while(0);
// verilog_format: on

class Cfg;
  rand bit [7:0] a, b, c, d, e, f, g, h;
  rand bit [1:0] mode;
  constraint big_c {
    a inside {[1 : 100]};
    b inside {[1 : 100]};
    c inside {[1 : 100]};
    d inside {[1 : 100]};
    e inside {[1 : 100]};
    f inside {[1 : 100]};
    g inside {[1 : 100]};
    h inside {[1 : 100]};
    mode dist {0 := 1, 1 := 2, 2 := 2, 3 := 1};
    (mode == 0) -> (a < b);
    (mode == 1) -> (b < c);
    (mode == 2) -> (c < d);
    (mode == 3) -> (d < e);
    9'(a) + 9'(b) <= 9'd150;
    9'(c) + 9'(d) <= 9'd150;
    9'(e) + 9'(f) <= 9'd150;
    9'(g) + 9'(h) <= 9'd150;
    a != c;
    b != d;
    e != g;
    f != h;
    if (mode[0]) {
      e > 8'd10;
      f > 8'd10;
    } else {
      g > 8'd10;
      h > 8'd10;
    }
  }
  function int weigh(int scale);
    int total;
    int part;
    total = 0;
    part = int'(a) * scale;
    total += part;
    part = int'(b) * scale;
    total += part;
    part = int'(c) * scale;
    total += part;
    part = int'(d) * scale;
    total += part;
    part = int'(e) * scale;
    total += part;
    part = int'(f) * scale;
    total += part;
    part = int'(g) * scale;
    total += part;
    part = int'(h) * scale;
    total += part;
    if (total < 0) return -1;
    part = int'(mode);
    total += part;
    return total;
  endfunction
endclass

module t;
  initial begin
    Cfg cfg;
    int sum;
    cfg = new;
    repeat (20) begin
      `checkd(cfg.randomize(), 1);
      `checkd(cfg.a inside {[1 : 100]} && cfg.h inside {[1 : 100]}, 1);
      `checkd(9'(cfg.a) + 9'(cfg.b) <= 9'd150, 1);
      `checkd(9'(cfg.g) + 9'(cfg.h) <= 9'd150, 1);
      if (cfg.mode == 0) `checkd(cfg.a < cfg.b, 1);
      if (cfg.mode == 3) `checkd(cfg.d < cfg.e, 1);
      if (cfg.mode[0]) begin
        `checkd(cfg.e > 10 && cfg.f > 10, 1);
      end
      else begin
        `checkd(cfg.g > 10 && cfg.h > 10, 1);
      end
      sum = int'(cfg.a) + int'(cfg.b) + int'(cfg.c) + int'(cfg.d);
      sum += int'(cfg.e) + int'(cfg.f) + int'(cfg.g) + int'(cfg.h);
      `checkd(cfg.weigh(3), 3 * sum + int'(cfg.mode));
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
