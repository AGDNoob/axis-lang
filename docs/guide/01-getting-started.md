```text
         █████╗ ██╗  ██╗ ██╗ ███████╗
        ██╔══██╗╚██╗██╔╝██║ ██╔════╝
        ███████║ ╚███╔╝ ██║ ███████╗
        ██╔══██║ ██╔██╗ ██║ ╚════██║
        ██║  ██║██╔╝ ██╗██║ ███████║
        ╚═╝  ╚═╝╚═╝  ╚═╝╚═╝ ╚══════╝

╭───────╮      Language v1.4.0       ╭───────╮
│       ╰──────────  AXIS  ──────────╯       │
```

# Getting Started

AXIS is a programming language with Python-like syntax. It has two modes:

- **Script mode** — compiles to a native binary on first run, caches it, and executes it. Subsequent runs use the cached binary.
- **Compile mode** — compiles to a standalone Windows PE or Linux ELF64 executable.

Both modes produce native x86-64 machine code via the AXCC compiler.

This is the first chapter of the guide. All chapters are listed in the [contents](README.md).

## Installation

**Windows:** download `axis-installer.exe` from the [latest release](https://github.com/AGDNoob/axis-lang/releases/latest) and run it. Leave "Add AXIS to PATH" checked, so that you can use `axis` in every folder.

**Linux** (x86-64, also in WSL):

```bash
curl -fsSL https://raw.githubusercontent.com/AGDNoob/axis-lang/main/installer/install-linux.sh | bash
```

Then open a new terminal and check that it works:

```bash
axis --version
```

You can also build the compiler yourself, see [Building from Source](../../README.md#building-from-source).

## Your First Program

Create a file called `hello.axis`:

```axis
mode script

writeln("Hello, World!")
```

Run it:

```bash
axis hello.axis
```

Output:

```text
Hello, World!
```

The first run compiles the program and caches the binary in `__axcache__/`. Future runs skip compilation and execute the cached binary directly.

## Compile Mode

For a standalone executable, use compile mode. The program needs a `main()` function:

```axis
mode compile

func main() -> i32:
    writeln("Hello from a native binary!")
    return 0
```

Build it:

```bash
# Windows
axis hello.axis -o hello.exe
./hello.exe

# Linux
axis hello.axis -o hello
./hello
```

The output is a standalone binary with zero runtime dependencies. On Windows, write the ending `.exe` yourself, otherwise you cannot start the file.

## Running the Examples

The examples in the next chapters leave out the `mode` line. To run one, put it into a file that starts with `mode script`:

```axis
mode script

x: i32 = 42
writeln(x)
```

Without this line, AXIS takes the file for a program in compile mode, and reports an error because there is code outside of functions.

Some examples use a variable, a function or a field from an example before them. Put both into your file then. Lines marked with `ERROR` show what is not allowed, so leave them out.

## Checking Without Compiling

Use `axis check` to validate a source file without producing a binary:

```bash
axis check program.axis --all
```

This reports several errors at once instead of stopping at the first one, plus optional warnings for dead code (`--dead`) and unused variables (`--unused`). See [Command-Line Interface](12-cli.md) for details.

## VS Code Extension

The extension **AXIS Programming Language** colors the code, completes names, and shows mistakes while you type. Search for "AXIS" in the Extensions panel, or install it in the terminal:

```bash
code --install-extension axis-lang.axis-language
```

## New in v1.4.0

If you already know AXIS, these are the parts of the guide to look at. Everything new is also marked in its chapter.

| New | Chapter |
| --- | ------- |
| Programs with several files: `import` and `export` | [Multiple Files](13-imports.md), and the [tutorial](14-tutorial-multiple-files.md) |
| Constructors in every expression: `p = Vec2(1, 2)` | [Fields](06-fields.md#constructors) |
| Default values of members that call a function | [Fields](06-fields.md#using-fields) |
| Enum values above 32 bits | [Enums and Match](07-enums-and-match.md#custom-underlying-type) |
| `update x as type` in branches and loops | [Operators](08-operators.md#casts-in-branches-and-loops) |
| Scripts are optimized | [Script Mode](10-script-mode.md#performance) |
| `-O1`, `-O2` and `-Os` are different levels | [Command-Line Interface](12-cli.md#optimization-levels) |
| `axis check` looks at imported files, and can read from standard input | [Command-Line Interface](12-cli.md#check-flags) |

## Next

[Variables and Types](02-variables-and-types.md)
