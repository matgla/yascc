/*
 *  TCC IR - SSA loop: first-iteration exit elimination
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

#include "ir.h"
#include "ssa_opt.h"
#include "opt_utils.h"
#include "iv.h"

typedef enum {
  LD_UNKNOWN = 0,
  LD_CONST,
  LD_LEA_VAR,
} LdKind;

typedef struct {
  LdKind  kind;
  int64_t value;
  int     target; /* LD_LEA_VAR: VAR position */
} LdInfo;

typedef struct {
  LdInfo  *var_state;
  int      nvars;
  LdInfo  *tmp_state;
  int      ntmps;
  uint8_t *var_addrtaken;
} LdState;

#define SSA_FIRST_ITER_EXIT_MAX_PASSES 4
#define FIE_EXIT_TEST_LOOKAHEAD        6
#define LD_TOK_EQ                      0x94
#define LD_TOK_NE                      0x95

static void ld_state_init(LdState *st, IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  st->nvars = ir->next_local_variable > 64 ? ir->next_local_variable + 1 : 64;
  int nt = ctx->vinfo_cap > ir->next_temporary_variable ? ctx->vinfo_cap : ir->next_temporary_variable;
  st->ntmps = nt > 64 ? nt + 1 : 64;
  st->var_state = tcc_mallocz(sizeof(LdInfo) * (size_t)st->nvars);
  st->tmp_state = tcc_mallocz(sizeof(LdInfo) * (size_t)st->ntmps);
  st->var_addrtaken = tcc_mallocz((size_t)((st->nvars + 7) / 8));
  for (int v = 0; v < ir->next_local_variable && v < st->nvars; v++) {
    if (tcc_ir_vreg_flag_addrtaken_get(ir, TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_VAR, v)))
      st->var_addrtaken[v / 8] |= (uint8_t)(1u << (v % 8));
  }
}

static void ld_state_free(LdState *st)
{
  tcc_free(st->var_state);
  tcc_free(st->tmp_state);
  tcc_free(st->var_addrtaken);
}

static void ld_clear_all_addrtaken(LdState *st)
{
  for (int v = 0; v < st->nvars; v++) {
    if (st->var_addrtaken[v / 8] & (1u << (v % 8)))
      st->var_state[v] = (LdInfo){0};
  }
}

static int ld_decode_vreg_id(int32_t vr, int *out_kind, int *out_pos)
{
  if (vr < 0)
    return 0;
  int kind = TCCIR_DECODE_VREG_TYPE(vr);
  int pos  = TCCIR_DECODE_VREG_POSITION(vr);
  if (kind != TCCIR_VREG_TYPE_VAR && kind != TCCIR_VREG_TYPE_TEMP)
    return 0;
  *out_kind = kind;
  *out_pos  = pos;
  return 1;
}

static int ld_decode_vreg(IROperand op, int *out_kind, int *out_pos)
{
  return ld_decode_vreg_id(irop_get_vreg(op), out_kind, out_pos);
}

static LdInfo *ld_slot(LdState *st, int kind, int pos)
{
  if (pos < 0)
    return NULL;
  if (kind == TCCIR_VREG_TYPE_VAR && pos < st->nvars)
    return &st->var_state[pos];
  if (kind == TCCIR_VREG_TYPE_TEMP && pos < st->ntmps)
    return &st->tmp_state[pos];
  return NULL;
}

static int ld_covers_var(TCCIRState *ir, IROperand op, int pos)
{
  IRLiveInterval *li = tcc_ir_try_get_live_interval(ir, TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_VAR, pos));
  const int wide = li && (li->is_llong || li->is_double);
  return irop_get_btype(op) == (wide ? IROP_BTYPE_INT64 : IROP_BTYPE_INT32);
}

