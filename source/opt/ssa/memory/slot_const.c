/*
 *  TCC IR - SSA constant frame slots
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

/* ssa:slot_const -- load_cse forgets a frame slot at every call, every store
 * through an unknown pointer and every join.  For a slot nothing unseen can
 * write, none of that matters: a read R takes the constant W stored when
 *
 *   - no address of the slot's object escapes, and every store through one
 *     that stays has a constant offset, so the writes listed are all there are;
 *   - W dominates R;
 *   - every other write X overlapping the bytes R reads strictly dominates W,
 *     or comes after R in the code with no jump from there back over R, or W
 *     is in R's block with no such X between them.
 *
 * Then W is the last write on every path to R.  A path from X to R avoiding W
 * would, after a path from the entry to X avoiding W (one exists: W does not
 * dominate X), reach R without W.  Loops need no special case.
 *
 * The same holds for a register W stored, if it has a single definition.
 *
 * A slot something unseen can write still keeps what W stored up to the next
 * call or store through a pointer that names no slot, in W's own block. */

#define USING_GLOBALS
#include "ir.h"
#include "opt.h"
#include "ssa_opt.h"
#include "opt_alias.h"
#include "op_props.h"
#include <limits.h>

#define SC_NONE INT_MAX       /* no frame address */
#define SC_MANY (INT_MAX - 1) /* an address of some frame object */
#define SC_MAX_WRITES 1024
#define SC_MAX_RUN 32
#define SC_PARAM_BAND 0x20000000
#define SC_PARAM_STRIDE 64
#define SC_PARAM_MAX 4096

typedef struct
{
  int lo, hi; /* frame bytes written */
  int instr;
  int known;  /* VAL is what was stored, and its type that of the access */
  int btype;
  IROperand val;
} ScWrite;

typedef struct
{
  IRSSAOptCtx *ctx;
  TCCIRState *ir;
  int32_t *base[4]; /* by vreg type: the start of the object its value points into, SC_NONE, SC_MANY */
  int nbase[4];
  int *bad; /* starts of the objects with writes not listed */
  int nbad, badcap;
  int all_bad;  /* an address of some object, not known which, is out of sight */
  int overflow; /* too many writes to list */
  int *barrier; /* by instruction: the last one before it that may write any object out of sight, -1 */
  int *crossed; /* by instruction: > 0 when a jump from it or below goes back to it or above */
  uint8_t *param_set;      /* by position: the parameter is assigned somewhere */
  uint8_t *param_has_addr; /* by position: &Pp appears in this non-variadic function */
  int any_param_addr;
  ScWrite *w;
  int nw, wcap;
  int yf_writes; /* -fyasc-facts: calls listed as writes of what they are handed */
} ScState;

static int sc_is_float(int btype)
{
  return btype == IROP_BTYPE_FLOAT32 || btype == IROP_BTYPE_FLOAT64;
}

static int sc_is_frame_addr(IROperand op)
{
  return irop_get_tag(op) == IROP_TAG_STACKOFF && irop_get_vreg(op) < 0 && irop_is_local(op) && !op.is_lval &&
         !irop_is_llocal(op);
}

static int sc_is_frame_slot(IROperand op)
{
  return irop_get_tag(op) == IROP_TAG_STACKOFF && irop_get_vreg(op) < 0 && irop_is_local(op) && op.is_lval &&
         !irop_is_llocal(op) && !op.is_param;
}

static int sc_param_trackable(const TCCIRState *ir, int p)
{
  if (ir->is_variadic || p < 0 || p >= ir->next_parameter || p >= SC_PARAM_MAX)
    return 0;
  if (p >= ir->parameters_live_intervals_size)
    return 1;
  const IRLiveInterval *li = &ir->parameters_live_intervals[p];
  return !li->is_struct && !li->nested_home && !li->is_volatile && !li->is_complex;
}

static int sc_is_param_off(const TCCIRState *ir, int off, int *out_p)
{
  if (ir->is_variadic || off < SC_PARAM_BAND)
    return 0;
  int rel = off - SC_PARAM_BAND;
  int p = rel / SC_PARAM_STRIDE;
  if (!sc_param_trackable(ir, p))
    return 0;
  if (out_p)
    *out_p = p;
  return 1;
}

static int sc_param_addr_op(const TCCIRState *ir, IROperand op, int *out_p)
{
  int32_t vr = irop_get_vreg(op);
  if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_PARAM)
    return 0;
  if (irop_get_tag(op) != IROP_TAG_STACKOFF || !irop_is_local(op) || op.is_lval || irop_is_llocal(op))
    return 0;
  int p = TCCIR_DECODE_VREG_POSITION(vr);
  if (!sc_param_trackable(ir, p))
    return 0;
  if (out_p)
    *out_p = p;
  return 1;
}

static int sc_tracked_param_value_off(ScState *s, IROperand op, int *out_off)
{
  int32_t vr = irop_get_vreg(op);
  if (!s->any_param_addr || vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_PARAM || !irop_is_vreg_value(op))
    return 0;
  int p = TCCIR_DECODE_VREG_POSITION(vr);
  if (p < 0 || p >= s->ir->next_parameter || !s->param_has_addr[p])
    return 0;
  *out_off = SC_PARAM_BAND + p * SC_PARAM_STRIDE;
  return 1;
}

static int32_t *sc_base(ScState *s, int32_t vr)
{
  if (vr < 0)
    return NULL;
  int t = TCCIR_DECODE_VREG_TYPE(vr), p = TCCIR_DECODE_VREG_POSITION(vr);
  return t >= 1 && t <= 3 && p < s->nbase[t] ? &s->base[t][p] : NULL;
}

/* Without a guard byte above each object (-g) a pointer one past the end of an
 * array is the next object's address: `f(t + 4)` may write t[3].  The object
 * below the one at BASE when the two can be confused, else BASE. */
static int sc_object_below(ScState *s, int base)
{
  int lo, hi;
  if (sc_is_param_off(s->ir, base, NULL))
    return base;
  if (!tcc_ir_frame_object_at(s->ir, base - 1, &lo, &hi) || hi != base)
    return base;
  int size = tcc_ir_frame_object_size_at(s->ir, lo);
  return size >= 0 && lo + size < hi ? base : lo;
}

static void sc_poison(ScState *s, int base)
{
  if (base == SC_NONE)
    return;
  if (base == SC_MANY)
  {
    s->all_bad = 1;
    return;
  }
  for (int k = 0; k < s->nbad; k++)
    if (s->bad[k] == base)
      return;
  if (s->nbad == s->badcap)
  {
    s->badcap = s->badcap ? 2 * s->badcap : 8;
    s->bad = tcc_realloc(s->bad, sizeof *s->bad * s->badcap);
  }
  s->bad[s->nbad++] = base;
  int below = sc_object_below(s, base);
  if (below != base)
    sc_poison(s, below);
}

/* The object an address at OFF points into; SC_MANY when no object is known there. */
static int sc_object(ScState *s, int off)
{
  int lo, hi, p;
  if (sc_is_param_off(s->ir, off, &p))
    return SC_PARAM_BAND + p * SC_PARAM_STRIDE;
  if (tcc_ir_frame_object_at(s->ir, off, &lo, &hi))
    return lo;
  if (tcc_ir_frame_object_at(s->ir, off - 1, &lo, &hi))
    return lo;
  return SC_MANY;
}

/* What the value (not a deref) of OP points into. */
static int sc_value_base(ScState *s, IROperand op)
{
  int p;
  if (sc_param_addr_op(s->ir, op, &p))
    return s->param_has_addr && s->param_has_addr[p] ? SC_PARAM_BAND + p * SC_PARAM_STRIDE : SC_MANY;
  if (sc_is_frame_addr(op))
    return op.is_param ? SC_MANY : sc_object(s, irop_get_stack_offset(op));
  int tag = irop_get_tag(op);
  if (irop_get_vreg(op) < 0 || irop_is_sym(op) || (tag == IROP_TAG_VREG && op.is_lval) ||
      (tag == IROP_TAG_STACKOFF && irop_is_llocal(op)) || (tag != IROP_TAG_VREG && tag != IROP_TAG_STACKOFF))
    return SC_NONE;
  int32_t *b = sc_base(s, irop_get_vreg(op));
  return b ? *b : SC_NONE;
}

static int sc_merge(int32_t *into, int b)
{
  if (b == SC_NONE || *into == SC_MANY || *into == b)
    return 0;
  *into = *into == SC_NONE ? b : SC_MANY;
  return 1;
}

/* The result is an address into the object its address operand points into. */
static int sc_derives(int op)
{
  return op == TCCIR_OP_ASSIGN || op == TCCIR_OP_LEA || op == TCCIR_OP_ADD || op == TCCIR_OP_SUB ||
         op == TCCIR_OP_SELECT || op == TCCIR_OP_LOAD || op == TCCIR_OP_STORE;
}

