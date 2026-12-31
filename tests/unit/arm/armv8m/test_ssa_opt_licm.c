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

static void licm_add_slot3(TCCIRState *ir, TccIrOp op, IROperand d, IROperand s1, IROperand s2, IROperand s3)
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
  tcc_ir_pool_add(ir, s3);
  IRQuadCompact *q = &ir->compact_instructions[idx];
  memset(q, 0, sizeof(*q));
  q->op = op;
  q->orig_index = tcc_ir_fresh_orig_index(ir);
  q->operand_base = base;
  ir->next_instruction_index = idx + 1;
}

static IROperand licm_global_op(TCCIRState *ir, Sym *sym, int btype, int is_lval, int is_unsigned)
{
  IROperand op = utb_symref(ir, sym, is_lval, 0, 0, btype);
  op.is_unsigned = is_unsigned ? 1 : 0;
  return op;
}

/* 9. Global value loads: loop writes confined to `g_tbl[i]` (STORE_INDEXED with
 *    counter `t1`), while reading `g_len` as unsigned INT16 twice and signed
 *    INT16 once (`1001` + `466`).  All three global reads must be rewritten to
 *    preheader LOADs, with the two unsigned reads sharing ONE hoisted temp and
 *    the signed read getting a DISTINCT hoisted temp! */
UT_TEST(test_ssa_licm_hoists_global_load_disjoint_write_and_signedness)
{
  ssa_ctx sc = ssa_ctx_new(4, 10);
  TCCIRState *ir = sc.ir;
  utb_pools_init(ir);

  Sym g_len = {0}, g_tbl = {0};
  g_len.v = 101;
  g_len.type.t = VT_SHORT;
  g_tbl.v = 102;
  g_tbl.type.t = VT_INT;

  IROperand g_len_u16 = licm_global_op(ir, &g_len, IROP_BTYPE_INT16, 1, 1);
  IROperand g_len_s16 = licm_global_op(ir, &g_len, IROP_BTYPE_INT16, 1, 0);
  IROperand g_tbl_addr = licm_global_op(ir, &g_tbl, I32, 0, 0);

  /* B0 (0..2): t0 = 0; CMP t0, P0; JUMPIF >= B2 (idx 10) */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(0));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(10), licm_imm(UT_GE), UTB_NONE);
  /* B1 (3..9):
   *   3: t2 = t1 + g_len(u16)
   *   4: t3 = t2 + g_len(u16)
   *   5: t4 = t3 + g_len(s16)
   *   6: STORE_INDEXED g_tbl_addr, src1=t4, src2=t1, scale=#2
   *   7: t5 = t1 + 1; 8: CMP t5, P0; 9: JUMPIF < B1 (3) */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(2), licm_tmp(1), g_len_u16);
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(3), licm_tmp(2), g_len_u16);
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(4), licm_tmp(3), g_len_s16);
  licm_add_slot3(ir, TCCIR_OP_STORE_INDEXED, g_tbl_addr, licm_tmp(4), licm_tmp(1), licm_imm(2));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(5), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(5), licm_param(0));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
  /* B2 (10): RETURNVALUE t6 */
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(6), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 10, 1);
  int p_hdr[2] = {0, 1};
  int32_t v_i[2] = {licm_tvr(0), licm_tvr(5)};
  int32_t v_ret[2] = {licm_tvr(0), licm_tvr(4)};
  licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
  licm_add_phi(ctx->ssa, 2, licm_tvr(6), v_ret, p_hdr, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT(hoisted >= 2);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  IRSSAVregInfo *vi2 = ssa_opt_vinfo(ctx, licm_tvr(2));
  IRSSAVregInfo *vi3 = ssa_opt_vinfo(ctx, licm_tvr(3));
  IRSSAVregInfo *vi4 = ssa_opt_vinfo(ctx, licm_tvr(4));
  IROperand s2_u1 = tcc_ir_op_get_src2(ir, &ir->compact_instructions[vi2->def_instr]);
  IROperand s2_u2 = tcc_ir_op_get_src2(ir, &ir->compact_instructions[vi3->def_instr]);
  IROperand s2_s1 = tcc_ir_op_get_src2(ir, &ir->compact_instructions[vi4->def_instr]);
  UT_ASSERT_EQ(s2_u1.is_lval, 0);
  UT_ASSERT_EQ(s2_u2.is_lval, 0);
  UT_ASSERT_EQ(s2_s1.is_lval, 0);
  UT_ASSERT_EQ(irop_get_vreg(s2_u1), irop_get_vreg(s2_u2));
  UT_ASSERT(irop_get_vreg(s2_u1) != irop_get_vreg(s2_s1));
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, irop_get_vreg(s2_u1))), 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, irop_get_vreg(s2_s1))), 0);

  licm_free_ctx(ctx);
  return 0;
}

/* 10. Global value load MUST stay inside the loop when an unplaced pointer
 *     store `*P1 = ...` inside the loop could alias `g_len`. */
UT_TEST(test_ssa_licm_keeps_aliased_global_load_in_loop)
{
  ssa_ctx sc = ssa_ctx_new(4, 8);
  TCCIRState *ir = sc.ir;
  utb_pools_init(ir);

  Sym g_len = {0};
  g_len.v = 103;
  g_len.type.t = VT_INT;
  IROperand g_len_val = licm_global_op(ir, &g_len, I32, 1, 0);
  IROperand ptr_deref = licm_param(1);
  ptr_deref.is_lval = 1;

  /* B0 (0..2): t0 = 0; CMP t0, P0; JUMPIF >= B2 (8) */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(0));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(8), licm_imm(UT_GE), UTB_NONE);
  /* B1 (3..7): t2 = t1 + g_len; STORE *P1 <- t2; t3 = t1 + 1; CMP t3, P0; JUMPIF < B1 (3) */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(2), licm_tmp(1), g_len_val);
  licm_add_raw(ir, TCCIR_OP_STORE, ptr_deref, licm_tmp(2), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(3), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(3), licm_param(0));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
  /* B2 (8): RETURNVALUE t4 */
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(4), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 8, 2);
  int p_hdr[2] = {0, 1};
  int32_t v_i[2] = {licm_tvr(0), licm_tvr(3)};
  int32_t v_ret[2] = {licm_tvr(0), licm_tvr(2)};
  licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
  licm_add_phi(ctx->ssa, 2, licm_tvr(4), v_ret, p_hdr, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT_EQ(hoisted, 0);
  IRSSAVregInfo *vi2 = ssa_opt_vinfo(ctx, licm_tvr(2));
  IROperand s2 = tcc_ir_op_get_src2(ir, &ir->compact_instructions[vi2->def_instr]);
  UT_ASSERT_EQ(s2.is_lval, 1);
  UT_ASSERT_EQ(irop_is_sym(s2), 1);

  licm_free_ctx(ctx);
  return 0;
}

