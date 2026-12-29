# Lexer

The lexer (`lexer.c`) converts source text into a flat array of tokens. It goes through the text once, `lexer_next()` returns one token after the other.

## Token Types

AXCC defines 89 token types in `axis_token.h`:

- **Literals**: `INT_LIT` (decimal, hex `0xFF`, binary `0b1010`), `STRING_LIT`, `TRUE` and `FALSE` (`True`/`False`)
- **Keywords**: 42 keywords covering control flow (`when`, `else`, `while`, `repeat`, `loop`, `for`, `in`, `stop`, `break`, `skip`, `continue`, `match`), types (`i8`–`i64`, `u8`–`u64`, `bool`, `str`), I/O (`write`, `writeln`, `input`), functions (`func`, `return`, `update`, `copy`), and declarations (`field`, `enum`, `const`, `mode`). Some have two spellings for the same token: `repeat` and `loop`, `stop` and `break`, `skip` and `continue`
- **Labels**: `@name` is one token (`FLAG`)
- **Operators**: Arithmetic, comparison, logical (`and`, `or`, `not`), bitwise, compound assignment
- **Structural**: `INDENT`, `DEDENT`, `NEWLINE`, `EOF`, parentheses, brackets, colons, commas

## Indentation Handling

AXIS uses indentation to define blocks (like Python). The lexer manages this by:

1. Maintaining an indent stack (max depth 128) tracking the current indentation level
2. At the start of each line, counting leading spaces. A tab counts as 4 spaces, tabs and spaces in the same indentation are an error
3. If the indent increases: push onto the stack, emit an `INDENT` token
4. If the indent decreases: pop the stack (possibly multiple levels), emit as many `DEDENT` tokens as needed. An indent that matches none of the outer levels is an error

Multiple `DEDENT` tokens can be emitted for a single line. These are queued in a pending buffer and returned one at a time on subsequent `lexer_next()` calls. Blank lines and lines with only a comment do not change the indentation.

## Number Literals

The lexer recognizes three integer formats:

| Format | Prefix | Example |
| --- | --- | --- |
| Decimal | none | `42`, `1_000_000` |
| Hexadecimal | `0x` | `0xFF`, `0xDEAD` |
| Binary | `0b` | `0b1010`, `0b11111111` |

Underscores are allowed in all literals for readability.

## String Literals

Strings are double-quoted with these escape sequences:

| Escape | Meaning |
| --- | --- |
| `\n` | Newline |
| `\t` | Tab |
| `\r` | Carriage return |
| `\a`, `\b`, `\f`, `\v` | Bell, backspace, form feed, vertical tab |
| `\\` | Backslash |
| `\"` | Double quote |
| `\0` | Null byte |

Any other character after `\` is an error.

## Line Tracking

Every token stores its source line and column number. This information is passed through all stages and used for error messages.

## Next

[Parser](03-parser.md)
