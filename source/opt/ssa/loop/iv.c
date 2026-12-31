/*
 *  TCC IR - SSA induction variable and derived-address analysis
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

#define USING_GLOBALS
#include "loop/iv.h"
#include "opt_loop_utils.h"
#include "opt_range.h"
#include "opt_utils.h"
#include "opt_xform.h"

static int iv_last_non_nop(TCCIRState *ir, const IRBasicBlock *bb)
{
  for (int i = bb->end_idx - 1; i >= bb->start_idx; i--) {
    if (ir->compact_instructions[i].op != TCCIR_OP_NOP)
      return i;
  }
  return -1;
}

static int iv_is_def_quad(TCCIRState *ir, const IRQuadCompact *q)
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

static int iv_loop_cmp(const void *a, const void *b)
{
  const SsaLoop *la = (const SsaLoop *)a;
  const SsaLoop *lb = (const SsaLoop *)b;
  if (la->depth != lb->depth)
    return lb->depth - la->depth; /* innermost first */
  return la->header - lb->header;
}

int ssa_iv_collect_loops(IRSSAOptCtx *ctx, SsaLoop **out_loops)
{
  if (out_loops)
    *out_loops = NULL;
  if (!ctx || !ctx->ir || !ctx->cfg || !ctx->ssa || !out_loops)
    return 0;
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  if (ir->func_has_asm_goto || cfg->num_blocks <= 0)
    return 0;
  if (!cfg->dom_tin)
    tcc_ir_cfg_compute_dominators(cfg);

  const int nb = cfg->num_blocks;
  SsaLoop *list = NULL;
  int count = 0, cap = 0;
  int *wl = tcc_malloc(sizeof(int) * (size_t)nb);

  const uint32_t write_hz = IR_HZ_CALL | IR_HZ_CALL_SEQ | IR_HZ_MEM_WRITE | IR_HZ_UPDATES_SRC |
                            IR_HZ_ASM | IR_HZ_NONLOCAL | IR_HZ_CHAIN | IR_HZ_VLA |
                            IR_HZ_VOLATILE | IR_HZ_DEST_LVAL | IR_HZ_DEST_STACKOFF;

  for (int h = 0; h < nb; h++) {
    const IRBasicBlock *hb = &cfg->blocks[h];
    if (hb->num_preds < 2 || (cfg->label_block && cfg->label_block[h]))
      continue;
    int latch = -1, nlatch = 0, outside_pred = -1, noutside = 0;
    for (int i = 0; i < hb->num_preds; i++) {
      int p = hb->preds[i];
      if (p < 0 || p >= nb)
        continue;
      if (tcc_ir_cfg_dominates(cfg, h, p)) {
        latch = p;
        nlatch++;
      } else {
        outside_pred = p;
        noutside++;
      }
    }
    if (nlatch != 1 || noutside < 1)
      continue;
    if (tcc_ir_cfg_loop_has_label_block(cfg, h, latch))
      continue;

    uint8_t *in_loop = tcc_mallocz((size_t)nb);
    in_loop[h] = 1;
    in_loop[latch] = 1;
    int sp = 0;
    if (latch != h)
      wl[sp++] = latch;
    while (sp > 0) {
      int b = wl[--sp];
      const IRBasicBlock *bb = &cfg->blocks[b];
      for (int i = 0; i < bb->num_preds; i++) {
        int p = bb->preds[i];
        if (p >= 0 && p < nb && !(cfg->dom_tin && cfg->dom_tin[p] < 0) && !in_loop[p]) {
          in_loop[p] = 1;
          wl[sp++] = p;
        }
      }
    }

    int irreducible = 0;
    int writes_mem = 0;
    int has_call = 0;
    for (int b = 0; b < nb && !irreducible; b++) {
      if (!in_loop[b])
        continue;
      const IRBasicBlock *bb = &cfg->blocks[b];
      if (b != h) {
        if (cfg->label_block && cfg->label_block[b]) {
          irreducible = 1;
          break;
        }
        for (int i = 0; i < bb->num_preds; i++) {
          int p = bb->preds[i];
          if (p >= 0 && p < nb && cfg->dom_tin && cfg->dom_tin[p] < 0)
            continue;
          if (p < 0 || p >= nb || !in_loop[p]) {
            irreducible = 1;
            break;
          }
        }
      }
      if (!writes_mem || !has_call) {
        for (int i = bb->start_idx; i < bb->end_idx; i++) {
          IRQuadCompact *q = &ir->compact_instructions[i];
          if (q->op == TCCIR_OP_NOP)
            continue;
          if (!writes_mem && ir_q_hazards(ir, q, write_hz))
            writes_mem = 1;
          if (!has_call && ir_q_hazards(ir, q, IR_HZ_CALL | IR_HZ_CALL_SEQ | IR_HZ_ASM))
            has_call = 1;
          if (writes_mem && has_call)
            break;
        }
      }
    }
    if (irreducible) {
      tcc_free(in_loop);
      continue;
    }

    /* Identify whether the loop has any early/secondary exit besides the
     * primary bottom latch branch (rotated) or header branch (top-tested). */
    int main_exit_blk = -1;
    {
      const IRBasicBlock *lb = &cfg->blocks[latch];
      int l_exits = 0;
      for (int si = 0; si < lb->num_succs; si++) {
        int s = lb->succs[si];
        if (s >= 0 && s < nb && !in_loop[s])
          l_exits++;
      }
      if (l_exits == 1) {
        main_exit_blk = latch;
      } else {
        int h_exits = 0;
        for (int si = 0; si < hb->num_succs; si++) {
          int s = hb->succs[si];
          if (s >= 0 && s < nb && !in_loop[s])
            h_exits++;
        }
        if (h_exits == 1)
          main_exit_blk = h;
      }
    }
    int has_early_exit = (main_exit_blk < 0);
    for (int b = 0; b < nb && !has_early_exit; b++) {
      if (!in_loop[b])
        continue;
      const IRBasicBlock *bb = &cfg->blocks[b];
      if (bb->num_succs == 0) {
        has_early_exit = 1;
        break;
      }
      if (b == main_exit_blk)
        continue;
      for (int si = 0; si < bb->num_succs; si++) {
        int s = bb->succs[si];
        if (s < 0 || s >= nb || !in_loop[s]) {
          has_early_exit = 1;
          break;
        }
      }
    }

    if (count >= cap) {
      cap = cap ? cap * 2 : 8;
      list = tcc_realloc(list, sizeof(SsaLoop) * (size_t)cap);
    }
    SsaLoop *lp = &list[count++];
    lp->header = h;
    lp->latch = latch;
    lp->preheader = (noutside == 1) ? outside_pred : -1;
    lp->depth = 1;
    lp->has_early_exit = has_early_exit;
    lp->writes_mem = writes_mem;
    lp->has_call = has_call;
    lp->in_loop = in_loop;
  }
  tcc_free(wl);

  for (int i = 0; i < count; i++) {
    int d = 1;
    for (int j = 0; j < count; j++) {
      if (i != j && list[j].in_loop[list[i].header])
        d++;
    }
    list[i].depth = d;
  }
  if (count > 1)
    tcc_qsort(list, (size_t)count, sizeof(SsaLoop), iv_loop_cmp);

  *out_loops = list;
  return count;
}

void ssa_iv_free_loops(SsaLoop *loops, int nloops)
{
  if (!loops)
    return;
  for (int i = 0; i < nloops; i++)
    tcc_free(loops[i].in_loop);
  tcc_free(loops);
}

static int32_t iv_chase_copies(IRSSAOptCtx *ctx, int32_t vr, int max_hops)
{
  TCCIRState *ir = ctx->ir;
  for (int h = 0; h < max_hops && vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP; h++) {
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
      break;
    IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
    if (dq->op != TCCIR_OP_ASSIGN)
      break;
    IROperand s1 = tcc_ir_op_get_src1(ir, dq);
    if (!irop_is_vreg_value(s1))
      break;
    vr = irop_get_vreg(s1);
  }
  return vr;
}

/* Recognize 64-bit split/repack `((phi >> 32) << 32) | (int32)phi` produced by
 * 32-bit legalization on long long counters (`loop_shapes_entry.c :: wide`). */
static int iv_is_i64_repack_of(IRSSAOptCtx *ctx, int32_t vr, int32_t target_vr)
{
  TCCIRState *ir = ctx->ir;
  vr = iv_chase_copies(ctx, vr, 4);
  if (vr == target_vr)
    return 1;
  if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
    return 0;
  IRQuadCompact *oq = &ir->compact_instructions[vi->def_instr];
  if (oq->op != TCCIR_OP_OR || tcc_ir_barrel_shift_at(ir, oq))
    return 0;
  IROperand a = tcc_ir_op_get_src1(ir, oq), b = tcc_ir_op_get_src2(ir, oq);
  if (!irop_is_vreg_value(a) || !irop_is_vreg_value(b))
    return 0;
  for (int side = 0; side < 2; side++) {
    int32_t hi_vr = iv_chase_copies(ctx, irop_get_vreg(side ? b : a), 4);
    int32_t lo_vr = iv_chase_copies(ctx, irop_get_vreg(side ? a : b), 4);
    if (lo_vr != target_vr || hi_vr < 0 || TCCIR_DECODE_VREG_TYPE(hi_vr) != TCCIR_VREG_TYPE_TEMP)
      continue;
    IRSSAVregInfo *hvi = ssa_opt_vinfo(ctx, hi_vr);
    if (!hvi || ssa_opt_def_total(hvi) != 1 || hvi->def_instr < 0)
      continue;
    IRQuadCompact *shl_q = &ir->compact_instructions[hvi->def_instr];
    if (shl_q->op != TCCIR_OP_SHL || !tcc_ir_op_src2_is_imm(ir, shl_q) || tcc_ir_op_src2_imm(ir, shl_q) != 32)
      continue;
    IROperand shl_s1 = tcc_ir_op_get_src1(ir, shl_q);
    if (!irop_is_vreg_value(shl_s1))
      continue;
    int32_t shr_vr = iv_chase_copies(ctx, irop_get_vreg(shl_s1), 4);
    if (shr_vr < 0 || TCCIR_DECODE_VREG_TYPE(shr_vr) != TCCIR_VREG_TYPE_TEMP)
      continue;
    IRSSAVregInfo *svi = ssa_opt_vinfo(ctx, shr_vr);
    if (!svi || ssa_opt_def_total(svi) != 1 || svi->def_instr < 0)
      continue;
    IRQuadCompact *shr_q = &ir->compact_instructions[svi->def_instr];
    if ((shr_q->op == TCCIR_OP_SHR || shr_q->op == TCCIR_OP_SAR) &&
        tcc_ir_op_src2_is_imm(ir, shr_q) && tcc_ir_op_src2_imm(ir, shr_q) == 32) {
      IROperand shr_s1 = tcc_ir_op_get_src1(ir, shr_q);
      if (irop_is_vreg_value(shr_s1) && iv_chase_copies(ctx, irop_get_vreg(shr_s1), 4) == target_vr)
        return 1;
    }
  }
  return 0;
}

