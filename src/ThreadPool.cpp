#include "net_sdk/ThreadPool.h"
#include "net_sdk/Logger.h"
#include "net_sdk/NetStats.h"

namespace net_sdk {

ThreadPool::ThreadPool(int threadCount) : threadCount_(threadCount) {
    for (int i = 0; i < threadCount; ++i) {
        threads_.emplace_back(&ThreadPool::workerLoop, this);
    }
    NET_LOG_DEBUG("ThreadPool", "ThreadPool created with " + std::to_string(threadCount) + " threads");
}

ThreadPool::~ThreadPool() {
    shutdown();
}

void ThreadPool::workerLoop() {
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            condition_.wait(lock, [this] { return stopped_ || !tasks_.empty(); });
            if (stopped_ && tasks_.empty()) return;
            task = std::move(tasks_.front());
            tasks_.pop();
        }
        try {
            task();
        } catch (const std::exception& e) {
            NET_LOG_ERROR("ThreadPool", std::string("Task exception: ") + e.what());
        }
    }
}

bool ThreadPool::submitVoid(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) {
            NET_LOG_WARN("ThreadPool", "submit rejected: pool is stopped");
            return false;
        }
        const int cap = maxQueueSize_.load();
        if (cap > 0 && static_cast<int>(tasks_.size()) >= cap) {
            rejectedTasks_.fetch_add(1);
            NetStats::instance().rejected.fetch_add(1);
            NET_LOG_WARN("ThreadPool", "submit rejected: queue full (" + std::to_string(cap) + ")");
            return false;
        }
        tasks_.emplace(std::move(task));
    }
    condition_.notify_one();
    return true;
}

void ThreadPool::shutdown() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_.exchange(true)) return; // 幂等：重复调用直接返回
    }
    condition_.notify_all();
    for (auto& thread : threads_) {
        if (thread.joinable()) {
            thread.join();
        }
    }
    threads_.clear();
    NET_LOG_DEBUG("ThreadPool", "ThreadPool shutdown");
}

int ThreadPool::getThreadCount() const {
    return threadCount_;
}

int ThreadPool::getPendingTaskCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<int>(tasks_.size());
}

void ThreadPool::setMaxQueueSize(int maxSize) {
    maxQueueSize_.store(maxSize > 0 ? maxSize : 0);
}

uint64_t ThreadPool::getRejectedTaskCount() const {
    return rejectedTasks_.load();
}

} // namespace net_sdk