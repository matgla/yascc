#!/usr/bin/env python3
"""The x86_64 test gate (docs/plans/x86_64_target.md, step 2).

Runs the test files of tests/ir_tests (the IR programs and the GCC torture
suite natively, the yasc and diagnostic tests) with x86_64-yasc (pytest
--target=x86_64) and compares the set of passing tests with
tests/ir_tests/x86_64_baseline.txt:

  * a test in the baseline that no longer passes fails the gate;
  * a test that fails and never passed fails the gate too, unless
    tests/ir_tests/x86_64_known_failures.txt names the open report
    (docs/tasks, docs/bugs) about it;
  * a test of the baseline that is skipped because the host has no gcc -m32,
    ctags, gdb or valgrind is counted and not judged; any other skip fails the gate;
  * tests about ARM code are not run: tests/ir_tests/x86_64_exclusions.txt.  A
    test of the baseline cannot be put there;
  * new passes are listed -- `--update` records them as the new floor.

  scripts/x86_64_gate.py                 # run, compare, summary per suite/level
  scripts/x86_64_gate.py --update        # ... and keep the new floor
  scripts/x86_64_gate.py -- -k hello     # extra pytest arguments

GCC torture sources: GCC_TORTURE_PATH, or the gcc-testsuite submodule
(`make download-gcc-tests`); without either the torture suite is skipped and
the gate says so.  Needs x86_64-yasc and x86_64-libtcc1.a
(`make x86_64-yasc && make -C lib CROSS_TARGET=x86_64`).
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from collections import defaultdict
from pathlib import Path

TOP = Path(__file__).resolve().parent.parent
IR = TOP / "tests" / "ir_tests"
BASELINE = IR / "x86_64_baseline.txt"
sys.path.insert(0, str(IR))
from x86_64_lists import EXCLUSIONS, find_rule, load_known_failures, load_rules  # noqa: E402
SUITES = ["."]
LEVEL_RE = re.compile(r"-(O[0-3s])\]$|_(O[0-3s])\]$|(O[0-3s])\]$")


def read_baseline():
    if not BASELINE.exists():
        return set()
    return {line for line in BASELINE.read_text().splitlines() if line and not line.startswith("#")}


def write_baseline(passing):
    lines = [
        "# Tests passing on x86_64 (scripts/x86_64_gate.py --update).  Generated;",
        "# the gate fails when one of them stops passing.",
        f"# passing: {len(passing)}",
    ]
    BASELINE.write_text("\n".join(lines + sorted(passing)) + "\n")


def run_pytest(junit, jobs, extra):
    py = os.environ.get("PYTHON", sys.executable)
    cmd = [py, "-m", "pytest", *SUITES, "--target=x86_64", "-q", "-p", "no:cacheprovider",
           f"--junitxml={junit}", "-o", "junit_family=xunit1",
           "-o", "tmp_path_retention_policy=failed"]  # 2 GB otherwise: too much for a /tmp in memory
    if jobs != "1":
        cmd += ["-n", jobs, "--dist", "worksteal"]
    cmd += extra
    env = dict(os.environ, TCC_TEST_TARGET="x86_64")
    print("+", " ".join(cmd), flush=True)
    return subprocess.run(cmd, cwd=IR, env=env).returncode


SLOW_SKIPS = set()
# A skip for a tool of the host, by its reason: says nothing about x86_64-yasc.
TOOL_REASONS = ("no gcc that builds 32-bit programs", "needs universal-ctags", "no gdb",
                "needs valgrind and a tcc without ASan")
TOOL_SKIPS = {}


def parse_junit(junit):
    """{test id: 'pass'|'fail'|'skip'}; test id = FILE::NAME."""
    out = {}
    for tc in ET.parse(junit).getroot().iter("testcase"):
        cls = tc.get("classname", "")
        mod = cls.split(".")[0] + ".py"
        tid = f"{mod}::{tc.get('name')}"
        skipped = tc.find("skipped")
        if skipped is not None:
            # A sanitized build leaves out its slowest tests and those that
            # measure the compiler's stack frames: not judged.
            why = (skipped.get("message") or "") + (skipped.text or "")
            if "ASan/valgrind" in why or "sanitizer build" in why:
                SLOW_SKIPS.add(tid)
            tool = next((r for r in TOOL_REASONS if r in why), None)
            if tool:
                TOOL_SKIPS[tid] = tool
            out[tid] = "skip"
        elif tc.find("failure") is not None or tc.find("error") is not None:
            out[tid] = "fail"
        else:
            out[tid] = "pass"
    return out


SUITE_NAMES = {
    "test_qemu_execution": "IR programs",
    "test_gcc_execute_ir": "GCC torture execute",
    "test_gcc_compile_ir": "GCC torture compile",
    "test_x86_64_abi": "SysV interop with gcc",
}
RUNS = ("test_qemu.py", "test_gcc_torture_ir.py", "test_x86_64_abi.py")


def group_of(tid):
    mod, name = tid.split("::", 1)
    func = name.split("[", 1)[0]
    m = LEVEL_RE.search(name)
    level = next((g for g in m.groups() if g), "-") if m else "-"
    if mod not in RUNS:
        return "yasc and diagnostics", "-"
    return SUITE_NAMES.get(func, f"{mod} (other)"), level


def summary(results):
    table = defaultdict(lambda: [0, 0, 0])  # pass, fail, skip
    for tid, st in results.items():
        row = table[group_of(tid)]
        row[{"pass": 0, "fail": 1, "skip": 2}[st]] += 1
    width = max([len(f) for f, _ in table] + [10])
    print(f"\n{'suite'.ljust(width)}  level   pass   fail   skip")
    for (func, level), (p, f, s) in sorted(table.items()):
        print(f"{func.ljust(width)}  {level:5} {p:6} {f:6} {s:6}")
    tot = [sum(r[i] for r in table.values()) for i in range(3)]
    print(f"{'total'.ljust(width)}        {tot[0]:6} {tot[1]:6} {tot[2]:6}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--update", action="store_true", help="record the passing set as the new floor")
    ap.add_argument("--accept-regressions", action="store_true",
                    help="with --update: allow tests to leave the baseline (say why in the commit)")
    ap.add_argument("-j", default="auto", help="pytest-xdist workers (1 = no xdist)")
    ap.add_argument("--junit", help="reuse this JUnit XML instead of running pytest")
    ap.add_argument("pytest_args", nargs="*", help="extra pytest arguments (after --)")
    a = ap.parse_args()

    arm_only, known = load_rules(EXCLUSIONS), load_known_failures()
    base = read_baseline()
    hidden = sorted(t for t in base if find_rule(arm_only, t))
    if hidden:
        sys.exit(f"{EXCLUSIONS.name} leaves out {len(hidden)} tests that pass on x86_64, e.g. {hidden[0]}")

    for need in (TOP / "x86_64-yasc", TOP / "x86_64-libtcc1.a"):
        if not need.exists():
            sys.exit(f"missing {need}: make x86_64-yasc && make -C lib CROSS_TARGET=x86_64")
    torture = Path(os.environ.get("GCC_TORTURE_PATH",
                                  TOP / "tests/gcctestsuite/gcc-testsuite/gcc/testsuite/gcc.c-torture"))
    if not torture.exists():
        print(f"note: no GCC torture sources at {torture}: that suite is skipped "
              "(set GCC_TORTURE_PATH or run `make download-gcc-tests`)", flush=True)

    if a.junit:
        results = parse_junit(a.junit)
    else:
        with tempfile.TemporaryDirectory() as tmp:
            junit = Path(tmp) / "x86_64.xml"
            run_pytest(junit, a.j, a.pytest_args)
            if not junit.exists():
                sys.exit("pytest produced no report")
            results = parse_junit(junit)

    summary(results)
    passing = {t for t, s in results.items() if s == "pass"}
    # TCC_TEST_LEVELS / TCC_TEST_FULL (tests/ir_tests/conftest.py): `make test`
    # runs a subset of the levels, which is as partial as a -k.
    subset = os.environ.get("TCC_TEST_LEVELS", "all").strip() not in ("", "all")
    partial = bool(a.pytest_args) or subset
    # A partial run (-k ..., some levels) only judges the tests it ran.
    judged = (base & set(results) if partial else base) - SLOW_SKIPS - set(TOOL_SKIPS)
    regressed = sorted(t for t in judged if t not in passing)
    new = sorted(passing - base)
    reports, unexplained = defaultdict(int), []
    for t in sorted(t for t, s in results.items() if s == "fail" and t not in base):
        rule = find_rule(known, t)
        if rule:
            reports[rule[1]] += 1
        else:
            unexplained.append(t)
    fixed = sorted({r[0] for r in (find_rule(known, t) for t in new) if r})

    print(f"\nbaseline: {len(base)} passing; now {len(passing)} passing"
          f" ({len(new)} new, {len(regressed)} regressed)")
    for reason, n in sorted(reports.items()):
        print(f"  {n:3} known to fail: {reason}")
    for t in fixed:
        print(f"  passes now, at some level: take it out of x86_64_known_failures.txt, or narrow it: {t}")
    for t in regressed[:50]:
        print(f"  REGRESSED {t}")
    if len(regressed) > 50:
        print(f"  ... and {len(regressed) - 50} more")
    for t in unexplained[:50]:
        print(f"  UNEXPLAINED {t}")
    if len(unexplained) > 50:
        print(f"  ... and {len(unexplained) - 50} more")
    if unexplained:
        print("  A test about ARM code goes to x86_64_exclusions.txt.  Anything else gets a report in docs/tasks or\n"
              "  docs/bugs and a line in x86_64_known_failures.txt (both lists: tests/ir_tests).")

    if SLOW_SKIPS:
        print(f"  {len(SLOW_SKIPS)} tests skipped under ASan/valgrind, not judged")
    for reason in TOOL_REASONS:
        n = sum(r == reason for t, r in TOOL_SKIPS.items() if t in base)
        if n:
            print(f"  {n} tests skipped, not judged: {reason}")

    if a.update:
        if SLOW_SKIPS:
            sys.exit("--update needs a build without ASan/valgrind")
        if base & set(TOOL_SKIPS):
            sys.exit("--update would drop the tests skipped for a missing tool: install it")
        if partial:
            sys.exit("--update needs a full run (no extra pytest arguments, TCC_TEST_LEVELS=all)")
        if regressed and not a.accept_regressions:
            sys.exit("not updating: tests regressed (--accept-regressions to drop them anyway)")
        if unexplained:
            sys.exit("not updating: there are failures without a report")
        write_baseline(passing)
        print(f"baseline updated: {len(passing)} passing")
        return 0
    if new:
        print(f"  {len(new)} new passes -- `scripts/x86_64_gate.py --update` keeps them")
    return 1 if regressed or unexplained else 0


if __name__ == "__main__":
    sys.exit(main())
