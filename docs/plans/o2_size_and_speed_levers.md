# -O2 code size and speed: what is still open

**Status:** open. Most of the plan of 2026-07-20 has landed and was removed from this file on 2027-01-01; the
measurements and the log of each landing are in its git history.
**Goal:** close the remaining `-O2` gap to `arm-none-eabi-gcc -O2` on ARMv8-M, in `.text` bytes and in cycles.

This file is about the code we emit, not about the optimizer's own compile time. Single findings with a reproducer
are in [perf/](perf/README.md).

## Where we are (2027-01-01)

Small probes, `-O2`, instructions / bytes (bytes include tables and literal pools in `.text`, not `.rodata`). gcc is run with
`-mcpu=cortex-m33 -mthumb`.

| probe | yasc | gcc | section |
|---|---|---|---|
| 6 dense cases, `return K` | 25 / 74 | 7 / 20 | 1 |
| 6 dense cases, `r = K; break` | 11 / 30 | 7 / 20 | 1 |
| 6 dense cases, `f(); break` | 23 / 82 | 11 / 40 | 1 |
| 32 cases in 0..60, a call each | 526 B | 330 B | 1 |
| 6 dense cases on a `long long` | 36 / 86 | 14 / 48 | 1 |
| `a < b`, `long long` | 9 / 18 | 6 / 12 | 2 |
| `-a`, `long long` | 5 / 12 | 3 / 8 | 2 |
| `a * b`, `long long` | 13 / 32 | 5 / 16 | 2 |
| `x / 8` | 3 / 8 | 6 / 10 | 3 |
| `x / 10`, signed | 3 / 8 | 6 / 20 | 3 |
| clamp to 0..255 | 7 / 14 | 3 / 6 | 3 |
| max of three, nested `?:` | 11 / 22 | 8 / 14 | 3 |
| `for (i) p[i] = 0` | 10 / 22 | 7 / 14 | 3 |

