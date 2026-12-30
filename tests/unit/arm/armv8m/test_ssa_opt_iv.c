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

static int ivt_count_op(TCCIRState *ir, TccIrOp op)
{
  int c = 0;
  for (int i = 0; i < ir->next_instruction_index; i++)
    if (ir->compact_instructions[i].op == op)
      c++;
  return c;
}

/* Strength-reduce a rotated single-array sum loop (`s += a[i]`, i = 0..24):
 * splits the ALU-folded deref into LOAD, replaces counter `i` with a walked
 * pointer PHI + unsigned end-pointer compare, and preserves SSA invariants. */
UT_TEST(test_ssa_iv_strength_single_array_elim)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 12;
  IROperand t4_deref = ivt_tmp(4);
  t4_deref.is_lval = 1;

  /* B0 [0..1]: t0 = 0 (i0); t9 = 0 (s0)
   * B1 [2..7]: t1 = phi(0:t0, 1:t8); t2 = phi(0:t9, 1:t6);
   *            t3 = t1 << 2; t4 = param0 + t3; t6 = t2 + *t4;
   *            t8 = t1 + 1; CMP t8, 24; JUMPIF < -> 2
   * B2 [8..8]: RETURNVALUE t6 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);        /* 0 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(9), ivt_imm(0), IROP_NONE);        /* 1 */
  ivt_add_raw(ir, TCCIR_OP_SHL, ivt_tmp(3), ivt_tmp(1), ivt_imm(2));          /* 2 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(4), utb_param(0, I32), ivt_tmp(3));   /* 3 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(6), ivt_tmp(2), t4_deref);            /* 4 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(8), ivt_tmp(1), ivt_imm(1));          /* 5 */
  ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(8), ivt_imm(24));          /* 6 */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(2), ivt_imm(UT_LT), IROP_NONE);    /* 7 */
  ivt_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, ivt_tmp(6), IROP_NONE);    /* 8 */
  ir->compact_instructions[2].is_jump_target = 1;

  IRCFG *cfg = tcc_ir_cfg_build(ir);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
  int preds[2] = {0, 1};
  int32_t v1[2] = {ivt_tvr(0), ivt_tvr(8)};
  int32_t v2[2] = {ivt_tvr(9), ivt_tvr(6)};
  ivt_add_phi(ssa, 1, ivt_tvr(2), I32, 0, v2, preds, 2);
  ivt_add_phi(ssa, 1, ivt_tvr(1), I32, 0, v1, preds, 2);

  IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
  int ch = ssa_opt_iv_strength(ctx);
  UT_ASSERT(ch > 0);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  /* SHL is gone, ALU-folded deref split into explicit LOAD, and JUMPIF is <U (0x92). */
  UT_ASSERT_EQ(ivt_count_op(ir, TCCIR_OP_SHL), 0);
  UT_ASSERT_EQ(ivt_count_op(ir, TCCIR_OP_LOAD), 1);
  int saw_ult = 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    if (ir->compact_instructions[i].op == TCCIR_OP_JUMPIF &&
        tcc_ir_op_src1_imm(ir, &ir->compact_instructions[i]) == TOK_ULT)
      saw_ult = 1;
  }
  UT_ASSERT_EQ(saw_ult, 1);

  ivt_free_ctx(ctx, ir);
  return 0;
}

/* Strength-reduce (1) a register-limit multi-base copy `d[i] = s[i]` with a
 * dominating signed zero-trip guard, and (2) an affine sliding-window loop
 * `w[i] = w[i - 3]` sharing a single walked pointer at origin = -12. */
