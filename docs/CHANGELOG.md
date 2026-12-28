# Changelog

All notable changes to the AXIS programming language will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

---

## [1.4.0] - 2026-12-28

Multiple files are finally here. Programs also run about three times as fast, and can be compared with GCC in a new benchmark suite. All programs should be rebuilt with this version.

### Added

- Programs with several files. `export` in front of a function, field or enum makes it available to other files; `import geometry.axis` uses it as `geometry.length2`, `import length2 from geometry.axis` as `length2`. `as` gives a file or a name another name. Everything without `export` is private to its file
- Imports are paths that start at the folder of the importing file: `import shapes/circle.axis`, `import ../common/text.axis`. Files can import each other
- `axis check` checks all imported files too, and shows the file name for every error. A file that is only imported can be checked without a `main()` function
- `axis check --unused` warns about unused imports
- `axis check --stdin path/file.axis` reads the text of the file from standard input, for editors with unsaved text
- Constructors work in all expressions: `p = Vec2(1, 2)`, `line.to = Vec2(3, 4)`, `Vec2(1, 2).x`. Before, only declarations, arguments and other constructors could have them
- The default value of a member can call a function: `id: i32 = next_id()`
- Enums with `i64` or `u64` can have values above 32 bits
- New guide chapters: Multiple Files, and a tutorial that builds a program with several files step by step. Everything new is marked in the guide
- New example: `31_multiple_files/`
- New optimizer passes ([list](technical/08-optimizations.md)):
  - Arrays and fields are not copied for a function call if nobody can see the difference
  - Variables, members of fields and elements with a constant index are kept in registers
  - Divisions and remainders by constants use multiplications and shifts
  - Loads whose value is already known are left out, and loads that do not change move in front of the loop
  - Indices that grow with a loop variable are added up instead of multiplied
  - Loops with few iterations become straight code (`-O2`), loops over arrays do four iterations at once (`-O3`)
  - Minimum, maximum, absolute value and similar choices need no jump
  - A long `match` jumps through a table
  - Recursive functions are inlined into themselves (`-O2`), and return early without saving registers
- 28 more benchmarks in `code/benchmarks/`, with 8, 16, 32 and 64 bit numbers. `bench.py` measures all of them, and `axis2c.py` translates them to C for a fair comparison with gcc

### Changed

- Programs are much faster: on average 3.1 times as fast as with v1.3.1, for 32 benchmarks at `-O2`. [Benchmarks](Benchmarks.md) has all numbers, also in comparison with gcc
- Programs are smaller: the machine code of these benchmarks has 61 % fewer bytes
- New register allocator and code generator: values stay in registers across calls, there is no frame pointer, and functions only save the registers that they use
- The optimization levels are different things now: `-O1` keeps the program small, `-O2` (default) is made for speed, `-O3` can make the program much larger, `-Os` makes it as small as possible
- Scripts are optimized too, as far as it takes no noticeable time: every function on its own, and nothing in scripts with more than about 6,000 lines. The `-O` flags still have no effect on them
- The compiler is faster and needs less memory: 18 test programs with about 20,000 lines take 0.1 to 1.2 seconds at `-O2`, most of them less than 0.3. Version 1.3.1 could not build 11 of them, because it needed more than 20 seconds or 3 GB of memory
- The script cache compares the contents of the script and of all files it imports. Before, it compared the time of the last change
- A syntax error gives one message, not one for every line below it. After 20 of them, the compiler stops
- `axis file.axis` says so if the file does not exist. Before, it asked for the name of an output file first
- The smallest number divided by -1 is the smallest number again, as for all other calculations that are too large. Before, the program crashed
- These mistakes are compile errors now, before they built a program that crashed or calculated with wrong values:
  - Arrays and variables that need more than the 8 MB of a program. The size of an array was cut off to 32 bits
  - Enum values that do not fit into the type of the enum
  - `syscall`, which is not supported yet
  - An array literal alone in a line. Only `axis check` accepted it
- `update x as type` between types like `i32` and `u32`, where none can hold all values of the other, is a compile error in a branch or loop if `x` is declared outside of it. `y: u32 = copy x as u32` works everywhere

### Removed

- Optimizer passes that nothing needs any more: load-store elimination and spill cache on machine code, linear scan register allocation, peephole and redundant instruction elimination, phi elimination

### Fixed

