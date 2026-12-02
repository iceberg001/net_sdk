#include "net_sdk/TcpClient.h"
#include "net_sdk/Logger.h"
#include "net_sdk/NetStats.h"
#include "libhv/hloop.h"
#include <cstring>
#include <thread>
#include <map>
#include <vector>
#include <deque>
#include <random>
#include <chrono>

namespace net_sdk {

// ============================================================================
// TcpClient::State —— 所有状态与 libhv 回调逻辑集中于此，由 shared_ptr 保活。
// 生命周期：TcpClient 持有 state_；每个投递到 libhv 的 token 是 LifeToken 的
// 堆副本，回调据此判断宿主是否仍存活。
//
// 请求级通道约定：pendings / latestByKey 只在 loop 线程读写；业务线程通过
// postToLoop 投递 register/cancel/clear 任务。pendingCount/maxPending 为原子量，
// 供业务线程做背压判断。
// ============================================================================
struct TcpClient::State {
    TcpClientConfig config;
    std::atomic<bool> connected{false};
    std::atomic<int> connId{-1};
    TcpMessageCallback messageCallback;
    TcpConnectionCallback connectionCallback;
    TcpErrorCallback errorCallback;
    EventLoopPool* eventLoopPool = nullptr;

    std::atomic<bool> heartbeatEnabled{false};
    std::string heartbeatData;
    std::atomic<int> heartbeatIntervalMs{0};
    std::atomic<int> heartbeatTimeoutMs{0};
    std::atomic<int> maxFrameBytes{8 * 1024 * 1024};
    // -1 = 未显式设置（沿用 config）；>=0 = 运行时覆盖值（0 表示不限）。
    std::atomic<int> maxFrameBytesOverride{-1};
    std::atomic<int> maxQueuedSends{256};
    std::atomic<long long> lastRecvMs{0};
    std::atomic<bool> autoReconnect{false};
    std::atomic<int> reconnectIntervalMs{3000};
    std::atomic<int> reconnectMaxIntervalMs{30000};
    std::atomic<bool> reconnecting{false};
    std::atomic<bool> connecting{false};
    std::deque<std::string> queuedRawSends;   // 仅 loop 线程访问：连接建立前的原始发送队列

    void* conn = nullptr;        // hio_t* —— 仅可在 loop 线程访问
    void* loop = nullptr;        // hloop_t*（共享池或自建）
    void* heartbeatTimer = nullptr;
    void* reconnectTimer = nullptr;
    void* connectWatchdog = nullptr;
    TcpClientConfig loopCfg;     // loop 线程使用的配置快照（避免与 setter 竞争）

    bool ownsLoop = false;       // 是否自建 loop（无池时）
    std::unique_ptr<std::thread> ownThread;

    std::mutex cbMutex;          // 保护回调 setter/getter、config、frameDecoder 的并发访问
    std::mutex opMutex;          // 保护 connect/disconnect 的状态切换
    TcpFrameDecoder frameDecoder; // 帧解码器（受 cbMutex 保护）
    std::string recvBuffer;      // 未成帧的累积数据（仅 loop 线程访问）

    // ---- 请求级通道数据结构（仅 loop 线程访问）----
    struct TimerCtx {
        State* s;
        uint64_t id;
    };
    struct Pending {
        uint64_t id = 0;
        std::string key;
        TcpResponseCallback cb;
        TcpResponseMatcher matcher;
        void* timer = nullptr;      // htimer_t*
        TimerCtx* tctx = nullptr;   // 定时器 userdata，由 finishPendingOnLoop 释放
        std::atomic<bool> done{false};
        std::string frame;          // 待写出的请求帧（连接建立后按序刷出）
        bool written = false;       // 是否已写入连接
    };
    std::map<uint64_t, std::shared_ptr<Pending>> pendings;  // 有序 => FIFO
    std::map<std::string, uint64_t> latestByKey;
    std::atomic<uint64_t> nextRequestId{1};
    std::atomic<int> pendingCount{0};
    std::atomic<int> maxPending{256};
    std::atomic<int> reconnectAttempts{0};

    static const char* errorName(NetErrorCode code) {
        switch (code) {
            case NetErrorCode::Ok:                return "ok";
            case NetErrorCode::Timeout:           return "request timeout";
            case NetErrorCode::Superseded:        return "superseded by newer request";
            case NetErrorCode::Canceled:          return "request canceled";
            case NetErrorCode::ConnectionClosed:  return "connection closed before response";
            case NetErrorCode::SendFailed:        return "send failed";
            case NetErrorCode::ConnectFailed:     return "connect failed";
            default:                              return "unknown error";
        }
    }