static int ld_resolve(TCCIRState *ir, LdState *st, IROperand op, LdInfo *out)
{
  if (irop_is_immediate(op)) {
    *out = (LdInfo){.kind = LD_CONST, .value = irop_get_imm64_ex(ir, op)};
    return 1;
  }

  int tag = irop_get_tag(op);
  if (tag == IROP_TAG_STACKOFF) {
    int kind, pos;
    if (!ld_decode_vreg(op, &kind, &pos) || kind != TCCIR_VREG_TYPE_VAR || pos >= st->nvars)
      return 0;
    if (!op.is_lval) {
      st->var_addrtaken[pos / 8] |= (uint8_t)(1u << (pos % 8));
      *out = (LdInfo){.kind = LD_LEA_VAR, .target = pos};
      return 1;
    }
    if (!ld_covers_var(ir, op, pos))
      return 0;
    *out = st->var_state[pos];
    return out->kind != LD_UNKNOWN;
  }

  int kind, pos;
  if (!ld_decode_vreg(op, &kind, &pos))
    return 0;
  LdInfo *slot = ld_slot(st, kind, pos);
  if (!slot)
    return 0;

  if (!op.is_lval) {
    *out = *slot;
    return out->kind != LD_UNKNOWN;
  }

  if (slot->kind != LD_LEA_VAR || slot->target < 0 || slot->target >= st->nvars ||
      !ld_covers_var(ir, op, slot->target))
    return 0;
  *out = st->var_state[slot->target];
  return out->kind != LD_UNKNOWN;
}