Each step below is a task with its tests already in the tree: a guard for the results and a target for the code
([how they work](../tasks/README.md#target-tests)). Causes and steps are in the task files; this file has the order and the reasons.

## 1. Switch lowering

The largest gap left. In the order of the work:

1. switch-operand-reg: done. A dispatch writes one register (r12), so a value living across it is kept off that one only; it used to be treated as living across a call.
2. switch-return-data: done. A hole runs the default's body, which stays anyway, so it no longer keeps a switch from becoming a table.
3. switch-data-width: done. The entry is 1, 2 or 4 bytes, by the smallest and largest value; symbols stay at 4.
4. switch-tbb: done. The width comes from the rehearsal with the bound of the narrow forward branches; tables that reach backwards or over inline asm keep 4 bytes. switch_head had to learn that a branch may lead to the switch: an `if` before it left the dispatch behind the cases.
5. switch-admission: done. A table may have 5 entries for each compare it replaces, and a range counts as two compares, so runs of labels for one body are tables as well. Corpus: +772 bytes, of which 648 in one program that was evaluated at compile time before.
6. switch-int64: done. The dispatch is by the low word after a check that the high word extends it; x86_64 subtracts and compares in 64 bits instead. Corpus: -242 bytes, 3 objects better, none worse.
7. switch-return-dup: done. Not for switches alone: the real pass emits any jump to the epilogue as the `bx lr` or `pop {..., pc}` itself when that is all the epilogue is. It is as short as the narrowest branch, which the bounds count on already. Corpus: -154 bytes, no object worse.

**Risk:** low for 1, 3 and 5, medium for 2, 6 and 7, highest for 4: the entry width depends on distances, so it needs a bound that holds for the
real pass, as narrow branches have. Signed and unsigned edge cases in the case compares are where this area broke before.

## 2. 64-bit integers

- cmp64-scratch: done. A compare asked for two result registers and got a pushed one for the second; it needs one, and a constant that does not fit the instruction goes there too. Corpus: -700 bytes.
- neg64: done. `C - x` for any C that RSB can name, and `sbc r, r, r` where the high word of x is zero. `rsb #0` had no 16-bit form at all: `negs` is used for 32 bits now too. Corpus: -1000 bytes.
- mul64-moves: done. The copies came from the front end, which split every 64-bit product into halves; it is one MUL now, as on x86_64, and `fold` names the low word of a factor whose high word is zero. Executed instructions: -435,000 at -O1 and -426,000 at -O2 over the corpus (with the two above), 14 programs slower by at most 0.6%.

Soft doubles are a dead end for the coalescer, see below.

**Risk:** medium. Register allocator preferences have caused wide regressions that are hard to attribute: one change
at a time, each with its own measurement.

## 3. Idioms

- div-const: done. `div_const` (`source/opt/late/scalar/div_const.c`): the high half of a product (`MULHU`, `MULHS`) and shifts, not at `-Os` and not on x86_64. It runs late, after `ssa:vrp` has read the range off the division. Cycles per element on the RP2350 at `-O2`, loop included, dividends below 1000 / any: `udiv` and `sdiv` stop early on small quotients, so the two differ. `x / 10` unsigned 12.5 / 17.8 before, 8.3 / 8.3 after; signed 12.5 / 17.4, now 11.4; `x % 7` unsigned (33-bit multiplier) 15.5 / 21.3, now 15.3; `x / 8` signed 12.5 / 17.4, now 9.3; `x % 8` 15.5 / 20.4, now 11.3. The low half of the product goes over the constant: a register more for it cost `mibench_dijkstra` 6.4% (now +1.0% at `-O2`, -1.0% at `-O1`).
- sat-clamp: done. `ra:sat` (`source/opt/ra/sat_fusion.c`) matches no shape: it runs the code for every constant in it and its neighbours, which proves the clamp for all values, in any order and with branches or selects. `max(x, 0)` is `usat #31`.
- nested-select: done. `ra:twin_arms` (`source/opt/late/cfg/twin_arms.c`) does not convert the arms: when they do the same with two different values, the value is chosen first and one arm is left. So loads and stores may be in it, as nothing runs that did not run before. Instructions executed stay the same over the corpus; `max3` runs without a branch, 2 bytes shorter.
- fill-loop: done. `loop_addr_hoist` takes the constant of an indexed or post-increment store, one that runs in every turn, when the loop has two registers to spare. A store behind a branch is left alone: it cost `mibench_dijkstra` the scratch registers of its divisions. No `memset` call: it pays only from some length on.
- range-test: done. `ra:range_test` (`source/opt/late/cfg/range_test.c`) runs once the conditions are branches and the phis copies, so `ssa:vrp` has read both compares by then. A bound the target cannot encode is left alone. A value below the range costs one instruction more than before, one in or above it one less.
- slice-half-load: done. `ra:half_load` (`source/opt/ra/half_load.c`), for loads and for shifts that read memory themselves. The word at offset 4 of `p[i]` is `[p + 4, i, lsl #3]`, so a loop needs one `add` in front of it.

Not a task: `memcpy` of part of a scalar in a register goes through memory instead of `lsrs` + `bfi`. Rare (`pr98853-1`).

## 4. Branches, loops and frames

- abort-tail-last: done, not at -Os, where a branch over the call is smaller. The return before the call is made in place, up to 4 bytes long (`add sp` and `pop`, or `pop.w`), and the epilogue goes when no branch is left to it. Only on ARM: an x86_64 return is longer than a jump to it. 130,000 instructions fewer over the corpus, `memclr.c` 8 KiB smaller.
- unused-frame: done. The room was for a register the first pass had to save, in functions that then got a spare callee-saved register for it. `tests/ir_tests` at -O2: 39 such functions instead of 70 (counted from the disassembly, `push {lr}` around one instruction not included). What is left is computed `goto` (16; its scratch is a pushed register only the real pass knows to be dead) and structs built in place in the result.
- rotate-multi-carried, rotate-with-call: refuted on the RP2350 (2027-01-02), do not try again. A test at the bottom saves the `b` of every turn and is still slower. The same hand-written loop, 64 turns, cycles per turn with the test at the top / at the bottom: two sums 7.4 / 8.3, a call 11.7 / 12.6. A loop that starts at 2 mod 4 costs one cycle a turn more in either form. With the gates in `rot_try_one` taken out the corpus runs 1.35 M fewer instructions at `-O1`, and on the board `s += p[i]; t ^= p[i]` is 14% slower, a loop with a call 6 to 14%, `binary_search` 5%, `indirect_calls` 8%. Only `*p++ = b` (19%) and `matrix_mul` (3.5%, `-O2`) gained. So instructions executed in QEMU say nothing about a rotation.
- thread-inlined-bool: done. The pass was right and its liveness walk was not: a `SETIF` writes its whole register, and not knowing that it held its own result for live.

## 5. Inlining

The case that motivated this part, helpers full of `if (...) abort();` called with constants, now folds to the same code as gcc's.
What is left are gates that measure the callee alone. None of them has a program that shows a loss, so there is no task: find one first.

- `call_ops >= 3` in `source/backend/generators/function.c` also counts calls that constant arguments would delete.
- `void_llong_limit` (15) in `source/frontend/gen/decl/decl.c` holds back `void` functions with `long long` parameters. Its comment names a
  coalescing bug with narrowed locals; find out whether that bug still exists.
- The body length counts line-number tokens, so spreading a function over more lines can stop its inlining.

**An inliner on the IR** with constant propagation between functions, instead of replaying tokens, has a higher
ceiling. It needs the callee's IR from before register allocation and a renumbering of registers and frame offsets. Multi-week and a wide
surface for wrong code: only with a measured need in real programs. Every wider gate needs a limit on the total growth.

## Measured and rejected

Do not try these again without a new reason.

| idea | result |
|---|---|
| Inline `memcpy`/`memset` up to gcc's sizes | +46,291 instructions over the corpus, cycles unchanged |
| Rotate every loop with more than one carried value (old flat pass) | +16,418 cycles on the `ir` suite |
| Rotate check loops without the gates on the guard and the live counter | +40,942 instructions |
| Share symbol bases in the IR (more uses of `symaddr_cse`) | +8,009 instructions; the summaries between functions match the symbol's shape |
| Coalesce soft-double pairs | +220 instructions; weighting them as pairs in the neighbour test, +264 |
| Hoist pool constants in functions short of registers | spills cost more than the loads |
| Conditional branches left wide although 16 bits would reach | not a defect. Of 396 in `tests/ir_tests`, 171 are widened on purpose to align the next loop, 139 are in files with inline asm; 86 are left in 12,841 functions, most in a large `main` |
| 16-bit forms in IT blocks | 96 bytes at most over the corpus, much plumbing |
| Choosing narrow encodings in general | nothing left outside branches |

## What every change must pass

1. `make clean && make cross -j16`, then `make test -j16`.
2. `python3 metrics/compare_worktree.py`: correctness, `.text` and cycles against the baseline in one run.
3. `./scripts/regression_disasm.py --suite all -j16 --diff <baseline>`: regressions of single functions. It counts instructions, not bytes:
   compare symbol sizes (`readelf -s`) before believing a large difference.
4. `python3 scripts/diff_olevels.py --seeds 0-5000 --require-qemu` before anything in the register allocator or the branch encoding. Do not
   rebuild the compiler while it runs.
5. `tests/ir_tests/test_o2_targets.py`, `test_o2_mutants.py` and the `o2_*.c` guards in `test_qemu.py`. A change without a task brings its own
   guard, registered in `TEST_FILES`.
