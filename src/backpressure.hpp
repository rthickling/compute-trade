/// @file
/// @brief Optional peak occupancy of outstanding private and market data†.
/// @see [RedZone† backpressure† observations†](../docs/redzone.md#backpressure-observations).

#pragma once

#include "app_config.hpp"
#include "compute_trade/build_options.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <type_traits>
#include <utility>

namespace compute_trade {

/// @brief The matcher† alone updates these counters. The supervisor consumes
/// them after the engine joins. Fatal errors always use the first-failure sink.
class BackpressureLog {
  const Config &config_;
  std::ofstream file_;
  std::ostream &output_;
  std::vector<std::size_t> reply_peaks_;
  std::size_t publication_peak_{};

  /// @brief Writes one record and checks output failure on the supervisor.
  void write(Json row) {
    if (!(output_ << row.dump() << '\n'))
      throw std::runtime_error("cannot write backpressure log: " + config_.backpressure_log);
  }

public:
  /// @brief Opens the log and allocates all matcher†-side storage before worker startup.
  explicit BackpressureLog(const Config &config)
      : config_(config), output_(config.backpressure_log.empty() ? std::clog : file_),
        reply_peaks_(config.sessions.size()) {
    if (!config.backpressure_log.empty()) {
      file_.open(config.backpressure_log);
      if (!file_)
        throw std::runtime_error("cannot open backpressure log: " + config.backpressure_log);
    }
  }

  /// @brief Evaluates the observation† only in the build that selects this logger.
  template <class Observe> void record(Observe &&observe) {
    std::forward<Observe>(observe)(*this);
  }

  void observe_publication(std::size_t depth) { publication_peak_ = std::max(publication_peak_, depth); }
  void observe_replies(std::size_t session, std::size_t depth) {
    reply_peaks_[session] = std::max(reply_peaks_[session], depth);
  }

  /// @brief Write high-water marks only after the matcher† has stopped.
  void finish() {
    auto replies = Json::array();
    for (std::size_t i = 0; i < reply_peaks_.size(); ++i) {
      const auto &key = config_.sessions[i].key;
      replies.push(Json::object().set("logical_access_id", key.access)
          .set("partition_id", key.partition).set("peak", reply_peaks_[i]));
    }
    write(Json::object().set("event", "backpressure_summary")
        .set("publication_queue_peak", publication_peak_)
        .set("reply_queue_peaks", std::move(replies)));
    if (file_.is_open()) {
      file_.close();
      if (!file_)
        throw std::runtime_error("cannot close backpressure log: " + config_.backpressure_log);
    } else if (!output_.flush()) {
      throw std::runtime_error("cannot flush backpressure log to stderr");
    }
  }
};

/// @brief Discards observations† without evaluating their arguments or allocating log storage.
struct DisabledBackpressureLog {
  explicit DisabledBackpressureLog(const Config &) noexcept {}

  template <class Observe> void record(Observe &&) const noexcept {}
};

using BackpressureTelemetry =
    std::conditional_t<build::backpressure_telemetry, BackpressureLog, DisabledBackpressureLog>;

} // namespace compute_trade
