/*
 *  test_ssa_opt_licm.c - unit tests for SSA loop-invariant code motion (ssa:licm)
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
#define UT_GE 0x9d

static IROperand licm_imm(int v)
{
  return irop_make_imm32(-1, v, I32);
}

static IROperand licm_tmp(int pos)
{
  return utb_temp(pos, I32);
}

static int32_t licm_tvr(int pos)
{
  return utb_vreg(licm_tmp(pos));
}

static IROperand licm_param(int pos)
{
  return irop_make_vreg(TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_PARAM, pos), I32);
}

static void licm_add_raw(TCCIRState *ir, TccIrOp op, IROperand d, IROperand s1, IROperand s2)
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

static IRPhiNode *licm_add_phi(IRSSAState *ssa, int blk, int32_t dest,
                               const int32_t *vrs, const int *preds, int n)
{
  IRPhiNode *phi = tcc_mallocz(sizeof(IRPhiNode));
  phi->dest_vreg = dest;
  phi->orig_vreg = dest;
  phi->btype = I32;
  phi->num_operands = n;
  phi->cap_operands = n < 4 ? 4 : n;
  phi->operands = tcc_malloc(sizeof(IRPhiOperand) * (size_t)phi->cap_operands);
  for (int i = 0; i < n; i++) {
    phi->operands[i].vreg = vrs[i];
    phi->operands[i].pred_block = preds[i];
  }
  phi->next = ssa->block_phis[blk];
  ssa->block_phis[blk] = phi;
  return phi;
}

static IRSSAOptCtx *licm_make_ctx(TCCIRState *ir, int ntemps, int nparams)
{
  ir->next_temporary_variable = ntemps;
  ir->next_parameter = nparams;
  ir->parameters_count = nparams;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op == TCCIR_OP_JUMP || q->op == TCCIR_OP_JUMPIF) {
      int t = (int)tcc_ir_op_dest_imm(ir, q);
      if (t >= 0 && t < ir->next_instruction_index)
        ir->compact_instructions[t].is_jump_target = 1;
    }
  }
  IRCFG *cfg = tcc_ir_cfg_build(ir);
  tcc_ir_cfg_compute_dominators(cfg);
  tcc_ir_cfg_compute_dom_frontiers(cfg);
  IRSSAState *ssa = tcc_mallocz(sizeof(IRSSAState));
  ssa->cfg = cfg;
  ssa->block_phis = tcc_mallocz(sizeof(IRPhiNode *) * (size_t)cfg->num_blocks);
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ntemps);
  IRSSAOptCtx *ctx = tcc_mallocz(sizeof(IRSSAOptCtx));
  tcc_ir_ssa_opt_init(ctx, ir, ssa, cfg);
  return ctx;
}

static void licm_free_ctx(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  tcc_ir_ssa_opt_free(ctx);
  if (ctx->ssa)
    tcc_ir_ssa_free(ctx->ssa);
  if (ctx->cfg)
    tcc_ir_cfg_free(ctx->cfg);
  tcc_free(ctx);
  utb_free(ir);
}

/* Return 1 if block `b` participates in any natural loop of `cfg`. */
static int licm_block_in_any_loop(IRCFG *cfg, int target_b)
{
  if (!cfg->dom_tin)
    tcc_ir_cfg_compute_dominators(cfg);
  int nb = cfg->num_blocks;
  uint8_t *in_loop = tcc_mallocz((size_t)nb);
  int *wl = tcc_malloc(sizeof(int) * (size_t)nb);
  int hit = 0;
  for (int b = 0; b < nb && !hit; b++) {
    for (int si = 0; si < cfg->blocks[b].num_succs; si++) {
      int h = cfg->blocks[b].succs[si];
      if (h < 0 || h >= nb || !tcc_ir_cfg_dominates(cfg, h, b))
        continue;
      memset(in_loop, 0, (size_t)nb);
      in_loop[h] = 1;
      int nwl = 0;
      if (b != h) {
        in_loop[b] = 1;
        wl[nwl++] = b;
      }
      while (nwl > 0) {
        int u = wl[--nwl];
        for (int pi = 0; pi < cfg->blocks[u].num_preds; pi++) {
          int p = cfg->blocks[u].preds[pi];
          if (p >= 0 && p < nb && !in_loop[p]) {
            in_loop[p] = 1;
            wl[nwl++] = p;
          }
        }
      }
      if (in_loop[target_b])
        hit = 1;
    }
  }
  tcc_free(wl);
  tcc_free(in_loop);
  return hit;
}

