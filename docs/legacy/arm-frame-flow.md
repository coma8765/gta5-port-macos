# CPU path through a gameplay frame

> **Earlier frame trace.** The diagram follows the measured scheduling
> configuration. Trace current selection, dispatch and presentation in the
> [shared session](../architecture/README.md#from-selection-to-display).

See [launch policy](arm-native.md). Generated primary launches always enable ARM native execution and the combined runtime. The live launcher prepares the image under
a finite limit. The diagrams below describe the admitted path at GPU lag one.
Labels in parentheses name the measured fields in [the outer clock](../../tools/arm_outer_clock.py).

## Frame on the host

```mermaid
flowchart TD
    A[Resume guest on host worker] --> B[Execute and dispatch · cpu_upper]
    B -->|import| S[Host service body · handler]
    S --> B
    B -->|wait| W[Park worker and release engine]
    W -->|runnable| A
    B -->|submission| C[Draw state and inputs · capture]
    C --> D[Send work to Metal · publication]
    D --> G[GPU execution]
    D -->|deferred| A
    B -->|pending GPU write| J[Join prior work · wait_host]
    G --> J
    J -->|resume interrupted operation| B
    D -->|final drain| J
```

Add CPU, handlers, capture, publication and residual wait to get adjusted
host time. Only calibrated GPU execution during a blocked wait is excluded.
The last return drains two submissions. A GPU wait can occur during a guest
access. The legacy engine timer includes nested work and cannot replace
the CPU interval in this sum.

## CPU runtime

```mermaid
flowchart TD
    T[Runnable guest] --> Q{Admitted?}
    Q -->|finite or declined| C[Checked adapter]
    Q -->|yes| N[Native owner · registers, flags, PC, TLS]
    N --> A[Compiled ARM graph]
    A -->|verified edge| A
    A -->|new target| L{Native table or verified bridge?}
    L -->|hit| A
    L -->|miss| F[Checked instruction]
    A -->|refusal| F
    F -->|refill| F
    F -->|unhandled| R[Reference assist]
    R --> N
    F -->|retired| N
    A -->|import or wait| H[Service or scheduler]
    H -->|resume| N
    H -->|switch| T
    C --> I[Ordinary guarded block or checked instruction]
    I --> H
```

A parked guest keeps its host worker. Engine ownership remains serialized.
The CPU interval includes dispatch, guard and fallback costs. FEX attempts
can retire zero instructions. The entry share is a count fraction.

## Guest memory

```mermaid
flowchart TD
    E[Effective address] --> R{Reusable range or fixed read page?}
    R -->|yes| H[Host backing plus offset]
    R -->|no| V[Check span, access, generation and fences]
    V -->|allowed| H
    H --> M[ARM load or store using live bytes]
    M --> A[Continue graph]
    V -->|span declined| O[Retry original operations in order]
    O -->|individual access allowed| H
    O -->|refused| X[Exit at precise instruction]
    X -->|pending writes| J[Complete GPU dependency and retry]
    X -->|other| C[Checked fallback or guest fault]
```

Frame and data proofs have a bounded range and lifetime. A fixed read grant
never permits a store. Service reads use their own checked span or copy.
Normal timing includes access costs in the caller. Separate validation
probes require a diagnostic build.

## Service calls

```mermaid
flowchart TD
    A[Import] --> B{Eligible sinf or cosf?}
    B -->|yes| G[Check CALL, PLT, binding, TLS, stack and return]
    G -->|valid| S[Scalar helper · handler]
    S --> R{Direct return?}
    R -->|yes| N[Continue compiled caller]
    R -->|pending RET| P[Complete checked return once]
    B -->|no| D[Dispatch dynamic import]
    G -->|declined| D
    D --> H[Host callback · handler]
    H -->|ready| P
    H -->|blocked| W[Park until actual wakeup]
    W --> P
    P --> N
```

The handler interval includes scalar payloads. Guard and return work outside
that scope stays in CPU. Detailed ARM_SERVICE records cover dynamic imports.
Their guard, register and return intervals overlap other clocks and cannot
be added to frame totals.