static int iv_resolve_const_op(IRSSAOptCtx *ctx, const uint8_t *in_loop, IROperand op, int64_t *out, int depth)
{
  TCCIRState *ir = ctx->ir;
  if (depth > 6 || op.is_lval)
    return 0;
  if (irop_is_immediate(op) && !irop_is_sym(op)) {
    *out = irop_get_imm64_ex(ir, op);
    return 1;
  }
  if (!irop_is_vreg_value(op))
    return 0;
  int32_t vr = irop_get_vreg(op);
  if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
    return 0;
  int dblk = ctx->cfg->instr_to_block[vi->def_instr];
  if (in_loop && dblk >= 0 && dblk < ctx->cfg->num_blocks && in_loop[dblk])
    return 0;
  IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
  if (dq->op == TCCIR_OP_ASSIGN)
    return iv_resolve_const_op(ctx, in_loop, tcc_ir_op_get_src1(ir, dq), out, depth + 1);
  if (dq->op == TCCIR_OP_AND && tcc_ir_op_src2_is_imm(ir, dq)) {
    int64_t v = 0;
    if (iv_resolve_const_op(ctx, in_loop, tcc_ir_op_get_src1(ir, dq), &v, depth + 1)) {
      *out = v & tcc_ir_op_src2_imm(ir, dq);
      return 1;
    }
  }
  return 0;
}

static int64_t iv_normalize_width(int64_t v, uint8_t width, uint8_t is_unsigned)
{
  if (width == 8)
    return is_unsigned ? (int64_t)(uint8_t)v : (int64_t)(int8_t)v;
  if (width == 16)
    return is_unsigned ? (int64_t)(uint16_t)v : (int64_t)(int16_t)v;
  if (width == 32)
    return is_unsigned ? (int64_t)(uint32_t)v : (int64_t)(int32_t)v;
  return v;
}

static int iv_cond_is_unsigned(int tok)
{
  return tok == TOK_ULT || tok == TOK_ULE || tok == TOK_UGE || tok == TOK_UGT;
}

int ssa_iv_find_counters(IRSSAOptCtx *ctx, const SsaLoop *lp, SsaIV *ivs, int max_ivs)
{
  if (!ctx || !lp || !ivs || max_ivs <= 0)
    return 0;
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const int nb = cfg->num_blocks;
  int nivs = 0;

  for (IRPhiNode *phi = ctx->ssa->block_phis[lp->header]; phi && nivs < max_ivs; phi = phi->next) {
    int32_t phi_vr = phi->dest_vreg;
    if (phi_vr < 0 || TCCIR_DECODE_VREG_TYPE(phi_vr) != TCCIR_VREG_TYPE_TEMP)
      continue;
    if (phi->is_complex || phi->ldbl)
      continue;
    if (phi->btype != IROP_BTYPE_INT32 && phi->btype != IROP_BTYPE_INT64 &&
        phi->btype != IROP_BTYPE_INT8 && phi->btype != IROP_BTYPE_INT16)
      continue;
    if (tcc_ir_vreg_flag_addrtaken_get(ir, phi_vr))
      continue;
    if (phi->orig_vreg >= 0 && tcc_ir_vreg_is_valid(ir, phi->orig_vreg)) {
      IRLiveInterval *oli = tcc_ir_vreg_live_interval(ir, phi->orig_vreg);
      if ((oli && oli->is_volatile) || tcc_ir_vreg_flag_addrtaken_get(ir, phi->orig_vreg))
        continue;
    }

    int32_t latch_vr = -1;
    int have_init = 0, init_mismatch = 0;
    int32_t common_init_vr = -1;
    int have_const_init = 0;
    int64_t common_const = 0;

    for (int k = 0; k < phi->num_operands; k++) {
      int pb = phi->operands[k].pred_block;
      int32_t ovr = phi->operands[k].vreg;
      if (pb < 0 || pb >= nb || ovr < 0) {
        init_mismatch = 1;
        break;
      }
      if (pb == lp->latch) {
        latch_vr = ovr;
      } else if (!lp->in_loop[pb]) {
        IROperand pop = irop_make_vreg(ovr, phi->btype);
        pop.is_unsigned = phi->is_unsigned;
        int64_t cv = 0;
        int is_c = iv_resolve_const_op(ctx, lp->in_loop, pop, &cv, 0);
        if (!have_init) {
          have_init = 1;
          common_init_vr = ovr;
          have_const_init = is_c;
          common_const = cv;
        } else {
          if (common_init_vr != ovr)
            common_init_vr = -1;
          if (!have_const_init || !is_c || cv != common_const)
            have_const_init = 0;
          if (common_init_vr < 0 && !have_const_init) {
            init_mismatch = 1;
            break;
          }
        }
      } else {
        init_mismatch = 1;
        break;
      }
    }
    if (init_mismatch || !have_init || latch_vr < 0)
      continue;

    uint8_t width = (phi->btype == IROP_BTYPE_INT64) ? 64
                    : (phi->btype == IROP_BTYPE_INT16) ? 16
                    : (phi->btype == IROP_BTYPE_INT8) ? 8 : 32;
    uint8_t is_unsigned = phi->is_unsigned ? 1 : 0;
    int trunc_instr = -1;

    int32_t cur_vr = iv_chase_copies(ctx, latch_vr, 6);
    if (cur_vr < 0 || TCCIR_DECODE_VREG_TYPE(cur_vr) != TCCIR_VREG_TYPE_TEMP)
      continue;
    IRSSAVregInfo *cvi = ssa_opt_vinfo(ctx, cur_vr);
    if (!cvi || ssa_opt_def_total(cvi) != 1 || cvi->def_instr < 0)
      continue;
    int cidx = cvi->def_instr;
    int cblk = cfg->instr_to_block[cidx];
    if (cblk < 0 || cblk >= nb || !lp->in_loop[cblk] || !tcc_ir_cfg_dominates(cfg, cblk, lp->latch))
      continue;
    IRQuadCompact *cq = &ir->compact_instructions[cidx];

    /* Unwrap narrow integer truncation wrappers (`uchar_wrap`, `schar_cnt`). */
    if (width == 32 && !tcc_ir_barrel_shift_at(ir, cq)) {
      if (cq->op == TCCIR_OP_AND && tcc_ir_op_src2_is_imm(ir, cq)) {
        int64_t mask = tcc_ir_op_src2_imm(ir, cq);
        IROperand as1 = tcc_ir_op_get_src1(ir, cq);
        if ((mask == 0xff || mask == 0xffff) && irop_is_vreg_value(as1)) {
          width = (mask == 0xff) ? 8 : 16;
          is_unsigned = 1;
          trunc_instr = cidx;
          cur_vr = iv_chase_copies(ctx, irop_get_vreg(as1), 4);
        }
      } else if (cq->op == TCCIR_OP_ZEXT) {
        IROperand zs1 = tcc_ir_op_get_src1(ir, cq);
        int zb = irop_get_btype(zs1);
        if (irop_is_vreg_value(zs1) && (zb == IROP_BTYPE_INT8 || zb == IROP_BTYPE_INT16)) {
          width = (zb == IROP_BTYPE_INT8) ? 8 : 16;
          is_unsigned = 1;
          trunc_instr = cidx;
          cur_vr = iv_chase_copies(ctx, irop_get_vreg(zs1), 4);
        }
      } else if ((cq->op == TCCIR_OP_SAR || cq->op == TCCIR_OP_SHR) && tcc_ir_op_src2_is_imm(ir, cq)) {
        int64_t sh = tcc_ir_op_src2_imm(ir, cq);
        IROperand rs1 = tcc_ir_op_get_src1(ir, cq);
        if ((sh == 24 || sh == 16) && irop_is_vreg_value(rs1)) {
          int32_t shl_vr = iv_chase_copies(ctx, irop_get_vreg(rs1), 4);
          IRSSAVregInfo *svi = (shl_vr >= 0 && TCCIR_DECODE_VREG_TYPE(shl_vr) == TCCIR_VREG_TYPE_TEMP)
                                   ? ssa_opt_vinfo(ctx, shl_vr) : NULL;
          if (svi && ssa_opt_def_total(svi) == 1 && svi->def_instr >= 0) {
            IRQuadCompact *lq = &ir->compact_instructions[svi->def_instr];
            IROperand ls1 = tcc_ir_op_get_src1(ir, lq);
            if (lq->op == TCCIR_OP_SHL && !tcc_ir_barrel_shift_at(ir, lq) &&
                tcc_ir_op_src2_is_imm(ir, lq) && tcc_ir_op_src2_imm(ir, lq) == sh &&
                irop_is_vreg_value(ls1)) {
              width = (sh == 24) ? 8 : 16;
              is_unsigned = (cq->op == TCCIR_OP_SHR) ? 1 : 0;
              trunc_instr = cidx;
              cur_vr = iv_chase_copies(ctx, irop_get_vreg(ls1), 4);
            }
          }
        }
      }
    }

    if (cur_vr < 0 || TCCIR_DECODE_VREG_TYPE(cur_vr) != TCCIR_VREG_TYPE_TEMP)
      continue;
    IRSSAVregInfo *st_vi = ssa_opt_vinfo(ctx, cur_vr);
    if (!st_vi || ssa_opt_def_total(st_vi) != 1 || st_vi->def_instr < 0)
      continue;
    int step_idx = st_vi->def_instr;
    int step_blk = cfg->instr_to_block[step_idx];
    if (step_blk < 0 || step_blk >= nb || !lp->in_loop[step_blk] ||
        !tcc_ir_cfg_dominates(cfg, step_blk, lp->latch))
      continue;
    IRQuadCompact *sq = &ir->compact_instructions[step_idx];
    if ((sq->op != TCCIR_OP_ADD && sq->op != TCCIR_OP_SUB) || tcc_ir_barrel_shift_at(ir, sq))
      continue;

    IROperand ss1 = tcc_ir_op_get_src1(ir, sq);
    IROperand ss2 = tcc_ir_op_get_src2(ir, sq);
    int64_t step_val = 0;
    int matched = 0;
    for (int side = 0; side < (sq->op == TCCIR_OP_ADD ? 2 : 1); side++) {
      IROperand base_cand = side ? ss2 : ss1;
      IROperand imm_cand = side ? ss1 : ss2;
      if (!irop_is_vreg_value(base_cand))
        continue;
      int32_t bvr = irop_get_vreg(base_cand);
      int ok_base = (iv_chase_copies(ctx, bvr, 6) == phi_vr) ||
                    (width == 64 && iv_is_i64_repack_of(ctx, bvr, phi_vr));
      if (!ok_base)
        continue;
      int64_t imm_v = 0;
      if (!iv_resolve_const_op(ctx, lp->in_loop, imm_cand, &imm_v, 0))
        continue;
      step_val = (sq->op == TCCIR_OP_SUB) ? -imm_v : imm_v;
      matched = 1;
      break;
    }
    if (!matched || step_val == 0)
      continue;

    /* Refine 32-bit signedness from an unsigned relational exit compare. */
    if (width == 32 && !is_unsigned) {
      int chk_blks[2] = {lp->latch, lp->header};
      for (int bi = 0; bi < 2 && !is_unsigned; bi++) {
        const IRBasicBlock *bb = &cfg->blocks[chk_blks[bi]];
        int last = iv_last_non_nop(ir, bb);
        if (last <= bb->start_idx || ir->compact_instructions[last].op != TCCIR_OP_JUMPIF)
          continue;
        int tok = (int)tcc_ir_op_src1_imm(ir, &ir->compact_instructions[last]);
        if (!iv_cond_is_unsigned(tok))
          continue;
        for (int ci = last - 1; ci >= bb->start_idx; ci--) {
          int op = ir->compact_instructions[ci].op;
          if (op == TCCIR_OP_NOP || op == TCCIR_OP_ASSIGN)
            continue;
          if (op == TCCIR_OP_CMP) {
            int32_t cv1 = tcc_ir_op_src1_vreg(ir, &ir->compact_instructions[ci]);
            int32_t cv2 = tcc_ir_op_src2_vreg(ir, &ir->compact_instructions[ci]);
            if (cv1 == phi_vr || cv1 == cur_vr || cv2 == phi_vr || cv2 == cur_vr)
              is_unsigned = 1;
          }
          break;
        }
      }
    }

    SsaIV *out = &ivs[nivs++];
    out->phi_vr = phi_vr;
    out->latch_vr = latch_vr;
    out->step_vr = cur_vr;
    out->step_instr = step_idx;
    out->trunc_instr = trunc_instr;
    if (have_const_init) {
      out->has_const_init = 1;
      out->init_val = iv_normalize_width(common_const, width, is_unsigned);
      out->init_op = (common_init_vr >= 0)
                         ? irop_make_vreg(common_init_vr, phi->btype)
                         : irop_make_imm32(-1, (int32_t)out->init_val, phi->btype);
      out->init_op.is_unsigned = is_unsigned;
    } else {
      out->has_const_init = 0;
      out->init_val = 0;
      out->init_op = irop_make_vreg(common_init_vr, phi->btype);
      out->init_op.is_unsigned = is_unsigned;
    }
    out->step = step_val;
    out->width = width;
    out->is_unsigned = is_unsigned;
  }

  return nivs;
}

