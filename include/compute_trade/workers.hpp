/// @file
/// @brief Public contracts for publication and disconnect notice† workers.

#pragma once

#include "compute_trade/types.hpp"

#include <simplx.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace compute_trade {

struct BookChange;

/// @brief Host representation of one order-level change sent to the market publisher†.
struct MarketUpdate {
  /// @brief Market wire action values. A remove carries zero leaves†.
  enum class Action { add, modify, remove };
  Action action;
  std::uint32_t instrument;
  std::uint64_t order_id;
  std::uint8_t side;
  std::int64_t price;
  std::uint64_t remaining;
  std::uint64_t priority;
};

/// @brief Compact disconnect Kill† data retained in BlueZone† until client confirmation.
struct NoticeRecord {
  std::size_t slot; ///< Index reserved for this notice on both sides of the handoff.
  std::uint32_t sequence; ///< Sequence in the owner's private replay† stream.
  std::uint64_t order_id;
  std::uint32_t instrument;
  std::uint32_t access;
  std::uint16_t partition;
  optiq::Firm firm;
  std::uint64_t book_in_time{};
};

/// @brief An observed worker role and its Linux CPU and thread IDs.
struct WorkerLocation {
  std::string_view role;
  int cpu;
  int thread_id;
};

/// @brief Independent cumulative observations† from the publisher† and BlueZone†.
struct WorkerStatistics {
  std::uint64_t commands_completed;
  std::uint64_t market_updates_sent;
  std::uint64_t notices_copied;
  std::uint64_t publisher_callbacks; ///< Publisher† startup and payload handlers observed in diagnostics.
};

/// @brief Listener† and storage capacities plus the optional acceptance diagnostic sink.
struct WorkersConfig {
  std::string bind_address{"127.0.0.1"};
  std::uint16_t market_port{}; ///< Requested port. Zero delegates selection to the kernel.
  std::size_t market_capacity{4096}; ///< Number of records that can await complete TCP delivery.
  std::size_t notice_handoff_slots{8}; ///< Number of batches that can be offered concurrently.
  std::size_t notice_batch_size{16}; ///< Maximum records carried by one batch.
  std::size_t notice_capacity{4096}; ///< Addressable retained notice slots across all sessions†.
  /// Diagnostic sink invoked on worker threads. An empty sink disables diagnostic events.
  std::function<void(std::string_view, std::string)> diagnostic;
};

/// @brief Matcher†-facing API for market publication and disconnect notice† handoff.
/// @details The matcher† is the single producer. The publisher† consumes Event† payloads
/// in its handler and BlueZone† owns TCP delivery and notice copies. See the
/// [exchange architecture](../../docs/architecture.md#sequencing-publication-and-memory).
class Workers {
public:
  /// @brief Allocates fixed-size publication, handoff and retention storage.
  explicit Workers(WorkersConfig config);
  /// @brief Releases shared storage after the actors† using it have stopped.
  ~Workers();
  /// @brief Prevents duplication of storage shared by live actors†.
  Workers(const Workers &) = delete;
  /// @brief Keeps the actor† storage tied to this owner.
  Workers &operator=(const Workers &) = delete;

  /// @brief Registers the publisher† on its own CPU and the market socket and notice actors† on BlueZone†.
  /// @param[in,out] sequence Engine startup sequence to populate.
  /// @param publisher_cpu Linux logical CPU† for the market encoder.
  /// @param blue_cpu Linux logical CPU† for market TCP delivery and notice copying.
  /// @pre This object outlives the engine started from the sequence.
  void add_actors(tredzone::Engine::StartSequence &sequence,
                  tredzone::Actor::CoreId publisher_cpu,
                  tredzone::Actor::CoreId blue_cpu);
  /// @return The bound market port, including a kernel-assigned ephemeral port†.
  std::uint16_t market_port() const noexcept;
  /// @return Whether a market write detected a terminal subscriber† error or a sustained stall.
  bool market_failed() const noexcept;
  /// @return Bytes already sent from the incomplete market update, or zero at a frame† boundary.
  /// @pre The engine has stopped and joined all workers.
  std::size_t partial_market_bytes_at_stop() const noexcept;
  /// @return Observed publisher† and BlueZone† locations, in that order. IDs start at -1.
  std::array<WorkerLocation, 2> placement() const noexcept;
  /// @return A snapshot of independent counters. The command total is sampled on BlueZone†.
  WorkerStatistics statistics() const noexcept;

  /// @return Producer credits† available after the subscriber† is ready. A credit† returns after a complete send.
  std::size_t market_available() const noexcept;
  /// @return Destination for this command's buffered market Events†.
  const tredzone::Actor::ActorId &publisher_id() const noexcept;
  /// @brief Project a complete plan† into unpublished, batch-owned Event† data.
  /// No pointer into the matcher† or its reusable plan† crosses cores.
  void stage_market(tredzone::Actor::Event::BufferedPipe &pipe,
                    std::span<const BookChange> changes, std::uint64_t command_sequence);
  /// @brief Charge credits† and release the staged Events† in the same turn after commit.
  void publish(tredzone::Actor::Event::BufferedPipe &pipe, std::size_t count);

  /// @brief Copies records into an available lane and sends its index to BlueZone†.
  /// @param sender Matcher† actor† that owns the producer side.
  /// @param batch_id Nonzero identifier returned when the copy completes.
  /// @param records Nonempty batch bounded by the configured batch size.
  /// @return False if every lane is in flight. The caller keeps the batch queued for retry.
  bool offer_notices(tredzone::Actor &sender, std::uint64_t batch_id,
                     std::span<const NoticeRecord> records);
  /// @brief Returns IDs of copied batches and releases their lanes for reuse.
  /// @return A view valid until the next call.
  std::span<const std::uint64_t> collect_notice_batches() noexcept;
  /// @param slot Reserved record index within the configured notice capacity.
  /// @return A copy of the BlueZone† record once available, or an empty optional.
  std::optional<NoticeRecord> retained_notice(std::size_t slot) const noexcept;
  /// @brief Releases a retained record after its batch is copied and the client confirms it.
  /// @param slot The retained record's index, available for a subsequent handoff.
  void release_notice(std::size_t slot) noexcept;
  /// @brief Acceptance control limiting the prefix of the current market update sent to TCP.
  /// A value at least as large as a frame† restores unrestricted batch writes.
  void set_market_frame_prefix(std::size_t bytes) noexcept;
  /// @brief Enables or pauses notice copying for acceptance tests.
  void set_notice_copy(bool enabled) noexcept;
  /// @brief Records matcher† completion for the periodic BlueZone† statistics sample.
  void record_command() noexcept;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace compute_trade
