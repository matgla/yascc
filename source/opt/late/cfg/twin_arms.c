/*
 *  TCC IR - Two arms that differ in one value are one arm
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

/*     CMP a, b                     CMP a, b
 *     JMP to E  if "<="            T <- b SELECT a  if "<="
 *     CMP a, c                     CMP T, c
 *     V <- c SELECT a  if "<="     V <- c SELECT T  if "<="
 *     JMP to L                     JMP to L
 * E:  CMP b, c                     (not reached)
 *     V <- c SELECT b  if "<="
 * L:
 *
 * a > b ? (a > c ? a : c) : (b > c ? b : c): both arms do the same with a and
 * with b, so the value is chosen first.  Nothing runs that did not run before,
 * loads and stores included. */

#define TWIN_MAX_OPS 8
#define TWIN_MAX_PATH 24

typedef struct TwinArm
{
  int path[TWIN_MAX_PATH]; /* what the arm runs, jumps included */
  int ops_before[TWIN_MAX_PATH];
  int n, jumps;
  int op[TWIN_MAX_OPS];
  int nops;
} TwinArm;

static int twin_op_ok(TCCIRState *ir, const IRQuadCompact *q)
{
  switch (q->op)
  {
  case TCCIR_OP_ADD: case TCCIR_OP_SUB: case TCCIR_OP_MUL:
  case TCCIR_OP_AND: case TCCIR_OP_OR: case TCCIR_OP_XOR:
  case TCCIR_OP_SHL: case TCCIR_OP_SHR: case TCCIR_OP_SAR:
  case TCCIR_OP_CMP: case TCCIR_OP_TEST_ZERO: case TCCIR_OP_SETIF: case TCCIR_OP_SELECT:
  case TCCIR_OP_ASSIGN: case TCCIR_OP_LOAD: case TCCIR_OP_STORE:
    return !tcc_ir_barrel_shift_at(ir, q);
  default:
    return 0;
  }
}

/* Follow the code from i up to the first instruction an arm cannot hold, or to
 * one that `other` runs as well: its place there, or -1. */
static int twin_walk(TCCIRState *ir, TwinArm *a, int i, const TwinArm *other)
{
  int n = ir->next_instruction_index;
  a->n = a->jumps = a->nops = 0;
  for (;;)
  {
    i = ir_skip_nops_forward(ir, i, n);
    if (i >= n)
      return -1;
    for (int k = 0; other && k < other->n; k++)
      if (other->path[k] == i)
        return k;
    if (a->n == TWIN_MAX_PATH)
      return -1;
    a->path[a->n] = i;
    a->ops_before[a->n++] = a->nops;
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_JUMP)
    {
      int t = (int)tcc_ir_op_dest_imm(ir, q);
      if (t <= i)
        return -1;
      i = t;
      a->jumps++;
      continue;
    }
    if (!twin_op_ok(ir, q) || a->nops == TWIN_MAX_OPS)
      return -1;
    a->op[a->nops++] = i++;
  }
}

static int twin_has(const TwinArm *a, int i)
{
  for (int k = 0; k < a->n; k++)
    if (a->path[k] == i)
      return 1;
  return 0;
}

/* Is the arm entered only at its top, by the branch at `jif`?  `lands` is how
 * many of its instructions a jump of its own or that branch leads to. */
static int twin_private(TCCIRState *ir, const TwinArm *a, int jif, int lands)
{
  int n = ir->next_instruction_index, lo = a->path[0], hi = a->path[0];
  for (int k = 1; k < a->n; k++)
  {
    lo = a->path[k] < lo ? a->path[k] : lo;
    hi = a->path[k] > hi ? a->path[k] : hi;
  }
  for (int i = 0; i < n; i++)
  {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if ((q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF) &&
        twin_has(a, ir_skip_nops_forward(ir, (int)tcc_ir_op_dest_imm(ir, q), n)))
      lands--;
  }
  return lands == 0 && lo > jif && !tcc_ir_hidden_entry(ir, lo, hi);
}

static int twin_same_but_vreg(IROperand x, IROperand y)
{
  if (irop_get_tag(x) != IROP_TAG_VREG || irop_get_tag(y) != IROP_TAG_VREG)
    return 0;
  irop_set_vreg(&x, 0);
  irop_set_vreg(&y, 0);
  return memcmp(&x, &y, sizeof x) == 0;
}

/* Does anything outside the arm name vr? */
static int twin_escapes(TCCIRState *ir, const TwinArm *a, int32_t vr)
{
  for (int i = 0; i < ir->next_instruction_index; i++)
  {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP || q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF || twin_has(a, i))
      continue;
    for (int o = 0; o < 4; o++)
      if (irop_get_vreg(tcc_ir_op_operand(ir, q, o)) == vr)
        return 1;
  }
  return 0;
}

static void twin_set_operand(TCCIRState *ir, IRQuadCompact *q, int o, IROperand v)
{
  if (o == 0)
    tcc_ir_op_set_dest(ir, q, v);
  else if (o == 1)
    tcc_ir_op_set_src1(ir, q, v);
  else
    tcc_ir_op_set_src2(ir, q, v);
}

