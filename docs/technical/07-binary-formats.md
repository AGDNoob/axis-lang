# Binary Formats

AXCC produces standalone executables in two formats: Windows PE32+ and Linux ELF64. Both are generated directly from the `X64Ctx` output of the code generator — no external linker or assembler is involved.

![PE32+ vs ELF64 binary layout comparison](img/pe-elf-layout.svg)

## PE32+ (Windows)

Written by `pe.c`. The output is a valid Windows executable (`.exe`).

### Layout

```text
DOS Header (stub)
PE Signature ("PE\0\0")
COFF Header
Optional Header (PE32+)
Section Headers
─────────────────
.text   (code and runtime routines, execute/read)
.rdata  (string literals and data of the runtime routines, read/write)
.idata  (import table, read/write)
```

### Key Parameters

| Parameter | Value |
| --- | --- |
| Image base | `0x00400000` |
| File alignment | 512 bytes |
| Section alignment | 4096 bytes |
| Stack size | 8 MB |
| Subsystem | Console |

### Import Table

AXIS programs use functions of `msvcrt.dll`, which is part of Windows. The import table in `.idata` always lists the same ten:

| Functions | Purpose |
| --- | --- |
| `printf`, `putchar` | Output |
| `getchar` | Input |
| `malloc`, `realloc`, `free`, `strlen`, `strcmp` | Strings |
| `_write` | Error message for a division by zero |
| `exit` | End of the program |

The PE writer builds the import directory, import lookup table, and import address table so the Windows loader can resolve these at load time.

### Entry Point

The PE entry point is a small stub that:

1. Calls the generated top-level code (or `main()` in compile mode)
2. Calls `exit` with the return value of `main()`, or with 0 for a script

## ELF64 (Linux)

Written by `elf.c`. The output is a statically linked Linux executable. It has no section headers and no symbols.

### ELF Layout

```text
ELF64 Header
Program Headers (2 × PT_LOAD)
─────────────────
Segment 1: headers, code and runtime routines                  (read + execute)
Segment 2: string literals and data of the runtime routines   (read + write)
```

### ELF Key Parameters

| Parameter | Value |
| --- | --- |
| Load address | `0x400000` |
| Segment alignment | 4096 bytes, in the file too |
| Entry point | A small stub behind the runtime routines |

### System Calls

Linux executables use direct syscalls instead of shared libraries:

| Syscall | Number | Purpose |
| --- | --- | --- |
| `write` | 1 | Output to stdout/stderr |
| `read` | 0 | Input from stdin |
| `exit` | 60 | Terminate process |
| `brk` | 12 | Memory for strings |

### ELF Entry Point

The entry point is a minimal stub:

```asm
sub  rsp, 40
call main_or_toplevel
mov  edi, eax    ; for a script: xor edi, edi
mov  eax, 60     ; sys_exit
syscall
```

## Runtime Routines

Some operations need more than a few instructions. For these, the generated code calls routines that both writers put behind the code of the program:

| Routine | Purpose |
| --- | --- |
| `__axis_write_i64`, `__axis_write_u64`, `__axis_write_str`, `__axis_write_bool`, `__axis_write_nl` | Output of one value, or of a line break |
| `__axis_read_line`, `__axis_read_i64`, `__axis_read_failed` | `input()`, and whether it failed |
| `__axis_str_concat`, `__axis_str_eq` | `+`, `==` and `!=` for strings |
| `__axis_div_zero` | Error message for a division by zero |

`pe.c` and `elf.c` have their own versions with the same names. On Windows they call `msvcrt.dll`, on Linux they use system calls. The machine code for reading input is in `axis_rt.h`, and both systems use the same one to convert text to a number. Every program contains all routines, they need less than 1 KB together.

## Relocation Resolution

Calls between functions of the program are already resolved by the code generator. The writers resolve the rest, calls of runtime routines and addresses of strings:

1. **Lay out sections** at their final virtual addresses
2. **Walk the relocation list** and compute the target address for each entry
3. **Patch the machine code** with the resolved values:
   - `RELOC_REL32`: `target - (site + 4)` for a call
   - `RELOC_RIP_REL32`: `target - (site + 4)` for a string

## Binary Size

AXIS executables are small, because they only contain the code of the program and the runtime routines. A minimal compile-mode program has:

- Windows PE: 2.5 KB
- Linux ELF: 4.1 KB. The second segment starts at 4096 bytes, so no program is smaller than that

## Next

[Optimizations](08-optimizations.md)