    // 仅 loop 线程：结束一个请求，保证「恰好一次回调」。
    // notify=false 用于对象析构 / 宿主已失效时静默回收，不触发业务回调。
    void finishPendingOnLoop(const std::shared_ptr<Pending>& p, NetErrorCode code,
                             const std::string& body, bool notify = true) {
        // 关键：调用方可能直接传 pendings 里元素的引用（cancelRequest / 覆盖旧请求）。
        // 若先 erase 节点，p 会变成悬空引用，后续读 p->cb 即 UAF（回调会静默丢失）。
        // 因此先持有一份局部拷贝，整个函数体只使用 hold。
        std::shared_ptr<Pending> hold = p;
        if (!hold) return;
        if (hold->done.exchange(true)) return;
        if (hold->timer) {
            htimer_del(static_cast<htimer_t*>(hold->timer));
            hold->timer = nullptr;
        }
        if (hold->tctx) {
            // 定时器尚未触发，libhv 删除后不会再回调，userdata 由我们释放。
            delete hold->tctx;
            hold->tctx = nullptr;
        }
        pendings.erase(hold->id);
        if (!hold->key.empty()) {
            auto it = latestByKey.find(hold->key);
            if (it != latestByKey.end() && it->second == hold->id) latestByKey.erase(it);
        }
        pendingCount.fetch_sub(1);
        if (notify && hold->cb) {
            NetResult r;
            r.code = code;
            r.message = errorName(code);
            r.body = body;
            try { hold->cb(r); }
            catch (...) { NET_LOG_ERROR("TcpClient", "response callback threw an exception"); }
        }
    }

    // 仅 loop 线程：批量结束所有在途请求。
    void clearAllPendingOnLoop(bool notify, NetErrorCode code) {
        std::vector<std::shared_ptr<Pending>> list;
        list.reserve(pendings.size());
        for (auto& kv : pendings) list.push_back(kv.second);
        for (auto& p : list) finishPendingOnLoop(p, code, "", notify);
        pendings.clear();
        latestByKey.clear();
    }

    // 仅 loop 线程：为请求挂一次性 watchdog。
    void armTimerOnLoop(const std::shared_ptr<Pending>& p, int timeoutMs) {
        hloop_t* lp = static_cast<hloop_t*>(loop);
        if (!lp) return;
        auto* ctx = new TimerCtx{this, p->id};
        htimer_t* t = htimer_add(lp, [](htimer_t* timer) {
            auto* c = static_cast<TimerCtx*>(hevent_userdata(timer));
            if (!c) return;
            State* s = c->s;
            uint64_t id = c->id;
            hevent_set_userdata(timer, nullptr);
            if (!s) { delete c; return; }
            auto life = s->lifeW.lock();
            if (!life || !life->alive.load()) { delete c; return; }
            auto it = s->pendings.find(id);
            if (it == s->pendings.end()) { delete c; return; }
            auto p = it->second;
            p->timer = nullptr;   // 一次性定时器已自然到期，libhv 自行回收
            p->tctx = nullptr;    // ctx 由本回调释放
            s->finishPendingOnLoop(p, NetErrorCode::Timeout, "");
            delete c;
        }, timeoutMs, 1);
        if (!t) { delete ctx; return; }
        hevent_set_userdata(t, ctx);
        p->timer = t;
        p->tctx = ctx;
    }

    // 仅 loop 线程：把收到的一帧配给在途请求。
    // 规则：先按请求发起顺序调用各 matcher（首个返回 true 者命中）；
    //       若无 matcher 命中，再按 FIFO 配给最早的「无 matcher」请求。
    // 返回 true 表示该帧已被请求通道消费，不应再进通用 messageCallback。
    bool dispatchResponseOnLoop(const std::string& data) {
        std::shared_ptr<Pending> hit;
        for (auto& kv : pendings) {
            auto& p = kv.second;
            if (p->done.load() || !p->matcher) continue;
            bool matched = false;
            try { matched = p->matcher(data); }
            catch (...) { matched = false; }
            if (matched) { hit = p; break; }
        }
        if (!hit) {
            for (auto& kv : pendings) {
                auto& p = kv.second;
                if (!p->done.load() && !p->matcher) { hit = p; break; }
            }
        }
        if (hit) {
            finishPendingOnLoop(hit, NetErrorCode::Ok, data);
            return true;
        }
        return false;
    }

    // 仅 loop 线程：把一帧写到连接上；失败时结束该请求。
    bool writePendingOnLoop(const std::shared_ptr<Pending>& p) {
        if (!conn || !connected.load()) return false;
        if (p->written) return true;
        int ret = hio_write(static_cast<hio_t*>(conn), p->frame.data(), (int)p->frame.size());
        if (ret < 0) {
            NET_LOG_ERROR("TcpClient", "sendRequest write failed: " + std::to_string(ret));
            finishPendingOnLoop(p, NetErrorCode::SendFailed, "");
            return false;
        }
        p->written = true;
        NetStats::instance().tcpBytesSent.fetch_add(p->frame.size());
        p->frame.clear();   // 释放内存；回包配对不再需要请求体
        NetStats::instance().tcpFrames.fetch_add(1);
        return true;
    }

