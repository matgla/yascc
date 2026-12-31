/*
 *  TCC IR - Stack-address simplify + compare fold (flat pass)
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
/* Relocated flat pass, Branch A [A*]; see docs/plan_legacy_flat_ir_ssa_retire.md */

#define USING_GLOBALS

#include "ir.h"
#include "opt.h"
#include "opt_engine.h"
#include "opt_utils.h"
#include "opt_du.h"

typedef struct StackAddrValue
{
  int off;
  int is_param;
} StackAddrValue;

static int ir_resolve_stack_addr_value_ex(TCCIRState *ir, IROperand op, int at_idx,
                                          StackAddrValue *out, int depth);

/* Resolve an operand at `at_idx` to a constant stack-frame offset, if provable. */
static int ir_resolve_stack_addr_value(TCCIRState *ir, IROperand op, int at_idx, int *out_off)
{
  StackAddrValue value;
  if (!ir_resolve_stack_addr_value_ex(ir, op, at_idx, &value, 0))
    return 0;
  *out_off = value.off;
  return 1;
}

/* Presence map of vregs with at least one def; indexed pos*3 + (type-1).
 * sav_def_only records the index of that def while the count is exactly one,
 * and -2 once a second def appears. */
static uint8_t *sav_def_present;
static uint8_t *sav_addrtaken;
static int *sav_def_only;
static int sav_def_present_maxpos = -1;
static int sav_temp_only = 0;

/* Does q's destination (re)define its vreg?  Every op with a dest does,
 * except: FUNCPARAMVAL (an argument sink), and the store forms whose dest is
 * the address they write THROUGH -- a pointer dereference (`T***DEREF***`) or
 * the base STORE_INDEXED/STORE_POSTINC carry.  A STORE that NAMES the variable
 * itself (`V <-- x [STORE]`, the inlined pointer-parameter shape; the dest is
 * a STACKOFF lvalue over the VAR/PARAM vreg) is a definition of V: skipping it
 * let `p == x` fold from an earlier `p = x` even after a STORE redefined p
 * (docs/bugs/cmp-stack-addr-fold-ignores-store-redefinition.md). */
static int sav_dest_is_def(TCCIRState *ir, const IRQuadCompact *q)
{
  if (q->op == TCCIR_OP_STORE)
    return irop_dest_defines_vreg(tcc_ir_op_get_dest(ir, q));
  return q->op != TCCIR_OP_STORE_INDEXED && q->op != TCCIR_OP_STORE_POSTINC &&
         q->op != TCCIR_OP_FUNCPARAMVAL;
}

