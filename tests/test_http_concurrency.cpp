/**
 * @file test_http_concurrency.cpp
 * @brief HTTP 并发模型回归测试（不依赖外网，使用本机 loopback）
 *
 * 覆盖：
 *  - 多个异步请求真正并发（不再被一把全局锁串行化）
 *  - 请求级 watchdog 超时：超时即回调 Timeout，迟到的响应被丢弃，恰好一次回调
 *  - 同 key 覆盖 requestAsyncLatest：旧请求立即 Superseded，新请求不等旧请求
 *  - cancel()：被取消请求回调一次 Canceled
 *
 * 本机 mini HTTP server 支持 /delay?ms=N，用于制造可控的慢响应。
 */
#include "test_util.h"
#include <net_sdk/NetSdk.h>

#include <atomic>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#define closesocket ::close
using SOCKET = int;
#define INVALID_SOCKET (-1)
#endif

using namespace std::chrono;

namespace {

class MiniHttpServer {
public:
    explicit MiniHttpServer(int port) {
#ifdef _WIN32
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
        listenFd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        int on = 1;
        ::setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR,
                     reinterpret_cast<const char*>(&on), sizeof(on));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<unsigned short>(port));
        ::bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        ::listen(listenFd_, 64);
        acceptThread_ = std::thread([this]() { acceptLoop(); });
    }

    ~MiniHttpServer() {
        stop_.store(true);
        closesocket(listenFd_);
        if (acceptThread_.joinable()) acceptThread_.join();
    }

private:
    void acceptLoop() {
        while (!stop_.load()) {
            SOCKET c = ::accept(listenFd_, nullptr, nullptr);
            if (c == INVALID_SOCKET) break;
            // 每个连接一个独立线程，模拟真实的并发慢响应；
            // 线程不访问 this，析构后仍可安全结束。
            std::thread([c]() { handle(c); }).detach();
        }
    }

    static void handle(SOCKET c) {
        char buf[4096];
        const int n = static_cast<int>(::recv(c, buf, sizeof(buf) - 1, 0));
        if (n <= 0) {
            closesocket(c);
            return;
        }
        buf[n] = '\0';
        std::string req(buf);
        int delayMs = 0;
        size_t pos = req.find("ms=");
        if (pos != std::string::npos) delayMs = std::atoi(req.c_str() + pos + 3);

        // /file?size=N[&chunk=ms]：分块慢速下发大文件，用于验证流式下载 + 中途取消。
        int fileSize = 0;
        size_t sp = req.find("size=");
        if (sp != std::string::npos) fileSize = std::atoi(req.c_str() + sp + 5);
        if (fileSize > 0) {
            int chunkDelayMs = 0;
            size_t cp = req.find("chunk=");
            if (cp != std::string::npos) chunkDelayMs = std::atoi(req.c_str() + cp + 6);

            const std::string head =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/octet-stream\r\n"
                "Content-Length: " + std::to_string(fileSize) + "\r\n"
                "Connection: close\r\n\r\n";
            ::send(c, head.c_str(), static_cast<int>(head.size()), 0);

            const int kChunk = 65536;
            std::string piece(kChunk, 'A');
            int sent = 0;
            while (sent < fileSize) {
                const int n = (std::min)(kChunk, fileSize - sent);
                if (::send(c, piece.data(), n, 0) <= 0) break;
                sent += n;
                if (chunkDelayMs > 0) std::this_thread::sleep_for(milliseconds(chunkDelayMs));
            }
            closesocket(c);
            return;
        }

        if (delayMs > 0) std::this_thread::sleep_for(milliseconds(delayMs));

        const std::string body = "OK:" + std::to_string(delayMs);
        const std::string resp =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/plain\r\n"
            "Content-Length: " + std::to_string(body.size()) + "\r\n"
            "Connection: close\r\n\r\n" + body;
        ::send(c, resp.c_str(), static_cast<int>(resp.size()), 0);
        closesocket(c);
    }

    SOCKET listenFd_ = INVALID_SOCKET;
    std::atomic<bool> stop_{false};
    std::thread acceptThread_;
};

struct Collector {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<net_sdk::NetResult> results;
    int count = 0;

    explicit Collector(int n) : results(n) {}

    void put(int index, const net_sdk::NetResult& r) {
        std::lock_guard<std::mutex> lk(mutex);
        results[index] = r;
        ++count;
        cv.notify_all();
    }

    bool waitFor(int expected, int ms) {
        std::unique_lock<std::mutex> lk(mutex);
        return cv.wait_for(lk, milliseconds(ms), [&]() { return count >= expected; });
    }
};

} // anonymous namespace

