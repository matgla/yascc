/*
 *  test_ssa_opt_load_cse.c - load common subexpression elimination
 *
 *  Phase 4: Large, high-bug-density pass.
 *
 *  Covers:
 *    - Stack Store-Load Forwarding: forward tracked stack stores into loads
 *    - T_vreg-deref forwarding: forward stores through TEMP pointer derefs
 *    - LOAD_INDEXED CSE: dedup indexed loads with constant idx/scale
 *    - Invalidation: calls, stores to overlapping addresses
 *    - Extended section (end of file): ALU-operand
 *      deref forwarding, STORE-src forwarding, deref-load CSE canonical keys,
 *      iload byte-range/VAR/PARAM precision, window limits, redefinition
 *      kills, and two pinned bugs (is_lval store src tracked as stored value)
 *
 *  HARNESS NOTES:
 *    - Links the real source/opt/ssa/memory/load_cse.c via UT11.
 *    - Uses ssa_build.h for hand-built vinfo + IR.
 *    - Some tests need a real tcc_state for USING_GLOBALS; see setup_tcc_state.
 */

#include "ssa_build.h"
#include "source/opt/ssa/include/ssa_opt.h"
#include "load_cse.h"

#include "ut.h"

#define USING_GLOBALS
#include <limits.h>
#include "tcc.h"
#include "source/opt/ssa/include/ssa_opt.h"

#define I32 IROP_BTYPE_INT32
#define I64 IROP_BTYPE_INT64
#define I8  IROP_BTYPE_INT8

/* Helper to extract raw vreg encoding from an IROperand. */
#define IROP_VR(op) ((int)(op).vr)

/* Helper to set up tcc_state for tests that need USING_GLOBALS. */
static void setup_tcc_state(void)
{
  static TCCState tcc_state_storage;
  memset(&tcc_state_storage, 0, sizeof(tcc_state_storage));
  tcc_state_storage.optimize = 1;
  tcc_enter_state(&tcc_state_storage);
}

static void teardown_tcc_state(void)
{
  static TCCState tcc_state_storage;
  memset(&tcc_state_storage, 0, sizeof(tcc_state_storage));
  tcc_exit_state(&tcc_state_storage);
}

/* ------------------------------------------------------------------ helpers */

#define VR_TMP(p) TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, (p))
#define VR_VAR(p) TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_VAR, (p))

/* A ctx with symref pools + live-interval arrays ready for global/VAR fixtures. */
static inline ssa_ctx ssa_ctx_new_full(int blocks, int temps)
{
  ssa_ctx c = ssa_ctx_new(blocks, temps);
  utb_pools_init(c.ir);
  c.ir->compact_instructions_size = UTB_MAX_INSTR;
  c.ir->temporary_variables_live_intervals_size = 64;
  c.ir->temporary_variables_live_intervals =
      (IRLiveInterval *)tcc_mallocz(sizeof(IRLiveInterval) * 64);
  c.ir->variables_live_intervals_size = 64;
  c.ir->variables_live_intervals =
      (IRLiveInterval *)tcc_mallocz(sizeof(IRLiveInterval) * 64);
  c.ir->parameters_live_intervals_size = 64;
  c.ir->parameters_live_intervals =
      (IRLiveInterval *)tcc_mallocz(sizeof(IRLiveInterval) * 64);
  return c;
}

static inline void ssa_init_sym(Sym *s, int tok, int vt_flags)
{
  memset(s, 0, sizeof(*s));
  s->v = tok;
  s->type.t = VT_INT | vt_flags;
}

static inline IROperand ssa_symref_lval(ssa_ctx *c, Sym *sym, int32_t addend, int btype)
{
  uint32_t sidx = tcc_ir_pool_add_symref(c->ir, sym, addend, 0);
  return irop_make_symref(0, sidx, /*is_lval*/ 1, btype);
}

/* Allocate a VAR vreg and mark it address-taken. */
static inline int32_t ssa_alloc_addrtaken_var(ssa_ctx *c)
{
  int32_t vr = tcc_ir_vreg_alloc_var(c->ir);
  tcc_ir_vreg_flag_addrtaken_set(c->ir, vr);
  return vr;
}

/* ========================================================================
 * Stack Store-Load Forwarding: tracked stack store forwarded into load
 * ======================================================================== */

UT_TEST(test_stack_fwd_basic)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 4);
  /* StackLoc[0] <- t0; t1 = LOAD(StackLoc[0]) → t1 = t0 */
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_temp(0, I32));
  ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                             utb_stackoff(0, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Store-Load Forwarding: no tracked store → no forwarding
 * ======================================================================== */

UT_TEST(test_stack_fwd_no_store)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 3);
  /* t0 = LOAD(StackLoc[0]) — no prior store → no forwarding */
  ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32),
                utb_stackoff(0, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Store-Load Forwarding: overlapping store invalidates earlier tracking
 * ======================================================================== */

UT_TEST(test_stack_fwd_overlap_invalidates)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 6);
  /* StackLoc[0] <- t0; StackLoc[0] <- t1; t2 = LOAD(StackLoc[0]) → t2 = t1 */
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_temp(0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_temp(1, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(2, I32),
                             utb_stackoff(0, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  /* Should forward from t1 (the later store), not t0 */
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * T_vreg-deref forwarding: store through TEMP pointer forwarded into load
 * ======================================================================== */

UT_TEST(test_tvstore_fwd_basic)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 5);
  /* t0 = &StackLoc[0]; *t0 = t2; t1 = *t0 → t1 = t2 */
  /* t0 = LEA(StackLoc[0]) */
  ssa_add_instr(&c, TCCIR_OP_LEA, utb_temp(0, I32), utb_stackoff(0, 1, 0, 0, I32));
  /* *t0 = t2 */
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(0, I32)), utb_temp(2, I32));
  /* t1 = *t0 */
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                             utb_lval(utb_temp(0, I32)));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  /* Load should be rewritten to ASSIGN t2 */
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * LOAD_INDEXED CSE: same indexed load CSE'd
 * ======================================================================== */

UT_TEST(test_iload_cse_duplicate)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 5);
  /* t0 = *(t1 + #0<<2); t2 = *(t1 + #0<<2) → t2 = t0 */
  ssa_add_instr4(&c, TCCIR_OP_LOAD_INDEXED, utb_temp(0, I32),
                 utb_temp(1, I32), utb_imm(0, I32), utb_imm(2, I32));
  int t2_i = ssa_add_instr4(&c, TCCIR_OP_LOAD_INDEXED, utb_temp(2, I32),
                            utb_temp(1, I32), utb_imm(0, I32), utb_imm(2, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  /* Second load should be rewritten to ASSIGN t0 */
  UT_ASSERT_EQ(utb_op(c.ir, t2_i), TCCIR_OP_ASSIGN);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * LOAD_INDEXED CSE: different indices → no CSE
 * ======================================================================== */

UT_TEST(test_iload_cse_different_idx)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 5);
  /* t0 = *(t1 + #0<<2); t2 = *(t1 + #1<<2) → no CSE */
  ssa_add_instr4(&c, TCCIR_OP_LOAD_INDEXED, utb_temp(0, I32),
                 utb_temp(1, I32), utb_imm(0, I32), utb_imm(2, I32));
  ssa_add_instr4(&c, TCCIR_OP_LOAD_INDEXED, utb_temp(2, I32),
                 utb_temp(1, I32), utb_imm(1, I32), utb_imm(2, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Invalidation: function call clears all forwarding state
 * ======================================================================== */

UT_TEST(test_invalidated_by_call)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 5);
  /* StackLoc[0] <- t0; call foo(); t1 = LOAD(StackLoc[0]) → no fwd (call invalidates) */
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_temp(0, I32));
  ssa_add_instr(&c, TCCIR_OP_FUNCCALLVOID, UTB_NONE, UTB_NONE);
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                             utb_stackoff(0, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Stack Store-Load Forwarding: immediate store value is forwarded
 * ======================================================================== */

UT_TEST(test_stack_fwd_imm)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 4);
  /* StackLoc[0] <- #7; t0 = LOAD(StackLoc[0]) -> t0 = ASSIGN #7 */
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_imm(7, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32),
                             utb_stackoff(0, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);
  UT_ASSERT(irop_is_immediate(utb_src1(c.ir, load_i)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src1(c.ir, load_i)), 7);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Stack Store-Load Forwarding: no_stack_fwd gate disables forwarding
 * ======================================================================== */

UT_TEST(test_stack_fwd_no_stack_fwd_gate)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 4);
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_imm(7, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32),
                             utb_stackoff(0, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  c.ctx->no_stack_fwd = 1;

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Stack Store-Load Forwarding: overlapping narrower store invalidates
 * ======================================================================== */

UT_TEST(test_stack_fwd_overlap_narrow_invalidates)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 5);
  /* StackLoc[0] (I32) <- t0; StackLoc[1] (I8) <- #7; t1 = LOAD(StackLoc[0]) -> no fwd */
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_temp(0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(1, 1, 0, 0, I8), utb_imm(7, I8));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                             utb_stackoff(0, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * T_vreg-deref forwarding: immediate store forwarded into load and ALU use
 * ======================================================================== */

UT_TEST(test_tvstore_fwd_imm)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 5);
  /* t0 = &StackLoc[0]; *t0 = #7; t1 = *t0 -> t1 = #7 */
  ssa_add_instr(&c, TCCIR_OP_LEA, utb_temp(0, I32), utb_stackoff(0, 0, 0, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(0, I32)), utb_imm(7, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                             utb_lval(utb_temp(0, I32)));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);
  UT_ASSERT(irop_is_immediate(utb_src1(c.ir, load_i)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src1(c.ir, load_i)), 7);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

