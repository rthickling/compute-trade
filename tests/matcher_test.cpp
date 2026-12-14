/// @file
/// @brief Direct matcher† tests for capacity, booking and allocation rollback.

#include "compute_trade/matcher.hpp"

#include <algorithm>
#include <cstddef>
#include <vector>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

namespace {
using namespace compute_trade;

// Identical low bytes catch accidental truncation of a maker's† 16-bit owner.
constexpr FirmID firm = 1;
constexpr FirmID other_firm = 257;

/// @brief Fails the case with the original assertion line and expression.
#define CHECK(condition)                                                        \
  do {                                                                          \
    if (!(condition))                                                           \
      throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #condition); \
  } while (false)

/// @brief Builds a standard limit-order† command for the fixture.
MatchCommand make_order(SessionIndex session, Side side, std::int64_t price,
                        std::uint64_t quantity) {
  return {.kind = CommandKind::New, .session = session, .firm = firm,
      .instrument = 1, .side = side,
      .price = price, .quantity = quantity};
}

/// @brief Executes a command expected to succeed and returns its exchange ID†.
template <class Book>
std::uint64_t execute(Book &book, MatchPlan &plan, const MatchCommand &order) {
  book.prepare(order, plan);
  CHECK(plan.rejection.empty());
  book.commit(plan);
  return plan.result.order_id;
}

/// @brief Verifies that exceeding the maker†-fill† limit leaves the entire book† intact.
void rejecting_an_oversized_sweep_avoids_partial_execution() {
  Matcher book({1}, 2, {.matching_max_fills = 1});
  auto plan = book.make_plan();
  const auto first = execute(book, plan, make_order(0, Side::Sell, 100, 1));
  const auto second = execute(book, plan, make_order(0, Side::Sell, 100, 1));

  book.prepare(make_order(1, Side::Buy, 100, 2), plan);
  CHECK(plan.rejection == "sweep_capacity");
  CHECK(plan.fills.empty() && plan.changes.empty());
  book.commit(plan);
  const auto unchanged = book.snapshot();
  CHECK(unchanged.size() == 2);
  CHECK(unchanged[0].order_id == first && unchanged[1].order_id == second);
  CHECK(execute(book, plan, make_order(1, Side::Buy, 100, 1)) == second + 1);
  CHECK(plan.fills[0].maker.order_id == first);
}

/// @brief Checks ordered maker†/taker† records, execution quantities and leaves† within a sweep†.
void fills_keep_each_execution_quantity_and_party() {
  Matcher book({2}, 3, {});
  auto plan = book.make_plan();
  auto first_order = make_order(0, Side::Sell, 100, 1);
  first_order.instrument = 2;
  auto second_order = make_order(1, Side::Sell, 101, 4);
  second_order.instrument = 2;
  second_order.firm = other_firm;
  const auto first = execute(book, plan, first_order);
  const auto second = execute(book, plan, second_order);

  auto crossing = make_order(2, Side::Buy, 105, 3);
  crossing.instrument = 2;
  const auto taker = execute(book, plan, crossing);
  CHECK(plan.fills.size() == 2);
  for (const auto &fill : plan.fills) {
    CHECK(fill.instrument == 2);
    CHECK(fill.maker_side == Side::Sell && fill.taker_side == Side::Buy);
    CHECK(fill.taker.session == 2 && fill.taker.firm == firm);
    CHECK(fill.taker.order_id == taker);
  }
  const auto &early = plan.fills[0];
  CHECK(early.price == 100 && early.quantity == 1);
  CHECK(early.maker.order_id == first && early.maker.remaining == 0);
  CHECK(early.maker.session == 0 && early.maker.firm == firm);
  CHECK(early.taker.remaining == 2);

  const auto &late = plan.fills[1];
  CHECK(late.price == 101 && late.quantity == 2);
  CHECK(late.maker.order_id == second && late.maker.remaining == 2);
  CHECK(late.maker.session == 1 && late.maker.firm == other_firm);
  CHECK(late.taker.remaining == 0);

  CHECK(plan.changes.size() == 2);
  CHECK(plan.changes[0].kind == BookChangeKind::Remove);
  CHECK(plan.changes[0].order.order_id == first && plan.changes[0].order.remaining == 0);
  CHECK(plan.changes[1].kind == BookChangeKind::Modify);
  CHECK(plan.changes[1].order.order_id == second && plan.changes[1].order.remaining == 2);
  const auto resting = book.snapshot();
  CHECK(resting.size() == 1 && resting[0].executed == 2 && resting[0].remaining == 2);
  CHECK(resting[0].priority == plan.changes[1].order.priority);

  MatchCommand amend{.kind = CommandKind::Replace, .session = 1, .firm = other_firm,
      .instrument = 2, .side = Side::Sell,
      .price = 103, .quantity = 2, .order_id = second};
  book.prepare(amend, plan);
  CHECK(plan.rejection == "invalid_amendment");
  amend.quantity = 3;
  CHECK(execute(book, plan, amend) == second);
  const auto moved = book.snapshot();
  CHECK(moved.size() == 1 && moved[0].executed == 2 && moved[0].remaining == 1);
  CHECK(moved[0].price == 103 && moved[0].priority > resting[0].priority);
}

/// @brief Verifies admission using capacity that this same sweep† releases.
void a_cross_reuses_capacity_from_removed_makers() {
  Matcher book({1}, 2,
               {.live_orders_total = 1, .live_orders_per_session = 1,
                .active_prices = 1, .matching_max_fills = 1});
  auto plan = book.make_plan();
  const auto maker = execute(book, plan, make_order(0, Side::Sell, 100, 1));

  book.prepare(make_order(0, Side::Buy, 101, 2), plan);
  CHECK(plan.rejection.empty());
  CHECK(plan.reservations_released == 1 && plan.needs_reservation);
  CHECK(plan.changes.size() == 2);
  CHECK(book.snapshot()[0].order_id == maker);

  book.commit(plan);
  const auto orders = book.snapshot();
  CHECK(orders.size() == 1 && orders[0].remaining == 1);
  CHECK(orders[0].order_id != maker && orders[0].side == Side::Buy);

  book.prepare({.kind = CommandKind::Disconnect, .session = 0}, plan);
  CHECK(plan.changes.size() == 1);
  CHECK(plan.changes[0].order.order_id == orders[0].order_id);
  book.commit(plan);
  CHECK(book.snapshot().empty());
}

/// @brief Verifies that reprice keeps the original ID, owner and notice reservation†.
void a_reprice_uses_the_origin_reservation() {
  Matcher book({1}, 2, {.active_prices = 1});
  auto plan = book.make_plan();
  const auto maker = execute(book, plan, make_order(0, Side::Sell, 100, 1));
  MatchCommand amend{.kind = CommandKind::Replace, .session = 1, .firm = other_firm,
      .instrument = 1, .side = Side::Sell,
      .price = 101, .quantity = 1, .order_id = maker};
  book.prepare(amend, plan);
  CHECK(plan.rejection == "wrong_owner");
  CHECK(book.snapshot()[0].price == 100);

  amend.firm = firm;
  CHECK(execute(book, plan, amend) == maker);
  CHECK(plan.reservations_released == 0 && !plan.needs_reservation);
  CHECK(plan.result.priority == 2 && plan.result.session == 0);
  CHECK(book.snapshot()[0].price == 101);

  MatchCommand disconnect;
  disconnect.kind = CommandKind::Disconnect;
  disconnect.session = 1;
  book.prepare(disconnect, plan);
  CHECK(plan.changes.empty());
  disconnect.session = 0;
  book.prepare(disconnect, plan);
  CHECK(plan.changes.size() == 1 && plan.changes[0].order.order_id == maker);
  book.commit(plan);
  CHECK(book.snapshot().empty());
}

/// @brief Checks disconnect ordering and scope after fills† and amendments†.
void disconnect_keeps_origin_id_order_after_fills_and_amendments() {
  Matcher book({1}, 2, {});
  auto plan = book.make_plan();
  const auto first = execute(book, plan, make_order(0, Side::Sell, 105, 1));
  const auto other = execute(book, plan, make_order(1, Side::Sell, 105, 1));
  const auto cancelled = execute(book, plan, make_order(0, Side::Sell, 103, 1));
  const auto filled = execute(book, plan, make_order(0, Side::Sell, 100, 1));
  const auto last = execute(book, plan, make_order(0, Side::Sell, 104, 1));
  const auto other_at_last_price =
      execute(book, plan, make_order(1, Side::Sell, 104, 1));

  execute(book, plan,
          {.kind = CommandKind::Cancel, .session = 1, .firm = firm,
              .instrument = 1, .side = Side::Sell,
              .price = 103, .quantity = 0, .order_id = cancelled});
  execute(book, plan, make_order(1, Side::Buy, 100, 1));
  CHECK(plan.fills.size() == 1 && plan.fills[0].maker.order_id == filled);
  execute(book, plan, {.kind = CommandKind::Replace, .session = 1, .firm = firm,
      .instrument = 1, .side = Side::Sell,
      .price = 110, .quantity = 1, .order_id = first});

  const MatchCommand disconnect{.kind = CommandKind::Disconnect, .session = 0};
  for (int attempt = 0; attempt < 2; ++attempt) {
    book.prepare(disconnect, plan);
    CHECK(plan.changes.size() == 2 && plan.reservations_released == 2);
    CHECK(plan.changes[0].order.order_id == first);
    CHECK(plan.changes[0].order.price == 110);
    CHECK(plan.changes[1].order.order_id == last);
    CHECK(plan.changes[1].order.price == 104);
  }
  book.commit(plan);
  const auto remaining = book.snapshot();
  CHECK(remaining.size() == 2);
  CHECK(remaining[0].order_id == other_at_last_price);
  CHECK(remaining[1].order_id == other);

  book.prepare(disconnect, plan);
  CHECK(plan.changes.empty());
  const auto reentered = execute(book, plan, make_order(0, Side::Sell, 106, 1));
  book.prepare(disconnect, plan);
  CHECK(plan.changes.size() == 1 && plan.changes[0].order.order_id == reentered);
  book.commit(plan);
  CHECK(book.snapshot().size() == 2);
}

/// @brief Observes node allocation sizes and optionally injects allocation failure.
struct AllocationBudget {
  std::optional<std::size_t> remaining;
  std::size_t last_request_bytes{};
};

/// @brief Rebindable allocator that can fail selected staged allocations.
template <class T> struct TestAllocator {
  using value_type = T;
  AllocationBudget *budget;
  /// @brief Binds this allocator to the test's shared allocation budget.
  explicit TestAllocator(AllocationBudget &allocation_budget)
      : budget(&allocation_budget) {}
  /// @brief Shares the budget when rebinding to a different node type.
  template <class U>
  TestAllocator(const TestAllocator<U> &other) : budget(other.budget) {}
  /// @brief Tests whether both allocators refer to the same injection budget.
  template <class U>
  bool operator==(const TestAllocator<U> &other) const {
    return budget == other.budget;
  }
  /// @brief Uses the standard allocator after consuming one unit of any active test budget.
  T *allocate(std::size_t count) {
    if (auto &remaining = budget->remaining; remaining) {
      if (*remaining == 0)
        throw std::bad_alloc();
      --*remaining;
    }
    budget->last_request_bytes = count * sizeof(T);
    return std::allocator<T>{}.allocate(count);
  }
  /// @brief Frees storage using the standard allocator for this node type.
  void deallocate(T *pointer, std::size_t count) noexcept {
    std::allocator<T>{}.deallocate(pointer, count);
  }
};

/// @brief Observe the STL's actual rebound allocation, including its FIFO† links.
/// A payload-only sizeof check cannot catch a change to the list node overhead.
void resting_order_node_fits_one_simplx_slot() {
  AllocationBudget observed;
  std::list<BookOrder, TestAllocator<BookOrder>> orders{TestAllocator<BookOrder>{observed}};
  orders.emplace_back();
  CHECK(observed.last_request_bytes == cache_line_bytes);
}



/// @brief Checks that partial fills† update the maker's† executed and remaining units in place.
void partial_fill_changes_remaining_and_executed_only() {
  Matcher book({1}, 2, {});
  auto plan = book.make_plan();
  const auto id = execute(book, plan, make_order(0, Side::Sell, 100, 10));
  const auto before = book.snapshot()[0];
  CHECK(before.order_id == id && before.remaining == 10 && before.executed == 0);

  execute(book, plan, make_order(1, Side::Buy, 100, 4));
  CHECK(plan.changes.size() == 1);
  CHECK(plan.changes[0].kind == BookChangeKind::Modify);
  const auto &change = plan.changes[0].order;
  CHECK(change.order_id == id && change.remaining == 6);
  CHECK(change.price == before.price && change.priority == before.priority);
  CHECK(change.firm == before.firm && change.session == before.session);
  CHECK(change.instrument == before.instrument && change.side == before.side);

  const auto filled = book.snapshot()[0];
  CHECK(filled.order_id == id && filled.remaining == 6 && filled.executed == 4);
  CHECK(filled.price == before.price && filled.priority == before.priority);
  CHECK(filled.firm == before.firm && filled.session == before.session);
  CHECK(filled.instrument == before.instrument && filled.side == before.side);

  // A smaller total quantity keeps the same priority and the executions already done.
  MatchCommand reduce{.kind = CommandKind::Replace, .session = 0, .firm = firm,
      .instrument = 1, .side = Side::Sell,
      .price = 100, .quantity = 5, .order_id = id};
  CHECK(execute(book, plan, reduce) == id);
  const auto reduced = book.snapshot()[0];
  CHECK(reduced.remaining == 1 && reduced.executed == 4);
  CHECK(reduced.priority == before.priority && reduced.price == before.price);
  CHECK(reduced.firm == before.firm && reduced.session == before.session);
}

/// @brief Exercises the arena across a partial fill, both replace paths, cancel, and churn.
/// @details Debug commits check that every resting order matches its arena slot and id-table entry.
void arena_tracks_resting_orders_through_book_changes() {
  Matcher book({1}, 1, {.live_orders_total = 4});
  auto plan = book.make_plan();
  const auto id = execute(book, plan, make_order(0, Side::Sell, 100, 2));
  execute(book, plan, make_order(0, Side::Buy, 100, 1));
  CHECK(book.snapshot()[0].remaining == 1 && book.snapshot()[0].executed == 1);

  MatchCommand keep{.kind = CommandKind::Replace, .session = 0, .firm = firm,
      .instrument = 1, .side = Side::Sell,
      .price = 100, .quantity = 2, .order_id = id};
  CHECK(execute(book, plan, keep) == id);
  CHECK(book.snapshot()[0].priority == 1 && book.snapshot()[0].remaining == 1);

  MatchCommand reprice{.kind = CommandKind::Replace, .session = 0, .firm = firm,
      .instrument = 1, .side = Side::Sell,
      .price = 101, .quantity = 2, .order_id = id};
  CHECK(execute(book, plan, reprice) == id);
  CHECK(book.snapshot()[0].price == 101 && book.snapshot()[0].priority != 1);

  for (int step = 0; step < 8; ++step) {
    const auto extra = execute(book, plan, make_order(0, Side::Sell, 101, 1));
    MatchCommand cancel{.kind = CommandKind::Cancel, .session = 0, .firm = firm,
        .instrument = 1, .side = Side::Sell, .order_id = extra};
    execute(book, plan, cancel);
  }
  book.prepare({.kind = CommandKind::Disconnect, .session = 0}, plan);
  CHECK(plan.rejection.empty());
  book.commit(plan);
  CHECK(book.snapshot().empty());
}

/// @brief A crossing rest, a full take, and an id-table rebuild commit without allocating.
void crossing_rest_commits_without_allocation() {
  // Price directories, the arena, both id tables and the session chain are preallocated.
  AllocationBudget budget;
  Matcher<TestAllocator<std::byte>> book({1}, 2, {},
                                         TestAllocator<std::byte>{budget});
  auto plan = book.make_plan();
  const auto maker = execute(book, plan, make_order(0, Side::Sell, 100, 1));
  auto place = make_order(1, Side::Buy, 100, 2);
  book.prepare(place, plan);
  CHECK(plan.reservations_released == 1 && plan.needs_reservation);
  budget.remaining = 0;
  book.commit(plan);
  budget.remaining.reset();
  const auto rested = book.snapshot();
  CHECK(rested.size() == 1 && rested[0].order_id == maker + 1);
  CHECK(rested[0].remaining == 1 && rested[0].side == Side::Buy);
  book.prepare({.kind = CommandKind::Disconnect, .session = 0}, plan);
  CHECK(plan.changes.empty());
  book.prepare({.kind = CommandKind::Disconnect, .session = 1}, plan);
  CHECK(plan.changes.size() == 1 && plan.changes[0].order.order_id == maker + 1);

  book.commit(plan);
  budget.remaining = 0;
  const auto replacement = execute(book, plan, make_order(0, Side::Sell, 100, 1));
  execute(book, plan, make_order(1, Side::Buy, 100, 1));
  CHECK(book.snapshot().empty());
  const auto again = execute(book, plan, make_order(0, Side::Sell, 101, 1));
  CHECK(again == replacement + 2);
  CHECK(book.snapshot().size() == 1);

  // live_orders_total 4 sizes the id table to 16. forget_id rebuilds once inserted
  // ids outnumber half that table. The next commit removes two makers†. The first
  // removal rebuilds after that order is already unlinked; the second still runs.
  constexpr std::size_t live_cap = 4;
  AllocationBudget rebuild_budget;
  Matcher<TestAllocator<std::byte>> rebuilding(
      {1}, 2, {.live_orders_total = live_cap}, TestAllocator<std::byte>{rebuild_budget});
  auto rebuild_plan = rebuilding.make_plan();
  const auto table = decltype(rebuilding)::id_table_size(live_cap);
  CHECK(table == 16);
  rebuild_budget.remaining = 0;
  std::vector<std::uint64_t> resting;
  const auto inserts = table / 2 + 1;
  for (std::size_t n = 0; n < inserts; ++n) {
    if (resting.size() == live_cap) {
      execute(rebuilding, rebuild_plan,
              {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
               .instrument = 1, .side = Side::Sell, .order_id = resting.front()});
      resting.erase(resting.begin());
    }
    resting.push_back(execute(rebuilding, rebuild_plan, make_order(0, Side::Sell, 100, 1)));
  }
  CHECK(resting.size() == live_cap);
  auto sweep = make_order(1, Side::Buy, 100, 2);
  rebuilding.prepare(sweep, rebuild_plan);
  CHECK(rebuild_plan.rejection.empty());
  CHECK(rebuild_plan.result.remaining == 0);
  CHECK(rebuild_plan.changes.size() == 2);
  CHECK(rebuild_plan.changes[0].kind == BookChangeKind::Remove &&
        rebuild_plan.changes[0].order.order_id == resting[0]);
  CHECK(rebuild_plan.changes[1].kind == BookChangeKind::Remove &&
        rebuild_plan.changes[1].order.order_id == resting[1]);
  rebuilding.commit(rebuild_plan);
  const auto survived = rebuilding.snapshot();
  CHECK(survived.size() == 2);
  CHECK(survived[0].order_id == resting[2] && survived[1].order_id == resting[3]);
  resting.erase(resting.begin(), resting.begin() + 2);
  while (resting.size() < live_cap)
    resting.push_back(execute(rebuilding, rebuild_plan, make_order(0, Side::Sell, 100, 1)));
  CHECK(rebuilding.snapshot().size() == live_cap);
}

/// @brief Both directory builds must produce the same best-first ladder and FIFO† executions.
void price_directory_edits_at_capacity() {
  Matcher disabled({1}, 1, {.active_prices = 0});
  auto rejected = disabled.make_plan();
  disabled.prepare(make_order(0, Side::Buy, 1, 1), rejected);
  CHECK(rejected.rejection == "active_price_capacity");
  disabled.commit(rejected);
  CHECK(disabled.snapshot().empty());

  constexpr auto high = std::numeric_limits<std::int64_t>::max();
  for (const auto side : {Side::Buy, Side::Sell}) {
    const auto opposite = side == Side::Buy ? Side::Sell : Side::Buy;
    // Mirror the ladder so both sides exercise prices 1 and INT64_MAX.
    const auto price = [side](std::int64_t rank) {
      return side == Side::Sell ? rank : high - (rank - 1);
    };
    AllocationBudget budget;
    Matcher<TestAllocator<std::byte>> book(
        {1}, 2, {.live_orders_total = 8, .active_prices = 4}, TestAllocator<std::byte>{budget});
    auto plan = book.make_plan();
    budget.remaining = 0;
    const auto post = [&](std::int64_t rank) {
      return execute(book, plan, make_order(0, side, price(rank), 2));
    };
    const auto cancel = [&](std::uint64_t id) {
      execute(book, plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
                           .instrument = 1, .side = side, .order_id = id});
    };
    const auto reprice = [&](std::uint64_t id, std::int64_t rank) {
      execute(book, plan, {.kind = CommandKind::Replace, .session = 0, .firm = firm,
                           .instrument = 1, .side = side, .price = price(rank),
                           .quantity = 2, .order_id = id});
    };
    const auto check_order = [&](std::initializer_list<std::uint64_t> expected) {
      const auto orders = book.snapshot();
      CHECK(orders.size() == expected.size());
      CHECK(std::ranges::equal(orders, expected, std::ranges::equal_to{}, &BookOrder::order_id));
    };

    const auto middle = post(10);
    const auto worst = post(high);
    const auto best = post(1);
    const auto interior = post(20);
    check_order({best, middle, interior, worst});
    book.prepare(make_order(0, side, price(30), 2), plan);
    CHECK(plan.rejection == "active_price_capacity");
    book.commit(plan);
    check_order({best, middle, interior, worst});

    // Moving the only order at a price frees a level and can shift the saved position.
    reprice(best, 30);
    check_order({middle, interior, best, worst});
    reprice(best, 1);
    const auto joined = post(10);
    check_order({best, middle, joined, interior, worst});
    cancel(interior);
    cancel(worst);
    cancel(best);
    check_order({middle, joined});

    const auto last = post(high);
    const auto first = post(1);
    reprice(last, 10);
    check_order({first, middle, joined, last});
    execute(book, plan, make_order(1, opposite, price(10), 7));
    const std::uint64_t makers[]{first, middle, joined, last};
    CHECK(plan.fills.size() == 4 && plan.changes.size() == 4);
    for (std::size_t i = 0; i < 4; ++i) {
      const auto &fill = plan.fills[i];
      CHECK(fill.maker.order_id == makers[i] && fill.taker.order_id == plan.result.order_id);
      CHECK(fill.price == price(i == 0 ? 1 : 10));
      CHECK(fill.quantity == (i == 3 ? 1u : 2u));
      const auto &change = plan.changes[i];
      CHECK(change.order.order_id == makers[i] && change.order.price == fill.price);
      CHECK(change.kind == (i == 3 ? BookChangeKind::Modify : BookChangeKind::Remove));
      CHECK(change.order.remaining == (i == 3 ? 1u : 0u));
    }
    check_order({last});
    const auto survivor = book.snapshot().front();
    CHECK(survivor.price == price(10) && survivor.remaining == 1 && survivor.executed == 1);
    cancel(last);
    CHECK(book.snapshot().empty());
  }
}

