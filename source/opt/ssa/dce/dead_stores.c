/*
 *  TCC IR - Unified SSA backward dead-store elimination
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

/* One backward may-read dataflow pass over the SSA CFG for locals (StackLoc,
 * TEMP_LOCAL, address-taken VAR/PARAM, BLOCK_COPY, memset/memcpy/memmove and
 * pure_via_sret write-calls, FuncWriteSummary must-writes), globals (including
 * linker-address aliasing and tu_no_readers statics) and pointer stores. */

#define USING_GLOBALS
#include "ir.h"
#include "opt.h"
#include "ssa_opt.h"
#include "opt_utils.h"
#include "opt_alias.h"
#include "dce_common.h"
#include "dce_passes.h"
#include "func_write_summary.h"
#include "tu_summary.h"
#include <limits.h>

#define SDS_BIT(bm, b) (((bm)[(b) >> 5] >> ((b) & 31)) & 1u)
#define SDS_SET(bm, b) ((bm)[(b) >> 5] |= (1u << ((b) & 31)))
#define SDS_CLR(bm, b) ((bm)[(b) >> 5] &= ~(1u << ((b) & 31)))

enum
{
  SDS_MAX_BITS = 2048,
  SDS_MAX_WORDS = SDS_MAX_BITS / 32,
  SDS_HOPS = 32
};

/* ============================================================================
 * Call-Result Cleanup in SSA (unused FUNCCALLVAL -> FUNCCALLVOID + store fold)
 * ============================================================================ */

static int sds_templocal_has_reader(TCCIRState *ir, int call_idx, int32_t tl_vr)
{
  int n = ir->next_instruction_index;
  for (int j = 0; j < n; j++) {
    if (j == call_idx)
      continue;
    IRQuadCompact *p = &ir->compact_instructions[j];
    if (p->op == TCCIR_OP_NOP)
      continue;
    IROperand ops[3];
    int nops = dce_collect_src_ops(ir, p, ops);
    for (int k = 0; k < nops; k++)
      if (irop_get_vreg(ops[k]) == tl_vr)
        return 1;
    if (irop_config[p->op].has_dest) {
      IROperand d = tcc_ir_op_get_dest(ir, p);
      if (irop_get_vreg(d) == tl_vr && p->op != TCCIR_OP_STORE)
        return 1;
    }
  }
  return 0;
}

static int sds_try_fold_call_result_store(IRSSAOptCtx *ctx, int call_idx)
{
  TCCIRState *ir = ctx->ir;
  IRQuadCompact *q = &ir->compact_instructions[call_idx];
  IROperand call_dest = tcc_ir_op_get_dest(ir, q);
  int32_t call_dest_vr = irop_get_vreg(call_dest);
  if (call_dest_vr > -2 || call_dest_vr < -9)
    return 0;
  if (!call_dest.is_lval || !irop_is_local(call_dest) ||
      irop_get_tag(call_dest) != IROP_TAG_STACKOFF ||
      tcc_ir_instr_access_is_volatile(ir, q))
    return 0;

  int64_t call_dest_off = irop_get_imm64_ex(ir, call_dest);
  int call_dest_64 = irop_is_64bit(call_dest);
  int call_sz = call_dest_64 ? 8 : 4;
  int n = ir->next_instruction_index;
  int load_idx = -1;
  int32_t load_dest_vr = -1;

  for (int j = 0; j < n; j++) {
    if (j == call_idx)
      continue;
    IRQuadCompact *p = &ir->compact_instructions[j];
    if (p->op == TCCIR_OP_NOP)
      continue;
    IROperand ops[4];
    int nops = 0;
    int dest_slot = -1;
    if (irop_config[p->op].has_dest) {
      dest_slot = nops;
      ops[nops++] = tcc_ir_op_get_dest(ir, p);
    }
    int src1_slot = -1;
    if (irop_config[p->op].has_src1) {
      src1_slot = nops;
      ops[nops++] = tcc_ir_op_get_src1(ir, p);
    }
    if (irop_config[p->op].has_src2)
      ops[nops++] = tcc_ir_op_get_src2(ir, p);
    if (tcc_ir_op_has_value_slot3(p->op))
      ops[nops++] = tcc_ir_op_get_accum(ir, p);

    for (int k = 0; k < nops; k++) {
      if (irop_is_none(ops[k]) || irop_get_vreg(ops[k]) != call_dest_vr ||
          irop_get_tag(ops[k]) != IROP_TAG_STACKOFF)
        continue;
      int64_t o = irop_get_imm64_ex(ir, ops[k]);
      if (o != call_dest_off) {
        if (o > call_dest_off - 8 && o < call_dest_off + call_sz)
          return 0;
        continue;
      }
      if (j > call_idx && p->op == TCCIR_OP_LOAD && k == src1_slot &&
          load_idx < 0 && irop_is_64bit(ops[k]) == call_dest_64 &&
          !tcc_ir_instr_access_is_volatile(ir, p)) {
        load_idx = j;
        load_dest_vr = dest_slot >= 0 ? irop_get_vreg(ops[dest_slot]) : -1;
      } else {
        return 0;
      }
    }
  }

  if (load_idx < 0 || load_dest_vr < 0 ||
      TCCIR_DECODE_VREG_TYPE(load_dest_vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;

  /* Require same basic block / no control-flow entry between call and load. */
  for (int j = call_idx + 1; j <= load_idx; j++) {
    IRQuadCompact *p = &ir->compact_instructions[j];
    if (p->is_jump_target)
      return 0;
    if (j < load_idx && p->op != TCCIR_OP_NOP &&
        ir_op_has(p->op, IR_HZ_BRANCH | IR_HZ_CALL | IR_HZ_ASM))
      return 0;
  }

  IRSSAVregInfo *lvi = ssa_opt_vinfo(ctx, load_dest_vr);
  if (!lvi || ssa_opt_def_total(lvi) != 1 || lvi->use_count != 1 ||
      lvi->uses[0].kind != SSA_USE_INSTR)
    return 0;

  int store_idx = lvi->uses[0].idx;
  IRQuadCompact *sq = &ir->compact_instructions[store_idx];
  if (sq->op != TCCIR_OP_STORE || tcc_ir_instr_access_is_volatile(ir, sq))
    return 0;
  if (irop_get_vreg(tcc_ir_op_get_src1(ir, sq)) != load_dest_vr)
    return 0;
  IROperand store_dst = tcc_ir_op_get_dest(ir, sq);
  int32_t store_dst_vr = irop_get_vreg(store_dst);
  if (store_dst_vr < 0 || !store_dst.is_lval || irop_is_local(store_dst) ||
      irop_is_llocal(store_dst) || irop_is_sym(store_dst))
    return 0;

  int call_bt = irop_get_btype(call_dest);
  int store_bt = irop_get_btype(store_dst);
  int call_is_fp = (call_bt == IROP_BTYPE_FLOAT32 || call_bt == IROP_BTYPE_FLOAT64);
  int store_is_fp = (store_bt == IROP_BTYPE_FLOAT32 || store_bt == IROP_BTYPE_FLOAT64);
  if (call_is_fp != store_is_fp || (call_is_fp && call_bt != store_bt))
    return 0;

  int avail = 0;
  if (TCCIR_DECODE_VREG_TYPE(store_dst_vr) == TCCIR_VREG_TYPE_PARAM &&
      !tcc_ir_vreg_flag_addrtaken_get(ir, store_dst_vr)) {
    /* Verify parameter is not redefined anywhere. */
    avail = 1;
    for (int k = 0; k < n; k++) {
      IRQuadCompact *pk = &ir->compact_instructions[k];
      if (pk->op == TCCIR_OP_NOP || !irop_config[pk->op].has_dest ||
          pk->op == TCCIR_OP_STORE_INDEXED || pk->op == TCCIR_OP_STORE_POSTINC)
        continue;
      IROperand kd = tcc_ir_op_get_dest(ir, pk);
      if (irop_dest_defines_vreg(kd) && irop_get_vreg(kd) == store_dst_vr) {
        avail = 0;
        break;
      }
    }
  } else if (TCCIR_DECODE_VREG_TYPE(store_dst_vr) == TCCIR_VREG_TYPE_TEMP) {
    IRSSAVregInfo *pvi = ssa_opt_vinfo(ctx, store_dst_vr);
    if (pvi && ssa_opt_def_total(pvi) == 1 && pvi->def_instr >= 0) {
      if (pvi->def_instr < call_idx && ctx->cfg &&
          ctx->cfg->instr_to_block[pvi->def_instr] == ctx->cfg->instr_to_block[call_idx]) {
        avail = 1;
      } else if (pvi->def_instr < call_idx && ctx->cfg &&
                 tcc_ir_cfg_dominates(ctx->cfg,
                                      ctx->cfg->instr_to_block[pvi->def_instr],
                                      ctx->cfg->instr_to_block[call_idx])) {
        avail = 1;
      }
    }
  }
  if (!avail)
    return 0;

  ir->iroperand_pool[q->operand_base + 0] = store_dst;
  ssa_opt_nop_instr(ctx, load_idx);
  ssa_opt_nop_instr(ctx, store_idx);
  return 1;
}

int dce_call_result(IRSSAOptCtx *ctx)
{
  if (!tcc_state || !TCC_OPT(tcc_state, opt_dead_store) ||
      tcc_ir_opt_pass_disabled("ssa:dce:call_result"))
    return 0;

  TCCIRState *ir = ctx->ir;
  int n = ir->next_instruction_index;
  int changes = 0;

  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op != TCCIR_OP_FUNCCALLVAL)
      continue;

    IROperand dest = tcc_ir_op_get_dest(ir, q);
    int32_t dvr = irop_get_vreg(dest);
    if (TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_PARAM)
      continue;

    int dead_res = 0;
    if (dvr >= 0 && !dest.is_lval &&
        TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP) {
      if (!sl_temp_has_live_uses(ctx, dvr))
        dead_res = 1;
    } else if (dvr <= -2 && dvr >= -9 && irop_is_local(dest) &&
               irop_get_tag(dest) == IROP_TAG_STACKOFF &&
               !tcc_ir_instr_access_is_volatile(ir, q)) {
      if (!sds_templocal_has_reader(ir, i, dvr))
        dead_res = 1;
    }

    if (dead_res) {
      IROperand src1 = tcc_ir_op_get_src1(ir, q);
      IROperand src2 = tcc_ir_op_get_src2(ir, q);
      if (dvr >= 0 && TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP) {
        IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, dvr);
        if (vi && vi->def_instr == i)
          vi->def_instr = -1;
      }
      ir->iroperand_pool[q->operand_base + 0] = src1;
      ir->iroperand_pool[q->operand_base + 1] = src2;
      q->op = TCCIR_OP_FUNCCALLVOID;
      changes++;
      continue;
    }

    if (sds_try_fold_call_result_store(ctx, i))
      changes++;
  }

  if (changes)
    ssa_opt_rebuild_uses(ctx);
  return changes;
}

/* ============================================================================
 * Unified Backward Dead-Store Elimination Data Structures
 * ============================================================================ */

enum
{
  SDS_ROOT_FRAME = 1,     /* anonymous StackLoc object [obj_lo, obj_hi) */
  SDS_ROOT_TEMPLOCAL = 2, /* frontend TEMP_LOCAL vr in [-9,-2] when frame_obj_count == 0 */
  SDS_ROOT_VAR = 3,       /* local VAR pos */
  SDS_ROOT_PARAM = 4,     /* non-variadic PARAM home pos */
  SDS_ROOT_GLOBAL = 5,    /* global symbol or linker-section address */
  SDS_ROOT_PTR = 6        /* external pointer root (single-def TEMP or stable PARAM) */
};

enum
{
  SDS_PT_UNSET = -3,
  SDS_PT_AMBIG = -2,
  SDS_PT_EXT = -1
  /* >= 0: index into SdsState.roots[] (only frame-kind roots) */
};

typedef struct SdsRoot
{
  uint8_t kind;
  uint8_t escaped;
  uint8_t may_ambig;
  uint8_t tu_dead_static;
  uint8_t ptr_is_param;
  uint8_t has_cand;
  int32_t id;        /* var_pos / param_pos / tl_vr / ptr_root_vr / shndx */
  int32_t idx_vr;    /* SDS_ROOT_PTR: optional runtime index TEMP vreg (-1 for none) */
  int32_t scale;     /* SDS_ROOT_PTR: shift scale for idx_vr */
  const Sym *sym;    /* SDS_ROOT_GLOBAL or SYMREF-backed local */
  uint8_t has_addr;  /* SDS_ROOT_GLOBAL: id is shndx, off includes st_value */
  int64_t obj_lo;    /* frame object bounds [obj_lo, obj_hi) */
  int64_t obj_hi;

  int64_t *pts;      /* sorted split endpoints e_0 < e_1 < ... < e_{npts-1} */
  int npts, pts_cap;
  int bit_base;      /* first bit in bitset */
  int bit_count;     /* npts - 1 elementary intervals */
} SdsRoot;

enum
{
  SDS_CAND_INSTR = 1,     /* NOP single instruction */
  SDS_CAND_CALL = 2       /* NOP call + its FUNCPARAM* instructions */
};

typedef struct SdsCand
{
  int instr_idx;
  int root_idx;
  int64_t lo, hi;
  uint8_t kind;
  uint8_t dynamic_off; /* tests whole object liveness; kills nothing */
  int call_id;
} SdsCand;

typedef struct SdsState
{
  IRSSAOptCtx *ctx;
  TCCIRState *ir;
  IRCFG *cfg;
  int allow_frame;

  int ntmp, nvar, nparam;
  int *pt_tmp;
  int *pt_var;
  int *pt_param;
  uint8_t *param_redef;
  uint8_t *param_has_addr;

  /* Bounds for unlisted StackLoc slots (e.g. by-value struct parameter homes) */
  int64_t unlisted_lo, unlisted_hi;
  uint8_t has_boundary_addr;
  uint8_t escape_unlisted_frame;

  SdsRoot *roots;
  int nroots, roots_cap;
  int *root_ht;
  int ht_cap;
  int *var_to_root;
  int *param_to_root;
  int unlisted_root;
  int *active_ptr_roots;
  int nactive_ptr_roots;
  int *active_global_roots;
  int nactive_global_roots;
  int *active_frame_roots;
  int nactive_frame_roots;

  SdsCand *cands;
  int ncands, cands_cap;
  int *instr_cand; /* instruction index -> cand index, or -1 */
  int *instr_ssa_blk; /* instruction index -> head of SSA blocks starting here */
  int *ssa_blk_next;

  int nbits, nwords;
  uint32_t mask_globals[SDS_MAX_WORDS];
  uint32_t mask_ptrs[SDS_MAX_WORDS];
  uint32_t mask_ptrs_nonparam[SDS_MAX_WORDS];
  uint32_t mask_escaped_frame[SDS_MAX_WORDS];
  uint32_t mask_ambig_frame[SDS_MAX_WORDS];
  uint32_t mask_exit[SDS_MAX_WORDS];
} SdsState;

