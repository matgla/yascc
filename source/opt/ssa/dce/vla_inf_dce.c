/*
 *  TCC IR - SSA DCE: VLA dead-struct/alloca-fwd/zero-size & dead-before-infinite-loop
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
#include "ir.h"
#include "opt.h"
#include "ssa_opt.h"
#include "opt_engine.h"
#include "opt_utils.h"
#include "licm.h"
#include "dce_common.h"
#include "dce_passes.h"

/* ============================================================================
 * VLA Helpers & Passes (dead_vla_struct, alloca_load_fwd, zero_vla)
 * ============================================================================ */

static int vla_op_reads_slot(IROperand op, int32_t slot)
{
  return op.is_lval && irop_get_tag(op) == IROP_TAG_STACKOFF && irop_is_local(op) &&
         irop_get_vreg(op) == -1 && irop_get_stack_offset(op) == slot;
}

static int vla_op_touches_slot(IROperand op, int32_t slot)
{
  return irop_get_tag(op) == IROP_TAG_STACKOFF && irop_is_local(op) &&
         irop_get_vreg(op) == -1 && irop_get_stack_offset(op) == slot;
}

static int vla_op_is_temp(IROperand op, int *out_pos)
{
  if (op.is_lval)
    return 0;
  int32_t vr = irop_get_vreg(op);
  if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  *out_pos = TCCIR_DECODE_VREG_POSITION(vr);
  return 1;
}

static int vla_op_is_temp_lval(IROperand op, int *out_pos)
{
  if (!op.is_lval)
    return 0;
  int32_t vr = irop_get_vreg(op);
  if (vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) != TCCIR_VREG_TYPE_TEMP)
    return 0;
  *out_pos = TCCIR_DECODE_VREG_POSITION(vr);
  return 1;
}

static int vla_op_is_tainted_src(IROperand op, int32_t slot, const uint8_t *tainted, int max_tmp)
{
  if (vla_op_reads_slot(op, slot))
    return 1;
  int tpos;
  return vla_op_is_temp(op, &tpos) && tpos <= max_tmp && tainted[tpos];
}

static int vla_op_is_pure_int_opcode(TccIrOp op)
{
  switch (op) {
  case TCCIR_OP_AND:
  case TCCIR_OP_OR:
  case TCCIR_OP_XOR:
  case TCCIR_OP_SHL:
  case TCCIR_OP_SHR:
  case TCCIR_OP_SAR:
  case TCCIR_OP_ROR:
  case TCCIR_OP_MUL:
  case TCCIR_OP_UMULL:
  case TCCIR_OP_DIV:
  case TCCIR_OP_UDIV:
  case TCCIR_OP_PDIV:
  case TCCIR_OP_UMOD:
  case TCCIR_OP_IMOD:
  case TCCIR_OP_UBFX:
  case TCCIR_OP_SBFX:
    return 1;
  default:
    return 0;
  }
}

/* Compute non_addr[pos] = 1 for single-def SSA TEMPs proven to hold pure
 * non-address integers, independent of block ordering (TCC_SHUFFLE_BLOCKS). */
static void vla_compute_non_addr_temps(IRSSAOptCtx *ctx, uint8_t *non_addr, int max_tmp)
{
  TCCIRState *ir = ctx->ir;
  memset(non_addr, 0, (size_t)max_tmp + 1);

  for (int iter = 0, changed = 1; changed && iter < 16; iter++) {
    changed = 0;
    for (int i = 0; i < ir->next_instruction_index; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest ||
          q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_STORE_INDEXED ||
          q->op == TCCIR_OP_STORE_POSTINC)
        continue;
      IROperand d = tcc_ir_op_get_dest(ir, q);
      int dpos;
      if (!vla_op_is_temp(d, &dpos) || dpos > max_tmp || non_addr[dpos])
        continue;
      int32_t dvr = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, dpos);
      IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, dvr);
      if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_phi_block >= 0)
        continue;

      int is_int = 0;
      if (vla_op_is_pure_int_opcode(q->op)) {
        is_int = 1;
      } else if (q->op == TCCIR_OP_ASSIGN) {
        IROperand s1 = tcc_ir_op_get_src1(ir, q);
        int sp;
        if (irop_is_plain_imm(s1) || (vla_op_is_temp(s1, &sp) && sp <= max_tmp && non_addr[sp]))
          is_int = 1;
      } else if (q->op == TCCIR_OP_ADD || q->op == TCCIR_OP_SUB) {
        IROperand s1 = tcc_ir_op_get_src1(ir, q);
        IROperand s2 = tcc_ir_op_get_src2(ir, q);
        int p1, p2;
        int ok1 = irop_is_plain_imm(s1) || (vla_op_is_temp(s1, &p1) && p1 <= max_tmp && non_addr[p1]);
        int ok2 = irop_is_plain_imm(s2) || (vla_op_is_temp(s2, &p2) && p2 <= max_tmp && non_addr[p2]);
        if (ok1 && ok2)
          is_int = 1;
      }
      if (is_int) {
        non_addr[dpos] = 1;
        changed = 1;
      }
    }
    /* A PHI whose every incoming operand is plain-int is also plain-int (e.g. loop index i). */
    if (ctx->ssa && ctx->ssa->block_phis && ctx->cfg) {
      for (int b = 0; b < ctx->cfg->num_blocks; b++) {
        for (IRPhiNode *phi = ctx->ssa->block_phis[b]; phi; phi = phi->next) {
          int32_t dvr = phi->dest_vreg;
          if (dvr < 0 || TCCIR_DECODE_VREG_TYPE(dvr) != TCCIR_VREG_TYPE_TEMP)
            continue;
          int dpos = TCCIR_DECODE_VREG_POSITION(dvr);
          if (dpos > max_tmp || non_addr[dpos] || phi->num_operands <= 0)
            continue;
          int all_int = 1;
          for (int k = 0; k < phi->num_operands; k++) {
            int32_t ovr = phi->operands[k].vreg;
            if (ovr < 0 || TCCIR_DECODE_VREG_TYPE(ovr) != TCCIR_VREG_TYPE_TEMP) {
              all_int = 0;
              break;
            }
            int op_pos = TCCIR_DECODE_VREG_POSITION(ovr);
            if (op_pos != dpos && (op_pos > max_tmp || !non_addr[op_pos])) {
              all_int = 0;
              break;
            }
          }
          /* Require at least one non-self incoming operand so a self-cycle isn't vacuous. */
          int any_ext = 0;
          for (int k = 0; k < phi->num_operands; k++)
            if (phi->operands[k].vreg != dvr)
              any_ext = 1;
          if (all_int && any_ext) {
            non_addr[dpos] = 1;
            changed = 1;
          }
        }
      }
    }
  }
}

