/*
 *  TCC Optimizer - Per-Function Optimization Pipeline
 *
 *  Target-independent optimization passes for a single function's IR, from
 *  propagation through the post-pipeline cleanups.  Register allocation and
 *  codegen preparation are the backend's job, driven by gen_function
 *  (source/backend/generators/); see function_pipeline.h.
 *
 *  Copyright (c) 2026 Mateusz Stadnik
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#include "tcc.h"
#include "source/ir/core.h"
#include "source/opt/include/opt.h"
#include "source/opt/include/opt_xform.h"
#include "source/opt/include/opt_utils.h"
#include "source/opt/include/opt_engine.h"
#include "source/opt/include/opt_pipeline.h"
#include "source/opt/include/opt_gens_fusion.h"
#include "opt/flat/bool.h"
#include "opt/flat/call_result.h"
#include "opt/flat/if_convert.h"
#include "opt/flat/narrow_store.h"
#include "opt/flat/indexed_chain.h"
#include "opt/flat/pair_reorder.h"
#include "opt/flat/disp.h"
#include "opt/flat/var_tmp_fwd.h"
#include "tccir.h"
#include "source/opt/include/licm.h"
#include "source/opt/include/opt_loop_utils.h"
#include "source/opt/ssa/include/ssa_opt.h"
#include "source/opt/ssa/memory/load_cse.h"
#include "opt/ssa/cprop.h"
#include "opt/ssa/fold.h"
#include "opt/ssa/branch.h"
#include "source/ir/cfg.h"
#include "source/ir/ssa.h"

#include "function_pipeline.h"

#include <string.h>

#ifdef CONFIG_TCC_DEBUG
#define DUMP_IR_AFTER_PASS(ir, name) tcc_ir_dump_after_pass(ir, name)
#else
#define DUMP_IR_AFTER_PASS(ir, name) ((void)0)
#endif

/* What SSA construction cannot see through: a value behind `&local`, a deref of
 * a stack slot.  Resolving these once, before the only SSA construction, lets
 * the SSA passes do folding that flat passes did afterwards. */
static void run_ssa_prep_passes(TCCIRState *ir)
{
  if (!ir || !tcc_state || tcc_ir_opt_pass_disabled("ssa_prep"))
    return;
  if (TCC_OPT(tcc_state, optimize) < 1) {
    tcc_ir_opt_mem_inline(ir);
    tcc_ir_opt_compact_nops(ir);
    return;
  }
  IROptCtx ctx;
  tcc_ir_opt_ctx_init(&ctx, ir);
  tcc_ir_opt_run_group(&ctx, &ssa_prep_group);
  tcc_ir_opt_ctx_free(&ctx);
  tcc_ir_opt_compact_nops(ir);
  DUMP_IR_AFTER_PASS(ir, "ssa_prep");
}

