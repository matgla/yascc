/*
 *  TCC IR - SSA identical-block loop re-rolling
 *
 *  Collapses intra-block runs of N >= 4 structurally identical instruction
 *  sequences (period 3..32, per-iteration internal SSA TEMPs renamed
 *  injectively) into a single-body bottom-tested counted loop via cfg_edit.c.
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

#define USING_GLOBALS
#include "ir.h"
#include "ssa_opt.h"
#include "opt_utils.h"

#define REROLL_MIN_PERIOD  3
#define REROLL_MAX_PERIOD  32
#define REROLL_MIN_REPEATS 4
#define REROLL_MAX_ROUNDS  8

typedef struct VregRenameMap {
  int *src;
  int *dst;
  int  count;
  int  cap;
} VregRenameMap;

typedef struct VregSet {
  int *v;
  int  count;
  int  cap;
} VregSet;

static void vrmap_init(VregRenameMap *m)
{
  m->cap = 32;
  m->src = tcc_malloc((size_t)m->cap * sizeof(int));
  m->dst = tcc_malloc((size_t)m->cap * sizeof(int));
  m->count = 0;
}

static void vrmap_free(VregRenameMap *m)
{
  tcc_free(m->src);
  tcc_free(m->dst);
}

static void vrmap_reset(VregRenameMap *m)
{
  m->count = 0;
}

static int vrmap_bind(VregRenameMap *m, int src, int dst)
{
  for (int i = 0; i < m->count; i++) {
    if (m->src[i] == src)
      return m->dst[i] == dst;
    if (m->dst[i] == dst)
      return 0;
  }
  if (m->count == m->cap) {
    m->cap *= 2;
    m->src = tcc_realloc(m->src, (size_t)m->cap * sizeof(int));
    m->dst = tcc_realloc(m->dst, (size_t)m->cap * sizeof(int));
  }
  m->src[m->count] = src;
  m->dst[m->count] = dst;
  m->count++;
  return 1;
}

static void vrset_init(VregSet *s)
{
  s->cap = 16;
  s->count = 0;
  s->v = tcc_malloc((size_t)s->cap * sizeof(int));
}

static void vrset_free(VregSet *s)
{
  tcc_free(s->v);
}

static void vrset_reset(VregSet *s)
{
  s->count = 0;
}

static int vrset_contains(const VregSet *s, int v)
{
  for (int i = 0; i < s->count; i++)
    if (s->v[i] == v)
      return 1;
  return 0;
}

static void vrset_add(VregSet *s, int v)
{
  if (vrset_contains(s, v))
    return;
  if (s->count == s->cap) {
    s->cap *= 2;
    s->v = tcc_realloc(s->v, (size_t)s->cap * sizeof(int));
  }
  s->v[s->count++] = v;
}

static int reroll_op_unsafe(TccIrOp op)
{
  if (op == TCCIR_OP_NOP || op == TCCIR_OP_RETURN_ADDRESS)
    return 1;
  return ir_op_has(op, IR_HZ_FROM_OP & ~(IR_HZ_CALL | IR_HZ_CALL_PARAM | IR_HZ_MEM_READ |
                                         IR_HZ_MEM_WRITE | IR_HZ_UPDATES_SRC |
                                         IR_HZ_FLAGS_SET | IR_HZ_FLAGS_READ | IR_HZ_HINT));
}

static int reroll_is_def(TCCIRState *ir, const IRQuadCompact *q, int32_t *out_vr)
{
  if (!irop_config[q->op].has_dest)
    return 0;
  if (q->op == TCCIR_OP_STORE_INDEXED || q->op == TCCIR_OP_STORE_POSTINC ||
      q->op == TCCIR_OP_FUNCPARAMVAL || q->op == TCCIR_OP_FUNCPARAMVOID)
    return 0;
  IROperand d = tcc_ir_op_get_dest(ir, (IRQuadCompact *)q);
  if (!irop_dest_defines_vreg(d))
    return 0;
  int32_t vr = irop_get_vreg(d);
  if (vr < 0)
    return 0;
  *out_vr = vr;
  return 1;
}

static int call_meta_src2_equiv(TccIrOp op, IROperand a, IROperand b)
{
  if (op != TCCIR_OP_FUNCPARAMVAL && op != TCCIR_OP_FUNCPARAMVOID &&
      op != TCCIR_OP_FUNCCALLVAL && op != TCCIR_OP_FUNCCALLVOID)
    return -1;
  if (irop_get_tag(a) != IROP_TAG_IMM32 || irop_get_tag(b) != IROP_TAG_IMM32)
    return -1;
  return (a.u.imm32 & 0xFFFF) == (b.u.imm32 & 0xFFFF);
}

static int operand_equiv(TCCIRState *ir, IROperand a, IROperand b,
                         VregRenameMap *map, const VregSet *internal_defs)
{
  if (irop_is_none(a) != irop_is_none(b))
    return 0;
  if (irop_is_none(a))
    return 1;

  int tag_a = irop_get_tag(a);
  int tag_b = irop_get_tag(b);
  int va_is_vlike = (tag_a == IROP_TAG_VREG || tag_a == IROP_TAG_STACKOFF);
  int vb_is_vlike = (tag_b == IROP_TAG_VREG || tag_b == IROP_TAG_STACKOFF);
  if (va_is_vlike && vb_is_vlike) {
    if (a.btype != b.btype || a.is_unsigned != b.is_unsigned ||
        a.is_lval != b.is_lval || a.is_complex != b.is_complex ||
        irop_ldouble_kind(a) != irop_ldouble_kind(b) ||
        irop_is_local(a) != irop_is_local(b) ||
        irop_is_llocal(a) != irop_is_llocal(b) ||
        irop_is_const(a) != irop_is_const(b) ||
        a.is_param != b.is_param || a.vreg_type != b.vreg_type)
      return 0;
    int vra = irop_get_vreg(a);
    int vrb = irop_get_vreg(b);
    if (vra < 0 && vrb < 0) {
      if (tag_a == IROP_TAG_STACKOFF && tag_b == IROP_TAG_STACKOFF)
        return a.u.imm32 == b.u.imm32;
      return 1;
    }
    if (vra < 0 || vrb < 0)
      return 0;
    if (internal_defs && !vrset_contains(internal_defs, vra))
      return vra == vrb;
    return vrmap_bind(map, vra, vrb);
  }

  if (tag_a != tag_b || a.is_lval != b.is_lval ||
      irop_is_llocal(a) != irop_is_llocal(b) ||
      irop_is_local(a) != irop_is_local(b) ||
      irop_is_const(a) != irop_is_const(b) ||
      a.btype != b.btype || a.vreg_type != b.vreg_type ||
      a.is_unsigned != b.is_unsigned || a.is_complex != b.is_complex ||
      irop_ldouble_kind(a) != irop_ldouble_kind(b) ||
      irop_is_sym(a) != irop_is_sym(b) || a.is_param != b.is_param)
    return 0;

  switch (tag_a) {
  case IROP_TAG_IMM32:
    return a.u.imm32 == b.u.imm32;
  case IROP_TAG_F32:
    return a.u.f32_bits == b.u.f32_bits;
  case IROP_TAG_I64:
  case IROP_TAG_F64:
    return irop_get_imm64_ex(ir, a) == irop_get_imm64_ex(ir, b);
  case IROP_TAG_SYMREF: {
    IRPoolSymref *ra = irop_get_symref_ex(ir, a);
    IRPoolSymref *rb = irop_get_symref_ex(ir, b);
    if (!ra || !rb)
      return ra == rb;
    return ra->sym == rb->sym && ra->addend == rb->addend && ra->flags == rb->flags;
  }
  }
  return 0;
}

static int extra_operand_equiv(TCCIRState *ir, const IRQuadCompact *qa, const IRQuadCompact *qb,
                               VregRenameMap *map, const VregSet *internal_defs)
{
  TccIrOp op = qa->op;
  if (op != TCCIR_OP_LOAD_INDEXED && op != TCCIR_OP_STORE_INDEXED &&
      op != TCCIR_OP_MLA && op != TCCIR_OP_SELECT)
    return 1;
  return operand_equiv(ir, tcc_ir_op_get_scale(ir, qa), tcc_ir_op_get_scale(ir, qb),
                       map, internal_defs);
}

static int block_matches_live(TCCIRState *ir, const int *live, int pos, int P, int k,
                              VregRenameMap *map, const VregSet *internal_defs)
{
  vrmap_reset(map);
  for (int i = 0; i < P; i++) {
    IRQuadCompact *qa = &ir->compact_instructions[live[pos + i]];
    IRQuadCompact *qb = &ir->compact_instructions[live[pos + k * P + i]];
    if (qa->op != qb->op)
      return 0;
    if (tcc_ir_barrel_shift_at(ir, qa) != tcc_ir_barrel_shift_at(ir, qb))
      return 0;
    if (irop_config[qa->op].has_dest &&
        !operand_equiv(ir, tcc_ir_op_get_dest(ir, qa), tcc_ir_op_get_dest(ir, qb), map, internal_defs))
      return 0;
    if (irop_config[qa->op].has_src1 &&
        !operand_equiv(ir, tcc_ir_op_get_src1(ir, qa), tcc_ir_op_get_src1(ir, qb), map, internal_defs))
      return 0;
    if (irop_config[qa->op].has_src2) {
      IROperand sa2 = tcc_ir_op_get_src2(ir, qa);
      IROperand sb2 = tcc_ir_op_get_src2(ir, qb);
      int cm = call_meta_src2_equiv(qa->op, sa2, sb2);
      if (cm == 0)
        return 0;
      if (cm < 0 && !operand_equiv(ir, sa2, sb2, map, internal_defs))
        return 0;
    }
    if (!extra_operand_equiv(ir, qa, qb, map, internal_defs))
      return 0;
  }
  return 1;
}

static void collect_body_defs_live(TCCIRState *ir, const int *live, int pos, int P, VregSet *defs)
{
  vrset_reset(defs);
  for (int i = 0; i < P; i++) {
    int32_t vr = -1;
    if (reroll_is_def(ir, &ir->compact_instructions[live[pos + i]], &vr))
      vrset_add(defs, vr);
  }
}

static void body_safe_periods_live(TCCIRState *ir, const int *live, int pos, int max_P, uint8_t *safe)
{
  int open_ids[REROLL_MAX_PERIOD];
  int n_open = 0;
  memset(safe, 0, (size_t)(max_P + 1));
  for (int i = 0; i < max_P; i++) {
    IRQuadCompact *q = &ir->compact_instructions[live[pos + i]];
    if (reroll_op_unsafe(q->op))
      return;
    if (q->op == TCCIR_OP_FUNCPARAMVAL || q->op == TCCIR_OP_FUNCPARAMVOID) {
      IROperand s2 = tcc_ir_op_get_src2(ir, q);
      if (irop_get_tag(s2) != IROP_TAG_IMM32)
        return;
      int cid = TCCIR_DECODE_CALL_ID((uint32_t)s2.u.imm32);
      int found = 0;
      for (int j = 0; j < n_open; j++)
        if (open_ids[j] == cid) { found = 1; break; }
      if (!found)
        open_ids[n_open++] = cid;
    } else if (q->op == TCCIR_OP_FUNCCALLVAL || q->op == TCCIR_OP_FUNCCALLVOID) {
      IROperand s2 = tcc_ir_op_get_src2(ir, q);
      if (!irop_is_none(s2)) {
        if (irop_get_tag(s2) != IROP_TAG_IMM32)
          return;
        if (TCCIR_DECODE_CALL_ARGC((uint32_t)s2.u.imm32) != 0) {
          int cid = TCCIR_DECODE_CALL_ID((uint32_t)s2.u.imm32);
          int idx = -1;
          for (int j = 0; j < n_open; j++)
            if (open_ids[j] == cid) { idx = j; break; }
          if (idx < 0)
            return;
          open_ids[idx] = open_ids[--n_open];
        }
      }
    }
    safe[i + 1] = n_open == 0;
  }
}

static int count_op_repeats_live(TCCIRState *ir, const int *live, int nlive, int pos, int P)
{
  int reps = 1;
  while (pos + (reps + 1) * P <= nlive) {
    int k = 0;
    while (k < P &&
           ir->compact_instructions[live[pos + k]].op ==
               ir->compact_instructions[live[pos + reps * P + k]].op)
      k++;
    if (k < P)
      break;
    reps++;
  }
  return reps;
}

static int count_repeats_live(TCCIRState *ir, const int *live, int nlive, int pos, int P,
                              VregRenameMap *map, const VregSet *internal_defs)
{
  int reps = 1;
  while (pos + (reps + 1) * P <= nlive) {
    if (!block_matches_live(ir, live, pos, P, reps, map, internal_defs))
      break;
    reps++;
  }
  return reps;
}

static int reroll_deref_operand(IROperand op)
{
  if (irop_is_none(op) || !irop_has_vreg(op))
    return 0;
  return !irop_dest_defines_vreg(op);
}

static int reroll_body_moves_only_data_live(TCCIRState *ir, const int *live, int pos, int P)
{
  int mem = 0;
  for (int i = 0; i < P; i++) {
    IRQuadCompact *q = &ir->compact_instructions[live[pos + i]];
    switch (q->op) {
    case TCCIR_OP_LOAD:
      if (irop_dest_defines_vreg(tcc_ir_op_get_src1(ir, q)))
        break;
      mem++;
      continue;
    case TCCIR_OP_STORE:
      if (irop_dest_defines_vreg(tcc_ir_op_get_dest(ir, q)))
        break;
      mem++;
      continue;
    case TCCIR_OP_LOAD_INDEXED:
    case TCCIR_OP_LOAD_POSTINC:
    case TCCIR_OP_STORE_INDEXED:
    case TCCIR_OP_STORE_POSTINC:
      mem++;
      continue;
    case TCCIR_OP_ASSIGN:
    case TCCIR_OP_ADD:
    case TCCIR_OP_SUB:
      break;
    default:
      return 0;
    }
    if (irop_config[q->op].has_src1)
      mem += reroll_deref_operand(tcc_ir_op_get_src1(ir, q));
    if (irop_config[q->op].has_src2)
      mem += reroll_deref_operand(tcc_ir_op_get_src2(ir, q));
  }
  return mem <= 2;
}

static int reroll_flags_read_after(TCCIRState *ir, int idx)
{
  for (int steps = 0; idx >= 0 && idx < ir->next_instruction_index &&
                      steps <= ir->next_instruction_index; steps++) {
    TccIrOp op = ir->compact_instructions[idx].op;
    if (op == TCCIR_OP_NOP) {
      idx++;
      continue;
    }
    if (op == TCCIR_OP_JUMPIF || op == TCCIR_OP_SETIF || op == TCCIR_OP_SELECT)
      return 1;
    if (op == TCCIR_OP_JUMP) {
      idx = (int)tcc_ir_op_dest_imm(ir, &ir->compact_instructions[idx]);
      continue;
    }
    return 0;
  }
  return 0;
}

static int reroll_run_is_safe(IRSSAOptCtx *ctx, const int *live, int nlive,
                              int pos, int P, int N, int block_end)
{
  TCCIRState *ir = ctx->ir;
  int run_lo = live[pos];
  int run_hi = live[pos + P * N - 1];
  int after_idx = (pos + P * N < nlive) ? live[pos + P * N] : block_end;

  /* The rerolled loop's latch CMP clobbers CPU flags, so a flag consumer right
   * after the run cannot rely on flags set inside the run. */
  if (reroll_flags_read_after(ir, after_idx))
    return 0;

  VregSet defs;
  vrset_init(&defs);
  collect_body_defs_live(ir, live, pos, P, &defs);

  /* Non-TEMP vregs (VAR/PARAM) defined in iteration 0 either map to themselves
   * in every iteration (an accumulator updated N times in place), or are
   * iteration-private locals (e.g. `{ int i = 1; cleanup(&i); }` in 101_cleanup)
   * that must have zero references anywhere outside [run_lo, run_hi]. */
  unsigned ht_size = 64;
  while (ht_size < (unsigned)(P * N) * 2u)
    ht_size <<= 1;
  int32_t *ht = NULL;
  int has_renamed_non_temp = 0;
