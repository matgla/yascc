# A loop with a call, or an inlined search loop, keeps the test at the top and a `b` at the end

**Status:** open · **Severity:** performance (no wrong code) · **Found:** 2026-12-02, tcc `6d2b0bb6f5` against gcc 15.2 `-O2 -mfdpic -fPIE` on yasvi (`docs/yasvi_measurements.md` in the YasOS tree, "Where tcc's code is behind gcc's") · **Reported by:** claude-opus-5-5

## Summary

Such a loop runs two branches per turn (`cmp; bcs` at the top, `b` at the end). A plain search loop is rotated (`any`).
The index of an array of structs also stays `lsls; add; ldr` where gcc has one `ldr.w [fp, r4, lsl #3]`.

## Reproducer

[`repro/perf-loop-with-call-or-inlined-search-not-rotated.c`](repro/perf-loop-with-call-or-inlined-search-not-rotated.c), `armv8m-yasc -ccompat -O2 -c`:

```c
typedef struct { const char *ptr; unsigned len; } W;
int cmp(const char *, const char *, unsigned);
int f(const W *a, unsigned n, const char *w, unsigned len) {
  for (unsigned i = 0; i < n; ++i) if (a[i].len == len && cmp(a[i].ptr, w, len) == 0) return 1;
  return 0;
}
int any(char c, const char *s, unsigned n) { for (unsigned i = 0; i < n; ++i) if (s[i] == c) return 1; return 0; }
static inline _Bool in(char c, const char *s, unsigned n) { for (unsigned i = 0; i < n; ++i) if (s[i] == c) return 1; return 0; }
int count(const char *p, int n, const char *s, unsigned m) { int r = 0; for (int i = 0; i < n; i++) if (in(p[i], s, m)) r++; return r; }
int g(int);
int calls(const int *a, unsigned n) { for (unsigned i = 0; i < n; ++i) if (g(a[i])) return 1; return 0; }
```

| function | tcc | per turn, no match: tcc / gcc |
|---|---|---|
| `f` | `cmp r5,sl; bcs; lsls; add; ldr; cmp; bne; adds; b` | 9 / 6 |
| `count`, the inlined `in` (2026-12-02; rotated since) | `cmp r5,r3; bcs; ldrb; uxtb; cmp; beq; adds; b` | 8 / 5 (gcc in yasvi's `completion_add_row`) |
| `calls` | `cmp; bcs; ldr; bl; cbz; adds; b` | not counted in gcc |
| `any` | rotated | |

`b` backwards is 14.4 M of the 386.4 M instructions in vi's own code in yasvi's `complete` session (some may be
real endless loops).

## Root cause

Known (2027-01-01), in `rot_try_one` of `source/opt/ssa/loop/rotate.c`:

- A body with a call that returns is refused unless the check before the loop folds away. With that rule taken out `calls` is rotated, and the
  guard tests pass.
- `f` is refused by a second rule as well: the address of `a[i].len` does not fuse into the load, and the loop has two exits. That rule came from
  cycle measurements on the RP2350.
- `count`: the inlined search is rotated now, this part is fixed.

## Likely fix

Rotate also with a call in the body, and an inlined loop with two exits. The address: fold the field's offset into the base outside the loop and use the scaled index form, or step a pointer.

**Fix complexity:** M. Task: [o2-rotate-with-call](../../tasks/o2-rotate-with-call.md), with its tests.
