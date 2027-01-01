/*
 *  TCC IR - SSA induction variable strength reduction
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
#include <limits.h>
#include "loop/iv.h"
#include "opt_loop_utils.h"
#include "opt_range.h"
#include "opt_utils.h"
#include "opt_xform.h"

#define SSA_IVSR_MAX_ROUNDS 16

typedef struct IvsrDivPlan {
  int active;
  int dom_deref;
  int alu_deref_idx;
  int alu_deref_side;
  int32_t ptr_init_vr;
  int32_t ptr_phi_vr;
  int32_t ptr_next_vr;
  IROperand base_reg_op;
} IvsrDivPlan;

typedef struct IvsrElimPlan {
  int active;
  int best_di;
  int cmp_idx;
  int jif_idx;
  IROperand lim;
  int exit_cond;
  int new_jif_cond;
  int tests_step;
  int need_pre_guard;
  int guard_cond;
  int exit_blk;
  int lim_shift;
  int32_t end_vr;
} IvsrElimPlan;

typedef struct IvsrGuardRepair {
  int32_t phi_vr;
  int32_t copy_vr;
  int32_t entry_vr;
} IvsrGuardRepair;

static int ivsr_phi_has_out_of_loop_use(IRSSAOptCtx *ctx, const SsaLoop *lp, int32_t phi_vr)
{
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, phi_vr);
  if (!vi)
    return 0;
  for (int u = 0; u < vi->use_count; u++) {
    int ub = (vi->uses[u].kind == SSA_USE_PHI)
                 ? vi->uses[u].idx
                 : ((vi->uses[u].idx >= 0 && vi->uses[u].idx < ctx->cfg->num_instrs)
                        ? ctx->cfg->instr_to_block[vi->uses[u].idx] : -1);
    if (ub >= 0 && ub < ctx->cfg->num_blocks && !lp->in_loop[ub])
      return 1;
  }
  return 0;
}

static int ivsr_alu_deref_op(int op)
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

static void ivsr_rewrite_indexed(TCCIRState *ir, IRQuadCompact *q, IROperand ptr_op, int rel)
{
  int is_load = (q->op == TCCIR_OP_LOAD_INDEXED);
  IROperand old_base = tcc_ir_op_get_dest_or_src1(ir, q, is_load);
  IROperand value = tcc_ir_op_get_dest_or_src1(ir, q, !is_load);
  if (rel == 0) {
    IROperand ptr_lval = ptr_op;
    ptr_lval.is_lval = 1;
    ptr_lval.btype = is_load ? value.btype : old_base.btype;
    ptr_lval.is_unsigned = is_load ? value.is_unsigned : old_base.is_unsigned;
    irop_carry_access_marks(&ptr_lval, old_base);
    q->op = is_load ? TCCIR_OP_LOAD : TCCIR_OP_STORE;
    if (is_load)
      tcc_ir_op_set_src1(ir, q, ptr_lval);
    else
      tcc_ir_op_set_dest(ir, q, ptr_lval);
    return;
  }
  IROperand new_base = ptr_op;
  new_base.is_lval = old_base.is_lval;
  irop_carry_access_marks(&new_base, old_base);
  new_base.aux |= old_base.aux;
  tcc_ir_pool_ensure(ir, 4);
  int operand_base = ir->iroperand_pool_count;
  if (is_load) {
    tcc_ir_pool_add(ir, value);
    tcc_ir_pool_add(ir, new_base);
  } else {
    tcc_ir_pool_add(ir, new_base);
    tcc_ir_pool_add(ir, value);
  }
  tcc_ir_pool_add(ir, irop_make_imm32(-1, rel, IROP_BTYPE_INT32));
  tcc_ir_pool_add(ir, irop_make_imm32(-1, 0, IROP_BTYPE_INT32));
  q->operand_base = operand_base;
}

static int ivsr_addr_dom_deref(IRSSAOptCtx *ctx, const SsaLoop *lp, int use_idx)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  IRQuadCompact *q = &ir->compact_instructions[use_idx];
  if (q->op == TCCIR_OP_LOAD_INDEXED || q->op == TCCIR_OP_STORE_INDEXED) {
    int b = cfg->instr_to_block[use_idx];
    return b >= 0 && b < cfg->num_blocks && lp->in_loop[b] &&
           tcc_ir_cfg_dominates(cfg, b, lp->latch);
  }
  int32_t avr = tcc_ir_op_dest_vreg(ir, q);
  if (avr < 0 || TCCIR_DECODE_VREG_TYPE(avr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, avr);
  if (!vi)
    return 0;
  for (int u = 0; u < vi->use_count; u++) {
    if (vi->uses[u].kind != SSA_USE_INSTR)
      continue;
    int j = vi->uses[u].idx;
    int jb = cfg->instr_to_block[j];
    if (jb < 0 || jb >= cfg->num_blocks || !lp->in_loop[jb] ||
        !tcc_ir_cfg_dominates(cfg, jb, lp->latch))
      continue;
    IRQuadCompact *uq = &ir->compact_instructions[j];
    if ((uq->op == TCCIR_OP_LOAD || uq->op == TCCIR_OP_LOAD_INDEXED) &&
        tcc_ir_op_src1_is_lval(ir, uq) && tcc_ir_op_src1_vreg(ir, uq) == avr)
      return 1;
    if ((uq->op == TCCIR_OP_STORE || uq->op == TCCIR_OP_STORE_INDEXED) &&
        tcc_ir_op_dest_is_lval(ir, uq) && tcc_ir_op_dest_vreg(ir, uq) == avr)
      return 1;
    if (ivsr_alu_deref_op(uq->op)) {
      if (irop_config[uq->op].has_src1) {
        IROperand s1 = tcc_ir_op_get_src1(ir, uq);
        if (s1.is_lval && !irop_dest_defines_vreg(s1) && irop_get_vreg(s1) == avr)
          return 1;
      }
      if (irop_config[uq->op].has_src2) {
        IROperand s2 = tcc_ir_op_get_src2(ir, uq);
        if (s2.is_lval && !irop_dest_defines_vreg(s2) && irop_get_vreg(s2) == avr)
          return 1;
      }
    }
  }
  return 0;
}

static void ivsr_find_alu_deref_split(IRSSAOptCtx *ctx, int use_idx,
                                      int *out_idx, int *out_side)
{
  *out_idx = -1;
  *out_side = 0;
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  IRQuadCompact *q = &ir->compact_instructions[use_idx];
  if (q->op == TCCIR_OP_LOAD_INDEXED || q->op == TCCIR_OP_STORE_INDEXED)
    return;
  int32_t avr = tcc_ir_op_dest_vreg(ir, q);
  if (avr < 0 || TCCIR_DECODE_VREG_TYPE(avr) != TCCIR_VREG_TYPE_TEMP)
    return;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, avr);
  if (!vi || vi->use_count != 1 || vi->uses[0].kind != SSA_USE_INSTR)
    return;
  int k = vi->uses[0].idx;
  if (k <= use_idx || cfg->instr_to_block[k] != cfg->instr_to_block[use_idx])
    return;
  IRQuadCompact *kq = &ir->compact_instructions[k];
  if (!ivsr_alu_deref_op(kq->op))
    return;
  int s1_hit = irop_config[kq->op].has_src1 && tcc_ir_op_src1_vreg(ir, kq) == avr;
  int s2_hit = irop_config[kq->op].has_src2 && tcc_ir_op_src2_vreg(ir, kq) == avr;
  int d_hit = irop_config[kq->op].has_dest && tcc_ir_op_dest_vreg(ir, kq) == avr;
  if (d_hit || !(s1_hit ^ s2_hit))
    return;
  IROperand deref = tcc_ir_op_get_src1_or_2(ir, kq, s2_hit);
  if (!deref.is_lval || irop_is_local(deref) || irop_is_llocal(deref) ||
      irop_get_btype(deref) != IROP_BTYPE_INT32 || tcc_ir_access_is_volatile(ir, deref))
    return;
  if ((k > use_idx + 1 && !ir_xform_range_preserves_memory(ir, use_idx + 1, k - 1)) ||
      ir_xform_range_writes_addrtaken(ir, use_idx, k))
    return;
  *out_idx = k;
  *out_side = s2_hit;
}

/* Whether evaluating `base` loads through a pointer, which may be valid only
 * where the program does it: a slot or a global can be read anywhere. */