UT_TEST(test_ssa_iv_strength_multi_base_and_affine)
{
  /* 1. Multi-base `d[i] = s[i]` with register limit `param2` and guard `0 >= param2`. */
  {
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 12;
    IROperand t4_deref = ivt_tmp(4); t4_deref.is_lval = 1;
    IROperand t6_deref = ivt_tmp(6); t6_deref.is_lval = 1;

    /* B0 [0..2]: t0 = 0; CMP t0, param2; JUMPIF >= -> 12
     * B1 [3..11]: t1 = phi(0:t0, 1:t8); t3 = t1<<2; t4 = param1+t3;
     *             t5 = t1<<2; t6 = param0+t5; t7 = LOAD *t4; STORE *t6, t7;
     *             t8 = t1+1; CMP t8, param2; JUMPIF < -> 3
     * B2 [12..12]: RETURNVOID */
    ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);        /* 0 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(0), utb_param(2, I32));    /* 1 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(12), ivt_imm(UT_GE), IROP_NONE);   /* 2 */
    ivt_add_raw(ir, TCCIR_OP_SHL, ivt_tmp(3), ivt_tmp(1), ivt_imm(2));          /* 3 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(4), utb_param(1, I32), ivt_tmp(3));   /* 4 */
    ivt_add_raw(ir, TCCIR_OP_SHL, ivt_tmp(5), ivt_tmp(1), ivt_imm(2));          /* 5 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(6), utb_param(0, I32), ivt_tmp(5));   /* 6 */
    ivt_add_raw(ir, TCCIR_OP_LOAD, ivt_tmp(7), t4_deref, IROP_NONE);            /* 7 */
    ivt_add_raw(ir, TCCIR_OP_STORE, t6_deref, ivt_tmp(7), IROP_NONE);           /* 8 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(8), ivt_tmp(1), ivt_imm(1));          /* 9 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(8), utb_param(2, I32));    /* 10 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(3), ivt_imm(UT_LT), IROP_NONE);    /* 11 */
    ivt_add_raw(ir, TCCIR_OP_RETURNVOID, IROP_NONE, IROP_NONE, IROP_NONE);      /* 12 */
    ir->compact_instructions[3].is_jump_target = 1;
    ir->compact_instructions[12].is_jump_target = 1;

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
    int preds[2] = {0, 1};
    int32_t v1[2] = {ivt_tvr(0), ivt_tvr(8)};
    ivt_add_phi(ssa, 1, ivt_tvr(1), I32, 0, v1, preds, 2);

    IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
    int ch = ssa_opt_iv_strength(ctx);
    UT_ASSERT(ch > 0);
    UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
    /* Only 1 SHL remains (the preheader `param2 << 2` for end_ptr); both in-loop SHLs are gone. */
    UT_ASSERT_EQ(ivt_count_op(ir, TCCIR_OP_SHL), 1);

    ivt_free_ctx(ctx, ir);
  }

  /* 2. Affine sliding-window `w[i] = w[i - 3]` (`i = 16..80`): 1 shared pointer PHI! */
  {
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 16;
    IROperand t5_deref = ivt_tmp(5); t5_deref.is_lval = 1;
    IROperand t7_deref = ivt_tmp(7); t7_deref.is_lval = 1;

    ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(16), IROP_NONE);       /* 0 */
    ivt_add_raw(ir, TCCIR_OP_SUB, ivt_tmp(3), ivt_tmp(1), ivt_imm(3));          /* 1 */
    ivt_add_raw(ir, TCCIR_OP_SHL, ivt_tmp(4), ivt_tmp(3), ivt_imm(2));          /* 2 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(5), utb_param(0, I32), ivt_tmp(4));   /* 3 */
    ivt_add_raw(ir, TCCIR_OP_SHL, ivt_tmp(6), ivt_tmp(1), ivt_imm(2));          /* 4 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(7), utb_param(0, I32), ivt_tmp(6));   /* 5 */
    ivt_add_raw(ir, TCCIR_OP_LOAD, ivt_tmp(8), t5_deref, IROP_NONE);            /* 6 */
    ivt_add_raw(ir, TCCIR_OP_STORE, t7_deref, ivt_tmp(8), IROP_NONE);           /* 7 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(9), ivt_tmp(1), ivt_imm(1));          /* 8 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(9), ivt_imm(80));          /* 9 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(1), ivt_imm(UT_LT), IROP_NONE);    /* 10 */
    ivt_add_raw(ir, TCCIR_OP_RETURNVOID, IROP_NONE, IROP_NONE, IROP_NONE);      /* 11 */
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
    int ch = ssa_opt_iv_strength(ctx);
    UT_ASSERT(ch > 0);
    UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
    UT_ASSERT_EQ(ivt_count_op(ir, TCCIR_OP_SHL), 0);
    UT_ASSERT_EQ(ivt_count_op(ir, TCCIR_OP_SUB), 0);

    ivt_free_ctx(ctx, ir);
  }

  return 0;
}

/* Top-tested register-limit loop (`CMP i_phi, n; JUMPIF >= -> exit`) where a
 * non-IV header PHI (`s_phi`) is read directly in `exit` (`RETURNVALUE s_phi`):
 * inserting the pre-loop signed guard edge `open_ph -> exit` must repair
 * `s_phi`'s live-out dominance via an exit PHI (`ssa_edit_check == 0`). */
UT_TEST(test_ssa_iv_strength_top_tested_reg_limit_live_out_phi)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 12;
  IROperand t4_deref = ivt_tmp(4);
  t4_deref.is_lval = 1;

  /* B0 [0..1]: t0 = 0 (i0); t9 = 0 (s0)
   * B1 [2..3]: t1 = phi(0:t0, 2:t8); t2 = phi(0:t9, 2:t6);
   *            CMP t1, param1; JUMPIF >= -> 9
   * B2 [4..8]: t3 = t1 << 2; t4 = param0 + t3; t6 = t2 + *t4;
   *            t8 = t1 + 1; JUMP -> 2
   * B3 [9..9]: RETURNVALUE t2 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);        /* 0 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(9), ivt_imm(0), IROP_NONE);        /* 1 */
  ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(1), utb_param(1, I32));    /* 2 */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(9), ivt_imm(UT_GE), IROP_NONE);    /* 3 */
  ivt_add_raw(ir, TCCIR_OP_SHL, ivt_tmp(3), ivt_tmp(1), ivt_imm(2));          /* 4 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(4), utb_param(0, I32), ivt_tmp(3));   /* 5 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(6), ivt_tmp(2), t4_deref);            /* 6 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(8), ivt_tmp(1), ivt_imm(1));          /* 7 */
  ivt_add_raw(ir, TCCIR_OP_JUMP, ivt_imm(2), IROP_NONE, IROP_NONE);           /* 8 */
  ivt_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, ivt_tmp(2), IROP_NONE);    /* 9 */
  ir->compact_instructions[2].is_jump_target = 1;
  ir->compact_instructions[9].is_jump_target = 1;

  IRCFG *cfg = tcc_ir_cfg_build(ir);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
  int preds[2] = {0, 2};
  int32_t v1[2] = {ivt_tvr(0), ivt_tvr(8)};
  int32_t v2[2] = {ivt_tvr(9), ivt_tvr(6)};
  ivt_add_phi(ssa, 1, ivt_tvr(2), I32, 0, v2, preds, 2);
  ivt_add_phi(ssa, 1, ivt_tvr(1), I32, 0, v1, preds, 2);

  IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
  int ch = ssa_opt_iv_strength(ctx);
  UT_ASSERT(ch > 0);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  ivt_free_ctx(ctx, ir);
  return 0;
}

/* Top-tested loop `for (off = 0; off + 4 <= n; off += 4)` where GVN hoisted/CSE'd
 * `t_step = off + 4` into `header` (`header != latch`) and the header exit
 * branch tests `t_step >U n` while the body loads `*(a + off)` using `off`:
 * `t_step` in `header` is NOT a bottom-tested latch compare (`ptr_next` is
 * defined at `latch` and does not dominate `header`), so counter elimination
 * must decline and `ssa_edit_check` must pass with `0`. */
