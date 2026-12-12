/// @file
/// @brief Gateway†-to-worker Events† shared by the sender's return handlers and their receivers.

#pragma once

#include "compute_trade/workers.hpp"

namespace compute_trade {

/// @brief One command's price-time† ordered updates live on the same Simplx†
/// batch as this envelope. The publisher† must consume them inside onEvent.
struct MarketPayload {
    std::uint64_t first;
    std::uint64_t command_sequence;
    std::span<const MarketUpdate> updates;
    int sender_tid;
    int sender_cpu;
};

/// @brief Carries the committed command and its range of public updates.
struct MarketEvent : tredzone::Actor::Event {
    MarketPayload payload;
    explicit MarketEvent(const MarketPayload &row) : payload(row) {}
};

/// @brief Identifies a notice lane† offered to BlueZone† for copying.
struct NoticeEvent : tredzone::Actor::Event {
    std::size_t lane;
    /// @brief Captures the reserved lane index.
    explicit NoticeEvent(std::size_t index) noexcept : lane(index) {}
};

} // namespace compute_trade
