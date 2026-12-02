#include "net_sdk/CommandRequest.h"
#include "net_sdk/ThreadPool.h"
#include "net_sdk/MainThreadDispatcher.h"
#include "net_sdk/Logger.h"

#include <chrono>
#include <random>
#include <sstream>
#include <vector>

namespace net_sdk {

// ============================================================================
//  State：所有可变状态集中在这里，异步任务持 shared_ptr<State> 而非 this。
//  这样即使 CommandRequest 先于排队任务析构，任务也不会访问已释放对象。
// ============================================================================
struct CommandRequest::State {
    std::atomic<bool> alive{true};
    std::atomic<bool> timeoutRunning{true};
    ThreadPool* threadPool = nullptr;
    MainThreadDispatcher* dispatcher = nullptr;

    CallbackPoster poster;
    mutable std::mutex posterMutex;

    using Handler = std::function<CommandResult(const CommandConfig&)>;
    std::map<int, Handler> handlers;
    mutable std::mutex handlersMutex;

    struct Pending {
        CommandConfig config;
        CommandCallback callback;
        std::chrono::steady_clock::time_point startTime;
    };
    std::map<std::string, Pending> pending;
    mutable std::mutex pendingMutex;
    std::atomic<int> counter{0};

    std::mutex cvMutex;
    std::condition_variable cv;
    std::unique_ptr<std::thread> timeoutThread;

    /// 投递结果：pending 中摘除 + 恰好一次回调
    void deliver(const std::string& requestId, const CommandResult& result) {
        CommandCallback callback;
        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            auto it = pending.find(requestId);
            if (it == pending.end()) {
                return;   // 已超时/已取消/已销毁：静默丢弃，保证恰好一次
            }
            callback = it->second.callback;
            pending.erase(it);
        }
        if (!callback) return;

        CallbackPoster p;
        { std::lock_guard<std::mutex> lock(posterMutex); p = poster; }
        MainThreadDispatcher* d = dispatcher;

        std::function<void()> task = [callback, result]() { callback(result); };
        if (p) p(std::move(task));
        else if (d) d->post(task);
        else task();
    }

    void checkTimeout() {
        const auto now = std::chrono::steady_clock::now();
        std::vector<std::pair<std::string, CommandConfig>> expired;
        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            for (auto& kv : pending) {
                const auto& req = kv.second;
                const int tmo = req.config.timeoutMs > 0 ? req.config.timeoutMs : 30000;
                const auto elapsed =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - req.startTime);
                if (elapsed.count() >= tmo) {
                    expired.emplace_back(kv.first, req.config);
                }
            }
        }
        for (auto& e : expired) {
            CommandResult result;
            result.requestId = e.first;
            result.cmdId = e.second.cmdId;
            result.code = -2;
            result.message = "Request timeout";
            NET_LOG_WARN("CommandRequest", "Request timeout: " + e.first);
            deliver(e.first, result);
        }
    }

    void timeoutLoop() {
        std::unique_lock<std::mutex> lk(cvMutex);
        while (timeoutRunning.load()) {
            cv.wait_for(lk, std::chrono::milliseconds(50), [this]() {
                return !timeoutRunning.load();
            });
            if (!timeoutRunning.load()) break;
            lk.unlock();
            checkTimeout();
            lk.lock();
        }
    }

    /// 析构：停止超时线程，并把剩余请求统一以 Canceled 回调，避免调用方永远等不到结果。
    void shutdown() {
        timeoutRunning.store(false);
        cv.notify_all();
        if (timeoutThread && timeoutThread->joinable()) {
            if (timeoutThread->get_id() != std::this_thread::get_id()) {
                timeoutThread->join();
            } else {
                timeoutThread->detach();
            }
        }
        alive.store(false);
        std::map<std::string, Pending> rest;
        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            rest.swap(pending);
        }
        for (auto& kv : rest) {
            CommandResult result;
            result.requestId = kv.first;
            result.cmdId = kv.second.config.cmdId;
            result.code = -3;
            result.message = "CommandRequest destroyed";
            CommandCallback cb = kv.second.callback;
            if (!cb) continue;
            CallbackPoster p;
            { std::lock_guard<std::mutex> lock(posterMutex); p = poster; }
            std::function<void()> task = [cb, result]() { cb(result); };
            if (p) p(std::move(task));
            else if (dispatcher) dispatcher->post(task);
            else task();
        }
    }
};

