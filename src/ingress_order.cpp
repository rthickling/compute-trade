/// @file
/// @brief Linux IPv4 TCP ingress† observer. See the [ingress† rule](../docs/architecture.md#order-entry-ingress).
#include "ingress_order.hpp"

#include <linux/ethtool.h>
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/net_tstamp.h>
#include <linux/sockios.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/ioctl.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <limits>

namespace compute_trade::ingress {
namespace {

// IPv4 and TCP both encode header length in 32-bit words. These offsets
// refer to network-order headers, which may be unaligned in a packet buffer.
constexpr unsigned min_ip_header = 20, min_tcp_header = 20, word_bytes = 4;
constexpr unsigned ip_total_length = 2, ip_fragment = 6, ip_protocol = 9;
constexpr unsigned ip_source = 12, ip_destination = 16;
constexpr unsigned tcp_destination = 2, tcp_sequence = 4, tcp_offset = 12, tcp_flags = 13;
constexpr unsigned ipv4_version = 4;
constexpr unsigned nibble_bits = 4, low_nibble_mask = 0x0f; ///< IPv4 IHL and TCP data offset use four bits.
constexpr unsigned valid_checksum = 0xffff; ///< Folded one's-complement sum including the checksum field.
constexpr unsigned pseudo_header_address_bytes = 2 * sizeof(in_addr); ///< Source and destination IPv4 addresses.
// SCM_TIMESTAMPING carries software, legacy transformed and raw hardware timestamps, in that order.
constexpr unsigned software_stamp_index = 0, hardware_stamp_index = 2, timestamp_count = 3;
constexpr unsigned fragment_or_offset = 0x3fff;
constexpr unsigned syn_flag = 0x02, rst_flag = 0x04, ack_flag = 0x10, urgent_flag = 0x20;
constexpr unsigned max_ipv4_size = 65535;
constexpr unsigned packets_per_turn = 64; // Bound packet work alongside ordinary socket service.
constexpr std::uint64_t ns_per_second = 1'000'000'000;
// Exceeds the normal Linux SYN retry period. A live application socket owns
// its stream until retirement and is never evicted by this cleanup.
constexpr std::uint64_t pending_lifetime_ns = 300 * ns_per_second;

void option(int fd, int level, int name, const auto &value) {
  if (::setsockopt(fd, level, name, &value, sizeof(value)) < 0)
    app_io::socket_error("configure ingress packet socket");
}

std::uint16_t be16(const unsigned char *p) { return (p[0] << 8) | p[1]; }
std::uint32_t be32(const unsigned char *p) {
  return (static_cast<std::uint32_t>(be16(p)) << 16) | be16(p + 2);
}

/// Wire checksums cover the IP endpoints as well as the TCP header and data.
unsigned checksum(const unsigned char *p, std::size_t n, unsigned sum = 0) {
  while (n >= 2) {
    sum += be16(p);
    p += 2;
    n -= 2;
  }
  if (n)
    sum += *p << 8;
  while (sum >> 16)
    sum = (sum & 0xffff) + (sum >> 16);
  return sum;
}

/// Linux returns feature names and active bits in matching, variable-length
/// arrays. Hardware GRO can stay enabled independently of software GRO.
void check_aggregation(int fd, ifreq &request) {
  auto query = [&](auto &header) {
    request.ifr_data = reinterpret_cast<char *>(&header);
    if (::ioctl(fd, SIOCETHTOOL, &request) < 0)
      app_io::socket_error("read ingress offload configuration");
  };
  alignas(ethtool_sset_info) std::byte count_storage[sizeof(ethtool_sset_info) + sizeof(__u32)]{};
  auto *count = ::new (count_storage) ethtool_sset_info{};
  count->cmd = ETHTOOL_GSSET_INFO;
  count->sset_mask = std::uint64_t{1} << ETH_SS_FEATURES;
  query(*count);
  if (!count->sset_mask || !count->data[0])
    throw std::runtime_error("cannot verify ingress aggregation features");
  const auto feature_count = count->data[0];
  auto names_buffer =
      std::make_unique<std::byte[]>(sizeof(ethtool_gstrings) + ETH_GSTRING_LEN * std::size_t{feature_count});
  auto *names = ::new (names_buffer.get()) ethtool_gstrings{};
  names->cmd = ETHTOOL_GSTRINGS;
  names->string_set = ETH_SS_FEATURES;
  names->len = feature_count;
  query(*names);
  constexpr unsigned bits = std::numeric_limits<__u32>::digits;
  const auto blocks = (feature_count + bits - 1) / bits;
  auto flags_buffer =
      std::make_unique<std::byte[]>(sizeof(ethtool_gfeatures) + blocks * sizeof(ethtool_get_features_block));
  auto *flags = ::new (flags_buffer.get()) ethtool_gfeatures;
  flags->cmd = ETHTOOL_GFEATURES;
  flags->size = blocks;
  query(*flags);
  if (flags->size != blocks || names->len != feature_count)
    throw std::runtime_error("incomplete ingress feature list");
  for (unsigned i = 0; i < feature_count; ++i) {
    const auto *entry = reinterpret_cast<const char *>(names->data + i * ETH_GSTRING_LEN);
    const std::string_view feature(entry, strnlen(entry, ETH_GSTRING_LEN));
    if ((flags->features[i / bits].active & (1U << (i % bits))) &&
        (feature == "rx-gro" || feature == "rx-lro" || feature == "rx-gro-hw"))
      throw std::runtime_error("hardware ingress requires disabling " + std::string(feature));
  }
}

/// Verify the packet observation† point without changing interface or host settings.
void check_interface(int fd, const std::string &name, bool loopback, in_addr local) {
  const auto queues = std::filesystem::path("/sys/class/net") / name / "queues";
  std::size_t rx = 0;
  for (const auto &entry : std::filesystem::directory_iterator(queues)) {
    if (!entry.path().filename().string().starts_with("rx-"))
      continue;
    ++rx;
    std::ifstream mask(entry.path() / "rps_cpus");
    std::string cpus;
    if (!(mask >> cpus) || cpus.find_first_not_of("0,") != std::string::npos)
      throw std::runtime_error("ingress requires RPS disabled on its RX queue");
  }
  if (rx != 1)
    throw std::runtime_error("ingress requires exactly one RX queue");
  if (loopback)
    return;
  if (!std::filesystem::exists(queues.parent_path() / "device"))
    throw std::invalid_argument("hardware ingress requires a physical NIC");
  ifaddrs *raw = nullptr;
  if (::getifaddrs(&raw) < 0)
    app_io::socket_error("read local ingress addresses");
  std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> addresses(raw, freeifaddrs);
  bool found = false;
  for (auto *it = addresses.get(); it; it = it->ifa_next) {
    if (it->ifa_addr && it->ifa_addr->sa_family == AF_INET && name == it->ifa_name &&
        reinterpret_cast<sockaddr_in *>(it->ifa_addr)->sin_addr.s_addr == local.s_addr)
      found = true;
  }
  if (!found)
    throw std::invalid_argument("order-entry bind address is not assigned to the ingress NIC");
  ifreq request{};
  name.copy(request.ifr_name, IFNAMSIZ - 1);
  check_aggregation(fd, request);
  hwtstamp_config config{};
  request.ifr_data = reinterpret_cast<char *>(&config);
  if (::ioctl(fd, SIOCGHWTSTAMP, &request) < 0)
    app_io::socket_error("read ingress hardware timestamp configuration");
  if (config.rx_filter != HWTSTAMP_FILTER_ALL)
    throw std::runtime_error("hardware ingress requires hardware RX timestamps for all packets");
}
} // namespace

std::array<std::span<std::byte>, 2> Stream::slices(std::uint64_t begin, std::size_t count) const {
  const auto offset = static_cast<std::size_t>(begin % window_);
  const auto first = std::min(count, window_ - offset);
  const std::span storage(bytes_.get(), window_);
  return {storage.subspan(offset, first), storage.first(count - first)};
}

void Stream::verify(std::uint64_t begin, std::span<const std::byte> data) const {
  for (const auto part : slices(begin, data.size())) {
    if (!std::ranges::equal(part, data.first(part.size())))
      throw std::runtime_error("conflicting TCP bytes on order ingress");
    data = data.subspan(part.size());
  }
}

void Stream::observe(std::uint32_t seq, std::span<const std::byte> data, Arrival arrival) {
  // Extend TCP sequence numbers relative to the next missing byte, so a
  // stream can cross 2^32 while its outstanding receive window stays smaller.
  const auto expected = origin_ + static_cast<std::uint32_t>(frontier_);
  const auto start = static_cast<std::int64_t>(frontier_) + static_cast<std::int32_t>(seq - expected);
  const auto end = start + static_cast<std::int64_t>(data.size());
  if (end <= static_cast<std::int64_t>(retired_) || data.empty())
    return;
  const auto begin = static_cast<std::uint64_t>(std::max(start, static_cast<std::int64_t>(retired_)));
  data = data.last(static_cast<std::size_t>(end - static_cast<std::int64_t>(begin)));
  Range received{begin, static_cast<std::uint64_t>(end)};
  if (received.end - retired_ > window_)
    throw std::runtime_error("capacity exceeded stage=ingress_byte_window");
  if (!bytes_)
    bytes_ = std::make_unique_for_overwrite<std::byte[]>(window_);

  // Equal retransmissions preserve the original rank. Inconsistent overlaps
  // would give one byte position two possible contents, so fail before dispatch.
  if (begin < frontier_)
    verify(begin, data.first(std::min(received.end, frontier_) - begin));
  if (received.end <= frontier_)
    return;
  // Ranges are half-open. An end equal to begin touches this packet, so include that range
  // in the merge. Only a strictly overlapping interval contains bytes that need verification.
  auto it =
      std::lower_bound(ahead_.begin(), ahead_.end(), begin, [](Range r, auto pos) { return r.end < pos; });
  Range merged{std::max(frontier_, begin), received.end};
  auto last = it;
  while (last != ahead_.end() && last->begin <= merged.end) {
    const auto lo = std::max(begin, last->begin), hi = std::min(received.end, last->end);
    if (lo < hi)
      verify(lo, data.subspan(lo - begin, hi - lo));
    merged.begin = std::min(merged.begin, last->begin);
    merged.end = std::max(merged.end, last->end);
    ++last;
  }
  it = ahead_.erase(it, last);
  if (ahead_.size() + marks_.size() >= capacity_)
    throw std::runtime_error("capacity exceeded stage=ingress_packet_history");
  for (auto part : slices(begin, data.size())) {
    std::ranges::copy(data.first(part.size()), part.begin());
    data = data.subspan(part.size());
  }
  if (merged.begin == frontier_) {
    // This packet closes the first hole. Bytes already waiting beyond it become contiguous
    // at this packet's arrival time, including any additional frames† they complete.
    frontier_ = merged.end;
    marks_.push_back({frontier_, arrival});
  } else {
    ahead_.insert(it, merged);
  }
}

bool Stream::peek_prefix(std::span<std::byte> header) const {
  if (header.empty())
    return true;
  if (header.size() > frontier_ - retired_)
    return false;
  for (const auto part : slices(retired_, header.size())) {
    std::ranges::copy(part, header.begin());
    header = header.subspan(part.size());
  }
  return true;
}

std::optional<Arrival> Stream::completion(std::uint64_t end) const {
  if (end <= retired_ || end > frontier_)
    return {};
  const auto it = std::lower_bound(marks_.begin(), marks_.end(), end,
                                   [](const Mark &mark, auto pos) { return mark.end < pos; });
  return it->arrival;
}

void Stream::verify_and_retire(std::span<const std::byte> delivered) {
  if (delivered.empty())
    return;
  if (delivered.size() > frontier_ - retired_)
    throw std::logic_error("TCP delivery exceeds observed contiguous prefix");
  verify(retired_, delivered);
  retired_ += delivered.size();
  while (!marks_.empty() && marks_.front().end <= retired_)
    marks_.pop_front();
}

PacketObserver::PacketObserver(int listener, const std::string &interface, const std::string &address,
                               std::uint16_t port, std::size_t max_streams, std::size_t packet_capacity,
                               std::size_t byte_window)
    : max_streams_(max_streams), packet_capacity_(packet_capacity), byte_window_(byte_window),
      software_(interface == "lo") {
  const auto index = if_nametoindex(interface.c_str());
  if (!index)
    app_io::socket_error("resolve ingress interface");
  in_addr local{};
  if (::inet_pton(AF_INET, address.c_str(), &local) != 1 || !local.s_addr ||
      (software_ != ((ntohl(local.s_addr) >> 24) == 127)))
    throw std::invalid_argument("select a concrete order-entry address on the ingress interface");
  check_interface(listener, interface, software_, local);
  if (::setsockopt(listener, SOL_SOCKET, SO_BINDTODEVICE, interface.c_str(), interface.size() + 1) < 0)
    app_io::socket_error("bind order listener to ingress interface");
  fd_ = app_io::Socket(::socket(AF_PACKET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (!fd_)
    app_io::socket_error("open single-queue ingress observer (CAP_NET_RAW)");
  option(fd(), SOL_PACKET, PACKET_IGNORE_OUTGOING, 1);
  option(fd(), SOL_PACKET, PACKET_AUXDATA, 1);
  const int flags = software_ ? SOF_TIMESTAMPING_RX_SOFTWARE | SOF_TIMESTAMPING_SOFTWARE
                              : SOF_TIMESTAMPING_RX_HARDWARE | SOF_TIMESTAMPING_RAW_HARDWARE;
  option(fd(), SOL_SOCKET, SO_TIMESTAMPING, flags);

  // The classic BPF jump offsets count instructions from the following instruction. A protocol
  // or address mismatch jumps to RET 0. A fragment jumps straight to the final accept so the
  // parser can report it even when it has no TCP header. For an unfragmented packet, MSH puts
  // the IPv4 header length in X and the indirect load reads the destination port at X + 2.
  sock_filter filter[]{BPF_STMT(BPF_LD | BPF_B | BPF_ABS, ip_protocol),
                       BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, IPPROTO_TCP, 0, 7),
                       BPF_STMT(BPF_LD | BPF_W | BPF_ABS, ip_destination),
                       BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ntohl(local.s_addr), 0, 5),
                       BPF_STMT(BPF_LD | BPF_H | BPF_ABS, ip_fragment),
                       BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, fragment_or_offset, 4, 0),
                       BPF_STMT(BPF_LDX | BPF_B | BPF_MSH, 0),
                       BPF_STMT(BPF_LD | BPF_H | BPF_IND, tcp_destination),
                       BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, port, 1, 0),
                       BPF_STMT(BPF_RET | BPF_K, 0),
                       BPF_STMT(BPF_RET | BPF_K, max_ipv4_size)};
  option(fd(), SOL_SOCKET, SO_ATTACH_FILTER, sock_fprog{std::size(filter), filter});
  sockaddr_ll device{};
  device.sll_family = AF_PACKET;
  device.sll_protocol = htons(ETH_P_IP);
  device.sll_ifindex = static_cast<int>(index);
  if (::bind(fd(), reinterpret_cast<sockaddr *>(&device), sizeof(device)) < 0)
    app_io::socket_error("bind ingress observer");
}

