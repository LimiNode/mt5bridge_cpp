# TradeManager campaign checkpoint

Updated 2026-12-20. The integration branch is `integration/bounded-trade-manager`.
Dependent drafts qualify one isolated symbol and one active TradeId per account.
They are review checkpoints, not automatic permission to merge or trade.

## Completed baseline

- #85 typed supplied-value validator: merged `bf91020f73e93387f0f3ebe5679f2a7af0923b95`.
- #86 collector corrective reviewed at `4effcef6c86f7b6db9d57d1819894b7ab5ee3250`.
- #86 guarded merge: `61e7cd906684ecee117bc2db76c0dc46fe65eeb2`, ancestry verified.
- Post-merge [CI 46373443806](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/46373443806):
  all four jobs success, Windows Release CTest 50/50. Local post-merge 50/50 too.
- Existing public ABI remains unchanged; baseline production DLL has 45 C exports.
- Reuse map: #85 validation/B2 -> #86 source -> private request factory -> existing
  OperationJournal/Windows store/lease -> existing admission/one-shot/Python
  transport -> existing reconciliation/owner. No parallel execution engine.

## Accepted request binding

[Typed request/binding v1](typed-managed-open-request-binding.md) implements
canonical Market FOK/IOC request bytes, actual shared Python decoding and immutable
existing-journal payloads. #87 merged reviewed `eebed4a9acc71d7499028219980fb81014cbbd75`
as `df48820ea7dae624e2d170516c4bf07864a8e907` (both parents verified).
[Push](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/46413250785),
[PR](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/46413259080) and
[post-merge](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50561388787)
each passed four jobs and Windows Release CTest 51/51. Journal v7 explicitly
tags typed requests. Versions 1-6 remain opaque; the raw manager cannot acquire
typed submission authority. The 45 exported C names are the compatibility baseline.

The final full run passed 51/51. An earlier full run had one transient failure
in the existing realtime multiplicity test (duplicate `[7,8,9]` delivery); it
passed on the subsequent full run without realtime code/test changes. The new
typed suite passed in both runs. Production `BUILD_TESTING=OFF` was rebuilt and
its 45 C exports exactly match the unchanged public C declarations. The separate
runtime-OFF journal/validator build also passes global `/W4 /WX /EHsc`.

Finding ledger:

| Finding / acceptance | Evidence / disposition |
| --- | --- |
| #86 cross-directory equal-token freshness P2 | Fixed by namespace capture in reviewed `9ca4500`, merged through #86; true source namespace positive controls retained |
| Pre-result raw CAS previously allowed request replacement | Typed branch now rejects byte replacement from revision 1; structural-valid alternate tuple regressions |
| Baseline-only recovery rebase must remain legal | Native file-store test exercises normal OperationJournal rebase without changing request/predicates |
| Typed decode must not restore factory/send capability | Distinct historical POD and sealed factory type; post-barrier reconcile-only and actual barrier rejects new permit |
| Internal audit: raw CAS could revive a terminal typed record or rewind dispatching without changing payload | Terminal-revival regression reproduced before fix; typed-only state-machine/fencing guard now rejects both, preserves durable frontier and legal result progression |
| Reused B2 header under Windows macro environment | Native codec defines NOMINMAX before SDK includes; exact numeric algorithm unchanged |

## Campaign acceptance gates

| Slice | Required observation |
| --- | --- |
| 1. Market | One preparation, fresh account/lease and policy before admission, real embedded Python, authoritative history. Process death after barrier permits zero sends, never a retry. Once entered, exactly one call per OperationId survives restart. |
| 2. Quantity | Versioned exact units from intent through every deal and replay. Whole-lot legacy bytes retain their interpretation. Distinguish exposure, unfilled request and active remainder. |
| 3. Ownership and CLOSE | Durable source set plus fresh position/history, no external residue. BUY/SELL 0.03 -> close 0.01 -> restart -> close 0.02 -> next trade. Keep POSITION_IDENTIFIER distinct from the current ticket. |
| 4. Execution | INSTANT, REQUEST, EXCHANGE using the same admission path. Quote freshness, points, filling, RETURN remainder/cancellation and restart. |
| 5. SDK | Installed C++17 consumer through Client, old consumer with new DLL, bounded host-thread events/GAP, stop and recovery. |
| 6. Qualification | Release, strict native/production, formal models, fault and concurrency matrix, independent review. Demo evidence is separate from all fake results. |

