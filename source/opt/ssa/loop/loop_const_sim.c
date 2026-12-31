/*
 *  TCC IR - SSA loop: constant simulation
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

#include "ir.h"
#include "ssa_opt.h"
#include "opt_loop_const_sim.h"
#include "loop_cand.h"
#include "opt_utils.h"
#include "opt_alias.h"

#define SSA_LOOP_CONST_SIM_MAX_PASSES 4
#define SSA_LCS_MAX_SPAN 256

/* `V` (VAR vreg, is_local + is_lval) is a register-resident scalar, not memory:
 * lcs_read_operand models it as a plain slot, so a LOAD or STORE naming one is
 * an ordinary copy.  Every other lval — stack slot, symbol, pointer deref — is
 * real memory the simulator would have to model, and `is_local && !is_lval` is
 * the address-of form, which hands out an address it could then be stored
 * through.  Both keep the region out. */
static int lcs_operand_is_memory(IROperand op)
{
  if (irop_is_sym(op) || irop_is_llocal(op))
    return op.is_lval || irop_is_local(op);
  int32_t vr = irop_get_vreg(op);
  int is_var = (vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_VAR);
  if (op.is_lval)
    return !(irop_is_local(op) && is_var);
  return irop_is_local(op);
}

/* A volatile VAR is not a register-resident scalar: every read and write of it
 * is a mandated access -- `for (volatile int i = 0; i < 1000; i++);` is a
 * delay loop precisely because simulating it away is not allowed. */
static int lcs_operand_is_volatile(TCCIRState *ir, IROperand op)
{
  return tcc_ir_operand_names_volatile_var(ir, op);
}

static int lcs_span_has_memory(TCCIRState *ir, int start_idx, int end_idx)
{
  for (int i = start_idx; i <= end_idx; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    if (tcc_ir_instr_access_is_volatile(ir, q))
      return 1;
    if ((irop_config[q->op].has_src1 && lcs_operand_is_volatile(ir, tcc_ir_op_get_src1(ir, q))) ||
        (irop_config[q->op].has_src2 && lcs_operand_is_volatile(ir, tcc_ir_op_get_src2(ir, q))) ||
        (irop_config[q->op].has_dest && lcs_operand_is_volatile(ir, tcc_ir_op_get_dest(ir, q))))
      return 1;
    if (q->op == TCCIR_OP_LOAD_INDEXED || q->op == TCCIR_OP_STORE_INDEXED ||
        q->op == TCCIR_OP_LOAD_POSTINC || q->op == TCCIR_OP_STORE_POSTINC ||
        q->op == TCCIR_OP_BLOCK_COPY)
      return 1;
    if (irop_config[q->op].has_src1 && lcs_operand_is_memory(tcc_ir_op_get_src1(ir, q)))
      return 1;
    if (irop_config[q->op].has_src2 && lcs_operand_is_memory(tcc_ir_op_get_src2(ir, q)))
      return 1;
    if (irop_config[q->op].has_dest && lcs_operand_is_memory(tcc_ir_op_get_dest(ir, q)))
      return 1;
    if (q->op == TCCIR_OP_MLA && lcs_operand_is_memory(tcc_ir_op_get_accum(ir, q)))
      return 1;
  }
  return 0;
}

static int lcs_try_candidate(TCCIRState *ir, IRCFG *cfg, int header_b,
                             uint8_t *member, uint8_t *scratch)
{
  LcsSpan sp;
  if (!lcs_cand_span(ir, cfg, header_b, member, scratch, SSA_LCS_MAX_SPAN, &sp))
    return 0;
  if (lcs_span_has_memory(ir, sp.start, sp.end))
    return 0;
  return lcs_fold_region(ir, sp.start, sp.end, sp.header, sp.preheader,
                         /*allow_extension*/ 0);
}

int ssa_opt_loop_const_sim(TCCIRState *ir)
{
  if (tcc_ir_opt_pass_disabled("ssa:loop_const_sim"))
    return 0;
  return lcs_run_outermost(ir, SSA_LOOP_CONST_SIM_MAX_PASSES, 0, lcs_try_candidate);
}

/* ============================================================================
 * SSA-form loop constant simulation (ssa_opt_loop_const_sim_ssa)
 * ============================================================================ */

#define SLCS_MAX_OUTER_TRIPS 64
#define SLCS_MAX_STEPS       4096
#define SLCS_MAX_SPAN        256
#define SLCS_MAX_POS         65536
#define SLCS_MAX_PARAMS      4
#define SLCS_MAX_CALLS       32
#define SLCS_MAX_PHIS        128
#define SLCS_MAX_ESC         64
#define SLCS_MAX_MEM         16

typedef struct SlcsSlot {
  int64_t value;
  uint8_t known;
  uint8_t btype;
  uint8_t is_unsigned;
} SlcsSlot;

typedef struct SlcsCallSlot {
  SlcsSlot params[SLCS_MAX_PARAMS];
} SlcsCallSlot;

typedef struct SlcsEsc {
  int32_t vr[SLCS_MAX_ESC];
  int n;
  int overflow;
} SlcsEsc;

typedef struct SlcsState {
  SlcsSlot *tmps;
  int n_tmps;
  SlcsSlot *vars;
  int n_vars;
  SlcsSlot mem[SLCS_MAX_MEM];
  int mem_off[SLCS_MAX_MEM];
  uint8_t mem_written[SLCS_MAX_MEM];
  int n_mem;
  SlcsCallSlot calls[SLCS_MAX_CALLS];
  int64_t cmp_v1;
  int64_t cmp_v2;
  uint8_t cmp_known;
  uint8_t cmp_is_fp;
  uint8_t cmp_is_double;
  const SlcsEsc *esc;
} SlcsState;

typedef struct SlcsSoftcall {
  char suffix[8];
  uint8_t kind;
  uint8_t is_double;
} SlcsSoftcall;

static const SlcsSoftcall slcs_softcalls[] = {
  {"dadd", 1, 1},    {"dsub", 2, 1},    {"dmul", 3, 1},    {"ddiv", 4, 1},    {"fadd", 1, 0},
  {"fsub", 2, 0},    {"fmul", 3, 0},    {"fdiv", 4, 0},    {"f2iz", 5, 0},    {"f2uiz", 6, 0},
  {"i2f", 7, 0},     {"ui2f", 8, 0},    {"f2d", 9, 1},     {"d2f", 10, 0},    {"d2iz", 11, 0},
  {"d2uiz", 12, 0},  {"i2d", 13, 1},    {"ui2d", 14, 1},   {"cdcmpeq", 20, 1}, {"cdcmple", 21, 1},
  {"cfcmpeq", 22, 0}, {"cfcmple", 23, 0}, {"llsl", 30, 0},  {"llsr", 31, 0},    {"lasr", 32, 0},
  {"lmul", 33, 0},
};

static int slcs_classify_softcall(const char *name, int *out_is_double, int *out_nargs)
{
  *out_is_double = 0;
  *out_nargs = 2;
  if (!name || strncmp(name, "__aeabi_", 8) != 0)
    return 0;
  for (unsigned i = 0; i < sizeof(slcs_softcalls) / sizeof(slcs_softcalls[0]); i++) {
    if (strcmp(name + 8, slcs_softcalls[i].suffix) != 0)
      continue;
    int kind = slcs_softcalls[i].kind;
    *out_is_double = slcs_softcalls[i].is_double;
    if (kind >= 5 && kind <= 14)
      *out_nargs = 1;
    return kind;
  }
  return 0;
}