/// @brief Snapshot, head and middle cancel, partial fill and a same-price tail replace.
void side_ring_keeps_price_time_order() {
  Matcher book({1}, 1, {});
  auto plan = book.make_plan();
  const auto bid_low = execute(book, plan, make_order(0, Side::Buy, 90, 1));
  const auto bid_high = execute(book, plan, make_order(0, Side::Buy, 95, 1));
  const auto ask_a = execute(book, plan, make_order(0, Side::Sell, 100, 2));
  const auto ask_b = execute(book, plan, make_order(0, Side::Sell, 100, 1));
  const auto ask_far = execute(book, plan, make_order(0, Side::Sell, 105, 1));
  const auto rested = book.snapshot();
  CHECK(rested.size() == 5);
  CHECK(rested[0].order_id == bid_high && rested[1].order_id == bid_low);
  CHECK(rested[2].order_id == ask_a && rested[3].order_id == ask_b);
  CHECK(rested[4].order_id == ask_far);

  execute(book, plan, make_order(0, Side::Buy, 100, 1));
  const auto partial = book.snapshot();
  CHECK(partial.size() == 5);
  CHECK(partial[2].order_id == ask_a && partial[2].remaining == 1);
  CHECK(partial[2].executed == 1 && partial[2].priority == rested[2].priority);
  CHECK(partial[3].order_id == ask_b);

  MatchCommand grow{.kind = CommandKind::Replace, .session = 0, .firm = firm,
      .instrument = 1, .side = Side::Sell, .price = 100, .quantity = 3,
      .order_id = ask_a};
  CHECK(execute(book, plan, grow) == ask_a);
  auto moved = book.snapshot();
  CHECK(moved.size() == 5);
  CHECK(moved[2].order_id == ask_b && moved[3].order_id == ask_a);
  CHECK(moved[4].order_id == ask_far);
  CHECK(moved[2].priority < moved[3].priority);
  CHECK(moved[3].remaining == 2 && moved[3].executed == 1);

  execute(book, plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
      .instrument = 1, .side = Side::Sell, .order_id = ask_b});
  moved = book.snapshot();
  CHECK(moved.size() == 4);
  CHECK(moved[2].order_id == ask_a && moved[3].order_id == ask_far);

  execute(book, plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
      .instrument = 1, .side = Side::Sell, .order_id = ask_far});
  const auto tail = book.snapshot();
  CHECK(tail.size() == 3);
  CHECK(tail[0].order_id == bid_high && tail[1].order_id == bid_low);
  CHECK(tail[2].order_id == ask_a);

  Matcher fifo({1}, 1, {});
  auto fifo_plan = fifo.make_plan();
  const auto first = execute(fifo, fifo_plan, make_order(0, Side::Sell, 100, 1));
  const auto second = execute(fifo, fifo_plan, make_order(0, Side::Sell, 100, 1));
  const auto third = execute(fifo, fifo_plan, make_order(0, Side::Sell, 100, 1));
  execute(fifo, fifo_plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
      .instrument = 1, .side = Side::Sell, .order_id = second});
  const auto middle = fifo.snapshot();
  CHECK(middle.size() == 2 && middle[0].order_id == first && middle[1].order_id == third);
  execute(fifo, fifo_plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
      .instrument = 1, .side = Side::Sell, .order_id = first});
  const auto head = fifo.snapshot();
  CHECK(head.size() == 1 && head[0].order_id == third);
}

