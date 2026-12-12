/// @file
/// @brief Exchange supervision and the matcher† actor's† command and session† state machines.

#include "compute_trade/app.hpp"
#include "compute_trade/workers.hpp"
#include "app_config.hpp"
#include "app_io.hpp"
#include "backpressure.hpp"
#include "diagnostics.hpp"
#include "order_transport.hpp"
#include "worker_events.hpp"

#include <simplx.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <optional>
#include <thread>
#include <utility>

namespace compute_trade {
namespace {

using namespace std::chrono_literals;
using tredzone::Actor;
using tredzone::Engine;
using optiq::Message;
using optiq::Template;
using app_io::Socket;
using Clock = std::chrono::steady_clock;

constexpr std::size_t no_connection = SIZE_MAX;
constexpr std::size_t no_notice = SIZE_MAX;

using order_transport::PrivateOutput;
using order_transport::Reply;
using order_transport::Slot;

/// @brief Fixed-capacity FIFO† local to the matcher† thread. Callers manage admission.
/// @tparam T Element stored in each preallocated slot.
template <typename T>
class Ring {
  std::vector<T> storage_;
  std::size_t head_{};
  std::size_t count_{};

  /// @return An index wrapped once. Callers stay within one ring length of the head.
  std::size_t wrap(std::size_t index) const {
    return index < storage_.size() ? index : index - storage_.size();
  }

public:
  /// @brief Allocates all slot storage before the ring is used.
  explicit Ring(std::size_t capacity) : storage_(capacity) {}
  /// @return Number of queued records.
  std::size_t size() const { return count_; }
  /// @return Number of unused slots.
  std::size_t available() const { return storage_.size() - count_; }
  /// @return Whether the ring contains zero records.
  bool empty() const { return count_ == 0; }
  /// @brief Accesses a slot at an offset from the oldest item. The producer can address the tail.
  T &at(std::size_t index) { return storage_[wrap(head_ + index)]; }
  /// @brief Reads an existing slot by its offset from the oldest item.
  const T &at(std::size_t index) const { return storage_[wrap(head_ + index)]; }
  /// @return The oldest item. The caller must ensure the ring is nonempty.
  T &front() { return at(0); }
  /// @brief Copies a value to the tail. A full ring is an invariant violation.
  void push(const T &value) {
    if (!available())
      throw std::logic_error("exchange ring overflow");
    at(count_++) = value;
  }
  /// @brief Writes into the replay† tail in place, reclaiming the oldest slot when full.
  /// @details The writer fills the slot before the head or count is advanced. The
  /// returned reference remains valid until that slot is reused or the ring is destroyed.
  template <typename Write>
  const T &push_overwriting(Write write) {
    if (storage_.empty())
      throw std::logic_error("exchange ring has no storage");
    // When full, the tail wraps to the oldest entry.
    auto &slot = at(count_);
    write(slot);
    if (count_ == storage_.size())
      head_ = wrap(head_ + 1);
    else
      ++count_;
    return slot;
  }
  /// @brief Discards the oldest item. The caller must ensure the ring is nonempty.
  void pop() {
    head_ = wrap(head_ + 1);
    --count_;
  }
};

/// @brief Persistent logical-session† state retained across TCP connections.
/// @details Inbound, outbound and confirmed watermarks† belong to the identity.
/// Ordinary replies and disconnect notices† share the private sequence† space.
struct Session {
  SessionKey key;
  std::vector<AuthorizedFirm> firms;
  Ring<Reply> replay; ///< Recent encoded ordinary replies ordered by private sequence†.
  std::size_t active{no_connection}; ///< Attached order-transport slot, if any.
  std::size_t first_notice{no_notice}; ///< Head of this session's† retained notice chain.
  std::size_t last_notice{no_notice}; ///< Tail used to append the next sequenced† notice.
  std::uint32_t received{}; ///< Largest accepted inbound application sequence†.
  std::uint32_t outbound{}; ///< Last assigned outbound private application sequence†.
  std::uint32_t confirmed{}; ///< Highest valid client confirmation, including via Logon†.
  bool started{}; ///< This identity has attached at least once.
  std::optional<std::uint32_t> replay_through; ///< Diagnostic upper bound on staged replay†.

  /// @brief Starts an identity with the configured firm† list and an empty replay† ring.
  Session(const SessionRule &rule, std::size_t capacity)
      : key(rule.key), firms(rule.firms), replay(capacity) {}
};

/// @brief Matcher†-owned protocol state for one reusable socket slot†.
/// @details Replay† cursors index stable history until the transport sends ReplayComplete.
struct Connection {
  Slot &transport;
  const std::size_t index;
  std::uint64_t offered{}; ///< Includes Event† data in transit and unsent TCP bytes.
  std::optional<SessionIndex> session; ///< Attached logical identity.
  std::optional<SessionIndex> requested; ///< Logon† identity awaiting attachment.
  bool recovering{}; ///< Market-affecting requests wait while replay† runs.
  bool replay_complete_queued{}; ///< Completion must drain before reopening intake.
  std::uint32_t replay_cursor{}; ///< Last sequence already accounted for or queued for this connection.
  std::uint32_t replay_frontier{}; ///< Last private sequence† at attach.
  std::size_t replay_ordinary{}; ///< Position of the next candidate in the ordinary reply ring.
  std::size_t replay_notice{no_notice}; ///< Next candidate slot in this session's† notice chain.

  /// @brief Associates logical state with the corresponding reusable transport slot.
  Connection(Slot &slot, std::size_t id) : transport(slot), index(id) {}

  /// @brief Credits† return only after BlueZone† has completely sent the frame†.
  std::size_t pending() const {
    return offered - transport.written.load(std::memory_order_acquire);
  }
  /// @brief Detaches a connection while leaving transport recycling to BlueZone†.
  /// @details A later attach initializes the replay† cursors before they are used again.
  void reset() {
    offered = 0;
    session.reset();
    requested.reset();
    recovering = false;
    replay_complete_queued = false;
  }
};

/// @brief Diagnostic observation† from the actual thread and Simplx† loop iteration.
struct Sample {
  int thread_id{};
  int cpu{};
  std::uint64_t iteration{};

  /// @return The control-protocol encoding of the observation†.
  Json json() const {
    return Json::object().set("thread_id", thread_id).set("cpu", cpu).set("iteration", iteration);
  }
};

/// @brief Stack-only request context. Its lifetime ends before the next
/// frame† is decoded, including when a disconnect removes a whole session†.
struct Command {
  const Message &request;
  SessionIndex session{};
  std::uint64_t sequence{};
  std::uint64_t book_in_time{};
  Sample decode_started{};
  bool disconnect{};
  bool bad_sequence{};
};

/// @brief Matcher†-owned record for a disconnect Kill† awaiting handoff and confirmation.
/// @details Live orders† reserve capacity in aggregate. A concrete slot moves from
/// free to ready on disconnect, to offered on handoff, then to copied until reaped.
struct NoticeSlot {
  /// @brief Lifecycle of a concrete notice record across the worker boundary.
  enum class State { free, ready, offered, copied };
  NoticeRecord record{};
  std::size_t owner{};
  std::size_t next{no_notice};
  State state{State::free};
};

/// @brief Tracks offered slots until BlueZone† acknowledges their copy. ID zero marks an unused tracker.
struct NoticeBatch {
  std::uint64_t id{};
  std::vector<std::size_t> slots;
};

/// @brief One nonblocking acceptance-control request, including partial I/O and an optional pending wait.
struct Control {
  Socket fd;
  std::string input, output;
  std::size_t written{};
  std::optional<Json> waiting;
  Clock::time_point deadline{};

