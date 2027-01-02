/*
 *  TCC IR - Half of a 64-bit value in memory is a 32-bit load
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
#include "regalloc.h"
#include "opt_utils.h"
#include "opt_loop_utils.h"

/*   T1 <-- p LOAD_INDEXED i, 8 bytes     T4 <-- p ADD #4
 *   T2 <-- T1 SHR #32                    T3 <-- T4 LOAD_INDEXED i, 4 bytes
 *   T3 <-- T2, its low word
 *
 * and without the ADD where the low word is the one read, or the index is a
 * constant.  The load stays where it is, so no store is passed.  Only where
 * each value has one reader, and not for a volatile access.  Little endian,
 * 32-bit registers.  Before ra:licm, which takes the ADD out of a loop. */

typedef struct HalfAdd
{
  int before; /* the load */
  int32_t temp;
  IROperand base;
} HalfAdd;

/* The one instruction that reads the temp `def` writes, or -1. */
static int half_reader(RaFusionCtx *c, int def)
{
  IROperand d = tcc_ir_op_get_dest(c->ir, &c->ir->compact_instructions[def]);
  int p = ra_fusion_temp_pos(d);
  if (p < 0 || p >= c->ntemp || d.is_lval || d.is_complex || c->ndefs[p] != 1 || c->mentions[p] != 2)
    return -1;
  for (int i = def + 1; i < c->n; i++)
  {
    IRQuadCompact *q = &c->ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    for (int o = 1; o < 3; o++)
      if (irop_get_vreg(tcc_ir_op_operand(c->ir, q, o)) == irop_get_vreg(d))
        return i;
  }
  return -1;
}

/* `x <-- t` that takes the low word of the 64-bit temp t. */
static int half_is_narrowing(TCCIRState *ir, int i, int32_t t)
{
  IRQuadCompact *q = &ir->compact_instructions[i];
  if (q->op != TCCIR_OP_ASSIGN)
    return 0;
  IROperand d = tcc_ir_op_get_dest(ir, q), s = tcc_ir_op_get_src1(ir, q);
  return ir_opt_is_plain_reg(d) && d.btype == IROP_BTYPE_INT32 && ir_opt_is_plain_reg(s) && irop_get_vreg(s) == t;
}

static int half_int64(IROperand o)
{
  return o.btype == IROP_BTYPE_INT64 && !o.is_complex;
}

/* `t <-- b ADD #k` right before the load from t, its only reader, becomes the
 * load's displacement. */
static void half_take_offset(RaFusionCtx *c, int i, IROperand *addr, IROperand *index)
{
  IRQuadCompact *code = c->ir->compact_instructions;
  int p = ra_fusion_temp_pos(*addr), d = i - 1;
  while (d >= 0 && code[d].op == TCCIR_OP_NOP && !code[d].is_jump_target)
    d--;
  if (p < 0 || p >= c->ntemp || c->ndefs[p] != 1 || c->mentions[p] != 2 || d < 0 || c->def_idx[p] != d ||
      code[d].op != TCCIR_OP_ADD || tcc_ir_barrel_shift_at(c->ir, &code[d]))
    return;
  IROperand b = tcc_ir_op_get_src1(c->ir, &code[d]), k = tcc_ir_op_get_src2(c->ir, &code[d]);
  if (!ir_opt_is_plain_reg(b) || b.btype != IROP_BTYPE_INT32 || irop_get_tag(k) != IROP_TAG_IMM32 || k.is_lval ||
      irop_get_imm32(k) < 0 || irop_get_imm32(k) > 4000)
    return;
  irop_set_vreg(addr, irop_get_vreg(b));
  *index = irop_make_imm32(-1, irop_get_imm32(k), IROP_BTYPE_INT32);
  code[d].op = TCCIR_OP_NOP;
}

