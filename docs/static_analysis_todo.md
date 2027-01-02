# Static analysis: what tcc has and what is missing

The checks a safe-by-default tcc should have, compared with gcc (`-Wall
-Wextra`, `-fanalyzer`), clang (`-Wall`, `--analyze`) and Cake's flow
analysis.  libc's half (header annotations, runtime hardening) is in
`libs/libc/docs/static_analysis_todo.md`.

Only what is open is here; each item has a task in [tasks/](tasks/README.md).  What exists
is in [checks.md](checks.md), and the yasc annotations are in
[yasc/cheatsheet.md](yasc/cheatsheet.md).  The notes of the finished items
(design, traps, tests) are in this file's history:
`git show e4dedc88:docs/static_analysis_todo.md`, the longer ones in `b4750de56c`.

Rules for every item:

- One `-W<name>` per check, in `options_W` (`source/driver/libtcc.c`). Put it
  in `WD_ALL` when it is cheap and has few false positives. Add it to
  `tcc_safe_defaults`' `as_errors` only when real code never trips it by accident.
- `-ccompat -O0` keeps the fast path (`ra_o0_direct`, no SSA). Only a check
  that is on may cost compile time.
- A check never changes code: objects at `-O1`/`-O2`/`-Os` stay byte-identical
  with and without it (see `tests/ir_tests/test_o0_lifetime_ssa.py`).
- Each check gets a `tests/ir_tests/test_<check>.py` covering hit, no hit,
  `-Wno-`, `-Wno-error=` and `-ccompat`.
- Results must not depend on the `-O` level. Flow checks run on the raw IR,
  right after the frontend finishes a function and before any pass
  (`source/ir/lifetime.c`). A check that needs proven values runs after
  optimisation and may differ by level: only `-Wnull-dereference`
  (`tcc_ir_null_deref_check`).
- A frontend warning is reported once per place however often a body is
  parsed (inline replays, check-only parses): `tcc_diag_once()` and its
  wrappers (`tcc_warning_once`, `tcc_fe_warning`, `tcc_diag_first`).
- Warnings are quiet in system headers and in the expansion of a macro a
  system header defines, unless `-Wsystem-headers`.

## Open items

- [ ] Error recovery, -O dependent: a stray `{` or `}` in a body saved as
  tokens (-O1+) moves its end; a body deferred to the end of the unit sees
  names declared after it; after an error `out = 1;` in yasc reads differently
  in a deferred body.
- [ ] A void `static inline` whose every call is dropped without a parse says
  nothing at -O1+ under `-ccompat` without -Wall.
- [ ] `-Wmissing-prototypes` in the safe default: 815 reports over our C, 615
  of them in yasvi's test files; would raise the ratchet floor.
- [ ] `-Wconversion` against gcc: `-Wfloat-conversion` constants and a
  builtin's result type differ.  `-Wtautological-compare`: no commuted
  operands, and reported inside a macro expansion (gcc is quiet).
- [ ] YasOS stack margins from the tool rather than by hand: build the
  kernel-tcc C and the apps with `-fstack-usage -fcallgraph-info`, run
  `stack_usage.py -e <functions taking the lock>` for each `RankedMutex` with
  `stack_needed` (`fs_lock.zig`, `ext4fs.zig`, the page pool), keep it true
  with a CI step using `--limit`.  Assembly members (`__aeabi_ldivmod`,
  memcpy, setjmp, vfork) and the fp libraries need `--budget`.
- [ ] `-b`: one member overflowing into the next, structs passed or returned
  by value, library functions through a pointer or not wrapped (stpcpy,
  mempcpy, memchr, strnlen, printf family, siglongjmp), a scalar's `&x + 1`,
  regions first registered after a return a loop reaches again.
- [ ] `-Wtainted-format`: memory through pointers of unknown origin, a large
  struct copy made by a helper call, a summary's write through a parameter
  past the seventh.
