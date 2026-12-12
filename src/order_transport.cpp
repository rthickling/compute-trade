/// @file
/// @brief BlueZone† order-entry† listener†, frame† assembly and nonblocking reply delivery.

#include "order_transport.hpp"

#include "app_config.hpp"
#include "app_io.hpp"
#include "diagnostics.hpp"
#include "ingress_order.hpp"

#include <poll.h>
#include <sched.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <format>
#include <stdexcept>
#include <span>

namespace compute_trade::order_transport {
namespace {

using namespace std::chrono_literals;
using app_io::Socket;
using Clock = std::chrono::steady_clock;
using tredzone::Actor;

// A missing TCP delivery can invalidate packet provenance. This deadline
// halts a stalled sequencer and never grants a later order priority.
constexpr auto ingress_delivery_timeout = 30s;
constexpr auto private_write_timeout = 30s; ///< Maximum time without TCP progress on a private reply†.
constexpr std::size_t receive_buffer_bytes = 4096; ///< Per-connection storage for partial and coalesced frames†.
// poll() watches the listener† and packet observer before the accepted sockets.
constexpr std::size_t observer_poll_index = 1;
constexpr std::size_t first_connection_poll_index = observer_poll_index + 1;
constexpr short peer_terminal_events = POLLRDHUP | POLLHUP | POLLERR;

/// @brief Converts a clock duration to the application's unsigned nanosecond representation.
std::uint64_t nanoseconds(auto since_epoch) {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(since_epoch).count());
}

/// @brief BlueZone†-owned socket and partial input/output state for a reusable slot.
struct TcpConnection {
  Socket fd;
  std::array<std::byte, receive_buffer_bytes> input{};
  std::size_t input_start{}; ///< Offset of the next unconsumed byte in input.
  std::size_t buffered{}; ///< Unconsumed bytes, including any fragment of the next frame†.
  ingress::Peer peer{};
  std::uint64_t dispatched_bytes{}; ///< TCP stream offset immediately preceding input_start.
  std::size_t staged_bytes{}, staged_frames{}; ///< Complete frames† selected by the socket service budget.
  bool closing{}; ///< Finish staged input before emitting the ordered close marker.
  std::optional<ingress::Arrival> close_boundary; ///< Last observed packet when the local close is sequenced†.
  std::size_t released_this_turn{}; ///< Enforce the per-connection limit when a held prefix becomes eligible.
  std::size_t written{}; ///< Offset into a partially written TCP frame†.
  bool free{true}; ///< A closed socket waits for Retired before it is reusable.
  std::uint64_t submitted{}; ///< Input credits† charged by this socket.
  std::vector<Reply> output; ///< Only BlueZone† accesses the pending TCP bytes.
  std::uint64_t received{};
  std::uint64_t sent{};

  /// @brief The matcher† charged a credit† for this frame† before releasing its Event†.
  Reply &reserve() {
    if (received - sent >= output.size())
      throw std::logic_error("TCP delivery exceeded private reservation");
    return output[received++ % output.size()];
  }
  Clock::time_point pending_since{}; ///< First attempt or last write progress for the current reply.
  bool malformed_input{};
  bool write_reported{};
};

/// @brief Startup inputs and fatal-error sink for the order transport actor†.
struct Init {
  const AppOptions &options;
  Transport &transport;
  Diagnostics &diagnostics;
  std::function<void(std::string_view)> fail;
};

/// @brief BlueZone† TCP actor† that delimits incoming frames† and drains private replies†.
/// @details Full protocol decoding and session† sequencing† are owned by the matcher†.
class TcpWorker : public Actor, public Actor::Callback {
  Transport &transport_;
  Diagnostics &diag_;
  std::function<void(std::string_view)> fail_;
  Socket listener_;
  ingress::PacketObserver ingress_;
  std::vector<TcpConnection> connections_;
  std::vector<pollfd> readiness_;
  std::vector<std::size_t> readiness_slots_;
  bool probe_again_{}; ///< A bounded capture read stopped before proving the queue was empty.
  std::optional<ingress::Arrival> awaiting_tcp_; ///< Ranked packet whose frame† has yet to reach socket service.
  Clock::time_point awaiting_since_{};
  std::size_t first_input_{}; ///< Rotate the first eligible socket after each poll.
  int tid_{-1};
  int cpu_{-1};

