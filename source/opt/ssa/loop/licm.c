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
#include "opt_range.h"
#include "opt_utils.h"
#include "ssa_opt.h"
#include <string.h>

#define SSA_LICM_MAX_ROUNDS 8

typedef struct SsaLicmVregSet
{
  uint8_t *bits;
  int stride;
} SsaLicmVregSet;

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
  if (irop_config[q->op].has_dest) {
    IROperand d = tcc_ir_op_get_dest(ir, q);
    if (irop_dest_defines_vreg(d)) {
      int32_t vr = irop_get_vreg(d);
      if (vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_VAR &&
          slicm_is_addr_taken(ir, addr_taken, vr))
        return 1;
    }
  }
  return 0;
}

static int slicm_is_plain_reg(IROperand o)
{
  return irop_get_tag(o) == IROP_TAG_VREG && irop_get_vreg(o) >= 0 && !o.is_lval && !irop_is_local(o) &&
         !irop_is_llocal(o) && !irop_is_sym(o) && !o.is_complex;
}

/* Fault-free, side-effect-free register computations. */
static int slicm_q_is_speculatable_compute(TCCIRState *ir, IRQuadCompact *q)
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
#ifdef TCC_TARGET_X86_64
  case TCCIR_OP_ZEXT:
    return 1;
#endif
  case TCCIR_OP_LOAD:
    return slicm_is_plain_reg(tcc_ir_op_get_dest(ir, q)) &&
           slicm_is_plain_reg(tcc_ir_op_get_src1(ir, q));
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

/* True if instruction `before_idx` in block `cb` is preceded in `cb` by a call,
 * inline asm, non-local jump, or trap that might prevent execution from
 * reaching `before_idx` once `cb` is entered. */
static int slicm_has_may_not_return_before(TCCIRState *ir, IRCFG *cfg, int cb, int before_idx)
{
  for (int i = cfg->blocks[cb].start_idx; i < before_idx; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    if (ir_op_has(q->op, IR_HZ_CALL | IR_HZ_ASM | IR_HZ_NONLOCAL | IR_HZ_TRAP))
      return 1;
  }
  return 0;
}

typedef struct SsaNaturalLoop
{
  int header;
  int nblocks;
  int *blocks;       /* loop blocks in dominator-tree pre-order from header */
  uint8_t *in_loop;  /* [cfg->num_blocks] membership mask */
} SsaNaturalLoop;

/* Populate `out_blocks` with the loop's blocks in dominator-tree pre-order
 * starting from `header`, so every SSA producer block precedes all its
 * dominated consumer blocks regardless of block numbering / shuffle. */