static void sav_build_def_map(TCCIRState *ir)
{
  int n = ir ? ir->next_instruction_index : 0;
  sav_def_present = NULL;
  sav_addrtaken = NULL;
  sav_def_present_maxpos = -1;
  int maxpos = -1;
  for (int j = 0; j < n; j++)
  {
    IRQuadCompact *q = &ir->compact_instructions[j];
    if (q->op == TCCIR_OP_LEA)
    {
      int32_t avr = tcc_ir_op_src1_vreg(ir, q);
      if (avr >= 0)
      {
        int apos = TCCIR_DECODE_VREG_POSITION(avr);
        if (apos > maxpos)
          maxpos = apos;
      }
    }
    if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest || !sav_dest_is_def(ir, q))
      continue;
    int32_t dvr = tcc_ir_op_dest_vreg(ir, q);
    if (dvr < 0)
      continue;
    int pos = TCCIR_DECODE_VREG_POSITION(dvr);
    if (pos > maxpos)
      maxpos = pos;
  }
  if (maxpos < 0)
    return;
  sav_def_present = (uint8_t *)tcc_mallocz((size_t)(maxpos + 1) * 3);
  sav_addrtaken = (uint8_t *)tcc_mallocz((size_t)(maxpos + 1) * 3);
  sav_def_only = (int *)tcc_malloc((size_t)(maxpos + 1) * 3 * sizeof(int));
  for (int k = 0; k < (maxpos + 1) * 3; k++)
    sav_def_only[k] = -1;
  sav_def_present_maxpos = maxpos;
  for (int j = 0; j < n; j++)
  {
    IRQuadCompact *q = &ir->compact_instructions[j];
    if (q->op == TCCIR_OP_LEA)
    {
      int32_t avr = tcc_ir_op_src1_vreg(ir, q);
      if (avr >= 0)
      {
        int at = TCCIR_DECODE_VREG_TYPE(avr);
        int ap = TCCIR_DECODE_VREG_POSITION(avr);
        if (at >= 1 && at <= 3 && ap <= maxpos)
          sav_addrtaken[ap * 3 + (at - 1)] = 1;
      }
    }
    if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest || !sav_dest_is_def(ir, q))
      continue;
    IROperand d = tcc_ir_op_get_dest(ir, q);
    int32_t dvr = irop_get_vreg(d);
    if (dvr < 0)
      continue;
    int type = TCCIR_DECODE_VREG_TYPE(dvr);
    int pos = TCCIR_DECODE_VREG_POSITION(dvr);
    if (type < 1 || type > 3)
      continue;
    int k = pos * 3 + (type - 1);
    sav_def_present[k] = 1;
    /* A write THROUGH the vreg is a use, but so is `has_dest` with is_lval --
     * it is not a def of the vreg, and counting it as one would let a second
     * def slip past the uniqueness test.  A parameter also arrives with its
     * argument, a def no instruction shows (a stack-passed one has not even an
     * entry copy), so any def written here is at least its second: toysh's
     * "if (!ant) ant = &deck;" made every later "ant != &deck" fold to equal. */
    if (!irop_dest_defines_vreg(d) || type == TCCIR_VREG_TYPE_PARAM)
      sav_def_only[k] = -2;
    else
      sav_def_only[k] = sav_def_only[k] == -1 ? j : -2;
  }
}

static void sav_free_def_map(void)
{
  tcc_free(sav_def_present);
  tcc_free(sav_addrtaken);
  tcc_free(sav_def_only);
  sav_def_present = NULL;
  sav_addrtaken = NULL;
  sav_def_only = NULL;
  sav_def_present_maxpos = -1;
}

static int sav_vreg_is_addrtaken(TCCIRState *ir, int32_t vr)
{
  int type = TCCIR_DECODE_VREG_TYPE(vr);
  if (type != TCCIR_VREG_TYPE_VAR && type != TCCIR_VREG_TYPE_PARAM)
    return 0;
  if (tcc_ir_vreg_flag_addrtaken_get(ir, vr))
    return 1;
  IRLiveInterval *vli = tcc_ir_try_get_live_interval(ir, vr);
  if (vli && (vli->addrtaken || vli->is_volatile))
    return 1;
  int pos = TCCIR_DECODE_VREG_POSITION(vr);
  if (sav_addrtaken && pos <= sav_def_present_maxpos && sav_addrtaken[pos * 3 + (type - 1)])
    return 1;
  return 0;
}

/* Index of vr's single def in the function, or -1 when there is not exactly one. */
static int sav_vreg_unique_def(int32_t vr)
{
  if (!sav_def_only)
    return -1;
  int type = TCCIR_DECODE_VREG_TYPE(vr);
  int pos = TCCIR_DECODE_VREG_POSITION(vr);
  if (type < 1 || type > 3 || pos > sav_def_present_maxpos)
    return -1;
  int only = sav_def_only[pos * 3 + (type - 1)];
  return only >= 0 ? only : -1;
}

