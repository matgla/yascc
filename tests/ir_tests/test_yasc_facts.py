"""-fyasc-facts (S4, docs/static_analysis_todo.md): the optimizer may assume
what checked yasc types say.  On by default at -O1+ in the safe default;
-fno-yasc-facts turns it off.

O1, a `view` parameter does not escape: a frame object whose address only
goes to memory accesses, constant offsets and such parameters is reached by
no later call (ssa:slot_const forwards its stores across them); a call it is
handed to may still write it unless the parameter points to const.  The
facts are taken only in the safe default (strict lifetimes), at -O1+.
A named scalar whose address only goes to such parameters (`int x;
get(&x);`) gets a register; its slot is used only around those calls.

The run test compiles yasc_facts_cases.c in the safe default with and
without the facts, links each with yasc_facts_main.c (regular C, the
callees) and runs both on QEMU: they must print the same as -O0.
"""

import os
import re
import subprocess
from pathlib import Path

import pytest

from qemu_run import CompileConfig, build_qemu_command, compile_testcase
from tcc_target import BINUTILS, IS_X86_64, TARGET_COMPILER

CURRENT_DIR = Path(__file__).parent
TCC = TARGET_COMPILER
MACHINE = "mps2-an505"

pytestmark = pytest.mark.skipif(not TCC.exists(), reason="needs the compiler")

QUIET = ["-Wno-missing-prototypes", "-Wno-cross-tu", "-Wno-tainted-format"]
OBJ_FLAGS = ["-nostdlib", "-fvisibility=hidden", "-mcpu=cortex-m33", "-mthumb", "-mfloat-abi=soft",
             "-ffunction-sections"]


def _cases_obj(tmp_path, opt, facts, name):
    (tmp_path / "objs").mkdir(exist_ok=True)  # the harness cleans its own output directory
    obj = tmp_path / "objs" / f"{name}.o"
    flags = [opt] + (["-fyasc-facts"] if facts else ["-fno-yasc-facts"])
    proc = subprocess.run([str(TCC), *QUIET, *OBJ_FLAGS, *flags, "-c", str(CURRENT_DIR / "yasc_facts_cases.c"), "-o",
                           str(obj)], capture_output=True, text=True, env=dict(os.environ, TCC_YF_STATS="1"))
    assert proc.returncode == 0, proc.stderr
    return obj, proc.stderr


# the groups of -fyasc-facts=<group>: the functions of yasc_facts_cases.c whose code each changes at -O2
GROUPS = {
    "no-escape": {"const_in_loop", "dead_after", "offset", "read_then_call", "scalar_ll", "scalar_loop", "scalar_out",
                  "scalar_path", "scalar_read", "scalar_twice", "two"},
    "fresh": {"fresh", "licm_fresh", "licm_fresh_handed", "licm_fresh_self"},
    "exclusive": {"licm_derived", "licm_field", "licm_handed", "licm_self", "restrict_array", "restrict_derived", "restrict_reload",
                  "fwd_field", "fwd_first", "fwd_index", "move_to", "move_from"},
    "dead-drop": {"drop_free", "drop_access_none"},
    "readable": {"early_loop", "early_first", "early_owned", "early_then", "early_else", "early_if_owned"},
    "owned-member": {"member_clear", "member_reload", "member_nested"},
}
# exclusive or owned-member lets LICM hoist the load, readable without a test of the trip count: each alone changes it
SHARED = {"case_licm_field", "case_member_clear"}