/// @brief Middle cancels past the compact budget keep the surviving FIFO order.
void bounded_compact_preserves_fifo_across_middle_cancels() {
  Matcher book({1}, 1, {});
  auto plan = book.make_plan();
  constexpr int count = 48;
  std::uint64_t ids[count];
  for (int index = 0; index < count; ++index)
    ids[index] = execute(book, plan, make_order(0, Side::Sell, 100, 1));
  for (int index = 1; index < count; index += 2) {
    execute(book, plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
        .instrument = 1, .side = Side::Sell, .order_id = ids[index]});
  }
  for (int index = 2; index <= 8; index += 2) {
    execute(book, plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
        .instrument = 1, .side = Side::Sell, .order_id = ids[index]});
  }
  const auto left = book.snapshot();
  int expect = 0;
  CHECK(left.size() == 20);
  for (int index = 0; index < count; ++index) {
    if (index % 2 == 1 || (index >= 2 && index <= 8))
      continue;
    CHECK(left[static_cast<std::size_t>(expect)].order_id == ids[index]);
    ++expect;
  }
  CHECK(expect == 20);
}

/// @brief Directory order, shared price capacity, and rejection of a bad instrument list.
void instrument_directory_separates_books_and_rejects_bad_lists() {
  auto rejected = [](auto &&make) {
    try {
      make();
    } catch (const std::invalid_argument &) {
      return true;
    }
    return false;
  };
  CHECK(rejected([] { Matcher book({}, 1, {}); }));
  CHECK(rejected([] { Matcher book({1, 1}, 1, {}); }));
  std::vector<std::uint32_t> too_many(Matcher<>::max_instruments + 1);
  for (std::uint32_t id = 0; id < too_many.size(); ++id)
    too_many[id] = id + 1;
  CHECK(rejected([&] { Matcher book(too_many, 1, {}); }));

  Matcher capped({7, 2}, 1, {.active_prices = 1});
  auto plan = capped.make_plan();
  auto first = make_order(0, Side::Buy, 10, 1);
  first.instrument = 2;
  const auto only = execute(capped, plan, first);
  auto other = make_order(0, Side::Sell, 11, 1);
  other.instrument = 7;
  capped.prepare(other, plan);
  CHECK(plan.rejection == "active_price_capacity");
  CHECK(capped.snapshot().size() == 1 && capped.snapshot()[0].order_id == only);

  Matcher book({7, 2}, 1, {});
  plan = book.make_plan();
  auto bid2 = make_order(0, Side::Buy, 9, 1);
  bid2.instrument = 2;
  auto ask2 = make_order(0, Side::Sell, 11, 1);
  ask2.instrument = 2;
  auto bid7 = make_order(0, Side::Buy, 15, 1);
  bid7.instrument = 7;
  auto ask7 = make_order(0, Side::Sell, 20, 1);
  ask7.instrument = 7;
  const auto id_bid2 = execute(book, plan, bid2);
  const auto id_ask2 = execute(book, plan, ask2);
  const auto id_bid7 = execute(book, plan, bid7);
  const auto id_ask7 = execute(book, plan, ask7);
  const auto ordered = book.snapshot();
  CHECK(ordered.size() == 4);
  CHECK(ordered[0].order_id == id_bid2 && ordered[0].instrument == 2);
  CHECK(ordered[1].order_id == id_ask2 && ordered[1].instrument == 2);
  CHECK(ordered[2].order_id == id_bid7 && ordered[2].instrument == 7);
  CHECK(ordered[3].order_id == id_ask7 && ordered[3].instrument == 7);

  auto foreign = make_order(0, Side::Buy, 20, 1);
  foreign.instrument = 4;
  book.prepare(foreign, plan);
  CHECK(plan.rejection == "unknown_instrument");

  auto cross = make_order(0, Side::Buy, 20, 1);
  cross.instrument = 2;
  const auto taker = execute(book, plan, cross);
  CHECK(plan.fills.size() == 1 && plan.fills[0].instrument == 2);
  CHECK(plan.fills[0].maker.order_id == id_ask2);
  CHECK(taker != id_ask7);
  const auto left = book.snapshot();
  CHECK(left.size() == 3);
  CHECK(left[0].order_id == id_bid2 && left[1].order_id == id_bid7);
  CHECK(left[2].order_id == id_ask7);

  MatchCommand amend{.kind = CommandKind::Replace, .session = 0, .firm = firm,
      .instrument = 7, .side = Side::Buy, .price = 9, .quantity = 1,
      .order_id = id_bid2};
  book.prepare(amend, plan);
  CHECK(plan.rejection == "incompatible_order");
  CHECK(book.snapshot()[0].order_id == id_bid2 && book.snapshot()[0].price == 9);
}

