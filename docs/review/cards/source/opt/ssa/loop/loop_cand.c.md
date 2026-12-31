# source/opt/ssa/loop/loop_cand.c

## `fie_collect_members`

- hash: 2864e057ce
- status: draft
- report: none
- by: GLM-5.4 (low), 2026-12-05
- kind: fact

**Says.**  Marks in `member` the header and every block that reaches the latch without passing the header.

**Needs.**
1. The header dominates the latch (otherwise blocks above the header are swept in). Only an over-approximation.
2. `member` and the CFG are consistent, num_blocks bytes.
3. The stack cannot overflow.
4. A block reached from outside the loop by a computed goto, asm goto or switch is not counted as an entry: `member` then holds that outside block, and the caller must refuse.

**Checked by.**
1. `first_iter_exit.c`, `ptr_iv_exit_subst.c`: candidates come from `fie_collect_cands` (dominance verified); `lcs_collect_header_members` line 100
2. callers (num_blocks arrays)
3. line 84: a block is pushed only when first marked, so at most num_blocks pushes
4. NOTHING in this function; both callers loop over member blocks and refuse any pred outside; `lcs_cand_span` lines 152-158 refuse non-member instructions and members not dominated by the header

**Tried.**  (4) p6_shapes.c: a two-latch loop (`continue`). Same. A hidden entry lands in `member` as a block no member... the header does not dominate, so `lcs_cand_span` returns 0 and the two `fie` callers see a non-member pred. Read only beyond that.

**Open.**  nothing.

## `lcs_collect_header_members`

- hash: e6a6a3375c
- status: draft
- report: none
- by: GLM-5.4 (low), 2026-12-05
- kind: fact

**Says.**  Marks the union of the natural-loop bodies of every back edge into `header_b`.

**Needs.**
1. `header_b` is a valid block and the header is not entered from a hidden target (an asm goto target is a CFG edge, a computed-goto label is handled by `lcs_mark_headers`).
2. `scratch` is a separate num_blocks buffer from `member` (line 102 would otherwise keep every scratch block).
3. Only back edges are used (preds the header dominates).

**Checked by.**
1. callers: `is_header[h]` non-zero (`lcs_run_outermost`, `lcs_run_leaf`, `iv_strength_reduction.c`)
2. all callers pass two distinct buffers (`loop_cand.c: lcs_run_outermost`, `lcs_run_leaf`; `iv_strength_reduction.c`, `loop_unroll.c`)
3. line 100

**Tried.**  p6_shapes.c (nested loops, two sequential loops, two-latch loop), p8_label_header.c (computed goto): same.

**Open.**  The value 0 (not a header) after line 125 of `lcs_mark_headers` is relied on by every caller; none re-checks for label blocks.

## `lcs_mark_headers`

- hash: e63079919a
- status: draft
- report: none
- by: GLM-5.4 (low), 2026-12-05
- kind: fact

**Says.**  Sets `is_header[h]` = 1 for each block with a dominating back edge, and drops every header whose loop holds a computed-goto label.

**Needs.**
1. `is_header` is a zeroed num_blocks array.
2. A header with two latches, one clean and one through a label block, ends as refused: value 2 must win over 1 whatever the order of the edges.
3. `label_block` is set for a block exactly when `tcc_ir_cfg_loop_has_label_block` can see it (both read `cfg->label_block`).
4. Value 2 must be cleared only when `label_block` exists, and all 2s at once.

**Checked by.**
1. callers (`tcc_mallocz`)
2. line 119: a 2 stays 2 (the branch keeps the old value), and a 1 is replaced by a later 2
3. `cfg.c: tcc_ir_cfg_build` lines 328-332 and `tcc_ir_cfg_loop_has_label_block` line 139: same array, NULL means no computed goto
4. lines 122-125

**Tried.**  p8_label_header.c ran all 13 lines (two loops under a computed goto): same. Lines 123-125 did not run in p1, p2, p6, p7.

**Open.**  Only a computed goto clears a header. An `asm goto` into a loop is an ordinary CFG edge, so the entered body block becomes a member that is not dominated by the header, and `lcs_cand_span` refuses on line 158; the two mid-exit unrollers state their own entry checks. Not run.

## `lcs_cand_span`

- hash: d9a1e40286
- status: draft
- report: none
- by: GLM-5.4 (low), 2026-12-05
- kind: fact

**Says.**  Returns 1 with the contiguous instruction span, header index and preheader of the single-entry loop headed at `header_b`, when the span is short enough.

**Needs.**
1. Every non-NOP instruction in the span belongs to a member block.
2. Every member block is dominated by the header (so no block entered from outside is in the set).
3. The span bound.
4. No computed-goto entry (label block in the loop).
5. `out->preheader` lies on the path that enters the header: the instruction before the loop is the end of the header's out-of-loop predecessor, or a JUMP/JUMPIF whose fall-through enters it.
6. The header is the only entry to the span (no edge from after the loop or from an enclosing cycle).

**Checked by.**
1. lines 149-155
2. lines 156-159
3. lines 146-147
4. `lcs_mark_headers` (the header was not offered)
5. NOTHING. Lines 162-167 skip any run of JUMP/JUMPIF backwards without asking which block they end.
6. NOTHING here; left to `fn`

**Tried.**  (5) p1_preheader_sibling.c: `if (c) { i = 0; goto M; }` right before a counter loop, so the preheader is `i = 0` in the then-arm while the loop is entered by the else path. p2_preheader_sibling_unroll.c, p3_preheader_sibling_ivsr.c, p4 (dump only, same source as p7), p7_preheader_skipped_block.c: `if (c) goto L; i = 2; goto E; L: for (i = 1; ...)`, preheader `i = 2` in a block that never reaches the loop. All same: the unroller found `i = 1`, `dtz` needs an ADD on the counter (a parameter is incremented through a temp), `iv_strength_reduction` did not fire on either shape. The gap is real (the same walk in `ptr_iv_exit_subst.c` line 520 adds `instr_to_block[preheader] == entry_pred`) but no consumer was shown to trust it. (6) is `lcs-entry-state-ignores-cycle-around-loop` for `loop_const_sim`; the other `fn`s were not attacked.

**Open.**  Whether `dtz_try_region` or the late unroller can be made to take an init from a skipped block; the rotated-loop case the skip was written for (preheader JUMP over the latch code) was not run on its own.
