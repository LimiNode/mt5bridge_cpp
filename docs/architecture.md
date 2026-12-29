# Architecture and modernization baseline

## Current shape

The project builds one Windows x64 shared library, `mt5_bridge.dll`. The DLL
embeds CPython, imports `MetaTrader5`, validates a small request object, calls a
named operation, and returns UTF-8 JSON or typed POD observations. C++
applications use the lightweight `mt5bridge::Client` facade (or the plain C
ABI); the Python binding uses ctypes.

The boundary is deliberately narrower than the implementation:

```text
consumer (C++ / ctypes)
        |  mt5bridge::Client or C ABI: UTF-8 JSON + POD snapshots
mt5_bridge.dll
        |  serialized lifecycle + GIL
request dispatcher
        |  Python objects
MetaTrader5 Python package -> terminal
```

The DLL does not expose STL, Jansson, Python objects, or third-party ownership.
This avoids allocator/CRT and ABI mismatches between a host and the DLL.
Because the implementation embeds CPython, a ctypes host must provide the same
Python major/minor runtime used to build the DLL (or use a packaged runtime).
The C ABI removes C++/JSON ABI coupling; it does not make CPython itself
version-independent.

## DLL-first contract

- `mt5bridge_initialize()` is idempotent and owns interpreter startup.
- `mt5bridge_eval_json()` accepts one JSON object and returns one allocated JSON
  string. The caller releases it with `mt5bridge_free()`.
- `mt5bridge_shutdown()` is idempotent, returns a status, and completes before
  unloading the DLL.
- ABI 8 is checked by both `mt5bridge::Client` and the ctypes adapter before
  use. The focused headers under `market/` and `trade/` assert POD sizes
  and field offsets. The optional Manager V1 table negotiates its own
  version and size. Neither the C++ Feed nor bar or repair state crosses C.
- Steady-state calls that touch Python are serialized. Runtime-call admission
  checks the lifecycle state under `g_mutex`, then releases that state mutex
  before taking the interpreter mutex and calling Python. An in-flight
  admission counter keeps the interpreter alive until the call completes;
  shutdown closes admission and waits for that counter to reach zero before
  finalization. `initialize()` and `shutdown()` are explicit lifecycle
  exceptions because they transition interpreter ownership while holding the
  lifecycle and interpreter mutexes. Diagnostics are thread-local and are
  valid until the next call on the same thread.
- Native callbacks run without the Python GIL or runtime mutex held. Exported
  operations catch C++ exceptions before returning through the C ABI.
- The C++ client resolves the requested DLL to an absolute path and uses
  `LoadLibraryExW` with restricted dependency search directories.
- `mt5bridge::Client` enforces one initialized owner per host executable; the
  plain C ABI remains a process-global singleton and must use one lifecycle
  coordinator.
- New transports (named pipe, worker process, or another host) may be added
  behind the same request/response contract; they must not leak Python types.

## What we reuse from neighboring projects

- **vnote/vnote:** root routing `AGENTS.md` plus scoped child guides. This keeps
  high-value rules visible while avoiding a giant prompt for every source file.
- **log-it-cpp:** minimal diffs, explicit include contracts, focused build/test
  checks, and conventional commit discipline.
- **DataFeedHub:** domain-oriented directories, umbrella/public entry points,
  explicit feature boundaries, fixed-width DTOs, and concise Doxygen contracts.
- **optionx_cpp:** narrow modules, RAII, deterministic lifecycle, and reuse of
  shared event/task abstractions when asynchronous work is introduced. For this
  synchronous bridge, do not add an event bus merely to imitate that project.
- **qwen3-tts-bridge-cpp:** persistent runtime ownership, a narrow engine
  boundary, dynamic-library packaging concerns, and a staged path for a native
  backend. The selected native Qwen DLL remains a future adapter here; the MT5
  DLL must stay the stable host-facing boundary.

The consumer target is `mt5bridge::client` (INTERFACE); the Python-free
`mt5bridge::journal` target contains the concrete durable store, while the
heavy runtime target is `mt5_bridge` and is optional via
`MT5BRIDGE_BUILD_RUNTIME=OFF`. This keeps `Python3::Python` a PRIVATE build
dependency of the DLL rather than a dependency of applications that only
consume the client or journal target.

## Public and private source layout

Principal entry points (not an exhaustive directory listing):