/* One 64-bit read of memory, by a load or as the operand of a shift. */
static int half_try(RaFusionCtx *c, int i, HalfAdd *add)
{
  TCCIRState *ir = c->ir;
  IRQuadCompact *code = ir->compact_instructions, *q = &code[i];
  IROperand base = tcc_ir_op_get_src1(ir, q), dest = tcc_ir_op_get_dest(ir, q);
  const int indexed = q->op == TCCIR_OP_LOAD_INDEXED;
  int high = 0, last = i; /* the instruction whose result is the word */
  if (!half_int64(dest) && !(q->op == TCCIR_OP_SHR && half_int64(base)))
    return 0;
  if ((!indexed && (!base.is_lval || !half_int64(base))) || tcc_ir_instr_access_is_volatile(ir, q) ||
      tcc_ir_barrel_shift_at(ir, q))
    return 0;
  if (irop_get_tag(base) != IROP_TAG_VREG && irop_get_tag(base) != IROP_TAG_SYMREF)
    return 0;
  if (irop_get_tag(base) == IROP_TAG_VREG && !indexed && TCCIR_DECODE_VREG_TYPE(irop_get_vreg(base)) == TCCIR_VREG_TYPE_VAR)
    return 0;

  if (q->op == TCCIR_OP_SHR)
    high = 1;
  else
  {
    int r = half_reader(c, i);
    if (r < 0)
      return 0;
    if (code[r].op == TCCIR_OP_SHR && irop_get_vreg(tcc_ir_op_get_src1(ir, &code[r])) == irop_get_vreg(dest) &&
        half_int64(tcc_ir_op_get_src1(ir, &code[r])) && !tcc_ir_op_get_src1(ir, &code[r]).is_lval)
    {
      high = 1;
      last = r;
    }
  }
  if (high)
  {
    IROperand k = tcc_ir_op_get_src2(ir, &code[last]);
    if (irop_get_tag(k) != IROP_TAG_IMM32 || k.is_lval || irop_get_imm32(k) != 32 || tcc_ir_barrel_shift_at(ir, &code[last]))
      return 0;
  }
  IROperand word = tcc_ir_op_get_dest(ir, &code[last]);
  int narrow = -1;
  if (word.btype != IROP_BTYPE_INT32)
  {
    narrow = half_reader(c, last);
    if (narrow < 0 || !half_is_narrowing(ir, narrow, irop_get_vreg(word)))
      return 0;
  }
  else if (!ir_opt_is_plain_reg(word))
    return 0;

  /* The load in place, its result in a temp of its own. */
  IROperand addr = base;
  addr.is_lval = 0;
  addr.btype = IROP_BTYPE_INT32;
  IROperand index = irop_make_imm32(-1, 0, IROP_BTYPE_INT32), scale = index;
  if (indexed)
  {
    index = tcc_ir_op_get_src2(ir, q);
    scale = tcc_ir_op_operand(ir, q, 3);
    addr = base;
  }
  else
    half_take_offset(c, i, &addr, &index);
  const int fixed = irop_get_tag(index) == IROP_TAG_IMM32 && irop_get_tag(scale) == IROP_TAG_IMM32 && irop_get_imm32(scale) == 0;
  add->before = -1;
  if (high && fixed)
    index = irop_make_imm32(-1, irop_get_imm32(index) + 4, IROP_BTYPE_INT32);
  else if (high)
  {
    if (irop_get_tag(base) != IROP_TAG_VREG || base.is_lval)
      return 0;
    add->before = i;
    add->temp = tcc_ir_vreg_alloc_temp(ir);
    add->base = base;
    IROperand t = irop_make_vreg(add->temp, base.btype);
    t.is_unsigned = base.is_unsigned;
    t.aux = base.aux;
    addr = t;
  }
  IROperand t = irop_make_vreg(tcc_ir_vreg_alloc_temp(ir), IROP_BTYPE_INT32);
  t.is_unsigned = 1;
  int pool = tcc_ir_pool_add(ir, t);
  tcc_ir_pool_add(ir, addr);
  tcc_ir_pool_add(ir, index);
  tcc_ir_pool_add(ir, scale);
  code = ir->compact_instructions;
  code[i].op = TCCIR_OP_LOAD_INDEXED;
  code[i].operand_base = pool;
  if (narrow >= 0)
  {
    if (last != i)
      code[last].op = TCCIR_OP_NOP;
    tcc_ir_op_set_src1(ir, &code[narrow], t);
  }
  else if (last != i)
  {
    pool = tcc_ir_pool_add(ir, word);
    tcc_ir_pool_add(ir, t);
    code[last].op = TCCIR_OP_ASSIGN;
    code[last].operand_base = pool;
  }
  else
    tcc_ir_op_set_dest(ir, &code[i], word);
  return 1;
}

int ra_half_load(TCCIRState *ir)
{
  HalfAdd *adds = NULL;
  int nadds = 0, cap = 0, changes = 0, any = 0;
  if (PTR_SIZE != 4)
    return 0;
  for (int i = 0; i < ir->next_instruction_index && !any; i++)
  {
    TccIrOp op = ir->compact_instructions[i].op;
    any = (op == TCCIR_OP_LOAD || op == TCCIR_OP_LOAD_INDEXED || op == TCCIR_OP_SHR) &&
          (half_int64(tcc_ir_op_get_dest(ir, &ir->compact_instructions[i])) || op == TCCIR_OP_SHR);
  }
  if (!any)
    return 0;
  RaFusionCtx c;
  ra_fusion_ctx_init(&c, ir);
  for (int i = 0; i < c.n; i++)
  {
    TccIrOp op = ir->compact_instructions[i].op;
    HalfAdd a;
    if ((op != TCCIR_OP_LOAD && op != TCCIR_OP_LOAD_INDEXED && op != TCCIR_OP_SHR) || !half_try(&c, i, &a))
      continue;
    changes++;
    if (a.before < 0)
      continue;
    if (nadds == cap)
    {
      cap = cap ? 2 * cap : 8;
      adds = tcc_realloc(adds, (size_t)cap * sizeof *adds);
    }
    adds[nadds++] = a;
  }
  ra_fusion_ctx_free(&c);
  while (nadds--)
  {
    IROperand t = irop_make_vreg(adds[nadds].temp, adds[nadds].base.btype);
    t.is_unsigned = 1;
    insert_instr_at(ir, adds[nadds].before, TCCIR_OP_ADD, t, adds[nadds].base, irop_make_imm32(-1, 4, IROP_BTYPE_INT32));
  }
  tcc_free(adds);
  return changes;
}