#define RR_HT_ADD(val) do { \
    if (!ht) { \
      ht = tcc_malloc((size_t)ht_size * sizeof(int32_t)); \
      for (unsigned _j = 0; _j < ht_size; _j++) ht[_j] = -1; \
    } \
    unsigned _h = (((uint32_t)(val) * 2654435761u) & (ht_size - 1)); \
    while (ht[_h] >= 0 && ht[_h] != (val)) _h = (_h + 1) & (ht_size - 1); \
    ht[_h] = (val); \
    has_renamed_non_temp = 1; \
  } while (0)

  VregRenameMap map;
  vrmap_init(&map);
  int ok = 1;
  for (int k = 1; k < N && ok; k++) {
    if (!block_matches_live(ir, live, pos, P, k, &map, &defs)) {
      ok = 0;
      break;
    }
    for (int m = 0; m < map.count; m++) {
      if (TCCIR_DECODE_VREG_TYPE(map.src[m]) != TCCIR_VREG_TYPE_TEMP &&
          map.src[m] != map.dst[m]) {
        if (TCCIR_DECODE_VREG_TYPE(map.src[m]) != TCCIR_VREG_TYPE_VAR ||
            TCCIR_DECODE_VREG_TYPE(map.dst[m]) != TCCIR_VREG_TYPE_VAR) {
          ok = 0;
          break;
        }
        RR_HT_ADD(map.src[m]);
        RR_HT_ADD(map.dst[m]);
      }
    }
  }
  vrmap_free(&map);
  vrset_free(&defs);
