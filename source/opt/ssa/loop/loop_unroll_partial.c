/*
 *  TCC IR - SSA loop: partial unrolling of counted loops with a runtime trip count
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

/* Shapes, the trip-count arithmetic and the cost model:
 * docs/optimizations/loop_unroll_partial.md.
 * Runs in SSA form on cfg_edit.c (ssa_edit_copy_block / ssa_edit_copy_block_body). */

#define USING_GLOBALS

#include "ir.h"
#include "ssa_opt.h"
#include "opt_loop_utils.h"
#include "loop_cand.h"
#include "opt_utils.h"
#include "opt_xform.h"
#include "memory/unique_ptr.h"

#define PU_MAX_BODY   48
#define PU_MAX_BIV     4
#define PU_MAX_PHIS   16
#define PU_MAX_TEMPS  48
#define PU_MAX_CHAIN  16
#define PU_MAX_SPAN  160
#define PU_MAX_STEP  (1 << 16)

#ifdef TCC_TARGET_X86_64
#define PU_BODY_X4 6
#define PU_BODY_X2 16
#define PU_MAX_LIVE_IN 10
#define PU_FN_BUDGET 512
#define PU_EXACT_ONLY 0
#define PU_FREE_BIV_COPIES 0
#else
#define PU_FREE_BIV_COPIES 1 /* `T <- p + #c; *T` is one [p, #c] access */
#define PU_EXACT_ONLY 0
#define PU_BODY_X4 0
#define PU_BODY_X2 3
#define PU_MAX_LIVE_IN 4
#define PU_FN_BUDGET 128
#endif

TCC_DBG_ENV_INT(pu_factor_env, "TCC_UNROLL_FACTOR", 0)
TCC_DBG_ENV_FLAG(pu_trace, "TCC_UNROLL_TRACE")
TCC_DBG_ENV_INT(pu_body_env, "TCC_UNROLL_BODY", PU_BODY_X2)
TCC_DBG_ENV_INT(pu_live_env, "TCC_UNROLL_LIVE", PU_MAX_LIVE_IN)
TCC_DBG_ENV_INT(pu_exact_env, "TCC_UNROLL_EXACT", PU_EXACT_ONLY)

typedef struct PuBiv
{
  int is_phi;         /* 1 = SSA header PHI, 0 = VAR/PARAM stepped in-place */
  int32_t vr;         /* header PHI dest_vreg (is_phi), or VAR/PARAM vreg */
  int32_t phi_entry_vr;
  int32_t phi_latch_vr;
  int64_t step;
  int def_pos;        /* sequence position writing vr (or defining phi_latch_vr) */
  int copy_pos;       /* sequence position of `T0 <- vr`, or -1 */
  int add_pos;        /* sequence position of `T1 <- vr|T0 +- #imm`, or -1 */
  int def_instr;
  int copy_instr;
  int add_instr;
  int copy_dead;      /* skipped in copies */
  int add_dead;       /* skipped in copies */
  int32_t t0, t1;     /* copy/add TEMPs, or -1 */
  IROperand dest;     /* value operand of vr */
  IROperand imm;      /* step immediate operand */
} PuBiv;

typedef struct PuHdrPhi
{
  int32_t dest_vr;
  int32_t entry_vr;
  int32_t latch_vr;
  int btype;
  uint8_t is_unsigned;
  uint8_t is_complex;
  uint8_t ldbl;
} PuHdrPhi;

typedef struct PuLoop
{
  int header_b, latch_b;
  int exit_b;          /* direct out-of-loop successor of header/latch */
  int real_exit_b;     /* target after a pure JUMP-only exit stub */
  int exit_pred_in_R;  /* predecessor of real_exit_b coming from R */
  int chain[PU_MAX_CHAIN];
  int nchain;
  int seq[PU_MAX_SPAN];
  int nseq;
  int start, end;      /* diagnostic min/max instruction index */
  int top;             /* 1 = top-tested header, 0 = bottom-tested latch */
  int cmp, jif, back;  /* instruction indices */
  int cmp_pos, jif_pos;
  int pre;             /* top-tested header has body ops before CMP */
  int jcond_to_hdr;    /* condition token under which bottom test stays in R */
  int jcond_to_exit;   /* condition token under which top test leaves R */
  PuBiv biv[PU_MAX_BIV];
  int nbiv, ctl;
  PuHdrPhi phis[PU_MAX_PHIS]; /* non-BIV carried header PHIs */
  int nphis;
  int iv_src1;         /* control IV is CMP's src1 */
  int tst_op;          /* CMP or TEST_ZERO */
  int alias;           /* 0 = vr, 1 = t0, 2 = t1 */
  int64_t e;           /* `iv + e` is the value a test in front of trip 0 reads */
  int legacy;          /* CMP with !pre and e == 0 */
  IROperand n;
  int cond;            /* continue while `iv cond n` */
  int ncopy;
  int ncost;
  int32_t temps[PU_MAX_TEMPS];
  int ntemps;
} PuLoop;

static IROperand pu_imm(int64_t v, int bt)
{
  return irop_make_imm32(-1, (int32_t)v, bt);
}

static int pu_last_non_nop(TCCIRState *ir, const IRBasicBlock *bb)
{
  for (int i = bb->end_idx - 1; i >= bb->start_idx; i--)
    if (ir->compact_instructions[i].op != TCCIR_OP_NOP)
      return i;
  return -1;
}

static int pu_prev_non_nop(TCCIRState *ir, const IRBasicBlock *bb, int before)
{
  for (int i = before - 1; i >= bb->start_idx; i--)
    if (ir->compact_instructions[i].op != TCCIR_OP_NOP)
      return i;
  return -1;
}

static int pu_is_def_quad(TCCIRState *ir, const IRQuadCompact *q)
{
  if (!irop_config[q->op].has_dest)
    return 0;
  if (q->op == TCCIR_OP_STORE_INDEXED || q->op == TCCIR_OP_STORE_POSTINC ||
      q->op == TCCIR_OP_FUNCPARAMVAL || q->op == TCCIR_OP_FUNCPARAMVOID)
    return 0;
  if (q->op == TCCIR_OP_STORE && tcc_ir_op_get_dest(ir, (IRQuadCompact *)q).is_lval)
    return 0;
  return 1;
}

/* Materialize an explicit RETURNVOID block when any branch jumps to the end of
 * compact_instructions so every loop exit is a real CFG block. */
static void pu_materialize_epilogue_void(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const int n = ir->next_instruction_index;
  if (n <= 0 || !cfg || cfg->num_blocks <= 0)
    return;

  int need = 0;
  for (int i = 0; i < n && !need; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if ((q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF) &&
        (int)tcc_ir_op_dest_imm(ir, q) == n)
      need = 1;
  }
  if (!need) {
    int li = pu_last_non_nop(ir, &cfg->blocks[cfg->num_blocks - 1]);
    if (li >= 0 && ir->compact_instructions[li].op == TCCIR_OP_JUMPIF)
      need = 1;
  }
  if (!need)
    return;

  const int nb = cfg->num_blocks;
  unique_ptr(int) keep = tcc_malloc(sizeof(int) * (size_t)(nb + 1));
  unique_ptr(int) ends = tcc_malloc(sizeof(int) * (size_t)(nb + 1));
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
    if (ctx->ssa->block_after && new_cfg->num_blocks > ctx->ssa->block_after_len) {
      int old_len = ctx->ssa->block_after_len;
      ctx->ssa->block_after = tcc_realloc(ctx->ssa->block_after,
                                          sizeof(int) * (size_t)new_cfg->num_blocks);
      for (int b = old_len; b < new_cfg->num_blocks; b++)
        ctx->ssa->block_after[b] = -1;
      ctx->ssa->block_after_len = new_cfg->num_blocks;
    }
  } else {
    const int nnb = new_cfg->num_blocks;
    unique_ptr(int) in_b = tcc_malloc(sizeof(int) * (size_t)nb);
    unique_ptr(int) out_b = tcc_malloc(sizeof(int) * (size_t)nb);
    for (int ob = 0; ob < nb; ob++) {
      int s = keep[ob], en = ends[ob];
      in_b[ob] = (s >= 0 && s < new_cfg->num_instrs) ? new_cfg->instr_to_block[s] : 0;
      out_b[ob] = (en > s && en - 1 < new_cfg->num_instrs) ? new_cfg->instr_to_block[en - 1] : in_b[ob];
    }
    IRPhiNode **nphis = tcc_mallocz(sizeof(IRPhiNode *) * (size_t)nnb);
    for (int ob = 0; ob < nb; ob++)
      nphis[in_b[ob]] = ctx->ssa->block_phis[ob];
    for (int b = 0; b < nnb; b++)
      for (IRPhiNode *phi = nphis[b]; phi; phi = phi->next)
        for (int k = 0; k < phi->num_operands; k++) {
          int op = phi->operands[k].pred_block;
          if (op >= 0 && op < nb)
            phi->operands[k].pred_block = out_b[op];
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
  }
  tcc_ir_cfg_free(cfg);
  ctx->cfg = new_cfg;
  ctx->ssa->cfg = new_cfg;
  tcc_ir_ssa_opt_rebuild(ctx);
}

/* Operand slots of Q: 0 dest, 1 src1, 2 src2, 3 the fourth pool slot. */
static int pu_slots(TCCIRState *ir, IRQuadCompact *q, IROperand o[4])
{
  int m = 0, k = q->operand_base;
  if (irop_config[q->op].has_dest)
    o[0] = ir->iroperand_pool[k++], m |= 1;
  if (irop_config[q->op].has_src1)
    o[1] = ir->iroperand_pool[k++], m |= 2;
  if (irop_config[q->op].has_src2)
    o[2] = ir->iroperand_pool[k++], m |= 4;
  if (ir_op_has(q->op, IROP_A_SLOT3))
    o[3] = ir->iroperand_pool[q->operand_base + 3], m |= 8;
  return m;
}

static int pu_body_op_ok(int op)
{
  switch (op)
  {
  case TCCIR_OP_ADD: case TCCIR_OP_SUB: case TCCIR_OP_MUL: case TCCIR_OP_MLA:
  case TCCIR_OP_UMULL: case TCCIR_OP_SMULL: case TCCIR_OP_DIV: case TCCIR_OP_UDIV:
  case TCCIR_OP_UMOD: case TCCIR_OP_IMOD: case TCCIR_OP_PDIV:
  case TCCIR_OP_AND: case TCCIR_OP_OR: case TCCIR_OP_XOR: case TCCIR_OP_SHL:
  case TCCIR_OP_SAR: case TCCIR_OP_SHR: case TCCIR_OP_ROR:
  case TCCIR_OP_CMP: case TCCIR_OP_SETIF: case TCCIR_OP_TEST_ZERO: case TCCIR_OP_SELECT:
  case TCCIR_OP_LOAD: case TCCIR_OP_STORE: case TCCIR_OP_ASSIGN: case TCCIR_OP_LEA:
  case TCCIR_OP_LOAD_INDEXED: case TCCIR_OP_STORE_INDEXED:
  case TCCIR_OP_UBFX: case TCCIR_OP_SBFX: case TCCIR_OP_BFI: case TCCIR_OP_ZEXT:
  case TCCIR_OP_FADD: case TCCIR_OP_FSUB: case TCCIR_OP_FMUL: case TCCIR_OP_FDIV:
  case TCCIR_OP_FNEG: case TCCIR_OP_FCMP: case TCCIR_OP_FMIN: case TCCIR_OP_FMAX:
  case TCCIR_OP_CVT_FTOF: case TCCIR_OP_CVT_ITOF: case TCCIR_OP_CVT_FTOI:
  case TCCIR_OP_CLZ: case TCCIR_OP_RBIT: case TCCIR_OP_REV: case TCCIR_OP_REV16:
    return 1;
  }
  return 0;
}