static int ld_step(TCCIRState *ir, LdState *st, IRQuadCompact *q)
{
  int op = q->op;
  if (op == TCCIR_OP_NOP)
    return 1;

  if (irop_config[op].has_dest &&
      tcc_ir_operand_names_volatile_var(ir, tcc_ir_op_get_dest(ir, q))) {
    int kind, pos;
    if (ld_decode_vreg(tcc_ir_op_get_dest(ir, q), &kind, &pos)) {
      LdInfo *slot = ld_slot(st, kind, pos);
      if (slot)
        *slot = (LdInfo){0};
    }
    return 1;
  }

  switch (op) {
  case TCCIR_OP_JUMP:
  case TCCIR_OP_JUMPIF:
  case TCCIR_OP_IJUMP:
  case TCCIR_OP_SWITCH_TABLE:
  case TCCIR_OP_RETURNVOID:
  case TCCIR_OP_RETURNVALUE:
  case TCCIR_OP_TRAP:
    return 0;

  case TCCIR_OP_FUNCCALLVAL:
  case TCCIR_OP_FUNCCALLVOID:
  case TCCIR_OP_VLA_ALLOC:
  case TCCIR_OP_VLA_SP_SAVE:
  case TCCIR_OP_VLA_SP_RESTORE:
  case TCCIR_OP_INLINE_ASM:
  case TCCIR_OP_SETJMP:
  case TCCIR_OP_LONGJMP:
  case TCCIR_OP_NL_SETJMP:
  case TCCIR_OP_NL_LONGJMP:
  case TCCIR_OP_BUILTIN_APPLY:
  case TCCIR_OP_BUILTIN_APPLY_ARGS:
  case TCCIR_OP_BUILTIN_RETURN:
    ld_clear_all_addrtaken(st);
    if (irop_config[op].has_dest) {
      int kind, pos;
      if (ld_decode_vreg(tcc_ir_op_get_dest(ir, q), &kind, &pos)) {
        LdInfo *s = ld_slot(st, kind, pos);
        if (s)
          *s = (LdInfo){0};
      }
    }
    return 1;

  case TCCIR_OP_LEA: {
    IROperand dest = tcc_ir_op_get_dest(ir, q);
    IROperand src1 = tcc_ir_op_get_src1(ir, q);
    int d_kind, d_pos, s_kind, s_pos;
    int src_is_var = ld_decode_vreg(src1, &s_kind, &s_pos) &&
                     s_kind == TCCIR_VREG_TYPE_VAR && s_pos < st->nvars;
    if (src_is_var)
      st->var_addrtaken[s_pos / 8] |= (uint8_t)(1u << (s_pos % 8));
    if (!ld_decode_vreg(dest, &d_kind, &d_pos) || !irop_dest_defines_vreg(dest))
      return 1;
    LdInfo *dslot = ld_slot(st, d_kind, d_pos);
    if (!dslot)
      return 1;
    *dslot = src_is_var ? (LdInfo){.kind = LD_LEA_VAR, .target = s_pos} : (LdInfo){0};
    return 1;
  }

  case TCCIR_OP_ASSIGN:
  case TCCIR_OP_LOAD:
  case TCCIR_OP_STORE: {
    IROperand dest = tcc_ir_op_get_dest(ir, q);
    IROperand src1 = tcc_ir_op_get_src1(ir, q);

    if (irop_dest_defines_vreg(dest)) {
      int d_kind, d_pos;
      if (!ld_decode_vreg(dest, &d_kind, &d_pos))
        return 1;
      LdInfo *dslot = ld_slot(st, d_kind, d_pos);
      if (!dslot)
        return 1;
      if (d_kind == TCCIR_VREG_TYPE_VAR && irop_get_tag(dest) == IROP_TAG_STACKOFF &&
          !ld_covers_var(ir, dest, d_pos)) {
        *dslot = (LdInfo){0};
        return 1;
      }
      LdInfo v;
      *dslot = ld_resolve(ir, st, src1, &v) ? v : (LdInfo){0};
      return 1;
    }

    if (irop_get_tag(dest) == IROP_TAG_VREG && dest.is_lval) {
      int d_kind, d_pos;
      if (ld_decode_vreg(dest, &d_kind, &d_pos)) {
        LdInfo *aslot = ld_slot(st, d_kind, d_pos);
        if (aslot && aslot->kind == LD_LEA_VAR &&
            aslot->target >= 0 && aslot->target < st->nvars) {
          LdInfo v;
          if (ld_covers_var(ir, dest, aslot->target) && ld_resolve(ir, st, src1, &v))
            st->var_state[aslot->target] = v;
          else
            st->var_state[aslot->target] = (LdInfo){0};
          return 1;
        }
      }
    }

    ld_clear_all_addrtaken(st);
    return 1;
  }

  case TCCIR_OP_STORE_INDEXED:
  case TCCIR_OP_STORE_POSTINC:
  case TCCIR_OP_BLOCK_COPY:
    ld_clear_all_addrtaken(st);
    if (op == TCCIR_OP_STORE_POSTINC) {
      int d_kind, d_pos;
      if (ld_decode_vreg(tcc_ir_op_get_dest(ir, q), &d_kind, &d_pos)) {
        LdInfo *dslot = ld_slot(st, d_kind, d_pos);
        if (dslot)
          *dslot = (LdInfo){0};
      }
    }
    return 1;

  case TCCIR_OP_TEST_ZERO:
  case TCCIR_OP_CMP:
    return 1;

  default:
    if (irop_config[op].has_dest) {
      IROperand dest = tcc_ir_op_get_dest(ir, q);
      if (!irop_dest_defines_vreg(dest)) {
        ld_clear_all_addrtaken(st);
      } else {
        int d_kind, d_pos;
        if (ld_decode_vreg(dest, &d_kind, &d_pos)) {
          LdInfo *dslot = ld_slot(st, d_kind, d_pos);
          if (dslot)
            *dslot = (LdInfo){0};
        }
      }
    }
    return 1;
  }
}

