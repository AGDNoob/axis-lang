#!/usr/bin/env python3
"""AXIS test runner for Linux and Windows.

usage: run_tests.py [-v] [-j JOBS] [--axis PATH] [filter]

Runs every program below code/tests at -O0, -O1, -O2, -O3 and -Os on the
system it is started on.  What a test expects is in the comments at the top:

    // EXPECT: 7         exit code (0 if missing)
    // INPUT: some text  one line of standard input, can be repeated
    // OUTPUT: 42        one line of standard output, can be repeated
    // ERROR: some text  "axis build" and "axis check" must fail with this message

The output is only checked if there is at least one OUTPUT line.  Programs
with "mode script" are started with "axis run", all others are built first.
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TESTS = os.path.join(ROOT, "code", "tests")
LEVELS = ["O0", "O1", "O2", "O3", "Os"]
EXE = ".exe" if os.name == "nt" else ""


class Test:
    def __init__(self, path):
        self.path = path
        self.name = os.path.splitext(os.path.relpath(path, TESTS))[0].replace(os.sep, "/")
        self.exit_code, self.error, self.script = None, None, False
        stdin, self.output = [], []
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
                    self.error = value.strip()
                elif line.strip() == "mode script":
                    self.script = True
        self.stdin = "".join(stdin).encode()

    def checks_something(self):
        return self.exit_code is not None or self.error is not None or bool(self.output)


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
        shutil.copy(test.path, base + ".axis")
        cmd = [axis, "run", base + ".axis", "-" + level]
    else:
        code, _, err = run([axis, "build", test.path, "-o", base + EXE, "-" + level])
        if test.error is not None:
            if code == 1 and test.error in err:
                code, _, err = run([axis, "check", test.path])
            if code == 1 and test.error in err:
                return None
            return f"expected the error '{test.error}', got ({code}): {err.strip()[:300]}"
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

    tests = []
    for folder, _, files in os.walk(TESTS):
        for file in sorted(files):
            if file.endswith(".axis") and "__axcache__" not in folder:
                test = Test(os.path.join(folder, file))
                if args.filter in test.name and test.checks_something():
                    tests.append(test)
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
