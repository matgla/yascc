/*
 *  TCC IR - SSA loop rotation (top-tested to bottom-tested)
 *
 *  Copyright (c) 2025-2026 Mateusz Stadnik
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

/* Rotates top-tested natural loops into bottom-tested form while the function
 * stays in SSA form, built on cfg_edit.c:
 *
 *   1. Header H stays in place and becomes the pre-loop guard.
 *   2. ssa_edit_copy_block appends H2 immediately after the latch L, mapping
 *      each phi of H to its operand coming from L.
 *   3. ssa_edit_redirect moves L -> H to L -> H2.
 *   4. After commit, ssa_edit_repair joins every value H defined that is read
 *      outside H, and ssa_opt_phi_simplify drops now-trivial phis.
 *
 * Refuses the same shapes as flat/loop/loop_rotate.c: calls, asm, volatile
 * accesses or second definitions in H; multiple latches; oversized headers or
 * bodies; indirect lvalue operands in the body (RP2350 cycle gate); external
 * entries into the loop body; computed-goto / asm-goto functions. */

#define USING_GLOBALS
#include "ir.h"
#include "ssa_opt.h"
#include "opt_loop_utils.h"
#include "opt_utils.h"
#include "opt/ssa/cprop.h"
#include "opt/ssa/fold.h"
#include "opt/ssa/branch.h"
#include "opt/ssa/gvn.h"
#include <limits.h>

#define SSA_ROTATE_MAX_ROUNDS      64
#define SSA_ROTATE_MAX_HEADER_INS  16
#define SSA_ROTATE_MAX_PREFIX_COST  8
#define SSA_ROTATE_MAX_HCHAIN      16
#define SSA_ROTATE_MAX_BODY_INS   512

static int rot_lval_is_indirect(IROperand op)
{
  int32_t vr = irop_get_vreg(op);
  return op.is_lval && vr >= 0 &&
         !(TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_VAR && irop_is_local(op));
}

/* Unwrap a single-def TEMP defined by LEA or ASSIGN from a non-lval SYMREF or
 * STACKOFF so address fusion checks see the underlying base kind. */
static IROperand rot_unwrap_addr_base(IRSSAOptCtx *ctx, IROperand op)
{
  if (op.is_lval || irop_is_local(op) || irop_is_llocal(op) || !irop_has_vreg(op))
    return op;
  int32_t vr = irop_get_vreg(op);
  if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return op;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
    return op;
  IRQuadCompact *dq = &ctx->ir->compact_instructions[vi->def_instr];
  if (dq->op != TCCIR_OP_LEA && dq->op != TCCIR_OP_ASSIGN)
    return op;
  IROperand s1 = tcc_ir_op_get_src1(ctx->ir, dq);
  if (!s1.is_lval && (irop_get_tag(s1) == IROP_TAG_SYMREF || irop_get_tag(s1) == IROP_TAG_STACKOFF))
    return s1;
  return op;
}

/* True when `iv_vr` at `add_idx` (`Addr[StackLoc] + iv_vr`) is a unit-stride
 * header-phi counter with no other body or post-loop uses, so
 * ssa:iv_strength_reduction eliminates the counter into a post-indexed pointer
 * walk (`ldrb/strb [p], #1` — the 6.012-cycle shape ssa:loop_bottom_test
 * bottom-tested after IVSR). */
static int rot_is_postinc_eliminable_stack_iv(IRSSAOptCtx *ctx, int add_idx, int32_t iv_vr)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  if (iv_vr < 0 || TCCIR_DECODE_VREG_TYPE(iv_vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, iv_vr);
  if (!vi || vi->def_phi_block < 0 || vi->def_instr >= 0 || vi->use_count != 3)
    return 0;
  int hdr = vi->def_phi_block;
  IRPhiNode * iv_phi = NULL;
  for (IRPhiNode *p = ctx->ssa->block_phis[hdr]; p; p = p->next) {
    if (p->dest_vreg == iv_vr) {
      iv_phi = p;
      break;
    }
  }
  if (!iv_phi || iv_phi->num_operands != 2)
    return 0;
  int latch = -1;
  int32_t step_vr = -1;
  for (int k = 0; k < 2; k++) {
    int pb = iv_phi->operands[k].pred_block;
    if (pb >= 0 && tcc_ir_cfg_dominates(cfg, hdr, pb)) {
      if (latch >= 0)
        return 0;
      latch = pb;
      step_vr = iv_phi->operands[k].vreg;
    }
  }
  if (latch < 0 || step_vr < 0 || TCCIR_DECODE_VREG_TYPE(step_vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  IRSSAVregInfo *svi = ssa_opt_vinfo(ctx, step_vr);
  if (!svi || ssa_opt_def_total(svi) != 1 || svi->def_instr < 0 || svi->use_count != 1)
    return 0;
  int step_idx = svi->def_instr;
  IRQuadCompact *sq = &ir->compact_instructions[step_idx];
  if (sq->op != TCCIR_OP_ADD)
    return 0;
  IROperand ss1 = tcc_ir_op_get_src1(ir, sq);
  IROperand ss2 = tcc_ir_op_get_src2(ir, sq);
  int step_ok = 0;
  if (irop_get_vreg(ss1) == iv_vr && !ss1.is_lval &&
      irop_get_tag(ss2) == IROP_TAG_IMM32 && !ss2.is_lval && ss2.u.imm32 == 1)
    step_ok = 1;
  else if (irop_get_vreg(ss2) == iv_vr && !ss2.is_lval &&
           irop_get_tag(ss1) == IROP_TAG_IMM32 && !ss1.is_lval && ss1.u.imm32 == 1)
    step_ok = 1;
  if (!step_ok)
    return 0;

  int saw_add = 0, saw_step = 0, saw_cmp = 0;
  for (int u = 0; u < vi->use_count; u++) {
    if (vi->uses[u].kind != SSA_USE_INSTR)
      return 0;
    int uidx = vi->uses[u].idx;
    if (uidx == add_idx) {
      saw_add = 1;
    } else if (uidx == step_idx) {
      saw_step = 1;
    } else if (uidx >= 0 && uidx < cfg->num_instrs &&
               cfg->instr_to_block[uidx] == hdr &&
               ir->compact_instructions[uidx].op == TCCIR_OP_CMP) {
      saw_cmp = 1;
    } else {
      return 0;
    }
  }
  return saw_add && saw_step && saw_cmp;
}

/* True when an indirect lvalue operand `op` at instruction `use_idx` will fuse
 * into LOAD_INDEXED / STORE_INDEXED / StackLoc in the mid-tier fusion passes,
 * matching the post-fusion indirect-lvalue gate of flat/loop/loop_rotate.c
 * (notably refusing unscaled stack-array byte walks whose counter is kept,
 * while admitting pure unit-stride stack byte walks that IVSR converts into
 * post-indexed `[p], #1` as ssa:loop_bottom_test did). */
static int rot_deref_will_fuse(IRSSAOptCtx *ctx, int use_idx, const IRQuadCompact *q, IROperand op)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  if (irop_is_local(op) || irop_is_llocal(op) || op.is_complex || irop_is_ldouble(op) ||
      op.btype == IROP_BTYPE_STRUCT)
    return 0;
  int32_t vr = irop_get_vreg(op);
  if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;

  /* Constant frame address (`&local + #k`) folds to a direct StackLoc. */
  if (ssa_opt_resolve_lea_stackloc(ctx, vr) != INT_MIN)
    return 1;

  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0 || vi->use_count != 1)
    return 0;
  int add_idx = vi->def_instr;
  if (add_idx >= use_idx || cfg->instr_to_block[add_idx] != cfg->instr_to_block[use_idx])
    return 0;
  IRQuadCompact *add_q = &ir->compact_instructions[add_idx];
  if (add_q->op != TCCIR_OP_ADD)
    return 0;

  int is_mem_op = (q->op == TCCIR_OP_LOAD || q->op == TCCIR_OP_STORE ||
                   q->op == TCCIR_OP_LOAD_INDEXED || q->op == TCCIR_OP_STORE_INDEXED);
  if (!is_mem_op &&
      (q->op == TCCIR_OP_LOAD_POSTINC || q->op == TCCIR_OP_STORE_POSTINC ||
       q->op == TCCIR_OP_ASSIGN || q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF ||
       q->op == TCCIR_OP_FUNCCALLVOID || q->op == TCCIR_OP_FUNCCALLVAL ||
       q->op == TCCIR_OP_RETURNVALUE || q->op == TCCIR_OP_RETURNVOID ||
       q->op == TCCIR_OP_ASM_INPUT || q->op == TCCIR_OP_ASM_OUTPUT))
    return 0;

  IROperand s1 = tcc_ir_op_get_src1(ir, add_q);
  IROperand s2 = tcc_ir_op_get_src2(ir, add_q);

  /* 1. Scaled index: base + (idx << 1..3).  Note `Addr[StackLoc]` has
   *    tag == IROP_TAG_STACKOFF with is_lval == 0, which load_indexed/gens_fusion
   *    materializes and fuses into LOAD_INDEXED / STORE_INDEXED. */
  for (int side = 0; side < 2; side++) {
    IROperand idx_cand = side == 0 ? s1 : s2;
    IROperand base_cand = side == 0 ? s2 : s1;
    if (!irop_has_vreg(idx_cand) || idx_cand.is_lval)
      continue;
    int32_t ivr = irop_get_vreg(idx_cand);
    if (ivr < 0 || TCCIR_DECODE_VREG_TYPE(ivr) != TCCIR_VREG_TYPE_TEMP)
      continue;
    IRSSAVregInfo *ivi = ssa_opt_vinfo(ctx, ivr);
    if (!ivi || ssa_opt_def_total(ivi) != 1 || ivi->def_instr < 0 || ivi->use_count != 1)
      continue;
    IRQuadCompact *shl_q = &ir->compact_instructions[ivi->def_instr];
    if (shl_q->op != TCCIR_OP_SHL)
      continue;
    IROperand sh_amt = tcc_ir_op_get_src2(ir, shl_q);
    IROperand sh_idx = tcc_ir_op_get_src1(ir, shl_q);
    if (irop_get_tag(sh_amt) != IROP_TAG_IMM32 || sh_amt.is_lval || sh_amt.u.imm32 < 1 || sh_amt.u.imm32 > 3)
      continue;
    if (rot_lval_is_indirect(sh_idx))
      return 0;
    if (irop_is_llocal(sh_idx) || (is_mem_op && irop_is_local(sh_idx)))
      continue;
    if (!base_cand.is_lval && !irop_is_llocal(base_cand))
      return 1;
  }

  /* 2. Constant Thumb-2 displacement: base + #imm in [-255, 4095]. */
  if (op.btype != IROP_BTYPE_INT64 && op.btype != IROP_BTYPE_FLOAT64) {
    for (int side = 0; side < 2; side++) {
      IROperand imm_cand = side == 0 ? s1 : s2;
      IROperand base_cand = side == 0 ? s2 : s1;
      if (irop_get_tag(imm_cand) != IROP_TAG_IMM32 || imm_cand.is_lval)
        continue;
      int disp = (int)imm_cand.u.imm32;
      if (disp < -255 || disp > 4095)
        continue;
      if (!base_cand.is_lval && !irop_is_llocal(base_cand))
        return 1;
    }
  }

  /* 3. Unscaled LOAD/STORE: base + idx where base is a non-stack pointer or
   *    global symbol (admits global byte arrays gv[i], refuses stack dst[j]
   *    unless idx is a pure unit-stride counter that IVSR eliminates to [p],#1). */
  if (is_mem_op) {
    IROperand u1 = rot_unwrap_addr_base(ctx, s1);
    IROperand u2 = rot_unwrap_addr_base(ctx, s2);
    int sym1 = irop_get_tag(u1) == IROP_TAG_SYMREF && !u1.is_lval;
    int sym2 = irop_get_tag(u2) == IROP_TAG_SYMREF && !u2.is_lval;
    int stk1 = irop_get_tag(u1) == IROP_TAG_STACKOFF && !u1.is_lval && !irop_is_llocal(u1);
    int stk2 = irop_get_tag(u2) == IROP_TAG_STACKOFF && !u2.is_lval && !irop_is_llocal(u2);
    if (!(sym1 && sym2)) {
      if (sym1 || sym2) {
        IROperand idx = sym1 ? s2 : s1;
        if (irop_has_vreg(idx) && !irop_is_immediate(idx) && !irop_is_llocal(idx) &&
            (!idx.is_lval || irop_is_local(idx)))
          return 1;
      } else if (stk1 || stk2) {
        IROperand idx = stk1 ? s2 : s1;
        if (!idx.is_lval && irop_has_vreg(idx) && !irop_is_immediate(idx) &&
            rot_is_postinc_eliminable_stack_iv(ctx, add_idx, irop_get_vreg(idx)))
          return 1;
      } else if (irop_has_vreg(u1) && irop_has_vreg(u2) && !irop_is_immediate(u1) && !irop_is_immediate(u2)) {
        if (!u1.is_lval && !irop_is_local(u1) && !irop_is_llocal(u1) &&
            !irop_is_llocal(s2) && (!s2.is_lval || irop_is_local(s2)))
          return 1;
        if (!u2.is_lval && !irop_is_local(u2) && !irop_is_llocal(u2) &&
            !irop_is_llocal(s1) && (!s1.is_lval || irop_is_local(s1)))
          return 1;
      }
    }
  }

  return 0;
}

