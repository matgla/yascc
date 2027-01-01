/*
 *  test_opt_constfold.c - suite for ir/opt_constfold.c
 *
 *  Covers the name-gated call-folding pass from ir/opt_constfold.c:
 *
 *    - tcc_ir_opt_self_copy_elim   : NOPs a memcpy/memmove (or AAPCS aligned
 *      variant) call whose dst and src arguments are the same pure expression
 *      (a self-copy).  FUNCCALLVAL is rewritten to `ASSIGN dst`, FUNCCALLVOID
 *      to NOP, and the param marshalling is NOP'd.
 *
 *  HARNESS NOTES:
 *  The pass is name-gated via get_tok_str(callee->v).  The unit-test harness
 *  provides a settable token->name table (utb_set_tok_str), so self_copy_elim
 *  can be driven to its positive fold.
 *
 *  These are isolated tests: a hand-built IR sequence is run through the bare
 *  pass entry point and the resulting instructions are inspected directly.
 */

#include "ir_build.h"

#include "ut.h"

/* Pass entry points (declared in ir/opt.h; forward-declared to avoid pulling in
 * the optimizer engine headers). */
int tcc_ir_opt_const_string_calls(TCCIRState *ir);
int tcc_ir_opt_const_call_replace(TCCIRState *ir);
int tcc_ir_opt_switch_call_replace(TCCIRState *ir);

/* Frontend link stubs (sym_push2 / external_global_sym / tok_alloc_const /
 * global_stack / elfsym) now live in stubs.c so the combined unit-test link
 * has a single definition. */

#define I32 IROP_BTYPE_INT32
#define I64 IROP_BTYPE_INT64
#define F32 IROP_BTYPE_FLOAT32
#define F64 IROP_BTYPE_FLOAT64

#define VR_TMP(p) TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, (p))

/* ----------------------------------------------------------- helpers */

/* Build a SYMREF operand whose token is `tok`, so multiple callees in one test
 * can be mapped to distinct names via utb_set_tok_str(). */
static IROperand utb_callee_named(TCCIRState *ir, Sym *sym, int tok)
{
  sym->v = tok;
  uint32_t sidx = tcc_ir_pool_add_symref(ir, sym, 0, 0);
  return irop_make_symref(0, sidx, 0, I32);
}

/* Build a SYMREF operand carrying a freshly-pooled callee Sym.  By default the
 * token maps to "?" (no fold), but callers may use utb_set_tok_str(sym->v, name)
 * before running the pass to exercise the real positive fold. */
static IROperand utb_callee(TCCIRState *ir, Sym *sym)
{
  return utb_callee_named(ir, sym, 0);
}

static void utb_reset_ipc_caches(void)
{
  tcc_state->func_const_result_cache_count = 0;
  tcc_ir_free_switch_func_cache(tcc_state);
}

/* Allocate zeroed live-interval arrays so the addrof passes' Phase-3
 * tcc_ir_vreg_live_interval() (which exit(1)s on an out-of-bounds vreg) is safe.
 * All flags default to 0 (scalar, not addrtaken). */
static void utb_alloc_param_intervals(TCCIRState *ir, int count)
{
  ir->parameters_live_intervals = (IRLiveInterval *)tcc_mallocz(sizeof(IRLiveInterval) * count);
  ir->parameters_live_intervals_size = count;
}

static void utb_alloc_var_intervals(TCCIRState *ir, int count)
{
  ir->variables_live_intervals = (IRLiveInterval *)tcc_mallocz(sizeof(IRLiveInterval) * count);
  ir->variables_live_intervals_size = count;
}


/* --------------------------------------------------- const_string_calls */

/* GUARD: callee resolves to a Sym but its name is not a string builtin, so
 * resolve_str_builtin_id() returns STRBI_UNKNOWN and the call is left intact. */
UT_TEST(test_const_string_calls_unknown_builtin_no_fold)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);

  static Sym callee_sym;
  IROperand callee = utb_callee_named(ir, &callee_sym, 60);
  utb_set_tok_str(60, "not_a_builtin");

  const int call_id = 1;
  utb_emit(ir, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, utb_temp(0, I32),
           utb_imm((int32_t)TCCIR_ENCODE_PARAM(call_id, 0), I32));
  int i_call = utb_emit(ir, TCCIR_OP_FUNCCALLVAL, utb_temp(1, I32), callee,
                        utb_imm((int32_t)TCCIR_ENCODE_CALL(call_id, 1), I32));

  int changes = tcc_ir_opt_const_string_calls(ir);

  UT_ASSERT_EQ(changes, 0);
  UT_ASSERT_EQ(utb_op(ir, i_call), TCCIR_OP_FUNCCALLVAL);

  utb_set_tok_str(60, NULL);
  utb_free(ir);
  return 0;
}

/* GUARD: src1 of the call is an immediate (not a SYMREF) so irop_get_sym_ex()
 * returns NULL; the !callee early-out leaves the call untouched. */
UT_TEST(test_const_string_calls_null_callee_no_fold)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);

  const int call_id = 1;
  utb_emit(ir, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, utb_imm(0, I32),
           utb_imm((int32_t)TCCIR_ENCODE_PARAM(call_id, 0), I32));
  int i_call = utb_emit(ir, TCCIR_OP_FUNCCALLVAL, utb_temp(1, I32), utb_imm(0, I32),
                        utb_imm((int32_t)TCCIR_ENCODE_CALL(call_id, 1), I32));

  int changes = tcc_ir_opt_const_string_calls(ir);

  UT_ASSERT_EQ(changes, 0);
  UT_ASSERT_EQ(utb_op(ir, i_call), TCCIR_OP_FUNCCALLVAL);

  utb_free(ir);
  return 0;
}