```text
include/
├── mt5bridge.hpp
└── mt5bridge/
    ├── abi.h
    ├── client.hpp
    ├── market.h
    ├── market.hpp
    ├── market/{common,ticks,rates,realtime}.h
    ├── market/{feed,bars,continuity}.hpp
    ├── trade.h
    ├── trade.hpp
    ├── trade/{common,account,symbol,order_check,orders,positions,deals,manager}.h
    ├── trade/{manager,manager_types}.hpp
    ├── reconciliation.hpp
    ├── reconciliation/{graph,engine,coordinator,worker,
    │                  environment_consistency}.hpp
    ├── dispatch.hpp
    └── dispatch/{journal,operation_journal,admission,file_journal_store,broker_reversal,
                  broker_reversal_reconciliation,operation_worker}.hpp

src/
├── bridge/{mt5_bridge,manager_api}.cpp
├── runtime/{call_admission.*,runtime_lane.*,python_ref.hpp}
├── market/{python_market,history,subscriptions}.cpp
├── trade/{managed_session,managed_worker,python_dispatch_transport}.cpp
└── dispatch/{file_journal_store,file_broker_allocation_store,
              file_managed_ownership_basis_store,
              file_managed_deal_settlement_store,one_shot_backend}.*
```

The public dispatch domain is exposed through `dispatch.hpp` and its focused
headers under `dispatch/`. The durable admission contract remains header-only;
the Python-free concrete journal, broker-envelope, ownership-basis, and
managed-deal-settlement stores are implemented by `src/dispatch/file_*.cpp` in
the separate `mt5bridge::journal` target. The private one-shot execution seam lives in
`src/dispatch/one_shot_backend.hpp/.cpp` and is built as
`mt5bridge::one_shot_backend`; the CPython-specific
`src/trade/python_dispatch_transport.hpp/.cpp` adapter is compiled only into
the DLL. The private logical managed-trade state lives in
`src/trade/managed_trade.hpp/.cpp` and is built as
`mt5bridge::managed_trade`; it has no broker or interpreter side effects.
CPython-backed components share the narrow private
`src/runtime/python_ref.hpp` ownership wrapper instead of defining local
reference-counting helpers.
None of these private seams is part of the consumer SDK.

The market C entry points live with the history buffers or the subscription
registry. Both use the same runtime gate and thread-local error channel as
the bridge. The poller alone advances publication credits. Both inclusive
passes use the same bounded page walk; only the forward pass seeds its walk
with the prior cursor bucket and can commit a new cursor. A partial pair
cannot publish. On shutdown the lifecycle owner closes admission, detaches
the poller under the mutex, joins outside it and drains active calls before
Python teardown. No additional event queue or interpreter was introduced.

A matched head is evidence for one reader only after its cursor has
caught up, including source rewrites. The C++ Feed additionally latches
unrepaired GAPs and checks group quality. TerminalBars compares repeated
terminal windows; TickContinuity is optional and its checkpoint belongs to
the application. Neither translates terminal clocks nor authorizes dispatch.
See [beta.1 measurements and open limits](beta1-qualification.md).

Everything below `include/mt5bridge*` is consumer-facing SDK/API. The source
under `src/` is implementation owned by native targets and must not be
included by applications. Private `.hpp` and `.cpp` files should live side by
side in the directory owning their responsibility; do not create a second
private include tree merely to mirror the public one. The bridge adapter is
kept separate from runtime, market, trade, and dispatch implementation so new
domain logic does not accumulate in the exported-entry translation unit.

