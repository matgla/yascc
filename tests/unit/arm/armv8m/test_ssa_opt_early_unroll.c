/*
 *  test_ssa_opt_early_unroll.c - unit tests for SSA constant-trip loop unrolling
 *                                (source/opt/ssa/loop/early_unroll.c)
 */

#include "ssa_build.h"
#include "source/opt/ssa/include/ssa_opt.h"
#include "source/opt/ssa/include/opt/ssa/cprop.h"
#include "source/opt/ssa/include/opt/ssa/fold.h"
#include "source/opt/ssa/include/opt/ssa/branch.h"
#include "ut.h"

#define USING_GLOBALS
#include "tcc.h"

#define I32 IROP_BTYPE_INT32
#define UT_EQ 0x94
#define UT_NE 0x95
#define UT_LT 0x9c
#define UT_GE 0x9d

static IROperand eu_imm(int v)
{
  return irop_make_imm32(-1, v, I32);
}

static IROperand eu_tmp(int pos)
{
  return utb_temp(pos, I32);
}

static IROperand eu_tmp_deref(int pos)
{
  IROperand o = utb_temp(pos, I32);
  o.is_lval = 1;
  return o;
}

static int32_t eu_tvr(int pos)
{
  return utb_vreg(eu_tmp(pos));
}

static void eu_add_raw(TCCIRState *ir, TccIrOp op, IROperand d, IROperand s1, IROperand s2)
{
  int idx = ir->next_instruction_index;
  if (idx + 1 >= ir->compact_instructions_size) {
    int ns = ir->compact_instructions_size ? ir->compact_instructions_size * 2 : 64;
    ir->compact_instructions = tcc_realloc(ir->compact_instructions, ns * sizeof(IRQuadCompact));
    ir->compact_instructions_size = ns;
  }
  if (ir->iroperand_pool_count + 4 > ir->iroperand_pool_capacity)
    tcc_ir_pool_ensure(ir, 4);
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

static IRPhiNode *eu_add_phi(IRSSAState *ssa, int blk, int32_t dest,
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

static IRSSAOptCtx *eu_make_ctx(TCCIRState *ir, IRSSAState **out_ssa, IRCFG **out_cfg)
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
  *out_ssa = ssa;
  *out_cfg = cfg;
  return ctx;
}

static void eu_free_ctx(IRSSAOptCtx *ctx, TCCIRState *ir)
{
  tcc_ir_ssa_opt_free(ctx);
  if (ctx->ssa)
    tcc_ir_ssa_free(ctx->ssa);
  if (ctx->cfg)
    tcc_ir_cfg_free(ctx->cfg);
  tcc_free(ctx);
  utb_free(ir);
}

static int eu_has_reachable_cycle(IRCFG *cfg)
{
  if (!cfg->dom_tin)
    tcc_ir_cfg_compute_dominators(cfg);
  for (int b = 0; b < cfg->num_blocks; b++) {
    if (cfg->dom_tin[b] < 0)
      continue;
    const IRBasicBlock *bb = &cfg->blocks[b];
    for (int s = 0; s < bb->num_succs; s++) {
      int h = bb->succs[s];
      if (h >= 0 && tcc_ir_cfg_dominates(cfg, h, b))
        return 1;
    }
  }
  return 0;
}

static int eu_count_reachable_op(IRSSAOptCtx *ctx, TccIrOp op)
{
  IRCFG *cfg = ctx->cfg;
  TCCIRState *ir = ctx->ir;
  if (!cfg->dom_tin)
    tcc_ir_cfg_compute_dominators(cfg);
  int cnt = 0;
  for (int b = 0; b < cfg->num_blocks; b++) {
    if (cfg->dom_tin[b] < 0)
      continue;
    for (int i = cfg->blocks[b].start_idx; i < cfg->blocks[b].end_idx; i++) {
      if (ir->compact_instructions[i].op == op)
        cnt++;
    }
  }
  return cnt;
}

/* 1. Top-tested 4-trip loop unrolled in SSA form via cfg_edit. */
UT_TEST(test_ssa_early_unroll_top_tested_basic)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 12;

  /* B0 [0..3]: t0 = 0; t1 = 0; t2 = P0; NOP
   * B1 [4..5]: i(t3) = phi(B0:t0, B2:t9); s(t4) = phi(B0:t1, B2:t8); CMP t3, #4; JUMPIF >= 12
   * B2 [6..11]: t5 = t3 << 2; t6 = t2 + t5; t7 = *t6; t8 = t4 + t7; t9 = t3 + 1; JUMP 4
   * B3 [12..12]: RETURN t4 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(0), eu_imm(0), IROP_NONE);             /* 0 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(1), eu_imm(0), IROP_NONE);             /* 1 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(2), utb_param(0, I32), IROP_NONE);     /* 2 */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                /* 3 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(3), eu_imm(4));                /* 4 (B1) */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(12), eu_imm(UT_GE), IROP_NONE);        /* 5 */
  eu_add_raw(ir, TCCIR_OP_SHL, eu_tmp(5), eu_tmp(3), eu_imm(2));                /* 6 (B2) */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(6), eu_tmp(2), eu_tmp(5));                /* 7 */
  eu_add_raw(ir, TCCIR_OP_LOAD, eu_tmp(7), eu_tmp_deref(6), IROP_NONE);         /* 8 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(8), eu_tmp(4), eu_tmp(7));                /* 9 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(9), eu_tmp(3), eu_imm(1));                /* 10 */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(4), IROP_NONE, IROP_NONE);               /* 11 */
  eu_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, eu_tmp(4), IROP_NONE);        /* 12 (B3) */
  ir->compact_instructions[4].is_jump_target = 1;
  ir->compact_instructions[12].is_jump_target = 1;

  IRSSAState *ssa = NULL;
  IRCFG *cfg = NULL;
  IRSSAOptCtx *ctx = eu_make_ctx(ir, &ssa, &cfg);
  int preds[2] = {cfg->instr_to_block[0], cfg->instr_to_block[7]};
  int32_t ivs[2] = {eu_tvr(0), eu_tvr(9)};
  int32_t svs[2] = {eu_tvr(1), eu_tvr(8)};
  eu_add_phi(ssa, 1, eu_tvr(3), ivs, preds, 2);
  eu_add_phi(ssa, 1, eu_tvr(4), svs, preds, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  UT_ASSERT(ssa_opt_early_unroll_ssa(ctx) > 0);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(eu_has_reachable_cycle(ctx->cfg), 0);
  UT_ASSERT_EQ(eu_count_reachable_op(ctx, TCCIR_OP_LOAD), 4);

  eu_free_ctx(ctx, ir);
  return 0;
}