static int vla_op_is_addr_like(IROperand op, int32_t slot, const uint8_t *tainted,
                               const uint8_t *non_addr, int max_tmp)
{
  if (irop_is_plain_imm(op))
    return 0;
  if (irop_is_sym(op) || vla_op_reads_slot(op, slot))
    return 1;
  int pos;
  if (vla_op_is_temp(op, &pos) && pos <= max_tmp)
    return tainted[pos] || !non_addr[pos];
  return 1;
}

/* Order-independent SSA taint analysis for a VLA at `vla_idx`: iterates over
 * all instructions and PHIs to a fixpoint so TCC_SHUFFLE_BLOCKS cannot hide a
 * reader or derived address placed at an earlier instruction index. */
static int analyze_dead_vla_ssa(IRSSAOptCtx *ctx, int vla_idx, int max_tmp,
                                const uint8_t *non_addr, uint8_t *tainted,
                                uint8_t *in_kill, int *kill_idx, int *kill_count,
                                int *out_save_idx)
{
  TCCIRState *ir = ctx->ir;
  int n = ir->next_instruction_index;
  *kill_count = 0;
  *out_save_idx = -1;
  memset(tainted, 0, (size_t)max_tmp + 1);
  memset(in_kill, 0, (size_t)n);

  int save_idx = -1;
  int vla_blk = ctx->cfg ? ctx->cfg->instr_to_block[vla_idx] : -1;
  for (int j = vla_idx + 1; j < n; j++) {
    if (ctx->cfg && ctx->cfg->instr_to_block[j] != vla_blk)
      break;
    TccIrOp op = ir->compact_instructions[j].op;
    if (op == TCCIR_OP_NOP)
      continue;
    if (op == TCCIR_OP_VLA_SP_SAVE)
      save_idx = j;
    break;
  }
  if (save_idx < 0)
    return 0;

  IROperand save_dest = tcc_ir_op_get_dest(ir, &ir->compact_instructions[save_idx]);
  if (!vla_op_touches_slot(save_dest, irop_get_stack_offset(save_dest)) || save_dest.is_lval)
    return 0;
  int32_t slot = irop_get_stack_offset(save_dest);

  /* Reject any second writer to `slot` anywhere in the function. */
  for (int j = 0; j < n; j++) {
    if (j == save_idx)
      continue;
    IRQuadCompact *q = &ir->compact_instructions[j];
    if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest)
      continue;
    IROperand d = tcc_ir_op_get_dest(ir, q);
    if ((d.is_lval || q->op == TCCIR_OP_VLA_SP_SAVE) && vla_op_touches_slot(d, slot))
      return 0;
  }

  for (int changed = 1; changed;) {
    changed = 0;

    /* A tainted pointer flowing into any PHI (e.g. `c ? a + 1 : g`) escapes single-source taint. */
    if (ctx->ssa && ctx->ssa->block_phis && ctx->cfg) {
      for (int b = 0; b < ctx->cfg->num_blocks; b++) {
        for (IRPhiNode *phi = ctx->ssa->block_phis[b]; phi; phi = phi->next) {
          for (int k = 0; k < phi->num_operands; k++) {
            int32_t ovr = phi->operands[k].vreg;
            if (ovr >= 0 && TCCIR_DECODE_VREG_TYPE(ovr) == TCCIR_VREG_TYPE_TEMP) {
              int p = TCCIR_DECODE_VREG_POSITION(ovr);
              if (p <= max_tmp && tainted[p])
                return 0;
            }
          }
        }
      }
    }

    for (int j = 0; j < n; j++) {
      if (j == vla_idx || j == save_idx)
        continue;
      IRQuadCompact *q = &ir->compact_instructions[j];
      if (q->op == TCCIR_OP_NOP)
        continue;

      if (q->op == TCCIR_OP_VLA_SP_RESTORE) {
        if (vla_op_reads_slot(tcc_ir_op_get_src1(ir, q), slot))
          return 0;
        continue;
      }

      int has_d = irop_config[q->op].has_dest;
      int has_s1 = irop_config[q->op].has_src1;
      int has_s2 = irop_config[q->op].has_src2;
      int has_acc = tcc_ir_op_has_value_slot3(q->op);
      IROperand d = has_d ? tcc_ir_op_get_dest(ir, q) : IROP_NONE;
      IROperand s1 = has_s1 ? tcc_ir_op_get_src1(ir, q) : IROP_NONE;
      IROperand s2 = has_s2 ? tcc_ir_op_get_src2(ir, q) : IROP_NONE;
      IROperand acc = has_acc ? tcc_ir_op_get_accum(ir, q) : IROP_NONE;

      int deref_pos;
      if ((has_s1 && vla_op_is_temp_lval(s1, &deref_pos) && deref_pos <= max_tmp && tainted[deref_pos]) ||
          (has_s2 && vla_op_is_temp_lval(s2, &deref_pos) && deref_pos <= max_tmp && tainted[deref_pos]) ||
          (has_acc && vla_op_is_temp_lval(acc, &deref_pos) && deref_pos <= max_tmp && tainted[deref_pos]))
        return 0;

      if (q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_STORE_INDEXED ||
          q->op == TCCIR_OP_STORE_POSTINC) {
        int dpos, tpos;
        int dest_tainted = has_d &&
                           (q->op == TCCIR_OP_STORE ? vla_op_is_temp_lval(d, &dpos)
                                                    : vla_op_is_temp(d, &dpos)) &&
                           dpos <= max_tmp && tainted[dpos];
        if (has_s1 && (vla_op_reads_slot(s1, slot) ||
                       (vla_op_is_temp(s1, &tpos) && tpos <= max_tmp && tainted[tpos])))
          return 0;
        if (has_s2 && (vla_op_reads_slot(s2, slot) ||
                       (vla_op_is_temp(s2, &tpos) && tpos <= max_tmp && tainted[tpos])))
          return 0;
        if (dest_tainted) {
          if (tcc_ir_instr_access_is_volatile(ir, q))
            return 0;
          if (!in_kill[j]) {
            in_kill[j] = 1;
            kill_idx[(*kill_count)++] = j;
          }
        }
        continue;
      }

      int tpos;
      int reads_slot = (has_s1 && vla_op_reads_slot(s1, slot)) ||
                       (has_s2 && vla_op_reads_slot(s2, slot)) ||
                       (has_acc && vla_op_reads_slot(acc, slot));
      int reads_tainted = (has_s1 && vla_op_is_temp(s1, &tpos) && tpos <= max_tmp && tainted[tpos]) ||
                          (has_s2 && vla_op_is_temp(s2, &tpos) && tpos <= max_tmp && tainted[tpos]) ||
                          (has_acc && vla_op_is_temp(acc, &tpos) && tpos <= max_tmp && tainted[tpos]);
      /* Non-lval address of `slot` taken anywhere bails. */
      if ((has_s1 && !s1.is_lval && vla_op_touches_slot(s1, slot)) ||
          (has_s2 && !s2.is_lval && vla_op_touches_slot(s2, slot)) ||
          (has_acc && !acc.is_lval && vla_op_touches_slot(acc, slot)))
        return 0;

      if (!reads_slot && !reads_tainted)
        continue;

      if (q->op == TCCIR_OP_ADD) {
        int s1_t = has_s1 && vla_op_is_tainted_src(s1, slot, tainted, max_tmp);
        int s2_t = has_s2 && vla_op_is_tainted_src(s2, slot, tainted, max_tmp);
        if (!has_s1 || !has_s2 || s1_t == s2_t)
          return 0;
        IROperand other = s1_t ? s2 : s1;
        if (vla_op_is_addr_like(other, slot, tainted, non_addr, max_tmp))
          return 0;
      } else if (q->op == TCCIR_OP_SUB) {
        if (!has_s1 || !has_s2 || !vla_op_is_tainted_src(s1, slot, tainted, max_tmp) ||
            vla_op_is_tainted_src(s2, slot, tainted, max_tmp) ||
            vla_op_is_addr_like(s2, slot, tainted, non_addr, max_tmp))
          return 0;
      } else if (q->op != TCCIR_OP_ASSIGN && q->op != TCCIR_OP_LEA) {
        return 0;
      }

      int dpos;
      if (!has_d || !vla_op_is_temp(d, &dpos) || dpos > max_tmp)
        return 0;
      int32_t dvr = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, dpos);
      IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, dvr);
      if (!vi || ssa_opt_def_total(vi) != 1 || vi->def_phi_block >= 0)
        return 0;

      if (!tainted[dpos]) {
        tainted[dpos] = 1;
        changed = 1;
      }
      if (!in_kill[j]) {
        in_kill[j] = 1;
        kill_idx[(*kill_count)++] = j;
      }
    }
  }

  *out_save_idx = save_idx;
  return 1;
}

