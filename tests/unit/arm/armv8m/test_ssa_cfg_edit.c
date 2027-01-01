/*
 *  test_ssa_cfg_edit.c - unit tests for SSA CFG editing (cfg_edit.c)
 *
 *  Covers:
 *    - ssa_edit_begin / new_block / append / jump / commit
 *    - ssa_edit_copy_block (including JUMPIF splitting into two blocks)
 *    - ssa_edit_redirect (JUMP, JUMPIF taken/fallthrough, SWITCH_TABLE, NOP fallthrough)
 *    - ssa_edit_split_edge (critical edge, phi operand move)
 *    - ssa_edit_preheader (loop with two outside entries, two latches)
 *    - ssa_edit_repair (on-demand phi insertion, preserving def's own read)
 *    - ssa_edit_check (validating SSA form after each edit)
 *    - ssa_opt_block_order_from_after (new blocks placed behind `after`)
 *    - growing beyond initial array capacity
 */

#include "ssa_build.h"
#include "source/opt/ssa/include/ssa_opt.h"
#include "ut.h"

#define USING_GLOBALS
#include "tcc.h"
#include <limits.h>

#define I32 IROP_BTYPE_INT32

static IROperand mk_imm(int v)
{
  return irop_make_imm32(-1, v, I32);
}

static IROperand mk_tmp(int pos)
{
  return utb_temp(pos, I32);
}

static int32_t tmp_vr(int pos)
{
  return utb_vreg(mk_tmp(pos));
}

static void add_raw(TCCIRState *ir, TccIrOp op, IROperand d, IROperand s1, IROperand s2)
{
  int idx = ir->next_instruction_index;
  if (idx + 1 >= ir->compact_instructions_size) {
    int ns = ir->compact_instructions_size ? ir->compact_instructions_size * 2 : 64;
    ir->compact_instructions = tcc_realloc(ir->compact_instructions, ns * sizeof(IRQuadCompact));
    ir->compact_instructions_size = ns;
  }
  if (ir->iroperand_pool_count + 3 > ir->iroperand_pool_capacity)
    tcc_ir_pool_ensure(ir, 3);
  int base = ir->iroperand_pool_count;
  if (irop_config[op].has_dest)
    tcc_ir_pool_add(ir, d);
  if (irop_config[op].has_src1)
    tcc_ir_pool_add(ir, s1);
  if (irop_config[op].has_src2)
    tcc_ir_pool_add(ir, s2);
  IRQuadCompact *q = &ir->compact_instructions[idx];
  memset(q, 0, sizeof(*q));
  q->op = op;
  q->orig_index = tcc_ir_fresh_orig_index(ir);
  q->operand_base = base;
  ir->next_instruction_index = idx + 1;
}

static void set_jump_tgt(TCCIRState *ir, int idx, int tgt)
{
  tcc_ir_op_set_dest(ir, &ir->compact_instructions[idx], mk_imm(tgt));
}

static IRSSAOptCtx *make_ctx(TCCIRState *ir, IRCFG **out_cfg, IRSSAState **out_ssa)
{
  IRCFG *cfg = tcc_ir_cfg_build(ir);
  tcc_ir_cfg_compute_dominators(cfg);
  tcc_ir_cfg_compute_dom_frontiers(cfg);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
  IRSSAOptCtx *ctx = tcc_mallocz(sizeof(IRSSAOptCtx));
  tcc_ir_ssa_opt_init(ctx, ir, ssa, cfg);
  *out_cfg = cfg;
  *out_ssa = ssa;
  return ctx;
}

static void free_ctx(IRSSAOptCtx *ctx, TCCIRState *ir)
{
  tcc_ir_ssa_opt_free(ctx);
  if (ctx->ssa)
    tcc_ir_ssa_free(ctx->ssa);
  if (ctx->cfg)
    tcc_ir_cfg_free(ctx->cfg);
  tcc_free(ctx);
  utb_free(ir);
}

static IRPhiNode *add_phi_with_preds(IRSSAState *ssa, int blk, int32_t dest,
                                     const int32_t *vrs, const int *preds, int n)
{
  IRPhiNode *phi = tcc_mallocz(sizeof(IRPhiNode));
  phi->dest_vreg = dest;
  phi->orig_vreg = dest;
  phi->btype = I32;
  phi->num_operands = n;
  phi->cap_operands = n < 4 ? 4 : n;
  phi->operands = tcc_malloc(sizeof(IRPhiOperand) * phi->cap_operands);
  for (int i = 0; i < n; i++) {
    phi->operands[i].vreg = vrs[i];
    phi->operands[i].pred_block = preds[i];
  }
  phi->next = ssa->block_phis[blk];
  ssa->block_phis[blk] = phi;
  return phi;
}

/* ========================================================================
 * Test: new_block, forward jump, commit, block order, array growth
 * ======================================================================== */

