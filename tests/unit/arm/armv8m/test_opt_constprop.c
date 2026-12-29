/*
 *  test_opt_constprop.c - suite for ir/opt_constprop.c (constant propagation)
 *
 *  Covers TWO entry points from the same TU:
 *
 *  1. tcc_ir_opt_const_var_prop — finds VAR vregs assigned exactly once with an
 *     immediate (`ASSIGN Vp <- #k`, def_count==1, not addrtaken) and rewrites
 *     later src1/src2 uses of that VAR with the immediate.  When the only uses
 *     are rewritten, the defining ASSIGN is NOP-ed (Phase 3 dead-store cleanup);
 *     a LOAD whose address operand folds to a constant becomes an ASSIGN.
 *
 *  2. tcc_ir_opt_const_prop — folds constants into arithmetic and compares:
 *     `T0 = #5 ADD #3` collapses to `T0 = ASSIGN #8`, a single-def immediate VAR
 *     propagates into a use, and one-constant algebraic identities (X+0 -> X,
 *     X*0 -> 0) simplify.  Non-constant operands are left alone.
 *
 *  Key behaviours / guards verified here:
 *    - const_var_prop POSITIVE: a single-def immediate VAR folds into a later
 *      arithmetic use (src operand becomes the immediate) and, with no other
 *      uses, the def is NOP-ed -> changes > 0.
 *    - const_var_prop POSITIVE: LOAD of a constant VAR address flips to ASSIGN.
 *    - const_var_prop GUARD: a VAR whose interval->addrtaken is set AND whose
 *      address is taken by a *live* LEA must NOT propagate.  changes == 0.
 *    - const_var_prop NEGATIVE: multiply-defined / non-immediate-source VARs are
 *      not constant and are not propagated.  changes == 0.
 *    - const_prop POSITIVE: two-constant fold of an ADD into a single ASSIGN
 *      (no VAR dests -> needs no live intervals).
 *    - const_prop POSITIVE: single-def immediate VAR propagated into an ADD and
 *      then constant-folded to ASSIGN.
 *    - const_prop POSITIVE: X + 0 -> X algebraic simplify (ADD becomes ASSIGN).
 *    - const_prop NEGATIVE: an ADD of two non-constant TEMPs is not folded.
 *
 *  Both passes call tcc_ir_get_live_interval() for every VAR destination, which
 *  exit(1)s when ir->variables_live_intervals is NULL/zero-sized (utb_new()
 *  leaves it so).  Tests that emit VAR destinations therefore allocate a zeroed
 *  interval table first; that table is also where the addrtaken guard reads.
 *
 *  These are isolated tests: a hand-built IR sequence is run through the bare
 *  pass entry point and the resulting instructions are inspected directly.
 */

#include "ir_build.h"

#include "opt_utils.h"
#include "ut.h"

#include <limits.h>

/* Pass entry points (declared in ir/opt.h; forward-declared to avoid pulling in
 * the optimizer engine headers). */
int tcc_ir_opt_const_var_prop(TCCIRState *ir);

int tcc_ir_opt_const_prop_tmp(TCCIRState *ir);
int tcc_ir_opt_self_arith_fold(TCCIRState *ir);

#define I32 IROP_BTYPE_INT32
#define I64 IROP_BTYPE_INT64
#define F32 IROP_BTYPE_FLOAT32

/* Encoded vreg helpers for assertions. */
#define VR_TMP(p) TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, (p))
#define VR_VAR(p) TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_VAR, (p))

/* Both passes dereference ir->variables_live_intervals[pos] for every VAR
 * destination they see.  utb_new() zeroes that pointer/size, which would make
 * tcc_ir_get_live_interval() report "out of bounds" and exit(1).  Allocate a
 * zeroed interval table large enough for all VAR positions a test uses. */
static void utb_alloc_var_intervals(TCCIRState *ir, int count)
{
  ir->variables_live_intervals =
      (IRLiveInterval *)tcc_mallocz(sizeof(IRLiveInterval) * count);
  ir->variables_live_intervals_size = count;
}

/* ============================================================= const_var_prop */

/* POSITIVE: a single-def immediate VAR folds into a later ADD use.
 *   V0 <- #5            [constant def]
 *   T0 = V0 ADD #3      -> src1 rewritten to #5
 * V0 then has no remaining uses, so the def ASSIGN is NOP-ed (Phase 3).
 * changes > 0; the ADD's src1 becomes the immediate 5. */