static int licm_def_block(IRSSAOptCtx *ctx, int32_t vr)
{
  IRSSAVregInfo *vi = ssa_opt_vinfo(ctx, vr);
  if (!vi || vi->def_instr < 0)
    return -1;
  return ctx->cfg->instr_to_block[vi->def_instr];
}

/* 1. Rotated loop (guard ends in JUMPIF and falls through to rotated header):
 *    an invariant chain `t3 = P0 + #17; t4 = t3 >> #2` hoists into the loop's
 *    preheader behind the guard, while `t5 = i ^ t4` (reads header phi `i`)
 *    stays inside the loop. */
UT_TEST(test_ssa_licm_hoists_chain_in_rotated_loop)
{
  ssa_ctx sc = ssa_ctx_new(4, 10);
  TCCIRState *ir = sc.ir;

  /* B0 (0..2): t0 = 0; CMP t0, P1; JUMPIF >= B2 (idx 10) -- falls into B1 */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(10), licm_imm(UT_GE), UTB_NONE);
  /* B1 (3..9): rotated loop body/header:
   *   phi t1 (i) = [B0: t0, B1: t6]; phi t2 (s) = [B0: t0, B1: t7]
   *   t3 = P0 + 17 (inv); t4 = t3 >> 2 (inv); t5 = t1 ^ t4; t7 = t2 + t5;
   *   t6 = t1 + 1; CMP t6, P1; JUMPIF < B1 (idx 3) */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(3), licm_param(0), licm_imm(17));
  licm_add_raw(ir, TCCIR_OP_SHR, licm_tmp(4), licm_tmp(3), licm_imm(2));
  licm_add_raw(ir, TCCIR_OP_XOR, licm_tmp(5), licm_tmp(1), licm_tmp(4));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(7), licm_tmp(2), licm_tmp(5));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(6), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(6), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
  /* B2 (10): phi t8 = [B0: t0, B1: t7]; RETURNVALUE t8 */
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(8), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 10, 2);
  int p_hdr[2] = {0, 1};
  int32_t v_i[2] = {licm_tvr(0), licm_tvr(6)};
  int32_t v_s[2] = {licm_tvr(0), licm_tvr(7)};
  int32_t v_ret[2] = {licm_tvr(0), licm_tvr(7)};
  licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
  licm_add_phi(ctx->ssa, 1, licm_tvr(2), v_s, p_hdr, 2);
  licm_add_phi(ctx->ssa, 2, licm_tvr(8), v_ret, p_hdr, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT_EQ(hoisted, 2);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(3))), 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(4))), 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(5))), 1);

  licm_free_ctx(ctx);
  return 0;
}

/* 2. Division executed on EVERY trip of a rotated loop (body dominates latch
 *    and exit, and preheader sits behind the zero-trip guard) IS hoisted. */
UT_TEST(test_ssa_licm_hoists_always_executed_div_behind_guard)
{
  ssa_ctx sc = ssa_ctx_new(4, 9);
  TCCIRState *ir = sc.ir;

  /* B0 (0..2): t0 = 0; CMP t0, P2; JUMPIF >= B2 (idx 8) */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(2));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(8), licm_imm(UT_GE), UTB_NONE);
  /* B1 (3..7): t3 = P0 / P1; t4 = t2 + t3; t5 = t1 + 1; CMP t5, P2; JUMPIF < B1 */
  licm_add_raw(ir, TCCIR_OP_DIV, licm_tmp(3), licm_param(0), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(4), licm_tmp(2), licm_tmp(3));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(5), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(5), licm_param(2));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
  /* B2 (8): RETURNVALUE t6 */
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(6), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 9, 3);
  int p_hdr[2] = {0, 1};
  int32_t v_i[2] = {licm_tvr(0), licm_tvr(5)};
  int32_t v_s[2] = {licm_tvr(0), licm_tvr(4)};
  licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
  licm_add_phi(ctx->ssa, 1, licm_tvr(2), v_s, p_hdr, 2);
  licm_add_phi(ctx->ssa, 2, licm_tvr(6), v_s, p_hdr, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT_EQ(hoisted, 1);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  int div_blk = licm_def_block(ctx, licm_tvr(3));
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, div_blk), 0);
  /* And div_blk must NOT execute on the 0-trip path (block 0 must not be div_blk,
   * nor be dominated by div_blk). */
  UT_ASSERT(div_blk != 0);
  UT_ASSERT_EQ(tcc_ir_cfg_dominates(ctx->cfg, div_blk, 2), 0);

  licm_free_ctx(ctx);
  return 0;
}

