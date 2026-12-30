/*
 *  test_ssa_opt_unroll_late.c - unit tests for SSA ssa:reroll and ssa:loop_unroll_partial
 */

#include "ssa_build.h"
#include "source/opt/ssa/include/ssa_opt.h"
#include "ut.h"

#define USING_GLOBALS
#include "tcc.h"

#define I32 IROP_BTYPE_INT32
#define UT_EQ 0x94
#define UT_NE 0x95
#define UT_LT 0x9c

static IROperand ult_imm(int v)
{
  return irop_make_imm32(-1, v, I32);
}

static IROperand ult_tmp(int pos)
{
  return utb_temp(pos, I32);
}

static int32_t ult_tvr(int pos)
{
  return utb_vreg(ult_tmp(pos));
}

static void ult_add_raw(TCCIRState *ir, TccIrOp op, IROperand d, IROperand s1, IROperand s2)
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

static IRPhiNode *ult_add_phi(IRSSAState *ssa, int blk, int32_t dest, int btype, int is_unsigned,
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

static IRSSAOptCtx *ult_make_ctx(TCCIRState *ir, IRSSAState *ssa, IRCFG *cfg)
{
  tcc_ir_cfg_compute_dominators(cfg);
  tcc_ir_cfg_compute_dom_frontiers(cfg);
  IRSSAOptCtx *ctx = tcc_mallocz(sizeof(IRSSAOptCtx));
  tcc_ir_ssa_opt_init(ctx, ir, ssa, cfg);
  return ctx;
}

static void ult_free_ctx(IRSSAOptCtx *ctx, TCCIRState *ir)
{
  tcc_ir_ssa_opt_free(ctx);
  if (ctx->ssa)
    tcc_ir_ssa_free(ctx->ssa);
  if (ctx->cfg)
    tcc_ir_cfg_free(ctx->cfg);
  tcc_free(ctx);
  utb_free(ir);
}

/* 5 repeats of `t_k = LEA &V0; FUNCPARAMVAL t_k; FUNCCALLVOID callee`
 * (interspersed with NOPs, entered via a branch as in 707_reroll_entry_through_init.c,
 * and jumping to a PHI join block): rerolls into a 1-body counted loop of 5 trips
 * while updating successor PHIs and passing `ssa_edit_check(ctx) == 0`. */
UT_TEST(test_ssa_reroll_call_run_with_nops_and_entry_jump)
{
  TCCIRState *ir = utb_new();
  ir->next_local_variable = 2;
  ir->next_temporary_variable = 16;
  IROperand v0 = utb_var(0, I32);

  /* B0 [0..2]: t10 = 11; CMP param0, 0; JUMPIF == -> B2 (exit)
   * B1 [3..20]: 5x (LEA t_k, &V0; NOP; FUNCPARAMVAL t_k; FUNCCALLVOID param1);
   *             t11 = 22; JUMP -> B2
   * B2 [exit]: t12 = phi(B0:t10, B1:t11); RETURNVALUE t12 */
  ult_add_raw(ir, TCCIR_OP_ASSIGN, ult_tmp(10), ult_imm(11), IROP_NONE);
  ult_add_raw(ir, TCCIR_OP_CMP, IROP_NONE, utb_param(0, I32), ult_imm(0));
  int j0_exit = ir->next_instruction_index;
  ult_add_raw(ir, TCCIR_OP_JUMPIF, ult_imm(0), ult_imm(UT_EQ), IROP_NONE);

  for (int k = 0; k < 5; k++) {
    int cid = ((k + 1) << 16);
    ult_add_raw(ir, TCCIR_OP_LEA, ult_tmp(k), v0, IROP_NONE);
    if (k == 2)
      ult_add_raw(ir, TCCIR_OP_NOP, IROP_NONE, IROP_NONE, IROP_NONE);
    ult_add_raw(ir, TCCIR_OP_FUNCPARAMVAL, IROP_NONE, ult_tmp(k), ult_imm(cid | 0));
    ult_add_raw(ir, TCCIR_OP_FUNCCALLVOID, IROP_NONE, utb_param(1, I32), ult_imm(cid | 1));
  }
  ult_add_raw(ir, TCCIR_OP_ASSIGN, ult_tmp(11), ult_imm(22), IROP_NONE);
  int j1_exit = ir->next_instruction_index;
  ult_add_raw(ir, TCCIR_OP_JUMP, ult_imm(0), IROP_NONE, IROP_NONE);

  int exit_idx = ir->next_instruction_index;
  ult_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, ult_tmp(12), IROP_NONE);
  ir->compact_instructions[exit_idx].is_jump_target = 1;
  tcc_ir_op_set_dest(ir, &ir->compact_instructions[j0_exit], ult_imm(exit_idx));
  tcc_ir_op_set_dest(ir, &ir->compact_instructions[j1_exit], ult_imm(exit_idx));

  IRCFG *cfg = tcc_ir_cfg_build(ir);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
  int exit_b = cfg->instr_to_block[exit_idx];
  int preds[2] = {0, 1};
  int32_t vrs[2] = {ult_tvr(10), ult_tvr(11)};
  ult_add_phi(ssa, exit_b, ult_tvr(12), I32, 0, vrs, preds, 2);

  IRSSAOptCtx *ctx = ult_make_ctx(ir, ssa, cfg);
  int ch = ssa_opt_reroll(ctx);
  UT_ASSERT_EQ(ch, 1);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  /* Exactly 1 live FUNCCALLVOID must remain, inside a loop with `.no_unroll == 1`. */
  int live_calls = 0, no_unroll_jifs = 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    if (ir->compact_instructions[i].op == TCCIR_OP_FUNCCALLVOID)
      live_calls++;
    if (ir->compact_instructions[i].op == TCCIR_OP_JUMPIF && ir->compact_instructions[i].no_unroll)
      no_unroll_jifs++;
  }
  UT_ASSERT_EQ(live_calls, 1);
  UT_ASSERT_EQ(no_unroll_jifs, 1);

  ult_free_ctx(ctx, ir);
  return 0;
}

