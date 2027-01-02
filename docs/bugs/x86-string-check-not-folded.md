# x86_64: the `-ffortify` string check of an initialised local array is not folded

**Status:** open · **Severity:** performance · **Found:** 2027-01-01 (x86_64: the yasc and diagnostic tests) · **Reported by:** claude-opus-5-6

## Summary

`char b[] = "/usr/lib"` is passed to a parameter that needs a terminated string. From `-O1` the bytes are known and ARM drops the
call of `__tcc_fortify_str`. x86_64 keeps it.

## Reproducer

```c
char *pdir(char *path) __attribute__((null_terminated_string_arg(1)));
char *lit_local(void) { char b[] = "/usr/lib"; return pdir(b); }
```

`x86_64-yasc -ccompat -ffortify -O2 -c t.c` calls `__tcc_fortify_str`.

## Root cause

The initializer is a call of `memcpy`, where ARM has a block copy or stores. `source/opt/ssa/string/const_string_fold.c` does not read the
bytes of a local through that call.

## Regression lock

- `test_known_string_is_folded` in `test_compiler_fortify.py`, listed in `x86_64_known_failures.txt`.

## Likely fix

Accept a `memcpy` of constant size from read-only data as the definition of the local's bytes.

The commit that fixes it also deletes the lines in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** S
