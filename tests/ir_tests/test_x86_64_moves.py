"""x86_64 code without needless register copies.

A mask of a narrowed 64-bit value is one movzx, and a store, a stack argument,
a comparison and a division use the register their operand is in.  The programs
are checked against gcc's output.  Runs only with --target=x86_64.
"""
import re
import shutil
import subprocess

import pytest

from tcc_target import IS_X86_64, TARGET_COMPILER, TARGET_RUNTIME, X86_64_FLAGS

LEVELS = ["-O0", "-O1", "-O2", "-Os"]

pytestmark = pytest.mark.skipif(not IS_X86_64 or not shutil.which("gcc"), reason="x86_64 target and a host gcc only")

# Masks of every kind of operand, with the upper half of the source set.
MASKS = ["0xff", "0xffff", "0x7f", "0x7fffffff", "0xffffffff", "0x80000000", "0xfff0", "0", "1", "-2", "-256"]


def mask_program():
    funcs, calls = [], []
    for n, k in enumerate(MASKS):
        for t, (src, mid) in enumerate([("unsigned long", "int"), ("long", "unsigned"), ("long", "int"), ("long", "signed char"),
                                        ("unsigned long", "unsigned short"), ("unsigned", "int")]):
            f = f"m{n}_{t}"
            funcs.append(f"NI unsigned long {f}({src} x, int s) {{ unsigned long r = (unsigned)(({mid})(x >> 8) & {k});\n"
                         f"  unsigned long q = (unsigned)(({mid})x & {k}); unsigned long w = ({mid})(x >> s) & {k};\n"
                         f"  return r * 3 + q * 5 + w + tab[(unsigned char)(x >> 16)] + (x ^ r); }}")
            calls.append(f"h = h * 31 + {f}(v[i], i);")
    return ("#include <stdio.h>\n#define NI __attribute__((noinline))\nunsigned long tab[256];\n" + "\n".join(funcs) +
            "\nint main(void) { static const unsigned long v[] = {0, ~0ul, 0x123456789abcdef0ul, 0x80000000ul, 0xffffffff00000000ul,"
            " 0x7fff80ff80ul, 0xfedcba9876543210ul};\n  for (int i = 0; i < 256; i++) tab[i] = i * 0x100000001ul;\n"
            "  for (int i = 0; i < 7; i++) { unsigned long h = 0;\n" + "\n".join(calls) +
            '\n  printf("%lx\\n", h); } return 0; }\n')


# Divisions, shifts, stores, comparisons and stack arguments with enough live
# values that the operands are in rax, rcx, rdx and in spill slots too.
OPERANDS = r"""
#include <stdio.h>
#include <string.h>
#define NI __attribute__((noinline))
struct s { signed char c; unsigned char u; short h; int i; long l; float f; void *p; };
NI long many(long a, int b, long c, int d, long e, int f, int g, long h, signed char i, unsigned short j, void *k)
{ return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6 + g * 7 + h * 8 + i * 9 + j * 10 + (k != 0); }
#define DIV(T, N) NI long N(T a, T b, T c, T d, T e, T f) { \
  T q = a / b, r = a % b, x = c / d, y = c % d, z = e / f, w = e % f; \
  T m = q / (r | 1), n = (x + 7) % (y | 1), o = z / (w | 1), p = q % (x | 1); \
  T t = (a + q) / (b | 1) + (c ^ r) % (d | 1); \
  return (long)(q + 2 * r + 3 * x + 5 * y + 7 * z + 11 * w + 13 * m + 17 * n + 19 * o + 23 * p + t); }
DIV(int, di) DIV(unsigned, du) DIV(long, dl) DIV(unsigned long, dul) DIV(short, ds) DIV(unsigned char, duc)
NI void put(struct s *s, long l, int i, unsigned char u, void **pp, char *out)
{ s->c = l; s->u = i; s->h = l >> 8; s->i = l; s->l = i; s->p = *pp; out[0] = u; out[1] = l; *(short *)(out + 2) = u; *(int *)(out + 4) = u; }
NI long sh(long a, int b, unsigned char c, long d, int e, int f)
{ return (a << (b & 63)) ^ (a >> (c & 63)) ^ ((unsigned long)d >> (e & 63)) ^ (b << (f & 31)) ^ ((unsigned)b >> (c & 31)) ^ (1L << (d & 63)); }
NI int cmps(const long *p, const int *q, const signed char *r, long a, int b)
{ int n = 0; n += a < *p; n = n * 2 + (b < *q); n = n * 2 + (b == *r); n = n * 2 + ((unsigned)b > (unsigned)*q);
  n = n * 2 + (a >= *q); n = n * 2 + (b <= *p); n = n * 2 + ((unsigned long)a <= (unsigned long)*p); return n; }
NI long spill(const int *p, int n)
{ long a = p[0], b = p[1], c = p[2], d = p[3], e = p[4], f = p[5], g = p[6], h = p[7], i = a * b, j = c * d, k = e * f, l = g * h, s = 0;
  for (int x = 1; x <= n; x++) { s += many(a, b, c, d, e, f, g, h, i, j, &s); a += b / x; b = c % (x + 1); c ^= d << x; d -= e; e = f / (g | 1);
    f += (int)h % (x + 2); g = i < s; h += j > l ? k : -k; i -= a; j += b; k ^= c; l += (signed char)d; }
  return s + a + b + c + d + e + f + g + h + i + j + k + l; }
NI long frame(int n) { char b[64]; memset(b, n, 64); char *p = b + n; long *q = (long *)b; return p[1] + q[3] + (p - b) + b[63]; }
int main(void)
{
  static const long v[] = {7, -3, 123456789012345, -98765432101, 65537, 255, -128, 1};
  static const int p[8] = {3, -1, 400, 1, -5, 9, 2, 60000};
  for (int i = 0; i < 8; i++) {
    const long a = v[i], b = v[(i + 1) & 7], c = v[(i + 3) & 7], d = v[(i + 4) & 7];
    struct s s; char out[8]; void *pp = 0;
    memset(&s, 0, sizeof s);
    put(&s, a, (int)b, (unsigned char)c, &pp, out);
    printf("%ld %ld %ld %ld %ld %ld\n", di(a | 1, b | 1, c, d | 1, a, b | 1), du(a, b | 1, c, d | 1, b, a | 1), dl(a, b, c, d, b, a),
           dul(a, b, c, d, b, a), ds(a, 7, c, 5, b, 3), duc(a, 7, c, 5, b, 3));
    printf("%d %d %d %d %ld %d %d %d %d\n", s.c, s.u, s.h, s.i, s.l, out[0], out[1], out[2], out[5]);
    printf("%lx %d %ld %ld\n", sh(a, (int)b, (unsigned char)c, d, i, i + 3), cmps(&v[i ^ 1], &p[i], (const signed char *)&v[i], a, (int)b), spill(p, i), frame(i));
  }
  return 0;
}
"""


