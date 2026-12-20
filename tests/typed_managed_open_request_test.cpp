/// \file typed_managed_open_request_test.cpp
/// \brief Exercises source-owned canonical requests, durable replay and immutable CAS.

#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include "typed_managed_open_request.hpp"
#include "file_store_support.hpp"
#include "python_ref.hpp"
#include "private_owner_loop.hpp"
#include <mt5bridge/abi.h>
#include <mt5bridge/dispatch/managed_settlement_preparation.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>

namespace {
using namespace mt5bridge;
using namespace mt5bridge::trade;
using namespace mt5bridge::dispatch;
using runtime::PyRef;
using Status = TypedManagedOpenRequestStatus;

static_assert(!std::is_default_constructible_v<CanonicalManagedOpenRequest>);
static_assert(!std::is_constructible_v<CanonicalManagedOpenRequest, TypedManagedOpenBinding,
                                     std::vector<std::uint8_t>, ManagedOpenCapabilitySnapshot>);

/// \brief Keeps all checks active in Windows Release.
void require(bool value, const char *message) {
    if (!value) throw std::runtime_error(message);
}

/// \brief Owns only this test's fresh absolute metadata directory.
struct Directory {
    std::filesystem::path path;
    Directory() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (unsigned index = 0; index != 100; ++index) {
            path = std::filesystem::temp_directory_path() /
                ("mt5bridge-typed-" + std::to_string(stamp) + "-" + std::to_string(index));
            if (std::filesystem::create_directory(path)) return;
        }
        throw std::runtime_error("cannot create isolated directory");
    }
    ~Directory() { std::error_code error; std::filesystem::remove_all(path, error); }
};

/// \brief Owns DLL interpreter lifetime; tests never connect to a terminal.
struct Runtime {
    Runtime() { require(mt5bridge_initialize(nullptr) == 0, "runtime start failed"); }
    ~Runtime() { mt5bridge_shutdown(); }
};

/// \brief Configures or inspects fake source under the GIL, outside collector calls.
void python(const char *script) {
    const auto gil = PyGILState_Ensure();
    const int result = PyRun_SimpleString(script);
    PyGILState_Release(gil);
    require(result == 0, "fake configuration/audit failed");
}

/// \brief Collects real source evidence from the fake through actual runtime admission.
ManagedOpenCapabilitySnapshot source(const AccountKey &account,
                                     const WindowsSingleWriterLease &lease,
                                     const char *scenario = "empty",
                                     const std::string &symbol = "EURUSD") {
    const auto gil = PyGILState_Ensure();
    {
        PyRef module(PyImport_ImportModule("MetaTrader5"));
        PyRef result(module ? PyObject_CallMethod(module.get(), "configure", "s", scenario) : nullptr);
        require(static_cast<bool>(result), "cannot configure fake");
    }
    PyGILState_Release(gil);
    const auto result = collect_managed_open_capabilities(account, symbol, lease);
    require(result.snapshot.has_value(), "source collection failed");
    return *result.snapshot;
}

/// \brief Produces one whole-lot request with no JSON parameter or dispatch capability.
CanonicalManagedOpenRequest request(const OperationKey &key,
                                   const ManagedOpenCapabilitySnapshot &snapshot,
                                   const WindowsSingleWriterLease &lease,
                                   ManagedOpenSide side = ManagedOpenSide::buy,
                                   ManagedOpenFilling filling = ManagedOpenFilling::fok,
                                   const std::string &symbol = "EURUSD") {
    const auto result = make_typed_managed_open_request(
        key, {key.account, symbol, side, 1, filling}, snapshot, lease);
    require(result.status == Status::created && result.request.has_value(), "factory failed");
    return *result.request;
}

/// \brief Regenerates a self-consistent alternate tuple to exercise CAS, not just corruption.
std::vector<std::uint8_t> encode(TypedManagedOpenBinding binding) {
    const auto json = canonical_managed_open_json(binding);
    require(json.has_value(), "alternate binding not valid");
    binding.request_json = *json;
    const auto bytes = encode_typed_managed_open_binding(binding);
    require(bytes.has_value(), "alternate binding encode failed");
    return *bytes;
}

