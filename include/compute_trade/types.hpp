/// @file
/// @brief Scalar types shared by the matcher and wire codecs.

#pragma once

#include <cstdint>

namespace compute_trade {

/// @brief Shared order side. Values match the Optiq and market feed encodings.
enum class Side : std::uint8_t { Buy = 1, Sell = 2 };

} // namespace compute_trade
