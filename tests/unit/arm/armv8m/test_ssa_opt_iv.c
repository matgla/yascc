/*
 *  test_ssa_opt_iv.c - unit tests for SSA induction variable analysis (iv.c)
 */

#include "ssa_build.h"
#include "source/opt/ssa/include/ssa_opt.h"
#include "loop/iv.h"
#include "ut.h"

#define USING_GLOBALS
#include "tcc.h"

#define I32 IROP_BTYPE_INT32
#define I64 IROP_BTYPE_INT64
#define UT_EQ 0x94
#define UT_NE 0x95
#define UT_LT 0x9c
#define UT_GE 0x9d

static IROperand ivt_imm(int v)
{
  return irop_make_imm32(-1, v, I32);
}

static IROperand ivt_tmp(int pos)
{
  return utb_temp(pos, I32);
}

static IROperand ivt_tmp64(int pos)
{
  return utb_temp(pos, I64);
}

static int32_t ivt_tvr(int pos)
{
  return utb_vreg(ivt_tmp(pos));
}

static void ivt_add_raw(TCCIRState *ir, TccIrOp op, IROperand d, IROperand s1, IROperand s2)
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

static IRPhiNode *ivt_add_phi(IRSSAState *ssa, int blk, int32_t dest, int btype, int is_unsigned,
                              const int32_t *vrs, const int *preds, int n)
{
  IRPhiNode *phi = tcc_mallocz(sizeof(IRPhiNode));
  phi->dest_vreg = dest;
  phi->orig_vreg = dest;
  phi->btype = btype;
  phi->is_unsigned = (uint8_t)is_unsigned;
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

static IRSSAOptCtx *ivt_make_ctx(TCCIRState *ir, IRSSAState *ssa, IRCFG *cfg)
{
  tcc_ir_cfg_compute_dominators(cfg);
  tcc_ir_cfg_compute_dom_frontiers(cfg);
  IRSSAOptCtx *ctx = tcc_mallocz(sizeof(IRSSAOptCtx));
  tcc_ir_ssa_opt_init(ctx, ir, ssa, cfg);
  return ctx;
}

static void ivt_free_ctx(IRSSAOptCtx *ctx, TCCIRState *ir)
{
  tcc_ir_ssa_opt_free(ctx);
  if (ctx->ssa)
    tcc_ir_ssa_free(ctx->ssa);
  if (ctx->cfg)
    tcc_ir_cfg_free(ctx->cfg);
  tcc_free(ctx);
  utb_free(ir);
}

/* Detect 32-bit, narrow 8-bit unsigned/signed, and 64-bit counters in one loop,
 * while rejecting a header PHI whose update sits in a non-dominating branch arm. */
UT_TEST(test_ssa_iv_counters_32bit_narrow_and_64bit)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 24;

  /* B0 [0..4]: t0 = 0; t1 = param0 & 255; t2 = 10; t3 = 100(i64); t4 = 5
   * B1 [5..13]: loop body + diamond for non-dominating t4:
   *   t10 = t5 + 1 (32-bit signed, init 0, step +1)
   *   t11 = t6 + 1; t12 = t11 & 255 (8-bit unsigned, symbolic init, step +1)
   *   t13 = t7 - 2; t14 = t13 << 24; t15 = t14 >>s 24 (8-bit signed, init 10, step -2)
   *   t16 = t8 + 1 (64-bit, init 100, step +1)
   *   CMP t10, 3; JUMPIF == -> B3 (skips B2)
   * B2 [14..15]: t17 = t9 + 1; JUMP B3
   * B3 [16..17]: t18 = phi(B1:t9, B2:t17); CMP t10, 32; JUMPIF < -> B1
   * B4 [18..18]: RETURN t10 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);                  /* 0 (B0) */
  ivt_add_raw(ir, TCCIR_OP_AND, ivt_tmp(1), utb_param(0, I32), ivt_imm(255));           /* 1 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(2), ivt_imm(10), IROP_NONE);                 /* 2 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp64(3), irop_make_imm32(-1, 100, I64), IROP_NONE); /* 3 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(4), ivt_imm(5), IROP_NONE);                  /* 4 */

  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(10), ivt_tmp(5), ivt_imm(1));                   /* 5 (B1) */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(11), ivt_tmp(6), ivt_imm(1));                   /* 6 */
  ivt_add_raw(ir, TCCIR_OP_AND, ivt_tmp(12), ivt_tmp(11), ivt_imm(255));                /* 7 */
  ivt_add_raw(ir, TCCIR_OP_SUB, ivt_tmp(13), ivt_tmp(7), ivt_imm(2));                   /* 8 */
  ivt_add_raw(ir, TCCIR_OP_SHL, ivt_tmp(14), ivt_tmp(13), ivt_imm(24));                 /* 9 */
  ivt_add_raw(ir, TCCIR_OP_SAR, ivt_tmp(15), ivt_tmp(14), ivt_imm(24));                 /* 10 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp64(16), ivt_tmp64(8), irop_make_imm32(-1, 1, I64)); /* 11 */
  ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(10), ivt_imm(3));                    /* 12 */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(16), ivt_imm(UT_EQ), IROP_NONE);             /* 13 */

  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(17), ivt_tmp(9), ivt_imm(1));                   /* 14 (B2) */
  ivt_add_raw(ir, TCCIR_OP_JUMP, ivt_imm(16), IROP_NONE, IROP_NONE);                    /* 15 */

  ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(10), ivt_imm(32));                   /* 16 (B3 latch) */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(5), ivt_imm(UT_LT), IROP_NONE);              /* 17 */

  ivt_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, ivt_tmp(10), IROP_NONE);             /* 18 (B4) */
  ir->compact_instructions[5].is_jump_target = 1;
  ir->compact_instructions[16].is_jump_target = 1;
  ir->compact_instructions[18].is_jump_target = 1;

  IRCFG *cfg = tcc_ir_cfg_build(ir);
  UT_ASSERT_EQ(cfg->num_blocks, 5);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);

  int h_preds[2] = {0, 3};
  int32_t v5[2] = {ivt_tvr(0), ivt_tvr(10)};
  int32_t v6[2] = {ivt_tvr(1), ivt_tvr(12)};
  int32_t v7[2] = {ivt_tvr(2), ivt_tvr(15)};
  int32_t v8[2] = {ivt_tvr(3), ivt_tvr(16)};
  int32_t v9[2] = {ivt_tvr(4), ivt_tvr(18)};
  ivt_add_phi(ssa, 1, ivt_tvr(9), I32, 0, v9, h_preds, 2);
  ivt_add_phi(ssa, 1, ivt_tvr(8), I64, 0, v8, h_preds, 2);
  ivt_add_phi(ssa, 1, ivt_tvr(7), I32, 0, v7, h_preds, 2);
  ivt_add_phi(ssa, 1, ivt_tvr(6), I32, 0, v6, h_preds, 2);
  ivt_add_phi(ssa, 1, ivt_tvr(5), I32, 0, v5, h_preds, 2);

  int j_preds[2] = {1, 2};
  int32_t v18[2] = {ivt_tvr(9), ivt_tvr(17)};
  ivt_add_phi(ssa, 3, ivt_tvr(18), I32, 0, v18, j_preds, 2);

  IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
  SsaLoop *loops = NULL;
  int nloops = ssa_iv_collect_loops(ctx, &loops);
  UT_ASSERT_EQ(nloops, 1);

  SsaIV ivs[SSA_IV_MAX];
  int nivs = ssa_iv_find_counters(ctx, &loops[0], ivs, SSA_IV_MAX);
  UT_ASSERT_EQ(nivs, 4);

  UT_ASSERT_EQ(ivs[0].phi_vr, ivt_tvr(5));
  UT_ASSERT_EQ(ivs[0].has_const_init, 1);
  UT_ASSERT_EQ((int)ivs[0].init_val, 0);
  UT_ASSERT_EQ((int)ivs[0].step, 1);
  UT_ASSERT_EQ((int)ivs[0].width, 32);
  UT_ASSERT_EQ((int)ivs[0].is_unsigned, 0);

  UT_ASSERT_EQ(ivs[1].phi_vr, ivt_tvr(6));
  UT_ASSERT_EQ(ivs[1].has_const_init, 0);
  UT_ASSERT_EQ((int)ivs[1].step, 1);
  UT_ASSERT_EQ((int)ivs[1].width, 8);
  UT_ASSERT_EQ((int)ivs[1].is_unsigned, 1);

  UT_ASSERT_EQ(ivs[2].phi_vr, ivt_tvr(7));
  UT_ASSERT_EQ(ivs[2].has_const_init, 1);
  UT_ASSERT_EQ((int)ivs[2].init_val, 10);
  UT_ASSERT_EQ((int)ivs[2].step, -2);
  UT_ASSERT_EQ((int)ivs[2].width, 8);
  UT_ASSERT_EQ((int)ivs[2].is_unsigned, 0);

  UT_ASSERT_EQ(ivs[3].phi_vr, ivt_tvr(8));
  UT_ASSERT_EQ(ivs[3].has_const_init, 1);
  UT_ASSERT_EQ((int)ivs[3].init_val, 100);
  UT_ASSERT_EQ((int)ivs[3].step, 1);
  UT_ASSERT_EQ((int)ivs[3].width, 64);

  ssa_iv_free_loops(loops, nloops);
  ivt_free_ctx(ctx, ir);
  return 0;
}

