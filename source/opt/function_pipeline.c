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

/* Restore canonical `JUMPIF cond -> exit; JUMP -> body` on loop headers whose
 * exit critical edge was inverted during SSA deconstruction (possibly leaving
 * a few exit-phi ASSIGNs between JUMPIF and JUMP -> exit) and then coalesced. */
static void canon_loop_header_branches(TCCIRState *ir)
{
  if (ir->func_has_asm_goto)
    return;
  for (int i = 1; i + 2 < ir->next_instruction_index; i++) {
    int n = ir->next_instruction_index;
    IRQuadCompact *jq = &ir->compact_instructions[i];
    if (jq->op != TCCIR_OP_JUMPIF)
      continue;
    int u = i + 1;
    int ncopies = 0;
    while (u < n) {
      IRQuadCompact *cq = &ir->compact_instructions[u];
      if (cq->op == TCCIR_OP_NOP) {
        u++;
        continue;
      }
      if (cq->op == TCCIR_OP_ASSIGN && !tcc_ir_op_dest_is_lval(ir, cq) &&
          !tcc_ir_op_src1_is_lval(ir, cq) && ncopies < 8) {
        ncopies++;
        u++;
        continue;
      }
      break;
    }
    if (u >= n)
      continue;
    IRQuadCompact *uq = &ir->compact_instructions[u];
    if (uq->op != TCCIR_OP_JUMP)
      continue;
    int b = (int)tcc_ir_op_dest_imm(ir, jq);
    int e = (int)tcc_ir_op_dest_imm(ir, uq);
    if (b <= u || b >= n || e == b)
      continue;
    int cond = (int)tcc_ir_op_src1_imm(ir, jq);
    int inv = invert_condition(cond);
    if (inv < 0)
      continue;
    /* Require a back-edge JUMP from the latch below u back to the header
     * block (contiguous non-JUMP chain containing i) and verify nothing jumps into (i, u]. */
    int has_backedge = 0;
    int targeted = 0;
    for (int k = i + 1; k <= u; k++)
      if (ir->compact_instructions[k].is_jump_target)
        targeted = 1;
    for (int j = 0; j < n && !targeted; j++) {
      IRQuadCompact *q = &ir->compact_instructions[j];
      if (q->op != TCCIR_OP_JUMP && q->op != TCCIR_OP_JUMPIF)
        continue;
      int t = (int)tcc_ir_op_dest_imm(ir, q);
      if (t > i && t <= u)
        targeted = 1;
      if (j > u && q->op == TCCIR_OP_JUMP && t >= 0 && t < i && t < b && j < b &&
          (e <= t || e > b)) {
        int straight = 1;
        for (int k = t; k < i; k++) {
          int kop = ir->compact_instructions[k].op;
          if (kop == TCCIR_OP_JUMP || kop == TCCIR_OP_IJUMP ||
              kop == TCCIR_OP_RETURNVOID || kop == TCCIR_OP_RETURNVALUE ||
              kop == TCCIR_OP_SWITCH_TABLE) {
            straight = 0;
            break;
          }
        }
        if (straight)
          has_backedge = 1;
      }
    }
    if (targeted || !has_backedge)
      continue;
    for (int s = 0; s < ir->num_switch_tables && !targeted; s++) {
      TCCIRSwitchTable *tbl = &ir->switch_tables[s];
      if (tbl->default_target > i && tbl->default_target <= u)
        targeted = 1;
      for (int k = 0; k < tbl->num_entries && !targeted; k++)
        if (tbl->targets[k] > i && tbl->targets[k] <= u)
          targeted = 1;
    }
    if (targeted)
      continue;
    if (ncopies == 0) {
      tcc_ir_op_set_dest(ir, jq, irop_make_imm32(-1, e, IROP_BTYPE_INT32));
      tcc_ir_op_set_src1(ir, jq, irop_make_imm32(-1, inv, VT_INT));
      tcc_ir_op_set_dest(ir, uq, irop_make_imm32(-1, b, IROP_BTYPE_INT32));
    } else {
      if (insert_instr_at(ir, i + 1, TCCIR_OP_NOP, (IROperand){0}, (IROperand){0}, (IROperand){0}) < 0)
        return;
      int b_new = b + 1;
      jq = &ir->compact_instructions[i];
      tcc_ir_op_set_dest(ir, jq, irop_make_imm32(-1, i + 2, IROP_BTYPE_INT32));
      tcc_ir_op_set_src1(ir, jq, irop_make_imm32(-1, inv, VT_INT));
      IRQuadCompact *jmp_body = &ir->compact_instructions[i + 1];
      jmp_body->op = TCCIR_OP_JUMP;
      tcc_ir_set_dest(ir, i + 1, irop_make_imm32(-1, b_new, IROP_BTYPE_INT32));
      ir->compact_instructions[i + 2].is_jump_target = 1;
      i = u + 1;
    }
  }

  /* Move loop-header critical-edge exit trampolines (created when early SSA
   * splits `JUMPIF header -> exit_join` into `JUMPIF -> [exit_copies; JUMP
   * exit_join]` right before the latch/body) past the loop body before
   * `final_exit`.  Without this, the trampoline sits syntactically inside
   * `[header, backedge]`, hiding the loop exit from loop_rotate/lhd and
   * making loop-exit reloads look like per-iteration reloads. */
  {
    int n = ir->next_instruction_index;
    for (int j = 0; j < n; j++)
      if (ir->compact_instructions[j].op == TCCIR_OP_IJUMP)
        return;
    for (int i = 1; i + 4 < n; i++) {
      IRQuadCompact *jq = &ir->compact_instructions[i];
      if (jq->op != TCCIR_OP_JUMPIF)
        continue;
      int u = i + 1;
      while (u < n && ir->compact_instructions[u].op == TCCIR_OP_NOP)
        u++;
      if (u >= n || ir->compact_instructions[u].op != TCCIR_OP_JUMP)
        continue;
      int b = (int)tcc_ir_op_dest_imm(ir, jq);
      int body = (int)tcc_ir_op_dest_imm(ir, &ir->compact_instructions[u]);
      if (b <= u || b >= n)
        continue;
      int nops_only = 1;
      for (int k = u + 1; k < b; k++) {
        if (ir->compact_instructions[k].op != TCCIR_OP_NOP) {
          nops_only = 0;
          break;
        }
      }
      if (!nops_only)
        continue;
      int ej = b;
      int ncopies = 0;
      while (ej < n) {
        IRQuadCompact *cq = &ir->compact_instructions[ej];
        if (cq->op == TCCIR_OP_NOP) {
          ej++;
          continue;
        }
        if (cq->op == TCCIR_OP_ASSIGN && !tcc_ir_op_dest_is_lval(ir, cq) &&
            !tcc_ir_op_src1_is_lval(ir, cq) && ncopies < 8) {
          ncopies++;
          ej++;
          continue;
        }
        break;
      }
      if (ej >= n || ir->compact_instructions[ej].op != TCCIR_OP_JUMP)
        continue;
      int tramp_len = ej - b + 1;
      if (tramp_len <= 0 || tramp_len > 16)
        continue;
      int final_exit = (int)tcc_ir_op_dest_imm(ir, &ir->compact_instructions[ej]);
      if (body <= ej || final_exit <= body || final_exit > n)
        continue;
      /* Require a non-fallthrough terminator just before final_exit and a
       * loop back-edge in (ej, final_exit) targeting the header block. */
      int last = final_exit - 1;
      while (last > ej && ir->compact_instructions[last].op == TCCIR_OP_NOP)
        last--;
      if (last <= ej)
        continue;
      int lop = ir->compact_instructions[last].op;
      if (lop != TCCIR_OP_JUMP && lop != TCCIR_OP_RETURNVOID &&
          lop != TCCIR_OP_RETURNVALUE && lop != TCCIR_OP_SWITCH_TABLE &&
          lop != TCCIR_OP_TRAP)
        continue;
      int has_backedge = 0;
      int targeted = 0;
      for (int k = i + 1; k <= ej; k++)
        if (k != b && ir->compact_instructions[k].is_jump_target)
          targeted = 1;
      for (int j = 0; j < n && !targeted; j++) {
        IRQuadCompact *q = &ir->compact_instructions[j];
        if (q->op != TCCIR_OP_JUMP && q->op != TCCIR_OP_JUMPIF)
          continue;
        int t = (int)tcc_ir_op_dest_imm(ir, q);
        if (t > i && t <= ej && t != b)
          targeted = 1;
        if (j > ej && j < final_exit && q->op == TCCIR_OP_JUMP && t >= 0 && t <= i) {
          int straight = 1;
          for (int k = t; k < i; k++) {
            int kop = ir->compact_instructions[k].op;
            if (kop == TCCIR_OP_JUMP || kop == TCCIR_OP_IJUMP ||
                kop == TCCIR_OP_RETURNVOID || kop == TCCIR_OP_RETURNVALUE ||
                kop == TCCIR_OP_SWITCH_TABLE) {
              straight = 0;
              break;
            }
          }
          if (straight)
            has_backedge = 1;
        }
      }
      for (int s = 0; s < ir->num_switch_tables && !targeted; s++) {
        TCCIRSwitchTable *tbl = &ir->switch_tables[s];
        if (tbl->default_target > i && tbl->default_target <= ej && tbl->default_target != b)
          targeted = 1;
        for (int k = 0; k < tbl->num_entries && !targeted; k++)
          if (tbl->targets[k] > i && tbl->targets[k] <= ej && tbl->targets[k] != b)
            targeted = 1;
      }
      if (targeted || !has_backedge)
        continue;
      int body_span = final_exit - 1 - ej;
      if (body_span <= 0)
        continue;
      IRQuadCompact tmp[16];
      memcpy(tmp, &ir->compact_instructions[b], (size_t)tramp_len * sizeof(IRQuadCompact));
      memmove(&ir->compact_instructions[b], &ir->compact_instructions[ej + 1],
              (size_t)body_span * sizeof(IRQuadCompact));
      memcpy(&ir->compact_instructions[b + body_span], tmp, (size_t)tramp_len * sizeof(IRQuadCompact));
      for (int j = 0; j < n; j++) {
        IRQuadCompact *q = &ir->compact_instructions[j];
        if (q->op != TCCIR_OP_JUMP && q->op != TCCIR_OP_JUMPIF)
          continue;
        int t = (int)tcc_ir_op_dest_imm(ir, q);
        if (t >= b && t <= ej)
          tcc_ir_op_set_dest(ir, q, irop_make_imm32(-1, t + body_span, IROP_BTYPE_INT32));
        else if (t > ej && t < final_exit)
          tcc_ir_op_set_dest(ir, q, irop_make_imm32(-1, t - tramp_len, IROP_BTYPE_INT32));
      }
      for (int s = 0; s < ir->num_switch_tables; s++) {
        TCCIRSwitchTable *tbl = &ir->switch_tables[s];
        if (tbl->default_target >= b && tbl->default_target <= ej)
          tbl->default_target += body_span;
        else if (tbl->default_target > ej && tbl->default_target < final_exit)
          tbl->default_target -= tramp_len;
        for (int k = 0; k < tbl->num_entries; k++) {
          int t = tbl->targets[k];
          if (t >= b && t <= ej)
            tbl->targets[k] = t + body_span;
          else if (t > ej && t < final_exit)
            tbl->targets[k] = t - tramp_len;
        }
      }
    }
  }
}

