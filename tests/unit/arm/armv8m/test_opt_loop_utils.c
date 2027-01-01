/*
 *  test_opt_loop_utils.c - suite for ir/opt_loop_utils.c
 *
 *  Covers the two pure helpers exhaustively (signed_to_unsigned_cond,
 *  compute_trip_count — where arithmetic/overflow bugs hide) plus the
 *  IR-coupled loop-analysis entry points that the unroll/SR passes build on
 *  (find_induction_vars_ex, find_loop_exit_condition).
 *
 *  The pure-function tests are invariant/bug-hunt style: they assert the
 *  mathematically correct trip count for each condition shape and the
 *  overflow behaviour the int cast produces.
 */

#include "ir_build.h"

#include "ut.h"
#include "opt_loop_utils.h"

#define I32 IROP_BTYPE_INT32

/* Condition-token values used by the IR (see tcc.h TOK_*; mirrored from
 * signed_to_unsigned_cond in opt_loop_utils.c). */
#define UT_LT 0x9c
#define UT_GE 0x9d
#define UT_LE 0x9e
#define UT_GT 0x9f
#define UT_EQ 0x94
#define UT_NE 0x95
#define UT_ULT 0x92
#define UT_UGE 0x93
#define UT_ULE 0x96
#define UT_UGT 0x97

#define VR_VAR(n) irop_get_vreg(utb_var(n, I32))
#define VR_TEMP(n) irop_get_vreg(utb_temp(n, I32))

/* Build a minimal IRLoop over [start,end] with the given preheader. */
static IRLoop utb_loop(int header, int start, int end, int preheader)
{
  IRLoop L;
  memset(&L, 0, sizeof L);
  L.header_idx = header;
  L.start_idx = start;
  L.end_idx = end;
  L.preheader_idx = preheader;
  L.body_instrs = NULL;
  L.num_body_instrs = 0;
  L.body_instrs_capacity = 0;
  L.depth = 1;
  return L;
}

/* Initialise the temp-vreg live-interval pool (mirrors test_ir_vreg.c's
 * ut_init_intervals).  Needed by any test that reaches tcc_ir_vreg_alloc_temp
 * (try_eliminate_iv_counter's end_vreg allocation) — without it,
 * temporary_variables_live_intervals_size stays 0 and the growth arithmetic
 * in tcc_ir_vreg_alloc_temp (size <<= 1) never actually grows the buffer. */
#define UTB_INTERVAL_INIT_SIZE 8
/* `reserved` pre-bumps next_temporary_variable so that any TEMP vregs the
 * test hand-constructs at positions [0, reserved) are treated as already
 * allocated — a subsequent tcc_ir_vreg_alloc_temp() call (e.g. inside
 * try_eliminate_iv_counter's end_vreg allocation) then returns a FRESH
 * position starting at `reserved`, instead of colliding with a hand-picked
 * TEMP the test is using to simulate a pre-existing pointer vreg. */
static void utb_init_temp_intervals(TCCIRState *ir, int reserved)
{
  ir->next_temporary_variable = reserved;
  tcc_ir_temp_intervals_resize(ir, UTB_INTERVAL_INIT_SIZE);
}

/* ============================================ signed_to_unsigned_cond */

UT_TEST(test_s2u_signed_mappings)
{
  UT_ASSERT_EQ(signed_to_unsigned_cond(UT_LT), UT_ULT);
  UT_ASSERT_EQ(signed_to_unsigned_cond(UT_GE), UT_UGE);
  UT_ASSERT_EQ(signed_to_unsigned_cond(UT_LE), UT_ULE);
  UT_ASSERT_EQ(signed_to_unsigned_cond(UT_GT), UT_UGT);
  return 0;
}

UT_TEST(test_s2u_eq_ne_unchanged)
{
  UT_ASSERT_EQ(signed_to_unsigned_cond(UT_EQ), UT_EQ);
  UT_ASSERT_EQ(signed_to_unsigned_cond(UT_NE), UT_NE);
  return 0;
}

UT_TEST(test_s2u_already_unsigned_passthrough)
{
  UT_ASSERT_EQ(signed_to_unsigned_cond(UT_ULT), UT_ULT);
  UT_ASSERT_EQ(signed_to_unsigned_cond(UT_UGE), UT_UGE);
  UT_ASSERT_EQ(signed_to_unsigned_cond(UT_ULE), UT_ULE);
  UT_ASSERT_EQ(signed_to_unsigned_cond(UT_UGT), UT_UGT);
  return 0;
}