  /// @brief Builds a diagnostic row with the configured identity and actual transport placement†.
  Json with_session(std::size_t index) const {
    const auto &key = transport_.config.sessions[index].key;
    return Json::object().set("logical_access_id", key.access).set("partition_id", key.partition)
        .set("thread_id", tid_).set("cpu", cpu_)
        .set("iteration", getCorePerformanceCounters().getLoopTotalCount());
  }

  /// @brief Order EOF after every frame† already offered on this pipe. The
  /// reverse Retired Event† fences old replies before the index can be reused.
  void close(std::size_t index) {
    auto &connection = connections_[index];
    connection.fd.reset();
    connection.closing = true;
    connection.buffered = connection.staged_bytes; // A partial trailing frame† has no priority.
  }

  /// @brief Accepts one socket into a free slot and publishes its initialized state.
  void accept_connection(Clock::time_point now) {
    sockaddr_in address{};
    auto fd = app_io::accept(listener_, true, &address);
    if (!fd)
      return;
    const ingress::Peer peer{ntohl(address.sin_addr.s_addr), ntohs(address.sin_port)};
    for (std::size_t index = 0; index < connections_.size(); ++index) {
      auto &slot = transport_.slots[index];
      auto &connection = connections_[index];
      if (!connection.free)
        continue;
      connection.free = false;
      connection.submitted = connection.received = connection.sent = 0;
      slot.consumed.store(0, std::memory_order_relaxed);
      slot.written.store(0, std::memory_order_relaxed);
      connection.peer = peer;
      connection.dispatched_bytes = connection.staged_bytes = connection.staged_frames = 0;
      connection.closing = false;
      connection.close_boundary.reset();
      connection.fd = std::move(fd);
      connection.input_start = 0;
      connection.buffered = 0;
      connection.written = 0;
      connection.pending_since = {};
      connection.malformed_input = false;
      connection.write_reported = false;
      slot.close_requested.store(false, std::memory_order_relaxed);
      slot.session.store(SIZE_MAX, std::memory_order_relaxed);
      slot.allow_intake.store(true, std::memory_order_relaxed);
      slot.opened_ns = nanoseconds(now.time_since_epoch());
      return;
    }
    ingress_.forget(peer); // A connection refused for lack of a slot owns no packet history.
  }

  /// @brief Reports retained bytes after a receive for logged-on sessions† with diagnostics enabled.
  void record_partial_input(const Slot &slot, const TcpConnection &connection) {
    if (!diag_.enabled() || connection.buffered == connection.staged_bytes)
      return;
    const auto session = slot.session.load(std::memory_order_acquire);
    if (session != SIZE_MAX)
      diag_.record("input_buffered", with_session(session).set("buffered_bytes", connection.buffered - connection.staged_bytes));
  }

  /// Inspect the SBE† framing header. Forward a malformed header to the gateway†
  /// after earlier valid frames† so its normal connection-local rejection applies.
  static std::size_t next_length(std::span<const std::byte> input, bool &malformed) {
    if (input.size() < optiq::header_size)
      return optiq::header_size;
    try {
      return optiq::frame_length(input);
    } catch (const std::invalid_argument &) {
      malformed = true;
      return optiq::header_size;
    }
  }

  /// Socket service only. The packet observer independently decides when a
  /// staged frame† may enter the one gateway† pipe.
  std::size_t stage_buffered(std::size_t index, std::size_t budget, bool logon) {
    auto &c = connections_[index];
    auto &slot = transport_.slots[index];
    if ((logon && c.staged_frames) || c.malformed_input)
      return 0;
    std::size_t frames = 0;
    const auto first = c.submitted + c.staged_frames + 1;
    while (frames < budget && c.buffered - c.staged_bytes >= optiq::header_size) {
      const auto input = std::span(c.input).subspan(c.input_start + c.staged_bytes, c.buffered - c.staged_bytes);
      const auto length = next_length(input, c.malformed_input);
      if (length > input.size())
        break;
      c.staged_bytes += length;
      ++frames;
      if (c.malformed_input)
        break;
    }
    if (!frames)
      return 0;
    const auto outstanding = c.submitted + c.staged_frames - slot.consumed.load(std::memory_order_acquire);
    const auto available = transport_.config.limits.inbound_slots - outstanding;
    if (frames > available)
      throw std::runtime_error("capacity exceeded stage=ingress slot=" + std::to_string(index) +
                               " required=" + std::to_string(frames) + " available=" + std::to_string(available));
    c.staged_frames += frames;
    if (diag_.enabled() && !logon)
      diag_.record("input_batch", with_session(slot.session.load(std::memory_order_relaxed))
                       .set("first_frame", first).set("count", frames));
    return frames;
  }

