#pragma once

/// \file manager.h
/// \brief Optional, versioned C interface to the bounded demo TradeManager.

#include "common.h"

/// \brief Independent of the base DLL ABI and the observation API version.
#define MT5BRIDGE_MANAGER_API_V1 1u
/// \brief Immutable quantity unit for every V1 command and snapshot.
#define MT5BRIDGE_NANOLOTS_PER_LOT UINT64_C(1000000000)

#ifdef __cplusplus
extern "C" {
#endif

/// \brief Session identities are process-local values, not pointers or resend tokens.
typedef uint64_t Mt5ManagerHandle;

/// \brief Call results concern local submission, not broker outcomes.
enum Mt5ManagerCall {
    MT5_MANAGER_OK = 0, MT5_MANAGER_INVALID = -1, MT5_MANAGER_STOPPED = -2,
    MT5_MANAGER_BUSY = -3, MT5_MANAGER_UNAVAILABLE = -4, MT5_MANAGER_FAILURE = -5
};

/// \brief Only these typed operations are available. REFRESH has no side effects.
enum Mt5ManagerAction {
    MT5_MANAGER_REFRESH = 0, MT5_MANAGER_OPEN = 1, MT5_MANAGER_CLOSE = 2,
    MT5_MANAGER_CANCEL = 3
};

/// \brief Validated command policies; no implicit defaults for a missing field.
enum Mt5ManagerSide { MT5_MANAGER_BUY = 1, MT5_MANAGER_SELL = 2 };
/// \brief Values intentionally differ from MT5 so a zero-filled command is invalid.
enum Mt5ManagerFilling { MT5_MANAGER_FOK = 1, MT5_MANAGER_IOC = 2, MT5_MANAGER_RETURN = 3 };
/// \brief The caller must pin the execution mode it expects the broker to support.
enum Mt5ManagerExecution {
    MT5_MANAGER_MARKET = 1, MT5_MANAGER_INSTANT = 2, MT5_MANAGER_REQUEST = 3,
    MT5_MANAGER_EXCHANGE = 4
};

/// \brief Read-only state; local blocking never proves broker rejection.
enum Mt5ManagerStatus {
    MT5_MANAGER_OFFLINE = 0, MT5_MANAGER_IDLE = 1, MT5_MANAGER_PREPARED = 2,
    MT5_MANAGER_BLOCKED = 3, MT5_MANAGER_INVALID_INTENT = 4, MT5_MANAGER_RECOVERY_FAILED = 5,
    MT5_MANAGER_REJECTED = 6, MT5_MANAGER_RECONCILING = 7, MT5_MANAGER_PARTIAL = 8,
    MT5_MANAGER_FILLED = 9, MT5_MANAGER_CONFLICT = 10, MT5_MANAGER_CLOSED = 11,
    MT5_MANAGER_CANCELLED = 12,
    MT5_MANAGER_DISPATCHING = 13 ///< Barrier committed; no broker outcome is known yet.
};

/// \brief What the observation can establish about broker execution.
enum Mt5ManagerCertainty {
    MT5_MANAGER_UNCONFIRMED = 0, MT5_MANAGER_CONFIRMED = 1, MT5_MANAGER_UNCERTAIN = 2
};

/// \brief Snapshot of aggregate position state, separate from the most recent order.
enum Mt5ManagerTradeState {
    MT5_MANAGER_FLAT = 0, MT5_MANAGER_OPENING = 1, MT5_MANAGER_HOLDING = 2,
    MT5_MANAGER_REDUCING = 3, MT5_MANAGER_COMPLETE = 4, MT5_MANAGER_UNRESOLVED = 5
};

/// \brief Zero initialize, set struct_size and pin a DEMO account and one stable absolute root.
/// \note UTF-8 input strings are borrowed only during start(). No credentials are accepted.
typedef struct Mt5ManagerOptionsV1 {
    uint32_t struct_size;
    uint32_t event_capacity; ///< 2..1024, including a possible GAP record.
    uint64_t login;
    const char *server_utf8;
    const char *directory_utf8; ///< Same stable journal root for every writer of this account.
} Mt5ManagerOptionsV1;

/// \brief Zero initialize unused fields. Operation 1 is OPEN, subsequent IDs are consecutive.
/// \note CLOSE derives its side and target. CANCEL removes only the preceding live remainder.
typedef struct Mt5ManagerIntentV1 {
    uint32_t struct_size;
    uint32_t action;
    uint64_t trade_id;
    uint64_t operation_id;
    uint64_t nanolots;
    const char *symbol_utf8; ///< OPEN only. Copied before submit returns.
    uint32_t side; ///< OPEN only.
    uint32_t filling;
    uint32_t execution;
    uint32_t has_deviation; ///< Exactly 1 on INSTANT/REQUEST, otherwise 0.
    uint32_t deviation_points;
    uint32_t reserved;
} Mt5ManagerIntentV1;

/// \brief Copied output. Zero broker IDs mean no such evidence, never assumed tickets.
typedef struct Mt5ManagerSnapshotV1 {
    uint64_t revision; ///< Session-local monotonic event sequence.
    uint64_t command_id; ///< Most recent processed host command; zero for startup.
    uint64_t command_trade_id; ///< Requested pair; may differ from the blocking current trade.
    uint64_t command_operation_id;
    uint64_t trade_id; ///< On recovery: active trade, else greatest terminal TradeId.
    uint64_t operation_id;
    uint64_t requested_nanolots;
    uint64_t executed_nanolots; ///< Confirmed deals of this operation, not a result echo.
    uint64_t open_nanolots;
    uint64_t pending_nanolots; ///< Quantity still unresolved on the source order.
    uint64_t order_ticket;
    uint64_t deal_ticket; ///< Bound deal, not necessarily every contributing ticket.
    uint64_t position_identifier;
    uint64_t position_ticket; ///< Current target when proved; never inferred from identifier.
    uint32_t action;
    uint32_t status;
    uint32_t trade_state;
    uint32_t certainty;
    uint32_t retcode;
    uint32_t barrier_reached; ///< A send is possible, not necessarily attempted or acknowledged.
    uint32_t needs_reconciliation;
    uint32_t command_complete; ///< Local command handled, not necessarily terminal.
    uint32_t command_action; ///< Most recent processed input, not necessarily the retained action.
    uint32_t command_status; ///< Command outcome (including duplicates), retained across observations.
} Mt5ManagerSnapshotV1;

/// \brief GAP is followed by a fresh copy of the latest retained snapshot.
enum Mt5ManagerEventKind { MT5_MANAGER_EMPTY = 0, MT5_MANAGER_SNAPSHOT = 1, MT5_MANAGER_GAP = 2 };

/// \brief Host-owned event: no Python references, allocator or callbacks cross the DLL.
typedef struct Mt5ManagerEventV1 {
    uint32_t kind;
    uint32_t command_event; ///< Nonzero only for an update produced by a host command.
    uint64_t last_delivered_revision; ///< Meaningful on GAP.
    Mt5ManagerSnapshotV1 snapshot; ///< Meaningful on SNAPSHOT.
} Mt5ManagerEventV1;

/// \brief V1 function pointers remain valid only while the same DLL is loaded.
/// \note Functions return Mt5ManagerCall. Use mt5bridge_last_error on failure.
typedef struct Mt5ManagerApiV1 {
    uint32_t version;
    uint32_t struct_size;
    /// \brief Synchronously starts recovery; failure never publishes a handle.
    int (*start)(const Mt5ManagerOptionsV1 *, Mt5ManagerHandle *);
    /// \brief Accepts at most one asynchronous command. BUSY accepts nothing.
    int (*submit)(Mt5ManagerHandle, const Mt5ManagerIntentV1 *, uint64_t *command_id);
    /// \brief Copies the latest state independently of event continuity.
    /// \note On FAILURE a nonzero revision is historical context only, never current evidence.
    int (*snapshot)(Mt5ManagerHandle, Mt5ManagerSnapshotV1 *);
    /// \brief Nonblocking, one host-thread consumer. EMPTY if nothing is ready.
    int (*poll)(Mt5ManagerHandle, Mt5ManagerEventV1 *);
    /// \brief Idempotently closes admission and joins the session worker.
    int (*stop)(Mt5ManagerHandle);
} Mt5ManagerApiV1;

/// \brief Resolves the optional extension without changing the existing ABI.
/// \param size Must equal sizeof(Mt5ManagerApiV1); output is caller owned.
/// \return MT5_MANAGER_OK or a negative call status.
MT5BRIDGE_EXPORT int mt5bridge_manager_api_v1(uint32_t size, Mt5ManagerApiV1 *api);

#ifdef __cplusplus
}
#endif