    // 仅 loop 线程：连接建立后按发起顺序刷出排队中的请求帧与原始帧。
    void flushQueuedOnLoop() {
        auto it = queuedRawSends.begin();
        while (it != queuedRawSends.end()) {
            int ret = hio_write(static_cast<hio_t*>(conn), it->data(), (int)it->size());
            if (ret < 0) {
                NET_LOG_ERROR("TcpClient", "queued send failed: " + std::to_string(ret));
            } else {
                NetStats::instance().tcpBytesSent.fetch_add(it->size());
                NetStats::instance().tcpFrames.fetch_add(1);
            }
            it = queuedRawSends.erase(it);
        }
        // map 有序 => 按请求 ID（即发起顺序）写出，保证 FIFO 语义。
        std::vector<std::shared_ptr<Pending>> list;
        list.reserve(pendings.size());
        for (auto& kv : pendings) list.push_back(kv.second);
        for (auto& p : list) writePendingOnLoop(p);
    }

    // 仅 loop 线程：登记请求（含同 key 覆盖）；已连接则立即写帧，连接中则排队。
    void registerPendingOnLoop(const std::shared_ptr<Pending>& p,
                               const std::string& frame, int timeoutMs) {
        auto life = lifeW.lock();
        if (!life || !life->alive.load()) {
            finishPendingOnLoop(p, NetErrorCode::ConnectionClosed, "", false);
            return;
        }
        if (!p->key.empty()) {
            auto it = latestByKey.find(p->key);
            if (it != latestByKey.end()) {
                auto old = pendings.find(it->second);
                if (old != pendings.end()) {
                    finishPendingOnLoop(old->second, NetErrorCode::Superseded, "");
                }
            }
            latestByKey.erase(p->key);
        }
        p->frame = frame;
        pendings[p->id] = p;
        if (!p->key.empty()) latestByKey[p->key] = p->id;
        if (timeoutMs > 0) armTimerOnLoop(p, timeoutMs);
        if (conn && connected.load()) {
            writePendingOnLoop(p);
        } else if (!connecting.load() && !autoReconnect.load()) {
            // 既未连接、也不会再连：立即失败，避免请求干等到 watchdog 超时。
            finishPendingOnLoop(p, NetErrorCode::ConnectionClosed, "");
        }
        // 其余情况（正在连接 / 等待重连）保留在 pendings 中，onConnected 时刷出。
    }

    // ---- 回调分发（在 loop 线程执行）----
    // 先按帧解码器拆帧，再对「每一个完整帧」分别做响应配对与消息派发。
    // 不拆分的话，多请求并发时多个回包会被合并进一次 read，matcher 全部失配。
    void onMessage(const std::string& data) {
        NET_LOG_TRACE("TcpClient", "Received " + std::to_string(data.size()) + " bytes");
        lastRecvMs.store(nowMs());   // 任何字节到达都算链路存活
        TcpFrameDecoder dec;
        { std::lock_guard<std::mutex> lk(cbMutex); dec = frameDecoder; }
        std::vector<std::string> frames;
        if (dec) {
            recvBuffer.append(data);
            const int overrideLimit = maxFrameBytesOverride.load();
            const int limit = overrideLimit >= 0 ? overrideLimit : maxFrameBytes.load();
            if (limit > 0 && static_cast<int>(recvBuffer.size()) > limit) {
                NET_LOG_ERROR("TcpClient", "Frame/recv buffer exceeds limit (" +
                              std::to_string(limit) + "), closing connection");
                recvBuffer.clear();
                TcpErrorCallback ecb;
                { std::lock_guard<std::mutex> lk(cbMutex); ecb = errorCallback; }
                if (ecb) ecb(connId.load(), NetErrorCode::FrameTooLarge, "frame exceeds maxFrameBytes");
                if (conn) hio_close(static_cast<hio_t*>(conn));
                return;
            }
            std::string frame;
            try {
                while (dec(recvBuffer, frame)) {
                    frames.push_back(frame);
                    frame.clear();
                }
            } catch (...) {
                NET_LOG_ERROR("TcpClient", "frame decoder threw an exception");
                recvBuffer.clear();
            }
        } else {
            frames.push_back(data);
        }
        NetStats::instance().tcpFramesReceived.fetch_add(frames.size());
        for (const auto& f : frames) {
            // 已被请求通道消费的帧不再进通用回调，避免「按请求收一次、按消息再收一次」。
            if (dispatchResponseOnLoop(f)) continue;
            TcpMessageCallback cb;
            { std::lock_guard<std::mutex> lk(cbMutex); cb = messageCallback; }
            if (cb) {
                try { cb(f); }
                catch (...) { NET_LOG_ERROR("TcpClient", "message callback threw an exception"); }
            }
        }
    }