static int ivsr_base_derefs_pointer(IROperand base)
{
  return irop_is_llocal(base) || (base.is_lval && irop_get_vreg(base) >= 0 && !irop_is_local(base));
}

/* Whether no iteration leaves the loop without passing `blk`.  With
 * `but_header`, an exit taken in the header does not count: the caller puts the
 * zero-trip test in front of the loop. */
static int ivsr_runs_before_exit(IRSSAOptCtx *ctx, const SsaLoop *lp, int blk, int but_header)
{
  IRCFG *cfg = ctx->cfg;
  for (int b = 0; b < cfg->num_blocks; b++) {
    if (!lp->in_loop[b] || (but_header && b == lp->header))
      continue;
    const IRBasicBlock *bb = &cfg->blocks[b];
    int leaves = tcc_ir_cfg_block_returns(ctx->ir, cfg, b);
    for (int k = 0; k < bb->num_succs; k++)
      leaves |= !lp->in_loop[bb->succs[k]];
    if (leaves && !tcc_ir_cfg_dominates(cfg, blk, b))
      return 0;
  }
  return tcc_ir_cfg_dominates(cfg, blk, lp->latch);
}

static IROperand ivsr_emit_op_to_reg(IRSSAOptCtx *ctx, IROperand op)
{
  if (irop_get_tag(op) == IROP_TAG_VREG && !op.is_lval && irop_get_vreg(op) >= 0)
    return op;
  int32_t vr = ssa_edit_alloc_temp(ctx, -1);
  IROperand dst = irop_make_vreg(vr, IROP_BTYPE_INT32);
  dst.is_unsigned = op.is_unsigned;
  if (op.is_lval && !irop_is_vreg_value(op))
    ssa_edit_append(ctx, TCCIR_OP_LOAD, dst, op, IROP_NONE);
  else
    ssa_edit_append(ctx, TCCIR_OP_ASSIGN, dst, op, IROP_NONE);
  return dst;
}

