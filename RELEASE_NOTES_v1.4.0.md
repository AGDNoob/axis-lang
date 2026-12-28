# AXIS v1.4.0 — The Multi-File Update

**Philosophy:** "Think in values, compile to metal"

---

## 💭 Developer Note

It is finally here: an AXIS program can have more than one file.

I have been announcing this since around v1.1.0. For v1.3.0 it was even on the plan as one of the big features, and then it did not make it. So until today, the only way to use a function in two programs was to copy it. If you have been waiting for this: thank you for your patience.

The wait was good for something. The old plan was a simple include, which throws the names of all files into one pot. What you get now is better: every file decides with `export` what others can see, and everything else stays private. You see in the code where a name comes from, two files can use the same name for different things, and files can even import each other. You still start only one file, and you still get one binary. No linker, no build system, no project file.

There is a [tutorial](docs/guide/14-tutorial-multiple-files.md) that takes you from one file to a program with several files and folders, step by step.

The second big part of this release is speed. v1.3.1 threw out many optimizer passes because they changed what programs calculate. That made AXIS correct, but not fast. The optimizer, the register allocator and the code generator have been written again since then, this time with a check for every assumption. On average, programs run 3.1 times as fast as with v1.3.1, and their machine code is 61 % smaller.

I also wanted to know where AXIS really stands, so there is a new benchmark suite with 32 programs that compares AXIS with GCC in a fair way. AXIS is 12 % behind `gcc -O2` on Linux and 7 % on Windows. Some programs are far behind, because AXIS has no vector instructions yet. The [benchmarks](docs/Benchmarks.md) show those too.

And there are bug fixes. More than 50,000 random programs were built at all levels, and compared with a model of the language that says what the right result is.

**Please rebuild your programs with this version.** They get faster, and v1.3.1 had bugs that gave wrong results.

---

## 🚀 What's New

### Multiple Files, Finally

Write `export` in front of what other files can use, and `import` where you need it.

`geometry.axis`:

```axis
export Vec2: field:
    x: i32 = 0
    y: i32 = 0

export func length2(v: Vec2) -> i32:
    return square(v.x) + square(v.y)

func square(n: i32) -> i32:
    return n * n
```

`main.axis`, in the same folder:

```axis
mode script

import geometry.axis

v: geometry.Vec2 = geometry.Vec2(3, 4)
writeln(geometry.length2(v))    // 25
```

That is all. You start `axis main.axis` as always, and the compiler finds the other files on its own.

#### Five Ways to Import

| Import | Use |
| ------ | --- |
| `import geometry.axis` | `geometry.length2(v)` |
| `import geometry.axis as geo` | `geo.length2(v)` |
| `import Vec2, length2 from geometry.axis` | `length2(v)` |
| `import length2 as squared from geometry.axis` | `squared(v)` |
| `import ../common/text.axis` | `text.headline()` |

#### What You Can Rely On

- **Private by default.** Functions, fields and enums can be exported. Everything without `export` belongs to its file, so two files can both have a private function `square`.
- **Paths that always work.** A path starts at the folder of the file with the `import` line. It does not matter where you run `axis`.
- **Every file is loaded once.** Files can import each other, and a field is the same type everywhere.
- **Both modes.** Scripts and standalone binaries can import the same files. Imported files do not need a `mode` line.
- **No cost.** The optimizer sees the whole program. A small function from another file is inlined like one from the same file.
- **Old programs keep working.** `import`, `export` and `from` are only keywords where they make sense. Variables with these names are still allowed.

If something is wrong, the message says what to write instead:

```text
  File "main.axis", line 3
    import geometry
           ^
  Error: write 'import geometry.axis', with the ending of the file
```

#### Where to Start

- [Tutorial: A Program With Several Files](docs/guide/14-tutorial-multiple-files.md) — build one yourself, step by step
- [Multiple Files](docs/guide/13-imports.md) — all rules, and what the error messages mean
- [`31_multiple_files`](code/examples/31_multiple_files/) — a finished example

### A New Optimizer

