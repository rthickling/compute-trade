/// @file
/// @brief Price-time† matching and transactional book† plans†.

#pragma once

#include "compute_trade/types.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#ifdef COMPUTE_TRADE_FLAT_PRICE_DIRECTORY
#include <flat_map>
#include <functional>
#endif
#include <limits>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace compute_trade {

/// @brief Command sent to the matcher†. One command can produce zero or more book changes†.
enum class CommandKind {
  New,       ///< Enter a limit order†.
  Cancel,    ///< Explicitly remove an existing order.
  Replace,   ///< Amend an order using a new total quantity.
  Disconnect ///< Remove every live order† from the entry session†.
};
/// @brief Effect on one displayed order in the Level 3† feed. A fill† can cause Modify or Remove.
enum class BookChangeKind { Add, Modify, Remove };

/// @brief Logical bounds for the book† and a single sweep†. Exchange startup supplies its own defaults.
struct MatchLimits {
  std::size_t live_orders_total = 4096; ///< Maximum resting orders† across the book†.
  std::size_t live_orders_per_session = 1024; ///< Maximum resting orders† by entry session†.
  std::size_t active_prices = 2048; ///< Maximum nonempty instrument†/side/price levels†.
  std::size_t matching_max_fills = 64; ///< Maximum makers† executed per entry or amendment†.
};

/// @brief Normalized† request for a configured session index†. The gateway† checks that the session† may use the firm†.
struct MatchCommand {
  CommandKind kind{};
  SessionIndex session{}; ///< Requesting session†, or the entry session† to remove on Disconnect.
  FirmID firm{};
  std::uint32_t instrument{};
  Side side{};
  std::uint8_t order_type = optiq::limit_order;
  std::int64_t price{}; ///< Positive integer price ticks† for an entry or amendment†.
  std::uint64_t quantity{}; ///< Total requested units for New or Replace.
  std::uint64_t order_id{}; ///< Target exchange ID† for Cancel or Replace.
};

/// @brief A live limit order†. The entry session† stays fixed even when another authorized session† amends it.
struct BookOrder {
  std::uint64_t order_id{};
  std::uint64_t priority{}; ///< Monotonic token for the current FIFO† position.
  std::int64_t price{};
  std::uint64_t remaining{}; ///< Whole units still available for execution.
  std::uint64_t executed{}; ///< Cumulative executions under this order ID.
  std::uint32_t instrument{};
  FirmID firm{};
  Side side{};
  SessionIndex session{};
};
// The final eight bytes hold all four routing fields. This leaves room for
// two list links in 64 bytes on x86-64. The allocator determines cache-line placement.
static_assert(sizeof(BookOrder) == 48);

/// @brief Compact order fields shared by market publication and disconnect notice† retention.
struct ChangedOrder {
  std::uint64_t order_id{};
  std::uint64_t priority{};
  std::int64_t price{};
  std::uint64_t remaining{};
  std::uint32_t instrument{};
  FirmID firm{};
  Side side{};
  SessionIndex session{};
};

/// @brief One ordered side effect of a successful command. Remove carries zero remaining units.
struct BookChange {
  BookChangeKind kind{};
  ChangedOrder order;
};

/// @brief Snapshot of one order for its private Fill† report. Each execution captures its own leaves†.
struct MatchFillParty {
  std::uint64_t order_id{}; ///< Exchange order ID† reported to this party.
  std::uint64_t remaining{}; ///< Quantity left immediately after this fill†, before any later fills.
  FirmID firm{}; ///< Identifies the executing firm† in the report.
  SessionIndex session{}; ///< Entry session† that receives the report.
};

/// @brief One maker†/taker† execution at the maker's† price. Each side's leaves† are captured at that fill†.
struct MatchFill {
  MatchFillParty maker;
  MatchFillParty taker;
  std::uint64_t quantity{};
  std::int64_t price{};
  std::uint32_t instrument{};
  Side maker_side{};
  Side taker_side{};
};

/// @brief Logical position of a price†, or the position where a new price level† is inserted.
struct LevelPlace {
  std::uint32_t logical{}; ///< Steps from the best price†. The number of levels† when the new price is the worst.
  bool present{}; ///< A level† at this price† already exists at `logical`.
};

/// @brief Reusable result of preparation for one command. Changes and fills† are in execution order.
/// @details Reservation deltas let the gateway† admit the full command before commit.
/// Visit counters include inspected liquidity† even when the plan† is rejected.
struct MatchPlan {
  CommandKind kind{};
  std::string_view rejection; ///< Stable rejection reason, empty on success.
  BookOrder result; ///< Incoming order's post-sweep† state, or original order on cancel.
  std::vector<BookChange> changes; ///< Mutations in market publication order.
  std::vector<MatchFill> fills; ///< Execution order for private reports.
  bool needs_reservation{}; ///< A newly resting order† needs future disconnect notice† capacity.
  std::size_t reservations_released{}; ///< Resting orders† removed by the plan†.
  std::size_t maker_visits{}; ///< Makers† examined during preparation.
  std::size_t price_visits{}; ///< Eligible price levels† entered during preparation.
  bool resting_located{}; ///< `resting` locates the price† where an order† that will rest is inserted.
  LevelPlace resting{}; ///< That position, carried from preparation into insertion.
};

