/*
 *  TCC IR - SSA Loop-Invariant Code Motion (ssa:licm)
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
#include "ir.h"
#include "licm.h"
#include "opt_alias.h"
#include "opt_loop_utils.h"
#include "opt_range.h"
#include "opt_utils.h"
#include "ssa_opt.h"
#include <string.h>

TCC_DBG_ENV_FLAG(licm_yf_stats, "TCC_YF_STATS")

#define SSA_LICM_MAX_ROUNDS 16
#define GLH_MAX_PER_LOOP 2
#define GLH_MAX_WRITTEN 8
#define FPH_MAX_PER_LOOP 4
#define FPH_MAX_OCC 32
#define FPH_YF_ARGS 16
#define LICM_MAX_ADDR_TEMPS 4
#define LICM_MAX_MEM_PARAMS 16

typedef struct SsaLicmVregSet
{
  uint8_t *bits;
  int stride;
} SsaLicmVregSet;

typedef struct SsaNaturalLoop
{
  int header;
  int nblocks;
  int *blocks;      /* loop blocks in dominator-tree pre-order from header */
  uint8_t *in_loop; /* [cfg->num_blocks] membership mask */
} SsaNaturalLoop;

typedef struct SsaLoopBudget
{
  int header;
  int max_hoist;
  int compute_used;
  int glh_used;
  int fph_used;
  int yf_loads; /* loads through a pointer hoisted with -fyasc-facts at hand */
  uint8_t has_guard;
} SsaLoopBudget;

static int slicm_max_vreg_pos(const TCCIRState *ir)
{
  int max = ir->next_local_variable;
  if (ir->next_temporary_variable > max)
    max = ir->next_temporary_variable;
  if (ir->next_parameter > max)
    max = ir->next_parameter;
  return max;
}

static int slicm_vset_key(int32_t vr, int stride)
{
  if (vr < 0)
    return -1;
  int t = TCCIR_DECODE_VREG_TYPE(vr), p = TCCIR_DECODE_VREG_POSITION(vr);
  if (t < 0 || t > 3 || vr != TCCIR_ENCODE_VREG(t, p) || p >= stride)
    return -1;
  return t * stride + p;
}

static void slicm_build_vreg_facts(TCCIRState *ir, SsaLicmVregSet *addr_taken, uint16_t **out_def_totals)
{
  int stride = slicm_max_vreg_pos(ir) + 1;
  size_t sz = (size_t)4 * (size_t)stride + 1;
  addr_taken->stride = stride;
  addr_taken->bits = tcc_mallocz(sz);
  uint16_t *totals = tcc_mallocz(sizeof(uint16_t) * sz);

  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    if (irop_config[q->op].has_dest) {
      IROperand d = tcc_ir_op_get_dest(ir, q);
      if (irop_dest_defines_vreg(d)) {
        int dk = slicm_vset_key(irop_get_vreg(d), stride);
        if (dk >= 0 && totals[dk] < 0xFFFFu)
          totals[dk]++;
      }
    }
    int n_sides = tcc_ir_op_is_mac(q->op) ? 3 : 2;
    for (int s = 0; s < n_sides; s++) {
      if (s == 0 && !irop_config[q->op].has_src1)
        continue;
      if (s == 1 && !irop_config[q->op].has_src2)
        continue;
      IROperand op = (s == 2) ? tcc_ir_op_get_accum(ir, q) : tcc_ir_op_get_src1_or_2(ir, q, s != 0);
      if (irop_get_tag(op) == IROP_TAG_STACKOFF && !op.is_lval) {
        int k = slicm_vset_key(irop_get_vreg(op), stride);
        if (k >= 0)
          addr_taken->bits[k] = 1;
      }
    }
  }
  *out_def_totals = totals;
}

static int slicm_is_addr_taken(TCCIRState *ir, const SsaLicmVregSet *addr_taken, int32_t vr)
{
  if (vr < 0)
    return 0;
  if (tcc_ir_vreg_flag_addrtaken_get(ir, vr))
    return 1;
  IRLiveInterval *li = tcc_ir_try_get_live_interval(ir, vr);
  if (li && li->addrtaken)
    return 1;
  int k = slicm_vset_key(vr, addr_taken->stride);
  return (k >= 0) ? addr_taken->bits[k] : 1;
}

static int slicm_is_volatile_vreg(TCCIRState *ir, int32_t vr)
{
  IRLiveInterval *li = tcc_ir_try_get_live_interval(ir, vr);
  return li && li->is_volatile;
}

static int32_t slicm_alloc_typed_temp(IRSSAOptCtx *ctx, int bt)
{
  int32_t vr = ssa_edit_alloc_temp(ctx, -1);
  if (vr >= 0) {
    IRLiveInterval *li = tcc_ir_try_get_live_interval(ctx->ir, vr);
    if (li) {
      li->is_llong = (bt == IROP_BTYPE_INT64);
      li->is_float = (bt == IROP_BTYPE_FLOAT32 || bt == IROP_BTYPE_FLOAT64);
      li->is_double = (bt == IROP_BTYPE_FLOAT64);
    }
  }
  return vr;
}

static void slicm_rewrite_src(IRSSAOptCtx *ctx, int idx, int side, IROperand nv)
{
  TCCIRState *ir = ctx->ir;
  IRQuadCompact *q = &ir->compact_instructions[idx];
  IROperand old_op = side ? tcc_ir_op_get_src2(ir, q) : tcc_ir_op_get_src1(ir, q);
  if (!irop_is_none(old_op) && irop_has_vreg(old_op) && !irop_is_immediate(old_op)) {
    int32_t ovr = irop_get_vreg(old_op);
    int32_t other_vr = -1;
    if (side == 0 && irop_config[q->op].has_src2) {
      IROperand o2 = tcc_ir_op_get_src2(ir, q);
      if (irop_has_vreg(o2) && !irop_is_immediate(o2))
        other_vr = irop_get_vreg(o2);
    } else if (side == 1 && irop_config[q->op].has_src1) {
      IROperand o1 = tcc_ir_op_get_src1(ir, q);
      if (irop_has_vreg(o1) && !irop_is_immediate(o1))
        other_vr = irop_get_vreg(o1);
    }
    if (ovr != other_vr) {
      IRSSAVregInfo *ovi = ssa_opt_vinfo(ctx, ovr);
      if (ovi)
        ssa_opt_remove_use_instr(ovi, idx);
    }
  }
  if (q->op == TCCIR_OP_LOAD && side == 0)
    q->op = TCCIR_OP_ASSIGN;
  if (side == 0)
    tcc_ir_set_src1(ir, idx, nv);
  else
    tcc_ir_set_src2(ir, idx, nv);
  IRSSAVregInfo *nvi = ssa_opt_vinfo(ctx, irop_get_vreg(nv));
  if (nvi)
    ssa_opt_add_use_instr(nvi, idx);
}

static int slicm_q_defines_addressed_var(TCCIRState *ir, const SsaLicmVregSet *addr_taken, const IRQuadCompact *q)
{
  if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest)
    return 0;
  IROperand d = tcc_ir_op_get_dest(ir, (IRQuadCompact *)q);
  if (!irop_dest_defines_vreg(d))
    return 0;
  int32_t vr = irop_get_vreg(d);
  return vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_VAR && slicm_is_addr_taken(ir, addr_taken, vr);
}

static int slicm_q_may_clobber_memory(TCCIRState *ir, IRQuadCompact *q, const SsaLicmVregSet *addr_taken)
{
  if (q->op == TCCIR_OP_NOP)
    return 0;
  if (ir_op_has(q->op, IR_HZ_CALL)) {
    Sym *callee = tcc_ir_op_src1_sym(ir, q);
    if (!callee || tcc_ir_get_func_purity(ir, callee) < TCC_FUNC_PURITY_CONST)
      return 1;
    if (irop_config[q->op].has_dest && tcc_ir_op_dest_is_lval(ir, q))
      return 1;
  }
  if (ir_q_hazards_except(ir, q,
                          IR_HZ_ALL & ~(IR_HZ_MEM_READ | IR_HZ_SRC_LVAL | IR_HZ_FLAGS_SET | IR_HZ_FLAGS_READ |
                                        IR_HZ_CALL | IR_HZ_CALL_PARAM | IR_HZ_CALL_SEQ | IR_HZ_UPDATES_SRC |
                                        IR_HZ_HINT | IR_HZ_BRANCH | IR_HZ_RETURN | IR_HZ_TRAP | IR_HZ_JOIN |
                                        IR_HZ_JOIN_END),
                          (IROpSet){0}) != 0)
    return 1;
  if (slicm_q_defines_addressed_var(ir, addr_taken, q))
    return 1;
  return 0;
}

static int slicm_is_plain_reg(IROperand o)
{
  return irop_get_tag(o) == IROP_TAG_VREG && irop_get_vreg(o) >= 0 && !o.is_lval && !irop_is_local(o) &&
         !irop_is_llocal(o) && !irop_is_sym(o) && !o.is_complex;
}

static int slicm_is_value_consumer(int op)
{
  switch (op) {
  case TCCIR_OP_LOAD_INDEXED:
  case TCCIR_OP_LOAD_POSTINC:
  case TCCIR_OP_STORE:
  case TCCIR_OP_STORE_INDEXED:
  case TCCIR_OP_STORE_POSTINC:
  case TCCIR_OP_LEA:
  case TCCIR_OP_VLA_ALLOC:
  case TCCIR_OP_BLOCK_COPY:
    return 0;
  default:
    return 1;
  }
}

static int slicm_x86_var_read(TCCIRState *ir, const SsaLicmVregSet *addr_taken, IRQuadCompact *q)
{
#ifdef TCC_TARGET_X86_64
  if (q->op != TCCIR_OP_LOAD)
    return 0;
  IROperand s = tcc_ir_op_get_src1(ir, q);
  int32_t vr = irop_get_vreg(s);
  if (vr < 0 || !irop_is_local(s) || irop_is_llocal(s) ||
      TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_VAR ||
      tcc_ir_access_is_volatile(ir, s) || slicm_is_addr_taken(ir, addr_taken, vr))
    return 0;
  IRLiveInterval *li = tcc_ir_try_get_live_interval(ir, vr);
  return li && !li->is_llong && !li->is_float && !li->is_complex && !li->is_volatile;
#else
  (void)ir, (void)addr_taken, (void)q;
  return 0;
#endif
}

/* Fault-free, side-effect-free register computations. */
static int slicm_q_is_speculatable_compute(TCCIRState *ir, const SsaLicmVregSet *addr_taken, IRQuadCompact *q)
{
  switch (q->op) {
  case TCCIR_OP_ADD:
  case TCCIR_OP_SUB:
  case TCCIR_OP_MUL:
  case TCCIR_OP_MLA:
  case TCCIR_OP_AND:
  case TCCIR_OP_OR:
  case TCCIR_OP_XOR:
  case TCCIR_OP_SHL:
  case TCCIR_OP_SHR:
  case TCCIR_OP_SAR:
  case TCCIR_OP_ROR:
  case TCCIR_OP_UBFX:
  case TCCIR_OP_SBFX:
  case TCCIR_OP_BFI:
  case TCCIR_OP_CLZ:
  case TCCIR_OP_ASSIGN:
  case TCCIR_OP_LEA:
    return 1;
  case TCCIR_OP_STORE: {
    IROperand d = tcc_ir_op_get_dest(ir, q);
    return irop_dest_defines_vreg(d) && !irop_is_sym(d);
  }
#ifdef TCC_TARGET_X86_64
  case TCCIR_OP_ZEXT:
    return 1;
#endif
  case TCCIR_OP_LOAD:
    if (slicm_is_plain_reg(tcc_ir_op_get_dest(ir, q)) &&
        slicm_is_plain_reg(tcc_ir_op_get_src1(ir, q)))
      return 1;
    return slicm_x86_var_read(ir, addr_taken, q);
  default:
    return 0;
  }
}

static int slicm_op_is_trapping_div(int op)
{
  return op == TCCIR_OP_DIV || op == TCCIR_OP_UDIV ||
         op == TCCIR_OP_IMOD || op == TCCIR_OP_UMOD || op == TCCIR_OP_PDIV;
}

static int slicm_div_cannot_trap(TCCIRState *ir, IRQuadCompact *q)
{
  IROperand s2 = tcc_ir_op_get_src2(ir, q);
  if (!irop_is_immediate(s2) || s2.is_lval || irop_is_sym(s2))
    return 0;
  int64_t v = irop_get_imm64_ex(ir, s2);
  if (v == 0)
    return 0;
  if ((q->op == TCCIR_OP_DIV || q->op == TCCIR_OP_IMOD || q->op == TCCIR_OP_PDIV) && v == -1)
    return 0;
  return 1;
}

static int slicm_q_may_not_return(TCCIRState *ir, IRQuadCompact *q)
{
  if (q->op == TCCIR_OP_NOP)
    return 0;
  if (ir_op_has(q->op, IR_HZ_CALL)) {
    Sym *callee = tcc_ir_op_src1_sym(ir, q);
    return !callee || tcc_ir_get_func_purity(ir, callee) < TCC_FUNC_PURITY_CONST;
  }
  return ir_op_has(q->op, IR_HZ_ASM | IR_HZ_NONLOCAL | IR_HZ_TRAP);
}

static int slicm_has_may_not_return_before(TCCIRState *ir, IRCFG *cfg,
                                           const SsaNaturalLoop *lp, int cb, int before_idx)
{
  for (int i = cfg->blocks[cb].start_idx; i < before_idx; i++) {
    if (slicm_q_may_not_return(ir, &ir->compact_instructions[i]))
      return 1;
  }
  if (cb == lp->header)
    return 0;

  const int nb = cfg->num_blocks;
  uint8_t *vis = tcc_mallocz((size_t)nb);
  int *wl = tcc_malloc(sizeof(int) * (size_t)nb);
  int sp = 0, bad = 0;
  vis[cb] = 1;
  wl[sp++] = cb;

  while (sp > 0 && !bad) {
    int u = wl[--sp];
    if (u == lp->header)
      continue;
    const IRBasicBlock *ub = &cfg->blocks[u];
    for (int pi = 0; pi < ub->num_preds && !bad; pi++) {
      int p = ub->preds[pi];
      if (p < 0 || p >= nb || !lp->in_loop[p] || vis[p])
        continue;
      vis[p] = 1;
      for (int ii = cfg->blocks[p].start_idx; ii < cfg->blocks[p].end_idx; ii++) {
        if (slicm_q_may_not_return(ir, &ir->compact_instructions[ii])) {
          bad = 1;
          break;
        }
      }
      if (!bad && p != lp->header)
        wl[sp++] = p;
    }
  }

  tcc_free(wl);
  tcc_free(vis);
  return bad;
}

static int slicm_var_written_in_loop(TCCIRState *ir, IRCFG *cfg, const SsaNaturalLoop *lp, int32_t vr)
{
  for (int lb = 0; lb < lp->nblocks; lb++) {
    const IRBasicBlock *bb = &cfg->blocks[lp->blocks[lb]];
    for (int ii = bb->start_idx; ii < bb->end_idx; ii++) {
      IRQuadCompact *q = &ir->compact_instructions[ii];
      if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest)
        continue;
      IROperand d = tcc_ir_op_get_dest(ir, q);
      if (irop_get_vreg(d) == vr && irop_dest_defines_vreg(d))
        return 1;
    }
  }
  return 0;
}

/* ============================================================================
 * Load Class 2A: Non-faulting Global Value Loads (GLH)
 * ============================================================================ */

