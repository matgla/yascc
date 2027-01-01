/*
 *  TCC IR - SSA Optimization Engine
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

#pragma once

#include "cfg.h"
#include "ssa.h"

struct TCCIRState;
struct IRQuadCompact;
typedef struct IRQuadCompact IRQuadCompact;

/* ============================================================================
 * SSA Use-Def Chains
 * ============================================================================ */

enum { SSA_USE_INSTR = 0, SSA_USE_PHI = 1 };

typedef struct IRSSAUse {
#if TCC_IR_SMALL_QUAD
  /* On the device a function's instructions, blocks and a phi's operands are
   * counted in 16 bits (small_ir.h): half the size, for the fourteen thousand
   * lists of the largest function of a Zig kernel. */
  uint16_t idx;
  uint16_t slot : 15;
  uint16_t kind : 1;
#else
  int idx;               /* instruction index (INSTR) or block (PHI) */
  signed int slot : 31;  /* phi operand slot (PHI only) */
  unsigned int kind : 1; /* SSA_USE_INSTR / SSA_USE_PHI */
#endif
} IRSSAUse;

typedef struct IRSSAVregInfo {
  int def_instr;      /* instruction index, -1 if phi/entry */
  int def_phi_block;  /* block ID if phi, -1 otherwise */
  int def_count : 26; /* number of INSTRUCTION definitions; see ssa_opt_def_total */
  unsigned use_cap_log2 : 6; /* `uses` has room for 1 << this, when not NULL */
  IRSSAUse *uses;     /* kept by a rebuild, which only resets use_count */
  int use_count;
} IRSSAVregInfo;

/* Total number of definitions of a vreg, phi included.
 *
 * def_count counts instruction defs ONLY -- a phi def records itself in
 * def_phi_block and leaves def_count alone.  So a vreg that is defined by a phi
 * and then re-defined in place (`T <-- x [STORE]`, what an assignment to a
 * register-promoted local lowers to) reports def_count == 1 and looks like
 * clean SSA to a `def_count > 1` test.  Any transform whose correctness rests
 * on "this value has exactly one definition" must ask for the total, or it will
 * forward across the second def. */
static inline int ssa_opt_def_total(const IRSSAVregInfo *vi)
{
  if (!vi)
    return 0;
  return vi->def_count + (vi->def_phi_block >= 0 ? 1 : 0);
}

/* ============================================================================
 * Optimization Context
 * ============================================================================ */

typedef struct IRSSAEdit IRSSAEdit;

typedef struct IRSSAOptCtx {
  struct TCCIRState *ir;
  IRSSAState *ssa;
  IRCFG *cfg;
  IRSSAVregInfo *vinfo;   /* indexed by TEMP vreg position */
  int vinfo_cap;
  int changes;
  int no_stack_fwd;       /* disable stack store-load forwarding in load_cse */
  int is_early;           /* 1 during run_early_ssa_stage */
  int uds_done;           /* 1 once heavy store-DCE ran in this context */
  IRSSAEdit *edit;        /* non-NULL between ssa_edit_begin and ssa_edit_commit */
} IRSSAOptCtx;

/* ============================================================================
 * Generator: explicit per-opcode rewrite rule (like thop_* instruction builders)
 * ============================================================================ */

typedef int (*ssa_gen_fn)(IRSSAOptCtx *ctx, int instr_idx);

typedef struct IRSSAOptGen {
  int op;
  ssa_gen_fn fn;
  const char *name;
} IRSSAOptGen;

/* ============================================================================
 * Pass Descriptor
 * ============================================================================ */

typedef int (*ssa_pass_fn)(IRSSAOptCtx *ctx);

typedef struct IRSSAOptPass {
  const char *name;
  ssa_pass_fn run;              /* custom pass function, or NULL */
  const IRSSAOptGen *gens;      /* generator table, or NULL */
  int gen_count;
} IRSSAOptPass;

/* ============================================================================
 * Driver API
 * ============================================================================ */

void tcc_ir_ssa_opt_init(IRSSAOptCtx *ctx, struct TCCIRState *ir,
                         IRSSAState *ssa, IRCFG *cfg);
