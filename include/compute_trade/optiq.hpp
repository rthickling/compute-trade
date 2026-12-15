/// @file
/// @brief Fixed-buffer codec for Optiq† order entry† and the exchange replay† extension.

#pragma once

#include "compute_trade/optiq_offsets.hpp"
#include "compute_trade/types.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>

namespace compute_trade::optiq {

/// @brief Template IDs from the Optiq† OEG [v354 binary schema](../../docs/glossary.md#v354-binary-schema) subset and Compute Trade session† control.
/// @see The [order-entry† contract](../../docs/architecture.md#tcp-contract) identifies the upstream specification.
enum class Template : std::uint16_t {
  NewOrder = 1,
  Ack = 3,
  Fill = 4,
  Kill = 5,
  CancelReplace = 6,
  Reject = 7,
  CancelRequest = 12,
  Logon = 100,
  LogonAck = 101,
  LogonReject = 102,
  Confirm = 200,
  ReplayGap = 201,
  ReplayComplete = 202
};

constexpr std::size_t header_size = 10; ///< Two-byte inclusive length plus the SBE† header.
constexpr std::size_t max_frame_size = 256; ///< Largest accepted inclusive frame† length.
/// @brief Wire null for uncorrelated private messages and absent client order references.
constexpr std::int64_t null_client_order_id =
    std::numeric_limits<std::int64_t>::min();
/// @brief Unsigned 64-bit wire null, also used for absent priority and timing fields.
constexpr std::uint64_t null_order_id =
    std::numeric_limits<std::uint64_t>::max();
/// @brief Reserved all-ones value outside the usable replay† sequence range.
constexpr std::uint32_t null_sequence =
    std::numeric_limits<std::uint32_t>::max();
/// Highest assignable application sequence. The next value can bound replay† and all ones denotes null.
constexpr std::uint32_t max_application_sequence = null_sequence - 2;
/// Wire values for the continuous, lit, day-order subset accepted by the gateway†.
constexpr std::uint8_t continuous_trading = 1; ///< Exchange market mechanism† for continuous trading.
constexpr std::uint8_t lit_order = 1; ///< Lit order category (dark is unsupported).
constexpr std::uint8_t day_order = 0; ///< Day time-in-force.
/// Empty Execution Instruction / Dark Execution Instruction bitmap (ordinary lit execution).
constexpr std::uint8_t no_execution_instructions = 0;
/// Ack† Type codes used for entry and amendment† respectively.
constexpr std::uint8_t new_order_ack = 0; ///< Ack† Type for a new-order acceptance.
constexpr std::uint8_t replace_ack = 1; ///< Ack† Type for a cancel-replace† acceptance.
/// Independent Ack† Qualifiers bits in the v354 binary schema† field bitmap.
constexpr std::uint8_t ack_with_client_id = 1u << 2; ///< Ack† carries a client identification.
constexpr std::uint8_t ack_reports_entry_execution = 1u << 6; ///< Ack† also reports an execution on entry.
constexpr std::uint8_t ack_executed_on_entry = 1u << 7; ///< Order was fully or partly executed on entry.
/// LogonReject codes emitted for an unknown access or an unsuccessful session† attachment.
constexpr std::uint8_t unknown_access_reject = 1; ///< Logical access ID† / Partition ID† not configured.
constexpr std::uint8_t session_attach_reject = 2; ///< Session† could not be attached (busy or ineligible).
/// Logon† Queueing Indicator requesting that throttled messages be queued.
constexpr std::uint8_t queue_on_throttle = 1;
/// Kill† reasons for explicit cancellation and disconnect cleanup.
constexpr std::uint16_t client_cancel = 1; ///< Requested cancellation.
constexpr std::uint16_t disconnect_cancel = 11; ///< Automatic cancellation on disconnect.

/// Exchange-local Reject† Error Code values from the [TCP contract](../../docs/architecture.md#tcp-contract).
namespace reject_code {
constexpr std::uint16_t invalid_request = 1, unauthorised_firm = 2, unknown_instrument = 3,
                        inaccessible_order = 4, invalid_amendment = 5, capacity = 6, invalid_sequence = 7;
} // namespace reject_code

/// @brief Validates and pads a one- to eight-byte configured firm† name.
/// @param text Name containing non-NUL ASCII bytes.
/// @throws std::invalid_argument If the name is empty, too long or contains disallowed bytes.
inline Firm firm_id(std::string_view text) {
  if (text.empty() || text.size() > Firm{}.size() ||
      std::ranges::any_of(
          text, [](unsigned char ch) { return ch == 0 || ch > 127; })) {
    throw std::invalid_argument(
        "Firm ID must have one to eight non-NUL ASCII bytes");
  }
  Firm result{};
  std::ranges::copy(text, result.begin());
  return result;
}

/// @brief Host-side projection of the fields used by the supported templates.
/// @details Only fields identified by the template's layout are encoded.
/// For Fill†, price is the maker's† execution price and quantity is executed units.
/// See the glossary for the below terms named identically to glossary entries
/// (firm, client_order_id, instrument).
struct Message {
  Template type{};
  std::uint32_t sequence{}; ///< Template-specific sequence or frontier. Logon Ack carries the inbound watermark†.
  Firm firm{};
  std::int64_t client_order_id{null_client_order_id};
  std::int64_t original_client_order_id{null_client_order_id}; ///< Client order ID† of the prior request or resting order.
  std::uint64_t order_id{null_order_id}; ///< Exchange order ID†.
  std::uint32_t instrument{};
  Side side{Side::Buy};
  std::int64_t price{};
  std::uint64_t quantity{};
  std::uint64_t priority{null_order_id}; ///< Price-time priority† rank.
  std::uint64_t leaves{}; ///< Leaves†.
  std::uint64_t time{}; ///< First private timestamp; Trade Time† on a Fill†.
  std::uint64_t book_in_time{null_order_id}; ///< Book IN Time†.
  std::uint8_t order_type{limit_order}; ///< Limit order† and related wire codes.
  std::uint8_t time_in_force{day_order}; ///< Order validity period; see `day_order`.
  std::uint8_t execution_instruction{}; ///< Execution-instruction bitmap; see `no_execution_instructions`.
  std::uint8_t ack_type{}; ///< Entry versus replace Ack† type; see `new_order_ack` and `replace_ack`.
  std::uint8_t ack_qualifiers{}; ///< Ack† Qualifiers bitmap; see `ack_with_client_id`, `ack_reports_entry_execution`, and `ack_executed_on_entry`.
  std::uint8_t logon_reject_code{unknown_access_reject}; ///< LogonReject reason; see `unknown_access_reject` and `session_attach_reject`.
  std::uint8_t emm{continuous_trading}; ///< [Exchange market mechanism](../../docs/glossary.md#exchange-market-mechanism); see `continuous_trading`.
  std::uint8_t dark_execution_instruction{}; ///< Dark-execution instruction bitmap; see `no_execution_instructions`.
  std::uint8_t order_category{lit_order}; ///< Lit versus dark order category; see `lit_order`.
  std::uint8_t trade_qualifier{}; ///< Trade-qualifier flags.
  std::uint8_t queueing_indicator{queue_on_throttle}; ///< Throttle queueing preference; see `queue_on_throttle`.
  std::uint16_t kill_reason{}; ///< Kill† reason code; see `client_cancel` and `disconnect_cancel`.
  std::uint16_t error_code{}; ///< Reject† Error Code; see `reject_code`.
  std::uint16_t rejected_message_id{std::numeric_limits<std::uint16_t>::max()}; ///< Template ID of the rejected request.
  std::uint32_t logical_access_id{}; ///< Logical access ID†.
  std::uint16_t partition_id{}; ///< Partition ID†.
  std::uint32_t last_sequence{}; ///< Client's processed watermark† on Logon† or inclusive end of a Replay gap†.
  std::uint32_t first_sequence{}; ///< Inclusive start of the missing range in a Replay gap†.
  std::uint32_t execution_id{}; ///< Execution ID†.
  bool has_optional_groups{}; ///< Set on decode when any repeating group contains entries.
};

/// @brief Fixed-capacity frame† storage with the byte count of its valid prefix.
struct Frame {
  std::array<std::byte, max_frame_size> bytes{};
  std::size_t size{}; ///< Valid byte count starting at the TCP length field.

