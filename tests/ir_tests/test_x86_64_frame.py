"""x86_64 frames addressed from rsp (-O1 and up), with rbp an ordinary register.

The programs are checked against gcc's output, the unwind table with glibc's
backtrace() and gdb.  Runs only with --target=x86_64.
"""
import re
import shutil
import subprocess

import pytest

from tcc_target import IS_X86_64, TARGET_COMPILER, TARGET_RUNTIME, X86_64_FLAGS

LEVELS = ["-O0", "-O1", "-O2", "-Os"]

pytestmark = pytest.mark.skipif(not IS_X86_64 or not shutil.which("gcc"), reason="x86_64 target and a host gcc only")

# Every sequence that moves rsp or reads [rsp + n] while the frame has spilled
# values: shifts and divisions, stack arguments, indirect calls, x87, a large
# frame, a VLA, alloca, a struct argument; and rbp kept across all of them.
PRESSURE = r"""
#include <stdio.h>
#include <string.h>
#define NI __attribute__((noinline))
typedef long (*fn9)(long, long, long, long, long, long, long, long, double);
NI long nine(long a, long b, long c, long d, long e, long f, long g, long h, double x)
{ return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h + (long)x; }
NI long regs(const int *p, int n, fn9 f, unsigned k)
{
  long a = p[0], b = p[1], c = p[2], d = p[3], e = p[4], g = p[5], h = p[6], i = p[7], s = 0;
  for (int j = 0; j < n; j++) {
    a += b << (k & 31); b ^= c >> (j & 7); c += d / (j + 1); d -= e % (k + 1); e += g; g += h * j; h ^= i; i += a;
    s += f(a, b, c, d, e, g, h, i, j * 0.5);
    s -= (unsigned)a / (k + 3) + (unsigned long)b % (k + 5);
  }
  return s + a + b + c + d + e + g + h + i;
}
NI long big(int n) { int v[2000]; for (int i = 0; i < 2000; i++) v[i] = i * n; long s = 0;
  for (int i = 0; i < 2000; i += 7) s += v[i] + nine(i, n, s, 1, 2, 3, 4, 5, 6); return s; }
NI long double x87(long double a, double b, long n) { for (int i = 0; i < n; i++) a = a * b + n / (i + 1); return a; }
NI long vla(int n) { char b[n]; memset(b, n, n); return b[n - 1] + regs((const int[]){1, 2, 3, 4, 5, 6, 7, 8}, 3, nine, n); }
NI long dyn(int n) { char *b = __builtin_alloca(n); memset(b, n, n); return b[n / 2] + nine(1, 2, 3, 4, 5, 6, 7, n, 9); }
struct big { long x[7]; };
NI struct big ret(struct big b, int k) { for (int i = 0; i < 7; i++) b.x[i] = b.x[i] * k + b.x[(i + k) % 7] / (k + 1); return b; }
NI double dbl(const double *p, int n) { double a = p[0], b = p[1], c = p[2], s = 0;
  for (int i = 0; i < n; i++) { s += a * b + c; a = b / c; b = c + nine(i, 1, 2, 3, 4, 5, 6, 7, s); c = a - i; } return s; }
NI int leaf(int a, int b) { return a % b + (a << (b & 7)); }
NI int fact(int n) { return n < 2 ? 1 : n * fact(n - 1); }
int main(void)
{
  const int p[8] = {3, -1, 4, 1, -5, 9, 2, 6};
  const double q[3] = {1.5, 2.25, -3};
  struct big b = {{1, 2, 3, 4, 5, 6, 7}};
  b = ret(b, 3);
  printf("%ld %ld %.10Lg %ld %ld %ld %ld\n", regs(p, 9, nine, 5), big(3), x87(1.25L, 1.5, 7), vla(40), dyn(33), b.x[0], b.x[6]);
  printf("%.10g %d %d\n", dbl(q, 6), leaf(100, 7), fact(9));
  return 0;
}
"""

