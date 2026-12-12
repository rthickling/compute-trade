/// @file
/// @brief Deterministic packet histories for cases loopback† cannot reliably generate.
#include "ingress_order.hpp"

#include <array>
#include <iostream>
#include <string_view>

using compute_trade::ingress::Arrival;
using compute_trade::ingress::Stream;

namespace {
auto bytes(std::string_view value) { return std::as_bytes(std::span(value)); }

void require(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}

/// Check specific fault paths so a different exception cannot satisfy the test.
void expect_failure(auto action, std::string_view reason) {
  try {
    action();
  } catch (const std::runtime_error &error) {
    if (error.what() == reason)
      return;
    throw;
  }
  throw std::runtime_error("missing expected ingress fault: " + std::string(reason));
}

/// A and B share a clock tick†. A gap holds back A's entire suffix, even when
/// its final bytes have arrived. Filling that hole can complete several frames†.
void gap_and_tie() {
  constexpr Arrival first{10, 1}, ahead{20, 2}, b_done{20, 3}, gap_fill{20, 4}, repeat{30, 5};
  Stream a(UINT32_MAX - 2, 8, 16), b(100, 8, 16);
  a.observe(UINT32_MAX - 2, bytes("ab"), first);
  a.observe(2, bytes("fghij"), ahead); // TCP sequence number has wrapped.
  b.observe(100, bytes("XYZ"), b_done);
  require(a.completion(2) == first && !a.completion(6), "an incomplete stream prefix earned priority");
  a.observe(UINT32_MAX, bytes("cdefg"), gap_fill);
  require(b.completion(3) == b_done && b.completion(3) < a.completion(6), "RX queue tie order lost");
  require(a.completion(6) == gap_fill && a.completion(10) == gap_fill, "gap-closing stamp lost");
  a.observe(0, bytes("defgh"), repeat);
  require(a.completion(10) == gap_fill, "duplicate changed priority");
  a.verify_and_retire(bytes("abcdef"));
  require(!a.completion(6) && a.completion(10) == gap_fill, "partial retirement lost next frame");
  a.verify_and_retire(bytes("ghij"));
}

/// Ring wrap, disjoint intervals and a retransmission straddling retired bytes.
void byte_window() {
  Stream flow(20, 4, 8);
  flow.observe(20, bytes("abcdef"), {1, 1});
  flow.verify_and_retire(bytes("abcdef"));
  flow.observe(31, bytes("lm"), {2, 2});
  flow.observe(28, bytes("ij"), {3, 3});
  flow.observe(29, bytes("jkl"), {4, 4});
  flow.observe(24, bytes("efghi"), {5, 5});
  require(flow.completion(13) == Arrival{5, 5}, "bridging multiple intervals lost their suffix");
  std::array<std::byte, 4> header;
  require(flow.peek_prefix(header) && std::ranges::equal(header, bytes("ghij")), "wrapped frame header");
  flow.verify_and_retire(bytes("ghijklm"));
  require(!flow.peek_prefix(header), "an incomplete header was observable");
}

void fail_closed() {
  Stream flow(1, 1, 8);
  flow.observe(1, bytes("abc"), {1, 1});
  expect_failure([&] { flow.observe(2, bytes("B"), {2, 2}); }, "conflicting TCP bytes on order ingress");
  expect_failure([&] { flow.verify_and_retire(bytes("abC")); }, "conflicting TCP bytes on order ingress");
  expect_failure([&] { flow.observe(4, bytes("d"), {3, 3}); },
                 "capacity exceeded stage=ingress_packet_history");
  flow.verify_and_retire(bytes("abc"));
  expect_failure([&] { flow.observe(12, bytes("z"), {4, 4}); },
                 "capacity exceeded stage=ingress_byte_window");
  flow.observe(5, bytes("ef"), {5, 5});
  expect_failure([&] { flow.observe(6, bytes("F"), {6, 6}); }, "conflicting TCP bytes on order ingress");
}
} // namespace

int main() {
  try {
    gap_and_tie();
    byte_window();
    fail_closed();
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
