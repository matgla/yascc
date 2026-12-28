/*
 *  TCC IR - the order of the blocks while the code is in SSA form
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

/* While the code is in SSA form a block may stand anywhere: a pass that needs a
 * new one puts it at the end and jumps, so that no instruction moves and the
 * use-def chains, which name instructions by index, stay good.  Code generation
 * does care about the order (a call finds its arguments by scanning back), so
 * the blocks are laid out again when SSA ends.
 *
 * TCC_SHUFFLE_BLOCKS=<seed> checks that the passes keep to this: a random third
 * of the blocks goes to the end before each round of early SSA. */

#define USING_GLOBALS
#include "ir.h"
#include "ssa_opt.h"
#include "opt_loop_utils.h"
#include "opt_utils.h"

TCC_DBG_ENV_INT(shuffle_blocks_seed, "TCC_SHUFFLE_BLOCKS", 0)

/* Rewrite the function with its blocks in `order` (indices into cfg, which is
 * stale afterwards): a path that fell through gets a JUMP, every target follows
 * its block.  Not for a function with a computed goto or an asm goto. */
void ssa_opt_lay_out_blocks(TCCIRState *ir, IRCFG *cfg, const int *order)
{
  const int n = ir->next_instruction_index, nb = cfg->num_blocks;
  int *map = tcc_mallocz(sizeof(int) * (n + 1)), w = 0, ns = 0;
  while (ir->next_instruction_index < n + nb + 1)
    insert_instr_at(ir, ir->next_instruction_index, TCCIR_OP_NOP, irop_make_none(), irop_make_none(), irop_make_none());
  IRQuadCompact *spare = tcc_malloc(sizeof *spare * (nb + 1)), *out = tcc_malloc(sizeof *out * (n + nb + 1));
  memcpy(spare, &ir->compact_instructions[n], sizeof *spare * (nb + 1));
  for (int k = 0; k < nb; k++) {
    IRBasicBlock *bb = &cfg->blocks[order[k]];
    for (int i = bb->start_idx; i < bb->end_idx; i++) { map[i] = w; out[w++] = ir->compact_instructions[i]; }
    if (!ir_op_has(out[w - 1].op, IROP_A_NO_FALLTHROUGH) && out[w - 1].op != TCCIR_OP_JUMP &&
        (k + 1 == nb ? order[k] != nb - 1 : order[k + 1] != order[k] + 1)) {
      IRQuadCompact j = spare[ns++];
      j.op = TCCIR_OP_JUMP;
      j.is_jump_target = 0;
      out[w++] = j;
      ir->iroperand_pool[j.operand_base] = irop_make_imm32(-1, bb->end_idx, IROP_BTYPE_INT32);
    }
  }
  map[n] = w;
  memcpy(ir->compact_instructions, out, sizeof *out * w);
  ir->next_instruction_index = w;
  for (int i = 0; i < w; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    q->is_jump_target = 0;
  }
  for (int i = 0; i < w; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF) {
      int t = (int)tcc_ir_op_dest_imm(ir, q);
      t = map[t > n ? n : t];
      tcc_ir_op_set_dest(ir, q, irop_make_imm32(-1, t, IROP_BTYPE_INT32));
      if (t < w) ir->compact_instructions[t].is_jump_target = 1;
    }
  }
  for (int s = 0; s < ir->num_switch_tables; s++) {
    TCCIRSwitchTable *t = &ir->switch_tables[s];
    for (int k = -1; k < t->num_entries; k++) {
      int *p = k < 0 ? &t->default_target : &t->targets[k];
      if (*p < 0) continue;
      *p = map[*p > n ? n : *p];
      if (*p < w) ir->compact_instructions[*p].is_jump_target = 1;
    }
  }
  tcc_ir_frame_scope_widen(ir, 0, w);
  tcc_ir_mark_hidden_targets(ir);
  tcc_free(spare);
  tcc_free(out);
  tcc_free(map);
}

static int shuffle_ok(TCCIRState *ir)
{
  if (!shuffle_blocks_seed() || !tcc_state || TCC_OPT(tcc_state, optimize) < 1 || ir->func_has_label_addr ||
      ir->func_has_asm_goto || ir->next_instruction_index < 4)
    return 0;
  for (int i = 0; i < ir->next_instruction_index; i++)
    if (ir->compact_instructions[i].op == TCCIR_OP_IJUMP)
      return 0;
  return 1;
}

