# x86-yasc-slices: a yasc slice holds a whole pointer on x86_64

**Status:** open · **Fix complexity:** L · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/x86_64_target.md)
**Hidden tests:** 0 files

## Goal

A slice is one 64-bit value: the pointer in the low 32 bits, the length in the high 32. That is right for ARM. On x86_64 the pointer loses
its upper half, the compiler only warns (`cast between pointer and integer of different size`), and the program crashes at the first access.
It works only with `-no-pie`, where addresses are small.

## Steps

1. Until it works, make a slice an error on a target with 64-bit pointers.
2. Decide the representation: pointer and length as a 16-byte pair, passed in two registers as SysV passes such a struct, is the obvious one.
   `source/frontend/gen/expr/yasc_slices.c` takes a `VT_LLONG` for a slice: when it asks whether a type is one, and when it builds and splits one.
3. Change it there without a check of the target at run time in the ARM build. The arm64 plan needs the same.

## Done when

- `static int at([]const int s, unsigned i) { return s[i]; }` called with a static array works in a PIE, at all levels.
- An index past the end traps, also a 64-bit one whose low half is in range.
- The lines that name this task are gone from `tests/ir_tests/x86_64_known_failures.txt`, and `make test-x86_64-update` has
  recorded the passes.
- `make test-x86_64` is at its baseline or better; the ARM corpus is identical.

## Visible tests

- `bug_yasc_const_enum_slice_reports`, `bug_yasc_sentinel_rhs`; they fail today. The first one needs an `fflush` before its trap, as the
  output of a killed process is lost.

## Hidden tests

- None.

## Not in this task

- The layout on ARM.
