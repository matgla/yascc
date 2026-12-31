/*
 *  test_ssa_opt_rotate.c - unit tests for SSA loop rotation (rotate.c)
 */

#include "ssa_build.h"
#include "source/opt/ssa/include/ssa_opt.h"
#include "ut.h"

#define USING_GLOBALS
#include "tcc.h"

#define I32 IROP_BTYPE_INT32
#define UT_LT 0x9c
#define UT_GE 0x9d

static IROperand rot_imm(int v)
{
  return irop_make_imm32(-1, v, I32);
}

static IROperand rot_tmp(int pos)
{
  return utb_temp(pos, I32);
}

static int32_t rot_tvr(int pos)
{
  return utb_vreg(rot_tmp(pos));
}

static void rot_add_raw(TCCIRState *ir, TccIrOp op, IROperand d, IROperand s1, IROperand s2)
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

static IRPhiNode *rot_add_phi(IRSSAState *ssa, int blk, int32_t dest,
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

static IRSSAOptCtx *rot_make_ctx(TCCIRState *ir, IRSSAState *ssa, IRCFG *cfg)
{
  tcc_ir_cfg_compute_dominators(cfg);
  tcc_ir_cfg_compute_dom_frontiers(cfg);
  IRSSAOptCtx *ctx = tcc_mallocz(sizeof(IRSSAOptCtx));
  tcc_ir_ssa_opt_init(ctx, ir, ssa, cfg);
  return ctx;
}

static void rot_free_ctx(IRSSAOptCtx *ctx, TCCIRState *ir)
{
  tcc_ir_ssa_opt_free(ctx);
  if (ctx->ssa)
    tcc_ir_ssa_free(ctx->ssa);
  if (ctx->cfg)
    tcc_ir_cfg_free(ctx->cfg);
  tcc_free(ctx);
  utb_free(ir);
}

/* Rotate a simple counting loop whose accumulator and IV are live after exit,
 * verifying valid SSA form (ssa_edit_check == 0) and bottom-test branch. */
UT_TEST(test_ssa_rotate_basic_and_repair)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 8;

  /* B0 [0..3]: t0 = 0; t1 = 0; t7 = n(param0); NOP
   * B1 [4..5]: i = phi(B0:t0, B2:t5); s = phi(B0:t1, B2:t4); CMP i, t7; JUMPIF >= -> 9
   * B2 [6..8]: t4 = s * 3; t4b = t4 + i; t5 = i + 1; JUMP 4
   * B3 [9..9]: RETURN s */
  rot_add_raw(ir, TCCIR_OP_ASSIGN, rot_tmp(0), rot_imm(0), IROP_NONE);                 /* 0 */
  rot_add_raw(ir, TCCIR_OP_ASSIGN, rot_tmp(1), rot_imm(0), IROP_NONE);                 /* 1 */
  rot_add_raw(ir, TCCIR_OP_ASSIGN, rot_tmp(7), utb_param(0, I32), IROP_NONE);          /* 2 */
  rot_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                      /* 3 */
  rot_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, rot_tmp(2), rot_tmp(7));                    /* 4 (B1) */
  rot_add_raw(ir, TCCIR_OP_JUMPIF, rot_imm(10), rot_imm(UT_GE), IROP_NONE);            /* 5 */
  rot_add_raw(ir, TCCIR_OP_MUL, rot_tmp(4), rot_tmp(3), rot_imm(3));                   /* 6 (B2) */
  rot_add_raw(ir, TCCIR_OP_ADD, rot_tmp(6), rot_tmp(4), rot_tmp(2));                   /* 7 */
  rot_add_raw(ir, TCCIR_OP_ADD, rot_tmp(5), rot_tmp(2), rot_imm(1));                   /* 8 */
  rot_add_raw(ir, TCCIR_OP_JUMP, rot_imm(4), IROP_NONE, IROP_NONE);                    /* 9 */
  rot_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, rot_tmp(3), IROP_NONE);             /* 10 (B3) */
  ir->compact_instructions[4].is_jump_target = 1;
  ir->compact_instructions[10].is_jump_target = 1;

  IRCFG *cfg = tcc_ir_cfg_build(ir);
  UT_ASSERT_EQ(cfg->num_blocks, 4);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);

  int preds[2] = {0, 2};
  int32_t i_vrs[2] = {rot_tvr(0), rot_tvr(5)};
  int32_t s_vrs[2] = {rot_tvr(1), rot_tvr(6)};
  rot_add_phi(ssa, 1, rot_tvr(2), i_vrs, preds, 2);
  rot_add_phi(ssa, 1, rot_tvr(3), s_vrs, preds, 2);

  IRSSAOptCtx *ctx = rot_make_ctx(ir, ssa, cfg);
  UT_ASSERT_EQ(ssa_opt_rotate(ctx), 1);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  /* B1 (old header) is now a single-entry guard with no remaining phis, while
   * B2 (body/latch) and B3 (exit) received repaired phis. */
  UT_ASSERT(ctx->ssa->block_phis[1] == NULL);
  UT_ASSERT(ctx->ssa->block_phis[2] != NULL);
  UT_ASSERT(ctx->ssa->block_phis[3] != NULL);

  rot_free_ctx(ctx, ir);
  return 0;
}

