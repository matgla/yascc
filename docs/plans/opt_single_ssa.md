# Plan: one SSA form per function, kept instead of rebuilt

**Status (`2026-12-31`):** steps 0-7 done. Part of
[opt_ssa_first_redesign.md](opt_ssa_first_redesign.md) (Phases 2.2 to 4): that file keeps the results, this one says what to do next.
Each step has one or more tasks in [docs/tasks](../tasks/README.md), with exact interfaces and tests; where the two differ, the task is right.

**Goal:** one SSA construction and one deconstruction per compile of a function at `-O1` and up. Today there are two to eight: one to seven
early rounds (`run_early_ssa_round`: the unroller leaves SSA after every level) and one for the late stage (`tcc_ir_opt_run_ssa_stage`).

**Scope:** one function. Its SSA form is freed before the next function starts; between functions only summaries pass, as now. A function
compiled a second time at the end of the file (`gen_late_reopt_functions`) starts from its tokens and builds its own SSA. `-O0` stays without SSA.

---

## 1. Why

- **The layout forces the rebuilds.** A block is a range of indices in `ir->compact_instructions`, and the use-def chains (`IRSSAVregInfo`)
  name instructions by index. `insert_instr_at` in the middle moves everything behind it. So every pass that adds a block works out of SSA.
- **Cost** (`callgrind`, 80 files, `-O2`, share of the whole compile): construction `2.5%`, deconstruction `1.0%`, optimizing in early SSA `16.7%`,
  in the late stage `9.5%`. The rebuilding itself is worth at most `3.5%`; the larger prize is not optimizing twice, and loop passes that see
  SSA. How much of the `9.5%` goes is unknown until step 6: the late stage also runs passes the early one does not (`SM_MAIN` without `SM_EARLY`).

## 2. The design

**While the code is in SSA form a block may stand anywhere.** A pass that needs a block appends it to the array and jumps to it. No
instruction moves, so the chains stay good. `ssa_opt_lay_out_blocks` (`ssa/engine/block_layout.c`) restores an order once, when SSA ends;
code generation needs it: a call finds its arguments by scanning back (`ir/codegen.c`), a frame object lives for a range of indices.

Rules every pass keeps:

1. "Before" means dominance, or a lower index **within one block**. Never a lower index across blocks.
2. An instruction is removed by `ssa_opt_nop_instr`, never by compaction. `tcc_ir_opt_compact_nops` runs only out of SSA.
3. A block appended ends in an explicit jump, return or trap. It never falls through.
4. A path that falls through has no room for a jump at its end. So an edit keeps the block that is fallen into where it is and appends the
   **other** copy (see rotation in 4). Where that is not enough (a preheader above a header that is fallen into), a `NOP` left at the end of the
   block before SSA is built becomes the jump.
5. A copied instruction gets a fresh `orig_index` and its annotations (`tcc_ir_copy_orig_annotations`): the side tables are keyed by it.
6. A block stays a block, with its number, until SSA ends, even when nothing jumps to it any more. A rotated loop's old header is such a
   block: merged with the one above, its phis had no place left (found with a model of step 1 when its tests were written).
7. A function with a computed goto or an `asm goto` is not edited until step 7. Its labels are entries no jump names.

## 3. Step 0: is the order free? (done)

`TCC_SHUFFLE_BLOCKS=<seed>` puts a random third of the blocks at the end before each round of early SSA and lays them out again behind it.
Four seeds, 13,012 test runs each at `-O1`/`-O2`/`-Os`: one pass relied on the order, `ssa:var_to_param_forward`, now fixed.
`test_ssa_block_order*` in `test_qemu.py` keep it so.

**Not covered yet:** functions with a computed goto or an `asm goto`; the passes only the late stage runs; how good the restored layout is.
`ssa:var_forward` still looks for calls between a definition and its use by index. No program failed on it; step 1 settles it.

## 4. The steps

Each step is one or more commits that pass section 5 on their own. A step that does not pay is reverted and written down here.

### Step 1: edit the CFG in SSA form (done)

Implemented in `source/opt/ssa/engine/cfg_edit.c`, declared in `ssa_opt.h`:

| Function | Does |
|---|---|
| `ssa_edit_begin(ctx)` | ends the last block with a jump if it falls off the end; from here on the array may grow |
| `ssa_edit_new_block(ctx, after)` | starts a block at the end; `after` is the block it wants to stand behind when SSA ends |
| `ssa_edit_append(ctx, op, dest, src1, src2)` | adds an instruction to the block being built and records its uses |
| `ssa_edit_copy_block(ctx, b, map)` | appends a copy of `b` with fresh names; `map` takes old names to new ones |
| `ssa_edit_redirect(ctx, from, old_to, new_to)` | moves an edge: jump, both ways of a `JUMPIF`, switch entries; drops the phi operands of the old edge |
| `ssa_edit_split_edge(ctx, from, to)` | a block on the edge, with the phi operands moved to it |
| `ssa_edit_preheader(ctx, loop)` | the single block that enters the loop, made when there is none |
| `ssa_edit_repair(ctx, defs, n)` | several definitions of one value: finds or makes the phi each use needs, on demand, walking predecessors |
| `ssa_edit_commit(ctx)` | builds the CFG again, carries the phi lists over by block, invalidates dominators and loop info |

- `ssa_edit_commit` calls `tcc_ir_cfg_build`, which gets the starts of all blocks so that none is merged away: linear, and no second bookkeeping of
  edges. All `cfg_build` calls together are `2.0%` of the compile today, so passes batch their edits: one commit per pass, not per loop.
