/// @file
/// @brief Matcher-to-supervisor telemetry for reply and publication waits.
/// @see [RedZone backpressure observations](../docs/redzone.md#backpressure-observations).

#pragma once

#include "app_config.hpp"
#include "compute_trade/build_options.hpp"
#include "order_transport.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <optional>
#include <type_traits>
#include <utility>

namespace compute_trade {

/// @brief Records wait transitions on the matcher and writes JSON on the supervisor.
class BackpressureLog {
  using Clock = std::chrono::steady_clock;

  struct Wait {
    std::uint64_t sequence;
    std::string_view reason; ///< The caller supplies a string literal.
    std::optional<std::size_t> session;
    std::size_t required;
    std::size_t available;
    Clock::time_point started;
  };

  struct Event {
    Wait wait;
    std::string_view name;
    Clock::time_point observed;
  };

  const Config &config_;
  std::ofstream file_;
  std::ostream &output_;
  order_transport::SpscRing<Event> events_{1024};
  // The matcher owns the active wait and peak counters until it joins.
  std::optional<Wait> active_;
  std::uint64_t dropped_{}; ///< Read by the supervisor after the matcher joins.
  std::vector<std::size_t> reply_peaks_;
  std::size_t command_peak_{};
  std::size_t publication_peak_{};

  /// @brief Queues a transition without waiting when the supervisor falls behind.
  void emit(std::string_view name, Clock::time_point now) {
    if (!events_.try_push({*active_, name, now}))
      ++dropped_;
  }

  /// @brief Writes one record and checks output failure on the supervisor.
  void write(Json row) {
    if (!(output_ << row.dump() << '\n'))
      throw std::runtime_error("cannot write backpressure log: " + config_.backpressure_log);
  }

public:
  /// @brief Opens the log and allocates all matcher-side storage before worker startup.
  explicit BackpressureLog(const Config &config)
      : config_(config), output_(config.backpressure_log.empty() ? std::clog : file_),
        reply_peaks_(config.sessions.size()) {
    if (!config.backpressure_log.empty()) {
      file_.open(config.backpressure_log);
      if (!file_)
        throw std::runtime_error("cannot open backpressure log: " + config.backpressure_log);
    }
  }

  /// @brief Evaluates the observation only in the build that selects this logger.
  template <class Observe> void record(Observe &&observe) {
    std::forward<Observe>(observe)(*this);
  }

  /// @brief Starts a new wait when the reason or blocking recipient changes.
  void wait(std::uint64_t sequence, std::string_view reason,
            std::optional<std::size_t> session, std::size_t required, std::size_t available) {
    if (active_ && active_->reason == reason && active_->session == session)
      return;
    const auto now = Clock::now();
    if (active_)
      emit("wait_ended", now);
    active_ = Wait{sequence, reason, session, required, available, now};
    emit("wait_started", now);
  }

  /// @brief Ends the active wait when the head command has output credits again.
  void resume() {
    if (active_) {
      emit("wait_ended", Clock::now());
      active_.reset();
    }
  }

  void observe_commands(std::size_t depth) { command_peak_ = std::max(command_peak_, depth); }
  void observe_publication(std::size_t depth) { publication_peak_ = std::max(publication_peak_, depth); }
  void observe_replies(std::size_t session, std::size_t depth) {
    reply_peaks_[session] = std::max(reply_peaks_[session], depth);
  }

  /// @brief Drains at most one ring's worth of events per supervisor turn.
  void drain() {
    bool wrote = false;
    for (std::size_t count = 0; count < 1024; ++count) {
      const auto *event = events_.front();
      if (!event)
        break;
      const auto &wait = event->wait;
      auto row = Json::object().set("event", event->name).set("reason", wait.reason)
          .set("command_sequence", wait.sequence).set("required", wait.required)
          .set("available", wait.available)
          .set("monotonic_ns", std::chrono::duration_cast<std::chrono::nanoseconds>(
              event->observed.time_since_epoch()).count());
      if (event->name != "wait_started")
        row.set("duration_ns", std::chrono::duration_cast<std::chrono::nanoseconds>(
            event->observed - wait.started).count());
      if (wait.session) {
        const auto &key = config_.sessions[*wait.session].key;
        row.set("logical_access_id", key.access).set("partition_id", key.partition);
      }
      write(std::move(row));
      events_.pop();
      wrote = true;
    }
    if (wrote && !output_.flush())
      throw std::runtime_error("cannot flush backpressure log: " + config_.backpressure_log);
  }

  /// @brief Drains the ring and writes sampled queue peaks after all actors stop.
  void finish() {
    drain();
    if (active_) {
      emit("wait_interrupted", Clock::now());
      drain();
    }
    auto replies = Json::array();
    for (std::size_t i = 0; i < reply_peaks_.size(); ++i) {
      const auto &key = config_.sessions[i].key;
      replies.push(Json::object().set("logical_access_id", key.access)
          .set("partition_id", key.partition).set("peak", reply_peaks_[i]));
    }
    write(Json::object().set("event", "backpressure_summary").set("dropped_events", dropped_)
        .set("command_queue_peak", command_peak_).set("publication_queue_peak", publication_peak_)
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

/// @brief Discards observations without evaluating their arguments or allocating log storage.
struct DisabledBackpressureLog {
  explicit DisabledBackpressureLog(const Config &) noexcept {}

  template <class Observe> void record(Observe &&) const noexcept {}
};

using BackpressureTelemetry =
    std::conditional_t<build::backpressure_telemetry, BackpressureLog, DisabledBackpressureLog>;

} // namespace compute_trade