static int ivsr_transform_loop(IRSSAOptCtx *ctx, const SsaLoop *lp)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;

  SsaIV ivs[SSA_IV_MAX];
  int nivs = ssa_iv_find_counters(ctx, lp, ivs, SSA_IV_MAX);
  if (nivs <= 0)
    return 0;

  SsaDerivedIV divs[SSA_DIV_MAX];
  int ndivs = ssa_iv_find_derived(ctx, lp, ivs, nivs, divs, SSA_DIV_MAX);
  if (ndivs <= 0)
    return 0;

  IvsrDivPlan dplan[SSA_DIV_MAX];
  memset(dplan, 0, sizeof(dplan));
  int active_primaries = 0;

  for (int di = 0; di < ndivs; di++) {
    dplan[di].alu_deref_idx = -1;
    dplan[di].ptr_init_vr = -1;
    dplan[di].ptr_phi_vr = -1;
    dplan[di].ptr_next_vr = -1;
    dplan[di].base_reg_op = IROP_NONE;

    if (divs[di].share_with >= 0) {
      int p = divs[di].share_with;
      if (p < 0 || p >= di || !dplan[p].active)
        continue;
      int rel = divs[di].offset - divs[p].origin;
      if (rel < 0 || rel > 4095)
        continue;
      dplan[di].active = 1;
      if (ivsr_addr_dom_deref(ctx, lp, divs[di].use_idx))
        dplan[p].dom_deref = 1;
      if (rel == 0)
        ivsr_find_alu_deref_split(ctx, divs[di].use_idx, &dplan[di].alu_deref_idx, &dplan[di].alu_deref_side);
      continue;
    }

    const SsaIV *iv = &ivs[divs[di].iv_idx];
    if (iv->has_const_init) {
      int64_t ioff = iv->init_val * (int64_t)divs[di].elem_size +
                     (int64_t)divs[di].origin +
                     (divs[di].use_after_def ? (int64_t)divs[di].stride : 0);
      if (ioff < (int64_t)INT32_MIN + 4096 || ioff > (int64_t)INT32_MAX - 4096)
        continue;
    }
    int rel = divs[di].offset - divs[di].origin;
    if (rel < 0 || rel > 4095)
      continue;

    if (ivsr_base_derefs_pointer(divs[di].base_op) &&
        !ivsr_runs_before_exit(ctx, lp, cfg->instr_to_block[divs[di].use_idx], 1))
      continue;

    dplan[di].active = 1;
    dplan[di].dom_deref = ivsr_addr_dom_deref(ctx, lp, divs[di].use_idx);
    if (rel == 0)
      ivsr_find_alu_deref_split(ctx, divs[di].use_idx, &dplan[di].alu_deref_idx, &dplan[di].alu_deref_side);
    active_primaries++;
  }

  if (active_primaries <= 0)
    return 0;

  /* Decide counter elimination for each IV whose derived addresses were planned. */
  IvsrElimPlan eplan[SSA_IV_MAX];
  memset(eplan, 0, sizeof(eplan));

  for (int ik = 0; ik < nivs; ik++) {
    eplan[ik].best_di = -1;
    eplan[ik].cmp_idx = -1;
    eplan[ik].jif_idx = -1;
    eplan[ik].exit_blk = -1;
    eplan[ik].end_vr = -1;

    int allow[SSA_DIV_MAX * 3];
    int nallow = 0;
    int has_div = 0;
    for (int di = 0; di < ndivs; di++) {
      if (!dplan[di].active || divs[di].iv_idx != ik)
        continue;
      has_div = 1;
      allow[nallow++] = divs[di].use_idx;
      if (divs[di].shl_idx >= 0)
        allow[nallow++] = divs[di].shl_idx;
      if (divs[di].off_idx >= 0)
        allow[nallow++] = divs[di].off_idx;
    }
    if (!has_div)
      continue;
    if (!ssa_iv_counter_eliminable(ctx, lp, &ivs[ik], allow, nallow))
      continue;

    int cmp_idx = -1, jif_idx = -1, exit_cond = -1, tests_step = 0;
    IROperand lim = IROP_NONE;
    if (!ssa_iv_find_exit_cmp(ctx, lp, &ivs[ik], &cmp_idx, &jif_idx, &lim, &exit_cond, &tests_step))
      continue;
    int u_exit = signed_to_unsigned_cond(exit_cond);
    if (u_exit < 0)
      continue;

    int jif_blk = cfg->instr_to_block[jif_idx];
    const IRBasicBlock *jbb = &cfg->blocks[jif_blk];
    int t_idx = (int)tcc_ir_op_dest_imm(ir, &ir->compact_instructions[jif_idx]);
    int s_taken = (t_idx >= 0 && t_idx < cfg->num_instrs) ? cfg->instr_to_block[t_idx] : -1;
    int s_ft = (jbb->num_succs == 2) ? ((jbb->succs[0] == s_taken) ? jbb->succs[1] : jbb->succs[0]) : -1;
    if (s_taken < 0 || s_ft < 0 || lp->in_loop[s_taken] == lp->in_loop[s_ft])
      continue;
    int taken_exits = !lp->in_loop[s_taken];
    int new_jif_cond = taken_exits ? u_exit : invert_condition(u_exit);
    if (new_jif_cond < 0)
      continue;
    int exit_blk = taken_exits ? s_taken : s_ft;

    int lim_is_reg = !irop_is_immediate(lim);
    int best_di = -1;
    int best_cost = INT_MAX;
    int best_shift = 0;

    for (int di = 0; di < ndivs; di++) {
      if (!dplan[di].active || divs[di].share_with >= 0 || divs[di].iv_idx != ik)
        continue;
      int esz = divs[di].elem_size;
      int sh = 0;
      if (lim_is_reg) {
        if (!dplan[di].dom_deref)
          continue;
        if (irop_is_none(divs[di].base_op) || irop_is_immediate(divs[di].base_op))
          continue;
        while (sh <= 20 && (1 << sh) < esz)
          sh++;
        if (sh > 20 || (1 << sh) != esz)
          continue;
      } else {
        int64_t lval = irop_get_imm64_ex(ir, lim);
        int64_t delta = (lval - ivs[ik].init_val) * (int64_t)esz;
        int64_t end_raw = lval * (int64_t)esz + divs[di].origin +
                          (divs[di].use_after_def ? divs[di].stride : 0);
        if (delta < (int64_t)INT32_MIN + 4096 || delta > (int64_t)INT32_MAX - 4096 ||
            end_raw < (int64_t)INT32_MIN + 4096 || end_raw > (int64_t)INT32_MAX - 4096)
          continue;
        if (irop_is_none(divs[di].base_op) || irop_is_immediate(divs[di].base_op)) {
          int64_t b0 = irop_is_none(divs[di].base_op) ? 0 : irop_get_imm64_ex(ir, divs[di].base_op);
          int64_t first = b0 + ivs[ik].init_val * (int64_t)esz + divs[di].origin;
          int64_t last = b0 + lval * (int64_t)esz + divs[di].origin;
          if (((int32_t)first < 0) != ((int32_t)last < 0))
            continue;
        }
      }

      int64_t aoff = ivs[ik].init_val * (int64_t)esz;
      if (aoff < 0)
        aoff = -aoff;
      int cost = (aoff > 0x3fffffff) ? 0x3fffffff : (int)aoff;
      if (irop_get_tag(divs[di].base_op) != IROP_TAG_STACKOFF)
        cost += 0x10000;
      if (cost < best_cost) {
        best_cost = cost;
        best_di = di;
        best_shift = sh;
      }
    }
    if (best_di < 0)
      continue;

    int need_pre_guard = 0, guard_cond = -1;
    if (lim_is_reg && !tests_step) {
      guard_cond = swap_cond_token(exit_cond);
      if (guard_cond < 0)
        continue;
      /* The pre-loop guard skips `lp->header` on zero-trip inputs, so `header`
       * must contain no side effects/loads and define no instruction value read
       * outside the loop. */
      const IRBasicBlock *hbb = &cfg->blocks[lp->header];
      int hdr_clean = 1;
      for (int hk = hbb->start_idx; hk < hbb->end_idx; hk++) {
        if (hk == cmp_idx || hk == jif_idx)
          continue;
        IRQuadCompact *hq = &ir->compact_instructions[hk];
        if (hq->op == TCCIR_OP_NOP)
          continue;
        if (ir_q_hazards(ir, hq, IR_HZ_ALL & ~(IR_HZ_JOIN | IR_HZ_FLAGS_SET)) ||
            hq->op == TCCIR_OP_DIV || hq->op == TCCIR_OP_UDIV ||
            hq->op == TCCIR_OP_IMOD || hq->op == TCCIR_OP_UMOD) {
          hdr_clean = 0;
          break;
        }
        if (irop_config[hq->op].has_dest) {
          IROperand hd = tcc_ir_op_get_dest(ir, hq);
          int32_t hdvr = irop_dest_defines_vreg(hd) ? irop_get_vreg(hd) : -1;
          if (hdvr >= 0 && (TCCIR_DECODE_VREG_TYPE(hdvr) != TCCIR_VREG_TYPE_TEMP ||
                            ivsr_phi_has_out_of_loop_use(ctx, lp, hdvr))) {
            hdr_clean = 0;
            break;
          }
        }
      }
      if (!hdr_clean)
        continue;
      need_pre_guard = 1;
    }

    eplan[ik].active = 1;
    eplan[ik].best_di = best_di;
    eplan[ik].cmp_idx = cmp_idx;
    eplan[ik].jif_idx = jif_idx;
    eplan[ik].lim = lim;
    eplan[ik].exit_cond = exit_cond;
    eplan[ik].new_jif_cond = new_jif_cond;
    eplan[ik].tests_step = tests_step;
    eplan[ik].need_pre_guard = need_pre_guard;
    eplan[ik].guard_cond = guard_cond;
    eplan[ik].exit_blk = exit_blk;
    eplan[ik].lim_shift = best_shift;
  }

  /* A base read through a pointer goes in front of the loop, so a top-tested
   * loop needs its zero-trip guard there. */
  for (int di = 0; di < ndivs; di++) {
    if (dplan[di].active && divs[di].share_with < 0 && ivsr_base_derefs_pointer(divs[di].base_op) &&
        !eplan[divs[di].iv_idx].need_pre_guard &&
        !ivsr_runs_before_exit(ctx, lp, cfg->instr_to_block[divs[di].use_idx], 0))
      return 0;
  }

  /* Collect every tracked instruction index so open_preheader / open_before_term
   * keep them accurate if header==0 or latch tail instructions move. */
  int remap[SSA_DIV_MAX * 4 + SSA_IV_MAX * 3];
  int nremap = 0;
  int div_rbase[SSA_DIV_MAX];
  int iv_rbase[SSA_IV_MAX];

  for (int di = 0; di < ndivs; di++) {
    div_rbase[di] = nremap;
    remap[nremap++] = divs[di].use_idx;
    remap[nremap++] = divs[di].shl_idx;
    remap[nremap++] = divs[di].off_idx;
    remap[nremap++] = dplan[di].alu_deref_idx;
  }
  for (int ik = 0; ik < nivs; ik++) {
    iv_rbase[ik] = nremap;
    remap[nremap++] = ivs[ik].step_instr;
    remap[nremap++] = eplan[ik].cmp_idx;
    remap[nremap++] = eplan[ik].jif_idx;
  }

  const int orig_hdr = lp->header;
  const int orig_latch = lp->latch;

  ssa_edit_begin(ctx);

  int actual_hdr = orig_hdr;
  int open_ph = ssa_edit_open_preheader(ctx, orig_hdr, &actual_hdr, remap, nremap);
  if (open_ph < 0) {
    ssa_edit_abort(ctx);
    return 0;
  }
  int actual_latch = (orig_latch == 0 && actual_hdr != orig_hdr) ? actual_hdr : orig_latch;

  /* Emit top-tested register-limit zero-trip guards first in `open_ph` so
   * pointer/end initializations sit behind any zero-trip exit branch.
   * Stage copies of live-out header PHIs so `open_ph -> exit_blk` repairs
   * dominance via Braun et al. SSA repair after commit. */
  IvsrGuardRepair repairs[32];
  int nrepairs = 0;
  int any_pre_guard = 0;
  for (int ik = 0; ik < nivs; ik++) {
    if (eplan[ik].active && eplan[ik].need_pre_guard)
      any_pre_guard = 1;
  }
  if (any_pre_guard) {
    for (const IRPhiNode *hphi = ctx->ssa->block_phis[orig_hdr]; hphi && nrepairs < 32; hphi = hphi->next) {
      int is_elim = 0;
      for (int ik = 0; ik < nivs; ik++) {
        if (eplan[ik].active && ivs[ik].phi_vr == hphi->dest_vreg)
          is_elim = 1;
      }
      if (is_elim || !ivsr_phi_has_out_of_loop_use(ctx, lp, hphi->dest_vreg))
        continue;
      int32_t cvr = -1, evr = -1;
      if (ssa_edit_stage_hdr_phi_copy(ctx, open_ph, actual_hdr, hphi->dest_vreg, &cvr, &evr)) {
        repairs[nrepairs].phi_vr = hphi->dest_vreg;
        repairs[nrepairs].copy_vr = cvr;
        repairs[nrepairs].entry_vr = evr;
        nrepairs++;
      }
    }
  }
  for (int ik = 0; ik < nivs; ik++) {
    if (!eplan[ik].active || !eplan[ik].need_pre_guard)
      continue;
    int cmp_i = remap[iv_rbase[ik] + 1];
    int jif_i = remap[iv_rbase[ik] + 2];
    IROperand lim_reg = ivsr_emit_op_to_reg(ctx, eplan[ik].lim);
    int guarded = ssa_edit_guard_preheader(
        ctx, open_ph, actual_hdr, orig_hdr,
        TCCIR_OP_CMP, lim_reg,
        irop_make_imm32(-1, (int32_t)ivs[ik].init_val, IROP_BTYPE_INT32),
        ir->compact_instructions[cmp_i].orig_index,
        ir->compact_instructions[cmp_i].line_num,
        eplan[ik].guard_cond, eplan[ik].exit_blk,
        ir->compact_instructions[jif_i].line_num);
    if (guarded < 0) {
      ssa_edit_abort(ctx);
      return 0;
    }
    open_ph = guarded;
    eplan[ik].lim = lim_reg;
  }

  /* 1. Materialize loop-invariant `base_reg_op` in `open_ph` for each primary DIV. */
  for (int di = 0; di < ndivs; di++) {
    if (!dplan[di].active || divs[di].share_with >= 0)
      continue;
    dplan[di].base_reg_op = ivsr_emit_op_to_reg(ctx, divs[di].base_op);
  }

  /* 2. Emit `end_ptr` in `open_ph` from `base_reg_op` BEFORE `ptr_init` so
   * `ptr_init` has a single use (the header PHI) and coalesces with zero copies. */
  for (int ik = 0; ik < nivs; ik++) {
    if (!eplan[ik].active)
      continue;
    int bdi = eplan[ik].best_di;
    IROperand breg = dplan[bdi].base_reg_op;
    int32_t end_vr = ssa_edit_alloc_temp(ctx, -1);
    IROperand end_op = irop_make_vreg(end_vr, IROP_BTYPE_INT32);
    eplan[ik].end_vr = end_vr;
    int32_t bias = divs[bdi].origin + (divs[bdi].use_after_def ? divs[bdi].stride : 0);

    if (!irop_is_immediate(eplan[ik].lim)) {
      IROperand lreg = ivsr_emit_op_to_reg(ctx, eplan[ik].lim);
      IROperand scaled = lreg;
      if (eplan[ik].lim_shift > 0) {
        int32_t svr = ssa_edit_alloc_temp(ctx, -1);
        scaled = irop_make_vreg(svr, IROP_BTYPE_INT32);
        ssa_edit_append(ctx, TCCIR_OP_SHL, scaled, lreg,
                        irop_make_imm32(-1, eplan[ik].lim_shift, IROP_BTYPE_INT32));
      }
      if (bias == 0) {
        ssa_edit_append(ctx, TCCIR_OP_ADD, end_op, breg, scaled);
      } else {
        int32_t mid_vr = ssa_edit_alloc_temp(ctx, -1);
        IROperand mid_op = irop_make_vreg(mid_vr, IROP_BTYPE_INT32);
        ssa_edit_append(ctx, TCCIR_OP_ADD, mid_op, breg, scaled);
        ssa_edit_append(ctx, TCCIR_OP_ADD, end_op, mid_op,
                        irop_make_imm32(-1, bias, IROP_BTYPE_INT32));
      }
    } else {
      int64_t lval = irop_get_imm64_ex(ir, eplan[ik].lim);
      int32_t end_raw = (int32_t)(lval * (int64_t)divs[bdi].elem_size + bias);
      if (end_raw == 0) {
        ssa_edit_append(ctx, TCCIR_OP_ASSIGN, end_op, breg, IROP_NONE);
      } else {
        ssa_edit_append(ctx, TCCIR_OP_ADD, end_op, breg,
                        irop_make_imm32(-1, end_raw, IROP_BTYPE_INT32));
      }
    }
  }

  /* 3. Emit `ptr_init` LAST in `open_ph` so `breg` dies here and `ptr_init`
   * flows solely into `ptr_phi` at `actual_hdr`. */
  for (int di = 0; di < ndivs; di++) {
    if (!dplan[di].active || divs[di].share_with >= 0)
      continue;
    const SsaIV *iv = &ivs[divs[di].iv_idx];
    IROperand breg = dplan[di].base_reg_op;
    int32_t init_vr = ssa_edit_alloc_temp(ctx, -1);
    IROperand init_op = irop_make_vreg(init_vr, IROP_BTYPE_INT32);
    dplan[di].ptr_init_vr = init_vr;

    if (iv->has_const_init) {
      int32_t ioff = (int32_t)(iv->init_val * (int64_t)divs[di].elem_size +
                               divs[di].origin +
                               (divs[di].use_after_def ? divs[di].stride : 0));
      if (ioff == 0) {
        ssa_edit_append(ctx, TCCIR_OP_ASSIGN, init_op, breg, IROP_NONE);
      } else {
        ssa_edit_append(ctx, TCCIR_OP_ADD, init_op, breg,
                        irop_make_imm32(-1, ioff, IROP_BTYPE_INT32));
      }
    } else {
      IROperand ireg = ivsr_emit_op_to_reg(ctx, iv->init_op);
      IROperand scaled = ireg;
      int esz = divs[di].elem_size;
      if (esz > 1) {
        int32_t svr = ssa_edit_alloc_temp(ctx, -1);
        scaled = irop_make_vreg(svr, IROP_BTYPE_INT32);
        int sh = 0;
        while (sh <= 20 && (1 << sh) < esz)
          sh++;
        if (sh <= 20 && (1 << sh) == esz)
          ssa_edit_append(ctx, TCCIR_OP_SHL, scaled, ireg,
                          irop_make_imm32(-1, sh, IROP_BTYPE_INT32));
        else
          ssa_edit_append(ctx, TCCIR_OP_MUL, scaled, ireg,
                          irop_make_imm32(-1, esz, IROP_BTYPE_INT32));
      }
      int extra = divs[di].origin + (divs[di].use_after_def ? divs[di].stride : 0);
      if (extra == 0) {
        ssa_edit_append(ctx, TCCIR_OP_ADD, init_op, breg, scaled);
      } else {
        int32_t mid_vr = ssa_edit_alloc_temp(ctx, -1);
        IROperand mid_op = irop_make_vreg(mid_vr, IROP_BTYPE_INT32);
        ssa_edit_append(ctx, TCCIR_OP_ADD, mid_op, breg, scaled);
        ssa_edit_append(ctx, TCCIR_OP_ADD, init_op, mid_op,
                        irop_make_imm32(-1, extra, IROP_BTYPE_INT32));
      }
    }
  }

  ssa_edit_jump(ctx, actual_hdr);

  /* Open latch step block right before `actual_latch`'s terminator / exit test. */
  int latch_tail = -1, latch_back_pred = -1;
  int ins_blk = ssa_edit_open_before_term(ctx, actual_latch, &latch_tail,
                                          &latch_back_pred, actual_hdr,
                                          remap, nremap);
  if (ins_blk < 0) {
    ssa_edit_abort(ctx);
    return 0;
  }

  for (int di = 0; di < ndivs; di++) {
    if (!dplan[di].active || divs[di].share_with >= 0)
      continue;
    int32_t phi_vr = ssa_edit_alloc_temp(ctx, -1);
    int32_t next_vr = ssa_edit_alloc_temp(ctx, -1);
    dplan[di].ptr_phi_vr = phi_vr;
    dplan[di].ptr_next_vr = next_vr;
    ssa_edit_append(ctx, TCCIR_OP_ADD,
                    irop_make_vreg(next_vr, IROP_BTYPE_INT32),
                    irop_make_vreg(phi_vr, IROP_BTYPE_INT32),
                    irop_make_imm32(-1, divs[di].stride, IROP_BTYPE_INT32));
  }
  ssa_edit_jump(ctx, latch_tail);

  /* Wire pointer PHIs into `actual_hdr` and drop eliminated counter PHIs. */
  for (int di = 0; di < ndivs; di++) {
    if (!dplan[di].active || divs[di].share_with >= 0)
      continue;
    ssa_edit_add_phi2(ctx, actual_hdr, dplan[di].ptr_phi_vr, IROP_BTYPE_INT32, 0,
                      open_ph, dplan[di].ptr_init_vr,
                      latch_back_pred, dplan[di].ptr_next_vr);
  }
  for (int ik = 0; ik < nivs; ik++) {
    if (eplan[ik].active)
      ssa_edit_remove_phi(ctx, actual_hdr, ivs[ik].phi_vr);
  }

  /* Perform in-place derived-IV and exit-compare rewrites using final remapped indices. */
  int changes = 0;
  for (int di = 0; di < ndivs; di++) {
    if (!dplan[di].active)
      continue;
    int p = (divs[di].share_with >= 0) ? divs[di].share_with : di;
    int rel = divs[di].offset - divs[p].origin;
    IROperand ptr_op = irop_make_vreg(dplan[p].ptr_phi_vr, IROP_BTYPE_INT32);

    int use_i = remap[div_rbase[di] + 0];
    int shl_i = remap[div_rbase[di] + 1];
    int off_i = remap[div_rbase[di] + 2];
    int alu_i = remap[div_rbase[di] + 3];

    IRQuadCompact *uq = &ir->compact_instructions[use_i];
    if (uq->op == TCCIR_OP_LOAD_INDEXED || uq->op == TCCIR_OP_STORE_INDEXED) {
      ivsr_rewrite_indexed(ir, uq, ptr_op, rel);
    } else if (rel != 0) {
      uq->op = TCCIR_OP_ADD;
      tcc_ir_op_set_src1(ir, uq, ptr_op);
      tcc_ir_op_set_src2(ir, uq, irop_make_imm32(-1, rel, IROP_BTYPE_INT32));
    } else if (alu_i >= 0) {
      IRQuadCompact *kq = &ir->compact_instructions[alu_i];
      IROperand deref = tcc_ir_op_get_src1_or_2(ir, kq, dplan[di].alu_deref_side);
      int32_t val_vr = ssa_edit_alloc_temp(ctx, -1);
      IROperand val_op = irop_make_vreg(val_vr, IROP_BTYPE_INT32);
      val_op.is_unsigned = deref.is_unsigned;
      IROperand ptr_lval = ptr_op;
      ptr_lval.is_lval = 1;
      ptr_lval.btype = IROP_BTYPE_INT32;
      ptr_lval.is_unsigned = deref.is_unsigned;
      irop_carry_access_marks(&ptr_lval, deref);
      uq->op = TCCIR_OP_LOAD;
      tcc_ir_op_set_dest(ir, uq, val_op);
      tcc_ir_op_set_src1(ir, uq, ptr_lval);
      tcc_ir_op_set_src2(ir, uq, IROP_NONE);
      if (dplan[di].alu_deref_side)
        tcc_ir_op_set_src2(ir, kq, val_op);
      else
        tcc_ir_op_set_src1(ir, kq, val_op);
    } else {
      uq->op = TCCIR_OP_ASSIGN;
      tcc_ir_op_set_src1(ir, uq, ptr_op);
      tcc_ir_op_set_src2(ir, uq, IROP_NONE);
    }

    if (shl_i >= 0)
      ir->compact_instructions[shl_i].op = TCCIR_OP_NOP;
    if (off_i >= 0) {
      int oop = ir->compact_instructions[off_i].op;
      if (oop == TCCIR_OP_ADD || oop == TCCIR_OP_SUB)
        ir->compact_instructions[off_i].op = TCCIR_OP_NOP;
    }
    changes++;
  }

  for (int ik = 0; ik < nivs; ik++) {
    if (!eplan[ik].active)
      continue;
    int step_i = remap[iv_rbase[ik] + 0];
    int cmp_i = remap[iv_rbase[ik] + 1];
    int jif_i = remap[iv_rbase[ik] + 2];
    int bdi = eplan[ik].best_di;
    int32_t tested_vr = eplan[ik].tests_step ? dplan[bdi].ptr_next_vr : dplan[bdi].ptr_phi_vr;

    IRQuadCompact *cq = &ir->compact_instructions[cmp_i];
    tcc_ir_op_set_src1(ir, cq, irop_make_vreg(tested_vr, IROP_BTYPE_INT32));
    tcc_ir_op_set_src2(ir, cq, irop_make_vreg(eplan[ik].end_vr, IROP_BTYPE_INT32));

    IRQuadCompact *jq = &ir->compact_instructions[jif_i];
    tcc_ir_op_set_src1(ir, jq, irop_make_imm32(-1, eplan[ik].new_jif_cond, IROP_BTYPE_INT32));

    if (step_i >= 0)
      ir->compact_instructions[step_i].op = TCCIR_OP_NOP;
    changes++;
  }

  ssa_edit_commit(ctx);
  if (nrepairs > 0) {
    for (int k = nrepairs - 1; k >= 0; k--) {
      int32_t pair[2] = { repairs[k].phi_vr, repairs[k].copy_vr };
      ssa_edit_repair(ctx, pair, 2);
    }
    tcc_ir_ssa_opt_rebuild(ctx);
    for (int k = 0; k < nrepairs; k++) {
      int32_t cvr = repairs[k].copy_vr;
      int32_t evr = repairs[k].entry_vr;
      IRSSAVregInfo *cvi = ssa_opt_vinfo(ctx, cvr);
      if (!cvi || ssa_opt_def_total(cvi) != 1 || cvi->def_instr < 0)
        continue;
      int didx = cvi->def_instr;
      ssa_opt_replace_all_uses(ctx, cvr, evr);
      if (cvi->use_count == 0)
        ssa_opt_nop_instr(ctx, didx);
    }
    ssa_opt_phi_simplify(ctx);
    tcc_ir_ssa_opt_rebuild(ctx);
  }
  if (ssa_opt_dce_light(ctx) > 0)
    tcc_ir_ssa_opt_rebuild(ctx);
  return changes;
}

