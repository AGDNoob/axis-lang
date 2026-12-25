#!/usr/bin/env python3
"""Compares AXIS programs with the same programs in C, on Linux and Windows.

usage: bench.py [check] [run] [compile] [size] [options]

  check     every variant of a program must print the same result (always done)
  run       processor time of the programs
  compile   time from the source to the finished program
  size      bytes of machine code, and of the finished files

Without a name, everything is measured.  It takes about ten minutes.

  --axis PATH     the compiler (default: axcc/axis)
  --old PATH      an older AXIS compiler, to compare it at -O2
  --cc NAME       the C compiler (default: gcc)
  --rounds N      measurements for every number, the best one counts (default: 5)
  --core N        the processor core that everything runs on (default: 4)
  --only 06,10    only these programs
  --json FILE     save all measurements

What makes it a fair comparison:
- axis2c.py makes the C program out of the AXIS program, statement by statement
  and with the same types.  Nobody has written a better or worse version.
- All variants have to print the same.  On Linux, the C program also runs with
  checks for undefined behaviour and memory errors.
- Everything runs on one core, one after the other.  The variants take turns,
  so that a slow moment of the computer does not hit only one of them.
"""
import argparse
import ctypes
import glob
import json
import math
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
PROGRAMS = os.path.join(HERE, "Compile Mode")
WINDOWS = os.name == "nt"
EXE = ".exe" if WINDOWS else ""
LEVELS = ["-O0", "-O1", "-O2", "-O3", "-Os"]
STEPS = ["check", "run", "compile", "size"]
SLOW = 5000         # milliseconds, such a program is measured only once
COPIES = 12         # of all programs in the large program

# AXIS programs have no protection of the stack and no fixed-up addresses, so C
# does not have to pay for them either.
C_FLAGS = ["-std=c11", "-fwrapv", "-fno-stack-protector", "-fcf-protection=none", "-U_FORTIFY_SOURCE"]
if not WINDOWS:
    C_FLAGS.append("-no-pie")

sys.path.insert(0, HERE)
from axis2c import translate  # noqa: E402


# ---- processes

def use_core(core):
    """This process, and all that it starts, only run on one core."""
    if not WINDOWS:
        os.sched_setaffinity(0, {core})
        return
    kernel = ctypes.windll.kernel32
    kernel.GetCurrentProcess.restype = ctypes.c_void_p
    process = ctypes.c_void_p(kernel.GetCurrentProcess())
    above_normal, high = 0x8000, 0x80
    if not kernel.SetProcessAffinityMask(process, ctypes.c_size_t(1 << core)):
        raise SystemExit(f"there is no core {core}")
    kernel.SetPriorityClass(process, high) or kernel.SetPriorityClass(process, above_normal)


def cycles_per_ms():
    import winreg
    key = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0")
    return winreg.QueryValueEx(key, "~MHz")[0] * 1000


def start(program):
    """Runs a program: its processor time in ms, its exit code and output."""
    if WINDOWS:         # the usual clock for processor time only counts steps of 16 ms
        process = subprocess.Popen([program], stdout=subprocess.PIPE, stdin=subprocess.DEVNULL)
        output = process.stdout.read()
        process.wait()
        cycles = ctypes.c_uint64()
        ctypes.windll.kernel32.QueryProcessCycleTime(ctypes.c_void_p(int(process._handle)), ctypes.byref(cycles))
        return cycles.value / cycles_per_ms(), (process.returncode, output.replace(b"\r", b""))
    source, target = os.pipe()
    child = os.posix_spawn(program, [program], os.environ, file_actions=[(os.POSIX_SPAWN_DUP2, target, 1)])
    os.close(target)
    with os.fdopen(source, "rb") as pipe:
        output = pipe.read()
    _, status, usage = os.wait4(child, 0)
    return (usage.ru_utime + usage.ru_stime) * 1000, (os.waitstatus_to_exitcode(status), output)


def command(arguments):
    done = subprocess.run(arguments, capture_output=True, text=True, stdin=subprocess.DEVNULL)
    if done.returncode:
        raise SystemExit(f"{' '.join(arguments)}\n{done.stdout}{done.stderr}")
    return done.stdout + done.stderr


def stopwatch(arguments):
    begin = time.perf_counter()
    done = subprocess.run(arguments, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL)
    needed = (time.perf_counter() - begin) * 1000
    if done.returncode:
        raise SystemExit(f"failed: {' '.join(arguments)}")
    return needed


# ---- the programs

class Program:
    def __init__(self, path):
        self.name = os.path.basename(path)[len("bench"):-len(".axis")]
        self.source = path
        with open(path) as file:
            text = file.read()
        self.title = re.search(r"^// Benchmark \d+: (.*)", text)[1]
        self.width = int(re.search(r"^// Width: (\d+) bit", text, re.M)[1])


