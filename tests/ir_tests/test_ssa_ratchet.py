"""The way to one SSA form per function (docs/plans/opt_single_ssa.md), measured: numbers here only go down.

A step that gets better than a limit fails too, and says so: lower the limit in the same commit, so that no later one
gives it back.  A step that needs a limit raised has to say why in the plan."""
import re
import subprocess

import pytest

from cross_includes import INCLUDE_FLAGS
from test_codegen_asm import OBJDUMP, ROOT, TCC

SRC = ROOT / "tests/ir_tests"

# one function each: how often it is brought into SSA form at -O1 / -O2 / -Os
FUNCS = {
    "straight": "int f(int x) { return x * 3 + 1; }",
    "sum": "int f(int *a, int n) { int s = 0; for (int i = 0; i < n; i++) s += a[i]; return s; }",
    "hash": "unsigned f(unsigned n, unsigned k) { unsigned s = 0; for (unsigned i = 0; i < n; i++) s = s * 31 + (i ^ k); return s; }",
    "unroll1": "int f(int *a) { int s = 0; for (int i = 0; i < 4; i++) s += a[i] * i; return s; }",
    "unroll2": "int f(int *a) { int s = 0; for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) s += a[i * 3 + j] * (i + 1); return s; }",
    "unroll3": "int f(int *a) { int s = 0; for (int i = 0; i < 2; i++) for (int j = 0; j < 2; j++) for (int k = 0; k < 2; k++)"
               " s += a[i * 4 + j * 2 + k] * (i + 1); return s; }",
    "unroll_slots": "int f(int x) { int t[4], u[4], s = 0; for (int i = 0; i < 4; i++) t[i] = x + i;"
                    " for (int i = 0; i < 4; i++) { u[i] = 0; for (int j = 0; j <= i; j++) u[i] += t[j]; }"
                    " for (int i = 0; i < 4; i++) s = s * 3 + u[i]; return s; }",
}
LEVELS = ("-O1", "-O2", "-Os")
CONSTRUCTIONS = {"straight": (1, 1, 1), "sum": (1, 1, 1), "hash": (1, 1, 1), "unroll1": (1, 1, 1), "unroll2": (1, 1, 1), "unroll3": (1, 1, 1), "unroll_slots": (1, 1, 1)}

# passes on flat IR between the first SSA form and the last, as -dump-ir-passes=all names them (ZZ*: a group's marker)
FLAT_MIDDLE = set()

# instructions in the innermost loop at -O2, and jumps among them (one: the test is at the bottom, two: at the top, or an
# early exit)
LOOPS = {
    "hash": FUNCS["hash"],
    "sum": FUNCS["sum"],
    "strlen": "int f(const char *p) { int n = 0; while (p[n]) n++; return n; }",
    "count": "unsigned f(unsigned x) { unsigned n = 0; while (x) { n += x & 1; x >>= 1; } return n; }",
    "gcd": "unsigned f(unsigned a, unsigned b) { while (b) { unsigned t = a % b; a = b; b = t; } return a; }",
    "copy": "void f(int *d, const int *s, int n) { for (int i = 0; i < n; i++) d[i] = s[i] + 1; }",
    "fill": "void f(short *d, int n, int v) { for (int i = 0; i < n; i++) d[i] = v * 7 + 3; }",
    "invariant_load": "struct S { int k; }; int f(const struct S *s, int n) { int r = 0; for (int i = 0; i < n; i++) r = r * 5 + (s->k ^ i); return r; }",
    "global_bound": "int N; int f(int k) { int r = 0; for (int i = 0; i < N; i++) r = r * 7 + (i ^ k); return r; }",
    "matrix": "int f(int (*m)[8], int n) { int r = 0; for (int i = 0; i < n; i++) for (int j = 0; j < n; j++) r += m[i][j]; return r; }",
    "do_while": "int f(int n) { int r = 0; do r = r * 3 + n; while (--n > 0); return r; }",
    "early_exit": "int f(const int *a, int n, int w) { for (int i = 0; i < n; i++) if (a[i] == w) return i; return -1; }",
}
LOOP_LIMITS = {
    "hash": (6, 1), "sum": (4, 1), "strlen": (5, 1), "count": (5, 1), "gcd": (7, 1), "copy": (5, 1), "fill": (4, 1),
    "invariant_load": (6, 1), "global_bound": (6, 1), "matrix": (4, 1), "do_while": (6, 1), "early_exit": (8, 3)}