/* NULL-IR guard. */
UT_TEST(test_const_string_calls_null_ir)
{
  UT_ASSERT_EQ(tcc_ir_opt_const_string_calls(NULL), 0);
  return 0;
}

/* GUARD: a FUNCCALLVOID strlen is not foldable (the strlen fold path is gated
 * on FUNCCALLVAL).  With external_global_sym stubbed to NULL, the redirect to
 * __tcc_strlen via change_callee_sym_keep_type also cannot complete, so the
 * pass reports 0 changes and leaves the call as a void call. */
UT_TEST(test_const_string_calls_strlen_void_no_fold)
{
  TCCIRState *ir = utb_new();
  utb_pools_init(ir);

  static Sym callee_sym;
  IROperand callee = utb_callee_named(ir, &callee_sym, 63);
  utb_set_tok_str(63, "strlen");

  const int call_id = 4;
  utb_emit(ir, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, utb_temp(0, I32),
           utb_imm((int32_t)TCCIR_ENCODE_PARAM(call_id, 0), I32));
  int i_call = utb_emit(ir, TCCIR_OP_FUNCCALLVOID, UTB_NONE, callee,
                        utb_imm((int32_t)TCCIR_ENCODE_CALL(call_id, 1), I32));

  int changes = tcc_ir_opt_const_string_calls(ir);

  UT_ASSERT_EQ(changes, 0);
  UT_ASSERT_EQ(utb_op(ir, i_call), TCCIR_OP_FUNCCALLVOID);

  utb_set_tok_str(63, NULL);
  utb_free(ir);
  return 0;
}

/* --------------------------------------------------- const_call_replace */

/* GUARD: empty const-result cache -> early return 0 even with a matching call. */
UT_TEST(test_const_call_replace_empty_cache_no_fold)
{
  utb_reset_ipc_caches();

  TCCIRState *ir = utb_new();
  utb_pools_init(ir);

  static Sym callee_sym;
  IROperand callee = utb_callee_named(ir, &callee_sym, 70);

  int i_call = utb_emit(ir, TCCIR_OP_FUNCCALLVAL, utb_temp(0, I32), callee,
                        utb_imm((int32_t)TCCIR_ENCODE_CALL(1, 0), I32));

  int changes = tcc_ir_opt_const_call_replace(ir);

  UT_ASSERT_EQ(changes, 0);
  UT_ASSERT_EQ(utb_op(ir, i_call), TCCIR_OP_FUNCCALLVAL);

  utb_free(ir);
  return 0;
}

/* POSITIVE: a function token cached as always-returning #42 -> the call is
 * rewritten to ASSIGN #42 and its params NOP'd.  Oracle value 42 chosen by the
 * test and asserted independently. */
UT_TEST(test_const_call_replace_cached_const_positive)
{
  utb_reset_ipc_caches();

  TCCIRState *ir = utb_new();
  utb_pools_init(ir);

  const int func_tok = 71;
  tcc_ir_cache_const_result(tcc_state, func_tok, 42, VT_INT);

  static Sym callee_sym;
  IROperand callee = utb_callee_named(ir, &callee_sym, func_tok);

  const int call_id = 1;
  int i_p0 = utb_emit(ir, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, utb_imm(9, I32),
                      utb_imm((int32_t)TCCIR_ENCODE_PARAM(call_id, 0), I32));
  int i_call = utb_emit(ir, TCCIR_OP_FUNCCALLVAL, utb_temp(0, I32), callee,
                        utb_imm((int32_t)TCCIR_ENCODE_CALL(call_id, 1), I32));

  int changes = tcc_ir_opt_const_call_replace(ir);

  UT_ASSERT_EQ(changes, 1);
  UT_ASSERT_EQ(utb_op(ir, i_call), TCCIR_OP_ASSIGN);
  UT_ASSERT(irop_is_immediate(utb_src1(ir, i_call)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_src1(ir, i_call)), 42);
  UT_ASSERT_EQ(utb_vreg(utb_dest(ir, i_call)), VR_TMP(0));
  UT_ASSERT_EQ(utb_op(ir, i_p0), TCCIR_OP_NOP);

  /* Idempotent: rewritten ASSIGN is no longer a FUNCCALLVAL. */
  UT_ASSERT_EQ(tcc_ir_opt_const_call_replace(ir), 0);

  utb_reset_ipc_caches();
  utb_free(ir);
  return 0;
}

/* POSITIVE: the result vreg is discarded (call dest has no vreg) -> the call is
 * NOP'd rather than rewritten to an ASSIGN-to-nowhere. */
