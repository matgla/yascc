/*
 *  TCC IR - SSA constant-trip loop unrolling (ssa:early_unroll)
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

/* Unrolls small constant-trip loops directly in SSA form via cfg_edit.c
 * (ssa_edit_copy_block_chain, ssa_edit_redirect, ssa_edit_preheader) without
 * leaving SSA or moving blocks in flat memory:
 *   1. Threading 1-trip leaving back-edges directly to the loop exit.
 *   2. Closed-form elimination of pure-IV loops (constant and guarded symbolic).
 *   3. Full constant-trip unrolling of top-tested, bottom-tested, and
 *      frontend `for`-layout (`header -> body -> step -> header`) loops.
 *   4. Mid-exit constant-control loop unrolling (Zig mem.readInt / blake3). */

#define USING_GLOBALS

#include "ir.h"
#include "ssa_opt.h"
#include "opt_loop_utils.h"
#include "opt_range.h"
#include "opt_utils.h"
#include "opt_xform.h"

#define EU_MAX_SPAN      256
#define EU_MAX_CHAIN      64
#define EU_MAX_PHIS       64
#define EU_MX_MAX_TRIP    16
#define EU_MX_MAX_TOTAL  192
#define EU_MX_MAX_VARS    64
#define EU_MX_MAX_ESC     32
#define EU_MX_MAX_FWD      8
#define EU_MX_MAX_FWD_RD   4

static int eu_has_slot3(int op)
{
  return ir_op_has(op, IROP_A_SLOT3) || op == TCCIR_OP_LOAD_POSTINC || op == TCCIR_OP_STORE_POSTINC;
}

static int eu_is_def_quad(TCCIRState *ir, const IRQuadCompact *q)
{
  if (!irop_config[q->op].has_dest)
    return 0;
  if (q->op == TCCIR_OP_STORE_INDEXED || q->op == TCCIR_OP_STORE_POSTINC ||
      q->op == TCCIR_OP_FUNCPARAMVAL || q->op == TCCIR_OP_FUNCPARAMVOID)
    return 0;
  if (q->op == TCCIR_OP_STORE) {
    IROperand d = tcc_ir_op_get_dest(ir, (IRQuadCompact *)q);
    if (d.is_lval)
      return 0;
  }
  return 1;
}

static int eu_last_non_nop(TCCIRState *ir, const IRBasicBlock *bb)
{
  for (int i = bb->end_idx - 1; i >= bb->start_idx; i--) {
    if (ir->compact_instructions[i].op != TCCIR_OP_NOP)
      return i;
  }
  return -1;
}

static int eu_prev_non_nop(TCCIRState *ir, const IRBasicBlock *bb, int before)
{
  for (int i = before - 1; i >= bb->start_idx; i--) {
    if (ir->compact_instructions[i].op != TCCIR_OP_NOP)
      return i;
  }
  return -1;
}

static int eu_block_reads_flags(TCCIRState *ir, const IRBasicBlock *bb)
{
  for (int i = bb->start_idx; i < bb->end_idx; i++) {
    int op = ir->compact_instructions[i].op;
    if (op == TCCIR_OP_NOP)
      continue;
    return op == TCCIR_OP_JUMPIF || op == TCCIR_OP_SETIF || op == TCCIR_OP_SELECT ||
           ir_op_has(op, IR_HZ_FLAGS_READ);
  }
  return 0;
}

/* Ensure any loop exit jumping past the end of compact_instructions (in a void
 * function without an explicit RETURNVOID block) lands on a real CFG block. */
static void eu_materialize_epilogue_void(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const int n = ir->next_instruction_index;
  if (n <= 0 || !cfg || cfg->num_blocks <= 0)
    return;

  int need_epilogue = 0;
  for (int i = 0; i < n && !need_epilogue; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if ((q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF) &&
        (int)tcc_ir_op_dest_imm(ir, q) == n)
      need_epilogue = 1;
  }
  if (!need_epilogue) {
    int last_b = cfg->num_blocks - 1;
    int li = eu_last_non_nop(ir, &cfg->blocks[last_b]);
    if (li >= 0 && ir->compact_instructions[li].op == TCCIR_OP_JUMPIF)
      need_epilogue = 1;
  }
  if (!need_epilogue)
    return;

  const int nb = cfg->num_blocks;
  int *keep = tcc_malloc(sizeof(int) * (size_t)(nb + 1));
  int *ends = tcc_malloc(sizeof(int) * (size_t)(nb + 1));
  for (int b = 0; b < nb; b++) {
    keep[b] = cfg->blocks[b].start_idx;
    ends[b] = cfg->blocks[b].end_idx;
  }
  keep[nb] = n;
  ends[nb] = n + 1;
  insert_instr_at(ir, n, TCCIR_OP_RETURNVOID, IROP_NONE, IROP_NONE, IROP_NONE);
  ir->compact_instructions[n].is_jump_target = 1;
  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if ((q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF) &&
        (int)tcc_ir_op_dest_imm(ir, q) > n)
      tcc_ir_op_set_dest(ir, q, irop_make_imm32(-1, n, IROP_BTYPE_INT32));
  }
  for (int t = 0; t < ir->num_switch_tables; t++) {
    TCCIRSwitchTable *tbl = &ir->switch_tables[t];
    if (tbl->default_target > n)
      tbl->default_target = n;
    for (int j = 0; j < tbl->num_entries; j++)
      if (tbl->targets[j] > n)
        tbl->targets[j] = n;
  }
  IRCFG *new_cfg = tcc_ir_cfg_build_keep(ir, keep, nb + 1);
  tcc_ir_cfg_compute_dominators(new_cfg);
  if (new_cfg->num_blocks == nb + 1) {
    ctx->ssa->block_phis = tcc_realloc(ctx->ssa->block_phis,
                                       sizeof(IRPhiNode *) * (size_t)new_cfg->num_blocks);
    ctx->ssa->block_phis[nb] = NULL;
    if (ctx->ssa->block_after) {
      int old_len = ctx->ssa->block_after_len;
      if (new_cfg->num_blocks > old_len) {
        ctx->ssa->block_after = tcc_realloc(ctx->ssa->block_after,
                                            sizeof(int) * (size_t)new_cfg->num_blocks);
        for (int b = old_len; b < new_cfg->num_blocks; b++)
          ctx->ssa->block_after[b] = -1;
        ctx->ssa->block_after_len = new_cfg->num_blocks;
      }
    }
  } else {
    const int nnb = new_cfg->num_blocks;
    int *in_b = tcc_malloc(sizeof(int) * (size_t)nb);
    int *out_b = tcc_malloc(sizeof(int) * (size_t)nb);
    for (int ob = 0; ob < nb; ob++) {
      int s = keep[ob], en = ends[ob];
      in_b[ob] = (s >= 0 && s < new_cfg->num_instrs) ? new_cfg->instr_to_block[s] : 0;
      out_b[ob] = (en > s && en - 1 < new_cfg->num_instrs) ? new_cfg->instr_to_block[en - 1] : in_b[ob];
    }
    IRPhiNode **nphis = tcc_mallocz(sizeof(IRPhiNode *) * (size_t)nnb);
    for (int ob = 0; ob < nb; ob++)
      nphis[in_b[ob]] = ctx->ssa->block_phis[ob];
    for (int b = 0; b < nnb; b++) {
      for (IRPhiNode *phi = nphis[b]; phi; phi = phi->next) {
        for (int k = 0; k < phi->num_operands; k++) {
          int op = phi->operands[k].pred_block;
          if (op >= 0 && op < nb)
            phi->operands[k].pred_block = out_b[op];
        }
      }
    }
    tcc_free(ctx->ssa->block_phis);
    ctx->ssa->block_phis = nphis;
    if (ctx->ssa->block_after) {
      int *nafter = tcc_malloc(sizeof(int) * (size_t)nnb);
      for (int b = 0; b < nnb; b++)
        nafter[b] = -1;
      for (int ob = 0; ob < nb && ob < ctx->ssa->block_after_len; ob++) {
        int af = ctx->ssa->block_after[ob];
        if (af >= 0 && af < nb)
          nafter[in_b[ob]] = out_b[af];
      }
      tcc_free(ctx->ssa->block_after);
      ctx->ssa->block_after = nafter;
      ctx->ssa->block_after_len = nnb;
    }
    tcc_free(in_b);
    tcc_free(out_b);
  }
  tcc_free(keep);
  tcc_free(ends);
  ctx->ssa->cfg = new_cfg;
  tcc_ir_cfg_free(cfg);
  ctx->cfg = new_cfg;
  tcc_ir_ssa_opt_rebuild(ctx);
}

/* Resolve an SSA TEMP (chasing up to 6 single-def ASSIGN/LOAD copies) to a
 * 32-bit integer constant. */
static int eu_resolve_const_i32(IRSSAOptCtx *ctx, int32_t vr, int32_t *out)
{
  TCCIRState *ir = ctx->ir;
  uint8_t load_bt[6];
  uint8_t load_uns[6];
  int nloads = 0;
  for (int hop = 0; hop < 6; hop++) {
    if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
      return 0;
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
      return 0;
    IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
    if (dq->op != TCCIR_OP_ASSIGN && dq->op != TCCIR_OP_LOAD)
      return 0;
    IROperand d = tcc_ir_op_get_dest(ir, dq);
    IROperand s = tcc_ir_op_get_src1(ir, dq);
    if (d.is_lval || irop_is_llocal(d) || tcc_ir_operand_names_volatile_var(ir, d))
      return 0;
    int dbt = irop_get_btype(d);
    if (dbt != IROP_BTYPE_INT32 && dbt != IROP_BTYPE_INT16 && dbt != IROP_BTYPE_INT8)
      return 0;
    if (irop_is_immediate(s) && !s.is_lval) {
      int32_t v = (int32_t)irop_get_imm64_ex(ir, s);
      for (int k = nloads - 1; k >= 0; k--) {
        if (load_bt[k] == IROP_BTYPE_INT8)
          v = load_uns[k] ? (int32_t)(uint8_t)v : (int32_t)(int8_t)v;
        else if (load_bt[k] == IROP_BTYPE_INT16)
          v = load_uns[k] ? (int32_t)(uint16_t)v : (int32_t)(int16_t)v;
      }
      *out = v;
      return 1;
    }
    int sbt = irop_get_btype(s);
    if (irop_get_tag(s) != IROP_TAG_VREG || s.is_lval || irop_is_llocal(s) || irop_is_sym(s) ||
        (sbt != IROP_BTYPE_INT32 && sbt != IROP_BTYPE_INT16 && sbt != IROP_BTYPE_INT8))
      return 0;
    if (dq->op == TCCIR_OP_LOAD && (sbt == IROP_BTYPE_INT8 || sbt == IROP_BTYPE_INT16)) {
      load_bt[nloads] = (uint8_t)sbt;
      load_uns[nloads] = (uint8_t)s.is_unsigned;
      nloads++;
    }
    vr = irop_get_vreg(s);
  }
  return 0;
}

/* Unwrap single-def `T <- X` / `T <- X & #-1` value copies in SSA. */
static int32_t eu_unwrap_value_copies(IRSSAOptCtx *ctx, int32_t vr)
{
  TCCIRState *ir = ctx->ir;
  for (int hop = 0; hop < 6; hop++) {
    if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
      break;
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
      break;
    IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
    if (dq->op != TCCIR_OP_ASSIGN && dq->op != TCCIR_OP_AND)
      break;
    IROperand d = tcc_ir_op_get_dest(ir, dq);
    IROperand s1 = tcc_ir_op_get_src1(ir, dq);
    if (d.is_lval || s1.is_lval || irop_get_tag(s1) != IROP_TAG_VREG ||
        irop_is_llocal(s1) || irop_is_sym(s1) ||
        irop_get_btype(d) != IROP_BTYPE_INT32 || irop_get_btype(s1) != IROP_BTYPE_INT32)
      break;
    if (dq->op == TCCIR_OP_AND) {
      if (tcc_ir_barrel_shift_at(ir, dq))
        break;
      IROperand s2 = tcc_ir_op_get_src2(ir, dq);
      int32_t m = 0;
      if (irop_is_immediate(s2) && !s2.is_lval)
        m = (int32_t)irop_get_imm64_ex(ir, s2);
      else if (!s2.is_lval && !eu_resolve_const_i32(ctx, irop_get_vreg(s2), &m))
        break;
      if ((uint32_t)m != 0xffffffffu)
        break;
    }
    vr = irop_get_vreg(s1);
  }
  return vr;
}

typedef struct EuLoopInfo {
  int header;
  int latch;       /* >= 0 when unique back-edge latch, else -1 */
  int nlatches;
  int noutside;
  int single_outside;
  int real_insns;
  int is_leaf;
  int is_nested;
} EuLoopInfo;

/* Collect natural loop members for header `h`.  Returns 1 if `h` is a valid
 * natural-loop header whose body is dominated by `h` and single-entry via `h`. */
static int eu_collect_loop(TCCIRState *ir, IRCFG *cfg, int h, uint8_t *member,
                           int *work, EuLoopInfo *out)
{
  const int nb = cfg->num_blocks;
  memset(member, 0, (size_t)nb);
  memset(out, 0, sizeof(*out));
  out->header = h;
  out->latch = -1;
  out->single_outside = -1;

  if (cfg->dom_tin[h] < 0)
    return 0;

  const IRBasicBlock *hb = &cfg->blocks[h];
  int wp = 0;
  member[h] = 1;
  for (int i = 0; i < hb->num_preds; i++) {
    int p = hb->preds[i];
    if (p < 0 || p >= nb || cfg->dom_tin[p] < 0)
      continue;
    if (tcc_ir_cfg_dominates(cfg, h, p)) {
      out->nlatches++;
      out->latch = (out->nlatches == 1) ? p : -1;
      if (!member[p]) {
        member[p] = 1;
        work[wp++] = p;
      }
    } else {
      out->noutside++;
      out->single_outside = (out->noutside == 1) ? p : -1;
    }
  }
  if (out->nlatches == 0 || out->noutside == 0)
    return 0;

  while (wp > 0) {
    int b = work[--wp];
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int i = 0; i < bb->num_preds; i++) {
      int p = bb->preds[i];
      if (p < 0 || p >= nb || cfg->dom_tin[p] < 0)
        continue;
      if (!tcc_ir_cfg_dominates(cfg, h, p))
        return 0; /* non-header entry from outside */
      if (!member[p]) {
        member[p] = 1;
        work[wp++] = p;
      }
    }
  }

  out->is_leaf = 1;
  int real = 0;
  for (int b = 0; b < nb; b++) {
    if (!member[b])
      continue;
    const IRBasicBlock *bb = &cfg->blocks[b];
    if (b != h) {
      for (int i = 0; i < bb->num_preds; i++) {
        int p = bb->preds[i];
        if (p >= 0 && p < nb && cfg->dom_tin[p] >= 0 && !member[p])
          return 0;
      }
    }
    for (int s = 0; s < bb->num_succs; s++) {
      int sb = bb->succs[s];
      if (sb >= 0 && sb < nb && sb != h && member[sb] && tcc_ir_cfg_dominates(cfg, sb, b))
        out->is_leaf = 0;
    }
    for (int i = bb->start_idx; i < bb->end_idx; i++) {
      if (ir->compact_instructions[i].op != TCCIR_OP_NOP)
        real++;
    }
  }
  out->real_insns = real;
  return 1;
}