/* What SSA construction cannot see through: a value behind `&local`, a deref of
 * a stack slot.  Resolving these once, before the only early construction, lets
 * the SSA passes do folding that flat passes did afterwards. */
static void run_ssa_prep_passes(TCCIRState *ir)
{
  if (!ir || !tcc_state || TCC_OPT(tcc_state, optimize) < 1 || tcc_ir_opt_pass_disabled("ssa_prep"))
    return;
  IROptCtx ctx;
  tcc_ir_opt_ctx_init(&ctx, ir);
  tcc_ir_opt_run_group(&ctx, &ssa_prep_group);
  tcc_ir_opt_ctx_free(&ctx);
  tcc_ir_opt_compact_nops(ir);
  DUMP_IR_AFTER_PASS(ir, "ssa_prep");
}

/* Early target-independent SSA stage: simplify scalars, branches, loads and
 * value-numbered expressions before flat/loop cascades run. */
enum {
  EARLY_NEXT_NONE = 0,
  EARLY_NEXT_UNROLL = 1,
  EARLY_NEXT_SLOTS_OR_UNROLL = 2,
  EARLY_DID_NONE = 0,
  EARLY_DID_UNROLL = 1,
  EARLY_DID_SLOTS = 2,
};

typedef struct EarlySsaSnap {
  IRQuadCompact *instrs;
  int n_instrs;
  IROperand *pool;
  int n_pool;
  IRLiveInterval *vars_li;
  int n_vars;
  int n_vars_li;
  IRLiveInterval *tmps_li;
  int n_tmps;
  int n_tmps_li;
  int next_li_idx;
  int max_orig_idx;
  int sra_lo, sra_hi;
  int32_t *frame_objs;
  int frame_obj_words;
  int32_t *label_pos;
  int label_words;
  int *sw_defaults;
  int **sw_targets;
  int num_sw;
  IRPhiNode **phis;
  IRCFG *cfg_copy;
  int num_blocks;
  int32_t next_ssa_vreg;
} EarlySsaSnap;

