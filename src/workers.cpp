/// @file
/// @brief Simplx† actors† and storage handoffs for market data† and disconnect notices†.

#include "compute_trade/workers.hpp"
#include "compute_trade/matcher.hpp"
#include "market_wire.hpp"
#include "worker_events.hpp"

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <format>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

namespace compute_trade {
namespace {

using tredzone::Actor;
using Clock = std::chrono::steady_clock;

/// @brief Scoped descriptor for the market listener† or subscriber†.
class Socket {
public:
    /// @brief Adopts an optional descriptor.
    explicit Socket(int fd = -1) noexcept : fd_(fd) {}
    /// @brief Closes an owned descriptor.
    ~Socket() { reset(); }
    /// @brief Prevents shared ownership of the same market socket descriptor.
    Socket(const Socket &) = delete;
    /// @brief Prevents assigning another market socket owner.
    Socket &operator=(const Socket &) = delete;

    /// @return The borrowed descriptor.
    int get() const noexcept { return fd_; }
    /// @return Whether this owner holds a descriptor.
    explicit operator bool() const noexcept { return fd_ >= 0; }
    /// @brief Closes the current descriptor and adopts the supplied replacement.
    void reset(int fd = -1) noexcept {
        if (fd_ >= 0)
            ::close(fd_);
        fd_ = fd;
    }

private:
    int fd_;
};

/// @brief Raises a named socket error with the current errno.
[[noreturn]] void socket_error(const char *what) {
    throw std::system_error(errno, std::generic_category(), what);
}

/// @brief Tests errno for temporary unavailability or interruption.
bool would_retry() noexcept {
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

/// @brief Projects a matcher† change onto the Level 3† wire fields.
MarketUpdate market_update(const BookChange &change) {
    const auto &order = change.order;
    MarketUpdate::Action action{};
    switch (change.kind) {
    case BookChangeKind::Add: action = MarketUpdate::Action::add; break;
    case BookChangeKind::Modify: action = MarketUpdate::Action::modify; break;
    case BookChangeKind::Remove: action = MarketUpdate::Action::remove; break;
    }
    return {action, order.instrument, order.order_id, static_cast<std::uint8_t>(order.side),
            order.price, action == MarketUpdate::Action::remove ? 0 : order.remaining, order.priority};
}

/// @brief Release encoded TCP storage to the socket actor†. The bytes remain
/// valid across partial writes until BlueZone† returns whole-frame† credits†.
struct EncodedEvent : Actor::Event {
    std::uint64_t first;
    std::size_t count;
    EncodedEvent(std::uint64_t begin, std::size_t size) : first(begin), count(size) {}
};

/// @brief Handoff ownership state. The matcher† offers and reclaims, BlueZone† marks copied.
enum class BatchPhase { free, offered, copied };

/// @brief Preallocated batch storage retained until the matcher† collects its copy completion.
struct NoticeLane {
    std::vector<NoticeRecord> records;
    std::uint64_t id{};
    std::size_t size{};
    std::atomic<BatchPhase> phase{BatchPhase::free};
};

/// @brief BlueZone† copy of one notice, made visible through its availability flag.
struct RetainedNotice {
    NoticeRecord record{};
    std::atomic<bool> available{false};
};

/// @brief Publishes a worker's observed location at its first callback.
struct WorkerThread {
    std::atomic<int> tid{-1};
    std::atomic<int> cpu{-1};

    /// @brief Captures CPU before publishing the thread ID to readers.
    void identify() noexcept {
        cpu.store(::sched_getcpu(), std::memory_order_relaxed);
        tid.store(::gettid(), std::memory_order_release);
    }
    /// @return The worker location tagged with the caller's role label.
    WorkerLocation location(std::string_view role) const noexcept {
        const auto thread = tid.load(std::memory_order_acquire);
        return {role, cpu.load(std::memory_order_relaxed), thread};
    }
};

} // namespace

/// @brief Stable worker storage. Each actor† owns its cursor and BlueZone† publishes returned credits†.
struct Workers::Impl {
    class Publisher;
    class Blue;
    class MarketTransport;