/* 4 repeats of ALU compute with per-iteration SSA TEMPs (`t_a = V0 * 3;
 * t_b = t_a ^ 7; V0 = t_b`): rerolls cleanly into 1 loop body. */
UT_TEST(test_ssa_reroll_alu_temp_renaming_fires)
{
  TCCIRState *ir = utb_new();
  ir->next_local_variable = 2;
  ir->next_temporary_variable = 16;
  IROperand v0 = utb_var(0, I32);

  ult_add_raw(ir, TCCIR_OP_ASSIGN, v0, ult_imm(1), IROP_NONE);
  for (int k = 0; k < 4; k++) {
    ult_add_raw(ir, TCCIR_OP_MUL, ult_tmp(k * 2), v0, ult_imm(3));
    ult_add_raw(ir, TCCIR_OP_XOR, ult_tmp(k * 2 + 1), ult_tmp(k * 2), ult_imm(7));
    ult_add_raw(ir, TCCIR_OP_ASSIGN, v0, ult_tmp(k * 2 + 1), IROP_NONE);
  }
  ult_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, v0, IROP_NONE);

  IRCFG *cfg = tcc_ir_cfg_build(ir);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);

  IRSSAOptCtx *ctx = ult_make_ctx(ir, ssa, cfg);
  UT_ASSERT_EQ(ssa_opt_reroll(ctx), 1);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  int live_muls = 0;
  for (int i = 0; i < ir->next_instruction_index; i++)
    if (ir->compact_instructions[i].op == TCCIR_OP_MUL)
      live_muls++;
  UT_ASSERT_EQ(live_muls, 1);

  ult_free_ctx(ctx, ir);
  return 0;
}