static int eu_block_jump_target(IRSSAOptCtx *ctx, int jidx)
{
  IRCFG *cfg = ctx->cfg;
  int t = (int)tcc_ir_op_dest_imm(ctx->ir, &ctx->ir->compact_instructions[jidx]);
  if (t >= 0 && t < cfg->num_instrs)
    return cfg->instr_to_block[t];
  return -1;
}

static int eu_block_other_succ(const IRBasicBlock *bb, int taken_blk)
{
  for (int s = 0; s < bb->num_succs; s++) {
    if (bb->succs[s] != taken_blk)
      return bb->succs[s];
  }
  return taken_blk;
}

/* ============================================================================
 * 1. Thread 1-trip leaving back-edges
 * ============================================================================ */

static int eu_thread_leaving_back_edges(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  if (!cfg->dom_tin)
    tcc_ir_cfg_compute_dominators(cfg);

  const int nb = cfg->num_blocks;
  uint8_t *member = tcc_malloc((size_t)nb);
  int *work = tcc_malloc(sizeof(int) * (size_t)nb);
  int changed = 0;

  for (int h = 0; h < nb && !changed; h++) {
    EuLoopInfo li;
    if (!eu_collect_loop(ir, cfg, h, member, work, &li) || li.nlatches != 1)
      continue;
    int l = li.latch;
    const IRBasicBlock *lb = &cfg->blocks[l];
    const IRBasicBlock *hb = &cfg->blocks[h];
    if (lb->num_succs != 1 || lb->succs[0] != h || hb->num_succs != 2)
      continue;
    int l_last = eu_last_non_nop(ir, lb);
    if (l_last < 0 || ir->compact_instructions[l_last].op != TCCIR_OP_JUMP)
      continue;

    int jif_idx = eu_last_non_nop(ir, hb);
    if (jif_idx < 0 || ir->compact_instructions[jif_idx].op != TCCIR_OP_JUMPIF)
      continue;
    int cmp_idx = eu_prev_non_nop(ir, hb, jif_idx);
    if (cmp_idx < 0 || ir->compact_instructions[cmp_idx].op != TCCIR_OP_CMP)
      continue;
    if (eu_prev_non_nop(ir, hb, cmp_idx) >= 0)
      continue; /* header has other instructions before CMP */

    IRQuadCompact *cq = &ir->compact_instructions[cmp_idx];
    IRQuadCompact *jq = &ir->compact_instructions[jif_idx];
    if (tcc_ir_barrel_shift_at(ir, cq))
      continue;
    IROperand vop = tcc_ir_op_get_src1(ir, cq);
    IROperand lim = tcc_ir_op_get_src2(ir, cq);
    int32_t vvr = irop_get_vreg(vop);
    if (vvr < 0 || TCCIR_DECODE_VREG_TYPE(vvr) != TCCIR_VREG_TYPE_TEMP ||
        vop.is_lval || irop_is_llocal(vop) || irop_get_btype(vop) != IROP_BTYPE_INT32 ||
        irop_get_tag(lim) != IROP_TAG_IMM32 || lim.is_lval ||
        tcc_ir_operand_names_volatile_var(ir, vop))
      continue;

    int32_t latch_iv = -1;
    int nphis = 0;
    for (IRPhiNode *phi = ctx->ssa->block_phis[h]; phi; phi = phi->next) {
      nphis++;
      if (phi->dest_vreg == vvr) {
        for (int k = 0; k < phi->num_operands; k++) {
          if (phi->operands[k].pred_block == l)
            latch_iv = phi->operands[k].vreg;
        }
      }
    }
    int32_t c_val = 0;
    if (latch_iv < 0 || nphis > EU_MAX_PHIS || !eu_resolve_const_i32(ctx, latch_iv, &c_val))
      continue;

    int cond = (int)tcc_ir_op_src1_imm(ir, jq);
    int taken = evaluate_compare_condition(c_val, (int32_t)irop_get_imm64_ex(ir, lim), cond);
    if (taken < 0)
      continue;
    int taken_blk = eu_block_jump_target(ctx, jif_idx);
    int ft_blk = eu_block_other_succ(hb, taken_blk);
    int to_blk = taken ? taken_blk : ft_blk;
    if (to_blk < 0 || to_blk >= nb || member[to_blk] ||
        eu_block_reads_flags(ir, &cfg->blocks[to_blk]))
      continue;
    /* Only thread when `to_blk` sits immediately behind the latch `l` (matching
     * bottom-latch layout); an unrotated `for` step before the body stays intact
     * so `ssa:rotate` moves the step behind the body first. */
    {
      int next_i = cfg->blocks[l].end_idx;
      int to_start = cfg->blocks[to_blk].start_idx;
      while (next_i < to_start && ir->compact_instructions[next_i].op == TCCIR_OP_NOP)
        next_i++;
      if (to_start < cfg->blocks[l].end_idx || next_i != to_start)
        continue;
    }

    int32_t old_phis[EU_MAX_PHIS], latch_vals[EU_MAX_PHIS], le_copies[EU_MAX_PHIS];
    int phi_btypes[EU_MAX_PHIS];
    uint8_t phi_uns[EU_MAX_PHIS];
    int np = 0;
    for (IRPhiNode *phi = ctx->ssa->block_phis[h]; phi; phi = phi->next) {
      int32_t lv = -1;
      for (int k = 0; k < phi->num_operands; k++) {
        if (phi->operands[k].pred_block == l) {
          lv = phi->operands[k].vreg;
          break;
        }
      }
      if (lv < 0) {
        np = -1;
        break;
      }
      old_phis[np] = phi->dest_vreg;
      latch_vals[np] = lv;
      phi_btypes[np] = phi->btype ? phi->btype : IROP_BTYPE_INT32;
      phi_uns[np] = phi->is_unsigned;
      np++;
    }
    if (np < 0)
      continue;

    int map_n = (ctx->vinfo_cap > ir->next_temporary_variable ? ctx->vinfo_cap : ir->next_temporary_variable) + np + 16;
    int32_t *map = tcc_malloc(sizeof(int32_t) * (size_t)map_n);
    for (int i = 0; i < map_n; i++)
      map[i] = -1;

    ssa_edit_begin(ctx);
    int le = ssa_edit_new_block(ctx, l);
    for (int p = 0; p < np; p++) {
      int32_t nvr = ssa_edit_alloc_temp(ctx, old_phis[p]);
      le_copies[p] = nvr;
      IROperand dop = irop_make_vreg(nvr, phi_btypes[p]);
      dop.is_unsigned = phi_uns[p];
      IROperand sop = irop_make_vreg(latch_vals[p], phi_btypes[p]);
      sop.is_unsigned = phi_uns[p];
      ssa_edit_append(ctx, TCCIR_OP_ASSIGN, dop, sop, IROP_NONE);
      int opos = TCCIR_DECODE_VREG_POSITION(old_phis[p]);
      if (opos >= 0 && opos < map_n)
        map[opos] = nvr;
    }
    ssa_edit_jump(ctx, to_blk);
    ssa_edit_add_phi_edge_copy(ctx, to_blk, le, h, map, map_n);
    ssa_edit_redirect(ctx, l, h, le);
    ssa_edit_commit(ctx);
    tcc_free(map);

    for (int p = 0; p < np; p++) {
      int32_t defs[2] = { old_phis[p], le_copies[p] };
      ssa_edit_repair(ctx, defs, 2);
    }
    changed = 1;
  }

  tcc_free(work);
  tcc_free(member);
  return changed;
}

/* ============================================================================
 * 2. Counted loop elimination & full unrolling on ssa_edit_copy_block_chain
 * ============================================================================ */

typedef struct EuIV {
  int32_t phi_vr;
  int32_t init_val;
  int     has_const_init;
  int32_t step;
  int     def_idx;
  int32_t def_vr;
  int     latch_copy_idx;
} EuIV;

static int eu_swap_cond(int cond)
{
  switch (cond) {
  case TOK_EQ:  return TOK_EQ;
  case TOK_NE:  return TOK_NE;
  case TOK_LT:  return TOK_GT;
  case TOK_GT:  return TOK_LT;
  case TOK_LE:  return TOK_GE;
  case TOK_GE:  return TOK_LE;
  case TOK_ULT: return TOK_UGT;
  case TOK_UGT: return TOK_ULT;
  case TOK_ULE: return TOK_UGE;
  case TOK_UGE: return TOK_ULE;
  default:      return -1;
  }
}

/* Match `phi` in header `h` (latch `l`) as a 32-bit additive induction var. */
static int eu_match_iv(IRSSAOptCtx *ctx, IRPhiNode *phi, int h, int l,
                       const uint8_t *member, EuIV *out)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  if (phi->btype != IROP_BTYPE_INT32 || phi->is_complex || phi->ldbl)
    return 0;

  int32_t latch_vr = -1;
  int has_init = 1, seen_out = 0;
  int32_t init_val = 0;
  for (int k = 0; k < phi->num_operands; k++) {
    int pb = phi->operands[k].pred_block;
    int32_t ov = phi->operands[k].vreg;
    if (pb < 0 || pb >= cfg->num_blocks || cfg->dom_tin[pb] < 0)
      continue;
    if (pb == l) {
      latch_vr = ov;
    } else if (!member[pb]) {
      int32_t cv = 0;
      if (!eu_resolve_const_i32(ctx, ov, &cv)) {
        has_init = 0;
      } else if (!seen_out) {
        init_val = cv;
        seen_out = 1;
      } else if (cv != init_val) {
        has_init = 0;
      }
    } else {
      return 0;
    }
  }
  if (latch_vr < 0 || !seen_out || !has_init)
    return 0;

  /* Chase optional single-use ASSIGN latch copy to the ADD/SUB step. */
  int latch_copy_idx = -1;
  int32_t step_vr = latch_vr;
  for (int hop = 0; hop < 4; hop++) {
    if (step_vr < 0 || TCCIR_DECODE_VREG_TYPE(step_vr) != TCCIR_VREG_TYPE_TEMP)
      return 0;
    IRSSAVregInfo *svi = ssa_opt_vinfo(ctx, step_vr);
    if (!svi || ssa_opt_def_total(svi) != 1 || svi->def_instr < 0)
      return 0;
    int di = svi->def_instr;
    if (di >= cfg->num_instrs || !member[cfg->instr_to_block[di]])
      return 0;
    IRQuadCompact *sq = &ir->compact_instructions[di];
    if (sq->op == TCCIR_OP_ASSIGN) {
      IROperand s1 = tcc_ir_op_get_src1(ir, sq);
      if (s1.is_lval || irop_get_tag(s1) != IROP_TAG_VREG || irop_is_llocal(s1) ||
          irop_get_btype(s1) != IROP_BTYPE_INT32)
        return 0;
      if (hop == 0 && svi->use_count == 1)
        latch_copy_idx = di;
      step_vr = irop_get_vreg(s1);
      continue;
    }
    if ((sq->op == TCCIR_OP_ADD || sq->op == TCCIR_OP_SUB) && !tcc_ir_barrel_shift_at(ir, sq)) {
      IROperand s1 = tcc_ir_op_get_src1(ir, sq);
      IROperand s2 = tcc_ir_op_get_src2(ir, sq);
      int32_t base_vr = -1, imm = 0;
      if (!s1.is_lval && irop_get_tag(s1) == IROP_TAG_VREG &&
          ((irop_is_immediate(s2) && !s2.is_lval) ||
           (!s2.is_lval && eu_resolve_const_i32(ctx, irop_get_vreg(s2), &imm)))) {
        base_vr = irop_get_vreg(s1);
        if (irop_is_immediate(s2))
          imm = (int32_t)irop_get_imm64_ex(ir, s2);
        if (sq->op == TCCIR_OP_SUB)
          imm = (int32_t)(-(uint32_t)imm);
      } else if (sq->op == TCCIR_OP_ADD && !s2.is_lval && irop_get_tag(s2) == IROP_TAG_VREG &&
                 ((irop_is_immediate(s1) && !s1.is_lval) ||
                  (!s1.is_lval && eu_resolve_const_i32(ctx, irop_get_vreg(s1), &imm)))) {
        base_vr = irop_get_vreg(s2);
        if (irop_is_immediate(s1))
          imm = (int32_t)irop_get_imm64_ex(ir, s1);
      }
      if (base_vr >= 0 && imm != 0 && eu_unwrap_value_copies(ctx, base_vr) == phi->dest_vreg) {
        out->phi_vr = phi->dest_vreg;
        out->init_val = init_val;
        out->has_const_init = 1;
        out->step = imm;
        out->def_idx = di;
        out->def_vr = step_vr;
        out->latch_copy_idx = latch_copy_idx;
        return 1;
      }
    }
    return 0;
  }
  return 0;
}

static int eu_const_symbol_temp_ssa(IRSSAOptCtx *ctx, IROperand op, IROperand *symval)
{
  TCCIRState *ir = ctx->ir;
  int32_t vr = irop_get_vreg(op);
  if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP ||
      op.is_lval || irop_is_llocal(op) || irop_get_tag(op) != IROP_TAG_VREG)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
    return 0;
  IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
  if (dq->op != TCCIR_OP_ASSIGN)
    return 0;
  IROperand src = tcc_ir_op_get_src1(ir, dq);
  if (irop_get_tag(src) != IROP_TAG_SYMREF || src.is_lval || irop_get_vreg(src) >= 0)
    return 0;
  IRPoolSymref *sr = irop_get_symref_ex(ir, src);
  if (!sr || !sr->sym || irop_get_btype(src) != irop_get_btype(op))
    return 0;
  int tt = sr->sym->type.t;
  int is_const = (tt & VT_CONSTANT) ||
                 ((tt & VT_ARRAY) && sr->sym->type.ref && (sr->sym->type.ref->type.t & VT_CONSTANT));
  if (!is_const)
    return 0;
  *symval = src;
  return 1;
}

static int eu_stackoff_temp_ssa(IRSSAOptCtx *ctx, IROperand op, int32_t *out_off)
{
  TCCIRState *ir = ctx->ir;
  int32_t vr = irop_get_vreg(op);
  if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP ||
      op.is_lval || irop_is_llocal(op) || irop_get_tag(op) != IROP_TAG_VREG)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
    return 0;
  IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
  if (dq->op != TCCIR_OP_LEA && dq->op != TCCIR_OP_ASSIGN)
    return 0;
  IROperand s1 = tcc_ir_op_get_src1(ir, dq);
  if (irop_get_vreg(s1) < 0 && !s1.is_lval && irop_get_tag(s1) == IROP_TAG_STACKOFF) {
    *out_off = irop_get_stack_offset(s1);
    return 1;
  }
  return 0;
}