/* Moves about a third of the blocks to the end; NULL when it did nothing, else
 * what ssa_opt_unshuffle_blocks needs to lay them out again (it frees it). */
int *ssa_opt_shuffle_blocks(TCCIRState *ir, int *key_n)
{
  if (!shuffle_ok(ir))
    return NULL;
  const int n = ir->next_instruction_index;
  IRCFG *cfg = tcc_ir_cfg_build(ir);
  const int nb = cfg->num_blocks;
  int *order = tcc_malloc(sizeof(int) * nb), no = 0;
  uint8_t *tail = tcc_mallocz(nb);
  int *key = tcc_malloc(sizeof(int) * (*key_n = tcc_ir_fresh_orig_index(ir)));
  for (int i = 0; i < *key_n; i++) key[i] = -1;
  for (int i = 0; i < n; i++)
    if (ir->compact_instructions[i].orig_index >= 0 && ir->compact_instructions[i].orig_index < *key_n && key[ir->compact_instructions[i].orig_index] < 0)
      key[ir->compact_instructions[i].orig_index] = i;
  uint32_t rnd = 2654435761u * (uint32_t)shuffle_blocks_seed() + (uint32_t)n;
  for (int b = 0; b < nb; b++) {
    rnd = rnd * 1103515245u + 12345u;
    tail[b] = b && (rnd >> 16) % 3 == 0;
    if (!tail[b]) order[no++] = b;
  }
  for (int b = 0; b < nb; b++) if (tail[b]) order[no++] = b;
  ssa_opt_lay_out_blocks(ir, cfg, order);
  tcc_free(order); tcc_free(tail); tcc_ir_cfg_free(cfg);
  tcc_ir_dump_after_pass(ir, "shuffle_blocks");
  return key;
}

void ssa_opt_unshuffle_blocks(TCCIRState *ir, int *key, int key_n)
{
  if (!key)
    return;
  IRCFG *cfg = ir->next_instruction_index ? tcc_ir_cfg_build(ir) : NULL;
  if (cfg) {
    const int nb = cfg->num_blocks;
    int *order = tcc_malloc(sizeof(int) * nb), *k = tcc_malloc(sizeof(int) * nb), prev = 0;
    for (int b = 0; b < nb; b++) {
      int v = -1;
      for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
        const int o = ir->compact_instructions[i].orig_index;
        if (o >= 0 && o < key_n && key[o] >= 0) { if (v < 0) v = key[o]; prev = key[o]; }
      }
      k[b] = b ? (v < 0 ? prev : v) : -1;
      int j = b;
      while (j > 0 && k[order[j - 1]] > k[b]) { order[j] = order[j - 1]; j--; }
      order[j] = b;
    }
    ssa_opt_lay_out_blocks(ir, cfg, order);
    tcc_free(order); tcc_free(k); tcc_ir_cfg_free(cfg);
  }
  tcc_free(key);
  tcc_ir_dump_after_pass(ir, "unshuffle_blocks");
}

static int *order_roots_with_after(const IRSSAState *ssa, int nb, const int *root_order)
{
  int *order = tcc_malloc(sizeof(int) * (nb > 0 ? nb : 1));
  if (nb <= 0)
    return order;
  if (!ssa || !ssa->block_after || ssa->block_after_len <= 0) {
    for (int b = 0; b < nb; b++)
      order[b] = root_order ? root_order[b] : b;
    return order;
  }

  /* Build child lists (first/last/next) for blocks with block_after[b] >= 0. */
  int *first_child = tcc_malloc(sizeof(int) * nb);
  int *last_child  = tcc_malloc(sizeof(int) * nb);
  int *next_sib    = tcc_malloc(sizeof(int) * nb);
  for (int b = 0; b < nb; b++)
    first_child[b] = last_child[b] = next_sib[b] = -1;

  for (int ri = 0; ri < nb; ri++) {
    int b = root_order ? root_order[ri] : ri;
    int a = (b < ssa->block_after_len) ? ssa->block_after[b] : -1;
    if (a >= 0 && a < nb && a != b) {
      if (last_child[a] >= 0)
        next_sib[last_child[a]] = b;
      else
        first_child[a] = b;
      last_child[a] = b;
    }
  }

  /* Iterative DFS: emit each root block then its children in order. */
  int *stack = tcc_malloc(sizeof(int) * nb);
  int no = 0;
  uint8_t *placed = tcc_mallocz(nb);
  for (int ri = 0; ri < nb; ri++) {
    int root = root_order ? root_order[ri] : ri;
    int a = (root < ssa->block_after_len) ? ssa->block_after[root] : -1;
    if (a >= 0 && a < nb && a != root)
      continue;
    int sp = 0;
    stack[sp++] = root;
    while (sp > 0) {
      int b = stack[--sp];
      if (placed[b])
        continue;
      placed[b] = 1;
      order[no++] = b;
      /* Push children in reverse so the first child is popped first. */
      int ch_start = sp;
      for (int c = first_child[b]; c >= 0; c = next_sib[c])
        stack[sp++] = c;
      for (int l = ch_start, r = sp - 1; l < r; l++, r--) {
        int tmp = stack[l];
        stack[l] = stack[r];
        stack[r] = tmp;
      }
    }
  }
  for (int ri = 0; ri < nb; ri++) {
    int b = root_order ? root_order[ri] : ri;
    if (!placed[b])
      order[no++] = b;
  }

  tcc_free(placed);
  tcc_free(stack);
  tcc_free(next_sib);
  tcc_free(last_child);
  tcc_free(first_child);
  return order;
}