/* 2. Frontend `for`-loop layout (`test -> JUMP body; step: i++; JUMP test; body: ...; JUMP step`)
 *    unrolls directly via CFG block chain without swap_blocks. */
UT_TEST(test_ssa_early_unroll_for_layout_no_swap)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 12;

  /* B0 [0..3]: t0 = 0; t1 = 0; t2 = P0; NOP
   * B1 [4..6]: i(t3) = phi(B0:t0, B2:t9); s(t4) = phi(B0:t1, B2:t4_latch);
   *            CMP t3, #3; JUMPIF >= 14; JUMP 9 (body B3)
   * B2 [7..8] (step, physically ahead of body!): t9 = t3 + 1; JUMP 4
   * B3 [9..13] (body): t5 = t3 << 2; t6 = t2 + t5; t7 = *t6; t8 = t4 + t7; JUMP 7
   * B4 [14..14]: RETURN t4 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(0), eu_imm(0), IROP_NONE);             /* 0 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(1), eu_imm(0), IROP_NONE);             /* 1 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(2), utb_param(0, I32), IROP_NONE);     /* 2 */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                /* 3 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(3), eu_imm(3));                /* 4 (B1) */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(14), eu_imm(UT_GE), IROP_NONE);        /* 5 */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(9), IROP_NONE, IROP_NONE);               /* 6 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(9), eu_tmp(3), eu_imm(1));                /* 7 (B2 step) */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(4), IROP_NONE, IROP_NONE);               /* 8 */
  eu_add_raw(ir, TCCIR_OP_SHL, eu_tmp(5), eu_tmp(3), eu_imm(2));                /* 9 (B3 body) */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(6), eu_tmp(2), eu_tmp(5));                /* 10 */
  eu_add_raw(ir, TCCIR_OP_LOAD, eu_tmp(7), eu_tmp_deref(6), IROP_NONE);         /* 11 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(8), eu_tmp(4), eu_tmp(7));                /* 12 */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(7), IROP_NONE, IROP_NONE);               /* 13 */
  eu_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, eu_tmp(4), IROP_NONE);        /* 14 (B4) */
  ir->compact_instructions[4].is_jump_target = 1;
  ir->compact_instructions[7].is_jump_target = 1;
  ir->compact_instructions[9].is_jump_target = 1;
  ir->compact_instructions[14].is_jump_target = 1;

  IRSSAState *ssa = NULL;
  IRCFG *cfg = NULL;
  IRSSAOptCtx *ctx = eu_make_ctx(ir, &ssa, &cfg);
  int preds[2] = {cfg->instr_to_block[0], cfg->instr_to_block[7]};
  int32_t ivs[2] = {eu_tvr(0), eu_tvr(9)};
  int32_t svs[2] = {eu_tvr(1), eu_tvr(8)};
  eu_add_phi(ssa, 1, eu_tvr(3), ivs, preds, 2);
  eu_add_phi(ssa, 1, eu_tvr(4), svs, preds, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  UT_ASSERT(ssa_opt_early_unroll_ssa(ctx) > 0);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(eu_has_reachable_cycle(ctx->cfg), 0);
  UT_ASSERT_EQ(eu_count_reachable_op(ctx, TCCIR_OP_LOAD), 3);

  eu_free_ctx(ctx, ir);
  return 0;
}