static int pu_int_btype_ok(int bt)
{
#if PTR_SIZE == 8
  return bt == IROP_BTYPE_INT32 || bt == IROP_BTYPE_INT64;
#else
  return bt == IROP_BTYPE_INT32;
#endif
}

static int pu_biv_find(const PuLoop *L, int32_t vr)
{
  if (vr < 0)
    return -1;
  for (int b = 0; b < L->nbiv; b++) {
    if (L->biv[b].vr == vr)
      return b;
    if (L->biv[b].is_phi && L->biv[b].t1 == vr)
      return b;
  }
  return -1;
}

static int pu_phi_find(const PuLoop *L, int32_t vr)
{
  if (vr < 0)
    return -1;
  for (int p = 0; p < L->nphis; p++)
    if (L->phis[p].dest_vr == vr)
      return p;
  return -1;
}

static int pu_temp_find(const PuLoop *L, int32_t vr)
{
  if (vr < 0)
    return -1;
  for (int t = 0; t < L->ntemps; t++)
    if (L->temps[t] == vr)
      return t;
  return -1;
}

static int pu_pos_of(const PuLoop *L, int instr_idx)
{
  for (int p = 0; p < L->nseq; p++)
    if (L->seq[p] == instr_idx)
      return p;
  return -1;
}

static int pu_ctl_pos(const PuLoop *L, int pos)
{
  return pos == L->cmp_pos || pos == L->jif_pos;
}

static int pu_defs_in_seq(TCCIRState *ir, const PuLoop *L, int32_t vr, int *last_pos)
{
  int n = 0;
  for (int p = 0; p < L->nseq; p++) {
    IRQuadCompact *q = &ir->compact_instructions[L->seq[p]];
    if (!pu_is_def_quad(ir, q))
      continue;
    IROperand d = tcc_ir_op_get_dest(ir, q);
    if (irop_get_vreg(d) == vr && irop_dest_defines_vreg(d))
      n++, *last_pos = p;
  }
  return n;
}

static int pu_biv_var_ok(TCCIRState *ir, IROperand d)
{
  int32_t v = irop_get_vreg(d);
  if (v < 0 || !irop_dest_defines_vreg(d) || !pu_int_btype_ok(irop_get_btype(d)) ||
      tcc_ir_operand_names_volatile_var(ir, d))
    return 0;
  int t = TCCIR_DECODE_VREG_TYPE(v);
  if (t != TCCIR_VREG_TYPE_VAR && t != TCCIR_VREG_TYPE_PARAM)
    return 0;
  return !tcc_ir_vreg_flag_addrtaken_get(ir, v) &&
         !ir_opt_vreg_address_taken_between(ir, v, 0, ir->next_instruction_index - 1);
}

static int pu_step_add(TCCIRState *ir, IRQuadCompact *q, int64_t *step)
{
  if ((q->op != TCCIR_OP_ADD && q->op != TCCIR_OP_SUB) || tcc_ir_barrel_shift_at(ir, q))
    return 0;
  IROperand d = tcc_ir_op_get_dest(ir, q), s1 = tcc_ir_op_get_src1(ir, q), s2 = tcc_ir_op_get_src2(ir, q);
  if (!irop_is_immediate(s2) || !irop_is_vreg_value(s1) || irop_get_btype(s1) != irop_get_btype(d))
    return 0;
  int64_t imm = irop_get_imm64_ex(ir, s2);
  *step = q->op == TCCIR_OP_ADD ? imm : -imm;
  return *step != 0;
}

