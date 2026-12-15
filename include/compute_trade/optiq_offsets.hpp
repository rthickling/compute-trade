/// @file
/// @brief Byte offsets shared by the encoder and decoder for the supported Optiq† [v354 binary schema](../../docs/glossary.md#v354-binary-schema) and local replay† templates.
/// Each offset starts at the fixed body, except envelope fields (start of frame†) and instrument†
/// fields (start of Symbol Index). See the [wire contract](../../docs/architecture.md#tcp-contract).
#pragma once

#include <cstddef>

namespace compute_trade::optiq::offset {

namespace envelope {
inline constexpr std::size_t length = 0;
inline constexpr std::size_t block_length = 2; ///< SBE† fixed-block size.
inline constexpr std::size_t template_id = 4;
inline constexpr std::size_t schema_id = 6;
inline constexpr std::size_t version = 8;
}

namespace common {
inline constexpr std::size_t sequence = 0; ///< Private sequence† on replies; template-specific otherwise.
inline constexpr std::size_t firm = 4; ///< Firm†.
inline constexpr std::size_t time = 12; ///< Trade Time† on a Fill†; first private timestamp otherwise.
}

namespace private_reply {
inline constexpr std::size_t gateway_in_from_member = 20; ///< OEG ingress from the member.
inline constexpr std::size_t gateway_out_to_matcher = 28; ///< OEG egress toward the matcher†.
inline constexpr std::size_t book_in_time = 36; ///< Book IN Time†.
inline constexpr std::size_t book_out_time = 44; ///< Matcher† egress timestamp.
inline constexpr std::size_t gateway_in_from_matcher = 52; ///< OEG ingress from the matcher†.
inline constexpr std::size_t gateway_out_to_member = 60; ///< OEG egress to the member.
inline constexpr std::size_t client_order_id = 68; ///< Client order ID†.
}

namespace instrument {
inline constexpr std::size_t emm = 4; ///< Exchange market mechanism.
inline constexpr std::size_t side = 5;
inline constexpr std::size_t order_type = 6; ///< Limit order† and related wire codes.
}

namespace entry {
inline constexpr std::size_t client_order_id = 20; ///< Client order ID†.
inline constexpr std::size_t instrument = 28; ///< Instrument†.
inline constexpr std::size_t time_in_force = 35; ///< Order validity period.
inline constexpr std::size_t price = 36;
inline constexpr std::size_t quantity = 44;
inline constexpr std::size_t execution_short_code = 52; ///< MiFID execution-decision short code.
inline constexpr std::size_t trading_capacity = 56; ///< MiFID trading capacity.
inline constexpr std::size_t account_type = 57; ///< Wire account classification.
inline constexpr std::size_t liquidity_provider_role = 58; ///< Liquidity-provider role code.
inline constexpr std::size_t execution_instruction = 59; ///< Execution-instruction bitmap.
inline constexpr std::size_t dark_execution_instruction = 60; ///< Dark-execution instruction bitmap.
inline constexpr std::size_t mifid_indicators = 61; ///< MiFID indicators bitmap.
inline constexpr std::size_t self_trade_prevention_id = 62; ///< Self-trade prevention identifier.
inline constexpr std::size_t non_executing_client_id = 64; ///< Non-executing client short code.
inline constexpr std::size_t ioi_id = 66; ///< Indication-of-interest identifier.
}

namespace amend {
inline constexpr std::size_t execution_short_code = 20; ///< MiFID execution-decision short code.
inline constexpr std::size_t client_short_code = 24; ///< MiFID client short code.
inline constexpr std::size_t client_order_id = 28; ///< Client order ID† of this request.
inline constexpr std::size_t order_id = 36; ///< Exchange order ID†.
inline constexpr std::size_t original_client_order_id = 44; ///< Client order ID† of the order being amended.
}

namespace cancel {
inline constexpr std::size_t instrument = 52; ///< Instrument†.
inline constexpr std::size_t order_category = 59; ///< Lit versus dark order category.
}

namespace replace {
inline constexpr std::size_t price = 52;
inline constexpr std::size_t quantity = 60;
inline constexpr std::size_t instrument = 68; ///< Instrument†.
inline constexpr std::size_t time_in_force = 75; ///< Order validity period.
inline constexpr std::size_t account_type = 76; ///< Wire account classification.
inline constexpr std::size_t liquidity_provider_role = 77; ///< Liquidity-provider role code.
inline constexpr std::size_t execution_instruction = 78; ///< Execution-instruction bitmap.
inline constexpr std::size_t dark_execution_instruction = 79; ///< Dark-execution instruction bitmap.
inline constexpr std::size_t mifid_indicators = 80; ///< MiFID indicators bitmap.
inline constexpr std::size_t self_trade_prevention_id = 81; ///< Self-trade prevention identifier.
}

namespace ack {
inline constexpr std::size_t original_client_order_id = 76; ///< Client order ID† of the accepted request.
inline constexpr std::size_t instrument = 84; ///< Instrument†.
inline constexpr std::size_t emm = 88; ///< Exchange market mechanism.
inline constexpr std::size_t side = 89;
inline constexpr std::size_t ack_type = 90; ///< Entry versus replace Ack† type.
inline constexpr std::size_t phase = 91; ///< Trading phase at acknowledgement.
inline constexpr std::size_t order_id = 92; ///< Exchange order ID†.
inline constexpr std::size_t priority = 100; ///< Price-time priority† rank.
inline constexpr std::size_t price = 108;
inline constexpr std::size_t quantity = 116;
inline constexpr std::size_t qualifiers = 124; ///< Ack† Qualifiers bitmap.
inline constexpr std::size_t tolerable_price = 125; ///< Collar / tolerable price.
}

namespace fill {
inline constexpr std::size_t book_out_time = 20; ///< Matcher† egress timestamp.
inline constexpr std::size_t gateway_in_from_matcher = 28; ///< OEG ingress from the matcher†.
inline constexpr std::size_t gateway_out_to_member = 36; ///< OEG egress to the member.
inline constexpr std::size_t client_order_id = 44; ///< Client order ID†.
inline constexpr std::size_t instrument = 52; ///< Instrument†.
inline constexpr std::size_t emm = 56; ///< Exchange market mechanism.
inline constexpr std::size_t side = 57;
inline constexpr std::size_t trade_type = 58; ///< Trade-type classification.
inline constexpr std::size_t trade_qualifier = 59; ///< Trade-qualifier flags.
inline constexpr std::size_t order_id = 60; ///< Exchange order ID†.
inline constexpr std::size_t execution_price = 68; ///< Maker† execution price.
inline constexpr std::size_t execution_quantity = 76; ///< Executed quantity.
inline constexpr std::size_t leaves = 84; ///< Leaves†.
inline constexpr std::size_t execution_id = 92; ///< Execution ID†.
inline constexpr std::size_t execution_phase = 96; ///< Trading phase of the execution.
inline constexpr std::size_t lis_transaction_id = 97; ///< Large-in-Scale transaction ID.
inline constexpr std::size_t escb_membership = 101; ///< ESCB membership flag.
inline constexpr std::size_t trade_unique_id = 102; ///< Unique trade identifier.
}

namespace kill {
inline constexpr std::size_t original_client_order_id = 76; ///< Client order ID† of the cancelled request.
inline constexpr std::size_t order_id = 84; ///< Exchange order ID†.
inline constexpr std::size_t instrument = 92; ///< Instrument†.
inline constexpr std::size_t emm = 96; ///< Exchange market mechanism.
inline constexpr std::size_t reason = 97; ///< Kill† reason code.
inline constexpr std::size_t qualifiers = 99; ///< Ack† Qualifiers bitmap reused on Kill†.
}

namespace reject {
inline constexpr std::size_t order_id = 76; ///< Exchange order ID† supplied on the request, if any.
inline constexpr std::size_t instrument = 84; ///< Instrument†.
inline constexpr std::size_t emm = 88; ///< Exchange market mechanism.
inline constexpr std::size_t deprecated_rejected_message = 89; ///< Deprecated rejected-message code.
inline constexpr std::size_t error_code = 90; ///< Reject† Error Code.
inline constexpr std::size_t rejected_message_id = 92; ///< Template ID of the rejected request.
inline constexpr std::size_t qualifiers = 94; ///< Ack† Qualifiers bitmap reused on Reject†.
}

namespace logon {
inline constexpr std::size_t access = 0; ///< Logical access ID†.
inline constexpr std::size_t partition = 4; ///< Partition ID†.
inline constexpr std::size_t last_sequence = 6; ///< Last processed private sequence† (watermark†).
inline constexpr std::size_t software_provider = 10; ///< Software-provider identity field.
inline constexpr std::size_t queueing_indicator = 18; ///< Throttle queueing preference.
}

namespace logon_ack {
inline constexpr std::size_t sequence = 8; ///< Last accepted inbound sequence† (watermark†).
}

namespace logon_reject {
inline constexpr std::size_t reason = 8; ///< LogonReject code.
inline constexpr std::size_t sequence = 9; ///< Last accepted inbound sequence† when known.
inline constexpr std::size_t last_sequence = 13; ///< Last assigned private sequence† when known.
}

namespace replay_gap {
inline constexpr std::size_t first_sequence = 0; ///< Inclusive start of the Replay gap†.
inline constexpr std::size_t last_sequence = 4; ///< Inclusive end of the Replay gap†.
}

} // namespace compute_trade::optiq::offset
