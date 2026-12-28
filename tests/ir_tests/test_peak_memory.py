"""Peak memory of a compile whose largest function has thousands of blocks and of
values live across them.

The compiler runs on a board with 8 MB of PSRAM.  Per-block liveness kept as
full blocks x values bit matrices (register widening, the scratch picker's
liveness, the coalescer, SSA construction) grows with the square of a function:
190 MB here, against 65 MB with strips and sparse sets (ir/regalloc_priv.h,
RA_LIVE_STRIP_WORDS).  In an ASan build, with no quarantine: 216 and 130 MB.
"""

import os
import subprocess
import sys
from pathlib import Path

import pytest

TCC = Path(__file__).parent.parent.parent / "armv8m-tcc"
LIMIT_KB = 100 * 1024
LIMIT_ASAN_KB = 170 * 1024
# From a small process of its own: a child's ru_maxrss starts at the size of the
# process that forked it, and pytest's is larger than the compiler's.
MEASURE = """import resource, subprocess, sys
subprocess.run(sys.argv[1:], check=True)
print(resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss)"""

pytestmark = pytest.mark.skipif(not TCC.exists(), reason="needs armv8m-tcc")


def _source(n):
    body = "\n".join(f"    int v{i} = g({i}); if (v{i} > a) s += h(v{i});" for i in range(n))
    return f"int g(int); int h(int);\nint f(int a)\n{{\n  int s = 0;\n  do {{\n{body}\n  }} while (s < a);\n  return s;\n}}\n"


def test_large_function_peak(tmp_path):
    limit = LIMIT_ASAN_KB if b"__asan_init" in TCC.read_bytes() else LIMIT_KB
    src = tmp_path / "t.c"
    src.write_text(_source(12000))
    cmd = [str(TCC), "-O2", "-c", str(src), "-o", str(tmp_path / "t.o")]
    asan = os.environ.get("ASAN_OPTIONS", "") + ":quarantine_size_mb=0:thread_local_quarantine_size_kb=0"
    proc = subprocess.run([sys.executable, "-c", MEASURE, *cmd], capture_output=True, text=True,
                          env={**os.environ, "ASAN_OPTIONS": asan.lstrip(":")})
    assert proc.returncode == 0, proc.stderr
    peak = int(proc.stdout)
    assert peak < limit, f"peak {peak} KB"
