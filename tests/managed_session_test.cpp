/// \file managed_session_test.cpp
/// \brief Runs one manager process with the real DLL, leases, journal and embedded fake.

#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include "dispatch/file_journal_store_test_support.hpp"
#include "trade/managed_session.hpp"

#include <mt5bridge/abi.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
using namespace mt5bridge;
using namespace mt5bridge::trade;

/// \brief Revision after which to terminate without running destructors.
std::uint64_t crash_revision = 0;

/// \brief Pause exactly once at the durable, non-resendable CLOSE barrier.
bool expire_after_barrier = false;

/// \brief Optional stop between the journal receipt and the OPEN settlement CAS.
std::string opening_boundary;

/// \brief Stop only on a real durable B3 write, not an idempotent read.
void on_opening_write(const char *stage) {
    if (opening_boundary == stage)
        std::_Exit(73);
}

/// \brief Stops after the real journal CAS, before returning to the state machine.
void on_commit(const OperationRecord &record) {
    std::cerr << "commit trade=" << record.key.trade_id << " op=" << record.key.operation_id
              << " revision=" << record.revision
              << " journal=" << static_cast<int>(record.journal_state)
              << " operation=" << static_cast<int>(record.operation_state)
              << " barrier=" << journal_at_least_dispatching(record.journal_state)
              << " result=" << !record.result_payload.empty()
              << " source_revision=" << record.result_source_revision
              << " settled=" << record.settled_volume << '\n';
    if (expire_after_barrier && record.key.operation_id == 3 &&
        record.journal_state == JournalState::dispatching) {
        using namespace std::chrono;
        expire_after_barrier = false;
        const auto start = steady_clock::now();
        std::this_thread::sleep_for(milliseconds(1200));
        std::cerr << "after durable dispatching delay_ms="
                  << duration_cast<milliseconds>(steady_clock::now() - start).count() << '\n';
    }
    if (crash_revision == record.revision ||
        (record.order_first && !record.settled_volume &&
         ((opening_boundary == "proof" && record.order_first->kind == OpeningObservationKind::execution) ||
          (opening_boundary == "dispute" && record.order_first->terminal_empty() &&
           !record.order_first->witnesses.empty()) ||
          (opening_boundary == "guard" && record.order_first->terminal_empty() &&
           record.order_first->observing) ||
          (opening_boundary == "witness" && record.order_first->kind == OpeningObservationKind::waiting &&
           !record.order_first->witnesses.empty()))))
        std::_Exit(73);
}

/// \brief Emits stable trace names; Python asserts the expected transitions.
const char *name(SessionStatus status) {
    switch (status) {
    case SessionStatus::unavailable: return "unavailable";
    case SessionStatus::idle: return "idle";
    case SessionStatus::prepared: return "prepared";
    case SessionStatus::dispatching: return "dispatching";
    case SessionStatus::blocked: return "blocked";
    case SessionStatus::invalid_intent: return "invalid";
    case SessionStatus::recovery_failed: return "failed";
    case SessionStatus::rejected: return "rejected";
    case SessionStatus::reconciling: return "reconciling";
    case SessionStatus::partial: return "partial";
    case SessionStatus::filled: return "filled";
    case SessionStatus::conflict: return "conflict";
    case SessionStatus::closed: return "closed";
    case SessionStatus::cancelled: return "cancelled";
    }
    throw std::runtime_error("unknown session status");
}

/// \brief Logs only observable operation metadata and quantities.
void trace(const SessionSnapshot &s) {
    std::cout << name(s.status) << ' ' << s.trade_id << ' ' << s.operation_id << ' '
              << s.requested << ' ' << s.executed << ' ' << s.open << ' ' << s.pending
              << ' ' << s.retcode << ' ' << s.barrier_reached << std::endl;
}

/// \brief Changes the fake's next broker image without another send.
void configure_fake() {
    const auto gil = PyGILState_Ensure();
    const auto rc = PyRun_SimpleString(
        "import os, MetaTrader5 as mt5\nmt5.configure(os.environ['MT5BRIDGE_MUTATION'])");
    PyGILState_Release(gil);
    if (rc != 0)
        throw std::runtime_error("failed to change broker state");
}