static int eu_fused_shifts(const int *ops, const IROperand *dests,
                           const IROperand *src1s, const IROperand *src2s,
                           int count, uint8_t *fused)
{
  int n = 0;
  memset(fused, 0, (size_t)count);
#ifdef TCC_TARGET_ARM_THUMB
  for (int r = 0; r < count; r++) {
    const int op = ops[r];
    if (op != TCCIR_OP_ADD && op != TCCIR_OP_SUB && op != TCCIR_OP_AND &&
        op != TCCIR_OP_OR && op != TCCIR_OP_XOR)
      continue;
    int def[2] = {-1, -1};
    for (int k = 0; k < 2; k++) {
      const IROperand o = k ? src2s[r] : src1s[r];
      const int32_t vr = irop_get_vreg(o);
      if (vr < 0 || o.is_lval || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP || irop_is_64bit(o))
        continue;
      int reads = 0, d = -1;
      for (int b = 0; b < count; b++) {
        reads += irop_config[ops[b]].has_src1 && irop_get_vreg(src1s[b]) == vr;
        reads += irop_config[ops[b]].has_src2 && irop_get_vreg(src2s[b]) == vr;
        if (irop_config[ops[b]].has_dest && irop_get_vreg(dests[b]) == vr)
          d = b;
      }
      if (reads == 1 && d >= 0 && d < r && !dests[d].is_lval &&
          (ops[d] == TCCIR_OP_SHL || ops[d] == TCCIR_OP_SHR || ops[d] == TCCIR_OP_SAR) &&
          irop_is_immediate(src2s[d]))
        def[k] = d;
    }
    const int rotate = op == TCCIR_OP_OR && def[0] >= 0 && def[1] >= 0 &&
                       irop_get_vreg(src1s[def[0]]) == irop_get_vreg(src1s[def[1]]) &&
                       ops[def[0]] != ops[def[1]] &&
                       irop_get_imm32(src2s[def[0]]) + irop_get_imm32(src2s[def[1]]) == 32;
    if (def[1] >= 0)
      n += !fused[def[1]], fused[def[1]] = 1;
    if (def[0] >= 0 && (rotate || (def[1] < 0 && op != TCCIR_OP_SUB)))
      n += !fused[def[0]], fused[def[0]] = 1;
  }
#else
  (void)ops; (void)dests; (void)src1s; (void)src2s;
#endif
  return n;
}

static int eu_op_loop_invariant(IRSSAOptCtx *ctx, const uint8_t *member,
                                const int *ops, const IROperand *dests,
                                int count, int32_t iv_vr, IROperand o)
{
  const int32_t vr = irop_get_vreg(o);
  if (vr < 0 || vr == iv_vr || o.is_lval || irop_is_llocal(o))
    return 0;
  if (TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP) {
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    if (vi && ssa_opt_def_total(vi) == 1) {
      if (vi->def_phi_block >= 0)
        return !member[vi->def_phi_block];
      if (vi->def_instr >= 0 && vi->def_instr < ctx->cfg->num_instrs)
        return !member[ctx->cfg->instr_to_block[vi->def_instr]];
    }
  }
  for (int b = 0; b < count; b++)
    if (irop_config[ops[b]].has_dest && irop_get_vreg(dests[b]) == vr)
      return 0;
  return 1;
}

static int eu_residual_insns(IRSSAOptCtx *ctx, const uint8_t *member,
                             const int *ops, const IROperand *dests,
                             const IROperand *src1s, const IROperand *src2s,
                             int count, int32_t iv_vr, int32_t iv_step_vr,
                             const uint8_t *fused, int *table_loads)
{
#define EU_MAX_FOLD 64
  TCCIRState *ir = ctx->ir;
  int32_t fold_vr[EU_MAX_FOLD];
  uint8_t fold_tab[EU_MAX_FOLD];
  uint8_t fold_inv[EU_MAX_FOLD];
  int nfold = 0, residual = 0;

  for (int b = 0; b < count; b++) {
    const int op = ops[b];
    int foldable = 0, tab = 0, inv = 0;
    const IROperand srcs[2] = {src1s[b], src2s[b]};
    const int nsrc = irop_config[op].has_src2 ? 2 : 1;

    if (op == TCCIR_OP_ADD || op == TCCIR_OP_SUB || op == TCCIR_OP_SHL ||
        op == TCCIR_OP_SHR || op == TCCIR_OP_SAR || op == TCCIR_OP_MUL ||
        op == TCCIR_OP_AND || op == TCCIR_OP_OR || op == TCCIR_OP_XOR ||
        op == TCCIR_OP_ASSIGN || op == TCCIR_OP_LOAD || op == TCCIR_OP_LEA) {
      foldable = 1;
      for (int k = 0; k < nsrc && foldable; k++) {
        IROperand o = srcs[k];
        IROperand symval;
        if (!o.is_lval && eu_const_symbol_temp_ssa(ctx, o, &symval))
          o = symval;
        int32_t vr = irop_get_vreg(o);
        int tag = irop_get_tag(o);
        if (op == TCCIR_OP_LEA) {
          foldable = vr < 0 && tag == IROP_TAG_STACKOFF;
          if (foldable && tcc_ir_is_const_local_table(ir, irop_get_stack_offset(o)))
            tab = 1;
          continue;
        }
        if ((vr == iv_vr || (iv_step_vr >= 0 && vr == iv_step_vr)) && vr >= 0 &&
            !(o.is_lval && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP))
          continue;
        if (vr < 0 && !o.is_lval && (tag == IROP_TAG_IMM32 || tag == IROP_TAG_I64 || tag == IROP_TAG_STACKOFF)) {
          if (tag == IROP_TAG_STACKOFF && tcc_ir_is_const_local_table(ir, irop_get_stack_offset(o)))
            tab = 1;
          continue;
        }
        int32_t ext_off = 0, ext_c = 0;
        if (vr >= 0 && !o.is_lval && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP) {
          IRSSAVregInfo *ovi = ssa_opt_vinfo(ctx, vr);
          if (ovi && ssa_opt_def_total(ovi) == 1 && ovi->def_instr >= 0 &&
              ovi->def_instr < ctx->cfg->num_instrs &&
              !member[ctx->cfg->instr_to_block[ovi->def_instr]]) {
            if (eu_resolve_const_i32(ctx, vr, &ext_c))
              continue;
            if (eu_stackoff_temp_ssa(ctx, o, &ext_off)) {
              if (tcc_ir_is_const_local_table(ir, ext_off))
                tab = 1;
              continue;
            }
          }
        }
        if (vr < 0 && !o.is_lval && tag == IROP_TAG_SYMREF) {
          IRPoolSymref *sr = irop_get_symref_ex(ir, o);
          if (sr && sr->sym) {
            int tt = sr->sym->type.t;
            if ((tt & VT_CONSTANT) ||
                ((tt & VT_ARRAY) && sr->sym->type.ref && (sr->sym->type.ref->type.t & VT_CONSTANT)))
              tab = 1;
          }
          continue;
        }
        int f = -1;
        for (int j = 0; j < nfold; j++)
          if (fold_vr[j] == vr)
            f = j;
        if (f < 0 && op == TCCIR_OP_ADD && !irop_is_64bit(o) &&
            eu_op_loop_invariant(ctx, member, ops, dests, count, iv_vr, o)) {
          foldable = !inv;
          inv = 1;
          continue;
        }
        if (vr < 0 || f < 0) {
          foldable = 0;
          break;
        }
        if (fold_inv[f] && (op != TCCIR_OP_ADD || inv) && !o.is_lval) {
          foldable = 0;
          break;
        }
        inv |= fold_inv[f] && !o.is_lval;
        if (o.is_lval && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP) {
          if (!fold_tab[f] || op != TCCIR_OP_LOAD)
            foldable = 0;
          else
            *table_loads = 1;
          continue;
        }
        tab |= fold_tab[f];
      }
    }
    IROperand d = dests[b];
    if (foldable && irop_config[op].has_dest && !d.is_lval && irop_get_vreg(d) >= 0 && nfold < EU_MAX_FOLD) {
      fold_vr[nfold] = irop_get_vreg(d);
      fold_tab[nfold] = op == TCCIR_OP_LOAD ? 0 : tab;
      fold_inv[nfold] = inv;
      nfold++;
    } else if ((op == TCCIR_OP_ASSIGN || op == TCCIR_OP_LOAD) && irop_get_vreg(src1s[b]) >= 0 &&
               !(src1s[b].is_lval && TCCIR_DECODE_VREG_TYPE(irop_get_vreg(src1s[b])) == TCCIR_VREG_TYPE_TEMP) &&
               !irop_is_llocal(src1s[b])) {
      /* register copy: coalesced or a move */
    } else if (!fused[b]) {
      residual++;
      if (op != TCCIR_OP_LOAD && op != TCCIR_OP_ASSIGN && op != TCCIR_OP_LEA) {
        for (int k = 0; k < nsrc; k++)
          residual += srcs[k].is_lval && irop_get_vreg(srcs[k]) >= 0 &&
                      TCCIR_DECODE_VREG_TYPE(irop_get_vreg(srcs[k])) == TCCIR_VREG_TYPE_TEMP;
      }
    }
  }
  return residual;
#undef EU_MAX_FOLD
}

static int eu_vreg_used_outside(IRSSAOptCtx *ctx, int32_t vr, const uint8_t *member)
{
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi)
    return 0;
  IRCFG *cfg = ctx->cfg;
  for (int u = 0; u < vi->use_count; u++) {
    if (vi->uses[u].kind == SSA_USE_PHI) {
      int blk = vi->uses[u].idx;
      if (blk >= 0 && blk < cfg->num_blocks && !member[blk])
        return 1;
    } else {
      int idx = vi->uses[u].idx;
      if (idx >= 0 && idx < cfg->num_instrs && !member[cfg->instr_to_block[idx]])
        return 1;
    }
  }
  return 0;
}

typedef struct EuSavedExitPhi {
  IRPhiNode *phi;
  int32_t    orig_vreg;
} EuSavedExitPhi;

static int eu_save_exit_phis(IRSSAState *ssa, int exit_blk, int exit_pred,
                             EuSavedExitPhi *out, int cap)
{
  int n = 0;
  if (exit_blk < 0)
    return 0;
  for (IRPhiNode *phi = ssa->block_phis[exit_blk]; phi; phi = phi->next) {
    for (int k = 0; k < phi->num_operands; k++) {
      if (phi->operands[k].pred_block == exit_pred) {
        if (n >= cap)
          return -1;
        out[n].phi = phi;
        out[n].orig_vreg = phi->operands[k].vreg;
        n++;
        break;
      }
    }
  }
  return n;
}

/* Guard check for symbolic pure-IV elimination: single outside path into `h`
 * must prove `limit_vr > 0` (`CMP #0, limit_vr` or `CMP limit_vr, #0`). */
static int eu_guarded_positive_limit(IRSSAOptCtx *ctx, int h, const uint8_t *member, int32_t limit_vr)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const IRBasicBlock *hb = &cfg->blocks[h];
  int ph = -1;
  for (int i = 0; i < hb->num_preds; i++) {
    int p = hb->preds[i];
    if (p >= 0 && p < cfg->num_blocks && cfg->dom_tin[p] >= 0 && !member[p]) {
      if (ph >= 0)
        return 0;
      ph = p;
    }
  }
  if (ph < 0)
    return 0;

  /* Either `ph` itself ends in the guard JUMPIF, or `ph` is an empty/init
   * preheader with a single predecessor `gb` ending in the guard JUMPIF. */
  int cands[2] = { ph, (cfg->blocks[ph].num_preds == 1) ? cfg->blocks[ph].preds[0] : -1 };
  for (int ci = 0; ci < 2; ci++) {
    int gb = cands[ci];
    int enter_blk = (ci == 0) ? h : ph;
    if (gb < 0 || gb >= cfg->num_blocks || cfg->blocks[gb].num_succs != 2)
      continue;
    int jif_i = eu_last_non_nop(ir, &cfg->blocks[gb]);
    if (jif_i < 0 || ir->compact_instructions[jif_i].op != TCCIR_OP_JUMPIF)
      continue;
    int cmp_i = eu_prev_non_nop(ir, &cfg->blocks[gb], jif_i);
    if (cmp_i < 0)
      continue;
    IRQuadCompact *cq = &ir->compact_instructions[cmp_i];
    IRQuadCompact *jq = &ir->compact_instructions[jif_i];
    if (tcc_ir_barrel_shift_at(ir, cq))
      continue;
    int taken_blk = eu_block_jump_target(ctx, jif_i);
    int ft_blk = eu_block_other_succ(&cfg->blocks[gb], taken_blk);
    int cond = (int)tcc_ir_op_src1_imm(ir, jq);
    int enter_cond = (enter_blk == taken_blk) ? cond : (enter_blk == ft_blk ? invert_condition(cond) : -1);
    if (enter_cond < 0)
      continue;
    if (cq->op == TCCIR_OP_TEST_ZERO) {
      /* TEST_ZERO doesn't prove signed > 0. */
      continue;
    }
    if (cq->op != TCCIR_OP_CMP)
      continue;
    IROperand s1 = tcc_ir_op_get_src1(ir, cq);
    IROperand s2 = tcc_ir_op_get_src2(ir, cq);
    int32_t z = 0;
    if (!s1.is_lval && eu_unwrap_value_copies(ctx, irop_get_vreg(s1)) == limit_vr &&
        ((irop_is_immediate(s2) && !s2.is_lval && (z = (int32_t)irop_get_imm64_ex(ir, s2)) == 0) ||
         (!s2.is_lval && eu_resolve_const_i32(ctx, irop_get_vreg(s2), &z) && z == 0))) {
      if (enter_cond == TOK_GT)
        return 1;
    }
    if (!s2.is_lval && eu_unwrap_value_copies(ctx, irop_get_vreg(s2)) == limit_vr &&
        ((irop_is_immediate(s1) && !s1.is_lval && (z = (int32_t)irop_get_imm64_ex(ir, s1)) == 0) ||
         (!s1.is_lval && eu_resolve_const_i32(ctx, irop_get_vreg(s1), &z) && z == 0))) {
      if (enter_cond == TOK_LT)
        return 1;
    }
  }
  return 0;
}

static int eu_is_iv_aux_copy(IRSSAOptCtx *ctx, int idx, const EuIV *ivs, int num_ivs)
{
  TCCIRState *ir = ctx->ir;
  IRQuadCompact *q = &ir->compact_instructions[idx];
  if (q->op != TCCIR_OP_ASSIGN)
    return 0;
  IROperand d = tcc_ir_op_get_dest(ir, q);
  IROperand s = tcc_ir_op_get_src1(ir, q);
  if (d.is_lval || s.is_lval || irop_get_tag(s) != IROP_TAG_VREG)
    return 0;
  int32_t dvr = irop_get_vreg(d), svr = irop_get_vreg(s);
  IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, dvr);
  if (!dvi || dvi->use_count != 1)
    return 0;
  for (int k = 0; k < num_ivs; k++) {
    if (idx == ivs[k].latch_copy_idx)
      return 1;
    if (svr == ivs[k].phi_vr && dvi->uses[0].kind == SSA_USE_INSTR &&
        dvi->uses[0].idx == ivs[k].def_idx)
      return 1;
  }
  return 0;
}

