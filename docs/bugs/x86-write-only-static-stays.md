# x86_64: a static that is only written stays when a struct result is stored in it

**Status:** open · **Severity:** performance (size) · **Found:** 2027-01-01 (x86_64: the yasc and diagnostic tests) · **Reported by:** claude-opus-5-6

## Summary

At `-O2` a static nothing reads is dropped with its stores. On x86_64 it stays when one of them copies a struct result of more than 32 bytes,
and so does what its initializer points to.

## Reproducer

```c
struct big { int v[12]; };
extern struct big get(void);
struct holder { int a; struct big b; void (*f)(void); };
static void only(void) {}
static struct holder write_only = {1, {{0}}, only};
int main(void) { write_only.a = 7; write_only.b = get(); return 0; }
```

`x86_64-yasc -ccompat -O2 -fno-pic -c t.c`: `write_only` and `only` are in the object. On ARM they are not.

## Root cause

The copy is a call of `__tcc_memmove` with the static's address. The pass that removes dead stores takes the call for a use.

## Regression lock

- `test_write_only_static_and_its_closure_are_collected` in `test_drop_unused_statics.py`, listed in `x86_64_known_failures.txt`.

## Likely fix

Treat `__tcc_memmove` as a store to its first argument when its result is not used.

The commit that fixes it also deletes the lines in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** S
