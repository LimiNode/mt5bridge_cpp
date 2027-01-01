# Market-data API

## Control plane versus data plane

JSON remains the control/RPC plane for initialization, terminal metadata, and
legacy read-only operations. Typed trade observations use `trade.h`; ticks and
rates use typed POD buffers so a large numeric result does not make a JSON →
UTF-8 → JSON round trip.

```text
control: initialize / terminal_info / read-only RPC -> eval_json()
trade:   account_info / symbol_info / order_check  -> trade.h POD
data:    ticks / rates                              -> POD buffer or chunks
```

ABI 8 does not expose a side-effecting JSON order helper. The historical
`open_market_buy` method is rejected before reaching MetaTrader; order sending
is reserved for the durable Stage 2 journal.

The public types live under
[`include/mt5bridge/market/`](../include/mt5bridge/market/) and are available
through the C-compatible
[`market.h`](../include/mt5bridge/market.h) umbrella. `mt5bridge::Client`
exposes `copy_ticks_range()` and
strict-by-default `copy_rates_range()` returning ordinary C++ vectors. The
explicit `query_rates_range()` method returns best-effort values with
diagnostics and coverage, while the C API exposes
DLL-owned buffers, an optional tick-chunk callback, and
`mt5bridge_last_fetch_diagnostics()` for failures that do not produce a buffer.

`Mt5Tick` preserves both volume representations returned by MT5: integer
`volume` (`uint64_t`) and exchange-provided `volume_real` (`double`). The
runtime reads the structured NumPy buffer directly by field offset and creates
no Python tuple, dictionary, or list per tick.

Typical C++ usage keeps the POD contract out of application plumbing:

```cpp
Mt5FetchDiagnostics diagnostics{};
Mt5RateCoverageV1 coverage{};
auto ticks = mt5.copy_ticks_range("EURUSD", from_msc, to_msc, 0, &diagnostics);
auto rates = mt5.copy_rates_range("EURUSD", /*TIMEFRAME_M1=*/1,
                                  from_msc, to_msc, &diagnostics, &coverage);
auto best_effort = mt5.query_rates_range("EURUSD", /*TIMEFRAME_M1=*/1,
                                         from_msc, to_msc);
```

Every buffer is owned by the DLL and must be released with its matching
`*_buffer_free()` function. Callback memory is valid only during the callback;
copy it to application-owned storage if it must outlive the call.

Rates use the same bounded transient-error recovery as ticks. Because
`copy_rates_range()` has no page-size contract, the bridge confirms two stable
successive NumPy results before returning a rate buffer. They must be clean,
with equal filtered rows and coverage in the same terminal connection epoch.
Timeouts, partial replies and resets (even by another symbol during backoff)
discard the candidate. A bounded failure returns no buffer; a failed bar
poll leaves the last accepted checkpoint intact. Stability alone is not
range completeness: the additive immutable `Mt5RateCoverageV1` extension reports whether
the timeframe-aligned requested boundaries were evidenced. A stable suffix or
stable empty result is returned with `MT5_FETCH_PARTIAL` and
`MT5_RATE_COVERAGE_UNPROVEN`, never as `MT5_FETCH_COMPLETE`. The strict C++
`copy_rates_range()` throws for that partial/unproven result; callers that need
best-effort rows must use `query_rates_range()` and inspect `complete()`.
The C accessor is explicitly versioned as
`mt5bridge_rate_buffer_coverage_v1()`; a future V2 must use a new type and
symbol rather than writing into a V1 caller's buffer.
Rows outside the requested millisecond range are filtered locally before they
cross the POD boundary. Coverage is a boundary claim, not a proof of every
interior bar: the raw response must reach the ceil-aligned first bar and the
filtered response must reach the floor-aligned last bar for a fixed intraday
timeframe. D1/W1/MN1 remain unproven because their calendar/session boundaries
are not fixed Unix periods. The
transient-failure budget and confirmation-probe budget are
independent, so a clean result received after recovery still gets its
confirmation probe.

## Reliability contract

For tick pages, rates and the terminal head, the bridge snapshots the Python
`last_error()` tuple immediately after the read, before inspecting any fields
or NumPy metadata. Only integer code `1` with a result can confirm data. No
diagnostic, a malformed code or zero allows a bounded history retry, never
confirmation. A general failure (`-1`) fails the query even with an array;
the live reader withholds that poll. A failed head check withholds freshness
without invalidating independent clean history. Array-plus-error replies are
defensive test cases, not an assertion that MT5 normally returns them.

