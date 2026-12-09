// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain.
// SPDX-FileCopyrightText: 2026 PlanV GmbH
// SPDX-License-Identifier: CC0-1.0

// Scenario 1 (issue #7833 literal): owner SA1 declares a global constraint on a
// sub-object's type but is NEVER randomized; a standalone randomize() of the
// holder must still randomize the nested fields.
class C1;
  rand int x;
  rand int y;
endclass

class B1;
  rand C1 c;
  function new();
    c = new();
  endfunction
endclass

class SA1;
  rand B1 b;
  constraint c_foo {b.c.x == 123;}
endclass

// Scenario 2 (combined): the SAME design randomizes both the constraint owner
// and a standalone holder of the constrained type.
class C2;
  rand int x;
  rand int y;
endclass

class B2;
  rand C2 c;
  function new();
    c = new();
  endfunction
endclass

class SA2;
  rand B2 b;
  constraint c_foo {b.c.x == 123;}
  function new();
    b = new();
  endfunction
endclass

// Scenario 3 (multiple same-type sub-objects): two sub-objects of one type are
// each pinned by a global constraint while that type is also randomized
// standalone; the two share one underlying rand variable.
class C3;
  rand int x;
endclass

class M3;
  rand C3 c1;
  rand C3 c2;
  constraint c {
    c1.x == 11;
    c2.x == 22;
  }
  function new();
    c1 = new();
    c2 = new();
  endfunction
endclass

// Scenario 4 (global constraint owner with its own size-constrained array): the
// sizes are solved first, so the owner basic-randomizes the resized array before
// the last solve overrides what it constrains.
class C4;
  rand int x;
endclass

class A4;
  rand C4 c;
  rand int arr[];
  constraint c_sub {c.x == 5;}
  constraint c_size {arr.size() == 4;}
  function new();
    c = new();
  endfunction
endclass

// Scenario 5 (sub-objects replaced after a randomize()): the constraints apply to
// the new objects, whether from the owner or the sub-object's own class, directly
// or through a nested sub-object, also in a copy of the owner.
class C5;
  rand bit [6:0] x;
  rand bit [6:0] y;
  constraint c_y {y > 100;}
endclass

class B5;
  rand C5 c;
  function new();
    c = new();
  endfunction
endclass

class A5;
  rand C5 c;
  rand B5 b;
  constraint c_x {
    c.x > 100;
    b.c.x > 100;
  }
  function new();
    c = new();
    b = new();
  endfunction
  function void check();
    repeat (20) begin
      if (randomize() != 1) $stop;
      if (c.x <= 100 || c.y <= 100 || b.c.x <= 100 || b.c.y <= 100) begin
        $display("ERROR: replaced sub-object unconstrained: %0d %0d %0d %0d", c.x, c.y, b.c.x,
                 b.c.y);
        $stop;
      end
    end
  endfunction
endclass

// Scenario 6 (inherited constraint): a derived class randomized with an inline
// constraint first does not keep the constraint from applying to another class.
typedef struct {
  rand bit [6:0] a;
  rand bit [6:0] b;
} st6_t;

class C6;
  rand bit [6:0] x;
endclass

class A6;
  rand C6 c;
  rand st6_t st;
  constraint c_x {
    c.x inside {[100 : 119]};
    st.a inside {[20 : 29]};
  }
  function new();
    c = new();
  endfunction
endclass

class B6 extends A6;
  rand bit [2:0] m;
endclass

class L6 extends B6;
  rand bit [4:0] l;
endclass

// Scenario 7 (global constraint owner with its own size and element constrained
// array): the owner basic-randomizes before the last solve, which overrides it.
class C7;
  rand int x;
endclass

class A7;
  rand C7 c;
  rand int arr[];
  constraint c_sub {c.x == 5;}
  constraint c_arr {
    arr.size() == 3;
    foreach (arr[i]) arr[i] == i;
  }
  function new();
    c = new();
  endfunction
endclass

// Scenario 8 (sizes of sub-objects' arrays): sized by the owner, by an inline constraint
// or by the sub-object's own class, an array is resized before its elements are solved,
// and keeps its size while its rand_mode is off.
class C8;
  rand int arr[];
  rand int q[$];
endclass

class D8;
  rand int arr[];
  constraint c_arr {
    arr.size() == 3;
    foreach (arr[i]) arr[i] == i + 2;
  }
endclass

class A8;
  rand C8 a;
  rand C8 b;
  rand D8 d;
  rand int n;
  constraint c_size {
    a.arr.size() == 2;
    foreach (a.arr[i]) a.arr[i] == i + 7;
    b.arr.size() == 4;
    n inside {[1 : 5]};
    b.q.size() == n;
  }
  function new();
    a = new();
    b = new();
    d = new();
  endfunction