static int pu_copy_of_seq(IRSSAOptCtx *ctx, const PuLoop *L, int32_t t, int32_t v, int bt, int hi_pos, int *at_pos)
{
  TCCIRState *ir = ctx->ir;
  if (t < 0 || TCCIR_DECODE_VREG_TYPE(t) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, t);
  if (ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
    return 0;
  int pos = pu_pos_of(L, vi->def_instr);
  if (pos < 0 || pos >= hi_pos || pu_ctl_pos(L, pos))
    return 0;
  IRQuadCompact *cq = &ir->compact_instructions[vi->def_instr];
  if (cq->op != TCCIR_OP_ASSIGN && cq->op != TCCIR_OP_LOAD)
    return 0;
  IROperand cs = tcc_ir_op_get_src1(ir, cq);
  if (irop_get_vreg(cs) != v || !irop_is_vreg_value(cs) || irop_get_btype(cs) != bt)
    return 0;
  *at_pos = pos;
  return 1;
}

/* Match an SSA header PHI `phi` as a BIV, or return 0 so it becomes a carried PHI. */
static int pu_match_phi_biv(IRSSAOptCtx *ctx, const PuLoop *L, const IRPhiNode *phi,
                            int32_t entry_vr, int32_t latch_vr, PuBiv *b)
{
  TCCIRState *ir = ctx->ir;
  if (!pu_int_btype_ok(phi->btype) || phi->is_complex || phi->ldbl)
    return 0;
  if (latch_vr < 0 || TCCIR_DECODE_VREG_TYPE(latch_vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, latch_vr);
  if (ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
    return 0;
  int step_pos = pu_pos_of(L, vi->def_instr);
  if (step_pos < 0 || pu_ctl_pos(L, step_pos))
    return 0;
  IRQuadCompact *aq = &ir->compact_instructions[vi->def_instr];
  int64_t step = 0;
  if (!pu_step_add(ir, aq, &step) || irop_get_btype(tcc_ir_op_get_dest(ir, aq)) != phi->btype)
    return 0;
  int32_t sv = irop_get_vreg(tcc_ir_op_get_src1(ir, aq));
  int copy_pos = -1;
  int32_t t0 = -1;
  if (sv != phi->dest_vreg) {
    if (!pu_copy_of_seq(ctx, L, sv, phi->dest_vreg, phi->btype, step_pos, &copy_pos))
      return 0;
    t0 = sv;
  }
  memset(b, 0, sizeof(*b));
  b->is_phi = 1;
  b->vr = phi->dest_vreg;
  b->phi_entry_vr = entry_vr;
  b->phi_latch_vr = latch_vr;
  b->step = step;
  b->def_pos = b->add_pos = step_pos;
  b->def_instr = b->add_instr = vi->def_instr;
  b->copy_pos = copy_pos;
  b->copy_instr = (copy_pos >= 0) ? L->seq[copy_pos] : -1;
  b->t0 = t0;
  b->t1 = latch_vr;
  b->add_dead = 1;
  b->dest = irop_make_vreg(phi->dest_vreg, phi->btype);
  b->dest.is_unsigned = phi->is_unsigned;
  b->imm = tcc_ir_op_get_src2(ir, aq);
  return 1;
}

/* Match an in-place VAR/PARAM BIV at sequence position `pos`. */
static int pu_match_biv(IRSSAOptCtx *ctx, PuLoop *L, int pos, PuBiv *b)
{
  TCCIRState *ir = ctx->ir;
  int i = L->seq[pos];
  IRQuadCompact *q = &ir->compact_instructions[i];
  if (!pu_is_def_quad(ir, q))
    return 0;
  IROperand d = tcc_ir_op_get_dest(ir, q);
  if (!pu_biv_var_ok(ir, d))
    return 0;
  int32_t v = irop_get_vreg(d);
  int bt = irop_get_btype(d), last_pos = -1;
  if (pu_defs_in_seq(ir, L, v, &last_pos) != 1)
    return 0;
  memset(b, 0, sizeof(*b));
  b->is_phi = 0;
  b->vr = v;
  b->phi_entry_vr = b->phi_latch_vr = -1;
  b->def_pos = pos;
  b->def_instr = i;
  b->copy_pos = b->add_pos = -1;
  b->copy_instr = b->add_instr = -1;
  b->t0 = b->t1 = -1;
  b->dest = d;
  int add_pos = pos;
  if (q->op == TCCIR_OP_ASSIGN || q->op == TCCIR_OP_STORE) {
    IROperand s1 = tcc_ir_op_get_src1(ir, q);
    int32_t t1 = irop_get_vreg(s1);
    if (t1 < 0 || TCCIR_DECODE_VREG_TYPE(t1) != TCCIR_VREG_TYPE_TEMP ||
        !irop_is_vreg_value(s1) || irop_get_btype(s1) != bt)
      return 0;
    IRSSAVregInfo *vi1 = ssa_opt_vinfo(ctx, t1);
    if (ssa_opt_def_total(vi1) != 1 || vi1->def_instr < 0)
      return 0;
    add_pos = pu_pos_of(L, vi1->def_instr);
    if (add_pos < 0 || add_pos >= pos || pu_ctl_pos(L, add_pos))
      return 0;
    b->add_pos = add_pos;
    b->add_instr = vi1->def_instr;
    b->t1 = t1;
  }
  IRQuadCompact *aq = &ir->compact_instructions[L->seq[add_pos]];
  if (!pu_step_add(ir, aq, &b->step) || irop_get_btype(tcc_ir_op_get_dest(ir, aq)) != bt)
    return 0;
  b->imm = tcc_ir_op_get_src2(ir, aq);
  int32_t sv = irop_get_vreg(tcc_ir_op_get_src1(ir, aq));
  if (sv == v)
    return 1;
  if (!pu_copy_of_seq(ctx, L, sv, v, bt, add_pos, &b->copy_pos))
    return 0;
  b->copy_instr = L->seq[b->copy_pos];
  b->t0 = sv;
  return 1;
}

static int pu_vreg_used_outside_loop(IRSSAOptCtx *ctx, const uint8_t *member, int32_t vr)
{
  if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi)
    return 0;
  for (int u = 0; u < vi->use_count; u++) {
    int blk = (vi->uses[u].kind == SSA_USE_PHI)
                  ? vi->uses[u].idx
                  : ctx->cfg->instr_to_block[vi->uses[u].idx];
    if (blk < 0 || blk >= ctx->cfg->num_blocks || !member[blk])
      return 1;
  }
  return 0;
}

/* Reads of TEMP t in one trip, excluding dropped BIV chain instructions and exit test. */
static int pu_temp_reads(TCCIRState *ir, const PuLoop *L, int32_t t)
{
  int reads = 0;
  for (int p = 0; p < L->nseq; p++) {
    if (pu_ctl_pos(L, p))
      continue;
    int skipped = 0;
    for (int b = 0; b < L->nbiv; b++)
      skipped |= L->biv[b].def_pos == p || (L->biv[b].add_pos == p && L->biv[b].add_dead);
    if (skipped)
      continue;
    IRQuadCompact *uq = &ir->compact_instructions[L->seq[p]];
    IROperand o[4];
    int m = pu_slots(ir, uq, o);
    for (int s = 0; s < 4; s++)
      if ((m >> s & 1) && irop_get_vreg(o[s]) == t && !(s == 0 && pu_is_def_quad(ir, uq)))
        reads++;
  }
  for (int hp = 0; hp < L->nphis; hp++)
    if (L->phis[hp].latch_vr == t)
      reads++;
  return reads;
}

static void pu_chain_skips(IRSSAOptCtx *ctx, const uint8_t *member, PuLoop *L)
{
  for (int b = 0; b < L->nbiv; b++) {
    PuBiv *bv = &L->biv[b];
    if (bv->is_phi) {
      bv->add_dead = 1;
      bv->copy_dead = bv->copy_pos >= 0 && pu_temp_reads(ctx->ir, L, bv->t0) == 0 &&
                      !pu_vreg_used_outside_loop(ctx, member, bv->t0);
    } else {
      bv->add_dead = bv->add_pos >= 0 && pu_temp_reads(ctx->ir, L, bv->t1) == 0 &&
                     !pu_vreg_used_outside_loop(ctx, member, bv->t1);
      bv->copy_dead = bv->copy_pos >= 0 && pu_temp_reads(ctx->ir, L, bv->t0) == 0 &&
                      !pu_vreg_used_outside_loop(ctx, member, bv->t0);
    }
  }
}

static int pu_skipped(const PuLoop *L, int pos)
{
  for (int b = 0; b < L->nbiv; b++)
    if (L->biv[b].def_pos == pos ||
        (L->biv[b].copy_pos == pos && L->biv[b].copy_dead) ||
        (L->biv[b].add_pos == pos && L->biv[b].add_dead))
      return 1;
  return 0;
}

static int pu_vreg_defined_in_member(IRSSAOptCtx *ctx, const PuLoop *L, const uint8_t *member, int32_t vr)
{
  if (vr < 0)
    return 0;
  if (TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP) {
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    if (!vi)
      return 0;
    if (vi->def_phi_block >= 0 && vi->def_phi_block < ctx->cfg->num_blocks &&
        member[vi->def_phi_block])
      return 1;
    if (vi->def_instr >= 0 && vi->def_instr < ctx->cfg->num_instrs &&
        member[ctx->cfg->instr_to_block[vi->def_instr]])
      return 1;
    return 0;
  }
  int last_pos = -1;
  return pu_defs_in_seq(ctx->ir, L, vr, &last_pos) > 0;
}

static int pu_invariant(IRSSAOptCtx *ctx, const PuLoop *L, const uint8_t *member, IROperand o)
{
  TCCIRState *ir = ctx->ir;
  if (irop_is_immediate(o))
    return irop_get_tag(o) == IROP_TAG_IMM32 || irop_get_tag(o) == IROP_TAG_I64;
  int32_t vr = irop_get_vreg(o);
  if (vr < 0 || !irop_is_vreg_value(o) || o.is_complex || tcc_ir_operand_names_volatile_var(ir, o))
    return 0;
  if (TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP &&
      (tcc_ir_vreg_flag_addrtaken_get(ir, vr) ||
       ir_opt_vreg_address_taken_between(ir, vr, 0, ir->next_instruction_index - 1)))
    return 0;
  return !pu_vreg_defined_in_member(ctx, L, member, vr);
}

static int pu_cond_ok(int cond, int64_t step)
{
  if (cond == TOK_NE)
    return 1;
  if (step > 0)
    return cond == TOK_LT || cond == TOK_LE || cond == TOK_ULT || cond == TOK_ULE;
  return cond == TOK_GT || cond == TOK_GE || cond == TOK_UGT || cond == TOK_UGE;
}

static int pu_ctl_operand(const PuLoop *L, IROperand x, int bt, int *alias)
{
  int32_t vr = irop_get_vreg(x);
  if (vr < 0 || !irop_is_vreg_value(x))
    return -1;
  for (int b = 0; b < L->nbiv; b++) {
    const PuBiv *bv = &L->biv[b];
    if (irop_get_btype(bv->dest) != bt)
      continue;
    if (vr == bv->vr)
      return *alias = 0, b;
    if (vr == bv->t0 && bv->copy_pos >= 0 && bv->copy_pos < L->cmp_pos)
      return *alias = 1, b;
    if (vr == bv->t1 && bv->add_pos >= 0 && bv->add_pos < L->cmp_pos)
      return *alias = 2, b;
  }
  return -1;
}

static int pu_follow_empty_jump_stub(TCCIRState *ir, IRCFG *cfg, IRSSAState *ssa,
                                     const uint8_t *member, int blk, int require_single_pred)
{
  if (blk < 0 || blk >= cfg->num_blocks || member[blk] || ssa->block_phis[blk] != NULL)
    return blk;
  const IRBasicBlock *bb = &cfg->blocks[blk];
  if (bb->num_succs != 1 || (require_single_pred && bb->num_preds != 1))
    return blk;
  int sb = bb->succs[0];
  if (sb < 0 || sb == blk || sb >= cfg->num_blocks || member[sb])
    return blk;
  for (int i = bb->start_idx; i < bb->end_idx; i++) {
    int op = ir->compact_instructions[i].op;
    if (op != TCCIR_OP_NOP && op != TCCIR_OP_JUMP)
      return blk;
  }
  return sb;
}

static int pu_match(IRSSAOptCtx *ctx, int header_b, const uint8_t *member, PuLoop *L)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  IRSSAState *ssa = ctx->ssa;
  memset(L, 0, sizeof(*L));
  L->header_b = header_b;
  L->back = -1;

  int nmember = 0, total_span = 0;
  L->start = ir->next_instruction_index;
  L->end = 0;
  for (int b = 0; b < cfg->num_blocks; b++) {
    if (!member[b] || (cfg->dom_tin && cfg->dom_tin[b] < 0))
      continue;
    nmember++;
    if (nmember > PU_MAX_CHAIN)
      return 0;
    total_span += cfg->blocks[b].end_idx - cfg->blocks[b].start_idx;
    if (cfg->blocks[b].start_idx < L->start)
      L->start = cfg->blocks[b].start_idx;
    if (cfg->blocks[b].end_idx - 1 > L->end)
      L->end = cfg->blocks[b].end_idx - 1;
    if (b != header_b && ssa->block_phis[b] != NULL)
      return 0;
  }
  if (nmember < 1 || total_span > PU_MAX_SPAN)
    return 0;

  /* Require a single in-loop latch predecessor of header_b. */
  const IRBasicBlock *hb = &cfg->blocks[header_b];
  int latch_b = -1;
  for (int pi = 0; pi < hb->num_preds; pi++) {
    int p = hb->preds[pi];
    if (p < 0 || p >= cfg->num_blocks || (cfg->dom_tin && cfg->dom_tin[p] < 0))
      continue;
    if (member[p]) {
      if (latch_b >= 0)
        return 0;
      latch_b = p;
    }
  }
  if (latch_b < 0)
    return 0;
  L->latch_b = latch_b;

  /* Classify top-tested vs bottom-tested and walk the linear in-loop block chain. */
  int h_last = pu_last_non_nop(ir, hb);
  int l_last = pu_last_non_nop(ir, &cfg->blocks[latch_b]);
  if (l_last >= 0 && ir->compact_instructions[l_last].no_unroll)
    return 0;
  if (h_last >= 0 && ir->compact_instructions[h_last].no_unroll)
    return 0;

  if (hb->num_succs == 2 && (!member[hb->succs[0]] || !member[hb->succs[1]]) && nmember >= 2) {
    /* Top-tested: header_b branches between body_entry and exit_b. */
    int s0 = hb->succs[0], s1 = hb->succs[1];
    if (member[s0] == member[s1])
      return 0;
    int body_b = member[s0] ? s0 : s1;
    int exit_b = member[s0] ? s1 : s0;
    if (body_b == header_b || h_last < 0 ||
        ir->compact_instructions[h_last].op != TCCIR_OP_JUMPIF)
      return 0;
    int cmp_i = pu_prev_non_nop(ir, hb, h_last);
    if (cmp_i < 0 ||
        (ir->compact_instructions[cmp_i].op != TCCIR_OP_CMP &&
         ir->compact_instructions[cmp_i].op != TCCIR_OP_TEST_ZERO))
      return 0;
    int jtgt = (int)tcc_ir_op_dest_imm(ir, &ir->compact_instructions[h_last]);
    if (jtgt < 0 || jtgt >= cfg->num_instrs)
      return 0;
    int jtgt_b = cfg->instr_to_block[jtgt];
    int jc = (int)tcc_ir_op_src1_imm(ir, &ir->compact_instructions[h_last]);
    L->top = 1;
    L->cmp = cmp_i;
    L->jif = h_last;
    L->jcond_to_exit = (jtgt_b == exit_b) ? jc : invert_cond_token(jc);
    if (L->jcond_to_exit < 0)
      return 0;
    L->exit_b = exit_b;
    L->chain[0] = header_b;
    L->nchain = 1;
    int cur = body_b;
    while (L->nchain < nmember) {
      const IRBasicBlock *cb = &cfg->blocks[cur];
      int rpreds = 0, sole_p = -1;
      for (int k = 0; k < cb->num_preds; k++) {
        int pk = cb->preds[k];
        if (!cfg->dom_tin || cfg->dom_tin[pk] >= 0)
          rpreds++, sole_p = pk;
      }
      if (rpreds != 1 || sole_p != L->chain[L->nchain - 1])
        return 0;
      L->chain[L->nchain++] = cur;
      if (cur == latch_b)
        break;
      if (cb->num_succs != 1 || !member[cb->succs[0]] || cb->succs[0] == header_b)
        return 0;
      cur = cb->succs[0];
    }
    if (cur != latch_b || L->nchain != nmember ||
        cfg->blocks[latch_b].num_succs != 1 || cfg->blocks[latch_b].succs[0] != header_b)
      return 0;
    if (l_last >= 0 && ir->compact_instructions[l_last].op == TCCIR_OP_JUMP)
      L->back = l_last;
  } else {
    /* Bottom-tested: linear chain header_b -> ... -> latch_b, latch_b branches to header_b / exit_b. */
    L->top = 0;
    L->chain[0] = header_b;
    L->nchain = 1;
    int cur = header_b;
    while (cur != latch_b && L->nchain < nmember) {
      const IRBasicBlock *cb = &cfg->blocks[cur];
      if (cb->num_succs != 1)
        return 0;
      int nx = cb->succs[0];
      if (!member[nx] || nx == header_b)
        return 0;
      const IRBasicBlock *nxb = &cfg->blocks[nx];
      int rpreds = 0, sole_p = -1;
      for (int k = 0; k < nxb->num_preds; k++) {
        int pk = nxb->preds[k];
        if (!cfg->dom_tin || cfg->dom_tin[pk] >= 0)
          rpreds++, sole_p = pk;
      }
      if (rpreds != 1 || sole_p != cur)
        return 0;
      L->chain[L->nchain++] = nx;
      cur = nx;
    }
    if (cur != latch_b || L->nchain != nmember)
      return 0;
    const IRBasicBlock *lb = &cfg->blocks[latch_b];
    if (lb->num_succs != 2)
      return 0;
    int s0 = lb->succs[0], s1 = lb->succs[1];
    if ((s0 != header_b && s1 != header_b) || (member[s0] && member[s1]))
      return 0;
    int exit_b = (s0 == header_b) ? s1 : s0;
    if (l_last < 0 || ir->compact_instructions[l_last].op != TCCIR_OP_JUMPIF)
      return 0;
    int cmp_i = pu_prev_non_nop(ir, lb, l_last);
    if (cmp_i < 0 ||
        (ir->compact_instructions[cmp_i].op != TCCIR_OP_CMP &&
         ir->compact_instructions[cmp_i].op != TCCIR_OP_TEST_ZERO))
      return 0;
    int jtgt = (int)tcc_ir_op_dest_imm(ir, &ir->compact_instructions[l_last]);
    if (jtgt < 0 || jtgt >= cfg->num_instrs)
      return 0;
    int jtgt_b = cfg->instr_to_block[jtgt];
    int jc = (int)tcc_ir_op_src1_imm(ir, &ir->compact_instructions[l_last]);
    L->cmp = cmp_i;
    L->jif = L->back = l_last;
    L->jcond_to_hdr = (jtgt_b == header_b) ? jc : invert_cond_token(jc);
    if (L->jcond_to_hdr < 0)
      return 0;
    L->exit_b = exit_b;
  }

  L->real_exit_b = pu_follow_empty_jump_stub(ir, cfg, ssa, member, L->exit_b, 1);
  L->exit_pred_in_R = (L->real_exit_b != L->exit_b) ? L->exit_b : (L->top ? header_b : latch_b);

  /* Build execution-order instruction list `seq[]` over chain[]. */
  L->nseq = 0;
  L->cmp_pos = L->jif_pos = -1;
  for (int ci = 0; ci < L->nchain; ci++) {
    const IRBasicBlock *cb = &cfg->blocks[L->chain[ci]];
    for (int i = cb->start_idx; i < cb->end_idx; i++) {
      TccIrOp op = ir->compact_instructions[i].op;
      if (op == TCCIR_OP_NOP || op == TCCIR_OP_JUMP)
        continue;
      if (L->nseq >= PU_MAX_SPAN)
        return 0;
      if (i == L->cmp)
        L->cmp_pos = L->nseq;
      if (i == L->jif)
        L->jif_pos = L->nseq;
      L->seq[L->nseq++] = i;
    }
  }
  if (L->cmp_pos < 0 || L->jif_pos != L->cmp_pos + 1)
    return 0;
  if (!L->top && L->jif_pos != L->nseq - 1)
    return 0;
  L->pre = L->top && L->cmp_pos > 0;
  if (L->nseq <= 2)
    return 0;

  IRQuadCompact *cq = &ir->compact_instructions[L->cmp];
  if (tcc_ir_barrel_shift_at(ir, cq))
    return 0;
  L->tst_op = cq->op;
  IROperand ca = tcc_ir_op_get_src1(ir, cq);
  int bt = irop_get_btype(ca);
  IROperand cb = cq->op == TCCIR_OP_TEST_ZERO ? pu_imm(0, bt) : tcc_ir_op_get_src2(ir, cq);
  if (!pu_int_btype_ok(bt) || (!irop_is_immediate(cb) && irop_get_btype(cb) != bt))
    return 0;

  /* Partition header PHIs into SSA-PHI BIVs and carried scalar PHIs. */
  for (const IRPhiNode *phi = ssa->block_phis[header_b]; phi; phi = phi->next) {
    int32_t latch_vr = -1, entry_vr = -1;
    int entry_consistent = 1, entry_seen = 0;
    for (int k = 0; k < phi->num_operands; k++) {
      int pb = phi->operands[k].pred_block;
      if (pb < 0 || pb >= cfg->num_blocks || (cfg->dom_tin && cfg->dom_tin[pb] < 0))
        continue;
      if (pb == latch_b) {
        latch_vr = phi->operands[k].vreg;
      } else if (!member[pb]) {
        if (!entry_seen)
          entry_vr = phi->operands[k].vreg, entry_seen = 1;
        else if (phi->operands[k].vreg != entry_vr)
          entry_consistent = 0;
      }
    }
    if (latch_vr < 0 || !entry_seen)
      return 0;
    PuBiv pbiv;
    if (L->nbiv < PU_MAX_BIV &&
        pu_match_phi_biv(ctx, L, phi, entry_consistent ? entry_vr : -1, latch_vr, &pbiv)) {
      L->biv[L->nbiv++] = pbiv;
    } else {
      if (L->nphis >= PU_MAX_PHIS || phi->is_complex || phi->ldbl)
        return 0;
      PuHdrPhi *hp = &L->phis[L->nphis++];
      hp->dest_vr = phi->dest_vreg;
      hp->entry_vr = entry_consistent ? entry_vr : -1;
      hp->latch_vr = latch_vr;
      hp->btype = phi->btype;
      hp->is_unsigned = phi->is_unsigned;
      hp->is_complex = phi->is_complex;
      hp->ldbl = phi->ldbl;
    }
  }

  /* Also match non-SSA VAR/PARAM BIVs stepped in-place. */
  for (int p = 0; p < L->nseq && L->nbiv < PU_MAX_BIV; p++) {
    if (pu_ctl_pos(L, p))
      continue;
    PuBiv b;
    if (pu_match_biv(ctx, L, p, &b) && pu_biv_find(L, b.vr) < 0)
      L->biv[L->nbiv++] = b;
  }

  /* Reject if a non-BIV carried PHI directly takes an SSA-PHI BIV's skipped step_vr. */
  for (int hp = 0; hp < L->nphis; hp++)
    for (int b = 0; b < L->nbiv; b++)
      if (L->biv[b].is_phi && L->phis[hp].latch_vr == L->biv[b].t1)
        return 0;

  pu_chain_skips(ctx, member, L);

  if ((L->ctl = pu_ctl_operand(L, ca, bt, &L->alias)) >= 0)
    L->iv_src1 = 1, L->n = cb;
  else if (cq->op == TCCIR_OP_CMP && (L->ctl = pu_ctl_operand(L, cb, bt, &L->alias)) >= 0)
    L->iv_src1 = 0, L->n = ca;
  else
    return 0;

  if (!pu_invariant(ctx, L, member, L->n))
    return 0;
  if (irop_is_immediate(L->n)) {
    int64_t nv = irop_get_imm64_ex(ir, L->n);
    if (nv != (int32_t)nv)
      return 0;
  }

  if (cq->op == TCCIR_OP_TEST_ZERO) {
    int raw_jc = L->top ? L->jcond_to_exit : L->jcond_to_hdr;
    if (raw_jc != TOK_EQ && raw_jc != TOK_NE)
      return 0;
  }
  int stay_c = L->top ? invert_cond_token(L->jcond_to_exit) : L->jcond_to_hdr;
  L->cond = L->iv_src1 ? stay_c : swap_cond_token(stay_c);
  const PuBiv *cv = &L->biv[L->ctl];
  int64_t s = cv->step;
  int64_t as = s < 0 ? -s : s;
  if (!pu_cond_ok(L->cond, s) || as > PU_MAX_STEP || is_power_of_2(as) < 0)
    return 0;

  int64_t tdelta = L->alias == 1 ? 0
                 : L->alias == 2 ? s
                 : (!cv->is_phi && L->cmp_pos > cv->def_pos) ? s : 0;
  L->e = L->top ? tdelta : tdelta - s;
  L->legacy = cq->op == TCCIR_OP_CMP && !L->pre && L->e == 0;
  if (L->e && !L->top && L->cond != TOK_NE)
    return 0;
  return 1;
}

static int pu_scan_body(IRSSAOptCtx *ctx, const uint8_t *member, PuLoop *L, int *live_in)
{
  TCCIRState *ir = ctx->ir;
  int32_t seen[PU_MAX_TEMPS];
  struct Sym *syms[PU_MAX_TEMPS];
  int nseen = 0, nsyms = 0;
  L->ntemps = 0;
  L->ncopy = 0;
  L->ncost = 0;

  for (int p = 0; p < L->nseq; p++) {
    if (pu_ctl_pos(L, p))
      continue;
    int i = L->seq[p];
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (!pu_body_op_ok(q->op))
      return 0;
    if (ir_op_has(q->op, IROP_A_SLOT3) &&
        !(irop_config[q->op].has_dest && irop_config[q->op].has_src1 && irop_config[q->op].has_src2))
      return 0;

    const int skipped = pu_skipped(L, p);
    if (!skipped) {
      L->ncopy++;
      int biv_copy = 0;
      for (int b = 0; b < L->nbiv; b++)
        biv_copy |= L->biv[b].copy_pos == p;
      L->ncost += !(PU_FREE_BIV_COPIES && biv_copy);
    }

    if (!L->legacy && tcc_ir_instr_access_is_volatile(ir, q))
      return 0;
    IROperand o[4];
    int m = pu_slots(ir, q, o);
    int defines = (m & 1) && pu_is_def_quad(ir, q) && irop_dest_defines_vreg(o[0]);
    if (q->op == TCCIR_OP_STORE && defines &&
        TCCIR_DECODE_VREG_TYPE(irop_get_vreg(o[0])) == TCCIR_VREG_TYPE_VAR &&
        ir_xform_operand_reads_memory(o[1]))
      return 0;

    if (skipped)
      continue;

    for (int s = 0; s < 4; s++) {
      if (!(m >> s & 1))
        continue;
      if (!L->legacy && tcc_ir_operand_names_volatile_var(ir, o[s]))
        return 0;
      int32_t vr = irop_get_vreg(o[s]);
      if (vr < 0 && irop_get_tag(o[s]) == IROP_TAG_SYMREF) {
        IRPoolSymref *sr = irop_get_symref_ex(ir, o[s]);
        int known = !sr || !sr->sym;
        for (int k = 0; k < nsyms && !known; k++)
          known = syms[k] == sr->sym;
        if (!known && nsyms < PU_MAX_TEMPS)
          syms[nsyms++] = sr->sym;
      }
      if (vr < 0)
        continue;
      if (irop_is_llocal(o[s]))
        return 0;

      int b = pu_biv_find(L, vr);
      if (b >= 0) {
        if (s == 0 && defines)
          return 0;
        if (!irop_is_vreg_value(o[s]) && !(irop_get_tag(o[s]) == IROP_TAG_VREG && o[s].is_lval))
          return 0;
        continue;
      }

      if (TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP) {
        int known = 0;
        for (int k = 0; k < nseen && !known; k++)
          known = seen[k] == vr;
        if (!known && nseen < PU_MAX_TEMPS)
          seen[nseen++] = vr;
        continue;
      }

      if (pu_phi_find(L, vr) >= 0) {
        if (s == 0 && defines)
          return 0;
        int known = 0;
        for (int k = 0; k < nseen && !known; k++)
          known = seen[k] == vr;
        if (!known && nseen < PU_MAX_TEMPS)
          seen[nseen++] = vr;
        continue;
      }

      int t = pu_temp_find(L, vr);
      if (s == 0 && defines) {
        IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
        if (t >= 0 || L->ntemps >= PU_MAX_TEMPS || ssa_opt_def_total(vi) != 1)
          return 0;
        L->temps[L->ntemps++] = vr;
        continue;
      }
      if (t < 0) {
        if (pu_vreg_defined_in_member(ctx, L, member, vr))
          return 0;
        int known = 0;
        for (int k = 0; k < nseen && !known; k++)
          known = seen[k] == vr;
        if (!known && nseen < PU_MAX_TEMPS)
          seen[nseen++] = vr;
      }
    }
  }
  *live_in = nseen + nsyms + L->nbiv;
  return L->ncopy > 0;
}

static int pu_resolve_temp_const(IRSSAOptCtx *ctx, int32_t vr, int64_t *val)
{
  for (int hop = 0; hop < 8 && vr >= 0; hop++) {
    if (TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
      return 0;
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    if (ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
      return 0;
    IRQuadCompact *dq = &ctx->ir->compact_instructions[vi->def_instr];
    if (dq->op != TCCIR_OP_ASSIGN)
      return 0;
    IROperand s1 = tcc_ir_op_get_src1(ctx->ir, dq);
    if (irop_is_immediate(s1)) {
      *val = irop_get_imm64_ex(ctx->ir, s1);
      return 1;
    }
    if (!irop_is_vreg_value(s1))
      return 0;
    vr = irop_get_vreg(s1);
  }
  return 0;
}

static int pu_init_const(IRSSAOptCtx *ctx, const uint8_t *member, const PuLoop *L, int64_t *val)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const PuBiv *cv = &L->biv[L->ctl];
  if (L->header_b == 0)
    return 0;

  if (cv->is_phi) {
    const IRPhiNode *cphi = NULL;
    for (const IRPhiNode *phi = ctx->ssa->block_phis[L->header_b]; phi; phi = phi->next)
      if (phi->dest_vreg == cv->vr) {
        cphi = phi;
        break;
      }
    if (!cphi)
      return 0;
    int seen = 0;
    int64_t common = 0;
    for (int k = 0; k < cphi->num_operands; k++) {
      int pb = cphi->operands[k].pred_block;
      if (pb < 0 || pb >= cfg->num_blocks || (cfg->dom_tin && cfg->dom_tin[pb] < 0) || member[pb])
        continue;
      int64_t v = 0;
      if (!pu_resolve_temp_const(ctx, cphi->operands[k].vreg, &v))
        return 0;
      if (!seen)
        common = v, seen = 1;
      else if (v != common)
        return 0;
    }
    if (!seen)
      return 0;
    *val = common;
    return 1;
  }

  /* Non-PHI VAR/PARAM BIV: require a sole reachable outside predecessor. */
  const IRBasicBlock *hb = &cfg->blocks[L->header_b];
  int sole_out = -1;
  for (int k = 0; k < hb->num_preds; k++) {
    int pb = hb->preds[k];
    if (pb < 0 || pb >= cfg->num_blocks || (cfg->dom_tin && cfg->dom_tin[pb] < 0) || member[pb])
      continue;
    if (sole_out >= 0)
      return 0;
    sole_out = pb;
  }
  if (sole_out < 0)
    return 0;
  const IRBasicBlock *ob = &cfg->blocks[sole_out];
  for (int i = ob->end_idx - 1; i >= ob->start_idx; i--) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP || q->op == TCCIR_OP_JUMP)
      continue;
    if (ir_op_has(q->op, IR_HZ_CALL | IR_HZ_NONLOCAL) || q->op == TCCIR_OP_INLINE_ASM)
      return 0;
    if (pu_is_def_quad(ir, q) && tcc_ir_op_dest_vreg(ir, q) == cv->vr) {
      if (q->op != TCCIR_OP_ASSIGN || !tcc_ir_op_src1_is_imm(ir, q))
        return 0;
      *val = tcc_ir_op_src1_imm(ir, q);
      return 1;
    }
  }
  return 0;
}

