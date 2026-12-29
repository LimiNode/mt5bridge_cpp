#pragma once

/// \file call_admission.hpp
/// \brief Shared DLL-only lifecycle gate for trade and market calls.

#include "python_ref.hpp"
#include "runtime_lane.hpp"

#include <cstdint>
#include <mutex>
#include <string>

namespace mt5bridge::runtime {

/// \brief State transitions and subscription registry mutations require g_mutex.
enum class RuntimeState { stopped, running, shutting_down };
extern std::mutex g_mutex;
extern std::mutex g_python_mutex;
extern RuntimeState g_runtime_state;
extern std::uint64_t g_runtime_generation;
extern thread_local std::string g_last_error;

/// \brief Wait under the lifecycle lock after closing admission.
void drain_calls(std::unique_lock<std::mutex> &lock);
/// \brief Copy one diagnostic for the calling thread.
void set_error(const char *message);
/// \brief Clear only this thread's diagnostic.
void clear_error();
/// \brief Translate the active exception at the C boundary.
void set_current_exception_error() noexcept;
/// \brief Consume the active Python exception under the GIL.
void set_python_error();
/// \brief Return an owned UTC datetime for an exact millisecond argument under the GIL.
PyRef make_datetime(int64_t milliseconds);

/// \class RuntimeCallAdmission
/// \brief Admits one serialized Python/MT5 operation without holding g_mutex.
///
/// Admission validates the running state and increments the in-flight count
/// while holding the lifecycle mutex, then releases it before waiting for the
/// interpreter mutex. Shutdown closes admission and waits for this count to
/// reach zero before finalization.
class RuntimeCallAdmission {
public:
    /// \brief Reserve one in-flight slot before waiting for a Python lane.
    explicit RuntimeCallAdmission(RuntimeCallLane lane = RuntimeCallLane::market_data);

    RuntimeCallAdmission(const RuntimeCallAdmission &) = delete;
    RuntimeCallAdmission &operator=(const RuntimeCallAdmission &) = delete;

    /// \brief Release interpreter ownership before waking shutdown.
    ~RuntimeCallAdmission();

    /// \brief Tests whether the operation was admitted while the runtime ran.
    /// \return True when the in-flight admission and interpreter mutex are held.
    explicit operator bool() const noexcept { return acquired_; }

    /// \brief Returns the lifecycle generation captured under the state mutex.
    std::uint64_t generation() const { return generation_; }

    /// \brief Temporarily releases the lane and interpreter mutexes.
    ///
    /// The in-flight lifecycle count remains held, so shutdown still waits for
    /// this operation. Callers must release the GIL before suspending.
    void suspend() {
        if (!acquired_ || !python_lock_.owns_lock())
            return;
        python_lock_.unlock();
        lane_permit_ = RuntimeLane::Permit{};
    }

    /// \brief Reacquires the lane and interpreter mutexes after suspension.
    void resume();

private:
    RuntimeCallLane lane_;
    RuntimeLane::Permit lane_permit_;
    std::unique_lock<std::mutex> python_lock_;
    bool counted_ = false;
    bool acquired_ = false;
    std::uint64_t generation_ = 0;
};

/// \class GilScope
/// \brief Acquires and releases the CPython global interpreter lock for one scope.
class GilScope {
public:
    /// \brief Optionally acquires the GIL for the calling thread.
    /// \param acquire True to acquire the GIL.
    explicit GilScope(bool acquire) : acquired_(acquire) {
        if (acquired_)
            state_ = PyGILState_Ensure();
    }
    /// \brief Releases the GIL when it is still owned by this scope.
    ~GilScope() {
        if (acquired_)
            PyGILState_Release(state_);
    }
    /// \brief Releases the GIL early and makes later releases harmless.
    void release() {
        if (acquired_) {
            PyGILState_Release(state_);
            acquired_ = false;
        }
    }

    /// \brief Reacquires the GIL after an early release.
    void acquire() {
        if (!acquired_) {
            state_ = PyGILState_Ensure();
            acquired_ = true;
        }
    }

private:
    bool acquired_;
    PyGILState_STATE state_{};
};
} // namespace mt5bridge::runtime