  /// @brief Starts an accepted control request with its initial I/O deadline.
  explicit Control(Socket socket) : fd(std::move(socket)), deadline(Clock::now() + 4s) {}
};

/// @brief State shared by the supervisor and Simplx† actors† until the engine stops.
struct AppState {
  std::shared_ptr<Workers> workers;
  order_transport::Transport transport;
  Diagnostics diag;
  [[no_unique_address]] BackpressureTelemetry backpressure;
  std::atomic<bool> failed{};
  std::atomic<int> matcher_tid{-1};
  std::atomic<int> matcher_cpu{-1};
  std::atomic_flag recording_error{};
  std::array<char, 512> error{};
  // Only the matcher† accesses these while running. After engine shutdown
  // the supervisor can also report them for failures on either other core.
  alignas(cache_line_bytes) std::uint64_t last_committed{};
  std::uint64_t last_published{};

  /// @brief Allocates transport state and selects whether the diagnostic log is enabled.
  AppState(const Config &config, bool diagnostics)
      : transport(config), diag(diagnostics), backpressure(config) {}

  /// @brief After join, diagnose any TCP frame† whose suffix was abandoned at shutdown.
  /// Each socket owner captured its final offset before closing. Keep an earlier fatal cause.
  void check_shutdown_output() {
    if (failed.load())
      return;
    const auto &reply = transport.partial_reply_at_stop;
    const auto market_bytes = workers->partial_market_bytes_at_stop();
    if (!reply && !market_bytes)
      return;
    std::string reason = "shutdown with partial TCP write";
    if (reply)
      reason += std::format(" private_slot={} private_sequence={} private_bytes_written={} private_frame_bytes={}",
                            reply->slot, reply->sequence, reply->bytes_written, reply->frame_bytes);
    if (market_bytes)
      reason += std::format(" market_sequence={} market_bytes_written={}",
                            workers->statistics().market_updates_sent + 1, market_bytes);
    fail(reason);
  }

  /// @brief Publishes the first fatal error to the supervisor without throwing.
  /// @details The winning writer releases the failure flag after filling the error buffer.
  void fail(std::string_view message) noexcept {
    if (recording_error.test_and_set(std::memory_order_relaxed))
      return;
    std::copy_n(message.begin(), std::min(message.size(), error.size() - 1), error.begin());
    failed.store(true, std::memory_order_release);
  }
};

/// @brief Formats a worker's observed Linux thread and logical CPU† IDs.
Json worker_row(std::string_view role, int cpu, int thread_id) {
  return Json::object().set("role", role).set("cpu", cpu).set("thread_id", thread_id);
}

/// @brief Collects worker placement†. The control socket exposes role aliases and
/// the placement† file records the shared BlueZone† thread and its responsibilities.
Json placement(const AppState &state, bool role_aliases) {
  const auto [publisher, blue] = state.workers->placement();
  auto workers = Json::array();
  workers.push(worker_row("gateway_matcher", state.matcher_cpu.load(), state.matcher_tid.load()));
  workers.push(worker_row(publisher.role, publisher.cpu, publisher.thread_id));
  if (role_aliases) {
    workers.push(worker_row("statistics", blue.cpu, blue.thread_id));
    workers.push(worker_row("disconnect_replay", blue.cpu, blue.thread_id));
    workers.push(worker_row("order_transport", state.transport.cpu.load(), state.transport.tid.load()));
  } else {
    auto responsibilities = Json::array();
    responsibilities.push("statistics");
    responsibilities.push("disconnect_replay");
    responsibilities.push("order_transport");
    workers.push(worker_row(blue.role, blue.cpu, blue.thread_id)
                     .set("responsibilities", std::move(responsibilities)));
  }
  return Json::object().set("process_id", ::getpid()).set("workers", std::move(workers));
}

/// @brief Input borrowed for matcher† actor† construction and shared state retained by the actor†.
struct GatewayInit {
  const AppOptions &options;
  const Config &config;
  std::shared_ptr<AppState> state;
};

/// @brief Matcher†-thread actor† that sequences†, validates, matches and retires application commands.
/// @details Owns the book† and logical session† state. BlueZone† owns TCP I/O and the
/// publisher† owns market encoding. See the [exchange architecture](../docs/architecture.md).
class Gateway : public Actor, public Actor::Callback {
  Limits limits_;
  std::shared_ptr<AppState> state_;
  ActorId market_destination_; ///< Publisher† installed earlier in the Simplx† start sequence.
  const std::vector<optiq::Firm> firm_names_; ///< Wire names in startup FirmID order.
  std::vector<Session> sessions_;
  std::vector<Connection> connections_;
  std::vector<std::size_t> recovering_; ///< Only sockets awaiting attachment or replay†.
  std::map<SessionKey, SessionIndex> session_indices_;
  std::vector<Control> controls_;

  app_io::UnixListener control_;
  Matcher<Actor::Allocator<std::byte>> matcher_;
  MatchPlan plan_;
  std::uint64_t next_command_{1};
  std::uint32_t next_execution_id_{1};
  std::optional<std::size_t> publication_cap_;
  bool fail_staging_{}; ///< Acceptance-only fault after staging both chains, before commit.
  std::vector<std::size_t> destinations_; ///< Sessions† touched by this command only.
  std::vector<std::size_t> reply_demand_; ///< Scratch counts of private frames† required per session†.

  std::vector<NoticeSlot> notices_;
  std::vector<std::size_t> free_notices_; ///< Pool of unassigned concrete notice slots.
  Ring<std::size_t> ready_notices_; ///< Ready notice slot indexes in offer order.
  std::vector<NoticeRecord> batch_;
  std::vector<NoticeBatch> notice_batches_;
  std::size_t outstanding_{};
  std::uint64_t next_batch_{1};
  std::size_t live_reservations_{}; ///< Guaranteed future slots for orders still resting.
  std::size_t notice_peak_{};
  std::size_t handoff_peak_{};

  /// @return The count of concrete notice slots in use, excluding live orders†' reservations.
  std::size_t notice_occupied() const { return notices_.size() - free_notices_.size(); }

  /// @return Actual matcher† placement† and loop count for a diagnostic stage.
  Sample sample() const {
    return {state_->matcher_tid.load(std::memory_order_relaxed),
            state_->matcher_cpu.load(std::memory_order_relaxed),
            getCorePerformanceCounters().getLoopTotalCount()};
  }

  /// @return The session† identity fields used to correlate control events.
  Json with_session(std::size_t index) const {
    const auto &key = sessions_[index].key;
    return Json::object().set("logical_access_id", key.access).set("partition_id", key.partition);
  }

  /// @return Common diagnostic fields for an admitted request or disconnect.
  Json with_command(const Command &command) const {
    auto row = with_session(command.session);
    row.set("command_sequence", command.sequence);
    if (command.disconnect)
      row.set("kind", "disconnect");
    else
      row.set("client_order_id", command.request.client_order_id)
          .set("book_in_time", command.book_in_time);
    return row;
  }

  /// @brief Appends a named event to the shared, bounded diagnostic history.
  void event(std::string_view name, Json row) { state_->diag.record(name, std::move(row)); }

  /// @brief Tracks the highest observed notice occupancy and number of in-flight batches.
  void update_peaks() {
    notice_peak_ = std::max(notice_peak_, live_reservations_ + notice_occupied());
    handoff_peak_ = std::max(handoff_peak_, outstanding_);
  }

  /// @brief The single ingress† actor† has already selected a total order.
  /// Sequence and execute synchronously, including synthetic disconnects.
  void execute(Command command) {
    if (next_command_ == UINT64_MAX)
      throw std::overflow_error("gateway command sequence exhausted");
    command.sequence = next_command_++;
    if (state_->diag.enabled())
      event("command_sequenced", with_command(command));
    apply(command);
  }

