# TradeManager campaign checkpoint

Updated 2026-11-30. Evidence is separated from future acceptance criteria.
Current scope follows the specific reviewed handoff: collector integration,
then request/binding Draft for independent review, then separate manager wiring.
The broader campaign does not bypass that checkpoint or enable demo orders.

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

## Current independently reviewable slice

[Typed request/binding v1](typed-managed-open-request-binding.md) implements
canonical Market FOK/IOC request bytes, actual shared Python decoding and immutable
existing-journal payloads. The feature PR records exact final HEAD and both CI
run IDs; they must match that HEAD before review/merge. Local full Release CTest
passes 51/51; new native codec/factory/test use /W4 /WX. Newly discovered findings
and final evidence belong to that review, not an assumption of completion.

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

## Next measurable milestones, not implemented claims

1. Independent review of request/binding Draft. No auto-merge.
2. Separate private-manager PR: typed BUY/SELL -> authentic source -> validation ->
   durable preparation -> pre-barrier recollection -> one fake send -> evidence
   reconciliation -> restart with total order_send count 1. Rejection, partial
   IOC, timeout/exception, malformed result, lease/account/capability changes,
   incomplete history and pre/post-barrier crash cases remain mandatory.
3. Only after that Market milestone: execution policy expansion INSTANT ->
   REQUEST -> EXCHANGE through the same pipeline, with reviewed source-owned
   price/deviation/filling. RETURN needs residual-order semantics, not just enum support.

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
