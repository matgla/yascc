# macos-objects: `aarch64-yasc` writes Mach-O objects that clang links

**Status:** open · **Fix complexity:** L · **Depends on:** a64-abi-varargs, a64-debug-info · **Board:** no
**Plan:** [step 10](../plans/arm64/10_macos.md)
**Hidden tests:** 0 files

## Goal

Apple's variant of the ABI and its object format.

## Steps

1. Predefines, signed `char`, `long double` as `double`, the `_` in front of names.
2. Variable arguments on the stack, packed stack arguments, small integers extended by the caller.
3. `tccmacho.c` from before `d1dae41877`: first objects and relocations.
4. The gate over ssh.

## Done when

- `hello` linked by clang runs.
- `test_aarch64_abi.py --apple` passes in both directions against clang.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gates of the two hosts.

## Hidden tests

- None.

## Not in this task

- Linking.
