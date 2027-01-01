# x86-register-moves: fewer register copies in x86_64 code

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/x86_64_target.md)
**Hidden tests:** 0 files

## Goal

About 14% of the instructions are `mov reg, reg` (measured 2026-11-26). Each comes from the two-address form, a fixed register or the
order of allocation.

## Steps

1. Count them by cause over `tests/benchmarks`: two-address, `cl` and `rdx:rax`, arguments, phis.
2. Use `lea` and the commuted form where they avoid a copy; give shift counts and divisions a hint for their register.

## Done when

- Under 10% over the benchmarks; no benchmark is slower by more than 3% in runs back to back.
- `make test-x86_64` is at its baseline or better; the ARM corpus is identical.

## Visible tests

- The gate.

## Hidden tests

- None.

## Not in this task

- Memory operands.
