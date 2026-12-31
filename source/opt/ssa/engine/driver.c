/*
 *  TCC IR - SSA optimization pass driver
 *
 *  Copyright (c) 2025 Mateusz Stadnik
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#define USING_GLOBALS
#include "ir.h"
#include "opt.h"
#include "opt_utils.h"
#include "mem_ssa.h"
#include "ssa_opt.h"
#include "opt/ssa/branch.h"
#include "const_string_fold.h"
#include "bitop_const_fold.h"
#include "load_cse.h"
#include "diamond_store_fwd.h"
#include "opt/ssa/strength.h"
#include "opt/ssa/reassoc.h"
#include "opt/ssa/fold.h"
#include "opt/ssa/cmp_eq.h"
#include "opt/ssa/vrp.h"
#include "opt/ssa/setif_or_taut.h"
#include "opt/ssa/bool_norm.h"
#include "opt/ssa/cmp_offset_fold.h"
#include "opt/ssa/tmp_block_const.h"
#include "opt/ssa/gvn.h"
#include "opt/ssa/cprop.h"
#include "opt/ssa/dup_diamond.h"


static const IRSSAOptGen *target_gens;
static int target_gen_count;

TCC_DBG_ENV_FLAG(ssa_opt_mem_ssa_fwd, "TCC_MEM_SSA_FWD")
TCC_DBG_ENV_FLAG(ssa_opt_mem_ssa_dump, "TCC_MEM_SSA_DUMP")
TCC_DBG_ENV_FLAG(ssa_opt_mem_ssa_verify_on, "TCC_MEM_SSA")

void tcc_ir_ssa_opt_register_target(const IRSSAOptGen *gens, int count)
{
  target_gens = gens;
  target_gen_count = count;
}

static void ssa_sync_next_temp_vreg(TCCIRState *ir, IRSSAState *ssa)
{
  if (!ir || !ssa)
    return;
  int pos = TCCIR_DECODE_VREG_TYPE(ssa->next_ssa_vreg) == TCCIR_VREG_TYPE_TEMP
                ? TCCIR_DECODE_VREG_POSITION(ssa->next_ssa_vreg)
                : ssa->next_ssa_vreg;
  if (ir->next_temporary_variable < pos)
    ir->next_temporary_variable = pos;
  ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
}

static int ssa_run_post_gvn_exposures(TCCIRState *ir, IRCFG *cfg, IRSSAState *ssa)
{
  int pre_ch = 0;
  ssa_sync_next_temp_vreg(ir, ssa);
  pre_ch += tcc_ir_opt_global_deref_cse_cfg(ir, cfg);
  pre_ch += tcc_ir_opt_bitfield_unit_narrow_ssa(ir, cfg, ssa);
  if (TCC_OPT(tcc_state, opt_store_load_fwd)) {
    if (!tcc_ir_opt_pass_disabled("ssa:cmp_loads")) {
      int c = ssa_opt_expose_cmp_loads_cfg(ir, cfg);
      if (c > 0) {
        pre_ch += c;
        tcc_ir_dump_after_pass(ir, "ssa:cmp_loads");
      }
    }
    if (!tcc_ir_opt_pass_disabled("ssa:sym_loads")) {
      int c = ssa_opt_expose_sym_loads_cfg(ir, cfg);
      if (c > 0) {
        pre_ch += c;
        tcc_ir_dump_after_pass(ir, "ssa:sym_loads");
      }
    }
  }

  if (!tcc_ir_opt_pass_disabled("ssa:decrement_to_carry") && ssa_opt_cfg_has_loop(cfg)) {
    int c = ssa_opt_decrement_to_carry_cfg(ir, cfg);
    if (c > 0) {
      pre_ch += c;
      tcc_ir_dump_after_pass(ir, "ssa:decrement_to_carry");
    }
  }
  ssa_sync_next_temp_vreg(ir, ssa);
  return pre_ch;
}

void tcc_ir_opt_run_ssa_pipeline(TCCIRState *ir, IRCFG *cfg, IRSSAState *ssa)
{
  TCCPassTimer ra2_pt;
  tcc_pass_timing_begin(&ra2_pt, "ra2:ssaopt");

  if (TCC_OPT(tcc_state, optimize) >= 1 && (!ssa || !ssa->uncompacted)) {
    int pre_ch = ssa_run_post_gvn_exposures(ir, cfg, ssa);
    if (pre_ch > 0 && ssa)
      ssa->run_gen++;
  }

  /* Memory-SSA (opt-in via TCC_MEM_SSA_FWD / TCC_MEM_SSA_DUMP / TCC_MEM_SSA). */
  {
    const int do_fwd = ssa_opt_mem_ssa_fwd();
    const int do_dump = ssa_opt_mem_ssa_dump();
    const int do_validate = ssa_opt_mem_ssa_verify_on() || do_dump;
    if (do_fwd || do_validate) {
      MemSSAState *msa = tcc_ir_mem_ssa_build(ir, cfg);
      if (msa) {
        if (do_validate && !tcc_ir_mem_ssa_verify(ir, msa))
          fprintf(stderr, "[mem-ssa] INVARIANT VIOLATION (%d instrs)\n",
                  ir->next_instruction_index);
        if (do_dump)
          tcc_ir_mem_ssa_dump(ir, msa);
        if (do_fwd)
          tcc_ir_mem_ssa_load_fwd(ir, msa);
        tcc_ir_mem_ssa_free(msa);
      }
    }
  }

  /* SSA optimization passes. */
  {
    IRSSAOptCtx ssa_opt_ctx;
    tcc_ir_ssa_opt_init(&ssa_opt_ctx, ir, ssa, cfg);
    if (TCC_OPT(tcc_state, optimize) >= 1) {
      tcc_ir_ssa_opt_run(&ssa_opt_ctx);
    } else {
      ssa_opt_dce(&ssa_opt_ctx);
    }
    if (tcc_state && TCC_OPT(tcc_state, optimize) >= 1 && TCC_OPT(tcc_state, opt_redundant_store) &&
        !tcc_ir_opt_pass_disabled("ssa:rmw_byte_clear")) {
      int c = tcc_ir_opt_rmw_byte_clear(ir);
      if (c && TCC_OPT(tcc_state, opt_dce))
      {
        ssa_opt_rebuild_uses(&ssa_opt_ctx);
        ssa_opt_dce(&ssa_opt_ctx);
      }
    }
    tcc_ir_dump_after_pass(ir, "ssa:rmw_byte_clear");
    if (tcc_state && TCC_OPT(tcc_state, optimize) >= 1 && TCC_OPT(tcc_state, opt_redundant_store) &&
        !tcc_ir_opt_pass_disabled("ssa:memmove_global_fwd")) {
      if (tcc_ir_opt_memmove_global_load_fwd(ir) > 0 && TCC_OPT(tcc_state, opt_dce)) {
        ssa_opt_rebuild_uses(&ssa_opt_ctx);
        ssa_opt_dce(&ssa_opt_ctx);
      }
    }
    tcc_ir_dump_after_pass(ir, "ssa:memmove_global_fwd");
    tcc_ir_ssa_opt_free(&ssa_opt_ctx);
    cfg = ssa->cfg;
  }
  ssa_opt_strip_pad_nops(ir, cfg, ssa);
  tcc_ir_dump_ssa_after_pass(ir, ssa, "ssa_phi_opt");
  dbg_scan_imm_dest(ir, "ssa_opt_block");
  dbg_scan_overlap(ir, "ssa_opt_block");
  tcc_pass_timing_end(&ra2_pt, -1);
}