UT_TEST(test_s2u_unknown_token_returns_minus_one)
{
  UT_ASSERT_EQ(signed_to_unsigned_cond(0x00), -1);
  UT_ASSERT_EQ(signed_to_unsigned_cond(0xFF), -1);
  UT_ASSERT_EQ(signed_to_unsigned_cond(0x40), -1);
  return 0;
}

/* ============================================ compute_trip_count (invariants) */

UT_TEST(test_trip_count_invalid_step)
{
  UT_ASSERT_EQ(compute_trip_count(0, 10, 0, UT_GE), -1);
  UT_ASSERT_EQ(compute_trip_count(0, 10, -1, UT_GE), -1);
  return 0;
}

UT_TEST(test_trip_count_ge_divisible)
{
  /* for(i=0; i<10; i+=2): trips = ceil(10/2) = 5 */
  UT_ASSERT_EQ(compute_trip_count(0, 10, 2, UT_GE), 5);
  UT_ASSERT_EQ(compute_trip_count(0, 10, 2, UT_UGE), 5); /* unsigned same */
  return 0;
}

UT_TEST(test_trip_count_ge_nondivisible_rounds_up)
{
  /* ceil(10/3) = 4 : i = 0,3,6,9 (exit when i>=10) */
  UT_ASSERT_EQ(compute_trip_count(0, 10, 3, UT_GE), 4);
  return 0;
}

UT_TEST(test_trip_count_ge_range_zero_and_negative)
{
  UT_ASSERT_EQ(compute_trip_count(5, 5, 1, UT_GE), 0);  /* i>=limit at entry */
  UT_ASSERT_EQ(compute_trip_count(10, 5, 1, UT_GE), 0); /* range<0 */
  return 0;
}

UT_TEST(test_trip_count_gt_divisible_and_nondivisible)
{
  /* for(i=0; i<=10; i+=2): i=0,2,4,6,8,10 -> 6 = 10/2+1 */
  UT_ASSERT_EQ(compute_trip_count(0, 10, 2, UT_GT), 6);
  /* i=0,3,6,9 (<=10) -> 4 = 10/3+1 */
  UT_ASSERT_EQ(compute_trip_count(0, 10, 3, UT_GT), 4);
  return 0;
}

UT_TEST(test_trip_count_gt_range_zero_and_negative)
{
  UT_ASSERT_EQ(compute_trip_count(5, 5, 1, UT_GT), 1);  /* i=5<=5 once */
  UT_ASSERT_EQ(compute_trip_count(10, 5, 1, UT_GT), 0); /* range<0 */
  return 0;
}

UT_TEST(test_trip_count_equality_exit_not_computable)
{
  /* The trip count of an equality exit depends on whether the test sits before
   * or after the increment, which this helper cannot see: -1 for both.  Exit
   * when i != C in particular runs once or twice, never C - init trips. */
  UT_ASSERT_EQ(compute_trip_count(0, 3, 1, UT_NE), -1);
  UT_ASSERT_EQ(compute_trip_count(2, 3, 1, UT_NE), -1);
  UT_ASSERT_EQ(compute_trip_count(0, 10, 2, UT_EQ), -1);
  UT_ASSERT_EQ(compute_trip_count(5, 5, 1, UT_EQ), -1);
  return 0;
}

UT_TEST(test_trip_count_unsupported_cond)
{
  UT_ASSERT_EQ(compute_trip_count(0, 10, 1, UT_LT), -1);
  UT_ASSERT_EQ(compute_trip_count(0, 10, 1, 0x00), -1);
  return 0;
}

UT_TEST(test_trip_count_huge_range_overflows_int_to_minus_one)
{
  /* init=INT_MIN, limit=INT_MAX, step=1: range = 2^32-1 (fits int64), but the
   * (int) cast of 4294967295 yields -1.  The function thus reports "cannot
   * compute" for a ~4-billion-iteration loop — conservative-safe (the caller
   * will not attempt to unroll it).  This pins the documented behaviour. */
  int r = compute_trip_count((int)0x80000000, (int)0x7fffffff, 1, UT_GE);
  UT_ASSERT_EQ(r, -1);
  return 0;
}

/* ============================================ find_loop_exit_condition */

