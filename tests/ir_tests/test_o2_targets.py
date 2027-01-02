"""What the open -O2 tasks (docs/tasks/o2-*.md) have to change in the generated code.

A target is a small program and a check of its disassembly.  Until its task is done the check fails, so it is a *strict* xfail:
the suite is green today, and the day the code gets better the test reports XPASS(strict) and the marker has to go.

A check alone can be wrong in two ways, and each has its own test here:
  - it asks for something nobody can reach: test_gcc_reaches_target runs the same check on arm-none-eabi-gcc's code;
  - it is failing for another reason than the one it names (a compile error, a renamed function): the xfail accepts only
    NotReached, which the checks raise; everything else is a real failure.

These tests say nothing about correct results.  o2_*.c in test_qemu.py do that, and test_o2_mutants.py shows that they notice
the mistakes each task can make.
"""

import re
import shutil
import subprocess
from collections import namedtuple

import pytest

from test_codegen_asm import OBJDUMP, ROOT, TCC

GCC = "arm-none-eabi-gcc"
ARCH = ["-mcpu=cortex-m33", "-mthumb", "-mfloat-abi=soft", "-nostdlib", "-c"]
YASC_FLAGS = ["-fno-pic", "-mno-sb-relative-got", "-fno-module-local-calls"]

Insn = namedtuple("Insn", "addr mnem ops")


class NotReached(AssertionError):
    """The code is not what the task wants yet."""


def want(cond, what, func):
    if not cond:
        raise NotReached(what + "\n" + "\n".join(f"{i.addr:4x}: {i.mnem} {i.ops}" for i in func))


# ---- reading the code ----

COND = r"(?:eq|ne|lt|gt|le|ge|cc|cs|hi|ls|mi|pl|vs|vc)"


def target(i):
    """Address a direct branch inside f goes to, else None (a call, a tail call)."""
    if not re.fullmatch(rf"b{COND}?(\.[nw])?|cbn?z", i.mnem):
        return None
    m = re.search(r"([0-9a-f]+) <f[+>]", i.ops)
    return int(m.group(1), 16) if m else None


def is_cond(i):
    return bool(re.fullmatch(rf"b{COND}(\.[nw])?|cbn?z", i.mnem))


def has(func, rx):
    return any(re.search(rx, f"{i.mnem} {i.ops}") for i in func)


def size(func):
    """Bytes from the first instruction to the last one, tables and pools in between included."""
    return func[-1].addr - func[0].addr + (4 if func[-1].mnem.endswith(".w") or func[-1].mnem == ".word" else 2)


def loops(func):
    """Bodies of the loops: from the target of each backward branch to the branch."""
    return [[j for j in func if target(i) <= j.addr <= i.addr] for i in func if (target(i) or i.addr + 1) <= i.addr]


def table_jump(func):
    """A jump through a table: tbb/tbh, or a bx / ldr pc / add pc that is not a return."""
    return has(func, r"^tb[bh] ") or has(func, r"^bx (?!lr)") or has(func, r"^(ldr|mov|add)(\.w)? pc,")


def no_push(func):
    want(not has(func, r"^(push|stmdb)"), "a register is saved", func)


# ---- the checks ----

def dispatch_without_push(f):
    want(table_jump(f), "no table jump", f)
    no_push(f)


def returns_from_table(f):
    want(not table_jump(f) and has(f, r"^ldr"), "not a load from a table", f)
    want(len(f) <= 12, "more than 12 instructions", f)


def rodata_at_most(n):
    def check(f, obj):
        want(has(f, r"^ldr"), "no load from a table", f)
        out = subprocess.run([OBJDUMP, "-h", str(obj)], stdout=subprocess.PIPE, text=True, check=True).stdout
        got = sum(int(m, 16) for m in re.findall(r"^\s*\d+ \.(?:rodata|data\.rel\.ro)\S*\s+([0-9a-f]+)", out, re.M))
        want(0 < got <= n, f"{got} bytes of tables, want 1 to {n}", f)
    check.needs_obj = True
    return check


def byte_table(f):
    want(has(f, r"^tb[bh] "), "no tbb/tbh", f)


def jumps_through_table(f):
    want(table_jump(f), "no table jump", f)


def at_most_bytes(n):
    def check(f):
        want(size(f) <= n, f"{size(f)} bytes, want at most {n}", f)
    return check


def returns_in_place(f):
    rets = [i.addr for i in f if re.match(r"^(bx lr|(pop|ldmia)\b.*pc)", f"{i.mnem} {i.ops}")]
    want(rets and not any(i.mnem.startswith("b.") and target(i) in rets for i in f), "a branch to a return", f)