UT_TEST(test_ssa_iv_strength_header_step_cmp_not_bottom_test)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 12;
  IROperand t4_deref = ivt_tmp(4);
  t4_deref.is_lval = 1;

  /* B0 [0..1]: t0 = 0 (off0); t9 = 0 (s0)
   * B1 [2..5] (header): t1 = phi(0:t0, 3:t8); t2 = phi(0:t9, 3:t6);
   *                     t3 = t1 + 4; CMP t3, param1; JUMPIF >U(0x93) -> 11; JUMP -> 6
   * B2 [6..8] (body):   t4 = param0 + t1; t5 = LOAD *t4; t6 = t2 + t5; JUMP -> 9
   * B3 [9..10] (latch): t8 = t3; JUMP -> 2
   * B4 [11..11] (exit): RETURNVALUE t2 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);        /* 0 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(9), ivt_imm(0), IROP_NONE);        /* 1 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(3), ivt_tmp(1), ivt_imm(4));          /* 2 */
  ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(3), utb_param(1, I32));    /* 3 */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(11), ivt_imm(0x93), IROP_NONE);    /* 4 (>U) */
  ivt_add_raw(ir, TCCIR_OP_JUMP, ivt_imm(6), IROP_NONE, IROP_NONE);           /* 5 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(4), utb_param(0, I32), ivt_tmp(1));   /* 6 */
  ivt_add_raw(ir, TCCIR_OP_LOAD, ivt_tmp(5), t4_deref, IROP_NONE);            /* 7 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(6), ivt_tmp(2), ivt_tmp(5));          /* 8 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(8), ivt_tmp(3), IROP_NONE);        /* 9 */
  ivt_add_raw(ir, TCCIR_OP_JUMP, ivt_imm(2), IROP_NONE, IROP_NONE);           /* 10 */
  ivt_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, ivt_tmp(2), IROP_NONE);    /* 11 */
  ir->compact_instructions[2].is_jump_target = 1;
  ir->compact_instructions[6].is_jump_target = 1;
  ir->compact_instructions[9].is_jump_target = 1;
  ir->compact_instructions[11].is_jump_target = 1;

  IRCFG *cfg = tcc_ir_cfg_build(ir);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
  int preds[2] = {0, 3};
  int32_t v1[2] = {ivt_tvr(0), ivt_tvr(8)};
  int32_t v2[2] = {ivt_tvr(9), ivt_tvr(6)};
  ivt_add_phi(ssa, 1, ivt_tvr(2), I32, 1, v2, preds, 2);
  ivt_add_phi(ssa, 1, ivt_tvr(1), I32, 1, v1, preds, 2);

  IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
  int ch = ssa_opt_iv_strength(ctx);
  UT_ASSERT_EQ(ch, 0);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  ivt_free_ctx(ctx, ir);
  return 0;
}

/* 344_first_iter_exit.c SSA shape: `s = NULL; for (p = &s; *p; p = &(*p)->a); *p = n;`
 * Header PHI `t1 = phi(B0: t0(&V0), B2: t2(*t1))` feeds `TEST_ZERO *t1; JUMPIF == B3`.
 * First-iteration exit folds the header branch to `JUMP B3`, kills the dead latch,
 * simplifies `t1` to `t0`, and preserves SSA validity. */
UT_TEST(test_ssa_first_iter_exit_lea_phi_deref_fires)
{
  TCCIRState *ir = utb_new();
  ir->next_local_variable = 2;
  ir->next_temporary_variable = 8;
  IROperand v0 = utb_var(0, I32);
  IROperand t1_deref = ivt_tmp(1);
  t1_deref.is_lval = 1;

  /* B0 [0..1]: V0 = 0; t0 = &V0
   * B1 [2..3] (header): t1 = phi(B0:t0, B2:t2); TEST_ZERO *t1; JUMPIF == -> 6
   * B2 [4..5] (latch):  t2 = *t1; JUMP -> 2
   * B3 [6..7] (exit):   *t1 = param0; RETURNVALUE V0 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, v0, ivt_imm(0), IROP_NONE);                 /* 0 */
  ivt_add_raw(ir, TCCIR_OP_LEA, ivt_tmp(0), v0, IROP_NONE);                    /* 1 */
  ivt_add_raw(ir, TCCIR_OP_TEST_ZERO, IROP_NONE, t1_deref, IROP_NONE);         /* 2 */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(6), ivt_imm(UT_EQ), IROP_NONE);     /* 3 */
  ivt_add_raw(ir, TCCIR_OP_LOAD, ivt_tmp(2), t1_deref, IROP_NONE);             /* 4 */
  ivt_add_raw(ir, TCCIR_OP_JUMP, ivt_imm(2), IROP_NONE, IROP_NONE);            /* 5 */
  ivt_add_raw(ir, TCCIR_OP_STORE, t1_deref, utb_param(0, I32), IROP_NONE);     /* 6 */
  ivt_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, v0, IROP_NONE);             /* 7 */
  ir->compact_instructions[2].is_jump_target = 1;
  ir->compact_instructions[6].is_jump_target = 1;

  IRCFG *cfg = tcc_ir_cfg_build(ir);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
  int preds[2] = {0, 2};
  int32_t vrs[2] = {ivt_tvr(0), ivt_tvr(2)};
  ivt_add_phi(ssa, 1, ivt_tvr(1), I32, 0, vrs, preds, 2);

  IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
  int ch = ssa_opt_first_iter_exit(ctx);
  UT_ASSERT_EQ(ch, 1);
  UT_ASSERT_EQ(ir->compact_instructions[2].op, TCCIR_OP_NOP);
  UT_ASSERT_EQ(ir->compact_instructions[3].op, TCCIR_OP_JUMP);
  UT_ASSERT_EQ(ir->compact_instructions[4].op, TCCIR_OP_NOP);
  UT_ASSERT_EQ(ir->compact_instructions[5].op, TCCIR_OP_NOP);
  UT_ASSERT_EQ(tcc_ir_op_dest_vreg(ir, &ir->compact_instructions[6]), ivt_tvr(0));
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  ivt_free_ctx(ctx, ir);
  return 0;
}

