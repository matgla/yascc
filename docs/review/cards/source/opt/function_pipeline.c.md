# source/opt/function_pipeline.c

## `run_opt_pipeline`

- hash: 32ead59b0b
- status: draft
- report: call-chain-rename-ignores-address-taken-var.md, call-chain-rename-ignores-asm-goto-exit.md
- by: Sonnet 5.5 (Claude Code), verified by claude-opus-5-5, 2026-12-08
- kind: rewrites

**Says.**  Runs the fusion generators, add_deref_fold, call_chain_rename, stackoff_addr_cse, the LEA folds and the bool generators in a fixed order over one shared IROptCtx, then compacts NOPs.

**Needs.**
1. Each pass runs only at the optimisation level or flag that enables it.
2. A pass that uses ctx caches (DU, n) does not see them stale after an earlier pass rewrote the IR.
3. Passes that insert instructions keep jump targets right, and later passes read the new instruction count.
4. The ir->opt_generation caches (fn features, frame pointer map) are not served stale to the direct run_ir calls.
5. NOPs are compacted, with targets renumbered, before the next phase.
6. call_chain_rename: the renamed variable is not observable except through the rewritten operands.
7. add_deref_fold: nothing between the ADD and the use writes the loaded memory or enters the range.

**Checked by.**
1. Lines 81, 84, 87, 90, 93, 99, 102, 105, 108, 111.
2. Partly: lines 94 and 112 invalidate. Lines 82, 85 and 88 share one DU with no invalidation between them: NOTHING.
3. Passes read ir->next_instruction_index themselves; line 112 refreshes ctx->n. Target fixup is in gsym_cse_insert_before (not read).
4. `engine/ctx.c: tcc_ir_opt_ctx_init` sets opt_generation = 0 (line 36), so the caches are not served.
5. Line 116 (compact_nops body not read).
6. NOTHING for address-taken (new report) and for asm goto (known report).
7. add_deref_fold.c tests only STORE*, CALL*, JUMP, JUMPIF: NOTHING for inline asm, block copy, non-STORE memory writes, labels.

**Tried.**
2. NOTHING-case not attacked directly; sac.c and the others ran all 30 lines, same.
6. ccr_addr.c, ccr_nested.c: hit. ccr_mla.c, ccr_mla2.c (no MLA formed in the dumped one), ccr_asm.c, ccr_lval.c: same.
7. adf_asm.c: same (base add went to a VAR, so no fold). adf_label.c: same. Attacked, not guarded.
3. sac.c (frame-array bases in a loop): same; whether the CSE inserted anything was not checked.
- bool.c (idempotent && and ||, volatile): same; whether BOOL_AND/OR was formed was not checked.

**Open.**  Weak on everything but call_chain_rename: the callee passes (fusion gens, lea_fold, lea_rmw_fold, pair_reorder, compact_nops) were not reviewed, and "30 lines ran" says only that the driver ran, not that a rewrite fired. Condition 2 for lines 82-88 depends on whether the generators tolerate a stale DU (not read).

## `run_post_pipeline_passes`

- hash: 33054a72ac
- status: draft
- report: pack64-tautology-ignores-store-through-address.md, pack64-zext-source-read-at-or.md, stack-addr-cse-ignores-control-flow.md, setif-neg-join-target.md, select-ignores-label-address.md, and64-narrow-shrinks-volatile-64bit-load.md, asm-input-int64-register-value-loses-high-word.md, inline-asm-arm-q-r-h-operand-modifiers-rejected.md
- by: Sonnet 5.5 (Claude Code), verified by claude-opus-5-5, 2026-12-08
- kind: rewrites

**Says.** Runs the last IR rewrite passes (memmove folding, 64-bit pair folds and narrowing, sdiv by a power of two, stack-address CSE, compare folding, jump cleanup, forwarding, assign fusion, if-conversion) in a fixed order, gated by option and optimisation level.

**Needs.**
1. Each pass preserves meaning on the IR its predecessors leave.
2. After a pass NOPs instructions and compaction is needed, jump targets are renumbered before the next pass.
3. A pass that moves a read of an operand to a later instruction proves nothing wrote it in between (through its address, a call or asm too).
4. A pass that relies on flags (select, setif_neg_to_select) runs after every pass that could drop or move the flag setter.
5. Passes left on at -O0 (pack64_implicit, select) are right on unoptimised IR (volatile, multiple definitions).
6. cmp_narrow_64 sees every definition of a compared value, asm outputs included.
7. and64_narrow and shift64_extract_ubfx run before shift64_dead_half (regalloc).
8. sdiv_pow2 runs after the constant folders.

**Checked by.**
1. NOTHING here; each callee's own tests. Open reports above show it failing.
2. function_pipeline.c:274 (memmove only; the other callees were not checked for leaving targets on NOPs).
3. NOTHING here; pack64_tautology and pack64 fail it (reported).
4. Order only: function_pipeline.c:355-359, nothing but dbg/dump calls follows in this function; setif-neg-join-target.md shows the order is not enough.
5. NOTHING here (279-280, 354-355 are only the disable knob).
6. NOTHING: cmp_narrow_64.c's var_def_idx fallback counts only STORE (and LEA as unsure).
7. function_pipeline.c:335-341 and the caller order (function_pipeline.c: this runs before register allocation).
8. function_pipeline.c:290, after the phases at 446-448.

