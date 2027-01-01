/*
 *  TCC IR - CFG editing while the function is in SSA form
 *
 *  Copyright (c) 2025-2026 Mateusz Stadnik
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

/* Edits add or copy blocks strictly at the end of ir->compact_instructions so
 * existing instruction indices and use-def chains stay valid until commit.
 * ssa_edit_commit rebuilds the CFG with tcc_ir_cfg_build_keep so every block
 * keeps its number even when nothing jumps to it any more (its phis live on).
 *
 * Functions with a computed goto (IJUMP) or asm goto must not call begin. */

#define USING_GLOBALS
#include "ir.h"
#include "memory/unique_ptr.h"
#include "ssa_opt.h"
#include "opt_utils.h"
#include "opt_loop_utils.h"

typedef struct IRSSAEditFixup {
  int instr_idx;   /* JUMP or JUMPIF index */
  int target_blk;  /* target block number, or -1 for function exit (new end) */
} IRSSAEditFixup;

typedef struct IRSSAEditSwitchFixup {
  int table_id;
  int entry_idx;   /* -1 for default_target, else index into targets[] */
  int target_blk;  /* target block number, or -1 for function exit (new end) */
} IRSSAEditSwitchFixup;

struct IRSSAEdit {
  int orig_nb;
  int orig_end;       /* ir->next_instruction_index at ssa_edit_begin */
  int cur_nb;
  int cap_nb;
  int cur_blk;
  int *block_start;
  int *block_end;
  int *block_after;
  IRPhiNode **block_phis;
  IRSSAEditFixup *fixups;
  int n_fixups;
  int cap_fixups;
  IRSSAEditSwitchFixup *sw_fixups;
  int n_sw_fixups;
  int cap_sw_fixups;
};

static int edit_is_hard_terminator(TCCIRState *ir, IRQuadCompact *q)
{
  return q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_RETURNVALUE ||
         q->op == TCCIR_OP_RETURNVOID || q->op == TCCIR_OP_IJUMP ||
         q->op == TCCIR_OP_SWITCH_TABLE ||
         tcc_ir_cfg_instr_ends_flow(ir, q) ||
         ir_op_has(q->op, IROP_A_NO_FALLTHROUGH);
}

static void edit_ensure_block_cap(IRSSAEdit *e, int need)
{
  if (need <= e->cap_nb)
    return;
  int old_cap = e->cap_nb;
  int new_cap = old_cap < 8 ? 16 : old_cap;
  while (new_cap < need)
    new_cap *= 2;
  e->block_start = tcc_realloc(e->block_start, sizeof(int) * new_cap);
  e->block_end   = tcc_realloc(e->block_end,   sizeof(int) * new_cap);
  e->block_after = tcc_realloc(e->block_after, sizeof(int) * new_cap);
  e->block_phis  = tcc_realloc(e->block_phis,  sizeof(IRPhiNode *) * new_cap);
  for (int i = old_cap; i < new_cap; i++) {
    e->block_start[i] = 0;
    e->block_end[i]   = 0;
    e->block_after[i] = -1;
    e->block_phis[i]  = NULL;
  }
  e->cap_nb = new_cap;
}

static void edit_set_fixup(IRSSAEdit *e, int instr_idx, int target_blk)
{
  for (int i = 0; i < e->n_fixups; i++) {
    if (e->fixups[i].instr_idx == instr_idx) {
      e->fixups[i].target_blk = target_blk;
      return;
    }
  }
  if (e->n_fixups >= e->cap_fixups) {
    e->cap_fixups = e->cap_fixups < 8 ? 16 : e->cap_fixups * 2;
    e->fixups = tcc_realloc(e->fixups, sizeof(IRSSAEditFixup) * e->cap_fixups);
  }
  e->fixups[e->n_fixups].instr_idx = instr_idx;
  e->fixups[e->n_fixups].target_blk = target_blk;
  e->n_fixups++;
}

static void edit_set_sw_fixup(IRSSAEdit *e, int table_id, int entry_idx, int target_blk)
{
  for (int i = 0; i < e->n_sw_fixups; i++) {
    if (e->sw_fixups[i].table_id == table_id && e->sw_fixups[i].entry_idx == entry_idx) {
      e->sw_fixups[i].target_blk = target_blk;
      return;
    }
  }
  if (e->n_sw_fixups >= e->cap_sw_fixups) {
    e->cap_sw_fixups = e->cap_sw_fixups < 8 ? 16 : e->cap_sw_fixups * 2;
    e->sw_fixups = tcc_realloc(e->sw_fixups, sizeof(IRSSAEditSwitchFixup) * e->cap_sw_fixups);
  }
  e->sw_fixups[e->n_sw_fixups].table_id = table_id;
  e->sw_fixups[e->n_sw_fixups].entry_idx = entry_idx;
  e->sw_fixups[e->n_sw_fixups].target_blk = target_blk;
  e->n_sw_fixups++;
}

static int edit_find_fixup(const IRSSAEdit *e, int instr_idx)
{
  for (int i = 0; i < e->n_fixups; i++)
    if (e->fixups[i].instr_idx == instr_idx)
      return i;
  return -1;
}

static int edit_target_to_block(IRSSAOptCtx *ctx, int target)
{
  IRSSAEdit *e = ctx->edit;
  if (target < 0 || target >= ctx->ir->next_instruction_index)
    return -1;
  if (target < e->orig_end && ctx->cfg && target < ctx->cfg->num_instrs)
    return ctx->cfg->instr_to_block[target];
  for (int b = 0; b < e->cur_nb; b++) {
    if (target >= e->block_start[b] && target < e->block_end[b])
      return b;
  }
  return -1;
}

static int edit_jump_target_block(IRSSAOptCtx *ctx, int instr_idx)
{
  IRSSAEdit *e = ctx->edit;
  int fx = edit_find_fixup(e, instr_idx);
  if (fx >= 0)
    return e->fixups[fx].target_blk;
  IRQuadCompact *q = &ctx->ir->compact_instructions[instr_idx];
  int tgt = (int)tcc_ir_op_dest_imm(ctx->ir, q);
  if (tgt == e->orig_end)
    return -1;
  return edit_target_to_block(ctx, tgt);
}

static int edit_append_raw(TCCIRState *ir, TccIrOp op, IROperand dest, IROperand src1, IROperand src2)
{
  int idx = ir->next_instruction_index;
  if (idx + 1 >= ir->compact_instructions_size) {
    int new_size = ir->compact_instructions_size ? (ir->compact_instructions_size << 1) : 64;
    ir->compact_instructions = (IRQuadCompact *)tcc_hot_realloc(
        ir->compact_instructions, new_size * sizeof(IRQuadCompact));
    ir->compact_instructions_size = new_size;
  }
  tcc_ir_pool_ensure(ir, 4);
  int base = ir->iroperand_pool_count;
  if (irop_config[op].has_dest)
    tcc_ir_pool_add(ir, dest);
  if (irop_config[op].has_src1)
    tcc_ir_pool_add(ir, src1);
  if (irop_config[op].has_src2)
    tcc_ir_pool_add(ir, src2);
  IRQuadCompact *q = &ir->compact_instructions[idx];
  memset(q, 0, sizeof(*q));
  q->op = op;
  q->orig_index = tcc_ir_fresh_orig_index(ir);
  q->operand_base = base;
  ir->next_instruction_index = idx + 1;
  return idx;
}

static int edit_append_slot3(TCCIRState *ir, TccIrOp op, IROperand dest,
                             IROperand src1, IROperand src2, IROperand slot3)
{
  int idx = ir->next_instruction_index;
  if (idx + 1 >= ir->compact_instructions_size) {
    int new_size = ir->compact_instructions_size ? (ir->compact_instructions_size << 1) : 64;
    ir->compact_instructions = (IRQuadCompact *)tcc_hot_realloc(
        ir->compact_instructions, new_size * sizeof(IRQuadCompact));
    ir->compact_instructions_size = new_size;
  }
  tcc_ir_pool_ensure(ir, 4);
  int base = ir->iroperand_pool_count;
  if (irop_config[op].has_dest)
    tcc_ir_pool_add(ir, dest);
  if (irop_config[op].has_src1)
    tcc_ir_pool_add(ir, src1);
  if (irop_config[op].has_src2)
    tcc_ir_pool_add(ir, src2);
  tcc_ir_pool_add(ir, slot3);
  IRQuadCompact *q = &ir->compact_instructions[idx];
  memset(q, 0, sizeof(*q));
  q->op = op;
  q->orig_index = tcc_ir_fresh_orig_index(ir);
  q->operand_base = base;
  ir->next_instruction_index = idx + 1;
  return idx;
}

static void edit_record_def_use(IRSSAOptCtx *ctx, int idx)
{
  TCCIRState *ir = ctx->ir;
  IRQuadCompact *q = &ir->compact_instructions[idx];
  ssa_opt_scan_instr_uses(ctx, idx, q);
  if (ssa_opt_is_def_quad(ir, q)) {
    int32_t dvr = tcc_ir_op_dest_vreg(ir, q);
    if (dvr >= 0 && TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP) {
      int pos = TCCIR_DECODE_VREG_POSITION(dvr);
      if (pos + 1 > ctx->vinfo_cap)
        ssa_opt_vinfo_grow(ctx, pos + 1);
      int next_pos = TCCIR_DECODE_VREG_TYPE(ctx->ssa->next_ssa_vreg) == TCCIR_VREG_TYPE_TEMP
                         ? TCCIR_DECODE_VREG_POSITION(ctx->ssa->next_ssa_vreg)
                         : ctx->ssa->next_ssa_vreg;
      if (pos + 1 > next_pos)
        ctx->ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, pos + 1);
      IRSSAVregInfo *vi = &ctx->vinfo[pos];
      vi->def_instr = idx;
      vi->def_count++;
    }
  }
}

static void edit_phi_append_operand(IRSSAOptCtx *ctx, IRPhiNode *phi, int blk, int pred, int32_t vreg)
{
  if (phi->num_operands >= phi->cap_operands) {
    phi->cap_operands = phi->cap_operands < 4 ? 4 : phi->cap_operands * 2;
    phi->operands = tcc_realloc(phi->operands, sizeof(IRPhiOperand) * phi->cap_operands);
  }
  int slot = phi->num_operands++;
  phi->operands[slot].vreg = vreg;
  phi->operands[slot].pred_block = pred;
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vreg);
  if (vi)
    ssa_opt_add_use_phi(vi, blk, slot);
}

static void edit_single_phi_drop_pred(IRSSAOptCtx *ctx, IRPhiNode *phi, int blk, int pred)
{
  for (int k = phi->num_operands - 1; k >= 0; k--) {
    if (phi->operands[k].pred_block == pred) {
      int32_t ov = phi->operands[k].vreg;
      IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, ov);
      if (vi) {
        for (int u = 0; u < vi->use_count; u++) {
          if (vi->uses[u].kind == SSA_USE_PHI &&
              vi->uses[u].idx == blk && vi->uses[u].slot == k) {
            vi->uses[u] = vi->uses[--vi->use_count];
            break;
          }
        }
      }
      int last = --phi->num_operands;
      if (k < last) {
        phi->operands[k] = phi->operands[last];
        IRSSAVregInfo *lvi = ssa_opt_vinfo(ctx, phi->operands[k].vreg);
        if (lvi) {
          for (int u = 0; u < lvi->use_count; u++) {
            if (lvi->uses[u].kind == SSA_USE_PHI &&
                lvi->uses[u].idx == blk && lvi->uses[u].slot == last) {
              lvi->uses[u].slot = k;
              break;
            }
          }
        }
      }
    }
  }
}

static void edit_phi_drop_pred(IRSSAOptCtx *ctx, int blk, int pred)
{
  IRSSAEdit *e = ctx->edit;
  if (blk < 0 || blk >= e->cur_nb)
    return;
  for (IRPhiNode *phi = e->block_phis[blk]; phi; phi = phi->next)
    edit_single_phi_drop_pred(ctx, phi, blk, pred);
}

static void edit_phi_rename_pred(IRSSAEdit *e, int blk, int old_pred, int new_pred)
{
  if (blk < 0 || blk >= e->cur_nb)
    return;
  for (IRPhiNode *phi = e->block_phis[blk]; phi; phi = phi->next) {
    for (int k = 0; k < phi->num_operands; k++) {
      if (phi->operands[k].pred_block == old_pred)
        phi->operands[k].pred_block = new_pred;
    }
  }
}

static int32_t edit_map_vreg(int32_t vreg, const int32_t *map, int map_n)
{
  if (!map || vreg < 0 || TCCIR_DECODE_VREG_TYPE(vreg) != TCCIR_VREG_TYPE_TEMP)
    return vreg;
  int pos = TCCIR_DECODE_VREG_POSITION(vreg);
  if (pos >= 0 && pos < map_n && map[pos] >= 0)
    return map[pos];
  return vreg;
}

static IROperand edit_map_operand(IROperand op, const int32_t *map, int map_n)
{
  int32_t vr = irop_get_vreg(op);
  int32_t nvr = edit_map_vreg(vr, map, map_n);
  if (nvr != vr)
    irop_set_vreg(&op, nvr);
  return op;
}

static int32_t edit_alloc_temp(IRSSAOptCtx *ctx, int32_t like_vreg)
{
  TCCIRState *ir = ctx->ir;
  int pos = TCCIR_DECODE_VREG_TYPE(ctx->ssa->next_ssa_vreg) == TCCIR_VREG_TYPE_TEMP
                ? TCCIR_DECODE_VREG_POSITION(ctx->ssa->next_ssa_vreg)
                : ctx->ssa->next_ssa_vreg;
  if (ir->next_temporary_variable > pos)
    pos = ir->next_temporary_variable;
  ir->next_temporary_variable = pos;
  int32_t nvr;
  if (ir->temporary_variables_live_intervals) {
    nvr = tcc_ir_vreg_alloc_temp(ir);
  } else {
    nvr = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, pos);
    ir->next_temporary_variable = pos + 1;
  }
  ctx->ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
  ssa_opt_vinfo_grow(ctx, ir->next_temporary_variable);
  if (like_vreg >= 0 && tcc_ir_vreg_is_valid(ir, like_vreg)) {
    IRLiveInterval *sli = tcc_ir_vreg_live_interval(ir, like_vreg);
    if (sli) {
      if (sli->is_llong)
        tcc_ir_vreg_type_set_64bit(ir, nvr);
      if (sli->is_float || sli->is_double)
        tcc_ir_vreg_type_set_fp(ir, nvr, sli->is_float, sli->is_double);
      if (sli->is_complex)
        tcc_ir_vreg_type_set_complex(ir, nvr);
    }
  }
  return nvr;
}

static void edit_add_phi_edge_copy(IRSSAOptCtx *ctx, int succ_blk, int new_pred,
                                   int orig_pred, const int32_t *map, int map_n)
{
  IRSSAEdit *e = ctx->edit;
  if (succ_blk < 0 || succ_blk >= e->cur_nb)
    return;
  for (IRPhiNode *phi = e->block_phis[succ_blk]; phi; phi = phi->next) {
    int32_t vreg = -1;
    for (int k = 0; k < phi->num_operands; k++) {
      if (phi->operands[k].pred_block == orig_pred) {
        vreg = phi->operands[k].vreg;
        break;
      }
    }
    if (vreg < 0)
      continue;
    vreg = edit_map_vreg(vreg, map, map_n);
    edit_phi_append_operand(ctx, phi, succ_blk, new_pred, vreg);
  }
}

static int edit_last_non_nop(TCCIRState *ir, const IRSSAEdit *e, int b)
{
  for (int i = e->block_end[b] - 1; i >= e->block_start[b]; i--) {
    if (ir->compact_instructions[i].op != TCCIR_OP_NOP)
      return i;
  }
  return -1;
}

static int edit_fallthrough_target(IRSSAOptCtx *ctx, int b)
{
  IRSSAEdit *e = ctx->edit;
  if (b < e->orig_nb)
    return (b + 1 < e->orig_nb) ? b + 1 : -1;
  if (b + 1 < e->cur_nb && e->block_start[b + 1] == e->block_end[b])
    return b + 1;
  return -1;
}

/* ============================================================================
 * Public API
 * ============================================================================ */