/// \brief Fields needed to distinguish a complete order from an unresolved one.
constexpr auto order_fields = MT5BRIDGE_ORDER_KNOWN_TICKET | MT5BRIDGE_ORDER_KNOWN_STATE |
    MT5BRIDGE_ORDER_KNOWN_VOLUME_INITIAL | MT5BRIDGE_ORDER_KNOWN_VOLUME_CURRENT |
    MT5BRIDGE_ORDER_KNOWN_TYPE | MT5BRIDGE_ORDER_KNOWN_SYMBOL |
    MT5BRIDGE_ORDER_KNOWN_TYPE_FILLING | MT5BRIDGE_ORDER_KNOWN_POSITION_ID |
    MT5BRIDGE_ORDER_KNOWN_TIME_SETUP | MT5BRIDGE_ORDER_KNOWN_TIME_DONE;

/// \brief Only RETURN can complete beyond the original window; IOC stays bounded.
void terminal_order(const std::filesystem::path &root, const AccountKey &account) {
    using Evidence = dispatch::ManagedOrderEvidence;
    WindowsFileJournalStore store(root / "journal");
    const auto loaded = store.load({account, 7, 1});
    if (!loaded.record || !loaded.record->reconciliation_descriptor ||
        loaded.record->settled_volume != 10000000)
        throw std::runtime_error("expected partial execution");
    const auto &record = *loaded.record;
    const auto window = record.reconciliation_descriptor->predicates.front().history_window.value();
    ObservationBatch batch;
    batch.account = account;
    batch.observed_domains = ObservationDomain::history_orders | ObservationDomain::active_orders;
    batch.history_orders_window = ObservationWindow{window.from_msc, window.to_msc + 86400000};
    auto &order = batch.history_orders.emplace_back();
    order.known_fields = order_fields;
    order.ticket = order.position_id = 7010;
    std::memcpy(order.symbol, "EURUSD", sizeof("EURUSD"));
    order.type_filling = record.remainder_final ? 1u : 2u;
    order.volume_initial = 0.03;
    for (const bool filled : {false, true}) {
        order.state = filled ? 4u : 2u;
        order.volume_current = filled ? 0.0 : 0.02;
        const auto check = [&](std::int64_t setup, std::int64_t done, Evidence expected) {
            order.time_setup_msc = setup;
            order.time_done_msc = done;
            if (dispatch::managed_order_evidence(record, batch, 7010,
                    filled ? 30000000 : 10000000) != expected)
                throw std::runtime_error("incorrect terminal order horizon");
        };
        const auto setup = window.to_msc - 86400000;
        if (record.remainder_final) {
            check(setup, window.to_msc, Evidence::cancelled);
            check(setup, window.to_msc + 1, Evidence::inconsistent);
            break;
        }
        for (const auto delta : {-1, 0, 1, 86400000})
            check(setup, window.to_msc + delta, filled ? Evidence::filled : Evidence::cancelled);
        check(setup, batch.history_orders_window->to_msc + 1, Evidence::inconsistent);
        check(window.to_msc + 1, window.to_msc + 2, Evidence::inconsistent);
        check(setup, window.from_msc - 1, Evidence::inconsistent);
    }
}

/// \brief An overlapping interval can veto zero, never settle even a complete-looking fill.
void partial_history(const std::filesystem::path &root, const AccountKey &account) {
    const auto loaded = WindowsFileJournalStore(root / "journal").load({account, 8, 1});
    if (!loaded.record || !loaded.record->order_first || !loaded.record->reconciliation_descriptor)
        throw std::runtime_error("expected the second order-first receipt");
    const auto &record = *loaded.record;
    const auto window = record.reconciliation_descriptor->predicates.front().history_window.value();
    const auto at = window.from_msc + 86400000;
    ObservationBatch batch;
    batch.account = account;
    batch.observed_domains = ObservationDomain::history_orders | ObservationDomain::history_deals |
        ObservationDomain::active_orders | ObservationDomain::positions;
    auto &order = batch.history_orders.emplace_back();
    order.known_fields = order_fields;
    order.ticket = order.position_id = 7020;
    order.time_setup_msc = order.time_done_msc = at;
    order.state = 4;
    auto &position = batch.positions.emplace_back();
    position.known_fields = MT5BRIDGE_POSITION_KNOWN_IDENTIFIER | MT5BRIDGE_POSITION_KNOWN_TICKET |
        MT5BRIDGE_POSITION_KNOWN_SYMBOL | MT5BRIDGE_POSITION_KNOWN_VOLUME | MT5BRIDGE_POSITION_KNOWN_TYPE;
    position.identifier = position.ticket = 7020;
    auto &deal = batch.history_deals.emplace_back();
    deal.known_fields = dispatch::kManagedOpeningRequiredDealFields | MT5BRIDGE_DEAL_KNOWN_SYMBOL;
    deal.ticket = 7021;
    deal.order_ticket = deal.position_id = 7020;
    deal.time_msc = at;
    deal.volume = position.volume = order.volume_initial = 0.03;
    for (auto *symbol : {order.symbol, position.symbol, deal.symbol})
        std::memcpy(symbol, "EURUSD", sizeof("EURUSD"));
    const auto observe = [&](ObservationWindow span) {
        batch.history_deals_window = batch.history_orders_window = span;
        return dispatch::observe_opening_order(record, batch, at);
    };
    const auto proof = observe(window);
    if (!proof || proof->kind != OpeningObservationKind::execution || proof->witnesses.size() != 1)
        throw std::runtime_error("complete control did not qualify");
    for (const auto span : {ObservationWindow{window.from_msc, window.to_msc - 1},
                            ObservationWindow{window.from_msc + 1, window.to_msc}}) {
        const auto seen = observe(span);
        if (!seen || seen->kind != OpeningObservationKind::waiting || seen->witnesses != proof->witnesses)
            throw std::runtime_error("partial history lost the veto or settled an execution");
    }
    if (observe({window.from_msc, at - 1}) || observe({at + 1, window.to_msc}))
        throw std::runtime_error("out-of-window deal supplied a witness");
}