void ssa_opt_rebuild_uses(IRSSAOptCtx *ctx);
void tcc_ir_ssa_opt_rebuild(IRSSAOptCtx *ctx);
void tcc_ir_ssa_opt_free(IRSSAOptCtx *ctx);
int tcc_ir_ssa_opt_run(IRSSAOptCtx *ctx);
/* Fixpoint over {load_cse, cprop, fold, branch, light dce} peeling
 * sequential constant-guard chains one folded branch per round.
 * idle_cleanup: also run the jump-retarget/fallthrough/global-store-dse
 * cleanup when THIS invocation folded nothing but a fall-through JUMP
 * (folded guard hopping over its NOP'd abort arm) is present — an earlier
 * pipeline iteration's branch/dce may have left that residue, which fences
 * global_store_dse.  Only the SSA driver passes 1; regalloc's post-SSA loop
 * must not (shape churn there exposed miscompiles). */
int tcc_ir_ssa_opt_guard_collapse_ex(IRSSAOptCtx *ctx, int idle_cleanup, int known_clean);
/* Same-block store-store DSE for full-width stores through single-def
 * TEMP pointer derefs (bitfield RMW chains after store→load forwarding). */
int tcc_ir_ssa_opt_ptr_store_dse(IRSSAOptCtx *ctx);
int tcc_ir_ssa_opt_ptr_silent_store(IRSSAOptCtx *ctx);
/* Run only the target-specific generators registered via
 * tcc_ir_ssa_opt_register_target. Iterates a few times for convergence. */
int tcc_ir_ssa_opt_run_target(IRSSAOptCtx *ctx);
void tcc_ir_opt_run_ssa_early_ctx(IRSSAOptCtx *ctx);
void tcc_ir_opt_run_ssa_early_interlevel_ctx(IRSSAOptCtx *ctx);
int ssa_opt_refresh_cfg(IRSSAOptCtx *ctx);

/* Run a generator table over all instructions */
int ssa_opt_run_gens(IRSSAOptCtx *ctx, const IRSSAOptGen *gens, int count);

/* ============================================================================
 * Use-Def Helpers
 * ============================================================================ */

/* The order of the blocks (block_layout.c) */
void ssa_opt_lay_out_blocks(struct TCCIRState *ir, IRCFG *cfg, const int *order);
int *ssa_opt_block_order_from_after(const IRSSAState *ssa, int nb);
void ssa_opt_lay_out_ssa(IRSSAOptCtx *ctx);
void ssa_opt_lay_out_ssa_raw(struct TCCIRState *ir, IRCFG **cfgp, IRSSAState *ssa);
int *ssa_opt_shuffle_blocks(struct TCCIRState *ir, int *key_n);
void ssa_opt_unshuffle_blocks_keep_ssa(struct TCCIRState *ir, IRCFG **cfgp, IRSSAState *ssa, int *key, int key_n);
void ssa_opt_strip_pad_nops(struct TCCIRState *ir, IRCFG *cfg, const IRSSAState *ssa);
int  ssa_opt_compact_nops_keep_ssa(struct TCCIRState *ir, IRCFG **cfgp, IRSSAState *ssa, int has_shuffle);

/* CFG editing in SSA form (cfg_edit.c) */
void ssa_edit_begin(IRSSAOptCtx *ctx);
int  ssa_edit_new_block(IRSSAOptCtx *ctx, int after);
#ifdef PREG_SPILLED
int  ssa_edit_append(IRSSAOptCtx *ctx, TccIrOp op, IROperand dest, IROperand src1, IROperand src2);
int  ssa_edit_append_slot3(IRSSAOptCtx *ctx, TccIrOp op, IROperand dest,
                           IROperand src1, IROperand src2, IROperand slot3);
int  ssa_edit_stage_hdr_phi_copy(IRSSAOptCtx *ctx, int open_ph, int actual_hdr,
                                 int32_t phi_vr, int32_t *out_copy_vr, int32_t *out_entry_vr);
int  ssa_edit_guard_preheader(IRSSAOptCtx *ctx, int open_ph, int actual_hdr,
                              int guard_src_blk,
                              TccIrOp cmp_op, IROperand s1, IROperand s2,
                              int cmp_orig, int cmp_line,
                              int exit_cond, int exit_blk, int jif_line);
