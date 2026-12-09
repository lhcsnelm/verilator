// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 Wilson Snyder
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
// verilog_format: on

// The constraints of a rand object of a class derived from its handle's are solved with those
// of the object randomized, as are those of objects in an array of such handles, as policy
// objects reaching back through a handle set in pre_randomize. A constraint of a derived class
// replaces one of the same name (IEEE 1800-2023 18.5.2).

class Base;
  rand bit [7:0] x;
  constraint lim_c {x < 200;}
endclass

class Derived extends Base;
  constraint lim_c {x > 2;}
endclass

class Holder;
  rand Base b;
  rand Derived d;
  constraint c {
    b.x < 5;
    d.x < 5;
  }
  function new;
    Derived bd = new;
    b = bd;
    d = new;
  endfunction
endclass

class Leaf;
  rand bit [3:0] v;
  constraint c {v > 4;}
endclass

class WithLeaf extends Base;
  rand Leaf leaf;
  constraint w_c {x > 2;}
  function new;
    leaf = new;
  endfunction
endclass

typedef class AddrTxn;

class PolicyBase;
  AddrTxn item;
endclass

class AddrRange;
  bit [31:0] min, max;
  function new(bit [31:0] min, bit [31:0] max);
    this.min = min;
    this.max = max;
  endfunction
endclass

class AddrPolicyBase extends PolicyBase;
  AddrRange ranges[$];
  function void add(bit [31:0] min, bit [31:0] max);
    AddrRange r = new(min, max);
    ranges.push_back(r);
  endfunction
endclass

class AddrPermitPolicy extends AddrPolicyBase;
  rand int selection;
  constraint c_addr_permit {
    selection inside {[0 : ranges.size() - 1]};
    foreach (ranges[i]) {
      selection == i -> item.addr inside {[ranges[i].min : ranges[i].max - item.size + 1]};
    }
  }
endclass

class AddrProhibitPolicy extends AddrPolicyBase;
  constraint c_addr_prohibit {
    foreach (ranges[i]) {
      !(item.addr inside {[ranges[i].min : ranges[i].max - item.size + 1]});
    }
  }
endclass

class AlignPolicy extends PolicyBase;
  constraint c_align {item.addr[1:0] == 0;}
endclass

class AddrTxn;
  rand bit [31:0] addr;
  rand int size;
  rand PolicyBase policy[$];
  rand PolicyBase align;
  constraint c_size {size inside {1, 2, 4};}
  function new;
    AlignPolicy a = new;
    align = a;
  endfunction
  function void pre_randomize;
    foreach (policy[i]) if (policy[i] != null) policy[i].item = this;
    align.item = this;
  endfunction
endclass

class Pkt;
  rand bit [7:0] a;
  rand bit [7:0] b;
endclass

class Rule;
  Pkt item;
  constraint base_c {item.a < 200;}
endclass

class RuleA extends Rule;
  rand bit [3:0] k;
  bit [7:0] lim = 50;
  constraint base_c {item.a < lim;}
  constraint a_c {
    item.b == item.a + 8'(k);
    k > 2;
  }
endclass

class RuleB extends RuleA;
  constraint a_c {item.b == item.a;}
  function bit [7:0] cap();
    return 20;
  endfunction
  constraint b_c {item.a < cap();}
endclass

class PktA extends Pkt;
  rand Rule rules[];
  function void pre_randomize;
    foreach (rules[i]) if (rules[i] != null) rules[i].item = this;
  endfunction
endclass

class PktB extends Pkt;
  rand Rule rule;
  function void pre_randomize;
    rule.item = this;
  endfunction
endclass

module t;
  // Test: the constraints of the class of the object are solved, not those of its handle's
  task automatic test_class_of_object;
    Holder h = new;
    Base bo = new;
    WithLeaf wl = new;
    int ok;
    bit seenLow;
    ok = wl.randomize();
    `checkd(ok, 1);
    `checkd(wl.leaf.v > 4, 1);
    repeat (20) begin
      ok = h.randomize();
      `checkd(ok, 1);
      `checkd(h.b.x inside {3, 4}, 1);
      `checkd(h.d.x inside {3, 4}, 1);
    end
    h.b = bo;
    repeat (20) begin
      ok = h.randomize();
      `checkd(ok, 1);
      `checkd(h.b.x < 5, 1);
      if (h.b.x < 3) seenLow = 1;
    end
    `checkd(seenLow, 1);
    h.b = wl;
    repeat (20) begin
      ok = h.randomize();
      `checkd(ok, 1);
      `checkd(h.b.x inside {3, 4}, 1);
    end
  endtask

  // Test: a queue of policies reaching back to the object randomized
  task automatic test_policy_queue;
    AddrTxn tx = new;
    AddrPermitPolicy permit = new;
    AddrProhibitPolicy prohibit = new;
    AddrPolicyBase plain = new;
    int ok;
    int seenSel[2];
    permit.add('h1000, 'h1fff);
    permit.add('h3000, 'h3fff);
    prohibit.add('h1000, 'h17ff);
    tx.policy.push_back(permit);
    tx.policy.push_back(null);
    tx.policy.push_back(prohibit);
    tx.policy.push_back(plain);
    repeat (40) begin
      ok = tx.randomize();
      `checkd(ok, 1);
      `checkd(tx.size inside {1, 2, 4}, 1);
      `checkd(tx.addr[1:0], 0);
      if (permit.selection == 0) begin
        `checkd(tx.addr >= 'h1800 && tx.addr + tx.size - 1 <= 'h1fff, 1);
      end
      else begin
        `checkd(permit.selection, 1);
        `checkd(tx.addr >= 'h3000 && tx.addr + tx.size - 1 <= 'h3fff, 1);
      end
      ++seenSel[permit.selection];
    end
    `checkd(seenSel[0] > 0 && seenSel[1] > 0, 1);
  endtask

  // Test: a constraint of a derived class replaces one of the same name
  task automatic test_override;
    PktA pa = new;
    PktB pb = new;
    RuleA ra = new;
    RuleB rb = new;
    Rule r = new;
    int ok;
    pa.rules = new[3];
    pa.rules[0] = ra;
    pa.rules[2] = r;
    pb.rule = rb;
    repeat (20) begin
      ok = pa.randomize();
      `checkd(ok, 1);
      `checkd(pa.a < 50, 1);
      `checkd(ra.k > 2, 1);
      `checkd(pa.b, pa.a + 8'(ra.k));
      ok = pb.randomize();
      `checkd(ok, 1);
      `checkd(pb.a < 20, 1);
      `checkd(pb.b, pb.a);
    end
  endtask

  initial begin
    test_class_of_object();
    test_policy_queue();
    test_override();
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
