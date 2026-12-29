/// \file multisymbol_watch.cpp
/// \brief Monitor two synthetic sources; no broker commands or account identifiers.

#include "fake_session.hpp"

#include <iostream>

/// \brief Run through the installed-SDK fixture with a DLL and isolated fake root.
int wmain(int argc, wchar_t **argv) try {
    if (argc != 3)
        return 2;
    mt5bridge::Client client(argv[1]);
    example::start_fake(client, argv[2], "market-only");
    mt5bridge::market::Feed feed(client);
    const auto group = feed.watch({"LIVE", "QUIET"}, {25});
    feed.refresh_account(group); // Distinct sampling times, not an atomic broker image.
    for (int step = 0; step != 5; ++step) {
        std::this_thread::sleep_for(std::chrono::milliseconds(125));
        feed.pump();
        const auto snapshot = feed.latest(group);
        const auto now = std::chrono::steady_clock::now();
        for (const auto &s : snapshot.instruments) {
            std::cout << s.symbol << " revision=" << snapshot.revision
                      << " source_status=" << s.source.status
                      << " lag_ms=" << s.source.history_lag_ms
                      << " delivery_ms=" << s.delivery_age_ms(now)
                      << " gap=" << bool(s.gap);
            if (s.quote)
                std::cout << " time=" << s.quote->tick.time_msc << " bid=" << s.quote->tick.bid;
            const auto &p = s.permissions.value;
            if (p && (p->known_fields & MT5BRIDGE_SYMBOL_KNOWN_TRADE_MODE))
                std::cout << " direction_mode=" << p->trade_mode;
            if (p && (p->known_fields & MT5BRIDGE_SYMBOL_KNOWN_TRADE_EXEMODE))
                std::cout << " execution=" << p->trade_exemode;
            std::cout << '\n';
        }
        if (snapshot.orders.value && snapshot.positions.value)
            std::cout << "orders=" << snapshot.orders.value->size()
                      << " positions=" << snapshot.positions.value->size() << '\n';
    }
    feed.unwatch(group);
    client.shutdown();
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
