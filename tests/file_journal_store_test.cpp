/// \file file_journal_store_test.cpp
/// \brief Exercises the Windows-backed durable journal store.

#include <mt5bridge.hpp>
#include "dispatch/file_store_support.hpp"

#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {

void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

/// \brief Pin the exact historical tuple independently of the shared encoder.
void broker_volume_fixture() {
    using namespace mt5bridge::file_store_support;
    const std::vector<std::uint8_t> expected{
        0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
        0x09, 0x00, 0x00, 0x00,
        0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11};
    const mt5bridge::BrokerVolume original{0x0102030405060708ULL, 9, 0x1112131415161718ULL};
    std::vector<std::uint8_t> bytes;
    append_broker_volume(bytes, original);
    require(bytes == expected, "volume wire encoding changed");
    mt5bridge::BrokerVolume actual{};
    std::size_t offset = 0;
    require(read_broker_volume(expected, offset, actual) && offset == expected.size() &&
            actual.units == original.units && actual.scale == original.scale &&
            actual.step_units == original.step_units, "volume wire decoding changed");
    for (auto length = bytes.size(); length != 0; --length) {
        bytes.pop_back();
        offset = 0;
        require(!read_broker_volume(bytes, offset, actual), "truncated volume was accepted");
    }
}

mt5bridge::OperationKey key(std::uint64_t trade_id = 7,
                            std::uint64_t operation_id = 11) {
    return {mt5bridge::AccountKey{"Demo-Trade", 42}, trade_id, operation_id};
}

void prepare(mt5bridge::OperationJournal &journal,
             const mt5bridge::OperationKey &operation_key) {
    require(journal.transition_operation(operation_key,
                                         mt5bridge::OperationState::prechecking)
                .accepted(),
            "prechecking transition failed");
    require(journal.transition_journal(operation_key, mt5bridge::JournalState::prechecked)
                .accepted(),
            "prechecked transition failed");
    require(journal.transition_journal(
                operation_key, mt5bridge::JournalState::dispatch_intent_persisted)
                .accepted(),
            "dispatch intent transition failed");
    mt5bridge::ObservationGraph graph(operation_key.account);
    const mt5bridge::ObservationWindow history_window{1000, 2000};
    mt5bridge::ReconciliationDescriptor descriptor{
        operation_key.account, mt5bridge::capture_reconciliation_baseline(graph),
        {mt5bridge::require_active_order(20),
         mt5bridge::require_history_order(21, history_window)},
        mt5bridge::OperationState::filled};
    descriptor.requested_volume = 5;
    require(journal.persist_reconciliation_descriptor(operation_key,
                                                       std::move(descriptor))
                .accepted(),
            "reconciliation descriptor transition failed");
}

void append_u32(std::vector<std::uint8_t> &bytes, std::uint32_t value) {
    for (unsigned shift = 0; shift != 32; shift += 8)
        bytes.push_back(static_cast<std::uint8_t>(value >> shift));
}

void append_u64(std::vector<std::uint8_t> &bytes, std::uint64_t value) {
    for (unsigned shift = 0; shift != 64; shift += 8)
        bytes.push_back(static_cast<std::uint8_t>(value >> shift));
}

/// \brief Different field values make reordering visible; exercise nonzero starting offsets.
template<class Provenance>
void provenance_fixture(const Provenance &original, std::initializer_list<std::uint64_t> fields) {
    std::vector<std::uint8_t> expected{0xAC};
    for (const auto value : fields)
        append_u64(expected, value);
    std::vector<std::uint8_t> bytes{0xAC};
    mt5bridge::file_store_support::append_provenance(bytes, original);
    require(bytes == expected, "provenance wire encoding changed");
    Provenance decoded{};
    std::size_t offset = 1;
    require(mt5bridge::file_store_support::read_provenance(expected, offset, decoded) &&
                decoded == original && offset == expected.size(),
            "provenance wire decoding changed");
    while (bytes.size() > 1) {
        bytes.pop_back();
        offset = 1;
        require(!mt5bridge::file_store_support::read_provenance(bytes, offset, decoded),
                "truncated provenance was accepted");
    }
}

