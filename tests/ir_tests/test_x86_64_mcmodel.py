"""-mcmodel=medium: zero-filled objects over 64 KB go to .lbss, after everything
addressed with 32 bits, and code reaches them through the GOT.  The programs use
a few pages of their 7 GB."""
import shutil
import subprocess

import pytest

from tcc_target import IS_X86_64, TARGET_COMPILER, X86_64_FLAGS

pytestmark = pytest.mark.skipif(not IS_X86_64, reason="an x86_64 option")

MAIN = """\
#include <stdio.h>
#include <string.h>
struct rec { long id; char pad[1016]; };
static int big[750000000];
struct rec second[4000000];
static struct rec third[100];
extern int other[];
extern long sized[70000];
int small, *last = &big[749999999];
static char table[70000] = {1, 2, 3};
int get_other(long i);

__attribute__((noinline)) static long sum(int n)
{
  long s = 0;
  for (int i = 0; i < n; i++)
    s += big[i];
  return s;
}

int main(void)
{
  static char local[80000];
  volatile long i = 749999999;
  for (int k = 0; k < 100; k++)
    big[k] = k;
  big[i] = 42;
  big[600000000] += 7;
  second[3999999].id = 9;
  second[i - 746000000].pad[5] = 3;
  memcpy(&third[99], &second[3999999], sizeof third[0]);
  other[2] = 5;
  sized[69999] = 6;
  local[79999] = 8;
  small = 1;
  printf("%d %d %d %ld\\n", *last, big[749999999], big[i - 149999999], sum(100));
  printf("%ld %d %d %d %d\\n", third[99].id, third[99].pad[5], get_other(2), local[i - 749920000], small);
  printf("%d %ld %ld\\n", table[i - 749999997], (long)(last - big), (long)sizeof big);
  return 0;
}
"""
OTHER = """\
int other[80000];
long sized[70000];
int get_other(long i) { return other[i] + (int)sized[69999]; }
"""
EXPECT = "42 42 7 4950\n9 3 11 8 1\n3 749999999 3000000000\n"


def _ok(cmd, cwd):
    proc = subprocess.run([str(c) for c in cmd], cwd=cwd, capture_output=True, text=True)
    assert proc.returncode == 0, proc.stderr
    return proc.stdout


@pytest.mark.parametrize("opt", ["-O0", "-O1", "-O2", "-Os"])
@pytest.mark.parametrize("linker", ["yasc", "gcc"])
@pytest.mark.parametrize("other", ["yasc", "gcc"])
def test_objects_past_2_gb(tmp_path, linker, other, opt):
    gcc = shutil.which("gcc")
    if "gcc" in (linker, other) and not gcc:
        pytest.skip("needs gcc")
    (tmp_path / "m.c").write_text(MAIN)
    (tmp_path / "o.c").write_text(OTHER)
    yasc = [TARGET_COMPILER, *X86_64_FLAGS, "-ccompat", "-mcmodel=medium", opt]
    _ok([*yasc, "-c", "m.c", "-o", "m.o"], tmp_path)
    _ok([*(yasc if other == "yasc" else [gcc, "-mcmodel=medium", "-fPIE", opt]), "-c", "o.c", "-o", "o.o"], tmp_path)
    libs = [TARGET_COMPILER.parent / "x86_64-libtcc1.a"] if linker == "gcc" else []
    _ok([*(yasc if linker == "yasc" else [gcc]), "m.o", "o.o", *libs, "-o", "t"], tmp_path)
    assert _ok(["./t"], tmp_path) == EXPECT


def test_the_small_model_is_the_default(tmp_path):
    (tmp_path / "o.c").write_text(OTHER)
    for flags, large in (([], False), (["-mcmodel=small"], False), (["-mcmodel=medium"], True)):
        _ok([TARGET_COMPILER, *X86_64_FLAGS, "-ccompat", *flags, "-c", "o.c", "-o", "o.o"], tmp_path)
        assert (b".lbss" in (tmp_path / "o.o").read_bytes()) == large, flags


def test_another_model_is_an_error(tmp_path):
    (tmp_path / "o.c").write_text(OTHER)
    proc = subprocess.run([str(TARGET_COMPILER), "-mcmodel=large", "-c", "o.c"], cwd=tmp_path, capture_output=True, text=True)
    assert proc.returncode == 1 and "unsupported -mcmodel value 'large' (small, medium)" in proc.stderr