History reads are retrieved through bounded `copy_ticks_from()` pages and
retried up to three times with bounded backoff when MT5 returns no result or a
classified partial page during history warm-up. Empty and short successful
pages receive bounded confirmation probes before the reader declares the range
complete. The confirmation counter resets whenever a page contributes a newly
accepted tick, so only consecutive probes without progress can prove
completion. Diagnostics record attempts, retries, warm-up detection, and
completion status. The callback API delivers each page outside
the Python/GIL and runtime-mutex critical sections, so a consumer does not need
to retain a year-sized NumPy allocation in the DLL. Callbacks may return
non-zero to cancel delivery and may call another bridge operation; shutting
the bridge down from a callback cancels the outer traversal on its next page.
A request spanning at least thirty days first runs a bounded progressive
bootstrap. The bridge issues one-row synchronization probes from a recent
search cursor toward the requested start, initially stepping back 366 days and
halving the step down to a 30-day floor when the oldest observed tick does not
move. At most sixteen probes are issued; three consecutive stalled probes at
the minimum step fail closed with a bootstrap diagnostic. The bootstrap also
has a bounded wall-clock budget and increasing backoff between probes. Every
probe acquires and releases runtime admission and the GIL independently;
backoff never holds either serialization scope. Probe rows are discarded and
are never mixed into the result: the normal inclusive paginator still proves
exact range coverage, boundary multiplicity, and completion. A target-anchor
probe must be preceded by positive tick evidence and followed by a clean
confirmation of the same oldest available tick; merely repeating the current
suffix at the requested start is not success. Clean empty probes only advance
the bounded search cursor and never establish coverage. If all probes are
empty, bootstrap remains retry-exhausted instead of claiming a deep range is
empty. The accepted anchor gap is bounded by the 30-day minimum adaptive step,
so a distant stale suffix remains retry-exhausted instead of claiming a
missing prefix is covered. This permits ordinary weekend/holiday gaps without
turning an unbounded absence of history into evidence.
A successful probe at the requested anchor is only a synchronization request,
not proof that the entire history is present. Warm-up diagnostics are emitted
only after synchronization evidence is observed; a later malformed or other
non-transient response remains `MT5_FETCH_FATAL_ERROR`.
A non-empty page accompanied by a transient history status (including 4403) is
provisional: it is neither delivered nor used to advance the cursor. The next
attempt replays the same inclusive boundary until a clean page arrives or the
bounded partial-page budget is exhausted.

A clean short page whose rows are all already present at the committed boundary
(`last_timestamp == cursor_msc` with no new boundary multiplicity) is a valid
end-of-range observation; it is confirmed with the same bounded probes before
completion. A response whose last timestamp is older than the active cursor is
never accepted as EOF and fails as stale data. In contrast, a full page that
does not advance the timestamp or boundary payload multiset is treated as a
non-progress error so a malformed MT5 response cannot spin the reader
indefinitely.

## Pagination cursor rule

Do not advance a cursor with `last_time_msc + 1`: multiple ticks can share one
millisecond. Keep the boundary timestamp and a multiset of full payloads already
consumed at that timestamp; request the boundary inclusively and discard only
matching payload occurrences. This remains lossless if MT5 changes the order of
same-millisecond rows between pages. The next page request grows by the number
of consumed boundary records, so more than 65,536 ticks sharing one timestamp
cannot stall the reader. A page that does not advance either the timestamp or
the consumed boundary multiset fails instead of looping forever. On IPC
reconnect, traversal resumes from the last committed cursor.

A short inclusive page (including an empty one), or one that crosses the
boundary even beyond the requested end, must account for **every** previously
seen occurrence at the cursor. A shortfall fails the range. An initially
empty range is different: there is no prior bucket to contradict. A full
page cut inside one timestamp may still omit a tied row due to reordering.

Treat callback chunks as provisional. Stage them until the **whole** range
succeeds with complete diagnostics; on failure discard them and keep the
previous cursor. A failed buffered query returns no buffer. For live overlap
use a single recovery owner (`TickContinuity` when using the SDK): persist the
new checkpoint only after it accepts both boundaries and releases the rows.
Range completion alone is not proof of quote freshness.

