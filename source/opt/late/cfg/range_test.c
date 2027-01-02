/*
 *  TCC IR - One compare for a range test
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
#include "opt.h"
#include "opt_engine.h"
#include "opt_utils.h"

/*     CMP x, #97                 T <- x SUB #97
 *     JMP to E  if "<"           NOP
 *     CMP x, #122                CMP T, #25
 *     JMP to E  if ">"           JMP to E  if ">U"
 *
 * The same where the second compare makes a value, `V <- (cond)`, and the code
 * at E gives V a constant; or where its jump leaves E as the fall-through. */

/* The values of x for which `CMP x, #c; tok` is false.  0: no range. */
static int range_where_false(int tok, int32_t c, int *is_unsigned, int64_t *lo, int64_t *hi)
{
  *is_unsigned = tok == TOK_ULT || tok == TOK_ULE || tok == TOK_UGT || tok == TOK_UGE;
  int64_t v = *is_unsigned ? (int64_t)(uint32_t)c : c;
  *lo = *is_unsigned ? 0 : INT32_MIN;
  *hi = *is_unsigned ? (int64_t)UINT32_MAX : INT32_MAX;
  switch (tok)
  {
  case TOK_LT: case TOK_ULT: *lo = v; return 1;
  case TOK_LE: case TOK_ULE: *lo = v + 1; return 1;
  case TOK_GT: case TOK_UGT: *hi = v; return 1;
  case TOK_GE: case TOK_UGE: *hi = v - 1; return 1;
  default: return 0;
  }
}

/* `CMP x, #c` of an int in a register at i. */
static int range_cmp_at(TCCIRState *ir, int i, int32_t *vr, int32_t *c)
{
  IRQuadCompact *q = &ir->compact_instructions[i];
  if (q->op != TCCIR_OP_CMP)
    return 0;
  IROperand x = tcc_ir_op_get_src1(ir, q), k = tcc_ir_op_get_src2(ir, q);
  if (!ir_opt_is_plain_reg(x) || x.btype != IROP_BTYPE_INT32 || irop_get_tag(k) != IROP_TAG_IMM32 || k.is_lval)
    return 0;
  *vr = irop_get_vreg(x);
  *c = irop_get_imm32(k);
  return *vr >= 0;
}

static int range_flags_read_at(TCCIRState *ir, int i)
{
  return i < ir->next_instruction_index && ir_op_has(ir->compact_instructions[i].op, IR_HZ_FLAGS_READ);
}

/* Where control goes from i, past the jump that may be there. */
static int range_next(TCCIRState *ir, int i)
{
  int n = ir->next_instruction_index;
  i = ir_skip_nops_forward(ir, i, n);
  if (i < n && ir->compact_instructions[i].op == TCCIR_OP_JUMP)
    i = ir_skip_nops_forward(ir, (int)tcc_ir_op_dest_imm(ir, &ir->compact_instructions[i]), n);
  return i;
}

/* `V <- (cond)` at s, or that and a copy of it: does the code at e set V to 0
 * or 1 and go on where s does?  The constant, or -1. */
