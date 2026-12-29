# A local aligned past a frame slot is not built in the caller's buffer

**Status:** open · **Severity:** performance (stack) · **Found:** 2026-12-28 (frames of the device zig) · **Reported by:** claude-opus-5-6

## Summary

An automatic object aligned to 16 or more lives in a buffer `align - 1` bytes longer, named as
`*(T *)((&buffer + align - 1) & -align)` (`overaligned_lvalue`, since feced3789e). A function that returns such a
local copies it out: `sret_nrvo` only knows a local that is a frame slot itself. Every such function has the whole
object in its frame, and so has every caller it is inlined into.

In zig.c (thumb, `-O2`) `Blake3` is aligned to 16 and 1.9 KB: `Blake3_init_internal` went from a 44-byte frame to
3888, and the recursive `AstGen` functions grew by about 2 KB each (`containerDecl` 4656 to 6912). The device zig has
a stack of 192 KB.

## Reproducer

```c
typedef struct { _Alignas(16) int a[8]; int n; int big[900]; } A16;
typedef struct { _Alignas(8) int a[8]; int n; int big[900]; } A8;
A16 f16(int x) { A16 t; t.a[0] = x; t.n = 0; return t; } /* 3.6 KB of frame */
A8 f8(int x) { A8 t; t.a[0] = x; t.n = 0; return t; }    /* none */
```

`armv8m-yasc -ccompat -O2 -c`.

## Likely fix

Keep the object an ordinary frame slot with its alignment recorded, through the optimizer, and make the address
aligned only when the frame is laid out; or let `sret_nrvo` take `(&buffer + align - 1) & -align` for the object when
the whole buffer has no other use. The caller's buffer has to be aligned as the type asks, which
`overaligned_local_declare` already gives it.
