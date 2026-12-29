/// \file managed_runtime.cpp
/// \brief Trade-critical interpreter entry, one-shot transport and account-bracketed observations.

#ifndef PY_SSIZE_T_CLEAN
#define PY_SSIZE_T_CLEAN
#endif
#include <Python.h>

#include "managed_runtime.hpp"
#include "managed_execution_trace.hpp"
#include "observation_buffers.hpp"
#include "runtime/python_ref.hpp"
#include "runtime/runtime_entry.hpp"
#include "canonical_managed_request.hpp"

#include <memory>
#include <stdexcept>
#include <utility>

namespace mt5bridge::trade::detail {

bool managed_request_decodes_in_runtime(const OperationRecord &record,
                                         std::uint64_t generation) {
    return runtime::with_trade_runtime(generation, [&] {
        runtime::PyRef mapping(runtime::decode_dispatch_request(record));
        return static_cast<bool>(mapping);
    });
}

} // namespace mt5bridge::trade::detail

namespace mt5bridge::runtime {

ManagedRuntime::ManagedRuntime() : generation_(running_generation()) {}

std::optional<std::uint32_t> ManagedRuntime::receipt_code(const OperationRecord &record) const {
    std::optional<std::uint32_t> result;
    with_trade_runtime(generation_, [&] {
        result = decode_managed_receipt(record);
        return result.has_value();
    });
    return result;
}

bool ManagedRuntime::with_dispatch(
    const OperationRecord &checked, const trade::ManagedOpenCapabilitySnapshot &source,
    const WindowsSingleWriterLease &lease, const std::function<void()> &dispatch) {
#if defined(MT5BRIDGE_INTERNAL_TESTING)
    auto &trace = trade::execution_trace;
    trace.admission = "runtime_or_source";
    trace.before = source.diagnostic_ages_ms();
#endif
    const auto current = [&] {
        return source.runtime_generation() == generation_ &&
               trade::managed_open_capabilities_current(source, lease) &&
               checked.request_encoding != RequestPayloadEncoding::opaque &&
               checked.journal_state == JournalState::dispatch_intent_persisted &&
               checked.operation_state == OperationState::prechecking;
    };
    return with_trade_runtime(generation_, [&] {
#if defined(MT5BRIDGE_INTERNAL_TESTING)
        trace.admission = "module";
#endif
        PyRef mt5(PyImport_ImportModule("MetaTrader5"));
        if (!mt5) {
            PyErr_Clear();
            return false;
        }
        Mt5PythonAccountProbe probe(mt5.get(), true);
        if (probe.current_account() != std::optional<AccountKey>(checked.key.account)) {
#if defined(MT5BRIDGE_INTERNAL_TESTING)
            trace.admission = "account_mismatch";
#endif
            PyErr_Clear();
            return false;
        }
#if defined(MT5BRIDGE_INTERNAL_TESTING)
        trace.before = source.diagnostic_ages_ms();
        trace.admission = "deadline";
#endif
        if (!source.within_deadlines())
            return false;
#if defined(MT5BRIDGE_INTERNAL_TESTING)
        trace.admission = "account_ok";
#endif
        module_ = mt5.get();
        source_ = &source;
        checked_ = &checked;
        try {
            dispatch();
        } catch (...) {
            checked_ = nullptr;
            source_ = nullptr;
            module_ = nullptr;
            throw;
        }
        checked_ = nullptr;
        source_ = nullptr;
        module_ = nullptr;
        return true;
    }, current);
}

std::optional<AccountKey> ManagedRuntime::current_account() {
    if (!module_)
        return std::nullopt;
    auto account = Mt5PythonAccountProbe(module_, true).current_account();
#if defined(MT5BRIDGE_INTERNAL_TESTING)
    if (checked_) {
        ++trade::execution_trace.probes;
        if (account && *account == checked_->key.account)
            ++trade::execution_trace.matched;
    }
#endif
    if (!account)
        PyErr_Clear();
    return account;
}

BackendCallResult ManagedRuntime::submit_once(const OperationRecord &record) {
#if defined(MT5BRIDGE_INTERNAL_TESTING)
    trade::execution_trace.transport = "scope_mismatch";
#endif
    const auto *checked = std::exchange(checked_, nullptr);
    if (!module_ || !checked || record.key != checked->key ||
        record.journal_state != JournalState::dispatching ||
        record.operation_state != OperationState::submitting ||
        record.request_encoding != checked->request_encoding ||
        record.request_payload != checked->request_payload)
        return {};
    if (entering_transport_)
        entering_transport_();
    return Mt5PythonDispatchTransport(module_, *this).submit_checked(record, source_);
}

/// \brief Moves observations out of a DLL-owned buffer without exporting storage.
template<class Query, class Parameters, class Buffer>
static auto read_managed_rows(Query query, const Parameters &parameters,
                              void (*release)(Buffer *)) {
    Buffer *raw = nullptr;
    const auto status = query(&parameters, &raw);
    std::unique_ptr<Buffer, decltype(release)> buffer(raw, release);
    if (status != 0 || !buffer)
        throw std::runtime_error("incomplete managed observation");
    return std::move(buffer->values);
}

AccountKey ManagedRuntime::observation_account() const {
    Mt5AccountInfo info{};
    if (mt5bridge_account_info(&info) != 0)
        throw std::runtime_error("managed observation account unavailable");
    if (!generation_ || running_generation() != generation_)
        throw std::runtime_error("managed observation runtime changed");
    return make_account_key(info);
}

ObservationBatch ManagedRuntime::collect(const ObservationCollectionRequest &request) {
    if (!request.valid() || !request.observe_active_orders || !request.observe_positions ||
        !request.history_orders_window || !request.history_deals_window ||
        request.position_history_order != PositionHistoryOrder::positions_before_history_deals)
        throw std::invalid_argument("managed observation needs all four domains");
    ObservationBatch result;
    result.account = observation_account();
    result.observed_domains = ObservationDomain::active_orders | ObservationDomain::positions |
                              ObservationDomain::history_orders | ObservationDomain::history_deals;
    result.history_orders_window = request.history_orders_window;
    result.history_deals_window = request.history_deals_window;
    result.position_history_order = request.position_history_order;
    // Each existing typed reader owns its lane/GIL and exact millisecond filtering.
    result.active_orders = read_managed_rows(
        mt5bridge_query_orders, Mt5OrdersRequest{}, mt5bridge_order_buffer_free);
    result.positions = read_managed_rows(
        mt5bridge_query_positions, Mt5PositionsRequest{}, mt5bridge_position_buffer_free);
    Mt5HistoryOrdersRequest orders{};
    orders.from_msc = request.history_orders_window->from_msc;
    orders.to_msc = request.history_orders_window->to_msc;
    result.history_orders = read_managed_rows(
        mt5bridge_query_history_orders, orders, mt5bridge_history_order_buffer_free);
    Mt5HistoryDealsRequest deals{};
    deals.from_msc = request.history_deals_window->from_msc;
    deals.to_msc = request.history_deals_window->to_msc;
    result.history_deals = read_managed_rows(
        mt5bridge_query_history_deals, deals, mt5bridge_deal_buffer_free);
    if (observation_account() != result.account)
        throw std::runtime_error("account changed while collecting managed history");
    return result;
}

} // namespace mt5bridge::runtime