int ssa_opt_iv_strength(IRSSAOptCtx *ctx)
{
  if (!ctx || !ctx->ir || !ctx->cfg || !ctx->ssa)
    return 0;
  if (ctx->ir->func_has_asm_goto || !ssa_opt_cfg_has_loop(ctx->cfg))
    return 0;

  int total_changes = 0;
  /* Track already-visited header leader orig_index / first instr so outer loops
   * still get visited after an inner loop transforms, without revisiting the
   * same reduced loop indefinitely. */
  int visited_phi_vrs[SSA_IVSR_MAX_ROUNDS * 4];
  int nvisited = 0;

  for (int round = 0; round < SSA_IVSR_MAX_ROUNDS; round++) {
    SsaLoop *loops = NULL;
    int nloops = ssa_iv_collect_loops(ctx, &loops);
    if (nloops <= 0)
      break;

    int round_ch = 0;
    for (int li = 0; li < nloops; li++) {
      /* Skip a loop whose header already holds a pointer PHI we created. */
      int already = 0;
      for (IRPhiNode *phi = ctx->ssa->block_phis[loops[li].header]; phi && !already; phi = phi->next) {
        for (int v = 0; v < nvisited; v++) {
          if (phi->dest_vreg == visited_phi_vrs[v]) {
            already = 1;
            break;
          }
        }
      }
      if (already)
        continue;

      int before_next = TCCIR_DECODE_VREG_TYPE(ctx->ssa->next_ssa_vreg) == TCCIR_VREG_TYPE_TEMP
                            ? TCCIR_DECODE_VREG_POSITION(ctx->ssa->next_ssa_vreg)
                            : ctx->ssa->next_ssa_vreg;
      round_ch = ivsr_transform_loop(ctx, &loops[li]);
      if (round_ch > 0) {
        /* Record any newly created header PHIs (>= before_next) so we do not
         * revisit this loop on the next round. */
        for (int b = 0; b < ctx->cfg->num_blocks && nvisited < SSA_IVSR_MAX_ROUNDS * 4; b++) {
          for (IRPhiNode *phi = ctx->ssa->block_phis[b]; phi && nvisited < SSA_IVSR_MAX_ROUNDS * 4; phi = phi->next) {
            if (phi->dest_vreg >= 0 &&
                TCCIR_DECODE_VREG_TYPE(phi->dest_vreg) == TCCIR_VREG_TYPE_TEMP &&
                TCCIR_DECODE_VREG_POSITION(phi->dest_vreg) >= before_next) {
              visited_phi_vrs[nvisited++] = phi->dest_vreg;
            }
          }
        }
        total_changes += round_ch;
        break;
      }
    }
    ssa_iv_free_loops(loops, nloops);
    if (!round_ch)
      break;
  }

  return total_changes;
}