CommandRequest::CommandRequest() : state_(std::make_shared<State>()) {
    auto st = state_;
    st->timeoutThread = std::make_unique<std::thread>([st]() { st->timeoutLoop(); });
    NET_LOG_DEBUG("CommandRequest", "CommandRequest initialized");
}

CommandRequest::~CommandRequest() {
    if (state_) state_->shutdown();
}

void CommandRequest::setThreadPool(ThreadPool* pool) {
    state_->threadPool = pool;
}

void CommandRequest::setMainThreadDispatcher(MainThreadDispatcher* dispatcher) {
    state_->dispatcher = dispatcher;
}

void CommandRequest::setCallbackPoster(const CallbackPoster& poster) {
    std::lock_guard<std::mutex> lock(state_->posterMutex);
    state_->poster = poster;   // 值拷贝，DLL 侧持有
}

std::string CommandRequest::generateRequestId() {
    int counter = state_->counter.fetch_add(1);
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    std::ostringstream oss;
    oss << "req_" << ms << "_" << counter;
    return oss.str();
}

void CommandRequest::send(const CommandConfig& config, const CommandCallback& callback) {
    auto st = state_;
    if (!st->alive.load()) {
        NET_LOG_WARN("CommandRequest", "send ignored: CommandRequest already destroyed");
        return;
    }
    CommandConfig cfg = config;
    if (cfg.requestId.empty()) {
        cfg.requestId = generateRequestId();
    }
    if (cfg.timeoutMs <= 0) cfg.timeoutMs = 30000;

    NET_LOG_INFO("CommandRequest", "Sending command: cmdId=" + std::to_string(cfg.cmdId) +
                  " cmd=" + cfg.cmd + " requestId=" + cfg.requestId);

    {
        std::lock_guard<std::mutex> lock(st->pendingMutex);
        st->pending[cfg.requestId] = {cfg, callback, std::chrono::steady_clock::now()};
    }
    st->cv.notify_one();

    // 在锁内查找并拷贝 handler，避免与 setRequestHandler/removeRequestHandler 并发访问 map。
    std::function<CommandResult(const CommandConfig&)> handler;
    {
        std::lock_guard<std::mutex> lock(st->handlersMutex);
        auto it = st->handlers.find(cfg.cmdId);
        if (it != st->handlers.end()) handler = it->second;
    }
    if (!handler) {
        CommandResult result;
        result.requestId = cfg.requestId;
        result.cmdId = cfg.cmdId;
        result.code = -1;
        result.message = "No handler for cmdId=" + std::to_string(cfg.cmdId);
        NET_LOG_ERROR("CommandRequest", result.message);
        st->deliver(cfg.requestId, result);
        return;
    }

    // 关键：捕获 shared_ptr<State> 而不是 this（原实现捕获 this，池任务滞留时会 UAF）。
    auto executeTask = [st, cfg, handler]() {
        CommandResult result;
        try {
            result = handler(cfg);
            result.requestId = cfg.requestId;
            result.cmdId = cfg.cmdId;
        } catch (const std::exception& e) {
            result.requestId = cfg.requestId;
            result.cmdId = cfg.cmdId;
            result.code = -1;
            result.message = std::string("Handler exception: ") + e.what();
            NET_LOG_ERROR("CommandRequest", result.message);
        } catch (...) {
            result.requestId = cfg.requestId;
            result.cmdId = cfg.cmdId;
            result.code = -1;
            result.message = "Handler unknown exception";
            NET_LOG_ERROR("CommandRequest", result.message);
        }
        st->deliver(cfg.requestId, result);
    };

    if (st->threadPool) {
        if (!st->threadPool->submitVoid(executeTask)) {
            CommandResult result;
            result.requestId = cfg.requestId;
            result.cmdId = cfg.cmdId;
            result.code = -4;
            result.message = "Thread pool queue is full";
            NET_LOG_ERROR("CommandRequest", result.message);
            st->deliver(cfg.requestId, result);
        }
    } else {
        executeTask();
    }
}

void CommandRequest::send(int cmdId, const std::string& cmd, const CommandCallback& callback, int timeoutMs) {
    CommandConfig config;
    config.cmdId = cmdId;
    config.cmd = cmd;
    config.timeoutMs = timeoutMs;
    config.requestId = generateRequestId();
    send(config, callback);
}