UT_TEST(test_cfg_edit_new_blocks_and_growth)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 4;
  /* B0: t0 = 1; RETURN t0 */
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(0), mk_imm(1), IROP_NONE);
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_tmp(0), IROP_NONE);

  IRCFG *cfg = NULL;
  IRSSAState *ssa = NULL;
  IRSSAOptCtx *ctx = make_ctx(ir, &cfg, &ssa);
  int orig_nb = cfg->num_blocks;
  UT_ASSERT_EQ(orig_nb, 1);

  ssa_edit_begin(ctx);
  /* Append 20 new blocks to force realloc beyond initial capacity (16). */
  int first = ssa_edit_new_block(ctx, 0);
  UT_ASSERT_EQ(first, 1);
  ssa_edit_append(ctx, TCCIR_OP_ASSIGN, mk_tmp(1), mk_imm(10), IROP_NONE);
  /* Forward jump to a block created later in the same edit. */
  ssa_edit_jump(ctx, first + 19);
  for (int k = 1; k < 20; k++) {
    int b = ssa_edit_new_block(ctx, first + k - 1);
    UT_ASSERT_EQ(b, first + k);
    ssa_edit_jump(ctx, 0);
  }
  ssa_edit_commit(ctx);

  UT_ASSERT_EQ(ctx->cfg->num_blocks, orig_nb + 20);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  /* Verify block order places appended chain right after block 0. */
  int *order = ssa_opt_block_order_from_after(ctx->ssa, ctx->cfg->num_blocks);
  UT_ASSERT_EQ(order[0], 0);
  UT_ASSERT_EQ(order[1], 1);
  UT_ASSERT_EQ(order[20], 20);
  tcc_free(order);

  free_ctx(ctx, ir);
  return 0;
}

/* ========================================================================
 * Test: redirect JUMP, fall-through with/without NOP, and SWITCH_TABLE
 * ======================================================================== */

UT_TEST(test_cfg_edit_redirect_and_switch)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 5;

  /* B0 (idx 0): t0 = 1; NOP (falls through to B1, which is a jump target so CFG keeps them separate) */
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(0), mk_imm(1), IROP_NONE);
  add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);
  /* B1 (idx 2): t1 = 2; JUMP B3 (idx 6) */
  int b1 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(1), mk_imm(2), IROP_NONE);
  int j1 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(0), IROP_NONE, IROP_NONE);
  /* B2 (idx 4): t2 = 3; JUMP B1 (idx 2) so B1 is a leader */
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(2), mk_imm(3), IROP_NONE);
  int j2 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(0), IROP_NONE, IROP_NONE);
  /* B3 (idx 6): RETURN t0 */
  int b3 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_tmp(0), IROP_NONE);

  set_jump_tgt(ir, j1, b3);
  set_jump_tgt(ir, j2, b1);

  IRCFG *cfg = NULL;
  IRSSAState *ssa = NULL;
  IRSSAOptCtx *ctx = make_ctx(ir, &cfg, &ssa);
  UT_ASSERT_EQ(cfg->num_blocks, 4);

  ssa_edit_begin(ctx);
  int nb = ssa_edit_new_block(ctx, 0);
  ssa_edit_jump(ctx, 3);
  /* Redirect B0's fall-through (has trailing NOP) to nb. */
  UT_ASSERT_EQ(ssa_edit_redirect(ctx, 0, 1, nb), 1);
  /* Redirect B1's JUMP from B3 to B2. */
  UT_ASSERT_EQ(ssa_edit_redirect(ctx, 1, 3, 2), 1);
  /* Wrong old_to is refused. */
  UT_ASSERT_EQ(ssa_edit_redirect(ctx, 2, 0, nb), 0);
  ssa_edit_commit(ctx);

  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(ctx->cfg->num_blocks, 5);
  UT_ASSERT_EQ(ctx->cfg->blocks[0].num_succs, 1);
  UT_ASSERT_EQ(ctx->cfg->blocks[0].succs[0], nb);

  free_ctx(ctx, ir);

  /* Switch redirect test */
  ir = utb_new();
  ir->next_temporary_variable = 4;
  TCCIRSwitchTable tbl;
  memset(&tbl, 0, sizeof(tbl));
  tbl.num_entries = 2;
  tbl.min_val = 0;
  tbl.max_val = 1;
  tbl.targets = tcc_malloc(sizeof(*tbl.targets) * 2);
  tbl.targets[0] = 1; tbl.targets[1] = 2;
  tbl.default_target = 1;
  ir->switch_tables = tcc_malloc(sizeof(tbl));
  ir->switch_tables[0] = tbl;
  ir->switch_tables_capacity = 1;
  ir->num_switch_tables = 1;

  add_raw(ir, TCCIR_OP_SWITCH_TABLE, IROP_NONE, mk_tmp(0), mk_imm(0));
  /* B1 (idx 1): RETURN 10 */
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_imm(10), IROP_NONE);
  /* B2 (idx 2): RETURN 20 */
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_imm(20), IROP_NONE);

  ctx = make_ctx(ir, &cfg, &ssa);
  UT_ASSERT_EQ(cfg->num_blocks, 3);
  ssa_edit_begin(ctx);
  int sw_new = ssa_edit_new_block(ctx, 0);
  ssa_edit_jump(ctx, 1);
  UT_ASSERT_EQ(ssa_edit_redirect(ctx, 0, 1, sw_new), 1);
  ssa_edit_commit(ctx);
  UT_ASSERT_EQ(ir->switch_tables[0].targets[0], ctx->cfg->blocks[sw_new].start_idx);
  UT_ASSERT_EQ(ir->switch_tables[0].default_target, ctx->cfg->blocks[sw_new].start_idx);
  UT_ASSERT_EQ(ir->switch_tables[0].targets[1], ctx->cfg->blocks[2].start_idx);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  free_ctx(ctx, ir);
  return 0;
}

/* ========================================================================
 * Test: split_edge on a critical edge keeps phi operands
 * ======================================================================== */

