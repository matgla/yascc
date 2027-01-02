# x86_64: `ssa:vectorize` and `ssa:sum_idiom` take no loop

**Status:** open · **Severity:** performance · **Found:** 2027-01-02 (x86-omit-frame-pointer, `tests/benchmarks` against gcc) · **Reported by:** claude-opus-5-6

## Summary

At `-O2` no loop becomes a vector loop or a call to an SSE2 helper any more. `array_sum` ran in 0.42x of gcc's time and `memcpy` in 0.38x
([the plan](../plans/x86_64_target.md), "Code quality"); they now take 2.5x and 4.5x. The mean of the table went from 0.925 to about 1.16.

## Reproducer

```c
int sum(const int *a, int n) { int s = 0; for (int i = 0; i < n; i++) s += a[i]; return s; }
```

`TCC_VZ_DEBUG=1 x86_64-yasc -ccompat -O2 -c t.c` prints nothing, and the object has no call of `__tcc_sum_i32`. The same holds for
`tests/ir_tests/929_vectorize_loops.c`, whose test checks only the results.

## Root cause

Not traced to the end. What is known:

- It is not new: `afd50ae4`, the commit that brought the target, already leaves `sum` scalar. The numbers in the plan are from before it was
  squashed. There `TCC_VZ_DEBUG=1` still refused the loop by name; today nothing is printed, so no loop gets as far as a reason.
- `ssa:loop_unroll_partial` runs before the two passes (they are in `tcc_ir_opt_run_post_ssa_passes`) and takes the counted loops.
  `docs/optimizations/loop_unroll_partial.md` still describes the opposite order.
- With it off (`TCC_DISABLE_PASS=ssa:loop_unroll_partial`) still no loop is taken. The passes want an `int` *variable* as the counter
  (`vz_plain_int_var`); after SSA it may be a temporary.

## Regression lock

None yet. A test must look at the code, not only at the result: `paddd` or `__tcc_sum_i32` in `sum` above, `mulps` in a saxpy loop.

## Likely fix

If that is the cause: run the two on SSA, before `ssa:loop_unroll_partial` in `source/opt/function_pipeline.c`, and take the counter from the loop's phi.

**Fix complexity:** L