typedef struct SsaGLHCand
{
  Sym *sym;
  int64_t addend;
  int btype;
  int is_unsigned;
  IROperand src_op;
  int32_t tmp;
} SsaGLHCand;

typedef struct SsaGLHOcc
{
  int idx;
  uint8_t side;
  uint8_t cand_id;
} SsaGLHOcc;

typedef struct SsaGLHWrites
{
  Sym *syms[GLH_MAX_WRITTEN];
  int n;
  int unknown;
} SsaGLHWrites;

static int slicm_operand_is_global_value(IROperand op)
{
  return op.is_lval && irop_is_sym(op) && !irop_is_llocal(op) && !irop_is_local(op) &&
         irop_get_btype(op) != IROP_BTYPE_STRUCT && !irop_is_ldouble(op) && !op.is_complex;
}

static int slicm_dest_is_local_slot(IROperand d)
{
  if (irop_is_sym(d))
    return 0;
  if (irop_dest_defines_vreg(d))
    return 1;
  int32_t vr = irop_get_vreg(d);
  if (vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_VAR && !d.is_lval)
    return 1;
  if (irop_get_tag(d) == IROP_TAG_STACKOFF && irop_is_local(d) && !irop_is_llocal(d))
    return 1;
  return 0;
}

static int slicm_is_counter_var(TCCIRState *ir, const SsaLicmVregSet *addr_taken, int32_t vr)
{
  if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_VAR)
    return 0;
  if (slicm_is_addr_taken(ir, addr_taken, vr) || slicm_is_volatile_vreg(ir, vr))
    return 0;
  int defs = 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest)
      continue;
    IROperand d = tcc_ir_op_get_dest(ir, q);
    if (irop_get_vreg(d) != vr || !irop_dest_defines_vreg(d))
      continue;
    defs++;
    if (q->op == TCCIR_OP_ASSIGN || q->op == TCCIR_OP_STORE) {
      IROperand s1 = tcc_ir_op_get_src1(ir, q);
      if (!irop_is_immediate(s1) || s1.is_lval || irop_is_sym(s1))
        return 0;
    } else if (q->op == TCCIR_OP_ADD || q->op == TCCIR_OP_SUB) {
      IROperand s1 = tcc_ir_op_get_src1(ir, q);
      IROperand s2 = tcc_ir_op_get_src2(ir, q);
      if (irop_get_vreg(s1) != vr || !irop_dest_defines_vreg(s1) ||
          !irop_is_immediate(s2) || s2.is_lval || irop_is_sym(s2))
        return 0;
    } else {
      return 0;
    }
  }
  return defs > 0;
}

static int slicm_is_disp(IRSSAOptCtx *ctx, const SsaLicmVregSet *addr_taken, IROperand op, int depth, int32_t seen_phi)
{
  TCCIRState *ir = ctx->ir;
  if (irop_is_immediate(op) && !op.is_lval && !irop_is_sym(op))
    return 1;
  if (depth <= 0)
    return 0;
  if (irop_dest_defines_vreg(op) && slicm_is_counter_var(ir, addr_taken, irop_get_vreg(op)))
    return 1;
  if (irop_get_tag(op) != IROP_TAG_VREG || irop_is_local(op))
    return 0;
  if (op.is_lval) {
    int bt = irop_get_btype(op);
    return bt == IROP_BTYPE_INT8 || bt == IROP_BTYPE_INT16;
  }
  int32_t vr = irop_get_vreg(op);
  if (vr < 0)
    return 0;
  if (vr == seen_phi)
    return 1; /* induction step references the counter phi itself */
  if (TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi || ssa_opt_def_total(vi) != 1)
    return 0;
  if (vi->def_phi_block >= 0) {
    if (seen_phi >= 0)
      return 0;
    for (const IRPhiNode *phi = ctx->ssa->block_phis[vi->def_phi_block]; phi; phi = phi->next) {
      if (phi->dest_vreg != vr)
        continue;
      if (phi->num_operands <= 0 || phi->num_operands > 4)
        return 0;
      for (int k = 0; k < phi->num_operands; k++) {
        IROperand pop = irop_make_vreg(phi->operands[k].vreg, phi->btype);
        if (!slicm_is_disp(ctx, addr_taken, pop, depth - 1, vr))
          return 0;
      }
      return 1;
    }
    return 0;
  }
  if (vi->def_instr < 0)
    return 0;
  IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
  IROperand s1 = tcc_ir_op_get_src1(ir, dq);
  switch (dq->op) {
  case TCCIR_OP_ASSIGN:
    return slicm_is_disp(ctx, addr_taken, s1, depth - 1, seen_phi);
  case TCCIR_OP_LOAD: {
    int bt = irop_get_btype(s1);
    return bt == IROP_BTYPE_INT8 || bt == IROP_BTYPE_INT16;
  }
  case TCCIR_OP_AND: {
    IROperand s2 = tcc_ir_op_get_src2(ir, dq);
    if (irop_is_immediate(s2) && !s2.is_lval && !irop_is_sym(s2) && (uint32_t)irop_get_imm32(s2) <= 0xFFFFu)
      return 1;
    if (irop_is_immediate(s1) && !s1.is_lval && !irop_is_sym(s1) && (uint32_t)irop_get_imm32(s1) <= 0xFFFFu)
      return 1;
    return slicm_is_disp(ctx, addr_taken, s1, depth - 1, seen_phi) &&
           slicm_is_disp(ctx, addr_taken, s2, depth - 1, seen_phi);
  }
  case TCCIR_OP_SHR: {
    IROperand s2 = tcc_ir_op_get_src2(ir, dq);
    if (irop_is_immediate(s2) && !s2.is_lval && !irop_is_sym(s2) && (uint32_t)irop_get_imm32(s2) >= 16u)
      return 1;
    return slicm_is_disp(ctx, addr_taken, s1, depth - 1, seen_phi) &&
           slicm_is_disp(ctx, addr_taken, s2, depth - 1, seen_phi);
  }
  case TCCIR_OP_ADD:
  case TCCIR_OP_SUB:
  case TCCIR_OP_MUL:
  case TCCIR_OP_DIV:
  case TCCIR_OP_UDIV:
  case TCCIR_OP_IMOD:
  case TCCIR_OP_UMOD:
  case TCCIR_OP_SHL:
  case TCCIR_OP_SAR:
  case TCCIR_OP_OR:
  case TCCIR_OP_XOR:
    return slicm_is_disp(ctx, addr_taken, s1, depth - 1, seen_phi) &&
           slicm_is_disp(ctx, addr_taken, tcc_ir_op_get_src2(ir, dq), depth - 1, seen_phi);
  default:
    return 0;
  }
}

static Sym *slicm_addr_confined_sym(IRSSAOptCtx *ctx, const SsaLicmVregSet *addr_taken,
                                    IROperand addr, int saw_var, int depth)
{
  TCCIRState *ir = ctx->ir;
  if (irop_get_tag(addr) == IROP_TAG_SYMREF && !addr.is_lval && !irop_is_local(addr)) {
    if (!saw_var)
      return NULL;
    IRPoolSymref *sr = irop_get_symref_ex(ir, addr);
    if (!sr || !sr->sym || sr->sym->a.weak || (sr->sym->type.t & VT_VOLATILE))
      return NULL;
    return sr->sym;
  }
  if (depth <= 0)
    return NULL;
  int32_t vr = irop_get_vreg(addr);
  if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return NULL;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
    return NULL;
  IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
  if (dq->op != TCCIR_OP_ASSIGN && dq->op != TCCIR_OP_ADD && dq->op != TCCIR_OP_SUB)
    return NULL;
  IROperand s1 = tcc_ir_op_get_src1(ir, dq);
  if (s1.is_lval)
    return NULL;
  if (dq->op == TCCIR_OP_ASSIGN)
    return slicm_addr_confined_sym(ctx, addr_taken, s1, saw_var, depth - 1);
  IROperand s2 = tcc_ir_op_get_src2(ir, dq);
  if (s2.is_lval)
    return NULL;
  if (irop_get_tag(s1) == IROP_TAG_SYMREF && !s1.is_lval) {
    if (!slicm_is_disp(ctx, addr_taken, s2, 4, -1))
      return NULL;
    return slicm_addr_confined_sym(ctx, addr_taken, s1, saw_var || !irop_is_immediate(s2), depth - 1);
  }
  if (dq->op == TCCIR_OP_ADD && irop_get_tag(s2) == IROP_TAG_SYMREF && !s2.is_lval) {
    if (!slicm_is_disp(ctx, addr_taken, s1, 4, -1))
      return NULL;
    return slicm_addr_confined_sym(ctx, addr_taken, s2, saw_var || !irop_is_immediate(s1), depth - 1);
  }
  if (!slicm_is_disp(ctx, addr_taken, s2, 4, -1))
    return NULL;
  return slicm_addr_confined_sym(ctx, addr_taken, s1, saw_var || !irop_is_immediate(s2), depth - 1);
}

static void slicm_note_gwrite(SsaGLHWrites *w, Sym *sym)
{
  if (!sym) {
    w->unknown = 1;
    return;
  }
  for (int i = 0; i < w->n; i++)
    if (w->syms[i] == sym)
      return;
  if (w->n >= GLH_MAX_WRITTEN)
    w->unknown = 1;
  else
    w->syms[w->n++] = sym;
}

static void slicm_collect_global_writes(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                        const SsaLicmVregSet *addr_taken, SsaGLHWrites *w)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  w->n = 0;
  w->unknown = 0;

  for (int lb = 0; lb < lp->nblocks && !w->unknown; lb++) {
    const IRBasicBlock *bb = &cfg->blocks[lp->blocks[lb]];
    for (int idx = bb->start_idx; idx < bb->end_idx && !w->unknown; idx++) {
      IRQuadCompact *q = &ir->compact_instructions[idx];
      switch (q->op) {
      case TCCIR_OP_NOP:
        continue;
      case TCCIR_OP_STORE_POSTINC:
      case TCCIR_OP_BLOCK_COPY:
      case TCCIR_OP_INLINE_ASM:
      case TCCIR_OP_ASM_OUTPUT:
        w->unknown = 1;
        continue;
      case TCCIR_OP_STORE_INDEXED: {
        IROperand ix = irop_config[q->op].has_src2 ? tcc_ir_op_get_src2(ir, q) : IROP_NONE;
        IROperand base = tcc_ir_op_get_dest(ir, q);
        slicm_note_gwrite(w, irop_is_immediate(ix) ? NULL
                                                   : slicm_addr_confined_sym(ctx, addr_taken, base, 1, 4));
        continue;
      }
      case TCCIR_OP_STORE: {
        IROperand d = tcc_ir_op_get_dest(ir, q);
        if (slicm_dest_is_local_slot(d))
          continue;
        if (irop_get_tag(d) == IROP_TAG_SYMREF && d.is_lval) {
          IRPoolSymref *sr = irop_get_symref_ex(ir, d);
          slicm_note_gwrite(w, (sr && sr->sym && !sr->sym->a.weak) ? sr->sym : NULL);
          continue;
        }
        slicm_note_gwrite(w, slicm_addr_confined_sym(ctx, addr_taken, d, 0, 4));
        continue;
      }
      case TCCIR_OP_FUNCCALLVAL:
      case TCCIR_OP_FUNCCALLVOID: {
        Sym *callee = tcc_ir_op_src1_sym(ir, q);
        if (!callee || tcc_ir_get_func_purity(ir, callee) < TCC_FUNC_PURITY_CONST) {
          w->unknown = 1;
          continue;
        }
        if (irop_config[q->op].has_dest) {
          IROperand d = tcc_ir_op_get_dest(ir, q);
          if (d.is_lval && !slicm_dest_is_local_slot(d))
            w->unknown = 1;
        }
        continue;
      }
      default:
        if (ir_op_has(q->op, IR_HZ_NONLOCAL | IR_HZ_ASM | IR_HZ_CHAIN)) {
          w->unknown = 1;
          continue;
        }
        if (irop_config[q->op].has_dest) {
          IROperand d = tcc_ir_op_get_dest(ir, q);
          if (d.is_lval && !slicm_dest_is_local_slot(d))
            w->unknown = 1;
        }
        continue;
      }
    }
  }
}

static int slicm_gwrites_sym(const SsaGLHWrites *w, const Sym *sym)
{
  if (w->unknown)
    return 1;
  for (int i = 0; i < w->n; i++)
    if (sym_may_same_object(w->syms[i], sym))
      return 1;
  return 0;
}

static int slicm_find_global_loads(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                   const SsaGLHWrites *gwrites, int max_glh,
                                   SsaGLHCand *cands, SsaGLHOcc **out_occs, int *out_noccs)
{
  *out_occs = NULL;
  *out_noccs = 0;
  if (gwrites->unknown || max_glh <= 0)
    return 0;
  if (max_glh > GLH_MAX_PER_LOOP)
    max_glh = GLH_MAX_PER_LOOP;

  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  int ncand = 0, nocc = 0, cap_occ = 0;
  SsaGLHOcc *occs = NULL;

  for (int lb = 0; lb < lp->nblocks; lb++) {
    const IRBasicBlock *bb = &cfg->blocks[lp->blocks[lb]];
    for (int idx = bb->start_idx; idx < bb->end_idx; idx++) {
      IRQuadCompact *q = &ir->compact_instructions[idx];
      if (q->op == TCCIR_OP_NOP || !slicm_is_value_consumer(q->op))
        continue;
      for (int side = 0; side < 2; side++) {
        if (side == 0 && !irop_config[q->op].has_src1)
          continue;
        if (side == 1 && !irop_config[q->op].has_src2)
          continue;
        IROperand op = tcc_ir_op_get_src1_or_2(ir, q, side != 0);
        if (!slicm_operand_is_global_value(op) || tcc_ir_access_is_volatile(ir, op))
          continue;
        IRPoolSymref *ref = irop_get_symref_ex(ir, op);
        if (!ref || !ref->sym || (ref->sym->type.t & VT_VOLATILE) || ref->sym->a.weak)
          continue;
        if (slicm_gwrites_sym(gwrites, ref->sym))
          continue;
        int bt = irop_get_btype(op);
        if (ref->addend != 0) {
          int align = 0;
          int symsz = type_size(&ref->sym->type, &align);
          int accsz = (bt == IROP_BTYPE_INT8) ? 1 : (bt == IROP_BTYPE_INT16) ? 2 :
                      (bt == IROP_BTYPE_INT64 || bt == IROP_BTYPE_FLOAT64) ? 8 : 4;
          if (ref->addend < 0 || symsz <= 0 || (int64_t)ref->addend + accsz > symsz)
            continue;
        }
        int cid = -1;
        for (int c = 0; c < ncand; c++) {
          if (cands[c].sym == ref->sym && cands[c].addend == ref->addend &&
              cands[c].btype == bt && cands[c].is_unsigned == op.is_unsigned) {
            cid = c;
            break;
          }
        }
        if (cid < 0) {
          if (ncand >= max_glh)
            continue;
          cid = ncand++;
          cands[cid].sym = ref->sym;
          cands[cid].addend = ref->addend;
          cands[cid].btype = bt;
          cands[cid].is_unsigned = op.is_unsigned;
          cands[cid].src_op = op;
          cands[cid].tmp = -1;
        }
        if (nocc >= cap_occ) {
          cap_occ = cap_occ ? cap_occ * 2 : 8;
          occs = tcc_realloc(occs, sizeof(SsaGLHOcc) * (size_t)cap_occ);
        }
        occs[nocc].idx = idx;
        occs[nocc].side = (uint8_t)side;
        occs[nocc].cand_id = (uint8_t)cid;
        nocc++;
      }
    }
  }

  if (ncand == 0 || nocc == 0) {
    tcc_free(occs);
    return 0;
  }
  *out_occs = occs;
  *out_noccs = nocc;
  return ncand;
}