static int64_t pu_const_trips(IRSSAOptCtx *ctx, const uint8_t *member, const PuLoop *L)
{
  const PuBiv *cv = &L->biv[L->ctl];
  int64_t i0;
  if (irop_get_btype(cv->dest) != IROP_BTYPE_INT32 || !irop_is_immediate(L->n) ||
      !pu_init_const(ctx, member, L, &i0))
    return -1;
  i0 = (int64_t)(uint32_t)((uint32_t)i0 + (uint32_t)L->e);
  int64_t n = irop_get_imm64_ex(ctx->ir, L->n), s = cv->step, as = s < 0 ? -s : s;
  int uns = L->cond == TOK_ULT || L->cond == TOK_ULE || L->cond == TOK_UGT || L->cond == TOK_UGE;
  int64_t a = uns ? (int64_t)(uint32_t)i0 : (int64_t)(int32_t)i0;
  int64_t b = uns ? (int64_t)(uint32_t)n : (int64_t)(int32_t)n;
  int64_t hi = uns ? (int64_t)UINT32_MAX : INT32_MAX, lo = uns ? 0 : INT32_MIN;
  int64_t t;
  switch (L->cond)
  {
  case TOK_LT: case TOK_ULT: t = a < b ? (b - a + as - 1) / as : 0; break;
  case TOK_LE: case TOK_ULE: t = b == hi ? -1 : a <= b ? (b - a) / as + 1 : 0; break;
  case TOK_GT: case TOK_UGT: t = a > b ? (a - b + as - 1) / as : 0; break;
  case TOK_GE: case TOK_UGE: t = b == lo ? -1 : a >= b ? (a - b) / as + 1 : 0; break;
  case TOK_NE:
    t = as == 1 ? (int64_t)(uint32_t)(s > 0 ? (uint32_t)n - (uint32_t)i0 : (uint32_t)i0 - (uint32_t)n) : -1;
    break;
  default: t = -1;
  }
  return t > 0 ? t : -1;
}

