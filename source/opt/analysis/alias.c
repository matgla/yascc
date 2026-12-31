/*
 *  TCC IR - Stack-slot aliasing helpers (pre-SSA)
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
#include "opt_alias.h"
#include "opt_utils.h"

int ir_opt_store_btype_size_bytes(int btype)
{
  switch (btype)
  {
  case IROP_BTYPE_INT8:
    return 1;
  case IROP_BTYPE_INT16:
    return 2;
  case IROP_BTYPE_INT32:
  case IROP_BTYPE_FLOAT32:
    return 4;
  case IROP_BTYPE_INT64:
  case IROP_BTYPE_FLOAT64:
    return 8;
  default:
    return 0;
  }
}

int ir_opt_stack_slot_range_for_offset(const TCCIRState *ir, int64_t frame_offset,
                                       int64_t *base_out, int64_t *end_out)
{
  const TCCStackSlot *slot;

  if (!ir)
    return 0;

  slot = tcc_ir_stack_slot_by_offset(ir, (int)frame_offset);
  if (!slot)
  {
    for (int si = 0; si < ir->stack_layout.slot_count; ++si)
    {
      const TCCStackSlot *candidate = &ir->stack_layout.slots[si];
      int64_t candidate_base = candidate->offset;
      int64_t candidate_end = candidate_base + candidate->size;

      if (candidate->size <= 0)
        continue;
      if (frame_offset >= candidate_base && frame_offset < candidate_end)
      {
        slot = candidate;
        break;
      }
    }
  }

  if (!slot || slot->size <= 0)
    return 0;

  *base_out = slot->offset;
  *end_out = (int64_t)slot->offset + slot->size;
  return 1;
}

int stackoff_same_slot(IROperand a, IROperand b)
{
  if (irop_get_tag(a) != IROP_TAG_STACKOFF || irop_get_tag(b) != IROP_TAG_STACKOFF)
    return 0;
  return a.u.imm32 == b.u.imm32 && irop_is_local(a) == irop_is_local(b) && irop_is_llocal(a) == irop_is_llocal(b);
}

int operand_references_slot(IROperand op, IROperand slot)
{
  if (irop_get_tag(op) != IROP_TAG_STACKOFF)
    return 0;
  return op.u.imm32 == slot.u.imm32 && irop_is_local(op) == irop_is_local(slot) && irop_is_llocal(op) == irop_is_llocal(slot);
}

int is_stack_address_operand(IROperand op)
{
  return irop_is_local(op) && !op.is_lval && irop_get_tag(op) == IROP_TAG_STACKOFF;
}

int find_deref_use_operand(TCCIRState *ir, int consumer_idx, int32_t vreg, int *which_out)
{
  IRQuadCompact *q = &ir->compact_instructions[consumer_idx];
  const IRRegistersConfig *cfg = &irop_config[q->op];
  int matches = 0;
  int which = 0;

  if (cfg->has_src1)
  {
    if (tcc_ir_op_src1_is_lval(ir, q) && tcc_ir_op_src1_has_vreg(ir, q) && tcc_ir_op_src1_vreg(ir, q) == vreg)
    {
      matches++;
      which = 1;
    }
  }
  if (cfg->has_src2)
  {
    if (tcc_ir_op_src2_is_lval(ir, q) && tcc_ir_op_src2_has_vreg(ir, q) && tcc_ir_op_src2_vreg(ir, q) == vreg)
    {
      matches++;
      which = 2;
    }
  }
  if (cfg->has_dest)
  {
    if (tcc_ir_op_dest_is_lval(ir, q) && tcc_ir_op_dest_has_vreg(ir, q) && tcc_ir_op_dest_vreg(ir, q) == vreg)
    {
      matches++;
      which = 0;
    }
  }
  if (matches != 1)
    return 0;
  *which_out = which;
  return 1;
}

int ir_opt_addr_walk(TCCIRState *ir, int32_t vr, int before_idx, const IRAddrWalk *w, IRAddrKey *out)
{
  int64_t acc = 0;
  for (int hop = 0; hop < w->max_hops; hop++)
  {
    if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
      return 0;
    int p = TCCIR_DECODE_VREG_POSITION(vr);
    if (!(w->flags & IR_AW_SINGLE_DEF) ? p >= w->n_temps : !tcc_ir_vreg_has_single_def(ir, vr))
      return 0;
    int d;
    if (w->flags & IR_AW_LATEST_DEF)
    {
      if (w->def_count && w->def_count[p] != 1)
        return 0;
      d = tcc_ir_find_defining_instruction(ir, vr, before_idx);
    }
    else
      d = w->def_at ? w->def_at[p] : -1;
    if (d < 0)
      return 0;
    IRQuadCompact *dq = &ir->compact_instructions[d];
    int sub = dq->op == TCCIR_OP_SUB && (w->flags & IR_AW_SUB);
    if (dq->op != TCCIR_OP_ADD && dq->op != TCCIR_OP_LEA && dq->op != TCCIR_OP_ASSIGN && !sub)
      return 0;
    if (tcc_ir_barrel_shift_at(ir, dq))
      return 0;
    if (dq->op == TCCIR_OP_ADD || sub)
    {
      if (!tcc_ir_op_src2_is_imm(ir, dq))
        return 0;
      int64_t c = tcc_ir_op_src2_imm(ir, dq);
      acc += sub ? -c : c;
    }
    IROperand s1 = tcc_ir_op_get_src1(ir, dq);
    if ((w->flags & IR_AW_SYMREF) && irop_is_sym(s1) && !s1.is_lval)
    {
      IRPoolSymref *sr = irop_get_symref_ex(ir, s1);
      if (!sr || !sr->sym)
        return 0;
      out->sym = sr->sym;
      out->off = (int64_t)sr->addend + acc;
      out->def_idx = d;
      return 1;
    }
    /* A direct frame slot: no vreg, or (IR_AW_TEMP_SLOT) a frontend temporary's
     * negative one.  One with a VAR's vreg is `&VAR`, stepped through below and
     * refused there as a non-TEMP. */
    int s1vr = irop_get_tag(s1) == IROP_TAG_STACKOFF ? irop_get_vreg(s1) : 0;
    if (irop_get_tag(s1) == IROP_TAG_STACKOFF && irop_is_local(s1) && !s1.is_lval &&
        (s1vr == -1 || (s1vr < 0 && (w->flags & IR_AW_TEMP_SLOT))))
    {
      out->sym = NULL;
      out->off = (int64_t)irop_get_stack_offset(s1) + acc;
      out->def_idx = d;
      return 1;
    }
    if (s1.is_lval)
      return 0;
    if (!(w->flags & IR_AW_ANY_VREG) && irop_get_tag(s1) != IROP_TAG_VREG)
      return 0;
    int32_t nv = irop_get_vreg(s1);
    if (nv < 0)
      return 0;
    vr = nv;
    before_idx = d;
  }
  return 0;
}