/* ============================================================================
 * Load Class 2B: Anonymous Frame-Slot Reads in ALU Ops
 * ============================================================================ */

typedef struct SsaLicmSlotCtx
{
  int writes_frame; /* -1 until computed */
  int n;
  int32_t key_off[8];
  signed char key_bt[8];
  signed char verdict[8];
} SsaLicmSlotCtx;

static int slicm_is_direct_slot_read(TCCIRState *ir, IROperand op)
{
  return irop_get_tag(op) == IROP_TAG_STACKOFF && op.is_lval && irop_is_local(op) &&
         !irop_is_llocal(op) && irop_get_vreg(op) == -1 && !irop_is_ldouble(op) && !op.is_complex &&
         !tcc_ir_access_is_volatile(ir, op);
}

static int slicm_name_is_noncapturing_mem(const char *nm)
{
  if (!nm)
    return 0;
  if (ir_opt_is_memcpy_or_memmove_name(nm))
    return 1;
  if (!strcmp(nm, "memset"))
    return 1;
  if (strncmp(nm, "__aeabi_mem", 11))
    return 0;
  static const char kinds[] = "set\0set4\0set8\0clr\0clr4\0clr8";
  for (const char *k = kinds; k < kinds + sizeof(kinds); k += strlen(k) + 1)
    if (!strcmp(nm + 11, k))
      return 1;
  return 0;
}

static int slicm_quad_operands(TCCIRState *ir, int idx, IROperand *out)
{
  IRQuadCompact *q = &ir->compact_instructions[idx];
  int n = 0;
  if (irop_config[q->op].has_dest)
    out[n++] = tcc_ir_op_get_dest(ir, q);
  if (irop_config[q->op].has_src1)
    out[n++] = tcc_ir_op_get_src1(ir, q);
  if (irop_config[q->op].has_src2)
    out[n++] = tcc_ir_op_get_src2(ir, q);
  if (tcc_ir_op_is_mac(q->op) || ir_op_has(q->op, IROP_A_SLOT3))
    out[n++] = ir->iroperand_pool[q->operand_base + 3];
  return n;
}

static int slicm_vreg_touched_elsewhere(IRSSAOptCtx *ctx, int32_t vr, int def_idx)
{
  if (vr < 0)
    return 0;
  if (TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP) {
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    if (vi && ssa_opt_def_total(vi) == 1 && vi->def_instr == def_idx)
      return vi->use_count > 0;
  }
  TCCIRState *ir = ctx->ir;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (i == def_idx || q->op == TCCIR_OP_NOP)
      continue;
    IROperand ops[4];
    int n = slicm_quad_operands(ir, i, ops);
    for (int k = 0; k < n; k++)
      if (irop_has_vreg(ops[k]) && !irop_is_immediate(ops[k]) && irop_get_vreg(ops[k]) == vr)
        return 1;
  }
  return 0;
}

static int slicm_instr_in_loop(IRCFG *cfg, const SsaNaturalLoop *lp, int idx)
{
  if (idx < 0 || idx >= cfg->num_instrs)
    return 0;
  int b = cfg->instr_to_block[idx];
  return b >= 0 && b < cfg->num_blocks && lp->in_loop[b];
}

static int slicm_slot_addr_escapes(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp, IROperand slot)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  int32_t addr_tmp[LICM_MAX_ADDR_TEMPS];
  int n_addr = 0;
  int ok_param[LICM_MAX_MEM_PARAMS];
  int n_ok = 0;
  int64_t slot_base = irop_get_stack_offset(slot);
  int slot_size = ir_opt_store_btype_size_bytes(irop_get_btype(slot));
  int64_t slot_end = slot_base + (slot_size > 0 ? slot_size : 1);

  if (ir->captured_count > 0 || ir->has_static_chain || (tcc_state && tcc_state->nb_nested_funcs > 0))
    return 1;

  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    IROperand ops[4];
    int n = slicm_quad_operands(ir, i, ops);
    int refs = 0;
    for (int k = 0; k < n && !refs; k++) {
      int64_t ab, ae;
      if (ops[k].is_lval || irop_get_tag(ops[k]) != IROP_TAG_STACKOFF)
        continue;
      if (!irop_is_llocal(ops[k]) &&
          ir_opt_stack_slot_range_for_offset(ir, irop_get_stack_offset(ops[k]), &ab, &ae) &&
          (slot_end <= ab || slot_base >= ae))
        continue;
      refs = 1;
    }
    if (!refs)
      continue;
    if (q->op != TCCIR_OP_LEA || slicm_instr_in_loop(cfg, lp, i))
      return 1;
    IROperand d = tcc_ir_op_get_dest(ir, q);
    int32_t dv = irop_get_vreg(d);
    if (d.is_lval || dv < 0 || TCCIR_DECODE_VREG_TYPE(dv) != TCCIR_VREG_TYPE_TEMP)
      return 1;
    IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, dv);
    if (dvi) {
      for (int u = 0; u < dvi->use_count; u++)
        if (dvi->uses[u].kind == SSA_USE_PHI)
          return 1;
    }
    if (n_addr >= LICM_MAX_ADDR_TEMPS)
      return 1;
    addr_tmp[n_addr++] = dv;
  }
  if (n_addr == 0)
    return 0;

  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op != TCCIR_OP_FUNCCALLVAL && q->op != TCCIR_OP_FUNCCALLVOID)
      continue;
    Sym *callee = tcc_ir_op_src1_sym(ir, q);
    if (!callee || !slicm_name_is_noncapturing_mem(ir_opt_helper_table_name(callee)))
      continue;
    if (slicm_instr_in_loop(cfg, lp, i))
      continue;
    if (q->op == TCCIR_OP_FUNCCALLVAL &&
        slicm_vreg_touched_elsewhere(ctx, tcc_ir_op_dest_vreg(ir, q), i))
      continue;
    for (int k = 0; k < 4; k++) {
      int pi = ir_opt_get_call_param_index(ir, i, k);
      if (pi < 0)
        continue;
      if (n_ok >= LICM_MAX_MEM_PARAMS)
        return 1;
      ok_param[n_ok++] = pi;
    }
  }

  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    IROperand ops[4];
    int n = slicm_quad_operands(ir, i, ops);
    int reads = 0, allowed = 0;
    for (int k = 0; k < n && !reads; k++) {
      int is_dest = irop_config[q->op].has_dest && k == 0;
      if (is_dest && !ops[k].is_lval)
        continue;
      if (!irop_has_vreg(ops[k]) || irop_is_immediate(ops[k]))
        continue;
      for (int a = 0; a < n_addr; a++) {
        if (irop_get_vreg(ops[k]) == addr_tmp[a]) {
          reads = 1;
          break;
        }
      }
    }
    if (!reads)
      continue;
    for (int k = 0; k < n_ok && !allowed; k++)
      allowed = (ok_param[k] == i);
    if (!allowed)
      return 1;
  }
  return 0;
}

static int slicm_loop_writes_frame(TCCIRState *ir, IRCFG *cfg, const SsaNaturalLoop *lp)
{
  for (int lb = 0; lb < lp->nblocks; lb++) {
    const IRBasicBlock *bb = &cfg->blocks[lp->blocks[lb]];
    for (int ii = bb->start_idx; ii < bb->end_idx; ii++) {
      IRQuadCompact *q = &ir->compact_instructions[ii];
      switch (q->op) {
      case TCCIR_OP_NOP:
        continue;
      case TCCIR_OP_BLOCK_COPY:
      case TCCIR_OP_INLINE_ASM:
      case TCCIR_OP_ASM_OUTPUT:
      case TCCIR_OP_VLA_ALLOC:
        return 1;
      default:
        break;
      }
      if (irop_config[q->op].has_dest) {
        IROperand d = tcc_ir_op_get_dest(ir, q);
        if (irop_get_tag(d) == IROP_TAG_STACKOFF && irop_get_vreg(d) < 0)
          return 1;
      }
    }
  }
  return 0;
}

static int slicm_slot_read_is_invariant(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                        IROperand slot, SsaLicmSlotCtx *sctx)
{
  int32_t off = (int32_t)irop_get_stack_offset(slot);
  int bt = irop_get_btype(slot);
  if (sctx->writes_frame < 0)
    sctx->writes_frame = slicm_loop_writes_frame(ctx->ir, ctx->cfg, lp);
  if (sctx->writes_frame)
    return 0;
  for (int i = 0; i < sctx->n; i++)
    if (sctx->key_off[i] == off && sctx->key_bt[i] == (signed char)bt)
      return sctx->verdict[i];
  int v = !slicm_slot_addr_escapes(ctx, lp, slot);
  if (sctx->n < (int)(sizeof(sctx->key_off) / sizeof(sctx->key_off[0]))) {
    sctx->key_off[sctx->n] = off;
    sctx->key_bt[sctx->n] = (signed char)bt;
    sctx->verdict[sctx->n] = (signed char)v;
    sctx->n++;
  }
  return v;
}

/* ============================================================================
 * Load Class 2C: Field-Pointer Loads (FPH) & Zero-Trip Header Guard
 * ============================================================================ */

typedef struct SsaFPHOcc
{
  int idx;
  uint8_t side;   /* 0 = src1, 1 = src2, 2 = duplicate Form A LOAD_INDEXED */
} SsaFPHOcc;

typedef struct SsaFPHLoc
{
  int32_t root;
  int64_t off;
  int width;
  int form_a_idx;
  int32_t value;
  IROperand src_op;
  SsaFPHOcc occ[FPH_MAX_OCC];
  int n_occ;
  uint8_t alive;
  uint8_t marked;
  uint8_t level;
  int bt;
  int uns;
} SsaFPHLoc;

typedef struct SsaHeaderGuard
{
  int test_blk;
  TccIrOp cmp_op;
  IROperand s1;
  IROperand s2;
  int cmp_orig;
  int cmp_line;
  int exit_cond;
  int exit_blk;
  int jif_line;
} SsaHeaderGuard;

typedef struct SsaGuardRepair
{
  int32_t phi_vr;
  int32_t copy_vr;
  int32_t entry_vr;
} SsaGuardRepair;

static int32_t slicm_value_vreg(IROperand o)
{
  if (irop_is_none(o) || !irop_is_vreg_value(o))
    return -1;
  return irop_get_vreg(o);
}

/* Resolve address vreg `vr` through single-def ASSIGN and ADD/SUB #imm chains
 * to a canonical `(root, constant byte offset)` where `root` is loop-invariant
 * and already available above `lp->header`. */
static int slicm_fph_strip(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                           const SsaLicmVregSet *addr_taken,
                           int32_t vr, int depth, int64_t acc,
                           int32_t *out_root, int64_t *out_off)
{
  if (vr < 0 || depth < 0 || acc < INT32_MIN || acc > INT32_MAX)
    return 0;
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  int vt = TCCIR_DECODE_VREG_TYPE(vr);

  if (vt == TCCIR_VREG_TYPE_PARAM || vt == TCCIR_VREG_TYPE_VAR) {
    if (slicm_is_volatile_vreg(ir, vr) ||
        slicm_is_addr_taken(ir, addr_taken, vr) ||
        slicm_var_written_in_loop(ir, cfg, lp, vr))
      return 0;
    *out_root = vr;
    *out_off = acc;
    return 1;
  }

  if (vt != TCCIR_VREG_TYPE_TEMP)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi)
    return 0;
  int dtot = ssa_opt_def_total(vi);
  if (dtot == 0) {
    *out_root = vr;
    *out_off = acc;
    return 1;
  }
  if (dtot != 1)
    return 0;
  if (vi->def_phi_block >= 0) {
    if (lp->in_loop[vi->def_phi_block])
      return 0;
    *out_root = vr;
    *out_off = acc;
    return 1;
  }
  if (vi->def_instr < 0 || vi->def_instr >= cfg->num_instrs)
    return 0;

  int db = cfg->instr_to_block[vi->def_instr];
  int in_lp = lp->in_loop[db] != 0;
  IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];

  if (depth > 0) {
    if (dq->op == TCCIR_OP_ASSIGN) {
      int32_t sv = slicm_value_vreg(tcc_ir_op_get_src1(ir, dq));
      if (sv >= 0 && slicm_fph_strip(ctx, lp, addr_taken, sv, depth - 1, acc, out_root, out_off))
        return 1;
    } else if (dq->op == TCCIR_OP_ADD || dq->op == TCCIR_OP_SUB) {
      IROperand s1 = tcc_ir_op_get_src1(ir, dq), s2 = tcc_ir_op_get_src2(ir, dq);
      int64_t delta = 0;
      int32_t bvr = -1;
      if (irop_get_tag(s2) == IROP_TAG_IMM32 && !irop_is_sym(s2) && !s2.is_lval && slicm_value_vreg(s1) >= 0) {
        delta = tcc_ir_op_src2_imm(ir, dq);
        bvr = slicm_value_vreg(s1);
      } else if (dq->op == TCCIR_OP_ADD && irop_get_tag(s1) == IROP_TAG_IMM32 && !irop_is_sym(s1) &&
                 !s1.is_lval && slicm_value_vreg(s2) >= 0) {
        delta = tcc_ir_op_src1_imm(ir, dq);
        bvr = slicm_value_vreg(s2);
      }
      if (bvr >= 0) {
        int64_t nacc = acc + (dq->op == TCCIR_OP_ADD ? delta : -delta);
        if (nacc >= INT32_MIN && nacc <= INT32_MAX &&
            slicm_fph_strip(ctx, lp, addr_taken, bvr, depth - 1, nacc, out_root, out_off))
          return 1;
      }
    }
  }

  if (!in_lp) {
    *out_root = vr;
    *out_off = acc;
    return 1;
  }
  return 0;
}

static int slicm_fph_yf_excl(const struct YfAlias *ya, int32_t root)
{
  return ya ? tcc_ir_yf_alias_excl(ya, root) : 0;
}

static int slicm_fph_yf_call_args(TCCIRState *ir, int call_idx, int32_t *w)
{
  IRQuadCompact *cq = &ir->compact_instructions[call_idx];
  int cid = TCCIR_DECODE_CALL_ID((uint32_t)tcc_ir_op_src2_imm(ir, cq)), nw = 0;
  for (int j = call_idx - 1; j >= 0; j--) {
    IRQuadCompact *p = &ir->compact_instructions[j];
    if (p->op != TCCIR_OP_FUNCPARAMVAL) {
      if ((p->op == TCCIR_OP_FUNCCALLVAL || p->op == TCCIR_OP_FUNCCALLVOID) &&
          TCCIR_DECODE_CALL_ID((uint32_t)tcc_ir_op_src2_imm(ir, p)) == cid)
        break;
      continue;
    }
    uint32_t enc = (uint32_t)tcc_ir_op_src2_imm(ir, p);
    if (TCCIR_DECODE_CALL_ID(enc) != cid)
      continue;
    int32_t vr = slicm_value_vreg(tcc_ir_op_get_src1(ir, p));
    int ro = 0;
    if (vr < 0)
      continue;
    if (tcc_ir_yf_param(ir, cid, TCCIR_DECODE_PARAM_IDX(enc), &ro) && ro)
      continue;
    if (nw == FPH_YF_ARGS)
      return -1;
    w[nw++] = vr;
  }
  return nw;
}

static int slicm_fph_yf_call_writes(const struct YfAlias *ya, int excl, const int32_t *w, int nw)
{
  if (nw < 0)
    return 1;
  for (int k = 0; k < nw; k++)
    if (tcc_ir_yf_alias_may(ya, excl, w[k]))
      return 1;
  return 0;
}

