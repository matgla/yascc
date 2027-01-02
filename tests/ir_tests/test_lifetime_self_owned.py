"""-Wlifetime: an object does not own the memory it lies in.  Storing an owned pointer into the object it owns makes
memory nothing can free, and -fyasc-facts=owned-member takes it that no object does: so does a call that is given a
pointer into an object together with its ownership.  The same is said at every level, inlined or not."""

import subprocess
from pathlib import Path

import pytest

from tcc_target import TARGET_COMPILER

pytestmark = pytest.mark.skipif(not TARGET_COMPILER.exists(), reason="needs the compiler")

PRELUDE = """\
struct N { int v; struct N *?owned next; };
struct In { int k; struct Out *?owned owner; };
struct Out { int a; struct In in; };
void free(drop void *?owned p);
void set(inout struct N *p, struct N *owned v) { free(p->next); p->next = move(v); }
void set_in(inout struct In *p, struct Out *owned v) { free(p->owner); p->owner = move(v); }
void named(int v, struct N *?p, struct N *owned n);
struct N *borrows(p) same(struct N *p);
"""

STORED = "'{}' is stored in the object it owns: nothing else owns that, so it is never freed"
PASSED = "'{}' moves into a call that is also given a pointer into what it owns"

BAD = {
    "itself": ("void f(struct N *owned n) { if (n->next) { free(n); return; } n->next = move(n); }", STORED.format("n")),
    "view": ("void f(struct N *owned n) { struct N *c = n; if (c->next) { free(n); return; } c->next = move(n); }",
             STORED.format("n")),
    "nested": ("void f(struct Out *owned o) { if (o->in.owner) { free(o); return; } o->in.owner = move(o); }",
               STORED.format("o")),
    "nested_view": ("void f(struct Out *owned o)\n{ struct In *i = &o->in; if (i->owner) { free(o); return; } "
                    "i->owner = move(o); }", STORED.format("o")),
    "borrowed_result": ("void f(struct N *owned n) { struct N *c = same(n); if (c->next) { free(n); return; } "
                        "c->next = move(n); }", STORED.format("n")),
    "member": ("void f(inout struct N *n)\n{ if (!n->next) return; if (n->next->next) return; "
               "n->next->next = move(n->next); n->next = nullptr; }", STORED.format("n->next")),
    "call": ("void f(struct N *owned n) { set(n, move(n)); }", PASSED.format("n")),
    "call_view": ("void f(struct N *owned n) { struct N *v = n; set(v, move(n)); }", PASSED.format("n")),
    "call_inner": ("void f(struct Out *owned o) { set_in(&o->in, move(o)); }", PASSED.format("o")),
}

CLEAN = {
    "another": "void f(struct N *owned a, struct N *owned b) { free(a->next); a->next = move(b); free(a); }",
    "parameter": "void f(inout struct N *p, struct N *owned n) { set(p, move(n)); }",
    "values_read": "void f(struct N *owned n) { named(n->v, n->next, move(n)); }",
    "two_calls": "void f(struct N *owned a, struct N *owned b, struct N *owned c) { set(a, move(b)); set(c, move(a)); free(c); }",
    "pushed": "void f(inout struct N *head, struct N *owned n)\n{ free(n->next); n->next = move(head->next); "
              "head->next = move(n); }",
}


def _errors(tmp_path, body, opt):
    src = tmp_path / "t.c"
    src.write_text("#pragma yasc\n" + PRELUDE + body + "\n")
    proc = subprocess.run([str(TARGET_COMPILER), "-Wno-missing-prototypes", "-fmax-errors=0", opt, "-c", str(src), "-o",
                           str(tmp_path / "t.o")], capture_output=True, text=True)
    return [line.split(": error: ", 1)[1] for line in proc.stderr.splitlines() if ": error: " in line]


@pytest.mark.parametrize("opt", ["-O0", "-O1", "-O2"])
@pytest.mark.parametrize("name", sorted(BAD))
def test_an_object_that_would_own_itself(tmp_path, name, opt):
    body, message = BAD[name]
    assert _errors(tmp_path, body, opt) == [message]


@pytest.mark.parametrize("opt", ["-O0", "-O1", "-O2"])
@pytest.mark.parametrize("name", sorted(CLEAN))
def test_ownership_that_goes_elsewhere(tmp_path, name, opt):
    assert _errors(tmp_path, CLEAN[name], opt) == []
