# x86_64: two functions that differ only in a relocation's addend are merged

**Status:** open · **Severity:** correctness (miscompile) · **Found:** 2027-01-01 (sorting the accepted failures of the x86_64 gate) · **Reported by:** claude-opus-5-6

## Summary

From `-O1` on, static functions with identical code are folded into one. On x86_64 two functions that access different members of one
object count as identical, so one of them accesses the wrong member. Plain C, no extension needed.

## Reproducer

```c
#include <stdio.h>
struct S { int i, j; } G = {5, 6};
static __attribute__((noinline)) void seti(void) { G.i = 42; }
static __attribute__((noinline)) void setj(void) { G.j = 42; }
int main(void) { setj(); printf("%d %d\n", G.i, G.j); seti(); return 0; }
```

`-O1` and `-O2` print `42 6`. Expected: `5 42`, as at `-O0`, at `-Os` and with gcc.

## Root cause

`source/backend/generators/icf.c`, `icf_hash_body` and `icf_same_body`: they compare the offset, type and symbol of each relocation and
the bytes of the body. On ARM (ELF REL) the addend is in those bytes. x86_64 uses RELA: the addend is in `r_addend`, which nobody
looks at, and the bytes are 0. `icf_reloc_is_call` also knows only ARM's relocation types.

## Regression lock

- `1179_csfwd_alias_call_repro` in `tests/ir_tests/test_qemu.py`, listed in `x86_64_known_failures.txt`.
- `1117_sso_be_const_array_element_fold` in `tests/ir_tests/test_qemu.py`, listed in `x86_64_known_failures.txt`.
- To add: the program above; the two tests hit it by accident.

## Likely fix

Under `SHT_RELX == SHT_RELA`, mix `r_addend` into the hash and compare it. Then look at `icf_reloc_is_call`: without `R_X86_64_PLT32` a
call counts as taking the address, which is safe but folds less.

The commit that fixes it also deletes the line in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** S
