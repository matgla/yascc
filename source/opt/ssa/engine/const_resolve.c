/*
 *  TCC IR - SSA constant resolution
 *
 *  Copyright (c) 2025 Mateusz Stadnik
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
#include "ssa_opt.h"
#include "opt_utils.h"

#define CONST_RESOLVE_BUDGET 32

static int const_resolve(IRSSAOptCtx *ctx, IROperand op, const uint8_t *member, int *budget, int64_t *out);

/* A 32-bit value is kept sign-extended; float bits and 64-bit values as they are. */
static int64_t const_fit(int64_t v, IROperand type)
{
  if (irop_is_64bit(type) || irop_get_btype(type) == IROP_BTYPE_FLOAT32)
    return v;
  return (int64_t)(int32_t)(uint32_t)v;
}

static int64_t const_extend_narrow(int64_t v, IROperand type)
{
  int bt = irop_get_btype(type);
  if (bt == IROP_BTYPE_INT8)
    return type.is_unsigned ? (int64_t)(uint8_t)v : (int64_t)(int8_t)v;
  if (bt == IROP_BTYPE_INT16)
    return type.is_unsigned ? (int64_t)(uint16_t)v : (int64_t)(int16_t)v;
  return v;
}

int ssa_opt_copy_src(IRSSAOptCtx *ctx, int32_t vr, IROperand *src)
{
  if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return SSA_COPY_NONE;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
    return SSA_COPY_NONE;
  TCCIRState *ir = ctx->ir;
  const IRQuadCompact *q = &ir->compact_instructions[vi->def_instr];
  if (q->op != TCCIR_OP_ASSIGN && q->op != TCCIR_OP_LOAD && q->op != TCCIR_OP_STORE)
    return SSA_COPY_NONE;
  IROperand d = tcc_ir_op_get_dest(ir, q), s = tcc_ir_op_get_src1(ir, q);
  if (!irop_dest_defines_vreg(d) || irop_is_llocal(d) || d.is_complex || irop_is_ldouble(d) ||
      s.is_lval || s.is_complex || irop_is_ldouble(s) ||
      tcc_ir_instr_access_is_volatile(ir, q) || tcc_ir_barrel_shift_at(ir, q))
    return SSA_COPY_NONE;
  *src = s;
  if (irop_is_immediate(s))
    return SSA_COPY_PLAIN;
  /* A 32 -> 64-bit copy zero-extends and the reverse drops the high word. */
  if (irop_get_tag(s) != IROP_TAG_VREG || irop_get_vreg(s) < 0 || irop_is_llocal(s) || irop_is_sym(s) ||
      irop_is_64bit(d) != irop_is_64bit(s))
    return SSA_COPY_NONE;
  int bt = irop_get_btype(s);
  return q->op == TCCIR_OP_LOAD && (bt == IROP_BTYPE_INT8 || bt == IROP_BTYPE_INT16) ? SSA_COPY_EXTENDS : SSA_COPY_PLAIN;
}

static int const_resolve_phi(IRSSAOptCtx *ctx, const IRPhiNode *phi, const uint8_t *skip,
                             const uint8_t *member, int *budget, int64_t *out)
{
  const IRCFG *cfg = ctx->cfg;
  if (phi->is_complex || phi->ldbl)
    return 0;
  int seen = 0;
  for (int k = 0; k < phi->num_operands; k++) {
    int pred = phi->operands[k].pred_block;
    if (pred < 0 || pred >= cfg->num_blocks || (cfg->dom_tin && cfg->dom_tin[pred] < 0) || (skip && skip[pred]))
      continue;
    IROperand op = irop_make_vreg(phi->operands[k].vreg, phi->btype);
    op.is_unsigned = phi->is_unsigned;
    int64_t v = 0;
    if (!const_resolve(ctx, op, member, budget, &v) || const_extend_narrow(v, op) != v || (seen && v != *out))
      return 0;
    *out = v;
    seen = 1;
  }
  return seen;
}

