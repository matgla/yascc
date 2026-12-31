/*
 *  TCC IR - SSA DCE: shared helpers, core cleanups, and pass driver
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
#include "ssa_opt.h"
#include "opt_utils.h"
#include "dce_common.h"
#include "dce_passes.h"
#include <limits.h>


/* ============================================================================
 * Shared DCE Helpers
 * ============================================================================ */

int dce_instr_reads_volatile(TCCIRState *ir, IRQuadCompact *q)
{
  if (tcc_ir_instr_access_is_volatile(ir, q))
    return 1;
  if (irop_config[q->op].has_src1 && tcc_ir_operand_names_volatile_var(ir, tcc_ir_op_get_src1(ir, q)))
    return 1;
  if (irop_config[q->op].has_src2 && tcc_ir_operand_names_volatile_var(ir, tcc_ir_op_get_src2(ir, q)))
    return 1;
  return 0;
}

int sl_temp_has_live_uses(IRSSAOptCtx *ctx, int32_t vreg)
{
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vreg);
  if (!vi)
    return 1;
  TCCIRState *ir = ctx->ir;
  for (int u = 0; u < vi->use_count; u++) {
    if (vi->uses[u].kind == SSA_USE_PHI)
      return 1;
    if (ir->compact_instructions[vi->uses[u].idx].op != TCCIR_OP_NOP)
      return 1;
  }
  return 0;
}

int sl_store_byte_width(int btype)
{
  switch (btype) {
  case IROP_BTYPE_INT8:   return 1;
  case IROP_BTYPE_INT16:  return 2;
  case IROP_BTYPE_INT32:
  case IROP_BTYPE_FLOAT32: return 4;
  case IROP_BTYPE_INT64:
  case IROP_BTYPE_FLOAT64: return 8;
  default: return 0;
  }
}

int dce_has_chain_op(const TCCIRState *ir)
{
  int n = ir->next_instruction_index;
  for (int i = 0; i < n; i++) {
    int op = ir->compact_instructions[i].op;
    if (op == TCCIR_OP_SET_CHAIN || op == TCCIR_OP_INIT_CHAIN_SLOT)
      return 1;
  }
  return 0;
}

/* ============================================================================
 * Dead TEMP Worklist
 * ============================================================================ */

int dce_temp_worklist(IRSSAOptCtx *ctx)
{
  int cap = ctx->vinfo_cap;
  if (cap <= 0)
    return 0;
  int *worklist = NULL;
  int wl_count = 0;
  int changes = 0;
  TCCIRState *ir = ctx->ir;

  for (int pos = 0; pos < cap; pos++) {
    IRSSAVregInfo *vi = &ctx->vinfo[pos];
    if (vi->use_count == 0 && vi->def_instr >= 0) {
      if (!worklist)
        worklist = tcc_malloc((size_t)cap * sizeof(int));
      worklist[wl_count++] = pos;
    }
  }
  if (!worklist)
    return 0;

  while (wl_count > 0) {
    int pos = worklist[--wl_count];
    IRSSAVregInfo *vi = &ctx->vinfo[pos];

    if (vi->use_count > 0 || vi->def_instr < 0)
      continue;

    int def = vi->def_instr;
    IRQuadCompact *q = &ir->compact_instructions[def];
    if (q->op == TCCIR_OP_NOP)
      continue;
    /* Only ever delete this vreg's own definition: a stale def_instr must not
     * take an unrelated instruction with it. */
    if (!irop_config[q->op].has_dest ||
        tcc_ir_op_dest_vreg(ir, q) != TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, pos))
      continue;
    /* A volatile READ is a mandated access even when nothing uses the value:
     * `*p;` and `(void)REG;` are the read-to-clear MMIO idiom. */
    if (tcc_ir_instr_access_is_volatile(ir, q))
      continue;
    if (ssa_opt_has_side_effects(q->op)) {
      /* A non-lval STORE dest is the value-def encoding `T = expr`: no memory write. */
      int killable = 0;
      if (q->op == TCCIR_OP_STORE) {
        IROperand d = tcc_ir_op_get_dest(ir, q);
        if (!d.is_lval)
          killable = 1;
      }
      if (q->op == TCCIR_OP_FUNCCALLVAL) {
        Sym *callee = tcc_ir_op_src1_sym(ir, q);
        const char *name = ir_opt_helper_table_name(callee);
        if (name && (tcc_ir_is_pure_aeabi(name) || ir_opt_is_pure_helper_name(name) ||
                     ir_opt_is_readonly_str_helper_name(name)))
          killable = 1;
      }
      if (!killable)
        continue;
    }

    IROperand src_ops[3];
    int nops = dce_collect_src_ops(ir, q, src_ops);

    ssa_opt_nop_instr(ctx, def);
    vi->def_instr = -1;
    changes++;

    for (int k = 0; k < nops; k++) {
      int32_t svr = irop_get_vreg(src_ops[k]);
      IRSSAVregInfo *ovi = ssa_opt_vinfo(ctx, svr);
      if (ovi && ovi->use_count == 0 && ovi->def_instr >= 0) {
        if (wl_count < cap)
          worklist[wl_count++] = TCCIR_DECODE_VREG_POSITION(svr);
      }
    }
  }

  tcc_free(worklist);
  return changes;
}