UT_TEST(test_const_call_replace_discarded_result_nops)
{
  utb_reset_ipc_caches();

  TCCIRState *ir = utb_new();
  utb_pools_init(ir);

  const int func_tok = 72;
  tcc_ir_cache_const_result(tcc_state, func_tok, 7, VT_INT);

  static Sym callee_sym;
  IROperand callee = utb_callee_named(ir, &callee_sym, func_tok);

  const int call_id = 1;
  /* dest has no vreg (immediate sentinel -> irop_get_vreg < 0). */
  int i_call = utb_emit(ir, TCCIR_OP_FUNCCALLVAL, utb_imm(0, I32), callee,
                        utb_imm((int32_t)TCCIR_ENCODE_CALL(call_id, 0), I32));

  int changes = tcc_ir_opt_const_call_replace(ir);

  UT_ASSERT_EQ(changes, 1);
  UT_ASSERT_EQ(utb_op(ir, i_call), TCCIR_OP_NOP);

  utb_reset_ipc_caches();
  utb_free(ir);
  return 0;
}

/* GUARD: a cached token that does not match the callee token -> no fold. */
UT_TEST(test_const_call_replace_token_mismatch_no_fold)
{
  utb_reset_ipc_caches();

  TCCIRState *ir = utb_new();
  utb_pools_init(ir);

  tcc_ir_cache_const_result(tcc_state, 73 /* some other token */, 5, VT_INT);

  static Sym callee_sym;
  IROperand callee = utb_callee_named(ir, &callee_sym, 74 /* call this one */);

  int i_call = utb_emit(ir, TCCIR_OP_FUNCCALLVAL, utb_temp(0, I32), callee,
                        utb_imm((int32_t)TCCIR_ENCODE_CALL(1, 0), I32));

  int changes = tcc_ir_opt_const_call_replace(ir);

  UT_ASSERT_EQ(changes, 0);
  UT_ASSERT_EQ(utb_op(ir, i_call), TCCIR_OP_FUNCCALLVAL);

  utb_reset_ipc_caches();
  utb_free(ir);
  return 0;
}

/* --------------------------------------------------- switch_call_replace */

/* Build a one-param "switch function" callee IR and cache its snapshot under
 * `func_tok`.  Body: `int f(int x) { return x; }` — accepted by
 * tcc_ir_detect_switch_func (param + RETURNVALUE, no stores/calls).
 * Returns 1 if detection succeeded and the snapshot was cached, else 0. */
static int utb_cache_identity_switch_func(int func_tok)
{
  TCCIRState *cir = utb_new();
  cir->parameters_count = 1;
  cir->next_parameter = 1;
  utb_alloc_param_intervals(cir, 1); /* zeroed: scalar, not addrtaken */

  utb_emit(cir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_param(0, I32), UTB_NONE);

  TCCFuncSwitchSnapshot *snap = NULL;
  int ok = tcc_ir_detect_switch_func(cir, &snap);
  if (ok)
    tcc_ir_cache_switch_func(tcc_state, func_tok, snap);

  utb_free(cir);
  return ok;
}

/* GUARD: empty switch cache -> early return 0. */
UT_TEST(test_switch_call_replace_empty_cache_no_fold)
{
  utb_reset_ipc_caches();

  TCCIRState *ir = utb_new();
  utb_pools_init(ir);

  static Sym callee_sym;
  IROperand callee = utb_callee_named(ir, &callee_sym, 80);

  const int call_id = 1;
  utb_emit(ir, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, utb_imm(7, I32),
           utb_imm((int32_t)TCCIR_ENCODE_PARAM(call_id, 0), I32));
  int i_call = utb_emit(ir, TCCIR_OP_FUNCCALLVAL, utb_temp(0, I32), callee,
                        utb_imm((int32_t)TCCIR_ENCODE_CALL(call_id, 1), I32));

  int changes = tcc_ir_opt_switch_call_replace(ir);

  UT_ASSERT_EQ(changes, 0);
  UT_ASSERT_EQ(utb_op(ir, i_call), TCCIR_OP_FUNCCALLVAL);

  utb_free(ir);
  return 0;
}

/* POSITIVE: identity switch func cached, called with constant 7 -> the call is
 * simulated to #7, rewritten to ASSIGN #7, param NOP'd.  Oracle: f(x)=x so
 * f(7)==7. */
UT_TEST(test_switch_call_replace_identity_positive)
{
  utb_reset_ipc_caches();

  const int func_tok = 81;
  UT_ASSERT_EQ(utb_cache_identity_switch_func(func_tok), 1);

  TCCIRState *ir = utb_new();
  utb_pools_init(ir);

  static Sym callee_sym;
  IROperand callee = utb_callee_named(ir, &callee_sym, func_tok);

  const int call_id = 1;
  int i_p0 = utb_emit(ir, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, utb_imm(7, I32),
                      utb_imm((int32_t)TCCIR_ENCODE_PARAM(call_id, 0), I32));
  int i_call = utb_emit(ir, TCCIR_OP_FUNCCALLVAL, utb_temp(0, I32), callee,
                        utb_imm((int32_t)TCCIR_ENCODE_CALL(call_id, 1), I32));

  int changes = tcc_ir_opt_switch_call_replace(ir);

  UT_ASSERT_EQ(changes, 1);
  UT_ASSERT_EQ(utb_op(ir, i_call), TCCIR_OP_ASSIGN);
  UT_ASSERT(irop_is_immediate(utb_src1(ir, i_call)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_src1(ir, i_call)), 7);
  UT_ASSERT_EQ(utb_vreg(utb_dest(ir, i_call)), VR_TMP(0));
  UT_ASSERT_EQ(utb_op(ir, i_p0), TCCIR_OP_NOP);

  /* Idempotent: no FUNCCALLVAL remains to fold. */
  UT_ASSERT_EQ(tcc_ir_opt_switch_call_replace(ir), 0);

  utb_reset_ipc_caches();
  utb_free(ir);
  return 0;
}