static void slicm_fph_kill_all(SsaFPHLoc *locs, int nlocs)
{
  for (int c = 0; c < nlocs; c++)
    locs[c].alive = 0;
}

static void slicm_fph_note_write_placed(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                        const SsaLicmVregSet *addr_taken,
                                        int qidx, SsaFPHLoc *locs, int nlocs,
                                        IROperand w, int variable_off)
{
  TCCIRState *ir = ctx->ir;
  IRQuadCompact *q = &ir->compact_instructions[qidx];
  int write_nonptr = irop_access_alias_ptr(w) != 0;

  int have_wpos = 0;
  int32_t wr = -1;
  int64_t woff = 0;
  int wwidth = -1;

  if (q->op == TCCIR_OP_STORE_INDEXED) {
    if (irop_get_tag(w) == IROP_TAG_VREG && !w.is_lval && irop_get_vreg(w) >= 0 &&
        slicm_fph_strip(ctx, lp, addr_taken, irop_get_vreg(w), 4, 0, &wr, &woff))
      have_wpos = 1;
  } else {
    if (w.is_lval && irop_get_tag(w) == IROP_TAG_VREG && irop_get_vreg(w) >= 0 &&
        slicm_fph_strip(ctx, lp, addr_taken, irop_get_vreg(w), 4, 0, &wr, &woff)) {
      have_wpos = 1;
      if (!variable_off)
        wwidth = ir_opt_store_btype_size_bytes(irop_get_btype(w));
    }
  }

  for (int c = 0; c < nlocs; c++) {
    if (!locs[c].alive)
      continue;
    /* C11 6.5p7: a non-pointer scalar store cannot modify a pointer object. */
    if (locs[c].marked && write_nonptr)
      continue;
    /* Same base pointer at provably disjoint constant byte ranges (no 32-bit wrap). */
    if (have_wpos && locs[c].root == wr && !variable_off &&
        locs[c].width > 0 && wwidth > 0) {
      int64_t r_end = locs[c].off + locs[c].width;
      int64_t w_end = woff + wwidth;
      if ((r_end <= woff && w_end - locs[c].off < 0x100000000LL) ||
          (w_end <= locs[c].off && r_end - woff < 0x100000000LL))
        continue;
    }
    locs[c].alive = 0;
  }
}

static void slicm_fph_note_write(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                 const SsaLicmVregSet *addr_taken,
                                 int qidx, SsaFPHLoc *locs, int nlocs,
                                 const struct YfAlias *ya)
{
  TCCIRState *ir = ctx->ir;
  IRQuadCompact *q = &ir->compact_instructions[qidx];
  IROperand w = IROP_NONE;
  int have_w = 0, variable_off = 0, kill_all = 0;

  if (q->op == TCCIR_OP_FUNCCALLVAL || q->op == TCCIR_OP_FUNCCALLVOID) {
    Sym *callee = tcc_ir_op_src1_sym(ir, q);
    if (callee && tcc_ir_get_func_purity(ir, callee) >= TCC_FUNC_PURITY_CONST &&
        !(irop_config[q->op].has_dest && tcc_ir_op_dest_is_lval(ir, q)))
      return;
    if (ya) {
      int32_t wargs[FPH_YF_ARGS];
      int nw = -2;
      for (int c = 0; c < nlocs; c++) {
        int ex = locs[c].alive ? slicm_fph_yf_excl(ya, locs[c].root) : 0;
        if (ex && nw == -2)
          nw = slicm_fph_yf_call_args(ir, qidx, wargs);
        if (locs[c].alive && (!ex || slicm_fph_yf_call_writes(ya, ex, wargs, nw)))
          locs[c].alive = 0;
      }
      return;
    }
    kill_all = 1;
  } else if (q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_STORE_INDEXED) {
    w = tcc_ir_op_get_dest(ir, q);
    if (q->op == TCCIR_OP_STORE && irop_dest_defines_vreg(w)) {
      if (slicm_q_defines_addressed_var(ir, addr_taken, q))
        kill_all = 1;
      else
        return;
    } else {
      have_w = 1;
      variable_off = (q->op == TCCIR_OP_STORE_INDEXED);
    }
  } else if (ir_op_has(q->op, IR_HZ_MEM_WRITE | IR_HZ_ASM | IR_HZ_CHAIN | IR_HZ_NONLOCAL)) {
    if (ir_op_has(q->op, IR_HZ_MEM_WRITE) && irop_config[q->op].has_dest && tcc_ir_op_dest_is_lval(ir, q) &&
        q->op != TCCIR_OP_STORE_POSTINC && q->op != TCCIR_OP_BLOCK_COPY &&
        q->op != TCCIR_OP_CALLARG_STACK && q->op != TCCIR_OP_INIT_CHAIN_SLOT) {
      w = tcc_ir_op_get_dest(ir, q);
      have_w = 1;
    } else {
      kill_all = 1;
    }
  } else if (slicm_q_defines_addressed_var(ir, addr_taken, q)) {
    kill_all = 1;
  } else {
    return;
  }

  if (kill_all) {
    slicm_fph_kill_all(locs, nlocs);
    return;
  }
  if (!have_w)
    return;

  int32_t wbase = (irop_get_tag(w) == IROP_TAG_VREG) ? irop_get_vreg(w) : -1;
  uint8_t saved_alive[FPH_MAX_PER_LOOP];
  for (int c = 0; c < nlocs; c++) {
    int ex = locs[c].alive ? slicm_fph_yf_excl(ya, locs[c].root) : 0;
    saved_alive[c] = (uint8_t)(ex && wbase >= 0 && !tcc_ir_yf_alias_may(ya, ex, wbase));
    if (saved_alive[c])
      locs[c].alive = 0;
  }
  slicm_fph_note_write_placed(ctx, lp, addr_taken, qidx, locs, nlocs, w, variable_off);
  for (int c = 0; c < nlocs; c++)
    if (saved_alive[c])
      locs[c].alive = 1;
}

/* Check whether an exclusive `-fyasc-facts` root `root` survives every write
 * and call in `lp`. */
static int slicm_yf_root_unclobbered(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                     const SsaLicmVregSet *addr_taken,
                                     const struct YfAlias *ya, int32_t root)
{
  int ex = slicm_fph_yf_excl(ya, root);
  if (!ex)
    return 0;
  SsaFPHLoc dummy;
  memset(&dummy, 0, sizeof(dummy));
  dummy.root = root;
  dummy.alive = 1;
  IRCFG *cfg = ctx->cfg;
  for (int lb = 0; lb < lp->nblocks && dummy.alive; lb++) {
    const IRBasicBlock *bb = &cfg->blocks[lp->blocks[lb]];
    for (int ii = bb->start_idx; ii < bb->end_idx && dummy.alive; ii++)
      slicm_fph_note_write(ctx, lp, addr_taken, ii, &dummy, 1, ya);
  }
  return dummy.alive != 0;
}

static int slicm_guard_operand_ok(TCCIRState *ir, IROperand op)
{
  if (irop_is_none(op))
    return 1;
  if (irop_is_immediate(op))
    return !op.is_lval && !irop_is_sym(op);
  int32_t vr = irop_get_vreg(op);
  if (vr < 0 || irop_is_sym(op) || irop_is_llocal(op))
    return 0;
  if (!op.is_lval)
    return 1;
  return TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_VAR && irop_is_local(op) &&
         !tcc_ir_access_is_volatile(ir, op) && !tcc_ir_operand_names_volatile_var(ir, op);
}

static int slicm_find_header_test_block(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const IRBasicBlock *hb = &cfg->blocks[lp->header];
  if (hb->num_succs != 1)
    return lp->header;
  for (int i = hb->start_idx; i < hb->end_idx; i++) {
    TccIrOp op = ir->compact_instructions[i].op;
    if (op != TCCIR_OP_NOP && op != TCCIR_OP_JUMP)
      return lp->header;
  }
  int sb = hb->succs[0];
  if (sb >= 0 && sb < cfg->num_blocks && sb != lp->header && lp->in_loop[sb] &&
      cfg->blocks[sb].num_preds == 1 && cfg->blocks[sb].preds[0] == lp->header &&
      ctx->ssa->block_phis[sb] == NULL)
    return sb;
  return lp->header;
}

static int slicm_header_is_bare_test(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp, SsaHeaderGuard *g)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  int test_blk = slicm_find_header_test_block(ctx, lp);
  const IRBasicBlock *hb = &cfg->blocks[test_blk];
  int jif = -1;
  for (int i = hb->end_idx - 1; i >= hb->start_idx; i--) {
    if (ir->compact_instructions[i].op != TCCIR_OP_NOP) {
      jif = i;
      break;
    }
  }
  if (jif < 0 || ir->compact_instructions[jif].op != TCCIR_OP_JUMPIF)
    return 0;

  int cmp = -1;
  for (int i = hb->start_idx; i < jif; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    if ((q->op != TCCIR_OP_CMP && q->op != TCCIR_OP_TEST_ZERO && q->op != TCCIR_OP_FCMP) || cmp >= 0)
      return 0;
    cmp = i;
  }
  if (cmp < 0)
    return 0;

  IRQuadCompact *cq = &ir->compact_instructions[cmp];
  IRQuadCompact *jq = &ir->compact_instructions[jif];
  if (tcc_ir_instr_access_is_volatile(ir, cq))
    return 0;
  IROperand s1 = irop_config[cq->op].has_src1 ? tcc_ir_op_get_src1(ir, cq) : IROP_NONE;
  IROperand s2 = irop_config[cq->op].has_src2 ? tcc_ir_op_get_src2(ir, cq) : IROP_NONE;
  if (!slicm_guard_operand_ok(ir, s1) || !slicm_guard_operand_ok(ir, s2))
    return 0;

  int target = (int)tcc_ir_op_dest_imm(ir, jq);
  int cond = (int)tcc_ir_op_src1_imm(ir, jq);
  int taken_blk = -1;
  if (target == ir->next_instruction_index)
    taken_blk = -1;
  else if (target >= 0 && target < cfg->num_instrs &&
           cfg->blocks[cfg->instr_to_block[target]].start_idx == target)
    taken_blk = cfg->instr_to_block[target];
  else
    return 0;

  int ft_blk = (test_blk + 1 < cfg->num_blocks) ? (test_blk + 1) : -1;
  int t_in = (taken_blk >= 0 && lp->in_loop[taken_blk]);
  int f_in = (ft_blk >= 0 && lp->in_loop[ft_blk]);

  int exit_blk = -1, exit_cond = -1;
  if (!t_in && f_in) {
    exit_blk = taken_blk;
    exit_cond = cond;
  } else if (t_in && !f_in) {
    exit_blk = ft_blk;
    exit_cond = invert_condition(cond);
    if (exit_cond < 0)
      return 0;
  } else {
    return 0;
  }

  if (exit_blk >= 0) {
    for (const IRPhiNode *ephi = ctx->ssa->block_phis[exit_blk]; ephi; ephi = ephi->next) {
      int found_pred = 0;
      for (int k = 0; k < ephi->num_operands; k++)
        if (ephi->operands[k].pred_block == test_blk)
          found_pred = 1;
      if (!found_pred)
        return 0;
    }
  }

  g->test_blk = test_blk;
  g->cmp_op = cq->op;
  g->s1 = s1;
  g->s2 = s2;
  g->cmp_orig = cq->orig_index;
  g->cmp_line = (int)cq->line_num;
  g->exit_cond = exit_cond;
  g->exit_blk = exit_blk;
  g->jif_line = (int)jq->line_num;
  return 1;
}

static void slicm_compute_exec_levels(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                      uint8_t *runs_every_trip, uint8_t *runs_after_hdr)
{
  IRCFG *cfg = ctx->cfg;
  const int nb = cfg->num_blocks;
  int test_blk = slicm_find_header_test_block(ctx, lp);
  uint8_t *must_pass = tcc_mallocz((size_t)nb);
  int nmust = 0, inner_cycle = 0;

  const IRBasicBlock *hb = &cfg->blocks[lp->header];
  for (int pi = 0; pi < hb->num_preds; pi++) {
    int p = hb->preds[pi];
    if (p >= 0 && p < nb && lp->in_loop[p] && tcc_ir_cfg_dominates(cfg, lp->header, p)) {
      if (!must_pass[p]) {
        must_pass[p] = 1;
        nmust++;
      }
    }
  }

  for (int lb = 0; lb < lp->nblocks; lb++) {
    int b = lp->blocks[lb];
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int si = 0; si < bb->num_succs; si++) {
      int sb = bb->succs[si];
      if (sb < 0 || sb >= nb || !lp->in_loop[sb]) {
        if (!must_pass[b]) {
          must_pass[b] = 1;
          nmust++;
        }
      } else if (sb != lp->header && tcc_ir_cfg_dominates(cfg, sb, b)) {
        inner_cycle = 1;
        if (!must_pass[sb]) {
          must_pass[sb] = 1;
          nmust++;
        }
      }
    }
  }

  for (int lb = 0; nmust > 0 && lb < lp->nblocks; lb++) {
    int cb = lp->blocks[lb];
    int all = 1, but_header = !(inner_cycle && cb != lp->header && cb != test_blk);
    for (int m = 0; m < nb && (all || but_header); m++) {
      if (!must_pass[m])
        continue;
      if (!tcc_ir_cfg_dominates(cfg, cb, m)) {
        all = 0;
        if (m != lp->header && m != test_blk)
          but_header = 0;
      }
    }
    runs_every_trip[cb] = (uint8_t)all;
    runs_after_hdr[cb] = (uint8_t)(!all && but_header);
  }

  tcc_free(must_pass);
}

