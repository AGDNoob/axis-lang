# Enums and Match

> To run the examples, put `mode script` in the first line of your file, see [Getting Started](01-getting-started.md#running-the-examples).

## Enums

Enums define a set of named constants:

```axis
Color: enum:
    Red
    Green
    Blue
```

Values auto-increment from 0 (`Red = 0`, `Green = 1`, `Blue = 2`).

### Using Enums

```axis
c: Color = Color.Red

when c == Color.Green:
    writeln("green")
```

### Explicit Values

```axis
Status: enum:
    Pending = 0
    Active = 1
    Completed = 100
```

### Custom Underlying Type

By default, enums use `i32`. You can specify a different integer type:

```axis
SmallStatus: enum u8:
    Off
    On

BigId: enum i64:
    First
    Second
```

Supported types: `i8`, `i16`, `i32`, `i64`, `u8`, `u16`, `u32`, `u64`. A value that does not fit into the type is an error.

> **New in v1.4.0:** enums with `i64` or `u64` can have values above 32 bits.

### Enums in Other Files

> **New in v1.4.0**

With `export` in front, an enum can be used in other files: `export Color: enum:`. See [Multiple Files](13-imports.md).

## Match Statements

Match provides pattern matching on values:

```axis
x: i32 = 2
match x:
    1:
        writeln("one")
    2:
        writeln("two")
    3:
        writeln("three")
    _:
        writeln("other")
```

Output: `two`

The `_` is a wildcard that matches anything not covered by the other cases.

### Match with Enums

```axis
Color: enum:
    Red
    Green
    Blue

c: Color = Color.Green
match c:
    Color.Red:
        writeln("Red")
    Color.Green:
        writeln("Green")
    Color.Blue:
        writeln("Blue")
```

## Next

[Operators](08-operators.md)