UT_TEST(test_cfg_edit_split_edge)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 4;

  /* B0: JUMPIF -> B2 (idx 2), fallthrough -> B1 (idx 1) */
  int jif = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMPIF, mk_imm(0), mk_tmp(0), IROP_NONE);
  /* B1 (idx 1): t1 = 1; NOP (fallthrough to B2) */
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(1), mk_imm(1), IROP_NONE);
  add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);
  /* B2 (idx 3): RETURN t2 (phi of t0 from B0, t1 from B1) */
  int b2 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_tmp(2), IROP_NONE);
  set_jump_tgt(ir, jif, b2);

  IRCFG *cfg = NULL;
  IRSSAState *ssa = NULL;
  IRSSAOptCtx *ctx = make_ctx(ir, &cfg, &ssa);
  int32_t pv[2] = { tmp_vr(0), tmp_vr(1) };
  int pp[2] = { 0, 1 };
  add_phi_with_preds(ssa, 2, tmp_vr(2), pv, pp, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  ssa_edit_begin(ctx);
  /* Fall-through of JUMPIF (B0 -> B1) must be refused. */
  UT_ASSERT_EQ(ssa_edit_split_edge(ctx, 0, 1), -1);
  /* Taken edge of JUMPIF (B0 -> B2) is critical: split it. */
  int mid = ssa_edit_split_edge(ctx, 0, 2);
  UT_ASSERT(mid >= 3);
  ssa_edit_commit(ctx);

  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  /* B2's phi should now reference `mid` instead of 0. */
  IRPhiNode *phi = ctx->ssa->block_phis[2];
  UT_ASSERT(phi != NULL);
  int found_mid = 0;
  for (int k = 0; k < phi->num_operands; k++)
    if (phi->operands[k].pred_block == mid)
      found_mid = 1;
  UT_ASSERT_EQ(found_mid, 1);

  free_ctx(ctx, ir);
  return 0;
}

/* ========================================================================
 * Test: copy_block with JUMPIF splits into two blocks
 * ======================================================================== */

UT_TEST(test_cfg_edit_copy_block_jumpif)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 4;

  /* B0: t0 = 5; JUMPIF -> B2 (idx 4) */
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(0), mk_imm(5), IROP_NONE);
  int jif = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMPIF, mk_imm(0), mk_tmp(0), IROP_NONE);
  /* B1 (idx 2): RETURN 1 */
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_imm(1), IROP_NONE);
  /* B2 (idx 3): RETURN t0 */
  int b2 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_tmp(0), IROP_NONE);
  set_jump_tgt(ir, jif, b2);

  IRCFG *cfg = NULL;
  IRSSAState *ssa = NULL;
  IRSSAOptCtx *ctx = make_ctx(ir, &cfg, &ssa);
  int32_t map[8];
  for (int i = 0; i < 8; i++) map[i] = -1;

  ssa_edit_begin(ctx);
  int copy_b = ssa_edit_copy_block(ctx, 0, 0, map, 8);
  UT_ASSERT_EQ(copy_b, 3);
  UT_ASSERT(map[0] >= 0 && map[0] != tmp_vr(0));
  ssa_edit_commit(ctx);

  /* JUMPIF copy creates 2 blocks: copy_b and copy_b + 1 (fallthrough stub). */
  UT_ASSERT_EQ(ctx->cfg->num_blocks, 5);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  free_ctx(ctx, ir);
  return 0;
}

/* ========================================================================
 * Test: preheader for a loop with two outside entries and two latches
 * ======================================================================== */

UT_TEST(test_cfg_edit_preheader_two_entries_two_latches)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 8;

  /* B0 (idx 0): JUMPIF -> B2 (second entry) */
  int j0 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMPIF, mk_imm(0), mk_tmp(0), IROP_NONE);
  /* B1 (idx 1): t1 = 10; JUMP B3 (header) */
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(1), mk_imm(10), IROP_NONE);
  int j1 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(0), IROP_NONE, IROP_NONE);
  /* B2 (idx 3): t2 = 20; JUMP B3 (header) */
  int b2 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(2), mk_imm(20), IROP_NONE);
  int j2 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(0), IROP_NONE, IROP_NONE);
  /* B3 (idx 5, header): JUMPIF -> B5 (exit) */
  int b3 = ir->next_instruction_index;
  int j3 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMPIF, mk_imm(0), mk_tmp(3), IROP_NONE);
  /* B4 (idx 6, latch 1): JUMPIF -> B3 (header) */
  int j4 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMPIF, mk_imm(0), mk_tmp(0), IROP_NONE);
  /* B5 (idx 7, latch 2): JUMP B3 (header) */
  int j5 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(0), IROP_NONE, IROP_NONE);
  /* B6 (idx 8, exit): RETURN t3 */
  int b6 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_tmp(3), IROP_NONE);

  set_jump_tgt(ir, j0, b2);
  set_jump_tgt(ir, j1, b3);
  set_jump_tgt(ir, j2, b3);
  set_jump_tgt(ir, j3, b6);
  set_jump_tgt(ir, j4, b3);
  set_jump_tgt(ir, j5, b3);

  IRCFG *cfg = NULL;
  IRSSAState *ssa = NULL;
  IRSSAOptCtx *ctx = make_ctx(ir, &cfg, &ssa);
  int32_t pv[4] = { tmp_vr(1), tmp_vr(2), tmp_vr(3), tmp_vr(3) };
  int32_t pv2[4] = { tmp_vr(2), tmp_vr(1), tmp_vr(4), tmp_vr(4) };
  int pp[4] = { 1, 2, 4, 5 };
  add_phi_with_preds(ssa, 3, tmp_vr(3), pv, pp, 4);
  add_phi_with_preds(ssa, 3, tmp_vr(4), pv2, pp, 4);
  tcc_ir_ssa_opt_rebuild(ctx);

  ssa_edit_begin(ctx);
  int ph = ssa_edit_preheader(ctx, 3);
  UT_ASSERT(ph >= 7);
  ssa_edit_commit(ctx);

  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  /* Preheader should hold two phis merging outside entries for both carriers. */
  UT_ASSERT(ctx->ssa->block_phis[ph] != NULL);
  UT_ASSERT(ctx->ssa->block_phis[ph]->next != NULL);
  UT_ASSERT_EQ(ctx->ssa->block_phis[ph]->num_operands, 2);
  UT_ASSERT_EQ(ctx->ssa->block_phis[ph]->next->num_operands, 2);
  /* Both header phis should now have 3 preds: ph, 4, 5. */
  UT_ASSERT_EQ(ctx->ssa->block_phis[3]->num_operands, 3);
  UT_ASSERT_EQ(ctx->ssa->block_phis[3]->next->num_operands, 3);

  free_ctx(ctx, ir);
  return 0;
}