/* 3. Nested 2x3 loop unrolled completely in two rounds within ONE SSA context. */
UT_TEST(test_ssa_early_unroll_nested_2d_single_ssa)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 20;

  /* B0 [0..3]: t0 = 0; t1 = 0; t2 = P0; NOP
   * B1 [4..5] (outer hdr): i(t3) = phi(B0:t0, B4:t14); s_out(t4) = phi(B0:t1, B4:t6);
   *            CMP t3, #2; JUMPIF >= 17
   * B2 [6..7] (inner pre): t5 = 0; NOP
   * B3 [8..9] (inner hdr): j(t7) = phi(B2:t5, B5:t13); s_in(t6) = phi(B2:t4, B5:t12);
   *            CMP t7, #3; JUMPIF >= 18
   * B5 [10..16] (inner body/latch):
   *            t8 = t3 * 3; t9 = t8 + t7; t10 = t9 << 2; t11 = t2 + t10;
   *            t15 = *t11; t12 = t6 + t15; t13 = t7 + 1; JUMP 8
   * B4 [18..19] (outer latch): t14 = t3 + 1; JUMP 4
   * B6 [17..17] (exit): RETURN t4 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(0), eu_imm(0), IROP_NONE);             /* 0 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(1), eu_imm(0), IROP_NONE);             /* 1 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(2), utb_param(0, I32), IROP_NONE);     /* 2 */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                /* 3 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(3), eu_imm(2));                /* 4 (B1) */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(20), eu_imm(UT_GE), IROP_NONE);        /* 5 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(5), eu_imm(0), IROP_NONE);             /* 6 (B2) */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                /* 7 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(7), eu_imm(3));                /* 8 (B3) */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(18), eu_imm(UT_GE), IROP_NONE);        /* 9 */
  eu_add_raw(ir, TCCIR_OP_MUL, eu_tmp(8), eu_tmp(3), eu_imm(3));                /* 10 (B4) */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(9), eu_tmp(8), eu_tmp(7));                /* 11 */
  eu_add_raw(ir, TCCIR_OP_SHL, eu_tmp(10), eu_tmp(9), eu_imm(2));               /* 12 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(11), eu_tmp(2), eu_tmp(10));              /* 13 */
  eu_add_raw(ir, TCCIR_OP_LOAD, eu_tmp(15), eu_tmp_deref(11), IROP_NONE);       /* 14 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(12), eu_tmp(6), eu_tmp(15));              /* 15 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(13), eu_tmp(7), eu_imm(1));               /* 16 */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(8), IROP_NONE, IROP_NONE);               /* 17 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(14), eu_tmp(3), eu_imm(1));               /* 18 (B5) */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(4), IROP_NONE, IROP_NONE);               /* 19 */
  eu_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, eu_tmp(4), IROP_NONE);        /* 20 (B6) */
  ir->compact_instructions[4].is_jump_target = 1;
  ir->compact_instructions[8].is_jump_target = 1;
  ir->compact_instructions[18].is_jump_target = 1;
  ir->compact_instructions[20].is_jump_target = 1;

  IRSSAState *ssa = NULL;
  IRCFG *cfg = NULL;
  IRSSAOptCtx *ctx = eu_make_ctx(ir, &ssa, &cfg);
  int out_preds[2] = {0, 5};
  int32_t out_i[2] = {eu_tvr(0), eu_tvr(14)};
  int32_t out_s[2] = {eu_tvr(1), eu_tvr(6)};
  eu_add_phi(ssa, 1, eu_tvr(3), out_i, out_preds, 2);
  eu_add_phi(ssa, 1, eu_tvr(4), out_s, out_preds, 2);

  int in_preds[2] = {2, 4};
  int32_t in_j[2] = {eu_tvr(5), eu_tvr(13)};
  int32_t in_s[2] = {eu_tvr(4), eu_tvr(12)};
  eu_add_phi(ssa, 3, eu_tvr(7), in_j, in_preds, 2);
  eu_add_phi(ssa, 3, eu_tvr(6), in_s, in_preds, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  /* Round 1: unroll inner j loop. */
  UT_ASSERT(ssa_opt_early_unroll_ssa(ctx) > 0);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  ssa_opt_phi_simplify(ctx);
  ssa_opt_sccp(ctx);
  ssa_opt_cprop(ctx);
  ssa_opt_fold(ctx);
  ssa_opt_dce(ctx);

  /* Round 2: unroll outer i loop without ever leaving SSA. */
  UT_ASSERT(ssa_opt_early_unroll_ssa(ctx) > 0);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(eu_has_reachable_cycle(ctx->cfg), 0);
  UT_ASSERT_EQ(eu_count_reachable_op(ctx, TCCIR_OP_LOAD), 6);

  eu_free_ctx(ctx, ir);
  return 0;
}