/* Collapse a pure-IV loop (constant or symbolic `limit_op`) to closed-form
 * final values in one fresh block U via cfg_edit.c. */
static int eu_collapse_pure_iv_loop(IRSSAOptCtx *ctx, int h, int l, int exit_pred,
                                    int exit_blk, const uint8_t *member,
                                    const EuIV *ivs, int num_ivs,
                                    const EuIV *primary, int trip_count,
                                    IROperand sym_limit, int is_symbolic,
                                    int updates_before_test, int is_top_test)
{
  TCCIRState *ir = ctx->ir;
  const int nb = ctx->cfg->num_blocks;
  EuSavedExitPhi saved_ep[EU_MAX_PHIS];
  int nep = eu_save_exit_phis(ctx->ssa, exit_blk, exit_pred, saved_ep, EU_MAX_PHIS);
  if (nep < 0)
    return 0;

  int map_n = (ctx->vinfo_cap > ir->next_temporary_variable ? ctx->vinfo_cap : ir->next_temporary_variable) + num_ivs * 3 + 32;
  int32_t *exit_map = tcc_malloc(sizeof(int32_t) * (size_t)map_n);
  for (int i = 0; i < map_n; i++)
    exit_map[i] = -1;

  ssa_edit_begin(ctx);
  int ph = ssa_edit_preheader(ctx, h);
  if (ph < 0) {
    ssa_edit_abort(ctx);
    tcc_free(exit_map);
    return 0;
  }
  int u = ssa_edit_new_block(ctx, l);

  for (int k = 0; k < num_ivs; k++) {
    int32_t nvr = ssa_edit_alloc_temp(ctx, ivs[k].phi_vr);
    IROperand dop = irop_make_vreg(nvr, IROP_BTYPE_INT32);
    if (!is_symbolic) {
      /* When top-tested and updates sit before CMP, the exiting header run
       * executes the update one extra time for `def_vr`, while `phi_vr` holds
       * `init + trip_count * step`. */
      int32_t phi_final = (int32_t)((uint32_t)ivs[k].init_val +
                                    (uint32_t)trip_count * (uint32_t)ivs[k].step);
      ssa_edit_append(ctx, TCCIR_OP_ASSIGN, dop,
                      irop_make_imm32(-1, phi_final, IROP_BTYPE_INT32), IROP_NONE);
      int ppos = TCCIR_DECODE_VREG_POSITION(ivs[k].phi_vr);
      if (ppos >= 0 && ppos < map_n)
        exit_map[ppos] = nvr;

      int dpos = TCCIR_DECODE_VREG_POSITION(ivs[k].def_vr);
      if (dpos >= 0 && dpos < map_n) {
        if (!is_top_test) {
          /* Bottom-tested exits after running iteration trip_count-1: phi_vr
           * on that last iteration was one step earlier, def_vr is phi_final! */
          int32_t last_phi = (int32_t)((uint32_t)phi_final - (uint32_t)ivs[k].step);
          int32_t pvr2 = ssa_edit_alloc_temp(ctx, ivs[k].phi_vr);
          ssa_edit_append(ctx, TCCIR_OP_ASSIGN, irop_make_vreg(pvr2, IROP_BTYPE_INT32),
                          irop_make_imm32(-1, last_phi, IROP_BTYPE_INT32), IROP_NONE);
          if (ppos >= 0 && ppos < map_n)
            exit_map[ppos] = pvr2;
          exit_map[dpos] = nvr;
        } else if (updates_before_test) {
          int32_t def_final = (int32_t)((uint32_t)phi_final + (uint32_t)ivs[k].step);
          int32_t dvr2 = ssa_edit_alloc_temp(ctx, ivs[k].def_vr);
          ssa_edit_append(ctx, TCCIR_OP_ASSIGN, irop_make_vreg(dvr2, IROP_BTYPE_INT32),
                          irop_make_imm32(-1, def_final, IROP_BTYPE_INT32), IROP_NONE);
          exit_map[dpos] = dvr2;
        } else {
          exit_map[dpos] = nvr;
        }
      }
    } else {
      /* Symbolic positive-limit elimination (for i = 0; i < n; i++). */
      int32_t final_vr = nvr;
      if (&ivs[k] == primary) {
        ssa_edit_append(ctx, TCCIR_OP_ASSIGN, dop, sym_limit, IROP_NONE);
      } else {
        ssa_edit_append(ctx, TCCIR_OP_MUL, dop, sym_limit,
                        irop_make_imm32(-1, ivs[k].step, IROP_BTYPE_INT32));
        if (ivs[k].init_val != 0) {
          final_vr = ssa_edit_alloc_temp(ctx, ivs[k].phi_vr);
          ssa_edit_append(ctx, TCCIR_OP_ADD, irop_make_vreg(final_vr, IROP_BTYPE_INT32),
                          dop, irop_make_imm32(-1, ivs[k].init_val, IROP_BTYPE_INT32));
        }
      }
      int ppos = TCCIR_DECODE_VREG_POSITION(ivs[k].phi_vr);
      int dpos = TCCIR_DECODE_VREG_POSITION(ivs[k].def_vr);
      if (!is_top_test) {
        int32_t prev_vr = ssa_edit_alloc_temp(ctx, ivs[k].phi_vr);
        ssa_edit_append(ctx, TCCIR_OP_SUB, irop_make_vreg(prev_vr, IROP_BTYPE_INT32),
                        irop_make_vreg(final_vr, IROP_BTYPE_INT32),
                        irop_make_imm32(-1, ivs[k].step, IROP_BTYPE_INT32));
        if (ppos >= 0 && ppos < map_n)
          exit_map[ppos] = prev_vr;
        if (dpos >= 0 && dpos < map_n)
          exit_map[dpos] = final_vr;
      } else {
        if (ppos >= 0 && ppos < map_n)
          exit_map[ppos] = final_vr;
        if (dpos >= 0 && dpos < map_n)
          exit_map[dpos] = final_vr;
      }
    }
    if (ivs[k].latch_copy_idx >= 0) {
      int32_t cvr = tcc_ir_op_dest_vreg(ir, &ir->compact_instructions[ivs[k].latch_copy_idx]);
      int cpos = TCCIR_DECODE_VREG_POSITION(cvr);
      int dpos = TCCIR_DECODE_VREG_POSITION(ivs[k].def_vr);
      if (cpos >= 0 && cpos < map_n && dpos >= 0 && dpos < map_n)
        exit_map[cpos] = exit_map[dpos];
    }
  }

  ssa_edit_jump(ctx, exit_blk);
  ssa_edit_add_phi_edge_copy(ctx, exit_blk, u, exit_pred, exit_map, map_n);
  ssa_edit_drop_phi_pred(ctx, exit_blk, exit_pred);
  ssa_edit_redirect(ctx, ph, h, u);
  for (int b = 0; b < nb; b++) {
    if (member[b])
      ssa_edit_clear_block(ctx, b);
  }
  ssa_edit_commit(ctx);

  for (int p = 0; p < map_n; p++) {
    if (exit_map[p] >= 0) {
      int32_t ovr = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, p);
      if (ovr != exit_map[p])
        ssa_opt_replace_all_uses(ctx, ovr, exit_map[p]);
    }
  }
  tcc_ir_ssa_opt_rebuild(ctx);
  tcc_free(exit_map);
  return 1;
}

