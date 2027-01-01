# x86-gate-failures: the accepted failures of the x86_64 gate have a reason

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/x86_64_target.md)
**Hidden tests:** 0 files

## Goal

The gate says "ok, 200 failing (accepted)", and 22 tests pass that its baseline does not have. On 2026-11-26 every test passed, so the 200
came later, with tests written for ARM or with real bugs.

## Steps

1. Keep the 22 with `scripts/x86_64_gate.py --update`.
2. Sort the 200: a test that names ARM instructions or addresses goes to `x86_64_exclusions.txt` with its reason or gets an x86 twin; a
   wrong result gets a bug report.
3. Let the gate print each accepted failure that has no reason.

## Done when

- No failure is accepted without a line that says why.
- `make test-x86_64` is at its baseline or better; the ARM corpus is identical.

## Visible tests

- The gate.

## Hidden tests

- None.

## Not in this task

- Fixing the bugs.
