# a64-props-opt: `source/opt` asks for properties, not for a target

**Status:** open · **Fix complexity:** M · **Depends on:** a64-props-gate · **Board:** no
**Plan:** [step 0](../plans/arm64/00_target_properties.md)
**Hidden tests:** 0 files

## Goal

Unroll limits, the size of an inlined `memcpy` and some LICM switches are chosen by `#ifdef`.

## Steps

1. A struct `TargetTuning` that the backend fills.
2. The backend lists its own loop passes: x86_64 the sum idiom and the vectorizer, ARM none.

## Done when

- No file under `source/opt` contains `TCC_TARGET_X86_64`.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The identity check.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