static int sds_is_frame_kind(int kind)
{
  return kind == SDS_ROOT_FRAME || kind == SDS_ROOT_TEMPLOCAL ||
         kind == SDS_ROOT_VAR || kind == SDS_ROOT_PARAM;
}

static int sds_op_byte_width(IROperand op)
{
  int bt = irop_get_btype(op);
  if (bt == IROP_BTYPE_STRUCT)
    return 0;
  int w = sl_store_byte_width(bt);
  if (w <= 0)
    return 0;
  if (op.is_complex)
    w *= irop_complex_mul(op);
  return w;
}

static void sds_root_add_pt(SdsRoot *r, int64_t pt)
{
  for (int i = 0; i < r->npts; i++)
    if (r->pts[i] == pt)
      return;
  if (r->npts == r->pts_cap) {
    r->pts_cap = r->pts_cap ? r->pts_cap * 2 : 8;
    r->pts = tcc_realloc(r->pts, (size_t)r->pts_cap * sizeof(int64_t));
  }
  int pos = r->npts++;
  while (pos > 0 && r->pts[pos - 1] > pt) {
    r->pts[pos] = r->pts[pos - 1];
    pos--;
  }
  r->pts[pos] = pt;
}

static void sds_root_note_span(SdsRoot *r, int64_t lo, int64_t hi)
{
  if (hi <= lo)
    return;
  sds_root_add_pt(r, lo);
  sds_root_add_pt(r, hi);
}

static uint32_t sds_hash_root_key(const SdsRoot *p)
{
  uint64_t h = (uint64_t)p->kind * 0x9e3779b97f4a7c15ULL;
  if (p->kind == SDS_ROOT_GLOBAL && !p->has_addr)
    h ^= (uintptr_t)p->sym * 0xbf58476d1ce4e5b9ULL;
  else if (p->kind == SDS_ROOT_FRAME && p->sym)
    h ^= (uintptr_t)p->sym * 0xbf58476d1ce4e5b9ULL;
  else {
    h ^= (uint64_t)(uint32_t)p->id * 0xbf58476d1ce4e5b9ULL;
    h ^= (uint64_t)(uint32_t)p->idx_vr * 0x94d049bb133111ebULL;
    h ^= (uint64_t)(uint32_t)p->scale * 0x2545f4914f6cdd1dULL;
    h ^= (uint64_t)p->obj_lo * 0x517cc1b727220a95ULL;
    h ^= ((uint64_t)p->has_addr << 8) | (uint64_t)p->tu_dead_static;
  }
  h ^= h >> 32;
  return (uint32_t)h;
}

static int sds_root_key_eq(const SdsRoot *a, const SdsRoot *b)
{
  if (a->kind != b->kind)
    return 0;
  if (a->kind == SDS_ROOT_TEMPLOCAL)
    return a->id == b->id;
  if (a->kind == SDS_ROOT_FRAME) {
    if (a->sym || b->sym)
      return a->sym == b->sym;
    return a->id == b->id && a->obj_lo == b->obj_lo;
  }
  if (a->kind == SDS_ROOT_GLOBAL) {
    if (a->has_addr != b->has_addr)
      return 0;
    if (a->has_addr)
      return a->id == b->id && a->tu_dead_static == b->tu_dead_static;
    return a->sym == b->sym;
  }
  if (a->kind == SDS_ROOT_PTR)
    return a->id == b->id && a->idx_vr == b->idx_vr && a->scale == b->scale;
  return 0;
}

static int sds_add_root(SdsState *s, SdsRoot proto)
{
  if (s->nroots == s->roots_cap) {
    s->roots_cap = s->roots_cap ? s->roots_cap * 2 : 16;
    s->roots = tcc_realloc(s->roots, (size_t)s->roots_cap * sizeof(SdsRoot));
  }
  int idx = s->nroots++;
  s->roots[idx] = proto;
  if (sds_is_frame_kind(proto.kind) && proto.obj_hi > proto.obj_lo)
    sds_root_note_span(&s->roots[idx], proto.obj_lo, proto.obj_hi);
  return idx;
}

static int sds_find_or_add_hashed_root(SdsState *s, SdsRoot proto)
{
  if (s->ht_cap > 0) {
    uint32_t mask = (uint32_t)s->ht_cap - 1;
    uint32_t slot = sds_hash_root_key(&proto) & mask;
    for (;;) {
      int r = s->root_ht[slot];
      if (r < 0)
        break;
      if (sds_root_key_eq(&s->roots[r], &proto))
        return r;
      slot = (slot + 1) & mask;
    }
  }
  int idx = sds_add_root(s, proto);
  if ((s->nroots + 1) * 2 >= s->ht_cap) {
    int ncap = s->ht_cap ? s->ht_cap * 2 : 64;
    while ((s->nroots + 1) * 2 >= ncap)
      ncap *= 2;
    tcc_free(s->root_ht);
    s->root_ht = tcc_malloc((size_t)ncap * sizeof(int));
    s->ht_cap = ncap;
    for (int i = 0; i < ncap; i++)
      s->root_ht[i] = -1;
    uint32_t mask = (uint32_t)ncap - 1;
    for (int r = 0; r < s->nroots; r++) {
      const SdsRoot *rt = &s->roots[r];
      if (rt->kind == SDS_ROOT_VAR || rt->kind == SDS_ROOT_PARAM ||
          (rt->kind == SDS_ROOT_FRAME && !rt->sym && rt->id == 1))
        continue;
      uint32_t slot = sds_hash_root_key(rt) & mask;
      while (s->root_ht[slot] >= 0)
        slot = (slot + 1) & mask;
      s->root_ht[slot] = r;
    }
  } else {
    uint32_t mask = (uint32_t)s->ht_cap - 1;
    uint32_t slot = sds_hash_root_key(&s->roots[idx]) & mask;
    while (s->root_ht[slot] >= 0)
      slot = (slot + 1) & mask;
    s->root_ht[slot] = idx;
  }
  return idx;
}

static int sds_get_frame_root(SdsState *s, const Sym *sym, int32_t tl_vr, int32_t off)
{
  if (!s->allow_frame)
    return -1;
  if (!sym && tl_vr <= -2 && tl_vr >= -9 && s->ir->frame_obj_count == 0 && off == 0) {
    SdsRoot p;
    memset(&p, 0, sizeof(p));
    p.kind = SDS_ROOT_TEMPLOCAL;
    p.id = tl_vr;
    p.obj_lo = -64;
    p.obj_hi = 256;
    return sds_find_or_add_hashed_root(s, p);
  }
  if (sym) {
    SdsRoot p;
    memset(&p, 0, sizeof(p));
    p.kind = SDS_ROOT_FRAME;
    p.sym = sym;
    p.obj_lo = -256;
    p.obj_hi = 256;
    return sds_find_or_add_hashed_root(s, p);
  }
  if (s->ir->frame_obj_count > 0) {
    int lo, hi;
    if (tcc_ir_frame_object_at(s->ir, off, &lo, &hi)) {
      SdsRoot p;
      memset(&p, 0, sizeof(p));
      p.kind = SDS_ROOT_FRAME;
      p.id = 0;
      p.obj_lo = lo;
      p.obj_hi = hi;
      return sds_find_or_add_hashed_root(s, p);
    }
  }
  /* Unlisted StackLoc (e.g. by-value struct parameter home, or synthetic IR
   * without frame_objs): one shared root partitioned into exact elementary
   * byte intervals by sds_root_note_span. */
  if (s->unlisted_root >= 0)
    return s->unlisted_root;
  SdsRoot p;
  memset(&p, 0, sizeof(p));
  p.kind = SDS_ROOT_FRAME;
  p.id = 1;
  p.escaped = s->escape_unlisted_frame;
  p.obj_lo = s->unlisted_lo < off ? s->unlisted_lo : off;
  p.obj_hi = s->unlisted_hi > (int64_t)off + 8 ? s->unlisted_hi : (int64_t)off + 8;
  s->unlisted_root = sds_add_root(s, p);
  return s->unlisted_root;
}

static int sds_retarget_frame_off(SdsState *s, int r, int64_t off)
{
  if (r >= 0 && r < s->nroots && s->roots[r].kind == SDS_ROOT_FRAME &&
      !s->roots[r].sym && s->ir->frame_obj_count > 0)
    return sds_get_frame_root(s, NULL, -1, (int32_t)off);
  return r;
}

static int sds_get_var_root(SdsState *s, int var_pos)
{
  if (!s->allow_frame || var_pos < 0 || var_pos >= s->nvar)
    return -1;
  if (s->var_to_root[var_pos] >= 0)
    return s->var_to_root[var_pos];
  IRLiveInterval *li = tcc_ir_get_live_interval(
      s->ir, TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_VAR, var_pos));
  int sz = (li && (li->is_llong || li->is_double)) ? 8 : 4;
  SdsRoot p;
  memset(&p, 0, sizeof(p));
  p.kind = SDS_ROOT_VAR;
  p.id = var_pos;
  p.obj_lo = 0;
  p.obj_hi = sz;
  int r = sds_add_root(s, p);
  s->var_to_root[var_pos] = r;
  return r;
}

static int sds_get_param_root(SdsState *s, int param_pos)
{
  if (!s->allow_frame || s->ir->is_variadic || param_pos < 0 || param_pos >= s->nparam)
    return -1;
  if (s->param_to_root[param_pos] >= 0)
    return s->param_to_root[param_pos];
  IRLiveInterval *li = param_pos < s->ir->parameters_live_intervals_size
                           ? &s->ir->parameters_live_intervals[param_pos]
                           : NULL;
  int sz = (li && (li->is_llong || li->is_double)) ? 8 : 4;
  SdsRoot p;
  memset(&p, 0, sizeof(p));
  p.kind = SDS_ROOT_PARAM;
  p.id = param_pos;
  p.obj_lo = 0;
  p.obj_hi = sz;
  int r = sds_add_root(s, p);
  s->param_to_root[param_pos] = r;
  return r;
}

static void sds_locate_global(TCCIRState *ir, const Sym *sym, int64_t *io_off,
                              int *out_shndx, uint8_t *out_has_addr)
{
  (void)ir;
  *out_shndx = 0;
  *out_has_addr = 0;
  if (!sym || !tcc_state)
    return;
  ElfSym *esym = elfsym((Sym *)sym);
  if (!esym)
    return;
  if (esym->st_shndx == SHN_UNDEF || esym->st_shndx == SHN_COMMON ||
      esym->st_shndx == SHN_ABS || esym->st_shndx >= (unsigned)tcc_state->nb_sections)
    return;
  if (ELFW(ST_BIND)(esym->st_info) == STB_WEAK)
    return;
  *out_shndx = (int)esym->st_shndx;
  *io_off += (int64_t)esym->st_value;
  *out_has_addr = 1;
}

static int sds_get_global_root(SdsState *s, const Sym *sym, int64_t *io_off)
{
  if (!sym)
    return -1;
  int shndx = 0;
  uint8_t has_addr = 0;
  int dead_static = (tcc_state && tcc_state->ir_late_reopt_phase &&
                     sym->a.tu_no_readers && !(sym->type.t & VT_VOLATILE));
  if (!dead_static)
    sds_locate_global(s->ir, sym, io_off, &shndx, &has_addr);
  SdsRoot p;
  memset(&p, 0, sizeof(p));
  p.kind = SDS_ROOT_GLOBAL;
  p.sym = sym;
  p.id = shndx;
  p.has_addr = has_addr;
  p.tu_dead_static = (uint8_t)dead_static;
  return sds_find_or_add_hashed_root(s, p);
}

static int sds_get_ptr_root(SdsState *s, int32_t root_vr, int32_t idx_vr, int32_t scale)
{
  SdsRoot p;
  memset(&p, 0, sizeof(p));
  p.kind = SDS_ROOT_PTR;
  p.id = root_vr;
  p.idx_vr = idx_vr;
  p.scale = scale;
  p.ptr_is_param = (TCCIR_DECODE_VREG_TYPE(root_vr) == TCCIR_VREG_TYPE_PARAM);
  return sds_find_or_add_hashed_root(s, p);
}

/* ============================================================================
 * Points-To Lattice & Exact Pointer Resolution
 * ============================================================================ */

static int *sds_pt_slot(SdsState *s, int32_t vr)
{
  if (vr < 0)
    return NULL;
  int t = TCCIR_DECODE_VREG_TYPE(vr);
  int p = TCCIR_DECODE_VREG_POSITION(vr);
  if (t == TCCIR_VREG_TYPE_TEMP && p >= 0 && p < s->ntmp)
    return &s->pt_tmp[p];
  if (t == TCCIR_VREG_TYPE_VAR && p >= 0 && p < s->nvar)
    return &s->pt_var[p];
  if (t == TCCIR_VREG_TYPE_PARAM && p >= 0 && p < s->nparam)
    return &s->pt_param[p];
  return NULL;
}

static int sds_pt_join(SdsState *s, int *dst, int val)
{
  if (val == SDS_PT_UNSET || *dst == val)
    return 0;
  if (*dst == SDS_PT_UNSET) {
    *dst = val;
    return 1;
  }
  if (*dst >= 0)
    s->roots[*dst].may_ambig = 1;
  if (val >= 0)
    s->roots[val].may_ambig = 1;
  if (*dst == SDS_PT_AMBIG)
    return 0;
  *dst = SDS_PT_AMBIG;
  return 1;
}

