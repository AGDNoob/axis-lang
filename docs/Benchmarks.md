# AXIS Benchmarks

This document records the performance of AXCC (the AXIS compiler) on a set of
CPU-bound microbenchmarks. The goal is to make the language's behaviour
measurable and reproducible, not to claim a position against any other compiler.
GCC is used as a familiar reference point for native code, and CPython is used
as a reference for interpreted scripting.

- **CPU**: AMD Ryzen 5 5600X (consumer desktop), up to v1.3.1: AMD Ryzen 5 3500
- **OS**: WSL2 Ubuntu 24.04 on Windows 11, and Windows 11 itself
- **Method**: all variants of a program run in turns on one CPU core, 5 to 7 runs each, best time reported
- **AXCC Version**: v1.4.0
- **GCC Version**: GCC 13.3.0 (Linux), GCC 15.2.0 (Windows, MinGW-w64)
- **Python Version**: CPython 3.12.3

> **New CPU.** This document was measured on another computer before: the CPU was
> upgraded from a Ryzen 5 3500 to a Ryzen 5 5600X. The numbers here cannot be
> compared with the ones in
> [older versions of this document](https://github.com/AGDNoob/axis-lang/blob/v1.3.1/docs/Benchmarks.md),
> because a part of the difference would only come from the faster CPU. So all
> released versions since v1.1.0 were built and measured again on the new CPU, see
> [Progression across AXCC versions](#progression-across-axcc-versions).

---

## 1. AXCC Compile Mode vs GCC

Both compilers produce native x86-64 binaries from equivalent programs. Up to
v1.3.1, this section compared four programs with GCC `-O0`. Now there are 32
programs, and GCC runs at the same optimization levels as AXCC.

### What Makes the Comparison Fair

- **The same program.** A script (`code/benchmarks/axis2c.py`) translates every AXIS program to C, statement by statement. Nobody wrote a better or worse version by hand.
- **The same numbers.** Every variable has the same width in both languages: `i64` becomes `int64_t`, `u8` becomes `uint8_t`. GCC gets `-fwrapv`, because numbers that get too large wrap around in AXIS too.
- **The same result.** All variants of a program have to print the same, at every level. On Linux, the C programs also run with checks for undefined behaviour and memory errors.
- **One core.** Everything runs on the same CPU core, one after the other.

One difference is left: AXIS passes arrays to functions as a copy, C passes their address. At `-O0`, AXCC really makes these copies, so it does more work than GCC there. From `-O1` on, it leaves them out where nobody can see the difference.

### v1.4.0 Results

Time in milliseconds, less is better. Both compilers use `-O2`, which is the
default level of AXCC. A ratio below 1 means that the AXIS program is faster.

| Benchmark | AXCC, Linux | GCC, Linux | AXCC / GCC | AXCC, Windows | GCC, Windows | AXCC / GCC |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Recursive Fibonacci | 51.5 | 52.4 | 0.98 | 53.5 | 54.8 | 0.98 |
| Prime Counting (trial division) | 18.1 | 18.0 | 1.01 | 20.5 | 20.8 | 0.99 |
| Nested Loop with Data-Dependent Computation | 88.2 | 66.3 | 1.33 | 90.1 | 90.6 | 0.99 |
| GCD Stress (Euclidean Algorithm) | 12.8 | 13.2 | 0.98 | 15.4 | 16.0 | 0.96 |
| Sieve of Eratosthenes | 22.1 | 17.6 | 1.26 | 24.4 | 20.3 | 1.20 |
| Bubble Sort | 32.5 | 161 | 0.20 | 35.1 | 163 | 0.22 |
| Small Functions | 132 | 172 | 0.77 | 134 | 160 | 0.84 |
| Array of Fields | 64.4 | 21.6 | 2.97 | 67.6 | 28.9 | 2.34 |
| Collatz Sequences | 140 | 148 | 0.95 | 142 | 110 | 1.30 |
| Matrix Multiplication | 28.4 | 12.5 | 2.27 | 31.0 | 15.2 | 2.03 |
| N-Queens | 36.6 | 34.9 | 1.05 | 39.0 | 37.7 | 1.04 |
| Virtual Machine | 92.4 | 86.0 | 1.07 | 104 | 163 | 0.64 |
| Digit Sums | 48.3 | 42.8 | 1.13 | 51.5 | 47.8 | 1.08 |
| Hashes and Pseudo Random Numbers | 98.4 | 95.1 | 1.03 | 96.1 | 96.0 | 1.00 |
| Heap Sort | 34.8 | 63.3 | 0.55 | 36.3 | 64.9 | 0.56 |
| Minimum, Maximum and Clamp | 53.5 | 20.5 | 2.61 | 56.5 | 24.3 | 2.33 |
| Fields as Parameters | 15.4 | 12.0 | 1.28 | 18.7 | 13.6 | 1.37 |
| Particles | 27.8 | 24.1 | 1.15 | 32.0 | 28.0 | 1.14 |
| Many Live Values | 29.8 | 23.3 | 1.28 | 31.6 | 27.7 | 1.14 |
| CRC-32 | 46.2 | 46.3 | 1.00 | 49.1 | 50.1 | 0.98 |
| Game of Life | 38.3 | 35.5 | 1.08 | 42.3 | 39.3 | 1.08 |
| Edit Distance | 20.2 | 18.3 | 1.10 | 23.6 | 22.1 | 1.06 |
| Quicksort | 52.4 | 49.9 | 1.05 | 54.5 | 53.7 | 1.02 |
| Matrix Multiplication with i64 | 21.6 | 18.6 | 1.16 | 24.6 | 22.9 | 1.08 |
| Audio Filter | 29.4 | 7.8 | 3.79 | 31.9 | 10.3 | 3.10 |
| Binary Search | 172 | 255 | 0.68 | 159 | 243 | 0.65 |
| Knapsack | 27.1 | 27.7 | 0.98 | 30.1 | 30.8 | 0.98 |
| Mandelbrot Set | 17.0 | 19.0 | 0.90 | 19.8 | 21.8 | 0.91 |
| Determinants modulo a Prime | 7.9 | 7.9 | 1.00 | 10.6 | 11.3 | 0.94 |
| Fannkuch | 11.4 | 12.7 | 0.89 | 14.1 | 16.0 | 0.88 |
| Takeuchi Function | 27.2 | 32.7 | 0.83 | 30.2 | 34.1 | 0.88 |
| Counting Words | 123 | 49.4 | 2.48 | 126 | 51.2 | 2.47 |
| *Geometric mean* |  |  | *1.12* |  |  | *1.07* |

On average, programs built by AXCC take 12 % longer than with GCC on Linux, and
7 % longer on Windows. On Linux, 8 programs are more than 5 % faster than with
GCC, 7 are equal and 17 are slower. On Windows, it is 9, 9 and 14.

- **Vector instructions (SIMD)** make the largest difference. Array of Fields, Matrix Multiplication, Minimum/Maximum and the Audio Filter are 2 to 4 times as fast with GCC, because it calculates with several numbers at once. AXCC cannot do that yet. Without vector instructions (`-fno-tree-vectorize`), GCC needs 55, 33, 58 and 31 ms on Linux, AXCC 64, 28, 54 and 29 ms.
- **Counting Words** takes 2.5 times as long with AXCC. GCC turns the two range checks for small and capital letters into one.
- **Bubble Sort** is 5 times as fast with AXCC, but only because the vector instructions of GCC do not pay off there: without them, it needs 46 ms instead of 161. Without this program, AXCC would be 18 % behind on Linux and 12 % on Windows.

### Optimization Levels

Geometric mean of all 32 programs, GCC `-O2` is 100 %, less is better:

| Level | AXCC, Linux | GCC, Linux | AXCC, Windows | GCC, Windows |
| --- | ---: | ---: | ---: | ---: |
| `-O0` | 340 % | 291 % | 309 % | 262 % |
| `-O1` | 117 % | 112 % | 111 % | 110 % |
| `-O2` | 112 % | 100 % | 107 % | 100 % |
| `-O3` | 105 % | 98 % | 100 % | 100 % |
| `-Os` | 117 % | 128 % | 111 % | 124 % |

How far the levels are:

| Level | State | Why |
| --- | --- | --- |
| `-O0` | finished | It is not supposed to optimize anything. |
| `-O1` | finished | About as fast as GCC `-O1`. |
| `-O2` | mostly finished | A good default. What is missing most are vector instructions. |
| `-O3` | partly finished | 6 % faster than `-O2`, but with 44 % more machine code. N-Queens and Many Live Values get slower. |
| `-Os` | in progress | Almost the same size as `-O1`, GCC `-Os` saves a lot more. |

"Not finished" only means that programs could still be faster or smaller. They
calculate the same at every level.

<details>
<summary>All programs at all levels (AXCC, Linux, in milliseconds)</summary>

| Benchmark | `-O0` | `-O1` | `-O2` | `-O3` | `-Os` |
| --- | ---: | ---: | ---: | ---: | ---: |
| Recursive Fibonacci | 150 | 136 | 51.5 | 51.5 | 132 |
| Prime Counting (trial division) | 19.1 | 18.4 | 18.1 | 18.5 | 18.6 |
| Nested Loop with Data-Dependent Computation | 409 | 89.4 | 88.2 | 88.2 | 88.7 |
| GCD Stress (Euclidean Algorithm) | 13.9 | 12.8 | 12.8 | 12.8 | 12.8 |
| Sieve of Eratosthenes | 55.5 | 22.1 | 22.1 | 19.3 | 22.0 |
| Bubble Sort | 81.7 | 37.4 | 32.5 | 31.3 | 36.3 |
| Small Functions | 214 | 132 | 132 | 132 | 133 |
| Array of Fields | 163 | 64.5 | 64.4 | 56.6 | 63.9 |
| Collatz Sequences | 538 | 139 | 140 | 140 | 139 |
| Matrix Multiplication | 68.7 | 29.1 | 28.4 | 15.9 | 28.9 |
| N-Queens | 52.5 | 36.4 | 36.6 | 40.5 | 37.1 |
| Virtual Machine | 114 | 87.2 | 92.4 | 95.7 | 87.2 |
| Digit Sums | 179 | 48.5 | 48.3 | 47.9 | 48.4 |
| Hashes and Pseudo Random Numbers | 224 | 96.1 | 98.4 | 100 | 99.6 |
| Heap Sort | 119 | 35.1 | 34.8 | 34.0 | 32.6 |
| Minimum, Maximum and Clamp | 543 | 53.1 | 53.5 | 55.8 | 54.1 |
| Fields as Parameters | 117 | 21.5 | 15.4 | 15.4 | 21.5 |
| Particles | 135 | 28.6 | 27.8 | 28.1 | 28.3 |
| Many Live Values | 83.6 | 28.4 | 29.8 | 34.2 | 29.7 |
| CRC-32 | 56.5 | 46.2 | 46.2 | 46.9 | 46.0 |
| Game of Life | 78.7 | 40.2 | 38.3 | 37.6 | 38.0 |
| Edit Distance | 113 | 20.2 | 20.2 | 17.8 | 20.0 |
| Quicksort | 488 | 51.3 | 52.4 | 54.6 | 50.9 |
| Matrix Multiplication with i64 | 61.1 | 21.6 | 21.6 | 13.7 | 21.6 |
| Audio Filter | 106 | 28.9 | 29.4 | 14.0 | 28.6 |
| Binary Search | 47,570 | 180 | 172 | 176 | 174 |
| Knapsack | 78.8 | 27.3 | 27.1 | 21.5 | 27.7 |
| Mandelbrot Set | 41.8 | 17.1 | 17.0 | 17.1 | 17.3 |
| Determinants modulo a Prime | 13.3 | 7.8 | 7.9 | 7.9 | 7.9 |
| Fannkuch | 18.0 | 11.5 | 11.4 | 11.3 | 11.7 |
| Takeuchi Function | 34.8 | 29.7 | 27.2 | 27.7 | 29.6 |
| Counting Words | 212 | 112 | 123 | 112 | 112 |

Binary Search passes an array with 800 KB to a function 3 million times. At
`-O0`, every call copies it.

</details>

### Width of the Numbers

Time compared with GCC at the same level, Linux / Windows, less is better:

| Numbers | Programs | `-O1` | `-O2` | `-O3` |
| --- | ---: | ---: | ---: | ---: |
| 8 bit | 4 | 115 % / 114 % | 131 % / 129 % | 124 % / 122 % |
| 16 bit | 1 | 92 % / 92 % | 379 % / 310 % | 216 % / 174 % |
| 32 bit | 16 | 107 % / 100 % | 108 % / 100 % | 104 % / 94 % |
| 64 bit | 11 | 99 % / 97 % | 99 % / 100 % | 99 % / 99 % |

With 32 and 64 bits, both are about equally fast. The programs with smaller
numbers are where GCC gains the most from the two points above: Counting Words is
one of the four with 8 bits, and the only one with 16 bits is the Audio Filter.

### Progression across AXCC versions

This table tracks how AXCC's own output has changed between releases. All
versions were built from their release and measured on the new CPU, with the four
programs from the older versions of this document. It is not a comparison against
other compilers.

| Benchmark | v1.1.0 | v1.2.0 | v1.2.1 | v1.3.0 | v1.3.1 | **v1.4.0** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Recursive Fibonacci `fib(38)` | 408 ms | 290 ms | 242 ms | 145 ms | 146 ms | **50.9 ms** |
| Prime Count (0–500K) | 56.0 ms | 34.2 ms | 20.7 ms | 19.7 ms | 21.5 ms | **19.6 ms** |
| Nested Loops (100M iterations) | 497 ms | 343 ms | 246 ms | 93.5 ms | 89.1 ms | **88.8 ms** |
| GCD Stress (2M calls) | 49.3 ms | 32.2 ms | 36.0 ms | 13.1 ms | 14.2 ms | **13.0 ms** |

Versions before v1.3.0 had no `-O` levels, the others use `-O2`. These four
programs only show a part of what is new in v1.4.0: for all 32 programs together,
v1.4.0 is on average 3.1 times as fast as v1.3.1 on Linux.

### Compile Time

From the source to the finished program, in milliseconds, average of the 32
programs:

| Level | AXCC, Linux | GCC, Linux | AXCC, Windows | GCC, Windows |
| --- | ---: | ---: | ---: | ---: |
| `-O0` | 0.9 | 32.1 | 6.5 | 187 |
| `-O1` | 2.4 | 36.3 | 7.2 | 192 |
| `-O2` | 2.4 | 41.2 | 7.3 | 200 |
| `-O3` | 2.6 | 45.3 | 7.6 | 205 |
| `-Os` | 2.3 | 38.2 | 7.2 | 196 |

One large program with 14,044 lines, which contains 12 variants of all 32
programs:

| Level | AXCC, Linux | GCC, Linux | AXCC, Windows | GCC, Windows |
| --- | ---: | ---: | ---: | ---: |
| `-O0` | 89.2 | 719 | 74.3 | 955 |
| `-O1` | 381 | 1,804 | 261 | 2,562 |
| `-O2` | 394 | 3,330 | 284 | 4,942 |
| `-O3` | 443 | 6,068 | 339 | 7,947 |
| `-Os` | 339 | 2,447 | 261 | 3,705 |

Other large programs at `-O2` on Linux, in seconds. The compiler was stopped if it
needed more than 20 seconds or 3 GB of memory:

| Program | Lines | 1.3.1 | **1.4.0** |
| --- | ---: | ---: | ---: |
| Mixed statements and functions | 2,018 | 0.65 | **0.03** |
| 3,000 small functions | 22,955 | 1.18 | **0.25** |
| 1,000 functions that call many others | 20,989 | 0.50 | **0.16** |
| 2,500 functions, each one calls the next | 20,003 | too much memory | **0.22** |
| 5 huge functions | 20,228 | 6.71 | **0.20** |
| 5,000 loops in one function | 20,006 | too much memory | **0.28** |
| A `match` with 10,000 cases | 20,011 | too much memory | **1.18** |
| 400 arrays with 500 numbers each | 2,205 | 4.99 | **0.51** |

### Binary Size

Machine code of all 32 programs together, in bytes. AXCC builds the same code on
Linux and Windows:

| Level | AXCC | GCC, Linux | GCC, Windows |
| --- | ---: | ---: | ---: |
| `-O0` | 19,624 | 17,900 | 20,080 |
| `-O1` | 10,791 | 11,367 | 13,072 |
| `-O2` | 12,787 | 13,643 | 15,744 |
| `-O3` | 18,377 | 21,249 | 22,848 |
| `-Os` | 10,786 | 8,167 | 8,800 |

| Finished file, average | AXCC | GCC |
| --- | ---: | ---: |
| Linux | 4.0 KB | 14.1 KB |
| Windows | 2.8 KB | 21.1 KB |

AXCC binaries contain only the emitted program code; there is no C runtime,
no standard library, and no dynamic linker stub. GCC links its C runtime by
default, which accounts for most of the size difference. The files of GCC are
already without symbols (`-s`).

### What the Programs Test

| Benchmark | Numbers | Tests |
| --- | --- | --- |
| [Recursive Fibonacci](../code/benchmarks/Compile%20Mode/bench01_fib_rec.axis) | 32 bit | function call overhead, recursion, stack management |
| [Prime Counting (trial division)](../code/benchmarks/Compile%20Mode/bench02_primes.axis) | 32 bit | loops, modulo, comparison, branches |
| [Nested Loop with Data-Dependent Computation](../code/benchmarks/Compile%20Mode/bench03_loops.axis) | 32 bit | loop efficiency, multiply, XOR, data dependency chain |
| [GCD Stress (Euclidean Algorithm)](../code/benchmarks/Compile%20Mode/bench04_gcd.axis) | 32 bit | function calls, while loops, modulo |
| [Sieve of Eratosthenes](../code/benchmarks/Compile%20Mode/bench05_sieve.axis) | 32 bit | array writes in simple loops, steps larger than 1 |
| [Bubble Sort](../code/benchmarks/Compile%20Mode/bench06_bubble_sort.axis) | 32 bit | neighbouring array elements, compare and swap, unpredictable branches |
| [Small Functions](../code/benchmarks/Compile%20Mode/bench07_calls.axis) | 32 bit | calls of very small functions (inlining), % by a constant |
| [Array of Fields](../code/benchmarks/Compile%20Mode/bench08_fields.axis) | 32 bit | reading and writing members of fields in an array |
| [Collatz Sequences](../code/benchmarks/Compile%20Mode/bench09_collatz.axis) | 64 bit | i64 arithmetic, % 2 and / 2, unpredictable branches |
| [Matrix Multiplication](../code/benchmarks/Compile%20Mode/bench10_matrix.axis) | 32 bit | arrays in arrays, three nested loops, multiply and add |
| [N-Queens](../code/benchmarks/Compile%20Mode/bench11_queens.axis) | 32 bit | recursion with small arrays as update parameters, array reads in conditions |
| [Virtual Machine](../code/benchmarks/Compile%20Mode/bench12_vm.axis) | 32 bit | match with many dense cases in a loop, small arrays, unpredictable jumps |
| [Digit Sums](../code/benchmarks/Compile%20Mode/bench13_digits.axis) | 64 bit | % 10 and / 10 with i64 and u32 |
| [Hashes and Pseudo Random Numbers](../code/benchmarks/Compile%20Mode/bench14_hash.axis) | 64 bit | shifts, xor and multiplication with u32 and u64 |
| [Heap Sort](../code/benchmarks/Compile%20Mode/bench15_heap_sort.axis) | 32 bit | jumping array accesses, conditions with array elements, loops with stop |
| [Minimum, Maximum and Clamp](../code/benchmarks/Compile%20Mode/bench16_min_max.axis) | 32 bit | small functions with comparisons in a loop over an array (conditional moves) |
| [Fields as Parameters](../code/benchmarks/Compile%20Mode/bench17_params.axis) | 64 bit | functions with fields by value and with update parameters |
| [Particles](../code/benchmarks/Compile%20Mode/bench18_particles.axis) | 32 bit | fields in fields in an array, reading and writing nested members |
| [Many Live Values](../code/benchmarks/Compile%20Mode/bench19_many_values.axis) | 32 bit | a function with 16 variables in use at the same time (more than registers) |
| [CRC-32](../code/benchmarks/Compile%20Mode/bench20_crc32.axis) | 8 bit | table lookups, shifts and xor with u8 data and a u32 table |
| [Game of Life](../code/benchmarks/Compile%20Mode/bench21_life.axis) | 8 bit | u8 cells, eight neighbours, conditions that are hard to predict |
| [Edit Distance](../code/benchmarks/Compile%20Mode/bench22_edit_distance.axis) | 8 bit | comparing u8 texts, the minimum of three numbers, a value that depends on the one before |
| [Quicksort](../code/benchmarks/Compile%20Mode/bench23_quicksort64.axis) | 64 bit | recursion with an i64 array as update parameter, unpredictable branches |
| [Matrix Multiplication with i64](../code/benchmarks/Compile%20Mode/bench24_matrix64.axis) | 64 bit | the same as benchmark 10 with numbers of twice the size |
| [Audio Filter](../code/benchmarks/Compile%20Mode/bench25_filter16.axis) | 16 bit | i16 samples, widening to i32, multiply and add, clamping back to i16 |
| [Binary Search](../code/benchmarks/Compile%20Mode/bench26_binary_search.axis) | 64 bit | an i64 array as parameter, jumping array accesses, unpredictable branches |
| [Knapsack](../code/benchmarks/Compile%20Mode/bench27_knapsack.axis) | 64 bit | one long i64 array, the maximum of two sums |
| [Mandelbrot Set](../code/benchmarks/Compile%20Mode/bench28_mandelbrot.axis) | 64 bit | i64 fixed point numbers, multiplications and shifts, a loop with stop |
| [Determinants modulo a Prime](../code/benchmarks/Compile%20Mode/bench29_gauss_mod.axis) | 64 bit | % by a constant with i64, matrix rows, a power function |
| [Fannkuch](../code/benchmarks/Compile%20Mode/bench30_fannkuch.axis) | 32 bit | permutations and swaps in small arrays, many short loops |
| [Takeuchi Function](../code/benchmarks/Compile%20Mode/bench31_tak.axis) | 64 bit | deep recursion with three i64 parameters |
| [Counting Words](../code/benchmarks/Compile%20Mode/bench32_words.axis) | 8 bit | comparing u8 characters, a small function with and/or, counters in an array |

### Source Code

All programs are in [`code/benchmarks/`](../code/benchmarks/). These are the four
that this document started with:

<details>
<summary>Benchmark 1 — Recursive Fibonacci fib(38)</summary>

**AXIS** (`mode compile`):

```text
mode compile
func fib(n: i32) i32:
    when n <= 1:
        return n
    return fib(n - 1) + fib(n - 2)
func main() i32:
    r: i32 = fib(38)
    writeln(r)
    return 0
```

**C** (translated by `axis2c.py`):

```c
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

static int32_t ax_fib(int32_t n) {
    if (n <= 1) {
        return n;
    }
    return ax_fib(n - 1) + ax_fib(n - 2);
}

int main(void) {
    int32_t r = ax_fib(38);
    printf("%d\n", r);
    return 0;
}
```

</details>

<details>
<summary>Benchmark 2 — Prime Count to 500K</summary>

**AXIS** (`mode compile`):

```text
mode compile
func is_prime(n: i32) i32:
    when n < 2:
        return 0
    when n == 2:
        return 1
    when n % 2 == 0:
        return 0
    d: i32 = 3
    while d * d <= n:
        when n % d == 0:
            return 0
        d = d + 2
    return 1
func main() i32:
    count: i32 = 0
    n: i32 = 2
    while n <= 500000:
        count = count + is_prime(n)
        n = n + 1
    writeln(count)
    return 0
```

**C** (translated by `axis2c.py`):

```c
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

static int32_t ax_is_prime(int32_t n) {
    if (n < 2) {
        return 0;
    }
    if (n == 2) {
        return 1;
    }
    if ((n % 2) == 0) {
        return 0;
    }
    int32_t d = 3;
    while ((d * d) <= n) {
        if ((n % d) == 0) {
            return 0;
        }
        d = d + 2;
    }
    return 1;
}

int main(void) {
    int32_t count = 0;
    int32_t n = 2;
    while (n <= 500000) {
        count = count + ax_is_prime(n);
        n = n + 1;
    }
    printf("%d\n", count);
    return 0;
}
```

</details>

<details>
<summary>Benchmark 3 — Nested Loops (100M iterations)</summary>

**AXIS** (`mode compile`):

```text
mode compile
func main() i32:
    sum: i32 = 0
    i: i32 = 0
    j: i32 = 0
    t: i32 = 0
    while i < 10000:
        j = 0
        while j < 10000:
            t = sum * 7 + i * j
            sum = t ^ (i + j)
            j = j + 1
        i = i + 1
    writeln(sum)
    return 0
```

**C** (translated by `axis2c.py`):

```c
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

int main(void) {
    int32_t sum = 0;
    int32_t i = 0;
    int32_t j = 0;
    int32_t t = 0;
    while (i < 10000) {
        j = 0;
        while (j < 10000) {
            t = (sum * 7) + (i * j);
            sum = t ^ (i + j);
            j = j + 1;
        }
        i = i + 1;
    }
    printf("%d\n", sum);
    return 0;
}
```

</details>

<details>
<summary>Benchmark 4 — GCD Stress (2M calls)</summary>

**AXIS** (`mode compile`):

```text
mode compile
func gcd(x: i32, y: i32) i32:
    a: i32 = x
    b: i32 = y
    t: i32 = 0
    while b != 0:
        t = b
        b = a % b
        a = t
    return a
func main() i32:
    sum: i32 = 0
    i: i32 = 1
    while i <= 2000000:
        sum = sum + gcd(i, i + 7)
        i = i + 1
    writeln(sum)
    return 0
```

**C** (translated by `axis2c.py`):

```c
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

static int32_t ax_gcd(int32_t x, int32_t y) {
    int32_t a = x;
    int32_t b = y;
    int32_t t = 0;
    while (b != 0) {
        t = b;
        b = a % b;
        a = t;
    }
    return a;
}

int main(void) {
    int32_t sum = 0;
    int32_t i = 1;
    while (i <= 2000000) {
        sum = sum + ax_gcd(i, i + 7);
        i = i + 1;
    }
    printf("%d\n", sum);
    return 0;
}
```

</details>

---

## 2. AXIS Script Mode vs Python (CPython 3.12.3)

AXIS script mode (`mode script`) compiles the source to a native binary on first
run, caches it on disk, and re-executes the cached binary on subsequent runs.
CPython interprets the source on every run. The two tools work very differently;
this section simply records the observed wall-clock time for the same algorithm
in both.

### v1.4.0 Results

| Benchmark | AXIS Script | Python 3.12 |
| --- | ---: | ---: |
| Recursive Fibonacci `fib(38)` | 137 ms | 4,250 ms |
| Prime Count (0–500K) | 36.6 ms | 1,212 ms |

On these two CPU-bound workloads, the cached native binary finishes about 30
times faster than the interpreter. This is the expected shape of the
comparison—compiled native code versus a bytecode interpreter—not a claim about
Python as a language.

### Progression across AXCC versions

Also measured again on the new CPU:

| Benchmark | v1.1.0 | v1.2.0 | v1.2.1 | v1.3.0 | v1.3.1 | **v1.4.0** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Recursive Fibonacci `fib(38)` | 413 ms | 300 ms | 258 ms | 200 ms | 204 ms | **137 ms** |
| Prime Count (0–500K) | 94.9 ms | 67.4 ms | 38.2 ms | 67.5 ms | 66.0 ms | **36.6 ms** |

### Start of a Script

The time from `axis file.axis` to the first line on the screen, in milliseconds:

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

Since v1.4.0, scripts are optimized during the first run. That costs up to 25
milliseconds in this table. Scripts with more than about 6,000 lines are not
optimized, so that they start at once too.

### Script Mode vs Compile Mode

Programs that calculate for a while, in milliseconds. The last column is the same
program in compile mode at `-O2`:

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

Compile mode is faster if a program calls small functions very often. It looks at
the whole program and puts them into the place of the call. In a script, every
function is optimized on its own.

### Source Code

<details>
<summary>Benchmark 1 — Recursive Fibonacci fib(38)</summary>

**AXIS** (`mode script`):

```text
mode script

func fib(n: i32) i32:
    when n <= 1:
        return n
    return fib(n - 1) + fib(n - 2)

result: i32 = fib(38)
```

**Python** (equivalent):

```python
import sys

def fib(n):
    if n <= 1:
        return n
    return fib(n - 1) + fib(n - 2)

result = fib(38)
sys.exit(result % 256)
```

</details>

<details>
<summary>Benchmark 2 — Prime Count to 500K</summary>

**AXIS** (`mode script`):

```text
mode script

func is_prime(n: i32) i32:
    when n < 2:
        return 0
    i: i32 = 2
    while i * i <= n:
        when n % i == 0:
            return 0
        i = i + 1
    return 1

count: i32 = 0
num: i32 = 2
while num < 500000:
    count = count + is_prime(num)
    num = num + 1
```

**Python** (equivalent):

```python
import sys

def is_prime(n):
    if n < 2:
        return 0
    i = 2
    while i * i <= n:
        if n % i == 0:
            return 0
        i = i + 1
    return 1

count = 0
num = 2
while num < 500000:
    count = count + is_prime(num)
    num = num + 1

sys.exit(count % 256)
```

</details>

---

## 3. Compiler & Binary Sizes

| Component | v1.4.0 | v1.3.1 | v1.3.0 | v1.1.0 |
| --- | ---: | ---: | ---: | ---: |
| AXCC compiler (ELF binary) | 440 KB | 278 KB | 309 KB | 147 KB |

All versions were built the same way for this table (GCC 13.3.0, `-O2`).

The entire AXCC toolchain — compiler, assembler, linker, PE/ELF generator — fits in a single **~440 KB** binary with **zero external dependencies**.

---

## Notes

- To measure everything yourself, run `python code/benchmarks/bench.py`. It builds
  all programs, checks their results and prints the main tables of section 1.
  The absolute times depend on the computer, the comparison should look similar.
- The compile-mode results and the table Script Mode vs Compile Mode are processor
  time. Compile times, the progression across versions and the other script timings
  are wall-clock time.
- Script-mode timings include the overhead of loading the cached binary from
  disk and executing it as a child process. First-run compilation time is
  excluded, except in the table about the start of a script; the cache was
  pre-warmed before measurement.
- Python timings include interpreter startup, to keep the end-to-end shell
  measurement consistent between both tools.
- The Python benchmarks use `while` loops rather than `for i in range(…)` so
  that the control-flow structure matches the AXIS source line-for-line.
- What the optimizer does is described in
  [Optimizations](technical/08-optimizations.md).