#endif
int32_t ssa_edit_alloc_temp(IRSSAOptCtx *ctx, int32_t like_vreg);
int  ssa_edit_jump(IRSSAOptCtx *ctx, int to);
int  ssa_edit_jumpif(IRSSAOptCtx *ctx, int cond, int to);
void ssa_edit_set_block_after(IRSSAOptCtx *ctx, int blk, int after);
int  ssa_edit_block_range(const IRSSAOptCtx *ctx, int blk, int *out_start, int *out_end);
int  ssa_edit_copy_block(IRSSAOptCtx *ctx, int b, int after, int32_t *map, int map_n);
int  ssa_edit_copy_block_chain(IRSSAOptCtx *ctx, const int *blocks, int nblocks,
                               int after, int32_t *map, int map_n);
int  ssa_edit_copy_block_body(IRSSAOptCtx *ctx, int dst_blk,
                              const int *blocks, int nblocks,
                              int32_t *map, int map_n);
int  ssa_edit_copy_block_chain_into(IRSSAOptCtx *ctx, int dst_blk,
                                    const int *blocks, int nblocks,
                                    int32_t *map, int map_n);
void ssa_edit_add_phi_edge_copy(IRSSAOptCtx *ctx, int succ_blk, int new_pred,
                                int orig_pred, const int32_t *map, int map_n);
void ssa_edit_drop_phi_pred(IRSSAOptCtx *ctx, int blk, int pred);
void ssa_edit_clear_block(IRSSAOptCtx *ctx, int b);
int  ssa_edit_invert_branch(IRSSAOptCtx *ctx, int b);
int  ssa_edit_redirect(IRSSAOptCtx *ctx, int from, int old_to, int new_to);
int  ssa_edit_split_edge(IRSSAOptCtx *ctx, int from, int to);
int  ssa_edit_preheader(IRSSAOptCtx *ctx, int header);
int  ssa_edit_move_instr(IRSSAOptCtx *ctx, int i);
int  ssa_edit_open_preheader(IRSSAOptCtx *ctx, int header, int *out_header, int *remap_idxs, int nremap);
int  ssa_edit_open_before_term(IRSSAOptCtx *ctx, int blk, int *out_tail_blk,
                               int *out_back_pred, int back_target,
                               int *remap_idxs, int nremap);
int  ssa_edit_add_phi2(IRSSAOptCtx *ctx, int blk, int32_t dest_vr, int btype,
                       int is_unsigned, int pred0, int32_t vr0, int pred1, int32_t vr1);
int  ssa_edit_add_phi_operand(IRSSAOptCtx *ctx, int blk, int32_t dest_vr, int pred, int32_t vreg);
void ssa_edit_remove_phi(IRSSAOptCtx *ctx, int blk, int32_t dest_vr);
int  ssa_edit_reroll_run(IRSSAOptCtx *ctx, int blk, int run_first,
                         int iter0_end, int run_end, int count);
void ssa_edit_commit(IRSSAOptCtx *ctx);
void ssa_edit_repair(IRSSAOptCtx *ctx, const int32_t *defs, int n);
/* The same without the rebuild of the use-def chains at the end: for a run of
 * repairs whose `defs` have no vreg in common, followed by one
 * tcc_ir_ssa_opt_rebuild.  A repair touches only the uses of its own defs[0]. */
void ssa_edit_repair_no_rebuild(IRSSAOptCtx *ctx, const int32_t *defs, int n);
int  ssa_edit_check(IRSSAOptCtx *ctx);
void ssa_edit_abort(IRSSAOptCtx *ctx);
/* Gives jumps past the last instruction a block of their own to land in. */
void ssa_edit_materialize_epilogue_void(IRSSAOptCtx *ctx);

typedef struct SsaLoopInfo {
  int header;
  int latch;       /* >= 0 when unique back-edge latch, else -1 */
  int nlatches;
  int noutside;
  int single_outside;
  int real_insns;
  int is_leaf;
  int is_nested;
} SsaLoopInfo;

/* Natural loop of header `h`: 1 and member[]/out filled, 0 if `h` heads none.  `work` holds num_blocks ints. */
int ssa_opt_collect_loop(struct TCCIRState *ir, IRCFG *cfg, int h, uint8_t *member, int *work, SsaLoopInfo *out);
/* Every loop, in header order, is_nested set for one inside another of them
 * (one_entry: of those entered from one block only).  `member`, `work`: room
 * for num_blocks each; `loops`: the same. */