/// @brief Repeated interior cancel-and-repost keeps a full price inside the pre-sized slab.
void churn_reclaims_a_full_price_without_exhausting_the_slab() {
  Matcher book({1}, 1, {.live_orders_total = 8, .active_prices = 2});
  auto plan = book.make_plan();
  constexpr int count = 8;
  std::uint64_t ids[count];
  for (int index = 0; index < count; ++index)
    ids[index] = execute(book, plan, make_order(0, Side::Sell, 100, 1));
  for (int cycle = 0; cycle < 40; ++cycle) {
    const int index = 1 + (cycle % 4);
    execute(book, plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
        .instrument = 1, .side = Side::Sell, .order_id = ids[index]});
    ids[index] = execute(book, plan, make_order(0, Side::Sell, 100, 1));
  }
  for (int cycle = 0; cycle < 16; ++cycle) {
    const auto head = book.snapshot()[0].order_id;
    execute(book, plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
        .instrument = 1, .side = Side::Sell, .order_id = head});
    const auto posted = execute(book, plan, make_order(0, Side::Sell, 100, 1));
    for (auto &id : ids)
      if (id == head)
        id = posted;
  }
  const auto left = book.snapshot();
  CHECK(left.size() == count);
  for (int index = 0; index < count; ++index) {
    bool found = false;
    for (const auto &order : left)
      found = found || order.order_id == ids[index];
    CHECK(found);
  }
}