void ssa_edit_begin(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  IRSSAState *ssa = ctx->ssa;
  if (!ir || !cfg || !ssa || ctx->edit)
    return;

  IRSSAEdit *e = tcc_mallocz(sizeof(IRSSAEdit));
  e->orig_nb = cfg->num_blocks;
  e->orig_end = ir->next_instruction_index;
  e->cur_nb = e->orig_nb;
  e->cap_nb = e->orig_nb < 8 ? 16 : e->orig_nb * 2;
  e->cur_blk = -1;
  e->block_start = tcc_mallocz(sizeof(int) * e->cap_nb);
  e->block_end   = tcc_mallocz(sizeof(int) * e->cap_nb);
  e->block_after = tcc_malloc(sizeof(int) * e->cap_nb);
  e->block_phis  = tcc_mallocz(sizeof(IRPhiNode *) * e->cap_nb);
  for (int i = 0; i < e->cap_nb; i++)
    e->block_after[i] = -1;
  for (int b = 0; b < e->orig_nb; b++) {
    e->block_start[b] = cfg->blocks[b].start_idx;
    e->block_end[b]   = cfg->blocks[b].end_idx;
    e->block_phis[b]  = ssa->block_phis[b];
    if (ssa->block_after && b < ssa->block_after_len)
      e->block_after[b] = ssa->block_after[b];
  }
  ctx->edit = e;

  /* Record jumps/switches pointing to the old function exit so commit retargets
   * only those, never colliding with a newly appended block starting at orig_end. */
  for (int i = 0; i < e->orig_end; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF) {
      if ((int)tcc_ir_op_dest_imm(ir, q) == e->orig_end)
        edit_set_fixup(e, i, -1);
    }
  }
  for (int s = 0; s < ir->num_switch_tables; s++) {
    TCCIRSwitchTable *tbl = &ir->switch_tables[s];
    if (tbl->default_target == e->orig_end)
      edit_set_sw_fixup(e, s, -1, -1);
    for (int ti = 0; ti < tbl->num_entries; ti++)
      if (tbl->targets[ti] == e->orig_end)
        edit_set_sw_fixup(e, s, ti, -1);
  }

  /* Keep the old last block from falling through into appended blocks. */
  if (e->orig_end > 0 && e->orig_nb > 0) {
    int last_b = e->orig_nb - 1;
    int last_i = edit_last_non_nop(ir, e, last_b);
    if (last_i < 0) {
      int jidx = edit_append_raw(ir, TCCIR_OP_JUMP,
                                 irop_make_imm32(-1, e->orig_end + 1, IROP_BTYPE_INT32),
                                 IROP_NONE, IROP_NONE);
      e->block_end[last_b] = ir->next_instruction_index;
      edit_set_fixup(e, jidx, -1);
    } else {
      IRQuadCompact *lq = &ir->compact_instructions[last_i];
      if (!edit_is_hard_terminator(ir, lq)) {
        if (lq->op == TCCIR_OP_JUMPIF || lq->op == TCCIR_OP_INLINE_ASM) {
          /* Cannot append inside JUMPIF's block; put a stub block at exit. */
          ssa_edit_new_block(ctx, last_b);
          ssa_edit_jump(ctx, -1);
        } else {
          int jidx = edit_append_raw(ir, TCCIR_OP_JUMP,
                                     irop_make_imm32(-1, e->orig_end + 1, IROP_BTYPE_INT32),
                                     IROP_NONE, IROP_NONE);
          e->block_end[last_b] = ir->next_instruction_index;
          edit_set_fixup(e, jidx, -1);
        }
      }
    }
  }
}

static void edit_free_session(IRSSAOptCtx *ctx)
{
  IRSSAEdit *e = ctx->edit;
  if (!e)
    return;
  tcc_free(e->block_start);
  tcc_free(e->block_end);
  tcc_free(e->block_after);
  tcc_free(e->block_phis);
  tcc_free(e->fixups);
  tcc_free(e->sw_fixups);
  tcc_free(e);
  ctx->edit = NULL;
}

void ssa_edit_abort(IRSSAOptCtx *ctx)
{
  IRSSAEdit *e = ctx->edit;
  if (!e)
    return;
  TCCIRState *ir = ctx->ir;
  if (ir->next_instruction_index == e->orig_end + 1 && e->cur_nb == e->orig_nb) {
    ir->next_instruction_index = e->orig_end;
  } else {
    const int cur_end = ir->next_instruction_index;
    for (int i = 0; i < e->n_fixups; i++) {
      int idx = e->fixups[i].instr_idx;
      int tb = e->fixups[i].target_blk;
      int tgt = (tb < 0) ? cur_end : e->block_start[tb];
      tcc_ir_op_set_dest(ir, &ir->compact_instructions[idx],
                         irop_make_imm32(-1, tgt, IROP_BTYPE_INT32));
    }
  }
  edit_free_session(ctx);
}

int32_t ssa_edit_alloc_temp(IRSSAOptCtx *ctx, int32_t like_vreg)
{
  return edit_alloc_temp(ctx, like_vreg);
}

int ssa_edit_new_block(IRSSAOptCtx *ctx, int after)
{
  IRSSAEdit *e = ctx->edit;
  int b = e->cur_nb++;
  edit_ensure_block_cap(e, e->cur_nb);
  e->block_start[b] = ctx->ir->next_instruction_index;
  e->block_end[b]   = ctx->ir->next_instruction_index;
  e->block_after[b] = after;
  e->block_phis[b]  = NULL;
  e->cur_blk = b;
  return b;
}

int ssa_edit_append(IRSSAOptCtx *ctx, TccIrOp op, IROperand dest, IROperand src1, IROperand src2)
{
  IRSSAEdit *e = ctx->edit;
  int idx = edit_append_raw(ctx->ir, op, dest, src1, src2);
  e->block_end[e->cur_blk] = ctx->ir->next_instruction_index;
  edit_record_def_use(ctx, idx);
  return idx;
}

int ssa_edit_append_slot3(IRSSAOptCtx *ctx, TccIrOp op, IROperand dest,
                          IROperand src1, IROperand src2, IROperand slot3)
{
  IRSSAEdit *e = ctx->edit;
  int idx = edit_append_slot3(ctx->ir, op, dest, src1, src2, slot3);
  e->block_end[e->cur_blk] = ctx->ir->next_instruction_index;
  edit_record_def_use(ctx, idx);
  return idx;
}

void ssa_edit_add_phi_edge_copy(IRSSAOptCtx *ctx, int succ_blk, int new_pred,
                                int orig_pred, const int32_t *map, int map_n)
{
  edit_add_phi_edge_copy(ctx, succ_blk, new_pred, orig_pred, map, map_n);
}

void ssa_edit_drop_phi_pred(IRSSAOptCtx *ctx, int blk, int pred)
{
  edit_phi_drop_pred(ctx, blk, pred);
}

void ssa_edit_clear_block(IRSSAOptCtx *ctx, int b)
{
  IRSSAEdit *e = ctx->edit;
  TCCIRState *ir = ctx->ir;
  if (!e || b < 0 || b >= e->cur_nb)
    return;

  IRPhiNode *phi = e->block_phis[b];
  while (phi) {
    IRPhiNode *nx = phi->next;
    for (int k = 0; k < phi->num_operands; k++) {
      IRSSAVregInfo *uvi = ssa_opt_vinfo(ctx, phi->operands[k].vreg);
      if (uvi) {
        for (int u = 0; u < uvi->use_count; u++) {
          if (uvi->uses[u].kind == SSA_USE_PHI &&
              uvi->uses[u].idx == b && uvi->uses[u].slot == k) {
            uvi->uses[u] = uvi->uses[--uvi->use_count];
            break;
          }
        }
      }
    }
    IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, phi->dest_vreg);
    if (dvi && dvi->def_phi_block == b)
      dvi->def_phi_block = -1;
    tcc_free(phi->operands);
    tcc_free(phi);
    phi = nx;
  }
  e->block_phis[b] = NULL;

  int bs = e->block_start[b], be = e->block_end[b];
  for (int i = bs; i < be; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op != TCCIR_OP_NOP && ssa_opt_is_def_quad(ir, q)) {
      IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, tcc_ir_op_dest_vreg(ir, q));
      if (dvi && dvi->def_instr == i) {
        dvi->def_instr = -1;
        if (dvi->def_count > 0)
          dvi->def_count--;
      }
    }
    if (q->op == TCCIR_OP_SWITCH_TABLE) {
      int tid = (int)tcc_ir_op_src2_imm(ir, q);
      for (int s = e->n_sw_fixups - 1; s >= 0; s--) {
        if (e->sw_fixups[s].table_id == tid)
          e->sw_fixups[s] = e->sw_fixups[--e->n_sw_fixups];
      }
    }
    for (int f = e->n_fixups - 1; f >= 0; f--) {
      if (e->fixups[f].instr_idx == i)
        e->fixups[f] = e->fixups[--e->n_fixups];
    }
    ssa_opt_nop_instr(ctx, i);
  }

  if (be > bs) {
    int last = be - 1;
    IRQuadCompact *q = &ir->compact_instructions[last];
    q->op = TCCIR_OP_JUMP;
    q->orig_index = tcc_ir_fresh_orig_index(ir);
    q->operand_base = tcc_ir_pool_add(ir, irop_make_imm32(-1, 0, IROP_BTYPE_INT32));
    edit_set_fixup(e, last, b);
  }
}

int ssa_edit_jump(IRSSAOptCtx *ctx, int to)
{
  int idx = ssa_edit_append(ctx, TCCIR_OP_JUMP,
                            irop_make_imm32(-1, 0, IROP_BTYPE_INT32),
                            IROP_NONE, IROP_NONE);
  edit_set_fixup(ctx->edit, idx, to);
  return idx;
}

int ssa_edit_jumpif(IRSSAOptCtx *ctx, int cond, int to)
{
  int idx = ssa_edit_append(ctx, TCCIR_OP_JUMPIF,
                            irop_make_imm32(-1, 0, IROP_BTYPE_INT32),
                            irop_make_imm32(-1, cond, IROP_BTYPE_INT32),
                            IROP_NONE);
  edit_set_fixup(ctx->edit, idx, to);
  return idx;
}

void ssa_edit_set_block_after(IRSSAOptCtx *ctx, int blk, int after)
{
  IRSSAEdit *e = ctx->edit;
  if (e && blk >= 0 && blk < e->cur_nb)
    e->block_after[blk] = after;
}

int ssa_edit_block_range(const IRSSAOptCtx *ctx, int blk, int *out_start, int *out_end)
{
  const IRSSAEdit *e = ctx ? ctx->edit : NULL;
  if (!e || blk < 0 || blk >= e->cur_nb)
    return 0;
  *out_start = e->block_start[blk];
  *out_end = e->block_end[blk];
  return 1;
}

static int edit_dup_switch_table(TCCIRState *ir, int old_id)
{
  if (old_id < 0 || old_id >= ir->num_switch_tables)
    return old_id;
  if (ir->num_switch_tables >= ir->switch_tables_capacity) {
    int ncap = ir->switch_tables_capacity ? ir->switch_tables_capacity * 2 : 8;
    ir->switch_tables = tcc_realloc(ir->switch_tables, sizeof(TCCIRSwitchTable) * ncap);
    ir->switch_tables_capacity = ncap;
  }
  TCCIRSwitchTable *src = &ir->switch_tables[old_id];
  int nid = ir->num_switch_tables++;
  TCCIRSwitchTable *dst = &ir->switch_tables[nid];
  *dst = *src;
  if (src->num_entries > 0 && src->targets) {
    dst->targets = tcc_malloc(sizeof(*dst->targets) * src->num_entries);
    memcpy(dst->targets, src->targets, sizeof(*dst->targets) * src->num_entries);
  }
  return nid;
}

int ssa_edit_copy_block_body(IRSSAOptCtx *ctx, int nb,
                             const int *blocks, int nblocks,
                             int32_t *map, int map_n)
{
  TCCIRState *ir = ctx->ir;
  IRSSAEdit *e = ctx->edit;
  e->cur_blk = nb;
  int terminated = 0;

  for (int ci = 0; ci < nblocks && !terminated; ci++) {
    int b = blocks[ci];
    int is_last_blk = (ci == nblocks - 1);
    int b_start = e->block_start[b];
    int b_end   = e->block_end[b];

    for (int i = b_start; i < b_end; i++) {
      IRQuadCompact q = ir->compact_instructions[i];
      if (q.op == TCCIR_OP_NOP)
        continue;
      if (!is_last_blk && q.op == TCCIR_OP_JUMP)
        continue;
      const int has_slot3 = ir_op_has_slot3(q.op);
      IROperand dest  = irop_config[q.op].has_dest ? tcc_ir_op_get_dest(ir, &q) : IROP_NONE;
      IROperand src1  = irop_config[q.op].has_src1 ? tcc_ir_op_get_src1(ir, &q) : IROP_NONE;
      IROperand src2  = irop_config[q.op].has_src2 ? tcc_ir_op_get_src2(ir, &q) : IROP_NONE;
      IROperand slot3 = has_slot3 ? ir->iroperand_pool[q.operand_base + 3] : IROP_NONE;

      if (irop_config[q.op].has_src1)
        src1 = edit_map_operand(src1, map, map_n);
      if (irop_config[q.op].has_src2)
        src2 = edit_map_operand(src2, map, map_n);
      if (has_slot3 && tcc_ir_op_has_value_slot3(q.op))
        slot3 = edit_map_operand(slot3, map, map_n);

      if (q.op == TCCIR_OP_STORE || q.op == TCCIR_OP_STORE_INDEXED ||
          q.op == TCCIR_OP_STORE_POSTINC) {
        if (q.op != TCCIR_OP_STORE || dest.is_lval)
          dest = edit_map_operand(dest, map, map_n);
      }

      if (ssa_opt_is_def_quad(ir, &q)) {
        int32_t old_vr = irop_get_vreg(dest);
        if (old_vr >= 0 && TCCIR_DECODE_VREG_TYPE(old_vr) == TCCIR_VREG_TYPE_TEMP) {
          int pos = TCCIR_DECODE_VREG_POSITION(old_vr);
          if (map && pos >= 0 && pos < map_n && map[pos] == old_vr)
            continue;
          int32_t new_vr = edit_alloc_temp(ctx, old_vr);
          if (map && pos >= 0 && pos < map_n)
            map[pos] = new_vr;
          irop_set_vreg(&dest, new_vr);
        }
      }

      if (q.op == TCCIR_OP_JUMP || q.op == TCCIR_OP_JUMPIF) {
        int tgt_blk = edit_jump_target_block(ctx, i);
        int nidx = ssa_edit_append(ctx, q.op,
                                   irop_make_imm32(-1, 0, IROP_BTYPE_INT32),
                                   src1, src2);
        ir->compact_instructions[nidx].line_num = q.line_num;
        tcc_ir_copy_orig_annotations(ir, q.orig_index, ir->compact_instructions[nidx].orig_index);
        edit_set_fixup(e, nidx, tgt_blk);
        if (tgt_blk >= 0)
          edit_add_phi_edge_copy(ctx, tgt_blk, nb, b, map, map_n);
        if (q.op == TCCIR_OP_JUMPIF) {
          int ft_blk = edit_fallthrough_target(ctx, b);
          if (ft_blk >= 0) {
            int ft_nb = ssa_edit_new_block(ctx, nb);
            ssa_edit_jump(ctx, ft_blk);
            edit_add_phi_edge_copy(ctx, ft_blk, ft_nb, b, map, map_n);
          } else {
            ssa_edit_new_block(ctx, nb);
            ssa_edit_jump(ctx, -1);
          }
        }
        terminated = 1;
        break;
      }

      if (q.op == TCCIR_OP_SWITCH_TABLE) {
        int old_tid = (int)irop_get_imm32(src2);
        int new_tid = edit_dup_switch_table(ir, old_tid);
        src2 = irop_make_imm32(-1, new_tid, IROP_BTYPE_INT32);
        int nidx = ssa_edit_append(ctx, q.op, dest, src1, src2);
        ir->compact_instructions[nidx].line_num = q.line_num;
        tcc_ir_copy_orig_annotations(ir, q.orig_index, ir->compact_instructions[nidx].orig_index);
        if (new_tid >= 0 && new_tid < ir->num_switch_tables) {
          TCCIRSwitchTable *tbl = &ir->switch_tables[new_tid];
          uint8_t *seen = tcc_mallocz(e->cur_nb);
          for (int ti = 0; ti < tbl->num_entries; ti++) {
            int tb = edit_target_to_block(ctx, tbl->targets[ti]);
            if (tb >= 0 && tb < e->cur_nb && !seen[tb]) {
              seen[tb] = 1;
              edit_add_phi_edge_copy(ctx, tb, nb, b, map, map_n);
            }
          }
          if (tbl->default_target >= 0) {
            int db = edit_target_to_block(ctx, tbl->default_target);
            if (db >= 0 && db < e->cur_nb && !seen[db]) {
              seen[db] = 1;
              edit_add_phi_edge_copy(ctx, db, nb, b, map, map_n);
            }
          }
          tcc_free(seen);
        }
        terminated = 1;
        break;
      }

      int nidx;
      if (has_slot3) {
        nidx = ssa_edit_append_slot3(ctx, q.op, dest, src1, src2, slot3);
      } else {
        nidx = ssa_edit_append(ctx, q.op, dest, src1, src2);
      }
      ir->compact_instructions[nidx].line_num = q.line_num;
      tcc_ir_copy_orig_annotations(ir, q.orig_index, ir->compact_instructions[nidx].orig_index);
      if (edit_is_hard_terminator(ir, &ir->compact_instructions[nidx])) {
        terminated = 1;
        break;
      }
    }
  }

  return terminated;
}