/* ============================================================================
 * Unreachable Instructions
 * ============================================================================ */

int dce_unreachable(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  int n = ir->next_instruction_index;
  if (n == 0)
    return 0;

  /* IJUMP targets are runtime-computed; reachability can't be proven. */
  for (int i = 0; i < n; i++)
    if (ir->compact_instructions[i].op == TCCIR_OP_IJUMP)
      return 0;
  /* This instruction worklist does not enumerate the CFG's asm-goto or label-address edges. */
  if (ir->func_has_asm_goto || ir->func_has_label_addr)
    return 0;

  /* Fast linear check: if no instruction before the last live op can stop
   * fall-through, every live op is reachable from 0 without allocating a BFS. */
  int last_real = n - 1;
  while (last_real >= 0 && ir->compact_instructions[last_real].op == TCCIR_OP_NOP)
    last_real--;
  if (last_real <= 0)
    return 0;
  int may_break_fallthrough = 0;
  for (int i = 0; i < last_real; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    switch (q->op) {
    case TCCIR_OP_JUMP:
    case TCCIR_OP_SWITCH_TABLE:
    case TCCIR_OP_RETURNVALUE:
    case TCCIR_OP_RETURNVOID:
    case TCCIR_OP_TRAP:
      may_break_fallthrough = 1;
      break;
    case TCCIR_OP_FUNCCALLVAL:
    case TCCIR_OP_FUNCCALLVOID:
      if (tcc_ir_callee_is_noreturn(tcc_ir_op_src1_sym(ir, q)))
        may_break_fallthrough = 1;
      break;
    default:
      break;
    }
    if (may_break_fallthrough)
      break;
  }
  if (!may_break_fallthrough)
    return 0;

  uint8_t *reach = tcc_mallocz((n + 7) / 8);
  int *wl = tcc_malloc(n * sizeof(int));
  IrReachWorklist rw = {reach, wl, 0, 0, n};

  ir_opt_reach_mark(&rw, 0);
  while (rw.head < rw.tail) {
    int i = wl[rw.head++];
    IRQuadCompact *q = &ir->compact_instructions[i];
    switch (q->op) {
    case TCCIR_OP_JUMP:
      ir_opt_reach_mark(&rw, (int)tcc_ir_op_dest_u_imm32(ir, q));
      break;
    case TCCIR_OP_JUMPIF:
      ir_opt_reach_mark(&rw, (int)tcc_ir_op_dest_u_imm32(ir, q));
      ir_opt_reach_mark(&rw, i + 1);
      break;
    case TCCIR_OP_SWITCH_TABLE: {
      int tid = (int)tcc_ir_op_src2_imm(ir, q);
      if (tid >= 0 && tid < ir->num_switch_tables) {
        TCCIRSwitchTable *t = &ir->switch_tables[tid];
        for (int j = 0; j < t->num_entries; j++)
          ir_opt_reach_mark(&rw, t->targets[j]);
        ir_opt_reach_mark(&rw, t->default_target);
      }
      break;
    }
    case TCCIR_OP_RETURNVALUE:
    case TCCIR_OP_RETURNVOID:
    case TCCIR_OP_TRAP:
      break;
    case TCCIR_OP_FUNCCALLVAL:
    case TCCIR_OP_FUNCCALLVOID: {
      Sym *callee = tcc_ir_op_src1_sym(ir, q);
      if (!tcc_ir_callee_is_noreturn(callee))
        ir_opt_reach_mark(&rw, i + 1);
      break;
    }
    default:
      ir_opt_reach_mark(&rw, i + 1);
      break;
    }
  }

  int changes = 0;
  for (int i = 0; i < n; i++) {
    if (reach[i / 8] & (1 << (i % 8)))
      continue;
    if (ir->compact_instructions[i].op == TCCIR_OP_NOP)
      continue;
    ssa_opt_nop_instr(ctx, i);
    changes++;
  }
  tcc_free(reach);
  tcc_free(wl);
  return changes;
}

