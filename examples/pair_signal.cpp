/// \file pair_signal.cpp
/// \brief Signal-only example. Neither snapshot quality nor a signal authorizes a send.

#include "fake_session.hpp"

#include <iostream>

/// \brief The synthetic second source goes quiet while the first continues updating.
int wmain(int argc, wchar_t **argv) try {
    if (argc != 3)
        return 2;
    mt5bridge::Client client(argv[1]);
    example::start_fake(client, argv[2], "market-only");
    mt5bridge::market::Feed feed(client);
    const auto pair = feed.watch({"LIVE", "QUIET"}, {25});
    const mt5bridge::market::Quality policy{500, 300};
    bool signalled = false, paused = false;
    for (int step = 0; step < 100 && !paused; ++step) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        feed.pump();
        const auto group = feed.latest(pair);
        if (group.ready(policy)) {
            const auto &rows = group.instruments;
            std::cout << "signal: spread=" << rows[0].quote->tick.bid - rows[1].quote->tick.ask << '\n';
            signalled = true;
        } else if (signalled && group.ready({500, 300, {0}})) {
            std::cout << "paused: pair not current; first source still active\n";
            paused = true;
        }
    }
    feed.unwatch(pair);
    client.shutdown();
    return paused ? 0 : 1;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