static void run_early_ssa_finish_last(IRSSAOptCtx *ectx, int *key, int key_n, int did_unroll)
{
  TCCIRState *ir = ectx->ir;
  int did_rotate = 0;
  int did_licm = 0;
  int did_ivsr = 0;
  int did_lge = 0;
  int did_fie = 0;
  int did_reroll = 0;
  int did_pu = 0;
  const int has_loops = ssa_opt_cfg_has_loop(ectx->cfg);
  ectx->is_early = 0;
  if (has_loops && !tcc_ir_opt_pass_disabled("ssa:rotate")) {
    did_rotate = ssa_opt_rotate(ectx);
    DUMP_IR_AFTER_PASS(ir, "ssa:rotate");
    if (did_rotate) {
      if (TCC_OPT(tcc_state, opt_const_prop)) {
        if (!tcc_ir_opt_pass_disabled("ssa:sccp"))
          ssa_opt_sccp(ectx);
        if (!tcc_ir_opt_pass_disabled("ssa:cprop"))
          ssa_opt_cprop(ectx);
        if (!tcc_ir_opt_pass_disabled("ssa:fold"))
          ssa_opt_fold(ectx);
        if (!tcc_ir_opt_pass_disabled("ssa:branch"))
          ssa_opt_branch(ectx);
        if (!tcc_ir_opt_pass_disabled("ssa:phi_simplify"))
          ssa_opt_phi_simplify(ectx);
        if (!tcc_ir_opt_pass_disabled("ssa:cprop"))
          ssa_opt_cprop(ectx);
        ssa_opt_dce_light(ectx);
        if (!ssa_opt_refresh_cfg(ectx))
          tcc_ir_ssa_opt_rebuild(ectx);
      }
    }
  } else {
    DUMP_IR_AFTER_PASS(ir, "ssa:rotate");
  }
  if (has_loops && TCC_OPT(tcc_state, opt_licm) && !tcc_ir_opt_pass_disabled("ssa:licm")) {
    TCC_PASS_TIMED(did_licm, "ssa:licm", ssa_opt_licm(ectx));
    if (did_licm > 0) {
      if (TCC_OPT(tcc_state, opt_const_prop)) {
        if (!tcc_ir_opt_pass_disabled("ssa:cprop"))
          ssa_opt_cprop(ectx);
        if (!tcc_ir_opt_pass_disabled("ssa:fold"))
          ssa_opt_fold(ectx);
        if (!tcc_ir_opt_pass_disabled("ssa:branch"))
          ssa_opt_branch(ectx);
        if (!tcc_ir_opt_pass_disabled("ssa:phi_simplify"))
          ssa_opt_phi_simplify(ectx);
        if (!tcc_ir_opt_pass_disabled("ssa:cprop"))
          ssa_opt_cprop(ectx);
      }
      ssa_opt_dce_light(ectx);
      if (!ssa_opt_refresh_cfg(ectx))
        tcc_ir_ssa_opt_rebuild(ectx);
      if (!tcc_ir_opt_pass_disabled("ssa:rotate")) {
        int did_rot_post = ssa_opt_rotate(ectx);
        if (did_rot_post) {
          did_rotate += did_rot_post;
          if (TCC_OPT(tcc_state, opt_const_prop)) {
            if (!tcc_ir_opt_pass_disabled("ssa:sccp"))
              ssa_opt_sccp(ectx);
            if (!tcc_ir_opt_pass_disabled("ssa:cprop"))
              ssa_opt_cprop(ectx);
            if (!tcc_ir_opt_pass_disabled("ssa:fold"))
              ssa_opt_fold(ectx);
            if (!tcc_ir_opt_pass_disabled("ssa:branch"))
              ssa_opt_branch(ectx);
            if (!tcc_ir_opt_pass_disabled("ssa:phi_simplify"))
              ssa_opt_phi_simplify(ectx);
            if (!tcc_ir_opt_pass_disabled("ssa:cprop"))
              ssa_opt_cprop(ectx);
            ssa_opt_dce_light(ectx);
            if (!ssa_opt_refresh_cfg(ectx))
              tcc_ir_ssa_opt_rebuild(ectx);
          }
        }
      }
    }
  }
  DUMP_IR_AFTER_PASS(ir, "ssa:licm");
  if (has_loops && TCC_OPT(tcc_state, opt_iv_strength_red) &&
      !tcc_ir_opt_pass_disabled("ssa:iv_strength_reduction")) {
    TCC_PASS_TIMED(did_ivsr, "ssa:iv_strength_reduction", ssa_opt_iv_strength(ectx));
    if (did_ivsr > 0) {
      if (TCC_OPT(tcc_state, opt_const_prop)) {
        if (!tcc_ir_opt_pass_disabled("ssa:cprop"))
          ssa_opt_cprop(ectx);
        if (!tcc_ir_opt_pass_disabled("ssa:fold"))
          ssa_opt_fold(ectx);
        if (!tcc_ir_opt_pass_disabled("ssa:phi_simplify"))
          ssa_opt_phi_simplify(ectx);
        if (!tcc_ir_opt_pass_disabled("ssa:cprop"))
          ssa_opt_cprop(ectx);
      }
      ssa_opt_dce_light(ectx);
      if (!ssa_opt_refresh_cfg(ectx))
        tcc_ir_ssa_opt_rebuild(ectx);
    }
  }
  DUMP_IR_AFTER_PASS(ir, "ssa:iv_strength_reduction");
  if (has_loops && TCC_OPT(tcc_state, optimize) >= 1 &&
      !tcc_ir_opt_pass_disabled("ssa:loop_guard_elim")) {
    TCC_PASS_TIMED(did_lge, "ssa:loop_guard_elim", ssa_opt_loop_guard_elim(ectx));
    if (did_lge > 0) {
      if (TCC_OPT(tcc_state, opt_const_prop) && !tcc_ir_opt_pass_disabled("ssa:cprop"))
        ssa_opt_cprop(ectx);
      ssa_opt_dce_light(ectx);
      if (!ssa_opt_refresh_cfg(ectx))
        tcc_ir_ssa_opt_rebuild(ectx);
    }
  }
  DUMP_IR_AFTER_PASS(ir, "ssa:loop_guard_elim");
  if (has_loops && TCC_OPT(tcc_state, optimize) >= 1 && TCC_OPT(tcc_state, opt_const_prop) &&
      !tcc_ir_opt_pass_disabled("ssa:first_iter_exit")) {
    TCC_PASS_TIMED(did_fie, "ssa:first_iter_exit", ssa_opt_first_iter_exit(ectx));
    if (did_fie > 0) {
      ssa_opt_cprop(ectx);
      ssa_opt_dce_light(ectx);
      if (!ssa_opt_refresh_cfg(ectx))
        tcc_ir_ssa_opt_rebuild(ectx);
    }
  }
  DUMP_IR_AFTER_PASS(ir, "ssa:first_iter_exit");
  if (TCC_OPT(tcc_state, opt_reroll) &&
      !tcc_ir_opt_pass_disabled("ssa:reroll")) {
    TCC_PASS_TIMED(did_reroll, "ssa:reroll", ssa_opt_reroll(ectx));
  }
  if (ectx->ssa)
    ectx->ssa->did_reroll = 1;
  DUMP_IR_AFTER_PASS(ir, "ssa:reroll");
  if ((has_loops || did_reroll > 0) &&
      TCC_OPT(tcc_state, opt_loop_unroll) && TCC_OPT(tcc_state, opt_unroll_loops) &&
      TCC_OPT(tcc_state, optimize) >= 2 && !TCC_OPT(tcc_state, optimize_size) &&
      !tcc_ir_opt_pass_disabled("ssa:loop_unroll_partial")) {
    TCC_PASS_TIMED(did_pu, "ssa:loop_unroll_partial", ssa_opt_loop_unroll_partial(ectx));
    if (did_pu > 0) {
      if (TCC_OPT(tcc_state, opt_const_prop)) {
        if (!tcc_ir_opt_pass_disabled("ssa:cprop"))
          ssa_opt_cprop(ectx);
        if (!tcc_ir_opt_pass_disabled("ssa:fold"))
          ssa_opt_fold(ectx);
        if (!tcc_ir_opt_pass_disabled("ssa:phi_simplify"))
          ssa_opt_phi_simplify(ectx);
        if (!tcc_ir_opt_pass_disabled("ssa:cprop"))
          ssa_opt_cprop(ectx);
      }
      ssa_opt_dce_light(ectx);
      if (!ssa_opt_refresh_cfg(ectx))
        tcc_ir_ssa_opt_rebuild(ectx);
    }
  }
  DUMP_IR_AFTER_PASS(ir, "ssa:loop_unroll_partial");
  if (did_rotate || did_licm > 0 || did_ivsr > 0 ||
      did_lge > 0 || did_fie > 0 || did_reroll > 0 || did_pu > 0) {
    if (ectx->ssa)
      ectx->ssa->run_gen++;
  }
  if ((did_rotate || did_unroll || did_licm > 0 || did_ivsr > 0 ||
       did_lge > 0 || did_fie > 0 || did_reroll > 0 || did_pu > 0) && !key)
    ssa_opt_lay_out_ssa(ectx);
  IRCFG *cfg = ectx->cfg;
  IRSSAState *ssa = ectx->ssa;
  tcc_ir_ssa_opt_free(ectx);
  ir->held_ssa_cfg = cfg;
  ir->held_ssa = ssa;
  ir->held_shuffle_key = key;
  ir->held_shuffle_key_n = key_n;
  DUMP_IR_AFTER_PASS(ir, "ssa:early");
}

