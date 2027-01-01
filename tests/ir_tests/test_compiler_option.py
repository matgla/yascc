"""`pytest --compiler PATH`: the suites use that compiler, not the tree's."""

import subprocess
import sys
from pathlib import Path

import pytest

from tcc_target import TARGET_COMPILER, TEST_TARGET

CURRENT_DIR = Path(__file__).parent

pytestmark = pytest.mark.skipif(not TARGET_COMPILER.exists(), reason="needs the compiler")


def _pytest(tmp_path, compiler, *args):
    return subprocess.run(
        [sys.executable, "-m", "pytest", "-q", "-p", "no:cacheprovider", f"--basetemp={tmp_path / 'inner'}",
         f"--target={TEST_TARGET}", "--compiler", str(compiler), *args],
        cwd=CURRENT_DIR, capture_output=True, text=True,
    )


@pytest.mark.parametrize("test", [
    ["test_qemu.py", "-k", "o2_div_const and O0"],
    ["test_tainted_format.py"],
    ["-n2", "test_sizeof_checks.py"],
])
def test_a_broken_compiler_fails_the_suite(tmp_path, test):
    proc = _pytest(tmp_path, "/bin/false", *test)
    assert proc.returncode == 1 and " failed" in proc.stdout, proc.stdout + proc.stderr


def test_another_name_is_still_our_compiler(tmp_path):
    other = tmp_path / "cc-under-test"
    other.symlink_to(TARGET_COMPILER)
    proc = _pytest(tmp_path, other, "test_qemu.py", "-k", "o2_div_const and O0")
    assert proc.returncode == 0 and " passed" in proc.stdout, proc.stdout + proc.stderr


def test_no_such_compiler_is_an_error(tmp_path):
    proc = _pytest(tmp_path, tmp_path / "none", "test_sizeof_checks.py")
    assert proc.returncode not in (0, 1), proc.stdout + proc.stderr