static IRCFG *early_ssa_clone_cfg(const IRCFG *src)
{
  if (!src)
    return NULL;
  IRCFG *dst = tcc_mallocz(sizeof(IRCFG));
  int nb = src->num_blocks;
  dst->num_blocks = nb;
  dst->num_instrs = src->num_instrs;
  if (nb > 0) {
    dst->blocks = tcc_hot_mallocz(sizeof(IRBasicBlock) * (size_t)nb);
    int total_edges = 0;
    for (int b = 0; b < nb; b++)
      total_edges += src->blocks[b].num_succs + src->blocks[b].num_preds;
    if (total_edges > 0)
      dst->edge_store = tcc_malloc(sizeof(int) * (size_t)total_edges);
    int *ep = dst->edge_store;
    for (int b = 0; b < nb; b++) {
      dst->blocks[b].start_idx = src->blocks[b].start_idx;
      dst->blocks[b].end_idx = src->blocks[b].end_idx;
      dst->blocks[b].num_succs = src->blocks[b].num_succs;
      dst->blocks[b].num_preds = src->blocks[b].num_preds;
      dst->blocks[b].idom = -1;
      dst->blocks[b].rpo_number = -1;
      if (src->blocks[b].num_succs > 0) {
        dst->blocks[b].succs = ep;
        memcpy(ep, src->blocks[b].succs, sizeof(int) * (size_t)src->blocks[b].num_succs);
        ep += src->blocks[b].num_succs;
      }
    }
    for (int b = 0; b < nb; b++) {
      if (src->blocks[b].num_preds > 0) {
        dst->blocks[b].preds = ep;
        memcpy(ep, src->blocks[b].preds, sizeof(int) * (size_t)src->blocks[b].num_preds);
        ep += src->blocks[b].num_preds;
      }
    }
    if (src->label_block) {
      dst->label_block = tcc_malloc((size_t)nb);
      memcpy(dst->label_block, src->label_block, (size_t)nb);
    }
  }
  if (src->num_instrs > 0 && src->instr_to_block) {
    dst->instr_to_block = tcc_hot_mallocz(sizeof(ir_block_idx_t) * (size_t)src->num_instrs);
    memcpy(dst->instr_to_block, src->instr_to_block, sizeof(ir_block_idx_t) * (size_t)src->num_instrs);
  }
  tcc_ir_cfg_compute_dominators(dst);
  tcc_ir_cfg_compute_dom_frontiers(dst);
  return dst;
}

static void early_ssa_snap_save(EarlySsaSnap *sn, const TCCIRState *ir, const IRCFG *cfg,
                                const IRSSAState *ssa, int clone_cfg)
{
  memset(sn, 0, sizeof(*sn));
  sn->n_instrs = ir->next_instruction_index;
  if (sn->n_instrs > 0) {
    sn->instrs = tcc_malloc(sizeof(IRQuadCompact) * (size_t)sn->n_instrs);
    memcpy(sn->instrs, ir->compact_instructions, sizeof(IRQuadCompact) * (size_t)sn->n_instrs);
  }
  sn->n_pool = ir->iroperand_pool_count;
  if (sn->n_pool > 0) {
    sn->pool = tcc_malloc(sizeof(IROperand) * (size_t)sn->n_pool);
    memcpy(sn->pool, ir->iroperand_pool, sizeof(IROperand) * (size_t)sn->n_pool);
  }
  sn->n_vars = ir->next_local_variable;
  sn->n_vars_li = sn->n_vars < ir->variables_live_intervals_size ? sn->n_vars : ir->variables_live_intervals_size;
  if (sn->n_vars_li > 0 && ir->variables_live_intervals) {
    sn->vars_li = tcc_malloc(sizeof(IRLiveInterval) * (size_t)sn->n_vars_li);
    memcpy(sn->vars_li, ir->variables_live_intervals, sizeof(IRLiveInterval) * (size_t)sn->n_vars_li);
  }
  sn->n_tmps = ir->next_temporary_variable;
  sn->n_tmps_li = sn->n_tmps < ir->temporary_variables_live_intervals_size
                      ? sn->n_tmps
                      : ir->temporary_variables_live_intervals_size;
  if (sn->n_tmps_li > 0 && ir->temporary_variables_live_intervals) {
    sn->tmps_li = tcc_malloc(sizeof(IRLiveInterval) * (size_t)sn->n_tmps_li);
    memcpy(sn->tmps_li, ir->temporary_variables_live_intervals, sizeof(IRLiveInterval) * (size_t)sn->n_tmps_li);
  }
  sn->next_li_idx = ir->next_live_interval_index;
  sn->max_orig_idx = ir->max_orig_index;
  sn->sra_lo = ir->sra_var_lo;
  sn->sra_hi = ir->sra_var_hi;
  sn->frame_obj_words = ir->frame_obj_count * FRAME_OBJ_WORDS;
  if (sn->frame_obj_words > 0 && ir->frame_objs) {
    sn->frame_objs = tcc_malloc(sizeof(int32_t) * (size_t)sn->frame_obj_words);
    memcpy(sn->frame_objs, ir->frame_objs, sizeof(int32_t) * (size_t)sn->frame_obj_words);
  }
  sn->label_words = ir->label_count * IR_LABEL_WORDS;
  if (sn->label_words > 0 && ir->label_pos) {
    sn->label_pos = tcc_malloc(sizeof(int32_t) * (size_t)sn->label_words);
    memcpy(sn->label_pos, ir->label_pos, sizeof(int32_t) * (size_t)sn->label_words);
  }
  sn->num_sw = ir->num_switch_tables;
  if (sn->num_sw > 0) {
    sn->sw_defaults = tcc_malloc(sizeof(int) * (size_t)sn->num_sw);
    sn->sw_targets = tcc_mallocz(sizeof(int *) * (size_t)sn->num_sw);
    for (int t = 0; t < sn->num_sw; t++) {
      sn->sw_defaults[t] = ir->switch_tables[t].default_target;
      int ne = ir->switch_tables[t].num_entries;
      if (ne > 0) {
        sn->sw_targets[t] = tcc_malloc(sizeof(int) * (size_t)ne);
        memcpy(sn->sw_targets[t], ir->switch_tables[t].targets, sizeof(int) * (size_t)ne);
      }
    }
  }
  sn->num_blocks = cfg->num_blocks;
  sn->next_ssa_vreg = ssa->next_ssa_vreg;
  sn->cfg_copy = clone_cfg ? early_ssa_clone_cfg(cfg) : NULL;
  sn->phis = tcc_mallocz(sizeof(IRPhiNode *) * (size_t)sn->num_blocks);
  for (int b = 0; b < sn->num_blocks; b++) {
    IRPhiNode **tail = &sn->phis[b];
    for (const IRPhiNode *p = ssa->block_phis[b]; p; p = p->next) {
      IRPhiNode *np = tcc_malloc(sizeof(IRPhiNode));
      *np = *p;
      np->next = NULL;
      if (p->cap_operands > 0) {
        np->operands = tcc_malloc(sizeof(IRPhiOperand) * (size_t)p->cap_operands);
        if (p->num_operands > 0)
          memcpy(np->operands, p->operands, sizeof(IRPhiOperand) * (size_t)p->num_operands);
      } else {
        np->operands = NULL;
      }
      *tail = np;
      tail = &np->next;
    }
  }
}

