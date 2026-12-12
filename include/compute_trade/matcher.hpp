/// @file
/// @brief Price-time† matching and transactional book† plans†.

#pragma once

#include "compute_trade/types.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>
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
};

/// @brief Single-owner price-time† order book† with separate preparation and commit.
/// @tparam Allocator Allocator rebound for price levels†, order nodes and the live ID index.
/// @details The caller sequences† and authorizes requests, reserves external output capacity,
/// then commits the plan† while it still describes the same book† state. Commit keeps a
/// pre-sized slot array and an open-addressed id table aligned with the live orders†.
/// Price-time† lookup and the sweep† still walk the ordered lists. The
/// [exchange architecture](../../docs/architecture.md) describes the gateway† contract.
/// @see [Order-entry† latency notes](../../docs/order-entry-latency.md) for layout and specialization findings.
template <class Allocator = std::allocator<std::byte>> class Matcher {
  template <class T>
  using Rebind =
      typename std::allocator_traits<Allocator>::template rebind_alloc<T>;
  using OrderAllocator = Rebind<BookOrder>;
  using Queue = std::list<BookOrder, OrderAllocator>; ///< Stable nodes in FIFO† order for one price.
  using OrderPosition = typename Queue::iterator;

  /// @brief Identifies one FIFO† within an instrument† and side.
  struct PriceKey {
    std::uint32_t instrument;
    Side side;
    std::int64_t price;
    /// @brief Compares the full identity of a price level†.
    bool operator==(const PriceKey &) const = default;
  };

  /// @brief Sorts by instrument† and side, then by best price first for that side.
  struct PricePriority {
    /// @brief Orders keys for best-price lookup within each instrument† and side.
    bool operator()(const PriceKey &lhs, const PriceKey &rhs) const noexcept {
      if (lhs.instrument != rhs.instrument)
        return lhs.instrument < rhs.instrument;
      if (lhs.side != rhs.side)
        return lhs.side < rhs.side;
      return lhs.side == Side::Buy ? lhs.price > rhs.price
                                   : lhs.price < rhs.price;
    }
  };

  using LevelAllocator = Rebind<std::pair<const PriceKey, Queue>>;
  using Levels = std::map<PriceKey, Queue, PricePriority, LevelAllocator>; ///< Ordered price index.
  using LevelPosition = typename Levels::iterator;

  /// @brief Stable index node pointing into a price FIFO† and linked to the entry session†.
  struct LiveOrder {
    OrderPosition position;
    LevelPosition level;
    LiveOrder *previous{};
    LiveOrder *next{};
  };

  /// @brief Intrusive entry-session† list in increasing order ID order for disconnect.
  /// @details The ID map preserves element pointers across rehash. Replacing an order
  /// keeps the index node and its session†-list position.
  struct SessionOrders {
    LiveOrder *head{};
    LiveOrder *tail{};
    std::size_t count{};

    /// @brief Links a newly live ID at the end of its original session† list.
    void append(LiveOrder &order) noexcept {
      order.previous = tail;
      if (tail)
        tail->next = &order;
      else
        head = &order;
      tail = &order;
      ++count;
    }

    /// @brief Detaches an index node before its order and ID map entry are destroyed.
    void unlink(const LiveOrder &order) noexcept {
      if (order.previous)
        order.previous->next = order.next;
      else
        head = order.next;
      if (order.next)
        order.next->previous = order.previous;
      else
        tail = order.previous;
      --count;
    }
  };

  using IndexAllocator = Rebind<std::pair<const std::uint64_t, LiveOrder>>;
  /// @brief Lookup from exchange ID† to the order's price and entry-session† positions.
  using Index =
      std::unordered_map<std::uint64_t, LiveOrder, std::hash<std::uint64_t>,
                         std::equal_to<std::uint64_t>, IndexAllocator>;

  static constexpr auto null_order_id =
      std::numeric_limits<std::uint64_t>::max();
  static constexpr std::uint32_t no_slot =
      std::numeric_limits<std::uint32_t>::max();

  /// @brief Resting order† fields stored in the pre-sized arena.
  /// @details Price†, side and instrument† stay on the list node. The sweep† does not read this slot.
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
    std::uint32_t slot{no_slot}; ///< Index into the order arena.
    std::uint32_t level{no_slot}; ///< Reserved for the level directory. Unused while lists own price† identity.
  };
  static_assert(sizeof(IdEntry) == 16);

  using SlotAllocator = Rebind<OrderSlot>;
  using FreeAllocator = Rebind<std::uint32_t>;
  using IdAllocator = Rebind<IdEntry>;