| What it does | Why it helps |
| ------------ | ------------ |
| Variables, members and elements live in registers | Most programs hardly touch the memory any more |
| Arrays and fields are only copied for a call if somebody could see the difference | Reading one element of a large array does not copy all of it |
| Divisions by constants become multiplications and shifts | A division is one of the slowest instructions of a CPU |
| Known values are not loaded again, and loads move in front of the loop | Less work in every iteration |
| `b[k * 120 + j]` is added up instead of multiplied | The same |
| Short loops become straight code (`-O2`), loops over arrays do four iterations at once (`-O3`) | Fewer jumps |
| Minimum, maximum and similar choices need no jump | The CPU cannot guess wrong |
| A long `match` jumps through a table | One jump instead of a chain of comparisons |
| Recursive functions are inlined into themselves (`-O2`) | Fewer calls |

The register allocator and the code generator are new too. Values stay in registers across calls, and a function only saves the registers that it uses.

How the optimizer knows that a change is safe, and in which order everything runs, is written down in [Optimizations](docs/technical/08-optimizations.md).

### The Optimization Levels Mean Something

In v1.3.1, `-O1`, `-O2` and `-Os` did exactly the same. Now they are different:

| Level | What it is for |
| ----- | -------------- |
| `-O0` | No optimization |
| `-O1` | Fast, without making the program larger |
| `-O2` | The default, made for speed |
| `-O3` | Fastest loops over arrays, the program can grow a lot |
| `-Os` | As small as possible |

A program calculates the same at every level.

### Scripts Are Fast Too

Scripts are optimized now, but only as far as you do not notice it when they start. The first run of a script with 200 lines takes about a millisecond longer than before, one with 2,000 lines about 11. A script with more than about 6,000 lines is not optimized at all, so that it starts at once.

What it brings, in milliseconds on Linux:

| Script | v1.3.1 | v1.4.0 |
| ------ | -----: | -----: |
| Sieve of Eratosthenes | 185 | **23** |
| Matrix Multiplication | 189 | **29** |
| Fields as Parameters | 287 | **46** |
| Bubble Sort | 191 | **38** |
| Digit Sums | 195 | **51** |
| Recursive Fibonacci | 195 | **136** |

A script that has not changed starts from the cache, as before. The cache now looks at the contents of the script and of all files that it imports, not at the time of the last change.

### Constructors Everywhere

`Vec2(3, 4)` worked in declarations and as an argument. Now it works wherever a value of the field does:

```axis
Vec2: field:
    x: i32 = 0
    y: i32 = 0

p: Vec2 = Vec2(3, 4)
p = Vec2(p.y, p.x)
writeln(p.x)                // 4
writeln(Vec2(5, 6).y)       // 6

points: (Vec2; 10)
points[2] = Vec2(7)
writeln(points[2].x)        // 7
```

### Smaller Things

- The default value of a member can call a function: `id: i32 = next_id()`.
- Enums with `i64` or `u64` can have values above 32 bits.
- `axis check` checks imported files too, and shows the file for every error. A file that is only imported does not need a `main()` function.
- `axis check --unused` also finds imports that nobody uses.
- `axis check --stdin path/file.axis` reads the text from standard input. The VS Code extension uses this, so it finds mistakes before you save.
- The VS Code extension knows `import`, `export` and `from`. An error in an imported file is shown at the line that imports it.

---

## 🐛 Bug Fixes

### Bug #1: `update x as type` in a Branch or Loop (Critical)

**Symptom:** The variable lost its value if the branch did not run:

```axis
x: i32 = 7
when x > 100:
    update x as i64
writeln(x)          // v1.3.1: 0, now: 7
```

In a loop, all changes were lost in the next round.

**Root Cause:** The new type got a new place in memory. The value was only written there if the cast really ran, but all code below read it from there.

**Fix:** Below the branch, and in the whole loop, `x` has the larger one of its types and keeps its value on every path. If no type can hold both, as with `i32` and `u32`, it is a compile error.