static int sds_addr_operand_root(SdsState *s, IROperand op, int64_t *out_off)
{
  TCCIRState *ir = s->ir;
  int32_t vr = irop_get_vreg(op);
  if (irop_is_sym(op) && !irop_is_local(op) && !op.is_lval) {
    IRPoolSymref *sr = irop_get_symref_ex(ir, op);
    if (!sr || !sr->sym)
      return SDS_PT_AMBIG;
    int64_t goff = sr->addend;
    int r = sds_get_global_root(s, sr->sym, &goff);
    if (out_off)
      *out_off = goff;
    if (r >= 0 && s->roots[r].tu_dead_static)
      return r;
    return r >= 0 ? SDS_PT_EXT : SDS_PT_AMBIG;
  }
  if (irop_is_local(op) && !op.is_lval && !irop_is_llocal(op)) {
    if (vr < 0 && !op.is_param) {
      const Sym *lsym = NULL;
      int64_t loff = 0;
      if (irop_get_tag(op) == IROP_TAG_SYMREF) {
        IRPoolSymref *sr = irop_get_symref_ex(ir, op);
        lsym = sr ? sr->sym : NULL;
        loff = sr ? sr->addend : 0;
      } else {
        loff = irop_get_stack_offset(op);
      }
      int r = sds_get_frame_root(s, lsym, vr, (int32_t)loff);
      if (!lsym && s->ir->frame_obj_count > 0 && loff > INT_MIN) {
        int blo, bhi;
        if (tcc_ir_frame_object_at(ir, (int)loff - 1, &blo, &bhi) && bhi == (int)loff) {
          int sz = tcc_ir_frame_object_size_at(ir, blo);
          if (!(sz >= 0 && blo + sz < bhi)) {
            int br = sds_get_frame_root(s, NULL, -1, blo);
            if (br >= 0)
              s->roots[br].may_ambig = 1;
            if (r >= 0 && r != br) {
              s->roots[r].may_ambig = 1;
              s->has_boundary_addr = 1;
            }
          }
        }
      }
      if (out_off)
        *out_off = loff;
      return r >= 0 ? r : SDS_PT_AMBIG;
    }
    if (vr < 0 && op.is_param) {
      if (out_off)
        *out_off = 0;
      return SDS_PT_EXT;
    }
    if (vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_VAR) {
      int r = sds_get_var_root(s, TCCIR_DECODE_VREG_POSITION(vr));
      if (out_off)
        *out_off = 0;
      return r >= 0 ? r : SDS_PT_AMBIG;
    }
    if (vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_PARAM) {
      int r = sds_get_param_root(s, TCCIR_DECODE_VREG_POSITION(vr));
      if (out_off)
        *out_off = 0;
      return r >= 0 ? r : SDS_PT_AMBIG;
    }
    return SDS_PT_AMBIG;
  }
  return SDS_PT_UNSET;
}

static int sds_value_pt(SdsState *s, IROperand op)
{
  int ar = sds_addr_operand_root(s, op, NULL);
  if (ar != SDS_PT_UNSET)
    return ar;
  if (irop_is_vreg_value(op)) {
    int *slot = sds_pt_slot(s, irop_get_vreg(op));
    return slot ? *slot : SDS_PT_AMBIG;
  }
  if (op.is_lval)
    return SDS_PT_AMBIG;
  if (irop_is_immediate(op) && !irop_is_sym(op))
    return SDS_PT_UNSET;
  return SDS_PT_AMBIG;
}

static void sds_escape_root(SdsState *s, int r)
{
  if (r < 0 || r >= s->nroots || !sds_is_frame_kind(s->roots[r].kind) || s->roots[r].escaped)
    return;
  s->roots[r].escaped = 1;
  if (s->roots[r].kind == SDS_ROOT_FRAME && !s->roots[r].sym && s->ir->frame_obj_count > 0) {
    if (s->roots[r].id == 1 && s->has_boundary_addr) {
      for (int k = 0; k < s->nroots; k++)
        if (s->roots[k].kind == SDS_ROOT_FRAME && !s->roots[k].sym && s->roots[k].may_ambig)
          s->roots[k].escaped = 1;
    } else if (s->roots[r].id == 0) {
      if (s->roots[r].obj_lo > INT_MIN) {
        int blo, bhi;
        int base = (int)s->roots[r].obj_lo;
        if (tcc_ir_frame_object_at(s->ir, base - 1, &blo, &bhi) && bhi == base) {
          int sz = tcc_ir_frame_object_size_at(s->ir, blo);
          if (!(sz >= 0 && blo + sz < bhi)) {
            int br = sds_get_frame_root(s, NULL, -1, blo);
            if (br >= 0)
              s->roots[br].escaped = 1;
          }
        }
      }
      if (!s->escape_unlisted_frame) {
        int nlo, nhi;
        if ((tcc_state && tcc_bounds_checking(tcc_state)) ||
            (s->roots[r].obj_hi < INT_MAX &&
             !tcc_ir_frame_object_at(s->ir, (int)s->roots[r].obj_hi, &nlo, &nhi))) {
          s->escape_unlisted_frame = 1;
          if (s->unlisted_root >= 0)
            s->roots[s->unlisted_root].escaped = 1;
        }
      }
    }
  }
}

/* Resolve a pointer vreg through single-def SSA chains to an exact root + 64-bit byte offset. */
static int sds_resolve_ptr_exact(SdsState *s, int32_t vr, int *out_root, int64_t *out_off)
{
  TCCIRState *ir = s->ir;
  int64_t acc = 0;

  for (int hop = 0; hop < SDS_HOPS; hop++) {
    if (vr < 0)
      return 0;
    int vt = TCCIR_DECODE_VREG_TYPE(vr);
    int vp = TCCIR_DECODE_VREG_POSITION(vr);
    if (vt == TCCIR_VREG_TYPE_PARAM) {
      if (vp < 0 || vp >= s->nparam || s->param_redef[vp] || s->param_has_addr[vp] ||
          tcc_ir_vreg_flag_addrtaken_get(ir, vr))
        return 0;
      *out_root = sds_get_ptr_root(s, vr, -1, 0);
      *out_off = acc;
      return *out_root >= 0;
    }
    if (vt != TCCIR_VREG_TYPE_TEMP)
      return 0;

    IRSSAVregInfo *vi = ssa_opt_vinfo(s->ctx, vr);
    if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_instr < 0)
      return 0;

    IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
    if (tcc_ir_instr_access_is_volatile(ir, dq))
      return 0;

    if (dq->op == TCCIR_OP_LEA) {
      IROperand src = tcc_ir_op_get_src1(ir, dq);
      if (irop_is_sym(src) && !irop_is_local(src) && !src.is_lval) {
        IRPoolSymref *sr = irop_get_symref_ex(ir, src);
        if (!sr || !sr->sym)
          return 0;
        int64_t goff = sr->addend + acc;
        *out_root = sds_get_global_root(s, sr->sym, &goff);
        *out_off = goff;
        return *out_root >= 0;
      }
      int32_t svr = irop_get_vreg(src);
      if (svr >= 0 && TCCIR_DECODE_VREG_TYPE(svr) == TCCIR_VREG_TYPE_VAR && !irop_is_llocal(src)) {
        *out_root = sds_get_var_root(s, TCCIR_DECODE_VREG_POSITION(svr));
        *out_off = acc;
        return *out_root >= 0;
      }
      if (svr >= 0 && TCCIR_DECODE_VREG_TYPE(svr) == TCCIR_VREG_TYPE_PARAM && !irop_is_llocal(src)) {
        *out_root = sds_get_param_root(s, TCCIR_DECODE_VREG_POSITION(svr));
        *out_off = acc;
        return *out_root >= 0;
      }
      int64_t foff = 0;
      int fr = sds_addr_operand_root(s, src, &foff);
      if (fr >= 0) {
        *out_off = foff + acc;
        *out_root = sds_retarget_frame_off(s, fr, *out_off);
        return *out_root >= 0;
      }
      return 0;
    }

    if (dq->op == TCCIR_OP_ASSIGN ||
        (dq->op == TCCIR_OP_STORE && !tcc_ir_op_dest_is_lval(ir, dq))) {
      IROperand src = tcc_ir_op_get_src1(ir, dq);
      if (tcc_ir_barrel_shift_at(ir, dq))
        return 0;
      if (irop_is_sym(src) && !irop_is_local(src) && !src.is_lval) {
        IRPoolSymref *sr = irop_get_symref_ex(ir, src);
        if (!sr || !sr->sym)
          return 0;
        int64_t goff = sr->addend + acc;
        *out_root = sds_get_global_root(s, sr->sym, &goff);
        *out_off = goff;
        return *out_root >= 0;
      }
      int64_t foff = 0;
      int fr = sds_addr_operand_root(s, src, &foff);
      if (fr >= 0) {
        *out_off = foff + acc;
        *out_root = sds_retarget_frame_off(s, fr, *out_off);
        return *out_root >= 0;
      }
      if (!src.is_lval && !irop_is_local(src) && !irop_is_llocal(src) &&
          irop_get_tag(src) == IROP_TAG_VREG && irop_get_vreg(src) >= 0) {
        vr = irop_get_vreg(src);
        continue;
      }
    }

    if ((dq->op == TCCIR_OP_ADD || dq->op == TCCIR_OP_SUB) && !tcc_ir_barrel_shift_at(ir, dq)) {
      IROperand s1 = tcc_ir_op_get_src1(ir, dq);
      IROperand s2 = tcc_ir_op_get_src2(ir, dq);
      if (!s1.is_lval && !irop_is_sym(s2) && !s2.is_lval && irop_is_immediate(s2)) {
        int64_t d = (int32_t)irop_get_imm64_ex(ir, s2);
        acc += (dq->op == TCCIR_OP_ADD) ? d : -d;
        int64_t foff = 0;
        int fr = sds_addr_operand_root(s, s1, &foff);
        if (fr >= 0) {
          *out_off = foff + acc;
          *out_root = sds_retarget_frame_off(s, fr, *out_off);
          return *out_root >= 0;
        }
        if (irop_is_sym(s1) && !irop_is_local(s1)) {
          IRPoolSymref *sr = irop_get_symref_ex(ir, s1);
          if (sr && sr->sym) {
            int64_t goff = sr->addend + acc;
            *out_root = sds_get_global_root(s, sr->sym, &goff);
            *out_off = goff;
            return *out_root >= 0;
          }
        }
        if (!irop_is_local(s1) && !irop_is_llocal(s1) &&
            irop_get_tag(s1) == IROP_TAG_VREG && irop_get_vreg(s1) >= 0) {
          vr = irop_get_vreg(s1);
          continue;
        }
      }
    }

    if (dq->op == TCCIR_OP_SELECT)
      return 0;

    /* Any other single-def TEMP (e.g. loaded pointer or call result) is its own pointer root. */
    int *pt = sds_pt_slot(s, vr);
    if (pt && *pt >= 0)
      return 0; /* derived from a frame object with dynamic offset */
    *out_root = sds_get_ptr_root(s, vr, -1, 0);
    *out_off = acc;
    return *out_root >= 0;
  }

  return 0;
}

/* Classify an lval memory operand (read or direct STORE dest):
 * returns 2 = exact [lo, hi) on *out_root,
 *         1 = dynamic offset on *out_root (whole object / symbol),
 *        -1 = unknown memory (may alias globals / ptrs / escaped frame). */
static int sds_classify_lval_op(SdsState *s, IROperand op, int width_btype, int is_complex,
                                int *out_root, int64_t *out_lo, int64_t *out_hi)
{
  TCCIRState *ir = s->ir;
  int w = (width_btype == IROP_BTYPE_STRUCT) ? 0 : sl_store_byte_width(width_btype);
  if (w > 0 && is_complex)
    w *= irop_complex_mul(op);

  /* Global SYMREF lval */
  if (irop_is_sym(op) && !irop_is_local(op)) {
    IRPoolSymref *sr = irop_get_symref_ex(ir, op);
    if (!sr || !sr->sym)
      return -1;
    int64_t goff = sr->addend;
    int r = sds_get_global_root(s, sr->sym, &goff);
    if (r < 0)
      return -1;
    *out_root = r;
    if (w <= 0)
      return 1;
    *out_lo = goff;
    *out_hi = goff + w;
    return 2;
  }

  /* Local StackLoc / TEMP_LOCAL / VAR-slot / PARAM-slot */
  if (irop_is_local(op) && !irop_is_llocal(op)) {
    int32_t vr = irop_get_vreg(op);
    if (vr < 0 && !op.is_param) {
      const Sym *lsym = NULL;
      int64_t loff = 0;
      if (irop_get_tag(op) == IROP_TAG_SYMREF) {
        IRPoolSymref *sr = irop_get_symref_ex(ir, op);
        lsym = sr ? sr->sym : NULL;
        loff = sr ? sr->addend : 0;
      } else {
        loff = irop_get_stack_offset(op);
      }
      int r = sds_get_frame_root(s, lsym, vr, (int32_t)loff);
      if (r < 0)
        return -1;
      *out_root = r;
      if (w <= 0) {
        int tsz = 0;
        if (width_btype == IROP_BTYPE_STRUCT) {
          CType *ct = tcc_ir_pool_get_ctype_ptr(ir, op.u.s.ctype_idx);
          if (ct) {
            int al = 0;
            tsz = type_size(ct, &al);
          }
        }
        if (tsz > 0) {
          *out_lo = loff;
          *out_hi = loff + tsz;
          return 2;
        }
        return 1;
      }
      *out_lo = loff;
      *out_hi = loff + w;
      return 2;
    }
    if (vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_VAR) {
      int r = sds_get_var_root(s, TCCIR_DECODE_VREG_POSITION(vr));
      if (r < 0)
        return -1;
      *out_root = r;
      if (w <= 0)
        return 1;
      *out_lo = 0;
      *out_hi = w;
      return 2;
    }
    if (vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_PARAM) {
      int r = sds_get_param_root(s, TCCIR_DECODE_VREG_POSITION(vr));
      if (r < 0)
        return -1;
      *out_root = r;
      if (w <= 0)
        return 1;
      *out_lo = 0;
      *out_hi = w;
      return 2;
    }
    return -1;
  }

  /* Dereference through a vreg pointer: *T / *P */
  if (irop_get_tag(op) == IROP_TAG_VREG && !irop_is_local(op) && !irop_is_llocal(op)) {
    int32_t pvr = irop_get_vreg(op);
    if (pvr < 0)
      return -1;
    int r = -1;
    int64_t poff = 0;
    if (w > 0 && sds_resolve_ptr_exact(s, pvr, &r, &poff)) {
      *out_root = r;
      *out_lo = poff;
      *out_hi = poff + w;
      return 2;
    }
    int *pt = sds_pt_slot(s, pvr);
    if (pt && *pt >= 0) {
      *out_root = *pt;
      return 1;
    }
  }

  return -1;
}

