# beta.1 qualification — Windows x64, 2026-12-29

Evidence here distinguishes deterministic fixtures, observed terminal data
and broker side effects. These measurements are not a latency SLA.

## A1 — realtime publication (base 391aa82d)

The independent five-case overlap probe failed three times on the base DLL:
`A / AB` followed by stable `AB` emitted three records instead of two for a
later B, a different equal-time B, and an identical B. Both controls passed.
On the corrected DLL all five pass. The Windows suite also covers a stalled
forward cursor, an empty forward read, equal-time rotation and growth,
deletion/restoration, a second reader with a smaller backlog and 4403/IPC
on the tail. It polls past the expected result to catch delayed duplicates.

A separate C++17 probe checked the ledger directly. For three rows, vary
one field at a time or use identical copies. For each of 16 fixtures, let
each of four reads (two epochs) return any of eight subsets within its
cursor, then stabilize both passes for three epochs. All 65,536 schedules
matched the maximum multiplicity counted independently by field, including
the committed boundary. This covers a fixed window, not real IPC or paging.

A separate delayed-forward regression exposed a missing GAP on c2d35610.
When the first pair of reads was A / AC, C was published from the tail
but the cursor stayed on A. After a pause longer than the tail interval,
the next forward read ABC yielded B. Both versions delivered A, C, B
once each. The corrected version also reports exactly one source GAP
covering [B, C], without reporting a loss on an unchanged catch-up.

Run `tests/benchmark_realtime.py` with the Release DLL selected through
`MT5BRIDGE_DLL` and matching CPython 3.11 + NumPy. One source adds 75 ms to
its first call; every source publishes 96 rows in bursts of four. Fast:
1 ms pump / 256 slots. Slow: 75 ms / 2 slots. Latency is synthetic row
creation to callback; max pause includes subscription to first delivery.
Python calls count physical page reads. Peak MiB is the whole test process,
including Python, cumulative within one invocation. Per-symbol pauses are
printed as JSON arrays in source-index order.

| Sources | Batch | Pump | p50 ms | p95 ms | Max pause ms | Reads | Peak MiB | GAPs | Dropped batches | Missing ticks |
|---:|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 2 | 1 | fast | 1.3 | 1.8 | 102.64 | 110 | 30.4 | 0 | 0 | 0 |
| 2 | 1 | slow | 20.92 | 54.87 | 151.13 | 114 | 30.5 | 20 | 152 | 152 |
| 2 | 1024 | fast | 1.21 | 1.79 | 112.84 | 110 | 30.5 | 0 | 0 | 0 |
| 2 | 1024 | slow | 30.69 | 60.62 | 150.81 | 114 | 30.5 | 9 | 9 | 36 |
| 8 | 1 | fast | 1.12 | 2.1 | 111.13 | 434 | 31 | 0 | 0 | 0 |
| 8 | 1 | slow | 15.48 | 29.93 | 150.99 | 450 | 31.1 | 81 | 607 | 607 |
| 8 | 1024 | fast | 1.01 | 1.88 | 110.08 | 434 | 31.2 | 0 | 0 | 0 |
| 8 | 1024 | slow | 38.48 | 58.58 | 153.8 | 450 | 31.3 | 33 | 33 | 132 |
| 32 | 1 | fast | 1.07 | 2.1 | 106.14 | 1730 | 34.9 | 0 | 0 | 0 |
| 32 | 1 | slow | 16.48 | 29.63 | 151.72 | 1780 | 34.9 | 331 | 2420 | 2420 |
| 32 | 1024 | fast | 1.05 | 2.08 | 127.88 | 1730 | 35.1 | 0 | 0 | 0 |
| 32 | 1024 | slow | 32.31 | 56.88 | 151.11 | 1782 | 35.2 | 127 | 127 | 508 |

No duplicates in either run. All missing ticks in the deliberately stalled
consumers were accounted for by GAP counts. Synchronous terminal calls still
delay unrelated sources; there is no per-symbol thread or parallel Python.

A control run on the production DLL after the market extraction repeated
all 12 profiles. No duplicates; no loss on the fast pump (p95 1.89–2.52 ms).
For 32 symbols and batch 1024: fast p50/p95 1.02/1.89 ms, worst pause
111.28 ms, 1,730 physical reads, peak 34.4 MiB. The two-slot slow queue
lost 500 rows in 125 batches, all reported via GAP. The distribution
depends on scheduling; a GAP is detection, not automatic recovery.