/* 11. Anonymous frame-slot read (`StackLoc[off]` with `is_lval=1, vreg=-1`) in
 *     an ALU op (`t2 = StackLoc[-8] * #400`, `443_licm_invariant_slot_read.c`)
 *     hoists when the slot address never escapes, and stays in the loop when
 *     `LEA t_addr <- &StackLoc[-8]` escapes! */
UT_TEST(test_ssa_licm_slot_read_hoists_when_private_and_stays_when_escaped)
{
  /* Case A: private slot -> hoists even across a pointer store `*P1 = ...`. */
  {
    ssa_ctx sc = ssa_ctx_new(4, 9);
    TCCIRState *ir = sc.ir;
    IROperand slot_read = irop_make_stackoff(-1, -8, 1, 0, I32);
    IROperand ptr_deref = licm_param(1);
    ptr_deref.is_lval = 1;

    licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(0));
    licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(9), licm_imm(UT_GE), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_MUL, licm_tmp(2), slot_read, licm_imm(400));
    licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(3), licm_tmp(1), licm_tmp(2));
    licm_add_raw(ir, TCCIR_OP_STORE, ptr_deref, licm_tmp(3), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(4), licm_tmp(1), licm_imm(1));
    licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(4), licm_param(0));
    licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(5), UTB_NONE);

    IRSSAOptCtx *ctx = licm_make_ctx(ir, 9, 2);
    int p_hdr[2] = {0, 1};
    int32_t v_i[2] = {licm_tvr(0), licm_tvr(4)};
    int32_t v_ret[2] = {licm_tvr(0), licm_tvr(3)};
    licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
    licm_add_phi(ctx->ssa, 2, licm_tvr(5), v_ret, p_hdr, 2);
    tcc_ir_ssa_opt_rebuild(ctx);

    int hoisted = ssa_opt_licm(ctx);
    UT_ASSERT_EQ(hoisted, 1);
    UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
    UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(2))), 0);
    licm_free_ctx(ctx);
  }

  /* Case B: slot address escapes (`LEA t6 <- &StackLoc[-8]; STORE *P2 <- t6`) -> stays! */
  {
    ssa_ctx sc = ssa_ctx_new(4, 11);
    TCCIRState *ir = sc.ir;
    IROperand slot_read = irop_make_stackoff(-1, -8, 1, 0, I32);
    IROperand slot_addr = irop_make_stackoff(-1, -8, 0, 0, I32);
    IROperand ptr_deref = licm_param(1);
    ptr_deref.is_lval = 1;
    IROperand esc_deref = licm_param(2);
    esc_deref.is_lval = 1;

    licm_add_raw(ir, TCCIR_OP_LEA, licm_tmp(6), slot_addr, UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_STORE, esc_deref, licm_tmp(6), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(0));
    licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(11), licm_imm(UT_GE), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_MUL, licm_tmp(2), slot_read, licm_imm(400));
    licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(3), licm_tmp(1), licm_tmp(2));
    licm_add_raw(ir, TCCIR_OP_STORE, ptr_deref, licm_tmp(3), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(4), licm_tmp(1), licm_imm(1));
    licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(4), licm_param(0));
    licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(5), licm_imm(UT_LT), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(5), UTB_NONE);

    IRSSAOptCtx *ctx = licm_make_ctx(ir, 11, 3);
    int p_hdr[2] = {0, 1};
    int32_t v_i[2] = {licm_tvr(0), licm_tvr(4)};
    int32_t v_ret[2] = {licm_tvr(0), licm_tvr(3)};
    licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
    licm_add_phi(ctx->ssa, 2, licm_tvr(5), v_ret, p_hdr, 2);
    tcc_ir_ssa_opt_rebuild(ctx);

    int hoisted = ssa_opt_licm(ctx);
    UT_ASSERT_EQ(hoisted, 0);
    UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(2))), 1);
    licm_free_ctx(ctx);
  }
  return 0;
}

/* 12. Field-pointer load (Form A `LOAD_INDEXED #1, #2` = byte offset +4 with
 *     `IROP_AUX_ALIAS_PTR`, `1057` + ProcessMemoryPool shape) hoists past a
 *     non-pointer scalar `STORE_INDEXED` carrying `IROP_AUX_ALIAS_PTR`, and its
 *     preheader load preserves byte offset `1 << 2 == 4`! */
