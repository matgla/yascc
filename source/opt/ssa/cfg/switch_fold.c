/*
 *  TCC IR - SSA constant-selector switch folding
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

/* `switch (7)` on a compile-time constant was dispatched at run time.
 *
 * Nothing in the pipeline looked at a SWITCH_TABLE's selector.  SCCP happily
 * propagated the constant into it and stopped there, so the switch survived to
 * ir/regalloc.c, where switch_to_data turned it into a `.rodata` value table
 * plus an indexed load -- a table lookup with a constant index -- and inside a
 * loop, where the case bodies are not the uniform shape switch_to_data wants,
 * it stayed a full PC-relative indirect jump executed on every iteration.
 * bench_switch pays ~30 instructions a trip for a `switch (i)` on `int i = 7`;
 * gcc -O2 emits five instructions for the whole function.
 *
 * Picking the arm is the entire transform: the selector indexes the table the
 * frontend already built, the SWITCH_TABLE becomes an unconditional JUMP, and
 * the dying edges' phi operands go with it.  ssa:dce then drops the arms the
 * jump no longer reaches, which is what lets ssa:dead_loop see a pure body and
 * delete the loop around it.
 */

#define USING_GLOBALS
#include "ir.h"
#include "ssa_opt.h"
#include "opt/ssa/ssa_opt_helpers.h"

/* Successor blocks whose edge from `from_block` dies, minus the one we keep. */
static void sf_drop_dead_edges(IRSSAOptCtx *ctx, const TCCIRSwitchTable *table,
                               int from_block, int keep_block)
{
  IRCFG *cfg = ctx->cfg;

  for (int k = 0; k <= table->num_entries; k++) {
    int target = (k == table->num_entries) ? table->default_target : table->targets[k];
    if (target < 0 || target >= cfg->num_instrs)
      continue;
    int sb = cfg->instr_to_block[target];
    if (sb < 0 || sb == keep_block)
      continue;
    /* Idempotent: a block reached by several cases is dropped once. */
    ssa_drop_phi_edge(ctx, from_block, sb);
  }
}

static int32_t sf_phi_operand_from(const IRPhiNode *phi, int pred)
{
  for (int i = 0; i < phi->num_operands; i++)
    if (phi->operands[i].pred_block == pred)
      return phi->operands[i].vreg;
  return -2;
}

/* Follow NOPs and unconditional JUMPs from `start` entered from `from_block`,
 * refusing intermediate blocks that carry PHIs; *out_pred is the predecessor
 * entering the final settled instruction's block. */
static int sf_resolve_chain(IRSSAOptCtx *ctx, int from_block, int start,
                            int *out_pred, uint8_t *visited)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  int n = ir->next_instruction_index;
  int cur = start;
  int pred = from_block;

  while (cur >= 0 && cur < n && cur < cfg->num_instrs) {
    if (visited[cur])
      return -1;
    visited[cur] = 1;
    int cb = cfg->instr_to_block[cur];
    if (cb < 0)
      return -1;
    IRQuadCompact *q = &ir->compact_instructions[cur];
    if (q->op == TCCIR_OP_NOP) {
      if (cur + 1 >= n || cur + 1 >= cfg->num_instrs)
        return -1;
      int nb = cfg->instr_to_block[cur + 1];
      if (nb != cb) {
        if (ctx->ssa->block_phis[cb])
          return -1;
        pred = cb;
      }
      cur++;
      continue;
    }
    if (q->op == TCCIR_OP_JUMP) {
      if (ctx->ssa->block_phis[cb])
        return -1;
      pred = cb;
      cur = (int)tcc_ir_op_dest_imm(ir, q);
      continue;
    }
    *out_pred = pred;
    return cur;
  }
  return -1;
}

static int sf_ret_class(int bt)
{
  if (bt == IROP_BTYPE_FLOAT32)
    return 1;
  if (bt == IROP_BTYPE_FLOAT64)
    return 2;
  if (bt == IROP_BTYPE_INT64)
    return 3;
  return 0;
}

/* True when `va` and `vb` are the same SSA vreg or both single-def ASSIGNs of
 * the identical immediate constant. */
static int sf_phi_vals_equiv(IRSSAOptCtx *ctx, int32_t va, int32_t vb)
{
  if (va < 0 || vb < 0)
    return 0;
  if (va == vb)
    return 1;
  TCCIRState *ir = ctx->ir;
  IRSSAVregInfo *ia = ssa_opt_vinfo(ctx, va);
  IRSSAVregInfo *ib = ssa_opt_vinfo(ctx, vb);
  if (!ia || !ib || ssa_opt_def_total(ia) != 1 || ssa_opt_def_total(ib) != 1 ||
      ia->def_instr < 0 || ib->def_instr < 0)
    return 0;
  IRQuadCompact *qa = &ir->compact_instructions[ia->def_instr];
  IRQuadCompact *qb = &ir->compact_instructions[ib->def_instr];
  if (qa->op != TCCIR_OP_ASSIGN || qb->op != TCCIR_OP_ASSIGN)
    return 0;
  IROperand sa = tcc_ir_op_get_src1(ir, qa);
  IROperand sb = tcc_ir_op_get_src1(ir, qb);
  if (sa.tag != sb.tag || sa.is_lval || sb.is_lval ||
      sf_ret_class(sa.btype) != sf_ret_class(sb.btype))
    return 0;
  if (sa.tag == IROP_TAG_IMM32)
    return sa.u.imm32 == sb.u.imm32;
  return 0;
}

