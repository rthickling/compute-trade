/// @file
/// @brief Frame-completion priority† at the order-entry† interface.
/// @see [Ingress† rule and deployment assumptions](../docs/architecture.md#order-entry-ingress).
#pragma once

#include "app_io.hpp"

#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace compute_trade::ingress {

/// The ordinal preserves RX queue† order when the NIC gives two packets the same timestamp.
struct Arrival {
  std::uint64_t nanoseconds{};
  std::uint64_t packet{};
  auto operator<=>(const Arrival &) const = default;
};

/// Together with the fixed local IPv4 listener†, this identifies a TCP flow.
struct Peer {
  std::uint32_t address{};
  std::uint16_t port{};
  auto operator<=>(const Peer &) const = default;
};

/// Attribute TCP stream end offsets to the packet that first made them contiguous.
/// The bounded byte window verifies that overlapping segments and the actual
/// socket bytes agree. Only the kernel TCP socket supplies data to the gateway†.
class Stream {
  struct Range {
    std::uint64_t begin, end;
  };
  struct Mark {
    std::uint64_t end;
    Arrival arrival;
  };

  std::uint32_t origin_;     ///< TCP sequence number immediately following SYN.
  std::uint64_t retired_{};  ///< Stream prefix already handed to the gateway†.
  std::uint64_t frontier_{}; ///< First stream offset still missing at ingress†.
  std::vector<Range> ahead_; ///< Disjoint observed intervals above the first hole.
  std::deque<Mark> marks_;   ///< Increasing end offsets with their completion ranks.
  std::size_t capacity_, window_;
  std::unique_ptr<std::byte[]> bytes_; ///< Circular verification window, allocated on first data.

  /// At most two contiguous slices represent any retained interval in the circular window.
  std::array<std::span<std::byte>, 2> slices(std::uint64_t begin, std::size_t count) const;
  void verify(std::uint64_t begin, std::span<const std::byte> bytes) const;

public:
  Stream(std::uint32_t first_byte, std::size_t capacity, std::size_t window)
      : origin_(first_byte), capacity_(capacity), window_(window) {}
  std::uint32_t origin() const noexcept { return origin_; }

  void observe(std::uint32_t seq, std::span<const std::byte> payload, Arrival arrival);
  /// Copy the next frame† header even when that member socket has not been serviced yet.
  bool peek_prefix(std::span<std::byte> header) const;
  std::optional<Arrival> completion(std::uint64_t end) const;
  void verify_and_retire(std::span<const std::byte> delivered);
};

/// One filtered packet socket observes every member session† before Linux TCP
/// coalesces its bytes. Install it before listen() so SYN establishes offset zero.
class PacketObserver {
  struct Connection {
    Stream stream;
    std::uint64_t last_seen_ns; ///< Reclaim abandoned handshakes only while unclaimed.
    bool accepted{};
  };
  app_io::Socket fd_;
  std::map<Peer, Connection> streams_;
  Arrival latest_{};
  std::size_t max_streams_, packet_capacity_, byte_window_;
  bool software_;
  void observe(std::span<const unsigned char> packet, msghdr &metadata);

public:
  PacketObserver(int listener, const std::string &interface, const std::string &address, std::uint16_t port,
                 std::size_t max_streams, std::size_t packet_capacity, std::size_t byte_window);
  int fd() const noexcept { return fd_.get(); }
  Arrival latest() const noexcept { return latest_; }
  /// True when the socket was drained through EAGAIN, false at the per-turn budget.
  bool receive();
  Stream *find(Peer peer) {
    auto it = streams_.find(peer);
    return it == streams_.end() ? nullptr : &it->second.stream;
  }
  Stream *claim(Peer peer) {
    auto it = streams_.find(peer);
    if (it == streams_.end())
      return nullptr;
    it->second.accepted = true;
    return &it->second.stream;
  }
  void forget(Peer peer) { streams_.erase(peer); }
};
} // namespace compute_trade::ingress