#define EARLY_UNROLL_LEVELS 5
static void run_early_ssa_stage(TCCIRState *ir)
{
  IRCFG *cfg = NULL;
  IRSSAState *ssa = NULL;
  ir->clt_done = 0;
  ir->held_ssa_unopt = 0;
  if (!ir || !tcc_state || TCC_OPT(tcc_state, optimize) < 1 || tcc_ir_opt_pass_disabled("ssa:early"))
    return;

  int key_n = 0, *key = ssa_opt_shuffle_blocks(ir, &key_n);
  if (!key && TCC_OPT(tcc_state, opt_jump_threading) && !tcc_ir_opt_pass_disabled("ssa:cfg_cleanup")) {
    tcc_ir_opt_jumpif_invert(ir, 0);
    tcc_ir_opt_eliminate_fallthrough(ir);
  }
  tcc_ir_opt_compact_nops(ir);
  if (!tcc_ir_ssa_prepare(ir, &cfg, &ssa)) {
    tcc_free(key);
    return;
  }
  ssa->has_shuffle = (key != NULL);

  /* Loop-free functions have nothing to unroll, rotate, LICM, or strength-
   * reduce: hand (cfg, ssa) straight to the single unified SSA pass schedule
   * in tcc_ir_opt_run_ssa_stage (which runs ssa:reroll post-propagation). */
  if (!ssa_opt_cfg_has_loop(cfg)) {
    DUMP_IR_AFTER_PASS(ir, "ssa:rotate");
    DUMP_IR_AFTER_PASS(ir, "ssa:licm");
    DUMP_IR_AFTER_PASS(ir, "ssa:iv_strength_reduction");
    DUMP_IR_AFTER_PASS(ir, "ssa:loop_guard_elim");
    DUMP_IR_AFTER_PASS(ir, "ssa:first_iter_exit");
    DUMP_IR_AFTER_PASS(ir, "ssa:loop_unroll_partial");
    ssa->uncompacted = 1;
    ir->held_ssa_cfg = cfg;
    ir->held_ssa = ssa;
    ir->held_shuffle_key = key;
    ir->held_shuffle_key_n = key_n;
    ir->held_ssa_unopt = 1;
    DUMP_IR_AFTER_PASS(ir, "ssa:early");
    return;
  }

  IRSSAOptCtx ectx;
  tcc_ir_ssa_opt_init(&ectx, ir, ssa, cfg);
  tcc_ir_opt_run_ssa_early_ctx(&ectx);

  int did_any_unroll = 0;
  if (TCC_OPT(tcc_state, opt_loop_unroll)) {
    for (int level = 0; level < EARLY_UNROLL_LEVELS && ssa_opt_cfg_has_loop(ectx.cfg); level++) {
      int lcs_ch = 0, eu_ch = 0;
      ectx.is_early = 1;
      if (!tcc_ir_opt_pass_disabled("ssa:loop_const_sim")) {
        TCC_PASS_TIMED(lcs_ch, "ssa:loop_const_sim", ssa_opt_loop_const_sim_ssa(&ectx));
        if (lcs_ch > 0)
          DUMP_IR_AFTER_PASS(ir, "ssa:loop_const_sim");
      }
      if (!tcc_ir_opt_pass_disabled("ssa:early_unroll")) {
        TCC_PASS_TIMED(eu_ch, "ssa:early_unroll", ssa_opt_early_unroll_ssa(&ectx));
        if (eu_ch > 0)
          DUMP_IR_AFTER_PASS(ir, "ssa:early_unroll");
      }
      if (!lcs_ch && !eu_ch)
        break;
      did_any_unroll = 1;
      if (ectx.ssa)
        ectx.ssa->run_gen++;
      if (!key)
        ssa_opt_lay_out_ssa(&ectx);
      ir->clt_done = 0;
      tcc_ir_opt_run_ssa_early_interlevel_ctx(&ectx);
    }
  }

  run_early_ssa_finish_last(&ectx, key, key_n, did_any_unroll);
}

