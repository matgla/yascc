/*
 *  TCC IR - SSA dominance-based loop entry-guard elimination
 *
 *  Folds pre-loop zero-trip guards (`CMP`/`TEST_ZERO` + `JUMPIF`) that are
 *  already decided along every path reaching the guard:
 *    1. By a dominating conditional edge `(D -> S)` on immutable SSA values
 *       (e.g. an outer loop's `0 < n` guard dominating an inner loop's `0 < n`
 *       guard, or an enclosing `if (n >= K)` check).
 *    2. By the exact constant exit value of a dominating counted loop carried
 *       through SSA (`for (i = 0; i < A; i++) ...; for (; i < B; i++) ...`).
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
#include "ssa_opt.h"
#include "opt_utils.h"
#include "opt_loop_utils.h"
#include "iv.h"
#include <limits.h>

#define LGE_MAX_ROUNDS 16
#define LGE_MAX_FACTS  64

typedef struct LgeFact {
  int32_t vr;
  int32_t val;
  int valid_blk;
} LgeFact;

typedef enum {
  LGE_VAL_CONST = 1,
  LGE_VAL_VREG  = 2,
} LgeValKind;

typedef struct LgeVal {
  LgeValKind kind;
  int32_t c;
  int32_t vr;
} LgeVal;

typedef struct LgePred {
  LgeVal lhs;
  LgeVal rhs;
  int cond;
  int cmp_idx;
  int jif_idx;
  int taken_b;
  int nt_b;
} LgePred;

static int lge_swap_cond(int tok)
{
  switch (tok) {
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

/* Map comparison token to ordering domain (0 = EQ/NE, 1 = signed, 2 = unsigned)
 * and 3-bit mask (1 = LESS, 2 = EQUAL, 4 = GREATER). */
static int lge_cond_mask(int tok, int *out_dom, int *out_mask)
{
  switch (tok) {
  case TOK_EQ:  *out_dom = 0; *out_mask = 2;     return 1;
  case TOK_NE:  *out_dom = 0; *out_mask = 1 | 4; return 1;
  case TOK_LT:  *out_dom = 1; *out_mask = 1;     return 1;
  case TOK_LE:  *out_dom = 1; *out_mask = 1 | 2; return 1;
  case TOK_GT:  *out_dom = 1; *out_mask = 4;     return 1;
  case TOK_GE:  *out_dom = 1; *out_mask = 4 | 2; return 1;
  case TOK_ULT: *out_dom = 2; *out_mask = 1;     return 1;
  case TOK_ULE: *out_dom = 2; *out_mask = 1 | 2; return 1;
  case TOK_UGT: *out_dom = 2; *out_mask = 4;     return 1;
  case TOK_UGE: *out_dom = 2; *out_mask = 4 | 2; return 1;
  default:      return 0;
  }
}

static int lge_lookup_fact(IRCFG *cfg, const LgeFact *facts, int nfacts,
                           int at_blk, int32_t vr, int32_t *out_val)
{
  if (vr < 0 || at_blk < 0)
    return 0;
  for (int i = 0; i < nfacts; i++) {
    if (facts[i].vr == vr && tcc_ir_cfg_dominates(cfg, facts[i].valid_blk, at_blk)) {
      *out_val = facts[i].val;
      return 1;
    }
  }
  return 0;
}