def compile_c(text, path, *flags):
    src = path / "t.c"
    src.write_text(text + "\n")
    r = subprocess.run([str(TCC), "-w", "-ccompat", *flags, "-c", str(src), "-o", str(path / "t.o")], capture_output=True, text=True,
                       timeout=60)
    assert r.returncode == 0, r.stderr
    return r.stdout


def dumped(text, path, level, passes="all"):
    """the passes of one compile in the order they ran"""
    out = compile_c(text, path, level, "-dump-ir-passes=" + passes)
    names = re.findall(r"^=== AFTER (\S+?)(?:: \S+)? ===$", out, re.M)
    if not names:
        pytest.skip("needs a compiler with CONFIG_TCC_DEBUG (it dumps the IR)")
    return names


def constructions(text, path, level):
    return dumped(text, path, level, "ssa_rename").count("ssa_rename")


JUMP = r"(b(eq|ne|cs|cc|mi|pl|hi|ls|ge|lt|gt|le)?|cbn?z)(\.[nw])?$"


def innermost_loop(path):
    """(instructions, jumps) of the shortest backward branch's range in t.o"""
    out = subprocess.run([OBJDUMP, "-d", "--no-show-raw-insn", str(path / "t.o")], capture_output=True, text=True, check=True).stdout
    code = [(int(a, 16), m, o) for a, m, o in re.findall(r"^\s*([0-9a-f]+):\s+(\S+)[ \t]*(.*)$", out, re.M)]
    best = None
    for addr, m, ops in code:
        t = re.search(r"\b([0-9a-f]+) <", ops)
        if not re.match(JUMP, m) or not t or int(t.group(1), 16) > addr:
            continue
        body = [x for x in code if int(t.group(1), 16) <= x[0] <= addr]
        if best is None or len(body) < len(best): best = body
    assert best, out
    return len(best), sum(bool(re.match(JUMP, m)) for _, m, _ in best)


def check(what, got, limit):
    assert got <= limit, "%s: %d, was %d" % (what, got, limit)
    assert got == limit, "%s: %d, better than the limit %d. Lower the limit." % (what, got, limit)


@pytest.mark.parametrize("level", LEVELS)
@pytest.mark.parametrize("name", sorted(FUNCS))
def test_constructions(name, level, tmp_path):
    check("SSA constructions of '%s' at %s" % (name, level), constructions(FUNCS[name], tmp_path, level),
          CONSTRUCTIONS[name][LEVELS.index(level)])


def test_flat_passes_in_the_middle(tmp_path):
    names = dumped(FUNCS["hash"], tmp_path, "-O2")
    first, last = names.index("ssa_rename"), len(names) - 1 - names[::-1].index("ssa_rename")
    middle = names[first:last]
    got = set(middle[middle.index("ssa:early") + 1:]) - {"ssa_promote"} if "ssa:early" in middle else set()
    assert not got - FLAT_MIDDLE, "new flat passes between the two SSA forms: %s" % sorted(got - FLAT_MIDDLE)
    assert not FLAT_MIDDLE - got, "gone from the middle, take them out of FLAT_MIDDLE: %s" % sorted(FLAT_MIDDLE - got)


@pytest.mark.parametrize("name", sorted(LOOPS))
def test_innermost_loop(name, tmp_path):
    compile_c(LOOPS[name], tmp_path, "-O2", "-mcpu=cortex-m33", "-mthumb", "-mfloat-abi=soft")
    n, jumps = innermost_loop(tmp_path)
    check("instructions in the loop of '%s'" % name, n, LOOP_LIMITS[name][0])
    check("jumps in the loop of '%s'" % name, jumps, LOOP_LIMITS[name][1])