int ssa_opt_run_gens(IRSSAOptCtx *ctx, const IRSSAOptGen *gens, int count)
{
  TCCIRState *ir = ctx->ir;
  int changes = 0;
  /* Every instruction asked every pattern for its opcode. */
  short first[TCCIR_OP_COUNT];
  memset(first, -1, sizeof first);
  for (int g = count - 1; g >= 0; g--)
    if (gens[g].op >= 0 && gens[g].op < TCCIR_OP_COUNT)
      first[gens[g].op] = (short)g;

  for (int i = 0; i < ir->next_instruction_index; i++) {
    int op = ir->compact_instructions[i].op;
    if (op != TCCIR_OP_NOP && first[op] >= 0) {
      for (int g = first[op]; g < count; g++) {
        if (gens[g].op != op)
          continue;
        int c = gens[g].fn(ctx, i);
        if (c > 0) {
          changes += c;
          break;
        }
      }
    }
  }

  return changes;
}

static void ssa_orphan_cmp_nop(void *opaque, int i)
{
  ssa_opt_nop_instr(opaque, i);
}

/* One slot per pass for the rerun tracker; passes listed twice share one. */
enum
{
  SSA_SLOT_var_forward,
  SSA_SLOT_sccp,
  SSA_SLOT_cprop,
  SSA_SLOT_var_to_param_forward,
  SSA_SLOT_tmp_block_const,
  SSA_SLOT_fold,
  SSA_SLOT_const_prop_tmp,
  SSA_SLOT_load_cse,
  SSA_SLOT_slot_const,
  SSA_SLOT_diamond_store_fwd,
  SSA_SLOT_const_string_fold,
  SSA_SLOT_mem_inline,
  SSA_SLOT_bitop_const_fold,
  SSA_SLOT_ptr_store_dse,
  SSA_SLOT_ptr_silent_store,
  SSA_SLOT_branch,
  SSA_SLOT_switch_fold,
  SSA_SLOT_cmp_eq_prop,
  SSA_SLOT_vrp,
  SSA_SLOT_setif_mask_fold,
  SSA_SLOT_cmp_offset_fold,
  SSA_SLOT_reassoc,
  SSA_SLOT_strength,
  SSA_SLOT_narrow,
  SSA_SLOT_gvn,
  SSA_SLOT_dup_diamond,
  SSA_SLOT_pure_call_cse,
  SSA_SLOT_phi_simplify,
  SSA_SLOT_loop_const_sim,
  SSA_SLOT_dead_loop,
  SSA_SLOT_decrement_to_zero,
  SSA_SLOT_stack_deref_fold,
  SSA_SLOT_copy_fwd,
  SSA_SLOT_load_combine,
  SSA_SLOT_deref_indexed,
  SSA_SLOT_addr_reassoc,
  SSA_SLOT_orphan_cmp,
  SSA_SLOT_dce,
  SSA_SLOT_dce_light,
  SSA_SLOT_bool_norm,
  SSA_SLOT_target_gens,
  SSA_SLOT_COUNT
};

