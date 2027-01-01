# Optimisations and -Wlifetime as theorems: inventory, obligations, plan

"Proved" is used only where a tool proved it. The open steps are tasks in [../tasks](../tasks/README.md), group "Checks of the optimizer".

## What exists

| what | how | where it ends |
|---|---|---|
| `ssa:vrp`, local rules | Z3 on 32/64-bit vectors, `tests/formal/vrp_rules.py` | every rule tried holds; no other pass has proofs |
| all passes before physical registers | IR verifier and interpreter ([ir_checks.md](../ir_checks.md)) over the corpora | 14 open alarms on gcc.dg ([queue](queue_gcc_dg.md)) |
| register allocation to the emitters' IR | the same inputs on registers and slots | the machine code itself is not checked |
| `-Wlifetime`, owned locals and members, calls | all small programs against an exact oracle, `tests/formal/lifetime_core.py` | see 3 |
| `-Wlifetime`: null, borrowing, `out`, `inout` | `tests/formal/borrow_core.py` | correct programs rejected only for a relation of two variables (`p = q; if (q)`) |

The first runs, in December 2026, found 16 cases of wrong code, all fixed; the numbers are in this file's history
(`git show e4dedc88:docs/plans/formal_checks.md`).

So the arithmetic and the lattice core are in good shape.  What breaks is the step from a fact to the thing it
is about: which loop trip, which memory, which path.  The obligations below are written for that step.

## 1. What "correct" means

**Optimisation.**  Let `[[P]](i)` be the observable behaviours of P on input i: calls, volatile accesses, result,
final reachable memory; undefined behaviour allows everything.  A pass T is correct when for all P, i:

    [[T(P)]](i)  is a subset of  [[P]](i)            (refinement)

**Analysis.**  With concretisation `gamma` (the concrete states an abstract value stands for), a transfer
function f# is sound when

    f(gamma(a))  is a subset of  gamma(f#(a))        (local soundness)

and the join is an upper bound.  Then the fixpoint is sound.  Termination needs a finite chain or a budget that
gives up towards "unknown".

**Checker.**  The concrete state of a place is uninitialised, null, owning or moved.  No false negatives: if
some execution reaches an error, it is reported.  No false positives: if a path that the checker considers
feasible is clean, nothing is said of it.  Both at once is possible only where the abstraction is exact: opaque
conditions and independent variables (there the fixpoint equals the union over all paths).  Elsewhere each rule
must say which side it gives up.

## 2. Optimisations

### 2.1 Inventory

One row per family of files.  Method: **L** local rule, Z3 or exhaustive; **A** analysis, local soundness; **S**
simulation, needs a written invariant and translation validation (2.4).

| family | files | method | what must hold |
|---|---|---|---|
| ssa/scalar, late/scalar, late/fusion | fold, strength, narrow, sdiv_pow2, reassoc, gvn, sccp, barrel_shift, pack64, ... | L, A | identity on the full width, with the poison / nsw / shift-count conditions written out; a fused op reads its operands at the new position |
| ssa/cfg | vrp, branch, cmp_eq, switch_fold, dup_diamond, phi | A, S | 2.3: every fact names its instance; a removed edge loses its phi operands |
| pre_ssa/memory, ssa/memory, late/memory | load_cse, copy_fwd, dse, sra, sret_nrvo, entry_store_prop, ptr_local_fwd, ... | S | no may-alias write, call, asm or volatile between def and use **on any path**; same width and extension; escape is a property of the whole function, not of the block |
| ssa/loop | licm, iv_strength_reduction, unroll (3), rotate, const_sim, vectorize, reroll, decrement_to_zero/carry, dead_loop, sum_idiom | S | trip count including 0, 1 and wrap; a hoisted op cannot trap, or is executed in every trip; exit values; loop = the header's whole natural loop |
| pre_ssa/dce, ssa/dce, late/dce | dce, dead_*_store, uninit_ub, noreturn_*, infinite_self_recursion | S | the value is dead on every path (post-dominance, not linear order); UB-based folds only where C says so |
| late/cfg, ssa/string, ipa | if_convert, jump_thread, abort_tail_merge; str_*; tu_func_summary, pure_via_sret | S | both arms speculatable; libc contract; a summary is an upper bound of the callee's effects, recursion and address-taken callees included |
| opt/ra, source/ir regalloc* | branch_thread, sinks, umaal/fma fusion, coalescing, scan, spill, phi resolution | S | allocation is checkable: every use reads the location holding its vreg (a verifier per function, no proof of the allocator) |

The pass names the timing and dump switches use are the strings `"ssa:..."`, `"ra:..."` and the entries of
`pipeline_table.c`; a per-pass table belongs in the same place as each pass is done.

### 2.2 Local rules

A rule is `precondition => conclusion` over bit vectors; `unsat(precondition and not conclusion)` is a proof for
all inputs of that width.  Add a control for each precondition: the rule without it must be refuted.  The known
weak point is transcription: the Python rule is a copy of the C.  Next step: small pure C functions (like
`sv_shift_range`, `sv_range_verdict2`) compiled into a harness and run on all values at 4 to 6 bits.

### 2.3 Facts about SSA names: the instance invariant

An SSA name in a loop is one value per trip.  A fact at block B speaks of the newest instance at B.  It may be
used for a value reached in another way only as follows:

| reached through | the fact may be used? |
|---|---|
| the same name, or copies and pure ops over it | yes |
| a non-loop phi's operand on its edge | yes (the phi's block dominates B) |
| a loop phi's back-edge operand | no: earlier trip.  Only a proof for every trip (hypothesis on the phi; `any_trip`) |
| a LOAD of a VAR, through its stores | no, unless nothing can redefine the stored name between store and load |
| a load from memory | only with the memory conditions of 2.1 |

