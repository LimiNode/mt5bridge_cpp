#pragma once

/// \file observation_buffers.hpp
/// \brief Private DLL ownership for opaque trade query buffers.

#include <mt5bridge/trade/deals.h>
#include <mt5bridge/trade/orders.h>
#include <mt5bridge/trade/positions.h>

#include <vector>

/// \struct Mt5OrderBuffer
/// \brief Owns an active-order snapshot inside the DLL.
struct Mt5OrderBuffer { std::vector<Mt5OrderSnapshot> values; };

/// \struct Mt5PositionBuffer
/// \brief Owns an active-position snapshot inside the DLL.
struct Mt5PositionBuffer { std::vector<Mt5PositionSnapshot> values; };

/// \struct Mt5HistoryOrderBuffer
/// \brief Owns a history-order snapshot inside the DLL.
struct Mt5HistoryOrderBuffer { std::vector<Mt5HistoryOrderSnapshot> values; };

/// \struct Mt5DealBuffer
/// \brief Owns a history-deal snapshot inside the DLL.
struct Mt5DealBuffer { std::vector<Mt5DealSnapshot> values; };
