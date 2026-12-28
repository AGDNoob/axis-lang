# AXIS v1.3.1 — Bugfix Update

**Philosophy:** "Think in values, compile to metal"

---

## 💭 Developer Note

v1.3.0 made AXIS more expressive, but it was not reliable. On Windows, every program it built crashed on start. On Linux, `writeln(-7 / 2)` printed `4294967293`, joining two strings crashed, and scripts that used enums, fields or functions without a return value did not compile at all. On top of that, some optimizer passes changed what a program does.

None of this was visible in the test suite. The 300 tests of v1.3.0 only compare exit codes, and the CI built a Windows `.exe` but never started it.

v1.3.1 fixes that. The type checker and the IR generator were reworked, every optimizer pass was checked, and the passes that could not be trusted are gone. There are 170 new tests that compare the actual output, and every push now runs all of them on Windows and Linux, at every optimization level.

There is one language change: assignment copies, and `alias` gives a variable a second name.

**If you use v1.3.0, please update and rebuild your programs.**

---

## 🚀 What's New

### Assignment Copies, `alias` Shares

The v1.3.0 documentation said that `y: i32 = x` makes `y` an alias of `x`. The compiler never did that, it always made a copy. Copying is what most languages do, so it is now the documented rule. If you want a real alias, you say so:

```axis
x: i32 = 10
y: i32 = x          // copy
z: i32 = alias x    // second name for x

x = 99
writeln(y)          // 10
writeln(z)          // 99
```

- `y: i32 = x` and `y: i32 = copy x` do the same.
- `alias` works with every type, including arrays and field instances.
- An alias of a `const` variable is `const` too. A `const` alias of a mutable variable is an error.
- `update x as type` is an error while `x` has an alias, because it changes the type of the variable.
- `const c: i32 = x` is allowed now if `x` is mutable, because `c` is a copy.
- `alias` is only a keyword in front of another name. Variables called `alias` keep working.

Array elements still need `copy`, as in v1.3.0: `x: i32 = copy arr[0]`.

### `const` Types and Members

`const Player: field:`, `const Color: enum:` and `const` members were announced for v1.3.0, but they were a syntax error. Now they work:

```axis
Item: field:
    const id: i32 = 0
    count: i32 = 0

item: Item = Item(7, 1)
item.count = 2      // OK
writeln(item.id)    // 7
```

A `const` member gets its value from the default, the constructor or a copy. After that, the compiler rejects every change:

```text
  Error: Cannot assign to const member 'id' of 'Item'
```

`const` in front of the type makes all members constant. This also covers array members, nested fields and compound assignments such as `+=`.

### `input()` Reads Whole Lines

`input()` now reads exactly one line on both platforms:

- On Windows, text is no longer cut off at the first space.
- Every call reads the next line. On Linux, a second `input()` could get nothing, because the first one had already taken its line.
- `12abc` is not accepted as a number, and `x_input_failed()` reports it correctly.

### `axis check` Always Checks Types

Without `--unused`, `--dead` or `--all`, `axis check` only looked at the syntax and said `OK` to programs that did not compile. It now always checks types as well. The flags only add warnings.

### Warnings for Numbers That Do Not Fit

If a number does not fit into the type of its variable, the compiler still cuts it off, but it tells you.

### One IR Generator for Both Modes

Script mode had its own copy of the IR generator, with its own bugs. Both modes now share one, so a script and a compiled program behave the same.

### Optimization Levels

| Level | What it does |
| ----- | ------------ |
| `-O0` | Only removes dead code |
| `-O1`, `-O2`, `-Os` | All optimizer passes. The three levels do the same at the moment |
| `-O3` | Like `-O2`, but inlines more functions |

All 470 tests pass at every level. In v1.3.0, `-O2`, `-O3` and `-Os` were marked as experimental. They no longer are.

Scripts are not optimized, so the `-O` flags have no effect on them. That was already the case in v1.3.0, but the guide said something else.

---

## 🗑️ Removed

### Optimizer Passes That Changed Programs

These passes made assumptions that they did not check:

- Scalar replacement, switch lowering, min/max/abs detection, tail merging
- Loop-invariant code motion on the flat IR (the SSA version stays)
- Loop unrolling, register promotion, induction variable strength reduction and elimination

### Optimizer Passes That Did Nothing

These were empty, or repeated what another pass already does:

- SSA induction variable simplification, SSA loop strength reduction, SSA loop unrolling
- Loop rotation, address mode selection, live range splitting, NOP alignment

