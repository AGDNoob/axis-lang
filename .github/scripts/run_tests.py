#!/usr/bin/env python3
"""AXIS test runner for Linux and Windows.

usage: run_tests.py [-v] [-j JOBS] [--axis PATH] [filter]

Runs every program below code/tests at -O0, -O1, -O2, -O3 and -Os on the
system it is started on.  A folder with a main.axis is one test, all other
files in it and below it are only there to be imported.  What a test expects
is in the comments at the top (of main.axis):

    // EXPECT: 7            exit code (0 if missing)
    // INPUT: some text     one line of standard input, can be repeated
    // OUTPUT: 42           one line of standard output, can be repeated
    // ERROR: some text     the compiler must fail with this message, and
                            "axis check" as well
    // WARNING: some text   "axis check --all" must succeed and print this
                            message, can be repeated
    // ERROR AT: circle.axis:7
    // WARNING AT: circle.axis:7
                            file and line that the message above is about; the
                            line can be left out

The output is only checked if there is at least one OUTPUT line.  Programs
with "mode script" are started with "axis run", all others are built first.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TESTS = os.path.join(ROOT, "code", "tests")
LEVELS = ["O0", "O1", "O2", "O3", "Os"]
EXE = ".exe" if os.name == "nt" else ""


class Message:
    """An error or a warning that the compiler has to print"""
    def __init__(self, text):
        self.text, self.place = text, None

    def __str__(self):
        return f"'{self.text}'" + (f" at {self.place}" if self.place else "")

    def is_in(self, err, folder):
        if self.place is None:
            return self.text in err
        file, _, line = self.place.partition(":")
        file = os.path.join(folder, file)
        # [text, file, line, text, file, line, text, ...]
        parts = re.split(r'  File "(.*)", line (\d+)', err)
        return any(self.text in parts[i + 2] and line in ("", parts[i + 1])
                   and os.path.exists(parts[i]) and os.path.samefile(parts[i], file)
                   for i in range(1, len(parts), 3))


class Test:
    def __init__(self, path):
        self.path = path
        self.is_folder = os.path.basename(path) == "main.axis"
        self.name = os.path.relpath(os.path.dirname(path) if self.is_folder
                                    else os.path.splitext(path)[0], TESTS).replace(os.sep, "/")
        self.exit_code, self.error, self.script = None, None, False
        stdin, self.output, self.warnings = [], [], []
        with open(path, encoding="utf-8") as f:
            for line in f.read().split("\n"):
                key, _, value = line.partition(":")
                value = value[1:] if value.startswith(" ") else value
                if key == "// EXPECT":
                    self.exit_code = int(value.split()[0])
                elif key == "// INPUT":
                    stdin.append(value + "\n")
                elif key == "// OUTPUT":
                    self.output.append(value)
                elif key == "// ERROR":
                    self.error = Message(value.strip())
                elif key == "// ERROR AT":
                    self.error.place = value.strip()
                elif key == "// WARNING":
                    self.warnings.append(Message(value.strip()))
                elif key == "// WARNING AT":
                    self.warnings[-1].place = value.strip()
                elif line.strip() == "mode script":
                    self.script = True
        self.stdin = "".join(stdin).encode()

    def checks_something(self):
        return (self.exit_code is not None or self.error is not None
                or bool(self.output) or bool(self.warnings))


def run(cmd, stdin=b""):
    """Exit code, output and error output; the exit code is None on a timeout"""
    try:
        r = subprocess.run(cmd, input=stdin, capture_output=True, timeout=20)
    except subprocess.TimeoutExpired:
        return None, "", ""
    return (r.returncode, r.stdout.decode("utf-8", "replace").replace("\r\n", "\n"),
            r.stderr.decode("utf-8", "replace"))


def run_test(axis, work, test, level):
    """None if the test passes, otherwise what went wrong"""
    base = os.path.join(work, test.name.replace("/", "_") + "_" + level)
    if test.script:
        # Run a copy, because the cache is written next to the program
        folder = os.path.dirname(test.path)
        if test.is_folder:
            shutil.copytree(folder, base, ignore=shutil.ignore_patterns("__axcache__"))
        else:
            os.mkdir(base)
            shutil.copy(test.path, base)
        source = os.path.join(base, os.path.basename(test.path))
        cmd = [axis, "run", source, "-" + level]
    else:
        source = test.path
        cmd = [axis, "build", source, "-o", base + EXE, "-" + level]

    if test.error:
        for command in cmd, [axis, "check", source]:
            code, _, err = run(command)
            if code != 1 or not test.error.is_in(err, os.path.dirname(source)):
                return (f"'axis {command[1]}': expected the error {test.error}, "
                        f"got ({code}): {err.strip()[:300]}")
        return None

    if test.warnings:
        code, _, err = run([axis, "check", source, "--all"])
        for warning in test.warnings:
            if code != 0 or not warning.is_in(err, os.path.dirname(source)):
                return f"expected the warning {warning}, got ({code}): {err.strip()[:300]}"

    if not test.script:
        code, _, err = run(cmd)
        if code != 0:
            return "compiler hangs" if code is None else f"compiler failed ({code}): {err.strip()[:300]}"
        cmd = [base + EXE]

    code, out, err = run(cmd, test.stdin)
    if code is None:
        return "timeout"
    if code != (test.exit_code or 0):
        return f"exit code {code}, expected {test.exit_code or 0} {err.strip()[:300]}"
    if test.output:
        got = [line.rstrip() for line in out.split("\n")[:-1]]
        if got != test.output:
            return f"wrong output\n      expected {test.output}\n      got      {got}"
    return None


def find_tests():
    for folder, folders, files in os.walk(TESTS):
        if "main.axis" in files:
            folders.clear()     # everything below belongs to this test
            files = ["main.axis"]
        for file in sorted(files):
            if file.endswith(".axis") and "__axcache__" not in folder:
                yield Test(os.path.join(folder, file))


def main():
    ap = argparse.ArgumentParser(description="Run the AXIS tests")
    ap.add_argument("filter", nargs="?", default="", help="only tests with this in their name")
    ap.add_argument("-v", action="store_true", help="also list the tests that pass")
    ap.add_argument("-j", type=int, default=os.cpu_count() or 2, help="tests to run at once")
    ap.add_argument("--axis", default=os.path.join(ROOT, "axcc", "axis" + EXE), help="compiler to test")
    args = ap.parse_args()

    axis = os.path.abspath(args.axis)
    if not os.path.isfile(axis):
        sys.exit(f"compiler not found: {axis}")

    tests = [t for t in find_tests() if args.filter in t.name and t.checks_something()]
    if not tests:
        sys.exit("no tests found")

    failed = 0
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as work, \
            ThreadPoolExecutor(args.j) as pool:
        jobs = [(t, lvl, pool.submit(run_test, axis, work, t, lvl)) for t in tests for lvl in LEVELS]
        for test, level, job in jobs:
            problem = job.result()
            if problem:
                failed += 1
                print(f"  FAIL {test.name} -{level}: {problem}")
            elif args.v:
                print(f"  ok   {test.name} -{level}")

    print(f"{len(jobs) - failed} of {len(jobs)} passed ({len(tests)} tests at {len(LEVELS)} levels)")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