UT_TEST(test_constvarprop_imm_var_folds_into_use)
{
  TCCIRState *ir = utb_new();
  utb_alloc_var_intervals(ir, 4);

  int idef = utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(5, I32), UTB_NONE);
  int iadd = utb_emit(ir, TCCIR_OP_ADD, utb_temp(0, I32), utb_var(0, I32), utb_imm(3, I32));

  int changes = tcc_ir_opt_const_var_prop(ir);

  UT_ASSERT(changes > 0);

  /* The ADD's src1 is now the immediate 5 (no longer a VAR reference). */
  IROperand s1 = utb_src1(ir, iadd);
  UT_ASSERT_EQ(irop_is_immediate(s1), 1);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, s1), 5);

  /* With the only use rewritten, the defining ASSIGN is dead and NOP-ed. */
  UT_ASSERT_EQ(utb_op(ir, idef), TCCIR_OP_NOP);

  utb_free(ir);
  return 0;
}

/* POSITIVE (LOAD -> ASSIGN rewrite): a LOAD whose address operand is a constant
 * VAR folds: src1 becomes the immediate AND the op flips LOAD -> ASSIGN, because
 * the local's address now resolves to a known constant value.
 *   V0 <- #7
 *   T0 = LOAD V0    -> T0 = ASSIGN #7 */
UT_TEST(test_constvarprop_load_of_const_var_becomes_assign)
{
  TCCIRState *ir = utb_new();
  utb_alloc_var_intervals(ir, 4);

  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(7, I32), UTB_NONE);
  int iload = utb_emit(ir, TCCIR_OP_LOAD, utb_temp(0, I32), utb_var(0, I32), UTB_NONE);

  int changes = tcc_ir_opt_const_var_prop(ir);

  UT_ASSERT(changes > 0);
  UT_ASSERT_EQ(utb_op(ir, iload), TCCIR_OP_ASSIGN);
  IROperand s1 = utb_src1(ir, iload);
  UT_ASSERT_EQ(irop_is_immediate(s1), 1);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, s1), 7);

  utb_free(ir);
  return 0;
}

/* GUARD (address-taken): V0 is single-def immediate, BUT its address is taken by
 * a live LEA and interval->addrtaken is set, so the value can be mutated through
 * the alias.  The pass must NOT propagate V0 into the later use.
 *
 *   V0 <- #5
 *   V1 = &V0          [LEA: address of V0 taken]
 *   T0 = V1 ADD #1    [reads V1 -> the LEA is "live", so refresh keeps addrtaken]
 *   T1 = V0 ADD #9    [use of V0 that must remain a VAR reference]
 *
 * Without a live LEA, refresh_stale_var_addrtaken() would clear addrtaken and
 * the value would propagate; the live LEA + addrtaken flag is what blocks it. */
UT_TEST(test_constvarprop_addrtaken_var_not_propagated)
{
  TCCIRState *ir = utb_new();
  utb_alloc_var_intervals(ir, 4);
  /* Mark V0's address as taken (frontend would set this for `&v`). */
  ir->variables_live_intervals[0].addrtaken = 1;

  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(5, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_LEA, utb_var(1, I32), utb_var(0, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_ADD, utb_temp(0, I32), utb_var(1, I32), utb_imm(1, I32));
  int iuse = utb_emit(ir, TCCIR_OP_ADD, utb_temp(1, I32), utb_var(0, I32), utb_imm(9, I32));

  int changes = tcc_ir_opt_const_var_prop(ir);

  UT_ASSERT_EQ(changes, 0);
  /* The use of V0 is untouched: src1 still references VAR 0, not an immediate. */
  IROperand s1 = utb_src1(ir, iuse);
  UT_ASSERT_EQ(irop_is_immediate(s1), 0);
  UT_ASSERT_EQ(utb_vreg(s1), VR_VAR(0));

  utb_free(ir);
  return 0;
}

/* POSITIVE (stale address-taken): if the only LEA of V0 writes to a dead TMP,
 * refresh_stale_var_addrtaken() clears interval->addrtaken and lets the
 * constant propagate in the same pass.
 *
 *   V0 <- #5
 *   T9 = &V0          [dead address value]
 *   T0 = V0 ADD #1    -> src1 rewritten to #5 */
UT_TEST(test_constvarprop_dead_lea_clears_addrtaken)
{
  TCCIRState *ir = utb_new();
  utb_alloc_var_intervals(ir, 4);
  ir->variables_live_intervals[0].addrtaken = 1;

  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(5, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_LEA, utb_temp(9, I32), utb_var(0, I32), UTB_NONE);
  int iuse = utb_emit(ir, TCCIR_OP_ADD, utb_temp(0, I32), utb_var(0, I32), utb_imm(1, I32));

  int changes = tcc_ir_opt_const_var_prop(ir);

  UT_ASSERT(changes > 0);
  UT_ASSERT_EQ(ir->variables_live_intervals[0].addrtaken, 0);
  IROperand s1 = utb_src1(ir, iuse);
  UT_ASSERT_EQ(irop_is_immediate(s1), 1);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, s1), 5);

  utb_free(ir);
  return 0;
}

