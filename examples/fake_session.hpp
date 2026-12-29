#pragma once

/// \file fake_session.hpp
/// \brief Fail closed unless the isolated fixture created a fresh marker for this process.

#include <mt5bridge.hpp>

#include <filesystem>
#include <fstream>
#include <string>

namespace example {

/// \brief No credential input or fallback to another source. The test driver
/// owns both the trusted DLL and a new private directory for this fake run.
inline void start_fake(mt5bridge::Client &bridge, const std::filesystem::path &root,
                       const char *expected) {
    wchar_t configured[32768]{};
    const auto n = GetEnvironmentVariableW(L"MT5BRIDGE_FAKE_SESSION", configured, 32768);
    if (!n || n >= 32768 || !root.is_absolute() ||
        !std::filesystem::equivalent(root, configured))
        throw std::runtime_error("expected the isolated fake root");
    const auto marker = root / ("fake-session-" + std::to_string(GetCurrentProcessId()));
    if (std::filesystem::exists(marker))
        throw std::runtime_error("stale fake marker");
    bridge.initialize();
    std::string proof;
    if (!(std::ifstream(marker) >> proof) || proof != expected)
        throw std::runtime_error("fake session not confirmed");
}

} // namespace example
