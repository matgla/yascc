# source/opt/ssa/loop/decrement_carry_region.c

## `dtc_audit_counter`

- hash: f3923b387b
- status: draft
- report: dtc-split-guard-live-read.md
- by: Kimi-K3.1-Pro, 2026-12-04
- kind: fact

**Says.** Returns whether a read outside the loop can observe the counter value left by the loop and, when a fixup is needed, whether the guard and latch have one exclusive exit block where that fixup can run.

**Needs.**
1. The CFG, instruction map, membership, and guard/latch indices describe the current IR, and every exit edge is represented.
2. Post-loop liveness includes both semantic exits: every edge from a loop member and the zero-trip guard edge, even when its target differs from the latch fallthrough.
3. `after` is the transitive CFG closure of those exits, independent of layout, and loop members are not mistaken for post-loop readers.
4. Every value read and independent redefinition of V is recognized; self-dependent writes remain readers, and a redefinition hides only later reads on paths through it.
5. `killed[b]` is true only when every path from an exit to b's entry redefines V; exit roots stay live and cycles cannot become killed vacuously.
6. `live_after` is set whenever any reachable non-member read can still observe V, and otherwise the caller may omit the fixup.
7. `single_exit` requires one valid common guard/latch target, no additional exit root, and no predecessor other than the guard/latch paths; `exit_idx` must denote that block's entry.

**Checked by.**
1. `source/opt/ssa/loop/loop_cand.c:129-172` (`lcs_cand_span`), `source/ir/cfg.c:225-358` (`tcc_ir_cfg_build`), and `decrement_carry.c:307-455` (`dtc_try_region`).
2. NOTHING — `decrement_carry.c:154-168` visits only member successors; the guard target is not seeded. Confirmed by `dtc-split-guard-live-read.md`.
3. `decrement_carry.c:154-182` and the member exclusion at `decrement_carry.c:242-244`.
4. `decrement_carry.c:92-112`, `decrement_carry.c:184-195`, `decrement_carry.c:237-249`; in-loop accesses are rejected by `decrement_carry.c:442-455` (`dtc_try_region`).
5. `decrement_carry.c:197-232`: roots are skipped, non-roots require every reachable predecessor to be killed or redefine V, and iteration computes the least fixed point.
6. `decrement_carry.c:237-250` and `decrement_carry.c:437-440` (`dtc_try_region`).
7. `decrement_carry.c:259-280`, with NOP-pad predecessor resolution at `decrement_carry.c:64-90`; insertion at that target is in `decrement_carry.c:470-490` (`dtc_try_region`).

**Tried.**
- `out/dtc01_basic_exit.c`: same (83/90 lines); common-exit fixup on zero-trip and multi-trip paths.
- `out/dtc02_later_loop_redef.c`: same (88/90); a redefinition in a later loop does not hide the zero-trip-path read.
- `out/dtc03_break_exit.c`: same (60/90); an additional break exit with a live counter.
- `out/dtc04_asm_goto_exit.c`: same (60/90); an additional asm-goto exit with a live counter.
- `out/dtc05_conditional_redef.c`: same (86/90); redefinition on only one arm.
- `out/dtc06_shared_exit.c`: same (72/90); loop exit shared with an outside arm.
- `out/dtc07_backward_read.c`: same (83/90); post-loop read laid out before the loop.
- `out/dtc08_redef_all_arms.c`: same (88/90); independent redefinitions on every arm exercise `killed` propagation.
- `out/dtc12_self_update_after.c`: same (83/90); self-dependent post-loop update remains a read.
- `out/dtc13_switch_default_exit.c`: same (72/90); side exit selected by a compare-form switch.
- `out/dtc14_switch_case_exit.c`: same (72/90); case-selected side exit.
- `out/dtc15_external_goto_exit.c`: same (78/90); external predecessor reaches the rejection at line 276.
- `out/dtc16_computed_goto_after.c`: same (84/90); computed-goto edges after the loop.
- `out/dtc19_asm_input_after.c`: same (83/90); inline-asm input reads the exit counter.
- `out/dtc20_asm_input_body.c`: same (82/90); inline-asm input reads the counter in the body.
- `out/dtc23_split_guard_live_read.c`: hit; `f(3)` becomes `4294967295` instead of `3` at O1/O2/Os, reported in `dtc-split-guard-live-read.md`.