/* What a schedule entry is gated on, read when it is about to run. */
enum
{
  SG_ALWAYS,
  SG_CONST_PROP, /* -fopt-const-prop */
  SG_VRP,        /* -fopt-vrp */
  SG_O1,         /* optimize > 0 */
  SG_O2,         /* optimize >= 2 */
  SG_O1_SLFWD,   /* optimize > 0 and -fopt-store-load-fwd */
  SG_UNROLL      /* -fopt-loop-unroll */
};

static int ssa_gate_open(int gate)
{
  if (!tcc_state)
    return gate == SG_ALWAYS;
  switch (gate)
  {
  case SG_CONST_PROP: return TCC_OPT(tcc_state, opt_const_prop) != 0;
  case SG_VRP: return TCC_OPT(tcc_state, opt_vrp) != 0;
  case SG_O1: return TCC_OPT(tcc_state, optimize) > 0;
  case SG_O2: return TCC_OPT(tcc_state, optimize) >= 2;
  case SG_O1_SLFWD: return TCC_OPT(tcc_state, optimize) > 0 && TCC_OPT(tcc_state, opt_store_load_fwd);
  case SG_UNROLL: return TCC_OPT(tcc_state, opt_loop_unroll) != 0;
  default: return 1;
  }
}

typedef struct SsaPass
{
  uint8_t slot, gate, modes;
  const char *name;
  int (*fn)(IRSSAOptCtx *ctx);
} SsaPass;

enum {
  SM_MAIN       = 1u << 0,
  SM_FB         = 1u << 1,
  SM_BOTH       = SM_MAIN | SM_FB,
  SM_PRELOOP    = 1u << 2,
  SM_INTERLEVEL = 1u << 3
};

/* The rerun tracker: a pass that changed nothing cannot change anything until
 * some other pass has touched the IR -- run clean at generation G, it skips
 * while the generation is G.  Generation 0 is "has not run".  Persisted on
 * IRSSAState across the unified pre-loop -> loop -> late SSA schedule. */
typedef struct SsaRun
{
  uint32_t *generation;
  uint32_t *clean_at;
  uint32_t local_gen;
  uint32_t local_clean[64];
} SsaRun;

typedef char ssa_slot_count_fits_in_ssa_state[(SSA_SLOT_COUNT <= 64) ? 1 : -1];

static void ssa_run_bind(SsaRun *r, IRSSAState *ssa)
{
  if (ssa) {
    if (ssa->run_gen == 0)
      ssa->run_gen = 1;
    r->generation = &ssa->run_gen;
    r->clean_at = ssa->clean_at;
  } else {
    memset(r, 0, sizeof(*r));
    r->local_gen = 1;
    r->generation = &r->local_gen;
    r->clean_at = r->local_clean;
  }
}

/* Runs one pass under its gate, the timer and the -dump-ir-passes hook.  A
 * skipped or gated-off pass still dumps: every pass stays observable via
 * -dump-ir-passes=<name> and the golden-IR harness sees what running it would
 * have shown. */
static int ssa_run_one(IRSSAOptCtx *ctx, SsaRun *r, const SsaPass *p)
{
  int c = 0;
  if (r->clean_at[p->slot] != *r->generation && !tcc_ir_opt_pass_disabled(p->name))
  {
    TCC_PASS_TIMED(c, p->name, ssa_gate_open(p->gate) ? p->fn(ctx) : 0);
    if (c > 0)
      (*r->generation)++;
    else
      r->clean_at[p->slot] = *r->generation;
  }
  dbg_scan_imm_dest(ctx->ir, p->name);
  tcc_ir_dump_after_pass(ctx->ir, p->name);
  return c;
}

static int ssa_run_list(IRSSAOptCtx *ctx, SsaRun *r, const SsaPass *list, int n,
                        uint8_t mode, uint8_t req)
{
  int changes = 0;
  for (int i = 0; i < n; i++)
    if (req == 0 ? (list[i].modes & mode)
                 : (((list[i].modes & mode) || !(list[i].modes & SM_BOTH)) &&
                    (list[i].modes & req)))
      changes += ssa_run_one(ctx, r, &list[i]);
  return changes;
}

