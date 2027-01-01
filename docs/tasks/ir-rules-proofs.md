# ir-rules-proofs: the rules for bits, folding, strength and narrowing are proved at full width

**Status:** open · **Fix complexity:** L · **Depends on:** ir-rules-harness · **Board:** no
**Plan:** [the plan](../plans/formal_checks.md)
**Hidden tests:** 0 files

## Goal

Z3 proofs exist for the range rules only (`vrp_rules.py`).

## Steps

1. Write the rules of `fold.c`, `strength.c`, `narrow.c`, `sccp.c` and `bitop_const_fold.c` as `precondition => conclusion` over 32 and 64
   bits.
2. A control per precondition, as in `vrp_rules.py`.
3. A rule that is refuted gets a bug report with a C program.

## Done when

- Every rule is proved, or reported as a bug.

## Visible tests

- The proofs run in `test_ir_checks.py`.

## Hidden tests

- None.

## Not in this task

- Passes that need the CFG.
