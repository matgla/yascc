# macos-headers: the headers of the macOS SDK compile

**Status:** open · **Fix complexity:** M · **Depends on:** macos-objects · **Board:** no
**Plan:** [step 10](../plans/arm64/10_macos.md)
**Hidden tests:** 0 files

## Goal

They use clang's extensions.

## Steps

1. `__has_feature` and its relatives, answering what is true here.
2. Nullability, `availability`, renamed symbols; `__BLOCKS__` stays undefined.
3. `scripts/header_sweep.py` over the SDK.

## Done when

- Every header in `usr/include` and `sys/` passes `-fsyntax-only`, or is in a list with the reason.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gates of the two hosts.

## Hidden tests

- None.

## Not in this task

- Objective-C and frameworks.