/* 4. Mid-exit constant-control loop (Zig mem.readInt pattern) unrolled in SSA. */
UT_TEST(test_ssa_early_unroll_midexit_readint)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 16;

  /* B0 [0..3]: t0 = 3 (i_init); t1 = 0 (acc_init); t2 = P0 (ptr); NOP
   * B1 [4..10]: i(t3) = phi(B0:t0, B2:t10); acc(t4) = phi(B0:t1, B2:t8);
   *             t5 = t2 + t3; t6 = *t5; t7 = t4 << 8; t8 = t7 | t6;
   *             CMP t3, #0; JUMPIF == 13 (B3 exit)
   * B2 [11..12]: t10 = t3 - 1; JUMP 4
   * B3 [13..13]: RETURN t8 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(0), eu_imm(3), IROP_NONE);             /* 0 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(1), eu_imm(0), IROP_NONE);             /* 1 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(2), utb_param(0, I32), IROP_NONE);     /* 2 */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                /* 3 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(5), eu_tmp(2), eu_tmp(3));                /* 4 (B1) */
  eu_add_raw(ir, TCCIR_OP_LOAD, eu_tmp(6), eu_tmp_deref(5), IROP_NONE);         /* 5 */
  eu_add_raw(ir, TCCIR_OP_SHL, eu_tmp(7), eu_tmp(4), eu_imm(8));                /* 6 */
  eu_add_raw(ir, TCCIR_OP_OR, eu_tmp(8), eu_tmp(7), eu_tmp(6));                 /* 7 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(3), eu_imm(0));                /* 8 */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(12), eu_imm(UT_EQ), IROP_NONE);        /* 9 */
  eu_add_raw(ir, TCCIR_OP_SUB, eu_tmp(10), eu_tmp(3), eu_imm(1));               /* 10 (B2) */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(4), IROP_NONE, IROP_NONE);               /* 11 */
  eu_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, eu_tmp(8), IROP_NONE);        /* 12 (B3) */
  ir->compact_instructions[4].is_jump_target = 1;
  ir->compact_instructions[12].is_jump_target = 1;

  IRSSAState *ssa = NULL;
  IRCFG *cfg = NULL;
  IRSSAOptCtx *ctx = eu_make_ctx(ir, &ssa, &cfg);
  int preds[2] = {cfg->instr_to_block[0], cfg->instr_to_block[11]};
  int32_t ivs[2] = {eu_tvr(0), eu_tvr(10)};
  int32_t avs[2] = {eu_tvr(1), eu_tvr(8)};
  eu_add_phi(ssa, 1, eu_tvr(3), ivs, preds, 2);
  eu_add_phi(ssa, 1, eu_tvr(4), avs, preds, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  UT_ASSERT(ssa_opt_early_unroll_ssa(ctx) > 0);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(eu_has_reachable_cycle(ctx->cfg), 0);
  UT_ASSERT_EQ(eu_count_reachable_op(ctx, TCCIR_OP_LOAD), 4);

  eu_free_ctx(ctx, ir);
  return 0;
}

