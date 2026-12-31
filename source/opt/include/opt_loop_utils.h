/*
 *  TCC IR - Loop optimization utilities (pre-SSA)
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

#include "ir.h"
#include "licm.h"

#define MAX_IV 8
#define MAX_DIV 16
#define UNROLL_MAX_TRIP_COUNT 16
#define UNROLL_MAX_BODY_INSNS 32
#define UNROLL_MAX_TOTAL_INSNS 128
#define UNROLL_MAX_RESIDUAL_INSNS 48
#define UNROLL_MAX_TOTAL_MEM_INSNS 96
#define UNROLL_MAX_RAW_MEM_INSNS 256

/* Instruction insertion */
int insert_instr_at(struct TCCIRState *ir, int pos, TccIrOp op,
                    IROperand dest, IROperand src1, IROperand src2);

/* Loop exit analysis */
/* The `CMP iv, #limit; JUMPIF` at G is the rotated loop's own zero-trip test:
 * same limit, the exit condition, the exit target. */
int loop_is_zero_trip_guard(struct TCCIRState *ir, int g, int32_t iv_vr, int limit, int cond, int exit_target);

int find_loop_exit_condition(struct TCCIRState *ir, struct IRLoop *loop,
                             int iv_vreg, int *out_cmp_idx, int *out_jmpif_idx,
                             int *out_limit, int *out_cond, int *out_exit_target);

int find_loop_exit_condition_op(struct TCCIRState *ir, struct IRLoop *loop,
                                int iv_vreg, int *out_cmp_idx, int *out_jmpif_idx,
                                IROperand *out_limit_op, int *out_cond,
                                int *out_exit_target);

int compute_trip_count(int init_val, int limit, int step, int cond_token);

int collect_body_instructions(struct TCCIRState *ir, struct IRLoop *loop,
                              int iv_vreg, int cmp_idx, int jmpif_idx,
                              int iv_def_idx, int *body_indices, int max_body, int *out_has_memory);

/* NOP-slot writers */
void tcc_ir_copy_orig_annotations(struct TCCIRState *ir, int from, int to);
void write_instr_at_nop(struct TCCIRState *ir, int pos, TccIrOp op,
                        IROperand dest, IROperand src1, IROperand src2);

/* Rewrites a guard-protected `for (; n >= K; n -= K)` loop in [start,end] to
 * the guard-predecremented form whose latch CMP reads the body's counter value
 * (dtc = decrement-to-carry); 1 if rewritten.  Needs the CFG for the
 * single-entry check and the loop membership map. */
int dtc_try_region(struct TCCIRState *ir, struct IRCFG *cfg, const uint8_t *member,
                   int start, int end, int header_idx);
int dtc_try_region_cfg(struct TCCIRState *ir, struct IRCFG *cfg,
                       const uint8_t *member, int start, int end, int header_idx,
                       int update_cfg);

/* Misc helpers */
int signed_to_unsigned_cond(int cond_token);