static int twin_try(TCCIRState *ir, int jif)
{
  IRQuadCompact *code = ir->compact_instructions;
  TwinArm a, b;
  int taken = (int)tcc_ir_op_dest_imm(ir, &code[jif]);
  if (taken <= jif)
    return 0;
  twin_walk(ir, &b, taken, NULL);
  if (!b.nops)
    return 0;
  int join = twin_walk(ir, &a, jif + 1, &b);
  if (join <= 0 || a.nops != b.ops_before[join] || !a.nops)
    return 0;
  b.n = join;
  b.nops = a.nops;
  b.jumps = 0;
  for (int k = 0; k < b.n; k++)
    b.jumps += code[b.path[k]].op == TCCIR_OP_JUMP;

  int32_t from[TWIN_MAX_OPS], to[TWIN_MAX_OPS], va = -1, vb = -1;
  int nmap = 0, works = 0;
  uint8_t differs[TWIN_MAX_OPS] = {0};
  for (int k = 0; k < a.nops; k++)
  {
    IRQuadCompact *qa = &code[a.op[k]], *qb = &code[b.op[k]];
    if (qa->op != qb->op)
      return 0;
    works |= qa->op != TCCIR_OP_ASSIGN;
    /* what it reads first, then what it writes */
    for (int s = 1; s <= 4; s++)
    {
      int o = s & 3;
      IROperand x = tcc_ir_op_operand(ir, qa, o), y = tcc_ir_op_operand(ir, qb, o);
      int32_t vx = irop_get_vreg(x), vy = irop_get_vreg(y), mx = vx;
      int def = o == 0 && !x.is_lval && irop_config[qa->op].has_dest;
      int m = 0;
      while (m < nmap && from[m] != vx)
        m++;
      if (m < nmap)
        mx = to[m];
      if (vx == vy && mx == vx)
      {
        if (memcmp(&x, &y, sizeof x))
          return 0;
        if (def && (vx == va || vx == vb))
          return 0;
        continue;
      }
      if (!twin_same_but_vreg(x, y))
        return 0;
      if (mx == vy)
        continue;
      if (def)
      {
        if (m < nmap || TCCIR_DECODE_VREG_TYPE(vx) != TCCIR_VREG_TYPE_TEMP ||
            TCCIR_DECODE_VREG_TYPE(vy) != TCCIR_VREG_TYPE_TEMP || twin_escapes(ir, &a, vx) || twin_escapes(ir, &b, vy))
          return 0;
        from[nmap] = vx;
        to[nmap++] = vy;
        continue;
      }
      /* The one value they differ in: an int, or an address. */
      if (o == 3 || (va >= 0 && (va != vx || vb != vy)) || x.is_complex ||
          (x.is_lval ? PTR_SIZE != 4 : x.btype != IROP_BTYPE_INT32))
        return 0;
      va = vx;
      vb = vy;
      differs[k] |= 1 << o;
    }
  }
  /* Neither value is one the arms make. */
  for (int k = 0; k < a.nops; k++)
  {
    IROperand x = tcc_ir_op_operand(ir, &code[a.op[k]], 0), y = tcc_ir_op_operand(ir, &code[b.op[k]], 0);
    int32_t vx = irop_get_vreg(x), vy = irop_get_vreg(y);
    if (!x.is_lval && va >= 0 && (vx == va || vx == vb || vy == va || vy == vb))
      return 0;
  }
  if (va < 0 || !works || !twin_private(ir, &a, jif, a.jumps - (code[a.path[a.n - 1]].op == TCCIR_OP_JUMP)) ||
      !twin_private(ir, &b, jif, 1 + b.jumps - (code[b.path[b.n - 1]].op == TCCIR_OP_JUMP)))
    return 0;

  int32_t t = tcc_ir_vreg_alloc_temp(ir);
  if (t < 0)
    return 0;
  for (int k = 0; k < a.nops; k++)
    for (int o = 0; o < 3; o++)
      if (differs[k] >> o & 1)
      {
        IROperand x = tcc_ir_op_operand(ir, &code[a.op[k]], o);
        IROperand nw = irop_make_vreg(t, x.btype);
        nw.is_lval = x.is_lval;
        nw.is_unsigned = x.is_unsigned;
        nw.aux = x.aux;
        twin_set_operand(ir, &code[a.op[k]], o, nw);
      }
  int cond = (int)tcc_ir_op_src1_imm(ir, &code[jif]);
  int pool = tcc_ir_pool_add(ir, irop_make_vreg(t, IROP_BTYPE_INT32));
  tcc_ir_pool_add(ir, irop_make_vreg(vb, IROP_BTYPE_INT32));
  tcc_ir_pool_add(ir, irop_make_vreg(va, IROP_BTYPE_INT32));
  tcc_ir_pool_add(ir, irop_make_imm32(-1, cond, VT_INT));
  code[jif].op = TCCIR_OP_SELECT;
  code[jif].operand_base = pool;
  return 1;
}

int tcc_ir_opt_twin_arms(TCCIRState *ir)
{
  int changes = 0;
  for (int i = ir->next_instruction_index - 1; i >= 0; i--)
    if (ir->compact_instructions[i].op == TCCIR_OP_JUMPIF)
      changes += twin_try(ir, i);
  return changes;
}
