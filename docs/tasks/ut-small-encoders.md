# ut-small-encoders: the small encoder files are covered

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

Covered today: `thop_mov.c` 69%, `thop_dsp.c` 30%, `thop_vfp.c` 76%, `arm-thumb-callsite.c` 70%, `arm_aapcs.c` 78%.

## Steps

1. Cards B1 and B2, then the DSP and VFP encoders with the same table of cases as `test_thop_shift_reg.c`.
2. `arm_aapcs.c`: structs, 64-bit pairs and floats in each position of a call.

## Done when

- Each of the five is at 95% or more in `make -C tests/unit/arm/armv8m coverage`.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