/// \brief Public CAS cannot install or replace observation authority, even with valid fields.
void refuse_forged_proof(const std::filesystem::path &root, const AccountKey &account) {
    WindowsFileJournalStore store(root / "journal");
    const auto loaded = store.load({account, 7, 1});
    if (!loaded.record || !loaded.record->order_first)
        throw std::runtime_error("expected an order-first receipt");
    auto next = *loaded.record;
    const auto revision = next.revision++;
    if (next.order_first->disputed_zero()) {
        next.order_first->observing = false;
        next.order_first->witnesses.clear();
        if (!next.valid() || store.commit(next, revision) != StoreCommitStatus::conflict)
            throw std::runtime_error("public CAS cleared a disputed zero");
        return;
    }
    if (next.order_first->kind == OpeningObservationKind::waiting &&
        (!next.order_first->witnesses.empty() || next.order_first->observing)) {
        next.order_first = OpeningObservation{};
        if (!next.valid() || store.commit(next, revision) != StoreCommitStatus::conflict)
            throw std::runtime_error("public CAS erased an unresolved observation");
    }
    const auto setup = next.reconciliation_descriptor->predicates.front().history_window->from_msc + 86400000;
    next.order_first = OpeningObservation{OpeningObservationKind::execution, 7012, 7010,
                                          10000000, setup, setup};
    if (!next.valid() || store.commit(next, revision) != StoreCommitStatus::conflict)
        throw std::runtime_error("public CAS did not reject a forged observation");
}

