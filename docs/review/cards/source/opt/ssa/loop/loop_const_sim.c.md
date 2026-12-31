# source/opt/ssa/loop/loop_const_sim.c

## `lcs_operand_is_memory`

- hash: 1f2de1fb3a
- status: draft
- report: none
- by: Sonnet 5.5 (Claude Code), verified by claude-opus-5-5, 2026-12-09
- kind: fact

**Says.**  Returns 1 if the operand is real memory or an address-of (anything but a VAR-vreg local lval or a non-local non-lval).

**Needs.**  1. sym/llocal operands: any lval or local form counts as memory.
2. a non-VAR vreg lval (pointer deref, TEMP) counts as memory.
3. only `VAR && local && lval` is treated as a register scalar.
4. local non-lval (address-of) counts as memory.

**Checked by.**  1. line 28-29.
2. line 32-33 (is_var false -> returns 1).
3. line 33.
4. line 34.

**Tried.**  Nothing needed (no NOTHING). a1.c/a2.c/a3.c (global, address-taken local, local array, struct, volatile local, volatile global in loops) all `same`: regions with memory are rejected.

**Open.**  A VAR vreg whose address was taken elsewhere is not checked here; the address-of operand itself (line 34) keeps it out only if it lies in the span; a store through a pointer made outside the span is a deref lval (line 33) so caught.

## `lcs_operand_is_volatile`

- hash: fd2b603e70
- status: draft
- report: none
- by: Sonnet 5.5 (Claude Code), verified by claude-opus-5-5, 2026-12-09
- kind: fact

**Says.**  Trivial: wrapper, true when the operand names a volatile variable.

**Needs.**  none beyond the types

**Checked by.**  line 42

**Tried.**  n/a

**Open.**  nothing