static int eu_try_counted_loop(IRSSAOptCtx *ctx, const EuLoopInfo *li, const uint8_t *member)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const int h = li->header, l = li->latch;
  if (!li->is_leaf || li->nlatches != 1 || li->real_insns > EU_MAX_SPAN)
    return 0;
  if (li->is_nested &&
      ((tcc_state && TCC_OPT(tcc_state, optimize_size)) || tcc_ir_opt_pass_disabled("ssa:loop_unroll_inner")))
    return 0;

  int l_last = eu_last_non_nop(ir, &cfg->blocks[l]);
  if (l_last >= 0 && ir->compact_instructions[l_last].no_unroll)
    return 0;

  int member_cnt = 0;
  for (int b = 0; b < cfg->num_blocks; b++)
    member_cnt += member[b] != 0;
  if (member_cnt > EU_MAX_CHAIN)
    return 0;

  /* Identify linear execution chain [chain[0]=h, ..., chain[nchain-1]=l]
   * and the single loop-exit CMP + JUMPIF (either top-tested in h or
   * bottom-tested in l). */
  int chain[EU_MAX_CHAIN];
  int nchain = 0;
  int is_top_test = 0;
  int exit_blk = -1, exit_pred = -1;
  int cmp_idx = -1, jmpif_idx = -1;

  const IRBasicBlock *hb = &cfg->blocks[h];
  const IRBasicBlock *lb = &cfg->blocks[l];

  if (hb->num_succs == 2 && h != l) {
    int s0 = hb->succs[0], s1 = hb->succs[1];
    if (member[s0] != member[s1]) {
      int body_start = member[s0] ? s0 : s1;
      exit_blk = member[s0] ? s1 : s0;
      exit_pred = h;
      is_top_test = 1;
      jmpif_idx = eu_last_non_nop(ir, hb);
      if (jmpif_idx < 0 || ir->compact_instructions[jmpif_idx].op != TCCIR_OP_JUMPIF)
        return 0;
      cmp_idx = eu_prev_non_nop(ir, hb, jmpif_idx);
      if (cmp_idx < 0 || ir->compact_instructions[cmp_idx].op != TCCIR_OP_CMP)
        return 0;

      /* Prefix instructions in h before CMP must be side-effect-free. */
      for (int i = hb->start_idx; i < cmp_idx; i++) {
        IRQuadCompact *pq = &ir->compact_instructions[i];
        if (pq->op == TCCIR_OP_NOP)
          continue;
        if (ir_op_has(pq->op, IR_HZ_MEM_WRITE | IR_HZ_CALL | IR_HZ_CALL_PARAM | IR_HZ_ASM |
                              IR_HZ_VLA | IR_HZ_TRAP | IR_HZ_RETURN | IR_HZ_BRANCH |
                              IR_HZ_UPDATES_SRC | IR_HZ_NONLOCAL) ||
            tcc_ir_instr_access_is_volatile(ir, pq))
          return 0;
      }

      chain[nchain++] = h;
      int cur = body_start;
      while (nchain < member_cnt) {
        if (!member[cur])
          return 0;
        for (int k = 0; k < nchain; k++)
          if (chain[k] == cur)
            return 0;
        chain[nchain++] = cur;
        if (cur == l)
          break;
        if (cfg->blocks[cur].num_succs != 1)
          return 0;
        cur = cfg->blocks[cur].succs[0];
      }
      if (nchain != member_cnt || chain[nchain - 1] != l ||
          lb->num_succs != 1 || lb->succs[0] != h)
        return 0;
    }
  }

  if (!is_top_test) {
    /* Try bottom-tested chain h -> ... -> l, with l exiting to exit_blk or looping to h. */
    if (lb->num_succs != 2)
      return 0;
    int s0 = lb->succs[0], s1 = lb->succs[1];
    if (!((s0 == h && !member[s1]) || (s1 == h && !member[s0])))
      return 0;
    exit_blk = (s0 == h) ? s1 : s0;
    exit_pred = l;
    jmpif_idx = eu_last_non_nop(ir, lb);
    if (jmpif_idx < 0 || ir->compact_instructions[jmpif_idx].op != TCCIR_OP_JUMPIF)
      return 0;
    cmp_idx = eu_prev_non_nop(ir, lb, jmpif_idx);
    if (cmp_idx < 0 || ir->compact_instructions[cmp_idx].op != TCCIR_OP_CMP)
      return 0;

    int cur = h;
    while (nchain < member_cnt) {
      if (!member[cur])
        return 0;
      for (int k = 0; k < nchain; k++)
        if (chain[k] == cur)
          return 0;
      chain[nchain++] = cur;
      if (cur == l)
        break;
      if (cfg->blocks[cur].num_succs != 1)
        return 0;
      cur = cfg->blocks[cur].succs[0];
    }
    if (nchain != member_cnt || chain[nchain - 1] != l)
      return 0;
  }

  for (int ci = 1; ci < nchain; ci++)
    if (ctx->ssa->block_phis[chain[ci]])
      return 0;

  /* Collect header-PHI induction variables. */
  EuIV ivs[MAX_IV];
  int num_ivs = 0;
  int nphis = 0;
  for (IRPhiNode *phi = ctx->ssa->block_phis[h]; phi; phi = phi->next) {
    nphis++;
    if (num_ivs < MAX_IV && eu_match_iv(ctx, phi, h, l, member, &ivs[num_ivs]))
      num_ivs++;
  }
  if (num_ivs < 1 || nphis > EU_MAX_PHIS)
    return 0;

  /* Map each instruction in `chain` to its linear execution order position. */
  IRQuadCompact *cq = &ir->compact_instructions[cmp_idx];
  IRQuadCompact *jq = &ir->compact_instructions[jmpif_idx];
  if (tcc_ir_barrel_shift_at(ir, cq))
    return 0;

  int cmp_order = -1;
  int iv_def_order[MAX_IV];
  for (int k = 0; k < num_ivs; k++)
    iv_def_order[k] = -1;
  {
    int ord = 0;
    for (int ci = 0; ci < nchain; ci++) {
      const IRBasicBlock *cb = &cfg->blocks[chain[ci]];
      for (int i = cb->start_idx; i < cb->end_idx; i++) {
        if (i == cmp_idx)
          cmp_order = ord;
        for (int k = 0; k < num_ivs; k++)
          if (i == ivs[k].def_idx)
            iv_def_order[k] = ord;
        ord++;
      }
    }
  }
  if (cmp_order < 0)
    return 0;

  int taken_blk = eu_block_jump_target(ctx, jmpif_idx);
  int raw_cond = (int)tcc_ir_op_src1_imm(ir, jq);
  int base_exit_cond = (taken_blk == exit_blk) ? raw_cond : invert_condition(raw_cond);
  if (base_exit_cond < 0)
    return 0;

  IROperand cs1 = tcc_ir_op_get_src1(ir, cq);
  IROperand cs2 = tcc_ir_op_get_src2(ir, cq);

  /* Match primary IV against CMP. */
  const EuIV *primary = NULL;
  int primary_idx = -1;
  int exit_cond = -1;
  int has_const_limit = 0;
  int32_t limit_val = 0;
  IROperand sym_limit_op = IROP_NONE;
  int tested_stepped = 0;

  for (int k = 0; k < num_ivs && !primary; k++) {
    for (int side = 0; side < 2 && !primary; side++) {
      IROperand iv_side = side == 0 ? cs1 : cs2;
      IROperand lim_side = side == 0 ? cs2 : cs1;
      if (iv_side.is_lval || irop_get_tag(iv_side) != IROP_TAG_VREG || irop_is_llocal(iv_side))
        continue;
      int32_t uvr = eu_unwrap_value_copies(ctx, irop_get_vreg(iv_side));
      int is_stepped = 0;
      if (uvr == ivs[k].phi_vr) {
        is_stepped = 0;
      } else if (uvr == ivs[k].def_vr && iv_def_order[k] >= 0 && iv_def_order[k] < cmp_order) {
        is_stepped = 1;
      } else {
        continue;
      }
      int cnd = (side == 0) ? base_exit_cond : eu_swap_cond(base_exit_cond);
      if (cnd < 0)
        continue;

      int32_t lv = 0;
      if ((irop_is_immediate(lim_side) && !lim_side.is_lval) ||
          (!lim_side.is_lval && eu_resolve_const_i32(ctx, irop_get_vreg(lim_side), &lv))) {
        if (irop_is_immediate(lim_side))
          lv = (int32_t)irop_get_imm64_ex(ir, lim_side);
        primary = &ivs[k];
        primary_idx = k;
        exit_cond = cnd;
        has_const_limit = 1;
        limit_val = lv;
        tested_stepped = is_stepped;
      } else if (!lim_side.is_lval && irop_get_tag(lim_side) == IROP_TAG_VREG &&
                 !irop_is_sym(lim_side) && !lim_side.is_complex) {
        int32_t lvr = irop_get_vreg(lim_side);
        IRSSAVregInfo *lvi = ssa_opt_vinfo(ctx, lvr);
        int inv_ok = 0;
        if (TCCIR_DECODE_VREG_TYPE(lvr) == TCCIR_VREG_TYPE_PARAM) {
          inv_ok = ssa_opt_vreg_is_stable(ctx, lvr);
        } else if (lvi && ssa_opt_def_total(lvi) == 1) {
          if (lvi->def_phi_block >= 0)
            inv_ok = !member[lvi->def_phi_block];
          else if (lvi->def_instr >= 0 && lvi->def_instr < cfg->num_instrs)
            inv_ok = !member[cfg->instr_to_block[lvi->def_instr]];
        }
        if (inv_ok) {
          primary = &ivs[k];
          primary_idx = k;
          exit_cond = cnd;
          has_const_limit = 0;
          sym_limit_op = lim_side;
          tested_stepped = is_stepped;
        }
      }
    }
  }
  if (!primary)
    return 0;

  /* Check if the loop body is purely IV updates (for closed-form elimination). */
  int pure_iv_only = (num_ivs == nphis);
  int updates_before = 0, updates_after = 0;
  for (int k = 0; k < num_ivs; k++) {
    if (iv_def_order[k] < 0)
      pure_iv_only = 0;
    else if (iv_def_order[k] < cmp_order)
      updates_before++;
    else
      updates_after++;
  }
  if (updates_before && updates_after)
    pure_iv_only = 0;

  for (int ci = 0; ci < nchain && pure_iv_only; ci++) {
    const IRBasicBlock *cb = &cfg->blocks[chain[ci]];
    for (int i = cb->start_idx; i < cb->end_idx; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP || q->op == TCCIR_OP_JUMP || i == cmp_idx || i == jmpif_idx)
        continue;
      int is_iv = 0;
      for (int k = 0; k < num_ivs; k++) {
        if (i == ivs[k].def_idx) {
          is_iv = 1;
          break;
        }
      }
      if (is_iv || eu_is_iv_aux_copy(ctx, i, ivs, num_ivs))
        continue;
      pure_iv_only = 0;
      break;
    }
  }

  if (!has_const_limit) {
    /* Guarded symbolic pure-IV elimination: `for (i = 0; i < n; i++)` with n > 0. */
    if (!pure_iv_only || primary->init_val != 0 || primary->step != 1 ||
        tested_stepped || exit_cond != TOK_GE)
      return 0;
    int32_t lim_vr = eu_unwrap_value_copies(ctx, irop_get_vreg(sym_limit_op));
    if (!eu_guarded_positive_limit(ctx, h, member, lim_vr))
      return 0;
    return eu_collapse_pure_iv_loop(ctx, h, l, exit_pred, exit_blk, member,
                                    ivs, num_ivs, primary, 0, sym_limit_op, 1,
                                    updates_before > 0, is_top_test);
  }

  /* Compute exact trip count for constant limit. */
  int first_tested = (int)((uint32_t)primary->init_val +
                           (tested_stepped ? (uint32_t)primary->step : 0u));
  int raw_trips = compute_trip_count(first_tested, limit_val, primary->step, exit_cond);
  /* Also support negative constant steps (count-down loops: `for (i = 3; i >= 0; i--)`). */
  if (raw_trips < 0 && primary->step < 0 && primary->step != INT32_MIN) {
    int neg_step = -primary->step;
    if (exit_cond == TOK_LE || exit_cond == TOK_LT) {
      int mirror_cond = (exit_cond == TOK_LE) ? TOK_GE : TOK_GT;
      int64_t m_first = -(int64_t)first_tested;
      int64_t m_lim = -(int64_t)limit_val;
      if (m_first >= INT32_MIN && m_first <= INT32_MAX &&
          m_lim >= INT32_MIN && m_lim <= INT32_MAX)
        raw_trips = compute_trip_count((int)m_first, (int)m_lim, neg_step, mirror_cond);
    } else if ((exit_cond == TOK_EQ || exit_cond == TOK_NE) && exit_cond == TOK_EQ) {
      /* Exact match countdown handled by midexit simulator. */
    }
  }
  if (raw_trips < 0)
    return 0;

  int trip_count = is_top_test ? raw_trips : (1 + raw_trips);
  if (trip_count <= 0)
    return 0;

  if (pure_iv_only) {
    return eu_collapse_pure_iv_loop(ctx, h, l, exit_pred, exit_blk, member,
                                    ivs, num_ivs, primary, trip_count, IROP_NONE, 0,
                                    updates_before > 0, is_top_test);
  }

  if (trip_count > UNROLL_MAX_TRIP_COUNT)
    return 0;

  /* Collect body instructions in execution order and verify unrollability & budget. */
  int body_ops[UNROLL_MAX_BODY_INSNS];
  IROperand body_dests[UNROLL_MAX_BODY_INSNS];
  IROperand body_src1s[UNROLL_MAX_BODY_INSNS];
  IROperand body_src2s[UNROLL_MAX_BODY_INSNS];
  int body_count = 0;
  int has_memory = 0;
  int iv_after_cmp = (iv_def_order[primary_idx] > cmp_order);
  int ord = 0;

  for (int ci = 0; ci < nchain; ci++) {
    const IRBasicBlock *cb = &cfg->blocks[chain[ci]];
    for (int i = cb->start_idx; i < cb->end_idx; i++, ord++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP || q->op == TCCIR_OP_JUMP ||
          i == cmp_idx || i == jmpif_idx)
        continue;

      /* Verify multi-def TEMP invariant on every instruction in `chain`. */
      if (eu_is_def_quad(ir, q)) {
        int32_t dvr = tcc_ir_op_dest_vreg(ir, q);
        if (dvr >= 0 && TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP) {
          IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, dvr);
          if (dvi && ssa_opt_def_total(dvi) != 1)
            return 0;
        }
      }

      if (i == primary->def_idx || i == primary->latch_copy_idx)
        continue;

      if (q->op == TCCIR_OP_JUMPIF || q->op == TCCIR_OP_SWITCH_TABLE || q->op == TCCIR_OP_IJUMP ||
          q->op == TCCIR_OP_SELECT || q->op == TCCIR_OP_LOAD_POSTINC ||
          q->op == TCCIR_OP_STORE_POSTINC || q->op == TCCIR_OP_BLOCK_COPY ||
          ir_op_has(q->op, IR_HZ_CALL | IR_HZ_CALL_PARAM | IR_HZ_CALL_SEQ | IR_HZ_ASM |
                           IR_HZ_VLA | IR_HZ_TRAP | IR_HZ_RETURN | IR_HZ_NONLOCAL | IR_HZ_CHAIN))
        return 0;

      if (q->op == TCCIR_OP_STORE) {
        IROperand d = tcc_ir_op_get_dest(ir, q);
        int32_t dvr = irop_get_vreg(d);
        if (dvr >= 0 && TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_VAR && !irop_is_llocal(d) &&
            ir_xform_operand_reads_memory(tcc_ir_op_get_src1(ir, q)))
          return 0;
      }

      /* Every body instruction must execute on the same side of the exit test
       * as the primary IV update (otherwise it runs trip_count+1 or -1 times). */
      if ((ord > cmp_order) != iv_after_cmp)
        return 0;

      if (q->op == TCCIR_OP_LOAD || q->op == TCCIR_OP_STORE ||
          q->op == TCCIR_OP_LOAD_INDEXED || q->op == TCCIR_OP_STORE_INDEXED ||
          (irop_config[q->op].has_src1 && ir_xform_operand_reads_memory(tcc_ir_op_get_src1(ir, q))) ||
          (irop_config[q->op].has_src2 && ir_xform_operand_reads_memory(tcc_ir_op_get_src2(ir, q))) ||
          (tcc_ir_op_is_mac(q->op) && ir_xform_operand_reads_memory(tcc_ir_op_get_accum(ir, q))))
        has_memory = 1;

      if (body_count >= UNROLL_MAX_BODY_INSNS)
        return 0;

      IROperand d = irop_config[q->op].has_dest ? tcc_ir_op_get_dest(ir, q) : IROP_NONE;
      IROperand s1 = irop_config[q->op].has_src1 ? tcc_ir_op_get_src1(ir, q) : IROP_NONE;
      IROperand s2 = irop_config[q->op].has_src2 ? tcc_ir_op_get_src2(ir, q) : IROP_NONE;

      /* IV must only be read as a plain value in the body, never dereferenced as a pointer. */
      if ((s1.is_lval && irop_get_vreg(s1) == primary->phi_vr) ||
          (s2.is_lval && irop_get_vreg(s2) == primary->phi_vr) ||
          (d.is_lval && irop_get_vreg(d) == primary->phi_vr))
        return 0;

      body_ops[body_count] = q->op;
      body_dests[body_count] = d;
      body_src1s[body_count] = s1;
      body_src2s[body_count] = s2;
      body_count++;
    }
  }

  if (body_count <= 0)
    return 0;
  int total_insns = trip_count * body_count;
  if (total_insns > (has_memory ? UNROLL_MAX_RAW_MEM_INSNS : UNROLL_MAX_TOTAL_INSNS))
    return 0;

  uint8_t fused[UNROLL_MAX_BODY_INSNS];
  int nfused = eu_fused_shifts(body_ops, body_dests, body_src1s, body_src2s, body_count, fused);
  int table_loads = 0;
  int residual = eu_residual_insns(ctx, member, body_ops, body_dests, body_src1s, body_src2s,
                                   body_count, primary->phi_vr, primary->def_vr, fused, &table_loads);
  int res_cap = table_loads ? UNROLL_MAX_TOTAL_MEM_INSNS : UNROLL_MAX_RESIDUAL_INSNS;
  if (tcc_state && TCC_OPT(tcc_state, optimize_size) && !table_loads && res_cap > body_count - nfused + 4)
    res_cap = body_count - nfused + 4;
  if (trip_count * residual > res_cap)
    return 0;

  /* Snapshot exit_blk's PHI operands from exit_pred before editing. */
  EuSavedExitPhi saved_ep[EU_MAX_PHIS];
  int nep = eu_save_exit_phis(ctx->ssa, exit_blk, exit_pred, saved_ep, EU_MAX_PHIS);
  if (nep < 0)
    return 0;

  /* Snapshot header PHIs: dest_vreg and latch operand. */
  int32_t h_phi_dest[EU_MAX_PHIS], h_phi_latch[EU_MAX_PHIS], cur_phi[EU_MAX_PHIS], last_iter_phi[EU_MAX_PHIS];
  int nhp = 0;
  for (IRPhiNode *phi = ctx->ssa->block_phis[h]; phi; phi = phi->next) {
    int32_t lv = -1;
    for (int k = 0; k < phi->num_operands; k++) {
      if (phi->operands[k].pred_block == l) {
        lv = phi->operands[k].vreg;
        break;
      }
    }
    if (lv < 0)
      return 0;
    h_phi_dest[nhp] = phi->dest_vreg;
    h_phi_latch[nhp] = lv;
    nhp++;
  }

  const int nb_orig = cfg->num_blocks;
  int map_n = (ctx->vinfo_cap > ir->next_temporary_variable ? ctx->vinfo_cap : ir->next_temporary_variable) +
              trip_count * (body_count + nhp + 4) + 64;
  int32_t *map = tcc_malloc(sizeof(int32_t) * (size_t)map_n);
  int32_t *exit_map = tcc_malloc(sizeof(int32_t) * (size_t)map_n);
  for (int i = 0; i < map_n; i++)
    exit_map[i] = -1;

  ssa_edit_begin(ctx);
  int ph = ssa_edit_preheader(ctx, h);
  if (ph < 0) {
    ssa_edit_abort(ctx);
    tcc_free(map);
    tcc_free(exit_map);
    return 0;
  }

  /* Read initial PHI values coming from `ph`. */
  {
    int idx = 0;
    for (IRPhiNode *phi = ctx->ssa->block_phis[h]; phi; phi = phi->next, idx++) {
      int32_t pv = -1;
      for (int k = 0; k < phi->num_operands; k++) {
        if (phi->operands[k].pred_block == ph) {
          pv = phi->operands[k].vreg;
          break;
        }
      }
      if (pv < 0) {
        ssa_edit_abort(ctx);
        tcc_free(map);
        tcc_free(exit_map);
        return 0;
      }
      cur_phi[idx] = pv;
    }
  }

  /* Neutralize the loop exit CMP + JUMPIF in `member[]` before copying `chain`:
   * in top-tested loops both become NOP (h already ends in JUMP body or falls
   * through to chain[1]); in bottom-tested loops CMP becomes NOP and JUMPIF
   * becomes `JUMP h` so every copied U_t ends in `JUMP h`. */
  ssa_opt_nop_instr(ctx, cmp_idx);
  if (is_top_test) {
    ssa_opt_nop_instr(ctx, jmpif_idx);
  } else {
    IRQuadCompact *jq_mut = &ir->compact_instructions[jmpif_idx];
    ssa_opt_nop_instr(ctx, jmpif_idx);
    jq_mut->op = TCCIR_OP_JUMP;
    jq_mut->orig_index = tcc_ir_fresh_orig_index(ir);
    if (ir->iroperand_pool_count + 1 > ir->iroperand_pool_capacity)
      tcc_ir_pool_ensure(ir, 1);
    jq_mut->operand_base = tcc_ir_pool_add(ir, irop_make_imm32(-1, cfg->blocks[h].start_idx, IROP_BTYPE_INT32));
  }

  int first_u = -1, prev_u = -1;
  for (int t = 0; t < trip_count; t++) {
    for (int i = 0; i < map_n; i++)
      map[i] = -1;
    for (int p = 0; p < nhp; p++) {
      int pos = TCCIR_DECODE_VREG_POSITION(h_phi_dest[p]);
      if (pos >= 0 && pos < map_n)
        map[pos] = cur_phi[p];
      if (t == trip_count - 1)
        last_iter_phi[p] = cur_phi[p];
    }

    int after_blk = (prev_u >= 0) ? prev_u : ph;
    int ut = ssa_edit_copy_block_chain(ctx, chain, nchain, after_blk, map, map_n);
    if (first_u < 0)
      first_u = ut;
    if (prev_u >= 0)
      ssa_edit_redirect(ctx, prev_u, h, ut);
    prev_u = ut;

    /* Compute next iteration's header PHI values from latch operands. */
    int32_t next_phi[EU_MAX_PHIS];
    for (int p = 0; p < nhp; p++) {
      int32_t lv = h_phi_latch[p];
      if (lv >= 0 && TCCIR_DECODE_VREG_TYPE(lv) == TCCIR_VREG_TYPE_TEMP) {
        int lpos = TCCIR_DECODE_VREG_POSITION(lv);
        if (lpos >= 0 && lpos < map_n && map[lpos] >= 0)
          lv = map[lpos];
      }
      next_phi[p] = lv;
    }

    if (t == trip_count - 1) {
      /* Record final values visible past exit_blk. */
      for (int i = 0; i < map_n; i++)
        exit_map[i] = map[i];
      for (int p = 0; p < nhp; p++) {
        int pos = TCCIR_DECODE_VREG_POSITION(h_phi_dest[p]);
        if (pos >= 0 && pos < map_n)
          exit_map[pos] = is_top_test ? next_phi[p] : last_iter_phi[p];
      }
      /* If top-tested h had pure prefix instructions before CMP that are read
       * outside the loop, evaluate them once on the exiting header values. */
      if (is_top_test) {
        int need_prefix = 0;
        for (int i = hb->start_idx; i < cmp_idx && !need_prefix; i++) {
          IRQuadCompact *pq = &ir->compact_instructions[i];
          if (pq->op != TCCIR_OP_NOP && eu_is_def_quad(ir, pq) &&
              eu_vreg_used_outside(ctx, tcc_ir_op_dest_vreg(ir, pq), member))
            need_prefix = 1;
        }
        if (need_prefix) {
          for (int i = 0; i < map_n; i++)
            map[i] = -1;
          for (int p = 0; p < nhp; p++) {
            int pos = TCCIR_DECODE_VREG_POSITION(h_phi_dest[p]);
            if (pos >= 0 && pos < map_n)
              map[pos] = next_phi[p];
          }
          int hex = ssa_edit_copy_block(ctx, h, prev_u, map, map_n);
          /* h ends in JUMP chain[1]; redirect hex -> chain[1] to hex -> h so
           * the uniform redirect to exit_blk below handles it. */
          int h_tgt = chain[nchain > 1 ? 1 : 0];
          ssa_edit_redirect(ctx, prev_u, h, hex);
          ssa_edit_redirect(ctx, hex, h_tgt, h);
          prev_u = hex;
          for (int i = hb->start_idx; i < cmp_idx; i++) {
            IRQuadCompact *pq = &ir->compact_instructions[i];
            if (pq->op != TCCIR_OP_NOP && eu_is_def_quad(ir, pq)) {
              int dpos = TCCIR_DECODE_VREG_POSITION(tcc_ir_op_dest_vreg(ir, pq));
              if (dpos >= 0 && dpos < map_n && map[dpos] >= 0)
                exit_map[dpos] = map[dpos];
            }
          }
        }
      }
    }

    for (int p = 0; p < nhp; p++)
      cur_phi[p] = next_phi[p];
  }

  ssa_edit_redirect(ctx, ph, h, first_u);
  ssa_edit_redirect(ctx, prev_u, h, exit_blk);
  /* Populate exit_blk's PHIs from saved_ep[] mapped through exit_map[], then drop exit_pred. */
  ssa_edit_add_phi_edge_copy(ctx, exit_blk, prev_u, exit_pred, exit_map, map_n);
  ssa_edit_drop_phi_pred(ctx, exit_blk, exit_pred);

  for (int b = 0; b < nb_orig; b++) {
    if (member[b])
      ssa_edit_clear_block(ctx, b);
  }
  ssa_edit_commit(ctx);

  for (int p = 0; p < map_n; p++) {
    if (exit_map[p] >= 0) {
      int32_t ovr = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, p);
      if (ovr != exit_map[p])
        ssa_opt_replace_all_uses(ctx, ovr, exit_map[p]);
    }
  }
  if (table_loads)
    ir->unrolled_table_loads = 1;
  tcc_ir_ssa_opt_rebuild(ctx);

  tcc_free(map);
  tcc_free(exit_map);
  return 1;
}