def at_most_insns(n):
    def check(f):
        want(len(f) <= n, f"{len(f)} instructions, want at most {n}", f)
        no_push(f)
    return check


def no_divide(f):
    want(not has(f, r"^[su]div"), "divides", f)


def saturates(f):
    want(has(f, r"^[us]sat"), "no usat/ssat", f)


def branch_free(f):
    want(not any(target(i) is not None for i in f), "has a branch", f)


def no_constant_in_loop(f):
    for body in loops(f):
        want(not has(body, r"^movs?(\.w)? \w+, #"), "a constant is loaded in every turn", f)


def abort_last(f):
    calls = [k for k, i in enumerate(f) if re.match(r"^bl(\.w)?$", i.mnem) and "abort" in i.ops]
    want(len(calls) == 1, "not one abort call", f)
    want(all(i.mnem in ("nop", ".word", ".short") for i in f[calls[0] + 1:]), "code after the abort call", f)
    want(not any(target(i) is not None and target(i) < i.addr for i in f), "a check branches backwards", f)


def no_frame(f):
    want(not has(f, r"^sub(w|\.w)? sp"), "allocates a frame", f)


def bottom_tested(f):
    want(loops(f), "no loop", f)
    for body in loops(f):
        want(is_cond(body[-1]), "a loop ends in an unconditional branch", f)


def one_compare(f):
    want(sum(i.mnem.startswith("cmp") for i in f) <= 1, "more than one compare", f)
    branch_free(f)


def no_bool_in_loop(f):
    want(loops(f), "no loop", f)
    for body in loops(f):
        want(not has(body, r"^mov\w*(\.w)? \w+, #[01]\b"), "the predicate's 0/1 is built in the loop", f)


def no_pair_load(f):
    want(not has(f, r"^ldrd"), "loads both words", f)


# ---- the programs ----

# control: what gcc compiles to show that the check can be met: src itself, or the wanted code written out in C where gcc
# does not do it on its own.
T = namedtuple("T", "slug name src check control opts ext")


def t(slug, name, src, check, control=None, opts=("-O2",), ext="c"):
    return T(slug, name, src, check, control or src, opts, ext)


CALLS = "void f0(void),f1(void),f2(void),f3(void),f4(void),f5(void);\n"
SIX = "".join(f"case {k}: f{k}(); break; " for k in range(6))
RET = "case 0: return 3; case 1: return 9; case 2: return 4; case 3: return 17; case 4: return 21; case 5: return 2;"