static int pu_same_operand(TCCIRState *ir, IROperand a, IROperand b)
{
  if (irop_is_immediate(a) || irop_is_immediate(b))
    return irop_is_immediate(a) && irop_is_immediate(b) &&
           irop_get_imm64_ex(ir, a) == irop_get_imm64_ex(ir, b);
  return irop_get_vreg(a) >= 0 && irop_get_vreg(a) == irop_get_vreg(b) &&
         irop_is_vreg_value(a) && irop_is_vreg_value(b);
}

/* True when a bottom-tested loop's sole outside CFG entry comes from a guard
 * `CMP iv_entry, n; JUMPIF !cond -> real_exit_b`. */
static int pu_has_guard(IRSSAOptCtx *ctx, const uint8_t *member, const PuLoop *L)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  if (L->header_b == 0)
    return 0;
  const PuBiv *cv = &L->biv[L->ctl];
  if (cv->is_phi && cv->phi_entry_vr < 0)
    return 0;

  const IRBasicBlock *hb = &cfg->blocks[L->header_b];
  int sole_out = -1;
  for (int k = 0; k < hb->num_preds; k++) {
    int pb = hb->preds[k];
    if (pb < 0 || pb >= cfg->num_blocks || (cfg->dom_tin && cfg->dom_tin[pb] < 0) || member[pb])
      continue;
    if (sole_out >= 0)
      return 0;
    sole_out = pb;
  }
  if (sole_out < 0)
    return 0;

  int guard_b = sole_out;
  int enter_b = L->header_b;
  const IRBasicBlock *gb = &cfg->blocks[guard_b];
  if (gb->num_succs == 1 && gb->num_preds == 1) {
    /* Allow an empty JUMP-only trampoline between guard_b and header_b. */
    for (int i = gb->start_idx; i < gb->end_idx; i++) {
      int op = ir->compact_instructions[i].op;
      if (op != TCCIR_OP_NOP && op != TCCIR_OP_JUMP)
        return 0;
    }
    enter_b = guard_b;
    guard_b = gb->preds[0];
    if (guard_b < 0 || guard_b >= cfg->num_blocks || member[guard_b])
      return 0;
    gb = &cfg->blocks[guard_b];
  }
  if (gb->num_succs != 2)
    return 0;
  int g_exit = (gb->succs[0] == enter_b) ? gb->succs[1]
             : (gb->succs[1] == enter_b) ? gb->succs[0] : -1;
  if (g_exit < 0)
    return 0;
  int g_real_exit = pu_follow_empty_jump_stub(ir, cfg, ctx->ssa, member, g_exit, 0);
  if (g_real_exit != L->real_exit_b)
    return 0;

  int gj = pu_last_non_nop(ir, gb);
  if (gj < 0 || ir->compact_instructions[gj].op != TCCIR_OP_JUMPIF)
    return 0;
  int gc = pu_prev_non_nop(ir, gb, gj);
  if (gc < 0 || ir->compact_instructions[gc].op != TCCIR_OP_CMP)
    return 0;

  int jtgt = (int)tcc_ir_op_dest_imm(ir, &ir->compact_instructions[gj]);
  if (jtgt < 0 || jtgt >= cfg->num_instrs)
    return 0;
  int raw_gc = (int)tcc_ir_op_src1_imm(ir, &ir->compact_instructions[gj]);
  int g_leave = (cfg->instr_to_block[jtgt] == g_exit) ? raw_gc : invert_cond_token(raw_gc);
  if (g_leave < 0)
    return 0;

  IROperand iv_ent = cv->is_phi ? irop_make_vreg(cv->phi_entry_vr, irop_get_btype(cv->dest)) : cv->dest;
  IROperand ga = tcc_ir_op_get_src1(ir, &ir->compact_instructions[gc]);
  IROperand gb_op = tcc_ir_op_get_src2(ir, &ir->compact_instructions[gc]);
  if (pu_same_operand(ir, ga, iv_ent) && pu_same_operand(ir, gb_op, L->n))
    return g_leave == invert_cond_token(L->cond);
  if (pu_same_operand(ir, ga, L->n) && pu_same_operand(ir, gb_op, iv_ent))
    return swap_cond_token(g_leave) == invert_cond_token(L->cond);
  return 0;
}

static int pu_factor(int ncost)
{
  int env = pu_factor_env();
  if (env == 1)
    return 0;
  if (env == 2 || env == 4)
    return ncost <= PU_MAX_BODY / env ? env : 0;
  if (ncost <= PU_BODY_X4)
    return 4;
  if (ncost <= pu_body_env())
    return 2;
  return 0;
}

static IROperand pu_alloc_temp_op(IRSSAOptCtx *ctx, int bt, uint8_t is_unsigned)
{
  int32_t vr = ssa_edit_alloc_temp(ctx, -1);
  if (bt == IROP_BTYPE_INT64)
    tcc_ir_vreg_type_set_64bit(ctx->ir, vr);
  IROperand op = irop_make_vreg(vr, bt);
  op.is_unsigned = is_unsigned;
  return op;
}

static int pu_append_line(IRSSAOptCtx *ctx, int line, TccIrOp op, IROperand d, IROperand s1, IROperand s2)
{
  int idx = ssa_edit_append(ctx, op, d, s1, s2);
  ctx->ir->compact_instructions[idx].line_num = line;
  return idx;
}

static int pu_append_jumpif(IRSSAOptCtx *ctx, int line, int cond, int target_blk)
{
  int idx = ssa_edit_jumpif(ctx, cond, target_blk);
  ctx->ir->compact_instructions[idx].line_num = line;
  return idx;
}

static void pu_test_exit(IRSSAOptCtx *ctx, int line, const PuLoop *L, IROperand x, int target_blk)
{
  if (L->tst_op == TCCIR_OP_TEST_ZERO) {
    pu_append_line(ctx, line, TCCIR_OP_TEST_ZERO, IROP_NONE, x, IROP_NONE);
    pu_append_jumpif(ctx, line, TOK_EQ, target_blk);
    return;
  }
  pu_append_line(ctx, line, TCCIR_OP_CMP, IROP_NONE, x, L->n);
  pu_append_jumpif(ctx, line, invert_cond_token(L->cond), target_blk);
}

static int pu_body_reads_vreg_range(TCCIRState *ir, const PuLoop *L, int32_t vr, int lo_pos, int hi_pos)
{
  for (int p = lo_pos; p <= hi_pos && p < L->nseq; p++) {
    if (pu_ctl_pos(L, p) || pu_skipped(L, p))
      continue;
    IRQuadCompact *q = &ir->compact_instructions[L->seq[p]];
    IROperand o[4];
    int m = pu_slots(ir, q, o);
    int def = (m & 1) && pu_is_def_quad(ir, q) && irop_dest_defines_vreg(o[0]);
    for (int s = 0; s < 4; s++) {
      if (!(m >> s & 1) || (s == 0 && def))
        continue;
      if (irop_get_vreg(o[s]) == vr)
        return 1;
    }
  }
  return 0;
}

static void pu_patch_nonphi_biv_in_quad(IRSSAOptCtx *ctx, int q_idx, int32_t old_vr, int32_t new_vr)
{
  TCCIRState *ir = ctx->ir;
  IRQuadCompact *q = &ir->compact_instructions[q_idx];
  int touched = 0;
  if (irop_config[q->op].has_src1) {
    IROperand op = tcc_ir_op_get_src1(ir, q);
    if (irop_get_vreg(op) == old_vr) {
      irop_set_vreg(&op, new_vr);
      tcc_ir_op_set_src1(ir, q, op);
      touched = 1;
    }
  }
  if (irop_config[q->op].has_src2) {
    IROperand op = tcc_ir_op_get_src2(ir, q);
    if (irop_get_vreg(op) == old_vr) {
      irop_set_vreg(&op, new_vr);
      tcc_ir_op_set_src2(ir, q, op);
      touched = 1;
    }
  }
  if (tcc_ir_op_has_value_slot3(q->op)) {
    IROperand op = ir->iroperand_pool[q->operand_base + 3];
    if (irop_get_vreg(op) == old_vr) {
      irop_set_vreg(&op, new_vr);
      ir->iroperand_pool[q->operand_base + 3] = op;
      touched = 1;
    }
  }
  if (q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_STORE_INDEXED || q->op == TCCIR_OP_STORE_POSTINC) {
    IROperand op = tcc_ir_op_get_dest(ir, q);
    if ((q->op != TCCIR_OP_STORE || op.is_lval) && irop_get_vreg(op) == old_vr) {
      irop_set_vreg(&op, new_vr);
      tcc_ir_op_set_dest(ir, q, op);
      touched = 1;
    }
  }
  if (touched) {
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, new_vr);
    if (vi)
      ssa_opt_add_use_instr(vi, q_idx);
  }
}

typedef struct PuRepairPair
{
  int32_t orig_vr;
  int32_t u_vr;
} PuRepairPair;