/* 5. Pure-IV 1000-trip loop closed-form elimination in SSA. */
UT_TEST(test_ssa_early_unroll_pure_iv_elim)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 10;

  /* B0 [0..2]: t0 = 0; t1 = 5; NOP
   * B1 [3..4]: i(t2) = phi(B0:t0, B2:t4); s(t3) = phi(B0:t1, B2:t5);
   *            CMP t2, #1000; JUMPIF >= 8
   * B2 [5..7]: t4 = t2 + 1; t5 = t3 + 7; JUMP 3
   * B3 [8..8]: RETURN t3 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(0), eu_imm(0), IROP_NONE);             /* 0 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(1), eu_imm(5), IROP_NONE);             /* 1 */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                /* 2 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(2), eu_imm(1000));             /* 3 (B1) */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(8), eu_imm(UT_GE), IROP_NONE);         /* 4 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(4), eu_tmp(2), eu_imm(1));                /* 5 (B2) */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(5), eu_tmp(3), eu_imm(7));                /* 6 */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(3), IROP_NONE, IROP_NONE);               /* 7 */
  eu_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, eu_tmp(3), IROP_NONE);        /* 8 (B3) */
  ir->compact_instructions[3].is_jump_target = 1;
  ir->compact_instructions[8].is_jump_target = 1;

  IRSSAState *ssa = NULL;
  IRCFG *cfg = NULL;
  IRSSAOptCtx *ctx = eu_make_ctx(ir, &ssa, &cfg);
  int preds[2] = {cfg->instr_to_block[0], cfg->instr_to_block[7]};
  int32_t ivs[2] = {eu_tvr(0), eu_tvr(4)};
  int32_t svs[2] = {eu_tvr(1), eu_tvr(5)};
  eu_add_phi(ssa, 1, eu_tvr(2), ivs, preds, 2);
  eu_add_phi(ssa, 1, eu_tvr(3), svs, preds, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  UT_ASSERT(ssa_opt_early_unroll_ssa(ctx) > 0);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(eu_has_reachable_cycle(ctx->cfg), 0);

  /* Verify return value receives constant 5 + 1000*7 = 7005. */
  ssa_opt_cprop(ctx);
  int found_7005 = 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_RETURNVALUE) {
      IROperand s1 = tcc_ir_op_get_src1(ir, q);
      if (irop_is_immediate(s1) && irop_get_imm32(s1) == 7005)
        found_7005 = 1;
      else {
        IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, irop_get_vreg(s1));
        if (vi && vi->def_instr >= 0 &&
            ir->compact_instructions[vi->def_instr].op == TCCIR_OP_ASSIGN &&
            tcc_ir_op_src1_imm(ir, &ir->compact_instructions[vi->def_instr]) == 7005)
          found_7005 = 1;
      }
    }
  }
  UT_ASSERT_EQ(found_7005, 1);

  eu_free_ctx(ctx, ir);
  return 0;
}

