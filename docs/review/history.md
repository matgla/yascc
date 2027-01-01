# What the review found, December 2026

A summary of 63 run reports (2026-12-06 to 2026-12-16) and of the 7,375 cards they left. Both were deleted on 2027-01-01;
they are in git: `git show e4dedc88:docs/review/local/<time>.md`, `git show e4dedc88:docs/review/cards/<source path>.md`.

## Result

- 7,375 cards were written for about 9,200 functions, nearly all by local and cloud models. One card was read a second time and is `ok`.
- The cards name 1,022 bug reports. All of them are closed; most were fixed in #31.
- On 2027-01-01, 5,584 cards still fitted their function, 1,407 described a body that had changed, and 384 named a report that was closed.
  All were deleted, so every function is `todo` again. A new review starts from an empty list; an old card can be read in git.

## Where the bugs were

| part | reports named by its cards |
|---|--:|
| frontend (`source/frontend/gen`) | 396 |
| backends (`source/backend/arch`) | 128 |
| SSA optimizer (`source/opt/ssa`) | 102 |
| `-Wlifetime` (`source/ir/lifetime.c`) | 59 |
| preprocessor (`tccpp.c`) | 47 |
| assembler (`tccasm.c`) | 38 |
| late passes (`source/opt/late`) | 36 |
| passes before SSA | 20 |
| everything else | 196 |

Going by the names of the reports, the most frequent subjects were: diagnostics that accept too much or too little, widths and signs of
narrow values, NaN and floating point, operands of the assembler, addresses and aliases, and a way into or out of a block that nobody
counted. The eight questions in the [README](README.md#what-has-to-be-shown) cover them.

## What the method cannot reach

The judge compiles C with `armv8m-yasc -ccompat` and counts the lines that ran. So no program could show a mistake in:

- the runtime in `lib/` (its lines are not counted) and A32 routines that are not linked;
- the x86_64 backend;
- code that needs the yasc dialect, such as `-fyasc-facts`;
- error recovery, which runs only when a compile fails;
- paths for a parser without IR, and functions without a caller. `fcmp_cmp_implies` in `source/opt/util/cond_util.c` is still one: only a
  unit test calls it.

A card for such a function rests on reading alone.

## What was wrong with the cards

About 200 times a pack was sent back as incomplete, and 36 reports were rejected. The reasons, most useful first:

1. A line under "Checked by" does not test the condition it stands for. It is near the check, or it computes the value that is checked.
2. The programs ran the function but only its easy paths; the conditions that decide were not tried.
3. A program printed something wrong and no report explained it.
4. A report described a bug that was filed already, or a behaviour that C allows.