#undef RR_HT_ADD

  if (ok && has_renamed_non_temp) {
    for (int i = 0; i < ir->next_instruction_index && ok; i++) {
      if (i >= run_lo && i <= run_hi)
        continue;
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP)
        continue;
      IROperand ops[4];
      int nops = 0;
      if (irop_config[q->op].has_dest)
        ops[nops++] = tcc_ir_op_get_dest(ir, q);
      if (irop_config[q->op].has_src1)
        ops[nops++] = tcc_ir_op_get_src1(ir, q);
      if (irop_config[q->op].has_src2)
        ops[nops++] = tcc_ir_op_get_src2(ir, q);
      if (ir_op_has(q->op, IROP_A_SLOT3))
        ops[nops++] = ir->iroperand_pool[q->operand_base + 3];
      for (int s = 0; s < nops; s++) {
        int32_t v = irop_get_vreg(ops[s]);
        if (v < 0 || TCCIR_DECODE_VREG_TYPE(v) != TCCIR_VREG_TYPE_VAR)
          continue;
        unsigned h = (((uint32_t)v * 2654435761u) & (ht_size - 1));
        while (ht[h] >= 0 && ht[h] != v)
          h = (h + 1) & (ht_size - 1);
        if (ht[h] == v) {
          ok = 0;
          break;
        }
      }
    }
  }
  tcc_free(ht);
  if (!ok)
    return 0;

  /* Every SSA TEMP defined in the run must have a single definition and no
   * uses outside [run_lo, run_hi] (checked in O(1) per TEMP via vinfo). */
  for (int k = 0; k < P * N; k++) {
    int idx = live[pos + k];
    int32_t vr = -1;
    if (!reroll_is_def(ir, &ir->compact_instructions[idx], &vr))
      continue;
    if (TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
      continue;
    IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
    if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr != idx)
      return 0;
    for (int u = 0; u < vi->use_count; u++) {
      if (vi->uses[u].kind == SSA_USE_PHI)
        return 0;
      int uidx = vi->uses[u].idx;
      if (ir->compact_instructions[uidx].op != TCCIR_OP_NOP &&
          (uidx < run_lo || uidx > run_hi))
        return 0;
    }
  }
  return 1;
}