endclass

class B8;
  rand C8 c;
  function new();
    c = new();
  endfunction
endclass

// Scenario 9 (reductions of sub-objects' arrays): with and without 'with', through one or two
// handles, also of an array whose size is solved or whose rand_mode is off.
class C9;
  rand bit [3:0] arr[];
  rand bit [4:0] q[$];
endclass

class B9;
  rand C9 c;
  function new();
    c = new();
  endfunction
endclass

class A9;
  rand C9 c;
  rand B9 b;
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
    c = new();
    c.arr = new[3];
    b = new();
  endfunction
  function void check();
    bit [3:0] es = 0, ep = 1, ea = '1, eo = 0, ex = 0, ews = 0, ewx = 0;
    foreach (c.arr[i]) begin
      if (c.arr[i] <= 2) $stop;
      es += c.arr[i];
      ep *= c.arr[i];
      ea &= c.arr[i];
      eo |= c.arr[i];
      ex ^= c.arr[i];
      ews += 4'(c.arr[i] + 1);
      ewx ^= c.arr[i] ^ 4'(i);
    end
    if (s != es || p != ep || a != ea || o != eo || x != ex || ws != ews || wx != ewx
        || b.c.q.size() != 3 || b.c.q.sum() != 20) begin
      $display("ERROR: a9 arr=%p s=%0d p=%0d a=%0d o=%0d x=%0d ws=%0d wx=%0d q=%p", c.arr, s, p,
               a, o, x, ws, wx, b.c.q);
      $stop;
    end
  endfunction
endclass

// Scenario 10 (arrays reached through a non-rand handle): their sizes are state in randomize()
// with, also when named through the caller's handle to the randomized object.
class C10;
  rand bit arr[];
endclass

class B10;
  C10 c;
  function new();
    c = new();
    c.arr = new[5];
  endfunction
endclass

class A10;
  rand B10 b;
  rand int n;
  function new();
    b = new();
  endfunction
endclass