UT_TEST(test_ssa_licm_hoists_field_ptr_scaled_past_nonptr_store)
{
  ssa_ctx sc = ssa_ctx_new(4, 9);
  TCCIRState *ir = sc.ir;

  IROperand base_ptr = licm_param(0);
  base_ptr.aux |= IROP_AUX_ALIAS_PTR;

  /* B0 (0..2): t0 = 0; CMP t0, P1; JUMPIF >= B2 (9) */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(9), licm_imm(UT_GE), UTB_NONE);
  /* B1 (3..8):
   *   3: t2 <- P0 [LOAD_INDEXED #1, #2]  (p->used at byte offset +4)
   *   4: t3 <- t2 [LOAD_INDEXED t1, #2]  (p->used[i])
   *   5: STORE_INDEXED dest=t2(ALIAS_PTR=non-ptr write), src1=t3, src2=t1, scale=#2
   *   6: t4 = t1 + 1; 7: CMP t4, P1; 8: JUMPIF < B1 (3) */
  licm_add_slot3(ir, TCCIR_OP_LOAD_INDEXED, licm_tmp(2), base_ptr, licm_imm(1), licm_imm(2));
  licm_add_slot3(ir, TCCIR_OP_LOAD_INDEXED, licm_tmp(3), licm_tmp(2), licm_tmp(1), licm_imm(2));
  IROperand store_base = licm_tmp(2);
  store_base.aux |= IROP_AUX_ALIAS_PTR;
  licm_add_slot3(ir, TCCIR_OP_STORE_INDEXED, store_base, licm_tmp(3), licm_tmp(1), licm_imm(2));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(4), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(4), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
  /* B2 (9): RETURNVALUE t5 */
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(5), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 9, 2);
  int p_hdr[2] = {0, 1};
  int32_t v_i[2] = {licm_tvr(0), licm_tvr(4)};
  int32_t v_ret[2] = {licm_tvr(0), licm_tvr(3)};
  licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
  licm_add_phi(ctx->ssa, 2, licm_tvr(5), v_ret, p_hdr, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT_EQ(hoisted, 1);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  int def_b = licm_def_block(ctx, licm_tvr(2));
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, def_b), 0);
  /* Verify the hoisted load neither runs on the 0-trip path (def_b != 0)
   * nor drops the `1 << 2 == 4` byte offset! */
  UT_ASSERT(def_b != 0);
  IRSSAVregInfo *vi2 = ssa_opt_vinfo(ctx, licm_tvr(2));
  IRQuadCompact *hq = &ir->compact_instructions[vi2->def_instr];
  UT_ASSERT_EQ(hq->op, TCCIR_OP_LOAD_INDEXED);
  int shift = irop_is_none(tcc_ir_op_get_scale(ir, hq)) ? 2 : (int)irop_get_imm32(tcc_ir_op_get_scale(ir, hq));
  int byte_off = (int)((uint32_t)tcc_ir_op_src2_imm32(ir, hq) << shift);
  UT_ASSERT_EQ(byte_off, 4);

  licm_free_ctx(ctx);
  return 0;
}

/* 13. Aliasing pointer-typed store (`*P2 = P3`, without `IROP_AUX_ALIAS_PTR`,
 *     like `walk` in `bug_licm_field_second_round.c`) MUST keep `p->line`
 *     inside the loop! */
UT_TEST(test_ssa_licm_keeps_field_ptr_load_on_aliasing_ptr_store)
{
  ssa_ctx sc = ssa_ctx_new(4, 9);
  TCCIRState *ir = sc.ir;

  IROperand base_ptr = licm_param(0);
  base_ptr.aux |= IROP_AUX_ALIAS_PTR;
  IROperand q_deref = licm_param(2);
  q_deref.is_lval = 1; /* unmarked pointer-writing store `*q = next` */

  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(9), licm_imm(UT_GE), UTB_NONE);
  licm_add_slot3(ir, TCCIR_OP_LOAD_INDEXED, licm_tmp(2), base_ptr, licm_imm(0), licm_imm(0));
  licm_add_slot3(ir, TCCIR_OP_LOAD_INDEXED, licm_tmp(3), licm_tmp(2), licm_tmp(1), licm_imm(0));
  licm_add_raw(ir, TCCIR_OP_STORE, q_deref, licm_param(3), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(4), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(4), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(5), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 9, 4);
  int p_hdr[2] = {0, 1};
  int32_t v_i[2] = {licm_tvr(0), licm_tvr(4)};
  int32_t v_ret[2] = {licm_tvr(0), licm_tvr(3)};
  licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
  licm_add_phi(ctx->ssa, 2, licm_tvr(5), v_ret, p_hdr, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT_EQ(hoisted, 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(2))), 1);

  licm_free_ctx(ctx);
  return 0;
}

/* 14. Two-round top-tested unrotated loop (`find_other(c, d, i)`:
 *     `while (i < c->len && d->line[i] != 32) i++;`):
 *     - Round 0 hoists `c->len` out of header B1 (since B1 executes on trip 0),
 *       turning B1 into a bare `CMP t1, t2; JUMPIF >= exit` header!
 *     - Round 1 hoists `d->line` out of B2 BEHIND a preheader guard copy of B1,
 *       so `d->line` is outside the loop AND does NOT dominate `exit` (i.e.
 *       never runs when `i >= c->len` on entry)! */
UT_TEST(test_ssa_licm_top_tested_two_round_guarded_field_loads)
{
  ssa_ctx sc = ssa_ctx_new(6, 10);
  TCCIRState *ir = sc.ir;

  IROperand d_ptr = licm_param(1);
  d_ptr.aux |= IROP_AUX_ALIAS_PTR;

  /* B0 (0): t0 = P2 (initial i) */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_param(2), UTB_NONE);
  /* B1 (1..3): header: phi t1 = [B0: t0, B3: t5];
   *   t2 <- P0 [LOAD_INDEXED #4, #0] (c->len); CMP t1, t2; JUMPIF >= B4 (idx 9) */
  licm_add_slot3(ir, TCCIR_OP_LOAD_INDEXED, licm_tmp(2), licm_param(0), licm_imm(4), licm_imm(0));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(1), licm_tmp(2));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(9), licm_imm(UT_GE), UTB_NONE);
  /* B2 (4..7): second test:
   *   t3 <- P1 [LOAD_INDEXED #0, #0] (d->line);
   *   t4 <- t3 [LOAD_INDEXED t1, #0] (d->line[i]);
   *   CMP t4, #32; JUMPIF == B4 (idx 9) */
  licm_add_slot3(ir, TCCIR_OP_LOAD_INDEXED, licm_tmp(3), d_ptr, licm_imm(0), licm_imm(0));
  licm_add_slot3(ir, TCCIR_OP_LOAD_INDEXED, licm_tmp(4), licm_tmp(3), licm_tmp(1), licm_imm(0));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(4), licm_imm(32));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(9), licm_imm(UT_EQ), UTB_NONE);
  /* B3 (8..9-1): latch: t5 = t1 + 1; JUMP B1 (1) */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(5), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_JUMP, licm_imm(1), UTB_NONE, UTB_NONE);
  /* Wait: B4 is at idx 10! Fix the two JUMPIF targets above to 10. */
  tcc_ir_op_set_dest_imm32(ir, &ir->compact_instructions[3], 10, I32);
  tcc_ir_op_set_dest_imm32(ir, &ir->compact_instructions[7], 10, I32);
  /* B4 (10): phi t6 = [B1: t1, B2: t1]; RETURNVALUE t6 */
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(6), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 10, 3);
  int p_hdr[2] = {0, 3};
  int32_t v_i[2] = {licm_tvr(0), licm_tvr(5)};
  licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
  int p_ex[2] = {1, 2};
  int32_t v_ex[2] = {licm_tvr(1), licm_tvr(1)};
  licm_add_phi(ctx->ssa, 4, licm_tvr(6), v_ex, p_ex, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT_EQ(hoisted, 2);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  int len_blk = licm_def_block(ctx, licm_tvr(2));
  int line_blk = licm_def_block(ctx, licm_tvr(3));
  int ret_blk = ctx->cfg->instr_to_block[10];
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, len_blk), 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, line_blk), 0);
  /* `d->line` MUST sit behind the zero-trip guard, so `line_blk` must NOT
   * dominate `ret_blk`! */
  UT_ASSERT_EQ(tcc_ir_cfg_dominates(ctx->cfg, line_blk, ret_blk), 0);

  licm_free_ctx(ctx);
  return 0;
}

