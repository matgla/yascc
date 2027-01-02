"""Which target the IR tests run for (docs/plans/x86_64_target.md, step 2).

    armv8m  (default)  armv8m-yasc, linked against newlib, run in QEMU
    x86_64             x86_64-yasc compiles AND links (glibc), the binary runs
                       on this host -- no emulation

Selected with pytest's --target (conftest.py), which exports TCC_TEST_TARGET
so xdist workers and helper scripts (run.py) see the same choice.  --compiler
PATH tests another build of that target's compiler, TCC_TEST_COMPILER likewise.

A test file takes its compiler from TARGET_COMPILER, never by a path of its own.
"""
import os
from pathlib import Path

TARGETS = ("armv8m", "x86_64")
TEST_TARGET = os.environ.get("TCC_TEST_TARGET", "armv8m")
if TEST_TARGET not in TARGETS:
    raise SystemExit(f"TCC_TEST_TARGET={TEST_TARGET!r}: want one of {TARGETS}")

IR_TESTS = Path(__file__).resolve().parent
ROOT = IR_TESTS.parents[1]  # the tinycc tree

IS_X86_64 = TEST_TARGET == "x86_64"
TARGET_COMPILER = Path(os.environ.get("TCC_TEST_COMPILER") or ROOT / f"{TEST_TARGET}-yasc")
BINUTILS = "" if IS_X86_64 else "arm-none-eabi-"  # the prefix of the target's objdump, nm, ...
TRAP = "ud2" if IS_X86_64 else "udf"  # a failed check's instruction, as objdump spells it
TARGET_RUNTIME = ROOT / f"{TEST_TARGET}-libtcc1.a"

# What x86_64-yasc needs besides the sources: its own include/ (stdarg.h, ...)
# before the host's glibc headers, the test directory for the tests' local
# headers, -B for x86_64-libtcc1.a.
X86_64_FLAGS = (f"-B{ROOT}", f"-I{ROOT}/include", f"-I{IR_TESTS}")