static void vla_refresh_frame_pointer_flags(TCCIRState *ir)
{
  if (!tcc_state)
    return;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    int op = ir->compact_instructions[i].op;
    if (op == TCCIR_OP_VLA_ALLOC || op == TCCIR_OP_BUILTIN_APPLY_ARGS ||
        op == TCCIR_OP_BUILTIN_APPLY || op == TCCIR_OP_SET_CHAIN)
      return;
  }
  tcc_state->force_frame_pointer = 0;
  tcc_state->need_frame_pointer = 0;
}

static int dce_dead_vla_struct_ssa(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  int n = ir->next_instruction_index;
  if (n == 0 || !ctx->cfg)
    return 0;
  if (tcc_ir_opt_pass_disabled("ssa:dce:dead_vla_struct") ||
      tcc_ir_opt_pass_disabled("dead_vla_struct"))
    return 0;
  if (ir->captured_count > 0 || ir->has_static_chain ||
      (tcc_state && tcc_state->nb_nested_funcs > 0))
    return 0;
  if (ir_opt_fn_features(ir) &
      (IR_FN_IJUMP | IR_FN_SETJMP | IR_FN_LONGJMP | IR_FN_NL_SETJMP |
       IR_FN_NL_LONGJMP | IR_FN_INLINE_ASM))
    return 0;

  int max_tmp = ctx->vinfo_cap > 0 ? ctx->vinfo_cap : 0;
  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP || !irop_config[q->op].has_dest)
      continue;
    int32_t vr = tcc_ir_op_dest_vreg(ir, q);
    if (vr >= 0 && TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP) {
      int pos = TCCIR_DECODE_VREG_POSITION(vr);
      if (pos > max_tmp)
        max_tmp = pos;
    }
  }

  uint8_t *non_addr = tcc_malloc((size_t)max_tmp + 1);
  uint8_t *tainted = tcc_malloc((size_t)max_tmp + 1);
  uint8_t *in_kill = tcc_malloc((size_t)n);
  int *kill_idx = tcc_malloc((size_t)n * sizeof(int));

  vla_compute_non_addr_temps(ctx, non_addr, max_tmp);

  int total_changes = 0;
  for (int i = 0; i < n; i++) {
    if (ir->compact_instructions[i].op != TCCIR_OP_VLA_ALLOC)
      continue;
    int save_idx = -1, kill_count = 0;
    if (!analyze_dead_vla_ssa(ctx, i, max_tmp, non_addr, tainted, in_kill,
                              kill_idx, &kill_count, &save_idx))
      continue;

    ssa_opt_nop_instr(ctx, i);
    ssa_opt_nop_instr(ctx, save_idx);
    for (int k = 0; k < kill_count; k++)
      ssa_opt_nop_instr(ctx, kill_idx[k]);
    total_changes += 2 + kill_count;
  }

  tcc_free(kill_idx);
  tcc_free(in_kill);
  tcc_free(tainted);
  tcc_free(non_addr);

  if (total_changes > 0) {
    ssa_opt_rebuild_uses(ctx);
    total_changes += dce_temp_worklist(ctx);
    vla_refresh_frame_pointer_flags(ir);
  }
  return total_changes;
}

