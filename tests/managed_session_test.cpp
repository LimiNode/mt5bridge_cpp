/// \file managed_session_test.cpp
/// \brief Runs one manager process with the real DLL, leases, journal and embedded fake.

#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include "file_journal_store_test_support.hpp"
#include "managed_session.hpp"

#include <mt5bridge/abi.h>

#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace mt5bridge;
using namespace mt5bridge::trade;

/// \brief Revision after which to terminate without running destructors.
std::uint64_t crash_revision = 0;

/// \brief Optional stop between the journal receipt and the OPEN settlement CAS.
std::string opening_boundary;

/// \brief Stop only on a real durable B3 write, not an idempotent read.
void on_opening_write(const char *stage) {
    if (opening_boundary == stage)
        std::_Exit(73);
}

/// \brief Stops after the real journal CAS, before returning to the state machine.
void on_commit(const OperationRecord &record) {
    std::cerr << "commit " << record.key.operation_id << ':' << record.revision
              << " journal=" << static_cast<int>(record.journal_state)
              << " operation=" << static_cast<int>(record.operation_state)
              << " settled=" << record.settled_volume << '\n';
    if (crash_revision == record.revision)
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

/// \brief Changes a source fact without bypassing the ordinary submission path.
void mutate(WindowsSingleWriterLease &lease, const std::string &mutation) {
    if (mutation == "lease") {
        WindowsSingleWriterLeaseTestAccess::revoke(lease);
        return;
    }
    const auto gil = PyGILState_Ensure();
    const auto rc = PyRun_SimpleString(
        "import os, MetaTrader5 as mt5\nmt5.configure(os.environ['MT5BRIDGE_MUTATION'])");
    PyGILState_Release(gil);
    if (rc != 0)
        throw std::runtime_error("failed to change broker state");
}

/// \brief Runs exactly one caller command then a bounded observation step.
void run(const std::filesystem::path &root, const std::string &action, const std::string &mutation,
         dispatch::ManagedExecution mode, dispatch::ManagedOpenFilling filling,
         std::optional<std::uint32_t> deviation) {
    const AccountKey account{"Manager-Demo", 424242};
    ManagedSession session(root / "journal", account);
    ManagedSession::observe_commits(on_commit, on_opening_write);
    if (!mutation.empty())
        session.after_prepare = [&](auto &lease) { mutate(lease, mutation); };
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
               action.rfind("next:", 0) == 0) {
        const auto sell = action.rfind("sell:", 0) == 0;
        const auto next = action.rfind("next:", 0) == 0;
        trace(session.open(next ? 8 : 7, {account, "EURUSD", sell ? dispatch::ManagedOpenSide::sell :
                                                    dispatch::ManagedOpenSide::buy,
                              std::stoull(action.substr(5)), filling,
                              dispatch::ManagedQuantityDomain::nanolots, mode, deviation}));
    } else {
        trace(session.recover());
    }
    trace(session.observe());
}
} // namespace

/// \brief Child process entry point. The Python parent owns the isolated test tree.
int main(int argc, char **argv) try {
    if (argc != 8 || mt5bridge_initialize(nullptr) != 0)
        return 2;
    const auto gil = PyGILState_Ensure();
    const auto fake = PyRun_SimpleString(
        "import MetaTrader5 as mt5\nif mt5.FAKE_SESSION_ONLY is not True: raise RuntimeError()");
    PyGILState_Release(gil);
    if (fake != 0)
        return 5;
    if (std::string(argv[3]).rfind("opening:", 0) == 0)
        opening_boundary = std::string(argv[3]).substr(8);
    else
        crash_revision = std::stoull(argv[3]);
    std::optional<std::uint32_t> deviation;
    if (std::string(argv[7]) != "-")
        deviation = std::stoul(argv[7]);
    run(std::filesystem::u8path(argv[1]), argv[2], argv[4],
        static_cast<dispatch::ManagedExecution>(std::stoul(argv[5])),
        static_cast<dispatch::ManagedOpenFilling>(std::stoi(argv[6])), deviation);
    return mt5bridge_shutdown() == 0 ? 0 : 3;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 4;
}
