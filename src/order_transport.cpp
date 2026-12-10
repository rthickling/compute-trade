/// @file
/// @brief BlueZone order-entry listener, frame assembly and nonblocking reply delivery.

#include "order_transport.hpp"

#include "app_config.hpp"
#include "app_io.hpp"
#include "diagnostics.hpp"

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

constexpr short peer_terminal_events = POLLRDHUP | POLLHUP | POLLERR;

/// @brief Converts a clock duration to the application's unsigned nanosecond representation.
std::uint64_t nanoseconds(auto since_epoch) {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(since_epoch).count());
}

/// @brief BlueZone-owned socket and partial input/output state for a reusable slot.
struct TcpConnection {
  Socket fd;
  std::array<std::byte, 4096> input{};
  std::size_t input_start{}; ///< Offset of the next unconsumed byte in input.
  std::size_t buffered{}; ///< Unconsumed bytes, including any fragment of the next frame.
  std::size_t written{}; ///< Offset into a partially written TCP frame.
  bool free{true}; ///< A closed socket waits for Retired before it is reusable.
  std::uint64_t submitted{}; ///< Input credits charged by this socket.
  std::vector<Reply> output; ///< Only BlueZone accesses the pending TCP bytes.
  std::uint64_t received{};
  std::uint64_t sent{};

  /// @brief The matcher charged a credit for this frame before releasing its Event.
  Reply &reserve() {
    if (received - sent >= output.size())
      throw std::logic_error("TCP delivery exceeded private reservation");
    return output[received++ % output.size()];
  }
  Clock::time_point pending_since{}; ///< First attempt or last write progress for the current reply.
  bool malformed_input{};
  bool write_reported{};
};

/// @brief Startup inputs and fatal-error sink for the order transport actor.
struct Init {
  const AppOptions &options;
  Transport &transport;
  Diagnostics &diagnostics;
  std::function<void(std::string_view)> fail;
};

/// @brief BlueZone TCP actor that delimits incoming frames and drains private replies.
/// @details Full protocol decoding and session sequencing are owned by the matcher.
class TcpWorker : public Actor, public Actor::Callback {
  Transport &transport_;
  Diagnostics &diag_;
  std::function<void(std::string_view)> fail_;
  Socket listener_;
  std::vector<TcpConnection> connections_;
  std::vector<pollfd> readiness_;
  std::vector<std::size_t> readiness_slots_;
  std::size_t first_input_{}; ///< Rotate the first eligible socket after each poll.
  int tid_{-1};
  int cpu_{-1};

  /// @brief Builds a diagnostic row with the configured identity and actual transport placement.
  Json with_session(std::size_t index) const {
    const auto &key = transport_.config.sessions[index].key;
    return Json::object().set("logical_access_id", key.access).set("partition_id", key.partition)
        .set("thread_id", tid_).set("cpu", cpu_)
        .set("iteration", getCorePerformanceCounters().getLoopTotalCount());
  }

  /// @brief Order EOF after every frame already offered on this pipe. The
  /// reverse Retired Event fences old replies before the index can be reused.
  void close(std::size_t index) {
    auto &connection = connections_[index];
    connection.fd.reset();
    Event::Pipe(*this, transport_.gateway_id).push<InputEvent>(
        index, std::span<const std::byte>{}, connection.submitted);
  }

