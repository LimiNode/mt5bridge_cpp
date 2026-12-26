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

[Draft #90](https://github.com/LimiNode/mt5bridge_cpp/pull/90), commit
`5296dc7ece48ec4dcaa6bdee23d111a3a1bf1260`, passed
[push](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50567372943) and
[PR](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50567378468) CI.

## 4. Priced execution and remaining orders

| Mode | FOK / IOC | RETURN | DEAL price and deviation | Evidence |
| --- | --- | --- | --- | --- |
| MARKET (2) | Symbol mask | No | Neither key present | Embedded fake |
| INSTANT (1) | Independent of mask | Yes | BUY ask / SELL bid and explicit points | Embedded fake |
| REQUEST (0) | Independent of mask | Yes | BUY ask / SELL bid and explicit points, including zero | Embedded fake |
| EXCHANGE (3) | Symbol mask | Yes | BUY ask / SELL bid, no deviation | Embedded fake |

The application selects the expected mode. The same symbol object is used
for two named capability reads around the tick. Both prices must be finite,
positive and ordered. No future ticks or ticks older than two seconds. A new
observation may confirm unchanged bid/ask at a nondecreasing timestamp.
A changed price cannot replace the original request. REQUOTE (10004) and
REJECT (10006) are distinct negative receipts; a new request always needs
an explicit new identity. No market data or order retry inside the barrier.

V4 inner DEAL adds binary64 bid/ask, tick milliseconds and optional deviation
in points. The existing journal still stores the full request and receipt.
V5 inner REMOVE / journal v10 references the preceding order, immutable result
revision, position identity, direction, confirmed amount and remaining book.
It reuses the same factory, admission, transport and recovery; only the
verified order ticket is sent. Partial RETURN requires a result-bound order
and deal, fresh order evidence in **one** of active/history and exact deal
quantities. B3 opening provenance is unchanged. The final fill frontier
(including late fills during REMOVE) is committed before the cancellation;
a restart between the two transitions cannot repeat either broker command.

The first replay test lost the REQUOTE code after restart. The session now
decodes the existing JSON receipt, verifies the request echo and tickets and
retains the original code. A second regression exposed a rejected REMOVE
being misclassified as foreign exposure: replay now compares the still-live
order with its parent and retains its exact remaining quantity. Both tests
run in fresh Windows processes, including replays with no sends.

[Draft #91](https://github.com/LimiNode/mt5bridge_cpp/pull/91), commit
`83268878531974de438ee557ae0b1662691bb2eb`, passed
[push](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50569857011) and
[PR](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50569864070) CI.

## 5. Installed application interface

[V1 SDK](managed-trade-manager.md) adds one optional function table, a
DLL-owned worker and bounded, copied host-thread events. Startup recovers;
only explicit commands enter the existing session path. Shutdown joins
outside the runtime lifecycle lock. The Python adapter mirrors the PODs.
The installed example reproduces the section 3 trace with no private
headers. Two processes contend on the same real Windows lease.

Regression history: the initial C API allowed stop during shutdown to
return before transport completion, and repeated initialization waited
for an active Python call. Tests now exercise both interleavings against
the installed DLL. A refused second trade also used to suppress ongoing
observation of the first. Command status and retained trade status now
have separate fields, including after a late fill.

[Draft #92](https://github.com/LimiNode/mt5bridge_cpp/pull/92), commit
`e2c15436bacc23e1e73849af1adc8b5a7cba669d`, passed
[push](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50572656032) and
[PR](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50572661903) CI:
4/4 including 55/55 Windows tests for each run. The same checks on #88–90
ran 52 tests per workflow and #91 ran 54.

## 6. Qualification and reproduction

The [installed example](../examples/managed_trade_example.cpp) printed
the following identities from the file-backed broker (separate child processes).
The ticket column is the current position ticket, not the deal ticket.

| Action | Trade/op | Order/deal | Position identifier / ticket | Open nanolots | Calls |
| --- | --- | --- | --- | ---: | ---: |
| OPEN | 7/1 | 7010/7011 | 7010 / 7110 | 30000000 | 1 |
| CLOSE | 7/2 | 7020/7021 | 7010 / 7110 | 20000000 | 2 |
| restart, repeat 7/2 | 7/2 | 7020/7021 | 7010 / 7110 | 20000000 | 2 |
| CLOSE | 7/3 | 7030/7031 | 7010 / absent | 0 | 3 |
| restart, next OPEN | 8/1 | 7040/7041 | 7040 / 7140 | 10000000 | 4 |

No new ownership database was added. The immutable request records the grid,
price policy, observed quote and, where relevant, the position target or
RETURN source. The existing journal retains the terminal partial bit because
the same execution amount can have an active or cancelled remainder. CLOSE
stores its exact consumed deal set because a scalar cannot detect ticket
substitution. B3A facts and B3C allocation files retain the opening lineage.
Worker handles, events, callbacks, proofs and admission permits never persist.

Qualification findings and reproducible checks:

- `managed_session_test.py evidence`: a 0.03 deal with an unexplained 0.04
  position previously produced FILLED. The owner now checks the same
  order, position and deal facts before B3 publication and during replay.
  Missing type/entry, a foreign order symbol or a changed filling policy
  cannot authorize a reduction. Process-stop tests interrupt a split fill
  after one fact, B3C prepare and B3C publish. The first fault-injection
  attempt completed normally because only the journal compiled the hook;
  the owner target now includes it in test builds only. The driver requires
  child exit 73, recovers with reversed history and proves a single OPEN.
- A correct-checksum v7 with an inner nanolot binding was accepted after
  stripping the v8 terminal field. V7 now reads only whole-lot typed OPEN
  or untouched opaque requests. Corrupt units, unknown versions and invalid
  exit quantities fail restart. The positive v7 whole-lot fixture survives
  replay. An old operation does not confer V1 CLOSE authority.
- A nested namedtuple receipt with MT5 defaults survives restart. Previously
  an unexpected nonzero position in an OPEN echo could pass validation.
  The new regression failed in isolation and in the in-flight full run
  (55/56) on the prior DLL. Typed input now requires exact transmitted
  fields and only known zero/empty defaults in the rest of the echo. A
  pre-barrier CLOSE/CANCEL no longer inherits the previous receipt code.
- The production DLL built with testing off preserves 45 old export names
  and adds only `mt5bridge_manager_api_v1`. Build the archived #87
  `mt5bridge_owned_runtime_smoke` target against its original headers,
  select its dependency-free `tests/fake_lifecycle_module` and pass the new
  DLL path. The same binary passed against both DLLs. No test hooks are
  required to run the installed application.

### Independent review and corrective evidence

The first integration candidate, 768b9d1, passed 56/56 in each of
[#93 push](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50574033233),
[#93 PR](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50574038867),
[#94 push](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50574072526)
and [#94 PR](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50574078908).
These runs predate the following additional tests:

- The reviewer reproduced a stale 0.01-lot OPEN after a rejected REMOVE
  and two subsequent fills of its RETURN order. The same issue affected
  reductions. Recovery now reconciles the bound parent independently of
  the retained refusal, then replays the full chain. The cancellation
  matrix checks both directions, duplicate commands and a subsequent
  trade. The SDK also observes the later deals without a new command.
  The formal model tracks the outstanding exit after a refusal separately
  from pending entry volume; neither observation grants another send.
- After a terminal partial IOC, replacing the cancelled order history
  with FILLED while keeping the original partial deals allowed an extra
  CLOSE. The new OPEN and CLOSE cases require conflict on both recovery
  and attempted reduction, retaining total call counts of 1 and 2.
- During a slow transport the installed application previously saw only
  the prior snapshot. DISPATCHING now exposes the committed barrier but
  no outcome. Destroying the manager in a global callback also used to
  invoke the detached operation handler. The host now invalidates its
  handle before returning to the pump. The initial strict build of the
  new assertion failed on a signed/unsigned comparison (C4389); its test
  now compares the V1 flag with an unsigned value.
- A prior rejected OPEN used to be skipped on recovery while a different
  trade was active. Changing the retained receipt from REJECT to DONE
  with a valid record checksum incorrectly returned the newer FILLED
  snapshot. Even inactive refusals now go through receipt validation.
  Restoring the original record recovers the newer trade without a send.

### Second review

The intermediate df01ed4 passed local Release 56/56, native runtime-off
36/36, strict production and the previous-consumer check. Its #93
[push](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50576556093)
and [PR](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50576560844)
and #94 [push](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50576563519)
and [PR](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50576566651)
passed all four jobs and 56 tests each. The independent recheck confirmed
the previous fixes but put that revision on hold:

- A blocked second OPEN inherited CANCELLED or REJECTED, and a duplicate
  could report a later CLOSE. Installed SDK tests now distinguish both
  identities and their outcomes. Recovery prefers the active trade, else
  the greatest terminal key; the reverse-ID case is in journal_formats.
- With LONGONLY, BUY succeeded but the offsetting SELL could not close.
  The shared direction check now distinguishes a new entry from a verified
  exit or REMOVE. Both directions, CLOSEONLY, disabled modes and a change
  before admission are exercised. With a 0.02 minimum, a voluntary 0.02
  reduction of 0.03 previously stranded 0.01; now it fails before creation
  and a full 0.03 exit is possible.
- Delaying an account probe allowed a stale price to reach the broker.
  The last confirming tick (2 s) and collection age (1 s) are now checked
  after the probe before admission and at the final Python call. Expiry
  means blocked before the barrier, unresolved afterwards. All delay
  regressions require zero calls even after duplicate input and restart.
- An unconfirmed REMOVE could hide later executions. The observation
  loop now recognizes its exact RETURN parent without extending admission.
  Two late fills update the OPEN or CLOSE frontier even on a missing
  response. The REMOVE stays unresolved and blocks further operations.
  The cancellation matrix, installed worker test and lifecycle model
  separate pending exits from pending entries and from cancellation status.

The 04448f2 follow-up passed the original four reproductions, local
56/56 and native 36/36. Its #93
[push](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50578101317)
and [PR](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50578105414)
and #94 [push](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50578107026)
and [PR](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50578110537)
passed all four jobs and 56 tests each. A subsequent review reproduced
loss of 0.02 pending on restart **before** the REMOVE barrier. The recovery
test now interrupts REMOVE revisions 1–8, changes the current ticket or
delays admission. Both entry and exit fills must progress in spite of a
blocked REMOVE. The installed worker independently observes the two later
fills, retaining the zero barrier flag and exactly one OPEN call. This is
an observation-only exception for the bound parent, never a new permit.

### External review — long-lived RETURN (#94)

The [push](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50579047096)
and [PR](https://github.com/LimiNode/mt5bridge_cpp/actions/runs/50579050818)
checks on 966d805 passed 56/56 but the fake ignored history bounds. With
time-filtered history and a deterministic clock the original Exchange
RETURN 0.03 stayed at 0.01 executed / 0.02 pending after fills on days 2
and 5, even after restart. A separate day-2 REMOVE returned 10009 but
stayed reconciling. A native check also rejected a terminal order just
1 ms past the original upper bound in a complete 48-hour sample.

- Keep the order setup and result deal inside the original journal interval.
  For the bound RETURN, collect both histories from the original start
  through at least the current observation, including after recovery.
  Extend only the working order predicate and that order's subsequent
  fills, not the result anchor, baseline, request, lease or dispatch permit.
  The original IOC cutoff still applies.
- A new opening fact requires complete coverage through the later of
  the original end and that deal's timestamp. Retain the original receipt
  across polls and restarts. Validate the entire prior execution set before
  writing new facts: substituting a previously settled ticket used to leave
  extra files even on refusal. Reject a deal after the terminal order time,
  even by 1 ms. No durable version or ABI change.
- Windows fake cases cover OPEN and CLOSE at days 2 and 32, REMOVE on day 3
  (including a racing fill), and parent fills on days 5 and 32 after a
  refused, uncertain or pre-barrier blocked REMOVE. Replay, duplicates and
  observation add no sends. Interruptions after a late fact, preparation
  and publication must recover the same prefix. The installed SDK worker
  also observes two fills of an aged journal without an application command.
- Local Windows Release: 56/56 including the session, evidence, execution,
  cancellation and installed SDK tests; runtime-off 36/36. Both tests-off
  builds passed with `/W4 /WX /EHsc`. The 46 production DLL exports match
  the reviewed candidate and the unchanged #87 executable still runs.
  The new regression also checks refusal without writes if a settled
  opening receipt is missing despite complete broker history.

## Remaining qualification

- Isolated ownership does not imply exclusion of external traders. All
  cooperating writers must share a stable journal/lease directory. Mixed
  ownership, INOUT, unauditable history and ambiguous identity stay blocked.
- A missing result or missing result-bound identities cannot authorize
  settlement, a guessed cancellation target or a resend.
- No terminal confirmation. No running terminal or installed MetaTrader5
  module in the selected Python 3.11 environment during this checkpoint.
  Fake evidence does not establish permissions, availability or latency at
  a broker. No live/demo trades, credentials or account switches.
- A [bounded smoke harness](../examples/managed_demo_smoke.py) defaults to
  inspection. Its opt-in mode was tested only with the fake: one 0.01-lot
  pair, no second run on the same journal, no unexpected close on timeout.
- All four execution rows above are fake-only. Broker-specific execution,
  session hours, quote age and actual terminal latency remain unverified.
  The long-lived RETURN corrective needs independent review and separate
  merge authorization. At this checkpoint an order-only response without
  the result-bound deal remained unresolved.

### Post-campaign SDK qualification (stacked drafts)

The [current guide](managed-trade-manager.md) describes the subsequent
order-first OPEN scope. The receipt is never retrofitted with a deal.
Journal v11 admits separate observation evidence for a validated order,
including late execution or terminal zero. No pre-fill cancellation,
repeated send, or new public C layout is implied. Typed C++ IDs and exact
lot quantities use the same V1 pipeline. These checks use the fake broker;
they are not terminal trading qualification.