static int slcs_eval_softcall(int kind, int is_double, SlcsState *st,
                              const int64_t *params, int nparams,
                              int64_t *out, int *out_btype)
{
  int64_t a0 = nparams >= 1 ? params[0] : 0;
  int64_t a1 = nparams >= 2 ? params[1] : 0;
  int64_t result = 0;

  if (kind >= 30) {
    if (kind != 33 && ((uint64_t)a1 >= 64))
      return 0;
    switch (kind) {
    case 30: result = (int64_t)((uint64_t)a0 << (unsigned)a1); break;
    case 31: result = (int64_t)((uint64_t)a0 >> (unsigned)a1); break;
    case 32: result = (int64_t)(a0 >> (unsigned)a1); break;
    case 33: result = (int64_t)((uint64_t)a0 * (uint64_t)a1); break;
    default: return 0;
    }
    *out = result;
    *out_btype = IROP_BTYPE_INT64;
    return 1;
  }

  if (kind >= 20) {
    st->cmp_v1 = a0;
    st->cmp_v2 = a1;
    st->cmp_known = 1;
    st->cmp_is_fp = 1;
    st->cmp_is_double = (uint8_t)(kind == 20 || kind == 21);
    return 1;
  }

  if (kind >= 1 && kind <= 4) {
    if (is_double) {
      union { double d; uint64_t u; } a, b, r;
      a.u = (uint64_t)a0;
      b.u = (uint64_t)a1;
      switch (kind) {
      case 1: r.d = a.d + b.d; break;
      case 2: r.d = a.d - b.d; break;
      case 3: r.d = a.d * b.d; break;
      case 4: if (b.u == 0) return 0; r.d = a.d / b.d; break;
      }
      result = (int64_t)r.u;
      *out_btype = IROP_BTYPE_FLOAT64;
    } else {
      union { float f; uint32_t u; } a, b, r;
      a.u = (uint32_t)a0;
      b.u = (uint32_t)a1;
      switch (kind) {
      case 1: r.f = a.f + b.f; break;
      case 2: r.f = a.f - b.f; break;
      case 3: r.f = a.f * b.f; break;
      case 4: if (b.u == 0) return 0; r.f = a.f / b.f; break;
      }
      result = (int64_t)(int32_t)r.u;
      *out_btype = IROP_BTYPE_FLOAT32;
    }
    *out = result;
    return 1;
  }

  switch (kind) {
  case 5: {
    union { float f; uint32_t u; } fa; fa.u = (uint32_t)a0;
    result = (int32_t)fa.f; *out_btype = IROP_BTYPE_INT32; break;
  }
  case 6: {
    union { float f; uint32_t u; } fa; fa.u = (uint32_t)a0;
    result = (int64_t)(int32_t)(uint32_t)fa.f; *out_btype = IROP_BTYPE_INT32; break;
  }
  case 7: {
    union { float f; uint32_t u; } fr; fr.f = (float)(int32_t)a0;
    result = (int64_t)(int32_t)fr.u; *out_btype = IROP_BTYPE_FLOAT32; break;
  }
  case 8: {
    union { float f; uint32_t u; } fr; fr.f = (float)(uint32_t)a0;
    result = (int64_t)(int32_t)fr.u; *out_btype = IROP_BTYPE_FLOAT32; break;
  }
  case 9: {
    union { float f; uint32_t u; } fa; fa.u = (uint32_t)a0;
    union { double d; uint64_t u; } dr; dr.d = (double)fa.f;
    result = (int64_t)dr.u; *out_btype = IROP_BTYPE_FLOAT64; break;
  }
  case 10: {
    union { double d; uint64_t u; } da; da.u = (uint64_t)a0;
    union { float f; uint32_t u; } fr; fr.f = (float)da.d;
    result = (int64_t)(int32_t)fr.u; *out_btype = IROP_BTYPE_FLOAT32; break;
  }
  case 11: {
    union { double d; uint64_t u; } da; da.u = (uint64_t)a0;
    result = (int32_t)da.d; *out_btype = IROP_BTYPE_INT32; break;
  }
  case 12: {
    union { double d; uint64_t u; } da; da.u = (uint64_t)a0;
    result = (int64_t)(int32_t)(uint32_t)da.d; *out_btype = IROP_BTYPE_INT32; break;
  }
  case 13: {
    union { double d; uint64_t u; } dr; dr.d = (double)(int32_t)a0;
    result = (int64_t)dr.u; *out_btype = IROP_BTYPE_FLOAT64; break;
  }
  case 14: {
    union { double d; uint64_t u; } dr; dr.d = (double)(uint32_t)a0;
    result = (int64_t)dr.u; *out_btype = IROP_BTYPE_FLOAT64; break;
  }
  default:
    return 0;
  }
  *out = result;
  return 1;
}

static int slcs_evaluate_fp_compare(int64_t b1, int64_t b2, int tok, int is_double)
{
  double a, b;
  if (is_double) {
    union { double d; uint64_t u; } x, y;
    x.u = (uint64_t)b1;
    y.u = (uint64_t)b2;
    a = x.d;
    b = y.d;
  } else {
    union { float f; uint32_t u; } x, y;
    x.u = (uint32_t)b1;
    y.u = (uint32_t)b2;
    a = (double)x.f;
    b = (double)y.f;
  }
  int unordered = (a != a) || (b != b);
  switch (tok) {
  case 0x94: return !unordered && (a == b);
  case 0x95: return unordered || (a != b);
  case 0x9c: return !unordered && (a < b);
  case 0x9d: return !unordered && (a >= b);
  case 0x9e: return !unordered && (a <= b);
  case 0x9f: return !unordered && (a > b);
  default:   return -1;
  }
}

static int64_t slcs_fit_int(int64_t v, int btype, int is_unsigned)
{
  if (btype == IROP_BTYPE_INT64 || btype == IROP_BTYPE_FLOAT64 || btype == IROP_BTYPE_FLOAT32)
    return v;
  if (btype == IROP_BTYPE_INT8)
    return is_unsigned ? (int64_t)(uint8_t)v : (int64_t)(int8_t)v;
  if (btype == IROP_BTYPE_INT16)
    return is_unsigned ? (int64_t)(uint16_t)v : (int64_t)(int16_t)v;
  return (int64_t)(int32_t)(uint32_t)v;
}

static int64_t slcs_truncate(int64_t v, int btype)
{
  if (btype == IROP_BTYPE_INT64 || btype == IROP_BTYPE_FLOAT64 || btype == IROP_BTYPE_FLOAT32)
    return v;
  return (int64_t)(int32_t)(uint32_t)v;
}

static IROperand slcs_residual_src(TCCIRState *ir, int btype, int64_t val)
{
  if (btype == IROP_BTYPE_FLOAT64)
    return irop_make_f64(-1, tcc_ir_pool_add_f64(ir, (uint64_t)val));
  if (btype == IROP_BTYPE_FLOAT32)
    return irop_make_f32(-1, (uint32_t)val);
  if (val == (int32_t)val)
    return irop_make_imm32(-1, (int32_t)val, btype);
  return irop_make_i64(-1, tcc_ir_pool_add_i64(ir, val), btype);
}

static int slcs_apply_barrel_shift(const TCCIRState *ir, const IRQuadCompact *q, int64_t *v)
{
  uint8_t enc = tcc_ir_barrel_shift_at(ir, q);
  if (!enc)
    return 1;
  unsigned amount = enc & 31u;
  uint32_t x = (uint32_t)*v;
  uint32_t res;
  switch (enc >> 5) {
  case 1: res = x << amount; break;
  case 2: res = x >> amount; break;
  case 3: res = (uint32_t)((int32_t)x >> amount); break;
  case 4: res = amount ? ((x >> amount) | (x << (32 - amount))) : x; break;
  default: return 0;
  }
  *v = (int64_t)(int32_t)res;
  return 1;
}

static int slcs_op_supported(TccIrOp op)
{
  switch (op) {
  case TCCIR_OP_NOP:
  case TCCIR_OP_ASSIGN:
  case TCCIR_OP_LOAD:
  case TCCIR_OP_STORE:
  case TCCIR_OP_ADD:
  case TCCIR_OP_SUB:
  case TCCIR_OP_MUL:
  case TCCIR_OP_AND:
  case TCCIR_OP_OR:
  case TCCIR_OP_XOR:
  case TCCIR_OP_SHL:
  case TCCIR_OP_SHR:
  case TCCIR_OP_SAR:
  case TCCIR_OP_ROR:
  case TCCIR_OP_DIV:
  case TCCIR_OP_UDIV:
  case TCCIR_OP_IMOD:
  case TCCIR_OP_UMOD:
  case TCCIR_OP_CMP:
  case TCCIR_OP_TEST_ZERO:
  case TCCIR_OP_SETIF:
  case TCCIR_OP_JUMP:
  case TCCIR_OP_JUMPIF:
  case TCCIR_OP_SWITCH_TABLE:
  case TCCIR_OP_FUNCPARAMVAL:
  case TCCIR_OP_FUNCPARAMVOID:
  case TCCIR_OP_FUNCCALLVAL:
  case TCCIR_OP_FUNCCALLVOID:
    return 1;
  default:
    return 0;
  }
}

static void slcs_collect_escaped(TCCIRState *ir, SlcsEsc *e)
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
    if (e->n >= SLCS_MAX_ESC) {
      e->overflow = 1;
      return;
    }
    e->vr[e->n++] = vr;
  }
}

static int slcs_is_escaped(TCCIRState *ir, const SlcsEsc *e, int32_t vr)
{
  if (vr < 0)
    return 0;
  int ty = TCCIR_DECODE_VREG_TYPE(vr);
  if (ty != TCCIR_VREG_TYPE_VAR && ty != TCCIR_VREG_TYPE_PARAM)
    return 0;
  if (e->overflow || tcc_ir_vreg_flag_addrtaken_get(ir, vr))
    return 1;
  IRLiveInterval *li = tcc_ir_try_get_live_interval(ir, vr);
  if (li && (li->addrtaken || li->is_volatile || li->is_complex))
    return 1;
  for (int i = 0; i < e->n; i++)
    if (e->vr[i] == vr)
      return 1;
  return 0;
}

static int slcs_block_reads_flags(const TCCIRState *ir, const IRBasicBlock *bb)
{
  for (int i = bb->start_idx; i < bb->end_idx; i++) {
    TccIrOp op = ir->compact_instructions[i].op;
    if (op == TCCIR_OP_NOP)
      continue;
    return op == TCCIR_OP_JUMPIF || op == TCCIR_OP_SETIF || op == TCCIR_OP_SELECT ||
           ir_op_has(op, IR_HZ_FLAGS_READ);
  }
  return 0;
}

static int slcs_jump_target_blk(IRSSAOptCtx *ctx, int instr_idx)
{
  IRCFG *cfg = ctx->cfg;
  int tgt = (int)tcc_ir_op_dest_imm(ctx->ir, &ctx->ir->compact_instructions[instr_idx]);
  if (tgt < 0 || tgt >= cfg->num_instrs)
    return -1;
  return cfg->instr_to_block[tgt];
}

static int slcs_other_succ(const IRBasicBlock *bb, int taken_blk)
{
  for (int i = 0; i < bb->num_succs; i++)
    if (bb->succs[i] != taken_blk)
      return bb->succs[i];
  return taken_blk;
}

