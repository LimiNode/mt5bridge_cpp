# Trade implementation guide

This directory owns typed trade observation conversion and the private broker
transport adapter. Python-backed files are compiled only into `mt5_bridge`;
they must use the shared runtime admission and GIL ownership rules.

Keep dispatch orchestration in `src/dispatch/` and interpreter lifecycle in
`src/runtime/`. Private headers remain beside their implementation files.

`managed_runtime.cpp` uses the private `runtime_entry.hpp` gate. Keep
generation checks and the trade-critical lane around one synchronous
dispatch. Native source checks run before the GIL, Python references must
die inside it, and observations use the existing typed readers with their
own admission. Never call those readers recursively from an admitted action.

The managed OPEN capability collector takes only identity and a concrete
Windows lease. Its strict Python reader creates plain data; only the bridge's
runtime-admitted wrapper constructs the immutable source snapshot. Never add
caller-POD/module/normalization restoration as an authority path. Collection
success is not OPEN admission: any existing symbol position/order blocks a new
unencumbered OPEN, and age/runtime-generation/fencing checks do not exclude
external trading. The request factory may persist an immutable queued record,
but manager dispatch requires separately reviewed pre-barrier recollection.

The typed OPEN request factory consumes only the sealed collector snapshot and
concrete lease, never caller JSON/PODs. Its canonical request is distinct from
historical decoded binding data. Shared Python request decoding must validate
the exact tuple before persistence and defensively before any later send.
Factory persistence creates only a queued journal record; it is not manager
preparation or a dispatch permit. Only the leased ManagedSession may use the
checked path after pre-barrier recollection. Its worker owns the session;
never hold an event mutex during journal work, Python entry or worker joins.
The legacy transport must reject typed submission, while the shared decoder
remains available for the factory's no-send round trip. Interpret typed bytes
only when the journal record carries an explicit encoding (v7 or newer).