int ssa_opt_collect_loops(struct TCCIRState *ir, IRCFG *cfg, int one_entry, uint8_t *member, int *work,
                          SsaLoopInfo *loops);
int ssa_opt_cfg_has_loop(IRCFG *cfg);
int ssa_opt_is_def_quad(struct TCCIRState *ir, const IRQuadCompact *q);
int ssa_opt_prev_non_nop(const struct TCCIRState *ir, const IRBasicBlock *bb, int before);
int ssa_opt_last_non_nop(const struct TCCIRState *ir, const IRBasicBlock *bb);
int ssa_opt_block_reads_flags(const struct TCCIRState *ir, const IRBasicBlock *bb);
int ssa_opt_jump_target_block(IRSSAOptCtx *ctx, int jidx);
int ssa_opt_other_succ(const IRBasicBlock *bb, int taken_blk);

IRSSAVregInfo *ssa_opt_vinfo(IRSSAOptCtx *ctx, int32_t vreg);

#ifdef PREG_SPILLED /* IROperand is known */
/* The copy that is TEMP `vr`'s one definition, its operand in *src: PLAIN moves the bits,
 * EXTENDS is a narrow LOAD from a register, which extends as *src's type says. */
enum { SSA_COPY_NONE, SSA_COPY_PLAIN, SSA_COPY_EXTENDS };
int ssa_opt_copy_src(IRSSAOptCtx *ctx, int32_t vr, IROperand *src);
/* The constant `op` holds, through copies, masks and phis of equal constants; a 32-bit one
 * comes sign-extended.  With `member`, no definition may lie in those blocks. */
int ssa_opt_resolve_const(IRSSAOptCtx *ctx, IROperand op, const uint8_t *member, int64_t *out);
int ssa_opt_resolve_vreg_const(IRSSAOptCtx *ctx, int32_t vr, const uint8_t *member, int64_t *out);
int ssa_opt_resolve_vreg_const32(IRSSAOptCtx *ctx, int32_t vr, int32_t *out);
/* The constant every operand of `phi` holds, but those from `skip` blocks (a loop: the value on entry). */
int ssa_opt_resolve_phi_const(IRSSAOptCtx *ctx, const IRPhiNode *phi, const uint8_t *skip, int64_t *out);
/* Where the address TEMP `vr` holds comes from, through copies, LEA and constant offsets: *root is
 * a stack slot or a symbol as an address, a VAR/PARAM, or the TEMP no such instruction defines.
 * 0 when a value on the way has no single definition. */
int ssa_opt_addr_root(IRSSAOptCtx *ctx, int32_t vr, IROperand *root, int64_t *off);
/* The frame offset `off` bytes past such a root; 0 unless it is an unnamed slot, no parameter's. */
int ssa_opt_frame_root_offset(IROperand root, int64_t off, int *out);
#endif
/* Non-zero if `vr` holds one value across the function: a single-def (or
 * zero-def) TEMP, or a PARAM never directly written and never address-taken. */
int ssa_opt_vreg_is_stable(IRSSAOptCtx *ctx, int32_t vr);
void ssa_opt_vinfo_grow(IRSSAOptCtx *ctx, int new_cap);
void ssa_opt_add_use_instr(IRSSAVregInfo *vi, int instr_idx);
void ssa_opt_add_use_phi(IRSSAVregInfo *vi, int block, int slot);
/* Append use-list entries for every vreg `q` (at index i) reads — same rules
 * as the init-time scan (src1/src2, MLA accum, memory-write STORE dest). */
void ssa_opt_scan_instr_uses(IRSSAOptCtx *ctx, int i, IRQuadCompact *q);
void ssa_opt_remove_use_instr(IRSSAVregInfo *vi, int instr_idx);
void ssa_opt_nop_instr(IRSSAOptCtx *ctx, int idx);
int ssa_opt_can_replace_all_uses(IRSSAOptCtx *ctx, int32_t old_vr);
int ssa_opt_replace_all_uses(IRSSAOptCtx *ctx, int32_t old_vr, int32_t new_vr);
int ssa_opt_has_side_effects(int op);

