/// @file
/// @brief Unprivileged Simplx† order-node alignment and Event† delivery probe for sanitizer runs.

#include "compute_trade/matcher.hpp"

#include <simplx.h>

#include <sched.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>
#include <list>
#include <stdexcept>
#include <thread>

namespace {

using tredzone::Actor;
using tredzone::Engine;

/// @brief Known payload used to check delivery and return in one Simplx† batch.
/// The page allocator advances by the wrapper size. Preserve alignment for
/// the pointer links in the next Event† even though our payload is only unsigned.
struct alignas(void *) ProbeEvent : Actor::Event {
  const unsigned value;
  /// @brief Stores the expected delivery value in the Event†.
  explicit ProbeEvent(unsigned observed) noexcept : value(observed) {}
};

/// @brief Shared destination and published observations† from the probe actors†.
struct State {
  Actor::ActorId destination;
  std::atomic<unsigned> delivered{};
  std::atomic<unsigned> returned{};
  std::atomic<int> return_tid{-1};
  std::atomic<int> sender_cpu{-1};
  std::atomic<int> sender_tid{-1};
  std::atomic<int> receiver_cpu{-1};
  std::atomic<int> receiver_tid{-1};
};

/// @brief Registers and observes delivery on the selected receiver core.
class Receiver : public Actor {
public:
  /// @brief Exposes the destination and installs its receive handler.
  explicit Receiver(State *state) : state_(*state) {
    state_.destination = getActorId();
    registerEventHandler<ProbeEvent>(*this);
  }

  /// @brief Accept the first probe and have Simplx† return the second to its sender.
  void onEvent(const ProbeEvent &event) {
    if (event.value == 43)
      throw ReturnToSenderException();
    state_.receiver_cpu.store(::sched_getcpu(), std::memory_order_relaxed);
    state_.receiver_tid.store(::gettid(), std::memory_order_relaxed);
    state_.delivered.store(event.value, std::memory_order_release);
  }

private:
  State &state_;
};

/// @brief Sends both probes from one callback and observes the returned Event†.
class Sender : public Actor, public Actor::Callback {
public:
  /// @brief Arms the one-shot send callback.
  explicit Sender(State *state) : state_(*state) {
    verify_order_node_alignment();
    registerUndeliveredEventHandler<ProbeEvent>(*this);
    registerCallback(*this);
  }

  /// @brief Publish the payload and thread that Simplx† selected for the return.
  void onUndeliveredEvent(const ProbeEvent &event) noexcept {
    state_.return_tid.store(::gettid(), std::memory_order_relaxed);
    state_.returned.store(event.value, std::memory_order_release);
  }

  /// @brief Records sender placement† and pushes both Events† through the same pipe.
  void onCallback() {
    state_.sender_cpu.store(::sched_getcpu(), std::memory_order_relaxed);
    state_.sender_tid.store(::gettid(), std::memory_order_relaxed);
    Event::Pipe pipe(*this, state_.destination);
    pipe.push<ProbeEvent>(42);
    pipe.push<ProbeEvent>(43);
  }

private:
  /// Check live order† payloads through the same allocator rebind as the matcher†.
  /// On the target ABI the two list links precede the payload in a 64-byte node.
  void verify_order_node_alignment() {
    using compute_trade::BookOrder;
    using compute_trade::cache_line_bytes;
    std::list<BookOrder, Allocator<BookOrder>> orders{Allocator<BookOrder>(getAllocator())};
    constexpr auto payload_offset = cache_line_bytes - sizeof(BookOrder);
    const auto nodes = static_cast<std::size_t>(::getpagesize()) / cache_line_bytes;
    for (std::size_t i = 0; i < nodes; ++i) {
      const auto &order = orders.emplace_back();
      if (reinterpret_cast<std::uintptr_t>(&order) % cache_line_bytes != payload_offset)
        throw std::runtime_error("BookOrder and its list links must share one cache line");
    }
  }

  State &state_;
};

/// @brief Starts actors† on one or two allowed CPUs and checks payload and observed placement†.
bool run() {
  cpu_set_t allowed;
  if (::sched_getaffinity(0, sizeof(allowed), &allowed) < 0)
    throw std::runtime_error("cannot inspect test process affinity");

  int first = -1;
  int second = -1;
  for (int cpu = 0; cpu <= std::numeric_limits<Actor::CoreId>::max() && cpu < CPU_SETSIZE; ++cpu) {
    if (!CPU_ISSET(cpu, &allowed))
      continue;
    if (first < 0) {
      first = cpu;
      continue;
    }
    second = cpu;
    break;
  }
  if (first < 0)
    throw std::runtime_error("no usable Simplx CPU in the process affinity");
  if (second < 0)
    second = first;

  const auto sender = static_cast<Actor::CoreId>(first);
  const auto receiver = static_cast<Actor::CoreId>(second);
  Engine::CoreSet cpus;
  cpus.set(sender);
  cpus.set(receiver);
  State state;
  Engine::StartSequence start(cpus);
  start.addActor<Receiver>(receiver, &state);
  start.addActor<Sender>(sender, &state);
  Engine runtime(start);
  using namespace std::chrono_literals;
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  while ((!state.delivered.load(std::memory_order_acquire) ||
          !state.returned.load(std::memory_order_acquire)) &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(1ms);

  return state.delivered.load(std::memory_order_acquire) == 42 &&
         state.returned.load(std::memory_order_acquire) == 43 &&
         state.return_tid.load(std::memory_order_relaxed) ==
             state.sender_tid.load(std::memory_order_relaxed) &&
         state.sender_cpu.load(std::memory_order_relaxed) == sender &&
         state.receiver_cpu.load(std::memory_order_relaxed) == receiver &&
         ((sender == receiver) ==
          (state.sender_tid.load(std::memory_order_relaxed) ==
           state.receiver_tid.load(std::memory_order_relaxed)));
}

} // namespace

/// @brief Propagates probe failure or startup exceptions to the test runner.
int main() {
  try {
    if (run())
      return 0;
    std::cerr << "Simplx did not dispatch the startup probe on its expected workers\n";
  } catch (const std::exception &exception) {
    std::cerr << exception.what() << '\n';
  }
  return 1;
}