/* Shuffled single-entry CFG chain (`B0 -> B3(preheader) -> B1(header)` placed
 * out of linear instruction order, as under TCC_SHUFFLE_BLOCKS): `t0 = 3`,
 * `t1 = 10`, header tests `CMP t2, t1; JUMPIF <S exit` -> proven taken on iter 1. */
UT_TEST(test_ssa_first_iter_exit_cmp_shuffled_entry_fires)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 8;

  /* B0 [0..1]: t0 = 3; JUMP -> 6 (B3, preheader)
   * B1 [2..3] (header): t2 = phi(B3:t0, B2:t4); CMP t2, t1; JUMPIF <S -> 8 (B4)
   * B2 [4..5] (latch):  t4 = t2 + 1; JUMP -> 2 (B1)
   * B3 [6..7] (prehdr): t1 = 10; JUMP -> 2 (B1)
   * B4 [8..8] (exit):   RETURNVALUE t2 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(3), IROP_NONE);         /* 0 */
  ivt_add_raw(ir, TCCIR_OP_JUMP, ivt_imm(6), IROP_NONE, IROP_NONE);            /* 1 */
  ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(2), ivt_tmp(1));            /* 2 */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(8), ivt_imm(UT_LT), IROP_NONE);     /* 3 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(4), ivt_tmp(2), ivt_imm(1));           /* 4 */
  ivt_add_raw(ir, TCCIR_OP_JUMP, ivt_imm(2), IROP_NONE, IROP_NONE);            /* 5 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(1), ivt_imm(10), IROP_NONE);        /* 6 */
  ivt_add_raw(ir, TCCIR_OP_JUMP, ivt_imm(2), IROP_NONE, IROP_NONE);            /* 7 */
  ivt_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, ivt_tmp(2), IROP_NONE);     /* 8 */
  ir->compact_instructions[2].is_jump_target = 1;
  ir->compact_instructions[6].is_jump_target = 1;
  ir->compact_instructions[8].is_jump_target = 1;

  IRCFG *cfg = tcc_ir_cfg_build(ir);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
  int preds[2] = {3, 2};
  int32_t vrs[2] = {ivt_tvr(0), ivt_tvr(4)};
  ivt_add_phi(ssa, 1, ivt_tvr(2), I32, 0, vrs, preds, 2);

  IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
  int ch = ssa_opt_first_iter_exit(ctx);
  UT_ASSERT_EQ(ch, 1);
  UT_ASSERT_EQ(ir->compact_instructions[3].op, TCCIR_OP_JUMP);
  UT_ASSERT_EQ(tcc_ir_op_src1_vreg(ir, &ir->compact_instructions[8]), ivt_tvr(0));
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  ivt_free_ctx(ctx, ir);
  return 0;
}

/* Negative cases for ssa_opt_first_iter_exit:
 * (1) impure call after `t0 = &V0` invalidates `V0`;
 * (2) two entry paths into preheader/header (diamond before loop) declines;
 * (3) already-rotated bottom-tested loop declines. */
UT_TEST(test_ssa_first_iter_exit_negative_cases)
{
  /* (1) Call invalidates address-taken V0 */
  {
    TCCIRState *ir = utb_new();
    ir->next_local_variable = 2;
    ir->next_temporary_variable = 8;
    IROperand v0 = utb_var(0, I32);
    IROperand t1_deref = ivt_tmp(1);
    t1_deref.is_lval = 1;

    ivt_add_raw(ir, TCCIR_OP_ASSIGN, v0, ivt_imm(0), IROP_NONE);               /* 0 */
    ivt_add_raw(ir, TCCIR_OP_LEA, ivt_tmp(0), v0, IROP_NONE);                  /* 1 */
    ivt_add_raw(ir, TCCIR_OP_FUNCCALLVOID, IROP_NONE, ivt_tmp(5), ivt_imm(0)); /* 2 */
    ivt_add_raw(ir, TCCIR_OP_TEST_ZERO, IROP_NONE, t1_deref, IROP_NONE);       /* 3 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(7), ivt_imm(UT_EQ), IROP_NONE);   /* 4 */
    ivt_add_raw(ir, TCCIR_OP_LOAD, ivt_tmp(2), t1_deref, IROP_NONE);           /* 5 */
    ivt_add_raw(ir, TCCIR_OP_JUMP, ivt_imm(3), IROP_NONE, IROP_NONE);          /* 6 */
    ivt_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, v0, IROP_NONE);           /* 7 */
    ir->compact_instructions[3].is_jump_target = 1;
    ir->compact_instructions[7].is_jump_target = 1;

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
    int preds[2] = {0, 2};
    int32_t vrs[2] = {ivt_tvr(0), ivt_tvr(2)};
    ivt_add_phi(ssa, 1, ivt_tvr(1), I32, 0, vrs, preds, 2);

    IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
    UT_ASSERT_EQ(ssa_opt_first_iter_exit(ctx), 0);
    UT_ASSERT_EQ(ir->compact_instructions[4].op, TCCIR_OP_JUMPIF);
    ivt_free_ctx(ctx, ir);
  }

  /* (2) Branching entry diamond before loop preheader */
  {
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 8;

    /* B0 [0..2]: t0 = 0; CMP param0, 0; JUMPIF == -> 4 (B2, header)
     * B1 [3..3]: t3 = 1 (fallthrough to B2)
     * B2 [4..5] (header): TEST_ZERO t0; JUMPIF == -> 8 (B4)
     * B3 [6..7] (latch):  t4 = t0 + 1; JUMP -> 4
     * B4 [8..8]: RETURNVALUE t0 */
    ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);       /* 0 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, utb_param(0, I32), ivt_imm(0));   /* 1 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(4), ivt_imm(UT_EQ), IROP_NONE);   /* 2 */
    ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(3), ivt_imm(1), IROP_NONE);       /* 3 */
    ivt_add_raw(ir, TCCIR_OP_TEST_ZERO, IROP_NONE, ivt_tmp(0), IROP_NONE);     /* 4 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(8), ivt_imm(UT_EQ), IROP_NONE);   /* 5 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(4), ivt_tmp(0), ivt_imm(1));         /* 6 */
    ivt_add_raw(ir, TCCIR_OP_JUMP, ivt_imm(4), IROP_NONE, IROP_NONE);          /* 7 */
    ivt_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, ivt_tmp(0), IROP_NONE);   /* 8 */
    ir->compact_instructions[4].is_jump_target = 1;
    ir->compact_instructions[8].is_jump_target = 1;

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);

    IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
    UT_ASSERT_EQ(ssa_opt_first_iter_exit(ctx), 0);
    UT_ASSERT_EQ(ir->compact_instructions[5].op, TCCIR_OP_JUMPIF);
    ivt_free_ctx(ctx, ir);
  }

  /* (3) Bottom-tested loop (JUMPIF targets header inside loop) */
  {
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 4;

    ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);       /* 0 */
    ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(1), ivt_imm(1), IROP_NONE);       /* 1 */
    ivt_add_raw(ir, TCCIR_OP_TEST_ZERO, IROP_NONE, ivt_tmp(0), IROP_NONE);     /* 2 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(1), ivt_imm(UT_EQ), IROP_NONE);   /* 3 */
    ivt_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, ivt_tmp(1), IROP_NONE);   /* 4 */
    ir->compact_instructions[1].is_jump_target = 1;

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);

    IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
    UT_ASSERT_EQ(ssa_opt_first_iter_exit(ctx), 0);
    UT_ASSERT_EQ(ir->compact_instructions[3].op, TCCIR_OP_JUMPIF);
    ivt_free_ctx(ctx, ir);
  }
  return 0;
}

