/*
 *  TCC IR - Late Post-Deconstruct Loop-Invariant Code Motion (ra:licm)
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

#include "licm.h"
#include "opt.h"
#include "opt_alias.h"
#include "opt_range.h"
#include "opt_utils.h"
#include "opt_loop_utils.h"
#include "cfg.h"
#include "core.h"
#include "pool.h"
#include "vreg.h"
#include <string.h>

static int rlicm_vreg_addr_taken_anywhere(TCCIRState *ir, int32_t vreg)
{
  if (tcc_ir_vreg_flag_addrtaken_get(ir, vreg))
    return 1;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    IROperand srcs[3];
    int nsrcs = 0;
    if (irop_config[q->op].has_src1)
      srcs[nsrcs++] = tcc_ir_op_get_src1(ir, q);
    if (irop_config[q->op].has_src2)
      srcs[nsrcs++] = tcc_ir_op_get_src2(ir, q);
    if (q->op == TCCIR_OP_MLA)
      srcs[nsrcs++] = tcc_ir_op_get_accum(ir, q);
    for (int s = 0; s < nsrcs; s++) {
      if (irop_get_tag(srcs[s]) == IROP_TAG_STACKOFF && !srcs[s].is_lval &&
          irop_get_vreg(srcs[s]) == vreg)
        return 1;
    }
  }
  return 0;
}

static int rlicm_q_may_clobber_memory(TCCIRState *ir, IRQuadCompact *q)
{
  if (ir_op_has(q->op, IR_HZ_CALL)) {
    Sym *callee = tcc_ir_op_src1_sym(ir, q);
    return !callee || tcc_ir_get_func_purity(ir, callee) < TCC_FUNC_PURITY_CONST;
  }
  return ir_q_hazards_except(ir, q,
                             IR_HZ_ALL & ~(IR_HZ_MEM_READ | IR_HZ_SRC_LVAL | IR_HZ_FLAGS_SET | IR_HZ_FLAGS_READ |
                                           IR_HZ_CALL_PARAM | IR_HZ_CALL_SEQ | IR_HZ_UPDATES_SRC | IR_HZ_HINT |
                                           IR_HZ_BRANCH | IR_HZ_RETURN | IR_HZ_TRAP | IR_HZ_JOIN |
                                           IR_HZ_JOIN_END |
                                           IR_LEGACY_GAP_HZ(IR_HZ_VLA | IR_HZ_VOLATILE | IR_HZ_DEST_STACKOFF)),
                             IR_LEGACY_GAP_OPS(TCCIR_OP_ASM_INPUT, TCCIR_OP_CALLARG_STACK,
                                               TCCIR_OP_INIT_CHAIN_SLOT)) != 0;
}

static int rlicm_cfg_loop_may_clobber_memory(TCCIRState *ir, IRCFG *cfg, const uint8_t *in_loop)
{
  for (int bi = 0; bi < cfg->num_blocks; bi++) {
    if (!in_loop[bi])
      continue;
    for (int ii = cfg->blocks[bi].start_idx; ii < cfg->blocks[bi].end_idx; ii++)
      if (rlicm_q_may_clobber_memory(ir, &ir->compact_instructions[ii]))
        return 1;
  }
  return 0;
}

static int rlicm_asm_goto_into(TCCIRState *ir, const IRQuadCompact *q, int lo, int hi)
{
  if (q->op != TCCIR_OP_INLINE_ASM)
    return 0;
  for (int k = 0, t; (t = tcc_ir_asm_goto_target(ir, q, k)) >= 0; k++)
    if (t >= lo && t <= hi)
      return 1;
  return 0;
}

static void rlicm_move_jump_target_off_nop(TCCIRState *ir, int nop_pos)
{
  int n = ir->next_instruction_index;
  if (nop_pos < 0 || nop_pos >= n)
    return;
  if (!ir->compact_instructions[nop_pos].is_jump_target)
    return;
  for (int i = 0; i < n; i++)
    if (ir->compact_instructions[i].op == TCCIR_OP_IJUMP)
      return;
  int t = nop_pos + 1;
  while (t < n && ir->compact_instructions[t].op == TCCIR_OP_NOP &&
         !ir->compact_instructions[t].is_jump_target)
    t++;
  if (t >= n)
    return;
  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if ((q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF) && (int)tcc_ir_op_dest_imm(ir, q) == t)
      return;
  }
  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op != TCCIR_OP_JUMP && q->op != TCCIR_OP_JUMPIF)
      continue;
    if ((int)tcc_ir_op_dest_imm(ir, q) != nop_pos)
      continue;
    tcc_ir_op_set_dest_imm32(ir, q, t, IROP_BTYPE_INT32);
  }
  for (int k = 0; k < ir->num_switch_tables; k++) {
    TCCIRSwitchTable *tbl = &ir->switch_tables[k];
    if (tbl->default_target == nop_pos)
      tbl->default_target = t;
    if (!tbl->targets)
      continue;
    for (int j = 0; j < tbl->num_entries; j++)
      if (tbl->targets[j] == nop_pos)
        tbl->targets[j] = t;
  }
  ir->compact_instructions[t].is_jump_target = 1;
  ir->compact_instructions[nop_pos].is_jump_target = 0;
}

typedef struct RlicmVregSet
{
  uint8_t *bits;
  int stride;
} RlicmVregSet;

static int rlicm_vset_key(int32_t vr, int stride)
{
  if (vr < 0)
    return -1;
  int t = TCCIR_DECODE_VREG_TYPE(vr), p = TCCIR_DECODE_VREG_POSITION(vr);
  if (t < 0 || t > 3 || vr != TCCIR_ENCODE_VREG(t, p) || p >= stride)
    return -1;
  return t * stride + p;
}

static int rlicm_quad_operands(TCCIRState *ir, int idx, IROperand *out)
{
  IRQuadCompact *q = &ir->compact_instructions[idx];
  const IROperand *pool = ir->iroperand_pool;
  const uint32_t count = (uint32_t)ir->iroperand_pool_count;
  uint32_t slot = q->operand_base;
  int n = 0;
  if (irop_config[q->op].has_dest) {
    out[n++] = slot < count ? pool[slot] : IROP_NONE;
    slot++;
  }
  if (irop_config[q->op].has_src1) {
    out[n++] = slot < count ? pool[slot] : IROP_NONE;
    slot++;
  }
  if (irop_config[q->op].has_src2)
    out[n++] = slot < count ? pool[slot] : IROP_NONE;
  if (q->op == TCCIR_OP_MLA)
    out[n++] = tcc_ir_op_get_accum(ir, q);
  return n;
}

static int rlicm_max_vreg_pos(TCCIRState *ir)
{
  int max = ir->next_local_variable;
  if (ir->next_temporary_variable > max)
    max = ir->next_temporary_variable;
  if (ir->next_parameter > max)
    max = ir->next_parameter;
  return max;
}

static int rlicm_quad_mentions_vr(TCCIRState *ir, const IRQuadCompact *q, int32_t vr)
{
  const IROperand *pool = ir->iroperand_pool + q->operand_base;
  const int n = tcc_ir_quad_operand_words(ir, q);
  for (int k = 0; k < n; k++)
    if (IROP_VREG_BITS(pool[k]) == (uint32_t)vr)
      return 1;
  return 0;
}

static void rlicm_addr_taken_set_build(TCCIRState *ir, RlicmVregSet *set)
{
  set->stride = rlicm_max_vreg_pos(ir) + 1;
  set->bits = tcc_mallocz((size_t)4 * set->stride + 1);
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    IROperand ops[4];
    int nops = rlicm_quad_operands(ir, i, ops);
    for (int k = irop_config[q->op].has_dest ? 1 : 0; k < nops; k++) {
      int key;
      if (irop_get_tag(ops[k]) == IROP_TAG_STACKOFF && !ops[k].is_lval &&
          (key = rlicm_vset_key(irop_get_vreg(ops[k]), set->stride)) >= 0)
        set->bits[key] = 1;
    }
  }
}

static int rlicm_addr_taken(TCCIRState *ir, RlicmVregSet *set, int32_t vr)
{
  if (tcc_ir_vreg_flag_addrtaken_get(ir, vr))
    return 1;
  if (!set->bits)
    rlicm_addr_taken_set_build(ir, set);
  int key = rlicm_vset_key(vr, set->stride);
  if (key < 0)
    return rlicm_vreg_addr_taken_anywhere(ir, vr);
  return set->bits[key];
}

static int rlicm_loop_may_clobber(TCCIRState *ir, IRCFG *cfg, const uint8_t *in_loop, RlicmVregSet *addr_taken)
{
  if (rlicm_cfg_loop_may_clobber_memory(ir, cfg, in_loop))
    return 1;
  for (int bi = 0; bi < cfg->num_blocks; bi++) {
    if (!in_loop[bi])
      continue;
    for (int ii = cfg->blocks[bi].start_idx; ii < cfg->blocks[bi].end_idx; ii++) {
      IRQuadCompact *q = &ir->compact_instructions[ii];
      if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest)
        continue;
      IROperand d = tcc_ir_op_get_dest(ir, q);
      if (!irop_dest_defines_vreg(d))
        continue;
      int32_t vr = irop_get_vreg(d);
      if (vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_VAR && rlicm_addr_taken(ir, addr_taken, vr))
        return 1;
    }
  }
  return 0;
}

static int rlicm_is_direct_var_read(TCCIRState *ir, RlicmVregSet *addr_taken, IROperand op)
{
  int32_t vr = irop_get_vreg(op);
  if (vr < 0 || !irop_is_local(op) || irop_is_llocal(op))
    return 0;
  if (TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_VAR)
    return 0;
  if (irop_access_is_volatile(op))
    return 0;
  return !rlicm_addr_taken(ir, addr_taken, vr);
}

static int rlicm_x86_var_read(TCCIRState *ir, RlicmVregSet *addr_taken, IRQuadCompact *q)
{
#ifdef TCC_TARGET_X86_64
  if (q->op != TCCIR_OP_LOAD)
    return 0;
  const IROperand s = tcc_ir_op_get_src1(ir, q);
  if (!rlicm_is_direct_var_read(ir, addr_taken, s))
    return 0;
  IRLiveInterval *li = tcc_ir_get_live_interval(ir, irop_get_vreg(s));
  return li && !li->is_llong && !li->is_float && !li->is_complex;
#else
  (void)ir, (void)addr_taken, (void)q;
  return 0;
#endif
}

static ir_insn_idx_t *rlicm_def_totals_build(TCCIRState *ir, IRCFG *cfg, int *stride)
{
  *stride = rlicm_max_vreg_pos(ir) + 1;
  ir_insn_idx_t *totals = tcc_mallocz(sizeof(ir_insn_idx_t) * ((size_t)4 * *stride + 1));
  for (int bi = 0; bi < cfg->num_blocks; bi++) {
    for (int i = cfg->blocks[bi].start_idx; i < cfg->blocks[bi].end_idx; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest)
        continue;
      int key = rlicm_vset_key(tcc_ir_op_dest_vreg(ir, q), *stride);
      if (key >= 0)
        totals[key]++;
    }
  }
  return totals;
}

typedef struct RlicmVInfo
{
  int32_t vr;
  int def_count;
  int use_count;
  int def_at;
  int inv_mentions;
  uint8_t other_mention;
  uint8_t hoisted;
} RlicmVInfo;

typedef struct RlicmVTab
{
  RlicmVInfo *e;
  uint32_t mask;
  uint32_t capacity;
} RlicmVTab;

static inline uint32_t rlicm_vt_home(const RlicmVTab *t, int32_t vr)
{
  return (((uint32_t)vr * 0x9E3779B1u) >> 12) & t->mask;
}

static void rlicm_vt_reset(RlicmVTab *t, int entries)
{
  uint32_t size = 16;
  while (size < (uint32_t)entries * 2)
    size *= 2;
  if (size > t->capacity) {
    tcc_free(t->e);
    t->e = tcc_malloc(size * sizeof(RlicmVInfo));
    t->capacity = size;
  }
  t->mask = size - 1;
  memset(t->e, 0, size * sizeof(RlicmVInfo));
}

static inline RlicmVInfo *rlicm_vt_find(const RlicmVTab *t, int32_t vr)
{
  if (vr <= 0)
    return NULL;
  for (uint32_t i = rlicm_vt_home(t, vr);; i = (i + 1) & t->mask) {
    if (t->e[i].vr == vr)
      return &t->e[i];
    if (!t->e[i].vr)
      return NULL;
  }
}

static RlicmVInfo *rlicm_vt_add(RlicmVTab *t, int32_t vr)
{
  uint32_t i = rlicm_vt_home(t, vr);
  while (t->e[i].vr && t->e[i].vr != vr)
    i = (i + 1) & t->mask;
  if (!t->e[i].vr) {
    t->e[i].vr = vr;
    t->e[i].def_at = -1;
  }
  return &t->e[i];
}

static int rlicm_is_direct_slot_read(IROperand op)
{
  return irop_get_tag(op) == IROP_TAG_STACKOFF && op.is_lval && irop_is_local(op) &&
         !irop_is_llocal(op) && irop_get_vreg(op) == -1 && !irop_access_is_volatile(op);
}

static int rlicm_name_is_noncapturing_mem(const char *nm)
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

static int rlicm_instr_in_loop(IRCFG *cfg, const uint8_t *in_loop, int idx)
{
  for (int bi = 0; bi < cfg->num_blocks; bi++)
    if (in_loop[bi] && idx >= cfg->blocks[bi].start_idx && idx < cfg->blocks[bi].end_idx)
      return 1;
  return 0;
}

static int rlicm_vreg_touched_elsewhere(TCCIRState *ir, int32_t vr, int def_idx)
{
  if (vr < 0)
    return 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (i != def_idx && q->op != TCCIR_OP_NOP && rlicm_quad_mentions_vr(ir, q, vr))
      return 1;
  }
  return 0;
}

#define RLICM_MAX_ADDR_TEMPS 4
#define RLICM_MAX_MEM_PARAMS 16

static int rlicm_slot_addr_escapes(TCCIRState *ir, IRCFG *cfg, const uint8_t *in_loop, IROperand slot)
{
  int32_t addr_tmp[RLICM_MAX_ADDR_TEMPS];
  int n_addr = 0;
  int ok_param[RLICM_MAX_MEM_PARAMS];
  int n_ok = 0;
  int64_t slot_base = irop_get_stack_offset(slot);
  int slot_size = ir_opt_store_btype_size_bytes(irop_get_btype(slot));
  int64_t slot_end = slot_base + (slot_size > 0 ? slot_size : 1);

  if (ir->captured_count > 0 || ir->has_static_chain || (tcc_state && tcc_state->nb_nested_funcs > 0))
    return 1;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    IROperand ops[4], d;
    int n, refs = 0;
    int32_t dv;
    if (q->op == TCCIR_OP_NOP)
      continue;
    n = rlicm_quad_operands(ir, i, ops);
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
    if (q->op != TCCIR_OP_LEA || rlicm_instr_in_loop(cfg, in_loop, i))
      return 1;
    d = tcc_ir_op_get_dest(ir, q);
    dv = irop_get_vreg(d);
    if (d.is_lval || dv < 0 || TCCIR_DECODE_VREG_TYPE(dv) != TCCIR_VREG_TYPE_TEMP)
      return 1;
    if (n_addr >= RLICM_MAX_ADDR_TEMPS)
      return 1;
    addr_tmp[n_addr++] = dv;
  }
  if (n_addr == 0)
    return 0;

  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    Sym *callee;
    if (q->op != TCCIR_OP_FUNCCALLVAL && q->op != TCCIR_OP_FUNCCALLVOID)
      continue;
    callee = tcc_ir_op_src1_sym(ir, q);
    if (!callee || !rlicm_name_is_noncapturing_mem(ir_opt_helper_table_name(callee)))
      continue;
    if (rlicm_instr_in_loop(cfg, in_loop, i))
      continue;
    if (q->op == TCCIR_OP_FUNCCALLVAL &&
        rlicm_vreg_touched_elsewhere(ir, tcc_ir_op_dest_vreg(ir, q), i))
      continue;
    for (int k = 0; k < 4; k++) {
      int pi = ir_opt_get_call_param_index(ir, i, k);
      if (pi < 0)
        continue;
      if (n_ok >= RLICM_MAX_MEM_PARAMS)
        return 1;
      ok_param[n_ok++] = pi;
    }
  }

  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    IROperand ops[4];
    int n, reads = 0, allowed = 0;
    if (q->op == TCCIR_OP_NOP)
      continue;
    n = rlicm_quad_operands(ir, i, ops);
    for (int k = 0; k < n && !reads; k++) {
      int is_dest = irop_config[q->op].has_dest && k == 0;
      if (is_dest && !ops[k].is_lval)
        continue;
      for (int a = 0; a < n_addr; a++)
        if (irop_get_vreg(ops[k]) == addr_tmp[a]) {
          reads = 1;
          break;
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

static int rlicm_loop_writes_frame(TCCIRState *ir, IRCFG *cfg, const uint8_t *in_loop)
{
  for (int bi = 0; bi < cfg->num_blocks; bi++) {
    if (!in_loop[bi])
      continue;
    for (int ii = cfg->blocks[bi].start_idx; ii < cfg->blocks[bi].end_idx; ii++) {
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

typedef struct
{
  int writes_frame;
  int n;
  int32_t key_off[8];
  signed char key_bt[8];
  signed char verdict[8];
} RlicmSlotCtx;

static int rlicm_slot_read_is_invariant(TCCIRState *ir, IRCFG *cfg, const uint8_t *in_loop,
                                        IROperand slot, RlicmSlotCtx *ctx)
{
  int32_t off = irop_get_stack_offset(slot);
  int bt = irop_get_btype(slot);
  int v;
  if (ctx->writes_frame < 0)
    ctx->writes_frame = rlicm_loop_writes_frame(ir, cfg, in_loop);
  if (ctx->writes_frame)
    return 0;
  for (int i = 0; i < ctx->n; i++)
    if (ctx->key_off[i] == off && ctx->key_bt[i] == (signed char)bt)
      return ctx->verdict[i];
  v = !rlicm_slot_addr_escapes(ir, cfg, in_loop, slot);
  if (ctx->n < (int)(sizeof(ctx->key_off) / sizeof(ctx->key_off[0]))) {
    ctx->key_off[ctx->n] = off;
    ctx->key_bt[ctx->n] = (signed char)bt;
    ctx->verdict[ctx->n] = (signed char)v;
    ctx->n++;
  }
  return v;
}

static void rlicm_note_mentions(TCCIRState *ir, IRCFG *cfg, const int *blocks, int nblocks, RlicmVTab *defs,
                                const uint8_t *is_invariant)
{
  for (int lb = 0; lb < nblocks; lb++) {
    const IRBasicBlock *bb = &cfg->blocks[blocks[lb]];
    for (int ii = bb->start_idx; ii < bb->end_idx; ii++) {
      const IRQuadCompact *q = &ir->compact_instructions[ii];
      if (q->op == TCCIR_OP_NOP)
        continue;
      const IROperand *pool = ir->iroperand_pool + q->operand_base;
      const int n = tcc_ir_quad_operand_words(ir, q);
      for (int k = 0; k < n; k++) {
        const uint32_t bits = IROP_VREG_BITS(pool[k]);
        int again = 0;
        for (int j = 0; j < k && !again; j++)
          again = IROP_VREG_BITS(pool[j]) == bits;
        RlicmVInfo *e = again ? NULL : rlicm_vt_find(defs, (int32_t)bits);
        if (!e)
          continue;
        if (is_invariant[ii])
          e->inv_mentions++;
        else
          e->other_mention = 1;
      }
    }
  }
}

static int rlicm_all_uses_invariant(const RlicmVTab *defs, int32_t vr)
{
  const RlicmVInfo *e = rlicm_vt_find(defs, vr);
  return e && !e->other_mention && e->inv_mentions > 1;
}

static int rlicm_feeds_from_invariant_chain(TCCIRState *ir, const RlicmVTab *defs, const uint8_t *is_invariant, int idx)
{
  IRQuadCompact *q = &ir->compact_instructions[idx];
  for (int oi = 0; oi < 2; oi++) {
    if (oi == 0 && !irop_config[q->op].has_src1)
      continue;
    if (oi == 1 && !irop_config[q->op].has_src2)
      continue;
    IROperand s = tcc_ir_op_get_src1_or_2(ir, q, oi != 0);
    const RlicmVInfo *e = rlicm_vt_find(defs, irop_get_vreg(s));
    if (e && e->def_count == 1 && e->use_count == 1 && is_invariant[e->def_at])
      return 1;
  }
  return 0;
}

static int rlicm_op_is_speculatable(int op)
{
  switch (op) {
  case TCCIR_OP_ADD: case TCCIR_OP_SUB: case TCCIR_OP_MUL: case TCCIR_OP_MLA:
  case TCCIR_OP_AND: case TCCIR_OP_OR: case TCCIR_OP_XOR:
  case TCCIR_OP_SHL: case TCCIR_OP_SHR: case TCCIR_OP_SAR: case TCCIR_OP_ROR:
  case TCCIR_OP_ASSIGN: case TCCIR_OP_LEA:
    return 1;
#ifdef TCC_TARGET_X86_64
  case TCCIR_OP_ZEXT:
    return 1;
#endif
  default:
    return 0;
  }
}

static int rlicm_is_plain_reg(IROperand o)
{
  return irop_get_tag(o) == IROP_TAG_VREG && irop_get_vreg(o) >= 0 && !o.is_lval && !irop_is_local(o) &&
         !irop_is_llocal(o) && !irop_is_sym(o) && !o.is_complex;
}

static int rlicm_q_is_speculatable(TCCIRState *ir, IRQuadCompact *q)
{
  if (rlicm_op_is_speculatable(q->op))
    return 1;
  return q->op == TCCIR_OP_LOAD && rlicm_is_plain_reg(tcc_ir_op_get_dest(ir, q)) &&
         rlicm_is_plain_reg(tcc_ir_op_get_src1(ir, q));
}

static int rlicm_q_is_stable_load(TCCIRState *ir, IRQuadCompact *q)
{
  if (q->op != TCCIR_OP_LOAD && q->op != TCCIR_OP_LOAD_INDEXED)
    return 0;
  IROperand d = tcc_ir_op_get_dest(ir, q), s1 = tcc_ir_op_get_src1(ir, q);
  if (!rlicm_is_plain_reg(d) || irop_is_64bit(d) || tcc_ir_instr_access_is_volatile(ir, q))
    return 0;
  if (irop_get_tag(s1) != IROP_TAG_VREG || irop_get_vreg(s1) < 0 || irop_is_local(s1) || irop_is_llocal(s1) || irop_is_sym(s1) ||
      s1.is_complex)
    return 0;
  if (q->op == TCCIR_OP_LOAD)
    return s1.is_lval;
  IROperand s2 = tcc_ir_op_get_src2(ir, q);
  return !s1.is_lval && (rlicm_is_plain_reg(s2) || (irop_is_immediate(s2) && !irop_is_sym(s2) && !s2.is_lval));
}

static int rlicm_mla_split_candidate(TCCIRState *ir, IRQuadCompact *q, const RlicmVTab *defs)
{
  if (q->op != TCCIR_OP_MLA)
    return 0;
  IROperand d = tcc_ir_op_get_dest(ir, q);
  if (!rlicm_is_plain_reg(d) || irop_is_64bit(d))
    return 0;
  for (int side = 0; side < 2; side++) {
    IROperand o = tcc_ir_op_get_src1_or_2(ir, q, side != 0);
    if (irop_is_immediate(o) && !irop_is_sym(o) && !o.is_lval && !irop_is_64bit(o))
      continue;
    if (!rlicm_is_plain_reg(o) || irop_is_64bit(o))
      return 0;
    const RlicmVInfo *e = rlicm_vt_find(defs, irop_get_vreg(o));
    if (e && !e->hoisted)
      return 0;
  }
  IROperand c = tcc_ir_op_get_accum(ir, q);
  return ((rlicm_is_plain_reg(c) && !irop_is_64bit(c)) ||
          (irop_get_tag(c) == IROP_TAG_SYMREF && !c.is_lval && !irop_is_local(c)) ||
          (irop_is_immediate(c) && !c.is_lval && !irop_is_64bit(c)));
}

static int rlicm_late_register_cost(TCCIRState *ir, int idx, int *register_cost)
{
  IRQuadCompact *q = &ir->compact_instructions[idx];
  IROperand dest = tcc_ir_op_get_dest(ir, q);
  int32_t credited = -1;
  int cost = 1;
  if (!rlicm_is_plain_reg(dest) || irop_is_64bit(dest))
    return 0;
  int n_sides = (q->op == TCCIR_OP_MLA) ? 3 : 2;
  for (int side = 0; side < n_sides; side++) {
    if (side == 0 && !irop_config[q->op].has_src1)
      continue;
    if (side == 1 && !irop_config[q->op].has_src2)
      continue;
    IROperand src = (side == 2) ? tcc_ir_op_get_accum(ir, q) : tcc_ir_op_get_src1_or_2(ir, q, side != 0);
    if (irop_is_immediate(src) || (irop_get_tag(src) == IROP_TAG_SYMREF && !src.is_lval && !irop_is_local(src)))
      continue;
    if (q->op == TCCIR_OP_LOAD && side == 0 && src.is_lval)
      src.is_lval = 0;
    if (!rlicm_is_plain_reg(src) || irop_is_64bit(src))
      return 0;
    int32_t vr = irop_get_vreg(src);
    if (vr == credited)
      continue;
    int other_use = 0;
    for (int i = 0; i < ir->next_instruction_index && !other_use; i++) {
      IRQuadCompact *oq = &ir->compact_instructions[i];
      if (i == idx || oq->op == TCCIR_OP_NOP)
        continue;
      IROperand ops[4];
      int n = rlicm_quad_operands(ir, i, ops);
      if (ir_op_has(oq->op, IROP_A_SLOT3) && n < 4)
        ops[n++] = ir->iroperand_pool[oq->operand_base + 3];
      for (int k = 0; k < n; k++) {
        if (k == 0 && irop_config[oq->op].has_dest &&
            rlicm_q_is_speculatable(ir, oq) && rlicm_is_plain_reg(ops[k]))
          continue;
        if (irop_has_vreg(ops[k]) && !irop_is_immediate(ops[k]) && irop_get_vreg(ops[k]) == vr)
          other_use = 1;
      }
    }
    if (!other_use) {
      cost--;
      credited = vr;
    }
  }
  *register_cost = cost;
  return 1;
}

int ssa_opt_licm_late(TCCIRState *ir)
{
  if (!ir)
    return 0;

  IRLoops *loops = tcc_ir_detect_loops(ir);
  if (!loops || loops->num_loops == 0) {
    tcc_ir_free_loops(loops);
    return 0;
  }
  tcc_ir_free_loops(loops);

  for (int si3 = 0; si3 < ir->next_instruction_index; si3++)
    if (ir->compact_instructions[si3].op == TCCIR_OP_SWITCH_TABLE)
      return 0;

  int before = ir->next_instruction_index;
  IRCFG *cfg = tcc_ir_cfg_build(ir);
  if (cfg && cfg->num_blocks > 1) {
    tcc_ir_cfg_compute_dominators(cfg);

    uint8_t *in_loop = tcc_mallocz(cfg->num_blocks);
    int *worklist = tcc_malloc(cfg->num_blocks * sizeof(int));
    int *loop_blocks = tcc_malloc(cfg->num_blocks * sizeof(int));
    int inv_capacity = ir->next_instruction_index + ir->next_instruction_index / 8 + 16;
    uint8_t *is_invariant = tcc_mallocz(inv_capacity);
    uint8_t *chain_ok = tcc_mallocz(inv_capacity);
    RlicmVTab defs = {0};
    RlicmVregSet addr_taken = {0};
    ir_insn_idx_t *def_totals = NULL;
    int def_totals_stride = 0;

    for (int b = 0; b < cfg->num_blocks; b++) {
      IRBasicBlock *bb = &cfg->blocks[b];
      for (int si = 0; si < bb->num_succs; si++) {
        int h = bb->succs[si];
        if (h < 0 || h >= cfg->num_blocks)
          continue;
        if (!tcc_ir_cfg_dominates(cfg, h, b))
          continue;

        in_loop[h] = 1;
        int wl_count = 0;
        if (b != h) {
          in_loop[b] = 1;
          worklist[wl_count++] = b;
        }
        while (wl_count > 0) {
          int node = worklist[--wl_count];
          IRBasicBlock *nb = &cfg->blocks[node];
          for (int pi = 0; pi < nb->num_preds; pi++) {
            int p = nb->preds[pi];
            if (p >= 0 && p < cfg->num_blocks && !in_loop[p]) {
              in_loop[p] = 1;
              worklist[wl_count++] = p;
            }
          }
        }

        int nblocks = 0;
        for (int bi = 0; bi < cfg->num_blocks; bi++)
          if (in_loop[bi])
            loop_blocks[nblocks++] = bi;
        int total_hoisted_here = 0;
        int insert_pos = 0;

        int preheader = -1;
        {
          IRBasicBlock *hb = &cfg->blocks[h];
          for (int pi = 0; pi < hb->num_preds; pi++) {
            int p = hb->preds[pi];
            if (p >= 0 && !in_loop[p]) {
              if (preheader == -1)
                preheader = p;
              else {
                preheader = -1;
                break;
              }
            }
          }
        }
        if (preheader >= 0 && !tcc_ir_cfg_dominates(cfg, preheader, h))
          preheader = -1;
        int entry_header = 0;
        if (preheader < 0 && cfg->blocks[h].start_idx == 0) {
          int outside_pred = 0;
          for (int pi = 0; pi < cfg->blocks[h].num_preds; pi++)
            if (cfg->blocks[h].preds[pi] >= 0 && !in_loop[cfg->blocks[h].preds[pi]])
              outside_pred = 1;
          entry_header = !outside_pred;
        }
        if (preheader < 0 && !entry_header)
          goto next_loop;

        int ndests = 0;
        for (int lb = 0; lb < nblocks; lb++) {
          const IRBasicBlock *lbb = &cfg->blocks[loop_blocks[lb]];
          for (int ii = lbb->start_idx; ii < lbb->end_idx; ii++)
            ndests += ir->compact_instructions[ii].op != TCCIR_OP_NOP &&
                      irop_config[ir->compact_instructions[ii].op].has_dest;
        }
        rlicm_vt_reset(&defs, ndests);
        for (int lb = 0; lb < nblocks; lb++) {
          const IRBasicBlock *lbb = &cfg->blocks[loop_blocks[lb]];
          for (int ii = lbb->start_idx; ii < lbb->end_idx; ii++) {
            IRQuadCompact *q = &ir->compact_instructions[ii];
            if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest)
              continue;
            int32_t vr = tcc_ir_op_dest_vreg(ir, q);
            if (vr >= 0) {
              RlicmVInfo *e = rlicm_vt_add(&defs, vr);
              e->def_count++;
              if (e->def_at < 0)
                e->def_at = ii;
            }
          }
        }
        for (int lb = 0; lb < nblocks; lb++) {
          const IRBasicBlock *lbb = &cfg->blocks[loop_blocks[lb]];
          for (int ii = lbb->start_idx; ii < lbb->end_idx; ii++) {
            IRQuadCompact *q = &ir->compact_instructions[ii];
            if (q->op == TCCIR_OP_NOP)
              continue;
            int n_sides = (q->op == TCCIR_OP_MLA) ? 3 : 2;
            for (int side = 0; side < n_sides; side++) {
              if (side == 0 && !irop_config[q->op].has_src1) continue;
              if (side == 1 && !irop_config[q->op].has_src2) continue;
              IROperand sop = (side == 2) ? tcc_ir_op_get_accum(ir, q) : tcc_ir_op_get_src1_or_2(ir, q, side != 0);
              RlicmVInfo *e = rlicm_vt_find(&defs, irop_get_vreg(sop));
              if (e)
                e->use_count++;
            }
          }
        }

        if (ir->next_instruction_index > inv_capacity) {
          int grown = ir->next_instruction_index + ir->next_instruction_index / 8 + 16;
          is_invariant = tcc_realloc(is_invariant, grown);
          chain_ok = tcc_realloc(chain_ok, grown);
          memset(is_invariant + inv_capacity, 0, grown - inv_capacity);
          memset(chain_ok + inv_capacity, 0, grown - inv_capacity);
          inv_capacity = grown;
        }
        int may_clobber = -1;
#define RLICM_LOOP_MAY_CLOBBER() \
  (may_clobber < 0 ? (may_clobber = rlicm_loop_may_clobber(ir, cfg, in_loop, &addr_taken)) : may_clobber)
        int latches = 0, inner = 0;
        for (int pi = 0; pi < cfg->blocks[h].num_preds; pi++)
          if (tcc_ir_cfg_dominates(cfg, h, cfg->blocks[h].preds[pi]))
            latches++;
        for (int bi = 0; bi < cfg->num_blocks && !inner; bi++) {
          if (!in_loop[bi])
            continue;
          for (int si2 = 0; si2 < cfg->blocks[bi].num_succs; si2++) {
            int sb = cfg->blocks[bi].succs[si2];
            if (sb >= 0 && sb != h && in_loop[sb] && tcc_ir_cfg_dominates(cfg, sb, bi))
              inner = 1;
          }
        }
        int stable_mem = latches == 1 && !inner && !RLICM_LOOP_MAY_CLOBBER();
        int pend = entry_header ? 0 : cfg->blocks[preheader].end_idx;
        if (!entry_header && pend > cfg->blocks[preheader].start_idx &&
            ir->compact_instructions[pend - 1].op == TCCIR_OP_JUMPIF)
          stable_mem = 0;

        uint8_t *load_blk_ok = NULL;
        if (stable_mem) {
          load_blk_ok = tcc_mallocz(cfg->num_blocks);
          int nexit = 0;
          for (int bi = 0; bi < cfg->num_blocks; bi++)
            for (int si2 = 0; in_loop[bi] && si2 < cfg->blocks[bi].num_succs; si2++) {
              int sb = cfg->blocks[bi].succs[si2];
              if (sb < 0 || sb >= cfg->num_blocks || !in_loop[sb]) {
                nexit++;
                break;
              }
            }
          for (int bi = 0; nexit && bi < cfg->num_blocks; bi++) {
            if (!in_loop[bi] || !tcc_ir_cfg_dominates(cfg, bi, b))
              continue;
            int ok = 1;
            for (int ei = 0; ei < cfg->num_blocks && ok; ei++) {
              if (!in_loop[ei])
                continue;
              for (int si2 = 0; si2 < cfg->blocks[ei].num_succs; si2++) {
                int sb = cfg->blocks[ei].succs[si2];
                if ((sb < 0 || sb >= cfg->num_blocks || !in_loop[sb]) && !tcc_ir_cfg_dominates(cfg, bi, ei)) {
                  ok = 0;
                  break;
                }
              }
            }
            load_blk_ok[bi] = ok;
          }
        }

        RlicmSlotCtx slot_ctx;
        int inv_changed = 1;
        int any_invariant = 0;
        slot_ctx.writes_frame = -1;
        slot_ctx.n = 0;
        while (inv_changed) {
          inv_changed = 0;
          for (int lb = 0; lb < nblocks; lb++) {
            const int bi = loop_blocks[lb];
            for (int ii = cfg->blocks[bi].start_idx; ii < cfg->blocks[bi].end_idx; ii++) {
              if (is_invariant[ii])
                continue;
              IRQuadCompact *q = &ir->compact_instructions[ii];
              if (q->op == TCCIR_OP_NOP)
                continue;
              int stable_load = 0;
              int var_read = rlicm_x86_var_read(ir, &addr_taken, q);
              if (var_read) {
                const int32_t vv = irop_get_vreg(tcc_ir_op_get_src1(ir, q));
                for (int lb2 = 0; lb2 < nblocks && var_read; lb2++)
                  for (int k2 = cfg->blocks[loop_blocks[lb2]].start_idx;
                       k2 < cfg->blocks[loop_blocks[lb2]].end_idx && var_read; k2++) {
                    const IRQuadCompact *wq = &ir->compact_instructions[k2];
                    if (wq->op != TCCIR_OP_NOP && irop_config[wq->op].has_dest &&
                        irop_get_vreg(tcc_ir_op_get_dest(ir, wq)) == vv)
                      var_read = 0;
                  }
              }
              if (!var_read && !rlicm_q_is_speculatable(ir, q)) {
                if (!load_blk_ok || !load_blk_ok[bi] || !rlicm_q_is_stable_load(ir, q))
                  continue;
                stable_load = 1;
              }
              if (irop_config[q->op].has_dest) {
                int32_t dvr = tcc_ir_op_dest_vreg(ir, q);
                if (dvr >= 0) {
                  int dt = TCCIR_DECODE_VREG_TYPE(dvr);
                  const RlicmVInfo *de = rlicm_vt_find(&defs, dvr);
                  if (de && de->def_count > 1)
                    continue;
                  if (dt == TCCIR_VREG_TYPE_PARAM)
                    continue;
                  int outside_def = 0;
                  if (!def_totals)
                    def_totals = rlicm_def_totals_build(ir, cfg, &def_totals_stride);
                  int od_key = rlicm_vset_key(dvr, def_totals_stride);
                  if (od_key >= 0)
                    outside_def = def_totals[od_key] > (de ? de->def_count : 0);
                  for (int obi = 0; od_key < 0 && obi < cfg->num_blocks && !outside_def; obi++) {
                    if (in_loop[obi])
                      continue;
                    for (int oi2 = cfg->blocks[obi].start_idx; oi2 < cfg->blocks[obi].end_idx; oi2++) {
                      IRQuadCompact *oq = &ir->compact_instructions[oi2];
                      if (oq->op == TCCIR_OP_NOP || !irop_config[oq->op].has_dest)
                        continue;
                      if (tcc_ir_op_dest_vreg(ir, oq) == dvr) {
                        outside_def = 1;
                        break;
                      }
                    }
                  }
                  if (outside_def)
                    continue;
                  if (rlicm_addr_taken(ir, &addr_taken, dvr) && RLICM_LOOP_MAY_CLOBBER())
                    continue;
                }
              }
              {
                int has_deref = 0;
                int n_sides = (q->op == TCCIR_OP_MLA) ? 3 : 2;
                for (int oi = 0; oi < n_sides && !has_deref; oi++) {
                  IROperand s;
                  if (oi == 0 && !irop_config[q->op].has_src1) continue;
                  if (oi == 1 && !irop_config[q->op].has_src2) continue;
                  s = (oi == 2) ? tcc_ir_op_get_accum(ir, q) : tcc_ir_op_get_src1_or_2(ir, q, oi != 0);
                  if (!(s.is_lval || irop_op_is_lval(s))) continue;
                  if (rlicm_is_direct_slot_read(s) &&
                      rlicm_slot_read_is_invariant(ir, cfg, in_loop, s, &slot_ctx))
                    continue;
                  if (rlicm_is_direct_var_read(ir, &addr_taken, s))
                    continue;
                  has_deref = 1;
                }
                if (has_deref && !stable_load) continue;
              }
              int all_inv = 1;
              int n_sides = (q->op == TCCIR_OP_MLA) ? 3 : 2;
              for (int oi = 0; oi < n_sides && all_inv; oi++) {
                if (oi == 0 && !irop_config[q->op].has_src1)
                  continue;
                if (oi == 1 && !irop_config[q->op].has_src2)
                  continue;
                IROperand op = (oi == 2) ? tcc_ir_op_get_accum(ir, q) : tcc_ir_op_get_src1_or_2(ir, q, oi != 0);
                int tag = irop_get_tag(op);
                if (tag == IROP_TAG_IMM32 || tag == IROP_TAG_I64 ||
                    tag == IROP_TAG_F32 || tag == IROP_TAG_F64 ||
                    tag == IROP_TAG_SYMREF)
                  continue;
                if (tag == IROP_TAG_STACKOFF && !op.is_lval)
                  continue;
                if (rlicm_is_direct_slot_read(op))
                  continue;
                int32_t vr = irop_get_vreg(op);
                if (vr < 0) {
                  all_inv = 0;
                  continue;
                }
                int vt = TCCIR_DECODE_VREG_TYPE(vr);
                const RlicmVInfo *se = rlicm_vt_find(&defs, vr);
                if (se) {
                  if (se->def_count != 1 || !is_invariant[se->def_at])
                    all_inv = 0;
                } else if ((vt == TCCIR_VREG_TYPE_VAR || vt == TCCIR_VREG_TYPE_PARAM) &&
                           rlicm_addr_taken(ir, &addr_taken, vr) && RLICM_LOOP_MAY_CLOBBER()) {
                  all_inv = 0;
                }
              }
              if (all_inv) {
                is_invariant[ii] = 1;
                inv_changed = 1;
                any_invariant = 1;
              }
            }
          }
        }

        tcc_free(load_blk_ok);
#undef RLICM_LOOP_MAY_CLOBBER

        if (!any_invariant) {
          for (int lb = 0; lb < nblocks && !any_invariant; lb++)
            for (int ii = cfg->blocks[loop_blocks[lb]].start_idx; ii < cfg->blocks[loop_blocks[lb]].end_idx; ii++)
              if (rlicm_mla_split_candidate(ir, &ir->compact_instructions[ii], &defs)) {
                any_invariant = 1;
                break;
              }
        }
        if (!any_invariant)
          goto next_loop;

        int *exits = worklist;
        int nexits = 0;
        for (int lb = 0; lb < nblocks; lb++) {
          const IRBasicBlock *lbb = &cfg->blocks[loop_blocks[lb]];
          for (int si2 = 0; si2 < lbb->num_succs; si2++) {
            int s = lbb->succs[si2];
            if (s >= 0 && s < cfg->num_blocks && !in_loop[s]) {
              exits[nexits++] = loop_blocks[lb];
              break;
            }
          }
        }

        insert_pos = entry_header ? 0 : cfg->blocks[preheader].end_idx;
        if (!entry_header && insert_pos > cfg->blocks[preheader].start_idx) {
          int pstart = cfg->blocks[preheader].start_idx;
          int lop = ir->compact_instructions[insert_pos - 1].op;
          if (lop == TCCIR_OP_JUMP) {
            insert_pos--;
          } else if (lop == TCCIR_OP_JUMPIF) {
            insert_pos--;
            while (insert_pos > pstart && ir->compact_instructions[insert_pos - 1].op == TCCIR_OP_NOP &&
                   !ir->compact_instructions[insert_pos].is_jump_target)
              insert_pos--;
            if (insert_pos > pstart && !ir->compact_instructions[insert_pos].is_jump_target) {
              int cop = ir->compact_instructions[insert_pos - 1].op;
              if (cop == TCCIR_OP_CMP || cop == TCCIR_OP_TEST_ZERO)
                insert_pos--;
            }
          }
        }

        if (insert_pos < cfg->blocks[h].start_idx) {
          int insert_targeted = ir->compact_instructions[insert_pos].is_jump_target;
          for (int j = 0; j < ir->next_instruction_index && !insert_targeted; j++) {
            IRQuadCompact *jq = &ir->compact_instructions[j];
            insert_targeted |= rlicm_asm_goto_into(ir, jq, insert_pos, insert_pos);
            if (jq->op != TCCIR_OP_JUMP && jq->op != TCCIR_OP_JUMPIF)
              continue;
            if ((int)tcc_ir_op_dest_imm(ir, jq) == insert_pos)
              insert_targeted = 1;
          }
          if (insert_targeted)
            goto next_loop;
        }

        rlicm_note_mentions(ir, cfg, loop_blocks, nblocks, &defs, is_invariant);
        for (int lb = 0; lb < nblocks; lb++) {
          const IRBasicBlock *lbb = &cfg->blocks[loop_blocks[lb]];
          for (int ii = lbb->start_idx; ii < lbb->end_idx; ii++) {
            IRQuadCompact *cq = &ir->compact_instructions[ii];
            if (!is_invariant[ii] || cq->op == TCCIR_OP_NOP)
              continue;
            int32_t cdv = irop_config[cq->op].has_dest ? tcc_ir_op_dest_vreg(ir, cq) : -1;
            if (rlicm_all_uses_invariant(&defs, cdv) || rlicm_feeds_from_invariant_chain(ir, &defs, is_invariant, ii))
              chain_ok[ii] = 1;
          }
        }

        int loop_start_idx = cfg->blocks[h].start_idx;
        int loop_end_idx = cfg->blocks[b].end_idx;
        int max_hoist = tcc_ir_estimate_hoist_budget(ir, loop_start_idx, loop_end_idx, ir->parameters_count);

        int register_cost = 0;
        int has_call = 0;
        for (int lb = 0; lb < nblocks; lb++) {
          const int bi = loop_blocks[lb];
          for (int ii = cfg->blocks[bi].start_idx; ii < cfg->blocks[bi].end_idx; ii++) {
            IRQuadCompact *q = &ir->compact_instructions[ii];
            if (ir_op_has(q->op, IR_HZ_CALL | IR_HZ_ASM | IR_HZ_NONLOCAL | IROP_A_FP) ||
                (q->op == TCCIR_OP_BLOCK_COPY &&
                 (int)tcc_ir_op_src2_imm(ir, q) >= TCCIR_BLOCK_COPY_MEMCPY_MIN_BYTES))
              has_call = 1;
          }
        }
        int has_exit = nexits > 0;
        int insert_guarded = !entry_header && insert_pos < cfg->blocks[preheader].end_idx &&
                             ir->compact_instructions[insert_pos].op == TCCIR_OP_JUMPIF;
        for (int lb = 0; lb < nblocks; lb++) {
          const int bi = loop_blocks[lb];
          for (int ii = cfg->blocks[bi].start_idx; ii < cfg->blocks[bi].end_idx; ii++) {
            int adj_ii = ii + (ii >= insert_pos ? total_hoisted_here : 0);
            if (adj_ii >= ir->next_instruction_index)
              break;
            if (!is_invariant[ii])
              continue;
            IRQuadCompact *q = &ir->compact_instructions[adj_ii];
            if (q->op == TCCIR_OP_NOP)
              continue;

            int cost = 1;
            if (!rlicm_late_register_cost(ir, adj_ii, &cost) ||
                (cost > 0 && (has_call || register_cost + cost > max_hoist)))
              continue;

            int instr_block = bi;
            int dominates_exits = 1;
            for (int ei = 0; ei < nexits && dominates_exits; ei++)
              dominates_exits = tcc_ir_cfg_dominates(cfg, instr_block, exits[ei]);
            if (rlicm_q_is_stable_load(ir, q) && !rlicm_q_is_speculatable(ir, q) &&
                (!dominates_exits || !has_exit || !tcc_ir_cfg_dominates(cfg, instr_block, b) || insert_guarded))
              continue;
            if (!dominates_exits && !rlicm_q_is_speculatable(ir, q) && !rlicm_x86_var_read(ir, &addr_taken, q))
              continue;

            {
              int src_unhoisted = 0;
              int n_sides = (q->op == TCCIR_OP_MLA) ? 3 : 2;
              for (int oi = 0; oi < n_sides && !src_unhoisted; oi++) {
                if (oi == 0 && !irop_config[q->op].has_src1)
                  continue;
                if (oi == 1 && !irop_config[q->op].has_src2)
                  continue;
                IROperand sop = (oi == 2) ? tcc_ir_op_get_accum(ir, q) : tcc_ir_op_get_src1_or_2(ir, q, oi != 0);
                const RlicmVInfo *se = rlicm_vt_find(&defs, irop_get_vreg(sop));
                if (se && !se->hoisted)
                  src_unhoisted = 1;
              }
              if (src_unhoisted)
                continue;
            }

            IRQuadCompact hoist_q = {0};
            hoist_q.op = q->op;
            hoist_q.orig_index = q->orig_index;
            hoist_q.line_num = q->line_num;
            IROperand orig_dest = tcc_ir_op_get_dest(ir, q);
            IROperand orig_src1 = tcc_ir_op_get_src1(ir, q);
            IROperand orig_src2 = tcc_ir_op_get_src2(ir, q);
            int has_slot3 = ir_op_has(q->op, IROP_A_SLOT3);
            IROperand orig_slot3 = has_slot3 ? tcc_ir_op_get_scale(ir, q) : irop_make_none();
            hoist_q.operand_base = tcc_ir_pool_add(ir, orig_dest);
            tcc_ir_pool_add(ir, orig_src1);
            tcc_ir_pool_add(ir, orig_src2);
            if (has_slot3)
              tcc_ir_pool_add(ir, orig_slot3);

            int adj_insert = insert_pos + total_hoisted_here;
            tcc_ir_insert_instruction_before(ir, adj_insert, &hoist_q);
            total_hoisted_here++;
            register_cost += cost;
            if (register_cost < 0)
              register_cost = 0;

            int nop_pos = (adj_insert <= adj_ii) ? (adj_ii + 1) : adj_ii;
            tcc_ir_labels_stay(ir, nop_pos);
            ir->compact_instructions[nop_pos].op = TCCIR_OP_NOP;
            rlicm_move_jump_target_off_nop(ir, nop_pos);
            {
              RlicmVInfo *he = rlicm_vt_find(&defs, irop_get_vreg(orig_dest));
              if (he)
                he->hoisted = 1;
            }
          }
        }

        if (!has_call) {
          for (int lb = 0; lb < nblocks; lb++) {
            const int bi = loop_blocks[lb];
            for (int ii = cfg->blocks[bi].start_idx; ii < cfg->blocks[bi].end_idx; ii++) {
              int adj_ii = ii + (ii >= insert_pos ? total_hoisted_here : 0);
              if (adj_ii >= ir->next_instruction_index)
                break;
              IRQuadCompact *q = &ir->compact_instructions[adj_ii];
              if (!rlicm_mla_split_candidate(ir, q, &defs))
                continue;
              int cost = 1;
              if (!rlicm_late_register_cost(ir, adj_ii, &cost) || (cost > 0 && register_cost + cost > max_hoist))
                continue;
              int t_vr = tcc_ir_vreg_alloc_temp(ir);
              if (t_vr < 0)
                continue;
              IROperand t_op = irop_make_vreg(t_vr, IROP_BTYPE_INT32);
              IROperand a = tcc_ir_op_get_src1(ir, q), b_op = tcc_ir_op_get_src2(ir, q);
              IROperand c = tcc_ir_op_get_accum(ir, q);
              IRQuadCompact mul_q = {0};
              mul_q.op = TCCIR_OP_MUL;
              mul_q.orig_index = tcc_ir_fresh_orig_index(ir);
              mul_q.line_num = q->line_num;
              mul_q.operand_base = tcc_ir_pool_add(ir, t_op);
              tcc_ir_pool_add(ir, a);
              tcc_ir_pool_add(ir, b_op);
              int adj_insert = insert_pos + total_hoisted_here;
              tcc_ir_insert_instruction_before(ir, adj_insert, &mul_q);
              total_hoisted_here++;
              register_cost += cost;
              if (register_cost < 0)
                register_cost = 0;
              if (adj_insert <= adj_ii)
                adj_ii++;
              q = &ir->compact_instructions[adj_ii];
              tcc_ir_op_set_src1(ir, q, t_op);
              tcc_ir_op_set_src2(ir, q, c);
              q->op = TCCIR_OP_ADD;
            }
          }
        }

next_loop:
        for (int lb = 0; lb < nblocks; lb++) {
          const IRBasicBlock *lbb = &cfg->blocks[loop_blocks[lb]];
          memset(is_invariant + lbb->start_idx, 0, lbb->end_idx - lbb->start_idx);
          memset(chain_ok + lbb->start_idx, 0, lbb->end_idx - lbb->start_idx);
          in_loop[loop_blocks[lb]] = 0;
        }
        if (total_hoisted_here > 0) {
          for (int ui = 0; ui < cfg->num_blocks; ui++) {
            if (cfg->blocks[ui].start_idx >= insert_pos)
              cfg->blocks[ui].start_idx += total_hoisted_here;
            if (cfg->blocks[ui].end_idx >= insert_pos)
              cfg->blocks[ui].end_idx += total_hoisted_here;
          }
        }
      }
    }
    tcc_free(in_loop);
    tcc_free(worklist);
    tcc_free(loop_blocks);
    tcc_free(is_invariant);
    tcc_free(chain_ok);
    tcc_free(defs.e);
    tcc_free(addr_taken.bits);
    tcc_free(def_totals);
  }
  tcc_ir_cfg_free(cfg);
  return ir->next_instruction_index - before;
}
