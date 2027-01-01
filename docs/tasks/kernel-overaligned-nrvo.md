# kernel-overaligned-nrvo: a returned local aligned to 16 is built in the caller's buffer

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the report](../plans/perf/perf-overaligned-local-loses-nrvo.md)
**Hidden tests:** 0 files

## Goal

`A16 f(int x) { A16 t; ...; return t; }` has a frame of 3,668 bytes and a copy loop; the same with `_Alignas(8)` has neither. zig's
`Blake3` is such a type, and the device zig has a stack of 192 KB.

## Steps

1. Write the guard first: returned objects aligned to 16 and 32, with their address checked in the callee and the caller, and a case where
   the object must not be merged (its address escapes, or the buffer is read before the return).
2. Either keep the object an ordinary slot with its alignment recorded and align it when the frame is laid out, or teach `sret_nrvo` the
   form `(&buffer + align - 1) & -align`. Start with the first: it helps every other pass too.
3. Check that every caller passes a buffer aligned as the type asks.

## Done when

- `f16` of the report has no frame of its own (today 3,668 bytes).
- The addresses in the guard are aligned at all levels.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- Objects aligned to 16 that are not returned.
