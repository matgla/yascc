# a64-props-gate: identity of the x86_64 code can be checked, and the target properties exist

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [step 0](../plans/arm64/00_target_properties.md)
**Hidden tests:** 0 files

## Goal

53 files outside the backend ask `TCC_TARGET_X86_64` where they mean "64-bit pointers" or "one register for INT64". Before they change, a
check has to see any difference for both targets.

## Steps

1. `scripts/corpus_identity.py`: an option for the compiler and target, with a reference for x86_64.
2. Define the properties of the plan in the headers of the two targets; an error when a target says neither LP64 nor ILP32.
3. A script that counts the files left, and fails when the number grows; `make test` runs it.

## Done when

- Changing one instruction of the x86_64 backend on purpose makes the check fail.
- The count starts at 53.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The check.

## Hidden tests

- None.

## Not in this task

- Replacing the questions.