static void early_ssa_snap_free(EarlySsaSnap *sn, int free_phis)
{
  tcc_free(sn->instrs);
  tcc_free(sn->pool);
  tcc_free(sn->vars_li);
  tcc_free(sn->tmps_li);
  tcc_free(sn->frame_objs);
  tcc_free(sn->label_pos);
  if (sn->sw_targets) {
    for (int t = 0; t < sn->num_sw; t++)
      tcc_free(sn->sw_targets[t]);
    tcc_free(sn->sw_targets);
  }
  tcc_free(sn->sw_defaults);
  if (sn->cfg_copy)
    tcc_ir_cfg_free(sn->cfg_copy);
  if (sn->phis) {
    if (free_phis) {
      for (int b = 0; b < sn->num_blocks; b++) {
        IRPhiNode *p = sn->phis[b];
        while (p) {
          IRPhiNode *nx = p->next;
          tcc_free(p->operands);
          tcc_free(p);
          p = nx;
        }
      }
    }
    tcc_free(sn->phis);
  }
  memset(sn, 0, sizeof(*sn));
}

static void early_ssa_snap_restore(EarlySsaSnap *sn, TCCIRState *ir, IRCFG **cfgp, IRSSAState *ssa)
{
  int cur_nb = (*cfgp) ? (*cfgp)->num_blocks : sn->num_blocks;
  if (sn->n_instrs > ir->compact_instructions_size) {
    ir->compact_instructions = tcc_hot_realloc(ir->compact_instructions, sizeof(IRQuadCompact) * (size_t)sn->n_instrs);
    ir->compact_instructions_size = sn->n_instrs;
  }
  if (sn->n_instrs > 0)
    memcpy(ir->compact_instructions, sn->instrs, sizeof(IRQuadCompact) * (size_t)sn->n_instrs);
  ir->next_instruction_index = sn->n_instrs;

  if (sn->n_pool > ir->iroperand_pool_capacity) {
    ir->iroperand_pool = tcc_hot_realloc(ir->iroperand_pool, sizeof(IROperand) * (size_t)sn->n_pool);
    ir->iroperand_pool_capacity = sn->n_pool;
  }
  if (sn->n_pool > 0)
    memcpy(ir->iroperand_pool, sn->pool, sizeof(IROperand) * (size_t)sn->n_pool);
  ir->iroperand_pool_count = sn->n_pool;

  ir->next_local_variable = sn->n_vars;
  ir->next_temporary_variable = sn->n_tmps;
  tcc_ir_vreg_fit_intervals(ir, sn->n_tmps);
  if (sn->n_vars_li > 0 && sn->vars_li && ir->variables_live_intervals)
    memcpy(ir->variables_live_intervals, sn->vars_li, sizeof(IRLiveInterval) * (size_t)sn->n_vars_li);
  if (sn->n_tmps_li > 0 && sn->tmps_li && ir->temporary_variables_live_intervals)
    memcpy(ir->temporary_variables_live_intervals, sn->tmps_li, sizeof(IRLiveInterval) * (size_t)sn->n_tmps_li);

  ir->next_live_interval_index = sn->next_li_idx;
  ir->max_orig_index = sn->max_orig_idx;
  ir->sra_var_lo = sn->sra_lo;
  ir->sra_var_hi = sn->sra_hi;

  ir->frame_obj_count = sn->frame_obj_words / FRAME_OBJ_WORDS;
  if (sn->frame_obj_words > 0 && sn->frame_objs && ir->frame_objs)
    memcpy(ir->frame_objs, sn->frame_objs, sizeof(int32_t) * (size_t)sn->frame_obj_words);
  tcc_free(ir->frame_index);
  ir->frame_index = NULL;
  ir->frame_index_n = ir->frame_index_objs = 0;

  ir->label_count = sn->label_words / IR_LABEL_WORDS;
  if (sn->label_words > 0 && sn->label_pos && ir->label_pos)
    memcpy(ir->label_pos, sn->label_pos, sizeof(int32_t) * (size_t)sn->label_words);

  for (int t = sn->num_sw; t < ir->num_switch_tables; t++)
    tcc_free(ir->switch_tables[t].targets);
  ir->num_switch_tables = sn->num_sw;
  for (int t = 0; t < sn->num_sw; t++) {
    ir->switch_tables[t].default_target = sn->sw_defaults[t];
    int ne = ir->switch_tables[t].num_entries;
    if (ne > 0 && sn->sw_targets[t])
      memcpy(ir->switch_tables[t].targets, sn->sw_targets[t], sizeof(int) * (size_t)ne);
  }

  for (int b = 0; b < cur_nb; b++) {
    IRPhiNode *p = ssa->block_phis[b];
    while (p) {
      IRPhiNode *nx = p->next;
      tcc_free(p->operands);
      tcc_free(p);
      p = nx;
    }
    ssa->block_phis[b] = NULL;
  }
  if (cur_nb != sn->num_blocks)
    ssa->block_phis = tcc_realloc(ssa->block_phis,
                                  sizeof(IRPhiNode *) * (size_t)(sn->num_blocks > 0 ? sn->num_blocks : 1));
  for (int b = 0; b < sn->num_blocks; b++)
    ssa->block_phis[b] = sn->phis[b];
  ssa->next_ssa_vreg = sn->next_ssa_vreg;
  if (ssa->block_after) {
    for (int b = 0; b < ssa->block_after_len; b++)
      ssa->block_after[b] = -1;
  }

  if (sn->cfg_copy) {
    if (*cfgp)
      tcc_ir_cfg_free(*cfgp);
    *cfgp = sn->cfg_copy;
    sn->cfg_copy = NULL;
    ssa->cfg = *cfgp;
  }
  tcc_ir_check_ssa(ssa);

  early_ssa_snap_free(sn, 0);
}