/* GUARD: switch func cached but the call's single argument is NOT a constant
 * (it's a temp), so simulation cannot proceed and the call is left intact. */
UT_TEST(test_switch_call_replace_nonconst_arg_no_fold)
{
  utb_reset_ipc_caches();

  const int func_tok = 82;
  UT_ASSERT_EQ(utb_cache_identity_switch_func(func_tok), 1);

  TCCIRState *ir = utb_new();
  utb_pools_init(ir);

  static Sym callee_sym;
  IROperand callee = utb_callee_named(ir, &callee_sym, func_tok);

  const int call_id = 1;
  /* param value is a temp, not an immediate */
  utb_emit(ir, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, utb_temp(5, I32),
           utb_imm((int32_t)TCCIR_ENCODE_PARAM(call_id, 0), I32));
  int i_call = utb_emit(ir, TCCIR_OP_FUNCCALLVAL, utb_temp(0, I32), callee,
                        utb_imm((int32_t)TCCIR_ENCODE_CALL(call_id, 1), I32));

  int changes = tcc_ir_opt_switch_call_replace(ir);

  UT_ASSERT_EQ(changes, 0);
  UT_ASSERT_EQ(utb_op(ir, i_call), TCCIR_OP_FUNCCALLVAL);

  utb_reset_ipc_caches();
  utb_free(ir);
  return 0;
}

/* GUARD: switch func cached but the call has argc != 1 -> the pass skips it.
 * (The detector only models single-param functions.) */
UT_TEST(test_switch_call_replace_wrong_argc_no_fold)
{
  utb_reset_ipc_caches();

  const int func_tok = 83;
  UT_ASSERT_EQ(utb_cache_identity_switch_func(func_tok), 1);

  TCCIRState *ir = utb_new();
  utb_pools_init(ir);

  static Sym callee_sym;
  IROperand callee = utb_callee_named(ir, &callee_sym, func_tok);

  const int call_id = 1;
  utb_emit(ir, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, utb_imm(7, I32),
           utb_imm((int32_t)TCCIR_ENCODE_PARAM(call_id, 0), I32));
  utb_emit(ir, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, utb_imm(8, I32),
           utb_imm((int32_t)TCCIR_ENCODE_PARAM(call_id, 1), I32));
  int i_call = utb_emit(ir, TCCIR_OP_FUNCCALLVAL, utb_temp(0, I32), callee,
                        utb_imm((int32_t)TCCIR_ENCODE_CALL(call_id, 2), I32));

  int changes = tcc_ir_opt_switch_call_replace(ir);

  UT_ASSERT_EQ(changes, 0);
  UT_ASSERT_EQ(utb_op(ir, i_call), TCCIR_OP_FUNCCALLVAL);

  utb_reset_ipc_caches();
  utb_free(ir);
  return 0;
}

/* ============================================================================
 *  tcc_ir_detect_switch_func / tcc_ir_simulate_switch_func_ex /
 *  tcc_ir_opt_switch_call_replace — deeper coverage of the switch-value
 *  function snapshot/simulator (branchy bodies, global load/store replay,
 *  and the detector's rejection gates).
 * ============================================================================ */

/* Comparison condition tokens (see evaluate_compare_condition in opt_utils.c;
 * mirrors the values test_opt_cmpfold.c uses). */
#define SF_TOK_EQ  0x94 /* ==          */
#define SF_TOK_NE  0x95 /* !=          */
#define SF_TOK_LT  0x9c /* signed <    */
#define SF_TOK_LE  0x9e /* signed <=   */
#define SF_TOK_GT  0x9f /* signed >    */
#define SF_TOK_GE  0x9d /* signed >=   */
#define SF_TOK_ULT 0x92 /* unsigned <  */
#define SF_TOK_UGE 0x93 /* unsigned >= */

/* Build a one-param branchy "switch function" IR:
 *   i0: CMP    P0, #0
 *   i1: JUMPIF <4> if (P0 SF_TOK_LT 0)     -> else branch at i4
 *   i2: ASSIGN T0 = #1
 *   i3: RETURNVALUE T0
 *   i4: ASSIGN T0 = #-1     (jump target)
 *   i5: RETURNVALUE T0
 * i.e. `int f(int x) { return (x < 0) ? -1 : 1; }`.  Returns 1 on successful
 * detect + cache, 0 otherwise. */
static int utb_cache_branchy_switch_func(int func_tok)
{
  TCCIRState *cir = utb_new();
  cir->parameters_count = 1;
  cir->next_parameter = 1;
  utb_alloc_param_intervals(cir, 1);

  utb_emit(cir, TCCIR_OP_CMP, UTB_NONE, utb_param(0, I32), utb_imm(0, I32));
  utb_emit(cir, TCCIR_OP_JUMPIF, utb_imm(4, I32), utb_imm(SF_TOK_LT, I32), UTB_NONE);
  utb_emit(cir, TCCIR_OP_ASSIGN, utb_temp(0, I32), utb_imm(1, I32), UTB_NONE);
  utb_emit(cir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(0, I32), UTB_NONE);
  int i_target = utb_emit(cir, TCCIR_OP_ASSIGN, utb_temp(0, I32), utb_imm(-1, I32), UTB_NONE);
  cir->compact_instructions[i_target].is_jump_target = 1;
  utb_emit(cir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(0, I32), UTB_NONE);

  TCCFuncSwitchSnapshot *snap = NULL;
  int ok = tcc_ir_detect_switch_func(cir, &snap);
  if (ok)
    tcc_ir_cache_switch_func(tcc_state, func_tok, snap);

  utb_free(cir);
  return ok;
}

