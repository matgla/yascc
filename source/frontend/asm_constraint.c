/*
 *  Copyright (c) 2001-2004 Fabrice Bellard
 *  Copyright (c) 2025-2026 Mateusz Stadnik (modified for YasCC)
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

/* asm_constraint.c -- the part of inline asm constraints every target shares.
 * The letters themselves and the registers are the target's
 * (asm_constraint_letter_priority, asm_compute_constraints). */

#include "tcc.h"
#include "ir.h"

#ifdef CONFIG_TCC_ASM

/* Priority of the constraint's first alternative, which ends at a ',': the
 * operands with the lowest are given their registers first. */
ST_FUNC int asm_constraint_priority(const char *str)
{
  int priority = 0;
  for (; *str && *str != ','; str++)
  {
    /* gcc's register-preference hints: '*' ignores the next letter for the
     * cost, '#' the rest of the alternative */
    if (*str == '#')
      break;
    if (*str == '*')
    {
      if (str[1] && str[1] != ',')
        str++;
      continue;
    }
    int pr = asm_constraint_letter_priority(*str);
    if (pr < 0)
      tcc_error("unknown constraint '%c'", *str);
    if (pr > priority)
      priority = pr;
  }
  return priority;
}

/* What asm_compute_constraints would say that needs no register: said at
   the asm statement (the parse drops it and goes on, as gcc), not when its
   function is generated. */
ST_FUNC void asm_check_constraints(ASMOperand *operands, int nb_operands, int nb_outputs)
{
  uint32_t referenced[MAX_ASM_OPERANDS] = {0};
  for (int i = 0; i < nb_operands; i++)
  {
    const char *p = operands[i].constraint;
    for (; *p; p++)
      if ((*p == '+' || *p == '&') && i >= nb_outputs)
        tcc_error("'%c' modifier can only be applied to outputs", *p);
    p = asm_skip_constraint_modifiers(operands[i].constraint);
    for (int alt = 0; *p; alt++)
    {
      const char *end = strchr(p, ',');
      const char *ap = asm_skip_constraint_modifiers(p);
      if (isnum(*ap) || *ap == '[')
      {
        int k = find_constraint(operands, nb_operands, ap, NULL);
        if ((unsigned)k >= (unsigned)i || i < nb_outputs)
          tcc_error("invalid reference in constraint %d ('%.*s')", i, end ? (int)(end - ap) : (int)strlen(ap), ap);
        if (alt < 32)
        {
          if (referenced[k] & (1u << alt))
            tcc_error("cannot reference twice the same operand");
          referenced[k] |= 1u << alt;
        }
      }
      else if (!operands[i].regvar)
        asm_constraint_priority(ap);
      if (!end)
        break;
      p = end + 1;
    }
  }
}

/* The IR operand that loads or stores an asm operand's value.
 *
 * op->vt went through tcc_ir_fill_registers, so it is already resolved: a
 * spilled variable's c.i is its final frame home.  But it keeps its vreg, and
 * machine_op_from_ir, handed a STACKOFF with a vreg, resolves it again -- it
 * reads the offset as the front end's (original_offset plus a sub-component
 * delta) and adds `offset - original_offset` to the allocation.  Applied to an
 * already-final offset that moves the access by the spill slot's distance
 * from the variable's original one: Zig's HardFault handler stored
 * `mrs %[out], psp` to [sp, #-488] and built the exit frame from a stale PSP.
 * Restating the offset as the original one leaves the allocation exactly as
 * fill_registers found it. */
ST_FUNC IROperand asm_operand_irop(const SValue *sv)
{
  TCCIRState *ir = tcc_state->ir;
  IROperand src = svalue_to_iroperand(ir, sv);
  const int vr = irop_get_vreg(src);
  if (irop_get_tag(src) == IROP_TAG_STACKOFF && src.btype != IROP_BTYPE_STRUCT && vr >= 0)
  {
    IRLiveInterval *interval = tcc_ir_try_get_live_interval(ir, vr);
    if (interval)
      src.u.imm32 = interval->original_offset;
  }
  return src;
}
#endif /* CONFIG_TCC_ASM */