static int lge_resolve_const32(IRSSAOptCtx *ctx, const LgeFact *facts, int nfacts,
                               int at_blk, IROperand op, int32_t *out_val)
{
  TCCIRState *ir = ctx->ir;
  for (int hop = 0; hop < 6; hop++) {
    if (irop_is_none(op) || irop_is_64bit(op))
      return 0;
    if (irop_is_immediate(op)) {
      *out_val = (int32_t)irop_get_imm64_ex(ir, op);
      return 1;
    }
    if (!irop_is_vreg_value(op))
      return 0;
    int32_t vr = irop_get_vreg(op);
    if (lge_lookup_fact(ctx->cfg, facts, nfacts, at_blk, vr, out_val))
      return 1;
    if (TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
      return 0;
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
      return 0;
    IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
    if (tcc_ir_instr_access_is_volatile(ir, dq) || tcc_ir_barrel_shift_at(ir, dq))
      return 0;
    if (dq->op != TCCIR_OP_ASSIGN &&
        !(dq->op == TCCIR_OP_STORE && irop_dest_defines_vreg(tcc_ir_op_get_dest(ir, dq))))
      return 0;
    op = tcc_ir_op_get_src1(ir, dq);
  }
  return 0;
}

static int lge_vreg_is_immutable(IRSSAOptCtx *ctx, int32_t vr)
{
  if (vr < 0)
    return 0;
  int ty = TCCIR_DECODE_VREG_TYPE(vr);
  if (ty == TCCIR_VREG_TYPE_TEMP) {
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    return vi && ssa_opt_def_total(vi) == 1;
  }
  if (ty == TCCIR_VREG_TYPE_PARAM)
    return ssa_opt_vreg_is_stable(ctx, vr);
  return 0;
}

/* Verify `vr` cannot be re-defined along any path inside `DomSubtree(succ)`. */
static int lge_vreg_valid_from_succ(IRSSAOptCtx *ctx, int32_t vr, int succ)
{
  if (!lge_vreg_is_immutable(ctx, vr))
    return 0;
  if (TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_PARAM)
    return 1;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi)
    return 0;
  int def_blk = -1;
  if (vi->def_phi_block >= 0)
    def_blk = vi->def_phi_block;
  else if (vi->def_instr >= 0 && vi->def_instr < ctx->cfg->num_instrs)
    def_blk = ctx->cfg->instr_to_block[vi->def_instr];
  if (def_blk < 0)
    return 0;
  return !tcc_ir_cfg_dominates(ctx->cfg, succ, def_blk);
}