UT_TEST(test_find_exit_top_tested)
{
  /* Header CMP V0,#10; JUMPIF GE -> 99 (exit outside loop). */
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(0, I32), UTB_NONE); /* 0 */
  utb_emit(ir, TCCIR_OP_CMP, UTB_NONE, utb_var(0, I32), utb_imm(10, I32));   /* 1 header */
  utb_emit(ir, TCCIR_OP_JUMPIF, utb_imm(99, I32), utb_imm(UT_GE, I32), UTB_NONE); /* 2 exit */
  utb_emit(ir, TCCIR_OP_ADD, utb_var(0, I32), utb_var(0, I32), utb_imm(1, I32));  /* 3 */
  utb_emit(ir, TCCIR_OP_JUMP, utb_imm(1, I32), UTB_NONE, UTB_NONE);           /* 4 back-edge */
  IRLoop L = utb_loop(1, 1, 4, 0);

  int cmp = -1, jmp = -1, limit = -1, cond = -1, exit_t = -1;
  int found = find_loop_exit_condition(ir, &L, VR_VAR(0), &cmp, &jmp, &limit, &cond, &exit_t);

  UT_ASSERT_EQ(found, 1);
  UT_ASSERT_EQ(cmp, 1);
  UT_ASSERT_EQ(jmp, 2);
  UT_ASSERT_EQ(limit, 10);
  UT_ASSERT_EQ(cond, UT_GE);
  UT_ASSERT_EQ(exit_t, 99);
  utb_free(ir);
  return 0;
}

UT_TEST(test_find_exit_bottom_tested_rotated)
{
  /* Rotated loop: body, then `CMP V0,#10; JUMPIF LT -> header` (back-edge).
   * The condition is inverted (LT continue -> GE exit). */
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(0, I32), UTB_NONE); /* 0 preheader */
  utb_emit(ir, TCCIR_OP_ADD, utb_var(0, I32), utb_var(0, I32), utb_imm(1, I32)); /* 1 header/body */
  utb_emit(ir, TCCIR_OP_CMP, UTB_NONE, utb_var(0, I32), utb_imm(10, I32));   /* 2 */
  utb_emit(ir, TCCIR_OP_JUMPIF, utb_imm(1, I32), utb_imm(UT_LT, I32), UTB_NONE); /* 3 back-edge */
  utb_emit(ir, TCCIR_OP_NOP, UTB_NONE, UTB_NONE, UTB_NONE);                  /* 4 fall-through exit */
  IRLoop L = utb_loop(1, 1, 3, 0);

  int cmp = -1, jmp = -1, limit = -1, cond = -1, exit_t = -1;
  int found = find_loop_exit_condition(ir, &L, VR_VAR(0), &cmp, &jmp, &limit, &cond, &exit_t);

  UT_ASSERT_EQ(found, 1);
  UT_ASSERT_EQ(cmp, 2);
  UT_ASSERT_EQ(limit, 10);
  UT_ASSERT_EQ(cond, UT_GE); /* inverted from LT */
  UT_ASSERT_EQ(exit_t, 4);   /* fall-through past JUMPIF */
  utb_free(ir);
  return 0;
}

UT_TEST(test_find_exit_cmp_not_on_iv_not_found)
{
  /* CMP is on a different vreg than the IV -> not the exit condition. */
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(0, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_CMP, UTB_NONE, utb_var(1, I32), utb_imm(10, I32)); /* not V0 */
  utb_emit(ir, TCCIR_OP_JUMPIF, utb_imm(99, I32), utb_imm(UT_GE, I32), UTB_NONE);
  IRLoop L = utb_loop(1, 1, 2, 0);

  int cmp, jmp, limit, cond, exit_t;
  UT_ASSERT_EQ(find_loop_exit_condition(ir, &L, VR_VAR(0), &cmp, &jmp, &limit, &cond, &exit_t), 0);
  utb_free(ir);
  return 0;
}

UT_TEST(test_find_exit_no_jumpif_after_cmp_not_found)
{
  /* CMP not immediately followed by JUMPIF -> not matched. */
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(0, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_CMP, UTB_NONE, utb_var(0, I32), utb_imm(10, I32));
  utb_emit(ir, TCCIR_OP_ADD, utb_var(0, I32), utb_var(0, I32), utb_imm(1, I32)); /* not JUMPIF */
  utb_emit(ir, TCCIR_OP_JUMPIF, utb_imm(99, I32), utb_imm(UT_GE, I32), UTB_NONE);
  IRLoop L = utb_loop(1, 1, 3, 0);

  int cmp, jmp, limit, cond, exit_t;
  UT_ASSERT_EQ(find_loop_exit_condition(ir, &L, VR_VAR(0), &cmp, &jmp, &limit, &cond, &exit_t), 0);
  utb_free(ir);
  return 0;
}

