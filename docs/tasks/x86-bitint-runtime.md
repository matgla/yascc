# x86-bitint-runtime: `_BitInt` wider than 64 bits links on x86_64

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/x86_64_target.md)
**Hidden tests:** 0 files

## Goal

A program with a `_BitInt(N)`, N > 64, compiles and does not link: `undefined symbol '__tcc_bitint_binary'` and others. The helpers are in
`lib/bitint.c`, which only the ARM runtime contains.

## Steps

1. Add `bitint.o` to `OBJ-x86_64` in `lib/Makefile`. Tried on 2027-01-01: the file compiles with `x86_64-yasc`, and with it on the command line
   the three tests below print what they should at `-O0` and `-O2`.
2. Compare how a wide `_BitInt` is passed and returned with gcc, as its x86_64 ABI is not ARM's. What differs gets its own task.

## Done when

- The three tests pass at all levels.
- The lines that name this task are gone from `tests/ir_tests/x86_64_known_failures.txt`, and `make test-x86_64-update` has
  recorded the passes.
- `make test-x86_64` is at its baseline or better; the ARM corpus is identical.

## Visible tests

- `1130_bitint_wide_signed_widening`, `bug_bitint_wide`, `bug_bitint_wide_vararg`; they fail today.

## Hidden tests

- None.

## Not in this task

- `__int128`, which has [its own tasks](int128-type.md).
