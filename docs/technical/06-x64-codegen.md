# x64 Code Generation

`x64.c` turns the IR of each function into x86-64 machine code. `regalloc.c` decides which register a value gets, and `asm.c` encodes the instructions.

## Four Steps per Function

1. **Select.** Decide which IR instructions become one machine instruction. For example, a comparison and the jump that uses it become `cmp` + `jl`, a load that only one addition needs becomes `add eax, [mem]`, and load + add + store of the same place become `add [mem], eax`.
2. **Allocate.** Give every temp a register or a stack slot (see below).
3. **Emit.** Translate one IR instruction after the other. An instruction that needs a register for an intermediate result takes one that is free at that point. If there is none, it reserves one, and steps 2 and 3 are repeated.
4. **Relax.** Jumps to nearby places get their short form: 2 bytes instead of 5 or 6.

At `-O0`, the same generator runs on IR that was not optimized.

## Register Allocation

All general purpose registers except `rsp` can hold values. `regalloc.c` works in three steps:

1. **Liveness**: for every temp, the ranges of instructions in which its value is still needed. A temp can have several ranges with gaps in between, and another temp can use the register in a gap.
2. **Coalescing**: temps that are connected by a copy share a register if their ranges do not overlap. The copy goes away.
3. **Assignment**: the largest groups of temps get their registers first. If none is free, a group can push out others that are used less often for their length. Uses inside of loops count more.

A value that ends up without a register has a slot in the stack frame. Values that are needed after a call prefer registers that the called function keeps.

## Calling Convention

Functions of an AXIS program use the same convention on Windows and Linux:

| | |
| --- | --- |
| Arguments | `rcx`, `rdx`, `r8`, `r9`, then the stack |
| Result | `rax` |
| May be changed by the called function | `rax`, `rcx`, `rdx`, `r8` – `r11` |
| Kept by the called function | `rbx`, `rsi`, `rdi`, `rbp`, `r12` – `r15` |

Arrays and fields are passed as an address. An `update` parameter has a second, hidden argument: the address where the new value goes.

The [runtime routines](07-binary-formats.md#runtime-routines) for input, output and strings are called in the same way. Inside, they follow the rules of the system: calls of `msvcrt.dll` with shadow space on Windows, system calls on Linux.

## Stack Frame

There is no frame pointer, every access is relative to `rsp`:

```text
high   saved registers
       variables that are in memory (arrays, and what is passed by address)
       temps without a register
rsp →  arguments 5 and up of the calls that this function makes
```

A function only saves the registers that it uses, and one that needs no stack has no prologue at all. This function

```axis
func fact(n: i32, acc: i32) -> i32:
    when n <= 1:
        return acc
    return fact(n - 1, acc * n)
```

is 16 bytes long. The call of itself has become a jump:

```asm
      mov   eax, edx
top:  cmp   ecx, 1
      jg    more
      ret
more: imul  eax, ecx
      add   ecx, -1
      jmp   top
```

If a function starts with conditions that lead to a `return` at once, they are checked before any register is saved. This helps recursive functions, where half of the calls or more end there.

## Operand Sizes

Every instruction uses the size of the AXIS type:

| AXIS type | Size | Registers |
| --- | --- | --- |
| `i8`, `u8`, `bool` | 1 byte | `al`, `cl`, … |
| `i16`, `u16` | 2 bytes | `ax`, `cx`, … |
| `i32`, `u32` | 4 bytes | `eax`, `ecx`, … |
| `i64`, `u64`, `str` | 8 bytes | `rax`, `rcx`, … |

Calculations with small types use 32-bit registers. The result is brought back to the size of the type afterwards, so it wraps around where the type does.

## Copying Memory

Arrays and fields with up to 128 bytes are copied with single moves of up to 8 bytes, larger ones with `rep movsq`. Setting them to zero works the same way, with `rep stosq` for more than 128 bytes. `copy`, `copy.runtime` and `copy.compile` make no difference.

## Jump Tables

A `match` with many cases, or a long chain of `when x == 1:` … `else when x == 2:` …, jumps through a table instead of testing one case after the other. The table is behind the code of the function. With less than 32 cases, or if the values are too far apart, the tests stay: the CPU predicts them so well that a table is not faster.

## Division

`x / y` and `x % y` use `idiv` or `div`. A test before it stops the program with `runtime error: division by zero`. For signed types it also finds the divisor `-1`, with the same comparison: `idiv` cannot divide the smallest number by it, so the program negates instead. Divisions by a constant do not get here, the optimizer replaces them ([Optimizations](08-optimizations.md)).

## Relocations

Not all addresses are known while the code is written. The generator leaves them open and records where they belong:

| Relocation type | Description |
| --- | --- |
| `RELOC_REL32` | 32-bit PC-relative offset, for calls |
| `RELOC_RIP_REL32` | 32-bit RIP-relative offset, for strings |
| `RELOC_ABS64` | 64-bit absolute address, not used at the moment |

Calls between functions of the program are filled in as soon as all functions are written. The PE or ELF writer fills in the others when it knows where the sections are.

## Output

The result is an `X64Ctx` structure with

- the `.text` buffer: machine code and jump tables
- the `.rdata` buffer: string literals
- the relocations that are still open
- the functions and their offsets in `.text`

The PE or ELF writer makes the executable from it.

## Next

[Binary Formats](07-binary-formats.md)