    static long long nowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void onConnected() {
        connId.store(1);
        connected.store(true);
        connecting.store(false);
        reconnectAttempts.store(0);
        lastRecvMs.store(nowMs());
        NetStats::instance().tcpAccepted.fetch_add(1);
        if (connectWatchdog) {
            htimer_del(static_cast<htimer_t*>(connectWatchdog));
            connectWatchdog = nullptr;
        }
        NET_LOG_INFO("TcpClient", "Connected to " + loopCfg.host + ":" + std::to_string(loopCfg.port));
        // 先按发起顺序刷出连接建立前排队的帧，再通知业务「已连接」
        flushQueuedOnLoop();
        TcpConnectionCallback cb;
        { std::lock_guard<std::mutex> lk(cbMutex); cb = connectionCallback; }
        if (cb) cb(connId.load());
        if (heartbeatEnabled.load()) startHeartbeatOnLoop();
    }

    void onDisconnected() {
        connected.store(false);
        connecting.store(false);
        NetStats::instance().tcpDisconnected.fetch_add(1);
        recvBuffer.clear();  // 断连后残留的半帧不能带到下一次连接
        // 连接已断：不再让在途请求干等到 watchdog，立即统一回调。
        clearAllPendingOnLoop(true, NetErrorCode::ConnectionClosed);
        NET_LOG_INFO("TcpClient", "Disconnected from " + loopCfg.host);
        TcpConnectionCallback cb;
        TcpErrorCallback ecb;
        {
            std::lock_guard<std::mutex> lk(cbMutex);
            cb = connectionCallback;
            ecb = errorCallback;
        }
        if (cb) cb(-1);
        if (ecb) ecb(connId.load(), NetErrorCode::ConnectionClosed, "connection closed");
        // 断连（含首次连接失败）统一走重连调度
        scheduleReconnectOnLoop();
    }

    /// 连接失败（首次连接或重连失败）：上报错误并按退避策略安排下一次。
    void onConnectFailed(const std::string& msg) {
        connecting.store(false);
        if (connectWatchdog) {
            htimer_del(static_cast<htimer_t*>(connectWatchdog));
            connectWatchdog = nullptr;
        }
        onError(NetErrorCode::ConnectFailed, msg);
        scheduleReconnectOnLoop();
    }

    void onError(NetErrorCode code, const std::string& msg) {
        NET_LOG_ERROR("TcpClient", "Error: " + msg);
        TcpErrorCallback cb;
        { std::lock_guard<std::mutex> lk(cbMutex); cb = errorCallback; }
        if (cb) cb(connId.load(), code, msg);
    }

    // ---- 以下以 OnLoop 结尾的方法仅可在 loop 线程调用 ----
    void startHeartbeatOnLoop() {
        if (!heartbeatEnabled.load() || !conn || heartbeatTimer) return;
        hloop_t* lp = static_cast<hloop_t*>(loop);
        if (!lp) return;
        const int intervalMs = heartbeatIntervalMs.load();
        htimer_t* timer = htimer_add(lp, [](htimer_t* t) {
            auto* s = static_cast<State*>(hevent_userdata(t));
            if (!s) return;
            auto life = s->lifeW.lock();
            if (!life || !life->alive.load()) return;
            // 心跳判活：任何入站数据都会刷新 lastRecvMs，长时间无数据视为链路已死。
            int timeout = s->heartbeatTimeoutMs.load();
            if (timeout <= 0) timeout = s->heartbeatIntervalMs.load() * 3;
            if (timeout > 0) {
                const long long idle = nowMs() - s->lastRecvMs.load();
                if (idle > timeout) {
                    NET_LOG_WARN("TcpClient", "Heartbeat timeout: no data for " +
                                 std::to_string(idle) + "ms");
                    TcpErrorCallback ecb;
                    { std::lock_guard<std::mutex> lk(s->cbMutex); ecb = s->errorCallback; }
                    if (ecb) ecb(s->connId.load(), NetErrorCode::Timeout, "heartbeat timeout");
                    if (s->conn) hio_close(static_cast<hio_t*>(s->conn));
                    return;
                }
            }
            std::string payload;
            { std::lock_guard<std::mutex> lk(s->cbMutex); payload = s->heartbeatData; }
            if (s->conn && s->connected.load()) {
                hio_write(static_cast<hio_t*>(s->conn), payload.data(), (int)payload.size());
            }
        }, intervalMs, INFINITE);
        hevent_set_userdata(timer, selfPtr);
        heartbeatTimer = timer;
        NET_LOG_DEBUG("TcpClient", "Heartbeat started, interval=" + std::to_string(intervalMs) + "ms");
    }

    void stopHeartbeatOnLoop() {
        if (heartbeatTimer) {
            htimer_del(static_cast<htimer_t*>(heartbeatTimer));
            heartbeatTimer = nullptr;
        }
        if (reconnectTimer) {
            htimer_del(static_cast<htimer_t*>(reconnectTimer));
            reconnectTimer = nullptr;
        }
        if (connectWatchdog) {
            htimer_del(static_cast<htimer_t*>(connectWatchdog));
            connectWatchdog = nullptr;
        }
    }