Two proposed notes used 0045. Keep [#78](https://github.com/LimiNode/mt5bridge_cpp/pull/78)
as the dated readiness inventory (0045), retain the existing [0046](adr/0046-managed-open-restart-reconciliation.md),
and use 0047 for the ownership decision derived from [#82](https://github.com/LimiNode/mt5bridge_cpp/pull/82).
The inventory predates the owner loop, collector and typed binding; it is not
a statement that these are still missing. A B3D proof attests an allocation,
not exclusive current ownership or permission to close. Both source PRs remain
separate; no historical proposal overrides a current test or durable contract.

## 1. Typed Market session

The private session holds the account lease, enters the existing owner loop,
creates exactly one queued factory record, and lets the owner complete its
preparation. Two accepted graph samples, the rebased descriptor, a fresh
collector read and the shared Python decoder precede the durable barrier.
The factory never runs inside an already held Python lane. The final dispatch
frame retains no Python objects afterwards. No raw send entry point was added.

The file-backed fake records requests before any result. The process test
interrupts revisions 1–6 (blocked preparation), 7–8 (non-resendable, zero
calls), fake entry (one call without a result) and 9–12 (result through
settlement). Restart observes but never sends. Without result-bound identities
the outcome remains unresolved, even if a similar trade appears in history.
The scenario also changes account, lease, permissions, filling, grid and
exposure between preparation and admission. No real terminal is used.

[Draft #88](https://github.com/LimiNode/mt5bridge_cpp/pull/88) at
`0348199dd129d61c5239c3d9a1543b63ddca9fae` passed
[push](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50563445798) and
[PR](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50563452068) CI.

## 2. Exact quantities

The immutable MT5TOPEN version/domain pair 1/1 keeps whole lots. Pair 2/2 uses
integer nanolots (1 lot = 1,000,000,000). Descriptor, operation, owner and
snapshot quantities are in the bound domain. A step at scale S is worth
step_units × 10^(9−S) nanolots. No rounding to step or multiplication of a
binary64 aggregate: B2 checks each ticket's unique grid value before addition.
An old operation is replayed with its own grid even when the symbol step changes.

Journal v8 adds one terminal-remainder bit for typed records; opaque writes
remain v7 and v1–7 readers default the bit to false. An IOC remains partial
with its execution retained when a cancelled historical order, its exact
unexecuted volume and the complete active book prove no outstanding remainder.
An incomplete fill history is still observation-only. The fake separately
exercises a late second fill and terminal partial IOC across process restarts.
The first strict test compile exposed the Windows max macro after Python.h;
the B2 numeric_limits calls now use macro-safe spelling.
An initial validator run rejected the legacy positive control 9007199254740994
whole lots because a new check scaled it into nanolots. V1 now keeps its
original whole-lot round trip, with the old boundary regression unchanged.

[Draft #89](https://github.com/LimiNode/mt5bridge_cpp/pull/89), commit
`bdb73f39efbe3c7db7f997f6f2a136d34e4a4a88`, passed
[push](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50565022706) and
[PR](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50565032013) CI.

## 3. Isolated ownership and consumption

[ADR-0047](adr/0047-managed-opening-ownership-authority.md) defines the durable
boundary. The verified OPEN is published through existing B3A–D components.
The session makes reductions with an immutable v3 inner request; the v9 outer
record adds cumulative exit details. Recovery replays the complete trade chain
and rechecks current broker observations. An early negative test reproduced a
CLOSE after an account's step changed from 0.01 to 0.001. The new intent now
requires the original grid, margin and account mode; historical reads keep
the original grid. The same test now records zero CLOSE calls.

Observed fake trace (nanolots, BUY/SELL × isolated hedging/netting):

| Trade / operation | Result | Open | Total sends |
| --- | --- | ---: | ---: |
| 7 / 1 OPEN | filled | 30000000 | 1 |
| 7 / 2 CLOSE | filled | 20000000 | 2 |
| restart, duplicate 7 / 2 | unchanged | 20000000 | 2 |
| 7 / 3 CLOSE | closed | 0 | 3 |
| 8 / 1 OPEN | filled | 10000000 | 4 |

A deal substitution preserving the total, a missing fact/allocation, extra
history, an INOUT, mixed positions and unexplained external size changes all
block further sends. Tests run without connecting to a real MT5 instance.

## Real-trading blockers / gap assessment

| Gap | Minimal controlled demo OPEN | Mature manager |
| --- | --- | --- |
| Fractional managed quantity | Blocker for a <=0.01-lot demo: current one unit = one lot throughout owner/journal/settlement; needs versioned domain, partial settlement and replay, not a serializer coefficient |
| Real terminal behavior/latency | Blocker: fake-only tests do not establish execution/filling, permissions, scan latency or broker results |
| Netting/existing exposure | Current initial policy requires empty requested-symbol books; no pure-OPEN guarantee against external trades; later ownership/allocation review needed |
| Rejection/partial/requote/timeout | Typed end-to-end evidence/recovery still required; never silently retry an uncertain submit |
| Verified CLOSE lifecycle | Required before unattended demo round trip; current work does not activate CLOSE/INOUT/B3E |
| Public/user-facing TradeManager | Not present; private assembly is not an application-ready facade. Separate API/lifetime/scheduling review required without silent ABI changes |

No live/demo orders, credentials, account switching or terminal diagnostics were
performed. No demo readiness is claimed. OPEN/CLOSE, fractional volumes, public
facade and full fault campaign are future work gated by their reviewed contracts.