typedef struct PuSavedQuad
{
  int idx;
  TccIrOp op;
} PuSavedQuad;

static int pu_rewrite(IRSSAOptCtx *ctx, const uint8_t *member, PuLoop *L, int k, int guard, int exact)
{
  TCCIRState *ir = ctx->ir;
  const int line = ir->compact_instructions[L->cmp].line_num;
  const int insns_before = ir->next_instruction_index;

  /* Collect non-skipped original sequence positions (length == L->ncopy). */
  int kept_pos[PU_MAX_SPAN];
  int nkept = 0;
  for (int p = 0; p < L->nseq; p++)
    if (!pu_ctl_pos(L, p) && !pu_skipped(L, p))
      kept_pos[nkept++] = p;
  if (nkept != L->ncopy)
    return 0;

  /* Pre-snapshot which body ranges actually read each BIV (before open_preheader moves seq[]). */
  uint8_t biv_reads_v0[PU_MAX_BIV] = {0};
  uint8_t biv_reads_t1[PU_MAX_BIV] = {0};
  uint8_t biv_reads_pre[PU_MAX_BIV] = {0};
  uint8_t biv_reads_post[PU_MAX_BIV] = {0};
  for (int b = 0; b < L->nbiv; b++) {
    const PuBiv *bv = &L->biv[b];
    if (bv->is_phi) {
      biv_reads_v0[b] = (uint8_t)pu_body_reads_vreg_range(ir, L, bv->vr, 0, L->nseq - 1);
      biv_reads_t1[b] = (uint8_t)pu_body_reads_vreg_range(ir, L, bv->t1, 0, L->nseq - 1);
    } else {
      if (bv->def_pos > 0)
        biv_reads_pre[b] = (uint8_t)pu_body_reads_vreg_range(ir, L, bv->vr, 0, bv->def_pos - 1);
      if (bv->def_pos + 1 < L->nseq)
        biv_reads_post[b] = (uint8_t)pu_body_reads_vreg_range(ir, L, bv->vr, bv->def_pos + 1, L->nseq - 1);
    }
  }

  /* Snapshot instruction indices to remap across ssa_edit_open_preheader (header_b == 0). */
  int remap[PU_MAX_SPAN + 16];
  int nremap = 0;
  for (int p = 0; p < L->nseq; p++)
    remap[nremap++] = L->seq[p];
  int r_cmp_slot = nremap++; remap[r_cmp_slot] = L->cmp;
  int r_jif_slot = nremap++; remap[r_jif_slot] = L->jif;
  int r_back_slot = -1;
  if (L->back >= 0) {
    r_back_slot = nremap++;
    remap[r_back_slot] = L->back;
  }

  ssa_edit_begin(ctx);
  int actual_hdr = L->header_b;
  int open_ph = ssa_edit_open_preheader(ctx, L->header_b, &actual_hdr, remap, nremap);
  if (open_ph < 0) {
    ssa_edit_commit(ctx);
    return 0;
  }

  for (int p = 0; p < L->nseq; p++)
    L->seq[p] = remap[p];
  L->cmp = remap[r_cmp_slot];
  L->jif = remap[r_jif_slot];
  if (r_back_slot >= 0)
    L->back = remap[r_back_slot];
  for (int b = 0; b < L->nbiv; b++) {
    L->biv[b].def_instr = L->seq[L->biv[b].def_pos];
    if (L->biv[b].add_pos >= 0)
      L->biv[b].add_instr = L->seq[L->biv[b].add_pos];
    if (L->biv[b].copy_pos >= 0)
      L->biv[b].copy_instr = L->seq[L->biv[b].copy_pos];
  }
  int hdr_ft_stub = -1;
  if (actual_hdr != L->header_b) {
    L->chain[0] = actual_hdr;
    if (L->latch_b == L->header_b)
      L->latch_b = actual_hdr;
    if (L->top)
      hdr_ft_stub = actual_hdr + 1;
    if (L->exit_pred_in_R == L->header_b)
      L->exit_pred_in_R = L->top ? actual_hdr : (actual_hdr + 1);
  }

  /* Resolve merged entry_vr values from open_ph -> actual_hdr when header had multiple outside preds. */
  if (L->header_b != 0 && (L->nbiv > 0 || L->nphis > 0)) {
    for (int b = 0; b < L->nbiv; b++) {
      if (L->biv[b].is_phi && L->biv[b].phi_entry_vr < 0) {
        int32_t cvr = -1, evr = -1;
        if (ssa_edit_stage_hdr_phi_copy(ctx, open_ph, actual_hdr, L->biv[b].vr, &cvr, &evr))
          L->biv[b].phi_entry_vr = evr;
      }
    }
    for (int hp = 0; hp < L->nphis; hp++) {
      if (L->phis[hp].entry_vr < 0) {
        int32_t cvr = -1, evr = -1;
        if (ssa_edit_stage_hdr_phi_copy(ctx, open_ph, actual_hdr, L->phis[hp].dest_vr, &cvr, &evr))
          L->phis[hp].entry_vr = evr;
      }
    }
  }

  /* Remove open_ph from actual_hdr's PHIs up front; re-add exact predecessors below. */
  ssa_edit_drop_phi_pred(ctx, actual_hdr, open_ph);

  const PuBiv *cv = &L->biv[L->ctl];
  const int bt = irop_get_btype(cv->dest);
  const uint8_t ctl_uns = cv->dest.is_unsigned;
  const int64_t s = cv->step;
  const int64_t span = (s < 0 ? -s : s) * k;

  int map_n = ctx->vinfo_cap + k * (L->ntemps + L->nbiv * 2 + L->nphis + 4) + 64;
  unique_ptr(int32_t) map = tcc_malloc(sizeof(int32_t) * (size_t)map_n);
  unique_ptr(int32_t) last_map = tcc_malloc(sizeof(int32_t) * (size_t)map_n);
  unique_ptr(int32_t) entry_map = tcc_malloc(sizeof(int32_t) * (size_t)map_n);
  for (int i = 0; i < map_n; i++)
    map[i] = last_map[i] = entry_map[i] = -1;

  for (int b = 0; b < L->nbiv; b++) {
    if (L->biv[b].is_phi) {
      int pos = TCCIR_DECODE_VREG_POSITION(L->biv[b].vr);
      if (pos >= 0 && pos < map_n)
        entry_map[pos] = L->biv[b].phi_entry_vr;
    }
  }
  for (int hp = 0; hp < L->nphis; hp++) {
    int pos = TCCIR_DECODE_VREG_POSITION(L->phis[hp].dest_vr);
    if (pos >= 0 && pos < map_n)
      entry_map[pos] = L->phis[hp].entry_vr;
  }

  int r_entry_preds[4];
  int n_r_entry_preds = 0;
  PuRepairPair top_repairs[PU_MAX_BIV + PU_MAX_PHIS];
  int n_top_repairs = 0;

  IROperand iv_entry = cv->is_phi ? irop_make_vreg(cv->phi_entry_vr, bt) : cv->dest;
  iv_entry.is_unsigned = ctl_uns;
  IROperand lim = IROP_NONE;
  int u_entry_pred = open_ph;
  int ph_cur = open_ph;

  if (!exact) {
    IROperand E = iv_entry;
    if (L->e != 0) {
      E = pu_alloc_temp_op(ctx, bt, ctl_uns);
      pu_append_line(ctx, line, TCCIR_OP_ADD, E, iv_entry, pu_imm(L->e, irop_get_btype(cv->imm)));
    }
    if (L->top && !L->pre && L->alias == 0) {
      for (int b = 0; b < L->nbiv; b++) {
        if (L->biv[b].is_phi && pu_vreg_used_outside_loop(ctx, member, L->biv[b].vr)) {
          int bbt = irop_get_btype(L->biv[b].dest);
          uint8_t buns = L->biv[b].dest.is_unsigned;
          IROperand tz = pu_alloc_temp_op(ctx, bbt, buns);
          IROperand src = irop_make_vreg(L->biv[b].phi_entry_vr, bbt);
          src.is_unsigned = buns;
          pu_append_line(ctx, line, TCCIR_OP_ASSIGN, tz, src, IROP_NONE);
          int pos = TCCIR_DECODE_VREG_POSITION(L->biv[b].vr);
          if (pos >= 0 && pos < map_n)
            entry_map[pos] = irop_get_vreg(tz);
          top_repairs[n_top_repairs].orig_vr = L->biv[b].vr;
          top_repairs[n_top_repairs].u_vr = irop_get_vreg(tz);
          n_top_repairs++;
        }
      }
      for (int hp = 0; hp < L->nphis; hp++) {
        if (pu_vreg_used_outside_loop(ctx, member, L->phis[hp].dest_vr)) {
          int32_t tz_vr = ssa_edit_alloc_temp(ctx, L->phis[hp].dest_vr);
          if (L->phis[hp].btype == IROP_BTYPE_INT64)
            tcc_ir_vreg_type_set_64bit(ir, tz_vr);
          else if (L->phis[hp].btype == IROP_BTYPE_FLOAT32 || L->phis[hp].btype == IROP_BTYPE_FLOAT64)
            tcc_ir_vreg_type_set_fp(ir, tz_vr, 1, L->phis[hp].btype == IROP_BTYPE_FLOAT64);
          IROperand tz = irop_make_vreg(tz_vr, L->phis[hp].btype);
          IROperand src = irop_make_vreg(L->phis[hp].entry_vr, L->phis[hp].btype);
          tz.is_unsigned = src.is_unsigned = L->phis[hp].is_unsigned;
          pu_append_line(ctx, line, TCCIR_OP_ASSIGN, tz, src, IROP_NONE);
          int pos = TCCIR_DECODE_VREG_POSITION(L->phis[hp].dest_vr);
          if (pos >= 0 && pos < map_n)
            entry_map[pos] = tz_vr;
          top_repairs[n_top_repairs].orig_vr = L->phis[hp].dest_vr;
          top_repairs[n_top_repairs].u_vr = tz_vr;
          n_top_repairs++;
        }
      }
      if (L->tst_op == TCCIR_OP_TEST_ZERO) {
        pu_append_line(ctx, line, TCCIR_OP_TEST_ZERO, IROP_NONE, iv_entry, IROP_NONE);
      } else {
        IROperand c1 = L->iv_src1 ? iv_entry : L->n;
        IROperand c2 = L->iv_src1 ? L->n : iv_entry;
        pu_append_line(ctx, line, TCCIR_OP_CMP, IROP_NONE, c1, c2);
      }
      pu_append_jumpif(ctx, line, L->jcond_to_exit, L->real_exit_b);
      ssa_edit_add_phi_edge_copy(ctx, L->real_exit_b, ph_cur, L->exit_pred_in_R, entry_map, map_n);
      ph_cur = ssa_edit_new_block(ctx, ph_cur);
    } else if (L->legacy && !guard && L->cond != TOK_NE) {
      IROperand c1 = L->iv_src1 ? iv_entry : L->n;
      IROperand c2 = L->iv_src1 ? L->n : iv_entry;
      pu_append_line(ctx, line, TCCIR_OP_CMP, IROP_NONE, c1, c2);
      pu_append_jumpif(ctx, line, invert_cond_token(L->jcond_to_hdr), actual_hdr);
      r_entry_preds[n_r_entry_preds++] = ph_cur;
      ph_cur = ssa_edit_new_block(ctx, ph_cur);
    } else if (!L->legacy && L->cond != TOK_NE) {
      pu_test_exit(ctx, line, L, E, actual_hdr);
      r_entry_preds[n_r_entry_preds++] = ph_cur;
      ph_cur = ssa_edit_new_block(ctx, ph_cur);
    }

    IROperand n = L->n;
    if (irop_is_immediate(n) && s > 0) {
      IROperand tn = pu_alloc_temp_op(ctx, bt, ctl_uns);
      pu_append_line(ctx, line, TCCIR_OP_ASSIGN, tn, pu_imm(irop_get_imm64_ex(ir, n), bt), IROP_NONE);
      n = tn;
    }
    IROperand d;
    if (s > 0) {
      d = pu_alloc_temp_op(ctx, bt, 1);
      pu_append_line(ctx, line, TCCIR_OP_SUB, d, n, E);
    } else if (!L->legacy && irop_is_immediate(L->n) && irop_get_imm64_ex(ir, L->n) == 0) {
      d = E;
    } else {
      d = pu_alloc_temp_op(ctx, bt, 1);
      pu_append_line(ctx, line, TCCIR_OP_SUB, d, E, n);
    }
    pu_append_line(ctx, line, TCCIR_OP_CMP, IROP_NONE, d, pu_imm(span, bt));
    pu_append_jumpif(ctx, line, TOK_ULT, actual_hdr);
    r_entry_preds[n_r_entry_preds++] = ph_cur;

    int u_setup_b = ssa_edit_new_block(ctx, ph_cur);
    IROperand mk = pu_alloc_temp_op(ctx, bt, ctl_uns);
    lim = pu_alloc_temp_op(ctx, bt, ctl_uns);
    pu_append_line(ctx, line, TCCIR_OP_AND, mk, d, pu_imm(-span, bt));
    pu_append_line(ctx, line, s > 0 ? TCCIR_OP_ADD : TCCIR_OP_SUB, lim, iv_entry, mk);
    u_entry_pred = u_setup_b;
  }

  ssa_edit_jump(ctx, -1);
  int u_b = ssa_edit_new_block(ctx, u_entry_pred);
  ssa_edit_redirect(ctx, u_entry_pred, -1, u_b);

  /* Allocate PHIs at u_b for SSA-PHI BIVs and carried scalar PHIs. */
  int32_t u_biv_phi[PU_MAX_BIV];
  int32_t u_biv_next[PU_MAX_BIV];
  for (int b = 0; b < L->nbiv; b++) {
    u_biv_phi[b] = u_biv_next[b] = -1;
    if (L->biv[b].is_phi) {
      int bbt = irop_get_btype(L->biv[b].dest);
      uint8_t buns = L->biv[b].dest.is_unsigned;
      u_biv_phi[b] = irop_get_vreg(pu_alloc_temp_op(ctx, bbt, buns));
      u_biv_next[b] = irop_get_vreg(pu_alloc_temp_op(ctx, bbt, buns));
      ssa_edit_add_phi2(ctx, u_b, u_biv_phi[b], bbt, buns,
                        u_entry_pred, L->biv[b].phi_entry_vr, u_b, u_biv_next[b]);
    }
  }

  int32_t u_phi[PU_MAX_PHIS];
  int32_t cur_phi[PU_MAX_PHIS];
  int32_t last_iter_phi[PU_MAX_PHIS];
  for (int hp = 0; hp < L->nphis; hp++) {
    u_phi[hp] = ssa_edit_alloc_temp(ctx, L->phis[hp].dest_vr);
    if (L->phis[hp].btype == IROP_BTYPE_INT64)
      tcc_ir_vreg_type_set_64bit(ir, u_phi[hp]);
    else if (L->phis[hp].btype == IROP_BTYPE_FLOAT32 || L->phis[hp].btype == IROP_BTYPE_FLOAT64)
      tcc_ir_vreg_type_set_fp(ir, u_phi[hp], 1, L->phis[hp].btype == IROP_BTYPE_FLOAT64);
    cur_phi[hp] = last_iter_phi[hp] = u_phi[hp];
  }

  /* Temporarily NOP out control & skipped BIV instructions so ssa_edit_copy_block_body
   * clones only the `L->ncopy` body instructions per iteration. */
  PuSavedQuad saved[PU_MAX_SPAN + 8];
  int nsaved = 0;
  for (int p = 0; p < L->nseq; p++) {
    if (pu_ctl_pos(L, p) || pu_skipped(L, p)) {
      int idx = L->seq[p];
      saved[nsaved].idx = idx;
      saved[nsaved].op = ir->compact_instructions[idx].op;
      nsaved++;
      ir->compact_instructions[idx].op = TCCIR_OP_NOP;
    }
  }
  if (L->back >= 0 && ir->compact_instructions[L->back].op != TCCIR_OP_NOP) {
    saved[nsaved].idx = L->back;
    saved[nsaved].op = ir->compact_instructions[L->back].op;
    nsaved++;
    ir->compact_instructions[L->back].op = TCCIR_OP_NOP;
  }

  int32_t last_biv_v0[PU_MAX_BIV];
  for (int b = 0; b < L->nbiv; b++)
    last_biv_v0[b] = -1;

  for (int c = 0; c < k; c++) {
    for (int i = 0; i < map_n; i++)
      map[i] = -1;
    for (int hp = 0; hp < L->nphis; hp++) {
      int pos = TCCIR_DECODE_VREG_POSITION(L->phis[hp].dest_vr);
      if (pos >= 0 && pos < map_n)
        map[pos] = cur_phi[hp];
      if (c == k - 1)
        last_iter_phi[hp] = cur_phi[hp];
    }

    int32_t nonphi_pre_vr[PU_MAX_BIV];
    int32_t nonphi_post_vr[PU_MAX_BIV];
    for (int b = 0; b < L->nbiv; b++) {
      nonphi_pre_vr[b] = nonphi_post_vr[b] = -1;
      const PuBiv *bv = &L->biv[b];
      int bbt = irop_get_btype(bv->dest);
      uint8_t buns = bv->dest.is_unsigned;
      int imm_bt = irop_get_btype(bv->imm);
      int64_t off0 = (int64_t)c * bv->step;
      int64_t off1 = (int64_t)(c + 1) * bv->step;
      if (bv->is_phi) {
        IROperand base_op = irop_make_vreg(u_biv_phi[b], bbt);
        base_op.is_unsigned = buns;
        int32_t v0_vr = u_biv_phi[b];
        if (off0 != 0 && (biv_reads_v0[b] || c == k - 1)) {
          IROperand t0_op = pu_alloc_temp_op(ctx, bbt, buns);
          pu_append_line(ctx, line, TCCIR_OP_ADD, t0_op, base_op, pu_imm(off0, imm_bt));
          v0_vr = irop_get_vreg(t0_op);
        }
        if (c == k - 1)
          last_biv_v0[b] = v0_vr;
        int pos0 = TCCIR_DECODE_VREG_POSITION(bv->vr);
        if (pos0 >= 0 && pos0 < map_n)
          map[pos0] = v0_vr;

        if (biv_reads_t1[b]) {
          IROperand t1_op = pu_alloc_temp_op(ctx, bbt, buns);
          pu_append_line(ctx, line, TCCIR_OP_ADD, t1_op, base_op, pu_imm(off1, imm_bt));
          int pos1 = TCCIR_DECODE_VREG_POSITION(bv->t1);
          if (pos1 >= 0 && pos1 < map_n)
            map[pos1] = irop_get_vreg(t1_op);
        }
      } else {
        if (off0 != 0 && biv_reads_pre[b]) {
          IROperand t_op = pu_alloc_temp_op(ctx, bbt, buns);
          pu_append_line(ctx, line, TCCIR_OP_ADD, t_op, bv->dest, pu_imm(off0, imm_bt));
          nonphi_pre_vr[b] = irop_get_vreg(t_op);
        }
        if (off1 != 0 && biv_reads_post[b]) {
          IROperand t_op = pu_alloc_temp_op(ctx, bbt, buns);
          pu_append_line(ctx, line, TCCIR_OP_ADD, t_op, bv->dest, pu_imm(off1, imm_bt));
          nonphi_post_vr[b] = irop_get_vreg(t_op);
        }
      }
    }

    int copy_start = ir->next_instruction_index;
    ssa_edit_copy_block_body(ctx, u_b, L->chain, L->nchain, map, map_n);
    int copy_end = ir->next_instruction_index;
    if (copy_end - copy_start != L->ncopy)
      tcc_ice("loop_unroll_partial: copied %d instructions, expected %d", copy_end - copy_start, L->ncopy);

    for (int b = 0; b < L->nbiv; b++) {
      if (L->biv[b].is_phi || (nonphi_pre_vr[b] < 0 && nonphi_post_vr[b] < 0))
        continue;
      for (int ke = 0; ke < L->ncopy; ke++) {
        int orig_pos = kept_pos[ke];
        int32_t repl = (orig_pos > L->biv[b].def_pos) ? nonphi_post_vr[b] : nonphi_pre_vr[b];
        if (repl >= 0)
          pu_patch_nonphi_biv_in_quad(ctx, copy_start + ke, L->biv[b].vr, repl);
      }
    }

    int32_t next_phi[PU_MAX_PHIS];
    for (int hp = 0; hp < L->nphis; hp++) {
      int32_t lv = L->phis[hp].latch_vr;
      if (lv >= 0 && TCCIR_DECODE_VREG_TYPE(lv) == TCCIR_VREG_TYPE_TEMP) {
        int lpos = TCCIR_DECODE_VREG_POSITION(lv);
        if (lpos >= 0 && lpos < map_n && map[lpos] >= 0)
          lv = map[lpos];
      }
      next_phi[hp] = lv;
    }
    if (c == k - 1) {
      for (int i = 0; i < map_n; i++)
        last_map[i] = map[i];
    }
    for (int hp = 0; hp < L->nphis; hp++)
      cur_phi[hp] = next_phi[hp];
  }

  for (int si = nsaved - 1; si >= 0; si--)
    ir->compact_instructions[saved[si].idx].op = saved[si].op;

  for (int hp = 0; hp < L->nphis; hp++) {
    ssa_edit_add_phi2(ctx, u_b, u_phi[hp], L->phis[hp].btype, L->phis[hp].is_unsigned,
                      u_entry_pred, L->phis[hp].entry_vr, u_b, cur_phi[hp]);
  }

  /* Bump every BIV by k * step at the end of U. */
  for (int b = 0; b < L->nbiv; b++) {
    const PuBiv *bv = &L->biv[b];
    int bbt = irop_get_btype(bv->dest);
    int imm_bt = irop_get_btype(bv->imm);
    if (bv->is_phi) {
      IROperand d_op = irop_make_vreg(u_biv_next[b], bbt);
      IROperand s_op = irop_make_vreg(u_biv_phi[b], bbt);
      d_op.is_unsigned = s_op.is_unsigned = bv->dest.is_unsigned;
      pu_append_line(ctx, line, TCCIR_OP_ADD, d_op, s_op, pu_imm(bv->step * k, imm_bt));
      int pos1 = TCCIR_DECODE_VREG_POSITION(bv->t1);
      if (pos1 >= 0 && pos1 < map_n)
        last_map[pos1] = u_biv_next[b];
      int pos0 = TCCIR_DECODE_VREG_POSITION(bv->vr);
      if (pos0 >= 0 && pos0 < map_n)
        last_map[pos0] = L->top ? u_biv_next[b] : last_biv_v0[b];
    } else {
      pu_append_line(ctx, line, TCCIR_OP_ADD, bv->dest, bv->dest, pu_imm(bv->step * k, imm_bt));
    }
  }
  for (int hp = 0; hp < L->nphis; hp++) {
    int pos = TCCIR_DECODE_VREG_POSITION(L->phis[hp].dest_vr);
    if (pos >= 0 && pos < map_n)
      last_map[pos] = L->top ? cur_phi[hp] : last_iter_phi[hp];
  }

  IROperand u_ctl_after = cv->is_phi ? irop_make_vreg(u_biv_next[L->ctl], bt) : cv->dest;
  u_ctl_after.is_unsigned = ctl_uns;

  /* Snapshot live-out repair pairs before clearing/committing. */
  PuRepairPair repairs[PU_MAX_TEMPS + PU_MAX_BIV * 2 + PU_MAX_PHIS];
  int nrepairs = 0;
  if (!L->top || exact) {
    for (int t = 0; t < L->ntemps; t++) {
      int32_t ov = L->temps[t];
      int pos = TCCIR_DECODE_VREG_POSITION(ov);
      if (pos >= 0 && pos < map_n && last_map[pos] >= 0 &&
          pu_vreg_used_outside_loop(ctx, member, ov)) {
        repairs[nrepairs].orig_vr = ov;
        repairs[nrepairs].u_vr = last_map[pos];
        nrepairs++;
      }
    }
    for (int b = 0; b < L->nbiv; b++) {
      if (!L->biv[b].is_phi)
        continue;
      int32_t cands[2] = {L->biv[b].t1, L->biv[b].vr};
      for (int ci = 0; ci < 2; ci++) {
        int32_t ov = cands[ci];
        int pos = (ov >= 0) ? TCCIR_DECODE_VREG_POSITION(ov) : -1;
        if (pos >= 0 && pos < map_n && last_map[pos] >= 0 &&
            pu_vreg_used_outside_loop(ctx, member, ov)) {
          repairs[nrepairs].orig_vr = ov;
          repairs[nrepairs].u_vr = last_map[pos];
          nrepairs++;
        }
      }
    }
    for (int hp = 0; hp < L->nphis; hp++) {
      int32_t ov = L->phis[hp].dest_vr;
      int pos = TCCIR_DECODE_VREG_POSITION(ov);
      if (pos >= 0 && pos < map_n && last_map[pos] >= 0 &&
          pu_vreg_used_outside_loop(ctx, member, ov)) {
        repairs[nrepairs].orig_vr = ov;
        repairs[nrepairs].u_vr = last_map[pos];
        nrepairs++;
      }
    }
  }

  if (exact) {
    IROperand c1 = L->iv_src1 ? u_ctl_after : L->n;
    IROperand c2 = L->iv_src1 ? L->n : u_ctl_after;
    pu_append_line(ctx, line, TCCIR_OP_CMP, IROP_NONE, c1, c2);
    int stay_cond = L->top ? invert_cond_token(L->jcond_to_exit) : L->jcond_to_hdr;
    int uj = pu_append_jumpif(ctx, line, stay_cond, u_b);
    ir->compact_instructions[uj].no_unroll = 1;

    int u_ft_b = ssa_edit_new_block(ctx, u_b);
    ssa_edit_jump(ctx, L->real_exit_b);
    ssa_edit_add_phi_edge_copy(ctx, L->real_exit_b, u_ft_b, L->exit_pred_in_R, last_map, map_n);
    ssa_edit_drop_phi_pred(ctx, L->real_exit_b, L->exit_pred_in_R);

    for (int ci = 0; ci < L->nchain; ci++)
      ssa_edit_clear_block(ctx, L->chain[ci]);
    if (hdr_ft_stub >= 0)
      ssa_edit_clear_block(ctx, hdr_ft_stub);
    if (L->exit_b != L->real_exit_b)
      ssa_edit_clear_block(ctx, L->exit_b);

    for (int r = 0; r < nrepairs; r++)
      ssa_opt_replace_all_uses(ctx, repairs[r].orig_vr, repairs[r].u_vr);

    ssa_edit_commit(ctx);
    if (u_b < ctx->cfg->num_blocks)
      ir->compact_instructions[ctx->cfg->blocks[u_b].start_idx].align_target = 1;
    return ir->next_instruction_index - insns_before;
  }

  pu_append_line(ctx, line, TCCIR_OP_CMP, IROP_NONE, u_ctl_after, lim);
  int uj = pu_append_jumpif(ctx, line, TOK_NE, u_b);
  ir->compact_instructions[uj].no_unroll = 1;

  int u_post_b = ssa_edit_new_block(ctx, u_b);
  int u_to_r_pred;
  if (L->top) {
    ssa_edit_jump(ctx, actual_hdr);
    u_to_r_pred = u_post_b;
  } else {
    if (L->legacy) {
      IROperand c1 = L->iv_src1 ? u_ctl_after : L->n;
      IROperand c2 = L->iv_src1 ? L->n : u_ctl_after;
      pu_append_line(ctx, line, TCCIR_OP_CMP, IROP_NONE, c1, c2);
      pu_append_jumpif(ctx, line, invert_cond_token(L->jcond_to_hdr), L->real_exit_b);
    } else {
      IROperand x = u_ctl_after;
      if (L->e != 0) {
        x = pu_alloc_temp_op(ctx, bt, ctl_uns);
        pu_append_line(ctx, line, TCCIR_OP_ADD, x, u_ctl_after, pu_imm(L->e, irop_get_btype(cv->imm)));
      }
      pu_test_exit(ctx, line, L, x, L->real_exit_b);
    }
    ssa_edit_add_phi_edge_copy(ctx, L->real_exit_b, u_post_b, L->exit_pred_in_R, last_map, map_n);
    u_to_r_pred = ssa_edit_new_block(ctx, u_post_b);
    ssa_edit_jump(ctx, actual_hdr);
  }

  /* Wire all new predecessor edges into actual_hdr's PHIs. */
  for (int b = 0; b < L->nbiv; b++) {
    if (!L->biv[b].is_phi)
      continue;
    for (int ep = 0; ep < n_r_entry_preds; ep++)
      ssa_edit_add_phi_operand(ctx, actual_hdr, L->biv[b].vr, r_entry_preds[ep], L->biv[b].phi_entry_vr);
    ssa_edit_add_phi_operand(ctx, actual_hdr, L->biv[b].vr, u_to_r_pred, u_biv_next[b]);
  }
  for (int hp = 0; hp < L->nphis; hp++) {
    for (int ep = 0; ep < n_r_entry_preds; ep++)
      ssa_edit_add_phi_operand(ctx, actual_hdr, L->phis[hp].dest_vr, r_entry_preds[ep], L->phis[hp].entry_vr);
    ssa_edit_add_phi_operand(ctx, actual_hdr, L->phis[hp].dest_vr, u_to_r_pred, cur_phi[hp]);
  }

  if (actual_hdr != L->header_b)
    ssa_edit_set_block_after(ctx, actual_hdr, u_to_r_pred);

  if (!L->top)
    ir->compact_instructions[L->jif].no_unroll = 1;
  else if (L->back >= 0)
    ir->compact_instructions[L->back].no_unroll = 1;
  else
    ir->compact_instructions[L->jif].no_unroll = 1;

  ssa_edit_commit(ctx);
  if (u_b < ctx->cfg->num_blocks)
    ir->compact_instructions[ctx->cfg->blocks[u_b].start_idx].align_target = 1;

  if (!L->top) {
    for (int r = 0; r < nrepairs; r++) {
      int32_t defs[2] = {repairs[r].orig_vr, repairs[r].u_vr};
      ssa_edit_repair(ctx, defs, 2);
    }
  } else {
    for (int r = 0; r < n_top_repairs; r++) {
      int32_t defs[2] = {top_repairs[r].orig_vr, top_repairs[r].u_vr};
      ssa_edit_repair(ctx, defs, 2);
    }
  }

  return ir->next_instruction_index - insns_before;
}

