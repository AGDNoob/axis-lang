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

Written by `elf.c`. The output is a statically linked Linux executable.

### ELF Layout

```text
ELF64 Header
Program Headers (2 × PT_LOAD)
─────────────────
Segment 1: .text + stubs  (read + execute)
Segment 2: .data           (read + write)
```

### ELF Key Parameters

| Parameter | Value |
| --- | --- |
| Load address | `0x400000` |
| Entry point | `_start` |

### System Calls

Linux executables use direct syscalls instead of shared libraries:

| Syscall | Number | Purpose |
| --- | --- | --- |
| `write` | 1 | Output to stdout/stderr |
| `read` | 0 | Input from stdin |
| `exit` | 60 | Terminate process |
| `brk` | 12 | Heap memory allocation |

### ELF Entry Point

The ELF entry point (`_start`) is a minimal stub:

```asm
; call generated code
call main_or_toplevel
; exit with return value
mov  edi, eax
mov  eax, 60     ; sys_exit
syscall
```

## Relocation Resolution

Both writers resolve the relocations recorded by the x64 backend:

1. **Lay out sections** at their final virtual addresses
2. **Walk the relocation list** and compute the target address for each entry
3. **Patch the machine code** with the resolved values:
   - `RELOC_REL32`: `target - (site + 4)` (PC-relative)
   - `RELOC_ABS64`: absolute target address
   - `RELOC_RIP_REL32`: `target - (site + 4)` adjusted for `.rdata` offset

## Binary Size

Typical AXIS executables are very small because there is no runtime, no standard library, and no dynamic linking overhead (on Linux). A minimal compile-mode program produces:

- Windows PE: ~3 KB
- Linux ELF: ~2–3 KB

## Next

[Optimizations](08-optimizations.md)