    /// 连接超时看门狗：即使底层在“立即失败”时没有回调，也不会永远卡在 connecting。
    void armConnectWatchdogOnLoop(int timeoutMs) {
        if (connectWatchdog) {
            htimer_del(static_cast<htimer_t*>(connectWatchdog));
            connectWatchdog = nullptr;
        }
        hloop_t* lp = static_cast<hloop_t*>(loop);
        if (!lp || timeoutMs <= 0) return;
        htimer_t* timer = htimer_add(lp, [](htimer_t* t) {
            auto* holder = static_cast<State**>(hevent_userdata(t));
            if (!holder || !*holder) return;
            State* s = *holder;
            auto life = s->lifeW.lock();
            if (!life || !life->alive.load()) return;
            if (!s->connecting.load()) return;
            NET_LOG_ERROR("TcpClient", "Connect timeout after " +
                          std::to_string(s->loopCfg.connectTimeoutMs) + "ms");
            void* c = s->conn;
            s->conn = nullptr;
            if (c) {
                // 清 context：这次关闭属于内部超时处理，不应再触发 onDisconnected 二次重连调度
                hio_set_context(static_cast<hio_t*>(c), nullptr);
                hio_close(static_cast<hio_t*>(c));
            }
            s->onConnectFailed("connect timeout");
        }, timeoutMs + 500, 1);
        hevent_set_userdata(timer, &stateHolder);
        connectWatchdog = timer;
    }

    /// 指数退避 + 抖动；首次连接失败与运行期断连共用。
    void scheduleReconnectOnLoop() {
        if (!autoReconnect.load() || reconnecting.load()) return;
        int maxRetry = 0;
        { std::lock_guard<std::mutex> lk(cbMutex); maxRetry = config.maxRetryCount; }
        if (maxRetry > 0 && reconnectAttempts.load() >= maxRetry) {
            NET_LOG_WARN("TcpClient", "auto reconnect stopped after "
                + std::to_string(maxRetry) + " attempts");
            TcpErrorCallback e2;
            { std::lock_guard<std::mutex> lk(cbMutex); e2 = errorCallback; }
            if (e2) e2(connId.load(), NetErrorCode::ConnectFailed, "max reconnect attempts reached");
            return;
        }
        reconnectAttempts.fetch_add(1);
        const int attempt = reconnectAttempts.load();
        int base = reconnectIntervalMs.load();
        if (base <= 0) base = 1000;
        int cap = reconnectMaxIntervalMs.load();
        if (cap < base) cap = base;
        int delayMs = base;
        for (int i = 1; i < attempt && delayMs < cap; ++i) {
            delayMs = (delayMs > cap / 2) ? cap : delayMs * 2;
        }
        // ±10% 抖动，避免大量客户端同一时刻重连（重连风暴）
        static thread_local std::mt19937 rng{std::random_device{}()};
        const int jitter = delayMs / 10;
        if (jitter > 0) {
            std::uniform_int_distribution<int> dist(-jitter, jitter);
            delayMs += dist(rng);
        }
        if (delayMs < 100) delayMs = 100;

        reconnecting.store(true);
        hloop_t* lp = static_cast<hloop_t*>(loop);
        if (!lp) { reconnecting.store(false); return; }
        NET_LOG_INFO("TcpClient", "Reconnect #" + std::to_string(attempt) +
                     " in " + std::to_string(delayMs) + "ms");
        htimer_t* timer = htimer_add(lp, [](htimer_t* t) {
            auto* holder = static_cast<State**>(hevent_userdata(t));
            if (!holder || !*holder) return;
            State* s = *holder;
            auto life = s->lifeW.lock();
            if (!life || !life->alive.load()) return;
            s->reconnecting.store(false);
            s->connectOnLoop(s->loopCfg);
        }, delayMs, 1);
        hevent_set_userdata(timer, &reconnectHolder);
        reconnectTimer = timer;
    }