static int lge_resolve_val(IRSSAOptCtx *ctx, const LgeFact *facts, int nfacts,
                           int at_blk, IROperand op, LgeVal *out)
{
  if (irop_is_none(op) || irop_get_btype(op) != IROP_BTYPE_INT32)
    return 0;
  int32_t cval = 0;
  if (lge_resolve_const32(ctx, facts, nfacts, at_blk, op, &cval)) {
    *out = (LgeVal){.kind = LGE_VAL_CONST, .c = cval, .vr = -1};
    return 1;
  }
  if (!irop_is_vreg_value(op))
    return 0;
  TCCIRState *ir = ctx->ir;
  int32_t vr = irop_get_vreg(op);
  /* Chase single-def 32-bit copy chains (`T <- P0`) to their root SSA value. */
  for (int hop = 0; hop < 4; hop++) {
    if (TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
      break;
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
      break;
    IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
    if ((dq->op != TCCIR_OP_ASSIGN && dq->op != TCCIR_OP_LOAD) ||
        tcc_ir_instr_access_is_volatile(ir, dq) || tcc_ir_barrel_shift_at(ir, dq))
      break;
    IROperand s1 = tcc_ir_op_get_src1(ir, dq);
    if (!irop_is_vreg_value(s1) || irop_get_btype(s1) != IROP_BTYPE_INT32 ||
        tcc_ir_operand_names_volatile_var(ir, s1))
      break;
    int32_t svr = irop_get_vreg(s1);
    if (!lge_vreg_is_immutable(ctx, svr))
      break;
    if (lge_lookup_fact(ctx->cfg, facts, nfacts, at_blk, svr, &cval)) {
      *out = (LgeVal){.kind = LGE_VAL_CONST, .c = cval, .vr = -1};
      return 1;
    }
    vr = svr;
  }
  if (!lge_vreg_is_immutable(ctx, vr))
    return 0;
  *out = (LgeVal){.kind = LGE_VAL_VREG, .c = 0, .vr = vr};
  return 1;
}

static int lge_extract_pred(IRSSAOptCtx *ctx, const LgeFact *facts, int nfacts,
                            int blk, LgePred *out)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const IRBasicBlock *bb = &cfg->blocks[blk];
  if (bb->num_succs != 2)
    return 0;

  int jif_i = -1;
  for (int i = bb->end_idx - 1; i >= bb->start_idx; i--) {
    if (ir->compact_instructions[i].op != TCCIR_OP_NOP) {
      jif_i = i;
      break;
    }
  }
  if (jif_i < 0 || ir->compact_instructions[jif_i].op != TCCIR_OP_JUMPIF)
    return 0;

  int cmp_i = -1;
  for (int i = jif_i - 1; i >= bb->start_idx; i--) {
    if (ir->compact_instructions[i].op != TCCIR_OP_NOP) {
      cmp_i = i;
      break;
    }
  }
  if (cmp_i < 0)
    return 0;

  IRQuadCompact *cq = &ir->compact_instructions[cmp_i];
  IRQuadCompact *jq = &ir->compact_instructions[jif_i];
  if (tcc_ir_barrel_shift_at(ir, cq))
    return 0;

  int target_idx = (int)tcc_ir_op_dest_imm(ir, jq);
  if (target_idx < 0 || target_idx >= cfg->num_instrs)
    return 0;
  int taken_b = cfg->instr_to_block[target_idx];
  int nt_b = (bb->succs[0] == taken_b) ? bb->succs[1] : bb->succs[0];
  if (taken_b < 0 || nt_b < 0 || taken_b == nt_b)
    return 0;

  int cond = (int)tcc_ir_op_src1_imm(ir, jq);
  LgeVal lhs, rhs;
  if (cq->op == TCCIR_OP_TEST_ZERO) {
    if (cond != TOK_EQ && cond != TOK_NE)
      return 0;
    if (!lge_resolve_val(ctx, facts, nfacts, blk, tcc_ir_op_get_src1(ir, cq), &lhs))
      return 0;
    rhs = (LgeVal){.kind = LGE_VAL_CONST, .c = 0, .vr = -1};
  } else if (cq->op == TCCIR_OP_CMP) {
    if (!lge_resolve_val(ctx, facts, nfacts, blk, tcc_ir_op_get_src1(ir, cq), &lhs) ||
        !lge_resolve_val(ctx, facts, nfacts, blk, tcc_ir_op_get_src2(ir, cq), &rhs))
      return 0;
  } else {
    return 0;
  }

  if (lhs.kind == LGE_VAL_CONST && rhs.kind == LGE_VAL_VREG) {
    int swapped = lge_swap_cond(cond);
    if (swapped < 0)
      return 0;
    LgeVal tmp = lhs;
    lhs = rhs;
    rhs = tmp;
    cond = swapped;
  }

  int dom, mask;
  if (!lge_cond_mask(cond, &dom, &mask))
    return 0;

  out->lhs = lhs;
  out->rhs = rhs;
  out->cond = cond;
  out->cmp_idx = cmp_i;
  out->jif_idx = jif_i;
  out->taken_b = taken_b;
  out->nt_b = nt_b;
  return 1;
}

static int lge_signed_interval(int cond, int32_t k, int64_t *lo, int64_t *hi)
{
  switch (cond) {
  case TOK_EQ: *lo = k; *hi = k; return 1;
  case TOK_LT:
    if (k == INT32_MIN) return 0;
    *lo = INT32_MIN; *hi = (int64_t)k - 1; return 1;
  case TOK_LE: *lo = INT32_MIN; *hi = k; return 1;
  case TOK_GT:
    if (k == INT32_MAX) return 0;
    *lo = (int64_t)k + 1; *hi = INT32_MAX; return 1;
  case TOK_GE: *lo = k; *hi = INT32_MAX; return 1;
  case TOK_ULT: {
    uint32_t uk = (uint32_t)k;
    if (uk == 0 || uk > (uint32_t)INT32_MAX + 1u) return 0;
    *lo = 0; *hi = (int64_t)uk - 1; return 1;
  }
  case TOK_ULE: {
    uint32_t uk = (uint32_t)k;
    if (uk > (uint32_t)INT32_MAX) return 0;
    *lo = 0; *hi = (int64_t)uk; return 1;
  }
  default: return 0;
  }
}