/* 3. Conditionally executed division (`if (P1 != 0) s += P0 / P1;` inside loop,
 *    like `guarded_div` in loop_shapes_entry.c) does NOT run on each trip ->
 *    must NOT be hoisted! */
UT_TEST(test_ssa_licm_keeps_conditionally_guarded_div_in_loop)
{
  ssa_ctx sc = ssa_ctx_new(6, 10);
  TCCIRState *ir = sc.ir;

  /* B0 (0..2): t0 = 0; CMP t0, P2; JUMPIF >= B4 (idx 11) */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(2));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(11), licm_imm(UT_GE), UTB_NONE);
  /* B1 (3..4): loop header: CMP P1, #0; JUMPIF == B3 (idx 7) */
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_param(1), licm_imm(0));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(7), licm_imm(UT_EQ), UTB_NONE);
  /* B2 (5..6): guarded arm: t3 = P0 / P1; t4 = t2 + t3 */
  licm_add_raw(ir, TCCIR_OP_DIV, licm_tmp(3), licm_param(0), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(4), licm_tmp(2), licm_tmp(3));
  /* B3 (7..10): latch: phi t5 = [B1: t2, B2: t4]; t6 = t1 + 1; CMP t6, P2; JUMPIF < B1 (3) */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(6), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(6), licm_param(2));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_NOP, UTB_NONE, UTB_NONE, UTB_NONE);
  /* B4 (11): RETURNVALUE t7 */
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(7), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 10, 3);
  int p_hdr[2] = {0, 3};
  int32_t v_i[2] = {licm_tvr(0), licm_tvr(6)};
  int32_t v_s[2] = {licm_tvr(0), licm_tvr(5)};
  licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
  licm_add_phi(ctx->ssa, 1, licm_tvr(2), v_s, p_hdr, 2);
  int p_lat[2] = {1, 2};
  int32_t v_lat[2] = {licm_tvr(2), licm_tvr(4)};
  licm_add_phi(ctx->ssa, 3, licm_tvr(5), v_lat, p_lat, 2);
  int32_t v_ret[2] = {licm_tvr(0), licm_tvr(5)};
  licm_add_phi(ctx->ssa, 4, licm_tvr(7), v_ret, p_hdr, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT_EQ(hoisted, 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(3))), 1);

  licm_free_ctx(ctx);
  return 0;
}

/* 4. 3-level nested loop: `t_all = P0 * #3` (invariant in all 3 loops) hoists
 *    outside the outermost loop, while `t_mid = i_outer + #9` (depends on outer
 *    loop's phi) hoists out of the 2 inner loops and stops in the outer loop! */
