"""Peak memory of a compile and of a link.

The compiler runs on a board with 8 MB of PSRAM.

The compile: its largest function has thousands of blocks and of values live
across them.  Per-block liveness kept as
full blocks x values bit matrices (register widening, the scratch picker's
liveness, the coalescer, SSA construction) grows with the square of a function:
190 MB here, against 65 MB with strips and sparse sets (ir/regalloc_priv.h,
RA_LIVE_STRIP_WORDS).  In an ASan build, with no quarantine: 216 and 130 MB.

The link: 30000 functions in sections of their own.  Their Sections and the
relocations of .text are its two largest blocks; held together they were 28.6 MB
here, and 22.3 MB with one after the other (coalesce_split_sections).  ASan: 38.0
and 33.6 MB.
"""

import os
import subprocess
import sys
from pathlib import Path

import pytest

from tcc_target import IS_X86_64, TARGET_COMPILER

TCC = TARGET_COMPILER
LIMIT_KB = 100 * 1024
LIMIT_ASAN_KB = 170 * 1024
# ELF64's relocation entries are three times ELF32's: 51 MB
LINK_LIMIT_KB = 58000 if IS_X86_64 else 25500
LINK_LIMIT_ASAN_KB = 80000 if IS_X86_64 else 35300
# From a small process of its own: a child's ru_maxrss starts at the size of the
# process that forked it, and pytest's is larger than the compiler's.
MEASURE = """import resource, subprocess, sys
subprocess.run(sys.argv[1:], check=True)
print(resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss)"""

pytestmark = pytest.mark.skipif(not TCC.exists(), reason="needs the compiler")


def _source(n):
    body = "\n".join(f"    int v{i} = g({i}); if (v{i} > a) s += h(v{i});" for i in range(n))
    return f"int g(int); int h(int);\nint f(int a)\n{{\n  int s = 0;\n  do {{\n{body}\n  }} while (s < a);\n  return s;\n}}\n"


def _peak(*args):
    asan = os.environ.get("ASAN_OPTIONS", "") + ":quarantine_size_mb=0:thread_local_quarantine_size_kb=0"
    proc = subprocess.run([sys.executable, "-c", MEASURE, str(TCC), *map(str, args)], capture_output=True, text=True,
                          env={**os.environ, "ASAN_OPTIONS": asan.lstrip(":")})
    assert proc.returncode == 0, proc.stderr
    return int(proc.stdout.split()[-1])


def _limit(plain, asan):
    return asan if b"__asan_init" in TCC.read_bytes() else plain


def test_large_function_peak(tmp_path):
    src = tmp_path / "t.c"
    src.write_text(_source(12000))
    peak = _peak("-O2", "-c", src, "-o", tmp_path / "t.o")
    assert peak < _limit(LIMIT_KB, LIMIT_ASAN_KB), f"peak {peak} KB"


def test_link_of_many_functions_peak(tmp_path):
    n = 30000
    many = tmp_path / "many.c"
    many.write_text("int g(int);" + "".join(f"int f{i}(int);" for i in range(n + 1)) + "\n" +
                    "".join(f"int f{i}(int a) {{ {'g(a);' * 15} return f{i + 1}(a); }}\n" for i in range(n)))
    start = tmp_path / "start.c"
    start.write_text(f"int f0(int);\nint g(int a) {{ return a; }}\nint f{n}(int a) {{ return a; }}\n"
                     "int _start(void) { return f0(1); }\n")
    for src in (many, start):
        _peak("-w", "-O0", "-ffunction-sections", "-c", src, "-o", src.with_suffix(".o"))
    top = TCC.parent
    # -nostdlib keeps libtcc1 and the FP runtime: found in the build tree
    link = (f"-B{top}", f"-L{top}/lib", f"-L{top}/lib/fp", f"-L{top}", "-nostdlib", "-Wl,--gc-sections",
            start.with_suffix(".o"), many.with_suffix(".o"), "-o", tmp_path / "t.elf")
    # Runs differ by up to 1.5 MB (ASan), and one takes a fraction of a second.
    peak = min(_peak(*link) for _ in range(5))
    assert peak < _limit(LINK_LIMIT_KB, LINK_LIMIT_ASAN_KB), f"peak {peak} KB"