/// \brief Runs exactly one caller command then a bounded observation step.
void run(const std::filesystem::path &root, const std::string &action, const std::string &mutation,
         dispatch::ManagedExecution mode, dispatch::ManagedOpenFilling filling,
         std::optional<std::uint32_t> deviation, const char *history_time) {
    const AccountKey account{"Manager-Demo", 424242};
    if (action == "terminal-order")
        terminal_order(root, account);
    if (action == "partial-history")
        partial_history(root, account);
    if (action == "forge-proof")
        refuse_forged_proof(root, account);
    ManagedSession session(root / "journal", account);
    if (history_time)
        session.history_now_msc = std::stoll(history_time);
    ManagedSession::observe_commits(on_commit, on_opening_write);
    if (mutation == "read-lease" || mutation == "read-crash" ||
        mutation == "read-throw" || mutation == "write-fail") {
        session.after_order_read = [&](auto &lease) {
            if (mutation == "read-crash")
                std::_Exit(73);
            if (mutation == "read-throw")
                throw std::runtime_error("interrupted account read");
            if (mutation == "read-lease") {
                WindowsSingleWriterLeaseTestAccess::revoke(lease);
                return;
            }
            // Block CreateFile for the journal CAS after the read marker is durable.
            bool blocked = false;
            for (const auto &entry : std::filesystem::directory_iterator(root / "journal")) {
                if (entry.path().extension() == ".bin" &&
                    entry.path().filename().wstring().rfind(L"op-", 0) == 0) {
                    std::filesystem::create_directory(entry.path().wstring() + L".tmp");
                    blocked = true;
                }
            }
            if (!blocked)
                throw std::runtime_error("missing journal operation");
        };
    } else if (!mutation.empty()) {
        session.after_prepare = [&](auto &lease) {
            if (mutation == "lease")
                WindowsSingleWriterLeaseTestAccess::revoke(lease);
            else
                configure_fake();
        };
    }
    if (action == "before")
        std::_Exit(73);
    if (action == "open") {
        trace(session.open(7, {account, "EURUSD", dispatch::ManagedOpenSide::buy,
                              1, dispatch::ManagedOpenFilling::ioc}));
    } else if (action.rfind("cancel:", 0) == 0) {
        trace(session.cancel(7, std::stoull(action.substr(7))));
    } else if (action.rfind("close:", 0) == 0) {
        const auto split = action.find(':', 6);
        trace(session.close(7, std::stoull(action.substr(6, split - 6)),
                            std::stoull(action.substr(split + 1)), filling, mode, deviation));
    } else if (action.rfind("nano:", 0) == 0 || action.rfind("sell:", 0) == 0 ||
               action.rfind("next:", 0) == 0 || action.rfind("more:", 0) == 0) {
        const auto sell = action.rfind("sell:", 0) == 0;
        const auto trade = action.rfind("next:", 0) == 0 ? 8 : action.rfind("more:", 0) == 0 ? 9 : 7;
        const auto side = sell ? dispatch::ManagedOpenSide::sell : dispatch::ManagedOpenSide::buy;
        trace(session.open(trade, {account, "EURUSD", side,
                              std::stoull(action.substr(5)), filling,
                              dispatch::ManagedQuantityDomain::nanolots, mode, deviation}));
    } else if (action == "stale-guard") {
        session.recover();
        trace(session.observe());
        WindowsFileJournalStore store(root / "journal");
        auto loaded = store.load({account, 7, 1});
        if (!loaded.record || !loaded.record->order_first || !loaded.record->order_first->observing)
            throw std::runtime_error("missing historical read fence");
        // A benign same-state CAS invalidates the reader's exact armed revision.
        const auto revision = loaded.record->revision++;
        if (store.commit(*loaded.record, revision) != StoreCommitStatus::committed)
            throw std::runtime_error("could not advance the historical revision");
        trace(session.recover());
        return;
    } else if (action == "idle-polls") {
        trace(session.recover());
        for (int i = 0; i < 5; ++i)
            if (session.observe().status != SessionStatus::reconciling)
                throw std::runtime_error("idle observation lost pending receipt");
    } else if (action == "two-polls") {
        session.recover();
        trace(session.observe());
        if (mutation == "restore-fill")
            configure_fake();
    } else {
        if (action == "refresh-armed" || action == "refresh-only") {
            session.recover();
            if (session.observe().status != SessionStatus::reconciling)
                throw std::runtime_error("expected a pending first observation");
            configure_fake();
        }
        trace(session.recover());
        if (action == "recover-only" || action == "refresh-only")
            return;
    }
    trace(session.observe());
}
} // namespace

/// \brief Child process entry point. The Python parent owns the isolated test tree.
int main(int argc, char **argv) try {
    if ((argc != 8 && argc != 9) || mt5bridge_initialize(nullptr) != 0)
        return 2;
    const auto gil = PyGILState_Ensure();
    const auto fake = PyRun_SimpleString(
        "import MetaTrader5 as mt5\nif mt5.FAKE_SESSION_ONLY is not True: raise RuntimeError()");
    PyGILState_Release(gil);
    if (fake != 0)
        return 5;
    if (std::string(argv[3]) == "expire-after-barrier")
        expire_after_barrier = true;
    else if (std::string(argv[3]).rfind("opening:", 0) == 0)
        opening_boundary = std::string(argv[3]).substr(8);
    else
        crash_revision = std::stoull(argv[3]);
    std::optional<std::uint32_t> deviation;
    if (std::string(argv[7]) != "-")
        deviation = std::stoul(argv[7]);
    std::cerr << "action=" << argv[2] << " mode=" << argv[5] << " filling=" << argv[6]
              << " deviation=" << argv[7] << '\n';
    run(std::filesystem::u8path(argv[1]), argv[2], argv[4],
        static_cast<dispatch::ManagedExecution>(std::stoul(argv[5])),
        static_cast<dispatch::ManagedOpenFilling>(std::stoi(argv[6])), deviation,
        argc == 9 ? argv[8] : nullptr);
    return mt5bridge_shutdown() == 0 ? 0 : 3;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 4;
}
