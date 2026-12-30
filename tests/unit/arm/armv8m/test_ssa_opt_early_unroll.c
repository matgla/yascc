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

/* 9. ssa:loop_const_sim in SSA form: 25-trip diamond loop folded to constant. */
UT_TEST(test_ssa_loop_const_sim_multi_trip_diamond)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 16;

  /* B0 [0..2]: t0 = 0 (i); t1 = 1 (acc); NOP
   * B1 [3..4]: i(t2) = phi(B0:t0, B4:t9); acc(t3) = phi(B0:t1, B4:t8);
   *            CMP t2, #25; JUMPIF >= 14 (B5)
   * B2 [5..7]: t4 = t2 & 1; CMP t4, #0; JUMPIF == 10 (B3)
   * B2b[8..9]: t5 = t3 + t2; JUMP 11 (B4)
   * B3 [10..10]: t6 = t3 ^ t2; (falls into B4)
   * B4 [11..13]: t8 = phi(B2b:t5, B3:t6); t9 = t2 + 1; JUMP 3 (B1)
   * B5 [14..14]: RETURN t3 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(0), eu_imm(0), IROP_NONE);             /* 0 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(1), eu_imm(1), IROP_NONE);             /* 1 */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                /* 2 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(2), eu_imm(25));               /* 3 (B1) */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(14), eu_imm(UT_GE), IROP_NONE);        /* 4 */
  eu_add_raw(ir, TCCIR_OP_AND, eu_tmp(4), eu_tmp(2), eu_imm(1));                /* 5 (B2) */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(4), eu_imm(0));                /* 6 */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(10), eu_imm(UT_EQ), IROP_NONE);        /* 7 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(5), eu_tmp(3), eu_tmp(2));                /* 8 (B2b) */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(11), IROP_NONE, IROP_NONE);              /* 9 */
  eu_add_raw(ir, TCCIR_OP_XOR, eu_tmp(6), eu_tmp(3), eu_tmp(2));                /* 10 (B3) */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                /* 11 (B4) */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(9), eu_tmp(2), eu_imm(1));                /* 12 */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(3), IROP_NONE, IROP_NONE);               /* 13 */
  eu_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, eu_tmp(3), IROP_NONE);        /* 14 (B5) */
  ir->compact_instructions[3].is_jump_target = 1;
  ir->compact_instructions[10].is_jump_target = 1;
  ir->compact_instructions[11].is_jump_target = 1;
  ir->compact_instructions[14].is_jump_target = 1;

  IRSSAState *ssa = NULL;
  IRCFG *cfg = NULL;
  IRSSAOptCtx *ctx = eu_make_ctx(ir, &ssa, &cfg);
  int h_preds[2] = {cfg->instr_to_block[0], cfg->instr_to_block[12]};
  int32_t h_i[2] = {eu_tvr(0), eu_tvr(9)};
  int32_t h_a[2] = {eu_tvr(1), eu_tvr(8)};
  eu_add_phi(ssa, cfg->instr_to_block[3], eu_tvr(2), h_i, h_preds, 2);
  eu_add_phi(ssa, cfg->instr_to_block[3], eu_tvr(3), h_a, h_preds, 2);

  int m_preds[2] = {cfg->instr_to_block[8], cfg->instr_to_block[10]};
  int32_t m_a[2] = {eu_tvr(5), eu_tvr(6)};
  eu_add_phi(ssa, cfg->instr_to_block[11], eu_tvr(8), m_a, m_preds, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int expected = 1;
  for (int i = 0; i < 25; i++)
    expected = (i & 1) ? (expected + i) : (expected ^ i);

  UT_ASSERT(ssa_opt_loop_const_sim_ssa(ctx) > 0);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(eu_has_reachable_cycle(ctx->cfg), 0);

  ssa_opt_cprop(ctx);
  int found = 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_RETURNVALUE) {
      IROperand s1 = tcc_ir_op_get_src1(ir, q);
      if (irop_is_immediate(s1) && irop_get_imm32(s1) == expected)
        found = 1;
      else {
        IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, irop_get_vreg(s1));
        if (vi && vi->def_instr >= 0 &&
            ir->compact_instructions[vi->def_instr].op == TCCIR_OP_ASSIGN &&
            tcc_ir_op_src1_imm(ir, &ir->compact_instructions[vi->def_instr]) == expected)
          found = 1;
      }
    }
  }
  UT_ASSERT_EQ(found, 1);

  eu_free_ctx(ctx, ir);
  return 0;
}

