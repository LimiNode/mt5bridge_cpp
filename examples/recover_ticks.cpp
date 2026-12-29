/// \file recover_ticks.cpp
/// \brief Subscribe before reading: overlapping raw history with an application cursor.

#include "fake_session.hpp"

#include <iomanip>
#include <iostream>

namespace md = mt5bridge::market;

/// \brief This fake stream has a known 40 ms grid. Do not infer this for a real symbol.
int wmain(int argc, wchar_t **argv) try {
    if (argc != 3)
        return 2;
    mt5bridge::Client client(argv[1]);
    example::start_fake(client, argv[2], "market-only");
    md::Feed feed(client);
    const auto file = std::filesystem::path(argv[2]) / "resume.txt";
    md::StreamCursor saved{"RESUME", {}};
    if (std::filesystem::exists(file)) {
        // This fixture has exactly one row per bucket. Real cursors need every
        // occurrence, including identical copies, committed with strategy state.
        std::ifstream in(file);
        Mt5Tick t{};
        std::string symbol;
        if (!(in >> symbol >> t.time_msc >> t.bid >> t.ask >> t.last >> t.volume
                 >> t.volume_real >> t.flags) || symbol != saved.symbol || !(in >> std::ws).eof())
            throw std::runtime_error("invalid application cursor");
        saved.boundary.push_back(t);
    }
    const auto h = feed.watch({saved.symbol}, {25});
    std::optional<md::TickContinuity> stream;
    std::vector<md::StreamTick> output;
    std::optional<Mt5SubscriptionEvent> status;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline && output.size() < 7) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        feed.pump(128, [&](const Mt5SubscriptionEvent &event) {
            if (!stream && event.type == MT5_SUBSCRIPTION_GAP)
                throw std::runtime_error("gap before first anchor");
            if (event.type == MT5_SUBSCRIPTION_STATUS)
                status = event; // Only STATUS: no borrowed payload.
            if (!stream && event.type == MT5_SUBSCRIPTION_TICK_BATCH) {
                stream.emplace(h, 0, saved, event.ticks[0].time_msc - 120,
                               md::HistoryOptions{md::HistoryMode::recover, 256, 5000});
                stream->accept(status.value());
            }
            if (!stream)
                return;
            const auto rows = stream->accept(event);
            output.insert(output.end(), rows.begin(), rows.end());
        });
        if (stream && !stream->continuous()) {
            const auto rows = stream->repair(client);
            output.insert(output.end(), rows.begin(), rows.end());
        }
    }
    if (!stream || !stream->continuous() || output.size() < 7 ||
        (saved.boundary.empty() ? output.front().origin != md::TickOrigin::history :
         output.front().tick.time_msc != saved.boundary[0].time_msc + 40))
        throw std::runtime_error("history anchor not verified");
    for (std::size_t n = 1; n < output.size(); ++n)
        if (output[n].tick.time_msc != output[n - 1].tick.time_msc + 40)
            throw std::runtime_error("duplicate or gap");
    const auto cursor = stream->checkpoint();
    if (cursor.boundary.size() != 1)
        throw std::runtime_error("unexpected grid");
    const auto &t = cursor.boundary.front();
    std::ofstream out(file);
    out << std::setprecision(17) << cursor.symbol << ' ' << t.time_msc << ' ' << t.bid
        << ' ' << t.ask << ' ' << t.last << ' ' << t.volume << ' ' << t.volume_real
        << ' ' << t.flags << '\n';
    out.close();
    if (!out)
        throw std::runtime_error("saving cursor");
    std::cout << (saved.boundary.empty() ? "prefill" : "restart") << ": verified "
              << output.size() << " rows through " << t.time_msc << '\n';
    feed.unwatch(h);
    client.shutdown();
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