/* ================================================================== */
/*  Phase 2: gens fusion, disp, chain, bool, lea, stackoff CSE        */
/* ================================================================== */
static void run_opt_pipeline(TCCIRState *ir)
{
  IROptCtx pipeline_ctx;
  tcc_ir_opt_ctx_init(&pipeline_ctx, ir);

  if (TCC_OPT(tcc_state, optimize) > 0)
    tcc_ir_opt_gens_fusion_ex(&pipeline_ctx);

  if (TCC_OPT(tcc_state, opt_indexed_memory))
    tcc_ir_opt_gens_deref_indexed_ex(&pipeline_ctx);

  if (TCC_OPT(tcc_state, opt_disp_fusion))
    tcc_ir_opt_gens_disp_ex(&pipeline_ctx);

  if (TCC_OPT(tcc_state, opt_disp_fusion))
    tcc_ir_opt_add_deref_fold(ir);

  if (TCC_OPT(tcc_state, opt_disp_fusion)) {
    tcc_ir_opt_ctx_invalidate(&pipeline_ctx);
    tcc_ir_opt_gens_chain_ex(&pipeline_ctx);
    tcc_ir_opt_gens_pair_reorder_ex(&pipeline_ctx);
  }

  if (TCC_OPT(tcc_state, optimize) >= 1)
    tcc_ir_opt_call_chain_rename(ir);

  if (TCC_OPT(tcc_state, optimize) >= 1)
    tcc_ir_opt_stackoff_addr_cse(ir);

  if (TCC_OPT(tcc_state, opt_lea_fold))
    tcc_ir_opt_lea_fold(ir);

  if (TCC_OPT(tcc_state, opt_lea_fold))
    tcc_ir_opt_lea_rmw_fold(ir);

  if (TCC_OPT(tcc_state, opt_bool_idempotent)) {
    tcc_ir_opt_ctx_invalidate(&pipeline_ctx);
    tcc_ir_opt_gens_bool_ex(&pipeline_ctx);
  }

  tcc_ir_opt_ctx_free(&pipeline_ctx);
  dbg_scan_overlap(ir, "P2-after-pipeline_ctx");
}