static int slcs_is_def_quad(const TCCIRState *ir, const IRQuadCompact *q)
{
  if (!irop_config[q->op].has_dest || q->op == TCCIR_OP_FUNCCALLVOID ||
      q->op == TCCIR_OP_FUNCPARAMVOID || q->op == TCCIR_OP_STORE_INDEXED ||
      q->op == TCCIR_OP_STORE_POSTINC)
    return 0;
  IROperand d = tcc_ir_op_get_dest(ir, q);
  return irop_get_vreg(d) >= 0 && irop_dest_defines_vreg(d);
}

/* Resolve an SSA TEMP defined outside `member[]` to a constant value. */
static int slcs_resolve_ext_temp(IRSSAOptCtx *ctx, const uint8_t *member,
                                 int32_t vr, int64_t *out, int depth)
{
  if (depth > 8 || vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi || ssa_opt_def_total(vi) != 1)
    return 0;

  if (vi->def_phi_block >= 0) {
    int pb = vi->def_phi_block;
    if (pb < 0 || pb >= cfg->num_blocks || member[pb])
      return 0;
    for (IRPhiNode *phi = ctx->ssa->block_phis[pb]; phi; phi = phi->next) {
      if (phi->dest_vreg != vr)
        continue;
      if (phi->is_complex || phi->ldbl || phi->num_operands <= 0)
        return 0;
      int seen = 0;
      int64_t common = 0;
      for (int k = 0; k < phi->num_operands; k++) {
        int pred = phi->operands[k].pred_block;
        if (pred < 0 || pred >= cfg->num_blocks || cfg->dom_tin[pred] < 0)
          continue;
        int64_t ov = 0;
        if (!slcs_resolve_ext_temp(ctx, member, phi->operands[k].vreg, &ov, depth + 1))
          return 0;
        ov = slcs_truncate(ov, phi->btype);
        if (!seen) {
          common = ov;
          seen = 1;
        } else if (common != ov) {
          return 0;
        }
      }
      if (!seen)
        return 0;
      *out = common;
      return 1;
    }
    return 0;
  }

  int di = vi->def_instr;
  if (di < 0 || di >= cfg->num_instrs || member[cfg->instr_to_block[di]])
    return 0;
  IRQuadCompact *dq = &ir->compact_instructions[di];
  if (dq->op != TCCIR_OP_ASSIGN && dq->op != TCCIR_OP_LOAD)
    return 0;
  IROperand d = tcc_ir_op_get_dest(ir, dq);
  IROperand s = tcc_ir_op_get_src1(ir, dq);
  if (d.is_lval || irop_is_llocal(d) || d.is_complex || d.ldbl ||
      tcc_ir_operand_names_volatile_var(ir, d))
    return 0;
  int dbt = irop_get_btype(d);
  if (irop_is_immediate(s) && !s.is_lval) {
    int64_t v = irop_get_imm64_ex(ir, s);
    int sbt = irop_get_btype(s);
    int is_fp = (sbt == IROP_BTYPE_FLOAT32 || sbt == IROP_BTYPE_FLOAT64 ||
                 dbt == IROP_BTYPE_FLOAT32 || dbt == IROP_BTYPE_FLOAT64);
    *out = is_fp ? v : slcs_truncate(v, dbt);
    return 1;
  }
  if (!s.is_lval && irop_get_tag(s) == IROP_TAG_VREG && !irop_is_llocal(s) &&
      !irop_is_sym(s) && !s.is_complex && !s.ldbl) {
    int64_t sv = 0;
    if (!slcs_resolve_ext_temp(ctx, member, irop_get_vreg(s), &sv, depth + 1))
      return 0;
    int sbt = irop_get_btype(s);
    int is_fp = (sbt == IROP_BTYPE_FLOAT32 || sbt == IROP_BTYPE_FLOAT64 ||
                 dbt == IROP_BTYPE_FLOAT32 || dbt == IROP_BTYPE_FLOAT64);
    if (!is_fp) {
      if (dq->op == TCCIR_OP_LOAD)
        sv = slcs_fit_int(sv, sbt, s.is_unsigned);
      sv = slcs_truncate(sv, dbt);
    }
    *out = sv;
    return 1;
  }
  return 0;
}

static int slcs_read_vreg(IRSSAOptCtx *ctx, const uint8_t *member, const SlcsState *st,
                          int32_t vr, int btype, int is_unsigned, int64_t *out)
{
  (void)is_unsigned;
  if (vr < 0)
    return 0;
  int ty = TCCIR_DECODE_VREG_TYPE(vr);
  int pos = TCCIR_DECODE_VREG_POSITION(vr);
  int64_t raw = 0;
  if (ty == TCCIR_VREG_TYPE_TEMP) {
    if (pos >= 0 && pos < st->n_tmps && st->tmps[pos].known) {
      raw = st->tmps[pos].value;
    } else if (!slcs_resolve_ext_temp(ctx, member, vr, &raw, 0)) {
      return 0;
    }
  } else if (ty == TCCIR_VREG_TYPE_VAR) {
    if (slcs_is_escaped(ctx->ir, st->esc, vr) || pos < 0 || pos >= st->n_vars || !st->vars[pos].known)
      return 0;
    raw = st->vars[pos].value;
  } else {
    return 0;
  }
  int is_fp = (btype == IROP_BTYPE_FLOAT32 || btype == IROP_BTYPE_FLOAT64);
  *out = is_fp ? raw : slcs_truncate(raw, btype);
  return 1;
}

static int slcs_is_word_frame_slot(const TCCIRState *ir, IROperand op, int *out_off)
{
  if (irop_get_tag(op) != IROP_TAG_STACKOFF || irop_get_vreg(op) >= 0 ||
      !irop_is_local(op) || !op.is_lval || irop_is_llocal(op) || op.is_param ||
      op.is_complex || op.ldbl || irop_get_btype(op) != IROP_BTYPE_INT32 ||
      tcc_ir_access_is_volatile(ir, op))
    return 0;
  *out_off = irop_get_stack_offset(op);
  return 1;
}

static int slcs_check_isolated_frame_slot(IRSSAOptCtx *ctx, int off)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  if (tcc_ir_frame_shared_with_nested(ir))
    return 0;
  int olo = 0, ohi = 0;
  if (!tcc_ir_frame_object_at(ir, off, &olo, &ohi) || off < olo || off + 4 > ohi)
    return 0;

  for (int b = 0; b < cfg->num_blocks; b++) {
    if (cfg->dom_tin[b] < 0)
      continue;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP)
        continue;
      IROperand ops[4];
      uint8_t is_dest[4] = {0, 0, 0, 0};
      int nops = 0;
      if (irop_config[q->op].has_dest) {
        is_dest[nops] = 1;
        ops[nops++] = tcc_ir_op_get_dest(ir, q);
      }
      if (irop_config[q->op].has_src1)
        ops[nops++] = tcc_ir_op_get_src1(ir, q);
      if (irop_config[q->op].has_src2)
        ops[nops++] = tcc_ir_op_get_src2(ir, q);
      if (ir_op_has(q->op, IROP_A_SLOT3))
        ops[nops++] = ir->iroperand_pool[q->operand_base + 3];

      for (int k = 0; k < nops; k++) {
        IROperand o = ops[k];
        if (irop_get_tag(o) != IROP_TAG_STACKOFF || irop_get_vreg(o) >= 0 ||
            !irop_is_local(o) || irop_is_llocal(o))
          continue;
        if (!o.is_lval) {
          if (o.is_param || q->op == TCCIR_OP_ASM_INPUT || q->op == TCCIR_OP_ASM_OUTPUT)
            return 0;
          int aoff = irop_get_stack_offset(o), alo = 0, ahi = 0;
          if (!tcc_ir_frame_object_at(ir, aoff, &alo, &ahi) &&
              !tcc_ir_frame_object_at(ir, aoff - 1, &alo, &ahi))
            return 0;
          if (aoff >= olo && aoff <= ohi)
            return 0;
          continue;
        }
        if (o.is_param)
          continue;
        int soff = irop_get_stack_offset(o);
        int slo = soff, shi = soff;
        if (q->op == TCCIR_OP_BLOCK_COPY) {
          if (tcc_ir_op_src2_tag(ir, q) != IROP_TAG_IMM32 || tcc_ir_op_src2_is_lval(ir, q))
            return 0;
          int sz = tcc_ir_op_src2_imm32(ir, q);
          if (sz <= 0)
            return 0;
          shi = soff + sz;
        } else if (o.is_complex || o.ldbl || irop_get_btype(o) == IROP_BTYPE_STRUCT) {
          if (soff < ohi && olo < soff + 16)
            return 0;
          continue;
        } else {
          int w = ir_opt_store_btype_size_bytes(irop_get_btype(o));
          if (w <= 0)
            return 0;
          shi = soff + w;
        }
        if (slo < off + 4 && off < shi) {
          if (slo != off || shi != off + 4 || o.is_complex || o.ldbl ||
              irop_get_btype(o) != IROP_BTYPE_INT32 ||
              tcc_ir_instr_access_is_volatile(ir, q) ||
              q->op == TCCIR_OP_BLOCK_COPY ||
              q->op == TCCIR_OP_ASM_INPUT || q->op == TCCIR_OP_ASM_OUTPUT)
            return 0;
          if (is_dest[k] && q->op != TCCIR_OP_STORE && q->op != TCCIR_OP_ASSIGN)
            return 0;
        }
      }
    }
  }
  return 1;
}

