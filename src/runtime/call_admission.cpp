/// \file call_admission.cpp
/// \brief Single interpreter gate, runtime generation and per-thread diagnostics.

#include "call_admission.hpp"
#include "runtime_entry.hpp"

#include <condition_variable>
#include <exception>

namespace mt5bridge::runtime {

std::mutex g_mutex;
// Serializes calls into the embedded interpreter without extending the state mutex
// across potentially slow MT5 IPC operations.
std::mutex g_python_mutex;
RuntimeState g_runtime_state = RuntimeState::stopped;
uint64_t g_runtime_generation = 0;
thread_local std::string g_last_error;
namespace {
RuntimeLane g_runtime_lane;
// Tracks admitted calls so shutdown can wait for them without extending the
// lifecycle mutex across potentially slow MT5 IPC operations.
std::size_t g_active_runtime_calls = 0;
std::condition_variable g_runtime_calls_cv;
} // namespace

void drain_calls(std::unique_lock<std::mutex> &lock) {
    g_runtime_calls_cv.wait(lock, [] { return g_active_runtime_calls == 0; });
}

/// \brief Replaces the calling thread's bridge diagnostic.
/// \param message Null-terminated message, or nullptr for a generic fallback.
void set_error(const char *message) { g_last_error = message ? message : "unknown error"; }

/// \brief Clears the calling thread's bridge diagnostic.
void clear_error() { g_last_error.clear(); }

RuntimeCallAdmission::RuntimeCallAdmission(RuntimeCallLane lane)
    : lane_(lane), python_lock_(g_python_mutex, std::defer_lock) {
    {
        std::unique_lock<std::mutex> state_lock(g_mutex);
        if (g_runtime_state != RuntimeState::running) {
            set_error(g_runtime_state == RuntimeState::shutting_down
                          ? "bridge is shutting down"
                          : "bridge not initialized");
            return;
        }
        ++g_active_runtime_calls;
        generation_ = g_runtime_generation;
        counted_ = true;
    }
    try {
        lane_permit_ = g_runtime_lane.acquire(lane_);
        python_lock_.lock();
        acquired_ = true;
    } catch (...) {
        std::lock_guard<std::mutex> state_lock(g_mutex);
        --g_active_runtime_calls;
        counted_ = false;
        if (g_active_runtime_calls == 0)
            g_runtime_calls_cv.notify_all();
        throw;
    }
}

RuntimeCallAdmission::~RuntimeCallAdmission() {
    if (python_lock_.owns_lock())
        python_lock_.unlock();
    if (counted_) {
        std::lock_guard<std::mutex> state_lock(g_mutex);
        --g_active_runtime_calls;
        if (g_active_runtime_calls == 0)
            g_runtime_calls_cv.notify_all();
    }
}

void RuntimeCallAdmission::resume() {
    if (!acquired_ || python_lock_.owns_lock())
        return;
    lane_permit_ = g_runtime_lane.acquire(lane_);
    python_lock_.lock();
}

/// \brief Converts the active C++ exception into a non-throwing ABI diagnostic.
/// \note Call only while handling an exception at an exported C ABI boundary.
void set_current_exception_error() noexcept {
    try {
        throw;
    } catch (const std::exception &error) {
        try {
            set_error(error.what());
        } catch (...) {
        }
    } catch (...) {
        try {
            set_error("unhandled C++ exception");
        } catch (...) {
        }
    }
}

/// \brief Converts the active Python exception into the bridge diagnostic string.
void set_python_error() {
    PyObject *type = nullptr;
    PyObject *value = nullptr;
    PyObject *traceback = nullptr;
    PyErr_Fetch(&type, &value, &traceback);
    PyErr_NormalizeException(&type, &value, &traceback);
    PyObject *text = PyObject_Str(value ? value : Py_None);
    if (text) {
        const char *utf8 = PyUnicode_AsUTF8(text);
        set_error(utf8 ? utf8 : "unknown Python error");
        Py_DECREF(text);
    } else {
        set_error("unknown Python error");
    }
    Py_XDECREF(type);
    Py_XDECREF(value);
    Py_XDECREF(traceback);
}

/// \brief Creates a UTC Python datetime from a Unix millisecond timestamp.
/// \param milliseconds Unix timestamp in milliseconds.
/// \return Owning reference wrapper; empty when conversion fails.
PyRef make_datetime(int64_t milliseconds) {
    PyRef module(PyImport_ImportModule("datetime"));
    PyRef type(module ? PyObject_GetAttrString(module.get(), "datetime") : nullptr);
    PyRef timezone(module ? PyObject_GetAttrString(module.get(), "timezone") : nullptr);
    PyRef utc(timezone ? PyObject_GetAttrString(timezone.get(), "utc") : nullptr);
    return PyRef(type && utc ? PyObject_CallMethod(type.get(), "fromtimestamp", "dO",
                                                    static_cast<double>(milliseconds) / 1000.0,
                                                    utc.get())
                            : nullptr);
}

std::uint64_t running_generation() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_runtime_state == RuntimeState::running ? g_runtime_generation : 0;
}

bool with_trade_runtime(std::uint64_t generation, const std::function<bool()> &work,
                        const std::function<bool()> &before_gil) {
    RuntimeCallAdmission call(RuntimeCallLane::trade_critical);
    if (!call || call.generation() != generation || (before_gil && !before_gil()))
        return false;
    GilScope gil(true);
    return work();
}

} // namespace mt5bridge::runtime
