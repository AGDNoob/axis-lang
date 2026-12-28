# Multiple Files

> **New in v1.4.0.** This chapter explains all rules. If you want to try it out first, start with the [tutorial](14-tutorial-multiple-files.md), it builds a program with several files step by step.

A program can be split into several files. With `export`, a file says what other files can use. With `import`, another file uses it.

`geometry.axis`:

```axis
export Vec2: field:
    x: i32 = 0
    y: i32 = 0

export func length2(v: Vec2) -> i32:
    return square(v.x) + square(v.y)

func square(n: i32) -> i32:
    return n * n
```

`main.axis`, in the same folder:

```axis
mode script

import geometry.axis

v: geometry.Vec2 = geometry.Vec2(3, 4)
writeln(geometry.length2(v))    # 25
```

You only start the main file:

```bash
axis main.axis
```

The compiler finds the other files through the `import` lines and builds one program from all of them.

## Importing

`import geometry.axis` loads this file. Everything it exports can be used with the name of the file in front, as above. The ending `.axis` only belongs in the import line, in the code it is just `geometry`.

To use names without the file in front, list them:

```axis
import Vec2, length2 from geometry.axis

v: Vec2 = Vec2(3, 4)
writeln(length2(v))    # 25
```

This only makes the listed names available, `geometry.length2` does not work here. If you want both, write both lines.

`as` gives a file or a name another name in this file:

```axis
import geometry.axis as geo
import length2 as squared_length from geometry.axis

v: geo.Vec2 = geo.Vec2(3, 4)
writeln(squared_length(v))    # 25
```

`import` lines stand at the top of the file, after `mode` and before all other code. Every line imports from one file.

## Folders

`/` stands between folders, `..` is the folder above. The name of the file, without `.axis`, is the name you use in the code:

```text
project/
    main.axis              import shapes/circle.axis       → circle.area
    common/
        text.axis
    shapes/
        circle.axis        import ../common/text.axis      → text.headline
```

- A path starts at the folder of the file with the `import` line. It does not matter in which folder you run `axis`.
- Write the path with the ending `.axis`, and with `/` on Windows too. It has no quotes and no `./` in front.
- The names of files and folders can have letters, digits and `_`. They cannot start with a digit and cannot be a keyword, such as `match`.
- Upper and lower case have to match, on Windows too. Otherwise a program could work on Windows and fail on Linux.

## What Can Be Exported

Functions, fields and enums can be exported, everything else cannot. To share a fixed value, export a function that returns it:

```axis
export func max_players() -> i32:
    return 4
```

Everything without `export` is private: only its own file can use it. In the first example, `main.axis` cannot call `geometry.square`.

An exported function or field can only use exported types. Otherwise other files could not use it:

```axis
Vec2: field:
    x: i32 = 0
    y: i32 = 0

export Player: field:
    name: str = ""
    position: Vec2         # ERROR: Vec2 is private
```

## Names

An imported name cannot be the same as another imported name, or as a function, field or enum of the file. Use `as` to give it another name. A variable or a parameter cannot have the name of an imported file.

Different files can use the same name for different things. If two files define `Vec2`, these are two different types.

Imports are not passed on. If `player.axis` imports `Vec2` from `geometry.axis`, other files import `Vec2` from `geometry` too, not from `player`. It is the same type everywhere, because every file is loaded only once.

Two files can also import each other.

## Modes

The file you start decides if the program is a script or a standalone binary. Imported files do not need a `mode` line, and if they have one, it does not matter. `main()` is a normal function in an imported file.

An imported file cannot have code outside of functions, so most scripts cannot be imported. If two scripts need the same function, move it to a third file and import it in both.

## Checking

`axis check main.axis` checks the imported files too. Every message shows the file it is about:

```text
  File "geometry.axis", line 9
        return n * m
                   ^
  Error: Undefined variable: m

1 error found in main.axis and the files it imports
```

You can also check a file that is only imported. It does not need a `main()` function if it exports something:

```bash
axis check geometry.axis
```

```text
geometry.axis: OK
```

## Common Mistakes

The ending of the file is missing:

```text
  File "main.axis", line 3
    import geometry
           ^
  Error: write 'import geometry.axis', with the ending of the file
```

The ending is also in the code:

```text
  File "main.axis", line 6
    writeln(geometry.axis.length2(v))
                     ^
  Error: write 'geometry.length2' here, '.axis' only belongs in the import line
```

The name is private:

```text
  File "main.axis", line 5
    writeln(geometry.square(5))
            ^
  Error: 'square' is private in 'geometry.axis', write 'export' in front of it to use it here
```

The file in front of the name is missing:

```text
  File "main.axis", line 6
    writeln(length2(v))
            ^
  Error: 'length2' is not defined here, write 'geometry.length2' or import the name
```

The file is in another folder:

```text
  File "main.axis", line 3
    import circle.axis
           ^
  Error: cannot find 'circle.axis' (imports are relative to the folder of this file)
```

The imported file is a script with code outside of functions:

```text
  File "main.axis", line 3
    import double from tool.axis
                       ^
  Error: 'tool.axis' cannot be imported, it has code outside of functions (line 6)
```

## Not Supported

- Exporting variables and constants
- Importing everything without a prefix (`import * from geometry.axis`)
- Passing on imported names to other files
- Search paths and packages: an import is always the path of a file
- Compiling files separately: the compiler always builds the whole program

## Next

[Tutorial: A Program With Several Files](14-tutorial-multiple-files.md)
