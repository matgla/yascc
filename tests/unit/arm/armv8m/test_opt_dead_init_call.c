/*
 *  test_opt_dead_init_call.c - suite for the Function-Write-Summary analysis:
 *
 *    void tcc_ir_compute_func_write_summary(ir, func_sym);
 *    FuncWriteSummary *fws_lookup(const Sym *func_sym);
 *
 *  Dead-store elimination using FWS now lives in SSA (source/opt/ssa/dce/dead_stores.c,
 *  tested by test_dce_dead_init_via_call_fws in test_ssa_opt_dce.c).
 */

#include "ir_build.h"
#include "func_write_summary.h"
#include "ut.h"

void tcc_ir_compute_func_write_summary(TCCIRState *ir, Sym *func_sym);
void tcc_ir_func_write_summary_clear_all(void);

#define I32 IROP_BTYPE_INT32
#define I64 IROP_BTYPE_INT64

static TCCIRState *build_callee_writes_p0(int nbytes)
{
  TCCIRState *ir = utb_new();
  int bt = (nbytes >= 8) ? I64 : I32;
  utb_emit(ir, TCCIR_OP_STORE, utb_lval(utb_param(0, bt)), utb_imm(0, bt), UTB_NONE);
  return ir;
}

UT_TEST(test_fws_empty_ir_no_crash)
{
  tcc_ir_func_write_summary_clear_all();
  static Sym callee;
  TCCIRState *ir = utb_new();
  tcc_ir_compute_func_write_summary(ir, &callee);
  UT_ASSERT(fws_lookup(&callee) == NULL);
  utb_free(ir);
  tcc_ir_func_write_summary_clear_all();
  return 0;
}

UT_TEST(test_fws_idempotent_second_call_noop)
{
  tcc_ir_func_write_summary_clear_all();
  static Sym callee;
  TCCIRState *cir = build_callee_writes_p0(8);
  tcc_ir_compute_func_write_summary(cir, &callee);
  TCCIRState *cir2 = utb_new();
  tcc_ir_compute_func_write_summary(cir2, &callee);
  utb_free(cir2);

  FuncWriteSummary *fws = fws_lookup(&callee);
  UT_ASSERT(fws != NULL);
  UT_ASSERT_EQ(fws->num_params, 1);
  UT_ASSERT(fws_range_fully_set(&fws->params[0], 0, 8));
  UT_ASSERT(!fws_range_fully_set(&fws->params[0], 0, 12));

  utb_free(cir);
  tcc_ir_func_write_summary_clear_all();
  return 0;
}

UT_TEST(test_fws_read_before_write_not_recorded)
{
  tcc_ir_func_write_summary_clear_all();
  static Sym callee;
  TCCIRState *cir = utb_new();
  utb_emit(cir, TCCIR_OP_LOAD, utb_temp(0, I64), utb_lval(utb_param(0, I64)), UTB_NONE);
  utb_emit(cir, TCCIR_OP_STORE, utb_lval(utb_param(1, I64)), utb_temp(0, I64), UTB_NONE);
  tcc_ir_compute_func_write_summary(cir, &callee);
  utb_free(cir);

  /* Reading through P0 may alias P1 at a call site (`f(&x, &x)`), so FWS
   * refuses to record P1 as written-before-read and stores no summary. */
  FuncWriteSummary *fws = fws_lookup(&callee);
  UT_ASSERT(fws == NULL);

  tcc_ir_func_write_summary_clear_all();
  return 0;
}

UT_COVERS("compute_func_write_summary");
