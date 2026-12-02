#include "net_sdk/HttpClient.h"
#include "net_sdk/ThreadPool_impl.h"
#include "net_sdk/Logger.h"
#include "net_sdk/MainThreadDispatcher.h"
#include "net_sdk/NetStats.h"
#include "libhv/http_client.h"
#include "libhv/HttpMessage.h"
#include "libhv/hssl.h"

#include <vector>
#include <unordered_map>
#include <map>
#include <thread>
#include <condition_variable>
#include <chrono>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <filesystem>

namespace net_sdk {

namespace {
void destroyHvClient(void* p) {
    delete static_cast<hv::HttpClient*>(p);
}

NetResult makeErrorResult(NetErrorCode code, const std::string& message) {
    NetResult r;
    r.code = code;
    r.message = message;
    return r;
}

/// 进程级默认 SSL 上下文：只在第一次 HTTPS 请求前初始化一次。
/// 安全默认 = 校验对端证书（系统 CA），避免默认被中间人攻击。
std::atomic<bool> g_sslInited{false};
std::mutex g_sslMutex;

bool ensureDefaultSslContext() {
#ifdef NET_SDK_HAS_SSL
    if (g_sslInited.load()) return true;
    std::lock_guard<std::mutex> lk(g_sslMutex);
    if (g_sslInited.load()) return true;
    hssl_ctx_init_param_t param{};
    param.endpoint = HSSL_CLIENT;
    param.verify_peer = 1;
    hssl_ctx_t ctx = hssl_ctx_init(&param);
    if (!ctx) {
        NET_LOG_ERROR("HttpClient", "Failed to init default SSL_CTX (verification ON)");
        return false;
    }
    g_sslInited.store(true);
    NET_LOG_INFO("HttpClient", "Default HTTPS context ready: peer verification ON");
    return true;
#else
    return false;
#endif
}

/// 把 libhv 的错误码翻译成 SDK 语义化错误码（此前一律塌缩成 ConnectFailed）。
NetErrorCode mapHttpError(int ret) {
    const char* msg = http_client_strerror(ret);
    std::string text = msg ? msg : "";
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (text.find("resolv") != std::string::npos || text.find("dns") != std::string::npos ||
        text.find("getaddrinfo") != std::string::npos || text.find("name") != std::string::npos) {
        return NetErrorCode::DnsResolveFailed;
    }
    if (text.find("ssl") != std::string::npos || text.find("tls") != std::string::npos ||
        text.find("handshake") != std::string::npos || text.find("certificate") != std::string::npos) {
        return NetErrorCode::SslHandshakeFailed;
    }
    if (text.find("timeout") != std::string::npos || text.find("timed out") != std::string::npos) {
        return NetErrorCode::Timeout;
    }
    if (text.find("connect") != std::string::npos) {
        return NetErrorCode::ConnectFailed;
    }
    return ret == 0 ? NetErrorCode::Ok : NetErrorCode::ConnectFailed;
}

bool isIdempotentMethod(const std::string& m) {
    return m == "GET" || m == "HEAD" || m == "OPTIONS" || m == "PUT" || m == "DELETE";
}

bool isRetryableError(NetErrorCode c) {
    return c == NetErrorCode::ConnectFailed || c == NetErrorCode::ConnectTimeout ||
           c == NetErrorCode::DnsResolveFailed || c == NetErrorCode::Timeout ||
           c == NetErrorCode::ConnectionClosed || c == NetErrorCode::SendFailed;
}
} // anonymous namespace

/// 流式下载落盘上下文：body_cb 直接写盘，响应体不会整包驻留内存。
struct HttpClient::DownloadSink {
    FILE* fp = nullptr;
    std::shared_ptr<std::atomic<bool>> canceled;
    std::shared_ptr<std::atomic<int64_t>> downloaded;
    std::shared_ptr<std::atomic<int64_t>> total;
    std::function<void(int64_t, int64_t)> progress;   // 已在宿主线程投递器内
    long long lastReportMs = 0;
    bool wroteAny = false;
    bool skipBody = false;   // 4xx/5xx：不把错误页写进目标文件
};

// ============================================================================
//  HttpImpl：连接池 + 在途请求表 + 超时 watchdog
//
//  生命周期由 shared_ptr 管理：异步任务捕获 impl 而非 this，因此只要还有
//  在途请求，连接槽与 watchdog 就保持存活，彻底避免 use-after-free。
// ============================================================================
struct HttpClient::HttpImpl {
    /// 单个连接槽：一个独立的 hv::HttpClient + 一把只保护自己的锁
    struct Slot {
        void* ctx = nullptr;
        void (*destroy)(void*) = nullptr;
        std::timed_mutex mutex;   // 带超时的槽锁：全部忙碌时不会无限排队
        std::string lastScheme;   // 规避 libhv 1.2.4 跨 scheme 复用 keepalive 崩溃

        ~Slot() {
            if (ctx && destroy) destroy(ctx);
            ctx = nullptr;
        }
    };

