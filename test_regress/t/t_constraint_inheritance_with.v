// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain
// SPDX-FileCopyrightText: 2024 Antmicro
// SPDX-License-Identifier: CC0-1.0

`define check_rand(cl, field, constr, cond) \
begin \
   automatic longint prev_result; \
   automatic int ok; \
   if (!bit'(cl.randomize() with { constr; })) $stop; \
   prev_result = longint'(field); \
   if (!(cond)) $stop; \
   repeat(9) begin \
      longint result; \
      if (!bit'(cl.randomize() with { constr; })) $stop; \
      result = longint'(field); \
      if (!(cond)) $stop; \
      if (result != prev_result) ok = 1; \
      prev_result = result; \
   end \
   if (ok != 1) $stop; \
end

typedef class C;

class D extends C;
  rand int z;
  constraint x_lt_y { x < y; }
endclass

class A;
  rand int x;
endclass

class B extends A;
  constraint x_gt_0 { x > 0; }
endclass

class C extends B;
  rand int y;
endclass

class E extends C;
  constraint x_gt_y { x > y; }
endclass

class Sub;
  rand bit [3:0] e;
endclass

class SubBase;
  rand Sub s;
  function new;
    s = new;
  endfunction
endclass

class SubDer extends SubBase;
  constraint e_gt_10 { s.e > 10; }
endclass

class SubDer2 extends SubDer;
  rand bit [3:0] z;
endclass

typedef class SubFwd;

class SubFwd2 extends SubFwd;
endclass

class SubFwd extends SubBase;
  constraint e_lt_5 { s.e < 5; }
endclass

class SubOwner extends SubBase;
  constraint e_gt_12 { s.e > 12; }
endclass

class SubSib1 extends SubOwner;
endclass

class SubSib2 extends SubOwner;
endclass

module t;
  initial begin
    automatic B b = new;
    automatic C c = new;
    automatic D d = new;
    automatic E e = new;
    automatic A a = b;
    `check_rand(a, a.x, x < 10, a.x > 0 && a.x < 10);
    `check_rand(c, c.x, x < 100, c.x > 0 && c.x < 100);
    `check_rand(c, c.y, x == 5, c.x == 5);
    `check_rand(d, d.x, z > x && z < y, d.x > 0 && d.x < d.y);
    `check_rand(d, d.y, z > x && z < y, d.x > 0 && d.x < d.y);
    `check_rand(e, e.x, x inside {[10:20]}, e.x inside {[10:20]} && e.x > e.y);
    `check_rand(e, e.y, x inside {[10:20]}, e.x inside {[10:20]} && e.x > e.y);
    begin
      // Constraint on an inherited rand sub-object, in a class and in its derived class
      automatic SubDer sd = new;
      automatic SubDer2 sd2 = new;
      `check_rand(sd2, sd2.z, z != 3, sd2.s.e > 10 && sd2.z != 3);
      repeat (10) begin
        if (!bit'(sd.randomize())) $stop;
        if (sd.s.e <= 10) $stop;
        if (!bit'(sd2.randomize())) $stop;
        if (sd2.s.e <= 10) $stop;
      end
    end
    begin
      // Same, with the derived class declared before its base class
      automatic SubFwd sf = new;
      automatic SubFwd2 sf2 = new;
      repeat (10) begin
        if (!bit'(sf.randomize())) $stop;
        if (sf.s.e >= 5) $stop;
        if (!bit'(sf2.randomize())) $stop;
        if (sf2.s.e >= 5) $stop;
      end
    end
    begin
      // Same, from sibling classes whose base class is never randomized
      automatic SubSib1 ss1 = new;
      automatic SubSib2 ss2 = new;
      repeat (10) begin
        if (!bit'(ss1.randomize())) $stop;
        if (ss1.s.e <= 12) $stop;
        if (!bit'(ss2.randomize())) $stop;
        if (ss2.s.e <= 12) $stop;
      end
    end
    $write("*-* All Finished *-*\n");
    $finish;
  end
endmodule
