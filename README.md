# mt5bridge_cpp

C++17 client for MetaTrader 5 on Windows x64. The DLL embeds CPython 3.11.
ABI 8 exposes a JSON control plane and typed market and trade data. Use the
matching headers and DLL: older ABI 8 builds can report zero lag for no data.
Do not run an unversioned, pre-commit manager prototype with this DLL.
Rebuild it with the installed SDK; the API table size alone cannot detect
an incompatible snapshot layout. See [V1 compatibility](docs/beta1-qualification.md#e--compatibility-and-qualification-boundaries).

## Quickstart

To run the bot examples **without a terminal**, use a Windows x64 developer
shell with MSVC, CMake, CPython 3.11 development files and NumPy:

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DBUILD_TESTING=ON
cmake --build build --config Release
ctest --test-dir build -C Release -R "^mt5bridge_(market|managed)_sdk$" -V
cmake -S . -B production -G "Visual Studio 17 2022" -A x64 -DBUILD_TESTING=OFF
cmake --build production --config Release
cmake --install production --config Release --prefix "$PWD/sdk"
```

The tests install separate temporary packages and provide isolated fake
modules. The final three commands install the production package.
For an application, stage the matching `python311.dll` next to `mt5_bridge.dll`, and follow
[runtime setup](#runtime-setup). Pass `-DCMAKE_PREFIX_PATH=<absolute-sdk>`
when configuring your C++17 application:

```cmake
find_package(mt5bridge CONFIG REQUIRED)
target_link_libraries(my_bot PRIVATE mt5bridge::client)
```

## Multiple symbols with the installed C++17 SDK

Include `<mt5bridge.hpp>`. On the initialized Client's owner thread,
keep one Feed alive across iterations:

```cpp
mt5bridge::market::Feed feed(client);
const auto group = feed.watch({"EURUSD", "GBPUSD"});
// Repeat from the host loop. Only the pump invokes the event handler.
feed.pump(128);
const auto view = feed.latest(group);
if (view.ready({1000, 250})) { // both ages <= 1 s; source spread <= 250 ms
    [[maybe_unused]] const auto spread =
        view.instruments[0].quote->tick.bid - view.instruments[1].quote->tick.ask;
    // Signal only: this says nothing about permission to trade.
}
```

To read a bounded, inclusive interval in milliseconds, use
`client.copy_ticks_range("EURUSD", from_ms, to_ms)` outside callbacks.
For a GAP, pause signals. Buffer the live tail, re-read from the saved
timestamp including all duplicates and cover the indicated repair range.
Acknowledge only the repaired GAP revision. With no provable overlap,
restart from an earlier checkpoint. [Detailed contract](docs/market-data-api.md#one-c17-pump).

| Capability | Example or plan | Boundary |
|---|---|---|
| Grouped ticks, history, latest and as-of selection | [Monitor](examples/multisymbol_watch.cpp) · [Pair signal](examples/pair_signal.cpp) | Not a simultaneous broker view; a quiet or unverified required member blocks signals |
| Terminal M1/M5 events and corrections | [Two-process test](tests/terminal_bars_test.cpp) | A later open confirms close; no calendar inference or synthetic bars |
| Optional tick prefill and repair | [Cursor and restart](examples/recover_ticks.cpp) | Bounded overlap; disable when an external router owns recovery |
| Experimental DEMO TradeManager V1 | [Sequential bot](examples/sequential_bot.cpp) · [Partial exit](examples/managed_trade_example.cpp) | Fake execution tested, one active trade, no blind resend; no live-account entry |
| Planned, not V1 | [Execution planning](docs/beta1-qualification.md#after-beta1-separate-execution-planning-task) | Additional entry slices, timed exits, overlapping trades and multi-leg coordination |

The [ctypes adapter](python/mt5bridge_py.py) covers a subset of the SDK,
not the C++ group pump and continuity layer. The [read-only DEMO probe](docs/beta1-qualification.md)
found history two hours behind the terminal head in the host window.
**Realtime bot readiness and broker execution are not established.**

## Build

### MSVC

Run the helper script to configure and build a Release binary:

```bat
scripts\build_msvc.bat
```

To invoke CMake manually instead:

```powershell
# From a Developer PowerShell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

## Project Python environment

The live runtime and Windows smoke tests use the project-local Python 3.11
environment. Create it and install the pinned MetaTrader5/NumPy dependencies
with:

```powershell
.\setup_env.bat
```

Use `venv\Scripts\python.exe` for live checks. The embedded DLL must be built
against the same Python major/minor version as the installed `MetaTrader5`
wheel; configure CMake with `-DPython3_EXECUTABLE=...\venv\Scripts\python.exe`
when more than one Python installation is present.

### MinGW

The consumer headers and examples can be built with MinGW. The CPython-backed
runtime DLL is currently supported and tested only with MSVC because the
official Windows Python import library and extension wheels are MSVC-built.

```bash
cmake -S . -B build_mingw -G "MinGW Makefiles" -DMT5BRIDGE_BUILD_RUNTIME=OFF
cmake --build build_mingw
```

## Runtime setup

1. Install MetaTrader 5 and log into an account.
2. Prepare an embeddable Python runtime. For example:

   ```bash
   python scripts/prepare_py_runtime.py --python-url https://www.python.org/ftp/python/3.11.5/python-3.11.5-embed-amd64.zip --wheels <numpy-wheel-url> <metatrader5-wheel-url> --output build/runtime
   ```

   The preparation script configures the embeddable interpreter's isolated
   `._pth` file and places third-party wheels under `build/runtime/Lib/site-packages`.
   Set `PYTHONHOME`/`PYTHONPATH` to that runtime when launching examples. The
   MetaTrader5 Python package discovers the logged-in terminal through its own
   `initialize()` call; this project does not read a `bridge.ini` file.
3. Run `build\bin\Release\usage_example.exe` (Visual Studio) or
   `build\bin\usage_example.exe` (single-config generators).

For a future distributable release, the supported one-file user experience is
planned as a self-extracting `mt5_bridge.dll` bootstrap. The bootstrap itself
will not link to CPython: it will verify and extract a bundled
`mt5_bridge_runtime.dll` plus the embeddable Python/NumPy/MetaTrader5 runtime
into a content-addressed per-user cache, then load the core during
initialization. The design and clean-machine acceptance checks are recorded in
[ADR-0002](docs/adr/0002-self-contained-runtime-dll.md); the current
development workflow still uses the explicit runtime directory.

## Example usage

```cpp
#include <mt5bridge.hpp>
#include <iostream>

int main() {
    mt5bridge::Client bridge;
    try {
        bridge.load();
        bridge.initialize();
        std::cout << bridge.eval(R"({"method":"terminal_info"})") << '\n';
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

The `mt5bridge::Client` header dynamically loads the DLL and does not require
Python, Jansson, or an import library. The plain C declarations are available
in `mt5bridge/abi.h`; market-data and trade POD contracts are grouped under
the `mt5bridge/market.h` and `mt5bridge/trade.h` umbrellas.

Move-assign a live client only on its initialization thread. Assignment shuts
down the destination before transferring the source. A wrong thread or failed
shutdown throws `std::runtime_error` and retains both clients' ownership;
move assignment is no longer `noexcept`. Self-assignment is a no-op.

See the `examples` directory for runnable DLL-loading examples and
[`docs/architecture.md`](docs/architecture.md) for the layering and migration
plan. Development rules adapted from the PVS-Studio review of bloated
AI-generated C++ live in [`docs/development-rules.md`](docs/development-rules.md).
High-throughput ticks/rates use the typed POD data plane described in
[`docs/market-data-api.md`](docs/market-data-api.md); known MT5 recovery cases
are tracked in [`docs/mt5-quirks.md`](docs/mt5-quirks.md).
The C++ rate helper is strict by default: incomplete or unproven history throws;
use `Client::query_rates_range()` when an application explicitly accepts
best-effort rows and needs the returned diagnostics/coverage evidence.
Confirmation requires successful MT5 reads, with two matching rate observations
in one connection. Treat streamed history pages as provisional until the whole
requested range completes. A completed range is not a freshness check.
Managed submission is single-shot. The bounded,
ticket/identifier-graph reconciliation flow is documented in
[`docs/trade-api.md`](docs/trade-api.md) and
[`docs/adr/0004-trade-reconciliation.md`](docs/adr/0004-trade-reconciliation.md).
Managed lifecycle identities, close obligations, schedules, execution plans,
and the safety boundary around future side effects are documented in
[`docs/adr/0006-managed-trade-lifecycle.md`](docs/adr/0006-managed-trade-lifecycle.md).

## Typed trade observation quickstart

The Stage 1 observation surface is read-only: it observes account and symbol
capabilities, runs an advisory `order_check`, and copies active/history order,
position, and deal snapshots. It never calls `order_send`.

1. Build the `trade_observation_example` target with the runtime enabled:

   ```powershell
   cmake --build build --config Release --target trade_observation_example
   ```
2. Start and log in to the MetaTrader 5 terminal.
3. Make the Python package visible to the embedded runtime:

   ```powershell
   $env:PYTHONPATH = (Resolve-Path ..\..\..\venv\Lib\site-packages).Path
   ```

4. Run the example from the build output directory:

   ```powershell
   .\trade_observation_example.exe EURUSD
   ```

The program performs concrete observations:

- `Client::account_info()` prints the immutable server/login identity and
  permission fields. Check `known_fields` before using an optional capability;
  an absent `hedge_allowed` field is reported as unknown, never inferred from
  the margin mode.
- `Client::symbol_capabilities()` prints trade mode, execution mode, filling
  and order masks, volume limits, and the `CLOSEBY` capability. Its
  `known_fields` mask distinguishes a real zero from a missing Python field.
- `Client::order_check()` sends a market-buy-shaped request to the advisory
  MT5 validator. The example uses a recent ask and `volume_min` when both are
  available; otherwise it deliberately requests zero volume to demonstrate a
  safe rejection such as `Invalid volume`. Neither path has a trading side
  effect.
- `Client::orders()`, `positions()`, `history_orders()`, and `history_deals()`
  copy bounded typed snapshots and print their counts. Empty collections are
  valid; missing required graph fields fail closed.

Active queries use the same mutually-exclusive `symbol`/`group`/`ticket`
selectors as the documented MT5 overloads. History uses separate
`Mt5HistoryOrdersRequest` and `Mt5HistoryDealsRequest` types: the server is
queried by bounded time range and optional group, while order/deal/position
identity filters are applied locally to the returned evidence. The public
history window is inclusive at millisecond precision: the bridge widens the
Python query to a whole-second superset, then filters converted snapshots
locally (`time_done_msc` for history orders and `time_msc` for history deals).

For observation-only reconciliation, include `<mt5bridge.hpp>` and feed these
typed snapshots into `mt5bridge::ObservationGraph`. It scopes evidence by
`(server, login)`, keeps active/history namespaces separate, and exposes
deterministic provenance-preserving order/deal/position links. Mark complete
active domains explicitly; an observed empty active snapshot clears that
namespace, while history observations retain revision-tagged coverage windows.
Use the domain revision and baseline-aware history coverage helpers before
treating absence as evidence. The graph never calls MT5 or sends an order;
the managed session binds this evidence to a durable operation.
Each graph has a process-local `instance_id()` and is non-copyable; a
`ReconciliationBaseline` captured from one graph cannot be reused with another
graph, even when account and revision values happen to match.

For pure observation reconciliation, capture a
`ReconciliationBaseline`, store it in the request's `std::optional` baseline,
apply fresh snapshots to the same graph, and evaluate explicit predicates with
`ReconciliationEngine`. This produces `PENDING`,
`CONFIRMED`, `NOT_OBSERVED`, `ACCOUNT_MISMATCH`, `TRADE_EVENT_GAP`, or
`AMBIGUOUS` without invoking `order_send`. The caller supplies
`deadline_expired` when its bounded wait has elapsed; an unsatisfied fresh
predicate remains `PENDING` before that point, and `NOT_OBSERVED` remains
unresolved for later reconciliation. The observation-only coordinator and
`DispatchConsistencyGate` add a synchronous provider seam and a pre-dispatch
freshness check. The coordinator rejects provider batches whose domains or
windows do not exactly match the request and verifies account identity before
and after collection. `ready` never submits an order, starts a worker, or
writes a journal; it is not an atomic cross-domain MT5 snapshot proof. Their
contract is recorded in
[`docs/adr/0009-observation-coordinator.md`](docs/adr/0009-observation-coordinator.md).

For the next observation-only step, collect accepted `ObservationSample` values
from `ObservationCoordinator` and feed two or more sequential samples into
`mt5bridge::EnvironmentConsistencyPolicy`. It requires one graph identity,
consecutive revisions, and the exact requested domains/windows to remain
account-scoped; it also checks visible order/deal/position links and requires
two consecutive coherent identity signatures before
returning `consistent`. Delayed publication such as a deal appearing before
its history order returns `awaiting_confirmation` only when both order
namespaces are requested; direct link conflicts, account changes, bounded
instability, and order links outside the requested history coverage return
explicit fail-closed states. Publication lag that persists through the bounded
observation budget becomes `unstable_environment`, not a false
`cross_view_mismatch`.
This policy still does not claim an atomic MT5 snapshot and does not call or
authorize `order_send`; its contract is recorded in
[`docs/adr/0010-environment-consistency.md`](docs/adr/0010-environment-consistency.md).

For a proven netting `DEAL_ENTRY_INOUT`, the focused dispatch adapter
`<mt5bridge/dispatch/broker_reversal_reconciliation.hpp>` accepts only two
sequential `ObservationSample` values from the same graph. The caller supplies
the post-action history query window and an exact symbol-volume normalization
proof. The reversal collection uses complete deal-history evidence on both
samples: positions precede the pre history query, while history precedes post
positions. The adapter requires the target deal to be absent from the complete
pre window and present exactly once in the complete post window, plus one
matching deal, continuous
`POSITION_IDENTIFIER`, matching `DEAL_POSITION_ID`, and complete pre/post
position evidence before deriving and committing the broker-only reversal
record. It never assigns a managed `TradeId`, changes managed exposure, or
selects FIFO/LIFO/pro-rata ownership policy. Ambiguous, stale, non-INOUT, and
non-step-normalized evidence remains unresolved.

The exact managed logical-unit conversion in
`<mt5bridge/dispatch/managed_broker_volume_mapping.hpp>` remains a
non-mutating proof. The bounded allocation ledger uses it only after
`<mt5bridge/dispatch/managed_broker_volume_admission.hpp>` reloads and
cross-checks a committed durable managed settlement fact, broker reversal,
ownership basis, operation record, and still-unallocated broker envelope;
pending settlement facts are not admission evidence until their frontier is
published. This
source-coherence gate does not reserve broker volume, choose FIFO/LIFO/pro-rata,
prevent duplicate concurrent claims, or mutate managed exposure; the
close-leg-only ledger performs the later lock-serialized immutable commit with
capacity derived from committed entries. Reverse-open attribution, owner-loop
wiring, and managed exposure mutation remain deferred; see
[`docs/adr/0034-managed-broker-volume-admission.md`](docs/adr/0034-managed-broker-volume-admission.md).

This Stage 2 slice adds `mt5bridge::OperationJournal` and
`mt5bridge::DispatchAdmissionBarrier`. The journal durably records the opaque
operation intent, AccountKey, managed IDs, and write-ahead states through a
caller-provided durable store. Windows consumers can use the Python-free
`mt5bridge::WindowsFileJournalStore` from the separate `mt5bridge::journal`
target; it uses bounded checksum-validated records and an atomic replace under
a directory lock. The store anchors its directory to an absolute path at
construction, distinguishes missing records from invalid storage/I/O, and
enumerates the complete durable operation set for restart recovery. A malformed
entry invalidates the complete scan rather than producing a partial owner
cache. The barrier requires an opaque scope- and
revision-bound environment proof covering its configured domains/history
windows, the same current AccountKey and graph revision, no
unresolved operation or event gap, and a non-zero single-writer fencing token
before committing `dispatching`. The private one-shot backend consumes that
permit only after live account-probe and lease/revision checks at both execution
boundaries, calls its injected transport once, and persists the complete raw
result before advancing the lifecycle. `10018 MARKET_CLOSED` is recorded
deterministically as `rejected`; transport failures remain unresolved and are
never retried. No
unmanaged public `order_send` is exposed.

The complete observation source is [`examples/trade_observation_example.cpp`](examples/trade_observation_example.cpp).

### Optional TradeManager V1 (DEMO only)

The [installed C++17 example](examples/managed_trade_example.cpp) uses an
isolated fake terminal. It opens 0.03 lots, closes 0.01, recovers in another
process, closes 0.02 and can start the next trade. Build and run it with
[the V1 SDK guide](docs/managed-trade-manager.md). The optional table extends
ABI 8 without making the new export a dependency of existing consumers.

The [sequential bot](examples/sequential_bot.cpp) demonstrates confirmed
reductions, alternating EURUSD/GBPUSD only **after** a flat result, and
observation-only restart. Run `ctest --test-dir build -C Release -R mt5bridge_managed_sdk -V`.
Both examples require the isolated fake. No broker execution is certified.

The C++17 facade accepts `mt5bridge::sdk::OpenIntent` and `CloseIntent`
with distinct trade, operation and command IDs. Use
`sdk::LotQuantity::from_decimal("0.03")` for exact lots, not floating-point
conversion. `manager.snapshot_view()` separates command completion from the
retained trade. The original integer overloads and V1 POD remain available.

Use the same absolute journal directory for every writer of the account.
The manager accepts one active managed trade, requires unambiguous ownership,
and does not automatically retry uncertain operations. Session startup and
broker submission require a pinned DEMO account. There is no live-account
or general-purpose order entry point.
The [supervised smoke example](docs/managed-trade-manager.md#gate-for-a-future-single-supervised-demo-cycle)
requires an actual minimum of 0.01 lots, a new unambiguous quote and no GAP,
interruption or clock warning before either submission. Observation-only
recovery remains available without those entry conditions.

For a validated OPEN receipt with an order but no deal, V1 reports OPENING
and observes that order across restarts. The order ticket is not a fill.
If a matching execution disappears from a later poll, the manager keeps
reconciling; an empty history cannot erase a previously observed deal.
An attributable future-dated deal also vetoes zero, without proving a fill.
A deal contradicting a previously proved zero leaves a durable CONFLICT;
keep the journal and investigate with the broker before further trading.
Until history proves execution or terminal cancellation/expiry, a new OPEN,
CLOSE and cancellation of the unfilled order are unavailable.

Catch `mt5bridge::ManagerError` for the V1 call code and diagnostic text.
After a worker failure, `snapshot()` throws with optional historical context
in `last_snapshot()`. It does not report a broker rejection or allow a retry.

With a logged-in terminal, run the bounded native market-data smoke check from
the build output directory (optionally pass a broker-specific symbol):

```powershell
$env:PYTHONPATH = (Resolve-Path ..\..\..\venv\Lib\site-packages).Path
.\live_market_smoke.exe EURUSD
```

The check reads a bounded 72-hour tick window and probes up to seven days of
M1 bars. It then strict-validates the actual first/last bars available from the
terminal, so weekend or holiday gaps do not become a false completeness claim.
It also waits up to five seconds for a delivered tick with a corroborated
head no older than two seconds. Quiet sessions, stale history and an
incompatible clock are inconclusive and exit nonzero. It prints recovery
diagnostics and shuts the bridge down before exiting. Set
`PYTHONPATH` to the project environment that contains `MetaTrader5` when the
embedded runtime cannot discover it automatically.

## Notes

- The current public contract is ABI 8. Tick POD records preserve separate
  integer `volume` and floating-point `volume_real` fields.
- The typed trade-observation surface exposes account/symbol snapshots,
  advisory `order_check`, and active/history order, position, and deal POD
  records through `trade.h`; it does not expose an unmanaged `order_send`.
- The legacy JSON `open_market_buy` convenience method is disabled in ABI 8;
  managed sends use the journal barrier and one-shot internal backend.
- Realtime consumers use `mt5bridge_subscribe_ticks()` and host-driven
  `mt5bridge_process_events()`. Overlap and forward reads share full-payload
  occurrence counts. Missing occurrences on a successful short or empty
  inclusive reread, other history rewrites and subscriber overflow emit a GAP.
  READY is transport only. Require a **nonnegative**, bounded
  `history_lag_ms`; [negative reasons](docs/market-data-api.md#is-this-a-current-quote)
  include a reader behind the published head and incompatible source clocks.
  After a history reconnect, require a new live anchor before joining streams.
- Only 64‑bit Windows builds are supported.
- The CPython-backed runtime currently supports and is tested with Python 3.11.x.
- The C++ client resolves the DLL to an absolute path and restricts dependency
  lookup to the DLL directory and default safe Windows directories.
- The DLL must be shut down before `FreeLibrary`.
- Reinitialization after an owned CPython shutdown requires the documented
  live 100-cycle acceptance test; it is not yet a release guarantee.
- Issues and pull requests are welcome.