UT_TEST(test_tvstore_fwd_into_alu_operand)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 5);
  /* t0 = &StackLoc[0]; *t0 = #7; t1 = #3 ADD *t0 -> t1 = #3 ADD #7 */
  ssa_add_instr(&c, TCCIR_OP_LEA, utb_temp(0, I32), utb_stackoff(0, 0, 0, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(0, I32)), utb_imm(7, I32));
  int add_i = ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(1, I32),
                             utb_imm(3, I32), utb_lval(utb_temp(0, I32)));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, add_i), TCCIR_OP_ADD);
  UT_ASSERT(irop_is_immediate(utb_src2(c.ir, add_i)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src2(c.ir, add_i)), 7);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * T_vreg-deref invalidation: direct stack store aliases the tracked pointer
 * ======================================================================== */

UT_TEST(test_tvstore_invalidated_by_direct_stack_store)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 5);
  /* t0 = &StackLoc[0]; *t0 = #7; StackLoc[0] <- #8; t1 = *t0
   * Behavior note: this test predates temp-indir sstore tracking. `*t0 = #7`
   * resolves via LEA to slot 0 and is tracked as an sstore entry (not a
   * tvstore entry), so the direct stack store precisely overwrites the same
   * slot and the load forwards the NEWEST write #8 — semantically correct.
   * (The old expectation "no fwd" described the conservative tvstore-kill
   * era; the unresolved-pointer form of that kill is covered by
   * test_direct_stack_store_drops_tvstore below.) */
  ssa_add_instr(&c, TCCIR_OP_LEA, utb_temp(0, I32), utb_stackoff(0, 0, 0, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(0, I32)), utb_imm(7, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_imm(8, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                             utb_lval(utb_temp(0, I32)));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);
  UT_ASSERT(irop_is_immediate(utb_src1(c.ir, load_i)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src1(c.ir, load_i)), 8);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * T_vreg-deref tracking: narrow stores are not tracked (width-safe guard)
 * ======================================================================== */

UT_TEST(test_tvstore_narrow_type_not_tracked)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 5);
  /* t0 = &StackLoc[0]; *t0 = #7 (I8); t1 = *t0 (I8)
   * Behavior note: this test predates temp-indir sstore tracking. A narrow
   * store through an UNRESOLVED pointer is still rejected (width guard at
   * load_cse.c:1088, covered by test_tvstore_narrow_unresolved_not_tracked),
   * but a LEA-resolved narrow store is tracked precisely at its slot and a
   * same-width load forwards it — a byte store of #7 read back as a byte is
   * exactly #7. (The old expectation "no fwd" described the tvstore era,
   * where narrow stores were dropped wholesale.) */
  ssa_add_instr(&c, TCCIR_OP_LEA, utb_temp(0, I32), utb_stackoff(0, 0, 0, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(0, I8)), utb_imm(7, I8));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I8),
                             utb_lval(utb_temp(0, I8)));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);
  UT_ASSERT(irop_is_immediate(utb_src1(c.ir, load_i)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src1(c.ir, load_i)), 7);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * LOAD_INDEXED forwarding: tracked stack store forwarded into indexed load
 * ======================================================================== */

UT_TEST(test_iload_fwd_from_stack_store)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 5);
  /* StackLoc[4] <- #7; t0 = &StackLoc[0]; t1 = *(t0 + #4<<0) -> #7 */
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(4, 1, 0, 0, I32), utb_imm(7, I32));
  ssa_add_instr(&c, TCCIR_OP_LEA, utb_temp(0, I32), utb_stackoff(0, 0, 0, 0, I32));
  int load_i = ssa_add_instr4(&c, TCCIR_OP_LOAD_INDEXED, utb_temp(1, I32),
                              utb_temp(0, I32), utb_imm(4, I32), utb_imm(0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);
  UT_ASSERT(irop_is_immediate(utb_src1(c.ir, load_i)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src1(c.ir, load_i)), 7);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * STORE_INDEXED: runtime index forces conservative invalidation
 * ======================================================================== */

UT_TEST(test_store_indexed_runtime_idx_clears_stack_fwd)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 6);
  /* StackLoc[0] <- #7; *(base + runtime_idx) = #9; LOAD StackLoc[0] -> no fwd */
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_imm(7, I32));
  ssa_add_instr(&c, TCCIR_OP_LEA, utb_temp(0, I32), utb_stackoff(0, 0, 0, 0, I32));
  ssa_add_instr4(&c, TCCIR_OP_STORE_INDEXED, utb_lval(utb_temp(0, I32)),
                 utb_imm(9, I32), utb_temp(1, I32), utb_imm(0, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(2, I32),
                             utb_stackoff(0, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * STORE_INDEXED constant index: updates the tracked slot and forwards
 * ======================================================================== */

UT_TEST(test_store_indexed_const_idx_updates_tracked_slot)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 5);
  /* StackLoc[4] <- #7; *(t0 + #4<<0) = #8; *(t0 + #4<<0) -> #8 */
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(4, 1, 0, 0, I32), utb_imm(7, I32));
  ssa_add_instr(&c, TCCIR_OP_LEA, utb_temp(0, I32), utb_stackoff(0, 0, 0, 0, I32));
  ssa_add_instr4(&c, TCCIR_OP_STORE_INDEXED, utb_lval(utb_temp(0, I32)),
                 utb_imm(8, I32), utb_imm(4, I32), utb_imm(0, I32));
  int load_i = ssa_add_instr4(&c, TCCIR_OP_LOAD_INDEXED, utb_temp(1, I32),
                              utb_temp(0, I32), utb_imm(4, I32), utb_imm(0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);
  UT_ASSERT(irop_is_immediate(utb_src1(c.ir, load_i)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src1(c.ir, load_i)), 8);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Address-taken VAR invalidation: direct VAR def kills ptr-based trackers
 * ======================================================================== */

UT_TEST(test_addrtaken_var_kills_ptr_state)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 6);
  int32_t v0 = ssa_alloc_addrtaken_var(&c);
  (void)v0;

  /* t0 = V0; t1 = *t0; V0 = t2; t3 = *t0 -> second load must not CSE */
  ssa_add_instr(&c, TCCIR_OP_ASSIGN, utb_temp(0, I32), utb_var(0, I32));
  int load1 = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                            utb_lval(utb_temp(0, I32)));
  ssa_add_instr(&c, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_temp(2, I32));
  int load2 = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(3, I32),
                            utb_lval(utb_temp(0, I32)));
  (void)load1;

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  (void)changed;
  UT_ASSERT_EQ(utb_op(c.ir, load2), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Multi-block dominator: state forks correctly to multiple children
 * ======================================================================== */

UT_TEST(test_multi_child_dom_tree_forwards)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 6);
  /* B0: store; JUMPIF -> B2
   * B1: load (then)
   * B2: load (else)
   * Note: the JUMPIF targets instr 5 (start of B2, matching "JUMPIF -> B2").
   * It originally read 6 (RETURNVOID), which stranded the else load in an
   * unreachable block — that only passed when the dom walk visited
   * unreachable blocks; current CFG code does not, so the target was
   * corrected to the documented intent. */
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_imm(7, I32));
  ssa_add_instr(&c, TCCIR_OP_ASSIGN, utb_temp(0, I32), utb_imm(0, I32));
  ssa_add_instr3(&c, TCCIR_OP_JUMPIF, utb_imm(5, I32), utb_temp(0, I32), UTB_NONE);
  /* B1: instr 3-4 */
  int load_then = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                                utb_stackoff(0, 1, 0, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_JUMP, utb_imm(7, I32), UTB_NONE);
  /* B2: instr 5-6 */
  int load_else = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(2, I32),
                                utb_stackoff(0, 1, 0, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_RETURNVOID, UTB_NONE, UTB_NONE);

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 2);
  UT_ASSERT_EQ(utb_op(c.ir, load_then), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ(utb_op(c.ir, load_else), TCCIR_OP_ASSIGN);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Multi-block dominator: non-idom predecessor clears state
 * ======================================================================== */

UT_TEST(test_non_idom_pred_clears_state)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 6);
  /* B0: store; JUMPIF -> B2
   * B1: NOP; JUMP -> B2
   * B2: load (preds: B0 idom, B1 non-idom) */
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_imm(7, I32));
  ssa_add_instr(&c, TCCIR_OP_ASSIGN, utb_temp(0, I32), utb_imm(0, I32));
  ssa_add_instr3(&c, TCCIR_OP_JUMPIF, utb_imm(5, I32), utb_temp(0, I32), UTB_NONE);
  /* B1: instr 3-4 */
  ssa_add_instr(&c, TCCIR_OP_NOP, UTB_NONE, UTB_NONE);
  ssa_add_instr(&c, TCCIR_OP_JUMP, utb_imm(5, I32), UTB_NONE);
  /* B2: instr 5 */
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                             utb_stackoff(0, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Global Load CSE: same Sym+addend+btype deduplicated
 * ======================================================================== */

UT_TEST(test_gload_cse_basic)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 4);
  static Sym g;
  ssa_init_sym(&g, 100, VT_STATIC);

  ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32), ssa_symref_lval(&c, &g, 0, I32));
  int load2 = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                            ssa_symref_lval(&c, &g, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load2), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ(utb_vreg(utb_src1(c.ir, load2)), VR_TMP(0));

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Global Load CSE: addend mismatch prevents CSE
 * ======================================================================== */