  /// Frame† and lifecycle ordering on the single gateway† pipe.
  struct Priority {
    ingress::Arrival arrival;
    bool is_close; ///< Local lifecycle markers follow frames† at the same observed boundary.
    auto operator<=>(const Priority &) const = default;
  };

  /// Read the frame† length from observed bytes if TCP has yet to be serviced.
  /// A header alone cannot hold up a completed request on another connection.
  std::optional<Priority> head(std::size_t index) {
    auto &c = connections_[index];
    if (!c.staged_frames && c.closing)
      return Priority{*c.close_boundary, true};
    if ((!c.fd || c.malformed_input) && !c.staged_frames)
      return {};
    if (!c.staged_frames && (!transport_.slots[index].allow_intake.load(std::memory_order_acquire) ||
                             transport_.slots[index].close_requested.load(std::memory_order_acquire)))
      return {};
    const auto *stream = ingress_.claim(c.peer);
    if (!stream)
      return {};
    bool malformed = false;
    std::array<std::byte, optiq::header_size> observed_header;
    auto bytes = std::span<const std::byte>(c.input).subspan(c.input_start, c.buffered);
    if (bytes.size() < observed_header.size()) {
      if (!stream->peek_prefix(observed_header))
        return {};
      bytes = observed_header;
    }
    const auto end = c.dispatched_bytes + next_length(bytes, malformed);
    const auto stamp = stream->completion(end);
    return stamp ? std::optional(Priority{*stamp, false}) : std::nullopt;
  }

  /// Flush the selected stream through its last staged frame† ahead of every
  /// competitor. Equal packet keys within this stream retain byte order.
  std::size_t release(std::size_t index, ingress::Arrival first_arrival,
                      std::optional<Priority> competitor, std::size_t budget) {
    auto &c = connections_[index];
    auto &slot = transport_.slots[index];
    auto &stream = *ingress_.find(c.peer);
    const auto input = std::span(c.input).subspan(c.input_start, c.staged_bytes);
    std::size_t bytes = 0, frames = 0;
    while (frames < std::min(c.staged_frames, budget)) {
      bool malformed = false;
      const auto length = next_length(input.subspan(bytes), malformed);
      const auto stamp = stream.completion(c.dispatched_bytes + bytes + length);
      if (!stamp || (frames && competitor && Priority{*stamp, false} >= *competitor))
        break;
      bytes += length;
      ++frames;
    }
    const auto session = slot.session.load(std::memory_order_acquire);
    stream.verify_and_retire(input.first(bytes));
    Event::Pipe pipe(*this, transport_.gateway_id);
    // Simplx† appends byte allocations. Pad this payload so the following
    // InputEvent wrapper starts on its natural alignment.
    constexpr std::size_t alignment = alignof(InputEvent);
    const auto padded = (bytes + alignment - 1) & ~(alignment - 1);
    auto *payload = pipe.allocate<std::byte>(padded);
    std::memcpy(payload, input.data(), bytes);
    if (session == SIZE_MAX)
      slot.allow_intake.store(false, std::memory_order_release);
    c.submitted += frames;
    pipe.push<InputEvent>(index, std::span<const std::byte>(payload, bytes), c.submitted);
    if (diag_.enabled() && session != SIZE_MAX)
      diag_.record("ingress_release", with_session(session).set("first_frame", c.submitted - frames + 1)
                       .set("count", frames).set("rx_ns", first_arrival.nanoseconds)
                       .set("rx_packet", first_arrival.packet));
    c.dispatched_bytes += bytes;
    c.staged_frames -= frames;
    c.staged_bytes -= bytes;
    c.buffered -= bytes;
    c.input_start = c.buffered ? c.input_start + bytes : 0;
    c.released_this_turn += frames;
    return frames;
  }