/* ============================================================================
 * Orphaned Call Params
 * ============================================================================ */

int dce_orphan_params(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  int n = ir->next_instruction_index;
  int max_cid = 0, saw_param = 0;
  for (int i = 0; i < n; i++) {
    int op = ir->compact_instructions[i].op;
    if (op != TCCIR_OP_FUNCPARAMVAL && op != TCCIR_OP_FUNCPARAMVOID &&
        op != TCCIR_OP_FUNCCALLVAL && op != TCCIR_OP_FUNCCALLVOID)
      continue;
    if (op == TCCIR_OP_FUNCPARAMVAL || op == TCCIR_OP_FUNCPARAMVOID)
      saw_param = 1;
    int cid = TCCIR_DECODE_CALL_ID((int32_t)tcc_ir_op_src2_imm(ir, &ir->compact_instructions[i]));
    if (cid > max_cid)
      max_cid = cid;
  }
  if (!saw_param || max_cid <= 0)
    return 0;

  int nbytes = (max_cid / 8) + 1;
  uint8_t *has_call = tcc_mallocz(nbytes);
  for (int i = 0; i < n; i++) {
    int op = ir->compact_instructions[i].op;
    if (op != TCCIR_OP_FUNCCALLVAL && op != TCCIR_OP_FUNCCALLVOID)
      continue;
    int cid = TCCIR_DECODE_CALL_ID((int32_t)tcc_ir_op_src2_imm(ir, &ir->compact_instructions[i]));
    if (cid >= 0 && cid <= max_cid)
      has_call[cid / 8] |= (uint8_t)(1 << (cid % 8));
  }

  int changes = 0;
  for (int i = 0; i < n; i++) {
    int op = ir->compact_instructions[i].op;
    if (op != TCCIR_OP_FUNCPARAMVAL && op != TCCIR_OP_FUNCPARAMVOID)
      continue;
    int cid = TCCIR_DECODE_CALL_ID((int32_t)tcc_ir_op_src2_imm(ir, &ir->compact_instructions[i]));
    if (cid < 0 || cid > max_cid ||
        !(has_call[cid / 8] & (1 << (cid % 8)))) {
      ssa_opt_nop_instr(ctx, i);
      changes++;
    }
  }
  tcc_free(has_call);
  return changes;
}

/* ============================================================================
 * Return-Path Frame-Store Elimination
 * ============================================================================ */

/* VAR/PARAM vregs share storage with their home slot, so a store through a taken
 * address redefines what the vreg read observes (pr85095). */
static int dce_ret_op_is_pure_read(TCCIRState *ir, IROperand op)
{
  (void)ir;
  if (op.is_lval)
    return 0;
  if (op.tag != IROP_TAG_VREG)
    return 1;
  int32_t vr = irop_get_vreg(op);
  return vr < 0 || TCCIR_DECODE_VREG_TYPE(vr) == TCCIR_VREG_TYPE_TEMP;
}

