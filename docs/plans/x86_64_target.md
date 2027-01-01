# x86_64 target

## Goal

A native `x86_64-yasc` (Linux, SysV ABI, glibc) built from this tree, so yasc and
our C can be compiled and run on the host like with any other compiler -- no
emulation. The ARM cross and the device `tcc` must not change.

## Principles

- **The IR stays target-dependent.** The frontend fixes `sizeof`, alignment and
  ABI before the IR exists (as in GCC/LLVM). The IR is parameterised by the
  target (pointer width, register width, pairing), not made portable.
- **The target is fixed at build time**, one binary per target (as upstream tcc).
  No runtime target checks and no wider `IROperand` in the ARM build: device
  compile time and memory are not traded for x86_64.
- **ARM output is byte-identical** before and after every IR change: the
  corpus compiles (`tests/ir_tests`) and the self-host fixpoint are the guard.

## State

The target works: IR programs, the GCC torture suite, SysV interop with gcc and linking against glibc. How it was built, step by step
with the bugs on the way, is in this file's history: `git show e4dedc88:docs/plans/x86_64_target.md`.

Open: `__int128`, [step 6 of the arm64 plan](arm64/06_int128.md).

`-mcmodel=medium` puts zero-filled objects over 64 KB into `.lbss`, which the linker places last, and the code takes their address from the
GOT. gcc uses `movabs`; the GOT needs no relocation in the code, and our programs are position-independent. Initialised objects stay in
`.data`. The default is the small model.

There is no `-run`: the option and `tcc_run`/`tcc_relocate` were removed on 2027-01-01, as nothing had implemented them since the fork.

## Steps

The numbers are used by comments in the sources.

### 1. Spike: LP64 frontend + IR, no backend

Done 2026-11-24. The compiler was built with stubs for the backend, and counting which one each test reached first gave the list of work.

### 2. Test gate: every IR test and the GCC torture suite on x86_64

Done: `make test-x86_64` (`scripts/x86_64_gate.py`) with a baseline that may only grow. A worktree needs
the mibench and newlib submodules.

Tests about ARM code are listed in `tests/ir_tests/x86_64_exclusions.txt` and are not collected. A test that fails because of our compiler
is in `x86_64_known_failures.txt` with its report. Any other failure stops the gate, so a new ARM test has to be sorted when it is added.
Since 2027-01-02 the gate runs every test file, the yasc and diagnostic ones too: the compiler, its flags and the binutils come from
`tests/ir_tests/tcc_target.py`, and `pytest --compiler PATH` tests another build of the compiler.
Until 2027-01-01 the gate accepted such failures without a word: 403 had gathered over all levels, and seven compiler bugs were among them.

### 3. IR width

Done: pointers and `long` are 64-bit in the IR, and an `INT64` is one register. Parameters, struct classes and varargs follow SysV.

### 4. x86_64 backend

Done. What to know when changing it:

- `long double` is x87's 80 bits. It lives in memory, as FLOAT64 with the operand's `ldbl` field (1, or 2 for `_Complex`);
  `tcc_ir_restamp_ldouble` restores the field after passes dropped it. The x87 stack is empty between operations.
- SysV classes of a struct: byte e of `stack_size` in `TCCAbiArgLoc` is the register of eightbyte e (`X86_LOC_EB`).
- A 32-bit operation clears the upper half of its register. ALU operations change the flags, unlike on ARM.
- Shift counts follow the target (`TARGET_SHIFT_COUNT`), and a weak undefined function's address comes from the GOT.

#### Code quality (2026-11-26)

Measured with `tests/benchmarks` on the host (each benchmark x1000, best of
three; geometric mean of tcc time / gcc time, gcc -O2 the reference):