int ssa_edit_copy_block_chain_into(IRSSAOptCtx *ctx, int nb,
                                   const int *blocks, int nblocks,
                                   int32_t *map, int map_n)
{
  int terminated = ssa_edit_copy_block_body(ctx, nb, blocks, nblocks, map, map_n);
  if (!terminated && nblocks > 0) {
    int last_b = blocks[nblocks - 1];
    int ft_blk = edit_fallthrough_target(ctx, last_b);
    ssa_edit_jump(ctx, ft_blk);
    if (ft_blk >= 0)
      edit_add_phi_edge_copy(ctx, ft_blk, nb, last_b, map, map_n);
  }
  return nb;
}

int ssa_edit_copy_block_chain(IRSSAOptCtx *ctx, const int *blocks, int nblocks,
                              int after, int32_t *map, int map_n)
{
  int nb = ssa_edit_new_block(ctx, after);
  return ssa_edit_copy_block_chain_into(ctx, nb, blocks, nblocks, map, map_n);
}

int ssa_edit_copy_block(IRSSAOptCtx *ctx, int b, int after, int32_t *map, int map_n)
{
  return ssa_edit_copy_block_chain(ctx, &b, 1, after, map, map_n);
}

/* Invert a freshly copied JUMPIF block `b` (whose fall-through stub is `b + 1`)
 * so `b`'s taken branch and `b + 1`'s jump swap targets and phi predecessors. */
int ssa_edit_invert_branch(IRSSAOptCtx *ctx, int b)
{
  TCCIRState *ir = ctx->ir;
  IRSSAEdit *e = ctx->edit;
  if (!e || b < 0 || b + 1 >= e->cur_nb)
    return 0;
  int jif_idx = edit_last_non_nop(ir, e, b);
  int jmp_idx = edit_last_non_nop(ir, e, b + 1);
  if (jif_idx < 0 || jmp_idx < 0)
    return 0;
  IRQuadCompact *jif_q = &ir->compact_instructions[jif_idx];
  IRQuadCompact *jmp_q = &ir->compact_instructions[jmp_idx];
  if (jif_q->op != TCCIR_OP_JUMPIF || jmp_q->op != TCCIR_OP_JUMP)
    return 0;
  int tgt_taken = edit_jump_target_block(ctx, jif_idx);
  int tgt_ft = edit_jump_target_block(ctx, jmp_idx);
  if (tgt_taken == tgt_ft)
    return 0;
  int cond = (int)tcc_ir_op_src1_imm(ir, jif_q);
  int inv = invert_condition(cond);
  if (inv < 0)
    return 0;
  tcc_ir_op_set_src1(ir, jif_q, irop_make_imm32(-1, inv, IROP_BTYPE_INT32));
  edit_set_fixup(e, jif_idx, tgt_ft);
  edit_set_fixup(e, jmp_idx, tgt_taken);
  if (tgt_taken >= 0)
    edit_phi_rename_pred(e, tgt_taken, b, b + 1);
  if (tgt_ft >= 0)
    edit_phi_rename_pred(e, tgt_ft, b + 1, b);
  return 1;
}

static int edit_can_normalize_fallthrough(IRSSAOptCtx *ctx, int from, int to, int *out_flag_idx);
static int edit_normalize_fallthrough(IRSSAOptCtx *ctx, int from, int to);

static int edit_can_redirect(IRSSAOptCtx *ctx, int from, int old_to, int *out_kind, int *out_idx)
{
  TCCIRState *ir = ctx->ir;
  IRSSAEdit *e = ctx->edit;
  if (from < 0 || from >= e->cur_nb)
    return 0;
  int last_i = edit_last_non_nop(ir, e, from);
  if (last_i < 0) {
    if (from < e->orig_nb && from + 1 == old_to) {
      int tail = e->block_end[from] - 1;
      if (tail >= e->block_start[from] && ir->compact_instructions[tail].op == TCCIR_OP_NOP) {
        *out_kind = 4;
        *out_idx = tail;
        return 1;
      }
    }
    return 0;
  }
  IRQuadCompact *lq = &ir->compact_instructions[last_i];
  if (lq->op == TCCIR_OP_JUMP) {
    if (edit_jump_target_block(ctx, last_i) == old_to) {
      *out_kind = 1;
      *out_idx = last_i;
      return 1;
    }
    return 0;
  }
  if (lq->op == TCCIR_OP_JUMPIF) {
    if (edit_jump_target_block(ctx, last_i) == old_to) {
      *out_kind = 2;
      *out_idx = last_i;
      return 1;
    }
    return 0; /* fall-through of JUMPIF cannot be redirected */
  }
  if (lq->op == TCCIR_OP_SWITCH_TABLE) {
    int tid = (int)tcc_ir_op_src2_imm(ir, lq);
    if (tid >= 0 && tid < ir->num_switch_tables) {
      TCCIRSwitchTable *tbl = &ir->switch_tables[tid];
      for (int ti = 0; ti < tbl->num_entries; ti++) {
        if (edit_target_to_block(ctx, tbl->targets[ti]) == old_to) {
          *out_kind = 3;
          *out_idx = last_i;
          return 1;
        }
      }
      if (tbl->default_target >= 0 && edit_target_to_block(ctx, tbl->default_target) == old_to) {
        *out_kind = 3;
        *out_idx = last_i;
        return 1;
      }
    }
    return 0;
  }
  if (!edit_is_hard_terminator(ir, lq) && from < e->orig_nb && from + 1 == old_to) {
    int tail = e->block_end[from] - 1;
    if (tail >= e->block_start[from] && ir->compact_instructions[tail].op == TCCIR_OP_NOP) {
      *out_kind = 4;
      *out_idx = tail;
      return 1;
    }
    return 0;
  }
  return 0;
}

static int edit_redirect_raw(IRSSAOptCtx *ctx, int from, int old_to, int new_to)
{
  int kind = 0, idx = -1;
  if (!edit_can_redirect(ctx, from, old_to, &kind, &idx))
    return 0;
  TCCIRState *ir = ctx->ir;
  IRSSAEdit *e = ctx->edit;
  if (kind == 1 || kind == 2) {
    edit_set_fixup(e, idx, new_to);
  } else if (kind == 3) {
    int tid = (int)tcc_ir_op_src2_imm(ir, &ir->compact_instructions[idx]);
    TCCIRSwitchTable *tbl = &ir->switch_tables[tid];
    for (int ti = 0; ti < tbl->num_entries; ti++) {
      if (edit_target_to_block(ctx, tbl->targets[ti]) == old_to)
        edit_set_sw_fixup(e, tid, ti, new_to);
    }
    if (tbl->default_target >= 0 && edit_target_to_block(ctx, tbl->default_target) == old_to)
      edit_set_sw_fixup(e, tid, -1, new_to);
  } else if (kind == 4) {
    IRQuadCompact *q = &ir->compact_instructions[idx];
    q->op = TCCIR_OP_JUMP;
    q->orig_index = tcc_ir_fresh_orig_index(ir);
    q->is_jump_target = 0;
    q->operand_base = tcc_ir_pool_add(ir, irop_make_imm32(-1, 0, IROP_BTYPE_INT32));
    edit_set_fixup(e, idx, new_to);
  }
  return 1;
}

int ssa_edit_redirect(IRSSAOptCtx *ctx, int from, int old_to, int new_to)
{
  if (!edit_redirect_raw(ctx, from, old_to, new_to))
    return 0;
  edit_phi_drop_pred(ctx, old_to, from);
  return 1;
}

int ssa_edit_split_edge(IRSSAOptCtx *ctx, int from, int to)
{
  int kind = 0, idx = -1;
  if (!edit_can_redirect(ctx, from, to, &kind, &idx))
    return -1;
  int nb = ssa_edit_new_block(ctx, from);
  ssa_edit_jump(ctx, to);
  edit_phi_rename_pred(ctx->edit, to, from, nb);
  edit_redirect_raw(ctx, from, to, nb);
  return nb;
}

int ssa_edit_preheader(IRSSAOptCtx *ctx, int header)
{
  IRCFG *cfg = ctx->cfg;
  IRSSAEdit *e = ctx->edit;
  if (!cfg || header < 0 || header >= cfg->num_blocks)
    return -1;
  if (!cfg->dom_tin)
    tcc_ir_cfg_compute_dominators(cfg);

  IRBasicBlock *hb = &cfg->blocks[header];
  int outside_cnt = 0;
  int single_outside = -1;
  for (int i = 0; i < hb->num_preds; i++) {
    int p = hb->preds[i];
    if (!tcc_ir_cfg_dominates(cfg, header, p)) {
      outside_cnt++;
      single_outside = p;
    }
  }
  if (outside_cnt == 0)
    return -1;

  int *outside = tcc_malloc(sizeof(int) * (size_t)outside_cnt);
  int no = 0;
  for (int i = 0; i < hb->num_preds; i++) {
    int p = hb->preds[i];
    if (!tcc_ir_cfg_dominates(cfg, header, p)) {
      int kind, idx, flag_i;
      if (!edit_can_redirect(ctx, p, header, &kind, &idx) &&
          !edit_can_normalize_fallthrough(ctx, p, header, &flag_i)) {
        tcc_free(outside);
        return -1;
      }
      outside[no++] = p;
    }
  }

  for (int j = 0; j < no; j++) {
    int kind, idx;
    if (!edit_can_redirect(ctx, outside[j], header, &kind, &idx)) {
      int norm = edit_normalize_fallthrough(ctx, outside[j], header);
      if (norm < 0) {
        tcc_free(outside);
        return -1;
      }
      outside[j] = norm;
    }
  }

  if (no == 1 && (outside[0] >= e->orig_nb || cfg->blocks[single_outside].num_succs == 1)) {
    int ph0 = outside[0];
    tcc_free(outside);
    return ph0;
  }

  int ph = ssa_edit_new_block(ctx, header > 0 ? header - 1 : 0);
  ssa_edit_jump(ctx, header);

  for (IRPhiNode *phi = e->block_phis[header]; phi; phi = phi->next) {
    int32_t first_v = -1;
    int all_same = 1;
    int out_ops = 0;
    for (int k = 0; k < phi->num_operands; k++) {
      int is_out = 0;
      for (int j = 0; j < no; j++) {
        if (phi->operands[k].pred_block == outside[j]) {
          is_out = 1;
          break;
        }
      }
      if (!is_out)
        continue;
      if (out_ops == 0)
        first_v = phi->operands[k].vreg;
      else if (phi->operands[k].vreg != first_v)
        all_same = 0;
      out_ops++;
    }
    if (out_ops == 0)
      continue;

    int32_t ph_vreg = first_v;
    if (!all_same) {
      ph_vreg = edit_alloc_temp(ctx, phi->dest_vreg);
      IRPhiNode *nphi = tcc_mallocz(sizeof(IRPhiNode));
      nphi->dest_vreg = ph_vreg;
      nphi->orig_vreg = phi->orig_vreg;
      nphi->btype = phi->btype;
      nphi->ldbl = phi->ldbl;
      nphi->is_unsigned = phi->is_unsigned;
      nphi->is_complex = phi->is_complex;
      nphi->next = e->block_phis[ph];
      e->block_phis[ph] = nphi;
      for (int k = 0; k < phi->num_operands; k++) {
        int is_out = 0;
        for (int j = 0; j < no; j++) {
          if (phi->operands[k].pred_block == outside[j]) {
            is_out = 1;
            break;
          }
        }
        if (is_out)
          edit_phi_append_operand(ctx, nphi, ph, phi->operands[k].pred_block, phi->operands[k].vreg);
      }
    }

    for (int j = 0; j < no; j++)
      edit_single_phi_drop_pred(ctx, phi, header, outside[j]);
    edit_phi_append_operand(ctx, phi, header, ph, ph_vreg);
  }

  for (int j = 0; j < no; j++)
    edit_redirect_raw(ctx, outside[j], header, ph);

  tcc_free(outside);
  return ph;
}

int ssa_edit_move_instr(IRSSAOptCtx *ctx, int i)
{
  TCCIRState *ir = ctx->ir;
  IRQuadCompact q = ir->compact_instructions[i];
  const int has_slot3 = ir_op_has_slot3(q.op);
  IROperand dest  = irop_config[q.op].has_dest ? tcc_ir_op_get_dest(ir, &q) : IROP_NONE;
  IROperand src1  = irop_config[q.op].has_src1 ? tcc_ir_op_get_src1(ir, &q) : IROP_NONE;
  IROperand src2  = irop_config[q.op].has_src2 ? tcc_ir_op_get_src2(ir, &q) : IROP_NONE;
  IROperand slot3 = has_slot3 ? ir->iroperand_pool[q.operand_base + 3] : IROP_NONE;

  if (ssa_opt_is_def_quad(ir, &q)) {
    IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, tcc_ir_op_dest_vreg(ir, &q));
    if (dvi && dvi->def_instr == i) {
      dvi->def_instr = -1;
      if (dvi->def_count > 0)
        dvi->def_count--;
    }
  }
  ssa_opt_nop_instr(ctx, i);

  int nidx = has_slot3 ? ssa_edit_append_slot3(ctx, q.op, dest, src1, src2, slot3)
                       : ssa_edit_append(ctx, q.op, dest, src1, src2);
  ir->compact_instructions[nidx].line_num = q.line_num;
  tcc_ir_copy_orig_annotations(ir, q.orig_index, ir->compact_instructions[nidx].orig_index);
  return nidx;
}

/* Can an unpadded fall-through edge `from -> to` (`from + 1 == to`) be turned
 * into an explicit `JUMP -> to` block by moving `from`'s trailing instruction(s)
 * into a fresh stub block?  1 = plain non-branch tail, 2 = JUMPIF fall-through. */
static int edit_can_normalize_fallthrough(IRSSAOptCtx *ctx, int from, int to, int *out_flag_idx)
{
  TCCIRState *ir = ctx->ir;
  IRSSAEdit *e = ctx->edit;
  *out_flag_idx = -1;
  if (from < 0 || from >= e->orig_nb || from + 1 != to)
    return 0;
  int last_i = edit_last_non_nop(ir, e, from);
  if (last_i < 0)
    return 0;
  IRQuadCompact *lq = &ir->compact_instructions[last_i];
  if (lq->op == TCCIR_OP_JUMPIF) {
    int tgt_taken = edit_jump_target_block(ctx, last_i);
    if (tgt_taken == to)
      return 0;
    int prev = last_i - 1;
    while (prev >= e->block_start[from] && ir->compact_instructions[prev].op == TCCIR_OP_NOP)
      prev--;
    if (prev >= e->block_start[from]) {
      TccIrOp pop = ir->compact_instructions[prev].op;
      if (pop == TCCIR_OP_INLINE_ASM || ir_op_has(pop, IR_HZ_CALL | IR_HZ_NONLOCAL))
        return 0;
      if (ir_op_has(pop, IR_HZ_FLAGS_SET))
        *out_flag_idx = prev;
    }
    return 2;
  }
  if (edit_is_hard_terminator(ir, lq) || lq->op == TCCIR_OP_SWITCH_TABLE ||
      lq->op == TCCIR_OP_INLINE_ASM || ir_op_has(lq->op, IR_HZ_FLAGS_SET | IR_HZ_FLAGS_READ))
    return 0;
  return 1;
}