/// @brief Single-owner price-time† order book† with separate preparation and commit.
/// @tparam Allocator Allocator rebound for the arena†, price directories and the id table.
/// @details The caller sequences† and authorizes requests, reserves external output capacity,
/// then commits the plan† while it still describes the same book† state. The
/// instrument† directory has at most 32 entries, each an id with buy and sell
/// price directories, best price† first. Each price's FIFO† is circular in its span: taking the head
/// frees that index for the next append. An interior removal leaves a hole†. Cancel and replace probe the id table. Disconnect walks a session
/// index chain in order-id order. A command rewrites at most 16 holes†
/// when those holes† outnumber the live orders on a level.
/// The
/// [exchange architecture](../../docs/architecture.md) describes the gateway† contract.
/// @see [Order-entry† latency notes](../../docs/order-entry-latency.md) for layout and specialization findings.
template <class Allocator = std::allocator<std::byte>> class Matcher {
  template <class T>
  using Rebind =
      typename std::allocator_traits<Allocator>::template rebind_alloc<T>;

  static constexpr auto null_order_id =
      std::numeric_limits<std::uint64_t>::max();
  static constexpr std::uint32_t no_slot =
      std::numeric_limits<std::uint32_t>::max();

  /// @brief One arena† slot†: the resting order† fields for a single order.
  /// @details Price† and side live on the level. The instrument† id lives on the directory entry.
  struct OrderSlot {
    std::uint64_t order_id{};
    std::uint64_t priority{};
    std::uint64_t remaining{};
    std::uint64_t executed{};
    FirmID firm{};
    SessionIndex session{};
  };
  static_assert(sizeof(OrderSlot) == 40);

  /// @brief Open-addressed id-table entry. Zero is empty and the all-ones id is a deleted tombstone.
  struct IdEntry {
    std::uint64_t order_id{};
    std::uint32_t slot{no_slot}; ///< Index of this order's arena† slot†.
    std::uint32_t level{no_slot}; ///< Level-pool index owning this order's price†.
  };
  static_assert(sizeof(IdEntry) == 16);

  /// @brief One active price† on one side of an instrument†. Its FIFO† is circular in `[begin, begin + capacity)`. `head` is the oldest index and `tail` is the next append, or `capacity` when a linear run fills the span. A `no_slot` entry still in the run is a hole†. `tomb_at` and `compact_from` are cursors†.
  struct Level {
    std::int64_t price{};
    std::uint32_t instrument_index{};
    Side side{};
    std::uint32_t begin{};
    std::uint32_t capacity{};
    std::uint32_t head{};
    std::uint32_t tail{};
    std::uint32_t live{};
    std::uint32_t dead{};
    std::uint32_t next_free{no_slot};
    std::uint32_t tomb_at{no_slot}; ///< Cursor† to the earliest hole†, or `no_slot` when that index is unknown.
    std::uint32_t compact_from{no_slot}; ///< Cursor† where a bounded compact resumes.
    bool occupied{};
  };

  using LevelAllocator = Rebind<Level>;
  using LevelPool = std::vector<Level, LevelAllocator>;

  /// @brief Orders one side's level-pool indices from best price† to worst.
  /// @details Only this class translates logical positions into physical ring† indices.
  class RingPriceDirectory {
    std::uint32_t head_{};
    std::uint32_t count_{};
    std::vector<std::uint32_t, Rebind<std::uint32_t>> index_;

  public:
    RingPriceDirectory(std::uint32_t capacity, const Rebind<std::uint32_t> &allocator)
        : index_(capacity, no_slot, allocator) {}

    [[nodiscard]] std::uint32_t size() const noexcept { return count_; }
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }

    /// @brief Level-pool index at a logical position, with the best price† at zero.
    [[nodiscard]] std::uint32_t at(std::uint32_t logical) const noexcept {
      assert(logical < count_);
      return index_[(head_ + logical) % index_.size()];
    }

    /// @brief Finds a price† or its insertion position for commit.
    /// @details Check the best price first, then binary-search the remaining levels†.
    /// Prices stay in the shared level pool.
    [[nodiscard]] LevelPlace locate(std::int64_t price, Side side,
                                    const LevelPool &levels) const noexcept {
      if (empty())
        return {0, false};
      const auto best = levels[at(0)].price;
      if (best == price)
        return {0, true};
      if (better_price(side, price, best))
        return {0, false};
      // Prices before `lower` are strictly better than `price`.
      std::uint32_t lower = 1;
      std::uint32_t upper = count_;
      while (lower < upper) {
        const auto mid = lower + (upper - lower) / 2;
        const auto existing = levels[at(mid)].price;
        if (better_price(side, existing, price))
          lower = mid + 1;
        else
          upper = mid;
      }
      const bool present = lower < count_ && levels[at(lower)].price == price;
      return {lower, present};
    }

    /// @brief Finds an empty level† by its pool index before removal.
    [[nodiscard]] std::uint32_t position_of(std::uint32_t level_id, const Level &) const noexcept {
      std::uint32_t logical = 0;
      while (logical < count_ && at(logical) != level_id)
        ++logical;
      assert(logical < count_);
      return logical;
    }

    /// @brief A new best price† moves the head. Other insertions shift later indices.
    void insert(std::uint32_t logical, std::uint32_t level_id, const Level &) noexcept {
      assert(logical <= count_ && count_ < index_.size());
      const auto capacity = index_.size();
      if (logical == 0) {
        head_ = static_cast<std::uint32_t>((head_ + capacity - 1) % capacity);
        index_[head_] = level_id;
      } else {
        for (std::uint32_t index = count_; index > logical; --index)
          index_[(head_ + index) % capacity] = index_[(head_ + index - 1) % capacity];
        index_[(head_ + logical) % capacity] = level_id;
      }
      ++count_;
    }

    /// @brief Removing the best price† advances the head. Interior erases shift the shorter side.
    void erase(std::uint32_t logical) noexcept {
      assert(logical < count_);
      const auto capacity = index_.size();
      const auto after = count_ - logical - 1;
      if (after < logical) {
        for (std::uint32_t index = logical; index + 1 < count_; ++index)
          index_[(head_ + index) % capacity] = index_[(head_ + index + 1) % capacity];
      } else {
        for (std::uint32_t index = logical; index > 0; --index)
          index_[(head_ + index) % capacity] = index_[(head_ + index - 1) % capacity];
        head_ = static_cast<std::uint32_t>((head_ + 1) % capacity);
      }
      --count_;
    }
  };

#ifdef COMPUTE_TRADE_FLAT_PRICE_DIRECTORY
  /// @brief Contiguous keys and level-pool indices, physically worst to best.
  class FlatPriceDirectory {
    using Keys = std::vector<std::int64_t, Rebind<std::int64_t>>;
    using Indices = std::vector<std::uint32_t, Rebind<std::uint32_t>>;
    std::flat_map<std::int64_t, std::uint32_t, std::less<std::int64_t>, Keys, Indices> index_;

    template <class Vector>
    static Vector reserved(std::uint32_t capacity, const Rebind<std::uint32_t> &allocator) {
      Vector entries{typename Vector::allocator_type{allocator}};
      entries.reserve(capacity);
      return entries;
    }

    // Accepted prices are positive, so negating asks is safe even at INT64_MAX.
    static std::int64_t key(std::int64_t price, Side side) noexcept {
      return side == Side::Buy ? price : -price;
    }

    [[nodiscard]] LevelPlace find_key(std::int64_t value) const noexcept {
      if (empty())
        return {0, false};
      const auto best = index_.keys().back();
      if (value >= best)
        return {0, value == best};
      const auto position = index_.lower_bound(value);
      const bool present = position->first == value;
      // Count strictly better prices, excluding the matching key when present.
      const auto from_end = static_cast<std::uint32_t>(index_.end() - position);
      return {from_end - static_cast<std::uint32_t>(present), present};
    }

  public:
    FlatPriceDirectory(std::uint32_t capacity, const Rebind<std::uint32_t> &allocator)
        : index_(std::sorted_unique, reserved<Keys>(capacity, allocator),
                 reserved<Indices>(capacity, allocator)) {
      if (index_.keys().capacity() < capacity || index_.values().capacity() < capacity)
        throw std::logic_error("flat_map discarded reserved price capacity");
    }

    [[nodiscard]] std::uint32_t size() const noexcept {
      return static_cast<std::uint32_t>(index_.size());
    }
    [[nodiscard]] bool empty() const noexcept { return index_.empty(); }

    [[nodiscard]] std::uint32_t at(std::uint32_t logical) const noexcept {
      assert(logical < size());
      return index_.values()[size() - 1 - logical];
    }

    [[nodiscard]] LevelPlace locate(std::int64_t price, Side side,
                                    const LevelPool &) const noexcept {
      return find_key(key(price, side));
    }

    [[nodiscard]] std::uint32_t position_of([[maybe_unused]] std::uint32_t level_id,
                                            const Level &level) const noexcept {
      const auto place = find_key(key(level.price, level.side));
      assert(place.present && at(place.logical) == level_id);
      return place.logical;
    }

    void insert(std::uint32_t logical, std::uint32_t level_id, const Level &level) {
      assert(logical <= size());
      assert(size() < index_.keys().capacity() && size() < index_.values().capacity());
      // A new best goes at end(). A new worst goes at begin().
      index_.emplace_hint(index_.end() - logical, key(level.price, level.side), level_id);
      assert(at(logical) == level_id);
    }

    void erase(std::uint32_t logical) noexcept {
      assert(logical < size());
      index_.erase(index_.end() - logical - 1);
    }
  };
  using PriceDirectory = FlatPriceDirectory;
#else
  using PriceDirectory = RingPriceDirectory;
#endif

  /// @brief One configured instrument† and its two price directories.
  struct InstrumentBook {
    std::uint32_t instrument{};
    PriceDirectory buy;
    PriceDirectory sell;
    InstrumentBook(std::uint32_t id, std::uint32_t capacity,
                   const Rebind<std::uint32_t> &allocator)
        : instrument(id), buy(capacity, allocator), sell(capacity, allocator) {}

    PriceDirectory &directory(Side side) noexcept {
      return side == Side::Buy ? buy : sell;
    }
    const PriceDirectory &directory(Side side) const noexcept {
      return side == Side::Buy ? buy : sell;
    }
  };

  /// @brief Entry-session† index chain in increasing order ID order, used by disconnect.
  struct SessionOrders {
    std::uint32_t head{no_slot};
    std::uint32_t tail{no_slot};
    std::size_t count{};
  };

  /// @brief Index entries one command may rewrite while compacting one level.
  static constexpr std::uint32_t compact_budget = 16;
  using SlotAllocator = Rebind<OrderSlot>;
  using FreeAllocator = Rebind<std::uint32_t>;
  using IdAllocator = Rebind<IdEntry>;
  using BookAllocator = Rebind<InstrumentBook>;