int ir_opt_slot_btype_bytes(int btype)
{
  if (btype == IROP_BTYPE_FUNC)
    return 4;
  const int size = ir_opt_store_btype_size_bytes(btype);
  return size ? size : 8;
}

int ir_opt_quad_operands(const TCCIRState *ir, int idx, IROperand *out)
{
  const IRQuadCompact *q = &ir->compact_instructions[idx];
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

#define SLOT_MAX_ADDR_TEMPS 4
#define SLOT_MAX_MEM_PARAMS 16

static int ir_opt_name_is_noncapturing_mem(const char *nm)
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

static int ir_opt_vreg_touched_elsewhere(TCCIRState *ir, int32_t vr, int def_idx, IRPhiReadsFn phi_reads, void *opaque)
{
  if (vr < 0)
    return 0;
  if (phi_reads && phi_reads(opaque, vr))
    return 1;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    if (i == def_idx || ir->compact_instructions[i].op == TCCIR_OP_NOP)
      continue;
    IROperand ops[4];
    const int n = ir_opt_quad_operands(ir, i, ops);
    for (int k = 0; k < n; k++)
      if (irop_has_vreg(ops[k]) && !irop_is_immediate(ops[k]) && irop_get_vreg(ops[k]) == vr)
        return 1;
  }
  return 0;
}