/* ================================================================== */
/*  Phase 5: post-pipeline (pack64, shl32, deref, stack_addr, select) */
/* ================================================================== */
static void run_post_pipeline_passes(TCCIRState *ir)
{
  /* -O0 gating (docs/plans/o0_compile_perf.md §8).  Everything below marked
   * `optimize >= 1` is a pure optimization that also does nothing measurable
   * at -O0: the whole -O0 test suite stays green without them (1804
   * gcc-torture execute + 2628 compile/other tests) AND -O0 .text over the
   * torture corpus moves by +16 B total, while compile time drops ~2.7% on
   * body-heavy TUs.  Each keeps its TCC_DISABLE_PASS knob for bisecting.
   *
   * pack64_implicit is deliberately NOT gated: it is the one pass in this
   * group the -O0 suite depends on (gcc.dg/bitfld-3 computes a wrong result
   * without it), i.e. it currently masks a latent 64-bit bitfield bug in the
   * unoptimized path.  Gating it would expose that bug at -O0; it needs a
   * real fix in the OR/SHL lowering first. */
  if (TCC_OPT(tcc_state, optimize) >= 1 && !tcc_ir_opt_pass_disabled("pack64"))
    tcc_ir_opt_pack64(ir);
  if (!tcc_ir_opt_pass_disabled("pack64_implicit"))
    tcc_ir_opt_pack64_implicit(ir); /* ungated on purpose -- see note above */
  if (TCC_OPT(tcc_state, optimize) >= 1 && !tcc_ir_opt_pass_disabled("pack64_from_stack_stores"))
    tcc_ir_opt_pack64_from_stack_stores(ir);
  if (TCC_OPT(tcc_state, optimize) >= 1 && !tcc_ir_opt_pass_disabled("shl32_or_chain"))
    tcc_ir_opt_shl32_or_chain(ir);

  DUMP_IR_AFTER_PASS(ir, "ZZ2_shl32");

  /* Signed power-of-two division strength reduction is handled by ssa:strength. */

  if (TCC_OPT(tcc_state, opt_stack_addr_cse))
    tcc_ir_opt_stack_addr_cse(ir);

  DUMP_IR_AFTER_PASS(ir, "ZZ2_paf");

  if (TCC_OPT(tcc_state, opt_const_prop))
  {
    tcc_ir_opt_cmp_stack_addr_fold(ir);
  }

  DUMP_IR_AFTER_PASS(ir, "ZZ2_dle1");

  if (TCC_OPT(tcc_state, opt_jump_threading))
    tcc_ir_opt_eliminate_fallthrough(ir);

  if (TCC_OPT(tcc_state, opt_copy_prop))
  {
    tcc_ir_opt_var_tmp_fwd(ir);
  }
  DUMP_IR_AFTER_PASS(ir, "ZZ2_vtf");

  dbg_scan_overlap(ir, "R1-before-pack64_taut");
  if (TCC_OPT(tcc_state, optimize) >= 1 && !tcc_ir_opt_pass_disabled("pack64_tautology") && tcc_ir_opt_pack64_tautology(ir) > 0)
  {
    if (TCC_OPT(tcc_state, opt_copy_prop))
    {
      tcc_ir_opt_var_tmp_fwd(ir);
    }
  }
  DUMP_IR_AFTER_PASS(ir, "ZZ2_p64t");

  dbg_scan_overlap(ir, "P3-before-cmp_narrow_64");
  dbg_scan_overlap(ir, "R4-just-before-cmp_narrow");
  DUMP_IR_AFTER_PASS(ir, "ZZ2_lge");
  if (TCC_OPT(tcc_state, optimize) >= 1 && !tcc_ir_opt_pass_disabled("cmp_narrow_64"))
    tcc_ir_opt_cmp_narrow_64(ir);

  /* Must precede tcc_ir_opt_shift64_dead_half (run from regalloc): narrowing the
   * AND is what makes it a low-only consumer, which is the precondition that
   * pass tests before it can mark the feeding SHR's high half dead. */
  if (TCC_OPT(tcc_state, optimize) >= 1 && !tcc_ir_opt_pass_disabled("and64_narrow"))
    tcc_ir_opt_and64_narrow(ir);

  /* After the mask narrowing above, before shift64_dead_half in regalloc: the
   * shift this folds away is the one that pass would have annotated. */
  if (TCC_OPT(tcc_state, optimize) >= 1 && !tcc_ir_opt_pass_disabled("shift64_extract_ubfx"))
    tcc_ir_opt_shift64_extract_ubfx(ir);
  DUMP_IR_AFTER_PASS(ir, "ZZ2_a64n");

  dbg_scan_overlap(ir, "P4-before-assign_fuse");
  if (TCC_OPT(tcc_state, optimize) >= 1 && !tcc_ir_opt_pass_disabled("assign_fuse"))
    tcc_ir_opt_assign_fuse(ir);
  dbg_scan_overlap(ir, "P4b-after-assign_fuse");
  DUMP_IR_AFTER_PASS(ir, "ZZ2_af");

  /* NOT gated: if-conversion is the one pass in this group that pays for
   itself at -O0 -- gating it grew -O0 .text by 12.7% (259,376 -> 292,418 B
   over the 286-object torture corpus).  The other seven are size-neutral
   there (+16 B total) and are gated above. */
  if (!tcc_ir_opt_pass_disabled("select"))
    tcc_ir_opt_select(ir);
  dbg_scan_overlap(ir, "P5-after-select");

  if (TCC_OPT(tcc_state, optimize) > 0)
    tcc_ir_opt_setif_neg_to_select(ir);
  DUMP_IR_AFTER_PASS(ir, "ZZ2_sel");
}

/* At -O0 only pack64_implicit and select run (see notes in
 * run_post_pipeline_passes): keep them on the -O0 path unchanged. */
static void run_o0_post_pipeline_passes(TCCIRState *ir)
{
  if (!tcc_ir_opt_pass_disabled("escape_copy_call"))
    tcc_ir_opt_escape_copy_call(ir);
  if (!tcc_ir_opt_pass_disabled("pack64_implicit"))
    tcc_ir_opt_pack64_implicit(ir);
  if (!tcc_ir_opt_pass_disabled("select"))
    tcc_ir_opt_select(ir);
}

