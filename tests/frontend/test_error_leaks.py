"""An error must not leak what the frames it leaves had allocated.

An error is a longjmp, to a recovery point or out of the compile, past every
free of the code it was raised in.  LeakSanitizer sees what was lost, so these
tests say something only with an --enable-asan compiler (as in CI).
"""

import os
import subprocess

import pytest

from test_recover_do_while_tail import tcc  # noqa: F401

CASES = {
    # the resumed body is past the switch the error was in when the last one comes
    "switch_resumed": (["-fmax-errors=2"], """int f(int x)
{
  switch (x) {
  case 0:
    bad1;
  }
  bad2;
  return 0;
}
"""),
    "switch_resumed_twice": ([], """int f(int x)
{
  switch (x) {
  case 0:
    bad1;
  }
  bad2;
  switch (x) { case 1: bad3; }
  return bad4;
}
"""),
    "generic_later_association": ([], """int f(int x)
{
  return _Generic(x, int: (x + 1), struct nope *: 2, bad *: 3, int: 4);
}
int g(int x) { return _Generic(x, default: 1, int: 2, default: 3); }
"""),
    "chk_argument": ([], """typedef __SIZE_TYPE__ size_t;
char b[8];
void f(void) { __builtin___memcpy_chk(b, bad, 4, 8); }
void g(void) { __builtin___sprintf_chk(b, 0, 8, "%d", bad); }
void h(void) { __builtin___memset_chk(b, 0, 4 5); }
"""),
    # the folding of f(1) gives up inside the builtin's arguments
    "chk_argument_speculative": ([], """typedef __SIZE_TYPE__ size_t;
char b[8];
static inline int f(int x) { return __builtin___memcpy_chk(b, x++, 4, 8) != 0; }
int g(void) { return f(1) + bad; }
"""),
    "struct_ends_the_file": ([], "int f(void) { struct a { int x; struct b { int y; struct c { int z;"),
    "asm_text": ([], """int f(int x)
{
  for (int i = 0; i < x; i++)
    if (i & 1)
      __asm__("nosuchinsn r0");
  return x * 3 + x;
}
"""),
    "yasc_method": ([], """#pragma yasc
struct a { int x; int get(struct a view *s) { return s->x; } int get(struct a view *s) { return 1; } };
struct { int x; int get(int y) { return y; } } u;
struct b { int x; int get(int y) { return y;
"""),
    "yasc_export": ([], """#pragma yasc
module m;
export {
int f(int x) { return x; }
int g(int x
"""),
    "yasc_import_missing": ([], """#pragma yasc
import nosuch;
import nosuch2;
int f(void) { return 0; }
"""),
}


@pytest.mark.parametrize("opt", ["-O0", "-O1", "-O2"])
@pytest.mark.parametrize("name", sorted(CASES))
def test_error_frees(tcc, tmp_path, name, opt):  # noqa: F811
    flags, text = CASES[name]
    (tmp_path / "t.c").write_text(text)
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1", LSAN_OPTIONS="detect_leaks=1")
    r = subprocess.run([str(tcc), "-mcpu=cortex-m33", "-mthumb", opt, *flags, "-c", "t.c", "-o", "t.o"],
                       cwd=tmp_path, env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode == 1 and "error:" in r.stderr, r.stderr
    assert "Sanitizer" not in r.stderr, r.stderr