static int slicm_find_field_ptr_loads(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                      const SsaLicmVregSet *addr_taken,
                                      const uint8_t *runs_every_trip,
                                      const uint8_t *runs_after_hdr,
                                      int guard_ok, const struct YfAlias *ya,
                                      int max_fph,
                                      SsaFPHLoc *locs, uint8_t *claimed_fph,
                                      uint8_t *is_inv, int *need_guard)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  int nlocs = 0;
  if (max_fph <= 0)
    return 0;
  if (max_fph > FPH_MAX_PER_LOOP)
    max_fph = FPH_MAX_PER_LOOP;

  for (int lb = 0; lb < lp->nblocks; lb++) {
    const IRBasicBlock *bb = &cfg->blocks[lp->blocks[lb]];
    for (int idx = bb->start_idx; idx < bb->end_idx; idx++) {
      IRQuadCompact *q = &ir->compact_instructions[idx];
      if (q->op == TCCIR_OP_NOP)
        continue;

      if (q->op == TCCIR_OP_LOAD_INDEXED) {
        IROperand base = tcc_ir_op_get_src1(ir, q);
        IROperand s2 = tcc_ir_op_get_src2(ir, q);
        IROperand sc = tcc_ir_op_get_scale(ir, q);
        IROperand dest = tcc_ir_op_get_dest(ir, q);
        if (irop_get_tag(s2) != IROP_TAG_IMM32 || irop_is_sym(s2) || s2.is_lval)
          continue;
        if (!irop_is_none(sc) && (irop_get_tag(sc) != IROP_TAG_IMM32 || irop_is_sym(sc) || sc.is_lval))
          continue;
        if (irop_get_tag(base) != IROP_TAG_VREG || base.is_lval || irop_get_vreg(base) < 0 ||
            irop_is_local(base) || irop_is_llocal(base) || irop_is_sym(base))
          continue;
        if (dest.is_lval || irop_is_ldouble(dest) || dest.is_complex ||
            irop_get_tag(dest) != IROP_TAG_VREG || irop_get_vreg(dest) < 0 ||
            irop_get_btype(dest) == IROP_BTYPE_STRUCT)
          continue;
        if (tcc_ir_access_is_volatile(ir, base) || tcc_ir_instr_access_is_volatile(ir, q))
          continue;
        int32_t dvr = irop_get_vreg(dest);
        if (TCCIR_DECODE_VREG_TYPE(dvr) != TCCIR_VREG_TYPE_TEMP)
          continue;
        IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, dvr);
        if (!dvi || ssa_opt_def_total(dvi) != 1 || dvi->def_instr != idx)
          continue;

        int32_t root;
        int64_t off;
        if (!slicm_fph_strip(ctx, lp, addr_taken, irop_get_vreg(base), 4, 0, &root, &off))
          continue;
        int shift = irop_is_none(sc) ? 2 : (int)irop_get_imm32(sc);
        if (shift < 0 || shift > 31)
          shift = 2;
        int64_t byte_off = off + (int64_t)(int32_t)((uint32_t)tcc_ir_op_src2_imm32(ir, q) << shift);
        if (byte_off < INT32_MIN || byte_off > INT32_MAX)
          continue;

        int found = -1;
        for (int c = 0; c < nlocs; c++)
          if (locs[c].root == root && locs[c].off == byte_off)
            found = c;
        if (found < 0 && nlocs < max_fph) {
          found = nlocs++;
          memset(&locs[found], 0, sizeof(locs[found]));
          locs[found].root = root;
          locs[found].off = byte_off;
          locs[found].width = ir_opt_store_btype_size_bytes(irop_get_btype(dest));
          locs[found].alive = 1;
          locs[found].marked = 1;
          locs[found].form_a_idx = -1;
          locs[found].src_op = base;
          locs[found].bt = irop_get_btype(dest);
          locs[found].uns = dest.is_unsigned;
        }
        if (found < 0)
          continue;
        if (locs[found].alive &&
            (locs[found].bt != irop_get_btype(dest) || locs[found].uns != dest.is_unsigned))
          locs[found].alive = 0;
        if (!irop_access_alias_ptr(base))
          locs[found].marked = 0;
        if (locs[found].form_a_idx < 0) {
          locs[found].form_a_idx = idx;
          locs[found].value = dvr;
          locs[found].src_op = base;
        } else if (locs[found].n_occ < FPH_MAX_OCC) {
          locs[found].occ[locs[found].n_occ].idx = idx;
          locs[found].occ[locs[found].n_occ].side = 2; /* duplicate Form A */
          locs[found].n_occ++;
        }
      } else if (slicm_is_value_consumer(q->op)) {
        for (int side = 0; side < 2; side++) {
          if (side == 0 && !irop_config[q->op].has_src1)
            continue;
          if (side == 1 && !irop_config[q->op].has_src2)
            continue;
          IROperand s = tcc_ir_op_get_src1_or_2(ir, q, side != 0);
          if (irop_get_tag(s) != IROP_TAG_VREG || !s.is_lval || irop_is_local(s) ||
              irop_is_llocal(s) || irop_is_sym(s))
            continue;
          if (irop_get_btype(s) == IROP_BTYPE_STRUCT || irop_is_ldouble(s) || s.is_complex ||
              tcc_ir_access_is_volatile(ir, s))
            continue;
          int32_t root;
          int64_t off;
          if (!slicm_fph_strip(ctx, lp, addr_taken, irop_get_vreg(s), 4, 0, &root, &off))
            continue;
          int found = -1;
          for (int c = 0; c < nlocs; c++)
            if (locs[c].root == root && locs[c].off == off)
              found = c;
          if (found < 0 && nlocs < max_fph) {
            found = nlocs++;
            memset(&locs[found], 0, sizeof(locs[found]));
            locs[found].root = root;
            locs[found].off = off;
            locs[found].width = ir_opt_store_btype_size_bytes(irop_get_btype(s));
            locs[found].alive = 1;
            locs[found].marked = 1;
            locs[found].form_a_idx = -1;
            locs[found].src_op = s;
            locs[found].bt = irop_get_btype(s);
            locs[found].uns = s.is_unsigned;
          }
          if (found < 0)
            continue;
          if (locs[found].alive &&
              (locs[found].bt != irop_get_btype(s) || locs[found].uns != s.is_unsigned))
            locs[found].alive = 0;
          if (!irop_access_alias_ptr(s))
            locs[found].marked = 0;
          if (q->op == TCCIR_OP_LOAD && side == 0 && !tcc_ir_op_dest_is_lval(ir, q) &&
              locs[found].form_a_idx < 0 && locs[found].n_occ == 0) {
            int32_t dvr = tcc_ir_op_dest_vreg(ir, q);
            IRSSAVregInfo *dvi = (dvr >= 0 && TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP)
                                     ? ssa_opt_vinfo(ctx, dvr)
                                     : NULL;
            if (dvi && ssa_opt_def_total(dvi) == 1 && dvi->def_instr == idx) {
              locs[found].form_a_idx = idx;
              locs[found].value = dvr;
              continue;
            }
          }
          if (locs[found].n_occ < FPH_MAX_OCC) {
            locs[found].occ[locs[found].n_occ].idx = idx;
            locs[found].occ[locs[found].n_occ].side = (uint8_t)side;
            locs[found].n_occ++;
          }
        }
      }
    }
  }

  int alive = 0;
  for (int c = 0; c < nlocs; c++)
    alive += locs[c].alive;
  if (!alive)
    return 0;

  for (int lb = 0; lb < lp->nblocks && alive > 0; lb++) {
    const IRBasicBlock *bb = &cfg->blocks[lp->blocks[lb]];
    for (int ii = bb->start_idx; ii < bb->end_idx; ii++)
      slicm_fph_note_write(ctx, lp, addr_taken, ii, locs, nlocs, ya);
    alive = 0;
    for (int c = 0; c < nlocs; c++)
      alive += locs[c].alive;
  }
  if (!alive)
    return 0;

  alive = 0;
  for (int c = 0; c < nlocs; c++) {
    if (!locs[c].alive)
      continue;
    uint8_t lv = 0;
    for (int r = -1; r < locs[c].n_occ && lv < 2; r++) {
      int ridx = (r < 0) ? locs[c].form_a_idx : locs[c].occ[r].idx;
      if (ridx < 0)
        continue;
      int cb = cfg->instr_to_block[ridx];
      if (!runs_every_trip[cb] && !(runs_after_hdr[cb] && guard_ok))
        continue;
      if (slicm_has_may_not_return_before(ir, cfg, lp, cb, ridx))
        continue;
      if (runs_every_trip[cb])
        lv = 2;
      else
        lv = 1;
    }
    if (lv == 0) {
      locs[c].alive = 0;
      continue;
    }
    locs[c].level = lv;
    if (lv == 1)
      *need_guard = 1;
    if (locs[c].form_a_idx >= 0) {
      claimed_fph[locs[c].form_a_idx] = 1;
      is_inv[locs[c].form_a_idx] = 1;
    }
    for (int o = 0; o < locs[c].n_occ; o++) {
      if (locs[c].occ[o].side == 2) {
        claimed_fph[locs[c].occ[o].idx] = 1;
        is_inv[locs[c].occ[o].idx] = 1;
      }
    }
    alive++;
  }
  return alive ? nlocs : 0;
}

/* ============================================================================
 * Loop Discovery & Candidate Selection
 * ============================================================================ */

static int slicm_collect_dom_order(IRCFG *cfg, int header, const uint8_t *in_loop, int *out_blocks, int *stack)
{
  int n = 0, sp = 0;
  stack[sp++] = header;
  while (sp > 0) {
    int b = stack[--sp];
    if (!in_loop[b])
      continue;
    out_blocks[n++] = b;
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int ci = bb->num_dom_children - 1; ci >= 0; ci--) {
      int ch = bb->dom_children[ci];
      if (ch >= 0 && ch < cfg->num_blocks && in_loop[ch])
        stack[sp++] = ch;
    }
  }
  return n;
}

static int slicm_discover_loops(IRCFG *cfg, SsaNaturalLoop **out_loops)
{
  if (!cfg || cfg->num_blocks == 0)
    return 0;
  if (!cfg->dom_tin)
    tcc_ir_cfg_compute_dominators(cfg);

  const int nb = cfg->num_blocks;
  uint8_t *is_header = tcc_mallocz((size_t)nb);
  int nhdr = 0;
  for (int b = 0; b < nb; b++) {
    if (cfg->dom_tin[b] < 0)
      continue;
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int si = 0; si < bb->num_succs; si++) {
      int h = bb->succs[si];
      if (h >= 0 && h < nb && tcc_ir_cfg_dominates(cfg, h, b)) {
        if (!is_header[h]) {
          is_header[h] = 1;
          nhdr++;
        }
      }
    }
  }
  if (nhdr == 0) {
    tcc_free(is_header);
    *out_loops = NULL;
    return 0;
  }

  SsaNaturalLoop *loops = tcc_mallocz(sizeof(SsaNaturalLoop) * (size_t)nhdr);
  int *wl = tcc_malloc(sizeof(int) * (size_t)nb);
  int nl = 0;

  for (int h = 0; h < nb; h++) {
    if (!is_header[h])
      continue;
    uint8_t *in_loop = tcc_mallocz((size_t)nb);
    in_loop[h] = 1;
    int nwl = 0;
    const IRBasicBlock *hb = &cfg->blocks[h];
    for (int pi = 0; pi < hb->num_preds; pi++) {
      int p = hb->preds[pi];
      if (p >= 0 && p < nb && cfg->dom_tin[p] >= 0 &&
          tcc_ir_cfg_dominates(cfg, h, p) && !in_loop[p]) {
        in_loop[p] = 1;
        wl[nwl++] = p;
      }
    }
    while (nwl > 0) {
      int u = wl[--nwl];
      const IRBasicBlock *ub = &cfg->blocks[u];
      for (int pi = 0; pi < ub->num_preds; pi++) {
        int p = ub->preds[pi];
        if (p >= 0 && p < nb && cfg->dom_tin[p] >= 0 && !in_loop[p]) {
          in_loop[p] = 1;
          wl[nwl++] = p;
        }
      }
    }

    int *blocks = tcc_malloc(sizeof(int) * (size_t)nb);
    int nblocks = slicm_collect_dom_order(cfg, h, in_loop, blocks, wl);
    loops[nl].header = h;
    loops[nl].nblocks = nblocks;
    loops[nl].blocks = blocks;
    loops[nl].in_loop = in_loop;
    nl++;
  }

  for (int i = 1; i < nl; i++) {
    SsaNaturalLoop cur = loops[i];
    int j = i - 1;
    while (j >= 0 && loops[j].nblocks > cur.nblocks) {
      loops[j + 1] = loops[j];
      j--;
    }
    loops[j + 1] = cur;
  }

  tcc_free(wl);
  tcc_free(is_header);
  *out_loops = loops;
  return nl;
}

static void slicm_free_loops(SsaNaturalLoop *loops, int nl)
{
  for (int i = 0; i < nl; i++) {
    tcc_free(loops[i].blocks);
    tcc_free(loops[i].in_loop);
  }
  tcc_free(loops);
}

static int slicm_loop_has_vla_or_bad_entry(TCCIRState *ir, IRCFG *cfg, const SsaNaturalLoop *lp)
{
  for (int lb = 0; lb < lp->nblocks; lb++) {
    const IRBasicBlock *bb = &cfg->blocks[lp->blocks[lb]];
    for (int ii = bb->start_idx; ii < bb->end_idx; ii++) {
      TccIrOp op = ir->compact_instructions[ii].op;
      if (op == TCCIR_OP_VLA_ALLOC || op == TCCIR_OP_VLA_SP_SAVE || op == TCCIR_OP_VLA_SP_RESTORE)
        return 1;
    }
  }
  if (ir->func_has_asm_goto) {
    for (int b = 0; b < cfg->num_blocks; b++) {
      if (lp->in_loop[b])
        continue;
      for (int ii = cfg->blocks[b].start_idx; ii < cfg->blocks[b].end_idx; ii++) {
        IRQuadCompact *q = &ir->compact_instructions[ii];
        if (q->op != TCCIR_OP_INLINE_ASM)
          continue;
        for (int k = 0, t; (t = tcc_ir_asm_goto_target(ir, q, k)) >= 0; k++)
          if (t < cfg->num_instrs && lp->in_loop[cfg->instr_to_block[t]])
            return 1;
      }
    }
  }
  return 0;
}

static int slicm_operand_is_invariant(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                      const SsaLicmVregSet *addr_taken,
                                      const uint16_t *def_totals, int may_clobber,
                                      const uint8_t *is_inv, SsaLicmSlotCtx *slot_ctx,
                                      IROperand op)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  int tag = irop_get_tag(op);

  if (op.is_lval || irop_op_is_lval(op)) {
    if (slicm_is_direct_slot_read(ir, op))
      return slicm_slot_read_is_invariant(ctx, lp, op, slot_ctx);
    int32_t vr = irop_get_vreg(op);
    if (vr >= 0 && irop_is_local(op) && !irop_is_llocal(op) &&
        TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_VAR &&
        !tcc_ir_access_is_volatile(ir, op) && !slicm_is_volatile_vreg(ir, vr) &&
        !slicm_is_addr_taken(ir, addr_taken, vr) &&
        !slicm_var_written_in_loop(ir, cfg, lp, vr))
      return 1;
    return 0;
  }

  if (tag == IROP_TAG_IMM32 || tag == IROP_TAG_I64 ||
      tag == IROP_TAG_F32 || tag == IROP_TAG_F64 ||
      tag == IROP_TAG_SYMREF)
    return 1;
  if (tag == IROP_TAG_STACKOFF)
    return 1;

  int32_t vr = irop_get_vreg(op);
  if (vr < 0)
    return 0;
  int vt = TCCIR_DECODE_VREG_TYPE(vr);

  if (vt == TCCIR_VREG_TYPE_TEMP) {
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    if (!vi || ssa_opt_def_total(vi) != 1)
      return 0;
    if (vi->def_phi_block >= 0)
      return !lp->in_loop[vi->def_phi_block];
    if (vi->def_instr < 0 || vi->def_instr >= cfg->num_instrs)
      return 0;
    int db = cfg->instr_to_block[vi->def_instr];
    if (!lp->in_loop[db])
      return 1;
    return is_inv[vi->def_instr] != 0;
  }

  if (vt == TCCIR_VREG_TYPE_PARAM) {
    if (slicm_is_volatile_vreg(ir, vr))
      return 0;
    int dk = slicm_vset_key(vr, addr_taken->stride);
    if (dk < 0 || def_totals[dk] != 0)
      return 0;
    if (slicm_is_addr_taken(ir, addr_taken, vr) && may_clobber)
      return 0;
    return 1;
  }

  if (vt == TCCIR_VREG_TYPE_VAR) {
    if (irop_is_local(op))
      return 1;
    if (slicm_is_volatile_vreg(ir, vr))
      return 0;
    if (slicm_var_written_in_loop(ir, cfg, lp, vr))
      return 0;
    if (slicm_is_addr_taken(ir, addr_taken, vr) && may_clobber)
      return 0;
    return 1;
  }

  return 0;
}

/* Check whether a standalone `LOAD` or `LOAD_INDEXED` (not already claimed by
 * constant-offset FPH, e.g. variable-index `a[i_outer]`) has loop-invariant
 * address/index operands and no aliasing write in `lp`. */
