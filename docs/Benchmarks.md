# AXIS Benchmarks

How fast are programs that AXCC builds, compared with the version before and with gcc? The programs are small, and each one tests something else. All of them are in `code/benchmarks/`, in AXIS and in C.

- **CPU**: AMD Ryzen 5 5600X
- **System**: Ubuntu 24.04 in WSL2 on Windows 11
- **AXCC**: version 1.4.0, compared with 1.3.1
- **gcc**: 13.3.0. The C programs do the same as the AXIS programs, line by line. They are built with `-fwrapv`, because a number that gets too large wraps around in AXIS too
- **Method**: all variants of a program run in turns on the same core, at least three times each. The best processor time counts

---

## 1. Compile Mode

Time in milliseconds, less is better. AXCC with its default level `-O2`.

| Program | 1.3.1 | **1.4.0** | gcc `-O0` | gcc `-O2` |
| --- | ---: | ---: | ---: | ---: |
| Recursive Fibonacci | 145 | **50.6** | 164 | 53.3 |
| Prime Counting (trial division) | 20.2 | **18.0** | 19.5 | 18.0 |
| Nested Loop with Data-Dependent Computation | 88.8 | **87.9** | 229 | 88.6 |
| GCD Stress (Euclidean Algorithm) | 14.1 | **12.8** | 24.1 | 13.3 |
| Sieve of Eratosthenes | 55.5 | **22.3** | 53.7 | 26.4 |
| Bubble Sort | 92.0 | **32.2** | 77.0 | 162 |
| Small Functions | 213 | **132** | 289 | 174 |
| Array of Fields | 230 | **64.6** | 220 | 22.9 |
| Collatz Sequences | 274 | **143** | 304 | 152 |
| Matrix Multiplication | 94.6 | **28.8** | 97.8 | 12.7 |
| N-Queens | 97.9 | **36.8** | 54.0 | 35.5 |
| Virtual Machine | 298 | **90.3** | 207 | 77.1 |
| Digit Sums | 259 | **48.3** | 142 | 44.3 |
| Hashes and Pseudo Random Numbers | 120 | **94.7** | 155 | 95.1 |
| Heap Sort | 127 | **31.7** | 103 | 61.9 |
| Minimum, Maximum and Clamp | 211 | **53.7** | 644 | 22.8 |
| Fields as Parameters | 268 | **15.8** | 88.3 | 9.8 |
| Particles | 178 | **28.5** | 193 | 28.9 |
| Many Live Values | 44.0 | **28.6** | 72.1 | 23.5 |
| *Geometric mean* | 114 | **42.5** | 119 | 40.8 |

On average, the programs are **2.7 times as fast** as with version 1.3.1.

Compared with gcc `-O2`:

- In 11 of the 19 programs, AXCC is as fast or faster: loops, recursion, small functions, divisions, sorting. Bubble sort is the largest difference, because gcc uses vector instructions there and they do not pay off. Without them (`-fno-tree-vectorize`), gcc needs 43 ms
- N-Queens, digit sums, the virtual machine and the program with many live values are 4 to 22 % slower
- Array of fields, matrix multiplication and minimum/maximum are 2.3 to 2.8 times as slow. gcc calculates with several numbers at once there, AXCC has no vector instructions. Without them, gcc needs 48, 28 and 56 ms, AXCC 65, 29 and 54 ms
- Fields as parameters are 1.6 times as slow

### What They Test

