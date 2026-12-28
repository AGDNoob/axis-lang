# Optimizations

This page describes what the optimizer does and in which order. How SSA form works and how to write a pass is on the [next page](09-ssa-ir-architecture.md).

Version 1.3.1 had removed many passes because they changed what programs calculate, or did nothing. Version 1.4.0 has new ones in their place. Every one of them is there because it makes some program measurably faster or smaller.

## Levels

| Level | What it means |
| --- | --- |
| `-O0` | No optimization. Only jumps that lead nowhere new and code that is never reached are removed. |
| `-O1` | All passes that do not make the program larger. Small functions are inlined. |
| `-O2` | The default. More functions are inlined, also recursive ones into themselves. Loops with up to 8 iterations become straight code. The starts of loops are aligned. |
| `-O3` | Loops over arrays do four iterations at once, loops with up to 16 iterations become straight code, larger functions are inlined. The program can grow a lot. |
| `-Os` | As small as possible: functions are only inlined if that saves code, nothing is aligned. |

Between `-O0` and `-O1` is by far the largest step. [Benchmarks](../Benchmarks.md) has the numbers for all levels.

**Scripts** do not have levels. They are always optimized like `-O1`, but every function on its own: nothing is inlined, and calls stay calls. That takes a few milliseconds for a usual script. A script with more than about 6,000 lines is not optimized, so that it still starts at once.

No level changes what a program does. Overflow wraps around, a division by zero is reported, and output comes in the same order. The only exception is code that the language does not define: an index outside of an array can hit other memory at one level than at another.

## Order of the Passes

```text
whole program   parameters without a copy → inlining
each function   tail calls → clean jumps → loop inversion → variables to temps
  SSA form      constants → copies → arithmetic → equal values → known loads → unused code
                (short loops are unrolled here, then the line above runs again)
                loop invariants → induction variables → multiplications → order
  flat IR       clean jumps → conditional moves → unused code → dead stores
                → clean jumps → smaller stack frame
machine code    see "x64 Code Generation"
```

## The Whole Program

**Parameters without a copy** (`opt_params.c`). An array or field that is passed to a function is copied, so that the function cannot change the variable of its caller. With `update`, it is copied back at the end. The function works on the variable itself if nobody can see a difference: without `update` if it never changes its copy, with `update` if no other argument in any call belongs to the same variable. A function that reads one element of a large array does not copy all of it any more.

**Inlining** (`opt_inline.c`). The body of a function takes the place of its call. The pass works from the bottom of the call graph upwards and writes every function once, so long chains of calls are no problem. Functions that nobody calls any more are dropped. Limits for the size of the function, the caller and the whole program depend on the level.

**Tail calls** (`opt_tailcall.c`). A function whose last action is a call of itself becomes a loop.

## Jumps and Loops

**Clean jumps** (`opt_jumps.c`). A jump to a jump goes to its target at once, a jump to the next instruction goes away, and so does code that is never reached.

**Loop inversion** (`opt_loop.c`). The condition moves to the end of the loop. That saves one jump per iteration, and gives calculations a place where they can move to:

```text
top:                             top:
   condition                        condition
   jump to exit if false            jump to exit if false
   body                          body:
   jmp top                          body
exit:                               condition
                                    jump to body if true
                                 exit:
```

**Loop invariants** (`ssa_loop.c`). What has the same value in every iteration is calculated once, before the loop. This includes loads from memory that nothing in the loop writes to.

**Induction variables** (`ssa_steps.c`). In `b[k * 120 + j]`, the index grows by 120 in every iteration of a loop over `k`. The multiplication becomes an addition.

**Unrolling** (`opt_unroll.c`). A loop with a small, known number of iterations becomes straight code (`-O2` and `-O3`). At `-O3`, loops that access arrays do four iterations between two checks of their condition.

## Variables and Memory

**Variables to temps** (`opt_slots.c`). A variable, a member of a field or an array element with a constant index does not have to be in memory. It becomes a temp, which can live in a register. Copies of whole arrays and fields are taken apart. In memory stays what is accessed with a variable index, and what is passed to a function by address.

**Known loads** (`ssa_mem.c`). If the value of an element or member is known from a load or store before, it is not loaded again.

**Dead stores** (`opt_elim.c`). A store to memory that nothing reads any more is removed.

These passes, and the loop invariants, have to know which accesses can touch the same memory (`opt_alias.c`). AXIS has no pointers, so an address always belongs to one known variable, or to a parameter.

**Smaller stack frame** (`irmem.c`). Variables that are not in memory any more lose their place in the stack frame.

## Calculations

**Constants** (`ssa_opt.c`). Results that are always the same are calculated by the compiler, also if they are only constant because a condition always has the same result.

**Copies and equal values** (`ssa_opt.c`). Two calculations with the same operands have the same result. The second one is removed.

**Arithmetic** (`ssa_arith.c`). Simpler ways to the same result, for example:

| Source | Becomes |
| --- | --- |
| `x * 8` | a shift |
| `x * 10` | shifts and additions |
| `x / 10`, `x % 10` | a multiplication and shifts instead of a division, which takes several times as long |
| `x % 10 == 0` | one multiplication and one comparison |
| `x + 3 - 1` | `x + 2` |
| `a[i + 1]` | an access with the offset 4 bytes, without the addition |

A division by a variable stays a division: only that can report a division by zero.

**Value ranges** (`ssa_range.c`). Inside of `while i < n:`, `i + 1` cannot overflow. In `x % 8` with an `x` that is never negative, the remainder is just the lowest 3 bits. This is not a pass of its own, the others ask for it.

**Conditional moves** (`opt_select.c`). If both ways after a condition only choose a value, no jump is needed. Minimum, maximum and absolute value end up like this:

```text
when a > m:                  cmp   ecx, eax
    m = a                    cmovg eax, ecx
```

A jump costs a lot when the CPU guesses its direction wrong. With random data, an absolute value or a sum with a condition is about five times as fast without it. With data that is easy to predict, the jump would have been a little faster.

**Order** (`ssa_place.c`). A result that is only needed in one of the ways after a condition is calculated there. Between a calculation and the next one that waits for it goes one that does not have to wait.

**Unused code** (`ssa_opt.c`, `opt_elim.c`). Calculations whose result nobody reads are removed. A division that could report an error stays.

## What Is Not There

- **Vector instructions (SIMD).** gcc processes four or eight numbers at once in simple loops over arrays. That is where it is still clearly faster.
- **Values in two places.** A value has one register for its whole life, or none. In a loop with more values than registers, some are in memory even where a register is free for a while.
- **Optimization between scripts and their functions.** See [Script Mode](../guide/10-script-mode.md).

Tail merging and live range splitting, which existed before version 1.3.1, did not come back. Address mode selection and the detection of minimum and maximum are not passes of their own any more: the code generator and the conditional moves do that.

## How Correctness Is Tested

- Every program in `code/tests/` runs at all five levels and has to print the same.
- For version 1.4.0, random programs ran at all levels on Windows and Linux. Their output was compared with a model of the language written in Python.
- The compiler itself runs with checks for memory errors and undefined behaviour (ASan, UBSan).

## Next

[SSA-IR Architecture](09-ssa-ir-architecture.md)