    // 真正建立连接（loop 线程）
    void connectOnLoop(const TcpClientConfig& cfg) {
        hloop_t* lp = static_cast<hloop_t*>(loop);
        if (!lp) return;
        loopCfg = cfg;
        maxFrameBytes.store(cfg.maxFrameBytes > 0 ? cfg.maxFrameBytes : 0);
        maxQueuedSends.store(cfg.maxQueuedSends > 0 ? cfg.maxQueuedSends : 0);
        heartbeatTimeoutMs.store(cfg.heartbeatTimeoutMs > 0 ? cfg.heartbeatTimeoutMs : 0);
        // 主动 connect：取消排队的重连，避免出现两条连接
        reconnecting.store(false);
        if (reconnectTimer) {
            htimer_del(static_cast<htimer_t*>(reconnectTimer));
            reconnectTimer = nullptr;
        }
        if (conn) {
            // 主动重建连接：先摘掉 context，避免这次内部关闭被当成“对端断开”而触发重连。
            hio_set_context(static_cast<hio_t*>(conn), nullptr);
            hio_close(static_cast<hio_t*>(conn));
            conn = nullptr;
        }
        connecting.store(true);
        connected.store(false);
        recvBuffer.clear();
        hio_t* io = hloop_create_tcp_client(lp, cfg.host.c_str(), cfg.port,
            [](hio_t* c) {
                auto* holder = static_cast<State**>(hio_context(c));
                if (!holder || !*holder) return;
                State* s = *holder;
                auto life = s->lifeW.lock();
                if (!life || !life->alive.load()) return;
                if (hio_error(c) == 0) s->onConnected();
                else s->onConnectFailed("Connect failed");
            });
        if (!io) {
            NET_LOG_ERROR("TcpClient", "Failed to create TCP client: " + cfg.host + ":" + std::to_string(cfg.port));
            connecting.store(false);
            onError(NetErrorCode::ConnectFailed, "create client failed");
            scheduleReconnectOnLoop();
            return;
        }
        conn = io;
        // context 保存 State*(弱引用宿主)，配合 lifeW 强校验
        hio_set_context(io, &stateHolder);
        hio_setcb_read(io, [](hio_t* c, void* buf, int readbytes) {
            auto* holder = static_cast<State**>(hio_context(c));
            if (!holder || !*holder) return;
            State* s = *holder;
            auto life = s->lifeW.lock();
            if (!life || !life->alive.load()) return;
            s->onMessage(std::string((char*)buf, readbytes));
        });
        hio_setcb_close(io, [](hio_t* c) {
            auto* holder = static_cast<State**>(hio_context(c));
            if (!holder || !*holder) return;
            State* s = *holder;
            auto life = s->lifeW.lock();
            if (!life || !life->alive.load()) return;
            s->conn = nullptr;
            s->onDisconnected();
        });
        hio_set_connect_timeout(io, cfg.connectTimeoutMs);
        hio_set_read_timeout(io, cfg.readTimeoutMs);
        if (cfg.writeTimeoutMs > 0) hio_set_write_timeout(io, cfg.writeTimeoutMs);
        armConnectWatchdogOnLoop(cfg.connectTimeoutMs);
        hio_read(io);
        NET_LOG_INFO("TcpClient", "Connecting to " + cfg.host + ":" + std::to_string(cfg.port));
    }