| Program | Tests |
| --- | --- |
| Recursive Fibonacci (`bench1`) | function call overhead, recursion, stack management |
| Prime Counting (trial division) (`bench2`) | loops, modulo, comparison, branches |
| Nested Loop with Data-Dependent Computation (`bench3`) | loop efficiency, multiply, XOR, data dependency chain |
| GCD Stress (Euclidean Algorithm) (`bench4`) | function calls, while loops, modulo |
| Sieve of Eratosthenes (`bench5`) | array writes in simple loops, steps larger than 1 |
| Bubble Sort (`bench6`) | neighbouring array elements, compare and swap, unpredictable branches |
| Small Functions (`bench7`) | calls of very small functions (inlining), % by a constant |
| Array of Fields (`bench8`) | reading and writing members of fields in an array |
| Collatz Sequences (`bench9`) | i64 arithmetic, % 2 and / 2, unpredictable branches |
| Matrix Multiplication (`bench10`) | arrays in arrays, three nested loops, multiply and add |
| N-Queens (`bench11`) | recursion with small arrays as update parameters, array reads in conditions |
| Virtual Machine (`bench12`) | match with many dense cases in a loop, small arrays, unpredictable jumps |
| Digit Sums (`bench13`) | % 10 and / 10 with i64 and u32 |
| Hashes and Pseudo Random Numbers (`bench14`) | shifts, xor and multiplication with u32 and u64 |
| Heap Sort (`bench15`) | jumping array accesses, conditions with array elements, loops with stop |
| Minimum, Maximum and Clamp (`bench16`) | small functions with comparisons in a loop over an array (conditional moves) |
| Fields as Parameters (`bench17`) | functions with fields by value and with update parameters |
| Particles (`bench18`) | fields in fields in an array, reading and writing nested members |
| Many Live Values (`bench19`) | a function with 16 variables in use at the same time (more than registers) |

### Optimization Levels

Time in milliseconds, and the size of the machine code of all programs together.

| Program | `-O0` | `-O1` | `-O2` | `-O3` | `-Os` |
| --- | ---: | ---: | ---: | ---: | ---: |
| Recursive Fibonacci | 145 | 133 | 50.6 | 51.0 | 131 |
| Prime Counting (trial division) | 18.9 | 18.2 | 18.0 | 18.0 | 18.1 |
| Nested Loop with Data-Dependent Computation | 400 | 87.8 | 87.9 | 88.1 | 88.5 |
| GCD Stress (Euclidean Algorithm) | 13.6 | 12.8 | 12.8 | 12.8 | 12.8 |
| Sieve of Eratosthenes | 51.1 | 21.9 | 22.3 | 18.9 | 21.9 |
| Bubble Sort | 81.4 | 37.3 | 32.2 | 31.1 | 36.7 |
| Small Functions | 215 | 132 | 132 | 132 | 133 |
| Array of Fields | 158 | 64.2 | 64.6 | 57.0 | 65.1 |
| Collatz Sequences | 536 | 141 | 143 | 142 | 142 |
| Matrix Multiplication | 71.5 | 28.8 | 28.8 | 16.1 | 28.5 |
| N-Queens | 52.6 | 36.6 | 36.8 | 41.4 | 36.9 |
| Virtual Machine | 115 | 86.4 | 90.3 | 89.6 | 86.7 |
| Digit Sums | 179 | 48.5 | 48.3 | 48.3 | 49.0 |
| Hashes and Pseudo Random Numbers | 222 | 96.8 | 94.7 | 93.9 | 95.5 |
| Heap Sort | 117 | 31.3 | 31.7 | 31.5 | 31.1 |
| Minimum, Maximum and Clamp | 533 | 54.0 | 53.7 | 56.1 | 54.1 |
| Fields as Parameters | 118 | 21.7 | 15.8 | 15.6 | 22.1 |
| Particles | 136 | 28.5 | 28.5 | 28.1 | 28.3 |
| Many Live Values | 82.1 | 28.2 | 28.6 | 32.6 | 28.8 |
| *Geometric mean* | 116 | 45.6 | 42.5 | 41.0 | 45.7 |
| *Code, bytes* | 11,251 | 6,016 | 6,924 | 8,792 | 6,016 |

For comparison: version 1.3.1 at `-O2` had 18,067 bytes of code, gcc `-O2` has 8,829.

`-O3` helps programs that work on arrays, and some others get slower with it. `-Os` and `-O1` build the same code for these programs. For all 613 compile mode programs of the repository together, `-Os` is 1.4 % smaller than `-O1`, and `-O1` is 9 % smaller than `-O2`.

