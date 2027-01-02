"""The FP conformance suite's flush-to-zero excuse, checked without a board.

The RP2350 DCP flushes subnormal doubles, and QEMU has no DCP, so what the suite
accepts from it and whether the board image uses it at all is checked here.
"""

import platform
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

from tcc_target import BINUTILS, TARGET_COMPILER

TCC_TOP = Path(__file__).parent.parent.parent
FP_DIR = TCC_TOP / "tests" / "fp"
TCC = TARGET_COMPILER

sys.path.insert(0, str(TCC_TOP / "tests" / "benchmarks"))


@pytest.mark.skipif(platform.machine() != "x86_64" or shutil.which("gcc") is None, reason="needs an x86_64 gcc")
def test_only_the_flushed_result_is_accepted(tmp_path):
    exe = tmp_path / "ftz"
    subprocess.run(["gcc", "-O1", "-Wall", "-Werror", FP_DIR / "ftz_rule_test.c", "-o", exe], check=True)
    r = subprocess.run([exe], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout


def _verdict(verdict, flushed, allow_ftz):
    import run_fp_conformance

    out = (f"FP conformance: {flushed} double results flushed to zero, accepted: add {flushed}\r\n"
           f"FP CONFORMANCE: {verdict}\r\n")
    return run_fp_conformance.report(out, allow_ftz)


def test_the_verdict_counts_flushed_results():
    assert _verdict("PASS", 0, False) == 0
    assert _verdict("PASS", 7, True) == 0
    assert _verdict("PASS", 7, False) == 7
    assert _verdict("FAIL failures=2", 7, True) == 2


@pytest.mark.skipif(not TCC.exists() or shutil.which(BINUTILS + "objdump") is None,
                    reason="needs armv8m-yasc and arm-none-eabi-objdump")
@pytest.mark.parametrize("mfpu", ["rp2350", "fpv5-sp-d16"])
def test_library_calls_do_not_pass_as_inline_code(tmp_path, mfpu):
    import run_fp_conformance

    src, obj = tmp_path / "t.c", tmp_path / "t.o"
    src.write_text("double d(double a, double b) { return a + b; }\nfloat f(float a, float b) { return a + b; }\n")
    for abi in ("softfp", "soft"):
        subprocess.run([TCC, "-c", "-O1", "-mcpu=cortex-m33", "-mthumb", f"-mfloat-abi={abi}", f"-mfpu={mfpu}", src,
                        "-o", obj], check=True)
        if abi == "softfp":
            run_fp_conformance.check_inline(obj, mfpu)
        else:
            with pytest.raises(SystemExit):
                run_fp_conformance.check_inline(obj, mfpu)