Bulk market-data contracts and MT5 recovery behavior are specified separately
in [market-data-api.md](market-data-api.md) and [mt5-quirks.md](mt5-quirks.md).
The rate data-plane extension is immutable V1 (`Mt5RateCoverageV1` and
`mt5bridge_rate_buffer_coverage_v1`); strict C++ callers must opt into
`Client::query_rates_range()` when they need explicitly best-effort rows.
Trade identity, raw access, and reconciliation stages are specified in
[trade-api.md](trade-api.md) and [ADR-0004](adr/0004-trade-reconciliation.md).
The runtime-call admission and shutdown barrier are specified in
[ADR-0005](adr/0005-runtime-call-admission.md).
The private execution-lane scheduler is specified in
[ADR-0018](adr/0018-execution-lane-fairness.md): trade-critical calls receive
bounded priority over queued bulk market-data work without changing the public
ABI or preempting an in-flight Python operation.
The production account ownership primitive is specified in
[ADR-0019](adr/0019-production-account-lease.md): a Windows-exclusive
account lock and durable monotonic fencing epoch implement the existing
`SingleWriterLease` seam without adding a side-effecting public API.
The immutable post-dispatch evidence contract is specified in
[ADR-0020](adr/0020-durable-reconciliation-descriptor.md): dispatch admission
persists the reconciliation baseline and predicates before opening the
non-resendable barrier, and recovery rejects records that lack them.
The managed trade identity, close-obligation, scheduling, and exit-policy
boundaries are specified in [ADR-0006](adr/0006-managed-trade-lifecycle.md).
The read-only account-scoped evidence graph is specified in
[ADR-0007](adr/0007-observation-graph.md) and exposed by
`include/mt5bridge/reconciliation/graph.hpp`.
The observation-only predicate evaluator is specified in
[ADR-0008](adr/0008-observation-reconciliation.md) and exposed by
`include/mt5bridge/reconciliation/engine.hpp`.
The synchronous observation coordinator and pre-dispatch consistency gate are
specified in [ADR-0009](adr/0009-observation-coordinator.md) and exposed by
`include/mt5bridge/reconciliation/coordinator.hpp`.
The bounded cross-view environment policy is specified in
[ADR-0010](adr/0010-environment-consistency.md) and exposed by
`include/mt5bridge/reconciliation/environment_consistency.hpp`. It checks sequential
observation batches for account continuity, direct identity-link conflicts,
and a repeated stable evidence signature; it does not claim that MT5 supplied
an atomic snapshot.
The broker-only `DEAL_ENTRY_INOUT` integration boundary is specified in
[ADR-0030](adr/0030-durable-reversal-attribution-model.md) and exposed by
`include/mt5bridge/dispatch/broker_reversal_reconciliation.hpp`. It accepts
only same-graph, revision-ordered pre/post samples with complete history
windows, explicit positions/history ordering, and target absence-before/
presence-after evidence, plus exact volume-step proof; it then commits a durable broker
decomposition without assigning managed ownership or changing exposure.
The first managed ownership boundary is specified in
[ADR-0031](adr/0031-durable-managed-ownership-basis.md) and exposed by
`include/mt5bridge/dispatch/managed_ownership_basis.hpp`. Its composite-key
proof records a durable association between a settled close operation and a
durable broker envelope, while leaving per-deal volume attribution,
broker-volume conversion, and both broker legs unallocated.
The next quantitative boundary is specified by
[ADR-0032](adr/0032-per-deal-managed-settlement-proof.md): it must prove an
exact managed logical contribution for each `(OperationKey, DEAL_TICKET)`
without treating cumulative operation settlement as a per-deal cap or mapping
it to broker volume. The current bounded implementation persists immutable
deal facts and revision-pinned cumulative frontiers; owner-loop wiring and
broker-leg allocation remain separate. The exact decimal conversion boundary
is specified by [ADR-0033](adr/0033-exact-managed-broker-volume-mapping.md):
it binds existing managed and broker deal proofs with integer-only scale
conversion, but does not consume broker legs or allocate ownership.
The source-coherence admission boundary is specified by
[ADR-0034](adr/0034-managed-broker-volume-admission.md) and exposed by
`include/mt5bridge/dispatch/managed_broker_volume_admission.hpp`. It reloads
the immutable settlement, broker reversal, ownership basis, operation, and
broker-only envelope proofs and returns a canonical mapping only when they
match. Ordinary settlement lookup is committed-only; a fact in an unfinished
publication manifest is not evidence for this general admission until its
frontier marker is durable. ADR-0036 defines a separate owner-only staged
admission for an exact prepared target. This remains read-only: no leg
reservation, allocation policy, duplicate prevention, or managed exposure
mutation is implied.
The bounded allocation implementation specified by
[ADR-0035](adr/0035-durable-managed-allocation-ledger.md) now consumes an
admitted mapping only through a lock-serialized durable entry commit; the
read-only admission result itself is never a reservation. The first entry type
is close-leg-only, with remaining capacity derived from committed entries
against the immutable broker envelope. Historical replay bypasses current
journal admission after source validation, while a fencing capability must
remain held through publication. Reverse-open attribution, allocation policy,
owner-loop wiring, and managed exposure mutation remain deferred.
The next owner/reconciliation boundary is specified by
[ADR-0036](adr/0036-allocation-gated-managed-close-settlement.md): a close
deal first persists an exact prepared settlement receipt and staged ownership
association, then passes a settlement-specific admission and durable allocation
claim before the exposure-effective journal frontier and managed exposure may
advance. The prepared receipt is durable recovery evidence but is not
committed-only settlement admission; finalization publishes settlement and the
ordinary ownership basis after the journal CAS. An `INOUT` close remains
fail-closed until an independent authoritative managed-delta source binds the
managed intent to the broker close leg; the C2 structural candidate is not that
source. Exact allocation replay is compared with the
durable journal during restart, so an interrupted publication can be completed
without applying one broker deal twice.
The C1 implementation persists an immutable `ManagedSettlementMode` in new
journal and preparation formats; old formats remain `legacy`, and an
`allocation_gated` CLOSE without allocation-backed evidence fails closed rather
than entering the legacy recovery path. Stage C2 now provides the private
sealed `ManagedInoutCloseDeltaCandidateProducer`, which validates staged
ownership, result-derived history binding, and fresh graph evidence against a
structural pre/post exposure candidate. It is not an independent managed
attribution source and cannot authorize allocation or exposure mutation;
owner/reconciliation wiring and that authority remain deferred to Stage C3.
[ADR-0037](adr/0037-authoritative-managed-position-attribution.md) defines the
Stage C3 prerequisite as a complete durable ownership frontier for the exact
broker pre-position. The first bounded authorization accepts only an exact full
close when every ownership entry belongs to the target `TradeId`; mixed managed
ownership, unmanaged/external residue, partial close, and stale position
provenance fail closed. The current implementation is a private executable
contract with no production frontier store or owner caller, so INOUT allocation
and exposure mutation remain disabled.
[ADR-0038](adr/0038-managed-opening-provenance-inventory.md) records the C3A
provenance inventory and trust boundary. Journal identity, result bindings,
reconciliation observations, broker volume, close intent, fencing, and
historical recovery are explicitly insufficient to prove committed OPEN
ownership. The private sealed opening-proof contract therefore returns
`unavailable` until a future durable producer joins committed OPEN evidence,
opening allocation, broker position identity, and consumption history; no
structural frontier or digest is upgraded into authority.
[ADR-0040](adr/0040-managed-opening-attribution-producer-research.md) records
the C3A B1 producer research boundary. The current result path persists order
and deal tickets but not `POSITION_IDENTIFIER` or an opening allocation, while
the position identifier recovered from history remains observation evidence.
The first producer must therefore join complete polling-based order/deal/
position evidence to a durable opening record under account fencing; hints and
caller-selected facts cannot authorize publication. Its publication protocol
separates source evidence, a recovery manifest, immutable allocation commit,
and independent verification. The current whole-number managed-volume domain
also cannot represent ordinary fractional Forex lots without a separately
validated contract that maps an MT5 binary floating-point value to one unique
integer number of canonical broker steps. The recovery manifest must reference
versioned durable per-deal facts; its digest verifies but never replaces that
source chain. Until both source and quantity chains are implemented and
restart-tested, the opening proof and production `INOUT` paths remain
fail-closed.
[ADR-0044](adr/0044-trusted-managed-opening-allocation-proof.md) fixes the
C3A B3D lookup boundary before implementation: exact historical allocation
identity and current cumulative frontier selection are explicit alternatives.
Currentness is established only by a unique source-complete allocation joined
to fresh B3B evidence under the account fence; historical lookup accepts the
existing B3C `extended` relation without replacing the historical digest. The
producer passes the current journal lifecycle revision to B3B while retaining
the immutable `result_source_revision` in the allocation identity. The durable
frontier discriminator is not a causal clock. The future sealed proof retains
the selected frontier identity and historical/current scope, while permission
to mutate managed exposure stays outside B3D. If B3B observes a compatible
successor before its `alloc-*` record is durable, current lookup remains
`unavailable` until publication catches up. Until the producer and its
restart/fencing regressions are verified, the opening provenance source and
managed `INOUT` path remain fail-closed.
Progressive deep tick synchronization is specified in
[ADR-0015](adr/0015-progressive-tick-history-bootstrap.md); it is bounded and
does not alter the fixed C data-plane ABI. The caller-driven reconciliation
worker is specified in [ADR-0016](adr/0016-caller-driven-reconciliation-worker.md)
and keeps operation recovery outside the runtime thread and side-effect API.
The durable operation state machine and pre-side-effect barrier are specified
in [ADR-0011](adr/0011-durable-dispatch-admission.md), while the concrete
Windows file-backed store is specified in
[ADR-0012](adr/0012-windows-file-journal-store.md). The store is a separate
Python-free native target and never adds an unmanaged `order_send` surface.
The guarded one-shot execution seam and broker rejection handling are specified
in [ADR-0013](adr/0013-one-shot-backend.md); its terminal adapter remains
private and must preserve the same account and fencing checks. The embedded
Python implementation of that seam is specified in
[ADR-0014](adr/0014-private-python-dispatch-transport.md).
The bridge never retries a side-effecting order implicitly.