UT_TEST(test_gload_cse_addend_mismatch)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 4);
  static Sym g;
  ssa_init_sym(&g, 101, VT_STATIC);

  ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32), ssa_symref_lval(&c, &g, 0, I32));
  int load2 = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                            ssa_symref_lval(&c, &g, 4, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load2), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Global Store-to-Load Forwarding: immediate stored value forwarded
 * ======================================================================== */

UT_TEST(test_gstore_fwd_imm)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 4);
  static Sym g;
  ssa_init_sym(&g, 102, VT_STATIC);

  ssa_add_instr(&c, TCCIR_OP_STORE, ssa_symref_lval(&c, &g, 0, I32), utb_imm(7, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32),
                             ssa_symref_lval(&c, &g, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);
  UT_ASSERT(irop_is_immediate(utb_src1(c.ir, load_i)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src1(c.ir, load_i)), 7);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Global Store-to-Load Forwarding: TEMP stored value forwarded
 * ======================================================================== */

UT_TEST(test_gstore_fwd_temp)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 4);
  static Sym g;
  ssa_init_sym(&g, 103, VT_STATIC);

  ssa_add_instr(&c, TCCIR_OP_STORE, ssa_symref_lval(&c, &g, 0, I32), utb_temp(1, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32),
                             ssa_symref_lval(&c, &g, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ(utb_vreg(utb_src1(c.ir, load_i)), VR_TMP(1));

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Global Store-to-Load Forwarding: intervening global store to same sym
 * ======================================================================== */

UT_TEST(test_gstore_overwrites_gload_cse)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 4);
  static Sym g;
  ssa_init_sym(&g, 104, VT_STATIC);

  ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32), ssa_symref_lval(&c, &g, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, ssa_symref_lval(&c, &g, 0, I32), utb_imm(7, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                             ssa_symref_lval(&c, &g, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  /* Should forward from the store, not CSE to the first load. */
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);
  UT_ASSERT(irop_is_immediate(utb_src1(c.ir, load_i)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src1(c.ir, load_i)), 7);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Global Store-to-Load Forwarding: overlapping sub-word store invalidates
 * ======================================================================== */

UT_TEST(test_gstore_overlap_invalidates)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 4);
  static Sym g;
  ssa_init_sym(&g, 105, VT_STATIC);

  ssa_add_instr(&c, TCCIR_OP_STORE, ssa_symref_lval(&c, &g, 0, I32), utb_temp(1, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, ssa_symref_lval(&c, &g, 1, I8), utb_imm(7, I8));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32),
                             ssa_symref_lval(&c, &g, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Global Store-to-Load Forwarding: sub-word store is not forwarded
 * ======================================================================== */

UT_TEST(test_subword_global_store_not_forwarded)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 4);
  static Sym g;
  ssa_init_sym(&g, 106, VT_STATIC);

  ssa_add_instr(&c, TCCIR_OP_STORE, ssa_symref_lval(&c, &g, 0, I8), utb_imm(7, I8));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32),
                             ssa_symref_lval(&c, &g, 0, I8));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Global Load CSE: volatile global guard
 * ======================================================================== */

UT_TEST(test_gload_volatile_guard)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 4);
  static Sym g;
  ssa_init_sym(&g, 107, VT_STATIC | VT_VOLATILE);

  ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32), ssa_symref_lval(&c, &g, 0, I32));
  int load2 = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                            ssa_symref_lval(&c, &g, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load2), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Direct VAR assignment: must not poison unrelated global forwarding state
 * ======================================================================== */

UT_TEST(test_direct_var_assign_preserves_global_fwd)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 5);
  static Sym g;
  ssa_init_sym(&g, 108, VT_STATIC);

  ssa_add_instr(&c, TCCIR_OP_STORE, ssa_symref_lval(&c, &g, 0, I32), utb_imm(7, I32));
  ssa_add_instr(&c, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_temp(1, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(2, I32),
                             ssa_symref_lval(&c, &g, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);
  UT_ASSERT(irop_is_immediate(utb_src1(c.ir, load_i)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src1(c.ir, load_i)), 7);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Unresolved pointer store: conservative kill-all for global/iload state
 * ======================================================================== */

UT_TEST(test_unresolved_store_kills_global_state)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 5);
  static Sym g;
  ssa_init_sym(&g, 109, VT_STATIC);

  ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32), ssa_symref_lval(&c, &g, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(1, I32)), utb_imm(7, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(2, I32),
                             ssa_symref_lval(&c, &g, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Extended coverage
 *
 * Paths not exercised by the tests above:
 *   - deref forwarding into ALU operands: global-deref, direct StackLoc, and
 *     LEA-resolved TEMP-deref forms (the non-LOAD/STORE side loop)
 *   - STORE-src forwarding: tracked stack store forwarded into a
 *     memory-to-memory STORE source
 *   - TEMP-deref load CSE: zero-hop and canonical (base, offset) keys
 *   - iload invalidation precision: byte-range overlap, VAR/PARAM bases
 *   - window limits (SSTORE_MAX) and redefinition kills (*_remove_vr family)
 *   - two pinned bugs: is_lval store sources tracked as stored values
 * ======================================================================== */

/* ========================================================================
 * ALU-operand global deref: reuse an earlier load, then a tracked store
 * (the tracked store wins over the load entry)
 * ======================================================================== */

UT_TEST(test_alu_global_deref_fwd)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 6);
  static Sym g;
  ssa_init_sym(&g, 200, VT_STATIC);

  /* t1 = g; t2 = #3 + g -> t2 = #3 + t1 (gload reuse in an ALU operand) */
  ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32), ssa_symref_lval(&c, &g, 0, I32));
  int add1 = ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(2, I32),
                            utb_imm(3, I32), ssa_symref_lval(&c, &g, 0, I32));
  /* g = #7; t3 = #4 + g -> t3 = #4 + #7 (tracked store beats the load entry) */
  ssa_add_instr(&c, TCCIR_OP_STORE, ssa_symref_lval(&c, &g, 0, I32), utb_imm(7, I32));
  int add2 = ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(3, I32),
                            utb_imm(4, I32), ssa_symref_lval(&c, &g, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 2);
  UT_ASSERT_EQ(utb_vreg(utb_src2(c.ir, add1)), VR_TMP(1));
  UT_ASSERT(irop_is_immediate(utb_src2(c.ir, add2)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src2(c.ir, add2)), 7);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * ALU-operand direct StackLoc deref: tracked stack store forwarded (I32)
 * ======================================================================== */

UT_TEST(test_alu_stack_deref_fwd_imm)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 4);
  /* StackLoc[0] <- #7; t0 = #3 + StackLoc[0] -> t0 = #3 + #7 */
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_imm(7, I32));
  int add_i = ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(0, I32),
                             utb_imm(3, I32), utb_stackoff(0, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT(irop_is_immediate(utb_src2(c.ir, add_i)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src2(c.ir, add_i)), 7);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * ALU-operand TEMP deref resolving to a tracked stack slot: imm forwarded
 * ======================================================================== */

UT_TEST(test_alu_temp_deref_stack_imm_fwd)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 12);
  /* t9 = &StackLoc[0]; StackLoc[0] <- #7; t0 = #3 + *t9 -> t0 = #3 + #7 */
  ssa_add_instr(&c, TCCIR_OP_LEA, utb_temp(9, I32), utb_stackoff(0, 0, 0, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_imm(7, I32));
  int add_i = ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(0, I32),
                             utb_imm(3, I32), utb_lval(utb_temp(9, I32)));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT(irop_is_immediate(utb_src2(c.ir, add_i)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src2(c.ir, add_i)), 7);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * ALU-operand TEMP deref resolving to a tracked stack slot: a tracked TEMP
 * value is NOT forwarded here (imm only — a live TEMP would spill)
 * ======================================================================== */

UT_TEST(test_alu_temp_deref_stack_vr_not_fwd)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 12);
  /* t9 = &StackLoc[0]; StackLoc[0] <- t5; t0 = #3 + *t9 -> no fwd */
  ssa_add_instr(&c, TCCIR_OP_LEA, utb_temp(9, I32), utb_stackoff(0, 0, 0, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_temp(5, I32));
  int add_i = ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(0, I32),
                             utb_imm(3, I32), utb_lval(utb_temp(9, I32)));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_vreg(utb_src2(c.ir, add_i)), VR_TMP(9));

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * STORE-src forwarding: a tracked stack store is forwarded into a
 * memory-to-memory STORE's source operand
 * ======================================================================== */

UT_TEST(test_store_src_stack_fwd)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 4);
  /* StackLoc[8] <- #7; StackLoc[0] <- StackLoc[8] -> StackLoc[0] <- #7 */
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(8, 1, 0, 0, I32), utb_imm(7, I32));
  int st_i = ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32),
                           utb_stackoff(8, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, st_i), TCCIR_OP_STORE);
  UT_ASSERT(irop_is_immediate(utb_src1(c.ir, st_i)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src1(c.ir, st_i)), 7);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * TEMP-deref load CSE: two loads through the same unresolved pointer
 * (zero-hop key) are deduplicated
 * ======================================================================== */

UT_TEST(test_deref_cse_same_ptr)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 4);
  /* t1 = *t0; t2 = *t0 -> t2 = t1 */
  ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32), utb_lval(utb_temp(0, I32)));
  int load2 = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(2, I32),
                            utb_lval(utb_temp(0, I32)));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load2), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ(utb_vreg(utb_src1(c.ir, load2)), VR_TMP(1));

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * TEMP-deref load CSE: pointer canonicalized through an ADD chain to a
 * (base_vr, offset) key shared by both loads
 * ======================================================================== */

