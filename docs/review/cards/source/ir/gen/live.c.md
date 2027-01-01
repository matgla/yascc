# source/ir/gen/live.c

## `tcc_ir_try_get_live_interval`

- hash: c672771f50
- status: draft
- report: none
- by: Antigravity, 2026-12-16
- kind: fact

**Says.**  Trivial bounds-checked lookup returning the `IRLiveInterval *` for `vreg`, or `NULL` when `ir` is null, `vreg` is negative, its type is unknown, or its position is out of bounds.

**Needs.**  none beyond the types

**Checked by.**  none

**Tried.**  `out/union_arr_sub_licm.c` (`same`, 13 of 19 lines ran; unreached lines are null/negative guard `65`, `VAR`/`PARAM` out-of-bounds guards `71, 75, 79`, `PARAM` lookup `80`, and `default` `82`).

**Open.**  none