## Realtime subscriptions (ABI 7, preserved by ABI 8)

`mt5bridge_copy_ticks_range()` is finite chunked delivery of one historical
range. ABI 7 adds host-driven realtime subscriptions. `mt5bridge_subscribe_ticks()`
accepts an array of `Mt5TickSourceRequest`; one handle may group several
symbols, while equal `(symbol, flags)` requests share one physical
`copy_ticks_from()` polling source. A single symbol is a one-element array and
every source-specific event carries `source_index`; no global chronological
order is promised across symbols. The source uses the smallest requested
interval and retains only a bounded ring of batches. Each poll epoch has two
separate phases: a forward, lossless page traversal from the committed
`(time_msc, boundary payload multiset)` cursor to the current observation time. `max_batch`
controls delivery batch size only; physical history pages use an independent
minimum page size to avoid quadratic same-timestamp rereads. This is followed
by a bounded tail reread for overlap reconciliation using the same full-payload
boundary matcher. The tail is never used as the forward cursor, so a dense
overlap cannot trap the poller rereading the same first page forever.
Each epoch has a hard one-million-tick safety budget and publishes catch-up in
`max_batch`-sized ring batches. The validated product
`max_batch * ring_capacity` is bounded to one million retained ticks, so the
ring capacity is bounded by both batch count and payload size. Members sharing
a source retain their own backlog limits. A transient or incomplete traversal
remains `RECONNECTING`. Hitting the safety limit in either read or the publication
ledger reports a source GAP and `FAILED`: recover the range and resubscribe,
rather than advancing through an unproved prefix.
Each physical realtime page is one bounded `market_data` admission. The bridge
copies that page into native tick records and releases the interpreter and lane
before doing C++ boundary/multiplicity work or acquiring the next page, so a
long catch-up epoch cannot monopolize the runtime lane. The forward and tail
passes share one `now_msc` snapshot captured at epoch start.
A successful epoch publishes the **maximum**, not the sum, of the two counts
for each complete payload, minus occurrences already published. The forward
count includes the inclusive boundary already consumed by pagination for
**publication only**. On both traversals, crossing that timestamp **or a
successful short page (even empty)** completes the inclusive bucket. It
must account for the previous occurrences, even after the tail moves on.
A full page ending inside a tie can still reorder on the next read. An
empty first page with no previous observations is not a loss.
At the forward anchor this comparison includes occurrences already
delivered by the tail, even before the forward cursor first advances.
An intermediate row seen only on both tails (e.g. forward/tail pairs
`A/AB`, `AC/ABC`) is not a shrinking anchor. Its absence from the second
forward read alone is not a GAP: the overlapping pass still confirms it.

A shortfall raises a source GAP, not proof of permanent deletion by the
broker. Keeping the reduced count separate from publication credit avoids
repeating the GAP for the same stable image or duplicating restored rows.
Restoring and then losing an occurrence again is a new contradiction,
even between forward and tail reads in one poll. A tick
seen only in the tail is delivered immediately but cannot move the forward
cursor. Credits survive deletion/reinsertion and are pruned only behind both
the forward cursor and the widest possible tail (60 s, at most one million
distinct payloads per source). An observed change behind the published
frontier or a disappearance raises a source GAP with inclusive repair
bounds. This includes a late insertion found only by the slower forward
pass after the tail has expired. Changes outside **both** reads are not
detectable by this mechanism. New equal-time occurrences
extend the frontier. A 4403/IPC page or unfinished traversal publishes nothing
and changes neither credit nor cursor: replay starts at the last clean boundary.
A contradiction already seen on a clean page still requires repair.
Each poll captures a `now_msc` snapshot before entering MT5 IPC. Because
`copy_ticks_from()` has no upper time bound, a response may contain rows that
arrived after that snapshot. Such rows are ignored for the current epoch and
never advance the cursor; the last accepted row at or before `now_msc` remains
the boundary, so accepted ticks cannot be repeated on the next poll.
The first forward poll starts at the source creation timestamp; the overlap
window is reserved for reconciliation and does not turn pre-subscription ticks
into realtime events.
For compatibility, `delivery_flags == 0` is defined as the default
`MT5_DELIVERY_TICK_BATCH` mode.