static int block_has_4x_op_period(const TCCIRState *ir, int start_idx, int end_idx)
{
  const int span = end_idx - start_idx;
  if (span < REROLL_MIN_PERIOD * REROLL_MIN_REPEATS)
    return 0;
  uint8_t stack_ops[256];
  uint8_t *ops = (span <= 256) ? stack_ops : tcc_malloc((size_t)span);
  int nlive = 0;
  for (int i = start_idx; i < end_idx; i++) {
    int op = ir->compact_instructions[i].op;
    if (op != TCCIR_OP_NOP)
      ops[nlive++] = (uint8_t)op;
  }
  int hit = 0;
  for (int pos = 0; pos + REROLL_MIN_PERIOD * REROLL_MIN_REPEATS <= nlive && !hit; pos++) {
    int max_P = REROLL_MAX_PERIOD;
    if (pos + REROLL_MIN_REPEATS * max_P > nlive)
      max_P = (nlive - pos) / REROLL_MIN_REPEATS;
    for (int P = REROLL_MIN_PERIOD; P <= max_P; P++) {
      if (memcmp(&ops[pos], &ops[pos + P], (size_t)(REROLL_MIN_REPEATS - 1) * (size_t)P) == 0) {
        hit = 1;
        break;
      }
    }
  }
  if (ops != stack_ops)
    tcc_free(ops);
  return hit;
}