public:
  /// @brief Initializes empty indexes for the allowed instruments† and session† count.
  /// @param instruments Instrument† IDs accepted for order entry†.
  /// @param session_count Number of session indexes† available to commands.
  /// @param limits Capacity checks used during plan† preparation.
  /// @param allocator Allocator for persistent book† nodes.
  Matcher(std::vector<std::uint32_t> instruments, std::size_t session_count,
          MatchLimits limits, const Allocator &allocator = {})
      : allocator_(allocator), instruments_(std::move(instruments)),
        limits_(limits),
        levels_(PricePriority{}, LevelAllocator{allocator}),
        by_id_(0, std::hash<std::uint64_t>{}, std::equal_to<std::uint64_t>{},
               IndexAllocator{allocator}),
        orders_(SlotAllocator{allocator}), free_next_(FreeAllocator{allocator}),
        ids_(IdAllocator{allocator}) {
    if (session_count > std::size_t{std::numeric_limits<SessionIndex>::max()} + 1)
      throw std::invalid_argument("session count exceeds the internal index range");
    if (limits.matching_max_fills == std::numeric_limits<std::size_t>::max() ||
        limits.live_orders_total == std::numeric_limits<std::size_t>::max() ||
        limits.live_orders_total >= std::numeric_limits<std::uint32_t>::max())
      throw std::invalid_argument("matcher capacity is too large");
    session_orders_.resize(session_count);
    std::sort(instruments_.begin(), instruments_.end());
    // A pending insertion can stage its node before releasing filled makers†.
    const auto slot_count = limits.live_orders_total + 1;
    by_id_.reserve(slot_count);
    orders_.resize(slot_count);
    free_next_.resize(slot_count);
    for (std::uint32_t index = 0; index < slot_count; ++index)
      free_next_[index] = index + 1;
    free_next_.back() = no_slot;
    free_head_ = 0;
    // Leave at least half the table empty so a probe can stop, tombstones included.
    std::size_t table = 2;
    while (table <= slot_count * 2)
      table *= 2;
    ids_.resize(table);
  }

  /// @brief Prevents copying indexes that contain positions in this book†.
  Matcher(const Matcher &) = delete;
  /// @brief Prevents assigning another book's† indexed state.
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

  /// @brief Resets and fills a plan† using the current book† without mutating it.
  /// @param request Authorized, sequenced† command from the gateway† or another matcher† caller.
  /// @param[out] plan Reusable plan† populated with either a rejection or commit data.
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

    if (request.session >= session_orders_.size())
      return reject(plan, "unknown_session");
    if (request.kind == CommandKind::Disconnect)
      return prepare_disconnect(request.session, plan);

    if (!std::binary_search(instruments_.begin(), instruments_.end(),
                            request.instrument))
      return reject(plan, "unknown_instrument");
    if (request.side != Side::Buy && request.side != Side::Sell)
      return reject(plan, "incompatible_order");

    if (request.kind == CommandKind::New)
      return prepare_new(request, plan);

    const auto target = by_id_.find(request.order_id);
    if (target == by_id_.end())
      return reject(plan, "unknown_order");
    const LiveOrder &entry = target->second;
    const BookOrder &original = *entry.position;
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
    prepare_replace(request, entry, plan);
  }

  /// @brief Applies a prepared plan†. A rejected plan† has no effect.
  /// @pre The book† has not changed since this plan† was prepared.
  /// @details Where an operation needs a new node, commit allocates it before
  /// mutating the makers† so an allocation failure leaves the original book† intact.
  void commit(const MatchPlan &plan) {
    if (!plan.rejection.empty())
      return;

    const bool replacing = plan.kind == CommandKind::Replace;
    if (plan.kind == CommandKind::New) {
      // Stage all potentially throwing allocations before adjusting makers†.
      if (plan.result.remaining != 0)
        insert_new(plan.result);
      ++next_id_;
      ++next_priority_;
    } else if (replacing && plan.result.remaining != 0) {
      LiveOrder &entry = by_id_.at(plan.result.order_id);
      if (entry.position->priority != plan.result.priority) {
        move_to_tail(entry, plan.result);
        ++next_priority_;
      } else {
        *entry.position = plan.result;
        refresh(*entry.position);
      }
    } else if (replacing) {
      ++next_priority_;
    }

    for (const BookChange &change : plan.changes) {
      if (change.kind == BookChangeKind::Remove) {
        remove_order(change.order.order_id);
      } else if (change.kind == BookChangeKind::Modify &&
                 (!replacing ||
                  change.order.order_id != plan.result.order_id)) {
        // Apart from the incoming replace handled above, only a partial
        // maker† fill† can modify a resting order†.
        auto &maker = *by_id_.at(change.order.order_id).position;
        assert(change.order.remaining < maker.remaining);
        maker.executed += maker.remaining - change.order.remaining;
        maker.remaining = change.order.remaining;
        refresh(maker);
      }
    }
#ifndef NDEBUG
    audit_arena();
#endif
  }

  /// @return A copy of the live book† in instrument†, side, best-price and FIFO† order.
  [[nodiscard]] std::vector<BookOrder> snapshot() const {
    std::vector<BookOrder> orders;
    orders.reserve(by_id_.size());
    for (const auto &[key, queue] : levels_)
      orders.insert(orders.end(), queue.begin(), queue.end());
    return orders;
  }