  /// @brief Remove this session† at the position of its close in the input stream.
  /// Detach first so the Kill† records go to recovery, never to a dying socket.
  void disconnect(std::size_t slot) {
    auto &connection = connections_[slot];
    if (connection.session) {
      const auto index = *connection.session;
      sessions_[index].active = no_connection;
      execute(Command{.request = {}, .session = index, .disconnect = true});
    }
    if (connection.requested || connection.recovering)
      std::erase(recovering_, slot);
    connection.reset();
  }

  /// @brief A malformed frame† ends just this stream. Ignore subsequent frames†
  /// already in flight until the transport confirms closure on its input pipe.
  void close_connection(std::size_t slot) {
    connections_[slot].transport.close_requested.store(true, std::memory_order_release);
    disconnect(slot);
  }

  /// @brief Account for private frames† from reservation through complete send.
  void charge(Connection &connection) {
    ++connection.offered;
    state_->backpressure.record([&](auto &log) {
      if (connection.session)
        log.observe_replies(*connection.session, connection.pending());
    });
  }

  /// @brief Logon† and replay† are deliberately single-flight. BlueZone† encodes
  /// these messages in its own socket storage during the Event† handler.
  void defer_session_reply(Connection &connection, const Message &message,
                           std::uint32_t sequence = 0, bool close = false) {
    if (connection.pending())
      throw std::logic_error("session message cannot replace pending output");
    Event::Pipe(*this, state_->transport.tcp_id).push<order_transport::SessionEvent>(
        connection.index, message, sequence, close);
    charge(connection);
  }

  /// @brief Releases the contiguous confirmed and copied prefix of a session's† notice chain.
  void reap_notices(Session &identity) {
    while (identity.first_notice != no_notice) {
      const auto slot = identity.first_notice;
      auto &notice = notices_[slot];
      if (notice.state != NoticeSlot::State::copied || notice.record.sequence > identity.confirmed)
        break;
      identity.first_notice = notice.next;
      state_->workers->release_notice(slot);
      notice.state = NoticeSlot::State::free;
      free_notices_.push_back(slot);
    }
    if (identity.first_notice == no_notice)
      identity.last_notice = no_notice;
  }

  /// @brief Advances a valid client watermark† and reclaims covered replay† and notice records.
  /// @details A claimed sequence beyond the last assigned private sequence† has no effect.
  void confirm(std::size_t owner, std::uint32_t through, bool record) {
    auto &identity = sessions_[owner];
    if (through > identity.outbound)
      return;
    identity.confirmed = std::max(identity.confirmed, through);
    while (!identity.replay.empty() && identity.replay.front().sequence <= identity.confirmed)
      identity.replay.pop();
    reap_notices(identity);
    if (record && state_->diag.enabled())
      event("private_confirmed", with_session(owner).set("sequence", through));
  }

  /// @brief Binds a requested identity, starts replay† and stages Logon Ack when the session† is ready.
  /// @details An active session† delays attachment until its ordered close. A request
  /// that remains blocked past the logon† deadline or claims a future watermark† is rejected.
  void attach(Connection &connection, std::size_t slot) {
    if (!connection.requested)
      return;
    const auto index = *connection.requested;
    auto &identity = sessions_[index];
    if (identity.active != no_connection) {
      const auto now = state_->transport.monotonic_ns.load(std::memory_order_acquire);
      if (std::chrono::nanoseconds(now - connection.transport.opened_ns) > order_transport::logon_timeout) {
        connection.requested.reset();
        defer_session_reply(connection,
                            Message{.type = Template::LogonReject, .logon_reject_code = optiq::session_attach_reject}, 0, true);
      }
      return;
    }
    if (connection.replay_cursor > identity.outbound) {
      connection.requested.reset();
      defer_session_reply(connection,
                          Message{.type = Template::LogonReject, .logon_reject_code = optiq::session_attach_reject}, 0, true);
      return;
    }

    connection.session = index;
    connection.transport.session.store(index, std::memory_order_release);
    connection.requested.reset();
    identity.active = slot;
    identity.started = true;
    connection.recovering = true;
    connection.replay_frontier = identity.outbound;
    connection.replay_cursor = std::max(connection.replay_cursor, identity.confirmed);
    confirm(index, connection.replay_cursor, false);
    // Disconnect has committed behind earlier commands and removed this session's†
    // orders, so it has no resting orders† that can produce fills†. Intake waits
    // until ReplayComplete is sent. The ordinary ring stays fixed during replay†.
    // Only confirmed notice links, which this cursor skips, can be reclaimed.
    connection.replay_ordinary = 0;
    connection.replay_notice = identity.first_notice;
    while (connection.replay_notice != no_notice &&
           notices_[connection.replay_notice].record.sequence <= connection.replay_cursor)
      connection.replay_notice = notices_[connection.replay_notice].next;
    defer_session_reply(connection, Message{.type = Template::LogonAck, .sequence = identity.received});
  }

  /// @brief Reconstructs a private disconnect Kill† from the retained compact record.
  Message notice_message(const NoticeRecord &notice) const {
    Message result{};
    result.type = Template::Kill;
    result.sequence = notice.sequence;
    result.firm = notice.firm;
    result.order_id = notice.order_id;
    result.instrument = notice.instrument;
    result.kill_reason = optiq::disconnect_cancel;
    result.time = optiq::null_order_id;
    result.book_in_time = notice.book_in_time;
    return result;
  }

  /// @brief Merges retained ordinary replies and copied notices in private-sequence† order.
  /// @details Sends at most one frame† when output is empty, waits for an uncopied
  /// notice, and emits a gap for missing reply history. Intake resumes after
  /// BlueZone† sends the entire completion marker.
  void stage_replay(Connection &connection) {
    if (!connection.recovering || connection.pending())
      return;
    const auto owner = *connection.session;
    auto &identity = sessions_[owner];
    if (connection.replay_complete_queued) {
      connection.replay_complete_queued = false;
      connection.recovering = false;
      connection.transport.allow_intake.store(true, std::memory_order_release);
      if (state_->diag.enabled())
        event("replay_completed", with_session(owner).set("sequence", connection.replay_frontier));
      return;
    }
    if (connection.replay_cursor == connection.replay_frontier) {
      Message response{};
      response.type = Template::ReplayComplete;
      response.sequence = connection.replay_frontier;
      defer_session_reply(connection, response);
      connection.replay_complete_queued = true;
      return;
    }

    const Reply *ordinary = connection.replay_ordinary < identity.replay.size()
                                 ? &identity.replay.at(connection.replay_ordinary) : nullptr;
    const NoticeSlot *notice = connection.replay_notice != no_notice
                                   ? &notices_[connection.replay_notice] : nullptr;
    const auto ordinary_sequence = ordinary ? ordinary->sequence : connection.replay_frontier + 1;
    const auto notice_sequence = notice ? notice->record.sequence : connection.replay_frontier + 1;
    const auto first = std::min(ordinary_sequence, notice_sequence);

    const auto expected = connection.replay_cursor + 1;
    const auto available = identity.replay_through.value_or(connection.replay_frontier);
    if (expected > available)
      return;
    if (first > expected) {
      Message gap{};
      gap.type = Template::ReplayGap;
      gap.first_sequence = expected;
      gap.last_sequence = std::min(available, first - 1);
      defer_session_reply(connection, gap, gap.last_sequence);
      connection.replay_cursor = gap.last_sequence;
    } else if (ordinary && first == ordinary_sequence) {
      PrivateOutput output(*this, state_->transport.tcp_id, 1);
      output.append(connection.index, *ordinary);
      charge(connection);
      output.flush();
      connection.replay_cursor = first;
      ++connection.replay_ordinary;
    } else if (notice && notice->state == NoticeSlot::State::copied) {
      auto retained = state_->workers->retained_notice(notice->record.slot);
      if (!retained)
        throw std::logic_error("BlueZone notice missing");
      defer_session_reply(connection, notice_message(*retained), first);
      connection.replay_cursor = first;
      connection.replay_notice = notice->next;
    }
  }