static IROperand iv_canon_base_ssa(IRSSAOptCtx *ctx, IROperand op)
{
  TCCIRState *ir = ctx->ir;
  for (int hop = 0; hop < 4; hop++) {
    int32_t vr = irop_get_vreg(op);
    if (vr < 0 || op.is_lval || irop_is_local(op) || irop_is_llocal(op) ||
        TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
      break;
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
      break;
    IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
    if (dq->op != TCCIR_OP_ASSIGN && dq->op != TCCIR_OP_LEA)
      break;
    IROperand src = tcc_ir_op_get_src1(ir, dq);
    if (src.is_lval || irop_is_llocal(src))
      break;
    if (irop_get_vreg(src) >= 0 && TCCIR_DECODE_VREG_TYPE(irop_get_vreg(src)) == TCCIR_VREG_TYPE_TEMP) {
      op = src;
      continue;
    }
    return src;
  }
  return op;
}

int ssa_iv_same_base(IRSSAOptCtx *ctx, IROperand a, IROperand b)
{
  a = iv_canon_base_ssa(ctx, a);
  b = iv_canon_base_ssa(ctx, b);
  int tag_a = irop_get_tag(a), tag_b = irop_get_tag(b);
  if (tag_a != tag_b || a.is_lval != b.is_lval)
    return 0;
  if (tag_a == IROP_TAG_IMM32 || tag_a == IROP_TAG_STACKOFF)
    return a.u.imm32 == b.u.imm32 && irop_get_vreg(a) == irop_get_vreg(b);
  if (tag_a == IROP_TAG_SYMREF)
    return irop_get_sym_ex(ctx->ir, a) == irop_get_sym_ex(ctx->ir, b) &&
           irop_get_imm64_ex(ctx->ir, a) == irop_get_imm64_ex(ctx->ir, b);
  if (tag_a == IROP_TAG_VREG) {
    int32_t va = irop_get_vreg(a), vb = irop_get_vreg(b);
    return va >= 0 && va == vb;
  }
  return 0;
}

int ssa_iv_base_invariant(IRSSAOptCtx *ctx, const SsaLoop *lp, IROperand base)
{
  if (!ctx || !lp || irop_is_none(base))
    return 0;
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  int tag = irop_get_tag(base);
  int32_t vr = irop_get_vreg(base);
  int vty = vr >= 0 ? TCCIR_DECODE_VREG_TYPE(vr) : -1;

  if (!base.is_lval && !irop_is_llocal(base)) {
    /* A frame slot address (`&local`) or global symbol address (`&sym`) does
     * not read memory and is loop-invariant even if the target object is volatile. */
    if (tag == IROP_TAG_STACKOFF || tag == IROP_TAG_SYMREF || vr < 0)
      return 1;
    if (tcc_ir_access_is_volatile(ir, base) || tcc_ir_operand_names_volatile_var(ir, base))
      return 0;
    if (vty == TCCIR_VREG_TYPE_TEMP) {
      IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
      if (!vi || ssa_opt_def_total(vi) != 1)
        return 0;
      int dblk = (vi->def_phi_block >= 0) ? vi->def_phi_block
                                          : (vi->def_instr >= 0 ? cfg->instr_to_block[vi->def_instr] : -1);
      return dblk >= 0 && dblk < cfg->num_blocks && !lp->in_loop[dblk];
    }
    if (vty == TCCIR_VREG_TYPE_PARAM || vty == TCCIR_VREG_TYPE_VAR) {
      if (tcc_ir_vreg_flag_addrtaken_get(ir, vr))
        return !lp->writes_mem;
      for (int b = 0; b < cfg->num_blocks; b++) {
        if (!lp->in_loop[b])
          continue;
        for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
          IRQuadCompact *q = &ir->compact_instructions[i];
          if (q->op != TCCIR_OP_NOP && iv_is_def_quad(ir, q) && tcc_ir_op_dest_vreg(ir, q) == vr)
            return 0;
        }
      }
      return 1;
    }
  }

  if (tcc_ir_access_is_volatile(ir, base) || tcc_ir_operand_names_volatile_var(ir, base))
    return 0;

  /* Own scalar slot (`V` / `P` with is_local && !is_llocal). */
  if (vr >= 0 && (vty == TCCIR_VREG_TYPE_VAR || vty == TCCIR_VREG_TYPE_PARAM) &&
      irop_is_local(base) && !irop_is_llocal(base)) {
    IRLiveInterval *li = tcc_ir_vreg_is_valid(ir, vr) ? tcc_ir_vreg_live_interval(ir, vr) : NULL;
    if (li && !li->addrtaken && !li->is_volatile && !tcc_ir_vreg_flag_addrtaken_get(ir, vr)) {
      for (int b = 0; b < cfg->num_blocks; b++) {
        if (!lp->in_loop[b])
          continue;
        for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
          IRQuadCompact *q = &ir->compact_instructions[i];
          if (q->op != TCCIR_OP_NOP && iv_is_def_quad(ir, q) && tcc_ir_op_dest_vreg(ir, q) == vr)
            return 0;
        }
      }
      return 1;
    }
  }

  /* Memory-reading base: invariant only when the loop writes no memory/calls. */
  return !lp->writes_mem;
}

int ssa_iv_limit_invariant(IRSSAOptCtx *ctx, const SsaLoop *lp, IROperand lim)
{
  if (!ctx || !lp || irop_is_none(lim) || irop_is_64bit(lim))
    return 0;
  if (irop_is_immediate(lim) && !lim.is_lval && !irop_is_sym(lim))
    return 1;
  if (!irop_is_vreg_value(lim))
    return 0;
  int32_t vr = irop_get_vreg(lim);
  if (vr < 0)
    return 0;
  int vty = TCCIR_DECODE_VREG_TYPE(vr);
  if (vty == TCCIR_VREG_TYPE_TEMP) {
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    if (!vi || ssa_opt_def_total(vi) != 1)
      return 0;
    int dblk = (vi->def_phi_block >= 0) ? vi->def_phi_block
                                        : (vi->def_instr >= 0 ? ctx->cfg->instr_to_block[vi->def_instr] : -1);
    return dblk >= 0 && dblk < ctx->cfg->num_blocks && !lp->in_loop[dblk];
  }
  if (vty == TCCIR_VREG_TYPE_PARAM || vty == TCCIR_VREG_TYPE_VAR) {
    if (tcc_ir_vreg_flag_addrtaken_get(ctx->ir, vr) ||
        tcc_ir_operand_names_volatile_var(ctx->ir, lim))
      return 0;
    for (int b = 0; b < ctx->cfg->num_blocks; b++) {
      if (!lp->in_loop[b])
        continue;
      for (int i = ctx->cfg->blocks[b].start_idx; i < ctx->cfg->blocks[b].end_idx; i++) {
        IRQuadCompact *q = &ctx->ir->compact_instructions[i];
        if (q->op != TCCIR_OP_NOP && iv_is_def_quad(ctx->ir, q) && tcc_ir_op_dest_vreg(ctx->ir, q) == vr)
          return 0;
      }
    }
    return 1;
  }
  return 0;
}

/* Locate the loop's exit CMP + JUMPIF testing `iv->step_vr` (rotated latch) or
 * `iv->phi_vr` (top-tested header).  Normalizes `*out_exit_cond` to the token
 * under which `iv_tested <cond> limit` EXITS the loop. */
