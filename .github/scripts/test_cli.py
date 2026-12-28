#!/usr/bin/env python3
"""Tests of the AXIS command line for Linux and Windows.

usage: test_cli.py [--axis PATH] [filter]

Checks what run_tests.py cannot: the cache of scripts, "axis check" for single
files and for text from standard input, working folders and unusual files.
Every function test_... gets a new empty folder.
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import textwrap
import time
import traceback

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
EXE = ".exe" if os.name == "nt" else ""


class Result:
    """What a finished program has printed, with "/" and "\\n" on every system"""
    def __init__(self, r):
        self.code = r.returncode
        self.out = r.stdout.decode("utf-8", "replace").replace("\r\n", "\n")
        self.err = r.stderr.decode("utf-8", "replace").replace("\r\n", "\n").replace("\\", "/")

    def expect(self, code, out=None, *messages):
        """Check the exit code, the whole output and parts of the messages"""
        problem = None
        if self.code != code:
            problem = f"exit code {self.code}, expected {code}"
        elif out is not None and self.out != out:
            problem = f"output {self.out!r}, expected {out!r}"
        else:
            missing = [m for m in messages if m not in self.err]
            if missing:
                problem = f"{missing[0]!r} was not printed"
        if problem:
            raise AssertionError(f"{problem}\n{self.err.strip()[:600]}")
        return self


class Folder:
    def __init__(self, axis, path):
        self.compiler, self.path = axis, path

    def file(self, name):
        return os.path.join(self.path, *name.split("/"))

    def write(self, name, text):
        path = self.file(name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(textwrap.dedent(text).lstrip("\n").encode())

    def axis(self, *args, cwd=".", stdin=""):
        return Result(subprocess.run([self.compiler, *args], cwd=self.file(cwd),
                                     input=textwrap.dedent(stdin).lstrip("\n").encode(),
                                     capture_output=True, timeout=60))

    def start(self, *args):
        """The same, but does not wait for the end.  It gets its input later."""
        return subprocess.Popen([self.compiler, *args], cwd=self.path, stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def build_and_run(self, source, cwd=".", level="-O2"):
        """Build a program with "axis build" and start it"""
        self.axis("build", source, "-o", self.file("program" + EXE), level, cwd=cwd).expect(0)
        return Result(subprocess.run([self.file("program" + EXE)], capture_output=True, timeout=60))


def number_file(n):
    return f"export func number() -> i32:\n    return {n}\n"


# ── Scripts ──────────────────────────────────────────────────

def test_script_output(f):
    """Optimized functions, top level code between them, and how a script ends"""
    f.write("main.axis", """
        mode script

        func fact(n: i32, product: i64) -> i64:
            when n <= 1:
                return product
            factor: i64 = copy n as i64
            return fact(n - 1, product * factor)

        numbers: (i32; 50)
        seed: i32 = input()
        for i in range(0, 50):
            seed = (seed * 421 + 1663) % 7875
            numbers[i] = seed

        func largest(values: (i32; 50)) -> i32:
            best: i32 = 0
            for i in range(0, 50):
                when values[i] > best:
                    best = copy values[i]
            return best

        func halve(update values: (i32; 50), start: i32):
            for i in range(start, 50):
                values[i] = values[i] / 2

        writeln(fact(15, 1))
        writeln(largest(numbers))
        halve(numbers, 1)
        halve(numbers, 1)
        writeln(largest(numbers))
        rest: i32 = 3
        while rest >= 0:
            writeln(12 / rest)
            rest -= 1
        writeln("not reached")
        """)
    for level in "-O0", "-O2":          # makes no difference for scripts
        f.axis("run", "main.axis", level, stdin="5\n").expect(
            1, "1307674368000\n7710\n3768\n4\n6\n12\n", "runtime error: division by zero")


def test_long_script(f):
    """A script that is too long to be optimized does the same"""
    def script(count):
        lines = ["mode script", "sum: i32 = input()", "values: (i32; 10)"]
        for i in range(count):
            lines += [f"func f{i}(x: i32) -> i32:",
                      f"    when x % {i % 7 + 2} == 0:",
                      f"        return x / {i % 5 + 1} + {i}",
                      f"    return x * 3 - {i}",
                      f"values[{i % 10}] = f{i}(sum) % 1000",
                      f"sum = (sum + values[{i % 10}] * {i}) % 100000"]
        return "\n".join(lines + ["writeln(sum)"]) + "\n"

    def expected(count):
        total, value = 7, 0
        div = lambda a, b: abs(a) // b * (1 if a >= 0 else -1)
        mod = lambda a, b: a - div(a, b) * b
        for i in range(count):
            r = div(total, i % 5 + 1) + i if mod(total, i % 7 + 2) == 0 else total * 3 - i
            value = mod(r, 1000)
            total = mod(total + value * i, 100000)
        return f"{total}\n"

    for count in 100, 3000:
        f.write("main.axis", script(count))
        f.axis("run", "main.axis", stdin="7\n").expect(0, expected(count))


# ── Cache of scripts ─────────────────────────────────────────
# All changes happen within the same second, so timestamps cannot be used.

def write_script(f):
    f.write("main.axis", """
        mode script
        import first.axis
        writeln(first.number())
        """)
    f.write("first.axis", """
        import number as inner from parts/second.axis
        export func number() -> i32:
            return 100 + inner()
        """)
    f.write("parts/second.axis", number_file(1))


def test_cache_is_used(f):
    write_script(f)
    f.axis("run", "main.axis").expect(0, "101\n")
    f.axis("run", "main.axis", "-v").expect(0, "101\n", "cache hit")
    # only the file that is started has a cache
    assert not os.path.exists(f.file("parts/__axcache__")), "cache next to an imported file"


def test_cache_notices_every_change(f):
    write_script(f)
    f.axis("run", "main.axis").expect(0, "101\n")
    f.write("parts/second.axis", number_file(2))
    f.axis("run", "main.axis").expect(0, "102\n")
    f.write("first.axis", number_file(3))
    f.axis("run", "main.axis").expect(0, "3\n")
    # this file is not imported any more
    f.write("parts/second.axis", number_file(4))
    f.axis("run", "main.axis").expect(0, "3\n")
    f.write("main.axis", "mode script\nimport parts/second.axis\nwriteln(second.number())\n")
    f.axis("run", "main.axis").expect(0, "4\n")
    f.write("parts/second.axis", number_file(5))
    f.axis("main.axis").expect(0, "5\n")


def test_cache_notices_older_file(f):
    write_script(f)
    f.write("parts/second.axis", number_file(2))
    f.axis("run", "main.axis").expect(0, "102\n")
    # like a file that comes back from a backup or an old commit
    f.write("parts/second.axis", number_file(1))
    os.utime(f.file("parts/second.axis"), (1_000_000_000, 1_000_000_000))
    f.axis("run", "main.axis").expect(0, "101\n")
    # a new timestamp alone changes nothing
    os.utime(f.file("parts/second.axis"))
    f.axis("run", "main.axis", "-v").expect(0, "101\n", "cache hit")


def test_cache_notices_swapped_files(f):
    f.write("main.axis", """
        mode script
        import a.axis
        import b.axis
        write(a.number())
        writeln(b.number())
        """)
    f.write("a.axis", number_file(1))
    f.write("b.axis", number_file(2))
    f.axis("run", "main.axis").expect(0, "12\n")
    f.write("a.axis", number_file(2))
    f.write("b.axis", number_file(1))
    f.axis("run", "main.axis").expect(0, "21\n")


def test_cache_and_deleted_import(f):
    write_script(f)
    f.axis("run", "main.axis").expect(0, "101\n")
    os.remove(f.file("parts/second.axis"))
    f.axis("run", "main.axis").expect(1, "", "cannot find 'parts/second.axis'", "first.axis\", line 1")
    f.write("parts/second.axis", number_file(1))
    f.axis("run", "main.axis").expect(0, "101\n")


def test_cache_and_broken_import(f):
    write_script(f)
    f.axis("run", "main.axis").expect(0, "101\n")
    f.write("parts/second.axis", number_file('"one"'))
    for _ in range(2):
        f.axis("run", "main.axis").expect(1, "", "Return type mismatch", "parts/second.axis\", line 2")
    f.write("parts/second.axis", number_file(7))
    f.axis("run", "main.axis").expect(0, "107\n")


def test_cache_of_two_scripts(f):
    write_script(f)
    f.write("other.axis", "mode script\nimport first.axis\nwriteln(first.number() * 2)\n")
    f.axis("run", "main.axis").expect(0, "101\n")
    f.axis("run", "other.axis").expect(0, "202\n")
    f.write("parts/second.axis", number_file(2))
    f.axis("run", "main.axis").expect(0, "102\n")
    f.axis("run", "other.axis").expect(0, "204\n")


def test_cache_from_other_folder(f):
    write_script(Folder(f.compiler, f.file("scripts")))
    f.axis("run", "scripts/main.axis").expect(0, "101\n")
    f.write("scripts/parts/second.axis", number_file(2))
    f.axis("run", "main.axis", cwd="scripts").expect(0, "102\n")
    f.axis("run", "../main.axis", cwd="scripts/parts").expect(0, "102\n")
    f.write("scripts/parts/second.axis", number_file(3))
    f.axis("run", f.file("scripts/main.axis")).expect(0, "103\n")


def test_cache_in_copied_folder(f):
    write_script(Folder(f.compiler, f.file("old")))
    f.axis("run", "old/main.axis").expect(0, "101\n")
    shutil.copytree(f.file("old"), f.file("new"))
    f.write("new/parts/second.axis", number_file(2))
    f.axis("run", "new/main.axis").expect(0, "102\n")
    f.axis("run", "old/main.axis").expect(0, "101\n")
    # a change in the old folder has nothing to do with the new one
    shutil.rmtree(f.file("old"))
    f.axis("run", "new/main.axis").expect(0, "102\n")


def test_cache_with_missing_files(f):
    """Whatever is missing or damaged in the cache, the script still runs"""
    write_script(f)
    f.axis("run", "main.axis").expect(0, "101\n")
    cache = f.file("__axcache__")
    names = sorted(os.listdir(cache))
    for name in names:
        os.remove(os.path.join(cache, name))
        f.axis("run", "main.axis").expect(0, "101\n")
        assert sorted(os.listdir(cache)) == names, "the cache was not repaired"
    # half written or not from AXIS at all
    for name in names:
        path = os.path.join(cache, name)
        with open(path, "rb") as file:
            whole = file.read()
        for text in b"", b"\n", whole[:len(whole) // 2], b"x" * 10_000:
            with open(path, "wb") as file:
                file.write(text)
            f.axis("run", "main.axis").expect(0, "101\n")
            f.write("parts/second.axis", number_file(2))
            f.axis("run", "main.axis").expect(0, "102\n")
            f.write("parts/second.axis", number_file(1))
            f.axis("run", "main.axis").expect(0, "101\n")
    shutil.rmtree(cache)
    f.axis("run", "main.axis").expect(0, "101\n")


def test_cache_with_program_of_other_text(f):
    """The list of files is only right for one program.  Two runs at the same
    time can leave the program of one and the list of the other."""
    write_script(f)
    f.axis("run", "main.axis").expect(0, "101\n")
    cache = f.file("__axcache__")
    program = os.path.join(cache, max(os.listdir(cache), key=lambda n: os.path.getsize(os.path.join(cache, n))))
    shutil.copy(program, f.file("saved"))
    f.write("parts/second.axis", number_file(2))
    f.axis("run", "main.axis").expect(0, "102\n")
    shutil.copy(f.file("saved"), program)
    f.axis("run", "main.axis").expect(0, "102\n")


def finish(process, stdin=b""):
    out, err = process.communicate(stdin, timeout=60)
    return Result(subprocess.CompletedProcess(process.args, process.returncode, out, err))


def test_edit_running_script(f):
    """Windows does not allow to replace the program while it runs"""
    script = """
        mode script
        n: i32 = input()
        writeln(n + 1)
        """
    f.write("main.axis", script)
    f.axis("run", "main.axis", stdin="1").expect(0, "2\n")
    names = sorted(os.listdir(f.file("__axcache__")))
    first = f.start("run", "main.axis")
    time.sleep(0.5)
    f.write("main.axis", script.replace("n + 1", "n + 2"))
    second = f.start("run", "main.axis")
    time.sleep(0.5)
    f.write("main.axis", script.replace("n + 1", "n + 3"))
    f.axis("run", "main.axis", stdin="1").expect(0, "4\n")
    finish(second, b"1").expect(0, "3\n")
    finish(first, b"1").expect(0, "2\n")
    f.axis("run", "main.axis", stdin="1").expect(0, "4\n")
    assert sorted(os.listdir(f.file("__axcache__"))) == names, "files are left over"


def test_start_script_at_the_same_time(f):
    write_script(f)
    for n in range(1, 5):
        f.write("parts/second.axis", number_file(n))
        for r in [finish(p) for p in [f.start("run", "main.axis") for _ in range(8)]]:
            r.expect(0, f"{100 + n}\n")
    names = os.listdir(f.file("__axcache__"))
    assert len(names) == 2, f"files are left over: {names}"


# ── axis check ───────────────────────────────────────────────

LIBRARY = """
    // no "mode" line and no main()
    import ../common/numbers.axis

    export Vec2: field:
        x: i32 = 0
        y: i32 = 0

    export func length2(v: Vec2) -> i32:
        return numbers.square(v.x) + numbers.square(v.y)
    """
SQUARE = """
    export func square(n: i32) -> i32:
        return n * n
    """
NO_MAIN = "compile mode requires a 'func main()' definition"


def test_check_library(f):
    f.write("shapes/vector.axis", LIBRARY)
    f.write("common/numbers.axis", SQUARE)
    f.axis("check", "shapes/vector.axis").expect(0)
    f.axis("check", "vector.axis", "--all", cwd="shapes").expect(0)
    # it cannot be started
    f.axis("build", "shapes/vector.axis", "-o", "program").expect(1, "", NO_MAIN)
    f.axis("run", "shapes/vector.axis").expect(1, "")
    # its own mistakes and those of its imports are found
    f.write("common/numbers.axis", SQUARE.replace("n * n", "n * m"))
    f.axis("check", "shapes/vector.axis").expect(1, "", "Undefined variable: m", "numbers.axis\", line 2")
    f.write("shapes/vector.axis", LIBRARY.replace("(v.y)", "(v.z)"))
    f.write("common/numbers.axis", SQUARE)
    f.axis("check", "shapes/vector.axis").expect(1, "", "Field 'Vec2' has no member 'z'", "vector.axis\", line 9")
    f.write("shapes/vector.axis", LIBRARY.replace("export Vec2", "Vec2"))
    f.axis("check", "shapes/vector.axis").expect(1, "", "'length2' is exported, but uses the private type 'Vec2'")


def test_check_library_with_mode_script(f):
    f.write("text.axis", 'mode script\n\nexport func title() -> str:\n    return "title"\n')
    f.axis("check", "text.axis").expect(0)


def test_check_file_without_main_and_export(f):
    f.write("helper.axis", "func one() -> i32:\n    return 1\n")
    f.axis("check", "helper.axis").expect(1, "", NO_MAIN)


def test_check_finds_errors_of_all_files(f):
    f.write("main.axis", """
        mode compile
        import first.axis
        func main() -> i32:
            return "zero"
        """)
    f.write("first.axis", """
        import parts/second.axis
        export func one() -> i32:
            return "one"
        export func two() -> i32:
            return "two"
        """)
    f.write("parts/second.axis", number_file('"three"'))
    f.axis("check", "main.axis").expect(1, "", "main.axis\", line 4", "first.axis\", line 3",
                                        "first.axis\", line 5", "parts/second.axis\", line 2",
                                        "4 errors found in main.axis")


def test_check_goes_on_after_syntax_errors(f):
    """One message for every mistake, and none for the correct lines around it"""
    source = """
        V: field:
            x: i32 = )              # wrong
            y: i32 = 3

        func a(x i32) -> i32:       # wrong
            y: i32 = 3 +            # wrong
            return y

        func b(x: i32) -> i32:
            match x:
                1:
                    x += )          # wrong
                    x += 3
                2 3:                # wrong
                    x += 1
                4:
                    x += 1
            when x == :             # wrong
                x += 1
            else:
                x = = 6             # wrong
            while True:
                for i in range(0 3):  # wrong
                    x += 1
                x += i
            return x

        func main() -> i32:
            return b(3)
        """
    f.write("main.axis", source)
    r = f.axis("check", "main.axis").expect(1, "", "8 errors found in main.axis")
    wrong = [n for n, line in enumerate(source.strip("\n").split("\n"), 1) if "# wrong" in line]
    found = [int(line.rsplit(" ", 1)[1]) for line in r.err.split("\n") if line.startswith("  File ")]
    assert found == wrong, f"expected errors in the lines {wrong}, got {found}"


def test_check_stops_after_many_syntax_errors(f):
    f.write("main.axis", "mode script\n" + "x: i32 = )\n" * 100)
    r = f.axis("check", "main.axis").expect(1, "", "too many errors")
    assert r.err.count("Error: unexpected token") == 20, r.err


def test_check_has_no_needless_errors(f):
    """One mistake does not make correct lines look wrong"""
    f.write("main.axis", "mode script\nimport lib.axis\nwriteln(lib.sum())\n")
    f.write("lib.axis", """
        export func sum() -> i32:
            x: i32 = (1 + 2
            y: i32 = 3
            return x + y
        """)
    r = f.axis("check", "main.axis").expect(1, "", "lib.axis\", line 2")
    assert "main.axis\", line" not in r.err, r.err
    f.write("lib.axis", "export func sum() -> i32:\n        writeln(1)\n    return 1\n")
    f.axis("check", "main.axis").expect(1, "", "indentation level 4", "1 error found")
    f.write("lib.axis", "export func sum() -> i32:\n    return 1\n")
    f.write("main.axis", "import lib.axis\nmode script\nwriteln(lib.sum())\nwriteln(2)\n")
    f.axis("check", "main.axis").expect(1, "", "'mode' has to be the first line", "1 error found")
    for wrong in ('x: i32 = "five"', "x: Point = 5", "const x: i32", "x: (i32; 9000000)"):
        f.write("main.axis", f"mode script\n{wrong}\nwriteln(x)\nx = 3\nwhen True:\n"
                             "    update x as i64\n    writeln(x_input_failed())\nwriteln(y)\n")
        r = f.axis("check", "main.axis", "--all").expect(1, "", "line 2", "Undefined variable: y")
        assert r.err.count("Error:") == 2 and "Warning" not in r.err, r.err


def test_check_import_lines(f):
    """Every wrong import line gets one message, and no others because of it"""
    f.write("geometry.axis", number_file(1))
    f.write("shapes/circle.axis", number_file(1))
    for line, message in (
        ("import geometry", "write 'import geometry.axis', with the ending of the file"),
        ("import geometry    // the file", "write 'import geometry.axis', with"),
        ("import geometry.", "write 'import geometry.axis', with"),
        ("import geometry as g", "write 'import geometry.axis as g', with"),
        ("import shapes/circle", "write 'import shapes/circle.axis', with"),
        ("import number from geometry", "write 'import number from geometry.axis', with"),
        ("import number as n, f from geometry.", "write 'import number as n, f from geometry.axis', with"),
        ("import geometry.AXIS", "write 'import geometry.axis', the ending is always in lower case"),
        ("import geometry.Axis as g", "write 'import geometry.axis as g', the ending"),
        ("import geometry.txt", "'geometry.txt' cannot be imported, only files with the ending '.axis'"),
        ("import geometry.number", "'geometry.number' cannot be imported"),
        ("import number from geometry.txt", "'geometry.txt' cannot be imported"),
        ("import geometry.*", "'geometry.*' cannot be imported"),
        ("import geometry.axis.number", "write 'import number from geometry.axis' for a single name"),
        ("import number from geometry.axis.number", "unexpected '.' after the import"),
        ("import geometry .axis", "write the file without spaces: geometry.axis"),
        ("import shapes / circle.axis", "write the file without spaces: shapes/circle.axis"),
        ("import geometry.axis number", "unexpected 'number' after the import"),
        ("import geometry.axis/number.axis", "unexpected '/' after the import"),
        ("import geometry.axis.match", "unexpected '.' after the import"),
        ("import .geometry.axis", "expected the name of a file, got '.'"),
        ("import {number} from geometry.axis", "write the names without brackets"),
        ("import shapes//circle.axis", "'//' starts a comment"),
        ('import geometry."axis"', "write the file name without quotes: import geometry.axis\n"),
        ('import number from geometry."txt"', "write the file name without quotes: import geometry.axis\n"),
        ("import shapes.circle.axis", "folders are separated by '/': import shapes/circle.axis"),
        ("import geometry.axis, shapes/circle.axis", "write every file in a line of its own"),
        ("import Geometry.axis", "did you mean 'geometry.axis'?"),
        ("import main.axis", "a file cannot import itself"),
    ):
        for end in "", "\n", "\nwriteln(geometry.number())\nwriteln(number())\n":
            f.write("main.axis", "mode script\n" + line + end)
            f.axis("check", "main.axis").expect(1, "", 'main.axis", line 2\n', message, "1 error found")
    # characters that are not known at all
    for line in "import geometry?.axis", "import number? from geometry.axis", "import geometry.axis as g?":
        f.write("main.axis", f"mode script\n{line}\nwriteln(geometry.number())\nwriteln(number())\n")
        f.axis("check", "main.axis").expect(1, "", "unexpected character: '?'", "1 error found")
    # all of them are only reported once, and the import works
    for line in "import shapes\\circle.axis", "import\tshapes\\..\\shapes\\circle.axis":
        f.write("main.axis", f"mode script\n{line}\nwriteln(circle.number())\n")
        f.axis("check", "main.axis").expect(1, "", "folders are separated by '/': import shapes/circle.axis",
                                            "1 error found")
    # a variable called import, this is not a division
    f.write("main.axis", 'mode script\nfunc f(s: str) -> i32:\n    return 9\nimport: i32 = 1\n'
            'import = f("a\\n") \\ 2\nwriteln(import)\n')
    f.axis("check", "main.axis").expect(1, "", "line 5\n", "unexpected character: ", "1 error found")
    # a wrong line does not make the imports below it wrong
    for line in ("import .geometry.axis", "import .shapes/circle.axis as c", "import {number} from geometry.axis",
                 "import {number}", "import [number] from geometry.axis", "import", "import ?"):
        f.write("main.axis", f"mode script\n{line}\nimport shapes/circle.axis\nwriteln(circle.number())\n")
        f.axis("check", "main.axis").expect(1, "", "line 2\n", "1 error found")


def test_check_library_with_type_main(f):
    """main() is only something special if it is a function"""
    f.write("lib.axis", """
        import other.axis
        export main: field:
            x: i32 = 0
        export func five() -> i32:
            m: main = main(5)
            return m.x + other.number()
        """)
    f.write("other.axis", number_file(1))
    f.axis("check", "lib.axis").expect(0, "", "OK")


def test_check_has_no_needless_warnings(f):
    f.write("main.axis", """
        mode compile
        import Vec2 from types.axis
        import types.axis as t
        import numbers.axis
        import sum as add from numbers.axis
        func show(v: Vec2):
            writeln(v.x)
        func main() -> i32:
            when t.Axis.X == t.Axis.Y:
                return numbers.sum(1, 2)
            return add(1, 2)
        """)
    f.write("types.axis", """
        export Vec2: field:
            x: i32
        export Axis: enum:
            X
            Y
        """)
    f.write("numbers.axis", """
        export func sum(a: i32, b: i32) -> i32:
            return a + b
        """)
    r = f.axis("check", "main.axis", "--all").expect(0)
    assert "arning" not in r.err, r.err


def test_check_stdin(f):
    f.write("app/main.axis", "this is not the text that is checked\n")
    f.write("app/shapes/circle.axis", """
        export func area(radius: i32) -> i32:
            return 3 * radius * radius
        """)
    good = "mode script\nimport shapes/circle.axis\nwriteln(circle.area(2))\n"
    # the imports are found next to the path, no matter where the command runs
    f.axis("check", "--stdin", "app/main.axis", stdin=good).expect(0)
    f.axis("check", "main.axis", "--all", "--stdin", cwd="app", stdin=good).expect(0)
    f.axis("check", "--stdin", f.file("app/main.axis"), stdin=good).expect(0)
    f.axis("check", "--stdin", "app/main.axis", stdin=good.replace("\n", "\r\n")).expect(0)
    # a new file does not have to exist yet
    f.axis("check", "--stdin", "app/new.axis", stdin=good).expect(0)
    assert not os.path.exists(f.file("app/new.axis")), "app/new.axis was written"
    # the messages use the path
    f.axis("check", "--stdin", "app/main.axis", stdin=good.replace("(2)", "(True)")).expect(
        1, "", "app/main.axis\", line 3", "Arg 1 to 'shapes/circle.area': expected i32, got bool")
    f.axis("check", "--stdin", "app/main.axis", stdin=good.replace("circle", "square")).expect(
        1, "", "app/main.axis\", line 2", "cannot find 'shapes/square.axis'")
    # without --stdin it is the text of the file
    f.axis("check", "app/main.axis", stdin=good).expect(1)
    # and only "axis check" can do it
    for command in "build", "run":
        f.axis(command, "app/main.axis", "--stdin", stdin=good).expect(1, "", "--stdin only works with 'axis check'")


def test_check_stdin_library(f):
    f.write("common/numbers.axis", SQUARE)
    f.write("shapes/vector.axis", "")
    f.axis("check", "--stdin", "shapes/vector.axis", stdin=LIBRARY).expect(0)


def test_check_stdin_in_a_circle(f):
    """An imported file that imports the checked file has to see the new text"""
    f.write("main.axis", """
        mode compile
        import helper.axis
        func main() -> i32:
            return helper.run()
        """)
    f.write("helper.axis", """
        import main.axis
        export func run() -> i32:
            return main.added()
        """)
    f.axis("check", "main.axis").expect(1, "", "there is no 'added' in 'main.axis'")
    f.axis("check", "--stdin", "main.axis", stdin="""
        mode compile
        import helper.axis
        func main() -> i32:
            return helper.run()
        export func added() -> i32:
            return 0
        """).expect(0)


# ── Working folder and file names ────────────────────────────

def test_other_working_folder(f):
    f.write("project/app/main.axis", """
        mode compile
        import ../common/text.axis
        import parts/number.axis
        func main() -> i32:
            writeln(text.quote("a"))
            return number.number()
        """)
    f.write("project/app/parts/number.axis", """
        import ../../common/text.axis
        export func number() -> i32:
            writeln(text.quote("b"))
            return 3
        """)
    f.write("project/common/text.axis", """
        export func quote(s: str) -> str:
            return "<" + s + ">"
        """)
    for cwd, source in [(".", "project/app/main.axis"), ("project/app", "main.axis"),
                        ("project/app", "./main.axis"), ("project/common", "../app/main.axis"),
                        ("project/app/parts", "../../app/main.axis"),
                        (".", f.file("project/app/main.axis"))]:
        f.build_and_run(source, cwd).expect(3, "<a>\n<b>\n")
        if os.name == "nt":
            f.build_and_run(source.replace("/", "\\"), cwd).expect(3, "<a>\n<b>\n")

    f.write("project/common/text.axis", "export func quote(s: str) -> str:\n    return 5\n")
    for cwd, source in [(".", "project/app/main.axis"), ("project/app", "main.axis")]:
        f.axis("check", source, cwd=cwd).expect(1, "", "common/text.axis\", line 2")


def test_unusual_folder_names(f):
    # only names in import lines are limited, not the way to the project
    for folder in "my project", "v1.2", "caf\u00e9-\u00fc", "match":
        write_script(Folder(f.compiler, f.file(folder)))
        f.axis("run", folder + "/main.axis").expect(0, "101\n")
        f.axis("run", "main.axis", cwd=folder).expect(0, "101\n")
        os.rename(f.file(folder + "/main.axis"), f.file(folder + "/my program-2.0.axis"))
        f.axis("run", folder + "/my program-2.0.axis").expect(0, "101\n")
        f.axis("run", folder + "/my program-2.0.axis", "-v").expect(0, "101\n", "cache hit")


def test_main_file_without_extension(f):
    # the main file "first" and the imported first.axis are two files with own names
    write_script(f)
    f.write("first", """
        mode script
        import number as other from first.axis
        func number() -> i32:
            return 5
        writeln(number() + other())
        """)
    f.axis("run", "first").expect(0, "106\n")
    f.axis("run", "first", "-v").expect(0, "106\n", "cache hit")


def test_upper_and_lower_case(f):
    f.write("main.axis", """
        mode compile
        import helper.axis
        export Size: field:
            n: i32 = 4
        func main() -> i32:
            s: Size
            return helper.number(s)
        """)
    f.write("helper.axis", """
        import Size from main.axis
        export func number(s: Size) -> i32:
            return s.n
        """)
    if os.name == "nt":
        # The name on the command line does not matter, and it is still the same file
        f.build_and_run("MAIN.axis").expect(4)
    else:
        # Two different files
        f.write("Helper.axis", number_file(5))
        f.write("main.axis", "mode compile\nimport Helper.axis\nimport helper.axis\nexport Size: field:\n    n: i32 = 4\n"
                "func main() -> i32:\n    s: Size\n    return Helper.number() * 10 + helper.number(s)\n")
        f.build_and_run("main.axis").expect(54)


# ── Unusual files ────────────────────────────────────────────

def test_line_endings(f):
    f.write("main.axis", "mode script\r\n\r\nimport first.axis\r\nimport number as n from second.axis\r\n\r\n"
            "writeln(first.number() + n())\r\n")
    f.write("first.axis", number_file(1).replace("\n", "\r\n"))
    f.write("second.axis", number_file(2).rstrip("\n"))
    f.axis("run", "main.axis").expect(0, "3\n")
    # the import is the last line of the file
    f.write("first.axis", "import second.axis")
    f.write("main.axis", "mode script\nimport first.axis")
    f.axis("run", "main.axis").expect(0, "")
    f.write("first.axis", "")
    f.axis("run", "main.axis").expect(0, "")


def test_last_line(f):
    """Nothing has to be behind the last line, no matter what is in it"""
    for end in "", "# end", "// end", "writeln(2)", "writeln(2) # end", "    ", "    # end":
        f.write("main.axis", "mode script\nwhen True:\n    writeln(1)\n" + end)
        f.axis("run", "main.axis").expect(0, "1\n2\n" if "2" in end else "1\n")


def test_encodings(f):
    text = "mode script\nimport number.axis\nwriteln(number.number())\n"
    f.write("main.axis", "\ufeff" + text)
    f.write("number.axis", "\ufeff" + number_file(5))
    for _ in range(2):
        f.axis("run", "main.axis").expect(0, "5\n")
    f.axis("main.axis").expect(0, "5\n")
    f.axis("check", "main.axis").expect(0)
    with open(f.file("main.axis"), "wb") as file:
        file.write(text.encode("utf-16"))
    for command in "run", "build", "check":
        f.axis(command, "main.axis").expect(1, "", "cannot open 'main.axis': the file is saved as UTF-16")


def test_character_that_is_not_allowed(f):
    f.write("main.axis", 'mode script\nwriteln("äöü" + ß)\n')
    r = f.axis("check", "main.axis").expect(1, "", "unexpected character: 'ß' (0xc3)")
    r.expect(1, "", '\n    writeln("äöü" + ß)\n' + " " * 20 + "^\n")
    assert r.err.count("unexpected character") == 1, r.err


def test_mode_below_comments(f):
    f.write("main.axis", "\n  # " + "x" * 5000 + "\n// y\n\nmode script\nwriteln(3)\n")
    f.axis("run", "main.axis").expect(0, "3\n")
    f.axis("main.axis").expect(0, "3\n")
    f.write("main.axis", "mode skript\nwriteln(3)\n")
    for command in [], ["run"], ["build"], ["check"]:
        f.axis(*command, "main.axis").expect(1, "", "expected 'script' or 'compile' after 'mode'")


def test_missing_file(f):
    for command in [], ["run"], ["build"], ["check"]:
        f.axis(*command, "main.axis").expect(1, "", "cannot open 'main.axis': No such file")


def test_folder_with_name_of_a_file(f):
    f.write("main.axis", "mode script\nimport geometry.axis\n")
    os.mkdir(f.file("geometry.axis"))
    f.axis("run", "main.axis").expect(1, "", "main.axis\", line 2")


def test_many_files(f):
    """A long chain that ends at its start, and a file with many imports"""
    count = 200
    for i in range(count):
        f.write(f"chain/link{i}.axis", f"""
            import link{(i + 1) % count}.axis as next
            export Link{i}: field:
                n: i32 = {i}
            export func sum(steps: i32) -> i32:
                l: Link{i}
                when steps == 0:
                    return 0
                return l.n + next.sum(steps - 1)
            """)
    f.write("main.axis", "mode compile\n"
            + "".join(f"import chain/link{i}.axis\nimport Link{i} from chain/link{i}.axis\n" for i in range(count))
            + "func main() -> i32:\n    n: i32 = 0\n"
            + "".join(f"    a{i}: Link{i} = link{i}.Link{i}()\n    n += a{i}.n\n" for i in range(count))
            + "    writeln(n)\n"
            + f"    writeln(link0.sum({count}))\n    return 0\n")
    total = sum(range(count))
    f.build_and_run("main.axis").expect(0, f"{total}\n{total}\n")


def test_names_in_other_languages(f):
    folder = "Größe 日本語 мир"
    f.write(f"{folder}/число.axis", """
        mode script
        import parts/lib.axis
        writeln(lib.number())
        writeln("größe 数")
        """)
    f.write(f"{folder}/parts/lib.axis", number_file(7))
    for _ in range(2):          # the second time from the cache
        f.axis("run", f"{folder}/число.axis").expect(0, "7\ngröße 数\n")
    f.write(f"{folder}/main.axis", """
        import parts/lib.axis

        func main() -> i32:
            return lib.number()
        """)
    f.axis("build", "main.axis", "-o", "программа", cwd=folder).expect(0)
    r = subprocess.run([f.file(f"{folder}/программа")], capture_output=True, timeout=60)
    assert r.returncode == 7, r
    f.write(f"{folder}/main.axis", "func main() -> i32:\n    return x\n")
    f.axis("check", f"{folder}/main.axis").expect(1, "", f'File "{folder}/main.axis", line 2')


def test_long_expressions(f):
    """They work up to a limit, and are an error above it"""
    def program(value):
        return f"func f(x: i32) -> i32:\n    return {value}\n\nfunc main() -> i32:\n    return f(1)\n"

    def else_when(n):
        return program("0\n    ".join(["1\n    when x == 0:\n        return "]
                       + [f"else when x == {i}:\n        return " for i in range(2, n + 2)]) + "0\n    return 7")

    for name, limit, result, message, make in (
            ("sum", 5000, 5001 % 256, "the expression is too long", lambda n: program("+".join(["x"] * (n + 1)))),
            ("parentheses", 999, 1, "nested too deeply", lambda n: program("(" * n + "x" + ")" * n)),
            ("minus", 999, 255, "nested too deeply", lambda n: program("-" * n + "x")),
            ("calls", 999, 1, "nested too deeply", lambda n: program("f(" * n + "x" + ")" * n)),
            ("else_when", 5000, 1, "too many 'else when'", else_when)):
        f.write(f"{name}.axis", make(limit))
        f.axis("check", f"{name}.axis").expect(0)
        if name != "calls":         # f() never ends
            r = f.build_and_run(f"{name}.axis")
            assert r.code & 255 == result, f"{name}: {r.code}"
        for count in limit + 1, 100000:
            f.write(f"{name}.axis", make(count))
            for command in "check", "build":
                f.axis(command, f"{name}.axis").expect(1, "", message, "the limit is")


def test_long_names(f):
    file, name = "f" * 90, "n" * 300
    f.write(f"{file}.axis", f"export {name}: field:\n    {name}: i32 = 6\n"
            f"export func get_{name}(v: {name}) -> i32:\n    return v.{name}\n")
    f.write("main.axis", f"mode compile\nimport {file}.axis\nfunc main() -> i32:\n"
            f"    v: {file}.{name}\n    return {file}.get_{name}(v)\n")
    f.build_and_run("main.axis").expect(6)
    f.write("main.axis", f"mode compile\nimport {file}.axis\nfunc main() -> i32:\n    return {file}.get_{name}(5)\n")
    f.axis("check", "main.axis").expect(1, "", "main.axis\", line 4", "Error: Arg 1 to")


# ── Other options ────────────────────────────────────────────

def test_dump_options(f):
    f.write("main.axis", """
        mode compile
        import length2, Vec2 from vector.axis
        func main() -> i32:
            v: Vec2
            return length2(v)
        """)
    f.write("vector.axis", """
        export Vec2: field:
            left: i32 = 3
        export func length2(v: Vec2) -> i32:
            return v.left * v.left
        """)
    for option in "--dump-tokens", "--dump-ir", "--dump-x64", "--verbose":
        f.axis("build", "main.axis", "-o", "program", option).expect(0, "")
    # the main file and the imported file
    f.axis("build", "main.axis", "-o", "program", "--dump-ast").expect(
        0, "", "main.axis", "import length2 as length2, Vec2 as Vec2 from vector.axis", "vector.axis",
        "fn main() -> i32", "fn length2(v: Vec2) -> i32", "left: i32 = 3")


def test_without_command(f):
    write_script(f)
    f.axis("main.axis").expect(0, "101\n")
    f.write("main.axis", "mode compile\nimport first.axis\nfunc main() -> i32:\n    return first.number()\n")
    f.axis("main.axis", "-o", "program" + EXE).expect(0, "")
    Result(subprocess.run([f.file("program" + EXE)], capture_output=True, timeout=60)).expect(101)


def main():
    ap = argparse.ArgumentParser(description="Test the AXIS command line")
    ap.add_argument("filter", nargs="?", default="", help="only tests with this in their name")
    ap.add_argument("--axis", default=os.path.join(ROOT, "axcc", "axis" + EXE), help="compiler to test")
    args = ap.parse_args()

    axis = os.path.abspath(args.axis)
    if not os.path.isfile(axis):
        sys.exit(f"compiler not found: {axis}")

    tests = [(name[5:], test) for name, test in globals().items()
             if name.startswith("test_") and args.filter in name]
    if not tests:
        sys.exit("no tests found")

    sys.stdout.reconfigure(errors="replace")    # messages can contain any file name
    failed = 0
    for name, test in tests:
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as path:
            try:
                test(Folder(axis, path))
            except (AssertionError, subprocess.TimeoutExpired) as e:
                failed += 1
                line = traceback.extract_tb(e.__traceback__)[1].lineno
                print(f"  FAIL {name} (line {line}): {e}")

    print(f"{len(tests) - failed} of {len(tests)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