The host calls `mt5bridge_process_events(max_events, callback, user)` from its
owner loop. Callback views are borrowed until return and contain `TICK_BATCH`,
`STATUS`, or explicit `GAP` events. A GAP reports batches overrun in the ring;
loss is never silently reported as complete. Consumer overrun is not repaired
automatically in v1; applications needing lossless recovery should issue a
historical POD query from their last committed cursor before resuming. Use
`mt5bridge_subscription_source_diagnostics()` to inspect a particular member
of a grouped subscription; `mt5bridge_subscription_diagnostics()` is a
compatibility shorthand for source index zero. Consumer overflow is reported
on the GAP event (`gap_reason == MT5_GAP_CONSUMER_OVERFLOW`) and is intentionally
not written into shared physical-source diagnostics.
For an upstream rewrite, diagnostics distinguish the **source total**
(`history_rewrites`) from an **undelivered** source GAP for this reader
(`gap_reason`). A new reader starts with no pending GAP. Dispatching the
GAP clears the pending reason, not the counter or the application's repair
obligation. Keep your own outstanding gap or use `Feed`, which retains it.
Event sequence numbers are monotonic within a source for TICK_BATCH and GAP
events, including inconsistency GAPs; a GAP uses the next sequence that can be
produced, never the oldest retained ring entry. STATUS events have
`sequence == 0` and are outside the data sequence.

Health reads do not consume events. A reader that missed a temporary
incomplete traversal (e.g. 4403) receives RECONNECTING before READY even
when the latest diagnostics are already clean. Clock uncertainty is **not**
a transport reset: it can repeat the current STATUS. Read indexed diagnostics
**inside that callback** for `MT5_HISTORY_CLOCK_UNCERTAIN` (-2). Outside the
callback diagnostics describe the latest observation, even if the pump
stopped at that event. A healthy sample alone cannot prove uninterrupted delivery.
Notices coalesce per reader and do not manufacture a GAP, increase
`reconnects` or replay resolved incidents to a new subscriber.

A terminal reset affects every active symbol, even when another query
triggered it. A reader that missed the interruption receives RECONNECTING
before its old backlog and READY only after a clean poll and draining that
backlog. Several resets without intervening delivery may coalesce. Per-member
diagnostics withhold READY across this boundary; `reconnects` counts successful
terminal reinitializations since the physical source started. Even a failed
attempt invalidates continuity. An epoch spanning a reset cannot commit
forward or overlap rows. This detects bridge-initiated resets, not transparent
changes at the broker.
`MT5_SUBSCRIPTION_STOPPED` is reserved in ABI 7 and is not emitted by v1;
shutdown invalidates the handle after joining the poller.
The callback return value is a cancellation signal: a non-zero return consumes
the current event and stops the call. Consequently the function's return count
includes that event even though no later events are delivered.
Handles include a runtime generation and stale handles are rejected. The
contract is best-effort lossless relative to observable synchronized MT5
history; it cannot promise recovery of records that MT5 later rewrites or
removes. `MT5_DELIVERY_COHERENT_SNAPSHOT` is reserved for the next snapshot
phase and is rejected until watermark/staleness semantics are implemented. The
ABI 7 reserves a tagged snapshot pointer in `Mt5SubscriptionEvent`, together
with `Mt5SnapshotItem` and `Mt5SnapshotView`, for that extension.
Until snapshot delivery is implemented, non-zero `stale_after_ms` is rejected
instead of silently ignored.
Shutdown signals and joins the poller before MetaTrader or CPython teardown.

## One C++17 pump

Use `<mt5bridge/market.hpp>` or the public umbrella with a matching DLL.
The subscription protocol and signed lag evidence are a package contract:
the ABI number alone does not distinguish an older DLL with zero-for-empty
diagnostics. See the [standalone CMake consumer](../tests/installed_market/CMakeLists.txt).

* One `mt5bridge::market::Feed` claims the initialized Client's process-wide
  queue. Do not mix independent C ABI consumers. C++ rejects an existing
  low-level subscription, a second Feed, competing raw reads and recursion.
  Keep all market operations (including disposal) on the Client owner thread.