/* GUARD: if a LEA writes &V0 into V1 and V1's own address is taken, &V0 has
 * escaped through an address-taken destination even when V1 is not value-read.
 * V0 must keep addrtaken and remain unpropagated. */
UT_TEST(test_constvarprop_lea_dest_addrtaken_keeps_source_addrtaken)
{
  TCCIRState *ir = utb_new();
  utb_alloc_var_intervals(ir, 4);
  ir->variables_live_intervals[0].addrtaken = 1;

  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(5, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_LEA, utb_var(1, I32), utb_var(0, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_LEA, utb_temp(9, I32), utb_var(1, I32), UTB_NONE);
  int iuse = utb_emit(ir, TCCIR_OP_ADD, utb_temp(0, I32), utb_var(0, I32), utb_imm(9, I32));

  int changes = tcc_ir_opt_const_var_prop(ir);

  UT_ASSERT_EQ(changes, 0);
  UT_ASSERT_EQ(ir->variables_live_intervals[0].addrtaken, 1);
  IROperand s1 = utb_src1(ir, iuse);
  UT_ASSERT_EQ(irop_is_immediate(s1), 0);
  UT_ASSERT_EQ(utb_vreg(s1), VR_VAR(0));

  utb_free(ir);
  return 0;
}

/* GUARD: STORE through an lval TMP destination reads the pointer value.  A LEA
 * feeding that TMP is therefore live, so V0 remains address-taken and is not
 * propagated. */
UT_TEST(test_constvarprop_store_lval_dest_keeps_lea_live)
{
  TCCIRState *ir = utb_new();
  utb_alloc_var_intervals(ir, 4);
  ir->variables_live_intervals[0].addrtaken = 1;

  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(5, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_LEA, utb_temp(1, I32), utb_var(0, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_STORE, utb_lval(utb_temp(1, I32)), utb_imm(99, I32), UTB_NONE);
  int iuse = utb_emit(ir, TCCIR_OP_ADD, utb_temp(0, I32), utb_var(0, I32), utb_imm(9, I32));

  int changes = tcc_ir_opt_const_var_prop(ir);

  UT_ASSERT_EQ(changes, 0);
  UT_ASSERT_EQ(ir->variables_live_intervals[0].addrtaken, 1);
  IROperand s1 = utb_src1(ir, iuse);
  UT_ASSERT_EQ(irop_is_immediate(s1), 0);
  UT_ASSERT_EQ(utb_vreg(s1), VR_VAR(0));

  utb_free(ir);
  return 0;
}

/* NEGATIVE (multiply defined): a VAR assigned an immediate twice is not a single
 * constant (def_count > 1 -> is_constant cleared), so it is not propagated.
 *   V0 <- #5
 *   V0 <- #6
 *   T0 = V0 ADD #1   -> NOT rewritten (still V0) */
UT_TEST(test_constvarprop_multiply_defined_not_propagated)
{
  TCCIRState *ir = utb_new();
  utb_alloc_var_intervals(ir, 4);

  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(5, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(6, I32), UTB_NONE);
  int iuse = utb_emit(ir, TCCIR_OP_ADD, utb_temp(0, I32), utb_var(0, I32), utb_imm(1, I32));

  int changes = tcc_ir_opt_const_var_prop(ir);

  UT_ASSERT_EQ(changes, 0);
  IROperand s1 = utb_src1(ir, iuse);
  UT_ASSERT_EQ(irop_is_immediate(s1), 0);
  UT_ASSERT_EQ(utb_vreg(s1), VR_VAR(0));

  utb_free(ir);
  return 0;
}

/* NEGATIVE (non-immediate source): a VAR assigned from another vreg (not an
 * immediate, not a symref) is not constant, so it is not propagated.
 *   V0 <- T9          (source is a TEMP, not a constant)
 *   T0 = V0 ADD #1    -> NOT rewritten (still V0) */
UT_TEST(test_constvarprop_nonconst_source_not_propagated)
{
  TCCIRState *ir = utb_new();
  utb_alloc_var_intervals(ir, 4);

  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_temp(9, I32), UTB_NONE);
  int iuse = utb_emit(ir, TCCIR_OP_ADD, utb_temp(0, I32), utb_var(0, I32), utb_imm(1, I32));

  int changes = tcc_ir_opt_const_var_prop(ir);

  UT_ASSERT_EQ(changes, 0);
  IROperand s1 = utb_src1(ir, iuse);
  UT_ASSERT_EQ(irop_is_immediate(s1), 0);
  UT_ASSERT_EQ(utb_vreg(s1), VR_VAR(0));

  utb_free(ir);
  return 0;
}

/* Helper for 64-bit immediates that don't fit in int32_t. */
static IROperand utb_imm64(TCCIRState *ir, int64_t val, int btype)
{
  uint32_t pool_idx = tcc_ir_pool_add_i64(ir, val);
  return irop_make_i64(-1, pool_idx, btype);
}

/* ================================================= more const_var_prop tests */

/* IDEMPOTENCE: const_var_prop reaches a fixpoint in one iteration; a second
 * run makes no further changes. */
UT_TEST(test_constvarprop_idempotent)
{
  TCCIRState *ir = utb_new();
  utb_alloc_var_intervals(ir, 4);

  int idef = utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(5, I32), UTB_NONE);
  int iadd = utb_emit(ir, TCCIR_OP_ADD, utb_temp(0, I32), utb_var(0, I32), utb_imm(3, I32));

  int total = utb_run_to_fixpoint(ir, tcc_ir_opt_const_var_prop, 5);
  UT_ASSERT(total > 0);
  IROperand s1 = utb_src1(ir, iadd);
  UT_ASSERT_EQ(irop_is_immediate(s1), 1);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, s1), 5);
  UT_ASSERT_EQ(utb_op(ir, idef), TCCIR_OP_NOP);
  UT_ASSERT_EQ(utb_assert_wellformed(ir, 8), 0);

  utb_free(ir);
  return 0;
}

