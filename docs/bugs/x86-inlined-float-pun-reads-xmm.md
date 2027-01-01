# x86_64: an inlined `memcpy` from an integer parameter to a `float` reads an xmm register

**Status:** open · **Severity:** correctness (miscompile) · **Found:** 2027-01-01 (sorting the accepted failures of the x86_64 gate) · **Reported by:** claude-opus-5-6

## Summary

A function that copies the bits of an `unsigned` parameter into a `float` and converts it gives garbage once it is inlined: the value is
read from `xmm0`, where nobody put it. From `-O1` on.

## Reproducer

```c
#include <stdio.h>
#include <string.h>
static int conv(unsigned b) { float v; memcpy(&v, &b, 4); return (int)v; }
__attribute__((noinline)) static int f(unsigned b) { return conv(b); }
int main(void) { printf("%d\n", f(0x40200000)); return 0; }
```

`-O1`, `-O2` and `-Os` print `0`. Expected: `2`. All of `f`: `movaps %xmm0,%xmm15; cvttss2si %xmm15,%r11; mov %r11,%rax`.

## Root cause

Not traced. The parameter arrives in `rdi`; after the copy is forwarded, the parameter itself has type `float`, and the register allocator
takes the class from the type. ARM passes both in core registers under its default ABI.

## Regression lock

- `1016_asm_vcvt_half_fixed` in `tests/ir_tests/test_qemu.py`, listed in `x86_64_known_failures.txt`. Only the hard-float variant exists; its `#else` branch is plain C.

## Likely fix

Keep the integer parameter and insert a bit move (`movd`), or do not forward a copy that changes the register class.

The commit that fixes it also deletes the line in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** M
