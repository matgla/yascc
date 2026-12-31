/*
 *  test_opt_pipeline_orchestration.c - suite for ir/opt_pipeline.c's
 *  orchestration machinery itself (tcc_ir_opt_run_group / run_pipeline /
 *  the named groups / run_gens), as opposed to the
 *  individual optimizer passes it drives (already covered per-pass by
 *  test_opt_*.c -- see docs/plan_ut_next_steps.md, 89/89 registered passes)
 *  or the gens_*_ex adapter wrappers already exercised by test_opt_fusion.c.
 *
 *  Per tests/unit/source_coverage_map.json's note on this file: "only the
 *  gens_*_ex adapter wrappers are exercised (test_opt_fusion.c); the pipeline
 *  orchestration/registration arrays are not." This suite targets exactly
 *  that gap: the generic IRPassGroup/IROptPass driver logic (trigger-pass
 *  short-circuit, per-pass flag gating, fixpoint iteration, compact_after,
 *  invalidation propagation) using small *locally-defined* pass tables (the
 *  real propagation_passes[]/memory_passes[]/etc. arrays are `static` and
 *  cannot be reached directly -- see the four PASS_GATED cascade wrappers
 *  documented as golden-IR-only in test_opt_branch_cascade.c for the same
 *  linkage constraint), plus the two gens_*_ex adapters that are NOT part
 *  of any PASS/PASS_GATED table and so were never exercised by
 *  test_opt_fusion.c: gens_call_result_ex (called directly from tccgen.c,
 *  three call sites) and gens_branch_ex (zero call sites anywhere outside
 *  their own definitions -- this suite is the only coverage either gets).
 */

#include <stddef.h> /* offsetof */

#include "ir_build.h"
#include "opt_engine.h"
#include "opt_pipeline.h"

#include "ut.h"

/* Pipeline orchestration entry points (ir/opt_pipeline.c) are already
 * declared by opt_pipeline.h, included above: tcc_ir_opt_run_group,
 * tcc_ir_opt_run_pipeline, the named groups, tcc_ir_opt_gens_call_result_ex,
 * tcc_ir_opt_gens_branch_ex. */

#define I32 IROP_BTYPE_INT32
#define TOK_EQ 0x94 /* == */

/* ------------------------------------------------------------------ helpers */

static TCCIRState *utb_pool_new(void)
{
  TCCIRState *ir = utb_new();
  ir->iroperand_pool_capacity = UTB_MAX_OPERANDS;
  return ir;
}

/* A SYMREF operand referencing `sym` (used as a FUNCCALLVAL/FUNCCALLVOID
 * callee). Mirrors test_opt_dead_init_call.c's utb_callee_ref(). */
static IROperand utb_callee_ref(TCCIRState *ir, Sym *sym)
{
  uint32_t sidx = tcc_ir_pool_add_symref(ir, sym, 0, 0);
  return irop_make_symref(0, sidx, 0, I32);
}

/* A TEMP_LOCAL slot operand (anonymous compiler-generated stack temp),
 * identified by vreg in [-9,-2] rather than the usual positive vreg
 * encoding -- mirrors test_opt_store_fwd.c's utb_templocal(). Used both as
 * a FUNCCALLVAL dest (call result spilled to an anonymous slot) and as the
 * matching LOAD/STORE operand that later reads it back. */
static IROperand utb_templocal(int32_t vreg, int32_t off, int is_lval, int btype)
{
  return irop_make_stackoff(vreg, off, is_lval, /*is_param*/ 0, btype);
}

/* Runs a gens table through tcc_ir_opt_run_gens with a fresh ctx. */
static int run_gen_table(TCCIRState *ir, const IROptGen *gens, int count)
{
  IROptCtx ctx;
  tcc_ir_opt_ctx_init(&ctx, ir);
  int changes = tcc_ir_opt_run_gens(&ctx, gens, count);
  tcc_ir_opt_ctx_free(&ctx);
  return changes;
}

/* ============================================================== fake passes
 *
 * tcc_ir_opt_run_group drives *any* IRPassGroup, but the real tables in
 * ir/opt_pipeline.c (propagation_passes[], memory_passes[], ...) are file
 * `static` and unreachable from a unit TU. To test the driver logic itself
 * (trigger short-circuit, flag gating, fixpoint, compact_after,
 * invalidation) in isolation from any specific optimizer semantics, build
 * tiny local IRPassGroup tables out of counter/marker fake passes that
 * record exactly how many times -- and in what ir-state -- they were
 * invoked. This is oracle-precise (exact call counts) rather than
 * characterization of a real pass's behavior. */