static int edit_normalize_fallthrough(IRSSAOptCtx *ctx, int from, int to)
{
  TCCIRState *ir = ctx->ir;
  IRSSAEdit *e = ctx->edit;
  int flag_i = -1;
  int mode = edit_can_normalize_fallthrough(ctx, from, to, &flag_i);
  if (!mode)
    return -1;
  int last_i = edit_last_non_nop(ir, e, from);
  int stub = ssa_edit_new_block(ctx, from);
  int out_pred = stub;

  if (mode == 2) {
    IRQuadCompact jq = ir->compact_instructions[last_i];
    int tgt_taken = edit_jump_target_block(ctx, last_i);
    IROperand j_src1 = irop_config[jq.op].has_src1 ? tcc_ir_op_get_src1(ir, &jq) : IROP_NONE;
    IROperand j_src2 = irop_config[jq.op].has_src2 ? tcc_ir_op_get_src2(ir, &jq) : IROP_NONE;
    if (flag_i >= 0)
      ssa_edit_move_instr(ctx, flag_i);
    ssa_opt_nop_instr(ctx, last_i);
    int nidx = ssa_edit_append(ctx, TCCIR_OP_JUMPIF,
                               irop_make_imm32(-1, 0, IROP_BTYPE_INT32),
                               j_src1, j_src2);
    ir->compact_instructions[nidx].line_num = jq.line_num;
    tcc_ir_copy_orig_annotations(ir, jq.orig_index, ir->compact_instructions[nidx].orig_index);
    edit_set_fixup(e, nidx, tgt_taken);
    if (tgt_taken >= 0)
      edit_phi_rename_pred(e, tgt_taken, from, stub);
    int ft = ssa_edit_new_block(ctx, stub);
    ssa_edit_jump(ctx, to);
    edit_phi_rename_pred(e, to, from, ft);
    out_pred = ft;
  } else {
    ssa_edit_move_instr(ctx, last_i);
    ssa_edit_jump(ctx, to);
    edit_phi_rename_pred(e, to, from, stub);
  }

  IRQuadCompact *jmp_q = &ir->compact_instructions[last_i];
  uint8_t keep_jt = (last_i == e->block_start[from]) ? jmp_q->is_jump_target : 0;
  memset(jmp_q, 0, sizeof(*jmp_q));
  jmp_q->op = TCCIR_OP_JUMP;
  jmp_q->is_jump_target = keep_jt;
  jmp_q->orig_index = tcc_ir_fresh_orig_index(ir);
  jmp_q->operand_base = tcc_ir_pool_add(ir, irop_make_imm32(-1, 0, IROP_BTYPE_INT32));
  edit_set_fixup(e, last_i, stub);
  return out_pred;
}

int ssa_edit_open_preheader(IRSSAOptCtx *ctx, int header, int *out_header, int *remap_idxs, int nremap)
{
  IRCFG *cfg = ctx->cfg;
  IRSSAEdit *e = ctx->edit;
  TCCIRState *ir = ctx->ir;
  if (!cfg || !e || header < 0 || header >= cfg->num_blocks)
    return -1;
  if (!cfg->dom_tin)
    tcc_ir_cfg_compute_dominators(cfg);
  if (out_header)
    *out_header = header;

  IRBasicBlock *hb = &cfg->blocks[header];
  int outside_cnt = 0;
  for (int i = 0; i < hb->num_preds; i++) {
    int p = hb->preds[i];
    if (!tcc_ir_cfg_dominates(cfg, header, p))
      outside_cnt++;
  }

  if (outside_cnt == 0) {
    /* Entry block 0 is itself the loop header (no outside CFG predecessor):
     * move block 0's body into a new header `h2`, turn block 0 into a jump to
     * an open preheader `open_blk`, and lay out `0 -> open_blk -> h2`. */
    if (header != 0 || e->block_phis[0] != NULL || hb->num_preds <= 0)
      return -1;
    for (int i = e->block_start[0]; i < e->block_end[0]; i++) {
      TccIrOp op = ir->compact_instructions[i].op;
      if (op == TCCIR_OP_INLINE_ASM || op == TCCIR_OP_IJUMP || op == TCCIR_OP_SWITCH_TABLE)
        return -1;
    }
    for (int pi = 0; pi < hb->num_preds; pi++) {
      int p = hb->preds[pi];
      if (p == 0)
        continue;
      int kind, idx;
      if (!edit_can_redirect(ctx, p, 0, &kind, &idx))
        return -1;
    }

    int h2 = ssa_edit_new_block(ctx, 0);
    int terminated = 0;
    for (int i = e->block_start[0]; i < e->block_end[0]; i++) {
      IRQuadCompact q = ir->compact_instructions[i];
      if (q.op == TCCIR_OP_NOP)
        continue;
      if (q.op == TCCIR_OP_JUMP || q.op == TCCIR_OP_JUMPIF) {
        int tgt_blk = edit_jump_target_block(ctx, i);
        int mapped_tgt = (tgt_blk == 0) ? h2 : tgt_blk;
        IROperand s1 = irop_config[q.op].has_src1 ? tcc_ir_op_get_src1(ir, &q) : IROP_NONE;
        IROperand s2 = irop_config[q.op].has_src2 ? tcc_ir_op_get_src2(ir, &q) : IROP_NONE;
        ssa_opt_nop_instr(ctx, i);
        int nidx = ssa_edit_append(ctx, q.op, irop_make_imm32(-1, 0, IROP_BTYPE_INT32), s1, s2);
        ir->compact_instructions[nidx].line_num = q.line_num;
        ir->compact_instructions[nidx].no_unroll = q.no_unroll;
        tcc_ir_copy_orig_annotations(ir, q.orig_index, ir->compact_instructions[nidx].orig_index);
        edit_set_fixup(e, nidx, mapped_tgt);
        for (int rk = 0; rk < nremap; rk++)
          if (remap_idxs[rk] == i)
            remap_idxs[rk] = nidx;
        if (tgt_blk > 0)
          edit_phi_rename_pred(e, tgt_blk, 0, h2);
        if (q.op == TCCIR_OP_JUMPIF) {
          int ft_blk = edit_fallthrough_target(ctx, 0);
          int ft_nb = ssa_edit_new_block(ctx, h2);
          ssa_edit_jump(ctx, ft_blk);
          if (ft_blk > 0)
            edit_phi_rename_pred(e, ft_blk, 0, ft_nb);
        }
        terminated = 1;
        break;
      }
      int nidx = ssa_edit_move_instr(ctx, i);
      for (int rk = 0; rk < nremap; rk++)
        if (remap_idxs[rk] == i)
          remap_idxs[rk] = nidx;
      if (edit_is_hard_terminator(ir, &ir->compact_instructions[e->block_end[h2] - 1])) {
        terminated = 1;
        break;
      }
    }
    if (!terminated) {
      int ft_blk = edit_fallthrough_target(ctx, 0);
      ssa_edit_jump(ctx, ft_blk);
      if (ft_blk > 0)
        edit_phi_rename_pred(e, ft_blk, 0, h2);
    }

    for (int pi = 0; pi < hb->num_preds; pi++) {
      int p = hb->preds[pi];
      if (p != 0)
        edit_redirect_raw(ctx, p, 0, h2);
    }
    ssa_edit_clear_block(ctx, 0);
    int open_blk = ssa_edit_new_block(ctx, 0);
    e->block_after[h2] = open_blk;
    edit_redirect_raw(ctx, 0, 0, open_blk);
    if (out_header)
      *out_header = h2;
    return open_blk;
  }

  int *outside = tcc_malloc(sizeof(int) * (size_t)outside_cnt);
  int no = 0;
  for (int i = 0; i < hb->num_preds; i++) {
    int p = hb->preds[i];
    if (tcc_ir_cfg_dominates(cfg, header, p))
      continue;
    int kind, idx, flag_i;
    if (!edit_can_redirect(ctx, p, header, &kind, &idx) &&
        !edit_can_normalize_fallthrough(ctx, p, header, &flag_i)) {
      tcc_free(outside);
      return -1;
    }
    outside[no++] = p;
  }

  for (int j = 0; j < no; j++) {
    int kind, idx;
    if (!edit_can_redirect(ctx, outside[j], header, &kind, &idx)) {
      int norm = edit_normalize_fallthrough(ctx, outside[j], header);
      if (norm < 0) {
        tcc_free(outside);
        return -1;
      }
      outside[j] = norm;
    }
  }

  int ph0;
  if (no == 1) {
    ph0 = outside[0];
  } else {
    ph0 = ssa_edit_new_block(ctx, header > 0 ? header - 1 : 0);
    ssa_edit_jump(ctx, header);
    for (IRPhiNode *phi = e->block_phis[header]; phi; phi = phi->next) {
      int32_t first_v = -1;
      int all_same = 1;
      int out_ops = 0;
      for (int k = 0; k < phi->num_operands; k++) {
        int is_out = 0;
        for (int j = 0; j < no; j++)
          if (phi->operands[k].pred_block == outside[j]) { is_out = 1; break; }
        if (!is_out)
          continue;
        if (out_ops == 0)
          first_v = phi->operands[k].vreg;
        else if (phi->operands[k].vreg != first_v)
          all_same = 0;
        out_ops++;
      }
      if (out_ops == 0)
        continue;
      int32_t ph_vreg = first_v;
      if (!all_same) {
        ph_vreg = edit_alloc_temp(ctx, phi->dest_vreg);
        IRPhiNode *nphi = tcc_mallocz(sizeof(IRPhiNode));
        nphi->dest_vreg = ph_vreg;
        nphi->orig_vreg = phi->orig_vreg;
        nphi->btype = phi->btype;
        nphi->ldbl = phi->ldbl;
        nphi->is_unsigned = phi->is_unsigned;
        nphi->is_complex = phi->is_complex;
        nphi->next = e->block_phis[ph0];
        e->block_phis[ph0] = nphi;
        for (int k = 0; k < phi->num_operands; k++) {
          for (int j = 0; j < no; j++) {
            if (phi->operands[k].pred_block == outside[j]) {
              edit_phi_append_operand(ctx, nphi, ph0, phi->operands[k].pred_block, phi->operands[k].vreg);
              break;
            }
          }
        }
      }
      for (int j = 0; j < no; j++)
        edit_single_phi_drop_pred(ctx, phi, header, outside[j]);
      edit_phi_append_operand(ctx, phi, header, ph0, ph_vreg);
    }
    for (int j = 0; j < no; j++)
      edit_redirect_raw(ctx, outside[j], header, ph0);
  }
  tcc_free(outside);

  int open_blk = ssa_edit_new_block(ctx, ph0);
  edit_phi_rename_pred(e, header, ph0, open_blk);
  edit_redirect_raw(ctx, ph0, header, open_blk);
  return open_blk;
}

static int32_t edit_hdr_phi_entry_vreg(const IRSSAEdit *e, int actual_hdr, int open_ph, int32_t vr)
{
  if (vr < 0 || actual_hdr < 0 || actual_hdr >= e->cur_nb)
    return vr;
  for (const IRPhiNode *phi = e->block_phis[actual_hdr]; phi; phi = phi->next) {
    if (phi->dest_vreg != vr)
      continue;
    for (int k = 0; k < phi->num_operands; k++) {
      if (phi->operands[k].pred_block == open_ph)
        return phi->operands[k].vreg;
    }
    break;
  }
  return vr;
}

/* Append a zero-trip guard copy (`cmp_op s1, s2; JUMPIF exit_cond -> exit_blk`)
 * into `open_ph` (remapping any `actual_hdr` PHI operand in `s1`, `s2`, and
 * `exit_blk`'s PHIs to its incoming value from `open_ph`), then open and return
 * a fall-through continuation block `guarded_ph` wired into `actual_hdr`'s PHIs. */
int ssa_edit_stage_hdr_phi_copy(IRSSAOptCtx *ctx, int open_ph, int actual_hdr,
                                int32_t phi_vr, int32_t *out_copy_vr, int32_t *out_entry_vr)
{
  IRSSAEdit *e = ctx->edit;
  TCCIRState *ir = ctx->ir;
  if (!e || open_ph < 0 || open_ph >= e->cur_nb || actual_hdr < 0 || actual_hdr >= e->cur_nb)
    return 0;
  for (const IRPhiNode *hphi = e->block_phis[actual_hdr]; hphi; hphi = hphi->next) {
    if (hphi->dest_vreg != phi_vr)
      continue;
    int32_t ev = -1;
    for (int k = 0; k < hphi->num_operands; k++) {
      if (hphi->operands[k].pred_block == open_ph) {
        ev = hphi->operands[k].vreg;
        break;
      }
    }
    if (ev < 0)
      return 0;
    e->cur_blk = open_ph;
    int32_t cvr = edit_alloc_temp(ctx, phi_vr);
    if (hphi->btype == IROP_BTYPE_INT64)
      tcc_ir_vreg_type_set_64bit(ir, cvr);
    else if (hphi->btype == IROP_BTYPE_FLOAT32 || hphi->btype == IROP_BTYPE_FLOAT64)
      tcc_ir_vreg_type_set_fp(ir, cvr, 1, hphi->btype == IROP_BTYPE_FLOAT64);
    if (hphi->is_complex)
      tcc_ir_vreg_type_set_complex(ir, cvr);
    IROperand dst_op = irop_make_vreg(cvr, hphi->btype);
    irop_set_ldouble_kind(&dst_op, hphi->ldbl);
    dst_op.is_unsigned = hphi->is_unsigned;
    dst_op.is_complex = hphi->is_complex;
    IROperand src_op = irop_make_vreg(ev, hphi->btype);
    irop_set_ldouble_kind(&src_op, hphi->ldbl);
    src_op.is_unsigned = hphi->is_unsigned;
    src_op.is_complex = hphi->is_complex;
    ssa_edit_append(ctx, TCCIR_OP_ASSIGN, dst_op, src_op, IROP_NONE);
    *out_copy_vr = cvr;
    *out_entry_vr = ev;
    return 1;
  }
  return 0;
}

int ssa_edit_guard_preheader(IRSSAOptCtx *ctx, int open_ph, int actual_hdr,
                             int guard_src_blk,
                             TccIrOp cmp_op, IROperand s1, IROperand s2,
                             int cmp_orig, int cmp_line,
                             int exit_cond, int exit_blk, int jif_line)
{
  IRSSAEdit *e = ctx->edit;
  TCCIRState *ir = ctx->ir;
  if (!e || open_ph < 0 || open_ph >= e->cur_nb)
    return -1;
  if (guard_src_blk < 0 || guard_src_blk >= e->cur_nb)
    guard_src_blk = actual_hdr;
  e->cur_blk = open_ph;

  if (!irop_is_none(s1) && irop_has_vreg(s1) && !irop_is_immediate(s1)) {
    int32_t vr = irop_get_vreg(s1);
    int32_t nvr = edit_hdr_phi_entry_vreg(e, actual_hdr, open_ph, vr);
    if (nvr != vr)
      irop_set_vreg(&s1, nvr);
  }
  if (!irop_is_none(s2) && irop_has_vreg(s2) && !irop_is_immediate(s2)) {
    int32_t vr = irop_get_vreg(s2);
    int32_t nvr = edit_hdr_phi_entry_vreg(e, actual_hdr, open_ph, vr);
    if (nvr != vr)
      irop_set_vreg(&s2, nvr);
  }

  int cmp_idx = ssa_edit_append(ctx, cmp_op, IROP_NONE, s1, s2);
  ir->compact_instructions[cmp_idx].line_num = cmp_line;
  if (cmp_orig >= 0)
    tcc_ir_copy_orig_annotations(ir, cmp_orig, ir->compact_instructions[cmp_idx].orig_index);

  int jif_idx = ssa_edit_append(ctx, TCCIR_OP_JUMPIF,
                                irop_make_imm32(-1, 0, IROP_BTYPE_INT32),
                                irop_make_imm32(-1, exit_cond, IROP_BTYPE_INT32),
                                IROP_NONE);
  ir->compact_instructions[jif_idx].line_num = jif_line;
  edit_set_fixup(e, jif_idx, exit_blk);

  if (exit_blk >= 0 && exit_blk < e->cur_nb) {
    int ft_stub = (guard_src_blk + 1 < e->cur_nb && e->block_after[guard_src_blk + 1] == guard_src_blk)
                      ? (guard_src_blk + 1)
                      : -1;
    for (IRPhiNode *ephi = e->block_phis[exit_blk]; ephi; ephi = ephi->next) {
      int32_t ev = -1;
      for (int k = 0; k < ephi->num_operands; k++) {
        int pb = ephi->operands[k].pred_block;
        if (pb == guard_src_blk || pb == actual_hdr || (ft_stub >= 0 && pb == ft_stub)) {
          ev = ephi->operands[k].vreg;
          break;
        }
      }
      if (ev >= 0) {
        ev = edit_hdr_phi_entry_vreg(e, actual_hdr, open_ph, ev);
        edit_phi_append_operand(ctx, ephi, exit_blk, open_ph, ev);
      }
    }
  }

  int guarded_ph = ssa_edit_new_block(ctx, open_ph);
  for (int b = 0; b < guarded_ph; b++) {
    if (e->block_after[b] == open_ph)
      e->block_after[b] = guarded_ph;
  }
  edit_phi_rename_pred(e, actual_hdr, open_ph, guarded_ph);
  return guarded_ph;
}