    // 由外部注入：弱令牌 + 供回调回填的 State 指针槽
    std::weak_ptr<LifeToken> lifeW;
    std::shared_ptr<LifeToken> lifeStrong; // 防止 State 使用期间令牌被释放
    State* selfPtr = nullptr;              // 指向自身（State 由 shared_ptr 持有，稳定地址）
    State* stateHolder = nullptr;          // = selfPtr，供 hio context 存地址
    State* reconnectHolder = nullptr;      // = selfPtr，供重连定时器存地址
    void* userdataHolder = nullptr;        // 保留字段
};

// 静态 post_event 辅助：把 lambda 投递到 loop 线程执行。
// 用 shared_ptr 捕获 State 与任务，保证跨线程期间对象存活。
namespace {
struct PostCtx {
    std::function<void()> fn;
};
void postToLoop(void* loop, std::function<void()> fn) {
    if (!loop) return;
    auto* ctx = new PostCtx{std::move(fn)};
    hevent_t ev;
    std::memset(&ev, 0, sizeof(ev));
    ev.cb = [](hevent_t* e) {
        auto* c = static_cast<PostCtx*>(hevent_userdata(e));
        if (c) { c->fn(); delete c; }
    };
    hevent_set_userdata(&ev, ctx);
    hloop_post_event(static_cast<hloop_t*>(loop), &ev);
}
} // namespace

TcpClient::TcpClient()
    : state_(std::make_shared<State>()), life_(std::make_shared<LifeToken>()) {
    state_->selfPtr = state_.get();
    state_->stateHolder = state_.get();
    state_->reconnectHolder = state_.get();
    state_->userdataHolder = state_.get();
    state_->lifeW = life_;
    state_->lifeStrong = life_;
    NET_LOG_DEBUG("TcpClient", "TcpClient created");
}

TcpClient::~TcpClient() {
    // 标记销毁：所有在途 libhv 回调据此安全跳过。
    life_->alive.store(false);
    auto st = state_;
    void* loop = st->loop;
    // 在 loop 线程清理定时器、在途请求与连接，避免跨线程 htimer_del/hio_close。
    postToLoop(loop, [st]() {
        st->stopHeartbeatOnLoop();
        st->clearAllPendingOnLoop(false, NetErrorCode::ConnectionClosed);
        if (st->conn) {
            hio_set_context(static_cast<hio_t*>(st->conn), nullptr);
            hio_close(static_cast<hio_t*>(st->conn));
            st->conn = nullptr;
        }
        st->connected.store(false);
    });
    // 自建 loop：停止并回收线程（post 的事件会在 stop 前被处理）。
    if (st->ownsLoop && st->ownThread) {
        hloop_stop(static_cast<hloop_t*>(st->loop));
        if (st->ownThread->joinable()) st->ownThread->join();
        st->ownThread.reset();
    }
    NET_LOG_DEBUG("TcpClient", "TcpClient destroyed");
}

bool TcpClient::connect(const TcpClientConfig& config) {
    auto st = state_;
    if (!life_->alive.load()) return false;
    std::lock_guard<std::mutex> lk(st->opMutex);
    {
        std::lock_guard<std::mutex> cb(st->cbMutex);
        st->config = config;
    }
    st->maxPending.store(config.maxPendingRequests > 0 ? config.maxPendingRequests : 256);
    st->autoReconnect.store(config.autoReconnect);
    st->reconnectIntervalMs.store(config.reconnectIntervalMs > 0 ? config.reconnectIntervalMs : 3000);
    st->reconnectMaxIntervalMs.store(config.reconnectMaxIntervalMs > 0 ? config.reconnectMaxIntervalMs : 30000);
    st->maxFrameBytes.store(config.maxFrameBytes > 0 ? config.maxFrameBytes : 0);
    st->maxQueuedSends.store(config.maxQueuedSends > 0 ? config.maxQueuedSends : 0);
    st->heartbeatTimeoutMs.store(config.heartbeatTimeoutMs > 0 ? config.heartbeatTimeoutMs : 0);
    if (config.heartbeatIntervalMs > 0) {
        st->heartbeatIntervalMs.store(config.heartbeatIntervalMs);
        st->heartbeatEnabled.store(true);
    }
    // 尚未绑定 loop：此处确定 loop（共享池或自建并启动线程）。
    if (!st->loop) {
        if (st->eventLoopPool) {
            st->loop = st->eventLoopPool->getNextLoop();
        } else {
            hloop_t* lp = hloop_new(HLOOP_FLAG_AUTO_FREE);
            st->loop = lp;
            st->ownsLoop = true;
            st->ownThread = std::make_unique<std::thread>([lp]() { hloop_run(lp); });
        }
        if (!st->loop) {
            NET_LOG_ERROR("TcpClient", "Failed to get event loop");
            return false;
        }
    }
    postToLoop(st->loop, [st, config]() { st->connectOnLoop(config); });
    return true;
}

void TcpClient::disconnect() {
    auto st = state_;
    if (!life_->alive.load()) return;
    std::lock_guard<std::mutex> lk(st->opMutex);
    postToLoop(st->loop, [st]() {
        st->connecting.store(false);
        st->reconnecting.store(false);
        st->reconnectAttempts.store(0);   // 显式断开：清空重连计数，下次 connect 从头开始
        st->stopHeartbeatOnLoop();
        st->queuedRawSends.clear();
        st->clearAllPendingOnLoop(true, NetErrorCode::ConnectionClosed);
        st->recvBuffer.clear();
        if (st->conn) {
            // 清 context：用户主动断开不应再走 onDisconnected / 自动重连
            hio_set_context(static_cast<hio_t*>(st->conn), nullptr);
            hio_close(static_cast<hio_t*>(st->conn));
            st->conn = nullptr;
        }
        st->connected.store(false);
    });
    NET_LOG_INFO("TcpClient", "Disconnect requested");
}

bool TcpClient::isConnected() const {
    return state_->connected.load();
}

int TcpClient::getConnectionId() const {
    return state_->connId.load();
}

bool TcpClient::send(const std::string& data) {
    return send(data.data(), data.size());
}

bool TcpClient::send(const char* data, size_t len) {
    auto st = state_;
    if (!life_->alive.load()) return false;
    // 连接建立中也可以发送：帧先入队，连接就绪后按序刷出（避免 connect 后立刻 send 丢包）。
    if (!st->connected.load() && !st->connecting.load() && !st->reconnecting.load()) {
        NET_LOG_ERROR("TcpClient", "Not connected, cannot send");
        return false;
    }
    std::string copy(data, len);
    postToLoop(st->loop, [st, copy]() mutable {
        if (st->conn && st->connected.load()) {
            int ret = hio_write(static_cast<hio_t*>(st->conn), copy.data(), (int)copy.size());
            if (ret < 0) NET_LOG_ERROR("TcpClient", "Send failed: " + std::to_string(ret));
            else {
                NetStats::instance().tcpBytesSent.fetch_add(copy.size());
                NetStats::instance().tcpFrames.fetch_add(1);
            }
            return;
        }
        if (st->connecting.load() || st->reconnecting.load()) {
            int cap = st->maxQueuedSends.load();
            if (cap > 0 && static_cast<int>(st->queuedRawSends.size()) >= cap) {
                NET_LOG_WARN("TcpClient", "Send queue full (" + std::to_string(cap) + "), frame dropped");
                return;
            }
            st->queuedRawSends.push_back(std::move(copy));
            return;
        }
        NET_LOG_WARN("TcpClient", "Frame dropped: connection lost before send");
    });
    return true;
}

uint64_t TcpClient::sendRequest(const std::string& data, int timeoutMs,
                                const TcpResponseCallback& callback,
                                const TcpResponseMatcher& matcher) {
    return sendRequestImpl("", data, timeoutMs, callback, matcher);
}

uint64_t TcpClient::sendRequestLatest(const std::string& key, const std::string& data,
                                      int timeoutMs, const TcpResponseCallback& callback,
                                      const TcpResponseMatcher& matcher) {
    return sendRequestImpl(key, data, timeoutMs, callback, matcher);
}

uint64_t TcpClient::sendRequestImpl(const std::string& key, const std::string& data,
                                    int timeoutMs, const TcpResponseCallback& callback,
                                    const TcpResponseMatcher& matcher) {
    auto st = state_;
    if (!life_->alive.load() || !st->loop) {
        NET_LOG_WARN("TcpClient", "sendRequest: client not initialized");
        return 0;
    }
    // 连接建立中 / 等待重连时允许登记，帧会在连接就绪后按序写出。
    if (!st->connected.load() && !st->connecting.load() && !st->reconnecting.load()) {
        NET_LOG_WARN("TcpClient", "sendRequest: not connected");
        return 0;
    }
    int maxP = st->maxPending.load();
    if (maxP > 0 && st->pendingCount.load() >= maxP) {
        NetStats::instance().rejected.fetch_add(1);
        NET_LOG_WARN("TcpClient", "sendRequest: pending request limit reached (backpressure)");
        return 0;
    }
    auto p = std::make_shared<TcpClient::State::Pending>();
    p->id = st->nextRequestId.fetch_add(1);
    p->key = key;
    p->cb = callback;
    p->matcher = matcher;
    st->pendingCount.fetch_add(1);
    postToLoop(st->loop, [st, p, data, timeoutMs]() {
        st->registerPendingOnLoop(p, data, timeoutMs);
    });
    return p->id;
}

bool TcpClient::cancelRequest(uint64_t requestId) {
    auto st = state_;
    if (!life_->alive.load() || !st->loop) return false;
    postToLoop(st->loop, [st, requestId]() {
        auto it = st->pendings.find(requestId);
        if (it != st->pendings.end())
            st->finishPendingOnLoop(it->second, NetErrorCode::Canceled, "");
    });
    return true;
}

void TcpClient::cancelAllRequests() {
    auto st = state_;
    if (!life_->alive.load() || !st->loop) return;
    postToLoop(st->loop, [st]() {
        st->clearAllPendingOnLoop(true, NetErrorCode::Canceled);
    });
}

int TcpClient::getPendingRequestCount() const {
    return state_->pendingCount.load();
}

void TcpClient::setMaxPendingRequests(int n) {
    state_->maxPending.store(n > 0 ? n : 256);
}

void TcpClient::setMaxFrameBytes(int bytes) {
    // 显式设置优先于 connect() 里的 config 值，避免"先 set 再 connect 被覆盖"。
    state_->maxFrameBytesOverride.store(bytes >= 0 ? bytes : -1);
}

void TcpClient::setFrameDecoder(const TcpFrameDecoder& decoder) {
    std::lock_guard<std::mutex> lk(state_->cbMutex);
    state_->frameDecoder = decoder;
    state_->recvBuffer.clear();
}

void TcpClient::setLineFrameMode(char delimiter) {
    setFrameDecoder([delimiter](std::string& buf, std::string& frame) {
        size_t pos = buf.find(delimiter);
        if (pos == std::string::npos) return false;
        frame.assign(buf, 0, pos);
        buf.erase(0, pos + 1);
        return true;
    });
}

void TcpClient::setMessageCallback(TcpMessageCallback callback) {
    std::lock_guard<std::mutex> lk(state_->cbMutex);
    state_->messageCallback = std::move(callback);
}

void TcpClient::setConnectionCallback(TcpConnectionCallback callback) {
    std::lock_guard<std::mutex> lk(state_->cbMutex);
    state_->connectionCallback = std::move(callback);
}

void TcpClient::setErrorCallback(TcpErrorCallback callback) {
    std::lock_guard<std::mutex> lk(state_->cbMutex);
    state_->errorCallback = std::move(callback);
}

void TcpClient::setEventLoopPool(EventLoopPool* pool) {
    std::lock_guard<std::mutex> lk(state_->opMutex);
    state_->eventLoopPool = pool;
}

void TcpClient::enableHeartbeat(const std::string& heartbeatData, int intervalMs) {
    auto st = state_;
    {
        std::lock_guard<std::mutex> lk(st->cbMutex);
        st->heartbeatData = heartbeatData;
    }
    st->heartbeatIntervalMs.store(intervalMs);
    st->heartbeatEnabled.store(true);
    postToLoop(st->loop, [st]() { st->startHeartbeatOnLoop(); });
}

void TcpClient::disableHeartbeat() {
    auto st = state_;
    st->heartbeatEnabled.store(false);
    postToLoop(st->loop, [st]() { st->stopHeartbeatOnLoop(); });
}

void TcpClient::setAutoReconnect(bool enable, int intervalMs) {
    state_->autoReconnect.store(enable);
    state_->reconnectIntervalMs.store(intervalMs);
    if (enable) state_->reconnectAttempts.store(0);
}

} // namespace net_sdk