  /// An earlier packet can belong to a socket serviced on a later turn.
  /// Hold the later frame† until its predecessor has been framed, without
  /// waiting on a socket in the matcher† or using a timer to guess readiness.
  /// @see [Order-entry† ingress†](../docs/architecture.md#order-entry-ingress) for the priority rule.
  void sequence(bool capture_drained, std::size_t budget, Clock::time_point now) {
    if (std::ranges::none_of(connections_, [](const auto &c) { return c.staged_frames || c.closing; })) {
      awaiting_tcp_.reset();
      return;
    }
    const auto &limits = transport_.config.limits;
    const auto per_connection = std::min(limits.receive_frames_per_connection_turn,
                                         limits.decode_frames_per_connection_turn);
    for (auto &c : connections_) {
      c.released_this_turn = 0;
      if (c.closing && !c.close_boundary)
        c.close_boundary = ingress_.latest();
      if (c.staged_frames && capture_drained) {
        const auto *flow = ingress_.find(c.peer);
        if (!flow || !flow->completion(c.dispatched_bytes + c.staged_bytes))
          throw std::runtime_error("TCP delivered order bytes without ingress provenance");
      }
    }
    for (;;) {
      // Only each connection's head can win because TCP preserves byte order. Pass the runner-up
      // to release() so it ends the winning batch before a later frame† would overtake that competitor.
      std::optional<Priority> first, second;
      std::size_t winner{};
      for (std::size_t i = 0; i < connections_.size(); ++i) {
        const auto key = head(i);
        if (!key)
          continue;
        if (!first || *key < *first) {
          second = first;
          first = key;
          winner = i;
        } else if (!second || *key < *second) {
          second = key;
        }
      }
      if (!first)
        break;
      auto &c = connections_[winner];
      if (!first->is_close && !c.staged_frames) {
        if (awaiting_tcp_ != first->arrival) {
          awaiting_tcp_ = first->arrival;
          awaiting_since_ = now;
        } else if (now - awaiting_since_ >= ingress_delivery_timeout) {
          throw std::runtime_error("earlier ingress frame unavailable from TCP before sequencing deadline");
        }
        break;
      }
      awaiting_tcp_.reset();
      if (first->is_close) {
        Event::Pipe(*this, transport_.gateway_id).push<InputEvent>(winner, std::span<const std::byte>{}, c.submitted);
        ingress_.forget(c.peer);
        c.closing = false;
      } else if (budget && c.released_this_turn < per_connection) {
        budget -= release(winner, first->arrival, second, std::min(budget, per_connection - c.released_this_turn));
      } else {
        break; // Leave the next frame† at the head when its service budget is exhausted.
      }
    }
  }

  /// @brief Use buffered bytes first, then try a single nonblocking read.
  /// Logon† travels alone until the gateway† reopens intake after replay†.
  std::size_t read_frames(std::size_t index, Clock::time_point now, bool readable,
                          std::size_t budget) {
    auto &connection = connections_[index];
    auto &slot = transport_.slots[index];
    const bool logon = slot.session.load(std::memory_order_acquire) == SIZE_MAX;
    if (logon)
      budget = 1;
    if (connection.buffered >= optiq::header_size) {
      if (const auto frames = stage_buffered(index, budget, logon))
        return frames;
    }
    const bool expired = logon && nanoseconds(now.time_since_epoch()) - slot.opened_ns > nanoseconds(logon_timeout);
    if (!readable) {
      if (expired)
        close(index);
      return 0;
    }
    auto end = connection.input_start + connection.buffered;
    if (end == connection.input.size()) {
      std::memmove(connection.input.data(), connection.input.data() + connection.input_start,
                   connection.buffered);
      connection.input_start = 0;
      end = connection.buffered;
    }
    if (end == connection.input.size())
      return 0; // The capture frontier or a dispatch budget still owns this prefix.
    const auto size = ::recv(connection.fd.get(), connection.input.data() + end,
                             connection.input.size() - end, 0);
    if (size <= 0) {
      if (!size || !app_io::retryable() || expired)
        close(index);
      return 0;
    }
    connection.buffered += static_cast<std::size_t>(size);
    const auto frames = stage_buffered(index, budget, logon);
    record_partial_input(slot, connection);
    return frames;
  }