class Suite:
    def __init__(self, options, folder):
        self.axis, self.old, self.cc = options.axis, options.old, options.cc
        self.rounds, self.folder = options.rounds, folder
        paths = sorted(glob.glob(os.path.join(PROGRAMS, "*.axis")))
        only = options.only.split(",") if options.only else None
        self.programs = [p for p in map(Program, paths) if not only or p.name[:2] in only]
        self.variants = [f"axis {level}" for level in LEVELS] + [f"{self.cc} {level}" for level in LEVELS]
        if self.old:
            self.variants.append("old -O2")

    def path(self, name):
        return os.path.join(self.folder, name)

    def built(self, name, variant):
        return self.path(name + "_" + variant.replace(" ", "") + EXE)

    def build(self, name, variant, output):
        """The command that builds a variant of the program 'name'."""
        compiler, level = variant.split()
        if compiler == self.cc:
            return [self.cc, *C_FLAGS, level, self.path(name + ".c"), "-o", output, "-s"]
        return [self.old if compiler == "old" else self.axis, "build", self.path(name + ".axis"), level, "-o", output]

    def prepare(self):
        for program in self.programs:
            shutil.copy(program.source, self.path(program.name + ".axis"))
            with open(self.path(program.name + ".c"), "w", newline="\n") as file:
                file.write(translate(self.axis, self.path(program.name + ".axis")))
        jobs = [(p.name, v) for p in self.programs for v in self.variants]
        with ThreadPoolExecutor(max(1, (os.cpu_count() or 2) // 2)) as pool:
            list(pool.map(lambda job: command(self.build(*job, self.built(*job))), jobs))

    # ---- steps

    def check(self):
        jobs = [(p.name, v) for p in self.programs for v in self.variants]
        with ThreadPoolExecutor(max(1, (os.cpu_count() or 2) // 2)) as pool:
            results = dict(zip(jobs, pool.map(lambda job: start(self.built(*job))[1], jobs)))
            if not WINDOWS:
                results |= dict(pool.map(self.check_c, self.programs))
        different = 0
        for (name, variant), result in results.items():
            expected = results[name, self.variants[0]]
            if result != expected or result[0] != 0 or not result[1]:
                print(f"{name}, {variant}: {result}, expected {expected}")
                different += 1
        if different:
            raise SystemExit(f"{different} results are different")
        print(f"{len(self.programs)} programs, {len(results)} variants: every program always has the same result\n")

    def check_c(self, program):
        """Undefined behaviour would allow the C compiler to do something else."""
        output = self.path(program.name + "_checked")
        command([self.cc, *C_FLAGS, "-O1", "-fsanitize=undefined,address", "-fno-sanitize-recover=all",
                 self.path(program.name + ".c"), "-o", output])
        return (program.name, "C with checks"), start(output)[1]

    def run(self):
        times = {}
        for program in self.programs:
            taken = times[program.name] = {variant: [] for variant in self.variants}
            for turn in range(self.rounds):
                for variant in self.variants[::-1 if turn % 2 else 1]:
                    if not taken[variant] or taken[variant][0] < SLOW:
                        taken[variant].append(start(self.built(program.name, variant))[0])
            print(f"  {program.name}", file=sys.stderr, flush=True)
        best = {name: {variant: min(t) for variant, t in taken.items()} for name, taken in times.items()}
        base = f"{self.cc} -O2"

        def mean(variant, programs=self.programs, other=base):
            ratios = [best[p.name][variant] / best[p.name][other] for p in programs]
            return math.exp(sum(map(math.log, ratios)) / len(ratios))

        print("Run time in ms\n")
        table(["Program", *self.variants],
              [[p.title, *(number(best[p.name][v]) for v in self.variants)] for p in self.programs]
              + [[f"*Mean, {base} = 100 %*", *(f"{mean(v):.0%}" for v in self.variants)]])
        print(f"Run time by width, AXIS compared with {self.cc} at the same level\n")
        rows = []
        for width in sorted({p.width for p in self.programs}):
            programs = [p for p in self.programs if p.width == width]
            rows.append([f"{width} bit", str(len(programs)),
                         *(f"{mean(f'axis {level}', programs, f'{self.cc} {level}'):.0%}" for level in LEVELS)])
        table(["Width", "Programs", *LEVELS], rows)
        return times

    def compile(self):
        order = list(self.variants)
        mixed = random.Random(1)
        small = {v: 0.0 for v in self.variants}
        for program in self.programs:
            taken = {v: [] for v in self.variants}
            for _ in range(self.rounds):
                mixed.shuffle(order)    # Windows still works on the file of the one before
                for variant in order:
                    taken[variant].append(stopwatch(self.build(program.name, variant, self.built("compiled", variant))))
            for variant in self.variants:
                small[variant] += min(taken[variant]) / len(self.programs)
        with open(self.path("large.axis"), "w", newline="\n") as file:
            file.write(self.large_program())
        with open(self.path("large.c"), "w", newline="\n") as file:
            file.write(translate(self.axis, self.path("large.axis")))
        with open(self.path("large.axis")) as file:
            lines = sum(1 for line in file if line.strip())
        # the old compiler would need minutes, and version 1.3.1 also too much memory
        large = {v: min(stopwatch(self.build("large", v, self.built("large", v))) for _ in range(2))
                 for v in self.variants if not v.startswith("old")}
        print("Compile time in ms, from the source to the finished program\n")
        table(["Variant", "Small programs, average", f"One program with {lines} lines"],
              [[v, number(small[v]), number(large[v]) if v in large else "-"] for v in self.variants])
        return {"small": small, "large": large, "lines": lines}

    def large_program(self):
        """Many copies of all programs in one file, every copy with other numbers."""
        parts, calls = ["mode compile"], []
        for copy in range(COPIES):
            def other(line):
                if line.lstrip().startswith(("return 0", "while")) or "[" in line:
                    return line
                return re.sub(r"([-+*]) (\d+)\b", lambda m: f"{m[1]} {int(m[2]) + copy}", line)
            for program in self.programs:
                with open(program.source) as file:
                    text = file.read().split("mode compile\n")[1]
                end = f"_{program.name[:2]}_{copy}"
                names = re.findall(r"^func (\w+)", text, re.M) + re.findall(r"^(\w+): field:", text, re.M)
                for name in set(names):
                    text = re.sub(rf"\b{name}\b", name + end, text)
                parts.append("\n".join(map(other, text.split("\n"))))
                calls.append(f"    sum = sum + main{end}()")
        return "\n".join(parts + ["func main() -> i32:", "    sum: i32 = 0", *calls, "    return sum"]) + "\n"

    def size(self):
        code = {v: 0 for v in self.variants if not v.startswith("old")}
        files = {v: 0.0 for v in code}
        for program in self.programs:
            for variant in code:
                compiler, level = variant.split()
                files[variant] += os.path.getsize(self.built(program.name, variant)) / len(self.programs)
                if compiler == "axis":
                    text = command([self.axis, "--dump-x64", *self.build(program.name, variant, self.path("size"))[2:]])
                    code[variant] += int(re.search(r"\.text raw \((\d+) bytes\)", text)[1])
                else:
                    command([self.cc, *C_FLAGS, level, "-c", self.path(program.name + ".c"), "-o", self.path("size.o")])
                    text = command(["size", "-A", self.path("size.o")])
                    code[variant] += sum(int(n) for n in re.findall(r"^\.text\S*\s+(\d+)", text, re.M))
        print("Size in bytes\n")
        table(["Variant", "Machine code of all programs", "Finished file, average"],
              [[v, f"{code[v]:,}", f"{files[v]:,.0f}"] for v in code])
        return {"code": code, "files": files}


# ---- output

def number(value):
    return f"{value:.0f}" if value >= 100 else f"{value:.1f}"


def table(head, rows):
    print("| " + " | ".join(head) + " |")
    print("| --- |" + " ---: |" * (len(head) - 1))
    for row in rows:
        print("| " + " | ".join(row) + " |")
    print(flush=True)


def main():
    parser = argparse.ArgumentParser(usage=__doc__, add_help=False)
    parser.add_argument("steps", nargs="*")
    parser.add_argument("--axis", default=os.path.join(HERE, "..", "..", "axcc", "axis" + EXE))
    parser.add_argument("--old")
    parser.add_argument("--cc", default="gcc")
    parser.add_argument("--rounds", type=int, default=5)
    parser.add_argument("--core", type=int, default=4)
    parser.add_argument("--only")
    parser.add_argument("--json")
    parser.add_argument("-h", "--help", action="store_true")
    options = parser.parse_args()
    if options.help or any(step not in STEPS for step in options.steps):
        raise SystemExit(__doc__)
    options.axis = os.path.abspath(options.axis)
    options.old = os.path.abspath(options.old) if options.old else None
    if not WINDOWS:
        # In WSL, gcc looks for its linker in every Windows folder of the PATH.
        # That takes longer than everything else it does.
        os.environ["PATH"] = ":".join(p for p in os.environ["PATH"].split(":") if not p.startswith("/mnt/"))
    with tempfile.TemporaryDirectory(prefix="axis-bench-") as folder:
        suite = Suite(options, folder)
        if not suite.programs:
            raise SystemExit("no such program")
        suite.prepare()
        suite.check()
        use_core(options.core)
        results = {}
        for step in STEPS[1:]:
            if not options.steps or step in options.steps:
                results[step] = getattr(suite, step)()
        if options.json:
            with open(options.json, "w") as file:
                json.dump(results, file, indent=1)


if __name__ == "__main__":
    main()
