/// \file terminal_bars_test.cpp
/// \brief Production history reads, real process restart and terminal tail corrections.

#include <mt5bridge/market/bars.hpp>
#include "../examples/fake_session.hpp"

#include <iostream>

namespace md = mt5bridge::market;

namespace {
/// \brief Runtime checks remain active in optimized builds.
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}

/// \brief Test-only cross-process transfer between identical binaries, not a wire format.
void run(mt5bridge::Client &client, const std::filesystem::path &root,
         int32_t minutes, bool restart) {
    using Kind = md::BarChange;
    using Status = md::BarStatus;
    const auto path = root / ("tail-" + std::to_string(minutes));
    const auto mode = root / "bars";
    const auto step = minutes * INT64_C(60000);
    constexpr int64_t start = 1700000100000;
    md::BarCheckpoint saved{"TEST", minutes, {}};
    if (restart) {
        saved.retained.resize(2);
        std::ifstream in(path, std::ios::binary);
        in.read(reinterpret_cast<char *>(saved.retained.data()), 2 * sizeof(Mt5Rate));
        require(in.good(), "checkpoint truncated");
    }
    md::TerminalBars bars(std::move(saved));
    const auto end = start + step;
    if (!restart) {
        std::ofstream(mode) << "initial";
        const auto initial = bars.poll(client, start, start + step - 1);
        require(initial.status == Status::accepted && initial.events.size() == 1 &&
                initial.events[0].change == Kind::opened &&
                initial.events[0].value.time == start / 1000, "bar identity/units");
        std::ofstream(mode) << "volume";
        const auto volume = bars.poll(client, start, start);
        require(volume.events.size() == 1 && volume.events[0].change == Kind::updated &&
                volume.events[0].value.tick_volume == 11, "unchanged OHLC, changed volume");
        const auto later = bars.poll(client, start, end);
        require(later.events.size() == 2 && later.events[0].change == Kind::closed &&
                later.events[1].change == Kind::opened &&
                later.events[1].value.time == end / 1000, "successor closes previous bar");
        const auto checkpoint = bars.checkpoint();
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char *>(checkpoint.retained.data()), 2 * sizeof(Mt5Rate));
        require(out.good(), "checkpoint write");
        return;
    }

    std::ofstream(mode) << "volume";
    const auto replay = bars.poll(client, start, end);
    require(replay.status == Status::accepted && replay.events.empty(), "duplicate close");
    std::ofstream(mode) << "revision";
    const auto revised = bars.poll(client, start, end);
    require(revised.events.size() == 1 && revised.events[0].change == Kind::corrected &&
            revised.events[0].value.time == start / 1000 &&
            revised.events[0].value.real_volume == 77, "history correction");
    require(bars.poll(client, start, end).events.empty(), "repeated correction");
    std::ofstream(mode) << "timeout";
    bool refused = false;
    try {
        static_cast<void>(bars.poll(client, start, end + step));
    } catch (const std::runtime_error &) {
        Mt5FetchDiagnostics diagnostics{};
        refused = client.last_fetch_diagnostics(&diagnostics) && !diagnostics.complete &&
                  diagnostics.last_mt5_error == 4403 && diagnostics.attempts == 3;
    }
    const auto retained = bars.checkpoint().retained;
    require(refused && retained.size() == 2 && retained.front().real_volume == 77 &&
            retained.back().time == end / 1000, "failed poll changed checkpoint");
    std::ofstream(mode) << "revision";
    require(bars.poll(client, start, end).events.empty(), "duplicate close after timeout");
    std::ofstream(mode) << "hole";
    const auto hole = bars.poll(client, start, end + step);
    require(hole.status == Status::gap && hole.events.empty(), "interior hole");
    std::ofstream(mode) << "short";
    const auto suffix = bars.poll(client, start, end + step);
    require(suffix.status == Status::unproven && suffix.events.empty(), "unproven endpoint");
    require(bars.poll(client, start, start).status == Status::stale, "regressing window");
    std::ofstream(mode) << "initial";
    const auto next = end + 100 * step;
    require(bars.poll(client, next, next).status == Status::gap, "session break");
    const auto session = bars.start_session(client, next, next);
    require(session.status == Status::new_session && session.events.size() == 1 &&
            session.events[0].change == Kind::opened, "synthetic close across session break");
}
} // namespace

int wmain(int argc, wchar_t **argv) try {
    if (argc != 4)
        return 2;
    mt5bridge::Client client(argv[1]);
    example::start_fake(client, argv[2], "market-only");
    for (const int minutes : {1, 5})
        run(client, argv[2], minutes, std::wstring(argv[3]) == L"restart");
    client.shutdown();
    std::cout << "M1/M5 OK\n";
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