def _functions(tmp_path, name, *flags):
    """The code of each function of yasc_facts_cases.c at -O2, by name (-ffunction-sections), and the counters."""
    (tmp_path / "objs").mkdir(exist_ok=True)
    obj = tmp_path / "objs" / f"{name}.o"
    proc = subprocess.run([str(TCC), *QUIET, *OBJ_FLAGS, "-O2", *flags, "-c", str(CURRENT_DIR / "yasc_facts_cases.c"),
                           "-o", str(obj)], capture_output=True, text=True, env=dict(os.environ, TCC_YF_STATS="1"))
    assert proc.returncode == 0, proc.stderr
    dump = subprocess.run([f"{BINUTILS}objdump", "-dr", str(obj)], capture_output=True, text=True, check=True).stdout
    code = {}
    for part in dump.split("Disassembly of section ")[1:]:
        head, body = part.split("\n", 1)
        code[head.rstrip(":").removeprefix(".text.")] = body
    return code, proc.stderr


def _run(tmp_path, opt, facts):
    name = f"cases{opt[1:]}{'_f' if facts else ''}"
    obj, stats = _cases_obj(tmp_path, opt, facts, name)
    cfg = CompileConfig(extra_cflags="-O0", output_dir=tmp_path / name, output_suffix=name, extra_objs=[str(obj)])
    res = compile_testcase([CURRENT_DIR / "yasc_facts_main.c"], MACHINE, config=cfg)
    assert res.success, res.error
    proc = subprocess.run(build_qemu_command(MACHINE, res.elf_file), shell=True, capture_output=True, text=True,
                          timeout=60)
    return proc.stdout, stats


@pytest.mark.parametrize("opt", ["-O1", "-O2", "-Os"])
def test_same_output_with_facts(tmp_path, opt):
    want, _ = _run(tmp_path, "-O0", False)
    assert "said" in want, want
    plain, _ = _run(tmp_path, opt, False)
    facts, stats = _run(tmp_path, opt, True)
    assert plain == want
    assert facts == want
    # and the facts were used
    assert "yasc-facts: slot_const" in stats, stats


def test_licm_fresh_owned(tmp_path):
    """O2 in LICM: a load through a fresh `owned` result is hoisted over
    stores through other pointers and calls not handed it; not when a call
    may write it or the loop stores through it."""
    _, stats = _cases_obj(tmp_path, "-O2", True, "licm_fresh")
    assert "licm_field_ptr: 1 loads hoisted in 'case_licm_fresh'" in stats, stats
    assert "loads hoisted in 'case_licm_fresh_handed'" not in stats, stats
    assert "loads hoisted in 'case_licm_fresh_self'" not in stats, stats


def test_facts_change_code(tmp_path):
    a, _ = _cases_obj(tmp_path, "-O2", False, "plain")
    b, _ = _cases_obj(tmp_path, "-O2", True, "facts")
    assert a.read_bytes() != b.read_bytes()


def test_on_by_default(tmp_path):
    """The safe default at -O1+ takes the facts without being asked."""
    a, stats = _cases_obj(tmp_path, "-O2", True, "explicit")
    out = tmp_path / "objs" / "default.o"
    proc = subprocess.run([str(TCC), *QUIET, *OBJ_FLAGS, "-O2", "-c",
                           str(CURRENT_DIR / "yasc_facts_cases.c"), "-o", str(out)], capture_output=True, text=True,
                          env=dict(os.environ, TCC_YF_STATS="1"))
    assert proc.returncode == 0, proc.stderr
    assert "yasc-facts: slot_const" in proc.stderr, proc.stderr
    assert out.read_bytes() == a.read_bytes()


def test_off_without_the_flag_or_strict_mode(tmp_path):
    """-fno-yasc-facts, -O0, or -ccompat (no strict lifetimes): nothing is
    assumed, objects are byte-identical."""
    src = CURRENT_DIR / "yasc_facts_cases.c"

    def obj(name, *flags):
        out = tmp_path / f"{name}.o"
        proc = subprocess.run([str(TCC), *QUIET, *OBJ_FLAGS, *flags, "-c", str(src), "-o", str(out)], capture_output=True,
                              text=True, env=dict(os.environ, TCC_YF_STATS="1"))
        assert proc.returncode == 0, proc.stderr
        assert "yasc-facts" not in proc.stderr, proc.stderr
        return out.read_bytes()

    assert obj("o0", "-O0", "-fyasc-facts") == obj("o0p", "-O0", "-fno-yasc-facts")
    assert obj("cc", "-O2", "-fyasc-facts", "-ccompat", "-std=yasc") == obj("ccp", "-O2", "-fno-yasc-facts", "-ccompat",
                                                                          "-std=yasc")
    assert obj("cc_default", "-O2", "-ccompat", "-std=yasc") == obj("ccp2", "-O2", "-fno-yasc-facts", "-ccompat",
                                                                    "-std=yasc")