# A test program per loop pass that changes when the pass is off.  Without one a rewrite of the pass is tested by nothing.
# A pass that is replaced takes its row along (the new pass's name); one that is deleted drops it.
FIRES = [
    ("ssa:rotate", "loop_shapes_entry.c", ()), ("ssa:licm", "loop_shapes_entry.c", ()),
    ("ssa:iv_strength_reduction", "374_postinc_sum.c", ()),
    ("ssa:loop_guard_elim", "loop_shapes_entry.c", ()),
    ("ssa:first_iter_exit", "344_first_iter_exit.c", ()),
    ("ssa:reroll", "350_reroll_ssa.c", ()), ("ssa:loop_const_sim", "225_fuzz_phi_simplify_barrel_shift_dangling_use.c", ()),
    ("ssa:early_unroll", "loop_shapes_entry.c", ()), ("ssa:loop_unroll_partial", "960_loop_unroll_partial.c", ("-funroll-loops",)),
]


def test_rotate_disabled_keeps_top_test(tmp_path, monkeypatch):
    loop_c = "unsigned f(unsigned n) { unsigned i = 0, s = 0; while (i < n) { s = s * 31 + i; i++; } return s; }"
    compile_c(loop_c, tmp_path, "-O2", "-mcpu=cortex-m33", "-mthumb", "-mfloat-abi=soft")
    _, jumps_on = innermost_loop(tmp_path)
    assert jumps_on == 1
    monkeypatch.setenv("TCC_DISABLE_PASS", "ssa:rotate")
    compile_c(loop_c, tmp_path, "-O2", "-mcpu=cortex-m33", "-mthumb", "-mfloat-abi=soft")
    _, jumps_off = innermost_loop(tmp_path)
    assert jumps_off == 2, f"expected top-tested loop (2 jumps/trip) with ssa:rotate disabled, got {jumps_off}"


def test_fallback_ssa_construction_paths(tmp_path, monkeypatch):
    # Computed goto and asm goto join the single-SSA path (1 construction at -O1/-O2/-Os).
    cgoto_c = (
        "int f(const int *ops, int n) { static const void *t[] = { &&L0, &&L1 }; int s = 0, i = 0;"
        " goto *t[ops[0] & 1]; L0: s += 3; if (++i < n) goto *t[ops[i] & 1]; return s;"
        " L1: s ^= 7; if (++i < n) goto *t[ops[i] & 1]; return s; }"
    )
    asmgoto_c = (
        'int f(int x) { __asm__ goto("cmp %0, #0\\n\\tbeq %l[zero]" : : "r"(x) : "cc" : zero);'
        " return x * 3 + 1; zero: return 0; }"
    )
    for lvl in LEVELS:
        assert constructions(cgoto_c, tmp_path, lvl) == 1
        assert constructions(asmgoto_c, tmp_path, lvl) == 1
    # -O0 with inline asm still builds SSA via regalloc's fallback path.
    asm_c = 'int f(int x) { int y; __asm__ volatile("mov %0, %1" : "=r"(y) : "r"(x)); return y + 1; }'
    assert constructions(asm_c, tmp_path, "-O0") == 1
    # Disabling ssa:early at -O2 still builds SSA once through tcc_ir_opt_run_ssa_stage's fallback.
    monkeypatch.setenv("TCC_DISABLE_PASS", "ssa:early")
    assert constructions(FUNCS["sum"], tmp_path, "-O2") == 1


@pytest.mark.parametrize("name,file,flags", FIRES, ids=[f[0] for f in FIRES])
def test_pass_is_exercised(name, file, flags, tmp_path, monkeypatch):
    def obj():
        subprocess.run([str(TCC), "-w", "-ccompat", *INCLUDE_FLAGS, "-O2", *flags, "-c", file, "-o", str(tmp_path / "t.o")], cwd=SRC, check=True,
                       capture_output=True, timeout=60)
        # objdump does not know R_ARM_YASOS_LOCAL_CALL (the link-time check on a call to a runtime helper such as
        # __aeabi_i2f): it warns and exits 1 with the whole disassembly written, as for the other codegen tests
        out = subprocess.run([OBJDUMP, "-d", str(tmp_path / "t.o")], capture_output=True, text=True).stdout
        assert "Disassembly of section" in out, "objdump printed no disassembly of %s" % file
        return out
    with_pass = obj()
    monkeypatch.setenv("TCC_DISABLE_PASS", name)
    assert obj() != with_pass, "%s changes nothing in %s any more" % (name, file)