int ssa_edit_add_phi2(IRSSAOptCtx *ctx, int blk, int32_t dest_vr, int btype,
                      int is_unsigned, int pred0, int32_t vr0, int pred1, int32_t vr1)
{
  IRSSAEdit *e = ctx->edit;
  if (!e || blk < 0 || blk >= e->cur_nb || dest_vr < 0)
    return 0;
  IRPhiNode *phi = tcc_mallocz(sizeof(IRPhiNode));
  phi->dest_vreg = dest_vr;
  phi->orig_vreg = dest_vr;
  phi->btype = btype;
  phi->is_unsigned = (uint8_t)is_unsigned;
  phi->next = e->block_phis[blk];
  e->block_phis[blk] = phi;
  IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, dest_vr);
  if (dvi)
    dvi->def_phi_block = blk;
  edit_phi_append_operand(ctx, phi, blk, pred0, vr0);
  edit_phi_append_operand(ctx, phi, blk, pred1, vr1);
  return 1;
}

int ssa_edit_add_phi_operand(IRSSAOptCtx *ctx, int blk, int32_t dest_vr, int pred, int32_t vreg)
{
  IRSSAEdit *e = ctx->edit;
  if (!e || blk < 0 || blk >= e->cur_nb || dest_vr < 0)
    return 0;
  for (IRPhiNode *phi = e->block_phis[blk]; phi; phi = phi->next) {
    if (phi->dest_vreg == dest_vr) {
      edit_phi_append_operand(ctx, phi, blk, pred, vreg);
      return 1;
    }
  }
  return 0;
}

void ssa_edit_remove_phi(IRSSAOptCtx *ctx, int blk, int32_t dest_vr)
{
  IRSSAEdit *e = ctx->edit;
  if (!e || blk < 0 || blk >= e->cur_nb || dest_vr < 0)
    return;
  IRPhiNode **pp = &e->block_phis[blk];
  while (*pp && (*pp)->dest_vreg != dest_vr)
    pp = &(*pp)->next;
  IRPhiNode *phi = *pp;
  if (!phi)
    return;
  *pp = phi->next;
  for (int k = 0; k < phi->num_operands; k++) {
    IRSSAVregInfo *uvi = ssa_opt_vinfo(ctx, phi->operands[k].vreg);
    if (uvi) {
      for (int u = 0; u < uvi->use_count; u++) {
        if (uvi->uses[u].kind == SSA_USE_PHI &&
            uvi->uses[u].idx == blk && uvi->uses[u].slot == k) {
          uvi->uses[u] = uvi->uses[--uvi->use_count];
          break;
        }
      }
    }
  }
  IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, dest_vr);
  if (dvi && dvi->def_phi_block == blk)
    dvi->def_phi_block = -1;
  tcc_free(phi->operands);
  tcc_free(phi);
}

static void edit_write_jump_slot(TCCIRState *ir, IRSSAEdit *e, int slot, int blk, int target_blk)
{
  IRQuadCompact *jq = &ir->compact_instructions[slot];
  uint8_t keep_jt = (slot == e->block_start[blk]) ? jq->is_jump_target : 0;
  memset(jq, 0, sizeof(*jq));
  jq->op = TCCIR_OP_JUMP;
  jq->is_jump_target = keep_jt;
  jq->orig_index = tcc_ir_fresh_orig_index(ir);
  jq->operand_base = tcc_ir_pool_add(ir, irop_make_imm32(-1, 0, IROP_BTYPE_INT32));
  edit_set_fixup(e, slot, target_blk);
}

int ssa_edit_open_before_term(IRSSAOptCtx *ctx, int blk, int *out_tail_blk,
                              int *out_back_pred, int back_target,
                              int *remap_idxs, int nremap)
{
  IRSSAEdit *e = ctx->edit;
  TCCIRState *ir = ctx->ir;
  if (!e || blk < 0 || blk >= e->cur_nb)
    return -1;
  int orig_cur_nb = e->cur_nb;
  int last_i = edit_last_non_nop(ir, e, blk);
  if (last_i < 0) {
    int ft_blk = edit_fallthrough_target(ctx, blk);
    if (ft_blk < 0 || e->block_end[blk] <= e->block_start[blk])
      return -1;
    int tail_blk = ssa_edit_new_block(ctx, -1);
    ssa_edit_jump(ctx, ft_blk);
    edit_phi_rename_pred(e, ft_blk, blk, tail_blk);
    int ins_blk = ssa_edit_new_block(ctx, blk);
    e->block_after[tail_blk] = ins_blk;
    edit_write_jump_slot(ir, e, e->block_start[blk], blk, ins_blk);
    for (int b = 0; b < orig_cur_nb; b++)
      if (e->block_after[b] == blk)
        e->block_after[b] = tail_blk;
    if (out_tail_blk) *out_tail_blk = tail_blk;
    if (out_back_pred) *out_back_pred = tail_blk;
    return ins_blk;
  }

  IRQuadCompact *lq = &ir->compact_instructions[last_i];
  if (lq->op == TCCIR_OP_JUMP) {
    int tgt_blk = edit_jump_target_block(ctx, last_i);
    if (tgt_blk < 0)
      return -1;
    IRQuadCompact jq = *lq;
    ssa_opt_nop_instr(ctx, last_i);
    int tail_blk = ssa_edit_new_block(ctx, -1);
    int nj = ssa_edit_append(ctx, TCCIR_OP_JUMP,
                             irop_make_imm32(-1, 0, IROP_BTYPE_INT32),
                             IROP_NONE, IROP_NONE);
    ir->compact_instructions[nj].line_num = jq.line_num;
    tcc_ir_copy_orig_annotations(ir, jq.orig_index, ir->compact_instructions[nj].orig_index);
    edit_set_fixup(e, nj, tgt_blk);
    for (int rk = 0; rk < nremap; rk++)
      if (remap_idxs[rk] == last_i)
        remap_idxs[rk] = nj;
    edit_phi_rename_pred(e, tgt_blk, blk, tail_blk);
    int ins_blk = ssa_edit_new_block(ctx, blk);
    e->block_after[tail_blk] = ins_blk;
    edit_write_jump_slot(ir, e, last_i, blk, ins_blk);
    for (int b = 0; b < orig_cur_nb; b++)
      if (e->block_after[b] == blk)
        e->block_after[b] = tail_blk;
    if (out_tail_blk) *out_tail_blk = tail_blk;
    if (out_back_pred) *out_back_pred = tail_blk;
    return ins_blk;
  }

  if (lq->op == TCCIR_OP_JUMPIF) {
    int tgt_taken = edit_jump_target_block(ctx, last_i);
    int ft_blk = edit_fallthrough_target(ctx, blk);
    if (tgt_taken < 0 || ft_blk < 0)
      return -1;
    int prev = last_i - 1;
    while (prev >= e->block_start[blk]) {
      TccIrOp pop = ir->compact_instructions[prev].op;
      if (pop == TCCIR_OP_NOP ||
          (pop == TCCIR_OP_ASSIGN && !tcc_ir_op_dest_is_lval(ir, &ir->compact_instructions[prev]))) {
        prev--;
        continue;
      }
      break;
    }
    int tail_start = last_i;
    if (prev >= e->block_start[blk]) {
      TccIrOp pop = ir->compact_instructions[prev].op;
      if (pop == TCCIR_OP_INLINE_ASM || ir_op_has(pop, IR_HZ_CALL | IR_HZ_NONLOCAL))
        return -1;
      if (ir_op_has(pop, IR_HZ_FLAGS_SET))
        tail_start = prev;
    }

    IRQuadCompact jq = *lq;
    IROperand j_s1 = irop_config[jq.op].has_src1 ? tcc_ir_op_get_src1(ir, &jq) : IROP_NONE;
    IROperand j_s2 = irop_config[jq.op].has_src2 ? tcc_ir_op_get_src2(ir, &jq) : IROP_NONE;

    int tail_blk = ssa_edit_new_block(ctx, -1);
    for (int k = tail_start; k < last_i; k++) {
      if (ir->compact_instructions[k].op == TCCIR_OP_NOP)
        continue;
      int nidx = ssa_edit_move_instr(ctx, k);
      for (int rk = 0; rk < nremap; rk++)
        if (remap_idxs[rk] == k)
          remap_idxs[rk] = nidx;
    }
    ssa_opt_nop_instr(ctx, last_i);
    int nj = ssa_edit_append(ctx, TCCIR_OP_JUMPIF,
                             irop_make_imm32(-1, 0, IROP_BTYPE_INT32),
                             j_s1, j_s2);
    ir->compact_instructions[nj].line_num = jq.line_num;
    tcc_ir_copy_orig_annotations(ir, jq.orig_index, ir->compact_instructions[nj].orig_index);
    edit_set_fixup(e, nj, tgt_taken);
    for (int rk = 0; rk < nremap; rk++)
      if (remap_idxs[rk] == last_i)
        remap_idxs[rk] = nj;
    edit_phi_rename_pred(e, tgt_taken, blk, tail_blk);

    int ft_stub = ssa_edit_new_block(ctx, tail_blk);
    ssa_edit_jump(ctx, ft_blk);
    edit_phi_rename_pred(e, ft_blk, blk, ft_stub);

    int ins_blk = ssa_edit_new_block(ctx, blk);
    e->block_after[tail_blk] = ins_blk;
    edit_write_jump_slot(ir, e, last_i, blk, ins_blk);
    for (int b = 0; b < orig_cur_nb; b++)
      if (e->block_after[b] == blk)
        e->block_after[b] = ft_stub;
    if (out_tail_blk) *out_tail_blk = tail_blk;
    if (out_back_pred) *out_back_pred = (tgt_taken == back_target) ? tail_blk : ft_stub;
    return ins_blk;
  }

  if (!edit_is_hard_terminator(ir, lq) && lq->op != TCCIR_OP_SWITCH_TABLE &&
      lq->op != TCCIR_OP_INLINE_ASM && !ir_op_has(lq->op, IR_HZ_FLAGS_SET | IR_HZ_FLAGS_READ)) {
    int ft_blk = edit_fallthrough_target(ctx, blk);
    if (ft_blk < 0)
      return -1;
    int tail_slot = e->block_end[blk] - 1;
    if (tail_slot > last_i && ir->compact_instructions[tail_slot].op == TCCIR_OP_NOP) {
      int tail_blk = ssa_edit_new_block(ctx, -1);
      ssa_edit_jump(ctx, ft_blk);
      edit_phi_rename_pred(e, ft_blk, blk, tail_blk);
      int ins_blk = ssa_edit_new_block(ctx, blk);
      e->block_after[tail_blk] = ins_blk;
      edit_write_jump_slot(ir, e, tail_slot, blk, ins_blk);
      for (int b = 0; b < orig_cur_nb; b++)
        if (e->block_after[b] == blk)
          e->block_after[b] = tail_blk;
      if (out_tail_blk) *out_tail_blk = tail_blk;
      if (out_back_pred) *out_back_pred = tail_blk;
      return ins_blk;
    }
    int pre_stub = ssa_edit_new_block(ctx, blk);
    int nidx = ssa_edit_move_instr(ctx, last_i);
    for (int rk = 0; rk < nremap; rk++)
      if (remap_idxs[rk] == last_i)
        remap_idxs[rk] = nidx;
    ssa_edit_jump(ctx, -1); /* placeholder, fixed up to ins_blk below */
    int pre_jmp_idx = ir->next_instruction_index - 1;
    int tail_blk = ssa_edit_new_block(ctx, -1);
    ssa_edit_jump(ctx, ft_blk);
    edit_phi_rename_pred(e, ft_blk, blk, tail_blk);
    int ins_blk = ssa_edit_new_block(ctx, pre_stub);
    edit_set_fixup(e, pre_jmp_idx, ins_blk);
    e->block_after[tail_blk] = ins_blk;
    edit_write_jump_slot(ir, e, last_i, blk, pre_stub);
    for (int b = 0; b < orig_cur_nb; b++)
      if (e->block_after[b] == blk)
        e->block_after[b] = tail_blk;
    if (out_tail_blk) *out_tail_blk = tail_blk;
    if (out_back_pred) *out_back_pred = tail_blk;
    return ins_blk;
  }

  return -1;
}