  /// @brief Looks up a Logon† identity and records the client's requested replay† cursor.
  void logon(Connection &connection, const Message &request) {
    auto index = session_indices_.find({request.logical_access_id, request.partition_id});
    if (index == session_indices_.end()) {
      defer_session_reply(connection,
                          Message{.type = Template::LogonReject, .logon_reject_code = optiq::unknown_access_reject}, 0, true);
      return;
    }
    connection.requested = index->second;
    connection.replay_cursor = request.last_sequence;
    if (state_->diag.enabled())
      event("replay_requested", with_session(index->second)
                .set("last_processed", request.last_sequence)
                .set("resuming", sessions_[index->second].started));
  }

  /// @brief Handle session† control or execute one decoded request immediately.
  /// @return False if the frame† is unexpected in the connection's protocol state.
  /// @details A bad inbound application sequence† produces a correlated Reject†.
  /// It does not advance the accepted inbound watermark†.
  bool handle(std::size_t slot, const Message &message, Sample decode_started,
              std::uint64_t book_in_time) {
    auto &connection = connections_[slot];
    if (!connection.session) {
      if (message.type != Template::Logon)
        return false;
      logon(connection, message);
      if (connection.requested)
        recovering_.push_back(slot);
      return true;
    }

    const auto index = *connection.session;
    auto &identity = sessions_[index];
    if (message.type == Template::Confirm) {
      confirm(index, message.sequence, true);
      return true;
    }
    if (message.type != Template::NewOrder && message.type != Template::CancelRequest &&
        message.type != Template::CancelReplace)
      return false;
    const bool bad_sequence = message.sequence != identity.received + 1 ||
                              message.sequence > optiq::max_application_sequence;
    if (!bad_sequence)
      identity.received = message.sequence;
    execute(Command{.request = message, .session = index, .book_in_time = book_in_time,
                    .decode_started = decode_started, .bad_sequence = bad_sequence});
    return true;
  }

  /// @brief Decode strictly within the borrowed Event† lifetime. Keep protocol
  /// exceptions local to decoding. A failure in matching or delivery is fatal.
  void service_input(const order_transport::InputEvent &input) {
    auto &transport = connections_[input.slot].transport;
    if (input.bytes.empty()) {
      disconnect(input.slot);
      Event::Pipe(*this, state_->transport.tcp_id).push<order_transport::Retired>(input.slot);
      return;
    }
    auto bytes = input.bytes;
    while (!bytes.empty() && !transport.close_requested.load(std::memory_order_relaxed)) {
      if (state_->failed.load(std::memory_order_acquire))
        return;
      const auto book_in_time = state_->transport.epoch_ns.load(std::memory_order_acquire);
      const auto decode_started = state_->diag.enabled() ? sample() : Sample{};
      Message message;
      try {
        const auto length = optiq::frame_length(bytes);
        if (length > bytes.size())
          throw std::logic_error("incomplete frame in input Event");
        message = optiq::decode(bytes.first(length));
        bytes = bytes.subspan(length);
      } catch (const std::invalid_argument &) {
        close_connection(input.slot);
        break;
      }
      if (!handle(input.slot, message, decode_started, book_in_time)) {
        close_connection(input.slot);
        break;
      }
    }
    transport.consumed.store(input.through, std::memory_order_release);
  }

  /// @return Free private output slots or an unlimited sentinel when there is no attached socket.
  std::size_t connection_capacity(std::size_t session) const {
    const auto slot = sessions_[session].active;
    return slot == no_connection ? SIZE_MAX : limits_.reply_slots - connections_[slot].pending();
  }

  /// @brief Assigns the next private sequence† while preserving reserved terminal values.
  std::uint32_t private_sequence(Session &identity) {
    if (identity.outbound >= optiq::max_application_sequence)
      throw std::overflow_error("private application sequence exhausted");
    return ++identity.outbound;
  }

  /// @brief Encode once in history and stage a copy in reserved Event† storage.
  /// @details The outbound copy survives later eviction of the replay† entry.
  void send_private(PrivateOutput &output, std::size_t index, Message message) {
    auto &identity = sessions_[index];
    auto *connection = identity.active == no_connection ? nullptr : &connections_[identity.active];
    if (connection && connection->recovering)
      throw std::logic_error("live private reply attempted during replay");
    message.sequence = private_sequence(identity);
    const auto &stored = identity.replay.push_overwriting([&message](Reply &reply) {
      optiq::encode_into(message, reply.frame);
      reply.sequence = message.sequence;
      reply.end_connection = false;
    });
    if (connection) {
      output.append(connection->index, stored);
      charge(*connection);
    }
    if (state_->diag.enabled()) {
      event("private_reply_ready", with_session(index)
                .set("client_order_id", message.client_order_id)
                .set("order_id", message.order_id)
                .set("sequence", message.sequence)
                .set("template_id", static_cast<unsigned>(message.type)));
    }
  }

  /// @brief Builds the request's correlated Ack†, Kill† or Reject† before sequence assignment.
  Message response_for(const Message &request, const BookOrder &result,
                       std::string_view rejection, bool traded,
                       std::uint64_t book_in_time) {
    Message response{};
    response.client_order_id = request.client_order_id;
    response.original_client_order_id = request.original_client_order_id;
    response.firm = request.firm;
    response.instrument = request.instrument;
    response.side = request.side;
    response.time = optiq::null_order_id;
    response.book_in_time = book_in_time;
    if (!rejection.empty()) {
      response.type = Template::Reject;
      response.order_id = request.order_id;
      response.rejected_message_id = static_cast<std::uint16_t>(request.type);
      response.error_code = error_code(rejection);
      return response;
    }
    response.order_id = result.order_id;
    if (request.type == Template::CancelRequest) {
      response.type = Template::Kill;
      response.kill_reason = optiq::client_cancel;
    } else {
      response.type = Template::Ack;
      response.ack_type = request.type == Template::NewOrder ? optiq::new_order_ack : optiq::replace_ack;
      response.ack_qualifiers = optiq::ack_with_client_id | optiq::ack_reports_entry_execution |
                                (traded ? optiq::ack_executed_on_entry : 0);
      response.price = result.price;
      response.quantity = request.quantity;
      response.priority = result.priority;
    }
    return response;
  }

  /// @brief Maps internal rejection reasons to the public exchange error codes.
  static std::uint16_t error_code(std::string_view reason) {
    if (reason == "unauthorised_firm")
      return optiq::reject_code::unauthorised_firm;
    if (reason == "unknown_instrument")
      return optiq::reject_code::unknown_instrument;
    if (reason == "unknown_order" || reason == "wrong_owner")
      return optiq::reject_code::inaccessible_order;
    if (reason == "invalid_amendment" || reason == "incompatible_order")
      return optiq::reject_code::invalid_amendment;
    if (reason.ends_with("_capacity"))
      return optiq::reject_code::capacity;
    if (reason == "invalid_client_sequence")
      return optiq::reject_code::invalid_sequence;
    return optiq::reject_code::invalid_request;
  }