void CommandRequest::send(int cmdId, const std::string& cmd, const std::string& jsonParams, const CommandCallback& callback, int timeoutMs) {
    CommandConfig config;
    config.cmdId = cmdId;
    config.cmd = cmd;
    config.timeoutMs = timeoutMs;
    config.requestId = generateRequestId();
    config.body = jsonParams;
    send(config, callback);
}

void CommandRequest::cancel(const std::string& requestId) {
    auto st = state_;
    bool exists = false;
    {
        std::lock_guard<std::mutex> lock(st->pendingMutex);
        exists = st->pending.find(requestId) != st->pending.end();
    }
    if (!exists) return;
    CommandResult result;
    result.requestId = requestId;
    result.code = -3;
    result.message = "Request canceled";
    NET_LOG_INFO("CommandRequest", "Cancelled request: " + requestId);
    // 与超时/响应同一契约：取消也必须回调一次（原实现静默丢弃，调用方会一直等）。
    st->deliver(requestId, result);
}

void CommandRequest::cancelAll() {
    auto st = state_;
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lock(st->pendingMutex);
        for (auto& kv : st->pending) ids.push_back(kv.first);
    }
    for (const auto& id : ids) {
        CommandResult result;
        result.requestId = id;
        result.code = -3;
        result.message = "Request canceled (cancelAll)";
        st->deliver(id, result);
    }
    if (!ids.empty()) {
        NET_LOG_INFO("CommandRequest", "Cancelled all " + std::to_string(ids.size()) + " pending requests");
    }
}

bool CommandRequest::isPending(const std::string& requestId) const {
    std::lock_guard<std::mutex> lock(state_->pendingMutex);
    return state_->pending.find(requestId) != state_->pending.end();
}

int CommandRequest::getPendingCount() const {
    std::lock_guard<std::mutex> lock(state_->pendingMutex);
    return static_cast<int>(state_->pending.size());
}

void CommandRequest::setRequestHandler(int cmdId, const std::function<CommandResult(const CommandConfig&)>& handler) {
    std::lock_guard<std::mutex> lock(state_->handlersMutex);
    state_->handlers[cmdId] = handler;
    NET_LOG_DEBUG("CommandRequest", "Handler registered for cmdId=" + std::to_string(cmdId));
}

void CommandRequest::removeRequestHandler(int cmdId) {
    std::lock_guard<std::mutex> lock(state_->handlersMutex);
    state_->handlers.erase(cmdId);
    NET_LOG_DEBUG("CommandRequest", "Handler removed for cmdId=" + std::to_string(cmdId));
}

void CommandRequest::onResponse(const std::string& requestId, const CommandResult& result) {
    auto st = state_;
    // 先确认存在，避免对未知 requestId 刷警告
    {
        std::lock_guard<std::mutex> lock(st->pendingMutex);
        if (st->pending.find(requestId) == st->pending.end()) {
            NET_LOG_WARN("CommandRequest", "Response for unknown requestId: " + requestId);
            return;
        }
    }
    NET_LOG_INFO("CommandRequest", "Response received: requestId=" + requestId +
                  " code=" + std::to_string(result.code));
    st->deliver(requestId, result);
}

void CommandRequest::checkTimeout() {
    state_->checkTimeout();
}

void CommandRequest::sendWithJsonResult(int cmdId, const std::string& cmd, const std::string& jsonParams,
                                        const std::function<void(const std::string&)>& onSuccess,
                                        const std::function<void(NetErrorCode, const std::string&)>& onError,
                                        int timeoutMs) {
    CommandConfig config;
    config.cmdId = cmdId;
    config.cmd = cmd;
    config.timeoutMs = timeoutMs;
    config.requestId = generateRequestId();
    config.body = jsonParams;

    send(config, [onSuccess, onError](const CommandResult& result) {
        if (result.ok()) {
            if (onSuccess) onSuccess(result.rawData);
            return;
        }
        if (!onError) return;
        NetErrorCode code = NetErrorCode::CommandFailed;
        if (result.code == -2) code = NetErrorCode::CommandTimeout;
        else if (result.code == -3) code = NetErrorCode::Canceled;
        else if (result.code == -4) code = NetErrorCode::QueueFull;
        onError(code, result.message);
    });
}

} // namespace net_sdk
