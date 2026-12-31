/*
 *  TCC IR - Stack-slot aliasing helpers (pre-SSA optimization)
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

#include <stdint.h>

struct TCCIRState;
struct IROperand;

int ir_opt_store_btype_size_bytes(int btype);
/* The same for a slot whose overlap matters: a type of unknown size counts as 8 bytes, never 0. */
int ir_opt_slot_btype_bytes(int btype);

/* dest, src1, src2 and the fourth pool operand of an instruction, those it has; returns how many. */
int ir_opt_quad_operands(const struct TCCIRState *ir, int idx, IROperand *out);

/* Does a PHI read `vr`?  NULL outside SSA. */
typedef int (*IRPhiReadsFn)(void *opaque, int32_t vr);

/* Verdicts of one loop, by slot; start with writes_frame = -1 and n = 0. */
typedef struct IRSlotInvariance
{
  int writes_frame;
  int n;
  int32_t key_off[8];
  signed char key_bt[8];
  signed char verdict[8];
} IRSlotInvariance;

/* 1 if nothing in the loop can write the frame slot `slot` names. */
int ir_opt_slot_read_is_invariant(struct TCCIRState *ir, const struct IRCFG *cfg, const uint8_t *in_loop, IROperand slot,
                                  IRSlotInvariance *ctx, IRPhiReadsFn phi_reads, void *opaque);

int ir_opt_stack_slot_range_for_offset(const struct TCCIRState *ir,
                                       int64_t frame_offset,
                                       int64_t *base_out, int64_t *end_out);

int stackoff_same_slot(IROperand a, IROperand b);

int operand_references_slot(IROperand op, IROperand slot);

int is_stack_address_operand(IROperand op);

int find_deref_use_operand(struct TCCIRState *ir, int consumer_idx,
                           int32_t vreg, int *which_out);

struct Sym;

/* Where the address a TEMP holds points, walked back through its def chain:
 * `T <- Addr[StackLoc[off]]` or `T <- &sym + addend` (LEA or ASSIGN), through
 * `T2 <- T1 ADD #imm` (SUB too with IR_AW_SUB) and plain TEMP copies. */
typedef struct IRAddrKey
{
  const struct Sym *sym; /* the global object, or NULL for the frame */
  int64_t off;           /* byte offset within it */
  int def_idx;           /* the LEA/ASSIGN that materialised the base */
} IRAddrKey;

enum
{
  IR_AW_SUB = 1 << 0,        /* walk through SUB #imm as well as ADD #imm */
  IR_AW_SYMREF = 1 << 1,     /* accept a `&sym [+ addend]` base */
  IR_AW_ANY_VREG = 1 << 2,   /* step through any non-lvalue operand with a vreg, not only a TAG_VREG one */
  IR_AW_LATEST_DEF = 1 << 3, /* the reaching def is the latest before the use (tcc_ir_find_defining_instruction),
                                the walk moving its "before" to each def it passes */
  IR_AW_SINGLE_DEF = 1 << 5, /* tcc_ir_vreg_has_single_def vouches for each step: no def_at / def_count */
  IR_AW_TEMP_SLOT = 1 << 4,  /* a StackLoc carrying a frontend temporary's negative vreg (`&?NNN`, an
                                anonymous aggregate) is a frame slot too; without it only a vreg-less one is */
};

/* The def model of the pass doing the walk.  Every step must be a TEMP with
 * exactly one value def: def_at names it (-1 none, below -1 several); with
 * IR_AW_LATEST_DEF def_count (saturating at 2) vouches for it and the def is
 * searched before the use. */
typedef struct IRAddrWalk
{
  int max_hops;             /* TEMPs stepped through at most */
  unsigned flags;           /* IR_AW_* */
  const int *def_at;        /* per TEMP position */
  const uint8_t *def_count; /* per TEMP position */
  int n_temps;              /* positions def_at / def_count cover */
} IRAddrWalk;

/* 1 and *out filled when the walk reached a base; 0 when a step was not a
 * single-def TEMP, not an ADD/SUB-imm/LEA/ASSIGN, or ran past max_hops. */
int ir_opt_addr_walk(struct TCCIRState *ir, int32_t vr, int before_idx, const IRAddrWalk *w, IRAddrKey *out);

