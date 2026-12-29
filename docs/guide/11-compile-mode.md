# Compile Mode

## What It Is

Compile mode produces a standalone executable — a Windows PE or Linux ELF64 binary with zero runtime dependencies.

```axis
mode compile

func main() -> i32:
    writeln("Hello from a native binary")
    return 0
```

## Building

```bash
# Windows
axis program.axis -o program.exe

# Linux
axis program.axis -o program
```

On Windows, write the ending `.exe` yourself, otherwise you cannot start the file.

The output binary can be distributed and run on any machine with the same OS and architecture. No AXIS installation needed on the target machine.

## Entry Point

Compile mode requires a `main()` function. The number it returns becomes the exit code of the program:

```axis
mode compile

func main() -> i32:
    // your program here
    return 0    // exit code
```

You can also leave out the return type, `func main():`. The exit code is 0 then. `main()` cannot have parameters.

## Helper Functions

Define other functions alongside `main()`:

```axis
mode compile

func factorial(n: i32) -> i32:
    result: i32 = 1
    i: i32 = 2
    while i <= n:
        result = result * i
        i = i + 1
    return result

func main() -> i32:
    writeln(factorial(10))
    return 0
```

> **New in v1.4.0:** functions can also be in other files, see [Multiple Files](13-imports.md). Only the file you build needs a `main()` function.

## Binary Size

AXCC-compiled binaries are small — about 2.5 KB on Windows and 4 KB on Linux for short programs. They contain only your code, a minimal startup stub, and the I/O routines. Nothing has to be installed with them: Linux binaries use system calls directly, Windows binaries use `msvcrt.dll`, which is part of Windows.

See [Benchmarks](../Benchmarks.md) for detailed measurements.

## Cross-Compilation

AXCC can produce both PE (Windows) and ELF (Linux) binaries from the same machine:

- `--pe` — force Windows PE output
- `--elf` — force Linux ELF64 output
- No flag — use the current OS default (PE on Windows, ELF on Linux)

```bash
# A Windows program, built on Linux
axis program.axis -o program.exe --pe

# A Linux program, built on Windows
axis program.axis -o program --elf
```

## Checking Without Compiling

You can validate a compile-mode source file without generating a binary:

```bash
axis check program.axis --all
```

See [Command-Line Interface](12-cli.md) for the full reference.

## Next

[Command-Line Interface](12-cli.md)