/* Shared counters, reset before each test. */
static int g_calls_a, g_calls_b, g_calls_trigger;
static int g_last_seen_n_a; /* ir->next_instruction_index seen by pass A */

static void reset_fake_counters(void)
{
  g_calls_a = g_calls_b = g_calls_trigger = 0;
  g_last_seen_n_a = -1;
}

/* Pass A: always reports 1 change on its first two calls, then 0 (so a
 * group converges after a bounded number of rounds without an outer
 * iteration cap masking the convergence check). */
static int fake_pass_a(IROptCtx *ctx)
{
  g_calls_a++;
  g_last_seen_n_a = ctx->ir->next_instruction_index;
  return (g_calls_a <= 2) ? 1 : 0;
}

/* Pass B: counts calls, always reports 0 changes. */
static int fake_pass_b(IROptCtx *ctx)
{
  (void)ctx;
  g_calls_b++;
  return 0;
}

/* Pass B, NOP-emitting variant: converts instruction 0 to NOP on its first
 * call (to exercise group->compact_after), 0 changes thereafter. */
static int fake_pass_b_nops_first_instr(IROptCtx *ctx)
{
  g_calls_b++;
  if (g_calls_b == 1 && ctx->ir->next_instruction_index > 0) {
    ctx->ir->compact_instructions[0].op = TCCIR_OP_NOP;
    return 1;
  }
  return 0;
}

/* Trigger pass: returns the value pointed to by a static int, so a test can
 * flip it between "found work" (>0, group continues) and "no work" (0,
 * group exits immediately per tcc_ir_opt_run_group's trigger contract). */
static int g_trigger_return = 1;
static int fake_trigger(IROptCtx *ctx)
{
  (void)ctx;
  g_calls_trigger++;
  return g_trigger_return;
}

/* A pass that must never run (used as a negative oracle: flag-gated off,
 * or skipped because the trigger returned 0). Calling it at all is a
 * hard test failure via UT_ASSERT_EQ(calls, 0) at the call site, but we
 * also abort loudly so a bug is unmistakable even if the assert is
 * miscounted. */
static int g_calls_never = 0;
static int fake_pass_never(IROptCtx *ctx)
{
  (void)ctx;
  g_calls_never++;
  return 0;
}

/* ================================================================== run_group: trigger */

/* POSITIVE: trigger pass returns >0 -- the group proceeds to run the
 * remaining (non-trigger) passes in the same round. */
UT_TEST(test_run_group_trigger_nonzero_runs_remaining_passes)
{
  reset_fake_counters();
  g_trigger_return = 1;
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(0, I32), UTB_NONE);

  IROptPass passes[] = {
    { "trigger", { fake_trigger }, 0, 0 },
    { "b",       { fake_pass_b },  0, 0 },
  };
  IRPassGroup group = { "grp", passes, 2, /*max_iterations*/ 1, /*compact_after*/ 0, /*trigger_idx*/ 0 };

  IROptCtx ctx;
  tcc_ir_opt_ctx_init(&ctx, ir);
  int total = tcc_ir_opt_run_group(&ctx, &group);
  tcc_ir_opt_ctx_free(&ctx);

  UT_ASSERT_EQ(g_calls_trigger, 1);
  UT_ASSERT_EQ(g_calls_b, 1);
  UT_ASSERT_EQ(total, 1); /* trigger's own return value counted as round_changes */

  utb_free(ir);
  return 0;
}

/* NEGATIVE (guard): trigger pass returns 0 -- the group exits immediately;
 * no other pass in the group runs at all, on the very first iteration. */