/* A variable read back through its own address would hand out what it holds. */
static int sc_var_is_private(ScState *s, int32_t vr)
{
  if (TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP)
    return 1;
  IRLiveInterval *li = tcc_ir_vreg_live_interval(s->ir, vr);
  return li && !li->addrtaken;
}

/* Fills base[] to a fixpoint; 0 when a vreg is out of range or it did not settle. */
static int sc_build_bases(ScState *s)
{
  TCCIRState *ir = s->ir;
  IRSSAState *ssa = s->ctx->ssa;
  IRCFG *cfg = s->ctx->cfg;
  int max_temp = ir->next_temporary_variable;
  if (s->ctx->vinfo_cap > max_temp)
    max_temp = s->ctx->vinfo_cap;
  if (ssa && ssa->next_ssa_vreg >= 0 &&
      TCCIR_DECODE_VREG_TYPE(ssa->next_ssa_vreg) == TCCIR_VREG_TYPE_TEMP)
  {
    int sp = TCCIR_DECODE_VREG_POSITION(ssa->next_ssa_vreg);
    if (sp > max_temp)
      max_temp = sp;
  }
  s->nbase[TCCIR_VREG_TYPE_VAR] = ir->next_local_variable;
  s->nbase[TCCIR_VREG_TYPE_TEMP] = max_temp;
  s->nbase[TCCIR_VREG_TYPE_PARAM] = ir->next_parameter;
  for (int t = 1; t <= 3; t++)
  {
    s->base[t] = tcc_malloc(sizeof(int32_t) * (s->nbase[t] + 1));
    for (int p = 0; p <= s->nbase[t]; p++)
      s->base[t][p] = SC_NONE;
  }
  for (int round = 0; round < 32; round++)
  {
    int changed = 0;
    for (int i = 0; i < ir->next_instruction_index; i++)
    {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (!sc_derives(q->op))
        continue;
      IROperand d = tcc_ir_op_get_dest(ir, q);
      if (!irop_dest_defines_vreg(d))
        continue;
      int b = irop_config[q->op].has_src1 ? sc_value_base(s, tcc_ir_op_get_src1(ir, q)) : SC_NONE;
      int b2 = irop_config[q->op].has_src2 ? sc_value_base(s, tcc_ir_op_get_src2(ir, q)) : SC_NONE;
      if (b == SC_NONE && b2 == SC_NONE)
        continue;
      int32_t *db = sc_base(s, irop_get_vreg(d));
      if (!db)
        return 0;
      changed |= sc_merge(db, b);
      changed |= sc_merge(db, b2);
    }
    for (int b = 0; ssa && ssa->block_phis && b < cfg->num_blocks; b++)
      for (IRPhiNode *phi = ssa->block_phis[b]; phi; phi = phi->next)
        for (int k = 0; k < phi->num_operands; k++)
        {
          int32_t *from = sc_base(s, phi->operands[k].vreg);
          if (!from || *from == SC_NONE)
            continue;
          int32_t *db = sc_base(s, phi->dest_vreg);
          if (!db)
            return 0;
          changed |= sc_merge(db, *from);
        }
    if (!changed)
      return 1;
  }
  return 0;
}

static int sc_width(IROperand op)
{
  int bt = irop_get_btype(op);
  if (op.is_complex || irop_is_ldouble(op) || bt == IROP_BTYPE_STRUCT)
    return 0;
  return ir_opt_store_btype_size_bytes(bt);
}

static int sc_resolve_addr(ScState *s, int32_t vr, int *out_off)
{
  int32_t slot;
  if (ssa_opt_resolve_frame_addr(s->ctx, vr, out_off, &slot))
    return 1;
  if (!s->any_param_addr)
    return 0;
  TCCIRState *ir = s->ir;
  int acc = 0;
  for (int hop = 0; hop < 16; hop++)
  {
    if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
      return 0;
    IRSSAVregInfo *vi = ssa_opt_vinfo(s->ctx, vr);
    if (!vi || vi->def_instr < 0 || ssa_opt_def_total(vi) != 1)
      return 0;
    IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
    IROperand src = irop_config[dq->op].has_src1 ? tcc_ir_op_get_src1(ir, dq) : IROP_NONE;
    int p = -1;
    int direct = sc_param_addr_op(ir, src, &p) && s->param_has_addr[p];
    int copy = irop_get_tag(src) == IROP_TAG_VREG && !src.is_lval && !irop_is_local(src) && !irop_is_llocal(src);
    if (dq->op == TCCIR_OP_ASSIGN || dq->op == TCCIR_OP_LEA)
    {
      if (direct)
      {
        if (acc < 0 || acc >= SC_PARAM_STRIDE)
          return 0;
        *out_off = SC_PARAM_BAND + p * SC_PARAM_STRIDE + acc;
        return 1;
      }
      if (dq->op == TCCIR_OP_ASSIGN && copy)
      {
        vr = irop_get_vreg(src);
        continue;
      }
      return 0;
    }
    if (dq->op == TCCIR_OP_ADD || dq->op == TCCIR_OP_SUB)
    {
      if (tcc_ir_op_src2_tag(ir, dq) != IROP_TAG_IMM32 || tcc_ir_op_src2_is_lval(ir, dq))
        return 0;
      int d = tcc_ir_op_src2_imm32(ir, dq);
      acc += dq->op == TCCIR_OP_ADD ? d : -d;
      if (direct)
      {
        if (acc < 0 || acc >= SC_PARAM_STRIDE)
          return 0;
        *out_off = SC_PARAM_BAND + p * SC_PARAM_STRIDE + acc;
        return 1;
      }
      if (copy)
      {
        vr = irop_get_vreg(src);
        continue;
      }
      return 0;
    }
    return 0;
  }
  return 0;
}