/* 6. Thread 1-trip leaving back-edge when latch sets counter to exit constant. */
UT_TEST(test_ssa_early_unroll_thread_leaving_backedge)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 10;

  /* B0 [0..2]: t0 = 0; t1 = 10; NOP
   * B1 [3..4]: i(t2) = phi(B0:t0, B2:t4); s(t3) = phi(B0:t1, B2:t5);
   *            CMP t2, #1; JUMPIF >= 8
   * B2 [5..7]: t5 = t3 + 32; t4 = 1; JUMP 3
   * B3 [8..8]: RETURN t3 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(0), eu_imm(0), IROP_NONE);             /* 0 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(1), eu_imm(10), IROP_NONE);            /* 1 */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                /* 2 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(2), eu_imm(1));                /* 3 (B1) */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(8), eu_imm(UT_GE), IROP_NONE);         /* 4 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(5), eu_tmp(3), eu_imm(32));               /* 5 (B2) */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(4), eu_imm(1), IROP_NONE);             /* 6 */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(3), IROP_NONE, IROP_NONE);               /* 7 */
  eu_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, eu_tmp(3), IROP_NONE);        /* 8 (B3) */
  ir->compact_instructions[3].is_jump_target = 1;
  ir->compact_instructions[8].is_jump_target = 1;

  IRSSAState *ssa = NULL;
  IRCFG *cfg = NULL;
  IRSSAOptCtx *ctx = eu_make_ctx(ir, &ssa, &cfg);
  int preds[2] = {cfg->instr_to_block[0], cfg->instr_to_block[7]};
  int32_t ivs[2] = {eu_tvr(0), eu_tvr(4)};
  int32_t svs[2] = {eu_tvr(1), eu_tvr(5)};
  eu_add_phi(ssa, 1, eu_tvr(2), ivs, preds, 2);
  eu_add_phi(ssa, 1, eu_tvr(3), svs, preds, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  UT_ASSERT(ssa_opt_early_unroll_ssa(ctx) > 0);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(eu_has_reachable_cycle(ctx->cfg), 0);

  eu_free_ctx(ctx, ir);
  return 0;
}

/* 7. Mid-exit loop whose outside entry has 2 successors (preheader split ph >= nb). */
UT_TEST(test_ssa_early_unroll_midexit_split_preheader)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 16;

  /* B0 [0..5]: t0 = 2; t1 = 0; V0 = 0; t2 = P0; CMP t2, #0; JUMPIF != 7 (B2 header)
   * B1 [6..6]: RETURN t1
   * B2 [7..12]: i(t3) = phi(B0:t0, B3:t10); acc(t4) = phi(B0:t1, B3:t8);
   *             t5 = t2 + t3; t6 = *t5; t7 = t4 << 8; t8 = t7 | t6;
   *             CMP t3, V0; JUMPIF == 15 (B4)
   * B3 [13..14]: t10 = t3 - 1; JUMP 7
   * B4 [15..15]: RETURN t8 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(0), eu_imm(2), IROP_NONE);             /* 0 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(1), eu_imm(0), IROP_NONE);             /* 1 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), eu_imm(0), IROP_NONE);       /* 2 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(2), utb_param(0, I32), IROP_NONE);     /* 3 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(2), eu_imm(0));                /* 4 */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(7), eu_imm(UT_NE), IROP_NONE);         /* 5 */
  eu_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, eu_tmp(1), IROP_NONE);        /* 6 (B1) */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(5), eu_tmp(2), eu_tmp(3));                /* 7 (B2) */
  eu_add_raw(ir, TCCIR_OP_LOAD, eu_tmp(6), eu_tmp_deref(5), IROP_NONE);         /* 8 */
  eu_add_raw(ir, TCCIR_OP_SHL, eu_tmp(7), eu_tmp(4), eu_imm(8));                /* 9 */
  eu_add_raw(ir, TCCIR_OP_OR, eu_tmp(8), eu_tmp(7), eu_tmp(6));                 /* 10 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(3), utb_var(0, I32));          /* 11 */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(15), eu_imm(UT_EQ), IROP_NONE);        /* 12 */
  eu_add_raw(ir, TCCIR_OP_SUB, eu_tmp(10), eu_tmp(3), eu_imm(1));               /* 13 (B3) */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(7), IROP_NONE, IROP_NONE);               /* 14 */
  eu_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, eu_tmp(8), IROP_NONE);        /* 15 (B4) */
  ir->compact_instructions[7].is_jump_target = 1;
  ir->compact_instructions[15].is_jump_target = 1;

  IRSSAState *ssa = NULL;
  IRCFG *cfg = NULL;
  IRSSAOptCtx *ctx = eu_make_ctx(ir, &ssa, &cfg);
  int preds[2] = {cfg->instr_to_block[0], cfg->instr_to_block[14]};
  int32_t ivs[2] = {eu_tvr(0), eu_tvr(10)};
  int32_t avs[2] = {eu_tvr(1), eu_tvr(8)};
  eu_add_phi(ssa, cfg->instr_to_block[7], eu_tvr(3), ivs, preds, 2);
  eu_add_phi(ssa, cfg->instr_to_block[7], eu_tvr(4), avs, preds, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  UT_ASSERT(ssa_opt_early_unroll_ssa(ctx) > 0);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(eu_has_reachable_cycle(ctx->cfg), 0);
  UT_ASSERT_EQ(eu_count_reachable_op(ctx, TCCIR_OP_LOAD), 3);

  eu_free_ctx(ctx, ir);
  return 0;
}

