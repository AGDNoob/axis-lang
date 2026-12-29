# Semantic Analysis

The semantic analyzer (`semantic.c`) performs type checking, scope analysis, and stack layout calculation across multiple passes.

## Passes

The analyzer runs six passes over the AST:

1. **Pass 0a — Collect field definitions**: Registers all `field` (struct) types in the symbol table so they can be referenced before their definition.
2. **Pass 0b — Collect enum definitions**: Registers all `enum` types, assigns auto-incremented values to variants.
3. **Pass 1 — Collect function signatures**: Records every function's name, parameter types, and return type. This allows functions to call each other regardless of definition order.
4. **Pass 1b — Analyze default values**: Type checks the default values of field members. They can call functions, so the signatures have to be known.
5. **Pass 2 — Analyze function bodies**: Full type checking for statements and expressions inside functions.
6. **Pass 3 — Analyze top-level statements** (script mode only): Type checks the top-level code outside of functions.

![Semantic analysis passes — Registration → Analysis](img/semantic-passes.svg)

## Programs with Several Files

The analyzer always sees one program. Before it starts, the module loader has merged all files and has replaced every name from another file by its unique name, such as `geometry.Vec2` (see [Architecture](01-architecture.md#programs-with-several-files)). So the symbol tables need no rules for imports, and two private functions with the same name in different files do not clash.

The analyzer only needs the files for its messages: every function, field and enum knows its source file. Names from another file are shown with their file, as in `Arg 1 to 'geometry.length2': expected geometry.Vec2, got i32`. In an error inside of `geometry.axis` itself, the prefix is left out.

## Type System

Defined in `axis_common.h`:

| Category | Types |
| --- | --- |
| Void | `void` |
| Boolean | `bool` |
| Signed integers | `i8`, `i16`, `i32`, `i64` |
| Unsigned integers | `u8`, `u16`, `u32`, `u64` |
| Strings | `str` |
| Composite | `array`, `field`, `enum` |

Type sizes: `bool`/`i8`/`u8` = 1 byte, `i16`/`u16` = 2, `i32`/`u32` = 4, `i64`/`u64`/`str` = 8.

## Types of Expressions

Variables always have a declared type. For expressions, the analyzer finds out the type and compares it with the one that is needed:

- Integer literals are `i32`, or `i64`/`u64` if they need more room. Where another integer type is needed, a literal gets this type
- Boolean literals → `bool`
- String literals → `str`
- Expressions inherit their type from operand types

The inferred type is stored on each `ASTExpr` node in the `inferred_type` field.

## Scope Analysis

The analyzer maintains a scoped symbol table as a linked list of scope frames. Each scope has a pointer to its parent scope. Variable lookups walk up the chain.

Per symbol, the table tracks:

- Name and type
- Mutability
- Stack offset (negative, from the end of the stack frame)
- Whether it is a parameter

Loop depth is tracked to validate that `stop` and `skip` only appear inside loops.

### Type Changes

`update x as type` gives a symbol another type, and a new stack slot if the type is larger. The analyzer keeps a list of all changes, so it can undo them: every path of a `when` or `match` starts with the same types. After the last path, `join_paths()` finds for each changed variable the type that can hold the values of all paths. Paths that end with `return`, `stop` or `skip` do not count.

The start of a loop is also reached from its end, so its types have to be known before the body is analyzed. `enter_loop_types()` collects all casts in the body first, and gives each variable its largest type.

The results are the `joins` of the statement: name, type and stack slot. The IR generator converts the variables to them at the end of every path, before a loop, and at every `stop` and `skip`.

## Stack Layout

During analysis, each local variable is assigned a stack offset. Offsets grow downward from the end of the stack frame. Numbers and strings are aligned to their size:

```text
[end - 4]   ← first local, i32
[end - 8]   ← second local, i32
[end - 16]  ← third local, i64
...
```

All variables together have 8 MB, the size of the stack. If a function needs more, the analyzer reports an error.

The total size is recorded per function. The final stack frame is often smaller, because the optimizer moves variables into registers.

## Next

[IR Generation](05-ir-generation.md)
