# Tutorial: A Program With Several Files

> **New in v1.4.0**

This chapter splits a program into several files, step by step. All rules are in [Multiple Files](13-imports.md).

## Starting Point

The program is one file, `main.axis`. It has a field, three functions, and the code that uses them:

`main.axis`:

```axis
mode script

Rect: field:
    width: i32 = 0
    height: i32 = 0

func area(r: Rect) -> i32:
    return r.width * r.height

func longest_side(r: Rect) -> i32:
    return larger(r.width, r.height)

func larger(a: i32, b: i32) -> i32:
    when a > b:
        return a
    return b

room: Rect = Rect(5, 4)
writeln(area(room))            # 20
writeln(longest_side(room))    # 5
```

Run it:

```bash
axis main.axis
```

## Moving Code to a Second File

Create `shapes.axis` next to `main.axis`, and move the field and the functions there. Everything that `main.axis` uses needs `export`:

`shapes.axis`:

```axis
export Rect: field:
    width: i32 = 0
    height: i32 = 0

export func area(r: Rect) -> i32:
    return r.width * r.height

export func longest_side(r: Rect) -> i32:
    return larger(r.width, r.height)

func larger(a: i32, b: i32) -> i32:
    when a > b:
        return a
    return b
```

The file has no `mode` line. Only the file you start needs one.

`main.axis` imports the new file:

`main.axis`:

```axis
mode script

import shapes.axis

room: shapes.Rect = shapes.Rect(5, 4)
writeln(shapes.area(room))            # 20
writeln(shapes.longest_side(room))    # 5
```

You still run `axis main.axis`. The compiler finds `shapes.axis` through the `import` line.

## Private Functions

`larger` has no `export`, so it is private. Using it in `main.axis` is an error:

```axis
writeln(shapes.larger(1, 2))    # ERROR
```

```text
  File "main.axis", line 8
    writeln(shapes.larger(1, 2))    # ERROR
            ^
  Error: 'larger' is private in 'shapes.axis', write 'export' in front of it to use it here
```

Private names do not collide. `main.axis` can have its own function `larger`.

## Importing Single Names

List the names to use them without the file in front:

`main.axis`:

```axis
mode script

import Rect, area, longest_side from shapes.axis

room: Rect = Rect(5, 4)
writeln(area(room))            # 20
writeln(longest_side(room))    # 5
```

## Using a Folder

Files can be in folders. Create the folder `output` with the file `report.axis`:

```text
main.axis
shapes.axis
output/
    report.axis
```

`output/report.axis`:

```axis
import Rect, area from ../shapes.axis

export func print_rect(name: str, r: Rect):
    write(name)
    write(": ")
    write(r.width)
    write(" x ")
    write(r.height)
    write(" = ")
    writeln(area(r))
```

A path starts at the folder of the file with the `import` line. `..` is the folder above.

`main.axis`:

```axis
mode script

import Rect from shapes.axis
import output/report.axis

room: Rect = Rect(5, 4)
report.print_rect("Room", room)    # Room: 5 x 4 = 20
```

In the code, the file has the last part of its path as name, without `.axis`: `report`.

Both files import `Rect`. It is the same type in both, because every file is loaded only once.

## Using the Files in Another Program

A second program can import the same files. Create `total.axis` next to `main.axis`:

`total.axis`:

```axis
mode script

import Rect, area from shapes.axis
import output/report.axis

rooms: (Rect; 3) = [Rect(5, 4), Rect(3, 3), Rect(6, 2)]
total: i32 = 0
for room in rooms:
    report.print_rect("Room", room)
    total += area(room)
writeln(total)
```

Output:

```text
Room: 5 x 4 = 20
Room: 3 x 3 = 9
Room: 6 x 2 = 12
41
```

If you change `shapes.axis`, the change applies to both programs. The scripts are compiled again on their next run.

## Compile Mode

Imports work the same in compile mode:

`app.axis`:

```axis
mode compile

import Rect from shapes.axis
import output/report.axis as out

func main() -> i32:
    out.print_rect("Room", Rect(5, 4))
    return 0
```

`as` gives the imported file another name, here `out`.

Build it and run the result:

```bash
# Windows
axis app.axis -o app.exe
./app.exe

# Linux
axis app.axis -o app
./app
```

Output:

```text
Room: 5 x 4 = 20
```

The binary contains the code of all files. The `.axis` files are not needed to run it.

## Checking

`axis check` also checks the imported files:

```bash
axis check app.axis --all
```

```text
app.axis: OK
```

If there is an error in an imported file, the message shows the name of that file.

## Summary

| Goal | Code |
| ---- | ---- |
| Make a function, a field or an enum available to other files | `export` in front of it |
| Import a file | `import shapes.axis`, then `shapes.area(...)` |
| Import single names | `import Rect, area from shapes.axis` |
| Import a file from a folder | `import output/report.axis` |
| Import a file from the folder above | `import ../shapes.axis` |
| Give a file another name | `import output/report.axis as out` |

---

*This is the last chapter of the AXIS Language Guide.*

← [Multiple Files](13-imports.md)