int ssa_edit_reroll_run(IRSSAOptCtx *ctx, int blk, int run_first,
                        int iter0_end, int run_end, int count)
{
  IRSSAEdit *e = ctx->edit;
  TCCIRState *ir = ctx->ir;
  if (!e || blk < 0 || blk >= e->orig_nb || count < 2)
    return 0;
  if (run_first < e->block_start[blk] || iter0_end <= run_first ||
      run_end <= iter0_end || run_end > e->block_end[blk])
    return 0;

  const int orig_cur_nb = e->cur_nb;
  const int line = ir->compact_instructions[run_first].line_num;
  int32_t t_init = edit_alloc_temp(ctx, -1);
  int32_t t_iv   = edit_alloc_temp(ctx, -1);
  int32_t t_next = edit_alloc_temp(ctx, -1);

  int pre_b = ssa_edit_new_block(ctx, blk);
  int init_idx = ssa_edit_append(ctx, TCCIR_OP_ASSIGN,
                                 irop_make_vreg(t_init, IROP_BTYPE_INT32),
                                 irop_make_imm32(-1, 0, IROP_BTYPE_INT32),
                                 IROP_NONE);
  ir->compact_instructions[init_idx].line_num = line;
  int pre_jmp = ssa_edit_jump(ctx, -1);

  int loop_b = ssa_edit_new_block(ctx, pre_b);
  edit_set_fixup(e, pre_jmp, loop_b);
  ssa_edit_add_phi2(ctx, loop_b, t_iv, IROP_BTYPE_INT32, 0,
                    pre_b, t_init, loop_b, t_next);

  for (int i = run_first; i < iter0_end; i++) {
    if (ir->compact_instructions[i].op == TCCIR_OP_NOP)
      continue;
    ssa_edit_move_instr(ctx, i);
  }
  for (int i = iter0_end; i < run_end; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    if (ssa_opt_is_def_quad(ir, q)) {
      IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, tcc_ir_op_dest_vreg(ir, q));
      if (dvi && dvi->def_instr == i) {
        dvi->def_instr = -1;
        if (dvi->def_count > 0)
          dvi->def_count--;
      }
    }
    ssa_opt_nop_instr(ctx, i);
  }

  int add_idx = ssa_edit_append(ctx, TCCIR_OP_ADD,
                                irop_make_vreg(t_next, IROP_BTYPE_INT32),
                                irop_make_vreg(t_iv, IROP_BTYPE_INT32),
                                irop_make_imm32(-1, 1, IROP_BTYPE_INT32));
  ir->compact_instructions[add_idx].line_num = line;
  int cmp_idx = ssa_edit_append(ctx, TCCIR_OP_CMP, IROP_NONE,
                                irop_make_vreg(t_next, IROP_BTYPE_INT32),
                                irop_make_imm32(-1, count, IROP_BTYPE_INT32));
  ir->compact_instructions[cmp_idx].line_num = line;
  int jif_idx = ssa_edit_append(ctx, TCCIR_OP_JUMPIF,
                                irop_make_imm32(-1, 0, IROP_BTYPE_INT32),
                                irop_make_imm32(-1, TOK_LT, IROP_BTYPE_INT32),
                                IROP_NONE);
  ir->compact_instructions[jif_idx].line_num = line;
  ir->compact_instructions[jif_idx].no_unroll = 1;
  edit_set_fixup(e, jif_idx, loop_b);

  int ft_b = ssa_edit_new_block(ctx, loop_b);
  int ft_jmp = ssa_edit_jump(ctx, -1);

  int tail_b = ssa_edit_new_block(ctx, ft_b);
  edit_set_fixup(e, ft_jmp, tail_b);
  int last_out_blk = tail_b;
  int terminated = 0;

  for (int i = run_end; i < e->block_end[blk]; i++) {
    IRQuadCompact q = ir->compact_instructions[i];
    if (q.op == TCCIR_OP_NOP)
      continue;
    if (q.op == TCCIR_OP_JUMP || q.op == TCCIR_OP_JUMPIF) {
      int tgt_blk = edit_jump_target_block(ctx, i);
      IROperand s1 = irop_config[q.op].has_src1 ? tcc_ir_op_get_src1(ir, &q) : IROP_NONE;
      IROperand s2 = irop_config[q.op].has_src2 ? tcc_ir_op_get_src2(ir, &q) : IROP_NONE;
      ssa_opt_nop_instr(ctx, i);
      int nidx = ssa_edit_append(ctx, q.op, irop_make_imm32(-1, 0, IROP_BTYPE_INT32), s1, s2);
      ir->compact_instructions[nidx].line_num = q.line_num;
      ir->compact_instructions[nidx].no_unroll = q.no_unroll;
      ir->compact_instructions[nidx].align_target = q.align_target;
      tcc_ir_copy_orig_annotations(ir, q.orig_index, ir->compact_instructions[nidx].orig_index);
      edit_set_fixup(e, nidx, tgt_blk);
      if (tgt_blk >= 0)
        edit_phi_rename_pred(e, tgt_blk, blk, tail_b);
      if (q.op == TCCIR_OP_JUMPIF) {
        int ft_blk = edit_fallthrough_target(ctx, blk);
        int tail_ft = ssa_edit_new_block(ctx, tail_b);
        ssa_edit_jump(ctx, ft_blk);
        if (ft_blk >= 0 && ft_blk != tgt_blk)
          edit_phi_rename_pred(e, ft_blk, blk, tail_ft);
        last_out_blk = tail_ft;
      }
      terminated = 1;
      break;
    }
    if (q.op == TCCIR_OP_SWITCH_TABLE) {
      int tid = (int)tcc_ir_op_src2_imm(ir, &q);
      if (tid >= 0 && tid < ir->num_switch_tables) {
        TCCIRSwitchTable *tbl = &ir->switch_tables[tid];
        uint8_t *seen = tcc_mallocz((size_t)e->cur_nb);
        for (int ti = 0; ti < tbl->num_entries; ti++) {
          int tb = edit_target_to_block(ctx, tbl->targets[ti]);
          if (tb >= 0 && tb < e->cur_nb && !seen[tb]) {
            seen[tb] = 1;
            edit_phi_rename_pred(e, tb, blk, tail_b);
          }
        }
        if (tbl->default_target >= 0) {
          int db = edit_target_to_block(ctx, tbl->default_target);
          if (db >= 0 && db < e->cur_nb && !seen[db]) {
            seen[db] = 1;
            edit_phi_rename_pred(e, db, blk, tail_b);
          }
        }
        tcc_free(seen);
      }
      ssa_edit_move_instr(ctx, i);
      terminated = 1;
      break;
    }
    int nidx = ssa_edit_move_instr(ctx, i);
    if (edit_is_hard_terminator(ir, &ir->compact_instructions[nidx])) {
      terminated = 1;
      break;
    }
  }

  if (!terminated) {
    int ft_blk = edit_fallthrough_target(ctx, blk);
    ssa_edit_jump(ctx, ft_blk);
    if (ft_blk >= 0)
      edit_phi_rename_pred(e, ft_blk, blk, tail_b);
  }

  for (int b = 0; b < orig_cur_nb; b++) {
    if (e->block_after[b] == blk)
      e->block_after[b] = last_out_blk;
  }
  edit_write_jump_slot(ir, e, run_first, blk, pre_b);
  return 1;
}

void ssa_edit_commit(IRSSAOptCtx *ctx)
{
  IRSSAEdit *e = ctx->edit;
  if (!e)
    return;
  TCCIRState *ir = ctx->ir;
  const int new_end = ir->next_instruction_index;

  /* Resolve pending jump and switch fixups. */
  for (int i = 0; i < e->n_fixups; i++) {
    int idx = e->fixups[i].instr_idx;
    int tb = e->fixups[i].target_blk;
    int tgt = (tb < 0) ? new_end : e->block_start[tb];
    tcc_ir_op_set_dest(ir, &ir->compact_instructions[idx],
                       irop_make_imm32(-1, tgt, IROP_BTYPE_INT32));
  }
  for (int i = 0; i < e->n_sw_fixups; i++) {
    int tid = e->sw_fixups[i].table_id;
    int ei = e->sw_fixups[i].entry_idx;
    int tb = e->sw_fixups[i].target_blk;
    int tgt = (tb < 0) ? new_end : e->block_start[tb];
    TCCIRSwitchTable *tbl = &ir->switch_tables[tid];
    if (ei < 0)
      tbl->default_target = tgt;
    else
      tbl->targets[ei] = tgt;
  }

  IRCFG *new_cfg = tcc_ir_cfg_build_keep(ir, e->block_start, e->cur_nb);
  tcc_ir_cfg_compute_dominators(new_cfg);
  if (ctx->cfg)
    tcc_ir_cfg_free(ctx->cfg);
  ctx->cfg = new_cfg;
  ctx->ssa->cfg = new_cfg;

  tcc_free(ctx->ssa->block_phis);
  tcc_free(ctx->ssa->block_after);
  if (new_cfg->num_blocks == e->cur_nb) {
    ctx->ssa->block_phis = tcc_realloc(e->block_phis, sizeof(IRPhiNode *) * new_cfg->num_blocks);
    e->block_phis = NULL;
    ctx->ssa->block_after = tcc_realloc(e->block_after, sizeof(int) * new_cfg->num_blocks);
    ctx->ssa->block_after_len = new_cfg->num_blocks;
    e->block_after = NULL;
  } else {
    /* An earlier in-place fold (e.g. `1 / 0` -> TRAP) may have introduced an
     * extra block leader inside an existing block; remap phis and block_after. */
    const int nnb = new_cfg->num_blocks;
    int *in_b = tcc_malloc(sizeof(int) * (size_t)e->cur_nb);
    int *out_b = tcc_malloc(sizeof(int) * (size_t)e->cur_nb);
    for (int ob = 0; ob < e->cur_nb; ob++) {
      int s = e->block_start[ob];
      int en = e->block_end[ob];
      in_b[ob] = (s >= 0 && s < new_cfg->num_instrs) ? new_cfg->instr_to_block[s] : 0;
      out_b[ob] = (en > s && en - 1 < new_cfg->num_instrs) ? new_cfg->instr_to_block[en - 1] : in_b[ob];
    }
    IRPhiNode **nphis = tcc_mallocz(sizeof(IRPhiNode *) * (size_t)nnb);
    int *nafter = tcc_malloc(sizeof(int) * (size_t)nnb);
    for (int b = 0; b < nnb; b++)
      nafter[b] = -1;
    for (int ob = 0; ob < e->cur_nb; ob++) {
      nphis[in_b[ob]] = e->block_phis[ob];
      e->block_phis[ob] = NULL;
      int af = e->block_after[ob];
      if (af >= 0 && af < e->cur_nb)
        nafter[in_b[ob]] = out_b[af];
      for (int sub = in_b[ob] + 1; sub <= out_b[ob] && sub < nnb; sub++)
        nafter[sub] = sub - 1;
    }
    for (int b = 0; b < nnb; b++) {
      for (IRPhiNode *phi = nphis[b]; phi; phi = phi->next) {
        for (int k = 0; k < phi->num_operands; k++) {
          int op = phi->operands[k].pred_block;
          if (op >= 0 && op < e->cur_nb)
            phi->operands[k].pred_block = out_b[op];
        }
      }
    }
    ctx->ssa->block_phis = nphis;
    ctx->ssa->block_after = nafter;
    ctx->ssa->block_after_len = nnb;
    tcc_free(in_b);
    tcc_free(out_b);
  }

  {
    int next_pos = TCCIR_DECODE_VREG_TYPE(ctx->ssa->next_ssa_vreg) == TCCIR_VREG_TYPE_TEMP
                       ? TCCIR_DECODE_VREG_POSITION(ctx->ssa->next_ssa_vreg)
                       : ctx->ssa->next_ssa_vreg;
    if (ir->next_temporary_variable > next_pos)
      ctx->ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
    else
      ir->next_temporary_variable = next_pos;
  }

  tcc_ir_frame_scope_widen(ir, 0, new_end);

  edit_free_session(ctx);
  tcc_ir_ssa_opt_rebuild(ctx);

#ifdef TCC_IR_VERIFY
  if (ssa_edit_check(ctx) != 0)
    tcc_error("ssa_edit_check failed after commit");
#endif
}

/* ============================================================================
 * On-demand SSA repair (Braun et al. 2013)
 * ============================================================================ */

typedef struct RepairState {
  IRSSAOptCtx *ctx;
  const int32_t *defs;
  int n_defs;
  int32_t *val_in;       /* memoized value entering each block, -1 = unset */
  int32_t *val_out;      /* memoized value leaving each block, -1 = unset */
  uint8_t *has_local;    /* 1 if block defines one of defs[] */
  uint8_t *visiting;     /* cycle breaker for predecessor recursion */
  IRPhiNode **new_phi;   /* phi created by repair for block b */
  int orig_btype;
  uint8_t orig_ldbl;
  uint8_t orig_unsigned;
  uint8_t orig_complex;
} RepairState;

static int32_t repair_def_in_block(RepairState *rs, int b, int before_idx)
{
  int32_t best = -1;
  int best_idx = -2;
  IRCFG *cfg = rs->ctx->cfg;
  for (int k = 0; k < rs->n_defs; k++) {
    IRSSAVregInfo *vi = ssa_opt_vinfo(rs->ctx, rs->defs[k]);
    if (!vi)
      continue;
    if (vi->def_phi_block == b) {
      if (best_idx < -1) {
        best = rs->defs[k];
        best_idx = -1;
      }
    } else if (vi->def_instr >= 0 && vi->def_instr < cfg->num_instrs &&
               cfg->instr_to_block[vi->def_instr] == b) {
      if (before_idx < 0 || vi->def_instr < before_idx) {
        if (vi->def_instr > best_idx) {
          best = rs->defs[k];
          best_idx = vi->def_instr;
        }
      }
    }
  }
  return best;
}

static int32_t repair_read_pred(RepairState *rs, int b);

static int32_t repair_read_block_exit(RepairState *rs, int b)
{
  if (rs->val_out[b] >= 0)
    return rs->val_out[b];
  int32_t v = repair_read_pred(rs, b);
  if (!rs->has_local[b])
    rs->val_out[b] = v;
  return v;
}

static int repair_block_all_nops(const TCCIRState *ir, const IRBasicBlock *bb)
{
  for (int i = bb->start_idx; i < bb->end_idx; i++)
    if (ir->compact_instructions[i].op != TCCIR_OP_NOP)
      return 0;
  return 1;
}

/* Braun et al. (2013) tryRemoveTrivialPhi: when `phi` in block `b` has only
 * `phi->dest_vreg` and a single other value `same`, unlink it, replace every
 * reference to `phi->dest_vreg` in other newly-created phis and memoized
 * val_in[] / val_out[] slots with `same`, and cascade to any completed new_phi
 * that thereby became trivial itself. */
static int32_t repair_try_remove_trivial(RepairState *rs, int b)
{
  IRPhiNode *phi = rs->new_phi[b];
  if (!phi || rs->visiting[b])
    return phi ? phi->dest_vreg : -1;
  IRCFG *cfg = rs->ctx->cfg;
  int32_t pv = phi->dest_vreg;
  int32_t same = -1;
  for (int i = 0; i < phi->num_operands; i++) {
    int pb = phi->operands[i].pred_block;
    if (cfg->dom_tin && pb >= 0 && pb < cfg->num_blocks && cfg->dom_tin[pb] < 0 &&
        repair_block_all_nops(rs->ctx->ir, &cfg->blocks[pb]))
      continue;
    int32_t op = phi->operands[i].vreg;
    if (op == pv || op == same)
      continue;
    if (same >= 0)
      return pv; /* non-trivial: two distinct non-self operands */
    same = op;
  }
  if (same < 0)
    return pv;

  /* Unlink phi from block b. */
  IRPhiNode **pp = &rs->ctx->ssa->block_phis[b];
  while (*pp && *pp != phi)
    pp = &(*pp)->next;
  if (*pp == phi)
    *pp = phi->next;
  tcc_free(phi->operands);
  tcc_free(phi);
  rs->new_phi[b] = NULL;

  int nb = rs->ctx->cfg->num_blocks;
  for (int x = 0; x < nb; x++) {
    if (rs->val_in[x] == pv)
      rs->val_in[x] = same;
    if (rs->val_out[x] == pv)
      rs->val_out[x] = same;
  }
  uint8_t *touched = tcc_mallocz((size_t)nb);
  for (int ob = 0; ob < nb; ob++) {
    IRPhiNode *ophi = rs->new_phi[ob];
    if (!ophi)
      continue;
    for (int k = 0; k < ophi->num_operands; k++) {
      if (ophi->operands[k].vreg == pv) {
        ophi->operands[k].vreg = same;
        touched[ob] = 1;
      }
    }
  }
  for (int ob = 0; ob < nb; ob++) {
    if (touched[ob] && rs->new_phi[ob] && !rs->visiting[ob])
      repair_try_remove_trivial(rs, ob);
  }
  tcc_free(touched);
  return rs->val_in[b];
}

static int32_t repair_read_pred(RepairState *rs, int b)
{
  if (rs->val_in[b] >= 0)
    return rs->val_in[b];
  IRSSAOptCtx *ctx = rs->ctx;
  IRCFG *cfg = ctx->cfg;
  if (cfg->dom_tin && cfg->dom_tin[b] < 0)
    return rs->defs[0];
  IRBasicBlock *bb = &cfg->blocks[b];
  if (bb->num_preds == 0)
    return rs->defs[0];
  if (bb->num_preds == 1) {
    int32_t v = repair_read_block_exit(rs, bb->preds[0]);
    rs->val_in[b] = v;
    if (!rs->has_local[b])
      rs->val_out[b] = v;
    return v;
  }
  if (rs->new_phi[b])
    return rs->new_phi[b]->dest_vreg;

  int32_t pv = edit_alloc_temp(ctx, rs->defs[0]);
  IRPhiNode *phi = tcc_mallocz(sizeof(IRPhiNode));
  phi->dest_vreg = pv;
  phi->orig_vreg = rs->defs[0];
  phi->btype = rs->orig_btype;
  phi->ldbl = rs->orig_ldbl;
  phi->is_unsigned = rs->orig_unsigned;
  phi->is_complex = rs->orig_complex;
  phi->next = ctx->ssa->block_phis[b];
  ctx->ssa->block_phis[b] = phi;
  rs->new_phi[b] = phi;
  rs->val_in[b] = pv;
  if (!rs->has_local[b])
    rs->val_out[b] = pv;
  rs->visiting[b] = 1;

  for (int i = 0; i < bb->num_preds; i++) {
    int p = bb->preds[i];
    int32_t v = repair_read_block_exit(rs, p);
    if (phi->num_operands >= phi->cap_operands) {
      phi->cap_operands = phi->cap_operands < 4 ? 4 : phi->cap_operands * 2;
      phi->operands = tcc_realloc(phi->operands, sizeof(IRPhiOperand) * phi->cap_operands);
    }
    phi->operands[phi->num_operands].vreg = v;
    phi->operands[phi->num_operands].pred_block = p;
    phi->num_operands++;
  }
  rs->visiting[b] = 0;

  return repair_try_remove_trivial(rs, b);
}

