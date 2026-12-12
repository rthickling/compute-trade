/// @file
/// @brief Encoder for the [demo market data† schema](../schema/market-data.xml).

#pragma once

#include "compute_trade/optiq.hpp"
#include "compute_trade/workers.hpp"

namespace compute_trade::market_wire {

/// @brief Market data† schema ID shared by Subscribe, Ready and Update.
constexpr std::uint16_t schema = 2;
constexpr std::uint16_t version = 1;
constexpr std::size_t header_size = 10;

/// @brief Writes the inclusive TCP length and little-endian SBE† header.
inline void write_header(std::span<std::byte> bytes, std::uint16_t template_id) noexcept {
    using optiq::detail::store;
    store<std::uint16_t>(bytes, 0, bytes.size());
    store<std::uint16_t>(bytes, 2, bytes.size() - header_size);
    store(bytes, 4, template_id);
    store(bytes, 6, schema);
    store(bytes, 8, version);
}

/// @brief Builds a zero-initialized frame† with the header for its fixed body size.
template <std::size_t Body>
auto frame(std::uint16_t template_id) noexcept {
    std::array<std::byte, header_size + Body> bytes{};
    write_header(bytes, template_id);
    return bytes;
}

/// @brief Canonical empty Subscribe frame† required by the TCP handshake.
inline const auto subscribe = frame<0>(1);
/// @brief Ready frame† advertising initial market sequence† zero.
inline const auto ready = frame<8>(2);

/// @brief Cache-line-aligned storage for the 64-byte encoded Update frame†.
struct alignas(cache_line_bytes) UpdateFrame {
    std::array<std::byte, 64> bytes;
};

/// @brief Writes one Level 3† change directly into a publication slot.
/// @param[out] frame Destination for the complete message.
/// @param update Order fields projected from the matcher† change.
/// @param command_sequence Global identifier of the command that produced the change.
/// @param sequence Consecutive, one-based sequence on the market feed.
inline void encode(UpdateFrame &frame, const MarketUpdate &update,
                   std::uint64_t command_sequence, std::uint64_t sequence) noexcept {
    using optiq::detail::store;
    auto &bytes = frame.bytes;
    write_header(bytes, 3);
    store(bytes, 10, sequence);
    store(bytes, 18, command_sequence);
    store(bytes, 26, static_cast<std::uint8_t>(update.action));
    store(bytes, 27, update.instrument);
    store(bytes, 31, update.order_id);
    store(bytes, 39, update.side);
    store(bytes, 40, update.price);
    store(bytes, 48, update.remaining);
    store(bytes, 56, update.priority);
}

} // namespace compute_trade::market_wire