static int rot_body_op_blocks(IRSSAOptCtx *ctx, int instr_idx, const IRQuadCompact *q, IROperand op)
{
  return rot_lval_is_indirect(op) && !rot_deref_will_fuse(ctx, instr_idx, q, op);
}

/* `mem_inline` lowers `memcpy(ptr, ...)` / `memcpy(..., ptr)` to `#0`-offset
 * STORE_INDEXED / LOAD_INDEXED; classify its base identically to STORE / LOAD. */
static int rot_zero_indexed_blocks(IRSSAOptCtx *ctx, int instr_idx, const IRQuadCompact *q)
{
  TCCIRState *ir = ctx->ir;
  if (q->op != TCCIR_OP_LOAD_INDEXED && q->op != TCCIR_OP_STORE_INDEXED)
    return 0;
  IROperand idx = tcc_ir_op_get_src2(ir, q);
  if (idx.is_lval || irop_get_tag(idx) != IROP_TAG_IMM32 || idx.u.imm32 != 0)
    return 0;
  IROperand base = (q->op == TCCIR_OP_STORE_INDEXED) ? tcc_ir_op_get_dest(ir, q)
                                                     : tcc_ir_op_get_src1(ir, q);
  if (base.is_lval || !irop_has_vreg(base) || irop_is_local(base) || irop_is_llocal(base))
    return 0;
  base.is_lval = 1;
  return rot_body_op_blocks(ctx, instr_idx, q, base);
}

/* Resolve `op` to a known integer constant on entry to `header` (ignoring
 * back-edges from `in_loop`).  Returns 1 with *out set when provably constant. */
static int rot_resolve_entry_const(IRSSAOptCtx *ctx, int header, const uint8_t *in_loop,
                                   IROperand op, int64_t *out, int depth)
{
  TCCIRState *ir = ctx->ir;
  if (depth > 4 || op.is_lval)
    return 0;
  if (irop_is_immediate(op)) {
    *out = irop_get_imm64_ex(ir, op);
    return 1;
  }
  int32_t vr = irop_get_vreg(op);
  if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi)
    return 0;
  if (vi->def_phi_block == header) {
    for (IRPhiNode *phi = ctx->ssa->block_phis[header]; phi; phi = phi->next) {
      if (phi->dest_vreg != vr)
        continue;
      int have = 0;
      int64_t common = 0;
      for (int k = 0; k < phi->num_operands; k++) {
        int p = phi->operands[k].pred_block;
        if (p >= 0 && p < ctx->cfg->num_blocks && in_loop[p])
          continue;
        int64_t v = 0;
        IROperand pop = irop_make_vreg(phi->operands[k].vreg, phi->btype);
        if (!rot_resolve_entry_const(ctx, header, in_loop, pop, &v, depth + 1))
          return 0;
        if (!have) {
          common = v;
          have = 1;
        } else if (v != common) {
          return 0;
        }
      }
      if (have) {
        *out = common;
        return 1;
      }
      return 0;
    }
    return 0;
  }
  if (ssa_opt_def_total(vi) == 1 && vi->def_instr >= 0) {
    IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
    if (dq->op == TCCIR_OP_ASSIGN)
      return rot_resolve_entry_const(ctx, header, in_loop, tcc_ir_op_get_src1(ir, dq), out, depth + 1);
  }
  return 0;
}

/* True when the header's exit branch is provably NOT taken on loop entry, so
 * the pre-loop zero-trip guard folds away after rotation. */
static int rot_guard_provably_folds(IRSSAOptCtx *ctx, int header, int h_end, int h_last,
                                    int taken_in, const uint8_t *in_loop)
{
  TCCIRState *ir = ctx->ir;
  const IRBasicBlock *hb = &ctx->cfg->blocks[h_end];
  int cmp_idx = -1;
  for (int i = h_last - 1; i >= hb->start_idx; i--) {
    int op = ir->compact_instructions[i].op;
    if (op == TCCIR_OP_NOP)
      continue;
    if (op == TCCIR_OP_CMP || op == TCCIR_OP_TEST_ZERO)
      cmp_idx = i;
    break;
  }
  if (cmp_idx < 0)
    return 0;
  IRQuadCompact *cmp_q = &ir->compact_instructions[cmp_idx];
  IROperand s1 = tcc_ir_op_get_src1(ir, cmp_q);
  IROperand s2 = (cmp_q->op == TCCIR_OP_TEST_ZERO)
                     ? irop_make_imm32(-1, 0, IROP_BTYPE_INT32)
                     : tcc_ir_op_get_src2(ir, cmp_q);
  int64_t v1 = 0, v2 = 0;
  if (!rot_resolve_entry_const(ctx, header, in_loop, s1, &v1, 0) ||
      !rot_resolve_entry_const(ctx, header, in_loop, s2, &v2, 0))
    return 0;
  int cond = (int)tcc_ir_op_src1_imm(ir, &ir->compact_instructions[h_last]);
  int eval = evaluate_compare_condition_cmp_annotated(ir, cmp_q, v1, v2, cond, s1, s2);
  if (eval < 0)
    return 0;
  return taken_in ? (eval == 1) : (eval == 0);
}

