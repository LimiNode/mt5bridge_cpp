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

For each captured head: zero hits in the 10-second host window and exactly
one in the source window in Python from/range and DLL history. The head changed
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