  /// @brief Routes a per-party Fill† using the shared execution ID† and sampled trade time†.
  void send_fill(PrivateOutput &output, const MatchFillParty &party, const MatchFill &fill, Side side,
                 std::uint64_t trade_time) {
    Message response{};
    response.type = Template::Fill;
    response.firm = firm_names_[party.firm];
    response.order_id = party.order_id;
    response.instrument = fill.instrument;
    response.side = side;
    response.price = fill.price;
    response.quantity = fill.quantity;
    response.leaves = party.remaining;
    response.execution_id = next_execution_id_;
    response.time = trade_time;
    send_private(output, party.session, response);
  }

  /// @brief Converts the disconnecting order's live reservation† into a sequenced† Kill† record.
  void reserve_notice(const ChangedOrder &order, std::uint64_t book_in_time) {
    const auto slot = free_notices_.back();
    free_notices_.pop_back();
    auto &identity = sessions_[order.session];
    auto &notice = notices_[slot];
    notice.owner = order.session;
    notice.record = {slot, private_sequence(identity), order.order_id, order.instrument,
                     identity.key.access, identity.key.partition, firm_names_[order.firm], book_in_time};
    notice.next = no_notice;
    notice.state = NoticeSlot::State::ready;
    if (identity.last_notice == no_notice)
      identity.first_notice = slot;
    else
      notices_[identity.last_notice].next = slot;
    identity.last_notice = slot;
    ready_notices_.push(slot);
  }

  /// @brief Reclaims completed handoffs and offers at most one bounded batch of ready notices.
  /// @details An unavailable handoff slot leaves the records queued for another callback.
  void advance_notices() {
    for (auto batch : state_->workers->collect_notice_batches()) {
      auto flight = std::ranges::find(notice_batches_, batch, &NoticeBatch::id);
      if (flight == notice_batches_.end())
        throw std::logic_error("notice batch completion without a matching offer");
      for (auto slot : flight->slots) {
        auto &notice = notices_[slot];
        notice.state = NoticeSlot::State::copied;
        reap_notices(sessions_[notice.owner]);
      }
      flight->slots.clear();
      flight->id = 0;
      --outstanding_;
      if (state_->diag.enabled())
        event("notice_batch_released", Json::object().set("batch_id", batch));
    }
    if (ready_notices_.empty() || outstanding_ >= notice_batches_.size())
      return;
    const auto size = std::min(ready_notices_.size(), limits_.notice_batch);
    batch_.clear();
    for (std::size_t index = 0; index < size; ++index)
      batch_.push_back(notices_[ready_notices_.at(index)].record);
    if (next_batch_ == UINT64_MAX)
      throw std::overflow_error("notice batch sequence exhausted");
    auto flight = std::ranges::find(notice_batches_, std::uint64_t{0}, &NoticeBatch::id);
    if (!state_->workers->offer_notices(*this, next_batch_, batch_))
      return;
    flight->id = next_batch_++;
    ++outstanding_;
    for (std::size_t index = 0; index < size; ++index) {
      const auto slot = ready_notices_.front();
      ready_notices_.pop();
      notices_[slot].state = NoticeSlot::State::offered;
      flight->slots.push_back(slot);
    }
    update_peaks();
  }

  /// @brief Leave one bounded diagnostic even in a build without telemetry.
  /// The supervisor owns stderr. No formatting or logging occurs on success.
  [[noreturn]] void capacity_failure(const Command &command, const char *stage,
                                    std::size_t session, std::size_t required,
                                    std::size_t available) const {
    std::array<char, 512> message;
    const auto key = sessions_[session].key;
    std::snprintf(message.data(), message.size(),
        "capacity exceeded stage=%s command=%llu instrument=%u access=%u partition=%u "
        "required=%zu available=%zu",
        stage, static_cast<unsigned long long>(command.sequence), command.request.instrument,
        key.access, static_cast<unsigned>(key.partition), required, available);
    throw std::runtime_error(message.data());
  }

  /// @brief Checks sequence, firm† authorization and the supported lit-limit request subset.
  /// @param[out] firm Receives the authorised firm† ID for an ordinary request. Disconnect has no firm†.
  std::string_view validate_request(const Command &command, FirmID &firm) const {
    if (command.disconnect)
      return {};
    const auto &request = command.request;
    if (command.bad_sequence)
      return "invalid_client_sequence";
    const auto &allowed = sessions_[command.session].firms;
    const auto found = std::ranges::find(allowed, request.firm, &AuthorizedFirm::name);
    if (found == allowed.end())
      return "unauthorised_firm";
    if (request.client_order_id == optiq::null_client_order_id || request.emm != optiq::continuous_trading ||
        request.has_optional_groups || request.execution_instruction != optiq::no_execution_instructions ||
        request.dark_execution_instruction != optiq::no_execution_instructions ||
        request.time_in_force != optiq::day_order || request.order_category != optiq::lit_order ||
        (request.type == Template::NewOrder && request.order_type != optiq::limit_order))
      return "unsupported_order";
    firm = found->id;
    return {};
  }