static void refresh_live_jump_targets(TCCIRState *ir)
{
  const int n = ir->next_instruction_index;
  for (int i = 0; i < n; i++)
    ir->compact_instructions[i].is_jump_target = 0;
  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF) {
      int t = (int)tcc_ir_op_dest_imm(ir, q);
      if (t >= 0 && t < n)
        ir->compact_instructions[t].is_jump_target = 1;
    }
  }
  for (int s = 0; s < ir->num_switch_tables; s++) {
    TCCIRSwitchTable *tbl = &ir->switch_tables[s];
    if (tbl->default_target >= 0 && tbl->default_target < n)
      ir->compact_instructions[tbl->default_target].is_jump_target = 1;
    for (int ti = 0; ti < tbl->num_entries; ti++) {
      int t = tbl->targets[ti];
      if (t >= 0 && t < n)
        ir->compact_instructions[t].is_jump_target = 1;
    }
  }
  tcc_ir_mark_hidden_targets(ir);
}

void tcc_ir_opt_run_post_ssa_passes(TCCIRState *ir)
{
  if (!ir || !tcc_state || TCC_OPT(tcc_state, optimize) < 1)
    return;
  ir_opt_frame_ptr_free(ir);
  ir->unrolled_table_loads = 0;
  if (TCC_OPT(tcc_state, opt_jump_threading) && !tcc_ir_opt_pass_disabled("ssa:cfg_cleanup"))
    tcc_ir_opt_jumpif_invert(ir, 1);
  refresh_live_jump_targets(ir);

  if (TCC_OPT(tcc_state, opt_dead_store) && tcc_state->cur_func_sym)
    tcc_ir_analyze_pure_via_sret(ir, tcc_state->cur_func_sym);

  if (!tcc_ir_opt_pass_disabled("ra:stack_param_promote"))
    tcc_ir_promote_loop_stack_params(ir);

#ifdef TCC_TARGET_X86_64
  {
    int x86_ch = 0;
    OPT_FLAT_PASS(ir, x86_ch, "ssa:sum_idiom",
                  TCC_OPT(tcc_state, optimize) >= 2 && !TCC_OPT(tcc_state, optimize_size),
                  tcc_ir_opt_x86_sum_idiom(ir));
    OPT_FLAT_PASS(ir, x86_ch, "ssa:vectorize",
                  TCC_OPT(tcc_state, optimize) >= 2 && !TCC_OPT(tcc_state, optimize_size),
                  tcc_ir_opt_x86_vectorize(ir));
    (void)x86_ch;
  }
#endif

  if (!tcc_ir_opt_pass_disabled("escape_copy_call") &&
      tcc_ir_opt_escape_copy_call(ir) > 0)
    DUMP_IR_AFTER_PASS(ir, "escape_copy_call");
  run_opt_pipeline(ir);
  int lc_ch = 0;
  if (TCC_OPT(tcc_state, opt_redundant_store) && !tcc_ir_opt_pass_disabled("byte_store_merge") &&
      tcc_ir_opt_byte_store_merge(ir) > 0)
  {
    DUMP_IR_AFTER_PASS(ir, "byte_store_merge");
    lc_ch = 1;
  }
  if (TCC_OPT(tcc_state, opt_redundant_store) && !tcc_ir_opt_pass_disabled("inplace_arith") &&
      tcc_ir_opt_store_inplace_arith(ir) > 0)
  {
    DUMP_IR_AFTER_PASS(ir, "inplace_arith");
    lc_ch = 1;
  }
  if (TCC_OPT(tcc_state, opt_indexed_memory) && !tcc_ir_opt_pass_disabled("global_base_share") &&
      tcc_ir_opt_global_base_share(ir) > 0)
  {
    DUMP_IR_AFTER_PASS(ir, "global_base_share");
    lc_ch = 1;
  }
  if (lc_ch && TCC_OPT(tcc_state, opt_dce))
    tcc_ir_opt_dce(ir);
  if (!tcc_ir_opt_pass_disabled("memmove_to_indexed_stores") &&
      tcc_ir_opt_memmove_to_indexed_stores(ir) > 0)
  {
    DUMP_IR_AFTER_PASS(ir, "memmove_to_indexed_stores");
    lc_ch = 1;
  }
  if (lc_ch)
    tcc_ir_opt_compact_nops(ir);
  run_post_pipeline_passes(ir);
  tcc_ir_opt_bitfield_insert_to_bfi(ir);
  tcc_ir_barrel_shift_fusion(ir);
  tcc_ir_opt_shift_pair_to_ubfx(ir);
  tcc_ir_opt_narrow_store_value_btype(ir);
}