/* The frame dies at return, so even an escaped address cannot legally read it. */
int dce_ret_path_frame_store(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  int n = ir->next_instruction_index;
  int changes = 0;

  /* A nested function's frame store may resolve to the parent's live frame (pr22061-3). */
  if (ir->has_static_chain || dce_has_chain_op(ir))
    return 0;

  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op != TCCIR_OP_STORE)
      continue;
    IROperand dest = tcc_ir_op_get_dest(ir, q);
    if (!dest.is_lval || irop_is_llocal(dest))
      continue;
    int frame_slot = 0;
    if (irop_is_local(dest) && irop_get_vreg(dest) < 0) {
      frame_slot = 1;
    } else if (!irop_is_local(dest) && !irop_is_sym(dest) && dest.tag == IROP_TAG_VREG) {
      int32_t pvr = irop_get_vreg(dest);
      if (pvr >= 0 && TCCIR_DECODE_VREG_TYPE(pvr) == TCCIR_VREG_TYPE_TEMP &&
          ssa_opt_resolve_lea_stackloc(ctx, pvr) != INT_MIN)
        frame_slot = 1;
    }
    if (!frame_slot)
      continue;

    int dead = 0;
    for (int j = i + 1; j < n; j++) {
      IRQuadCompact *jq = &ir->compact_instructions[j];
      if (jq->op == TCCIR_OP_NOP)
        continue;
      if (jq->op == TCCIR_OP_RETURNVOID) {
        dead = 1;
        break;
      }
      if (jq->op == TCCIR_OP_RETURNVALUE) {
        dead = dce_ret_op_is_pure_read(ir, tcc_ir_op_get_src1(ir, jq));
        break;
      }
      if (ssa_opt_has_side_effects(jq->op) || jq->op == TCCIR_OP_LOAD ||
          jq->op == TCCIR_OP_LOAD_INDEXED || jq->op == TCCIR_OP_LOAD_POSTINC ||
          jq->op == TCCIR_OP_SELECT)
        break;
      IROperand src_ops[3];
      int nops = dce_collect_src_ops(ir, jq, src_ops);
      int impure = 0;
      for (int k = 0; k < nops; k++) {
        if (!dce_ret_op_is_pure_read(ir, src_ops[k])) {
          impure = 1;
          break;
        }
      }
      if (impure)
        break;
    }
    if (dead && !dce_instr_reads_volatile(ir, q)) {
      ssa_opt_nop_instr(ctx, i);
      changes++;
    }
  }
  return changes;
}

/* ============================================================================
 * Result-less Pure Helper Calls
 * ============================================================================ */

/* A call to a pure runtime helper (`__aeabi_dadd`, ...) whose result was never
 * named -- call_result turned `T <- CALL` into a void call once T lost its
 * uses -- computes nothing anyone reads.  dce_temp_worklist only sees calls
 * that still define a temp. */
static int dce_pure_void_calls(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  int changes = 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op != TCCIR_OP_FUNCCALLVOID)
      continue;
    Sym *callee = tcc_ir_op_src1_sym(ir, q);
    const char *name = callee ? ir_opt_helper_table_name(callee) : NULL;
    if (!name || !(tcc_ir_is_pure_aeabi(name) || ir_opt_is_pure_helper_name(name)))
      continue;
    ssa_opt_nop_instr(ctx, i);
    changes++;
  }
  return changes;
}

/* ============================================================================
 * Pass Driver
 * ============================================================================ */

int ssa_opt_dce_light(IRSSAOptCtx *ctx)
{
  if (tcc_ir_opt_pass_disabled("ssa:dce"))
    return 0;
  int changes = dce_unreachable(ctx);
  changes += dce_temp_worklist(ctx);
  return changes;
}