/// @brief A cancel or cancel-replace† carrying only the Optiq† null order ID is rejected.
/// @details The all-ones exchange order ID† is also the id-table tombstone. The deleted
/// order is planted in that id's first probe bucket, so a lookup would otherwise return
/// the tombstone.
/// @see [Order entry and ownership](../docs/architecture.md#order-entry-and-ownership)
void reserved_order_ids_are_rejected_after_a_deletion() {
  constexpr auto reserved = std::numeric_limits<std::uint64_t>::max();
  // The matcher† sizes this id table to 16 buckets when live_orders_total is 4.
  constexpr std::size_t table = 16;
  const auto mix = [](std::uint64_t id) {
    return static_cast<std::size_t>(id * Matcher<>::id_hash_multiplier);
  };
  const auto bucket = mix(reserved) & (table - 1);

  Matcher book({1}, 1, {.live_orders_total = 4, .active_prices = 4});
  auto plan = book.make_plan();
  std::optional<std::uint64_t> kept;
  bool planted = false;
  for (int attempt = 0; attempt < 128 && !(planted && kept); ++attempt) {
    const auto id = execute(book, plan, make_order(0, Side::Buy, 10, 1));
    const bool collision = (mix(id) & (table - 1)) == bucket;
    if (!collision && !kept) {
      kept = id;
      continue;
    }
    MatchCommand cancel{.kind = CommandKind::Cancel, .session = 0, .firm = firm,
        .instrument = 1, .side = Side::Buy, .order_id = id};
    execute(book, plan, cancel);
    planted = planted || collision;
  }
  CHECK(planted && kept.has_value());

  for (const auto id : {reserved, std::uint64_t{0}}) {
    for (const auto kind : {CommandKind::Cancel, CommandKind::Replace}) {
      MatchCommand request{.kind = kind, .session = 0, .firm = firm,
          .instrument = 1, .side = Side::Buy, .price = 10, .quantity = 1,
          .order_id = id};
      book.prepare(request, plan);
      CHECK(plan.rejection == "unknown_order");
      CHECK(plan.changes.empty() && plan.fills.empty());
      book.commit(plan);
    }
  }
  const auto snapshot = book.snapshot();
  CHECK(snapshot.size() == 1 && snapshot[0].order_id == *kept);
}

