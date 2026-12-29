# Variables and Types

> To run the examples, put `mode script` in the first line of your file, see [Getting Started](01-getting-started.md#running-the-examples).

## Declaring Variables

Variables are declared with a name, type, and optional initial value:

```axis
x: i32 = 42
name: str = "Alice"
flag: bool = True
```

If you omit the value, the variable is zero-initialized:

```axis
count: i32       # 0
active: bool     # False
```

## Assignment and Aliasing

Assigning a variable copies its value. Both variables are independent afterwards:

```axis
x: i32 = 10
y: i32 = x       # copy
x = 20
writeln(y)       # 10
```

`y: i32 = copy x` does the same. You only need to write `copy` for arrays and array elements, see [Arrays](05-arrays.md).

To give the same variable a second name, use `alias`:

```axis
x: i32 = 10
y: i32 = alias x # y and x share storage
x = 20
writeln(y)       # 20
y = 30
writeln(x)       # 30
```

![Alias vs Copy — shared storage vs independent copy](img/alias-vs-copy.svg)

Rules for `alias`:

- It only works in a declaration, and only with the name of a variable. This can also be an array or a field instance, but not a single element or member.
- Both types must be the same.
- An alias of a `const` variable is `const` too. A `const` alias of a mutable variable is a compile error.
- `update x as type` is a compile error while `x` has an alias, because it changes the type of the variable.

## Integer Types

AXIS has signed and unsigned integers in 8, 16, 32, and 64-bit widths:

| Type | Size | Range |
| ---- | ---- | ----- |
| `i8` | 8-bit | -128 to 127 |
| `i16` | 16-bit | -32,768 to 32,767 |
| `i32` | 32-bit | -2,147,483,648 to 2,147,483,647 |
| `i64` | 64-bit | -9.2×10¹⁸ to 9.2×10¹⁸ |
| `u8` | 8-bit | 0 to 255 |
| `u16` | 16-bit | 0 to 65,535 |
| `u32` | 32-bit | 0 to 4,294,967,295 |
| `u64` | 64-bit | 0 to 18.4×10¹⁸ |

The compiler warns if a number does not fit into the type of its variable:

```axis
x: i8 = 300      # Warning: number does not fit into 'i8' and is cut off
```

## Other Types

| Type | Description |
| ---- | ----------- |
| `bool` | `True` or `False` |
| `str` | String |

Strings support concatenation with `+` and comparison with `==` and `!=` in both script and compile mode.

## Type Annotations

Types are always explicit. There is no type inference:

```axis
a: i32 = 10
b: i64 = 1000000
c: u8 = 255
d: bool = True
e: str = "hello"
```

## Constants

Prefix a variable declaration with `const` to make it immutable after initialization:

```axis
const x: i32 = 42
const arr: (i32; 3) = [1, 2, 3]
```

`const` prevents reassignment, compound assignment (`+=`, etc.), index mutation, and passing the variable as an `update` parameter — all are compile errors.

Enums and fields can also be declared `const`:

```axis
const Color: enum:
    Red
    Green
    Blue

const Player: field:
    x: i32
    y: i32
```

No variable of a `const` field type can be changed after its declaration. Single members can be `const` too, see [Fields](06-fields.md#constant-members). The values of an enum never change, so `const` makes no difference there.

`const` variables cannot be assigned from `input()` — this is a compile error.

## Comments

```axis
// C-style comment
# Python-style comment
```

Both styles work everywhere.

## Next

[Control Flow](03-control-flow.md)
