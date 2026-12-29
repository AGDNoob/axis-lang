# Parser

The parser (`parser.c`) is a recursive descent parser that transforms the token stream into an Abstract Syntax Tree (AST).

## Operator Precedence

From lowest to highest:

| Level | Operators | Associativity |
| --- | --- | --- |
| 1 | `or` | Left |
| 2 | `and` | Left |
| 3 | `\|` (bitwise OR) | Left |
| 4 | `^` (bitwise XOR) | Left |
| 5 | `&` (bitwise AND) | Left |
| 6 | `==` `!=` | Left |
| 7 | `<` `<=` `>` `>=` | Left |
| 8 | `<<` `>>` | Left |
| 9 | `+` `-` | Left |
| 10 | `*` `/` `%` | Left |
| 11 | `-` `not` `!` (unary) | Right (prefix) |
| 12 | `[]` `.` (index, field access) | Left (postfix) |

## AST Node Types

### Expressions (16 kinds)

| Kind | Description |
| --- | --- |
| `INT_LIT` | Integer constant |
| `STRING_LIT` | String constant |
| `BOOL_LIT` | `True` or `False` |
| `IDENT` | Variable reference |
| `BINARY` | Binary operation (op, left, right) |
| `UNARY` | Unary operation (op, operand) |
| `CALL` | Function call or constructor of a field (name, arguments) |
| `INDEX` | Array index `arr[i]` |
| `FIELD_ACCESS` | Field member access `obj.member` |
| `ENUM_ACCESS` | Enum variant access `Color.Red` |
| `ARRAY_LIT` | Array literal |
| `COPY` | Copy expression (`copy expr`) |
| `COPY_CAST` | Copy with type cast (`copy expr as type`) |
| `RANGE` | `range(start, end)` with optional step, only in `for` loops |
| `INPUT` | Built-in `input()` / `input(prompt)` expression |
| `INPUT_FAILED` | Per-variable input failure check (`var_input_failed()`) |

### Statements (17 kinds)

| Kind | Description |
| --- | --- |
| `VAR_DECL` | Variable declaration (always with a type), also with `const` or `alias` |
| `ASSIGN` | Variable assignment |
| `INDEX_ASSIGN` | Array element assignment |
| `FIELD_ASSIGN` | Field member assignment |
| `COMPOUND_ASSIGN` | `+=`, `-=`, `*=`, etc. |
| `EXPR` | Expression used as statement |
| `WRITE` | Output statement |
| `IF` | Conditional with optional else |
| `WHILE` | While loop, with an optional label |
| `REPEAT` | Infinite loop, with an optional label |
| `FOR` | For loop (range or array iteration), with an optional label |
| `BREAK` | Exit the innermost loop, or the one with the given label |
| `CONTINUE` | Skip to the next iteration of this loop |
| `RETURN` | Return from function |
| `MATCH` | Pattern matching statement |
| `SYSCALL` | System call, not supported yet: the semantic analyzer reports an error |
| `UPDATE_CAST` | Update variable type (`update name as type`) |

### Top-Level Definitions

- **Functions** (`ASTFunction`): Name, typed parameter list, return type, body statements
- **Fields** (`ASTFieldDef`): Named struct type with members and optional default values
- **Enums** (`ASTEnumDef`): Named enum with variants, optional explicit values, optional underlying type

### Imports and Exports

- **Imports** (`ASTImport`): Path without the ending `.axis`, the name used in this file, and for `import a, b from file.axis` a list of names (`ASTImportName`)

`import` lines stand after `mode` and before all other code. The parser only stores them and does not open any file. This is the job of the module loader (see [Architecture](01-architecture.md#programs-with-several-files)).

`export` in front of a function, field or enum sets `is_exported` in its AST node.

`import`, `export` and `from` are not keywords of the lexer. The parser recognizes them by the word that follows, similar to `alias`, so variables and functions with these names keep working.

A type, a call and an enum access with `::` store the file that is written in front of them: `geometry.Vec2`, `geometry.length2(v)`, `geometry.Axis::X`. The parser cannot tell `geometry.Axis.X` from the member of a variable, so this becomes a `FIELD_ACCESS`. The module loader finds out what it is.

## Block Parsing

Blocks are delimited by `INDENT`/`DEDENT` tokens from the lexer. The parser expects:

```text
statement:
    NEWLINE
    INDENT
    statement+
    DEDENT
```

This mirrors Python's indentation rules.

## Next

[Semantic Analysis](04-semantic-analysis.md)