public:
  /// @brief Largest instrument† directory a command binary-searches.
  static constexpr std::size_t max_instruments = 32;

  /// @anchor matcher_id_hash_multiplier
  /// @brief Odd 64-bit id-table multiplier, xxHash prime `PRIME64_1`.
  /// @details Taken from the fractional part of the golden ratio so consecutive
  /// exchange order IDs† step across the power-of-two table.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  static constexpr std::uint64_t id_hash_multiplier = 0x9E3779B185EBCA87ull;

  /// @brief Least power-of-two id-table length strictly above twice the arena†.
  /// @details The arena† holds `live_orders + 1` slots†. The count must fit in
  /// 32 bits, the same limit the constructor enforces. On the supported target
  /// that doubled length fits in `std::size_t`.
  /// @throws std::invalid_argument If `live_orders` is not in that range.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  static constexpr std::size_t id_table_size(std::size_t live_orders) {
    if (live_orders >= std::numeric_limits<std::uint32_t>::max())
      throw std::invalid_argument("matcher capacity is too large");
    std::size_t table = 2;
    const auto slots = live_orders + 1;
    while (table <= slots * 2)
      table *= 2;
    return table;
  }

  /// @brief Initializes two empty price directories per instrument†.
  /// @param instruments Instrument† IDs accepted for order entry†, from one to 32.
  /// @param session_count Number of session indexes† available to commands.
  /// @param limits Capacity checks used during plan† preparation.
  /// @param allocator Allocator for the arena†, price directories and id table.
  Matcher(std::vector<std::uint32_t> instruments, std::size_t session_count,
          MatchLimits limits, const Allocator &allocator = {})
      : allocator_(allocator), limits_(limits), orders_(SlotAllocator{allocator}),
        free_next_(FreeAllocator{allocator}), slot_at_(FreeAllocator{allocator}),
        session_prev_(FreeAllocator{allocator}), session_next_(FreeAllocator{allocator}),
        session_level_(FreeAllocator{allocator}), fifo_(FreeAllocator{allocator}),
        fifo_scratch_(FreeAllocator{allocator}), ids_(IdAllocator{allocator}),
        ids_scratch_(IdAllocator{allocator}), level_pool_(LevelAllocator{allocator}),
        books_(BookAllocator{allocator}) {
    if (instruments.empty() || instruments.size() > max_instruments)
      throw std::invalid_argument("configure between one and 32 instruments");
    std::sort(instruments.begin(), instruments.end());
    if (std::adjacent_find(instruments.begin(), instruments.end()) != instruments.end())
      throw std::invalid_argument("duplicate instrument");
    if (session_count > std::size_t{std::numeric_limits<SessionIndex>::max()} + 1)
      throw std::invalid_argument("session count exceeds the internal index range");
    if (limits.matching_max_fills == std::numeric_limits<std::size_t>::max() ||
        limits.live_orders_total == std::numeric_limits<std::size_t>::max() ||
        limits.live_orders_total >= std::numeric_limits<std::uint32_t>::max() ||
        limits.active_prices >= std::numeric_limits<std::uint32_t>::max())
      throw std::invalid_argument("matcher capacity is too large");
    session_orders_.resize(session_count);
    for (auto &session : session_orders_) {
      session.head = no_slot;
      session.tail = no_slot;
    }
    const auto slot_count = static_cast<std::uint32_t>(limits.live_orders_total + 1);
    level_capacity_ = static_cast<std::uint32_t>(limits.active_prices + 1);
    orders_.resize(slot_count);
    session_prev_.assign(slot_count, no_slot);
    session_next_.assign(slot_count, no_slot);
    session_level_.assign(slot_count, no_slot);
    free_next_.resize(slot_count);
    slot_at_.resize(slot_count, no_slot);
    for (std::uint32_t index = 0; index < slot_count; ++index)
      free_next_[index] = index + 1;
    free_next_.back() = no_slot;
    free_head_ = 0;
    const auto span = static_cast<std::size_t>(slot_count) * 4 +
                      static_cast<std::size_t>(level_capacity_) * 4;
    fifo_.resize(span, no_slot);
    fifo_scratch_.resize(span, no_slot);
    // The second table is reserved here so a later rebuild swaps it in. By then the
    // deleted order is already unlinked, and its slot† still has to return to the free list.
    const auto table = id_table_size(limits.live_orders_total);
    ids_.resize(table);
    ids_scratch_.resize(table);
    level_pool_.resize(level_capacity_);
    for (std::uint32_t index = 0; index < level_capacity_; ++index)
      level_pool_[index].next_free = index + 1;
    level_pool_.back().next_free = no_slot;
    level_free_ = 0;
    const FreeAllocator indices{allocator};
    books_.reserve(instruments.size());
    for (const auto id : instruments)
      books_.emplace_back(id, level_capacity_, indices);
  }

  Matcher(const Matcher &) = delete;
  Matcher &operator=(const Matcher &) = delete;

  /// @brief Reserves reusable output storage for the largest legal sweep† or disconnect.
  [[nodiscard]] MatchPlan make_plan() const {
    MatchPlan plan;
    plan.changes.reserve(std::max(
        limits_.matching_max_fills + 1,
        std::min(limits_.live_orders_total, limits_.live_orders_per_session)));
    plan.fills.reserve(limits_.matching_max_fills);
    return plan;
  }

  /// @anchor matcher_prepare
  /// @brief Resets and fills a plan† using the current book† without mutating it.
  /// @details Zero and the all-ones exchange order ID† are rejected before the id
  /// table is probed. All ones is the Optiq† null order ID: a request addressed
  /// only by the original client order ID†.
  /// @see [Order entry and ownership](../../docs/architecture.md#order-entry-and-ownership)
  void prepare(const MatchCommand &request, MatchPlan &plan) const {
    plan.kind = request.kind;
    plan.rejection = {};
    plan.result = {};
    plan.changes.clear();
    plan.fills.clear();
    plan.needs_reservation = false;
    plan.reservations_released = 0;
    plan.maker_visits = 0;
    plan.price_visits = 0;
    plan.resting_located = false;
    plan.resting = {};

    if (request.session >= session_orders_.size())
      return reject(plan, "unknown_session");
    if (request.kind == CommandKind::Disconnect)
      return prepare_disconnect(request.session, plan);

    const auto which = find_instrument(request.instrument);
    if (which == books_.size())
      return reject(plan, "unknown_instrument");
    if (request.side != Side::Buy && request.side != Side::Sell)
      return reject(plan, "incompatible_order");

    if (request.kind == CommandKind::New)
      return prepare_new(request, which, plan);

    // Zero is an empty id-table entry. All ones is a tombstone and the Optiq† null
    // exchange order ID†, so a request addressed only by the original client order ID†
    // must not probe.
    if (request.order_id == 0 || request.order_id == null_order_id)
      return reject(plan, "unknown_order");

    const auto located = find_id(request.order_id);
    if (located == ids_.size())
      return reject(plan, "unknown_order");
    const auto slot = ids_[located].slot;
    const auto level = ids_[located].level;
    const BookOrder original = book_order(slot, level);
    if (original.firm != request.firm)
      return reject(plan, "wrong_owner");
    if (original.instrument != request.instrument ||
        original.side != request.side || request.order_type != optiq::limit_order)
      return reject(plan, "incompatible_order");

    if (request.kind == CommandKind::Cancel) {
      plan.result = original;
      append_removal(plan, original);
      return;
    }
    prepare_replace(request, which, level, plan);
  }

  /// @brief Applies a prepared plan†. A rejected plan† has no effect.
  /// @pre The book† has not changed since this plan† was prepared.
  /// @details The incoming slot is reserved before makers† are removed. It is linked
  /// when the order rests and returned to the free list when the command does not.
  /// Linking reuses the price† position recorded by prepare. An id-table rebuild
  /// swaps the table reserved at startup.
  void commit(const MatchPlan &plan) {
    if (!plan.rejection.empty())
      return;

    std::uint32_t reserved = no_slot;
    try {
      const bool replacing = plan.kind == CommandKind::Replace;
      if (plan.kind == CommandKind::New)
        reserved = reserve(plan.result);

      if (plan.kind == CommandKind::New && plan.result.remaining != 0) {
        assert(plan.resting_located);
        link_reserved(reserved, plan.result, plan.resting);
        reserved = no_slot;
        ++next_id_;
        ++next_priority_;
      } else if (plan.kind == CommandKind::New) {
        ++next_id_;
        ++next_priority_;
      } else if (replacing && plan.result.remaining != 0) {
        const auto located = find_id(plan.result.order_id);
        assert(located < ids_.size());
        const auto slot = ids_[located].slot;
        if (orders_[slot].priority != plan.result.priority) {
          assert(plan.resting_located);
          move_to_tail(slot, ids_[located].level, plan.result, plan.resting);
          ++next_priority_;
        } else {
          write_slot(slot, plan.result);
        }
      } else if (replacing) {
        ++next_priority_;
      }

      for (const BookChange &change : plan.changes) {
        if (change.kind == BookChangeKind::Remove) {
          remove_order(change.order.order_id);
        } else if (change.kind == BookChangeKind::Modify &&
                   (!replacing || change.order.order_id != plan.result.order_id)) {
          const auto located = find_id(change.order.order_id);
          assert(located < ids_.size());
          auto &maker = orders_[ids_[located].slot];
          assert(change.order.remaining < maker.remaining);
          maker.executed += maker.remaining - change.order.remaining;
          maker.remaining = change.order.remaining;
        }
      }

      if (reserved != no_slot)
        recycle(reserved);
      reserved = no_slot;
#ifndef NDEBUG
      audit_arena();
#endif
    } catch (...) {
      if (reserved != no_slot)
        recycle(reserved);
      throw;
    }
  }

  /// @return A copy of the live book† in instrument†, side, best-price and FIFO† order.
  /// @brief Copies every resting order†, best price† first and FIFO† order within each price level†.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  [[nodiscard]] std::vector<BookOrder> snapshot() const {
    std::vector<BookOrder> orders;
    orders.reserve(live_slots_);
    for (std::uint32_t instrument = 0; instrument < books_.size(); ++instrument) {
      for (const auto side : {Side::Buy, Side::Sell}) {
        const auto &directory = books_[instrument].directory(side);
        for (std::uint32_t logical = 0; logical < directory.size(); ++logical) {
          const auto level_id = directory.at(logical);
          const Level &level = level_pool_[level_id];
          const auto occupied = fifo_occupied(level);
          for (std::uint32_t step = 0; step < occupied; ++step) {
            const auto slot = fifo_[fifo_absolute(level, step)];
            if (slot != no_slot)
              orders.push_back(book_order(slot, level_id));
          }
        }
      }
    }
    return orders;
  }