static int slcs_find_or_add_mem(IRSSAOptCtx *ctx, SlcsState *st, int off, int is_write)
{
  for (int k = 0; k < st->n_mem; k++) {
    if (st->mem_off[k] == off) {
      if (is_write)
        st->mem_written[k] = 1;
      return k;
    }
  }
  if (st->n_mem >= SLCS_MAX_MEM || !slcs_check_isolated_frame_slot(ctx, off))
    return -1;
  int k = st->n_mem++;
  memset(&st->mem[k], 0, sizeof(st->mem[k]));
  st->mem[k].btype = IROP_BTYPE_INT32;
  st->mem_off[k] = off;
  st->mem_written[k] = (uint8_t)(is_write != 0);
  return k;
}

static int slcs_read_operand(IRSSAOptCtx *ctx, const uint8_t *member, const SlcsState *st,
                             IROperand op, int64_t *out)
{
  TCCIRState *ir = ctx->ir;
  if (irop_is_immediate(op) && !op.is_lval) {
    *out = irop_get_imm64_ex(ir, op);
    return 1;
  }
  int moff = 0;
  if (slcs_is_word_frame_slot(ir, op, &moff)) {
    for (int k = 0; k < st->n_mem; k++) {
      if (st->mem_off[k] == moff) {
        if (!st->mem[k].known)
          return 0;
        *out = slcs_truncate(st->mem[k].value, IROP_BTYPE_INT32);
        return 1;
      }
    }
    return 0;
  }
  if (irop_is_sym(op) || irop_is_llocal(op) || op.is_complex || op.ldbl)
    return 0;
  if (!irop_is_vreg_value(op) || tcc_ir_operand_names_volatile_var(ir, op))
    return 0;
  return slcs_read_vreg(ctx, member, st, irop_get_vreg(op), irop_get_btype(op), op.is_unsigned, out);
}

static int slcs_write_dest(const TCCIRState *ir, SlcsState *st, IROperand d, int64_t val, int btype)
{
  int moff = 0;
  if (slcs_is_word_frame_slot(ir, d, &moff)) {
    for (int k = 0; k < st->n_mem; k++) {
      if (st->mem_off[k] == moff) {
        st->mem[k].known = 1;
        st->mem[k].btype = IROP_BTYPE_INT32;
        st->mem[k].is_unsigned = (uint8_t)d.is_unsigned;
        st->mem[k].value = slcs_truncate(val, IROP_BTYPE_INT32);
        return 1;
      }
    }
    return 0;
  }
  int32_t vr = irop_get_vreg(d);
  if (vr < 0)
    return 0;
  int ty = TCCIR_DECODE_VREG_TYPE(vr);
  int pos = TCCIR_DECODE_VREG_POSITION(vr);
  SlcsSlot *slot = NULL;
  if (ty == TCCIR_VREG_TYPE_TEMP) {
    if (d.is_lval || pos < 0 || pos >= st->n_tmps)
      return 0;
    slot = &st->tmps[pos];
  } else if (ty == TCCIR_VREG_TYPE_VAR) {
    if ((d.is_lval && !irop_is_local(d)) || pos < 0 || pos >= st->n_vars)
      return 0;
    slot = &st->vars[pos];
  } else {
    return 0;
  }
  int is_fp = (btype == IROP_BTYPE_FLOAT32 || btype == IROP_BTYPE_FLOAT64);
  slot->known = 1;
  slot->btype = (uint8_t)btype;
  slot->is_unsigned = (uint8_t)d.is_unsigned;
  slot->value = is_fp ? val : slcs_truncate(val, btype);
  return 1;
}

typedef struct SlcsLoopCand {
  int header;
  int single_outside;
  int noutside;
  int nlatches;
  int real_insns;
  int is_nested;
} SlcsLoopCand;

static int slcs_collect_loop(TCCIRState *ir, IRCFG *cfg, int h, uint8_t *member,
                             int *work, SlcsLoopCand *out)
{
  const int nb = cfg->num_blocks;
  memset(member, 0, (size_t)nb);
  memset(out, 0, sizeof(*out));
  out->header = h;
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
      if (!member[p]) {
        member[p] = 1;
        work[wp++] = p;
      }
    } else {
      out->noutside++;
      out->single_outside = (out->noutside == 1) ? p : -1;
    }
  }
  if (out->nlatches == 0 || out->noutside != 1 || out->single_outside < 0)
    return 0;

  while (wp > 0) {
    int b = work[--wp];
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int i = 0; i < bb->num_preds; i++) {
      int p = bb->preds[i];
      if (p < 0 || p >= nb || cfg->dom_tin[p] < 0)
        continue;
      if (!tcc_ir_cfg_dominates(cfg, h, p))
        return 0;
      if (!member[p]) {
        member[p] = 1;
        work[wp++] = p;
      }
    }
  }

  for (int b = 0; b < nb; b++) {
    if (!member[b])
      continue;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
      if (ir->compact_instructions[i].op != TCCIR_OP_NOP)
        out->real_insns++;
    }
  }
  return 1;
}

/* Seed non-escaped unpromoted VARs before entering `h` from `entry_pred`. */
static void slcs_seed_entry_vars(IRSSAOptCtx *ctx, int entry_pred, int is_nested,
                                 const uint8_t *member, const uint8_t *var_written_in_loop,
                                 SlcsState *st)
{
  if (st->n_vars <= 0)
    return;
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  uint8_t *seen = tcc_mallocz((size_t)st->n_vars);

  /* 1. Walk backwards in `entry_pred`: straight-line definitions right before `h`. */
  const IRBasicBlock *eb = &cfg->blocks[entry_pred];
  for (int i = eb->end_idx - 1; i >= eb->start_idx; i--) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest)
      continue;
    IROperand d = tcc_ir_op_get_dest(ir, q);
    int32_t dv = irop_get_vreg(d);
    if (dv < 0 || TCCIR_DECODE_VREG_TYPE(dv) != TCCIR_VREG_TYPE_VAR)
      continue;
    int pos = TCCIR_DECODE_VREG_POSITION(dv);
    if (pos < 0 || pos >= st->n_vars || seen[pos])
      continue;
    seen[pos] = 1;
    if ((q->op == TCCIR_OP_ASSIGN || q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_LOAD) &&
        irop_dest_defines_vreg(d) && !slcs_is_escaped(ir, st->esc, dv) &&
        !tcc_ir_operand_names_volatile_var(ir, d)) {
      int64_t sv = 0;
      IROperand s1 = tcc_ir_op_get_src1(ir, q);
      if (slcs_read_operand(ctx, member, st, s1, &sv)) {
        if (q->op == TCCIR_OP_LOAD && !irop_is_immediate(s1))
          sv = slcs_fit_int(sv, irop_get_btype(s1), s1.is_unsigned);
        slcs_write_dest(ir, st, d, sv, irop_get_btype(d));
      }
    }
  }

  /* 2. For remaining VARs, seed if defined at a single outside instruction dominating `entry_pred`
   *    (for loop-modified VARs, only when `!is_nested`). */
  int *ext_def_cnt = tcc_mallocz(sizeof(int) * (size_t)st->n_vars);
  int *ext_def_idx = tcc_malloc(sizeof(int) * (size_t)st->n_vars);
  for (int p = 0; p < st->n_vars; p++)
    ext_def_idx[p] = -1;

  for (int b = 0; b < cfg->num_blocks; b++) {
    if (member[b] || cfg->dom_tin[b] < 0)
      continue;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest)
        continue;
      int32_t dv = tcc_ir_op_dest_vreg(ir, q);
      if (dv < 0 || TCCIR_DECODE_VREG_TYPE(dv) != TCCIR_VREG_TYPE_VAR)
        continue;
      int pos = TCCIR_DECODE_VREG_POSITION(dv);
      if (pos >= 0 && pos < st->n_vars) {
        ext_def_cnt[pos]++;
        ext_def_idx[pos] = i;
      }
    }
  }

  for (int p = 0; p < st->n_vars; p++) {
    if (seen[p] || ext_def_cnt[p] != 1 || ext_def_idx[p] < 0)
      continue;
    if (is_nested && var_written_in_loop[p])
      continue;
    int di = ext_def_idx[p];
    int db = cfg->instr_to_block[di];
    if (!tcc_ir_cfg_dominates(cfg, db, entry_pred))
      continue;
    IRQuadCompact *dq = &ir->compact_instructions[di];
    IROperand d = tcc_ir_op_get_dest(ir, dq);
    int32_t dv = irop_get_vreg(d);
    if ((dq->op == TCCIR_OP_ASSIGN || dq->op == TCCIR_OP_STORE || dq->op == TCCIR_OP_LOAD) &&
        irop_dest_defines_vreg(d) && !slcs_is_escaped(ir, st->esc, dv) &&
        !tcc_ir_operand_names_volatile_var(ir, d)) {
      int64_t sv = 0;
      IROperand s1 = tcc_ir_op_get_src1(ir, dq);
      if (slcs_read_operand(ctx, member, st, s1, &sv)) {
        if (dq->op == TCCIR_OP_LOAD && !irop_is_immediate(s1))
          sv = slcs_fit_int(sv, irop_get_btype(s1), s1.is_unsigned);
        slcs_write_dest(ir, st, d, sv, irop_get_btype(d));
      }
    }
  }

  tcc_free(ext_def_idx);
  tcc_free(ext_def_cnt);
  tcc_free(seen);
}