static int dce_alloca_load_fwd_ssa(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  const IRCFG *cfg = ctx->cfg;
  int n = ir->next_instruction_index;
  if (n == 0 || !cfg)
    return 0;
  if (tcc_ir_opt_pass_disabled("ssa:dce:alloca_load_fwd") ||
      tcc_ir_opt_pass_disabled("alloca_load_fwd"))
    return 0;

  int has_ijump = (ir_opt_fn_features(ir) & IR_FN_IJUMP) != 0;
  if (has_ijump)
    tcc_ir_label_sync(ir);

  int changes = 0;
  for (int b = 0; b < cfg->num_blocks; b++) {
    int start = cfg->blocks[b].start_idx;
    int end = cfg->blocks[b].end_idx;
    for (int i = start; i < end; i++) {
      IRQuadCompact *save = &ir->compact_instructions[i];
      if (save->op != TCCIR_OP_VLA_SP_SAVE)
        continue;

      IROperand save_dest = tcc_ir_op_get_dest(ir, save);
      if (save_dest.is_lval || !vla_op_touches_slot(save_dest, irop_get_stack_offset(save_dest)))
        continue;
      int32_t slot = irop_get_stack_offset(save_dest);

      int j = i + 1;
      while (j < end && ir->compact_instructions[j].op == TCCIR_OP_NOP &&
             !ir->compact_instructions[j].is_jump_target)
        j++;
      if (j >= end)
        continue;

      IRQuadCompact *ld = &ir->compact_instructions[j];
      if (ld->op != TCCIR_OP_LOAD || ld->is_jump_target)
        continue;

      if (has_ijump) {
        int blocked = 0;
        for (int k = 0; k < ir->label_count && !blocked; k++) {
          int p = ir->label_pos[IR_LABEL_WORDS * k + 1];
          blocked = (p > i && p <= j);
        }
        if (blocked)
          continue;
      }

      IROperand ld_src = tcc_ir_op_get_src1(ir, ld);
      IROperand ld_dest = tcc_ir_op_get_dest(ir, ld);
      if (!vla_op_reads_slot(ld_src, slot) || irop_is_llocal(ld_src))
        continue;
      if (irop_needs_pair(ld_dest) || (ld_dest.btype != IROP_BTYPE_INT32 && ld_dest.btype != 0))
        continue;
      if (irop_get_tag(ld_dest) != IROP_TAG_VREG || ld_dest.is_lval)
        continue;
      int32_t ld_vr = irop_get_vreg(ld_dest);
      if (ld_vr < 0)
        continue;
      if (TCCIR_DECODE_VREG_TYPE(ld_vr) == TCCIR_VREG_TYPE_TEMP) {
        IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, ld_vr);
        if (vi && ssa_opt_def_total(vi) > 1)
          continue;
      }

      int isolated = 1;
      for (int k = 0; k < n && isolated; k++) {
        if (k == i || k == j)
          continue;
        IRQuadCompact *q = &ir->compact_instructions[k];
        if (q->op == TCCIR_OP_NOP)
          continue;
        if (irop_config[q->op].has_dest && vla_op_touches_slot(tcc_ir_op_get_dest(ir, q), slot))
          isolated = 0;
        if (irop_config[q->op].has_src1 && vla_op_touches_slot(tcc_ir_op_get_src1(ir, q), slot))
          isolated = 0;
        if (irop_config[q->op].has_src2 && vla_op_touches_slot(tcc_ir_op_get_src2(ir, q), slot))
          isolated = 0;
        if (tcc_ir_op_has_value_slot3(q->op) && vla_op_touches_slot(tcc_ir_op_get_accum(ir, q), slot))
          isolated = 0;
      }
      if (!isolated)
        continue;

      tcc_ir_set_dest(ir, i, irop_make_vreg(ld_vr, IROP_BTYPE_INT32));
      ld->op = TCCIR_OP_NOP;
      if (TCCIR_DECODE_VREG_TYPE(ld_vr) == TCCIR_VREG_TYPE_TEMP) {
        IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, ld_vr);
        if (vi)
          vi->def_instr = i;
      }
      changes++;
    }
  }
  return changes;
}

/* CFG-aware check that `save_idx` dominates `restore_idx` and no `VLA_ALLOC`
 * can execute on any CFG path from `save_idx` to `restore_idx` (invariant
 * under TCC_SHUFFLE_BLOCKS). */
static int vla_region_has_no_alloc_cfg(TCCIRState *ir, const IRCFG *cfg, int save_idx, int restore_idx)
{
  int sb = cfg->instr_to_block[save_idx];
  int rb = cfg->instr_to_block[restore_idx];
  if (sb < 0 || rb < 0)
    return 0;
  if (sb == rb) {
    if (restore_idx <= save_idx)
      return 0;
    for (int j = save_idx + 1; j < restore_idx; j++)
      if (ir->compact_instructions[j].op == TCCIR_OP_VLA_ALLOC)
        return 0;
    return 1;
  }

  int nb = cfg->num_blocks;
  uint8_t *vis = tcc_mallocz((size_t)nb);
  int *stk = tcc_malloc((size_t)nb * sizeof(int));
  int sp = 0, ok = 1;
  vis[rb] = 1;
  stk[sp++] = rb;

  while (sp > 0) {
    int b = stk[--sp];
    if (b == sb)
      continue;
    if (b == 0 || cfg->blocks[b].num_preds == 0) {
      ok = 0; /* `rb` is reachable bypassing `sb` */
      break;
    }
    for (int k = 0; k < cfg->blocks[b].num_preds; k++) {
      int p = cfg->blocks[b].preds[k];
      if (p >= 0 && p < nb && !vis[p]) {
        vis[p] = 1;
        stk[sp++] = p;
      }
    }
  }

  if (ok && !vis[sb])
    ok = 0;

  /* Check if `sb` itself can be re-entered on a cycle before reaching `rb`. */
  int sb_in_cycle = 0;
  if (ok) {
    for (int k = 0; k < cfg->blocks[sb].num_preds; k++) {
      int p = cfg->blocks[sb].preds[k];
      if (p >= 0 && p < nb && vis[p])
        sb_in_cycle = 1;
    }
  }

  if (ok) {
    int sb_lo = sb_in_cycle ? cfg->blocks[sb].start_idx : save_idx + 1;
    for (int j = sb_lo; j < cfg->blocks[sb].end_idx && ok; j++)
      if (j != save_idx && ir->compact_instructions[j].op == TCCIR_OP_VLA_ALLOC)
        ok = 0;
    for (int j = cfg->blocks[rb].start_idx; j < restore_idx && ok; j++)
      if (ir->compact_instructions[j].op == TCCIR_OP_VLA_ALLOC)
        ok = 0;
    for (int b = 0; b < nb && ok; b++) {
      if (!vis[b] || b == sb || b == rb)
        continue;
      for (int j = cfg->blocks[b].start_idx; j < cfg->blocks[b].end_idx; j++)
        if (ir->compact_instructions[j].op == TCCIR_OP_VLA_ALLOC) {
          ok = 0;
          break;
        }
    }
  }

  tcc_free(stk);
  tcc_free(vis);
  return ok;
}

