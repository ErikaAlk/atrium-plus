#pragma once

#include "storage_usage.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

namespace finder_storage {

inline bool Drive(const std::wstring& path) {
    return path.size() == 3 && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/');
}

// 目录和磁盘使用独立队列，慢速目录不会阻塞盘符信息。只有窗口线程访问显示缓存。
class Queue {
    struct Result { std::wstring path; Usage value; };
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::deque<std::wstring> pending_;
    std::vector<Result> ready_;
    std::stop_source generation_;
    struct Cached {
        std::optional<Usage> value;
        ULONGLONG measured = 0;
        bool queued = false;
    };
    std::unordered_map<std::wstring, Cached> cache_;
    size_t outstanding_ = 0;
    bool drives_;
    std::vector<std::jthread> workers_;

    void Run(std::stop_token quit) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        SetThreadErrorMode(SEM_FAILCRITICALERRORS, nullptr);
        while (!quit.stop_requested()) {
            std::unique_lock lock(mutex_);
            if (!wake_.wait(lock, quit, [&] { return !pending_.empty(); })) return;
            auto token = generation_.get_token();
            auto path = std::move(pending_.front());
            pending_.pop_front();
            lock.unlock();
            Usage result{};
            if (drives_) {
                ULARGE_INTEGER free{};
                result.available = GetDiskFreeSpaceExW(path.c_str(), &free, nullptr, nullptr) != FALSE;
                result.bytes = free.QuadPart;
            } else {
                result = Measure(path, token);
            }
            lock.lock();
            if (!token.stop_requested()) ready_.push_back({std::move(path), result});
        }
    }

public:
    explicit Queue(bool drives) : drives_(drives) {}
    ~Queue() { Stop(); }

    void Clear() {
        std::lock_guard lock(mutex_);
        generation_.request_stop();
        if (outstanding_)
            for (auto& worker : workers_) CancelSynchronousIo(worker.native_handle());
        generation_ = std::stop_source{};
        ready_.clear();
        pending_.clear();
        cache_.clear();
        outstanding_ = 0;
    }

    void Stop() {
        Clear();
        for (auto& worker : workers_) {
            worker.request_stop();
            CancelSynchronousIo(worker.native_handle());
        }
        workers_.clear();
    }

    void Request(const std::wstring& path, bool refresh = false) {
        auto& entry = cache_[path];
        if (entry.queued || (entry.value && !refresh)) return;
        entry.queued = true;
        if (workers_.empty()) {
            const int count = 2;
            for (int i = 0; i < count; ++i)
                workers_.emplace_back([this](std::stop_token quit) { Run(quit); });
        }
        ++outstanding_;
        {
            std::lock_guard lock(mutex_);
            pending_.push_back(path);
        }
        wake_.notify_one();
    }

    const Usage* Find(const std::wstring& path) const {
        auto it = cache_.find(path);
        return it == cache_.end() || !it->second.value ? nullptr : &*it->second.value;
    }

    bool RefreshIfExpired(const std::wstring& path) {
        auto it = cache_.find(path);
        if (it == cache_.end() || it->second.queued || GetTickCount64() - it->second.measured < 60000) return false;
        Request(path, true);
        return true;
    }

    bool Busy() const { return outstanding_ != 0; }
    bool Collect() {
        std::vector<Result> batch;
        {
            std::lock_guard lock(mutex_);
            batch.swap(ready_);
        }
        const auto now = GetTickCount64();
        for (auto& result : batch) cache_[result.path] = Cached{result.value, now, false};
        outstanding_ -= batch.size();
        return !batch.empty();
    }
};

} // namespace finder_storage