/* POSITIVE: the detector accepts a CMP/JUMPIF-branchy function and the
 * simulator picks the correct arm for both a negative and a non-negative
 * constant argument.  Oracle: f(x) = (x<0) ? -1 : 1. */

UT_TEST(test_switch_func_detect_branchy_positive)
{
  const int func_tok = 100;
  UT_ASSERT_EQ(utb_cache_branchy_switch_func(func_tok), 1);

  const TCCFuncSwitchSnapshot *snap = tcc_ir_lookup_switch_func(tcc_state, func_tok);
  UT_ASSERT(snap != NULL);

  int64_t out_value;
  int out_btype;
  UT_ASSERT_EQ(tcc_ir_simulate_switch_func(snap, -5, &out_value, &out_btype), 1);
  UT_ASSERT_EQ((int)out_value, -1);

  UT_ASSERT_EQ(tcc_ir_simulate_switch_func(snap, 5, &out_value, &out_btype), 1);
  UT_ASSERT_EQ((int)out_value, 1);

  UT_ASSERT_EQ(tcc_ir_simulate_switch_func(snap, 0, &out_value, &out_btype), 1);
  UT_ASSERT_EQ((int)out_value, 1);

  utb_reset_ipc_caches();
  return 0;
}

/* POSITIVE (end-to-end via the caller-side pass): a call to the branchy
 * switch function with a constant negative argument folds to ASSIGN #-1. */
UT_TEST(test_switch_call_replace_branchy_positive)
{
  utb_reset_ipc_caches();

  const int func_tok = 101;
  UT_ASSERT_EQ(utb_cache_branchy_switch_func(func_tok), 1);

  TCCIRState *ir = utb_new();
  utb_pools_init(ir);

  static Sym callee_sym;
  IROperand callee = utb_callee_named(ir, &callee_sym, func_tok);

  const int call_id = 1;
  utb_emit(ir, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, utb_imm(-7, I32),
           utb_imm((int32_t)TCCIR_ENCODE_PARAM(call_id, 0), I32));
  int i_call = utb_emit(ir, TCCIR_OP_FUNCCALLVAL, utb_temp(0, I32), callee,
                        utb_imm((int32_t)TCCIR_ENCODE_CALL(call_id, 1), I32));

  int changes = tcc_ir_opt_switch_call_replace(ir);

  UT_ASSERT_EQ(changes, 1);
  UT_ASSERT_EQ(utb_op(ir, i_call), TCCIR_OP_ASSIGN);
  UT_ASSERT(irop_is_immediate(utb_src1(ir, i_call)));
  UT_ASSERT_EQ((int)irop_get_imm64_ex(ir, utb_src1(ir, i_call)), -1);
  UT_ASSERT_EQ(utb_assert_wellformed(ir, 16), 0);

  utb_reset_ipc_caches();
  utb_free(ir);
  return 0;
}

/* GUARD: the detector rejects a two-parameter function (only single-scalar-
 * param functions are modeled). */
UT_TEST(test_switch_func_detect_two_params_rejected)
{
  TCCIRState *cir = utb_new();
  cir->parameters_count = 2;
  cir->next_parameter = 2;
  utb_alloc_param_intervals(cir, 2);

  utb_emit(cir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_param(0, I32), UTB_NONE);

  TCCFuncSwitchSnapshot *snap = NULL;
  int ok = tcc_ir_detect_switch_func(cir, &snap);

  UT_ASSERT_EQ(ok, 0);

  utb_free(cir);
  return 0;
}

/* GUARD: the detector rejects a function whose single param is a long long
 * (the simulator only reasons about <=32-bit scalars). */
UT_TEST(test_switch_func_detect_llong_param_rejected)
{
  TCCIRState *cir = utb_new();
  cir->parameters_count = 1;
  cir->next_parameter = 1;
  utb_alloc_param_intervals(cir, 1);
  cir->parameters_live_intervals[0].is_llong = 1;

  utb_emit(cir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_param(0, I32), UTB_NONE);

  TCCFuncSwitchSnapshot *snap = NULL;
  int ok = tcc_ir_detect_switch_func(cir, &snap);

  UT_ASSERT_EQ(ok, 0);

  utb_free(cir);
  return 0;
}

/* GUARD: the detector rejects a function whose param address is taken
 * (aliasing could observe values the simulator doesn't model). */
UT_TEST(test_switch_func_detect_addrtaken_param_rejected)
{
  TCCIRState *cir = utb_new();
  cir->parameters_count = 1;
  cir->next_parameter = 1;
  utb_alloc_param_intervals(cir, 1);
  cir->parameters_live_intervals[0].addrtaken = 1;

  utb_emit(cir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_param(0, I32), UTB_NONE);

  TCCFuncSwitchSnapshot *snap = NULL;
  int ok = tcc_ir_detect_switch_func(cir, &snap);

  UT_ASSERT_EQ(ok, 0);

  utb_free(cir);
  return 0;
}