int ssa_opt_dce(IRSSAOptCtx *ctx)
{
  int changes = 0;

  changes += dce_temp_worklist(ctx);
  changes += dce_unreachable(ctx);
  if (tcc_state && TCC_OPT(tcc_state, optimize) >= 1) {
    TCCIRState *ir = ctx->ir;
    const int n = ir->next_instruction_index;
    int has_store = 0, has_call = 0, has_vla = 0, has_backedge = 0;
    for (int i = 0; i < n; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      switch (q->op) {
      case TCCIR_OP_STORE:
      case TCCIR_OP_STORE_INDEXED:
      case TCCIR_OP_STORE_POSTINC:
      case TCCIR_OP_BLOCK_COPY:
        has_store = 1;
        break;
      case TCCIR_OP_FUNCCALLVAL:
      case TCCIR_OP_FUNCCALLVOID:
      case TCCIR_OP_FUNCPARAMVAL:
      case TCCIR_OP_FUNCPARAMVOID:
        has_call = 1;
        break;
      case TCCIR_OP_VLA_ALLOC:
      case TCCIR_OP_VLA_SP_SAVE:
      case TCCIR_OP_VLA_SP_RESTORE:
        has_vla = 1;
        break;
      case TCCIR_OP_JUMP:
      case TCCIR_OP_JUMPIF:
        if ((int)tcc_ir_op_dest_imm(ir, q) <= i)
          has_backedge = 1;
        break;
      default:
        break;
      }
    }

    const int run_heavy_dse = !ctx->uds_done;
    ctx->uds_done = 1;
    int need_rebuild = 0;
    if (has_backedge)
      need_rebuild += dce_dead_pre_inf(ctx);
    if (has_vla)
      need_rebuild += dce_vla_passes(ctx);
    if (has_store && (ir->next_local_variable > 0 || ir->next_parameter > 0)) {
      int inner;
      do {
        inner = 0;
        inner += dce_dead_var_stores(ctx);
        if (inner)
          inner += dce_temp_worklist(ctx);
        need_rebuild += inner;
      } while (inner > 0);
    }
    if (run_heavy_dse && (has_store || has_call)) {
      int uds = dce_unified_dead_stores(ctx);
      changes += uds;
      if (uds > 0 && has_vla)
        need_rebuild += dce_vla_passes(ctx);
    }
    if (run_heavy_dse && has_store) {
      need_rebuild += dce_dead_overwrite_stores(ctx);
      if (!tcc_ir_opt_pass_disabled("ssa:dce:global_store"))
        need_rebuild += dce_dead_global_stores(ctx);
    }
    if (has_call) {
      if (!tcc_ir_opt_pass_disabled("ssa:dce:pure_void_call"))
        need_rebuild += dce_pure_void_calls(ctx);
      if (!tcc_ir_opt_pass_disabled("ssa:dce:orphan_params"))
        need_rebuild += dce_orphan_params(ctx);
    }
    if (run_heavy_dse && has_store) {
      need_rebuild += dce_dead_stackloc_stores(ctx);
      if (!tcc_ir_opt_pass_disabled("ssa:dce:ret_store"))
        need_rebuild += dce_ret_path_frame_store(ctx);
    }
    if (run_heavy_dse && (ir->next_local_variable > 0 || ir->next_parameter > 0) &&
        !tcc_ir_opt_pass_disabled("ssa:dce:var_live")) {
      int vl = dce_var_liveness(ctx);
      if (vl)
        need_rebuild += vl + dce_temp_worklist(ctx);
    }
    changes += need_rebuild;
    if (need_rebuild > 0) {
      ssa_opt_rebuild_uses(ctx);
      changes += dce_temp_worklist(ctx);
    }
    if (changes > 0 && has_call) {
      int cr = dce_call_result(ctx);
      if (cr > 0) {
        changes += cr;
        int c2 = 0;
        if (!tcc_ir_opt_pass_disabled("ssa:dce:pure_void_call"))
          c2 += dce_pure_void_calls(ctx);
        if (!tcc_ir_opt_pass_disabled("ssa:dce:orphan_params"))
          c2 += dce_orphan_params(ctx);
        if (c2 > 0)
          ssa_opt_rebuild_uses(ctx);
        changes += c2 + dce_temp_worklist(ctx);
      }
    }
    if (!tcc_ir_opt_pass_disabled("ssa:dce:phi_cycles"))
      changes += dce_dead_phi_cycles(ctx);
    if (run_heavy_dse && ctx->ssa)
      ctx->ssa->uds_ran_gen = ctx->ssa->run_gen + (changes > 0 ? 1u : 0u);
  }

  return changes;
}