def _run(cmd, cwd):
    r = subprocess.run(list(map(str, cmd)), cwd=cwd, capture_output=True, text=True, timeout=120)
    assert r.returncode == 0, f"{' '.join(map(str, cmd))}\n{r.returncode}\n{r.stdout}{r.stderr}"
    return r.stdout


def _object(tmp_path, text, *flags):
    (tmp_path / "t.c").write_text(text)
    _run([TARGET_COMPILER, *X86_64_FLAGS, "-ccompat", "-w", "-fwrapv", *flags, "-c", "t.c", "-o", "t.o"], tmp_path)


@pytest.mark.parametrize("opt", LEVELS)
@pytest.mark.parametrize("program", ["masks", "operands"])
def test_same_as_gcc(tmp_path, program, opt):
    text = mask_program() if program == "masks" else OPERANDS
    _object(tmp_path, text, opt)
    _run(["gcc", "t.o", TARGET_RUNTIME, "-o", "t"], tmp_path)
    _run(["gcc", "-w", "-fwrapv", "-O1", "t.c", "-o", "g"], tmp_path)
    assert _run(["./t"], tmp_path) == _run(["./g"], tmp_path)


def _insns(tmp_path, text):
    _object(tmp_path, text, "-O2")
    dump = _run(["objdump", "-d", "-Mintel", "--no-show-raw-insn", "t.o"], tmp_path)
    return [re.sub(r"\s+", " ", m).strip() for m in re.findall(r"^\s+[0-9a-f]+:\t(.*)$", dump, re.M)]


def _scratch_copies(insns):
    return [i for i in insns if re.fullmatch(r"mov r1[01]d?,r\w+|mov r1[01]d?,e\w+", i)]


def test_mask_of_a_narrowed_value(tmp_path):
    insns = _insns(tmp_path, "extern unsigned long T[256];\n"
                   "unsigned long f(unsigned long x) { return T[(unsigned char)(x >> 8)]; }")
    assert sum(i.startswith("movzx") for i in insns) == 1
    # the parameter's home and the shift's, no copy after the shift
    shift = next(k for k, i in enumerate(insns) if i.startswith("shr"))
    assert not [i for i in insns[shift:] if re.fullmatch(r"mov (r|e)\w+,(r|e)\w+", i)], insns


@pytest.mark.parametrize("text", [
    "void f(char *p, int v, long *q, long w) { *p = v + 3; *q = w * 5; }",
    "void g(long, long, long, long, long, long, long, int); void f(long a, int b) { g(1, 2, 3, 4, 5, 6, a + 9, b + 7); }",
    "int f(const long *p, long a) { return a * 3 < *p; }",
    "int f(int a, int b, int c, int d) { return a * 3 / (c + 5); }",
], ids=["store", "stack argument", "compare", "divide"])
def test_operand_in_its_register(tmp_path, text):
    insns = _insns(tmp_path, text)
    assert not _scratch_copies(insns), insns
