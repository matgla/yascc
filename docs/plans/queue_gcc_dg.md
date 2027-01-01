# Queue: open alarms of the IR checks on gcc.dg

`scripts/ir_check.py -O 2 -n 40 <gcc testsuite>/gcc.dg`. The full run over 7,573 files is from 2026-12-02. On 2027-01-01 the 65 files it had
named were run again, and only what still gives an alarm is left here; the task [ir-check-dg-rerun](../tasks/ir-check-dg-rerun.md) repeats the
full run. How to read a report: [../ir_checks.md](../ir_checks.md). The result of a row is a report in `docs/bugs/`, a fix of the tool, or a
line in `tests/formal/ir_check_known.txt`.

In all rows but the last, the verifier (V3) says that nothing defines the value that is read.

| pass | file | function | message | task |
|---|---|---|---|---|
| `ssa:fold` | pr102478.c | `foo` | phi T3 reads T4 from block 1 | [ir-check-fold-phi](../tasks/ir-check-fold-phi.md) |
| `ssa:fold` | pr125579.c | `c` | phi T2 reads T5 from block 1 | [ir-check-fold-phi](../tasks/ir-check-fold-phi.md) |
| `ssa:fold` | pr49069.c | `foo` | phi T5 reads T6 from block 6 | [ir-check-fold-phi](../tasks/ir-check-fold-phi.md) |
| `ssa:fold` | pr56494.c | `foo` | phi T11 reads T12 from block 1 | [ir-check-fold-phi](../tasks/ir-check-fold-phi.md) |
| `ssa:fold` | pr68513.c | `fn14` | phi T6 reads T10 from block 5 | [ir-check-fold-phi](../tasks/ir-check-fold-phi.md) |
| `ssa:fold` | torture/pr103458.c | `foo` | phi T5 reads T9 from block 11 | [ir-check-fold-phi](../tasks/ir-check-fold-phi.md) |
| `ssa:fold` | torture/pr92328.c | `ja` | phi T7 reads T14 from block 4 | [ir-check-fold-phi](../tasks/ir-check-fold-phi.md) |
| `ssa:fold` | tree-ssa/pr107273-2.c | `main` | phi T17 reads T24 from block 7 | [ir-check-fold-phi](../tasks/ir-check-fold-phi.md) |
| `ssa:phi_simplify` | tree-ssa/split-path-4.c | `powi_cost` | CMP at 0 reads T9, ADD at 10 reads T8 | [ir-check-phi-simplify](../tasks/ir-check-phi-simplify.md) |
| `ssa:phi_simplify` | vect/bb-slp-63.c | `h` | OR at 10 reads T8, STORE at 16 reads T7 | [ir-check-phi-simplify](../tasks/ir-check-phi-simplify.md) |
| `ssa:phi_simplify` | ipa/ipa-sra-30.c | `kill` | ADD at 11 reads T7 | [ir-check-phi-simplify](../tasks/ir-check-phi-simplify.md) |
| `ssa:phi_simplify` | ipa/ipa-sra-31.c | `kill` | ADD at 11 reads T7 | [ir-check-phi-simplify](../tasks/ir-check-phi-simplify.md) |
| `ssa:phi_simplify` | tree-ssa/ssa-pre-18.c | `bar` | RETURNVALUE at 9 reads T6 | [ir-check-phi-simplify](../tasks/ir-check-phi-simplify.md) |
| `ssa:fold` | darwin-sections.c | `foo` | `irexec`: returns 0x10a, was 0x109 | [ir-check-section-anchors](../tasks/ir-check-section-anchors.md) |

Explained, and still reported:

- `pr104389.c` and `pr95115.c`, `ssa:bitop_const_fold`: the sign of a NaN changes, which C allows.
- `torture/pr124742-1.c`, `tail_recursion`: the file defines a `memset` that calls itself, and the interpreter runs the C library's.