/* 10. ssa:loop_const_sim in SSA form: 2-level nested constant loop simulated outermost-first. */
UT_TEST(test_ssa_loop_const_sim_nested_2level)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 18;

  /* for (i = 0; i < 12; i++) for (j = 0; j < 10; j++) s = (s * 3 + i) ^ j; */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(0), eu_imm(0), IROP_NONE);             /* 0 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(1), eu_imm(7), IROP_NONE);             /* 1 */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                /* 2 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(2), eu_imm(12));               /* 3 (B1 outer h) */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(16), eu_imm(UT_GE), IROP_NONE);        /* 4 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(4), eu_imm(0), IROP_NONE);             /* 5 (B2) */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                /* 6 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(5), eu_imm(10));               /* 7 (B3 inner h) */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(14), eu_imm(UT_GE), IROP_NONE);        /* 8 */
  eu_add_raw(ir, TCCIR_OP_MUL, eu_tmp(7), eu_tmp(6), eu_imm(3));                /* 9 (B4) */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(8), eu_tmp(7), eu_tmp(2));                /* 10 */
  eu_add_raw(ir, TCCIR_OP_XOR, eu_tmp(9), eu_tmp(8), eu_tmp(5));                /* 11 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(10), eu_tmp(5), eu_imm(1));               /* 12 */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(7), IROP_NONE, IROP_NONE);               /* 13 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(11), eu_tmp(2), eu_imm(1));               /* 14 (B5) */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(3), IROP_NONE, IROP_NONE);               /* 15 */
  eu_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, eu_tmp(3), IROP_NONE);        /* 16 (B6) */
  ir->compact_instructions[3].is_jump_target = 1;
  ir->compact_instructions[7].is_jump_target = 1;
  ir->compact_instructions[14].is_jump_target = 1;
  ir->compact_instructions[16].is_jump_target = 1;

  IRSSAState *ssa = NULL;
  IRCFG *cfg = NULL;
  IRSSAOptCtx *ctx = eu_make_ctx(ir, &ssa, &cfg);
  int out_preds[2] = {cfg->instr_to_block[0], cfg->instr_to_block[14]};
  int32_t out_i[2] = {eu_tvr(0), eu_tvr(11)};
  int32_t out_s[2] = {eu_tvr(1), eu_tvr(6)};
  eu_add_phi(ssa, cfg->instr_to_block[3], eu_tvr(2), out_i, out_preds, 2);
  eu_add_phi(ssa, cfg->instr_to_block[3], eu_tvr(3), out_s, out_preds, 2);

  int in_preds[2] = {cfg->instr_to_block[5], cfg->instr_to_block[9]};
  int32_t in_j[2] = {eu_tvr(4), eu_tvr(10)};
  int32_t in_s[2] = {eu_tvr(3), eu_tvr(9)};
  eu_add_phi(ssa, cfg->instr_to_block[7], eu_tvr(5), in_j, in_preds, 2);
  eu_add_phi(ssa, cfg->instr_to_block[7], eu_tvr(6), in_s, in_preds, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  uint32_t exp_u = 7;
  for (uint32_t i = 0; i < 12; i++)
    for (uint32_t j = 0; j < 10; j++)
      exp_u = (exp_u * 3u + i) ^ j;

  UT_ASSERT(ssa_opt_loop_const_sim_ssa(ctx) > 0);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(eu_has_reachable_cycle(ctx->cfg), 0);

  ssa_opt_cprop(ctx);
  int found = 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_RETURNVALUE) {
      IROperand s1 = tcc_ir_op_get_src1(ir, q);
      if (irop_is_immediate(s1) && (uint32_t)irop_get_imm32(s1) == exp_u)
        found = 1;
      else {
        IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, irop_get_vreg(s1));
        if (vi && vi->def_instr >= 0 &&
            ir->compact_instructions[vi->def_instr].op == TCCIR_OP_ASSIGN &&
            (uint32_t)tcc_ir_op_src1_imm(ir, &ir->compact_instructions[vi->def_instr]) == exp_u)
          found = 1;
      }
    }
  }
  UT_ASSERT_EQ(found, 1);

  eu_free_ctx(ctx, ir);
  return 0;
}