/* Returns 1 if vr definitely has no qualifying def (walk would return 0). */
static int sav_vreg_has_no_def(int32_t vr)
{
  if (!sav_def_present)
    return 0; /* map not built — be safe, let the walk run */
  int type = TCCIR_DECODE_VREG_TYPE(vr);
  int pos = TCCIR_DECODE_VREG_POSITION(vr);
  if (type < 1 || type > 3 || pos > sav_def_present_maxpos)
    return 1; /* outside any recorded def */
  return sav_def_present[pos * 3 + (type - 1)] == 0;
}

/* Resolve a vreg operand purely along single-def chains (`ASSIGN`, `LEA`,
 * scalar-vreg `STORE`, and `ADD`/`SUB` by an immediate) to a constant
 * stack-frame offset.  Every link has a single definition in the whole
 * function and no memory indirection, so the value it produces is an
 * execution-invariant frame offset even across merge points or loops. */
static int ir_resolve_unique_stack_addr(TCCIRState *ir, IROperand op, int avoid_idx,
                                        StackAddrValue *out, int depth)
{
  if (!ir || !out || depth > 12)
    return 0;
  if (irop_get_tag(op) == IROP_TAG_STACKOFF && irop_get_vreg(op) == -1 && !op.is_lval)
  {
    out->off = (int)irop_get_imm64_ex(ir, op);
    out->is_param = op.is_param;
    return 1;
  }
  int32_t vr = irop_get_vreg(op);
  if (vr < 0 || (sav_temp_only && TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP) ||
      sav_vreg_is_addrtaken(ir, vr) || sav_vreg_has_no_def(vr))
    return 0;
  int only = sav_vreg_unique_def(vr);
  if (only < 0 || only == avoid_idx)
    return 0;
  IRQuadCompact *dq = &ir->compact_instructions[only];
  if (dq->op == TCCIR_OP_LEA)
  {
    IROperand src = tcc_ir_op_get_src1(ir, dq);
    if (irop_get_tag(src) == IROP_TAG_STACKOFF && irop_get_vreg(src) == -1 && !irop_is_llocal(src))
    {
      out->off = (int)irop_get_stack_offset(src);
      out->is_param = src.is_param;
      return 1;
    }
    return 0;
  }
  if (dq->op == TCCIR_OP_ASSIGN || dq->op == TCCIR_OP_LOAD ||
      (dq->op == TCCIR_OP_STORE && sav_dest_is_def(ir, dq)))
  {
    IROperand src = tcc_ir_op_get_src1(ir, dq);
    if (src.is_lval && !irop_is_vreg_value(src))
      return 0;
    return ir_resolve_unique_stack_addr(ir, src, only, out, depth + 1);
  }
  if (dq->op == TCCIR_OP_ADD || dq->op == TCCIR_OP_SUB)
  {
    IROperand s1 = tcc_ir_op_get_src1(ir, dq);
    IROperand s2 = tcc_ir_op_get_src2(ir, dq);
    IROperand base_op = s1, imm_op = s2;
    if (dq->op == TCCIR_OP_ADD && irop_is_immediate(s1) && !irop_is_immediate(s2))
    {
      base_op = s2;
      imm_op = s1;
    }
    if ((base_op.is_lval && !irop_dest_defines_vreg(base_op)) || !irop_is_immediate(imm_op))
      return 0;
    StackAddrValue base;
    if (!ir_resolve_unique_stack_addr(ir, base_op, only, &base, depth + 1))
      return 0;
    int64_t c = irop_get_imm64_ex(ir, imm_op);
    if (dq->op == TCCIR_OP_SUB)
      c = -c;
    c += base.off;
    if (c != (int32_t)c)
      return 0;
    out->off = (int)c;
    out->is_param = base.is_param;
    return 1;
  }
  return 0;
}