  /// @brief Accepts one socket into a free slot and publishes its initialized state.
  void accept_connection(Clock::time_point now) {
    auto fd = app_io::accept(listener_);
    if (!fd)
      return;
    for (std::size_t index = 0; index < connections_.size(); ++index) {
      auto &slot = transport_.slots[index];
      auto &connection = connections_[index];
      if (!connection.free)
        continue;
      connection.free = false;
      connection.submitted = connection.received = connection.sent = 0;
      slot.consumed.store(0, std::memory_order_relaxed);
      slot.written.store(0, std::memory_order_relaxed);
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
  }

  /// @brief Reports retained bytes after a receive for logged-on sessions with diagnostics enabled.
  void record_partial_input(const Slot &slot, const TcpConnection &connection) {
    if (!diag_.enabled() || !connection.buffered)
      return;
    const auto session = slot.session.load(std::memory_order_acquire);
    if (session != SIZE_MAX)
      diag_.record("input_buffered", with_session(session).set("buffered_bytes", connection.buffered));
  }

  /// @brief Offer complete frames already in the TCP buffer, in byte order.
  /// A malformed header travels last so earlier frames execute before close.
  std::size_t dispatch_buffered(std::size_t index, std::size_t budget, bool logon) {
    auto &connection = connections_[index];
    auto &slot = transport_.slots[index];
    std::size_t frames = 0;
    std::size_t bytes = 0;
    while (frames < budget && connection.buffered - bytes >= optiq::header_size) {
      const auto input = std::span(connection.input)
                             .subspan(connection.input_start + bytes, connection.buffered - bytes);
      std::size_t length;
      try {
        length = optiq::frame_length(input);
      } catch (const std::invalid_argument &) {
        length = optiq::header_size;
        connection.malformed_input = true;
      }
      if (length > input.size())
        break;
      bytes += length;
      ++frames;
      if (connection.malformed_input)
        break;
    }
    if (!frames)
      return 0;

    const auto outstanding = connection.submitted - slot.consumed.load(std::memory_order_acquire);
    const auto available = transport_.config.limits.inbound_slots - outstanding;
    if (frames > available)
      throw std::runtime_error("capacity exceeded stage=ingress slot=" + std::to_string(index) +
                               " required=" + std::to_string(frames) +
                               " available=" + std::to_string(available));

    // Simplx appends allocations by byte count. Round the wire payload up
    // so the following Event wrapper starts on an eight-byte boundary.
    Event::Pipe pipe(*this, transport_.gateway_id);
    auto *payload = pipe.allocate<std::byte>((bytes + 7) & ~std::size_t{7});
    std::memcpy(payload, connection.input.data() + connection.input_start, bytes);
    if (logon)
      slot.allow_intake.store(false, std::memory_order_release);
    if (diag_.enabled() && !logon)
      diag_.record("input_batch", with_session(slot.session.load(std::memory_order_relaxed))
                       .set("first_frame", connection.submitted + 1).set("count", frames));
    connection.submitted += frames;
    pipe.push<InputEvent>(index, std::span<const std::byte>(payload, bytes), connection.submitted);
    connection.buffered -= bytes;
    connection.input_start = connection.buffered ? connection.input_start + bytes : 0;
    return frames;
  }

  /// @brief Use buffered bytes first, then try a single nonblocking read.
  /// Logon travels alone until the gateway reopens intake after replay.
  std::size_t read_frames(std::size_t index, Clock::time_point now, bool readable,
                          std::size_t budget) {
    auto &connection = connections_[index];
    auto &slot = transport_.slots[index];
    const bool logon = slot.session.load(std::memory_order_acquire) == SIZE_MAX;
    if (logon)
      budget = 1;
    if (connection.buffered >= optiq::header_size) {
      if (const auto frames = dispatch_buffered(index, budget, logon))
        return frames;
    }
    const bool expired = logon && nanoseconds(now.time_since_epoch()) - slot.opened_ns > nanoseconds(5s);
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
    const auto size = ::recv(connection.fd.get(), connection.input.data() + end,
                             connection.input.size() - end, 0);
    if (size <= 0) {
      if (!size || !app_io::retryable() || expired)
        close(index);
      return 0;
    }
    connection.buffered += static_cast<std::size_t>(size);
    const auto frames = dispatch_buffered(index, budget, logon);
    record_partial_input(slot, connection);
    return frames;
  }

  /// @brief A failed send may precede this socket's next input turn. Finish
  /// the eligible prefix already read from TCP before reporting the close.
  /// This exceptional path is bounded by the receive buffer and ingress credits.
  void write_failed(std::size_t index) {
    const auto &connection = connections_[index];
    const auto &slot = transport_.slots[index];
    if (connection.buffered >= optiq::header_size && !connection.malformed_input &&
        slot.allow_intake.load(std::memory_order_acquire) &&
        !slot.close_requested.load(std::memory_order_acquire))
      dispatch_buffered(index, SIZE_MAX, false);
    close(index);
  }

  /// @brief Advances a single private reply, preserving its offset across retries.
  /// @details Return a credit only after TCP has accepted the complete frame.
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
      if (now - connection.pending_since > 30s)
        write_failed(index);
      return false;
    }