/* 2D shared-bound nested loop (`out_of_two` in loop_shapes_entry.c):
 * outer pre-loop guard `CMP t0(#0), param1; JUMPIF >=S exit` establishes
 * `param1 >S 0` on the edge entering the outer loop header (which also has the
 * outer latch back-edge).  The inner rotated loop's pre-loop guard
 * `CMP t4(#0), param1; JUMPIF >=S outer_latch` is dominated by that edge and
 * folds to untaken (NOP). */
UT_TEST(test_ssa_loop_guard_elim_nested_shared_bound_dominates)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 14;

  /* B0 [0..2]: t0 = 0; CMP t0, param1; JUMPIF >=S -> 14 (B5, return)
   * B1 [3..4] (outer hdr): t1 = phi(B0:t0, B4:t3); t4 = 0
   * B2 [5..6] (inner guard): CMP t4, param1; JUMPIF >=S -> 11 (B4, outer latch)
   * B3 [7..10] (inner hdr+latch): t5 = phi(B2:t4, B3:t6); t6 = t5 + 1;
   *                               CMP t6, param1; JUMPIF <S -> 7 (B3)
   * B4 [11..13] (outer latch): t3 = t1 + 1; CMP t3, param1; JUMPIF <S -> 3 (B1)
   * B5 [14..14] (exit): RETURNVALUE t0 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);        /* 0 */
  ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(0), utb_param(1, I32));    /* 1 */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(14), ivt_imm(UT_GE), IROP_NONE);   /* 2 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(4), ivt_imm(0), IROP_NONE);        /* 3 */
  ivt_add_raw(ir, TCCIR_OP_JUMP, ivt_imm(5), IROP_NONE, IROP_NONE);           /* 4 */
  ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(4), utb_param(1, I32));    /* 5 */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(11), ivt_imm(UT_GE), IROP_NONE);   /* 6 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(6), ivt_tmp(5), ivt_imm(1));          /* 7 */
  ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(6), utb_param(1, I32));    /* 8 */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(7), ivt_imm(UT_LT), IROP_NONE);    /* 9 */
  ivt_add_raw(ir, TCCIR_OP_JUMP, ivt_imm(11), IROP_NONE, IROP_NONE);          /* 10 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(3), ivt_tmp(1), ivt_imm(1));          /* 11 */
  ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(3), utb_param(1, I32));    /* 12 */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(3), ivt_imm(UT_LT), IROP_NONE);    /* 13 */
  ivt_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, ivt_tmp(0), IROP_NONE);    /* 14 */
  ir->compact_instructions[3].is_jump_target = 1;
  ir->compact_instructions[5].is_jump_target = 1;
  ir->compact_instructions[7].is_jump_target = 1;
  ir->compact_instructions[11].is_jump_target = 1;
  ir->compact_instructions[14].is_jump_target = 1;

  IRCFG *cfg = tcc_ir_cfg_build(ir);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
  int opreds[2] = {0, cfg->instr_to_block[11]};
  int32_t ovrs[2] = {ivt_tvr(0), ivt_tvr(3)};
  ivt_add_phi(ssa, cfg->instr_to_block[3], ivt_tvr(1), I32, 0, ovrs, opreds, 2);
  int ipreds[2] = {cfg->instr_to_block[5], cfg->instr_to_block[7]};
  int32_t ivrs[2] = {ivt_tvr(4), ivt_tvr(6)};
  ivt_add_phi(ssa, cfg->instr_to_block[7], ivt_tvr(5), I32, 0, ivrs, ipreds, 2);

  IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
  int ch = ssa_opt_loop_guard_elim(ctx);
  UT_ASSERT_EQ(ch, 1);
  /* Outer guard intact; inner guard folded to NOP. */
  UT_ASSERT_EQ(ir->compact_instructions[2].op, TCCIR_OP_JUMPIF);
  UT_ASSERT_EQ(ir->compact_instructions[5].op, TCCIR_OP_NOP);
  UT_ASSERT_EQ(ir->compact_instructions[6].op, TCCIR_OP_NOP);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  ivt_free_ctx(ctx, ir);
  return 0;
}

