"""What a 64-bit target can get wrong in code shared with the 32-bit one: a
pointer or a size cut to 32 bits.  Native programs (--target=x86_64)."""

import subprocess

import pytest

from tcc_target import IS_X86_64, TARGET_COMPILER, X86_64_FLAGS

pytestmark = pytest.mark.skipif(not IS_X86_64, reason="x86_64 only")


def _cc(tmp_path, text, *flags):
    src = tmp_path / "t.c"
    src.write_text(text)
    return subprocess.run([str(TARGET_COMPILER), *X86_64_FLAGS, *flags, str(src), "-o", str(tmp_path / "t")],
                          capture_output=True, text=True)


@pytest.mark.parametrize("check", ["null", "alignment"])
def test_pointer_checks_read_the_whole_pointer(tmp_path, check):
    # the low 32 bits of 0x200000000 are 0: not a null pointer
    proc = _cc(tmp_path, """\
#include <stdio.h>
#include <sys/mman.h>
static int get(int *p) { return *p; }
int main(void)
{
  int *p = mmap((void *)0x200000000ul, 4096, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  if (p == MAP_FAILED)
    return 77;
  *p = 7;
  printf("%d\\n", get(p));
  return 0;
}
""", "-ccompat", f"-fsanitize={check}")
    assert proc.returncode == 0 and proc.stderr == "", proc.stderr
    run = subprocess.run([str(tmp_path / "t")], capture_output=True, text=True)
    if run.returncode == 77:
        pytest.skip("the address is taken")
    assert (run.returncode, run.stdout) == (0, "7\n")


def test_builtins_take_and_return_size_t(tmp_path):
    proc = _cc(tmp_path, """\
typedef __SIZE_TYPE__ size_t;
typedef void *mcpy(void *, const void *, size_t);
_Static_assert(sizeof(__builtin_strlen("a")) == sizeof(size_t), "strlen");
_Static_assert(__builtin_types_compatible_p(__typeof__(__builtin_memcpy), mcpy), "memcpy");
""", "-ccompat", "-c")
    assert proc.returncode == 0, proc.stderr


def test_implicit_conversion_is_reported_once(tmp_path):
    proc = _cc(tmp_path, "int *p; int i;\nvoid f(void)\n{\n  p = i;\n  i = p;\n}\n", "-ccompat", "-c")
    assert [line.split(": ", 1)[1] for line in proc.stderr.splitlines()] == [
        "warning: assignment makes pointer from integer without a cast",
        "warning: assignment makes integer from pointer without a cast",
    ]


def test_bswap_in_a_static_initializer_is_an_error(tmp_path):
    """its helper call was emitted with no function to emit it into"""
    proc = _cc(tmp_path, "int g;\nstatic unsigned x = __builtin_bswap32((unsigned)g);\n", "-ccompat", "-c")
    assert proc.returncode == 1 and "initializer element is not constant" in proc.stderr, proc.stderr


@pytest.mark.parametrize("opt", ["-O0", "-O2"])
def test_parameter_bound_has_64_bits(tmp_path, opt):
    """d[n]'s n and where d pointed are kept in 8-byte locals"""
    proc = _cc(tmp_path, """\
__attribute__((noinline)) int get(__SIZE_TYPE__ n, char d[n], __SIZE_TYPE__ i) { return d[i]; }
int main(void)
{
  char a[2] = {3, 4};
  char *volatile p = a;
  volatile __SIZE_TYPE__ n = ((__SIZE_TYPE__)1 << 32) + 1;
  return get(n, p, 1) - 4;
}
""", "-ccompat", "-fsanitize=bounds", opt)
    assert proc.returncode == 0, proc.stderr
    assert subprocess.run([str(tmp_path / "t")]).returncode == 0