/* ============================================================================
 * 3. Mid-exit constant-control loop unrolling in SSA (ssa:loop_unroll_midexit)
 * ============================================================================ */

typedef struct EuMxEsc {
  int32_t vr[EU_MX_MAX_ESC];
  int n;
  int overflow;
} EuMxEsc;

typedef struct EuMxState {
  int32_t vr[EU_MX_MAX_VARS];
  int32_t val[EU_MX_MAX_VARS];
  uint8_t known[EU_MX_MAX_VARS];
  int n;
  const EuMxEsc *esc;
} EuMxState;

static void mx_collect_escaped_ssa(TCCIRState *ir, EuMxEsc *e)
{
  e->n = 0;
  e->overflow = 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    int32_t vr = -1;
    if (q->op == TCCIR_OP_LEA || q->op == TCCIR_OP_ASM_INPUT)
      vr = tcc_ir_op_src1_vreg(ir, q);
    else if (q->op == TCCIR_OP_ASM_OUTPUT)
      vr = tcc_ir_op_dest_vreg(ir, q);
    else
      continue;
    if (vr < 0)
      continue;
    int ty = TCCIR_DECODE_VREG_TYPE(vr);
    if (ty != TCCIR_VREG_TYPE_VAR && ty != TCCIR_VREG_TYPE_PARAM)
      continue;
    if (e->n >= EU_MX_MAX_ESC) {
      e->overflow = 1;
      return;
    }
    e->vr[e->n++] = vr;
  }
}

static int mx_escaped_ssa(TCCIRState *ir, const EuMxEsc *e, int32_t vr)
{
  if (vr < 0)
    return 0;
  int ty = TCCIR_DECODE_VREG_TYPE(vr);
  if (ty != TCCIR_VREG_TYPE_VAR && ty != TCCIR_VREG_TYPE_PARAM)
    return 0;
  if (e->overflow || tcc_ir_vreg_flag_addrtaken_get(ir, vr))
    return 1;
  IRLiveInterval *li = tcc_ir_try_get_live_interval(ir, vr);
  if (li && (li->addrtaken || li->is_volatile))
    return 1;
  for (int i = 0; i < e->n; i++)
    if (e->vr[i] == vr)
      return 1;
  return 0;
}

static int mx_find_ssa(const EuMxState *s, int32_t vr)
{
  for (int i = 0; i < s->n; i++)
    if (s->vr[i] == vr)
      return i;
  return -1;
}

static int mx_set_ssa(EuMxState *s, int32_t vr, int known, int32_t val)
{
  int i = mx_find_ssa(s, vr);
  if (i < 0) {
    if (s->n >= EU_MX_MAX_VARS)
      return 0;
    i = s->n++;
    s->vr[i] = vr;
  }
  s->known[i] = (uint8_t)known;
  s->val[i] = val;
  return 1;
}

static int mx_read_ssa(IRSSAOptCtx *ctx, const uint8_t *member, const EuMxState *s,
                       IROperand o, int32_t *out)
{
  TCCIRState *ir = ctx->ir;
  int btype = irop_get_btype(o);
  if (btype != IROP_BTYPE_INT32 && btype != IROP_BTYPE_INT16 && btype != IROP_BTYPE_INT8)
    return 0;
  if (irop_is_immediate(o) && !o.is_lval) {
    *out = (int32_t)irop_get_imm64_ex(ir, o);
  } else {
    int32_t vr = irop_get_vreg(o);
    if (vr < 0 || irop_is_llocal(o) || !irop_is_vreg_value(o))
      return 0;
    if (mx_escaped_ssa(ir, s->esc, vr) || tcc_ir_operand_names_volatile_var(ir, o) ||
        (o.is_lval && tcc_ir_access_is_volatile(ir, o)))
      return 0;
    int i = mx_find_ssa(s, vr);
    if (i >= 0) {
      if (!s->known[i])
        return 0;
      *out = s->val[i];
    } else if (TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP) {
      /* Invariant SSA TEMP defined outside the loop as a constant. */
      IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
      if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0 ||
          vi->def_instr >= ctx->cfg->num_instrs ||
          member[ctx->cfg->instr_to_block[vi->def_instr]] ||
          !eu_resolve_const_i32(ctx, vr, out))
        return 0;
    } else {
      return 0;
    }
  }
  if (btype == IROP_BTYPE_INT8)
    *out = o.is_unsigned ? (int32_t)(uint8_t)*out : (int32_t)(int8_t)*out;
  else if (btype == IROP_BTYPE_INT16)
    *out = o.is_unsigned ? (int32_t)(uint16_t)*out : (int32_t)(int16_t)*out;
  return 1;
}

static int mx_cond_eval(int cond, int32_t a, int32_t b, int *res)
{
  switch (cond) {
  case TOK_EQ:  *res = a == b; return 1;
  case TOK_NE:  *res = a != b; return 1;
  case TOK_LT:  *res = a < b; return 1;
  case TOK_GE:  *res = a >= b; return 1;
  case TOK_LE:  *res = a <= b; return 1;
  case TOK_GT:  *res = a > b; return 1;
  case TOK_ULT: *res = (uint32_t)a < (uint32_t)b; return 1;
  case TOK_UGE: *res = (uint32_t)a >= (uint32_t)b; return 1;
  case TOK_ULE: *res = (uint32_t)a <= (uint32_t)b; return 1;
  case TOK_UGT: *res = (uint32_t)a > (uint32_t)b; return 1;
  default:      return 0;
  }
}

/* Seed non-escaped unpromoted VAR constants from the single entry block `ph`. */
static void mx_seed_entry_vars_range(TCCIRState *ir, int start_idx, int end_idx,
                                     const EuMxEsc *esc, EuMxState *st)
{
  for (int i = end_idx - 1; i >= start_idx && st->n < EU_MX_MAX_VARS; i--) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    if (!irop_config[q->op].has_dest)
      continue;
    IROperand d = tcc_ir_op_get_dest(ir, q);
    int32_t dv = irop_get_vreg(d);
    if (dv < 0 || TCCIR_DECODE_VREG_TYPE(dv) != TCCIR_VREG_TYPE_VAR ||
        !irop_dest_defines_vreg(d) || mx_find_ssa(st, dv) >= 0)
      continue;
    int known = 0;
    int32_t val = 0;
    if (q->op == TCCIR_OP_ASSIGN && irop_get_btype(d) == IROP_BTYPE_INT32 &&
        !irop_is_llocal(d) && !mx_escaped_ssa(ir, esc, dv) &&
        !tcc_ir_operand_names_volatile_var(ir, d)) {
      IROperand s1 = tcc_ir_op_get_src1(ir, q);
      if (irop_is_immediate(s1) && !s1.is_lval && irop_get_btype(s1) == IROP_BTYPE_INT32) {
        known = 1;
        val = (int32_t)irop_get_imm64_ex(ir, s1);
      }
    }
    mx_set_ssa(st, dv, known, val);
  }
}

static void mx_seed_entry_vars(IRSSAOptCtx *ctx, int seed_pred, int phi_entry_pred,
                               const EuMxEsc *esc, EuMxState *st)
{
  int bs = 0, be = 0;
  if (phi_entry_pred != seed_pred && phi_entry_pred >= ctx->cfg->num_blocks &&
      ssa_edit_block_range(ctx, phi_entry_pred, &bs, &be)) {
    mx_seed_entry_vars_range(ctx->ir, bs, be, esc, st);
  }
  const IRBasicBlock *pb = &ctx->cfg->blocks[seed_pred];
  mx_seed_entry_vars_range(ctx->ir, pb->start_idx, pb->end_idx, esc, st);
}

static int eu_body_may_midexit(IRSSAOptCtx *ctx, const uint8_t *member, int is_nested)
{
  if (!is_nested)
    return 1;
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  int jumpifs = 0;
  for (int b = 0; b < cfg->num_blocks; b++) {
    if (!member[b])
      continue;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_JUMPIF && ++jumpifs > 1)
        return 1;
      if (q->op == TCCIR_OP_ADD) {
        IROperand s[2] = { tcc_ir_op_get_src1(ir, q), tcc_ir_op_get_src2(ir, q) };
        for (int x = 0; x < 2; x++) {
          IROperand symval;
          if (!s[x].is_lval && eu_const_symbol_temp_ssa(ctx, s[x], &symval))
            return 1;
          if (irop_get_tag(s[x]) == IROP_TAG_SYMREF && !s[x].is_lval) {
            IRPoolSymref *sr = irop_get_symref_ex(ir, s[x]);
            if (sr && sr->sym) {
              int tt = sr->sym->type.t;
              if ((tt & VT_CONSTANT) ||
                  ((tt & VT_ARRAY) && sr->sym->type.ref && (sr->sym->type.ref->type.t & VT_CONSTANT)))
                return 1;
            }
          }
          int32_t off = 0;
          if (irop_get_tag(s[x]) == IROP_TAG_STACKOFF && irop_get_vreg(s[x]) < 0 && !s[x].is_lval &&
              tcc_ir_is_const_local_table(ir, irop_get_stack_offset(s[x])))
            return 1;
          if (!s[x].is_lval && eu_stackoff_temp_ssa(ctx, s[x], &off) &&
              tcc_ir_is_const_local_table(ir, off))
            return 1;
        }
      }
    }
  }
  return 0;
}

static IROperand mx_map_op(IROperand op, const int32_t *cur_map, int map_n)
{
  int32_t vr = irop_get_vreg(op);
  if (vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP) {
    int pos = TCCIR_DECODE_VREG_POSITION(vr);
    if (pos >= 0 && pos < map_n && cur_map[pos] >= 0)
      irop_set_vreg(&op, cur_map[pos]);
  }
  return op;
}

/* Forward narrow inlined-helper parameter binding `V <- x [STORE]` (unpromoted
 * INT8/INT16 VAR) within its basic block before mid-exit unrolling. */