  /// @brief Preflight every destination, stage both Event† chains, then
  /// mutate once. The same actor† owns the book† throughout this operation.
  /// Business rejections consume one reply and never change the book†.
  void apply(const Command &command) {
    const auto &request = command.request;
    FirmID firm{};
    auto rejection = validate_request(command, firm);
    const bool diagnostic = state_->diag.enabled();
    std::chrono::nanoseconds matcher_time{};
    if (rejection.empty()) {
      CommandKind kind = CommandKind::New;
      if (command.disconnect)
        kind = CommandKind::Disconnect;
      else if (request.type == Template::CancelRequest)
        kind = CommandKind::Cancel;
      else if (request.type == Template::CancelReplace)
        kind = CommandKind::Replace;
      const auto start = diagnostic ? Clock::now() : Clock::time_point{};
      matcher_.prepare({.kind = kind, .session = command.session, .firm = firm,
                        .instrument = request.instrument, .side = request.side,
                        .order_type = request.order_type, .price = request.price,
                        .quantity = request.quantity, .order_id = request.order_id}, plan_);
      if (diagnostic)
        matcher_time = Clock::now() - start;
      rejection = plan_.rejection;
    } else {
      plan_.changes.clear();
      plan_.fills.clear();
    }

    if (rejection.empty() && plan_.needs_reservation &&
        live_reservations_ - plan_.reservations_released + notice_occupied() >= limits_.notices)
      rejection = "notice_capacity";

    // A session† can receive the Ack† as well as both sides of a fill†.
    // Visit each affected destination once, independent of idle sessions†.
    destinations_.clear();
    const auto require_reply = [this](std::size_t session) {
      if (reply_demand_[session]++ == 0)
        destinations_.push_back(session);
    };
    if (!command.disconnect)
      require_reply(command.session);
    if (rejection.empty()) {
      for (const auto &fill : plan_.fills) {
        require_reply(fill.maker.session);
        require_reply(fill.taker.session);
      }
    }
    std::size_t private_count = 0;
    for (const auto i : destinations_) {
      const auto demand = std::exchange(reply_demand_[i], 0);
      const auto available = connection_capacity(i);
      if (demand > available)
        capacity_failure(command, "reply", i, demand, available);
      // Every reply consumes a private sequence† number. Only a live destination also needs
      // an Event† row, because send_private() writes history even for a disconnected session†.
      if (sessions_[i].active != no_connection)
        private_count += demand;
      if (demand > optiq::max_application_sequence - sessions_[i].outbound)
        throw std::overflow_error("private application sequence exhausted before applying command");
    }
    if (rejection.empty() && command.disconnect &&
        plan_.changes.size() > optiq::max_application_sequence - sessions_[command.session].outbound) {
      throw std::overflow_error("disconnect notice sequence exhausted before removing orders");
    }
    if (rejection.empty() && plan_.fills.size() >= UINT32_MAX - next_execution_id_) {
      throw std::overflow_error("execution sequence exhausted before applying command");
    }

    auto book_in_time = optiq::null_order_id;
    std::size_t market_room = 0;
    if (rejection.empty()) {
      market_room = state_->workers->market_available();
      const auto available = std::min(market_room,
                                      publication_cap_.value_or(limits_.publication));
      if (available < plan_.changes.size())
        capacity_failure(command, "publication", command.session, plan_.changes.size(), available);
    }

    // No other command can consume the checked credits† until we return.
    // Batch allocation happens before commit, including every private Fill†.
    PrivateOutput output(*this, state_->transport.tcp_id, private_count);
    order_transport::StagedPipe market(*this, market_destination_);
    if (rejection.empty()) {
      if (!plan_.changes.empty())
        state_->workers->stage_market(market, plan_.changes, command.sequence);
      if (diagnostic && fail_staging_)
        throw std::runtime_error("injected Event staging failure command=" + std::to_string(command.sequence));
      book_in_time = command.disconnect
                         ? state_->transport.epoch_ns.load(std::memory_order_acquire)
                         : command.book_in_time;
      const auto start = diagnostic ? Clock::now() : Clock::time_point{};
      matcher_.commit(plan_);
      state_->last_committed = command.sequence;
      if (diagnostic)
        matcher_time += Clock::now() - start;
      live_reservations_ -= plan_.reservations_released;
      live_reservations_ += plan_.needs_reservation ? 1 : 0;
      if (command.disconnect) {
        for (const auto &change : plan_.changes)
          reserve_notice(change.order, book_in_time);
      }
    }
    const auto applied = diagnostic ? sample() : Sample{};
    const auto trade_time = rejection.empty() && !plan_.fills.empty()
                                ? state_->transport.epoch_ns.load(std::memory_order_acquire) : 0;

    if (!command.disconnect)
      send_private(output, command.session,
                   response_for(request, plan_.result, rejection, !plan_.fills.empty(), book_in_time));
    const auto encoded = diagnostic ? sample() : Sample{};
    if (rejection.empty()) {
      for (const auto &fill : plan_.fills) {
        send_fill(output, fill.maker, fill, fill.maker_side, trade_time);
        send_fill(output, fill.taker, fill, fill.taker_side, trade_time);
        if (++next_execution_id_ == UINT32_MAX)
          throw std::overflow_error("execution sequence exhausted");
      }
    }
    output.flush();
    if (rejection.empty() && !plan_.changes.empty()) {
      state_->workers->publish(market, plan_.changes.size());
      state_->last_published = command.sequence;
      state_->backpressure.record([&](auto &log) {
        log.observe_publication(limits_.publication - market_room + plan_.changes.size());
      });
    }
    update_peaks();
    state_->workers->record_command();
    if (diagnostic)
      report_completion(command, applied, encoded, rejection, matcher_time.count());
  }

  /// @brief Projects a live order† into the Level 3† fields used by the control snapshot.
  static Json order_row(const BookOrder &row) {
    return Json::object().set("instrument", row.instrument).set("order_id", row.order_id)
        .set("side", static_cast<unsigned>(row.side)).set("price", row.price)
        .set("remaining", row.remaining).set("priority", row.priority);
  }

  /// @brief Reports completed fills†, change count, timing, rejection and execution stages for acceptance tests.
  void report_completion(const Command &command, const Sample &applied, const Sample &encoded,
                         std::string_view rejection, std::int64_t matcher_ns) {
    auto fills = Json::array();
    if (rejection.empty()) {
      for (const auto &fill : plan_.fills) {
        fills.push(Json::object().set("maker_order_id", fill.maker.order_id)
                       .set("taker_order_id", fill.taker.order_id).set("price", fill.price)
                       .set("quantity", fill.quantity));
      }
    }
    auto row = with_command(command);
    row.set("fills", std::move(fills))
        .set("market_update_count", rejection.empty() ? plan_.changes.size() : 0)
        .set("matcher_ns", matcher_ns);
    if (!rejection.empty())
      row.set("rejection_reason", rejection);
    if (!command.disconnect) {
      row.set("stages", Json::object().set("decode_started", command.decode_started.json())
                .set("frame_complete", command.decode_started.json())
                .set("book_applied", applied.json()).set("ack_encoded", encoded.json()));
    }
    event("command_complete", std::move(row));
  }

  /// @brief Captures the live book†, completed sequence numbers and current and peak notice usage.
  Json snapshot() const {
    auto orders = Json::array();
    for (const auto &order : matcher_.snapshot())
      orders.push(order_row(order));
    std::vector<std::uint64_t> active;
    for (const auto &flight : notice_batches_) {
      if (flight.id)
        active.push_back(flight.id);
    }
    std::ranges::sort(active);
    auto handoff = Json::array();
    for (auto batch : active)
      handoff.push(batch);
    return Json::object().set("orders", std::move(orders))
        .set("last_committed", state_->last_committed).set("last_published", state_->last_published)
        .set("notice_slots_occupied", live_reservations_ + notice_occupied())
        .set("notice_slots_peak", notice_peak_).set("notice_handoff_outstanding", outstanding_)
        .set("notice_handoff_peak", handoff_peak_).set("notice_ready_waiting", ready_notices_.size())
        .set("notice_batches_in_flight", std::move(handoff));
  }

  /// @brief Controls a diagnostic hold point globally or by configured identity.
  void gate(const Json &request) {
    auto tag = request.get("name").string();
    auto value = request.get("value");
    if (tag == "publication_credits") {
      publication_cap_ = value.is_null() ? std::nullopt : std::optional<std::size_t>(value.number());
    } else if (tag == "market_frame_prefix_bytes") {
      state_->workers->set_market_frame_prefix(value.is_null() ? SIZE_MAX : value.number());
    } else if (tag == "misroute_market_event") {
      // The TCP actor† has no MarketEvent handler. Simplx† returns the genuine
      // committed batch to this gateway† through its normal cross-core path.
      market_destination_ = value.boolean() ? state_->transport.tcp_id : state_->workers->publisher_id();
    } else if (tag == "fail_staging") {
      fail_staging_ = value.boolean();
    } else if (tag == "notice_copy") {
      state_->workers->set_notice_copy(value.boolean());
    } else {
      const auto access = request.get("logical_access_id").number();
      const auto partition = request.get("partition_id").number();
      if (access > UINT32_MAX || partition > UINT16_MAX)
        throw std::invalid_argument("invalid gate session");
      const auto identity = session_indices_.find({static_cast<std::uint32_t>(access),
                                                    static_cast<std::uint16_t>(partition)});
      if (identity == session_indices_.end())
        throw std::invalid_argument("unknown gate session");
      auto &send_gate = state_->transport.send_gates[identity->second];
      if (tag == "private_send")
        send_gate.allow.store(value.boolean(), std::memory_order_release);
      else if (tag == "private_send_bytes")
        send_gate.remaining.store(value.is_null() ? SIZE_MAX : value.number(),
                                  std::memory_order_release);
      else if (tag == "replay_send_through") {
        if (!value.is_null() && value.number() >= UINT32_MAX)
          throw std::invalid_argument("invalid replay gate");
        sessions_[identity->second].replay_through = value.is_null() ? std::nullopt :
            std::optional<std::uint32_t>(static_cast<std::uint32_t>(value.number()));
      } else
        throw std::invalid_argument("unknown gate");
    }
  }