static int dce_zero_vla_ssa(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  const IRCFG *cfg = ctx->cfg;
  int n = ir->next_instruction_index;
  if (n == 0 || !cfg)
    return 0;
  if (tcc_ir_opt_pass_disabled("ssa:dce:zero_vla") ||
      tcc_ir_opt_pass_disabled("zero_vla"))
    return 0;
  if (ir_opt_fn_features(ir) &
      (IR_FN_IJUMP | IR_FN_SETJMP | IR_FN_LONGJMP | IR_FN_INLINE_ASM))
    return 0;

  int changes = 0;
  int killed_alloc = 0;

  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op != TCCIR_OP_VLA_ALLOC)
      continue;

    IROperand size_op = tcc_ir_op_get_src1(ir, q);
    int size_is_zero = 0;

    if (irop_is_immediate(size_op) && !size_op.is_lval &&
        irop_get_imm64_ex(ir, size_op) == 0) {
      size_is_zero = 1;
    } else if (!size_op.is_lval && irop_get_vreg(size_op) >= 0 &&
               TCCIR_DECODE_VREG_TYPE(irop_get_vreg(size_op)) == TCCIR_VREG_TYPE_TEMP) {
      IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, irop_get_vreg(size_op));
      if (vi && ssa_opt_def_total(vi) == 1 && vi->def_instr >= 0) {
        IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
        if (dq->op == TCCIR_OP_ASSIGN) {
          IROperand ds = tcc_ir_op_get_src1(ir, dq);
          if (irop_is_immediate(ds) && !ds.is_lval && irop_get_imm64_ex(ir, ds) == 0)
            size_is_zero = 1;
        }
      }
    } else if (irop_get_tag(size_op) == IROP_TAG_STACKOFF && irop_is_local(size_op)) {
      int32_t slot = irop_get_stack_offset(size_op);
      int b = cfg->instr_to_block[i];
      int bstart = b >= 0 ? cfg->blocks[b].start_idx : 0;
      for (int j = i - 1; j >= bstart; j--) {
        IRQuadCompact *qj = &ir->compact_instructions[j];
        if (qj->op == TCCIR_OP_NOP)
          continue;
        if (qj->op == TCCIR_OP_STORE) {
          IROperand dest = tcc_ir_op_get_dest(ir, qj);
          if (irop_get_tag(dest) == IROP_TAG_STACKOFF && irop_is_local(dest)) {
            int32_t d_off = irop_get_stack_offset(dest);
            int dw = sl_store_byte_width(irop_get_btype(dest));
            int sw = sl_store_byte_width(irop_get_btype(size_op));
            if (d_off == slot) {
              if (dw > 0 && sw > 0 && dw >= sw &&
                  tcc_ir_op_src1_is_imm(ir, qj) && tcc_ir_op_src1_imm(ir, qj) == 0)
                size_is_zero = 1;
              break;
            }
            if (dw > 0 && d_off < slot && d_off + dw > slot)
              break;
          }
        }
        if (qj->op == TCCIR_OP_FUNCCALLVOID || qj->op == TCCIR_OP_FUNCCALLVAL ||
            qj->op == TCCIR_OP_STORE_INDEXED || qj->op == TCCIR_OP_BLOCK_COPY)
          break;
      }
    }

    if (size_is_zero) {
      ssa_opt_nop_instr(ctx, i);
      changes++;
      killed_alloc = 1;
    }
  }

  /* NOP redundant VLA_SP_SAVE / VLA_SP_RESTORE pairs and lone unread VLA_SP_SAVEs. */
  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op != TCCIR_OP_VLA_SP_SAVE)
      continue;
    IROperand dest = tcc_ir_op_get_dest(ir, q);
    if (irop_get_tag(dest) != IROP_TAG_STACKOFF)
      continue;
    int32_t slot = irop_get_stack_offset(dest);

    int restore_idx = -1, other_reader = 0, other_writer = 0;
    for (int j = 0; j < n; j++) {
      if (j == i)
        continue;
      IRQuadCompact *qj = &ir->compact_instructions[j];
      if (qj->op == TCCIR_OP_NOP)
        continue;
      if (qj->op == TCCIR_OP_VLA_SP_RESTORE) {
        IROperand src = tcc_ir_op_get_src1(ir, qj);
        if (irop_get_tag(src) == IROP_TAG_STACKOFF && irop_get_stack_offset(src) == slot) {
          if (restore_idx >= 0) {
            other_reader = 1;
            break;
          }
          restore_idx = j;
        }
      } else if (qj->op == TCCIR_OP_VLA_SP_SAVE) {
        IROperand d = tcc_ir_op_get_dest(ir, qj);
        if (irop_get_tag(d) == IROP_TAG_STACKOFF && irop_get_stack_offset(d) == slot)
          other_writer = 1;
      } else {
        if (irop_config[qj->op].has_src1) {
          IROperand s1 = tcc_ir_op_get_src1(ir, qj);
          if (irop_get_tag(s1) == IROP_TAG_STACKOFF && irop_get_stack_offset(s1) == slot)
            other_reader = 1;
        }
        if (irop_config[qj->op].has_src2) {
          IROperand s2 = tcc_ir_op_get_src2(ir, qj);
          if (irop_get_tag(s2) == IROP_TAG_STACKOFF && irop_get_stack_offset(s2) == slot)
            other_reader = 1;
        }
        if (tcc_ir_op_has_value_slot3(qj->op)) {
          IROperand acc = tcc_ir_op_get_accum(ir, qj);
          if (irop_get_tag(acc) == IROP_TAG_STACKOFF && irop_get_stack_offset(acc) == slot)
            other_reader = 1;
        }
        if (irop_config[qj->op].has_dest) {
          IROperand d = tcc_ir_op_get_dest(ir, qj);
          if (irop_get_tag(d) == IROP_TAG_STACKOFF && irop_get_stack_offset(d) == slot)
            other_writer = 1;
        }
      }
    }

    if (other_reader || other_writer)
      continue;

    if (restore_idx < 0) {
      ssa_opt_nop_instr(ctx, i);
      changes++;
      continue;
    }

    if (!vla_region_has_no_alloc_cfg(ir, cfg, i, restore_idx))
      continue;

    ssa_opt_nop_instr(ctx, i);
    ssa_opt_nop_instr(ctx, restore_idx);
    changes += 2;
  }

  if (killed_alloc)
    vla_refresh_frame_pointer_flags(ir);
  return changes;
}

int dce_vla_passes(IRSSAOptCtx *ctx)
{
  if (!ctx || !ctx->ir || !tcc_state || !TCC_OPT(tcc_state, opt_dead_store))
    return 0;

  TCCIRState *ir = ctx->ir;
  int has_vla_op = 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    int op = ir->compact_instructions[i].op;
    if (op == TCCIR_OP_VLA_ALLOC || op == TCCIR_OP_VLA_SP_SAVE || op == TCCIR_OP_VLA_SP_RESTORE) {
      has_vla_op = 1;
      break;
    }
  }
  if (!has_vla_op)
    return 0;

  int changes = 0;
  changes += dce_dead_vla_struct_ssa(ctx);
  changes += dce_alloca_load_fwd_ssa(ctx);
  changes += dce_zero_vla_ssa(ctx);
  return changes;
}

/* ============================================================================
 * Dead Work Before Empty Infinite Loop (ssa:dce:dead_pre_inf)
 * ============================================================================ */

static void dpi_add_succ(int *succs, int *nsucc, int cap, int sb)
{
  if (sb < 0 || *nsucc >= cap)
    return;
  for (int k = 0; k < *nsucc; k++)
    if (succs[k] == sb)
      return;
  succs[(*nsucc)++] = sb;
}

static void dpi_free_block_phis(IRSSAState *ssa, int b)
{
  if (!ssa || !ssa->block_phis)
    return;
  IRPhiNode *phi = ssa->block_phis[b];
  while (phi) {
    IRPhiNode *next = phi->next;
    tcc_free(phi->operands);
    tcc_free(phi);
    phi = next;
  }
  ssa->block_phis[b] = NULL;
}

static int dpi_operand_is_volatile(TCCIRState *ir, IROperand op)
{
  if (irop_is_sym(op)) {
    Sym *sym = irop_get_sym_ex(ir, op);
    if (sym && (sym->type.t & VT_VOLATILE))
      return 1;
  }
  if (op.is_lval && tcc_ir_access_is_volatile(ir, op))
    return 1;
  if (tcc_ir_operand_names_volatile_var(ir, op))
    return 1;
  if (!irop_is_sym(op) && !irop_is_llocal(op)) {
    int32_t vr = irop_get_vreg(op);
    if (vr >= 0 && tcc_ir_vreg_is_valid(ir, vr)) {
      IRLiveInterval *iv = tcc_ir_get_live_interval(ir, vr);
      if (iv && iv->is_volatile)
        return 1;
    }
  }
  return 0;
}