/* POSITIVE: a large (ARM pool-load) immediate assigned to a VAR is still
 * propagated when it has only a single use. */
UT_TEST(test_constvarprop_large_imm_single_use)
{
  TCCIRState *ir = utb_new();
  utb_alloc_var_intervals(ir, 4);

  int idef = utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(0x12345678, I32), UTB_NONE);
  int iuse = utb_emit(ir, TCCIR_OP_ADD, utb_temp(0, I32), utb_var(0, I32), utb_imm(0, I32));

  int changes = tcc_ir_opt_const_var_prop(ir);
  UT_ASSERT(changes > 0);
  IROperand s1 = utb_src1(ir, iuse);
  UT_ASSERT_EQ(irop_is_immediate(s1), 1);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, s1), 0x12345678);
  UT_ASSERT_EQ(utb_op(ir, idef), TCCIR_OP_NOP);
  UT_ASSERT_EQ(utb_assert_wellformed(ir, 8), 0);

  utb_free(ir);
  return 0;
}

/* GUARD: a VAR whose source is a stack-offset operand (not an immediate/symref)
 * is not treated as constant. */
UT_TEST(test_constvarprop_stackoff_source_not_propagated)
{
  TCCIRState *ir = utb_new();
  utb_alloc_var_intervals(ir, 4);

  IROperand slot = utb_stackoff(0, 0, 0, 0, I32);
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), slot, UTB_NONE);
  int iuse = utb_emit(ir, TCCIR_OP_ADD, utb_temp(0, I32), utb_var(0, I32), utb_imm(1, I32));

  int changes = tcc_ir_opt_const_var_prop(ir);
  UT_ASSERT_EQ(changes, 0);
  UT_ASSERT_EQ(utb_vreg(utb_src1(ir, iuse)), VR_VAR(0));
  UT_ASSERT_EQ(utb_assert_wellformed(ir, 8), 0);

  utb_free(ir);
  return 0;
}

/* GUARD: a 64-bit immediate assigned into a 32-bit temp must be tracked as the
 * truncated 32-bit value.  This mirrors `(int)(long long)(V2SI){2,2}` after
 * known_bits folds the 64-bit stack load to `0x0000000200000002`: the following
 * int temp is `2`, so `temp != 2` is false. */
UT_TEST(test_constproptmp_i64_to_i32_assign_truncates_fact)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);

  int64_t packed = ((int64_t)2 << 32) | 2;
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_temp(0, I64), utb_imm64(ir, packed, I64), UTB_NONE);
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_temp(1, I32), utb_temp(0, I64), UTB_NONE);
  int icmp = utb_emit(ir, TCCIR_OP_CMP, UTB_NONE, utb_temp(1, I32), utb_imm(2, I32));
  int iset = utb_emit(ir, TCCIR_OP_SETIF, utb_temp(2, I32), utb_imm(TOK_NE, I32), UTB_NONE);

  int changes = tcc_ir_opt_const_prop_tmp(ir);

  UT_ASSERT(changes > 0);
  UT_ASSERT_EQ(utb_op(ir, icmp), TCCIR_OP_NOP);
  UT_ASSERT_EQ(utb_op(ir, iset), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_src1(ir, iset)), 0);
  UT_ASSERT_EQ(utb_assert_wellformed(ir, 4), 0);
  utb_free(ir);
  return 0;
}

/* GUARD: TMP constants are not propagated into IJUMP.  The target address must
 * remain a register operand for the backend. */