static int sds_classify_indexed(SdsState *s, const IRQuadCompact *q, int is_store,
                                int *out_root, int64_t *out_lo, int64_t *out_hi)
{
  TCCIRState *ir = s->ir;
  IROperand base = is_store ? tcc_ir_op_get_dest(ir, q) : tcc_ir_op_get_src1(ir, q);
  IROperand val_op = is_store ? tcc_ir_op_get_src1(ir, q) : tcc_ir_op_get_dest(ir, q);
  IROperand idx = tcc_ir_op_get_src2(ir, q);
  IROperand sc = tcc_ir_op_get_scale(ir, q);
  int w = sds_op_byte_width(val_op);

  if (base.is_lval || irop_is_llocal(base))
    return -1;

  int shift = (irop_get_tag(sc) == IROP_TAG_IMM32 && !sc.is_lval) ? irop_get_imm32(sc) : -1;
  int const_idx = (shift >= 0 && shift <= 3 && !idx.is_lval && !irop_is_sym(idx) &&
                   irop_is_immediate(idx));
  int64_t idx_bytes = const_idx ? (int32_t)((uint32_t)irop_get_imm64_ex(ir, idx) << shift) : 0;

  int64_t foff = 0;
  int fr = sds_addr_operand_root(s, base, &foff);
  if (fr >= 0) {
    if (const_idx && w > 0) {
      *out_lo = foff + idx_bytes;
      *out_hi = foff + idx_bytes + w;
      *out_root = sds_retarget_frame_off(s, fr, *out_lo);
      return *out_root >= 0 ? 2 : -1;
    }
    *out_root = fr;
    return 1;
  }

  if (irop_is_sym(base) && !irop_is_local(base)) {
    IRPoolSymref *sr = irop_get_symref_ex(ir, base);
    if (!sr || !sr->sym)
      return -1;
    int64_t goff = sr->addend;
    int gr = sds_get_global_root(s, sr->sym, &goff);
    if (gr < 0)
      return -1;
    *out_root = gr;
    if (const_idx && w > 0) {
      *out_lo = goff + idx_bytes;
      *out_hi = goff + idx_bytes + w;
      return 2;
    }
    return 1;
  }

  int32_t bvr = irop_get_vreg(base);
  if (bvr >= 0 && irop_get_tag(base) == IROP_TAG_VREG) {
    int r = -1;
    int64_t poff = 0;
    if (sds_resolve_ptr_exact(s, bvr, &r, &poff)) {
      if (const_idx && w > 0) {
        *out_root = r;
        *out_lo = poff + idx_bytes;
        *out_hi = poff + idx_bytes + w;
        return 2;
      }
      /* Runtime single-def TEMP index on a pointer root (`p[i] = a; p[i] = b`) */
      if (s->roots[r].kind == SDS_ROOT_PTR && shift >= 0 && shift <= 3 && w > 0 &&
          !idx.is_lval && !irop_is_sym(idx) && !irop_is_local(idx) &&
          irop_get_tag(idx) == IROP_TAG_VREG) {
        int32_t ivr = irop_get_vreg(idx);
        IRSSAVregInfo *ivi = ivr >= 0 ? ssa_opt_vinfo(s->ctx, ivr) : NULL;
        if (ivr >= 0 && TCCIR_DECODE_VREG_TYPE(ivr) == TCCIR_VREG_TYPE_TEMP &&
            ivi && ssa_opt_def_total(ivi) == 1) {
          int ir_root = sds_get_ptr_root(s, s->roots[r].id, ivr, shift);
          if (ir_root >= 0) {
            *out_root = ir_root;
            *out_lo = poff;
            *out_hi = poff + w;
            return 2;
          }
        }
      }
      *out_root = r;
      return 1;
    }
    int *pt = sds_pt_slot(s, bvr);
    if (pt && *pt >= 0) {
      *out_root = *pt;
      return 1;
    }
  }

  return -1;
}

/* ============================================================================
 * Call Classification Helpers
 * ============================================================================ */

static int sds_find_call_for_cid(TCCIRState *ir, int from_idx, int cid)
{
  int n = ir->next_instruction_index;
  for (int j = from_idx + 1; j < n; j++) {
    IRQuadCompact *q = &ir->compact_instructions[j];
    if ((q->op == TCCIR_OP_FUNCCALLVOID || q->op == TCCIR_OP_FUNCCALLVAL) &&
        TCCIR_DECODE_CALL_ID((uint32_t)tcc_ir_op_src2_imm(ir, q)) == cid)
      return j;
  }
  return -1;
}

static int sds_writecall_is_volatile(TCCIRState *ir, int call_idx, IROperand p0)
{
  IROperand p1;
  if (tcc_ir_access_is_volatile(ir, p0))
    return 1;
  Sym *callee = tcc_ir_op_src1_sym(ir, &ir->compact_instructions[call_idx]);
  return callee && ir_opt_is_memcpy_or_memmove_name(ir_opt_helper_table_name(callee)) &&
         ir_opt_get_call_param_operand(ir, call_idx, 1, &p1) && tcc_ir_access_is_volatile(ir, p1);
}

static int sds_call_result_is_unused(SdsState *s, int call_idx)
{
  IRQuadCompact *cq = &s->ir->compact_instructions[call_idx];
  if (cq->op == TCCIR_OP_FUNCCALLVOID)
    return 1;
  if (cq->op != TCCIR_OP_FUNCCALLVAL)
    return 0;
  IROperand d = tcc_ir_op_get_dest(s->ir, cq);
  int32_t dvr = irop_get_vreg(d);
  return dvr >= 0 && !d.is_lval && TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP &&
         !sl_temp_has_live_uses(s->ctx, dvr);
}

/* ============================================================================
 * Bitset Helpers
 * ============================================================================ */

static void sds_or_bits(uint32_t *dst, const uint32_t *src, int nw)
{
  for (int w = 0; w < nw; w++)
    dst[w] |= src[w];
}

static void sds_root_set_all(const SdsRoot *r, uint32_t *bm)
{
  for (int b = 0; b < r->bit_count; b++)
    SDS_SET(bm, r->bit_base + b);
}

static void sds_root_set_overlap(const SdsRoot *r, int64_t lo, int64_t hi, uint32_t *bm)
{
  for (int b = 0; b < r->bit_count; b++) {
    if (r->pts[b] < hi && r->pts[b + 1] > lo)
      SDS_SET(bm, r->bit_base + b);
  }
}

static void sds_root_clear_covered(const SdsRoot *r, int64_t lo, int64_t hi, uint32_t *bm)
{
  for (int b = 0; b < r->bit_count; b++) {
    if (r->pts[b] >= lo && r->pts[b + 1] <= hi)
      SDS_CLR(bm, r->bit_base + b);
  }
}

static int sds_root_any_live(const SdsRoot *r, int64_t lo, int64_t hi, int dynamic_off,
                             const uint32_t *bm)
{
  if (r->bit_count <= 0)
    return 1;
  if (dynamic_off) {
    for (int b = 0; b < r->bit_count; b++)
      if (SDS_BIT(bm, r->bit_base + b))
        return 1;
    return 0;
  }
  int matched = 0;
  for (int b = 0; b < r->bit_count; b++) {
    if (r->pts[b] < hi && r->pts[b + 1] > lo) {
      matched = 1;
      if (SDS_BIT(bm, r->bit_base + b))
        return 1;
    }
  }
  return !matched;
}

static void sds_gen_unknown_read(const SdsState *s, int is_ext_only, uint32_t *live)
{
  sds_or_bits(live, s->mask_globals, s->nwords);
  sds_or_bits(live, s->mask_ptrs, s->nwords);
  if (!is_ext_only) {
    sds_or_bits(live, s->mask_escaped_frame, s->nwords);
    sds_or_bits(live, s->mask_ambig_frame, s->nwords);
  }
}

static void sds_gen_classified_read(const SdsState *s, int cls, int r, int64_t lo, int64_t hi,
                                    int is_ext_only, uint32_t *live)
{
  if (cls < 0 || r < 0 || r >= s->nroots) {
    sds_gen_unknown_read(s, is_ext_only, live);
    return;
  }
  const SdsRoot *rt = &s->roots[r];
  if (sds_is_frame_kind(rt->kind)) {
    if (cls == 2) {
      sds_root_set_overlap(rt, lo, hi, live);
      if (rt->kind == SDS_ROOT_FRAME && !rt->sym && (lo < rt->obj_lo || hi > rt->obj_hi)) {
        for (int i = 0; i < s->nactive_frame_roots; i++) {
          int k = s->active_frame_roots[i];
          if (k != r)
            sds_root_set_overlap(&s->roots[k], lo, hi, live);
        }
      }
    } else {
      sds_root_set_all(rt, live);
      if (rt->kind == SDS_ROOT_FRAME && !rt->sym &&
          (s->ir->frame_obj_count == 0 || rt->id == 1 || rt->may_ambig)) {
        for (int i = 0; i < s->nactive_frame_roots; i++) {
          int k = s->active_frame_roots[i];
          if (k != r &&
              (s->ir->frame_obj_count == 0 || s->roots[k].id == 1 || s->roots[k].may_ambig))
            sds_root_set_all(&s->roots[k], live);
        }
      }
    }
    if (rt->escaped || rt->may_ambig)
      sds_or_bits(live, s->mask_ptrs_nonparam, s->nwords);
    return;
  }
  if (rt->kind == SDS_ROOT_GLOBAL) {
    if (cls == 2)
      sds_root_set_overlap(rt, lo, hi, live);
    else
      sds_root_set_all(rt, live);
    /* A global with vs without resolved ElfSym address cannot be proven disjoint. */
    for (int i = 0; i < s->nactive_global_roots; i++) {
      int k = s->active_global_roots[i];
      if (k != r && s->roots[k].has_addr != rt->has_addr)
        sds_root_set_all(&s->roots[k], live);
    }
    sds_or_bits(live, s->mask_ptrs, s->nwords);
    return;
  }
  if (rt->kind == SDS_ROOT_PTR) {
    if (cls == 2)
      sds_root_set_overlap(rt, lo, hi, live);
    else
      sds_root_set_all(rt, live);
    /* Other pointer roots (and runtime-indexed siblings of the same base) may alias. */
    for (int i = 0; i < s->nactive_ptr_roots; i++) {
      int k = s->active_ptr_roots[i];
      if (k == r)
        continue;
      if (s->roots[k].id == rt->id && s->roots[k].idx_vr == -1 && rt->idx_vr == -1 && cls == 2)
        continue;
      sds_root_set_all(&s->roots[k], live);
    }
    sds_or_bits(live, s->mask_globals, s->nwords);
    if (!rt->ptr_is_param) {
      sds_or_bits(live, s->mask_escaped_frame, s->nwords);
      sds_or_bits(live, s->mask_ambig_frame, s->nwords);
    }
  }
}

static void sds_note_read_span(SdsState *s, int r, int64_t lo, int64_t hi)
{
  if (r < 0 || r >= s->nroots || hi <= lo)
    return;
  if (s->roots[r].npts > 0)
    sds_root_note_span(&s->roots[r], lo, hi);
  if (s->roots[r].kind == SDS_ROOT_FRAME && !s->roots[r].sym &&
      (lo < s->roots[r].obj_lo || hi > s->roots[r].obj_hi)) {
    for (int k = 0; k < s->nroots; k++)
      if (k != r && s->roots[k].kind == SDS_ROOT_FRAME && !s->roots[k].sym &&
          s->roots[k].npts > 0 && lo < s->roots[k].obj_hi && hi > s->roots[k].obj_lo)
        sds_root_note_span(&s->roots[k],
                           lo > s->roots[k].obj_lo ? lo : s->roots[k].obj_lo,
                           hi < s->roots[k].obj_hi ? hi : s->roots[k].obj_hi);
  }
}

static void sds_add_cand(SdsState *s, int instr_idx, int root_idx, int64_t lo, int64_t hi,
                         uint8_t kind, uint8_t dynamic_off, int call_id)
{
  if (root_idx < 0 || root_idx >= s->nroots || s->instr_cand[instr_idx] >= 0)
    return;
  if (!dynamic_off) {
    if (hi <= lo)
      return;
    sds_root_note_span(&s->roots[root_idx], lo, hi);
  } else if (s->roots[root_idx].npts < 2) {
    sds_root_note_span(&s->roots[root_idx], s->roots[root_idx].obj_lo,
                       s->roots[root_idx].obj_hi > s->roots[root_idx].obj_lo
                           ? s->roots[root_idx].obj_hi
                           : s->roots[root_idx].obj_lo + 4);
  }
  s->roots[root_idx].has_cand = 1;
  if (s->ncands == s->cands_cap) {
    s->cands_cap = s->cands_cap ? s->cands_cap * 2 : 32;
    s->cands = tcc_realloc(s->cands, (size_t)s->cands_cap * sizeof(SdsCand));
  }
  int cid = s->ncands++;
  s->cands[cid].instr_idx = instr_idx;
  s->cands[cid].root_idx = root_idx;
  s->cands[cid].lo = lo;
  s->cands[cid].hi = hi;
  s->cands[cid].kind = kind;
  s->cands[cid].dynamic_off = dynamic_off;
  s->cands[cid].call_id = call_id;
  s->instr_cand[instr_idx] = cid;
}

/* ============================================================================
 * Instruction Effect Application (Backward Transfer)
 *
 * When `do_delete` is 1, dead candidate writes are NOPed in-place and their
 * source reads are skipped!
 * ============================================================================ */

static void sds_nop_call_and_params(IRSSAOptCtx *ctx, int call_idx, int call_id)
{
  TCCIRState *ir = ctx->ir;
  for (int j = call_idx - 1; j >= 0; j--) {
    IRQuadCompact *pq = &ir->compact_instructions[j];
    if (pq->op != TCCIR_OP_FUNCPARAMVAL && pq->op != TCCIR_OP_FUNCPARAMVOID)
      continue;
    if (TCCIR_DECODE_CALL_ID((uint32_t)tcc_ir_op_src2_imm(ir, pq)) == call_id)
      ssa_opt_nop_instr(ctx, j);
  }
  ssa_opt_nop_instr(ctx, call_idx);
}

static void sds_transfer_phis_at_instr(const SdsState *s, int i, uint32_t *live)
{
  if (!s->instr_ssa_blk || s->nactive_ptr_roots <= 0)
    return;
  for (int sb = s->instr_ssa_blk[i]; sb >= 0; sb = s->ssa_blk_next[sb]) {
    for (IRPhiNode *phi = s->ctx->ssa->block_phis[sb]; phi; phi = phi->next) {
      int32_t dvr = phi->dest_vreg;
      if (dvr < 0 || TCCIR_DECODE_VREG_TYPE(dvr) != TCCIR_VREG_TYPE_TEMP)
        continue;
      for (int k = 0; k < s->nactive_ptr_roots; k++) {
        int r = s->active_ptr_roots[k];
        if (s->roots[r].id == dvr || s->roots[r].idx_vr == dvr)
          sds_root_set_all(&s->roots[r], live);
      }
    }
  }
}