* `watch({"A", "B"}, options)` owns names, returns a generation-qualified
  group handle and maps index 0 to A, 1 to B. `pump(128, callback)` runs on
  that thread. It updates the group before the optional handler, which may
  unwatch the group or shut down the Client. Copy borrowed tick data before
  returning. The handler is borrowed only for this call. Throwing stops the
  pump and rethrows on the host side after consuming the event; no exception
  crosses C. Destroy the Feed outside callbacks. Recreate it after reinitialization.
* `latest(group)` copies one local publication, not a simultaneous broker
  image. `ready({1000,250,{0,1}})` requires a drained pump, comparable heads,
  valid bid/ask, source and local ages at most 1 s, and source-time spread
  at most 250 ms on members 0 and 1. Omit indexes for all. Different prices
  at a tied latest timestamp block signals pending a newer tick. Re-sample
  each iteration: a previously copied snapshot cannot see later invalidation.
* `at_or_before(group, utc_ms)` selects each last retained tick no later
  than T (default 256 per member, up to 1M total per group); it never looks
  forward or declares realtime readiness. Missing history stays empty.
  Revisions count local events and explicit refresh/repair actions.
* A GAP latches a revision even if STATUS returns READY. Freeze the strategy,
  buffer live events and query the overlapping range inclusively. For
  overflow use the last saved boundary or bootstrap again if absent; for a
  rewrite include the GAP interval. Verify the complete multiset before
  `acknowledge_repair(group,index,revision)`; that call only records the
  application's acknowledgement. A newer GAP requires a new repair.
* Only `refresh_account(group)` requests permissions and account-wide
  positions and active orders. Each has a separate observation time and
  error. Check `known_fields` on capabilities. Direction, execution, inventory
  and price quality do not establish trading authority or session state.

## Optional tick continuity

The [restart example](../examples/recover_ticks.cpp) uses one
`market::TickContinuity` per **all-ticks** source. The application owns the
symbol/index mapping, checkpoint and single event pump. Keep the same
broker/feed identity when restoring. Omit the class entirely when an external
router repairs the stream.

1. Subscribe before loading history. Route each borrowed event to `accept`
   on the pump thread. Raw (default) only forwards data; prefill joins once
   then stops on loss; recover allows bounded retries after disconnect,
   overflow in the native ring or a configured pause. READY only means the
   transport responded. Without a fresh live anchor, wait or rebootstrap.
2. Start at a known tick time in ms. Outside callbacks, call `repair(client)`
   after pumping, or issue one `request()` and return that ticket, the sorted
   complete inclusive range and its completion evidence to `complete` on
   the same thread. Keep pumping during an external read. Disconnect or GAP
   invalidates the ticket. The synchronous helper samples source status,
   pending source GAPs and reconnect/rewrite counters around the read and
   checks range reconnects even on failure. A pending rewrite may precede
   the left endpoint: equality of both counters is insufficient. Rebootstrap
   from an earlier trusted checkpoint. A successful IPC retry alone cannot bridge connections:
   wait for a new live anchor and recheck both boundaries. External readers
   must perform equivalent checks. Do not retain tickets across object lifetimes.
   Cap the number of reads, inclusive span and buffer size (defaults 3,
   60 s and 4096 rows per input); back off between attempts in the owner loop.
3. Save `checkpoint()` with the state derived from each returned batch.
   A restart must reread the entire last timestamp, **not** last + 1 ms.
   All saved and live payload counts must be present in history. The right
   bucket must also match live counts exactly; an extra historical occurrence
   might still be queued. Strictly newer live data can follow a verified
   overlap. A tick carries live, history or overlap provenance. This is not
   an atomic application commit, source ordering oracle or freshness proof.
4. Unknown endpoints, partial reads or a missing occurrence withhold data.
   On rewrite, exhausted limits or local buffer overflow, rebuild from a trusted
   earlier application checkpoint; don't acknowledge a GAP on READY. No API
   can prove the absence of an unseen interior deletion by the terminal.

## Terminal bar events (C++17)

```cpp
mt5bridge::market::TerminalBars m5({"EURUSD", 5, {}});
auto batch = m5.poll(client, aligned_start_ms, end_ms);
auto checkpoint = m5.checkpoint(); // commit with the handled events
```