/* ============================================================================
 * Target-Independent Passes
 * ============================================================================ */

int ssa_opt_dce(IRSSAOptCtx *ctx);
/* Unreachable-code sweep + dead-TEMP worklist only — no CFG rebuild, safe
 * to call every guard_collapse round. */
int ssa_opt_dce_light(IRSSAOptCtx *ctx);
/* ssa_opt_cprop() moved to source/opt/ssa/include/opt/ssa/cprop.h */
/* ssa_opt_fold() moved to source/opt/ssa/include/opt/ssa/fold.h */
int ssa_opt_phi_simplify(IRSSAOptCtx *ctx);
/* ssa_opt_strength() moved to source/opt/ssa/include/opt/ssa/strength.h */
/* ssa_opt_gvn() moved to source/opt/ssa/include/opt/ssa/gvn.h */
/* ssa_opt_reassoc() moved to source/opt/ssa/include/opt/ssa/reassoc.h */
int ssa_opt_narrow(IRSSAOptCtx *ctx);
/* Block reachability from current IR terminators (the static CFG is stale
 * after branch folds).  malloc'd array [num_blocks], caller frees. */
uint8_t *ssa_opt_compute_reachable_blocks(IRSSAOptCtx *ctx);
/* Drop phi operands coming from blocks a branch fold left unreachable.  Any
 * pass that folds a branch must call this before returning. */
int ssa_opt_prune_unreachable_phis(IRSSAOptCtx *ctx);
int ssa_opt_sccp(IRSSAOptCtx *ctx);
/* SCCP's 2-operand constant evaluator (div-trap-safe); 32-bit results are
 * sign-extended.  Returns 0 when the op is unhandled or must not fold. */
int ssa_opt_eval_binary(int op, int64_t v1, int64_t v2, int64_t *result, int is_64);
/* ssa_opt_load_cse() moved to source/opt/ssa/memory/load_cse.h */
/* ssa_opt_var_forward() moved to source/opt/ssa/include/opt/ssa/cprop.h */
/* ssa_opt_var_to_param_forward() moved to source/opt/ssa/include/opt/ssa/cprop.h */
/* ssa_opt_var_const_fold() moved to source/opt/ssa/include/opt/ssa/cprop.h */
/* ssa_opt_const_prop_tmp() moved to source/opt/ssa/include/opt/ssa/cprop.h */
int ssa_opt_dead_loop(IRSSAOptCtx *ctx);
/* ssa:switch_fold -- a SWITCH_TABLE whose selector is a compile-time constant
 * becomes an unconditional JUMP to the arm it selects. */
int ssa_opt_switch_fold(IRSSAOptCtx *ctx);

/* SSA loop rotation + `for` trampoline relayout (ssa:rotate).  Runs in SSA
 * form at the end of the last round of early SSA via cfg_edit.c.
 * Returns the number of loops rotated or relayouted (source/opt/ssa/loop/rotate.c). */
int ssa_opt_rotate(IRSSAOptCtx *ctx);

/* SSA loop-invariant code motion (ssa:licm, source/opt/ssa/loop/licm.c). */
int ssa_opt_licm(IRSSAOptCtx *ctx);

/* SSA induction-variable strength reduction (ssa:iv_strength_reduction,
 * source/opt/ssa/loop/iv_strength.c). */
int ssa_opt_iv_strength(IRSSAOptCtx *ctx);

/* Dominance-based loop entry-guard elimination (ssa:loop_guard_elim).
 * Folds pre-loop guards decided by a dominating branch edge or by the exact
 * exit value of a dominating counted loop (source/opt/ssa/loop/guard_elim.c). */
int ssa_opt_loop_guard_elim(IRSSAOptCtx *ctx);

/* First-iteration-exit peeling (ssa:first_iter_exit).  Eliminates top-tested
 * natural loops in SSA form whose header exit test is provably TRUE on first
 * entry along a single-path entry chain.  Returns the number of loops
 * eliminated (source/opt/ssa/loop/first_iter_exit.c). */
int ssa_opt_first_iter_exit(IRSSAOptCtx *ctx);

/* Loop constant simulation in SSA form (ssa:loop_const_sim).  Collapses
 * natural loops with a bounded trip count by executing the body on the host
 * and emitting residual final-value defs/stores.  Gated by opt_loop_unroll (-O2). */