  /// @brief A failed send may precede this socket's next input turn. Finish
  /// the eligible prefix already read from TCP before reporting the close.
  /// This exceptional path is bounded by the receive buffer and ingress† credits†.
  void write_failed(std::size_t index) {
    const auto &connection = connections_[index];
    const auto &slot = transport_.slots[index];
    const bool logon = slot.session.load(std::memory_order_acquire) == SIZE_MAX;
    if (connection.buffered >= optiq::header_size && !connection.malformed_input &&
        slot.allow_intake.load(std::memory_order_acquire) &&
        !slot.close_requested.load(std::memory_order_acquire))
      stage_buffered(index, logon ? 1 : SIZE_MAX, logon);
    close(index);
  }

  /// @brief Advances a single private reply†, preserving its offset across retries.
  /// @details Return a credit† only after TCP has accepted the complete frame†.
  /// @return True if a full reply was sent and the caller may send another this turn.
  bool write_frame(std::size_t index, Clock::time_point now, bool writable) {
    auto &connection = connections_[index];
    auto &slot = transport_.slots[index];
    if (connection.sent == connection.received)
      return false;
    const auto &reply = connection.output[connection.sent % connection.output.size()];
    if (connection.pending_since == Clock::time_point{})
      connection.pending_since = now;
    const auto session = slot.session.load(std::memory_order_acquire);
    const auto frame = reply.frame.view().subspan(connection.written);
    auto *gate = session == SIZE_MAX ? nullptr : &transport_.send_gates[session];
    auto budget = gate ? gate->remaining.load(std::memory_order_acquire) : SIZE_MAX;
    auto limit = std::min(frame.size(), budget);
    if (gate && !gate->allow.load(std::memory_order_acquire))
      limit = 0;
    if (!limit) {
      if (diag_.enabled() && !connection.write_reported && session != SIZE_MAX) {
        diag_.record("private_write_blocked", with_session(session).set("sequence", reply.sequence)
                         .set("bytes_written", connection.written));
        connection.write_reported = true;
      }
      return false;
    }
    if (!writable) {
      if (now - connection.pending_since > private_write_timeout)
        write_failed(index);
      return false;
    }

    const auto sent = ::send(connection.fd.get(), frame.data(), limit, MSG_NOSIGNAL);
    if (sent <= 0) {
      if (sent == 0 || !app_io::retryable() || now - connection.pending_since > private_write_timeout)
        write_failed(index);
      return false;
    }
    const auto count = static_cast<std::size_t>(sent);
    connection.pending_since = now;
    connection.written += count;
    if (gate && budget != SIZE_MAX)
      gate->remaining.compare_exchange_strong(budget, budget - count, std::memory_order_relaxed);
    if (connection.written != reply.frame.size)
      return false;

    if (diag_.enabled() && reply.sequence && session != SIZE_MAX)
      diag_.record("private_frame_written", with_session(session).set("sequence", reply.sequence));
    const bool end_connection = reply.end_connection;
    slot.written.store(++connection.sent, std::memory_order_release);
    connection.written = 0;
    connection.write_reported = false;
    connection.pending_since = {};
    if (end_connection)
      close(index);
    return !end_connection;
  }