- A negative number in a comparison or calculation with an unsigned type was not converted to that type
- `update x as type` in a branch or loop: `x` lost its value if the branch did not run, and changes in a loop were lost in the next round. Now `x` has the larger one of the types below the branch, and in the whole loop
- `update p as type` for an `update` parameter: the variable of the caller got a wrong value
- Programs with long chains of functions that call each other, about 1,000 of them, made the compiler slow and could use up all memory
- `axis check` crashed after the error message for a wrong `mode` line, for example `mode skript`
- The compiler crashed with very long or deeply nested expressions. They work up to 5,000 operators in a row and 1,000 levels of parentheses, and are an error above
- Programs with large arrays full of numbers, or with many thousand texts, took very long to compile
- A script could not start on Windows if it was changed while it was still running, and sometimes if it was started several times at once
- Files and folders with names in other languages could not be opened on Windows
- A comment in the last line without a line break was an error
- Files that start with a byte order mark (BOM), as some Windows editors write it, were rejected. For UTF-16 there is an error message that says so
- The mode of a file was not found if long comments stood above it
- `axis check` reported `Undefined variable` for every use of a variable in a script if only its declaration was wrong
- `-2147483648` was an `i64`, although it fits into an `i32`
- `--dump-ast` printed `%%` instead of `%`

---

## [1.3.1] - 2026-12-24

Bug fix release. Programs built by v1.3.0 crashed on Windows, and several optimizer passes changed what programs do. All scripts and programs should be rebuilt with this version.

### Added

- `alias` for a second name of the same variable: `y: i32 = alias x`. Works with arrays and field instances too
- `const` in front of field types (`const Player: field:`), enum types and single members. This was announced for v1.3.0, but was a syntax error
- Warning if a number does not fit into the type of its variable
- 170 tests that check output and error messages, next to the 300 that check the exit code
- CI builds and runs all tests on Windows, and runs them on Linux with sanitizers

### Changed

- Assignment copies the value: `y: i32 = x` and `y: i32 = copy x` do the same. The v1.3.0 documentation described an alias, but the compiler always made a copy
- `const c: i32 = x` is allowed if `x` is mutable, because `c` is a copy
- `input()` reads one whole line. Text with spaces is no longer cut off on Windows, several calls in a row work on Linux, and `12abc` is not accepted as a number
- `-O1`, `-O2` and `-Os` run the same passes at the moment, `-O3` inlines more
- `axis check` always checks types too. Before, it only did so with `--unused`, `--dead` or `--all`, and said OK to programs that did not compile
- Script mode and compile mode share one IR generator
- `main()` cannot have parameters, and `range()` cannot have the step 0
- Cached scripts have the compiler version in their name, so an update never runs programs built by an older version
- The compiler is much faster for large functions (100 loops in one function: 6.6 s before, 0.03 s now)

### Removed

- Optimizer passes that changed program behaviour: scalar replacement, switch lowering, min/max/abs detection, tail merging, flat-IR LICM, loop unrolling, register promotion, induction variable strength reduction and elimination
- Optimizer passes that did nothing or repeated other passes: SSA induction variable simplification, SSA loop strength reduction, SSA loop unrolling, loop rotation, address mode selection, live range splitting, NOP alignment
- The benchmarks run at about the same speed without them: two are 1 ms slower, two are slightly faster

### Fixed

- **Windows**: every compiled program crashed on start, because the stack was not aligned
- **Windows**: functions with large local arrays crashed
- **Windows**: the division by zero message goes to stderr, as on Linux
- **Linux**: string concatenation crashed
- **Scripts**: enums, fields and functions without a return type did not compile
- **Scripts**: a function called `main` ran instead of the script, and a script with nothing but functions ran the last one
- **Exit code**: `main()` without a return type ended with a random exit code, now with 0
- **Types**: negative results were printed as large positive numbers, for example `4294967293` for `-7 / 2`; large unsigned values were compared, divided, shifted and printed as signed ones; `i8`, `i16`, `u8` and `u16` did not wrap; numbers beyond 32 bits were cut off
- **Fields**: default values were ignored in arrays and nested fields, and `b: P = copy a` filled `b` with the default values
- **Optimizer**: wrong results in constant folding and propagation, value numbering, loop-invariant code motion, load and store elimination, copy propagation, if-conversion, range analysis and loop inversion
- **Optimizer**: division by some constants, such as 7, was wrong for large values
- **Optimizer**: a division by zero could be removed instead of being reported
- **Code generator**: values in registers were lost during calls and string operations, and with more values than registers
- **Compiler**: no longer crashes after the error message if the output file cannot be written, or if `axis build` is used on a script
- **Compiler**: no longer hangs on functions that only call each other, and no longer crashes on tail calls in large functions
- **Build**: files are rebuilt when a header changes
- **Build**: the prebuilt Linux compiler `axcc/axis` crashed on start, because git changed its line endings