static int slcs_eval_ext_const_op(IRSSAOptCtx *ctx, const uint8_t *member,
                                  IROperand s, int64_t *out)
{
  if (irop_is_immediate(s) && !s.is_lval) {
    *out = slcs_truncate(irop_get_imm64_ex(ctx->ir, s), IROP_BTYPE_INT32);
    return 1;
  }
  if (!s.is_lval && irop_get_tag(s) == IROP_TAG_VREG && !irop_is_llocal(s) &&
      !irop_is_sym(s) && !s.is_complex && !s.ldbl) {
    int64_t v = 0;
    if (!slcs_resolve_ext_temp(ctx, member, irop_get_vreg(s), &v, 0))
      return 0;
    *out = slcs_truncate(v, IROP_BTYPE_INT32);
    return 1;
  }
  return 0;
}

static void slcs_seed_entry_mem(IRSSAOptCtx *ctx, int entry_pred, int is_nested,
                                const uint8_t *member, SlcsState *st)
{
  if (st->n_mem <= 0)
    return;
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const IRBasicBlock *eb = &cfg->blocks[entry_pred];

  for (int k = 0; k < st->n_mem; k++) {
    int off = st->mem_off[k];
    int found = 0;
    for (int i = eb->end_idx - 1; i >= eb->start_idx; i--) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest)
        continue;
      IROperand d = tcc_ir_op_get_dest(ir, q);
      int doff = 0;
      if (!slcs_is_word_frame_slot(ir, d, &doff) || doff != off)
        continue;
      found = 1;
      int64_t sv = 0;
      if ((q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_ASSIGN) &&
          slcs_eval_ext_const_op(ctx, member, tcc_ir_op_get_src1(ir, q), &sv)) {
        st->mem[k].known = 1;
        st->mem[k].btype = IROP_BTYPE_INT32;
        st->mem[k].is_unsigned = (uint8_t)d.is_unsigned;
        st->mem[k].value = sv;
      }
      break;
    }
    if (found || (is_nested && st->mem_written[k]))
      continue;

    int def_blk = -1, def_idx = -1, multi_blk = 0;
    for (int b = 0; b < cfg->num_blocks && !multi_blk; b++) {
      if (member[b] || cfg->dom_tin[b] < 0)
        continue;
      for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
        IRQuadCompact *q = &ir->compact_instructions[i];
        if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest)
          continue;
        int doff = 0;
        if (slcs_is_word_frame_slot(ir, tcc_ir_op_get_dest(ir, q), &doff) && doff == off) {
          if (def_blk >= 0 && def_blk != b) {
            multi_blk = 1;
            break;
          }
          def_blk = b;
          def_idx = i;
        }
      }
    }
    if (def_blk >= 0 && !multi_blk && def_idx >= 0 &&
        tcc_ir_cfg_dominates(cfg, def_blk, entry_pred)) {
      IRQuadCompact *dq = &ir->compact_instructions[def_idx];
      IROperand d = tcc_ir_op_get_dest(ir, dq);
      int64_t sv = 0;
      if ((dq->op == TCCIR_OP_STORE || dq->op == TCCIR_OP_ASSIGN) &&
          slcs_eval_ext_const_op(ctx, member, tcc_ir_op_get_src1(ir, dq), &sv)) {
        st->mem[k].known = 1;
        st->mem[k].btype = IROP_BTYPE_INT32;
        st->mem[k].is_unsigned = (uint8_t)d.is_unsigned;
        st->mem[k].value = sv;
      }
    }
  }
}

