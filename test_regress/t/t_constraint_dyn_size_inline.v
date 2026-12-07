// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 PlanV GmbH
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkh(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got='h%x exp='h%x\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

class Packet;
  rand int unsigned m_length;
  rand byte m_data[];
  rand byte m_mask[];

  constraint c_length { m_length inside {[1:16]}; }
endclass

class MultiArray;
  rand int unsigned m_len_a;
  rand int unsigned m_len_b;
  rand int m_arr_a[];
  rand int m_arr_b[];

  constraint c_lens {
    m_len_a inside {[2:8]};
    m_len_b inside {[3:10]};
  }
endclass

typedef bit [6:0] queue_t[$];

typedef enum bit [3:0] {
  E_A = 1,
  E_B = 5,
  E_C = 9
} enum_t;

class NoConstraints;
  rand enum_t m_enums[];
  rand int m_ints[];
  rand int m_frozen[];
endclass

class SizedByClass;
  rand int m_arr[];
  rand int m_x;
  constraint c_size { m_arr.size() == 3; }
endclass

class ElementsByClass;
  rand int m_arr[];
  constraint c_elems { foreach (m_arr[i]) m_arr[i] > 5; }
endclass

class QueueSample;
  rand queue_t data;
  constraint extent { data.size() == 2; }
endclass

module t;
  initial begin
    automatic Packet pkt = new;
    automatic MultiArray ma = new;
    automatic int ok;

    // Scenario 1: single class with two dynamic arrays sized by one field
    repeat (5) begin
      ok = pkt.randomize() with {
        m_data.size == m_length;
        m_mask.size == m_length;
        foreach (m_mask[i]) m_mask[i] inside {8'h00, 8'hFF};
      };
      `checkh(ok, 1)
      `checkh(pkt.m_data.size(), pkt.m_length)
      `checkh(pkt.m_mask.size(), pkt.m_length)
      // Verify mask values are constrained
      for (int i = 0; i < pkt.m_mask.size(); i++) begin
        if (pkt.m_mask[i] !== 8'h00 && pkt.m_mask[i] !== 8'hFF) begin
          $write("%%Error: m_mask[%0d]=%0h not in {00, FF}\n", i, pkt.m_mask[i]);
          `stop;
        end
      end
    end

    // Scenario 2: two arrays with independent size constraints
    repeat (5) begin
      ok = ma.randomize() with {
        m_arr_a.size == m_len_a;
        m_arr_b.size == m_len_b;
      };
      `checkh(ok, 1)
      `checkh(ma.m_arr_a.size(), ma.m_len_a)
      `checkh(ma.m_arr_b.size(), ma.m_len_b)
    end

    for (int iteration = 0; iteration < 5; ++iteration) begin
      automatic QueueSample obj = new;
      ok = obj.randomize() with { data[0] == 7'(iteration + 17); };
      `checkh(ok, 1)
      `checkh(obj.data.size(), 2)
      `checkh(obj.data[0], 7'(iteration + 17))
    end

    // Scenario 4: elements a resize adds to a new object are randomized
    repeat (4) begin
      automatic NoConstraints nc = new;
      automatic SizedByClass sc = new;
      automatic ElementsByClass ec = new;
      nc.m_frozen = '{1, 2};
      nc.m_frozen.rand_mode(0);
      ok = nc.randomize() with {
        m_enums.size() == 3;
        m_ints.size() == 3;
        m_frozen.size() == 2;
      };
      `checkh(ok, 1)
      foreach (nc.m_enums[i]) `checkh(nc.m_enums[i] inside {E_A, E_B, E_C}, 1'b1)
      foreach (nc.m_ints[i]) `checkh(nc.m_ints[i] != 0, 1'b1)
      `checkh(nc.m_frozen[1], 2)
      // A frozen array keeps its size
      ok = nc.randomize() with { m_frozen.size() == 3; };
      `checkh(ok, 0)
      `checkh(nc.m_frozen.size(), 2)
      ok = sc.randomize() with { m_x == 1; };
      `checkh(ok, 1)
      `checkh(sc.m_arr.size(), 3)
      foreach (sc.m_arr[i]) `checkh(sc.m_arr[i] != 0, 1'b1)
      ok = ec.randomize() with { m_arr.size() == 3; };
      `checkh(ok, 1)
      `checkh(ec.m_arr.size(), 3)
      foreach (ec.m_arr[i]) `checkh(ec.m_arr[i] > 5, 1'b1)
    end

    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