static int sds_transfer_instr_body(SdsState *s, int i, uint32_t *live, int do_delete)
{
  TCCIRState *ir = s->ir;
  IRQuadCompact *q = &ir->compact_instructions[i];
  if (q->op == TCCIR_OP_NOP)
    return 0;

  /* Skip side-effect-free definitions of unused TEMPs so dead loads don't keep stores alive. */
  if (!ssa_opt_has_side_effects(q->op) && irop_config[q->op].has_dest &&
      !tcc_ir_instr_access_is_volatile(ir, q)) {
    IROperand d = tcc_ir_op_get_dest(ir, q);
    int32_t dvr = irop_get_vreg(d);
    if (dvr >= 0 && !d.is_lval && TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP &&
        !sl_temp_has_live_uses(s->ctx, dvr))
      return 0;
  }

  int cand_id = s->instr_cand[i];
  if (cand_id >= 0) {
    const SdsCand *c = &s->cands[cand_id];
    const SdsRoot *rt = &s->roots[c->root_idx];
    /* An escaped frame object can only die if ALL bits remain 0 and no unknown
     * reader follows; tame frame, global, and ptr roots use exact bit checks. */
    int is_live = sds_root_any_live(rt, c->lo, c->hi, c->dynamic_off, live);
    if (!is_live && do_delete) {
      if (c->kind == SDS_CAND_CALL)
        sds_nop_call_and_params(s->ctx, i, c->call_id);
      else
        ssa_opt_nop_instr(s->ctx, i);
      return 1;
    }
    if (!c->dynamic_off)
      sds_root_clear_covered(rt, c->lo, c->hi, live);
  } else {
    /* Defining a TEMP invalidates any SDS_ROOT_PTR keyed on that TEMP (e.g. across loop backedges). */
    if (irop_config[q->op].has_dest && q->op != TCCIR_OP_STORE_INDEXED &&
        q->op != TCCIR_OP_STORE_POSTINC) {
      IROperand d = tcc_ir_op_get_dest(ir, q);
      int32_t dvr = irop_get_vreg(d);
      if (dvr >= 0 && irop_dest_defines_vreg(d) &&
          TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP) {
        for (int k = 0; k < s->nactive_ptr_roots; k++) {
          int r = s->active_ptr_roots[k];
          if (s->roots[r].id == dvr || s->roots[r].idx_vr == dvr)
            sds_root_set_all(&s->roots[r], live);
        }
      }
    }

    /* Non-deletable covering writes (e.g. whole-VAR or whole-PARAM register defs) still KILL! */
    if (irop_config[q->op].has_dest && q->op != TCCIR_OP_STORE_INDEXED &&
        q->op != TCCIR_OP_STORE_POSTINC && q->op != TCCIR_OP_FUNCCALLVAL &&
        !tcc_ir_instr_access_is_volatile(ir, q)) {
      IROperand d = tcc_ir_op_get_dest(ir, q);
      int32_t dvr = irop_get_vreg(d);
      if (dvr >= 0 && irop_dest_defines_vreg(d) && !irop_is_llocal(d)) {
        int vt = TCCIR_DECODE_VREG_TYPE(dvr);
        int vp = TCCIR_DECODE_VREG_POSITION(dvr);
        int w = sds_op_byte_width(d);
        if (vt == TCCIR_VREG_TYPE_VAR && vp >= 0 && vp < s->nvar) {
          int r = s->var_to_root[vp];
          if (r >= 0 && w >= (int)s->roots[r].obj_hi)
            sds_root_clear_covered(&s->roots[r], 0, w, live);
        } else if (vt == TCCIR_VREG_TYPE_PARAM && vp >= 0 && vp < s->nparam) {
          int r = s->param_to_root[vp];
          if (r >= 0 && w >= (int)s->roots[r].obj_hi)
            sds_root_clear_covered(&s->roots[r], 0, w, live);
        }
      }
    }
    /* An unresolvable pointer store may fault or alias globals (keep global stores conservative). */
    if (q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_STORE_INDEXED ||
        q->op == TCCIR_OP_STORE_POSTINC) {
      IROperand d = tcc_ir_op_get_dest(ir, q);
      if (q->op != TCCIR_OP_STORE || d.is_lval) {
        int r = -1;
        int64_t lo = 0, hi = 0;
        int cls = (q->op == TCCIR_OP_STORE)
                      ? sds_classify_lval_op(s, d, irop_get_btype(d), d.is_complex, &r, &lo, &hi)
                      : (q->op == TCCIR_OP_STORE_INDEXED
                             ? sds_classify_indexed(s, q, 1, &r, &lo, &hi)
                             : -1);
        if (cls < 0 || tcc_ir_instr_access_is_volatile(ir, q))
          sds_or_bits(live, s->mask_globals, s->nwords);
      }
    }
  }

  /* Special memory ops & calls */
  if (q->op == TCCIR_OP_BLOCK_COPY) {
    IROperand src = tcc_ir_op_get_src1(ir, q);
    IROperand sz_op = tcc_ir_op_get_src2(ir, q);
    int sz = (irop_get_tag(sz_op) == IROP_TAG_IMM32) ? (int)irop_get_imm64_ex(ir, sz_op) : 0;
    int r = -1;
    int64_t lo = 0, hi = 0;
    int cls = sds_classify_lval_op(s, src, IROP_BTYPE_INT8, 0, &r, &lo, &hi);
    if (cls == 2 && sz > 0)
      sds_gen_classified_read(s, 2, r, lo, lo + sz, 0, live);
    else
      sds_gen_classified_read(s, cls > 0 ? 1 : -1, r, 0, 0, 0, live);
    return 0;
  }

  if (q->op == TCCIR_OP_FUNCCALLVAL || q->op == TCCIR_OP_FUNCCALLVOID) {
    Sym *callee = tcc_ir_op_src1_sym(ir, q);
    const char *hname = callee ? ir_opt_helper_table_name(callee) : NULL;
    int cid = TCCIR_DECODE_CALL_ID((uint32_t)tcc_ir_op_src2_imm(ir, q));
    int ms_sz_idx = -1, ms_fill_idx = -1;

    if (hname && ir_opt_memset_params(hname, &ms_sz_idx, &ms_fill_idx)) {
      /* memset writes PARAM0 only (already handled if candidate); reads no memory. */
    } else if (hname && ir_opt_is_memcpy_or_memmove_name(hname)) {
      IROperand p1, psz;
      int sz = (ir_opt_get_call_param_operand(ir, i, 2, &psz) &&
                irop_get_tag(psz) == IROP_TAG_IMM32)
                   ? (int)irop_get_imm64_ex(ir, psz)
                   : -1;
      if (ir_opt_get_call_param_operand(ir, i, 1, &p1)) {
        int64_t foff = 0;
        int fr = sds_addr_operand_root(s, p1, &foff);
        if (fr >= 0) {
          if (sz > 0)
            sds_gen_classified_read(s, 2, fr, foff, foff + sz, 0, live);
          else
            sds_gen_classified_read(s, 1, fr, 0, 0, 0, live);
        } else if (irop_is_sym(p1) && !irop_is_local(p1) && !p1.is_lval) {
          IRPoolSymref *sr = irop_get_symref_ex(ir, p1);
          if (sr && sr->sym) {
            int64_t goff = sr->addend;
            int gr = sds_get_global_root(s, sr->sym, &goff);
            if (gr >= 0 && sz > 0)
              sds_gen_classified_read(s, 2, gr, goff, goff + sz, 0, live);
            else
              sds_gen_classified_read(s, 1, gr, 0, 0, 0, live);
          }
        } else {
          int32_t pvr = irop_get_vreg(p1);
          int r = -1;
          int64_t poff = 0;
          if (pvr >= 0 && sds_resolve_ptr_exact(s, pvr, &r, &poff)) {
            if (sz > 0)
              sds_gen_classified_read(s, 2, r, poff, poff + sz, 0, live);
            else
              sds_gen_classified_read(s, 1, r, 0, 0, 0, live);
          } else {
            int *pt = sds_pt_slot(s, pvr);
            if (pt && *pt >= 0)
              sds_gen_classified_read(s, 1, *pt, 0, 0, 0, live);
            else
              sds_gen_unknown_read(s, pt && *pt == SDS_PT_EXT, live);
          }
        }
      } else {
        sds_gen_unknown_read(s, 0, live);
      }
    } else if (hname && (tcc_ir_is_pure_aeabi(hname) || ir_opt_is_pure_helper_name(hname))) {
      /* Pure scalar value helpers read no memory. */
    } else if (callee && (callee->f.func_const ||
                          (callee->type.ref && callee->type.ref->f.func_const))) {
      /* __attribute__((const)) reads no memory. */
    } else {
      /* General / pure / pure_via_sret call: may read globals, ptrs, escaped frames, and yf args. */
      sds_gen_unknown_read(s, 0, live);

      if (ir->yf_calls) {
        for (int j = i - 1; j >= 0; j--) {
          IRQuadCompact *pq = &ir->compact_instructions[j];
          if (pq->op != TCCIR_OP_FUNCPARAMVAL && pq->op != TCCIR_OP_FUNCPARAMVOID)
            continue;
          uint32_t enc = (uint32_t)tcc_ir_op_src2_imm(ir, pq);
          int ro = 0;
          if (TCCIR_DECODE_CALL_ID(enc) != cid ||
              !tcc_ir_yf_param(ir, cid, TCCIR_DECODE_PARAM_IDX(enc), &ro))
            continue;
          IROperand a = tcc_ir_op_get_src1(ir, pq);
          int ar = sds_value_pt(s, a);
          if (ar >= 0)
            sds_root_set_all(&s->roots[ar], live);
        }
      }

      /* FuncWriteSummary: callee must-writes [base_off + rel] BEFORE reading it! */
      FuncWriteSummary *fws = callee ? fws_lookup(callee) : NULL;
      if (fws) {
        int call_argc = TCCIR_DECODE_CALL_ARGC(tcc_ir_op_src2_imm(ir, q));
        for (int pi = 0; pi < fws->num_params; pi++) {
          FwsParamSummary *ps = &fws->params[pi];
          IROperand pop;
          if (!ir_opt_get_call_param_operand(ir, i, ps->param_idx, &pop))
            continue;
          int fr = -1;
          int64_t base_off = 0;
          int got = 0;
          int afr = sds_addr_operand_root(s, pop, &base_off);
          if (afr >= 0) {
            fr = afr;
            got = 1;
          } else if (!pop.is_lval && irop_get_vreg(pop) >= 0 &&
                     sds_resolve_ptr_exact(s, irop_get_vreg(pop), &fr, &base_off) &&
                     fr >= 0 && sds_is_frame_kind(s->roots[fr].kind)) {
            got = 1;
          }
          if (!got || fr < 0 || !sds_is_frame_kind(s->roots[fr].kind))
            continue;
          /* Refuse if another argument of the same call may alias this frame object. */
          int aliased = 0;
          for (int aj = 0; aj < call_argc && !aliased; aj++) {
            if (aj == ps->param_idx)
              continue;
            IROperand other;
            if (!ir_opt_get_call_param_operand(ir, i, aj, &other))
              continue;
            int op_pt = sds_value_pt(s, other);
            if (op_pt == fr || op_pt == SDS_PT_AMBIG)
              aliased = 1;
          }
          if (aliased)
            continue;
          const SdsRoot *rt = &s->roots[fr];
          for (int b = 0; b < rt->bit_count; b++) {
            int64_t rel_lo = rt->pts[b] - base_off;
            int64_t rel_sz = rt->pts[b + 1] - rt->pts[b];
            if (rel_lo >= 0 && rel_sz > 0 && rel_lo + rel_sz <= FWS_MAX_BYTES &&
                fws_range_fully_set(ps, (int)rel_lo, (int)rel_sz))
              SDS_CLR(live, rt->bit_base + b);
          }
        }
      }
    }
    /* Indirect call function pointer operand read (if lval). */
    IROperand fn_op = tcc_ir_op_get_src1(ir, q);
    if (fn_op.is_lval) {
      int r = -1;
      int64_t lo = 0, hi = 0;
      int cls = sds_classify_lval_op(s, fn_op, irop_get_btype(fn_op), 0, &r, &lo, &hi);
      sds_gen_classified_read(s, cls, r, lo, hi, 0, live);
    }
    return 0;
  }

  if (q->op == TCCIR_OP_INLINE_ASM || q->op == TCCIR_OP_ASM_INPUT ||
      q->op == TCCIR_OP_ASM_OUTPUT) {
    sds_gen_unknown_read(s, 0, live);
  }

  /* Indexed loads */
  if (q->op == TCCIR_OP_LOAD_INDEXED || q->op == TCCIR_OP_LOAD_POSTINC) {
    int r = -1;
    int64_t lo = 0, hi = 0;
    int cls = (q->op == TCCIR_OP_LOAD_INDEXED)
                  ? sds_classify_indexed(s, q, 0, &r, &lo, &hi)
                  : -1;
    IROperand base = tcc_ir_op_get_src1(ir, q);
    int *pt = sds_pt_slot(s, irop_get_vreg(base));
    if (cls < 0 && pt && *pt >= 0) {
      r = *pt;
      cls = 1;
    }
    sds_gen_classified_read(s, cls, r, lo, hi, pt && *pt == SDS_PT_EXT, live);
  }

  /* Source operand sweep (lval memory reads + plain reads of tracked VAR/PARAM). */
  IROperand src_ops[3];
  int nops = dce_collect_src_ops(ir, q, src_ops);
  for (int oi = 0; oi < nops; oi++) {
    IROperand op = src_ops[oi];
    if ((q->op == TCCIR_OP_LOAD_INDEXED || q->op == TCCIR_OP_LOAD_POSTINC) && oi == 0 && !op.is_lval)
      continue; /* base pointer handled above */

    if (op.is_lval) {
      int width_bt = (q->op == TCCIR_OP_LOAD && oi == 0)
                         ? tcc_ir_op_dest_btype(ir, q)
                         : irop_get_btype(op);
      int r = -1;
      int64_t lo = 0, hi = 0;
      int cls = sds_classify_lval_op(s, op, width_bt, op.is_complex, &r, &lo, &hi);
      int *pt = sds_pt_slot(s, irop_get_vreg(op));
      sds_gen_classified_read(s, cls, r, lo, hi, pt && *pt == SDS_PT_EXT, live);
      if (irop_is_vreg_value(op) || irop_get_vreg(op) < 0)
        continue;
      /* Fall through for pointer dereferences `*V` / `*P` so `V`/`P` itself is marked live! */
    }

    /* Plain register read of an address-taken VAR/PARAM reads its home slot! */
    int32_t vr = irop_get_vreg(op);
    if (vr >= 0 && !(q->op == TCCIR_OP_LEA && oi == 0) &&
        !(irop_is_local(op) && !op.is_lval)) {
      int vt = TCCIR_DECODE_VREG_TYPE(vr);
      int vp = TCCIR_DECODE_VREG_POSITION(vr);
      if (vt == TCCIR_VREG_TYPE_VAR && vp >= 0 && vp < s->nvar) {
        int r = s->var_to_root[vp];
        if (r >= 0)
          sds_root_set_all(&s->roots[r], live);
      } else if (vt == TCCIR_VREG_TYPE_PARAM && vp >= 0 && vp < s->nparam) {
        int r = s->param_to_root[vp];
        if (r >= 0)
          sds_root_set_all(&s->roots[r], live);
      }
    }
  }

  /* Dest-side read when dest is a pointer VAR/PARAM read by value (e.g. `*V = x`). */
  if (irop_config[q->op].has_dest &&
      (q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_STORE_INDEXED ||
       q->op == TCCIR_OP_STORE_POSTINC)) {
    IROperand d = tcc_ir_op_get_dest(ir, q);
    int32_t dvr = irop_get_vreg(d);
    if (dvr >= 0 && !irop_is_local(d) &&
        (q->op != TCCIR_OP_STORE || d.is_lval)) {
      int vt = TCCIR_DECODE_VREG_TYPE(dvr);
      int vp = TCCIR_DECODE_VREG_POSITION(dvr);
      if (vt == TCCIR_VREG_TYPE_VAR && vp >= 0 && vp < s->nvar) {
        int r = s->var_to_root[vp];
        if (r >= 0)
          sds_root_set_all(&s->roots[r], live);
      } else if (vt == TCCIR_VREG_TYPE_PARAM && vp >= 0 && vp < s->nparam) {
        int r = s->param_to_root[vp];
        if (r >= 0)
          sds_root_set_all(&s->roots[r], live);
      }
    }
  }

  return 0;
}

