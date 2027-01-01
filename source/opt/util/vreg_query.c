/*
 *  TCC IR - Vreg def-count and address-taken queries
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
#include "opt_utils.h"

int ir_opt_vreg_use_count(TCCIRState *ir, int32_t vr)
{
  int n = 0;
  for (int i = 0; i < ir->next_instruction_index; i++)
  {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    const IRRegistersConfig *rc = &irop_config[q->op];
    if (rc->has_dest)
    {
      IROperand d = tcc_ir_op_get_dest(ir, q);
      if (irop_get_vreg(d) == vr && !irop_dest_defines_vreg(d))
        n++;
    }
    if (rc->has_src1 && tcc_ir_op_src1_vreg(ir, q) == vr)
      n++;
    if (rc->has_src2 && tcc_ir_op_src2_vreg(ir, q) == vr)
      n++;
    if (irop_get_vreg(tcc_ir_op_operand(ir, q, 3)) == vr)
      n++;
  }
  return n;
}

int ir_opt_vreg_address_taken_between(TCCIRState *ir, int32_t vreg, int start_idx, int end_idx)
{
  if (!ir)
    return 0;

  for (int i = start_idx + 1; i < end_idx; ++i)
  {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_LEA && tcc_ir_op_src1_vreg(ir, q) == vreg)
      return 1;
  }

  return 0;
}

int tcc_ir_vreg_has_single_def(TCCIRState *ir, int32_t vreg)
{
  int defs = tcc_ir_vreg_index_defs(ir, vreg);
  if (defs >= 0)
    return defs == 1;
  int def_count = 0;
  int n = ir->next_instruction_index;
  const int real = tcc_ir_vreg_is_real(vreg);

  for (int i = 0; i < n; ++i)
  {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    if (!irop_config[q->op].has_dest)
      continue;
    if (IR_SLOT_HOLDS(dest, ir, q, vreg, real))
    {
      def_count++;
      if (def_count > 1)
        return 0;
    }
  }
  return def_count == 1;
}

/* MLA's 4th (accumulator) pool operand is a real vreg USE invisible to has_src1/2; use-scans must count it or the def is wrongly killed. Returns -1 if none. */
int32_t ir_opt_mla_accum_vreg(const TCCIRState *ir, const IRQuadCompact *q)
{
  if (!tcc_ir_op_is_mac(q->op))
    return -1;
  return tcc_ir_op_accum_vreg(ir, q);
}

int ir_opt_vset_key(int32_t vr, int stride)
{
  if (vr < 0)
    return -1;
  int t = TCCIR_DECODE_VREG_TYPE(vr), p = TCCIR_DECODE_VREG_POSITION(vr);
  if (t < 0 || t > 3 || vr != TCCIR_ENCODE_VREG(t, p) || p >= stride)
    return -1;
  return t * stride + p;
}

int ir_opt_max_vreg_pos(const TCCIRState *ir)
{
  int max = ir->next_local_variable;
  if (ir->next_temporary_variable > max)
    max = ir->next_temporary_variable;
  if (ir->next_parameter > max)
    max = ir->next_parameter;
  return max;
}

int ir_opt_is_plain_reg(IROperand o)
{
  return irop_get_tag(o) == IROP_TAG_VREG && irop_get_vreg(o) >= 0 && !o.is_lval && !irop_is_local(o) &&
         !irop_is_llocal(o) && !irop_is_sym(o) && !o.is_complex;
}

static int vreg_read_by(TCCIRState *ir, IRQuadCompact *q, int32_t vr)
{
  if (irop_config[q->op].has_src1 && tcc_ir_op_src1_vreg(ir, q) == vr)
    return 1;
  if (irop_config[q->op].has_src2 && tcc_ir_op_src2_vreg(ir, q) == vr)
    return 1;
  if (ir_op_has_slot3(q->op) && irop_get_vreg(tcc_ir_op_operand(ir, q, 3)) == vr)
    return 1;
  /* a store's address, or a pointer written through: a use, not a def */
  return irop_config[q->op].has_dest && tcc_ir_op_dest_vreg(ir, q) == vr &&
         (q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_STORE_INDEXED || q->op == TCCIR_OP_STORE_POSTINC ||
          !irop_dest_defines_vreg(tcc_ir_op_get_dest(ir, q)));
}

int ir_opt_vreg_read_from(TCCIRState *ir, int from, int32_t vr)
{
  const int n = ir->next_instruction_index;
  uint8_t *seen = tcc_mallocz(n);
  int *work = tcc_malloc(sizeof(int) * n); /* one entry per instruction seen */
  int nwork = 0, found = 0;

  if (from >= 0 && from < n)
    seen[from] = 1, work[nwork++] = from;
  while (nwork && !found) {
    const int k = work[--nwork];
    IRQuadCompact *q = &ir->compact_instructions[k];
    int next[2], nnext = 0;
    if (q->op == TCCIR_OP_JUMP)
      next[nnext++] = (int)tcc_ir_op_dest_imm32(ir, q);
    else if (q->op == TCCIR_OP_JUMPIF) {
      next[nnext++] = (int)tcc_ir_op_dest_imm32(ir, q);
      next[nnext++] = k + 1;
    } else {
      if (q->op != TCCIR_OP_NOP && vreg_read_by(ir, q, vr)) {
        found = 1;
        break;
      }
      if (q->op == TCCIR_OP_RETURNVALUE || q->op == TCCIR_OP_RETURNVOID || q->op == TCCIR_OP_TRAP)
        continue;
      if (q->op == TCCIR_OP_SWITCH_LOAD || ir_op_has(q->op, IROP_ENDS_BLOCK)) {
        found = 1;
        break;
      }
      if (q->op != TCCIR_OP_NOP && irop_config[q->op].has_dest &&
          irop_dest_defines_vreg(tcc_ir_op_get_dest(ir, q)) && tcc_ir_op_dest_vreg(ir, q) == vr)
        continue;
      next[nnext++] = k + 1;
    }
    for (int s = 0; s < nnext; s++)
      if (next[s] >= 0 && next[s] < n && !seen[next[s]])
        seen[next[s]] = 1, work[nwork++] = next[s];
  }
  tcc_free(work);
  tcc_free(seen);
  return found;
}

void ir_opt_collect_escaped_vars(TCCIRState *ir, IREscapedVars *e)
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
    if (e->n >= IR_ESCAPED_VARS_MAX) {
      e->overflow = 1;
      return;
    }
    e->vr[e->n++] = vr;
  }
}

int ir_opt_var_escaped(TCCIRState *ir, const IREscapedVars *e, int32_t vr)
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