static int sc_const_index_imm32(ScState *s, IRQuadCompact *q, int32_t *out_idx)
{
  TCCIRState *ir = s->ir;
  if (tcc_ir_op_src2_tag(ir, q) == IROP_TAG_IMM32 && !tcc_ir_op_src2_is_lval(ir, q))
  {
    *out_idx = tcc_ir_op_src2_imm32(ir, q);
    return 1;
  }
  IROperand idx = tcc_ir_op_get_src2(ir, q);
  int32_t vr = irop_get_vreg(idx);
  if (irop_get_tag(idx) != IROP_TAG_VREG || idx.is_lval || irop_is_local(idx) || irop_is_llocal(idx) ||
      vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  const IRSSAVregInfo *vi = ssa_opt_vinfo(s->ctx, vr);
  if (!vi || vi->def_instr < 0 || ssa_opt_def_total(vi) != 1)
    return 0;
  IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
  if (dq->op != TCCIR_OP_ASSIGN)
    return 0;
  IROperand c = tcc_ir_op_get_src1(ir, dq);
  if (irop_get_tag(c) != IROP_TAG_IMM32 || c.is_lval || irop_is_sym(c))
    return 0;
  *out_idx = irop_get_imm32(c);
  return 1;
}

/* base + (index << scale), both constant, as a frame offset. */
static int sc_indexed_off(ScState *s, IRQuadCompact *q, IROperand base, int *off)
{
  IROperand scale = tcc_ir_op_get_scale(s->ir, q);
  int p = -1;
  int32_t idx_imm = 0;
  if (sc_is_frame_addr(base) && !base.is_param)
    *off = irop_get_stack_offset(base);
  else if (s->any_param_addr && sc_param_addr_op(s->ir, base, &p) && s->param_has_addr[p])
    *off = SC_PARAM_BAND + p * SC_PARAM_STRIDE;
  else if (irop_get_tag(base) != IROP_TAG_VREG || base.is_lval || !sc_resolve_addr(s, irop_get_vreg(base), off))
    return 0;
  if (!irop_is_none(scale) && (irop_get_tag(scale) != IROP_TAG_IMM32 || (unsigned)irop_get_imm32(scale) > 3))
    return 0;
  if (!sc_const_index_imm32(s, q, &idx_imm))
    return 0;
  int base_p = -1;
  int was_param = sc_is_param_off(s->ir, *off, &base_p);
  int delta = (int)((uint32_t)idx_imm << (irop_is_none(scale) ? 0 : irop_get_imm32(scale)));
  if (was_param)
  {
    int rel = (*off - (SC_PARAM_BAND + base_p * SC_PARAM_STRIDE)) + delta;
    if (rel < 0 || rel >= SC_PARAM_STRIDE)
      return 0;
  }
  *off += delta;
  return 1;
}

/* The frame offset lvalue OP names: the slot itself, or a resolved pointer's target. */
static int sc_lval_off(ScState *s, IROperand op, int *off)
{
  if (sc_is_frame_slot(op))
  {
    *off = irop_get_stack_offset(op);
    return 1;
  }
  return irop_get_tag(op) == IROP_TAG_VREG && op.is_lval && !irop_is_local(op) && !irop_is_llocal(op) &&
         sc_resolve_addr(s, irop_get_vreg(op), off);
}

static void sc_add_write(ScState *s, int i, int off, int size, int btype, const IROperand *val)
{
  if (s->nw == SC_MAX_WRITES)
  {
    s->overflow = 1;
    return;
  }
  if (s->nw == s->wcap)
  {
    s->wcap = s->wcap ? 2 * s->wcap : 32;
    s->w = tcc_realloc(s->w, sizeof *s->w * s->wcap);
  }
  ScWrite *w = &s->w[s->nw++];
  w->lo = off;
  w->hi = off + size;
  w->instr = i;
  w->known = val != NULL;
  w->btype = btype;
  if (val)
    w->val = *val;
}

/* Instruction I writes somewhere into the object at BASE, and into any object
 * out of sight when the pointer it goes through came back from memory. */
static void sc_unknown_write(ScState *s, int i, int base)
{
  int lo, hi, p;
  s->barrier[i] = i;
  if (base == SC_NONE)
    return;
  if (sc_is_param_off(s->ir, base, &p))
  {
    lo = SC_PARAM_BAND + p * SC_PARAM_STRIDE;
    sc_add_write(s, i, lo, SC_PARAM_STRIDE, 0, NULL);
    return;
  }
  if (base == SC_MANY || !tcc_ir_frame_object_at(s->ir, base, &lo, &hi))
    lo = INT_MIN / 2, hi = INT_MAX / 2; /* all of the frame */
  else
    lo = sc_object_below(s, lo);
  sc_add_write(s, i, lo, hi - lo, 0, NULL);
}

/* A constant, or an address fixed for the life of the frame. */
static int sc_is_const_value(IROperand v)
{
  if (v.is_lval || v.is_complex || irop_is_ldouble(v))
    return 0;
  return irop_is_immediate(v) || (sc_is_frame_addr(v) && !v.is_param) || (irop_is_sym(v) && irop_get_vreg(v) < 0);
}

/* A register that holds one value from its definition on.  That definition
 * dominates the write, so by the argument above no path from a later run of it
 * reaches the read without the write. */
static int sc_is_reg_value(ScState *s, IROperand v)
{
  int32_t vr = irop_get_vreg(v);
  int bt = irop_get_btype(v);
  const int narrow = bt == IROP_BTYPE_INT8 || bt == IROP_BTYPE_INT16;
  if (vr < 0 || irop_get_tag(v) != IROP_TAG_VREG || v.is_lval || v.is_complex || irop_is_ldouble(v) ||
      (bt != IROP_BTYPE_INT32 && bt != IROP_BTYPE_INT64 && !sc_is_float(bt) && !narrow))
    return 0;
  if (narrow && TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  if (TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP)
    return ssa_opt_def_total(ssa_opt_vinfo(s->ctx, vr)) == 1;
  /* The use lists know no parameters. */
  return TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_PARAM && TCCIR_DECODE_VREG_POSITION(vr) < s->ir->next_parameter &&
         !s->param_set[TCCIR_DECODE_VREG_POSITION(vr)] && sc_var_is_private(s, vr);
}

/* V, or the constant V is a copy of: one wider than a word stays in a register. */
static IROperand sc_stored_value(ScState *s, IROperand v)
{
  int32_t vr = irop_get_vreg(v);
  if (!sc_is_reg_value(s, v) || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return v;
  const IRSSAVregInfo *vi = ssa_opt_vinfo(s->ctx, vr);
  if (vi->def_instr < 0 || s->ir->compact_instructions[vi->def_instr].op != TCCIR_OP_ASSIGN)
    return v;
  IROperand c = tcc_ir_op_get_src1(s->ir, &s->ir->compact_instructions[vi->def_instr]);
  return irop_is_immediate(c) && irop_get_vreg(c) < 0 && irop_get_btype(c) == irop_get_btype(v) ? c : v;
}

static int sc_is_rodata_image(TCCIRState *ir, IROperand op, int bc_size,
                              const Section **out_sec, unsigned long *out_off)
{
  if (!tcc_state || bc_size <= 0 || irop_get_tag(op) != IROP_TAG_SYMREF ||
      op.is_lval || irop_is_local(op) || irop_is_llocal(op))
    return 0;
  IRPoolSymref *sr = irop_get_symref_ex(ir, op);
  Sym *sym = sr ? sr->sym : NULL;
  if (!sym || sym->a.weak || sym->a.dllimport || sym->a.tentative ||
      (sym->type.t & (VT_VLA | VT_VOLATILE)))
    return 0;
  const CType *t = &sym->type;
  for (int depth = 0; (t->t & VT_ARRAY) && t->ref && depth < 16; depth++)
    t = &t->ref->type;
  if (!(t->t & VT_CONSTANT) || (t->t & VT_VOLATILE))
    return 0;
  ElfSym *esym = elfsym(sym);
  if (!esym || esym->st_shndx == SHN_UNDEF || esym->st_shndx == SHN_COMMON ||
      esym->st_shndx >= (unsigned)tcc_state->nb_sections ||
      ELFW(ST_BIND)(esym->st_info) == STB_WEAK)
    return 0;
  Section *sec = tcc_state->sections[esym->st_shndx];
  if (!sec || (sec->sh_flags & SHF_WRITE) || sec->sh_type == SHT_NOBITS || !sec->data)
    return 0;
  int64_t base_off = (int64_t)esym->st_value + sr->addend;
  if (base_off < 0 || (uint64_t)base_off + (uint64_t)bc_size > (uint64_t)sec->data_offset)
    return 0;
  if (out_sec)
    *out_sec = sec;
  if (out_off)
    *out_off = (unsigned long)base_off;
  return 1;
}

/* Lists what instruction I writes to the frame, or poisons the object. */
static void sc_note_write(ScState *s, int i, IRQuadCompact *q)
{
  TCCIRState *ir = s->ir;
  if (q->op == TCCIR_OP_LOAD_POSTINC || q->op == TCCIR_OP_STORE_POSTINC)
  {
    int p_off;
    if (sc_tracked_param_value_off(s, tcc_ir_op_get_src1(ir, q), &p_off))
      sc_add_write(s, i, p_off, SC_PARAM_STRIDE, 0, NULL);
  }
  if (!irop_config[q->op].has_dest)
    return;
  IROperand d = tcc_ir_op_get_dest(ir, q), acc = d;
  int indexed = q->op == TCCIR_OP_STORE_INDEXED, off, size, resolved;
  int vreg_base = irop_get_tag(d) == IROP_TAG_VREG;
  if (!indexed && q->op != TCCIR_OP_STORE_POSTINC && q->op != TCCIR_OP_BLOCK_COPY && irop_dest_defines_vreg(d))
  {
    int32_t dvr = irop_get_vreg(d);
    if (s->any_param_addr && dvr >= 0 && TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_PARAM)
    {
      int p = TCCIR_DECODE_VREG_POSITION(dvr);
      if (p >= 0 && p < ir->next_parameter && s->param_has_addr[p])
      {
        off = SC_PARAM_BAND + p * SC_PARAM_STRIDE;
        size = sc_width(d);
        if (!size)
        {
          sc_add_write(s, i, off, SC_PARAM_STRIDE, 0, NULL);
          return;
        }
        IROperand v = (q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_ASSIGN) ? sc_stored_value(s, tcc_ir_op_get_src1(ir, q))
                                                                            : IROP_NONE;
        int known = !irop_is_none(v) && !tcc_ir_access_is_volatile(ir, d) &&
                    sc_is_float(irop_get_btype(v)) == sc_is_float(irop_get_btype(d)) &&
                    (sc_is_const_value(v) ||
                     (sc_is_reg_value(s, v) &&
                      (irop_get_btype(v) == irop_get_btype(d) || (irop_get_btype(v) == IROP_BTYPE_INT32 && size < 4))));
        sc_add_write(s, i, off, size, irop_get_btype(d), known ? &v : NULL);
        return;
      }
    }
  }
  if (q->op == TCCIR_OP_STORE_POSTINC || q->op == TCCIR_OP_BLOCK_COPY)
  {
    if (q->op == TCCIR_OP_BLOCK_COPY && irop_get_tag(d) == IROP_TAG_STACKOFF && irop_get_vreg(d) < 0 && !d.is_param &&
        !irop_is_llocal(d) && tcc_ir_op_src2_is_imm(ir, q))
    {
      int bc_size = (int)tcc_ir_op_src2_imm(ir, q);
      IROperand bc_src = tcc_ir_op_get_src1(ir, q);
      int known = !tcc_ir_access_is_volatile(ir, d) &&
                  sc_is_rodata_image(ir, bc_src, bc_size, NULL, NULL);
      sc_add_write(s, i, irop_get_stack_offset(d), bc_size, IROP_BTYPE_STRUCT, known ? &bc_src : NULL);
      return;
    }
    d.is_lval = 0;
    sc_unknown_write(s, i, sc_value_base(s, d));
    return;
  }
  if (indexed)
  {
    int p = -1;
    if (!sc_is_frame_addr(d) && !(s->any_param_addr && sc_param_addr_op(ir, d, &p) && s->param_has_addr[p]) &&
        !(vreg_base && sc_value_base(s, d) != SC_NONE))
    {
      s->barrier[i] = i;
      return;
    }
    acc = tcc_ir_op_get_src1(ir, q);
    resolved = sc_indexed_off(s, q, d, &off);
  }
  else
  {
    if (irop_is_llocal(d))
      s->barrier[i] = i;
    if (!d.is_lval || irop_is_llocal(d))
      return;
    if (vreg_base)
    {
      IROperand p = d;
      p.is_lval = 0;
      if (sc_value_base(s, p) == SC_NONE)
      {
        s->barrier[i] = i;
        return;
      }
    }
    else if (irop_get_tag(d) != IROP_TAG_STACKOFF || irop_get_vreg(d) >= 0 || d.is_param)
      return;
    resolved = sc_lval_off(s, d, &off);
  }
  size = sc_width(acc);
  if (!resolved || !size)
  {
    d.is_lval = 0;
    sc_unknown_write(s, i, sc_value_base(s, d));
    return;
  }
  IROperand v = (q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_ASSIGN || indexed)
                    ? sc_stored_value(s, tcc_ir_op_get_src1(ir, q))
                    : IROP_NONE;
  int known = !irop_is_none(v) && !tcc_ir_access_is_volatile(ir, d) &&
              sc_is_float(irop_get_btype(v)) == sc_is_float(irop_get_btype(acc)) &&
              (sc_is_const_value(v) || (sc_is_reg_value(s, v) && (irop_get_btype(v) == irop_get_btype(acc) ||
                                                                  (irop_get_btype(v) == IROP_BTYPE_INT32 && size < 4))));
  sc_add_write(s, i, off, size, irop_get_btype(acc), known ? &v : NULL);
}

/* Poisons every object whose address instruction I lets out of sight. */
static void sc_note_escapes(ScState *s, IRQuadCompact *q)
{
  TCCIRState *ir = s->ir;
  int op = q->op, ro = 0;
  IROperand o[4];
  int n = 0;
  if (op == TCCIR_OP_CMP || op == TCCIR_OP_TEST_ZERO)
    return;
  if (sc_derives(op))
  {
    IROperand d = tcc_ir_op_get_dest(ir, q);
    if (irop_dest_defines_vreg(d) && sc_var_is_private(s, irop_get_vreg(d)))
      return;
  }
  if (op == TCCIR_OP_FUNCPARAMVAL && ir->yf_calls)
  {
    uint32_t enc = (uint32_t)tcc_ir_op_src2_imm(ir, q);
    if (tcc_ir_yf_param(ir, TCCIR_DECODE_CALL_ID(enc), TCCIR_DECODE_PARAM_IDX(enc), &ro))
      return; /* not kept; what the call writes through it is listed there */
  }
  /* The base of an access is not handed on by it. */
  if (irop_config[op].has_src1 && op != TCCIR_OP_LOAD_INDEXED && op != TCCIR_OP_BLOCK_COPY && op != TCCIR_OP_PREFETCH)
    o[n++] = tcc_ir_op_get_src1(ir, q);
  if (irop_config[op].has_src2)
    o[n++] = tcc_ir_op_get_src2(ir, q);
  if (tcc_ir_op_is_mac(op))
    o[n++] = tcc_ir_op_get_accum(ir, q);
  for (int k = 0; k < n; k++)
    sc_poison(s, sc_value_base(s, o[k]));
}

/* -fyasc-facts: the call I may write what it is handed by address. */
static void sc_note_call_writes(ScState *s, int i)
{
  TCCIRState *ir = s->ir;
  const uint32_t id = TCCIR_DECODE_CALL_ID((uint32_t)tcc_ir_op_src2_imm(ir, &ir->compact_instructions[i]));
  for (int j = 0; j < i; j++)
  {
    IRQuadCompact *p = &ir->compact_instructions[j];
    int ro = 0;
    if (p->op != TCCIR_OP_FUNCPARAMVAL)
      continue;
    const uint32_t enc = (uint32_t)tcc_ir_op_src2_imm(ir, p);
    if (TCCIR_DECODE_CALL_ID(enc) != id || !tcc_ir_yf_param(ir, id, TCCIR_DECODE_PARAM_IDX(enc), &ro) || ro)
      continue;
    const int base = sc_value_base(s, tcc_ir_op_get_src1(ir, p));
    if (base == SC_NONE)
      continue;
    sc_unknown_write(s, i, base);
    s->yf_writes++;
  }
}

static int sc_is_bad(ScState *s, int off)
{
  int b = sc_object(s, off);
  if (b == SC_MANY)
    return s->nbad > 0; /* no object to ask about */
  for (int k = 0; k < s->nbad; k++)
    if (s->bad[k] == b)
      return 1;
  return 0;
}

/* Instruction A runs before B on every path to B. */
static int sc_dominates(IRCFG *cfg, int a, int b)
{
  int ba = cfg->instr_to_block[a], bb = cfg->instr_to_block[b];
  if (ba < 0 || bb < 0)
    return 0;
  return ba == bb ? a < b : tcc_ir_cfg_dominates(cfg, ba, bb);
}

/* The one write every path to I passes last, for the bytes [lo, hi). */
static const ScWrite *sc_last_write(ScState *s, int i, int lo, int hi)
{
  IRCFG *cfg = s->ctx->cfg;
  const ScWrite *last = NULL;
  /* The nearest one above in the block is last whatever is written elsewhere. */
  for (int k = 0; k < s->nw && s->w[k].instr < i; k++)
    if (s->w[k].lo < hi && lo < s->w[k].hi && cfg->instr_to_block[s->w[k].instr] == cfg->instr_to_block[i])
      last = &s->w[k];
  if (last)
    return last;
  for (int k = 0; k < s->nw; k++)
  {
    const ScWrite *w = &s->w[k];
    if (w->lo >= hi || lo >= w->hi || (w->instr > i && !s->crossed[i]))
      continue;
    if (!last)
      last = w;
    else if (sc_dominates(cfg, last->instr, w->instr))
      last = w;
    else if (!sc_dominates(cfg, w->instr, last->instr))
      return NULL;
  }
  return last && sc_dominates(cfg, last->instr, i) ? last : NULL;
}

/* Straight code leads from A to B, but for exits on the way: the copies of an
 * unrolled loop, before their tests fold. */
static int sc_same_run(const IRCFG *cfg, int a, int b)
{
  for (int k = 0; b != a; k++)
  {
    if (k == SC_MAX_RUN || cfg->blocks[b].num_preds != 1)
      return 0;
    b = cfg->blocks[b].preds[0];
  }
  return 1;
}

static int sc_run_has_call(ScState *s, int w_instr, int r_instr)
{
  const IRCFG *cfg = s->ctx->cfg;
  const TCCIRState *ir = s->ir;
  int wb = cfg->instr_to_block[w_instr], b = cfg->instr_to_block[r_instr];
  if (wb < 0 || b < 0)
    return 1;
  if (wb == b)
  {
    for (int k = w_instr + 1; k < r_instr; k++)
      if (ir_op_has(ir->compact_instructions[k].op, IR_HZ_CALL))
        return 1;
    return 0;
  }
  for (int k = cfg->blocks[b].start_idx; k < r_instr; k++)
    if (ir_op_has(ir->compact_instructions[k].op, IR_HZ_CALL))
      return 1;
  for (int hop = 0; b != wb && hop < SC_MAX_RUN; hop++)
  {
    b = cfg->blocks[b].preds[0];
    int lo = b == wb ? w_instr + 1 : cfg->blocks[b].start_idx;
    int hi = cfg->blocks[b].end_idx;
    for (int k = lo; k < hi; k++)
      if (ir_op_has(ir->compact_instructions[k].op, IR_HZ_CALL))
        return 1;
  }
  return 0;
}

/* Reading register REG at I instead of the slot W wrote is worth the longer
 * life of REG: only within the run of blocks, and only up to the next call for a
 * parameter, which then needs another register than it came in, and for a
 * 64-bit value, whose moves to and from a saved pair cost more than the load. */
static int sc_reg_pays(ScState *s, const ScWrite *w, int i, int32_t reg)
{
  IRCFG *cfg = s->ctx->cfg;
  if (!sc_same_run(cfg, cfg->instr_to_block[w->instr], cfg->instr_to_block[i]))
    return 0;
  return (TCCIR_DECODE_VREG_TYPE(reg) != TCCIR_VREG_TYPE_PARAM && !irop_is_64bit(w->val)) ||
         !sc_run_has_call(s, w->instr, i);
}

/* V's register pair holds the bits a 64-bit access of type BT reads: a long
 * long and a double are in the same registers only under a soft-float ABI. */
static int sc_same_pair(ScState *s, IROperand v, int bt)
{
  int vt = irop_get_btype(v);
  if (TCC_FP_ARGS_IN_FP_REGS(tcc_state) || (!(vt == IROP_BTYPE_FLOAT64 && bt == IROP_BTYPE_INT64) &&
                                            !(vt == IROP_BTYPE_INT64 && bt == IROP_BTYPE_FLOAT64)))
    return 0;
  IRLiveInterval *li = tcc_ir_try_get_live_interval(s->ir, irop_get_vreg(v));
  return li && !li->is_complex && (vt == IROP_BTYPE_INT64 ? li->is_llong : li->is_double && !li->use_vfp);
}

#ifndef TCC_TARGET_X86_64
/* The constant C stored as a FROM, read as the TO of the same size. */
static int sc_pun_const(ScState *s, const IROperand *c, int from, int to, IROperand *out)
{
  const int tag = irop_get_tag(*c);
  if (from == IROP_BTYPE_INT64 && to == IROP_BTYPE_FLOAT64 && (tag == IROP_TAG_I64 || tag == IROP_TAG_IMM32))
    *out = irop_make_f64(-1, tcc_ir_pool_add_f64(s->ir, (uint64_t)irop_get_imm64_ex(s->ir, *c)));
  else if (from == IROP_BTYPE_FLOAT64 && to == IROP_BTYPE_INT64 && tag == IROP_TAG_F64)
    *out = irop_make_i64(-1, tcc_ir_pool_add_i64(s->ir, irop_get_imm64_ex(s->ir, *c)), IROP_BTYPE_INT64);
  else if (from == IROP_BTYPE_INT32 && to == IROP_BTYPE_FLOAT32 && tag == IROP_TAG_IMM32)
    *out = irop_make_f32(-1, (uint32_t)c->u.imm32);
  else if (from == IROP_BTYPE_FLOAT32 && to == IROP_BTYPE_INT32 && tag == IROP_TAG_F32)
    *out = irop_make_imm32(-1, (int32_t)c->u.f32_bits, IROP_BTYPE_INT32);
  else
    return 0;
  return 1;
}
#endif

/* The value an access of type ACC at OFF reads out of W, as an operand. */
static int sc_read_value(ScState *s, const ScWrite *w, int off, IROperand acc, IROperand *out)
{
  int bt = irop_get_btype(acc), size = sc_width(acc);
  if (!w->known || off < w->lo || off + size > w->hi)
    return 0;
  if (w->btype == IROP_BTYPE_STRUCT && irop_get_tag(w->val) == IROP_TAG_SYMREF)
  {
    const Section *sec = NULL;
    unsigned long base_off = 0;
    if (!sc_is_rodata_image(s->ir, w->val, w->hi - w->lo, &sec, &base_off))
      return 0;
    unsigned long byte_off = base_off + (unsigned long)(off - w->lo);
    if (byte_off + (unsigned long)size > sec->data_offset)
      return 0;
    if (sec->reloc && sec->reloc->data && sec->reloc->data_offset)
    {
      ElfW_Rel *rel;
      for_each_elem(sec->reloc, 0, rel, ElfW_Rel)
      {
        unsigned long r_off = (unsigned long)rel->r_offset;
        if (r_off < byte_off + (unsigned long)size && byte_off < r_off + (unsigned long)PTR_SIZE)
          return 0;
      }
    }
    if (bt == IROP_BTYPE_FLOAT32)
    {
#ifdef TCC_TARGET_X86_64
      return 0;
#else
      if (size != 4)
        return 0;
      uint32_t u32 = 0;
      memcpy(&u32, sec->data + byte_off, 4);
      *out = irop_make_f32(-1, u32);
      return 1;
#endif
    }
    if (bt == IROP_BTYPE_FLOAT64)
    {
#ifdef TCC_TARGET_X86_64
      return 0;
#else
      if (size != 8)
        return 0;
      uint64_t u64 = 0;
      memcpy(&u64, sec->data + byte_off, 8);
      *out = irop_make_f64(-1, tcc_ir_pool_add_f64(s->ir, u64));
      return 1;
#endif
    }
    if (bt == IROP_BTYPE_FUNC || size <= 0 || size > 8)
      return 0;
    uint64_t bits = 0;
    for (int b = 0; b < size; b++)
      bits |= (uint64_t)sec->data[byte_off + (unsigned long)b] << (8 * b);
    int sh = 64 - 8 * size;
    int64_t v = acc.is_unsigned ? (int64_t)((bits << sh) >> sh) : ((int64_t)(bits << sh)) >> sh;
    if (size == 8)
      *out = irop_make_i64(-1, tcc_ir_pool_add_i64(s->ir, v), IROP_BTYPE_INT64);
    else
      *out = irop_make_imm32(-1, (int32_t)v, IROP_BTYPE_INT32);
    out->is_unsigned = acc.is_unsigned;
    return 1;
  }
  if (irop_get_vreg(w->val) >= 0)
  {
    if (off != w->lo || size < 4 || w->btype != irop_get_btype(w->val) || (bt != w->btype && !sc_same_pair(s, w->val, bt)))
      return 0;
    *out = w->val;
    out->btype = bt;
    out->is_unsigned = acc.is_unsigned;
    return 1;
  }
  if (!irop_is_immediate(w->val))
  {
    if (off != w->lo || bt != w->btype || size != PTR_SIZE)
      return 0;
    *out = w->val;
    return 1;
  }
  if (sc_is_float(bt) || sc_is_float(w->btype) || bt == IROP_BTYPE_FUNC)
  {
#ifdef TCC_TARGET_X86_64
    return 0; /* the x87 side loads from a register or memory, never from an immediate */
#else
    if (off != w->lo || (bt != w->btype && !sc_pun_const(s, &w->val, w->btype, bt, out)))
      return 0;
    if (bt == w->btype)
      *out = w->val;
    return 1;
#endif
  }
  uint64_t bits = (uint64_t)irop_get_imm64_ex(s->ir, w->val) >> (8 * (off - w->lo));
  int sh = 64 - 8 * size;
  int64_t v = acc.is_unsigned ? (int64_t)(bits << sh >> sh) : (int64_t)(bits << sh) >> sh;
  if (size == 8)
    *out = irop_make_i64(-1, tcc_ir_pool_add_i64(s->ir, v), IROP_BTYPE_INT64);
  else
    *out = irop_make_imm32(-1, (int32_t)v, IROP_BTYPE_INT32);
  out->is_unsigned = acc.is_unsigned;
  return 1;
}

/* A byte or halfword read out of a register W wrote, from bit LSB on.  Also
 * when it is the very width stored: the register may hold more than that, or
 * extend it the other way. */
static int sc_reads_field(const ScWrite *w, int off, int size, int *lsb)
{
  const int vt = irop_get_btype(w->val);
  *lsb = 8 * (off - w->lo);
  return w->known && irop_get_vreg(w->val) >= 0 && size < 4 &&
         (vt == IROP_BTYPE_INT32 || vt == IROP_BTYPE_INT16 || vt == IROP_BTYPE_INT8) &&
         off >= w->lo && off + size <= w->hi && *lsb + 8 * size <= 32;
}

/* The load I becomes the extract of BITS bits from LSB on out of VAL. */
static void sc_set_extract(TCCIRState *ir, int i, IROperand val, int lsb, int bits, int is_unsigned)
{
  IRQuadCompact *q = &ir->compact_instructions[i];
  IROperand d = tcc_ir_op_get_dest(ir, q);
  int32_t arg;
  if (lsb && lsb + bits == 32)
  {
    q->op = is_unsigned ? TCCIR_OP_SHR : TCCIR_OP_SAR;
    arg = lsb;
  }
  else if (is_unsigned && !lsb)
  {
    q->op = TCCIR_OP_AND;
    arg = (int32_t)((1u << bits) - 1u);
  }
  else
  {
    q->op = is_unsigned ? TCCIR_OP_UBFX : TCCIR_OP_SBFX;
    arg = lsb | bits << 5;
  }
  d.btype = IROP_BTYPE_INT32;
  tcc_ir_pool_ensure(ir, 3);
  int base = ir->iroperand_pool_count;
  tcc_ir_pool_add(ir, d);
  tcc_ir_pool_add(ir, val);
  tcc_ir_pool_add(ir, irop_make_imm32(-1, arg, IROP_BTYPE_INT32));
  q->operand_base = base;
}

/* Floating-point arithmetic folds on constants, and takes one as it is. */
static int sc_is_fp_arith(int op)
{
  return op == TCCIR_OP_FADD || op == TCCIR_OP_FSUB || op == TCCIR_OP_FMUL || op == TCCIR_OP_FDIV || op == TCCIR_OP_FCMP;
}

/* Operand SIDE of I, or the whole load I, reads a constant slot. */
static int sc_fold_read(ScState *s, int i, int side)
{
  TCCIRState *ir = s->ir;
  IRQuadCompact *q = &ir->compact_instructions[i];
  if (q->op == TCCIR_OP_LEA)
    return 0;
  IROperand src = tcc_ir_op_get_src1_or_2(ir, q, side), acc = src, val;
  int off, indexed = q->op == TCCIR_OP_LOAD_INDEXED;
  int load = indexed || q->op == TCCIR_OP_LOAD || q->op == TCCIR_OP_ASSIGN;
  if (indexed)
  {
    acc = tcc_ir_op_get_dest(ir, q);
    if (side || !sc_indexed_off(s, q, src, &off))
      return 0;
  }
  else if (!(src.is_lval && sc_lval_off(s, src, &off)) && !sc_tracked_param_value_off(s, src, &off))
    return 0;
  int size = sc_width(acc);
  if (!size || (src.is_lval && tcc_ir_access_is_volatile(ir, src)))
    return 0;
  if (load)
  {
    IROperand d = tcc_ir_op_get_dest(ir, q);
    int dsize = sc_width(d);
    if (!irop_dest_defines_vreg(d) || (dsize != size && (dsize > 4 || size > 4)) ||
        sc_is_float(irop_get_btype(d)) != sc_is_float(irop_get_btype(acc)))
      return 0;
  }
  const ScWrite *w = sc_last_write(s, i, off, off + size);
  if (!w)
    return 0;
  if ((s->all_bad || sc_is_bad(s, off)) &&
      (s->ctx->cfg->instr_to_block[w->instr] != s->ctx->cfg->instr_to_block[i] || s->barrier[i] > w->instr))
    return 0;
  int lsb = -1;
  if (!sc_read_value(s, w, off, acc, &val))
  {
    /* a TEMP: a variable's home may be narrower than a word */
    if (!load || !sc_reads_field(w, off, size, &lsb) ||
        TCCIR_DECODE_VREG_TYPE(tcc_ir_op_dest_vreg(ir, q)) != TCCIR_VREG_TYPE_TEMP)
      return 0;
    val = w->val;
    val.btype = IROP_BTYPE_INT32; /* a TEMP's register is a whole word */
  }
  int32_t reg = irop_get_vreg(val);
  if (reg >= 0 && !sc_reg_pays(s, w, i, reg))
    return 0;
  /* An argument, return, direct store value, and soft-float arithmetic take a constant of any type. */
  const int allow_addr_const = q->op == TCCIR_OP_RETURNVALUE || q->op == TCCIR_OP_FUNCPARAMVAL ||
                               (q->op == TCCIR_OP_STORE && side == 0);
  if (!load && reg < 0 && !allow_addr_const && !sc_is_fp_arith(q->op) &&
      (size > 4 || sc_is_float(irop_get_btype(src)) || irop_get_btype(src) == IROP_BTYPE_FUNC))
    return 0;
  /* An address is worth a register of its own; a shifted operand has no immediate form. */
  if (!load && reg < 0 && ((!irop_is_immediate(val) && !allow_addr_const) || (side && tcc_ir_barrel_shift_at(ir, q))))
    return 0;
  if (load && lsb < 0 && reg >= 0 && irop_get_btype(tcc_ir_op_get_dest(ir, q)) != irop_get_btype(val))
    return 0;

  int32_t ptr = irop_get_tag(src) == IROP_TAG_VREG ? irop_get_vreg(src) : -1;
  int32_t idx_vr = indexed && irop_config[q->op].has_src2 ? tcc_ir_op_src2_vreg(ir, q) : -1;
  if (lsb >= 0)
  {
    sc_set_extract(ir, i, val, lsb, 8 * size, acc.is_unsigned);
    q = &ir->compact_instructions[i];
  }
  else
  {
    if (load)
      q->op = TCCIR_OP_ASSIGN;
    if (side)
      tcc_ir_set_src2(ir, i, val);
    else
      tcc_ir_set_src1(ir, i, val);
    if (load)
      tcc_ir_set_src2_none(ir, i);
  }
  if (ptr >= 0 && !(irop_config[q->op].has_dest && tcc_ir_op_dest_vreg(ir, q) == ptr) &&
      !(irop_config[q->op].has_src1 && tcc_ir_op_src1_vreg(ir, q) == ptr) &&
      !(irop_config[q->op].has_src2 && tcc_ir_op_src2_vreg(ir, q) == ptr) && ssa_opt_vinfo(s->ctx, ptr))
    ssa_opt_remove_use_instr(ssa_opt_vinfo(s->ctx, ptr), i);
  if (idx_vr >= 0 && idx_vr != ptr &&
      !(irop_config[q->op].has_dest && tcc_ir_op_dest_vreg(ir, q) == idx_vr) &&
      !(irop_config[q->op].has_src1 && tcc_ir_op_src1_vreg(ir, q) == idx_vr) &&
      !(irop_config[q->op].has_src2 && tcc_ir_op_src2_vreg(ir, q) == idx_vr) && ssa_opt_vinfo(s->ctx, idx_vr))
    ssa_opt_remove_use_instr(ssa_opt_vinfo(s->ctx, idx_vr), i);
  IRSSAVregInfo *vi = ssa_opt_vinfo(s->ctx, reg);
  if (vi)
    ssa_opt_add_use_instr(vi, i);
  return 1;
}

#define SCSF_MAX 64

typedef struct
{
  int32_t base_vr; /* -1 for StackLoc, else canonical pointer TEMP/PARAM */
  int32_t off;
  uint32_t val;
  int store;
} ScsfWord;

static int scsf_slot(IROperand op, int32_t *off)
{
  if (irop_is_none(op) || irop_get_tag(op) != IROP_TAG_STACKOFF || !irop_is_local(op) || op.is_param ||
      irop_is_llocal(op) || irop_get_vreg(op) >= 0)
    return 0;
  *off = irop_get_stack_offset(op);
  return 1;
}

static int scsf_base_vreg(IRSSAOptCtx *ctx, int32_t pvr, const uint8_t *param_set,
                          int32_t *out_base, int32_t *out_off)
{
  if (pvr < 0)
    return 0;
  int32_t bvr = -1, boff = 0;
  if (!ssa_opt_resolve_temp_to_base_off(ctx, pvr, &bvr, &boff) || bvr < 0)
  {
    bvr = pvr;
    boff = 0;
  }
  int bty = TCCIR_DECODE_VREG_TYPE(bvr), bpos = TCCIR_DECODE_VREG_POSITION(bvr);
  if (bty == TCCIR_VREG_TYPE_TEMP)
  {
    if (ssa_opt_def_total(ssa_opt_vinfo(ctx, bvr)) != 1)
      return 0;
  }
  else if (bty == TCCIR_VREG_TYPE_PARAM)
  {
    if (bpos < 0 || bpos >= ctx->ir->next_parameter || param_set[bpos] ||
        tcc_ir_vreg_flag_addrtaken_get(ctx->ir, bvr))
      return 0;
  }
  else
  {
    return 0;
  }
  *out_base = bvr;
  *out_off = boff;
  return 1;
}

static int scsf_loc(IRSSAOptCtx *ctx, IROperand op, const uint8_t *param_set,
                    int32_t *out_base, int32_t *out_off)
{
  if (scsf_slot(op, out_off))
  {
    *out_base = -1;
    return 1;
  }
  if (op.is_lval && irop_get_tag(op) == IROP_TAG_VREG && !irop_is_local(op) &&
      !irop_is_llocal(op) && !irop_is_sym(op))
    return scsf_base_vreg(ctx, irop_get_vreg(op), param_set, out_base, out_off);
  return 0;
}

static int scsf_nops(int op)
{
  int n = irop_config[op].has_dest + irop_config[op].has_src1 + irop_config[op].has_src2;
  if (ir_op_has(op, IROP_A_SLOT3) && !ir_opset_has(IR_LEGACY_GAP_OPS(TCCIR_OP_UMAAL), op))
    n++;
  return n;
}

static void scsf_forget_ptrs(ScsfWord *w, int *nw)
{
  for (int k = 0; k < *nw;)
  {
    if (w[k].base_vr >= 0)
      w[k] = w[--*nw];
    else
      k++;
  }
}

static void scsf_forget_loc(ScsfWord *w, int *nw, int32_t base_vr, int32_t lo, int32_t hi, int addr_taken)
{
  for (int k = 0; k < *nw;)
  {
    int drop = 0;
    if (w[k].base_vr == base_vr)
      drop = (w[k].off < hi && w[k].off + 4 > lo);
    else if (base_vr >= 0 && w[k].base_vr >= 0)
      drop = 1;
    else if (addr_taken)
      drop = 1;
    if (drop)
      w[k] = w[--*nw];
    else
      k++;
  }
}

static int scsf_find(const ScsfWord *w, int nw, int32_t base_vr, int32_t off)
{
  for (int k = 0; k < nw; k++)
    if (w[k].base_vr == base_vr && w[k].off == off)
      return k;
  return -1;
}

static int scsf_find_covering(const ScsfWord *w, int nw, int32_t base_vr, int32_t off, int width)
{
  for (int k = 0; k < nw; k++)
    if (w[k].base_vr == base_vr && off >= w[k].off && off + width <= w[k].off + 4)
      return k;
  return -1;
}

static int scsf_addr_taken(TCCIRState *ir, int n)
{
  for (int i = 0; i < n; i++)
  {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    const int nops = scsf_nops(q->op);
    for (int k = 0; k < nops; k++)
    {
      int32_t off;
      IROperand op = ir->iroperand_pool[q->operand_base + k];
      if (!op.is_lval && scsf_slot(op, &off))
        return 1;
    }
  }
  return 0;
}

/* Within a CFG basic block, fold constant byte/halfword StackLoc or single-base
 * pointer stores into an earlier constant word store covering the same word
 * when nothing in between reads or clobbers that word. */
static int sc_fold_partial_const_stores(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  const IRCFG *cfg = ctx->cfg;
  if (!ir || !cfg || !tcc_state || !TCC_OPT(tcc_state, opt_redundant_store) ||
      tcc_ir_opt_pass_disabled("ssa:slot_const_store_fold") || tcc_ir_opt_pass_disabled("slot_const_store_fold"))
    return 0;

  const int n = ir->next_instruction_index;
  const int addr_taken = scsf_addr_taken(ir, n);
  uint8_t pset_stack[64];
  uint8_t *param_set = ir->next_parameter < 64 ? pset_stack : tcc_mallocz((size_t)ir->next_parameter + 1);
  if (param_set == pset_stack)
    memset(pset_stack, 0, sizeof(pset_stack));
  for (int i = 0; i < n; i++)
  {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    if (q->op == TCCIR_OP_LOAD_POSTINC || q->op == TCCIR_OP_STORE_POSTINC)
    {
      int32_t svr = tcc_ir_op_src1_vreg(ir, q);
      if (svr >= 0 && TCCIR_DECODE_VREG_TYPE(svr) == TCCIR_VREG_TYPE_PARAM &&
          TCCIR_DECODE_VREG_POSITION(svr) < ir->next_parameter)
        param_set[TCCIR_DECODE_VREG_POSITION(svr)] = 1;
    }
    if (irop_config[q->op].has_dest && q->op != TCCIR_OP_STORE_INDEXED)
    {
      IROperand d = tcc_ir_op_get_dest(ir, q);
      int32_t vr = irop_get_vreg(d);
      if (irop_dest_defines_vreg(d) && vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_PARAM &&
          TCCIR_DECODE_VREG_POSITION(vr) < ir->next_parameter)
        param_set[TCCIR_DECODE_VREG_POSITION(vr)] = 1;
    }
  }

  ScsfWord w[SCSF_MAX];
  int changes = 0;

  for (int b = 0; b < cfg->num_blocks; b++)
  {
    int nw = 0;
    const int start = cfg->blocks[b].start_idx;
    const int end = cfg->blocks[b].end_idx;
    for (int i = start; i < end; i++)
    {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (i > start && q->is_jump_target)
        nw = 0;
      if (q->op == TCCIR_OP_NOP)
        continue;

      if (q->op == TCCIR_OP_STORE)
      {
        IROperand d = tcc_ir_op_get_dest(ir, q), v = tcc_ir_op_get_src1(ir, q);
        int32_t base_vr = -1, off = 0;
        if (scsf_loc(ctx, d, param_set, &base_vr, &off) && d.is_lval &&
            irop_get_tag(v) == IROP_TAG_IMM32 && !v.is_lval &&
            !tcc_ir_access_is_volatile(ir, d))
        {
          const int width = ir_opt_store_btype_size_bytes(d.btype);
          const uint32_t imm = (uint32_t)irop_get_imm32(v);
          if (width == 4 && d.btype == IROP_BTYPE_INT32 && (base_vr >= 0 || !(off & 3)))
          {
            scsf_forget_loc(w, &nw, base_vr, off, off + 4, addr_taken);
            int k = scsf_find(w, nw, base_vr, off);
            if (k < 0 && nw < SCSF_MAX)
              k = nw++;
            if (k >= 0)
              w[k] = (ScsfWord){.base_vr = base_vr, .off = off, .val = imm, .store = i};
            continue;
          }
          if (width == 1 || width == 2)
          {
            int k = scsf_find_covering(w, nw, base_vr, off, width);
            if (k >= 0 && (width == 1 || !((off - w[k].off) & 1)))
            {
              const int sh = (off - w[k].off) * 8;
              const uint32_t mask = (width == 1 ? 0xffu : 0xffffu) << sh;
              w[k].val = (w[k].val & ~mask) | ((imm << sh) & mask);
              IRQuadCompact *sq = &ir->compact_instructions[w[k].store];
              IROperand sv = tcc_ir_op_get_src1(ir, sq);
              sv.u.imm32 = (int32_t)w[k].val;
              tcc_ir_op_set_src1(ir, sq, sv);
              ssa_opt_nop_instr(ctx, i);
              changes++;
              continue;
            }
          }
        }
      }

      if (q->op == TCCIR_OP_STORE_INDEXED)
      {
        IROperand d = tcc_ir_op_get_dest(ir, q), s1 = tcc_ir_op_get_src1(ir, q);
        IROperand idx = tcc_ir_op_get_src2(ir, q), sc = tcc_ir_op_get_scale(ir, q);
        int32_t bvr = -1, boff = 0;
        int width = ir_opt_store_btype_size_bytes(irop_get_btype(s1));
        if (!d.is_lval && irop_get_tag(d) == IROP_TAG_VREG && !irop_is_local(d) &&
            irop_is_immediate(idx) && irop_is_immediate(sc) && width > 0 &&
            scsf_base_vreg(ctx, irop_get_vreg(d), param_set, &bvr, &boff))
        {
          int32_t disp = boff + (irop_get_imm32(idx) << irop_get_imm32(sc));
          scsf_forget_loc(w, &nw, bvr, disp, disp + width, addr_taken);
        }
        else
        {
          nw = 0;
        }
        continue;
      }

      switch (q->op)
      {
      case TCCIR_OP_JUMP:
      case TCCIR_OP_JUMPIF:
      case TCCIR_OP_IJUMP:
      case TCCIR_OP_SWITCH_TABLE:
      case TCCIR_OP_SWITCH_LOAD:
      case TCCIR_OP_RETURNVALUE:
      case TCCIR_OP_RETURNVOID:
      case TCCIR_OP_FUNCCALLVAL:
      case TCCIR_OP_FUNCCALLVOID:
      case TCCIR_OP_SETJMP:
      case TCCIR_OP_NL_SETJMP:
      case TCCIR_OP_INLINE_ASM:
      case TCCIR_OP_ASM_INPUT:
      case TCCIR_OP_ASM_OUTPUT:
      case TCCIR_OP_VLA_ALLOC:
      case TCCIR_OP_VLA_SP_SAVE:
      case TCCIR_OP_VLA_SP_RESTORE:
      case TCCIR_OP_STORE_POSTINC:
      case TCCIR_OP_BLOCK_COPY:
        nw = 0;
        continue;
      default:
        break;
      }
      if (q->op == TCCIR_OP_STORE)
      {
        int32_t bvr = -1, off = 0;
        IROperand d = tcc_ir_op_get_dest(ir, q);
        int width = ir_opt_store_btype_size_bytes(d.btype);
        if (!scsf_loc(ctx, d, param_set, &bvr, &off) || width <= 0)
        {
          nw = 0;
          continue;
        }
        scsf_forget_loc(w, &nw, bvr, off, off + width, addr_taken);
        continue;
      }

      const int nops = scsf_nops(q->op);
      if (q->op == TCCIR_OP_LOAD_INDEXED || q->op == TCCIR_OP_LOAD_POSTINC)
      {
        int32_t off;
        int direct = 0;
        for (int k = 0; k < nops; k++)
          if (scsf_slot(ir->iroperand_pool[q->operand_base + k], &off))
            direct = 1;
        if (!direct)
        {
          if (addr_taken)
            nw = 0;
          else
            scsf_forget_ptrs(w, &nw);
          continue;
        }
      }

      for (int k = 0; k < nops && nw; k++)
      {
        IROperand op = ir->iroperand_pool[q->operand_base + k];
        int32_t bvr = -1, off = 0;
        if (scsf_loc(ctx, op, param_set, &bvr, &off))
        {
          int width = op.is_lval ? ir_opt_store_btype_size_bytes(op.btype) : 0;
          if (width <= 0)
            nw = 0;
          else
            scsf_forget_loc(w, &nw, bvr, off, off + width, addr_taken);
        }
        else if (op.is_lval)
        {
          if (addr_taken)
            nw = 0;
          else
            scsf_forget_ptrs(w, &nw);
        }
      }
    }
  }
  if (param_set != pset_stack)
    tcc_free(param_set);
  return changes;
}

static void sc_mark_crossed(ScState *s, int n)
{
  const IRCFG *cfg = s->ctx->cfg;
  memset(s->crossed, 0, sizeof(int) * (n + 1));
  for (int b = 0; b < cfg->num_blocks; b++)
    for (int k = 0; k < cfg->blocks[b].num_succs; k++)
    {
      const int to = cfg->blocks[cfg->blocks[b].succs[k]].start_idx, end = cfg->blocks[b].end_idx;
      if (to <= cfg->blocks[b].start_idx && end <= n)
        s->crossed[to]++, s->crossed[end]--;
    }
  for (int i = 1; i <= n; i++)
    s->crossed[i] += s->crossed[i - 1];
}

int ssa_opt_slot_const(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  int n = ir->next_instruction_index, stores = 0, imm_stores = 0, frame = 0, changes = 0, clt_changes = 0, fold_changes = 0;
  if (!ctx->cfg || ctx->no_stack_fwd || tcc_ir_frame_shared_with_nested(ir))
    return 0;
  for (int i = 0; i < n; i++)
  {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (ir_op_has(q->op, IR_HZ_ASM | IR_HZ_NONLOCAL | IR_HZ_VLA | IR_HZ_CHAIN))
      return 0;
    if (stores && frame && imm_stores > 1)
      continue;
    IROperand d = irop_config[q->op].has_dest ? tcc_ir_op_get_dest(ir, q) : IROP_NONE;
    IROperand v = irop_config[q->op].has_src1 ? tcc_ir_op_get_src1(ir, q) : IROP_NONE;
    frame |= sc_is_frame_addr(v) || sc_is_frame_addr(d) || sc_is_frame_slot(d) || sc_param_addr_op(ir, v, NULL);
    if (q->op == TCCIR_OP_STORE && d.is_lval && irop_get_tag(v) == IROP_TAG_IMM32 && !v.is_lval)
      imm_stores++;
    if (q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_ASSIGN || q->op == TCCIR_OP_STORE_INDEXED)
      stores |= (d.is_lval || q->op == TCCIR_OP_STORE_INDEXED) &&
                (sc_is_const_value(v) || (irop_get_tag(v) == IROP_TAG_VREG && !v.is_lval));
    else if (q->op == TCCIR_OP_BLOCK_COPY && tcc_ir_op_src2_is_imm(ir, q))
      stores |= d.is_lval && sc_is_const_value(v);
  }
  if (imm_stores > 1)
    fold_changes = sc_fold_partial_const_stores(ctx);
  if (!frame)
    return fold_changes;
  if (!stores)
  {
    if (!ir->clt_done && tcc_state && TCC_OPT(tcc_state, opt_const_prop) &&
        !tcc_ir_opt_pass_disabled("const_local_table"))
    {
      ir->clt_done = 1;
      clt_changes = tcc_ir_opt_const_local_table_ssa(ir, ctx->ssa);
      if (clt_changes > 0)
        ssa_opt_rebuild_uses(ctx);
    }
    return fold_changes + clt_changes;
  }

  ScState s = {.ctx = ctx, .ir = ir};
  s.param_set = tcc_mallocz(ir->next_parameter + 1);
  s.param_has_addr = tcc_mallocz(ir->next_parameter + 1);
  s.barrier = tcc_malloc(sizeof(int) * (2 * n + 1));
  s.crossed = s.barrier + n;
  sc_mark_crossed(&s, n);
  for (int i = 0; i < n; i++)
  {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    int p = -1;
    if (irop_config[q->op].has_src1 && sc_param_addr_op(ir, tcc_ir_op_get_src1(ir, q), &p))
      s.param_has_addr[p] = 1, s.any_param_addr = 1;
    if (irop_config[q->op].has_src2 && sc_param_addr_op(ir, tcc_ir_op_get_src2(ir, q), &p))
      s.param_has_addr[p] = 1, s.any_param_addr = 1;
    if (q->op == TCCIR_OP_LOAD_POSTINC || q->op == TCCIR_OP_STORE_POSTINC)
    {
      int32_t svr = tcc_ir_op_src1_vreg(ir, q);
      if (svr >= 0 && TCCIR_DECODE_VREG_TYPE(svr) == TCCIR_VREG_TYPE_PARAM &&
          TCCIR_DECODE_VREG_POSITION(svr) < ir->next_parameter)
        s.param_set[TCCIR_DECODE_VREG_POSITION(svr)] = 1;
    }
    if (!irop_config[q->op].has_dest)
      continue;
    IROperand d = tcc_ir_op_get_dest(ir, q);
    if (q->op != TCCIR_OP_STORE_INDEXED && irop_dest_defines_vreg(d))
    {
      int32_t vr = irop_get_vreg(d);
      if (vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_PARAM &&
          TCCIR_DECODE_VREG_POSITION(vr) < ir->next_parameter)
        s.param_set[TCCIR_DECODE_VREG_POSITION(vr)] = 1;
    }
  }
  if (sc_build_bases(&s))
  {
    for (int i = 0; i < n && !s.overflow; i++)
    {
      IRQuadCompact *q = &ir->compact_instructions[i];
      s.barrier[i] = -1;
      if (q->op == TCCIR_OP_NOP)
        continue;
      sc_note_escapes(&s, q);
      sc_note_write(&s, i, q);
      if (ir_op_has(q->op, IR_HZ_CALL))
      {
        s.barrier[i] = i;
        if (ir->yf_calls)
          sc_note_call_writes(&s, i);
      }
    }
    /* From "here" to "the last one above". */
    for (int i = 0, barrier = -1; i < n && !s.overflow; i++)
    {
      int b = s.barrier[i];
      s.barrier[i] = barrier;
      barrier = b >= 0 ? b : barrier;
    }
    for (int i = 0; i < n && !s.overflow; i++)
    {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP || q->op == TCCIR_OP_BLOCK_COPY || q->op == TCCIR_OP_LOAD_POSTINC ||
          q->op == TCCIR_OP_STORE_POSTINC)
        continue;
      if (irop_config[q->op].has_src1)
        changes += sc_fold_read(&s, i, 0);
      q = &ir->compact_instructions[i];
      if (irop_config[q->op].has_src2)
        changes += sc_fold_read(&s, i, 1);
    }
  }
  if (changes && s.yf_writes && getenv("TCC_YF_STATS"))
    fprintf(stderr, "yasc-facts: slot_const: %d call write%s, %d read%s forwarded in '%s'\n", s.yf_writes,
            s.yf_writes == 1 ? "" : "s", changes, changes == 1 ? "" : "s", funcname ? funcname : "?");
  for (int t = 1; t <= 3; t++)
    tcc_free(s.base[t]);
  tcc_free(s.param_has_addr);
  tcc_free(s.param_set);
  tcc_free(s.barrier);
  tcc_free(s.bad);
  tcc_free(s.w);
  if (!ir->clt_done && tcc_state && TCC_OPT(tcc_state, opt_const_prop) &&
      !tcc_ir_opt_pass_disabled("const_local_table"))
  {
    ir->clt_done = 1;
    clt_changes = tcc_ir_opt_const_local_table_ssa(ir, ctx->ssa);
    if (clt_changes > 0)
      ssa_opt_rebuild_uses(ctx);
  }
  return fold_changes + clt_changes + changes;
}
