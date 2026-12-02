// HTTP 异步示例：错误码细分、同 key 覆盖（只认最后一次）、超时与背压。
#include "net_sdk/NetSdk.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <thread>

int main() {
    auto& sdk = net_sdk::NetSdk::getInstance();
    sdk.init();
    sdk.setLogLevel(net_sdk::LogLevel::Info);
    sdk.enableConsoleLog(true);

    std::cout << "=== HTTP Async Example ===" << std::endl;

    std::mutex mtx;
    std::condition_variable cv;
    int completed = 0;
    auto done = [&] {
        std::lock_guard<std::mutex> lock(mtx);
        ++completed;
        cv.notify_all();
    };

    auto& http = sdk.getHttpClient();
    http.setConcurrency(4);              // 最多 4 个并发连接槽
    http.setMaxPendingRequests(128);     // 在途上限，超限立即 QueueFull（背压）

    net_sdk::HttpRequestConfig cfg;
    cfg.url = "https://httpbin.org/get";   // 默认校验证书；自签内网才 configureSsl(false)
    cfg.method = "GET";
    cfg.timeoutMs = 8000;
    cfg.maxResponseBytes = 8 * 1024 * 1024;

    http.requestAsync(cfg, [&](const net_sdk::NetResult& r) {
        if (r.ok()) {
            std::cout << "GET ok, status=" << r.statusCode
                      << " body=" << r.body.substr(0, 200) << std::endl;
        } else {
            // 错误码已细分：Timeout / ConnectFailed / QueueFull / HttpStatusError / SslHandshakeFailed ...
            std::cout << "GET failed code=" << static_cast<int>(r.code)
                      << " msg=" << r.message << std::endl;
        }
        done();
    });

    // 同 key 覆盖：第二次请求会让第一次立即收到 Superseded（迟到回包丢弃）
    net_sdk::HttpRequestConfig latest = cfg;
    latest.url = "https://httpbin.org/delay/2";
    latest.timeoutMs = 6000;
    http.requestAsyncLatest("status-refresh", latest, [&](const net_sdk::NetResult& r) {
        std::cout << "[1st] code=" << static_cast<int>(r.code) << " (expect Superseded)"
                  << std::endl;
        done();
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    latest.url = "https://httpbin.org/get";
    http.requestAsyncLatest("status-refresh", latest, [&](const net_sdk::NetResult& r) {
        std::cout << "[2nd] ok=" << r.ok() << " status=" << r.statusCode << std::endl;
        done();
    });

    {
        std::unique_lock<std::mutex> lock(mtx);
        cv.wait_for(lock, std::chrono::seconds(30), [&] { return completed >= 3; });
    }

    std::cout << "All async requests completed" << std::endl;
    sdk.shutdown();
    return 0;
}
