/// @file
/// @brief Cross-core order transport and socket slot ownership.

#pragma once

#include "compute_trade/optiq.hpp"

#include <simplx.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace compute_trade {

struct AppOptions;
struct Config;
class Diagnostics;

namespace order_transport {

/// @brief One private frame retained by replay history or the TCP sender.
struct Reply {
  optiq::Frame frame{};
  std::uint32_t sequence{}; ///< Private sequence or zero for an unsequenced marker.
  bool end_connection{}; ///< Close after the final byte of a terminal session reply.
};

/// @brief A permanent connection identity shared by the two actors.
/// @details Frame bytes travel in Events. Each credit counter has one writer
/// and covers both Events in flight and work still held by the receiver.
/// BlueZone resets the counters only after the ordered Retired event.
struct Slot {
  std::atomic<bool> close_requested{false};
  std::atomic<std::size_t> session{SIZE_MAX};
  std::atomic<bool> allow_intake{true}; ///< Closed between Logon and ReplayComplete.
  std::uint64_t opened_ns{};
  alignas(64) std::atomic<std::uint64_t> consumed{}; ///< Complete inbound frames processed.
  alignas(64) std::atomic<std::uint64_t> written{}; ///< Private frames fully sent by TCP.
};

/// @brief Consecutive complete frames from one connection in TCP byte order.
/// An empty batch marks socket closure on the same pipe, behind every frame.
/// The receiving handler must consume the borrowed bytes before returning.
struct InputEvent : tredzone::Actor::Event {
  std::size_t slot;
  std::span<const std::byte> bytes;
  std::uint64_t through; ///< Cumulative number of frames through this batch.
  InputEvent(std::size_t index, std::span<const std::byte> data, std::uint64_t count)
      : slot(index), bytes(data), through(count) {}
};

/// @brief Orders reuse after all outstanding reply Events for the old socket.
struct Retired : tredzone::Actor::Event {
  std::size_t slot;
  explicit Retired(std::size_t index) : slot(index) {}
};

/// @brief BlueZone encodes logon and recovery messages on receipt.
struct SessionEvent : tredzone::Actor::Event {
  std::size_t slot;
  optiq::Message message;
  std::uint32_t sequence;
  bool close;
  SessionEvent(std::size_t index, const optiq::Message &value, std::uint32_t number, bool terminal)
      : slot(index), message(value), sequence(number), close(terminal) {}
};

/// @brief Wire bytes for an ordinary private reply, including replay.
/// Only session-control messages can end a connection. Those use SessionEvent.
/// Derive the bound from the encoder so the Event never carries the padding
/// needed by a general-purpose input buffer. Only the live prefix is touched.
struct RoutedReply {
  std::size_t slot;
  std::uint32_t sequence;
  std::uint16_t size;
  std::array<std::byte, optiq::max_reply_size> bytes;
};

/// @brief One chunk of a command's private output, backed by the same Event batch.
struct ReplyEvent : tredzone::Actor::Event {
  std::span<RoutedReply> records;
  ReplyEvent *next{}; ///< Sender-only cursor when staging a multi-page command.
  explicit ReplyEvent(std::span<RoutedReply> entries) : records(entries) {}
};

/// @brief Discard unflushed Events on every exit, including constructor failure.
/// After flush the chain is empty. Simplx reclaims storage at batch retirement.
class StagedPipe final : public tredzone::Actor::Event::BufferedPipe {
public:
  using BufferedPipe::BufferedPipe;
  ~StagedPipe() { clear(); }
};

/// @brief Reserve the command's private output before mutation, one page-safe
/// chunk at a time. Neither a shared reply ring nor a pointer into history
/// is needed by the receiving actor.
class PrivateOutput {
  StagedPipe pipe_;
  ReplyEvent *current_{};
  std::size_t offset_{};

public:
  PrivateOutput(tredzone::Actor &sender, const tredzone::Actor::ActorId &target, std::size_t count)
      : pipe_(sender, target) {
    constexpr std::size_t chunk = 128;
    static_assert(chunk * sizeof(RoutedReply) <= tredzone::Engine::DEFAULT_EVENT_ALLOCATOR_PAGE_SIZE);
    auto **tail = &current_;
    while (count) {
      const auto n = std::min(count, chunk);
      auto *rows = pipe_.allocate<RoutedReply>(n);
      std::uninitialized_default_construct_n(rows, n);
      *tail = &pipe_.push<ReplyEvent>(std::span(rows, n));
      tail = &(*tail)->next;
      count -= n;
    }
  }

  /// @brief Copy the encoded prefix before history eviction can reuse it.
  void append(std::size_t slot, const Reply &reply) {
    if (!current_)
      throw std::logic_error("private output exceeded reservation");
    auto &entry = current_->records[offset_++];
    entry.slot = slot;
    if (reply.frame.size > entry.bytes.size())
      throw std::logic_error("unexpected private reply layout");
    entry.sequence = reply.sequence;
    entry.size = static_cast<std::uint16_t>(reply.frame.size);
    std::memcpy(entry.bytes.data(), reply.frame.bytes.data(), entry.size);
    if (offset_ == current_->records.size()) {
      current_ = current_->next;
      offset_ = 0;
    }
  }

  void flush() {
    if (current_)
      throw std::logic_error("private output did not fill reservation");
    pipe_.flush();
  }
};

/// @brief Acceptance-only controls for withholding writes or forcing a partial write.
struct SendGate {
  std::atomic<bool> allow{true}; ///< Global write permission for this session's socket.
  std::atomic<std::size_t> remaining{SIZE_MAX}; ///< Byte limit, with SIZE_MAX meaning unlimited.
};

/// @brief First live socket whose current reply was truncated by exchange shutdown.
struct PartialReply {
  std::size_t slot;
  std::uint32_t sequence;
  std::size_t bytes_written;
  std::size_t frame_bytes;
};

/// @brief Shared order transport state. Only the BlueZone actor owns socket descriptors.
struct Transport {
  /// @brief Reserves the connection slots and diagnostic gates derived from the session configuration.
  explicit Transport(const Config &config);

  const Config &config;
  std::deque<Slot> slots;
  std::vector<SendGate> send_gates;
  std::optional<PartialReply> partial_reply_at_stop; ///< Supervisor reads only after the engine joins.
  tredzone::Actor::ActorId tcp_id; ///< Set before event loops start.
  tredzone::Actor::ActorId gateway_id;
  std::atomic<std::uint64_t> monotonic_ns{}; ///< BlueZone steady-clock sample for logon timeouts.
  std::atomic<std::uint64_t> epoch_ns{}; ///< BlueZone system-clock sample for protocol timestamps.
  std::atomic<int> tid{-1};
  std::atomic<int> cpu{-1};
  std::uint16_t port{};
};

/// @brief Adds the nonblocking TCP actor to the specified BlueZone CPU.
void add_actor(tredzone::Engine::StartSequence &start,
               tredzone::Actor::CoreId cpu, const AppOptions &options,
               Transport &transport, Diagnostics &diagnostics,
               std::function<void(std::string_view)> fail);

} // namespace order_transport
} // namespace compute_trade
