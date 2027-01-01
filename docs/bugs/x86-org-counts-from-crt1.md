# x86_64: `.org` counts from the start of `crt1.o`'s data when compiling and linking in one step

**Status:** open · **Severity:** correctness (valid code refused) · **Found:** 2027-01-01 (sorting the accepted failures of the x86_64 gate) · **Reported by:** claude-opus-5-6

## Summary

`x86_64-yasc x.c -o x` loads `crt1.o` before it compiles, into the same sections. `.org N` in `.data` is then measured from the start of
`crt1.o`'s data, not of this file's. With `-c` and a separate link it is right.

## Reproducer

```c
#include <stdio.h>
__asm__(".data\n.global tab\ntab:\n.org 4, 0xff\n.text\n");
extern unsigned char tab[];
int main(void) { printf("%d\n", tab[3]); return 0; }
```

In one step: `error: attempt to .org backwards`. A larger `N` is accepted and gives too little padding. Expected: `255`.

## Root cause

`source/frontend/tccasm.c`, `TOK_ASMDIR_org`: `n` is compared with `ind`, the offset in the output section, which is not empty when the
file starts.

## Regression lock

- `1010_asm_org_fill_argument` in `tests/ir_tests/test_qemu.py`, listed in `x86_64_known_failures.txt`.

## Likely fix

Add the offset at which this file's part of the section starts. `.org symbol + N` is right already.

The commit that fixes it also deletes the line in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** S