int ssa_iv_find_exit_cmp(IRSSAOptCtx *ctx, const SsaLoop *lp, const SsaIV *iv,
                         int *out_cmp_idx, int *out_jif_idx, IROperand *out_limit,
                         int *out_exit_cond, int *out_tests_step)
{
  if (!ctx || !lp || !iv)
    return 0;
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const int nb = cfg->num_blocks;

  int cands[2] = {lp->latch, lp->header};
  int ncand = (lp->latch == lp->header) ? 1 : 2;

  for (int ci = 0; ci < ncand; ci++) {
    int b = cands[ci];
    const IRBasicBlock *bb = &cfg->blocks[b];
    if (bb->num_succs != 2)
      continue;
    int last = iv_last_non_nop(ir, bb);
    if (last <= bb->start_idx || ir->compact_instructions[last].op != TCCIR_OP_JUMPIF)
      continue;
    IRQuadCompact *jif = &ir->compact_instructions[last];
    int t_idx = (int)tcc_ir_op_dest_imm(ir, jif);
    if (t_idx < 0 || t_idx >= cfg->num_instrs)
      continue;
    int s_taken = cfg->instr_to_block[t_idx];
    int s_ft = (bb->succs[0] == s_taken) ? bb->succs[1] : bb->succs[0];
    if (s_taken < 0 || s_taken >= nb || s_ft < 0 || s_ft >= nb)
      continue;
    if (lp->in_loop[s_taken] == lp->in_loop[s_ft])
      continue;

    int cmp_idx = -1;
    for (int k = last - 1; k >= bb->start_idx; k--) {
      int op = ir->compact_instructions[k].op;
      if (op == TCCIR_OP_NOP || op == TCCIR_OP_ASSIGN)
        continue;
      if (op == TCCIR_OP_CMP)
        cmp_idx = k;
      break;
    }
    if (cmp_idx < 0)
      continue;
    IRQuadCompact *cq = &ir->compact_instructions[cmp_idx];
    if (tcc_ir_barrel_shift_at(ir, cq))
      continue;

    IROperand s1 = tcc_ir_op_get_src1(ir, cq);
    IROperand s2 = tcc_ir_op_get_src2(ir, cq);
    int32_t v1 = irop_is_vreg_value(s1) ? iv_chase_copies(ctx, irop_get_vreg(s1), 3) : -1;
    int32_t v2 = irop_is_vreg_value(s2) ? iv_chase_copies(ctx, irop_get_vreg(s2), 3) : -1;

    int swapped = 0, tests_step = 0;
    IROperand lim = IROP_NONE;
    if (v1 == iv->step_vr || v1 == iv->phi_vr) {
      tests_step = (v1 == iv->step_vr);
      lim = s2;
    } else if (v2 == iv->step_vr || v2 == iv->phi_vr) {
      tests_step = (v2 == iv->step_vr);
      lim = s1;
      swapped = 1;
    } else {
      continue;
    }
    /* A post-step compare only represents the bottom test in `lp->latch`, and
     * a pre-step compare only represents the top test in `lp->header` when
     * `lp->header != lp->latch` (a 1-block loop's branch sits at the bottom). */
    if (tests_step ? (b != lp->latch) : (b != lp->header || lp->header == lp->latch))
      continue;
    if (!ssa_iv_limit_invariant(ctx, lp, lim))
      continue;

    int tok = (int)tcc_ir_op_src1_imm(ir, jif);
    if (swapped) {
      tok = swap_cond_token(tok);
      if (tok < 0)
        continue;
    }
    int taken_exits = !lp->in_loop[s_taken];
    int exit_cond = taken_exits ? tok : invert_condition(tok);
    if (exit_cond < 0)
      continue;

    if (out_cmp_idx) *out_cmp_idx = cmp_idx;
    if (out_jif_idx) *out_jif_idx = last;
    if (out_limit) *out_limit = lim;
    if (out_exit_cond) *out_exit_cond = exit_cond;
    if (out_tests_step) *out_tests_step = tests_step;
    return 1;
  }
  return 0;
}

static int iv_in_allow(int idx, const int *allow, int nallow)
{
  for (int i = 0; i < nallow; i++)
    if (allow[i] == idx)
      return 1;
  return 0;
}

/* True when every use of `vr` (chasing single-use in-loop ASSIGN copies) is in
 * `allow_instrs`, `iv->step_instr`, `exit_cmp_idx`, or `iv->phi_vr`'s back-edge
 * PHI operand at `lp->header`. */
static int iv_uses_all_eliminable(IRSSAOptCtx *ctx, const SsaLoop *lp, const SsaIV *iv,
                                  int32_t vr, int exit_cmp_idx,
                                  const int *allow_instrs, int nallow, int depth)
{
  if (depth > 4 || vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi)
    return 1;
  TCCIRState *ir = ctx->ir;
  for (int u = 0; u < vi->use_count; u++) {
    if (vi->uses[u].kind == SSA_USE_PHI) {
      int pblk = vi->uses[u].idx;
      if (pblk != lp->header)
        return 0;
      /* Must ONLY feed `iv->phi_vr` on the latch edge, no other header PHI. */
      for (IRPhiNode *phi = ctx->ssa->block_phis[lp->header]; phi; phi = phi->next) {
        if (phi->dest_vreg == iv->phi_vr)
          continue;
        for (int k = 0; k < phi->num_operands; k++) {
          if (phi->operands[k].vreg == vr)
            return 0;
        }
      }
      continue;
    }
    int uidx = vi->uses[u].idx;
    if (uidx < 0 || uidx >= ctx->cfg->num_instrs)
      return 0;
    if (uidx == iv->step_instr || uidx == exit_cmp_idx || iv_in_allow(uidx, allow_instrs, nallow)) {
      /* On CMP, ensure `vr` is not read on BOTH sides (`CMP i, i`). */
      if (uidx == exit_cmp_idx) {
        IRQuadCompact *cq = &ir->compact_instructions[uidx];
        if (tcc_ir_op_src1_vreg(ir, cq) == vr && tcc_ir_op_src2_vreg(ir, cq) == vr)
          return 0;
      }
      continue;
    }
    IRQuadCompact *uq = &ir->compact_instructions[uidx];
    if (uq->op == TCCIR_OP_NOP)
      continue;
    int ublk = ctx->cfg->instr_to_block[uidx];
    if (uq->op == TCCIR_OP_ASSIGN && ublk >= 0 && lp->in_loop[ublk]) {
      IROperand ud = tcc_ir_op_get_dest(ir, uq);
      if (irop_dest_defines_vreg(ud)) {
        int32_t dvr = irop_get_vreg(ud);
        if (dvr >= 0 && iv_uses_all_eliminable(ctx, lp, iv, dvr, exit_cmp_idx, allow_instrs, nallow, depth + 1))
          continue;
      }
    }
    return 0;
  }
  return 1;
}

/* True when a block dominating `lp->header` proves register limit `lim >= 0`
 * (e.g. rotated loop's zero-trip guard `if (0 >= n) goto exit` or `if (n <= 0)`). */
static int iv_reg_limit_nonneg_on_entry(IRSSAOptCtx *ctx, const SsaLoop *lp, IROperand lim)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  int32_t lim_vr = irop_is_vreg_value(lim) ? iv_chase_copies(ctx, irop_get_vreg(lim), 4) : -1;
  if (lim_vr < 0)
    return 0;

  int cur = lp->header;
  for (int hop = 0; hop < 12 && cur >= 0 && cur < cfg->num_blocks; hop++) {
    int g = cfg->blocks[cur].idom;
    if (g < 0 || g == cur || lp->in_loop[g])
      break;
    const IRBasicBlock *gb = &cfg->blocks[g];
    if (gb->num_succs == 2) {
      int last = iv_last_non_nop(ir, gb);
      if (last > gb->start_idx && ir->compact_instructions[last].op == TCCIR_OP_JUMPIF) {
        IRQuadCompact *jif = &ir->compact_instructions[last];
        int t_idx = (int)tcc_ir_op_dest_imm(ir, jif);
        int s_taken = (t_idx >= 0 && t_idx < cfg->num_instrs) ? cfg->instr_to_block[t_idx] : -1;
        int s_ft = (gb->succs[0] == s_taken) ? gb->succs[1] : gb->succs[0];
        int taken_reaches = (s_taken >= 0 && tcc_ir_cfg_dominates(cfg, cur, lp->header) &&
                             s_taken == cur);
        int ft_reaches = (s_ft >= 0 && s_ft == cur);
        if (taken_reaches ^ ft_reaches) {
          int cmp_idx = -1;
          for (int k = last - 1; k >= gb->start_idx; k--) {
            int op = ir->compact_instructions[k].op;
            if (op == TCCIR_OP_NOP || op == TCCIR_OP_ASSIGN)
              continue;
            if (op == TCCIR_OP_CMP)
              cmp_idx = k;
            break;
          }
          if (cmp_idx >= 0 && !tcc_ir_barrel_shift_at(ir, &ir->compact_instructions[cmp_idx])) {
            IRQuadCompact *cq = &ir->compact_instructions[cmp_idx];
            IROperand s1 = tcc_ir_op_get_src1(ir, cq), s2 = tcc_ir_op_get_src2(ir, cq);
            int32_t v1 = irop_is_vreg_value(s1) ? iv_chase_copies(ctx, irop_get_vreg(s1), 4) : -1;
            int32_t v2 = irop_is_vreg_value(s2) ? iv_chase_copies(ctx, irop_get_vreg(s2), 4) : -1;
            int64_t cval = 0;
            int has_c = 0, swapped = 0;
            if (v1 == lim_vr && iv_resolve_const_op(ctx, lp->in_loop, s2, &cval, 0)) {
              has_c = 1;
            } else if (v2 == lim_vr && iv_resolve_const_op(ctx, lp->in_loop, s1, &cval, 0)) {
              has_c = 1;
              swapped = 1;
            }
            if (has_c && (int32_t)cval >= 0) {
              int tok = (int)tcc_ir_op_src1_imm(ir, jif);
              if (swapped)
                tok = swap_cond_token(tok);
              if (tok >= 0 && !taken_reaches)
                tok = invert_condition(tok);
              if (tok == TOK_GT || tok == TOK_GE)
                return 1;
            }
          }
        }
      }
    }
    cur = g;
  }
  return 0;
}

