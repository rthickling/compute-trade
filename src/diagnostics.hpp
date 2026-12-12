/// @file
/// @brief Acceptance-only cross-worker diagnostic history.

#pragma once

#include "json.hpp"

#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>

namespace compute_trade {

/// @brief Bounded, mutex-protected history for acceptance observations† from multiple workers.
/// @see The [control protocol](../tests/acceptance/README.md#test-controls).
class Diagnostics {
  const bool enabled_;
  mutable std::mutex mutex_;
  std::deque<Json> history_;
  std::uint64_t next_index_{};
  static constexpr std::size_t capacity = 4096;

public:
  /// @brief Creates an empty history with fixed enablement for this run.
  explicit Diagnostics(bool enabled) : enabled_(enabled) {}

  /// @return Whether callers should collect diagnostic fields and record events.
  bool enabled() const { return enabled_; }

  /// @brief Assigns a global event index and retains a new observation†.
  /// @details Disabled diagnostics return immediately. At capacity the oldest row is dropped.
  void record(std::string_view event, Json row) {
    if (!enabled_)
      return;
    std::lock_guard lock(mutex_);
    row.set("event", event).set("event_index", ++next_index_);
    if (history_.size() >= capacity)
      history_.pop_front();
    history_.push_back(std::move(row));
  }

  /// @return The oldest retained event of the requested type matching all supplied JSON fields.
  std::optional<std::string> find(std::string_view event, const Json &match) const {
    std::lock_guard lock(mutex_);
    for (const auto &row : history_) {
      if (row.get("event").string() == event && row.includes(match))
        return row.dump();
    }
    return {};
  }
};

} // namespace compute_trade