static void run_early_ssa_post_deconstruct(TCCIRState *ir)
{
  if (TCC_OPT(tcc_state, opt_jump_threading)) {
    for (int i = 0; i < 4; i++) {
      int c = tcc_ir_opt_jump_threading(ir);
      c += tcc_ir_opt_eliminate_fallthrough(ir);
      c += tcc_ir_opt_jumpif_invert(ir, 0);
      if (TCC_OPT(tcc_state, opt_dce)) {
        c += tcc_ir_opt_orphan_cmp_elim(ir);
        c += tcc_ir_opt_dce(ir);
      }
      if (!c)
        break;
      tcc_ir_opt_compact_nops(ir);
    }
    canon_loop_header_branches(ir);
  }
}

static void run_early_ssa_finish_last(TCCIRState *ir, IRCFG **cfgp, IRSSAState **ssap, int *key, int key_n)
{
  IRCFG *cfg = *cfgp;
  IRSSAState *ssa = *ssap;
  int did_rotate = 0;
  if (!tcc_ir_opt_pass_disabled("ssa:rotate")) {
    IRSSAOptCtx rctx;
    tcc_ir_ssa_opt_init(&rctx, ir, ssa, cfg);
    did_rotate = ssa_opt_rotate(&rctx);
    DUMP_IR_AFTER_PASS(ir, "ssa:rotate");
    if (did_rotate) {
      if (TCC_OPT(tcc_state, opt_const_prop)) {
        if (!tcc_ir_opt_pass_disabled("ssa:sccp"))
          ssa_opt_sccp(&rctx);
        if (!tcc_ir_opt_pass_disabled("ssa:cprop"))
          ssa_opt_cprop(&rctx);
        if (!tcc_ir_opt_pass_disabled("ssa:fold"))
          ssa_opt_fold(&rctx);
        if (!tcc_ir_opt_pass_disabled("ssa:branch"))
          ssa_opt_branch(&rctx);
        if (!tcc_ir_opt_pass_disabled("ssa:phi_simplify"))
          ssa_opt_phi_simplify(&rctx);
        if (!tcc_ir_opt_pass_disabled("ssa:cprop"))
          ssa_opt_cprop(&rctx);
        ssa_opt_dce_light(&rctx);
        tcc_ir_ssa_opt_rebuild(&rctx);
      }
      if (!key)
        ssa_opt_lay_out_ssa(&rctx);
    }
    cfg = rctx.cfg;
    ssa = rctx.ssa;
    tcc_ir_ssa_opt_free(&rctx);
  } else {
    DUMP_IR_AFTER_PASS(ir, "ssa:rotate");
  }
  if (key)
    ssa_opt_unshuffle_blocks_keep_ssa(ir, &cfg, ssa, key, key_n);
  tcc_ir_ssa_deconstruct(ir, cfg, ssa);
  tcc_ir_ssa_free(ssa);
  tcc_ir_cfg_free(cfg);
  *cfgp = NULL;
  *ssap = NULL;
  run_early_ssa_post_deconstruct(ir);
  DUMP_IR_AFTER_PASS(ir, "ssa:early");
}

