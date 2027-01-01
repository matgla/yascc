# yasc: the members of a slice are copied in the loop, and an element slice is loaded whole for its length

**Status:** open · **Severity:** performance (no wrong code) · **Found:** 2026-12-02, tcc `6d2b0bb6f5` against gcc 15.2 `-O2 -mfdpic -fPIE` on yasvi (`docs/yasvi_measurements.md` in the YasOS tree, "Where tcc's code is behind gcc's") · **Reported by:** claude-opus-5-5

## Summary

A loop over a slice has a `mov` of the pointer, or of the length, at every turn, and reading `a[i].len` of a slice of slices loads both
words with `ldrd`. The C loop over `{ptr, len}` structs has neither. In yasvi's `complete` session yasc runs 20.3 M more `mov reg, reg`
than the C control (28.8 M against 8.5 M), and 26.2 M more instructions in all. Bounds and cast checks are not the cause.

## Reproducer

[`repro/perf-yasc-slice-member-copies.yc`](repro/perf-yasc-slice-member-copies.yc), `armv8m-yasc -O2 -c`:

```c
typedef []const char W;
int f([]const W a, unsigned len) { for (unsigned i = 0; i < a.len; ++i) if (a[i].len == len) return 1; return 0; }
int any(char c, []const char s) { for (unsigned i = 0; i < s.len; ++i) if (s[i] == c) return 1; return 0; }
static inline bool in(char c, []const char s) { for (unsigned i = 0; i < s.len; ++i) if (s[i] == c) return true; return false; }
int count(const char *p, int n, []const char s) { int r = 0; for (int i = 0; i < n; i++) if (in(p[i], s)) r++; return r; }
```

`f`, the loop: `mov r5,r0; add.w ip,r5,r3,lsl #3; ldrd r6,r7,[ip,#-0]!; mov sl,r7; cmp sl,r2; bne; adds; cmp; bcc` (9).
The same loop in C (`const W *a, unsigned n`, `typedef struct { const char *ptr; unsigned len; } W;`):
`lsls; adds; ldr r4,[r5,#4]; cmp; bne; adds; cmp; bcc` (8). Also more registers are saved here: six against two.

`any`: `mov r0,r2` at every turn before `ldrb.w ip,[r0,r1]`. `count`: `mov r7,r2` in the inlined search.

## Root cause

Partly known (2027-01-01). Not special to yasc: `(unsigned)(p[i] >> 32)` on an array of `unsigned long long` in C gives the same `ldrd` and `mov`. No
pass narrows a 64-bit load of which only one half is read.

State today: in `f` the `ldrd` and the copy of the half are still there. In `any` the copy has moved out of the loop. In `count` one copy of the
length is left in the outer loop.

## Likely fix

A 64-bit load with only one half used becomes a 32-bit load at the right offset; a copy of a half that does not change in the loop is propagated to its uses.

**Fix complexity:** M. Task: [o2-slice-half-load](../../tasks/o2-slice-half-load.md), with its tests.
