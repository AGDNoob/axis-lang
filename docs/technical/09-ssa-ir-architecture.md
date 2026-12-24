# SSA-IR Architecture

Most passes of the optimizer work on **SSA form** (static single assignment): every temp gets its value in exactly one place. Then a pass can look at that place and knows everything about the value, without searching through the function.

![The way of a function through the optimizer](img/ssa-tiers.svg)

## From Flat IR to SSA Form

The IR generator writes flat IR: a list of instructions with labels and jumps ([IR Generation](05-ir-generation.md)). `ssa_construct` in `ssa.c` turns it into SSA form:

1. **Basic blocks**: runs of instructions without jumps in between, and the edges that lead from one to another.
2. **Dominators**: block A dominates block B if every way to B leads through A. What A has calculated is known in B.
3. **Phis**: where two ways meet, a temp can have two values. A phi at the start of the block chooses the one that belongs to the way that was taken. They are only inserted where the value is still needed.
4. **Names**: every definition of a temp gets a number of its own.
5. **Loops**: an edge back to a block that dominates its start makes a loop.

```text
# flat IR                      # SSA form
    load_imm  i, 0             B0: i1 = 0
L1: cmp_lt    c, i, n          B1: i2 = phi(B0: i1, B2: i3)
    jz        c, L2                c1 = i2 < n
    add       i, i, 1              if not c1 goto B3
    jmp       L1               B2: i3 = i2 + 1
L2: ret       i                    goto B1
                               B3: ret i2
```

Before that, `opt_frame_to_temps` (`opt_slots.c`) has moved variables, members and elements from the stack frame into temps, so they get names as well.

`ssa_destruct` turns SSA form back into flat IR. Every phi becomes copies at the ends of the blocks before it. The register allocator gives most of these temps the same register, and the copies go away.

## Files

| File | Contents |
| --- | --- |
| `ssa.c` | SSA form: construction and destruction |
| `ssa_opt.c` | the order of all passes; constants, copies, equal values, unused code |
| `ssa_arith.c` | simpler arithmetic, division and multiplication by constants |
| `ssa_range.c` | which values a temp can have |
| `ssa_mem.c` | loads whose result is already known |
| `ssa_loop.c` | what does not change in a loop goes in front of it |
| `ssa_steps.c` | indices that grow with a loop variable |
| `ssa_place.c` | the place and order of calculations |
| `opt_params.c`, `opt_inline.c`, `opt_tailcall.c` | functions and their calls, on flat IR |
| `opt_jumps.c`, `opt_loop.c`, `opt_unroll.c`, `opt_select.c` | jumps and loops, on flat IR |
| `opt_slots.c`, `opt_elim.c`, `opt_alias.c`, `irmem.c` | variables in the stack frame, on flat IR |

[Optimizations](08-optimizations.md) describes what each pass does.

Some passes work on flat IR because it is simpler there. For example, unrolling copies the instructions of a loop. In flat IR a temp has the same name in all copies, so what comes after the loop does not have to know which copy was the last one.

## The Main Passes on SSA Form

**Constants** (`ssa_sccp`) assumes that every temp is constant and that no block is reached, and only gives that up where it finds a reason. So it also finds constants that depend on conditions, which depend on the constants.

**Equal values** (`ssa_gvn`) goes down the dominator tree and remembers every calculation. If the same one comes again, its result is already there.

**Unused code** (`ssa_adce`) marks what has an effect (output, stores, calls, returns, divisions that can fail) and everything that is needed for it. The rest goes.

**Arithmetic** (`ssa_arith`) looks at each instruction together with the ones that set its operands, until nothing gets simpler any more. A multiplication by a constant stays one until the very end, because other passes can do more with it. Then `ssa_expand_mul` replaces it by shifts and additions if they are faster.

## What the Passes Know

Two questions come up everywhere, and each one has its own module:

**Which values can a temp have?** `ssa_range.c` answers from the instruction that sets it, and from the conditions that must have been true to get to a block. `ssa_arith` needs this for example to know that `a[i + 1]` can use an offset: if `i + 1` could overflow, `a[(i + 1) % 2^32]` would be another element.

**Can two accesses touch the same memory?** `opt_alias.c` follows every address back to where it comes from. There are only two kinds: the address of a variable of this function, and one that was passed as a parameter. An address never leaves its variable, because an index outside of an array is not valid. Two elements of the same array are different if their distance cannot be a multiple of the step of the index.

This is easier than in a language with pointers. But `alias` variables and `update` parameters exist, so the same memory can still have two names.

## Time

Compiling must not take longer than linear time if that can be avoided, because scripts are compiled when they start. All passes for one function share one block of memory (an arena), which is emptied before the next function. Searches have limits: a pass that would have to look at thousands of instructions gives up instead.

`axis build file.axis -v` prints the functions and the number of instructions after the optimizer, and `--dump-ir` prints the IR after it.

## Writing a New Pass

1. Does it make a real program faster or smaller? Measure first, with the programs in `code/benchmarks/` or one of your own. A pass that changes nothing costs time and can be wrong.
2. Write down when it is correct. Overflow, the smallest number of a type, unsigned types, a loop that runs zero times and a division by zero are the usual places where it is not.
3. Add tests to `code/tests/` that fail if the condition is missing. `run_tests.py` runs them at all levels.
4. Add the call in `ssa_optimize_func` (`ssa_opt.c`).

## Navigation

← [Optimizations](08-optimizations.md)