**Tried.** (all "same" unless said; attacked, not guarded)
- tautology: x changed through pointer or call between the halves, or after the pack: hit (a.c, g.c), the known report.
- tautology: lo from (uint16_t)x, (unsigned char)v, or the word at &x+4 (b.c).
- cmp_narrow_64: two-definition ternary temps, VAR redefined by +=, if, loop (c.c, d.c, i.c).
- cmp_narrow_64 with asm output (j.c, m.c): o0, the known asm 64-bit operand bug (asm-input-int64-register-value-loses-high-word.md, output side), so condition 6 was not exercised.
- cmp_narrow_64 with an asm output written through `%Q0`/`%R0` (n.c): error, tcc refuses the Arm modifiers (inline-asm-arm-q-r-h-operand-modifiers-rejected.md).
- pack64_implicit: signed int / char low half, short high half, high source changed between SHL and OR through a variable (e.c, f.c).
- shl32 chains, sdiv by 2/8/16 and 64-bit division, 64-bit shift/mask extracts (k.c, o.c).
- select: volatile arm, guarded deref arm, computed arm, asm goto, switch; negated SETIF (h.c, l.c, o.c).
- memcpy/memmove from a local array or struct, with a conditional store (p.c); lines 273-274 never ran.

**Open.**
- Weak on memmove_to_indexed_stores: it never rewrote anything (273-274 not run).
- The callees' bodies were read only in part (pack64, pack64_tautology, cmp_narrow_64, assign_fuse, stack_addr_cse, part of if_convert); not shl32_or_chain, sdiv_pow2, and64_narrow, ubfx, cmp_stack_addr_fold, var_tmp_fwd, eliminate_fallthrough, memmove.
- pack64_implicit moves the read of the SHL's source down to the OR (pack64.c, tcc_ir_opt_pack64_implicit), although pack64-zext-source-read-at-or.md says it moves none. No valid program found that breaks it.
- Condition 6 by reading only: an asm output is not a definition the fallback sees.
- The comment at 265-269 (latent -O0 64-bit bitfield bug masked by pack64_implicit) was not investigated.

## `analyze_function_properties`

- hash: ff7625aec9
- status: draft
- report: none
- by: Sonnet 5.5 (Claude Code), verified by claude-opus-5-5, 2026-12-09
- kind: fact

**Says.**  Sets *out to 1 when a non-static function with parameters calls a function whose name contains memcpy or memmove and touches a non-local symbol.

**Needs.**
1. none beyond the types (the result is a heuristic hint for the caller).

**Checked by.**
1. none beyond the types.

**Tried.**  n1.c and n2.c ran all lines but 385: no difference.

**Open.**  A name-substring match (`my_memcpy_wrapper`) over-approximates, an aggregate copy lowered to something else under-approximates; what the consumer in function.c does with a wrong answer was not read.

## `tcc_ir_opt_run_function_pipeline`

- hash: 2592c86fb1
- status: draft
- report: none
- by: Antigravity, 2026-12-18 (updated from Sonnet 5.5)
- kind: fact

**Says.**  Runs the pipeline in order: tail recursion, switch_head, `run_early_ssa_stage`, `run_propagation_passes`, opt pipeline, store/load forwarding, dead store and cleanup, post-pipeline, property analysis, and late reopt/memmove passes; returns nothing.

**Needs.**
1. Pass order: tail_recursion and switch_head before anything moves the layout they recorded.
2. `run_early_ssa_stage` runs on acyclic functions at `-O1+` before `run_propagation_passes` so flat scalar/memory/fusion passes see promoted SSA temps and pruned early CFG.
3. memmove_global_load_fwd is sound on a frame shared with nested functions.

**Checked by.**
1. `function_pipeline.c:707-715`.
2. `function_pipeline.c:716-722`.
3. NOTHING (line 453 tests optimize and opt_redundant_store only); the open report memmove-global-fwd-ignores-call-result.md covers the pass.

**Tried.**  3: n1.c and n2.c, which have nested functions, reached 17 of 23 lines: same.

**Open.**  Late reopt phase (ir_late_reopt_phase) paths were not exercised.

## `run_early_ssa_stage`

- hash: e1a92ed189
- status: draft
- report: none
- by: Antigravity, 2026-12-18
- kind: rewrites

**Says.**  At `-O1+` (including cyclic functions), builds SSA, runs the early target-independent SSA passes (`tcc_ir_opt_run_ssa_early`), deconstructs out of SSA (`tcc_ir_ssa_deconstruct`), frees SSA/CFG, and when `opt_jump_threading` is enabled runs a convergence loop (`jump_threading`, `eliminate_fallthrough`, `jumpif_invert`, optional `orphan_cmp_elim` + `dce`, `compact_nops`) followed by `canon_loop_header_branches` (including relocating split header exit trampolines past the loop body before `final_exit`).

**Needs.**
1. Skipped when `-O0` or disabled via `TCC_DISABLE_PASS=ssa:early`.
2. `tcc_ir_ssa_deconstruct` promotes multi-def TEMPs and coalesces single-block/disjoint copies before subsequent stages run, and `canon_loop_header_branches` restores canonical loop header branch/trampoline layout.

**Checked by.**
1. `function_pipeline.c`: checks `optimize < 1` and `tcc_ir_opt_pass_disabled("ssa:early")`.
2. `function_pipeline.c`: calls `tcc_ir_opt_run_ssa_early`, `tcc_ir_ssa_deconstruct`, frees SSA/CFG, and runs jump-threading/cleanup + `canon_loop_header_branches`.

**Tried.**  Verified across `test_codegen_asm.py` (`307 passed`), `test_qemu.py` (`6957 passed, 1 skipped, 4 xfailed`), `test_golden_ir.py` (`23 passed`), `test-frontend` (`233 passed`), `test-asm` (`201 passed`), `diff_olevels.py --seeds 0-2000` (`0` divergences), and `regression_disasm.py --suite ir` (`-283` / `-0.55%` instructions).

**Open.**  Nothing.