static int run_early_ssa_step(TCCIRState *ir, int next_kind, int allow_unroll)
{
  IRCFG *cfg = NULL;
  IRSSAState *ssa = NULL;
  if (!ir || !tcc_state || TCC_OPT(tcc_state, optimize) < 1 || tcc_ir_opt_pass_disabled("ssa:early"))
    return EARLY_DID_NONE;
  int key_n = 0, *key = ssa_opt_shuffle_blocks(ir, &key_n);
  if (!tcc_ir_ssa_prepare(ir, &cfg, &ssa)) {
    tcc_free(key);
    return EARLY_DID_NONE;
  }
  tcc_ir_opt_run_ssa_early(ir, cfg, ssa);
  cfg = ssa->cfg;

  if (next_kind == EARLY_NEXT_NONE) {
    run_early_ssa_finish_last(ir, &cfg, &ssa, key, key_n);
    return EARLY_DID_NONE;
  }

  int want_dump = (tcc_state->dump_ir_passes != NULL);
  int need_snap = want_dump || tcc_ir_cfg_has_cycle(ir);
  EarlySsaSnap snap;
  memset(&snap, 0, sizeof(snap));
  int *saved_key = NULL;
  if (need_snap) {
    early_ssa_snap_save(&snap, ir, cfg, ssa, key != NULL);
    if (key && key_n > 0) {
      saved_key = tcc_malloc(sizeof(int) * (size_t)key_n);
      memcpy(saved_key, key, sizeof(int) * (size_t)key_n);
    }
  }

  if (key)
    ssa_opt_unshuffle_blocks_keep_ssa(ir, &cfg, ssa, key, key_n);
  tcc_ir_ssa_deconstruct(ir, cfg, ssa);
  run_early_ssa_post_deconstruct(ir);

  IRQuadCompact *dump_ins = NULL;
  IROperand *dump_pool = NULL;
  int dump_ni = 0, dump_np = 0;
  if (want_dump) {
    dump_ni = ir->next_instruction_index;
    if (dump_ni > 0) {
      dump_ins = tcc_malloc(sizeof(IRQuadCompact) * (size_t)dump_ni);
      memcpy(dump_ins, ir->compact_instructions, sizeof(IRQuadCompact) * (size_t)dump_ni);
    }
    dump_np = ir->iroperand_pool_count;
    if (dump_np > 0) {
      dump_pool = tcc_malloc(sizeof(IROperand) * (size_t)dump_np);
      memcpy(dump_pool, ir->iroperand_pool, sizeof(IROperand) * (size_t)dump_np);
    }
  }

  int did = EARLY_DID_NONE;
  if (next_kind == EARLY_NEXT_SLOTS_OR_UNROLL && TCC_OPT(tcc_state, opt_dead_store) &&
      tcc_ir_opt_sra(ir) + tcc_ir_opt_dse(ir) + tcc_ir_opt_dead_local_slot_elim(ir) > 0) {
    did = EARLY_DID_SLOTS;
  } else if (allow_unroll && ssa_opt_early_unroll(ir)) {
    did = EARLY_DID_UNROLL;
  }

  if (did != EARLY_DID_NONE) {
    if (want_dump) {
      IRQuadCompact *cur_ins = ir->compact_instructions;
      IROperand *cur_pool = ir->iroperand_pool;
      int cur_ni = ir->next_instruction_index, cur_is = ir->compact_instructions_size;
      int cur_np = ir->iroperand_pool_count, cur_pc = ir->iroperand_pool_capacity;
      ir->compact_instructions = dump_ins;
      ir->next_instruction_index = dump_ni;
      ir->compact_instructions_size = dump_ni;
      ir->iroperand_pool = dump_pool;
      ir->iroperand_pool_count = dump_np;
      ir->iroperand_pool_capacity = dump_np;
      DUMP_IR_AFTER_PASS(ir, "ssa:early");
      ir->compact_instructions = cur_ins;
      ir->next_instruction_index = cur_ni;
      ir->compact_instructions_size = cur_is;
      ir->iroperand_pool = cur_pool;
      ir->iroperand_pool_count = cur_np;
      ir->iroperand_pool_capacity = cur_pc;
    }
    tcc_free(dump_ins);
    tcc_free(dump_pool);
    tcc_free(saved_key);
    if (need_snap)
      early_ssa_snap_free(&snap, 1);
    tcc_ir_ssa_free(ssa);
    tcc_ir_cfg_free(cfg);
    return did;
  }

  tcc_free(dump_ins);
  tcc_free(dump_pool);
  if (need_snap) {
    early_ssa_snap_restore(&snap, ir, &cfg, ssa);
    run_early_ssa_finish_last(ir, &cfg, &ssa, saved_key, key_n);
  } else {
    tcc_free(saved_key);
    tcc_ir_ssa_free(ssa);
    tcc_ir_cfg_free(cfg);
  }
  return EARLY_DID_NONE;
}

/* Loops of few known trips are unrolled between rounds of early SSA: the copies
 * fold like any straight code, and that is what brings the enclosing loop within
 * the unroller's budget. */
#define EARLY_UNROLL_LEVELS 3
static void run_early_ssa_stage(TCCIRState *ir)
{
  ir->clt_done = 0;
  if (!tcc_state || !TCC_OPT(tcc_state, opt_loop_unroll) || tcc_ir_opt_pass_disabled("ssa:early") ||
      tcc_ir_opt_pass_disabled("ssa:early_unroll")) {
    run_early_ssa_step(ir, EARLY_NEXT_NONE, 0);
    return;
  }
  if (run_early_ssa_step(ir, EARLY_NEXT_UNROLL, 1) != EARLY_DID_UNROLL)
    return;
  for (int level = 0; level < EARLY_UNROLL_LEVELS; level++) {
    ir->clt_done = 0;
    tcc_ir_opt_compact_nops(ir);
    DUMP_IR_AFTER_PASS(ir, "ssa:early_unroll");
    int allow_next = (level + 1 < EARLY_UNROLL_LEVELS);
    int r = run_early_ssa_step(ir, EARLY_NEXT_SLOTS_OR_UNROLL, allow_next);
    if (r == EARLY_DID_NONE)
      return;
    if (r == EARLY_DID_SLOTS) {
      ir->clt_done = 0;
      tcc_ir_opt_compact_nops(ir);
      int r2 = run_early_ssa_step(ir, allow_next ? EARLY_NEXT_UNROLL : EARLY_NEXT_NONE, allow_next);
      if (r2 != EARLY_DID_UNROLL)
        return;
    }
  }
}