static int reroll_try_block(IRSSAOptCtx *ctx, int b, VregRenameMap *map, VregSet *defs)
{
  TCCIRState *ir = ctx->ir;
  const IRBasicBlock *bb = &ctx->cfg->blocks[b];
  int span = bb->end_idx - bb->start_idx;
  if (span < REROLL_MIN_PERIOD * REROLL_MIN_REPEATS)
    return 0;

  int *live = tcc_malloc((size_t)span * sizeof(int));
  uint8_t *ops = tcc_malloc((size_t)span);
  int nlive = 0;
  for (int i = bb->start_idx; i < bb->end_idx; i++) {
    int op = ir->compact_instructions[i].op;
    if (op != TCCIR_OP_NOP) {
      ops[nlive] = (uint8_t)op;
      live[nlive++] = i;
    }
  }
  if (nlive < REROLL_MIN_PERIOD * REROLL_MIN_REPEATS) {
    tcc_free(ops);
    tcc_free(live);
    return 0;
  }

  int found = 0;
  for (int pos = 0; pos + REROLL_MIN_PERIOD * REROLL_MIN_REPEATS <= nlive; pos++) {
    int best_P = 0, best_N = 0, best_score = 0;
    int max_P = REROLL_MAX_PERIOD;
    if (pos + REROLL_MIN_REPEATS * max_P > nlive)
      max_P = (nlive - pos) / REROLL_MIN_REPEATS;

    int any_op_period = 0;
    for (int P = REROLL_MIN_PERIOD; P <= max_P; P++) {
      if (memcmp(&ops[pos], &ops[pos + P], (size_t)(REROLL_MIN_REPEATS - 1) * (size_t)P) == 0) {
        any_op_period = 1;
        break;
      }
    }
    if (!any_op_period)
      continue;

    uint8_t safe[REROLL_MAX_PERIOD + 1];
    body_safe_periods_live(ir, live, pos, max_P, safe);
    for (int P = REROLL_MIN_PERIOD; P <= max_P; P++) {
      if (!safe[P] ||
          memcmp(&ops[pos], &ops[pos + P], (size_t)(REROLL_MIN_REPEATS - 1) * (size_t)P) != 0)
        continue;
      if (reroll_body_moves_only_data_live(ir, live, pos, P))
        continue;
      int reps_ub = count_op_repeats_live(ir, live, nlive, pos, P);
      if (reps_ub < REROLL_MIN_REPEATS || reps_ub * P <= best_score)
        continue;
      collect_body_defs_live(ir, live, pos, P, defs);
      if (!block_matches_live(ir, live, pos, P, 1, map, defs))
        continue;
      int reps = count_repeats_live(ir, live, nlive, pos, P, map, defs);
      if (reps < REROLL_MIN_REPEATS)
        continue;
      int score = reps * P;
      if (score > best_score) {
        best_score = score;
        best_P = P;
        best_N = reps;
      }
    }

    if (best_P > 0) {
      if (reroll_run_is_safe(ctx, live, nlive, pos, best_P, best_N, bb->end_idx)) {
        int run_first = live[pos];
        int iter0_end = live[pos + best_P];
        int run_end = (pos + best_P * best_N < nlive) ? live[pos + best_P * best_N] : bb->end_idx;
        if (!ctx->edit)
          ssa_edit_begin(ctx);
        if (ssa_edit_reroll_run(ctx, b, run_first, iter0_end, run_end, best_N)) {
          found = 1;
          break;
        }
      } else if (best_N > 8) {
        /* Skip past the unsafe run instead of re-testing all O(N) suffixes. */
        pos += best_P * (best_N - REROLL_MIN_REPEATS);
      }
    }
  }

  tcc_free(ops);
  tcc_free(live);
  return found;
}