int ssa_iv_counter_eliminable(IRSSAOptCtx *ctx, const SsaLoop *lp, const SsaIV *iv,
                              const int *allow_instrs, int nallow)
{
  if (!ctx || !lp || !iv || iv->width != 32 || iv->trunc_instr >= 0 || iv->step == 0)
    return 0;
  if (!iv->has_const_init)
    return 0;
  int cmp_idx = -1, jif_idx = -1, exit_cond = -1, tests_step = 0;
  IROperand lim = IROP_NONE;
  if (!ssa_iv_find_exit_cmp(ctx, lp, iv, &cmp_idx, &jif_idx, &lim, &exit_cond, &tests_step))
    return 0;
  if (signed_to_unsigned_cond(exit_cond) < 0)
    return 0;
  /* Register limit with an early exit can wrap `base + (R << k)` on huge R;
   * a bottom-tested signed relational test without a dominating `R >= 0` guard
   * could wrap on negative R (`do { a[i]=1; } while (++i < n)` with n < 0). */
  if (!irop_is_immediate(lim)) {
    if (lp->has_early_exit || iv->step <= 0 || iv->init_val < 0)
      return 0;
    if (tests_step && (exit_cond == TOK_GE || exit_cond == TOK_GT) &&
        !iv_reg_limit_nonneg_on_entry(ctx, lp, lim))
      return 0;
  }
  if (!iv_uses_all_eliminable(ctx, lp, iv, iv->phi_vr, cmp_idx, allow_instrs, nallow, 0))
    return 0;
  if (!iv_uses_all_eliminable(ctx, lp, iv, iv->step_vr, cmp_idx, allow_instrs, nallow, 0))
    return 0;
  return 1;
}

static int iv_alu_deref_op(int op)
{
  switch (op) {
  case TCCIR_OP_ADD: case TCCIR_OP_SUB: case TCCIR_OP_MUL:
  case TCCIR_OP_AND: case TCCIR_OP_OR:  case TCCIR_OP_XOR:
  case TCCIR_OP_SHL: case TCCIR_OP_SAR: case TCCIR_OP_SHR:
  case TCCIR_OP_CMP:
    return 1;
  default:
    return 0;
  }
}