private:
  /// @brief Rebuilds the public order fields from an arena† slot and its level.
  [[nodiscard]] BookOrder book_order(std::uint32_t slot, std::uint32_t level) const {
    const OrderSlot &stored = orders_[slot];
    const Level &price_level = level_pool_[level];
    return {.order_id = stored.order_id,
            .priority = stored.priority,
            .price = price_level.price,
            .remaining = stored.remaining,
            .executed = stored.executed,
            .instrument = books_[price_level.instrument_index].instrument,
            .firm = stored.firm,
            .side = price_level.side,
            .session = stored.session};
  }

  /// @brief Sorted-directory index of an instrument†, or one past the last entry when this
  /// matcher† does not list it.
  [[nodiscard]] std::uint32_t find_instrument(std::uint32_t instrument) const {
    const auto found = std::lower_bound(
        books_.begin(), books_.end(), instrument,
        [](const InstrumentBook &book, std::uint32_t id) { return book.instrument < id; });
    if (found == books_.end() || found->instrument != instrument)
      return static_cast<std::uint32_t>(books_.size());
    return static_cast<std::uint32_t>(found - books_.begin());
  }

  /// @brief Whether `lhs` is a strictly better price† than `rhs` on `side`.
  static bool better_price(Side side, std::int64_t lhs, std::int64_t rhs) noexcept {
    return side == Side::Buy ? lhs > rhs : lhs < rhs;
  }

  /// @brief Maker† or taker† side of a fill†: the order id, the quantity still resting, and the
  /// firm† and session†.
  static MatchFillParty fill_party(const BookOrder &order,
                                  std::uint64_t remaining) noexcept {
    return {order.order_id, remaining, order.firm, order.session};
  }

  /// @brief Book change† for an order whose resting quantity is `remaining`.
  static ChangedOrder changed_order(const BookOrder &order,
                                    std::uint64_t remaining) noexcept {
    return {order.order_id, order.priority, order.price, remaining, order.instrument,
            order.firm, order.side, order.session};
  }

  /// @brief Stores the reject† reason and clears the plan†'s order, book changes† and fills†.
  static void reject(MatchPlan &plan, std::string_view reason) noexcept {
    plan.rejection = reason;
    plan.result = {};
    plan.changes.clear();
    plan.fills.clear();
    plan.needs_reservation = false;
    plan.reservations_released = 0;
    plan.resting_located = false;
    plan.resting = {};
  }

  /// @brief Appends a removal book change† and counts that resting order† as released by the plan†.
  static void append_removal(MatchPlan &plan, const BookOrder &removed) {
    plan.changes.push_back({BookChangeKind::Remove, changed_order(removed, 0)});
    ++plan.reservations_released;
  }

  /// @brief Appends a removal for every resting order† on one session†, from the oldest order id.
  /// @see [Disconnect and replay](../../docs/architecture.md#disconnect-and-replay)
  void prepare_disconnect(std::size_t session, MatchPlan &plan) const {
    for (auto slot = session_orders_[session].head; slot != no_slot; slot = session_next_[slot])
      append_removal(plan, book_order(slot, session_level_[slot]));
  }

  /// @brief Plans a new limit order†, sweeps† the opposite side and rests any remainder that fits.
  /// @details An order past the live-order, session† or active-price limit is rejected after the sweep†.
  /// A remainder locates its price† once, and commit reuses that position.
  /// @see [Order entry and ownership](../../docs/architecture.md#order-entry-and-ownership)
  void prepare_new(const MatchCommand &request, std::uint32_t which,
                   MatchPlan &plan) const {
    if (request.order_type != optiq::limit_order || request.price <= 0 ||
        request.quantity == 0 || request.quantity == null_order_id)
      return reject(plan, "invalid_order");
    if (next_id_ == null_order_id || next_priority_ == null_order_id)
      return reject(plan, "identifier_capacity");

    plan.result = {.order_id = next_id_, .priority = next_priority_,
                   .price = request.price, .remaining = request.quantity,
                   .instrument = books_[which].instrument, .firm = request.firm,
                   .side = request.side, .session = request.session};
    const std::size_t vacated_prices = plan_sweep(plan, which);
    if (!plan.rejection.empty() || plan.result.remaining == 0)
      return;

    std::size_t session_live = session_orders_[request.session].count;
    for (const auto &change : plan.changes)
      if (change.kind == BookChangeKind::Remove &&
          change.order.session == request.session)
        --session_live;
    if (session_live >= limits_.live_orders_per_session)
      return reject(plan, "session_live_order_capacity");
    if (live_slots_ - plan.reservations_released >= limits_.live_orders_total)
      return reject(plan, "live_order_capacity");
    const auto &directory = books_[which].directory(plan.result.side);
    const LevelPlace place = directory.locate(plan.result.price, plan.result.side, level_pool_);
    if (live_levels_ - vacated_prices >= limits_.active_prices && !place.present)
      return reject(plan, "active_price_capacity");

    plan.resting_located = true;
    plan.resting = place;
    plan.needs_reservation = true;
    plan.changes.push_back(
        {BookChangeKind::Add, changed_order(plan.result, plan.result.remaining)});
  }

  /// @brief Plans a cancel-replace† of a resting order†.
  /// @details The same price† and no increase in resting quantity keep price-time priority†.
  /// A new price† or a larger remainder takes a new priority and may sweep†.
  /// @see [Order entry and ownership](../../docs/architecture.md#order-entry-and-ownership)
  void prepare_replace(const MatchCommand &request, std::uint32_t which,
                       std::uint32_t level, MatchPlan &plan) const {
    const BookOrder original = book_order(ids_[find_id(request.order_id)].slot, level);
    if (request.price <= 0 || request.quantity <= original.executed ||
        request.quantity == null_order_id)
      return reject(plan, "invalid_amendment");

    plan.result = original;
    plan.result.price = request.price;
    plan.result.remaining = request.quantity - original.executed;
    const bool repriced = request.price != original.price;
    if (!repriced && plan.result.remaining <= original.remaining) {
      plan.changes.push_back({BookChangeKind::Modify,
                              changed_order(plan.result, plan.result.remaining)});
      return;
    }

    if (next_priority_ == null_order_id)
      return reject(plan, "identifier_capacity");
    plan.result.priority = next_priority_;
    std::size_t vacated_prices = plan_sweep(plan, which);
    if (!plan.rejection.empty())
      return;

    if (plan.result.remaining == 0) {
      append_removal(plan, original);
    } else {
      const auto &directory = books_[which].directory(plan.result.side);
      const LevelPlace place = directory.locate(plan.result.price, plan.result.side, level_pool_);
      if (repriced) {
        if (level_pool_[level].live == 1)
          ++vacated_prices;
        if (live_levels_ - vacated_prices >= limits_.active_prices && !place.present)
          return reject(plan, "active_price_capacity");
      }
      plan.resting_located = true;
      plan.resting = place;
      plan.changes.push_back({BookChangeKind::Modify,
                              changed_order(plan.result, plan.result.remaining)});
    }
  }

  /// @brief Records fills† from the best opposing price† while the incoming order crosses†.
  /// @details The return value is how many of those price levels† the sweep† would empty.
  /// @see [Order entry and ownership](../../docs/architecture.md#order-entry-and-ownership)
  std::size_t plan_sweep(MatchPlan &plan, std::uint32_t which) const {
    BookOrder &incoming = plan.result;
    const auto opposite = incoming.side == Side::Buy ? Side::Sell : Side::Buy;
    const PriceDirectory &directory = books_[which].directory(opposite);
    const bool buying = incoming.side == Side::Buy;
    std::size_t vacated_prices = 0;
    for (std::uint32_t logical = 0; logical < directory.size() && incoming.remaining != 0;
         ++logical) {
      const auto level_id = directory.at(logical);
      const Level &level = level_pool_[level_id];
      if (buying ? incoming.price < level.price : incoming.price > level.price)
        break;
      ++plan.price_visits;
      std::uint32_t removed_here = 0;
      const auto occupied = fifo_occupied(level);
      for (std::uint32_t step = 0; step < occupied && incoming.remaining != 0; ++step) {
        const auto slot = fifo_[fifo_absolute(level, step)];
        if (slot == no_slot)
          continue;
        if (plan.fills.size() == limits_.matching_max_fills) {
          reject(plan, "sweep_capacity");
          return 0;
        }
        ++plan.maker_visits;
        const BookOrder maker = book_order(slot, level_id);
        const auto quantity = std::min(maker.remaining, incoming.remaining);
        const auto maker_remaining = maker.remaining - quantity;
        incoming.remaining -= quantity;
        incoming.executed += quantity;
        plan.fills.push_back({fill_party(maker, maker_remaining),
                              fill_party(incoming, incoming.remaining),
                              quantity, maker.price, maker.instrument,
                              maker.side, incoming.side});
        if (maker_remaining == 0) {
          append_removal(plan, maker);
          if (++removed_here == level.live)
            ++vacated_prices;
        } else {
          plan.changes.push_back(
              {BookChangeKind::Modify, changed_order(maker, maker_remaining)});
        }
      }
    }
    return vacated_prices;
  }

  /// @brief Pops one arena† slot and writes the order into it. The id table is unchanged.
  std::uint32_t reserve(const BookOrder &order) {
    if (free_head_ == no_slot)
      throw std::logic_error("order arena is exhausted");
    const auto slot = free_head_;
    free_head_ = free_next_[slot];
    orders_[slot] = {order.order_id, order.priority, order.remaining, order.executed,
                     order.firm, order.session};
    session_level_[slot] = no_slot;
    return slot;
  }

  /// @brief Returns an arena† slot† to the free list.
  /// @details The caller tombstones the exchange order ID† before this returns the slot†.
  void recycle(std::uint32_t slot) noexcept {
    orders_[slot] = {};
    session_prev_[slot] = no_slot;
    session_next_[slot] = no_slot;
    session_level_[slot] = no_slot;
    free_next_[slot] = free_head_;
    free_head_ = slot;
  }

  /// @brief Links a reserved slot into its price, the id table and the session chain.
  /// @details `place` is the position located while preparing. On failure the slot stays
  /// reserved for the caller to recycle.
  void link_reserved(std::uint32_t slot, const BookOrder &order, LevelPlace place) {
    const auto which = find_instrument(order.instrument);
    assert(which < books_.size());
    const auto created = !place.present;
    std::uint32_t level = no_slot;
    bool in_table = false;
    bool in_fifo = false;
    try {
      level = ensure_level(which, order.side, order.price, place);
      insert_id(order.order_id, slot, level);
      ++live_slots_;
      in_table = true;
      append_fifo(level, slot);
      in_fifo = true;
      session_append(order.session, slot, level);
    } catch (...) {
      if (in_fifo)
        unlink_fifo(level, slot);
      if (in_table)
        forget_id(order.order_id);
      if (created && level != no_slot && level_pool_[level].occupied &&
          level_pool_[level].live == 0)
        drop_level(level);
      throw;
    }
  }

  /// @brief Appends an arena† slot† to its session† chain and records the price level† that slot† rests on.
  /// @details New exchange order IDs† are issued in order, so the chain stays in order-id order.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  void session_append(SessionIndex session, std::uint32_t slot,
                      std::uint32_t level) noexcept {
    auto &list = session_orders_[session];
    session_prev_[slot] = list.tail;
    session_next_[slot] = no_slot;
    session_level_[slot] = level;
    if (list.tail != no_slot)
      session_next_[list.tail] = slot;
    else
      list.head = slot;
    list.tail = slot;
    ++list.count;
  }

  /// @brief Unlinks an arena† slot† from its session† chain.
  /// @details Orders that remain stay in order-id order for a later disconnect.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  void session_unlink(SessionIndex session, std::uint32_t slot) noexcept {
    auto &list = session_orders_[session];
    const auto previous = session_prev_[slot];
    const auto next = session_next_[slot];
    if (previous != no_slot)
      session_next_[previous] = next;
    else
      list.head = next;
    if (next != no_slot)
      session_prev_[next] = previous;
    else
      list.tail = previous;
    session_prev_[slot] = no_slot;
    session_next_[slot] = no_slot;
    --list.count;
  }

  /// @brief Moves one arena† slot† to the tail of the price† it now rests at.
  /// @details A cancel-replace† that takes a new priority leaves the same slot†. An emptied
  /// price level† is dropped. Dropping a level nearer the best price† shifts `place` one step
  /// toward the head. The session† chain's level index and the id table record the new level.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  void move_to_tail(std::uint32_t slot, std::uint32_t old, const BookOrder &replacement,
                    LevelPlace place) {
    const auto which = level_pool_[old].instrument_index;
    assert(books_[which].instrument == replacement.instrument);
    unlink_fifo(old, slot);
    if (level_pool_[old].live == 0) {
      // The located position still counts this level. A later price moves one step
      // toward the head. This same position is where the level is inserted again
      // when the order was the last one at its old price.
      const auto removed = drop_level(old);
      if (removed < place.logical)
        --place.logical;
      else if (removed == place.logical)
        place.present = false;
    }
    const auto level = ensure_level(which, replacement.side, replacement.price, place);
    append_fifo(level, slot);
    session_level_[slot] = level;
    write_slot(slot, replacement);
    set_level(replacement.order_id, level);
  }

  /// @brief Drops a resting order† from its session† chain and its price† FIFO†, then releases the slot†.
  /// @details The price level† is dropped when it has no live order left.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  void remove_order(std::uint64_t id) {
    const auto located = find_id(id);
    assert(located < ids_.size());
    const auto slot = ids_[located].slot;
    const auto level = ids_[located].level;
    session_unlink(orders_[slot].session, slot);
    unlink_fifo(level, slot);
    if (level_pool_[level].occupied && level_pool_[level].live == 0)
      drop_level(level);
    release(id);
  }

  /// @brief Writes priority, remaining quantity and executed quantity into an arena† slot†.
  /// @details The exchange order ID†, firm† and session† stay as stored.
  void write_slot(std::uint32_t slot, const BookOrder &order) noexcept {
    auto &stored = orders_[slot];
    assert(stored.order_id == order.order_id);
    assert(stored.firm == order.firm && stored.session == order.session);
    stored.priority = order.priority;
    stored.remaining = order.remaining;
    stored.executed = order.executed;
  }

  /// @brief Returns the level-pool index for a price†, creating that price level† when
  /// `place` says it is absent.
  /// @details Insertion uses the position located while preparing the order†.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  std::uint32_t ensure_level(std::uint32_t which, Side side, std::int64_t price,
                             LevelPlace place) {
    PriceDirectory &directory = books_[which].directory(side);
    assert(place.present || place.logical <= directory.size());
    assert(!place.present ||
           (place.logical < directory.size() &&
            level_pool_[directory.at(place.logical)].price == price));
    assert(place.present || place.logical == directory.size() ||
           better_price(side, price, level_pool_[directory.at(place.logical)].price));
    assert(place.present || place.logical == 0 ||
           better_price(side, level_pool_[directory.at(place.logical - 1)].price, price));
    if (place.present)
      return directory.at(place.logical);
    assert(level_free_ != no_slot);
    const auto id = level_free_;
    level_free_ = level_pool_[id].next_free;
    Level &level = level_pool_[id];
    level = {};
    level.occupied = true;
    level.price = price;
    level.instrument_index = which;
    level.side = side;
    level.capacity = 4;
    level.tomb_at = no_slot;
    level.compact_from = no_slot;
    try {
      level.begin = take_span(level.capacity);
      directory.insert(place.logical, id, level);
    } catch (...) {
      level.occupied = false;
      level.next_free = level_free_;
      level_free_ = id;
      throw;
    }
    ++live_levels_;
    return id;
  }

  /// @brief Removes an empty price level† from its price directory and returns its logical position.
  /// @details The FIFO† span stays allocated until the slab is packed. The returned position
  /// is the one the erase closed, so a caller that already located a later price† can adjust it.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  std::uint32_t drop_level(std::uint32_t level_id) {
    Level &level = level_pool_[level_id];
    PriceDirectory &directory = books_[level.instrument_index].directory(level.side);
    const auto logical = directory.position_of(level_id, level);
    directory.erase(logical);
    level.occupied = false;
    level.next_free = level_free_;
    level_free_ = level_id;
    --live_levels_;
    return logical;
  }

  /// @brief Number of FIFO† indices still in the run, including holes†.
  static std::uint32_t fifo_occupied(const Level &level) noexcept {
    return level.live + level.dead;
  }

  /// @brief The run has reused a consumed head and continued from the start of the span.
  /// @details A linear run keeps `tail` past `head`, or equal to `capacity` when the
  /// orders fill the span. Interior holes† stay on that linear run.
  static bool fifo_wrapped(const Level &level) noexcept {
    return level.tail <= level.head && fifo_occupied(level) > 0;
  }

  /// @brief Absolute `fifo_` index of the entry `step` places from the oldest.
  static std::uint32_t fifo_absolute(const Level &level, std::uint32_t step) noexcept {
    if (!fifo_wrapped(level))
      return level.begin + level.head + step;
    const auto first = level.capacity - level.head;
    const auto offset = step < first ? level.head + step : step - first;
    return level.begin + offset;
  }

  /// @brief Copies a wrapped FIFO† into a linear run starting at the front of its span.
  /// @details Hole† cursors† address a linear run. This copy runs when a cancel is about
  /// to record an interior hole† after the run has reused its consumed prefix.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  void linearize_fifo(Level &level) {
    if (!fifo_wrapped(level))
      return;
    assert(level.dead == 0);
    const auto count = level.live;
    for (std::uint32_t step = 0; step < count; ++step)
      fifo_scratch_[step] = fifo_[fifo_absolute(level, step)];
    for (std::uint32_t offset = 0; offset < count; ++offset) {
      fifo_[level.begin + offset] = fifo_scratch_[offset];
      slot_at_[fifo_scratch_[offset]] = level.begin + offset;
    }
    level.head = 0;
    level.tail = count;
    level.tomb_at = no_slot;
    level.compact_from = no_slot;
  }

  /// @brief Bump-allocates a contiguous run of FIFO† index entries.
  /// @details The slab is packed first when the bump would pass the end of the buffer.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  std::uint32_t take_span(std::uint32_t capacity) {
    if (fifo_bump_ + capacity > fifo_.size())
      pack_fifo();
    if (fifo_bump_ + capacity > fifo_.size())
      throw std::logic_error("price fifo slab is exhausted");
    const auto begin = fifo_bump_;
    fifo_bump_ += capacity;
    return begin;
  }

  /// @brief Rewrites every live price† FIFO† into a fresh prefix of the slab and drops the holes†.
  /// @details The packed buffer is swapped in, and both cursors† are cleared because each
  /// run starts at its head.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  void pack_fifo() {
    std::uint32_t bump = 0;
    for (Level &level : level_pool_) {
      if (!level.occupied)
        continue;
      const auto capacity = std::max(level.live * 2, std::uint32_t{4});
      std::uint32_t count = 0;
      const auto occupied = fifo_occupied(level);
      for (std::uint32_t step = 0; step < occupied; ++step) {
        const auto slot = fifo_[fifo_absolute(level, step)];
        if (slot == no_slot)
          continue;
        fifo_scratch_[bump + count] = slot;
        ++count;
      }
      assert(count == level.live);
      level.begin = bump;
      level.capacity = capacity;
      level.head = 0;
      level.tail = count;
      level.dead = 0;
      level.tomb_at = no_slot;
      level.compact_from = no_slot;
      bump += capacity;
    }
    fifo_.swap(fifo_scratch_);
    for (const Level &level : level_pool_) {
      if (!level.occupied)
        continue;
      for (std::uint32_t offset = 0; offset < level.tail; ++offset)
        slot_at_[fifo_[level.begin + offset]] = level.begin + offset;
    }
    fifo_bump_ = bump;
  }

  /// @brief Drops holes† at the tail of a price† FIFO†, up to the compact budget.
  /// @details A cursor† that no longer names a hole† inside the live run is cleared.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  void trim_trailing(Level &level) {
    assert(!fifo_wrapped(level));
    std::uint32_t skipped = 0;
    while (skipped < compact_budget && level.tail > level.head &&
           fifo_[level.begin + level.tail - 1] == no_slot) {
      --level.tail;
      --level.dead;
      ++skipped;
    }
    const auto end = level.begin + level.tail;
    if (level.tomb_at != no_slot &&
        (level.tomb_at < level.begin + level.head || level.tomb_at >= end ||
         fifo_[level.tomb_at] != no_slot))
      level.tomb_at = no_slot;
    if (level.compact_from != no_slot &&
        (level.compact_from <= level.begin + level.head || level.compact_from > end))
      level.compact_from = no_slot;
    if (level.dead == 0) {
      level.tomb_at = no_slot;
      level.compact_from = no_slot;
    }
  }

  /// @brief Rewrites at most `compact_budget` index entries, leaving later holes† for
  /// a later command. Live order ids keep their FIFO† order.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  void compact_bounded(Level &level) {
    assert(!fifo_wrapped(level));
    trim_trailing(level);
    if (level.live == 0 || level.dead == 0)
      return;
    const auto end = level.begin + level.tail;
    if (level.tomb_at == no_slot || level.tomb_at < level.begin + level.head ||
        level.tomb_at >= end || fifo_[level.tomb_at] != no_slot) {
      auto scan = level.begin + level.head;
      if (level.compact_from != no_slot && level.compact_from > scan &&
          level.compact_from < end)
        scan = level.compact_from;
      std::uint32_t steps = 0;
      while (steps < compact_budget && scan < end && fifo_[scan] != no_slot) {
        ++scan;
        ++steps;
      }
      if (scan >= end || fifo_[scan] != no_slot) {
        level.compact_from = scan < end ? scan : no_slot;
        return;
      }
      level.tomb_at = scan;
      if (steps >= compact_budget)
        return;
    }

    auto write = level.tomb_at;
    auto read = write;
    if (level.compact_from != no_slot && level.compact_from > write &&
        level.compact_from < end)
      read = level.compact_from;
    std::uint32_t examined = 0;
    while (examined < compact_budget && read < end) {
      const auto slot = fifo_[read];
      if (slot != no_slot) {
        if (write != read) {
          assert(fifo_[write] == no_slot);
          fifo_[write] = slot;
          slot_at_[slot] = write;
          fifo_[read] = no_slot;
        }
        ++write;
      }
      ++read;
      ++examined;
    }
    if (read >= end) {
      // The write cursor† is the first hole†, so the prefix names only live slots†.
#ifndef NDEBUG
      for (auto index = level.begin + level.head; index < write; ++index)
        assert(fifo_[index] != no_slot);
#endif
      level.tail = static_cast<std::uint32_t>(write - level.begin);
      level.dead = 0;
      level.tomb_at = no_slot;
      level.compact_from = no_slot;
      return;
    }
    if (fifo_[write] == no_slot) {
      level.tomb_at = write;
      level.compact_from = read;
    } else {
      level.tomb_at = no_slot;
      level.compact_from = write;
    }
  }

  /// @brief Packs a level's live indices to the front of its existing span.
  void reclaim_level(Level &level) {
    assert(!fifo_wrapped(level));
    std::uint32_t count = 0;
    for (std::uint32_t offset = level.head; offset < level.tail; ++offset) {
      const auto existing = fifo_[level.begin + offset];
      if (existing != no_slot)
        fifo_scratch_[count++] = existing;
    }
    for (std::uint32_t offset = 0; offset < count; ++offset) {
      fifo_[level.begin + offset] = fifo_scratch_[offset];
      slot_at_[fifo_scratch_[offset]] = level.begin + offset;
    }
    level.head = 0;
    level.tail = count;
    level.dead = 0;
    level.tomb_at = no_slot;
    level.compact_from = no_slot;
  }

  /// @brief Places an arena† slot† at the tail of a price† FIFO†.
  /// @details A head removal frees that index. When the linear run already fills the
  /// span, the next append writes into the consumed prefix and leaves the other
  /// orders where they are. Interior holes† are compacted and packed first. A span
  /// that is still full of live orders is grown.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  void append_fifo(std::uint32_t level_id, std::uint32_t slot) {
    Level &level = level_pool_[level_id];
    if (fifo_occupied(level) == level.capacity) {
      if (level.dead != 0) {
        compact_bounded(level);
        if (fifo_occupied(level) == level.capacity)
          reclaim_level(level);
      }
      if (fifo_occupied(level) == level.capacity) {
        const auto capacity = std::max(level.capacity * 2, std::uint32_t{4});
        const auto begin = take_span(capacity);
        std::uint32_t count = 0;
        const auto occupied = fifo_occupied(level);
        for (std::uint32_t step = 0; step < occupied; ++step) {
          const auto existing = fifo_[fifo_absolute(level, step)];
          if (existing == no_slot)
            continue;
          fifo_[begin + count] = existing;
          slot_at_[existing] = begin + count;
          ++count;
        }
        level.begin = begin;
        level.capacity = capacity;
        level.head = 0;
        level.tail = count;
        level.dead = 0;
        level.tomb_at = no_slot;
        level.compact_from = no_slot;
      }
    }
    // Holes† still occupy a linear run that reaches the end of the span. Pack them
    // before the append. A run with no holes† reuses the consumed prefix below.
    if (level.tail == level.capacity && level.dead != 0) {
      compact_bounded(level);
      if (level.tail == level.capacity && level.dead != 0)
        reclaim_level(level);
    }
    // The linear run ends at the last physical index and the prefix is free.
    if (level.tail == level.capacity) {
      assert(level.dead == 0 && level.head > 0);
      level.tail = 0;
    }
    fifo_[level.begin + level.tail] = slot;
    slot_at_[slot] = level.begin + level.tail;
    ++level.tail;
    ++level.live;
  }

  /// @brief Removes one arena† slot† from its price† FIFO† and updates the hole† cursors†.
  /// @details An unknown cursor† stays unknown. Head removal can clear `tomb_at` while an
  /// interior hole† remains, and a later cancel must not be recorded in front of that hole†.
  /// Removing the oldest order when the run has no hole† only advances `head`. Removing
  /// the newest order retreats `tail`, and a tail at the start of the span moves back
  /// to the last index. A wrapped run is copied back to a linear prefix before an
  /// interior hole† is recorded.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  void unlink_fifo(std::uint32_t level_id, std::uint32_t slot) {
    Level &level = level_pool_[level_id];
    // No other hole† exists, so the oldest order is at head. Advancing head frees
    // that index for a later append and leaves the other orders where they are.
    if (level.dead == 0 && slot_at_[slot] == level.begin + level.head) {
      const auto absolute = slot_at_[slot];
      assert(absolute != no_slot);
      fifo_[absolute] = no_slot;
      slot_at_[slot] = no_slot;
      --level.live;
      ++level.head;
      if (level.head == level.capacity)
        level.head = 0;
      if (level.live == 0) {
        level.head = 0;
        level.tail = 0;
      }
      return;
    }
    // The newest order sits immediately before the append index. Retreating the tail
    // leaves no hole. A tail of zero is the start of the span, so the run now ends
    // at the last physical index.
    if (level.dead == 0 && level.tail > 0 &&
        slot_at_[slot] == level.begin + level.tail - 1) {
      const auto absolute = slot_at_[slot];
      fifo_[absolute] = no_slot;
      slot_at_[slot] = no_slot;
      --level.live;
      --level.tail;
      if (level.tail == 0) {
        assert(level.head > 0);
        level.tail = level.capacity;
      }
      if (level.live == 0) {
        level.head = 0;
        level.tail = 0;
      }
      return;
    }
    if (fifo_wrapped(level))
      linearize_fifo(level);
    const auto absolute = slot_at_[slot];
    assert(absolute != no_slot);
    fifo_[absolute] = no_slot;
    slot_at_[slot] = no_slot;
    --level.live;
    ++level.dead;
    // tomb_at is the cursor† to the earliest hole†, or no_slot while that index
    // is unknown. The FIFO† index of this cancel becomes that cursor only when
    // one of the tests below proves the index is the earliest hole. A slot† is
    // the order record that index names. Head removal first stores its own index
    // in tomb_at. The walk below then clears tomb_at once that index falls behind
    // head, and an interior hole can remain. A later cancel sits further along
    // the same run. Recording that later index would leave the interior hole
    // before the cursor. The debug audit requires every index before tomb_at to
    // name a live slot†. Compaction starts at tomb_at and, on reaching the tail,
    // sets dead to 0, so the interior hole leaves the dead count.
    //
    // This cancel created the only hole† in the run.
    const bool only_hole = level.dead == 1;
    // The known cursor† is further along, so the earliest hole† moves back.
    const bool before_known_cursor =
        level.tomb_at != no_slot && absolute < level.tomb_at;
    // compact_from, the resume cursor†, ends a prefix already scanned as live
    // while the earliest-hole cursor† is unknown. A hole† in that prefix is the
    // earliest hole†.
    const bool before_live_prefix =
        level.tomb_at == no_slot && level.compact_from != no_slot &&
        absolute < level.compact_from;
    if (only_hole || before_known_cursor || before_live_prefix) {
      level.tomb_at = absolute;
      // Compaction starts at this hole, so drop the resume from the previous scan.
      level.compact_from = no_slot;
    }
    std::uint32_t skipped = 0;
    while (skipped < compact_budget && level.head < level.tail &&
           fifo_[level.begin + level.head] == no_slot) {
      if (level.tomb_at == level.begin + level.head)
        level.tomb_at = no_slot;
      if (level.compact_from != no_slot &&
          level.compact_from <= level.begin + level.head)
        level.compact_from = no_slot;
      ++level.head;
      --level.dead;
      ++skipped;
    }
    if (level.dead == 0) {
      level.tomb_at = no_slot;
      level.compact_from = no_slot;
    } else if (level.head < level.tail &&
               fifo_[level.begin + level.head] == no_slot) {
      level.tomb_at = level.begin + level.head;
      level.compact_from = no_slot;
    }
    trim_trailing(level);
    if (level.live > 0 && level.dead > level.live)
      compact_bounded(level);
  }

  /// @brief Mixes an exchange order ID† before the id table selects a bucket.
  /// @details Multiplies by @ref matcher_id_hash_multiplier. Callers keep the low bits of the product.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  static std::size_t mix(std::uint64_t order_id) noexcept {
    return static_cast<std::size_t>(order_id * id_hash_multiplier);
  }

  /// @brief Finds the id-table index of an exchange order ID†.
  /// @details Returns `ids_.size()` for an absent id. Zero and the all-ones id return
  /// that miss without probing: zero is an empty entry, and all ones is a tombstone
  /// and the Optiq† null exchange order ID†.
  /// @see [Order entry and ownership](../../docs/architecture.md#order-entry-and-ownership)
  [[nodiscard]] std::size_t find_id(std::uint64_t order_id) const noexcept {
    // Zero is an empty entry. All ones is a tombstone, and a probe would stop on the first one.
    if (order_id == 0 || order_id == null_order_id)
      return ids_.size();
    auto index = mix(order_id) & (ids_.size() - 1);
    for (std::size_t steps = 0; steps < ids_.size(); ++steps) {
      const auto stored = ids_[index].order_id;
      if (stored == 0)
        return ids_.size();
      if (stored == order_id)
        return index;
      index = (index + 1) & (ids_.size() - 1);
    }
    return ids_.size();
  }

  /// @brief Stores an exchange order ID†, reusing the first tombstone on its probe.
  /// @details A live duplicate, or a table with no empty entry, is a logic error.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  std::size_t insert_id(std::uint64_t order_id, std::uint32_t slot, std::uint32_t level) {
    auto index = mix(order_id) & (ids_.size() - 1);
    std::size_t tombstone = ids_.size();
    for (std::size_t steps = 0; steps < ids_.size(); ++steps) {
      const auto stored = ids_[index].order_id;
      if (stored == order_id)
        throw std::logic_error("order ID reused");
      if (stored == null_order_id && tombstone == ids_.size())
        tombstone = index;
      if (stored == 0) {
        if (tombstone != ids_.size()) {
          index = tombstone;
          --tombstones_;
        }
        ids_[index] = {order_id, slot, level};
        return index;
      }
      index = (index + 1) & (ids_.size() - 1);
    }
    throw std::logic_error("id table is full");
  }

  /// @brief Rebuilds the id table from live entries so a later probe walks those entries.
  /// @details Swaps in the empty table reserved at startup, reinserts live ids, and
  /// clears the previous table for the next rebuild. The order is already unlinked
  /// from its session† and FIFO†, so the rebuild has to finish for its slot† to be recycled.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  void compact_ids() {
    ids_.swap(ids_scratch_);
    tombstones_ = 0;
    for (const auto &entry : ids_scratch_) {
      if (entry.order_id != 0 && entry.order_id != null_order_id)
        insert_id(entry.order_id, entry.slot, entry.level);
    }
    for (auto &entry : ids_scratch_)
      entry = {};
  }

  /// @brief Replaces a live id-table entry with a tombstone.
  /// @details The table is rebuilt once live entries and tombstones fill more than half of it.
  /// That rebuild reuses the table reserved at startup.
  /// @see [Matcher memory layout](../../docs/architecture.md#matcher-memory-layout)
  void forget_id(std::uint64_t order_id) {
    const auto index = find_id(order_id);
    assert(index < ids_.size());
    ids_[index] = {null_order_id, no_slot, no_slot};
    --live_slots_;
    ++tombstones_;
    if (live_slots_ + tombstones_ > ids_.size() / 2)
      compact_ids();
  }

  /// @brief Points a live exchange order ID† at the level-pool index that now holds its price†.
  void set_level(std::uint64_t order_id, std::uint32_t level) {
    const auto index = find_id(order_id);
    assert(index < ids_.size());
    ids_[index].level = level;
  }

  /// @brief Tombstones an exchange order ID† and returns its arena† slot† to the free list.
  void release(std::uint64_t order_id) {
    const auto index = find_id(order_id);
    assert(index < ids_.size());
    const auto slot = ids_[index].slot;
    forget_id(order_id);
    recycle(slot);
  }

