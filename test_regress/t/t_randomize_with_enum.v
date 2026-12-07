// DESCRIPTION: Verilator: Verilog Test module
//
// This file ONLY is placed under the Creative Commons Public Domain
// SPDX-FileCopyrightText: 2026 Antmicro
// SPDX-License-Identifier: CC0-1.0

// verilog_format: off
`define stop $stop
`define checkd(gotv,expv) do if ((gotv) !== (expv)) begin $write("%%Error: %s:%0d:  got=%0d exp=%0d\n", `__FILE__,`__LINE__, (gotv), (expv)); `stop; end while(0);
`define checkinrange(gotv,minv,maxv) do if (((minv) > (gotv)) || ((maxv) < (gotv))) begin $write("%%Error: %s:%0d: got=%0d min=%0d max=%0d\n", `__FILE__,`__LINE__, (gotv), (minv), (maxv)); `stop; end while(0);
// verilog_format: on

typedef enum bit [3:0] {
  ONE,
  TWO,
  THREE,
  FOUR,
  FIVE
} enum_t;

typedef enum bit [3:0] {
  A = 1,
  B = 5,
  C = 9
} sparse_t;

class withConstraint;
  rand enum_t e;

  constraint c {e != ONE;}
endclass

class withoutConstraint;
  rand enum_t e;
  rand enum_t f;
endclass

class withOtherConstraint;
  rand sparse_t e;
  static rand sparse_t s;
  rand bit [7:0] x;

  constraint c {x > 3;}

  function int randomizeStatic();
    return randomize() with {s != A;};
  endfunction
endclass

typedef enum bit [39:0] {
  WA = 40'h1,
  WB = 40'h80_0000_0005,
  WC = 40'hff_0000_0000
} wide_t;

class withArrays;
  rand sparse_t fixed[3:1];
  rand sparse_t multi[2][3];
  rand sparse_t dyn[];
  rand sparse_t sized[];
  rand sparse_t que[$];
  rand sparse_t assoc[int];
  rand sparse_t uniq[3];
  rand sparse_t reduced[3];
  rand wide_t wide[2];

  constraint c {
    fixed[2] != A;
    multi[1][2] != A;
    foreach (dyn[i]) dyn[i] != A;
    sized.size() == 3;
    foreach (sized[i]) sized[i] != A;
    foreach (que[i]) que[i] != A;
    foreach (assoc[i]) assoc[i] != A;
    unique {uniq};
    reduced.or() != 4'hd;
    wide[0] != WA;
  }

  function new();
    dyn = new[3];
    que = '{A, A, A};
    assoc[3] = A;
    assoc[70] = A;
  endfunction
endclass

class withoutConstraintArray;
  rand sparse_t a[3];
endclass

typedef struct {
  rand sparse_t e;
  rand sparse_t a[2];
  rand wide_t w;
  rand bit [3:0] x;
} fields_t;

typedef struct {
  rand fields_t inner;
  rand sparse_t f;
} nested_t;

class withStructs;
  rand fields_t s;
  rand fields_t fixed[2];
  rand fields_t dyn[];
  rand nested_t n;

  constraint c {
    s.e != A;
    s.a[0] != A;
    fixed[1].e != A;
    foreach (dyn[i]) dyn[i].x > 3;
    n.inner.e != A;
  }

  function new();
    dyn = new[2];
  endfunction
endclass

class withoutConstraintStruct;
  rand fields_t s;
endclass

module t;
  withConstraint wc;
  withoutConstraint woc;

  initial begin
    int rand_result;
    wc = new;
    woc = new;

    repeat (20) begin
      rand_result = wc.randomize();
      `checkd(rand_result, 1);
      `checkinrange(int'(wc.e), int'(TWO), int'(FIVE));

      rand_result = woc.randomize();
      `checkd(rand_result, 1);
      `checkinrange(int'(woc.e), int'(ONE), int'(FIVE));

      rand_result = (wc.randomize() with {e != TWO;});
      `checkd(rand_result, 1);
      `checkinrange(int'(wc.e), int'(THREE), int'(FIVE));

      rand_result = (woc.randomize() with {e != ONE;});
      `checkd(rand_result, 1);
      `checkinrange(int'(woc.e), int'(TWO), int'(FIVE));
      `checkinrange(int'(woc.f), int'(ONE), int'(FIVE));

      rand_result = (woc.randomize() with {
        e != ONE;
        f != ONE;
      });
      `checkd(rand_result, 1);
      `checkinrange(int'(woc.e), int'(TWO), int'(FIVE));
      `checkinrange(int'(woc.f), int'(TWO), int'(FIVE));
    end

    // Test: Enums constrained only by the with clause, in a class with other constraints
    begin
      automatic withOtherConstraint oc = new;
      sparse_t v;
      repeat (20) begin
        rand_result = (oc.randomize() with {e != A;});
        `checkd(rand_result, 1);
        `checkd(oc.e inside {B, C}, 1);

        rand_result = oc.randomizeStatic();
        `checkd(rand_result, 1);
        `checkd(oc.s inside {B, C}, 1);

        rand_result = std::randomize(v) with {v != A;};
        `checkd(rand_result, 1);
        `checkd(v inside {B, C}, 1);
      end
    end

    // Test: A non-enum variable named as an enum randomized before
    begin
      bit [3:0] v;
      rand_result = std::randomize(v) with {v == 7;};
      `checkd(rand_result, 1);
      `checkd(v, 7);
    end

    // Test: Arrays of enums
    begin
      automatic withArrays ac = new;
      automatic withoutConstraintArray woac = new;
      repeat (20) begin
        rand_result = ac.randomize();
        `checkd(rand_result, 1);
        `checkd(ac.fixed[2] inside {B, C}, 1);
        `checkd(ac.multi[1][2] inside {B, C}, 1);
        `checkd(ac.wide[0] inside {WB, WC}, 1);
        `checkd(ac.wide[1] inside {WA, WB, WC}, 1);
        foreach (ac.fixed[i]) `checkd(ac.fixed[i] inside {A, B, C}, 1);
        foreach (ac.multi[i, j]) `checkd(ac.multi[i][j] inside {A, B, C}, 1);
        foreach (ac.dyn[i]) `checkd(ac.dyn[i] inside {B, C}, 1);
        `checkd(ac.sized.size(), 3);
        foreach (ac.sized[i]) `checkd(ac.sized[i] inside {B, C}, 1);
        foreach (ac.que[i]) `checkd(ac.que[i] inside {B, C}, 1);
        foreach (ac.assoc[i]) `checkd(ac.assoc[i] inside {B, C}, 1);
        foreach (ac.uniq[i]) `checkd(ac.uniq[i] inside {A, B, C}, 1);
        foreach (ac.reduced[i]) `checkd(ac.reduced[i] inside {A, B, C}, 1);

        rand_result = woac.randomize() with {a[0] != A;};
        `checkd(rand_result, 1);
        `checkd(woac.a[0] inside {B, C}, 1);
        foreach (woac.a[i]) `checkd(woac.a[i] inside {A, B, C}, 1);
      end
    end

    // Test: Arrays of enums whose elements are constrained only by the array size
    begin
      sparse_t sd[];
      sparse_t sq[$];
      repeat (20) begin
        rand_result = std::randomize(sd, sq) with {
          sd.size() == 3;
          sq.size() == 2;
        };
        `checkd(rand_result, 1);
        `checkd(sd.size(), 3);
        `checkd(sq.size(), 2);
        foreach (sd[i]) `checkd(sd[i] inside {A, B, C}, 1);
        foreach (sq[i]) `checkd(sq[i] inside {A, B, C}, 1);
      end
    end

    // Test: Enum fields of structs
    begin
      automatic withStructs sc = new;
      automatic withoutConstraintStruct wocs = new;
      repeat (20) begin
        rand_result = sc.randomize();
        `checkd(rand_result, 1);
        `checkd(sc.s.e inside {B, C}, 1);
        `checkd(sc.s.a[0] inside {B, C}, 1);
        `checkd(sc.s.a[1] inside {A, B, C}, 1);
        `checkd(sc.s.w inside {WA, WB, WC}, 1);
        `checkd(sc.fixed[0].e inside {A, B, C}, 1);
        `checkd(sc.fixed[1].e inside {B, C}, 1);
        foreach (sc.dyn[i]) `checkd(sc.dyn[i].e inside {A, B, C}, 1);
        `checkd(sc.n.inner.e inside {B, C}, 1);
        `checkd(sc.n.f inside {A, B, C}, 1);

        rand_result = wocs.randomize() with {s.e != A;};
        `checkd(rand_result, 1);
        `checkd(wocs.s.e inside {B, C}, 1);
        `checkd(wocs.s.w inside {WA, WB, WC}, 1);
      end
    end

    // Test: An enum with rand_mode off keeps a value the enum does not name
    begin
      automatic withConstraint fc = new;
      fc.e = enum_t'(9);
      fc.e.rand_mode(0);
      rand_result = fc.randomize();
      `checkd(rand_result, 1);
      rand_result = fc.randomize() with {e != TWO;};
      `checkd(rand_result, 1);
      `checkd(fc.e, 9);
    end

    $write("*-* all finished *-*\n");
    $finish;
  end
endmodule