static int dpi_callee_is_elidable(TCCIRState *ir, Sym *callee)
{
  if (!callee)
    return 0;
  const char *name = ir_opt_helper_table_name(callee);
  if (name && (tcc_ir_is_pure_aeabi(name) || ir_opt_is_flag_cmp_helper_name(name) ||
               ir_opt_name_in(name, "__aeabi_fneg\0__aeabi_dneg\0")))
    return 1;
  return tcc_ir_get_func_purity(ir, callee) >= TCC_FUNC_PURITY_PURE;
}

static int dpi_op_is_anchor(TCCIRState *ir, IRQuadCompact *q)
{
  switch (q->op) {
  case TCCIR_OP_JUMP:
  case TCCIR_OP_JUMPIF:
    return 0;
  case TCCIR_OP_RETURNVALUE:
  case TCCIR_OP_RETURNVOID:
  case TCCIR_OP_TRAP:
  case TCCIR_OP_IJUMP:
  case TCCIR_OP_INLINE_ASM:
  case TCCIR_OP_ASM_INPUT:
  case TCCIR_OP_ASM_OUTPUT:
  case TCCIR_OP_CALLSEQ_BEGIN:
  case TCCIR_OP_CALLARG_REG:
  case TCCIR_OP_CALLARG_STACK:
  case TCCIR_OP_CALLSEQ_END:
  case TCCIR_OP_INIT_CHAIN_SLOT:
  case TCCIR_OP_PREFETCH:
  case TCCIR_OP_SETJMP:
  case TCCIR_OP_LONGJMP:
  case TCCIR_OP_NL_SETJMP:
  case TCCIR_OP_NL_LONGJMP:
  case TCCIR_OP_BUILTIN_APPLY_ARGS:
  case TCCIR_OP_BUILTIN_APPLY:
  case TCCIR_OP_BUILTIN_RETURN:
  case TCCIR_OP_VLA_ALLOC:
  case TCCIR_OP_VLA_SP_SAVE:
  case TCCIR_OP_VLA_SP_RESTORE:
  case TCCIR_OP_BLOCK_COPY:
  case TCCIR_OP_SWITCH_TABLE:
  case TCCIR_OP_SWITCH_LOAD:
  case TCCIR_OP_STORE_INDEXED:
  case TCCIR_OP_STORE_POSTINC:
    return 1;
  case TCCIR_OP_STORE: {
    IROperand dest = tcc_ir_op_get_dest(ir, q);
    if (irop_is_sym(dest) && dest.is_lval)
      return dpi_operand_is_volatile(ir, dest);
    if (irop_is_local(dest) && !irop_is_llocal(dest) && dest.is_lval && irop_get_vreg(dest) < 0)
      return dpi_operand_is_volatile(ir, dest);
    if (!dest.is_lval && !irop_is_sym(dest) && !irop_is_llocal(dest)) {
      int32_t dvr = irop_get_vreg(dest);
      if (dvr >= 0) {
        int dvt = TCCIR_DECODE_VREG_TYPE(dvr);
        if (dvt == TCCIR_VREG_TYPE_TEMP || dvt == TCCIR_VREG_TYPE_VAR || dvt == TCCIR_VREG_TYPE_PARAM)
          return dpi_operand_is_volatile(ir, dest);
      }
    }
    return 1;
  }
  case TCCIR_OP_FUNCCALLVAL:
  case TCCIR_OP_FUNCCALLVOID:
    return !dpi_callee_is_elidable(ir, tcc_ir_op_src1_sym(ir, q));
  case TCCIR_OP_FUNCPARAMVAL:
  case TCCIR_OP_FUNCPARAMVOID:
    /* Call instruction itself anchors non-elidable calls; keep volatile param reads. */
    break;
  default:
    break;
  }

  if (irop_config[q->op].has_dest && dpi_operand_is_volatile(ir, tcc_ir_op_get_dest(ir, q)))
    return 1;
  if (irop_config[q->op].has_src1 && dpi_operand_is_volatile(ir, tcc_ir_op_get_src1(ir, q)))
    return 1;
  if (irop_config[q->op].has_src2 && dpi_operand_is_volatile(ir, tcc_ir_op_get_src2(ir, q)))
    return 1;
  if (tcc_ir_op_has_value_slot3(q->op) && dpi_operand_is_volatile(ir, tcc_ir_op_get_accum(ir, q)))
    return 1;
  return 0;
}

