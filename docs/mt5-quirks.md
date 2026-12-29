# MetaTrader 5 quirks and recovery references

This is a searchable registry, not a promise that every forum workaround is
universally correct. Each entry records the symptom, safe bridge behavior, and
the upstream reference to re-check when MT5 or the Python package changes.

| Tag | Symptom | Bridge rule | Reference |
| --- | --- | --- | --- |
| `history-warmup` | First history request returns no/partial data while the terminal synchronizes its local series | Retry bounded history reads; distinguish empty history from unavailable history; expose diagnostics | [CopyTicks](https://www.mql5.com/en/docs/series/copyticks), [MQL5 forum 393357/page69](https://www.mql5.com/en/forum/393357/page69) |
| `progressive-history-bootstrap` | A cold multi-year `CopyTicks` request may return the currently available suffix while synchronization continues from the requested anchor | For ranges of at least thirty days, issue bounded one-row probes while moving an adaptive frontier backward; fail closed after repeated no-progress probes, then let the normal paginator prove the exact result | [CopyTicks](https://www.mql5.com/en/docs/series/copyticks), [CopyTicksFrom](https://www.mql5.com/en/docs/python_metatrader5/mt5copyticksfrom_py) |
| `history-timeout` | Synchronization can time out or return a partial result, including MQL error 4403 | Treat non-empty transient pages as provisional: do not publish or advance the cursor until a clean inclusive replay; never infer completeness from `size > 0` | [MQL5 error codes](https://www.mql5.com/ru/docs/constants/errorswarnings/errorcodes), [CopyTicksRange](https://www.mql5.com/ru/docs/series/copyticksrange) |
| `ipc-transport` | Python API reports `RES_E_INTERNAL_FAIL_*` (`-10000` through `-10005`) or returns partial data with an IPC status | Preserve committed data, call `shutdown()`/`initialize()`, and retry only idempotent reads from the inclusive cursor. Invalidate continuity for every active symbol even if reinitialization fails; count successful reconnects | [Python last_error](https://www.mql5.com/en/docs/python_metatrader5/mt5lasterror_py), [MQL5 forum Python integration](https://www.mql5.com/en/forum/393357) |
| `series-sync` | Native series APIs expose an explicit synchronization state | Model warm-up as a state machine; do not retry every empty result forever | [Bars / series synchronization](https://www.mql5.com/en/docs/series/bars) |
| `python-history` | Python `copy_*` calls return `None` on failures and NumPy arrays on success | Convert `None` to classified bridge errors; copy numeric fields from the array buffer | [Python Integration](https://www.mql5.com/en/docs/python_metatrader5), [copy_ticks_from](https://www.mql5.com/en/docs/python_metatrader5/mt5copyticksfrom_py) |
| `side-effect-timeout` | `order_send()` can time out after the server accepted the order | Never resend an operation past its durable dispatch barrier; observe and reconcile | [Python order_send](https://www.mql5.com/en/docs/python_metatrader5/mt5ordersend_py) |
| `market-closed-preflight` | `symbol_info().trade_mode` may be FULL and `order_check()` may return success while `order_send()` returns `TRADE_RETCODE_MARKET_CLOSED` (`10018`) | Do not infer session-open state from trade mode, tick age, weekday, or order_check; only a complete consistent `10018` receipt establishes rejection. An incomplete result stays unresolved. Neither permits retry | [Symbol properties](https://www.mql5.com/en/docs/constants/environment_state/marketinfoconstants), [OrderCheck](https://www.mql5.com/en/docs/trading/ordercheck), [Python order_send](https://www.mql5.com/en/docs/python_metatrader5/mt5ordersend_py) |
| `tick-timestamp-ties` | Several ticks may share the same `time_msc` | Use an inclusive cursor and a full-payload boundary multiset; never use `time_msc + 1` pagination | [CopyTicksRange](https://www.mql5.com/ru/docs/series/copyticksrange) |
| `same-ms-order-instability` | MT5 may return equal-`time_msc` ticks in a different order between inclusive reads | Match consumed boundary payload multiplicities instead of skipping positional rows; regression-test rotated buckets | [MQL5 forum 396877/page42](https://www.mql5.com/en/forum/396877/page42), [CopyTicks unexpected results](https://www.mql5.com/en/forum/370322) |
| `copyticks-before-from` | `CopyTicks` may include rows older than the requested `from` boundary | Filter rows before the requested boundary and keep a regression for inclusive pagination | [MQL5 forum 413688/page27](https://www.mql5.com/en/forum/413688/page27) |
| `rates-calendar-boundaries` | D1/W1/MN1 bars follow broker/session calendars rather than fixed Unix periods; arbitrary millisecond requests also need an aligned first bar | Prove coverage only for fixed intraday timeframes, using ceil(`from`) and floor(`to`) aligned bars; expose D1/W1/MN1 as unproven and keep partial C++ results explicit | [CopyRatesRange](https://www.mql5.com/en/docs/python_metatrader5/mt5copyratesrange_py) |
| `poll-loss` | `symbol_info_tick()` returns only the current tick, so polling can miss updates | Use continuous history catch-up with `copy_ticks_from()` for reliable streams | [Python Integration](https://www.mql5.com/en/docs/python_metatrader5) |
| `independent-stream-order` | INFO and TRADE streams may be inserted into history out of timestamp order; a later-observed tick can have an earlier `time_msc` | Re-read a bounded overlap and reconcile by full-payload multiplicity; never treat the latest timestamp as a permanent high-water mark | [MQL5 forum 396877/page19](https://www.mql5.com/en/forum/396877/page19), [MQL5 forum 42122/page20](https://www.mql5.com/ru/forum/42122/page20) |
| `copyticks-lag` | `CopyTicks`/history synchronization can lag behind the live terminal and may take hundreds of milliseconds or longer | Keep periodic polling even when a cheap head hint is unchanged; use adaptive overlap and expose history lag | [MQL5 forum 342090/page57](https://www.mql5.com/ru/forum/342090/page57) |
| `timeout-with-data` | A non-empty `CopyTicks` result can still carry `ERR_HISTORY_TIMEOUT`/synchronization status | Inspect result and `last_error` together; retain data for reconciliation but do not emit a stable READY/caught-up state until a later confirmation succeeds | [CopyTicks](https://www.mql5.com/en/docs/matrix/matrix_initialization/matrix_copyticks), [MQL5 forum 396877/page43](https://www.mql5.com/en/forum/396877/page43) |
| `history-rewrite` | A running or freshly restarted terminal can expose different history for the same interval | Promise only best-effort lossless delivery relative to observable synchronized history; detect and report rewrites instead of claiming broker-level guarantees | [MQL5 forum 396877/page46](https://www.mql5.com/en/forum/396877/page46) |
| `ontick-coalescing` | `OnTick` is a market-state notification: a new event is not queued while another NewTick is pending/processing | Do not use an MQL `OnTick` bridge as an exchange-tick transport; use CopyTicks history reconciliation | [OnTick](https://www.mql5.com/en/docs/event_handlers/ontick), [OnTickMulti discussion](https://www.mql5.com/ru/forum/458908) |
| `multisymbol-view-not-atomic` | A multisymbol `OnTick`/state view can expose different symbols at different processing points | Keep raw grouped subscriptions non-coherent; reject snapshot delivery until common watermark/staleness semantics exist | [OnTickMulti discussion](https://www.mql5.com/ru/forum/458908), [MQL5 forum 370322](https://www.mql5.com/en/forum/370322) |
| `access-point-switch` | Automatic access-point changes can stall history or return `4403` until synchronization recovers | Back off after partial or failed polls. Require a clean pair of reads and recheck overlap before resuming; do not infer a healthy connection from a nonempty page | [MQL5 forum 42122/page49](https://www.mql5.com/ru/forum/42122/page49), [CopyTicks](https://www.mql5.com/ru/docs/series/copyticks) |
| `copyticks-latency` | CopyTicks initiates server synchronization and can block for a long time on poor connectivity | Never hammer the API at a fixed 10–20 ms cadence during recovery; use retry deadlines/backoff and publish diagnostics | [CopyTicks](https://www.mql5.com/ru/docs/series/copyticks) |
| `trade-reconciliation` | After a trading call, orders/deals/positions may become mutually consistent only after a delay; a timeout may arrive after server acceptance | Persist `dispatch_intent_persisted`, verify the immutable AccountKey and single-writer lease, then commit durable `dispatching` before the one `order_send`; reconcile by ticket/identifier graph and never resend after that barrier. Report `CONFIRMED`/`PENDING`/`NOT_OBSERVED`/`AMBIGUOUS` outcomes; `NOT_OBSERVED` never proves absence, does not end the operation lifetime, and never permits retry | [MT4Orders discussion](https://www.mql5.com/zh/forum/164943/page64), [order_send](https://www.mql5.com/en/docs/python_metatrader5/mt5ordersend_py) |
| `trade-request-id-scope` | `request_id` correlates the native request transaction but not every later order/deal/position transaction; Python does not expose `OnTradeTransaction` | Treat `request_id` as optional evidence in one operation, never as the trade identity; use the reconciliation graph | [OnTradeTransaction](https://www.mql5.com/en/docs/event_handlers/ontradetransaction), [TradeTransactions](https://www.mql5.com/en/code/22166) |
| `trade-result-tickets` | A successful market result may have `deal == 0` or only an order ticket, especially with external execution | Preserve `retcode`, `retcode_external`, `order`, and `deal`; reconcile later instead of promoting one field to position identity | [MqlTradeResult](https://www.mql5.com/en/docs/constants/structures/mqltraderesult), [MQL5 forum 271445](https://www.mql5.com/en/forum/271445) |
| `trade-history-ordering` | Deals and history orders can become visible in different phases; history order arrays are not chronological append-only queues | Use ticket-keyed snapshots and bounded overlap reconciliation; never use the last element as “the new order” | [MQL5 forum 357245](https://www.mql5.com/en/forum/357245), [MQL5 forum 454011](https://www.mql5.com/en/forum/454011), [MQL5 forum 97505/page11](https://www.mql5.com/en/forum/97505/page11) |
| `position-identity` | `POSITION_TICKET` and `POSITION_IDENTIFIER` have different semantics; pending/partial execution can change their relationships | Keep both fields separately and link history by `POSITION_IDENTIFIER`; never equate either with the bridge `TradeId` | [HistorySelectByPosition](https://www.mql5.com/en/docs/trading/historyselectbyposition), [MQL5 forum 77142/page6](https://www.mql5.com/en/forum/77142/page6) |
| `trade-partial-fill` | One request may produce multiple deals and a pending remainder; cancel may preserve an earlier fill | Model one logical operation with a deal set and explicit remaining volume, not one final ticket | [MQL5 trade transactions](https://www.mql5.com/en/docs/event_handlers/ontradetransaction), [MQL5 forum 357245](https://www.mql5.com/en/forum/357245) |
| `trade-account-mode` | Hedging keeps separate positions while netting combines logical trades into one position; manual/SL/TP changes can interfere | V1 requires isolated, provable ownership. Reject ambiguous attribution; multiple owners are a future design | [MQL5 position properties](https://www.mql5.com/en/docs/constants/tradingconstants/positionproperties), [HistorySelectByPosition](https://www.mql5.com/en/docs/trading/historyselectbyposition) |
| `trade-hedge-permission` | `ACCOUNT_MARGIN_MODE_RETAIL_HEDGING` describes position accounting, not whether opposite positions are permitted; the Python `account_info()` record may omit `ACCOUNT_HEDGE_ALLOWED` | Keep `hedge_allowed` unknown unless the backend reports the dedicated field; use the account `known_fields` mask and never infer permission from `margin_mode` | [Account properties](https://www.mql5.com/en/docs/constants/environment_state/accountinformation), [Python account_info](https://www.mql5.com/en/docs/python_metatrader5/mt5accountinfo_py) |
| `trade-execution-mode` | `SYMBOL_TRADE_MODE` (direction permission) and `SYMBOL_TRADE_EXEMODE` (request/instant/market/exchange execution) are different values; filling rules depend on execution mode | Expose both fields and require `trade_exemode` to be known before resolving FOK/IOC/RETURN/BOC; do not substitute `trade_mode` | [Symbol properties](https://www.mql5.com/en/docs/constants/environment_state/marketinfoconstants), [Python symbol_info](https://www.mql5.com/en/docs/python_metatrader5/mt5symbolinfo_py) |
| `order-check-result-shape` | `MqlTradeCheckResult` has no `retcode_external`; that field belongs to `MqlTradeResult` returned by `order_send` | Keep typed `order_check` limited to the documented check-result fields; preserve `retcode_external` in the durable send result | [MqlTradeCheckResult](https://www.mql5.com/en/docs/constants/structures/mqltradecheckresult), [MqlTradeResult](https://www.mql5.com/en/docs/constants/structures/mqltraderesult) |
| `trade-filling-mode` | FOK/IOC/RETURN support depends on symbol execution and filling capabilities; RETURN is forbidden for some market execution modes | Require an explicit compatible policy, FOK/IOC by mask for Market execution. An advisory `order_check` is neither mandatory dispatch authority nor a reservation | [Symbol properties](https://www.mql5.com/en/docs/constants/environment_state/marketinfoconstants) |
| `trade-closeby-capability` | `CloseBy` is available only when the symbol permits `SYMBOL_ORDER_CLOSEBY`, normally on hedging accounts | Expose the capability explicitly and preserve both `ORDER_POSITION_BY_ID` and `DEAL_ENTRY_OUT_BY` links | [Symbol properties](https://www.mql5.com/en/docs/constants/environment_state/marketinfoconstants), [Close By](https://www.mql5.com/en/docs/trading/closeby) |
| `trade-account-switch` | The terminal account can change between baseline, send, and reconciliation | Bind an immutable `(server, login)` AccountKey; require matching account capabilities and a single-writer lease before durable `dispatching`; block a side effect on mismatch and suspend reconciliation with `ACCOUNT_MISMATCH`; scope graph keys by AccountKey | [Account properties](https://www.mql5.com/en/docs/constants/environment_state/accountinformation) |
| `trade-reconciliation-lifetime` | History/deal visibility can lag beyond an initial wait deadline | Emit `NOT_OBSERVED` only as a time-bounded observation, keep the journal operation unresolved, and allow later snapshots/reconnect/restart to reconcile it; never retry automatically | [MQL5 forum trade synchronization](https://www.mql5.com/en/forum/393733/page1723) |
| `trade-partial-retcode` | `DONE_PARTIAL` has different terminality under IOC versus RETURN | Classify with operation kind, filling/execution mode, and observed remainder: IOC may cancel the remainder, RETURN may leave it active | [Trade return codes](https://www.mql5.com/en/docs/constants/errorswarnings/enum_trade_return_codes), [Symbol properties](https://www.mql5.com/en/docs/constants/environment_state/marketinfoconstants) |
| `trade-event-overflow` | `OnTradeTransaction` delivery is out of order and the terminal queue holds only 1024 events | The Python backend has no native transaction queue. V1 uses bounded local events; recover from GAP via retained snapshots | [OnTradeTransaction](https://www.mql5.com/en/docs/event_handlers/ontradetransaction) |
| `python-no-native-async` | The Python package exposes synchronous `order_send` but not terminal `OrderSendAsync` or transaction callbacks | Implement caller-asynchronous behavior with a dedicated worker only; call it Python-backed async, not terminal-native async | [Python Integration](https://www.mql5.com/en/docs/python_metatrader5), [OrderSendAsync](https://www.mql5.com/en/docs/trading/ordersendasync) |
| `cpython-restart` | Binary extension modules may retain process-global state across `Py_FinalizeEx()` | Do not promise restart-in-process until a 100-cycle packaged-runtime/live-terminal acceptance test passes; prefer a worker process if unstable | [CPython initialization/finalization](https://docs.python.org/3/c-api/init.html) |
| `two-read-insertion` | The forward page sees A while the clean tail already sees AB | Count full-payload occurrences across both reads independently from the committed cursor; do not skip tail-only rows | [Equal ticks](https://www.mql5.com/ru/forum/42122/page20), [reproduction](beta1-qualification.md#a1--realtime-publication-base-391aa82d) |
| `split-source-clock` | Host-time history can be nonempty while the observed terminal head is hours ahead | Cross-check the head against full rows and IPC completion; mark the clock uncertain, never apply a fixed timezone shift | [Python UTC contract](https://www.mql5.com/en/docs/python_metatrader5/mt5copyticksfrom_py), [build 6416 measurement](beta1-qualification.md) |
| `ready-without-quote` | Transport is READY with an empty source or lagging logical reader | Use signed negative reasons for absent or unverified data; sample again after draining | [Latest tick](https://www.mql5.com/en/docs/python_metatrader5/mt5symbolinfotick_py), [bridge diagnostics](market-data-api.md#is-this-a-current-quote) |
| `quiet-age-freeze` | The last tick leaves the overlap while the source stays quiet | Recompute age at diagnostic read using monotonic elapsed time and UTC checks; silence is not proof of market closure | [CopyTicks](https://www.mql5.com/en/docs/series/copyticks), [clock probe](../tests/quote_clock_test.cpp) |

## Implementation and evidence index

Reviewed 2026-12-29 against the [beta.1 measurements](beta1-qualification.md).
The links above identify upstream contracts or reports, not a guarantee across
brokers. Owners below are source paths relative to `src/` or
`include/mt5bridge/`; tests are in `tests/`. Abbreviations refer to
[RT](../tests/test_fake_mt5_runtime.py), [overlap](../tests/test_realtime_overlap.py),
[clock](../tests/test_realtime_clock.py), [typed](../tests/test_trade_observation.py),
[session](../tests/managed_session_test.py) and [SDK](../tests/managed_sdk_test.py).
These tests use fakes unless explicitly noted.

| Tag | Owner | Evidence or open qualification |
|---|---|---|
| `history-warmup` | market/history.cpp | RT: short-page progress, empty then data; inspect_demo_market.py: two incomplete AUDJPY windows, cause unconfirmed. Equal empty arrays do not establish coverage |
| `progressive-history-bootstrap` | market/history.cpp | RT: moving and stalled frontiers; cold multi-year terminal not qualified |
| `history-timeout` | market/history.cpp | RT: repeated partial 4403 never commits |
| `ipc-transport` | market/history.cpp, market/subscriptions.cpp, market/continuity.hpp | tick_continuity_test.cpp and test_realtime_clock.py: successful and exhausted retry, slow and cross-symbol readers; verify actual server/account independently after a real reconnect |
| `series-sync` | market/history.cpp | RT: empty probes; Python does not certify the native synchronization flag |
| `python-history` | market/python_market.cpp | RT: transient None, empty and invalid array conversion |
| `side-effect-timeout` | dispatch/one_shot_backend.cpp | session: crash after entry; SDK: uncertain result and restart |
| `market-closed-preflight` | trade/python_dispatch_transport.cpp | SDK: complete 10018 versus truncated or contradictory receipt; no real send |
| `tick-timestamp-ties` | market/realtime_ledger.hpp | overlap: identical copies and dense tied page |
| `same-ms-order-instability` | market/history.cpp, market/subscriptions.cpp | RT: rotated page; overlap: rotated growing bucket |
| `copyticks-before-from` | market/history.cpp | RT: rows before requested from discarded |
| `rates-calendar-boundaries` | market/history.cpp, market/bars.hpp | RT: alignment/calendar; terminal_bars_test.cpp: M1/M5 interior hole |
| `poll-loss` | market/subscriptions.cpp | RT: dense catch-up; no exchange-level guarantee |
| `independent-stream-order` | market/realtime_ledger.hpp | overlap: insertion, delete and restore; limited to retained history |
| `copyticks-lag` | market/quote_clock.hpp | clock: quiet and mixed timelines |
| `timeout-with-data` | market/subscriptions.cpp | overlap: 4403/IPC does not spend publication credit |
| `history-rewrite` | market/subscriptions.cpp, market/realtime_ledger.hpp, market/continuity.hpp | overlap: late insertion even on forward-only catch-up; tick_continuity_test.cpp: pending GAP blocks repair; changes outside both reads remain invisible |
| `ontick-coalescing` | market/subscriptions.cpp | History-driven; no native OnTick event-count claim or test |
| `multisymbol-view-not-atomic` | market/feed.hpp | market_feed_test.cpp: quiet peer, age, skew, cutoff |
| `access-point-switch` | market/subscriptions.cpp | Synthetic IPC/4403 only; live access-point migration untested |
| `copyticks-latency` | runtime/runtime_lane.cpp | benchmark_realtime.py: 2/8/32, slow first page and stalled reader |
| `trade-reconciliation` | trade/managed_session.cpp | session: order-first, delayed deals and disputed zero |
| `trade-request-id-scope` | reconciliation/graph.hpp | RT: result bindings; no terminal callback correlation test |
| `trade-result-tickets` | trade/python_dispatch_transport.cpp | session: order-first; RT: signed external code |
| `trade-history-ordering` | trade/managed_session.cpp | SDK: reorder two histories after ten closed TradeIds |
| `position-identity` | dispatch/managed_ownership.cpp | SDK: reticket 7110 → 8110 with identifier 7010 |
| `trade-partial-fill` | dispatch/managed_trade_owner.cpp | SDK: split deals, reduction and RETURN remainder |
| `trade-account-mode` | dispatch/managed_ownership.cpp | session: isolated netting and hedging; no shared netting ownership |
| `trade-hedge-permission` | bridge/mt5_bridge.cpp | typed: explicit versus missing permission |
| `trade-execution-mode` | dispatch/typed_managed_open_validation.cpp | session: Market, Instant, Request and Exchange; real execution untested |
| `order-check-result-shape` | bridge/mt5_bridge.cpp | typed: incomplete advisory result rejected |
| `trade-filling-mode` | dispatch/typed_managed_open_validation.cpp | session: filling masks, invalid policy and RETURN controls |
| `trade-closeby-capability` | bridge/mt5_bridge.cpp | typed: CloseBy bit; V1 cannot submit CloseBy |
| `trade-account-switch` | trade/managed_runtime.cpp | session: account and lease loss; external writers remain possible |
| `trade-reconciliation-lifetime` | trade/managed_worker.cpp | SDK: late signal, restart and delayed RETURN |
| `trade-partial-retcode` | dispatch/managed_trade_owner.cpp | session: cancellation races and interrupted REMOVE |
| `trade-event-overflow` | trade/managed_worker.cpp | managed_sdk_lifecycle_test.cpp: V1 GAP and snapshot; not OnTradeTransaction |
| `python-no-native-async` | trade/managed_worker.cpp | SDK: busy, stop and callback shutdown; no concurrent broker submission |
| `cpython-restart` | bridge/mt5_bridge.cpp | owned_runtime_smoke.cpp; packaged live 100-cycle run outstanding |
| `two-read-insertion` | market/realtime_ledger.hpp | overlap: A/AB → AB/AB and A/AB → AC/ABC |
| `split-source-clock` | market/python_tick_head.hpp, market/quote_clock.hpp | clock and inspect_demo_market.py: three real split-clock symbols |
| `ready-without-quote` | market/subscriptions.cpp | clock: empty, late member, outstanding same-ms batch |
| `quiet-age-freeze` | market/quote_clock.hpp | quote_clock_test.cpp: weekend/UTC step; clock: pause beyond tail |

## Realtime interpretation rule

Realtime delivery is **best-effort lossless relative to the observable,
synchronized MT5 history**. It is not a broker-level guarantee: MT5 may insert,
reorder, delay, or rewrite history after a tick was observed. The source must
therefore poll an overlap window, reconcile complete tick payloads with
multiplicity, keep explicit partial/reconnecting diagnostics, and expose
consumer overflow separately from source/history inconsistency.

## Search playbook

Use these terms when investigating a new symptom:

```text
site:mql5.com/en/forum MetaTrader5 copy_ticks first request empty
site:mql5.com/en/forum MetaTrader5 history synchronization timeout Python
site:mql5.com/en/forum MetaTrader5 copy_rates None
site:mql5.com/en/docs/python_metatrader5 copy_ticks_from last_error
```

When a workaround is confirmed, add a row with the observed terminal build,
Python package version, reproduction, bounded recovery rule, and link. Keep the
implementation in the bridge reliability layer rather than copying a version
check into every consumer.