static int ir_resolve_stack_addr_value_ex(TCCIRState *ir, IROperand op, int at_idx,
                                          StackAddrValue *out, int depth)
{
  if (!ir || !out || depth > 12)
    return 0;

  /* Direct stack address (Addr[StackLoc[X]], i.e. STACKOFF tag, no vreg, not lval). */
  if (irop_get_tag(op) == IROP_TAG_STACKOFF && irop_get_vreg(op) == -1 && !op.is_lval)
  {
    out->off = (int)irop_get_imm64_ex(ir, op);
    out->is_param = op.is_param;
    return 1;
  }

  int32_t vr = irop_get_vreg(op);
  if (vr < 0 || (sav_temp_only && TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP))
    return 0;

  /* Address-taken or volatile variables may be modified indirectly across calls or stores. */
  if (sav_vreg_is_addrtaken(ir, vr))
    return 0;

  /* Fast reject: a vreg with no def anywhere resolves to 0 — skip the scan. */
  if (sav_vreg_has_no_def(vr))
    return 0;

  if (ir_resolve_unique_stack_addr(ir, op, at_idx, out, depth))
    return 1;

  /* A vreg read at a merge point has an edge-dependent value — bail. */
  if (at_idx >= 0 && at_idx < ir->next_instruction_index &&
      ir->compact_instructions[at_idx].is_jump_target)
    return 0;

  for (int j = at_idx - 1; j >= 0; j--)
  {
    IRQuadCompact *q = &ir->compact_instructions[j];

    /* Do not scan across an unconditional terminator into an earlier block. */
    if (q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_IJUMP ||
        q->op == TCCIR_OP_RETURNVOID || q->op == TCCIR_OP_RETURNVALUE ||
        q->op == TCCIR_OP_SWITCH_TABLE)
      return 0;

    /* Real def of vr?  STORE-through-pointer / STORE_INDEXED / STORE_POSTINC /
     * FUNCPARAMVAL dests are uses, not defs; a STORE naming the variable is. */
    int is_def_of_vr = 0;
    if (q->op != TCCIR_OP_NOP && irop_config[q->op].has_dest && sav_dest_is_def(ir, q))
    {
      if (tcc_ir_op_dest_vreg(ir, q) == vr)
        is_def_of_vr = 1;
    }

    /* Never cross a merge point (NOPed jump targets included). */
    if (!is_def_of_vr)
    {
      if (q->is_jump_target)
        return 0;
      continue;
    }

    if (q->op == TCCIR_OP_ASSIGN || (q->op == TCCIR_OP_STORE && sav_dest_is_def(ir, q)))
    {
      IROperand src = tcc_ir_op_get_src1(ir, q);
      /* A value loaded through the operand, not the address it holds. */
      if (src.is_lval && !irop_dest_defines_vreg(src))
        return 0;
      return ir_resolve_stack_addr_value_ex(ir, src, j, out, depth + 1);
    }
    if (q->op == TCCIR_OP_ADD || q->op == TCCIR_OP_SUB)
    {
      IROperand s1 = tcc_ir_op_get_src1(ir, q);
      IROperand s2 = tcc_ir_op_get_src2(ir, q);
      StackAddrValue base;
      int64_t c;
      if (s1.is_lval)
        return 0;
      if (!ir_resolve_stack_addr_value_ex(ir, s1, j, &base, depth + 1))
        return 0;
      if (!irop_is_immediate(s2))
        return 0;
      c = irop_get_imm64_ex(ir, s2);
      if (q->op == TCCIR_OP_SUB)
        c = -c;
      c += base.off;
      if (c != (int32_t)c)
        return 0;
      out->off = (int)c;
      out->is_param = base.is_param;
      return 1;
    }
    /* Some other op writes vr — give up. */
    return 0;
  }
  return 0;
}

/* Canonicalize stack-address derefs and fold stack-address arithmetic. */
static int sav_is_vreg_ptr_deref(IROperand op)
{
  return op.is_lval && irop_get_vreg(op) >= 0 && !irop_dest_defines_vreg(op);
}

static int sav_is_direct_stackloc(IROperand op)
{
  return irop_get_tag(op) == IROP_TAG_STACKOFF && irop_get_vreg(op) == -1 &&
         op.is_lval && !irop_is_llocal(op);
}