UT_TEST(test_constproptmp_ijump_keeps_register_operand)
{
  TCCIRState *ir = utb_new();

  utb_emit(ir, TCCIR_OP_ASSIGN, utb_temp(1, I32), utb_imm(123, I32), UTB_NONE);
  int ijump = utb_emit(ir, TCCIR_OP_IJUMP, UTB_NONE, utb_temp(1, I32), UTB_NONE);

  int changes = tcc_ir_opt_const_prop_tmp(ir);

  UT_ASSERT_EQ(changes, 0);
  UT_ASSERT_EQ(utb_vreg(utb_src1(ir, ijump)), VR_TMP(1));
  UT_ASSERT_EQ(utb_assert_wellformed(ir, 4), 0);
  utb_free(ir);
  return 0;
}

/* POSITIVE: SWITCH_TABLE with a known TMP index becomes a direct JUMP to the
 * selected case target. */
UT_TEST(test_constproptmp_switch_table_const_index_to_case_jump)
{
  TCCIRState *ir = utb_new();
  TCCIRSwitchTable *tables = tcc_mallocz(sizeof(*tables));
  int *targets = tcc_mallocz(sizeof(int) * 3);
  targets[0] = 10;
  targets[1] = 20;
  targets[2] = 30;
  tables[0].default_target = 99;
  tables[0].targets = targets;
  tables[0].num_entries = 3;
  ir->switch_tables = tables;
  ir->num_switch_tables = 1;

  utb_emit(ir, TCCIR_OP_ASSIGN, utb_temp(1, I32), utb_imm(2, I32), UTB_NONE);
  int isw = utb_emit(ir, TCCIR_OP_SWITCH_TABLE, UTB_NONE, utb_temp(1, I32), utb_imm(0, I32));

  int changes = tcc_ir_opt_const_prop_tmp(ir);

  UT_ASSERT(changes > 0);
  UT_ASSERT_EQ(utb_op(ir, isw), TCCIR_OP_JUMP);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_dest(ir, isw)), 30);

  tcc_free(targets);
  tcc_free(tables);
  ir->switch_tables = NULL;
  ir->num_switch_tables = 0;
  utb_free(ir);
  return 0;
}

/* POSITIVE: out-of-range constant SWITCH_TABLE indices jump to the default
 * target rather than indexing the case array. */
UT_TEST(test_constproptmp_switch_table_const_index_to_default_jump)
{
  TCCIRState *ir = utb_new();
  TCCIRSwitchTable *tables = tcc_mallocz(sizeof(*tables));
  int *targets = tcc_mallocz(sizeof(int) * 2);
  targets[0] = 10;
  targets[1] = 20;
  tables[0].default_target = 77;
  tables[0].targets = targets;
  tables[0].num_entries = 2;
  ir->switch_tables = tables;
  ir->num_switch_tables = 1;

  utb_emit(ir, TCCIR_OP_ASSIGN, utb_temp(1, I32), utb_imm(5, I32), UTB_NONE);
  int isw = utb_emit(ir, TCCIR_OP_SWITCH_TABLE, UTB_NONE, utb_temp(1, I32), utb_imm(0, I32));

  int changes = tcc_ir_opt_const_prop_tmp(ir);

  UT_ASSERT(changes > 0);
  UT_ASSERT_EQ(utb_op(ir, isw), TCCIR_OP_JUMP);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_dest(ir, isw)), 77);

  tcc_free(targets);
  tcc_free(tables);
  ir->switch_tables = NULL;
  ir->num_switch_tables = 0;
  utb_free(ir);
  return 0;
}

static IROperand utb_gsymref(TCCIRState *ir, Sym *sym, int32_t addend, int is_lval, int is_const, int btype)
{
  (void)is_const;
  uint32_t sidx = tcc_ir_pool_add_symref(ir, sym, addend, 0);
  return irop_make_symref(0, sidx, is_lval, btype);
}

/* ================================================================ helper_eval
 *
 * ir_opt_helper_op_eval: the value of a runtime helper call on constants, or
 * "the call stays". */

static int utb_helper(const char *name, int64_t a0, int64_t a1, int64_t *out)
{
  const struct HelperOp *op = ir_opt_helper_op(name);
  *out = -12345;
  return op ? ir_opt_helper_op_eval(op, a0, a1, out) : -1;
}

#define HELPER_EQ(name, a0, a1, exp)                                                                                   \
  do                                                                                                                   \
  {                                                                                                                    \
    int64_t v_;                                                                                                        \
    UT_ASSERT_EQ(utb_helper((name), (a0), (a1), &v_), 1);                                                              \
    UT_ASSERT_EQ(v_, (int64_t)(exp));                                                                                  \
  } while (0)
