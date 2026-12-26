# Canonical typed managed OPEN request and journal binding v1

## Status and authority boundary

Historical scope of the v1 envelope, following #85 and merged #86.
The private codec is now `ManagedRequestBinding` and the sealed factory
value is `CanonicalManagedRequest`. They also serve later nanolot DEAL,
position-targeted CLOSE and RETURN-remainder REMOVE versions without
changing the original `MT5TOPEN` wire magic. For current behavior see the
[manager guide](managed-trade-manager.md). The following v1 rules describe
the initial slice only: Market Execution plus explicitly
requested FOK/IOC only. No manager integration, order submission, public ABI,
production CLOSE/INOUT or B3E activation. No live/demo terminal is used.

`make_typed_managed_open_request(key, intent, snapshot, concrete_lease)` accepts
the typed whole-lot intent and a sealed runtime-created snapshot, never JSON,
a capability POD, module, normalization, callback or timestamp. Under the real
account capability it checks snapshot namespace/epoch/runtime/age and the
empty-symbol guard, then reuses #85 validation. The actual shared Python
decoder must agree with the immutable tuple before the factory constructs
`CanonicalManagedRequest`. The lease-owning session can also invoke its
private factory with a verified target. Copies of the fields or historical
decoded bytes cannot reconstruct the sealed value.

`persist_managed_request()` requires the same anchored store/lease
directory and still-current source. It calls the existing `OperationJournal`
to create a revision-1 queued/created record. It does **not** prepare the owner,
attach an observation descriptor or open the dispatch barrier. An interrupted
later owner preparation remains blocked by the existing recovery rules. A
duplicate durable key is a conflict, not idempotent submission or resend.

All interacting managers for one account must use one stable shared journal
directory. Windows fencing excludes competing bridge writers within that
namespace, not writers using independent roots and not manual/external trading.
The collector's 1000 ms bound and double scans remain local observations, not
an atomic broker snapshot or permanent pure-OPEN proof.

## Versioned inner encoding

The outer `MT5JNL01` journal is **v7**, adding an immutable u32 request encoding
after the settlement mode: `0` for opaque bytes, `1` for typed managed OPEN.
Versions v1-v6 always decode as opaque, even if their bytes begin with typed
magic. No payload prefix can upgrade historical data to the typed contract.
The existing bounded payload, checksum, CAS, temporary-file flush and atomic
replacement are reused. Inside explicitly typed `request_payload`, requests
use the following little-endian v1 envelope:

| Field group, in wire order | Encoding / requirement |
| --- | --- |
| Magic | 8 bytes `MT5TOPEN`; invalid/truncated magic in an explicitly typed record fails closed |
| Binding version, flags | u32 `1`, u32 `0`; unknown values fail closed |
| Quantity-domain version | u32 `1`: one logical unit is **one lot** |
| Price policy, deviation policy | u32 `0`, u32 `0`: not applicable for this Market request; future modes need a reviewed version/tag, not ignored optional fields |
| OperationKey | u32-length UTF-8 server, u64 login/trade ID/operation ID |
| Symbol, side, logical volume | u32-length UTF-8 symbol, u32 BUY/SELL enum, u64 whole lots |
| Broker volume | u64 numerator, u32 decimal scale, u64 step numerator |
| Execution, filling | u32 Market (`2`), u32 FOK (`0`) or IOC (`1`) |
| Observed policy | Five u32 values: account margin/trade modes, symbol trade mode, order/filling masks |
| Observed canonical bounds | Three u64 values: min, max, directional limit (`0` = reported no numeric cap) |
| Historical source namespace | u32-length UTF-8 anchored lease directory, at most 2048 bytes; replay never opens it |
| Historical source epoch / runtime | Two positive u64 values; not current authority after restart |
| Canonical request JSON | u32-length exact retained bytes |

Total envelope size is at most 8192 bytes. Server/symbol retain existing POD
identity bounds. Invalid UTF-8, NUL/controls, bad lengths, unsupported policy,
noncanonical decimal domain, mismatched whole-lot mapping, non-grid limits,
overflow, ambiguous quantity, trailing bytes and noncanonical JSON are rejected.
The native decoder returns only a plain **historical** tuple. Checksums and
structural validity do not authenticate a caller or create a factory capability.
The journal assumes trusted storage/writers; this is not a signature against a
filesystem owner who can replace the entire record and recompute its checksum.

## Canonical broker request and actual Python decoding

For one BUY whole lot with broker step 0.01 and FOK:

```json
{"action":1,"type":0,"symbol":"EURUSD","volume":1.00,"type_filling":0}
```

