/// @file
/// @brief Exchange entry point and startup settings.

#pragma once

#include <csignal>
#include <cstdint>
#include <string>

namespace compute_trade {

/// @brief Startup settings that main() passes to run_app(). config holds the JSON path only.
/// @see The [run guide](../../README.md#run) and [RedZone† guide](../../docs/redzone.md).
struct AppOptions {
  std::string config; ///< Path to the required exchange JSON configuration.
  std::string control_path; ///< Unix socket path for acceptance tests. Empty disables test controls and diagnostics.
  std::string bind_address{"127.0.0.1"}; ///< Numeric IPv4 address shared by both listeners†.
  std::string ingress_interface{"lo"}; ///< Single RX queue†. Loopback† uses software timestamps.
  std::uint16_t port{9000}; ///< Order-entry† port. Zero requests an ephemeral port†.
  std::uint16_t market_port{9001}; ///< Market data† port. Zero requests an ephemeral port†.
  int core{-1}; ///< Matcher† CPU. A negative value requests automatic placement†.
  int publisher_core{-1}; ///< Publisher† CPU. A negative value requests automatic placement†.
  int blue_core{-1}; ///< I/O and housekeeping† CPU. A negative value requests automatic placement†.
  bool redzone{}; ///< Require isolated, real-time matcher† and publisher† workers.
  std::string placement_path; ///< Optional path for the observed startup placement† JSON.
};

/// @brief Starts and supervises the exchange until a signal or fatal error.
/// @param options Listener†, placement† and configuration settings.
/// @param stopping Signal-safe stop flag polled by the supervisor.
/// @return Zero on orderly shutdown.
/// @throws std::exception If configuration, startup or an actor† fails.
int run_app(const AppOptions &, const volatile std::sig_atomic_t &stopping);

} // namespace compute_trade