std::uint32_t read_u32(const std::vector<std::uint8_t> &bytes, std::size_t offset) {
    require(offset + sizeof(std::uint32_t) <= bytes.size(),
            "journal fixture integer is truncated");
    return static_cast<std::uint32_t>(bytes[offset]) |
           (static_cast<std::uint32_t>(bytes[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(bytes[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
}

void write_u32(std::vector<std::uint8_t> &bytes, std::size_t offset,
               std::uint32_t value) {
    require(offset + sizeof(std::uint32_t) <= bytes.size(),
            "journal fixture integer does not fit");
    for (unsigned shift = 0; shift != 32; shift += 8)
        bytes[offset + shift / 8] = static_cast<std::uint8_t>(value >> shift);
}

void write_u64(std::vector<std::uint8_t> &bytes, std::size_t offset,
               std::uint64_t value) {
    require(offset + sizeof(std::uint64_t) <= bytes.size(),
            "journal fixture checksum does not fit");
    for (unsigned shift = 0; shift != 64; shift += 8)
        bytes[offset + shift / 8] = static_cast<std::uint8_t>(value >> shift);
}

void append_string(std::vector<std::uint8_t> &bytes, const std::string &value) {
    require(value.size() <= (std::numeric_limits<std::uint32_t>::max)(),
            "legacy fixture string is too large");
    append_u32(bytes, static_cast<std::uint32_t>(value.size()));
    bytes.insert(bytes.end(), value.begin(), value.end());
}

void append_payload(std::vector<std::uint8_t> &bytes,
                    const std::vector<std::uint8_t> &value) {
    require(value.size() <= (std::numeric_limits<std::uint32_t>::max)(),
            "legacy fixture payload is too large");
    append_u32(bytes, static_cast<std::uint32_t>(value.size()));
    bytes.insert(bytes.end(), value.begin(), value.end());
}

std::uint64_t fixture_checksum(const std::vector<std::uint8_t> &bytes) {
    std::uint64_t result = 1469598103934665603ULL;
    for (const auto byte : bytes) {
        result ^= byte;
        result *= 1099511628211ULL;
    }
    return result;
}

std::string fixture_hex(std::uint64_t value) {
    std::ostringstream stream;
    stream << std::hex << std::setw(16) << std::setfill('0') << value;
    return stream.str();
}

std::uint64_t fixture_fnv1a(const std::string &value) {
    std::uint64_t result = 1469598103934665603ULL;
    for (const unsigned char byte : value) {
        result ^= byte;
        result *= 1099511628211ULL;
    }
    return result;
}

std::filesystem::path fixture_path(const std::filesystem::path &directory,
                                   const mt5bridge::OperationKey &operation_key) {
    const auto suffix = "op-" + fixture_hex(fixture_fnv1a(operation_key.account.server)) +
                        "-" + fixture_hex(operation_key.account.login) + "-" +
                        fixture_hex(operation_key.trade_id) + "-" +
                        fixture_hex(operation_key.operation_id) + ".bin";
    return directory / suffix;
}

std::vector<std::uint8_t> wrap_fixture(std::uint32_t version,
                                       const std::vector<std::uint8_t> &body) {
    const std::vector<std::uint8_t> magic{'M', 'T', '5', 'J', 'N', 'L', '0', '1'};
    std::vector<std::uint8_t> bytes(magic.begin(), magic.end());
    append_u32(bytes, version);
    append_u64(bytes, static_cast<std::uint64_t>(body.size()));
    append_u64(bytes, fixture_checksum(body));
    bytes.insert(bytes.end(), body.begin(), body.end());
    return bytes;
}

std::vector<std::uint8_t> legacy_v1_body(const mt5bridge::OperationKey &operation_key) {
    std::vector<std::uint8_t> body;
    append_string(body, operation_key.account.server);
    append_payload(body, {0x11});
    append_payload(body, {});
    append_u64(body, operation_key.account.login);
    append_u64(body, operation_key.trade_id);
    append_u64(body, operation_key.operation_id);
    append_u32(body, static_cast<std::uint32_t>(mt5bridge::OperationState::queued));
    append_u32(body, static_cast<std::uint32_t>(mt5bridge::JournalState::created));
    append_u64(body, 1);
    append_u64(body, 0);
    return body;
}

std::vector<std::uint8_t> legacy_v2_body(const mt5bridge::OperationKey &operation_key) {
    mt5bridge::ObservationGraph graph(operation_key.account);
    const auto baseline = mt5bridge::capture_reconciliation_baseline(graph);
    const mt5bridge::ObservationWindow window{1000, 2000};
    std::vector<std::uint8_t> body;
    append_string(body, operation_key.account.server);
    append_payload(body, {0x22});
    append_payload(body, {0xA0});
    append_u64(body, operation_key.account.login);
    append_u64(body, operation_key.trade_id);
    append_u64(body, operation_key.operation_id);
    append_u32(body, static_cast<std::uint32_t>(mt5bridge::OperationState::reconciling));
    append_u32(body, static_cast<std::uint32_t>(mt5bridge::JournalState::reconciling));
    append_u64(body, 8);
    append_u64(body, 77);

    append_u32(body, 1);
    append_string(body, operation_key.account.server);
    append_u64(body, operation_key.account.login);
    append_u64(body, operation_key.trade_id);
    append_u64(body, operation_key.operation_id);
    append_string(body, baseline.account().server);
    append_u64(body, baseline.account().login);
    append_u64(body, baseline.graph_instance_id());
    append_u64(body, baseline.graph_revision());
    append_u64(body, baseline.active_orders_revision());
    append_u64(body, baseline.positions_revision());
    append_u64(body, baseline.history_orders_revision());
    append_u64(body, baseline.history_deals_revision());
    append_u32(body, static_cast<std::uint32_t>(mt5bridge::OperationState::filled));
    append_u32(body, 1);
    append_u32(body, static_cast<std::uint32_t>(
                           mt5bridge::ReconciliationPredicateKind::history_deal_present));
    append_u64(body, 0);
    append_u32(body, 1);
    append_u64(body, static_cast<std::uint64_t>(window.from_msc));
    append_u64(body, static_cast<std::uint64_t>(window.to_msc));
    append_u32(body, 1);
    append_u64(body, 701);
    append_u32(body, static_cast<std::uint32_t>(
                           mt5bridge::ReconciliationTransition::absent_to_present));

    append_u32(body, 1);
    append_u64(body, 701);
    append_u64(body, 730);
    return body;
}

std::vector<std::uint8_t> legacy_v3_body(
    const mt5bridge::OperationKey &operation_key,
    mt5bridge::OperationState operation_state,
    std::uint64_t settled_volume) {
    mt5bridge::ObservationGraph graph(operation_key.account);
    const auto baseline = mt5bridge::capture_reconciliation_baseline(graph);
    const mt5bridge::ObservationWindow window{1000, 2000};
    std::vector<std::uint8_t> body;
    append_string(body, operation_key.account.server);
    append_payload(body, {0x33});
    append_payload(body, {0xA1});
    append_u64(body, operation_key.account.login);
    append_u64(body, operation_key.trade_id);
    append_u64(body, operation_key.operation_id);
    append_u32(body, static_cast<std::uint32_t>(operation_state));
    append_u32(body, static_cast<std::uint32_t>(mt5bridge::JournalState::reconciling));
    append_u64(body, 9);
    append_u64(body, 78);
    append_u64(body, settled_volume);

    append_u32(body, 1);
    append_string(body, operation_key.account.server);
    append_u64(body, operation_key.account.login);
    append_u64(body, operation_key.trade_id);
    append_u64(body, operation_key.operation_id);
    append_u64(body, 5);
    append_string(body, baseline.account().server);
    append_u64(body, baseline.account().login);
    append_u64(body, baseline.graph_instance_id());
    append_u64(body, baseline.graph_revision());
    append_u64(body, baseline.active_orders_revision());
    append_u64(body, baseline.positions_revision());
    append_u64(body, baseline.history_orders_revision());
    append_u64(body, baseline.history_deals_revision());
    append_u32(body, static_cast<std::uint32_t>(mt5bridge::OperationState::filled));
    append_u32(body, 1);
    append_u32(body, static_cast<std::uint32_t>(
                           mt5bridge::ReconciliationPredicateKind::history_deal_present));
    append_u64(body, 0);
    append_u32(body, 1);
    append_u64(body, static_cast<std::uint64_t>(window.from_msc));
    append_u64(body, static_cast<std::uint64_t>(window.to_msc));
    append_u32(body, 1);
    append_u64(body, 701);
    append_u32(body, static_cast<std::uint32_t>(
                           mt5bridge::ReconciliationTransition::absent_to_present));

    append_u32(body, 1);
    append_u64(body, 701);
    append_u64(body, 730);
    return body;
}

/// \brief Writes complete fixture bytes without serializing through the current codec.
void write_fixture_bytes(const std::filesystem::path &directory,
                         const mt5bridge::OperationKey &operation_key,
                         const std::vector<std::uint8_t> &bytes) {
    std::ofstream output(fixture_path(directory, operation_key),
                         std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char *>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    require(output.good(), "legacy fixture could not be written");
}

void write_fixture(const std::filesystem::path &directory,
                   const mt5bridge::OperationKey &operation_key, std::uint32_t version,
                   const std::vector<std::uint8_t> &body) {
    write_fixture_bytes(directory, operation_key, wrap_fixture(version, body));
}

/// \brief Decodes immutable golden bytes without reconstructing their old format.
std::vector<std::uint8_t> decode_fixture_hex(const std::string &hex) {
    require(hex.size() % 2 == 0, "golden fixture has an incomplete byte");
    const auto nibble = [](char value) {
        require((value >= '0' && value <= '9') || (value >= 'a' && value <= 'f'),
                "golden fixture contains a non-hexadecimal digit");
        return static_cast<std::uint8_t>(value <= '9' ? value - '0' : value - 'a' + 10);
    };
    std::vector<std::uint8_t> bytes;
    bytes.reserve(hex.size() / 2);
    for (std::size_t index = 0; index < hex.size(); index += 2)
        bytes.push_back(static_cast<std::uint8_t>(
            (nibble(hex[index]) << 4) | nibble(hex[index + 1])));
    return bytes;
}

/// \brief Rewrites only the v7 encoding discriminator while keeping its checksum valid.
void rewrite_v7_request_encoding(const std::filesystem::path &path,
                                 std::uint32_t encoding) {
    std::ifstream input(path, std::ios::binary);
    require(input.good(), "journal encoding fixture could not be opened");
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
    require(read_u32(bytes, 8) == 7, "journal encoding fixture is not version seven");
    std::size_t offset = 28;
    for (unsigned index = 0; index < 3; ++index) {
        const auto size = read_u32(bytes, offset);
        offset += sizeof(std::uint32_t) + size;
        require(offset <= bytes.size(), "journal encoding fixture payload is truncated");
    }
    offset += 3U * sizeof(std::uint64_t) + 2U * sizeof(std::uint32_t) +
              4U * sizeof(std::uint64_t) + 2U * sizeof(std::uint32_t);
    write_u32(bytes, offset, encoding);
    const std::vector<std::uint8_t> body(bytes.begin() + 28, bytes.end());
    write_u64(bytes, 20, fixture_checksum(body));
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char *>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    require(output.good(), "journal encoding fixture could not be written");
}

/// \brief Keeps old opaque payloads distinct from explicitly encoded v7 typed bindings.
void check_request_encoding_compatibility(const std::filesystem::path &directory) {
    // Golden v6 files were written by unmodified production WindowsFileJournalStore
    // at pre-PR87 commit 61e7cd906684ecee117bc2db76c0dc46fe65eeb2. A separate native
    // writer called commit(), load(), and complete scan() on its detached clean
    // worktree. These bytes are not synthesized by this test or the current codec.
    /// \brief Associates each historical opaque payload with its complete durable file.
    struct GoldenFixture {
        const char *payload;
        const char *hex;
    };
    const GoldenFixture fixtures[]{
        {"M",
         "4d54354a4e4c3031060000006700000000000000fc12dc596b1a31610a00000044656d6f2d5472616465010000004d000000002a00000000000000022200000000000001000000000000000000000000000000010000000000000000000000000000000000000000000000000000000000000001000000000000000000000000000000"},
        {"MT5",
         "4d54354a4e4c3031060000006900000000000000361af85bb875e5660a00000044656d6f2d5472616465030000004d5435000000002a00000000000000022200000000000002000000000000000000000000000000010000000000000000000000000000000000000000000000000000000000000001000000000000000000000000000000"},
        {"MT5TOPx",
         "4d54354a4e4c3031060000006d000000000000000abe1a1f1bd065d30a00000044656d6f2d5472616465070000004d5435544f5078000000002a00000000000000022200000000000003000000000000000000000000000000010000000000000000000000000000000000000000000000000000000000000001000000000000000000000000000000"},
        {"MT5TOPEN",
         "4d54354a4e4c3031060000006e00000000000000bbfba20d7b258f550a00000044656d6f2d5472616465080000004d5435544f50454e000000002a00000000000000022200000000000004000000000000000000000000000000010000000000000000000000000000000000000000000000000000000000000001000000000000000000000000000000"},
    };
    mt5bridge::WindowsFileJournalStore writer(directory);
    require(writer.ready(), "golden version-six fixture directory is unavailable");
    std::uint64_t operation_id = 0;
    for (const auto &fixture : fixtures) {
        const auto operation_key = key(8706, ++operation_id);
        write_fixture_bytes(directory, operation_key, decode_fixture_hex(fixture.hex));
    }

    mt5bridge::WindowsFileJournalStore reopened(directory);
    operation_id = 0;
    for (const auto &fixture : fixtures) {
        const auto operation_key = key(8706, ++operation_id);
        const auto loaded = reopened.load(operation_key);
        const std::string payload(fixture.payload);
        require(loaded.found() && loaded.record && loaded.record->key == operation_key &&
                    loaded.record->request_encoding == mt5bridge::RequestPayloadEncoding::opaque &&
                    loaded.record->request_payload ==
                        std::vector<std::uint8_t>(payload.begin(), payload.end()) &&
                    loaded.record->revision == 1 &&
                    loaded.record->operation_kind == mt5bridge::OperationKind::open &&
                    loaded.record->settlement_mode == mt5bridge::ManagedSettlementMode::legacy &&
                    loaded.record->journal_state == mt5bridge::JournalState::created &&
                    loaded.record->operation_state == mt5bridge::OperationState::queued,
                "pre-PR87 version-six golden bytes were not preserved as opaque");
    }
    const auto scan = reopened.scan();
    require(scan.complete() && scan.records.size() == 4,
            "pre-PR87 version-six golden records broke complete scan");
    for (const auto &record : scan.records) {
        require(record.key.trade_id == 8706 && record.key.operation_id >= 1 &&
                    record.key.operation_id <= 4,
                "golden version-six scan returned an unexpected key");
        const auto &fixture = fixtures[static_cast<std::size_t>(record.key.operation_id - 1)];
        const std::string payload(fixture.payload);
        require(record.request_encoding == mt5bridge::RequestPayloadEncoding::opaque &&
                    record.request_payload ==
                        std::vector<std::uint8_t>(payload.begin(), payload.end()) &&
                    record.revision == 1,
                "complete scan changed opaque version-six payload or revision");
    }

    const auto v7_key = key(8707, 1);
    mt5bridge::OperationJournal journal(reopened);
    require(journal.create(v7_key, {'M'}, mt5bridge::OperationKind::open).accepted(),
            "version-seven opaque fixture could not be created");
    const auto v7_record = reopened.load(v7_key);
    require(v7_record.found() && v7_record.record &&
                v7_record.record->request_encoding == mt5bridge::RequestPayloadEncoding::opaque &&
                v7_record.record->request_payload == std::vector<std::uint8_t>{'M'} &&
                v7_record.record->revision == 1 && reopened.scan().complete(),
            "version-seven opaque payload was not readable before discriminator mutation");
    const auto v7_path = fixture_path(directory, v7_key);
    rewrite_v7_request_encoding(v7_path, 99);
    require(reopened.load(v7_key).status == mt5bridge::StoreLoadStatus::invalid_record &&
                reopened.scan().status == mt5bridge::StoreScanStatus::invalid_record,
            "version-seven unknown encoding with valid checksum did not fail closed");
    rewrite_v7_request_encoding(
        v7_path, static_cast<std::uint32_t>(mt5bridge::RequestPayloadEncoding::typed_managed_open));
    require(reopened.load(v7_key).status == mt5bridge::StoreLoadStatus::invalid_record &&
                reopened.scan().status == mt5bridge::StoreScanStatus::invalid_record,
            "explicitly typed malformed payload with valid checksum did not fail closed");
}

void rewrite_v5_mode(const std::filesystem::path &path,
                     std::uint32_t mode) {
    std::ifstream input(path, std::ios::binary);
    require(input.good(), "journal mode fixture could not be opened");
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
    require(bytes.size() >= 28, "journal mode fixture is truncated");
    auto rewritten = bytes;
    std::size_t body = 28;
    const auto skip_string = [&body, &rewritten]() {
        const auto size = read_u32(rewritten, body);
        body += sizeof(std::uint32_t) + size;
        require(body <= rewritten.size(), "journal mode fixture string is truncated");
    };
    const auto skip_payload = [&body, &rewritten]() {
        const auto size = read_u32(rewritten, body);
        body += sizeof(std::uint32_t) + size;
        require(body <= rewritten.size(), "journal mode fixture payload is truncated");
    };
    skip_string();
    skip_payload();
    skip_payload();
    const auto version = read_u32(rewritten, 8);
    body += 3U * sizeof(std::uint64_t) + 2U * sizeof(std::uint32_t) +
            (version >= 6 ? 4U : 3U) * sizeof(std::uint64_t) + sizeof(std::uint32_t);
    require(body + sizeof(std::uint32_t) <= rewritten.size(),
            "journal mode field is truncated");
    write_u32(rewritten, body, mode);
    const std::vector<std::uint8_t> checksum_body(rewritten.begin() + 28, rewritten.end());
    write_u64(rewritten, 20, fixture_checksum(checksum_body));
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char *>(rewritten.data()),
                 static_cast<std::streamsize>(rewritten.size()));
    require(output.good(), "journal mode fixture could not be written");
}

void rewrite_as_v5_without_result_anchor(const std::filesystem::path &path) {
    std::ifstream input(path, std::ios::binary);
    require(input.good(), "journal v6 fixture could not be opened");
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
    require(bytes.size() >= 28, "journal v6 fixture is truncated");
    std::size_t body = 28;
    const auto skip_string = [&body, &bytes]() {
        const auto size = read_u32(bytes, body);
        body += sizeof(std::uint32_t) + size;
        require(body <= bytes.size(), "journal v6 fixture string is truncated");
    };
    skip_string();
    skip_string();
    skip_string();
    body += 3U * sizeof(std::uint64_t) + 2U * sizeof(std::uint32_t) +
            sizeof(std::uint64_t);
    require(body + sizeof(std::uint64_t) <= bytes.size(),
            "journal v6 result anchor is truncated");
    if (read_u32(bytes, 8) >= 7) {
        const auto encoding = body + 3U * sizeof(std::uint64_t) +
                              2U * sizeof(std::uint32_t);
        require(encoding + sizeof(std::uint32_t) <= bytes.size(),
                "journal v7 request encoding is truncated");
        bytes.erase(bytes.begin() + static_cast<std::ptrdiff_t>(encoding),
                    bytes.begin() + static_cast<std::ptrdiff_t>(encoding + sizeof(std::uint32_t)));
    }
    bytes.erase(bytes.begin() + static_cast<std::ptrdiff_t>(body),
                bytes.begin() + static_cast<std::ptrdiff_t>(
                    body + sizeof(std::uint64_t)));
    write_u32(bytes, 8, 5);
    write_u64(bytes, 12, static_cast<std::uint64_t>(bytes.size() - 28));
    const std::vector<std::uint8_t> checksum_body(bytes.begin() + 28, bytes.end());
    write_u64(bytes, 20, fixture_checksum(checksum_body));
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char *>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    require(output.good(), "journal v5 fixture could not be written");
}

} // namespace

/// \brief Runs file-store durability and corruption checks.
/// \return Zero on success; non-zero when an invariant fails.
int main() {
    const auto directory = std::filesystem::temp_directory_path() /
                           "mt5bridge_file_journal_store_test";
    const auto legacy_directory = std::filesystem::temp_directory_path() /
                                  "mt5bridge_file_journal_store_legacy_test";
    const auto mode_directory = std::filesystem::temp_directory_path() /
                                "mt5bridge_file_journal_store_mode_test";
    const auto anchor_compatibility_directory =
        std::filesystem::temp_directory_path() /
        "mt5bridge_file_journal_store_anchor_compatibility_test";
    const auto encoding_compatibility_directory =
        std::filesystem::temp_directory_path() /
        "mt5bridge_file_journal_store_encoding_compatibility_test";
    const auto original_cwd = std::filesystem::current_path();
    std::error_code cleanup_error;
    std::filesystem::remove_all(directory, cleanup_error);
    std::filesystem::remove_all(legacy_directory, cleanup_error);
    std::filesystem::remove_all(mode_directory, cleanup_error);
    std::filesystem::remove_all(anchor_compatibility_directory, cleanup_error);
    std::filesystem::remove_all(encoding_compatibility_directory, cleanup_error);

    try {
        mt5bridge::WindowsFileJournalStore store(directory);
        require(store.ready(), "file journal store did not open its directory");
        broker_volume_fixture();
        provenance_fixture(mt5bridge::ManagedSettlementProvenance{11, 33, 22, 44},
                           {11, 33, 22, 44});
        provenance_fixture(mt5bridge::BrokerReversalProvenance{11, 55, 66, 22, 33, 44, 77},
                           {11, 55, 66, 22, 33, 44, 77});
        check_request_encoding_compatibility(encoding_compatibility_directory);

        const auto legacy_v1_key = key(70, 71);
        const auto legacy_v2_key = key(72, 73);
        const auto legacy_v3_settled_key = key(74, 75);
        const auto legacy_v3_unresolved_key = key(76, 77);
        mt5bridge::WindowsFileJournalStore legacy_store(legacy_directory);
        require(legacy_store.ready(), "legacy fixture store did not open its directory");
        write_fixture(legacy_store.directory(), legacy_v1_key, 1,
                      legacy_v1_body(legacy_v1_key));
        write_fixture(legacy_store.directory(), legacy_v2_key, 2,
                      legacy_v2_body(legacy_v2_key));
        write_fixture(
            legacy_store.directory(), legacy_v3_settled_key, 3,
            legacy_v3_body(legacy_v3_settled_key,
                           mt5bridge::OperationState::filled, 5));
        write_fixture(
            legacy_store.directory(), legacy_v3_unresolved_key, 3,
            legacy_v3_body(legacy_v3_unresolved_key,
                           mt5bridge::OperationState::reconciling, 0));
        const auto legacy_v1 = legacy_store.load(legacy_v1_key);
        require(legacy_v1.found() && legacy_v1.record &&
                    !legacy_v1.record->reconciliation_descriptor &&
                    legacy_v1.record->operation_state ==
                        mt5bridge::OperationState::queued &&
                    legacy_v1.record->journal_state == mt5bridge::JournalState::created,
                "version-one journal fixture was not read conservatively");
        const auto legacy_v2 = legacy_store.load(legacy_v2_key);
        require(legacy_v2.found() && legacy_v2.record &&
                    legacy_v2.record->reconciliation_descriptor &&
                    legacy_v2.record->reconciliation_descriptor->trade_id ==
                        legacy_v2_key.trade_id &&
                    legacy_v2.record->reconciliation_descriptor->operation_id ==
                        legacy_v2_key.operation_id &&
                    legacy_v2.record->reconciliation_bindings.size() == 1 &&
                    legacy_v2.record->reconciliation_bindings.front() ==
                        mt5bridge::ReconciliationBinding{701, 730} &&
                    legacy_v2.record->settled_volume == 0 &&
                    legacy_v2.record->operation_kind ==
                        mt5bridge::OperationKind::unspecified,
                "version-two journal fixture did not preserve causal metadata");
        const auto legacy_v3_settled = legacy_store.load(legacy_v3_settled_key);
        require(legacy_v3_settled.found() && legacy_v3_settled.record &&
                    legacy_v3_settled.record->operation_kind ==
                        mt5bridge::OperationKind::open &&
                    legacy_v3_settled.record->settled_volume == 5 &&
                    legacy_v3_settled.record->reconciliation_descriptor &&
                    legacy_v3_settled.record->reconciliation_descriptor
                            ->requested_volume == 5,
                "version-three journal fixture did not migrate settled OPEN kind");
        const auto legacy_v3_unresolved =
            legacy_store.load(legacy_v3_unresolved_key);
        require(legacy_v3_unresolved.found() && legacy_v3_unresolved.record &&
                    legacy_v3_unresolved.record->operation_kind ==
                        mt5bridge::OperationKind::open &&
                    legacy_v3_unresolved.record->settled_volume == 0 &&
                    legacy_v3_unresolved.record->operation_state ==
                        mt5bridge::OperationState::reconciling,
                "version-three unresolved OPEN lost its durable kind migration");
        const auto legacy_scan = legacy_store.scan();
        require(legacy_scan.complete() && legacy_scan.records.size() == 4,
                "legacy journal fixtures did not survive a complete scan");

        mt5bridge::WindowsFileJournalStore mode_store(mode_directory);
        require(mode_store.ready(), "mode journal store did not open its directory");
        const auto gated_key = key(80, 81);
        mt5bridge::OperationJournal mode_journal(mode_store);
        require(mode_journal
                    .create(gated_key, {0x51}, mt5bridge::OperationKind::close,
                            mt5bridge::ManagedSettlementMode::allocation_gated)
                    .accepted(),
                "allocation-gated journal record was not committed");
        const auto gated = mode_store.load(gated_key);
        require(gated.found() && gated.record &&
                    gated.record->settlement_mode ==
                        mt5bridge::ManagedSettlementMode::allocation_gated,
                "allocation-gated journal mode did not survive round-trip");
        mt5bridge::WindowsFileJournalStore mode_restarted(mode_directory);
        const auto mode_scan = mode_restarted.scan();
        require(mode_scan.complete() && mode_scan.records.size() == 1 &&
                    mode_scan.records.front().settlement_mode ==
                        mt5bridge::ManagedSettlementMode::allocation_gated,
                "allocation-gated journal mode did not survive a full restart scan");
        require(!mode_journal
                     .create(key(82, 83), {0x52}, mt5bridge::OperationKind::open,
                             mt5bridge::ManagedSettlementMode::allocation_gated)
                     .accepted() &&
                    !mode_journal
                         .create(key(84, 85), {0x53}, mt5bridge::OperationKind::cancel,
                                 mt5bridge::ManagedSettlementMode::allocation_gated)
                         .accepted(),
                "allocation-gated mode was accepted for non-CLOSE operation");
        auto mode_mutation = *gated.record;
        mode_mutation.settlement_mode = mt5bridge::ManagedSettlementMode::legacy;
        ++mode_mutation.revision;
        require(mode_store.commit(mode_mutation, gated.record->revision) ==
                    mt5bridge::StoreCommitStatus::conflict,
                "journal CAS allowed settlement mode mutation");
        rewrite_v5_mode(fixture_path(mode_store.directory(), gated_key), 99);
        require(mode_store.load(gated_key).status == mt5bridge::StoreLoadStatus::invalid_record,
                "journal decoder admitted an unknown settlement mode");

        const auto v5_key = key(86, 87);
        mt5bridge::WindowsFileJournalStore anchor_writer(
            anchor_compatibility_directory);
        mt5bridge::OperationJournal anchor_journal(anchor_writer);
        require(anchor_journal
                    .create(v5_key, {0x61}, mt5bridge::OperationKind::open)
                    .accepted(),
                "journal v6 anchor fixture was not created");
        prepare(anchor_journal, v5_key);
        require(anchor_journal
                    .transition_journal(v5_key, mt5bridge::JournalState::dispatching, 91)
                    .accepted() &&
                    anchor_journal
                        .transition_operation(v5_key, mt5bridge::OperationState::submitting)
                        .accepted() &&
                    anchor_journal.persist_result(v5_key, {0xA2}).accepted() &&
                    anchor_journal
                        .transition_operation(v5_key, mt5bridge::OperationState::accepted)
                        .accepted(),
                "journal v6 anchor fixture did not reach accepted state");
        const auto v6_anchor = anchor_writer.load(v5_key);
        require(v6_anchor.found() && v6_anchor.record &&
                    v6_anchor.record->result_source_revision != 0,
                "journal v6 source anchor did not survive reopen");
        rewrite_as_v5_without_result_anchor(
            fixture_path(anchor_compatibility_directory, v5_key));
        mt5bridge::WindowsFileJournalStore v5_reader(
            anchor_compatibility_directory);
        const auto v5_record = v5_reader.load(v5_key);
        require(v5_record.found() && v5_record.record &&
                    v5_record.record->result_source_revision == 0 &&
                    v5_record.record->operation_state ==
                        mt5bridge::OperationState::accepted,
                "real journal v5 fixture did not decode without a source anchor");
        auto v5_anchor_rewrite = *v5_record.record;
        v5_anchor_rewrite.result_source_revision = v5_anchor_rewrite.revision + 1;
        ++v5_anchor_rewrite.revision;
        require(v5_anchor_rewrite.valid() &&
                    v5_reader.commit(v5_anchor_rewrite, v5_record.record->revision) ==
                        mt5bridge::StoreCommitStatus::conflict,
                "result-bearing v5 record acquired a fabricated source anchor");

        const auto operation_key = key();
        const auto lease_account = operation_key.account;
        std::uint64_t first_fencing_token = 0;
        {
            mt5bridge::WindowsSingleWriterLease lease(directory, lease_account);
            require(lease.ready(), "production writer lease did not open");
            const auto held = lease.held_fencing_token(lease_account);
            require(held && *held != 0, "writer lease did not expose a token");
            first_fencing_token = *held;
            bool capability_invoked = false;
            require(lease.with_fencing_capability(
                        lease_account, *held,
                        [&capability_invoked]() { capability_invoked = true; }),
                    "writer lease did not expose an authoritative capability");
            require(capability_invoked,
                    "writer lease capability did not run its publication callback");
            require(!lease.held_fencing_token(mt5bridge::AccountKey{"Other-Trade", 43}),
                    "writer lease exposed its token to another account");

            mt5bridge::WindowsSingleWriterLease duplicate(directory, lease_account);
            require(!duplicate.ready() &&
                        !duplicate.held_fencing_token(lease_account),
                    "duplicate account owner acquired the writer lease");
        }
        {
            mt5bridge::WindowsSingleWriterLease successor(directory, lease_account);
            require(successor.ready(), "writer lease was not reacquired after release");
            const auto held = successor.held_fencing_token(lease_account);
            require(held && *held > first_fencing_token,
                    "fencing epoch did not advance durably");
        }

        mt5bridge::OperationJournal journal(store);
        require(journal
                    .create(operation_key, {0x01, 0x02, 0x03},
                            mt5bridge::OperationKind::open)
                    .accepted(),
                "file-backed create was not committed");
        prepare(journal, operation_key);
        require(journal.transition_journal(operation_key,
                                           mt5bridge::JournalState::dispatching, 77)
                    .accepted(),
                "dispatching barrier was not committed");

        mt5bridge::WindowsFileJournalStore recovered_store(directory);
        const auto recovered_record = recovered_store.load(operation_key);
        require(recovered_record.found() && recovered_record.record->journal_state ==
                                       mt5bridge::JournalState::dispatching &&
                    recovered_record.record->operation_kind ==
                                       mt5bridge::OperationKind::open &&
                    recovered_record.record->settlement_mode ==
                        mt5bridge::ManagedSettlementMode::legacy &&
                    recovered_record.record->fencing_token == 77 &&
                    recovered_record.record->reconciliation_descriptor &&
                    recovered_record.record->reconciliation_descriptor->valid() &&
                    recovered_record.record->reconciliation_descriptor->predicates.size() ==
                        2 &&
                    recovered_record.record->reconciliation_descriptor->predicates.front()
                            .ticket ==
                        20 &&
                    recovered_record.record->reconciliation_descriptor->predicates.back()
                            .history_window &&
                    recovered_record.record->reconciliation_descriptor->predicates.back()
                            .history_window->from_msc ==
                        1000 &&
                    recovered_record.record->reconciliation_descriptor->predicates.back()
                            .history_window->to_msc ==
                        2000,
                "dispatching record or reconciliation descriptor did not survive store reopen");

        mt5bridge::OperationJournal owner_a(store);
        mt5bridge::OperationJournal owner_b(recovered_store);
        require(owner_a.recover(operation_key).accepted() &&
                    owner_b.recover(operation_key).accepted(),
                "two owner loops could not recover the same record");
        require(owner_a.transition_operation(operation_key,
                                             mt5bridge::OperationState::submitting)
                    .accepted(),
                "first owner could not claim submitting");
        require(owner_b.transition_operation(operation_key,
                                             mt5bridge::OperationState::submitting)
                        .status == mt5bridge::JournalMutationStatus::conflict,
                "stale owner overwrote the durable revision");
        const auto persisted_result = owner_a.persist_result(operation_key, {0xA0, 0x01});
        require(persisted_result.accepted() && persisted_result.record &&
                    persisted_result.record->result_source_revision ==
                        persisted_result.record->revision,
                "result payload was not atomically persisted with its exact source anchor");
        require(owner_a.transition_operation(operation_key,
                                             mt5bridge::OperationState::accepted)
                    .accepted(),
                "accepted state was not committed after result persistence");

        mt5bridge::WindowsFileJournalStore result_store(directory);
        const auto result_record = result_store.load(operation_key);
        require(result_record.found() && result_record.record->operation_state ==
                                       mt5bridge::OperationState::accepted &&
                    result_record.record->result_source_revision != 0 &&
                    result_record.record->result_source_revision <
                        result_record.record->revision &&
                    result_record.record->result_payload ==
                        std::vector<std::uint8_t>({0xA0, 0x01}),
                "result payload did not survive reopen");
        auto rewritten_request = *result_record.record;
        rewritten_request.request_payload = {0xB0, 0x02};
        ++rewritten_request.revision;
        require(rewritten_request.valid() &&
                    result_store.commit(rewritten_request, result_record.record->revision) ==
                        mt5bridge::StoreCommitStatus::conflict,
                "request payload was rewritten after result persistence");
        auto rewritten_result = *result_record.record;
        rewritten_result.result_payload = {0xB1, 0x03};
        ++rewritten_result.revision;
        require(rewritten_result.valid() &&
                    result_store.commit(rewritten_result, result_record.record->revision) ==
                        mt5bridge::StoreCommitStatus::conflict,
                "result payload was rewritten after result persistence");
        auto rewritten_descriptor = *result_record.record;
        require(rewritten_descriptor.reconciliation_descriptor.has_value(),
                "result-bearing record lost its reconciliation descriptor");
        ++rewritten_descriptor.reconciliation_descriptor->requested_volume;
        ++rewritten_descriptor.revision;
        require(rewritten_descriptor.valid() &&
                    result_store.commit(rewritten_descriptor,
                                        result_record.record->revision) ==
                        mt5bridge::StoreCommitStatus::conflict,
                "reconciliation descriptor was rewritten after result persistence");
        auto rewritten_fencing = *result_record.record;
        ++rewritten_fencing.fencing_token;
        ++rewritten_fencing.revision;
        require(rewritten_fencing.valid() &&
                    result_store.commit(rewritten_fencing, result_record.record->revision) ==
                        mt5bridge::StoreCommitStatus::conflict,
                "fencing token was rewritten after result persistence");
        auto rewritten_kind = *result_record.record;
        rewritten_kind.operation_kind = mt5bridge::OperationKind::close;
        ++rewritten_kind.revision;
        require(result_store.commit(rewritten_kind, result_record.record->revision) ==
                    mt5bridge::StoreCommitStatus::conflict,
                "durable operation kind was rewritten after creation");
        auto rewritten_anchor = *result_record.record;
        ++rewritten_anchor.result_source_revision;
        ++rewritten_anchor.revision;
        require(rewritten_anchor.valid() &&
                    result_store.commit(rewritten_anchor, result_record.record->revision) ==
                        mt5bridge::StoreCommitStatus::conflict,
                "durable result source anchor was rewritten after persistence");
        const auto settled_reconciling = owner_a.transition_operation(
            operation_key, mt5bridge::OperationState::reconciling);
        require(settled_reconciling.accepted(),
                "managed operation did not enter reconciliation");
        require(settled_reconciling.record &&
                    settled_reconciling.record->result_source_revision ==
                        result_record.record->result_source_revision,
                "reconciling transition changed the result source anchor");
        require(owner_a.transition_journal(operation_key,
                                           mt5bridge::JournalState::reconciling)
                    .accepted(),
                "settlement journal barrier was not committed");
        const auto reconciling_record = owner_a.find(operation_key);
        require(reconciling_record.has_value(), "reconciling record was not retained");
        auto settled_record_value = *reconciling_record;
        settled_record_value.operation_state = mt5bridge::OperationState::filled;
        settled_record_value.settled_volume = 5;
        ++settled_record_value.revision;
        require(settled_record_value.valid() &&
                    store.commit(settled_record_value, reconciling_record->revision) ==
                        mt5bridge::StoreCommitStatus::committed,
                "settled managed volume was not committed");
        mt5bridge::WindowsFileJournalStore settled_store(directory);
        const auto settled_record = settled_store.load(operation_key);
        require(settled_record.found() && settled_record.record->operation_state ==
                                       mt5bridge::OperationState::filled &&
                    settled_record.record->settled_volume == 5 &&
                    settled_record.record->result_source_revision ==
                        result_record.record->result_source_revision &&
                    settled_record.record->result_payload ==
                        result_record.record->result_payload &&
                    settled_record.record->reconciliation_descriptor &&
                    settled_record.record->reconciliation_descriptor->requested_volume == 5,
                "settled managed volume did not survive store reopen");

        auto rewritten_binding = *legacy_v2.record;
        ++rewritten_binding.reconciliation_bindings.front().broker_ticket;
        ++rewritten_binding.revision;
        require(rewritten_binding.valid() &&
                    legacy_store.commit(rewritten_binding, legacy_v2.record->revision) ==
                        mt5bridge::StoreCommitStatus::conflict,
                "reconciliation binding was rewritten after result persistence");
        require(result_store.load(key(99, 100)).status ==
                    mt5bridge::StoreLoadStatus::not_found,
                "missing operation was not distinguished from storage failure");

        const auto duplicate_key = key(8, 12);
        mt5bridge::OperationJournal duplicate_owner(result_store);
        require(duplicate_owner
                    .create(duplicate_key, {0x09}, mt5bridge::OperationKind::close)
                    .accepted(),
                "duplicate setup create failed");
        mt5bridge::OperationJournal second_duplicate_owner(result_store);
        require(second_duplicate_owner.create(duplicate_key, {0x0A}).status ==
                    mt5bridge::JournalMutationStatus::conflict,
                "create CAS did not reject an existing durable record");

        mt5bridge::OperationJournal restarted(result_store);
        const auto recovered_all = restarted.recover_all();
        require(recovered_all.accepted() && recovered_all.records().size() == 2 &&
                    restarted.find(operation_key) && restarted.find(duplicate_key) &&
                    restarted.find(duplicate_key)->operation_kind ==
                        mt5bridge::OperationKind::close,
                "restart enumeration did not recover every durable operation");

        const auto crash_key = key(20, 21);
        {
            mt5bridge::OperationJournal before_crash(store);
            require(before_crash.create(crash_key, {0x0D}).accepted(),
                    "crash-case operation create failed");
            prepare(before_crash, crash_key);
            require(before_crash
                        .transition_journal(crash_key, mt5bridge::JournalState::dispatching,
                                             88)
                        .accepted() &&
                        before_crash
                            .transition_operation(crash_key,
                                                   mt5bridge::OperationState::submitting)
                            .accepted(),
                    "crash-case submitting state was not committed");
        }
        {
            mt5bridge::WindowsFileJournalStore post_crash_store(directory);
            mt5bridge::OperationJournal after_crash(post_crash_store);
            const auto crash_recovered = after_crash.recover_all();
            const auto crash_record = after_crash.find(crash_key);
            require(crash_recovered.accepted() && crash_record &&
                        crash_record->journal_state == mt5bridge::JournalState::dispatching &&
                        crash_record->operation_state == mt5bridge::OperationState::submitting &&
                        !mt5bridge::OperationJournal::can_transition_operation(
                            mt5bridge::OperationState::submitting,
                            mt5bridge::OperationState::submitting),
                    "restart did not rediscover unresolved submitting operation");
        }

        const auto cwd_root = directory / "cwd-regression";
        const auto cwd_a = cwd_root / "a";
        const auto cwd_b = cwd_root / "b";
        std::filesystem::create_directories(cwd_a);
        std::filesystem::create_directories(cwd_b);
        std::filesystem::current_path(cwd_a);
        mt5bridge::WindowsFileJournalStore anchored_store("relative-journal");
        require(anchored_store.ready() && anchored_store.directory().is_absolute(),
                "relative journal path was not anchored at construction");
        const auto anchored_key = key(15, 16);
        mt5bridge::OperationJournal anchored_journal(anchored_store);
        require(anchored_journal.create(anchored_key, {0x0B}).accepted(),
                "relative journal create failed");
        const auto anchored_directory = anchored_store.directory();
        std::filesystem::current_path(cwd_b);
        const auto anchored_load = anchored_store.load(anchored_key);
        require(anchored_load.found() && anchored_store.directory() == anchored_directory,
                "journal operations followed a changed process CWD");
        std::filesystem::current_path(original_cwd);

        std::size_t record_count = 0;
        for (const auto &entry : std::filesystem::directory_iterator(directory)) {
            if (entry.path().extension() == L".bin") {
                std::ofstream corrupt(entry.path(),
                                      std::ios::binary | std::ios::trunc);
                corrupt.put('X');
                ++record_count;
            }
        }
        require(record_count == 3, "record files were not created");
        const auto corrupt_load = result_store.load(operation_key);
        require(corrupt_load.status == mt5bridge::StoreLoadStatus::invalid_record,
                "corrupt record was accepted during recovery");
        require(!result_store.last_error().empty(),
                "corrupt record did not produce a diagnostic");
        require(result_store.scan().status == mt5bridge::StoreScanStatus::invalid_record,
                "corrupt record did not invalidate complete restart scan");
        mt5bridge::OperationJournal corrupted_journal(result_store);
        require(corrupted_journal.recover(operation_key).status ==
                    mt5bridge::JournalMutationStatus::invalid_record,
                "corrupt single-record recovery was reported as missing");
        require(corrupted_journal.recover_all().status() ==
                    mt5bridge::JournalMutationStatus::invalid_record &&
                    !corrupted_journal.find(operation_key),
                "corrupt restart scan partially replaced the owner cache");
        auto replacement_candidate = *result_record.record;
        ++replacement_candidate.revision;
        require(result_store.commit(replacement_candidate, result_record.record->revision) ==
                    mt5bridge::StoreCommitStatus::io_error,
                "corrupt record was overwritten instead of failing closed");

        std::filesystem::path epoch_path;
        for (const auto &entry : std::filesystem::directory_iterator(directory)) {
            if (entry.path().extension() == L".epoch") {
                epoch_path = entry.path();
                break;
            }
        }
        require(!epoch_path.empty(), "fencing epoch file was not created");
        std::vector<char> epoch_bytes;
        {
            std::ifstream input(epoch_path, std::ios::binary);
            epoch_bytes.assign(std::istreambuf_iterator<char>(input),
                               std::istreambuf_iterator<char>());
        }
        require(epoch_bytes.size() > 8, "fencing epoch envelope was unexpectedly short");
        {
            auto corrupt_bytes = epoch_bytes;
            std::ofstream corrupt_epoch(epoch_path,
                                        std::ios::binary | std::ios::trunc);
            corrupt_bytes[corrupt_bytes.size() / 2] ^= static_cast<char>(0x01);
            corrupt_epoch.write(corrupt_bytes.data(),
                                static_cast<std::streamsize>(corrupt_bytes.size()));
        }
        mt5bridge::WindowsSingleWriterLease corrupt_lease(directory, lease_account);
        require(!corrupt_lease.ready() && !corrupt_lease.last_error().empty(),
                "corrupt fencing epoch was accepted");
        {
            std::ofstream restore_epoch(epoch_path,
                                        std::ios::binary | std::ios::trunc);
            restore_epoch.write(epoch_bytes.data(),
                                static_cast<std::streamsize>(epoch_bytes.size()));
        }
        mt5bridge::WindowsSingleWriterLease successor_while_failed(directory,
                                                                     lease_account);
        require(successor_while_failed.ready(),
                "failed lease retained the account lock after initialization error");

        std::filesystem::remove_all(directory, cleanup_error);
        std::filesystem::remove_all(legacy_directory, cleanup_error);
        std::filesystem::remove_all(mode_directory, cleanup_error);
        std::filesystem::remove_all(anchor_compatibility_directory, cleanup_error);
        std::filesystem::remove_all(encoding_compatibility_directory, cleanup_error);
        std::cout << "file journal store checks passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception &error) {
        std::filesystem::current_path(original_cwd);
        std::filesystem::remove_all(directory, cleanup_error);
        std::filesystem::remove_all(legacy_directory, cleanup_error);
        std::filesystem::remove_all(mode_directory, cleanup_error);
        std::filesystem::remove_all(anchor_compatibility_directory, cleanup_error);
        std::filesystem::remove_all(encoding_compatibility_directory, cleanup_error);
        std::cerr << "file journal store checks failed: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