static int ssa_run_orphan_cmp(IRSSAOptCtx *ctx)
{
  return tcc_ir_opt_orphan_cmp_elim_ex(ctx->ir, ssa_orphan_cmp_nop, ctx);
}

static int ssa_has_fp_conv_helper(const TCCIRState *ir)
{
  if (!ir)
    return 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    IRQuadCompact *q = &ir->compact_instructions[i];
    if (q->op != TCCIR_OP_FUNCCALLVAL)
      continue;
    Sym *cs = tcc_ir_op_src1_sym(ir, q);
    const char *nm = cs ? ir_opt_helper_table_name(cs) : NULL;
    if (nm && (!strcmp(nm, "__aeabi_f2d") || !strcmp(nm, "__aeabi_d2f")))
      return 1;
  }
  return 0;
}

static int ssa_run_narrow(IRSSAOptCtx *ctx)
{
  int ch = ssa_opt_narrow(ctx);
  if (tcc_state && !tcc_state->ir_post_float_narrow) {
    tcc_state->ir_post_float_narrow = 1;
    if (ssa_has_fp_conv_helper(ctx->ir)) {
      if (ctx->ssa) {
        ctx->ssa->clean_at[SSA_SLOT_sccp] = 0;
        ctx->ssa->clean_at[SSA_SLOT_fold] = 0;
      }
      if (ch == 0)
        ch = 1;
    }
  }
  return ch;
}

static int ssa_run_target_gens(IRSSAOptCtx *ctx)
{
  return ssa_opt_run_gens(ctx, target_gens, target_gen_count);
}

static int ssa_run_mem_inline(IRSSAOptCtx *ctx)
{
  TCCIRState *ir = ctx->ir;
  if (!ir || !ctx->ssa)
    return 0;
  int has_call = 0;
  for (int i = 0; i < ir->next_instruction_index; i++) {
    TccIrOp op = ir->compact_instructions[i].op;
    if (op == TCCIR_OP_FUNCCALLVAL || op == TCCIR_OP_FUNCCALLVOID) {
      has_call = 1;
      break;
    }
  }
  if (!has_call)
    return 0;
  int next_pos = TCCIR_DECODE_VREG_TYPE(ctx->ssa->next_ssa_vreg) == TCCIR_VREG_TYPE_TEMP
                     ? TCCIR_DECODE_VREG_POSITION(ctx->ssa->next_ssa_vreg)
                     : ctx->ssa->next_ssa_vreg;
  if (ir->next_temporary_variable < next_pos)
    ir->next_temporary_variable = next_pos;
  int ch = tcc_ir_opt_mem_inline_cfg(ir, ctx->cfg);
  if (ch > 0)
  {
    if (ir->next_temporary_variable > next_pos)
      ctx->ssa->next_ssa_vreg = TCCIR_ENCODE_VREG(TCCIR_VREG_TYPE_TEMP, ir->next_temporary_variable);
    tcc_ir_ssa_opt_rebuild(ctx);
  }
  return ch;
}

#define P(slot, gate, modes, nm, f) { SSA_SLOT_##slot, gate, modes, nm, f }

/* Unified single-SSA optimization schedule: SM_MAIN runs on bodies with
 * promoted variables (phis present); SM_FB runs when nothing was promotable
 * (all variables address-taken), substituting ssa:var_forward and omitting
 * phi/loop-only passes.  Loop-free bodies execute this schedule once; cyclic
 * bodies pre-simplify the subset flagged SM_PRELOOP before unroll/rotate/LICM
 * and resume at the persisted SsaRun generation afterwards. */