static int rot_is_def_quad(TCCIRState *ir, const IRQuadCompact *q)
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

static int rot_last_non_nop(TCCIRState *ir, const IRBasicBlock *bb)
{
  for (int i = bb->end_idx - 1; i >= bb->start_idx; i--) {
    if (ir->compact_instructions[i].op != TCCIR_OP_NOP)
      return i;
  }
  return -1;
}

static int rot_edge_redirectable(TCCIRState *ir, const IRCFG *cfg, int from, int to)
{
  const IRBasicBlock *fb = &cfg->blocks[from];
  int last = rot_last_non_nop(ir, fb);
  if (last < 0)
    return 0;
  IRQuadCompact *q = &ir->compact_instructions[last];
  if (q->op == TCCIR_OP_JUMP) {
    int t = (int)tcc_ir_op_dest_imm(ir, q);
    return t >= 0 && t < cfg->num_instrs && cfg->instr_to_block[t] == to;
  }
  if (q->op != TCCIR_OP_RETURNVALUE && q->op != TCCIR_OP_RETURNVOID &&
      q->op != TCCIR_OP_IJUMP && q->op != TCCIR_OP_SWITCH_TABLE &&
      !tcc_ir_cfg_instr_ends_flow(ir, q) && from + 1 == to) {
    int tail = fb->end_idx - 1;
    return tail >= fb->start_idx && ir->compact_instructions[tail].op == TCCIR_OP_NOP;
  }
  return 0;
}

/* Fill in_loop[0..nb-1] for the natural loop of back-edge latch -> header.
 * Returns total non-NOP instruction count in the loop body (excluding header). */
static int rot_collect_loop(TCCIRState *ir, const IRCFG *cfg, int header, int latch,
                            uint8_t *in_loop)
{
  const int nb = cfg->num_blocks;
  memset(in_loop, 0, nb);
  in_loop[header] = 1;
  in_loop[latch] = 1;
  int *wl = tcc_malloc(sizeof(int) * nb);
  int sp = 0;
  if (latch != header)
    wl[sp++] = latch;
  while (sp > 0) {
    int b = wl[--sp];
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int i = 0; i < bb->num_preds; i++) {
      int p = bb->preds[i];
      if (p >= 0 && p < nb && !in_loop[p]) {
        in_loop[p] = 1;
        wl[sp++] = p;
      }
    }
  }
  tcc_free(wl);

  int body_ins = 0;
  for (int b = 0; b < nb; b++) {
    if (!in_loop[b] || b == header)
      continue;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
      if (ir->compact_instructions[i].op != TCCIR_OP_NOP)
        body_ins++;
    }
  }
  return body_ins;
}

typedef struct RotCand {
  int header;
  int latch;
  int body_ins;
  int depth;
} RotCand;

static int rot_cand_cmp(const void *a, const void *b)
{
  const RotCand *la = (const RotCand *)a;
  const RotCand *lb = (const RotCand *)b;
  if (la->depth != lb->depth)
    return lb->depth - la->depth; /* deeper (innermost) first */
  return la->header - lb->header; /* siblings in source order */
}

static void rot_ensure_block_after(IRSSAState *ssa, int nb)
{
  if (ssa->block_after && ssa->block_after_len >= nb)
    return;
  int old_len = ssa->block_after ? ssa->block_after_len : 0;
  ssa->block_after = tcc_realloc(ssa->block_after, sizeof(int) * nb);
  for (int i = old_len; i < nb; i++)
    ssa->block_after[i] = -1;
  ssa->block_after_len = nb;
}

static int rot_tail_anchor(const IRSSAState *ssa, int nb, int anchor)
{
  if (!ssa || !ssa->block_after)
    return anchor;
  for (int guard = 0; guard < nb; guard++) {
    int last_ch = -1;
    for (int c = 0; c < nb && c < ssa->block_after_len; c++) {
      if (ssa->block_after[c] == anchor)
        last_ch = c;
    }
    if (last_ch < 0 || last_ch == anchor)
      break;
    anchor = last_ch;
  }
  return anchor;
}

static int rot_in_hchain(int b, const int *h_chain, int h_chain_len)
{
  for (int i = 0; i < h_chain_len; i++)
    if (h_chain[i] == b)
      return 1;
  return 0;
}

static int rot_loop_writes_mem(TCCIRState *ir, const IRCFG *cfg, const uint8_t *in_loop)
{
  for (int b = 0; b < cfg->num_blocks; b++) {
    if (!in_loop[b])
      continue;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP)
        continue;
      if (q->op == TCCIR_OP_FUNCCALLVAL || q->op == TCCIR_OP_FUNCCALLVOID ||
          q->op == TCCIR_OP_INLINE_ASM || q->op == TCCIR_OP_BLOCK_COPY ||
          q->op == TCCIR_OP_STORE_INDEXED || q->op == TCCIR_OP_STORE_POSTINC ||
          q->op == TCCIR_OP_LOAD_POSTINC || q->op == TCCIR_OP_VLA_ALLOC ||
          tcc_ir_instr_access_is_volatile(ir, q))
        return 1;
      if (q->op == TCCIR_OP_STORE) {
        IROperand d = tcc_ir_op_get_dest(ir, q);
        int32_t vr = irop_get_vreg(d);
        if (vr < 0 || irop_is_sym(d) || irop_is_llocal(d) || rot_lval_is_indirect(d) ||
            tcc_ir_vreg_flag_addrtaken_get(ir, vr))
          return 1;
      }
    }
  }
  return 0;
}

static int rot_vreg_written_in_loop(TCCIRState *ir, const IRCFG *cfg, const uint8_t *in_loop, int32_t vr)
{
  for (int b = 0; b < cfg->num_blocks; b++) {
    if (!in_loop[b])
      continue;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP || !rot_is_def_quad(ir, q))
        continue;
      if (tcc_ir_op_dest_vreg(ir, q) == vr)
        return 1;
    }
  }
  return 0;
}

static int rot_is_pure_invariant_op(TccIrOp op)
{
  switch (op) {
  case TCCIR_OP_ADD:
  case TCCIR_OP_SUB:
  case TCCIR_OP_MUL:
  case TCCIR_OP_AND:
  case TCCIR_OP_OR:
  case TCCIR_OP_XOR:
  case TCCIR_OP_SHL:
  case TCCIR_OP_SAR:
  case TCCIR_OP_SHR:
  case TCCIR_OP_ROR:
  case TCCIR_OP_ASSIGN:
  case TCCIR_OP_LEA:
  case TCCIR_OP_LOAD:
  case TCCIR_OP_LOAD_INDEXED:
  case TCCIR_OP_ZEXT:
  case TCCIR_OP_BOOL_OR:
  case TCCIR_OP_BOOL_AND:
  case TCCIR_OP_CLZ:
  case TCCIR_OP_RBIT:
  case TCCIR_OP_REV:
  case TCCIR_OP_REV16:
  case TCCIR_OP_REV64:
    return 1;
  default:
    return 0;
  }
}

static int rot_op_loop_invariant(IRSSAOptCtx *ctx, const uint8_t *in_loop, int loop_writes_mem,
                                 const int32_t *map, int map_n, IROperand op)
{
  TCCIRState *ir = ctx->ir;
  if (op.is_lval) {
    if (loop_writes_mem || tcc_ir_access_is_volatile(ir, op) || tcc_ir_operand_names_volatile_var(ir, op))
      return 0;
  }
  if (irop_is_immediate(op) || !irop_has_vreg(op))
    return 1;
  int32_t vr = irop_get_vreg(op);
  if (vr < 0)
    return 1;
  int vtype = TCCIR_DECODE_VREG_TYPE(vr);
  if (vtype == TCCIR_VREG_TYPE_TEMP) {
    int pos = TCCIR_DECODE_VREG_POSITION(vr);
    if (map && pos >= 0 && pos < map_n && map[pos] == vr)
      return 1;
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    if (!vi || ssa_opt_def_total(vi) != 1)
      return 0;
    int dblk = -1;
    if (vi->def_phi_block >= 0)
      dblk = vi->def_phi_block;
    else if (vi->def_instr >= 0 && vi->def_instr < ctx->cfg->num_instrs)
      dblk = ctx->cfg->instr_to_block[vi->def_instr];
    return dblk >= 0 && dblk < ctx->cfg->num_blocks && !in_loop[dblk];
  }
  if (vtype == TCCIR_VREG_TYPE_PARAM || vtype == TCCIR_VREG_TYPE_VAR) {
    if (tcc_ir_operand_names_volatile_var(ir, op))
      return 0;
    if (tcc_ir_vreg_flag_addrtaken_get(ir, vr) && loop_writes_mem)
      return 0;
    return !rot_vreg_written_in_loop(ir, ctx->cfg, in_loop, vr);
  }
  return 0;
}

