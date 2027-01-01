# TradeManager V1: installed C++17 client

**Experimental, DEMO only.** Use one account, one stable absolute UTF-8 journal
directory and one isolated symbol at a time with one active trade. Competing terminals,
manual orders or external writers are not excluded by the Windows lease. All
cooperating processes must use the **same directory**. There is no live mode,
credential input, automatic account switch, sliced strategy or raw request input.

Use the matching installed headers and DLL. On Windows x64 the committed
V1 contract includes a 152-byte `Mt5ManagerSnapshotV1` and a 168-byte
`Mt5ManagerEventV1`. Rebuild clients of earlier private prototypes before
loading the DLL. A 48-byte function table alone does not establish that
the caller uses the same output layouts.

## Build and run without a terminal

From the repository root, with the Windows x64 CPython 3.11 development
installation and MSVC available:

```powershell
cmake -S . -B build -A x64 -DMT5BRIDGE_BUILD_RUNTIME=ON -DBUILD_TESTING=ON
cmake --build build --config Release
ctest --test-dir build -C Release -R "^mt5bridge_managed_sdk$" -V
```

This installs the package into a temporary prefix, stages the matching
`python311.dll` next to `mt5_bridge.dll`, configures an unrelated application
build using `find_package(mt5bridge CONFIG REQUIRED)` and links only
`mt5bridge::client`. The loader does not rely on an arbitrary PATH entry.
See [consumer CMake](../tests/installed_manager/CMakeLists.txt),
[example](../examples/managed_trade_example.cpp) and
[driver](../tests/managed_sdk_test.py). The driver supplies temporary journal
and broker directories and selects the file-backed fake through PYTHONPATH.
The example requires a process marker from that fake. Each command runs in
a new process: open, reduce, recover, duplicate reduce, finish, recover, next.
The broker's cumulative call counts must be 1, 2, 2, 2, 3, 3, 4.

### Sequential bot and restart

[sequential_bot](../examples/sequential_bot.cpp) runs the same SDK against a
fresh, isolated fake. Ten Market IOC cycles alternate pair and side. The
10 ms delay merely paces the example; progress requires the matching command,
trade, operation, confirmed execution and remaining quantity. Another mode
reduces 0.03 by 0.01 then 0.02. On an uncertain result stop and use
`inspect` on the **same** directory, not the next ID or another OPEN.
The startup measurement excludes DLL loading and CPython initialization,
includes V1 start and first snapshot, and never authorizes a send.

The two `key=trade:operation` values describe the submitted command and
the retained trade separately. A blocked command need not replace that
trade: `retained_retcode` is **not** evidence that this command ran.
`wait_ms` times observation after submission, not broker execution.
The fake example waits up to 600 s per command; a timeout stops the
example, never extends broker admission or retries an operation.

After building the installed consumer with the matching production package
and staging python311.dll as above, the longer fake-only benchmark is:

```powershell
py -3.11 -B tests/managed_sdk_test.py --benchmark <bot-exe> <absolute-installed-dll> <python-home>
```

It creates new temporary roots for 1, 10 and 100 trades without fabricating a
journal. Five fresh processes inspect each account. Only the explicit
100-trade benchmark allows up to eight hours for population and ten minutes
per new inspection process. These are harness budgets, not expected latencies.
The ordinary SDK CTest (240 s total) uses only 10 cycles, plus independent
faults and a two-process replay of old and current keys. The installed
production suite omits the injected worker exception; that hook exists
only in the test build. Trusted test fixtures
and their private directories are prerequisites: a fake marker is a safety
check against mistakes, not authentication of arbitrary Python code.
The ten-trade case also reorders orders and deals independently and inspects
again. A separate sequence retickets a position without changing its
identifier; reductions must use the current ticket. See the [measured
costs and limits](beta1-qualification.md).

## Typed C++17 calls

The additional types live in `mt5bridge::sdk`, separate from the numeric
aliases used by the existing journal. No ID is generated for you. For an
already started manager (the installed example uses a fake):