    /// 单个在途异步请求的状态，deliver() 用 atomic exchange 保证「恰好一次回调」
    struct Pending {
        uint64_t id = 0;
        std::string key;
        NetCallback callback;
        MainThreadDispatcher* dispatcher = nullptr;
        CallbackPoster poster;         // v1.3.0：宿主回调投递器（注册时快照，deliver 无锁）
        bool onWorkerThread = false;   // v1.3.0：工作线程直调（模板方法在此完成解析）
        std::atomic<bool> done{false};
        std::chrono::steady_clock::time_point deadline;
        /// 下载请求的取消标记（非下载请求为空）；cancel() 置位后由下载线程清理半成品再回调。
        std::shared_ptr<std::atomic<bool>> downloadCanceled;
        DownloadCallback downloadCallback;   // 仅下载请求使用

        void deliver(const NetResult& r);
        void deliverDownload(const DownloadResult& r);
    };

    // ---- 配置：只在初始化/调整时写入，请求路径只读几个标量 ----
    mutable std::mutex configMutex;
    std::atomic<int> concurrency{4};
    int timeoutMs = 30000;
    std::string userAgent = "net_sdk/1.0";
    bool sslVerify = true;
    std::string sslCaFile;
    std::string sslCaPath;
    std::atomic<bool> sslConfigured{false};
    CallbackPoster callbackPoster;   ///< v1.3.0：宿主注入的「投递到主线程」函数

    // ---- 连接槽：懒创建，创建后只读（不再改变 vector 结构） ----
    std::vector<std::unique_ptr<Slot>> slots;
    std::atomic<size_t> nextSlot{0};

    std::atomic<bool> alive{true};

    // ---- 在途请求表 ----
    std::mutex pendingMutex;
    std::unordered_map<uint64_t, std::shared_ptr<Pending>> pendings;
    std::unordered_map<std::string, std::shared_ptr<Pending>> latestByKey;
    std::atomic<uint64_t> nextId{1};
    std::atomic<int> pendingCount{0};
    std::atomic<int> maxPendingRequests{512};   // 背压上限：超过即 QueueFull

    // ---- 请求级超时 watchdog ----
    std::mutex wdMutex;
    std::condition_variable wdCv;
    bool wdStop = false;
    size_t wdGeneration = 0;   // 注册了更早的 deadline 时唤醒 watchdog 重算
    std::multimap<std::chrono::steady_clock::time_point, std::shared_ptr<Pending>> deadlines;
    std::thread watchdog;

    HttpImpl() {
        watchdog = std::thread([this]() { watchdogLoop(); });
    }

    ~HttpImpl() {
        alive.store(false);
        {
            std::lock_guard<std::mutex> lk(wdMutex);
            wdStop = true;
        }
        wdCv.notify_all();
        if (watchdog.joinable()) {
            // 极端情况下 watchdog 自己触发了最后一个 impl 引用的释放，
            // 不能 join 自身，改为 detach 让线程自然退出。
            if (watchdog.get_id() == std::this_thread::get_id()) {
                watchdog.detach();
            } else {
                watchdog.join();
            }
        }
    }

    /// HttpClient 析构时调用：阻止新请求、停 watchdog、给未回调的请求一个终态。
    /// 注意这里不销毁连接槽——由 impl 的最后一个 shared_ptr 负责。
    void beginShutdown() {
        alive.store(false);
        {
            std::lock_guard<std::mutex> lk(wdMutex);
            wdStop = true;
            ++wdGeneration;
        }
        wdCv.notify_all();

        std::vector<std::shared_ptr<Pending>> rest;
        {
            std::lock_guard<std::mutex> lk(pendingMutex);
            for (auto& kv : pendings) rest.push_back(kv.second);
            pendings.clear();
            latestByKey.clear();
            pendingCount.store(0);
        }
        for (auto& p : rest) {
            if (p->downloadCanceled) p->downloadCanceled->store(true);
            if (p->downloadCallback) {
                DownloadResult d;
                d.code = NetErrorCode::ConnectionClosed;
                d.message = "HttpClient destroyed";
                p->deliverDownload(d);
            } else {
                p->deliver(makeErrorResult(NetErrorCode::ConnectionClosed, "HttpClient destroyed"));
            }
        }
    }

    /// 读取宿主投递器（值拷贝，避免 deliver 时再访问 impl 状态）
    CallbackPoster getCallbackPoster() const {
        std::lock_guard<std::mutex> lk(configMutex);
        return callbackPoster;
    }

    void ensureSlots() {
        std::lock_guard<std::mutex> lk(configMutex);
        if (!slots.empty()) return;        const int n = concurrency.load();
        for (int i = 0; i < n; ++i) {
            auto s = std::make_unique<Slot>();
            s->ctx = new hv::HttpClient();
            s->destroy = &destroyHvClient;
            slots.push_back(std::move(s));
        }
    }

    void registerDeadline(const std::shared_ptr<Pending>& p) {
        {
            std::lock_guard<std::mutex> lk(wdMutex);
            deadlines.emplace(p->deadline, p);
            ++wdGeneration;
        }
        wdCv.notify_all();
    }

    /// 请求结束（成功/超时/被取代/取消）后清理在途表，幂等
    void finish(const std::shared_ptr<Pending>& p) {
        std::lock_guard<std::mutex> lk(pendingMutex);
        if (pendings.erase(p->id) > 0) {
            pendingCount.fetch_sub(1);
        }
        if (!p->key.empty()) {
            auto it = latestByKey.find(p->key);
            if (it != latestByKey.end() && it->second == p) {
                latestByKey.erase(it);
            }
        }
    }