The dispatch/recovery interleavings are also specified by the finite TLC model
in [ADR-0021](adr/0021-formal-dispatch-recovery-model.md). It checks the
non-resendable barrier, writer/epoch fencing, atomic result-plus-binding
persistence, and terminal-evidence requirements across crash/restart paths;
the pinned TLC run is part of CI rather than a substitute for the focused C++
tests.
The independent reconciliation-evidence ordering is specified by the finite
model in [ADR-0022](adr/0022-formal-reconciliation-evidence-model.md). It keeps
active orders, positions, history orders, and history deals as independently
refreshable views; stale domains, event gaps, account/graph changes, and
restart re-anchoring therefore cannot manufacture a `confirmed` result. This
model is also checked by the pinned TLC CI job and remains separate from the
dispatch model.
The planned single-file runtime distribution is fixed in
[ADR-0002](adr/0002-self-contained-runtime-dll.md): a Python-free bootstrap DLL
embeds a verified payload, extracts it to a content-addressed per-user cache,
and loads `mt5_bridge_runtime.dll` during `mt5bridge_initialize()`. With the
realtime subscription ABI now defined, the next packaging milestone can
implement this without changing the data plane.

## Runtime lifecycle limit

Calling `mt5bridge_initialize()` again while the bridge is already initialized
is supported. The thread that creates an owned interpreter is its lifecycle
owner. `mt5bridge_shutdown()` returns a status and finalizes CPython only on
that thread; a cross-thread shutdown is rejected without touching Python and
reports an error through `mt5bridge_last_error()`. The C++ facade enforces the same rule and
keeps the DLL loaded until the owner thread performs shutdown; destroying an
initialized facade from another thread terminates the process rather than
silently poisoning global ownership.