UT_TEST(test_ssa_licm_nested_loops_hoist_to_exact_level)
{
  ssa_ctx sc = ssa_ctx_new(6, 14);
  TCCIRState *ir = sc.ir;

  /* B0 (0): t0 = 0 (entry preheader) */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  /* B1 (1): outer header (phi t1 = [B0: t0, B5: t9]) -> falls into B2 */
  licm_add_raw(ir, TCCIR_OP_NOP, UTB_NONE, UTB_NONE, UTB_NONE);
  /* B2 (2): middle header (phi t2 = [B1: t0, B4: t8]) -> falls into B3 */
  licm_add_raw(ir, TCCIR_OP_NOP, UTB_NONE, UTB_NONE, UTB_NONE);
  /* B3 (3..9): inner header+latch (phi t3 = [B2: t0, B3: t7]):
   *   t4 = P0 * 3 (outer-inv, used twice so profitable anywhere)
   *   t5 = t1 + 9 (outer-varying, middle+inner-inv, used twice)
   *   t6 = t4 + t5
   *   t10 = t6 ^ t4
   *   t11 = t10 + t5
   *   t7 = t3 + t11
   *   CMP t7, P1; JUMPIF < B3 (idx 3) */
  licm_add_raw(ir, TCCIR_OP_MUL, licm_tmp(4), licm_param(0), licm_imm(3));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(5), licm_tmp(1), licm_imm(9));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(6), licm_tmp(4), licm_tmp(5));
  licm_add_raw(ir, TCCIR_OP_XOR, licm_tmp(10), licm_tmp(6), licm_tmp(4));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(11), licm_tmp(10), licm_tmp(5));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(7), licm_tmp(3), licm_tmp(11));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(7), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
  /* B4 (11..13): middle latch: t8 = t2 + 1; CMP t8, P1; JUMPIF < B2 (idx 2) */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(8), licm_tmp(2), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(8), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(2), licm_imm(UT_LT), UTB_NONE);
  /* B5 (14..16): outer latch: t9 = t1 + 1; CMP t9, P1; JUMPIF < B1 (idx 1) */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(9), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(9), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(1), licm_imm(UT_LT), UTB_NONE);
  /* B6 (17): RETURNVALUE t7 */
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(7), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 14, 2);
  int p_b1[2] = {0, 5};
  int32_t v_b1[2] = {licm_tvr(0), licm_tvr(9)};
  licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_b1, p_b1, 2);
  int p_b2[2] = {1, 4};
  int32_t v_b2[2] = {licm_tvr(0), licm_tvr(8)};
  licm_add_phi(ctx->ssa, 2, licm_tvr(2), v_b2, p_b2, 2);
  int p_b3[2] = {2, 3};
  int32_t v_b3[2] = {licm_tvr(0), licm_tvr(7)};
  licm_add_phi(ctx->ssa, 3, licm_tvr(3), v_b3, p_b3, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT(hoisted >= 2);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  /* t4 (P0 * 3) is outside ALL loops; t5 (t1 + 9) is inside the outer loop
   * (dominated by outer header 1) but NOT inside the inner loop (not dominated by 3)! */
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(4))), 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(5))), 1);
  UT_ASSERT_EQ(tcc_ir_cfg_dominates(ctx->cfg, 3, licm_def_block(ctx, licm_tvr(5))), 0);

  licm_free_ctx(ctx);
  return 0;
}

/* 5. Shuffled block layout: producer block B3 (`t2 = P0 + #5`) has a HIGHER
 *    block index than consumer block B2 (`t3 = t2 * #3`) inside the loop
 *    (`B1 -> B3 -> B2 -> B1`).  Dominator-tree walk must still hoist both in
 *    valid def-before-use order! */
UT_TEST(test_ssa_licm_shuffled_producer_after_consumer_block)
{
  ssa_ctx sc = ssa_ctx_new(5, 8);
  TCCIRState *ir = sc.ir;

  /* B0 (0): t0 = 0; JUMP B1 (1) */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_JUMP, licm_imm(2), UTB_NONE, UTB_NONE);
  /* B1 (2): header (phi t1 = [B0: t0, B2: t5]); JUMP B3 (8) */
  licm_add_raw(ir, TCCIR_OP_JUMP, licm_imm(8), UTB_NONE, UTB_NONE);
  /* B2 (3..6): consumer+latch (lower block index than B3!):
   *   t3 = t2 * 3; t4 = t1 + t3; t5 = t4 + 1; CMP t5, P1; JUMPIF < B1 (2) -> B4 (9) */
  licm_add_raw(ir, TCCIR_OP_MUL, licm_tmp(3), licm_tmp(2), licm_imm(3));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(5), licm_tmp(1), licm_tmp(3));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(5), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(2), licm_imm(UT_LT), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_JUMP, licm_imm(10), UTB_NONE, UTB_NONE);
  /* B3 (8..9): producer (higher block index!): t2 = P0 + 5; JUMP B2 (3) */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(2), licm_param(0), licm_imm(5));
  licm_add_raw(ir, TCCIR_OP_JUMP, licm_imm(3), UTB_NONE, UTB_NONE);
  /* B4 (10): RETURNVALUE t5 */
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(5), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 8, 2);
  int p_b1[2] = {0, 2};
  int32_t v_b1[2] = {licm_tvr(0), licm_tvr(5)};
  licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_b1, p_b1, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT_EQ(hoisted, 2);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(2))), 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(3))), 0);

  licm_free_ctx(ctx);
  return 0;
}