/* ============================================ insert_instr_at */

UT_TEST(test_insert_instr_at_end_clears_stale_slot)
{
  /* The slot past the last instruction is raw realloc memory; a stray
   * align_target there made the emitted code depend on heap contents. */
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);
  ir->compact_instructions_size = UTB_MAX_INSTR;
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(0, I32), UTB_NONE);

  int n = ir->next_instruction_index;
  memset(&ir->compact_instructions[n], 0xff, sizeof(IRQuadCompact));
  UT_ASSERT_EQ(insert_instr_at(ir, n, TCCIR_OP_ADD, utb_temp(5, I32), utb_imm(7, I32), utb_imm(9, I32)), n);

  const IRQuadCompact *q = &ir->compact_instructions[n];
  UT_ASSERT_EQ(utb_op(ir, n), TCCIR_OP_ADD);
  UT_ASSERT_EQ(q->align_target, 0);
  UT_ASSERT_EQ(q->unreachable, 0);
  UT_ASSERT_EQ(q->is_variadic_call, 0);
  UT_ASSERT_EQ(q->is_jump_target, 0);
  utb_free(ir);
  return 0;
}

UT_TEST(test_insert_instr_at_shifts_and_retargets_jumps)
{
  /*   0: ASSIGN V0 = #0
   *   1: JUMP -> 0        (target BEFORE pos=2 -> must NOT shift)
   *   2: JUMP -> 3        (target AT/AFTER pos=2 -> must shift to 4)
   *   3: NOP
   * insert_instr_at(ir, pos=2, ADD, ...) inserts a new instruction at index 2,
   * pushing the old [2,3] down to [3,4], and retargets any JUMP/JUMPIF whose
   * destination was >= pos. */
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);
  ir->compact_instructions_size = UTB_MAX_INSTR;

  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(0, I32), UTB_NONE); /* 0 */
  utb_emit(ir, TCCIR_OP_JUMP, utb_imm(0, I32), UTB_NONE, UTB_NONE);          /* 1 target=0 (< pos) */
  utb_emit(ir, TCCIR_OP_JUMP, utb_imm(3, I32), UTB_NONE, UTB_NONE);          /* 2 target=3 (>= pos) */
  utb_emit(ir, TCCIR_OP_NOP, UTB_NONE, UTB_NONE, UTB_NONE);                  /* 3 */

  int max_orig_before = ir->max_orig_index;
  int n_before = ir->next_instruction_index;

  IROperand dest = utb_temp(5, I32);
  IROperand src1 = utb_imm(7, I32);
  IROperand src2 = utb_imm(9, I32);
  int pos = insert_instr_at(ir, 2, TCCIR_OP_ADD, dest, src1, src2);

  UT_ASSERT_EQ(pos, 2);
  UT_ASSERT_EQ(ir->next_instruction_index, n_before + 1);

  /* New instruction at index 2. */
  UT_ASSERT_EQ(utb_op(ir, 2), TCCIR_OP_ADD);
  UT_ASSERT_EQ(utb_vreg(utb_dest(ir, 2)), utb_vreg(dest));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_src1(ir, 2)), 7);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_src2(ir, 2)), 9);
  /* Fresh orig_index, strictly greater than anything used before. */
  UT_ASSERT(ir->compact_instructions[2].orig_index > max_orig_before);
  UT_ASSERT_EQ(ir->max_orig_index, max_orig_before + 1);

  /* Old index1 (JUMP->0, target < pos) is unchanged (still at index1, target
   * still 0). */
  UT_ASSERT_EQ(utb_op(ir, 1), TCCIR_OP_JUMP);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_dest(ir, 1)), 0);

  /* Old index2 (JUMP->3) shifted to index3; its target (3 >= pos) retargeted
   * to 4. */
  UT_ASSERT_EQ(utb_op(ir, 3), TCCIR_OP_JUMP);
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_dest(ir, 3)), 4);

  /* Old index3 (NOP) shifted to index4. */
  UT_ASSERT_EQ(utb_op(ir, 4), TCCIR_OP_NOP);

  utb_free(ir);
  return 0;
}

/* ============================================ find_loop_exit_condition_op */