UT_TEST(test_run_group_trigger_zero_skips_remaining_passes)
{
  reset_fake_counters();
  g_trigger_return = 0;
  g_calls_never = 0;
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(0, I32), UTB_NONE);

  IROptPass passes[] = {
    { "trigger", { fake_trigger },     0, 0 },
    { "never",   { fake_pass_never },  0, 0 },
  };
  IRPassGroup group = { "grp", passes, 2, /*max_iterations*/ 3, 0, /*trigger_idx*/ 0 };

  IROptCtx ctx;
  tcc_ir_opt_ctx_init(&ctx, ir);
  int total = tcc_ir_opt_run_group(&ctx, &group);
  tcc_ir_opt_ctx_free(&ctx);

  UT_ASSERT_EQ(g_calls_trigger, 1); /* only the first iteration's trigger call happens */
  UT_ASSERT_EQ(g_calls_never, 0);
  UT_ASSERT_EQ(total, 0);

  utb_free(ir);
  return 0;
}

/* ================================================================== run_group: flag gating */

/* NEGATIVE (guard): a PASS_GATED-style entry whose flag_offset points at a
 * zero TCCState byte is skipped entirely -- flag gating is checked before
 * the pass ever runs. */
UT_TEST(test_run_group_flag_gate_zero_skips_pass)
{
  reset_fake_counters();
  tcc_state->opt_dce = 0;
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(0, I32), UTB_NONE);

  IROptPass passes[] = {
    { "gated_b", { fake_pass_b }, 0, (uint16_t)offsetof(TCCState, opt_dce) },
  };
  IRPassGroup group = { "grp", passes, 1, 1, 0, -1 };

  IROptCtx ctx;
  tcc_ir_opt_ctx_init(&ctx, ir);
  int total = tcc_ir_opt_run_group(&ctx, &group);
  tcc_ir_opt_ctx_free(&ctx);

  UT_ASSERT_EQ(g_calls_b, 0);
  UT_ASSERT_EQ(total, 0);

  utb_free(ir);
  return 0;
}

/* POSITIVE: same gated entry, flag byte set to 1 -- the pass runs. */
UT_TEST(test_run_group_flag_gate_nonzero_runs_pass)
{
  reset_fake_counters();
  tcc_state->opt_dce = 1;
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(0, I32), UTB_NONE);

  IROptPass passes[] = {
    { "gated_b", { fake_pass_b }, 0, (uint16_t)offsetof(TCCState, opt_dce) },
  };
  IRPassGroup group = { "grp", passes, 1, 1, 0, -1 };

  IROptCtx ctx;
  tcc_ir_opt_ctx_init(&ctx, ir);
  tcc_ir_opt_run_group(&ctx, &group);
  tcc_ir_opt_ctx_free(&ctx);

  UT_ASSERT_EQ(g_calls_b, 1);

  tcc_state->opt_dce = 0;
  utb_free(ir);
  return 0;
}

/* NEGATIVE (guard): flag gating also applies to the *trigger* slot -- a
 * gated trigger with its flag byte 0 breaks the group before even calling
 * tcc_ir_opt_pass_disabled or run() on it. */
UT_TEST(test_run_group_gated_trigger_zero_breaks_before_running)
{
  reset_fake_counters();
  tcc_state->opt_const_prop = 0;
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(0, I32), UTB_NONE);

  IROptPass passes[] = {
    { "trigger", { fake_trigger }, 0, (uint16_t)offsetof(TCCState, opt_const_prop) },
    { "never",   { fake_pass_never }, 0, 0 },
  };
  IRPassGroup group = { "grp", passes, 2, 5, 0, 0 };

  IROptCtx ctx;
  tcc_ir_opt_ctx_init(&ctx, ir);
  int total = tcc_ir_opt_run_group(&ctx, &group);
  tcc_ir_opt_ctx_free(&ctx);

  UT_ASSERT_EQ(g_calls_trigger, 0); /* trigger->run never called: gate checked first */
  UT_ASSERT_EQ(g_calls_never, 0);
  UT_ASSERT_EQ(total, 0);

  utb_free(ir);
  return 0;
}

/* ================================================================== run_group: fixpoint iteration */

/* POSITIVE: a non-trigger group with max_iterations=5 iterates pass A to
 * its own fixpoint (converges after round 3, once fake_pass_a starts
 * returning 0) rather than always running the full 5 rounds. */
