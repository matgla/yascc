/*
 *  TCC IR - Live Interval Access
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

/* Non-fatal sibling of tcc_ir_vreg_live_interval(): returns NULL instead of
 * aborting the process when vreg is negative, carries an unknown type, or
 * addresses a position past the allocated interval array.  Use this from
 * callers that must tolerate an unmapped vreg (e.g. tcc_ir_stack_reg_get). */
IRLiveInterval *tcc_ir_try_get_live_interval(TCCIRState *ir, int vreg)
{
  if (!ir || vreg < 0)
    return NULL;
  int decoded_vreg_position = TCCIR_DECODE_VREG_POSITION(vreg);
  switch (TCCIR_DECODE_VREG_TYPE(vreg))
  {
  case TCCIR_VREG_TYPE_VAR:
    if (decoded_vreg_position >= ir->variables_live_intervals_size)
      return NULL;
    return &ir->variables_live_intervals[decoded_vreg_position];
  case TCCIR_VREG_TYPE_TEMP:
    if (decoded_vreg_position >= ir->temporary_variables_live_intervals_size)
      return NULL;
    return tcc_ir_temp_interval(ir, decoded_vreg_position);
  case TCCIR_VREG_TYPE_PARAM:
    if (decoded_vreg_position >= ir->parameters_live_intervals_size)
      return NULL;
    return &ir->parameters_live_intervals[decoded_vreg_position];
  default:
    return NULL;
  }
}