/// @brief A head cancel must not hide an older interior hole† from a later cancel.
/// @details Removing the head clears the hole† cursor† while the interior hole† remains.
/// The later cancel must not place that cursor† past the hole†. The debug audit rejects
/// that cursor†, and compaction then undercounts the dead entries.
/// @see [Matcher memory layout](../docs/architecture.md#matcher-memory-layout)
void head_cancel_keeps_an_interior_hole() {
  Matcher book({1}, 1, {});
  auto plan = book.make_plan();
  const auto cancel = [&](std::uint64_t id) {
    execute(book, plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
        .instrument = 1, .side = Side::Sell, .order_id = id});
  };
  const auto rest = [&] {
    return execute(book, plan, make_order(0, Side::Sell, 100, 1));
  };
  const auto first = rest();
  const auto second = rest();
  const auto third = rest();
  const auto fourth = rest();
  const auto fifth = rest();
  cancel(third);
  cancel(first);
  // Fifth stays at the tail, so fourth's hole† is not trimmed away.
  cancel(fourth);
  const auto left = book.snapshot();
  CHECK(left.size() == 2);
  CHECK(left[0].order_id == second && left[1].order_id == fifth);

  const auto posted = rest();
  cancel(second);
  const auto order = book.snapshot();
  CHECK(order.size() == 2);
  CHECK(order[0].order_id == fifth && order[1].order_id == posted);
  cancel(fifth);
  cancel(posted);
  CHECK(book.snapshot().empty());

  // Enough holes† that the later cancel compacts. The earlier hole† must still be counted.
  Matcher crowded({1}, 1, {});
  plan = crowded.make_plan();
  const auto cancel_crowded = [&](std::uint64_t id) {
    execute(crowded, plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
        .instrument = 1, .side = Side::Sell, .order_id = id});
  };
  const auto rest_crowded = [&] {
    return execute(crowded, plan, make_order(0, Side::Sell, 100, 1));
  };
  const auto lead = rest_crowded();
  const auto kept = rest_crowded();
  const auto early_hole = rest_crowded();
  const auto middle = rest_crowded();
  const auto later_hole = rest_crowded();
  const auto tail = rest_crowded();
  cancel_crowded(early_hole);
  cancel_crowded(later_hole);
  cancel_crowded(lead);
  cancel_crowded(middle);
  const auto crowded_left = crowded.snapshot();
  CHECK(crowded_left.size() == 2);
  CHECK(crowded_left[0].order_id == kept && crowded_left[1].order_id == tail);
  cancel_crowded(kept);
  cancel_crowded(tail);
  CHECK(crowded.snapshot().empty());
}