@pytest.mark.parametrize("group", sorted(GROUPS))
def test_a_group_off_alone(tmp_path, group):
    """-fno-yasc-facts=<group>: its cases compile as without facts, the others as with all of them."""
    on, _ = _functions(tmp_path, "on")
    off, _ = _functions(tmp_path, "off", "-fno-yasc-facts")
    without, _ = _functions(tmp_path, "without", f"-fno-yasc-facts={group}")
    only, _ = _functions(tmp_path, "only", "-fno-yasc-facts", f"-fyasc-facts={group}")
    mine = {f"case_{c}" for c in GROUPS[group]}
    if IS_X86_64:
        # the address b + 4 is an instruction of its own there, so the arm is
        # more than a load and stays a branch
        mine -= {"case_early_then"}
    assert {f for f in on if without[f] != on[f]} - SHARED == mine - SHARED
    assert {f for f in mine if without[f] != off[f]} - SHARED == set()
    assert {f for f in on if only[f] != off[f]} - SHARED == mine - SHARED


def test_groups_by_list_and_by_wrong_name(tmp_path):
    every = ",".join(GROUPS)
    assert _functions(tmp_path, "none", f"-fno-yasc-facts={every}")[0] == _functions(tmp_path, "off", "-fno-yasc-facts")[0]
    proc = subprocess.run([str(TCC), "-fyasc-facts=fresh,nothing", "-c", "x.c"], capture_output=True, text=True)
    assert proc.returncode != 0
    assert "-fyasc-facts=nothing: no such group of facts" in proc.stderr


def test_licm_sees_a_pointer_derived_on_one_path(tmp_path):
    """`q = c ? d + 1 : o` may point into the exclusive parameter d: a phi, which LICM did not look at."""
    _, stats = _functions(tmp_path, "phi")
    assert "loads hoisted in 'case_licm_phi'" not in stats, stats


def _stores(body):
    return len(re.findall(r"\tstr", body))


@pytest.mark.skipif(IS_X86_64, reason="counts ARM instructions")
def test_forwarding_and_memcpy(tmp_path):
    """O4: no load is left where the stored value is known; memmove is memcpy only between objects that are apart."""
    code, _ = _functions(tmp_path, "o4")
    for case, loads in {"field": 0, "first": 0, "index": 0, "derived": 1, "plain": 1}.items():
        assert len(re.findall(r"\tldr", code[f"case_fwd_{case}"])) == loads, code[f"case_fwd_{case}"]
    for case, name in {"to": "memcpy", "from": "memcpy", "derived": "memmove", "plain": "memmove"}.items():
        assert name in code[f"case_move_{case}"], code[f"case_move_{case}"]


@pytest.mark.skipif(IS_X86_64, reason="counts ARM instructions")
def test_stores_before_a_drop(tmp_path):
    """O6: nobody reads what free() and access(none) take; a typed `drop`, a volatile or an explicit store stay."""
    code, _ = _functions(tmp_path, "o6")
    want = {"free": 0, "access_none": 0, "destroy": 1, "volatile": 1, "read": 1, "other": 1}
    assert {c: _stores(code[f"case_drop_{c}"]) for c in want} == want
    assert "memset_explicit" in code["case_drop_explicit"]