---

## [1.3.0] - 2026-03-30

### Added

- Parity with GCC '-O1' performance on all benchmarks (Fibonacci, Prime Count, GCD Stress); beats Python 3.12 (19x-21x faster)
- `@name` syntax to tag loops for targeted `stop @name` / `skip @name` from nested scopes; syntax: `@outer while condition:`, `@search for i in range(0, n):`, `@main repeat:`
- `stop @name` breaks the named loop; `skip @name` continues to the next iteration of the named loop
- Loop flags supported on `while`, `repeat`, and `for`; unflagged loops are unaffected
- Duplicate flag names and unknown flag references are rejected at compile time
- Loop flags supported in both script mode (`axis run`) and compile mode (`axis build`)
- `const` keyword for immutable variables; values are read-only after initialization
- Scalars: `const x: i32 = 42`
- Arrays: `const arr: (i32; 3) = [1, 2, 3]`
- Enums: `const Color: enum:` makes the entire enum constant; individual variants can also be `const`
- Fields: `const Player: field:` makes the entire field including members and subfields constant; individual members can also be `const`
- `const` prevents reassignment, compound assignment (`+=`, `-=`, …), index mutation, and field mutation
- Passing a `const` variable as an `update` parameter is a compile error
- New example: `21_constants.axis`
- String concatenation with `+` operator in compile mode: `greeting: str = "Hello, " + name`
- String comparison with `==` and `!=` in compile mode: `when name == "Alice":`
- Runtime stubs `__axis_str_concat` and `__axis_str_eq` added to PE and ELF backends
- `copy ... as` and `update ... as` for explicit type casting between integer types
- Widening cast: `copy x as i64` — sign-extension for signed types, zero-extension for unsigned
- Narrowing cast: `update x as i8` — truncation with a compiler warning
- `bool ↔ integer` casting is a compile error
- No-op casts between equal-size types are eliminated by the compiler
- Variable assignment `x: i32 = y` creates an alias (shared storage) — no keyword required
- `x: i32 = copy y` creates an independent copy instead of an alias
- Aliases inherit the constness of their source; a `const` alias of a mutable variable is a compile error
- Array index access in declarations and assignments requires `copy`: `x: i32 = copy arr[0]`; `x: i32 = arr[0]` is a compile error
- Array elements cannot be aliased, only copied
- `for` loops copy array elements implicitly — no `copy` keyword needed in loop body
- Direct array access in expressions (`writeln(arr[0])`, `if arr[1] > 0:`) does not require `copy`
- `input()` function for explicit, type-safe user input
- `x: i32 = input("Prompt: ")` — reads an integer and displays the prompt
- `s: str = input()` — reads a line with no prompt; prompt argument can be a string literal or variable
- `{var}_input_failed()` returns `bool` to check if the preceding `input()` call failed — e.g. `x_input_failed()`
- `const` variables with `input()` are a compile error
- `input()` supported in PE and ELF backends (scanf/printf runtime stubs)
- `--dump-ast` flag for compile mode — prints the full AST via dedicated `ast_dump.c` module
- ANSI color escape sequences in error messages with TTY detection — disabled when stderr is piped
- Return-path analysis: compiler rejects functions missing a `return` on any code path
- 7 new edge-case test programs: division edge cases, integer bounds, string escapes, field access, and error paths

### Removed

- `read()`, `readln()`, `readchar()`, and `read_failed()` removed — replaced by `input()` and `{var}_input_failed()`
- `give` keyword removed — use `return` instead

### Changed