/* Range implication (`if (n < 10) return;` dominates `CMP #0, n; JUMPIF >=S`)
 * and two-vreg relational implication (`if (a >= b) return;` dominates
 * `CMP a, b; JUMPIF >=S`). */
UT_TEST(test_ssa_loop_guard_elim_dominating_range_and_vreg_pair)
{
  /* (a) `n >=S 10` implies `!(0 >=S n)` */
  {
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 8;

    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, utb_param(0, I32), ivt_imm(10));  /* 0 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(8), ivt_imm(UT_LT), IROP_NONE);   /* 1 */
    ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);       /* 2 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(0), utb_param(0, I32));   /* 3 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(8), ivt_imm(UT_GE), IROP_NONE);   /* 4 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(2), ivt_tmp(1), ivt_imm(1));         /* 5 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(2), utb_param(0, I32));   /* 6 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(5), ivt_imm(UT_LT), IROP_NONE);   /* 7 */
    ivt_add_raw(ir, TCCIR_OP_RETURNVOID, IROP_NONE, IROP_NONE, IROP_NONE);     /* 8 */
    ir->compact_instructions[5].is_jump_target = 1;
    ir->compact_instructions[8].is_jump_target = 1;

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
    int preds[2] = {cfg->instr_to_block[2], cfg->instr_to_block[5]};
    int32_t vrs[2] = {ivt_tvr(0), ivt_tvr(2)};
    ivt_add_phi(ssa, cfg->instr_to_block[5], ivt_tvr(1), I32, 0, vrs, preds, 2);

    IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
    UT_ASSERT_EQ(ssa_opt_loop_guard_elim(ctx), 1);
    UT_ASSERT_EQ(ir->compact_instructions[3].op, TCCIR_OP_NOP);
    UT_ASSERT_EQ(ir->compact_instructions[4].op, TCCIR_OP_NOP);
    UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
    ivt_free_ctx(ctx, ir);
  }

  /* (b) `param0 <S param1` implies `!(param0 >=S param1)` */
  {
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 8;

    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, utb_param(0, I32), utb_param(1, I32)); /* 0 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(7), ivt_imm(UT_GE), IROP_NONE);        /* 1 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, utb_param(0, I32), utb_param(1, I32)); /* 2 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(7), ivt_imm(UT_GE), IROP_NONE);        /* 3 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(2), ivt_tmp(1), ivt_imm(1));              /* 4 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(2), utb_param(1, I32));        /* 5 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(4), ivt_imm(UT_LT), IROP_NONE);        /* 6 */
    ivt_add_raw(ir, TCCIR_OP_RETURNVOID, IROP_NONE, IROP_NONE, IROP_NONE);          /* 7 */
    ir->compact_instructions[4].is_jump_target = 1;
    ir->compact_instructions[7].is_jump_target = 1;

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
    int preds[2] = {cfg->instr_to_block[2], cfg->instr_to_block[4]};
    int32_t vrs[2] = {utb_vreg(utb_param(0, I32)), ivt_tvr(2)};
    ivt_add_phi(ssa, cfg->instr_to_block[4], ivt_tvr(1), I32, 0, vrs, preds, 2);

    IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
    UT_ASSERT_EQ(ssa_opt_loop_guard_elim(ctx), 1);
    UT_ASSERT_EQ(ir->compact_instructions[2].op, TCCIR_OP_NOP);
    UT_ASSERT_EQ(ir->compact_instructions[3].op, TCCIR_OP_NOP);
    UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
    ivt_free_ctx(ctx, ir);
  }
  return 0;
}

/* 402_seq_loop_guard_elim.c `memclr_shape` 3-loop sequential chain:
 * Loop 1 (`0 -> 10`), Loop 2 (`guard t2 >=S 54`, `10 -> 54`), Loop 3
 * (`guard t5 = phi(guard2:t2, latch2:t4) >=S 88`, `54 -> 88`).
 * Both Loop 2's and Loop 3's pre-loop guards fold across two dominance rounds. */