static int slcs_try_loop(IRSSAOptCtx *ctx, const SlcsLoopCand *lc,
                         const uint8_t *member, const SlcsEsc *esc)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const int h = lc->header;
  if (lc->real_insns <= 0 || lc->real_insns > SLCS_MAX_SPAN)
    return 0;

  /* Verify every block/instruction in `member[]` is memory-free (except isolated
   * recorded frame-object 32-bit word slots), volatile-free, and uses only
   * supported opcodes and single-def SSA TEMPs. */
  SlcsState st;
  memset(&st, 0, sizeof(st));
  st.esc = esc;

  int max_tmp = -1, max_var = -1;
  int max_member_blk = h;
  for (int b = 0; b < cfg->num_blocks; b++) {
    if (!member[b])
      continue;
    if (b > max_member_blk)
      max_member_blk = b;
    for (IRPhiNode *phi = ctx->ssa->block_phis[b]; phi; phi = phi->next) {
      if (phi->is_complex || phi->ldbl || phi->btype == IROP_BTYPE_STRUCT)
        return 0;
      if (TCCIR_DECODE_VREG_TYPE(phi->dest_vreg) != TCCIR_VREG_TYPE_TEMP)
        return 0;
      int ppos = TCCIR_DECODE_VREG_POSITION(phi->dest_vreg);
      if (ppos > max_tmp)
        max_tmp = ppos;
    }
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP)
        continue;
      if (!slcs_op_supported(q->op) || tcc_ir_instr_access_is_volatile(ir, q))
        return 0;
      uint8_t bsh = tcc_ir_barrel_shift_at(ir, q);
      if (bsh) {
        if (q->op != TCCIR_OP_ADD && q->op != TCCIR_OP_SUB && q->op != TCCIR_OP_AND &&
            q->op != TCCIR_OP_OR && q->op != TCCIR_OP_XOR && q->op != TCCIR_OP_CMP)
          return 0;
        if ((bsh >> 5) < 1 || (bsh >> 5) > 4)
          return 0;
      }
      int is_call = (q->op == TCCIR_OP_FUNCCALLVAL || q->op == TCCIR_OP_FUNCCALLVOID);
      if (irop_config[q->op].has_dest && q->op != TCCIR_OP_JUMP && q->op != TCCIR_OP_JUMPIF &&
          q->op != TCCIR_OP_FUNCCALLVOID && q->op != TCCIR_OP_FUNCPARAMVOID) {
        IROperand d = tcc_ir_op_get_dest(ir, q);
        if (d.is_complex || d.ldbl || irop_get_btype(d) == IROP_BTYPE_STRUCT ||
            lcs_operand_is_volatile(ir, d))
          return 0;
        if (lcs_operand_is_memory(d)) {
          int moff = 0;
          if ((q->op != TCCIR_OP_STORE && q->op != TCCIR_OP_ASSIGN) ||
              !slcs_is_word_frame_slot(ir, d, &moff) ||
              slcs_find_or_add_mem(ctx, &st, moff, 1) < 0)
            return 0;
        } else {
          int32_t dvr = irop_get_vreg(d);
          if (dvr < 0 || !irop_dest_defines_vreg(d))
            return 0;
          int dty = TCCIR_DECODE_VREG_TYPE(dvr);
          int dpos = TCCIR_DECODE_VREG_POSITION(dvr);
          if (dty == TCCIR_VREG_TYPE_TEMP) {
            if (q->op == TCCIR_OP_STORE)
              return 0;
            IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, dvr);
            if (dvi && ssa_opt_def_total(dvi) != 1)
              return 0;
            if (dpos > max_tmp)
              max_tmp = dpos;
          } else if (dty == TCCIR_VREG_TYPE_VAR) {
            if (slcs_is_escaped(ir, esc, dvr))
              return 0;
            if (dpos > max_var)
              max_var = dpos;
          } else {
            return 0;
          }
        }
      }
      if (q->op != TCCIR_OP_JUMP && q->op != TCCIR_OP_JUMPIF && !is_call && q->op != TCCIR_OP_FUNCPARAMVOID) {
        for (int s = 0; s < 2; s++) {
          if (s == 0 ? !irop_config[q->op].has_src1 : !irop_config[q->op].has_src2)
            continue;
          if ((q->op == TCCIR_OP_FUNCPARAMVAL || q->op == TCCIR_OP_SWITCH_TABLE) && s == 1)
            continue;
          if (q->op == TCCIR_OP_SETIF)
            continue;
          IROperand so = tcc_ir_op_get_src1_or_2(ir, q, s != 0);
          if (so.is_complex || so.ldbl || irop_get_btype(so) == IROP_BTYPE_STRUCT ||
              lcs_operand_is_volatile(ir, so))
            return 0;
          if (lcs_operand_is_memory(so)) {
            int moff = 0;
            if (!slcs_is_word_frame_slot(ir, so, &moff) ||
                slcs_find_or_add_mem(ctx, &st, moff, 0) < 0)
              return 0;
            continue;
          }
          int32_t svr = irop_get_vreg(so);
          if (svr >= 0) {
            int sty = TCCIR_DECODE_VREG_TYPE(svr);
            int spos = TCCIR_DECODE_VREG_POSITION(svr);
            if (sty == TCCIR_VREG_TYPE_TEMP) {
              if (spos > max_tmp)
                max_tmp = spos;
            } else if (sty == TCCIR_VREG_TYPE_VAR) {
              if (slcs_is_escaped(ir, esc, svr))
                return 0;
              if (spos > max_var)
                max_var = spos;
            } else {
              return 0;
            }
          }
        }
      }
    }
  }

  if (max_tmp >= SLCS_MAX_POS || max_var >= SLCS_MAX_POS)
    return 0;

  st.n_tmps = max_tmp + 1;
  st.n_vars = max_var + 1;
  if (st.n_tmps > 0)
    st.tmps = tcc_mallocz(sizeof(SlcsSlot) * (size_t)st.n_tmps);
  uint8_t *var_written = NULL;
  if (st.n_vars > 0) {
    st.vars = tcc_mallocz(sizeof(SlcsSlot) * (size_t)st.n_vars);
    var_written = tcc_mallocz((size_t)st.n_vars);
    for (int b = 0; b < cfg->num_blocks; b++) {
      if (!member[b])
        continue;
      for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
        IRQuadCompact *q = &ir->compact_instructions[i];
        if (q->op != TCCIR_OP_NOP && irop_config[q->op].has_dest) {
          int32_t dv = tcc_ir_op_dest_vreg(ir, q);
          if (dv >= 0 && TCCIR_DECODE_VREG_TYPE(dv) == TCCIR_VREG_TYPE_VAR) {
            int p = TCCIR_DECODE_VREG_POSITION(dv);
            if (p >= 0 && p < st.n_vars)
              var_written[p] = 1;
          }
        }
      }
    }
    slcs_seed_entry_vars(ctx, lc->single_outside, lc->is_nested, member, var_written, &st);
  }
  if (st.n_mem > 0)
    slcs_seed_entry_mem(ctx, lc->single_outside, lc->is_nested, member, &st);

  /* Execute CFG trace starting from `single_outside -> h`. */
  int cur_blk = h, prev_blk = lc->single_outside;
  int outer_trips = 1, steps = 0;
  int exit_from = -1, exit_blk = -1;
  int sim_ok = 0;

  while (steps < SLCS_MAX_STEPS) {
    int nphi = 0;
    int32_t p_dst[SLCS_MAX_PHIS];
    int64_t p_val[SLCS_MAX_PHIS];
    uint8_t p_bt[SLCS_MAX_PHIS], p_uns[SLCS_MAX_PHIS];
    for (IRPhiNode *phi = ctx->ssa->block_phis[cur_blk]; phi; phi = phi->next) {
      if (nphi >= SLCS_MAX_PHIS)
        goto out;
      int32_t ov = -1;
      for (int k = 0; k < phi->num_operands; k++) {
        if (phi->operands[k].pred_block == prev_blk) {
          ov = phi->operands[k].vreg;
          break;
        }
      }
      if (ov < 0)
        goto out;
      int bt = phi->btype ? phi->btype : IROP_BTYPE_INT32;
      int64_t val = 0;
      if (!slcs_read_vreg(ctx, member, &st, ov, bt, phi->is_unsigned, &val))
        goto out;
      p_dst[nphi] = phi->dest_vreg;
      p_val[nphi] = val;
      p_bt[nphi] = (uint8_t)bt;
      p_uns[nphi] = (uint8_t)phi->is_unsigned;
      nphi++;
    }
    for (int k = 0; k < nphi; k++) {
      int pos = TCCIR_DECODE_VREG_POSITION(p_dst[k]);
      if (pos < 0 || pos >= st.n_tmps)
        goto out;
      st.tmps[pos].known = 1;
      st.tmps[pos].btype = p_bt[k];
      st.tmps[pos].is_unsigned = p_uns[k];
      st.tmps[pos].value = p_val[k];
    }

    const IRBasicBlock *bb = &cfg->blocks[cur_blk];
    int next_blk = -2;
    for (int pc = bb->start_idx; pc < bb->end_idx; pc++) {
      if (++steps > SLCS_MAX_STEPS)
        goto out;
      IRQuadCompact *q = &ir->compact_instructions[pc];
      TccIrOp op = q->op;
      if (op == TCCIR_OP_NOP || op == TCCIR_OP_FUNCPARAMVOID)
        continue;
      if (op == TCCIR_OP_JUMP) {
        next_blk = slcs_jump_target_blk(ctx, pc);
        break;
      }
      if (op == TCCIR_OP_SWITCH_TABLE) {
        int64_t sel = 0;
        if (!slcs_read_operand(ctx, member, &st, tcc_ir_op_get_src1(ir, q), &sel))
          goto out;
        int tid = (int)tcc_ir_op_src2_imm(ir, q);
        if (tid < 0 || tid >= ir->num_switch_tables)
          goto out;
        TCCIRSwitchTable *tbl = &ir->switch_tables[tid];
        int tgt_pc = tbl->default_target;
        if (sel >= tbl->min_val && sel <= tbl->max_val) {
          int64_t idx = sel - tbl->min_val;
          if (idx >= 0 && idx < tbl->num_entries && tbl->targets[idx] >= 0)
            tgt_pc = tbl->targets[idx];
        }
        if (tgt_pc < 0 || tgt_pc >= cfg->num_instrs)
          goto out;
        next_blk = cfg->instr_to_block[tgt_pc];
        break;
      }
      if (op == TCCIR_OP_JUMPIF) {
        if (!st.cmp_known)
          goto out;
        IROperand cnd_op = tcc_ir_op_get_src1(ir, q);
        if (!irop_is_immediate(cnd_op))
          goto out;
        int tok = (int)irop_get_imm64_ex(ir, cnd_op);
        int taken = st.cmp_is_fp
                        ? slcs_evaluate_fp_compare(st.cmp_v1, st.cmp_v2, tok, st.cmp_is_double)
                        : evaluate_compare_condition(st.cmp_v1, st.cmp_v2, tok);
        if (taken < 0)
          goto out;
        int taken_blk = slcs_jump_target_blk(ctx, pc);
        int ft_blk = slcs_other_succ(bb, taken_blk);
        next_blk = taken ? taken_blk : ft_blk;
        break;
      }
      if (op == TCCIR_OP_SETIF) {
        if (!st.cmp_known)
          goto out;
        IROperand cnd_op = tcc_ir_op_get_src1(ir, q);
        if (!irop_is_immediate(cnd_op))
          goto out;
        int tok = (int)irop_get_imm64_ex(ir, cnd_op);
        int res = st.cmp_is_fp
                      ? slcs_evaluate_fp_compare(st.cmp_v1, st.cmp_v2, tok, st.cmp_is_double)
                      : evaluate_compare_condition(st.cmp_v1, st.cmp_v2, tok);
        if (res < 0)
          goto out;
        IROperand d = tcc_ir_op_get_dest(ir, q);
        if (!slcs_write_dest(ir, &st, d, res, irop_get_btype(d)))
          goto out;
        continue;
      }
      if (op == TCCIR_OP_CMP) {
        int64_t v1 = 0, v2 = 0;
        if (!slcs_read_operand(ctx, member, &st, tcc_ir_op_get_src1(ir, q), &v1) ||
            !slcs_read_operand(ctx, member, &st, tcc_ir_op_get_src2(ir, q), &v2) ||
            !slcs_apply_barrel_shift(ir, q, &v2))
          goto out;
        st.cmp_v1 = v1;
        st.cmp_v2 = v2;
        st.cmp_known = 1;
        st.cmp_is_fp = 0;
        continue;
      }
      if (op == TCCIR_OP_TEST_ZERO) {
        int64_t v1 = 0;
        if (!slcs_read_operand(ctx, member, &st, tcc_ir_op_get_src1(ir, q), &v1))
          goto out;
        st.cmp_v1 = v1;
        st.cmp_v2 = 0;
        st.cmp_known = 1;
        st.cmp_is_fp = 0;
        continue;
      }
      if (op == TCCIR_OP_FUNCPARAMVAL) {
        uint32_t enc = (uint32_t)tcc_ir_op_src2_imm(ir, q);
        int call_id = TCCIR_DECODE_CALL_ID(enc);
        int pidx = TCCIR_DECODE_PARAM_IDX(enc);
        if (pidx < 0 || pidx >= SLCS_MAX_PARAMS)
          goto out;
        int64_t v = 0;
        IROperand s1 = tcc_ir_op_get_src1(ir, q);
        if (!slcs_read_operand(ctx, member, &st, s1, &v))
          goto out;
        int slot = call_id % SLCS_MAX_CALLS;
        st.calls[slot].params[pidx].known = 1;
        st.calls[slot].params[pidx].value = v;
        st.calls[slot].params[pidx].btype = (uint8_t)irop_get_btype(s1);
        continue;
      }
      if (op == TCCIR_OP_FUNCCALLVAL || op == TCCIR_OP_FUNCCALLVOID) {
        Sym *callee = tcc_ir_op_src1_sym(ir, q);
        if (!callee)
          goto out;
        const char *name = ir_opt_helper_table_name(callee);
        int is_double = 0, nargs = 0;
        int kind = slcs_classify_softcall(name, &is_double, &nargs);
        if (!kind)
          goto out;
        int is_flag_setter = (kind >= 20 && kind <= 23);
        if ((op == TCCIR_OP_FUNCCALLVOID) != is_flag_setter)
          goto out;
        uint32_t enc = (uint32_t)tcc_ir_op_src2_imm(ir, q);
        int slot = TCCIR_DECODE_CALL_ID(enc) % SLCS_MAX_CALLS;
        int64_t params[SLCS_MAX_PARAMS] = {0};
        for (int p = 0; p < nargs; p++) {
          if (!st.calls[slot].params[p].known)
            goto out;
          params[p] = st.calls[slot].params[p].value;
        }
        int64_t res = 0;
        int rbt = IROP_BTYPE_INT32;
        if (!slcs_eval_softcall(kind, is_double, &st, params, nargs, &res, &rbt))
          goto out;
        for (int p = 0; p < SLCS_MAX_PARAMS; p++)
          st.calls[slot].params[p].known = 0;
        if (op == TCCIR_OP_FUNCCALLVAL) {
          IROperand d = tcc_ir_op_get_dest(ir, q);
          if (!slcs_write_dest(ir, &st, d, res, irop_get_btype(d) ? irop_get_btype(d) : rbt))
            goto out;
        }
        continue;
      }
      if (op == TCCIR_OP_ASSIGN || op == TCCIR_OP_LOAD || op == TCCIR_OP_STORE) {
        int64_t v = 0;
        IROperand d = tcc_ir_op_get_dest(ir, q);
        IROperand s1 = tcc_ir_op_get_src1(ir, q);
        if (!slcs_read_operand(ctx, member, &st, s1, &v))
          goto out;
        int dbt = irop_get_btype(d);
        int sbt = irop_get_btype(s1);
        int is_fp = (sbt == IROP_BTYPE_FLOAT32 || sbt == IROP_BTYPE_FLOAT64 ||
                     dbt == IROP_BTYPE_FLOAT32 || dbt == IROP_BTYPE_FLOAT64);
        if (op == TCCIR_OP_LOAD && !irop_is_immediate(s1) && !is_fp)
          v = slcs_fit_int(v, sbt, s1.is_unsigned);
        int64_t stored = is_fp ? v : slcs_truncate(v, dbt);
        if (!slcs_write_dest(ir, &st, d, stored, dbt))
          goto out;
        continue;
      }

      /* Binary ALU operations. */
      int64_t v1 = 0, v2 = 0;
      IROperand d = tcc_ir_op_get_dest(ir, q);
      if (!slcs_read_operand(ctx, member, &st, tcc_ir_op_get_src1(ir, q), &v1) ||
          !slcs_read_operand(ctx, member, &st, tcc_ir_op_get_src2(ir, q), &v2) ||
          !slcs_apply_barrel_shift(ir, q, &v2))
        goto out;
      int dbt = irop_get_btype(d);
      int64_t result = 0;
      switch (op) {
      case TCCIR_OP_ADD: result = (int64_t)((uint64_t)v1 + (uint64_t)v2); break;
      case TCCIR_OP_SUB: result = (int64_t)((uint64_t)v1 - (uint64_t)v2); break;
      case TCCIR_OP_MUL: result = (int64_t)((uint64_t)v1 * (uint64_t)v2); break;
      case TCCIR_OP_AND: result = v1 & v2; break;
      case TCCIR_OP_OR:  result = v1 | v2; break;
      case TCCIR_OP_XOR: result = v1 ^ v2; break;
      case TCCIR_OP_SHL:
        if (v2 < 0 || v2 >= (dbt == IROP_BTYPE_INT64 ? 64 : 32))
          goto out;
        result = (int64_t)((uint64_t)v1 << v2);
        break;
      case TCCIR_OP_SHR:
        if (v2 < 0 || v2 >= (dbt == IROP_BTYPE_INT64 ? 64 : 32))
          goto out;
        result = (dbt == IROP_BTYPE_INT64) ? (int64_t)((uint64_t)v1 >> v2)
                                           : (int64_t)((uint32_t)v1 >> v2);
        break;
      case TCCIR_OP_SAR:
        if (v2 < 0 || v2 >= (dbt == IROP_BTYPE_INT64 ? 64 : 32))
          goto out;
        result = v1 >> v2;
        break;
      case TCCIR_OP_ROR: {
        uint32_t uv = (uint32_t)v1;
        uint32_t un = (uint32_t)v2 & 31u;
        result = (int64_t)(int32_t)(un ? ((uv >> un) | (uv << (32 - un))) : uv);
        break;
      }
      case TCCIR_OP_DIV:
        if (v2 == 0 || (v2 == -1 && ((dbt == IROP_BTYPE_INT64 && v1 == INT64_MIN) ||
                                     (dbt != IROP_BTYPE_INT64 && (int32_t)v1 == INT32_MIN))))
          goto out;
        result = v1 / v2;
        break;
      case TCCIR_OP_UDIV:
        if (v2 == 0)
          goto out;
        result = (dbt == IROP_BTYPE_INT64) ? (int64_t)((uint64_t)v1 / (uint64_t)v2)
                                           : (int64_t)((uint32_t)v1 / (uint32_t)v2);
        break;
      case TCCIR_OP_IMOD:
        if (v2 == 0 || (v2 == -1 && ((dbt == IROP_BTYPE_INT64 && v1 == INT64_MIN) ||
                                     (dbt != IROP_BTYPE_INT64 && (int32_t)v1 == INT32_MIN))))
          goto out;
        result = v1 % v2;
        break;
      case TCCIR_OP_UMOD:
        if (v2 == 0)
          goto out;
        result = (dbt == IROP_BTYPE_INT64) ? (int64_t)((uint64_t)v1 % (uint64_t)v2)
                                           : (int64_t)((uint32_t)v1 % (uint32_t)v2);
        break;
      default:
        goto out;
      }
      if (!slcs_write_dest(ir, &st, d, slcs_truncate(result, dbt), dbt))
        goto out;
    }

    if (next_blk == -2) {
      if (bb->num_succs != 1)
        goto out;
      next_blk = bb->succs[0];
    }
    if (next_blk < 0 || next_blk >= cfg->num_blocks)
      goto out;

    if (!member[next_blk]) {
      if (slcs_block_reads_flags(ir, &cfg->blocks[next_blk]))
        goto out;
      exit_from = cur_blk;
      exit_blk = next_blk;
      sim_ok = 1;
      break;
    }

    if (next_blk == h) {
      if (++outer_trips > SLCS_MAX_OUTER_TRIPS)
        goto out;
    }
    /* Reset transient call-argument / condition state across back-edges. */
    if (tcc_ir_cfg_dominates(cfg, next_blk, cur_blk)) {
      for (int c = 0; c < SLCS_MAX_CALLS; c++)
        for (int p = 0; p < SLCS_MAX_PARAMS; p++)
          st.calls[c].params[p].known = 0;
      st.cmp_known = 0;
      st.cmp_is_fp = 0;
    }
    prev_blk = cur_blk;
    cur_blk = next_blk;
  }

  if (!sim_ok || exit_blk < 0)
    goto out;

  /* Identify every SSA TEMP defined inside `member[]` that is live out (either
   * directly used in `!member[]` or referenced by `exit_blk`'s PHIs from `exit_from`),
   * and verify its simulated value is known. */
  uint8_t *def_in_loop = st.n_tmps > 0 ? tcc_mallocz((size_t)st.n_tmps) : NULL;
  uint8_t *live_out_tmp = st.n_tmps > 0 ? tcc_mallocz((size_t)st.n_tmps) : NULL;
  uint8_t *bsh_out_tmp = st.n_tmps > 0 ? tcc_mallocz((size_t)st.n_tmps) : NULL;

  for (int b = 0; b < cfg->num_blocks && def_in_loop; b++) {
    if (!member[b])
      continue;
    for (IRPhiNode *phi = ctx->ssa->block_phis[b]; phi; phi = phi->next) {
      int pos = TCCIR_DECODE_VREG_POSITION(phi->dest_vreg);
      if (pos >= 0 && pos < st.n_tmps)
        def_in_loop[pos] = 1;
    }
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op != TCCIR_OP_NOP && slcs_is_def_quad(ir, q)) {
        int32_t dvr = tcc_ir_op_dest_vreg(ir, q);
        if (TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP) {
          int pos = TCCIR_DECODE_VREG_POSITION(dvr);
          if (pos >= 0 && pos < st.n_tmps)
            def_in_loop[pos] = 1;
        }
      }
    }
  }

  for (IRPhiNode *phi = ctx->ssa->block_phis[exit_blk]; phi; phi = phi->next) {
    int32_t ov = -1;
    for (int k = 0; k < phi->num_operands; k++) {
      if (phi->operands[k].pred_block == exit_from) {
        ov = phi->operands[k].vreg;
        break;
      }
    }
    if (ov < 0) {
      tcc_free(def_in_loop); tcc_free(live_out_tmp); tcc_free(bsh_out_tmp);
      goto out;
    }
    if (TCCIR_DECODE_VREG_TYPE(ov) == TCCIR_VREG_TYPE_TEMP) {
      int pos = TCCIR_DECODE_VREG_POSITION(ov);
      if (pos >= 0 && pos < st.n_tmps && def_in_loop[pos])
        live_out_tmp[pos] = 1;
    }
  }

  for (int b = 0; b < cfg->num_blocks && def_in_loop; b++) {
    if (member[b])
      continue;
    for (IRPhiNode *phi = ctx->ssa->block_phis[b]; phi; phi = phi->next) {
      for (int k = 0; k < phi->num_operands; k++) {
        int pb = phi->operands[k].pred_block;
        if (pb >= 0 && pb < cfg->num_blocks && member[pb])
          continue;
        int32_t ov = phi->operands[k].vreg;
        if (ov >= 0 && TCCIR_DECODE_VREG_TYPE(ov) == TCCIR_VREG_TYPE_TEMP) {
          int pos = TCCIR_DECODE_VREG_POSITION(ov);
          if (pos >= 0 && pos < st.n_tmps && def_in_loop[pos])
            live_out_tmp[pos] = 1;
        }
      }
    }
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP)
        continue;
      IROperand ops[4];
      int nops = 0, src2_slot = -1;
      if (irop_config[q->op].has_dest && !slcs_is_def_quad(ir, q))
        ops[nops++] = tcc_ir_op_get_dest(ir, q);
      if (irop_config[q->op].has_src1)
        ops[nops++] = tcc_ir_op_get_src1(ir, q);
      if (irop_config[q->op].has_src2) {
        src2_slot = nops;
        ops[nops++] = tcc_ir_op_get_src2(ir, q);
      }
      if (ir_op_has(q->op, IROP_A_SLOT3) && tcc_ir_op_has_value_slot3(q->op))
        ops[nops++] = ir->iroperand_pool[q->operand_base + 3];
      for (int k = 0; k < nops; k++) {
        int32_t vr = irop_get_vreg(ops[k]);
        if (vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP) {
          int pos = TCCIR_DECODE_VREG_POSITION(vr);
          if (pos >= 0 && pos < st.n_tmps && def_in_loop[pos]) {
            live_out_tmp[pos] = 1;
            if (k == src2_slot && tcc_ir_barrel_shift_at(ir, q))
              bsh_out_tmp[pos] = 1;
          }
        }
      }
    }
  }

  for (int p = 0; p < st.n_tmps; p++) {
    if (live_out_tmp[p] && !st.tmps[p].known) {
      tcc_free(def_in_loop); tcc_free(live_out_tmp); tcc_free(bsh_out_tmp);
      goto out;
    }
  }
  for (int p = 0; p < st.n_vars; p++) {
    if (var_written[p] && !st.vars[p].known) {
      tcc_free(def_in_loop); tcc_free(live_out_tmp); tcc_free(bsh_out_tmp);
      goto out;
    }
  }
  for (int k = 0; k < st.n_mem; k++) {
    if (st.mem_written[k] && !st.mem[k].known) {
      tcc_free(def_in_loop); tcc_free(live_out_tmp); tcc_free(bsh_out_tmp);
      goto out;
    }
  }

  const int nb_orig = cfg->num_blocks;
  int map_n = (ctx->vinfo_cap > ir->next_temporary_variable ? ctx->vinfo_cap : ir->next_temporary_variable) +
              st.n_tmps + 64;
  int32_t *cur_map = tcc_malloc(sizeof(int32_t) * (size_t)map_n);
  for (int i = 0; i < map_n; i++)
    cur_map[i] = -1;

  ssa_edit_begin(ctx);
  int ph = ssa_edit_preheader(ctx, h);
  if (ph < 0) {
    ssa_edit_abort(ctx);
    tcc_free(cur_map);
    tcc_free(def_in_loop); tcc_free(live_out_tmp); tcc_free(bsh_out_tmp);
    goto out;
  }

  /* Snapshot exit_blk's PHI operands from `exit_from` before clearing `member[]`. */
  int32_t ep_orig[SLCS_MAX_PHIS];
  int nep = 0;
  for (IRPhiNode *phi = ctx->ssa->block_phis[exit_blk]; phi; phi = phi->next) {
    if (nep >= SLCS_MAX_PHIS) {
      ssa_edit_abort(ctx);
      tcc_free(cur_map);
      tcc_free(def_in_loop); tcc_free(live_out_tmp); tcc_free(bsh_out_tmp);
      goto out;
    }
    int32_t ov = -1;
    for (int k = 0; k < phi->num_operands; k++)
      if (phi->operands[k].pred_block == exit_from) { ov = phi->operands[k].vreg; break; }
    ep_orig[nep++] = ov;
  }

  int u = ssa_edit_new_block(ctx, max_member_blk);
  for (int p = 0; p < st.n_tmps; p++) {
    if (!live_out_tmp[p])
      continue;
    int32_t ovr = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, p);
    if (!bsh_out_tmp[p]) {
      int32_t nvr = ssa_edit_alloc_temp(ctx, ovr);
      if (p < map_n)
        cur_map[p] = nvr;
    } else if (p < map_n) {
      cur_map[p] = ovr;
    }
  }

  /* Wire `exit_blk` PHIs for `u -> exit_blk` BEFORE clearing `member[]`, then drop
   * `member[]` preds and clear `member[]` so any `bsh_out_tmp` can redefine `ovr`. */
  ssa_edit_add_phi_edge_copy(ctx, exit_blk, u, exit_from, cur_map, map_n);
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

  /* Emit residual constant definitions into `u` (still `e->cur_blk`). */
  for (int p = 0; p < st.n_tmps; p++) {
    if (!live_out_tmp[p])
      continue;
    int bt = st.tmps[p].btype ? st.tmps[p].btype : IROP_BTYPE_INT32;
    int32_t dvr = (p < map_n && cur_map[p] >= 0) ? cur_map[p] : TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, p);
    IROperand d = irop_make_vreg(dvr, bt);
    d.is_unsigned = st.tmps[p].is_unsigned;
    IROperand s = slcs_residual_src(ir, bt, st.tmps[p].value);
    ssa_edit_append(ctx, TCCIR_OP_ASSIGN, d, s, IROP_NONE);
  }
  for (int p = 0; p < st.n_vars; p++) {
    if (!var_written[p])
      continue;
    int bt = st.vars[p].btype ? st.vars[p].btype : IROP_BTYPE_INT32;
    int32_t dvr = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_VAR, p);
    IROperand d = irop_make_vreg(dvr, bt);
    d.is_unsigned = st.vars[p].is_unsigned;
    IROperand s = slcs_residual_src(ir, bt, st.vars[p].value);
    ssa_edit_append(ctx, TCCIR_OP_ASSIGN, d, s, IROP_NONE);
  }
  for (int k = 0; k < st.n_mem; k++) {
    if (!st.mem_written[k])
      continue;
    IROperand d = irop_make_stackoff(-1, st.mem_off[k], 1, 0, IROP_BTYPE_INT32);
    d.is_unsigned = st.mem[k].is_unsigned;
    IROperand s = slcs_residual_src(ir, IROP_BTYPE_INT32, st.mem[k].value);
    ssa_edit_append(ctx, TCCIR_OP_STORE, d, s, IROP_NONE);
  }
  ssa_edit_jump(ctx, exit_blk);
  ssa_edit_redirect(ctx, ph, h, u);
  ssa_edit_commit(ctx);
  (void)ep_orig;

  for (int p = 0; p < st.n_tmps; p++) {
    if (live_out_tmp[p] && !bsh_out_tmp[p] && p < map_n && cur_map[p] >= 0) {
      int32_t ovr = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, p);
      if (ovr != cur_map[p])
        ssa_opt_replace_all_uses(ctx, ovr, cur_map[p]);
    }
  }
  tcc_ir_ssa_opt_rebuild(ctx);

  tcc_free(cur_map);
  tcc_free(def_in_loop);
  tcc_free(live_out_tmp);
  tcc_free(bsh_out_tmp);
  tcc_free(var_written);
  tcc_free(st.vars);
  tcc_free(st.tmps);
  return 1;

