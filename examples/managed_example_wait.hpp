#pragma once

/// \file managed_example_wait.hpp
/// \brief Shared host-side wait for the fake-only manager examples.

#include "fake_session.hpp"

#include <chrono>
#include <thread>

namespace example {
namespace sdk = mt5bridge::sdk;

/// \brief Waits for local completion; a timeout never causes another send.
inline sdk::Snapshot await(mt5bridge::TradeManager &manager, sdk::CommandId id,
                           std::chrono::seconds patience = std::chrono::seconds(10)) {
    const auto deadline = std::chrono::steady_clock::now() + patience;
    do {
        manager.process_trade_events();
        const auto snapshot = manager.snapshot_view();
        if (snapshot.command.id == id && snapshot.command.complete) {
            manager.process_trade_events();
            return snapshot;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < deadline);
    throw std::runtime_error("observation timeout; recover the same session, do not resend");
}

} // namespace example
