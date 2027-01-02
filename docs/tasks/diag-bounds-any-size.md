# diag-bounds-any-size: the bounds checks follow arrays and indexes of any size

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the open items](../static_analysis_todo.md#open-items)
**Hidden tests:** 0 files

## Goal

On x86_64 an object may have more than 2^31 - 1 bytes or elements, and an index may be a `long`. `source/ir/bounds.c` keeps every value,
offset and size in 32 bits. It follows 64-bit values as long as they fit there; an interval that ends at `INT32_MIN` or `INT32_MAX` is
unknown past that end. So an access beyond 2 GB is never reported, where gcc reports it.

Worse, element counts and sizes are cut to `int` on the way in, so correct code gets a warning, with `-Wall` too:

```c
char g3[3000000000UL], g5[5000000000UL];
int a(void) { int s = 0; for (int i = 0; i < 10; i++) s += g3[i]; return s; }
int b(void) { return g5[1000000000]; }
int c(void) { int i = 5; return g3[i]; }                  /* level 2 */
int d(void) { char *p = g5; p += 1000000000; return *p; } /* level 2 */
```

```
$ x86_64-yasc -ccompat -Warray-bounds=2 -c t.c     # all four are wrong
t.c:2: warning: array subscript 9 is above array bounds of 'char[3000000000]'
t.c:3: warning: array subscript 1000000000 is above array bounds of 'char[5000000000]'
...
```

Afterwards every size is exact: no false warning, and the same proofs for a large array as for a small one. ARM does not change.

## Steps

1. The false warnings, as a commit of its own. `type_size` and `Sym.c` are `tcc_size_t` already; the `int`s that cut them are the results
   of `fe_subscript_bounds` (`frontend/gen/expr/unary.c`) and `fe_array_ptr_bounds` (`op/op.c`) and the variables that take them, the
   parameter `n` of `tcc_ir_ab_site`, `IRAbSite.n`, `IRAbObj.size`, and `size` in `tcc_ir_ab_add_local` and `ab_object`. Look for more in
   the loop check of `builtin/objsize.c`. Use `tcc_size_t`.
2. A type for the bounds of `AbIv` (`lo`, `hi`, `rlo`, `rhi`) with its own minimum and maximum: `int32_t` on a 32-bit target, `int64_t` on
   LP64. Every `INT32_MIN` and `INT32_MAX` that means "unknown" becomes the new limit; those that mean the range of an `int` stay.
   `IRAbSite.end` and `ab_inl` hold instruction indexes and stay too.
3. `ab_eval`, `ab_fit`, `ab_ptr`, `ab_ptr_add` and `ab_smear` compute in `int64_t`, which no longer has room to spare: an overflow must give
   "unknown", not a wrapped bound. A result of a 32-bit operation must still fit in 32 bits, or it is unknown.
4. Remove the rules that step 2 makes unnecessary: the special cases for `ab_wide` where an interval ends at an `INT32` limit.
5. `fe_ab_site_begin` takes a `long` and a `long long` index on LP64. Today `a[i]` with such an index is found only as an access through a
   pointer.

## Done when

- The program above gives no warning at levels 1 and 2.
- With `-Warray-bounds=2` each of these is reported, at `-O0` and `-O2` alike; today none is:
  - `g3[3000000000UL]`
  - `long i = 3000000001L; g3[i]`
  - `long i = 5000000000L; small[i]` with `char small[10]`
  - `if (i >= 3000000000L) g3[i]` with a parameter `long i`
  - `p += i` with `long i = 3000000000L`, then `*p`, where `p` is `malloc(100)`
- The same with the index one lower than the first bad one, and with an index that may be valid, says nothing.
- `make test` passes; `make test-x86_64` is at its baseline or better; the diagnostics and the code of the ARM corpus are identical.
- Compile time of `armv8m-yasc` with `-Warray-bounds=2` is unchanged. That of `x86_64-yasc` is measured and written in the commit: `AbIv`
  grows from 24 to 40 bytes, and `AB_MAX_STATE` limits the states of a function in bytes, so check that no function falls out.

## Visible tests

- `tests/ir_tests/test_array_bounds*.py` and `test_alloc_checks.py`, on both targets.
- New: the programs above, for x86_64 only. They are compiled with `-c`, as such objects do not link yet.

## Hidden tests

- None.

## Not in this task

- Code that addresses globals beyond 2 GB: that is `-mcmodel=medium`.
- Arrays whose size is not known when compiling (VLA, `extern char a[]`).
- The offsets that `source/ir/lifetime.c` keeps in 32 bits.
- The "maximum object size 2147483647" of `-Walloc-size-larger-than` on x86_64.