TARGETS = [
    t("o2-switch-operand-reg", "stores",
      "volatile int v; void f(int x) { switch (x) { case 0: v = 3; break; case 1: v = v + 1; break; case 2: v = v * 5; break;"
      " case 3: v = v ^ 9; break; case 4: v = -v; break; case 5: v = ~v; break; } }", dispatch_without_push),
    t("o2-switch-return-data", "six", f"int f(int x) {{ switch (x) {{ {RET} }} return 0; }}", returns_from_table),
    # gcc keeps 4 bytes an entry as well; the control is the narrow table written by hand
    t("o2-switch-data-width", "bytes",
      "int f(int x) { int r = 0; switch (x) { " + " ".join(f"case {k}: r = {v}; break;" for k, v in enumerate((3, 9, 4, 17, 21, 2)))
      + " } return r; }", rodata_at_most(8),
      control="static const unsigned char t[] = {3, 9, 4, 17, 21, 2}; int f(unsigned x) { return x > 5 ? 0 : t[x]; }"),
    t("o2-switch-data-width", "halves",
      "int f(int x) { int r = 0; switch (x) { " + " ".join(f"case {k}: r = {v}; break;" for k, v in enumerate((300, -9, 4, 1700, 21, 2)))
      + " } return r; }", rodata_at_most(12),
      control="static const short t[] = {300, -9, 4, 1700, 21, 2}; int f(unsigned x) { return x > 5 ? 0 : t[x]; }"),
    t("o2-switch-tbb", "calls", CALLS + f"void f(int x) {{ switch (x) {{ {SIX} }} }}", byte_table),
    t("o2-switch-admission", "ranges",
      CALLS + "int f(int x) { switch (x) { " + " ".join(f"case {10 * k} ... {10 * k + 9}: f{k}(); return {k + 1};" for k in range(6))
      + " } return 0; }", jumps_through_table),
    t("o2-switch-admission", "half_dense",
      "int g(int); void f(int x) { switch (x) { " + " ".join(f"case {k}: g({k + 1}); break;" for k in [*range(0, 60, 2), 59, 60])
      + " } }", at_most_bytes(400)),
    t("o2-switch-int64", "calls", CALLS + f"void f(long long x) {{ switch (x) {{ {SIX} }} }}", jumps_through_table),
    t("o2-switch-return-dup", "exprs",
      "int f(int x, int a, int b) { switch (x) { case 0: return a + b; case 1: return a - b; case 2: return a * b; case 3: return a ^ b;"
      " case 4: return a | b; case 5: return a & b; } return b; }", returns_in_place),

    t("o2-cmp64-scratch", "lt", "int f(long long a, long long b) { return a < b; }", at_most_insns(6)),
    t("o2-neg64", "neg", "long long f(long long a) { return -a; }", at_most_insns(3)),
    t("o2-mul64-moves", "mul", "long long f(long long a, long long b) { return a * b; }", at_most_insns(7)),

    t("o2-div-const", "sdiv10", "int f(int x) { return x / 10; }", no_divide),
    t("o2-div-const", "udiv10", "unsigned f(unsigned x) { return x / 10; }", no_divide),
    t("o2-div-const", "umod7", "unsigned f(unsigned x) { return x % 7; }", no_divide),
    t("o2-div-const", "sdiv8", "int f(int x) { return x / 8; }", no_divide),
    t("o2-div-const", "smod8", "int f(int x) { return x % 8; }", no_divide),
    t("o2-sat-clamp", "unsigned8", "int f(int a) { if (a > 255) a = 255; if (a < 0) a = 0; return a; }", saturates),
    t("o2-sat-clamp", "signed8", "int f(int a) { if (a > 127) a = 127; if (a < -128) a = -128; return a; }", saturates),
    t("o2-nested-select", "max3", "int f(int a, int b, int c) { return a > b ? (a > c ? a : c) : (b > c ? b : c); }", branch_free),
    t("o2-fill-loop", "zero", "void f(int *p, int n) { for (int i = 0; i < n; i++) p[i] = 0; }", no_constant_in_loop),

    t("o2-abort-tail-last", "checks",
      "void abort(void); int g(int); void f(void) { if (g(1)) abort(); if (g(2)) abort(); if (g(3)) abort(); g(4); }", abort_last),
    t("o2-unused-frame", "sign64",
      "int f(long long v, long long w) { if (v != 0 && (v < 0) != (w < 0)) return 1; return 0; }", no_frame),
    t("o2-unused-frame", "bsearch",
      "extern int data[128]; int f(int t) { int l = 0, r = 127, s = 0; while (l <= r) { int m = l + ((r - l) / 2); s++;"
      " if (data[m] == t) return m * 100 + s; if (data[m] < t) l = m + 1; else r = m - 1; } return -s; }", no_frame),

    t("o2-rotate-multi-carried", "sum_xor",
      "void f(int *p, int n, int *a, int *b) { int s = 0, t = 1; for (int i = 0; i < n; i++) { s += p[i]; t ^= p[i]; }"
      " *a = s; *b = t; }", bottom_tested),
    t("o2-rotate-with-call", "calls",
      "int g(int); int f(const int *a, unsigned n) { for (unsigned i = 0; i < n; ++i) if (g(a[i])) return 1; return 0; }", bottom_tested),
    t("o2-rotate-with-call", "two_exits",
      "typedef struct { const char *ptr; unsigned len; } W; int cmp(const char *, const char *, unsigned);"
      " int f(const W *a, unsigned n, const char *w, unsigned len) { for (unsigned i = 0; i < n; ++i)"
      " if (a[i].len == len && cmp(a[i].ptr, w, len) == 0) return 1; return 0; }", bottom_tested),

    t("o2-range-test", "value", "int f(int c) { return c >= 'a' && c <= 'z'; }", one_compare),
    t("o2-range-test", "branch", "int g(int); int f(int c) { if (c >= '0' && c <= '9') return g(c); return 0; }",
      lambda f: want(sum(i.mnem.startswith("cmp") for i in f) == 1, "not one compare", f)),
    t("o2-thread-inlined-bool", "ident",
      "static inline _Bool ident(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }\n"
      "int f(const char *p, int n) { int i = 0; while (i < n && ident(p[i])) i++; return i; }", no_bool_in_loop),
    t("o2-slice-half-load", "c_high_word",
      "unsigned f(const unsigned long long *p, unsigned i) { return (unsigned)(p[i] >> 32); }", no_pair_load),
    # the control is the same loop over a {ptr, len} struct
    t("o2-slice-half-load", "slice_len",
      "typedef []const char W; int f([]const W a, unsigned len) { for (unsigned i = 0; i < a.len; ++i) if (a[i].len == len) return 1;"
      " return 0; }", no_pair_load, ext="yc",
      control="typedef struct { const char *ptr; unsigned len; } W; int f(const W *a, unsigned n, unsigned len)"
      " { for (unsigned i = 0; i < n; ++i) if (a[i].len == len) return 1; return 0; }"),
]

