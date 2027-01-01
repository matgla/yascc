# yasc-facts-subflags: each group of yasc facts can be turned off alone

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [the plan](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

`-fyasc-facts` is one switch for all facts from declared types. When a program miscompiles, one cannot tell which fact did it.

## Steps

1. `-fno-yasc-facts=<group>` for no-escape (O1), fresh results (O2) and exclusive (O4); later groups add theirs.
2. Count with `TCC_YF_STATS` per group how often each fired on `examples/yasc`, and write the numbers in the plan.

## Done when

- With a group off, its `case_*` programs in `test_yasc_facts.py` compile as without facts, and the others do not change.
- `make test` passes; code compiled with `-ccompat` is identical.

## Visible tests

- `test_yasc_facts.py`, one run per group.

## Hidden tests

- None.

## Not in this task

- New facts.