After adding the shared reset fence, another 12 profiles on a production
build had no duplicates or fast-pump losses (p95 2.06–3.26 ms). At 32 symbols
and batch 1024 the slow pump lost 692 rows in 173 batches. The 170 GAP
events coalesce losses; use the **sum of dropped batches**, not the event
count. These runs used a synthetic source, not a loaded broker terminal.

On cf0e31d the 12-case control again had no duplicates or fast-pump losses.
Fast p95 was 2.16–2.80 ms. At 32 symbols and batch 1024, the fast pump
measured p50/p95 1.35/2.80 ms, 116.56 ms worst pause, 1,822 reads and
33.9 MiB peak. The slow pump lost 676 rows in 169 reported batches.

## A2 — read-only terminal check (base bceb9dc)

Only on a running, already connected DEMO instance with visible symbols.
Use a trusted production DLL and matching isolated CPython environment:

```powershell
venv/Scripts/python.exe -I -B tests/inspect_demo_market.py --terminal 'E:/Program Files/MetaTrader 5/terminal64.exe' --dll build_beta1_prod/bin/Release/mt5_bridge.dll EURUSD AUDCAD AUDJPY
```

The probe logs UTC ns and monotonic ns around calls, clips widened Python
ranges to the original milliseconds and compares all fields, not just bid.
Windows UTC+03:00, last Windows Time phase offset +1.579 ms (not an
independent reference clock), terminal 6416, CPython 3.11.9, MetaTrader5
5.0.6180. Baseline 391aa82d reported READY and 123/120/88 ms lag despite
source timestamps about two hours ahead of the host. A2 measurement:

| Symbol | Head ms | Head minus host ms | Last callback ms | Rows in 6 s | Lag |
|---|---:|---:|---:|---:|---:|
| EURUSD | 1798547574241 | +7199897 | 1798540380490 | 6 | -2 |
| AUDCAD | 1798547574251 | +7199489 | 1798540381535 | 24 | -2 |
| AUDJPY | 1798547575147 | +7199969 | 1798540381536 | 16 | -2 |

For each captured head in A2: zero hits in the 10-second host window and
exactly one in the source window in Python from/range and DLL history. The head changed
during the last two probes. Each sampled final callback matched once in all
three rereads, but **not** the terminal head. M1 and M5 opened at matching raw
seconds in both time domains. All 12 comparisons agreed on previous bars;
11/12 agreed on the still-forming tail (AUDJPY M5 changed between calls).
Use neither host-window data nor empirical offset correction as trading
authority. Realtime bot readiness on this terminal is **not established**.

90-day observation window (89 days back, one day ahead): both readers returned
zero orders, one non-trading deal and no BUY/SELL executions. Consequently
ticket/position setup, completion and execution clocks remain **untested**.
No new deal, journal, selection, login or account change was requested.

The post-extraction control used the same terminal build and packages:

| Symbol | Head ms | Head minus host ms | Last callback ms | Rows in 6 s | Lag |
|---|---:|---:|---:|---:|---:|
| EURUSD | 1798554183602 | +7199409 | 1798546991709 | 10 | -2 |
| AUDCAD | 1798554185191 | +7199734 | 1798546992836 | 21 | -2 |
| AUDJPY | 1798554185150 | +7199210 | 1798546992997 | 23 | -2 |

All three heads moved. The original captured rows matched in 0/9 host
and 9/9 source-window reads. The three final callbacks each matched once
in all three readers. Only **10 of 12** M1/M5 comparisons returned all
three requested bars on both sides; all ten agreed. In the AUDJPY source
window M1 was empty on both sides, and M5 returned no rows via Python
and one via the DLL. The probe's `match` compares arrays: two empty
arrays are equal but do not confirm a bar. The reason is unresolved.
Neither reader found a trading deal.

Across the two post-fix sessions the poller sampled 72 and 69 terminal
heads, respectively. Comparing each raw timestamp with the host UTC
readings bracketing its call gives a lead of 7,196–7,200 s, even as
prices changed. This is an observed range, not a time conversion rule.
Transport was READY in the final samples; -2 means the **clock cannot
support a freshness claim**, not negative latency.

## B — groups and terminal bars

The [installed C++17 consumer](../tests/market_sdk_test.py) loads a real
Release DLL against a fake module. Two overlapping groups share one pump.
The [pair example](../examples/pair_signal.cpp) produces signals, then
pauses when QUIET ages out while LIVE continues. The tests distinguish
latest from bounded as-of selection, stale generations from current handles,
and data readiness from permission, position and order observations.