/* GUARD: a body containing an unsupported op (e.g. MUL) makes the detector
 * bail (`goto fail`), freeing its partial snapshot and returning 0. */
UT_TEST(test_switch_func_detect_unsupported_op_rejected)
{
  TCCIRState *cir = utb_new();
  cir->parameters_count = 1;
  cir->next_parameter = 1;
  utb_alloc_param_intervals(cir, 1);

  utb_emit(cir, TCCIR_OP_MUL, utb_temp(0, I32), utb_param(0, I32), utb_imm(2, I32));
  utb_emit(cir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(0, I32), UTB_NONE);

  TCCFuncSwitchSnapshot *snap = NULL;
  int ok = tcc_ir_detect_switch_func(cir, &snap);

  UT_ASSERT_EQ(ok, 0);

  utb_free(cir);
  return 0;
}

/* GUARD: a body with no RETURNVALUE at all is rejected (`has_return` stays 0). */
UT_TEST(test_switch_func_detect_no_return_rejected)
{
  TCCIRState *cir = utb_new();
  cir->parameters_count = 1;
  cir->next_parameter = 1;
  utb_alloc_param_intervals(cir, 1);

  utb_emit(cir, TCCIR_OP_ASSIGN, utb_temp(0, I32), utb_param(0, I32), UTB_NONE);

  TCCFuncSwitchSnapshot *snap = NULL;
  int ok = tcc_ir_detect_switch_func(cir, &snap);

  UT_ASSERT_EQ(ok, 0);

  utb_free(cir);
  return 0;
}

/* GUARD: a RETURNVALUE of an INT64 immediate is rejected.  Note this is
 * actually caught by switch_func_decode_operand's operand-btype gate (INT64
 * is not in {INT8,INT16,INT32}), not by the later switch_func_is_supported_btype
 * check on `return_btype` -- decode_operand's accepted set and
 * switch_func_is_supported_btype's accepted set happen to be identical, so
 * the latter is currently unreachable via any RETURNVALUE whose operand
 * decoded successfully.  This test pins the observable (correct) end result
 * -- 64-bit returns are rejected -- regardless of which gate does the work. */
UT_TEST(test_switch_func_detect_unsupported_return_btype_rejected)
{
  TCCIRState *cir = utb_new();
  cir->parameters_count = 1;
  cir->next_parameter = 1;
  utb_alloc_param_intervals(cir, 1);

  utb_emit(cir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(7, I64), UTB_NONE);

  TCCFuncSwitchSnapshot *snap = NULL;
  int ok = tcc_ir_detect_switch_func(cir, &snap);

  UT_ASSERT_EQ(ok, 0);

  utb_free(cir);
  return 0;
}

/* POSITIVE: a function that loads a global (ASSIGN-from-lval-symref) and adds
 * the param to it, then returns.  Because the loaded value is
 * tracked-unknown, the caller-side pass must build a full pure-fold ONLY
 * whose replay list is non-empty and rejected in the no-replay simulate
 * wrapper (tcc_ir_simulate_switch_func passes replay_indices=NULL).  This
 * pins the "replay required -> pure-fold wrapper declines" contract. */
UT_TEST(test_switch_func_simulate_pure_wrapper_declines_when_replay_needed)
{
  TCCIRState *cir = utb_new();
  utb_pools_init(cir);
  cir->parameters_count = 1;
  cir->next_parameter = 1;
  utb_alloc_param_intervals(cir, 1);

  static Sym g_sym;
  IROperand g = utb_symref(cir, &g_sym, 1 /* is_lval */, 0, 0, I32);

  /* T0 = *g ; T1 = P0 + T0 ; return T1 */
  utb_emit(cir, TCCIR_OP_ASSIGN, utb_temp(0, I32), g, UTB_NONE);
  utb_emit(cir, TCCIR_OP_ADD, utb_temp(1, I32), utb_param(0, I32), utb_temp(0, I32));
  utb_emit(cir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(1, I32), UTB_NONE);

  TCCFuncSwitchSnapshot *snap = NULL;
  int ok = tcc_ir_detect_switch_func(cir, &snap);
  UT_ASSERT_EQ(ok, 1);

  int64_t out_value;
  int out_btype;
  /* No-replay wrapper must decline: the return value is not a concrete
   * constant without replaying the global load. */
  UT_ASSERT_EQ(tcc_ir_simulate_switch_func(snap, 3, &out_value, &out_btype), 0);

  /* The _ex form with a replay buffer succeeds and reports the load as a
   * replay op, but the *return value itself* still cannot be concrete (T1
   * depends on the unknown load), so it also declines -- there is nothing to
   * fold to a constant. This documents that "replay" only helps when the
   * *side effects* (stores), not the *return value*, depend on the unknown. */
  int replay_indices[8];
  int replay_count = -1;
  int ex_ok = tcc_ir_simulate_switch_func_ex(snap, 3, &out_value, &out_btype, replay_indices, &replay_count);
  UT_ASSERT_EQ(ex_ok, 0);

  tcc_ir_switch_func_snapshot_free(snap);
  utb_free(cir);
  return 0;
}

/* POSITIVE: a function that unconditionally stores a constant to a global
 * then returns the (constant) param unchanged:
 *   STORE *g <- #99 ; RETURNVALUE P0
 * The return value is concrete without needing the store, but the store is a
 * side effect that must be replayed at the call site for correctness.
 * tcc_ir_simulate_switch_func_ex must report exactly one replay op (the
 * STORE) and the correct return value; the plain (no-replay) wrapper must
 * decline since replay_indices=NULL there. */
