#include "net_sdk/EventLoopPool.h"
#include "net_sdk/Logger.h"
#include "libhv/hloop.h"
#include <thread>

namespace net_sdk {

struct LoopThreadData {
    hloop_t* loop = nullptr;
    std::thread thread;
};

EventLoopPool::EventLoopPool(int loopCount) : loopCount_(loopCount) {
    NET_LOG_DEBUG("EventLoopPool", "EventLoopPool created with " + std::to_string(loopCount) + " loops");
}

EventLoopPool::~EventLoopPool() {
    stop();
}

void EventLoopPool::start() {
    std::lock_guard<std::mutex> life(lifecycleMutex_);
    {
        std::lock_guard<std::mutex> lk(dataMutex_);
        if (running_.load()) return;
        if (loopCount_ <= 0) return;
    }

    auto* loopThreads = new LoopThreadData[loopCount_];
    std::vector<void*> created;
    created.reserve(loopCount_);
    for (int i = 0; i < loopCount_; ++i) {
        loopThreads[i].loop = hloop_new(HLOOP_FLAG_AUTO_FREE);
        hloop_t* loop = loopThreads[i].loop;
        if (loop) {
            loopThreads[i].thread = std::thread([loop]() { hloop_run(loop); });
        } else {
            NET_LOG_ERROR("EventLoopPool", "hloop_new failed for index " + std::to_string(i));
        }
        created.push_back(loop);
    }

    {
        std::lock_guard<std::mutex> lk(dataMutex_);
        loopsData_ = loopThreads;
        loops_.swap(created);
        running_.store(true);
    }
    NET_LOG_INFO("EventLoopPool", "EventLoopPool started with " + std::to_string(loopCount_) + " loops");
}

void EventLoopPool::stop() {
    std::lock_guard<std::mutex> life(lifecycleMutex_);
    LoopThreadData* loopThreads = nullptr;
    {
        std::lock_guard<std::mutex> lk(dataMutex_);
        if (!running_.load()) return;
        running_.store(false);        // 先置 false：getNextLoop 立刻返回 nullptr
        loopThreads = static_cast<LoopThreadData*>(loopsData_);
        loopsData_ = nullptr;
        loops_.clear();
    }
    if (!loopThreads) return;
    // 注意：join 必须在 dataMutex_ 之外，否则 loop 线程回调里调用 getNextLoop 会死锁。
    for (int i = 0; i < loopCount_; ++i) {
        if (loopThreads[i].loop) {
            hloop_stop(loopThreads[i].loop);
        }
    }
    for (int i = 0; i < loopCount_; ++i) {
        if (loopThreads[i].thread.joinable()) {
            loopThreads[i].thread.join();
        }
    }
    delete[] loopThreads;
    NET_LOG_INFO("EventLoopPool", "EventLoopPool stopped");
}

bool EventLoopPool::isRunning() const {
    std::lock_guard<std::mutex> lk(dataMutex_);
    return running_.load();
}

void* EventLoopPool::getNextLoop() {
    std::lock_guard<std::mutex> lk(dataMutex_);
    if (!running_.load() || loops_.empty()) return nullptr;
    const int index = nextIndex_.fetch_add(1) % static_cast<int>(loops_.size());
    return loops_[index];
}

void* EventLoopPool::getLoop(int index) {
    std::lock_guard<std::mutex> lk(dataMutex_);
    if (index < 0 || index >= static_cast<int>(loops_.size())) return nullptr;
    return loops_[index];
}

int EventLoopPool::getLoopCount() const {
    return loopCount_;
}

} // namespace net_sdk