static int slicm_q_is_hoistable_general_load(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                             const SsaLicmVregSet *addr_taken,
                                             const uint16_t *def_totals, int may_clobber,
                                             const SsaGLHWrites *gwrites,
                                             const struct YfAlias *ya,
                                             const uint8_t *is_inv, SsaLicmSlotCtx *slot_ctx,
                                             IRQuadCompact *q)
{
  TCCIRState *ir = ctx->ir;
  if (q->op != TCCIR_OP_LOAD && q->op != TCCIR_OP_LOAD_INDEXED)
    return 0;
  if (tcc_ir_instr_access_is_volatile(ir, q))
    return 0;
  IROperand d = tcc_ir_op_get_dest(ir, q);
  if (!slicm_is_plain_reg(d) || irop_get_btype(d) == IROP_BTYPE_STRUCT || irop_is_ldouble(d))
    return 0;

  IROperand s1 = tcc_ir_op_get_src1(ir, q);
  if (tcc_ir_access_is_volatile(ir, s1) || s1.is_complex || irop_is_ldouble(s1) ||
      irop_is_local(s1) || irop_is_llocal(s1))
    return 0;

  if (q->op == TCCIR_OP_LOAD) {
    if (!s1.is_lval || irop_is_sym(s1) || irop_get_tag(s1) != IROP_TAG_VREG)
      return 0;
    IROperand base_val = s1;
    base_val.is_lval = 0;
    if (!slicm_operand_is_invariant(ctx, lp, addr_taken, def_totals, may_clobber, is_inv, slot_ctx, base_val))
      return 0;
    if (!may_clobber)
      return 1;
    int32_t root;
    int64_t off;
    if (ya && slicm_fph_strip(ctx, lp, addr_taken, irop_get_vreg(s1), 4, 0, &root, &off) &&
        slicm_yf_root_unclobbered(ctx, lp, addr_taken, ya, root))
      return 1;
    return 0;
  }

  /* TCCIR_OP_LOAD_INDEXED */
  if (s1.is_lval)
    return 0;
  IROperand s2 = tcc_ir_op_get_src2(ir, q);
  IROperand sc = tcc_ir_op_get_scale(ir, q);
  if (!irop_is_none(sc) && (irop_get_tag(sc) != IROP_TAG_IMM32 || irop_is_sym(sc) || sc.is_lval))
    return 0;
  if (!slicm_operand_is_invariant(ctx, lp, addr_taken, def_totals, may_clobber, is_inv, slot_ctx, s1) ||
      !slicm_operand_is_invariant(ctx, lp, addr_taken, def_totals, may_clobber, is_inv, slot_ctx, s2))
    return 0;

  if (!may_clobber)
    return 1;

  if (irop_get_tag(s1) == IROP_TAG_SYMREF && !irop_is_local(s1)) {
    IRPoolSymref *sr = irop_get_symref_ex(ir, s1);
    if (sr && sr->sym && !sr->sym->a.weak && !(sr->sym->type.t & VT_VOLATILE) &&
        !slicm_gwrites_sym(gwrites, sr->sym))
      return 1;
  }
  if (ya && irop_get_tag(s1) == IROP_TAG_VREG && irop_get_vreg(s1) >= 0) {
    int32_t root;
    int64_t off;
    if (slicm_fph_strip(ctx, lp, addr_taken, irop_get_vreg(s1), 4, 0, &root, &off) &&
        slicm_yf_root_unclobbered(ctx, lp, addr_taken, ya, root))
      return 1;
  }
  return 0;
}

static int slicm_find_compute_and_general_loads(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                                const SsaLicmVregSet *addr_taken,
                                                const uint16_t *def_totals,
                                                int may_clobber,
                                                const SsaGLHWrites *gwrites,
                                                const struct YfAlias *ya,
                                                const uint8_t *runs_every_trip,
                                                const uint8_t *runs_after_hdr,
                                                int guard_ok,
                                                const uint8_t *claimed_fph,
                                                uint8_t *is_inv,
                                                int *cand_out, int *need_guard)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  SsaLicmSlotCtx slot_ctx;
  slot_ctx.writes_frame = -1;
  slot_ctx.n = 0;

  int ncand = 0;
  for (int lb = 0; lb < lp->nblocks; lb++) {
    int bi = lp->blocks[lb];
    const IRBasicBlock *bb = &cfg->blocks[bi];
    for (int ii = bb->start_idx; ii < bb->end_idx; ii++) {
      if (claimed_fph[ii])
        continue;
      IRQuadCompact *q = &ir->compact_instructions[ii];
      if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest)
        continue;

      IROperand d = tcc_ir_op_get_dest(ir, q);
      if (!irop_dest_defines_vreg(d))
        continue;
      int32_t dvr = irop_get_vreg(d);
      if (dvr < 0)
        continue;
      int dt = TCCIR_DECODE_VREG_TYPE(dvr);
      if (dt == TCCIR_VREG_TYPE_TEMP) {
        IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, dvr);
        if (!dvi || ssa_opt_def_total(dvi) != 1 || dvi->def_instr != ii)
          continue;
        /* Never hoist an inner loop's PHI initializer (`T <-- init [ASSIGN]`)
         * out of an enclosing loop: SSA deconstruction coalesces `T` with the
         * inner PHI in place, whereas hoisting `T` keeps `T` live across the
         * outer loop, forces an extra copy on inner-loop entry, and hides
         * constant IV initializers from IV strength reduction. */
        if (q->op == TCCIR_OP_ASSIGN) {
          int feeds_loop_phi = 0;
          for (int u = 0; u < dvi->use_count; u++) {
            if (dvi->uses[u].kind == SSA_USE_PHI &&
                dvi->uses[u].idx >= 0 && dvi->uses[u].idx < cfg->num_blocks &&
                lp->in_loop[dvi->uses[u].idx]) {
              feeds_loop_phi = 1;
              break;
            }
          }
          if (feeds_loop_phi)
            continue;
        }
      } else if (dt == TCCIR_VREG_TYPE_VAR) {
        int dk = slicm_vset_key(dvr, addr_taken->stride);
        if (dk < 0 || def_totals[dk] != 1 ||
            slicm_is_volatile_vreg(ir, dvr) ||
            slicm_is_addr_taken(ir, addr_taken, dvr))
          continue;
      } else {
        continue;
      }

      int is_spec = slicm_q_is_speculatable_compute(ir, addr_taken, q);
      int is_div = !is_spec && slicm_op_is_trapping_div(q->op);
      int is_gload = 0;

      if (!is_spec && !is_div) {
        if (dt != TCCIR_VREG_TYPE_TEMP)
          continue;
        if (!runs_every_trip[bi] && !(guard_ok && runs_after_hdr[bi]))
          continue;
        if (slicm_has_may_not_return_before(ir, cfg, lp, bi, ii))
          continue;
        if (!slicm_q_is_hoistable_general_load(ctx, lp, addr_taken, def_totals, may_clobber,
                                               gwrites, ya, is_inv, &slot_ctx, q))
          continue;
        is_gload = 1;
      } else if (is_div && !slicm_div_cannot_trap(ir, q)) {
        if (!runs_every_trip[bi] || slicm_has_may_not_return_before(ir, cfg, lp, bi, ii))
          continue;
      }

      if (!is_gload) {
        int n_sides = tcc_ir_op_is_mac(q->op) ? 3 : 2;
        int all_inv = 1;
        for (int s = 0; s < n_sides && all_inv; s++) {
          if (s == 0 && !irop_config[q->op].has_src1)
            continue;
          if (s == 1 && !irop_config[q->op].has_src2)
            continue;
          IROperand sop = (s == 2) ? tcc_ir_op_get_accum(ir, q) : tcc_ir_op_get_src1_or_2(ir, q, s != 0);
          if (!slicm_operand_is_invariant(ctx, lp, addr_taken, def_totals, may_clobber,
                                          is_inv, &slot_ctx, sop))
            all_inv = 0;
        }
        if (!all_inv)
          continue;
      } else if (!runs_every_trip[bi]) {
        *need_guard = 1;
      }

      is_inv[ii] = 1;
      cand_out[ncand++] = ii;
    }
  }
  return ncand;
}

/* ============================================================================
 * Register Pressure Budget & Profitability Filtering
 * ============================================================================ */

static int32_t slicm_counted_vreg(const TCCIRState *ir, IROperand op)
{
  if (irop_is_none(op) || !irop_has_vreg(op) || irop_is_immediate(op))
    return -1;
  int32_t vr = irop_get_vreg(op);
  if (vr < 0)
    return -1;
  int t = TCCIR_DECODE_VREG_TYPE(vr);
  int p = TCCIR_DECODE_VREG_POSITION(vr);
  if (p < 0 || vr != TCCIR_ENCODE_VREG(t, p))
    return -1;
  switch (t) {
  case TCCIR_VREG_TYPE_VAR:
    return p < ir->next_local_variable ? vr : -1;
  case TCCIR_VREG_TYPE_TEMP:
    return p < ir->next_temporary_variable ? vr : -1;
  case TCCIR_VREG_TYPE_PARAM:
    return p < ir->next_parameter ? vr : -1;
  default:
    return -1;
  }
}

static int slicm_estimate_loop_budget(const TCCIRState *ir, const IRCFG *cfg, const SsaNaturalLoop *lp)
{
  int total_regs = (tcc_state && tcc_state->registers_for_allocator > 0)
                       ? tcc_state->registers_for_allocator
                       : 11;

#define SLICM_WINDOW_SIZE 8
  int32_t window_buf[SLICM_WINDOW_SIZE][3];
  int32_t set_vr[3 * SLICM_WINDOW_SIZE];
  int set_n[3 * SLICM_WINDOW_SIZE], nset = 0;
  int window_head = 0, window_fill = 0, max_pressure = 0;

  for (int lb = 0; lb < lp->nblocks; lb++) {
    const IRBasicBlock *bb = &cfg->blocks[lp->blocks[lb]];
    for (int i = bb->start_idx; i < bb->end_idx; i++) {
      const IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP)
        continue;
      if (window_fill == SLICM_WINDOW_SIZE) {
        for (int j = 0; j < 3; j++) {
          int32_t vr = window_buf[window_head][j];
          if (vr < 0)
            continue;
          for (int k = 0; k < nset; k++) {
            if (set_vr[k] == vr) {
              if (--set_n[k] == 0) {
                set_vr[k] = set_vr[nset - 1];
                set_n[k] = set_n[nset - 1];
                nset--;
              }
              break;
            }
          }
        }
        window_head = (window_head + 1) % SLICM_WINDOW_SIZE;
        window_fill--;
      }

      int slot = (window_head + window_fill) % SLICM_WINDOW_SIZE;
      IROperand ops[3];
      ops[0] = irop_config[q->op].has_dest ? tcc_ir_op_get_dest((TCCIRState *)ir, (IRQuadCompact *)q) : IROP_NONE;
      ops[1] = irop_config[q->op].has_src1 ? tcc_ir_op_get_src1((TCCIRState *)ir, (IRQuadCompact *)q) : IROP_NONE;
      ops[2] = irop_config[q->op].has_src2 ? tcc_ir_op_get_src2((TCCIRState *)ir, (IRQuadCompact *)q) : IROP_NONE;
      for (int j = 0; j < 3; j++) {
        int32_t vr = slicm_counted_vreg(ir, ops[j]);
        if (vr >= 0) {
          int k = 0;
          while (k < nset && set_vr[k] != vr)
            k++;
          if (k == nset) {
            set_vr[nset] = vr;
            set_n[nset++] = 0;
          }
          set_n[k]++;
        }
        window_buf[slot][j] = vr;
      }
      window_fill++;
      if (nset > max_pressure)
        max_pressure = nset;
    }
  }
#undef SLICM_WINDOW_SIZE

  if (max_pressure < 3)
    max_pressure = 3;
  int budget = total_regs - ir->parameters_count - max_pressure;
  if (budget < 1)
    budget = 1;
  return budget;
}

static SsaLoopBudget *slicm_get_loop_budget(SsaLoopBudget **arr, int *n, int *cap,
                                            const TCCIRState *ir, const IRCFG *cfg,
                                            const SsaNaturalLoop *lp)
{
  for (int i = 0; i < *n; i++) {
    if ((*arr)[i].header == lp->header)
      return &(*arr)[i];
  }
  if (*n >= *cap) {
    *cap = *cap ? (*cap * 2) : 8;
    *arr = tcc_realloc(*arr, sizeof(SsaLoopBudget) * (size_t)(*cap));
  }
  SsaLoopBudget *e = &(*arr)[(*n)++];
  memset(e, 0, sizeof(*e));
  e->header = lp->header;
  e->max_hoist = slicm_estimate_loop_budget(ir, cfg, lp);
  return e;
}

static int slicm_sole_reader_of_sources(IRSSAOptCtx *ctx, int idx)
{
  TCCIRState *ir = ctx->ir;
  IRQuadCompact *q = &ir->compact_instructions[idx];
  int nsrc = 0;
  int n_sides = tcc_ir_op_is_mac(q->op) ? 3 : 2;

  for (int side = 0; side < n_sides; side++) {
    if (side == 0 && !irop_config[q->op].has_src1)
      continue;
    if (side == 1 && !irop_config[q->op].has_src2)
      continue;
    IROperand s = (side == 2) ? tcc_ir_op_get_accum(ir, q) : tcc_ir_op_get_src1_or_2(ir, q, side != 0);
    if (irop_is_immediate(s) || irop_get_tag(s) == IROP_TAG_SYMREF)
      continue;
    if (!slicm_is_plain_reg(s))
      return 0;
    int32_t vr = irop_get_vreg(s);
    nsrc++;
    if (TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP) {
      IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
      if (!vi || vi->use_count != 1 || vi->uses[0].kind != SSA_USE_INSTR || vi->uses[0].idx != idx)
        return 0;
      continue;
    }
    for (int i = 0; i < ir->next_instruction_index; i++) {
      if (i == idx)
        continue;
      IRQuadCompact *o = &ir->compact_instructions[i];
      if (o->op == TCCIR_OP_NOP)
        continue;
      IROperand ops[4];
      int n = slicm_quad_operands(ir, i, ops);
      for (int k = 0; k < n; k++)
        if (irop_has_vreg(ops[k]) && !irop_is_immediate(ops[k]) && irop_get_vreg(ops[k]) == vr)
          return 0;
    }
  }
  return nsrc > 0;
}

static void slicm_cand_use_stats(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                 const uint8_t *is_inv, int def_idx, int32_t dvr,
                                 int *out_in_loop_uses, int *out_all_in_loop_inv)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  int lu = 0, all_inv = 1;

  if (TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP) {
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, dvr);
    if (vi) {
      for (int u = 0; u < vi->use_count; u++) {
        if (vi->uses[u].kind == SSA_USE_PHI) {
          int pb = vi->uses[u].idx;
          if (pb >= 0 && pb < cfg->num_blocks && lp->in_loop[pb]) {
            lu++;
            all_inv = 0;
          }
        } else {
          int uidx = vi->uses[u].idx;
          if (uidx >= 0 && uidx < cfg->num_instrs && lp->in_loop[cfg->instr_to_block[uidx]]) {
            lu++;
            if (!is_inv[uidx])
              all_inv = 0;
          }
        }
      }
    }
  } else {
    for (int lb = 0; lb < lp->nblocks; lb++) {
      const IRBasicBlock *bb = &cfg->blocks[lp->blocks[lb]];
      for (int ii = bb->start_idx; ii < bb->end_idx; ii++) {
        if (ii == def_idx)
          continue;
        IRQuadCompact *q = &ir->compact_instructions[ii];
        if (q->op == TCCIR_OP_NOP)
          continue;
        IROperand ops[4];
        int n = slicm_quad_operands(ir, ii, ops);
        int start_k = (irop_config[q->op].has_dest && !ops[0].is_lval) ? 1 : 0;
        for (int k = start_k; k < n; k++) {
          if (irop_has_vreg(ops[k]) && !irop_is_immediate(ops[k]) && irop_get_vreg(ops[k]) == dvr) {
            lu++;
            if (!is_inv[ii])
              all_inv = 0;
            break;
          }
        }
      }
    }
  }

  *out_in_loop_uses = lu;
  *out_all_in_loop_inv = (lu > 0 && all_inv);
}