static int sds_transfer_instr(SdsState *s, int i, uint32_t *live, int do_delete)
{
  int ch = sds_transfer_instr_body(s, i, live, do_delete);
  sds_transfer_phis_at_instr(s, i, live);
  return ch;
}

/* ============================================================================
 * One Full Round of Unified Backward Dead-Store Analysis + Elimination
 * ============================================================================ */

static int sds_run_one_round(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  int n = ir->next_instruction_index;
  if (n <= 0)
    return 0;

  int has_write = 0;
  for (int i = 0; i < n; i++) {
    switch (ir->compact_instructions[i].op) {
    case TCCIR_OP_IJUMP:
    case TCCIR_OP_SETJMP:
    case TCCIR_OP_NL_SETJMP:
    case TCCIR_OP_LONGJMP:
    case TCCIR_OP_NL_LONGJMP:
    case TCCIR_OP_BUILTIN_APPLY_ARGS:
    case TCCIR_OP_BUILTIN_APPLY:
    case TCCIR_OP_BUILTIN_RETURN:
      return 0;
    case TCCIR_OP_STORE:
    case TCCIR_OP_STORE_INDEXED:
    case TCCIR_OP_STORE_POSTINC:
    case TCCIR_OP_BLOCK_COPY:
    case TCCIR_OP_FUNCCALLVAL:
    case TCCIR_OP_FUNCCALLVOID:
      has_write = 1;
      break;
    default:
      break;
    }
  }
  if (!has_write)
    return 0;

  IRCFG *cfg = NULL;
  SdsState s;
  memset(&s, 0, sizeof(s));
  s.ctx = ctx;
  s.ir = ir;
  s.allow_frame = !ir->has_static_chain && ir->captured_count == 0 &&
                  !dce_has_chain_op(ir) && !tcc_ir_frame_shared_with_nested(ir);

  int max_t = ir->next_temporary_variable > ctx->vinfo_cap
                  ? ir->next_temporary_variable
                  : ctx->vinfo_cap;
  int max_v = ir->next_local_variable;
  int max_p = ir->next_parameter;

  if (ctx->ssa && ctx->ssa->next_ssa_vreg >= 0 &&
      TCCIR_DECODE_VREG_TYPE(ctx->ssa->next_ssa_vreg) == TCCIR_VREG_TYPE_TEMP) {
    int np = TCCIR_DECODE_VREG_POSITION(ctx->ssa->next_ssa_vreg) + 1;
    if (np > max_t)
      max_t = np;
  }

  for (int i = 0; i < n; i++) {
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
    if (tcc_ir_op_has_value_slot3(q->op))
      ops[nops++] = tcc_ir_op_get_accum(ir, q);
    for (int k = 0; k < nops; k++) {
      IROperand op = ops[k];
      if (s.allow_frame && irop_is_local(op) &&
          !irop_is_llocal(op) && !op.is_param && irop_get_vreg(op) < 0 &&
          irop_get_tag(op) == IROP_TAG_STACKOFF) {
        int32_t soff = irop_get_stack_offset(op);
        if ((int64_t)soff - 64 < s.unlisted_lo)
          s.unlisted_lo = (int64_t)soff - 64;
        if ((int64_t)soff + 64 > s.unlisted_hi)
          s.unlisted_hi = (int64_t)soff + 64;
      }
      int32_t vr = irop_get_vreg(op);
      if (vr < 0)
        continue;
      int vt = TCCIR_DECODE_VREG_TYPE(vr);
      int vp = TCCIR_DECODE_VREG_POSITION(vr) + 1;
      if (vt == TCCIR_VREG_TYPE_TEMP && vp > max_t) max_t = vp;
      else if (vt == TCCIR_VREG_TYPE_VAR && vp > max_v) max_v = vp;
      else if (vt == TCCIR_VREG_TYPE_PARAM && vp > max_p) max_p = vp;
    }
  }
  if (ctx->ssa && ctx->ssa->block_phis) {
    for (int b = 0; b < ctx->ssa->cfg->num_blocks; b++) {
      for (IRPhiNode *phi = ctx->ssa->block_phis[b]; phi; phi = phi->next) {
        int32_t rvr = phi->dest_vreg;
        if (rvr >= 0 && TCCIR_DECODE_VREG_TYPE(rvr) == TCCIR_VREG_TYPE_TEMP) {
          int vp = TCCIR_DECODE_VREG_POSITION(rvr) + 1;
          if (vp > max_t) max_t = vp;
        }
        for (int k = 0; k < phi->num_operands; k++) {
          int32_t ovr = phi->operands[k].vreg;
          if (ovr < 0) continue;
          int vt = TCCIR_DECODE_VREG_TYPE(ovr);
          int vp = TCCIR_DECODE_VREG_POSITION(ovr) + 1;
          if (vt == TCCIR_VREG_TYPE_TEMP && vp > max_t) max_t = vp;
          else if (vt == TCCIR_VREG_TYPE_VAR && vp > max_v) max_v = vp;
          else if (vt == TCCIR_VREG_TYPE_PARAM && vp > max_p) max_p = vp;
        }
      }
    }
  }

  s.ntmp = max_t > 0 ? max_t : 1;
  s.nvar = max_v > 0 ? max_v : 1;
  s.nparam = max_p > 0 ? max_p : 1;
  s.pt_tmp = tcc_malloc((size_t)s.ntmp * sizeof(int));
  s.pt_var = tcc_malloc((size_t)s.nvar * sizeof(int));
  s.pt_param = tcc_malloc((size_t)s.nparam * sizeof(int));
  s.var_to_root = tcc_malloc((size_t)s.nvar * sizeof(int));
  s.param_to_root = tcc_malloc((size_t)s.nparam * sizeof(int));
  s.unlisted_root = -1;
  s.param_redef = tcc_mallocz((size_t)s.nparam);
  s.param_has_addr = tcc_mallocz((size_t)s.nparam);
  s.instr_cand = tcc_malloc((size_t)n * sizeof(int));
  for (int i = 0; i < s.ntmp; i++) s.pt_tmp[i] = SDS_PT_UNSET;
  for (int i = 0; i < s.nvar; i++) { s.pt_var[i] = SDS_PT_UNSET; s.var_to_root[i] = -1; }
  for (int i = 0; i < s.nparam; i++) { s.pt_param[i] = SDS_PT_EXT; s.param_to_root[i] = -1; }
  for (int i = 0; i < n; i++) s.instr_cand[i] = -1;
  if (ctx->ssa && ctx->ssa->block_phis && ctx->ssa->cfg && ctx->ssa->cfg->num_blocks > 0) {
    int snb = ctx->ssa->cfg->num_blocks;
    s.instr_ssa_blk = tcc_malloc((size_t)n * sizeof(int));
    s.ssa_blk_next = tcc_malloc((size_t)snb * sizeof(int));
    for (int i = 0; i < n; i++)
      s.instr_ssa_blk[i] = -1;
    for (int sb = 0; sb < snb; sb++) {
      s.ssa_blk_next[sb] = -1;
      if (!ctx->ssa->block_phis[sb])
        continue;
      int pos = ctx->ssa->cfg->blocks[sb].start_idx;
      if (pos < 0)
        pos = 0;
      else if (pos >= n)
        pos = n - 1;
      s.ssa_blk_next[sb] = s.instr_ssa_blk[pos];
      s.instr_ssa_blk[pos] = sb;
    }
  }

  /* Scan parameter redefinitions and address-taken parameters. */
  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    if (irop_config[q->op].has_dest && q->op != TCCIR_OP_STORE_INDEXED &&
        q->op != TCCIR_OP_STORE_POSTINC) {
      IROperand d = tcc_ir_op_get_dest(ir, q);
      int32_t dvr = irop_get_vreg(d);
      if (dvr >= 0 && TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_PARAM &&
          irop_dest_defines_vreg(d)) {
        int vp = TCCIR_DECODE_VREG_POSITION(dvr);
        if (vp < s.nparam) {
          s.param_redef[vp] = 1;
          s.pt_param[vp] = SDS_PT_UNSET;
        }
      }
    }
    IROperand sops[3];
    int nops = dce_collect_src_ops(ir, q, sops);
    for (int k = 0; k < nops; k++) {
      int32_t vr = irop_get_vreg(sops[k]);
      if (vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_PARAM &&
          (q->op == TCCIR_OP_LEA || (irop_is_local(sops[k]) && !sops[k].is_lval))) {
        int vp = TCCIR_DECODE_VREG_POSITION(vr);
        if (vp < s.nparam)
          s.param_has_addr[vp] = 1;
      }
    }
  }
  for (int p = 0; p < s.nparam; p++)
    if (s.param_has_addr[p] ||
        tcc_ir_vreg_flag_addrtaken_get(ir, TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_PARAM, p)))
      s.pt_param[p] = SDS_PT_AMBIG;

  /* Propagate points-to facts across PHIs and instructions to fixpoint. */
  for (int changed = 1; changed;) {
    changed = 0;
    if (ctx->ssa && ctx->ssa->block_phis) {
      int ssa_nb = ctx->ssa->cfg ? ctx->ssa->cfg->num_blocks : 0;
      for (int b = 0; b < ssa_nb; b++) {
        for (IRPhiNode *phi = ctx->ssa->block_phis[b]; phi; phi = phi->next) {
          int *dst = sds_pt_slot(&s, phi->dest_vreg);
          if (!dst)
            continue;
          for (int k = 0; k < phi->num_operands; k++) {
            int *src = sds_pt_slot(&s, phi->operands[k].vreg);
            changed |= sds_pt_join(&s, dst, src ? *src : SDS_PT_AMBIG);
          }
        }
      }
    }
    for (int i = 0; i < n; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest ||
          q->op == TCCIR_OP_STORE_INDEXED)
        continue;
      if (q->op == TCCIR_OP_STORE_POSTINC)
        continue;
      IROperand d = tcc_ir_op_get_dest(ir, q);
      if (!irop_dest_defines_vreg(d))
        continue;
      int *dst = sds_pt_slot(&s, irop_get_vreg(d));
      if (!dst)
        continue;

      int val = SDS_PT_AMBIG;
      if (q->op == TCCIR_OP_LEA) {
        IROperand s1 = tcc_ir_op_get_src1(ir, q);
        int32_t svr = irop_get_vreg(s1);
        if (svr >= 0 && TCCIR_DECODE_VREG_TYPE(svr) == TCCIR_VREG_TYPE_VAR && !irop_is_llocal(s1))
          val = sds_get_var_root(&s, TCCIR_DECODE_VREG_POSITION(svr));
        else if (svr >= 0 && TCCIR_DECODE_VREG_TYPE(svr) == TCCIR_VREG_TYPE_PARAM && !irop_is_llocal(s1))
          val = sds_get_param_root(&s, TCCIR_DECODE_VREG_POSITION(svr));
        else
          val = sds_addr_operand_root(&s, s1, NULL);
        if (val < 0 && val != SDS_PT_EXT)
          val = SDS_PT_AMBIG;
      } else if (q->op == TCCIR_OP_ASSIGN || q->op == TCCIR_OP_STORE ||
                 (q->op == TCCIR_OP_LOAD &&
                  (!tcc_ir_op_get_src1(ir, q).is_lval || irop_is_vreg_value(tcc_ir_op_get_src1(ir, q))))) {
        val = sds_value_pt(&s, tcc_ir_op_get_src1(ir, q));
      } else if (q->op == TCCIR_OP_ADD || q->op == TCCIR_OP_SUB) {
        int p1 = sds_value_pt(&s, tcc_ir_op_get_src1(ir, q));
        int p2 = sds_value_pt(&s, tcc_ir_op_get_src2(ir, q));
        if (p1 >= 0 && p2 == SDS_PT_UNSET)
          val = p1;
        else if (q->op == TCCIR_OP_ADD && p2 >= 0 && p1 == SDS_PT_UNSET)
          val = p2;
        else if (p1 == SDS_PT_EXT && (p2 == SDS_PT_UNSET || p2 == SDS_PT_EXT))
          val = SDS_PT_EXT;
        else if (q->op == TCCIR_OP_ADD && p2 == SDS_PT_EXT && p1 == SDS_PT_UNSET)
          val = SDS_PT_EXT;
        else if (p1 == SDS_PT_UNSET && p2 == SDS_PT_UNSET)
          val = SDS_PT_UNSET;
        else {
          if (p1 >= 0) sds_escape_root(&s, p1);
          if (p2 >= 0) sds_escape_root(&s, p2);
          val = SDS_PT_AMBIG;
        }
      } else if (q->op == TCCIR_OP_SELECT) {
        changed |= sds_pt_join(&s, dst, sds_value_pt(&s, tcc_ir_op_get_src1(ir, q)));
        changed |= sds_pt_join(&s, dst, sds_value_pt(&s, tcc_ir_op_get_src2(ir, q)));
        continue;
      } else if (q->op == TCCIR_OP_FUNCCALLVAL) {
        Sym *callee = tcc_ir_op_src1_sym(ir, q);
        const char *hname = callee ? ir_opt_helper_table_name(callee) : NULL;
        int ms1, ms2;
        IROperand p0;
        if (hname && (ir_opt_memset_params(hname, &ms1, &ms2) ||
                      ir_opt_is_memcpy_or_memmove_name(hname)) &&
            ir_opt_get_call_param_operand(ir, i, 0, &p0))
          val = sds_value_pt(&s, p0);
      } else if (!ir_op_has(q->op, IR_HZ_MEM_READ | IR_HZ_CALL | IR_HZ_ASM) &&
                 q->op != TCCIR_OP_LOAD) {
        /* Integer arithmetic / comparison / bitwise result is not an address. */
        IROperand sops[3];
        int nops = dce_collect_src_ops(ir, q, sops);
        int any_frame = 0;
        for (int k = 0; k < nops; k++) {
          int pk = sds_value_pt(&s, sops[k]);
          if (pk >= 0) {
            sds_escape_root(&s, pk);
            any_frame = 1;
          }
        }
        val = any_frame ? SDS_PT_AMBIG : SDS_PT_UNSET;
      }
      changed |= sds_pt_join(&s, dst, val);
    }
  }

  /* Escape scan: classify every live use of a frame-object pointer. */
  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;

    /* Ignore dead side-effect-free TEMP definitions. */
    if (!ssa_opt_has_side_effects(q->op) && irop_config[q->op].has_dest &&
        !tcc_ir_instr_access_is_volatile(ir, q)) {
      IROperand d = tcc_ir_op_get_dest(ir, q);
      int32_t dvr = irop_get_vreg(d);
      if (dvr >= 0 && !d.is_lval && TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP &&
          !sl_temp_has_live_uses(ctx, dvr))
        continue;
    }

    /* Check source uses */
    IROperand sops[3];
    int nops = dce_collect_src_ops(ir, q, sops);
    for (int oi = 0; oi < nops; oi++) {
      IROperand op = sops[oi];
      int r = -1;
      if (q->op == TCCIR_OP_LEA && oi == 0) {
        int32_t svr = irop_get_vreg(op);
        if (svr >= 0 && TCCIR_DECODE_VREG_TYPE(svr) == TCCIR_VREG_TYPE_VAR)
          r = sds_get_var_root(&s, TCCIR_DECODE_VREG_POSITION(svr));
        else if (svr >= 0 && TCCIR_DECODE_VREG_TYPE(svr) == TCCIR_VREG_TYPE_PARAM)
          r = sds_get_param_root(&s, TCCIR_DECODE_VREG_POSITION(svr));
        else
          r = sds_addr_operand_root(&s, op, NULL);
      } else if (!op.is_lval || irop_is_vreg_value(op)) {
        r = sds_value_pt(&s, op);
      } else {
        /* op.is_lval: dereference read through pointer does NOT escape the pointer! */
        if (tcc_ir_access_is_volatile(ir, op)) {
          int32_t pvr = irop_get_vreg(op);
          int *pt = sds_pt_slot(&s, pvr);
          if (pt && *pt >= 0)
            sds_escape_root(&s, *pt);
        }
        continue;
      }
      if (r < 0)
        continue;

      /* Tame propagation into a tracked TEMP or private non-addrtaken VAR */
      int tame = 0;
      if ((q->op == TCCIR_OP_LEA || q->op == TCCIR_OP_ASSIGN ||
           (q->op == TCCIR_OP_STORE && irop_dest_defines_vreg(tcc_ir_op_get_dest(ir, q))) ||
           (q->op == TCCIR_OP_LOAD && (!op.is_lval || irop_is_vreg_value(op))) ||
           q->op == TCCIR_OP_SELECT || q->op == TCCIR_OP_ADD || q->op == TCCIR_OP_SUB) &&
          irop_config[q->op].has_dest) {
        IROperand d = tcc_ir_op_get_dest(ir, q);
        int32_t dvr = irop_get_vreg(d);
        if (dvr >= 0 && irop_dest_defines_vreg(d)) {
          int dvt = TCCIR_DECODE_VREG_TYPE(dvr);
          int *dpt = sds_pt_slot(&s, dvr);
          if (dpt && *dpt == r &&
              (dvt == TCCIR_VREG_TYPE_TEMP ||
               (dvt == TCCIR_VREG_TYPE_VAR && !tcc_ir_vreg_flag_addrtaken_get(ir, dvr))))
            tame = 1;
        }
      } else if (q->op == TCCIR_OP_CMP || q->op == TCCIR_OP_TEST_ZERO) {
        tame = 1;
      } else if ((q->op == TCCIR_OP_LOAD_INDEXED || q->op == TCCIR_OP_LOAD_POSTINC) && oi == 0) {
        tame = !tcc_ir_instr_access_is_volatile(ir, q);
      } else if ((q->op == TCCIR_OP_FUNCPARAMVAL || q->op == TCCIR_OP_FUNCPARAMVOID) && oi == 0) {
        uint32_t enc = (uint32_t)tcc_ir_op_src2_imm(ir, q);
        int cid = TCCIR_DECODE_CALL_ID(enc);
        int pidx = TCCIR_DECODE_PARAM_IDX(enc);
        int call_idx = sds_find_call_for_cid(ir, i, cid);
        if (call_idx >= 0) {
          IRQuadCompact *cq = &ir->compact_instructions[call_idx];
          Sym *callee = tcc_ir_op_src1_sym(ir, cq);
          const char *hname = callee ? ir_opt_helper_table_name(callee) : NULL;
          int ms1, ms2, ro = 0;
          if (hname && ir_opt_memset_params(hname, &ms1, &ms2) && pidx == 0 &&
              !sds_writecall_is_volatile(ir, call_idx, op)) {
            tame = 1;
          } else if (hname && ir_opt_is_memcpy_or_memmove_name(hname) &&
                     (pidx == 0 || pidx == 1) &&
                     !sds_writecall_is_volatile(ir, call_idx, op)) {
            tame = 1;
          } else if (callee && callee->a.pure_via_sret && pidx == 0 &&
                     sds_call_result_is_unused(&s, call_idx)) {
            tame = 1;
          } else if (ir->yf_calls && tcc_ir_yf_param(ir, cid, pidx, &ro)) {
            tame = 1;
          }
        }
      }

      if (!tame)
        sds_escape_root(&s, r);
    }

    /* Check dest pointer uses (volatile store escapes/forces live). */
    if (irop_config[q->op].has_dest &&
        (q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_STORE_INDEXED ||
         q->op == TCCIR_OP_STORE_POSTINC || q->op == TCCIR_OP_ASM_OUTPUT)) {
      IROperand d = tcc_ir_op_get_dest(ir, q);
      int *pt = sds_pt_slot(&s, irop_get_vreg(d));
      if (pt && *pt >= 0 &&
          (q->op == TCCIR_OP_ASM_OUTPUT || tcc_ir_instr_access_is_volatile(ir, q)))
        sds_escape_root(&s, *pt);
    }
  }

  /* Collect candidate dead stores/writes AND note exact read spans so bit splits are exact. */
  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;

    int volatile_q = dce_instr_reads_volatile(ir, q) || tcc_ir_instr_access_is_volatile(ir, q);

    /* 1. Plain STORE & STORE_INDEXED & STORE_POSTINC */
    if ((q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_STORE_INDEXED ||
         q->op == TCCIR_OP_STORE_POSTINC) && !volatile_q) {
      IROperand d = tcc_ir_op_get_dest(ir, q);
      if (q->op == TCCIR_OP_STORE && d.is_lval) {
        int r = -1;
        int64_t lo = 0, hi = 0;
        int cls = sds_classify_lval_op(&s, d, irop_get_btype(d), d.is_complex, &r, &lo, &hi);
        if (r >= 0) {
          int ok = 1;
          if (s.roots[r].kind == SDS_ROOT_GLOBAL &&
              s.roots[r].sym && (s.roots[r].sym->type.t & VT_VOLATILE))
            ok = 0;
          if (s.roots[r].kind == SDS_ROOT_VAR) {
            IRLiveInterval *li = tcc_ir_get_live_interval(
                ir, TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_VAR, s.roots[r].id));
            if (li && li->is_volatile) ok = 0;
          }
          if (ok && cls == 2)
            sds_add_cand(&s, i, r, lo, hi, SDS_CAND_INSTR, 0, -1);
          else if (ok && cls == 1 &&
                   ((sds_is_frame_kind(s.roots[r].kind) && !s.roots[r].escaped) ||
                    (s.roots[r].kind == SDS_ROOT_GLOBAL && s.roots[r].tu_dead_static)))
            sds_add_cand(&s, i, r, 0, 0, SDS_CAND_INSTR, 1, -1);
        }
      } else if (q->op == TCCIR_OP_STORE_INDEXED) {
        int r = -1;
        int64_t lo = 0, hi = 0;
        int cls = sds_classify_indexed(&s, q, 1, &r, &lo, &hi);
        if (r >= 0) {
          int ok = !(s.roots[r].kind == SDS_ROOT_GLOBAL &&
                     s.roots[r].sym && (s.roots[r].sym->type.t & VT_VOLATILE));
          if (ok && cls == 2)
            sds_add_cand(&s, i, r, lo, hi, SDS_CAND_INSTR, 0, -1);
          else if (ok && cls == 1 &&
                   ((sds_is_frame_kind(s.roots[r].kind) && !s.roots[r].escaped) ||
                    (s.roots[r].kind == SDS_ROOT_GLOBAL && s.roots[r].tu_dead_static)))
            sds_add_cand(&s, i, r, 0, 0, SDS_CAND_INSTR, 1, -1);
        }
      } else if (q->op == TCCIR_OP_STORE_POSTINC) {
        /* Only when the updated base register has no uses outside this postinc! */
        int32_t bvr = irop_get_vreg(d);
        int *pt = sds_pt_slot(&s, bvr);
        if (pt && *pt >= 0 &&
            ((sds_is_frame_kind(s.roots[*pt].kind) && !s.roots[*pt].escaped) ||
             (s.roots[*pt].kind == SDS_ROOT_GLOBAL && s.roots[*pt].tu_dead_static)) &&
            !sl_temp_has_live_uses(ctx, bvr))
          sds_add_cand(&s, i, *pt, 0, 0, SDS_CAND_INSTR, 1, -1);
      }
    }

    /* 2. Non-call ALU writes directly to a TEMP_LOCAL slot (`slot <- slot FADD x`) */
    if (!volatile_q && q->op != TCCIR_OP_STORE && q->op != TCCIR_OP_FUNCCALLVAL &&
        q->op != TCCIR_OP_FUNCCALLVOID && q->op != TCCIR_OP_BLOCK_COPY &&
        !ir_op_has(q->op, IR_HZ_BRANCH | IR_HZ_CALL | IR_HZ_ASM) &&
        irop_config[q->op].has_dest) {
      IROperand d = tcc_ir_op_get_dest(ir, q);
      int32_t dvr = irop_get_vreg(d);
      if (dvr <= -2 && dvr >= -9 && irop_is_local(d) && !irop_is_llocal(d) &&
          irop_get_tag(d) == IROP_TAG_STACKOFF) {
        int r = -1;
        int64_t lo = 0, hi = 0;
        if (sds_classify_lval_op(&s, d, irop_get_btype(d), d.is_complex, &r, &lo, &hi) == 2 &&
            r >= 0 && !s.roots[r].escaped)
          sds_add_cand(&s, i, r, lo, hi, SDS_CAND_INSTR, 0, -1);
      }
    }

    /* 3. BLOCK_COPY into a tame frame slot */
    if (q->op == TCCIR_OP_BLOCK_COPY && !volatile_q) {
      IROperand d = tcc_ir_op_get_dest(ir, q);
      IROperand sz_op = tcc_ir_op_get_src2(ir, q);
      int sz = (irop_get_tag(sz_op) == IROP_TAG_IMM32) ? (int)irop_get_imm64_ex(ir, sz_op) : 0;
      int r = -1;
      int64_t lo = 0, hi = 0;
      if (sz > 0 && sds_classify_lval_op(&s, d, IROP_BTYPE_INT8, 0, &r, &lo, &hi) == 2 &&
          r >= 0 && sds_is_frame_kind(s.roots[r].kind) && !s.roots[r].escaped)
        sds_add_cand(&s, i, r, lo, lo + sz, SDS_CAND_INSTR, 0, -1);
    }

    /* 4. Write-calls (memset/memcpy/memmove, pure_via_sret, tu_no_readers block-copy) */
    if ((q->op == TCCIR_OP_FUNCCALLVOID || q->op == TCCIR_OP_FUNCCALLVAL) &&
        sds_call_result_is_unused(&s, i)) {
      Sym *callee = tcc_ir_op_src1_sym(ir, q);
      const char *hname = callee ? ir_opt_helper_table_name(callee) : NULL;
      int cid = TCCIR_DECODE_CALL_ID((uint32_t)tcc_ir_op_src2_imm(ir, q));
      IROperand p0;
      int ms_sz_idx = -1, ms_fill_idx = -1;
      int is_memset = hname && ir_opt_memset_params(hname, &ms_sz_idx, &ms_fill_idx);
      int is_memcpy = !is_memset && hname && ir_opt_is_memcpy_or_memmove_name(hname);

      if ((is_memset || is_memcpy) && ir_opt_get_call_param_operand(ir, i, 0, &p0) &&
          !sds_writecall_is_volatile(ir, i, p0)) {
        int sz_idx = is_memset ? ms_sz_idx : 2;
        IROperand psz;
        int sz = (ir_opt_get_call_param_operand(ir, i, sz_idx, &psz) &&
                  irop_get_tag(psz) == IROP_TAG_IMM32)
                     ? (int)irop_get_imm64_ex(ir, psz)
                     : -1;
        int64_t foff = 0;
        int r = sds_addr_operand_root(&s, p0, &foff);
        int exact = (r >= 0);
        if (r < 0 && irop_is_sym(p0) && !irop_is_local(p0) && !p0.is_lval) {
          IRPoolSymref *sr = irop_get_symref_ex(ir, p0);
          if (sr && sr->sym) {
            foff = sr->addend;
            r = sds_get_global_root(&s, sr->sym, &foff);
            exact = (r >= 0);
          }
        }
        if (r < 0 && irop_get_vreg(p0) >= 0) {
          if (sds_resolve_ptr_exact(&s, irop_get_vreg(p0), &r, &foff))
            exact = 1;
          else {
            int *pt = sds_pt_slot(&s, irop_get_vreg(p0));
            if (pt && *pt >= 0) {
              r = *pt;
              exact = 0;
            }
          }
        }
        if (r >= 0 && ((sds_is_frame_kind(s.roots[r].kind) && !s.roots[r].escaped) ||
                       (s.roots[r].kind == SDS_ROOT_GLOBAL && s.roots[r].tu_dead_static))) {
          if (exact && sz > 0)
            sds_add_cand(&s, i, r, foff, foff + sz, SDS_CAND_CALL, 0, cid);
          else
            sds_add_cand(&s, i, r, 0, 0, SDS_CAND_CALL, 1, cid);
        }
      } else if (callee && callee->a.pure_via_sret &&
                 ir_opt_get_call_param_operand(ir, i, 0, &p0) &&
                 !tcc_ir_access_is_volatile(ir, p0)) {
        int64_t foff = 0;
        int r = sds_addr_operand_root(&s, p0, &foff);
        int exact = (r >= 0);
        if (r < 0 && irop_get_vreg(p0) >= 0 &&
            sds_resolve_ptr_exact(&s, irop_get_vreg(p0), &r, &foff))
          exact = 1;
        if (r >= 0 && sds_is_frame_kind(s.roots[r].kind) && !s.roots[r].escaped) {
          CType *ret_t = callee->type.ref ? &callee->type.ref->type : &callee->type;
          int al = 0;
          int sret_sz = type_size(ret_t, &al);
          sret_sz = sret_sz > 0 ? ((sret_sz + 3) & ~3) : 0;
          if (exact && sret_sz > 0 && ir->frame_obj_count > 0)
            sds_add_cand(&s, i, r, foff, foff + sret_sz, SDS_CAND_CALL, 0, cid);
          else
            sds_add_cand(&s, i, r, 0, 0, SDS_CAND_CALL, 1, cid);
        }
      }
    }

    /* Note exact read spans on already-known roots so bit splits cover partial reads. */
    if (q->op == TCCIR_OP_FUNCCALLVOID || q->op == TCCIR_OP_FUNCCALLVAL) {
      Sym *callee = tcc_ir_op_src1_sym(ir, q);
      const char *hname = callee ? ir_opt_helper_table_name(callee) : NULL;
      IROperand p1, psz;
      if (hname && ir_opt_is_memcpy_or_memmove_name(hname) &&
          ir_opt_get_call_param_operand(ir, i, 1, &p1) &&
          ir_opt_get_call_param_operand(ir, i, 2, &psz) &&
          irop_get_tag(psz) == IROP_TAG_IMM32) {
        int sz = (int)irop_get_imm64_ex(ir, psz);
        int64_t foff = 0;
        int r = sds_addr_operand_root(&s, p1, &foff);
        if (r < 0 && irop_get_vreg(p1) >= 0)
          sds_resolve_ptr_exact(&s, irop_get_vreg(p1), &r, &foff);
        if (sz > 0 && r >= 0)
          sds_note_read_span(&s, r, foff, foff + sz);
      }
    }
    if (q->op == TCCIR_OP_LOAD_INDEXED) {
      int r = -1;
      int64_t lo = 0, hi = 0;
      if (sds_classify_indexed(&s, q, 0, &r, &lo, &hi) == 2)
        sds_note_read_span(&s, r, lo, hi);
    } else if (q->op == TCCIR_OP_BLOCK_COPY) {
      IROperand src = tcc_ir_op_get_src1(ir, q);
      IROperand sz_op = tcc_ir_op_get_src2(ir, q);
      int sz = (irop_get_tag(sz_op) == IROP_TAG_IMM32) ? (int)irop_get_imm64_ex(ir, sz_op) : 0;
      int r = -1;
      int64_t lo = 0, hi = 0;
      if (sz > 0 && sds_classify_lval_op(&s, src, IROP_BTYPE_INT8, 0, &r, &lo, &hi) == 2)
        sds_note_read_span(&s, r, lo, lo + sz);
    }
    IROperand sops[3];
    int nops = dce_collect_src_ops(ir, q, sops);
    for (int oi = 0; oi < nops; oi++) {
      if (!sops[oi].is_lval)
        continue;
      int wbt = (q->op == TCCIR_OP_LOAD && oi == 0) ? tcc_ir_op_dest_btype(ir, q)
                                                    : irop_get_btype(sops[oi]);
      int r = -1;
      int64_t lo = 0, hi = 0;
      if (sds_classify_lval_op(&s, sops[oi], wbt, sops[oi].is_complex, &r, &lo, &hi) == 2)
        sds_note_read_span(&s, r, lo, hi);
    }
  }

  int changes = 0;
  if (s.ncands == 0)
    goto cleanup;

  /* Assign dense bit ranges to roots that have candidate stores (or feed masks). */
  s.nbits = 0;
  int nact_cand = 0;
  for (int r = 0; r < s.nroots; r++) {
    if (!s.roots[r].has_cand) {
      s.roots[r].bit_base = 0;
      s.roots[r].bit_count = 0;
      continue;
    }
    int bc = s.roots[r].npts >= 2 ? s.roots[r].npts - 1 : 0;
    if (bc <= 0 || s.nbits + bc > SDS_MAX_BITS) {
      /* Drop candidates for roots that exceed the bit cap. */
      s.roots[r].bit_base = 0;
      s.roots[r].bit_count = 0;
      continue;
    }
    s.roots[r].bit_base = s.nbits;
    s.roots[r].bit_count = bc;
    s.nbits += bc;
    nact_cand++;
  }
  if (s.nbits == 0)
    goto cleanup;

  s.active_ptr_roots = tcc_malloc((size_t)(nact_cand + 1) * sizeof(int));
  s.active_global_roots = tcc_malloc((size_t)(nact_cand + 1) * sizeof(int));
  s.active_frame_roots = tcc_malloc((size_t)(nact_cand + 1) * sizeof(int));
  s.nwords = (s.nbits + 31) / 32;
  for (int r = 0; r < s.nroots; r++) {
    const SdsRoot *rt = &s.roots[r];
    if (rt->bit_count <= 0)
      continue;
    if (rt->kind == SDS_ROOT_GLOBAL) {
      if (!rt->tu_dead_static) {
        s.active_global_roots[s.nactive_global_roots++] = r;
        sds_root_set_all(rt, s.mask_globals);
        sds_root_set_all(rt, s.mask_exit);
      }
    } else if (rt->kind == SDS_ROOT_PTR) {
      s.active_ptr_roots[s.nactive_ptr_roots++] = r;
      sds_root_set_all(rt, s.mask_ptrs);
      if (!rt->ptr_is_param)
        sds_root_set_all(rt, s.mask_ptrs_nonparam);
      sds_root_set_all(rt, s.mask_exit);
    } else if (sds_is_frame_kind(rt->kind)) {
      if (rt->kind == SDS_ROOT_FRAME && !rt->sym)
        s.active_frame_roots[s.nactive_frame_roots++] = r;
      if (rt->escaped)
        sds_root_set_all(rt, s.mask_escaped_frame);
      if (rt->may_ambig)
        sds_root_set_all(rt, s.mask_ambig_frame);
    }
  }

  size_t bmsz = (size_t)s.nwords * sizeof(uint32_t);
  int single_block = !ir->func_has_asm_goto && !ir->func_has_label_addr;
  if (single_block) {
    int last_real = n - 1;
    while (last_real >= 0 && ir->compact_instructions[last_real].op == TCCIR_OP_NOP)
      last_real--;
    for (int i = 0; i <= last_real; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->is_jump_target && i > 0) {
        single_block = 0;
        break;
      }
      if (q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF ||
          q->op == TCCIR_OP_IJUMP || q->op == TCCIR_OP_SWITCH_TABLE) {
        single_block = 0;
        break;
      }
      if (i < last_real &&
          (q->op == TCCIR_OP_RETURNVALUE || q->op == TCCIR_OP_RETURNVOID ||
           q->op == TCCIR_OP_TRAP ||
           ((q->op == TCCIR_OP_FUNCCALLVAL || q->op == TCCIR_OP_FUNCCALLVOID) &&
            tcc_ir_callee_is_noreturn(tcc_ir_op_src1_sym(ir, q))))) {
        single_block = 0;
        break;
      }
    }
  }
  if (single_block) {
    uint32_t live_buf[SDS_MAX_WORDS];
    memcpy(live_buf, s.mask_exit, bmsz);
    for (int i = n - 1; i >= 0; i--)
      changes += sds_transfer_instr(&s, i, live_buf, 1);
    goto cleanup;
  }

  /* Backward BFS from exit blocks (num_succs == 0) so dead-end infinite loops
   * preserve global/pointer stores at -O1 unless overwritten before the loop. */
  cfg = tcc_ir_cfg_build(ir);
  if (!cfg || cfg->num_blocks == 0)
    goto cleanup;
  s.cfg = cfg;
  int nb = cfg->num_blocks;
  uint8_t *can_exit = tcc_mallocz((size_t)nb);
  {
    int *q_bfs = tcc_malloc((size_t)nb * sizeof(int));
    int qh = 0, qt = 0;
    for (int b = 0; b < nb; b++) {
      if (cfg->blocks[b].num_succs == 0) {
        can_exit[b] = 1;
        q_bfs[qt++] = b;
      }
    }
    while (qh < qt) {
      int b = q_bfs[qh++];
      for (int p = 0; p < cfg->blocks[b].num_preds; p++) {
        int pred = cfg->blocks[b].preds[p];
        if (!can_exit[pred]) {
          can_exit[pred] = 1;
          q_bfs[qt++] = pred;
        }
      }
    }
    tcc_free(q_bfs);
  }

  uint32_t *b_use = tcc_malloc((size_t)nb * bmsz);
  uint32_t *b_pass = tcc_malloc((size_t)nb * bmsz);
  uint32_t *live_in = tcc_mallocz((size_t)nb * bmsz);
  uint32_t *live = tcc_malloc((size_t)s.nwords * sizeof(uint32_t));

  for (int b = 0; b < nb; b++) {
    uint32_t *ub = b_use + (size_t)b * s.nwords;
    uint32_t *pb = b_pass + (size_t)b * s.nwords;
    memset(ub, 0, bmsz);
    memset(pb, 0xFF, bmsz);
    for (int i = cfg->blocks[b].end_idx - 1; i >= cfg->blocks[b].start_idx; i--) {
      sds_transfer_instr(&s, i, ub, 0);
      sds_transfer_instr(&s, i, pb, 0);
    }
  }

  int unstable = 1, iter = 0;
  while (unstable && iter++ <= nb + 4) {
    unstable = 0;
    for (int b = nb - 1; b >= 0; b--) {
      if (cfg->blocks[b].num_succs == 0) {
        memcpy(live, s.mask_exit, bmsz);
      } else {
        memset(live, 0, bmsz);
        for (int k = 0; k < cfg->blocks[b].num_succs; k++) {
          int succ = cfg->blocks[b].succs[k];
          sds_or_bits(live, live_in + (size_t)succ * s.nwords, s.nwords);
        }
        if (!can_exit[b])
          sds_or_bits(live, s.mask_exit, s.nwords);
      }
      const uint32_t *ub = b_use + (size_t)b * s.nwords;
      const uint32_t *pb = b_pass + (size_t)b * s.nwords;
      uint32_t *ib = live_in + (size_t)b * s.nwords;
      for (int w = 0; w < s.nwords; w++) {
        uint32_t v = ub[w] | (live[w] & pb[w]);
        if (v != ib[w]) {
          ib[w] = v;
          unstable = 1;
        }
      }
    }
  }

  if (!unstable) {
    for (int b = nb - 1; b >= 0; b--) {
      if (cfg->blocks[b].num_succs == 0) {
        memcpy(live, s.mask_exit, bmsz);
      } else {
        memset(live, 0, bmsz);
        for (int k = 0; k < cfg->blocks[b].num_succs; k++) {
          int succ = cfg->blocks[b].succs[k];
          sds_or_bits(live, live_in + (size_t)succ * s.nwords, s.nwords);
        }
        if (!can_exit[b])
          sds_or_bits(live, s.mask_exit, s.nwords);
      }
      for (int i = cfg->blocks[b].end_idx - 1; i >= cfg->blocks[b].start_idx; i--)
        changes += sds_transfer_instr(&s, i, live, 1);
    }
  }

  tcc_free(can_exit);
  tcc_free(b_use);
  tcc_free(b_pass);
  tcc_free(live_in);
  tcc_free(live);

