"""Peak memory of a compile whose largest function has thousands of blocks and of
values live across them.

The compiler runs on a board with 8 MB of PSRAM.  Per-block liveness kept as
full blocks x values bit matrices (register widening, the scratch picker's
liveness, the coalescer, SSA construction) grows with the square of a function:
62 MB here, against 36 MB with strips and sparse sets (ir/regalloc_priv.h,
RA_LIVE_STRIP_WORDS).
"""

import subprocess
import sys
from pathlib import Path

import pytest

TCC = Path(__file__).parent.parent.parent / "armv8m-tcc"
LIMIT_KB = 48 * 1024
# From a small process of its own: a child's ru_maxrss starts at the size of the
# process that forked it, and pytest's is larger than the compiler's.
MEASURE = """import resource, subprocess, sys
subprocess.run(sys.argv[1:], check=True)
print(resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss)"""

pytestmark = pytest.mark.skipif(not TCC.exists(), reason="needs armv8m-tcc")


def _source(n):
    body = "\n".join(f"    int v{i} = g({i}); if (v{i} > a) s += h(v{i});" for i in range(n))
    return f"int g(int); int h(int);\nint f(int a)\n{{\n  int s = 0;\n  do {{\n{body}\n  }} while (s < a);\n  return s;\n}}\n"


@pytest.mark.parametrize("opt", ["-O1", "-O2"])
def test_large_function_peak(tmp_path, opt):
    if b"__asan_init" in TCC.read_bytes():
        pytest.skip("ASan's shadow and quarantine are in the peak")
    src = tmp_path / "t.c"
    src.write_text(_source(6000))
    cmd = [str(TCC), opt, "-c", str(src), "-o", str(tmp_path / "t.o")]
    proc = subprocess.run([sys.executable, "-c", MEASURE, *cmd], capture_output=True, text=True)
    assert proc.returncode == 0, proc.stderr
    peak = int(proc.stdout)
    assert peak < LIMIT_KB, f"peak {peak} KB"
