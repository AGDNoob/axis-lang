# Operators

> To run the examples, put `mode script` in the first line of your file, see [Getting Started](01-getting-started.md#running-the-examples).

## Number Literals

AXIS supports three integer literal formats:

| Format | Prefix | Example |
| ------ | ------ | ------- |
| Decimal | *(none)* | `42` |
| Hexadecimal | `0x` / `0X` | `0xFF` |
| Binary | `0b` / `0B` | `0b1010` |

Underscores can be used as visual separators in any format:

```axis
million: i32 = 1_000_000
flags: i32 = 0b1111_0000
color: i32 = 0xFF_00_FF
```

Negative literals use the `-` prefix: `-100`, `-0xFF`.

## Arithmetic

| Operator | Description |
| -------- | ----------- |
| `+` | Addition |
| `-` | Subtraction |
| `*` | Multiplication |
| `/` | Division |
| `%` | Modulo |

```axis
a: i32 = 10
b: i32 = 3
writeln(a + b)    # 13
writeln(a - b)    # 7
writeln(a * b)    # 30
writeln(a / b)    # 3
writeln(a % b)    # 1
```

A result that does not fit the type wraps around: `2147483647 + 1` is `-2147483648` for `i32`. This also goes for the smallest number divided by `-1`, which stays the same. `/` leaves out everything behind the decimal point, and the result of `%` has the sign of the left side: `-7 / 2` is `-3`, `-7 % 2` is `-1`.

Dividing by zero stops the program with `runtime error: division by zero`.

## Comparison

| Operator | Description |
| -------- | ----------- |
| `==` | Equal |
| `!=` | Not equal |
| `<` | Less than |
| `<=` | Less or equal |
| `>` | Greater than |
| `>=` | Greater or equal |

Returns `bool`.

## Logical

| Operator | Description |
| -------- | ----------- |
| `and` | Logical AND (short-circuit) |
| `or` | Logical OR (short-circuit) |
| `not` / `!` | Logical NOT |

```axis
x: i32 = 5
when x > 0 and x < 10:
    writeln("single digit positive")
```

## Bitwise

| Operator | Description |
| -------- | ----------- |
| `&` | AND |
| `\|` | OR |
| `^` | XOR |
| `<<` | Left shift |
| `>>` | Right shift |

```axis
a: i32 = 0b1100
b: i32 = 0b1010
writeln(a & b)     # 8  (0b1000)
writeln(a | b)     # 14 (0b1110)
writeln(a ^ b)     # 6  (0b0110)
writeln(a << 1)    # 24 (0b11000)
writeln(a >> 1)    # 6  (0b0110)
```

## Compound Assignment

All arithmetic and bitwise operators have compound variants:

```axis
x: i32 = 10
x += 5     # 15
x -= 3     # 12
x *= 2     # 24
x /= 4     # 6
x %= 5     # 1

y: i32 = 0xFF
y &= 0x0F  # 15
y |= 0xF0  # 255
y ^= 0xFF  # 0
y <<= 4
y >>= 2
```

Compound assignment works on variables, array elements, and field members.

## Type Casting

`copy x as type` gives you the value of `x` in another type. `update x as type` changes the type of `x` itself:

```axis
x: i32 = 1000
wide: i64 = copy x as i64    # a new variable, x is still an i32

y: i32 = 300
update y as i8               # from here on, y is an i8
writeln(y)                   # 44
```

A larger type keeps the value. A smaller type cuts the number off if it does not fit, like the 300 above, so the compiler prints a warning.

Be careful with negative numbers: unsigned types do not have them. `-5` becomes `18446744073709551611` as a `u64`, and there is no warning.

Only integers can be cast. A `bool` cannot become a number, and a number cannot become a `bool`.

### Casts in Branches and Loops

> **Changed in v1.4.0**

If `update x as type` is in a branch, it only happens when the branch runs. Below the branch, `x` has the larger one of the two types, so it keeps its value in both cases:

```axis
n: i32 = input()
x: i32 = 5
when n > 3:
    update x as i64
    x *= 1000000000
writeln(x)                   # an i64: 5 or 5000000000
```

- Neither of `i32` and `u32` can hold all values of the other one. Such a cast in a branch is a compile error, use a new variable instead: `z: u32 = copy x as u32`.
- If a loop casts a variable, the variable has the larger type in the whole loop.
- An `update` parameter can be cast too. The variable of the caller keeps its type.

## Next

[I/O](09-io.md)