UT_TEST(test_switch_func_simulate_store_replay_positive)
{
  TCCIRState *cir = utb_new();
  utb_pools_init(cir);
  cir->parameters_count = 1;
  cir->next_parameter = 1;
  utb_alloc_param_intervals(cir, 1);

  static Sym g_sym;
  IROperand g = utb_symref(cir, &g_sym, 1 /* is_lval */, 0, 0, I32);

  int i_store = utb_emit(cir, TCCIR_OP_STORE, g, utb_imm(99, I32), UTB_NONE);
  utb_emit(cir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_param(0, I32), UTB_NONE);

  TCCFuncSwitchSnapshot *snap = NULL;
  int ok = tcc_ir_detect_switch_func(cir, &snap);
  UT_ASSERT_EQ(ok, 1);

  int64_t out_value;
  int out_btype;
  UT_ASSERT_EQ(tcc_ir_simulate_switch_func(snap, 42, &out_value, &out_btype), 0);

  int replay_indices[8];
  int replay_count = -1;
  int ex_ok = tcc_ir_simulate_switch_func_ex(snap, 42, &out_value, &out_btype, replay_indices, &replay_count);
  UT_ASSERT_EQ(ex_ok, 1);
  UT_ASSERT_EQ((int)out_value, 42);
  UT_ASSERT_EQ(replay_count, 1);
  UT_ASSERT_EQ(replay_indices[0], i_store);

  tcc_ir_switch_func_snapshot_free(snap);
  utb_free(cir);
  return 0;
}

/* GUARD: tcc_ir_opt_switch_call_replace skips a call whose argument is not a
 * compile-time-immediate FUNCPARAMVAL value even when it targets a cached
 * branchy switch function (covers the `!irop_is_immediate(arg_val)` guard
 * on the caller side, distinct from the argc/no-cache guards already
 * covered). */
UT_TEST(test_switch_call_replace_branchy_nonconst_arg_no_fold)
{
  utb_reset_ipc_caches();

  const int func_tok = 102;
  UT_ASSERT_EQ(utb_cache_branchy_switch_func(func_tok), 1);

  TCCIRState *ir = utb_new();
  utb_pools_init(ir);

  static Sym callee_sym;
  IROperand callee = utb_callee_named(ir, &callee_sym, func_tok);

  const int call_id = 1;
  utb_emit(ir, TCCIR_OP_FUNCPARAMVAL, UTB_NONE, utb_temp(3, I32),
           utb_imm((int32_t)TCCIR_ENCODE_PARAM(call_id, 0), I32));
  int i_call = utb_emit(ir, TCCIR_OP_FUNCCALLVAL, utb_temp(0, I32), callee,
                        utb_imm((int32_t)TCCIR_ENCODE_CALL(call_id, 1), I32));

  int changes = tcc_ir_opt_switch_call_replace(ir);

  UT_ASSERT_EQ(changes, 0);
  UT_ASSERT_EQ(utb_op(ir, i_call), TCCIR_OP_FUNCCALLVAL);

  utb_reset_ipc_caches();
  utb_free(ir);
  return 0;
}

/* ============================================================================
 *  tcc_ir_detect_const_result / cache round trip — currently exercised only
 *  indirectly (existing tests call tcc_ir_cache_const_result directly);
 *  these drive the detector itself.
 * ============================================================================ */

/* POSITIVE: a pure `return <imm>;` body is detected as constant. */
UT_TEST(test_detect_const_result_immediate_return_positive)
{
  TCCIRState *ir = utb_new();
  ir->next_parameter = 0;
  ir->parameters_count = 0;

  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(42, I32), UTB_NONE);

  int64_t value = -1;
  int btype = -1;
  int ok = tcc_ir_detect_const_result(ir, &value, &btype);

  UT_ASSERT_EQ(ok, 1);
  UT_ASSERT_EQ((int)value, 42);
  UT_ASSERT_EQ(btype, I32);

  utb_free(ir);
  return 0;
}

/* POSITIVE: `T = <imm>; return T;` is also detected (one indirection through
 * a single ASSIGN immediately preceding the RETURNVALUE). */
UT_TEST(test_detect_const_result_assign_then_return_positive)
{
  TCCIRState *ir = utb_new();
  ir->next_parameter = 0;
  ir->parameters_count = 0;

  utb_emit(ir, TCCIR_OP_ASSIGN, utb_temp(0, I32), utb_imm(7, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(0, I32), UTB_NONE);

  int64_t value = -1;
  int btype = -1;
  int ok = tcc_ir_detect_const_result(ir, &value, &btype);

  UT_ASSERT_EQ(ok, 1);
  UT_ASSERT_EQ((int)value, 7);

  utb_free(ir);
  return 0;
}

/* GUARD: a function that takes parameters is never treated as a
 * (zero-arg) constant-result function. */
/* A param-taking function still folds when the op-shape check proves the body
 * never reads the params (helper1-style: `return x ^ x` optimizes to
 * `RETURNVALUE #K` regardless of the arguments). */
UT_TEST(test_detect_const_result_has_params_accepted)
{
  TCCIRState *ir = utb_new();
  ir->next_parameter = 1;
  ir->parameters_count = 1;

  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(1, I32), UTB_NONE);

  int64_t value;
  int btype;
  UT_ASSERT_EQ(tcc_ir_detect_const_result(ir, &value, &btype), 1);
  UT_ASSERT_EQ(value, 1);
  UT_ASSERT_EQ(btype, I32);

  utb_free(ir);
  return 0;
}