out:
  tcc_free(var_written);
  tcc_free(st.vars);
  tcc_free(st.tmps);
  return 0;
}

static int slcs_pass_once(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  if (!cfg->dom_tin)
    tcc_ir_cfg_compute_dominators(cfg);

  const int nb = cfg->num_blocks;
  uint8_t *member = tcc_malloc((size_t)nb);
  uint8_t *other_m = tcc_malloc((size_t)nb);
  int *work = tcc_malloc(sizeof(int) * (size_t)nb);
  SlcsLoopCand *cands = tcc_malloc(sizeof(SlcsLoopCand) * (size_t)(nb > 0 ? nb : 1));
  int nc = 0;

  for (int h = 0; h < nb; h++) {
    SlcsLoopCand lc;
    if (slcs_collect_loop(ir, cfg, h, member, work, &lc))
      cands[nc++] = lc;
  }
  for (int i = 0; i < nc; i++) {
    SlcsLoopCand dummy;
    slcs_collect_loop(ir, cfg, cands[i].header, other_m, work, &dummy);
    for (int j = 0; j < nc; j++) {
      if (i != j && other_m[cands[j].header])
        cands[j].is_nested = 1;
    }
  }

  SlcsEsc esc;
  slcs_collect_escaped(ir, &esc);

  int changed = 0;
  /* Outermost candidates first; fall back to nested candidates if an outer loop
   * is runtime-bounded while its inner loop is constant. */
  for (int pass_nested = 0; pass_nested < 2 && !changed; pass_nested++) {
    for (int i = 0; i < nc && !changed; i++) {
      if (cands[i].is_nested != pass_nested)
        continue;
      SlcsLoopCand lc;
      if (!slcs_collect_loop(ir, cfg, cands[i].header, member, work, &lc))
        continue;
      lc.is_nested = cands[i].is_nested;
      changed = slcs_try_loop(ctx, &lc, member, &esc);
    }
  }

  tcc_free(cands);
  tcc_free(work);
  tcc_free(other_m);
  tcc_free(member);
  return changed;
}