static int slicm_collect_dom_order(IRCFG *cfg, int header, const uint8_t *in_loop, int *out_blocks, int *stack)
{
  int n = 0, sp = 0;
  stack[sp++] = header;
  while (sp > 0) {
    int b = stack[--sp];
    if (!in_loop[b])
      continue;
    out_blocks[n++] = b;
    /* Push dom_children in reverse so lower-indexed children come out first. */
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

  /* Sort innermost-first (smaller nblocks first). */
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
  /* Check for VLA stack adjustments inside the loop. */
  for (int lb = 0; lb < lp->nblocks; lb++) {
    const IRBasicBlock *bb = &cfg->blocks[lp->blocks[lb]];
    for (int ii = bb->start_idx; ii < bb->end_idx; ii++) {
      TccIrOp op = ir->compact_instructions[ii].op;
      if (op == TCCIR_OP_VLA_ALLOC || op == TCCIR_OP_VLA_SP_SAVE || op == TCCIR_OP_VLA_SP_RESTORE)
        return 1;
    }
  }
  /* Check for asm goto outside the loop jumping into the loop. */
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

static int slicm_operand_is_invariant(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                      const SsaLicmVregSet *addr_taken,
                                      const uint16_t *def_totals, int may_clobber,
                                      const uint8_t *is_inv, IROperand op)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  int tag = irop_get_tag(op);

  if (op.is_lval || irop_op_is_lval(op)) {
    /* Unpromoted non-addrtaken, non-volatile VAR read in place. */
    int32_t vr = irop_get_vreg(op);
    if (vr >= 0 && irop_is_local(op) && !irop_is_llocal(op) &&
        TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_VAR &&
        !irop_access_is_volatile(op) && !slicm_is_volatile_vreg(ir, vr) &&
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
    return 1; /* non-lval stack address (`Addr[StackLoc]`, `&var`) */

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
      return 1; /* `&var` */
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

/* Compute per-block `runs_every_trip[b]`: 1 iff block `b` in `lp` dominates
 * every latch and every exiting block of `lp`, and no inner sub-cycle can be
 * entered before reaching `b`. */
static void slicm_compute_must_run_blocks(IRCFG *cfg, const SsaNaturalLoop *lp, uint8_t *runs_every_trip)
{
  const int nb = cfg->num_blocks;
  uint8_t *must_pass = tcc_mallocz((size_t)nb);
  int nmust = 0;

  /* Every latch of header. */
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

  /* Every exiting block, and every inner-cycle header (if an inner cycle exists,
   * a block executes before it can spin only if it dominates that inner header). */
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
        if (!must_pass[sb]) {
          must_pass[sb] = 1;
          nmust++;
        }
      }
    }
  }

  for (int lb = 0; nmust > 0 && lb < lp->nblocks; lb++) {
    int cb = lp->blocks[lb];
    int ok = 1;
    for (int m = 0; m < nb && ok; m++) {
      if (!must_pass[m])
        continue;
      /* For an inner sub-cycle header `m != lp->header`, require strict
       * dominance (`cb != m`) so `cb` runs before entering the inner loop. */
      if (!tcc_ir_cfg_dominates(cfg, cb, m))
        ok = 0;
    }
    runs_every_trip[cb] = (uint8_t)ok;
  }

  tcc_free(must_pass);
}

static int slicm_find_loop_candidates(IRSSAOptCtx *ctx, const SsaNaturalLoop *lp,
                                      const SsaLicmVregSet *addr_taken,
                                      const uint16_t *def_totals,
                                      uint8_t *is_inv, int *cand_out)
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
  slicm_compute_must_run_blocks(cfg, lp, runs_every_trip);

  /* Because lp->blocks[] is in dominator-tree pre-order and instructions within
   * a block are in execution order, a single forward pass sees every SSA
   * producer before all its consumers! */
  int ncand = 0;
  for (int lb = 0; lb < lp->nblocks; lb++) {
    int bi = lp->blocks[lb];
    const IRBasicBlock *bb = &cfg->blocks[bi];
    for (int ii = bb->start_idx; ii < bb->end_idx; ii++) {
      IRQuadCompact *q = &ir->compact_instructions[ii];
      if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest)
        continue;

      int is_spec = slicm_q_is_speculatable_compute(ir, q);
      int is_div = !is_spec && slicm_op_is_trapping_div(q->op);
      if (!is_spec && !is_div)
        continue;
      if (is_div && !slicm_div_cannot_trap(ir, q)) {
        if (!runs_every_trip[bi] || slicm_has_may_not_return_before(ir, cfg, bi, ii))
          continue;
      }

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
      } else if (dt == TCCIR_VREG_TYPE_VAR) {
        int dk = slicm_vset_key(dvr, addr_taken->stride);
        if (dk < 0 || def_totals[dk] != 1 ||
            slicm_is_volatile_vreg(ir, dvr) ||
            slicm_is_addr_taken(ir, addr_taken, dvr))
          continue;
      } else {
        continue;
      }

      int n_sides = tcc_ir_op_is_mac(q->op) ? 3 : 2;
      int all_inv = 1;
      for (int s = 0; s < n_sides && all_inv; s++) {
        if (s == 0 && !irop_config[q->op].has_src1)
          continue;
        if (s == 1 && !irop_config[q->op].has_src2)
          continue;
        IROperand sop = (s == 2) ? tcc_ir_op_get_accum(ir, q) : tcc_ir_op_get_src1_or_2(ir, q, s != 0);
        if (!slicm_operand_is_invariant(ctx, lp, addr_taken, def_totals, may_clobber, is_inv, sop))
          all_inv = 0;
      }
      if (!all_inv)
        continue;

      is_inv[ii] = 1;
      cand_out[ncand++] = ii;
    }
  }

  tcc_free(runs_every_trip);
  return ncand;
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

  for (int round = 0; round < SSA_LICM_MAX_ROUNDS; round++) {
    SsaNaturalLoop *loops = NULL;
    int nl = slicm_discover_loops(ctx->cfg, &loops);
    if (nl <= 0)
      break;

    SsaLicmVregSet addr_taken = {0};
    uint16_t *def_totals = NULL;
    slicm_build_vreg_facts(ir, &addr_taken, &def_totals);

    const int n_ins = ir->next_instruction_index;
    const int nb = ctx->cfg->num_blocks;
    uint8_t *is_inv = tcc_mallocz((size_t)(n_ins > 0 ? n_ins : 1));
    int *cand = tcc_malloc(sizeof(int) * (size_t)(n_ins > 0 ? n_ins : 1));
    uint8_t *blk_busy = tcc_mallocz((size_t)nb);

    int round_hoisted = 0;
    int edit_open = 0;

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

      int ncand = slicm_find_loop_candidates(ctx, lp, &addr_taken, def_totals, is_inv, cand);
      if (ncand <= 0)
        continue;

      if (!edit_open) {
        ssa_edit_begin(ctx);
        edit_open = 1;
      }

      int actual_hdr = lp->header;
      int open_ph = ssa_edit_open_preheader(ctx, lp->header, &actual_hdr, cand, ncand);
      if (open_ph < 0) {
        for (int k = 0; k < ncand; k++)
          is_inv[cand[k]] = 0;
        continue;
      }

      for (int k = 0; k < ncand; k++) {
        ssa_edit_move_instr(ctx, cand[k]);
        is_inv[cand[k]] = 0;
      }
      ssa_edit_jump(ctx, actual_hdr);
      round_hoisted += ncand;

      for (int lb = 0; lb < lp->nblocks; lb++)
        blk_busy[lp->blocks[lb]] = 1;
      for (int pi = 0; pi < hb->num_preds; pi++) {
        int p = hb->preds[pi];
        if (p >= 0 && p < nb)
          blk_busy[p] = 1;
      }
    }

    if (edit_open) {
      if (round_hoisted > 0)
        ssa_edit_commit(ctx);
      else
        ssa_edit_abort(ctx);
    }

    tcc_free(blk_busy);
    tcc_free(cand);
    tcc_free(is_inv);
    tcc_free(def_totals);
    tcc_free(addr_taken.bits);
    slicm_free_loops(loops, nl);

    if (round_hoisted == 0)
      break;
    total_hoisted += round_hoisted;
  }

  return total_hoisted;
}