/* ========================================================================
 * Test: ssa_edit_repair inserts phi at join and keeps def's own read
 * ======================================================================== */

UT_TEST(test_cfg_edit_repair_diamond)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 4;

  /* B0: t0 = 1; JUMPIF -> B2 */
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(0), mk_imm(1), IROP_NONE);
  int j0 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMPIF, mk_imm(0), mk_tmp(0), IROP_NONE);
  /* B1: t1 = t0 + 5; JUMP B3 */
  add_raw(ir, TCCIR_OP_ADD, mk_tmp(1), mk_tmp(0), mk_imm(5));
  int j1 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(0), IROP_NONE, IROP_NONE);
  /* B2: t2 = 9; JUMP B3 */
  int b2 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(2), mk_imm(9), IROP_NONE);
  int j2 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(0), IROP_NONE, IROP_NONE);
  /* B3: RETURN t0  (should become phi(t1 from B1, t2 from B2)) */
  int b3 = ir->next_instruction_index;
  int ret_i = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_tmp(0), IROP_NONE);

  set_jump_tgt(ir, j0, b2);
  set_jump_tgt(ir, j1, b3);
  set_jump_tgt(ir, j2, b3);

  IRCFG *cfg = NULL;
  IRSSAState *ssa = NULL;
  IRSSAOptCtx *ctx = make_ctx(ir, &cfg, &ssa);

  int32_t defs[3] = { tmp_vr(0), tmp_vr(1), tmp_vr(2) };
  ssa_edit_repair(ctx, defs, 3);

  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  /* B1's ADD t1 = t0 + 5 must keep reading t0 (the def's own read). */
  IROperand add_s1 = tcc_ir_op_get_src1(ir, &ir->compact_instructions[2]);
  UT_ASSERT_EQ(irop_get_vreg(add_s1), tmp_vr(0));
  /* B3 must now have a phi and RETURN must read the phi's dest. */
  UT_ASSERT(ctx->ssa->block_phis[3] != NULL);
  IROperand ret_s1 = tcc_ir_op_get_src1(ir, &ir->compact_instructions[ret_i]);
  UT_ASSERT_EQ(irop_get_vreg(ret_s1), ctx->ssa->block_phis[3]->dest_vreg);

  free_ctx(ctx, ir);
  return 0;
}

/* ========================================================================
 * Test: ssa_edit_repair on a cyclic block that reads before defining defs[1]
 *       (regression for while-loop body+latch single-block rotation)
 * ======================================================================== */

UT_TEST(test_cfg_edit_repair_cycle_local_def)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 6;

  /* B0 (idx 0): t0 = 0; NOP (fallthrough to B1) */
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(0), mk_imm(0), IROP_NONE);
  add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);
  /* B1 (idx 2, loop body + latch):
   *   t1 = t0 + 10   (reads t0 BEFORE t2's def!)
   *   t2 = t0 + 1    (defines defs[1] = t2!)
   *   JUMPIF t1 -> B3 (exit) */
  int b1 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_ADD, mk_tmp(1), mk_tmp(0), mk_imm(10));
  add_raw(ir, TCCIR_OP_ADD, mk_tmp(2), mk_tmp(0), mk_imm(1));
  int jif = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMPIF, mk_imm(0), mk_tmp(1), IROP_NONE);
  /* B2 (idx 5, single-pred back-edge stub): JUMP B1 */
  int jback = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(0), IROP_NONE, IROP_NONE);
  /* B3 (idx 6, exit): RETURN t0 */
  int b3 = ir->next_instruction_index;
  int ret_i = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_tmp(0), IROP_NONE);

  set_jump_tgt(ir, jif, b3);
  set_jump_tgt(ir, jback, b1);

  IRCFG *cfg = NULL;
  IRSSAState *ssa = NULL;
  IRSSAOptCtx *ctx = make_ctx(ir, &cfg, &ssa);
  UT_ASSERT_EQ(cfg->num_blocks, 4);

  int32_t defs[2] = { tmp_vr(0), tmp_vr(2) };
  ssa_edit_repair(ctx, defs, 2);

  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  /* B1 must get a non-trivial phi joining t0 (from B0) and t2 (from B2). */
  UT_ASSERT(ctx->ssa->block_phis[1] != NULL);
  int32_t phi_vr = ctx->ssa->block_phis[1]->dest_vreg;
  UT_ASSERT(phi_vr != tmp_vr(0) && phi_vr != tmp_vr(2));
  UT_ASSERT_EQ(irop_get_vreg(tcc_ir_op_get_src1(ir, &ir->compact_instructions[b1])), phi_vr);
  UT_ASSERT_EQ(irop_get_vreg(tcc_ir_op_get_src1(ir, &ir->compact_instructions[b1 + 1])), phi_vr);
  /* B3 (single pred B1, after t2's def) must read t2 directly with no phi. */
  UT_ASSERT(ctx->ssa->block_phis[3] == NULL);
  UT_ASSERT_EQ(irop_get_vreg(tcc_ir_op_get_src1(ir, &ir->compact_instructions[ret_i])), tmp_vr(2));

  free_ctx(ctx, ir);
  return 0;
}

