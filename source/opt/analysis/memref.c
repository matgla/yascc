/*
 *  TCC IR - Memory reference model: canonical MemLoc + aliasing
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

#define USING_GLOBALS

#include <limits.h>

#include "ir.h"
#include "opt.h"
#include "opt_utils.h"
#include "opt_alias.h"
#include "memref.h"

/* Resolve a pointer TEMP's def-chain to a (sym | frame) base + accumulated
 * offset.  `sym_out` NULL means a frame (StackLoc) base.  Returns 1 on success. */
static int memref_resolve_ptr(TCCIRState *ir, int32_t vr, int at_idx, struct Sym **sym_out, int64_t *off_out)
{
  const IRAddrWalk w = {.max_hops = 32, .flags = IR_AW_SUB | IR_AW_SYMREF | IR_AW_ANY_VREG | IR_AW_LATEST_DEF | IR_AW_SINGLE_DEF};
  IRAddrKey k;
  if (!ir_opt_addr_walk(ir, vr, at_idx, &w, &k))
    return 0;
  *sym_out = (struct Sym *)k.sym;
  *off_out = k.off;
  return 1;
}

MemLoc memloc_of(TCCIRState *ir, IROperand op, int at_idx)
{
  MemLoc m = {MEMLOC_NONE, NULL, 0, 0};
  int sz = ir_opt_store_btype_size_bytes(irop_get_btype(op));
  m.size = sz > 0 ? sz : 0;

  /* Direct global symref deref: &sym+addend. */
  if (irop_is_sym(op) && op.is_lval)
  {
    IRPoolSymref *sr = irop_get_symref_ex(ir, op);
    if (sr && sr->sym)
    {
      m.kind = MEMLOC_GLOBAL;
      m.sym = sr->sym;
      m.off = (int64_t)sr->addend;
      return m;
    }
    m.kind = MEMLOC_UNKNOWN;
    return m;
  }

  /* Direct own-frame StackLoc. */
  if (irop_get_tag(op) == IROP_TAG_STACKOFF && irop_is_local(op) && irop_get_vreg(op) == -1)
  {
    m.kind = MEMLOC_FRAME;
    m.off = (int64_t)irop_get_stack_offset(op);
    return m;
  }

  /* Pointer deref through a TEMP: chase its def-chain. */
  int32_t vr = irop_get_vreg(op);
  if (op.is_lval && vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP)
  {
    struct Sym *sym = NULL;
    int64_t off = 0;
    if (memref_resolve_ptr(ir, vr, at_idx, &sym, &off))
    {
      if (sym)
      {
        m.kind = MEMLOC_GLOBAL;
        m.sym = sym;
        m.off = off;
      }
      else
      {
        m.kind = MEMLOC_FRAME;
        m.off = off;
      }
      return m;
    }
    m.kind = MEMLOC_UNKNOWN;
    return m;
  }

  /* Any other lval (VAR/PARAM deref, indexed, ...) is an unresolved pointer. */
  if (op.is_lval)
    m.kind = MEMLOC_UNKNOWN;
  return m;
}

MemLoc memloc_of_pointer(TCCIRState *ir, IROperand op, int at_idx)
{
  MemLoc m = {MEMLOC_NONE, NULL, 0, 0};

  /* A symref operand names the address of a global, whether or not is_lval. */
  if (irop_is_sym(op))
  {
    IRPoolSymref *sr = irop_get_symref_ex(ir, op);
    if (sr && sr->sym)
    {
      m.kind = MEMLOC_GLOBAL;
      m.sym = sr->sym;
      m.off = (int64_t)sr->addend;
      return m;
    }
    m.kind = MEMLOC_UNKNOWN;
    return m;
  }

  /* A direct own-frame StackLoc address value. */
  if (irop_get_tag(op) == IROP_TAG_STACKOFF && irop_is_local(op) && irop_get_vreg(op) == -1)
  {
    m.kind = MEMLOC_FRAME;
    m.off = (int64_t)irop_get_stack_offset(op);
    return m;
  }

  /* A TEMP holding a pointer: chase its def-chain. */
  int32_t vr = irop_get_vreg(op);
  if (vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP)
  {
    struct Sym *sym = NULL;
    int64_t off = 0;
    if (memref_resolve_ptr(ir, vr, at_idx, &sym, &off))
    {
      if (sym)
      {
        m.kind = MEMLOC_GLOBAL;
        m.sym = sym;
        m.off = off;
      }
      else
      {
        m.kind = MEMLOC_FRAME;
        m.off = off;
      }
      return m;
    }
  }

  m.kind = MEMLOC_UNKNOWN;
  return m;
}

/* Byte ranges [aoff, aoff+asz) and [boff, boff+bsz) overlap.  A 0 size is
 * treated as "at least one byte" so a same-base unknown-width access is not
 * wrongly proven disjoint. */
static int ranges_overlap(int64_t aoff, int asz, int64_t boff, int bsz)
{
  int64_t ae = aoff + (asz > 0 ? asz : 1);
  int64_t be = boff + (bsz > 0 ? bsz : 1);
  return aoff < be && boff < ae;
}

int mem_may_alias(MemLoc a, MemLoc b)
{
  if (a.kind == MEMLOC_NONE || b.kind == MEMLOC_NONE)
    return 0;
  if (a.kind == MEMLOC_UNKNOWN || b.kind == MEMLOC_UNKNOWN)
    return 1; /* an unresolved pointer may reach any global or escaped frame slot */
  if (a.kind != b.kind)
    return 0; /* a global and a frame slot are disjoint address spaces */
  if (a.kind == MEMLOC_GLOBAL)
  {
    if (!sym_may_same_object(a.sym, b.sym))
      return 0;
    return ranges_overlap(a.off, a.size, b.off, b.size);
  }
  /* both FRAME */
  return ranges_overlap(a.off, a.size, b.off, b.size);
}