  /// @brief Stages a successful newline-delimited control reply with an encoded JSON result.
  static void ok(Control &control, std::string result) {
    control.output = "{\"ok\":true,\"result\":" + result + "}\n";
  }

  /// @brief Advances nonblocking control I/O or checks a pending event wait.
  /// @return True while this client needs further servicing.
  bool serve_control(Control &control) {
    auto now = Clock::now();
    if (!control.output.empty()) {
      const auto data = std::string_view(control.output).substr(control.written);
      const auto size = ::send(control.fd.get(), data.data(), data.size(), MSG_NOSIGNAL);
      if (size <= 0)
        return size < 0 && app_io::retryable() && now <= control.deadline;
      control.written += static_cast<std::size_t>(size);
      return control.written < control.output.size();
    }

    if (!control.waiting) {
      std::array<char, 1024> chunk{};
      auto size = ::recv(control.fd.get(), chunk.data(), chunk.size(), 0);
      if (size <= 0)
        return size < 0 && app_io::retryable() && now < control.deadline;
      control.input.append(chunk.data(), static_cast<std::size_t>(size));
      if (control.input.size() > 8192)
        return false;
      auto end = control.input.find('\n');
      if (end == std::string::npos)
        return true;
      try {
        auto request = Json::parse(std::string_view(control.input).substr(0, end));
        auto operation = request.get("operation").string();
        if (operation == "wait") {
          auto timeout = bounded(request.get("timeout_ms"), 3000, "control wait interval");
          (void)request.get("event").string();
          (void)Json::object().includes(request.get("match"));
          control.deadline = now + std::chrono::milliseconds(timeout);
          control.waiting = std::move(request);
        } else if (operation == "snapshot")
          ok(control, snapshot().dump());
        else if (operation == "placement")
          ok(control, placement(*state_, true).dump());
        else if (operation == "statistics") {
          const auto stats = state_->workers->statistics();
          ok(control, Json::object().set("commands_completed", stats.commands_completed)
                          .set("market_updates_sent", stats.market_updates_sent)
                          .set("notices_copied", stats.notices_copied)
                          .set("publisher_callbacks", stats.publisher_callbacks).dump());
        }
        else if (operation == "gate") {
          gate(request);
          ok(control, "null");
        } else
          throw std::invalid_argument("unknown control operation");
      } catch (const std::exception &error) {
        control.output = Json::object().set("ok", false).set("error", error.what()).dump() + "\n";
      }
    }
    if (control.waiting) {
      const auto &request = *control.waiting;
      auto found = state_->diag.find(request.get("event").string(), request.get("match"));
      if (found)
        ok(control, std::move(*found));
      else if (now >= control.deadline)
        control.output = "{\"ok\":false,\"error\":\"event deadline expired\"}\n";
    }
    return true;
  }

  /// @brief Accepts a bounded number of control clients and discards completed ones.
  void manage_controls() {
    if (!control_.socket())
      return;
    if (auto fd = app_io::accept(control_.socket(), false); fd && controls_.size() < 16)
      controls_.emplace_back(std::move(fd));
    std::erase_if(controls_, [&](auto &control) { return !serve_control(control); });
  }

  /// @brief Ordinary requests execute in the Event† handler. Only logon† and
  /// recovery need callbacks while a prior socket or partial write completes.
  void service_recovery() {
    std::erase_if(recovering_, [&](std::size_t slot) {
      auto &connection = connections_[slot];
      attach(connection, slot);
      stage_replay(connection);
      return !connection.requested && !connection.recovering;
    });
  }

public:
  /// @brief Initializes the actor's† book†, indexes, bounded buffers and callback.
  explicit Gateway(const GatewayInit &init)
      : limits_(init.config.limits), state_(init.state), market_destination_(state_->workers->publisher_id()),
        firm_names_(init.config.firm_names), control_(init.options.control_path),
        matcher_(init.config.instruments, init.config.sessions.size(), limits_.book,
                 Actor::Allocator<std::byte>(getAllocator())),
        plan_(matcher_.make_plan()),
        reply_demand_(init.config.sessions.size()), notices_(limits_.notices),
        ready_notices_(limits_.notices), notice_batches_(limits_.notice_handoff) {
    destinations_.reserve(init.config.sessions.size());
    sessions_.reserve(init.config.sessions.size());
    for (const auto &rule : init.config.sessions) {
      session_indices_.emplace(rule.key, static_cast<SessionIndex>(sessions_.size()));
      sessions_.emplace_back(rule, limits_.ordinary_replay);
    }
    connections_.reserve(state_->transport.slots.size());
    recovering_.reserve(state_->transport.slots.size());
    for (auto &slot : state_->transport.slots)
      connections_.emplace_back(slot, connections_.size());
    free_notices_.reserve(notices_.size());
    for (std::size_t i = notices_.size(); i != 0; --i)
      free_notices_.push_back(i - 1);
    batch_.reserve(limits_.notice_batch);
    for (auto &flight : notice_batches_)
      flight.slots.reserve(limits_.notice_batch);
    controls_.reserve(16);
    state_->transport.gateway_id = getActorId();
    registerEventHandler<order_transport::InputEvent>(*this);
    registerUndeliveredEventHandler<order_transport::ReplyEvent>(*this);
    registerUndeliveredEventHandler<order_transport::SessionEvent>(*this);
    registerUndeliveredEventHandler<order_transport::Retired>(*this);
    registerUndeliveredEventHandler<MarketEvent>(*this);
    registerUndeliveredEventHandler<NoticeEvent>(*this);
    registerCallback(*this);
  }

  /// @brief Report the original command even if later commands committed before the return.
  void onUndeliveredEvent(const MarketEvent &event) {
    const auto &batch = event.payload;
    throw std::runtime_error(std::format(
        "undelivered critical Event type=MarketEvent sender=gateway_matcher command={} first_market_sequence={} count={}",
        batch.command_sequence, batch.first + 1, batch.updates.size()));
  }

  /// @brief Private replies† can span sessions†. Only the envelope count is needed on return.
  void onUndeliveredEvent(const order_transport::ReplyEvent &event) {
    throw std::runtime_error(std::format(
        "undelivered critical Event type=ReplyEvent sender=gateway_matcher count={}", event.records.size()));
  }

  /// @brief Identify the socket whose logon† or recovery message could not reach transport.
  void onUndeliveredEvent(const order_transport::SessionEvent &event) {
    throw std::runtime_error(std::format(
        "undelivered critical Event type=SessionEvent sender=gateway_matcher slot={} sequence={}",
        event.slot, event.sequence));
  }

  /// @brief Losing the retirement marker prevents safe reuse of this socket slot†.
  void onUndeliveredEvent(const order_transport::Retired &event) {
    throw std::runtime_error(std::format(
        "undelivered critical Event type=Retired sender=gateway_matcher slot={}", event.slot));
  }

  /// @brief BlueZone† could not take ownership of the offered disconnect notices†.
  void onUndeliveredEvent(const NoticeEvent &event) {
    throw std::runtime_error(std::format(
        "undelivered critical Event type=NoticeEvent sender=gateway_matcher lane={}", event.lane));
  }

  /// @brief A fatal exception must fence later Events† even in this same batch.
  void onEvent(const order_transport::InputEvent &input) noexcept {
    if (state_->failed.load(std::memory_order_acquire))
      return;
    try {
      service_input(input);
    } catch (const std::exception &error) {
      state_->fail(error.what());
    } catch (...) {
      state_->fail("unknown matcher input failure");
    }
  }