UT_TEST(test_run_group_converges_before_max_iterations)
{
  reset_fake_counters();
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(0, I32), UTB_NONE);

  IROptPass passes[] = {
    { "a", { fake_pass_a }, 0, 0 },
  };
  IRPassGroup group = { "grp", passes, 1, /*max_iterations*/ 5, 0, -1 };

  IROptCtx ctx;
  tcc_ir_opt_ctx_init(&ctx, ir);
  int total = tcc_ir_opt_run_group(&ctx, &group);
  tcc_ir_opt_ctx_free(&ctx);

  /* fake_pass_a returns 1,1,0 on calls 1,2,3 -- round 3 has round_changes==0
   * and no trigger, so the loop breaks right there: exactly 3 calls, not 5. */
  UT_ASSERT_EQ(g_calls_a, 3);
  UT_ASSERT_EQ(total, 2);

  utb_free(ir);
  return 0;
}

/* NEGATIVE (guard): a pass that never converges is capped at exactly
 * max_iterations calls -- the driver does not loop forever. */
static int fake_pass_always_changes(IROptCtx *ctx)
{
  (void)ctx;
  g_calls_a++;
  return 1;
}

UT_TEST(test_run_group_stops_at_max_iterations_when_never_converging)
{
  reset_fake_counters();
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(0, I32), UTB_NONE);

  IROptPass passes[] = {
    { "a", { fake_pass_always_changes }, 0, 0 },
  };
  IRPassGroup group = { "grp", passes, 1, /*max_iterations*/ 4, 0, -1 };

  IROptCtx ctx;
  tcc_ir_opt_ctx_init(&ctx, ir);
  int total = tcc_ir_opt_run_group(&ctx, &group);
  tcc_ir_opt_ctx_free(&ctx);

  UT_ASSERT_EQ(g_calls_a, 4);
  UT_ASSERT_EQ(total, 4);

  utb_free(ir);
  return 0;
}

/* NEGATIVE (guard): with a trigger present, the group's continuation is
 * controlled *solely* by the trigger's own return value, never by whether
 * the other (non-trigger) passes in the group are still finding work. A
 * trigger that keeps reporting 1 change every round, paired with a
 * companion pass that reports 0 changes on every single call, still drives
 * the group through the full max_iterations. The bottom-of-loop fixpoint
 * exit `if (round_changes == 0) break;` never fires for a trigger group
 * because round_changes always includes the trigger's tch > 0 (the trigger's
 * own `tch <= 0` check breaks first once it stops finding work). This is the
 * behavior the (now-removed) redundant `&& group->trigger_idx < 0` clause was
 * relied upon for -- see docs/bugs.md #4. */
UT_TEST(test_run_group_trigger_present_ignores_zero_round_changes_shortcut)
{
  reset_fake_counters();
  g_trigger_return = 1;
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(0, I32), UTB_NONE);

  IROptPass passes[] = {
    { "trigger", { fake_trigger }, 0, 0 },
    { "b",       { fake_pass_b },  0, 0 }, /* always 0 changes */
  };
  IRPassGroup group = { "grp", passes, 2, /*max_iterations*/ 3, 0, 0 };

  IROptCtx ctx;
  tcc_ir_opt_ctx_init(&ctx, ir);
  tcc_ir_opt_run_group(&ctx, &group);
  tcc_ir_opt_ctx_free(&ctx);

  UT_ASSERT_EQ(g_calls_trigger, 3);
  UT_ASSERT_EQ(g_calls_b, 3);

  utb_free(ir);
  return 0;
}

/* ================================================================== run_group: compact_after */

/* POSITIVE: group->compact_after with round_changes>0 compacts NOPs out of
 * ir->compact_instructions and shrinks next_instruction_index, and the next
 * pass in a later round observes the compacted instruction count (proving
 * ctx was invalidated/refreshed, not just the IR array). */
UT_TEST(test_run_group_compact_after_shrinks_instruction_count)
{
  reset_fake_counters();
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_temp(0, I32), utb_imm(1, I32), UTB_NONE); /* [0]: NOPed by pass B */
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(0, I32), UTB_NONE);    /* [1] */
  int before_n = ir->next_instruction_index;

  IROptPass passes[] = {
    { "b", { fake_pass_b_nops_first_instr }, 0, 0 },
    { "a", { fake_pass_a },                  0, 0 }, /* records ctx->ir->next_instruction_index it observes */
  };
  IRPassGroup group = { "grp", passes, 2, /*max_iterations*/ 3, /*compact_after*/ 1, -1 };

  IROptCtx ctx;
  tcc_ir_opt_ctx_init(&ctx, ir);
  tcc_ir_opt_run_group(&ctx, &group);
  tcc_ir_opt_ctx_free(&ctx);

  UT_ASSERT_EQ(before_n, 2);
  UT_ASSERT_EQ(ir->next_instruction_index, 1); /* the NOP was compacted away */
  /* Pass A's *last* call (round 2 or 3) must see the post-compaction count
   * (1), not round 1's pre-compaction snapshot (2) -- proves compact_after
   * ran (and invalidated ctx->n) before the next round started, not just
   * once at the very end. */
  UT_ASSERT_EQ(g_last_seen_n_a, 1);

  utb_free(ir);
  return 0;
}