static int sav_make_direct_stackloc(IROperand orig, StackAddrValue addr, IROperand *out)
{
  if (irop_get_btype(orig) == IROP_BTYPE_STRUCT)
  {
    if (addr.off < -32768 || addr.off > 32767)
      return 0;
    IROperand direct = orig;
    direct.vr = 0;
    irop_set_vreg(&direct, -1);
    direct.tag = IROP_TAG_STACKOFF;
    direct.is_lval = 1;
    direct.btype = IROP_BTYPE_STRUCT;
    direct.u.s.aux_data = (int16_t)addr.off;
    irop_init_phys_regs(&direct);
    direct.is_param = addr.is_param;
    *out = direct;
    return 1;
  }
  IROperand direct = irop_make_stackoff(-1, addr.off, 1, addr.is_param, irop_get_btype(orig));
  direct.is_unsigned = orig.is_unsigned;
  direct.is_complex = orig.is_complex;
  irop_copy_ldouble(&direct, orig);
  irop_carry_access_marks(&direct, orig);
  *out = direct;
  return 1;
}

static IROperand sav_insert_load_before(TCCIRState *ir, int before_idx, IROperand direct)
{
  int32_t tmp_vr = tcc_ir_get_vreg_temp(ir);
  IROperand tmp_op = irop_make_vreg(tmp_vr, irop_get_btype(direct));
  tmp_op.is_unsigned = direct.is_unsigned;
  irop_copy_ldouble(&tmp_op, direct);

  tcc_ir_pool_ensure(ir, 2);
  int ob = ir->iroperand_pool_count;
  tcc_ir_pool_add(ir, tmp_op);
  tcc_ir_pool_add(ir, direct);

  if (ir->next_instruction_index + 1 >= ir->compact_instructions_size)
  {
    int new_size = ir->compact_instructions_size << 1;
    if (new_size < 16)
      new_size = 16;
    ir->compact_instructions = tcc_hot_realloc(ir->compact_instructions, sizeof(IRQuadCompact) * (size_t)new_size);
    ir->compact_instructions_size = new_size;
  }

  IRQuadCompact lq;
  memset(&lq, 0, sizeof(lq));
  lq.op = TCCIR_OP_LOAD;
  lq.operand_base = ob;
  lq.line_num = ir->compact_instructions[before_idx].line_num;
  lq.is_jump_target = ir->compact_instructions[before_idx].is_jump_target;
  lq.orig_index = tcc_ir_fresh_orig_index(ir);
  ir->compact_instructions[before_idx].is_jump_target = 0;

  for (int k = ir->next_instruction_index; k > before_idx; k--)
    ir->compact_instructions[k] = ir->compact_instructions[k - 1];
  ir->compact_instructions[before_idx] = lq;
  ir->next_instruction_index++;

  for (int k = 0; k < ir->next_instruction_index; k++)
  {
    IRQuadCompact *jq = &ir->compact_instructions[k];
    if (jq->op == TCCIR_OP_JUMP || jq->op == TCCIR_OP_JUMPIF)
    {
      int target = (int)tcc_ir_op_dest_imm(ir, jq);
      if (target > before_idx)
        tcc_ir_op_set_dest_imm32(ir, jq, target + 1, IROP_BTYPE_INT32);
    }
  }
  for (int t = 0; t < ir->num_switch_tables; t++)
  {
    TCCIRSwitchTable *table = &ir->switch_tables[t];
    if (table->default_target > before_idx)
      table->default_target += 1;
    if (table->targets)
    {
      for (int j = 0; j < table->num_entries; j++)
        if (table->targets[j] > before_idx)
          table->targets[j] += 1;
    }
  }
  tcc_ir_frame_scope_insert(ir, before_idx);
  if (sav_def_only && sav_def_present_maxpos >= 0)
  {
    int total = (sav_def_present_maxpos + 1) * 3;
    for (int k = 0; k < total; k++)
      if (sav_def_only[k] >= before_idx)
        sav_def_only[k]++;
  }
  return tmp_op;
}