    void watchdogLoop() {
        std::unique_lock<std::mutex> lk(wdMutex);
        size_t seenGen = wdGeneration;
        for (;;) {
            if (wdStop) return;
            if (deadlines.empty()) {
                wdCv.wait(lk, [this, &seenGen]() {
                    return wdStop || wdGeneration != seenGen;
                });
                if (wdStop) return;
                seenGen = wdGeneration;
                continue;
            }

            const auto next = deadlines.begin()->first;
            // 返回 true 表示 wdStop 或注册了新 deadline（需重算最近到期时间），
            // 返回 false 表示等待到时（可能仍有 spurious wake，按 now 逐条判断）。
            const bool changed = wdCv.wait_until(lk, next, [this, &seenGen]() {
                return wdStop || wdGeneration != seenGen;
            });
            if (wdStop) return;
            if (changed) {
                seenGen = wdGeneration;
                continue;
            }

            const auto now = std::chrono::steady_clock::now();
            std::vector<std::shared_ptr<Pending>> expired;
            for (auto it = deadlines.begin(); it != deadlines.end(); ) {
                if (it->first <= now) {
                    expired.push_back(it->second);
                    it = deadlines.erase(it);
                } else {
                    break;
                }
            }
            if (!expired.empty()) {
                lk.unlock();
                for (auto& p : expired) {
                    finish(p);
                    NetStats::instance().httpTimeouts.fetch_add(1);
                    p->deliver(makeErrorResult(NetErrorCode::Timeout,
                                               "Request timed out (SDK watchdog)"));
                }
                lk.lock();
            }
        }
    }
};

void HttpClient::HttpImpl::Pending::deliver(const NetResult& r) {
    // 成功/超时/被取代/取消/析构五条路径可能并发到达，exchange 保证只回调一次。
    if (done.exchange(true)) return;
    if (!callback) return;
    NetResult copy = r;  // 显式拷贝，避免闭包与临时对象生命周期耦合
    auto cb = callback;
    std::function<void()> task = [cb, copy]() { cb(copy); };

    // v1.3.0 线程模型（优先级从高到低）：
    // 1) 模板方法：handler 在工作线程直调，解析完成后自行把结果投递到主线程；
    // 2) 宿主注入的 poster：所有结果回调切到宿主 UI 主线程（修复回调丢失的关键）；
    // 3) 旧行为：dispatcher 泵线程；
    // 4) 都没有：就地执行（工作线程）。
    if (onWorkerThread) { task(); return; }
    if (poster) { poster(std::move(task)); return; }
    if (dispatcher) { dispatcher->post(task); return; }
    task();
}

void HttpClient::HttpImpl::Pending::deliverDownload(const DownloadResult& r) {
    if (done.exchange(true)) return;
    if (!downloadCallback) return;
    DownloadResult copy = r;
    auto cb = downloadCallback;
    std::function<void()> task = [cb, copy]() { cb(copy); };
    if (poster) { poster(std::move(task)); return; }
    if (dispatcher) { dispatcher->post(task); return; }
    task();
}

HttpClient::HttpClient()
    : impl_(std::make_shared<HttpImpl>()) {
    initialized_.store(true);
    NET_LOG_DEBUG("HttpClient", "HttpClient initialized (connection slots=" +
                  std::to_string(impl_->concurrency.load()) + ")");
}

HttpClient::~HttpClient() {
    impl_->beginShutdown();
}

void HttpClient::setThreadPool(ThreadPool* pool) {
    threadPool_ = pool;
}

void HttpClient::setMainThreadDispatcher(MainThreadDispatcher* dispatcher) {
    dispatcher_ = dispatcher;
}

void HttpClient::setCallbackPoster(const CallbackPoster& poster) {
    // DLL 侧值拷贝：宿主传入的 std::function 在本模块堆上分配/释放，避免跨 CRT 堆。
    std::lock_guard<std::mutex> lock(impl_->configMutex);
    impl_->callbackPoster = poster;
    NET_LOG_INFO("HttpClient", poster
        ? "Host callback poster installed: async callbacks will run on host thread"
        : "Host callback poster removed: falling back to dispatcher");
}

CallbackPoster HttpClient::makePosterFn() const {
    CallbackPoster poster;
    {
        std::lock_guard<std::mutex> lock(impl_->configMutex);
        poster = impl_->callbackPoster;
    }
    MainThreadDispatcher* d = dispatcher_;
    if (poster) {
        // 只值捕获 poster，不捕获 this：即使 HttpClient 先析构，在途请求仍安全。
        return [poster](std::function<void()> task) { poster(std::move(task)); };
    }
    if (d) {
        return [d](std::function<void()> task) { d->post(task); };
    }
    return CallbackPoster();  // 空：调用方就地执行
}

void HttpClient::postToMain(const std::function<void()>& task) {
    auto post = makePosterFn();
    if (post) post(task);
    else task();
}

void HttpClient::setTimeout(int timeoutMs) {
    std::lock_guard<std::mutex> lock(impl_->configMutex);
    impl_->timeoutMs = timeoutMs;
}

void HttpClient::setUserAgent(const std::string& userAgent) {
    std::lock_guard<std::mutex> lock(impl_->configMutex);
    impl_->userAgent = userAgent;
}

void HttpClient::setConcurrency(int concurrency) {
    if (concurrency < 1) concurrency = 1;
    std::lock_guard<std::mutex> lock(impl_->configMutex);
    if (!impl_->slots.empty()) {
        NET_LOG_WARN("HttpClient",
                     "setConcurrency ignored: connection pool already created; "
                     "call it before the first request");
        return;
    }
    impl_->concurrency.store(concurrency);
}

int HttpClient::getConcurrency() const {
    return impl_->concurrency.load();
}

void HttpClient::configureSsl(bool verify, const std::string& caFile, const std::string& caPath) {
    {
        std::lock_guard<std::mutex> lock(impl_->configMutex);
        impl_->sslVerify = verify;
        impl_->sslCaFile = caFile;
        impl_->sslCaPath = caPath;
        impl_->sslConfigured.store(true);
    }
    if (!(HV_WITH_SSL)) {
        NET_LOG_WARN("HttpClient", "SSL settings saved but inactive: linked libhv has no SSL backend");
        return;
    }
#ifdef NET_SDK_HAS_SSL
    // hssl_ctx_init 会把新 ctx 赋给全局 g_ssl_ctx，http_client 连接时通过
    // hssl_ctx_instance() 取到它，因此 verify/caFile/caPath 会真正生效。
    hssl_ctx_init_param_t param{};
    param.endpoint = HSSL_CLIENT;
    param.verify_peer = verify ? 1 : 0;
    if (!caFile.empty()) param.ca_file = caFile.c_str();
    if (!caPath.empty()) param.ca_path = caPath.c_str();
    hssl_ctx_t ctx = hssl_ctx_init(&param);
    if (!ctx) {
        NET_LOG_ERROR("HttpClient", "Failed to initialize SSL context");
        return;
    }
    NET_LOG_INFO("HttpClient", std::string("SSL configured: verify=") + (verify ? "true" : "false") +
                  " caFile=" + (caFile.empty() ? "<system>" : caFile));
    g_sslInited.store(true);   // 用户显式配置优先，后续请求不再自动覆盖
    if (!verify) {
        NET_LOG_WARN("HttpClient",
                     "SECURITY: TLS peer verification is DISABLED; only use this on trusted intranets");
    }
#else
    (void)verify; (void)caFile; (void)caPath;
#endif
}

NetResult HttpClient::requestImpl(HttpImpl& impl, const HttpRequestConfig& config,
                                  DownloadSink* sink) {
    NetStats::instance().httpRequests.fetch_add(1);
    if (!impl.alive.load()) {
        return makeErrorResult(NetErrorCode::ConnectionClosed, "HttpClient not available");
    }

    // 懒创建连接槽（幂等）。同步与异步请求都走这里。
    impl.ensureSlots();

    int defaultTimeout = 30000;
    std::string userAgent;
    size_t slotCount = 0;
    {
        std::lock_guard<std::mutex> lock(impl.configMutex);
        defaultTimeout = impl.timeoutMs;
        userAgent = impl.userAgent;
        slotCount = impl.slots.size();
    }
    if (slotCount == 0) {
        return makeErrorResult(NetErrorCode::UnknownError, "No HTTP connection slot available");
    }

    const bool isHttps = config.url.rfind("https://", 0) == 0;
    if (isHttps && !(HV_WITH_SSL)) {
        NET_LOG_ERROR("HttpClient", "HTTPS not supported: linked libhv has no SSL backend");
        return makeErrorResult(NetErrorCode::UnknownError,
                               "HTTPS not supported: linked libhv has no SSL backend");
    }
    // 安全默认：首次 HTTPS 请求前自动装好「校验证书链」的 SSL_CTX，绝不静默跳过校验。
    if (isHttps && !ensureDefaultSslContext()) {
        return makeErrorResult(NetErrorCode::SslHandshakeFailed,
                               "SSL context init failed (default peer verification)");
    }

    const int timeoutMs = config.timeoutMs > 0 ? config.timeoutMs : defaultTimeout;

    // 选槽：优先 try_lock 抢占空闲槽，实现真正并发；全部忙碌时在超时预算内排队。
    HttpImpl::Slot* slot = nullptr;
    std::unique_lock<std::timed_mutex> slotLock;
    for (size_t k = 0; k < slotCount; ++k) {
        const size_t idx = impl.nextSlot.fetch_add(1) % slotCount;
        HttpImpl::Slot* candidate = impl.slots[idx].get();
        std::unique_lock<std::timed_mutex> tmp(candidate->mutex, std::try_to_lock);
        if (tmp.owns_lock()) {
            slot = candidate;
            slotLock = std::move(tmp);
            break;
        }
    }
    if (!slot) {
        const size_t idx = impl.nextSlot.fetch_add(1) % slotCount;
        slot = impl.slots[idx].get();
        // 全部连接槽都在忙：只等请求预算内的时间，避免工作线程被无限占用。
        if (timeoutMs > 0) {
            if (!slot->mutex.try_lock_for(std::chrono::milliseconds(timeoutMs))) {
                return makeErrorResult(NetErrorCode::Timeout,
                                       "No idle HTTP connection slot within timeout");
            }
        } else {
            slot->mutex.lock();
        }
        slotLock = std::unique_lock<std::timed_mutex>(slot->mutex, std::adopt_lock);
    }

    if (!slot->ctx || !impl.alive.load()) {
        return makeErrorResult(NetErrorCode::ConnectionClosed, "HttpClient not available");
    }
    auto* client = static_cast<hv::HttpClient*>(slot->ctx);

    // 规避 libhv 1.2.4 的跨 scheme keepalive 复用缺陷（每个槽独立记录）。
    const std::string scheme = isHttps ? "https" : "http";
    if (!slot->lastScheme.empty() && slot->lastScheme != scheme) {
        client->close();
    }
    slot->lastScheme = scheme;

    HttpRequest req;
    req.method = http_method_enum(config.method.c_str());
    req.url = config.url;
    // libhv 的 timeout 以秒计；向上取整避免 <1000ms 的超时被整除成 0（0 表示无限等待）。
    req.timeout = timeoutMs > 0 ? (timeoutMs + 999) / 1000 : 0;
    req.redirect = config.followRedirect ? 1 : 0;

    for (const auto& [key, value] : config.headers) {
        req.headers[key] = value;
    }
    if (req.headers.find("User-Agent") == req.headers.end()) {
        req.headers["User-Agent"] = userAgent;
    }
    if (!config.body.empty()) {
        req.body = config.body;
    }

    HttpResponse resp;

    // ---- 流式落盘模式：body_cb 按块写盘，内存占用与文件大小无关 ----
    if (sink) {
        HttpResponse* respPtr = &resp;
        resp.head_cb = [respPtr, sink](const http_headers& headers) {
            auto it = headers.find("Content-Length");
            if (it != headers.end()) {
                long long len = std::atoll(it->second.c_str());
                if (len > 0) sink->total->store(len);
            }
            if (respPtr->status_code >= 400) sink->skipBody = true;
        };
        resp.body_cb = [sink](const char* data, size_t size) {
            if (!sink->fp || !size) return;
            if (sink->canceled && sink->canceled->load()) return;   // 已取消：丢弃后续数据
            if (sink->skipBody) return;
            if (fwrite(data, 1, size, sink->fp) != size) {
                sink->skipBody = true;   // 磁盘写失败：停止继续写，交由上层判定
                return;
            }
            sink->wroteAny = true;
            NetStats::instance().httpBytesReceived.fetch_add(size);
            const long long got = sink->downloaded->fetch_add(static_cast<long long>(size))
                                  + static_cast<long long>(size);
            if (sink->progress) {
                const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                if (now - sink->lastReportMs >= 200) {
                    sink->lastReportMs = now;
                    sink->progress(got, sink->total->load());
                }
            }
        };
    }

    const int ret = client->send(&req, &resp);
    if (ret != 0) {
        const NetErrorCode code = mapHttpError(ret);
        NetStats::instance().httpFailed.fetch_add(1);
        if (code == NetErrorCode::Timeout) NetStats::instance().httpTimeouts.fetch_add(1);
        const std::string msg = std::string("Request failed: ") +
                                (http_client_strerror(ret) ? http_client_strerror(ret) : "") +
                                " (" + std::to_string(ret) + ")";
        NET_LOG_ERROR("HttpClient", msg + " url=" + config.url);
        return makeErrorResult(code, msg);
    }

    NetResult result;
    result.statusCode = resp.status_code;
    result.body = resp.body;
    result.code = NetErrorCode::Ok;
    if (!sink) NetStats::instance().httpBytesReceived.fetch_add(resp.body.size());
    for (const auto& [key, value] : resp.headers) {
        result.headers[key] = value;
    }
    if (resp.status_code >= 400) {
        result.code = NetErrorCode::HttpStatusError;
        result.message = "HTTP error: " + std::to_string(resp.status_code);
    } else if (config.maxResponseBytes > 0 &&
               static_cast<long long>(resp.body.size()) > config.maxResponseBytes) {
        // 保护调用方内存：超过上限直接判失败（流式下载不受此限制）。
        result.code = NetErrorCode::FrameTooLarge;
        result.message = "Response body exceeds maxResponseBytes (" +
                         std::to_string(resp.body.size()) + " > " +
                         std::to_string(config.maxResponseBytes) + ")";
        result.body.clear();
    }

    NET_LOG_DEBUG("HttpClient", "Request completed: " + config.url +
                  " status=" + std::to_string(resp.status_code));
    return result;
}

NetResult HttpClient::doRequestSync(const HttpRequestConfig& config) {
    return requestImpl(*impl_, config);
}

NetResult HttpClient::requestSync(const HttpRequestConfig& config) {
    return doRequestSync(config);
}

uint64_t HttpClient::doRequestAsync(const HttpRequestConfig& config, NetCallback callback,
                                    const std::string& key, bool callbackOnWorker) {
    auto impl = impl_;
    if (!impl->alive.load()) {
        auto r = makeErrorResult(NetErrorCode::ConnectionClosed, "HttpClient not available");
        if (callback) {
            auto post = makePosterFn();
            std::function<void()> task = [cb = std::move(callback), r]() { cb(r); };
            if (post) post(std::move(task));
            else task();
        }
        return 0;
    }
    impl->ensureSlots();

    // 背压：在途请求超过上限时立即拒绝并回调，避免无界排队把内存/线程池压垮。
    const int maxPending = impl->maxPendingRequests.load();
    if (maxPending > 0 && impl->pendingCount.load() >= maxPending) {
        NetStats::instance().rejected.fetch_add(1);
        auto r = makeErrorResult(NetErrorCode::QueueFull,
                                 "Too many in-flight requests (" + std::to_string(maxPending) + ")");
        NET_LOG_WARN("HttpClient", r.message);
        if (callback) {
            auto post = makePosterFn();
            std::function<void()> task = [cb = std::move(callback), r]() { cb(r); };
            if (post) post(std::move(task));
            else task();
        }
        return 0;
    }

    int defaultTimeout = 30000;
    {
        std::lock_guard<std::mutex> lock(impl->configMutex);
        defaultTimeout = impl->timeoutMs;
    }
    const int timeoutMs = config.timeoutMs > 0 ? config.timeoutMs : defaultTimeout;

    auto pending = std::make_shared<HttpImpl::Pending>();
    pending->id = impl->nextId.fetch_add(1);
    pending->key = key;
    pending->callback = std::move(callback);
    pending->dispatcher = dispatcher_;
    pending->poster = impl->getCallbackPoster();
    pending->onWorkerThread = callbackOnWorker;
    pending->deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeoutMs);