/* Refuse a loop header with two latches. */
UT_TEST(test_ssa_rotate_refuses_two_latches)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 6;

  /* B0 [0..1]: t0 = 0; NOP
   * B1 [2..3]: i = phi(B0:t0, B2:t2, B3:t3); CMP i, 10; JUMPIF >= -> 9
   * B2 [4..6]: t2 = i + 1; CMP t2, 5; JUMPIF < -> 2
   * B3 [7..8]: t3 = t2 + 1; JUMP 2
   * B4 [9..9]: RETURN i */
  rot_add_raw(ir, TCCIR_OP_ASSIGN, rot_tmp(0), rot_imm(0), IROP_NONE);                 /* 0 */
  rot_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                      /* 1 */
  rot_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, rot_tmp(1), rot_imm(10));                   /* 2 (B1) */
  rot_add_raw(ir, TCCIR_OP_JUMPIF, rot_imm(9), rot_imm(UT_GE), IROP_NONE);             /* 3 */
  rot_add_raw(ir, TCCIR_OP_ADD, rot_tmp(2), rot_tmp(1), rot_imm(1));                   /* 4 (B2) */
  rot_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, rot_tmp(2), rot_imm(5));                    /* 5 */
  rot_add_raw(ir, TCCIR_OP_JUMPIF, rot_imm(2), rot_imm(UT_LT), IROP_NONE);             /* 6 */
  rot_add_raw(ir, TCCIR_OP_ADD, rot_tmp(3), rot_tmp(2), rot_imm(1));                   /* 7 (B3) */
  rot_add_raw(ir, TCCIR_OP_JUMP, rot_imm(2), IROP_NONE, IROP_NONE);                    /* 8 */
  rot_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, rot_tmp(1), IROP_NONE);             /* 9 (B4) */
  ir->compact_instructions[2].is_jump_target = 1;
  ir->compact_instructions[9].is_jump_target = 1;

  IRCFG *cfg = tcc_ir_cfg_build(ir);
  UT_ASSERT_EQ(cfg->num_blocks, 5);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);

  int preds[3] = {0, 2, 3};
  int32_t i_vrs[3] = {rot_tvr(0), rot_tvr(2), rot_tvr(3)};
  rot_add_phi(ssa, 1, rot_tvr(1), i_vrs, preds, 3);

  IRSSAOptCtx *ctx = rot_make_ctx(ir, ssa, cfg);
  UT_ASSERT_EQ(ssa_opt_rotate(ctx), 0);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  rot_free_ctx(ctx, ir);
  return 0;
}

/* Rotate a 1-instruction pure-compute loop (`while (x > 1) x >>= 1`) so loops
 * without any memory access take one jump per trip. */
UT_TEST(test_ssa_rotate_single_op_pure_compute_loop)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 4;

  /* B0 [0..1]: t0 = param0; NOP
   * B1 [2..3]: t1 = phi(B0:t0, B2:t2); CMP t1, 1; JUMPIF <= -> 6
   * B2 [4..5]: t2 = t1 >> 1; JUMP 2
   * B3 [6..6]: RETURN t1 */
  rot_add_raw(ir, TCCIR_OP_ASSIGN, rot_tmp(0), utb_param(0, I32), IROP_NONE);          /* 0 */
  rot_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                      /* 1 */
  rot_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, rot_tmp(1), rot_imm(1));                    /* 2 (B1) */
  rot_add_raw(ir, TCCIR_OP_JUMPIF, rot_imm(6), rot_imm(0x9f /* LE */), IROP_NONE);     /* 3 */
  rot_add_raw(ir, TCCIR_OP_SHR, rot_tmp(2), rot_tmp(1), rot_imm(1));                   /* 4 (B2) */
  rot_add_raw(ir, TCCIR_OP_JUMP, rot_imm(2), IROP_NONE, IROP_NONE);                    /* 5 */
  rot_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, rot_tmp(1), IROP_NONE);             /* 6 (B3) */
  ir->compact_instructions[2].is_jump_target = 1;
  ir->compact_instructions[6].is_jump_target = 1;

  IRCFG *cfg = tcc_ir_cfg_build(ir);
  UT_ASSERT_EQ(cfg->num_blocks, 4);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);

  int preds[2] = {0, 2};
  int32_t x_vrs[2] = {rot_tvr(0), rot_tvr(2)};
  rot_add_phi(ssa, 1, rot_tvr(1), x_vrs, preds, 2);

  IRSSAOptCtx *ctx = rot_make_ctx(ir, ssa, cfg);
  UT_ASSERT_EQ(ssa_opt_rotate(ctx), 1);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  rot_free_ctx(ctx, ir);
  return 0;
}