int tcc_ir_opt_stack_addr_simplify_ex(TCCIRState *ir, int temp_only)
{
  int n = ir ? ir->next_instruction_index : 0;
  int changes = 0;

  if (!ir || ir->func_has_label_addr ||
      (ir_opt_fn_features(ir) & (IR_FN_IJUMP | IR_FN_INLINE_ASM | IR_FN_ASM_OPERAND | IR_FN_MAY_BRANCH)))
    return 0;

  sav_temp_only = temp_only;
  sav_build_def_map(ir);

  for (int i = 0; i < n; i++)
  {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;

    if (q->op == TCCIR_OP_STORE)
    {
      IROperand dest = tcc_ir_op_get_dest(ir, q);
      if (sav_is_vreg_ptr_deref(dest))
      {
        StackAddrValue addr;
        IROperand direct;
        if (ir_resolve_stack_addr_value_ex(ir, dest, i, &addr, 0) &&
            sav_make_direct_stackloc(dest, addr, &direct))
        {
          tcc_ir_set_dest(ir, i, direct);
          changes++;
        }
      }
    }

    if (q->op != TCCIR_OP_LEA && q->op != TCCIR_OP_BLOCK_COPY &&
        q->op != TCCIR_OP_FUNCCALLVAL && q->op != TCCIR_OP_FUNCCALLVOID &&
        q->op != TCCIR_OP_INLINE_ASM &&
        q->op != TCCIR_OP_LOAD_INDEXED && q->op != TCCIR_OP_STORE_INDEXED &&
        q->op != TCCIR_OP_LOAD_POSTINC && q->op != TCCIR_OP_STORE_POSTINC)
    {
      int split_to_load = (q->op != TCCIR_OP_LOAD && q->op != TCCIR_OP_ASSIGN);
      for (int side = 0; side < 2; side++)
      {
        int has = (side == 0) ? irop_config[q->op].has_src1 : irop_config[q->op].has_src2;
        if (!has)
          continue;
        IROperand src = (side == 0) ? tcc_ir_op_get_src1(ir, q) : tcc_ir_op_get_src2(ir, q);
        IROperand direct = src;
        int have_direct = 0;
        if (sav_is_vreg_ptr_deref(src))
        {
          StackAddrValue addr;
          if (ir_resolve_stack_addr_value_ex(ir, src, i, &addr, 0) &&
              sav_make_direct_stackloc(src, addr, &direct))
            have_direct = 1;
        }
        else if (split_to_load && sav_is_direct_stackloc(src))
        {
          have_direct = 2;
        }
        if (!have_direct)
          continue;
        if (split_to_load && irop_get_btype(direct) != IROP_BTYPE_STRUCT &&
            !direct.is_complex && !tcc_ir_access_is_volatile(ir, direct))
        {
          IROperand tmp_op = sav_insert_load_before(ir, i, direct);
          i++;
          n++;
          q = &ir->compact_instructions[i];
          if (side == 0)
            tcc_ir_set_src1(ir, i, tmp_op);
          else
            tcc_ir_set_src2(ir, i, tmp_op);
          changes++;
        }
        else if (have_direct == 1)
        {
          if (side == 0)
            tcc_ir_set_src1(ir, i, direct);
          else
            tcc_ir_set_src2(ir, i, direct);
          changes++;
        }
      }
    }

    if ((q->op == TCCIR_OP_ADD || q->op == TCCIR_OP_SUB) && irop_config[q->op].has_dest)
    {
      IROperand src1 = tcc_ir_op_get_src1(ir, q);
      IROperand src2 = tcc_ir_op_get_src2(ir, q);
      StackAddrValue a1, a2;
      int folded = 0;
      int64_t result = 0;

      if (q->op == TCCIR_OP_SUB && !src1.is_lval && !src2.is_lval &&
          ir_resolve_stack_addr_value_ex(ir, src1, i, &a1, 0) &&
          ir_resolve_stack_addr_value_ex(ir, src2, i, &a2, 0) &&
          a1.is_param == a2.is_param)
      {
        result = (int64_t)a1.off - (int64_t)a2.off;
        folded = 1;
      }

      if (folded && result == (int32_t)result)
      {
        IROperand dest = tcc_ir_op_get_dest(ir, q);
        q->op = TCCIR_OP_ASSIGN;
        tcc_ir_set_src1_imm32(ir, i, (int32_t)result, irop_get_btype(dest));
        tcc_ir_set_src2_none(ir, i);
        changes++;
      }
    }
  }

  sav_temp_only = 0;
  sav_free_def_map();
  return changes;
}