/* 15. Guarded vs conditional loads:
 *     - Case A (`count_until` in `bug_licm_field_ptr_zero_trip.c`): rotated loop
 *       whose bare header is `if (i == stop) break;` hoists `*P0` BEHIND a
 *       preheader guard copy of `i == stop` (so `*P0` never runs when `stop == 0`).
 *     - Case B (interior diamond `if (P2 != 0) s += *P0;` that rejoins latch
 *       without exiting): `*P0` does NOT run on every trip -> MUST stay in loop! */
UT_TEST(test_ssa_licm_keeps_load_after_early_break_in_loop)
{
  /* Case A: `count_until` bare rotated header break -> hoists behind guard copy. */
  {
    ssa_ctx sc = ssa_ctx_new(6, 10);
    TCCIRState *ir = sc.ir;

    IROperand p_ptr = licm_param(0);
    p_ptr.aux |= IROP_AUX_ALIAS_PTR;

    licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(1));
    licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(10), licm_imm(UT_GE), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(1), licm_param(2));
    licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(10), licm_imm(UT_EQ), UTB_NONE);
    licm_add_slot3(ir, TCCIR_OP_LOAD_INDEXED, licm_tmp(3), p_ptr, licm_imm(0), licm_imm(0));
    licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(4), licm_tmp(2), licm_tmp(3));
    licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(5), licm_tmp(1), licm_imm(1));
    licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(5), licm_param(1));
    licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(6), UTB_NONE);

    IRSSAOptCtx *ctx = licm_make_ctx(ir, 10, 3);
    int p_hdr[2] = {0, 2};
    int32_t v_i[2] = {licm_tvr(0), licm_tvr(5)};
    int32_t v_s[2] = {licm_tvr(0), licm_tvr(4)};
    licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
    licm_add_phi(ctx->ssa, 1, licm_tvr(2), v_s, p_hdr, 2);
    int p_ex[3] = {0, 1, 2};
    int32_t v_ex[3] = {licm_tvr(0), licm_tvr(2), licm_tvr(4)};
    licm_add_phi(ctx->ssa, 3, licm_tvr(6), v_ex, p_ex, 3);
    tcc_ir_ssa_opt_rebuild(ctx);

    int hoisted = ssa_opt_licm(ctx);
    UT_ASSERT_EQ(hoisted, 1);
    UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
    int def_b = licm_def_block(ctx, licm_tvr(3));
    int ret_b = ctx->cfg->instr_to_block[10];
    UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, def_b), 0);
    UT_ASSERT_EQ(tcc_ir_cfg_dominates(ctx->cfg, def_b, ret_b), 0);
    licm_free_ctx(ctx);
  }

  /* Case B: interior diamond `if (P2 != 0) s += *P0;` -> must NOT hoist! */
  {
    ssa_ctx sc = ssa_ctx_new(6, 10);
    TCCIRState *ir = sc.ir;

    IROperand p_ptr = licm_param(0);
    p_ptr.aux |= IROP_AUX_ALIAS_PTR;

    /* B0 (0..2): t0 = 0; CMP t0, P1; JUMPIF >= B4 (idx 10) */
    licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(1));
    licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(10), licm_imm(UT_GE), UTB_NONE);
    /* B1 (3..4): header: CMP P2, #0; JUMPIF == B3 (idx 7) */
    licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_param(2), licm_imm(0));
    licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(7), licm_imm(UT_EQ), UTB_NONE);
    /* B2 (5..6): conditional arm: t3 <- P0 [LOAD_INDEXED #0, #0]; t4 = t2 + t3 */
    licm_add_slot3(ir, TCCIR_OP_LOAD_INDEXED, licm_tmp(3), p_ptr, licm_imm(0), licm_imm(0));
    licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(4), licm_tmp(2), licm_tmp(3));
    /* B3 (7..9): latch: phi t5 = [B1: t2, B2: t4]; t6 = t1 + 1; CMP t6, P1; JUMPIF < B1 (3) */
    licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(6), licm_tmp(1), licm_imm(1));
    licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(6), licm_param(1));
    licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
    /* B4 (10): RETURNVALUE t7 */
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
  }
  return 0;
}

/* 16. 5-level nested loops (`Hidden tests: loads in five loops`):
 *     - `t_all <- P0 [LOAD_INDEXED #0, #2]` hoists outside all 5 loops!
 *     - `t_l0 <- P0 [LOAD_INDEXED t_i0, #2]` (depends on outermost loop L0's
 *       counter `t_i0`) hoists out of L4, L3, L2, L1 and stops inside L0! */