/* 11. ssa:loop_const_sim in SSA form: narrow unsigned byte sign preserved & memory refused. */
UT_TEST(test_ssa_loop_const_sim_narrow_and_memory_guard)
{
  /* Part A: narrow uint8_t temp (254) carried out of a 20-trip loop keeps is_unsigned=1. */
  {
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 10;
    IROperand t0 = eu_tmp(0);
    IROperand t1_u8 = utb_unsigned(utb_temp(1, IROP_BTYPE_INT8));
    IROperand t2 = eu_tmp(2);
    IROperand t3_u8 = utb_unsigned(utb_temp(3, IROP_BTYPE_INT8));
    IROperand t4_u8 = utb_unsigned(utb_temp(4, IROP_BTYPE_INT8));
    IROperand t5 = eu_tmp(5);

    eu_add_raw(ir, TCCIR_OP_ASSIGN, t0, eu_imm(0), IROP_NONE);                  /* 0 */
    eu_add_raw(ir, TCCIR_OP_ASSIGN, t1_u8, irop_make_imm32(-1, 250, IROP_BTYPE_INT8), IROP_NONE); /* 1 */
    eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);              /* 2 */
    eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, t2, eu_imm(20));                    /* 3 (B1) */
    eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(8), eu_imm(UT_GE), IROP_NONE);       /* 4 */
    eu_add_raw(ir, TCCIR_OP_ASSIGN, t4_u8, irop_make_imm32(-1, 254, IROP_BTYPE_INT8), IROP_NONE); /* 5 (B2) */
    eu_add_raw(ir, TCCIR_OP_ADD, t5, t2, eu_imm(1));                            /* 6 */
    eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(3), IROP_NONE, IROP_NONE);             /* 7 */
    eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(6), t3_u8, IROP_NONE);               /* 8 (B3) */
    eu_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, eu_tmp(6), IROP_NONE);      /* 9 */
    ir->compact_instructions[3].is_jump_target = 1;
    ir->compact_instructions[8].is_jump_target = 1;

    IRSSAState *ssa = NULL;
    IRCFG *cfg = NULL;
    IRSSAOptCtx *ctx = eu_make_ctx(ir, &ssa, &cfg);
    int preds[2] = {cfg->instr_to_block[0], cfg->instr_to_block[5]};
    int32_t ivs[2] = {eu_tvr(0), eu_tvr(5)};
    int32_t uvs[2] = {utb_vreg(t1_u8), utb_vreg(t4_u8)};
    eu_add_phi(ssa, cfg->instr_to_block[3], eu_tvr(2), ivs, preds, 2);
    IRPhiNode *uphi = eu_add_phi(ssa, cfg->instr_to_block[3], utb_vreg(t3_u8), uvs, preds, 2);
    uphi->btype = IROP_BTYPE_INT8;
    uphi->is_unsigned = 1;
    tcc_ir_ssa_opt_rebuild(ctx);

    UT_ASSERT(ssa_opt_loop_const_sim_ssa(ctx) > 0);
    UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
    UT_ASSERT_EQ(eu_has_reachable_cycle(ctx->cfg), 0);

    /* Residual definition feeding B3's read must carry is_unsigned=1 and value 254. */
    int ok_u8 = 0;
    for (int i = 0; i < ir->next_instruction_index; i++) {
      IRQuadCompact *q = &ir->compact_instructions[i];
      if (q->op == TCCIR_OP_ASSIGN && irop_get_vreg(tcc_ir_op_get_dest(ir, q)) == eu_tvr(6)) {
        IROperand s1 = tcc_ir_op_get_src1(ir, q);
        IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, irop_get_vreg(s1));
        if (vi && vi->def_instr >= 0) {
          IRQuadCompact *dq = &ir->compact_instructions[vi->def_instr];
          IROperand dd = tcc_ir_op_get_dest(ir, dq);
          if (dd.is_unsigned == 1 && (tcc_ir_op_src1_imm(ir, dq) & 0xff) == 254)
            ok_u8 = 1;
        }
      }
    }
    UT_ASSERT_EQ(ok_u8, 1);
    eu_free_ctx(ctx, ir);
  }

  /* Part B: loop writing stack memory is declined (returns 0). */
  {
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 8;
    IROperand slot = irop_make_stackoff(-1, -8, 1, 0, I32);
    eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(0), eu_imm(0), IROP_NONE);           /* 0 */
    eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);              /* 1 */
    eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(1), eu_imm(20));             /* 2 (B1) */
    eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(7), eu_imm(UT_GE), IROP_NONE);       /* 3 */
    eu_add_raw(ir, TCCIR_OP_STORE, slot, eu_tmp(1), IROP_NONE);                 /* 4 (B2) */
    eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(2), eu_tmp(1), eu_imm(1));              /* 5 */
    eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(2), IROP_NONE, IROP_NONE);             /* 6 */
    eu_add_raw(ir, TCCIR_OP_RETURNVOID, IROP_NONE, IROP_NONE, IROP_NONE);       /* 7 (B3) */
    ir->compact_instructions[2].is_jump_target = 1;
    ir->compact_instructions[7].is_jump_target = 1;

    IRSSAState *ssa = NULL;
    IRCFG *cfg = NULL;
    IRSSAOptCtx *ctx = eu_make_ctx(ir, &ssa, &cfg);
    int preds[2] = {cfg->instr_to_block[0], cfg->instr_to_block[4]};
    int32_t ivs[2] = {eu_tvr(0), eu_tvr(2)};
    eu_add_phi(ssa, cfg->instr_to_block[2], eu_tvr(1), ivs, preds, 2);
    tcc_ir_ssa_opt_rebuild(ctx);

    UT_ASSERT_EQ(ssa_opt_loop_const_sim_ssa(ctx), 0);
    UT_ASSERT_EQ(eu_has_reachable_cycle(ctx->cfg), 1);
    eu_free_ctx(ctx, ir);
  }
  return 0;
}