static int rot_try_one(IRSSAOptCtx *ctx, int header, int latch, uint8_t *in_loop)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  IRSSAState *ssa = ctx->ssa;
  const int nb = cfg->num_blocks;

  if (header == latch)
    return 0;
  if (tcc_ir_cfg_loop_has_label_block(cfg, header, latch))
    return 0;

  /* Require a single back-edge latch into header (block 0 also has the
   * implicit function-entry edge outside hb->preds[]). */
  const IRBasicBlock *hb = &cfg->blocks[header];
  int latch_cnt = 0;
  int outside_cnt = (header == 0) ? 1 : 0;
  for (int i = 0; i < hb->num_preds; i++) {
    int p = hb->preds[i];
    if (tcc_ir_cfg_dominates(cfg, header, p))
      latch_cnt++;
    else
      outside_cnt++;
  }
  if (latch_cnt != 1 || outside_cnt == 0)
    return 0;

  /* Follow any straight-line single-pred/single-succ header chain H_0 -> ... -> H_k
   * (left behind when inlined constant guards fold in early SSA) to the block
   * ending in the loop's deciding JUMPIF. */
  int h_chain[SSA_ROTATE_MAX_HCHAIN];
  int h_chain_len = 0;
  int cur_h = header;
  while (h_chain_len < SSA_ROTATE_MAX_HCHAIN) {
    h_chain[h_chain_len++] = cur_h;
    const IRBasicBlock *cb = &cfg->blocks[cur_h];
    int cl = rot_last_non_nop(ir, cb);
    if (cl >= 0 && ir->compact_instructions[cl].op == TCCIR_OP_JUMPIF && cb->num_succs == 2)
      break;
    if (cb->num_succs != 1)
      return 0;
    if (cl >= 0) {
      IRQuadCompact *lq = &ir->compact_instructions[cl];
      if (lq->op == TCCIR_OP_RETURNVALUE || lq->op == TCCIR_OP_RETURNVOID ||
          lq->op == TCCIR_OP_IJUMP || lq->op == TCCIR_OP_SWITCH_TABLE ||
          tcc_ir_cfg_instr_ends_flow(ir, lq))
        return 0;
    }
    int nxt = cb->succs[0];
    if (nxt < 0 || nxt >= nb || nxt == header || nxt == latch || !in_loop[nxt] ||
        rot_in_hchain(nxt, h_chain, h_chain_len) ||
        cfg->blocks[nxt].num_preds != 1 || ssa->block_phis[nxt] != NULL)
      return 0;
    cur_h = nxt;
  }
  int h_end = h_chain[h_chain_len - 1];
  const IRBasicBlock *heb = &cfg->blocks[h_end];
  int h_last = rot_last_non_nop(ir, heb);
  if (h_last < 0 || ir->compact_instructions[h_last].op != TCCIR_OP_JUMPIF || heb->num_succs != 2)
    return 0;
  int taken_t = (int)tcc_ir_op_dest_imm(ir, &ir->compact_instructions[h_last]);
  if (taken_t < 0 || taken_t >= cfg->num_instrs)
    return 0;
  int s_taken = cfg->instr_to_block[taken_t];
  int s_ft = (heb->succs[0] == s_taken) ? heb->succs[1] : heb->succs[0];
  int taken_in = in_loop[s_taken];
  int ft_in = in_loop[s_ft];
  if (taken_in == ft_in || rot_in_hchain(s_taken, h_chain, h_chain_len) ||
      rot_in_hchain(s_ft, h_chain, h_chain_len))
    return 0;

  /* Ensure latch edge to header can be redirected cleanly. */
  if (!rot_edge_redirectable(ir, cfg, latch, header))
    return 0;

  /* Validate header instructions across h_chain[0..h_chain_len-1]. */
  int h_ins = 0;
  int h_prefix_cost = 0;
  int h_cmp_idx = -1;
  for (int i = h_last - 1; i >= heb->start_idx; i--) {
    int op = ir->compact_instructions[i].op;
    if (op == TCCIR_OP_NOP)
      continue;
    if (op == TCCIR_OP_CMP || op == TCCIR_OP_TEST_ZERO)
      h_cmp_idx = i;
    break;
  }
  int h_phi_cnt = 0;
  for (IRPhiNode *phi = ssa->block_phis[header]; phi; phi = phi->next)
    h_phi_cnt++;
  int h_def_cap = h_phi_cnt + 1;
  for (int ci = 0; ci < h_chain_len; ci++)
    h_def_cap += cfg->blocks[h_chain[ci]].end_idx - cfg->blocks[h_chain[ci]].start_idx;
  int32_t *h_defs = tcc_malloc(sizeof(int32_t) * (size_t)h_def_cap);
  int h_ndefs = 0;
  int h_instr_temp_escapes = 0;
  int bad = 0;

  for (IRPhiNode *phi = ssa->block_phis[header]; phi; phi = phi->next) {
    if (phi->dest_vreg >= 0 && TCCIR_DECODE_VREG_TYPE(phi->dest_vreg) == TCCIR_VREG_TYPE_TEMP)
      h_defs[h_ndefs++] = phi->dest_vreg;
  }

  for (int ci = 0; ci < h_chain_len && !bad; ci++) {
    const IRBasicBlock *cb = &cfg->blocks[h_chain[ci]];
    for (int i = cb->start_idx; i < cb->end_idx; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP)
        continue;
      if (ci < h_chain_len - 1 && q->op == TCCIR_OP_JUMP)
        continue;
      if (h_chain_len > 1 && (ir_op_has(q->op, IROP_A_SLOT3) || q->op == TCCIR_OP_MLA)) {
        bad = 1;
        break;
      }
      h_ins++;
      if (h_ins > SSA_ROTATE_MAX_HEADER_INS) { bad = 1; break; }
      if (q->op == TCCIR_OP_FUNCCALLVAL || q->op == TCCIR_OP_FUNCCALLVOID ||
          q->op == TCCIR_OP_INLINE_ASM || q->op == TCCIR_OP_TRAP ||
          q->op == TCCIR_OP_STORE_INDEXED || q->op == TCCIR_OP_STORE_POSTINC ||
          q->op == TCCIR_OP_LOAD_POSTINC || q->op == TCCIR_OP_BLOCK_COPY) {
        bad = 1;
        break;
      }
      if (tcc_ir_instr_access_is_volatile(ir, q) ||
          (irop_config[q->op].has_src1 && tcc_ir_operand_names_volatile_var(ir, tcc_ir_op_get_src1(ir, q))) ||
          (irop_config[q->op].has_src2 && tcc_ir_operand_names_volatile_var(ir, tcc_ir_op_get_src2(ir, q))) ||
          (irop_config[q->op].has_dest && tcc_ir_operand_names_volatile_var(ir, tcc_ir_op_get_dest(ir, q)))) {
        bad = 1;
        break;
      }
      if (q->op == TCCIR_OP_STORE) {
        IROperand d = tcc_ir_op_get_dest(ir, q);
        if (rot_lval_is_indirect(d)) { bad = 1; break; }
      }
      if (ci < h_chain_len - 1 || (h_cmp_idx >= 0 && i < h_cmp_idx)) {
        int is_copy = (q->op == TCCIR_OP_ASSIGN && !tcc_ir_op_get_dest(ir, q).is_lval &&
                       !tcc_ir_op_get_src1(ir, q).is_lval);
        if (!is_copy && ++h_prefix_cost > SSA_ROTATE_MAX_PREFIX_COST) {
          bad = 1;
          break;
        }
      }
      if (rot_is_def_quad(ir, q)) {
        int32_t dvr = tcc_ir_op_dest_vreg(ir, q);
        if (dvr >= 0 && TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP) {
          IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, dvr);
          if (vi && ssa_opt_def_total(vi) != 1) {
            bad = 1;
            break;
          }
          if (vi && !h_instr_temp_escapes) {
            int is_latch_phi = 0;
            for (IRPhiNode *phi = ssa->block_phis[header]; phi && !is_latch_phi; phi = phi->next) {
              for (int k = 0; k < phi->num_operands; k++) {
                if (phi->operands[k].pred_block == latch && phi->operands[k].vreg == dvr) {
                  is_latch_phi = 1;
                  break;
                }
              }
            }
            if (!is_latch_phi) {
              for (int u = 0; u < vi->use_count; u++) {
                int ublk = (vi->uses[u].kind == SSA_USE_PHI)
                               ? vi->uses[u].idx
                               : (vi->uses[u].idx >= 0 && vi->uses[u].idx < cfg->num_instrs
                                      ? cfg->instr_to_block[vi->uses[u].idx]
                                      : -1);
                if (ublk < 0 || !rot_in_hchain(ublk, h_chain, h_chain_len)) {
                  h_instr_temp_escapes = 1;
                  break;
                }
              }
            }
          }
          h_defs[h_ndefs++] = dvr;
        }
      }
    }
  }
  if (bad) {
    tcc_free(h_defs);
    return 0;
  }

  /* Validate body: no external entries; calls only when noreturn or when the
   * zero-trip guard provably folds; and non-fusing indirect lvalues only where
   * ssa:loop_header_dup proved bottom-testing profitable on RP2350 (a non-empty
   * header prefix or a branching body without multi-branch extra exits). */
  int s_exit = taken_in ? s_ft : s_taken;
  int body_ins = 0;
  int num_body_blocks = 0;
  int guard_folds = -1;
  int has_unfused_indirect = 0;
  int body_has_returning_call = 0;
  int body_branches = 0;
  int second_exit = 0;
  for (int b = 0; b < nb && !bad; b++) {
    if (!in_loop[b] || rot_in_hchain(b, h_chain, h_chain_len))
      continue;
    num_body_blocks++;
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int i = 0; i < bb->num_preds; i++) {
      if (!in_loop[bb->preds[i]]) {
        bad = 1;
        break;
      }
    }
    if (bb->num_succs == 0)
      second_exit = 1;
    if (bb->num_succs > 1)
      body_branches++;
    for (int si = 0; si < bb->num_succs; si++) {
      int s = bb->succs[si];
      if (s >= 0 && s < nb && !in_loop[s] && s != s_exit)
        second_exit = 1;
    }
    for (int i = bb->start_idx; i < bb->end_idx && !bad; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP)
        continue;
      body_ins++;
      if (body_ins > SSA_ROTATE_MAX_BODY_INS) { bad = 1; break; }
      if (q->op == TCCIR_OP_FUNCCALLVAL || q->op == TCCIR_OP_FUNCCALLVOID) {
        Sym *callee = tcc_ir_op_src1_sym(ir, q);
        if (!(callee && tcc_ir_callee_is_noreturn(callee))) {
          body_has_returning_call = 1;
          if (guard_folds < 0)
            guard_folds = rot_guard_provably_folds(ctx, header, h_end, h_last, taken_in, in_loop);
          if (!guard_folds) {
            bad = 1;
            break;
          }
        }
      }
      if ((irop_config[q->op].has_src1 && rot_body_op_blocks(ctx, i, q, tcc_ir_op_get_src1(ir, q))) ||
          (irop_config[q->op].has_src2 && rot_body_op_blocks(ctx, i, q, tcc_ir_op_get_src2(ir, q))) ||
          (q->op == TCCIR_OP_MLA && rot_body_op_blocks(ctx, i, q, tcc_ir_op_get_accum(ir, q))) ||
          ((q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_STORE_POSTINC) &&
           irop_config[q->op].has_dest && rot_body_op_blocks(ctx, i, q, tcc_ir_op_get_dest(ir, q))) ||
          rot_zero_indexed_blocks(ctx, i, q)) {
        has_unfused_indirect = 1;
      }
    }
  }
  /* Bare 1-instruction empty counting `while (i < n) i++` runs in 4 cycles/trip
   * top-tested on Cortex-M33 against 5 bottom-tested; keep its top test. */
  if (!bad && h_prefix_cost == 0 && num_body_blocks == 1 && body_ins <= 2) {
    /* Latch block holds only `i++` and `JUMP header` (2 non-NOP instructions). */
    const IRBasicBlock *lb = &cfg->blocks[latch];
    int llast = rot_last_non_nop(ir, lb);
    int non_jmp = body_ins - (llast >= 0 && ir->compact_instructions[llast].op == TCCIR_OP_JUMP ? 1 : 0);
    if (non_jmp <= 1)
      bad = 1;
  }
  if (!bad && has_unfused_indirect) {
    if (body_has_returning_call || h_instr_temp_escapes)
      bad = 1;
    else if (h_prefix_cost == 0 && (body_branches == 0 || (second_exit && body_branches > 1)))
      bad = 1;
  }
  if (bad) {
    tcc_free(h_defs);
    return 0;
  }

  /* Build substitution map: H's phis map to fresh back-edge definitions at the
   * top of H2 so ssa_edit_repair never treats an in-body latch expression as a
   * mid-iteration redefinition of H's phi before the back-edge is crossed. */
  int map_n = ctx->vinfo_cap > ir->next_temporary_variable ? ctx->vinfo_cap : ir->next_temporary_variable;
  int next_pos = TCCIR_DECODE_VREG_TYPE(ssa->next_ssa_vreg) == TCCIR_VREG_TYPE_TEMP
                     ? TCCIR_DECODE_VREG_POSITION(ssa->next_ssa_vreg)
                     : ssa->next_ssa_vreg;
  if (next_pos > map_n)
    map_n = next_pos;
  int32_t *map = tcc_malloc(sizeof(int32_t) * (map_n > 0 ? map_n : 1));
  for (int i = 0; i < map_n; i++)
    map[i] = -1;

  typedef struct RotPhiCopy {
    int32_t dest_vr;
    int32_t latch_vr;
    int btype;
    uint8_t ldbl;
    uint8_t is_unsigned;
    uint8_t is_complex;
  } RotPhiCopy;
  RotPhiCopy *phi_copies = tcc_malloc(sizeof(RotPhiCopy) * (size_t)(h_phi_cnt + 1));
  int nphis = 0;

  for (IRPhiNode *phi = ssa->block_phis[header]; phi; phi = phi->next) {
    int32_t dvr = phi->dest_vreg;
    if (dvr < 0 || TCCIR_DECODE_VREG_TYPE(dvr) != TCCIR_VREG_TYPE_TEMP)
      continue;
    int pos = TCCIR_DECODE_VREG_POSITION(dvr);
    if (pos < 0 || pos >= map_n)
      continue;
    int32_t latch_val = -1;
    for (int k = 0; k < phi->num_operands; k++) {
      if (phi->operands[k].pred_block == latch) {
        latch_val = phi->operands[k].vreg;
        break;
      }
    }
    if (latch_val < 0) {
      tcc_free(phi_copies);
      tcc_free(map);
      tcc_free(h_defs);
      return 0;
    }
    if (latch_val == dvr) {
      map[pos] = dvr;
      continue;
    }
    phi_copies[nphis].dest_vr = dvr;
    phi_copies[nphis].latch_vr = latch_val;
    phi_copies[nphis].btype = phi->btype;
    phi_copies[nphis].ldbl = phi->ldbl;
    phi_copies[nphis].is_unsigned = phi->is_unsigned;
    phi_copies[nphis].is_complex = phi->is_complex;
    nphis++;
  }

  /* Mark loop-invariant TEMPs defined in H (which strictly dominates H2) with
   * map[pos] = dvr so ssa_edit_copy_block_chain_into reuses H's dominating value
   * instead of re-evaluating invariant addresses/loads inside H2. */
  {
    int loop_writes_mem = rot_loop_writes_mem(ir, cfg, in_loop);
    for (int ci = 0; ci < h_chain_len; ci++) {
      const IRBasicBlock *cb = &cfg->blocks[h_chain[ci]];
      for (int i = cb->start_idx; i < cb->end_idx; i++) {
        IRQuadCompact *q = &ir->compact_instructions[i];
        if (!rot_is_pure_invariant_op(q->op) || !rot_is_def_quad(ir, q))
          continue;
        int32_t dvr = tcc_ir_op_dest_vreg(ir, q);
        if (dvr < 0 || TCCIR_DECODE_VREG_TYPE(dvr) != TCCIR_VREG_TYPE_TEMP)
          continue;
        int pos = TCCIR_DECODE_VREG_POSITION(dvr);
        if (pos < 0 || pos >= map_n || map[pos] >= 0)
          continue;
        if (irop_config[q->op].has_src1 &&
            !rot_op_loop_invariant(ctx, in_loop, loop_writes_mem, map, map_n, tcc_ir_op_get_src1(ir, q)))
          continue;
        if (irop_config[q->op].has_src2 &&
            !rot_op_loop_invariant(ctx, in_loop, loop_writes_mem, map, map_n, tcc_ir_op_get_src2(ir, q)))
          continue;
        map[pos] = dvr;
      }
    }
  }

  /* Perform the rotation in SSA form. */
  ssa_edit_begin(ctx);
  int h2 = ssa_edit_new_block(ctx, latch);
  int32_t *copy_vr = nphis > 0 ? tcc_malloc(sizeof(int32_t) * (size_t)nphis) : NULL;
  int32_t *stage_vr = NULL;
  if (nphis > 0) {
    int has_cross_phi = 0;
    for (int p = 0; p < nphis && !has_cross_phi; p++) {
      for (int q = 0; q < nphis; q++) {
        if (phi_copies[p].latch_vr == phi_copies[q].dest_vr) {
          has_cross_phi = 1;
          break;
        }
      }
    }
    if (has_cross_phi) {
      stage_vr = tcc_malloc(sizeof(int32_t) * (size_t)nphis);
      for (int p = 0; p < nphis; p++) {
        int32_t tvr = ssa_edit_alloc_temp(ctx, phi_copies[p].dest_vr);
        if (phi_copies[p].btype == IROP_BTYPE_INT64)
          tcc_ir_vreg_type_set_64bit(ir, tvr);
        else if (phi_copies[p].btype == IROP_BTYPE_FLOAT32 || phi_copies[p].btype == IROP_BTYPE_FLOAT64)
          tcc_ir_vreg_type_set_fp(ir, tvr, 1, phi_copies[p].btype == IROP_BTYPE_FLOAT64);
        if (phi_copies[p].is_complex)
          tcc_ir_vreg_type_set_complex(ir, tvr);
        IROperand dst_op = irop_make_vreg(tvr, phi_copies[p].btype);
        irop_set_ldouble_kind(&dst_op, phi_copies[p].ldbl);
        dst_op.is_unsigned = phi_copies[p].is_unsigned;
        dst_op.is_complex = phi_copies[p].is_complex;
        IROperand src_op = irop_make_vreg(phi_copies[p].latch_vr, phi_copies[p].btype);
        irop_set_ldouble_kind(&src_op, phi_copies[p].ldbl);
        src_op.is_unsigned = phi_copies[p].is_unsigned;
        src_op.is_complex = phi_copies[p].is_complex;
        ssa_edit_append(ctx, TCCIR_OP_ASSIGN, dst_op, src_op, IROP_NONE);
        stage_vr[p] = tvr;
      }
    }
    for (int p = 0; p < nphis; p++) {
      int32_t cvr = ssa_edit_alloc_temp(ctx, phi_copies[p].dest_vr);
      if (phi_copies[p].btype == IROP_BTYPE_INT64)
        tcc_ir_vreg_type_set_64bit(ir, cvr);
      else if (phi_copies[p].btype == IROP_BTYPE_FLOAT32 || phi_copies[p].btype == IROP_BTYPE_FLOAT64)
        tcc_ir_vreg_type_set_fp(ir, cvr, 1, phi_copies[p].btype == IROP_BTYPE_FLOAT64);
      if (phi_copies[p].is_complex)
        tcc_ir_vreg_type_set_complex(ir, cvr);
      IROperand dst_op = irop_make_vreg(cvr, phi_copies[p].btype);
      irop_set_ldouble_kind(&dst_op, phi_copies[p].ldbl);
      dst_op.is_unsigned = phi_copies[p].is_unsigned;
      dst_op.is_complex = phi_copies[p].is_complex;
      int32_t sv = stage_vr ? stage_vr[p] : phi_copies[p].latch_vr;
      IROperand src_op = irop_make_vreg(sv, phi_copies[p].btype);
      irop_set_ldouble_kind(&src_op, phi_copies[p].ldbl);
      src_op.is_unsigned = phi_copies[p].is_unsigned;
      src_op.is_complex = phi_copies[p].is_complex;
      ssa_edit_append(ctx, TCCIR_OP_ASSIGN, dst_op, src_op, IROP_NONE);
      map[TCCIR_DECODE_VREG_POSITION(phi_copies[p].dest_vr)] = cvr;
      copy_vr[p] = cvr;
    }
  }
  ssa_edit_copy_block_chain_into(ctx, h2, h_chain, h_chain_len, map, map_n);
  if (!taken_in)
    ssa_edit_invert_branch(ctx, h2);
  int redir_ok = ssa_edit_redirect(ctx, latch, header, h2);
  tcc_free(phi_copies);
  if (!redir_ok) {
    ssa_edit_abort(ctx);
    tcc_free(stage_vr);
    tcc_free(copy_vr);
    tcc_free(map);
    tcc_free(h_defs);
    return 0;
  }
  ssa_edit_commit(ctx);

  /* Place latch (+ H2 behind it) after the body block feeding latch so the
   * loop lays out as guard (H) -> body (B) -> latch (L) -> test (H2) -> exit. */
  if (ctx->ssa->block_after && latch < ctx->ssa->block_after_len) {
    int last_body = -1;
    const IRBasicBlock *lb = &ctx->cfg->blocks[latch];
    for (int pi = 0; pi < lb->num_preds; pi++) {
      int p = lb->preds[pi];
      if (p >= 0 && p < nb && !rot_in_hchain(p, h_chain, h_chain_len) && p != latch && in_loop[p] &&
          (p >= ctx->ssa->block_after_len || ctx->ssa->block_after[p] != latch) &&
          p > last_body)
        last_body = p;
    }
    if (last_body < 0) {
      for (int b = 0; b < nb; b++) {
        if (!rot_in_hchain(b, h_chain, h_chain_len) && b != latch && in_loop[b] && b > last_body &&
            (b >= ctx->ssa->block_after_len || ctx->ssa->block_after[b] != latch))
          last_body = b;
      }
    }
    if (last_body >= 0)
      ctx->ssa->block_after[latch] = rot_tail_anchor(ctx->ssa, ctx->cfg->num_blocks, last_body);
  }

  /* Repair uses of values defined in H that are now also defined in H2.
   * Iterate in reverse so prepending new phis preserves H's original phi order
   * (avoiding artificial parallel-copy staging temps in shift-register loops). */
  for (int k = h_ndefs - 1; k >= 0; k--) {
    int32_t old_vr = h_defs[k];
    int pos = TCCIR_DECODE_VREG_POSITION(old_vr);
    if (pos >= 0 && pos < map_n && map[pos] >= 0 && map[pos] != old_vr) {
      int32_t pair[2] = { old_vr, map[pos] };
      ssa_edit_repair(ctx, pair, 2);
    }
  }

  /* Unwrap the temporary back-edge phi placeholders at the top of H2 back to
   * their direct latch values now that ssa_edit_repair has placed the body
   * and exit phis (cprop skips ASSIGNs feeding phis). */
  for (int pass = 0; pass < 2; pass++) {
    int32_t *arr = (pass == 0) ? copy_vr : stage_vr;
    if (!arr)
      continue;
    for (int p = 0; p < nphis; p++) {
      int32_t vr = arr[p];
      IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
      if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
        continue;
      int didx = vi->def_instr;
      IRQuadCompact *dq = &ir->compact_instructions[didx];
      if (dq->op != TCCIR_OP_ASSIGN)
        continue;
      IROperand sop = tcc_ir_op_get_src1(ir, dq);
      int32_t sv = irop_get_vreg(sop);
      if (sop.is_lval || irop_is_local(sop) || irop_is_llocal(sop) || sv < 0 ||
          TCCIR_DECODE_VREG_TYPE(sv) != TCCIR_VREG_TYPE_TEMP)
        continue;
      IRSSAVregInfo *svi = ssa_opt_vinfo(ctx, sv);
      if (svi && ssa_opt_def_total(svi) > 1)
        continue;
      ssa_opt_replace_all_uses(ctx, vr, sv);
      if (vi->use_count == 0)
        ssa_opt_nop_instr(ctx, didx);
    }
  }
  tcc_free(stage_vr);
  tcc_free(copy_vr);

  /* H's phis now have only the preheader operand(s); simplify trivial phis
   * and clean up any dead staging ASSIGNs, then refresh def-use chains so
   * NOP'd instructions do not retain stale def_instr/def_count records. */
  ssa_opt_phi_simplify(ctx);
  ssa_opt_cprop(ctx);
  ssa_opt_phi_simplify(ctx);
  ssa_opt_dce_light(ctx);
  tcc_ir_ssa_opt_rebuild(ctx);

  tcc_free(map);
  tcc_free(h_defs);
  return 1;
}