UT_TEST(test_ssa_licm_hoists_loads_in_five_nested_loops)
{
  ssa_ctx sc = ssa_ctx_new(14, 24);
  TCCIRState *ir = sc.ir;

  /* B0 (0): t0 = 0 */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  /* B1..B4 (1..4): headers of L0, L1, L2, L3 */
  licm_add_raw(ir, TCCIR_OP_NOP, UTB_NONE, UTB_NONE, UTB_NONE); /* B1: L0 hdr (phi t1) */
  licm_add_raw(ir, TCCIR_OP_NOP, UTB_NONE, UTB_NONE, UTB_NONE); /* B2: L1 hdr (phi t2) */
  licm_add_raw(ir, TCCIR_OP_NOP, UTB_NONE, UTB_NONE, UTB_NONE); /* B3: L2 hdr (phi t3) */
  licm_add_raw(ir, TCCIR_OP_NOP, UTB_NONE, UTB_NONE, UTB_NONE); /* B4: L3 hdr (phi t4) */
  /* B5 (5..10): innermost L4 hdr+latch (phi t5):
   *   t10 <- P0 [LOAD_INDEXED #0, #2]   (invariant in all 5 loops)
   *   t11 <- P0 [LOAD_INDEXED t1, #2]   (invariant in L1..L4, varies in L0)
   *   t12 = t10 + t11
   *   t13 = t5 + t12
   *   CMP t13, P1; JUMPIF < B5 (5) */
  licm_add_slot3(ir, TCCIR_OP_LOAD_INDEXED, licm_tmp(10), licm_param(0), licm_imm(0), licm_imm(2));
  licm_add_slot3(ir, TCCIR_OP_LOAD_INDEXED, licm_tmp(11), licm_param(0), licm_tmp(1), licm_imm(2));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(12), licm_tmp(10), licm_tmp(11));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(13), licm_tmp(5), licm_tmp(12));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(13), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(5), licm_imm(UT_LT), UTB_NONE);
  /* B6 (11..13): L3 latch -> B4 (4) */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(14), licm_tmp(4), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(14), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(4), licm_imm(UT_LT), UTB_NONE);
  /* B7 (14..16): L2 latch -> B3 (3) */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(15), licm_tmp(3), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(15), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
  /* B8 (17..19): L1 latch -> B2 (2) */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(16), licm_tmp(2), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(16), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(2), licm_imm(UT_LT), UTB_NONE);
  /* B9 (20..22): L0 latch -> B1 (1) */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(17), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(17), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(1), licm_imm(UT_LT), UTB_NONE);
  /* B10 (23): RETURNVALUE t13 */
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(13), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 20, 2);
  int p1[2] = {0, 9}; int32_t v1[2] = {licm_tvr(0), licm_tvr(17)};
  int p2[2] = {1, 8}; int32_t v2[2] = {licm_tvr(0), licm_tvr(16)};
  int p3[2] = {2, 7}; int32_t v3[2] = {licm_tvr(0), licm_tvr(15)};
  int p4[2] = {3, 6}; int32_t v4[2] = {licm_tvr(0), licm_tvr(14)};
  int p5[2] = {4, 5}; int32_t v5[2] = {licm_tvr(0), licm_tvr(13)};
  licm_add_phi(ctx->ssa, 1, licm_tvr(1), v1, p1, 2);
  licm_add_phi(ctx->ssa, 2, licm_tvr(2), v2, p2, 2);
  licm_add_phi(ctx->ssa, 3, licm_tvr(3), v3, p3, 2);
  licm_add_phi(ctx->ssa, 4, licm_tvr(4), v4, p4, 2);
  licm_add_phi(ctx->ssa, 5, licm_tvr(5), v5, p5, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT(hoisted >= 3);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  /* t10 (`P0[0]`) is outside ALL 5 loops! */
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(10))), 0);
  /* t11 (`P0[i0]`) and t12 (`t10 + t11`) are inside L0 (dominated by L0's header)
   * and outside L1..L4 (NOT dominated by L1's header B2)! */
  int l1_hdr_blk = ctx->cfg->instr_to_block[2];
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(11))), 1);
  UT_ASSERT_EQ(tcc_ir_cfg_dominates(ctx->cfg, l1_hdr_blk, licm_def_block(ctx, licm_tvr(11))), 0);
  UT_ASSERT_EQ(tcc_ir_cfg_dominates(ctx->cfg, l1_hdr_blk, licm_def_block(ctx, licm_tvr(12))), 0);

  licm_free_ctx(ctx);
  return 0;
}

/* 17. High-pressure loop (`4` parameters + >= 7 distinct vregs in an 8-insn
 *     window -> `max_hoist == 1`): out of 4 independent invariants, at most 1
 *     loop-live value may be hoisted across all rounds! */