int ssa_opt_loop_const_sim_ssa(struct IRSSAOptCtx *ctx);

/* One step of constant-trip loop unrolling in SSA form (ssa:early_unroll):
 * the innermost loops of a nest go first, the next round folds the copies. */
int ssa_opt_early_unroll_ssa(IRSSAOptCtx *ctx);
/* Partial unrolling of counted loops with a runtime trip count in SSA form
 * (ssa:loop_unroll_partial, source/opt/ssa/loop/loop_unroll_partial.c). */
int ssa_opt_loop_unroll_partial(IRSSAOptCtx *ctx);
/* Combine OR-chains of consecutive zero-extended byte loads into one halfword/word load. */
int ssa_opt_load_combine(IRSSAOptCtx *ctx);
/* A load folded into an arithmetic operand through `base + (i << s)` /
 * `base + #k` / `a + b` becomes a LOAD_INDEXED (opt/ssa/memory/deref_indexed.c). */
int ssa_opt_deref_indexed(IRSSAOptCtx *ctx);
/* Indexed accesses at `x + c` off one base share `base + (x << s)` and take c
 * as an immediate offset (opt/ssa/memory/addr_reassoc.c, ILP32). */
int ssa_opt_addr_reassoc(IRSSAOptCtx *ctx);

/* Decrement-to-zero (ssa:decrement_to_zero).  Rewrites count-up pure-counter
 * loops with a separate pre-test guard (produced by ssa:loop_rotate, left by
 * const_sim/unroll) into count-down-to-zero so the backend fuses the latch
 * SUB+CMP#0 into a flag-setting SUBS.  Dominance-verified outermost natural
 * loops; reuses the engine dtz_try_region (ir/opt_loop_utils.c).  Flat IR,
 * right after ssa_opt_loop_unroll.  Gated -O1+ (matches ssa:loop_rotate, the
 * shape provider).  See docs/plan_legacy_loop_decrement_to_zero_ssa.md. */
/* Decrement-to-zero (ssa:decrement_to_zero). */
int ssa_opt_decrement_to_zero_ssa(IRSSAOptCtx *ctx);

/* Decrement-to-carry (ssa:decrement_to_carry).  The `for (; n >= K; n -= K)`
 * family decrement_to_zero cannot take (its countdown bound is the step, not
 * zero): rewrites the loop so the guard pre-decrements and the latch CMP reads
 * the body's counter value, making every CMP a comparison of the pre-value
 * against K -- the same subtraction the flag-setting SUBS performs -- which
 * the codegen CMP skip then elides (`subs; bcs` latch, `subs; bcc` guard, one
 * instruction per latch less than `subs; cmp; bcs`).  The counter must be
 * read nowhere else and dead at every exit (the body sees it one K lower).
 * Dominance-verified outermost natural loops via dtc_try_region_cfg.
 * Runs right after SSA construction, gated -O1+; knob
 * TCC_DISABLE_PASS=ssa:decrement_to_carry. */
int ssa_opt_decrement_to_carry_cfg(struct TCCIRState *ir, struct IRCFG *cfg);

/* Identical-block loop re-rolling in SSA form (ssa:reroll, source/opt/ssa/loop/reroll.c). */
int ssa_opt_reroll(IRSSAOptCtx *ctx);

/* Drop phi operands flowing from dead_pred_block into phis at target_block_idx.
 * Used after folding/eliminating an edge so that phi resolution does not emit
 * copies for the dead path. */
void ssa_drop_phi_edge(IRSSAOptCtx *ctx, int dead_pred_block, int target_block_idx);

/* Resolve a TEMP vreg backward to find if it's Addr[StackLoc[N]].  Chases
 * single-def LEA → ASSIGN copy chains.  Returns the stack offset, or INT_MIN
 * if the chain doesn't resolve to a stack address.  Multi-def TEMPs bail. */
int ssa_opt_resolve_lea_stackloc(IRSSAOptCtx *ctx, int32_t vr);

