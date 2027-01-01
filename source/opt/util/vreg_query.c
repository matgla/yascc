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