static int mx_forward_narrow_var_stores_ssa(IRSSAOptCtx *ctx, const uint8_t *member, const EuMxEsc *esc)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  int fwd_s[EU_MX_MAX_FWD], fwd_r[EU_MX_MAX_FWD][EU_MX_MAX_FWD_RD], fwd_n[EU_MX_MAX_FWD], nfwd = 0;

  for (int b = 0; b < cfg->num_blocks; b++) {
    if (!member[b])
      continue;
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int s = bb->start_idx; s < bb->end_idx; s++) {
      IRQuadCompact *sq = &ir->compact_instructions[s];
      if (sq->op != TCCIR_OP_STORE)
        continue;
      IROperand d = tcc_ir_op_get_dest(ir, sq), x = tcc_ir_op_get_src1(ir, sq);
      int32_t dv = irop_get_vreg(d), xv = irop_get_vreg(x);
      if (dv < 0 || !irop_dest_defines_vreg(d))
        continue;
      int bt = irop_get_btype(d);
      if (TCCIR_DECODE_VREG_TYPE(dv) != TCCIR_VREG_TYPE_VAR || irop_is_llocal(d) ||
          (bt != IROP_BTYPE_INT8 && bt != IROP_BTYPE_INT16) ||
          mx_escaped_ssa(ir, esc, dv) || tcc_ir_operand_names_volatile_var(ir, d) ||
          nfwd >= EU_MX_MAX_FWD)
        return -1;

      int x_imm = irop_get_tag(x) == IROP_TAG_IMM32 && !x.is_lval;
      int x_mem = irop_get_tag(x) == IROP_TAG_VREG && x.is_lval && !irop_is_llocal(x) &&
                  xv >= 0 && irop_get_btype(x) == bt;
      if (x_mem && (mx_escaped_ssa(ir, esc, xv) || tcc_ir_access_is_volatile(ir, x)))
        return -1;
      int xbt = irop_get_btype(x);
      if (!x_imm && !x_mem &&
          (!irop_is_vreg_value(x) || irop_is_llocal(x) || mx_escaped_ssa(ir, esc, xv) ||
           tcc_ir_operand_names_volatile_var(ir, x) ||
           (xbt != IROP_BTYPE_INT32 && xbt != IROP_BTYPE_INT16 && xbt != IROP_BTYPE_INT8)))
        return -1;

      /* Every other mention of `dv` in the whole function must be an unsigned
       * `T <- V` read later in the SAME block `b`. */
      int nreads = 0, last = s;
      for (int i = 0; i < ir->next_instruction_index; i++) {
        if (i == s)
          continue;
        IRQuadCompact *q = &ir->compact_instructions[i];
        if (q->op == TCCIR_OP_NOP)
          continue;
        int mentions = 0;
        if (irop_config[q->op].has_dest && tcc_ir_op_dest_vreg(ir, q) == dv)
          mentions |= 1;
        if (irop_config[q->op].has_src1 && tcc_ir_op_src1_vreg(ir, q) == dv)
          mentions |= 2;
        if (irop_config[q->op].has_src2 && tcc_ir_op_src2_vreg(ir, q) == dv)
          mentions |= 4;
        if (eu_has_slot3(q->op) && irop_get_vreg(ir->iroperand_pool[q->operand_base + 3]) == dv)
          mentions |= 8;
        if (!mentions)
          continue;
        if (i < s || i >= bb->end_idx || mentions != 2 ||
            (q->op != TCCIR_OP_LOAD && q->op != TCCIR_OP_ASSIGN) ||
            nreads >= EU_MX_MAX_FWD_RD)
          return -1;
        IROperand r = tcc_ir_op_get_src1(ir, q), rd = tcc_ir_op_get_dest(ir, q);
        int rbt = irop_get_btype(rd);
        int rd_ok = rbt == IROP_BTYPE_INT32 ||
                    (rd.is_unsigned && (rbt == bt || (rbt == IROP_BTYPE_INT16 && bt == IROP_BTYPE_INT8)));
        if (x_mem)
          rd_ok = rd.is_unsigned && rbt == bt;
        if (!irop_is_vreg_value(r) || irop_get_btype(r) != bt || !r.is_unsigned ||
            irop_get_vreg(rd) < 0 || !irop_dest_defines_vreg(rd) || !rd_ok ||
            irop_is_llocal(rd) || irop_get_vreg(rd) == dv || (!x_imm && irop_get_vreg(rd) == xv))
          return -1;
        fwd_r[nfwd][nreads++] = i;
        last = i;
      }
      if (!nreads)
        return -1;

      const uint32_t mem_hz = IR_HZ_MEM_WRITE | IR_HZ_CALL | IR_HZ_CALL_PARAM | IR_HZ_CALL_SEQ |
                              IR_HZ_UPDATES_SRC | IR_HZ_ASM | IR_HZ_VLA | IR_HZ_NONLOCAL |
                              IR_HZ_CHAIN | IR_HZ_VOLATILE | IR_HZ_DEST_LVAL | IR_HZ_DEST_STACKOFF;
      for (int i = s + 1; i <= last; i++) {
        IRQuadCompact *q = &ir->compact_instructions[i];
        if (q->op == TCCIR_OP_NOP)
          continue;
        if (x_mem && i < last && ir_q_hazards(ir, q, mem_hz))
          return -1;
        if (!x_imm && i < last && irop_config[q->op].has_dest &&
            tcc_ir_op_dest_vreg(ir, q) == xv)
          return -1;
      }
      fwd_s[nfwd] = s;
      fwd_n[nfwd] = nreads;
      nfwd++;
    }
  }

  for (int f = 0; f < nfwd; f++) {
    int s = fwd_s[f];
    IRQuadCompact *sq = &ir->compact_instructions[s];
    IROperand d = tcc_ir_op_get_dest(ir, sq), x = tcc_ir_op_get_src1(ir, sq);
    uint32_t mask = irop_get_btype(d) == IROP_BTYPE_INT8 ? 0xffu : 0xffffu;
    for (int r = 0; r < fwd_n[f]; r++) {
      int ri = fwd_r[f][r];
      IRQuadCompact *q = &ir->compact_instructions[ri];
      IROperand rd = tcc_ir_op_get_dest(ir, q);
      uint32_t line = q->line_num;
      ssa_opt_nop_instr(ctx, ri);
      if (irop_get_tag(x) == IROP_TAG_VREG && x.is_lval) {
        IROperand ld = x;
        ld.is_unsigned = 1;
        write_instr_at_nop(ir, ri, TCCIR_OP_LOAD, rd, ld, irop_make_imm32(-1, 0, IROP_BTYPE_INT32));
      } else if (irop_get_tag(x) == IROP_TAG_IMM32) {
        write_instr_at_nop(ir, ri, TCCIR_OP_ASSIGN, rd,
                           irop_make_imm32(-1, (int32_t)((uint32_t)irop_get_imm64_ex(ir, x) & mask), IROP_BTYPE_INT32),
                           IROP_NONE);
      } else {
        write_instr_at_nop(ir, ri, TCCIR_OP_AND, rd, x, irop_make_imm32(-1, (int32_t)mask, IROP_BTYPE_INT32));
      }
      ir->compact_instructions[ri].line_num = line;
    }
    ssa_opt_nop_instr(ctx, s);
  }
  if (nfwd > 0)
    tcc_ir_ssa_opt_rebuild(ctx);
  return nfwd;
}

/* Simulate (emit == 0) or emit into `u_blk` (emit == 1) a mid-exit natural loop
 * whose branches are 100% decided by entry constants. */
static int mx_run_trace_ssa(IRSSAOptCtx *ctx, int h, int seed_pred, int phi_entry_pred,
                            const uint8_t *member, const EuMxEsc *esc,
                            int emit, int32_t *cur_map, int map_n,
                            int *out_trips, int *out_exec_insns,
                            int *out_exit_from, int *out_exit_blk)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  EuMxState st;
  memset(&st, 0, sizeof(st));
  st.esc = esc;
  mx_seed_entry_vars(ctx, seed_pred, phi_entry_pred, esc, &st);

  int cur_blk = h, prev_blk = phi_entry_pred;
  int trips = 1, steps = 0, exec_insns = 0;

  while (steps < 4096) {
    /* Evaluate cur_blk's PHIs simultaneously from prev_blk. */
    int nphi = 0;
    int32_t p_dst[EU_MAX_PHIS], p_val[EU_MAX_PHIS], p_mapped[EU_MAX_PHIS];
    uint8_t p_known[EU_MAX_PHIS];
    for (IRPhiNode *phi = ctx->ssa->block_phis[cur_blk]; phi; phi = phi->next) {
      if (nphi >= EU_MAX_PHIS)
        return 0;
      int32_t ov = -1;
      for (int k = 0; k < phi->num_operands; k++) {
        if (phi->operands[k].pred_block == prev_blk) {
          ov = phi->operands[k].vreg;
          break;
        }
      }
      if (ov < 0)
        return 0;
      p_dst[nphi] = phi->dest_vreg;
      int32_t val = 0;
      IROperand probe = irop_make_vreg(ov, phi->btype ? phi->btype : IROP_BTYPE_INT32);
      probe.is_unsigned = phi->is_unsigned;
      p_known[nphi] = (uint8_t)mx_read_ssa(ctx, member, &st, probe, &val);
      p_val[nphi] = val;
      if (emit) {
        int32_t mvr = ov;
        if (TCCIR_DECODE_VREG_TYPE(ov) == TCCIR_VREG_TYPE_TEMP) {
          int opos = TCCIR_DECODE_VREG_POSITION(ov);
          if (opos >= 0 && opos < map_n && cur_map[opos] >= 0)
            mvr = cur_map[opos];
        }
        p_mapped[nphi] = mvr;
      }
      nphi++;
    }
    for (int k = 0; k < nphi; k++) {
      if (!mx_set_ssa(&st, p_dst[k], p_known[k], p_val[k]))
        return 0;
      if (emit) {
        int dpos = TCCIR_DECODE_VREG_POSITION(p_dst[k]);
        if (dpos >= 0 && dpos < map_n)
          cur_map[dpos] = p_mapped[k];
      }
    }

    const IRBasicBlock *bb = &cfg->blocks[cur_blk];
    int next_blk = -2;
    for (int pc = bb->start_idx; pc < bb->end_idx; pc++) {
      if (++steps > 4096)
        return 0;
      IRQuadCompact q = ir->compact_instructions[pc];
      if (q.op == TCCIR_OP_NOP)
        continue;
      if (q.op == TCCIR_OP_JUMP) {
        next_blk = eu_block_jump_target(ctx, pc);
        break;
      }
      if (q.op == TCCIR_OP_CMP || q.op == TCCIR_OP_TEST_ZERO) {
        if (tcc_ir_barrel_shift_at(ir, &q))
          return 0;
        int j = pc + 1;
        while (j < bb->end_idx && ir->compact_instructions[j].op == TCCIR_OP_NOP)
          j++;
        if (j >= bb->end_idx)
          return 0;
        IRQuadCompact use = ir->compact_instructions[j];
        if (use.op != TCCIR_OP_JUMPIF && use.op != TCCIR_OP_SETIF)
          return 0;
        int32_t a = 0, b = 0;
        int res = 0;
        if (!mx_read_ssa(ctx, member, &st, tcc_ir_op_get_src1(ir, &q), &a) ||
            (q.op == TCCIR_OP_CMP && !mx_read_ssa(ctx, member, &st, tcc_ir_op_get_src2(ir, &q), &b)) ||
            !mx_cond_eval((int)tcc_ir_op_src1_imm(ir, &use), a, b, &res))
          return 0;
        if (use.op == TCCIR_OP_SETIF) {
          IROperand d = tcc_ir_op_get_dest(ir, &use);
          int32_t dv = irop_get_vreg(d);
          if (dv < 0 || !irop_dest_defines_vreg(d) || irop_get_btype(d) != IROP_BTYPE_INT32 ||
              tcc_ir_operand_names_volatile_var(ir, d) || !mx_set_ssa(&st, dv, 1, res))
            return 0;
          exec_insns++;
          if (emit) {
            IROperand nd = d;
            if (TCCIR_DECODE_VREG_TYPE(dv) == TCCIR_VREG_TYPE_TEMP) {
              int32_t nvr = ssa_edit_alloc_temp(ctx, dv);
              int dpos = TCCIR_DECODE_VREG_POSITION(dv);
              if (dpos >= 0 && dpos < map_n)
                cur_map[dpos] = nvr;
              irop_set_vreg(&nd, nvr);
            }
            int nidx = ssa_edit_append(ctx, TCCIR_OP_ASSIGN, nd,
                                       irop_make_imm32(-1, res, IROP_BTYPE_INT32), IROP_NONE);
            ir->compact_instructions[nidx].line_num = use.line_num;
          }
          pc = j;
          continue;
        }
        int taken_blk = eu_block_jump_target(ctx, j);
        int ft_blk = eu_block_other_succ(bb, taken_blk);
        next_blk = res ? taken_blk : ft_blk;
        break;
      }
      if (q.op == TCCIR_OP_JUMPIF || ir_op_has(q.op, IR_HZ_FLAGS_READ))
        return 0;

      exec_insns++;
      const int has4 = eu_has_slot3(q.op);
      IROperand d  = irop_config[q.op].has_dest ? tcc_ir_op_get_dest(ir, &q) : IROP_NONE;
      IROperand s1 = irop_config[q.op].has_src1 ? tcc_ir_op_get_src1(ir, &q) : IROP_NONE;
      IROperand s2 = irop_config[q.op].has_src2 ? tcc_ir_op_get_src2(ir, &q) : IROP_NONE;
      IROperand s3 = has4 ? ir->iroperand_pool[q.operand_base + 3] : IROP_NONE;

      /* Evaluate destination constant state BEFORE overwriting `dv` in `st`. */
      int has_def = eu_is_def_quad(ir, &q);
      int32_t dv = has_def ? irop_get_vreg(d) : -1;
      int new_known = 0;
      int32_t new_val = 0;
      if (dv >= 0 && irop_get_btype(d) == IROP_BTYPE_INT32 && !irop_is_llocal(d) &&
          !tcc_ir_barrel_shift_at(ir, &q) && !tcc_ir_operand_names_volatile_var(ir, d)) {
        int32_t a = 0, b = 0;
        switch (q.op) {
        case TCCIR_OP_ASSIGN:
        case TCCIR_OP_LOAD:
          if (mx_read_ssa(ctx, member, &st, s1, &a))
            new_known = 1, new_val = a;
          break;
        case TCCIR_OP_ADD:
          if (mx_read_ssa(ctx, member, &st, s1, &a) && mx_read_ssa(ctx, member, &st, s2, &b))
            new_known = 1, new_val = (int32_t)((uint32_t)a + (uint32_t)b);
          break;
        case TCCIR_OP_SUB:
          if (mx_read_ssa(ctx, member, &st, s1, &a) && mx_read_ssa(ctx, member, &st, s2, &b))
            new_known = 1, new_val = (int32_t)((uint32_t)a - (uint32_t)b);
          break;
        case TCCIR_OP_AND:
          if (mx_read_ssa(ctx, member, &st, s1, &a) && mx_read_ssa(ctx, member, &st, s2, &b))
            new_known = 1, new_val = a & b;
          break;
        case TCCIR_OP_OR:
          if (mx_read_ssa(ctx, member, &st, s1, &a) && mx_read_ssa(ctx, member, &st, s2, &b))
            new_known = 1, new_val = a | b;
          break;
        case TCCIR_OP_XOR:
          if (mx_read_ssa(ctx, member, &st, s1, &a) && mx_read_ssa(ctx, member, &st, s2, &b))
            new_known = 1, new_val = a ^ b;
          break;
        default:
          break;
        }
      }

      if (emit) {
        IROperand es1 = irop_config[q.op].has_src1 ? mx_map_op(s1, cur_map, map_n) : IROP_NONE;
        IROperand es2 = irop_config[q.op].has_src2 ? mx_map_op(s2, cur_map, map_n) : IROP_NONE;
        IROperand es3 = (has4 && tcc_ir_op_has_value_slot3(q.op)) ? mx_map_op(s3, cur_map, map_n) : s3;
        IROperand ed  = d;

        /* Fold known constant index/offset operands into immediates directly. */
        if ((q.op == TCCIR_OP_LOAD_INDEXED || q.op == TCCIR_OP_STORE_INDEXED) &&
            !tcc_ir_barrel_shift_at(ir, &q)) {
          int32_t iv = 0;
          if (!irop_is_immediate(s2) && mx_read_ssa(ctx, member, &st, s2, &iv))
            es2 = irop_make_imm32(-1, iv, IROP_BTYPE_INT32);
        } else if ((q.op == TCCIR_OP_ADD || q.op == TCCIR_OP_SUB) &&
                   !tcc_ir_barrel_shift_at(ir, &q) &&
                   irop_get_btype(d) == IROP_BTYPE_INT32 && !irop_is_immediate(s1)) {
          int32_t kv = 0;
          if (!irop_is_immediate(s2) && mx_read_ssa(ctx, member, &st, s2, &kv))
            es2 = irop_make_imm32(-1, kv, IROP_BTYPE_INT32);
        }

        if (q.op == TCCIR_OP_STORE || q.op == TCCIR_OP_STORE_INDEXED || q.op == TCCIR_OP_STORE_POSTINC) {
          if (q.op != TCCIR_OP_STORE || d.is_lval)
            ed = mx_map_op(d, cur_map, map_n);
        }
        if (has_def && dv >= 0 && TCCIR_DECODE_VREG_TYPE(dv) == TCCIR_VREG_TYPE_TEMP) {
          int32_t nvr = ssa_edit_alloc_temp(ctx, dv);
          int dpos = TCCIR_DECODE_VREG_POSITION(dv);
          if (dpos >= 0 && dpos < map_n)
            cur_map[dpos] = nvr;
          irop_set_vreg(&ed, nvr);
        }

        int nidx = has4 ? ssa_edit_append_slot3(ctx, q.op, ed, es1, es2, es3)
                        : ssa_edit_append(ctx, q.op, ed, es1, es2);
        ir->compact_instructions[nidx].line_num = q.line_num;
        tcc_ir_copy_orig_annotations(ir, q.orig_index, ir->compact_instructions[nidx].orig_index);
      }

      if (dv >= 0 && (new_known || mx_find_ssa(&st, dv) >= 0)) {
        if (!mx_set_ssa(&st, dv, new_known, new_val))
          return 0;
      }
    }

    if (next_blk == -2) {
      if (bb->num_succs != 1)
        return 0;
      next_blk = bb->succs[0];
    }
    if (next_blk < 0 || next_blk >= cfg->num_blocks)
      return 0;

    if (!member[next_blk]) {
      if (eu_block_reads_flags(ir, &cfg->blocks[next_blk]))
        return 0;
      if (out_trips) *out_trips = trips;
      if (out_exec_insns) *out_exec_insns = exec_insns;
      if (out_exit_from) *out_exit_from = cur_blk;
      if (out_exit_blk) *out_exit_blk = next_blk;
      return 1;
    }

    if (next_blk == h) {
      if (++trips > EU_MX_MAX_TRIP)
        return 0;
    } else if (tcc_ir_cfg_dominates(cfg, next_blk, cur_blk)) {
      return 0; /* unexpected inner back-edge */
    }
    prev_blk = cur_blk;
    cur_blk = next_blk;
  }
  return 0;
}