    /// @brief Preallocates market and notice storage and validates positive capacities.
    explicit Impl(WorkersConfig value)
        : config(std::move(value)),
          encoded_market(config.market_capacity),
          lanes(config.notice_handoff_slots), retained(config.notice_capacity) {
        if (encoded_market.empty() || lanes.empty() || retained.empty() || !config.notice_batch_size)
            throw std::invalid_argument("all worker capacities must be positive");
        for (auto &lane : lanes)
            lane.records.resize(config.notice_batch_size);
        collected.reserve(lanes.size());
    }

    /// @brief Forwards a diagnostic JSON object to the configured sink when enabled.
    void log(std::string_view event, std::string fields) const {
        if (config.diagnostic)
            config.diagnostic(event, std::move(fields));
    }

    WorkersConfig config;
    std::vector<market_wire::UpdateFrame> encoded_market; ///< Final wire storage, released after TCP sends.
    std::vector<NoticeLane> lanes; ///< Reusable batches offered by the matcher† to BlueZone†.
    std::vector<RetainedNotice> retained; ///< Independent copies kept after a lane is released.
    std::vector<std::uint64_t> collected;
    Actor::ActorId publisher_id;
    Actor::ActorId market_transport_id;
    Actor::ActorId blue_id;
    WorkerThread publisher_thread;
    WorkerThread blue_thread;
    std::atomic<std::uint16_t> port{};
    std::atomic<bool> market_ready{false};
    std::atomic<bool> market_broken{false};
    std::atomic<bool> notice_copy{true};
    std::atomic<std::size_t> market_frame_prefix{SIZE_MAX}; ///< Only consulted with acceptance controls.
    std::size_t partial_market_bytes_at_stop{}; ///< Written once by the market socket owner at teardown.
    alignas(cache_line_bytes) std::atomic<std::uint64_t> market_read{}; ///< Slots retired by BlueZone† after complete sends.
    alignas(cache_line_bytes) std::uint64_t market_published{}; ///< Solely matcher†-owned, includes Events† in flight.
    alignas(cache_line_bytes) std::atomic<std::uint64_t> completed{};
    alignas(cache_line_bytes) std::atomic<std::uint64_t> sampled_completed{};
    std::atomic<std::uint64_t> copied_notices{};
    std::atomic<std::uint64_t> publisher_callbacks{};
};

/// @brief Event†-driven publisher† that consumes an immutable payload on the second core.
class Workers::Impl::Publisher : public Actor, public Actor::Callback {
public:
    /// @brief Registers the market Event† handler and schedules the placement† callback.
    explicit Publisher(Impl *state) : state_(*state) {
        state_.publisher_id = getActorId();
        registerEventHandler<MarketEvent>(*this);
        registerUndeliveredEventHandler<EncodedEvent>(*this);
        registerCallback(*this);
    }

    /// @brief The staged frame† range cannot reach TCP. Report its one-based feed position.
    void onUndeliveredEvent(const EncodedEvent &event) {
        throw std::runtime_error(std::format(
            "undelivered critical Event type=EncodedEvent sender=publisher first_market_sequence={} count={}",
            event.first + 1, event.count));
    }

    /// @brief Only placement† needs a callback. All subsequent work is Event†-driven.
    void onCallback() noexcept {
        state_.publisher_thread.identify();
        if (state_.config.diagnostic)
            state_.publisher_callbacks.fetch_add(1, std::memory_order_relaxed);
    }