/* A loop whose only memory read is hoisted by ssa:licm (`invariant_load`)
 * rotates on a post-LICM pass into a single bottom-tested branch. */
UT_TEST(test_ssa_rotate_after_licm_hoists_only_load)
{
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 10;

  IROperand ptr_deref = utb_param(0, I32);
  ptr_deref.is_lval = 1;

  /* B0 [0..2]: t0 = 0; t1 = 0; NOP
   * B1 [3..4]: i = phi(B0:t0, B2:t7); r = phi(B0:t1, B2:t6); CMP i, param1; JUMPIF >= -> 10
   * B2 [5..9]: t4 = LOAD *param0; t5 = t4 ^ i; t8 = r * 5; t6 = t8 + t5; t7 = i + 1; JUMP 3
   * B3 [10..10]: RETURN r */
  rot_add_raw(ir, TCCIR_OP_ASSIGN, rot_tmp(0), rot_imm(0), IROP_NONE);                 /* 0 */
  rot_add_raw(ir, TCCIR_OP_ASSIGN, rot_tmp(1), rot_imm(0), IROP_NONE);                 /* 1 */
  rot_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);                      /* 2 */
  rot_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, rot_tmp(2), utb_param(1, I32));             /* 3 (B1) */
  rot_add_raw(ir, TCCIR_OP_JUMPIF, rot_imm(11), rot_imm(UT_GE), IROP_NONE);            /* 4 */
  rot_add_raw(ir, TCCIR_OP_LOAD, rot_tmp(4), ptr_deref, IROP_NONE);                    /* 5 (B2) */
  rot_add_raw(ir, TCCIR_OP_XOR, rot_tmp(5), rot_tmp(4), rot_tmp(2));                   /* 6 */
  rot_add_raw(ir, TCCIR_OP_MUL, rot_tmp(8), rot_tmp(3), rot_imm(5));                   /* 7 */
  rot_add_raw(ir, TCCIR_OP_ADD, rot_tmp(6), rot_tmp(8), rot_tmp(5));                   /* 8 */
  rot_add_raw(ir, TCCIR_OP_ADD, rot_tmp(7), rot_tmp(2), rot_imm(1));                   /* 9 */
  rot_add_raw(ir, TCCIR_OP_JUMP, rot_imm(3), IROP_NONE, IROP_NONE);                    /* 10 */
  rot_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, rot_tmp(3), IROP_NONE);             /* 11 (B3) */
  ir->compact_instructions[3].is_jump_target = 1;
  ir->compact_instructions[11].is_jump_target = 1;

  IRCFG *cfg = tcc_ir_cfg_build(ir);
  UT_ASSERT_EQ(cfg->num_blocks, 4);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);

  int preds[2] = {0, 2};
  int32_t i_vrs[2] = {rot_tvr(0), rot_tvr(7)};
  int32_t r_vrs[2] = {rot_tvr(1), rot_tvr(6)};
  rot_add_phi(ssa, 1, rot_tvr(2), i_vrs, preds, 2);
  rot_add_phi(ssa, 1, rot_tvr(3), r_vrs, preds, 2);

  IRSSAOptCtx *ctx = rot_make_ctx(ir, ssa, cfg);
  UT_ASSERT_EQ(ssa_opt_rotate(ctx), 0);
  UT_ASSERT(ssa_opt_licm(ctx) >= 1);
  UT_ASSERT_EQ(ssa_opt_rotate(ctx), 1);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  rot_free_ctx(ctx, ir);
  return 0;
}

UT_COVERS("ssa_opt_rotate");
