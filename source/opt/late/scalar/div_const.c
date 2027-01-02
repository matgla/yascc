/*
 *  TCC IR - Division by a constant without a divide (flat)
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
#include "opt_loop_utils.h"
#include "opt_utils.h"
#include "opt/late/div_const.h"

/* x / d is the high half of x * m, shifted: m is 2^(32+shift) / d rounded up,
 * and the error that makes stays below 1/d for every 32-bit x.  A remainder is
 * x - (x / d) * d.  Runs late, so that value ranges were read off the division
 * itself.  Measured on the RP2350 (docs/plans/o2_size_and_speed_levers.md). */

/* x / d = ((x >> pre) * mul >> 32) >> shift, or with `add`, where mul lacks
 * its bit 32:  h = x * mul >> 32;  (((x - h) >> 1) + h) >> shift.
 * d is not a power of two. */
DivMagic tcc_ir_div_magic_u(uint32_t d)
{
  for (int pre = 0; pre < 2; pre++)
  {
    const int z = pre ? __builtin_ctz(d) : 0;
    const uint32_t odd = d >> z;
    for (int s = 0; s < 32; s++)
    {
      const uint64_t p = (uint64_t)1 << (32 + s), m = p / odd + 1;
      if (m >> 32)
        break;
      if (m * odd - p <= (uint64_t)1 << (s + z))
        return (DivMagic){.mul = (uint32_t)m, .shift = s, .pre = z};
    }
  }
  const int l = 32 - __builtin_clz(d);
  /* 2^(32+l) / d + 1 - 2^32, without a 65th bit */
  const uint64_t r = ((uint64_t)1 << l) - d;
  return (DivMagic){.mul = (uint32_t)((r << 32) / d + 1), .shift = l - 1, .add = 1};
}

/* x / d = (x * (int)mul >> 32, + x with `add`) >> shift, + 1 when x < 0.
 * d >= 3 and not a power of two. */
DivMagic tcc_ir_div_magic_s(uint32_t d)
{
  for (int s = 0;; s++)
  {
    const uint64_t p = (uint64_t)1 << (32 + s), m = p / d + 1;
    if (m * d - p <= (uint64_t)2 << s)
      return (DivMagic){.mul = (uint32_t)m, .shift = s, .add = m >> 31 != 0};
  }
}

typedef struct DivEmit
{
  TCCIRState *ir;
  int at;    /* where the next operation goes */
  int first; /* it takes the place of the division */
  int is_unsigned;
} DivEmit;

static IROperand dc_imm(uint32_t v)
{
  return irop_make_imm32(-1, (int32_t)v, IROP_BTYPE_INT32);
}

static void dc_put(DivEmit *e, TccIrOp op, IROperand dest, IROperand a, IROperand b)
{
  TCCIRState *ir = e->ir;
  /* The first one overwrites, so a jump to the division reaches all of them. */
  if (e->first)
  {
    IRQuadCompact *q = &ir->compact_instructions[e->at];
    q->op = op;
    tcc_ir_set_dest(ir, e->at, dest);
    tcc_ir_set_src1(ir, e->at, a);
    tcc_ir_set_src2(ir, e->at, b);
    e->first = 0;
  }
  else
  {
    const int line = ir->compact_instructions[e->at - 1].line_num;
    insert_instr_at(ir, e->at, op, dest, a, b);
    ir->compact_instructions[e->at].line_num = line;
  }
  e->at++;
}

static IROperand dc_temp(DivEmit *e, TccIrOp op, IROperand a, IROperand b)
{
  IROperand t = irop_make_vreg(tcc_ir_vreg_alloc_temp(e->ir), IROP_BTYPE_INT32);
  t.is_unsigned = e->is_unsigned;
  dc_put(e, op, t, a, b);
  return t;
}

static void dc_udiv(DivEmit *e, IROperand dest, IROperand x, uint32_t d)
{
  const DivMagic m = tcc_ir_div_magic_u(d);
  if (m.pre)
    x = dc_temp(e, TCCIR_OP_SHR, x, dc_imm(m.pre));
  if (!m.shift)
  {
    dc_put(e, TCCIR_OP_MULHU, dest, x, dc_imm(m.mul));
    return;
  }
  IROperand h = dc_temp(e, TCCIR_OP_MULHU, x, dc_imm(m.mul));
  if (m.add)
  {
    IROperand half = dc_temp(e, TCCIR_OP_SHR, dc_temp(e, TCCIR_OP_SUB, x, h), dc_imm(1));
    h = dc_temp(e, TCCIR_OP_ADD, h, half);
  }
  dc_put(e, TCCIR_OP_SHR, dest, h, dc_imm(m.shift));
}

/* 2^k - 1 for a negative x, else 0: what makes a shift round to zero. */
static IROperand dc_bias(DivEmit *e, IROperand x, int k)
{
  if (k > 1)
    x = dc_temp(e, TCCIR_OP_SAR, x, dc_imm(31));
  return dc_temp(e, TCCIR_OP_SHR, x, dc_imm(32 - k));
}