/// @brief A full price reuses the index freed by a head take for the next append.
/// @details The level span starts with room for four orders. Taking the head and
/// reposting must keep FIFO† order after the run wraps. An interior hole† is then
/// recorded on that wrapped run.
/// @see [Matcher memory layout](../docs/architecture.md#matcher-memory-layout)
void full_price_reuses_the_consumed_head() {
  Matcher book({1}, 2, {});
  auto plan = book.make_plan();
  const auto rest = [&] {
    return execute(book, plan, make_order(0, Side::Sell, 100, 1));
  };
  const auto cancel = [&](std::uint64_t id) {
    execute(book, plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
        .instrument = 1, .side = Side::Sell, .order_id = id});
  };
  std::vector<std::uint64_t> live;
  for (int index = 0; index < 4; ++index)
    live.push_back(rest());
  // Two freed prefix indices, then two appends into them.
  cancel(live[0]);
  cancel(live[1]);
  live.erase(live.begin(), live.begin() + 2);
  live.push_back(rest());
  live.push_back(rest());
  auto snap = book.snapshot();
  CHECK(snap.size() == live.size());
  for (std::size_t index = 0; index < live.size(); ++index)
    CHECK(snap[index].order_id == live[index]);

  for (int turn = 0; turn < 6; ++turn) {
    cancel(live.front());
    live.erase(live.begin());
    live.push_back(rest());
    snap = book.snapshot();
    CHECK(snap.size() == live.size());
    for (std::size_t index = 0; index < live.size(); ++index)
      CHECK(snap[index].order_id == live[index]);
  }

  auto sweep = make_order(1, Side::Buy, 100, 2);
  book.prepare(sweep, plan);
  CHECK(plan.rejection.empty());
  CHECK(plan.fills.size() == 2);
  CHECK(plan.fills[0].maker.order_id == live[0]);
  CHECK(plan.fills[1].maker.order_id == live[1]);
  book.commit(plan);
  live.erase(live.begin(), live.begin() + 2);
  snap = book.snapshot();
  CHECK(snap.size() == 2);
  CHECK(snap[0].order_id == live[0] && snap[1].order_id == live[1]);

  // Refill the span, wrap it again, then cancel an interior order.
  while (live.size() < 4)
    live.push_back(rest());
  cancel(live.front());
  live.erase(live.begin());
  live.push_back(rest());
  const auto interior = live[1];
  cancel(interior);
  live.erase(live.begin() + 1);
  snap = book.snapshot();
  CHECK(snap.size() == live.size());
  for (std::size_t index = 0; index < live.size(); ++index)
    CHECK(snap[index].order_id == live[index]);
}

/// @brief Removing the best price keeps the other prices in order after the ring head wraps.
/// @details The ring has one spare index. Taking the best ask and posting a new worst ask,
/// more times than that length, walks the head around the ring. An interior price near the
/// head and one near the tail are removed as well.
/// @see [Matcher memory layout](../docs/architecture.md#matcher-memory-layout)
void removing_the_best_price_keeps_ring_order() {
  constexpr int depth = 8;
  Matcher book({1}, 2, {.live_orders_total = 64, .active_prices = 16});
  auto plan = book.make_plan();
  const auto ask_prices = [&] {
    std::vector<std::int64_t> prices;
    for (const auto &order : book.snapshot())
      if (order.side == Side::Sell)
        prices.push_back(order.price);
    return prices;
  };
  for (int index = 0; index < depth; ++index)
    execute(book, plan, make_order(0, Side::Sell, 100 + index, 1));
  std::int64_t worse = 100 + depth;
  for (int turn = 0; turn < 24; ++turn) {
    const auto before = ask_prices();
    CHECK(before.size() == static_cast<std::size_t>(depth));
    auto take = make_order(1, Side::Buy, before.front(), 1);
    execute(book, plan, take);
    auto after = ask_prices();
    CHECK(after.size() == before.size() - 1);
    for (std::size_t index = 0; index < after.size(); ++index)
      CHECK(after[index] == before[index + 1]);
    execute(book, plan, make_order(0, Side::Sell, worse, 1));
    after = ask_prices();
    CHECK(after.front() == before[1]);
    CHECK(after.back() == worse);
    ++worse;
  }

  const auto cancel_price = [&](std::int64_t price) {
    const auto orders = book.snapshot();
    std::uint64_t id = 0;
    for (const auto &order : orders)
      if (order.side == Side::Sell && order.price == price)
        id = order.order_id;
    CHECK(id != 0);
    execute(book, plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
        .instrument = 1, .side = Side::Sell, .order_id = id});
  };
  auto prices = ask_prices();
  const auto near_head = prices[1];
  const auto near_tail = prices[prices.size() - 2];
  cancel_price(near_head);
  prices.erase(prices.begin() + 1);
  auto left = ask_prices();
  CHECK(left == prices);
  cancel_price(near_tail);
  prices.erase(prices.end() - 2);
  left = ask_prices();
  CHECK(left == prices);

  execute(book, plan, make_order(0, Side::Buy, 90, 1));
  const auto bid_mid = execute(book, plan, make_order(0, Side::Buy, 80, 1));
  const auto bid_low = execute(book, plan, make_order(0, Side::Buy, 70, 1));
  execute(book, plan, make_order(1, Side::Sell, 90, 1));
  const auto bids = book.snapshot();
  std::vector<std::uint64_t> bid_ids;
  for (const auto &order : bids)
    if (order.side == Side::Buy)
      bid_ids.push_back(order.order_id);
  CHECK(bid_ids.size() == 2);
  CHECK(bid_ids[0] == bid_mid && bid_ids[1] == bid_low);
}

