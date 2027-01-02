/*
 *  TCC IR - A clamp to a power of two is one saturate instruction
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

/*     CMP a, #255                a <- a SAT #8
 *     JMP to L1  if "<="
 *     a <- #255
 * L1: CMP a, #0
 *     JMP to L2  if ">="
 *     a <- #0
 * L2:
 *
 * A clamp is written in many orders, with branches, selects or copies, so
 * none of them is matched.  A stretch of code that only compares a value x
 * with constants and moves x and constants around is run instead, for every
 * constant in it, its two neighbours and the ends of both int ranges.  Each
 * compare has one outcome between two neighbouring constants, so there the
 * result is x or one constant: a stretch that clamps the values at both ends
 * clamps every value.  Runs before the allocator, like ra:smulxy: no earlier
 * pass knows SAT. */

#define SAT_MAX_LEN 32    /* instructions in a stretch */
#define SAT_MAX_VARS 6    /* values it writes, and x */
#define SAT_MAX_CONSTS 10

typedef struct SatRun
{
  int n;                  /* values known */
  int32_t vr[SAT_MAX_VARS];
  int32_t val[SAT_MAX_VARS];
  int32_t a, b;           /* the last compare */
  int flags;
} SatRun;

static int sat_word(IROperand o)
{
  return ir_opt_is_plain_reg(o) && o.btype == IROP_BTYPE_INT32;
}

static int sat_imm(IROperand o, int32_t *v)
{
  if (irop_get_tag(o) != IROP_TAG_IMM32 || o.is_lval || o.is_complex)
    return 0;
  *v = irop_get_imm32(o);
  return 1;
}

static int sat_read(const SatRun *r, IROperand o, int32_t *v)
{
  if (sat_imm(o, v))
    return 1;
  if (!sat_word(o))
    return 0;
  for (int k = 0; k < r->n; k++)
    if (r->vr[k] == irop_get_vreg(o))
    {
      *v = r->val[k];
      return 1;
    }
  return 0;
}

static int sat_write(SatRun *r, IROperand o, int32_t v)
{
  int k = 0;
  if (!sat_word(o))
    return 0;
  while (k < r->n && r->vr[k] != irop_get_vreg(o))
    k++;
  if (k == SAT_MAX_VARS)
    return 0;
  if (k == r->n)
    r->vr[r->n++] = irop_get_vreg(o);
  r->val[k] = v;
  return 1;
}

static int sat_holds(const SatRun *r, int tok)
{
  const uint32_t ua = (uint32_t)r->a, ub = (uint32_t)r->b;
  switch (tok)
  {
  case TOK_EQ: return ua == ub;
  case TOK_NE: return ua != ub;
  case TOK_LT: return r->a < r->b;
  case TOK_LE: return r->a <= r->b;
  case TOK_GT: return r->a > r->b;
  case TOK_GE: return r->a >= r->b;
  case TOK_ULT: return ua < ub;
  case TOK_ULE: return ua <= ub;
  case TOK_UGT: return ua > ub;
  case TOK_UGE: return ua >= ub;
  default: return -1;
  }
}