UT_TEST(test_find_exit_op_immediate_limit_matches_int_version)
{
  /* Same shape as test_find_exit_top_tested: the _op variant must find the
   * same CMP/JUMPIF/cond/exit and report the limit as an immediate operand. */
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(0, I32), UTB_NONE); /* 0 */
  utb_emit(ir, TCCIR_OP_CMP, UTB_NONE, utb_var(0, I32), utb_imm(10, I32));   /* 1 */
  utb_emit(ir, TCCIR_OP_JUMPIF, utb_imm(99, I32), utb_imm(UT_GE, I32), UTB_NONE); /* 2 */
  utb_emit(ir, TCCIR_OP_ADD, utb_var(0, I32), utb_var(0, I32), utb_imm(1, I32));  /* 3 */
  utb_emit(ir, TCCIR_OP_JUMP, utb_imm(1, I32), UTB_NONE, UTB_NONE);           /* 4 */
  IRLoop L = utb_loop(1, 1, 4, 0);

  int cmp = -1, jmp = -1, cond = -1, exit_t = -1;
  IROperand limit_op;
  int found = find_loop_exit_condition_op(ir, &L, VR_VAR(0), &cmp, &jmp, &limit_op, &cond, &exit_t);

  UT_ASSERT_EQ(found, 1);
  UT_ASSERT_EQ(cmp, 1);
  UT_ASSERT_EQ(jmp, 2);
  UT_ASSERT(irop_is_immediate(limit_op));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, limit_op), 10);
  UT_ASSERT_EQ(cond, UT_GE);
  UT_ASSERT_EQ(exit_t, 99);
  utb_free(ir);
  return 0;
}

UT_TEST(test_find_exit_op_symbolic_vreg_limit)
{
  /* `for (i=0; i<n; i++)` where n is a plain vreg (symbolic, non-immediate
   * limit) — the feature find_loop_exit_condition (int-only) cannot handle. */
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(0, I32), UTB_NONE); /* 0 i=0 */
  utb_emit(ir, TCCIR_OP_CMP, UTB_NONE, utb_var(0, I32), utb_var(1, I32));    /* 1 CMP i, n */
  utb_emit(ir, TCCIR_OP_JUMPIF, utb_imm(99, I32), utb_imm(UT_GE, I32), UTB_NONE); /* 2 */
  utb_emit(ir, TCCIR_OP_ADD, utb_var(0, I32), utb_var(0, I32), utb_imm(1, I32));  /* 3 */
  utb_emit(ir, TCCIR_OP_JUMP, utb_imm(1, I32), UTB_NONE, UTB_NONE);           /* 4 */
  IRLoop L = utb_loop(1, 1, 4, 0);

  int cmp = -1, jmp = -1, cond = -1, exit_t = -1;
  IROperand limit_op;
  int found = find_loop_exit_condition_op(ir, &L, VR_VAR(0), &cmp, &jmp, &limit_op, &cond, &exit_t);

  UT_ASSERT_EQ(found, 1);
  UT_ASSERT_EQ(cmp, 1);
  UT_ASSERT(!irop_is_immediate(limit_op));
  UT_ASSERT_EQ(utb_vreg(limit_op), VR_VAR(1));
  UT_ASSERT_EQ(cond, UT_GE);
  utb_free(ir);
  return 0;
}

UT_TEST(test_find_exit_op_lval_limit_rejected)
{
  /* CMP i, *ptr (an lval dereference as src2) — not a "simple vreg" per
   * src2_is_simple_vreg's is_lval guard, so this CMP must NOT match. */
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_var(0, I32), utb_imm(0, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_CMP, UTB_NONE, utb_var(0, I32), utb_lval(utb_var(1, I32))); /* 1 CMP i, *p */
  utb_emit(ir, TCCIR_OP_JUMPIF, utb_imm(99, I32), utb_imm(UT_GE, I32), UTB_NONE);
  IRLoop L = utb_loop(1, 1, 2, 0);

  int cmp, jmp, cond, exit_t;
  IROperand limit_op;
  UT_ASSERT_EQ(find_loop_exit_condition_op(ir, &L, VR_VAR(0), &cmp, &jmp, &limit_op, &cond, &exit_t), 0);
  utb_free(ir);
  return 0;
}

UT_COVERS("signed_to_unsigned_cond");
UT_COVERS("compute_trip_count");
UT_COVERS("find_loop_exit_condition");
UT_COVERS("find_loop_exit_condition_op");
UT_COVERS("insert_instr_at");
