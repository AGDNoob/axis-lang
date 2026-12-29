# Command-Line Interface

The AXIS compiler (`axis`) is invoked from the terminal. This chapter covers all subcommands, flags, and options.

---

## Subcommands

![Subcommand routing overview](img/cli-routing.svg)

### `axis run`

Run a script-mode file. The compiler compiles the file into `__axcache__/` and immediately executes it.

```bash
axis run hello.axis
```

Compile-mode files are rejected — use `build` for those. Format flags (`--pe`, `--elf`) are ignored with a warning.

### `axis build`

Compile a compile-mode file to a standalone binary.

```bash
axis build program.axis -o program.exe    # Windows
axis build program.axis -o program        # Linux
```

Script-mode files are rejected — use `run` for those.

### `axis check`

Validate a source file **without** generating code or running it. The compiler runs the lexer, the parser and the semantic analyzer, and reports several errors at once instead of stopping at the first.

```bash
axis check program.axis --all
```

> **New in v1.4.0**

Imported files are checked too. You can also check a file that is only imported: if it exports something, it does not need a `main()` function. See [Multiple Files](13-imports.md#checking).

See [Check Flags](#check-flags) below for the available warning flags.

### `axis help`

Print usage information. Same as `axis -h` or `axis --help`.

### Auto-Detect Mode

If no subcommand is given, the compiler peeks at the `mode` declaration:

- **Script file** → cached in `__axcache__/` and executed (like `run`)
- **Compile file** → compiled to binary (like `build`); prompts for output path if `-o` is not set

A file without a `mode` line is a compile file.

```bash
axis hello.axis          # script  → runs it
axis program.axis        # compile → builds it, asks for the name of the output
```

---

## Output Options

| Flag | Description |
| ---- | ----------- |
| `-o <file>` | Set output file path. Default: input name with `.exe` (Windows) or no extension (Linux). With `-o`, the name is used as it is, so write `.exe` yourself on Windows. |
| `--pe` | Force output as Windows PE executable. |
| `--elf` | Force output as Linux ELF64 executable. |

`--pe` and `--elf` only apply to `build` and auto-detect compile mode. They are ignored (with a warning) when running scripts.

---

## Optimization Levels

| Flag | Description |
| ---- | ----------- |
| `-O0` | No optimization. The code follows the source line by line. |
| `-O1` | Optimize, but keep the program small. |
| `-O2` | **Default.** Optimize for speed: more functions are inlined, short loops become straight code. |
| `-O3` | Faster loops over arrays and more inlining. The program can grow a lot. |
| `-Os` | Optimize for size. |

![Optimization levels](img/cli-opt-levels.svg)

> **Changed in v1.4.0:** every level does something different. In v1.3.1, `-O1`, `-O2` and `-Os` were the same.

A program does the same at every level, only faster or slower. The step from `-O0` to `-O1` is the largest, `-O3` helps mostly programs that work on arrays ([Benchmarks](../Benchmarks.md)).

The levels are for compile mode. Scripts are always optimized in the same way, with what takes no noticeable time ([Script Mode](10-script-mode.md#performance)).

---

## Debug / Dump Flags

| Flag | Description |
| ---- | ----------- |
| `--dump-tokens` | Print the token stream after lexing. |
| `--dump-ast` | Print the syntax tree after parsing. |
| `--dump-ir` | Print the IR after optimization. |
| `--dump-x64` | Print x86-64 code generation info. |
| `-v`, `--verbose` | Verbose output — prints stage-by-stage progress and statistics. |

---

## Check Flags

These flags only apply to the `check` subcommand:

![Check mode pipeline](img/cli-check-pipeline.svg)

| Flag | Description |
| ---- | ----------- |
| `--unused` | Warn about unused local variables and unused imports. Function parameters don't trigger this. |
| `--dead` | Warn about unreachable code (after `return`, `stop`, `skip`). |
| `--all` | Enable all warnings (`--dead` + `--unused`). |
| `--stdin` | Read the text of the file from standard input, see [below](#text-from-standard-input). |

`--unused`, `--dead` and `--all` only add warnings. Syntax and types are always checked.

### Example: Unreachable Code

```axis
mode compile

func main() -> i32:
    return 0
    writeln("This will never run")    # warning!
```

```bash
axis check program.axis --dead
```

```text
  File "program.axis", line 5
        writeln("This will never run")    # warning!
        ^
  Warning: unreachable code after return
program.axis: OK
```

### Example: Unused Variables

```axis
mode compile

func main() -> i32:
    x: i32 = 42          # warning — never used
    y: i32 = 10
    writeln(y)
    return 0
```

```bash
axis check program.axis --unused
```

```text
  File "program.axis", line 4
        x: i32 = 42          # warning — never used
        ^
  Warning: unused variable 'x'
program.axis: OK
```

### Error Collection

In `check` mode, the compiler does not stop at the first error. If the syntax and the imports are correct, it reports the first type error of every function:

```bash
axis check broken.axis
```

```text
  File "broken.axis", line 4
        return n / count
                   ^
  Error: Undefined variable: count

  File "broken.axis", line 7
        name: i32 = "AXIS"
        ^
  Error: Type mismatch in 'name': expected i32, got str

2 errors found in broken.axis
```

This makes `axis check` useful in CI pipelines and editors.

### Text From Standard Input

> **New in v1.4.0**

With `--stdin`, the text of the file comes from standard input. This is meant for editors, which can check a file before it is saved:

```bash
axis check --stdin src/program.axis < unsaved.txt
```

```text
  File "src/program.axis", line 3
    x: i32 = "five"
    ^
  Error: Type mismatch in 'x': expected i32, got str

1 error found in src/program.axis
```

The path is only used for the messages and to find the imported files. The file itself does not have to exist. Imported files are read from the disk.

---

## Info Flags

| Flag | Description |
| ---- | ----------- |
| `-h`, `--help` | Show usage help and exit. |
| `--version`, `-V` | Print version (`axis 1.4.0`) and exit. |

## Next

[Multiple Files](13-imports.md)