**Open.** The complete function (lines 134-286) was reviewed. `dtc09`, `dtc10`, `dtc11`, `dtc17`, `dtc18`, `dtc21`, and `dtc22` were `missed` (0/90), so their computed-goto-in-body, address-taken, narrow-counter, and dense-switch-table variations provide no evidence. No known bug was met.
- 2026-12-04 (Claude Opus 5.5): dtc23_split_guard_live_read.c re-judged `hit`, irexec names ssa:decrement_to_carry; report kept as dtc-split-guard-live-read.md.

## `dtc_window_op_ok`

- hash: 1bfc23dab5
- status: draft
- report: dtc-accum-operand-unchecked.md
- by: Sonnet 5.5 (Claude Code), verified by claude-opus-5-5, 2026-12-09
- kind: fact

**Says.**  Returns 1 if q may sit between the latch SUB and CMP while the SUB is moved after the CMP: no control flow/call/asm, not a jump target, no mention of V.

**Needs.**  1. no branch/call/return/asm op in the window
2. q is not a jump target
3. V is not dest, src1 or src2
4. V is not any other operand (MLA/FMA/SMLA accumulator, indexed scale)

**Checked by.**  1. lines 27-41
2. line 45
3. lines 47-52
4. NOTHING

**Tried.**  4: out/mla_window.c (MLA reading V after the SUB): same, rewrite correct because the window is the body and the shift is consistent; the real failure is a read before the SUB, out/mla_body.c (hit), see dtc-accum-operand-unchecked.md.

**Open.**  Other 4th-operand ops (FMA, SMLA, indexed scale) not run.

## `dtc_counter_operand_ok`

- hash: 91c6203b09
- status: draft
- report: none
- by: Sonnet 5.5 (Claude Code), verified by claude-opus-5-5, 2026-12-09
- kind: fact

**Says.**  Returns 1 if op is a plain 32-bit non-volatile vreg, not a deref.

**Needs.**  none beyond the types

**Checked by.**  trivial (lines 60-61)

**Tried.**  nothing needed.

**Open.**  nothing.

## `dtc_block_is_nop_pad`

- hash: 076750cdc8
- status: draft
- report: none
- by: Sonnet 5.5 (Claude Code), verified by claude-opus-5-5, 2026-12-09
- kind: fact

**Says.**  Returns 1 if block b is in range and holds only NOPs (an empty block counts as pad).

**Needs.**  none beyond the types

**Checked by.**  trivial; a wrong yes only widens the pad chain, which the caller still checks against guard/latch blocks

**Tried.**  nothing needed.

**Open.**  nothing.

## `dtc_resolve_through_nop_pad`

- hash: b4dcaf7058
- status: draft
- report: none
- by: Sonnet 5.5 (Claude Code), verified by claude-opus-5-5, 2026-12-09
- kind: fact

**Says.**  Walks up single-predecessor NOP-only blocks (max 4 hops) to the first real block, or -1.

**Needs.**  1. every skipped block has exactly one pred
2. the chain ends at a real block, not a cycle

**Checked by.**  1. line 85
2. hop limit at line 85

**Tried.**  nothing needed.

**Open.**  A NOP-only block with a hidden entry (address-taken label) has num_preds counted by the CFG; not tried.

## `dtc_op_reads_counter`

- hash: 4a25a373b6
- status: draft
- report: dtc-accum-operand-unchecked.md
- by: Sonnet 5.5 (Claude Code), verified by claude-opus-5-5, 2026-12-09
- kind: fact

**Says.**  Returns 1 if V is src1 or src2 of q.

**Needs.**  1. V is not read through any other operand (accumulator 4th operand)
2. V is not read through a dest lval base

**Checked by.**  1. NOTHING
2. NOTHING

**Tried.**  1: same gap as the report; out/mla_after.c did not form an MLA with V (copy T5 in between), so not shown. 2: not tried.

**Open.**  Post-loop accumulator read, store through V as pointer base.

## `dtc_op_redefines_counter`

- hash: b65948ba4c
- status: draft
- report: dtc-accum-operand-unchecked.md
- by: Sonnet 5.5 (Claude Code), verified by claude-opus-5-5, 2026-12-09
- kind: fact

**Says.**  Returns 1 if q writes V (non-lval dest) without reading V in src1/src2.

**Needs.**  1. dest V with an lval flag is a store through V, not a write
2. no source operand (incl. accumulator) is V

**Checked by.**  1. line 106
2. lines 108-111 (src1/src2 only; accumulator NOTHING)

**Tried.**  Accumulator case: a redefinition `V = a*b + V` through MLA would be taken as a kill; not constructed.

**Open.**  MLA with dest = accum = V after the loop.