static int range_setif_other_value(TCCIRState *ir, int s, int e)
{
  int n = ir->next_instruction_index;
  if (e >= n || ir->compact_instructions[e].op != TCCIR_OP_ASSIGN)
    return -1;
  IROperand v = tcc_ir_op_get_dest(ir, &ir->compact_instructions[s]);
  IROperand ve = tcc_ir_op_get_dest(ir, &ir->compact_instructions[e]);
  IROperand k = tcc_ir_op_get_src1(ir, &ir->compact_instructions[e]);
  if (!ir_opt_is_plain_reg(v) || !ir_opt_is_plain_reg(ve) || irop_get_tag(k) != IROP_TAG_IMM32 || k.is_lval)
    return -1;
  int32_t vr = irop_get_vreg(v);
  int last = s;
  if (vr != irop_get_vreg(ve))
  {
    int c = ir_skip_nops_forward(ir, s + 1, n);
    if (c >= n || ir->compact_instructions[c].op != TCCIR_OP_ASSIGN ||
        TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
      return -1;
    IROperand from = tcc_ir_op_get_src1(ir, &ir->compact_instructions[c]);
    IROperand to = tcc_ir_op_get_dest(ir, &ir->compact_instructions[c]);
    if (!ir_opt_is_plain_reg(from) || !ir_opt_is_plain_reg(to) || irop_get_vreg(from) != vr ||
        irop_get_vreg(to) != irop_get_vreg(ve))
      return -1;
    /* The way through e leaves the temp as it was; nobody may look at it. */
    for (int i = 0; i < n; i++)
      if (i != s && i != c && ir->compact_instructions[i].op != TCCIR_OP_NOP)
        for (int o = 0; o < 4; o++)
          if (irop_get_vreg(tcc_ir_op_operand(ir, &ir->compact_instructions[i], o)) == vr)
            return -1;
    last = c;
  }
  if (range_next(ir, last + 1) != range_next(ir, e + 1))
    return -1;
  int32_t val = irop_get_imm32(k);
  return val == 0 || val == 1 ? val : -1;
}

static int range_test_at(TCCIRState *ir, const uint8_t *entry, int i)
{
  int n = ir->next_instruction_index;
  IRQuadCompact *code = ir->compact_instructions;
  int32_t x, x2, c1, c2;
  int j1 = ir_skip_nops_forward(ir, i + 1, n);
  if (j1 >= n || code[j1].op != TCCIR_OP_JUMPIF || !range_cmp_at(ir, i, &x, &c1))
    return 0;
  int cmp2 = ir_skip_nops_forward(ir, j1 + 1, n);
  if (cmp2 >= n || !range_cmp_at(ir, cmp2, &x2, &c2) || x2 != x)
    return 0;
  int use = ir_skip_nops_forward(ir, cmp2 + 1, n);
  if (use >= n || (code[use].op != TCCIR_OP_JUMPIF && code[use].op != TCCIR_OP_SETIF))
    return 0;
  for (int k = i + 1; k <= use; k++)
    if (entry[k / 8] >> (k % 8) & 1)
      return 0;

  int out = ir_skip_nops_forward(ir, (int)tcc_ir_op_dest_imm(ir, &code[j1]), n);
  int next = ir_skip_nops_forward(ir, use + 1, n);
  int tok1 = (int)tcc_ir_op_src1_imm(ir, &code[j1]), tok2 = (int)tcc_ir_op_src1_imm(ir, &code[use]);
  int out_if_true; /* the second condition true: x is out of the range */
  if (range_flags_read_at(ir, out) || range_flags_read_at(ir, next))
    return 0;
  if (code[use].op == TCCIR_OP_SETIF)
  {
    out_if_true = range_setif_other_value(ir, use, out);
    if (out_if_true < 0)
      return 0;
  }
  else
  {
    int taken = ir_skip_nops_forward(ir, (int)tcc_ir_op_dest_imm(ir, &code[use]), n);
    if ((taken != out && next != out) || taken == next || range_flags_read_at(ir, taken))
      return 0;
    out_if_true = taken == out;
  }

  int u1, u2;
  int64_t lo, hi, lo2, hi2;
  if (!range_where_false(tok1, c1, &u1, &lo, &hi) ||
      !range_where_false(out_if_true ? tok2 : invert_condition(tok2), c2, &u2, &lo2, &hi2) || u1 != u2)
    return 0;
  lo = lo > lo2 ? lo : lo2;
  hi = hi < hi2 ? hi : hi2;
  /* An empty range is a constant, one to the end of the type one compare. */
  if (lo > hi || lo == (u1 ? 0 : INT32_MIN) || hi == (u1 ? (int64_t)UINT32_MAX : INT32_MAX))
    return 0;
  int32_t base = (int32_t)(uint32_t)lo;
  int32_t span = (int32_t)(uint32_t)(hi - lo);
  if ((base && !tcc_gen_machine_alu_takes_imm(TCCIR_OP_SUB, base)) ||
      (!tcc_gen_machine_alu_takes_imm(TCCIR_OP_CMP, span) && tcc_gen_machine_alu_takes_imm(TCCIR_OP_CMP, c2)))
    return 0;
  if (tcc_ir_hidden_entry(ir, i + 1, use))
    return 0;

  IROperand xo = tcc_ir_op_get_src1(ir, &code[i]);
  xo.is_unsigned = 1;
  if (base)
  {
    int32_t t = tcc_ir_vreg_alloc_temp(ir);
    if (t < 0)
      return 0;
    IROperand to = irop_make_vreg(t, IROP_BTYPE_INT32);
    to.is_unsigned = 1;
    int at = tcc_ir_pool_add(ir, to);
    tcc_ir_pool_add(ir, xo);
    tcc_ir_pool_add(ir, irop_make_imm32(-1, base, IROP_BTYPE_INT32));
    code[i].op = TCCIR_OP_SUB;
    code[i].operand_base = at;
    xo = to;
  }
  else
    code[i].op = TCCIR_OP_NOP;
  code[j1].op = TCCIR_OP_NOP;
  tcc_ir_op_set_src1(ir, &code[cmp2], xo);
  tcc_ir_op_set_src2(ir, &code[cmp2], irop_make_imm32(-1, span, IROP_BTYPE_INT32));
  tcc_ir_op_set_src1(ir, &code[use], irop_make_imm32(-1, out_if_true ? TOK_UGT : TOK_ULE, IROP_BTYPE_INT32));
  return 1;
}

int tcc_ir_opt_range_test(TCCIRState *ir)
{
  int changes = 0;
  uint8_t *entry = NULL;
  for (int i = 0; i < ir->next_instruction_index; i++)
  {
    if (ir->compact_instructions[i].op != TCCIR_OP_CMP)
      continue;
    if (!entry)
      entry = ir_opt_build_entry_map(ir, NULL, NULL);
    changes += range_test_at(ir, entry, i);
  }
  tcc_free(entry);
  return changes;
}