/* Pure block-placement relayout for top-tested `for` loops that rotation
 * declined: moves the increment span `(tramp_blk, body_first)` behind the last
 * body block so both trampoline JUMPs become fall-throughs. */
static int rot_relayout_one(IRSSAOptCtx *ctx, int header, int latch, const uint8_t *in_loop)
{
  IRCFG *cfg = ctx->cfg;
  IRSSAState *ssa = ctx->ssa;
  const int nb = cfg->num_blocks;

  if (header >= latch || latch >= nb)
    return 0;
  if (tcc_ir_cfg_loop_has_label_block(cfg, header, latch))
    return 0;

  const IRBasicBlock *hb = &cfg->blocks[header];
  int latch_cnt = 0;
  for (int i = 0; i < hb->num_preds; i++) {
    if (tcc_ir_cfg_dominates(cfg, header, hb->preds[i]))
      latch_cnt++;
  }
  if (latch_cnt != 1)
    return 0;

  int body_first = -1;
  int last_body = -1;
  for (int b = latch + 1; b < nb; b++) {
    if (!in_loop[b])
      continue;
    if (ssa->block_after && b < ssa->block_after_len && ssa->block_after[b] >= 0)
      continue;
    if (body_first < 0)
      body_first = b;
    last_body = b;
  }
  if (body_first < 0 || last_body < 0)
    return 0;

  /* Find the header / conjunct trampoline block `< latch` jumping into `>= body_first`. */
  int tramp_blk = -1;
  for (int b = header; b < latch; b++) {
    if (!in_loop[b])
      continue;
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int si = 0; si < bb->num_succs; si++) {
      int s = bb->succs[si];
      if (s >= body_first && s < nb && in_loop[s])
        tramp_blk = b;
    }
  }
  if (tramp_blk < header || tramp_blk + 1 >= body_first)
    return 0;

  /* Every block in `(tramp_blk, body_first)` must be part of the in-loop
   * increment region with no outside entry and not yet attached elsewhere. */
  for (int b = tramp_blk + 1; b < body_first; b++) {
    if (!in_loop[b])
      return 0;
    if (ssa->block_after && b < ssa->block_after_len && ssa->block_after[b] >= 0)
      return 0;
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int pi = 0; pi < bb->num_preds; pi++) {
      int p = bb->preds[pi];
      if (p < 0 || p >= nb || !in_loop[p] || p <= tramp_blk)
        return 0;
    }
  }

  /* Match try_relayout_loop: place the increment span immediately behind the
   * first body block ending in an unconditional JUMP into (tramp_blk, body_first),
   * so out-of-line cold call arms stay past the back-edge. */
  int anchor_body = -1;
  for (int b = body_first; b < nb; b++) {
    if (!in_loop[b])
      continue;
    if (ssa->block_after && b < ssa->block_after_len && ssa->block_after[b] >= 0)
      continue;
    int li = rot_last_non_nop(ctx->ir, &cfg->blocks[b]);
    if (li >= 0 && ctx->ir->compact_instructions[li].op == TCCIR_OP_JUMP) {
      int t = (int)tcc_ir_op_dest_imm(ctx->ir, &ctx->ir->compact_instructions[li]);
      int tb = (t >= 0 && t < cfg->num_instrs) ? cfg->instr_to_block[t] : -1;
      if (tb > tramp_blk && tb < body_first) {
        anchor_body = b;
        break;
      }
    }
  }
  if (anchor_body < 0)
    anchor_body = last_body;

  rot_ensure_block_after(ssa, nb);
  int prev = rot_tail_anchor(ssa, nb, anchor_body);
  for (int b = tramp_blk + 1; b < body_first; b++) {
    ssa->block_after[b] = prev;
    prev = rot_tail_anchor(ssa, nb, b);
  }
  /* Move any single-pred/single-succ cold call arm bypassed inside
   * [body_first, anchor_body) out of line behind the back-edge. */
  for (int b = body_first; b < anchor_body; b++) {
    if (!in_loop[b])
      continue;
    if (ssa->block_after && b < ssa->block_after_len && ssa->block_after[b] >= 0)
      continue;
    const IRBasicBlock *bb = &cfg->blocks[b];
    if (bb->num_preds != 1 || bb->num_succs != 1)
      continue;
    int p = bb->preds[0], s = bb->succs[0];
    if (p < body_first || p >= b || s <= b || s != anchor_body || !ssa->block_phis[s])
      continue;
    int has_bypass = 0;
    for (int si = 0; si < cfg->blocks[p].num_succs; si++)
      if (cfg->blocks[p].succs[si] == s)
        has_bypass = 1;
    if (!has_bypass)
      continue;
    int has_call = 0;
    for (int i = bb->start_idx; i < bb->end_idx; i++) {
      int op = ctx->ir->compact_instructions[i].op;
      if (op == TCCIR_OP_FUNCCALLVAL || op == TCCIR_OP_FUNCCALLVOID) {
        has_call = 1;
        break;
      }
    }
    if (has_call) {
      ssa->block_after[b] = prev;
      prev = rot_tail_anchor(ssa, nb, b);
    }
  }
  return 1;
}