// The body is compiled only for debug builds. Clang treats variables that are read
// only by assert as unused when NDEBUG removes those asserts.
#ifndef NDEBUG
  /// @brief Walks price directories, the id table, session† chains and the free list after a commit.
  /// @details Debug builds check the hole† cursors† here. Release builds, including the
  /// matcher† benchmark, omit the walk.
  void audit_arena() const {
    std::size_t seen_levels = 0;
    std::size_t seen_orders = 0;
    for (std::uint32_t instrument = 0; instrument < books_.size(); ++instrument) {
      for (const auto side : {Side::Buy, Side::Sell}) {
        const auto &directory = books_[instrument].directory(side);
        seen_levels += directory.size();
        std::int64_t previous_price = 0;
        bool have_price = false;
        for (std::uint32_t logical = 0; logical < directory.size(); ++logical) {
          const auto level_id = directory.at(logical);
          const Level &level = level_pool_[level_id];
          assert(level.occupied && level.live > 0);
          assert(level.instrument_index == instrument);
          assert(level.side == side);
          if (have_price)
            assert(better_price(side, previous_price, level.price));
          previous_price = level.price;
          have_price = true;
          const auto occupied = fifo_occupied(level);
          std::uint32_t live = 0;
          std::uint32_t dead = 0;
          std::uint64_t previous_priority = 0;
          if (fifo_wrapped(level)) {
            assert(level.dead == 0);
            assert(level.tomb_at == no_slot && level.compact_from == no_slot);
            assert(level.head > 0 && level.tail > 0);
            assert(occupied == (level.capacity - level.head) + level.tail);
          } else if (occupied != 0) {
            const auto end = level.begin + level.tail;
            assert(level.tail > level.head);
            assert(occupied == level.tail - level.head);
            if (level.tomb_at != no_slot)
              assert(level.tomb_at >= level.begin + level.head && level.tomb_at < end &&
                     fifo_[level.tomb_at] == no_slot);
            if (level.compact_from != no_slot)
              assert(level.compact_from > level.begin + level.head &&
                     level.compact_from <= end);
          }
          for (std::uint32_t step = 0; step < occupied; ++step) {
            const auto absolute = fifo_absolute(level, step);
            const auto slot = fifo_[absolute];
            if (level.tomb_at != no_slot && absolute < level.tomb_at)
              assert(slot != no_slot);
            if (level.tomb_at != no_slot && level.compact_from != no_slot &&
                absolute >= level.tomb_at && absolute < level.compact_from)
              assert(slot == no_slot);
            if (level.tomb_at == no_slot && level.compact_from != no_slot &&
                absolute < level.compact_from)
              assert(slot != no_slot);
            if (slot == no_slot) {
              ++dead;
              continue;
            }
            ++live;
            assert(slot_at_[slot] == absolute);
            assert(orders_[slot].priority > previous_priority);
            previous_priority = orders_[slot].priority;
            assert(session_level_[slot] == level_id);
            const auto located = find_id(orders_[slot].order_id);
            assert(located < ids_.size());
            assert(ids_[located].slot == slot && ids_[located].level == level_id);
            ++seen_orders;
          }
          assert(live == level.live);
          assert(dead == level.dead);
        }
      }
    }
    assert(seen_levels == live_levels_);
    assert(seen_orders == live_slots_);

    std::size_t chained = 0;
    for (std::size_t session = 0; session < session_orders_.size(); ++session) {
      const auto &list = session_orders_[session];
      std::size_t count = 0;
      std::uint64_t previous_id = 0;
      for (auto slot = list.head; slot != no_slot; slot = session_next_[slot]) {
        ++count;
        assert(count <= orders_.size());
        assert(static_cast<std::size_t>(orders_[slot].session) == session);
        assert(orders_[slot].order_id > previous_id);
        previous_id = orders_[slot].order_id;
        assert(session_level_[slot] != no_slot);
        if (session_prev_[slot] == no_slot)
          assert(list.head == slot);
        else
          assert(session_next_[session_prev_[slot]] == slot);
      }
      assert(count == list.count);
      assert(count == 0 ? list.tail == no_slot : session_next_[list.tail] == no_slot);
      chained += count;
    }
    assert(chained == live_slots_);

    std::size_t free_count = 0;
    for (auto slot = free_head_; slot != no_slot; slot = free_next_[slot]) {
      ++free_count;
      assert(free_count <= orders_.size());
    }
    assert(free_count + live_slots_ == orders_.size());
    // The spare id table stays empty so the next rebuild can swap it in.
    for (const auto &entry : ids_scratch_)
      assert(entry.order_id == 0);
  }