static int ir_opt_instr_in_loop(const IRCFG *cfg, const uint8_t *in_loop, int idx)
{
  for (int b = 0; b < cfg->num_blocks; b++)
    if (in_loop[b] && idx >= cfg->blocks[b].start_idx && idx < cfg->blocks[b].end_idx)
      return 1;
  return 0;
}

static int ir_opt_slot_addr_escapes(TCCIRState *ir, const IRCFG *cfg, const uint8_t *in_loop, IROperand slot,
                                    IRPhiReadsFn phi_reads, void *opaque)
{
  int32_t addr_tmp[SLOT_MAX_ADDR_TEMPS];
  int n_addr = 0;
  int ok_param[SLOT_MAX_MEM_PARAMS];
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
    int n = ir_opt_quad_operands(ir, i, ops);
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
    if (q->op != TCCIR_OP_LEA || ir_opt_instr_in_loop(cfg, in_loop, i))
      return 1;
    IROperand d = tcc_ir_op_get_dest(ir, q);
    int32_t dv = irop_get_vreg(d);
    if (d.is_lval || dv < 0 || TCCIR_DECODE_VREG_TYPE(dv) != TCCIR_VREG_TYPE_TEMP)
      return 1;
    if (phi_reads && phi_reads(opaque, dv))
      return 1;
    if (n_addr >= SLOT_MAX_ADDR_TEMPS)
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
    if (!callee || !ir_opt_name_is_noncapturing_mem(ir_opt_helper_table_name(callee)))
      continue;
    if (ir_opt_instr_in_loop(cfg, in_loop, i))
      continue;
    if (q->op == TCCIR_OP_FUNCCALLVAL &&
        ir_opt_vreg_touched_elsewhere(ir, tcc_ir_op_dest_vreg(ir, q), i, phi_reads, opaque))
      continue;
    for (int k = 0; k < 4; k++) {
      int pi = ir_opt_get_call_param_index(ir, i, k);
      if (pi < 0)
        continue;
      if (n_ok >= SLOT_MAX_MEM_PARAMS)
        return 1;
      ok_param[n_ok++] = pi;
    }
  }

  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    IROperand ops[4];
    int n = ir_opt_quad_operands(ir, i, ops);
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

static int ir_opt_loop_writes_frame(TCCIRState *ir, const IRCFG *cfg, const uint8_t *in_loop)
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

int ir_opt_slot_read_is_invariant(TCCIRState *ir, const IRCFG *cfg, const uint8_t *in_loop, IROperand slot,
                                  IRSlotInvariance *ctx, IRPhiReadsFn phi_reads, void *opaque)
{
  int32_t off = irop_get_stack_offset(slot);
  int bt = irop_get_btype(slot);
  int v;
  if (ctx->writes_frame < 0)
    ctx->writes_frame = ir_opt_loop_writes_frame(ir, cfg, in_loop);
  if (ctx->writes_frame)
    return 0;
  for (int i = 0; i < ctx->n; i++)
    if (ctx->key_off[i] == off && ctx->key_bt[i] == (signed char)bt)
      return ctx->verdict[i];
  v = !ir_opt_slot_addr_escapes(ir, cfg, in_loop, slot, phi_reads, opaque);
  if (ctx->n < (int)(sizeof(ctx->key_off) / sizeof(ctx->key_off[0]))) {
    ctx->key_off[ctx->n] = off;
    ctx->key_bt[ctx->n] = (signed char)bt;
    ctx->verdict[ctx->n] = (signed char)v;
    ctx->n++;
  }
  return v;
}