static int slicm_def_has_use_outside_trial(IRSSAOptCtx *ctx, const int *instr_to_cand,
                                           const uint8_t *trial, int def_idx, int32_t dvr)
{
  TCCIRState *ir = ctx->ir;
  if (TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP) {
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, dvr);
    if (!vi || vi->use_count == 0)
      return 0;
    for (int u = 0; u < vi->use_count; u++) {
      if (vi->uses[u].kind == SSA_USE_PHI)
        return 1;
      int uidx = vi->uses[u].idx;
      int ck = (uidx >= 0 && uidx < ir->next_instruction_index) ? instr_to_cand[uidx] : -1;
      if (ck < 0 || !trial[ck])
        return 1;
    }
    return 0;
  }
  for (int i = 0; i < ir->next_instruction_index; i++) {
    if (i == def_idx)
      continue;
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    IROperand ops[4];
    int n = slicm_quad_operands(ir, i, ops);
    int start_k = (irop_config[q->op].has_dest && !ops[0].is_lval) ? 1 : 0;
    for (int k = start_k; k < n; k++) {
      if (irop_has_vreg(ops[k]) && !irop_is_immediate(ops[k]) && irop_get_vreg(ops[k]) == dvr) {
        int ck = instr_to_cand[i];
        if (ck < 0 || !trial[ck])
          return 1;
      }
    }
  }
  return 0;
}

static int slicm_filter_candidates(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                   const SsaLicmVregSet *addr_taken,
                                   const uint8_t *claimed_fph,
                                   uint8_t *is_inv,
                                   int *cand, int ncand,
                                   int rem_budget, int *out_budget_used)
{
  *out_budget_used = 0;
  if (ncand <= 0 || rem_budget <= 0) {
    for (int k = 0; k < ncand; k++)
      is_inv[cand[k]] = 0;
    return 0;
  }

  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const int nb = cfg->num_blocks;
  const int n_ins = ir->next_instruction_index;

  int *exits = tcc_malloc(sizeof(int) * (size_t)lp->nblocks);
  int nexits = 0, has_call = 0;
  for (int lb = 0; lb < lp->nblocks; lb++) {
    int b = lp->blocks[lb];
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int si = 0; si < bb->num_succs; si++) {
      int sb = bb->succs[si];
      if (sb < 0 || sb >= nb || !lp->in_loop[sb]) {
        exits[nexits++] = b;
        break;
      }
    }
    for (int ii = bb->start_idx; ii < bb->end_idx && !has_call; ii++) {
      IRQuadCompact *q = &ir->compact_instructions[ii];
      if (q->op == TCCIR_OP_NOP)
        continue;
      if (ir_op_has(q->op, IR_HZ_CALL | IR_HZ_ASM | IR_HZ_NONLOCAL) ||
          (q->op == TCCIR_OP_BLOCK_COPY &&
           (int)tcc_ir_op_src2_imm(ir, q) >= TCCIR_BLOCK_COPY_MEMCPY_MIN_BYTES))
        has_call = 1;
    }
  }

  uint8_t *dom_exits = tcc_mallocz((size_t)nb);
  for (int lb = 0; nexits > 0 && lb < lp->nblocks; lb++) {
    int b = lp->blocks[lb];
    int ok = 1;
    for (int ei = 0; ei < nexits && ok; ei++)
      ok = tcc_ir_cfg_dominates(cfg, b, exits[ei]);
    dom_exits[b] = (uint8_t)ok;
  }
  tcc_free(exits);

  int *instr_to_cand = tcc_malloc(sizeof(int) * (size_t)n_ins);
  for (int i = 0; i < n_ins; i++)
    instr_to_cand[i] = -1;
  for (int k = 0; k < ncand; k++)
    instr_to_cand[cand[k]] = k;

  int *in_loop_uses = tcc_mallocz(sizeof(int) * (size_t)ncand);
  uint8_t *all_uses_inv = tcc_mallocz((size_t)ncand);
  uint8_t *sole_reader = tcc_mallocz((size_t)ncand);
  uint8_t *feeds_chain = tcc_mallocz((size_t)ncand);
  uint8_t *multi_use_chain = tcc_mallocz((size_t)ncand);
  int32_t *dest_vrs = tcc_malloc(sizeof(int32_t) * (size_t)ncand);

  for (int k = 0; k < ncand; k++) {
    int ii = cand[k];
    IRQuadCompact *q = &ir->compact_instructions[ii];
    dest_vrs[k] = tcc_ir_op_dest_vreg(ir, q);
    int lu = 0, ainv = 0;
    slicm_cand_use_stats(ctx, lp, is_inv, ii, dest_vrs[k], &lu, &ainv);
    in_loop_uses[k] = lu;
    all_uses_inv[k] = (uint8_t)ainv;
    sole_reader[k] = (uint8_t)slicm_sole_reader_of_sources(ctx, ii);
    if (lu >= 2)
      multi_use_chain[k] = 1;

    int n_sides = tcc_ir_op_is_mac(q->op) ? 3 : 2;
    for (int s = 0; s < n_sides; s++) {
      if (s == 0 && !irop_config[q->op].has_src1)
        continue;
      if (s == 1 && !irop_config[q->op].has_src2)
        continue;
      IROperand sop = (s == 2) ? tcc_ir_op_get_accum(ir, q) : tcc_ir_op_get_src1_or_2(ir, q, s != 0);
      if (!irop_has_vreg(sop) || irop_is_immediate(sop))
        continue;
      int32_t svr = irop_get_vreg(sop);
      if (svr >= 0 && TCCIR_DECODE_VREG_TYPE(svr) == TCCIR_VREG_TYPE_TEMP) {
        IRSSAVregInfo *svi = ssa_opt_vinfo(ctx, svr);
        if (svi && svi->def_instr >= 0 && svi->def_instr < n_ins) {
          int pk = instr_to_cand[svi->def_instr];
          if (pk >= 0 && pk < k && in_loop_uses[pk] == 1)
            feeds_chain[k] = 1;
        }
      }
    }
  }

  for (int k = ncand - 1; k >= 0; k--) {
    if (!multi_use_chain[k])
      continue;
    IRQuadCompact *q = &ir->compact_instructions[cand[k]];
    int n_sides = tcc_ir_op_is_mac(q->op) ? 3 : 2;
    for (int s = 0; s < n_sides; s++) {
      if (s == 0 && !irop_config[q->op].has_src1)
        continue;
      if (s == 1 && !irop_config[q->op].has_src2)
        continue;
      IROperand sop = (s == 2) ? tcc_ir_op_get_accum(ir, q) : tcc_ir_op_get_src1_or_2(ir, q, s != 0);
      if (!irop_has_vreg(sop) || irop_is_immediate(sop))
        continue;
      int32_t svr = irop_get_vreg(sop);
      if (svr >= 0 && TCCIR_DECODE_VREG_TYPE(svr) == TCCIR_VREG_TYPE_TEMP) {
        IRSSAVregInfo *svi = ssa_opt_vinfo(ctx, svr);
        if (svi && svi->def_instr >= 0 && svi->def_instr < n_ins) {
          int pk = instr_to_cand[svi->def_instr];
          if (pk >= 0 && pk < k && in_loop_uses[pk] == 1)
            multi_use_chain[pk] = 1;
        }
      }
    }
  }

  uint8_t *node_ok = tcc_mallocz((size_t)ncand);
  uint8_t *can_root = tcc_mallocz((size_t)ncand);
  for (int k = 0; k < ncand; k++) {
    int ii = cand[k];
    int bi = cfg->instr_to_block[ii];
    IRQuadCompact *q = &ir->compact_instructions[ii];
    int is_spec = slicm_q_is_speculatable_compute(ir, addr_taken, q);
    if (is_spec && has_call && !multi_use_chain[k] && !sole_reader[k])
      continue;
    int root_ok = 1;
    if (is_spec && !dom_exits[bi]) {
      if (in_loop_uses[k] < 2 && !feeds_chain[k] && !sole_reader[k]) {
        if (!all_uses_inv[k])
          continue;
        root_ok = 0;
      }
    }
    node_ok[k] = 1;
    can_root[k] = (uint8_t)root_ok;
  }

  uint8_t *keep = tcc_mallocz((size_t)ncand);
  uint8_t *trial = tcc_mallocz((size_t)ncand);
  int *wl = tcc_malloc(sizeof(int) * (size_t)ncand);
  int cur_live_out = 0;

  for (int k = 0; k < ncand; k++) {
    if (!can_root[k] || keep[k])
      continue;
    memcpy(trial, keep, (size_t)ncand);
    trial[k] = 1;
    int sp = 0, deps_ok = 1;
    wl[sp++] = k;

    while (sp > 0 && deps_ok) {
      int cur = wl[--sp];
      IRQuadCompact *q = &ir->compact_instructions[cand[cur]];
      int n_sides = tcc_ir_op_is_mac(q->op) ? 3 : 2;
      for (int s = 0; s < n_sides && deps_ok; s++) {
        if (s == 0 && !irop_config[q->op].has_src1)
          continue;
        if (s == 1 && !irop_config[q->op].has_src2)
          continue;
        IROperand sop = (s == 2) ? tcc_ir_op_get_accum(ir, q) : tcc_ir_op_get_src1_or_2(ir, q, s != 0);
        if (!irop_has_vreg(sop) || irop_is_immediate(sop))
          continue;
        int32_t svr = irop_get_vreg(sop);
        if (svr < 0 || TCCIR_DECODE_VREG_TYPE(svr) != TCCIR_VREG_TYPE_TEMP)
          continue;
        IRSSAVregInfo *svi = ssa_opt_vinfo(ctx, svr);
        if (!svi || svi->def_instr < 0 || svi->def_instr >= n_ins)
          continue;
        int db = cfg->instr_to_block[svi->def_instr];
        if (!lp->in_loop[db])
          continue;
        if (claimed_fph[svi->def_instr])
          continue;
        int pk = instr_to_cand[svi->def_instr];
        if (pk < 0 || pk >= cur || !node_ok[pk]) {
          deps_ok = 0;
          break;
        }
        if (!trial[pk]) {
          trial[pk] = 1;
          wl[sp++] = pk;
        }
      }
    }
    if (!deps_ok)
      continue;

    int lo = 0;
    for (int j = 0; j <= k && lo <= rem_budget; j++) {
      if (trial[j] && slicm_def_has_use_outside_trial(ctx, instr_to_cand, trial, cand[j], dest_vrs[j]))
        lo++;
    }
    if (lo <= rem_budget) {
      memcpy(keep, trial, (size_t)ncand);
      cur_live_out = lo;
    }
  }

  int w = 0;
  for (int k = 0; k < ncand; k++) {
    if (keep[k])
      cand[w++] = cand[k];
    else
      is_inv[cand[k]] = 0;
  }

  *out_budget_used = cur_live_out;

  tcc_free(wl);
  tcc_free(trial);
  tcc_free(keep);
  tcc_free(can_root);
  tcc_free(node_ok);
  tcc_free(dest_vrs);
  tcc_free(multi_use_chain);
  tcc_free(feeds_chain);
  tcc_free(sole_reader);
  tcc_free(all_uses_inv);
  tcc_free(in_loop_uses);
  tcc_free(instr_to_cand);
  tcc_free(dom_exits);
  return w;
}

static int slicm_phi_has_out_of_loop_use(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp, int32_t pvr)
{
  IRCFG *cfg = ctx->cfg;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, pvr);
  if (!vi)
    return 0;
  for (int u = 0; u < vi->use_count; u++) {
    if (vi->uses[u].kind == SSA_USE_PHI) {
      int pb = vi->uses[u].idx;
      if (pb >= 0 && pb < cfg->num_blocks && !lp->in_loop[pb])
        return 1;
    } else {
      int uidx = vi->uses[u].idx;
      if (uidx >= 0 && uidx < cfg->num_instrs && !lp->in_loop[cfg->instr_to_block[uidx]])
        return 1;
    }
  }
  return 0;
}

static void slicm_push_guard_repair(SsaGuardRepair **arr, int *n, int *cap,
                                    int32_t phi_vr, int32_t copy_vr, int32_t entry_vr)
{
  if (*n >= *cap) {
    int nc = (*cap <= 0) ? 8 : (*cap * 2);
    *arr = tcc_realloc(*arr, sizeof(SsaGuardRepair) * (size_t)nc);
    *cap = nc;
  }
  (*arr)[*n].phi_vr = phi_vr;
  (*arr)[*n].copy_vr = copy_vr;
  (*arr)[*n].entry_vr = entry_vr;
  (*n)++;
}