UT_TEST(test_ssa_licm_respects_register_pressure_budget)
{
  ssa_ctx sc = ssa_ctx_new(4, 30);
  TCCIRState *ir = sc.ir;

  /* B0 (0..2): t0 = 0; CMP t0, P0; JUMPIF >= B2 (idx 21) */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(0));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(21), licm_imm(UT_GE), UTB_NONE);
  /* B1 (3..20): high-pressure rotated loop with 4 independent invariants t20..t23 */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(20), licm_param(0), licm_imm(11));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(21), licm_param(1), licm_imm(22));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(22), licm_param(2), licm_imm(33));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(23), licm_param(3), licm_imm(44));
  /* Dense 8-insn window touching > 8 distinct vregs (t1..t12 + t20..t23 + P0..P3) */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(5), licm_tmp(1), licm_tmp(2));
  licm_add_raw(ir, TCCIR_OP_XOR, licm_tmp(6), licm_tmp(3), licm_tmp(4));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(7), licm_tmp(5), licm_tmp(20));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(8), licm_tmp(6), licm_tmp(21));
  licm_add_raw(ir, TCCIR_OP_XOR, licm_tmp(9), licm_tmp(7), licm_tmp(22));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(10), licm_tmp(8), licm_tmp(23));
  licm_add_raw(ir, TCCIR_OP_XOR, licm_tmp(11), licm_tmp(9), licm_tmp(20));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(12), licm_tmp(10), licm_tmp(21));
  licm_add_raw(ir, TCCIR_OP_XOR, licm_tmp(13), licm_tmp(11), licm_tmp(22));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(14), licm_tmp(12), licm_tmp(23));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(15), licm_tmp(13), licm_tmp(14));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(16), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(16), licm_param(0));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
  /* B2 (21): RETURNVALUE t17 */
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(17), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 26, 4);
  int p_hdr[2] = {0, 1};
  int32_t v_i[2] = {licm_tvr(0), licm_tvr(16)};
  int32_t v_a[2] = {licm_tvr(0), licm_tvr(15)};
  int32_t v_b[2] = {licm_tvr(0), licm_tvr(13)};
  int32_t v_c[2] = {licm_tvr(0), licm_tvr(14)};
  licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
  licm_add_phi(ctx->ssa, 1, licm_tvr(2), v_a, p_hdr, 2);
  licm_add_phi(ctx->ssa, 1, licm_tvr(3), v_b, p_hdr, 2);
  licm_add_phi(ctx->ssa, 1, licm_tvr(4), v_c, p_hdr, 2);
  licm_add_phi(ctx->ssa, 2, licm_tvr(17), v_a, p_hdr, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT_EQ(hoisted, 1);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);

  licm_free_ctx(ctx);
  return 0;
}

/* 18. Top-tested unrotated loop (speculative compute in B2, which does NOT
 *     dominate header exit B1):
 *     - single-use `t3 = P0 + 11` (with P0 also used elsewhere) is DECLINED,
 *     - multi-use `t4 = P0 + 22` (used twice in loop) IS hoisted,
 *     - 2-op chain `t5 = P0 + 33; t6 = t5 ^ 7` IS hoisted! */
UT_TEST(test_ssa_licm_speculative_single_use_declined_multi_and_chain_hoist)
{
  ssa_ctx sc = ssa_ctx_new(4, 16);
  TCCIRState *ir = sc.ir;

  /* B0 (0): t0 = 0 */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  /* B1 (1..2): header: CMP t1, P1; JUMPIF >= B3 (idx 13) */
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(1), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(13), licm_imm(UT_GE), UTB_NONE);
  /* B2 (3..12): body+latch:
   *   t3 = P0 + 11 (single-use, P0 shared -> must stay)
   *   t4 = P0 + 22 (used twice -> hoists)
   *   t5 = P0 + 33; t6 = t5 ^ 7 (2-op chain -> both hoist) */
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(3), licm_param(0), licm_imm(11));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(4), licm_param(0), licm_imm(22));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(5), licm_param(0), licm_imm(33));
  licm_add_raw(ir, TCCIR_OP_XOR, licm_tmp(6), licm_tmp(5), licm_imm(7));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(7), licm_tmp(2), licm_tmp(3));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(8), licm_tmp(7), licm_tmp(4));
  licm_add_raw(ir, TCCIR_OP_XOR, licm_tmp(9), licm_tmp(8), licm_tmp(4));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(10), licm_tmp(9), licm_tmp(6));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(11), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_JUMP, licm_imm(1), UTB_NONE, UTB_NONE);
  /* B3 (13): RETURNVALUE t2 */
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(2), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 16, 2);
  int p_hdr[2] = {0, 2};
  int32_t v_i[2] = {licm_tvr(0), licm_tvr(11)};
  int32_t v_s[2] = {licm_tvr(0), licm_tvr(10)};
  licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
  licm_add_phi(ctx->ssa, 1, licm_tvr(2), v_s, p_hdr, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  TCCState dummy_state;
  memset(&dummy_state, 0, sizeof(dummy_state));
  dummy_state.registers_for_allocator = 16;
  TCCState *saved_state = tcc_state;
  tcc_state = &dummy_state;
  int hoisted = ssa_opt_licm(ctx);
  tcc_state = saved_state;
  UT_ASSERT_EQ(hoisted, 3);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(3))), 1);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(4))), 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(5))), 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(6))), 0);

  licm_free_ctx(ctx);
  return 0;
}

/* 19. Call-crossing register cost (`896_licm_promoted.c`):
 *     - Case A (`promoted_call`): `t3 = P1 + 17; t4 = t3 >> 2` is the sole
 *       reader of `P1`, so hoisting replaces `P1` across the call (net cost 0) -> HOISTS!
 *     - Case B (`retained_source`): `t3 = P1 >> 2` while `P1` is ALSO read in
 *       `t5 = t4 + P1` across the call (net cost +1 for single-use op) -> STAYS! */