void ssa_edit_repair_no_rebuild(IRSSAOptCtx *ctx, const int32_t *defs, int n)
{
  if (!ctx || !defs || n < 2)
    return;
  IRCFG *cfg = ctx->cfg;
  TCCIRState *ir = ctx->ir;
  if (!cfg || cfg->num_blocks == 0)
    return;
  if (!cfg->dom_tin)
    tcc_ir_cfg_compute_dominators(cfg);

  int nb = cfg->num_blocks;
  RepairState rs;
  memset(&rs, 0, sizeof(rs));
  rs.ctx = ctx;
  rs.defs = defs;
  rs.n_defs = n;
  rs.val_in = tcc_malloc(sizeof(int32_t) * nb);
  rs.val_out = tcc_malloc(sizeof(int32_t) * nb);
  rs.has_local = tcc_mallocz(nb);
  rs.visiting = tcc_mallocz(nb);
  rs.new_phi = tcc_mallocz(sizeof(IRPhiNode *) * nb);
  for (int b = 0; b < nb; b++) {
    rs.val_in[b] = -1;
    int32_t local = repair_def_in_block(&rs, b, -1);
    rs.val_out[b] = local;
    rs.has_local[b] = (local >= 0) ? 1 : 0;
  }
  /* Snapshot uses of defs[0] before mutating IR or phis. */
  IRSSAVregInfo *vi0 = ssa_opt_vinfo(ctx, defs[0]);

  rs.orig_btype = IROP_BTYPE_INT32;
  {
    int got_type = 0;
    if (vi0 && vi0->def_phi_block >= 0 && vi0->def_phi_block < nb) {
      for (IRPhiNode *p = ctx->ssa->block_phis[vi0->def_phi_block]; p; p = p->next) {
        if (p->dest_vreg == defs[0]) {
          rs.orig_btype = p->btype;
          rs.orig_ldbl = p->ldbl;
          rs.orig_unsigned = p->is_unsigned;
          rs.orig_complex = p->is_complex;
          got_type = 1;
          break;
        }
      }
    }
    if (!got_type && vi0 && vi0->def_instr >= 0 && vi0->def_instr < ir->next_instruction_index) {
      IRQuadCompact *dq = &ir->compact_instructions[vi0->def_instr];
      if (irop_config[dq->op].has_dest) {
        IROperand dop = tcc_ir_op_get_dest(ir, dq);
        rs.orig_btype = irop_get_btype(dop);
        rs.orig_ldbl = irop_ldouble_kind(dop);
        rs.orig_unsigned = dop.is_unsigned;
        rs.orig_complex = dop.is_complex;
        got_type = 1;
      }
    }
    if (!got_type) {
      IRLiveInterval *dli = tcc_ir_vreg_live_interval(ir, defs[0]);
      if (dli) {
        if (dli->is_llong)
          rs.orig_btype = IROP_BTYPE_INT64;
        else if (dli->is_double)
          rs.orig_btype = IROP_BTYPE_FLOAT64;
        else if (dli->is_float)
          rs.orig_btype = IROP_BTYPE_FLOAT32;
      }
    }
  }
  if (vi0 && vi0->use_count > 0) {
    int nu = vi0->use_count;
    IRSSAUse *uses = tcc_malloc(sizeof(IRSSAUse) * nu);
    memcpy(uses, vi0->uses, sizeof(IRSSAUse) * nu);

    for (int u = 0; u < nu; u++) {
      if (uses[u].kind == SSA_USE_PHI) {
        int blk = uses[u].idx;
        int slot = uses[u].slot;
        for (IRPhiNode *phi = ctx->ssa->block_phis[blk]; phi; phi = phi->next) {
          if (slot < phi->num_operands && phi->operands[slot].vreg == defs[0]) {
            int pred = phi->operands[slot].pred_block;
            int32_t rv = repair_read_block_exit(&rs, pred);
            if (rv != defs[0])
              phi->operands[slot].vreg = rv;
            break;
          }
        }
      } else {
        int idx = uses[u].idx;
        if (idx < 0 || idx >= cfg->num_instrs)
          continue;
        int blk = cfg->instr_to_block[idx];
        int32_t rv = repair_def_in_block(&rs, blk, idx);
        if (rv < 0)
          rv = repair_read_pred(&rs, blk);
        if (rv == defs[0])
          continue;
        IRQuadCompact *q = &ir->compact_instructions[idx];
        if (irop_config[q->op].has_src1) {
          IROperand op = tcc_ir_op_get_src1(ir, q);
          if (irop_get_vreg(op) == defs[0]) {
            irop_set_vreg(&op, rv);
            tcc_ir_op_set_src1(ir, q, op);
          }
        }
        if (irop_config[q->op].has_src2) {
          IROperand op = tcc_ir_op_get_src2(ir, q);
          if (irop_get_vreg(op) == defs[0]) {
            irop_set_vreg(&op, rv);
            tcc_ir_op_set_src2(ir, q, op);
          }
        }
        if (tcc_ir_op_has_value_slot3(q->op)) {
          IROperand op = ir->iroperand_pool[q->operand_base + 3];
          if (irop_get_vreg(op) == defs[0]) {
            irop_set_vreg(&op, rv);
            ir->iroperand_pool[q->operand_base + 3] = op;
          }
        }
        if (q->op == TCCIR_OP_STORE || q->op == TCCIR_OP_STORE_INDEXED ||
            q->op == TCCIR_OP_STORE_POSTINC) {
          IROperand op = tcc_ir_op_get_dest(ir, q);
          if ((q->op != TCCIR_OP_STORE || op.is_lval) && irop_get_vreg(op) == defs[0]) {
            irop_set_vreg(&op, rv);
            tcc_ir_op_set_dest(ir, q, op);
          }
        }
      }
    }
    tcc_free(uses);
  }

  tcc_free(rs.val_in);
  tcc_free(rs.val_out);
  tcc_free(rs.has_local);
  tcc_free(rs.visiting);
  tcc_free(rs.new_phi);
}

void ssa_edit_repair(IRSSAOptCtx *ctx, const int32_t *defs, int n)
{
  if (!ctx || !defs || n < 2 || !ctx->cfg || ctx->cfg->num_blocks == 0)
    return;
  ssa_edit_repair_no_rebuild(ctx, defs, n);
  tcc_ir_ssa_opt_rebuild(ctx);
}

/* ============================================================================
 * Checker
 * ============================================================================ */

static int check_def_dominates_use(IRCFG *cfg, IRSSAVregInfo *vi, int use_idx)
{
  if (!vi)
    return 1;
  int use_blk = cfg->instr_to_block[use_idx];
  if (vi->def_phi_block >= 0) {
    if (vi->def_phi_block == use_blk)
      return 1;
    return tcc_ir_cfg_dominates(cfg, vi->def_phi_block, use_blk);
  }
  if (vi->def_instr >= 0 && vi->def_instr < cfg->num_instrs) {
    int def_blk = cfg->instr_to_block[vi->def_instr];
    if (def_blk == use_blk)
      return vi->def_instr < use_idx;
    return tcc_ir_cfg_dominates(cfg, def_blk, use_blk);
  }
  return 1;
}

int ssa_edit_check(IRSSAOptCtx *ctx)
{
  if (!ctx || !ctx->cfg || !ctx->ssa || !ctx->ir)
    return 1;
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  IRSSAState *ssa = ctx->ssa;
  int faults = 0;

  if (!cfg->dom_tin)
    tcc_ir_cfg_compute_dominators(cfg);

  int nb = cfg->num_blocks;
  int nvr = ctx->vinfo_cap > ir->next_temporary_variable ? ctx->vinfo_cap : ir->next_temporary_variable;
  int *def_cnt = tcc_mallocz(sizeof(int) * (nvr + 1));

  /* Check phi operands match predecessors and count phi defs. */
  for (int b = 0; b < nb; b++) {
    IRBasicBlock *bb = &cfg->blocks[b];
    for (IRPhiNode *phi = ssa->block_phis[b]; phi; phi = phi->next) {
      int32_t dvr = phi->dest_vreg;
      if (dvr >= 0 && TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP) {
        int pos = TCCIR_DECODE_VREG_POSITION(dvr);
        if (pos < nvr)
          def_cnt[pos]++;
      }
      int reach_preds = 0;
      for (int j = 0; j < bb->num_preds; j++) {
        int pj = bb->preds[j];
        if (!cfg->dom_tin || (pj >= 0 && pj < nb && cfg->dom_tin[pj] >= 0))
          reach_preds++;
      }
      if (phi->num_operands != bb->num_preds && phi->num_operands != reach_preds)
        faults++;
      for (int k = 0; k < phi->num_operands; k++) {
        int p = phi->operands[k].pred_block;
        int found = 0;
        for (int j = 0; j < bb->num_preds; j++) {
          if (bb->preds[j] == p) { found = 1; break; }
        }
        if (!found)
          faults++;
      }
    }
  }

  /* Count instruction defs and check dominance of uses (in reachable blocks). */
  for (int i = 0; i < ir->next_instruction_index && i < cfg->num_instrs; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    int blk = cfg->instr_to_block[i];
    int reachable = cfg->dom_tin[blk] >= 0;
    if (ssa_opt_is_def_quad(ir, q)) {
      int32_t dvr = tcc_ir_op_dest_vreg(ir, q);
      if (dvr >= 0 && TCCIR_DECODE_VREG_TYPE(dvr) == TCCIR_VREG_TYPE_TEMP) {
        int pos = TCCIR_DECODE_VREG_POSITION(dvr);
        if (pos < nvr)
          def_cnt[pos]++;
      }
    }
    if (!reachable)
      continue;
    if (irop_config[q->op].has_src1) {
      int32_t vr = tcc_ir_op_src1_vreg(ir, q);
      if (!check_def_dominates_use(cfg, ssa_opt_vinfo(ctx, vr), i))
        faults++;
    }
    if (irop_config[q->op].has_src2) {
      int32_t vr = tcc_ir_op_src2_vreg(ir, q);
      if (!check_def_dominates_use(cfg, ssa_opt_vinfo(ctx, vr), i))
        faults++;
    }
    if (tcc_ir_op_has_value_slot3(q->op)) {
      int32_t vr = irop_get_vreg(ir->iroperand_pool[q->operand_base + 3]);
      if (!check_def_dominates_use(cfg, ssa_opt_vinfo(ctx, vr), i))
        faults++;
    }
  }

  /* Every defined TEMP must have exactly one definition. */
  for (int p = 0; p < nvr; p++) {
    if (def_cnt[p] > 1)
      faults++;
  }

  /* Verify use-def chains match freshly built chains. */
  IRSSAOptCtx fresh;
  memset(&fresh, 0, sizeof(fresh));
  tcc_ir_ssa_opt_init(&fresh, ir, ssa, cfg);
  for (int p = 0; p < ctx->vinfo_cap && p < fresh.vinfo_cap; p++) {
    if (ctx->vinfo[p].def_instr != fresh.vinfo[p].def_instr ||
        ctx->vinfo[p].def_phi_block != fresh.vinfo[p].def_phi_block ||
        ctx->vinfo[p].def_count != fresh.vinfo[p].def_count ||
        ctx->vinfo[p].use_count != fresh.vinfo[p].use_count)
      faults++;
  }
  tcc_ir_ssa_opt_free(&fresh);
  tcc_free(def_cnt);
  return faults;
}

static int ssa_cfg_block_has_succ(const IRBasicBlock *bb, int sb)
{
  for (int i = 0; i < bb->num_succs; i++)
    if (bb->succs[i] == sb)
      return 1;
  return 0;
}

static int ssa_cfg_edges_stale(TCCIRState *ir, IRCFG *cfg)
{
  if (!ir || !cfg)
    return 0;
  if (cfg->num_instrs != ir->next_instruction_index)
    return 1;
  const int nb = cfg->num_blocks;
  const int n = cfg->num_instrs;
  for (int b = 0; b < nb; b++) {
    const IRBasicBlock *bb = &cfg->blocks[b];
    int last_i = -1;
    for (int i = bb->end_idx - 1; i >= bb->start_idx; i--) {
      if (ir->compact_instructions[i].op != TCCIR_OP_NOP) {
        last_i = i;
        break;
      }
    }
    if (last_i < 0) {
      int fb = (b + 1 < nb) ? (b + 1) : -1;
      if (fb < 0 ? (bb->num_succs != 0) : (bb->num_succs != 1 || bb->succs[0] != fb))
        return 1;
      continue;
    }
    IRQuadCompact *lq = &ir->compact_instructions[last_i];
    if (lq->op == TCCIR_OP_JUMP) {
      int t = (int)tcc_ir_op_dest_imm(ir, lq);
      int tb = (t >= 0 && t < n) ? cfg->instr_to_block[t] : -1;
      if (tb >= 0 && t != cfg->blocks[tb].start_idx)
        return 1;
      if (tb < 0 ? (bb->num_succs != 0) : (bb->num_succs != 1 || bb->succs[0] != tb))
        return 1;
    } else if (lq->op == TCCIR_OP_JUMPIF) {
      int t = (int)tcc_ir_op_dest_imm(ir, lq);
      int tb = (t >= 0 && t < n) ? cfg->instr_to_block[t] : -1;
      int fb = (b + 1 < nb) ? (b + 1) : -1;
      if (tb >= 0 && t != cfg->blocks[tb].start_idx)
        return 1;
      int exp_ns = (tb >= 0) + (fb >= 0 && fb != tb);
      if (bb->num_succs != exp_ns)
        return 1;
      if (tb >= 0 && !ssa_cfg_block_has_succ(bb, tb))
        return 1;
      if (fb >= 0 && !ssa_cfg_block_has_succ(bb, fb))
        return 1;
    } else if (lq->op == TCCIR_OP_SWITCH_TABLE) {
      int tid = (int)tcc_ir_op_src2_imm(ir, lq);
      if (tid < 0 || tid >= ir->num_switch_tables)
        return 1;
      const TCCIRSwitchTable *tbl = &ir->switch_tables[tid];
      int dt = tbl->default_target;
      int db = (dt >= 0 && dt < n) ? cfg->instr_to_block[dt] : -1;
      if (db >= 0 && (dt != cfg->blocks[db].start_idx || !ssa_cfg_block_has_succ(bb, db)))
        return 1;
      for (int ti = 0; ti < tbl->num_entries; ti++) {
        int et = tbl->targets[ti];
        int eb = (et >= 0 && et < n) ? cfg->instr_to_block[et] : -1;
        if (eb >= 0 && (et != cfg->blocks[eb].start_idx || !ssa_cfg_block_has_succ(bb, eb)))
          return 1;
      }
    } else if (lq->op == TCCIR_OP_INLINE_ASM && tcc_ir_asm_goto_target(ir, lq, 0) >= 0) {
      continue;
    } else if (edit_is_hard_terminator(ir, lq)) {
      if (lq->op != TCCIR_OP_IJUMP && bb->num_succs != 0)
        return 1;
    } else {
      int fb = (b + 1 < nb) ? (b + 1) : -1;
      if (fb < 0 ? (bb->num_succs != 0) : (bb->num_succs != 1 || bb->succs[0] != fb))
        return 1;
    }
  }
  return 0;
}

/* Refresh `ctx->cfg` (keeping existing block starts/IDs) when in-place passes
 * such as `ssa:branch` or `ssa:dce` changed block terminators without updating
 * `cfg->blocks[].succs/preds`. */
