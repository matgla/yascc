# x86_64: slice bounds checks a loop proves stay in the code

**Status:** open · **Severity:** performance · **Found:** 2027-01-01 (x86_64: the yasc and diagnostic tests) · **Reported by:** claude-opus-5-6

## Summary

For `for (i = 0; i < s.len; i++) s[i]` the check `i < s.len` is removed on ARM and stays on x86_64, at every level. Counting down and a
second access to the same element are the same.

## Reproducer

```c
int sum([]const int s) { int t = 0; for (unsigned i = 0; i < s.len; i++) t += s[i]; return t; }
```

`x86_64-yasc -O2 -c t.yc`: the loop contains a `ud2`. An index of type `__SIZE_TYPE__` changes nothing.

## Root cause

A slice's length is 64 bits. The range pass (`source/opt/ssa`, `ssa:vrp`) keeps facts of 32-bit values, and its rule for a loop's bound
does not match a 64-bit compare. `-fsanitize=bounds` of an array with a `size_t` bound does fold. Not traced further.

## Regression lock

- `test_checks_the_loop_proves_cost_nothing`, `test_second_access_to_a_proven_element_costs_nothing`, `test_post_decrement_loop_proves_its_index`, `test_sentinel_costs` and `test_vrp_proves_*` in `test_yasc_slices.py`, listed in `x86_64_known_failures.txt`.

## Likely fix

Let the symbolic `i < n` facts of the range pass hold 64-bit values. Some of these tests also read ARM registers and need an x86_64 form.

The commit that fixes it also deletes the lines in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** M