- `opt.c` monolith split into 8 focused sub-files (`opt_fold.c`, `opt_elim.c`, `opt_flow.c`, `opt_loop.c`, `opt_mem.c`, `opt_inline.c`, `opt_promote.c`, `opt_backend.c`)
- `gen_instr()` refactored from single 500-line function into 5 category helpers
- All `malloc`/`realloc`/`calloc` calls replaced with `xmalloc`/`xrealloc`/`xcalloc` wrappers that abort on OOM (62 call sites)
- GVN hash table upgraded from fixed 1024 slots to dynamic resizing
- Removed 5 dead 32-bit-only emit helpers from x64 backend (superseded by width-aware `_w` variants)

### Fixed

- **pe.c**: `.rdata` section now has WRITE flag — `input()` runtime stubs write to `.rdata` (scanf buffer, input_failed flag), causing ACCESS_VIOLATION when read-only
- **ssa.c**: Lost-copy problem in SSA destruction — parallel-copy insertion prevents overwritten phi sources
- **ssa.c**: Liveness analysis didn't cross basic-block boundaries — incorrect register allocation
- **ssa_opt.c**: GVN hash collisions with fixed 1024 slots caused missed optimizations on large functions
- **irgen.c**: Enum bounds check missing — out-of-range values accepted silently
- **x64.c**: Unsigned comparisons used signed condition codes — wrong results for large unsigned values
- **x64.c**: `cmp reg, 0` for unsigned replaced with `test reg, reg`
- **lexer.c**: `strtoull` ERANGE not checked — integer literal overflow silently wrapped
- **error.c**: ANSI escape codes emitted unconditionally — garbled output when piped to file
- **main.c**: No file size validation — could attempt to allocate arbitrary memory on malformed input
- **main.c**: Path buffer overflow on long file paths — bounded with `PATH_MAX` check
- **pe.c / elf.c**: Duplicate string literals not deduplicated — wasted `.rdata`/`.rodata` space
- **pe.c**: Import table entry count off-by-one — harmless but technically incorrect header
- **x64.c**: `emit_imul_ri3` used 32-bit encoding for 64-bit multiply — produced wrong results for `i64` IMUL operations
- **irgen.c**: `type_size()` did not resolve enum type names to underlying integer type — enum variables received wrong allocation size
- **irgen.c**: Field default values not emitted when constructor call has fewer arguments than struct members
- **opt_loop.c**: LICM used only the first back-edge to determine loop body — missed stores between multiple back-edges after jump threading, causing incorrect hoisting

---

## [1.2.1] - 2026-03-16

### Added

- 32-bit native arithmetic: all integer operations encoded as native 32-bit x86 instructions (matching `i32` width)
- Peephole optimizer pass (redundant instruction elimination)
- Copy propagation pass
- Function inlining (small leaf functions)
- Loop-Invariant Code Motion (LICM)
- Loop unrolling for small fixed-count loops

### Changed

- Improved codegen for Prime Count benchmark (~GCC `-O0` parity) and GCD Stress benchmark
- Improved Fibonacci benchmark runtime (~1.11× vs GCC `-O0`, previously ~1.3×)
- Binary sizes reduced (Fibonacci: 2.5 KB → 2.0 KB) via shorter 32-bit instruction encoding

### Fixed

- **x64.c**: Parameter offset for argument 5+ was wrong (`16 + i*8` instead of `16 + (i-4)*8`) — functions with 5+ args read garbage from stack
- **x64.c**: Division by zero caused CPU exception #DE without error message — now caught
- **x64.c**: MEMCPY loop used hardcoded jump offsets — fragile, replaced with label-based jumps
- **lexer.c**: Indent stack overflow only protected by `assert()` — buffer overflow in release builds
- **lexer.c**: `strtoull(buf, NULL, 0)` didn't recognize `0b` prefix — all binary literals evaluated to 0
- **lexer.c**: Mixed tabs/spaces in indentation not detected — unpredictable indent behavior
- **lexer.c**: Tab character incremented column by 1 only — wrong error positions with tabs
- **irgen.c**: Logical NOT returned operand size instead of 1 byte — garbage in upper bytes of bool result
- **irgen.c**: Comparisons (`==`, `!=`, `<`, ...) returned operand size instead of 1 byte — wrong result size
- **irgen.c**: Store size derived from value instead of variable — potential size mismatch
- **irgen.c**: For-loop variable size derived from expression instead of type — potential size mismatch
- **parser.c**: `copy` used `parse_expression()` instead of `parse_unary()` — wrong operator precedence
- **semantic.c**: `update` parameter accepted immutable variables — violated mutability guarantee
- **semantic.c**: Duplicate enum variant names/values not detected — invalid code accepted
- **semantic.c**: Built-in `read`/`readln`/`readchar` didn't check argument count — e.g. `read(1,2,3)` accepted
- **semantic.c**: `match` on enum didn't check for exhaustiveness — missing variants not detected
- **semantic.c**: Array element type fell back to `i32` silently — hid type errors
- **semantic.c**: Copy-parameter mutability not enforced — feature incomplete
- **pe.c**: `SizeOfCode` used file-aligned instead of virtual sizes — PE header technically incorrect
- **pe.c**: `.rdata` section had WRITE flag — W^X violation (security)