Owned initialization uses CPython's `PyConfig` API, so `python_home` is copied
into CPython configuration rather than retained as a borrowed ABI pointer.

Repeated `initialize → query → shutdown → initialize` cycles after an owned
`Py_FinalizeEx()` are not yet a production guarantee: CPython extension modules
such as NumPy and MetaTrader5 may retain process-global state. Release
acceptance must run at least 100 cycles against the packaged Python runtime and
a live terminal. If that test is unstable, the supported contract becomes one
embedded-runtime lifetime per process, or the runtime moves to a restartable
worker process.

## Maintenance backlog

- **Windows handle RAII cleanup:** add one private `UniqueHandle` wrapper for
  `INVALID_HANDLE_VALUE`-based `HANDLE` ownership, then use it in
  `WindowsFileJournalStore` lock, read, and write paths. Preserve the current
  status-bearing errors and atomic replacement behavior; add focused failure
  tests for open/read/write cleanup. This is an implementation cleanup only:
  it must not change the C ABI, journal format, or recovery semantics.

## Migration path

Items 1–8 trace the implemented layers and their limits. Items 9–13 are
future work, not capabilities of the installed V1 manager.

1. Keep the current embedded-Python backend as the release path.
2. Complete the typed raw observation surface in bounded slices: active orders,
   positions, history orders, and history deals. The ABI exposes these
   collection snapshots through matching C++ and ctypes facades. Keep every
   MT5 ticket,
   position identifier, order/deal link, reason, entry, volume, price, and
   external id needed by the graph. No unmanaged public `order_send` is
   exposed.
3. Build the observation-only account-scoped graph and reconciliation
   evaluator.
   The current `ObservationGraph` stores deterministic ticket-keyed evidence
   and explicit order/deal/position links without side effects. Its global
   revision is supplemented by per-domain freshness and revision-tagged
   history coverage, so a worker can prove post-baseline absence without
   treating stale evidence as current. The journal binds `TradeId` and
   `OperationId`; the graph must not infer them from raw snapshots.
   Trade groups and timed obligations are not part of V1. `ReconciliationEngine`
   evaluates explicit predicates over this evidence and leaves deadline
   ownership to its caller. `ObservationGraph` instances carry a process-local
   provenance identity and are non-copyable, so a baseline cannot silently move
   to another owner. `ReconciliationBaseline` is captured through the graph
   factory and exposes both that identity and revisions read-only. Requests carry
   the baseline as `std::optional`, making absence explicit rather than a
   default-invalid sentinel. The worker must retain the
   captured value and evaluate it against the same graph instance while the
   owner remains alive. Durable post-dispatch records retain the baseline as
   provenance; after restart, the recovery worker re-anchors its in-memory
   baseline to the current graph before collecting fresh evidence. Snapshot
   collection and durable operation state remain separate.