/// \brief Rejects replacement by another structurally valid typed tuple at the same revision.
void immutable(WindowsFileJournalStore &store, const OperationRecord &record,
               const std::vector<std::uint8_t> &payload) {
    auto changed = record;
    changed.request_payload = payload;
    ++changed.revision;
    require(store.commit(changed, record.revision) != StoreCommitStatus::committed,
            "immutable typed payload was replaced");
    const auto loaded = store.load(record.key);
    require(loaded.record && loaded.record->request_payload == record.request_payload &&
            loaded.record->revision == record.revision, "failed CAS mutated original");
}

/// \brief Checks every source-bound tuple member against native validation or immutable CAS.
void test_tampering(WindowsFileJournalStore &store, const OperationRecord &record) {
    const auto original = *decode_typed_managed_open_binding(record.request_payload);
    for (unsigned field = 0; field != 19; ++field) {
        auto value = original;
        switch (field) {
        case 0: ++value.key.account.login; break;
        case 1: value.key.account.server += "x"; break;
        case 2: ++value.key.trade_id; break;
        case 3: ++value.key.operation_id; break;
        case 4: value.symbol = "GBPUSD"; break;
        case 5: value.side = 1; break;
        case 6: value.logical_volume = 2; value.broker_volume.units *= 2; break;
        case 7: value.filling = 1; break;
        case 8: value.account_margin_mode = (value.account_margin_mode + 1) % 3; break;
        case 9: value.account_trade_mode = (value.account_trade_mode + 1) % 3; break;
        case 10: value.symbol_trade_mode = 1; break;
        case 11: value.order_modes ^= 2; break;
        case 12: value.filling_modes ^= 4; break;
        case 13: value.minimum_units = 2; break;
        case 14: value.maximum_units -= 1; break;
        case 15: value.directional_limit_units = 1000; break;
        case 16: value.source_directory += "-other"; break;
        case 17: ++value.source_fencing_token; break;
        case 18: ++value.source_runtime_generation; break;
        }
        immutable(store, record, encode(value));
    }
    auto domain = original;
    domain.quantity_domain = ManagedQuantityDomain::nanolots;
    require(!canonical_managed_open_json(domain), "legacy units silently reinterpreted");
    domain.logical_volume = 1000000000;
    auto encoded_nanos = encode(domain);
    require(decode_typed_managed_open_binding(encoded_nanos).has_value(),
            "same lot amount with exact units did not round-trip");
    immutable(store, record, encoded_nanos);
    for (const auto offset : {8U, 16U}) {
        auto mixed = encoded_nanos;
        mixed[offset] = 1;
        require(!decode_typed_managed_open_binding(mixed), "mixed domain/version accepted");
    }
    domain = original;
    domain.broker_volume.step_units = 2;
    domain.minimum_units = 2;
    immutable(store, record, encode(domain));
    domain.broker_volume.scale = 1;
    domain.broker_volume.step_units = 1;
    domain.broker_volume.units = 10;
    immutable(store, record, encode(domain));

    for (std::size_t index : {8U, 12U, 16U, 20U, 24U}) {
        auto corrupt = record.request_payload;
        corrupt[index] ^= 0x20;
        require(!decode_typed_managed_open_binding(corrupt), "unknown version/tag accepted");
        immutable(store, record, corrupt);
    }
    for (std::size_t size : {1U, 5U, 8U, 10U}) {
        auto corrupt = record.request_payload;
        corrupt.resize(size);
        require(is_typed_managed_open_payload(corrupt) &&
                !decode_typed_managed_open_binding(corrupt), "truncated typed fell back");
        immutable(store, record, corrupt);
    }
    auto corrupt = record.request_payload;
    corrupt.push_back(0);
    require(!decode_typed_managed_open_binding(corrupt), "trailing bytes accepted");
    immutable(store, record, corrupt);
    corrupt = record.request_payload;
    corrupt.back() = ' ';
    require(!decode_typed_managed_open_binding(corrupt), "edited JSON accepted");
    immutable(store, record, corrupt);
    immutable(store, record, {'{','}'});
    immutable(store, record, std::vector<std::uint8_t>(8193, 'M'));
    auto bad = original;
    bad.execution_mode = 0;
    require(!canonical_managed_open_json(bad), "unsupported execution encoded");
    bad = original; bad.broker_volume.units = 1;
    require(!canonical_managed_open_json(bad), "one logical unit became .01 lots");
    bad = original; bad.logical_volume = (std::numeric_limits<std::uint64_t>::max)();
    require(!canonical_managed_open_json(bad), "overflow encoded");
    auto downgrade = record;
    ++downgrade.revision;
    downgrade.request_encoding = RequestPayloadEncoding::opaque;
    require(store.commit(downgrade, record.revision) == StoreCommitStatus::conflict,
            "typed encoding was downgraded without changing bytes");
}