- A jump to the old end of the array (the function's return) follows the new end.
- Dominators are computed when asked for after a commit, not in it.
- **Checker** (debug builds, after each commit, `TCC_IR_VERIFY`): each phi has one operand per predecessor and no other; each use is dominated
  by its definition; no name has two; the chains equal freshly built ones. `ir/irexec.c` already runs code in SSA form and compares results.
- `ssa_opt_lay_out_blocks` gets its real order: original blocks as they stood, each appended block behind its `after`.

**Done (`2026-12-28`):** unit tests in `tests/unit/arm/armv8m/test_ssa_cfg_edit.c` cover every primitive (two-entry/two-latch multi-phi
preheader, critical edge split, switch redirect, unreachable predecessor, cascading trivial-phi repair, block/instruction array growth);
`TCC_SHUFFLE_BLOCKS` runs before both early and late SSA stages (`shuffle_blocks` dumped once per `ssa_rename`, 4 seeds green);
`ssa:var_forward` checks dominance and walks CFG predecessors for calls; unused entry-join pad `NOP`s are stripped (`ssa_opt_strip_pad_nops`),
keeping `23,366 / 23,372` corpus objects byte-identical across all 5,910 files at `-O0`/`-O1`/`-O2`/`-Os` (the remaining 2 files are
`812_fuzz_hazard_profile_seed233.c`, where `ssa:var_forward`'s CFG path walk no longer treats a dead sibling arm's call as intervening, and
`1167_dsf_foreign_edge_asm_goto.c`'s `dsf_plain_diamond`, where the join pad `NOP` lifts the 7-quad function to `diamond_store_fwd`'s `n >= 8`
floor and forwards `#42`). Host cross-compile peak RSS
baseline on largest self-host optimizer/IR TUs at `-O2` (`sra.c`, `licm.c`, `load_cse.c`, `codegen.c`, `regalloc_phi.c`, `tccpp.c`): ~5.0 MiB
(device `alloc_trace` baseline unmeasured without YasOS rootfs sysroot in sandbox).

### Step 2: rotate loops in SSA (done)

New `source/opt/ssa/loop/rotate.c`, to replace `flat/loop/loop_rotate.c` (1,004 lines), `ssa/loop/loop_bottom_test.c` (1,278),
`ssa:loop_header_dup` and `flat/loop/loop_relayout.c` (338). For a loop with header `H`, whose test leaves to `E` or enters the body `B`:

1. `H` stays where it is and becomes the guard: whatever fell into it still does.
2. A copy `H2` is appended, `after` the latch. In it each phi of `H` is replaced by its operand from the latch.
3. The latch jumps to `H2`; `H` loses that predecessor, and its phis with one operand left go.
4. `B` and `E` now have two predecessors. `ssa_edit_repair` joins every value `H` defines that is read outside it.
5. A guard decided by constants folds in the next `ssa:sccp`; the late `ssa:loop_guard_elim` should then find nothing.

**Refused at first:** a header with a call, `asm`, a volatile access or a value defined twice; more than one latch (merge them first, later);
a header above the size limit of the flat pass.

**Where:** after the last round of the early unroller. It and `const_sim` read the unrotated shape, and a layout changed earlier costs the
`memcpy`/`memset` idioms (`+8-16 KB` in single files, measured in Phase 2.2). `reroll` and x86_64's `sum_idiom` run later: check them first.

**The gate is the board, not QEMU.** `loop_rotate` refuses a body that reads through a pointer because it was a loss on the RP2350 although it
executes fewer instructions: `mibench_dijkstra` `+5.1%`, `mibench_stringsearch` `+8.7%`, `bench_memcpy` `+13.7%` cycles. The rotated form
leans on scaled-index addresses, which cost the Cortex-M33 one cycle more. So:

- **2a (done, `2026-12-28`):** `ssa:rotate` (`source/opt/ssa/loop/rotate.c`) runs once at the end of the last round of early SSA on
  `cfg_edit.c`, followed by constant zero-trip guard folding (`ssa:sccp`/`cprop`/`fold`/`branch`/`phi_simplify`/`dce_light`) and layout
  restoration (`ssa_opt_lay_out_ssa`). Deleted `flat/loop/loop_rotate.c` (1,004 LOC), `flat/loop/loop_relayout.c` (340 LOC),
  `ssa/loop/loop_rotate.c` (174 LOC), and `ssa/loop/loop_bottom_test.c` (1,280 LOC) (~2,800 LOC removed). Preserved original header phi
  ordering during repair for shift-register loops (`mibench_sha`), admitted `Addr[StackLoc]` scaled/const-disp fusion and post-inc-eliminable
  unit-stride stack IVs in `rot_deref_will_fuse`, forwarded hoisted back-edge phi copies into straight-line post-loop readers in
  `ssa_deconstruct_hoist_backedge_phis`, and fixed a cross-block pair-folding bug in `tcc_ir_opt_stack_addr_cse`.
  Measured against `origin/mob` (`60bc2f0d7b`, 5,910 files / 23,372 compiles):
  - **Allocated bytes:** `-O0` `+0 B`, `-O1` `+52 B` (`+0.00020%`), `-O2` `+730 B` (`+0.0028%`, `1,335` files smaller; excluding synthetic
    128-volatile-loop `bug_sccp_loop_cap_hides_write.c` `+516 B` and `yasc_slice_cases.c` `+434 B`, net `-220 B` smaller), `-Os` `-138 B`.
    `LOOP_LIMITS` ratcheted down on 4 loops (`strlen: 6->5`, `count: 6->5`, `gcd: 8->7`, `copy: 6->5`).
  - **Executed instructions (QEMU `-O2`, all 24 benchmarks):** 24/24 equal or faster (`mibench_stringsearch` `-16.04%`, `443` `-0.90%`,
    `bench_strlen_scan` `-0.78%`, `mibench_bitcount` `-0.29%`, `bench_memcpy` `-0.12%`, `mibench_sha` `-50` insns, `mibench_rijndael` `-4`,
    `mibench_crc32` `-2`, `bench_array_sum` `-1`; RP2350 hardware cycles unmeasured in this session).
  - **Compile cost (`perf stat instructions:u`, 300 IR tests):** `-O0` `+0.01%`, `-O1` `+0.59%`, `-O2` `+0.78%`, `-Os` `+0.89%`.
  - **Correctness:** 5,000 O-level differential fuzz seeds (`0` divergent across `-O0`/`-O1`/`-O2`/`-Os`), 4-seed `TCC_SHUFFLE_BLOCKS`,
    x86_64 gate, golden IR, unit (`607` tests in `ssaopt`), frontend, asm, and selfhost suites all green.
- **2b (`ssa-rotate-rest`, done, `2026-12-30`):**
  1. **Memory-free loops (`1` jump per trip at `-O2`):** Removed the 1-instruction `non_jmp <= 1` veto in `source/opt/ssa/loop/rotate.c` so
     single-op pure-compute loops (`while (x) x >>= 1`, `while (i < n) i++`, etc.) rotate to a 3-instruction, 1-jump bottom test; added a
     post-`ssa:licm` `ssa_opt_rotate` pass in `run_early_ssa_finish_last` (clearing any pre-existing `block_after[latch]` relayout anchor before
     re-anchoring to avoid a `latch <-> H2` layout cycle) so loops whose sole memory access is hoisted by `ssa:licm` (`invariant_load`) rotate to
     `1` jump per trip (`LOOP_LIMITS["invariant_load"]` ratcheted from `(7, 2)` to `(6, 1)`); taught post-RA `tcc_ir_opt_backedge_phi_hoist`
     `TCCIR_OP_TEST_ZERO`; and ran `ssa_deconstruct_hoist_backedge_phis(ir, 1)` right after `ra_resolve_phis` in `regalloc_entry.c` for
     multi-PHI shift-register exit conflicts (`fib_for`, `fib_while`, `sha_transform`) and single-copy sole-predecessor exit saves (`int_sqrt`).
  2. **Pointer-body candidate rules (measured at `-O2`; physical RP2350 hardware cycles not measured in this session — `R0` refusal kept):**

     | Program / Metric | `R0` (kept: fused / prefix / single-exit branchy) | `R1` (+ bare `*p++` pointer-PHI walk, pre-scaled) | `R2` (+ read-only straight-line & stack `dst[j]`) | `R3` (all single-exit call-free pointer bodies) | `R4` (all call-free incl. multi-exit `search`) |
     |---|---:|---:|---:|---:|---:|
     | `mibench_dijkstra.c` (QEMU insns / M33 est cyc / RP2350 hist.) | `20,408,718` / `29,695,411` | `-7` (`-0.00%`) / `-8` | `-7` / `-8` (non-additive: `+16.19%` / `+10.49%`) | `-6,535` (`-0.03%`) / `-6,666` (`+5.1%` RP2350) | `-6,535` / `-6,666` (`+5.1%` RP2350) |
     | `mibench_stringsearch.c` (QEMU insns / M33 est cyc / RP2350 hist.) | `3,192,207` / `4,758,127` | `+0` / `+0` | `+0` / `+0` | `+7` (`+0.00%`) / `+10` (`+8.7%` RP2350) | `+0` / `+0` (`+8.7%` RP2350) |
     | `bench_memcpy.c` (QEMU insns / M33 est cyc / RP2350 hist.) | `2,600,732` / `4,270,858` | `+7` (`+0.00%`) / `+10` | `-2,518` (`-0.10%`) / `-2,522` (`+13.7%` RP2350) | `-2,511` (`-0.10%`) / `-2,512` (`+13.7%` RP2350) | `-2,518` / `-2,522` (`+13.7%` RP2350) |
     | `mibench_sha.c` (QEMU insns / M33 est cyc / RP2350 hist.) | `665,406` / `936,235` | `+0` / `+0` | `+0` / `+0` | `+7` / `+10` (`+3.6%` RP2350 rounds) | `+0` / `+0` (`+3.6%` RP2350) |
     | `bench_bubble_sort.c` (QEMU insns / M33 est cyc) | `33,425` / `39,595` | `+0` / `+0` | `+7` (`+0.02%`) / `+8` (non-additive: `+0.45%`) | `+0` / `+0` | `+0` / `+0` |
     | `443_licm_invariant_slot_read.c` (QEMU insns / M33 est cyc) | `16,584` / `23,825` | `+0` / `+0` | `-17` (`-0.10%`) / `-20` | `-92` (`-0.55%`) / `-109` | `-99` (`-0.60%`) / `-119` |
     | `277_fuzz_known_bits_switch_target_merge.c` (QEMU insns / M33 est cyc) | `11,319` / `15,155` | `+0` / `+0` | `+0` / `+0` | `-7` (`-0.06%`) / `-10` | `+0` / `+0` |
     | Corpus `.text` vs `R0` (`-O1` / `-O2` / `-Os`, 5,910 files) | base | `-136` / `-54` / `-128 B` | `-24` / `+188` / `+18 B` | `-776` / `-632` / `-600 B` | `-262` / `-108` / `-198 B` |

     `R2` loses outright (`+188 B` at `-O2`, `+7` insns on `bench_bubble_sort`, and exposes `bench_memcpy`'s stack-byte loop to the `+13.7%`
     RP2350 scaled-index penalty); `R3` and `R4` trigger the previously measured RP2350 hardware cycle regressions (`+5.1%` / `+8.7%` / `+13.7%`
     / `+3.6%`), and `R4` also regresses multi-exit binary search (`+524 B` vs `R3`). `R1` (pre-scaled bare `*p++` pointer-PHI walks) is neutral
     on the 7-program set and `-54 B` at `-O2`, but because physical RP2350 hardware cycles were not measured in this session, `R0` is kept
     unchanged until board verification.
  3. **Step 2b §5 gates against `feat/ssa-licm` (`b100a2e892`, 5,910 files / 23,372 compiles):**
     - **Allocated bytes:** `-O0` `+0 B`, `-O1` `-116 B`, `-O2` `-150 B`, `-Os` `-108 B` (`0` status changes, `100` objects smaller vs `65`
       larger; zero files grow by `> 20 B`; cumulative across first 11 tasks: `-O1` `-22,633 B`, `-O2` `-44,820 B`, `-Os` `-37,430 B`).
     - **Executed instructions (QEMU `-O2`, 1,873 IR tests, 23 differing):** `4,560,717 -> 4,529,210` (`-31,507` instructions, `-0.691%`,
       23/23 differing tests faster, `0` slower: `mibench_sha` `-15,006` / `-2.21%`, `bench_matrix_mul` `-11,213` / `-6.55%`,
       `test_mibench_sha` `-1,926` / `-1.82%`, `bug_live_through_loops` `-1,349` / `-1.04%`, `960_loop_unroll_partial` `-1,181` / `-0.13%`).
     - **Compile cost (`perf stat instructions:u`, 300 IR tests, measured alone):** `-O0` `-0.00%`, `-O1` `+0.03%`, `-O2` `+0.00%`, `-Os` `+0.01%`.
     - **Correctness:** `test_qemu.py` and `test_gcc_torture_ir.py` (`TCC_TEST_FULL=1`), 4-seed `TCC_SHUFFLE_BLOCKS` (`1..4`), 3,000 O-level
       differential fuzz seeds (`0` divergent), x86_64 gate, golden IR (`23/23`), all 12 unit suites (`690` in `ssaopt`), frontend, asm, review
       cards, unity manifest, and selfhost suites all green.

### Step 3: move invariants out in SSA (done)

New `source/opt/ssa/loop/licm.c` for `ssa:licm`, `ssa:licm_global_load`, `ssa:licm_field_ptr` (`flat/loop/licm.c`, 3,243 lines).

- An operand is invariant when its definition is outside the loop: one look at the chains, no scan of the body.
- The value is appended to the preheader; a load also needs no store in the loop that may alias it, and a guard that runs it anyway or an
  address that cannot fault.
- Keep the register limits of the flat pass, and rerun `ra:parked_split`'s tests: hoisting too much is what cost `mibench_sha` its registers.

- **`ssa-licm` (done, `2026-12-30`):** Built `source/opt/ssa/loop/licm.c` (`ssa_opt_licm`, pass name `ssa:licm`) running in SSA form right after
  `ssa:rotate` at the end of `run_early_ssa_finish_last`, unifying invariant scalar/ALU computations, non-trapping and must-execute divisions,
  confined-symbol non-faulting global value loads (`GLH`), non-escaping anonymous frame-slot reads, C11 6.5p7 TBAA / disjoint-offset /
  `-fyasc-facts` field-pointer loads (`FPH`), and general invariant `LOAD`/`LOAD_INDEXED` chains across up to 6 inner-to-outer rounds with a
  single `ssa_edit_commit` per round. Added `ssa_edit_move_instr`, `ssa_edit_open_preheader`, `ssa_edit_stage_hdr_phi_copy`, and
  `ssa_edit_guard_preheader` in `cfg_edit.c` (with post-commit `ssa_edit_repair` for header PHIs read downstream of multi-predecessor zero-trip
  guard targets, and two-block rotated `JUMP -> CMP; JUMPIF` bare-header recognition). Preserved the 8-instruction sliding-window register
  pressure budget with exact DAG `live_out(S)` accounting, speculative single-use vs multi-use/chain/sole-reader filtering, call/inline-asm
  crossing cost guards, inner-loop PHI-initializer `ASSIGN` preservation, preceding-block non-returning call checks (`pr38819.c`), and LP64 x87
  `long double` (`ldbl`) exclusions (`ra:parked_split`'s `test_live_through_value_leaves_loops_their_constants` green). Extracted post-RA
  `ssa_opt_licm_late` (`ra:licm`) into `source/opt/ra/licm_late.c`, removed `ssa:licm`, `ssa:licm_global_load`, and `ssa:licm_field_ptr` from
  `tcc_ir_opt_run_pre_ssa_passes` and `FLAT_MIDDLE`, and deleted `source/opt/flat/loop/licm.c` (3,469 LOC). Measured against
  `feat/ssa-mid-aggregates` (5,910 files / 23,372 compiles):
  - **Allocated bytes:** `-O0` `+0 B`, `-O1` `-860 B`, `-O2` `-304 B`, `-Os` `-114 B` (`0` status changes, `455` objects smaller vs `320`
    larger; cumulative across first 10 tasks: `-O1` `-22,517 B`, `-O2` `-44,670 B`, `-Os` `-37,322 B`). Only `913_arm_acle_dsp.c` exceeds
    `+100 B` (`+276 B` at `-O2`, `+280 B` at `-Os`, `-204 B` at `-O1`, out of ~`10 KB`: 64 ACLE DSP macro loop nests in `main` where sharing
    `&in` shifts inner counter `j` from low register `r6` 16-bit Thumb `adds`/`cmp` to high register `sl` 32-bit Thumb-2 `add.w`/`cmp.w`).
  - **Executed instructions (QEMU `-O2`, 1,873 IR tests, 208 differing):** `70,244,050 -> 70,229,144` (`-14,906` instructions, `-0.021%`;
    `bench_matrix_mul` `-15.74%` / `-32,000`, `mibench_stringsearch` `-0.47%` / `-14,999`, `881_backedge_phi_hoist_fallthrough` `-1.99%`,
    `876_dead_loop_guarded_phi_escape` `-1.73%`, `loop_shapes_s14` `-721`, `loop_shapes_entry` `-270`, `466_licm_global_load_alias` `-205`,
    `mibench_sha` `-15`, `mibench_dijkstra` `-6`).
  - **Compile cost (`perf stat instructions:u`, 300 IR tests, measured alone):** `-O0` `-0.01%`, `-O1` `-0.06%`, `-O2` `-0.04%`, `-Os` `+0.03%`.
  - **Correctness:** `test_qemu.py` (`11,054 passed`) and `test_gcc_torture_ir.py` (`11,309 passed`) with `TCC_TEST_FULL=1`, 4-seed
    `TCC_SHUFFLE_BLOCKS` (`1..4`), 3,000 O-level differential fuzz seeds (`0` divergent), x86_64 gate (`+2` new, `0` regressed), golden IR,
    all 12 unit suites (`688` in `ssaopt`, 22 dedicated `ssa:licm` tests), frontend, asm, review cards, unity manifest, and selfhost suites
    all green.

### Step 4: counters in SSA

In this order: `iv_strength_reduction` (1,570 lines, with `iv_analysis.c`, 1,472), `loop_guard_elim`, `bounds_iv`, `first_iter_exit`,
`ptr_iv_exit_subst`, `reroll`, `loop_unroll_partial`. Two of them may only need deleting: switched off, `bounds_iv` and `ptr_iv_exit_subst` change
no program of `tests/ir_tests`, and `test_sanitize.py` passes. A counter is a phi in the header with one step: `iv_analysis` becomes a walk of the phis,
and its rules about hidden entries (`tcc_ir_hidden_entry`) go, because the CFG has those edges. x86_64's `sum_idiom` and `vectorize` follow.

- **`ssa-iv-strength` (done, `2026-12-30`):** Built SSA counter and derived-address analysis in `source/opt/ssa/loop/iv.c` (`ssa_iv_collect_loops`,
  `ssa_iv_find_counters`, `ssa_iv_find_derived`, `ssa_iv_find_exit_cmp`, `ssa_iv_counter_eliminable`) over header PHIs (32-bit, narrow 8/16-bit
  masked/`ZEXT`/`SHL+SAR/SHR` wrapping counters, and 64-bit legalized repack counters, with no `tcc_ir_hidden_entry` heuristics) and SSA strength
  reduction + counter elimination in `source/opt/ssa/loop/iv_strength.c` (`ssa_opt_iv_strength`, pass name `ssa:iv_strength_reduction`) running in
  `run_early_ssa_finish_last` right after `ssa:licm`. Added `ssa_edit_open_before_term`, `ssa_edit_add_phi2`, and `ssa_edit_remove_phi` to
  `cfg_edit.c`, ordered preheader emissions (`base_reg_op -> end_ptr -> ptr_init`) so single-use `ptr_init` coalesces without extra `mov` copies,
  repaired live-out header PHIs on top-tested register-limit zero-trip pre-guards (`ssa_edit_stage_hdr_phi_copy` + `ssa_edit_repair`), and guarded
  header-vs-latch step/phi exit compares (`bug_eqlbytes_stack_roundtrip.c`). Removed `ssa:iv_strength_reduction` from `tcc_ir_opt_run_pre_ssa_passes`
  and `FLAT_MIDDLE`, and deleted `source/opt/flat/loop/iv_strength_reduction.c` (1,745 LOC) and `source/opt/ssa/loop/iv_strength_reduction.c`
  (80 LOC). Measured against `feat/ssa-rotate-rest` (`e63c41e3c9`, 5,910 files / 23,372 compiles; physical RP2350 hardware board cycles not measured
  in this session):
  - **Allocated bytes:** `-O0` `+0 B`, `-O1` `+0 B`, `-O2` `+124 B` (`+0.00048%`), `-Os` `+628 B` (`0` status changes, zero files growing by
    `> 100 B`; largest growths `+72 B` on `406_vector_elem_major_fusion.c-Os` and `+60 B` on `549_copy_stub_calls.c-O2`; cumulative across first
    12 tasks: `-O1` `-22,633 B`, `-O2` `-44,696 B`, `-Os` `-36,802 B`).
  - **Executed instructions (QEMU `-O2`, 1,873 IR tests, 211 differing):** `140,834,981 -> 138,555,131` (`-2,279,850` instructions, `-1.619%`;
    `940_mem_helpers` `-2,181,770` / `-3.44%`, `mibench_sha` `-61,499` / `-9.24%`, `465_alive_share_regalloc` `-9,773` / `-4.28%`,
    `bug_wyhash_pair_spills` `-8,479` / `-0.33%`, `test_mibench_sha` `-7,871` / `-7.57%`, `bench_strlen_scan` `-2,006` / `-0.39%`,
    `bug_packed_copy_unaligned` `-1,412` / `-0.38%`, `bench_bubble_sort` `-386` / `-1.15%`, `524_sra_far_struct_arg` `-318`, `mibench_dijkstra`
    `+0`, `mibench_stringsearch` `+0`, `mibench_crc32` `+0`).
  - **Compile cost (`perf stat instructions:u`, 300 IR tests, measured alone):** `-O0` `+0.00%`, `-O1` `-0.02%`, `-O2` `-0.06%` (`-3.46M`
    instructions), `-Os` `-0.02%`.
  - **Correctness:** `test_qemu.py` (`11,054 passed`) and `test_gcc_torture_ir.py` (`11,309 passed`) with `TCC_TEST_FULL=1`, 4-seed
    `TCC_SHUFFLE_BLOCKS` (`1..4`), 3,000 O-level differential fuzz seeds (`0` divergent), x86_64 gate, golden IR (`23/23`), all 12 unit suites
    (`696` in `ssaopt`, 6 dedicated `ssa_opt_iv` tests), TIR verifier, frontend, asm, review cards, unity manifest, and selfhost suites all green.
- **`ssa-iv-exits` (done, `2026-12-30`):** Ablated `ssa:bounds_iv` and `ssa:ptr_iv_exit_subst` across the 5,910-file corpus both standard
  (`ssa:bounds_iv`: `+0 / -4 / +0 B`; `ssa:ptr_iv_exit_subst`: `+0 / +4 / +0 B`) and under `-fsanitize=bounds` (`ssa:bounds_iv`:
  `+0 / -6 / +0 B`; `ssa:ptr_iv_exit_subst`: `+0 / +2 / +0 B`, `test_sanitize.py` `41/41` green), deleting `source/opt/flat/loop/bounds_iv.c`
  and `source/opt/ssa/loop/ptr_iv_exit_subst.c` after teaching `ssa_edit_repair` (`repair_try_remove_trivial` in `cfg_edit.c`) and
  `ssa_iv_collect_loops` (`iv.c`) to ignore phantom fallthrough edges from unreachable all-`NOP` blocks left when `ssa:vrp` + `ssa:dce` fold a
  proven `-fsanitize=bounds` `TRAP`. Ported `ssa:first_iter_exit` (`ssa_opt_first_iter_exit` in `source/opt/ssa/loop/first_iter_exit.c`) onto
  SSA (`iv.c` + single-path CFG entry-chain walk + header PHI seeding, block-order invariant under `TCC_SHUFFLE_BLOCKS`), and built dominance-based
  `ssa:loop_guard_elim` (`ssa_opt_loop_guard_elim` in `source/opt/ssa/loop/guard_elim.c`) folding pre-loop guards decided either by a dominating
  conditional edge `(D -> S)` on immutable SSA operands (`out_of_two` in `loop_shapes_entry.c`, signed/unsigned 32-bit interval and two-vreg
  relational implication) or by the exact exit value of a dominating counted loop (`402_seq_loop_guard_elim.c`), deleting
  `source/opt/flat/loop/seq_guard_elim.c` (702 LOC) and removing all four passes from `tcc_ir_opt_run_pre_ssa_passes` and `FLAT_MIDDLE` (`FIRES`
  holds both `ssa:loop_guard_elim` and `ssa:first_iter_exit`). Measured against `feat/ssa-iv-strength` (`e744680e7e`, 5,910 files / 23,372
  compiles):
  - **Allocated bytes:** `-O0` `+0 B`, `-O1` `-28 B`, `-O2` `-16 B`, `-Os` `-24 B` (`0` status changes, zero files growing by `> 100 B`; max
    growth `+20 B` on `bug_orphan_jump_hop.c`, `450_dead_loop_rotated.c` `-36 B`, `20221006-1.c` `-12 B`, `loop_shapes_entry.c` `-10 B`;
    cumulative across first 13 tasks: `-O1` `-22,661 B`, `-O2` `-44,712 B`, `-Os` `-36,826 B`).
  - **Executed instructions (QEMU `-O2`, 1,873 IR tests, 14 differing):** `4,092,643 -> 4,089,079` (`-3,564` instructions, `-0.087%`;
    `mibench_stringsearch` `-3,299` / `-0.10%`, `943_vrp_upper_relations` `-201` / `-0.43%`, `450_dead_loop_rotated` `-70` / `-0.14%`,
    `loop_shapes_entry` `-65` / `-0.04%`).
  - **Compile cost (`perf stat instructions:u`, 300 IR tests, measured alone):** `-O0` `-0.01%`, `-O1` `+0.01%`, `-O2` `-0.04%` (`-2.15M`
    instructions), `-Os` `-0.09%` (`-5.08M` instructions).
  - **Correctness:** `test_qemu.py` (`11,054 passed`) and `test_gcc_torture_ir.py` (`11,309 passed`) with `TCC_TEST_FULL=1`, 4-seed
    `TCC_SHUFFLE_BLOCKS` (`1..4`), 3,000 O-level differential fuzz seeds (`0` divergent), `test_sanitize.py` (`41/41`), x86_64 gate, golden IR
    (`23/23`), all 12 unit suites (`704` in `ssaopt`), TIR verifier, frontend, asm, review cards, unity manifest, and selfhost suites all green.
- **`ssa-unroll-late` (done, `2026-12-30`):** Ported `ssa:reroll` (`ssa_opt_reroll` in `source/opt/ssa/loop/reroll.c`, built on
  `ssa_edit_reroll_run` in `cfg_edit.c` with open-addressed iteration-private `VAR` renaming and `count_op_repeats_live` bounding so 65,536-block
  cleanup runs like `101_cleanup.c` reroll in linear time) and `ssa:loop_unroll_partial` (`ssa_opt_loop_unroll_partial` in
  `source/opt/ssa/loop/loop_unroll_partial.c`, built on `ssa_edit_copy_block_body`, `ssa_edit_open_preheader`, `ssa_edit_jumpif`,
  `ssa_edit_add_phi2`, `ssa_edit_add_phi_operand`, `ssa_edit_add_phi_edge_copy`, and post-commit `ssa_edit_repair` for top-tested 0-trip live-out
  header PHIs, CFG-chain block-order invariant under `TCC_SHUFFLE_BLOCKS` and committing per unrolled loop across multi-loop functions) into
  `run_early_ssa_finish_last`. Fixed `ssa_edit_begin` / `ssa_edit_abort` epilogue `JUMP` rollback on `RETURNVOID`-less functions, removed both
  passes from `tcc_ir_opt_run_pre_ssa_passes` and `FLAT_MIDDLE`, and deleted `source/opt/flat/loop/reroll.c`, `source/opt/include/opt_reroll.h`,
  and `tests/unit/arm/armv8m/test_opt_reroll.c`. Measured against `feat/ssa-iv-exits` (`170503df19`, 5,910 files / 23,372 compiles):
  - **Allocated bytes:** `-O0` `+0 B`, `-O1` `+0 B`, `-O2` `-108 B`, `-Os` `-102 B` (`0` status changes, zero files growing by `> 100 B`; max
    growth `+2 B`, `960513-1.c` `-100 B` at `-O2` / `-102 B` at `-Os`, `101_cleanup.c` `-20 B`; cumulative across first 14 tasks: `-O1`
    `-22,661 B`, `-O2` `-44,820 B`, `-Os` `-36,928 B`).
  - **Executed instructions (QEMU `-O2`, 1,873 IR tests, 3 differing):** `983,561 -> 983,541` (`-20` instructions, `-0.002%`; all 3 differing
    programs faster, `0` slower; `960_loop_unroll_partial`, `963_unroll_countdown`, `964_unroll_pointer_walk` 18/18 green across `-O2 -funroll-loops`,
    `TCC_UNROLL_FACTOR=4`, and 4 seeds of `TCC_SHUFFLE_BLOCKS`).
  - **Compile cost (`perf stat instructions:u`, 300 IR tests, measured alone):** `-O0` `-0.00%`, `-O1` `+0.00%`, `-O2` `+0.07%`, `-Os` `+0.10%`.
  - **Correctness:** `test_qemu.py` (`11,054 passed`) and `test_gcc_torture_ir.py` (`11,309 passed`) with `TCC_TEST_FULL=1`, 4-seed
    `TCC_SHUFFLE_BLOCKS` (`1..4`), 3,000 O-level differential fuzz seeds (`0` divergent), `test_sanitize.py` (`41/41`), x86_64 gate (`+2` new,
    `0` regressed), golden IR (`23/23`), all 12 unit suites (`712` in `ssaopt`, 8 dedicated `ssa_opt_unroll_late` tests), TIR verifier, frontend,
    asm, review cards, unity manifest, and selfhost suites all green.

### Step 5: unroll without leaving SSA

`ssa:early_unroll` on `ssa_edit_copy_block`: up to seven early rounds become one construction. `swap_blocks` and its undo go. `const_sim`, `sra`,
`dse` and `dead_local_slot_elim`, which run between the levels, must work in SSA first or run once behind the last level.

- **`ssa-early-unroll` (done, `2026-12-29`):** Replaced the up-to-7-round deconstruct/reconstruct early loop in `run_early_ssa_stage` with a single
  early SSA construction (`CONSTRUCTIONS` in `test_ssa_ratchet.py` lowered to `(2, 2, 2)` for every function at `-O1`/`-O2`/`-Os`). Built
  `source/opt/ssa/loop/early_unroll.c` (`ssa_opt_early_unroll_ssa`) on `cfg_edit.c` (`ssa_edit_copy_block_chain`, `ssa_edit_redirect`,
  `ssa_edit_preheader`) handling 1-trip leaving back-edge threading, pure-IV closed-form elimination (constant and guarded symbolic), top-tested,
  bottom-tested, and frontend `for`-layout (`header -> body -> step -> header`) full unrolling without `swap_blocks`, and mid-exit constant-control
  loop unrolling with inter-iteration constant stack-slot forwarding (Zig `mem.readInt` / `blake3`). Measured inter-level forwarding/cleanup options
  across the 5,910-file corpus: (2A) running `sra`/`dse` once behind the last level (`+4 / +12 / +20 B`), (2B) full `SM_EARLY` rerun between levels
  (`-64 / -509 / -156 B`, `+0.3%` compile instructions), and (2C) a compact `SM_INTERLEVEL` SSA slice (`sccp`, `cprop`, `fold`, `stack_deref_fold`,
  `slot_const`, `copy_fwd`, `load_cse`, `load_combine`, `branch`, `phi_simplify`, `dce`: `-88 / -1,004 / -716 B` with faster `-O2` compile time),
  selecting 2C. Ported `ssa:loop_const_sim` to SSA form (`ssa_opt_loop_const_sim_ssa` in `source/opt/ssa/loop/loop_const_sim.c`) and retired its
  flat middle run (`FLAT_MIDDLE` in `test_ssa_ratchet.py` dropped `ssa:loop_const_sim`). Fixed five latent issues exposed along the way: per-`frame_obj`
  isolation on variable-offset reads in `dead_stores.c` (`kernel_eql` offset-table elimination), PHI-redefinition invalidation of `SDS_ROOT_PTR`
  roots in `dead_stores.c` (`532_unreachable_branches` under `TCC_SHUFFLE_BLOCKS=2`), CFG-chain single-pred walking in `ssa:load_combine`
  (`mem_eql_generic` under shuffled block layout), `dom_children` population inside `tcc_ir_cfg_compute_dominators`, zero-allocation stale-CFG
  refresh (`ssa_opt_refresh_cfg`) + all-`NOP` fallthrough block redirection in `cfg_edit.c`, and preserving full 32-bit register values across
  narrow-`btype` `ASSIGN`/`PHI` transfers in `loop_const_sim.c` and `early_unroll.c` (`212_fuzz` under `TCC_SHUFFLE_BLOCKS=7`). Measured against
  `feat/ssa-mid-dead-stores` (5,910 files / 23,372 compiles):
  - **Allocated bytes:** `-O0` `+0 B`, `-O1` `-630 B`, `-O2` `-16,183 B` (`-0.063%`), `-Os` `-12,659 B` (`0` status changes, `284` objects smaller
    vs `119` larger; cumulative across first 8 tasks: `-O1` `-21,046 B`, `-O2` `-40,696 B`, `-Os` `-32,726 B`). Every file growing by `> 100 B` is
    accounted for: `memcpy-a2/a4/a8.c` (`+128 B` out of ~`48 KB` at `-O1`/`-O2`/`-Os`, 1-trip alignment-check loop peeling across 8 combinations),
    `204_fuzz_entry_store_loop_overwrite.c-O1` (`+136 B`, constant-simulating a multi-trip checksum loop), `335_fuzz_slfwd_lea_deref_offset.c-O2`
    (`+176 B`, constant-simulating/unrolling `csmix`), and `199_fuzz_entry_store_forward_order.c-Os` (`+316 B`, early constant-trip loop fold under
    `-Os` register pressure).
  - **Executed instructions (QEMU `-O2`, 1,873 IR tests, 297 differing):** `93,490,678 -> 92,180,086` (`-1,310,592` instructions, `-1.402%`;
    `mibench_dijkstra` `-5.40%` / `-1,164,929`, `122_vla_reuse` `-2.56%`, `508_umaal_fusion` `-1.52%`, `mibench_sha` `-0.33%`,
    `bug_kernel_eql_slice` `-0.14%`).
  - **Compile cost (`perf stat instructions:u`, measured alone):** 300 IR tests: `-O0` `+0.00%`, `-O1` `+0.01%`, `-O2` `-0.30%` (`-14.18M`
    instructions), `-Os` `-0.26%` (`-12.53M` instructions); 120 loop/benchmark IR tests at `-O2`: `-0.74%` (`-32.71M` instructions).
  - **Correctness:** `test_qemu.py` (`11,054 passed`) and `test_gcc_torture_ir.py` (`11,309 passed`) with `TCC_TEST_FULL=1`, 4-seed
    `TCC_SHUFFLE_BLOCKS` (`1..4` + `7`), 3,000 O-level differential fuzz seeds (`0` divergent), x86_64 gate (`+2`, `0` regressed), golden IR
    (`23/23`), all 12 unit suites (`657` in `ssaopt`), frontend, asm, review cards, unity manifest, and selfhost suites all green.

### Step 6: empty the middle

66 flat passes run between the two constructions (`function_pipeline.c`, `engine/pipeline_table.c`), counted on `2026-12-21`:

| Group | Entries | Goes |
|---|---:|---|
| calls and symbol addresses | 3 | before SSA (`const_call_replace`, `switch_call_replace`); `symaddr_cse` into `ssa:gvn` |
| `propagation` | 12 | into `ssa:fold`, `ssa:vrp` (`known_bits`), `ssa:slot_const`; `global_init` (39 KB, the one that matters) first |
| fusion and addressing | 11 | behind SSA, unchanged; first check which SSA passes read their result |
| memory forwarding | 6 | into `ssa:load_cse` and `ssa:slot_const` |
| dead stores and cleanup | 19 | one dead-store pass in SSA; `byte_store_merge` and other target shapes behind SSA |
| 64-bit shapes and `select` | 15 | behind SSA, unchanged |

About 20 are target fusions that only move behind SSA; about 45 move into it or go. For each: switch it off with `scripts/pass_ablation.py`; one
that costs nothing is deleted, not ported. Six more passes run just before the second construction and three of them are the hard ones: `sra`
(3,309 lines), `sret_nrvo` (2,555), `param_home_fwd`. Moving `sra` ahead of early SSA alone was tried and made code larger (Phase 2.1), because
later passes expose aggregates; it is retried here, when those passes run in SSA.

- **`ssa-mid-calls` (done, `2026-12-28`):** Ablation confirmed all three passes pay (`const_call_replace`: `+3,681 B` `-O2`, `+3,248 B` `-Os`;
  `ssa:switch_call_replace`: `+3,340 B` `-O2`, `+3,324 B` `-Os`; `symaddr_cse`: `+42,454 B` `-O1`, `+42,840 B` `-O2`, `+43,272 B` `-Os`).
  Moved `const_call_replace` and `ssa:switch_call_replace` ahead of `run_ssa_prep_passes` (refreshing cached const/switch summaries on
  `ir_late_reopt_phase` recompiles); moved symbol-address value numbering and budgeted loop-free NCA hoisting (`>= 3` non-lval uses, call/loop
  barrier check for unbudgeted `< 3`-use addresses, direct lval accesses kept intact for TU-wide summaries) into `ssa:gvn` and deleted
  `flat/memory/symaddr_cse.c` (541 LOC); fixed a latent multi-def TEMP overwrite hazard in `cprop_symref_cse` and `ssa_opt_symref_operand_cse`
  exposed on `444_iv_ptr_walk_inner_loop.c`. Measured against `feat/ssa-rotate` (5,910 files / 23,372 compiles):
  - **Allocated bytes:** `-O0` `+0 B`, `-O1` `-386 B`, `-O2` `-21 B`, `-Os` `-66 B` (`0` status changes, `128` objects smaller vs `112` larger;
    only `20021120-1.c` `+104 B` and `20020402-2.c` `+136 B` exceed `+100 B`, both 28–32 global-variable stress tests trading literal loads for
    callee-saved frame push/pop or spills).
  - **Executed instructions (QEMU `-O2`, 25 benchmarks):** `20/25` byte-identical, `mibench_rijndael` `-69` (`-2.08%`), `mibench_dijkstra` `-3`
    (`-0.16%`), `444_iv_ptr_walk_inner_loop` `+0`, `bench_linked_list` `+1`, `443_licm_invariant_slot_read` `+2`.
  - **Compile cost (`perf stat instructions:u`, 300 IR tests):** `-O0` `-0.26%`, `-O1` `+0.25%`, `-O2` `+0.08%`, `-Os` `+0.10%`.
  - **Correctness:** 3,000 O-level differential fuzz seeds (`0` divergent), 4-seed `TCC_SHUFFLE_BLOCKS`, x86_64 gate, golden IR, unit (`616`
    tests in `ssaopt`), frontend, asm, and selfhost suites all green.
- **`ssa-mid-memory` (done, `2026-12-28`):** Ablated all six flat passes in `run_store_load_fwd_passes`: `local_addrof_const_fold` was 100% idle
  (`+0 B` across `-O1`/`-O2`/`-Os`) and dropped without porting; `param_addrof_const_fold` (`+48/+56/+56 B`), `invariant_global_load_hoist`
  (`+404/+412/+408 B`), `global_sl_fwd` (`+444/+1,280/+1,220 B`), `struct_copy_roundtrip_elim` (`+1,480/+1,480/+1,480 B`), and
  `copy_source_load_fwd` (`+7,464/+7,432/+7,444 B`) were folded into SSA. Taught `ssa:load_cse` to CSE `ASSIGN` global-deref operands, preserve
  global load/store state across `PURE`/`CONST` calls, rebuild stale dominators after intra-round branch folds, and forward writable-global copy
  reads (`lcse_copy_source_load_fwd`, using CFG dominance and SSA def-use demanded-bits / bitfield-RMW analysis, preserving `is_complex`/`ldbl`
  on LP64 x87 `long double` reads); taught `ssa:copy_fwd` (`cfw_self_copy`) to delete trivial self-copies left after round-trip forwarding; and
  taught `ssa:slot_const` + `ssa:dce` (`dce_dead_param_addr_stores`) to fold and clean up non-escaping `&param` stores via dominance. Removed
  `run_store_load_fwd_passes` (`ZZ_csfwd`, `ZZ_padrof`, `ZZ_ladrof`, `ZZ_gslfwd`, `ZZ_iglh`) and deleted `flat/memory/global_sl_fwd.c`,
  `flat/memory/copy_source_load_fwd.c`, and `flat/memory/invariant_global_load_hoist.c` (~1,813 LOC). Measured against `feat/ssa-mid-calls`
  (5,910 files / 23,372 compiles):
  - **Allocated bytes:** `-O0` `+0 B`, `-O1` `-5,373 B`, `-O2` `-5,267 B`, `-Os` `-4,765 B` (`0` status changes, `203` objects smaller vs `50`
    larger; zero files grow by `> 100 B`, largest growth `+84 B` on `postmod-1.c-O1`).
  - **Executed instructions (QEMU `-O2`, 1,873 IR tests):** `-2,003` instructions (`-0.019%` over differing objects).
  - **Compile cost (`perf stat instructions:u`, 300 IR tests):** `-O0` `-0.20%`, `-O1` `+0.32%`, `-O2` `+0.32%`, `-Os` `+0.31%`.
  - **Correctness:** 3,000 O-level differential fuzz seeds (`0` divergent), 4-seed `TCC_SHUFFLE_BLOCKS`, x86_64 gate (`+2` new passes, `0`
    regressed), golden IR (`23/23`), all 12 unit suites (`622` tests in `ssaopt`), frontend, asm, and selfhost suites all green.
- **`ssa-mid-target` (done, `2026-12-29`):** Moved `run_post_pipeline_passes`, `run_opt_pipeline`, `byte_store_merge`, `inplace_arith`,
  `global_base_share`, `memmove_to_indexed_stores`, and `run_post_ra_optimizations` behind `tcc_ir_opt_run_ssa_pipeline` via
  `tcc_ir_opt_run_post_ssa_passes(ir)` (preserving `-O0` `pack64_implicit` + `select` in `run_o0_post_pipeline_passes`, pre-existing
  `ssa:addr_reassoc` barrel-shift annotations, and `tcc_ir_known_ext` refresh before register allocation), removing all `ZZ2_*`,
  `compact_nops_pre_*`, and target-fusion pass markers from the flat middle. Taught `ssa:fold` unfused `(hi << k) | lo` (`k >= 32`) 64-bit
  half-pair rules; taught `tcc_ir_opt_stack_addr_simplify_ex` single-def constant-stack-offset chains and pre-`sra` explicit `LOAD` splitting;
  taught `ssa:stack_deref_fold`, `ssa:deref_indexed` (`GlobalSym` / `Addr[StackLoc]` bases with register indices), `arm_addreg_indexed`,
  `arm_mla_fusion`, `iv_analysis` / `iv_strength_reduction` (`SHL + ADD`), `licm` (`LOAD`, counting `VAR`, 3-operand invariant `MLA`),
  `ssa:decrement_to_carry` (two-quad pre-`inplace_arith` form), `dead_init_via_call` (`T*DEREF*`), and `ub_only_body_elide` (coalesced
  `phi_pinned` TEMP cycles) the unfused forms; and fixed three `TCC_SHUFFLE_BLOCKS` / diamond bugs exposed by the 4-seed shuffle (`func_has_label_addr`
  guard in `block_layout.c`/`ssa.c`, single-entry jump-following in `ssa:branch` FP/flag compare chains, and NOP-prefixed `else_start` target
  checks in `if_convert.c`). Measured against `feat/ssa-mid-memory` (5,910 files / 23,372 compiles):
  - **Allocated bytes:** `-O0` `+0 B`, `-O1` `-3,635 B`, `-O2` `-5,801 B`, `-Os` `-4,583 B` (`0` status changes, `1,740` objects smaller vs
    `1,280` larger; max growth `+236 B` on `683_post_ra_frame_reads.c` where eliminating `memcpy` in `swap` keeps two 120 B `.rodata` arrays
    referenced directly, `+200/+188/+166/+160 B` on `bug_packed_copy_unaligned.c-O2` / `structret.c` / `memset-chk.c-Os` /
    `bug_dead_sret_call_loop_carried.c-Os` from helpers shrinking below the post-opt auto-inline threshold, and `+152 B` on
    `182_init_copy_global_fwd_alu.c-Os` / `1124_complex_mul_pending_compare_scalar.c-O2/-Os` from explicit `LOAD` splitting on complex / 64-bit
    packed-bitfield `StackLoc` reads).
  - **Executed instructions (QEMU `-O2`, 1,873 IR tests, 816 differing):** `197,046,530 -> 196,867,358` (`-179,172` instructions, `-0.091%`;
    `mibench_crc32` `-12.12%`, `mibench_rijndael` `-2.73%`, `964_unroll_pointer_walk` `-2.70%`, `loop_shapes_s11..s16` ~`-2.4%`,
    `mibench_dijkstra` `-0.25%`).
  - **Compile cost (`perf stat instructions:u`, 300 IR tests):** `-O0` `-0.06%`, `-O1` `+1.13%`, `-O2` `+1.39%`, `-Os` `+1.40%`.
  - **Correctness:** 3,000 O-level differential fuzz seeds (`0` divergent), 4-seed `TCC_SHUFFLE_BLOCKS` (`1..4` + `7`), x86_64 gate, golden IR
    (`23/23`), all 12 unit suites, frontend, asm, and selfhost suites all green.

- **`ssa-mid-propagation` (done, `2026-12-29`):** `propagation_group` is gone; none of its twelve names is dumped between the two
  forms. `global_init`, `symref_prop` and `const_local_table` became `ssa:fold` / `ssa:slot_const` / `ssa:cprop` folds of constant
  objects; `known_bits` became the known-bits lattice of `ssa:vrp` (32-bit, low-32-of-64, per-block `StackLoc` slots, PHI meet and
  4-round loop-PHI induction; `fold_zext_imm` in `ssa:fold`); `ptr_local_fwd`, `const_var_prop`, `yf_promote` run in `ssa_prep`, and
  `tcc_ir_ssa_prepare` refreshes stale `addrtaken` (dropping dead `LEA`s) before every construction. `string_calls` and `mem_inline` run in
  `ssa_prep` (plus `ssa:mem_inline` in the main schedule, CFG-aware); `switch_collapse` became the uniform-arm collapse of `ssa:switch_fold`
  (constant PHI inputs compare equal, `SM_FB` too); `setif_fuse` became `ssa:branch` rules; `uninit_ub` moved to the end of `ssa_prep`.
  `switch_collapse.c` and `known_bits.c` (+ their unit tests and cards) are deleted. Bugs found on the way and fixed: `ssa:vrp` known bits
  of `_BitInt(8/16)` masks and of frames shared with nested functions; `ssa:rotate` not classifying `#0` `LOAD/STORE_INDEXED` and
  gathered indices; `STRUCT` `ctype_idx` lost in `cprop`/`load_cse` symref rewrites (x86_64); `ssa:slot_const` running
  `const_local_table` after a partial rewrite. Executed-instruction regressions it exposed, fixed: `gvn` symbol-address budget
  ignoring SSA temps past the interval table and hoisting `sym+k` beside a parked `sym` (`940_mem_helpers` spills); `ivsr` making a
  pointer walk for a scaled access before a mid-loop exit with a register bound (`kernel_eql`, +14%); `ssa:dce` keeping result-less
  calls to pure helpers (`__aeabi_dadd` in a loop of `338_fuzz`). Measured against `feat/ssa-mid-target` (5,910 files / 23,372 compiles):
  - **Allocated bytes:** `-O0` `+0 B`, `-O1` `-5,519 B`, `-O2` `-8,390 B`, `-Os` `-5,982 B` (`0` status changes, `598` objects smaller vs
    `326` larger). Files over `+100 B` are all `-Os` fuzz programs where `ssa_prep` now forwards `&local` stores earlier and the
    size-tuned register allocator spills one more value (`200_fuzz_nonloop_phi_coalesce` `+316 B` worst; their `-O2` builds shrink).
  - **Executed instructions (QEMU `-O2`, 1,873 IR tests, 325 differing):** `97,186,505 -> 97,150,447` (`-36,058`, `-0.037%`); largest
    remaining growth `bug_ll_shift_ptr_clobber` `+486` (`+1.7%`), `940_mem_helpers` `+5,657` (`+0.01%`).
  - **Compile cost (`perf stat instructions:u`, 300 IR tests):** `-O0` `-0.20%`, `-O1` `+1.22%`, `-O2` `+1.08%`, `-Os` `+1.07%`.
  - **Correctness:** `test_qemu.py` / `test_gcc_torture_ir.py` with `TCC_TEST_FULL=1`, 4-seed `TCC_SHUFFLE_BLOCKS`, 3,000 O-level
    differential fuzz seeds (`0` divergent), x86_64 gate (`+2`, `0` regressed), golden IR (`23/23`), all 12 unit suites (`629` in
    `ssaopt`), frontend, asm and selfhost suites all green.

- **`ssa-mid-dead-stores` (done, `2026-12-29`):** `run_dead_store_and_cleanup` and `late_cleanup_group` are gone; none of `escape_copy_call`,
  `dead_vla_struct`, `alloca_load_fwd`, `zero_vla`, `slot_const_store_fold`, `dse`, `dead_static_store`, `dead_local_slot`, `dead_lea_store`,
  `dead_temp_local`, `dead_pre_inf`, `ZZ_dead_init_via_call`, or `ZZ_late_cleanup_1` is dumped between the two SSA forms, and `CONSTRUCTIONS`
  ratcheted down on `unroll3` at `-O2` (`6 -> 5`). Ablation confirmed every pass in the group paid (`+60` to `+2,900 B`; whole `late_cleanup`
  `+6,155 / +6,066 / +6,139 B`). Built one unified backward dataflow dead-store pass across CFG blocks (`source/opt/ssa/dce/dead_stores.c`,
  `dce_unified_dead_stores` + `dce_call_result`, with $O(1)$ hashed/indexed roots and exact elementary byte-interval bitsets) covering anonymous
  listed and unlisted `StackLoc` frame objects, `TEMP_LOCAL` slots, `VAR` and `PARAM` homes, global symbols/section offsets (including end-of-TU
  `ir_late_reopt_phase` `tu_no_readers` static globals and block-copy writes), single-def/stable-`PARAM` pointer stores, `BLOCK_COPY`,
  `memset`/`memcpy`/`memmove`, `pure_via_sret` buffers (refreshing `tcc_ir_analyze_pure_via_sret` on late recompiles), and `FuncWriteSummary`
  callee must-write kills. Ported order-independent SSA VLA cleanup (`dead_vla_struct`, `alloca_load_fwd`, CFG-aware `zero_vla`) and CFG-aware
  `dce_dead_pre_inf` (`source/opt/ssa/dce/vla_inf_dce.c`), plus partial constant sub-word store folding (`sc_fold_partial_const_stores` in
  `ssa:slot_const`); moved `escape_copy_call` behind SSA (keeping it on the `-O0` path for `+0 B` `-O0` parity), kept `global_deref_cse` +
  `bitfield_unit_narrow` right after `run_early_ssa_stage` so `20040629-1` interprocedural const cascades and main-SSA bitfield GVN both fire,
  and swept dead address temps via `tcc_ir_dead_def` after pre-SSA `sra` so `param_home_fwd` keeps promoting loop-invariant parameter homes.
  Deleted 9 flat `.c` files (`flat/memory/{dse,dead_init_via_call,dead_lea_store,dead_local_slot,dead_static_store,dead_temp_local,slot_const_store_fold}.c`,
  `flat/dce/{dead_vla,zero_vla_elim}.c`) plus their 3 standalone flat unit test files and review cards (~8,565 net LOC removed). Measured against
  `feat/ssa-mid-propagation` (5,910 files / 23,372 compiles):
  - **Allocated bytes:** `-O0` `+0 B`, `-O1` `-4,843 B`, `-O2` `-4,814 B`, `-Os` `-4,533 B` (`0` status changes, `706` objects smaller vs `292`
    larger; cumulative across first 7 tasks: `-O1` `-20,416 B`, `-O2` `-24,513 B`, `-Os` `-20,067 B`). Only 3 files grow by `> 100 B`:
    `pr86637-2.c` (`+128 B` `-O2`, `+120 B` `-Os`, where `dead_stores.c` preserves non-static global writes `rm`/`qq` entering non-returning
    infinite loops), `bug_regpair_guard_head_combo.c-O2` (`+112 B`, `-92` QEMU insns), and `335_fuzz_slfwd_lea_deref_offset.c-Os` (`+104 B`,
    `-6` QEMU insns at `-O2`).
  - **Executed instructions (QEMU `-O2`, 1,873 IR tests, 204 differing):** `14,465,321 -> 14,482,806` (`+17,485`, `+0.121%`); excluding one
    extra 8-byte spill in `main()`'s `64 x 64` verification harness of `508_umaal_fusion.c` (`+20,475`, `+1.11%`, all UMAAL helpers
    byte-identical), net `-2,990` instructions faster across the other 203 differing programs (`641_sret_nrvo_merge` `-1,272`,
    `976_cmp_imm_adjust` `-899`, `538_const_local_table_zero_fill` `-839`, `977_bfx_of_shift` `-594`, `loop_shapes_s11..s16` `-239..-253` each,
    `loop_shapes_entry` `-20`).
  - **Compile cost (`perf stat instructions:u`, 300 IR tests):** `-O0` `-0.35%`, `-O1` `+3.97%`, `-O2` `+3.83%`, `-Os` `+3.79%` (dual-schedule
    `SM_BOTH` cost until Step 7 drops the second construction).
  - **Correctness:** `test_qemu.py` (`11,054 passed`) and `test_gcc_torture_ir.py` (`11,309 passed`) with `TCC_TEST_FULL=1`, 4-seed
    `TCC_SHUFFLE_BLOCKS`, 3,000 O-level differential fuzz seeds (`0` divergent), x86_64 gate (`+2`, `0` regressed), golden IR (`23/23`), all 12
    unit suites (`643` in `ssaopt`), frontend, asm, review cards, unity manifest, and selfhost suites all green.

- **`ssa-mid-aggregates` (done, `2026-12-30`):** Moved all six aggregate and memory-init middle passes — `sret_nrvo`, `sra`, `param_home_fwd`,
  and `ssa:mem_init` (`block_copy_init`, `small_memset_to_store`, `small_global_memset_to_store`) — ahead of `run_early_ssa_stage` (after
  `tcc_ir_refresh_stale_var_addrtaken` + `tcc_ir_opt_stack_addr_simplify` so non-escaping local aggregates promote cleanly, running
  `ssa:mem_init` right after `param_home_fwd` at `-O1+` so `sret_nrvo` and `sra` act on `memset + STOREs` first and right after
  `run_ssa_prep_passes` at `-O0` for `+0 B` `-O0` parity), removing all six entries from `FLAT_MIDDLE` in `test_ssa_ratchet.py`. Taught
  pre-SSA `sra`, `sret_nrvo` (`nrvo_arg_kind` / `nrvo_lower_fills`), `param_home_fwd` (`LOAD -> ASSIGN`), and `stack_addr_fold` pre-SSA
  `VAR`/`STORE` forms, and hardened `sra` to record narrow field signedness on loads rather than stores (`950628-1`) and `block_copy_init` to
  stop constant-store merging at unmarked backward `JUMPIF` loop targets. Taught `ssa:slot_const` + `stack_resolve` to read relocation-free
  constant bytes out of `.rodata` `BLOCK_COPY` images and merge partial constant sub-word stores into earlier 32-bit word stores across both
  frame and single-base pointer roots (`frame == 0` included); taught `const_local_table` (`clt_bci_copy`) to redirect address-read constant
  local tables already lowered to `BLOCK_COPY` directly to `.rodata`; taught `ssa:load_cse` (`sstore_narrow_reload_at`) to forward narrow
  8/16-bit pointer/global loads via `UBFX`/`SBFX` from available 32-bit word loads; taught `ssa:cprop` narrow-to-`INT32`-to-narrow truncation
  elision and `ssa:fold` demanded-bits `BFI` simplifications; added isolated recorded frame-object 32-bit word slot tracking to
  `ssa:loop_const_sim` (`SLCS_MAX_MEM = 16`); and fixed three latent bugs exposed on the corpus (`ssa:sccp` constant-PHI consumer folding,
  `ssa_opt_needed_vinfo_cap` using `ssa->next_ssa_vreg`, and `ir_codegen_before_ret_peephole`'s missing `li->end != (uint32_t)j` / `phi_pinned`
  guard when `ra:branch_thread` + `ra:return_sink` leave a multi-def return temp live inside a loop). Measured against `feat/ssa-early-unroll`
  (5,910 files / 23,372 compiles):
  - **Allocated bytes:** `-O0` `+0 B`, `-O1` `-611 B`, `-O2` `-3,670 B`, `-Os` `-4,482 B` (`0` status changes, `404` objects smaller vs `266`
    larger; cumulative across first 9 tasks: `-O1` `-21,657 B`, `-O2` `-44,366 B`, `-Os` `-37,208 B`). Only 2 files grow by `> 100 B`:
    `443_licm_invariant_slot_read.c-O2` (`+268 B`, `-O2` 8x unroll speedup `-279` QEMU insns / `-1.65%`, `+0 B` at `-O1`/`-Os`) and
    `20040709-1.c` (`+528 / +452 / +472 B` across ~25 macro-instantiated `test*` struct-passing functions, ~`18 B/fn`).
  - **Executed instructions (QEMU `-O2`, 1,873 IR tests, 322 differing):** `33,896,228 -> 33,741,228` (`-155,000` instructions, `-0.457%`;
    `bug_kernel_slice_scan` `-46,762` / `-0.43%`, `bug_mem_eql_entry_shape` `-43,455` / `-3.44%`, `bug_kernel_eql_slice` `-36,423` / `-1.14%`,
    `421_fp_conformance` `-10,390`, `504_sra_wide_doubleword_fields` `-3,563` / `-4.16%`, `263_fuzz` `-26.71%`, `395_fuzz` `-24.11%`).
  - **Compile cost (`perf stat instructions:u`, 300 IR tests, measured alone):** `-O0` `-0.18%`, `-O1` `+0.17%`, `-O2` `+0.19%`, `-Os` `+0.18%`.
  - **Correctness:** `test_qemu.py` (`11,054 passed`) and `test_gcc_torture_ir.py` (`11,309 passed`) with `TCC_TEST_FULL=1`, 4-seed
    `TCC_SHUFFLE_BLOCKS` (`1..4` + `7`), 3,000 O-level differential fuzz seeds (`0` divergent), x86_64 gate, golden IR (`23/23`), all 12 unit
    suites (`666` in `ssaopt`), frontend, asm, review cards, unity manifest, and selfhost suites all green.

### Step 7: drop the second construction (done)

`run_early_ssa_stage` hands its `cfg` and `ssa` to `tcc_ir_opt_run_ssa_pipeline`; the two schedules (`SM_EARLY`, `SM_MAIN`) become one. The fallback in
`regalloc_entry.c`, which builds SSA itself, stays for `-O0` with inline `asm` and for debugging. Functions with a computed goto or an
`asm goto` join here, or keep today's path for good if they do not pay.

- **`ssa-one-form` (done, `2026-12-31`):** Emptied `FLAT_MIDDLE` (`FLAT_MIDDLE = ()` in `test_ssa_ratchet.py`) and removed both the middle SSA
  deconstruction and the second SSA construction: every function at `-O1`, `-O2`, and `-Os` enters SSA once (`CONSTRUCTIONS = (1, 1, 1)`
  everywhere in `test_ssa_ratchet.py`, `ssa_rename` dumped once per function) and exits SSA once in `regalloc_entry.c`, while preserving the
  fallback SSA construction in `regalloc_entry.c` for `-O0` with inline `asm` and `TCC_DISABLE_PASS=ssa:early`. Unified `SM_EARLY` (`SM_PRELOOP`)
  and `SM_MAIN` in `source/opt/ssa/engine/driver.c` with persisted `SsaRun` dirty-tracking (`run_gen`, `clean_at[64]`) on `IRSSAState`: loop-free
  functions bypass the early pre-loop round and run one unified sweep (`ssa_finish_first_uncompacted_sweep` running `ssa:reroll`, NOP/temp
  compaction, and post-GVN compare-load / bitfield-unit-narrow exposures before `ssa:target_gens`), while functions with loops reuse their live
  `cfg`, `ssa`, and `SsaRun` directly across loop transforms into the post-loop fixpoint. Added `tcc_ir_compact_vars` before out-of-SSA liveness,
  $O(N)$ `tcc_ir_opt_jumpif_invert`, unpadded fallthrough normalization in `ssa_edit_preheader`, block-order-independent `gvn_try_pure_call` for
  SSA-stable arguments, identity-move tracking in `ir_codegen_cmp0_fuses`, and `irop_is_ldouble` accessors for `TCC_IR_SMALL_QUAD` native builds.
  Deleted retired `source/opt/flat/loop/iv_analysis.c`, `loop_eliminate.c`, `loop_unroll.c`, `const_sim.c`, `source/opt/include/opt_loop_const_sim.h`,
  `source/opt/ssa/loop/loop_unroll.c`, and `tests/unit/arm/armv8m/test_opt_loop_const_sim.c` (`-11,103` net LOC removed, `-8,768 B` compiler `.text`).
  - **Computed goto and `asm goto` decision:** Measured across all `54` computed-goto IR tests (`30,938 B -> 30,750 B`, `-188 B` at `-O2`,
    `CONSTRUCTIONS == 1` at `-O1`/`-O2`/`-Os`) and all `41` `asm goto` IR tests (`17,682 B -> 17,704 B`, `+22 B` at `-O2`, `CONSTRUCTIONS == 1`
    at `-O1`/`-O2`/`-Os`). Decision: both join the single-SSA path (built once in `tcc_ir_ssa_prepare`, optimized through the unified SSA scalar,
    memory, and DCE schedule, deconstructed once in `regalloc_entry.c`), while block-reordering and loop-cloning passes keep their
    `func_has_label_addr || cfg->label_block || func_has_asm_goto` refusal because `&&label` values and `asm goto` labels carry implicit edges.
  - **Step 7 §5 gates against `feat/ssa-unroll-late` (`6430f8da1e`, 5,910 files / 23,372 compiles; physical RP2350 hardware board cycles not
    measured in this session):**
    - **Compile cost (`perf stat instructions:u`, 300 IR tests, measured alone):** `-O0` `-0.00%` (`-0.11M`), `-O1` `-8.67%` (`-451.92M`),
      `-O2` `-8.63%` (`-463.03M`), `-Os` `-8.46%` (`-454.28M`).
    - **Allocated bytes:** `-O0` `+0 B`, `-O1` `-8,393 B`, `-O2` `-6,169 B`, `-Os` `-7,195 B` (`0` status changes, `1,073` objects smaller vs
      `933` larger). Every file growing by `> 100 B` is accounted for: `bug_ra_loop_split_param_counter.c` (`+320 / +320 / +316 B`, `parse_args`
      auto-inlining `listfile` after single-SSA shrinks it), `bug_inline_struct_return_member_arg.c` (`+308 / +312 / +312 B`, `main` unrolling its
      constant struct-return verification loop), `961126-1.c` (`+256 B`, single-SSA constant-loop unrolling/threading),
      `292_fuzz_move_coalesce_shared_reg_bitmap.c-O2` (`+248 B`, `-O2` loop unroll saving `-168` QEMU insns / `-1.65%`, `+0 B` at `-O1`/`-Os`),
      and `bug_far_spill_scratch_push_sp_bias.c` (`+228 B` at `-O2`/`-Os`, far-spill slot ordering across the 12-bit Thumb-2 offset boundary in a
      150-variable spill stress test; `-560 B` standalone `.text`).
    - **Executed instructions (QEMU `-O2`, 1,873 IR tests, 690 differing):** `230,784,566 -> 230,886,546` (`+101,980`, `+0.044%`; excluding one
      `main()` verification-harness spill in `bug_overflow_builtins_mixed_operand_types.c` `+125,246`, net `-23,266` instructions faster across the
      other 689 differing tests: `bug_dtc_exit_redef_after_loop` `-52,618` / `-3.23%`, `mibench_dijkstra` `-20,366` / `-0.10%`,
      `508_umaal_fusion` `-16,238` / `-0.88%`, `940_mem_helpers` `-16,199`, `bug_prep_entry_store_retired` `-10,109` / `-27.76%`,
      `996_dtz_limit_over_int32` `-10,007` / `-9.70%`, `893_inline_readonly_wrapper` `-8,398`, `bench_bubble_sort` `-1,896` / `-5.73%`).
  - **End-to-end single-SSA summary against pre-`ssa-cfg-edit` baseline (`origin/mob` `60bc2f0d7b`):**
    - **Compile cost (`perf stat instructions:u`, 300 IR tests):** `-O0` `-0.21%` (`-6.82M`), `-O1` `-0.49%` (`-23.41M`),
      `-O2` `-0.90%` (`-44.76M`), `-Os` `-0.60%` (`-29.87M`) — faster than baseline at every optimization level.
    - **Allocated bytes (5,910 files / 23,372 compiles):** `-O0` `+0 B`, `-O1` `-30,344 B`, `-O2` `-50,033 B`, `-Os` `-44,123 B` (`0` status
      changes, `3,307` objects smaller vs `2,537` larger).
    - **Executed instructions (QEMU `-O2`, 1,873 IR tests, 1,142 differing):** `248,411,564 -> 242,183,079` (`-6,228,485` instructions, `-2.507%`;
      `940_mem_helpers` `-2,189,676`, `893_inline_readonly_wrapper` `-859,975`, `bug_kernel_slice_scan` `-733,869`, `mibench_dijkstra` `-659,742`
      / `-3.13%`, `mibench_stringsearch` `-630,607` / `-16.51%`, `122_vla_reuse` `-400,006`, `904_decrement_to_carry` `-317,993`,
      `mibench_crc32` `-102,301` / `-12.12%`, `mibench_rijndael` `-41,125` / `-7.43%`, `mibench_sha` `-16,608` / `-2.68%`).
    - **Peak memory (`TCC_IS_NATIVE` / `TCC_IR_SMALL_QUAD=1` at `-O2` on largest self-host TUs):** `12,996 kB -> 12,752 kB` (`-1.88%`, well within
      the 5% budget; `236/236` `opt+ir` TUs compile cleanly under `TCC_IS_NATIVE`).
    - **Correctness:** `test_qemu.py` (`11,054 passed`) and `test_gcc_torture_ir.py` (`11,309 passed`) with `TCC_TEST_FULL=1`, 4-seed
      `TCC_SHUFFLE_BLOCKS` (`1..4`, `1,887` QEMU + `3,771` GCC torture at `-O2` per seed), 3,000 O-level differential fuzz seeds (`0` divergent),
      `test_sanitize.py` (`41/41`), x86_64 gate, golden IR (`23/23`), all 12 unit suites, TIR verifier, frontend (`400`), asm (`233`), review
      cards, unity manifest, and selfhost suites all green.

## 5. What every step must pass

1. **Correct:** `make test-ir` at all levels with `TCC_TEST_FULL=1`, unit, golden, asm, frontend, `make test-selfhost`, the x86_64 gate,
   `diff_olevels.py` over 3,000 seeds; the shuffle with four seeds over `test_qemu.py` and `test_gcc_torture_ir.py`.
2. **Fast code:** instructions executed (QEMU) over every program whose object differs. Steps 2 to 4 also need cycles on the RP2350, through
   `scripts/rig/boards.py run`: the three programs named in step 2, `mibench_sha`, bubble sort, `443` and `277`.
3. **Size:** allocated bytes at `-O1`/`-O2`/`-Os` (`pass_ablation.py --against`); every file that grows by more than 100 B is explained.
4. **Compile time:** instructions over the whole corpus, measured alone. `-O0` unchanged; `-O1` and up may cost more within a step, not at step 7.
5. **Memory:** peak of the native `tcc` on the largest functions of the self-host. SSA lives longer than now, and the device has little; this has
   not been measured yet, so step 1 records the baseline.

## 6. Risks

| Risk | Answer |
|---|---|
| A pass counts on the order of the blocks | the shuffle, extended to the late stage in step 1 |
| Later loop passes miss a loop because its shape changed | steps 2 to 4 replace a whole family each; the flat pass is deleted only when it finds nothing |
| More copies at the end of SSA (a rotated loop has phis at `B` and `E`) | executed instructions and `test_codegen_asm.py`; coalescing in `ssa_deconstruct_coalesce_copies` |
| Fewer instructions but more cycles | the board gate of step 2 |
| Names and operands grow without compaction | `tcc_ir_compact_temps` once before register allocation; peak memory in 5.5 |
| Wrong code the old order was hiding | it happened in every phase so far: one pass at a time, a regression test for each |

## 7. Order and stopping points

Steps 1 and 2a prove or refute the design: if 2a cannot match the flat passes, stop there and keep the flat loop passes. Steps 3 and 4 depend
on 2 only for the shape of the loop; step 5 depends on 1 alone and may come earlier. Step 7 needs all of 2 to 6. The compiler can be delivered after
every step.
