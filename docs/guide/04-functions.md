# Functions

## Defining Functions

```axis
func greet():
    writeln("Hello!")

func add(a: i32, b: i32) -> i32:
    return a + b
```

- `func` starts a function definition
- Parameters have explicit types
- `-> type` declares the return type; `return` returns a value

## Calling Functions

```axis
greet()
result: i32 = add(10, 20)
writeln(result)    # 30
```

## The `update` Modifier

By default, parameters are passed by value and are read-only. To modify the caller's variable, use `update`:

![Normal parameter vs update parameter](img/update-modifier.svg)

```axis
func double(update x: i32):
    x = x * 2

val: i32 = 5
double(val)
writeln(val)    # 10
```

A parameter without a modifier cannot be changed inside the function, the compiler reports an error. To change it without touching the caller's variable, use `copy`:

```axis
func try_double(copy x: i32):
    x = x * 2    # modifies local copy only

val: i32 = 5
try_double(val)
writeln(val)    # still 5
```

## Multiple `update` Parameters

You can have multiple `update` parameters. This makes things like swap straightforward:

```axis
func swap(update a: i32, update b: i32):
    temp: i32 = a
    a = b
    b = temp

x: i32 = 1
y: i32 = 2
swap(x, y)
writeln(x)    # 2
writeln(y)    # 1
```

## Compile Mode: `main()`

In compile mode, your program needs a `main()` function that returns `i32`. The return value becomes the process exit code:

```axis
mode compile

func main() -> i32:
    writeln("Running")
    return 0
```

Other functions work the same in both modes.

## Functions in Other Files

> **New in v1.4.0**

With `export` in front of `func`, other files can import a function. See [Multiple Files](13-imports.md), or follow the [tutorial](14-tutorial-multiple-files.md).

## Next

[Arrays](05-arrays.md)
