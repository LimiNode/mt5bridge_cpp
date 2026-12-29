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