- [ ] `mmap` ownership: a `?` with another sentinel than null.
- [ ] `-Warray-bounds` on x86_64: sizes and indexes past 32 bits are not
  followed, and an array over 2 GB gets false warnings.

## What the flow checks do not follow

Limits of `source/ir/lifetime.c`.  A new one goes as an xfail case in
`tests/ir_tests/test_yasc_strict_inventory.py` until it is closed.

- a variable whose address is taken, unless every use goes to an owned
  out-parameter or a parameter that only reads (an owned one is said: "the
  address of 'p' goes where it may be written: the lifetime check does not
  follow 'p'"); a local struct or array whose address goes to a pointer that
  may write, other than a checked `view`;
- a store through a pointer whose base is not known (`f()->next = 0`)
  forgets no member; a store into `a[i]` does not make `a[j]` "may own";
- globals are not followed inside an inlined body;
- a call result used as a base (`f()->next`; an owned member there is said); an index that is not a constant or an int variable plus a constant
  (`a[i * 2]`, `a[f()]`) and `&a[i]` handed on (said: "'a' is reached in a way
  the lifetime check does not follow"); maybe members at `a[i + 1].next`;
- borrowing structs over 256 bytes, in arrays, or from `?:` of two calls;
- `takes(p, ok: >= 0)`: a non-constant ok status (a count) is not proved
  >= 0, so returning one after taking `p` is reported; `!T` held in a local
  (`!void r = push(...); try r;`) does not split `p`;
- caps: 32 predicates, 8 contexts per block, 16384 contexts and 1 MB of states
  per function, 64 array items, 16 index items, 16 loop summaries -- past
  them the result is less precise (and may differ at -O1+ in a big function);
- loops other than `for (i = C0; i < N; i++)` left only by their test give
  nothing definite about owned elements.  With a variable bound
  (`for (k = C0; k < n; k++)`, n a parameter or local the loop does not
  write) the elements C0..n-1 are a range of their own, released by a later
  loop over the same range -- any index, the same bound or a copy (`m = n`,
  neither written again), the same start and test; another bound or start,
  or a bound written anywhere, leaves the range owned ("may leak"); counting
  down with a variable bound is not followed (test_lifetime_loop_bounds.py).

## Next: strict lifetimes, `unsafe`, checked `restrict`, and what the optimizer may then assume (planned 2026-11-23)

Decided 2026-11-23: in yasc a lifetime violation is an error, a regular-C
pointer becomes an annotated one only inside `unsafe`, `restrict` is the
exclusive borrow and is checked.  Target: new yasc projects (the debugger,
the bootloader); `-ccompat` code is not touched and gains nothing.

The rule that makes the rest sound: **an optimizer fact comes from a declared
type, never from the flow analysis, and only from a type that had to be
checked** -- a yasc declaration, in a file compiled without `-ccompat`, with
no error reported.  `unchecked` pointers carry no fact at all.

### S1: violations are errors

Done (test_yasc_unsafe.py, test_yasc_init.py); what the checker cannot follow
it rejects.  `-Wnull-dereference` after optimisation stays a warning: its
result depends on the -O level, and an error must not.

The ratchet of the YasOS tree (`scripts/safe_mode_ratchet.py`) counts them per
directory, and the `unsafe` regions next to them, so an error hidden in
`unsafe` shows.  `examples/yasc` and libc `tests/annotations` have none.

### S2: `unsafe`

Done: the keyword, the errors outside it, tagged unions, handle members,
register fields, `-funsafe-report`.  Decided: holding, copying, comparing and
passing an `unchecked` pointer to regular C is free, and `unsafe` is not
carried into the IR: what leaves the block is trusted like any other.

libc's modules are the trusted layer: declarations believed, those of a
function written in C checked against nothing.  libc `tests/annotations` is the
only guard; its README says so.

- [ ] Not in the first version: `unsafe` functions (callers must be in
  `unsafe`).  Add when the debugger shows the need.

### S3: `restrict` is the exclusive borrow

Done (test_yasc_restrict.py).  `borrow(p)` is as exclusive as `p`: a regular-C parameter wants it written, so
one source passes with a header that says `restrict` and with one that is regular C.  Not followed: a pointer derived from a restrict
local and kept past its last use, a restrict local assigned from different
sources.

libc says `restrict` on what its copying and printing functions write, not on
what they read: nothing overlaps an exclusive destination, and a restrict source
would refuse every view.

- [ ] An inout parameter given to a `?out` one (`strlcpy`) is told to say `out`,
  and with `out` that it may not be written: `?out` is the only spelling that passes.

### S4: optimizations

All under `-fyasc-facts`: on by default in the safe default at -O1+, never at
-O0 or under -ccompat; `-fno-yasc-facts` turns it off.  Done
(test_yasc_facts.py): O0, the plumbing (`IRYfCall`, `tcc_ir_yf_alias_*`); O1,
a `view` does not escape; O2, a fresh `owned` result; O4, exclusive pointers,
in load_cse (loads, and stored values read back), LICM and `memmove` -> `memcpy`;
O6, stores before a drop; O3, what a parameter without `?` points to (`sizeof(*p)` bytes from it, never `p[i]`, not
after something took an owned one) is read before a loop that may run zero times or skip it, and before a
condition that becomes a select; O5, a store through what was loaded from an `owned` member of a parameter's struct
does not change that struct (not for a local struct pointer, whose members are not recorded).  O5 stands on a rule of
the checker: an owned pointer is not stored in the object it owns, and a call is not given a pointer into an object
together with its ownership.  Not caught, as a view of a member is not followed: `c = n->next; c->next = move(n->next)`.
O7, `p == 0`, `!p` and `if (p)` are folded on a pointer without `?`, only with
`-fyasc-facts=nonnull`: a boot loader may test corrupted input on purpose, and `cast<as(T *?view)>(p)` is
how a test is kept with the option on.  The facts are the declared contract: a callee compiled
under -ccompat is not held to it.

`-fno-yasc-facts=<group>` turns one group off (`no-escape` O1, `fresh` O2, `exclusive` O4, `dead-drop` O6, `readable` O3,
`owned-member` O5), so a suspected
miscompile is ruled in or out.  `TCC_YF_STATS=1` with `-fno-yasc-facts -fyasc-facts=<group>` counts one
group.  O6 needs a callee that does not read what it takes, and the type does not say that: it is `free`, or a
function declared `access(none, n)`.  On `examples/yasc` at -O1 and -O2 no-escape fires once (a scalar in `02_ownership.c`), the
others never: the examples are too small to price a fact.

- Not planned: heap to stack for a non-escaping `owned` local (4-8 KB process
  stacks); call-level purity (does not follow from pointer annotations).
- `volatile` pointees and everything `unchecked` get none of the above.

Validation per step: ir_tests with a must-fire and a must-not-fire case per
fact (the unsafe / unchecked / volatile variants of the same source), the
debugger built with each group on and off and its tests run on QEMU; the
self-host and the fuzz once, on the final tip.

## Later

- [ ] **Thread-safety annotations** (clang `-Wthread-safety`: `guarded_by`,
  `requires`, `acquire`/`release`).  Deferred (2026-11-20): YasOS has no
  threads yet.  Design: attributes `capability("mutex")` / `lockable` on a
  type, `guarded_by(m)` / `pt_guarded_by(m)` on a global or member,
  `requires_capability(m)`, `acquire_capability(m)` / `release_capability(m)`
  on functions, `no_thread_safety_analysis`; kept in SymLocalFacts (SymAttr is
  full; new 1-bit facts are `SYMF_*` flags there), the lock named by its
  token.  A frontend hook per call records which lock it takes or releases;
  `source/ir/threadsafety.c` runs on the raw IR like ir/taint.c: a bit per
  lock "held", a join ANDs.  Limits: locks by name only, no try-lock edges at
  first, guarded members through one base only.  Off by default.