/* Same exit effect: equal index (with matching PHI inputs when the settled
 * block carries PHIs), both RETURNVOID, or both RETURNVALUE with identical
 * immediate / SSA value. */
static int sf_endpoints_equiv(IRSSAOptCtx *ctx, int a, int pred_a, int b, int pred_b)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  int n = ir->next_instruction_index;
  if (a < 0 || a >= n || b < 0 || b >= n || a >= cfg->num_instrs || b >= cfg->num_instrs)
    return 0;
  if (a == b) {
    int eb = cfg->instr_to_block[a];
    if (eb < 0)
      return 0;
    for (IRPhiNode *phi = ctx->ssa->block_phis[eb]; phi; phi = phi->next) {
      int32_t va = sf_phi_operand_from(phi, pred_a);
      int32_t vb = sf_phi_operand_from(phi, pred_b);
      if (va == -2 || vb == -2 || !sf_phi_vals_equiv(ctx, va, vb))
        return 0;
    }
    return 1;
  }
  int ba = cfg->instr_to_block[a], bb = cfg->instr_to_block[b];
  if (ba < 0 || bb < 0 || ctx->ssa->block_phis[ba] || ctx->ssa->block_phis[bb])
    return 0;
  IRQuadCompact *qa = &ir->compact_instructions[a];
  IRQuadCompact *qb = &ir->compact_instructions[b];
  if (qa->op != qb->op)
    return 0;
  if (qa->op == TCCIR_OP_RETURNVOID)
    return 1;
  if (qa->op != TCCIR_OP_RETURNVALUE)
    return 0;
  IROperand sa = tcc_ir_op_get_src1(ir, qa);
  IROperand sb = tcc_ir_op_get_src1(ir, qb);
  if (sa.tag != sb.tag || sa.is_lval != sb.is_lval ||
      sf_ret_class(sa.btype) != sf_ret_class(sb.btype))
    return 0;
  if (sa.tag == IROP_TAG_IMM32)
    return sa.u.imm32 == sb.u.imm32;
  if (sa.tag == IROP_TAG_VREG && !sa.is_lval)
    return irop_get_vreg(sa) >= 0 && irop_get_vreg(sa) == irop_get_vreg(sb);
  return 0;
}

int ssa_opt_switch_fold(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  if (!cfg || !ctx->ssa || ir->num_switch_tables == 0)
    return 0;

  int n = ir->next_instruction_index;
  int changes = 0;
  uint8_t *visited = NULL;

  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op != TCCIR_OP_SWITCH_TABLE)
      continue;

    int table_id = (int)tcc_ir_op_src2_imm(ir, q);
    if (table_id < 0 || table_id >= ir->num_switch_tables)
      continue;
    TCCIRSwitchTable *table = &ir->switch_tables[table_id];
    if (!table->targets || table->num_entries <= 0)
      continue;

    int from_block = (i < cfg->num_instrs) ? cfg->instr_to_block[i] : -1;
    if (from_block < 0)
      continue;

    IROperand sel = tcc_ir_op_get_src1(ir, q);
    int target = -1;

    if (!sel.is_lval && irop_is_immediate(sel)) {
      if (table->max_val - table->min_val + 1 != table->num_entries)
        continue;
      int64_t idx = irop_get_imm64_ex(ir, sel);
      target = (idx >= 0 && idx < table->num_entries)
                   ? table->targets[(int)idx]
                   : table->default_target;
    } else if (!tcc_ir_opt_pass_disabled("switch_collapse") &&
               (!tcc_state || TCC_OPT(tcc_state, opt_const_prop))) {
      if (!visited)
        visited = tcc_mallocz((size_t)n);
      memset(visited, 0, (size_t)n);
      int common_pred = -1;
      int common = sf_resolve_chain(ctx, from_block, table->default_target, &common_pred, visited);
      if (common < 0)
        continue;
      int uniform = 1;
      for (int k = 0; k < table->num_entries; k++) {
        memset(visited, 0, (size_t)n);
        int pk = -1;
        int r = sf_resolve_chain(ctx, from_block, table->targets[k], &pk, visited);
        if (r < 0 || !sf_endpoints_equiv(ctx, r, pk, common, common_pred)) {
          uniform = 0;
          break;
        }
      }
      if (!uniform)
        continue;
      target = table->default_target;
    } else {
      continue;
    }

    if (target < 0 || target >= n || target >= cfg->num_instrs)
      continue;
    int keep_block = cfg->instr_to_block[target];
    if (keep_block < 0)
      continue;

    if (!irop_is_immediate(sel) && !irop_is_sym(sel)) {
      IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, irop_get_vreg(sel));
      if (vi)
        ssa_opt_remove_use_instr(vi, i);
    }
    sf_drop_dead_edges(ctx, table, from_block, keep_block);

    IROperand jdest = irop_make_imm32(-1, target, IROP_BTYPE_INT32);
    int pool_base = tcc_ir_iroperand_pool_add(ir, jdest);
    q->op = TCCIR_OP_JUMP;
    q->operand_base = pool_base;
    changes++;
  }

  tcc_free(visited);
  if (changes > 0)
    changes += ssa_opt_prune_unreachable_phis(ctx);
  return changes;
}