/* Negative cases for ssa_opt_reroll:
 * (1) internal TEMP from iteration 1 used after the run -> declines;
 * (2) data-move-only body (no compute, <= 2 mem accesses) -> declines;
 * (3) signed vs unsigned flag mismatch across iterations -> declines. */
UT_TEST(test_ssa_reroll_negative_cases)
{
  /* (1) External use of mid-run TEMP */
  {
    TCCIRState *ir = utb_new();
    ir->next_local_variable = 2;
    ir->next_temporary_variable = 16;
    IROperand v0 = utb_var(0, I32);

    ult_add_raw(ir, TCCIR_OP_ASSIGN, v0, ult_imm(1), IROP_NONE);
    for (int k = 0; k < 4; k++) {
      ult_add_raw(ir, TCCIR_OP_MUL, ult_tmp(k * 2), v0, ult_imm(3));
      ult_add_raw(ir, TCCIR_OP_XOR, ult_tmp(k * 2 + 1), ult_tmp(k * 2), ult_imm(7));
      ult_add_raw(ir, TCCIR_OP_ASSIGN, v0, ult_tmp(k * 2 + 1), IROP_NONE);
    }
    ult_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, ult_tmp(3), IROP_NONE); /* iter 1's temp! */

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);

    IRSSAOptCtx *ctx = ult_make_ctx(ir, ssa, cfg);
    UT_ASSERT_EQ(ssa_opt_reroll(ctx), 0);
    ult_free_ctx(ctx, ir);
  }

  /* (2) Data-move-only body */
  {
    TCCIRState *ir = utb_new();
    ir->next_local_variable = 2;
    ir->next_temporary_variable = 16;
    IROperand v0 = utb_var(0, I32);
    IROperand v0_deref = v0;
    v0_deref.is_lval = 1;

    for (int k = 0; k < 4; k++) {
      ult_add_raw(ir, TCCIR_OP_LOAD, ult_tmp(k), v0_deref, IROP_NONE);
      ult_add_raw(ir, TCCIR_OP_STORE, v0_deref, ult_tmp(k), IROP_NONE);
      ult_add_raw(ir, TCCIR_OP_ADD, v0, v0, ult_imm(4));
    }
    ult_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, v0, IROP_NONE);

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);

    IRSSAOptCtx *ctx = ult_make_ctx(ir, ssa, cfg);
    UT_ASSERT_EQ(ssa_opt_reroll(ctx), 0);
    ult_free_ctx(ctx, ir);
  }

  /* (3) `is_unsigned` mismatch on internal TEMP */
  {
    TCCIRState *ir = utb_new();
    ir->next_local_variable = 2;
    ir->next_temporary_variable = 16;
    IROperand v0 = utb_var(0, I32);

    for (int k = 0; k < 4; k++) {
      IROperand ta = ult_tmp(k * 2);
      if (k == 3)
        ta.is_unsigned = 1;
      ult_add_raw(ir, TCCIR_OP_MUL, ta, v0, ult_imm(3));
      ult_add_raw(ir, TCCIR_OP_XOR, ult_tmp(k * 2 + 1), ta, ult_imm(7));
      ult_add_raw(ir, TCCIR_OP_ASSIGN, v0, ult_tmp(k * 2 + 1), IROP_NONE);
    }
    ult_add_raw(ir, TCCIR_OP_RETURNVALUE, IROP_NONE, v0, IROP_NONE);

    IRCFG *cfg = tcc_ir_cfg_build(ir);
    IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
    ssa->cfg = cfg;
    ssa->block_phis = tcc_mallocz(cfg->num_blocks * sizeof(IRPhiNode *));
    ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);

    IRSSAOptCtx *ctx = ult_make_ctx(ir, ssa, cfg);
    UT_ASSERT_EQ(ssa_opt_reroll(ctx), 0);
    ult_free_ctx(ctx, ir);
  }
  return 0;
}

UT_COVERS("ssa_opt_reroll");