4. Add an observation coordinator and pre-dispatch consistency gate. The
   coordinator owns one graph loop, captures a baseline, collects authoritative
   account-wide snapshots through the typed client, applies them, and invokes
   the pure evaluator. The gate may return only evidence-based readiness or an
   explicit unresolved state; this slice still has no `order_send`, journal,
   worker thread, or side effect.
5. Add the bounded environment-consistency policy. Feed it two or more
   coordinator-created samples with one graph identity and consecutive
   revisions before dispatch: a deal that becomes visible
   before its history order is `awaiting_confirmation`, direct link conflicts
   are `cross_view_mismatch`, and changing coherent samples exhaust as
   `unstable_environment`. This remains observation-only and has no journal,
   worker, or `order_send` side effect.
6. Add the durable dispatch journal and admission barrier described in
   [ADR-0011](adr/0011-durable-dispatch-admission.md). The current slice
   persists opaque intent payloads and an immutable reconciliation descriptor,
   separates journal state from `OperationState`, verifies AccountKey,
   environment, and fencing evidence, and commits `dispatching` before
   returning a non-resendable permit. The production Windows lease uses an
   exclusive account lock plus a durable monotonic fencing epoch. It still
   performs no backend call and exposes no `order_send`. The concrete
    `WindowsFileJournalStore` from [ADR-0012](adr/0012-windows-file-journal-store.md)
    supplies bounded, checksum-validated, atomically replaced records for this
    seam, with status-bearing single-record recovery and complete restart
    enumeration.
7. Add the internal one-shot backend that consumes that permit and keeps the
   same writer ownership through the dispatch barrier and call. The backend
   re-reads the live account through a `CurrentAccountProbe` after durable
   `submitting` and immediately before transport, then persists the full raw
   result before classifying deterministic broker rejections such as `10018
   MARKET_CLOSED`; it never infers session state from `trade_mode` or
   `order_check` and never retries transport failures. Bind that seam to the
   private embedded-Python `MetaTrader5.order_send` adapter and cover its
   complete-result, exception, malformed-result, and account-mismatch paths
   with a fake runtime. A successful broker result is only a reconciliation
   seed, not proof of final fill.