/// Parse header lengths before reading TCP fields, verify checksums and take
/// the timestamp from the configured clock domain for this single packet.
void PacketObserver::observe(std::span<const unsigned char> data, msghdr &metadata) {
  if (data.size() < min_ip_header || (data[0] >> nibble_bits) != ipv4_version)
    return;
  const unsigned ip = word_bytes * (data[0] & low_nibble_mask), total = be16(data.data() + ip_total_length);
  if (ip < min_ip_header || total > data.size() || total < ip || checksum(data.data(), ip) != valid_checksum)
    return;
  if (be16(data.data() + ip_fragment) & fragment_or_offset)
    throw std::runtime_error("fragmented IPv4 packet on dedicated order ingress");
  if (total < ip + min_tcp_header)
    return;
  const auto *tcp = data.data() + ip;
  const unsigned header = word_bytes * (tcp[tcp_offset] >> nibble_bits);
  if (header < min_tcp_header || ip + header > total)
    return;
  const unsigned bytes = total - ip - header;
  const bool syn = tcp[tcp_flags] & syn_flag;
  if ((tcp[tcp_flags] & rst_flag) || (syn && (tcp[tcp_flags] & ack_flag)) ||
      (!syn && !(tcp[tcp_flags] & ack_flag)))
    return;
  if (!bytes && !syn)
    return;
  timespec ts{};
  unsigned status{};
  for (auto *c = CMSG_FIRSTHDR(&metadata); c; c = CMSG_NXTHDR(&metadata, c)) {
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_TIMESTAMPING &&
        c->cmsg_len >= CMSG_LEN(timestamp_count * sizeof(timespec)))
      std::memcpy(&ts, CMSG_DATA(c) + (software_ ? software_stamp_index : hardware_stamp_index) * sizeof(timespec), sizeof(ts));
    if (c->cmsg_level == SOL_PACKET && c->cmsg_type == PACKET_AUXDATA &&
        c->cmsg_len >= CMSG_LEN(sizeof(tpacket_auxdata)))
      std::memcpy(&status, CMSG_DATA(c), sizeof(status));
  }
  if (!(status & TP_STATUS_CSUM_VALID) && !(software_ && (status & TP_STATUS_CSUMNOTREADY)) &&
      checksum(tcp, total - ip, checksum(data.data() + ip_source, pseudo_header_address_bytes) + IPPROTO_TCP + total - ip) != valid_checksum)
    return;
  const auto ns = static_cast<std::uint64_t>(ts.tv_sec) * ns_per_second + ts.tv_nsec;
  if (!ns || ns < latest_.nanoseconds)
    throw std::runtime_error("missing or regressing ingress RX timestamp");
  latest_ = {ns, latest_.packet + 1};
  const Peer peer{be32(data.data() + ip_source), be16(tcp)};
  const auto seq = be32(tcp + tcp_sequence);
  if (tcp[tcp_flags] & urgent_flag)
    throw std::runtime_error("unsupported urgent data on order ingress");
  if (syn) {
    auto old = streams_.find(peer);
    if (old != streams_.end() && old->second.stream.origin() != seq + 1) {
      if (old->second.accepted || ns - old->second.last_seen_ns <= pending_lifetime_ns)
        throw std::runtime_error("ambiguous TCP incarnation on ingress");
      streams_.erase(old);
    }
    if (!streams_.contains(peer)) {
      if (streams_.size() >= max_streams_) {
        std::erase_if(streams_, [ns](const auto &entry) {
          return !entry.second.accepted && ns - entry.second.last_seen_ns > pending_lifetime_ns;
        });
        if (streams_.size() >= max_streams_)
          throw std::runtime_error("capacity exceeded stage=ingress_connections");
      }
      streams_.emplace(peer, Connection{Stream(seq + 1, packet_capacity_, byte_window_), ns});
    }
  }
  if (auto flow = streams_.find(peer); flow != streams_.end()) {
    flow->second.last_seen_ns = ns;
    flow->second.stream.observe(seq + syn, std::as_bytes(std::span(tcp + header, bytes)), latest_);
  }
}

