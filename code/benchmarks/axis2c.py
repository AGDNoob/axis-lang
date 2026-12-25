#!/usr/bin/env python3
"""Translates an AXIS program to C, so that both can be compared.

usage: axis2c.py AXIS_COMPILER PROGRAM.axis [OUTPUT.c]

Every statement becomes one statement, and every number keeps its type: i64
becomes int64_t, u8 becomes uint8_t.  The input is the syntax tree that
"axis --dump-ast" prints, so the types and the order of operations are the ones
that the compiler uses itself.

What C needs in addition:
- Numbers that get too large wrap around in AXIS.  Build the C program with
  -fwrapv.  Results with 8 and 16 bits are cast back, because C calculates
  with int.
- Variables, arrays and fields without a value are zero.
- An array parameter is a const pointer.  AXIS passes a copy, so a
  function that changes it is an error in C.
- Two parameters never name the same variable: restrict.

It supports what the benchmarks use, everything else stops with an error.
"""
import os
import re
import subprocess
import sys

C_TYPES = {
    "i8": "int8_t", "i16": "int16_t", "i32": "int32_t", "i64": "int64_t",
    "u8": "uint8_t", "u16": "uint16_t", "u32": "uint32_t", "u64": "uint64_t",
    "bool": "bool",
}
FORMATS = {
    "i8": '"%d\\n"', "i16": '"%d\\n"', "i32": '"%d\\n"',
    "u8": '"%u\\n"', "u16": '"%u\\n"', "u32": '"%u\\n"',
    "i64": '"%" PRId64 "\\n"', "u64": '"%" PRIu64 "\\n"',
}
COMPARISONS = ("==", "!=", "<", ">", "<=", ">=")
TOKEN = re.compile(r'"[^"]*"|\d+|[A-Za-z_]\w*|==|!=|<=|>=|<<|>>|[-+*/%&|^~<>()\[\],.]')
BOOL = ("bool", ())


class Unsupported(Exception):
    pass


def bits(name):
    return int(name[1:])


def parse_type(text):
    """'((i32; 4); 3)' becomes ('i32', (3, 4)), 'Body' becomes ('Body', ())."""
    sizes = []
    while text.startswith("("):
        text, size = text[1:-1].rsplit(";", 1)
        sizes.append(int(size))
    return text, tuple(sizes)


def strip(text):
    """Removes brackets around a whole expression."""
    if not text.startswith("("):
        return text
    depth = 0
    for i, c in enumerate(text):
        depth += (c == "(") - (c == ")")
        if depth == 0:
            return text[1:-1] if i == len(text) - 1 else text
    return text


class Expression:
    """Reads the text of one expression into tuples: (kind, parts ...)."""

    def __init__(self, text):
        self.tokens = TOKEN.findall(text.replace("%%", "%"))
        self.at = 0
        self.tree = self.read()
        if self.at != len(self.tokens):
            raise Unsupported(text)

    def peek(self):
        return self.tokens[self.at] if self.at < len(self.tokens) else None

    def next(self, expected=None):
        token = self.tokens[self.at]
        self.at += 1
        if expected and token != expected:
            raise Unsupported(" ".join(self.tokens))
        return token

    def list(self, end):
        items = []
        while self.peek() != end:
            items.append(self.read())
            if self.peek() == ",":
                self.next()
        self.next(end)
        return items

    def read(self):
        token = self.next()
        if token == "(":
            if self.peek() in ("-", "not", "~"):
                tree = ("unary", self.next(), self.read())
            else:
                left = self.read()
                tree = ("binary", self.next(), left, self.read())
            self.next(")")
            return self.suffixes(tree)
        if token == "[":
            return ("array", self.list("]"))
        if token == "copy":
            value = self.read()
            if self.peek() == "as":
                self.next()
                return ("cast", self.next(), value)
            return value
        if token[0] == '"':
            return ("string", token)
        if token.isdigit():
            return ("number", int(token))
        if token == "-":        # the tree shows a large u64 as a negative number
            return ("number", -int(self.next()))
        if token in ("true", "false"):
            return ("bool", token)
        return self.suffixes(("name", token))

    def suffixes(self, tree):
        while self.peek() in ("[", ".", "("):
            token = self.next()
            if token == "[":
                tree = ("index", tree, self.read())
                self.next("]")
            elif token == ".":
                tree = ("member", tree, self.next())
            else:
                tree = ("call", tree[1], self.list(")"))
        return tree