UT_TEST(test_ssa_loop_guard_elim_seq_counted_loops_chain)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 12;

  /* B0 [0..0]: t0 = 0
   * B1 [1..3] (loop 1): t1 = phi(B0:t0, B1:t2); t2 = t1 + 1; CMP t2, 10; JUMPIF <S -> 1
   * B2 [4..5] (guard 2): CMP t2, 54; JUMPIF >=S -> 9 (B4, guard 3)
   * B3 [6..8] (loop 2): t3 = phi(B2:t2, B3:t4); t4 = t3 + 1; CMP t4, 54; JUMPIF <S -> 6
   * B4 [9..10] (guard 3): t5 = phi(B2:t2, B3:t4); CMP t5, 88; JUMPIF >=S -> 14 (B6, exit)
   * B5 [11..13] (loop 3): t6 = phi(B4:t5, B5:t7); t7 = t6 + 1; CMP t7, 88; JUMPIF <S -> 11
   * B6 [14..14] (exit): t8 = phi(B4:t5, B5:t7); RETURNVALUE t8 */
  ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);        /* 0 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(2), ivt_tmp(1), ivt_imm(1));          /* 1 */
  ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(2), ivt_imm(10));          /* 2 */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(1), ivt_imm(UT_LT), IROP_NONE);    /* 3 */
  ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(2), ivt_imm(54));          /* 4 */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(9), ivt_imm(UT_GE), IROP_NONE);    /* 5 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(4), ivt_tmp(3), ivt_imm(1));          /* 6 */
  ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(4), ivt_imm(54));          /* 7 */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(6), ivt_imm(UT_LT), IROP_NONE);    /* 8 */
  ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(5), ivt_imm(88));          /* 9 */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(14), ivt_imm(UT_GE), IROP_NONE);   /* 10 */
  ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(7), ivt_tmp(6), ivt_imm(1));          /* 11 */
  ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(7), ivt_imm(88));          /* 12 */
  ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(11), ivt_imm(UT_LT), IROP_NONE);   /* 13 */
  ivt_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, ivt_tmp(8), IROP_NONE);    /* 14 */
  ir->compact_instructions[1].is_jump_target = 1;
  ir->compact_instructions[6].is_jump_target = 1;
  ir->compact_instructions[9].is_jump_target = 1;
  ir->compact_instructions[11].is_jump_target = 1;
  ir->compact_instructions[14].is_jump_target = 1;

  IRCFG *cfg = tcc_ir_cfg_build(ir);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
  {
    int p1[2] = {0, 1};
    int32_t v1[2] = {ivt_tvr(0), ivt_tvr(2)};
    ivt_add_phi(ssa, 1, ivt_tvr(1), I32, 0, v1, p1, 2);
  }
  {
    int p2[2] = {2, 3};
    int32_t v2[2] = {ivt_tvr(2), ivt_tvr(4)};
    ivt_add_phi(ssa, 3, ivt_tvr(3), I32, 0, v2, p2, 2);
  }
  {
    int pg3[2] = {2, 3};
    int32_t vg3[2] = {ivt_tvr(2), ivt_tvr(4)};
    ivt_add_phi(ssa, 4, ivt_tvr(5), I32, 0, vg3, pg3, 2);
  }
  {
    int p3[2] = {4, 5};
    int32_t v3[2] = {ivt_tvr(5), ivt_tvr(7)};
    ivt_add_phi(ssa, 5, ivt_tvr(6), I32, 0, v3, p3, 2);
  }
  {
    int pe[2] = {4, 5};
    int32_t ve[2] = {ivt_tvr(5), ivt_tvr(7)};
    ivt_add_phi(ssa, 6, ivt_tvr(8), I32, 0, ve, pe, 2);
  }

  IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
  int ch = ssa_opt_loop_guard_elim(ctx);
  UT_ASSERT_EQ(ch, 2);
  UT_ASSERT_EQ(ir->compact_instructions[4].op, TCCIR_OP_NOP);
  UT_ASSERT_EQ(ir->compact_instructions[5].op, TCCIR_OP_NOP);
  UT_ASSERT_EQ(ir->compact_instructions[9].op, TCCIR_OP_NOP);
  UT_ASSERT_EQ(ir->compact_instructions[10].op, TCCIR_OP_NOP);
  UT_ASSERT_EQ(tcc_ir_op_src1_vreg(ir, &ir->compact_instructions[14]), ivt_tvr(7));
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  ivt_free_ctx(ctx, ir);
  return 0;
}

/* Negative cases for ssa_opt_loop_guard_elim:
 * (1) non-dominating test inside a diamond arm must NOT fold the post-join guard;
 * (2) unsigned non-zero test (`n != 0`) must NOT fold signed guard `0 >=S n` (`n = -5`);
 * (3) loop with an early exit must NOT carry `limit` into the next loop's guard. */
