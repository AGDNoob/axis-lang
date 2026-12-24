```text
            █████╗ ██╗  ██╗ ██████╗ ██████╗
           ██╔══██╗╚██╗██╔╝██╔════╝██╔════╝
           ███████║ ╚███╔╝ ██║     ██║     
           ██╔══██║ ██╔██╗ ██║     ██║     
           ██║  ██║██╔╝ ██╗╚██████╗╚██████╗
           ╚═╝  ╚═╝╚═╝  ╚═╝ ╚═════╝ ╚═════╝

╭───────╮           compiler v1.3.1          ╭───────╮
│       ╰──────────────  AXCC  ──────────────╯       │
```

# AXCC Architecture

AXCC is the AXIS compiler. It is a single-pass-per-stage compiler written in C
with zero external dependencies. It reads one or more `.axis` source files and produces
standalone native executables (Windows PE or Linux ELF64).

## Pipeline Overview

![AXCC compiler pipeline — Frontend, Middle-end, Optimizer, Backend](img/compiler-pipeline.svg)

```text
Source Code (.axis)
    │
    ▼
┌──────────┐
│  Lexer   │  lexer.c (~690 lines)
│          │  Source text → Token stream
└────┬─────┘
     │
     ▼
┌──────────┐
│  Parser  │  parser.c (~1700 lines)
│          │  Token stream → Abstract Syntax Tree (AST)
└────┬─────┘
     │
     ▼
┌──────────────┐
│ Module Loader│  modules.c (~890 lines)
│              │  Imports, name resolution, one AST for all files
└────┬─────────┘
     │
     ▼
┌──────────────────┐
│ Semantic Analyzer │  semantic.c (~1880 lines)
│                  │  Type checking, scope analysis, stack layout
└────┬─────────────┘
     │
     ▼
┌──────────────┐
│ IR Generator │  irgen.c (~1740 lines)
│              │  AST → Three-address intermediate representation
└────┬─────────┘
     │
     ▼
┌──────────────┐
│ SSA Builder  │  ssa.c (~1010 lines)
│              │  IR → SSA form (dominators, φ-functions)
└────┬─────────┘
     │
     ▼
┌──────────────────┐
│ SSA Optimizer    │  ssa_opt.c (~1590 lines)
│                  │  SCCP, GVN, ADCE, LICM, loop opts
└────┬─────────────┘
     │
     ▼
┌──────────────┐
│  Optimizer   │  opt_*.c (~3360 lines)
│              │  Pre-RA optimization pipeline
└────┬─────────┘
     │
     ▼
┌──────────────────┐
│ x64 Code Generator│  x64.c (~3060 lines)
│                   │  IR → x86-64 machine code + relocations
└────┬──────────────┘
     │
     ▼
┌─────────────┐
│ PE/ELF Writer│  pe.c (~1230 lines) / elf.c (~940 lines)
│             │  Machine code → Executable binary
└─────────────┘
```

Total: approximately 22,400 lines of C (24 source files, 18 headers).

## Programs with Several Files

AXCC always compiles the whole program. There are no object files and no separate compilation: the module loader (`modules.c`) turns the main file and everything it imports into one AST, and every later stage works as if the program was a single file.

The driver does not call the lexer and the parser itself, it calls the module loader:

1. **Load**: The main file is read, lexed and parsed. Then the loader goes through the list of loaded files and loads what they import, which adds new files to the end of the list. Files are identified by device and file number, not by their path, so every file is loaded only once. This is also why files can import each other.
2. **Resolve names**: File by file, every function, field and enum gets a unique name with its file in front, for example `geometry.Vec2` or `shapes/circle.area`. All uses in the AST are rewritten to these names. Only `main()` of a compile-mode program and programs with a single file keep the plain names. Unknown and private names are reported here.
3. **Merge**: The functions, fields and enums of all files go into one `ASTProgram`. Its top-level statements are those of the main file.

Every function, field and enum keeps a reference to its source file, so that errors in later stages show the right file and line.

Windows opens a file no matter how its name is written. The loader compares every folder and file name of an import with the name on the disk, so that upper and lower case matter on every system.

## File Structure

| File | Purpose |
| --- | --- |
| `main.c` | Driver, CLI parsing, script mode caching, build pipeline |
| `arena.c` | Arena (bump-pointer) memory allocator |
| `error.c` | Error reporting and diagnostic formatting |
| `files.c` | Reads, finds and identifies files on Windows and Linux |
| `lexer.c` | Tokenizer with indentation tracking |
| `parser.c` | Recursive descent parser |
| `modules.c` | Loads imported files, resolves names across files, merges the ASTs |
| `types.c` | Size, signedness and member offsets of types |
| `ast_dump.c` | Prints the AST for `--dump-ast` |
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
| `axis_modules.h` | Module loader declarations |
| `axis_files.h` | File access declarations |
| `axis_semantic.h` | Semantic analyzer declarations |
| `axis_error.h` | Error reporting declarations |
| `axis_types.h` | Type layout declarations |
| `axis_rt.h` | Machine code of the runtime helpers that read input |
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
3. **Script mode caching**: If the source file is in script mode, AXCC checks `<dir>/__axcache__/<basename>-<version>.exe` (or no extension on Linux). The compiler version is part of the name, so a new version never runs programs built by an old one. Next to the binary, a file with the same name and `.sources` at the end lists the binary itself, the main file and all imported files, one per line: size, FNV-1a hash (64 bit) of the content, and path from the folder of the main file. If all these files are still the same, AXCC runs the cached binary directly. Otherwise it recompiles and updates the cache. The time of the last change does not matter.
4. **Pipeline execution**: Calls each stage in sequence, passing the output of one stage as input to the next.

## Next

[Lexer](02-lexer.md)