/* GUARD: a body whose returned value actually depends on a param must not
 * fold — the return operand is a vreg with no immediate ASSIGN feeding it. */
UT_TEST(test_detect_const_result_param_read_rejected)
{
  TCCIRState *ir = utb_new();
  ir->next_parameter = 1;
  ir->parameters_count = 1;

  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_param(0, I32), UTB_NONE);

  int64_t value;
  int btype;
  UT_ASSERT_EQ(tcc_ir_detect_const_result(ir, &value, &btype), 0);

  utb_free(ir);
  return 0;
}

/* GUARD: any op besides ASSIGN/RETURNVALUE (e.g. ADD) in the body disqualifies
 * the function, even if the final value is still technically constant. */
UT_TEST(test_detect_const_result_other_op_rejected)
{
  TCCIRState *ir = utb_new();
  ir->next_parameter = 0;
  ir->parameters_count = 0;

  utb_emit(ir, TCCIR_OP_ADD, utb_temp(0, I32), utb_imm(1, I32), utb_imm(2, I32));
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(0, I32), UTB_NONE);

  int64_t value;
  int btype;
  UT_ASSERT_EQ(tcc_ir_detect_const_result(ir, &value, &btype), 0);

  utb_free(ir);
  return 0;
}

/* GUARD: more than 4 non-NOP instructions disqualifies even an otherwise
 * pure ASSIGN/RETURNVALUE-only body (non_nop_count > 4 gate). */
UT_TEST(test_detect_const_result_too_many_instructions_rejected)
{
  TCCIRState *ir = utb_new();
  ir->next_parameter = 0;
  ir->parameters_count = 0;

  utb_emit(ir, TCCIR_OP_ASSIGN, utb_temp(0, I32), utb_imm(1, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_temp(1, I32), utb_imm(2, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_temp(2, I32), utb_imm(3, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_temp(3, I32), utb_imm(4, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(3, I32), UTB_NONE);

  int64_t value;
  int btype;
  UT_ASSERT_EQ(tcc_ir_detect_const_result(ir, &value, &btype), 0);

  utb_free(ir);
  return 0;
}

/* GUARD: the returned vreg's preceding ASSIGN writes a non-immediate (another
 * vreg) -> not detected as constant. */
UT_TEST(test_detect_const_result_non_immediate_source_rejected)
{
  TCCIRState *ir = utb_new();
  ir->next_parameter = 0;
  ir->parameters_count = 0;

  utb_emit(ir, TCCIR_OP_ASSIGN, utb_temp(0, I32), utb_temp(9, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(0, I32), UTB_NONE);

  int64_t value;
  int btype;
  UT_ASSERT_EQ(tcc_ir_detect_const_result(ir, &value, &btype), 0);

  utb_free(ir);
  return 0;
}

/* Cache round trip: cache_const_result / lookup_const_result together, plus
 * the "already cached -> no-op" and "cache full -> silently drop" guards. */
UT_TEST(test_const_result_cache_round_trip_and_duplicate_guard)
{
  utb_reset_ipc_caches();

  tcc_ir_cache_const_result(tcc_state, 200, 123, VT_INT);

  int64_t value = -1;
  int btype = -1;
  UT_ASSERT_EQ(tcc_ir_lookup_const_result(tcc_state, 200, &value, &btype), 1);
  UT_ASSERT_EQ((int)value, 123);

  /* Re-caching the same token with a different value is a silent no-op
   * (first-wins): the lookup must still report the original value. */
  tcc_ir_cache_const_result(tcc_state, 200, 999, VT_INT);
  UT_ASSERT_EQ(tcc_ir_lookup_const_result(tcc_state, 200, &value, &btype), 1);
  UT_ASSERT_EQ((int)value, 123);

  /* Unknown token -> not found. */
  UT_ASSERT_EQ(tcc_ir_lookup_const_result(tcc_state, 201, &value, &btype), 0);

  utb_reset_ipc_caches();
  return 0;
}

/* ============================================================================
 *  param_addrof_const_fold / local_addrof_const_fold — deeper coverage of the
 *  TEMP->VAR->IMM chain look-through and multi-LEA disqualification gates.
 * ============================================================================ */

/* POSITIVE (param, chain look-through): the stored value reaches the modify
 * STORE through one level of TEMP=VAR indirection where the VAR was itself
 * assigned a constant earlier (`T1 = V0; STORE *T0 <- T1` where V0 was
 * previously set to a constant).  This exercises the "second hop" TEMP->VAR
 * ->IMM look-through in Phase 2 of tcc_ir_opt_param_addrof_const_fold.
 *
 *   STORE V0 <- #77          ; single def of V0
 *   LEA   T0  = &P0
 *   T1 = V0                  ; ASSIGN T1 <- V0 (single def of T1)
 *   STORE *T0 = T1           ; modify through pointer, value is indirected #77
 *   ADD   T2 = P0 + #1       ; read of P0 past the modify -> 77 + 1
 *   RETURNVALUE T2 */
UT_COVERS("const_string_calls");
UT_COVERS("const_call_replace");
UT_COVERS("switch_call_replace");