static int pu_try(IRSSAOptCtx *ctx, int header_b, const uint8_t *member, int *budget)
{
  PuLoop L;
  if (!pu_match(ctx, header_b, member, &L)) {
    TCC_DBG_TRACE(pu_trace, (stderr, "unroll_partial: %s h=%d skip: shape\n", funcname, header_b));
    return 0;
  }
  int live_in = 0;
  if (!pu_scan_body(ctx, member, &L, &live_in) || live_in > pu_live_env()) {
    TCC_DBG_TRACE(pu_trace, (stderr, "unroll_partial: %s [%d..%d] skip: body or live-in\n",
                             funcname, L.start, L.end));
    return 0;
  }
  int k = pu_factor(L.ncost);
  if (k < 2 || k * L.ncopy > *budget) {
    TCC_DBG_TRACE(pu_trace, (stderr, "unroll_partial: %s [%d..%d] skip: size %d\n",
                             funcname, L.start, L.end, L.ncopy));
    return 0;
  }
  int64_t trips = pu_const_trips(ctx, member, &L);
  while (trips > 0 && k >= 2 && trips < 2 * k)
    k /= 2;
  if (k < 2)
    return 0;
  int exact = L.legacy && trips > 0 && trips % k == 0;
  if (!exact && pu_exact_env())
    return 0;
  int guard = !L.top && !exact && L.legacy && pu_has_guard(ctx, member, &L);
  TCC_DBG_TRACE(pu_trace, (stderr,
                           "unroll_partial: %s [%d..%d] %s%s%s k=%d body=%d guard=%d trips=%lld e=%lld\n",
                           funcname, L.start, L.end, L.top ? "top" : "bottom", L.pre ? "+pre" : "",
                           L.tst_op == TCCIR_OP_TEST_ZERO ? " test0" : "", k, L.ncopy, guard,
                           (long long)trips, (long long)L.e));
  int added = pu_rewrite(ctx, member, &L, k, guard, exact);
  if (added <= 0)
    return 0;
  *budget -= added;
  return 1;
}