static int lge_unsigned_interval(int cond, int32_t k, int64_t *lo, int64_t *hi)
{
  uint32_t uk = (uint32_t)k;
  switch (cond) {
  case TOK_EQ:  *lo = (int64_t)uk; *hi = (int64_t)uk; return 1;
  case TOK_NE:
    if (uk == 0) { *lo = 1; *hi = (int64_t)UINT32_MAX; return 1; }
    if (uk == UINT32_MAX) { *lo = 0; *hi = (int64_t)UINT32_MAX - 1; return 1; }
    return 0;
  case TOK_ULT:
    if (uk == 0) return 0;
    *lo = 0; *hi = (int64_t)uk - 1; return 1;
  case TOK_ULE: *lo = 0; *hi = (int64_t)uk; return 1;
  case TOK_UGT:
    if (uk == UINT32_MAX) return 0;
    *lo = (int64_t)uk + 1; *hi = (int64_t)UINT32_MAX; return 1;
  case TOK_UGE: *lo = (int64_t)uk; *hi = (int64_t)UINT32_MAX; return 1;
  default:      return 0;
  }
}

/* Decide `g` (`1` = taken, `0` = not taken, `-1` = unknown) given dominating
 * condition `d_cond` on `(d->lhs, d->rhs)`. */
static int lge_imply(const LgePred *d, int d_cond, const LgePred *g)
{
  int d_dom, d_mask, g_dom, g_mask;
  if (!lge_cond_mask(d_cond, &d_dom, &d_mask) ||
      !lge_cond_mask(g->cond, &g_dom, &g_mask))
    return -1;

  /* VREG vs VREG */
  if (d->lhs.kind == LGE_VAL_VREG && d->rhs.kind == LGE_VAL_VREG &&
      g->lhs.kind == LGE_VAL_VREG && g->rhs.kind == LGE_VAL_VREG) {
    int gc = g->cond;
    if (d->lhs.vr == g->rhs.vr && d->rhs.vr == g->lhs.vr)
      gc = lge_swap_cond(gc);
    else if (!(d->lhs.vr == g->lhs.vr && d->rhs.vr == g->rhs.vr))
      return -1;
    if (gc < 0 || !lge_cond_mask(gc, &g_dom, &g_mask))
      return -1;
    if (d_dom != 0 && g_dom != 0 && d_dom != g_dom)
      return -1;
    if ((d_mask & ~g_mask) == 0)
      return 1;
    if ((d_mask & g_mask) == 0)
      return 0;
    return -1;
  }

  /* VREG vs CONST */
  if (d->lhs.kind == LGE_VAL_VREG && d->rhs.kind == LGE_VAL_CONST &&
      g->lhs.kind == LGE_VAL_VREG && g->rhs.kind == LGE_VAL_CONST &&
      d->lhs.vr == g->lhs.vr) {
    if (d->rhs.c == g->rhs.c && (d_dom == 0 || g_dom == 0 || d_dom == g_dom)) {
      if ((d_mask & ~g_mask) == 0)
        return 1;
      if ((d_mask & g_mask) == 0)
        return 0;
    }

    int64_t slo = 0, shi = -1;
    int has_s = lge_signed_interval(d_cond, d->rhs.c, &slo, &shi);
    if (has_s) {
      if (g->cond == TOK_NE) {
        if ((int64_t)g->rhs.c < slo || (int64_t)g->rhs.c > shi)
          return 1;
        if (slo == g->rhs.c && shi == g->rhs.c)
          return 0;
      } else if (g_dom == 1 || g->cond == TOK_EQ) {
        int64_t glo = 0, ghi = -1;
        if (!lge_signed_interval(g->cond, g->rhs.c, &glo, &ghi))
          return 0; /* empty true set (e.g. x <S INT32_MIN) */
        if (glo <= slo && shi <= ghi)
          return 1;
        if (shi < glo || slo > ghi)
          return 0;
      }
    }

    int64_t ulo = 0, uhi = -1;
    int has_u = lge_unsigned_interval(d_cond, d->rhs.c, &ulo, &uhi);
    if (!has_u && has_s && slo >= 0) {
      ulo = slo;
      uhi = shi;
      has_u = 1;
    }
    if (has_u) {
      uint32_t ugk = (uint32_t)g->rhs.c;
      if (g->cond == TOK_NE) {
        if ((int64_t)ugk < ulo || (int64_t)ugk > uhi)
          return 1;
        if (ulo == (int64_t)ugk && uhi == (int64_t)ugk)
          return 0;
      } else if (g_dom == 2 || g->cond == TOK_EQ) {
        int64_t glo = 0, ghi = -1;
        if (!lge_unsigned_interval(g->cond, g->rhs.c, &glo, &ghi))
          return 0; /* empty true set (e.g. x <U 0) */
        if (glo <= ulo && uhi <= ghi)
          return 1;
        if (uhi < glo || ulo > ghi)
          return 0;
      }
    }
  }

  return -1;
}