/* Like ssa_opt_resolve_lea_stackloc, but also reports the *identity* of the
 * resolved address through *out_base_var:
 *   -1  -> a real direct stack slot (vreg_type == 0); the returned offset is
 *          authoritative and uniquely names the slot.
 *   >=0 -> the address is `&VAR` (a scalar local addressed via its VAR/PARAM
 *          spill encoding).  At SSA time such locals have no assigned slot, so
 *          the returned offset is a placeholder (typically 0) SHARED by every
 *          distinct VAR — callers MUST disambiguate by *out_base_var, not by
 *          the offset alone, or they alias unrelated locals (ptr fuzz seed 67:
 *          &u2 and &u3 both -> offset 0).
 * out_base_var may be NULL.  It is set to -1 on an INT_MIN (unresolved) return. */
int ssa_opt_resolve_lea_stackloc_ex(IRSSAOptCtx *ctx, int32_t vr, int32_t *out_base_var);

/* Resolve a vreg backward to its canonical (base_vr, offset) form.  Chases
 * single-def ASSIGN copies and `T = base ADD #imm` chains until it lands
 * on a VAR/PARAM root (or a TEMP whose definition isn't a recognized copy
 * pattern).  Returns 1 with *out_base / *out_off populated on success; 0
 * otherwise.  Used by load-CSE to recognize that two TEMP pointers
 * (T9 = V1, T19 = V1) name the same memory, so reads through them can
 * share a result. */
int ssa_opt_resolve_temp_to_base_off(IRSSAOptCtx *ctx, int32_t vr,
                                      int32_t *out_base, int32_t *out_off);

/* Resolve the effective stack offset that a STORE / STORE_INDEXED / LOAD /
 * LOAD_INDEXED targets, when its base address is a TEMP that resolves to
 * Addr[StackLoc[N]].  For STORE_INDEXED and LOAD_INDEXED, the immediate index
 * (with scale=0) is added to the resolved base.  Returns INT_MIN when the
 * dest is not TEMP-DEREF or the LEA chain does not resolve, or the index
 * is not a constant with scale 0. */
int ssa_opt_indirect_stack_offset(IRSSAOptCtx *ctx, const IRQuadCompact *q, int side);
/* Loads and stores through a TEMP holding a constant frame address become
 * direct StackLoc accesses (stack_resolve.c). */
int ssa_opt_stack_deref_fold(IRSSAOptCtx *ctx);

/* The constant frame offset TEMP VR holds, every hop a value's only definition
 * (phi included); 0 when it is not one.  *out_slot_vr is the slot's own
 * negative vreg. */
int ssa_opt_resolve_frame_addr(IRSSAOptCtx *ctx, int32_t vr, int *out_off, int32_t *out_slot_vr);

/* ssa:slot_const -- a read of a frame slot whose last write on every path is
 * one constant store takes the constant (memory/slot_const.c). */
int ssa_opt_slot_const(IRSSAOptCtx *ctx);
/* Reads of a struct copy redirected to its source; the copy goes once unread
 * (copy_fwd.c). */
int ssa_opt_copy_fwd(IRSSAOptCtx *ctx);
/* Variant that also reports the resolved address identity via *out_base_var
 * (see ssa_opt_resolve_lea_stackloc_ex for the -1 / >=0 contract). */
int ssa_opt_indirect_stack_offset_ex(IRSSAOptCtx *ctx, const IRQuadCompact *q, int side,
                                     int32_t *out_base_var);
#define SSA_OPT_INDIRECT_DEST 0  /* STORE / STORE_INDEXED dest base */
#define SSA_OPT_INDIRECT_SRC1 1  /* LOAD / LOAD_INDEXED source base */

/* ============================================================================
 * Target-Specific Generator Registration
 *
 * Backends call tcc_ir_ssa_opt_register_target() once at startup to provide
 * their generator table. The driver runs them as the last pass.
 * ============================================================================ */

void tcc_ir_ssa_opt_register_target(const IRSSAOptGen *gens, int count);

/* Run MemorySSA (if enabled) + SSA optimization engine + post-SSA cleanups. */
void tcc_ir_opt_run_ssa_pipeline(struct TCCIRState *ir, struct IRCFG *cfg,
                                 struct IRSSAState *ssa);

/* Inter-level early SSA tier run after each early_unroll level (adds stack_deref_fold + copy_fwd). */
void tcc_ir_opt_run_ssa_early_interlevel(struct TCCIRState *ir, struct IRCFG *cfg,
                                         struct IRSSAState *ssa);

