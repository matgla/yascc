# a64-selfhost-linux: the compiler builds itself on the Pi

**Status:** open · **Fix complexity:** M · **Depends on:** a64-runtime, a64-quad-compiler, a64-inline-asm, int128-aarch64 · **Board:** no
**Plan:** [step 11](../plans/arm64/11_selfhost.md)
**Hidden tests:** 0 files

## Goal

Stage 2 and stage 3 have to be the same bytes.

## Steps

1. `configure` on an aarch64 host.
2. Stage 2 at `-O0` and `-O2`, stage 3, compare. A difference is a miscompile: find it by exchanging objects.
3. The gate with stage 2.
4. Build the YasOS cross compiler with it.

## Done when

- Stage 2 and 3 are identical at both levels.
- The cross compiler built this way gives the same ARM corpus.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gates of the two hosts.

## Hidden tests

- None.

## Not in this task

- macOS.