static int ld_eval_branch(TCCIRState *ir, LdState *st, int test_idx, int jumpif_idx)
{
  IRQuadCompact *test_q = &ir->compact_instructions[test_idx];
  IRQuadCompact *jump_q = &ir->compact_instructions[jumpif_idx];
  int tok = (int)tcc_ir_op_src1_imm(ir, jump_q);

  if (test_q->op == TCCIR_OP_TEST_ZERO) {
    LdInfo v;
    if (!ld_resolve(ir, st, tcc_ir_op_get_src1(ir, test_q), &v) || v.kind != LD_CONST)
      return -1;
    if (tok == LD_TOK_EQ)
      return v.value == 0;
    if (tok == LD_TOK_NE)
      return v.value != 0;
    return -1;
  }

  if (test_q->op == TCCIR_OP_CMP) {
    LdInfo a, b;
    if (!ld_resolve(ir, st, tcc_ir_op_get_src1(ir, test_q), &a) || a.kind != LD_CONST)
      return -1;
    if (!ld_resolve(ir, st, tcc_ir_op_get_src2(ir, test_q), &b) || b.kind != LD_CONST)
      return -1;
    return evaluate_compare_condition(a.value, b.value, tok);
  }

  return -1;
}

static int fie_flags_read(TCCIRState *ir, int t)
{
  for (int steps = 0; t >= 0 && t < ir->next_instruction_index && steps <= ir->next_instruction_index; steps++) {
    switch (ir->compact_instructions[t].op) {
    case TCCIR_OP_JUMPIF:
    case TCCIR_OP_SETIF:
    case TCCIR_OP_SELECT:
      return 1;
    case TCCIR_OP_CMP:
    case TCCIR_OP_TEST_ZERO:
    case TCCIR_OP_FUNCCALLVAL:
    case TCCIR_OP_FUNCCALLVOID:
    case TCCIR_OP_RETURNVALUE:
    case TCCIR_OP_RETURNVOID:
      return 0;
    case TCCIR_OP_JUMP:
      t = (int)tcc_ir_op_dest_imm(ir, &ir->compact_instructions[t]);
      break;
    default:
      t++;
    }
  }
  return 1;
}

static void fie_nop_dead_instr(IRSSAOptCtx *ctx, int idx)
{
  TCCIRState *ir = ctx->ir;
  IRQuadCompact *q = &ir->compact_instructions[idx];
  if (q->op == TCCIR_OP_NOP)
    return;
  if (irop_config[q->op].has_dest && q->op != TCCIR_OP_STORE_INDEXED &&
      q->op != TCCIR_OP_STORE_POSTINC && q->op != TCCIR_OP_FUNCPARAMVAL &&
      q->op != TCCIR_OP_FUNCPARAMVOID) {
    IROperand d = tcc_ir_op_get_dest(ir, q);
    if (irop_dest_defines_vreg(d)) {
      IRSSAVregInfo *dvi = ssa_opt_vinfo(ctx, irop_get_vreg(d));
      if (dvi && dvi->def_instr == idx) {
        dvi->def_instr = -1;
        if (dvi->def_count > 0)
          dvi->def_count--;
      }
    }
  }
  ssa_opt_nop_instr(ctx, idx);
}

static void fie_clear_dead_block_phis(IRSSAOptCtx *ctx, int b)
{
  IRPhiNode *phi = ctx->ssa->block_phis[b];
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
  ctx->ssa->block_phis[b] = NULL;
}

static int fie_collect_entry_path(const IRCFG *cfg, const SsaLoop *lp, int *path)
{
  if (lp->preheader < 0 || cfg->num_instrs <= 0)
    return -1;
  int entry_b = cfg->instr_to_block[0];
  if (entry_b < 0 || entry_b >= cfg->num_blocks || lp->in_loop[entry_b])
    return -1;
  if (cfg->blocks[lp->preheader].num_succs != 1)
    return -1;

  uint8_t *seen = tcc_mallocz((size_t)cfg->num_blocks);
  int npath = 0, cur = entry_b;
  while (1) {
    if (cur < 0 || cur >= cfg->num_blocks || seen[cur] || lp->in_loop[cur]) {
      npath = -1;
      break;
    }
    seen[cur] = 1;
    path[npath++] = cur;
    if (cur == lp->preheader)
      break;
    const IRBasicBlock *cb = &cfg->blocks[cur];
    if (cb->num_succs != 1) {
      npath = -1;
      break;
    }
    int next = cb->succs[0];
    if (next < 0 || next >= cfg->num_blocks) {
      npath = -1;
      break;
    }
    const IRBasicBlock *nb = &cfg->blocks[next];
    int reach_preds = 0;
    for (int pi = 0; pi < nb->num_preds; pi++) {
      int p = nb->preds[pi];
      if (p >= 0 && p < cfg->num_blocks && (!cfg->dom_tin || cfg->dom_tin[p] >= 0))
        reach_preds++;
    }
    if (reach_preds != 1) {
      npath = -1;
      break;
    }
    cur = next;
  }
  tcc_free(seen);
  return npath;
}

