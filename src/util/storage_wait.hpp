#pragma once

#include <atomic>
#include <chrono>
#include <memory>

namespace replay
{
// A media thread as ThreadWatch (/livez) sees it.
struct WatchedThread
{
    std::atomic<std::chrono::steady_clock::time_point> last{};
    std::atomic<bool> inStorage{false};
    // The calling thread's own, set by ThreadWatch::beat().
    inline static thread_local std::shared_ptr<WatchedThread> current;
};

// The calling thread reads or writes the recording storage while this lives. A storage that hangs is no reason
// to restart the replay: /livez does not count that time.
class StorageWait
{
public:
    StorageWait() : outer_(thread_ == nullptr || thread_->inStorage.exchange(true)) {}
    ~StorageWait()
    {
        if (!outer_)
        {
            thread_->last = std::chrono::steady_clock::now();
            thread_->inStorage = false;
        }
    }
    StorageWait(StorageWait const&) = delete;
    StorageWait& operator=(StorageWait const&) = delete;

private:
    std::shared_ptr<WatchedThread> thread_ = WatchedThread::current;
    bool outer_; // not watched, or inside another StorageWait
};
} // namespace replay