/* Compute the block layout order: original blocks as they stood, each new
 * block placed immediately behind its `after` block (in creation order). */
int *ssa_opt_block_order_from_after(const IRSSAState *ssa, int nb)
{
  return order_roots_with_after(ssa, nb, NULL);
}

static void lay_out_order_keep_ssa(TCCIRState *ir, IRCFG **cfgp, IRSSAState *ssa, const int *order)
{
  IRCFG *old_cfg = *cfgp;
  const int nb = old_cfg->num_blocks;
  int is_id = 1;
  for (int i = 0; i < nb; i++) {
    if (order[i] != i) { is_id = 0; break; }
  }
  if (ssa->block_after) {
    for (int i = 0; i < ssa->block_after_len; i++)
      ssa->block_after[i] = -1;
  }
  if (is_id)
    return;

  const int n = ir->next_instruction_index;
  uint8_t *need_jump = tcc_mallocz(nb);
  int *stub_for_old  = tcc_malloc(sizeof(int) * nb);
  int *inv           = tcc_malloc(sizeof(int) * nb);
  for (int b = 0; b < nb; b++)
    stub_for_old[b] = -1;

  int total_nb = 0;
  for (int idx = 0; idx < nb; idx++) {
    int old_b = order[idx];
    IRBasicBlock *bb = &old_cfg->blocks[old_b];
    inv[old_b] = total_nb++;
    if (bb->end_idx > bb->start_idx) {
      IRQuadCompact *lq = &ir->compact_instructions[bb->end_idx - 1];
      int ends_flow = ir_op_has(lq->op, IROP_A_NO_FALLTHROUGH) || lq->op == TCCIR_OP_JUMP ||
                      tcc_ir_cfg_instr_ends_flow(ir, lq);
      int moved_ft = (idx + 1 == nb) ? (old_b != nb - 1) : (order[idx + 1] != old_b + 1);
      if (lq->op == TCCIR_OP_JUMP && idx + 1 < nb) {
        int t = (int)tcc_ir_op_dest_imm(ir, lq);
        int taken_b = (t >= 0 && t < n) ? old_cfg->instr_to_block[t] : -1;
        if (taken_b == order[idx + 1] && t == old_cfg->blocks[taken_b].start_idx)
          lq->op = TCCIR_OP_NOP;
      } else if (!ends_flow && moved_ft) {
        int inverted_in_place = 0;
        if (lq->op == TCCIR_OP_JUMPIF && idx + 1 < nb && old_b + 1 < nb) {
          int t = (int)tcc_ir_op_dest_imm(ir, lq);
          int taken_b = (t >= 0 && t < n) ? old_cfg->instr_to_block[t] : -1;
          if (taken_b == order[idx + 1] && taken_b != old_b + 1 &&
              t == old_cfg->blocks[taken_b].start_idx) {
            int icond = invert_condition((int)tcc_ir_op_src1_imm(ir, lq));
            if (icond >= 0) {
              tcc_ir_op_set_src1(ir, lq, irop_make_imm32(-1, icond, IROP_BTYPE_INT32));
              tcc_ir_op_set_dest(ir, lq, irop_make_imm32(-1, old_cfg->blocks[old_b + 1].start_idx, IROP_BTYPE_INT32));
              inverted_in_place = 1;
            }
          }
        }
        if (!inverted_in_place) {
          need_jump[idx] = 1;
          if (lq->op == TCCIR_OP_JUMPIF ||
              (lq->op == TCCIR_OP_INLINE_ASM && tcc_ir_asm_goto_target(ir, lq, 0) >= 0))
            stub_for_old[old_b] = total_nb++;
        }
      }
    }
  }

  /* Remap block_phis to the new block numbers and pred_blocks (routing any
   * broken post-JUMPIF fall-through edge through its new JUMP stub block). */
  IRPhiNode **new_phis = tcc_mallocz(sizeof(IRPhiNode *) * total_nb);
  for (int old_b = 0; old_b < nb; old_b++) {
    int new_b = inv[old_b];
    IRPhiNode *phi = ssa->block_phis[old_b];
    new_phis[new_b] = phi;
    for (; phi; phi = phi->next) {
      int orig_nops = phi->num_operands;
      for (int pi = 0; pi < orig_nops; pi++) {
        int op = phi->operands[pi].pred_block;
        if (op < 0 || op >= nb)
          continue;
        if (stub_for_old[op] >= 0 && op + 1 == old_b) {
          IRQuadCompact *lq = &ir->compact_instructions[old_cfg->blocks[op].end_idx - 1];
          int taken_also = 0;
          if (lq->op == TCCIR_OP_JUMPIF) {
            int t = (int)tcc_ir_op_dest_imm(ir, lq);
            if (t >= 0 && t < n && old_cfg->instr_to_block[t] == old_b)
              taken_also = 1;
          } else if (lq->op == TCCIR_OP_INLINE_ASM) {
            for (int k = 0, t; (t = tcc_ir_asm_goto_target(ir, lq, k)) >= 0; k++)
              if (t < n && old_cfg->instr_to_block[t] == old_b)
                taken_also = 1;
          }
          if (taken_also) {
            int32_t vr = phi->operands[pi].vreg;
            phi->operands[pi].pred_block = inv[op];
            if (phi->num_operands >= phi->cap_operands) {
              int nc = phi->cap_operands ? phi->cap_operands * 2 : 4;
              phi->operands = tcc_realloc(phi->operands, sizeof(phi->operands[0]) * nc);
              phi->cap_operands = nc;
            }
            phi->operands[phi->num_operands].vreg = vr;
            phi->operands[phi->num_operands].pred_block = stub_for_old[op];
            phi->num_operands++;
          } else {
            phi->operands[pi].pred_block = stub_for_old[op];
          }
        } else {
          phi->operands[pi].pred_block = inv[op];
        }
      }
    }
  }

  /* Lay out the IR, computing the new block starts (including post-JUMPIF
   * fall-through JUMP stubs) so we can pass them to tcc_ir_cfg_build_keep. */
  int *keep = tcc_malloc(sizeof(int) * total_nb);
  int *end_keep = tcc_malloc(sizeof(int) * total_nb);
  int *map = tcc_mallocz(sizeof(int) * (n + 1)), w = 0, ns = 0, cur_b = 0;
  while (ir->next_instruction_index < n + nb + 1)
    insert_instr_at(ir, ir->next_instruction_index, TCCIR_OP_NOP, irop_make_none(), irop_make_none(), irop_make_none());
  IRQuadCompact *spare = tcc_malloc(sizeof *spare * (nb + 1)), *out = tcc_malloc(sizeof *out * (n + nb + 1));
  memcpy(spare, &ir->compact_instructions[n], sizeof *spare * (nb + 1));
  for (int idx = 0; idx < nb; idx++) {
    int old_b = order[idx];
    IRBasicBlock *bb = &old_cfg->blocks[old_b];
    int main_cb = cur_b++;
    keep[main_cb] = w;
    for (int i = bb->start_idx; i < bb->end_idx; i++) { map[i] = w; out[w++] = ir->compact_instructions[i]; }
    if (need_jump[idx]) {
      if (stub_for_old[old_b] >= 0) {
        end_keep[main_cb] = w;
        int stub_cb = cur_b++;
        keep[stub_cb] = w;
        IRQuadCompact j = spare[ns++];
        j.op = TCCIR_OP_JUMP;
        j.is_jump_target = 0;
        out[w++] = j;
        ir->iroperand_pool[j.operand_base] = irop_make_imm32(-1, bb->end_idx, IROP_BTYPE_INT32);
        end_keep[stub_cb] = w;
      } else {
        IRQuadCompact j = spare[ns++];
        j.op = TCCIR_OP_JUMP;
        j.is_jump_target = 0;
        out[w++] = j;
        ir->iroperand_pool[j.operand_base] = irop_make_imm32(-1, bb->end_idx, IROP_BTYPE_INT32);
        end_keep[main_cb] = w;
      }
    } else {
      end_keep[main_cb] = w;
    }
  }
  map[n] = w;
  memcpy(ir->compact_instructions, out, sizeof *out * w);
  ir->next_instruction_index = w;
  for (int i = 0; i < w; i++)
    ir->compact_instructions[i].is_jump_target = 0;
  for (int i = 0; i < w; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF) {
      int t = (int)tcc_ir_op_dest_imm(ir, q);
      t = map[t > n ? n : t];
      tcc_ir_op_set_dest(ir, q, irop_make_imm32(-1, t, IROP_BTYPE_INT32));
      if (t < w) ir->compact_instructions[t].is_jump_target = 1;
    }
  }
  for (int s = 0; s < ir->num_switch_tables; s++) {
    TCCIRSwitchTable *t = &ir->switch_tables[s];
    for (int pi = -1; pi < t->num_entries; pi++) {
      int *p = pi < 0 ? &t->default_target : &t->targets[pi];
      if (*p < 0) continue;
      *p = map[*p > n ? n : *p];
      if (*p < w) ir->compact_instructions[*p].is_jump_target = 1;
    }
  }
  tcc_ir_frame_scope_widen(ir, 0, w);
  tcc_ir_mark_hidden_targets(ir);
  tcc_free(spare);
  tcc_free(out);
  tcc_free(map);
  tcc_free(stub_for_old);
  tcc_free(need_jump);

  IRCFG *new_cfg = tcc_ir_cfg_build_keep(ir, keep, total_nb);
  tcc_ir_cfg_compute_dominators(new_cfg);
  tcc_ir_cfg_compute_dom_frontiers(new_cfg);
  if (new_cfg->num_blocks != total_nb) {
    const int nnb = new_cfg->num_blocks;
    int *in_b = tcc_malloc(sizeof(int) * (size_t)total_nb);
    int *out_b = tcc_malloc(sizeof(int) * (size_t)total_nb);
    for (int cb = 0; cb < total_nb; cb++) {
      int s = keep[cb], en = end_keep[cb];
      in_b[cb] = (s >= 0 && s < new_cfg->num_instrs) ? new_cfg->instr_to_block[s] : 0;
      out_b[cb] = (en > s && en - 1 < new_cfg->num_instrs) ? new_cfg->instr_to_block[en - 1] : in_b[cb];
    }
    IRPhiNode **rphis = tcc_mallocz(sizeof(IRPhiNode *) * (size_t)nnb);
    for (int cb = 0; cb < total_nb; cb++)
      rphis[in_b[cb]] = new_phis[cb];
    for (int b = 0; b < nnb; b++) {
      for (IRPhiNode *phi = rphis[b]; phi; phi = phi->next) {
        for (int k = 0; k < phi->num_operands; k++) {
          int op = phi->operands[k].pred_block;
          if (op >= 0 && op < total_nb)
            phi->operands[k].pred_block = out_b[op];
        }
      }
    }
    tcc_free(new_phis);
    new_phis = rphis;
    tcc_free(in_b);
    tcc_free(out_b);
  }
  tcc_free(ssa->block_phis);
  ssa->block_phis = new_phis;
  ssa->cfg = new_cfg;
  tcc_ir_cfg_free(old_cfg);
  *cfgp = new_cfg;

  tcc_free(end_keep);
  tcc_free(keep);
  tcc_free(inv);
}

