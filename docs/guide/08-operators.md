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

Use `copy ... as` to produce a widened value, and `update ... as` to narrow a variable in place:

```axis
x: i32 = 1000
wide: i64 = copy x as i64    # widening — sign-extended

y: i32 = 300
update y as i8               # narrows y in place — truncated; compiler warns
```

Widening (`copy ... as`) sign-extends signed types and zero-extends unsigned types. Narrowing (`update ... as`) truncates the value and emits a compiler warning.

> **Changed in v1.4.0:** casts in branches and loops keep the value of the variable, as described here. Before, it was lost if the branch did not run.

`update x as type` changes the type of `x` for all code below it. If the cast is in a branch, nobody knows before the program runs if it happens. So below the branch, `x` has the larger one of the two types, and keeps its value in both cases:

```axis
n: i32 = input()
x: i32 = 5
when n > 3:
    update x as i64
    x *= 1000000000
writeln(x)                   # an i64: 5 or 5000000000

y: i32 = 1000
when n > 3:
    update y as i8           # an i8 until the end of this block
writeln(y)                   # an i32 again: 1000 or -24
```

- The larger type is the one that can hold all values of the other one. There is none for `i32` and `u32`, so such a cast is a compile error. Use a new variable instead: `z: u32 = copy x as u32`.
- A branch that ends with `return`, `stop` or `skip` does not count, because the code below it does not run then.
- In a loop, `x` has its largest type from the first round on, because the start of the loop also runs after the cast.
- An `update` parameter can be cast too. The variable of the caller keeps its type, so the value is converted back when the function returns.

An optimized program needs a single instruction for each conversion, and no memory if the variable is in a register.

Casts between equal-size types are no-ops and are eliminated by the compiler. Casting between `bool` and any integer type is a compile error.

## Next

[I/O](09-io.md)