  /// @return The valid prefix for reading or sending. The view borrows the frame†.
  std::span<const std::byte> view() const {
    return std::span<const std::byte>(bytes).first(size);
  }
};

namespace detail {

/// @brief Converts an integer bit pattern between host and little-endian byte order.
template <std::unsigned_integral T>
T little_endian(T bits) {
  static_assert(std::endian::native == std::endian::little ||
                std::endian::native == std::endian::big);
  if constexpr (std::endian::native == std::endian::big)
    return std::byteswap(bits);
  return bits;
}

/// @brief Loads an unaligned wire integer, preserving signed null bit patterns.
/// @pre The caller has validated that the field fits inside bytes.
template <std::integral T>
T load(std::span<const std::byte> bytes, std::size_t offset) {
  std::make_unsigned_t<T> bits;
  std::memcpy(&bits, bytes.data() + offset, sizeof(bits));
  return std::bit_cast<T>(little_endian(bits));
}

/// @brief Writes a wire integer at an unaligned offset.
/// @pre The caller has reserved space for the field.
template <std::integral T>
void store(std::span<std::byte> bytes, std::size_t offset, T value) {
  const auto bits = little_endian(std::bit_cast<std::make_unsigned_t<T>>(value));
  std::memcpy(bytes.data() + offset, &bits, sizeof(bits));
}

/// @brief Writes all eight bytes of a padded firm† field.
inline void store_firm(std::span<std::byte> bytes, const Firm &firm) {
  std::memcpy(bytes.data(), firm.data(), firm.size());
}

/// @brief Copies the fixed-width venue field, including its wire padding.
inline Firm load_firm(std::span<const std::byte> bytes) {
  Firm firm{};
  std::memcpy(firm.data(), bytes.data(), firm.size());
  return firm;
}

/// Values emitted by the demo for mandatory order-entry† and execution fields.
constexpr std::int32_t execution_short_code = 1; ///< MiFID execution-decision short code placeholder.
constexpr std::uint8_t dealing_on_own_account = 1; ///< MiFID trading capacity: dealing on own account.
constexpr std::uint8_t house_account = 2; ///< Wire account type: house.
constexpr std::uint8_t continuous_phase = 1; ///< Continuous trading phase code.
constexpr std::uint8_t conventional_trade = 1; ///< Conventional trade-type code.

/// Version and schema IDs for the exchange codecs.
/// @details `oeg_version` is the SBE† version field from the v354 binary schema†.
constexpr std::uint16_t oeg_version = 354;
constexpr std::uint16_t replay_schema = 1; ///< Local schema ID for replay† control templates.
constexpr std::uint16_t replay_version = 1; ///< Local version for replay† control templates.
/// Each repeating group starts with a one-byte block length followed by a one-byte count.
constexpr std::size_t group_header_size = 2; ///< Bytes in each repeating-group header.
constexpr std::size_t group_count_offset = 1; ///< Offset of the entry-count byte within that header.

/// @brief Fixed-block size and ordered repeating-group block widths for one template.
struct Layout {
  std::uint16_t size; ///< SBE† fixed block length, excluding envelope and repeating groups.
  std::span<const std::uint8_t> groups{}; ///< Block width expected in each two-byte group header.
  std::uint16_t schema{}; ///< SBE† schema ID (0 for Optiq† OEG; local for replay†).
  std::uint16_t version{oeg_version}; ///< SBE† version (v354 binary schema† or local replay†).