/// \brief Locates the exact existing journal file by its documented stable key encoding.
std::filesystem::path record_path(const std::filesystem::path &directory, const OperationKey &key) {
    using namespace file_store_support;
    return directory / ("op-" + hex_u64(fnv1a(key.account.server)) + "-" +
        hex_u64(key.account.login) + "-" + hex_u64(key.trade_id) + "-" +
        hex_u64(key.operation_id) + ".bin");
}

/// \brief Publishes an intentionally damaged fixture, never production journal output.
void write_fixture(const std::filesystem::path &path, const std::vector<std::uint8_t> &bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    require(static_cast<bool>(output), "fixture write failed");
}

/// \brief Preserves checksum validity so rejection proves inner version validation.
void test_corrupt_file(const std::filesystem::path &directory, const OperationRecord &record) {
    const auto path = record_path(directory, record.key);
    std::ifstream input(path, std::ios::binary);
    std::vector<std::uint8_t> original{std::istreambuf_iterator<char>(input), {}};
    require(original.size() > 32, "journal fixture unavailable");
    input.close();
    // Orphaned partial replacement is not a committed record and must be ignored.
    const auto temporary = std::filesystem::path(path.wstring() + L".tmp");
    write_fixture(temporary, {'M','T','5'});
    WindowsFileJournalStore restart(directory);
    require(restart.load(record.key).record.has_value() && restart.scan().complete(),
            "interrupted replacement damaged committed journal");
    std::filesystem::remove(temporary);
    auto damaged = original;
    std::size_t offset = 28; // MT5JNL01 + version + body length + checksum.
    std::string server;
    std::uint32_t payload_length = 0;
    require(file_store_support::read_string(damaged, offset, server) &&
            file_store_support::read_u32(damaged, offset, payload_length) &&
            payload_length == record.request_payload.size(), "fixture payload offset invalid");
    damaged.at(offset + 8) = 0x7f; // Unknown inner binding version.
    const std::vector<std::uint8_t> body(damaged.begin() + 28, damaged.end());
    const auto checksum = file_store_support::checksum(body);
    for (unsigned byte = 0; byte != 8; ++byte)
        damaged.at(20 + byte) = static_cast<std::uint8_t>(checksum >> (byte * 8));
    write_fixture(path, damaged);
    require(restart.load(record.key).status == StoreLoadStatus::invalid_record &&
            restart.scan().status == StoreScanStatus::invalid_record,
            "unknown inner version with correct outer checksum recovered");
    damaged = original; damaged.resize(original.size() / 2);
    write_fixture(path, damaged);
    require(restart.load(record.key).status == StoreLoadStatus::invalid_record &&
            restart.scan().status == StoreScanStatus::invalid_record,
            "partial committed record recovered");
    write_fixture(path, original);
    require(restart.load(record.key).record.has_value() && restart.scan().complete(),
            "fixture restoration failed");
}

/// \brief Advances the existing journal to a descriptor-bearing pre-dispatch frontier.
OperationRecord prepare(OperationJournal &journal, const OperationKey &key) {
    require(journal.transition_operation(key, OperationState::prechecking).accepted(), "state failed");
    require(journal.transition_journal(key, JournalState::prechecked).accepted(), "prechecked failed");
    require(journal.transition_journal(key, JournalState::dispatch_intent_persisted).accepted(),
            "intent transition failed");
    ObservationGraph graph(key.account);
    ReconciliationDescriptor descriptor{key.account, capture_reconciliation_baseline(graph),
        {require_active_order(123)}, OperationState::filled};
    descriptor.requested_volume = 1;
    const auto attached = journal.persist_reconciliation_descriptor(key, descriptor);
    require(attached.accepted(), "descriptor failed");
    ObservationGraph replacement(key.account);
    const auto rebased = journal.rebase_pre_dispatch_descriptor(
        key, capture_reconciliation_baseline(replacement));
    require(rebased.accepted(), "legal baseline-only rebase rejected");
    return *rebased.record;
}