static void lge_collect_facts(IRSSAOptCtx *ctx, const SsaLoop *loops, int nloops,
                              LgeFact *facts, int *out_nfacts)
{
  IRCFG *cfg = ctx->cfg;
  int nfacts = 0;
  for (int pass = 0; pass < nloops && nfacts < LGE_MAX_FACTS; pass++) {
    int added = 0;
    for (int li = 0; li < nloops && nfacts < LGE_MAX_FACTS; li++) {
      const SsaLoop *lp = &loops[li];
      if (lp->has_early_exit || lp->preheader < 0)
        continue;
      SsaIV ivs[SSA_IV_MAX];
      int nivs = ssa_iv_find_counters(ctx, lp, ivs, SSA_IV_MAX);
      for (int k = 0; k < nivs && nfacts < LGE_MAX_FACTS; k++) {
        const SsaIV *iv = &ivs[k];
        if (iv->width != 32 || iv->trunc_instr >= 0 ||
            iv->step <= 0 || iv->step > 0x10000000)
          continue;
        int32_t entry = 0;
        if (iv->has_const_init)
          entry = (int32_t)iv->init_val;
        else if (!lge_resolve_const32(ctx, facts, nfacts, lp->preheader, iv->init_op, &entry))
          continue;

        int cmp_idx = -1, jif_idx = -1, exit_cond = -1, tests_step = 0;
        IROperand lim_op = IROP_NONE;
        if (!ssa_iv_find_exit_cmp(ctx, lp, iv, &cmp_idx, &jif_idx, &lim_op,
                                  &exit_cond, &tests_step))
          continue;
        if (exit_cond != TOK_GE && exit_cond != TOK_GT &&
            exit_cond != TOK_UGE && exit_cond != TOK_UGT)
          continue;
        int exit_src = tests_step ? lp->latch : lp->header;
        int32_t limit = 0;
        if (!lge_resolve_const32(ctx, facts, nfacts, exit_src, lim_op, &limit))
          continue;

        int trips = compute_trip_count(entry, limit, (int)iv->step, exit_cond);
        if (trips < (tests_step ? 1 : 0))
          continue;

        int is_uns = (exit_cond == TOK_UGE || exit_cond == TOK_UGT);
        int32_t exit_val = 0;
        if (is_uns) {
          uint64_t endu = (uint64_t)(uint32_t)entry + (uint64_t)trips * (uint64_t)iv->step;
          if (endu > (uint64_t)UINT32_MAX)
            continue;
          exit_val = (int32_t)(uint32_t)endu;
        } else {
          int64_t ends = (int64_t)entry + (int64_t)trips * iv->step;
          if (ends < (int64_t)INT32_MIN || ends > (int64_t)INT32_MAX)
            continue;
          exit_val = (int32_t)ends;
        }

        int exit_succ = -1, nexits = 0;
        const IRBasicBlock *eb = &cfg->blocks[exit_src];
        for (int si = 0; si < eb->num_succs; si++) {
          int sb = eb->succs[si];
          if (sb >= 0 && sb < cfg->num_blocks && !lp->in_loop[sb]) {
            exit_succ = sb;
            nexits++;
          }
        }
        if (nexits != 1 || exit_succ < 0)
          continue;
        const IRBasicBlock *sb = &cfg->blocks[exit_succ];
        int reach_preds = 0;
        for (int pi = 0; pi < sb->num_preds; pi++) {
          int p = sb->preds[pi];
          if (p >= 0 && p < cfg->num_blocks && (!cfg->dom_tin || cfg->dom_tin[p] >= 0))
            reach_preds++;
        }
        if (reach_preds != 1)
          continue;

        int32_t out_vr = tests_step ? iv->step_vr : iv->phi_vr;
        if (out_vr < 0 || TCCIR_DECODE_VREG_TYPE(out_vr) != TCCIR_VREG_TYPE_TEMP)
          continue;
        IRSSAVregInfo *ovi = ssa_opt_vinfo(ctx, out_vr);
        if (!ovi || ssa_opt_def_total(ovi) != 1)
          continue;

        int dup = 0;
        for (int f = 0; f < nfacts; f++) {
          if (facts[f].vr == out_vr && facts[f].valid_blk == exit_succ) {
            dup = 1;
            break;
          }
        }
        if (!dup) {
          facts[nfacts++] = (LgeFact){.vr = out_vr, .val = exit_val, .valid_blk = exit_succ};
          added = 1;
        }
      }
    }
    if (!added)
      break;
  }
  *out_nfacts = nfacts;
}