int ssa_opt_refresh_cfg(IRSSAOptCtx *ctx)
{
  if (!ctx || !ctx->ir || !ctx->cfg || !ctx->ssa)
    return 0;
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  if (ir->func_has_asm_goto || cfg->label_block || !ssa_cfg_edges_stale(ir, cfg))
    return 0;

  const int old_nb = cfg->num_blocks;
  if (old_nb <= 0)
    return 0;
  int *keep = tcc_malloc(sizeof(int) * (size_t)old_nb);
  int *ends = tcc_malloc(sizeof(int) * (size_t)old_nb);
  for (int b = 0; b < old_nb; b++) {
    keep[b] = cfg->blocks[b].start_idx;
    ends[b] = cfg->blocks[b].end_idx;
  }

  IRCFG *new_cfg = tcc_ir_cfg_build_keep(ir, keep, old_nb);
  tcc_ir_cfg_compute_dominators(new_cfg);

  if (new_cfg->num_blocks != old_nb) {
    const int nnb = new_cfg->num_blocks;
    int *in_b = tcc_malloc(sizeof(int) * (size_t)old_nb);
    int *out_b = tcc_malloc(sizeof(int) * (size_t)old_nb);
    for (int ob = 0; ob < old_nb; ob++) {
      int s = keep[ob], en = ends[ob];
      in_b[ob] = (s >= 0 && s < new_cfg->num_instrs) ? new_cfg->instr_to_block[s] : 0;
      out_b[ob] = (en > s && en - 1 < new_cfg->num_instrs) ? new_cfg->instr_to_block[en - 1] : in_b[ob];
    }
    IRPhiNode **nphis = tcc_mallocz(sizeof(IRPhiNode *) * (size_t)nnb);
    for (int ob = 0; ob < old_nb; ob++)
      nphis[in_b[ob]] = ctx->ssa->block_phis[ob];
    for (int b = 0; b < nnb; b++) {
      for (IRPhiNode *phi = nphis[b]; phi; phi = phi->next) {
        for (int k = 0; k < phi->num_operands; k++) {
          int op = phi->operands[k].pred_block;
          if (op >= 0 && op < old_nb)
            phi->operands[k].pred_block = out_b[op];
        }
      }
    }
    tcc_free(ctx->ssa->block_phis);
    ctx->ssa->block_phis = nphis;
    if (ctx->ssa->block_after) {
      int *nafter = tcc_malloc(sizeof(int) * (size_t)nnb);
      for (int b = 0; b < nnb; b++)
        nafter[b] = -1;
      for (int ob = 0; ob < old_nb && ob < ctx->ssa->block_after_len; ob++) {
        int af = ctx->ssa->block_after[ob];
        if (af >= 0 && af < old_nb)
          nafter[in_b[ob]] = out_b[af];
      }
      for (int ob = 0; ob < old_nb; ob++) {
        for (int sub = in_b[ob] + 1; sub <= out_b[ob] && sub < nnb; sub++)
          nafter[sub] = sub - 1;
      }
      tcc_free(ctx->ssa->block_after);
      ctx->ssa->block_after = nafter;
      ctx->ssa->block_after_len = nnb;
    }
    tcc_free(in_b);
    tcc_free(out_b);
  }

  tcc_free(keep);
  tcc_free(ends);

  /* Drop PHI operands from edges that no longer exist (or come from unreachable
   * phantom fallthrough blocks) in `new_cfg`, and clear PHIs on dead blocks. */
  int pruned = 0;
  for (int b = 0; b < new_cfg->num_blocks; b++) {
    if (new_cfg->dom_tin && new_cfg->dom_tin[b] < 0) {
      IRPhiNode *phi = ctx->ssa->block_phis[b];
      if (phi) {
        while (phi) {
          IRPhiNode *nx = phi->next;
          tcc_free(phi->operands);
          tcc_free(phi);
          phi = nx;
        }
        ctx->ssa->block_phis[b] = NULL;
        pruned = 1;
      }
      continue;
    }
    const IRBasicBlock *bb = &new_cfg->blocks[b];
    for (IRPhiNode *phi = ctx->ssa->block_phis[b]; phi; phi = phi->next) {
      int w = 0;
      for (int k = 0; k < phi->num_operands; k++) {
        int pb = phi->operands[k].pred_block;
        int alive = 0;
        if (!new_cfg->dom_tin || (pb >= 0 && pb < new_cfg->num_blocks && new_cfg->dom_tin[pb] >= 0)) {
          for (int pi = 0; pi < bb->num_preds; pi++) {
            if (bb->preds[pi] == pb) {
              alive = 1;
              break;
            }
          }
        }
        if (alive) {
          phi->operands[w++] = phi->operands[k];
        } else {
          pruned = 1;
        }
      }
      phi->num_operands = w;
    }
  }

  tcc_ir_cfg_free(cfg);
  ctx->cfg = new_cfg;
  ctx->ssa->cfg = new_cfg;
  tcc_ir_ssa_opt_rebuild(ctx);
  if (pruned) {
    ssa_opt_phi_simplify(ctx);
    tcc_ir_ssa_opt_rebuild(ctx);
  }
  return 1;
}

int ssa_opt_is_def_quad(TCCIRState *ir, const IRQuadCompact *q)
{
  if (!irop_config[q->op].has_dest)
    return 0;
  if (q->op == TCCIR_OP_STORE_INDEXED || q->op == TCCIR_OP_STORE_POSTINC ||
      q->op == TCCIR_OP_FUNCPARAMVAL || q->op == TCCIR_OP_FUNCPARAMVOID)
    return 0;
  if (q->op == TCCIR_OP_STORE) {
    IROperand d = tcc_ir_op_get_dest(ir, (IRQuadCompact *)q);
    if (d.is_lval)
      return 0;
  }
  return 1;
}

int ssa_opt_prev_non_nop(const TCCIRState *ir, const IRBasicBlock *bb, int before)
{
  return ir_opt_prev_non_nop(ir, before, bb->start_idx);
}

int ssa_opt_last_non_nop(const TCCIRState *ir, const IRBasicBlock *bb)
{
  return ssa_opt_prev_non_nop(ir, bb, bb->end_idx);
}

int ssa_opt_block_reads_flags(const TCCIRState *ir, const IRBasicBlock *bb)
{
  for (int i = bb->start_idx; i < bb->end_idx; i++) {
    int op = ir->compact_instructions[i].op;
    if (op == TCCIR_OP_NOP)
      continue;
    return op == TCCIR_OP_JUMPIF || op == TCCIR_OP_SETIF || op == TCCIR_OP_SELECT ||
           ir_op_has(op, IR_HZ_FLAGS_READ);
  }
  return 0;
}

int ssa_opt_jump_target_block(IRSSAOptCtx *ctx, int jidx)
{
  IRCFG *cfg = ctx->cfg;
  int t = (int)tcc_ir_op_dest_imm(ctx->ir, &ctx->ir->compact_instructions[jidx]);
  if (t >= 0 && t < cfg->num_instrs)
    return cfg->instr_to_block[t];
  return -1;
}

int ssa_opt_other_succ(const IRBasicBlock *bb, int taken_blk)
{
  for (int s = 0; s < bb->num_succs; s++) {
    if (bb->succs[s] != taken_blk)
      return bb->succs[s];
  }
  return taken_blk;
}

int ssa_opt_collect_loop(TCCIRState *ir, IRCFG *cfg, int h, uint8_t *member,
                           int *work, SsaLoopInfo *out)
{
  const int nb = cfg->num_blocks;
  const IRBasicBlock *hb = &cfg->blocks[h];
  memset(out, 0, sizeof(*out));
  out->header = h;
  out->latch = -1;
  out->single_outside = -1;

  /* Callers try every block.  Most head no loop: say so before clearing
   * `member`, which means nothing when this returns 0. */
  int is_header = 0;
  for (int i = 0; i < hb->num_preds && !is_header && cfg->dom_tin[h] >= 0; i++) {
    int p = hb->preds[i];
    is_header = p >= 0 && p < nb && cfg->dom_tin[p] >= 0 && tcc_ir_cfg_dominates(cfg, h, p);
  }
  if (!is_header)
    return 0;
  memset(member, 0, (size_t)nb);

  int wp = 0;
  member[h] = 1;
  for (int i = 0; i < hb->num_preds; i++) {
    int p = hb->preds[i];
    if (p < 0 || p >= nb || cfg->dom_tin[p] < 0)
      continue;
    if (tcc_ir_cfg_dominates(cfg, h, p)) {
      out->nlatches++;
      out->latch = (out->nlatches == 1) ? p : -1;
      if (!member[p]) {
        member[p] = 1;
        work[wp++] = p;
      }
    } else {
      out->noutside++;
      out->single_outside = (out->noutside == 1) ? p : -1;
    }
  }
  if (out->nlatches == 0 || out->noutside == 0)
    return 0;

  while (wp > 0) {
    int b = work[--wp];
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int i = 0; i < bb->num_preds; i++) {
      int p = bb->preds[i];
      if (p < 0 || p >= nb || cfg->dom_tin[p] < 0)
        continue;
      if (!tcc_ir_cfg_dominates(cfg, h, p))
        return 0; /* non-header entry from outside */
      if (!member[p]) {
        member[p] = 1;
        work[wp++] = p;
      }
    }
  }

  out->is_leaf = 1;
  int real = 0;
  for (int b = 0; b < nb; b++) {
    if (!member[b])
      continue;
    const IRBasicBlock *bb = &cfg->blocks[b];
    if (b != h) {
      for (int i = 0; i < bb->num_preds; i++) {
        int p = bb->preds[i];
        if (p >= 0 && p < nb && cfg->dom_tin[p] >= 0 && !member[p])
          return 0;
      }
    }
    for (int s = 0; s < bb->num_succs; s++) {
      int sb = bb->succs[s];
      if (sb >= 0 && sb < nb && sb != h && member[sb] && tcc_ir_cfg_dominates(cfg, sb, b))
        out->is_leaf = 0;
    }
    for (int i = bb->start_idx; i < bb->end_idx; i++) {
      if (ir->compact_instructions[i].op != TCCIR_OP_NOP)
        real++;
    }
  }
  out->real_insns = real;
  return 1;
}

int ssa_opt_collect_loops(TCCIRState *ir, IRCFG *cfg, int one_entry, uint8_t *member, int *work,
                          SsaLoopInfo *loops)
{
  const int nb = cfg->num_blocks;
  uint8_t *inside = tcc_mallocz((size_t)nb); /* in a loop another block heads */
  int n = 0;
  for (int h = 0; h < nb; h++) {
    if (!ssa_opt_collect_loop(ir, cfg, h, member, work, &loops[n]) || (one_entry && loops[n].noutside != 1))
      continue;
    n++;
    for (int b = 0; b < nb; b++)
      inside[b] |= member[b] && b != h;
  }
  for (int i = 0; i < n; i++)
    loops[i].is_nested = inside[loops[i].header];
  tcc_free(inside);
  return n;
}

void ssa_edit_materialize_epilogue_void(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  const int n = ir->next_instruction_index;
  if (n <= 0 || !cfg || cfg->num_blocks <= 0)
    return;

  int need = 0;
  for (int i = 0; i < n && !need; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if ((q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF) &&
        (int)tcc_ir_op_dest_imm(ir, q) == n)
      need = 1;
  }
  if (!need) {
    int li = ssa_opt_last_non_nop(ir, &cfg->blocks[cfg->num_blocks - 1]);
    if (li >= 0 && ir->compact_instructions[li].op == TCCIR_OP_JUMPIF)
      need = 1;
  }
  if (!need)
    return;

  const int nb = cfg->num_blocks;
  unique_ptr(int) keep = tcc_malloc(sizeof(int) * (size_t)(nb + 1));
  unique_ptr(int) ends = tcc_malloc(sizeof(int) * (size_t)(nb + 1));
  for (int b = 0; b < nb; b++) {
    keep[b] = cfg->blocks[b].start_idx;
    ends[b] = cfg->blocks[b].end_idx;
  }
  keep[nb] = n;
  ends[nb] = n + 1;
  insert_instr_at(ir, n, TCCIR_OP_RETURNVOID, IROP_NONE, IROP_NONE, IROP_NONE);
  ir->compact_instructions[n].is_jump_target = 1;
  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if ((q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF) &&
        (int)tcc_ir_op_dest_imm(ir, q) > n)
      tcc_ir_op_set_dest(ir, q, irop_make_imm32(-1, n, IROP_BTYPE_INT32));
  }
  for (int t = 0; t < ir->num_switch_tables; t++) {
    TCCIRSwitchTable *tbl = &ir->switch_tables[t];
    if (tbl->default_target > n)
      tbl->default_target = n;
    for (int j = 0; j < tbl->num_entries; j++)
      if (tbl->targets[j] > n)
        tbl->targets[j] = n;
  }
  IRCFG *new_cfg = tcc_ir_cfg_build_keep(ir, keep, nb + 1);
  tcc_ir_cfg_compute_dominators(new_cfg);
  if (new_cfg->num_blocks == nb + 1) {
    ctx->ssa->block_phis = tcc_realloc(ctx->ssa->block_phis,
                                       sizeof(IRPhiNode *) * (size_t)new_cfg->num_blocks);
    ctx->ssa->block_phis[nb] = NULL;
    if (ctx->ssa->block_after && new_cfg->num_blocks > ctx->ssa->block_after_len) {
      int old_len = ctx->ssa->block_after_len;
      ctx->ssa->block_after = tcc_realloc(ctx->ssa->block_after,
                                          sizeof(int) * (size_t)new_cfg->num_blocks);
      for (int b = old_len; b < new_cfg->num_blocks; b++)
        ctx->ssa->block_after[b] = -1;
      ctx->ssa->block_after_len = new_cfg->num_blocks;
    }
  } else {
    const int nnb = new_cfg->num_blocks;
    unique_ptr(int) in_b = tcc_malloc(sizeof(int) * (size_t)nb);
    unique_ptr(int) out_b = tcc_malloc(sizeof(int) * (size_t)nb);
    for (int ob = 0; ob < nb; ob++) {
      int s = keep[ob], en = ends[ob];
      in_b[ob] = (s >= 0 && s < new_cfg->num_instrs) ? new_cfg->instr_to_block[s] : 0;
      out_b[ob] = (en > s && en - 1 < new_cfg->num_instrs) ? new_cfg->instr_to_block[en - 1] : in_b[ob];
    }
    IRPhiNode **nphis = tcc_mallocz(sizeof(IRPhiNode *) * (size_t)nnb);
    for (int ob = 0; ob < nb; ob++)
      nphis[in_b[ob]] = ctx->ssa->block_phis[ob];
    for (int b = 0; b < nnb; b++)
      for (IRPhiNode *phi = nphis[b]; phi; phi = phi->next)
        for (int k = 0; k < phi->num_operands; k++) {
          int op = phi->operands[k].pred_block;
          if (op >= 0 && op < nb)
            phi->operands[k].pred_block = out_b[op];
        }
    tcc_free(ctx->ssa->block_phis);
    ctx->ssa->block_phis = nphis;
    if (ctx->ssa->block_after) {
      int *nafter = tcc_malloc(sizeof(int) * (size_t)nnb);
      for (int b = 0; b < nnb; b++)
        nafter[b] = -1;
      for (int ob = 0; ob < nb && ob < ctx->ssa->block_after_len; ob++) {
        int af = ctx->ssa->block_after[ob];
        if (af >= 0 && af < nb)
          nafter[in_b[ob]] = out_b[af];
      }
      tcc_free(ctx->ssa->block_after);
      ctx->ssa->block_after = nafter;
      ctx->ssa->block_after_len = nnb;
    }
  }
  tcc_ir_cfg_free(cfg);
  ctx->cfg = new_cfg;
  ctx->ssa->cfg = new_cfg;
  tcc_ir_ssa_opt_rebuild(ctx);
}

int ssa_opt_cfg_has_loop(IRCFG *cfg)
{
  if (!cfg || cfg->num_blocks <= 1)
    return 0;
  if (!cfg->dom_tin)
    tcc_ir_cfg_compute_dominators(cfg);
  for (int b = 0; b < cfg->num_blocks; b++) {
    if (cfg->dom_tin[b] < 0)
      continue;
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int s = 0; s < bb->num_succs; s++) {
      int sb = bb->succs[s];
      if (sb >= 0 && sb < cfg->num_blocks && tcc_ir_cfg_dominates(cfg, sb, b))
        return 1;
    }
  }
  return 0;
}
