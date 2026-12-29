/// \file manager_api.cpp
/// \brief C-only manager function table and lifetime-safe handle registry.

#include "manager_api.hpp"
#include "trade/managed_worker.hpp"
#include <mt5bridge/abi.h>

#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace {

using Worker = mt5bridge::trade::ManagedWorker;
using Registry = std::unordered_map<Mt5ManagerHandle, std::shared_ptr<Worker>>;

/// \brief Copy the worker's reason to the caller's TLS, never across the C ABI.
int worker_result(Worker &worker, int status) {
    if (status != MT5_MANAGER_FAILURE && status != MT5_MANAGER_UNAVAILABLE)
        return status;
    if (const auto cause = worker.failure()) {
        try {
            std::rethrow_exception(cause);
        } catch (const std::exception &error) {
            mt5bridge::bridge::manager_error(error.what());
        } catch (...) {
            mt5bridge::bridge::manager_error("unknown manager worker failure");
        }
    }
    return status;
}

/// \brief Never hold this mutex across runtime entry, initial recovery or a join.
std::mutex registry_mutex;
Registry workers;
bool admitting = false;
Mt5ManagerHandle next_handle = 0;

/// \brief Converts exceptions and private results to a stable status and borrowed TLS text.
template<class Function>
int manager_call(Function operation) try {
    mt5bridge::bridge::manager_error(nullptr);
    const int rc = operation();
    if (rc != MT5_MANAGER_OK && mt5bridge_last_error())
        return rc;
    switch (rc) {
    case MT5_MANAGER_OK: break;
    case MT5_MANAGER_INVALID: mt5bridge::bridge::manager_error("invalid V1 manager arguments"); break;
    case MT5_MANAGER_STOPPED: mt5bridge::bridge::manager_error("manager or runtime stopped"); break;
    case MT5_MANAGER_BUSY: mt5bridge::bridge::manager_error("manager or account busy"); break;
    case MT5_MANAGER_UNAVAILABLE:
        mt5bridge::bridge::manager_error("manager requires pinned DEMO account and exclusive journal lease");
        break;
    default: mt5bridge::bridge::manager_error("manager operation failed"); break;
    }
    return rc;
} catch (const std::invalid_argument &error) {
    try { mt5bridge::bridge::manager_error(error.what()); } catch (...) {}
    return MT5_MANAGER_INVALID;
} catch (...) {
    try { mt5bridge::bridge::manager_error("manager call failed"); } catch (...) {}
    return MT5_MANAGER_FAILURE;
}

/// \brief A retained worker object cannot make an expired generation usable again.
std::shared_ptr<Worker> lookup(Mt5ManagerHandle handle, bool stopping = false) {
    std::lock_guard<std::mutex> lock(registry_mutex);
    const auto found = workers.find(handle);
    return (admitting || stopping) && found != workers.end() ? found->second : nullptr;
}

/// \brief Retains the registry slot until the join completes so shutdown also waits.
void retire(Mt5ManagerHandle handle, const std::shared_ptr<Worker> &worker) {
    worker->stop();
    std::lock_guard<std::mutex> lock(registry_mutex);
    workers.erase(handle);
}

extern "C" {

/// \brief Publishes the worker under the registry lock and waits for recovery outside it.
static int start_manager(const Mt5ManagerOptionsV1 *options, Mt5ManagerHandle *out) {
    return manager_call([&]() -> int {
        if (!out)
            return MT5_MANAGER_INVALID;
        *out = 0;
        if (!options || options->struct_size != sizeof(*options) ||
            !options->directory_utf8 || !*options->directory_utf8 ||
            !options->server_utf8 || !*options->server_utf8 || !options->login ||
            options->event_capacity < 2 || options->event_capacity > 1024)
            return MT5_MANAGER_INVALID;
        auto worker = std::make_shared<Worker>(*options);
        Mt5ManagerHandle id = 0;
        {
            std::lock_guard<std::mutex> lock(registry_mutex);
            if (!admitting)
                return MT5_MANAGER_STOPPED;
            for (const auto &entry : workers)
                if (entry.second->account() == worker->account())
                    return MT5_MANAGER_BUSY;
            if (next_handle == (std::numeric_limits<Mt5ManagerHandle>::max)())
                return MT5_MANAGER_FAILURE;
            id = ++next_handle;
            workers.emplace(id, worker);
            try {
                worker->start();
            } catch (...) {
                workers.erase(id);
                throw;
            }
        }
        if (!worker->ready() || lookup(id) != worker) {
            retire(id, worker);
            return worker_result(*worker, MT5_MANAGER_UNAVAILABLE);
        }
        *out = id;
        return MT5_MANAGER_OK;
    });
}

/// \brief Copies intent strings; the worker never retains caller memory.
static int submit_intent(Mt5ManagerHandle id, const Mt5ManagerIntentV1 *input, std::uint64_t *command) {
    return manager_call([&]() -> int {
        if (!command)
            return MT5_MANAGER_INVALID;
        *command = 0;
        if (!input)
            return MT5_MANAGER_INVALID;
        const auto worker = lookup(id);
        return worker ? worker_result(*worker, worker->submit(*input, *command)) : MT5_MANAGER_STOPPED;
    });
}

/// \brief Returns a host-owned copy of retained state.
static int snapshot(Mt5ManagerHandle id, Mt5ManagerSnapshotV1 *out) {
    return manager_call([&]() -> int {
        if (!out)
            return MT5_MANAGER_INVALID;
        *out = {};
        const auto worker = lookup(id);
        return worker ? worker_result(*worker, worker->snapshot(*out)) : MT5_MANAGER_STOPPED;
    });
}

/// \brief Pops a single event; application handling stays outside the DLL.
static int poll_event(Mt5ManagerHandle id, Mt5ManagerEventV1 *out) {
    return manager_call([&]() -> int {
        if (!out)
            return MT5_MANAGER_INVALID;
        *out = {};
        const auto worker = lookup(id);
        return worker ? worker_result(*worker, worker->poll(*out)) : MT5_MANAGER_STOPPED;
    });
}

/// \brief Idempotently stops an owner and releases its lease before returning.
static int stop_manager(Mt5ManagerHandle id) {
    return manager_call([&] {
        if (const auto worker = lookup(id, true))
            retire(id, worker);
        return MT5_MANAGER_OK;
    });
}

} // extern "C"
} // namespace

namespace mt5bridge::bridge {

void allow_managers(bool enabled) {
    std::lock_guard<std::mutex> lock(registry_mutex);
    admitting = enabled;
}

void drain_managers() {
    // Keep handles visible to concurrent stop() until their join completes.
    // Admission has closed and retire() tolerates another caller joining first.
    for (;;) {
        std::shared_ptr<Worker> worker;
        Mt5ManagerHandle id;
        {
            std::lock_guard<std::mutex> lock(registry_mutex);
            if (workers.empty())
                return;
            id = workers.begin()->first;
            worker = workers.begin()->second;
        }
        retire(id, worker);
    }
}

} // namespace mt5bridge::bridge

extern "C" MT5BRIDGE_EXPORT int mt5bridge_manager_api_v1(uint32_t size, Mt5ManagerApiV1 *api) {
    return manager_call([&] {
        if (!api || size != sizeof(*api))
            return MT5_MANAGER_INVALID;
        *api = {MT5BRIDGE_MANAGER_API_V1, sizeof(*api), start_manager,
                submit_intent, snapshot, poll_event, stop_manager};
        return MT5_MANAGER_OK;
    });
}