/* ================================================================== */
/*  Phase 1: propagation + early CSE                                  */
/* ================================================================== */
static void run_propagation_passes(TCCIRState *ir)
{
  {
    IROptCtx prop_ctx;
    tcc_ir_opt_ctx_init(&prop_ctx, ir);
    tcc_ir_opt_run_group(&prop_ctx, &propagation_group);
    tcc_ir_opt_ctx_free(&prop_ctx);
  }
  dbg_scan_overlap(ir, "P1-after-prop-group");

  tcc_state->ir_post_float_narrow = 1;

  DUMP_IR_AFTER_PASS(ir, "propagation_group");

  tcc_ir_opt_compact_nops(ir);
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
/*  Phase 3: store/load forwarding + memory-group passes              */
/* ================================================================== */
/* ================================================================== */
/*  Phase 4: dead-store, call-result, late cleanup                    */
/* ================================================================== */
static void run_dead_store_and_cleanup(TCCIRState *ir)
{
  /* `mem_inline` in `run_propagation_passes` expands `memcpy(&local, ...)` into
   * `T = Addr[StackLoc] + k; *T = ...`; fold those direct stack-slot derefs
   * before DSE, dead-local-slot elimination, NRVO and SRA inspect the frame. */
  if (TCC_OPT(tcc_state, opt_const_prop) && !tcc_ir_opt_pass_disabled("ssa:stack_addr_simplify"))
  {
    if (tcc_ir_opt_stack_addr_simplify_ex(ir, 1) > 0 && TCC_OPT(tcc_state, opt_dce))
      tcc_ir_opt_dce(ir);
  }

  {
    IROptCtx cr_ctx;
    tcc_ir_opt_ctx_init(&cr_ctx, ir);
    if (TCC_OPT(tcc_state, opt_dead_store))
      tcc_ir_opt_gens_call_result_ex(&cr_ctx);
    tcc_ir_opt_ctx_free(&cr_ctx);
  }

  if (TCC_OPT(tcc_state, opt_dead_store))
    tcc_ir_opt_dead_init_via_call(ir);
  DUMP_IR_AFTER_PASS(ir, "ZZ_dead_init_via_call");

  {
    const IRPassGroup *cleanup_group = &late_cleanup_group;
    IROptCtx cleanup_ctx;
    tcc_ir_opt_ctx_init(&cleanup_ctx, ir);
    tcc_ir_opt_run_group(&cleanup_ctx, cleanup_group);
    tcc_ir_opt_ctx_free(&cleanup_ctx);
    DUMP_IR_AFTER_PASS(ir, "ZZ_late_cleanup_1");

    if (TCC_OPT(tcc_state, opt_dead_store)) {
      for (int iter = 0; iter < 4; iter++) {
        IROptCtx ctx_cr;
        tcc_ir_opt_ctx_init(&ctx_cr, ir);
        int ch = tcc_ir_opt_gens_call_result_ex(&ctx_cr);
        tcc_ir_opt_ctx_free(&ctx_cr);
        if (ch == 0)
          break;
        IROptCtx ctx_lc;
        tcc_ir_opt_ctx_init(&ctx_lc, ir);
        tcc_ir_opt_run_group(&ctx_lc, cleanup_group);
        tcc_ir_opt_ctx_free(&ctx_lc);
      }
    }
  }

  /* Late, for the reason spelled out below: an early run would hide the reads
   * from the interprocedural const cascades.  Unlike the address CSE it keeps
   * one direct SYMREF lvalue read in the IR, so the post-codegen reader
   * analyses stay sound. */
  if (TCC_OPT(tcc_state, optimize) >= 1)
    tcc_ir_opt_global_deref_cse(ir);

  /* Runs on the single-load shape global_deref_cse produces. */
  if (TCC_OPT(tcc_state, optimize) >= 1 && tcc_ir_opt_bitfield_unit_narrow(ir) > 0)
    tcc_ir_opt_compact_nops(ir);

  /* NOTE: a "late" symbol-address CSE run (lval loads/stores and symref
   * indexed bases rebased onto a hoisted address — see
   * tcc_ir_opt_symaddr_cse_late) is NOT invoked: the TU-level analyses that
   * run AFTER codegen (purity inference, detect_const_result, write
   * summaries, tu_no_readers, post-opt auto-inline marking) all pattern-match
   * SYMREF operand shapes in the final IR.  Hiding accesses behind a vreg
   * base either blinds interprocedural folds (20040629-1 main 11 -> 2214) or
   * risks unsound summaries (a static whose reads became vreg-based looks
   * reader-free to tu_dead_statics).  The remaining duplicate-literal-load
   * gap belongs at the MACHINE level: extend codegen's single-entry
   * cached_global_sym reuse cache instead. */

#ifdef CONFIG_TCC_DEBUG
  if (tcc_state->dump_ir) {
    printf("=== IR AFTER LOOP ROTATION ===\n");
    tcc_ir_show(ir);
    printf("=== END IR AFTER LOOP ROTATION ===\n");
  }
#endif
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
  if (!tcc_ir_opt_pass_disabled("pack64_implicit"))
    tcc_ir_opt_pack64_implicit(ir);
  if (!tcc_ir_opt_pass_disabled("select"))
    tcc_ir_opt_select(ir);
}

void tcc_ir_opt_run_post_ssa_passes(TCCIRState *ir)
{
  if (!ir || !tcc_state || TCC_OPT(tcc_state, optimize) < 1)
    return;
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
static int opt_pre_ssa_cfg_cleanup(TCCIRState *ir)
{
  int total = 0;
  for (int outer = 0; outer < 3; outer++) {
    int ch = 0;
    for (int i = 0; i < 8; i++) {
      int c = tcc_ir_opt_jump_threading(ir);
      c += tcc_ir_opt_bool_diamond_branch(ir);
      c += tcc_ir_opt_eliminate_fallthrough(ir);
      c += tcc_ir_opt_jumpif_invert(ir, 0);
      if (c)
        tcc_ir_opt_compact_nops(ir);
      if (TCC_OPT(tcc_state, opt_dce)) {
        c += tcc_ir_opt_orphan_cmp_elim(ir);
        c += tcc_ir_opt_dce(ir);
      }
      ch += c;
      if (!c)
        break;
    }
    if (outer == 0 && !ch)
      break;
    IROptCtx cl_ctx;
    tcc_ir_opt_ctx_init(&cl_ctx, ir);
    if (TCC_OPT(tcc_state, opt_dead_store))
      ch += tcc_ir_opt_gens_call_result_ex(&cl_ctx);
    tcc_ir_opt_ctx_free(&cl_ctx);
    total += ch;
    if (!ch)
      break;
  }
  canon_loop_header_branches(ir);
  return total;
}

void tcc_ir_opt_run_pre_ssa_passes(TCCIRState *ir)
{
  int ra_ch;
  dbg_scan_overlap(ir, "ssa_regalloc_entry");

  OPT_FLAT_PASS(ir, ra_ch, "sret_nrvo", TCC_OPT(tcc_state, optimize) > 0, tcc_ir_opt_sret_nrvo(ir));
  OPT_FLAT_PASS(ir, ra_ch, "ssa:mem_init", 1, ssa_opt_mem_init(ir));

  OPT_FLAT_PASS(ir, ra_ch, "ssa:cfg_cleanup",
                TCC_OPT(tcc_state, optimize) >= 1 && TCC_OPT(tcc_state, opt_jump_threading),
                opt_pre_ssa_cfg_cleanup(ir));

  OPT_FLAT_PASS(ir, ra_ch, "ssa:stack_addr_simplify", TCC_OPT(tcc_state, opt_const_prop),
                tcc_ir_opt_stack_addr_simplify(ir));

  OPT_FLAT_PASS(ir, ra_ch, "ssa:reroll", TCC_OPT(tcc_state, opt_reroll),
                ssa_opt_reroll(ir) ? (tcc_ir_opt_compact_nops(ir), 1) : 0);

  OPT_FLAT_PASS(ir, ra_ch, "ssa:licm", TCC_OPT(tcc_state, opt_licm), ssa_opt_licm(ir));

  OPT_FLAT_PASS(ir, ra_ch, "ssa:licm_global_load", TCC_OPT(tcc_state, opt_licm),
                ssa_opt_licm_global_load(ir));

  OPT_FLAT_PASS(ir, ra_ch, "ssa:licm_field_ptr", TCC_OPT(tcc_state, opt_licm),
                ssa_opt_licm_field_ptr_load(ir));

#ifdef TCC_TARGET_X86_64
  OPT_FLAT_PASS(ir, ra_ch, "ssa:sum_idiom",
                TCC_OPT(tcc_state, optimize) >= 2 && !TCC_OPT(tcc_state, optimize_size),
                tcc_ir_opt_x86_sum_idiom(ir));
#endif

  OPT_FLAT_PASS(ir, ra_ch, "ssa:loop_guard_elim", TCC_OPT(tcc_state, optimize) >= 1,
                tcc_ir_opt_loop_guard_elim(ir));

  OPT_FLAT_PASS(ir, ra_ch, "ssa:bounds_iv", TCC_OPT(tcc_state, optimize) >= 1,
                tcc_ir_opt_bounds_iv(ir));

  OPT_FLAT_PASS(ir, ra_ch, "ssa:first_iter_exit",
                TCC_OPT(tcc_state, optimize) >= 1 && TCC_OPT(tcc_state, opt_const_prop),
                ssa_opt_first_iter_exit(ir));

  OPT_FLAT_PASS(ir, ra_ch, "ssa:ptr_iv_exit_subst",
                TCC_OPT(tcc_state, optimize) >= 1 && TCC_OPT(tcc_state, opt_const_prop),
                ssa_opt_ptr_iv_exit_subst(ir));

  /* Again: a loop whose calls or tests the passes since early SSA removed. */
  OPT_FLAT_PASS(ir, ra_ch, "ssa:loop_const_sim", TCC_OPT(tcc_state, opt_loop_unroll),
                ssa_opt_loop_const_sim(ir));
  ir->unrolled_table_loads = 0;

#ifdef TCC_TARGET_X86_64
  {
    int vz_ch = 0;
    OPT_FLAT_PASS(ir, vz_ch, "ssa:vectorize",
                  TCC_OPT(tcc_state, optimize) >= 2 && !TCC_OPT(tcc_state, optimize_size),
                  tcc_ir_opt_x86_vectorize(ir));
    (void)vz_ch;
  }
#endif

  OPT_FLAT_PASS(ir, ra_ch, "ssa:iv_strength_reduction", TCC_OPT(tcc_state, opt_iv_strength_red),
                ssa_opt_iv_strength_reduction(ir));

  OPT_FLAT_PASS(ir, ra_ch, "ssa:loop_unroll_partial",
                TCC_OPT(tcc_state, opt_loop_unroll) && TCC_OPT(tcc_state, opt_unroll_loops) &&
                    TCC_OPT(tcc_state, optimize) >= 2 && !TCC_OPT(tcc_state, optimize_size),
                ssa_opt_loop_unroll_partial(ir));

  tcc_ir_opt_compact_nops(ir);

  if (tcc_state && TCC_OPT(tcc_state, optimize) > 0)
    tcc_ir_compact_temps(ir);

  ir->sra_var_lo = ir->sra_var_hi = -1;
  ir_opt_frame_ptr_free(ir);
  if (tcc_state && TCC_OPT(tcc_state, optimize) > 0 && !tcc_ir_opt_pass_disabled("sra")) {
    tcc_ir_opt_sra(ir);
    tcc_ir_dump_after_pass(ir, "sra");
  }
  if (tcc_state && TCC_OPT(tcc_state, optimize) > 0 && !tcc_ir_opt_pass_disabled("param_home_fwd")) {
    tcc_ir_opt_param_home_fwd(ir);
    tcc_ir_dump_after_pass(ir, "param_home_fwd");
  }
}

int tcc_ir_opt_run_ssa_stage(TCCIRState *ir, struct IRCFG **out_cfg,
                             struct IRSSAState **out_ssa)
{
  tcc_ir_opt_run_pre_ssa_passes(ir);
  int key_n = 0, *key = ssa_opt_shuffle_blocks(ir, &key_n);
  if (!tcc_ir_ssa_prepare(ir, out_cfg, out_ssa)) {
    tcc_free(key);
    return 0;
  }
  tcc_ir_opt_run_ssa_pipeline(ir, *out_cfg, *out_ssa);
  ssa_opt_unshuffle_blocks_keep_ssa(ir, out_cfg, *out_ssa, key, key_n);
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

  run_ssa_prep_passes(ir);
  run_early_ssa_stage(ir);
  run_propagation_passes(ir);
  run_dead_store_and_cleanup(ir);
  if (TCC_OPT(tcc_state, optimize) == 0)
    run_o0_post_pipeline_passes(ir);

  analyze_function_properties(ir, sym, func_var, nonstatic_global_copier_out);

  /* Run before register allocation (e.g. ra:fwd_diamond), which can remove
     one incoming copy of a merged pointer and leave only the sret-derived def. */
  if (TCC_OPT(tcc_state, opt_dead_store))
    tcc_ir_analyze_pure_via_sret(ir, sym);
}