static void dc_sdiv(DivEmit *e, IROperand dest, IROperand x, int32_t d)
{
  const uint32_t ad = d < 0 ? 0u - (uint32_t)d : (uint32_t)d;
  if (!(ad & (ad - 1)))
  {
    const int k = __builtin_ctz(ad);
    IROperand sum = dc_temp(e, TCCIR_OP_ADD, x, dc_bias(e, x, k));
    if (d > 0)
      dc_put(e, TCCIR_OP_SAR, dest, sum, dc_imm(k));
    else
      dc_put(e, TCCIR_OP_SUB, dest, dc_imm(0), dc_temp(e, TCCIR_OP_SAR, sum, dc_imm(k)));
    return;
  }
  const DivMagic m = tcc_ir_div_magic_s(ad);
  IROperand h = dc_temp(e, TCCIR_OP_MULHS, x, dc_imm(m.mul));
  if (m.add)
    h = dc_temp(e, TCCIR_OP_ADD, h, x);
  if (m.shift)
    h = dc_temp(e, TCCIR_OP_SAR, h, dc_imm(m.shift));
  IROperand sign = dc_temp(e, TCCIR_OP_SAR, x, dc_imm(31));
  dc_put(e, TCCIR_OP_SUB, dest, d > 0 ? h : sign, d > 0 ? sign : h);
}

/* A quotient that is still in a register: `x / 10` next to `x % 10`. */
typedef struct DivSeen
{
  int32_t x, q; /* vregs; x < 0: none */
  uint32_t d;
  int is_unsigned;
} DivSeen;

static int dc_expand(TCCIRState *ir, int i, DivSeen *seen)
{
  IRQuadCompact *q = &ir->compact_instructions[i];
  const int is_rem = q->op == TCCIR_OP_UMOD || q->op == TCCIR_OP_IMOD;
  DivEmit e = {.ir = ir, .at = i, .first = 1, .is_unsigned = q->op == TCCIR_OP_UMOD || q->op == TCCIR_OP_UDIV};
  IROperand dest = tcc_ir_op_get_dest(ir, q), x = tcc_ir_op_get_src1(ir, q), k = tcc_ir_op_get_src2(ir, q);
  const int from_mem = x.is_lval && irop_get_vreg(x) >= 0;
  if (!ir_opt_is_plain_reg(dest) || !(from_mem || ir_opt_is_plain_reg(x)) || dest.btype != IROP_BTYPE_INT32 ||
      x.btype != IROP_BTYPE_INT32 || irop_get_tag(k) != IROP_TAG_IMM32 || k.is_lval || tcc_ir_barrel_shift_at(ir, q))
    return 0;
  const uint32_t d = (uint32_t)irop_get_imm32(k), ad = !e.is_unsigned && (int32_t)d < 0 ? 0u - d : d;
  const int pow2 = !(ad & (ad - 1));
  if (ad < 2 || (e.is_unsigned && pow2))
    return 0; /* ssa:fold and ssa:strength have these */

  if (from_mem)
    x = dc_temp(&e, TCCIR_OP_LOAD, x, IROP_NONE);
  const int32_t xv = irop_get_vreg(x), dv = irop_get_vreg(dest);
  if (is_rem && pow2)
  {
    const int n = __builtin_ctz(ad);
    IROperand bias = dc_bias(&e, x, n);
    IROperand low = dc_temp(&e, TCCIR_OP_AND, dc_temp(&e, TCCIR_OP_ADD, x, bias), dc_imm(ad - 1));
    dc_put(&e, TCCIR_OP_SUB, dest, low, bias);
    return e.at - i;
  }
  IROperand quot = dest;
  const int have = seen->x == xv && seen->d == d && seen->is_unsigned == e.is_unsigned;
  if (have)
  {
    quot = irop_make_vreg(seen->q, IROP_BTYPE_INT32);
    quot.is_unsigned = e.is_unsigned;
    if (!is_rem)
    {
      dc_put(&e, TCCIR_OP_ASSIGN, dest, quot, IROP_NONE);
      return 1;
    }
  }
  else
  {
    if (is_rem)
    {
      quot = irop_make_vreg(tcc_ir_vreg_alloc_temp(ir), IROP_BTYPE_INT32);
      quot.is_unsigned = e.is_unsigned;
    }
    if (e.is_unsigned)
      dc_udiv(&e, quot, x, d);
    else
      dc_sdiv(&e, quot, x, (int32_t)d);
    *seen = (DivSeen){.x = dv == xv ? -1 : xv, .q = irop_get_vreg(quot), .d = d, .is_unsigned = e.is_unsigned};
  }
  if (is_rem)
    dc_put(&e, TCCIR_OP_SUB, dest, x, dc_temp(&e, TCCIR_OP_MUL, quot, dc_imm(d)));
  if (is_rem && dv == seen->q)
    seen->x = -1;
  return e.at - i;
}

int tcc_ir_opt_div_const(TCCIRState *ir)
{
  if (!tcc_machine_has_mulhi())
    return 0;
  int changes = 0;
  DivSeen seen = {.x = -1};
  for (int i = 0; i < ir->next_instruction_index; i++)
  {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->is_jump_target || q->op == TCCIR_OP_INLINE_ASM)
      seen.x = -1;
    if (q->op == TCCIR_OP_DIV || q->op == TCCIR_OP_UDIV || q->op == TCCIR_OP_IMOD || q->op == TCCIR_OP_UMOD)
    {
      const int n = dc_expand(ir, i, &seen);
      changes += n > 0;
      i += n > 0 ? n - 1 : 0;
      q = &ir->compact_instructions[i];
      if (n > 0 && tcc_ir_op_dest_vreg(ir, q) != seen.x)
        continue; /* the quotient was written just now */
    }
    if (seen.x >= 0 && irop_config[q->op].has_dest)
    {
      const int32_t dv = tcc_ir_op_dest_vreg(ir, q);
      if (dv == seen.x || dv == seen.q)
        seen.x = -1;
    }
  }
  return changes;
}