/* ========================================================================
 * Test: ssa_edit_repair cascading trivial-phi removal when ob_1 < ob_2
 *       deletes `same` (phi[1]) before phi[2] has substituted `pv` (phi[3])
 *       (regression for 194_fuzz_ssa_ternary_multidef_temp + block shuffle)
 * ======================================================================== */

UT_TEST(test_cfg_edit_repair_cascading_trivial_phi)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 6;

  /* B0 -> B2; B2 -> B1; B1 -> B3; B3 -> {B1, B2, B3, B4}; B4 defines t1.
   * All 5 blocks are reachable from B0, and:
   *   preds(B1) = {2, 3}, preds(B2) = {0, 3}, preds(B3) = {1, 3}. */
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(0), mk_imm(42), IROP_NONE);
  int j0_2 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(0), IROP_NONE, IROP_NONE);

  /* B1: JUMP B3 */
  int b1 = ir->next_instruction_index;
  int j1_3 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(0), IROP_NONE, IROP_NONE);

  /* B2: JUMP B1 */
  int b2 = ir->next_instruction_index;
  int j2_1 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(0), IROP_NONE, IROP_NONE);

  /* B3: t2 = t0 + 1; SWITCH_TABLE -> {B1, B2, B3}, default B4 */
  int b3 = ir->next_instruction_index;
  int read_i = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_ADD, mk_tmp(2), mk_tmp(0), mk_imm(1));
  add_raw(ir, TCCIR_OP_SWITCH_TABLE, IROP_NONE, mk_tmp(4), IROP_NONE);

  /* B4: t1 = 99 (second def in defs[] so repair runs); RETURN t2 */
  int b4 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(1), mk_imm(99), IROP_NONE);
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_tmp(2), IROP_NONE);

  set_jump_tgt(ir, j0_2, b2);
  set_jump_tgt(ir, j1_3, b3);
  set_jump_tgt(ir, j2_1, b1);

  TCCIRSwitchTable tbl;
  memset(&tbl, 0, sizeof(tbl));
  tbl.num_entries = 3;
  tbl.min_val = 0;
  tbl.max_val = 2;
  tbl.targets = tcc_malloc(sizeof(*tbl.targets) * 3);
  tbl.targets[0] = b1;
  tbl.targets[1] = b2;
  tbl.targets[2] = b3;
  tbl.default_target = b4;
  ir->switch_tables = tcc_malloc(sizeof(tbl));
  ir->switch_tables[0] = tbl;
  ir->switch_tables_capacity = 1;
  ir->num_switch_tables = 1;

  IRCFG *cfg = NULL;
  IRSSAState *ssa = NULL;
  IRSSAOptCtx *ctx = make_ctx(ir, &cfg, &ssa);
  UT_ASSERT_EQ(cfg->num_blocks, 5);

  int32_t defs[2] = { tmp_vr(0), tmp_vr(1) };
  ssa_edit_repair(ctx, defs, 2);

  /* All three phis (B1, B2, B3) are dominated solely by B0's t0; cascading
   * trivial-phi removal must collapse all three to t0 without leaving a stale
   * deleted phi vreg in B2. */
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT(ctx->ssa->block_phis[1] == NULL);
  UT_ASSERT(ctx->ssa->block_phis[2] == NULL);
  UT_ASSERT(ctx->ssa->block_phis[3] == NULL);
  UT_ASSERT_EQ(irop_get_vreg(tcc_ir_op_get_src1(ir, &ir->compact_instructions[read_i])), tmp_vr(0));

  free_ctx(ctx, ir);
  return 0;
}

/* ========================================================================
 * Test: unreachable predecessor on loop header (preheader) and join (repair)
 * ======================================================================== */

UT_TEST(test_cfg_edit_unreachable_predecessor)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 8;

  /* B0 (reachable entry): t0 = 7; JUMP B2 (header)
   * B1 (unreachable pred!): t1 = 99; JUMP B2 (header)
   * B2 (header, preds {0, 1, 3}): JUMPIF c -> B4 (exit), fallthrough B3
   * B3 (latch): t3 = t2 + 1; JUMP B2
   * B4 (exit, preds {2, 5}): RETURN t0
   * B5 (second unreachable pred into exit!): JUMP B4 */
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(0), mk_imm(7), IROP_NONE);
  int j0_2 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(0), IROP_NONE, IROP_NONE);

  /* B1 (unreachable): t1 = 99; JUMP B2 */
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(1), mk_imm(99), IROP_NONE);
  int j1_2 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(0), IROP_NONE, IROP_NONE);

  /* B2 (header): JUMPIF -> B4 */
  int b2 = ir->next_instruction_index;
  int j2_4 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMPIF, mk_imm(0), mk_tmp(2), IROP_NONE);

  /* B3 (latch): t3 = t2 + 1; JUMP B2 */
  add_raw(ir, TCCIR_OP_ADD, mk_tmp(3), mk_tmp(2), mk_imm(1));
  int j3_2 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(0), IROP_NONE, IROP_NONE);

  /* B4 (exit): RETURN t0 */
  int b4 = ir->next_instruction_index;
  int ret_i = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_tmp(0), IROP_NONE);

  /* B5 (unreachable): JUMP B4 */
  int j5_4 = ir->next_instruction_index;
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(0), IROP_NONE, IROP_NONE);

  set_jump_tgt(ir, j0_2, b2);
  set_jump_tgt(ir, j1_2, b2);
  set_jump_tgt(ir, j2_4, b4);
  set_jump_tgt(ir, j3_2, b2);
  set_jump_tgt(ir, j5_4, b4);

  IRCFG *cfg = NULL;
  IRSSAState *ssa = NULL;
  IRSSAOptCtx *ctx = make_ctx(ir, &cfg, &ssa);
  UT_ASSERT_EQ(cfg->num_blocks, 6);
  UT_ASSERT(cfg->dom_tin[1] < 0);
  UT_ASSERT(cfg->dom_tin[5] < 0);

  int32_t pv[3] = { tmp_vr(0), tmp_vr(1), tmp_vr(3) };
  int pp[3] = { 0, 1, 3 };
  add_phi_with_preds(ssa, 2, tmp_vr(2), pv, pp, 3);
  tcc_ir_ssa_opt_rebuild(ctx);

  ssa_edit_begin(ctx);
  int ph = ssa_edit_preheader(ctx, 2);
  UT_ASSERT(ph >= 6);
  ssa_edit_commit(ctx);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  /* Repair {t0 (reachable B0), t3 (reachable B3)} into B4 (which also has
   * unreachable pred B5). */
  int32_t defs[2] = { tmp_vr(0), tmp_vr(3) };
  ssa_edit_repair(ctx, defs, 2);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT(ctx->ssa->block_phis[4] != NULL);
  UT_ASSERT_EQ(irop_get_vreg(tcc_ir_op_get_src1(ir, &ir->compact_instructions[ret_i])),
               ctx->ssa->block_phis[4]->dest_vreg);

  free_ctx(ctx, ir);
  return 0;
}