static int lge_find_loop_guard(const IRCFG *cfg, const SsaLoop *lp)
{
  int cur = lp->preheader;
  int child = lp->header;
  for (int steps = 0; steps < cfg->num_blocks && cur >= 0; steps++) {
    if (lp->in_loop[cur] || (cfg->dom_tin && cfg->dom_tin[cur] < 0))
      return -1;
    const IRBasicBlock *bb = &cfg->blocks[cur];
    if (bb->num_succs == 2) {
      int other = -1;
      if (bb->succs[0] == child)
        other = bb->succs[1];
      else if (bb->succs[1] == child)
        other = bb->succs[0];
      if (other >= 0 && other != child && !lp->in_loop[other])
        return cur;
      return -1;
    }
    if (bb->num_succs != 1 || bb->succs[0] != child)
      return -1;
    int prev = -1, rpreds = 0;
    for (int pi = 0; pi < bb->num_preds; pi++) {
      int p = bb->preds[pi];
      if (p >= 0 && p < cfg->num_blocks && (!cfg->dom_tin || cfg->dom_tin[p] >= 0)) {
        prev = p;
        rpreds++;
      }
    }
    if (rpreds != 1 || prev == cur)
      return -1;
    child = cur;
    cur = prev;
  }
  return -1;
}

static int lge_flags_read_at(TCCIRState *ir, int t)
{
  for (int steps = 0; t >= 0 && t < ir->next_instruction_index && steps <= ir->next_instruction_index; steps++) {
    switch (ir->compact_instructions[t].op) {
    case TCCIR_OP_JUMPIF:
    case TCCIR_OP_SETIF:
    case TCCIR_OP_SELECT:
      return 1;
    case TCCIR_OP_CMP:
    case TCCIR_OP_TEST_ZERO:
    case TCCIR_OP_FUNCCALLVAL:
    case TCCIR_OP_FUNCCALLVOID:
    case TCCIR_OP_RETURNVALUE:
    case TCCIR_OP_RETURNVOID:
      return 0;
    case TCCIR_OP_JUMP:
      t = (int)tcc_ir_op_dest_imm(ir, &ir->compact_instructions[t]);
      break;
    default:
      t++;
    }
  }
  return 1;
}

static int lge_decide_guard(IRSSAOptCtx *ctx, const LgeFact *facts, int nfacts,
                            int g_blk, LgePred *out_g, int *out_taken)
{
  IRCFG *cfg = ctx->cfg;
  if (!lge_extract_pred(ctx, facts, nfacts, g_blk, out_g))
    return 0;

  if (out_g->lhs.kind == LGE_VAL_CONST && out_g->rhs.kind == LGE_VAL_CONST) {
    int r = evaluate_compare_condition(out_g->lhs.c, out_g->rhs.c, out_g->cond);
    if (r == 0 || r == 1) {
      *out_taken = r;
      return 1;
    }
    return 0;
  }

  /* Walk `(s, d = idom[s])` up `g_blk`'s dominator chain: every path from entry
   * to `g_blk` traverses `(d -> s)` iff every reachable pred `p` of `s` not
   * dominated by `s` equals `d`. */
  int s = g_blk;
  for (int steps = 0; steps < cfg->num_blocks && s >= 0; steps++) {
    int d = cfg->blocks[s].idom;
    if (d < 0 || d == s)
      break;
    const IRBasicBlock *sb = &cfg->blocks[s];
    int sole_entry_from_d = 1;
    for (int pi = 0; pi < sb->num_preds; pi++) {
      int p = sb->preds[pi];
      if (p < 0 || p >= cfg->num_blocks || (cfg->dom_tin && cfg->dom_tin[p] < 0))
        continue;
      if (!tcc_ir_cfg_dominates(cfg, s, p) && p != d) {
        sole_entry_from_d = 0;
        break;
      }
    }
    if (sole_entry_from_d) {
      LgePred dp;
      if (lge_extract_pred(ctx, facts, nfacts, d, &dp) &&
          (s == dp.taken_b || s == dp.nt_b)) {
        int d_cond = (s == dp.taken_b) ? dp.cond : invert_condition(dp.cond);
        int lhs_ok = (dp.lhs.kind != LGE_VAL_VREG) || lge_vreg_valid_from_succ(ctx, dp.lhs.vr, s);
        int rhs_ok = (dp.rhs.kind != LGE_VAL_VREG) || lge_vreg_valid_from_succ(ctx, dp.rhs.vr, s);
        if (d_cond >= 0 && lhs_ok && rhs_ok) {
          int r = lge_imply(&dp, d_cond, out_g);
          if (r == 0 || r == 1) {
            *out_taken = r;
            return 1;
          }
        }
      }
    }
    s = d;
  }
  return 0;
}