static int fie_try_loop(IRSSAOptCtx *ctx, const SsaLoop *lp)
{
  TCCIRState *ir = ctx->ir;
  IRCFG *cfg = ctx->cfg;
  if (lp->preheader < 0)
    return 0;

  /* No non-header loop block may have a reachable entry from outside. */
  for (int b = 0; b < cfg->num_blocks; b++) {
    if (!lp->in_loop[b] || b == lp->header)
      continue;
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int pi = 0; pi < bb->num_preds; pi++) {
      int p = bb->preds[pi];
      if (p >= 0 && p < cfg->num_blocks &&
          (!cfg->dom_tin || cfg->dom_tin[p] >= 0) && !lp->in_loop[p])
        return 0;
    }
  }

  const IRBasicBlock *hb = &cfg->blocks[lp->header];
  int test_idx = -1, jumpif_idx = -1, exit_b = -1, non_nop = 0;
  for (int i = hb->start_idx; i < hb->end_idx && non_nop <= FIE_EXIT_TEST_LOOKAHEAD; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_NOP)
      continue;
    non_nop++;
    if (q->op == TCCIR_OP_TEST_ZERO || q->op == TCCIR_OP_CMP) {
      test_idx = i;
      continue;
    }
    if (q->op == TCCIR_OP_JUMPIF) {
      int above = i - 1;
      while (above >= hb->start_idx && ir->compact_instructions[above].op == TCCIR_OP_NOP)
        above--;
      if (test_idx < 0 || above != test_idx)
        return 0;
      int target = (int)tcc_ir_op_dest_imm(ir, q);
      if (target < 0 || target >= cfg->num_instrs)
        return 0;
      exit_b = cfg->instr_to_block[target];
      if (exit_b < 0 || lp->in_loop[exit_b])
        return 0;
      jumpif_idx = i;
      break;
    }
  }
  if (jumpif_idx < 0)
    return 0;

  int ft_b = -1;
  for (int si = 0; si < hb->num_succs; si++) {
    if (hb->succs[si] != exit_b) {
      ft_b = hb->succs[si];
      break;
    }
  }
  if (ft_b < 0 || !lp->in_loop[ft_b])
    return 0;

  int *path = tcc_malloc(sizeof(int) * (size_t)cfg->num_blocks);
  int npath = fie_collect_entry_path(cfg, lp, path);
  if (npath <= 0) {
    tcc_free(path);
    return 0;
  }

  LdState st;
  ld_state_init(&st, ctx);
  int ok = 1;
  for (int k = 0; k < npath && ok; k++) {
    const IRBasicBlock *bb = &cfg->blocks[path[k]];
    int last_i = -1;
    for (int i = bb->end_idx - 1; i >= bb->start_idx; i--) {
      if (ir->compact_instructions[i].op != TCCIR_OP_NOP) {
        last_i = i;
        break;
      }
    }
    for (int i = bb->start_idx; i < bb->end_idx; i++) {
      if (i == last_i && ir->compact_instructions[i].op == TCCIR_OP_JUMP)
        continue;
      if (!ld_step(ir, &st, &ir->compact_instructions[i])) {
        ok = 0;
        break;
      }
    }
  }
  tcc_free(path);

  if (ok) {
    for (IRPhiNode *phi = ctx->ssa->block_phis[lp->header]; phi; phi = phi->next) {
      int d_kind, d_pos;
      if (!ld_decode_vreg_id(phi->dest_vreg, &d_kind, &d_pos))
        continue;
      LdInfo *dslot = ld_slot(&st, d_kind, d_pos);
      if (!dslot)
        continue;
      LdInfo val = {0};
      for (int r = 0; r < phi->num_operands; r++) {
        if (phi->operands[r].pred_block == lp->preheader) {
          int s_kind, s_pos;
          if (ld_decode_vreg_id(phi->operands[r].vreg, &s_kind, &s_pos)) {
            LdInfo *sslot = ld_slot(&st, s_kind, s_pos);
            if (sslot)
              val = *sslot;
          }
          break;
        }
      }
      *dslot = val;
    }
    for (int i = hb->start_idx; i < jumpif_idx && ok; i++) {
      if (!ld_step(ir, &st, &ir->compact_instructions[i]))
        ok = 0;
    }
  }

  int taken = ok ? ld_eval_branch(ir, &st, test_idx, jumpif_idx) : -1;
  ld_state_free(&st);
  if (taken != 1)
    return 0;

  /* Drop PHI operands on edges dying with the loop body before NOPing defs. */
  if (ft_b != exit_b)
    ssa_drop_phi_edge(ctx, lp->header, ft_b);
  for (int b = 0; b < cfg->num_blocks; b++) {
    if (!lp->in_loop[b] || b == lp->header)
      continue;
    for (int si = 0; si < cfg->blocks[b].num_succs; si++) {
      int sb = cfg->blocks[b].succs[si];
      if (sb == lp->header || !lp->in_loop[sb])
        ssa_drop_phi_edge(ctx, b, sb);
    }
  }

  IRQuadCompact *jump_q = &ir->compact_instructions[jumpif_idx];
  IROperand exit_dest = tcc_ir_op_get_dest(ir, jump_q);
  int exit_target = (int)irop_get_imm64_ex(ir, exit_dest);
  const int keep_test = fie_flags_read(ir, exit_target);

  jump_q->op = TCCIR_OP_JUMP;
  tcc_ir_set_src1_none(ir, jumpif_idx);
  tcc_ir_set_src2_none(ir, jumpif_idx);
  tcc_ir_set_dest(ir, jumpif_idx, exit_dest);

  if (!keep_test)
    fie_nop_dead_instr(ctx, test_idx);
  for (int i = jumpif_idx + 1; i < hb->end_idx; i++)
    fie_nop_dead_instr(ctx, i);

  for (int b = 0; b < cfg->num_blocks; b++) {
    if (!lp->in_loop[b] || b == lp->header)
      continue;
    fie_clear_dead_block_phis(ctx, b);
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++)
      fie_nop_dead_instr(ctx, i);
  }

  ssa_opt_prune_unreachable_phis(ctx);
  ssa_opt_phi_simplify(ctx);
  if (!ssa_opt_refresh_cfg(ctx))
    tcc_ir_ssa_opt_rebuild(ctx);
  return 1;
}

int ssa_opt_first_iter_exit(IRSSAOptCtx *ctx)
{
  if (!ctx || !ctx->ir || !ctx->cfg || !ctx->ssa ||
      tcc_ir_calls_returns_twice(ctx->ir) ||
      ctx->ir->func_has_asm_goto || ctx->cfg->label_block)
    return 0;

  int total = 0;
  for (int pass = 0; pass < SSA_FIRST_ITER_EXIT_MAX_PASSES; pass++) {
    SsaLoop *loops = NULL;
    int nloops = ssa_iv_collect_loops(ctx, &loops);
    int changed = 0;
    for (int li = 0; li < nloops; li++) {
      if (fie_try_loop(ctx, &loops[li])) {
        changed = 1;
        total++;
        break;
      }
    }
    ssa_iv_free_loops(loops, nloops);
    if (!changed)
      break;
  }
  return total;
}