static int eu_try_midexit_loop(IRSSAOptCtx *ctx, const EuLoopInfo *li, const uint8_t *member)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const int h = li->header;

  if (tcc_ir_opt_pass_disabled("ssa:loop_unroll_midexit"))
    return 0;
  if (!li->is_leaf || li->noutside != 1 || li->single_outside < 0 ||
      li->real_insns > EU_MAX_SPAN)
    return 0;
  int h_has_exit = 0, h_goes_to_latch = 0;
  for (int s = 0; s < cfg->blocks[h].num_succs; s++) {
    int sb = cfg->blocks[h].succs[s];
    if (sb >= 0 && sb < cfg->num_blocks && !member[sb])
      h_has_exit = 1;
    if (sb == li->latch)
      h_goes_to_latch = 1;
  }
  int for_layout = (li->latch < 0) ||
                   (li->latch != h && h_has_exit && !h_goes_to_latch &&
                    cfg->blocks[li->latch].num_succs == 1);
  if (for_layout && tcc_state && TCC_OPT(tcc_state, optimize_size))
    return 0;
  if (for_layout && !eu_body_may_midexit(ctx, member, li->is_nested))
    return 0;

  /* Verify every instruction in `member[]` is legal to clone, and match
   * MX_MAX_RENAME (24) on the number of distinct TEMPs defined in the body. */
  int has_var_store = 0;
  int32_t def_temps[24];
  int ntemps = 0;
  for (int b = 0; b < cfg->num_blocks; b++) {
    if (!member[b])
      continue;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP)
        continue;
      int is_jump = (q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF);
      if (ir_op_has(q->op, IR_HZ_RETURN | IR_HZ_CALL | IR_HZ_CALL_PARAM | IR_HZ_CALL_SEQ |
                           IR_HZ_UPDATES_SRC | IR_HZ_ASM | IR_HZ_VLA | IR_HZ_NONLOCAL |
                           IR_HZ_CHAIN | IR_HZ_TRAP | IR_HZ_HINT) ||
          ir_op_has(q->op, IROP_A_RETURNS_TWICE | IROP_A_MAY_BRANCH) ||
          q->op == TCCIR_OP_BLOCK_COPY || q->op == TCCIR_OP_SELECT)
        return 0;
      if (!is_jump && ir_op_has(q->op, IR_HZ_BRANCH | IROP_A_NO_FALLTHROUGH))
        return 0;
      if (eu_is_def_quad(ir, q)) {
        int32_t dvr = tcc_ir_op_dest_vreg(ir, q);
        if (dvr >= 0 && TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP) {
          IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, dvr);
          if (dvi && ssa_opt_def_total(dvi) != 1)
            return 0;
          int seen_t = 0;
          for (int t = 0; t < ntemps; t++)
            seen_t |= (def_temps[t] == dvr);
          if (!seen_t) {
            if (ntemps >= 24)
              return 0;
            def_temps[ntemps++] = dvr;
          }
        }
        if (q->op == TCCIR_OP_STORE && dvr >= 0)
          has_var_store = 1;
      }
    }
  }

  EuMxEsc esc;
  mx_collect_escaped_ssa(ir, &esc);

  int trips = 0, exec_insns = 0, exit_from = -1, exit_blk = -1;
  if (!mx_run_trace_ssa(ctx, h, li->single_outside, li->single_outside, member, &esc, 0, NULL, 0,
                        &trips, &exec_insns, &exit_from, &exit_blk))
    return 0;
  int eff_real = li->real_insns - (for_layout && li->real_insns > 2 ? 2 : 0);
  if (trips < 2 || trips > EU_MX_MAX_TRIP || trips * eff_real > EU_MX_MAX_TOTAL || exit_blk < 0)
    return 0;

  if (has_var_store && mx_forward_narrow_var_stores_ssa(ctx, member, &esc) < 0)
    return 0;

  EuSavedExitPhi saved_ep[EU_MAX_PHIS];
  int nep = eu_save_exit_phis(ctx->ssa, exit_blk, exit_from, saved_ep, EU_MAX_PHIS);
  if (nep < 0)
    return 0;

  const int nb_orig = cfg->num_blocks;
  int map_n = (ctx->vinfo_cap > ir->next_temporary_variable ? ctx->vinfo_cap : ir->next_temporary_variable) +
              exec_insns + 64;
  int32_t *cur_map = tcc_malloc(sizeof(int32_t) * (size_t)map_n);
  for (int i = 0; i < map_n; i++)
    cur_map[i] = -1;

  ssa_edit_begin(ctx);
  int ph = ssa_edit_preheader(ctx, h);
  if (ph < 0) {
    ssa_edit_abort(ctx);
    tcc_free(cur_map);
    return 0;
  }
  int after_blk = (li->latch >= 0) ? li->latch : h;
  int u = ssa_edit_new_block(ctx, after_blk);

  if (!mx_run_trace_ssa(ctx, h, li->single_outside, ph, member, &esc, 1, cur_map, map_n,
                        NULL, NULL, NULL, NULL)) {
    ssa_edit_abort(ctx);
    tcc_free(cur_map);
    return 0;
  }

  ssa_edit_jump(ctx, exit_blk);
  ssa_edit_add_phi_edge_copy(ctx, exit_blk, u, exit_from, cur_map, map_n);
  ssa_edit_redirect(ctx, ph, h, u);

  /* Drop PHI operands from all blocks in `member[]` targeting outside blocks,
   * then clear every dead block in `member[]`. */
  for (int b = 0; b < nb_orig; b++) {
    if (!member[b])
      continue;
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int s = 0; s < bb->num_succs; s++) {
      int sb = bb->succs[s];
      if (sb >= 0 && sb < nb_orig && !member[sb])
        ssa_edit_drop_phi_pred(ctx, sb, b);
    }
    ssa_edit_clear_block(ctx, b);
  }
  ssa_edit_commit(ctx);

  for (int p = 0; p < map_n; p++) {
    if (cur_map[p] >= 0) {
      int32_t ovr = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, p);
      if (ovr != cur_map[p])
        ssa_opt_replace_all_uses(ctx, ovr, cur_map[p]);
    }
  }
  tcc_ir_ssa_opt_rebuild(ctx);
  tcc_free(cur_map);
  return 1;
}

/* ============================================================================
 * Public SSA Entry Point (one level of constant-trip unrolling)
 * ============================================================================ */

static int eu_pass_once(IRSSAOptCtx *ctx, int midexit_mode,
                        const uint8_t *was_leaf, int orig_nb)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  if (!cfg->dom_tin)
    tcc_ir_cfg_compute_dominators(cfg);

  const int nb = cfg->num_blocks;
  uint8_t *member = tcc_malloc((size_t)nb);
  uint8_t *other_m = tcc_malloc((size_t)nb);
  int *work = tcc_malloc(sizeof(int) * (size_t)nb);
  EuLoopInfo *loops = tcc_malloc(sizeof(EuLoopInfo) * (size_t)(nb > 0 ? nb : 1));
  int nloops = 0;

  for (int h = 0; h < nb; h++) {
    EuLoopInfo li;
    if (eu_collect_loop(ir, cfg, h, member, work, &li))
      loops[nloops++] = li;
  }

  /* Mark nested headers (headers sitting inside another header's natural loop). */
  for (int i = 0; i < nloops; i++) {
    EuLoopInfo dummy;
    eu_collect_loop(ir, cfg, loops[i].header, other_m, work, &dummy);
    for (int j = 0; j < nloops; j++) {
      if (i != j && other_m[loops[j].header])
        loops[j].is_nested = 1;
    }
  }

  int changed = 0;
  /* Try outermost leaf loops first, then nested leaf loops.  Only unroll
   * headers that were already leaves at the start of this level so enclosing
   * loops wait for scalar/memory SSA folding of their unrolled inner copies. */
  for (int pass_nested = 0; pass_nested < 2 && !changed; pass_nested++) {
    for (int i = 0; i < nloops && !changed; i++) {
      int h = loops[i].header;
      if (loops[i].is_nested != pass_nested || !loops[i].is_leaf)
        continue;
      if (was_leaf && (h >= orig_nb || !was_leaf[h]))
        continue;
      EuLoopInfo li;
      if (!eu_collect_loop(ir, cfg, h, member, work, &li))
        continue;
      li.is_nested = loops[i].is_nested;
      changed = midexit_mode ? eu_try_midexit_loop(ctx, &li, member)
                             : eu_try_counted_loop(ctx, &li, member);
    }
  }

  tcc_free(loops);
  tcc_free(work);
  tcc_free(other_m);
  tcc_free(member);
  return changed;
}

int ssa_opt_early_unroll_ssa(IRSSAOptCtx *ctx)
{
  if (!ctx || !ctx->ir || !ctx->cfg || !ctx->ssa)
    return 0;
  TCCIRState *ir = ctx->ir;
  if (ir->func_has_asm_goto || ctx->cfg->label_block)
    return 0;
  ssa_opt_refresh_cfg(ctx);
  if (!ssa_opt_cfg_has_loop(ctx->cfg))
    return 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    TccIrOp op = ir->compact_instructions[i].op;
    if (op == TCCIR_OP_IJUMP || op == TCCIR_OP_SETJMP || op == TCCIR_OP_NL_SETJMP)
      return 0;
  }

  eu_materialize_epilogue_void(ctx);

  int total = 0;
  while (eu_thread_leaving_back_edges(ctx))
    total++;

  if (!ctx->cfg->dom_tin)
    tcc_ir_cfg_compute_dominators(ctx->cfg);
  const int orig_nb = ctx->cfg->num_blocks;
  uint8_t *was_leaf = tcc_mallocz((size_t)(orig_nb > 0 ? orig_nb : 1));
  {
    uint8_t *member = tcc_malloc((size_t)(orig_nb > 0 ? orig_nb : 1));
    int *work = tcc_malloc(sizeof(int) * (size_t)(orig_nb > 0 ? orig_nb : 1));
    for (int h = 0; h < orig_nb; h++) {
      EuLoopInfo li;
      if (eu_collect_loop(ir, ctx->cfg, h, member, work, &li) && li.is_leaf)
        was_leaf[h] = 1;
    }
    tcc_free(work);
    tcc_free(member);
  }

  for (int round = 0; round < 24; round++) {
    if (eu_pass_once(ctx, 0, was_leaf, orig_nb)) {
      total++;
      continue;
    }
    if (eu_pass_once(ctx, 1, was_leaf, orig_nb)) {
      total++;
      continue;
    }
    break;
  }
  tcc_free(was_leaf);
  return total;
}

int ssa_opt_early_unroll(TCCIRState *ir)
{
  (void)ir;
  return 0;
}