/// \brief Exercises initial-state and unknown-outcome CAS rules with account-wide recovery.
void test_cas_contract(const AccountKey &account) {
    Directory directory;
    WindowsFileJournalStore store(directory.path);
    WindowsSingleWriterLease lease(directory.path, account);
    const OperationKey key{account, 8, 1};
    const auto snapshot = source(account, lease);
    const auto value = request(key, snapshot, lease);
    OperationRecord initial;
    initial.key = key;
    initial.operation_kind = OperationKind::open;
    initial.revision = 1;
    initial.request_payload = value.payload();
    initial.request_encoding = RequestPayloadEncoding::typed_managed_open;
    for (const auto state : {OperationState::prechecking, OperationState::rejected,
                             OperationState::failed}) {
        auto forged = initial;
        forged.operation_state = state;
        require(forged.valid() && store.commit(forged, std::nullopt) == StoreCommitStatus::conflict &&
                store.load(key).status == StoreLoadStatus::not_found,
                "typed initial insert bypassed created/queued");
    }
    auto forged = initial;
    ObservationGraph graph(account);
    forged.reconciliation_descriptor = ReconciliationDescriptor{account,
        capture_reconciliation_baseline(graph), {require_active_order(123)},
        OperationState::filled, key.trade_id, key.operation_id, 1};
    require(forged.valid() && store.commit(forged, std::nullopt) == StoreCommitStatus::conflict,
            "typed initial insert carried a premature descriptor");
    require(persist_typed_managed_open_request(store, value, lease).accepted(),
            "valid typed queued creation rejected");
    OperationJournal journal(store);
    require(journal.recover(key).accepted(), "CAS fixture recovery failed");
    prepare(journal, key);
    require(journal.transition_journal(key, JournalState::dispatching,
                *lease.held_fencing_token(account)).accepted() &&
            journal.transition_operation(key, OperationState::submitting).accepted(),
            "CAS fixture dispatching failed");
    const auto unresolved = journal.transition_journal(key, JournalState::reconciling);
    require(unresolved.accepted() && unresolved.record->result_payload.empty(),
            "unknown-outcome frontier was not reached");
    PrivateOwnerLoop loop(journal, account, lease);
    const OperationKey other{account, 9, 1};
    require(loop.start().ready() &&
            loop.intent_admission(other).status == PrivateOwnerLoopIntentStatus::unresolved_block,
            "unknown broker outcome did not block another account intent");
    require(journal.transition_operation(key, OperationState::rejected).status ==
                JournalMutationStatus::invalid_transition,
            "normal journal allowed rejection without broker result");
    auto rejected = *unresolved.record;
    ++rejected.revision;
    rejected.operation_state = OperationState::rejected;
    require(rejected.valid() && store.commit(rejected, unresolved.record->revision) ==
                StoreCommitStatus::conflict, "raw CAS invented a broker rejection");
    const auto retained = store.load(key);
    require(retained.record && managed_settlement_preparation_detail::same_operation(
                *retained.record, *unresolved.record) &&
            loop.intent_admission(other).status == PrivateOwnerLoopIntentStatus::unresolved_block,
            "rejected CAS changed durable content/revision or released account blocker");

    // Positive control uses the normal journal result path, not manufactured
    // terminal creation. The retained bytes represent a deterministic fake rejection.
    Directory positive_directory;
    WindowsFileJournalStore positive_store(positive_directory.path);
    WindowsSingleWriterLease positive_lease(positive_directory.path, account);
    const auto positive_source = source(account, positive_lease);
    const auto positive_request = request(key, positive_source, positive_lease);
    require(persist_typed_managed_open_request(positive_store, positive_request, positive_lease).accepted(),
            "rejection positive fixture creation failed");
    OperationJournal positive(positive_store);
    require(positive.recover(key).accepted(), "positive fixture recovery failed");
    prepare(positive, key);
    require(positive.transition_journal(key, JournalState::dispatching,
                *positive_lease.held_fencing_token(account)).accepted() &&
            positive.transition_operation(key, OperationState::submitting).accepted() &&
            positive.persist_result(key, {'r','e','j','e','c','t'}).accepted() &&
            positive.transition_operation(key, OperationState::rejected).accepted(),
            "normal result-backed rejection was rejected");
    PrivateOwnerLoop positive_loop(positive, account, positive_lease);
    require(positive_loop.start().ready() && positive_loop.intent_admission(other).accepted(),
            "result-backed terminal rejection retained an account blocker");
}

