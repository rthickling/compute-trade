/// @file
/// @brief Scalar types shared by the matcher and wire codecs.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace compute_trade {

/// Alignment used to place independently written counters on separate cache lines on the target CPU.
inline constexpr std::size_t cache_line_bytes = 64;

namespace optiq {
/// Fixed-width, zero-padded ASCII firm field carried by both the wire message and the book.
using Firm = std::array<char, 8>;
/// Optiq Order Type for a limit order, the only order type admitted to the book.
inline constexpr std::uint8_t limit_order = 2;
} // namespace optiq

/// @brief Shared order side. Values match the Optiq and market feed encodings.
enum class Side : std::uint8_t { Buy = 1, Sell = 2 };

} // namespace compute_trade