#endif

  Allocator allocator_;
  std::vector<SessionOrders> session_orders_;
  MatchLimits limits_;
  std::vector<OrderSlot, SlotAllocator> orders_;
  std::vector<std::uint32_t, FreeAllocator> free_next_;
  std::vector<std::uint32_t, FreeAllocator> slot_at_;
  std::vector<std::uint32_t, FreeAllocator> session_prev_;
  std::vector<std::uint32_t, FreeAllocator> session_next_;
  std::vector<std::uint32_t, FreeAllocator> session_level_;
  std::vector<std::uint32_t, FreeAllocator> fifo_;
  std::vector<std::uint32_t, FreeAllocator> fifo_scratch_;
  std::uint32_t free_head_{no_slot};
  std::uint32_t fifo_bump_{};
  std::size_t live_slots_{};
  std::size_t tombstones_{};
  std::vector<IdEntry, IdAllocator> ids_;
  std::vector<IdEntry, IdAllocator> ids_scratch_; ///< Empty id table swapped in by a rebuild.
  LevelPool level_pool_;
  std::uint32_t level_free_{no_slot};
  std::size_t live_levels_{};
  std::uint32_t level_capacity_{1};
  std::vector<InstrumentBook, BookAllocator> books_;
  std::uint64_t next_id_{1};
  std::uint64_t next_priority_{1};
};

} // namespace compute_trade