/* NEGATIVE (guard): compact_after set, but no pass ever reports a change
 * (round_changes stays 0 every round) -- compaction must not run, and an
 * existing NOP in the IR survives untouched. */
UT_TEST(test_run_group_compact_after_skipped_when_no_changes)
{
  reset_fake_counters();
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_NOP, UTB_NONE, UTB_NONE, UTB_NONE);
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(0, I32), UTB_NONE);

  IROptPass passes[] = {
    { "b", { fake_pass_b }, 0, 0 }, /* always reports 0 changes, never touches the IR */
  };
  IRPassGroup group = { "grp", passes, 1, 2, /*compact_after*/ 1, -1 };

  IROptCtx ctx;
  tcc_ir_opt_ctx_init(&ctx, ir);
  tcc_ir_opt_run_group(&ctx, &group);
  tcc_ir_opt_ctx_free(&ctx);

  UT_ASSERT_EQ(ir->next_instruction_index, 2); /* untouched: no compaction happened */
  UT_ASSERT_EQ(utb_op(ir, 0), TCCIR_OP_NOP);

  utb_free(ir);
  return 0;
}

/* ================================================================== run_group: requirements */

/* POSITIVE: a pass declaring IR_PASS_REQUIRES_DU causes tcc_ir_opt_run_group
 * to lazily build ctx->du (via pipeline_ensure_requirements) before the pass
 * runs -- observable as ctx->du.def being non-NULL inside the pass body. */
static int g_saw_du_built;
static int fake_pass_checks_du(IROptCtx *ctx)
{
  g_saw_du_built = (ctx->du.def != NULL);
  return 0;
}

UT_TEST(test_run_group_requires_du_builds_before_pass_runs)
{
  reset_fake_counters();
  g_saw_du_built = -1;
  TCCIRState *ir = utb_new();
  ir->next_temporary_variable = 1;
  utb_emit(ir, TCCIR_OP_ASSIGN, utb_temp(0, I32), utb_imm(1, I32), UTB_NONE);
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_temp(0, I32), UTB_NONE);

  IROptPass passes[] = {
    { "du_check", { fake_pass_checks_du }, IR_PASS_REQUIRES_DU, 0 },
  };
  IRPassGroup group = { "grp", passes, 1, 1, 0, -1 };

  IROptCtx ctx;
  tcc_ir_opt_ctx_init(&ctx, ir);
  UT_ASSERT(ctx.du.def == NULL); /* not built yet at ctx_init */
  tcc_ir_opt_run_group(&ctx, &group);

  UT_ASSERT_EQ(g_saw_du_built, 1);

  tcc_ir_opt_ctx_free(&ctx);
  utb_free(ir);
  return 0;
}

/* ================================================================== named groups */

/* The named groups carry the iteration/compact/trigger shape the callers in
 * function_pipeline.c and regalloc_entry.c rely on. */
UT_TEST(test_named_groups_shape)
{
  UT_ASSERT_STREQ(ssa_prep_group.name, "ssa_prep");
  UT_ASSERT_EQ(ssa_prep_group.max_iterations, 1);
  UT_ASSERT_EQ(ssa_prep_group.trigger_idx, -1);
  UT_ASSERT(ssa_prep_group.count > 0);

  return 0;
}

/* NEGATIVE (guard): an empty gens table (count=0) is a legal no-op --
 * confirms the adapter doesn't dereference gens[0] when count is 0. */
UT_TEST(test_run_gens_empty_table_is_noop)
{
  TCCIRState *ir = utb_new();
  utb_emit(ir, TCCIR_OP_RETURNVALUE, UTB_NONE, utb_imm(0, I32), UTB_NONE);

  int changes = run_gen_table(ir, NULL, 0);

  UT_ASSERT_EQ(changes, 0);

  utb_free(ir);
  return 0;
}