### Bug #2: Negative Numbers and Unsigned Types (Critical)

**Symptom:** `y == -56` was `False` for a `u8` with the value 200, although -56 is 200 in this type.

**Root Cause:** The number was not converted to the type of the other side.

### Bug #3: The Smallest Number Divided by -1 (High)

**Symptom:** The program crashed. In 32 bits, `-2147483648 / -1` is one too large for an `i32`, and the CPU stops the program for that.

**Fix:** The result wraps around, as for every other calculation that gets too large: it is `-2147483648` again, and the remainder is 0. Programs that divide by a variable check for it, which costs no measurable time.

### Bug #4: Mistakes That the Compiler Did Not See (High)

These programs were built, and then crashed or calculated with wrong values. Now they are compile errors:

| Program | v1.3.1 |
| ------- | ------ |
| `a: (i32; 4294967297)` | An array with one element, everything else was written over other memory |
| Variables with more than 8 MB together | Crashed on start, without a message |
| `High = 200` in an `enum i8` | The value was -56 |
| `syscall(...)` | Crashed, it is not supported yet |

### Bug #5: The Compiler Crashed or Never Finished (High)

| Program | v1.3.1 | v1.4.0 |
| ------- | ------ | ------ |
| Thousands of operators or parentheses in one expression | Crashed | Works up to 5,000 operators in a row and 1,000 levels of parentheses, above it is an error |
| 2,500 functions, each one calls the next | Too much memory | 0.2 s |
| 5,000 loops in one function | Too much memory | 0.3 s |
| A `match` with 10,000 cases | Too much memory | 1.2 s |
| 400 arrays with 500 numbers each | 5.0 s | 0.5 s |

### Bug #6: Scripts That Are Already Running (Medium)

**Symptom:** If you changed a script while it was still running and started it again, Windows said `cannot write '__axcache__\...'`. Starting the same script several times at once failed sometimes.

**Fix:** The new program gets a name of its own first, and then takes the place of the old one.

### Bug #7: Files That Could Not Be Read (Medium)

| File | v1.3.1 |
| ---- | ------ |
| In a folder with a name in another language (Windows) | Could not be opened |
| Ends with a comment and no line break | `unexpected character` |
| Starts with a byte order mark, as some Windows editors write it | `unexpected character` |
| Has long comments above the `mode` line | A script was built as a program |

A file in UTF-16 still does not work, but now the message says why.

### Smaller Fixes

| Area | What was wrong |
| ---- | -------------- |
| Syntax errors | One mistake gave an error for every line below it. Now it is one message |
| Missing file | `axis file.axis` asked for the name of the output file before it said that the file does not exist |
| `update p as type` | The variable of the caller got a wrong value if `p` was an `update` parameter |
| `-2147483648` | Was an `i64`, although it fits into an `i32` |
| `axis check` | Crashed after the error message for a wrong `mode` line. Accepted an array literal alone in a line. If the declaration of a variable was wrong, every line of a script that used it was reported too |
| `--dump-ast` | Printed `%%` instead of `%` |

---

## 📊 Benchmarks

Linux, `-O2`, in milliseconds. These are the four programs from the older release notes, all versions measured on the same machine:

| Benchmark | v1.2.0 | v1.3.0 | v1.3.1 | **v1.4.0** |
| --------- | -----: | -----: | -----: | -----: |
| Recursive Fibonacci | 290 | 145 | 146 | **50.9** |
| Prime Count | 34.2 | 19.7 | 21.5 | **19.6** |
| Nested Loops | 343 | 93.5 | 89.1 | **88.8** |
| GCD Stress | 32.2 | 13.1 | 14.2 | **13.0** |

Three of them hardly show anything new, because they spend their time in divisions that nobody can remove. That is one reason for the new suite: 32 programs with arrays, fields, strings, recursion and all sizes of numbers. A script translates each of them to C, statement by statement, so nobody can write a better or worse version.

Average of all 32 programs, `gcc -O2` is 100 %, less is better:

| Level | AXIS, Linux | GCC, Linux | AXIS, Windows | GCC, Windows |
| ----- | ----------: | ---------: | ------------: | -----------: |
| `-O0` | 340 % | 291 % | 309 % | 262 % |
| `-O1` | 117 % | 112 % | 111 % | 110 % |
| `-O2` | 112 % | 100 % | 107 % | 100 % |
| `-O3` | 105 % | 98 % | 100 % | 100 % |
| `-Os` | 117 % | 128 % | 111 % | 124 % |

Where AXIS still loses, it is mostly because of vector instructions: Matrix Multiplication or Array of Fields take two to three times as long as with GCC.

| Size and time | AXIS | GCC |
| ------------- | ---: | --: |
| Finished program, Linux | 4.0 KB | 14.1 KB |
| Finished program, Windows | 2.8 KB | 21.1 KB |
| Compile time per program at `-O2`, Linux | 2.4 ms | 41.2 ms |
| Compile time per program at `-O2`, Windows | 7.3 ms | 200 ms |

[Benchmarks](docs/Benchmarks.md) has every single number, how they were measured, and how you can measure them yourself.

---

## 🗑️ Removed

Some optimizer passes that the new ones make unnecessary: load-store elimination and spill cache on machine code, linear scan register allocation, peephole and redundant instruction elimination, phi elimination.

---

## 🔒 Tests and CI

- **707 tests at 5 levels** make 3,535 runs, 237 tests more than in v1.3.1. All of them pass on Windows and Linux.
- **45 tests of the command line** are new. They check what a single program cannot show: imports, the script cache, `axis check`, unusual files and very long programs.
- **Random programs**: more than 50,000 of them, spread over all levels. A model of the language in Python says what they have to print, so a mistake is found even if all levels make it.
- **Both installers** are tested with every push.

---

## 📚 Updated Documentation

- **`docs/guide/14-tutorial-multiple-files.md`** — New: a tutorial for programs with several files
- **`docs/guide/13-imports.md`** — New chapter: Multiple Files
- **`docs/guide/`** — Everything that is new is marked with "New in v1.4.0", and [Getting Started](docs/guide/01-getting-started.md#new-in-v140) has a list of it
- **`docs/guide/06-fields.md`** — New section: constructors
- **`docs/guide/08-operators.md`** — Overflow, division by zero, and types after an `update ... as` in a branch
- **`docs/guide/10-script-mode.md`** — How scripts are optimized, and what the cache compares
- **`docs/guide/12-cli.md`** — What the `-O` levels are for, new flags of `axis check`
- **`docs/Benchmarks.md`** — The new benchmark suite
- **`docs/technical/`** — The chapters about the optimizer, the register allocator and the code generator describe the new ones
- **`code/examples/31_multiple_files/`** — An example with several files

---

## ⬆️ Updating From v1.3.1

Rebuild your programs. Scripts are rebuilt on their own the next time they run.

A few programs that v1.3.1 accepted are rejected now:

- Variables that need more than 8 MB together, and enum values that do not fit into their type
- `syscall`
- `update x as type` in a branch or loop, if no type can hold both the old and the new one. `y: u32 = copy x as u32` works everywhere

If you use `-O1`, `-O2` or `-Os` in a build script, have a look at the [levels](#the-optimization-levels-mean-something), they do different things now.

---

## 🎉 Summary

AXIS v1.4.0 brings what was announced long ago, and a lot of speed on top:

- **Multiple files, finally.** `import` and `export` split a program into files, without any setup.
- **3.1 times as fast** as v1.3.1 on average, with 61 % less machine code.
- **Close to GCC**: 12 % behind `gcc -O2` on Linux and 7 % on Windows, with a compiler that needs a few milliseconds.
- **Scripts are optimized**, and still start at once.
- **Constructors** work in every expression.
- **Better messages** for syntax errors, missing files, and mistakes that used to crash.
- **237 new tests**, and more than 50,000 random programs.

The compiler is still one small binary with no dependencies outside the C standard library.

*Think in values, compile to metal.*