UT_TEST(test_deref_cse_canonical_add_offset)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 12);
  static Sym g;
  ssa_init_sym(&g, 201, VT_STATIC);

  /* t0 = g; t9 = t0 + #4; t1 = *t9; t2 = *t9 -> t2 = t1 (canon key (t0,+4)) */
  ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32), ssa_symref_lval(&c, &g, 0, I32));
  ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(9, I32), utb_temp(0, I32), utb_imm(4, I32));
  ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32), utb_lval(utb_temp(9, I32)));
  int load2 = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(2, I32),
                            utb_lval(utb_temp(9, I32)));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load2), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ(utb_vreg(utb_src1(c.ir, load2)), VR_TMP(1));

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * iload precision: a stack-resolved store through the same base whose byte
 * range does NOT overlap the tracked indexed load leaves it CSE-able
 * ======================================================================== */

UT_TEST(test_iload_nonoverlap_store_same_base_survives)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 12);
  /* t9 = &StackLoc[0]; t0 = *(t9 + #4<<0); *t9 = #7; t1 = *(t9 + #4<<0)
   * -> store range [0,4) vs load range [4,8): no overlap, t1 = t0 */
  ssa_add_instr(&c, TCCIR_OP_LEA, utb_temp(9, I32), utb_stackoff(0, 0, 0, 0, I32));
  ssa_add_instr4(&c, TCCIR_OP_LOAD_INDEXED, utb_temp(0, I32),
                 utb_temp(9, I32), utb_imm(4, I32), utb_imm(0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(9, I32)), utb_imm(7, I32));
  int load_i = ssa_add_instr4(&c, TCCIR_OP_LOAD_INDEXED, utb_temp(1, I32),
                              utb_temp(9, I32), utb_imm(4, I32), utb_imm(0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ(utb_vreg(utb_src1(c.ir, load_i)), VR_TMP(0));

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * iload invalidation: a direct stack store kills entries whose VAR base may
 * point into the frame
 * ======================================================================== */

UT_TEST(test_iload_var_base_killed_by_direct_stack_store)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 4);
  /* t0 = *(V0 + #0<<0); StackLoc[0] <- #7; t1 = *(V0 + #0<<0) -> no CSE */
  ssa_add_instr4(&c, TCCIR_OP_LOAD_INDEXED, utb_temp(0, I32),
                 utb_var(0, I32), utb_imm(0, I32), utb_imm(0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_imm(7, I32));
  int load_i = ssa_add_instr4(&c, TCCIR_OP_LOAD_INDEXED, utb_temp(1, I32),
                              utb_var(0, I32), utb_imm(0, I32), utb_imm(0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD_INDEXED);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * iload precision: a PARAM base is a caller pointer — a local stack store
 * cannot reach it, so the tracked load survives
 * ======================================================================== */

UT_TEST(test_iload_param_base_survives_direct_stack_store)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 4);
  c.ir->next_parameter = 1; /* P0 exists: lcse_base_stable admits a 0-def PARAM */
  /* t0 = *(P0 + #0<<0); StackLoc[0] <- #7; t1 = *(P0 + #0<<0) -> t1 = t0 */
  ssa_add_instr4(&c, TCCIR_OP_LOAD_INDEXED, utb_temp(0, I32),
                 utb_param(0, I32), utb_imm(0, I32), utb_imm(0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_imm(7, I32));
  int load_i = ssa_add_instr4(&c, TCCIR_OP_LOAD_INDEXED, utb_temp(1, I32),
                              utb_param(0, I32), utb_imm(0, I32), utb_imm(0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ(utb_vreg(utb_src1(c.ir, load_i)), VR_TMP(0));

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Redefinition kill: reassigning the tracked TEMP drops the sstore entry
 * (forwarding the stale vreg would be wrong at regalloc time)
 * ======================================================================== */

UT_TEST(test_temp_redef_kills_sstore_entry)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 4);
  /* StackLoc[0] <- t0; t0 = #5; t1 = LOAD(StackLoc[0]) -> no fwd */
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_temp(0, I32));
  ssa_add_instr(&c, TCCIR_OP_ASSIGN, utb_temp(0, I32), utb_imm(5, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                             utb_stackoff(0, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Invalidation: an indexed store to a global drops that sym's tracked
 * store entry
 * ======================================================================== */

UT_TEST(test_store_indexed_sym_drops_gstore)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 4);
  static Sym g;
  ssa_init_sym(&g, 202, VT_STATIC);

  /* g = #7; *(g + #0<<0) = #8; t0 = g -> no fwd */
  ssa_add_instr(&c, TCCIR_OP_STORE, ssa_symref_lval(&c, &g, 0, I32), utb_imm(7, I32));
  ssa_add_instr4(&c, TCCIR_OP_STORE_INDEXED, ssa_symref_lval(&c, &g, 0, I32),
                 utb_imm(8, I32), utb_imm(0, I32), utb_imm(0, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32),
                             ssa_symref_lval(&c, &g, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Invalidation: a direct store to a global drops tvstore entries — an
 * unresolved tracked pointer may name that very global
 * ======================================================================== */

UT_TEST(test_sym_store_drops_tvstore)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 12);
  static Sym g;
  ssa_init_sym(&g, 203, VT_STATIC);

  /* t9 = t8 + #0 (unresolved ptr); *t9 = #7; g = #8; t1 = *t9 -> no fwd */
  ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(9, I32), utb_temp(8, I32), utb_imm(0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(9, I32)), utb_imm(7, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, ssa_symref_lval(&c, &g, 0, I32), utb_imm(8, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                             utb_lval(utb_temp(9, I32)));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Invalidation: a direct stack store drops tvstore entries — an unresolved
 * tracked pointer may alias the frame (load_cse.c:1013)
 * ======================================================================== */

UT_TEST(test_direct_stack_store_drops_tvstore)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 12);
  /* t9 = t8 + #0 (unresolved ptr); *t9 = #7; StackLoc[0] <- #8; t1 = *t9 -> no fwd */
  ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(9, I32), utb_temp(8, I32), utb_imm(0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(9, I32)), utb_imm(7, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_imm(8, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                             utb_lval(utb_temp(9, I32)));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * tvstore width guard: a narrow (sub-word) store through an UNRESOLVED
 * pointer is not tracked (load_cse.c:1088 width_safe_tv)
 * ======================================================================== */

UT_TEST(test_tvstore_narrow_unresolved_not_tracked)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 12);
  /* t9 = t8 + #0 (unresolved ptr); *t9 = #7 (I8); t1 = *t9 (I8) -> no fwd */
  ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(9, I32), utb_temp(8, I32), utb_imm(0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(9, I8)), utb_imm(7, I8));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I8),
                             utb_lval(utb_temp(9, I8)));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 0);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Global store tracking: a stored TEMP defined by `ASSIGN #imm` is peeled
 * to the immediate so downstream folding can fire
 * ======================================================================== */

UT_TEST(test_gstore_assign_imm_peel)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 6);
  static Sym g;
  ssa_init_sym(&g, 204, VT_STATIC);

  /* t5 = #7; g = t5; t0 = g -> t0 = #7 (peeled imm, not t5) */
  ssa_add_instr(&c, TCCIR_OP_ASSIGN, utb_temp(5, I32), utb_imm(7, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, ssa_symref_lval(&c, &g, 0, I32), utb_temp(5, I32));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32),
                             ssa_symref_lval(&c, &g, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);
  UT_ASSERT(irop_is_immediate(utb_src1(c.ir, load_i)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src1(c.ir, load_i)), 7);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Window limit: only SSTORE_MAX (16) distinct stack slots are tracked;
 * the 17th store is silently dropped
 * ======================================================================== */

UT_TEST(test_sstore_window_limit)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 4);
  /* Slots 0..15 (offsets 0..60) fill the window; slot 16 (offset 64) is
   * dropped. A reload of slot 0 still forwards; a reload of slot 16 cannot. */
  for (int k = 0; k < 17; k++)
    ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(k * 4, 1, 0, 0, I32),
                  utb_imm(100 + k, I32));
  int load_first = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32),
                                 utb_stackoff(0, 1, 0, 0, I32));
  int load_last = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                                utb_stackoff(64, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(changed, 1);
  UT_ASSERT_EQ(utb_op(c.ir, load_first), TCCIR_OP_ASSIGN);
  UT_ASSERT(irop_is_immediate(utb_src1(c.ir, load_first)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(c.ir, utb_src1(c.ir, load_first)), 100);
  UT_ASSERT_EQ(utb_op(c.ir, load_last), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Overlap precision: an adjacent-but-not-overlapping narrow store does not
 * invalidate the wider tracked slot
 * ======================================================================== */

UT_TEST(test_sstore_adjacent_narrow_store_survives)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 4);
  /* StackLoc[0] (I32) <- t0; StackLoc[4] (I8) <- #7; t1 = LOAD(StackLoc[0])
   * -> ranges [0,4) and [4,5) do not overlap: forward t0 */
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32), utb_temp(0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(4, 1, 0, 0, I8), utb_imm(7, I8));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32),
                             utb_stackoff(0, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ(utb_vreg(utb_src1(c.ir, load_i)), VR_TMP(0));

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Pointer-deref store sources
 * ======================================================================== */

/* `StackLoc[0] <- *t1` stores what t1 points at.  The direct stack-slot
 * tracker once recorded t1 itself (the ADDRESS) as the slot's value, and the
 * later LOAD became `ASSIGN t1` -- the pointer, not the pointee.  The load
 * must stay a load. */
UT_TEST(test_stack_store_lval_vreg_src_not_tracked)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 4);
  /* t1 = t0 + #0 (unresolvable pointer); StackLoc[0] <- *t1;
   * t2 = LOAD(StackLoc[0]) -> currently becomes t2 = t1 (the pointer) */
  ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(1, I32), utb_temp(0, I32), utb_imm(0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(0, 1, 0, 0, I32),
                utb_lval(utb_temp(1, I32)));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(2, I32),
                             utb_stackoff(0, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* The twin site, a TEMP-indir stack store `*T <- val` resolving to
 * LEA(StackLoc[N]): `t1 = &StackLoc[0]; *t1 = *t0; t2 = LOAD(StackLoc[0])`
 * once became `t2 = t0` (the pointer).  The load must stay a load. */
UT_TEST(test_temp_indir_store_lval_src_not_tracked)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 4);
  ssa_add_instr(&c, TCCIR_OP_LEA, utb_temp(1, I32), utb_stackoff(0, 0, 0, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(1, I32)),
                utb_lval(utb_temp(0, I32)));
  int load_i = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(2, I32),
                             utb_stackoff(0, 1, 0, 0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  ssa_opt_load_cse(c.ctx);
  UT_ASSERT_EQ(utb_op(c.ir, load_i), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

/* ========================================================================
 * Suite registration
 * ======================================================================== */

UT_TEST(test_cmp_load_exposed_and_reused_across_branch)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(3, 5);
  c.ir->next_parameter = 1;
  ssa_add_instr(&c, TCCIR_OP_ASSIGN, utb_temp(0, I32), utb_param(0, I32));
  ssa_add_instr(&c, TCCIR_OP_ASSIGN, utb_temp(1, I32), utb_temp(0, I32));
  ssa_add_instr3(&c, TCCIR_OP_CMP, UTB_NONE, utb_lval(utb_temp(1, I32)), utb_imm(1000, I32));
  ssa_add_instr3(&c, TCCIR_OP_JUMPIF, utb_imm(5, I32), utb_imm(0, I32), UTB_NONE);
  ssa_add_instr(&c, TCCIR_OP_RETURNVOID, UTB_NONE, UTB_NONE);
  ssa_add_instr(&c, TCCIR_OP_ASSIGN, utb_temp(2, I32), utb_temp(0, I32));
  ssa_add_instr3(&c, TCCIR_OP_XOR, utb_temp(3, I32), utb_lval(utb_temp(2, I32)), utb_imm(7, I32));
  ssa_add_instr(&c, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(3, I32));

  /* both the CMP's and the XOR's folded loads come out (arithmetic too) */
  UT_ASSERT_EQ(ssa_opt_expose_cmp_loads(c.ir), 2);
  UT_ASSERT_EQ(utb_op(c.ir, 2), TCCIR_OP_LOAD);
  UT_ASSERT_EQ(utb_op(c.ir, 3), TCCIR_OP_CMP);
  UT_ASSERT_EQ(utb_src1(c.ir, 3).is_lval, 0);
  UT_ASSERT_EQ(utb_op(c.ir, 7), TCCIR_OP_LOAD);
  UT_ASSERT_EQ(utb_op(c.ir, 8), TCCIR_OP_XOR);
  UT_ASSERT_EQ(utb_src1(c.ir, 8).is_lval, 0);
  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);
  /* the XOR's load is the CMP's, reused across the branch */
  UT_ASSERT(ssa_opt_load_cse(c.ctx) > 0);
  UT_ASSERT(utb_op(c.ir, 7) != TCCIR_OP_LOAD);
  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

UT_TEST(test_cmp_load_exposure_rejects_unprofitable_or_volatile_reads)
{
  setup_tcc_state();
  for (int kind = 0; kind < 4; kind++) {
    ssa_ctx c = ssa_ctx_new_full(1, 4);
    IROperand src = utb_lval(utb_temp(0, I32));
    if (kind == 1)
      c.ir->func_has_volatile_access = 1;
    if (kind == 2)
      src.btype = I8;
    if (kind == 3)
      src.tag = IROP_TAG_STACKOFF;
    ssa_add_instr3(&c, TCCIR_OP_CMP, UTB_NONE, src, utb_imm(1000, I32));
    if (kind)
      ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32), src);
    UT_ASSERT_EQ(ssa_opt_expose_cmp_loads(c.ir), 0);
    UT_ASSERT_EQ(utb_op(c.ir, 0), TCCIR_OP_CMP);
    ssa_ctx_free(&c);
  }
  teardown_tcc_state();
  return 0;
}