int ssa_opt_loop_const_sim_ssa(IRSSAOptCtx *ctx)
{
  if (!ctx || !ctx->ir || !ctx->cfg || !ctx->ssa ||
      tcc_ir_opt_pass_disabled("ssa:loop_const_sim"))
    return 0;
  TCCIRState *ir = ctx->ir;
  if (ir->func_has_asm_goto || ctx->cfg->label_block)
    return 0;
  if (!ssa_opt_cfg_has_loop(ctx->cfg))
    return 0;
  ssa_opt_refresh_cfg(ctx);
  if (!ssa_opt_cfg_has_loop(ctx->cfg))
    return 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    TccIrOp op = ir->compact_instructions[i].op;
    if (op == TCCIR_OP_IJUMP || op == TCCIR_OP_SETJMP || op == TCCIR_OP_NL_SETJMP)
      return 0;
  }

  int total = 0;
  for (int pass = 0; pass < 8; pass++) {
    int ch = slcs_pass_once(ctx);
    if (!ch)
      break;
    total += ch;
  }
  return total;
}

#undef SLCS_MAX_OUTER_TRIPS
#undef SLCS_MAX_STEPS
#undef SLCS_MAX_SPAN
#undef SLCS_MAX_POS
#undef SLCS_MAX_PARAMS
#undef SLCS_MAX_CALLS
#undef SLCS_MAX_PHIS
#undef SLCS_MAX_ESC
#undef SLCS_MAX_MEM