static const SsaPass ssa_passes[] = {
  P(var_forward, SG_ALWAYS, SM_FB | SM_PRELOOP, "ssa:var_forward", ssa_opt_var_forward),
  P(sccp, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:sccp", ssa_opt_sccp),
  P(cprop, SG_ALWAYS, SM_MAIN | SM_PRELOOP, "ssa:cprop", ssa_opt_cprop),
  P(var_to_param_forward, SG_ALWAYS, SM_MAIN | SM_PRELOOP, "ssa:var_to_param_forward", ssa_opt_var_to_param_forward),
  P(tmp_block_const, SG_CONST_PROP, SM_MAIN | SM_PRELOOP, "ssa:tmp_block_const", ssa_opt_tmp_block_const),
  P(fold, SG_ALWAYS, SM_MAIN | SM_PRELOOP, "ssa:fold", ssa_opt_fold),
  P(cprop, SG_ALWAYS, SM_MAIN | SM_PRELOOP, "ssa:cprop", ssa_opt_cprop),
  P(const_prop_tmp, SG_ALWAYS, SM_MAIN | SM_PRELOOP, "ssa:const_prop_tmp", ssa_opt_const_prop_tmp),
  P(stack_deref_fold, SG_O1, SM_INTERLEVEL, "ssa:stack_deref_fold", ssa_opt_stack_deref_fold),
  P(load_cse, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:load_cse", ssa_opt_load_cse),
  P(slot_const, SG_O1_SLFWD, SM_BOTH | SM_PRELOOP, "ssa:slot_const", ssa_opt_slot_const),
  P(diamond_store_fwd, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:diamond_store_fwd", ssa_opt_diamond_store_fwd),
  P(const_string_fold, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:const_string_fold", tcc_ir_ssa_opt_const_string_fold),
  P(mem_inline, SG_O1, SM_BOTH, "ssa:mem_inline", ssa_run_mem_inline),
  P(bitop_const_fold, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:bitop_const_fold", tcc_ir_ssa_opt_bitop_const_fold),
  P(ptr_store_dse, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:ptr_store_dse", tcc_ir_ssa_opt_ptr_store_dse),
  P(ptr_silent_store, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:ptr_silent_store", tcc_ir_ssa_opt_ptr_silent_store),
  P(cprop, SG_ALWAYS, SM_FB | SM_PRELOOP, "ssa:cprop", ssa_opt_cprop),
  P(fold, SG_ALWAYS, SM_FB | SM_PRELOOP, "ssa:fold", ssa_opt_fold),
  P(const_prop_tmp, SG_ALWAYS, SM_FB | SM_PRELOOP, "ssa:const_prop_tmp", ssa_opt_const_prop_tmp),
  P(dce_light, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:dce_light", ssa_opt_dce_light),
  P(branch, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:branch", ssa_opt_branch),
  P(switch_fold, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:switch_fold", ssa_opt_switch_fold),
  P(cmp_eq_prop, SG_ALWAYS, SM_MAIN | SM_PRELOOP, "ssa:cmp_eq_prop", ssa_opt_cmp_eq_prop),
  P(vrp, SG_VRP, SM_BOTH | SM_PRELOOP, "ssa:vrp", ssa_opt_vrp),
  P(setif_mask_fold, SG_CONST_PROP, SM_BOTH | SM_PRELOOP, "ssa:setif_mask_fold", ssa_opt_setif_mask_fold),
  P(cmp_offset_fold, SG_CONST_PROP, SM_BOTH | SM_PRELOOP, "ssa:cmp_offset_fold", ssa_opt_cmp_offset_fold),
  P(reassoc, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:reassoc", ssa_opt_reassoc),
  P(strength, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:strength", ssa_opt_strength),
  P(narrow, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:narrow", ssa_run_narrow),
  P(gvn, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:gvn", ssa_opt_gvn),
  P(dup_diamond, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:dup_diamond", ssa_opt_dup_diamond),
  P(pure_call_cse, SG_ALWAYS, SM_MAIN | SM_PRELOOP, "ssa:pure_call_cse", ssa_opt_pure_call_cse),
  P(phi_simplify, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:phi_simplify", ssa_opt_phi_simplify),
  P(loop_const_sim, SG_UNROLL, SM_BOTH, "ssa:loop_const_sim", ssa_opt_loop_const_sim_ssa),
  /* -O2, not -O1: gcc deletes a pure counting loop only at -O2 -- its -O1
   * folds the body to a constant but still runs the trip count.  Gating this
   * at -O1 made our -O1 strictly stronger than its gcc peer, to the point
   * that bench_conditionals compiled byte-identically at -O1 and -O2 here
   * while gcc -O1 spent 4034 cycles on an empty loop.  Deleting the loop
   * belongs to the heavy tier alongside unrolling/LICM/IV-strength-red. */
  P(dead_loop, SG_O2, SM_MAIN, "ssa:dead_loop", ssa_opt_dead_loop),
  P(decrement_to_zero, SG_O1, SM_MAIN, "ssa:decrement_to_zero", ssa_opt_decrement_to_zero_ssa),
  P(stack_deref_fold, SG_O1, SM_BOTH, "ssa:stack_deref_fold", ssa_opt_stack_deref_fold),
  /* After stack_deref_fold: a field read through `t1 = &t0` is a StackLoc only now. */
  P(copy_fwd, SG_O1_SLFWD, SM_BOTH | SM_INTERLEVEL, "ssa:copy_fwd", ssa_opt_copy_fwd),
  P(load_cse, SG_ALWAYS, SM_INTERLEVEL, "ssa:load_cse", ssa_opt_load_cse),
  P(load_combine, SG_O2, SM_BOTH | SM_PRELOOP, "ssa:load_combine", ssa_opt_load_combine),
  P(deref_indexed, SG_O1, SM_BOTH, "ssa:deref_indexed", ssa_opt_deref_indexed),
  P(orphan_cmp, SG_ALWAYS, SM_MAIN | SM_PRELOOP, "ssa:orphan_cmp", ssa_run_orphan_cmp),
  P(dce, SG_ALWAYS, SM_BOTH | SM_PRELOOP, "ssa:dce", ssa_opt_dce),
};
static const SsaPass ssa_target_pass = P(target_gens, SG_ALWAYS, SM_MAIN, "ssa:target_gens", ssa_run_target_gens);
static const SsaPass ssa_addr_reassoc_pass = P(addr_reassoc, SG_O1, SM_BOTH, "ssa:addr_reassoc", ssa_opt_addr_reassoc);

/* The convergence tail: branch folds late in the main loop expose
 * reaching-constant chains the capped loop never revisits; this cheap
 * quintet finishes them off (304_fuzz whole-program fold). */
static const SsaPass ssa_tail_passes[] = {
  P(tmp_block_const, SG_CONST_PROP, SM_MAIN, "ssa:tmp_block_const", ssa_opt_tmp_block_const),
  P(fold, SG_ALWAYS, SM_MAIN, "ssa:fold", ssa_opt_fold),
  P(cprop, SG_ALWAYS, SM_MAIN, "ssa:cprop", ssa_opt_cprop),
  P(branch, SG_ALWAYS, SM_MAIN, "ssa:branch", ssa_opt_branch),
  P(dce_light, SG_ALWAYS, SM_MAIN, "ssa:dce", ssa_opt_dce_light),
};
static const SsaPass ssa_final_dce_pass = P(dce, SG_ALWAYS, SM_BOTH, "ssa:dce", ssa_opt_dce);
static const SsaPass ssa_bool_norm_pass = P(bool_norm, SG_ALWAYS, SM_BOTH, "ssa:bool_norm", ssa_opt_bool_norm);
#undef P

#define SSA_COUNTOF(a) ((int)(sizeof(a) / sizeof((a)[0])))

static int ssa_run_post_pass_dce(IRSSAOptCtx *ctx, SsaRun *r, const SsaPass *p, int add_self)
{
  int c = ssa_run_one(ctx, r, p);
  if (c <= 0)
    return 0;
  return (add_self ? 1 : c) + ssa_opt_dce_light(ctx);
}

static int ssa_run_bool_norm(IRSSAOptCtx *ctx, SsaRun *r, int dce_after)
{
  if (!(tcc_state && TCC_OPT(tcc_state, opt_const_prop)))
    return 0;
  if (dce_after)
    return ssa_run_post_pass_dce(ctx, r, &ssa_bool_norm_pass, 0);
  return ssa_run_one(ctx, r, &ssa_bool_norm_pass);
}

static void ssa_finish_first_uncompacted_sweep(IRSSAOptCtx *ctx, SsaRun *r, int *changes)
{
  int rr = 0;
  if (ctx->ssa && !ctx->ssa->did_reroll) {
    ctx->ssa->did_reroll = 1;
    if (tcc_state && TCC_OPT(tcc_state, opt_reroll) && !tcc_ir_opt_pass_disabled("ssa:reroll")) {
      TCC_PASS_TIMED(rr, "ssa:reroll", ssa_opt_reroll(ctx));
      if (rr > 0) {
        if (!ctx->ssa->has_shuffle)
          ssa_opt_lay_out_ssa(ctx);
        *changes += rr;
        (*r->generation)++;
      }
    }
    tcc_ir_dump_after_pass(ctx->ir, "ssa:reroll");
  }
  if (!ctx->ssa || !ctx->ssa->uncompacted)
    return;
  ctx->ssa->uncompacted = 0;
  if (rr > 0 && tcc_state) {
    int lc = 0;
    if (!tcc_ir_opt_pass_disabled("ssa:rotate"))
      lc += ssa_opt_rotate(ctx);
    if (TCC_OPT(tcc_state, opt_licm) && !tcc_ir_opt_pass_disabled("ssa:licm"))
      lc += ssa_opt_licm(ctx);
    if (TCC_OPT(tcc_state, opt_iv_strength_red) && !tcc_ir_opt_pass_disabled("ssa:iv_strength_reduction"))
      lc += ssa_opt_iv_strength(ctx);
    if (TCC_OPT(tcc_state, opt_loop_unroll) && TCC_OPT(tcc_state, opt_unroll_loops) &&
        TCC_OPT(tcc_state, optimize) >= 2 && !TCC_OPT(tcc_state, optimize_size) &&
        !tcc_ir_opt_pass_disabled("ssa:loop_unroll_partial"))
      lc += ssa_opt_loop_unroll_partial(ctx);
    if (lc > 0) {
      if (!ctx->ssa->has_shuffle)
        ssa_opt_lay_out_ssa(ctx);
      *changes += lc;
      (*r->generation)++;
    }
  }
  const int old_n = ctx->ir->next_instruction_index;
  IRCFG *ncfg = ctx->cfg;
  int cfg_ch = ssa_opt_compact_nops_keep_ssa(ctx->ir, &ncfg, ctx->ssa, ctx->ssa->has_shuffle);
  ctx->cfg = ncfg;
  int did_compact = (cfg_ch || ctx->ir->next_instruction_index != old_n);
  if (did_compact)
    tcc_ir_compact_temps_ssa(ctx->ir, ctx->ssa);
  int pre_ch = (tcc_state && TCC_OPT(tcc_state, optimize) >= 1)
                   ? ssa_run_post_gvn_exposures(ctx->ir, ctx->cfg, ctx->ssa)
                   : 0;
  if (did_compact || pre_ch > 0)
    tcc_ir_ssa_opt_rebuild(ctx);
  if (cfg_ch || pre_ch > 0) {
    *changes += cfg_ch + pre_ch;
    (*r->generation)++;
  }
}

int tcc_ir_ssa_opt_run(IRSSAOptCtx *ctx)
{
  int total = 0;
  int iteration = 0;
  const int max_iterations = 7;
  const int has_promotable = (ctx->ssa && ctx->ssa->is_promotable != NULL);
  int changes;
  SsaRun r;
  ssa_run_bind(&r, ctx->ssa);
  ctx->is_early = 0;

  /* Re-open only the two slots whose rules widen after a pre-loop stage:
   *  - ssa:gvn enables symaddr hoisting & indexed-access GVN when !is_early;
   *  - ssa:sccp / ssa:fold enable HE_WIDEN/HE_NARROW after ir_post_float_narrow. */
  if (ctx->ir && *r.generation > 1) {
    int need_gvn = 0;
    const int n = ctx->ir->next_instruction_index;
    for (int i = 0; i < n && !need_gvn; i++) {
      IRQuadCompact *q = &ctx->ir->compact_instructions[i];
      if (q->op == TCCIR_OP_NOP)
        continue;
      if (q->op == TCCIR_OP_LOAD_INDEXED || q->op == TCCIR_OP_STORE_INDEXED) {
        need_gvn = 1;
        break;
      }
      int call_callee = (q->op == TCCIR_OP_FUNCCALLVAL || q->op == TCCIR_OP_FUNCCALLVOID);
      if (!call_callee && irop_config[q->op].has_src1 && irop_is_sym(tcc_ir_op_get_src1(ctx->ir, q)))
        need_gvn = 1;
      else if (irop_config[q->op].has_src2 && irop_is_sym(tcc_ir_op_get_src2(ctx->ir, q)))
        need_gvn = 1;
    }
    if (need_gvn)
      r.clean_at[SSA_SLOT_gvn] = 0;
    if (tcc_state && tcc_state->ir_post_float_narrow && ssa_has_fp_conv_helper(ctx->ir)) {
      r.clean_at[SSA_SLOT_sccp] = 0;
      r.clean_at[SSA_SLOT_fold] = 0;
    }
  }

  if (!has_promotable) {
    for (int iter = 0; iter < max_iterations; iter++) {
      changes = ssa_run_list(ctx, &r, ssa_passes, SSA_COUNTOF(ssa_passes), SM_FB, 0);
      if (iter == 0)
        ssa_finish_first_uncompacted_sweep(ctx, &r, &changes);
      int gc = tcc_ir_ssa_opt_guard_collapse_ex(ctx, 1, 0);
      if (gc > 0) {
        changes += gc;
        (*r.generation)++;
      }
      total += changes;
      if (!changes)
        break;
    }
    total += ssa_run_bool_norm(ctx, &r, 1);
    total += tcc_ir_ssa_opt_run_target(ctx);
    total += ssa_run_post_pass_dce(ctx, &r, &ssa_addr_reassoc_pass, 1);
    if (!ctx->ssa || ctx->ssa->uds_ran_gen != *r.generation) {
      ctx->uds_done = 0;
      r.clean_at[SSA_SLOT_dce] = 0;
      total += ssa_run_one(ctx, &r, &ssa_final_dce_pass);
    }
    if (tcc_state)
      tcc_state->ir_post_float_narrow = 1;
    return total;
  }

  do {
    iteration++;
    changes = ssa_run_list(ctx, &r, ssa_passes, SSA_COUNTOF(ssa_passes), SM_MAIN, 0);
    if (iteration == 1)
      ssa_finish_first_uncompacted_sweep(ctx, &r, &changes);
    if (target_gens && target_gen_count > 0)
      changes += ssa_run_one(ctx, &r, &ssa_target_pass);
    total += changes;
  } while (changes > 0 && iteration < max_iterations);

  /* After the target generators, which form many of the indexed accesses it
   * groups (ARM's shl+add+load -> LOAD_INDEXED); once, so that one base
   * serves every member of a group. */
  total += ssa_run_post_pass_dce(ctx, &r, &ssa_addr_reassoc_pass, 1);

  /* AFTER the main loop, never inside it: bool_norm deletes the `CMP b,#0`
   * that setif_mask_fold matches on, so running the two together lets whichever
   * fires first in an iteration rob the other of its shape. */
  total += ssa_run_bool_norm(ctx, &r, 0);

  /* The convergence tail must run BEFORE guard_collapse, the pipeline terminator. */
  for (int tail = 0; tail < 8 && !tcc_ir_opt_pass_disabled("ssa:late_tail"); tail++) {
    int ch = 0;
    for (int i = 0; i < SSA_COUNTOF(ssa_tail_passes); i++)
      if (ssa_tail_passes[i].gate == SG_ALWAYS || ssa_gate_open(ssa_tail_passes[i].gate))
        ch += ssa_run_one(ctx, &r, &ssa_tail_passes[i]);
    total += ch;
    if (!ch)
      break;
  }

  /* Run one final full store-DCE sweep only if passes after the last heavy
   * DSE sweep mutated the IR. */
  if (!ctx->ssa || ctx->ssa->uds_ran_gen != *r.generation) {
    ctx->uds_done = 0;
    r.clean_at[SSA_SLOT_dce] = 0;
    total += ssa_run_one(ctx, &r, &ssa_final_dce_pass);
  }
  if (tcc_state)
    tcc_state->ir_post_float_narrow = 1;

  {
    int _c;
    const int known_clean = r.clean_at[SSA_SLOT_load_cse] == *r.generation &&
                            r.clean_at[SSA_SLOT_cprop] == *r.generation &&
                            r.clean_at[SSA_SLOT_fold] == *r.generation &&
                            r.clean_at[SSA_SLOT_branch] == *r.generation;
    TCC_PASS_TIMED(_c, "ssa:guard_collapse", tcc_ir_ssa_opt_guard_collapse_ex(ctx, 1, known_clean));
    total += _c;
  }

  return total;
}

static void ssa_run_early_ctx_impl(IRSSAOptCtx *ctx, uint8_t req)
{
  if (!ctx || !ctx->ir || !ctx->cfg || !ctx->ssa ||
      (tcc_state && TCC_OPT(tcc_state, optimize) < 1))
    return;
  const int has_promotable = (ctx->ssa->is_promotable != NULL);
  const uint8_t mode = has_promotable ? SM_MAIN : SM_FB;
  SsaRun r;
  ssa_run_bind(&r, ctx->ssa);
  int iteration = 0, changes, total = 0;
  ctx->is_early = 1;
  ctx->uds_done = 0;
  do {
    iteration++;
    changes = ssa_run_list(ctx, &r, ssa_passes, SSA_COUNTOF(ssa_passes), mode, req);
    total += changes;
  } while (changes > 0 && iteration < 3);
  if (total > 0) {
    if (!ssa_opt_refresh_cfg(ctx))
      tcc_ir_ssa_opt_rebuild(ctx);
  }
}

void tcc_ir_opt_run_ssa_early_ctx(IRSSAOptCtx *ctx)
{
  ssa_run_early_ctx_impl(ctx, SM_PRELOOP);
}

void tcc_ir_opt_run_ssa_early_interlevel_ctx(IRSSAOptCtx *ctx)
{
  ssa_run_early_ctx_impl(ctx, SM_PRELOOP | SM_INTERLEVEL);
}

static void ssa_run_early_impl(TCCIRState *ir, IRCFG *cfg, IRSSAState *ssa, uint8_t req)
{
  IRSSAOptCtx ssa_opt_ctx;
  if (!ir || !cfg || !ssa || (tcc_state && TCC_OPT(tcc_state, optimize) < 1))
    return;
  tcc_ir_ssa_opt_init(&ssa_opt_ctx, ir, ssa, cfg);
  ssa_run_early_ctx_impl(&ssa_opt_ctx, req);
  tcc_ir_ssa_opt_free(&ssa_opt_ctx);
}

void tcc_ir_opt_run_ssa_early(TCCIRState *ir, IRCFG *cfg, IRSSAState *ssa)
{
  ssa_run_early_impl(ir, cfg, ssa, SM_PRELOOP);
}

void tcc_ir_opt_run_ssa_early_interlevel(TCCIRState *ir, IRCFG *cfg, IRSSAState *ssa)
{
  ssa_run_early_impl(ir, cfg, ssa, SM_PRELOOP | SM_INTERLEVEL);
}

int tcc_ir_ssa_opt_run_target(IRSSAOptCtx *ctx)
{
  if (!target_gens || target_gen_count <= 0)
    return 0;
  int total = 0;
  for (int iter = 0; iter < 3; iter++) {
    int changes = ssa_opt_run_gens(ctx, target_gens, target_gen_count);
    if (changes == 0)
      break;
    total += changes;
    /* DCE removes instructions we NOP'd; rerun cprop to clean up new copies. */
    ssa_opt_cprop(ctx);
    ssa_opt_dce(ctx);
  }
  return total;
}