/// \brief Exercises fresh source, actual Python decoding and no-restoration replay rules.
void run() {
    Runtime runtime;
    Directory directory;
    const AccountKey account{"Collector-Demo", 424242};
    test_cas_contract(account);
    WindowsFileJournalStore store(directory.path);
    WindowsSingleWriterLease lease(directory.path, account);
    require(store.ready() && lease.ready(), "real store/lease unavailable");
    auto snapshot = source(account, lease);
    for (unsigned side = 0; side != 2; ++side) {
        for (unsigned fill = 0; fill != 2; ++fill) {
            const OperationKey key{account, 1, 1 + 2 * side + fill};
            const auto value = request(key, snapshot, lease, static_cast<ManagedOpenSide>(side),
                                        static_cast<ManagedOpenFilling>(fill));
            const auto repeat = request(key, snapshot, lease, static_cast<ManagedOpenSide>(side),
                                         static_cast<ManagedOpenFilling>(fill));
            require(value.payload() == repeat.payload(), "canonical bytes are nondeterministic");
            const auto &binding = value.binding();
            const std::string json(binding.request_json.begin(), binding.request_json.end());
            require(binding.logical_volume == 1 && binding.broker_volume.units == 100 &&
                    binding.broker_volume.scale == 2 && json.find("\"volume\":1.00") != std::string::npos,
                    "whole-lot volume not preserved in Python request");
        }
    }
    const std::string escaped = u8"FX\\\"\u20ac";
    const auto escaped_source = source(account, lease, "escaped-symbol", escaped);
    const auto escaped_request = request({account, 1, 5}, escaped_source, lease,
        ManagedOpenSide::sell, ManagedOpenFilling::ioc, escaped);
    require(escaped_request.binding().symbol == escaped, "escaped UTF-8 identity lost");
    snapshot = source(account, lease);
    for (const auto logical : {std::uint64_t{0}, std::uint64_t{9007199254740993ULL}}) {
        require(!make_typed_managed_open_request({account, 6, logical + 1},
                    {account, "EURUSD", ManagedOpenSide::buy, logical, ManagedOpenFilling::fok},
                    snapshot, lease).request, "invalid/ambiguous desired quantity accepted");
    }
    const OperationKey key{account, 2, 1};
    auto value = request(key, snapshot, lease);
    const auto created = persist_typed_managed_open_request(store, value, lease);
    require(created.accepted(), "durable typed creation failed");
    require(!persist_typed_managed_open_request(store, value, lease).accepted(), "duplicate accepted");
    test_tampering(store, *created.record);
    test_corrupt_file(directory.path, *created.record);

    OperationJournal journal(store);
    require(journal.recover(key).accepted(), "cannot recover queued typed record");
    const auto prepared = prepare(journal, key);
    auto changed = prepared;
    ++changed.revision;
    changed.reconciliation_descriptor->predicates[0] = require_active_order(124);
    require(store.commit(changed, prepared.revision) != StoreCommitStatus::committed,
            "descriptor predicates mutated");
    changed = prepared; ++changed.revision; changed.reconciliation_descriptor.reset();
    require(store.commit(changed, prepared.revision) != StoreCommitStatus::committed,
            "descriptor was removed");
    changed = prepared; ++changed.revision; changed.reconciliation_descriptor->requested_volume = 2;
    require(store.commit(changed, prepared.revision) != StoreCommitStatus::committed,
            "descriptor quantity changed");

    WindowsFileJournalStore restarted(directory.path);
    const auto loaded = restarted.load(key);
    const auto scanned = restarted.scan();
    require(loaded.record && scanned.complete() && scanned.records.size() == 1 &&
            loaded.record->request_payload == value.payload(), "prepared restart changed binding");
    snapshot = source(account, lease);
    require(revalidate_typed_managed_open_record(*loaded.record, snapshot, lease) == Status::pre_dispatch_match,
            "prepared historical record does not match fresh source");
    auto rejected = *created.record;
    rejected.operation_state = OperationState::rejected;
    require(revalidate_typed_managed_open_record(rejected, snapshot, lease) == Status::not_dispatchable,
            "rejected pre-barrier operation was reactivated by replay");
    for (const auto terminal : {OperationState::rejected, OperationState::failed}) {
        const OperationKey terminal_key{account, 7, static_cast<std::uint64_t>(terminal) + 1};
        snapshot = source(account, lease);
        const auto terminal_request = request(terminal_key, snapshot, lease);
        require(persist_typed_managed_open_request(store, terminal_request, lease).accepted(),
                "terminal fixture creation failed");
        OperationJournal terminal_journal(store);
        require(terminal_journal.recover(terminal_key).accepted() &&
                terminal_journal.transition_operation(terminal_key, OperationState::prechecking).accepted(),
                "terminal fixture preparation failed");
        const auto ended = terminal_journal.transition_operation(terminal_key, terminal);
        require(ended.accepted(), "legal terminal transition rejected");
        auto revived = *ended.record;
        ++revived.revision;
        revived.operation_state = OperationState::queued;
        require(revived.valid() && store.commit(revived, ended.record->revision) == StoreCommitStatus::conflict,
                "raw CAS reactivated a terminal operation");
        const auto retained = store.load(terminal_key);
        require(retained.record && retained.record->revision == ended.record->revision &&
                retained.record->operation_state == terminal, "terminal rewind mutated durable record");
    }
    const auto changed_policy = source(account, lease, "quarter");
    require(revalidate_typed_managed_open_record(*loaded.record, changed_policy, lease) ==
                Status::capabilities_changed, "changed capability domain accepted");
    const auto changed_maximum = source(account, lease, "changed-maximum");
    require(revalidate_typed_managed_open_record(*loaded.record, changed_maximum, lease) ==
                Status::capabilities_changed, "changed still-compatible limits accepted");
    const auto exposure = source(account, lease, "netting-exposure");
    require(!make_typed_managed_open_request({account, 3, 1},
                {account, "EURUSD", ManagedOpenSide::buy, 1, ManagedOpenFilling::fok},
                exposure, lease).request, "exposed symbol treated as unencumbered OPEN");
    for (const char *mode : {"mode-0", "mode-1", "mode-3"}) {
        const auto unsupported = source(account, lease, mode);
        require(!make_typed_managed_open_request({account, 3, 2},
                    {account, "EURUSD", ManagedOpenSide::buy, 1, ManagedOpenFilling::fok},
                    unsupported, lease).request, "unsupported mode fell through as Market");
    }

    snapshot = source(account, lease);
    for (const auto *patch : {"v['volume']=0.01", "v['symbol']='GBPUSD'", "v['type']=1",
                              "v['type_filling']=1", "v['action']=2", "v['type']=False",
                              "v['volume']=1", "v['position']=123", "del v['type_filling']"}) {
        const std::string script = std::string("import json\n_saved_loads=json.loads\n") +
            "def _wrong(*a,**k):\n v=_saved_loads(*a,**k)\n " + patch + "\n return v\njson.loads=_wrong";
        python(script.c_str());
        const auto malicious = make_typed_managed_open_request({account, 3, 3},
            {account, "EURUSD", ManagedOpenSide::buy, 1, ManagedOpenFilling::fok}, snapshot, lease);
        python("json.loads=_saved_loads");
        require(!malicious.request && malicious.status == Status::python_decode_failed,
                "actual decoder field substitution passed");
    }
    const auto dispatching = journal.transition_journal(key, JournalState::dispatching,
                                                       *lease.held_fencing_token(account));
    require(dispatching.accepted(), "dispatching transition failed");
    test_tampering(store, *dispatching.record);
    auto rewound = *dispatching.record;
    ++rewound.revision;
    rewound.journal_state = JournalState::dispatch_intent_persisted;
    rewound.fencing_token = 0;
    require(rewound.valid() && store.commit(rewound, dispatching.record->revision) == StoreCommitStatus::conflict,
            "raw CAS rewound a committed dispatch barrier");
    auto refenced = *dispatching.record;
    ++refenced.revision;
    ++refenced.fencing_token;
    require(refenced.valid() && store.commit(refenced, dispatching.record->revision) == StoreCommitStatus::conflict,
            "raw CAS replaced a committed fencing token");
    const auto retained_dispatch = store.load(key);
    require(retained_dispatch.record && retained_dispatch.record->revision == dispatching.record->revision &&
            retained_dispatch.record->journal_state == JournalState::dispatching &&
            retained_dispatch.record->fencing_token == dispatching.record->fencing_token,
            "failed rewind mutated durable dispatch frontier");
    require(!journal.transition_journal(key, JournalState::dispatching,
                                       *lease.held_fencing_token(account)).accepted(),
            "dispatching barrier repeated");
    OperationJournal recovered(restarted);
    const auto post = recovered.recover(key);
    require(post.accepted() && revalidate_typed_managed_open_record(*post.record, snapshot, lease) ==
                Status::reconcile_only, "post-barrier replay regained send authority");
    ObservationGraph admission_graph(account);
    EnvironmentConsistencyRequest scope;
    scope.require_active_orders = true;
    DispatchAdmissionBarrier admission(recovered, admission_graph, scope);
    DispatchAdmissionRequest admission_request;
    admission_request.current_account = account;
    const auto admission_result = admission.admit(key, admission_request, lease);
    require(admission_result.status == DispatchAdmissionStatus::invalid_state &&
            !admission_result.permit, "recovered dispatching produced a new permit");
    // Journal-only positive control: these fixture result bytes are not a broker
    // result or evidence-backed settlement, and no transport is invoked.
    require(recovered.transition_operation(key, OperationState::submitting).accepted(),
            "legal submitting transition rejected");
    require(recovered.persist_result(key, {'o','k'}).accepted() &&
            recovered.transition_operation(key, OperationState::accepted).accepted() &&
            recovered.transition_journal(key, JournalState::reconciling).accepted(),
            "legal result progression rejected");
    const auto reconciling = recovered.transition_operation(key, OperationState::reconciling);
    require(reconciling.accepted(), "legal reconciliation transition rejected");
    test_tampering(store, *reconciling.record);
    require(revalidate_typed_managed_open_record(*reconciling.record, snapshot, lease) ==
                Status::reconcile_only, "result-bearing replay regained authority");

    OperationRecord legacy;
    legacy.key = {account, 4, 1}; legacy.revision = 1;
    legacy.operation_kind = OperationKind::open;
    legacy.request_payload = {'{','}'};
    require(store.commit(legacy, std::nullopt) == StoreCommitStatus::committed, "legacy create failed");
    auto upgrade = *created.record;
    upgrade.key = legacy.key; upgrade.revision = 2;
    auto upgraded_binding = value.binding(); upgraded_binding.key = legacy.key;
    upgrade.request_payload = encode(upgraded_binding);
    require(store.commit(upgrade, 1) != StoreCommitStatus::committed, "legacy gained typed authority");
    require(revalidate_typed_managed_open_record(legacy, snapshot, lease) == Status::invalid_binding,
            "legacy record gained replay authority");

    Directory other;
    WindowsSingleWriterLease other_lease(other.path, account);
    require(!make_typed_managed_open_request({account, 5, 1},
                {account, "EURUSD", ManagedOpenSide::buy, 1, ManagedOpenFilling::fok},
                snapshot, other_lease).request, "foreign lease namespace authorized request");
    std::this_thread::sleep_for(std::chrono::milliseconds{1100});
    require(!make_typed_managed_open_request({account, 5, 2},
                {account, "EURUSD", ManagedOpenSide::buy, 1, ManagedOpenFilling::fok},
                snapshot, lease).request, "expired source authorized request");
    require(!persist_typed_managed_open_request(store, value, lease).accepted(), "expired factory persisted");
    python("import MetaTrader5 as mt5\nassert mt5.stats()['order_send']==0");
}
} // namespace

/// \brief Runs the deterministic no-send regression suite with Release assertions enabled.
int main() {
    try { run(); std::cout << "typed managed OPEN request checks passed\n"; return 0; }
    catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