# Slugs whose task is done: the marker is gone and the check holds from now on.
DONE = {
    "o2-abort-tail-last",
    "o2-cmp64-scratch",
    "o2-fill-loop",
    "o2-mul64-moves",
    "o2-neg64",
    "o2-nested-select",
    "o2-range-test",
    "o2-sat-clamp",
    "o2-slice-half-load",
    "o2-switch-admission",
    "o2-switch-data-width",
    "o2-switch-int64",
    "o2-switch-operand-reg",
    "o2-switch-return-data",
    "o2-switch-return-dup",
    "o2-switch-tbb",
    "o2-thread-inlined-bool",
    "o2-unused-frame",
}

CASES = [(c, o) for c in TARGETS for o in c.opts]


def case_id(c, o):
    return f"{c.slug}-{c.name}{o}"


def code(cmd, src, tmp_path):
    obj = tmp_path / "t.o"
    r = subprocess.run([*cmd, str(src), "-o", str(obj)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    if r.returncode:
        raise RuntimeError(f"{cmd} {src}:\n{r.stdout}")
    out = subprocess.run([OBJDUMP, "-d", "--no-show-raw-insn", str(obj)], stdout=subprocess.PIPE, text=True, check=True).stdout
    func, on = [], False
    for line in out.splitlines():
        if h := re.match(r"^[0-9a-f]+ <([^>]+)>:$", line):
            on = h.group(1) == "f"
        elif on and (m := re.match(r"^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$", line)):
            func.append(Insn(int(m.group(1), 16), m.group(2), m.group(3).split(" @")[0].strip()))
    while func and func[-1].mnem == "nop":
        func.pop()
    if not func:
        raise RuntimeError(f"no function f in {src}")
    return func, obj


def run_check(c, cmd, tmp_path, text, ext="c"):
    src = tmp_path / f"t.{ext}"
    src.write_text(text + "\n")
    func, obj = code(cmd, src, tmp_path)
    c.check(func, obj) if getattr(c.check, "needs_obj", False) else c.check(func)


def yasc_cmd(c, opt):
    return [str(TCC), *([] if c.ext == "yc" else ["-ccompat"]), *ARCH, *YASC_FLAGS, opt]


@pytest.mark.parametrize("c,opt", [
    pytest.param(c, o, id=case_id(c, o),
                 marks=[] if c.slug in DONE else pytest.mark.xfail(strict=True, raises=NotReached, reason=f"docs/tasks/{c.slug}.md"))
    for c, o in CASES])
def test_target(c, opt, tmp_path):
    run_check(c, yasc_cmd(c, opt), tmp_path, c.src, c.ext)


@pytest.mark.skipif(not shutil.which(GCC), reason=f"no {GCC}")
@pytest.mark.parametrize("c,opt", [pytest.param(c, o, id=case_id(c, o)) for c, o in CASES])
def test_gcc_reaches_target(c, opt, tmp_path):
    run_check(c, [GCC, *ARCH, opt], tmp_path, c.control)


def test_open_targets_have_a_task():
    """A finished task's file is deleted; its slug moves to DONE in the same commit, and the other way round."""
    tasks = {p.stem for p in (ROOT / "docs/tasks").glob("o2-*.md")}
    slugs = {c.slug for c in TARGETS}
    assert slugs - DONE == tasks & slugs, "open targets and docs/tasks/o2-*.md differ"
    assert not tasks - slugs, f"tasks with no target here: {sorted(tasks - slugs)}"


# ---- closed findings: these hold today ----

@pytest.mark.parametrize("opt", ["-O1", "-O2", "-Os"])
@pytest.mark.parametrize("body", [
    "static inline _Bool digit(char c) { return c >= '0' && c <= '9'; }\n"
    "int f(const char *p) { int n = 0; while (digit(p[n])) n++; return n; }",
    "static inline _Bool ident(char c) { return (c >= 'a' && c <= 'z') || c == '_'; }\n"
    "int f(const char *p, int n) { int i = 0; while (i < n && ident(p[i])) i++; return i; }",
], ids=["digit", "ident"])
def test_no_uxtb_after_ldrb_of_inlined_char_param(body, opt, tmp_path):
    """ldrb has extended the byte; the char parameter it passes through needs no second uxtb (yasvi, 2026-12-02)."""
    src = tmp_path / "t.c"
    src.write_text(body + "\n")
    func, _ = code([str(TCC), "-ccompat", "-funsigned-char", *ARCH, *YASC_FLAGS, opt], src, tmp_path)
    assert has(func, r"^ldrb"), func
    assert not has(func, r"^uxtb"), func