/* Run the instruction at i.  The next one, or -1 where the stretch ends. */
static int sat_step(TCCIRState *ir, SatRun *r, int i)
{
  IRQuadCompact *q = &ir->compact_instructions[i];
  int32_t v, w;
  int c, t;
  switch (q->op)
  {
  case TCCIR_OP_NOP:
    return i + 1;
  case TCCIR_OP_CMP:
    r->flags = sat_read(r, tcc_ir_op_get_src1(ir, q), &r->a) && sat_read(r, tcc_ir_op_get_src2(ir, q), &r->b);
    return r->flags ? i + 1 : -1;
  case TCCIR_OP_ASSIGN:
  case TCCIR_OP_LOAD:
  case TCCIR_OP_STORE:
    return sat_read(r, tcc_ir_op_get_src1(ir, q), &v) && sat_write(r, tcc_ir_op_get_dest(ir, q), v) ? i + 1 : -1;
  case TCCIR_OP_SELECT:
    c = r->flags ? sat_holds(r, (int)tcc_ir_op_cond_imm(ir, q)) : -1;
    if (c < 0 || !sat_read(r, tcc_ir_op_get_src1(ir, q), &v) || !sat_read(r, tcc_ir_op_get_src2(ir, q), &w))
      return -1;
    return sat_write(r, tcc_ir_op_get_dest(ir, q), c ? v : w) ? i + 1 : -1;
  case TCCIR_OP_JUMPIF:
  case TCCIR_OP_JUMP:
    c = q->op == TCCIR_OP_JUMP ? 1 : r->flags ? sat_holds(r, (int)tcc_ir_op_src1_imm(ir, q)) : -1;
    if (c < 1)
      return c < 0 ? -1 : i + 1;
    t = (int)tcc_ir_op_dest_imm(ir, q);
    return t > i ? t : -1;
  default:
    return -1;
  }
}

static int32_t sat_clamp(int32_t x, int32_t lo, int32_t hi)
{
  return x < lo ? lo : x > hi ? hi : x;
}

/* The operand of SAT for a clamp to lo..hi, 0 if it has none. */
static int sat_code(int32_t lo, int32_t hi)
{
  if (hi < 0 || ((uint32_t)hi & ((uint32_t)hi + 1)))
    return 0;
  int bits = 0;
  while (bits < 31 && (hi >> bits))
    bits++;
  if (lo == 0)
    return bits;
  return lo == -hi - 1 && bits < 31 ? SAT_SIGNED | (bits + 1) : 0;
}

/* Every value the run from x0 wrote in [i, end) but `keep` is read there only,
 * and nothing jumps into the middle. */
static int sat_closed(TCCIRState *ir, const SatRun *r, int32_t x0, int32_t keep, int i, int end)
{
  for (int k = 0; k < ir->next_instruction_index; k++)
  {
    IRQuadCompact *q = &ir->compact_instructions[k];
    if (q->op == TCCIR_OP_NOP || (k >= i && k < end))
      continue;
    if (q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF)
    {
      int t = (int)tcc_ir_op_dest_imm(ir, q);
      if (t > i && t < end)
        return 0;
      continue;
    }
    for (int o = 0; o < 4; o++)
    {
      int32_t vr = irop_get_vreg(tcc_ir_op_operand(ir, q, o));
      for (int v = r->val[0] == x0; v < r->n && vr >= 0; v++)
        if (r->vr[v] == vr && vr != keep)
          return 0;
    }
  }
  int next = ir_skip_nops_forward(ir, end, ir->next_instruction_index);
  return !(next < ir->next_instruction_index && ir_op_has(ir->compact_instructions[next].op, IR_HZ_FLAGS_READ)) &&
         !tcc_ir_hidden_entry(ir, i + 1, end - 1);
}