  /// @brief Select one bounded, rotating input turn on the single socket
  /// owner. Socket rotation controls service opportunities. Packet observations† control dispatch.
  /// Output service continues even after the input budget has been used.
  void poll_connections(Clock::time_point now) {
    readiness_.clear();
    readiness_slots_.clear();
    readiness_.push_back({listener_.get(), POLLIN, 0});
    readiness_.push_back({ingress_.fd(), POLLIN, 0});
    for (std::size_t index = 0; index < connections_.size(); ++index) {
      auto &slot = transport_.slots[index];
      auto &connection = connections_[index];
      if (!connection.fd)
        continue;
      if (slot.close_requested.load(std::memory_order_acquire)) {
        close(index);
        continue;
      }
      short interests = POLLRDHUP;
      if (slot.allow_intake.load(std::memory_order_acquire) && !connection.malformed_input)
        interests |= POLLIN;
      if (connection.received != connection.sent)
        interests |= POLLOUT;
      readiness_.push_back({connection.fd.get(), interests, 0});
      readiness_slots_.push_back(index);
    }
    if (::poll(readiness_.data(), readiness_.size(), 0) < 0) {
      if (errno != EINTR)
        app_io::socket_error("poll order transport");
      return;
    }

    if (readiness_[observer_poll_index].revents & (POLLERR | POLLHUP | POLLNVAL))
      throw std::runtime_error("order ingress observer unavailable");
    const auto &limits = transport_.config.limits;
    const auto turn_budget = std::min(limits.decode_frames_per_turn, limits.commands_per_turn);
    auto remaining = turn_budget;
    const auto size = readiness_slots_.size();
    const auto start = first_input_ < size ? first_input_ : 0;
    first_input_ = start + 1;
    for (std::size_t turn = 0; turn < size; ++turn) {
      const auto entry = (start + turn) % size;
      const auto index = readiness_slots_[entry];
      auto &connection = connections_[index];
      auto &slot = transport_.slots[index];
      const auto events = readiness_[entry + first_connection_poll_index].revents;
      const bool intake = slot.allow_intake.load(std::memory_order_acquire);
      // A FIN can follow valid pipelined bytes while ReplayComplete is
      // still in flight. Drain those bytes once eligible, then sequence EOF.
      if ((events & POLLNVAL) || (!intake && (events & (POLLHUP | POLLERR)))) {
        close(index);
        continue;
      }
      const bool writable = events & (POLLOUT | POLLHUP | POLLERR);
      for (std::size_t sent = 0; sent < transport_.config.limits.replies_per_connection_turn; ++sent) {
        if (!write_frame(index, now, writable))
          break;
      }
      if (remaining && intake && connection.fd && !connection.malformed_input) {
        const bool readable = events & (POLLIN | peer_terminal_events);
        if (readable || connection.buffered >= optiq::header_size ||
            slot.session.load(std::memory_order_acquire) == SIZE_MAX) {
          const auto budget = std::min({remaining, limits.receive_frames_per_connection_turn,
                                        limits.decode_frames_per_connection_turn});
          remaining -= read_frames(index, now, readable, budget);
          if (!remaining)
            first_input_ = entry + 1;
        }
      }
    }
    // Drain after the TCP reads. At EAGAIN the tap must account for every
    // byte just staged, since packet sockets see ingress† before TCP delivery.
    const bool observe = probe_again_ || (readiness_[observer_poll_index].revents & POLLIN) || remaining < turn_budget;
    const bool drained = observe && ingress_.receive();
    probe_again_ = observe && !drained;
    sequence(drained, turn_budget, now);
    if (readiness_.front().revents & POLLIN)
      accept_connection(now);
  }

public:
  /// @brief Binds the order listener† and preallocates connection and poll state.
  explicit TcpWorker(const Init &init)
      : transport_(init.transport), diag_(init.diagnostics), fail_(init.fail),
        listener_(app_io::listener(init.options.bind_address, init.options.port, transport_.port, false)),
        ingress_(listener_.get(), init.options.ingress_interface, init.options.bind_address, transport_.port,
                 transport_.slots.size() + app_io::listen_backlog, transport_.config.limits.ingress_packet_slots,
                 transport_.config.limits.ingress_window_bytes),
        connections_(transport_.slots.size()) {
    if (::listen(listener_.get(), app_io::listen_backlog) < 0)
      app_io::socket_error("listen on timestamped order ingress");
    transport_.tcp_id = getActorId();
    registerEventHandler<ReplyEvent>(*this);
    registerEventHandler<SessionEvent>(*this);
    registerEventHandler<Retired>(*this);
    registerUndeliveredEventHandler<InputEvent>(*this);
    for (auto &connection : connections_)
      connection.output.resize(transport_.config.limits.reply_slots);
    readiness_.reserve(connections_.size() + first_connection_poll_index);
    readiness_slots_.reserve(connections_.size());
    registerCallback(*this);
  }

