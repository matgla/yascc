# The release path of `kheap_unlock` materialises a known zero twice

**Status:** open · **Severity:** performance · **Found:** 2026-10-12 (20:45 kernel_compare battery, per-PC attribution, disassembly)

## Current state

`memory.heap.kheap_lock.yasos_kheap_unlock` currently compiles to (YasOS cross, kernel flags,
`repro/kernel-noreturn-call-cfg-fallthrough.c`):

```
ldr  r0, =lock
ldr  r1, [r0, #4]        ; depth
cbnz r1, 1f
  ldr r0,=msg; movs r1,#42; mvn.w r2,#0x55555555; movs r3,#1
  push {r3, lr}          ; cold block only
  bl  lang_panic
1: subs r2, r1, #1
str  r2, [r0, #4]
bne.w 2f
ldr  r1, [r0, #8]; movs r2,#0; str r2,[r0,#8]; movs r2,#0; stl r2,[r0]; sev; msr PRIMASK,r1
2: bx lr
```

7 instructions on the nested path and 13 on the release path; gcc -O2 has 7 and 12.

## What remains

| Waste | /call | ≈ instr. | Cause |
| --- | ---: | ---: | --- |
| second `movs r2,#0` on the release path | 0.5 | 6.7k | no reuse of a known value |

**Known-zero reuse.** On the fall-through of `subs r2,r1,#1; bne`, `r2 == 0`, and gcc
stores that register. tcc materialises `#0` for each of the two stores
(`outer_flags = 0` and the inlined atomic release store). Even reusing the first
`movs r2,#0` would save one: `ir/codegen.c` (`tcc_ir_codegen_generate`, the per-instruction
cache maintenance) fully resets `imm_cache` at every FUNCCALL, including the
`__tcc_ax_stl*` call that `tcc_ir_call_clobbers_nothing` says writes no register, so
`thumb_inline_atomic_call` starts with an empty cache. A fix there must keep the cache
sound inside the inline atomics' LDREX/STREX retry loops (a constant reused from before
the loop must not live in a register the loop body writes).

Seen on 2027-01-01, with the `zig.h` of zig 0.15.2 in place of the kernel's: the second zero is gone, but the value goes through the stack
(`str r2,[sp,#4]; ldr r2,[sp,#4]; stl r2,[r0]`) and the function has a frame of 8 bytes for it. That header passes the address of the value
to `__atomic_store`, so it may not happen in the kernel; look at it in the next kernel run before doing anything here.

## LLM reporting name

kernel-noreturn-call-cfg-fallthrough

## Reproducer

`repro/kernel-noreturn-call-cfg-fallthrough.c` (compile command in its header);
`memory_heap_kheap_lock_yasos_kheap_unlock__7693` shows the remaining item.

**Fix complexity:** M (estimate by GLM-5.4 from the report and the code it names: Known-zero reuse means changing the imm_cache reset in tcc_ir_codegen_generate (ir/codegen.c) around calls that clobber nothing, with a soundness argument for the inline atomic retry loops.)