    // 同 key 覆盖：取出旧请求（锁外再回调，避免用户回调重入死锁）。
    std::shared_ptr<HttpImpl::Pending> superseded;
    {
        std::lock_guard<std::mutex> lock(impl->pendingMutex);
        impl->pendings[pending->id] = pending;
        impl->pendingCount.fetch_add(1);
        if (!key.empty()) {
            auto it = impl->latestByKey.find(key);
            if (it != impl->latestByKey.end()) {
                superseded = it->second;
            }
            impl->latestByKey[key] = pending;
        }
    }
    impl->registerDeadline(pending);

    if (superseded) {
        superseded->deliver(makeErrorResult(NetErrorCode::Superseded,
                                            "Superseded by a newer request with the same key"));
        impl->finish(superseded);
    }

    // 捕获 impl（shared_ptr）而非 this：HttpClient 析构后在途任务仍安全。
    auto task = [impl, pending, config]() {
        const int maxAttempts =
            (config.retryCount > 0 && isIdempotentMethod(config.method)) ? config.retryCount + 1 : 1;
        int backoffMs = config.retryBackoffMs > 0 ? config.retryBackoffMs : 200;
        NetResult result;
        for (int attempt = 0; attempt < maxAttempts; ++attempt) {
            if (pending->done.load()) return;   // 已超时/取消/被取代：不必再发
            result = requestImpl(*impl, config);
            if (result.ok() || result.code == NetErrorCode::HttpStatusError) break;
            if (attempt + 1 >= maxAttempts || !isRetryableError(result.code)) break;
            NET_LOG_WARN("HttpClient", "Retry " + std::to_string(attempt + 1) + "/" +
                         std::to_string(maxAttempts - 1) + " in " + std::to_string(backoffMs) +
                         "ms after: " + result.message);
            // 退避期间保持可取消：分片睡眠并检查 done
            for (int waited = 0; waited < backoffMs; waited += 50) {
                if (pending->done.load()) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            backoffMs = (std::min)(backoffMs * 2, 5000);
        }
        impl->finish(pending);
        pending->deliver(result);   // 若已超时/被取代/取消，这里自动跳过
    };

    if (threadPool_) {
        if (!threadPool_->submitVoid(task)) {
            // 线程池队列已满：按背压语义立即失败，绝不把异常抛给调用方。
            NetStats::instance().rejected.fetch_add(1);
            impl->finish(pending);
            pending->deliver(makeErrorResult(NetErrorCode::QueueFull,
                                             "Thread pool queue is full"));
            return 0;
        }
    } else {
        // 未注入线程池：只能就地执行（会阻塞调用线程），文档中已说明。
        task();
    }
    return pending->id;
}

uint64_t HttpClient::requestAsync(const HttpRequestConfig& config, NetCallback callback) {
    return doRequestAsync(config, std::move(callback), std::string());
}

uint64_t HttpClient::requestAsyncLatest(const std::string& key,
                                        const HttpRequestConfig& config,
                                        NetCallback callback) {
    return doRequestAsync(config, std::move(callback), key);
}

bool HttpClient::cancel(uint64_t requestId) {
    std::shared_ptr<HttpImpl::Pending> p;
    {
        std::lock_guard<std::mutex> lock(impl_->pendingMutex);
        auto it = impl_->pendings.find(requestId);
        if (it == impl_->pendings.end()) return false;
        p = it->second;
    }
    // 下载请求：置取消标记，由下载线程停止写盘、删除半成品后回调 Canceled
    //（立即回调会让用户看到“已取消”但磁盘上仍有半截文件）。
    if (p->downloadCanceled) {
        p->downloadCanceled->store(true);
        return true;
    }
    // 普通请求为协同取消：阻止回调并标记，工作线程会在本次网络返回后退出。
    impl_->finish(p);
    p->deliver(makeErrorResult(NetErrorCode::Canceled, "Request canceled"));
    return true;
}

void HttpClient::cancelAll() {
    std::vector<std::shared_ptr<HttpImpl::Pending>> rest;
    {
        std::lock_guard<std::mutex> lock(impl_->pendingMutex);
        for (auto& kv : impl_->pendings) rest.push_back(kv.second);
        impl_->pendings.clear();
        impl_->latestByKey.clear();
        impl_->pendingCount.store(0);
    }
    for (auto& p : rest) {
        if (p->downloadCanceled) p->downloadCanceled->store(true);
        p->deliver(makeErrorResult(NetErrorCode::Canceled, "Request canceled"));
    }
}

void HttpClient::setMaxPendingRequests(int n) {
    impl_->maxPendingRequests.store(n > 0 ? n : 512);
}

int HttpClient::getPendingRequestCount() const {
    return impl_->pendingCount.load();
}

NetResult HttpClient::getSync(const std::string& url) {
    HttpRequestConfig config;
    config.url = url;
    config.method = "GET";
    return requestSync(config);
}

NetResult HttpClient::postSync(const std::string& url, const std::string& body, const std::string& contentType) {
    HttpRequestConfig config;
    config.url = url;
    config.method = "POST";
    config.body = body;
    config.headers["Content-Type"] = contentType;
    return requestSync(config);
}

NetResult HttpClient::putSync(const std::string& url, const std::string& body, const std::string& contentType) {
    HttpRequestConfig config;
    config.url = url;
    config.method = "PUT";
    config.body = body;
    config.headers["Content-Type"] = contentType;
    return requestSync(config);
}

NetResult HttpClient::deleteSync(const std::string& url) {
    HttpRequestConfig config;
    config.url = url;
    config.method = "DELETE";
    return requestSync(config);
}

void HttpClient::getAsync(const std::string& url, NetCallback callback) {
    HttpRequestConfig config;
    config.url = url;
    config.method = "GET";
    requestAsync(config, std::move(callback));
}

void HttpClient::postAsync(const std::string& url, const std::string& body, NetCallback callback, const std::string& contentType) {
    HttpRequestConfig config;
    config.url = url;
    config.method = "POST";
    config.body = body;
    config.headers["Content-Type"] = contentType;
    requestAsync(config, std::move(callback));
}

void HttpClient::putAsync(const std::string& url, const std::string& body, NetCallback callback, const std::string& contentType) {
    HttpRequestConfig config;
    config.url = url;
    config.method = "PUT";
    config.body = body;
    config.headers["Content-Type"] = contentType;
    requestAsync(config, std::move(callback));
}

void HttpClient::deleteAsync(const std::string& url, NetCallback callback) {
    HttpRequestConfig config;
    config.url = url;
    config.method = "DELETE";
    requestAsync(config, std::move(callback));
}

void HttpClient::downloadFile(const std::string& url, const std::string& savePath, NetCallback callback) {
    auto impl = impl_;
    auto post = makePosterFn();
    impl->ensureSlots();
    auto task = [impl, post, url, savePath, callback]() {
        HttpRequestConfig config;
        config.url = url;
        config.method = "GET";

        DownloadSink sink;
        sink.canceled = std::make_shared<std::atomic<bool>>(false);
        sink.downloaded = std::make_shared<std::atomic<int64_t>>(0);
        sink.total = std::make_shared<std::atomic<int64_t>>(0);

        NetResult result;
        FILE* fp = fopen(savePath.c_str(), "wb");
        if (!fp) {
            result = makeErrorResult(NetErrorCode::UnknownError,
                                     "Failed to save file: " + savePath);
            NET_LOG_ERROR("HttpClient", result.message);
        } else {
            sink.fp = fp;
            result = requestImpl(*impl, config, &sink);   // 流式写盘，内存与文件大小无关
            fclose(fp);
            sink.fp = nullptr;
            if (result.ok() && !sink.wroteAny) {
                result.code = NetErrorCode::ProtocolError;
                result.message = "Downloaded content is empty";
            }
            if (!result.ok() || !sink.wroteAny) {
                std::remove(savePath.c_str());   // 失败/空内容不留半成品
            } else {
                result.message = "Downloaded " + std::to_string(sink.downloaded->load()) +
                                 " bytes to " + savePath;
                NET_LOG_INFO("HttpClient", result.message);
            }
            result.body.clear();   // 流式模式不保留响应体
        }

        if (!callback) return;
        std::function<void()> deliver = [callback, result]() { callback(result); };
        if (post) post(std::move(deliver));
        else deliver();
    };

    if (threadPool_) {
        if (!threadPool_->submitVoid(task)) {
            NetResult r = makeErrorResult(NetErrorCode::QueueFull, "Thread pool queue is full");
            std::function<void()> deliver = [callback, r]() { if (callback) callback(r); };
            if (post) post(std::move(deliver));
            else deliver();
        }
    } else {
        task();
    }
}

uint64_t HttpClient::downloadAsync(const DownloadConfig& config,
                                   DownloadCallback callback,
                                   DownloadProgressCallback progress) {
    auto impl = impl_;
    auto post = makePosterFn();

    namespace fs = std::filesystem;

    std::string filename = config.filename;
    if (filename.empty()) {
        std::string urlPath = config.url;
        size_t qpos = urlPath.find('?');
        if (qpos != std::string::npos) urlPath = urlPath.substr(0, qpos);
        size_t spos = urlPath.rfind('/');
        if (spos != std::string::npos && spos + 1 < urlPath.size()) {
            filename = urlPath.substr(spos + 1);
        }
        if (filename.empty()) filename = "download";
    }

    fs::path savePath = fs::path(config.downloadDir) / filename;
    std::string savePathStr = savePath.string();

    std::error_code ec;
    fs::create_directories(config.downloadDir, ec);

    if (!config.overwrite && fs::exists(savePath, ec)) {
        DownloadResult result;
        result.code = NetErrorCode::InvalidParam;
        result.message = "File already exists: " + savePathStr;
        result.url = config.url;
        result.filePath = savePathStr;
        if (callback) {
            std::function<void()> task = [callback, result]() { callback(result); };
            if (post) post(std::move(task));
            else task();
        }
        return 0;
    }

    // 下载请求同样登记到在途表：cancel(id) 能真正中止它（置标记 -> 停止写盘 -> 删除半成品）。
    auto canceled = std::make_shared<std::atomic<bool>>(false);
    auto downloaded = std::make_shared<std::atomic<int64_t>>(0);
    auto total = std::make_shared<std::atomic<int64_t>>(0);

    auto pending = std::make_shared<HttpImpl::Pending>();
    pending->id = impl->nextId.fetch_add(1);
    pending->callback = nullptr;
    pending->downloadCallback = callback;
    pending->poster = impl->getCallbackPoster();
    pending->dispatcher = dispatcher_;
    pending->downloadCanceled = canceled;
    {
        std::lock_guard<std::mutex> lock(impl->pendingMutex);
        impl->pendings[pending->id] = pending;
        impl->pendingCount.fetch_add(1);
    }

    const uint64_t downloadId = pending->id;
    impl->ensureSlots();

    auto task = [impl, pending, config, savePathStr, progress, canceled, downloaded, total, post]() {
        DownloadResult dlResult;
        dlResult.url = config.url;
        dlResult.filePath = savePathStr;

        FILE* fp = fopen(savePathStr.c_str(), "wb");
        if (!fp) {
            dlResult.code = NetErrorCode::UnknownError;
            dlResult.message = "Failed to save file: " + savePathStr;
            NET_LOG_ERROR("HttpClient", dlResult.message);
            impl->finish(pending);
            pending->deliverDownload(dlResult);
            return;
        }

        HttpRequestConfig reqConfig;
        reqConfig.url = config.url;
        reqConfig.method = "GET";
        reqConfig.headers = config.headers;
        if (config.timeoutMs > 0) reqConfig.timeoutMs = config.timeoutMs;

        DownloadSink sink;
        sink.fp = fp;
        sink.canceled = canceled;
        sink.downloaded = downloaded;
        sink.total = total;
        sink.progress = [post, progress](int64_t got, int64_t tot) {
            if (!progress) return;
            auto prog = progress;
            std::function<void()> t = [prog, got, tot]() { prog(got, tot); };
            if (post) post(std::move(t));
            else t();
        };

        NetResult netResult = requestImpl(*impl, reqConfig, &sink);
        fclose(fp);
        sink.fp = nullptr;

        const bool wasCanceled = canceled->load();
        if (wasCanceled) {
            std::remove(savePathStr.c_str());   // 取消：删除半成品文件
            dlResult.code = NetErrorCode::Canceled;
            dlResult.message = "Download canceled";
            NET_LOG_INFO("HttpClient", dlResult.message + ": " + savePathStr);
        } else if (!netResult.ok()) {
            std::remove(savePathStr.c_str());
            dlResult.code = netResult.code;
            dlResult.message = netResult.message;
        } else if (!sink.wroteAny) {
            std::remove(savePathStr.c_str());
            dlResult.code = NetErrorCode::ProtocolError;
            dlResult.message = "Downloaded content is empty";
        } else {
            const int64_t bytes = downloaded->load();
            dlResult.totalBytes = bytes;
            dlResult.downloadedBytes = bytes;
            dlResult.message = "Downloaded to " + savePathStr;
            NetStats::instance().downloads.fetch_add(1);
            NetStats::instance().downloadBytes.fetch_add(static_cast<uint64_t>(bytes));
            NET_LOG_INFO("HttpClient", dlResult.message + " (" + std::to_string(bytes) + " bytes)");
            if (progress) {
                sink.progress(bytes, bytes);   // 收尾 100%
            }
        }

        impl->finish(pending);
        pending->deliverDownload(dlResult);   // 已被 cancelAll/析构提前回调时自动跳过
    };

    if (threadPool_) {
        if (!threadPool_->submitVoid(task)) {
            NetStats::instance().rejected.fetch_add(1);
            impl->finish(pending);
            pending->deliverDownload(DownloadResult{NetErrorCode::QueueFull,
                                                    "Thread pool queue is full",
                                                    config.url, savePathStr, 0, 0});
            return 0;
        }
    } else {
        task();
    }

    return downloadId;
}

} // namespace net_sdk