bool PacketObserver::receive() {
  // Bound each BlueZone† turn. A later packet cannot release a frame† until
  // all earlier packets on this one queue have contributed their byte ranges.
  std::array<unsigned char, max_ipv4_size> data;
  bool drained = false;
  for (unsigned i = 0; i < packets_per_turn; ++i) {
    alignas(cmsghdr) char ancillary[CMSG_SPACE(sizeof(timespec) * timestamp_count) + CMSG_SPACE(sizeof(tpacket_auxdata))]{};
    iovec io{data.data(), data.size()};
    msghdr msg{};
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    msg.msg_control = ancillary;
    msg.msg_controllen = sizeof(ancillary);
    const auto n = ::recvmsg(fd(), &msg, MSG_DONTWAIT);
    if (n < 0) {
      if (app_io::retryable()) {
        drained = errno != EINTR;
        break;
      }
      app_io::socket_error("receive ingress packet");
    }
    if (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))
      throw std::runtime_error("truncated ingress packet or timestamp");
    observe({data.data(), static_cast<std::size_t>(n)}, msg);
  }
  // Check before any marks from this read are allowed to reach the matcher†.
  tpacket_stats stats{};
  socklen_t len = sizeof(stats);
  if (::getsockopt(fd(), SOL_PACKET, PACKET_STATISTICS, &stats, &len) < 0)
    app_io::socket_error("read ingress loss counter");
  if (stats.tp_drops)
    throw std::runtime_error("order ingress lost packets before sequencing");
  return drained;
}
} // namespace compute_trade::ingress
