# ir-vrp-instance-facts: a range fact names the block it was made in

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/formal_checks.md)
**Hidden tests:** 0 files

## Goal

A fact about an SSA name in a loop holds for one turn. Two bugs came from using it for a value of an earlier turn. The queries of `vrp.c`
do not ask which turn is meant.

## Steps

1. `sv_operand_range`, `sv_same_value`, `sv_nonzero` and `sv_rel_holds` take the block at which the value was made, and answer "unknown"
   if the caller cannot say.
2. Go through the callers with the table in the plan (2.3); `any_trip` becomes a case of it.

## Done when

- None of the four can be called without the block.
- The corpus is identical, or each difference is explained.

## Visible tests

- `tests/formal/vrp_rules.py` with a rule for each row of the table in the plan.

## Hidden tests

- None.

## Not in this task

- New facts.