    const auto sent = ::send(connection.fd.get(), frame.data(), limit, MSG_NOSIGNAL);
    if (sent <= 0) {
      if (sent == 0 || !app_io::retryable() || now - connection.pending_since > 30s)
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
  /// owner. The order of pushes to the gateway is the cross-session tie-break.
  /// Output service continues even after the input budget has been used.
  void poll_connections(Clock::time_point now) {
    readiness_.clear();
    readiness_slots_.clear();
    readiness_.push_back({listener_.get(), POLLIN, 0});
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

    const auto &limits = transport_.config.limits;
    auto remaining = std::min(limits.decode_frames_per_turn, limits.commands_per_turn);
    const auto size = readiness_slots_.size();
    const auto start = first_input_ < size ? first_input_ : 0;
    first_input_ = start + 1;
    for (std::size_t turn = 0; turn < size; ++turn) {
      const auto entry = (start + turn) % size;
      const auto index = readiness_slots_[entry];
      auto &connection = connections_[index];
      auto &slot = transport_.slots[index];
      const auto events = readiness_[entry + 1].revents;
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
    if (readiness_.front().revents & POLLIN)
      accept_connection(now);
  }

public:
  /// @brief Binds the order listener and preallocates connection and poll state.
  explicit TcpWorker(const Init &init)
      : transport_(init.transport), diag_(init.diagnostics), fail_(init.fail),
        listener_(app_io::listener(init.options.bind_address, init.options.port, transport_.port)),
        connections_(transport_.slots.size()) {
    transport_.tcp_id = getActorId();
    registerEventHandler<ReplyEvent>(*this);
    registerEventHandler<SessionEvent>(*this);
    registerEventHandler<Retired>(*this);
    registerUndeliveredEventHandler<InputEvent>(*this);
    for (auto &connection : connections_)
      connection.output.resize(transport_.config.limits.reply_slots);
    readiness_.reserve(connections_.size() + 1);
    readiness_slots_.reserve(connections_.size());
    registerCallback(*this);
  }

  /// @brief Preserve a truncated reply before actor destruction releases its socket and buffers.
  /// An earlier peer disconnect has already handed recovery to the session replay path.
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

  /// @brief Copy only the live prefix while the Event page is still valid.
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

  /// @brief Encode session control once. A partial write resumes from local storage.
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

  /// @brief Only the gateway can release a closed slot for another socket.
  void onEvent(const Retired &event) { connections_[event.slot].free = true; }

  /// @brief Publishes clock samples and advances nonblocking I/O on each BlueZone turn.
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
  const auto count = config.sessions.size() * 2 + 4;
  for (std::size_t index = 0; index < count; ++index)
    slots.emplace_back();
}

/// @brief Passes startup inputs and the exchange's failure callback to the BlueZone actor.
void add_actor(tredzone::Engine::StartSequence &start, Actor::CoreId cpu, const AppOptions &options,
               Transport &transport, Diagnostics &diagnostics,
               std::function<void(std::string_view)> fail) {
  start.addActor<TcpWorker>(cpu, Init{options, transport, diagnostics, std::move(fail)});
}

} // namespace compute_trade::order_transport