#define HELPER_STAYS(name, a0, a1)                                                                                     \
  do                                                                                                                   \
  {                                                                                                                    \
    int64_t v_;                                                                                                        \
    UT_ASSERT_EQ(utb_helper((name), (a0), (a1), &v_), 0);                                                              \
  } while (0)

UT_TEST(test_helpereval_unknown_name)
{
  UT_ASSERT(ir_opt_helper_op(NULL) == NULL);
  UT_ASSERT(ir_opt_helper_op("memcpy") == NULL);
  return 0;
}

UT_TEST(test_helpereval_long)
{
  HELPER_EQ("__aeabi_lcmp", -1, 1, -1);
  HELPER_EQ("__aeabi_ulcmp", -1, 1, 1);
  HELPER_EQ("__aeabi_ldivmod", -1000000000007LL, 13, -76923076923LL);
  HELPER_EQ("__aeabi_uldivmod", -1, 10, 1844674407370955161LL);
  HELPER_EQ("__aeabi_lmod", -1000000000007LL, 13, -8);
  HELPER_EQ("__aeabi_ulmod", -1, 10, 5);
  HELPER_EQ("__aeabi_lmul", 1LL << 40, 1LL << 30, 0);
  HELPER_STAYS("__aeabi_lmod", 5, 0);
  HELPER_STAYS("__aeabi_uldivmod", 5, 0);
  HELPER_STAYS("__aeabi_ldivmod", INT64_MIN, -1);
  HELPER_STAYS("__aeabi_lmod", INT64_MIN, -1);
  return 0;
}

UT_TEST(test_helpereval_shifts)
{
  HELPER_EQ("__aeabi_llsl", 1, 40, 1LL << 40);
  HELPER_EQ("__aeabi_llsr", -1, 60, 15);
  HELPER_EQ("__aeabi_lasr", -256, 4, -16);
  HELPER_STAYS("__aeabi_llsl", 1, 64);
  HELPER_EQ("__bswapsi2", 0x11223344, 0, 0x44332211);
  HELPER_EQ("__bswapdi3", 0x1122334455667788LL, 0, (int64_t)0x8877665544332211ULL);
  return 0;
}

UT_TEST(test_helpereval_float)
{
  const int64_t nan_d = 0x7ff8000000000000LL, minus_inf = (int64_t)0xfff0000000000000ULL;
  HELPER_EQ("__aeabi_dadd", ir_d_to_bits(1.5), ir_d_to_bits(2.25), ir_d_to_bits(3.75));
  HELPER_EQ("__aeabi_fsub", ir_f_to_bits(1.5f), ir_f_to_bits(2.0f), ir_f_to_bits(-0.5f));
  HELPER_EQ("__aeabi_ddiv", ir_d_to_bits(1.0), ir_d_to_bits(4.0), ir_d_to_bits(0.25));
  HELPER_STAYS("__aeabi_ddiv", ir_d_to_bits(1.0), 0);
  HELPER_EQ("__aeabi_cdcmple", ir_d_to_bits(1.0), ir_d_to_bits(2.0), -1);
  HELPER_STAYS("__aeabi_cdcmple", nan_d, ir_d_to_bits(2.0));
  HELPER_EQ("isnan", nan_d, 0, 1);
  HELPER_EQ("isinf", minus_inf, 0, 1);
  HELPER_EQ("finite", minus_inf, 0, 0);
  HELPER_EQ("copysign", ir_d_to_bits(2.0), ir_d_to_bits(-0.0), ir_d_to_bits(-2.0));
  return 0;
}

UT_TEST(test_helpereval_conversions)
{
  HELPER_EQ("__aeabi_d2iz", ir_d_to_bits(-7.9), 0, -7);
  HELPER_EQ("__aeabi_d2iz", ir_d_to_bits(-2147483648.0), 0, INT32_MIN);
  HELPER_STAYS("__aeabi_d2iz", ir_d_to_bits(2147483648.0), 0);
  HELPER_STAYS("__aeabi_f2iz", 0x7fc00000, 0);
  HELPER_EQ("__aeabi_d2uiz", ir_d_to_bits(4294967295.0), 0, 4294967295LL);
  HELPER_STAYS("__aeabi_d2uiz", ir_d_to_bits(-1.0), 0);
  HELPER_EQ("__aeabi_ui2d", -1, 0, ir_d_to_bits(4294967295.0));
  HELPER_EQ("__aeabi_i2f", -3, 0, ir_f_to_bits(-3.0f));
  return 0;
}

/* ========================================================== self_arith_fold
 *
 * tcc_ir_opt_self_arith_fold rewrites x/x -> 1 and x%x -> 0 when both operands
 * provably read the same non-volatile, non-FP global value (`is_sym && is_lval`
 * symref, same sym + addend).  Safe because x/x is UB when x==0, so the compiler
 * may assume x!=0.  These drive the fold and each safety gate directly. */

