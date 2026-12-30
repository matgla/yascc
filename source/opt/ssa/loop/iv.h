/*
 *  TCC IR - SSA induction variable and derived-address analysis
 *
 *  Copyright (c) 2026 Mateusz Stadnik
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

#ifndef TCC_OPT_SSA_LOOP_IV_H
#define TCC_OPT_SSA_LOOP_IV_H

#include "ir.h"
#include "ssa_opt.h"

#define SSA_IV_MAX      16
#define SSA_DIV_MAX     32

typedef struct SsaLoop {
  int header;
  int latch;
  int preheader;       /* single outside predecessor of header, or -1 */
  int depth;
  int has_early_exit;  /* 1 when a block other than the main exit test leaves the loop */
  int writes_mem;      /* 1 when any in-loop op may write memory / call / inline-asm */
  int has_call;        /* 1 when any in-loop op is a call or inline-asm */
  uint8_t *in_loop;    /* [0..cfg->num_blocks-1] membership bitmap */
} SsaLoop;

typedef struct SsaIV {
  int32_t phi_vr;      /* header PHI destination TEMP vreg */
  int32_t latch_vr;    /* incoming vreg on back-edge `latch -> header` */
  int32_t step_vr;     /* vreg defined by the ADD/SUB step instruction */
  int step_instr;      /* instruction index of the ADD/SUB step */
  int trunc_instr;     /* instruction index of narrow AND/SAR/ZEXT/SEXT step wrapper, or -1 */
  IROperand init_op;   /* entry operand (constant or dominating vreg) */
  int has_const_init;  /* 1 when init_op resolves to a compile-time constant */
  int64_t init_val;    /* constant start value (masked/extended to `width`) */
  int64_t step;        /* signed constant step per iteration (non-zero) */
  uint8_t width;       /* counter bit-width: 8, 16, 32, or 64 */
  uint8_t is_unsigned; /* 1 if unsigned counter, 0 if signed */
} SsaIV;

typedef struct SsaDerivedIV {
  int iv_idx;          /* index into `ivs[]` */
  IROperand base_op;   /* loop-invariant base operand */
  int32_t base_vr;     /* vreg of base_op, or -1 */
  int stride;          /* signed byte step per trip (`iv.step * elem_size`) */
  int elem_size;       /* positive scale factor (`> 0`) */
  int offset;          /* constant byte displacement from `base + iv * elem_size` */
  int origin;          /* group pointer origin displacement (default 0) */
  int use_idx;         /* ADD, MLA, LOAD_INDEXED, or STORE_INDEXED instruction */
  int shl_idx;         /* single-use SHL/MUL instruction to retire, or -1 */
  int off_idx;         /* single-use `iv +/- k` instruction to retire, or -1 */
  int use_after_def;   /* 1 when derived from `iv.step_vr` rather than `iv.phi_vr` */
  int share_with;      /* -1 for primary, or `< di` primary index in an affine group */
} SsaDerivedIV;

int ssa_iv_collect_loops(IRSSAOptCtx *ctx, SsaLoop **out_loops);
void ssa_iv_free_loops(SsaLoop *loops, int nloops);

int ssa_iv_find_counters(IRSSAOptCtx *ctx, const SsaLoop *lp, SsaIV *ivs, int max_ivs);

int ssa_iv_same_base(IRSSAOptCtx *ctx, IROperand a, IROperand b);
int ssa_iv_base_invariant(IRSSAOptCtx *ctx, const SsaLoop *lp, IROperand base);
int ssa_iv_limit_invariant(IRSSAOptCtx *ctx, const SsaLoop *lp, IROperand lim);

int ssa_iv_find_exit_cmp(IRSSAOptCtx *ctx, const SsaLoop *lp, const SsaIV *iv,
                         int *out_cmp_idx, int *out_jif_idx, IROperand *out_limit,
                         int *out_exit_cond, int *out_tests_step);

int ssa_iv_counter_eliminable(IRSSAOptCtx *ctx, const SsaLoop *lp, const SsaIV *iv,
                              const int *allow_instrs, int nallow);

int ssa_iv_find_derived(IRSSAOptCtx *ctx, const SsaLoop *lp,
                        const SsaIV *ivs, int num_ivs,
                        SsaDerivedIV *divs, int max_divs);

#endif /* TCC_OPT_SSA_LOOP_IV_H */