```cpp
namespace sdk = mt5bridge::sdk;
const auto policy = mt5bridge::DealPolicy::market(mt5bridge::FillingPolicy::ioc);
const sdk::OpenIntent open{sdk::TradeId{7}, "EURUSD", mt5bridge::TradeSide::buy,
                           sdk::LotQuantity::from_decimal("0.03"), policy};
const sdk::CommandId id = manager.open(open);
const auto s = manager.snapshot_view();
if (s.command.id == id && s.command.complete) {
    // This command was handled. Inspect its outcome and the retained trade separately.
    std::cout << sdk::status_name(s.command.status) << " / "
              << sdk::status_name(s.trade.status) << '\n';
}
```

Observe the same session if the command has not finished. Only after
checking the retained trade identity, certainty, state, executed/open volume
and pending remainder should the application consider a new operation.
`manager.close({sdk::TradeId{7}, sdk::OperationId{2}, quantity, policy})`
reduces proven exposure. `manager.cancel_remainder(trade, operation)` is
for an eligible RETURN remainder, not for closing the position. Both use
the same submission and recovery paths as the integer calls.

`from_decimal` accepts positive unsigned ASCII lots with one or more
integer digits and optionally a point and 1–9 fractional digits. No spaces,
signs, exponents, binary floating point or rounding. Zero and syntax errors
throw `std::invalid_argument`; overflow throws `std::out_of_range`.
The runtime still checks min/max, step and broker constraints.
`DealPolicy::instant(filling, points)` and `request(filling, points)` require
explicit deviation (zero allowed). `market(filling)` and `exchange(filling)`
take none. Only Market forbids RETURN at the policy level.

`sdk::Snapshot(event.snapshot)` and `snapshot_view()` copy one V1 publication
without retaining a handle or adding a cache. For `ManagerError`, use
`sdk::call_name(error.code())` for display, not for control flow.
Legacy aggregate policies, integer methods and raw `snapshot()` remain valid.

## Intent, observation and replay

After loading the DLL, check `Client::has_trade_manager()`, initialize on the
owner thread and call `start_trade_manager({server, login, directory})`.
Startup is synchronous. It checks the current DEMO account, acquires the
lease, scans the complete journal and returns a session with a snapshot.
An unresolved or conflicting snapshot is **not** permission to send.

V1 call failures throw `ManagerError` (also a `std::runtime_error`).
`code()` distinguishes INVALID, BUSY (nothing accepted), UNAVAILABLE (including
account or lease failure at startup), STOPPED and FAILURE. The exception owns
the diagnostic text, including the worker's reason. For C callers, copy
`mt5bridge_last_error()` on the calling thread before another DLL call.

If a running worker fails, call `snapshot()` before stop. The call **fails**:
the exception's optional `last_snapshot()` (C: nonzero output revision on
FAILURE) is the last publication, possibly older than the broker side effect
or journal commit. Do not treat this as a fresh observation. Stop, reopen the
same journal and reconcile; never issue a replacement command on this basis.

- Use a new nonzero TradeId for each trade. Operation 1 is OPEN. Give each
  following CLOSE or CANCEL the next consecutive OperationId (up to 128).
  Recovery selects the active trade first. With only terminal trades
  it shows the **greatest TradeId**, not the latest wall-clock event.
  Supply increasing IDs to make these orders coincide.
  Reuse of the same operation never issues a new broker call. A new trade
  requires a confirmed exit, a rejected opening, or proven cancellation
  or expiry of the entire unfilled opening order.
- All V1 volumes are unsigned integer nanolots: 10,000,000 = 0.01 lots.
  Do not convert a binary floating-point user input by truncation. An
  incompatible lot grid is refused, not rounded. A requested partial
  reduction cannot leave a positive amount below the current minimum.
  This does not prevent an involuntary sub-minimum fill at the broker.
  A legacy whole-lot intent cannot authorize a new V1 reduction.
- A DEAL specifies the expected execution and an explicit filling policy.
  Supply deviation in points only for INSTANT and REQUEST. The runtime
  supplies price when required. For the full policy table see the
  [campaign ledger](trade-manager-campaign-progress.md).