Use one series per symbol and terminal timeframe (1 or 5). Poll explicitly
on a bounded cadence; include the prior tail and any earlier rows to recheck.
The request uses **milliseconds** and starts on a frame boundary. Event keys
use symbol, timeframe and `value.time` in **seconds**. A stable terminal row
opens a bar. Changes to an open row, including volume-only changes, update it;
a confirmed successor closes it once. Later changes to closed rows are
corrections, not second closes. A wall clock never closes the tail.

Persist checkpoint fields with consumer state, not the C++ object bytes.
Restore via `TerminalBars(checkpoint)`. Window and correction retention
are bounded at 4,096 rows. Unproven endpoints, stale windows, non-overlap
and interior holes leave state unchanged. Retry a bounded overlapping range;
after independently confirming a session break, `start_session` explicitly
discards the previous tail without fabricating bars or a close. There is
no inferred calendar, D1/W1/MN1 guarantee or tick-derived candle source.

## Is this a current quote?

`READY` means a clean history traversal, **not** market readiness. Check the
signed `history_lag_ms` in fresh per-source diagnostics. ABI 8 retains the
same POD size. Never cast this value to unsigned or compare only to an upper
age bound. Rebuild consumers that assumed zero for empty history.

* `MT5_HISTORY_NO_TICK` (-1): no delivered row for this reader, even if a
  shared source already has a quote.
* `MT5_HISTORY_CLOCK_UNCERTAIN` (-2): a source timestamp exceeded even the
  IPC completion time, or UTC stepped relative to monotonic time. Recreate
  the physical source after resolving a local clock step. There is no
  server offset correction. A tick inside IPC waits for the next horizon.
* `MT5_HISTORY_HEAD_UNVERIFIED` (-3): no valid `symbol_info_tick`, an
  unmatched payload (including a filtered stream), or a pending batch or
  source rewrite for this reader. Drain and sample again. Equal timestamps
  alone do not prove that the reader has seen the matched head.
* Otherwise, age of the latest matched full payload, reevaluated on every
  diagnostic call even outside the overlap. Still require recent local
  delivery, no unrepaired GAP and a running source. Check known prices; no
  time measurement grants session or trading permission.

A timestamp behind subscription start can equally mean silence or an old
clock. Never infer a weekend or closed market from that alone. The terminal
hint is read separately, never used to publish data or advance pagination.
See [qualification](beta1-qualification.md) for a real split-clock example.

## NumPy-to-POD benchmark

`tests/benchmark_numpy_to_pod.py` exercises the public DLL ABI with a
deterministic in-process NumPy source. Release x64 results from 2026-09-10 with
Python 3.11.9 and NumPy 2.4.6 were:

| Ticks | Structured array | Pages | Slice baseline | DLL buffer | DLL callback |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 100,000 | 5.7 MiB | 3 | 0.513 ms | 73.253 ms (1.4 M ticks/s) | 58.977 ms (1.7 M ticks/s) |
| 1,000,000 | 57.2 MiB | 17 | 6.652 ms | 191.439 ms (5.2 M ticks/s) | 124.443 ms (8.0 M ticks/s) |
| 5,000,000 | 286.1 MiB | 78 | 30.998 ms | 617.722 ms (8.1 M ticks/s) | 345.027 ms (14.5 M ticks/s) |

The slice number is the fake fetch baseline. DLL columns include Python-call,
pagination, native field-copy conversion, and delivery overhead; they exclude
real terminal IPC and history synchronization latency. Run the script on the
deployment machine before setting a production throughput budget.

The deterministic reliability suite requires a DLL built against the same
Python major/minor version as the test process:

```powershell
ctest --test-dir build -C Release --output-on-failure
$env:MT5BRIDGE_DLL = (Resolve-Path 'build\bin\Release\mt5_bridge.dll').Path
python tests\benchmark_numpy_to_pod.py
```

`ctest --test-dir build -C Release --output-on-failure` also runs a native
owned-interpreter smoke test with a dependency-free fake `MetaTrader5` module.

## Safety rules

- Retry reads and synchronization; never blindly retry `order_send` after a
  timeout because the broker may already have accepted the order.
- A partial result carries diagnostics and is never reported as complete; a
  failed query's snapshot is available through
  `mt5bridge_last_fetch_diagnostics()`.
- Keep callback execution outside the Python/GIL and runtime-mutex sections.
- Prefer callback delivery when the complete range need not be retained; the
  buffer API intentionally accumulates the full result.