module t_constraint_global_subobj;
  B1 b1;
  SA2 a2;
  B2 b2;
  M3 m3;
  C3 s3;
  A4 a4;
  A5 a5;
  A5 a5_copy;
  B6 b6;
  L6 l6;
  A7 a7;
  A8 a8;
  B8 b8;
  A9 a9;
  B9 b9;
  A10 a10;
  int prevx, prevy, p3;
  bit varyx, varyy, vary3;

  initial begin
    // Scenario 1: SA1 never randomized; standalone B1 must vary both fields.
    b1 = new();
    varyx = 0;
    varyy = 0;
    if (b1.randomize() != 1) $stop;
    prevx = b1.c.x;
    prevy = b1.c.y;
    for (int i = 0; i < 20; i++) begin
      if (b1.randomize() != 1) $stop;
      if (b1.c.x != prevx) varyx = 1;
      if (b1.c.y != prevy) varyy = 1;
      prevx = b1.c.x;
      prevy = b1.c.y;
    end
    if (!varyx || !varyy) begin
      $display("ERROR: standalone holder fields stuck (varyx=%0d varyy=%0d)", varyx, varyy);
      $stop;
    end

    // Scenario 2: randomize the owner (constraint applies) and a standalone
    // holder (fields random) in the same design.
    a2 = new();
    if (a2.randomize() != 1) $stop;
    if (a2.b.c.x != 123) begin
      $display("ERROR: owner constraint not applied, a2.b.c.x=%0d", a2.b.c.x);
      $stop;
    end
    b2 = new();
    varyx = 0;
    if (b2.randomize() != 1) $stop;
    prevx = b2.c.x;
    for (int i = 0; i < 20; i++) begin
      if (b2.randomize() != 1) $stop;
      if (b2.c.x != prevx) varyx = 1;
      prevx = b2.c.x;
    end
    if (!varyx) begin
      $display("ERROR: standalone holder x stuck while owner also randomized");
      $stop;
    end

    // Scenario 3: two same-type sub-objects each pinned, plus standalone vary.
    m3 = new();
    if (m3.randomize() != 1) $stop;
    if (m3.c1.x != 11) begin
      $display("ERROR: m3.c1.x should be 11, got %0d", m3.c1.x);
      $stop;
    end
    if (m3.c2.x != 22) begin
      $display("ERROR: m3.c2.x should be 22, got %0d", m3.c2.x);
      $stop;
    end
    s3 = new();
    vary3 = 0;
    if (s3.randomize() != 1) $stop;
    p3 = s3.x;
    for (int i = 0; i < 20; i++) begin
      if (s3.randomize() != 1) $stop;
      if (s3.x != p3) vary3 = 1;
      p3 = s3.x;
    end
    if (!vary3) begin
      $display("ERROR: standalone same-type x stuck");
      $stop;
    end

    // Scenario 4: owner with a global constraint AND its own size constraint.
    a4 = new();
    if (a4.randomize() != 1) $stop;
    if (a4.c.x != 5) begin
      $display("ERROR: a4.c.x should be 5, got %0d", a4.c.x);
      $stop;
    end
    if (a4.arr.size() != 4) begin
      $display("ERROR: a4.arr.size() should be 4, got %0d", a4.arr.size());
      $stop;
    end
    foreach (a4.arr[i]) if (a4.arr[i] == 0) $stop;  // Elements random

    // Scenario 5: sub-objects replaced after a randomize().
    a5 = new();
    a5.check();
    a5.c = new();
    a5.b.c = new();
    a5.check();
    a5.b = new();
    a5.check();
    a5_copy = new a5;
    a5_copy.c = new();
    a5_copy.check();

    // Scenario 6: the derived class randomized with an inline constraint, then the middle one.
    l6 = new();
    if (l6.randomize() with {l > 0;} != 1) $stop;
    if (!(l6.c.x inside {[100 : 119]}) || !(l6.st.a inside {[20 : 29]}) || l6.l == 0) $stop;
    b6 = new();
    repeat (20) begin
      if (b6.randomize() != 1) $stop;
      if (!(b6.c.x inside {[100 : 119]}) || !(b6.st.a inside {[20 : 29]})) begin
        $display("ERROR: inherited constraint not applied: %0d %0d", b6.c.x, b6.st.a);
        $stop;
      end
    end

    // Scenario 7: owner with a global constraint AND its own two-solve array.
    a7 = new();
    repeat (5) begin
      if (a7.randomize() != 1) $stop;
      if (a7.c.x != 5 || a7.arr.size() != 3 || a7.arr[0] != 0 || a7.arr[2] != 2) begin
        $display("ERROR: a7 c.x=%0d arr=%p", a7.c.x, a7.arr);
        $stop;
      end
    end

    // Scenario 8: sizes of sub-objects' arrays.
    a8 = new();
    repeat (5) begin
      if (a8.randomize() != 1) $stop;
      if (a8.a.arr.size() != 2 || a8.a.arr[0] != 7 || a8.a.arr[1] != 8
          || a8.b.arr.size() != 4 || a8.b.q.size() != a8.n || a8.d.arr.size() != 3
          || a8.d.arr[0] != 2 || a8.d.arr[2] != 4) begin
        $display("ERROR: a8 a.arr=%p b.arr=%p b.q=%p n=%0d d.arr=%p", a8.a.arr, a8.b.arr,
                 a8.b.q, a8.n, a8.d.arr);
        $stop;
      end
    end
    a8.b.q = '{1, 2};
    a8.b.q.rand_mode(0);
    if (a8.randomize() != 1) $stop;
    if (a8.n != 2 || a8.b.q.size() != 2) $stop;
    a8.b.q = {};
    if (a8.randomize() != 0) $stop;
    if (a8.b.q.size() != 0) $stop;
    b8 = new();
    if (b8.randomize() with {
          c.arr.size() == 2;
          foreach (c.arr[i]) c.arr[i] == i + 7;
        } != 1)
      $stop;
    if (b8.c.arr.size() != 2 || b8.c.arr[0] != 7 || b8.c.arr[1] != 8) $stop;

    // Scenario 9: reductions of sub-objects' arrays.
    a9 = new();
    repeat (5) begin
      if (a9.randomize() != 1) $stop;
      a9.check();
    end
    a9.c.arr = '{3, 4, 5};
    a9.c.arr.rand_mode(0);
    if (a9.randomize() != 1) $stop;
    if (a9.c.arr != '{3, 4, 5} || a9.s != 12) $stop;
    a9.check();
    b9 = new();
    if (b9.randomize() with {
          c.q.size() == 2;
          c.q.sum() == 9;
        } != 1)
      $stop;
    if (b9.c.q.size() != 2 || b9.c.q.sum() != 9) $stop;

    // Scenario 10: sizes of arrays reached through a non-rand handle.
    a10 = new();
    if (a10.randomize() with {n == b.c.arr.size();} != 1) $stop;
    if (a10.n != 5 || a10.b.c.arr.size() != 5) $stop;
    if (a10.randomize() with {n == a10.b.c.arr.size();} != 1) $stop;
    if (a10.n != 5 || a10.b.c.arr.size() != 5) $stop;

    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
