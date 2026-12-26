#pragma once

/// \file managed_worker.hpp
/// \brief Serializes one bounded session; host callbacks never enter this worker.

#include "managed_session.hpp"

#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <thread>

namespace mt5bridge::trade {

/// \brief Owns one worker, one accepted command and a bounded snapshot queue.
/// \note No Python or journal call is made with the queue mutex held.
class ManagedWorker final {
public:
    /// \brief Copies all user-owned data before starting any thread.
    explicit ManagedWorker(const Mt5ManagerOptionsV1 &options);
    ~ManagedWorker();
    ManagedWorker(const ManagedWorker &) = delete;
    ManagedWorker &operator=(const ManagedWorker &) = delete;

    /// \brief Used by the runtime to prevent split namespaces inside one DLL.
    const AccountKey &account() const { return account_; }
    /// \brief Starts the owner after publication under the runtime lifecycle lock.
    void start();
    /// \brief Must run outside the runtime lock. Waits for initial recovery.
    bool ready();
    /// \brief Returns the original worker exception, including during startup.
    std::exception_ptr failure();
    /// \brief Local acceptance is not execution or a durable result.
    int submit(const Mt5ManagerIntentV1 &intent, std::uint64_t &id);
    /// \brief Copies the retained snapshot even when the event stream has a gap.
    int snapshot(Mt5ManagerSnapshotV1 &out);
    /// \brief Dequeues one copied event; never invokes user code.
    int poll(Mt5ManagerEventV1 &out);
    /// \brief Closes command admission, joins once, then releases the account lease.
    void stop();

private:
    /// \brief Owns every field until its command finishes on the owner thread.
    struct Command {
        std::uint64_t id;
        Mt5ManagerIntentV1 intent;
        std::string symbol;
        SessionStatus status = SessionStatus::unavailable;
    };

    /// \brief Dispatches one checked user command, never replayed by the timer.
    SessionSnapshot run_command(ManagedSession &session, const Command &command);
    /// \brief Polls observation-only recovery for unresolved operations.
    void run();
    /// \brief Publishes one event or coalesces a loss into GAP plus retained state.
    void publish(const SessionSnapshot &state, bool completed, const Command *command = nullptr);

    AccountKey account_;
    std::filesystem::path directory_;
    std::size_t capacity_;
    std::mutex mutex_;
    std::mutex join_mutex_;
    std::condition_variable changed_;
    bool started_ = false;
    bool stopping_ = false;
    std::exception_ptr failure_;
    bool busy_ = false;
    std::uint64_t next_id_ = 0;
    std::optional<Command> command_;
    Mt5ManagerSnapshotV1 latest_{};
    std::uint64_t last_delivered_ = 0;
    std::deque<Mt5ManagerEventV1> events_;
    std::thread thread_;
};

} // namespace mt5bridge::trade