int ssa_opt_loop_unroll_partial(IRSSAOptCtx *ctx)
{
  if (!ctx || !ctx->ir || !ctx->cfg || !ctx->ssa || ctx->ir->next_instruction_index == 0)
    return 0;
  TCCIRState *ir = ctx->ir;
  if (ir->func_has_asm_goto || ir->func_has_label_addr || ctx->cfg->label_block ||
      pu_factor_env() == 1 || (!pu_body_env() && !pu_factor_env()))
    return 0;
  if (!ssa_opt_cfg_has_loop(ctx->cfg))
    return 0;
  for (int i = 0; i < ir->next_instruction_index; i++)
    if (ir->compact_instructions[i].op == TCCIR_OP_IJUMP)
      return 0;
  if (!ssa_opt_refresh_cfg(ctx))
    tcc_ir_ssa_opt_rebuild(ctx);
  if (!ssa_opt_cfg_has_loop(ctx->cfg))
    return 0;

  pu_materialize_epilogue_void(ctx);

  int budget = PU_FN_BUDGET, done = 0;
  for (int round = 0; round < 32 && budget > 0; round++) {
    IRCFG *cfg = ctx->cfg;
    if (!cfg || cfg->num_blocks <= 1)
      break;
    if (!cfg->dom_tin)
      tcc_ir_cfg_compute_dominators(cfg);
    const int nb = cfg->num_blocks;
    unique_ptr(uint8_t) is_header = tcc_mallocz((size_t)nb);
    unique_ptr(uint8_t) member = tcc_malloc((size_t)nb);
    unique_ptr(uint8_t) scratch = tcc_malloc((size_t)nb);
    unique_ptr(int) order = tcc_malloc(sizeof(int) * (size_t)nb);
    lcs_mark_headers(cfg, is_header);
    int nh = 0;
    for (int h = 0; h < nb; h++)
      if (is_header[h] == 1 && (!cfg->dom_tin || cfg->dom_tin[h] >= 0))
        order[nh++] = h;
    for (int a = 1; a < nh; a++)
      for (int b = a; b > 0 && cfg->blocks[order[b]].start_idx > cfg->blocks[order[b - 1]].start_idx; b--) {
        int t = order[b];
        order[b] = order[b - 1];
        order[b - 1] = t;
      }

    int changed_round = 0;
    for (int x = 0; x < nh && budget > 0; x++) {
      int h = order[x];
      lcs_collect_header_members(cfg, h, member, scratch);
      int nested = 0;
      for (int h2 = 0; h2 < nb && !nested; h2++)
        nested = h2 != h && is_header[h2] && member[h2];
      if (!nested && pu_try(ctx, h, member, &budget)) {
        done++;
        changed_round = 1;
        break;
      }
    }
    if (!changed_round)
      break;
  }
  return done;
}