private:
  /// @return The price-level† key of an order.
  static PriceKey key(const BookOrder &order) noexcept {
    return {order.instrument, order.side, order.price};
  }

  /// @brief Captures reply-routing fields and the leaves† at one execution.
  static MatchFillParty fill_party(const BookOrder &order,
                                  std::uint64_t remaining) noexcept {
    return {order.order_id, remaining, order.firm, order.session};
  }

  /// @brief Projects a book† order into a change record with its post-change leaves†.
  static ChangedOrder changed_order(const BookOrder &order,
                                    std::uint64_t remaining) noexcept {
    return {order.order_id, order.priority, order.price, remaining, order.instrument,
            order.firm, order.side, order.session};
  }

  /// @brief Records a rejection and discards tentative outputs and reservation deltas.
  static void reject(MatchPlan &plan, std::string_view reason) noexcept {
    plan.rejection = reason;
    plan.result = {};
    plan.changes.clear();
    plan.fills.clear();
    plan.needs_reservation = false;
    plan.reservations_released = 0;
  }

  /// @brief Records an order removal and credits its live reservation†.
  static void append_removal(MatchPlan &plan, const BookOrder &removed) {
    plan.changes.push_back({BookChangeKind::Remove, changed_order(removed, 0)});
    ++plan.reservations_released;
  }

  /// @brief Plans removals for orders belonging to the original session† in ID order.
  void prepare_disconnect(std::size_t session, MatchPlan &plan) const {
    for (const LiveOrder *order = session_orders_[session].head; order;
         order = order->next)
      append_removal(plan, *order->position);
  }

  /// @brief Plans an entry sweep† and any resting remainder.
  /// @details The resting-capacity checks account for maker† orders and levels that
  /// this same sweep† would remove.
  void prepare_new(const MatchCommand &request, MatchPlan &plan) const {
    if (request.order_type != optiq::limit_order || request.price <= 0 ||
        request.quantity == 0 || request.quantity == null_order_id)
      return reject(plan, "invalid_order");
    if (next_id_ == null_order_id || next_priority_ == null_order_id)
      return reject(plan, "identifier_capacity");

    plan.result = {.order_id = next_id_, .priority = next_priority_,
                   .price = request.price, .remaining = request.quantity,
                   .instrument = request.instrument, .firm = request.firm,
                   .side = request.side, .session = request.session};
    const std::size_t vacated_prices = plan_sweep(plan);
    if (!plan.rejection.empty() || plan.result.remaining == 0)
      return;

    std::size_t session_live = session_orders_[request.session].count;
    for (const auto &change : plan.changes)
      if (change.kind == BookChangeKind::Remove &&
          change.order.session == request.session)
        --session_live;
    if (session_live >= limits_.live_orders_per_session)
      return reject(plan, "session_live_order_capacity");
    if (by_id_.size() - plan.reservations_released >= limits_.live_orders_total)
      return reject(plan, "live_order_capacity");
    if (levels_.size() - vacated_prices >= limits_.active_prices &&
        !levels_.contains(key(plan.result)))
      return reject(plan, "active_price_capacity");

    plan.needs_reservation = true;
    plan.changes.push_back(
        {BookChangeKind::Add, changed_order(plan.result, plan.result.remaining)});
  }

  /// @brief Plans a replacement using total requested units minus earlier executions.
  /// @details An unchanged price with equal or fewer leaves† keeps its queue position.
  /// An increase in leaves† or any price change gets fresh priority and may execute.
  void prepare_replace(const MatchCommand &request, const LiveOrder &entry,
                       MatchPlan &plan) const {
    const BookOrder &original = *entry.position;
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
    std::size_t vacated_prices = plan_sweep(plan);
    if (!plan.rejection.empty())
      return;

    if (plan.result.remaining == 0) {
      // Publish the old order's removal even when its attempted new price
      // differed. The private fill† already carries the execution price.
      append_removal(plan, original);
    } else {
      if (repriced) {
        if (entry.level->second.size() == 1)
          ++vacated_prices;
        if (levels_.size() - vacated_prices >= limits_.active_prices &&
            !levels_.contains(key(plan.result)))
          return reject(plan, "active_price_capacity");
      }
      plan.changes.push_back({BookChangeKind::Modify,
                              changed_order(plan.result, plan.result.remaining)});
    }
  }

  /// @brief Selects a sweep† using the taker† side already validated by prepare().
  std::size_t plan_sweep(MatchPlan &plan) const {
    return plan.result.side == Side::Buy ? plan_sweep_for<Side::Buy>(plan)
                                         : plan_sweep_for<Side::Sell>(plan);
  }

  /// @brief Walks crossing† opposite-side levels in FIFO† order and records fills† and leaves†.
  /// @tparam TakerSide Fixes the maker† side and price comparison for the whole walk.
  /// @param[in,out] plan Receives sweep† outputs and the remaining taker† quantity.
  /// @return The number of price levels† fully consumed by the proposed sweep†.
  /// @details Exceeding the fill† limit rejects the entire plan†.
  template <Side TakerSide> std::size_t plan_sweep_for(MatchPlan &plan) const {
    BookOrder &incoming = plan.result;
    constexpr Side opposite = TakerSide == Side::Buy ? Side::Sell : Side::Buy;
    const auto first = levels_.lower_bound(
        {incoming.instrument, opposite,
         opposite == Side::Buy ? std::numeric_limits<std::int64_t>::max() : 1});
    std::size_t vacated_prices = 0;
    for (auto level = first; level != levels_.end() && incoming.remaining != 0;
         ++level) {
      const auto &maker_key = level->first;
      if (maker_key.instrument != incoming.instrument ||
          maker_key.side != opposite ||
          (TakerSide == Side::Buy ? incoming.price < maker_key.price
                                  : incoming.price > maker_key.price))
        break;
      ++plan.price_visits;
      const auto &queue = level->second;
      for (auto order = queue.begin();
           order != queue.end() && incoming.remaining != 0; ++order) {
        if (plan.fills.size() == limits_.matching_max_fills) {
          reject(plan, "sweep_capacity");
          return 0;
        }
        ++plan.maker_visits;
        const auto &maker = *order;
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
          if (std::next(order) == queue.end())
            ++vacated_prices;
        } else {
          plan.changes.push_back(
              {BookChangeKind::Modify, changed_order(maker, maker_remaining)});
        }
      }
    }
    return vacated_prices;
  }

  /// @brief Links a resting order† into the price and ID indexes and its entry session's† list.
  /// @details Rolls back partial insertion if allocating an order or ID node fails.
  void insert_new(const BookOrder &order) {
    const auto [level, created] =
        levels_.try_emplace(key(order), OrderAllocator{allocator_});
    try {
      auto &queue = level->second;
      queue.push_back(order);
      try {
        const auto [entry, inserted] = by_id_.try_emplace(
            order.order_id, LiveOrder{std::prev(queue.end()), level});
        if (!inserted)
          throw std::logic_error("order ID reused");
        session_orders_[order.session].append(entry->second);
      } catch (...) {
        queue.pop_back();
        throw;
      }
    } catch (...) {
      if (created)
        levels_.erase(level);
      throw;
    }
    occupy(order);
  }

  /// @brief Splices a re-prioritized order to the target FIFO† while preserving its ID node.
  void move_to_tail(LiveOrder &entry, const BookOrder &replacement) {
    const auto old = entry.level;
    const auto target =
        levels_.try_emplace(key(replacement), OrderAllocator{allocator_}).first;
    auto &queue = target->second;
    queue.splice(queue.end(), old->second, entry.position);
    *entry.position = replacement;
    entry.level = target;
    if (old->second.empty())
      levels_.erase(old);
    refresh(*entry.position);
  }

  /// @brief Unlinks an order from all indexes and removes the price level† if it becomes empty.
  void remove_order(std::uint64_t id) {
    const auto item = by_id_.find(id);
    assert(item != by_id_.end());
    const LiveOrder &order = item->second;
    const auto level = order.level;
    session_orders_[order.position->session].unlink(order);
    level->second.erase(order.position);
    by_id_.erase(item);
    if (level->second.empty())
      levels_.erase(level);
    release(id);
  }

  /// @brief Mixes an exchange ID† into a table index. Sequential ids would otherwise cluster.
  static std::size_t mix(std::uint64_t order_id) noexcept {
    return static_cast<std::size_t>(order_id * 0x9E3779B185EBCA87ull);
  }

  /// @return The live table index for this id, or `ids_.size()` when it is absent.
  [[nodiscard]] std::size_t find_id(std::uint64_t order_id) const noexcept {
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

  /// @brief Inserts a live id, reusing the first tombstone on its probe.
  std::size_t insert_id(std::uint64_t order_id, std::uint32_t slot) {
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
        ids_[index] = {order_id, slot, no_slot};
        return index;
      }
      index = (index + 1) & (ids_.size() - 1);
    }
    throw std::logic_error("id table is full");
  }

  /// @brief Rewrites the table with live ids only when tombstones would fill the empty half.
  void compact_ids() {
    std::vector<IdEntry, IdAllocator> fresh(ids_.size(), {}, ids_.get_allocator());
    ids_.swap(fresh);
    tombstones_ = 0;
    for (const auto &entry : fresh) {
      if (entry.order_id != 0 && entry.order_id != null_order_id)
        insert_id(entry.order_id, entry.slot);
    }
  }

  /// @brief Takes one pre-sized slot and publishes its id. No heap allocation.
  void occupy(const BookOrder &order) {
    assert(free_head_ != no_slot);
    const auto slot = free_head_;
    free_head_ = free_next_[slot];
    orders_[slot] = {order.order_id, order.priority, order.remaining, order.executed,
                     order.firm, order.session};
    insert_id(order.order_id, slot);
    ++live_slots_;
  }

  /// @brief Copies the mutable fields of a list node into its existing arena slot.
  void refresh(const BookOrder &order) noexcept {
    const auto index = find_id(order.order_id);
    assert(index < ids_.size());
    auto &slot = orders_[ids_[index].slot];
    assert(slot.order_id == order.order_id);
    assert(slot.firm == order.firm && slot.session == order.session);
    slot.priority = order.priority;
    slot.remaining = order.remaining;
    slot.executed = order.executed;
  }

  /// @brief Returns a slot to the free list and leaves a tombstone for later probes.
  void release(std::uint64_t order_id) {
    const auto index = find_id(order_id);
    assert(index < ids_.size());
    const auto slot = ids_[index].slot;
    orders_[slot] = {};
    free_next_[slot] = free_head_;
    free_head_ = slot;
    ids_[index] = {null_order_id, no_slot, no_slot};
    --live_slots_;
    ++tombstones_;
    if (live_slots_ + tombstones_ > ids_.size() / 2)
      compact_ids();
  }

  /// @brief Checks the arena, free list and id table against the list book†.
  void audit_arena() const {
    assert(live_slots_ == by_id_.size());
    for (const auto &[id, live] : by_id_) {
      const BookOrder &order = *live.position;
      assert(order.order_id == id);
      const auto index = find_id(id);
      assert(index < ids_.size());
      const auto &entry = ids_[index];
      assert(entry.level == no_slot);
      const auto &slot = orders_[entry.slot];
      assert(slot.order_id == id && slot.priority == order.priority &&
             slot.remaining == order.remaining && slot.executed == order.executed &&
             slot.firm == order.firm && slot.session == order.session);
    }
    std::size_t occupied = 0;
    for (const auto &entry : ids_) {
      if (entry.order_id == 0 || entry.order_id == null_order_id)
        continue;
      ++occupied;
      assert(by_id_.find(entry.order_id) != by_id_.end());
    }
    assert(occupied == live_slots_);
    std::size_t free_count = 0;
    for (auto cursor = free_head_; cursor != no_slot; cursor = free_next_[cursor]) {
      ++free_count;
      assert(free_count <= orders_.size());
    }
    assert(free_count + live_slots_ == orders_.size());
  }

  Allocator allocator_;
  std::vector<std::uint32_t> instruments_;
  std::vector<SessionOrders> session_orders_;
  MatchLimits limits_;
  Levels levels_;
  Index by_id_;
  std::vector<OrderSlot, SlotAllocator> orders_; ///< Pre-sized resting-order† slots, one extra for a staged insert.
  std::vector<std::uint32_t, FreeAllocator> free_next_;
  std::uint32_t free_head_{no_slot};
  std::size_t live_slots_{};
  std::size_t tombstones_{};
  std::vector<IdEntry, IdAllocator> ids_; ///< Open-addressed exchange ID† index. Half the slots stay empty.
  std::uint64_t next_id_{1};
  std::uint64_t next_priority_{1};
};

} // namespace compute_trade