One logical unit does **not** become 0.01 lots or 100 owner units. Volume is
rendered from canonical integer quotient/remainder with an ASCII decimal point,
never from floating-point formatting; scale zero still emits `.0`. Key order
is fixed. UTF-8 symbol bytes are retained and quote/backslash escaped. There is
no caller overlay, position/position_by, price, deviation or pending-order field.

`runtime::decode_dispatch_request()` is shared by the actual Python transport
and the factory's admitted round-trip check. It validates/extracts the retained
typed JSON, calls the existing Python `json.loads`, then requires exactly five
keys, exact integer enum types/values, exact size-aware symbol text and an actual
Python float whose B2 canonical quantity matches the retained broker numerator.
It never submits. Legacy JSON payloads retain the existing JSON/shape path.
The legacy private manager rejects typed-looking raw input before preparation,
explicitly typed recovery at startup, and typed or typed-looking pending input
before admission. The transport also rejects typed submission; only the shared
decoder is available to the factory. No typed request can reach `order_send`
through this older path. Typed manager wiring and fresh pre-barrier collection
belong to the next PR.

Lock order stays account capability -> runtime admission/trade-critical lane ->
GIL. Runtime generation is checked inside admission. The factory checks source
currentness again after that decoder returns. Call these helpers before taking
the runtime lane/GIL; they are not a manager callback under an already-held lane.

## Immutable CAS and replay

- Native file-store commit/load/scan validate an explicitly typed envelope and
  exact outer key, OPEN/legacy settlement discriminator and logical descriptor
  volume. Invalid entries invalidate the complete scan.
- From the **first** durable revision, typed request bytes cannot change, even
  to another structurally valid tuple. Neither typed->legacy downgrade nor
  legacy->typed upgrade is allowed by CAS. Raw legacy records remain legacy;
  the typed replay helper rejects them rather than inferring factory provenance.
- Typed raw-store CAS must follow the existing journal/lifecycle transitions,
  retain committed fencing and never reactivate a terminal operation or rewind
  a dispatch barrier. Creation requires revision 1, `created/queued`, without
  result, descriptor, bindings, fencing or settled volume. A `submitting` outcome
  cannot become `rejected` without persisted result bytes. Legal result
  progression and same-state incremental partial
  settlement remain possible; this is not a new source of settlement authority.
- A typed descriptor can be attached once at the normal pre-dispatch edge.
  After attachment, its identity, quantity, predicates and settled-state target
  cannot change or disappear. The existing baseline-only rebase remains legal
  at `dispatch_intent_persisted/prechecking`, preserving restart recovery.
  Existing immutable result-source tuple checks remain in force.
- `revalidate_managed_request_record()` compares historical intent with a
  newly collected, still-current snapshot under the real lease. It requires
  empty symbol books and exact relevant policy/domain/bounds, not merely
  continued numerical compatibility. Historical epoch/runtime values are not
  rewritten or interpreted as fresh authority. A pre-barrier terminal state
  cannot be reactivated.
- A valid record at/past `dispatching` returns **reconcile_only**. Decoding,
  fresh source or rereading the journal creates no factory value, permit or
  replacement attempt. The normal barrier independently rejects a second
  admission. Manager-level pre-barrier recollection is the **next** PR.

## Verification and remaining functional gap

Windows Release native tests run the real DLL-owned Python lifecycle and real
Windows file store/lease against a dependency-free fake. They cover BUY/SELL x
FOK/IOC, deterministic bytes, escaped UTF-8 symbol, whole-lot mapping, exact
decoder field substitution, each bound field/JSON byte, unknown versions/tags,
truncation/trailing/oversize, native CAS conflicts, legacy replay, descriptor
immutability/legal rebase, file-store recreation before/after the barrier,
interrupted replacement and corruption with a recomputed outer checksum.
Every new scenario must leave `order_send` count at zero.

Corrective compatibility tests load four golden v6 files written by the
unmodified pre-#87 production codec at `61e7cd906684ecee117bc2db76c0dc46fe65eeb2`
with payloads `M`, `MT5`, `MT5TOPx` and `MT5TOPEN`. Load and reopened full scan
retain their exact opaque bytes. Unknown v7 encodings and malformed explicitly
typed payloads fail closed even with recomputed checksums. Actual private-manager
fake-MT5 tests check fresh and recovered typed rejection before the barrier;
the legacy positive integration suite remains enabled.

This suite is not an end-to-end trade or process-kill fault campaign. Existing
raw-path cross-process integration tests still run in full CTest, but do not
prove typed manager integration. The next separately reviewed PR must wire
these values into `PrivateTradeManager`, recollect/revalidate immediately before
the existing barrier, actually send once to fake MT5, reconcile evidence and
prove restart preserves a total send count of **one**, including partial IOC,
rejection, uncertain/malformed transport, external exposure and crash boundaries.
Only after that first Market vertical path: INSTANT -> REQUEST -> EXCHANGE.