    /// @brief Check continuity, encode directly into the already reserved
    /// transport space and notify the socket actor† before returning the page.
    void onEvent(const MarketEvent &batch) {
        const auto &event = batch.payload;
        if (event.first != encoded_)
            throw std::logic_error("market Event out of sequence");
        const auto capacity = state_.encoded_market.size();
        auto slot = encoded_ % capacity;
        for (const auto &update : event.updates) {
            market_wire::encode(state_.encoded_market[slot], update,
                                event.command_sequence, ++encoded_);
            if (++slot == capacity)
                slot = 0;
        }
        Event::Pipe(*this, state_.market_transport_id).push<EncodedEvent>(
            event.first, event.updates.size());
        if (state_.config.diagnostic) {
            state_.publisher_callbacks.fetch_add(1, std::memory_order_relaxed);
            const auto self = state_.publisher_thread.location("publisher");
            state_.log("market_event_received",
                       "{\"command_sequence\":" + std::to_string(event.command_sequence) +
                       ",\"updates\":" + std::to_string(event.updates.size()) +
                       ",\"sender_thread_id\":" + std::to_string(event.sender_tid) +
                       ",\"sender_cpu\":" + std::to_string(event.sender_cpu) +
                       ",\"receiver_thread_id\":" + std::to_string(self.thread_id) +
                       ",\"receiver_cpu\":" + std::to_string(self.cpu) + "}");
        }
    }

private:
    Impl &state_;
    std::uint64_t encoded_{};
};

/// @brief BlueZone† actor† for the single-subscriber† market data† TCP stream.
class Workers::Impl::MarketTransport : public Actor, public Actor::Callback {
public:
    /// @brief Opens the nonblocking market listener† and publishes its actual port.
    explicit MarketTransport(Impl *state) : state_(*state) {
        state_.market_transport_id = getActorId();
        registerEventHandler<EncodedEvent>(*this);
        listener_.reset(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        if (!listener_)
            socket_error("market socket");
        const int reuse = 1;
        if (::setsockopt(listener_.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0)
            socket_error("market SO_REUSEADDR");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(state_.config.market_port);
        if (::inet_pton(AF_INET, state_.config.bind_address.c_str(), &address.sin_addr) != 1)
            throw std::invalid_argument("invalid market bind address");
        if (::bind(listener_.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0)
            socket_error("market bind");
        if (::listen(listener_.get(), 4) < 0)
            socket_error("market listen");
        socklen_t length = sizeof(address);
        if (::getsockname(listener_.get(), reinterpret_cast<sockaddr *>(&address), &length) < 0)
            socket_error("market getsockname");
        state_.port.store(ntohs(address.sin_port), std::memory_order_release);

        registerCallback(*this);
    }

    /// @brief Capture the last send offset before closing the feed. Ready has its own handshake.
    ~MarketTransport() noexcept override {
        if (ready_)
            state_.partial_market_bytes_at_stop = sent_;
    }

    /// @brief Only contiguous ranges can be offered on the TCP stream.
    void onEvent(const EncodedEvent &event) {
        if (event.first != visible_)
            throw std::logic_error("encoded market Event out of sequence");
        visible_ += event.count;
    }

    /// @brief Advances the subscriber† handshake or drains market data† in a bounded turn.
    void onCallback() noexcept {
        if (!state_.market_broken.load(std::memory_order_relaxed)) {
            if (!ready_)
                subscribe();
            if (ready_)
                drain_updates();
        }
        registerCallback(*this);
    }

private:
    static constexpr std::size_t max_send_frames = 32;

    /// @brief Discards an unfinished client so another subscriber† can connect.
    void reset_handshake() noexcept {
        client_.reset();
        input_size_ = 0;
        sent_ = 0;
        subscribed_ = false;
    }

    /// @brief Accepts and validates the exact Subscribe frame†, allowing partial I/O.
    /// @details Market credits† become visible only after the complete Ready frame† is sent.
    void subscribe() noexcept {
        if (!client_) {
            client_.reset(::accept4(listener_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
            if (!client_)
                return;
            const int yes = 1;
            if (::setsockopt(client_.get(), IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes)) < 0) {
                reset_handshake();
                return;
            }
            handshake_started_ = Clock::now();
        }
        if (Clock::now() - handshake_started_ > std::chrono::seconds(5)) {
            reset_handshake();
            return;
        }
        if (!subscribed_) {
            const auto got = ::recv(client_.get(), input_.data() + input_size_,
                                    input_.size() - input_size_, 0);
            if (got < 0 && would_retry())
                return;
            if (got <= 0) {
                reset_handshake();
                return;
            }
            input_size_ += static_cast<std::size_t>(got);
            if (input_size_ != input_.size())
                return;
            if (input_ != market_wire::subscribe) {
                reset_handshake();
                return;
            }
            subscribed_ = true;
        }
        if (!send_ready()) {
            if (closed_)
                reset_handshake();
            return;
        }
        ready_ = true;
        state_.market_ready.store(true, std::memory_order_release);
    }

    /// @brief Advances a partial write of the initial Ready frame†.
    /// @return True once all bytes have been sent.
    bool send_ready() noexcept {
        closed_ = false;
        const auto frame = std::span(market_wire::ready).subspan(sent_);
        const auto count = ::send(client_.get(), frame.data(), frame.size(), MSG_NOSIGNAL);
        if (count > 0) {
            sent_ += static_cast<std::size_t>(count);
            if (static_cast<std::size_t>(count) == frame.size()) {
                sent_ = 0;
                return true;
            }
            return false;
        }
        closed_ = count == 0 || !would_retry();
        return false;
    }

    /// @brief Sends up to the batch limit with scatter/gather I/O.
    /// @details The first buffer resumes at the previous partial-write offset. Credits†
    /// return only for whole frames†. A terminal error or sustained stall breaks the feed.
    void drain_updates() noexcept {
        if (read_ == visible_)
            return;
        const auto batch = std::min<std::uint64_t>(visible_ - read_, max_send_frames);
        std::array<iovec, max_send_frames> buffers;
        for (std::size_t i = 0; i < batch; ++i) {
            auto &frame = state_.encoded_market[(read_ + i) % state_.encoded_market.size()].bytes;
            const auto offset = i == 0 ? sent_ : 0;
            buffers[i] = {frame.data() + offset, frame.size() - offset};
        }
        msghdr message{};
        message.msg_iov = buffers.data();
        message.msg_iovlen = batch;
        // A diagnostic run can hold a real short write at a known byte boundary.
        // The production socket always offers the entire scatter/gather batch.
        if (state_.config.diagnostic) {
            const auto prefix = state_.market_frame_prefix.load(std::memory_order_acquire);
            if (prefix < market_wire::UpdateFrame{}.bytes.size()) {
                if (sent_ >= prefix)
                    return;
                buffers[0].iov_len = prefix - sent_;
                message.msg_iovlen = 1;
            }
        }
        const auto count = ::sendmsg(client_.get(), &message, MSG_NOSIGNAL);
        if (count <= 0) {
            const bool closed = count == 0 || !would_retry();
            const auto now = Clock::now();
            if (closed || (blocked_since_ && now - *blocked_since_ > std::chrono::seconds(30))) {
                client_.reset();
                state_.market_broken.store(true, std::memory_order_release);
            } else if (!blocked_since_) {
                blocked_since_ = now;
            }
            return;
        }

        blocked_since_.reset();
        const auto bytes = static_cast<std::size_t>(count) + sent_;
        constexpr auto frame_size = market_wire::UpdateFrame{}.bytes.size();
        const auto completed = bytes / frame_size;
        sent_ = bytes % frame_size;
        if (completed) {
            read_ += completed;
            state_.market_read.store(read_, std::memory_order_release);
            try {
                if (state_.config.diagnostic)
                    state_.log("market_frames_sent", "{\"sequence\":" + std::to_string(read_) +
                               ",\"thread_id\":" + std::to_string(::gettid()) +
                               ",\"cpu\":" + std::to_string(::sched_getcpu()) + "}");
            } catch (...) {
                // Test diagnostics do not affect delivery or credit† return.
            }
        }
    }

    Impl &state_;
    std::uint64_t visible_{}; ///< Exclusive end of released encoded frames†.
    Socket listener_;
    Socket client_;
    std::array<std::byte, market_wire::subscribe.size()> input_{};
    std::size_t input_size_{};
    std::size_t sent_{}; ///< Partial bytes sent from Ready or the current market frame†.
    std::uint64_t read_{}; ///< Number of market updates sent in full.
    Clock::time_point handshake_started_{};
    std::optional<Clock::time_point> blocked_since_;
    bool ready_{};
    bool subscribed_{};
    bool closed_{};
};

/// @brief BlueZone† actor† that copies disconnect notices† and samples matcher† completions.
class Workers::Impl::Blue : public Actor, public Actor::Callback {
public:
    /// @brief Preallocates its Event† queue and registers for notice handoffs.
    explicit Blue(Impl *state) : state_(*state), pending_(state_.lanes.size()) {
        state_.blue_id = getActorId();
        registerEventHandler<NoticeEvent>(*this);
        registerCallback(*this);
    }

    /// @brief Enqueues an offered lane. An outstanding lane corresponds to one pending Event†.
    void onEvent(const NoticeEvent &event) {
        // Every pending Event† owns a distinct lane until its copy completes.
        if (pending_count_ == pending_.size())
            throw std::logic_error("notice Event queue overflow");
        if (event.lane >= state_.lanes.size() ||
            state_.lanes[event.lane].phase.load(std::memory_order_acquire) != BatchPhase::offered)
            throw std::logic_error("received a notice batch without a reservation");
        pending_[(head_ + pending_count_) % pending_.size()] = event.lane;
        ++pending_count_;
    }

    /// @brief Copies up to eight batches per turn when enabled and periodically samples command totals.
    void onCallback() noexcept {
        if (!identified_) {
            state_.blue_thread.identify();
            identified_ = true;
        }
        if (state_.notice_copy.load(std::memory_order_acquire))
            for (unsigned work = 0; work < 8 && pending_count_; ++work)
                copy_batch();
        // Aggregate command counts periodically away from the matching worker.
        if (++ticks_ == 4096) {
            ticks_ = 0;
            state_.sampled_completed.store(state_.completed.load(std::memory_order_relaxed),
                                           std::memory_order_relaxed);
        }
        registerCallback(*this);
    }

private:
    /// @brief Copies records into retained storage before releasing the lane to the matcher†.
    void copy_batch() noexcept {
        auto &lane = state_.lanes[pending_[head_]];
        for (std::size_t item = 0; item < lane.size; ++item) {
            auto &target = state_.retained[lane.records[item].slot];
            target.record = lane.records[item];
            target.available.store(true, std::memory_order_release);
        }
        state_.copied_notices.fetch_add(lane.size, std::memory_order_relaxed);
        head_ = (head_ + 1) % pending_.size();
        --pending_count_;
        try {
            if (state_.config.diagnostic)
                state_.log("notice_batch_copied", "{\"batch_id\":" + std::to_string(lane.id) + "}");
        } catch (...) {
            // Complete the handoff even if optional diagnostics run out of memory.
        }
        lane.phase.store(BatchPhase::copied, std::memory_order_release);
    }

    Impl &state_;
    std::vector<std::size_t> pending_;
    std::size_t head_{};
    std::size_t pending_count_{};
    unsigned ticks_{};
    bool identified_{};
};

Workers::Workers(WorkersConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}
Workers::~Workers() = default;

void Workers::add_actors(tredzone::Engine::StartSequence &sequence,
                         Actor::CoreId publisher_cpu, Actor::CoreId blue_cpu) {
    sequence.addActor<Impl::Publisher>(publisher_cpu, impl_.get());
    sequence.addActor<Impl::Blue>(blue_cpu, impl_.get());
    sequence.addActor<Impl::MarketTransport>(blue_cpu, impl_.get());
}

std::uint16_t Workers::market_port() const noexcept {
    return impl_->port.load(std::memory_order_acquire);
}

bool Workers::market_failed() const noexcept {
    return impl_->market_broken.load(std::memory_order_acquire);
}

std::size_t Workers::partial_market_bytes_at_stop() const noexcept {
    return impl_->partial_market_bytes_at_stop;
}

std::array<WorkerLocation, 2> Workers::placement() const noexcept {
    return {impl_->publisher_thread.location("publisher"),
            impl_->blue_thread.location("bluezone")};
}

WorkerStatistics Workers::statistics() const noexcept {
    return {impl_->sampled_completed.load(std::memory_order_relaxed),
            impl_->market_read.load(std::memory_order_relaxed),
            impl_->copied_notices.load(std::memory_order_relaxed),
            impl_->publisher_callbacks.load(std::memory_order_relaxed)};
}

std::size_t Workers::market_available() const noexcept {
    if (!impl_->market_ready.load(std::memory_order_acquire) ||
        impl_->market_broken.load(std::memory_order_acquire))
        return 0;
    const auto read = impl_->market_read.load(std::memory_order_acquire);
    return impl_->encoded_market.size() - static_cast<std::size_t>(impl_->market_published - read);
}

const Actor::ActorId &Workers::publisher_id() const noexcept {
    return impl_->publisher_id;
}

void Workers::stage_market(Actor::Event::BufferedPipe &pipe,
                           std::span<const BookChange> changes, std::uint64_t command_sequence) {
    // The plan already contains the market changes. Copy each chunk directly into its Event†
    // while the plan is valid. The publisher† will receive the chunks in push order.
    constexpr std::size_t chunk = 128;
    static_assert(chunk * sizeof(MarketUpdate) <= tredzone::Engine::DEFAULT_EVENT_ALLOCATOR_PAGE_SIZE);
    // first is a zero-based position across all chunks. The publisher† uses it to check continuity
    // and emits first + 1 as the first wire sequence. publish() advances market_published after flush.
    auto first = impl_->market_published;
    const bool diagnostic = static_cast<bool>(impl_->config.diagnostic);
    while (!changes.empty()) {
        const auto count = std::min(chunk, changes.size());
        auto *records = pipe.allocate<MarketUpdate>(count);
        for (std::size_t i = 0; i < count; ++i)
            std::construct_at(records + i, market_update(changes[i]));
        pipe.push<MarketEvent>(MarketPayload{
            first, command_sequence, {records, count}, diagnostic ? ::gettid() : -1,
            diagnostic ? ::sched_getcpu() : -1});
        first += count;
        changes = changes.subspan(count);
    }
}

void Workers::publish(Actor::Event::BufferedPipe &pipe, std::size_t count) {
    pipe.flush();
    impl_->market_published += count;
}

bool Workers::offer_notices(Actor &sender, std::uint64_t batch_id,
                            std::span<const NoticeRecord> records) {
    if (records.empty() || records.size() > impl_->config.notice_batch_size)
        throw std::invalid_argument("invalid notice batch size");
    for (std::size_t index = 0; index < impl_->lanes.size(); ++index) {
        auto &lane = impl_->lanes[index];
        if (lane.phase.load(std::memory_order_relaxed) != BatchPhase::free)
            continue;
        for (const auto &record : records)
            if (record.slot >= impl_->retained.size() ||
                impl_->retained[record.slot].available.load(std::memory_order_acquire))
                throw std::logic_error("notice storage slot not free");
        std::copy(records.begin(), records.end(), lane.records.begin());
        lane.id = batch_id;
        lane.size = records.size();
        lane.phase.store(BatchPhase::offered, std::memory_order_release);
        try {
            Actor::Event::Pipe(sender, impl_->blue_id).push<NoticeEvent>(index);
        } catch (...) {
            // Simplx† allocates and constructs before its noexcept chain append.
            lane.phase.store(BatchPhase::free, std::memory_order_relaxed);
            throw;
        }
        return true;
    }
    return false;
}

std::span<const std::uint64_t> Workers::collect_notice_batches() noexcept {
    impl_->collected.clear();
    for (auto &lane : impl_->lanes) {
        if (lane.phase.load(std::memory_order_acquire) == BatchPhase::copied) {
            impl_->collected.push_back(lane.id);
            lane.phase.store(BatchPhase::free, std::memory_order_relaxed);
        }
    }
    return impl_->collected;
}

std::optional<NoticeRecord> Workers::retained_notice(std::size_t slot) const noexcept {
    const auto &notice = impl_->retained[slot];
    if (!notice.available.load(std::memory_order_acquire))
        return std::nullopt;
    return notice.record;
}

void Workers::release_notice(std::size_t slot) noexcept {
    impl_->retained[slot].available.store(false, std::memory_order_release);
}

void Workers::set_market_frame_prefix(std::size_t bytes) noexcept {
    impl_->market_frame_prefix.store(bytes, std::memory_order_release);
}

void Workers::set_notice_copy(bool enabled) noexcept {
    impl_->notice_copy.store(enabled, std::memory_order_release);
}

void Workers::record_command() noexcept {
    // The matcher† is the sole writer, so it can increment without a locked RMW.
    const auto completed = impl_->completed.load(std::memory_order_relaxed);
    impl_->completed.store(completed + 1, std::memory_order_relaxed);
}

} // namespace compute_trade