static void eu_add_raw4(TCCIRState *ir, TccIrOp op, IROperand d, IROperand s1,
                        IROperand s2, IROperand s3)
{
  eu_add_raw(ir, op, d, s1, s2);
  tcc_ir_pool_add(ir, s3);
}

/* 8. Inter-level SSA slot forwarding & dead stack store elimination between unroll rounds:
 * inner loop writes row[j] via STORE_INDEXED (base=stack(-16), idx=j, scale=2), outer body
 * reads StackLoc(-16) and StackLoc(-12) (requiring stack_deref_fold in SM_EARLY). */
UT_TEST(test_ssa_early_unroll_interlevel_slot_fwd)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 20;
  IROperand row_addr = irop_make_stackoff(-1, -16, 0, 0, I32);
  IROperand slot0 = irop_make_stackoff(-1, -16, 1, 0, I32);
  IROperand slot1 = irop_make_stackoff(-1, -12, 1, 0, I32);

  /* B0 [0..2]: t0 = 0; t1 = 0; NOP
   * B1 [3..4]: i(t2) = phi(B0:t0, B5:t16); s(t3) = phi(B0:t1, B5:t15);
   *            CMP t2, #2; JUMPIF >= 20 (B6)
   * B2 [5..6]: t8 = 0; NOP
   * B3 [7..8]: j(t9) = phi(B2:t8, B4:t13); CMP t9, #2; JUMPIF >= 13 (B5)
   * B4 [9..12]: t12 = t2 + t9; STORE_INDEXED row_addr, t12, t9, #2;
   *             t13 = t9 + 1; JUMP 7
   * B5 [13..19]: t14 = LOAD slot0; t17 = LOAD slot1; t18 = t14 + t17;
   *              t15 = t3 + t18; t16 = t2 + 1; JUMP 3
   * B6 [20..20]: RETURN t3 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(0), eu_imm(0), IROP_NONE);             /* 0 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(1), eu_imm(0), IROP_NONE);             /* 1 */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                /* 2 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(2), eu_imm(2));                /* 3 (B1) */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(19), eu_imm(UT_GE), IROP_NONE);        /* 4 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(8), eu_imm(0), IROP_NONE);             /* 5 (B2) */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                /* 6 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(9), eu_imm(2));                /* 7 (B3) */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(13), eu_imm(UT_GE), IROP_NONE);        /* 8 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(12), eu_tmp(2), eu_tmp(9));               /* 9 (B4) */
  eu_add_raw4(ir, TCCIR_OP_STORE_INDEXED, row_addr, eu_tmp(12), eu_tmp(9), eu_imm(2)); /* 10 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(13), eu_tmp(9), eu_imm(1));               /* 11 */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(7), IROP_NONE, IROP_NONE);               /* 12 */
  eu_add_raw(ir, TCCIR_OP_LOAD, eu_tmp(14), slot0, IROP_NONE);                  /* 13 (B5) */
  eu_add_raw(ir, TCCIR_OP_LOAD, eu_tmp(17), slot1, IROP_NONE);                  /* 14 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(18), eu_tmp(14), eu_tmp(17));             /* 15 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(15), eu_tmp(3), eu_tmp(18));             /* 16 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(16), eu_tmp(2), eu_imm(1));               /* 17 */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(3), IROP_NONE, IROP_NONE);               /* 18 */
  eu_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, eu_tmp(3), IROP_NONE);        /* 19 (B6) */
  ir->compact_instructions[3].is_jump_target = 1;
  ir->compact_instructions[7].is_jump_target = 1;
  ir->compact_instructions[13].is_jump_target = 1;
  ir->compact_instructions[19].is_jump_target = 1;

  IRSSAState *ssa = NULL;
  IRCFG *cfg = NULL;
  IRSSAOptCtx *ctx = eu_make_ctx(ir, &ssa, &cfg);
  int out_preds[2] = {cfg->instr_to_block[0], cfg->instr_to_block[13]};
  int32_t out_i[2] = {eu_tvr(0), eu_tvr(16)};
  int32_t out_s[2] = {eu_tvr(1), eu_tvr(15)};
  eu_add_phi(ssa, cfg->instr_to_block[3], eu_tvr(2), out_i, out_preds, 2);
  eu_add_phi(ssa, cfg->instr_to_block[3], eu_tvr(3), out_s, out_preds, 2);

  int in_preds[2] = {cfg->instr_to_block[5], cfg->instr_to_block[9]};
  int32_t in_j[2] = {eu_tvr(8), eu_tvr(13)};
  eu_add_phi(ssa, cfg->instr_to_block[7], eu_tvr(9), in_j, in_preds, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  TCCState st = {0};
  TCCState *saved_st = tcc_state;
  st.optimize = 2;
  st.opt_const_prop = 1;
  st.opt_store_load_fwd = 1;
  st.opt_dce = 1;
  st.opt_dead_store = 1;
  tcc_state = &st;

  /* Round 1: unroll inner j loop, then fold STORE_INDEXED -> StackLoc, forward to LOADs, and DSE in SSA. */
  UT_ASSERT(ssa_opt_early_unroll_ssa(ctx) > 0);
  tcc_ir_opt_run_ssa_early_interlevel(ir, ctx->cfg, ctx->ssa);
  ctx->cfg = ctx->ssa->cfg;
  tcc_ir_ssa_opt_rebuild(ctx);

  UT_ASSERT_EQ(eu_count_reachable_op(ctx, TCCIR_OP_STORE_INDEXED), 0);
  UT_ASSERT_EQ(eu_count_reachable_op(ctx, TCCIR_OP_LOAD), 0);
  UT_ASSERT_EQ(eu_count_reachable_op(ctx, TCCIR_OP_STORE), 0);

  /* Round 2: unroll outer i loop and fold whole function to constant. */
  UT_ASSERT(ssa_opt_early_unroll_ssa(ctx) > 0);
  tcc_ir_opt_run_ssa_early_interlevel(ir, ctx->cfg, ctx->ssa);
  ctx->cfg = ctx->ssa->cfg;
  tcc_ir_ssa_opt_rebuild(ctx);

  tcc_state = saved_st;

  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(eu_has_reachable_cycle(ctx->cfg), 0);
  UT_ASSERT_EQ(eu_count_reachable_op(ctx, TCCIR_OP_LOAD), 0);
  UT_ASSERT_EQ(eu_count_reachable_op(ctx, TCCIR_OP_STORE), 0);

  eu_free_ctx(ctx, ir);
  return 0;
}