void ssa_opt_lay_out_ssa(IRSSAOptCtx *ctx)
{
  if (!ctx || !ctx->ir || !ctx->cfg || !ctx->ssa)
    return;
  int nb = ctx->cfg->num_blocks;
  int *order = ssa_opt_block_order_from_after(ctx->ssa, nb);
  lay_out_order_keep_ssa(ctx->ir, &ctx->cfg, ctx->ssa, order);
  tcc_free(order);
  tcc_ir_ssa_opt_rebuild(ctx);
}

/* Unshuffle blocks at the end of an SSA stage while keeping IRSSAState
 * valid (no second ssa_rename). */
void ssa_opt_unshuffle_blocks_keep_ssa(TCCIRState *ir, IRCFG **cfgp, IRSSAState *ssa, int *key, int key_n)
{
  if (!key)
    return;
  if (cfgp && *cfgp && ssa) {
    IRCFG *old_cfg = *cfgp;
    const int nb = old_cfg->num_blocks;
    int *root_order = tcc_malloc(sizeof(int) * nb);
    int *k          = tcc_malloc(sizeof(int) * nb);
    int prev = 0;
    for (int b = 0; b < nb; b++) {
      int v = -1;
      for (int i = old_cfg->blocks[b].start_idx; i < old_cfg->blocks[b].end_idx; i++) {
        const int o = ir->compact_instructions[i].orig_index;
        if (o >= 0 && o < key_n && key[o] >= 0) { if (v < 0) v = key[o]; prev = key[o]; }
      }
      k[b] = b ? (v < 0 ? prev : v) : -1;
      int j = b;
      while (j > 0 && k[root_order[j - 1]] > k[b]) { root_order[j] = root_order[j - 1]; j--; }
      root_order[j] = b;
    }
    int *order = order_roots_with_after(ssa, nb, root_order);
    lay_out_order_keep_ssa(ir, cfgp, ssa, order);
    tcc_free(order);
    tcc_free(root_order);
    tcc_free(k);
  }
  tcc_free(key);
  tcc_ir_dump_after_pass(ir, "unshuffle_blocks");
}