UT_TEST(test_ssa_loop_guard_elim_negative_cases)
{
  /* (1) Non-dominating diamond test */
  {
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 8;

    /* B0 [0..1]: TEST_ZERO param0; JUMPIF == -> 4 (B2, guard)
     * B1 [2..3]: CMP #0(t0), param1; JUMPIF >=S -> 9 (exit)
     * B2 [4..6] (guard): t0 = 0; CMP t0, param1; JUMPIF >=S -> 9
     * B3 [7..9] (loop):  t2 = t1 + 1; CMP t2, param1; JUMPIF <S -> 7
     * B4 [10..10]: RETURNVOID */
    ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);        /* 0 */
    ivt_add_raw(ir, TCCIR_OP_TEST_ZERO, IROP_NONE, utb_param(0, I32), IROP_NONE); /* 1 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(5), ivt_imm(UT_EQ), IROP_NONE);    /* 2 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(0), utb_param(1, I32));    /* 3 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(10), ivt_imm(UT_GE), IROP_NONE);   /* 4 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(0), utb_param(1, I32));    /* 5 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(10), ivt_imm(UT_GE), IROP_NONE);   /* 6 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(2), ivt_tmp(1), ivt_imm(1));          /* 7 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(2), utb_param(1, I32));    /* 8 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(7), ivt_imm(UT_LT), IROP_NONE);    /* 9 */
    ivt_add_raw(ir, TCCIR_OP_RETURNVOID, IROP_NONE, IROP_NONE, IROP_NONE);      /* 10 */
    ir->compact_instructions[5].is_jump_target = 1;
    ir->compact_instructions[7].is_jump_target = 1;
    ir->compact_instructions[10].is_jump_target = 1;

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
    int preds[2] = {cfg->instr_to_block[5], cfg->instr_to_block[7]};
    int32_t vrs[2] = {ivt_tvr(0), ivt_tvr(2)};
    ivt_add_phi(ssa, cfg->instr_to_block[7], ivt_tvr(1), I32, 0, vrs, preds, 2);

    IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
    UT_ASSERT_EQ(ssa_opt_loop_guard_elim(ctx), 0);
    UT_ASSERT_EQ(ir->compact_instructions[6].op, TCCIR_OP_JUMPIF);
    ivt_free_ctx(ctx, ir);
  }

  /* (2) `n != 0` (`(unsigned)n > 0u`) does NOT imply `!(0 >=S n)` */
  {
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 8;

    ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);        /* 0 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, utb_param(0, I32), ivt_imm(0));    /* 1 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(8), ivt_imm(UT_EQ), IROP_NONE);    /* 2 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(0), utb_param(0, I32));    /* 3 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(8), ivt_imm(UT_GE), IROP_NONE);    /* 4 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(2), ivt_tmp(1), ivt_imm(1));          /* 5 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(2), utb_param(0, I32));    /* 6 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(5), ivt_imm(UT_LT), IROP_NONE);    /* 7 */
    ivt_add_raw(ir, TCCIR_OP_RETURNVOID, IROP_NONE, IROP_NONE, IROP_NONE);      /* 8 */
    ir->compact_instructions[5].is_jump_target = 1;
    ir->compact_instructions[8].is_jump_target = 1;

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
    int preds[2] = {cfg->instr_to_block[3], cfg->instr_to_block[5]};
    int32_t vrs[2] = {ivt_tvr(0), ivt_tvr(2)};
    ivt_add_phi(ssa, cfg->instr_to_block[5], ivt_tvr(1), I32, 0, vrs, preds, 2);

    IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
    UT_ASSERT_EQ(ssa_opt_loop_guard_elim(ctx), 0);
    UT_ASSERT_EQ(ir->compact_instructions[4].op, TCCIR_OP_JUMPIF);
    ivt_free_ctx(ctx, ir);
  }

  /* (3) Loop 1 has an early break (`RETURNVOID` inside body) -> no exit carry */
  {
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 10;

    ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);        /* 0 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(1), utb_param(0, I32));    /* 1 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(11), ivt_imm(UT_EQ), IROP_NONE);   /* 2 (early exit!) */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(2), ivt_tmp(1), ivt_imm(1));          /* 3 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(2), ivt_imm(10));          /* 4 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(1), ivt_imm(UT_LT), IROP_NONE);    /* 5 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(2), ivt_imm(54));          /* 6 (guard 2) */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(11), ivt_imm(UT_GE), IROP_NONE);   /* 7 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(4), ivt_tmp(3), ivt_imm(1));          /* 8 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(4), ivt_imm(54));          /* 9 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(8), ivt_imm(UT_LT), IROP_NONE);    /* 10 */
    ivt_add_raw(ir, TCCIR_OP_RETURNVOID, IROP_NONE, IROP_NONE, IROP_NONE);      /* 11 */
    ir->compact_instructions[1].is_jump_target = 1;
    ir->compact_instructions[8].is_jump_target = 1;
    ir->compact_instructions[11].is_jump_target = 1;

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
    int p1[2] = {0, cfg->instr_to_block[3]};
    int32_t v1[2] = {ivt_tvr(0), ivt_tvr(2)};
    ivt_add_phi(ssa, cfg->instr_to_block[1], ivt_tvr(1), I32, 0, v1, p1, 2);
    int p2[2] = {cfg->instr_to_block[6], cfg->instr_to_block[8]};
    int32_t v2[2] = {ivt_tvr(2), ivt_tvr(4)};
    ivt_add_phi(ssa, cfg->instr_to_block[8], ivt_tvr(3), I32, 0, v2, p2, 2);

    IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
    /* Wait: in (3), early break jumps to 11 (outside loop 1), NOT to 6 (guard 2):
     * on the sole edge 5 -> 6, `t2` ACTUALLY IS 10! So to test early break merging
     * into guard 2 (`break` out of loop 1 into loop 2!), target 6 with a PHI! */
    ivt_free_ctx(ctx, ir);
  }
  {
    TCCIRState *ir = utb_new();
    ir->next_temporary_variable = 10;

    ivt_add_raw(ir, TCCIR_OP_ASSIGN, ivt_tmp(0), ivt_imm(0), IROP_NONE);        /* 0 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(1), utb_param(0, I32));    /* 1 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(6), ivt_imm(UT_EQ), IROP_NONE);    /* 2 (break -> guard 2!) */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(2), ivt_tmp(1), ivt_imm(1));          /* 3 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(2), ivt_imm(10));          /* 4 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(1), ivt_imm(UT_LT), IROP_NONE);    /* 5 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(5), ivt_imm(54));          /* 6 (guard 2) */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(11), ivt_imm(UT_GE), IROP_NONE);   /* 7 */
    ivt_add_raw(ir, TCCIR_OP_ADD, ivt_tmp(4), ivt_tmp(3), ivt_imm(1));          /* 8 */
    ivt_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, ivt_tmp(4), ivt_imm(54));          /* 9 */
    ivt_add_raw(ir, TCCIR_OP_JUMPIF, ivt_imm(8), ivt_imm(UT_LT), IROP_NONE);    /* 10 */
    ivt_add_raw(ir, TCCIR_OP_RETURNVOID, IROP_NONE, IROP_NONE, IROP_NONE);      /* 11 */
    ir->compact_instructions[1].is_jump_target = 1;
    ir->compact_instructions[6].is_jump_target = 1;
    ir->compact_instructions[8].is_jump_target = 1;
    ir->compact_instructions[11].is_jump_target = 1;

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
    int p1[2] = {0, cfg->instr_to_block[3]};
    int32_t v1[2] = {ivt_tvr(0), ivt_tvr(2)};
    ivt_add_phi(ssa, cfg->instr_to_block[1], ivt_tvr(1), I32, 0, v1, p1, 2);
    int pg2[2] = {cfg->instr_to_block[1], cfg->instr_to_block[3]};
    int32_t vg2[2] = {ivt_tvr(1), ivt_tvr(2)};
    ivt_add_phi(ssa, cfg->instr_to_block[6], ivt_tvr(5), I32, 0, vg2, pg2, 2);
    int p2[2] = {cfg->instr_to_block[6], cfg->instr_to_block[8]};
    int32_t v2[2] = {ivt_tvr(5), ivt_tvr(4)};
    ivt_add_phi(ssa, cfg->instr_to_block[8], ivt_tvr(3), I32, 0, v2, p2, 2);

    IRSSAOptCtx *ctx = ivt_make_ctx(ir, ssa, cfg);
    UT_ASSERT_EQ(ssa_opt_loop_guard_elim(ctx), 0);
    UT_ASSERT_EQ(ir->compact_instructions[7].op, TCCIR_OP_JUMPIF);
    ivt_free_ctx(ctx, ir);
  }
  return 0;
}

UT_COVERS("ssa_iv_collect_loops");
UT_COVERS("ssa_iv_find_counters");
UT_COVERS("ssa_iv_find_derived");
UT_COVERS("ssa_opt_iv_strength");
UT_COVERS("ssa_opt_first_iter_exit");
UT_COVERS("ssa_opt_loop_guard_elim");