int dce_dead_pre_inf(IRSSAOptCtx *ctx)
{
  if (!ctx || !ctx->ir || !ctx->cfg || !tcc_state)
    return 0;
  if (TCC_OPT(tcc_state, optimize) < 2 || !TCC_OPT(tcc_state, opt_dce))
    return 0;
  if (tcc_ir_opt_pass_disabled("ssa:dce:dead_pre_inf") ||
      tcc_ir_opt_pass_disabled("dead_pre_inf"))
    return 0;

  TCCIRState *ir = ctx->ir;
  const IRCFG *cfg = ctx->cfg;
  int n = ir->next_instruction_index;
  int nb = cfg->num_blocks;
  if (n < 2 || nb < 2 || ir->func_has_asm_goto)
    return 0;

  int have_sink = 0;
  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_IJUMP)
      return 0;
    if (q->op == TCCIR_OP_JUMP && (int)tcc_ir_op_dest_u_imm32(ir, q) == i)
      have_sink = 1;
  }
  if (!have_sink)
    return 0;

  /* Build live per-block successor lists from current instructions so any
   * earlier folded JUMPIF/NOPs in this SSA round are respected accurately. */
  int max_edges = nb * 2 + 16;
  for (int i = 0; i < ir->num_switch_tables; i++)
    max_edges += ir->switch_tables[i].num_entries + 2;

  int *edge_buf = tcc_malloc((size_t)max_edges * sizeof(int));
  int *b_succ_off = tcc_malloc((size_t)nb * sizeof(int));
  int *b_succ_cnt = tcc_mallocz((size_t)nb * sizeof(int));
  uint8_t *has_anchor = tcc_mallocz((size_t)nb);
  uint8_t *is_sink_blk = tcc_mallocz((size_t)nb);
  int *sink_instr = tcc_malloc((size_t)nb * sizeof(int));
  int edge_used = 0;

  for (int b = 0; b < nb; b++) {
    sink_instr[b] = -1;
    b_succ_off[b] = edge_used;
    int start = cfg->blocks[b].start_idx;
    int end = cfg->blocks[b].end_idx;
    int first_non_nop = -1;
    int terminated = 0;

    for (int i = start; i < end; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP)
        continue;
      if (first_non_nop < 0)
        first_non_nop = i;

      if (dpi_op_is_anchor(ir, q))
        has_anchor[b] = 1;

      if (q->op == TCCIR_OP_JUMP) {
        int t = (int)tcc_ir_op_dest_u_imm32(ir, q);
        if (t == i && i == first_non_nop && !has_anchor[b]) {
          is_sink_blk[b] = 1;
          sink_instr[b] = i;
        }
        int tb = (t >= 0 && t < cfg->num_instrs) ? cfg->instr_to_block[t] : -1;
        if (tb < 0)
          has_anchor[b] = 1;
        else
          dpi_add_succ(edge_buf + b_succ_off[b], &b_succ_cnt[b], max_edges - b_succ_off[b], tb);
        terminated = 1;
        break;
      }
      if (q->op == TCCIR_OP_JUMPIF) {
        int t = (int)tcc_ir_op_dest_u_imm32(ir, q);
        int tb = (t >= 0 && t < cfg->num_instrs) ? cfg->instr_to_block[t] : -1;
        if (tb < 0)
          has_anchor[b] = 1;
        else
          dpi_add_succ(edge_buf + b_succ_off[b], &b_succ_cnt[b], max_edges - b_succ_off[b], tb);
        continue;
      }
      if (q->op == TCCIR_OP_SWITCH_TABLE) {
        int tid = (int)tcc_ir_op_src2_imm(ir, q);
        if (tid >= 0 && tid < ir->num_switch_tables) {
          TCCIRSwitchTable *tbl = &ir->switch_tables[tid];
          for (int k = 0; k < tbl->num_entries; k++) {
            int t = tbl->targets[k];
            int tb = (t >= 0 && t < cfg->num_instrs) ? cfg->instr_to_block[t] : -1;
            if (tb < 0) has_anchor[b] = 1;
            else dpi_add_succ(edge_buf + b_succ_off[b], &b_succ_cnt[b], max_edges - b_succ_off[b], tb);
          }
          int dt = tbl->default_target;
          int dtb = (dt >= 0 && dt < cfg->num_instrs) ? cfg->instr_to_block[dt] : -1;
          if (dtb < 0) has_anchor[b] = 1;
          else dpi_add_succ(edge_buf + b_succ_off[b], &b_succ_cnt[b], max_edges - b_succ_off[b], dtb);
        } else {
          has_anchor[b] = 1;
        }
        terminated = 1;
        break;
      }
      if (q->op == TCCIR_OP_RETURNVALUE || q->op == TCCIR_OP_RETURNVOID ||
          q->op == TCCIR_OP_TRAP || tcc_ir_cfg_instr_ends_flow(ir, q)) {
        has_anchor[b] = 1;
        terminated = 1;
        break;
      }
    }

    if (!terminated) {
      /* Linear fallthrough to the next non-NOP block! */
      int next_i = end;
      while (next_i < cfg->num_instrs) {
        int nb_idx = cfg->instr_to_block[next_i];
        if (nb_idx >= 0 && nb_idx != b) {
          dpi_add_succ(edge_buf + b_succ_off[b], &b_succ_cnt[b], max_edges - b_succ_off[b], nb_idx);
          break;
        }
        next_i++;
      }
      if (next_i >= cfg->num_instrs)
        has_anchor[b] = 1;
    }
    edge_used += b_succ_cnt[b];
  }

  /* Forward reachability from entry block 0. */
  uint8_t *reach = tcc_mallocz((size_t)nb);
  int *wl = tcc_malloc((size_t)nb * sizeof(int));
  int head = 0, tail = 0;
  reach[0] = 1;
  wl[tail++] = 0;
  while (head < tail) {
    int b = wl[head++];
    for (int k = 0; k < b_succ_cnt[b]; k++) {
      int sb = edge_buf[b_succ_off[b] + k];
      if (!reach[sb]) {
        reach[sb] = 1;
        wl[tail++] = sb;
      }
    }
  }

  /* Backward fixpoint: blocks that can reach an anchor. */
  uint8_t *can_reach = tcc_mallocz((size_t)nb);
  for (int b = 0; b < nb; b++)
    if (has_anchor[b])
      can_reach[b] = 1;
  for (int changed = 1; changed;) {
    changed = 0;
    for (int b = nb - 1; b >= 0; b--) {
      if (can_reach[b])
        continue;
      for (int k = 0; k < b_succ_cnt[b]; k++) {
        if (can_reach[edge_buf[b_succ_off[b] + k]]) {
          can_reach[b] = 1;
          changed = 1;
          break;
        }
      }
    }
  }

  uint8_t *dead_blk = tcc_mallocz((size_t)nb);
  int any_dead_work = 0;
  for (int b = 0; b < nb; b++) {
    if (reach[b] && !can_reach[b] && !is_sink_blk[b]) {
      dead_blk[b] = 1;
      if (ctx->ssa && ctx->ssa->block_phis && ctx->ssa->block_phis[b])
        any_dead_work = 1;
      for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx && !any_dead_work; i++)
        if (ir->compact_instructions[i].op != TCCIR_OP_NOP)
          any_dead_work = 1;
    }
  }

  int changes = 0;
  if (!any_dead_work)
    goto cleanup;

  /* Resolve a self-jump sink instruction for every dead block. */
  int *blk_sink = tcc_malloc((size_t)nb * sizeof(int));
  uint8_t *vis = tcc_malloc((size_t)nb);
  int abort_pass = 0;
  for (int b = 0; b < nb; b++) {
    blk_sink[b] = -1;
    if (!dead_blk[b])
      continue;
    memset(vis, 0, (size_t)nb);
    int sp = 0;
    vis[b] = 1;
    wl[sp++] = b;
    while (sp > 0) {
      int cur = wl[--sp];
      if (is_sink_blk[cur]) {
        blk_sink[b] = sink_instr[cur];
        break;
      }
      for (int k = 0; k < b_succ_cnt[cur]; k++) {
        int sb = edge_buf[b_succ_off[cur] + k];
        if ((dead_blk[sb] || is_sink_blk[sb]) && !vis[sb]) {
          vis[sb] = 1;
          wl[sp++] = sb;
        }
      }
    }
    if (blk_sink[b] < 0) {
      abort_pass = 1;
      break;
    }
  }
  tcc_free(vis);
  if (abort_pass) {
    tcc_free(blk_sink);
    goto cleanup;
  }

  /* 1. Redirect explicit branch targets from kept blocks directly to the sink. */
  for (int b = 0; b < nb; b++) {
    if (!reach[b] || dead_blk[b] || is_sink_blk[b])
      continue;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF) {
        int t = (int)tcc_ir_op_dest_u_imm32(ir, q);
        int tb = (t >= 0 && t < cfg->num_instrs) ? cfg->instr_to_block[t] : -1;
        if (tb >= 0 && dead_blk[tb]) {
          tcc_ir_set_dest_imm32(ir, i, blk_sink[tb], IROP_BTYPE_INT32);
          ir->compact_instructions[blk_sink[tb]].is_jump_target = 1;
          changes++;
        }
      } else if (q->op == TCCIR_OP_SWITCH_TABLE) {
        int tid = (int)tcc_ir_op_src2_imm(ir, q);
        if (tid >= 0 && tid < ir->num_switch_tables) {
          TCCIRSwitchTable *tbl = &ir->switch_tables[tid];
          for (int k = 0; k < tbl->num_entries; k++) {
            int t = tbl->targets[k];
            int tb = (t >= 0 && t < cfg->num_instrs) ? cfg->instr_to_block[t] : -1;
            if (tb >= 0 && dead_blk[tb]) {
              tbl->targets[k] = blk_sink[tb];
              ir->compact_instructions[blk_sink[tb]].is_jump_target = 1;
              changes++;
            }
          }
          int dt = tbl->default_target;
          int dtb = (dt >= 0 && dt < cfg->num_instrs) ? cfg->instr_to_block[dt] : -1;
          if (dtb >= 0 && dead_blk[dtb]) {
            tbl->default_target = blk_sink[dtb];
            ir->compact_instructions[blk_sink[dtb]].is_jump_target = 1;
            changes++;
          }
        }
      }
    }
  }

  /* 2. NOP all instructions in dead blocks, tracking removed LEAs to refresh addrtaken. */
  int any_lea_removed = 0;
  for (int b = 0; b < nb; b++) {
    if (!dead_blk[b])
      continue;
    dpi_free_block_phis(ctx->ssa, b);
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP)
        continue;
      if (q->op == TCCIR_OP_LEA)
        any_lea_removed = 1;
      ssa_opt_nop_instr(ctx, i);
      changes++;
    }
  }
  for (int b = 0; b < nb; b++)
    if (is_sink_blk[b])
      dpi_free_block_phis(ctx->ssa, b);

  /* 3. Ensure linear fallthrough into a NOPed dead region (from instruction 0
   *    or from a kept block that falls through) still lands on its sink even
   *    when TCC_SHUFFLE_BLOCKS placed another block between them. */
  if (dead_blk[0] && cfg->blocks[0].end_idx > cfg->blocks[0].start_idx) {
    int p = 0;
    while (p < n && ir->compact_instructions[p].op == TCCIR_OP_NOP)
      p++;
    if (p != blk_sink[0]) {
      int jidx = cfg->blocks[0].end_idx - 1;
      ir->compact_instructions[jidx].op = TCCIR_OP_JUMP;
      tcc_ir_set_dest_imm32(ir, jidx, blk_sink[0], IROP_BTYPE_INT32);
      tcc_ir_set_src1_none(ir, jidx);
      tcc_ir_set_src2_none(ir, jidx);
      ir->compact_instructions[blk_sink[0]].is_jump_target = 1;
    }
  }
  for (int b = 0; b < nb; b++) {
    if (!reach[b] || dead_blk[b] || is_sink_blk[b])
      continue;
    int ft = cfg->blocks[b].end_idx;
    if (ft < 0 || ft >= cfg->num_instrs)
      continue;
    int ft_blk = cfg->instr_to_block[ft];
    if (ft_blk < 0 || !dead_blk[ft_blk] || cfg->blocks[ft_blk].end_idx <= ft)
      continue;
    /* Check if `b` can actually fall through. */
    int can_ft = 1;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_SWITCH_TABLE ||
          q->op == TCCIR_OP_RETURNVALUE || q->op == TCCIR_OP_RETURNVOID ||
          q->op == TCCIR_OP_TRAP || tcc_ir_cfg_instr_ends_flow(ir, q)) {
        can_ft = 0;
        break;
      }
    }
    if (!can_ft)
      continue;
    int p = ft;
    while (p < n && ir->compact_instructions[p].op == TCCIR_OP_NOP)
      p++;
    if (p != blk_sink[ft_blk]) {
      ir->compact_instructions[ft].op = TCCIR_OP_JUMP;
      tcc_ir_set_dest_imm32(ir, ft, blk_sink[ft_blk], IROP_BTYPE_INT32);
      tcc_ir_set_src1_none(ir, ft);
      tcc_ir_set_src2_none(ir, ft);
      ir->compact_instructions[blk_sink[ft_blk]].is_jump_target = 1;
    }
  }

  /* Refresh addrtaken flags if any LEA was eliminated. */
  if (any_lea_removed) {
    int nv = ir->next_local_variable;
    int np = ir->next_parameter;
    uint8_t *v_at = nv > 0 ? tcc_mallocz((size_t)nv) : NULL;
    uint8_t *p_at = np > 0 ? tcc_mallocz((size_t)np) : NULL;
    for (int i = 0; i < n; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP)
        continue;
      IROperand sops[3];
      int nops = dce_collect_src_ops(ir, q, sops);
      for (int k = 0; k < nops; k++) {
        int32_t vr = irop_get_vreg(sops[k]);
        if (vr < 0)
          continue;
        if (q->op == TCCIR_OP_LEA || (irop_is_local(sops[k]) && !sops[k].is_lval)) {
          int vt = TCCIR_DECODE_VREG_TYPE(vr);
          int vp = TCCIR_DECODE_VREG_POSITION(vr);
          if (vt == TCCIR_VREG_TYPE_VAR && vp < nv) v_at[vp] = 1;
          else if (vt == TCCIR_VREG_TYPE_PARAM && vp < np) p_at[vp] = 1;
        }
      }
    }
    for (int v = 0; v < nv; v++) {
      int32_t vr = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_VAR, v);
      if (v_at && !v_at[v] && tcc_ir_vreg_is_valid(ir, vr)) {
        IRLiveInterval *iv = tcc_ir_get_live_interval(ir, vr);
        if (iv && !iv->nested_home)
          iv->addrtaken = 0;
      }
    }
    for (int p = 0; p < np; p++) {
      int32_t vr = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_PARAM, p);
      if (p_at && !p_at[p] && tcc_ir_vreg_is_valid(ir, vr)) {
        IRLiveInterval *iv = tcc_ir_get_live_interval(ir, vr);
        if (iv && !iv->nested_home)
          iv->addrtaken = 0;
      }
    }
    tcc_free(v_at);
    tcc_free(p_at);
  }

  tcc_ir_ssa_opt_rebuild(ctx);
  tcc_free(blk_sink);

cleanup:
  tcc_free(dead_blk);
  tcc_free(can_reach);
  tcc_free(wl);
  tcc_free(reach);
  tcc_free(sink_instr);
  tcc_free(is_sink_blk);
  tcc_free(has_anchor);
  tcc_free(b_succ_cnt);
  tcc_free(b_succ_off);
  tcc_free(edge_buf);
  return changes;
}
