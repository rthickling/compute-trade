/// @file
/// @brief Byte offsets shared by the encoder and decoder for the supported Optiq† [v354 binary schema](../../docs/glossary.md#v354-binary-schema) and local replay† templates.
/// Each offset starts at the fixed body, except envelope fields (start of frame†) and instrument†
/// fields (start of Symbol Index). See the [wire contract](../../docs/architecture.md#tcp-contract).
#pragma once

#include <cstddef>

namespace compute_trade::optiq::offset {

namespace envelope {
inline constexpr std::size_t length = 0, block_length = 2, template_id = 4, schema_id = 6;
inline constexpr std::size_t version = 8;
}

namespace common {
inline constexpr std::size_t sequence = 0, firm = 4, time = 12;
}

namespace private_reply {
inline constexpr std::size_t gateway_in_from_member = 20, gateway_out_to_matcher = 28;
inline constexpr std::size_t book_in_time = 36, book_out_time = 44, gateway_in_from_matcher = 52;
inline constexpr std::size_t gateway_out_to_member = 60, client_order_id = 68;
}

namespace instrument {
inline constexpr std::size_t emm = 4, side = 5, order_type = 6;
}

namespace entry {
inline constexpr std::size_t client_order_id = 20, instrument = 28, time_in_force = 35, price = 36;
inline constexpr std::size_t quantity = 44, execution_short_code = 52, trading_capacity = 56;
inline constexpr std::size_t account_type = 57, liquidity_provider_role = 58;
inline constexpr std::size_t execution_instruction = 59, dark_execution_instruction = 60;
inline constexpr std::size_t mifid_indicators = 61, self_trade_prevention_id = 62;
inline constexpr std::size_t non_executing_client_id = 64, ioi_id = 66;
}

namespace amend {
inline constexpr std::size_t execution_short_code = 20, client_short_code = 24;
inline constexpr std::size_t client_order_id = 28, order_id = 36, original_client_order_id = 44;
}

namespace cancel {
inline constexpr std::size_t instrument = 52, order_category = 59;
}

namespace replace {
inline constexpr std::size_t price = 52, quantity = 60, instrument = 68, time_in_force = 75;
inline constexpr std::size_t account_type = 76, liquidity_provider_role = 77;
inline constexpr std::size_t execution_instruction = 78, dark_execution_instruction = 79;
inline constexpr std::size_t mifid_indicators = 80, self_trade_prevention_id = 81;
}

namespace ack {
inline constexpr std::size_t original_client_order_id = 76, instrument = 84, emm = 88, side = 89;
inline constexpr std::size_t ack_type = 90, phase = 91, order_id = 92, priority = 100, price = 108;
inline constexpr std::size_t quantity = 116, qualifiers = 124, tolerable_price = 125;
}

namespace fill {
inline constexpr std::size_t book_out_time = 20, gateway_in_from_matcher = 28;
inline constexpr std::size_t gateway_out_to_member = 36, client_order_id = 44, instrument = 52;
inline constexpr std::size_t emm = 56, side = 57, trade_type = 58, trade_qualifier = 59;
inline constexpr std::size_t order_id = 60, execution_price = 68, execution_quantity = 76;
inline constexpr std::size_t leaves = 84, execution_id = 92, execution_phase = 96;
inline constexpr std::size_t lis_transaction_id = 97, escb_membership = 101, trade_unique_id = 102;
}

namespace kill {
inline constexpr std::size_t original_client_order_id = 76, order_id = 84, instrument = 92;
inline constexpr std::size_t emm = 96, reason = 97, qualifiers = 99;
}

namespace reject {
inline constexpr std::size_t order_id = 76, instrument = 84, emm = 88;
inline constexpr std::size_t deprecated_rejected_message = 89, error_code = 90;
inline constexpr std::size_t rejected_message_id = 92, qualifiers = 94;
}

namespace logon {
inline constexpr std::size_t access = 0, partition = 4, last_sequence = 6, software_provider = 10;
inline constexpr std::size_t queueing_indicator = 18;
}

namespace logon_ack {
inline constexpr std::size_t sequence = 8;
}

namespace logon_reject {
inline constexpr std::size_t reason = 8, sequence = 9, last_sequence = 13;
}

namespace replay_gap {
inline constexpr std::size_t first_sequence = 0, last_sequence = 4;
}

} // namespace compute_trade::optiq::offset