NONNULL = """
#pragma yasc
struct S { int n; struct S *next; struct S *?maybe; };
void hit(void);
int get(struct S *p);
void t_if(struct S *p) { if (p) return; hit(); }
void t_not(struct S *p) { if (!p) hit(); }
void t_eq(struct S *p) { if (p == nullptr) hit(); }
void t_ne(struct S *p) { if (nullptr != p) return; hit(); }
void t_and(struct S *p, int c) { if (c && !p) hit(); }
void t_or(struct S *p, int c) { if (c || p) return; hit(); }
int t_cond(struct S *p) { return p ? 1 : 2; }
int t_value(struct S *p) { return p != nullptr; }
int t_elvis(struct S *p) { return get(p ?: p->next); }
void t_loop(struct S *p) { while (!p) hit(); }
void t_member(struct S *p) { if (!p->next) hit(); }
void k_maybe(struct S *?p) { if (!p) hit(); }
void k_cast(struct S *p) { if (cast<as(const struct S *?view)>(p) == nullptr) hit(); }
void k_cast_not(struct S *p) { if (!cast<as(const struct S *?view)>(p)) hit(); }
void k_member(struct S *p) { if (!p->maybe) hit(); }
void k_two(struct S *p, struct S *q) { if (p == q) hit(); }
void k_deref(struct S *p) { if (!p->n) hit(); }
"""


def _source_functions(tmp_path, text, name, *flags):
    """The code of each function of TEXT, by name, without the addresses."""
    src, obj = tmp_path / "text.c", tmp_path / f"{name}.o"
    src.write_text(text)
    proc = subprocess.run([str(TCC), *QUIET, *OBJ_FLAGS, *flags, "-c", str(src), "-o", str(obj)],
                          capture_output=True, text=True)
    assert proc.returncode == 0, proc.stderr
    dump = subprocess.run([f"{BINUTILS}objdump", "-dr", str(obj)], capture_output=True, text=True, check=True).stdout
    return {p.split(":", 1)[0].removeprefix(".text."): p.split("\n", 1)[1]
            for p in dump.split("Disassembly of section ")[1:]}


@pytest.mark.parametrize("opt", ["-O1", "-O2"])
def test_null_tests_fold_only_if_asked_for(tmp_path, opt):
    """O7: -fyasc-facts=nonnull folds a test of a pointer without `?`; (T *?)p is how a test is kept."""
    text = NONNULL
    plain = _source_functions(tmp_path, text, "plain", opt)
    asked = _source_functions(tmp_path, text, "asked", opt, "-fyasc-facts=nonnull")
    assert plain == _source_functions(tmp_path, text, "off", opt, "-fno-yasc-facts=nonnull")
    assert {f for f in plain if plain[f] != asked[f]} == {f for f in plain if f.startswith("t_")}
    assert [f for f in asked if f.startswith("t_") and "hit" in asked[f]] == []
    assert _source_functions(tmp_path, text, "o0", "-O0") == _source_functions(tmp_path, text, "o0f", "-O0",
                                                                              "-fyasc-facts=nonnull")


def test_null_tests_stay_in_regular_c(tmp_path):
    text = "void hit(void); void f(const int *p) { if (!p) hit(); }"
    for flags in (["-std=gnu11"], ["-ccompat"]):
        assert _source_functions(tmp_path, text, "c", "-O2", *flags) == _source_functions(
            tmp_path, text, "cf", "-O2", "-fyasc-facts=nonnull", *flags)


@pytest.mark.skipif(IS_X86_64, reason="counts ARM instructions")
def test_an_owned_member_is_not_its_struct(tmp_path):
    """O5: a store through `b->data` leaves *b alone, so the loop loads b->len and b->data once, before it."""
    code, _ = _functions(tmp_path, "o5")
    clear = code["case_member_clear"]
    assert re.findall(r"\t(ldr\S*)\t", clear) == ["ldrd"] and clear.index("\tldrd") < clear.index("\tstr"), clear
    want = {"reload": 2, "nested": 2, "view": 4, "other": 3}
    assert {c: len(re.findall(r"\tldr", code[f"case_member_{c}"])) for c in want} == want