UT_TEST(test_ssa_licm_call_crossing_retains_shared_source_hoists_sole_reader)
{
  /* Case A: sole reader of P1 -> hoists both ops across call. */
  {
    ssa_ctx sc = ssa_ctx_new(4, 10);
    TCCIRState *ir = sc.ir;

    licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(2));
    licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(10), licm_imm(UT_GE), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(3), licm_param(1), licm_imm(17));
    licm_add_raw(ir, TCCIR_OP_SHR, licm_tmp(4), licm_tmp(3), licm_imm(2));
    licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(5), licm_tmp(2), licm_tmp(4));
    licm_add_raw(ir, TCCIR_OP_FUNCCALLVOID, UTB_NONE, licm_param(0), licm_imm(0));
    licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(6), licm_tmp(1), licm_imm(1));
    licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(6), licm_param(2));
    licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(7), UTB_NONE);

    IRSSAOptCtx *ctx = licm_make_ctx(ir, 10, 3);
    int p_hdr[2] = {0, 1};
    int32_t v_i[2] = {licm_tvr(0), licm_tvr(6)};
    int32_t v_s[2] = {licm_tvr(0), licm_tvr(5)};
    licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
    licm_add_phi(ctx->ssa, 1, licm_tvr(2), v_s, p_hdr, 2);
    licm_add_phi(ctx->ssa, 2, licm_tvr(7), v_s, p_hdr, 2);
    tcc_ir_ssa_opt_rebuild(ctx);

    int hoisted = ssa_opt_licm(ctx);
    UT_ASSERT_EQ(hoisted, 2);
    UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
    UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(4))), 0);
    licm_free_ctx(ctx);
  }

  /* Case B: P1 retained in loop alongside call -> single-use `P1 >> 2` stays! */
  {
    ssa_ctx sc = ssa_ctx_new(4, 10);
    TCCIRState *ir = sc.ir;

    licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(2));
    licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(10), licm_imm(UT_GE), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_SHR, licm_tmp(3), licm_param(1), licm_imm(2));
    licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(4), licm_tmp(2), licm_tmp(3));
    licm_add_raw(ir, TCCIR_OP_FUNCCALLVOID, UTB_NONE, licm_param(0), licm_imm(0));
    licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(5), licm_tmp(4), licm_param(1));
    licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(6), licm_tmp(1), licm_imm(1));
    licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(6), licm_param(2));
    licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
    licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(7), UTB_NONE);

    IRSSAOptCtx *ctx = licm_make_ctx(ir, 10, 3);
    int p_hdr[2] = {0, 1};
    int32_t v_i[2] = {licm_tvr(0), licm_tvr(6)};
    int32_t v_s[2] = {licm_tvr(0), licm_tvr(5)};
    licm_add_phi(ctx->ssa, 1, licm_tvr(1), v_i, p_hdr, 2);
    licm_add_phi(ctx->ssa, 1, licm_tvr(2), v_s, p_hdr, 2);
    licm_add_phi(ctx->ssa, 2, licm_tvr(7), v_s, p_hdr, 2);
    tcc_ir_ssa_opt_rebuild(ctx);

    int hoisted = ssa_opt_licm(ctx);
    UT_ASSERT_EQ(hoisted, 0);
    UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(3))), 1);
    licm_free_ctx(ctx);
  }
  return 0;
}

/* 20. Guarded preheader SSA repair (`loop_shapes_s13.c :: f9`):
 *     When `ssa_edit_guard_preheader` adds a zero-trip edge `open_ph -> exit_blk`
 *     bypassing `actual_hdr`, any header PHI (`t1`) read downstream of `exit_blk`
 *     (without an existing PHI in `exit_blk`, because `actual_hdr` previously
 *     dominated all predecessors of `exit_blk`) MUST be repaired so dominance
 *     holds (`ssa_edit_check(ctx) == 0`)! */
UT_TEST(test_ssa_licm_guard_preheader_repairs_downstream_header_phi_uses)
{
  ssa_ctx sc = ssa_ctx_new(4, 12);
  TCCIRState *ir = sc.ir;

  IROperand base_ptr = licm_param(0);
  base_ptr.aux |= IROP_AUX_ALIAS_PTR;

  /* B0 (0): t0 = 0
   * B1 (1..2, header): CMP t1, P1; JUMPIF >= B4 (9)
   * B2 (3..5): t2 <- P0 [LOAD_INDEXED #1, #2]; CMP t2, #28; JUMPIF <= B3 (7)
   * B2b (6): JUMP B4 (9)
   * B3 (7..8, latch): t3 = t1 + 1; JUMP B1 (1)
   * B4 (9, exit_blk): JUMP B5 (10)
   * B5 (10, downstream): RETURNVALUE t1  (direct use of header PHI t1!) */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(1), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(9), licm_imm(UT_GE), UTB_NONE);
  licm_add_slot3(ir, TCCIR_OP_LOAD_INDEXED, licm_tmp(2), base_ptr, licm_imm(1), licm_imm(2));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(2), licm_imm(28));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(7), licm_imm(UT_LT), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_JUMP, licm_imm(9), UTB_NONE, UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(3), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_JUMP, licm_imm(1), UTB_NONE, UTB_NONE);
  ir->compact_instructions[9].is_jump_target = 1;
  licm_add_raw(ir, TCCIR_OP_JUMP, licm_imm(10), UTB_NONE, UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(1), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 8, 2);
  int hdr_blk = ctx->cfg->instr_to_block[1];
  int latch_blk = ctx->cfg->instr_to_block[7];
  int p_hdr[2] = {0, latch_blk};
  int32_t v_i[2] = {licm_tvr(0), licm_tvr(3)};
  licm_add_phi(ctx->ssa, hdr_blk, licm_tvr(1), v_i, p_hdr, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT_EQ(hoisted, 1);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(2))), 0);

  licm_free_ctx(ctx);
  return 0;
}

/* 21. Rotated empty-JUMP header followed by single-pred bare test
 *     (`bug_licm_field_ptr_zero_trip.c :: count_until`):
 *     After `ssa:rotate`, the rotated loop's header block holds the loop PHIs
 *     and a bare `JUMP` to a single-pred test block (`CMP i, stop; JUMPIF == exit`).
 *     `ssa:licm` must recognize the two-block header test, emit the zero-trip
 *     guard copy in the preheader, and hoist `[P0 + 24]` out of the loop! */