- CLOSE supplies neither a side nor a ticket. It uses proven remaining volume,
  position identity and a freshly checked ticket. CANCEL targets only the
  preceding proven RETURN remainder. LONGONLY and SHORTONLY constrain OPEN;
  a proved reduction can use the opposite side. CLOSEONLY bars OPEN, not
  verified exits and order removal. Disabled symbols stay blocked.
  INOUT and ambiguous external ownership are refused. Late fills of a
  RETURN order update the open and pending quantities even if REMOVE is
  unresolved or rejected. A retained refusal keeps its code. An unresolved
  REMOVE still blocks new operations, even when the exposure reaches zero.
  An interrupted pre-barrier REMOVE remains BLOCKED with no broker receipt.
  The worker still observes its original RETURN while that order has a
  pending quantity. Zero pending does not resume a blocked command.
  V1 does not automatically retry cancellation or
  issue a second REMOVE for a non-adjacent order. A missing result or missing
  broker identifiers can leave the operation unresolved indefinitely.
- For RETURN, the original history window constrains order setup and the
  result-bound deal, not the lifetime of the remainder. Each observation,
  including after restart, must cover the original interval and the later
  history through the current observation. Only executions of that same
  order and position count. A missing earlier fill or a contradictory
  terminal order blocks progress.

### OPEN accepted before its first deal

A complete, matching OPEN response with `PLACED` (10008) or `DONE` (10009),
zero external code, a nonzero order and no deal allows **observation only**.
The snapshot retains the retcode and order. While waiting it reports
RECONCILING, OPENING, the requested amount pending and no execution or
ownership. Do not retry. CLOSE and CANCEL before a proved fill are not
supported. A different OPEN cannot bypass this wait.

The worker checks the same account and order against complete active orders,
positions, order history and deal history. Order setup must be in the original
interval. The first execution can arrive days later, or several fills can
arrive before the first poll. After settlement, `deal_ticket` identifies the
earliest observed execution (ticket breaks a time tie); quantities cover all
verified fills. The original retcode does not change. A proved partial RETURN
can then be cancelled under the normal remainder rules.

Disappearance is not cancellation. A terminal historical CANCELLED or
EXPIRED order with the full initial volume left, no executions and no
conflicting inventory proves zero exposure only if no matching execution
was previously observed and no earlier read was interrupted. V1 reports
CANCELLED / FLAT for either proved outcome.

The order and position reads can lag the deal history. Account history
also includes other trades. Recovery identifies the waiting OPEN before
rechecking previous cancellations and closed positions, regardless of
TradeId order. An attributable entry deal in any such accepted sample
is remembered across polls and restarts, **not** counted as a fill.
Even an overlapping interval can veto zero; only the waiting OPEN's own
complete observation can prove an outcome. That image must reproduce every ticket, position,
time and exact quantity. Neither a different ticket for the same amount
nor a later empty history resolves the discrepancy. A crash or write
failure during observation can leave the manager unable to prove zero
even if no deal was seen. Keep the same journal and obtain a complete
positive execution proof; do not retry in another directory. Until the
discrepancy is resolved V1 remains RECONCILING / OPENING / UNCERTAIN,
with the full amount pending and no authority to exit or replace the OPEN.

A matching deal **inside the requested interval** but ahead of the observation
clock also vetoes zero. It does not grant ownership. A fresh, complete sample
after clock catch-up must still prove the same executions. Do not shift broker
timestamps or increase freshness limits. A failed pre-read marker write for
a waiting OPEN is retried by the worker through full historical replay; it
does not require a new command and cannot repeat submission.

An execution contradicting a **previously proved** cancellation or expiry
blocks the account, even if discovered while checking another trade. V1 retains
the historical receipt and reports CONFLICT / UNRESOLVED / UNCERTAIN with
needs_reconciliation=1. Zero displayed volume in this state is **not** a
statement that the account is flat. An interrupted historical read can leave
the same blocker even without a saved deal. Stop trading, preserve the entire
shared journal, and reconcile orders, deals and positions with the broker
using the original account and order tickets. An interrupted account-wide
read identifies the guard receipt, not necessarily the affected trade.
Neither refresh nor restart can clear this conflict. There is no automatic
repair or manual override in V1; do not delete, edit or rotate the journal.