---

## [1.2.0] - 2026-03-13

### Added

- AXCC optimization pipeline (constant folding, DCE, strength reduction, load-store elimination, CMP+branch fusion)
- Linear-scan register allocation across all 16 x86-64 GP registers
- Differentiated `copy.compile` (inline loop) vs `copy.runtime` (`REP MOVSB`) codegen
- `axis check` command with `--dead`, `--unused`, `--all` flags
- Script mode skips optimizer passes for faster compile times

### Changed

- Benchmark performance improved 1.1–1.7× over v1.1.0 (within 10–30% of GCC `-O0`)
- New docs: `08-optimizations.md`, `12-check-command.md`
- Updated docs: `05-arrays.md`, `06-x64-codegen.md`, `11-compile-mode.md`

---

## [1.1.0] - 2026-03-12

### Added

- Enums with configurable underlying type (`enum u8:`, etc.), auto-increment and explicit values
- Match statements with wildcard `_` pattern
- Function parameters in compile mode (Windows x64 calling convention, 5+ args on stack, `update` modifier)
- Windows PE executable generation for compile mode (`--pe` / `--elf` flags)
- AXCC — complete rewrite of compile mode backend in C (IR-based pipeline, zero dependencies)
- Copy modes: `copy.runtime` (fast execution) vs `copy.compile` (fast compilation)
- Compound assignment operators (`+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=`)
- For loops with `range()` and array iteration
- Logical operators `and`, `or`, `not` with short-circuit evaluation
- Improved error messages with file, line, column, and source context

### Changed

- Updated README and documentation

---

## [1.0.2-beta] - 2026-01-18

### Added

- Dual-mode execution: `mode script` (Python transpilation) and `mode compile` (native x86-64 ELF64)
- Source transpiler (`transpiler.py`) for fast cross-platform execution
- CLI commands: `axis check`, `axis info`, `axis update`
- 20 example programs in `examples/`
- I/O functions: `write()`, `writeln()`, `read()`, `readln()`, `readchar()`, `read_failed()`
- String type with escape sequences, boolean type with `True`/`False`
- Unary `-` operator, `//` and `#` comments
- Full integer support (`i8`–`i64`, `u8`–`u64`), bitwise operators
- Windows/macOS uninstallers

### Changed

- Simplified architecture: removed interpreter/bytecode VM, replaced with transpiler
- Renamed `tets.py` → `assembler.py`
- Reorganized installers into `installer/` folder

### Removed

- `ast_compiler.py`, `interpreter.py`, `bytecode_vm.py`
- Old `tests/` folder (replaced by `examples/`)
- Cache system

### Fixed

- `ExprStatement` handling in transpiler
- Arithmetic right shift (`sar`) for signed types
- Jump relaxation for large conditional jumps
- Negative literal handling for `i8`/`i16`
- Installer file lists

---

## [1.0.1-beta] - 2026-01-14

### Added

- Type system: `i8`–`i64`, `u8`–`u64`, `ptr`, `bool`
- Variables: `let` (immutable), `let mut` (mutable)
- Control flow: `when`/`else`, `while`, `stop`, `skip`
- Functions with typed parameters and return values
- Arithmetic and comparison operators
- Compilation pipeline: Tokenizer → Parser → Semantic Analyzer → Code Generator → Assembler
- ELF64 and raw binary output formats
- VS Code extension for syntax highlighting
- Linux installer scripts

### Known Limitations

- Linux x86-64 only
- Limited function parameter support
- No standard library, optimization passes, or debug info

---

## [1.0.0-beta] - 2026-01-12

Initial beta release of the AXIS programming language.