/// @brief A resting order reuses the price position found while it was prepared.
/// @details The ladder has gaps, so a price just before the worst ask is a new level.
/// Replacing the last order at a price drops that level and inserts at the located
/// position, including when that position has to move.
/// @see [Matcher memory layout](../docs/architecture.md#matcher-memory-layout)
void located_price_is_reused_on_insertion() {
  Matcher book({1}, 2, {});
  auto plan = book.make_plan();
  struct Row {
    std::int64_t price;
    std::uint64_t id;
  };
  std::vector<Row> sells;
  const auto check_sells = [&] {
    std::vector<Row> got;
    for (const auto &order : book.snapshot())
      if (order.side == Side::Sell)
        got.push_back({order.price, order.order_id});
    CHECK(got.size() == sells.size());
    for (std::size_t index = 0; index < got.size(); ++index) {
      CHECK(got[index].price == sells[index].price);
      CHECK(got[index].id == sells[index].id);
    }
  };
  const auto insert_sell = [&](std::int64_t price, std::uint64_t id) {
    const auto at = std::find_if(sells.begin(), sells.end(), [&](const Row &row) {
      return row.price > price;
    });
    sells.insert(at, {price, id});
  };

  for (std::int64_t price = 100; price <= 250; price += 10) {
    const auto id = execute(book, plan, make_order(0, Side::Sell, price, 1));
    sells.push_back({price, id});
  }
  const auto worst = execute(book, plan, make_order(0, Side::Sell, 260, 1));
  insert_sell(260, worst);
  check_sells();
  execute(book, plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
      .instrument = 1, .side = Side::Sell, .order_id = worst});
  sells.pop_back();
  check_sells();

  const auto before_worst = execute(book, plan, make_order(0, Side::Sell, 245, 1));
  insert_sell(245, before_worst);
  const auto best = execute(book, plan, make_order(0, Side::Sell, 90, 1));
  insert_sell(90, best);
  const auto joined = execute(book, plan, make_order(0, Side::Sell, 120, 1));
  insert_sell(120, joined);
  check_sells();

  execute(book, plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
      .instrument = 1, .side = Side::Sell, .order_id = before_worst});
  sells.erase(std::find_if(sells.begin(), sells.end(), [&](const Row &row) {
    return row.id == before_worst;
  }));
  check_sells();

  const auto reprice = [&](std::uint64_t id, std::int64_t price, std::uint64_t quantity) {
    execute(book, plan, {.kind = CommandKind::Replace, .session = 0, .firm = firm,
        .instrument = 1, .side = Side::Sell, .price = price, .quantity = quantity,
        .order_id = id});
    sells.erase(std::find_if(sells.begin(), sells.end(), [&](const Row &row) {
      return row.id == id;
    }));
    insert_sell(price, id);
    check_sells();
  };
  const auto at_price = [&](std::int64_t price) {
    for (const auto &row : sells)
      if (row.price == price)
        return row.id;
    CHECK(false);
    return std::uint64_t{0};
  };

  reprice(at_price(100), 115, 1);
  reprice(at_price(250), 80, 1);
  reprice(at_price(110), 110, 2);
  for (const auto &order : book.snapshot())
    if (order.order_id == at_price(110))
      CHECK(order.remaining == 2 && order.executed == 0);

  const auto second_130 = execute(book, plan, make_order(0, Side::Sell, 130, 1));
  insert_sell(130, second_130);
  check_sells();
  reprice(at_price(130), 135, 1);
  reprice(at_price(110), 120, 1);

  // Bids stay below the best ask, so each one rests.
  const auto bid_40 = execute(book, plan, make_order(0, Side::Buy, 40, 1));
  const auto bid_30 = execute(book, plan, make_order(0, Side::Buy, 30, 1));
  const auto bid_20 = execute(book, plan, make_order(0, Side::Buy, 20, 1));
  const auto bid_10 = execute(book, plan, make_order(0, Side::Buy, 10, 1));
  const auto bid_15 = execute(book, plan, make_order(0, Side::Buy, 15, 1));
  const auto bid_70 = execute(book, plan, make_order(0, Side::Buy, 70, 1));
  std::vector<std::uint64_t> bids;
  for (const auto &order : book.snapshot())
    if (order.side == Side::Buy)
      bids.push_back(order.order_id);
  CHECK(bids.size() == 6);
  CHECK(bids[0] == bid_70 && bids[1] == bid_40 && bids[2] == bid_30);
  CHECK(bids[3] == bid_20 && bids[4] == bid_15 && bids[5] == bid_10);
}

/// @brief Cancelling the newest order in a wrapped FIFO† retreats the tail.
/// @details The span starts with room for four. Two head removals and two appends
/// leave the tail inside the consumed prefix. Cancelling the newest order retreats
/// that tail, then one more retreat crosses back to the last index of the span.
/// An interior order is still removed afterwards.
/// @see [Matcher memory layout](../docs/architecture.md#matcher-memory-layout)
void cancelling_the_newest_wrapped_order_retreats_the_tail() {
  Matcher book({1}, 1, {});
  auto plan = book.make_plan();
  const auto rest = [&] {
    return execute(book, plan, make_order(0, Side::Sell, 100, 1));
  };
  const auto cancel = [&](std::uint64_t id) {
    execute(book, plan, {.kind = CommandKind::Cancel, .session = 0, .firm = firm,
        .instrument = 1, .side = Side::Sell, .order_id = id});
  };
  const auto check = [&](const std::vector<std::uint64_t> &live) {
    const auto snap = book.snapshot();
    CHECK(snap.size() == live.size());
    for (std::size_t index = 0; index < live.size(); ++index)
      CHECK(snap[index].order_id == live[index]);
  };
  std::vector<std::uint64_t> live;
  for (int index = 0; index < 4; ++index)
    live.push_back(rest());
  cancel(live[0]);
  cancel(live[1]);
  live.erase(live.begin(), live.begin() + 2);
  live.push_back(rest());
  live.push_back(rest());
  check(live);

  cancel(live.back());
  live.pop_back();
  check(live);
  cancel(live.back());
  live.pop_back();
  check(live);

  live.push_back(rest());
  const auto interior = live[1];
  cancel(interior);
  live.erase(live.begin() + 1);
  check(live);
}

/// @brief Direct id-table sizing rejects the counts the constructor rejects.
/// @details A count past 32 bits would wrap the doubled length. The largest
/// accepted count still returns the next power of two.
void id_table_size_rejects_counts_outside_the_constructor_limit() {
  const auto rejected = [](std::size_t live_orders) {
    try {
      Matcher<>::id_table_size(live_orders);
    } catch (const std::invalid_argument &) {
      return true;
    }
    return false;
  };
  CHECK(rejected(std::numeric_limits<std::uint32_t>::max()));
  CHECK(rejected(std::numeric_limits<std::size_t>::max()));
  constexpr auto largest_live = std::numeric_limits<std::uint32_t>::max() - 1;
  const auto table = Matcher<>::id_table_size(largest_live);
  const auto twice_arena = (static_cast<std::size_t>(largest_live) + 1) * 2;
  CHECK(table > twice_arena);
  CHECK(table / 2 <= twice_arena);
  CHECK((table & (table - 1)) == 0);
}

} // namespace

/// @brief Executes the matcher† unit cases with failures reported to CTest.
int main() {
  try {
    rejecting_an_oversized_sweep_avoids_partial_execution();
    fills_keep_each_execution_quantity_and_party();
    a_cross_reuses_capacity_from_removed_makers();
    a_reprice_uses_the_origin_reservation();
    disconnect_keeps_origin_id_order_after_fills_and_amendments();
    partial_fill_changes_remaining_and_executed_only();
    arena_tracks_resting_orders_through_book_changes();
    resting_order_node_fits_one_simplx_slot();
    crossing_rest_commits_without_allocation();
    price_directory_edits_at_capacity();
    side_ring_keeps_price_time_order();
    bounded_compact_preserves_fifo_across_middle_cancels();
    instrument_directory_separates_books_and_rejects_bad_lists();
    churn_reclaims_a_full_price_without_exhausting_the_slab();
    reserved_order_ids_are_rejected_after_a_deletion();
    head_cancel_keeps_an_interior_hole();
    full_price_reuses_the_consumed_head();
    cancelling_the_newest_wrapped_order_retreats_the_tail();
    removing_the_best_price_keeps_ring_order();
    located_price_is_reused_on_insertion();
    id_table_size_rejects_counts_outside_the_constructor_limit();
    return 0;
  } catch (const std::exception &error) {
    std::cerr << "matcher_test: " << error.what() << '\n';
    return 1;
  }
}