A successful submission returns a session-local command ID, not a durable
acknowledgement. At most one command is in progress. BUSY accepts nothing.
While a synchronous transport call is in flight, DISPATCHING reports the
committed barrier, command identity and requested quantity, not a result.
Fast operations may advance before the host reads that intermediate state.
Wait for the matching `command_id` and `command_complete`. Inspect
`command_action`, `command_trade_id`, `command_operation_id` and
`command_status` separately from the retained trade: refusing another OPEN
does not replace the first trade or interrupt its reconciliation.
When replaying an older operation of the retained trade, `command_status`
refers to that operation. `status`, `retcode`, broker IDs and quantities
continue to describe the retained trade's current operation.
`barrier_reached` means a send **may** have occurred. Only observations can
confirm executions. Requested, executed, open and pending quantities are
different. A partial IOC can have zero pending; a partial RETURN can have
a live order. A confirmed rejection is not a fill. Zero tickets mean that
the evidence is unavailable. Use `refresh()` or restart the session to
reconcile, never a new command to work around an uncertain result.

## Thread and memory ownership

The worker owns the session and observes unresolved executions periodically.
It never calls the application. On the Client owner thread, call
`process_trade_events(limit)`. The global handler runs before the handler
registered for the operation. Querying the bridge and stopping from a callback
are supported; stopping or destroying the session in the global handler
suppresses the operation handler. Recursive pumps are rejected. A callback argument lives through
that call only. Copy it for retention. The bounded queue holds 2–1024 entries.
When the consumer falls behind it receives GAP with the last delivered
revision, then a fresh snapshot. Read `snapshot()` independently of the queue.
Revisions are local to the session, not durable sequence numbers.

Stop or destroy the move-only manager on its owner thread. Repeated stop is
safe. Stop can discard a queued but unstarted command; it waits for an active
worker, including a synchronous transport call. It does not cancel a broker
order. Runtime shutdown joins workers before Python finalization. A manager
cannot be used after Client shutdown or unload. Do not unload the DLL while
any C API call is running. A foreign-thread destructor defers cleanup until
Client shutdown; the C++ facade rejects foreign-thread operations.

ABI 8 and the observation API are unchanged. Resolve the optional
`mt5bridge_manager_api_v1` export and pass exactly `sizeof(Mt5ManagerApiV1)`.
Verify both returned size and version before using its five C functions.
Handles belong to that runtime and DLL instance only. Input strings are
borrowed during calls; all outputs belong to the caller. Copy thread-local
`mt5bridge_last_error()` text before another bridge call. See the
[C contract](../include/mt5bridge/trade/manager.h). There is no cross-CRT
allocation, Python object, C++ callback or opaque function context to free.

## Optional terminal qualification

The [smoke harness](../examples/managed_demo_smoke.py) uses the matching
64-bit CPython 3.11 and the V1 table. Use a trusted DLL, the official
MetaTrader5 package and an already selected DEMO account. No login or
password is set by the harness. Do not select the test module on a broker
machine. The separate installed-SDK test runs this harness only against the
file-backed fake.

Read-only inspection from the repository root (sample placeholders; the
helper is resolved next to the script, including with isolated Python):

```powershell
py -3.11 -I -B examples/managed_demo_smoke.py --dll C:\sdk\bin\mt5_bridge.dll --server Your-Demo --login 123456 --symbol EURUSD
```

It reports the observed identity, execution, filling mask, volume grid and
preflight duration. This is diagnostic timing, **not** a broker latency SLA.
The native collector repeats strict permission, freshness and inventory
checks; the host probe grants no authority. The smoke accepts only full
Market Execution and an **actual minimum of 0.01 lot** on a compatible grid.
A step of 0.001 is acceptable with that minimum, not with a minimum of 0.001.
FOK is preferred over IOC. Never increase volume or change accounts automatically.