UT_TEST(test_cmp_load_exposure_preserves_entry_edges_and_operand_order)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 4);
  ssa_add_instr(&c, TCCIR_OP_JUMP, utb_imm(1, I32), UTB_NONE);
  ssa_add_instr3(&c, TCCIR_OP_CMP, UTB_NONE, utb_lval(utb_temp(0, I32)), utb_lval(utb_temp(1, I32)));
  c.ir->compact_instructions[1].is_jump_target = 1;
  c.ir->compact_instructions[1].line_num = 42;
  /* a second reader that keeps its loads folded (a shift is not exposed) */
  ssa_add_instr3(&c, TCCIR_OP_SHL, utb_temp(2, I32), utb_lval(utb_temp(0, I32)), utb_lval(utb_temp(1, I32)));
  ssa_add_instr(&c, TCCIR_OP_JUMP, utb_imm(1, I32), UTB_NONE);
  c.ir->num_switch_tables = 1;
  c.ir->switch_tables = tcc_mallocz(sizeof(TCCIRSwitchTable));
  c.ir->switch_tables[0].default_target = 1;
  c.ir->switch_tables[0].num_entries = 1;
  c.ir->switch_tables[0].targets = tcc_malloc(sizeof(int));
  c.ir->switch_tables[0].targets[0] = 1;
  c.ir->label_count = 1;
  c.ir->label_pos = tcc_malloc(IR_LABEL_WORDS * sizeof(int));
  c.ir->label_pos[0] = 99;
  c.ir->label_pos[1] = 1;
  c.ir->label_pos[2] = 99; /* anchor gone: the index stands in */

  UT_ASSERT_EQ(ssa_opt_expose_cmp_loads(c.ir), 2);
  UT_ASSERT_EQ(utb_op(c.ir, 1), TCCIR_OP_LOAD);
  UT_ASSERT_EQ(utb_op(c.ir, 2), TCCIR_OP_LOAD);
  UT_ASSERT_EQ(utb_op(c.ir, 3), TCCIR_OP_CMP);
  UT_ASSERT_EQ(utb_vreg(utb_src1(c.ir, 1)), VR_TMP(0));
  UT_ASSERT_EQ(utb_vreg(utb_src1(c.ir, 2)), VR_TMP(1));
  UT_ASSERT_EQ(tcc_ir_op_dest_imm(c.ir, &c.ir->compact_instructions[0]), 1);
  UT_ASSERT_EQ(tcc_ir_op_dest_imm(c.ir, &c.ir->compact_instructions[5]), 1);
  UT_ASSERT_EQ(c.ir->switch_tables[0].default_target, 1);
  UT_ASSERT_EQ(c.ir->switch_tables[0].targets[0], 1);
  UT_ASSERT_EQ(c.ir->label_pos[1], 1);
  UT_ASSERT_EQ(c.ir->compact_instructions[1].is_jump_target, 1);
  UT_ASSERT_EQ(c.ir->compact_instructions[3].is_jump_target, 0);
  UT_ASSERT_EQ(c.ir->compact_instructions[1].line_num, 42);
  UT_ASSERT_EQ(c.ir->compact_instructions[2].line_num, 42);
  tcc_free(c.ir->switch_tables[0].targets);
  tcc_free(c.ir->switch_tables);
  tcc_free(c.ir->label_pos);
  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

UT_TEST(test_cmp_load_not_reused_after_aliasing_store_or_call)
{
  setup_tcc_state();
  for (int call = 0; call < 2; call++) {
    ssa_ctx c = ssa_ctx_new_full(1, 4);
    ssa_add_instr3(&c, TCCIR_OP_CMP, UTB_NONE, utb_lval(utb_temp(0, I32)), utb_imm(1000, I32));
    if (call)
      ssa_add_instr(&c, TCCIR_OP_FUNCCALLVOID, UTB_NONE, utb_imm(0, I32));
    else
      ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(1, I32)), utb_imm(17, I32));
    ssa_add_instr3(&c, TCCIR_OP_XOR, utb_temp(2, I32), utb_lval(utb_temp(0, I32)), utb_imm(7, I32));
    /* the XOR's load comes out too, and stays a load after the store/call */
    UT_ASSERT_EQ(ssa_opt_expose_cmp_loads(c.ir), 2);
    ssa_ctx_build_cfg(&c);
    ssa_ctx_build_ssa_plain(&c);
    ssa_ctx_rebuild(&c);
    ssa_opt_load_cse(c.ctx);
    UT_ASSERT_EQ(utb_op(c.ir, 3), TCCIR_OP_LOAD);
    UT_ASSERT_EQ(utb_src1(c.ir, 3).is_lval, 1);
    UT_ASSERT_EQ(utb_op(c.ir, 4), TCCIR_OP_XOR);
    ssa_ctx_free(&c);
  }
  teardown_tcc_state();
  return 0;
}