  /// @brief Preserve a truncated reply before actor† destruction releases its socket and buffers.
  /// An earlier peer disconnect has already handed recovery to the session† replay† path.
  ~TcpWorker() noexcept override {
    for (std::size_t slot = 0; slot < connections_.size(); ++slot) {
      const auto &connection = connections_[slot];
      if (connection.fd && connection.written) {
        const auto &reply = connection.output[connection.sent % connection.output.size()];
        transport_.partial_reply_at_stop = {slot, reply.sequence, connection.written, reply.frame.size};
        break;
      }
    }
  }

  /// @brief A lost batch or close marker breaks the socket's input sequence.
  void onUndeliveredEvent(const InputEvent &event) {
    throw std::runtime_error(std::format(
        "undelivered critical Event type=InputEvent sender=order_transport slot={} through={} bytes={}",
        event.slot, event.through, event.bytes.size()));
  }

  /// @brief Copy only the live prefix while the Event page† is still valid.
  /// History retains a separate copy if the connection closed in transit.
  void onEvent(const ReplyEvent &batch) {
    for (const auto &entry : batch.records) {
      auto &connection = connections_[entry.slot];
      if (!connection.fd)
        continue;
      auto &reply = connection.reserve();
      reply.sequence = entry.sequence;
      reply.end_connection = false;
      reply.frame.size = entry.size;
      std::memcpy(reply.frame.bytes.data(), entry.bytes.data(), entry.size);
    }
  }

  /// @brief Encode session† control once. A partial write resumes from local storage.
  void onEvent(const SessionEvent &event) {
    auto &connection = connections_[event.slot];
    if (!connection.fd)
      return;
    auto &reply = connection.reserve();
    reply.sequence = event.sequence;
    reply.end_connection = event.close;
    optiq::encode_into(event.message, reply.frame);
    const auto session = transport_.slots[event.slot].session.load(std::memory_order_acquire);
    if (diag_.enabled() && session != SIZE_MAX) {
      const auto type = event.message.type;
      diag_.record(type == optiq::Template::LogonAck ? "logon_ack_encoded" : "replay_frame_encoded",
                   with_session(session).set("sequence", event.sequence)
                       .set("template_id", static_cast<unsigned>(type)));
    }
  }

  /// @brief Only the gateway† can release a closed slot for another socket.
  void onEvent(const Retired &event) { connections_[event.slot].free = true; }

  /// @brief Publishes clock samples and advances nonblocking I/O on each BlueZone† turn.
  void onCallback() noexcept {
    try {
      const auto now = Clock::now();
      transport_.monotonic_ns.store(nanoseconds(now.time_since_epoch()), std::memory_order_release);
      transport_.epoch_ns.store(nanoseconds(std::chrono::system_clock::now().time_since_epoch()),
                                std::memory_order_release);
      if (tid_ < 0) {
        tid_ = ::gettid();
        cpu_ = ::sched_getcpu();
        transport_.cpu.store(cpu_, std::memory_order_relaxed);
        transport_.tid.store(tid_, std::memory_order_release);
      }
      poll_connections(now);
      registerCallback(*this);
    } catch (const std::exception &error) {
      fail_(error.what());
    } catch (...) {
      fail_("unknown order transport failure");
    }
  }
};

} // namespace

Transport::Transport(const Config &configuration)
    : config(configuration), send_gates(config.sessions.size()) {
  // Allow overlapping connections during reconnects and additional sockets awaiting identification.
  constexpr std::size_t slots_per_session = 2;
  constexpr std::size_t extra_socket_slots = 4;
  const auto count = config.sessions.size() * slots_per_session + extra_socket_slots;
  for (std::size_t index = 0; index < count; ++index)
    slots.emplace_back();
}

/// @brief Passes startup inputs and the exchange's failure callback to the BlueZone† actor†.
void add_actor(tredzone::Engine::StartSequence &start, Actor::CoreId cpu, const AppOptions &options,
               Transport &transport, Diagnostics &diagnostics,
               std::function<void(std::string_view)> fail) {
  start.addActor<TcpWorker>(cpu, Init{options, transport, diagnostics, std::move(fail)});
}

} // namespace compute_trade::order_transport