8. The startup recovery orchestration and reconciliation worker now wrap the
   durable journal and observation graph. The descriptor contract is specified
   in [ADR-0020](adr/0020-durable-reconciliation-descriptor.md), and the
   owner-loop policy in
   [ADR-0017](adr/0017-operation-recovery-and-reconciliation-worker.md): every
   recovered post-dispatch record is observation-only and never resendable.
   The private `dispatch::ManagedTradeOwner` composition seam now binds one
   bounded open slice to that journal, the admission barrier, and the one-shot
   backend. Accepted broker results remain unresolved until
   `ManagedTradeOwner::settle_reconciliation()` drives an
   `OperationReconciliationWorker` cycle that supplies provenance-bearing
   observation; the owner exposes no caller-supplied evidence bypass. A
   deterministic rejection or provenance-backed ambiguity may be applied,
   while a confirmed order-presence observation leaves managed state unchanged
   until executed-volume evidence exists. For an `OPEN` slice, the bounded
   history-deal settlement path uses exactly one broker deal anchor,
   attributes all fresh entry deals by their `DEAL_ORDER`, and commits
   either `partially_filled` or `filled` only for an exact, non-overfilled
   aggregate; exit deals, missing fields, fractional logical totals, anomalous
   overfills, and unproven rows remain unresolved. It converts
   uncertainty to durable `reconciling` with a non-resendable owner outcome,
   and managed state alone never authorizes a send. OPEN remainder handling now
   advances a cumulative durable frontier, while the bounded close/cancel slice
   applies provenance-bearing exit volume and late-entry-fill deltas. A partial
   CLOSE remains on its original operation until cumulative terminality is
   proven; active-order absence alone cannot erase a late OPEN fill. The
   bounded restart slice persists requested/settled volume and reconstructs
   OPEN, CLOSE, and CANCEL exposure fail-closed from durable records.
   The usual anchor comes from the immutable result. Journal v11 is specific
   to an accepted nanolot OPEN with an order-only receipt. It stores just
   the order as a result binding and appends a separate observation state
   (waiting, execution, cancelled or expired). Only the owning session can
   update waiting and resolve it once, under the writer lease and revision CAS. It checks
   a complete current account sample and anchors the earliest deal by
   (time, ticket), position, exact quantity and original order setup, or
   records explicit terminal zero-fill history. The effective deal binding
   is constructed only for observation. Settlement still requires a fresh
   reconciliation and B3 publication. No receipt bytes, result revision,
   predicate windows or dispatch rights are rewritten.

   V12 extends the v11 body only when an order-first read is in progress
   or there are observed deals. Its checksummed suffix is two little-endian
   u32s (read marker and count) followed by at most 4096 entries sorted
   by unique deal ticket (u64 ticket, position identifier and nanolots,
   i64 time in ms). The account, operation, order, side, symbol, volume
   grid and lower time bound come from the immutable record. The set can
   grow but cannot be replaced. It vetoes zero and incomplete or changed
   execution images; it is **not** settlement, a B3 source or a send permit.
   The extra version prevents an older reader from silently losing this
   veto. Unextended records and v1–v11 decoding retain their prior formats.

   Recovery finds the waiting receipt before replaying any other TradeId.
   The reader arms its marker durably before the first account history read,
   including replay of old cancellations and closed positions. Such reads can
   only add witnesses (even from overlapping windows); the waiting operation
   must still resolve against its own complete sample. Historical queries
   cover both original intervals so the first graph revision containing an
   execution can meet B3 coverage even after a crash before settlement.
   The durable descriptors are unchanged. Unchanged polls do not
   rewrite the waiting receipt. The same uninterrupted reader can clear it
   on clean shutdown or resolve the order. A failed initial CAS prevents
   the read. A crash or failed write after the read leaves either the
   marker or the new observation on disk. A successor cannot infer which
   deals were read but not saved: it must refuse zero and require complete
   positive evidence reproducing every durable witness. A previously
   unwitnessed v11 record cannot reconstruct lost observations retroactively.
   An attributable entry in the queried interval vetoes zero even when its
   timestamp is ahead of the observer. Time, order consistency, coverage and
   ownership checks still apply to positive settlement.

   V13 uses the same suffix **only** for a terminal zero with either a read
   marker or execution witnesses. V12 forbids that combination. The version
   separates the two contracts and makes older readers fail closed. A clean
   cancellation/expiry is still v11. Neither the terminal state nor its setup
   and completion times can change. A witnessed dispute cannot be cleared.

   Before replay, index terminal zeros by order under the account lease.
   The session wraps the runtime provider so this check also covers both
   pre-dispatch samples, CLOSE/REMOVE and nested reconciliation. Arm one
   terminal record (lowest order ticket) by revision CAS before reading.
   This is a fence for the account, not evidence against that order.
   Screen the bracketed native batch before graph admission. On a match
   persist witnesses on the actual receipt before releasing any separate
   fence. Otherwise only this reader may release its exact armed revision;
   idle waiting polls with empty deal history share a fence. A crash or
   publication failure leaves at least the fence or a specific dispute.
   Both block intent and dispatch. Recovery prefers a specific witness,
   never infers ownership and never reopens a terminal operation.
   Public journal CAS cannot install, replace or erase this evidence. See the
   [V1 guide](managed-trade-manager.md#open-accepted-before-its-first-deal).
   `DEAL_ENTRY_INOUT` remains fail-closed in managed settlement, but its
   broker-level decomposition can now be captured in a proof-gated broker
   allocation envelope. Both broker legs remain explicitly unallocated;
   FIFO/LIFO/pro-rata ownership and managed exposure mutation remain outside
   this slice.
   Restart recovery now also reconstructs an unresolved legacy OPEN slice at
   the non-resendable submitting edge. A fresh private owner loop and a new
   observation graph can settle that same operation only after matching
   history-deal evidence; the transport call is never repeated.
   The legacy, caller-driven `PrivateTradeManager` has no typed send right.
   The internal `ManagedSession` owns its Windows lease and composes that
   manager with the [runtime collector](runtime-owned-open-capability-collector.md),
   [typed factory](typed-managed-open-request-binding.md), shared Python decoder,
   observation coordinator and one-shot backend. The factory creates the
   unique queued record. Only a fresh source comparison and a consistent
   environment proof can precede the non-resendable barrier. A crash during
   preparation blocks the intent. Recovery never sends.
   Versions 1–6 remain opaque; v7 introduced the explicit encoding. New typed
   requests use exact nanolots and a retained grid instead of overloading the
   old whole-lot unit. V8 records terminal partials. V9 retains the consumed
   exit ticket set in the same journal CAS as the settlement. The current
   [ownership decision](adr/0047-managed-opening-ownership-authority.md)
   explains isolation, opening allocations, service ticket changes and why
   terminal closure is distinct from an absent position. Tests use an
   embedded fake terminal and real Windows stores; see the
   [campaign ledger](trade-manager-campaign-progress.md).
   V10 adds typed REMOVE against an identified RETURN remainder.
   The [TradeManager V1 SDK](managed-trade-manager.md) exposes a single
   optional table through ABI 8. Its worker owns one session and its lease;
   the host polls copied events and runs callbacks outside the DLL. Shutdown
   closes admission, joins workers outside the lifecycle mutex and drains
   runtime calls before finalizing CPython. No worker survives DLL unload.
9. Add timed close obligations, then a separate execution planner for sliced
   entry/exit. Slicing must not be hidden inside a single-trade manager.
10. Add hybrid virtual/broker exit policies and a risk engine only after the
   lifecycle and reconciliation invariants are executable.
11. If startup/reliability requires process isolation, introduce a transport
   implementation behind the same C ABI; do not duplicate business methods.
12. Add a native or alternate MT5 backend only behind a backend interface after
   measuring lifecycle, error, and compatibility behavior.
13. After realtime ABI stabilization, ship an external runtime ZIP, split the
   bootstrap/core DLLs, and then produce the self-extracting artifact described
   by [ADR-0002](adr/0002-self-contained-runtime-dll.md).

## Manager dependency boundaries

- `reconciliation/observation_coordinator.hpp` owns the provider contract
  and admission of observation samples, independent of the DLL loader.
  `client_observation_provider.hpp` adapts the typed Client. Existing users
  can still include `reconciliation/coordinator.hpp` for both. The graph
  continues to use the Windows process nonce source.
- `src/trade/managed_runtime.cpp` uses the existing runtime via the private
  `runtime_entry.hpp` seam. Entry pins the generation, accounts for an
  in-flight call and acquires the trade-critical lane and interpreter mutex.
  Native source checks precede the GIL. The account probe, barrier and
  one-shot call share that admission. Observation queries keep their own
  admissions. No second scheduler, interpreter or shutdown path exists.
- Python field primitives share lookup and conversion, not the policy for
  optional values, exceptions or permissions. The historical broker-volume
  codec shares only the little-endian 64/32/64 tuple, not ledger validation.

## Proposed compatible extension: restored OPEN identity

V1 omits the retained trade's symbol and side. Do not extend its PODs,
derive identity from a live position, or cache the most recent submitted
intent in the facade. A blocked command, CLOSE or restart can make all
three incorrect. The C++17 snapshot view is a projection of V1 only.

A future **optional** V2 resolver should negotiate its own table size and
version. Preserve the existing V1 export, structs and event layout for old
consumers. A V2 snapshot and V2 event should each carry one immutable
publication: V1 fields plus an explicit identity-known flag, opening side,
byte length and bounded inline UTF-8 symbol. Specify the bound from the
accepted binding format before freezing V2; never truncate or return a
borrowed string. Publish identity for the retained account/trade, not the
last command. Use the validated operation-1 binding even while prepared,
unresolved or partially closed. Idle, incompatible or unverified records
have no known identity; contradictory records still fail recovery.

Qualify V1-only and V2-aware clients against both DLL generations, wrong
sizes/versions, startup without a position, fresh-process recovery, a
different blocked trade, reduction, stale events, GAP and invalid UTF-8.
No V2 table or symbol/side accessor is implemented in this slice.

## Sources

- VNote `AGENTS.md` (repository routing and scoped documentation pattern),
  consulted 2026-09-09.
- qwen3-tts-bridge-cpp `AGENTS.md` and `docs/cmp50hx-playback-investigation.md`,
  consulted 2026-09-09.
- DataFeedHub and optionx_cpp `AGENTS.md`, consulted 2026-09-09.