/* ========================================================================
 * Test: copy_block preserves 4th pool slot (IROP_A_SLOT3, e.g. LOAD_INDEXED)
 * ======================================================================== */

UT_TEST(test_cfg_edit_copy_block_slot3)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 6;

  /* B0: t0 = P0; t1 = 2; t2 = LOAD_INDEXED(t0, t1, scale=2);
   *     t3 = t2 + 1; RETURN t3 */
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(0), utb_param(0, I32), IROP_NONE);
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(1), mk_imm(2), IROP_NONE);
  {
    int idx = ir->next_instruction_index;
    if (ir->iroperand_pool_count + 4 > ir->iroperand_pool_capacity)
      tcc_ir_pool_ensure(ir, 4);
    int base = ir->iroperand_pool_count;
    tcc_ir_pool_add(ir, mk_tmp(2));
    tcc_ir_pool_add(ir, mk_tmp(0));
    tcc_ir_pool_add(ir, mk_tmp(1));
    tcc_ir_pool_add(ir, mk_imm(2)); /* scale = 2 */
    IRQuadCompact *q = &ir->compact_instructions[idx];
    memset(q, 0, sizeof(*q));
    q->op = TCCIR_OP_LOAD_INDEXED;
    q->orig_index = tcc_ir_fresh_orig_index(ir);
    q->operand_base = base;
    ir->next_instruction_index = idx + 1;
  }
  add_raw(ir, TCCIR_OP_ADD, mk_tmp(3), mk_tmp(2), mk_imm(1));
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_tmp(3), IROP_NONE);

  IRCFG *cfg = NULL;
  IRSSAState *ssa = NULL;
  IRSSAOptCtx *ctx = make_ctx(ir, &cfg, &ssa);

  ssa_edit_begin(ctx);
  int32_t map[16];
  for (int i = 0; i < 16; i++)
    map[i] = -1;
  int cb = ssa_edit_copy_block(ctx, 0, 0, map, 16);
  ssa_edit_commit(ctx);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  int found_copy_scale2 = 0;
  for (int i = ctx->cfg->blocks[cb].start_idx; i < ctx->cfg->blocks[cb].end_idx; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_LOAD_INDEXED) {
      IROperand sc = ir->iroperand_pool[q->operand_base + 3];
      if (irop_is_immediate(sc) && irop_get_imm32(sc) == 2)
        found_copy_scale2 = 1;
    }
  }
  UT_ASSERT_EQ(found_copy_scale2, 1);

  free_ctx(ctx, ir);
  return 0;
}

/* One TEMP defined by `op` from `src`, resolved: 0 when it is no constant. */
static int resolve_one(TccIrOp op, IROperand d, IROperand mid, IROperand imm, int shifted, int64_t *out)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 4;
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(0), imm, IROP_NONE);
  add_raw(ir, op, d, mid, IROP_NONE);
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, d, IROP_NONE);
  if (shifted) {
    ir->barrel_shifts_len = ir->max_orig_index + 1;
    ir->barrel_shifts = tcc_mallocz(ir->barrel_shifts_len);
    ir->barrel_shifts[ir->compact_instructions[1].orig_index] = (1 << 5) | 4;
  }
  IRCFG *cfg;
  IRSSAState *ssa;
  IRSSAOptCtx *ctx = make_ctx(ir, &cfg, &ssa);
  int ok = ssa_opt_resolve_vreg_const(ctx, irop_get_vreg(d), NULL, out);
  if (shifted) {
    tcc_free(ir->barrel_shifts);
    ir->barrel_shifts = NULL;
    ir->barrel_shifts_len = 0;
  }
  free_ctx(ctx, ir);
  return ok;
}