UT_TEST(test_ssa_licm_rotated_empty_jmp_header_guards_field_ptr_load)
{
  ssa_ctx sc = ssa_ctx_new(4, 14);
  TCCIRState *ir = sc.ir;

  IROperand base_ptr = licm_param(0);
  base_ptr.aux |= IROP_AUX_ALIAS_PTR;

  /* B0 (0..2): t0 = 0; CMP t0, P1; JUMPIF >= exit (13)
   * B1 (3, rotated header with PHIs t1, t2): JUMP B2 (4)
   * B2 (4..5, single-pred bare test): CMP t1, P2; JUMPIF == exit (13)
   * B3 (6..9, body): t3 <- P0 [LOAD_INDEXED #6, #2]; t4 <- t3 [LOAD_INDEXED t1, #2];
   *                  t5 = t2 + t4; t6 = t1 + 1
   * B3..latch (10..12): CMP t6, P1; JUMPIF < B1 (3); JUMP exit (13)
   * B_exit (13): RETURNVALUE t7 */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(13), licm_imm(UT_GE), UTB_NONE);
  ir->compact_instructions[3].is_jump_target = 1;
  licm_add_raw(ir, TCCIR_OP_JUMP, licm_imm(4), UTB_NONE, UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(1), licm_param(2));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(13), licm_imm(UT_EQ), UTB_NONE);
  licm_add_slot3(ir, TCCIR_OP_LOAD_INDEXED, licm_tmp(3), base_ptr, licm_imm(6), licm_imm(2));
  licm_add_slot3(ir, TCCIR_OP_LOAD_INDEXED, licm_tmp(4), licm_tmp(3), licm_tmp(1), licm_imm(2));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(5), licm_tmp(2), licm_tmp(4));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(6), licm_tmp(1), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(6), licm_param(1));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_JUMP, licm_imm(13), UTB_NONE, UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(7), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 10, 3);
  int hdr_blk = ctx->cfg->instr_to_block[3];
  int test_blk = ctx->cfg->instr_to_block[4];
  int latch_blk = ctx->cfg->instr_to_block[11];
  int latch_exit_blk = ctx->cfg->instr_to_block[12];
  int exit_blk = ctx->cfg->instr_to_block[13];
  int p_hdr[2] = {0, latch_blk};
  int32_t v_i[2] = {licm_tvr(0), licm_tvr(6)};
  int32_t v_s[2] = {licm_tvr(0), licm_tvr(5)};
  licm_add_phi(ctx->ssa, hdr_blk, licm_tvr(1), v_i, p_hdr, 2);
  licm_add_phi(ctx->ssa, hdr_blk, licm_tvr(2), v_s, p_hdr, 2);
  int p_exit[3] = {0, test_blk, latch_exit_blk};
  int32_t v_exit[3] = {licm_tvr(0), licm_tvr(2), licm_tvr(5)};
  licm_add_phi(ctx->ssa, exit_blk, licm_tvr(7), v_exit, p_exit, 3);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT_EQ(hoisted, 1);
  UT_ASSERT_EQ(ssa_edit_check(ctx), 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(3))), 0);

  licm_free_ctx(ctx);
  return 0;
}

/* 22. Trapping division in a post-diamond block after a call in an earlier
 *     in-loop block (`pr38819.c`):
 *     `B1` calls `foo()` (which may `exit(0)` / `longjmp`), branches across a
 *     diamond `B1 -> B2 -> B3`, and `B3` (which dominates the latch!) executes
 *     `P1 % P2`.  `P1 % P2` MUST NOT hoist above `foo()`! */
UT_TEST(test_ssa_licm_div_after_call_in_earlier_loop_block_not_hoisted)
{
  ssa_ctx sc = ssa_ctx_new(4, 14);
  TCCIRState *ir = sc.ir;

  /* B0 (0..2): t0 = 0; CMP t0, P3; JUMPIF >= exit (12)
   * B1 (3..5, header): CALL P0; CMP P1, #8; JUMPIF != B3 (7)
   * B2 (6): t3 = t1 + 1
   * B3 (7..11, latch): t4 = P1 % P2; t5 = t2 + t4; t6 = t7 + 1; CMP t6, P3; JUMPIF < B1 (3)
   * B_exit (12): RETURNVALUE t8 */
  licm_add_raw(ir, TCCIR_OP_ASSIGN, licm_tmp(0), licm_imm(0), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(0), licm_param(3));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(12), licm_imm(UT_GE), UTB_NONE);
  ir->compact_instructions[3].is_jump_target = 1;
  licm_add_raw(ir, TCCIR_OP_FUNCCALLVOID, UTB_NONE, licm_param(0), licm_imm(0));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_param(1), licm_imm(8));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(7), licm_imm(UT_NE), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(3), licm_tmp(1), licm_imm(1));
  ir->compact_instructions[7].is_jump_target = 1;
  licm_add_raw(ir, TCCIR_OP_IMOD, licm_tmp(4), licm_param(1), licm_param(2));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(5), licm_tmp(2), licm_tmp(4));
  licm_add_raw(ir, TCCIR_OP_ADD, licm_tmp(6), licm_tmp(7), licm_imm(1));
  licm_add_raw(ir, TCCIR_OP_CMP, UTB_NONE, licm_tmp(6), licm_param(3));
  licm_add_raw(ir, TCCIR_OP_JUMPIF, licm_imm(3), licm_imm(UT_LT), UTB_NONE);
  licm_add_raw(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, licm_tmp(8), UTB_NONE);

  IRSSAOptCtx *ctx = licm_make_ctx(ir, 10, 4);
  int hdr_blk = ctx->cfg->instr_to_block[3];
  int arm_blk = ctx->cfg->instr_to_block[6];
  int latch_blk = ctx->cfg->instr_to_block[7];
  int exit_blk = ctx->cfg->instr_to_block[12];
  int p_hdr[2] = {0, latch_blk};
  int32_t v_i[2] = {licm_tvr(0), licm_tvr(6)};
  int32_t v_s[2] = {licm_tvr(0), licm_tvr(5)};
  licm_add_phi(ctx->ssa, hdr_blk, licm_tvr(1), v_i, p_hdr, 2);
  licm_add_phi(ctx->ssa, hdr_blk, licm_tvr(2), v_s, p_hdr, 2);
  int p_join[2] = {hdr_blk, arm_blk};
  int32_t v_join[2] = {licm_tvr(1), licm_tvr(3)};
  licm_add_phi(ctx->ssa, latch_blk, licm_tvr(7), v_join, p_join, 2);
  licm_add_phi(ctx->ssa, exit_blk, licm_tvr(8), v_s, p_hdr, 2);
  tcc_ir_ssa_opt_rebuild(ctx);

  int hoisted = ssa_opt_licm(ctx);
  UT_ASSERT_EQ(hoisted, 0);
  UT_ASSERT_EQ(licm_block_in_any_loop(ctx->cfg, licm_def_block(ctx, licm_tvr(4))), 1);

  licm_free_ctx(ctx);
  return 0;
}

UT_COVERS("ssa:licm");