static int slicm_hoist_one_loop(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                const SsaLicmVregSet *addr_taken,
                                const uint16_t *def_totals,
                                const struct YfAlias *ya,
                                SsaLoopBudget *budget,
                                uint8_t *is_inv, uint8_t *claimed_fph,
                                int *cand, int *edit_open,
                                SsaGuardRepair **repairs, int *nrepairs, int *cap_repairs)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  if (slicm_loop_has_vla_or_bad_entry(ir, cfg, lp))
    return 0;

  int may_clobber = 0;
  for (int lb = 0; lb < lp->nblocks && !may_clobber; lb++) {
    const IRBasicBlock *bb = &cfg->blocks[lp->blocks[lb]];
    for (int ii = bb->start_idx; ii < bb->end_idx && !may_clobber; ii++)
      may_clobber = slicm_q_may_clobber_memory(ir, &ir->compact_instructions[ii], addr_taken);
  }

  uint8_t *runs_every_trip = tcc_mallocz((size_t)cfg->num_blocks);
  uint8_t *runs_after_hdr = tcc_mallocz((size_t)cfg->num_blocks);
  slicm_compute_exec_levels(ctx, lp, runs_every_trip, runs_after_hdr);

  SsaHeaderGuard guard;
  memset(&guard, 0, sizeof(guard));
  int guard_ok = budget->has_guard ? 1 : slicm_header_is_bare_test(ctx, lp, &guard);
  int need_guard_fph = 0, need_guard_cand = 0;

  SsaGLHWrites gwrites;
  slicm_collect_global_writes(ctx, lp, addr_taken, &gwrites);

  SsaGLHCand glh_cands[GLH_MAX_PER_LOOP];
  SsaGLHOcc *glh_occs = NULL;
  int nglh_occs = 0;
  int nglh = slicm_find_global_loads(ctx, lp, &gwrites,
                                     GLH_MAX_PER_LOOP - budget->glh_used,
                                     glh_cands, &glh_occs, &nglh_occs);

  SsaFPHLoc fph_locs[FPH_MAX_PER_LOOP];
  int nfph = slicm_find_field_ptr_loads(ctx, lp, addr_taken, runs_every_trip, runs_after_hdr,
                                        guard_ok, ya, FPH_MAX_PER_LOOP - budget->fph_used,
                                        fph_locs, claimed_fph, is_inv, &need_guard_fph);
  int nfph_alive = 0;
  for (int c = 0; c < nfph; c++)
    nfph_alive += fph_locs[c].alive;

  int ncand = slicm_find_compute_and_general_loads(ctx, lp, addr_taken, def_totals,
                                                   may_clobber, &gwrites, ya,
                                                   runs_every_trip, runs_after_hdr,
                                                   guard_ok, claimed_fph, is_inv,
                                                   cand, &need_guard_cand);
  int cand_budget_used = 0;
  ncand = slicm_filter_candidates(ctx, lp, addr_taken, claimed_fph, is_inv,
                                  cand, ncand,
                                  budget->max_hoist - budget->compute_used,
                                  &cand_budget_used);

  int need_guard = need_guard_fph;
  if (!need_guard && need_guard_cand) {
    for (int k = 0; k < ncand; k++) {
      IRQuadCompact *kq = &ir->compact_instructions[cand[k]];
      if (!slicm_q_is_speculatable_compute(ir, addr_taken, kq) &&
          !slicm_op_is_trapping_div(kq->op) &&
          !runs_every_trip[cfg->instr_to_block[cand[k]]]) {
        need_guard = 1;
        break;
      }
    }
  }

  int total_actions = nglh + nfph_alive + ncand;
  if (total_actions <= 0) {
    tcc_free(glh_occs);
    tcc_free(runs_after_hdr);
    tcc_free(runs_every_trip);
    return 0;
  }

  if (!*edit_open) {
    ssa_edit_begin(ctx);
    *edit_open = 1;
  }

  /* Collect all instruction indices that `ssa_edit_open_preheader` must remap
   * if `lp->header == 0` moves block 0's body to `h2`. */
  int max_remap = ncand + nglh_occs + nfph * (1 + FPH_MAX_OCC) + 1;
  int *remap = tcc_malloc(sizeof(int) * (size_t)max_remap);
  int nr = 0;
  for (int k = 0; k < ncand; k++)
    remap[nr++] = cand[k];
  for (int k = 0; k < nglh_occs; k++)
    remap[nr++] = glh_occs[k].idx;
  for (int c = 0; c < nfph; c++) {
    if (!fph_locs[c].alive)
      continue;
    if (fph_locs[c].form_a_idx >= 0)
      remap[nr++] = fph_locs[c].form_a_idx;
    for (int o = 0; o < fph_locs[c].n_occ; o++)
      remap[nr++] = fph_locs[c].occ[o].idx;
  }

  int actual_hdr = lp->header;
  int open_ph = ssa_edit_open_preheader(ctx, lp->header, &actual_hdr, remap, nr);
  if (open_ph >= 0 && actual_hdr != lp->header)
    budget->header = actual_hdr;
  if (open_ph < 0) {
    for (int lb = 0; lb < lp->nblocks; lb++) {
      const IRBasicBlock *bb = &cfg->blocks[lp->blocks[lb]];
      for (int ii = bb->start_idx; ii < bb->end_idx; ii++) {
        is_inv[ii] = 0;
        claimed_fph[ii] = 0;
      }
    }
    tcc_free(remap);
    tcc_free(glh_occs);
    tcc_free(runs_after_hdr);
    tcc_free(runs_every_trip);
    return 0;
  }

  /* Unpack remapped indices. */
  int rp = 0;
  for (int k = 0; k < ncand; k++)
    cand[k] = remap[rp++];
  for (int k = 0; k < nglh_occs; k++)
    glh_occs[k].idx = remap[rp++];
  for (int c = 0; c < nfph; c++) {
    if (!fph_locs[c].alive)
      continue;
    if (fph_locs[c].form_a_idx >= 0)
      fph_locs[c].form_a_idx = remap[rp++];
    for (int o = 0; o < fph_locs[c].n_occ; o++)
      fph_locs[c].occ[o].idx = remap[rp++];
  }
  tcc_free(remap);

  if (need_guard && !budget->has_guard) {
    if (guard.exit_blk >= 0) {
      for (const IRPhiNode *hphi = ctx->ssa->block_phis[lp->header]; hphi; hphi = hphi->next) {
        if (!slicm_phi_has_out_of_loop_use(ctx, lp, hphi->dest_vreg))
          continue;
        int32_t cvr = -1, evr = -1;
        if (ssa_edit_stage_hdr_phi_copy(ctx, open_ph, actual_hdr, hphi->dest_vreg, &cvr, &evr))
          slicm_push_guard_repair(repairs, nrepairs, cap_repairs, hphi->dest_vreg, cvr, evr);
      }
    }
    int guard_src_blk = (guard.test_blk == lp->header) ? actual_hdr : guard.test_blk;
    int gph = ssa_edit_guard_preheader(ctx, open_ph, actual_hdr, guard_src_blk,
                                       guard.cmp_op, guard.s1, guard.s2,
                                       guard.cmp_orig, guard.cmp_line,
                                       guard.exit_cond, guard.exit_blk, guard.jif_line);
    if (gph < 0) {
      /* Should not happen once slicm_header_is_bare_test succeeded; close open_ph safely. */
      ssa_edit_jump(ctx, actual_hdr);
      for (int lb = 0; lb < lp->nblocks; lb++) {
        const IRBasicBlock *bb = &cfg->blocks[lp->blocks[lb]];
        for (int ii = bb->start_idx; ii < bb->end_idx; ii++) {
          is_inv[ii] = 0;
          claimed_fph[ii] = 0;
        }
      }
      tcc_free(glh_occs);
      tcc_free(runs_after_hdr);
      tcc_free(runs_every_trip);
      return 0;
    }
    budget->has_guard = 1;
  }

  int hoisted_here = 0;
  int ngload = 0;

  /* 1. Emit hoisted global value loads (GLH) and rewrite in-loop consumers. */
  for (int c = 0; c < nglh; c++) {
    glh_cands[c].tmp = slicm_alloc_typed_temp(ctx, glh_cands[c].btype);
    IROperand dest = irop_make_vreg(glh_cands[c].tmp, glh_cands[c].btype);
    dest.is_unsigned = glh_cands[c].is_unsigned ? 1 : 0;
    ssa_edit_append(ctx, TCCIR_OP_LOAD, dest, glh_cands[c].src_op, IROP_NONE);
    hoisted_here++;
  }
  for (int k = 0; k < nglh_occs; k++) {
    int cid = glh_occs[k].cand_id;
    IROperand nv = irop_make_vreg(glh_cands[cid].tmp, glh_cands[cid].btype);
    nv.is_unsigned = glh_cands[cid].is_unsigned ? 1 : 0;
    slicm_rewrite_src(ctx, glh_occs[k].idx, glh_occs[k].side, nv);
  }

  /* 2. Emit hoisted field-pointer loads (FPH) and rewrite/NOP in-loop occurrences. */
  for (int c = 0; c < nfph; c++) {
    if (!fph_locs[c].alive)
      continue;
    int orig_idx = -1, line_num = 0;
    if (fph_locs[c].form_a_idx >= 0) {
      int aidx = fph_locs[c].form_a_idx;
      IRQuadCompact aq = ir->compact_instructions[aidx];
      orig_idx = aq.orig_index;
      line_num = (int)aq.line_num;
      IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, fph_locs[c].value);
      if (dvi && dvi->def_instr == aidx) {
        dvi->def_instr = -1;
        if (dvi->def_count > 0)
          dvi->def_count--;
      }
      ssa_opt_nop_instr(ctx, aidx);
    } else {
      fph_locs[c].value = slicm_alloc_typed_temp(ctx, fph_locs[c].bt);
    }

    IROperand ldest = irop_make_vreg(fph_locs[c].value, fph_locs[c].bt);
    ldest.is_unsigned = fph_locs[c].uns ? 1 : 0;
    int base_bt = fph_locs[c].src_op.is_lval ? (PTR_SIZE == 8 ? IROP_BTYPE_INT64 : IROP_BTYPE_INT32)
                                             : irop_get_btype(fph_locs[c].src_op);
    IROperand lbase = irop_make_vreg(fph_locs[c].root, base_bt);
    lbase.is_unsigned = fph_locs[c].src_op.is_unsigned;
    irop_carry_access_marks(&lbase, fph_locs[c].src_op);
    IROperand idx_imm = irop_make_imm32(0, (int32_t)fph_locs[c].off, IROP_BTYPE_INT32);
    IROperand scale_imm = irop_make_imm32(0, 0, IROP_BTYPE_INT32);

    int nidx = ssa_edit_append_slot3(ctx, TCCIR_OP_LOAD_INDEXED, ldest, lbase, idx_imm, scale_imm);
    ir->compact_instructions[nidx].line_num = line_num;
    if (orig_idx >= 0)
      tcc_ir_copy_orig_annotations(ir, orig_idx, ir->compact_instructions[nidx].orig_index);
    hoisted_here++;

    for (int o = 0; o < fph_locs[c].n_occ; o++) {
      int oidx = fph_locs[c].occ[o].idx;
      int oside = fph_locs[c].occ[o].side;
      IROperand nv = irop_make_vreg(fph_locs[c].value, fph_locs[c].bt);
      nv.is_unsigned = fph_locs[c].uns ? 1 : 0;
      if (oside == 2) {
        /* Duplicate Form A LOAD_INDEXED -> rewrite into ASSIGN dest <- hoisted value. */
        IRQuadCompact *oq = &ir->compact_instructions[oidx];
        IROperand odest = tcc_ir_op_get_dest(ir, oq);
        IROperand obase = tcc_ir_op_get_src1(ir, oq);
        if (irop_has_vreg(obase) && !irop_is_immediate(obase)) {
          IRSSAVregInfo *bvi = ssa_opt_vinfo(ctx, irop_get_vreg(obase));
          if (bvi)
            ssa_opt_remove_use_instr(bvi, oidx);
        }
        oq->op = TCCIR_OP_ASSIGN;
        tcc_ir_set_dest(ir, oidx, odest);
        tcc_ir_set_src1(ir, oidx, nv);
        IRSSAVregInfo *nvi = ssa_opt_vinfo(ctx, fph_locs[c].value);
        if (nvi)
          ssa_opt_add_use_instr(nvi, oidx);
      } else {
        slicm_rewrite_src(ctx, oidx, oside, nv);
      }
    }
  }

  /* 3. Move invariant computations, divisions, and general loads in dom order. */
  for (int k = 0; k < ncand; k++) {
    int cop = ir->compact_instructions[cand[k]].op;
    ngload += cop == TCCIR_OP_LOAD_INDEXED ||
              (cop == TCCIR_OP_LOAD && tcc_ir_op_get_src1(ir, &ir->compact_instructions[cand[k]]).is_lval);
    ssa_edit_move_instr(ctx, cand[k]);
    hoisted_here++;
  }

  ssa_edit_jump(ctx, actual_hdr);

  for (int lb = 0; lb < lp->nblocks; lb++) {
    const IRBasicBlock *bb = &cfg->blocks[lp->blocks[lb]];
    for (int ii = bb->start_idx; ii < bb->end_idx; ii++) {
      is_inv[ii] = 0;
      claimed_fph[ii] = 0;
    }
  }

  budget->glh_used += nglh;
  budget->fph_used += nfph_alive;
  if (ya)
    budget->yf_loads += nfph_alive + ngload;
  budget->compute_used += cand_budget_used;

  tcc_free(glh_occs);
  tcc_free(runs_after_hdr);
  tcc_free(runs_every_trip);
  return hoisted_here;
}

int ssa_opt_licm(IRSSAOptCtx *ctx)
{
  if (!ctx || !ctx->ir || !ctx->cfg || !ctx->ssa)
    return 0;
  TCCIRState *ir = ctx->ir;
  if (ir->next_instruction_index <= 0 || ir->func_has_label_addr)
    return 0;
  for (int i = 0; i < ir->next_instruction_index; i++)
    if (ir->compact_instructions[i].op == TCCIR_OP_IJUMP)
      return 0;
  if (!ssa_opt_cfg_has_loop(ctx->cfg))
    return 0;

  int total_hoisted = 0;
  SsaLoopBudget *budgets = NULL;
  int nbudgets = 0, cap_budgets = 0;

  for (int round = 0; round < SSA_LICM_MAX_ROUNDS; round++) {
    SsaNaturalLoop *loops = NULL;
    int nl = slicm_discover_loops(ctx->cfg, &loops);
    if (nl <= 0)
      break;

    SsaLicmVregSet addr_taken = {0};
    uint16_t *def_totals = NULL;
    slicm_build_vreg_facts(ir, &addr_taken, &def_totals);
    struct YfAlias *ya = tcc_ir_yf_alias_new(ir, NULL);

    const int n_ins = ir->next_instruction_index;
    const int nb = ctx->cfg->num_blocks;
    uint8_t *is_inv = tcc_mallocz((size_t)(n_ins > 0 ? n_ins : 1));
    uint8_t *claimed_fph = tcc_mallocz((size_t)(n_ins > 0 ? n_ins : 1));
    int *cand = tcc_malloc(sizeof(int) * (size_t)(n_ins > 0 ? n_ins : 1));
    uint8_t *blk_busy = tcc_mallocz((size_t)nb);

    int round_hoisted = 0;
    int edit_open = 0;
    SsaGuardRepair *repairs = NULL;
    int nrepairs = 0, cap_repairs = 0;

    for (int li = 0; li < nl; li++) {
      SsaNaturalLoop *lp = &loops[li];
      int overlap = 0;
      for (int lb = 0; lb < lp->nblocks && !overlap; lb++)
        overlap = blk_busy[lp->blocks[lb]];
      const IRBasicBlock *hb = &ctx->cfg->blocks[lp->header];
      for (int pi = 0; pi < hb->num_preds && !overlap; pi++) {
        int p = hb->preds[pi];
        if (p >= 0 && p < nb)
          overlap = blk_busy[p];
      }
      if (overlap)
        continue;

      SsaLoopBudget *lbud = slicm_get_loop_budget(&budgets, &nbudgets, &cap_budgets, ir, ctx->cfg, lp);
      int hcnt = slicm_hoist_one_loop(ctx, lp, &addr_taken, def_totals, ya, lbud,
                                      is_inv, claimed_fph, cand, &edit_open,
                                      &repairs, &nrepairs, &cap_repairs);
      if (hcnt <= 0)
        continue;

      round_hoisted += hcnt;
      for (int lb = 0; lb < lp->nblocks; lb++)
        blk_busy[lp->blocks[lb]] = 1;
      for (int pi = 0; pi < hb->num_preds; pi++) {
        int p = hb->preds[pi];
        if (p >= 0 && p < nb)
          blk_busy[p] = 1;
      }
    }

    if (edit_open) {
      if (round_hoisted > 0) {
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
      } else {
        ssa_edit_abort(ctx);
      }
    }
    tcc_free(repairs);

    tcc_ir_yf_alias_delete(ya);
    tcc_free(blk_busy);
    tcc_free(cand);
    tcc_free(claimed_fph);
    tcc_free(is_inv);
    tcc_free(def_totals);
    tcc_free(addr_taken.bits);
    slicm_free_loops(loops, nl);

    if (round_hoisted == 0)
      break;
    total_hoisted += round_hoisted;
  }

  /* -fyasc-facts counters: TCC_YF_STATS=1 says how often a fact was used */
  int yf_loads = 0;
  for (int k = 0; k < nbudgets; k++)
    yf_loads += budgets[k].yf_loads;
  if (yf_loads && licm_yf_stats())
    fprintf(stderr, "yasc-facts: licm_field_ptr: %d loads hoisted in '%s'\n", yf_loads, funcname ? funcname : "?");
  tcc_free(budgets);
  return total_hoisted;
}