/* In `void` functions whose loop exits jump straight to `next_instruction_index`
 * (the implicit epilogue), materialize a trailing RETURNVOID block so the exit
 * edge has a real CFG successor block for rotation and branch inversion. */
static void rot_materialize_epilogue_void(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const int n = ir->next_instruction_index;
  if (n <= 0)
    return;
  int need_epilogue = 0;
  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_RETURNVALUE)
      return;
    if (q->op == TCCIR_OP_JUMPIF && (int)tcc_ir_op_dest_imm(ir, q) == n)
      need_epilogue = 1;
  }
  if (!need_epilogue)
    return;
  if (!cfg->dom_tin)
    tcc_ir_cfg_compute_dominators(cfg);
  int loop_hdr_exits_to_n = 0;
  for (int b = 0; b < cfg->num_blocks && !loop_hdr_exits_to_n; b++) {
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int si = 0; si < bb->num_succs; si++) {
      int h = bb->succs[si];
      if (h < 0 || h >= cfg->num_blocks || h == b || !tcc_ir_cfg_dominates(cfg, h, b))
        continue;
      int hl = rot_last_non_nop(ir, &cfg->blocks[h]);
      if (hl >= 0 && ir->compact_instructions[hl].op == TCCIR_OP_JUMPIF &&
          (int)tcc_ir_op_dest_imm(ir, &ir->compact_instructions[hl]) == n) {
        loop_hdr_exits_to_n = 1;
        break;
      }
    }
  }
  if (!loop_hdr_exits_to_n)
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
  /* insert_instr_at shifted jumps targeting >= n to n + 1; point them at n. */
  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if ((q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF) &&
        (int)tcc_ir_op_dest_imm(ir, q) > n)
      tcc_ir_op_set_dest(ir, q, irop_make_imm32(-1, n, IROP_BTYPE_INT32));
  }
  for (int t = 0; t < ir->num_switch_tables; t++) {
    TCCIRSwitchTable *tbl = &ir->switch_tables[t];
    if (tbl->default_target > n) tbl->default_target = n;
    for (int j = 0; j < tbl->num_entries; j++)
      if (tbl->targets[j] > n) tbl->targets[j] = n;
  }
  IRCFG *new_cfg = tcc_ir_cfg_build_keep(ir, keep, nb + 1);
  tcc_ir_cfg_compute_dominators(new_cfg);
  if (new_cfg->num_blocks == nb + 1) {
    ctx->ssa->block_phis = tcc_realloc(ctx->ssa->block_phis, sizeof(IRPhiNode *) * (size_t)new_cfg->num_blocks);
    ctx->ssa->block_phis[nb] = NULL;
    if (ctx->ssa->block_after) {
      int old_len = ctx->ssa->block_after_len;
      if (new_cfg->num_blocks > old_len) {
        ctx->ssa->block_after = tcc_realloc(ctx->ssa->block_after, sizeof(int) * (size_t)new_cfg->num_blocks);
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

/* Expose loop-invariant dereference operands of header CMP/TEST_ZERO tests in
 * read-only loops (`while (i < c->len)`) as explicit LOADs inside H so H2 can
 * reuse the value loaded once by the zero-trip guard. */
static void rot_expose_readonly_header_cmp_loads(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  for (int guard = 0; guard < 8; guard++) {
    IRCFG *cfg = ctx->cfg;
    const int nb = cfg->num_blocks;
    if (!cfg->dom_tin)
      tcc_ir_cfg_compute_dominators(cfg);
    uint8_t *in_loop = tcc_malloc(nb);
    int exposed = 0;

    for (int b = 0; b < nb && !exposed; b++) {
      const IRBasicBlock *bb = &cfg->blocks[b];
      for (int si = 0; si < bb->num_succs && !exposed; si++) {
        int h = bb->succs[si];
        if (h < 0 || h >= nb || h == b || !tcc_ir_cfg_dominates(cfg, h, b))
          continue;
        int hl = rot_last_non_nop(ir, &cfg->blocks[h]);
        if (hl < 0 || ir->compact_instructions[hl].op != TCCIR_OP_JUMPIF)
          continue;
        int ci = -1;
        for (int i = hl - 1; i >= cfg->blocks[h].start_idx; i--) {
          int op = ir->compact_instructions[i].op;
          if (op == TCCIR_OP_NOP)
            continue;
          if (op == TCCIR_OP_CMP || op == TCCIR_OP_TEST_ZERO)
            ci = i;
          break;
        }
        if (ci < 0)
          continue;
        IRQuadCompact *cq = &ir->compact_instructions[ci];
        int n_sides = (cq->op == TCCIR_OP_CMP) ? 2 : 1;
        int pick_side = -1;
        rot_collect_loop(ir, cfg, h, b, in_loop);
        if (rot_loop_writes_mem(ir, cfg, in_loop))
          continue;
        for (int side = 0; side < n_sides; side++) {
          IROperand op = side ? tcc_ir_op_get_src2(ir, cq) : tcc_ir_op_get_src1(ir, cq);
          if (!rot_lval_is_indirect(op) || irop_is_local(op) || irop_is_llocal(op) ||
              op.is_complex || irop_is_ldouble(op) ||
              (op.btype != IROP_BTYPE_INT8 && op.btype != IROP_BTYPE_INT16 && op.btype != IROP_BTYPE_INT32) ||
              tcc_ir_access_is_volatile(ir, op) || tcc_ir_operand_names_volatile_var(ir, op))
            continue;
          IROperand base_op = op;
          base_op.is_lval = 0;
          int base_inv = rot_op_loop_invariant(ctx, in_loop, 0, NULL, 0, base_op);
          if (!base_inv && irop_has_vreg(base_op)) {
            int32_t avr = irop_get_vreg(base_op);
            IRSSAVregInfo *avi = ssa_opt_vinfo(ctx, avr);
            if (avi && ssa_opt_def_total(avi) == 1 && avi->def_instr >= cfg->blocks[h].start_idx &&
                avi->def_instr < ci) {
              IRQuadCompact *aq = &ir->compact_instructions[avi->def_instr];
              if (rot_is_pure_invariant_op(aq->op) &&
                  (!irop_config[aq->op].has_src1 ||
                   rot_op_loop_invariant(ctx, in_loop, 0, NULL, 0, tcc_ir_op_get_src1(ir, aq))) &&
                  (!irop_config[aq->op].has_src2 ||
                   rot_op_loop_invariant(ctx, in_loop, 0, NULL, 0, tcc_ir_op_get_src2(ir, aq))))
                base_inv = 1;
            }
          }
          if (base_inv) {
            pick_side = side;
            break;
          }
        }
        if (pick_side < 0)
          continue;

        IROperand src = pick_side ? tcc_ir_op_get_src2(ir, cq) : tcc_ir_op_get_src1(ir, cq);
        int next_pos = TCCIR_DECODE_VREG_TYPE(ctx->ssa->next_ssa_vreg) == TCCIR_VREG_TYPE_TEMP
                           ? TCCIR_DECODE_VREG_POSITION(ctx->ssa->next_ssa_vreg)
                           : ctx->ssa->next_ssa_vreg;
        if (ir->next_temporary_variable < next_pos)
          ir->next_temporary_variable = next_pos;
        int32_t lvr = ir->temporary_variables_live_intervals
                          ? tcc_ir_vreg_alloc_temp(ir)
                          : TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable++);
        ctx->ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
        IROperand val = irop_make_vreg(lvr, IROP_BTYPE_INT32);
        val.is_unsigned = src.is_unsigned;
        int line = cq->line_num;

        if (insert_instr_at(ir, ci, TCCIR_OP_LOAD, val, src, IROP_NONE) >= 0) {
          tcc_ir_keep_label_ahead(ir, ci);
          ir->compact_instructions[ci].line_num = line;
          if (pick_side)
            tcc_ir_op_set_src2(ir, &ir->compact_instructions[ci + 1], val);
          else
            tcc_ir_op_set_src1(ir, &ir->compact_instructions[ci + 1], val);
          tcc_ir_cfg_note_insert_in_block(cfg, ci, h);
          tcc_ir_ssa_opt_rebuild(ctx);
          exposed = 1;
        }
      }
    }
    tcc_free(in_loop);
    if (!exposed)
      break;
  }
}

int ssa_opt_rotate(IRSSAOptCtx *ctx)
{
  if (!ctx || !ctx->ir || !ctx->cfg || !ctx->ssa)
    return 0;
  TCCIRState *ir = ctx->ir;
  if (ir->func_has_asm_goto || ctx->cfg->label_block)
    return 0;
  ssa_opt_refresh_cfg(ctx);
  if (!ssa_opt_cfg_has_loop(ctx->cfg))
    return 0;

  rot_materialize_epilogue_void(ctx);
  rot_expose_readonly_header_cmp_loads(ctx);

  int total_rot = 0;
  int total_rel = 0;
  int orig_nb = ctx->cfg->num_blocks;
  uint8_t *done_hdr = tcc_mallocz(orig_nb);

  for (int round = 0; round < SSA_ROTATE_MAX_ROUNDS; round++) {
    IRCFG *cfg = ctx->cfg;
    const int nb = cfg->num_blocks;
    if (!cfg->dom_tin)
      tcc_ir_cfg_compute_dominators(cfg);

    uint8_t *in_loop = tcc_malloc(nb);
    int cand_cap = nb < 8 ? 8 : nb;
    RotCand *cands = tcc_malloc(sizeof(RotCand) * cand_cap);
    int ncands = 0;

    for (int b = 0; b < orig_nb && b < nb; b++) {
      const IRBasicBlock *bb = &cfg->blocks[b];
      for (int si = 0; si < bb->num_succs; si++) {
        int h = bb->succs[si];
        if (h < 0 || h >= orig_nb || h == b || done_hdr[h])
          continue;
        if (!tcc_ir_cfg_dominates(cfg, h, b))
          continue;
        int bins = rot_collect_loop(ir, cfg, h, b, in_loop);
        if (bins <= SSA_ROTATE_MAX_BODY_INS) {
          if (ncands >= cand_cap) {
            cand_cap *= 2;
            cands = tcc_realloc(cands, sizeof(RotCand) * cand_cap);
          }
          cands[ncands].header = h;
          cands[ncands].latch = b;
          cands[ncands].body_ins = bins;
          cands[ncands].depth = 0;
          ncands++;
        }
      }
    }

    int rotated = 0;
    if (ncands > 0) {
      if (ncands > 1) {
        for (int j = 0; j < ncands; j++) {
          rot_collect_loop(ir, cfg, cands[j].header, cands[j].latch, in_loop);
          for (int i = 0; i < ncands; i++) {
            if (i != j && cands[i].header != cands[j].header && in_loop[cands[i].header])
              cands[i].depth++;
          }
        }
        tcc_qsort(cands, ncands, sizeof(RotCand), rot_cand_cmp);
      }
      for (int i = 0; i < ncands; i++) {
        rot_collect_loop(ir, ctx->cfg, cands[i].header, cands[i].latch, in_loop);
        if (rot_try_one(ctx, cands[i].header, cands[i].latch, in_loop)) {
          done_hdr[cands[i].header] = 1;
          rotated = 1;
          total_rot++;
          break; /* CFG changed: re-collect next round */
        }
      }
    }

    tcc_free(cands);
    tcc_free(in_loop);
    if (!rotated)
      break;
  }

  /* Relayout any remaining top-tested `for` loops that rotation declined. */
  {
    IRCFG *cfg = ctx->cfg;
    const int nb = cfg->num_blocks;
    if (!cfg->dom_tin)
      tcc_ir_cfg_compute_dominators(cfg);
    uint8_t *in_loop = tcc_malloc(nb);
    int cand_cap = nb < 8 ? 8 : nb;
    RotCand *cands = tcc_malloc(sizeof(RotCand) * cand_cap);
    int ncands = 0;
    for (int b = 0; b < orig_nb && b < nb; b++) {
      const IRBasicBlock *bb = &cfg->blocks[b];
      for (int si = 0; si < bb->num_succs; si++) {
        int h = bb->succs[si];
        if (h < 0 || h >= orig_nb || h >= b || done_hdr[h])
          continue;
        if (!tcc_ir_cfg_dominates(cfg, h, b))
          continue;
        if (ncands >= cand_cap) {
          cand_cap *= 2;
          cands = tcc_realloc(cands, sizeof(RotCand) * cand_cap);
        }
        cands[ncands].header = h;
        cands[ncands].latch = b;
        cands[ncands].body_ins = 0;
        cands[ncands].depth = 0;
        ncands++;
      }
    }
    if (ncands > 1) {
      for (int j = 0; j < ncands; j++) {
        rot_collect_loop(ir, cfg, cands[j].header, cands[j].latch, in_loop);
        for (int i = 0; i < ncands; i++) {
          if (i != j && cands[i].header != cands[j].header && in_loop[cands[i].header])
            cands[i].depth++;
        }
      }
      tcc_qsort(cands, ncands, sizeof(RotCand), rot_cand_cmp);
    }
    for (int i = 0; i < ncands; i++) {
      if (done_hdr[cands[i].header])
        continue;
      rot_collect_loop(ir, cfg, cands[i].header, cands[i].latch, in_loop);
      if (rot_relayout_one(ctx, cands[i].header, cands[i].latch, in_loop)) {
        done_hdr[cands[i].header] = 1;
        total_rel++;
      }
    }
    tcc_free(cands);
    tcc_free(in_loop);
  }

  tcc_free(done_hdr);
  if (total_rot > 0) {
    /* Fold constant zero-trip guards and now-trivial exit phis exposed by
     * dropping the back-edge from H. */
    for (int iter = 0; iter < 3; iter++) {
      int ch = ssa_opt_cprop(ctx);
      ch += ssa_opt_fold(ctx);
      ch += ssa_opt_gvn(ctx);
      ch += ssa_opt_const_prop_tmp(ctx);
      ch += ssa_opt_branch(ctx);
      ch += ssa_opt_phi_simplify(ctx);
      ch += ssa_opt_dce_light(ctx);
      if (!ch)
        break;
    }
  }
  return total_rot + total_rel;
}