/* 12. Regression for shuffled-block promoted-var narrow btype (212_fuzz shuffle=7):
 * ASSIGN/PHI register transfers keep full 32-bit values even when tagged INT8,
 * while LOAD from a non-immediate INT8 register source still extends by src1. */
UT_TEST(test_ssa_loop_const_sim_narrow_phi_btype_32bit_value)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 14;
  IROperand t0 = eu_tmp(0);
  IROperand t1_i8 = utb_unsigned(utb_temp(1, IROP_BTYPE_INT8));
  IROperand t2 = eu_tmp(2);
  IROperand t3 = eu_tmp(3);
  IROperand t4_i8 = utb_unsigned(utb_temp(4, IROP_BTYPE_INT8));
  IROperand t5 = eu_tmp(5);
  IROperand t6 = eu_tmp(6);
  IROperand t7 = eu_tmp(7);
  IROperand t8_s8 = utb_temp(8, IROP_BTYPE_INT8);
  IROperand t9 = eu_tmp(9);
  IROperand t10 = eu_tmp(10);

  /* B0 [0..3]: t0 = 0; t1_i8 = 1662366621; t2 = 0; NOP
   * B1 [4..5]: i(t3)=phi(B0:t0, B2:t10); u(t4_i8)=phi(B0:t1_i8, B2:t7); acc(t5)=phi(B0:t2, B2:t9);
   *            CMP t3, #20; JUMPIF >= 12 (B3)
   * B2 [6..11]: t6 = t4_i8 XOR #0x12345678; t8_s8 = LOAD(t6 as signed INT8);
   *             t9 = t5 + t8_s8; t7 = t6 + #1; t10 = t3 + #1; JUMP 4
   * B3 [12..12]: RETURN t5 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, t0, eu_imm(0), IROP_NONE);                                     /* 0 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, t1_i8, irop_make_imm32(-1, 1662366621, IROP_BTYPE_INT8), IROP_NONE); /* 1 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, t2, eu_imm(0), IROP_NONE);                                     /* 2 */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                                 /* 3 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, t3, eu_imm(20));                                       /* 4 (B1) */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(12), eu_imm(UT_GE), IROP_NONE);                         /* 5 */
  eu_add_raw(ir, TCCIR_OP_XOR, t6, t4_i8, eu_imm(0x12345678));                                   /* 6 (B2) */
  eu_add_raw(ir, TCCIR_OP_LOAD, t8_s8, utb_temp(6, IROP_BTYPE_INT8), IROP_NONE);                 /* 7 */
  eu_add_raw(ir, TCCIR_OP_ADD, t9, t5, t8_s8);                                                   /* 8 */
  eu_add_raw(ir, TCCIR_OP_ADD, t7, t6, eu_imm(1));                                               /* 9 */
  eu_add_raw(ir, TCCIR_OP_ADD, t10, t3, eu_imm(1));                                              /* 10 */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(4), IROP_NONE, IROP_NONE);                                /* 11 */
  eu_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, t5, IROP_NONE);                                /* 12 (B3) */
  ir->compact_instructions[4].is_jump_target = 1;
  ir->compact_instructions[12].is_jump_target = 1;

  IRSSAState *ssa = NULL;
  IRCFG *cfg = NULL;
  IRSSAOptCtx *ctx = eu_make_ctx(ir, &ssa, &cfg);
  int preds[2] = {cfg->instr_to_block[0], cfg->instr_to_block[6]};
  int32_t ivs[2] = {eu_tvr(0), eu_tvr(10)};
  int32_t uvs[2] = {utb_vreg(t1_i8), eu_tvr(7)};
  int32_t avs[2] = {eu_tvr(2), eu_tvr(9)};
  eu_add_phi(ssa, cfg->instr_to_block[4], eu_tvr(3), ivs, preds, 2);
  IRPhiNode *uphi = eu_add_phi(ssa, cfg->instr_to_block[4], utb_vreg(t4_i8), uvs, preds, 2);
  uphi->btype = IROP_BTYPE_INT8;
  uphi->is_unsigned = 1;
  eu_add_phi(ssa, cfg->instr_to_block[4], eu_tvr(5), avs, preds, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  uint32_t u = 1662366621u;
  uint32_t acc = 0;
  for (int i = 0; i < 20; i++) {
    uint32_t x = u ^ 0x12345678u;
    int32_t ext = (int8_t)(uint8_t)x;
    acc = (uint32_t)((int32_t)acc + ext);
    u = x + 1u;
  }

  UT_ASSERT(ssa_opt_loop_const_sim_ssa(ctx) > 0);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(eu_has_reachable_cycle(ctx->cfg), 0);

  ssa_opt_cprop(ctx);
  uint32_t got = 0;
  int found = 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_RETURNVALUE) {
      IROperand s1 = tcc_ir_op_get_src1(ir, q);
      if (irop_is_immediate(s1)) {
        got = (uint32_t)irop_get_imm32(s1);
        found = 1;
      } else {
        IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, irop_get_vreg(s1));
        if (vi && vi->def_instr >= 0 &&
            ir->compact_instructions[vi->def_instr].op == TCCIR_OP_ASSIGN) {
          got = (uint32_t)tcc_ir_op_src1_imm(ir, &ir->compact_instructions[vi->def_instr]);
          found = 1;
        }
      }
    }
  }
  UT_ASSERT_EQ(found, 1);
  UT_ASSERT_EQ((int32_t)got, (int32_t)acc);

  /* Also ensure u itself was not truncated to 8 bits on trip 0: if we return t4_i8
   * on a fresh 1-trip copy, u after 1 trip is (1662366621 ^ 0x12345678) + 1. */
  eu_free_ctx(ctx, ir);

  ir = utb_new();
  ir->next_temporary_variable = 10;
  eu_add_raw(ir, TCCIR_OP_ASSIGN, t0, eu_imm(0), IROP_NONE);                                     /* 0 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, t1_i8, irop_make_imm32(-1, 1662366621, IROP_BTYPE_INT8), IROP_NONE); /* 1 */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                                 /* 2 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, t3, eu_imm(20));                                       /* 3 (B1) */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(9), eu_imm(UT_GE), IROP_NONE);                          /* 4 */
  eu_add_raw(ir, TCCIR_OP_SHR, t6, t4_i8, eu_imm(16));                                           /* 5 (B2) */
  eu_add_raw(ir, TCCIR_OP_XOR, t7, t4_i8, t6);                                                   /* 6 */
  eu_add_raw(ir, TCCIR_OP_ADD, t5, t3, eu_imm(1));                                               /* 7 */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(3), IROP_NONE, IROP_NONE);                                /* 8 */
  eu_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, t4_i8, IROP_NONE);                             /* 9 (B3) */
  ir->compact_instructions[3].is_jump_target = 1;
  ir->compact_instructions[9].is_jump_target = 1;

  ctx = eu_make_ctx(ir, &ssa, &cfg);
  int preds2[2] = {cfg->instr_to_block[0], cfg->instr_to_block[5]};
  int32_t ivs2[2] = {eu_tvr(0), eu_tvr(5)};
  int32_t uvs2[2] = {utb_vreg(t1_i8), eu_tvr(7)};
  eu_add_phi(ssa, cfg->instr_to_block[3], eu_tvr(3), ivs2, preds2, 2);
  uphi = eu_add_phi(ssa, cfg->instr_to_block[3], utb_vreg(t4_i8), uvs2, preds2, 2);
  uphi->btype = IROP_BTYPE_INT8;
  uphi->is_unsigned = 1;
  tcc_ir_ssa_opt_rebuild(ctx);

  u = 1662366621u;
  for (int i = 0; i < 20; i++)
    u ^= (u >> 16);

  UT_ASSERT(ssa_opt_loop_const_sim_ssa(ctx) > 0);
  ssa_opt_cprop(ctx);
  found = 0;
  got = 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_RETURNVALUE) {
      IROperand s1 = tcc_ir_op_get_src1(ir, q);
      if (irop_is_immediate(s1)) {
        got = (uint32_t)irop_get_imm32(s1);
        found = 1;
      } else {
        IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, irop_get_vreg(s1));
        if (vi && vi->def_instr >= 0 &&
            ir->compact_instructions[vi->def_instr].op == TCCIR_OP_ASSIGN) {
          got = (uint32_t)tcc_ir_op_src1_imm(ir, &ir->compact_instructions[vi->def_instr]);
          found = 1;
        }
      }
    }
  }
  UT_ASSERT_EQ(found, 1);
  UT_ASSERT_EQ((int32_t)got, (int32_t)u);

  eu_free_ctx(ctx, ir);
  return 0;
}

