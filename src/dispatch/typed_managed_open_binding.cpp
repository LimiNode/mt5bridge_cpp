/// \file typed_managed_open_binding.cpp
/// \brief Encodes bounded canonical OPEN tuples without recreating source authority.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "typed_managed_open_binding.hpp"
#include "file_store_support.hpp"
#include "managed_quantity.hpp"

#include <mt5bridge/dispatch/managed_broker_volume_mapping.hpp>
#include <mt5bridge/trade/account.h>
#include <mt5bridge/trade/symbol.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <string_view>
#include <utility>

namespace mt5bridge::dispatch {
namespace {

using namespace file_store_support;

/// \brief Reserves one typed OPEN discriminator inside the existing opaque payload.
constexpr std::array<std::uint8_t, 8> kMagic{{'M', 'T', '5', 'T', 'O', 'P', 'E', 'N'}};
/// \brief Recognizes malformed reserved envelopes without reinterpreting them as legacy.
constexpr std::size_t kReservedPrefixBytes = 6;
/// \brief Bounds all inner lengths before field allocation.
constexpr std::size_t kMaxBindingBytes = 8192;
/// \brief Bounds the historical namespace string; replay never opens it.
constexpr std::size_t kMaxSourceDirectoryBytes = 2048;
/// \brief Only the matching version/domain pair is decodable.
constexpr std::uint32_t kWholeLotVersion = 1;
/// \brief Exact nanolot requests preserve broker scale and step separately.
constexpr std::uint32_t kNanolotVersion = 2;
/// \brief A position-targeted deal references its immutable opening allocation.
constexpr std::uint32_t kCloseVersion = 3;
/// \brief Non-Market DEAL: explicit quote, optional deviation and optional close target.
constexpr std::uint32_t kPricedVersion = 4;
/// \brief REMOVE one result-bound active RETURN remainder, never an arbitrary ticket.
constexpr std::uint32_t kRemoveVersion = 5;

/// \brief Checks exact bounded UTF-8 without NUL, controls, overlong forms or surrogates.
bool valid_text(std::string_view text, std::size_t max_bytes) {
    if (text.empty() || text.size() > max_bytes)
        return false;
    for (std::size_t offset = 0; offset < text.size();) {
        const auto lead = static_cast<unsigned char>(text[offset++]);
        std::uint32_t point = lead;
        std::uint32_t minimum = 0;
        unsigned tails = 0;
        if (lead >= 0xc2 && lead <= 0xdf) {
            point = lead & 0x1fU;
            minimum = 0x80;
            tails = 1;
        } else if (lead >= 0xe0 && lead <= 0xef) {
            point = lead & 0x0fU;
            minimum = 0x800;
            tails = 2;
        } else if (lead >= 0xf0 && lead <= 0xf4) {
            point = lead & 0x07U;
            minimum = 0x10000;
            tails = 3;
        } else if (lead >= 0x80) {
            return false;
        }
        if (text.size() - offset < tails)
            return false;
        for (unsigned index = 0; index < tails; ++index) {
            const auto next = static_cast<unsigned char>(text[offset++]);
            if ((next & 0xc0U) != 0x80U)
                return false;
            point = (point << 6U) | (next & 0x3fU);
        }
        if (point < minimum || point < 0x20 || (point >= 0x7f && point <= 0x9f) ||
            (point >= 0xd800 && point <= 0xdfff) || point > 0x10ffff)
            return false;
    }
    return true;
}

/// \brief Validates immutable policy, source metadata and exact quantities.
bool valid_fields(const TypedManagedOpenBinding &binding) {
    const auto &volume = binding.broker_volume;
    if (binding.cancel) {
        const auto &rest = *binding.cancel;
        if (binding.close || binding.filling != 2 || !binding.quote ||
            binding.key.operation_id < 2 || !rest.order || !rest.result_revision ||
            !rest.executed || rest.executed >= binding.logical_volume || !rest.identifier ||
            !rest.position_ticket || !rest.open ||
            (rest.reducing ? rest.open < binding.requested_volume() : rest.open != rest.executed))
            return false;
    }
    if (binding.quote.has_value() != (binding.execution_mode != 2) ||
        (binding.quote && (!binding.quote->valid() ||
                           binding.quantity_domain != ManagedQuantityDomain::nanolots)))
        return false;
    if (binding.close &&
        (!binding.close->valid() || binding.quantity_domain != ManagedQuantityDomain::nanolots ||
         binding.key.operation_id < 2 || binding.logical_volume > binding.close->remaining))
        return false;
    if (!binding.key.valid() ||
        !valid_text(binding.key.account.server, sizeof(Mt5AccountInfo{}.server) - 1) ||
        !valid_text(binding.symbol, sizeof(Mt5SymbolCapabilities{}.symbol) - 1) ||
        !valid_text(binding.source_directory, kMaxSourceDirectoryBytes) ||
        binding.source_fencing_token == 0 || binding.source_runtime_generation == 0 ||
        binding.side > 1 ||
        !valid_deal_policy(binding.execution_mode, binding.filling, binding.filling_modes,
                           binding.deviation_points.has_value()) ||
        binding.account_margin_mode > 2 || binding.account_trade_mode > 2 ||
        (binding.order_modes & ~0x7fU) != 0 || (binding.order_modes & 1U) == 0 ||
        !volume.valid() || (volume.scale != 0 && volume.step_units % 10 == 0))
        return false;
    if (!symbol_permits(binding.symbol_trade_mode, binding.side, binding.operation_kind()) ||
        binding.minimum_units == 0 ||
        binding.minimum_units > binding.maximum_units ||
        binding.minimum_units % volume.step_units != 0 ||
        binding.maximum_units % volume.step_units != 0 ||
        volume.units < binding.minimum_units || volume.units > binding.maximum_units ||
        (binding.directional_limit_units != 0 &&
         (binding.directional_limit_units % volume.step_units != 0 ||
          volume.units > binding.directional_limit_units)))
        return false;
    const auto mapped = managed_broker_volume(
        binding.quantity_domain, binding.logical_volume, {volume.scale, volume.step_units});
    if (!mapped || !(*mapped == volume))
        return false;
    if (binding.quantity_domain == ManagedQuantityDomain::nanolots)
        return exact_broker_round_trip(volume);
    const auto quantity = ManagedOpeningQuantity::from_canonical_fields(
        volume.scale, volume.step_units, volume.units, volume.units / volume.step_units,
        binding.logical_volume);
    return quantity && matches_managed_opening_quantity(
                           static_cast<double>(binding.logical_volume), *quantity);
}

/// \brief Escapes the only JSON-sensitive bytes allowed in a validated UTF-8 identity.
std::string json_identity(const std::string &value) {
    std::string escaped;
    escaped.reserve(value.size() + 2);
    escaped.push_back('"');
    for (const char character : value) {
        if (character == '"' || character == '\\')
            escaped.push_back('\\');
        escaped.push_back(character);
    }
    escaped.push_back('"');
    return escaped;
}

/// \brief Renders canonical integer volume using an ASCII dot, never binary64 formatting.
std::string decimal_volume(const BrokerVolume &volume) {
    const auto divisor = *mt5bridge::detail::broker_volume_power10(volume.scale);
    auto text = std::to_string(volume.units / divisor);
    text.push_back('.');
    if (volume.scale == 0) {
        text.push_back('0');
    } else {
        const auto fraction = std::to_string(volume.units % divisor);
        text.append(static_cast<std::size_t>(volume.scale) - fraction.size(), '0');
        text.append(fraction);
    }
    return text;
}

/// \brief Uses locale-independent shortest round-trip spelling and a Python float token.
std::string price_text(double price) {
    char buffer[64];
    const auto encoded = std::to_chars(buffer, buffer + sizeof(buffer), price,
                                       std::chars_format::general);
    if (encoded.ec != std::errc{})
        return {};
    std::string text(buffer, encoded.ptr);
    if (text.find_first_of(".eE") == std::string::npos)
        text += ".0";
    return text;
}

/// \brief Encodes the exact broker binary64 value in the store's little-endian order.
void append_price(std::vector<std::uint8_t> &bytes, double price) {
    std::uint64_t bits = 0;
    static_assert(sizeof(price) == sizeof(bits));
    std::memcpy(&bits, &price, sizeof(bits));
    append_u64(bytes, bits);
}

/// \brief Decodes the original price bits, subsequently checked by valid_fields.
bool read_price(const std::vector<std::uint8_t> &bytes, std::size_t &offset, double &price) {
    std::uint64_t bits = 0;
    if (!read_u64(bytes, offset, bits))
        return false;
    std::memcpy(&price, &bits, sizeof(bits));
    return true;
}

} // namespace

bool is_typed_managed_open_payload(const std::vector<std::uint8_t> &payload) {
    if (payload.empty())
        return false;
    const auto compared = (std::min)(payload.size(), kReservedPrefixBytes);
    return std::equal(payload.begin(), payload.begin() +
                          static_cast<std::ptrdiff_t>(compared), kMagic.begin());
}

std::optional<std::vector<std::uint8_t>> canonical_managed_open_json(
    const TypedManagedOpenBinding &binding) {
    if (!valid_fields(binding))
        return std::nullopt;
    if (binding.cancel) {
        const auto remove = std::string("{\"action\":8,\"order\":") +
                            std::to_string(binding.cancel->order) + "}";
        return std::vector<std::uint8_t>(remove.begin(), remove.end());
    }
    auto json = std::string("{\"action\":1,\"type\":") + std::to_string(binding.side) +
        ",\"symbol\":" + json_identity(binding.symbol) + ",\"volume\":" +
        decimal_volume(binding.broker_volume) + ",\"type_filling\":" +
        std::to_string(binding.filling);
    if (binding.quote) {
        const auto price = price_text(binding.side == 0 ? binding.quote->ask : binding.quote->bid);
        if (price.empty())
            return std::nullopt;
        json += ",\"price\":" + price;
    }
    if (binding.deviation_points)
        json += ",\"deviation\":" + std::to_string(*binding.deviation_points);
    if (binding.close)
        json += ",\"position\":" + std::to_string(binding.close->ticket);
    json.push_back('}');
    return std::vector<std::uint8_t>(json.begin(), json.end());
}

std::optional<std::vector<std::uint8_t>> encode_typed_managed_open_binding(
    const TypedManagedOpenBinding &binding) {
    const auto canonical = canonical_managed_open_json(binding);
    if (!canonical || binding.request_json != *canonical)
        return std::nullopt;
    std::vector<std::uint8_t> bytes(kMagic.begin(), kMagic.end());
    append_u32(bytes, binding.cancel ? kRemoveVersion : binding.quote ? kPricedVersion : binding.close ? kCloseVersion :
                      binding.quantity_domain == ManagedQuantityDomain::whole_lots
                          ? kWholeLotVersion : kNanolotVersion);
    append_u32(bytes, binding.quote && binding.close ? 1U : 0U);
    append_u32(bytes, static_cast<std::uint32_t>(binding.quantity_domain));
    append_u32(bytes, binding.quote ? 1U : 0U);
    append_u32(bytes, binding.deviation_points ? 1U : 0U);
    if (!append_string(bytes, binding.key.account.server,
                       sizeof(Mt5AccountInfo{}.server) - 1))
        return std::nullopt;
    append_u64(bytes, binding.key.account.login);
    append_u64(bytes, binding.key.trade_id);
    append_u64(bytes, binding.key.operation_id);
    if (!append_string(bytes, binding.symbol, sizeof(Mt5SymbolCapabilities{}.symbol) - 1))
        return std::nullopt;
    append_u32(bytes, binding.side);
    append_u64(bytes, binding.logical_volume);
    append_u64(bytes, binding.broker_volume.units);
    append_u32(bytes, binding.broker_volume.scale);
    append_u64(bytes, binding.broker_volume.step_units);
    append_u32(bytes, binding.execution_mode);
    append_u32(bytes, binding.filling);
    append_u32(bytes, binding.account_margin_mode);
    append_u32(bytes, binding.account_trade_mode);
    append_u32(bytes, binding.symbol_trade_mode);
    append_u32(bytes, binding.order_modes);
    append_u32(bytes, binding.filling_modes);
    append_u64(bytes, binding.minimum_units);
    append_u64(bytes, binding.maximum_units);
    append_u64(bytes, binding.directional_limit_units);
    if (!append_string(bytes, binding.source_directory, kMaxSourceDirectoryBytes))
        return std::nullopt;
    append_u64(bytes, binding.source_fencing_token);
    append_u64(bytes, binding.source_runtime_generation);
    if (binding.quote) {
        append_price(bytes, binding.quote->bid);
        append_price(bytes, binding.quote->ask);
        append_u64(bytes, binding.quote->time_msc);
    }
    if (binding.deviation_points)
        append_u32(bytes, *binding.deviation_points);
    if (binding.close) {
        append_u64(bytes, binding.close->identifier);
        append_u64(bytes, binding.close->ticket);
        append_u64(bytes, binding.close->opening_result_revision);
        append_u64(bytes, binding.close->frontier_revision);
        append_u64(bytes, binding.close->evidence_digest);
        append_u64(bytes, binding.close->remaining);
    }
    if (binding.cancel) {
        append_u64(bytes, binding.cancel->order);
        append_u64(bytes, binding.cancel->result_revision);
        append_u64(bytes, binding.cancel->executed);
        append_u64(bytes, binding.cancel->identifier);
        append_u64(bytes, binding.cancel->position_ticket);
        append_u64(bytes, binding.cancel->open);
        append_u32(bytes, binding.cancel->reducing ? 1U : 0U);
    }
    if (!append_payload(bytes, binding.request_json, kMaxBindingBytes) ||
        bytes.size() > kMaxBindingBytes)
        return std::nullopt;
    return bytes;
}

std::optional<TypedManagedOpenBinding> decode_typed_managed_open_binding(
    const std::vector<std::uint8_t> &payload) {
    if (payload.size() < kMagic.size() || payload.size() > kMaxBindingBytes ||
        !std::equal(kMagic.begin(), kMagic.end(), payload.begin()))
        return std::nullopt;
    std::size_t offset = kMagic.size();
    std::uint32_t version = 0;
    std::uint32_t flags = 0;
    std::uint32_t quantity_domain = 0;
    std::uint32_t price_policy = 0;
    std::uint32_t deviation_policy = 0;
    TypedManagedOpenBinding binding;
    if (!read_u32(payload, offset, version) ||
        version < kWholeLotVersion || version > kRemoveVersion ||
        !read_u32(payload, offset, flags) || flags > (version == kPricedVersion ? 1U : 0U) ||
        !read_u32(payload, offset, quantity_domain) ||
        quantity_domain != (version == kWholeLotVersion ? kWholeLotVersion : kNanolotVersion) ||
        !read_u32(payload, offset, price_policy) || price_policy != (version >= kPricedVersion ? 1U : 0U) ||
        !read_u32(payload, offset, deviation_policy) || deviation_policy > price_policy ||
        !read_string(payload, offset, binding.key.account.server,
                     sizeof(Mt5AccountInfo{}.server) - 1) ||
        !read_u64(payload, offset, binding.key.account.login) ||
        !read_u64(payload, offset, binding.key.trade_id) ||
        !read_u64(payload, offset, binding.key.operation_id) ||
        !read_string(payload, offset, binding.symbol,
                     sizeof(Mt5SymbolCapabilities{}.symbol) - 1) ||
        !read_u32(payload, offset, binding.side) ||
        !read_u64(payload, offset, binding.logical_volume) ||
        !read_u64(payload, offset, binding.broker_volume.units) ||
        !read_u32(payload, offset, binding.broker_volume.scale) ||
        !read_u64(payload, offset, binding.broker_volume.step_units) ||
        !read_u32(payload, offset, binding.execution_mode) ||
        !read_u32(payload, offset, binding.filling) ||
        !read_u32(payload, offset, binding.account_margin_mode) ||
        !read_u32(payload, offset, binding.account_trade_mode) ||
        !read_u32(payload, offset, binding.symbol_trade_mode) ||
        !read_u32(payload, offset, binding.order_modes) ||
        !read_u32(payload, offset, binding.filling_modes) ||
        !read_u64(payload, offset, binding.minimum_units) ||
        !read_u64(payload, offset, binding.maximum_units) ||
        !read_u64(payload, offset, binding.directional_limit_units) ||
        !read_string(payload, offset, binding.source_directory, kMaxSourceDirectoryBytes) ||
        !read_u64(payload, offset, binding.source_fencing_token) ||
        !read_u64(payload, offset, binding.source_runtime_generation))
        return std::nullopt;
    if (price_policy) {
        auto &quote = binding.quote.emplace();
        if (!read_price(payload, offset, quote.bid) ||
            !read_price(payload, offset, quote.ask) || !read_u64(payload, offset, quote.time_msc))
            return std::nullopt;
    }
    if (deviation_policy && !read_u32(payload, offset, binding.deviation_points.emplace()))
        return std::nullopt;
    if (version == kCloseVersion || flags == 1) {
        auto &target = binding.close.emplace();
        if (!read_u64(payload, offset, target.identifier) ||
            !read_u64(payload, offset, target.ticket) ||
            !read_u64(payload, offset, target.opening_result_revision) ||
            !read_u64(payload, offset, target.frontier_revision) ||
            !read_u64(payload, offset, target.evidence_digest) ||
            !read_u64(payload, offset, target.remaining))
            return std::nullopt;
    }
    if (version == kRemoveVersion) {
        auto &target = binding.cancel.emplace();
        std::uint32_t reducing = 0;
        if (!read_u64(payload, offset, target.order) ||
            !read_u64(payload, offset, target.result_revision) ||
            !read_u64(payload, offset, target.executed) ||
            !read_u64(payload, offset, target.identifier) ||
            !read_u64(payload, offset, target.position_ticket) ||
            !read_u64(payload, offset, target.open) ||
            !read_u32(payload, offset, reducing) || reducing > 1)
            return std::nullopt;
        target.reducing = reducing != 0;
    }
    if (!read_payload(payload, offset, binding.request_json, kMaxBindingBytes) ||
        offset != payload.size())
        return std::nullopt;
    binding.quantity_domain = static_cast<ManagedQuantityDomain>(quantity_domain);
    const auto canonical = canonical_managed_open_json(binding);
    return canonical && *canonical == binding.request_json
               ? std::optional<TypedManagedOpenBinding>(std::move(binding))
               : std::nullopt;
}

bool matches_return_source(const TypedManagedOpenBinding &remove, const OperationRecord &source) {
    if (!remove.cancel || source.key.account != remove.key.account ||
        source.key.trade_id != remove.key.trade_id ||
        source.key.operation_id != remove.key.operation_id - 1 ||
        !source.reconciliation_descriptor || !source.deal_anchor() ||
        source.reconciliation_bindings[0].correlation_id != 1 ||
        source.reconciliation_bindings[0].broker_ticket != remove.cancel->order ||
        source.result_source_revision != remove.cancel->result_revision ||
        source.settled_volume < remove.cancel->executed || source.result_payload.empty() ||
        !typed_managed_open_record_valid(source))
        return false;
    const auto parent = decode_typed_managed_open_binding(source.request_payload);
    if (!parent || parent->cancel || parent->filling != 2 ||
        parent->close.has_value() != remove.cancel->reducing ||
        parent->quantity_domain != remove.quantity_domain || parent->side != remove.side ||
        parent->logical_volume != remove.logical_volume || !(parent->broker_volume == remove.broker_volume) ||
        parent->symbol != remove.symbol || parent->execution_mode != remove.execution_mode ||
        parent->account_margin_mode != remove.account_margin_mode ||
        parent->account_trade_mode != remove.account_trade_mode ||
        parent->source_directory != remove.source_directory)
        return false;
    return !parent->close ||
        (parent->close->identifier == remove.cancel->identifier &&
         parent->close->remaining - remove.cancel->executed == remove.cancel->open);
}

bool typed_managed_open_record_valid(const OperationRecord &record) {
    if (record.request_encoding == RequestPayloadEncoding::opaque)
        return true;
    const auto binding = decode_typed_managed_open_binding(record.request_payload);
    if (!binding || !record.valid() || record.key != binding->key ||
        binding->operation_kind() != record.operation_kind || binding->encoding() != record.request_encoding ||
        record.settlement_mode != ManagedSettlementMode::legacy)
        return false;
    if (record.remainder_final && (binding->quantity_domain != ManagedQuantityDomain::nanolots ||
                                   (binding->filling != 1 && binding->filling != 2)))
        return false;
    if (record.order_first) {
        if (binding->quantity_domain != ManagedQuantityDomain::nanolots)
            return false;
        const auto &volume = binding->broker_volume;
        for (const auto &seen : record.order_first->witnesses)
            if (!managed_broker_volume(binding->quantity_domain, seen.nanolots,
                                       {volume.scale, volume.step_units}))
                return false;
    }
    if (!record.reconciliation_descriptor)
        return true;
    const auto &descriptor = *record.reconciliation_descriptor;
    if (descriptor.account != binding->key.account ||
        descriptor.trade_id != binding->key.trade_id ||
        descriptor.operation_id != binding->key.operation_id ||
        descriptor.requested_volume != binding->requested_volume())
        return false;
    if (binding->cancel) {
        const auto &p = descriptor.predicates.front();
        return descriptor.settled_state == OperationState::cancelled &&
               descriptor.predicates.size() == 1 && p.ticket == binding->cancel->order &&
               p.kind == ReconciliationPredicateKind::active_order_absent &&
               p.correlation_id == 0 && p.baseline_present && *p.baseline_present;
    }
    const bool return_order = binding->filling == 2;
    if (return_order != (descriptor.predicates.front().kind ==
                         ReconciliationPredicateKind::broker_order_present))
        return false;
    for (std::size_t i = 1; i < descriptor.predicates.size(); ++i)
        if (descriptor.predicates[i].kind == ReconciliationPredicateKind::broker_order_present)
            return false;
    return true;
}

bool typed_open_source_available(const OperationRecord &record) {
    if (record.request_encoding != RequestPayloadEncoding::typed_managed_open ||
        record.journal_state != JournalState::reconciling ||
        record.operation_kind != OperationKind::open || !record.result_source_revision ||
        record.result_payload.empty() || !record.reconciliation_descriptor ||
        !record.deal_anchor() ||
        (record.operation_state != OperationState::reconciling &&
         record.operation_state != OperationState::partially_filled &&
         record.operation_state != OperationState::filled))
        return false;
    const auto binding = decode_typed_managed_open_binding(record.request_payload);
    return binding && binding->quantity_domain == ManagedQuantityDomain::nanolots &&
           typed_managed_open_record_valid(record);
}

bool typed_managed_open_payload_cas_compatible(
    const OperationRecord &previous, const OperationRecord &next) {
    if (previous.request_encoding != next.request_encoding)
        return false;
    if (previous.request_encoding == RequestPayloadEncoding::opaque)
        return true;
    return previous.key == next.key &&
           previous.request_payload == next.request_payload &&
           typed_managed_open_record_valid(previous) && typed_managed_open_record_valid(next);
}

} // namespace mt5bridge::dispatch