static int iv_addr_is_dereffed_ssa(IRSSAOptCtx *ctx, int32_t dest_vr)
{
  if (dest_vr < 0 || TCCIR_DECODE_VREG_TYPE(dest_vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, dest_vr);
  if (!vi)
    return 0;
  TCCIRState *ir = ctx->ir;
  for (int u = 0; u < vi->use_count; u++) {
    if (vi->uses[u].kind != SSA_USE_INSTR)
      continue;
    IRQuadCompact *uq = &ir->compact_instructions[vi->uses[u].idx];
    if ((uq->op == TCCIR_OP_LOAD || uq->op == TCCIR_OP_LOAD_INDEXED) &&
        tcc_ir_op_src1_is_lval(ir, uq) && tcc_ir_op_src1_vreg(ir, uq) == dest_vr)
      return 1;
    if ((uq->op == TCCIR_OP_STORE || uq->op == TCCIR_OP_STORE_INDEXED) &&
        tcc_ir_op_dest_is_lval(ir, uq) && tcc_ir_op_dest_vreg(ir, uq) == dest_vr)
      return 1;
    if (iv_alu_deref_op(uq->op)) {
      if (irop_config[uq->op].has_src1) {
        IROperand s1 = tcc_ir_op_get_src1(ir, uq);
        if (s1.is_lval && !irop_dest_defines_vreg(s1) && irop_get_vreg(s1) == dest_vr)
          return 1;
      }
      if (irop_config[uq->op].has_src2) {
        IROperand s2 = tcc_ir_op_get_src2(ir, uq);
        if (s2.is_lval && !irop_dest_defines_vreg(s2) && irop_get_vreg(s2) == dest_vr)
          return 1;
      }
    }
  }
  return 0;
}

/* True when a derived address TEMP stays in registers (or plain address-slot
 * derefs) without being stored to memory, passed to a call, or escaping. */
static int iv_div_stays_in_regs_ssa(IRSSAOptCtx *ctx, int32_t seed_vr)
{
  if (seed_vr < 0 || TCCIR_DECODE_VREG_TYPE(seed_vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  TCCIRState *ir = ctx->ir;
  int32_t taint[64];
  int nt = 0;
  taint[nt++] = seed_vr;

  for (int idx = 0; idx < nt; idx++) {
    int32_t vr = taint[idx];
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    if (!vi)
      continue;
    for (int u = 0; u < vi->use_count; u++) {
      if (vi->uses[u].kind == SSA_USE_PHI) {
        int pblk = vi->uses[u].idx;
        for (IRPhiNode *phi = ctx->ssa->block_phis[pblk]; phi; phi = phi->next) {
          for (int k = 0; k < phi->num_operands; k++) {
            if (phi->operands[k].vreg == vr) {
              int32_t dvr = phi->dest_vreg;
              if (dvr < 0 || TCCIR_DECODE_VREG_TYPE(dvr) != TCCIR_VREG_TYPE_TEMP)
                return 0;
              int seen = 0;
              for (int s = 0; s < nt; s++)
                if (taint[s] == dvr) seen = 1;
              if (!seen) {
                if (nt >= 64) return 0;
                taint[nt++] = dvr;
              }
            }
          }
        }
        continue;
      }
      int uidx = vi->uses[u].idx;
      IRQuadCompact *q = &ir->compact_instructions[uidx];
      if (q->op == TCCIR_OP_NOP)
        continue;

      /* Check address-slot deref vs value read. */
      if ((q->op == TCCIR_OP_LOAD || q->op == TCCIR_OP_LOAD_INDEXED) &&
          tcc_ir_op_src1_is_lval(ir, q) && tcc_ir_op_src1_vreg(ir, q) == vr) {
        if (q->op == TCCIR_OP_LOAD_INDEXED && tcc_ir_op_src2_vreg(ir, q) == vr)
          return 0;
        continue;
      }
      if ((q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_STORE_INDEXED) &&
          tcc_ir_op_dest_is_lval(ir, q) && tcc_ir_op_dest_vreg(ir, q) == vr) {
        if (tcc_ir_op_src1_vreg(ir, q) == vr ||
            (q->op == TCCIR_OP_STORE_INDEXED && tcc_ir_op_src2_vreg(ir, q) == vr))
          return 0;
        continue;
      }
      if (iv_alu_deref_op(q->op)) {
        int s1_vr = irop_config[q->op].has_src1 ? tcc_ir_op_src1_vreg(ir, q) : -1;
        int s2_vr = irop_config[q->op].has_src2 ? tcc_ir_op_src2_vreg(ir, q) : -1;
        int s1_lv = (s1_vr == vr) && tcc_ir_op_get_src1(ir, q).is_lval;
        int s2_lv = (s2_vr == vr) && tcc_ir_op_get_src2(ir, q).is_lval;
        if ((s1_lv || s2_lv) &&
            !(s1_vr == vr && !s1_lv) && !(s2_vr == vr && !s2_lv))
          continue;
      }

      if (q->op != TCCIR_OP_ASSIGN && q->op != TCCIR_OP_ADD &&
          q->op != TCCIR_OP_SUB && q->op != TCCIR_OP_CMP)
        return 0;
      if (irop_config[q->op].has_dest) {
        if (tcc_ir_op_dest_is_lval(ir, q))
          return 0;
        int32_t dv = tcc_ir_op_dest_vreg(ir, q);
        if (dv >= 0) {
          if (TCCIR_DECODE_VREG_TYPE(dv) != TCCIR_VREG_TYPE_TEMP)
            return 0;
          int seen = 0;
          for (int s = 0; s < nt; s++)
            if (taint[s] == dv) seen = 1;
          if (!seen) {
            if (nt >= 64) return 0;
            taint[nt++] = dv;
          }
        }
      }
    }
  }
  return 1;
}

/* True when every use of `dest_vr` is a plain 32-bit in-loop LOAD/STORE address
 * (or straight-line ALU folded deref), eligible for post-index `[p], #stride`. */
static int iv_scaled_deref_pure_walk_ssa(IRSSAOptCtx *ctx, const SsaLoop *lp,
                                         int def_idx, int32_t dest_vr, int stride)
{
  if (tcc_ir_opt_pass_disabled("iv_scaled_deref"))
    return 0;
  if (lp->has_early_exit)
    return 0;
  if (dest_vr < 0 || TCCIR_DECODE_VREG_TYPE(dest_vr) != TCCIR_VREG_TYPE_TEMP ||
      stride < 1 || stride > 255)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, dest_vr);
  if (!vi || vi->use_count < 1)
    return 0;
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  int def_blk = cfg->instr_to_block[def_idx];
  int in_loop_access = 0;

  for (int u = 0; u < vi->use_count; u++) {
    if (vi->uses[u].kind != SSA_USE_INSTR)
      return 0;
    int j = vi->uses[u].idx;
    int jblk = cfg->instr_to_block[j];
    IRQuadCompact *uq = &ir->compact_instructions[j];
    if (uq->op == TCCIR_OP_NOP)
      continue;

    if (uq->op == TCCIR_OP_LOAD || uq->op == TCCIR_OP_STORE) {
      int is_load = (uq->op == TCCIR_OP_LOAD);
      IROperand addr = tcc_ir_op_get_dest_or_src1(ir, uq, is_load);
      IROperand val = tcc_ir_op_get_dest_or_src1(ir, uq, !is_load);
      if (addr.is_lval && irop_get_vreg(addr) == dest_vr) {
        if (val.is_lval || irop_get_vreg(val) < 0 || irop_get_vreg(val) == dest_vr)
          return 0;
        if (irop_get_btype(addr) != IROP_BTYPE_INT32 || irop_get_btype(val) != IROP_BTYPE_INT32)
          return 0;
        if (is_load && val.is_unsigned != addr.is_unsigned)
          return 0;
        if (jblk >= 0 && lp->in_loop[jblk])
          in_loop_access = 1;
        continue;
      }
      return 0;
    }

    if (jblk == def_blk && j > def_idx && lp->in_loop[jblk] && iv_alu_deref_op(uq->op)) {
      int s1_hit = irop_config[uq->op].has_src1 && tcc_ir_op_src1_vreg(ir, uq) == dest_vr;
      int s2_hit = irop_config[uq->op].has_src2 && tcc_ir_op_src2_vreg(ir, uq) == dest_vr;
      int d_hit = irop_config[uq->op].has_dest && tcc_ir_op_dest_vreg(ir, uq) == dest_vr;
      if (!d_hit && (s1_hit ^ s2_hit)) {
        IROperand deref = tcc_ir_op_get_src1_or_2(ir, uq, s2_hit);
        if (deref.is_lval && !irop_is_local(deref) && !irop_is_llocal(deref) &&
            irop_get_btype(deref) == IROP_BTYPE_INT32 && !tcc_ir_access_is_volatile(ir, deref) &&
            (j <= def_idx + 1 || ir_xform_range_preserves_memory(ir, def_idx + 1, j - 1)) &&
            !ir_xform_range_writes_addrtaken(ir, def_idx, j)) {
          in_loop_access = 1;
          continue;
        }
      }
    }
    return 0;
  }
  return in_loop_access;
}

/* Match `vr` (through single-def copies) to an IV's `phi_vr` (`*out_after = 0`)
 * or `step_vr` (`*out_after = 1`).  Returns IV index or -1. */
static int iv_match_counter(IRSSAOptCtx *ctx, const SsaIV *ivs, int num_ivs,
                            int32_t vr, int *out_after)
{
  vr = iv_chase_copies(ctx, vr, 4);
  if (vr < 0)
    return -1;
  for (int k = 0; k < num_ivs; k++) {
    if (ivs[k].width != 32 || ivs[k].trunc_instr >= 0)
      continue;
    if (ivs[k].phi_vr == vr) {
      if (out_after) *out_after = 0;
      return k;
    }
    if (ivs[k].step_vr == vr) {
      if (out_after) *out_after = 1;
      return k;
    }
  }
  return -1;
}

int ssa_iv_find_derived(IRSSAOptCtx *ctx, const SsaLoop *lp,
                        const SsaIV *ivs, int num_ivs,
                        SsaDerivedIV *divs, int max_divs)
{
  if (!ctx || !lp || !ivs || num_ivs <= 0 || !divs || max_divs <= 0)
    return 0;
  if (tcc_ir_opt_pass_disabled("derived_iv"))
    return 0;

  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const int nb = cfg->num_blocks;
  int num_divs = 0;

  /* 0. Pre-scan single-use affine offsets `T_off = iv +/- #k` (`|k| <= 1024`)
   *    feeding a sliding-window access (`W[i - 3]`, `buf[j + 1]`). */
  typedef struct SsaAffine {
    int def_idx;
    int32_t dest_vr;
    int iv_idx;
    int after_def;
    int k;
    int stride;
    IROperand base_op;
  } SsaAffine;
  SsaAffine aff[16];
  int naff = 0;

  for (int b = 0; b < nb && naff < 16; b++) {
    if (!lp->in_loop[b])
      continue;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx && naff < 16; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if ((q->op != TCCIR_OP_ADD && q->op != TCCIR_OP_SUB) || tcc_ir_barrel_shift_at(ir, q))
        continue;
      IROperand d = tcc_ir_op_get_dest(ir, q);
      if (!irop_dest_defines_vreg(d))
        continue;
      int32_t dv = irop_get_vreg(d);
      if (dv < 0 || TCCIR_DECODE_VREG_TYPE(dv) != TCCIR_VREG_TYPE_TEMP)
        continue;
      IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, dv);
      if (!dvi || dvi->use_count != 1 || dvi->uses[0].kind != SSA_USE_INSTR)
        continue;
      IROperand s1 = tcc_ir_op_get_src1(ir, q);
      if (!irop_is_vreg_value(s1) || !tcc_ir_op_src2_is_imm(ir, q))
        continue;
      int64_t k64 = tcc_ir_op_src2_imm(ir, q);
      if (k64 < -1024 || k64 > 1024)
        continue;
      int after = 0;
      int iv_k = iv_match_counter(ctx, ivs, num_ivs, irop_get_vreg(s1), &after);
      if (iv_k < 0 || i == ivs[iv_k].step_instr)
        continue;

      int u1 = dvi->uses[0].idx;
      int u1_blk = cfg->instr_to_block[u1];
      if (u1_blk < 0 || !lp->in_loop[u1_blk])
        continue;
      IRQuadCompact *uq = &ir->compact_instructions[u1];
      IROperand found_base = IROP_NONE;
      int found_scale = -1;

      if ((uq->op == TCCIR_OP_LOAD_INDEXED || uq->op == TCCIR_OP_STORE_INDEXED) &&
          !tcc_ir_barrel_shift_at(ir, uq) && tcc_ir_op_src2_vreg(ir, uq) == dv) {
        IROperand sc_op = tcc_ir_op_get_scale(ir, uq);
        if (irop_is_immediate(sc_op)) {
          int sc = (int)irop_get_imm64_ex(ir, sc_op);
          if (sc >= 0 && sc <= 3) {
            found_base = tcc_ir_op_get_dest_or_src1(ir, uq, uq->op == TCCIR_OP_LOAD_INDEXED);
            found_scale = sc;
          }
        }
      } else if (uq->op == TCCIR_OP_SHL && !tcc_ir_barrel_shift_at(ir, uq) &&
                 tcc_ir_op_src1_vreg(ir, uq) == dv && tcc_ir_op_src2_is_imm(ir, uq)) {
        int sc = (int)tcc_ir_op_src2_imm(ir, uq);
        int32_t sh_vr = tcc_ir_op_dest_vreg(ir, uq);
        IRSSAVregInfo *shvi = (sc >= 1 && sc <= 3 && sh_vr >= 0 &&
                               TCCIR_DECODE_VREG_TYPE(sh_vr) == TCCIR_VREG_TYPE_TEMP)
                                  ? ssa_opt_vinfo(ctx, sh_vr) : NULL;
        if (shvi && shvi->use_count == 1 && shvi->uses[0].kind == SSA_USE_INSTR) {
          int aidx = shvi->uses[0].idx;
          int ablk = cfg->instr_to_block[aidx];
          IRQuadCompact *aq = &ir->compact_instructions[aidx];
          if (ablk >= 0 && lp->in_loop[ablk] && aq->op == TCCIR_OP_ADD && !tcc_ir_barrel_shift_at(ir, aq)) {
            int s1m = (tcc_ir_op_src1_vreg(ir, aq) == sh_vr);
            int s2m = (tcc_ir_op_src2_vreg(ir, aq) == sh_vr);
            int32_t avr = tcc_ir_op_dest_vreg(ir, aq);
            if ((s1m ^ s2m) && iv_addr_is_dereffed_ssa(ctx, avr)) {
              found_base = s2m ? tcc_ir_op_get_src1(ir, aq) : tcc_ir_op_get_src2(ir, aq);
              found_scale = sc;
            }
          }
        }
      } else if (uq->op == TCCIR_OP_ADD && !tcc_ir_barrel_shift_at(ir, uq)) {
        int s1m = (tcc_ir_op_src1_vreg(ir, uq) == dv);
        int s2m = (tcc_ir_op_src2_vreg(ir, uq) == dv);
        int32_t avr = tcc_ir_op_dest_vreg(ir, uq);
        if ((s1m ^ s2m) && iv_addr_is_dereffed_ssa(ctx, avr)) {
          IROperand cand_b = s2m ? tcc_ir_op_get_src1(ir, uq) : tcc_ir_op_get_src2(ir, uq);
          if (!irop_is_immediate(cand_b)) {
            found_base = cand_b;
            found_scale = 0;
          }
        }
      }

      if (found_scale >= 0 && ssa_iv_base_invariant(ctx, lp, found_base)) {
        int signed_k = (q->op == TCCIR_OP_SUB) ? -(int)k64 : (int)k64;
        int boff = signed_k * (1 << found_scale);
        if (boff >= -4095 && boff <= 4095) {
          aff[naff].def_idx = i;
          aff[naff].dest_vr = dv;
          aff[naff].iv_idx = iv_k;
          aff[naff].after_def = after;
          aff[naff].k = signed_k;
          aff[naff].stride = (int)ivs[iv_k].step * (1 << found_scale);
          aff[naff].base_op = found_base;
          naff++;
        }
      }
    }
  }

  /* Held multi-base pure walks (`d[i] = s[i]`). */
  typedef struct SsaHeldWalk {
    int iv_idx, after_def, stride, elem_size, use_idx, shl_idx;
    IROperand base_op;
  } SsaHeldWalk;
  SsaHeldWalk multi[16];
  int nmulti = 0;

  /* 1. Scaled `ADD(base, SHL/MUL(iv_or_aff, #c))`. */
  for (int b = 0; b < nb && num_divs < max_divs; b++) {
    if (!lp->in_loop[b])
      continue;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx && num_divs < max_divs; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op != TCCIR_OP_ADD || tcc_ir_barrel_shift_at(ir, q))
        continue;
      IROperand dest = tcc_ir_op_get_dest(ir, q);
      if (!irop_dest_defines_vreg(dest))
        continue;
      int32_t dest_vr = irop_get_vreg(dest);
      if (dest_vr < 0 || TCCIR_DECODE_VREG_TYPE(dest_vr) != TCCIR_VREG_TYPE_TEMP)
        continue;
      IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, dest_vr);
      if (!dvi || dvi->use_count < 1)
        continue;

      IROperand s1 = tcc_ir_op_get_src1(ir, q), s2 = tcc_ir_op_get_src2(ir, q);
      int shl_idx = -1, is_mul = 0;
      int32_t shl_vr = -1;
      IROperand base_op = IROP_NONE;

      for (int side = 0; side < 2; side++) {
        IROperand cand = side ? s1 : s2;
        IROperand other = side ? s2 : s1;
        if (!irop_is_vreg_value(cand))
          continue;
        int32_t cvr = irop_get_vreg(cand);
        if (cvr < 0 || TCCIR_DECODE_VREG_TYPE(cvr) != TCCIR_VREG_TYPE_TEMP)
          continue;
        IRSSAVregInfo *svi = ssa_opt_vinfo(ctx, cvr);
        if (!svi || ssa_opt_def_total(svi) != 1 || svi->def_instr < 0 || svi->use_count != 1)
          continue;
        int sblk = cfg->instr_to_block[svi->def_instr];
        if (sblk < 0 || !lp->in_loop[sblk])
          continue;
        IRQuadCompact *sq = &ir->compact_instructions[svi->def_instr];
        if ((sq->op == TCCIR_OP_SHL || sq->op == TCCIR_OP_MUL) && !tcc_ir_barrel_shift_at(ir, sq)) {
          shl_idx = svi->def_instr;
          shl_vr = cvr;
          is_mul = (sq->op == TCCIR_OP_MUL);
          base_op = other;
          break;
        }
      }
      if (shl_idx < 0 || !ssa_iv_base_invariant(ctx, lp, base_op))
        continue;

      IRQuadCompact *shl_q = &ir->compact_instructions[shl_idx];
      IROperand hs1 = tcc_ir_op_get_src1(ir, shl_q), hs2 = tcc_ir_op_get_src2(ir, shl_q);
      IROperand iv_cand = hs1, imm_cand = hs2;
      if (is_mul && irop_is_immediate(hs1) && !irop_is_immediate(hs2)) {
        iv_cand = hs2;
        imm_cand = hs1;
      }
      if (!irop_is_vreg_value(iv_cand) || !irop_is_immediate(imm_cand))
        continue;

      int after = 0;
      int iv_idx = iv_match_counter(ctx, ivs, num_ivs, irop_get_vreg(iv_cand), &after);
      int off_idx = -1, aff_k = 0;
      if (iv_idx < 0 && !is_mul) {
        int32_t ivr = iv_chase_copies(ctx, irop_get_vreg(iv_cand), 3);
        for (int a = 0; a < naff; a++) {
          if (aff[a].dest_vr == ivr) {
            iv_idx = aff[a].iv_idx;
            after = aff[a].after_def;
            off_idx = aff[a].def_idx;
            aff_k = aff[a].k;
            break;
          }
        }
      }
      if (iv_idx < 0)
        continue;

      int elem_size = 0;
      if (is_mul) {
        elem_size = (int)irop_get_imm64_ex(ir, imm_cand);
        if (elem_size <= 0)
          continue;
      } else {
        int shift = (int)irop_get_imm64_ex(ir, imm_cand);
        if (shift < 1 || shift > 20)
          continue;
        elem_size = 1 << shift;
      }
      int stride = (int)ivs[iv_idx].step * elem_size;
      int byte_offset = aff_k * elem_size;
      if (stride == 0 || byte_offset < -4095 || byte_offset > 4095)
        continue;

      int is_deref = iv_addr_is_dereffed_ssa(ctx, dest_vr);
      if (!is_deref) {
        if (!iv_div_stays_in_regs_ssa(ctx, dest_vr))
          continue;
        /* Non-dereferenced arithmetic DIV (`i * c + base`) whose counter stays
         * alive adds +1 loop-carried register: unprofitable across a call or
         * on a constant integer base (`(i << 3) + 5`). */
        int allow_ar[2] = {shl_idx, off_idx};
        if (!ssa_iv_counter_eliminable(ctx, lp, &ivs[iv_idx], allow_ar, off_idx >= 0 ? 2 : 1)) {
          if (lp->has_call || irop_is_immediate(base_op))
            continue;
        }
      } else {
        int allow_one[2] = {shl_idx, off_idx};
        int nallow_one = (off_idx >= 0) ? 2 : 1;
        int postinc_ok = (off_idx < 0) &&
                         iv_scaled_deref_pure_walk_ssa(ctx, lp, i, dest_vr, stride) &&
                         ssa_iv_counter_eliminable(ctx, lp, &ivs[iv_idx], allow_one, nallow_one);
        if (!postinc_ok) {
          /* Check if this access belongs to an affine sliding-window group on the same base. */
          int has_aff_peer = (off_idx >= 0);
          for (int a = 0; a < naff && !has_aff_peer; a++) {
            if (aff[a].iv_idx == iv_idx && aff[a].after_def == after &&
                aff[a].stride == stride && ssa_iv_same_base(ctx, aff[a].base_op, base_op))
              has_aff_peer = 1;
          }
          int group_ok = 0;
          if (has_aff_peer && iv_div_stays_in_regs_ssa(ctx, dest_vr)) {
            int g_allow[32], nga = 0;
            for (int a = 0; a < naff && nga < 30; a++) {
              if (aff[a].iv_idx == iv_idx)
                g_allow[nga++] = aff[a].def_idx;
            }
            for (int sb = 0; sb < nb && nga < 30; sb++) {
              if (!lp->in_loop[sb])
                continue;
              for (int si = cfg->blocks[sb].start_idx; si < cfg->blocks[sb].end_idx && nga < 30; si++) {
                IRQuadCompact *sq = &ir->compact_instructions[si];
                if (sq->op == TCCIR_OP_SHL && !tcc_ir_barrel_shift_at(ir, sq) &&
                    tcc_ir_op_src2_is_imm(ir, sq)) {
                  int sc = (int)tcc_ir_op_src2_imm(ir, sq);
                  int sa = 0;
                  if (sc >= 1 && sc <= 3 && (1 << sc) == elem_size &&
                      iv_match_counter(ctx, ivs, num_ivs, tcc_ir_op_src1_vreg(ir, sq), &sa) == iv_idx &&
                      sa == after)
                    g_allow[nga++] = si;
                }
              }
            }
            group_ok = ssa_iv_counter_eliminable(ctx, lp, &ivs[iv_idx], g_allow, nga);
          }
          if (!group_ok) {
            if (off_idx < 0 && nmulti < 16 &&
                iv_scaled_deref_pure_walk_ssa(ctx, lp, i, dest_vr, stride)) {
              multi[nmulti].iv_idx = iv_idx;
              multi[nmulti].after_def = after;
              multi[nmulti].stride = stride;
              multi[nmulti].elem_size = elem_size;
              multi[nmulti].use_idx = i;
              multi[nmulti].shl_idx = shl_idx;
              multi[nmulti].base_op = base_op;
              nmulti++;
            }
            continue;
          }
        }
      }

      (void)shl_vr;
      SsaDerivedIV *d = &divs[num_divs++];
      d->iv_idx = iv_idx;
      d->base_op = base_op;
      d->base_vr = irop_get_vreg(base_op);
      d->stride = stride;
      d->elem_size = elem_size;
      d->offset = byte_offset;
      d->origin = 0;
      d->use_idx = i;
      d->shl_idx = shl_idx;
      d->off_idx = off_idx;
      d->use_after_def = after;
      d->share_with = -1;
    }
  }

  /* Admit held multi-base pure walks (`d[i] = s[i]`) when all bases differ
   * and together retire their counter. */
  for (int a = 0; a < nmulti; a++) {
    if (multi[a].iv_idx < 0)
      continue;
    int members[16], nm = 0, distinct = 1;
    int allow[48], nallow = 0;
    int iv_k = multi[a].iv_idx;
    for (int d = 0; d < num_divs && nallow < 32; d++) {
      if (divs[d].iv_idx == iv_k) {
        if (divs[d].shl_idx >= 0) allow[nallow++] = divs[d].shl_idx;
        if (divs[d].off_idx >= 0) allow[nallow++] = divs[d].off_idx;
      }
    }
    for (int b = a; b < nmulti; b++) {
      if (multi[b].iv_idx != iv_k || multi[b].stride != multi[a].stride ||
          multi[b].after_def != multi[a].after_def)
        continue;
      for (int m = 0; m < nm; m++) {
        if (ssa_iv_same_base(ctx, multi[members[m]].base_op, multi[b].base_op))
          distinct = 0;
      }
      members[nm++] = b;
      if (nallow < 48)
        allow[nallow++] = multi[b].shl_idx;
    }
    for (int m = 0; m < nm; m++)
      multi[members[m]].iv_idx = -1;
    if (nm < 2 || !distinct || num_divs + nm > max_divs ||
        !ssa_iv_counter_eliminable(ctx, lp, &ivs[iv_k], allow, nallow))
      continue;
    for (int m = 0; m < nm; m++) {
      int b = members[m];
      SsaDerivedIV *d = &divs[num_divs++];
      d->iv_idx = iv_k;
      d->base_op = multi[b].base_op;
      d->base_vr = irop_get_vreg(multi[b].base_op);
      d->stride = multi[b].stride;
      d->elem_size = multi[b].elem_size;
      d->offset = 0;
      d->origin = 0;
      d->use_idx = multi[b].use_idx;
      d->shl_idx = multi[b].shl_idx;
      d->off_idx = -1;
      d->use_after_def = multi[b].after_def;
      d->share_with = -1;
    }
  }

  /* 2. Fused `MLA(iv, #mul_const, base)`. */
  for (int b = 0; b < nb && num_divs < max_divs; b++) {
    if (!lp->in_loop[b])
      continue;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx && num_divs < max_divs; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op != TCCIR_OP_MLA)
        continue;
      IROperand dest = tcc_ir_op_get_dest(ir, q);
      IROperand s1 = tcc_ir_op_get_src1(ir, q);
      IROperand s2 = tcc_ir_op_get_src2(ir, q);
      IROperand accum = tcc_ir_op_get_accum(ir, q);
      if (!irop_dest_defines_vreg(dest) || !irop_is_vreg_value(s1) || !irop_is_immediate(s2))
        continue;
      int elem_size = (int)irop_get_imm64_ex(ir, s2);
      if (elem_size <= 0 || !ssa_iv_base_invariant(ctx, lp, accum))
        continue;
      int after = 0;
      int iv_idx = iv_match_counter(ctx, ivs, num_ivs, irop_get_vreg(s1), &after);
      if (iv_idx < 0)
        continue;
      int32_t dest_vr = irop_get_vreg(dest);
      IRSSAVregInfo *dvi = (dest_vr >= 0 && TCCIR_DECODE_VREG_TYPE(dest_vr) == TCCIR_VREG_TYPE_TEMP)
                               ? ssa_opt_vinfo(ctx, dest_vr) : NULL;
      if (!dvi || dvi->use_count < 1)
        continue;
      int stride = (int)ivs[iv_idx].step * elem_size;
      if (iv_addr_is_dereffed_ssa(ctx, dest_vr)) {
        int allow_one[1] = {i};
        if (!iv_scaled_deref_pure_walk_ssa(ctx, lp, i, dest_vr, stride) ||
            !ssa_iv_counter_eliminable(ctx, lp, &ivs[iv_idx], allow_one, 1))
          continue;
      } else {
        if (!iv_div_stays_in_regs_ssa(ctx, dest_vr))
          continue;
        int allow_one[1] = {i};
        if (!ssa_iv_counter_eliminable(ctx, lp, &ivs[iv_idx], allow_one, 1) &&
            (lp->has_call || irop_is_immediate(accum)))
          continue;
      }

      SsaDerivedIV *d = &divs[num_divs++];
      d->iv_idx = iv_idx;
      d->base_op = accum;
      d->base_vr = irop_get_vreg(accum);
      d->stride = stride;
      d->elem_size = elem_size;
      d->offset = 0;
      d->origin = 0;
      d->use_idx = i;
      d->shl_idx = -1;
      d->off_idx = -1;
      d->use_after_def = after;
      d->share_with = -1;
    }
  }

  /* 3. `LOAD_INDEXED` / `STORE_INDEXED` with index `iv` or affine `iv +/- k`. */
  for (int b = 0; b < nb && num_divs < max_divs; b++) {
    if (!lp->in_loop[b])
      continue;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx && num_divs < max_divs; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      int is_load = (q->op == TCCIR_OP_LOAD_INDEXED);
      int is_store = (q->op == TCCIR_OP_STORE_INDEXED);
      if ((!is_load && !is_store) || tcc_ir_barrel_shift_at(ir, q))
        continue;
      IROperand base_op = tcc_ir_op_get_dest_or_src1(ir, q, is_load);
      IROperand val_op = tcc_ir_op_get_dest_or_src1(ir, q, !is_load);
      IROperand scale_op = tcc_ir_op_get_scale(ir, q);
      IROperand idx_op = tcc_ir_op_get_src2(ir, q);
      if (val_op.btype != IROP_BTYPE_INT32 || !irop_is_immediate(scale_op) || !irop_is_vreg_value(idx_op))
        continue;
      int scale = (int)irop_get_imm64_ex(ir, scale_op);
      if (scale < 0 || scale > 3 || !ssa_iv_base_invariant(ctx, lp, base_op))
        continue;

      int after = 0;
      int iv_idx = iv_match_counter(ctx, ivs, num_ivs, irop_get_vreg(idx_op), &after);
      int off_idx = -1, aff_k = 0;
      if (iv_idx < 0) {
        int32_t ivr = iv_chase_copies(ctx, irop_get_vreg(idx_op), 3);
        for (int a = 0; a < naff; a++) {
          if (aff[a].dest_vr == ivr) {
            iv_idx = aff[a].iv_idx;
            after = aff[a].after_def;
            off_idx = aff[a].def_idx;
            aff_k = aff[a].k;
            break;
          }
        }
      }
      if (iv_idx < 0)
        continue;
      int elem_size = 1 << scale;
      int stride = (int)ivs[iv_idx].step * elem_size;
      int byte_offset = aff_k * elem_size;
      if (byte_offset < -4095 || byte_offset > 4095)
        continue;

      int allow[32], nallow = 0;
      allow[nallow++] = i;
      if (off_idx >= 0)
        allow[nallow++] = off_idx;
      for (int a = 0; a < naff && nallow < 30; a++) {
        if (aff[a].iv_idx == iv_idx)
          allow[nallow++] = aff[a].def_idx;
      }
      for (int sb = 0; sb < nb && nallow < 30; sb++) {
        if (!lp->in_loop[sb])
          continue;
        for (int si = cfg->blocks[sb].start_idx; si < cfg->blocks[sb].end_idx && nallow < 30; si++) {
          IRQuadCompact *sq = &ir->compact_instructions[si];
          if ((sq->op == TCCIR_OP_LOAD_INDEXED || sq->op == TCCIR_OP_STORE_INDEXED) &&
              !tcc_ir_barrel_shift_at(ir, sq)) {
            IROperand sv = tcc_ir_op_get_dest_or_src1(ir, sq, sq->op == TCCIR_OP_STORE_INDEXED);
            IROperand sb_op = tcc_ir_op_get_dest_or_src1(ir, sq, sq->op == TCCIR_OP_LOAD_INDEXED);
            IROperand ssc = tcc_ir_op_get_scale(ir, sq);
            if (sv.btype == IROP_BTYPE_INT32 && irop_is_immediate(ssc) &&
                ssa_iv_base_invariant(ctx, lp, sb_op))
              allow[nallow++] = si;
          }
        }
      }
      if (!ssa_iv_counter_eliminable(ctx, lp, &ivs[iv_idx], allow, nallow))
        continue;

      SsaDerivedIV *d = &divs[num_divs++];
      d->iv_idx = iv_idx;
      d->base_op = base_op;
      d->base_vr = irop_get_vreg(base_op);
      d->stride = stride;
      d->elem_size = elem_size;
      d->offset = byte_offset;
      d->origin = 0;
      d->use_idx = i;
      d->shl_idx = -1;
      d->off_idx = off_idx;
      d->use_after_def = after;
      d->share_with = -1;
    }
  }

  /* 4. Unscaled dereferenced `ADD(base, iv_or_aff)` (`dst[j]`, `buf[j + 1]`). */
  for (int b = 0; b < nb && num_divs < max_divs; b++) {
    if (!lp->in_loop[b])
      continue;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx && num_divs < max_divs; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op != TCCIR_OP_ADD || tcc_ir_barrel_shift_at(ir, q))
        continue;
      int dup = 0;
      for (int d = 0; d < num_divs; d++)
        if (divs[d].use_idx == i || divs[d].off_idx == i)
          dup = 1;
      if (dup)
        continue;

      IROperand dest = tcc_ir_op_get_dest(ir, q);
      if (!irop_dest_defines_vreg(dest))
        continue;
      int32_t dest_vr = irop_get_vreg(dest);
      if (dest_vr < 0 || TCCIR_DECODE_VREG_TYPE(dest_vr) != TCCIR_VREG_TYPE_TEMP ||
          !iv_addr_is_dereffed_ssa(ctx, dest_vr) || !iv_div_stays_in_regs_ssa(ctx, dest_vr))
        continue;

      IROperand s1 = tcc_ir_op_get_src1(ir, q), s2 = tcc_ir_op_get_src2(ir, q);
      int iv_idx = -1, after = 0, off_idx = -1, aff_k = 0;
      IROperand base_op = IROP_NONE;

      for (int side = 0; side < 2 && iv_idx < 0; side++) {
        IROperand cand = side ? s2 : s1;
        IROperand other = side ? s1 : s2;
        if (!irop_is_vreg_value(cand) || irop_is_immediate(other))
          continue;
        int k = iv_match_counter(ctx, ivs, num_ivs, irop_get_vreg(cand), &after);
        int ok_off = -1, ok_k = 0;
        if (k < 0) {
          int32_t cvr = iv_chase_copies(ctx, irop_get_vreg(cand), 3);
          for (int a = 0; a < naff; a++) {
            if (aff[a].dest_vr == cvr) {
              k = aff[a].iv_idx;
              after = aff[a].after_def;
              ok_off = aff[a].def_idx;
              ok_k = aff[a].k;
              break;
            }
          }
        }
        if (k < 0)
          continue;
        if (irop_is_vreg_value(other) && iv_match_counter(ctx, ivs, num_ivs, irop_get_vreg(other), NULL) >= 0)
          continue;
        if (!ssa_iv_base_invariant(ctx, lp, other))
          continue;
        iv_idx = k;
        off_idx = ok_off;
        aff_k = ok_k;
        base_op = other;
      }
      if (iv_idx < 0)
        continue;

      /* Collect all unscaled deref ADDs (+ affine offsets) on `iv_idx` so
       * multi-base byte copies (`d[j] = s[j]`) and `buf[j] + buf[j+1]` qualify. */
      int has_aff_on_iv = (off_idx >= 0);
      for (int a = 0; a < naff && !has_aff_on_iv; a++)
        if (aff[a].iv_idx == iv_idx)
          has_aff_on_iv = 1;
      /* Without an affine group, an early-exit byte loop cannot post-increment
       * and a register-based `-Os` byte loop is smaller in `[base, i]` form. */
      if (!has_aff_on_iv) {
        if (lp->has_early_exit)
          continue;
        if (tcc_state && TCC_OPT(tcc_state, optimize_size) &&
            irop_get_tag(base_op) == IROP_TAG_VREG && !base_op.is_lval)
          continue;
      }
      int allow[32], nallow = 0;
      allow[nallow++] = i;
      if (off_idx >= 0)
        allow[nallow++] = off_idx;
      for (int a = 0; a < naff && nallow < 30; a++) {
        if (aff[a].iv_idx == iv_idx)
          allow[nallow++] = aff[a].def_idx;
      }
      for (int sb = 0; sb < nb && nallow < 30; sb++) {
        if (!lp->in_loop[sb])
          continue;
        for (int si = cfg->blocks[sb].start_idx; si < cfg->blocks[sb].end_idx && nallow < 30; si++) {
          if (si == i || si == ivs[iv_idx].step_instr)
            continue;
          IRQuadCompact *sq = &ir->compact_instructions[si];
          if (sq->op != TCCIR_OP_ADD || tcc_ir_barrel_shift_at(ir, sq))
            continue;
          int32_t sdvr = tcc_ir_op_dest_vreg(ir, sq);
          if (sdvr >= 0 && iv_addr_is_dereffed_ssa(ctx, sdvr))
            allow[nallow++] = si;
        }
      }
      if (!ssa_iv_counter_eliminable(ctx, lp, &ivs[iv_idx], allow, nallow))
        continue;

      SsaDerivedIV *d = &divs[num_divs++];
      d->iv_idx = iv_idx;
      d->base_op = base_op;
      d->base_vr = irop_get_vreg(base_op);
      d->stride = (int)ivs[iv_idx].step;
      d->elem_size = 1;
      d->offset = aff_k;
      d->origin = 0;
      d->use_idx = i;
      d->shl_idx = -1;
      d->off_idx = off_idx;
      d->use_after_def = after;
      d->share_with = -1;
    }
  }

  /* Link affine sliding-window groups (`share_with` and `origin = min_offset`). */
  for (int dj = 1; dj < num_divs; dj++) {
    for (int dk = 0; dk < dj; dk++) {
      if (divs[dk].share_with >= 0)
        continue;
      if (divs[dj].iv_idx != divs[dk].iv_idx || divs[dj].stride != divs[dk].stride ||
          divs[dj].use_after_def != divs[dk].use_after_def)
        continue;
      if (!ssa_iv_same_base(ctx, divs[dj].base_op, divs[dk].base_op))
        continue;
      divs[dj].share_with = dk;
      break;
    }
  }
  for (int di = 0; di < num_divs; di++) {
    if (divs[di].share_with >= 0)
      continue;
    int group_affine = (divs[di].off_idx >= 0);
    for (int dj = di + 1; dj < num_divs && !group_affine; dj++) {
      if (divs[dj].share_with == di && divs[dj].off_idx >= 0)
        group_affine = 1;
    }
    if (!group_affine) {
      /* Non-affine duplicates keep independent handling unless sliding-window. */
      for (int dj = di + 1; dj < num_divs; dj++) {
        if (divs[dj].share_with == di)
          divs[dj].share_with = -1;
      }
      continue;
    }
    int min_off = divs[di].offset;
    int max_off = divs[di].offset;
    for (int dj = di + 1; dj < num_divs; dj++) {
      if (divs[dj].share_with != di)
        continue;
      if (divs[dj].offset < min_off) min_off = divs[dj].offset;
      if (divs[dj].offset > max_off) max_off = divs[dj].offset;
    }
    if (max_off - min_off <= 4095)
      divs[di].origin = min_off;
  }

  return num_divs;
}