static int const_resolve(IRSSAOptCtx *ctx, IROperand op, const uint8_t *member, int *budget, int64_t *out)
{
  TCCIRState *ir = ctx->ir;
  const IRCFG *cfg = ctx->cfg;
  if (irop_is_none(op) || op.is_lval)
    return 0;
  if (irop_is_immediate(op)) {
    *out = const_fit(irop_get_imm64_ex(ir, op), op);
    return 1;
  }
  int32_t vr = irop_get_vreg(op);
  if (irop_get_tag(op) != IROP_TAG_VREG || irop_is_llocal(op) || irop_is_sym(op) || vr < 0 ||
      TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP || --*budget < 0)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi || ssa_opt_def_total(vi) != 1)
    return 0;

  if (vi->def_phi_block >= 0) {
    if (vi->def_phi_block >= cfg->num_blocks || (member && member[vi->def_phi_block]))
      return 0;
    for (const IRPhiNode *phi = ctx->ssa->block_phis[vi->def_phi_block]; phi; phi = phi->next)
      if (phi->dest_vreg == vr)
        return const_resolve_phi(ctx, phi, NULL, member, budget, out);
    return 0;
  }

  int di = vi->def_instr;
  if (di < 0 || (member && (di >= cfg->num_instrs || member[cfg->instr_to_block[di]])))
    return 0;
  IROperand src;
  int64_t v = 0;
  int copy = ssa_opt_copy_src(ctx, vr, &src);
  if (copy != SSA_COPY_NONE) {
    if (!const_resolve(ctx, src, member, budget, &v))
      return 0;
    *out = const_fit(copy == SSA_COPY_EXTENDS ? const_extend_narrow(v, src) : v, op);
    return 1;
  }
  const IRQuadCompact *q = &ir->compact_instructions[di];
  if (q->op != TCCIR_OP_AND || tcc_ir_barrel_shift_at(ir, q))
    return 0;
  IROperand s1 = tcc_ir_op_get_src1(ir, q), s2 = tcc_ir_op_get_src2(ir, q);
  if (!irop_is_immediate(s2) || irop_is_64bit(s1) != irop_is_64bit(op) ||
      !const_resolve(ctx, s1, member, budget, &v))
    return 0;
  *out = const_fit(v & irop_get_imm64_ex(ir, s2), op);
  return 1;
}

int ssa_opt_resolve_const(IRSSAOptCtx *ctx, IROperand op, const uint8_t *member, int64_t *out)
{
  int budget = CONST_RESOLVE_BUDGET;
  return const_resolve(ctx, op, member, &budget, out);
}

int ssa_opt_resolve_phi_const(IRSSAOptCtx *ctx, const IRPhiNode *phi, const uint8_t *skip, int64_t *out)
{
  int budget = CONST_RESOLVE_BUDGET;
  return const_resolve_phi(ctx, phi, skip, NULL, &budget, out);
}

/* The type a TEMP holds, from its one definition; IROP_NONE when there is no single one. */
static IROperand const_temp_operand(IRSSAOptCtx *ctx, int32_t vr)
{
  if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return IROP_NONE;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi || ssa_opt_def_total(vi) != 1)
    return IROP_NONE;
  if (vi->def_phi_block >= 0) {
    for (const IRPhiNode *phi = ctx->ssa->block_phis[vi->def_phi_block]; phi; phi = phi->next)
      if (phi->dest_vreg == vr)
        return irop_make_vreg(vr, phi->btype);
    return IROP_NONE;
  }
  if (vi->def_instr < 0)
    return IROP_NONE;
  return irop_make_vreg(vr, irop_get_btype(tcc_ir_op_get_dest(ctx->ir, &ctx->ir->compact_instructions[vi->def_instr])));
}

int ssa_opt_resolve_vreg_const(IRSSAOptCtx *ctx, int32_t vr, const uint8_t *member, int64_t *out)
{
  return ssa_opt_resolve_const(ctx, const_temp_operand(ctx, vr), member, out);
}

int ssa_opt_resolve_vreg_const32(IRSSAOptCtx *ctx, int32_t vr, int32_t *out)
{
  IROperand op = const_temp_operand(ctx, vr);
  int bt = irop_get_btype(op);
  int64_t v = 0;
  if (irop_is_none(op) || (bt != IROP_BTYPE_INT32 && bt != IROP_BTYPE_INT16 && bt != IROP_BTYPE_INT8) ||
      !ssa_opt_resolve_const(ctx, op, NULL, &v))
    return 0;
  *out = (int32_t)v;
  return 1;
}