UT_TEST(test_resolve_const_copies)
{
  int64_t v = 0;
  IROperand narrow = utb_temp(0, IROP_BTYPE_INT8), wide = utb_temp(1, IROP_BTYPE_INT64);

  UT_ASSERT(resolve_one(TCCIR_OP_ASSIGN, mk_tmp(1), mk_tmp(0), mk_imm(-3), 0, &v));
  UT_ASSERT_EQ((int)v, -3);
  /* a narrow LOAD extends as its source says, an ASSIGN moves the bits */
  UT_ASSERT(resolve_one(TCCIR_OP_LOAD, mk_tmp(1), narrow, mk_imm(200), 0, &v));
  UT_ASSERT_EQ((int)v, -56);
  narrow.is_unsigned = 1;
  UT_ASSERT(resolve_one(TCCIR_OP_LOAD, mk_tmp(1), narrow, mk_imm(300), 0, &v));
  UT_ASSERT_EQ((int)v, 44);
  UT_ASSERT(resolve_one(TCCIR_OP_ASSIGN, mk_tmp(1), narrow, mk_imm(300), 0, &v));
  UT_ASSERT_EQ((int)v, 300);
  /* a 32 -> 64-bit copy zero-extends: -3 would be wrong */
  UT_ASSERT(!resolve_one(TCCIR_OP_ASSIGN, wide, mk_tmp(0), mk_imm(-3), 0, &v));
  /* the copy shifts its source */
  UT_ASSERT(!resolve_one(TCCIR_OP_ASSIGN, mk_tmp(1), mk_tmp(0), mk_imm(5), 1, &v));
  return 0;
}

UT_TEST(test_addr_root)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 8;
  IROperand slot = irop_make_stackoff(-1, -32, 0, 0, I32), held = irop_make_stackoff(-1, -32, 1, 0, I32);
  add_raw(ir, TCCIR_OP_LEA, mk_tmp(0), slot, IROP_NONE);
  add_raw(ir, TCCIR_OP_ADD, mk_tmp(1), mk_tmp(0), mk_imm(12));
  add_raw(ir, TCCIR_OP_SUB, mk_tmp(2), mk_tmp(1), mk_imm(4));
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(3), held, IROP_NONE); /* the address is in the slot */
  add_raw(ir, TCCIR_OP_MUL, mk_tmp(4), mk_tmp(0), mk_imm(3));
  add_raw(ir, TCCIR_OP_ADD, mk_tmp(5), mk_tmp(4), mk_imm(8));
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(6), mk_tmp(2), IROP_NONE);
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(6), mk_tmp(1), IROP_NONE);
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_tmp(6), IROP_NONE);
  IRCFG *cfg;
  IRSSAState *ssa;
  IRSSAOptCtx *ctx = make_ctx(ir, &cfg, &ssa);

  IROperand root;
  int64_t off;
  int frame = 0;
  int32_t slot_vr;
  UT_ASSERT(ssa_opt_addr_root(ctx, tmp_vr(2), &root, &off));
  UT_ASSERT_EQ(irop_get_tag(root), IROP_TAG_STACKOFF);
  UT_ASSERT_EQ((int)off, 8);
  UT_ASSERT(ssa_opt_resolve_frame_addr(ctx, tmp_vr(2), &frame, &slot_vr));
  UT_ASSERT_EQ(frame, -24);
  UT_ASSERT_EQ(ssa_opt_resolve_lea_stackloc(ctx, tmp_vr(2)), -24);
  UT_ASSERT(!ssa_opt_resolve_frame_addr(ctx, tmp_vr(3), &frame, &slot_vr));
  UT_ASSERT_EQ(ssa_opt_resolve_lea_stackloc(ctx, tmp_vr(3)), INT_MIN);
  /* no address instruction: the TEMP is the root */
  UT_ASSERT(ssa_opt_addr_root(ctx, tmp_vr(5), &root, &off));
  UT_ASSERT_EQ(irop_get_vreg(root), tmp_vr(4));
  UT_ASSERT_EQ((int)off, 8);
  UT_ASSERT(!ssa_opt_addr_root(ctx, tmp_vr(6), &root, &off));
  free_ctx(ctx, ir);
  return 0;
}

UT_TEST(test_resolve_const_phi_and_member)
{
  for (int other = 7; other <= 8; other++) {
    /* B0: t0 = 7; JUMPIF -> B2.  B1: t1 = other; JUMP B3.  B2: t2 = 7.  B3: t3 = phi; t4 = t3 & 6 */
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 5;
    add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(0), mk_imm(7), IROP_NONE);
    add_raw(ir, TCCIR_OP_JUMPIF, mk_imm(4), mk_tmp(0), IROP_NONE);
    add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(1), mk_imm(other), IROP_NONE);
    add_raw(ir, TCCIR_OP_JUMP, mk_imm(5), IROP_NONE, IROP_NONE);
    add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(2), mk_imm(7), IROP_NONE);
    add_raw(ir, TCCIR_OP_AND, mk_tmp(4), mk_tmp(3), mk_imm(6));
    add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_tmp(4), IROP_NONE);
    IRCFG *cfg;
    IRSSAState *ssa;
    IRSSAOptCtx *ctx = make_ctx(ir, &cfg, &ssa);
    int b1 = cfg->instr_to_block[2], b2 = cfg->instr_to_block[4], b3 = cfg->instr_to_block[5];
    int32_t vrs[2] = {tmp_vr(1), tmp_vr(2)};
    int preds[2] = {b1, b2};
    IRPhiNode *phi = add_phi_with_preds(ssa, b3, tmp_vr(3), vrs, preds, 2);
    tcc_ir_ssa_opt_rebuild(ctx);

    int64_t v = 0;
    UT_ASSERT_EQ(ssa_opt_resolve_vreg_const(ctx, tmp_vr(4), NULL, &v), other == 7);
    if (other == 7)
      UT_ASSERT_EQ((int)v, 6);
    uint8_t blocks[8] = {0};
    blocks[b1] = 1;
    UT_ASSERT(!ssa_opt_resolve_vreg_const(ctx, tmp_vr(4), blocks, &v));
    UT_ASSERT(ssa_opt_resolve_phi_const(ctx, phi, blocks, &v));
    UT_ASSERT_EQ((int)v, 7);
    free_ctx(ctx, ir);
  }
  return 0;
}