The [benchmarks](#-benchmarks) show what this costs: almost nothing.

---

## 🐛 Bug Fixes

### Bug #1: Every Windows Program Crashed on Start (Critical)

**Symptom:** Every `.exe` built by v1.3.0, and every script on Windows, ended with an access violation.

**Root Cause:** The entry stub in `pe.c` reserved 48 bytes on the stack. That left the stack pointer misaligned for the calls into `msvcrt.dll`, which uses instructions that need 16-byte alignment.

**Fix:** The stub reserves 40 bytes. The CI now starts every compiled `.exe` instead of only building it.

### Bug #2: Negative and Large Numbers (Critical)

**Symptom:** Most integers were treated as `i32`, or printed as unsigned:

| Expression | v1.3.0 | v1.3.1 |
| ---------- | ------ | ------ |
| `writeln(-7 / 2)` | `4294967293` | `-3` |
| `i32`: `2147483647 + 1` | `2147483648` | `-2147483648` |
| `i8`: `127 + 1` | `128` | `-128` |
| `u16`: `65535 + 2` | `65537` | `1` |
| `u64`: `18446744073709551615` | `4294967295` | `18446744073709551615` |
| `u64`: `18446744073709551615 / 10` | `429496729` | `1844674407370955161` |

**Root Cause:** The type checker did not give every expression a type, and the IR did not know whether a value is signed.

**Fix:** Every expression has a type now, and the IR carries size and signedness down to the machine code.

### Bug #3: Scripts With Enums, Fields or Functions Did Not Compile (Critical)

**Symptom:** `fatal: type_size: unknown type 'Color'`. The same happened with field types, and with every function that has no return type.

**Fix:** Script mode uses the same IR generator as compile mode.

### Bug #4: The Optimizer Changed What Programs Do (Critical)

**Symptom:** Wrong results at `-O1` and above. For example, `2147483645 / 7` gave `306783378` instead of `306783377`, and functions with `update` parameters could crash.

**Fix:** The passes listed under [Removed](#%EF%B8%8F-removed) are gone, and the ones that stay were corrected. The table [below](#optimizer) lists every fix.

### Bug #5: String Concatenation Crashed on Linux (High)

**Symptom:** `"Hello, " + name` ended with a segmentation fault.

**Root Cause:** One instruction in the runtime stub in `elf.c` was missing a byte, so the processor read the rest of the loop wrong.

### Bug #6: Field Defaults and Copies (High)

**Symptom:** Fields inside of arrays and inside of other fields started with `0` instead of their default values. `b: P = copy a` filled `b` with the default values instead of the values of `a`.

**Fix:** Defaults and copies cover all members, at any depth.

### Bug #7: Large Local Arrays Crashed on Windows (High)

**Symptom:** A function with a big local array crashed.

**Root Cause:** Windows grows the stack page by page. A large frame skipped the guard page that triggers this.

**Fix:** The whole 8 MiB stack is committed at the start.

### Bug #8: Scripts Ran the Wrong Code (High)

**Symptom:** A script with a function called `main` ran only that function. A script with nothing but functions ran the last one. A script without any statements crashed on Windows.

**Fix:** A script always starts with its top-level code.

### Bug #9: Updates Did Not Reach Cached Scripts (High)

**Symptom:** After an update, scripts kept running the program that the old compiler had built.

**Fix:** The compiler version is part of the file name in `__axcache__/`. A script that is saved in the same second as its last run is rebuilt as well.

### Bug #10: Random Exit Code (Medium)

**Symptom:** `func main():` without a return type ended with whatever was left in a register.

**Fix:** The exit code is `0`. `main()` cannot have parameters, they were never filled with anything.

### Optimizer

| Pass | What was wrong |
| ---- | -------------- |
| Constant folding | Ignored size and signedness, so constants gave other results than the same calculation at run time |
| Constant propagation | Kept a constant although a second path brought another value |
| Value numbering | Merged different calculations into one, because sizes and constants beyond 32 bits were not compared |
| SSA destruction | Copies ran on the wrong path and were only 4 bytes wide |
| SSA dead code | Removed a division by zero instead of reporting it |
| SSA loop-invariant code motion | Missed blocks of nested loops, and ran divisions that the program never reached |
| Load elimination | Reused values that were only loaded inside of a branch, or that had changed since |
| Store elimination | Removed stores that a call or an array access still needed |
| Copy coalescing | Merged a loop variable with its next value while both were still in use |
| Parameter loading | Treated a parameter as loaded in the whole function after one conditional read |
| Division by constants | Signed division by 7, 29, 35 and others was off by one for large values. 64-bit values used the 32-bit method |
| Instruction scheduling | Moved instructions between the arguments of a call |
| Instruction combining | Combined operations of different sizes, or from different blocks |
| If-conversion | Overwrote a value before the condition had read it |
| Range analysis | Compared large unsigned values the wrong way round |
| Loop inversion | Lost loop values if the condition was long |
| Inlining | Never finished with functions that call each other |

### Code Generator

| Area | What was wrong |
| ---- | -------------- |
| Register allocation | Values were lost during string operations, and in loops with a write behind a branch |
| Parameters | A call could overwrite parameters that were still in registers |
| Stack frame | With more values than registers, some were stored below the stack pointer |
| Division by zero | The message goes to stderr on Windows, as on Linux |

### Compiler and Build

| Area | What was wrong |
| ---- | -------------- |
| Large numbers | `1 > 9281908373664045968` and `range(0, 4294967299)` cut off the second number |
| `range(a, b, 0)` | Ran forever, is an error now |
| Error handling | `axis build` crashed after the error message if the input was a script or the output could not be written |
| Tail calls | The compiler crashed on some functions that end by calling themselves |
| Speed | A function with 100 loops took 6.6 s to compile, now 0.03 s |
| Makefile | Files are rebuilt when a header changes |
| Prebuilt compiler | `axcc/axis` in the repository crashed on start, because git had changed bytes in it |

---

## 📊 Benchmarks

Linux, `-O2`, best of 12 runs, both versions measured in turns on the same machine:

| Benchmark | v1.3.0 | v1.3.1 |
| --------- | -----: | -----: |
| Recursive Fibonacci | 146.4 ms | 145.6 ms |
| Prime Count | 19.2 ms | 20.2 ms |
| Nested Loops | 94.2 ms | 91.8 ms |
| GCD Stress | 13.5 ms | 14.8 ms |

This is not a speed release. Two benchmarks are about 1 ms slower, the other two are slightly faster.

| Size | v1.3.0 | v1.3.1 |
| ---- | -----: | -----: |
| Compiled benchmark (Linux) | 4397 bytes | 4141 bytes |
| Compiler (Linux) | 317 KB | 285 KB |

---

## 🔒 Tests and CI

- **170 new tests** compare the output and the error messages of a program. Of these, 87 fail with v1.3.0 on Linux: 18 because they use `alias` or the new `const` rules, 69 because of bugs.
- **470 tests at 5 levels** make 2350 runs. All of them pass on Windows and Linux.
- **Windows CI** starts every compiled program. It uses the same test runner as Linux.
- **Sanitizers**: one more Linux job checks the compiler itself for memory errors and undefined behaviour.
- **Random programs**: several thousand generated programs were compared at all levels on both platforms. The bugs this found are part of the test suite, in the files that start with `bug_`.

---

## 📚 Updated Documentation

Every code sample of the guide was run, and every rule was compared with the compiler.

- **`docs/guide/02-variables-and-types.md`** — Assignment, `copy` and `alias`
- **`docs/guide/04-functions.md`** — Parameters are read-only without `copy` or `update`
- **`docs/guide/06-fields.md`** — New section: constant members
- **`docs/guide/09-io.md`** — How `input()` reads lines
- **`docs/guide/10-script-mode.md`** — Scripts are not optimized
- **`docs/guide/12-cli.md`** — `axis check` with its real output
- **`docs/technical/08-optimizations.md`**, **`09-ssa-ir-architecture.md`** — The passes that exist now
- **`code/examples/21_aliases.axis`** — Shows `alias`

---

## ⬆️ Updating From v1.3.0

Rebuild your programs. Scripts are rebuilt on their own the next time they run.

A few programs that v1.3.0 accepted are rejected now:

- `main()` with parameters
- `range()` with the step `0`

And some may print other results than before, because the old ones were wrong: negative numbers, `u64`, small integer types that overflow, and `input()` with spaces.

---

## 🎉 Summary

AXIS v1.3.1 makes v1.3.0 work the way it was meant to:

- **Windows works again.** Programs and scripts no longer crash on start.
- **Numbers are right.** Signed, unsigned, small and 64-bit integers calculate and print correctly.
- **Scripts can use the whole language**, including enums, fields and functions without a return value.
- **All optimization levels** pass every test, and none of them is experimental any more.
- **Assignment copies**, and `alias` shares.
- **`const`** works for field types, enum types and members.
- **`input()`** reads whole lines.
- **170 new tests** look at what a program prints, on Windows and Linux.

The compiler stays small: one 285 KB binary with no dependencies outside the C standard library.

*Think in values, compile to metal.*