static void lge_fold_guard(IRSSAOptCtx *ctx, int g_blk, const LgePred *gp, int taken)
{
  TCCIRState *ir = ctx->ir;
  IRQuadCompact *jq = &ir->compact_instructions[gp->jif_idx];
  int surviving_start = taken ? (int)tcc_ir_op_dest_imm(ir, jq) : (gp->jif_idx + 1);
  int keep_cmp = lge_flags_read_at(ir, surviving_start);

  if (taken) {
    IROperand dest = tcc_ir_op_get_dest(ir, jq);
    jq->op = TCCIR_OP_JUMP;
    tcc_ir_set_src1_none(ir, gp->jif_idx);
    tcc_ir_set_src2_none(ir, gp->jif_idx);
    tcc_ir_set_dest(ir, gp->jif_idx, dest);
    if (gp->nt_b != gp->taken_b)
      ssa_drop_phi_edge(ctx, g_blk, gp->nt_b);
  } else {
    ssa_opt_nop_instr(ctx, gp->jif_idx);
    if (gp->taken_b != gp->nt_b)
      ssa_drop_phi_edge(ctx, g_blk, gp->taken_b);
  }

  if (!keep_cmp)
    ssa_opt_nop_instr(ctx, gp->cmp_idx);

  ssa_opt_prune_unreachable_phis(ctx);
  ssa_opt_phi_simplify(ctx);
  ssa_opt_dce_light(ctx);
  if (!ssa_opt_refresh_cfg(ctx))
    tcc_ir_ssa_opt_rebuild(ctx);
}

int ssa_opt_loop_guard_elim(IRSSAOptCtx *ctx)
{
  if (!ctx || !ctx->ir || !ctx->cfg || !ctx->ssa ||
      ctx->ir->func_has_asm_goto || ctx->cfg->label_block)
    return 0;

  int total = 0;
  for (int round = 0; round < LGE_MAX_ROUNDS; round++) {
    if (!ctx->cfg->dom_tin)
      tcc_ir_cfg_compute_dominators(ctx->cfg);
    SsaLoop *loops = NULL;
    int nloops = ssa_iv_collect_loops(ctx, &loops);
    if (nloops <= 0) {
      ssa_iv_free_loops(loops, nloops);
      break;
    }

    LgeFact facts[LGE_MAX_FACTS];
    int nfacts = 0;
    lge_collect_facts(ctx, loops, nloops, facts, &nfacts);

    int folded = 0;
    for (int li = 0; li < nloops; li++) {
      int g_blk = lge_find_loop_guard(ctx->cfg, &loops[li]);
      if (g_blk < 0)
        continue;
      LgePred gp;
      int taken = -1;
      if (lge_decide_guard(ctx, facts, nfacts, g_blk, &gp, &taken)) {
        lge_fold_guard(ctx, g_blk, &gp, taken);
        folded = 1;
        total++;
        break;
      }
    }
    ssa_iv_free_loops(loops, nloops);
    if (!folded)
      break;
  }
  return total;
}