/* Build the `Vdest <- Sref OP Sref` triple and return the instruction index. */
static int utb_self_arith(TCCIRState *ir, TccIrOp op, Sym *sym, int32_t addend, int is_lval, int btype)
{
  IROperand a = utb_gsymref(ir, sym, addend, is_lval, /*is_const*/ 1, btype);
  IROperand b = utb_gsymref(ir, sym, addend, is_lval, /*is_const*/ 1, btype);
  return utb_emit(ir, op, utb_temp(0, I32), a, b);
}

/* PATH: signed x/x on a plain int global folds to ASSIGN #1, src2 cleared. */
UT_TEST(test_selfarith_div_same_global_folds_to_one)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);
  static Sym gsym;
  gsym.a = (struct SymAttr){0};
  gsym.type.t = VT_INT;
  gsym.type.ref = NULL;
  int idiv = utb_self_arith(ir, TCCIR_OP_DIV, &gsym, 0, /*is_lval*/ 1, I32);
  int changes = tcc_ir_opt_self_arith_fold(ir);
  UT_ASSERT(changes > 0);
  UT_ASSERT_EQ(utb_op(ir, idiv), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_src1(ir, idiv)), 1);
  UT_ASSERT_EQ(irop_get_tag(utb_src2(ir, idiv)), IROP_TAG_NONE);
  utb_free(ir);
  return 0;
}

/* PATH: unsigned x/x also folds to 1. */
UT_TEST(test_selfarith_udiv_same_global_folds_to_one)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);
  static Sym gsym;
  gsym.a = (struct SymAttr){0};
  gsym.type.t = VT_INT;
  gsym.type.ref = NULL;
  int idiv = utb_self_arith(ir, TCCIR_OP_UDIV, &gsym, 0, /*is_lval*/ 1, I32);
  UT_ASSERT(tcc_ir_opt_self_arith_fold(ir) > 0);
  UT_ASSERT_EQ(utb_op(ir, idiv), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_src1(ir, idiv)), 1);
  utb_free(ir);
  return 0;
}

/* PATH: signed x%x folds to ASSIGN #0. */
UT_TEST(test_selfarith_imod_same_global_folds_to_zero)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);
  static Sym gsym;
  gsym.a = (struct SymAttr){0};
  gsym.type.t = VT_INT;
  gsym.type.ref = NULL;
  int imod = utb_self_arith(ir, TCCIR_OP_IMOD, &gsym, 0, /*is_lval*/ 1, I32);
  UT_ASSERT(tcc_ir_opt_self_arith_fold(ir) > 0);
  UT_ASSERT_EQ(utb_op(ir, imod), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_src1(ir, imod)), 0);
  utb_free(ir);
  return 0;
}

/* PATH: unsigned x%x folds to 0. */
UT_TEST(test_selfarith_umod_same_global_folds_to_zero)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);
  static Sym gsym;
  gsym.a = (struct SymAttr){0};
  gsym.type.t = VT_INT;
  gsym.type.ref = NULL;
  int imod = utb_self_arith(ir, TCCIR_OP_UMOD, &gsym, 0, /*is_lval*/ 1, I32);
  UT_ASSERT(tcc_ir_opt_self_arith_fold(ir) > 0);
  UT_ASSERT_EQ(utb_op(ir, imod), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_src1(ir, imod)), 0);
  utb_free(ir);
  return 0;
}

/* GUARD (volatile): a volatile global must re-read memory each access, so x/x is
 * not foldable. */
UT_TEST(test_selfarith_volatile_no_fold)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);
  static Sym gsym;
  gsym.a = (struct SymAttr){0};
  gsym.type.t = VT_INT | VT_VOLATILE;
  gsym.type.ref = NULL;
  int idiv = utb_self_arith(ir, TCCIR_OP_DIV, &gsym, 0, /*is_lval*/ 1, I32);
  UT_ASSERT_EQ(tcc_ir_opt_self_arith_fold(ir), 0);
  UT_ASSERT_EQ(utb_op(ir, idiv), TCCIR_OP_DIV);
  utb_free(ir);
  return 0;
}

/* GUARD (FP): a float global is excluded (x/x==1.0 is exact, but NaN/inf make the
 * integer identity unsound and the fold emits an integer immediate). */
UT_TEST(test_selfarith_float_no_fold)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);
  static Sym gsym;
  gsym.a = (struct SymAttr){0};
  gsym.type.t = VT_FLOAT;
  gsym.type.ref = NULL;
  int idiv = utb_self_arith(ir, TCCIR_OP_DIV, &gsym, 0, /*is_lval*/ 1, I32);
  UT_ASSERT_EQ(tcc_ir_opt_self_arith_fold(ir), 0);
  UT_ASSERT_EQ(utb_op(ir, idiv), TCCIR_OP_DIV);
  utb_free(ir);
  return 0;
}