/* Derived-IV classification: multi-base pure walks (`d[i] = s[i]`) and affine
 * sliding-window groups (`w[i - 3]` + `w[i]`) are found, while a scaled deref
 * whose counter is kept (`i & 1`) is skipped. */
UT_TEST(test_ssa_iv_derived_multi_base_affine_and_kept_counter)
{
  /* 1. Multi-base `d[i] = s[i]` on rotated bottom-tested loop -> 2 DIVs. */
  {
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 12;
    IROperand t4_deref = ivt_tmp(4); t4_deref.is_lval = 1;
    IROperand t6_deref = ivt_tmp(6); t6_deref.is_lval = 1;

    /* B0 [0..0]: t0 = 0
     * B1 [1..8]: t1 = phi(0, t8); t3 = t1 << 2; t4 = param1 + t3; t5 = t1 << 2;
     *            t6 = param0 + t5; t7 = LOAD *t4; STORE *t6, t7; t8 = t1 + 1;
     *            CMP t8, 24; JUMPIF < -> 1
     * B2 [10..10]: RETURNVOID */
    ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);              /* 0 */
    ivt_add_raw(ir, TCCIR_OP_SHL, ivt_tmp(3), ivt_tmp(1), ivt_imm(2));                /* 1 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(4), utb_param(1, I32), ivt_tmp(3));         /* 2 */
    ivt_add_raw(ir, TCCIR_OP_SHL, ivt_tmp(5), ivt_tmp(1), ivt_imm(2));                /* 3 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(6), utb_param(0, I32), ivt_tmp(5));         /* 4 */
    ivt_add_raw(ir, TCCIR_OP_LOAD, ivt_tmp(7), t4_deref, IROP_NONE);                  /* 5 */
    ivt_add_raw(ir, TCCIR_OP_STORE, t6_deref, ivt_tmp(7), IROP_NONE);                 /* 6 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(8), ivt_tmp(1), ivt_imm(1));                /* 7 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(8), ivt_imm(24));                /* 8 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(1), ivt_imm(UT_LT), IROP_NONE);          /* 9 */
    ivt_add_raw(ir, TCCIR_OP_RETURNVOID, IROP_NONE, IROP_NONE, IROP_NONE);            /* 10 */
    ir->compact_instructions[1].is_jump_target = 1;

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
    int preds[2] = {0, 1};
    int32_t v1[2] = {ivt_tvr(0), ivt_tvr(8)};
    ivt_add_phi(ssa, 1, ivt_tvr(1), I32, 0, v1, preds, 2);

    IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
    SsaLoop *loops = NULL;
    int nloops = ssa_iv_collect_loops(ctx, &loops);
    UT_ASSERT_EQ(nloops, 1);
    SsaIV ivs[SSA_IV_MAX];
    int nivs = ssa_iv_find_counters(ctx, &loops[0], ivs, SSA_IV_MAX);
    UT_ASSERT_EQ(nivs, 1);
    SsaDerivedIV divs[SSA_DIV_MAX];
    int ndivs = ssa_iv_find_derived(ctx, &loops[0], ivs, nivs, divs, SSA_DIV_MAX);
    UT_ASSERT_EQ(ndivs, 2);
    UT_ASSERT_EQ(divs[0].stride, 4);
    UT_ASSERT_EQ(divs[1].stride, 4);

    ssa_iv_free_loops(loops, nloops);
    ivt_free_ctx(ctx, ir);
  }

  /* 2. Scaled deref with extra `i & 1` read -> 0 DIVs (counter cannot go). */
  {
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 12;
    IROperand t4_deref = ivt_tmp(4); t4_deref.is_lval = 1;

    ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);              /* 0 */
    ivt_add_raw(ir, TCCIR_OP_SHL, ivt_tmp(3), ivt_tmp(1), ivt_imm(2));                /* 1 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(4), utb_param(0, I32), ivt_tmp(3));         /* 2 */
    ivt_add_raw(ir, TCCIR_OP_LOAD, ivt_tmp(5), t4_deref, IROP_NONE);                  /* 3 */
    ivt_add_raw(ir, TCCIR_OP_AND, ivt_tmp(6), ivt_tmp(1), ivt_imm(1));                /* 4 extra use */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(7), ivt_tmp(5), ivt_tmp(6));                /* 5 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(8), ivt_tmp(1), ivt_imm(1));                /* 6 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(8), ivt_imm(24));                /* 7 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(1), ivt_imm(UT_LT), IROP_NONE);          /* 8 */
    ivt_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, ivt_tmp(7), IROP_NONE);          /* 9 */
    ir->compact_instructions[1].is_jump_target = 1;

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
    int preds[2] = {0, 1};
    int32_t v1[2] = {ivt_tvr(0), ivt_tvr(8)};
    ivt_add_phi(ssa, 1, ivt_tvr(1), I32, 0, v1, preds, 2);

    IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
    SsaLoop *loops = NULL;
    int nloops = ssa_iv_collect_loops(ctx, &loops);
    UT_ASSERT_EQ(nloops, 1);
    SsaIV ivs[SSA_IV_MAX];
    int nivs = ssa_iv_find_counters(ctx, &loops[0], ivs, SSA_IV_MAX);
    UT_ASSERT_EQ(nivs, 1);
    SsaDerivedIV divs[SSA_DIV_MAX];
    int ndivs = ssa_iv_find_derived(ctx, &loops[0], ivs, nivs, divs, SSA_DIV_MAX);
    UT_ASSERT_EQ(ndivs, 0);

    ssa_iv_free_loops(loops, nloops);
    ivt_free_ctx(ctx, ir);
  }

  /* 3. Affine sliding-window group (`w[i - 3]` + `w[i]`): both admitted and
   *    linked via share_with onto one primary with origin = -12. */
  {
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 16;
    IROperand t5_deref = ivt_tmp(5); t5_deref.is_lval = 1;
    IROperand t7_deref = ivt_tmp(7); t7_deref.is_lval = 1;

    ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(16), IROP_NONE);             /* 0 */
    ivt_add_raw(ir, TCCIR_OP_SUB, ivt_tmp(3), ivt_tmp(1), ivt_imm(3));                /* 1: i - 3 */
    ivt_add_raw(ir, TCCIR_OP_SHL, ivt_tmp(4), ivt_tmp(3), ivt_imm(2));                /* 2 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(5), utb_param(0, I32), ivt_tmp(4));         /* 3: &w[i-3] */
    ivt_add_raw(ir, TCCIR_OP_SHL, ivt_tmp(6), ivt_tmp(1), ivt_imm(2));                /* 4 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(7), utb_param(0, I32), ivt_tmp(6));         /* 5: &w[i] */
    ivt_add_raw(ir, TCCIR_OP_LOAD, ivt_tmp(8), t5_deref, IROP_NONE);                  /* 6 */
    ivt_add_raw(ir, TCCIR_OP_STORE, t7_deref, ivt_tmp(8), IROP_NONE);                 /* 7 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(9), ivt_tmp(1), ivt_imm(1));                /* 8 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(9), ivt_imm(80));                /* 9 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(1), ivt_imm(UT_LT), IROP_NONE);          /* 10 */
    ivt_add_raw(ir, TCCIR_OP_RETURNVOID, IROP_NONE, IROP_NONE, IROP_NONE);            /* 11 */
    ir->compact_instructions[1].is_jump_target = 1;

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
    int preds[2] = {0, 1};
    int32_t v1[2] = {ivt_tvr(0), ivt_tvr(9)};
    ivt_add_phi(ssa, 1, ivt_tvr(1), I32, 0, v1, preds, 2);

    IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
    SsaLoop *loops = NULL;
    int nloops = ssa_iv_collect_loops(ctx, &loops);
    UT_ASSERT_EQ(nloops, 1);
    SsaIV ivs[SSA_IV_MAX];
    int nivs = ssa_iv_find_counters(ctx, &loops[0], ivs, SSA_IV_MAX);
    UT_ASSERT_EQ(nivs, 1);
    SsaDerivedIV divs[SSA_DIV_MAX];
    int ndivs = ssa_iv_find_derived(ctx, &loops[0], ivs, nivs, divs, SSA_DIV_MAX);
    UT_ASSERT_EQ(ndivs, 2);
    UT_ASSERT_EQ(divs[0].offset, -12);
    UT_ASSERT_EQ(divs[0].origin, -12);
    UT_ASSERT_EQ(divs[0].share_with, -1);
    UT_ASSERT_EQ(divs[1].offset, 0);
    UT_ASSERT_EQ(divs[1].share_with, 0);

    ssa_iv_free_loops(loops, nloops);
    ivt_free_ctx(ctx, ir);
  }

  return 0;
}

UT_COVERS("ssa_iv_collect_loops");
UT_COVERS("ssa_iv_find_counters");
UT_COVERS("ssa_iv_find_derived");