class Translator:
    def __init__(self, dump):
        self.fields = {}        # name -> {member: (type, start value)}
        self.functions = {}     # name -> ([(name, type, update)], result type)
        self.scopes = []        # name -> (type, is a pointer)
        self.result = None      # result type of the current function
        self.loops = 0
        self.out = []
        self.lines = [(len(line) - len(line.lstrip()), line.strip())
                      for line in dump.splitlines() if line.strip()]

    # ---- types

    def variable(self, name):
        for scope in reversed(self.scopes):
            if name in scope:
                return scope[name]
        raise Unsupported(name)

    def type_of(self, tree):
        """The type, or None for a number, which has the type it is used with."""
        kind = tree[0]
        if kind == "number":
            return None
        if kind == "string":
            return ("string", ())
        if kind == "bool":
            return BOOL
        if kind == "name":
            return self.variable(tree[1])[0]
        if kind == "index":
            name, sizes = self.type_of(tree[1])
            return name, sizes[1:]
        if kind == "member":
            return self.fields[self.type_of(tree[1])[0]][tree[2]][0]
        if kind == "call":
            return self.functions[tree[1]][1]
        if kind == "cast":
            return (tree[1], ())
        if kind == "unary":
            return BOOL if tree[1] == "not" else self.type_of(tree[2])
        if kind == "binary":
            if tree[1] in ("and", "or") + COMPARISONS:
                return BOOL
            return self.type_of(tree[2]) or self.type_of(tree[3])
        raise Unsupported(kind)

    # ---- expressions

    @staticmethod
    def number(value, name):
        size = bits(name)
        value &= (1 << size) - 1
        if name[0] == "i" and value >> (size - 1):
            value -= 1 << size
        if name == "i64":
            return "INT64_MIN" if value == -(1 << 63) else f"INT64_C({value})"
        if name == "i32" and value == -(1 << 31):
            return "INT32_MIN"
        if name == "u64":
            return f"UINT64_C({value})"
        return f"{value}u" if name == "u32" else str(value)

    def wrap(self, text, name):
        """C calculates 8 and 16 bit numbers as int, AXIS does not."""
        return f"({C_TYPES[name]})({text})" if bits(name) < 32 else f"({text})"

    def expression(self, tree, wanted="i32"):
        kind = tree[0]
        known = self.type_of(tree)
        name = known[0] if known else wanted
        if kind == "number":
            return self.number(tree[1], name)
        if kind in ("bool", "string"):
            return tree[1]
        if kind == "name":
            return f"(*{tree[1]})" if self.variable(tree[1])[1] else tree[1]
        if kind == "index":
            return f"{self.expression(tree[1])}[{strip(self.expression(tree[2]))}]"
        if kind == "member":
            if tree[1][0] == "name" and self.variable(tree[1][1])[1]:
                return f"{tree[1][1]}->{tree[2]}"
            return f"{self.expression(tree[1])}.{tree[2]}"
        if kind == "cast":
            return f"({C_TYPES[tree[1]]}){self.expression(tree[2])}"
        if kind == "call":
            return self.call(tree)
        if kind == "unary":
            if tree[1] == "not":
                return f"!{self.expression(tree[2])}"
            if tree[2][0] == "number":
                value = tree[2][1]
                return self.number(-value if tree[1] == "-" else ~value, name)
            return self.wrap(tree[1] + self.expression(tree[2], name), name)
        if kind != "binary":
            raise Unsupported(kind)
        operator, left, right = tree[1:]
        if operator in ("and", "or"):
            operator = "&&" if operator == "and" else "||"
            return f"({self.expression(left)} {operator} {self.expression(right)})"
        left_type, right_type = self.type_of(left), self.type_of(right)
        if left_type and right_type and left_type != right_type and operator not in ("<<", ">>"):
            raise Unsupported(f"{left_type} {operator} {right_type}")
        used = (left_type or right_type or (wanted, ()))[0]
        text = f"{self.expression(left, used)} {operator} {self.expression(right, used)}"
        return f"({text})" if operator in COMPARISONS else self.wrap(text, used)

    def call(self, tree):
        arguments = []
        for argument, (_, kind, update) in zip(tree[2], self.functions[tree[1]][0]):
            if kind[1]:
                arguments.append(self.expression(argument))
            elif not update:
                arguments.append(strip(self.expression(argument, kind[0])))
            elif argument[0] == "name" and self.variable(argument[1])[1]:
                arguments.append(argument[1])
            else:
                arguments.append("&" + self.expression(argument))
        return f"ax_{tree[1]}({', '.join(arguments)})"

    def text(self, source, wanted="i32"):
        return strip(self.expression(Expression(source).tree, wanted))

    # ---- declarations

    @staticmethod
    def declare(name, kind, pointer=""):
        return f"{C_TYPES.get(kind[0], kind[0])} {pointer}{name}" + "".join(f"[{n}]" for n in kind[1])

    def field_is_zero(self, name):
        return all(value in (None, "0", "false") and (kind[0] not in self.fields or self.field_is_zero(kind[0]))
                   for kind, value in self.fields[name].values())

    def field_value(self, name):
        members = []
        for member, (kind, value) in self.fields[name].items():
            if kind[0] in self.fields:
                members.append(f".{member} = {self.field_value(kind[0])}")
            elif value is not None:
                members.append(f".{member} = {self.text(value, kind[0])}")
        return "{" + (", ".join(members) or "0") + "}"

    def declaration(self, depth, name, kind, value):
        array_of_fields = kind[1] and kind[0] in self.fields and not self.field_is_zero(kind[0])
        if value is None:
            if kind[1]:
                start = "{0}"
            elif kind[0] in self.fields:
                start = self.field_value(kind[0])
            else:
                start = "false" if kind[0] == "bool" else "0"
        else:
            tree = Expression(value).tree
            if tree[0] == "array":
                start = "{" + ", ".join(self.expression(item, kind[0]) for item in tree[1]) + "}"
            else:
                start = strip(self.expression(tree, kind[0]))
        self.scopes[-1][name] = (kind, False)
        self.emit(depth, f"{self.declare(name, kind)} = {start};")
        if value is None and array_of_fields:
            if len(kind[1]) > 1:
                raise Unsupported("array of arrays of fields")
            self.emit(depth, f"for (int32_t i_ = 0; i_ < {kind[1][0]}; i_++) "
                             f"{name}[i_] = ({kind[0]}){self.field_value(kind[0])};")

    # ---- statements

    def emit(self, depth, text):
        self.out.append("    " * depth + text)

    def block(self, at, indent, depth, loop):
        """Translates all lines from 'at' that are indented more than 'indent'."""
        self.scopes.append({})
        while at < len(self.lines) and self.lines[at][0] > indent:
            at = self.statement(at, depth, loop)
        self.scopes.pop()
        return at

    def statement(self, at, depth, loop):
        indent, line = self.lines[at]
        found = re.match(r"(?:let|const) (\w+): (.*?)(?: = (.*))?$", line)
        if found:
            self.declaration(depth, found[1], parse_type(found[2]), found[3])
        elif line.startswith("when "):
            self.emit(depth, f"if ({self.text(line[5:-1])}) {{")
            at = self.block(at + 1, indent, depth + 1, loop)
            if at < len(self.lines) and self.lines[at] == (indent, "else:"):
                self.emit(depth, "} else {")
                at = self.block(at + 1, indent, depth + 1, loop)
            self.emit(depth, "}")
            return at
        elif line == "repeat:" or (line.startswith("while ") and "@" not in line):
            self.loops += 1
            inner = {"id": self.loops, "left": False, "match": None}
            condition = "true" if line == "repeat:" else self.text(line[6:-1])
            self.emit(depth, f"while ({condition}) {{")
            at = self.block(at + 1, indent, depth + 1, inner)
            self.emit(depth, "}")
            if inner["left"]:
                self.emit(depth, f"leave_{inner['id']}:;")
            return at
        elif line.startswith("match "):
            return self.match(at, depth, loop)
        elif line == "break":
            if loop["match"]:           # break would only leave the switch
                loop["match"]["left"] = True
                self.emit(depth, f"goto leave_{loop['match']['id']};")
            else:
                self.emit(depth, "break;")
        elif line in ("continue", "return"):
            self.emit(depth, line + ";")
        elif line.startswith("return "):
            self.emit(depth, f"return {self.text(line[7:], self.result[0])};")
        elif line.startswith(("write ", "writeln ")):
            self.write(depth, *line.split(" ", 1))
        else:
            self.assignment(depth, line)
        return at + 1

    def match(self, at, depth, loop):
        indent, line = self.lines[at]
        tree = Expression(line[6:-1]).tree
        name = self.type_of(tree)[0]
        inner = {"match": loop["match"] or loop} if loop else None
        self.emit(depth, f"switch ({strip(self.expression(tree))}) {{")
        at += 1
        while at < len(self.lines) and self.lines[at][0] > indent:
            pattern = self.lines[at][1].removesuffix(" =>")
            self.emit(depth, "default: {" if pattern == "_" else f"case {self.text(pattern, name)}: {{")
            at = self.block(at + 1, self.lines[at][0], depth + 1, inner)
            self.emit(depth + 1, "break;")
            self.emit(depth, "}")
        self.emit(depth, "}")
        return at

    def write(self, depth, command, value):
        tree = Expression(value).tree
        kind = self.type_of(tree)
        if kind and kind[0] == "string":
            end = "\\n" if command == "writeln" else ""
            self.emit(depth, f'printf("%s{end}", {tree[1]});')
        elif kind and command == "writeln" and kind[0] in FORMATS:
            self.emit(depth, f"printf({FORMATS[kind[0]]}, {strip(self.expression(tree))});")
        else:
            raise Unsupported(f"{command} {value}")

    def assignment(self, depth, line):
        found = re.match(r"(.*?) ([-+*/%&|^]|<<|>>)?= (.*)$", line)
        if not found:
            self.emit(depth, self.text(line) + ";")
            return
        target = Expression(found[1]).tree
        value = self.text(found[3], self.type_of(target)[0])
        self.emit(depth, f"{strip(self.expression(target))} {found[2] or ''}= {value};")

    # ---- the whole program

    def read_heads(self):
        heads = []
        members = None
        for at, (indent, line) in enumerate(self.lines):
            field = re.match(r"field (\w+):$", line)
            function = re.match(r"fn (\w+)\((.*)\)(?: -> (.*?))?:$", line)
            if field:
                members, field_indent = self.fields.setdefault(field[1], {}), indent
            elif members is not None and indent > field_indent:
                member = re.match(r"(\w+): (.*?)(?: = (.*))?$", line)
                members[member[1]] = (parse_type(member[2]), member[3])
            else:
                members = None
            if function:
                parameters = []
                for how, name, kind in re.findall(r"((?:update |copy )?)(\w+): (\(.*?\)(?=, |$)|\w+)", function[2]):
                    parameters.append((name, parse_type(kind), how == "update "))
                self.functions[function[1]] = (parameters, parse_type(function[3] or "void"))
                heads.append((at, indent, function[1]))
        return heads

    def head(self, name):
        if name == "main":
            return "int main(void)"
        parameters, result = self.functions[name]
        texts = []
        for parameter, (kind, sizes), update in parameters:
            if len(sizes) > 1:
                text = self.declare(f"(*restrict {parameter})", (kind, sizes[1:]))
            elif sizes:
                text = self.declare(f"restrict {parameter}", (kind, ()), "*")
            else:
                text = self.declare(parameter, (kind, ()), "*restrict " if update else "")
            texts.append(text if update or not sizes else "const " + text)
        return f"static {C_TYPES.get(result[0], result[0])} ax_{name}({', '.join(texts) or 'void'})"

    def translate(self):
        heads = self.read_heads()
        self.out = ["#include <inttypes.h>", "#include <stdbool.h>", "#include <stdint.h>", "#include <stdio.h>", ""]
        for name, members in self.fields.items():
            self.out.append("typedef struct {")
            for member, (kind, _) in members.items():
                self.emit(1, self.declare(member, kind) + ";")
            self.out += [f"}} {name};", ""]
        prototypes = [self.head(name) + ";" for _, _, name in heads if name != "main"]
        self.out += prototypes + [""] if prototypes else []
        for at, indent, name in heads:
            parameters, self.result = self.functions[name]
            self.out.append(self.head(name) + " {")
            self.scopes = [{parameter: (kind, update and not kind[1]) for parameter, kind, update in parameters}]
            self.block(at + 1, indent, 1, None)
            self.out += ["}", ""]
        return "\n".join(self.out[:-1]) + "\n"


def translate(axis, path):
    """Returns the C program for the AXIS program in the file 'path'."""
    done = subprocess.run([os.path.abspath(axis), "check", path, "--dump-ast"],
                          capture_output=True, text=True, stdin=subprocess.DEVNULL)
    output = done.stdout + done.stderr
    start, end = output.find("=== AXIS AST Dump"), output.find("=== END AST")
    if start < 0 or end < 0:
        raise SystemExit(f"{path}: no syntax tree\n{output}")
    return Translator(output[output.index("\n", start):end]).translate()


if __name__ == "__main__":
    if len(sys.argv) not in (3, 4):
        raise SystemExit(__doc__)
    program = translate(sys.argv[1], sys.argv[2])
    if len(sys.argv) == 4:
        with open(sys.argv[3], "w", newline="\n") as file:
            file.write(program)
    else:
        print(program, end="")
