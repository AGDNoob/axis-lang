```text
            █████╗ ██╗  ██╗ ██████╗ ██████╗
           ██╔══██╗╚██╗██╔╝██╔════╝██╔════╝
           ███████║ ╚███╔╝ ██║     ██║     
           ██╔══██║ ██╔██╗ ██║     ██║     
           ██║  ██║██╔╝ ██╗╚██████╗╚██████╗
           ╚═╝  ╚═╝╚═╝  ╚═╝ ╚═════╝ ╚═════╝

╭───────╮           compiler v1.3.0          ╭───────╮
│       ╰──────────────  AXCC  ──────────────╯       │
```

# AXCC Architecture

AXCC is the AXIS compiler. It is a single-pass-per-stage compiler written in C
with zero external dependencies. It reads `.axis` source files and produces
standalone native executables (Windows PE or Linux ELF64).

## Pipeline Overview

![AXCC compiler pipeline — Frontend, Middle-end, Optimizer, Backend](img/compiler-pipeline.svg)

```text
Source Code (.axis)
    │
    ▼
┌──────────┐
│  Lexer   │  lexer.c (~630 lines)
│          │  Source text → Token stream
└────┬─────┘
     │
     ▼
┌──────────┐
│  Parser  │  parser.c (~1470 lines)
│          │  Token stream → Abstract Syntax Tree (AST)
└────┬─────┘
     │
     ▼
┌──────────────────┐
│ Semantic Analyzer │  semantic.c (~1620 lines)
│                  │  Type checking, scope analysis, stack layout
└────┬─────────────┘
     │
     ▼
┌──────────────┐
│ IR Generator │  irgen.c (~1690 lines)
│              │  AST → Three-address intermediate representation
└────┬─────────┘
     │
     ▼
┌──────────────┐
│ SSA Builder  │  ssa.c (~920 lines)
│              │  IR → SSA form (dominators, φ-functions)
└────┬─────────┘
     │
     ▼
┌──────────────────┐
│ SSA Optimizer    │  ssa_opt.c (~2280 lines)
│                  │  SCCP, GVN, ADCE, LICM, loop opts
└────┬─────────────┘
     │
     ▼
┌──────────────┐
│  Optimizer   │  opt.c (~4840 lines)
│              │  Pre-RA optimization pipeline
└────┬─────────┘
     │
     ▼
┌──────────────────┐
│ x64 Code Generator│  x64.c (~2740 lines)
│                   │  IR → x86-64 machine code + relocations
└────┬──────────────┘
     │
     ▼
┌─────────────┐
│ PE/ELF Writer│  pe.c (~1210 lines) / elf.c (~1050 lines)
│             │  Machine code → Executable binary
└─────────────┘
```

Total: approximately 21,200 lines of C (14 source files, 14 headers).

## File Structure

| File | Purpose |
| --- | --- |
| `main.c` | Driver, CLI parsing, script mode caching, build pipeline |
| `arena.c` | Arena (bump-pointer) memory allocator |
| `error.c` | Error reporting and diagnostic formatting |
| `lexer.c` | Tokenizer with indentation tracking |
| `parser.c` | Recursive descent parser |
| `semantic.c` | Multi-pass type checker and scope analyzer |
| `irgen.c` | IR instruction generator |
| `irfold.c` | Compile-time evaluation of IR operations |
| `opt_*.c` | Flat-IR optimization passes and register allocation |
| `ssa.c` | SSA construction (dominators, φ-insertion, renaming) |
| `ssa_opt.c` | SSA-based optimizations (SCCP, GVN, ADCE, LICM) |
| `x64.c` | x86-64 native code generator |
| `pe.c` | Windows PE32+ executable writer |
| `elf.c` | Linux ELF64 executable writer |
| `axis_token.h` | Token type definitions, keyword table |
| `axis_ast.h` | AST node definitions |
| `axis_ir.h` | IR opcode and operand definitions |
| `axis_opt.h` | Optimizer pass declarations |
| `axis_ssa.h` | SSA construction and optimization declarations |
| `axis_x64.h` | x64 code generator declarations |
| `axis_pe.h` | PE format definitions |
| `axis_elf.h` | ELF format definitions |
| `axis_lexer.h` | Lexer declarations |
| `axis_parser.h` | Parser declarations |
| `axis_semantic.h` | Semantic analyzer declarations |
| `axis_error.h` | Error reporting declarations |
| `axis_common.h` | Shared type system, constants |
| `axis_arena.h` | Arena allocator header |

## Memory Management

AXCC uses an arena allocator (bump-pointer allocator) with 1 MiB blocks. All AST nodes, IR instructions, and temporary strings are allocated from the arena. At the end of compilation, a single `arena_free()` releases everything.

This avoids individual `malloc`/`free` calls and eliminates memory leak concerns. The allocator provides three operations:

- `arena_alloc(size)` — allocate a block of memory
- `arena_strdup(str)` — duplicate a string into the arena
- `arena_strndup(str, len)` — duplicate a string with length limit

## Driver (main.c)

The driver handles:

1. **Command-line parsing**: Source file, output path, `--pe`/`--elf` format flags
2. **Mode detection**: Scans the first non-comment line for `mode script` or `mode compile`
3. **Script mode caching**: If the source file is in script mode, AXCC checks `<dir>/__axcache__/<basename>-<version>.exe` (or no extension on Linux). The compiler version is part of the name, so a new version never runs programs built by an old one. If the cached binary's modification time is newer than the source file, it runs the cached binary directly. Otherwise it recompiles and updates the cache.
4. **Pipeline execution**: Calls each stage in sequence, passing the output of one stage as input to the next.

## Next

[Lexer](02-lexer.md)