UNWIND = r"""
#include <execinfo.h>
#include <string.h>
#define NI __attribute__((noinline))
int sink;
NI void stop(void) { void *p[32]; int n = backtrace(p, 32); backtrace_symbols_fd(p, n, 1); sink = n; }
NI long stack_args(long a, long b, long c, long d, long e, long f, long g, long h)
{ stop(); return a + b + c + d + e + f + g * h; }
NI int pressure(const int *p, int n)
{
  int a = p[0], b = p[1], c = p[2], d = p[3], e = p[4], f = p[5], s = 0;
  for (int i = 0; i < n; i++) {
    s += stack_args(a, b, c, d, e, f, p[i], i);
    a += b; b ^= c; c += d; d -= e; e += f; f += i;
  }
  return s + a + b + c + d + e + f;
}
struct big { long x[5]; };
NI long by_struct(struct big b, const int *p) { return b.x[0] + pressure(p, 1); }
NI int vla(int count, const int *p)
{ char b[count]; memset(b, 1, count); struct big q = {{1, 2, 3, 4, 5}}; int r = by_struct(q, p); return b[count - 1] + r + p[2]; }
int main(void) { const int p[6] = {1, 2, 3, 4, 5, 6}; return vla(33, p) == 0; }
"""


def _run(cmd, cwd):
    r = subprocess.run(list(map(str, cmd)), cwd=cwd, capture_output=True, text=True, timeout=120)
    assert r.returncode == 0, f"{' '.join(map(str, cmd))}\n{r.returncode}\n{r.stdout}{r.stderr}"
    return r.stdout


def _build(tmp_path, text, *flags):
    (tmp_path / "t.c").write_text(text)
    _run([TARGET_COMPILER, *X86_64_FLAGS, "-ccompat", "-w", *flags, "-c", "t.c", "-o", "t.o"], tmp_path)
    _run(["gcc", "-rdynamic", "t.o", TARGET_RUNTIME, "-o", "t"], tmp_path)


@pytest.mark.parametrize("flags", [[lv] for lv in LEVELS] + [["-O2", "-fno-omit-frame-pointer"], ["-O2", "-g"]], ids=" ".join)
def test_frames_from_rsp(tmp_path, flags):
    _build(tmp_path, PRESSURE, *flags)
    (tmp_path / "g").mkdir()
    (tmp_path / "g/t.c").write_text(PRESSURE)
    _run(["gcc", "-w", "-O1", "g/t.c", "-o", "g/t"], tmp_path)
    assert _run(["./t"], tmp_path) == _run(["g/t"], tmp_path)


@pytest.mark.parametrize("opt", LEVELS)
def test_backtrace_unwinds(tmp_path, opt):
    _build(tmp_path, UNWIND, opt)
    names = re.findall(r"\((\w+)\+", _run(["./t"], tmp_path))
    assert names[:6] == ["stop", "stack_args", "pressure", "by_struct", "vla", "main"]


@pytest.mark.skipif(not shutil.which("gdb"), reason="no gdb")
@pytest.mark.parametrize("opt", ["-O0", "-O2"])
def test_gdb_backtrace(tmp_path, opt):
    _build(tmp_path, UNWIND, opt, "-g")
    out = _run(["gdb", "-q", "-nx", "-batch", "-iex", "set debuginfod enabled off", "-ex", "break stop", "-ex", "run",
                "-ex", "bt", "-ex", "frame 4", "-ex", "print p[1] + p[5]", "-ex", "finish", "./t"], tmp_path)
    assert re.findall(r"^#\d+ .*?(\w+) \(", out, re.M)[:6] == ["stop", "stack_args", "pressure", "by_struct", "vla", "main"]
    # vla keeps p in a callee-saved register that the frames below it reuse
    assert "$1 = 8" in out


def test_rbp_is_a_register(tmp_path):
    def dis(*flags):
        _build(tmp_path, PRESSURE, *flags)
        return re.split(r"\n\n", _run(["objdump", "-d", "--no-show-raw-insn", "t.o"], tmp_path))

    def body(funcs, name):
        return next(f for f in funcs if f"<{name}>:" in f)
    fast, kept = dis("-O2"), dis("-O2", "-fno-omit-frame-pointer")
    for name in ("regs", "big", "dbl", "leaf", "fact"):
        assert "%rsp,%rbp" not in body(fast, name)
        assert "%rsp,%rbp" in body(kept, name)
    assert "%rsp" not in body(fast, "leaf").split("idiv")[0].split("push")[0]
    for name in ("vla", "dyn", "x87"):
        assert "%rsp,%rbp" in body(fast, name)