/* ================================================================== */
/*  Compute function properties: global reads, memcpy/memmove usage   */
/* ================================================================== */
static void analyze_function_properties(TCCIRState *ir, Sym *sym, int func_var,
                                         int *nonstatic_global_copier_out)
{
  (void)func_var;
  nocode_wanted = 0;

  int had_aggr_copy = 0;
  int reads_global = 0;
  int has_params = ir && ir->parameters_count > 0;
  if (ir)
  {
    for (int ii = 0; ii < ir->next_instruction_index; ii++)
    {
      IRQuadCompact *q = &ir->compact_instructions[ii];
      if (q->op == TCCIR_OP_FUNCCALLVAL || q->op == TCCIR_OP_FUNCCALLVOID)
      {
        Sym *cs = tcc_ir_op_src1_sym(ir, q);
        const char *cn = cs ? get_tok_str(cs->v, NULL) : NULL;
        if (cn && (strstr(cn, "memmove") || strstr(cn, "memcpy")))
          had_aggr_copy = 1;
      }
      if (!reads_global &&
          (irop_config[q->op].has_dest || irop_config[q->op].has_src1 || irop_config[q->op].has_src2))
      {
        int call_callee = (q->op == TCCIR_OP_FUNCCALLVAL || q->op == TCCIR_OP_FUNCCALLVOID);
        IROperand gops[3];
        gops[0] = tcc_ir_op_get_dest(ir, q);
        gops[1] = call_callee ? IROP_NONE : tcc_ir_get_src1(ir, ii);
        gops[2] = tcc_ir_get_src2(ir, ii);
        for (int j = 0; j < 3; j++)
          if (irop_is_sym(gops[j]) && !irop_is_local(gops[j]))
          {
            reads_global = 1;
            break;
          }
      }
    }
  }
  int nonstatic_global_copier =
      had_aggr_copy && reads_global && has_params && sym && !(sym->type.t & VT_STATIC);
  if (nonstatic_global_copier_out)
    *nonstatic_global_copier_out = nonstatic_global_copier;
}

/* ================================================================== */
/*  Main entry point — target-independent optimization only.          */
/*  Register allocation, stack layout and codegen prep are driven by   */
/*  gen_function (source/backend/generators/), which calls the backend */
/*  RA pipeline after this returns.                                    */
/* ================================================================== */
void tcc_ir_opt_run_pre_ssa_passes(TCCIRState *ir)
{
  dbg_scan_overlap(ir, "ssa_regalloc_entry");
  ir->unrolled_table_loads = 0;

  if (tcc_state && TCC_OPT(tcc_state, opt_dce) && !tcc_ir_opt_pass_disabled("dce"))
    tcc_ir_opt_dce(ir);
  tcc_ir_opt_compact_nops(ir);

  if (tcc_state && TCC_OPT(tcc_state, optimize) > 0)
    tcc_ir_compact_temps(ir);
  ir_opt_frame_ptr_free(ir);
}

int tcc_ir_opt_run_ssa_stage(TCCIRState *ir, struct IRCFG **out_cfg,
                             struct IRSSAState **out_ssa)
{
  int key_n = 0, *key = NULL;
  if (ir->held_ssa_cfg && ir->held_ssa) {
    *out_cfg = ir->held_ssa_cfg;
    *out_ssa = ir->held_ssa;
    key = ir->held_shuffle_key;
    key_n = ir->held_shuffle_key_n;
    int was_unopt = ir->held_ssa_unopt;
    ir->held_ssa_cfg = NULL;
    ir->held_ssa = NULL;
    ir->held_shuffle_key = NULL;
    ir->held_shuffle_key_n = 0;
    ir->held_ssa_unopt = 0;
    if (!was_unopt) {
      if (ssa_opt_compact_nops_keep_ssa(ir, out_cfg, *out_ssa, key != NULL))
        (*out_ssa)->run_gen++;
      tcc_ir_compact_temps_ssa(ir, *out_ssa);
    }
  } else {
    tcc_ir_opt_run_pre_ssa_passes(ir);
    key = ssa_opt_shuffle_blocks(ir, &key_n);
    if (!tcc_ir_ssa_prepare(ir, out_cfg, out_ssa)) {
      tcc_free(key);
      return 0;
    }
  }
  tcc_ir_opt_run_ssa_pipeline(ir, *out_cfg, *out_ssa);
  *out_cfg = (*out_ssa)->cfg;
  if (key)
    ssa_opt_unshuffle_blocks_keep_ssa(ir, out_cfg, *out_ssa, key, key_n);
  else if ((*out_ssa)->block_after)
    ssa_opt_lay_out_ssa_raw(ir, out_cfg, *out_ssa);
  ssa_opt_strip_pad_nops(ir, *out_cfg, *out_ssa);
  return 1;
}