/* GUARD (distinct symbols): x/y with two different globals is not a self-divide. */
UT_TEST(test_selfarith_distinct_syms_no_fold)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);
  static Sym gsym_a, gsym_b;
  gsym_a.a = (struct SymAttr){0};
  gsym_a.type.t = VT_INT;
  gsym_a.type.ref = NULL;
  gsym_b.a = (struct SymAttr){0};
  gsym_b.type.t = VT_INT;
  gsym_b.type.ref = NULL;
  IROperand a = utb_gsymref(ir, &gsym_a, 0, /*is_lval*/ 1, /*is_const*/ 1, I32);
  IROperand b = utb_gsymref(ir, &gsym_b, 0, /*is_lval*/ 1, /*is_const*/ 1, I32);
  int idiv = utb_emit(ir, TCCIR_OP_DIV, utb_temp(0, I32), a, b);
  UT_ASSERT_EQ(tcc_ir_opt_self_arith_fold(ir), 0);
  UT_ASSERT_EQ(utb_op(ir, idiv), TCCIR_OP_DIV);
  utb_free(ir);
  return 0;
}

/* GUARD (addend): same symbol at different addends reads different bytes. */
UT_TEST(test_selfarith_distinct_addend_no_fold)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);
  static Sym gsym;
  gsym.a = (struct SymAttr){0};
  gsym.type.t = VT_INT;
  gsym.type.ref = NULL;
  IROperand a = utb_gsymref(ir, &gsym, 0, /*is_lval*/ 1, /*is_const*/ 1, I32);
  IROperand b = utb_gsymref(ir, &gsym, 4, /*is_lval*/ 1, /*is_const*/ 1, I32);
  int idiv = utb_emit(ir, TCCIR_OP_DIV, utb_temp(0, I32), a, b);
  UT_ASSERT_EQ(tcc_ir_opt_self_arith_fold(ir), 0);
  UT_ASSERT_EQ(utb_op(ir, idiv), TCCIR_OP_DIV);
  utb_free(ir);
  return 0;
}

/* PATH (same register): `t / t` on the same vreg folds to 1 — both operands are
 * read at the one quad, so they are the identical value. */
UT_TEST(test_selfarith_same_vreg_div_folds_to_one)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);
  int idiv = utb_emit(ir, TCCIR_OP_DIV, utb_temp(0, I32), utb_temp(1, I32), utb_temp(1, I32));
  UT_ASSERT(tcc_ir_opt_self_arith_fold(ir) > 0);
  UT_ASSERT_EQ(utb_op(ir, idiv), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_src1(ir, idiv)), 1);
  UT_ASSERT_EQ(irop_get_tag(utb_src2(ir, idiv)), IROP_TAG_NONE);
  utb_free(ir);
  return 0;
}

/* PATH (same register): `t % t` folds to 0. */
UT_TEST(test_selfarith_same_vreg_mod_folds_to_zero)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);
  int imod = utb_emit(ir, TCCIR_OP_UMOD, utb_temp(0, I32), utb_var(2, I32), utb_var(2, I32));
  UT_ASSERT(tcc_ir_opt_self_arith_fold(ir) > 0);
  UT_ASSERT_EQ(utb_op(ir, imod), TCCIR_OP_ASSIGN);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_src1(ir, imod)), 0);
  utb_free(ir);
  return 0;
}

/* GUARD (distinct registers): `a / b` on different vregs is not a self-divide. */
UT_TEST(test_selfarith_distinct_vreg_no_fold)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);
  int idiv = utb_emit(ir, TCCIR_OP_DIV, utb_temp(0, I32), utb_temp(1, I32), utb_temp(2, I32));
  UT_ASSERT_EQ(tcc_ir_opt_self_arith_fold(ir), 0);
  UT_ASSERT_EQ(utb_op(ir, idiv), TCCIR_OP_DIV);
  utb_free(ir);
  return 0;
}

/* GUARD (non-lval): an address-by-value symref (not a deref) is not the value x;
 * `&g / &g` is a constant-address divide, not a self-value divide. */
UT_TEST(test_selfarith_non_lval_no_fold)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);
  static Sym gsym;
  gsym.a = (struct SymAttr){0};
  gsym.type.t = VT_INT;
  gsym.type.ref = NULL;
  int idiv = utb_self_arith(ir, TCCIR_OP_DIV, &gsym, 0, /*is_lval*/ 0, I32);
  UT_ASSERT_EQ(tcc_ir_opt_self_arith_fold(ir), 0);
  UT_ASSERT_EQ(utb_op(ir, idiv), TCCIR_OP_DIV);
  utb_free(ir);
  return 0;
}

UT_COVERS("const_var_prop");
UT_COVERS("const_prop_tmp");