The script's initial `symbol_info_tick` is read-only and insufficient for a
send. In sending mode a single ABI 8 reader spans OPEN and CLOSE. Before
**each** submit it needs a newly delivered tick timestamped after the check
began, a matching full terminal head, READY, finite positive uncrossed prices
and age 0–2,000 ms on the bridge clock. A GAP (including overflow), observed
interruption or uncertain time stops this session. The script rechecks the
pinned DEMO, permissions, symbol, minimum, filling and isolated inventory
through the DLL before sampling the reader again. The reader checks diagnostics
on STATUS as well as after pumping. A 4403 or clock warning noticed by the
poller during inventory cannot be erased by a healthy final head. Use the
matching DLL: the ABI number alone does not certify this delivery behavior
in older builds. Different bid/ask at the same latest timestamp, within or
across batches, require a strictly later unambiguous price. Volume alone is
not a price conflict. If the final check cannot qualify the quote it stops
the session. This can block CLOSE **after** OPEN. Never retry to compensate.

This is not an atomic broker snapshot or a grant of trading authority. Native
V1 admission and ownership checks still apply. The operator must independently
resolve timestamp discrepancies and meet the supervision requirements below.

For observation-only recovery add `--journal C:\stable\account --observe`.
This mode starts no quote reader and submits nothing. A missing quote, changed
minimum or previous GAP does not prevent observation of the pinned account.
The shared directory must already exist and must be the same for every
cooperating process. Never point a second invocation at a fresh directory
to bypass a durable trade. Only following explicit approval for that pinned
DEMO account and symbol, the mutually exclusive
`--confirm-one-demo-round-trip` option starts one 0.01-lot BUY in an empty
session. The only possible reduction is one CLOSE of the same freshly
confirmed position and amount. A partial, rejection, changed identity or
timeout never causes resubmission. Use observation-only recovery and
inspect the broker and journal if interrupted. An unresolved execution can
leave real **demo** exposure requiring manual supervision.
No live-account operation is permitted.

### Gate for a future single supervised DEMO cycle

This is a plan, **not approval to run**. The [observed split clock](beta1-qualification.md)
currently blocks this exercise. Even an accepted OPEN may be invisible to
the ownership check that must precede CLOSE.

1. Recheck the terminal, precise host UTC, monotonic timing, the same tick
   across history and callbacks, and available execution timestamps. Require
   a proved current head, compatible clocks, no GAP and no unexplained
   discrepancy. Do not shift timestamps or broaden tolerances.
2. With the owner present in the terminal, agree privately on one exact
   DEMO server/login, symbol, direction, time window, common stable absolute
   journal directory, risk limit and manual intervention plan. No other
   writer, strategy, order or position may be active. Check prior durable
   state first. Never choose another directory to get an empty session.
3. Before any send, require separate authorization for exactly one BUY and
   one matching full CLOSE. The harness is limited to 0.01 lot; proceed only
   if that is the verified minimum and the grid and permissions allow it.
   Do not substitute another symbol, amount or account. An advisory check
   and a recent quote do not guarantee an open session.
4. The owner watches broker orders, positions and fills independently.
   Only a fully reconciled matching OPEN and unchanged identity can allow
   that one CLOSE. On timeout, partial fill, missing receipt, mismatch or
   interruption: stop issuing commands and use observation only. The owner
   checks the terminal and broker and manages any residual DEMO exposure
   manually under the agreed plan. Never rerun the sending mode.
5. Compare order setup/done and deal times, volume totals and identifiers
   by ticket, position and range. Restart in observation-only mode against
   the same journal; verify flat inventory and no additional requests.
   Preserve the original journal and receipts. For a dispute, keep a private
   copy after stopping writers, record DLL build, operation keys, revisions,
   last error and observation times, and escalate. Redact personal and broker
   identifiers before sharing; V1 cannot unlock an interrupted proof by fiat.
