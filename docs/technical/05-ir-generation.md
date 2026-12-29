# IR Generation

The IR generator (`irgen.c`) transforms the type-checked AST into a flat list of three-address instructions per function.

## IR Design

The IR uses virtual temporaries (unlimited virtual registers) rather than physical registers. Each instruction operates on at most three operands: a destination and up to two sources.

Operand types (`IROperKind`):

- `NONE` — unused operand slot
- `TEMP` — virtual register (numbered sequentially)
- `IMM` — immediate integer value
- `STACK` — place in the stack frame, `--dump-ir` prints it as `[rbp-8]`
- `LABEL` — branch target
- `FUNC` — function reference
- `STR` — index into the string table

## IR Opcodes

50 opcodes organized by category. The generator itself does not need all of them: `MULHI`, `ROL` and `CMOV` come from the optimizer, and `NOP` stands for an instruction that was removed.

### Data Movement

| Opcode | Description |
| --- | --- |
| `MOV` | Copy between temporaries |
| `LOAD_IMM` | Load immediate value |
| `LOAD_STR` | Load string pointer (by string table index) |
| `LOAD_VAR` | Load from stack variable |
| `STORE_VAR` | Store to stack variable |
| `STORE_IND` | Store through pointer (indirect) |

### Arithmetic

| Opcode | Description |
| --- | --- |
| `ADD`, `SUB`, `MUL`, `DIV`, `MOD` | Binary arithmetic |
| `NEG` | Unary negation |
| `MULHI` | Upper half of a 128-bit product |

### Bitwise

| Opcode | Description |
| --- | --- |
| `BIT_AND`, `BIT_OR`, `BIT_XOR` | Bitwise logic |
| `SHL`, `SHR` | Shift left, shift right (arithmetic or logical, depending on the type) |
| `ROL` | Rotate left |

### Comparison

| Opcode | Description |
| --- | --- |
| `CMP_EQ`, `CMP_NE` | Equality |
| `CMP_LT`, `CMP_LE`, `CMP_GT`, `CMP_GE` | Relational |
| `LOG_NOT` | Logical negation |
| `CMOV` | Copy a value if a condition is true |

Each comparison produces 0 or 1 in the destination temporary.

### Control Flow

| Opcode | Description |
| --- | --- |
| `LABEL` | Branch target |
| `JMP` | Unconditional jump |
| `JZ` | Jump if zero |
| `JNZ` | Jump if not zero |

### Functions

| Opcode | Description |
| --- | --- |
| `ARG` | Pass an argument: its number and the value. All `ARG`s stand directly before their `CALL` |
| `CALL` | Call function |
| `RET` | Return with value |
| `RET_VOID` | Return without value |

### I/O

| Opcode | Description |
| --- | --- |
| `WRITE` | Output value |
| `READ` | Read a line as a number (0) or as text (1), or ask if the last input has failed (3). The variant is an immediate operand |

### Memory

| Opcode | Description |
| --- | --- |
| `INDEX_LOAD` | Load from base + index × scale + offset |
| `INDEX_STORE` | Store to base + index × scale + offset |
| `FIELD_LOAD` | Load field member |
| `FIELD_STORE` | Store field member |
| `LEA` | The address of a variable, element or member |
| `MEMCPY` | Copy memory block |

### Type Conversion

| Opcode | Description |
| --- | --- |
| `SEXT` | Sign-extend to larger type |
| `ZEXT` | Zero-extend to larger type |
| `TRUNC` | Truncate to smaller type |

### Strings

| Opcode | Description |
| --- | --- |
| `STR_CONCAT` | Join two strings |
| `STR_EQ` | Compare two strings |

### System

| Opcode | Description |
| --- | --- |
| `SYSCALL` | Reserved. The semantic analyzer rejects `syscall`, it is not supported yet |

## Translation Patterns

### Expressions

Binary operations are decomposed into three-address form:

```text
a + b * c
→
  t0 = LOAD_VAR a
  t1 = LOAD_VAR b
  t2 = LOAD_VAR c
  t3 = MUL t1, t2
  t4 = ADD t0, t3
```

Short-circuit evaluation for `and`/`or` generates conditional jumps:

```text
x and y
→
  t0 = <evaluate x>
  JZ t0, label_false
  t1 = <evaluate y>
  t2 = MOV t1
  JMP label_end
label_false:
  t2 = LOAD_IMM 0
label_end:
```

`or` does the same with `JNZ` and the value 1.

### Control Flow Patterns

`when`/`else` maps to conditional jumps:

```text
when condition:
    body
else:
    alt
→
  t0 = <condition>
  JZ t0, else_label
  <body>
  JMP end_label
else_label:
  <alt>
end_label:
```

`while` loops use a back-edge jump:

```text
while condition:
    body
→
loop_start:
  t0 = <condition>
  JZ t0, loop_end
  <body>
  JMP loop_start
loop_end:
```

`for` loops over ranges are decomposed into equivalent `while` loops with an iterator variable.

### Function Calls

Arguments are emitted as `ARG` instructions, then a `CALL`:

```text
result = foo(a, b)
→
  t0 = LOAD_VAR a
  t1 = LOAD_VAR b
  ARG 0, t0
  ARG 1, t1
  t2 = CALL foo
```

Arrays and fields are passed as an address, and the called function starts with a `MEMCPY` of them. An `update` parameter has a hidden second argument, the address where the function writes the value back before it returns. The optimizer often removes these copies ([Optimizations](08-optimizations.md)).

### Scripts

Top-level statements of a script become a function of their own. Everything else is the same in both modes.

### String Table

String literals are collected into a string table during IR generation. Each string gets an index, and `LOAD_STR` references it by index. The PE writer puts these strings into the `.rdata` section, the ELF writer into the second segment.

## Next

[x64 Code Generation](06-x64-codegen.md)