cleanup:
  for (int r = 0; r < s.nroots; r++)
    tcc_free(s.roots[r].pts);
  tcc_free(s.roots);
  tcc_free(s.root_ht);
  tcc_free(s.var_to_root);
  tcc_free(s.param_to_root);
  tcc_free(s.active_ptr_roots);
  tcc_free(s.active_global_roots);
  tcc_free(s.active_frame_roots);
  tcc_free(s.cands);
  tcc_free(s.instr_cand);
  tcc_free(s.instr_ssa_blk);
  tcc_free(s.ssa_blk_next);
  tcc_free(s.pt_tmp);
  tcc_free(s.pt_var);
  tcc_free(s.pt_param);
  tcc_free(s.param_redef);
  tcc_free(s.param_has_addr);
  tcc_ir_cfg_free(cfg);
  return changes;
}

static void sds_refresh_addrtaken_flags(TCCIRState *ir)
{
  int n = ir->next_instruction_index;
  int nv = ir->variables_live_intervals_size;
  int np = ir->parameters_live_intervals_size;
  if (nv <= 0 && np <= 0)
    return;

  uint8_t *v_at = nv > 0 ? tcc_mallocz((size_t)(nv + 7) / 8) : NULL;
  uint8_t *p_at = np > 0 ? tcc_mallocz((size_t)(np + 7) / 8) : NULL;

  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    IROperand ops[3];
    int nops = dce_collect_src_ops(ir, q, ops);
    for (int k = 0; k < nops; k++) {
      IROperand op = ops[k];
      int32_t vr = irop_get_vreg(op);
      if (vr < 0)
        continue;
      if (!(q->op == TCCIR_OP_LEA || (irop_is_local(op) && !op.is_lval)))
        continue;
      int vt = TCCIR_DECODE_VREG_TYPE(vr);
      int vp = TCCIR_DECODE_VREG_POSITION(vr);
      if (vt == TCCIR_VREG_TYPE_VAR && v_at && vp >= 0 && vp < nv)
        v_at[vp / 8] |= (uint8_t)(1u << (vp % 8));
      else if (vt == TCCIR_VREG_TYPE_PARAM && p_at && vp >= 0 && vp < np)
        p_at[vp / 8] |= (uint8_t)(1u << (vp % 8));
    }
  }

  for (int v = 0; v < nv; v++)
    if (ir->variables_live_intervals[v].addrtaken && !(v_at[v / 8] & (1u << (v % 8))))
      ir->variables_live_intervals[v].addrtaken = 0;
  if (!ir->is_variadic) {
    for (int p = 0; p < np; p++)
      if (ir->parameters_live_intervals[p].addrtaken && !(p_at[p / 8] & (1u << (p % 8))))
        ir->parameters_live_intervals[p].addrtaken = 0;
  }

  tcc_free(v_at);
  tcc_free(p_at);
}