A second reader exposed an extra failure: its delivery lag was reported as
164 ms even though it had not caught up to the matched head. Now it gets
-3 until it has both the matching payload and the delivery cursor. Subscribing
late, draining part of a tied bucket and reconnecting are separate cases.
The clock fixture uses precise Windows UTC: with a 15 ms coarse-clock offset
the old fixture could put its IPC tick **before** subscription start.

On the original CONTROL fixture a single tick's apparent age stalled at
986 ms after 3.047 s. That module has no independent symbol head, so
the current DLL correctly reports -3 there. A second run provided the
matching head, with one tick at the subscription anchor and no more data.
Age samples were 451, 1,363, 2,112, 3,211 and 4,021 ms: 3,570 ms growth
over 3,563 ms of monotonic time, no new deliveries or GAP. This tests
aging in silence, not a way to infer exchange hours.

The [terminal bar test](../tests/terminal_bars_test.cpp) checks M1/M5
transitions including volume-only edits, a missing interior bar, later
correction and restart from a checkpoint without another close. A later
bar proves closure; elapsed wall time alone does not. This does not certify
a broker session calendar or infer missing candles from local ticks.

## C — external and local repair, separate runs

Before enabling local repair, the optional [external adapter](../tests/optionx_market_consumer.cpp)
used the installed SDK, production DLL and synthetic OPT prices. The real
OptionX MarketDataRouter at `84b8b2de31de540b6dc7b6d926505882c743ab13`
requested two ranges (prefill, then repair). Seven raw rows; pass rows 4
and 6 (zero-based), deliberately suppress 5. The six resulting rows matched
1–6 in time and bid, row 5 marked historical. This checks integration, not
that the external router preserves identical occurrences.

To repeat, configure `tests/installed_market` with CMAKE_PREFIX_PATH pointing
at the installed SDK plus OPTIONX_INCLUDE and TIME_SHIELD_INCLUDE pointing to
that checkout's headers and its pinned dependency. Build optionx_market_consumer
in Release, pass absolute DLL path and an empty temporary directory as arguments.
Use the isolated market fixture environment in `tests/market_sdk_test.py`,
including MT5BRIDGE_FAKE_SESSION pointing to the same temporary directory.
Neither external library is required by the package or CI.

Separately the installed SDK suite checks overlapping reads, new live rows
during an outstanding ticket, same-ms multiplicity on both edges, stale
generation and reconnect, gap/pause and budgets. Two recover_ticks processes
on a fixed 40 ms grid verified seven rows then ten more, no replay or skip;
row counts vary with startup latency. These are fake histories, not claims
about completeness on a real terminal.

A repair read that reconnected and succeeded on retry originally released
two rows from the wrong connection epoch. Both a successful internal retry
and retry exhaustion now release zero rows and leave continuity unproved.
A new comparison on the current epoch releases three in this fixture.

An independent slow-pump case triggered a reset through **another** symbol.
The old installed client saw one queued row, no interruption and incorrectly
released that row as continuous. Now the reset is visible before the backlog,
even after a failed initialize. Two readers observed the interruption in
ten runs each of the successful and failed reset cases. The installed
consumer released zero old rows on the status change or on READY; only a
fresh history comparison released the two expected rows. This detects a
bridge-initiated reset, not a transparent switch at the broker.

The installed consumer also tested a rewrite **before** the next pump.
Starting with A and B committed, C triggers a probe and A is removed.
On 55eef735 the successful B..C comparison released C as continuous,
even though the source had already reported a rewrite. With the pending
source GAP checked per reader it releases nothing and retains B. A new
subscriber sees the same cumulative count but no inherited notification.
After delivery the original Feed retains the GAP for the application.

## D — experimental DEMO manager, tested against a file-backed fake

The [sequential example](../examples/sequential_bot.cpp) alternates two
pairs and directions, using a distinct TradeId and checking the retained
quantity before continuing. On the installed production package the
[harness](../tests/managed_sdk_test.py) recorded 10 OPEN + 10 CLOSE =
20 entries into the fake, zero remaining orders and positions. Independent
processes reopened the same journal before and after shuffling orders and
deals separately: CLOSED, trade 10, operation 2, open and pending both zero.
No restart entered the transport.