/* Remove trailing NOPs left by ssa_pad_fallthrough_joins once SSA editing is
 * done, keeping block numbers and phi lists unchanged so RA sees the exact
 * same instruction layout as before padding was introduced. */
void ssa_opt_strip_pad_nops(TCCIRState *ir, IRCFG *cfg, const IRSSAState *ssa)
{
  if (!ir || !cfg || !ssa || ssa->pad_orig_hi <= ssa->pad_orig_lo)
    return;
  if (cfg->num_blocks < 2 || ir->func_has_label_addr || ir->func_has_asm_goto || cfg->label_block)
    return;
  const int n = ir->next_instruction_index;
  const int nb = cfg->num_blocks;
  if (n <= 0)
    return;

  uint8_t *drop = NULL;
  for (int i = 0; i < n; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op != TCCIR_OP_NOP || q->is_jump_target)
      continue;
    if (q->orig_index < ssa->pad_orig_lo || q->orig_index >= ssa->pad_orig_hi)
      continue;
    int b = cfg->instr_to_block[i];
    if (b >= 0 && b < nb && cfg->blocks[b].end_idx - cfg->blocks[b].start_idx <= 1)
      continue;
    if (!drop)
      drop = tcc_mallocz(n);
    drop[i] = 1;
  }
  if (!drop)
    return;

  int *map = tcc_malloc(sizeof(int) * (n + 1));
  int w = 0;
  for (int i = 0; i < n; i++) {
    map[i] = w;
    if (!drop[i]) {
      if (w != i)
        ir->compact_instructions[w] = ir->compact_instructions[i];
      w++;
    }
  }
  map[n] = w;
  ir->next_instruction_index = w;

  for (int i = 0; i < w; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF) {
      int t = (int)tcc_ir_op_dest_imm(ir, q);
      if (t >= 0) {
        t = map[t > n ? n : t];
        tcc_ir_op_set_dest(ir, q, irop_make_imm32(-1, t, IROP_BTYPE_INT32));
      }
    }
  }
  for (int s = 0; s < ir->num_switch_tables; s++) {
    TCCIRSwitchTable *tbl = &ir->switch_tables[s];
    if (tbl->default_target >= 0)
      tbl->default_target = map[tbl->default_target > n ? n : tbl->default_target];
    for (int ti = 0; ti < tbl->num_entries; ti++)
      if (tbl->targets[ti] >= 0)
        tbl->targets[ti] = map[tbl->targets[ti] > n ? n : tbl->targets[ti]];
  }
  for (int b = 0; b < nb; b++) {
    IRBasicBlock *bb = &cfg->blocks[b];
    bb->start_idx = map[bb->start_idx > n ? n : bb->start_idx];
    bb->end_idx = map[bb->end_idx > n ? n : bb->end_idx];
    for (int i = bb->start_idx; i < bb->end_idx; i++)
      cfg->instr_to_block[i] = b;
  }
  cfg->num_instrs = w;
  tcc_ir_frame_scope_remap(ir, map, n, w);

  tcc_free(map);
  tcc_free(drop);
}