---

## 2. Script Mode

What matters for a script is the time until something happens: from `axis file.axis` to the first line on the screen, in milliseconds.

| Script | First run, 1.3.1 | First run, **1.4.0** | From the cache |
| --- | ---: | ---: | ---: |
| 200 lines, Linux | 1.8 | **3.1** | 0.8 |
| 2,000 lines, Linux | 8.7 | **20.0** | 1.1 |
| 5,000 lines, Linux | 23.1 | **47.4** | 1.3 |
| 10,000 lines, Linux | 58.8 | **45.2** | 1.9 |
| 200 lines, Windows | 26.2 | **27.5** | 15.8 |
| 2,000 lines, Windows | 51.9 | **62.8** | 15.4 |
| 5,000 lines, Windows | 80.3 | **94.3** | 16.0 |
| 10,000 lines, Windows | 137.7 | **125.1** | 16.1 |

Since 1.4.0, scripts are optimized during the first run. That costs up to 25 milliseconds in this table. Scripts with more than about 6,000 lines are not optimized, so that they start at once too.

What it brings, for programs that calculate for a while, in milliseconds. The last column is the same program in compile mode at `-O2`:

| Program | Script, 1.3.1 | Script, **1.4.0** | Compile mode, 1.4.0 |
| --- | ---: | ---: | ---: |
| Recursive Fibonacci | 195 | **136** | 51 |
| Sieve of Eratosthenes | 185 | **23** | 23 |
| Bubble Sort | 191 | **38** | 34 |
| Small Functions | 387 | **169** | 133 |
| Matrix Multiplication | 189 | **29** | 28 |
| Digit Sums | 195 | **51** | 49 |
| Minimum, Maximum and Clamp | 773 | **466** | 54 |
| Fields as Parameters | 287 | **46** | 16 |

Compile mode is faster if a program calls small functions very often. It looks at the whole program and puts them into the place of the call. In a script, every function is optimized on its own.

Two scripts compared with Python 3.12.3, which runs the same steps in its interpreter. The numbers only show how native code and an interpreter differ, they do not say which language is better:

| Program | AXIS script | Python |
| --- | ---: | ---: |
| Recursive Fibonacci `fib(38)` | 136 ms | 4,199 ms |
| Prime numbers up to 500,000 | 36 ms | 1,263 ms |

---

## 3. Compiler

Time to build large programs at `-O2` on Linux, in seconds. The compiler was stopped if it needed more than 20 seconds or 3 GB of memory:

| Program | Lines | 1.3.1 | **1.4.0** |
| --- | ---: | ---: | ---: |
| Mixed statements and functions | 2,018 | 0.65 | **0.03** |
| 3,000 small functions | 22,955 | 1.18 | **0.25** |
| 1,000 functions that call many others | 20,989 | 0.50 | **0.16** |
| 2,500 functions, each one calls the next | 20,003 | too much memory | **0.22** |
| 5 huge functions | 20,228 | 6.71 | **0.20** |
| 5,000 loops in one function | 20,006 | too much memory | **0.28** |
| A `match` with 10,000 cases | 20,011 | too much memory | **1.18** |
| 400 arrays with 500 numbers each | 2,205 | 4.99 | **3.50** |

18 programs with about 20,000 lines were tested. Version 1.3.1 could not build 11 of them, 1.4.0 builds all of them.

The compiler for Linux is one file with 419 KB (1.3.1: 300 KB): parser, optimizer, assembler and linker, without dependencies. "Hello, World!" becomes a file with 4.1 KB on Linux and 2.5 KB on Windows. With gcc it has 15.6 KB, and it needs the C library too.

---

## Notes

- The numbers show how the versions and compilers compare with each other, not how long a program takes on another computer.
- Version 1.3.1 was measured again for this page. Older versions of this page used another computer, so their numbers do not fit together with these.
- All variants of a program must print the same result, otherwise the measurement stops.
- Section 1 and the programs that calculate in section 2 use processor time, the start of a script uses the time on the clock.