The same suite exercises split fills, a 0.01 reduction from 0.03 and a
final 0.02 exit, reticketing 7110 → 8110 with identifier 7010, refused
overlapping OPEN, ambiguous and order-only results, MARKET_CLOSED and
replay. A test DLL adds worker fault injection. A fake result is not
evidence of a broker fill. See the [supervised exercise gate](managed-trade-manager.md#gate-for-a-future-single-supervised-demo-cycle).

### Long replay measurements

The long run uses fresh directories and records produced by V1, not a
prebuilt journal. Each timing starts **after** initializing the DLL and
embedded interpreter and ends at the first snapshot. The processes are
fresh; the operating system file cache is not cleared. Deal reads count
fake history queries, not every Python call. Bytes are file lengths,
not allocated filesystem blocks; the bound directory is part of the data.

Three preliminary **failed** runs remain separate from the final series:

- The original 10 s observation budget expired during trade 31. The fake
  received 61 requests. Never infer a zero position from a client timeout.
- A second run stopped at 87:2 (blocked, retained conflict). The fake had
  received 173 requests, not 174. Inspection in another process found
  87:1 FILLED, 0.03 open, pending zero, 87 deal reads, 105.171 s. Hashes of
  the broker image and call list did not change. The machine also reported
  virtual-memory pressure; that does not establish a cause for the block.
- A longer observation budget alone did not solve this. A third run stopped
  at 76:2 (blocked, retained FILLED). There were 151 sends and 151 journal
  operations, with no CLOSE 76:2. An inspection found 76:1 FILLED, 0.03
  open, pending zero, 76 deal reads, 88.874 s. No broker or call-list change.

All three fixtures had zero active orders and one **synthetic** position.
No failed command was retried. The updated example distinguishes a command
result from a retained receipt and bounds host-side observation separately. Longer waits
are not an optimization or a change to manager safety thresholds.

An allocation scan was rereading **all** durable opening facts for every
allocation and preparation. The test with one of each now observes one
fact scan. Every entry still has its own journal and reference validation.
Only a single locked scan of one account shares a fact image. The next
scan starts fresh: both an I/O failure and a missing fact invalidate the
entire result. Publication and admission use no cross-call cache.

With that change, separate inspect-only processes on the same fixtures
took 9.409 s (76) and 12.716 s (87), respectively. Same status, exposure
and history query counts. Hashes of the broker book, call list, operation
records, opening facts and allocations were unchanged across each new
inspection. These are single samples under different loads, not a causal
explanation of the blocks. Recovery still revisits history for each trade.

### Completed series on cf0e31d

The installed production DLL and standalone Release consumer produced
the following results. In each series all commands matched the expected
side, symbol, 0.03 volume and current position ticket. The broker image
was flat and unchanged by the five independent inspection processes.
All reported the last TradeId, operation 2, CLOSED, open and pending zero.

| Closed | Sends | Bytes | Deal reads per start | Median ms | Min–max ms | Longest command wait ms |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 2 | 2,643 | 2 | 88.138 | 82.461–105.293 | 571 |
| 10 | 20 | 25,890 | 11 | 288.341 | 262.643–309.004 | 577 |
| 100 | 200 | 258,360 | 101 | 14,035.098 | 11,574.911–14,395.688 | 15,945 |

The 100-trade population took 1,067.453 s including startup and pacing.
All 200 commands had matching command/retained keys and expected receipts.
Median wait after submission per block of 20 trades (40 commands) rose
from 589.5 through 1,822, 4,303 and 7,620.5 to 11,760 ms. These are host
observation times on a busy machine, not broker execution times. The
remaining growth rules out a low-latency claim. Re-profile safe recovery
before setting operational budgets; never skip evidence checks to meet one.

## E — compatibility and qualification boundaries

- ABI 8 and the Manager V1 table are unchanged. The production DLL has
  the same 46 named exports and ordinals as 391aa82d. The existing #87
  lifecycle executable loaded it. For #94, one executable was built from
  the exact headers and example in 71d2f545, then run unchanged with both
  the #99 and candidate production DLLs. OK, MARKET_CLOSED and PLACED
  each used three processes (submit, recover, replay) per DLL: six fake
  sends total, one per journal. The executable hash did not change.
- A separate **uncommitted local prototype** from 20 December exited
  with 0xC0000409 on a fake. Its headers describe a 144-byte snapshot
  and 160-byte event. MSVC x64 probes on the first committed interface
  (e2c15436), the #94 merge and the candidate all give 152 and 168 bytes.
  The function table is 48 bytes in all four cases. Its size does not
  negotiate the sizes of data passed through its functions. Do not mix
  development binaries, even if they report ABI 8 and V1. Rebuild such
  clients from a matching package before use. This incompatible prototype
  is not evidence of a layout change from #94.
- Journal compatibility is directional. The old reader (befd160e) accepted
  a clean v11 record and refused both the v13 marker and persisted witness
  without modifying the receipt. The current reader retained CONFLICT
  across restart, still with one send. Never downgrade a working journal
  to clear a guard.
- MSVC Release builds check 58 public headers individually as C++17 and
  15 C headers again as C. The isolated probes, changed runtime units,
  journal and standalone example targets use /W4 /WX.
- A separate x64 Release build also set /W4 /WX globally for C and C++.
  The first build stopped at four C4996 warnings in three old test fixtures.
  Using literal-sized copies including the NUL fixed the three targets
  (3/3 tests). The full build passed; 198 compiler records across 60
  projects confirmed Release and both switches. No warnings suppressed.
- The original layout probe found 24 pairs of repeated blocks (12 or more
  significant lines) on 391aa82d and 11 on 52ce9687. All 58 public headers
  are reachable from the umbrella; the journal/admission cycle is gone.
  Checking the directives themselves shows 31/31 private cross-domain
  includes now use paths from the private src root, previously 0/28. This
  measures syntax, not the semantic equivalence of the remaining blocks.
- The legacy v10 seed setup failed once in CI; the retry passed. Keep the
  initial failure distinct from the retry. Execution traces include seed,
  phase, timing, environment and private fixture root. A local combined
  crash matrix exceeded 150 s. Splitting evidence and interrupted removals
  kept both sets of cases with the original 150 s limit per test.
- A later run passed 61/62: the execution matrix timed out at 150.41 s.
  The Python pipe reader raised MemoryError during the replay of a
  REQUOTE (10004). The first request had one fake send and a persisted
  rejection. The trace ends before the replay result. The full execution
  test passed separately on cf0e31d in 84.06 s with the same 150 s limit.
- In the next strict run, the execution matrix passed but two fixture
  setups failed (60/62 overall). A sell preceding a CLOSE interruption
  and a prior order in account replay were both unresolved with no
  retcode. The original temporary directories were missing on failure,
  so the underlying causes remain unknown. A deliberately obstructed
  first fake write reproduced the latter test's secondary error: it tried
  to read a nonexistent broker file after seeing RECONCILING alone.
  The fixture now requires 10008, barrier and pending quantity, keeps
  failed roots and traces file errors. Four valid prior histories and
  five sell / CLOSE revision 12 / restart / replay controls passed. No
  production retry, deadline or evidence requirement was changed.
- A subsequent full run on f88c3583 passed 61/62, including both setups.
  The evidence suite stopped at the 12 s child deadline on v12 replay
  after a valid v11 replay. The retained root had one fake call, two
  fills totalling 0.03 and a valid v12 checksum and witness pair. Five
  fresh roots replayed v11 and v12 in ten processes (149–330 ms each)
  without modifying the operation image or issuing another request.
  This does not establish a cause for the original timeout.

The final serial runs on f88c3583 passed **62/62** with runtime ON
(global /W4 /WX, 574.43 s) and **37/37** with runtime OFF (13.36 s).
The evidence suite took 45.28 s in that full run. No case was skipped
and no timeout was increased. A separate invocation of the three fake
runtime suites passed 85/85; those tests also run inside CTest, so the
counts are not additive. The green run does not explain the earlier
failures or establish a bound on execution time.

## After beta.1: separate execution planning task

First reproduce the reviewer's `check_slices.cpp` scenario on the actual
private state machine, using fake transport. This is a characterization
test, not permission to add a second OPEN to V1. Then design durable
additional entry and a separate [ExecutionPlanner](adr/0006-managed-trade-lifecycle.md).

Persist plan, leg and operation identities separately. A hedged leg needs
its own proved position identity and current ticket; a netting leg needs
an attributable allocation in a shared ledger. Refuse ambiguous ownership.
Persist the target, confirmed fills, pending and outstanding remainder,
stop state and next eligible slot. Anchor the interval to the first
confirmed fill. On restart reconcile first; skip expired slots rather
than sending a catch-up burst. Stop prevents new slices but leaves existing
exposure under management.

Test 0.03 as three 0.01 slices on a compatible grid, partial fills,
uncertainty on the second command blocking the third, restart, duplicate
keys, stop and closing just the remaining allocation. Use a new operation
identity only after reconciliation permits another side effect. Separately
exercise one failed leg of a grid or arbitrage plan: serialized Python
cannot guarantee simultaneous execution.
