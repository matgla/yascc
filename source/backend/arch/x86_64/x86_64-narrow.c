/*
 *  TCC IR - x86_64: a mask of a narrowed value, done on the wide one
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
/* `table[(unsigned char)(x >> 8)]` with a 64-bit x is narrowed, masked and
 * widened again:
 *
 *     t0 = x SHR 8;  t1 = ASSIGN t0 (int);  t2 = t1 AND 255;  t3 = ZEXT t2
 *
 * The mask clears what the narrowing drops and what ZEXT would clear, so this
 * is t3 = t0 AND 255: one movzx, where the three values had a register and a
 * copy each.  Not for ARM, whose 64-bit values are register pairs.
 * Runs on the flat IR before allocation (tcc_ir_opt_run_post_ssa_passes).
 * TCC_DISABLE_PASS=x86:mask_wide. */

#define USING_GLOBALS
#include "ir.h"
#include "op_props.h"
#include "opt.h"

typedef struct
{
  int def;            /* its defining instruction, -1 without one */
  unsigned char defs; /* 0, 1, 2: more */
  unsigned char uses;
} TempInfo;

/* The temporary a plain value operand names, or -1. */
static int temp_of(const TCCIRState *ir, IROperand o)
{
  const int32_t vr = irop_get_vreg(o);
  if (irop_is_none(o) || o.tag != IROP_TAG_VREG || o.is_lval || o.is_complex || vr < 0 ||
      TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP || TCCIR_DECODE_VREG_POSITION(vr) >= ir->next_temporary_variable)
    return -1;
  return TCCIR_DECODE_VREG_POSITION(vr);
}

static TempInfo *count_temps(TCCIRState *ir)
{
  TempInfo *t = tcc_mallocz(sizeof(TempInfo) * (ir->next_temporary_variable + 1));
  for (int i = 0; i < ir->next_instruction_index; i++)
  {
    const IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    for (int s = 0; s < 4; s++)
    {
      const IROperand o = tcc_ir_op_operand(ir, q, s);
      const int32_t vr = irop_is_none(o) ? -1 : irop_get_vreg(o);
      if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP ||
          TCCIR_DECODE_VREG_POSITION(vr) >= ir->next_temporary_variable)
        continue;
      TempInfo *e = &t[TCCIR_DECODE_VREG_POSITION(vr)];
      if (s == 0 && !o.is_lval)
      {
        e->def = i;
        e->defs += e->defs < 2;
      }
      else
        e->uses += e->uses < 2;
    }
  }
  return t;
}

static int is_int(IROperand o)
{
  return o.btype == IROP_BTYPE_INT32 || o.btype == IROP_BTYPE_INT64;
}

int tcc_ir_opt_x86_mask_wide(TCCIRState *ir)
{
  TempInfo *t = NULL;
  int changes = 0;
  for (int i = 0; i < ir->next_instruction_index; i++)
  {
    const IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op != TCCIR_OP_ZEXT)
      continue;
    const IROperand d = tcc_ir_op_get_dest(ir, q), s = tcc_ir_op_get_src1(ir, q);
    const int td = temp_of(ir, d), ts = temp_of(ir, s);
    if (td < 0 || ts < 0 || d.btype != IROP_BTYPE_INT64 || s.btype != IROP_BTYPE_INT32)
      continue;
    if (!t)
      t = count_temps(ir);
    /* the mask, read by the ZEXT alone; in one block with it, so that moving
     * the ZEXT's definition up to it changes no path */
    if (t[td].defs != 1 || t[ts].defs != 1 || t[ts].uses != 1 || t[ts].def >= i)
      continue;
    const int m = t[ts].def;
    const IRQuadCompact *mq = &ir->compact_instructions[m];
    if (mq->op != TCCIR_OP_AND)
      continue;
    const IROperand k = tcc_ir_op_get_src2(ir, mq);
    IROperand x = tcc_ir_op_get_src1(ir, mq);
    const int tx = temp_of(ir, x);
    if (tx < 0 || !is_int(x) || !irop_is_immediate(k) || k.is_lval || irop_get_imm32(k) < 0 || !is_int(k))
      continue;
    int j = m + 1;
    while (j < i && !ir->compact_instructions[j].is_jump_target &&
           !ir_op_has(ir->compact_instructions[j].op, IR_HZ_BRANCH | IROP_A_MAY_BRANCH))
      j++;
    if (j < i || q->is_jump_target)
      continue;
    /* and the copy that narrowed its operand, when nothing else reads it */
    const IRQuadCompact *cq = t[tx].defs == 1 && t[tx].uses == 1 && t[tx].def < m ? &ir->compact_instructions[t[tx].def] : NULL;
    if (cq && cq->op == TCCIR_OP_ASSIGN)
    {
      const IROperand w = tcc_ir_op_get_src1(ir, cq);
      const int tw = temp_of(ir, w);
      if (tw >= 0 && is_int(w) && t[tw].defs == 1)
      {
        x = w;
        ir->compact_instructions[t[tx].def].op = TCCIR_OP_NOP;
      }
    }
    tcc_ir_set_src1(ir, m, x);
    tcc_ir_set_src2(ir, m, irop_make_imm32(-1, irop_get_imm32(k), IROP_BTYPE_INT32));
    tcc_ir_set_dest(ir, m, d);
    ir->compact_instructions[i].op = TCCIR_OP_NOP;
    t[td].def = m;
    changes++;
  }
  tcc_free(t);
  return changes;
}
