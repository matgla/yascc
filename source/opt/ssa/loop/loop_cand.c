/*
 *  TCC IR - SSA loop: natural-loop candidate helpers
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

#include "ir.h"
#include "ssa_opt.h"
#include "loop_cand.h"

/* Requires header_b to dominate latch_b, so the backward walk cannot escape. */
void fie_collect_members(IRCFG *cfg, int header_b, int latch_b,
                                uint8_t *member)
{
  memset(member, 0, (size_t)cfg->num_blocks);
  member[header_b] = 1;
  if (latch_b == header_b)
    return;

  int *stack = tcc_malloc(sizeof(int) * (size_t)cfg->num_blocks);
  int sp = 0;
  member[latch_b] = 1;
  stack[sp++] = latch_b;
  while (sp > 0) {
    IRBasicBlock *bb = &cfg->blocks[stack[--sp]];
    for (int i = 0; i < bb->num_preds; i++) {
      int p = bb->preds[i];
      if (p >= 0 && p < cfg->num_blocks && !member[p]) {
        member[p] = 1;
        stack[sp++] = p;
      }
    }
  }
  tcc_free(stack);
}
/* `scratch` is a num_blocks caller-provided buffer. */
void lcs_collect_header_members(IRCFG *cfg, int header_b, uint8_t *member,
                                       uint8_t *scratch)
{
  memset(member, 0, (size_t)cfg->num_blocks);
  const IRBasicBlock *hb = &cfg->blocks[header_b];
  for (int pi = 0; pi < hb->num_preds; pi++) {
    const int b = hb->preds[pi];
    if (!tcc_ir_cfg_dominates(cfg, header_b, b))
      continue;
    fie_collect_members(cfg, header_b, b, scratch);
    for (int k = 0; k < cfg->num_blocks; k++)
      if (scratch[k])
        member[k] = 1;
  }
}

void lcs_mark_headers(IRCFG *cfg, uint8_t *is_header)
{
  int nb = cfg->num_blocks;
  /* 2: a loop a computed goto may enter in the middle, which no candidate
   * may copy or restructure */
  for (int b = 0; b < nb; b++) {
    IRBasicBlock *bb = &cfg->blocks[b];
    for (int si = 0; si < bb->num_succs; si++) {
      int h = bb->succs[si];
      if (h >= 0 && h < nb && tcc_ir_cfg_dominates(cfg, h, b))
        is_header[h] = tcc_ir_cfg_loop_has_label_block(cfg, h, b) ? 2 : is_header[h] ? is_header[h] : 1;
    }
  }
  if (cfg->label_block)
    for (int h = 0; h < nb; h++)
      if (is_header[h] == 2)
        is_header[h] = 0;
}

void lcs_mark_inner_headers(IRCFG *cfg, const uint8_t *is_header,
                            uint8_t *member, uint8_t *scratch, uint8_t *inner)
{
  int nb = cfg->num_blocks;
  int headers = 0;
  for (int h = 0; h < nb; h++)
    headers += is_header[h] != 0;
  for (int h2 = 0; h2 < nb && headers > 1; h2++) {
    if (!is_header[h2])
      continue;
    lcs_collect_header_members(cfg, h2, member, scratch);
    for (int h = 0; h < nb; h++)
      if (h != h2 && is_header[h] && member[h])
        inner[h] = 1;
  }
}

/* Contiguous single-entry span of the loop headed at header_b; max_span 0 = unbounded. */
int lcs_cand_span(TCCIRState *ir, IRCFG *cfg, int header_b, uint8_t *member,
                  uint8_t *scratch, int max_span, LcsSpan *out)
{
  lcs_collect_header_members(cfg, header_b, member, scratch);

  int eff_start = ir->next_instruction_index;
  int eff_end = -1;
  for (int b = 0; b < cfg->num_blocks; b++) {
    if (!member[b])
      continue;
    if (cfg->blocks[b].start_idx < eff_start)
      eff_start = cfg->blocks[b].start_idx;
    if (cfg->blocks[b].end_idx - 1 > eff_end)
      eff_end = cfg->blocks[b].end_idx - 1;
  }
  if (eff_end < eff_start)
    return 0;
  if (max_span && eff_end - eff_start > max_span)
    return 0;

  for (int i = eff_start; i <= eff_end; i++) {
    if (ir->compact_instructions[i].op == TCCIR_OP_NOP)
      continue;
    int b = cfg->instr_to_block[i];
    if (b < 0 || b >= cfg->num_blocks || !member[b])
      return 0;
  }
  for (int b = 0; b < cfg->num_blocks; b++) {
    if (member[b] && !tcc_ir_cfg_dominates(cfg, header_b, b))
      return 0;
  }

  int preheader = eff_start - 1;
  while (preheader >= 0) {
    int pop = ir->compact_instructions[preheader].op;
    if (pop != TCCIR_OP_JUMP && pop != TCCIR_OP_JUMPIF)
      break;
    preheader--;
  }
  out->start = eff_start;
  out->end = eff_end;
  out->header = cfg->blocks[header_b].start_idx;
  out->preheader = preheader;
  return 1;
}

static int lcs_outermost_pass(TCCIRState *ir, IRCFG *cfg, int stop_first,
                              LcsCandFn fn)
{
  if (!cfg || cfg->num_blocks <= 1)
    return 0;
  if (cfg->blocks[0].idom != 0)
    tcc_ir_cfg_compute_dominators(cfg);

  int nb = cfg->num_blocks;
  uint8_t *is_header = tcc_mallocz((size_t)nb);
  lcs_mark_headers(cfg, is_header);

  uint8_t *member = tcc_malloc((size_t)nb);
  uint8_t *scratch = tcc_malloc((size_t)nb);
  uint8_t *inner = tcc_mallocz((size_t)nb);

  /* Once per header, not once per pair: nothing below changes the CFG. */
  lcs_mark_inner_headers(cfg, is_header, member, scratch, inner);

  int fired = 0;
  for (int h = 0; h < nb && !(stop_first && fired); h++) {
    if (!is_header[h] || inner[h])
      continue;
    if (fn(ir, cfg, h, member, scratch))
      fired++;
  }

  tcc_free(is_header);
  tcc_free(member);
  tcc_free(scratch);
  tcc_free(inner);
  return fired;
}

/* Runs outermost loop candidates over an existing IRCFG kept in sync by fn. */
int lcs_run_outermost_cfg(TCCIRState *ir, IRCFG *cfg, int max_passes,
                          int stop_first, LcsCandFn fn)
{
  if (!ir || ir->next_instruction_index == 0 || !cfg || cfg->num_blocks <= 1)
    return 0;
  if (!tcc_ir_cfg_flat_has_backedge(ir))
    return 0;

  int total = 0;
  for (int pass = 0; pass < max_passes; pass++) {
    int fired = lcs_outermost_pass(ir, cfg, stop_first, fn);
    total += fired;
    if (!fired)
      break;
  }
  return total;
}
