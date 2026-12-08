/// @file
/// @brief Cross-core order transport and socket slot ownership.

#pragma once

#include "compute_trade/optiq.hpp"

#include <simplx.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace compute_trade {

struct AppOptions;
struct Config;
class Diagnostics;

namespace order_transport {

/// @brief Fixed-capacity single-producer/single-consumer ring.
/// @details Each side owns one cursor. Release and acquire operations publish
/// new values and allow popped slots to be reused. One sentinel slot separates
/// full from empty.
template <class T> class SpscRing {
  static_assert(std::atomic<std::size_t>::is_always_lock_free);

  std::vector<T> storage_;
  alignas(64) std::atomic<std::size_t> read_{};
  alignas(64) std::atomic<std::size_t> write_{};

  /// @return The next cursor, wrapping at the end of storage.
  std::size_t next(std::size_t index) const noexcept {
    ++index;
    return index == storage_.size() ? 0 : index;
  }

public:
  /// @brief Allocates capacity plus the sentinel slot.
  explicit SpscRing(std::size_t capacity) : storage_(capacity + 1) {}

  /// @return Free producer slots based on the published consumer cursor.
  std::size_t available() const noexcept {
    const auto write = write_.load(std::memory_order_relaxed);
    const auto read = read_.load(std::memory_order_acquire);
    return read > write ? read - write - 1 : storage_.size() - write + read - 1;
  }

  /// @brief Copies a value then publishes it to the consumer. Called by the producer.
  void push(const T &value) {
    if (!try_push(value))
      throw std::logic_error("order transport ring overflow");
  }

  /// @brief Publishes a value if a slot is free and returns whether it was queued.
  bool try_push(const T &value) {
    const auto write = write_.load(std::memory_order_relaxed);
    const auto after = next(write);
    if (after == read_.load(std::memory_order_acquire))
      return false;
    storage_[write] = value;
    write_.store(after, std::memory_order_release);
    return true;
  }

  /// @return A pointer valid until the consumer pops the slot, or null when empty. Called by the consumer.
  const T *front() const noexcept {
    const auto read = read_.load(std::memory_order_relaxed);
    return read == write_.load(std::memory_order_acquire) ? nullptr
                                                          : &storage_[read];
  }

  /// @brief Observes whether any elements are queued. Both participants can query this.
  bool empty() const noexcept {
    return read_.load(std::memory_order_acquire) ==
           write_.load(std::memory_order_acquire);
  }

  /// @brief Releases the front slot for producer reuse. Called by the consumer on a nonempty ring.
  void pop() noexcept {
    read_.store(next(read_.load(std::memory_order_relaxed)),
                std::memory_order_release);
  }

  /// @brief Resets both cursors.
  /// @pre Both participants have finished using the slot.
  void reset() noexcept {
    read_.store(0, std::memory_order_relaxed);
    write_.store(0, std::memory_order_relaxed);
  }
};

/// @brief Socket lifecycle. BlueZone opens and closes, the matcher retires, and BlueZone recycles.
enum class Phase { free, open, closed, retired };

/// @brief An encoded private frame or a marker for a deferred session-control message.
struct Reply {
  optiq::Frame frame{}; ///< A zero size asks BlueZone to encode the staged session message.
  std::uint32_t sequence{}; ///< Private sequence or zero for an unsequenced marker.
  bool end_connection{}; ///< Close after the final byte of a terminal session reply.

  /// @brief Copies only the valid prefix of the encoded frame and its transport metadata.
  Reply &operator=(const Reply &other) noexcept {
    if (this != &other) {
      std::memcpy(frame.bytes.data(), other.frame.bytes.data(), other.frame.size);
      frame.size = other.frame.size;
      sequence = other.sequence;
      end_connection = other.end_connection;
    }
    return *this;
  }
};

/// @brief Stable connection slot shared by the TCP worker and the matcher.
struct Slot {
  /// @brief Allocates both SPSC queues for the slot.
  Slot(std::size_t inbound_slots, std::size_t reply_slots)
      : inbound(inbound_slots), outbound(reply_slots) {}

  SpscRing<optiq::Frame> inbound; ///< BlueZone produces, the matcher consumes.
  SpscRing<Reply> outbound; ///< The matcher produces, BlueZone consumes.
  /// The outbound ring publishes the single deferred message and releases it after the final byte.
  optiq::Message session_message{};
  std::atomic<Phase> phase{Phase::free};
  std::atomic<bool> close_requested{false}; ///< Matcher requests descriptor closure by BlueZone.
  std::atomic<std::size_t> session{SIZE_MAX}; ///< Configured identity index, or the unattached sentinel.
  std::atomic<bool> allow_intake{true}; ///< Matcher protocol gate during Logon and replay.
  std::uint64_t opened_ns{}; ///< Steady-clock timestamp set by BlueZone before publishing open.
};

/// @brief Acceptance-only controls for withholding writes or forcing a partial write.
struct SendGate {
  std::atomic<bool> allow{true}; ///< Global write permission for this session's socket.
  std::atomic<std::size_t> remaining{SIZE_MAX}; ///< Byte limit, with SIZE_MAX meaning unlimited.
};

/// @brief Shared order transport state. Only the BlueZone actor owns socket descriptors.
struct Transport {
  /// @brief Reserves the connection slots and diagnostic gates derived from the session configuration.
  explicit Transport(const Config &config);

  const Config &config;
  std::deque<Slot> slots;
  std::vector<SendGate> send_gates;
  std::atomic<std::uint64_t> accepted_connections{}; ///< Signals when the matcher should refresh its active slot list.
  std::atomic<bool> intake_paused{false}; ///< Global hold published when the command FIFO is full.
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