/* 6. Entry-block header (`header == 0`, no outside CFG block): invariant `t1 = P0 + #5`
 *    hoists into a synthesized entry preheader before the loop! */
UT_TEST(test_ssa_licm_entry_header_hoists)
{
  ssa_ctx sc = ssa_ctx_new(2, 6);
  TCCIRState *ir = sc.ir;

  /* B0 (0..2): t1 = P0 + 5; CMP t1, P1; JUMPIF < B0 (0) */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(1), licm_param(0), licm_imm(5));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(1), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(0), licm_imm(UT_LT), UTB_NONE);
  /* B1 (3): RETURNVALUE t1 */
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(1), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 6, 2);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT_EQ(hoisted, 1);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(1))), 0);

  licm_free_ctx(ctx);
  return 0;
}

/* 7. Top-tested unrotated loop (`B1` exits on 0 trips before reaching `B2`'s
 *    division): `P0 / P1` in `B2` must NOT be hoisted above `B1`'s zero-trip
 *    exit! */
UT_TEST(test_ssa_licm_top_tested_div_not_hoisted_above_zero_trip_exit)
{
  ssa_ctx sc = ssa_ctx_new(4, 8);
  TCCIRState *ir = sc.ir;

  /* B0 (0): t0 = 0 */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  /* B1 (1..2): header: CMP t1, P2; JUMPIF >= B3 (idx 7) */
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(1), licm_param(2));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(7), licm_imm(UT_GE), UTB_NONE);
  /* B2 (3..6): body+latch: t3 = P0 / P1; t4 = t2 + t3; t5 = t1 + 1; JUMP B1 (1) */
  licm_add_raw(ir, TCCIR_OP_DIV, licm_tmp(3), licm_param(0), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(4), licm_tmp(2), licm_tmp(3));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(5), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_JUMP, licm_imm(1), UTB_NONE, UTB_NONE);
  /* B3 (7): RETURNVALUE t2 */
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(2), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 8, 3);
  int p_hdr[2] = {0, 2};
  int32_t v_i[2] = {licm_tvr(0), licm_tvr(5)};
  int32_t v_s[2] = {licm_tvr(0), licm_tvr(4)};
  licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
  licm_add_phi(ctx->ssa, 1, licm_tvr(2), v_s, p_hdr, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT_EQ(hoisted, 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(3))), 1);

  licm_free_ctx(ctx);
  return 0;
}

/* 8. Division preceded by a call in the same block (`may_exit_if_zero(P1);
 *    t3 = P0 / P1;`) must NOT be hoisted across the call! */
UT_TEST(test_ssa_licm_div_after_call_in_same_block_not_hoisted)
{
  ssa_ctx sc = ssa_ctx_new(4, 9);
  TCCIRState *ir = sc.ir;

  /* B0 (0..2): t0 = 0; CMP t0, P2; JUMPIF >= B2 (idx 9) */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(2));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(9), licm_imm(UT_GE), UTB_NONE);
  /* B1 (3..8): FUNCCALLVOID; t3 = P0 / P1; t4 = t2 + t3; t5 = t1 + 1; CMP t5, P2; JUMPIF < B1 (3) */
  licm_add_raw(ir, TCCIR_OP_FUNCCALLVOID, UTB_NONE, licm_param(0), licm_imm(0));
  licm_add_raw(ir, TCCIR_OP_DIV, licm_tmp(3), licm_param(0), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(4), licm_tmp(2), licm_tmp(3));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(5), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(5), licm_param(2));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
  /* B2 (9): RETURNVALUE t6 */
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(6), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 9, 3);
  int p_hdr[2] = {0, 1};
  int32_t v_i[2] = {licm_tvr(0), licm_tvr(5)};
  int32_t v_s[2] = {licm_tvr(0), licm_tvr(4)};
  licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
  licm_add_phi(ctx->ssa, 1, licm_tvr(2), v_s, p_hdr, 2);
  licm_add_phi(ctx->ssa, 2, licm_tvr(6), v_s, p_hdr, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT_EQ(hoisted, 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(3))), 1);

  licm_free_ctx(ctx);
  return 0;
}

