/// @file
/// @brief Startup configuration parsing and Linux CPU selection.

#pragma once

#include "compute_trade/app.hpp"
#include "compute_trade/matcher.hpp"
#include "compute_trade/optiq.hpp"
#include "json.hpp"

#include <sched.h>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <set>
#include <tuple>
#include <utility>

namespace compute_trade {

/// @brief Configured Optiq† logical access and order-entry† partition pair.
struct SessionKey {
  std::uint32_t access;
  std::uint16_t partition;
  /// @brief Orders keys by access then partition for unique lookup.
  auto operator<=>(const SessionKey &) const = default;
};

/// @brief One entry in a session's† allowlist. Authorisation also yields the matcher† ID.
struct AuthorizedFirm {
  optiq::Firm name;
  FirmID id;
};

/// @brief Identity and permitted executing firms†.
struct SessionRule {
  SessionKey key;
  std::vector<AuthorizedFirm> firms;
};

/// @brief Exchange-level capacities for matching, output and replay†.
/// @see The [configuration reference](../docs/architecture.md#configured-limits) maps JSON keys to defaults.
struct Limits {
  MatchLimits book{1024, 64, 512, 16};
  std::size_t reply_slots{64};
  std::size_t ordinary_replay{128};
  std::size_t notices{2048};
  std::size_t notice_handoff{4};
  std::size_t notice_batch{32};
  std::size_t publication{1024};
  std::size_t ingress_window_bytes{256 * 1024}; ///< Verified TCP sequence space retained per active flow.
  std::size_t ingress_packet_slots{4096}; ///< Per-flow unretired packet marks and disjoint byte ranges.
  std::size_t inbound_slots{64}; ///< Maximum outstanding frames† per connection, including in-flight Events†.
  std::size_t receive_frames_per_connection_turn{4}; ///< BlueZone† frame† handoff budget.
  std::size_t decode_frames_per_connection_turn{4}; ///< Per-connection input selection budget.
  std::size_t decode_frames_per_turn{32}; ///< Aggregate input selection budget.
  std::size_t commands_per_turn{32}; ///< Additional aggregate dispatch cap per BlueZone† poll.
  std::size_t replies_per_connection_turn{8}; ///< BlueZone† private reply† send budget.
};

/// @brief Immutable startup configuration shared by exchange actors†.
struct Config {
  Limits limits;
  std::vector<std::uint32_t> instruments;
  std::vector<SessionRule> sessions;
  std::vector<optiq::Firm> firm_names; ///< Indexed by FirmID when composing fills† and disconnect notices†.
  std::string backpressure_log; ///< Optional supervisor JSON Lines output path.
};

/// @brief Assigns IDs on first appearance in config, including firms† shared between sessions†.
/// The table is complete before actors† start and its indexes stay valid for the run.
inline FirmID intern_firm(std::vector<optiq::Firm> &names, const optiq::Firm &name) {
  const auto found = std::ranges::find(names, name);
  if (found != names.end())
    return static_cast<FirmID>(found - names.begin());
  if (!std::in_range<FirmID>(names.size()))
    throw std::invalid_argument("too many distinct executing firms");
  const auto id = static_cast<FirmID>(names.size());
  names.push_back(name);
  return id;
}

/// @brief Reads a small configuration or kernel text file.
/// @throws std::invalid_argument If the file is unreadable or larger than 64 KiB.
inline std::string read_file(const std::string &path) {
  std::ifstream file(path, std::ios::binary);
  if (!file)
    throw std::invalid_argument("cannot read " + path);
  std::string result(65537, '\0');
  file.read(result.data(), static_cast<std::streamsize>(result.size()));
  if (file.bad() || file.gcount() >= static_cast<std::streamsize>(result.size()))
    throw std::invalid_argument("file exceeds 64 KiB or cannot be read: " + path);
  result.resize(static_cast<std::size_t>(file.gcount()));
  return result;
}

/// @brief Converts a positive JSON integer bounded by a named maximum.
inline std::size_t bounded(const Json &value, std::size_t maximum, const char *name) {
  const auto number = value.number();
  if (number == 0 || number > maximum)
    throw std::invalid_argument(std::string("invalid ") + name);
  return static_cast<std::size_t>(number);
}

/// @brief Validates configuration and applies optional capacity overrides.
/// @param path Startup JSON path.
/// @return Settings with unique instruments†, identities and firms†, and enough publication
/// capacity for any admitted command's full update batch.
inline Config load_config(const std::string &path) {
  const auto root = Json::parse(read_file(path));
  Config result;
  if (root.has("backpressure_log"))
    result.backpressure_log = root.get("backpressure_log").string();
  auto instruments = root.get("instruments");
  auto sessions = root.get("sessions");
  static_assert(Matcher<>::max_instruments == 32);
  if (instruments.size() == 0 || instruments.size() > Matcher<>::max_instruments ||
      sessions.size() == 0 || sessions.size() > 32)
    throw std::invalid_argument("configure between one and 32 instruments and sessions");
  for (std::size_t index = 0; index < instruments.size(); ++index) {
    const auto id = bounded(instruments.at(index), UINT32_MAX - 1, "instrument");
    if (std::ranges::find(result.instruments, id) != result.instruments.end())
      throw std::invalid_argument("duplicate instrument");
    result.instruments.push_back(static_cast<std::uint32_t>(id));
  }
  std::set<SessionKey> unique;
  for (std::size_t index = 0; index < sessions.size(); ++index) {
    const auto row = sessions.at(index);
    const auto access = row.get("logical_access_id").number();
    const auto partition = row.get("partition_id").number();
    if (access >= UINT32_MAX || partition >= UINT16_MAX)
      throw std::invalid_argument("invalid session identifier");
    SessionRule rule{{static_cast<std::uint32_t>(access), static_cast<std::uint16_t>(partition)}, {}};
    if (!unique.insert(rule.key).second)
      throw std::invalid_argument("duplicate session");
    auto firms = row.get("firms");
    if (firms.size() == 0 || firms.size() > 16)
      throw std::invalid_argument("configure between one and 16 firms per session");
    for (std::size_t slot = 0; slot < firms.size(); ++slot) {
      auto firm = optiq::firm_id(firms.at(slot).string());
      if (std::ranges::find(rule.firms, firm, &AuthorizedFirm::name) != rule.firms.end())
        throw std::invalid_argument("duplicate firm");
      rule.firms.push_back({firm, intern_firm(result.firm_names, firm)});
    }
    result.sessions.push_back(std::move(rule));
  }

  const auto limits = root.get("limits");
  if (!limits.is_null()) {
    auto &l = result.limits;
    const std::tuple<const char *, std::size_t *, std::size_t> entries[]{
        {"live_orders_total", &l.book.live_orders_total, 16384},
        {"live_orders_per_session", &l.book.live_orders_per_session, 1024},
        {"active_prices", &l.book.active_prices, 16384},
        {"matching_max_fills", &l.book.matching_max_fills, 128},
        {"reply_slots_per_session", &l.reply_slots, 512},
        {"ordinary_replay_capacity", &l.ordinary_replay, 2048},
        {"notice_slots", &l.notices, 16384},
        {"notice_handoff_slots", &l.notice_handoff, 32},
        {"notice_batch_size", &l.notice_batch, 128},
        {"publication_capacity", &l.publication, 16384},
        {"ingress_window_bytes", &l.ingress_window_bytes, 16 * 1024 * 1024},
        {"ingress_packet_slots", &l.ingress_packet_slots, 65536},
        {"inbound_slots_per_connection", &l.inbound_slots, 512},
        {"receive_frames_per_connection_turn", &l.receive_frames_per_connection_turn, 512},
        {"decode_frames_per_connection_turn", &l.decode_frames_per_connection_turn, 512},
        {"decode_frames_per_turn", &l.decode_frames_per_turn, 1024},
        {"commands_per_turn", &l.commands_per_turn, 1024},
        {"replies_per_connection_turn", &l.replies_per_connection_turn, 512},
    };
    for (const auto &[name, target, max] : entries) {
      if (limits.has(name))
        *target = bounded(limits.get(name), max, name);
    }
  }
  const auto &l = result.limits;
  if (l.publication < std::min({l.book.live_orders_total, l.book.live_orders_per_session, l.notices}) ||
      l.publication < 2 + l.book.matching_max_fills)
    throw std::invalid_argument("publication capacity must hold the maximum per-command update batch");
  return result;
}

/// @brief Linux logical CPU† IDs selected for the three Simplx† worker threads.
struct Cores {
  unsigned matcher, publisher, blue;
};

/// @return The sysfs package/core ID pair shared by SMT siblings†.
inline std::pair<int, int> physical_core(int cpu) {
  const auto path = "/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/topology/";
  int package{}, core{};
  if (!(std::ifstream(path + "physical_package_id") >> package) ||
      !(std::ifstream(path + "core_id") >> core))
    throw std::runtime_error("cannot read CPU topology for CPU " + std::to_string(cpu));
  return {package, core};
}

/// @brief Parses a sysfs CPU list with individual IDs and inclusive ranges.
inline std::set<unsigned> cpu_list(const std::string &path) {
  const auto text = read_file(path);
  std::set<unsigned> cpus;
  std::size_t cursor = 0;
  const auto number = [&] {
    unsigned cpu{};
    const auto *start = text.data() + cursor;
    const auto [end, error] = std::from_chars(start, text.data() + text.size(), cpu);
    if (error != std::errc{} || cpu >= CPU_SETSIZE)
      throw std::runtime_error("invalid kernel CPU list: " + path);
    cursor += static_cast<std::size_t>(end - start);
    return cpu;
  };
  while (cursor < text.size() && text[cursor] != '\n') {
    const auto first = number();
    auto last = first;
    if (cursor < text.size() && text[cursor] == '-') {
      ++cursor;
      last = number();
    }
    if (last < first)
      throw std::runtime_error("invalid kernel CPU range: " + path);
    for (auto cpu = first; cpu <= last; ++cpu)
      cpus.insert(cpu);
    if (cursor == text.size() || text[cursor] == '\n')
      break;
    if (text[cursor++] != ',')
      throw std::runtime_error("invalid kernel CPU separator: " + path);
  }
  return cpus;
}

/// @return The calling thread's allowed Linux CPU mask.
inline cpu_set_t current_affinity() {
  cpu_set_t allowed;
  CPU_ZERO(&allowed);
  if (::sched_getaffinity(0, sizeof(allowed), &allowed) != 0)
    throw std::runtime_error("cannot read process CPU affinity");
  return allowed;
}

/// @brief Resolves explicit and automatic placements† against affinity† and topology.
/// @details Explicit selections reserve their physical cores† first. Ordinary auto
/// placement† may fall back to distinct logical CPUs†. Reserved RedZone† CPUs must
/// be online and isolated, with their other SMT threads offline.
inline Cores choose_cores(const AppOptions &options) {
  const std::string sysfs = "/sys/devices/system/cpu/";
  const auto allowed = current_affinity();
  std::set<unsigned> isolated, online;
  if (options.redzone) {
    isolated = cpu_list(sysfs + "isolated");
    online = cpu_list(sysfs + "online");
  }
  const auto usable = [&](unsigned cpu, bool reserved) {
    if (!reserved)
      return CPU_ISSET(cpu, &allowed) && !isolated.contains(cpu);
    if (!isolated.contains(cpu) || !online.contains(cpu))
      return false;
    const auto siblings = cpu_list(sysfs + "cpu" + std::to_string(cpu) + "/topology/thread_siblings_list");
    return std::ranges::none_of(siblings, [&](auto sibling) {
      return sibling != cpu && online.contains(sibling);
    });
  };
  std::set<std::pair<int, int>> assigned_physical;
  std::set<unsigned> assigned_cpu;
  const auto next = [&](int requested, bool reserved) {
    if (requested >= 0) {
      const auto cpu = static_cast<unsigned>(requested);
      if (cpu > UINT8_MAX || !usable(cpu, reserved)) {
        if (!options.redzone)
          throw std::invalid_argument("core must be an allowed Linux CPU ID between 0 and 255");
        if (reserved)
          throw std::invalid_argument("RedZone run invalid: CPU " + std::to_string(cpu) +
                                      " must be online and isolated with no online SMT sibling");
        throw std::invalid_argument("RedZone run invalid: BlueZone requires an allowed housekeeping CPU");
      }
      if (!assigned_physical.insert(physical_core(requested)).second)
        throw std::invalid_argument("gateway, publisher and BlueZone require distinct physical cores");
      assigned_cpu.insert(cpu);
      return cpu;
    }
    for (unsigned cpu = 0; cpu <= UINT8_MAX; ++cpu) {
      if (usable(cpu, reserved) &&
          assigned_physical.insert(physical_core(static_cast<int>(cpu))).second) {
        assigned_cpu.insert(cpu);
        return cpu;
      }
    }
    // Ordinary runs still place the three workers on different logical CPUs†
    // when the machine has fewer than three physical cores†. RedZone† does not.
    if (!options.redzone) {
      for (unsigned cpu = 0; cpu <= UINT8_MAX; ++cpu) {
        if (usable(cpu, reserved) && assigned_cpu.insert(cpu).second)
          return cpu;
      }
      throw std::invalid_argument("at least three distinct CPUs are required");
    }
    throw std::invalid_argument("RedZone requires two isolated physical cores and one allowed housekeeping core");
  };
  // Reserve explicit placements† first so automatic placement† cannot occupy them.
  Cores result{};
  if (options.core >= 0)
    result.matcher = next(options.core, options.redzone);
  if (options.publisher_core >= 0)
    result.publisher = next(options.publisher_core, options.redzone);
  if (options.blue_core >= 0)
    result.blue = next(options.blue_core, false);
  if (options.core < 0)
    result.matcher = next(-1, options.redzone);
  if (options.publisher_core < 0)
    result.publisher = next(-1, options.redzone);
  if (options.blue_core < 0)
    result.blue = next(-1, false);
  return result;
}

} // namespace compute_trade