void tcc_ir_opt_run_function_pipeline(TCCIRState *ir, Sym *sym, int func_var,
                                      int *nonstatic_global_copier_out)
{
#ifdef CONFIG_TCC_DEBUG
  const char *dump_fn = sym ? get_tok_str(sym->v, NULL) : NULL;
  tcc_ir_dump_set_func_name(dump_fn);
  if (tcc_state->dump_ir)
  {
    tcc_ir_dump_set_show_physical_regs(0); /* Show only virtual registers */
    if (dump_fn && dump_fn[0])
      printf("=== IR BEFORE OPTIMIZATIONS: %s ===\n", dump_fn);
    else
      printf("=== IR BEFORE OPTIMIZATIONS ===\n");
    tcc_ir_show(ir);
    if (dump_fn && dump_fn[0])
      printf("=== END IR BEFORE OPTIMIZATIONS: %s ===\n", dump_fn);
    else
      printf("=== END IR BEFORE OPTIMIZATIONS ===\n");
  }
#endif

  if (TCC_OPT(tcc_state, opt_dead_store) && !tcc_state->ir_late_reopt_phase)
    tcc_ir_collect_tu_static_reads_preopt(ir);

  /* `return A op self(args)` and `return self(args)` as a loop -- at the
   * top level and in the frontend's one-level self-expansions -- before any
   * pass moves the code they were recorded at (infinite_self_recursion.c). */
  if (!tcc_state->ir_late_reopt_phase && tcc_ir_opt_tail_recursion(ir, sym))
    DUMP_IR_AFTER_PASS(ir, "tail_recursion");
  ir->nb_self_exp = 0;

  /* Each switch's dispatch in front of its case bodies, before any pass
   * reads the layout. */
  if (TCC_OPT(tcc_state, optimize) >= 1 && !tcc_ir_opt_pass_disabled("switch_head") && tcc_ir_opt_switch_head(ir))
    DUMP_IR_AFTER_PASS(ir, "switch_head");
  ir->switch_heads_n = 0;

  if (TCC_OPT(tcc_state, opt_ipc))
  {
    if (!tcc_ir_opt_pass_disabled("const_call_replace"))
      tcc_ir_opt_const_call_replace(ir);
    DUMP_IR_AFTER_PASS(ir, "const_call_replace");
    if (!tcc_ir_opt_pass_disabled("ssa:switch_call_replace") &&
        tcc_ir_opt_switch_call_replace(ir) > 0)
      DUMP_IR_AFTER_PASS(ir, "ssa:switch_call_replace");
  }

  ir->sra_var_lo = ir->sra_var_hi = -1;
  run_ssa_prep_passes(ir);
  if (tcc_state && TCC_OPT(tcc_state, optimize) > 0) {
    int pre_ch = 0;
    tcc_ir_refresh_stale_var_addrtaken(ir);
    if (TCC_OPT(tcc_state, opt_const_prop) && !tcc_ir_opt_pass_disabled("ssa:stack_addr_simplify")) {
      if (tcc_ir_opt_stack_addr_simplify(ir) > 0 && TCC_OPT(tcc_state, opt_dce))
        tcc_ir_dead_def(ir);
    }
    OPT_FLAT_PASS(ir, pre_ch, "sret_nrvo", 1, tcc_ir_opt_sret_nrvo(ir));
    tcc_ir_compact_temps(ir);
    ir_opt_frame_ptr_free(ir);
    if (!tcc_ir_opt_pass_disabled("sra")) {
      tcc_ir_opt_sra(ir);
      if (TCC_OPT(tcc_state, opt_dce))
        tcc_ir_dead_def(ir);
      tcc_ir_dump_after_pass(ir, "sra");
    }
    if (!tcc_ir_opt_pass_disabled("param_home_fwd")) {
      tcc_ir_opt_param_home_fwd(ir);
      tcc_ir_dump_after_pass(ir, "param_home_fwd");
    }
    OPT_FLAT_PASS(ir, pre_ch, "ssa:mem_init", 1, ssa_opt_mem_init(ir));
    if (TCC_OPT(tcc_state, opt_const_prop) && !tcc_ir_opt_pass_disabled("ssa:stack_addr_simplify")) {
      if (tcc_ir_opt_stack_addr_simplify(ir) > 0 && TCC_OPT(tcc_state, opt_dce))
        tcc_ir_dead_def(ir);
    }
    (void)pre_ch;
  } else if (tcc_state) {
    int pre_ch = 0;
    OPT_FLAT_PASS(ir, pre_ch, "ssa:mem_init", 1, ssa_opt_mem_init(ir));
    if (TCC_OPT(tcc_state, opt_const_prop) && !tcc_ir_opt_pass_disabled("ssa:stack_addr_simplify")) {
      if (tcc_ir_opt_stack_addr_simplify(ir) > 0 && TCC_OPT(tcc_state, opt_dce))
        tcc_ir_dead_def(ir);
    }
    (void)pre_ch;
  }
  run_early_ssa_stage(ir);
  tcc_state->ir_post_float_narrow = !ir->held_ssa_unopt;
#ifdef CONFIG_TCC_DEBUG
  if (tcc_state->dump_ir) {
    printf("=== IR AFTER LOOP ROTATION ===\n");
    tcc_ir_show(ir);
    printf("=== END IR AFTER LOOP ROTATION ===\n");
  }
#endif
  if (TCC_OPT(tcc_state, optimize) == 0)
    run_o0_post_pipeline_passes(ir);

  analyze_function_properties(ir, sym, func_var, nonstatic_global_copier_out);

  if (!ir->held_ssa && TCC_OPT(tcc_state, opt_dead_store))
    tcc_ir_analyze_pure_via_sret(ir, sym);
}
