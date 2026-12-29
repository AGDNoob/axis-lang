<p align="center">
  <img src="docs/assets/banner.svg" alt="AXIS — Native x86-64 compiler" width="600">
</p>

<p align="center">
  A small programming language with Python-like syntax that compiles to native x86-64 machine code.<br>
  AXIS has two execution modes: <b>script mode</b> for short programs, and <b>compile mode</b> for standalone binaries.<br>
  The compiler (AXCC) is written in C, depends on nothing outside the C standard library, and produces Windows PE and Linux ELF64 executables.
</p>

<p align="center">
  <img src="docs/assets/modes.svg" alt="AXIS execution modes — Script, Compile, Check" width="600">
</p>

## Philosophy

AXIS exists to explore a simple question: *what does a programming language look
like when it is built by one person, from scratch, and deliberately kept small?*

A few values guide the design:

- **Legibility over cleverness.** The syntax is indentation-based and reads the
  way the code behaves. There are no hidden allocations, no implicit coercions,
  and no magic globals.
- **Small surface area.** The language has around three dozen keywords, ten
  primitive types, and a handful of control-flow forms. If a feature doesn't
  earn its place, it isn't added.
- **One tool, no toolchain.** `axis` is a single self-contained binary. It
  lexes, parses, checks, optimises, assembles, and links by itself. There is
  no runtime, no standard library to install, and no build system to configure.
- **Be honest about what it is.** AXIS is a hobby compiler with a narrow scope.
  It is not a production toolchain, it is not a replacement for anything, and
  the benchmarks in [docs/Benchmarks.md](docs/Benchmarks.md) are measurements,
  not marketing.

The project is shared in case parts of it are useful or interesting to others
working in the same space.

## Installation

**Windows** — run the NSIS installer from [Releases](https://github.com/AGDNoob/axis-lang/releases).  
It installs `axis.exe` + `ax` alias and optionally adds AXIS to your PATH.

**Linux** (x86-64, also in WSL) — one-liner:

```bash
curl -fsSL https://raw.githubusercontent.com/AGDNoob/axis-lang/main/installer/install-linux.sh | bash
```

This clones the repo, compiles AXCC from source (installs `gcc`/`make` if needed), and places the binary in `~/.local/bin/`.

### Building from Source

If you prefer to build manually:

```bash
# Windows (MinGW)
cd axcc
mingw32-make CC=gcc

# Linux
cd axcc
make CC=gcc
```

This produces `axis.exe` (Windows) or `axis` (Linux).

### VS Code Extension

Syntax highlighting, snippets and a built-in linter (`axis check`) are available
on the Visual Studio Marketplace:

[**AXIS Programming Language (axcc)** — marketplace.visualstudio.com](https://marketplace.visualstudio.com/items?itemName=axis-lang.axis-language)

Install it directly from inside VS Code:

```bash
code --install-extension axis-lang.axis-language
```

Or search for **"AXIS"** in the Extensions sidebar (`Ctrl+Shift+X`).

## Usage

```bash
# Script mode — compile + run immediately
axis hello.axis

# Compile mode — produce a standalone binary
axis hello.axis -o hello.exe        # on Windows
axis hello.axis -o hello            # on Linux
axis hello.axis -o hello.exe --pe   # for Windows, also built on Linux
axis hello.axis -o hello --elf      # for Linux, also built on Windows

# Check mode — validate without compiling
axis check program.axis             # syntax + semantic errors
axis check program.axis --all       # + dead code + unused variable warnings
```

A program can have several files. `export` makes a function, field or enum
available to other files, `import` uses it:

```axis
// numbers.axis
export func square(n: i32) -> i32:
    return n * n
```

```axis
// main.axis, in the same folder
mode script

import square from numbers.axis

writeln(square(5))
```

You only pass the main file to `axis`, it finds the others. This is new in
v1.4.0: the [tutorial](docs/guide/14-tutorial-multiple-files.md) shows it step by
step, and [Multiple Files](docs/guide/13-imports.md) has all rules.

## Documentation

| Document | Description |
| -------- | ----------- |
| [Guide](docs/guide/) | Learn AXIS step by step |
| [Examples](code/examples/) | 31 example programs |
| [Technical](docs/technical/) | How AXCC works internally |
| [Benchmarks](docs/Benchmarks.md) | Performance measurements |
| [Changelog](docs/CHANGELOG.md) | Version history |
| [Release Notes](RELEASE_NOTES_v1.4.0.md) | v1.4.0 multiple files, performance and bug fixes |

## License

MIT — see [LICENSE](LICENSE).