/* 13. Loop reading and overwriting an isolated recorded frame-object word slot
 * (e.g. a residual array element left after early unroll + slot_const, 232_fuzz)
 * simulates the slot and emits its final constant store on exit. */
UT_TEST(test_ssa_loop_const_sim_isolated_frame_object_slot)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 12;
  TCCState st = {0};
  TCCState *saved_st = tcc_state;
  st.optimize = 2;
  st.opt_store_load_fwd = 1;
  st.ir = ir;
  tcc_state = &st;
  int obj_off = tcc_ir_frame_alloc(0, 32, -4);
  IROperand slot = irop_make_stackoff(-1, obj_off + 28, 1, 0, I32);

  /* B0 [0..3]: slot = 100; t0 = 0; t1 = 0; NOP
   * B1 [4..5]: i(t2)=phi(B0:t0, B2:t6); acc(t3)=phi(B0:t1, B2:t5);
   *            CMP t2, #7; JUMPIF >= 11 (B3)
   * B2 [6..10]: t4 = LOAD(slot); t5 = t3 + t4; STORE(slot, #3); t6 = t2 + #1; JUMP 4
   * B3 [11..13]: t7 = LOAD(slot); t8 = t3 + t7; RETURN t8
   * Expected: iter 0 adds 100, iters 1..6 add 3*6=18 -> acc=118, final slot=3 -> 121. */
  eu_add_raw(ir, TCCIR_OP_STORE, slot, eu_imm(100), IROP_NONE);             /* 0 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(0), eu_imm(0), IROP_NONE);         /* 1 */
  eu_add_raw(ir, TCCIR_OP_ASSIGN, eu_tmp(1), eu_imm(0), IROP_NONE);         /* 2 */
  eu_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);            /* 3 */
  eu_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, eu_tmp(2), eu_imm(7));            /* 4 (B1) */
  eu_add_raw(ir, TCCIR_OP_JUMPIF, eu_imm(11), eu_imm(UT_GE), IROP_NONE);    /* 5 */
  eu_add_raw(ir, TCCIR_OP_LOAD, eu_tmp(4), slot, IROP_NONE);                /* 6 (B2) */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(5), eu_tmp(3), eu_tmp(4));            /* 7 */
  eu_add_raw(ir, TCCIR_OP_STORE, slot, eu_imm(3), IROP_NONE);               /* 8 */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(6), eu_tmp(2), eu_imm(1));            /* 9 */
  eu_add_raw(ir, TCCIR_OP_JUMP, eu_imm(4), IROP_NONE, IROP_NONE);           /* 10 */
  eu_add_raw(ir, TCCIR_OP_LOAD, eu_tmp(7), slot, IROP_NONE);                /* 11 (B3) */
  eu_add_raw(ir, TCCIR_OP_ADD, eu_tmp(8), eu_tmp(3), eu_tmp(7));            /* 12 */
  eu_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, eu_tmp(8), IROP_NONE);    /* 13 */
  ir->compact_instructions[4].is_jump_target = 1;
  ir->compact_instructions[11].is_jump_target = 1;

  IRSSAState *ssa = NULL;
  IRCFG *cfg = NULL;
  IRSSAOptCtx *ctx = eu_make_ctx(ir, &ssa, &cfg);
  int preds[2] = {cfg->instr_to_block[0], cfg->instr_to_block[6]};
  int32_t ivs[2] = {eu_tvr(0), eu_tvr(6)};
  int32_t acs[2] = {eu_tvr(1), eu_tvr(5)};
  eu_add_phi(ssa, cfg->instr_to_block[4], eu_tvr(2), ivs, preds, 2);
  eu_add_phi(ssa, cfg->instr_to_block[4], eu_tvr(3), acs, preds, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int ch = ssa_opt_loop_const_sim_ssa(ctx);
  int cyc = eu_has_reachable_cycle(ctx->cfg);
  if (ch > 0) {
    ssa_opt_slot_const(ctx);
    ssa_opt_cprop(ctx);
    ssa_opt_fold(ctx);
    ssa_opt_cprop(ctx);
  }
  tcc_state = saved_st;
  UT_ASSERT(ch > 0);
  UT_ASSERT_EQ(cyc, 0);

  int got = -1;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_RETURNVALUE && irop_is_immediate(tcc_ir_op_get_src1(ir, q)))
      got = (int)tcc_ir_op_src1_imm(ir, q);
  }
  UT_ASSERT_EQ(got, 121);

  eu_free_ctx(ctx, ir);
  return 0;
}