  /// @return Inclusive wire length when all optional groups are empty.
  constexpr std::size_t encoded_size() const { return header_size + size + group_header_size * groups.size(); }
};

/// Bytes per entry from the v354 binary schema†.
/// Each group header carries this width even when its entry count is zero.
/// OptionalFields and ClearingFields vary by template.
namespace group_width {
inline constexpr std::uint8_t free_text_section = 18; ///< FreeTextSection entry width.
inline constexpr std::uint8_t mifid_shortcodes = 12; ///< MiFIDShortcodes entry width.
inline constexpr std::uint8_t new_order_optional_fields = 50; ///< NewOrder OptionalFields entry width.
inline constexpr std::uint8_t new_order_clearing_fields = 35; ///< NewOrder ClearingFields entry width.
inline constexpr std::uint8_t not_used_group_1 = 0; ///< Placeholder unused group (zero-width).
inline constexpr std::uint8_t not_used_group_2 = 0; ///< Placeholder unused group (zero-width).
inline constexpr std::uint8_t additional_infos = 16; ///< AdditionalInfos entry width.
inline constexpr std::uint8_t optional_ids = 4; ///< OptionalFields / LP ID (one uint32_t).
inline constexpr std::uint8_t mifid_fields = 9; ///< MiFIDFields entry width.
inline constexpr std::uint8_t optional_fields_fill = 32; ///< Fill OptionalFields entry width.
inline constexpr std::uint8_t strategy_fields = 41; ///< StrategyFields entry width.
inline constexpr std::uint8_t optional_fields_derivatives = 17; ///< OptionalFieldsDerivatives entry width.
inline constexpr std::uint8_t replace_optional_fields = 34; ///< CancelReplace OptionalFields entry width.
inline constexpr std::uint8_t replace_clearing_fields = 33; ///< CancelReplace ClearingFields entry width.
inline constexpr std::uint8_t collar_fields = 9; ///< CollarFields entry width.
} // namespace group_width

/// @name Repeating groups in v354 binary schema† wire order
/// @{
inline constexpr std::uint8_t new_order_groups[]{
    group_width::free_text_section, group_width::mifid_shortcodes, group_width::new_order_optional_fields,
    group_width::new_order_clearing_fields, group_width::not_used_group_1, group_width::not_used_group_2,
    group_width::additional_infos, group_width::optional_ids};
inline constexpr std::uint8_t ack_kill_groups[]{group_width::mifid_fields};
inline constexpr std::uint8_t fill_groups[]{
    group_width::optional_fields_fill, group_width::strategy_fields, group_width::mifid_fields,
    group_width::optional_fields_derivatives};
inline constexpr std::uint8_t replace_groups[]{
    group_width::free_text_section, group_width::replace_optional_fields, group_width::replace_clearing_fields,
    group_width::not_used_group_1, group_width::not_used_group_2, group_width::additional_infos};
inline constexpr std::uint8_t reject_groups[]{group_width::collar_fields, group_width::mifid_fields};
inline constexpr std::uint8_t cancel_groups[]{group_width::not_used_group_1, group_width::not_used_group_2};
/// @}
inline constexpr Firm exchange_id{'C', 'T'}; ///< Demo exchange firm† identity on Logon† replies.
constexpr std::uint8_t null_byte = std::numeric_limits<std::uint8_t>::max(); ///< Optiq† uint8 wire null.
constexpr std::uint16_t null_short = std::numeric_limits<std::uint16_t>::max(); ///< Optiq† uint16 wire null.
constexpr std::int32_t null_int = std::numeric_limits<std::int32_t>::min(); ///< Optiq† int32 wire null.

/// Wire bytes in each template's fixed body, excluding the TCP length prefix,
/// SBE† header and all repeating groups. This is the SBE† header's blockLength field.
namespace block_length {
/// @name Optiq† OEG v354 binary schema† templates
/// @{
inline constexpr std::uint16_t new_order = 74;
inline constexpr std::uint16_t ack = 133;
inline constexpr std::uint16_t fill = 118;
inline constexpr std::uint16_t kill = 100;
inline constexpr std::uint16_t cancel_replace = 83;
inline constexpr std::uint16_t reject = 95;
inline constexpr std::uint16_t cancel_request = 60;
inline constexpr std::uint16_t logon = 19;
inline constexpr std::uint16_t logon_ack = 12;
inline constexpr std::uint16_t logon_reject = 17;
/// @}

/// @name Compute Trade replay† extension
/// @{
inline constexpr std::uint16_t confirm = 4;         ///< Client's confirmed private sequence†.
inline constexpr std::uint16_t replay_complete = 4; ///< Private sequence† through which replay† is complete.
inline constexpr std::uint16_t replay_gap = 8;      ///< First and last missing private sequences†.
/// @}
} // namespace block_length

/// @brief Selects the required layout, including the schema and version.
/// @throws std::invalid_argument If the template is outside the implemented subset.
constexpr Layout layout(Template type) {
  switch (type) {
  case Template::NewOrder:
    return {block_length::new_order, new_order_groups};
  case Template::Ack:
    return {block_length::ack, ack_kill_groups};
  case Template::Fill:
    return {block_length::fill, fill_groups};
  case Template::Kill:
    return {block_length::kill, ack_kill_groups};
  case Template::CancelReplace:
    return {block_length::cancel_replace, replace_groups};
  case Template::Reject:
    return {block_length::reject, reject_groups};
  case Template::CancelRequest:
    return {block_length::cancel_request, cancel_groups};
  case Template::Logon:
    return {block_length::logon};
  case Template::LogonAck:
    return {block_length::logon_ack};
  case Template::LogonReject:
    return {block_length::logon_reject};
  case Template::Confirm:
    return {block_length::confirm, {}, replay_schema, replay_version};
  case Template::ReplayComplete:
    return {block_length::replay_complete, {}, replay_schema, replay_version};
  case Template::ReplayGap:
    return {block_length::replay_gap, {}, replay_schema, replay_version};
  }
  throw std::invalid_argument("unsupported OEG template ID");
}

/// @brief Encodes the sequence, firm† and first timestamp in common private bodies.
inline void private_common(std::span<std::byte> body, const Message &message) {
  store(body, offset::common::sequence, message.sequence);
  store_firm(body.subspan(offset::common::firm), message.firm);
  store(body, offset::common::time, message.time);
}

/// @brief Writes the Ack†, Kill† or Reject† common fields and marks unmeasured timings null.
inline void private_reply(std::span<std::byte> body, const Message &message) {
  private_common(body, message);
  store(body, offset::private_reply::gateway_in_from_member, null_order_id);
  store(body, offset::private_reply::gateway_out_to_matcher, null_order_id);
  store(body, offset::private_reply::book_in_time, message.book_in_time);
  store(body, offset::private_reply::book_out_time, null_order_id);
  store(body, offset::private_reply::gateway_in_from_matcher, null_order_id);
  store(body, offset::private_reply::gateway_out_to_member, null_order_id);
  store(body, offset::private_reply::client_order_id, message.client_order_id);
}

/// @brief Reads the prefix shared by application requests and private replies†.
inline void read_private_common(Message &message,
                                std::span<const std::byte> body) {
  message.sequence = load<std::uint32_t>(body, offset::common::sequence);
  message.firm = load_firm(body.subspan(offset::common::firm));
  message.time = load<std::uint64_t>(body, offset::common::time);
}

/// @brief Writes the instrument†, market model, side and order type at a template-specific offset.
inline void request_instrument(std::span<std::byte> body, std::size_t base,
                               const Message &message) {
  store(body, base, message.instrument);
  store(body, base + offset::instrument::emm, message.emm);
  store(body, base + offset::instrument::side, static_cast<std::uint8_t>(message.side));
  store(body, base + offset::instrument::order_type, message.order_type);
}

/// @brief Reads the request instrument† fields from the specified block offset.
inline void read_request_instrument(Message &message,
                                    std::span<const std::byte> body,
                                    std::size_t base) {
  message.instrument = load<std::uint32_t>(body, base);
  message.emm = load<std::uint8_t>(body, base + offset::instrument::emm);
  message.side = static_cast<Side>(load<std::uint8_t>(body, base + offset::instrument::side));
  message.order_type = load<std::uint8_t>(body, base + offset::instrument::order_type);
}

} // namespace detail

/// @brief Largest ordinary private reply† produced by this encoder, with empty groups.
/// The handoff can reserve each record before the book† is committed.
inline constexpr auto max_reply_size = std::max({
    detail::layout(Template::Ack).encoded_size(), detail::layout(Template::Fill).encoded_size(),
    detail::layout(Template::Kill).encoded_size(), detail::layout(Template::Reject).encoded_size()});
static_assert(max_reply_size <= max_frame_size);

/// @brief Validates the inclusive TCP frame† length in a complete envelope header.
/// @return Declared frame† size. Its body may still be arriving on the socket.
/// @throws std::invalid_argument If the envelope header is incomplete or the length is out of bounds.
inline std::size_t frame_length(std::span<const std::byte> bytes) {
  if (bytes.size() < header_size) {
    throw std::invalid_argument("incomplete OEG header");
  }
  const auto length = detail::load<std::uint16_t>(bytes, offset::envelope::length);
  if (length < header_size || length > max_frame_size) {
    throw std::invalid_argument("invalid OEG frame length");
  }
  return length;
}

/// @brief Encodes one message into caller-owned frame† storage.
/// @param message Message whose template selects the layout.
/// @param[out] frame Destination with a fully written valid prefix and empty repeating groups.
/// @details Bytes past the encoded prefix may retain earlier contents.
inline void encode_into(const Message &message, Frame &frame) {
  using namespace detail;
  const auto description = layout(message.type);
  frame.size = description.encoded_size();
  const auto bytes = std::span(frame.bytes).first(frame.size);
  store(bytes, offset::envelope::length, static_cast<std::uint16_t>(frame.size));
  store(bytes, offset::envelope::block_length, description.size);
  store(bytes, offset::envelope::template_id, static_cast<std::uint16_t>(message.type));
  store(bytes, offset::envelope::schema_id, description.schema);
  store(bytes, offset::envelope::version, description.version);
  auto body = bytes.subspan(header_size, description.size);
  auto group_offset = header_size + description.size;
  for (const auto group : description.groups) {
    store<std::uint16_t>(bytes, group_offset, group); // Block length and zero count.
    group_offset += group_header_size;
  }

  switch (message.type) {
  case Template::NewOrder:
    private_common(body, message);
    store(body, offset::entry::client_order_id, message.client_order_id);
    request_instrument(body, offset::entry::instrument, message);
    store(body, offset::entry::time_in_force, message.time_in_force);
    store(body, offset::entry::price, message.price);
    store(body, offset::entry::quantity, message.quantity);
    store(body, offset::entry::execution_short_code, execution_short_code);
    store(body, offset::entry::trading_capacity, dealing_on_own_account);
    store(body, offset::entry::account_type, house_account);
    store(body, offset::entry::liquidity_provider_role, null_byte);
    store(body, offset::entry::execution_instruction, message.execution_instruction);
    store(body, offset::entry::dark_execution_instruction, message.dark_execution_instruction);
    store(body, offset::entry::mifid_indicators, std::uint8_t{0});
    store(body, offset::entry::self_trade_prevention_id, null_short);
    store(body, offset::entry::non_executing_client_id, null_short);
    store(body, offset::entry::ioi_id, null_client_order_id);
    break;
  case Template::CancelRequest:
  case Template::CancelReplace:
    private_common(body, message);
    store(body, offset::amend::execution_short_code, execution_short_code);
    store(body, offset::amend::client_short_code, null_int);
    store(body, offset::amend::client_order_id, message.client_order_id);
    store(body, offset::amend::order_id, message.order_id);
    store(body, offset::amend::original_client_order_id, message.original_client_order_id);
    if (message.type == Template::CancelRequest) {
      request_instrument(body, offset::cancel::instrument, message);
      store(body, offset::cancel::order_category, message.order_category);
    } else {
      store(body, offset::replace::price, message.price);
      store(body, offset::replace::quantity, message.quantity);
      request_instrument(body, offset::replace::instrument, message);
      store(body, offset::replace::time_in_force, message.time_in_force);
      store(body, offset::replace::account_type, null_byte);
      store(body, offset::replace::liquidity_provider_role, null_byte);
      store(body, offset::replace::execution_instruction, message.execution_instruction);
      store(body, offset::replace::dark_execution_instruction, message.dark_execution_instruction);
      store(body, offset::replace::mifid_indicators, std::uint8_t{0});
      store(body, offset::replace::self_trade_prevention_id, null_short);
    }
    break;
  case Template::Ack:
    private_reply(body, message);
    store(body, offset::ack::original_client_order_id, message.original_client_order_id);
    store(body, offset::ack::instrument, message.instrument);
    store(body, offset::ack::emm, message.emm);
    store(body, offset::ack::side, static_cast<std::uint8_t>(message.side));
    store(body, offset::ack::ack_type, message.ack_type);
    store(body, offset::ack::phase, continuous_phase);
    store(body, offset::ack::order_id, message.order_id);
    store(body, offset::ack::priority, message.priority);
    store(body, offset::ack::price, message.price);
    store(body, offset::ack::quantity, message.quantity);
    store(body, offset::ack::qualifiers, message.ack_qualifiers);
    store(body, offset::ack::tolerable_price, null_client_order_id);
    break;
  case Template::Fill:
    private_common(body, message);
    store(body, offset::fill::book_out_time, null_order_id);
    store(body, offset::fill::gateway_in_from_matcher, null_order_id);
    store(body, offset::fill::gateway_out_to_member, null_order_id);
    store(body, offset::fill::client_order_id, null_client_order_id);
    store(body, offset::fill::instrument, message.instrument);
    store(body, offset::fill::emm, message.emm);
    store(body, offset::fill::side, static_cast<std::uint8_t>(message.side));
    store(body, offset::fill::trade_type, conventional_trade);
    store(body, offset::fill::trade_qualifier, message.trade_qualifier);
    store(body, offset::fill::order_id, message.order_id);
    store(body, offset::fill::execution_price, message.price);
    store(body, offset::fill::execution_quantity, message.quantity);
    store(body, offset::fill::leaves, message.leaves);
    store(body, offset::fill::execution_id, message.execution_id);
    store(body, offset::fill::execution_phase, continuous_phase);
    store(body, offset::fill::lis_transaction_id, null_sequence);
    store(body, offset::fill::escb_membership, null_byte);
    store(body, offset::fill::trade_unique_id, std::uint64_t{0});
    store(body, offset::fill::trade_unique_id + sizeof(std::uint64_t), std::uint64_t{0});
    break;
  case Template::Kill:
    private_reply(body, message);
    store(body, offset::kill::original_client_order_id, message.original_client_order_id);
    store(body, offset::kill::order_id, message.order_id);
    store(body, offset::kill::instrument, message.instrument);
    store(body, offset::kill::emm, message.emm);
    store(body, offset::kill::reason, message.kill_reason);
    store(body, offset::kill::qualifiers, message.ack_qualifiers);
    break;
  case Template::Reject:
    private_reply(body, message);
    store(body, offset::reject::order_id, message.order_id);
    store(body, offset::reject::instrument, message.instrument);
    store(body, offset::reject::emm, message.emm);
    store(body, offset::reject::deprecated_rejected_message, null_byte);
    store(body, offset::reject::error_code, message.error_code);
    store(body, offset::reject::rejected_message_id, message.rejected_message_id);
    store(body, offset::reject::qualifiers, message.ack_qualifiers);
    break;
  case Template::Logon:
    store(body, offset::logon::access, message.logical_access_id);
    store(body, offset::logon::partition, message.partition_id);
    store(body, offset::logon::last_sequence, message.last_sequence);
    store(body, offset::logon::software_provider, std::uint64_t{0});
    store(body, offset::logon::queueing_indicator, message.queueing_indicator);
    break;
  case Template::LogonAck:
    store_firm(body, exchange_id);
    store(body, offset::logon_ack::sequence, message.sequence);
    break;
  case Template::LogonReject:
    store_firm(body, exchange_id);
    store(body, offset::logon_reject::reason, message.logon_reject_code);
    store(body, offset::logon_reject::sequence, message.sequence);
    store(body, offset::logon_reject::last_sequence, message.last_sequence);
    break;
  case Template::Confirm:
  case Template::ReplayComplete:
    store(body, 0, message.sequence);
    break;
  case Template::ReplayGap:
    store(body, offset::replay_gap::first_sequence, message.first_sequence);
    store(body, offset::replay_gap::last_sequence, message.last_sequence);
    break;
  }
}

/// @return A new frame† value containing the encoded message.
inline Frame encode(const Message &message) {
  Frame frame;
  encode_into(message, frame);
  return frame;
}

/// @brief Decodes a complete frame† and validates its envelope, layout and group boundaries.
/// @param bytes Exactly one whole frame†, including the TCP length prefix.
/// @return The supported fields and whether any optional group contained entries.
/// @throws std::invalid_argument If framing, layout or replay†-control sequence values are invalid.
/// @details The gateway† separately validates application fields such as side, firm† and order attributes.
inline Message decode(std::span<const std::byte> bytes) {
  using namespace detail;
  const auto length = frame_length(bytes);
  const auto type = static_cast<Template>(load<std::uint16_t>(bytes, offset::envelope::template_id));
  const auto description = layout(type);
  if (length != bytes.size() || length < header_size + description.size ||
      load<std::uint16_t>(bytes, offset::envelope::block_length) != description.size ||
      load<std::uint16_t>(bytes, offset::envelope::schema_id) != description.schema ||
      load<std::uint16_t>(bytes, offset::envelope::version) != description.version) {
    throw std::invalid_argument("unexpected OEG block, schema or version");
  }
  const auto body = bytes.subspan(header_size, description.size);
  Message message{.type = type};
  auto position = header_size + description.size;
  for (const auto width : description.groups) {
    if (position + group_header_size > bytes.size() ||
        load<std::uint8_t>(bytes, position) != width) {
      throw std::invalid_argument("invalid OEG group dimensions");
    }
    const auto count = load<std::uint8_t>(bytes, position + group_count_offset);
    position += group_header_size + static_cast<std::size_t>(width) * count;
    if ((width == 0 && count != 0) || position > bytes.size()) {
      throw std::invalid_argument("invalid OEG group count");
    }
    message.has_optional_groups |= count != 0;
  }
  if (position != bytes.size()) {
    throw std::invalid_argument("trailing OEG bytes");
  }

  switch (type) {
  case Template::NewOrder:
    read_private_common(message, body);
    message.client_order_id = load<std::int64_t>(body, offset::entry::client_order_id);
    read_request_instrument(message, body, offset::entry::instrument);
    message.time_in_force = load<std::uint8_t>(body, offset::entry::time_in_force);
    message.price = load<std::int64_t>(body, offset::entry::price);
    message.quantity = load<std::uint64_t>(body, offset::entry::quantity);
    message.execution_instruction = load<std::uint8_t>(body, offset::entry::execution_instruction);
    message.dark_execution_instruction = load<std::uint8_t>(body, offset::entry::dark_execution_instruction);
    break;
  case Template::CancelRequest:
  case Template::CancelReplace:
    read_private_common(message, body);
    message.client_order_id = load<std::int64_t>(body, offset::amend::client_order_id);
    message.order_id = load<std::uint64_t>(body, offset::amend::order_id);
    message.original_client_order_id = load<std::int64_t>(body, offset::amend::original_client_order_id);
    if (type == Template::CancelRequest) {
      read_request_instrument(message, body, offset::cancel::instrument);
      message.order_category = load<std::uint8_t>(body, offset::cancel::order_category);
    } else {
      message.price = load<std::int64_t>(body, offset::replace::price);
      message.quantity = load<std::uint64_t>(body, offset::replace::quantity);
      read_request_instrument(message, body, offset::replace::instrument);
      message.time_in_force = load<std::uint8_t>(body, offset::replace::time_in_force);
      message.execution_instruction = load<std::uint8_t>(body, offset::replace::execution_instruction);
      message.dark_execution_instruction = load<std::uint8_t>(body, offset::replace::dark_execution_instruction);
    }
    break;
  case Template::Ack:
    read_private_common(message, body);
    message.book_in_time = load<std::uint64_t>(body, offset::private_reply::book_in_time);
    message.client_order_id = load<std::int64_t>(body, offset::private_reply::client_order_id);
    message.original_client_order_id = load<std::int64_t>(body, offset::ack::original_client_order_id);
    message.instrument = load<std::uint32_t>(body, offset::ack::instrument);
    message.emm = load<std::uint8_t>(body, offset::ack::emm);
    message.side = static_cast<Side>(load<std::uint8_t>(body, offset::ack::side));
    message.ack_type = load<std::uint8_t>(body, offset::ack::ack_type);
    message.order_id = load<std::uint64_t>(body, offset::ack::order_id);
    message.priority = load<std::uint64_t>(body, offset::ack::priority);
    message.price = load<std::int64_t>(body, offset::ack::price);
    message.quantity = load<std::uint64_t>(body, offset::ack::quantity);
    message.ack_qualifiers = load<std::uint8_t>(body, offset::ack::qualifiers);
    break;
  case Template::Fill:
    read_private_common(message, body);
    message.client_order_id = load<std::int64_t>(body, offset::fill::client_order_id);
    message.instrument = load<std::uint32_t>(body, offset::fill::instrument);
    message.emm = load<std::uint8_t>(body, offset::fill::emm);
    message.side = static_cast<Side>(load<std::uint8_t>(body, offset::fill::side));
    message.trade_qualifier = load<std::uint8_t>(body, offset::fill::trade_qualifier);
    message.order_id = load<std::uint64_t>(body, offset::fill::order_id);
    message.price = load<std::int64_t>(body, offset::fill::execution_price);
    message.quantity = load<std::uint64_t>(body, offset::fill::execution_quantity);
    message.leaves = load<std::uint64_t>(body, offset::fill::leaves);
    message.execution_id = load<std::uint32_t>(body, offset::fill::execution_id);
    break;
  case Template::Kill:
    read_private_common(message, body);
    message.book_in_time = load<std::uint64_t>(body, offset::private_reply::book_in_time);
    message.client_order_id = load<std::int64_t>(body, offset::private_reply::client_order_id);
    message.original_client_order_id = load<std::int64_t>(body, offset::kill::original_client_order_id);
    message.order_id = load<std::uint64_t>(body, offset::kill::order_id);
    message.instrument = load<std::uint32_t>(body, offset::kill::instrument);
    message.emm = load<std::uint8_t>(body, offset::kill::emm);
    message.kill_reason = load<std::uint16_t>(body, offset::kill::reason);
    message.ack_qualifiers = load<std::uint8_t>(body, offset::kill::qualifiers);
    break;
  case Template::Reject:
    read_private_common(message, body);
    message.book_in_time = load<std::uint64_t>(body, offset::private_reply::book_in_time);
    message.client_order_id = load<std::int64_t>(body, offset::private_reply::client_order_id);
    message.order_id = load<std::uint64_t>(body, offset::reject::order_id);
    message.instrument = load<std::uint32_t>(body, offset::reject::instrument);
    message.emm = load<std::uint8_t>(body, offset::reject::emm);
    message.error_code = load<std::uint16_t>(body, offset::reject::error_code);
    message.rejected_message_id = load<std::uint16_t>(body, offset::reject::rejected_message_id);
    message.ack_qualifiers = load<std::uint8_t>(body, offset::reject::qualifiers);
    break;
  case Template::Logon:
    message.logical_access_id = load<std::uint32_t>(body, offset::logon::access);
    message.partition_id = load<std::uint16_t>(body, offset::logon::partition);
    message.last_sequence = load<std::uint32_t>(body, offset::logon::last_sequence);
    message.queueing_indicator = load<std::uint8_t>(body, offset::logon::queueing_indicator);
    break;
  case Template::LogonAck:
    message.sequence = load<std::uint32_t>(body, offset::logon_ack::sequence);
    break;
  case Template::LogonReject:
    message.logon_reject_code = load<std::uint8_t>(body, offset::logon_reject::reason);
    message.sequence = load<std::uint32_t>(body, offset::logon_reject::sequence);
    message.last_sequence = load<std::uint32_t>(body, offset::logon_reject::last_sequence);
    break;
  case Template::Confirm:
  case Template::ReplayComplete:
    message.sequence = load<std::uint32_t>(body, 0);
    if (message.sequence == null_sequence) {
      throw std::invalid_argument("invalid session-control sequence");
    }
    break;
  case Template::ReplayGap:
    message.first_sequence = load<std::uint32_t>(body, offset::replay_gap::first_sequence);
    message.last_sequence = load<std::uint32_t>(body, offset::replay_gap::last_sequence);
    if (message.first_sequence == 0 ||
        message.first_sequence > message.last_sequence ||
        message.last_sequence == null_sequence) {
      throw std::invalid_argument("invalid replay gap");
    }
    break;
  }
  return message;
}

} // namespace compute_trade::optiq