  /// @brief Perform session† maintenance between batches, including when idle.
  void onCallback() noexcept {
    try {
      if (state_->failed.load())
        return;
      if (state_->matcher_tid.load() < 0) {
        state_->matcher_cpu.store(::sched_getcpu());
        state_->matcher_tid.store(::gettid());
        registerCallback(*this);
        return;
      }
      if (state_->workers->market_failed()) {
        state_->fail("market subscriber lost or blocked; restart with an empty book");
        return;
      }
      manage_controls();
      advance_notices();
      service_recovery();
      registerCallback(*this);
    } catch (const std::exception &error) {
      state_->fail(error.what());
    } catch (...) {
      state_->fail("unknown gateway failure");
    }
  }
};

/// @brief Adapts asynchronous Simplx† failures to the application's fatal error state.
class AppExceptionHandler final : public tredzone::AsyncExceptionHandler {
  AppState &state_;
public:
  /// @brief Retains the application state for the engine's lifetime.
  explicit AppExceptionHandler(AppState &state) : state_(state) {}
  /// @brief Simplx† forwards exceptions from both delivery and sender-side return handlers here.
  /// The supervisor logs the first fatal diagnostic after the engine joins.
  void onEventException(Actor *, const std::type_info &, const char *, const Actor::Event &,
                        const char *reason) noexcept override {
    state_.fail(reason ? reason : "Simplx event exception");
  }
  /// @brief Reports a failure encountered while handling an unreachable event.
  void onUnreachableException(Actor &, const std::type_info &,
                             const Actor::ActorId::RouteIdComparable &,
                             const char *reason) noexcept override {
    state_.fail(reason ? reason : "Simplx unreachable exception");
  }
};

/// @brief Checks effective FIFO scheduling† and singleton affinity† for a Linux worker.
bool real_time(int id, unsigned expected_cpu) {
  cpu_set_t affinity;
  CPU_ZERO(&affinity);
  return ::sched_getscheduler(id) == SCHED_FIFO &&
         ::sched_getaffinity(id, sizeof(affinity), &affinity) == 0 &&
         CPU_COUNT(&affinity) == 1 && CPU_ISSET(expected_cpu, &affinity);
}

} // namespace

int run_app(const AppOptions &options, const volatile std::sig_atomic_t &stopping) {
  if (options.redzone && !options.control_path.empty())
    throw std::invalid_argument("--acceptance-control is incompatible with --redzone; use --placement-file");
  const auto config = load_config(options.config);
  if constexpr (!build::backpressure_telemetry) {
    if (!config.backpressure_log.empty())
      throw std::invalid_argument("backpressure_log requires a build with COMPUTE_TRADE_BACKPRESSURE_TELEMETRY=ON");
  }
  const auto cores = choose_cores(options);
  if (options.redzone) {
    cpu_set_t housekeeping;
    CPU_ZERO(&housekeeping);
    CPU_SET(cores.blue, &housekeeping);
    if (::sched_setaffinity(0, sizeof(housekeeping), &housekeeping) != 0)
      throw std::runtime_error("RedZone run invalid: cannot pin supervisor thread to housekeeping");
  }
  auto state = std::make_shared<AppState>(config, !options.control_path.empty());
  WorkersConfig worker_options{
      options.bind_address, options.market_port, config.limits.publication,
      config.limits.notice_handoff, config.limits.notice_batch, config.limits.notices, {}};
  if (state->diag.enabled()) {
    worker_options.diagnostic = [state_ptr = state.get()](std::string_view event, std::string fields) {
      state_ptr->diag.record(event, Json::parse(fields));
    };
  }
  state->workers = std::make_shared<Workers>(std::move(worker_options));
  AppExceptionHandler errors(*state);
  Engine::CoreSet cpus;
  const auto matcher_cpu = static_cast<Actor::CoreId>(cores.matcher);
  const auto publisher_cpu = static_cast<Actor::CoreId>(cores.publisher);
  const auto blue_cpu = static_cast<Actor::CoreId>(cores.blue);
  cpus.set(matcher_cpu);
  cpus.set(publisher_cpu);
  cpus.set(blue_cpu);
  Engine::StartSequence start(cpus);
  start.setExceptionHandler(errors);
  if (options.redzone) {
    tredzone::ThreadRealTimeParam scheduling{};
    scheduling.sched_priority = 10;
    start.setRedZoneParam(scheduling);
    start.setRedZoneCore(matcher_cpu);
    start.setRedZoneCore(publisher_cpu);
  }
  state->workers->add_actors(start, publisher_cpu, blue_cpu);
  order_transport::add_actor(start, blue_cpu, options, state->transport, state->diag,
                             [state_ptr = state.get()](std::string_view error) {
                               state_ptr->fail(error);
                             });
  start.addActor<Gateway>(matcher_cpu, GatewayInit{options, config, state});
  // Simplx† temporarily pins the engine constructor to each worker CPU for
  // allocation and actor† initialization. Keep that work off the supervisor.
  int startup_tid{};
  auto engine = std::async(std::launch::async, [&] {
    startup_tid = ::gettid();
    return std::make_unique<Engine>(start);
  }).get();
  const auto until = Clock::now() + 3s;
  for (;;) {
    if (state->failed.load()) {
      // An Event† can return before READY. Join before sampling matcher†-owned watermarks†.
      engine.reset();
      throw std::runtime_error(std::string(state->error.data()) +
        " last_committed=" + std::to_string(state->last_committed) +
        " last_published=" + std::to_string(state->last_published) +
        " market_sent=" + std::to_string(state->workers->statistics().market_updates_sent));
    }
    if (state->matcher_tid.load() > 0 && state->transport.tid.load() > 0 &&
        std::ranges::all_of(state->workers->placement(), [](const auto &w) { return w.thread_id > 0; }))
      break;
    if (Clock::now() > until)
      throw std::runtime_error("Simplx workers failed to become ready");
    std::this_thread::sleep_for(1ms);
  }

  if (options.redzone) {
    const auto publisher = state->workers->placement().front();
    if (!real_time(state->matcher_tid.load(), cores.matcher) ||
        !real_time(publisher.thread_id, cores.publisher))
      throw std::runtime_error("RedZone run invalid: effective scheduling or affinity differs from configuration");
  }
  if (!options.placement_path.empty()) {
    const auto startup_task = std::filesystem::path("/proc/self/task") / std::to_string(startup_tid);
    // Linux can wake the joiner before removing the exiting thread from procfs.
    while (std::filesystem::exists(startup_task)) {
      if (Clock::now() > until)
        throw std::runtime_error("Simplx startup thread is still listed in /proc");
      std::this_thread::sleep_for(1ms);
    }
    std::ofstream file(options.placement_path);
    file << placement(*state, false).set("engine_startup_thread_id", startup_tid).dump() << '\n';
    file.close();
    if (!file)
      throw std::runtime_error("cannot write startup placement file: " + options.placement_path);
  }
  std::cout << "READY port=" << state->transport.port << " market_port=" << state->workers->market_port()
            << " matcher_cpu=" << cores.matcher << " publisher_cpu=" << cores.publisher
            << " blue_cpu=" << cores.blue << " scheduling=" << (options.redzone ? "redzone" : "ordinary")
            << std::endl;
  while (!stopping && !state->failed.load())
    std::this_thread::sleep_for(20ms);
  engine.reset();
  state->check_shutdown_output();
  state->backpressure.record([](auto &log) { log.finish(); });
  if (state->failed.load())
    throw std::runtime_error(std::string(state->error.data()) +
        " last_committed=" + std::to_string(state->last_committed) +
        " last_published=" + std::to_string(state->last_published) +
        " market_sent=" + std::to_string(state->workers->statistics().market_updates_sent));
  return 0;
}

} // namespace compute_trade
