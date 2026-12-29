# Stable object grants across graph edges (#1090)

**Decision: keep the offline diagnostic and synthetic fixture only.**
The [frozen Animal Well inventory](arm-inventory.md) has no cross-block
opportunity for this specialization. The normal combined header generated
before and after the study matched byte for byte. Consequently no gameplay
CPU or adjusted host delta is attributable to the candidate. No generated
application code, runtime switch or second dispatch path was added.

## Measuring the opportunity

Repeat [combined generation](arm-native.md) with the same image, 16,000
ranked blocks, supplemental shapes and disjoint trace ending at 1821.
The generator prints an aggregate line before writing its private header.

```
ARM_GRAPH_OBJECTS {"definitions": 220, "incoming": 3, "reusable": 0}
```

Across 12 graphs and 517 nodes, the first count groups ordinary,
non-indexed, non-stack operands by block, base register and last definition.
The second counts groups reading an incoming value before its first write.
The third counts incoming groups reachable from another use of the same
unchanged register along at least one legal edge. This search traverses
transparent nodes and loops. It ignores permissions and span size, so a
positive count alone would never authorize a memory access. All counts
are static. Repeated numerical addresses at a site do not establish that
the guest retained a pointer across a graph edge.

## Differential experiment

Only the synthetic transfer fixture requests specialized labels. Every
external root enters the ordinary label. At a candidate block, one
speculative grant covers the union of complete fused groups in adjacent
blocks, limited to 1 KiB in one allocation. The grant needs write rights
if any operand stores. A failed grant falls through before the first
guest instruction. The existing path retains precise faults, register
recovery, observable stores and guest order.

Only edges preserving the same base and grant reach a specialized label.
This applies separately to each arm of a join and to each backedge.
A clobber, including an implicit or partial write, ends reuse. The pointer
is local to the generated graph. It cannot survive a service, ownership
transfer, permission change or GPU publication. Every direct operand
retains the guest address and uses the existing Debug pointer comparison.

Build `native_graph_test` with `PS5_ARM_NATIVE_FIXTURE=ON` and run
`ctest -R '^cpu[.]native_graph' --repeat until-fail:2 --output-on-failure`.
Use `PS5_ARM_MEMORY_STATS=ON` for the independent validation counts.
Both repeated and alternating objects took **5 validations for 30 payloads**
versus 30 with the optimized control, a reduction of 83.33%. Each lap
performs two stores and four loads at offsets 8 and 16, then swaps the
base registers. The test checks budget cuts, cancellation, aliasing,
wrap, remapping, protection and fences against checked execution.
A denied second store leaves the first committed. The signed Release
fixture also passed the graph suite. Apple Clang emitted two stores and
four loads against one host base in the admitted sequence. Between them
the disassembly retained budget and cancellation checks without another
translation, epoch check or memory helper call.

## Timing the fixture

Use a fresh Release fixture build without memory counters or sampling.
Under the exclusive host benchmark lease run
`native_graph_test --benchmark-objects`. Each variant runs 200,003 laps
per trial. After four warmup pairs, 24 pairs alternate order. Each timing
includes dispatch and loop overhead and checks the resulting guest state
against the independent unfused path outside the timed interval.

| Base pattern | Control ns/access | Grant ns/access | Median paired saving ns/access | Faster pairs |
| --- | ---: | ---: | ---: | ---: |
| Repeated | 3.034 | 1.327 | 1.492 | 23/24 |
| Alternating | 1.768 | 0.695 | 1.018 | 23/24 |

The host lease excluded other cooperating benchmark processes. Background
compilation continued, with a one-minute load average of 24.22. Treat these
figures as synthetic observations under contention. The paired median
uses differences within each pair, so it can differ from the difference
between the two marginal medians. Neither pattern estimates gameplay savings.