int main() {
    using namespace net_sdk;

    const int port = 25710;
    MiniHttpServer server(port);
    std::this_thread::sleep_for(milliseconds(120));
    const std::string base = "http://127.0.0.1:" + std::to_string(port) + "/delay?ms=";

    auto& sdk = NetSdk::getInstance();
    sdk.init(4, 2);
    Logger::getInstance().setConsoleOutput(false);
    sdk.setLogLevel(LogLevel::Warn);
    auto& http = sdk.getHttpClient();
    http.setConcurrency(4);

    // ---------- 1) 真并发：6 个 400ms 请求，不应被串行成 2400ms ----------
    {
        Collector col(6);
        auto t0 = steady_clock::now();
        for (int i = 0; i < 6; ++i) {
            HttpRequestConfig cfg;
            cfg.url = base + "400";
            cfg.method = "GET";
            cfg.timeoutMs = 5000;
            http.requestAsync(cfg, [&col, i](const NetResult& r) { col.put(i, r); });
        }
        const bool all = col.waitFor(6, 8000);
        const long long elapsed = duration_cast<milliseconds>(steady_clock::now() - t0).count();
        testutil::check(all, "concurrency: all 6 async requests completed");
        bool allOk = true;
        for (const auto& r : col.results) allOk = allOk && r.ok() && r.statusCode == 200;
        testutil::check(allOk, "concurrency: all responses are HTTP 200");
        // 全局串行需 ~2400ms；4 槽并发两批应 < 1800ms。
        testutil::check(elapsed < 1800,
                        "concurrency: no global serialization (elapsed=" +
                        std::to_string(elapsed) + "ms < 1800ms)");
    }

    // ---------- 2) 同 key 覆盖：旧请求立即 Superseded，新请求不等旧请求 ----------
    {
        Collector col(2);
        HttpRequestConfig slow;
        slow.url = base + "1200";
        slow.method = "GET";
        slow.timeoutMs = 5000;
        http.requestAsyncLatest("status", slow,
                                [&col](const NetResult& r) { col.put(0, r); });

        std::this_thread::sleep_for(milliseconds(100));

        HttpRequestConfig fast;
        fast.url = base + "100";
        fast.method = "GET";
        fast.timeoutMs = 5000;
        const auto t1 = steady_clock::now();
        http.requestAsyncLatest("status", fast,
                                [&col](const NetResult& r) { col.put(1, r); });

        const bool all = col.waitFor(2, 4000);
        const long long fastElapsed = duration_cast<milliseconds>(steady_clock::now() - t1).count();
        testutil::check(all, "latest: both callbacks delivered (old + new)");
        testutil::check(col.results[0].code == NetErrorCode::Superseded,
                        "latest: old request reported Superseded immediately");
        testutil::check(col.results[1].ok() && col.results[1].statusCode == 200,
                        "latest: new request succeeded");
        testutil::check(fastElapsed < 900,
                        "latest: new request did not wait for the stuck old one (elapsed=" +
                        std::to_string(fastElapsed) + "ms)");
    }

    // ---------- 3) cancel：被取消的请求回调一次 Canceled ----------
    {
        Collector col(1);
        HttpRequestConfig cfg;
        cfg.url = base + "1500";
        cfg.method = "GET";
        cfg.timeoutMs = 5000;
        const uint64_t id = http.requestAsync(cfg,
            [&col](const NetResult& r) { col.put(0, r); });
        std::this_thread::sleep_for(milliseconds(60));
        const bool hit = http.cancel(id);
        col.waitFor(1, 2000);
        testutil::check(hit, "cancel: cancel() found the in-flight request");
        testutil::check(col.results[0].code == NetErrorCode::Canceled,
                        "cancel: callback reported Canceled");
        testutil::check(col.count == 1, "cancel: exactly one callback");
    }

    // ---------- 4) 请求级超时：300ms 到期即回调，迟到响应被丢弃 ----------
    {
        Collector col(1);
        HttpRequestConfig cfg;
        cfg.url = base + "2000";
        cfg.method = "GET";
        cfg.timeoutMs = 300;
        const auto t0 = steady_clock::now();
        http.requestAsync(cfg, [&col](const NetResult& r) { col.put(0, r); });
        const bool got = col.waitFor(1, 2000);
        const long long elapsed = duration_cast<milliseconds>(steady_clock::now() - t0).count();
        testutil::check(got, "timeout: callback delivered without waiting for slow server");
        testutil::check(col.results[0].code == NetErrorCode::Timeout,
                        "timeout: callback reported Timeout");
        testutil::check(elapsed < 1200,
                        "timeout: fired near configured 300ms (elapsed=" +
                        std::to_string(elapsed) + "ms)");

        // 等服务端那 2 秒的响应真正到达，确认不会二次回调。
        std::this_thread::sleep_for(milliseconds(2400));
        testutil::check(col.count == 1,
                        "timeout: late network response discarded (still exactly one callback)");
    }

    // ---------- 5) 在途上限背压：超限请求立即 QueueFull，不排队堆积 ----------
    {
        http.setMaxPendingRequests(1);
        Collector col(2);
        HttpRequestConfig slow;
        slow.url = base + "1500";
        slow.method = "GET";
        slow.timeoutMs = 5000;
        http.requestAsync(slow, [&col](const NetResult& r) { col.put(0, r); });
        std::this_thread::sleep_for(milliseconds(50));
        const auto t0 = steady_clock::now();
        std::atomic<long long> rejectMs{-1};
        http.requestAsync(slow, [&col, &rejectMs, t0](const NetResult& r) {
            if (r.code == NetErrorCode::QueueFull) {
                rejectMs = duration_cast<milliseconds>(steady_clock::now() - t0).count();
            }
            col.put(1, r);
        });
        const bool got = col.waitFor(2, 6000);
        testutil::check(got, "backpressure: both callbacks delivered");
        testutil::check(col.results[1].code == NetErrorCode::QueueFull,
                        "backpressure: over-limit request reported QueueFull");
        testutil::check(rejectMs.load() >= 0 && rejectMs.load() < 400,
                        "backpressure: rejection was immediate (elapsed=" +
                        std::to_string(rejectMs.load()) + "ms)");
        testutil::check(col.results[0].ok() && col.results[0].statusCode == 200,
                        "backpressure: in-flight request still succeeded");
        http.setMaxPendingRequests(512);
    }

    // ---------- 6) 错误码细化：拒绝连接不再一律报 ConnectFailed 之外的模糊错误 ----------
    {
        HttpRequestConfig cfg;
        cfg.url = "http://127.0.0.1:1/refused";
        cfg.method = "GET";
        cfg.timeoutMs = 1500;
        const NetResult r = http.requestSync(cfg);
        testutil::check(!r.ok(), "errors: refused connection reported as failure");
        testutil::check(r.code == NetErrorCode::ConnectFailed,
                        "errors: refused connection mapped to ConnectFailed");
        testutil::check(!r.message.empty(), "errors: failure carries human-readable message");
    }

    // ---------- 7) 流式下载：大文件真流式落盘，进度单调递增，完成后大小正确 ----------
    const std::string dlDir =
        std::string(std::getenv("TEMP") ? std::getenv("TEMP") : ".") + "\\netsdk_dl_test";
    {
        DownloadConfig dc;
        dc.url = base + "file?size=524288";
        dc.downloadDir = dlDir;
        dc.filename = "stream_ok.bin";
        dc.timeoutMs = 8000;
        std::atomic<int> progressCalls{0};
        std::atomic<long long> lastProgress{-1};
        std::atomic<bool> monotonic{true};
        std::atomic<NetErrorCode> finalCode{NetErrorCode::UnknownError};
        std::atomic<bool> done{false};
        http.downloadAsync(
            dc,
            [&](const DownloadResult& r) {
                finalCode = r.code;
                done = true;
            },
            [&](int64_t downloaded, int64_t total) {
                progressCalls.fetch_add(1);
                long long prev = lastProgress.load();
                if (downloaded < prev) monotonic = false;
                lastProgress.store(downloaded);
                (void)total;
            });
        for (int i = 0; i < 400 && !done.load(); ++i)
            std::this_thread::sleep_for(milliseconds(10));
        testutil::check(done.load(), "download: streamed download completed");
        testutil::check(finalCode.load() == NetErrorCode::Ok, "download: result Ok");
        std::ifstream f(dlDir + "\\stream_ok.bin", std::ios::binary | std::ios::ate);
        testutil::check(f.good(), "download: file written to disk");
        if (f.good()) testutil::check(static_cast<size_t>(f.tellg()) == 524288,
                                      "download: file size matches Content-Length");
        testutil::check(monotonic.load(), "download: progress values are monotonic");
    }

    // ---------- 8) 下载取消：cancel(downloadId) 生效，半成品文件被清理 ----------
    {
        DownloadConfig dc;
        dc.url = base + "file?size=1048576&chunk=20";
        dc.downloadDir = dlDir;
        dc.filename = "stream_cancel.bin";
        dc.timeoutMs = 8000;
        const std::string path = dlDir + "\\stream_cancel.bin";
        std::remove(path.c_str());
        std::atomic<NetErrorCode> finalCode{NetErrorCode::UnknownError};
        std::atomic<bool> done{false};
        const uint64_t id = http.downloadAsync(dc, [&](const DownloadResult& r) {
            finalCode = r.code;
            done = true;
        });
        testutil::check(id > 0, "download-cancel: task id returned");
        std::this_thread::sleep_for(milliseconds(150));
        testutil::check(http.cancel(id), "download-cancel: cancel() found the download");
        for (int i = 0; i < 400 && !done.load(); ++i)
            std::this_thread::sleep_for(milliseconds(10));
        testutil::check(done.load(), "download-cancel: callback delivered");
        testutil::check(finalCode.load() == NetErrorCode::Canceled,
                        "download-cancel: result code == Canceled");
        std::ifstream f(path, std::ios::binary);
        testutil::check(!f.good(), "download-cancel: partial file removed");
    }

    // ---------- 9) 指标可观测：NetStats 计数与真实流量一致 ----------
    {
        const NetStatsSnapshot s = sdk.getStats();
        testutil::check(s.httpRequests > 0, "stats: httpRequests counted");
        testutil::check(s.downloads >= 1, "stats: completed downloads counted");
        testutil::check(s.httpBytesReceived > 0, "stats: received bytes counted");
        testutil::check(s.rejected >= 1, "stats: backpressure rejections counted");
    }

    sdk.shutdown();
    // 让 server 的 detached 慢连接线程自然收尾（不访问已析构对象）。
    std::this_thread::sleep_for(milliseconds(100));
    return testutil::finish("http_concurrency");
}
