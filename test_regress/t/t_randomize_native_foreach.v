// DESCRIPTION: Verilator: Verilog Test module
//
// Constraints randomize() solves in process, without the solver: foreach rules with a guard
// on the index, over arrays of a size that is not a power of two; a chain of sums; and
// variables that modes make equal, among many others.
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d (%s !== %s)\n", `__FILE__,`__LINE__, (gotv), (expv), `"gotv`", `"expv`"); `stop; end while(0);
// verilog_format: on

class Tables;
  rand bit [9:0] lut[12];
  rand bit [7:0] steps[5];
  rand bit on[6];
  rand bit [7:0] cur[6];
  rand bit [11:0] total;
  constraint c_lut {
    foreach (lut[i]) {
      lut[i] inside {[10 : 900]};
      if (i > 0) lut[i] >= lut[i-1] + 10'd3;
    }
  }
  constraint c_steps {
    foreach (steps[i]) {
      if (i == 0) steps[i] == 8'd5;
      else steps[i] > steps[i-1];
    }
  }
  constraint c_power {
    foreach (cur[i]) {
      (on[i] == 1'b0) -> (cur[i] == 8'd0);
      (on[i] == 1'b1) -> (cur[i] inside {[20 : 200]});
      if (i > 0) (on[i] == 1'b1) -> (on[i-1] == 1'b1);
    }
    on[0] == 1'b1;
    total == 12'(cur[0]) + 12'(cur[1]) + 12'(cur[2]) + 12'(cur[3]) + 12'(cur[4]) + 12'(cur[5]);
    total <= 12'd700;
  }
endclass

// Each job starts once the one before is over, and all end by a time that leaves little room
class Schedule;
  rand bit [23:0] start[300];
  rand bit [9:0] dur[300];
  constraint c_order {
    foreach (start[i]) {
      dur[i] inside {[1 : 1000]};
      32'(start[i]) + 32'(dur[i]) <= 32'd320000;
      if (i > 0) 32'(start[i-1]) + 32'(dur[i-1]) <= 32'(start[i]);
    }
  }
endclass

// Formats that modes make equal, either way round, or different; with many other variables
class Formats;
  rand bit [1:0] fmt[48];
  rand bit same[48];
  rand bit differ[48];
  rand bit [7:0] fill[4000];
  constraint c_fmt {
    foreach (fmt[i]) {
      if (i > 0) (same[i] == 1'b0) -> (fmt[i] == fmt[i-1]);
      if (i > 0) (same[i] == 1'b1) -> (fmt[i-1] == fmt[i]);
      if (i > 1) (differ[i] == 1'b1) -> (fmt[i] != fmt[i-2]);
    }
  }
  constraint c_fill {
    fill[0][0] != same[0];
    foreach (fill[i]) {
      if (i > 0) fill[i] != fill[i-1];
    }
  }
endclass

module t;
  initial begin
    Tables tables;
    Schedule schedule;
    Formats formats;
    int sum;
    int ok;
    tables = new;
    schedule = new;
    formats = new;
    repeat (20) begin
      ok = tables.randomize();
      `checkd(ok, 1);
      foreach (tables.lut[i]) begin
        `checkd(tables.lut[i] >= 10 && tables.lut[i] <= 900, 1);
        if (i > 0) `checkd(tables.lut[i] >= tables.lut[i-1] + 10'd3, 1);
      end
      `checkd(tables.steps[0], 8'd5);
      foreach (tables.steps[i]) if (i > 0) `checkd(tables.steps[i] > tables.steps[i-1], 1);
      sum = 0;
      foreach (tables.cur[i]) begin
        sum += int'(tables.cur[i]);
        if (tables.on[i]) begin
          `checkd(tables.cur[i] >= 20 && tables.cur[i] <= 200, 1);
        end
        else begin
          `checkd(tables.cur[i], 8'd0);
        end
        if (i > 0 && tables.on[i]) `checkd(tables.on[i-1], 1'b1);
      end
      `checkd(tables.on[0], 1'b1);
      `checkd(int'(tables.total), sum);
      `checkd(tables.total <= 700, 1);
    end
    repeat (5) begin
      ok = schedule.randomize();
      `checkd(ok, 1);
      foreach (schedule.start[i]) begin
        `checkd(schedule.dur[i] >= 1 && schedule.dur[i] <= 1000, 1);
        `checkd(32'(schedule.start[i]) + 32'(schedule.dur[i]) <= 32'd320000, 1);
        if (i > 0) begin
          `checkd(32'(schedule.start[i-1]) + 32'(schedule.dur[i-1]) <= 32'(schedule.start[i]), 1);
        end
      end
    end
    repeat (5) begin
      ok = formats.randomize();
      `checkd(ok, 1);
      foreach (formats.fmt[i]) begin
        if (i > 0) `checkd(formats.fmt[i], formats.fmt[i-1]);
        if (i > 1 && formats.differ[i]) `checkd(formats.fmt[i] != formats.fmt[i-2], 1);
      end
      `checkd(formats.fill[0][0] != formats.same[0], 1);
      foreach (formats.fill[i]) if (i > 0) `checkd(formats.fill[i] != formats.fill[i-1], 1);
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
