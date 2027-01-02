# yasc-slice-conditional: `c ? a : b` of two slices works on ARM as on x86_64

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [yasc slices](../yasc/slices.md)
**Hidden tests:** 0 files

## Goal

`c ? a : b` with two slices of one type is a slice of that type on every target. Today:

```c
[]const int pick(int c, []const int a, []const int b) { return c ? a : b; }
```

- `x86_64-yasc` compiles it and the result is right at every level.
- `armv8m-yasc` says `a slice is used by s[i], s[a:b], s.ptr and s.len; it is assigned and passed whole`. The same for `1 ? a : b`,
  `a ?: b`, two calls that return slices, and an argument `f(c ? a : b)`.

Nobody decided that ARM refuses it. A slice is a 64-bit value there, `VT_LLONG` with a `type.ref`, and `combine_types()`
(`source/frontend/gen/type/compare.c`) has no case for it: it ends in "integer operations", which gives plain `unsigned long long`. Then
`expr_cond_ternary()` casts the arms to that type, and `gen_cast()` refuses to cast a slice to an integer. On x86_64 a slice is a
`VT_STRUCT`, so it takes the branch for structs, which compares the types and keeps them.

## Steps

1. In `combine_types()`, before the branch for pointers: when either operand is a slice (`MAYBE_SLICE` and `type_is_slice`), the result is
   the first one's type if `op` is `'?'` and `compare_types(type1, type2, 1)` holds, else it fails. It is the branch for structs, for
   both forms of a slice.
2. Nothing else was needed in a trial on 2027-01-02 (branch before the one for structs): the 64-bit value goes the way of any
   `long long`, and the program of the visible test printed on ARM in QEMU what it prints on x86_64, at `-O0`, `-O1`, `-O2` and `-Os`.
3. Before the branch for pointers, not after it: in the trial a slice and a pointer, or a slice and an array, still said
   `pointer/integer mismatch in conditional expression` on ARM and `type mismatch in conditional expression` on x86_64.
4. Say in [slices.md](../yasc/slices.md), under Conversions, that both arms of `?:` have the same slice type.

## Done when

- Both compilers accept the same conditionals of slices, and refuse the same ones with the same message. Refused are arms with another
  element type, `[]int` with `[]const int`, `[:0]T` with `[]T`, and a slice with an array, a pointer or an integer.
- `a + b`, `a == b` and a cast of a slice still give the error they give today.
- `make test` passes, `make test-x86_64` is at its baseline or better, and the ARM corpus is identical but for the new test.

## Visible tests

- A run test in `tests/ir_tests`, for ARM and x86_64: a variable, constant and nested condition, `a ?: b`, arms that are parameters, calls
  (only the chosen one is called) and `a[1:]`, and the result as an argument, a return value, `.len` and `[i]`.
- The refused pairs, with their message, in the frontend or diagnostic tests.

## Hidden tests

- None.

## Not in this task

- Arms that convert to a common type: `[]T` with `[]const T`, `[:0]T` with `[]T`, an array or a literal with a slice. An assignment
  converts them, so it would be useful, but it is a new rule of the language and both targets refuse it today.
- Error unions: `c ? g(1) : g(2)` of two `!int` is an error on both targets on purpose (it needs `try` or `catch`).
