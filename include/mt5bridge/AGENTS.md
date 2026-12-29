# Public ABI guide

`mt5bridge.hpp` is the recommended public C++ umbrella. `abi.h` is the core
plain-C ABI, `client.hpp` is the lightweight C++ consumer facade, and the
domain umbrellas are `market.h`/`market.hpp`, `trade.h`/`trade.hpp`,
`reconciliation.hpp`, and `dispatch.hpp`. Focused contracts live only under
`market/`, `trade/`, `reconciliation/`, and `dispatch/`. All focused headers
remain self-contained and none pulls in the heavy runtime.

- Keep `extern "C"` exports plain: pointers, integers, and UTF-8 strings.
- Do not add C++ containers, exceptions, `PyObject*`, `json_t*`, or ownership
  that depends on the caller's CRT.
- Returned text is owned by the DLL until `mt5bridge_free`; document ownership
  beside every new pointer result.
- `mt5bridge_last_error()` returns thread-local diagnostic text that remains
  valid until the next bridge call on that thread. It may return `nullptr`.
- Preserve the Windows x64 guard and the `MT5BRIDGE_API` import/export macro.
- `client.hpp` may use WinAPI and the C++ standard library, but must not include
  `Python.h`, Jansson, or link to `Python3::Python`.
- Plain-C domain headers use `.h`; C++ contracts use `.hpp`. Root-level files
  are umbrellas or core entry points, not forwarding aliases for leaf headers.
- `market/*.h` contains only POD requests/results, opaque buffer handles, and
  C callbacks. Keep it free of STL, exceptions, and Python/JSON dependencies.
  READY indicates transport only. Treat negative history_lag_ms as a reason,
  not an age; keep source time separate from local monotonic receipt.
  A shared source cannot certify a quote for a reader still behind its head.
  The C++ market Feed owns the only Client queue reader for its lifetime.
  Preserve raw access outside that claim and never send exceptions across C.
  A completed history read that reconnected is not a continuous live overlap.
  A shared terminal reset must reach slow pumps before retained old batches;
  those batches cannot prove the live boundary of the new connection.
  Keep the source rewrite total distinct from a reader's pending GAP. A
  queued rewrite must block repair even before the next pump delivers it.
- `trade/*.h` contains typed account, symbol, order-check, order, position, and
  deal PODs. Use `known_fields` masks to distinguish an absent MT5 field from
  a valid zero; never infer trading permissions from a related enum.
- Keep TradeManager optional. Resolve its versioned table on demand and check
  size and version before use. V1 caller-owned snapshots and events contain
  no pointers. A new layout requires a new table version. Maintain the old
  Client load path, C++17 example and Python adapter together.
- Include public headers by ownership: an umbrella includes its own domain
  descendants with relative quotes, a header includes another header in the
  same domain with relative quotes, and cross-domain or consumer-facing
  dependencies use the canonical `<mt5bridge/...>` path. Do not use `..`
  traversal in installed public headers.

When the ABI changes, update the C++ examples, `python/mt5bridge_py.py`, and
`docs/architecture.md` in the same change.