int tcc_ir_opt_stack_addr_simplify(TCCIRState *ir)
{
  return tcc_ir_opt_stack_addr_simplify_ex(ir, 0);
}

/* Fold CMP whose operands resolve to the same stack-frame offset. */
int tcc_ir_opt_cmp_stack_addr_fold(TCCIRState *ir)
{
  int n = ir->next_instruction_index;
  int changes = 0;
  if (n < 2)
    return 0;

  /* IJUMP safety: address-taken labels aren't is_jump_target — bail. */
  if (ir_opt_fn_features(ir) & IR_FN_IJUMP)
    return 0;

  sav_build_def_map(ir);

  for (int i = 0; i < n - 1; i++)
  {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op != TCCIR_OP_CMP)
      continue;

    IROperand s1 = tcc_ir_op_get_src1(ir, q);
    IROperand s2 = tcc_ir_op_get_src2(ir, q);

    int off1, off2;
    if (!ir_resolve_stack_addr_value(ir, s1, i, &off1))
      continue;
    if (!ir_resolve_stack_addr_value(ir, s2, i, &off2))
      continue;
    if (off1 != off2)
      continue; /* could fold to !equal too, but be conservative */

    IRQuadCompact *next = &ir->compact_instructions[i + 1];
    if (next->op == TCCIR_OP_JUMPIF)
    {
      int tok = (int)tcc_ir_op_src1_imm(ir, next);
      int result = evaluate_compare_condition(0, 0, tok); /* equal-equal */
      if (result < 0)
        continue;
      IROperand jmp_dest = tcc_ir_op_get_dest(ir, next);
      LOG_IR_GEN("OPTIMIZE: CMP stack-addr fold at %d (off=%d, %s)",
                 i, off1, result ? "taken" : "not taken");
      if (result)
      {
        q->op = TCCIR_OP_NOP;
        next->op = TCCIR_OP_JUMP;
        tcc_ir_set_dest(ir, i + 1, jmp_dest);
      }
      else
      {
        q->op = TCCIR_OP_NOP;
        next->op = TCCIR_OP_NOP;
      }
      changes++;
    }
    else if (next->op == TCCIR_OP_SELECT)
    {
      IROperand select_cond = ir->iroperand_pool[next->operand_base + 3];
      int tok = (int)irop_get_imm64_ex(ir, select_cond);
      int result = evaluate_compare_condition(0, 0, tok);
      if (result < 0)
        continue;
      IROperand then_val = tcc_ir_op_get_src1(ir, next);
      IROperand else_val = tcc_ir_op_get_src2(ir, next);
      IROperand chosen = result ? then_val : else_val;
      q->op = TCCIR_OP_NOP;
      next->op = TCCIR_OP_ASSIGN;
      tcc_ir_set_src1(ir, i + 1, chosen);
      tcc_ir_set_src2_none(ir, i + 1);
      changes++;
    }
  }
  sav_free_def_map();
  return changes;
}

