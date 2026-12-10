/// @file
/// @brief Command-line entry point for ct_exchange.

#include "compute_trade/app.hpp"

#include <cerrno>
#include <charconv>
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <sys/prctl.h>
#include <system_error>

namespace {
/// @brief Signal-safe flag polled by the exchange supervisor.
volatile std::sig_atomic_t stopping = 0;
/// @brief Requests orderly shutdown without performing work in the signal handler.
void stop(int) { stopping = 1; }
/// @brief Parses a complete bounded decimal CLI value.
unsigned number(std::string_view value, unsigned maximum) {
  unsigned result{};
  const auto [end, error] =
      std::from_chars(value.data(), value.data() + value.size(), result);
  if (error != std::errc{} || end != value.data() + value.size() ||
      result > maximum)
    throw std::invalid_argument("invalid numeric option");
  return result;
}
} // namespace

/// @brief Parses exchange CLI options and reports startup or runtime failures on stderr.
int main(int argc, char **argv) {
  try {
    compute_trade::AppOptions app;
    bool allow_debugger_attach = false;
    for (int i = 1; i < argc; ++i) {
      const std::string_view option(argv[i]);
      if (option == "--help") {
        std::cout
            << "Usage: ct_exchange --config FILE [--bind IPv4] [--ingress-interface IFACE] [--port PORT]\n"
               "                   [--market-port PORT] [--core CPU]\n"
               "                   [--publisher-core CPU] [--blue-core CPU] [--redzone]\n"
               "Default listeners: 127.0.0.1:9000 for order entry, 127.0.0.1:9001 for market data.\n"
               "Startup placement: --placement-file FILE\n"
               "Ordinary testing only: --acceptance-control PATH\n"
               "Local debugging: --allow-debugger-attach\n";
        return 0;
      }
      if (option == "--redzone") {
        app.redzone = true;
        continue;
      }
      if (option == "--allow-debugger-attach") {
        allow_debugger_attach = true;
        continue;
      }
      if (i + 1 == argc)
        throw std::invalid_argument("missing option value");
      const std::string_view value(argv[++i]);
      if (option == "--core")
        app.core = static_cast<int>(number(value, 255));
      else if (option == "--port")
        app.port = static_cast<std::uint16_t>(number(value, 65535));
      else if (option == "--ingress-interface")
        app.ingress_interface = value;
      else if (option == "--bind")
        app.bind_address = value;
      else if (option == "--config")
        app.config = value;
      else if (option == "--market-port")
        app.market_port = static_cast<std::uint16_t>(number(value, 65535));
      else if (option == "--publisher-core")
        app.publisher_core = static_cast<int>(number(value, 255));
      else if (option == "--blue-core")
        app.blue_core = static_cast<int>(number(value, 255));
      else if (option == "--acceptance-control")
        app.control_path = value;
      else if (option == "--placement-file")
        app.placement_path = value;
      else
        throw std::invalid_argument("unknown option: " + std::string(option));
    }
    if (app.config.empty())
      throw std::invalid_argument("--config FILE is required");
    // Let a same-user editor attach under Yama's restricted ptrace policy.
    if (allow_debugger_attach && ::prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0L, 0L, 0L) == -1)
      throw std::system_error(errno, std::generic_category(), "allow debugger attach");
    std::signal(SIGINT, stop);
    std::signal(SIGTERM, stop);
    return compute_trade::run_app(app, stopping);
  } catch (const std::exception &error) {
    std::cerr << "ct_exchange: " << error.what() << '\n';
    return 1;
  }
}