| step | yasc -O2 / gcc -O2 |
|---|---|
| every value in its frame slot (allocator had no registers) | 4.95 |
| the allocator gets the GPRs; ALU ops in the destination register | 3.95 |
| prologue copies parameters home (park only for `va_start`); scalar call arguments straight into their registers | 2.85 |
| a 64-bit value takes one register, not ARM's pair (`RA_GPR_SLOT` 8-byte slots) | 2.46 |
| movsx/movzx for SHL/SAR-SHR pairs, short ModRM, SIB indexed access, barrel-shifted operands, frame-address `lea` | 2.43 |
| floats and doubles in xmm0-11 (FLOAT class) | 2.09 |
| FP constants from a rip-relative pool, xmm parameters copied home, lighter calls/returns (%al only for variadic callees) | 2.06 |
| int->long as one movsxd (ZEXT + SHL/SAR 32 fused into the SAR's register), imul in place | 1.89 |
| indexed access loads only the operand not in a register; ALU ops load any first operand into the destination; UBFX/SBFX in place | 1.86 |
| two-address register hints (INT and FP), UBFX into its ZEXT's register, memory ALU operands | 1.87 -> 1.83 * |
| 16-byte function and loop-head alignment, movaps for xmm copies, FP hints in the FLOAT class, ucomis in place | 1.56 * |
| the allocator offers r13-r15 (its orders were ARM's r0-r12 by number), caller-saved first | 1.54 * |
| reduction loops -> SSE2 helpers (ssa:sum_idiom, lib/x86_64_vsum.S), constant memcpy 16..512 inlined as movdqu | 1.21 * |
| SSE2 __tcc_strlen, load+zero-extend fusion, LICM hoists ZEXT, read-modify-write ALU ops on memory, 32-byte alignment | 1.09 * |
| LICM hoists an outer loop's int variable reads (matrix_mul 3.7x -> 2.6x), lea for three-operand adds | 1.05 * |
| partial unrolling of small runtime-trip loops (ssa:loop_unroll_partial: float_math 1.66x -> 1.14x, stringsearch 1.97x -> 1.34x), full unrolling of nested 4..8-trip loops (matrix_mul 2.60x -> 1.53x) | 0.99 * |
| all together (merged tip c6f2af2578): vectorizer + ssa:vrp relations + both unrollings; matrix_mul vectorized once its k loop is unrolled (2.59x -> 1.01x), binary_search 1.66x -> 1.18x | 0.95 * |
| limits removed (tip d80a2c31d0): signed % and 64-bit / % by 2^n without a divide; vectorizer over char/short-in-int, pointer and count-down loops, static distances, two groups per turn; VRP upper bounds; unrolling of count-down and pointer loops (float_math 1.35x -> 1.12x, dijkstra 1.29x -> 1.10x) | 0.925 * |

\* from here: geomean over the 21 benchmarks that run >= 0.05 ms (the sub-0.01 ms
ones swing 2x on timer resolution), best of three runs, both binaries back to back.

yasc -O2 runs in 0.57x of yasc -O0's time.  memcpy and array_sum now beat gcc
(0.38x, 0.42x): `for (; i < n; i++) acc += a[i]` over char/short/int is one
call to an SSE2 helper (psadbw / pmaddwd / paddd), a loop idiom rather than a
vectorizer -- other loop shapes stay scalar.  The string builtins go to
libtcc1's __tcc_* (that also keeps a program's own strlen out of them, which
the gcc builtins tests check): __tcc_strlen is SSE2 on x86_64.  Single runs vary by
~3% (qsort by 30%), so compare binaries back to back.

#### The frame (2027-01-02)

At -O1 and up a function addresses its frame from rsp and `rbp` is the last
callee-saved register (`x86_64_may_omit_frame_pointer`, x86_64.c).  It keeps
the frame pointer when rsp moves during the body or something needs rbp: a VLA
or alloca, an aggregate, `_Complex` or `long double` argument, x87, setjmp, a
nested function, inline asm, `va_start`; and with -fno-omit-frame-pointer.

- Frame offsets do not depend on the choice: the emitters take `X86_FRAME` as
  the base and `modrm_sib` turns it into rbp or rsp, with what the instruction
  sequence has pushed (`x86_sp_moved`) added.  A new push must go through
  `emit_push` / `emit_rsp_adjust`.
- The calls' stack arguments have their place at the bottom of the frame, so
  rsp is constant from the prologue to the epilogue.  A leaf function without
  spills has no prologue at all.
- The unwind table is read from the prologue's bytes (`x86_64_fde`), because
  bodies move after they are emitted; it has the callee-saved registers too.

`tests/benchmarks` back to back with the frame-pointer code: 0.976x over 29
benchmarks (dijkstra 0.74x, array_sum 0.89x, qsort 0.96x; stringsearch 0.99x,
which partial unrolling had already brought level with gcc).

The table above no longer holds: no loop is vectorized
([bug](../bugs/x86-vectorizer-takes-no-loop.md)), and the mean against gcc
is 1.16.

#### Register copies (2027-01-02)

`mov reg, reg` over `tests/benchmarks` at -O2: 23.9% of the instructions before,
8.8% after (gcc 10.2%), with 19% fewer instructions in all (6998 -> 5691).

- `x86:mask_wide` (`x86_64-narrow.c`): `table[(unsigned char)(x >> 8)]` of a
  64-bit x is one `movzx`, where narrowing, mask and widening each had a copy.
  721 of the 1307 instructions, 704 of them in rijndael's tables.
- A store, a stack argument, a comparison with memory, a shift count and a
  division use the register their operand is in (`value_reg`), not r10/r11.
- A division saves rax and rdx only when they do not get the result.

What is left is the two-address form of a value that stays live (216 of 498),
zero extensions (107) and parameters moved out of their argument register (48).

Time: 0.998x (geomean, 29 benchmarks back to back; bubble_sort 0.92x,
linked_list 0.96x), since a register copy costs next to nothing.  qsort varies
by 30% from run to run.

#### Vectorizer (2026-11-26)

`ssa:vectorize` (`source/backend/arch/x86_64/x86_64-vectorize.c`, x86_64, -O2, not -Os)
runs after the full unroller.  It takes a counted innermost loop `for (; i <
bound; i++)` (either rotation shape) whose body is lane-wise:

- elements: int/unsigned, float or double at unit stride (`a[i + c]`,
  through LOAD_INDEXED or an explicit `base + (long)i << s`);
- other values: invariants (splatted), `i` itself (an iota vector), and
  one-element reads (`f[0]`);
- operations: `+ - * & | ^`, shifts by a constant, FP `+ - * /`, negation,
  int <-> float conversion;
- an int reduction (`+= ^= |= &= *=`) on top;
- char/short loops in 16 or 8 lanes, when every value ends in a char/short
  store and each operation is exact in the low bits: `+ - & | ^ *` and `<<`.
  Char `*` and `<<` are built from word ops. A `>>` is only allowed where it
  undoes a `<<` by the same amount, the shape a narrowing cast takes.
- loops that mix char/short with int (or chars with shorts) run in int lanes:
  - narrow loads are widened by their signedness (movd/movq + punpck, psrad);
  - narrow stores truncate exactly (pand/shift pair + packssdw/packuswb);
  - every char/short-typed operand is re-extended as the IR reads it, so a
    cast in the middle wraps; UBFX/SBFX and barrel-shifted operands are lane
    shifts.
  A char/short loop its own lanes refuse (a right shift, a compare, a
  reduction) is retried in int lanes.
- pointer-walking and count-down loops (top-tested, as loop rotation leaves
  them): `while (n--)`, `while (n-- > 0)`, `for (; n; n--)`, `p < end`,
  `p != end`.
  - Every variable the body steps by a constant is an induction variable:
    pointers step forward by their element size, the counter by -1.
  - The vector loop runs from index 0 over `n`, or over `(end - p) >> log2`,
    capped at 0x7ffffff0, and returns the elements done k.
  - Afterwards each pointer is advanced by k * step and the counter lowered
    by k, and the scalar loop finishes.
  - Operands read through a pointer in an ALU op (`T***DEREF*** ADD ..`) are
    element loads like explicit LOADs.

Forward branches inside the body are if-converted:
- **Predicates.** Each branch's compare gives a mask. Int compares use
  pcmpgtd or pcmpeqd, biased for unsigned compares. FP compares use cmpps or
  cmppd with the backend's NaN meaning: `< <= ==` are false when unordered,
  `!= >= >` are true. At each join, the paths of
  a diamond fold back to their parent predicate.
- **Values.** A value defined under a predicate keeps its earlier value in
  the other lanes, through pand/pandn/por.
- **Must be unconditional.** Stores, the increment and the reduction.
- **Loads in an arm.** Allowed only when the arms that read that element
  cover every path, or the loop reads it unconditionally somewhere; it might
  not be there otherwise.
- **Covered.** max, min, abs, clamp, `(i & 1) ? .. : ..`, and counting with
  if/else.

Variables local to the body are values like temps.  Invariant scalar
arithmetic the body recomputes, such as `a[row]`'s address, is cloned in
front of the loop, with equal expressions shared.

The loop gets, in front of it, `r = __tcc_vloop#k(i, bound, bases...,
invariants...)`, followed by `[acc OP= (int)r;] i = r [>> 32]` (and the exit
test for a bottom-tested loop).  The x86_64 call emitter expands that call in
place into an SSE2 loop over the whole vectors of `[i, bound)`, so the scalar
loop runs only the remainder:

- **Set-up and checks.** A store must not overlap any other access of the
  loop, except the same element in the same iteration, or the same array d
  elements apart when that is safe in lanes: a read ahead before the write,
  or |d| >= lanes. Every other pair is checked at run time, and the vector
  loop is skipped when the ranges meet.
- **Registers.** The vectorizer assigns xmm registers. Invariant values are
  computed before the loop, and FP arguments are splatted in place in their
  argument registers. Bases stay in rdx/rcx/r8/r9; arguments beyond the
  registers are read from the stack. The call clobbers every caller-saved
  register, so nothing else is live in them.
- **Exact semantics.** int multiplication uses pmuludq (SSE2 has no
  pmulld). FP reductions are not vectorized, because reordering them needs
  -ffast-math. The vector loop makes no access the scalar loop would not.
- **Constants.** 16-byte constants come from a rip-relative pool.
- **Two groups per turn.** A body of up to 12 vector ops runs twice per
  loop turn, with the same registers (the core renames them), plus one
  group for an odd remainder: 8% faster on 1024-element loops.
- **Frame addresses.** Frame addresses share a base only within one frame
  object, because the frame layout moves objects relative to each other.

Tests: `929_vectorize_loops.c`, `930_vectorize_shapes.c` and
`931_vectorize_narrow.c`, `932_vectorize_select.c`,
`933_vectorize_fcmp.c`, `935_vectorize_widen.c`,
`936_vectorize_pointers.c` and `937_vectorize_distance.c`, which cover trip
counts around the vector width, overlapping pointers, each reduction,
float/double, conversions, stack invariants, body locals, char/short lanes,
if-conversion, FP compares with NaNs, a guarded load through a null
pointer, and a conditional store.
`TCC_DISABLE_PASS=ssa:vectorize` turns the pass off, and `TCC_VZ_DEBUG=1`
prints which loops it takes, or why it declines one.

matrix_mul with its k loop written out runs as fast as gcc -O2 (0.05 s vs
0.11 s scalar for 4M iterations).  The benchmark itself needs the full
unroller to remove the 4-trip k loop first.  Elsewhere in tests/benchmarks
only initialisation loops vectorize.

A host benchmark ran saxpy, an int dot product, an int add and a byte add
over 1024 elements, 200000 times. tcc took 0.04 s, gcc -O2 0.17 s, and tcc
without the pass 0.30 s.

Not done yet:
- conditional stores: never invented, since another thread may own the
  element;
#### Value ranges (2026-11-26)

`ssa:vrp` learned relations (`left <= right` makes `right - left >= 0`),
loop-phi induction (`i >= 0`) and the rewrites that use them: signed `/ 2^n`
and `% 2^n` of a non-negative value are a shift and a mask, sdiv_pow2's sign
bias of such a value disappears, `movsxd` of a non-negative index becomes the
ZEXT (now a real zero extension, `mov r32, r32`).  binary_search 1.66x ->
1.10x of gcc, dijkstra -11%, qsort -9%, matrix_mul -8%, sha -7%.  Shared with
ARM (-0.03% instructions over the QEMU corpus).  Details and limits:
[`docs/optimizations/value_range_analysis.md`](../optimizations/value_range_analysis.md).

### 5. Objects, linking, runtime

Done: ELF64 objects, and our own linker with PLT/GOT, PIE and `/lib64/ld-linux-x86-64.so.2`. The layout for Linux is in `tccelf_layout.c`.
