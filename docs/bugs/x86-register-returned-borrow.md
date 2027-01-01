# x86_64: a borrowing struct returned in registers is not followed by `-Wlifetime`

**Status:** open · **Severity:** diagnostics (a use after free is not reported) · **Found:** 2027-01-01 (x86_64: the yasc and diagnostic tests) · **Reported by:** claude-opus-5-6

## Summary

A struct of 9 to 16 bytes that borrows comes back in `rax:rdx`. What it borrows from is lost there, so nothing is said when that is freed
and the struct is used. ARM returns the same struct through the hidden pointer and reports it. `-Wtainted-format` loses one source the same way.

## Reproducer

```c
#pragma yasc
char *owned make(void);
struct tokenizer borrows(text) { const char *borrows(text) pos; int n; };
struct tokenizer borrows(src) tok_init(const char *src);
int f(void)
{
  char *owned b = make();
  struct tokenizer t = tok_init(b);
  free(b);
  return *t.pos;
}
```

`x86_64-yasc -ccompat -Wlifetime -c t.c` (with `<stdlib.h>`'s `free` declared) says nothing about `t`. Expected: `'t' is used after 'b', which
it borrows from, was freed`.

## Root cause

The two registers are stored into the local by a helper operation that has the slot's address as a parameter (`PARAM0 &slot`, `PARAM1
#143`, `CALL`). `source/ir/lifetime.c` and `source/ir/taint.c` know the hidden pointer's shape and a plain store, not this one.

## Regression lock

- `test_flow_reported` and `test_flow_inline_twice_once` in `test_yasc_struct_borrows.py`, listed in `x86_64_known_failures.txt`.
- `test_lifetime_struct_select.py`, listed in `x86_64_known_failures.txt`.
- `test_reports` with `the_hidden_result_pointer` in `test_tainted_format.py`, listed in `x86_64_known_failures.txt`.

## Likely fix

Recognise the store of a result's registers in both checks, and give the slot the facts of the call before it, as for the hidden pointer.

The commit that fixes it also deletes the lines in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** M