int ssa_opt_reroll(IRSSAOptCtx *ctx)
{
  if (!ctx || !ctx->ir || !ctx->cfg || !ctx->ssa ||
      ctx->ir->func_has_asm_goto || ctx->cfg->label_block)
    return 0;
  if (ctx->ir->next_instruction_index < REROLL_MIN_PERIOD * REROLL_MIN_REPEATS)
    return 0;
  int any_cand_blk = 0;
  for (int b = 0; b < ctx->cfg->num_blocks; b++) {
    if (block_has_4x_op_period(ctx->ir, ctx->cfg->blocks[b].start_idx,
                               ctx->cfg->blocks[b].end_idx)) {
      any_cand_blk = 1;
      break;
    }
  }
  if (!any_cand_blk)
    return 0;

  VregRenameMap map;
  VregSet defs;
  vrmap_init(&map);
  vrset_init(&defs);

  int total = 0;
  for (int round = 0; round < REROLL_MAX_ROUNDS; round++) {
    IRCFG *cfg = ctx->cfg;
    if (!cfg->dom_tin)
      tcc_ir_cfg_compute_dominators(cfg);
    int orig_nb = cfg->num_blocks;
    int round_ch = 0;
    for (int b = 0; b < orig_nb; b++) {
      if (cfg->dom_tin && cfg->dom_tin[b] < 0)
        continue;
      if (reroll_try_block(ctx, b, &map, &defs))
        round_ch++;
    }
    if (ctx->edit)
      ssa_edit_commit(ctx);
    if (round_ch > 0) {
      total += round_ch;
    } else {
      break;
    }
  }

  vrmap_free(&map);
  vrset_free(&defs);
  return total;
}