static int sat_try(TCCIRState *ir, int i)
{
  IRQuadCompact *code = ir->compact_instructions;
  IROperand x = tcc_ir_op_get_src1(ir, &code[i]);
  int32_t c;
  if (!sat_word(x) || irop_get_vreg(x) < 0 || !sat_imm(tcc_ir_op_get_src2(ir, &code[i]), &c))
    return 0;

  /* The points to try: the run with each finds out where the stretch ends. */
  int32_t pts[4 + 3 * SAT_MAX_CONSTS] = {INT32_MIN, INT32_MAX, 0, -1};
  int npts = 4;
  int lim = i + SAT_MAX_LEN < ir->next_instruction_index ? i + SAT_MAX_LEN : ir->next_instruction_index;
  for (int k = i; k < lim; k++)
  {
    TccIrOp op = code[k].op;
    if (op == TCCIR_OP_NOP || op == TCCIR_OP_JUMP || op == TCCIR_OP_JUMPIF)
      continue;
    if (op != TCCIR_OP_CMP && op != TCCIR_OP_SELECT && op != TCCIR_OP_ASSIGN && op != TCCIR_OP_LOAD &&
        op != TCCIR_OP_STORE)
    {
      lim = k;
      break;
    }
    for (int o = 1; o < 3; o++)
      if (sat_imm(tcc_ir_op_operand(ir, &code[k], o), &c))
      {
        if (npts + 3 > (int)(sizeof pts / sizeof *pts))
        {
          lim = k;
          break;
        }
        pts[npts++] = (int32_t)((uint32_t)c - 1);
        pts[npts++] = c;
        pts[npts++] = (int32_t)((uint32_t)c + 1);
      }
  }

  /* All runs side by side, each up to the next place they meet. */
  SatRun run[4 + 3 * SAT_MAX_CONSTS];
  int at[4 + 3 * SAT_MAX_CONSTS];
  int best_end = 0, best_code = 0;
  int32_t best_vr = -1;
  for (int p = 0; p < npts; p++)
  {
    memset(&run[p], 0, sizeof run[p]);
    sat_write(&run[p], x, pts[p]);
    at[p] = i;
  }
  for (;;)
  {
    /* the ones behind catch up with the furthest, or overtake it */
    int end = at[0], met = 1;
    for (int p = 1; p < npts; p++)
      end = at[p] > end ? at[p] : end;
    for (int p = 0; p < npts; p++)
      while (at[p] < end)
      {
        /* past lim are constants that are not among the points */
        at[p] = at[p] < lim ? sat_step(ir, &run[p], at[p]) : -1;
        if (at[p] < 0)
          goto done;
      }
    for (int p = 0; p < npts; p++)
      met &= at[p] == end;
    if (!met)
      continue;
    for (int v = 0; v < run[0].n; v++)
    {
      /* the value at either end of int is the clamp's bound */
      int32_t vr = run[0].vr[v], lo = 0, hi = 0;
      int ok = 1;
      for (int p = 0; p < npts && ok; p++)
      {
        int k = 0;
        while (k < run[p].n && run[p].vr[k] != vr)
          k++;
        ok = k < run[p].n;
        if (!ok)
          break;
        if (p == 0)
          lo = run[p].val[k];
        else if (p == 1)
          hi = run[p].val[k];
        else
          ok = run[p].val[k] == sat_clamp(pts[p], lo, hi);
      }
      int sat = ok && lo < hi ? sat_code(lo, hi) : 0;
      if (!sat)
        continue;
      /* A run may have written what the others did not. */
      for (int p = 0; p < npts && sat; p++)
        if (!sat_closed(ir, &run[p], pts[p], vr, i, end))
          sat = 0;
      if (sat)
      {
        best_end = end;
        best_code = sat;
        best_vr = vr;
      }
    }
    for (int p = 0; p < npts; p++)
    {
      at[p] = end < lim ? sat_step(ir, &run[p], end) : -1;
      if (at[p] < 0)
        goto done;
    }
  }
done:
  if (!best_code)
    return 0;
  x.is_unsigned = 0;
  int pool = tcc_ir_pool_add(ir, irop_make_vreg(best_vr, IROP_BTYPE_INT32));
  tcc_ir_pool_add(ir, x);
  tcc_ir_pool_add(ir, irop_make_imm32(-1, best_code, IROP_BTYPE_INT32));
  code = ir->compact_instructions;
  code[i].op = TCCIR_OP_SAT;
  code[i].operand_base = pool;
  for (int k = i + 1; k < best_end; k++)
    code[k].op = TCCIR_OP_NOP;
  return 1;
}

int ra_fuse_sat(TCCIRState *ir)
{
  int changes = 0;
  if (!tcc_machine_has_sat())
    return 0;
  for (int i = 0; i < ir->next_instruction_index; i++)
    if (ir->compact_instructions[i].op == TCCIR_OP_CMP)
      changes += sat_try(ir, i);
  return changes;
}