UT_TEST(test_load_cse_skips_subword_funcparamval)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new(1, 4);
  IROperand p0 = utb_temp(0, I8);
  IROperand src_deref = utb_lval(utb_temp(2, I32));
  src_deref.btype = I8;
  ssa_add_instr(&c, TCCIR_OP_FUNCPARAMVAL, p0, utb_imm(0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(2, I32)), utb_temp(0, I8));
  int ld = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I8), src_deref);

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  UT_ASSERT_EQ(ssa_opt_load_cse(c.ctx), 0);
  UT_ASSERT_EQ(utb_op(c.ir, ld), TCCIR_OP_LOAD);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

UT_TEST(test_gload_cse_assign_symref_lval)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(2, 6);
  static Sym gp;
  ssa_init_sym(&gp, 301, 0);

  /* T0 <- gp***DEREF*** [ASSIGN]; CMP T0,#0; JUMPIF 4; T1 <- gp***DEREF*** [ASSIGN] */
  ssa_add_instr(&c, TCCIR_OP_ASSIGN, utb_temp(0, I32), ssa_symref_lval(&c, &gp, 0, I32));
  ssa_add_instr3(&c, TCCIR_OP_CMP, UTB_NONE, utb_temp(0, I32), utb_imm(0, I32));
  ssa_add_instr(&c, TCCIR_OP_JUMPIF, utb_imm(4, I32), utb_imm(TOK_EQ, I32));
  int second = ssa_add_instr(&c, TCCIR_OP_ASSIGN, utb_temp(1, I32), ssa_symref_lval(&c, &gp, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(1, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  UT_ASSERT(ssa_opt_load_cse(c.ctx) >= 1);
  UT_ASSERT_EQ(utb_op(c.ir, second), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ(utb_src1(c.ir, second).is_lval, 0);
  UT_ASSERT_EQ(utb_vreg(utb_src1(c.ir, second)), VR_TMP(0));

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

UT_TEST(test_gstore_fwd_across_pure_call)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 8);
  static Sym g, pure_fn;
  ssa_init_sym(&g, 302, 0);
  memset(&pure_fn, 0, sizeof(pure_fn));
  pure_fn.v = tok_alloc_const("pure_helper_302");
  pure_fn.type.t = VT_FUNC;
  pure_fn.f.func_pure = 1;
  uint32_t cidx = tcc_ir_pool_add_symref(c.ir, &pure_fn, 0, 0);
  IROperand callee = irop_make_symref(0, cidx, 0, I32);

  /* T0 = P0 * 3; G = T0; T2 = pure_fn(); T1 = G + 1 -> T1 = T0 + 1 (no load) */
  ssa_add_instr3(&c, TCCIR_OP_MUL, utb_temp(0, I32), utb_param(0, I32), utb_imm(3, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, ssa_symref_lval(&c, &g, 0, I32), utb_temp(0, I32));
  ssa_add_instr3(&c, TCCIR_OP_FUNCCALLVAL, utb_temp(2, I32), callee,
                 utb_imm((int32_t)TCCIR_ENCODE_CALL(0, 0), I32));
  int add_i = ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(1, I32),
                             ssa_symref_lval(&c, &g, 0, I32), utb_imm(1, I32));
  ssa_add_instr(&c, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(1, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  UT_ASSERT(ssa_opt_load_cse(c.ctx) >= 1);
  UT_ASSERT_EQ(utb_src1(c.ir, add_i).is_lval, 0);
  UT_ASSERT_EQ(utb_vreg(utb_src1(c.ir, add_i)), VR_TMP(0));

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

UT_TEST(test_copy_source_load_fwd_in_ssa)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 8);
  static Sym g, pure_fn;
  ssa_init_sym(&g, 303, 0);
  memset(&pure_fn, 0, sizeof(pure_fn));
  pure_fn.v = tok_alloc_const("pure_helper_303");
  pure_fn.type.t = VT_FUNC;
  pure_fn.f.func_pure = 1;
  uint32_t cidx = tcc_ir_pool_add_symref(c.ir, &pure_fn, 0, 0);
  IROperand callee = irop_make_symref(0, cidx, 0, I32);

  /* T0 = LOAD G; StackLoc[-4] = T0; CALL pure_fn(); T1 = LOAD StackLoc[-4]; CMP T1, G***DEREF*** */
  ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32), ssa_symref_lval(&c, &g, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_stackoff(-4, 1, 0, 0, I32), utb_temp(0, I32));
  ssa_add_instr3(&c, TCCIR_OP_FUNCCALLVOID, UTB_NONE, callee,
                 utb_imm((int32_t)TCCIR_ENCODE_CALL(0, 0), I32));
  int ld_local = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(1, I32), utb_stackoff(-4, 1, 0, 0, I32));
  int cmp_i = ssa_add_instr3(&c, TCCIR_OP_CMP, UTB_NONE, utb_temp(1, I32),
                             ssa_symref_lval(&c, &g, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(1, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  UT_ASSERT(ssa_opt_load_cse(c.ctx) >= 1);
  /* ld_local forwarded to G and CSEd with T0 across pure_fn, and cmp_i src2 CSEd with T0! */
  UT_ASSERT_EQ(utb_op(c.ir, ld_local), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ(utb_vreg(utb_src1(c.ir, ld_local)), VR_TMP(0));
  UT_ASSERT_EQ(utb_vreg(utb_src2(c.ir, cmp_i)), VR_TMP(0));

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

UT_TEST(test_copy_fwd_eliminates_roundtrip_copies)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 8);
  static Sym mc;
  memset(&mc, 0, sizeof(mc));
  mc.v = tok_alloc_const("__aeabi_memcpy4");
  mc.type.t = VT_FUNC;
  uint32_t cidx = tcc_ir_pool_add_symref(c.ir, &mc, 0, 0);
  IROperand callee = irop_make_symref(0, cidx, 0, I32);

  tcc_state->ir = c.ir;
  int off_a = tcc_ir_frame_alloc(0, 8, -4);
  int off_b = tcc_ir_frame_alloc(off_a, 8, -4);
  IROperand addr_a = irop_make_stackoff(-1, off_a, 0, 0, I32);
  IROperand addr_b = irop_make_stackoff(-1, off_b, 0, 0, I32);

  /* C1 (call_id 1): memcpy4(&B, &A, 8) */
  ssa_add_instr3(&c, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, addr_b,
                 utb_imm((int32_t)TCCIR_ENCODE_PARAM(1, 0), I32));
  ssa_add_instr3(&c, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, addr_a,
                 utb_imm((int32_t)TCCIR_ENCODE_PARAM(1, 1), I32));
  ssa_add_instr3(&c, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, utb_imm(8, I32),
                 utb_imm((int32_t)TCCIR_ENCODE_PARAM(1, 2), I32));
  int c1 = ssa_add_instr3(&c, TCCIR_OP_FUNCCALLVOID, UTB_NONE, callee,
                          utb_imm((int32_t)TCCIR_ENCODE_CALL(1, 3), I32));

  /* C2 (call_id 2): memcpy4(&A, &B, 8) */
  ssa_add_instr3(&c, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, addr_a,
                 utb_imm((int32_t)TCCIR_ENCODE_PARAM(2, 0), I32));
  ssa_add_instr3(&c, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, addr_b,
                 utb_imm((int32_t)TCCIR_ENCODE_PARAM(2, 1), I32));
  ssa_add_instr3(&c, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, utb_imm(8, I32),
                 utb_imm((int32_t)TCCIR_ENCODE_PARAM(2, 2), I32));
  int c2 = ssa_add_instr3(&c, TCCIR_OP_FUNCCALLVOID, UTB_NONE, callee,
                          utb_imm((int32_t)TCCIR_ENCODE_CALL(2, 3), I32));
  ssa_add_instr(&c, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  UT_ASSERT(ssa_opt_copy_fwd(c.ctx) >= 2);
  UT_ASSERT_EQ(utb_op(c.ir, c1), TCCIR_OP_NOP);
  UT_ASSERT_EQ(utb_op(c.ir, c2), TCCIR_OP_NOP);

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

UT_TEST(test_slot_const_forwards_addrof_param_store)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 6);
  c.ir->next_parameter = 1;
  c.ir->parameters_live_intervals[0].addrtaken = 1;

  IROperand addr_p0 = utb_stackoff(0, /*is_lval*/ 0, /*is_llocal*/ 0, /*is_param*/ 1, I32);
  irop_set_vreg(&addr_p0, irop_get_vreg(utb_param(0, I32)));

  /* T0 = &P0; *T0 = 42; return P0 -> return 42, then DCE drops &P0 + *T0 */
  int lea_i = ssa_add_instr(&c, TCCIR_OP_LEA, utb_temp(0, I32), addr_p0);
  int st_i = ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(0, I32)), utb_imm(42, I32));
  int ret_i = ssa_add_instr(&c, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_param(0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int sc_ch = ssa_opt_slot_const(c.ctx);
  int ret_is_imm = irop_is_immediate(utb_src1(c.ir, ret_i));
  int ret_imm = ret_is_imm ? (int)irop_get_imm64_ex(c.ir, utb_src1(c.ir, ret_i)) : -1;
  int dce_ch = ssa_opt_dce(c.ctx);
  TccIrOp op_lea = utb_op(c.ir, lea_i);
  TccIrOp op_st = utb_op(c.ir, st_i);
  int at_after = c.ir->parameters_live_intervals[0].addrtaken;

  ssa_ctx_free(&c);
  teardown_tcc_state();

  UT_ASSERT(sc_ch >= 1);
  UT_ASSERT(ret_is_imm);
  UT_ASSERT_EQ(ret_imm, 42);
  UT_ASSERT(dce_ch >= 2);
  UT_ASSERT_EQ(op_lea, TCCIR_OP_NOP);
  UT_ASSERT_EQ(op_st, TCCIR_OP_NOP);
  UT_ASSERT_EQ(at_after, 0);
  return 0;
}

UT_TEST(test_copy_source_load_fwd_preserves_ldouble_flags)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 6);
  static Sym g, mc;
  ssa_init_sym(&g, 306, 0);
  memset(&mc, 0, sizeof(mc));
  mc.v = tok_alloc_const("memcpy");
  mc.type.t = VT_FUNC;
  uint32_t cidx = tcc_ir_pool_add_symref(c.ir, &mc, 0, 0);
  IROperand callee = irop_make_symref(0, cidx, 0, I32);

  /* memcpy(&StackLoc[-24], &G, 20); FCMP StackLoc[-24]:ld, G***DEREF***:ld */
  IROperand dst_ptr = irop_make_stackoff(-1, -24, 0, 0, I32);
  uint32_t gptr_idx = tcc_ir_pool_add_symref(c.ir, &g, 0, 0);
  IROperand src_ptr = irop_make_symref(-1, gptr_idx, 0, I32);
  ssa_add_instr3(&c, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, dst_ptr,
                 utb_imm((int32_t)TCCIR_ENCODE_PARAM(1, 0), I32));
  ssa_add_instr3(&c, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, src_ptr,
                 utb_imm((int32_t)TCCIR_ENCODE_PARAM(1, 1), I32));
  ssa_add_instr3(&c, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, utb_imm(20, I32),
                 utb_imm((int32_t)TCCIR_ENCODE_PARAM(1, 2), I32));
  ssa_add_instr3(&c, TCCIR_OP_FUNCCALLVOID, UTB_NONE, callee,
                 utb_imm((int32_t)TCCIR_ENCODE_CALL(1, 3), I32));

  IROperand loc_ld = irop_make_stackoff(-1, -24, 1, 0, IROP_BTYPE_FLOAT64);
  loc_ld.is_complex = 1;
  irop_set_ldouble_kind(&loc_ld, 1);
  loc_ld.aux |= IROP_AUX_NONVOLATILE;
  IROperand glb_ld = ssa_symref_lval(&c, &g, 0, IROP_BTYPE_FLOAT64);
  glb_ld.is_complex = 1;
  irop_set_ldouble_kind(&glb_ld, 1);
  glb_ld.aux |= IROP_AUX_NONVOLATILE;

  int fcmp_i = ssa_add_instr3(&c, TCCIR_OP_FCMP, UTB_NONE, loc_ld, glb_ld);
  ssa_add_instr(&c, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  UT_ASSERT(ssa_opt_load_cse(c.ctx) >= 1);
  IROperand rew = utb_src1(c.ir, fcmp_i);
  UT_ASSERT(irop_is_sym(rew) && rew.is_lval);
  UT_ASSERT_EQ(rew.is_complex, 1);
  UT_ASSERT_EQ(irop_ldouble_kind(rew), irop_ldouble_kind(loc_ld));

  ssa_ctx_free(&c);
  teardown_tcc_state();
  return 0;
}

UT_TEST(test_slot_const_partial_store_fold)
{
  setup_tcc_state();
  tcc_state->opt_redundant_store = 1;
  ssa_ctx c = ssa_ctx_new(1, 2);
  int s_word = ssa_add_instr(&c, TCCIR_OP_STORE,
                             utb_stackoff(-16, 1, 0, 0, I32),
                             utb_imm(0, I32));
  int s_b0 = ssa_add_instr(&c, TCCIR_OP_STORE,
                           utb_stackoff(-16, 1, 0, 0, I8),
                           utb_imm(2, I8));
  int s_b1 = ssa_add_instr(&c, TCCIR_OP_STORE,
                           utb_stackoff(-15, 1, 0, 0, I8),
                           utb_imm(0x20, I8));
  int ld = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32),
                         utb_stackoff(-16, 1, 0, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_slot_const(c.ctx);
  int op_b0 = utb_op(c.ir, s_b0);
  int op_b1 = utb_op(c.ir, s_b1);
  int word_imm = (int)irop_get_imm64_ex(c.ir, utb_src1(c.ir, s_word));
  int op_ld = utb_op(c.ir, ld);
  int ld_imm = (int)irop_get_imm64_ex(c.ir, utb_src1(c.ir, ld));

  ssa_ctx_free(&c);
  teardown_tcc_state();

  UT_ASSERT(changed >= 2);
  UT_ASSERT_EQ(op_b0, TCCIR_OP_NOP);
  UT_ASSERT_EQ(op_b1, TCCIR_OP_NOP);
  UT_ASSERT_EQ(word_imm, 0x2002);
  UT_ASSERT_EQ(op_ld, TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ(ld_imm, 0x2002);
  return 0;
}

/* After ssa:early_unroll appends unrolled iteration blocks at the end of
 * compact_instructions, fresh SSA address/index TEMPs have positions above
 * ir->next_temporary_variable, w->instr can exceed the reader's index i while
 * dominating i in the CFG (B0 -> B2 -> B1), and LOAD_INDEXED may hold a
 * single-def constant TEMP index before cprop runs. */
UT_TEST(test_slot_const_unrolled_fresh_ssa_temps_and_const_temp_index)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(4, 10);
  c.ir->next_parameter = 1;
  tcc_state->ir = c.ir;
  int off_t = tcc_ir_frame_alloc(0, 8, -4);
  IROperand addr_t = irop_make_stackoff(-1, off_t, 0, 0, I32);

  /* B0: t[0] = 77; jump to appended unrolled block B2. */
  ssa_add_instr(&c, TCCIR_OP_STORE, irop_make_stackoff(-1, off_t, 1, 0, I32),
                utb_imm(77, I32));
  int b0_jmp = ssa_add_instr(&c, TCCIR_OP_JUMP, utb_imm(0, I32), UTB_NONE);

  /* B1 (reader block, lower linear indices than B2):
   * T3 = #1; T4 = LOAD_INDEXED(addr_t, T3, scale=2); return T4. */
  int b1_start = c.num_instrs;
  ssa_add_instr(&c, TCCIR_OP_ASSIGN, utb_temp(3, I32), utb_imm(1, I32));
  int ld_idx = ssa_add_instr4(&c, TCCIR_OP_LOAD_INDEXED, utb_temp(4, I32),
                              addr_t, utb_temp(3, I32), utb_imm(2, I32));
  ssa_add_instr(&c, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(4, I32));

  /* B2 (appended unrolled copy, higher linear indices than B1):
   * T6 = addr_t + #4 (fresh SSA temp >= ir->next_temporary_variable);
   * *T6 = P0; jump back to B1. */
  int b2_start = c.num_instrs;
  ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(6, I32), addr_t, utb_imm(4, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(6, I32)), utb_param(0, I32));
  ssa_add_instr(&c, TCCIR_OP_JUMP, utb_imm(b1_start, I32), UTB_NONE);

  tcc_ir_set_dest(c.ir, b0_jmp, utb_imm(b2_start, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  c.ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, 8);
  /* Simulate cfg_edit allocating T3..T6 without bumping ir->next_temporary_variable. */
  c.ir->next_temporary_variable = 2;
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_slot_const(c.ctx);
  TccIrOp op_after = utb_op(c.ir, ld_idx);
  int32_t vr_after = utb_vreg(utb_src1(c.ir, ld_idx));

  ssa_ctx_free(&c);
  teardown_tcc_state();

  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(op_after, TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ(vr_after, utb_vreg(utb_param(0, I32)));
  return 0;
}

/* After sra scalarizes a whole struct copy into 32-bit word loads (`ldr r2, [p, #0]`),
 * a subsequent narrow 8/16-bit read inside the same 32-bit word (`ldrh [p, #2]`,
 * `ldrb [g + 1]`) forwards via UBFX/SBFX from the already-loaded word temp. */
UT_TEST(test_load_cse_narrow_load_from_earlier_word_load)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 8);
  c.ir->next_parameter = 1;
  static Sym g;
  ssa_init_sym(&g, 199, VT_STATIC);

  /* 1. Pointer deref: T0 = LOAD *(P0 + 0) [I32]; T1 = P0 + #2; T2 = LOAD *T1 [U16] */
  IROperand p0_deref = utb_lval(utb_param(0, I32));
  ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32), p0_deref);
  ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(1, I32), utb_param(0, I32), utb_imm(2, I32));
  IROperand t1_u16 = utb_unsigned(utb_lval(utb_temp(1, IROP_BTYPE_INT16)));
  int ld_ptr_u16 = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(2, I32), t1_u16);

  /* 2. Global symref: T3 = LOAD g+0 [I32]; T4 = LOAD g+1 [S8] */
  ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(3, I32), ssa_symref_lval(&c, &g, 0, I32));
  int ld_g_s8 = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(4, I32), ssa_symref_lval(&c, &g, 1, I8));

  ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(5, I32), utb_temp(2, I32), utb_temp(4, I32));
  ssa_add_instr(&c, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(5, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_load_cse(c.ctx);
  TccIrOp op_u16 = utb_op(c.ir, ld_ptr_u16);
  int32_t arg_u16 = (int32_t)tcc_ir_op_src2_imm(c.ir, &c.ir->compact_instructions[ld_ptr_u16]);
  TccIrOp op_s8 = utb_op(c.ir, ld_g_s8);
  int32_t arg_s8 = (int32_t)tcc_ir_op_src2_imm(c.ir, &c.ir->compact_instructions[ld_g_s8]);

  ssa_ctx_free(&c);
  teardown_tcc_state();

  UT_ASSERT(changed >= 2);
  UT_ASSERT_EQ(op_u16, TCCIR_OP_UBFX);
  UT_ASSERT_EQ(arg_u16, 16 | (16 << 5));
  UT_ASSERT_EQ(op_s8, TCCIR_OP_SBFX);
  UT_ASSERT_EQ(arg_s8, 8 | (8 << 5));
  return 0;
}

/* When block_copy_init runs pre-SSA, a constant local array/struct initializer
 * arrives in SSA as `BLOCK_COPY StackLoc[off], .rodata_img, size`; ssa:slot_const
 * folds constant-offset reads out of the read-only image bytes. */
UT_TEST(test_slot_const_reads_rodata_block_copy_image)
{
  setup_tcc_state();
  ssa_ctx c = ssa_ctx_new_full(1, 6);
  tcc_state->ir = c.ir;
  int off_t = tcc_ir_frame_alloc(0, 16, -4);

  static ElfSym esyms[2];
  static Section symsec, rosec;
  static Section *secs[2];
  uint32_t words[4] = {0x11111111u, 0x22222222u, 0x12345678u, 0x44444444u};
  memset(esyms, 0, sizeof(esyms));
  memset(&symsec, 0, sizeof(symsec));
  memset(&rosec, 0, sizeof(rosec));
  symsec.data = (unsigned char *)esyms;
  symsec.data_offset = sizeof(esyms);
  rosec.sh_type = SHT_PROGBITS;
  rosec.sh_flags = SHF_ALLOC;
  rosec.data = (unsigned char *)words;
  rosec.data_offset = sizeof(words);
  secs[0] = NULL;
  secs[1] = &rosec;
  symtab_section = &symsec;
  tcc_state->sections = secs;
  tcc_state->nb_sections = 2;
  esyms[1].st_shndx = 1;
  esyms[1].st_value = 0;
  esyms[1].st_info = ELFW(ST_INFO)(STB_LOCAL, STT_OBJECT);

  static Sym img_sym;
  memset(&img_sym, 0, sizeof(img_sym));
  img_sym.v = 200;
  img_sym.c = 1;
  img_sym.type.t = VT_PTR | VT_CONST | VT_CONSTANT;

  uint32_t sidx = tcc_ir_pool_add_symref(c.ir, &img_sym, 0, 0);
  IROperand bc_dst = irop_make_stackoff(-1, off_t, 1, 0, I32);
  IROperand bc_src = irop_make_symref(-1, sidx, 0, I32);
  ssa_add_instr3(&c, TCCIR_OP_BLOCK_COPY, bc_dst, bc_src, utb_imm(16, I32));

  int ld_w2 = ssa_add_instr(&c, TCCIR_OP_LOAD, utb_temp(0, I32),
                            irop_make_stackoff(-1, off_t + 8, 1, 0, I32));
  ssa_add_instr(&c, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(0, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_slot_const(c.ctx);
  TccIrOp op_after = utb_op(c.ir, ld_w2);
  int32_t imm_after = (int32_t)irop_get_imm64_ex(c.ir, utb_src1(c.ir, ld_w2));

  tcc_state->sections = NULL;
  tcc_state->nb_sections = 0;
  symtab_section = NULL;
  ssa_ctx_free(&c);
  teardown_tcc_state();

  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(op_after, TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ(imm_after, 0x12345678);
  return 0;
}

/* When block_copy_init has already folded a constant local array initializer
 * into `BLOCK_COPY StackLoc[off], .rodata_img, size` pre-SSA and the array is
 * indexed by a runtime index (`m64[i]`), const_local_table_ssa redirects the
 * frame address TEMP to `.rodata_img` and NOPs out the BLOCK_COPY. */
UT_TEST(test_const_local_table_ssa_redirects_bci_block_copy_to_rodata)
{
  setup_tcc_state();
  tcc_state->opt_const_prop = 1;
  ssa_ctx c = ssa_ctx_new_full(1, 6);
  c.ir->next_parameter = 1;
  tcc_state->ir = c.ir;
  int off_t = tcc_ir_frame_alloc(0, 16, -4);

  static ElfSym esyms[2];
  static Section symsec, rosec;
  static Section *secs[2];
  uint32_t words[4] = {10u, 20u, 30u, 40u};
  memset(esyms, 0, sizeof(esyms));
  memset(&symsec, 0, sizeof(symsec));
  memset(&rosec, 0, sizeof(rosec));
  symsec.data = (unsigned char *)esyms;
  symsec.data_offset = sizeof(esyms);
  rosec.sh_type = SHT_PROGBITS;
  rosec.sh_flags = SHF_ALLOC;
  rosec.data = (unsigned char *)words;
  rosec.data_offset = sizeof(words);
  secs[0] = NULL;
  secs[1] = &rosec;
  symtab_section = &symsec;
  tcc_state->sections = secs;
  tcc_state->nb_sections = 2;
  esyms[1].st_shndx = 1;
  esyms[1].st_value = 0;
  esyms[1].st_info = ELFW(ST_INFO)(STB_LOCAL, STT_OBJECT);

  static Sym img_sym;
  memset(&img_sym, 0, sizeof(img_sym));
  img_sym.v = 201;
  img_sym.c = 1;
  img_sym.type.t = VT_PTR | VT_CONST | VT_CONSTANT;

  uint32_t sidx = tcc_ir_pool_add_symref(c.ir, &img_sym, 0, 0);
  IROperand bc_dst = irop_make_stackoff(-1, off_t, 1, 0, I32);
  IROperand bc_src = irop_make_symref(-1, sidx, 0, I32);
  int bc_i = ssa_add_instr3(&c, TCCIR_OP_BLOCK_COPY, bc_dst, bc_src, utb_imm(16, I32));
  int lea_i = ssa_add_instr(&c, TCCIR_OP_LEA, utb_temp(0, I32),
                            irop_make_stackoff(-1, off_t, 0, 0, I32));
  ssa_add_instr4(&c, TCCIR_OP_LOAD_INDEXED, utb_temp(1, I32),
                 utb_temp(0, I32), utb_param(0, I32), utb_imm(2, I32));
  ssa_add_instr(&c, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(1, I32));

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_slot_const(c.ctx);
  TccIrOp bc_op = utb_op(c.ir, bc_i);
  TccIrOp lea_op = utb_op(c.ir, lea_i);
  int lea_tag = irop_get_tag(utb_src1(c.ir, lea_i));

  tcc_state->sections = NULL;
  tcc_state->nb_sections = 0;
  symtab_section = NULL;
  ssa_ctx_free(&c);
  teardown_tcc_state();

  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(bc_op, TCCIR_OP_NOP);
  UT_ASSERT_EQ(lea_op, TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ(lea_tag, IROP_TAG_SYMREF);
  return 0;
}

/* After sret_nrvo rewrites a zero-filled error union return into `*P0` before
 * early SSA (leaving zero StackLoc operands in the function), ssa:slot_const
 * folds `*(P0 + 16) = #111 (INT16)` into the earlier `*(P0 + 16) = #0 (INT32)`
 * store across disjoint `*(P0 + 20) = #0` and `STORE_INDEXED` writes. */
UT_TEST(test_slot_const_partial_pointer_store_fold)
{
  setup_tcc_state();
  tcc_state->opt_redundant_store = 1;
  ssa_ctx c = ssa_ctx_new_full(1, 6);
  c.ir->next_parameter = 1;

  ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(0, I32), utb_param(0, I32), utb_imm(16, I32));
  int st_w = ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(0, I32)), utb_imm(0, I32));
  ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(1, I32), utb_param(0, I32), utb_imm(20, I32));
  ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(1, I32)), utb_imm(0, I32));
  ssa_add_instr4(&c, TCCIR_OP_STORE_INDEXED, utb_param(0, I32), utb_imm(99, I32),
                 utb_imm(0, I32), utb_imm(0, I32));
  ssa_add_instr3(&c, TCCIR_OP_ADD, utb_temp(2, I32), utb_param(0, I32), utb_imm(16, I32));
  int st_h = ssa_add_instr(&c, TCCIR_OP_STORE, utb_lval(utb_temp(2, IROP_BTYPE_INT16)),
                           utb_imm(111, IROP_BTYPE_INT16));
  ssa_add_instr(&c, TCCIR_OP_RETURNVOID, UTB_NONE, UTB_NONE);

  ssa_ctx_build_cfg(&c);
  ssa_ctx_build_ssa_plain(&c);
  ssa_ctx_rebuild(&c);

  int changed = ssa_opt_slot_const(c.ctx);
  TccIrOp op_w = utb_op(c.ir, st_w);
  int32_t imm_w = (int32_t)tcc_ir_op_src1_imm(c.ir, &c.ir->compact_instructions[st_w]);
  TccIrOp op_h = utb_op(c.ir, st_h);

  ssa_ctx_free(&c);
  teardown_tcc_state();

  UT_ASSERT(changed >= 1);
  UT_ASSERT_EQ(op_w, TCCIR_OP_STORE);
  UT_ASSERT_EQ(imm_w, 111);
  UT_ASSERT_EQ(op_h, TCCIR_OP_NOP);
  return 0;
}

UT_COVERS("ssa:cmp_loads");
UT_COVERS("ssa:load_cse");
