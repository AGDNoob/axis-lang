# Script Mode

## What It Is

Script mode compiles your AXIS code to a native binary, caches it, and runs it. On subsequent runs with unchanged source, the cached binary is reused — skipping compilation entirely.

```axis
mode script

writeln("This compiles to native code and runs")
```

## Running

```bash
./axis program.axis
```

No `-o` flag, no build step. Just run.

## How the Cache Works

![Script mode cache workflow](img/script-cache.svg)

On first run:

1. AXCC compiles the `.axis` file to a native binary
2. The binary is stored in an `__axcache__/` directory next to the source file
3. The binary is executed

On subsequent runs:

1. AXCC compares the contents of the script and of all files it imports with the last run
2. If nothing has changed, it runs the cached binary directly
3. If something has changed, it recompiles and updates the cache

> **Changed in v1.4.0:** the cache compares contents. Before, it compared the time of the last change.

## Structure

Script mode programs have top-level statements. No `main()` function needed:

```axis
mode script

x: i32 = 10
y: i32 = 20
writeln(x + y)

func helper(a: i32) -> i32:
    return a * 2

result: i32 = helper(x)
writeln(result)
```

Functions can be defined anywhere and called from top-level code. They can also be in other files, see [Multiple Files](13-imports.md).

## Performance

A script becomes native code, like a program in compile mode. The first run includes the compilation: a few milliseconds for a usual script, about a tenth of a second for one with 10,000 lines on Windows and half of that on Linux. After that, the script starts from the cache, until you change it.

> **New in v1.4.0:** scripts are optimized.

Scripts are optimized in a way that takes no noticeable time: every function on its own. The `-O` flags have no effect. Compile mode looks at the whole program, for example it puts small functions into the place where they are called. So a program that calculates a lot is still faster there. A script with more than about 6,000 lines is not optimized at all, so that it starts at once.

See [Benchmarks](../Benchmarks.md) for measurements.

## Next

[Compile Mode](11-compile-mode.md)
