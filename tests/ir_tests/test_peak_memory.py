"""Peak memory of a compile whose largest function has thousands of blocks and of
values live across them.

The compiler runs on a board with 8 MB of PSRAM.  Per-block liveness kept as
full blocks x values bit matrices (register widening, the scratch picker's
liveness, the coalescer, SSA construction) grows with the square of a function:
62 MB here, against 36 MB with strips and sparse sets (ir/regalloc_priv.h,
RA_LIVE_STRIP_WORDS).
"""

import os
import subprocess
from pathlib import Path

import pytest

TCC = Path(__file__).parent.parent.parent / "armv8m-tcc"
LIMIT_KB = 48 * 1024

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
    child = subprocess.Popen([str(TCC), opt, "-c", str(src), "-o", str(tmp_path / "t.o")])
    _, status, usage = os.wait4(child.pid, 0)
    child.returncode = os.waitstatus_to_exitcode(status)
    assert child.returncode == 0
    assert usage.ru_maxrss < LIMIT_KB, f"peak {usage.ru_maxrss} KB"
