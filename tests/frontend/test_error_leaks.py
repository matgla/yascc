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
    # the error is read with the token after the body, while the body is saved
    "pp_if_after_body": ([], """void f(void) {
}
#if 1 != 0 (1)
#endif
"""),
    "yasc_const_string": ([], """#pragma yasc
constexpr char *S = bad;
constexpr char *T = "a" bad;
constexpr char U[] = "a" 5;
"""),
    "yasc_const_pointer": ([], """#pragma yasc
constexpr int *P = (int *)bad;
constexpr int *Q = (int *)(1 + ;
"""),
    "yasc_auto": ([], """#pragma yasc
auto a = bad;
int f(void) { auto b = bad + 1; auto c = (1 + ; return b; }
"""),
    "yasc_struct_members": ([], """#pragma yasc
struct s { int a : 3; int b : bad; int c : 40; };
struct t { unsigned x : 3; int y[bad]; int z : 2
"""),
    "vla_parameter": ([], """int f(int n, int a[n + bad]) { return a[0]; }
int g(int n, int a[n][n + ]) { return 0; }
"""),
    "vla_parameter_long": ([], """int f(int n, int a[n + 1 + 2 + 3 + 4 + 5 + 6 + 7 + 8 + bad * 9 + n) { return a[0]; }
"""),
    "yasc_module_name": ([], """#pragma yasc
module a.b.;
int f(void) { return 0; }
"""),
    "yasc_import_name": ([], """#pragma yasc
import a.b.;
import a as ;
import { x, } from ;
"""),
    "yasc_pragma_import": ([], """#pragma yasc
#pragma yasc import a.
int x;
#pragma yasc import nosuch
"""),
    "yasc_alias_call": ([], """#pragma yasc
constexpr int sq(int x) { return x * x; }
int f(void) { return sq(1, 2) + sq(1; }
int g(void) { return sq("""),
    "yasc_constexpr_function": ([], """#pragma yasc
constexpr int sq(int x) { return x * ; }
constexpr int s2(int x) { int y = 1; return bad; }
constexpr int s3(int x) { return (x"""),
    "yasc_member_alias": ([], """#pragma yasc
struct s { int a; alias b = nosuch; alias c = a.; };
struct t { int a; alias int b = ; };
"""),
    "yasc_const_redefined": ([], """#pragma yasc
#define A 3
constexpr int A = 4;
#define B (1 + 2)
constexpr int B = 1 + 3;
"""),
    "yasc_export_import": ([], """#pragma yasc
module m;
export import nosuch;
export { int f(void) { return bad; } }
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
