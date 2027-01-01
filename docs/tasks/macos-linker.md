# macos-linker: our linker makes signed macOS executables

**Status:** open · **Fix complexity:** L · **Depends on:** macos-headers · **Board:** no
**Plan:** [step 10](../plans/arm64/10_macos.md)
**Hidden tests:** 0 files

## Goal

The kernel kills an executable without a signature.

## Steps

1. Segments, `LC_MAIN`, the dynamic loader, libSystem from its `.tbd` file.
2. Binding and stubs.
3. Signing by `codesign` first, then our own ad-hoc signature.
4. `-run` with `MAP_JIT`.

## Done when

- The macOS gate links with `aarch64-yasc`.
- `codesign -v -v` accepts the files.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gates of the two hosts.

## Hidden tests

- None.

## Not in this task

- Notarization.