/* When a previously folded check leaves an unreachable all-NOP block (was TRAP)
 * falling through into a reachable block `B_use` (`-fsanitize=bounds` after
 * `ssa:vrp` + `ssa:dce`), `ssa_edit_repair` must collapse the trivial PHI at
 * `B_use` rather than keeping `PHI(reachable: t1, unreachable: defs[0])`. */
UT_TEST(test_repair_ignores_unreachable_pred_fallthrough)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 6;

  /* B0 [0..1]: t0 = 10; JUMP -> 3
   * B1 [2..2]: TRAP (will be NOP'd, creating unreachable fallthrough B2 -> B3!)
   * B2 [3..4]: t1 = 20; JUMP -> 6
   * B3 [5..5]: TRAP (unreachable -> NOP -> falls through into B4!)
   * B4 [6..6]: RETURNVALUE t0 (should repair to t1 with NO phi on B4!) */
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(0), mk_imm(10), IROP_NONE);       /* 0 (B0) */
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(3), IROP_NONE, IROP_NONE);          /* 1 */
  add_raw(ir, TCCIR_OP_TRAP, IROP_NONE, IROP_NONE, IROP_NONE);          /* 2 (B1) */
  add_raw(ir, TCCIR_OP_ASSIGN, mk_tmp(1), mk_imm(20), IROP_NONE);       /* 3 (B2) */
  add_raw(ir, TCCIR_OP_JUMP, mk_imm(6), IROP_NONE, IROP_NONE);          /* 4 */
  add_raw(ir, TCCIR_OP_TRAP, IROP_NONE, IROP_NONE, IROP_NONE);          /* 5 (B3) */
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_tmp(0), IROP_NONE);   /* 6 (B4) */

  IRCFG *cfg = NULL;
  IRSSAState *ssa = NULL;
  IRSSAOptCtx *ctx = make_ctx(ir, &cfg, &ssa);
  UT_ASSERT_EQ(cfg->num_blocks, 5);

  /* Simulate ssa:dce NOPing unreachable TRAPs at 2 and 5, followed by commit. */
  ssa_opt_nop_instr(ctx, 2);
  ssa_opt_nop_instr(ctx, 5);
  ssa_edit_begin(ctx);
  ssa_edit_commit(ctx);

  int32_t defs[2] = {tmp_vr(0), tmp_vr(1)};
  ssa_edit_repair(ctx, defs, 2);
  tcc_ir_ssa_opt_rebuild(ctx);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  /* B4's only reachable predecessor is B2 (t1): B4 must have NO phi and read t1 directly. */
  UT_ASSERT(ctx->ssa->block_phis[4] == NULL);
  UT_ASSERT_EQ(tcc_ir_op_src1_vreg(ir, &ir->compact_instructions[6]), tmp_vr(1));

  free_ctx(ctx, ir);
  return 0;
}

UT_TEST(test_ssa_global_deref_cse_and_bitfield_narrow_keep_ssa)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);
  tcc_ir_temp_intervals_resize(ir, 16);
  ir->next_temporary_variable = 10;
  Sym gsym = {0};
  uint32_t sidx = tcc_ir_pool_add_symref(ir, &gsym, 0, 0);
  IROperand gread = irop_make_symref(-1, sidx, 1, IROP_BTYPE_INT32);
  IROperand gwrite = irop_make_symref(-1, sidx, 1, IROP_BTYPE_INT32);

  /* Byte bitfield [8..15] RMW: g.k = (g.k + 1) & 0xff */
  add_raw(ir, TCCIR_OP_SHL, mk_tmp(0), gread, mk_imm(16));
  add_raw(ir, TCCIR_OP_SHR, mk_tmp(1), mk_tmp(0), mk_imm(24));
  add_raw(ir, TCCIR_OP_ADD, mk_tmp(2), mk_tmp(1), mk_imm(1));
  add_raw(ir, TCCIR_OP_AND, mk_tmp(3), mk_tmp(2), mk_imm(255));
  add_raw(ir, TCCIR_OP_SHL, mk_tmp(4), mk_tmp(3), mk_imm(8));
  add_raw(ir, TCCIR_OP_AND, mk_tmp(5), gread, mk_imm((int32_t)0xFFFF00FFu));
  add_raw(ir, TCCIR_OP_OR, mk_tmp(6), mk_tmp(4), mk_tmp(5));
  add_raw(ir, TCCIR_OP_STORE, gwrite, mk_tmp(6), IROP_NONE);
  add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, mk_tmp(1), IROP_NONE);

  IRCFG *cfg = NULL;
  IRSSAState *ssa = NULL;
  IRSSAOptCtx *ctx = make_ctx(ir, &cfg, &ssa);
  tcc_ir_ssa_opt_free(ctx);
  tcc_free(ctx);

  UT_ASSERT(tcc_ir_opt_global_deref_cse_cfg(ir, cfg) > 0);
  UT_ASSERT(tcc_ir_opt_bitfield_unit_narrow_ssa(ir, cfg, ssa) > 0);
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);

  IRSSAOptCtx vctx;
  tcc_ir_ssa_opt_init(&vctx, ir, ssa, cfg);
  UT_ASSERT_EQ(ssa_edit_check(&vctx), 0);
  tcc_ir_ssa_opt_free(&vctx);
  tcc_ir_ssa_free(ssa);
  tcc_ir_cfg_free(cfg);
  utb_free(ir);
  return 0;
}