Two of these rows have been wrong code (56d82ef237 and a VAR redefined between store and load).  To make the mistake hard: a fact query
should take the block at which the instance was made, and answer "unknown" when that block is not known.
Queries that need this in vrp.c: `sv_operand_range`, `sv_same_value`, `sv_nonzero`, `sv_rel_holds`.

### 2.4 Global passes: validate each run, not the pass

Proving load_cse or licm once and for all would take a verified compiler (CompCert's way) and is not
proposed.  Check each application instead:

1. **IR verifier** after every pass that changed something (debug builds): defs dominate uses, phi operands match
   predecessors, use counts match, btype rules, side tables (barrel shift, orig_index) point at live instructions.
   `source/ir/irverify.c` has the first part; use counts and side tables are open.
2. **IR interpreter**: run the function's IR before and after the pass on generated inputs, compare behaviours.  Built: `source/ir/irexec.c`. This
   names the guilty pass at once, with no bisect.  Memory is bytes plus an "undefined" bit, so that UB in the
   source is not a finding.
3. **SMT refinement** (Alive2's way) for loop-free functions and for loops unrolled to a bound, on the same
   before/after pairs.
4. Input: the test corpus, and all small programs of a grammar (as in part 3), which finds shapes that random C
   does not.  The VAR bug needs one store-only variable and one loop.

## 3. -Wlifetime

The state of a variable is a set of {uninit, owns, moved, null}; a join is the union.  The transfer functions are
distributive per variable, so on the core the analysis is exact, and it can be compared with an oracle for
equality.  The core run covers owned locals, free, use, move, reassignment, return, if/else and while.

Not covered; this is where the fixes of the last two weeks were:

| layer | obligation | recent fixes |
|---|---|---|
| operand -> place | injective: two operands give one path iff they name the same bytes | 07e37e94cc, 10bbb283d8, c8d142c21a, c22fc8debd, 226d9d1b2d |
| calls | what a call forgets covers what the callee may write, and no more | 25b8e786ef, f13567a4cf, 4b382a2e4b |
| inlining | the report of f is the same with a callee inlined or not | 9c2d57c19b, 2380b1eac4 |
| borrows, takes, out | result outlives no source; the failed-status edge gives the argument back | 4b382a2e4b, 544e78ce52 |
| join of temps | `c ? move(a) : move(b)` moves each on its own edge | 7b1afadaaa |

`test_yasc_lifetime_shapes.py` (place x prefix x operation) already covers the first row for fixed operations.  The
plan is to cross it with the oracle: the same statements over a place instead of a variable, then calls with each
parameter kind, then nullness and borrows.  The inlining row needs no oracle: compile with and without
`noinline` and compare the reports.

## 4. Order

1. `borrow_core.py`: `takes`, results that borrow, views of ended blocks, loops with an index.
2. IR interpreter: inline asm, aggregate stores, complex numbers, VLA (the largest groups of "unsupported"), and the machine code. IR
   verifier: use counts and side tables.
3. Instance-aware fact queries in vrp.c (2.3).
4. The local rules as C functions in a harness, then Z3 for fold, strength, narrow and sccp.
5. SMT refinement for functions without loops.
6. The function review goes on beside it: [../review/README.md](../review/README.md).

Limits: Z3 proves the transcribed rule, not the C code around it.  An exhaustive run proves nothing beyond its size.
Validation covers the programs that were compiled.  Together they are much stronger than fixing what use turns
up, but they are not a verified compiler.