int dce_unified_dead_stores(IRSSAOptCtx *ctx)
{
  if (!tcc_state || !TCC_OPT(tcc_state, opt_dead_store) ||
      tcc_ir_opt_pass_disabled("ssa:dce:dead_stores"))
    return 0;
  if (ctx->ssa && ctx->ssa->run_gen > 0 &&
      ctx->ssa->dse_clean_gen == ctx->ssa->run_gen)
    return 0;

  int total = 0;
  for (int round = 0; round < 4; round++) {
    int ch = dce_call_result(ctx);
    int dse = sds_run_one_round(ctx);
    if (dse > 0) {
      ssa_opt_rebuild_uses(ctx);
      dse += dce_temp_worklist(ctx);
      int op_ch = dce_orphan_params(ctx);
      if (op_ch > 0) {
        ssa_opt_rebuild_uses(ctx);
        dse += op_ch + dce_temp_worklist(ctx);
      }
    }
    total += ch + dse;
    if (ch + dse == 0)
      break;
  }

  if (total > 0) {
    if (!ctx->ir->has_static_chain && ctx->ir->captured_count == 0 &&
        !dce_has_chain_op(ctx->ir))
      sds_refresh_addrtaken_flags(ctx->ir);
  } else if (ctx->ssa && ctx->ssa->run_gen > 0) {
    ctx->ssa->dse_clean_gen = ctx->ssa->run_gen;
  }

  return total;
}

#undef SDS_BIT
#undef SDS_SET
#undef SDS_CLR
