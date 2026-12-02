// 流式下载示例：大文件按块落盘（不占内存）、进度回调、可取消（半成品自动清理）。
#include "net_sdk/NetSdk.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

int main() {
    auto& sdk = net_sdk::NetSdk::getInstance();
    sdk.init();
    sdk.setLogLevel(net_sdk::LogLevel::Info);
    sdk.enableConsoleLog(true);

    std::cout << "=== HTTP Download Example ===" << std::endl;
    auto& http = sdk.getHttpClient();

    std::atomic<bool> done{false};
    std::atomic<int64_t> lastPercent{-1};

    net_sdk::DownloadConfig dc;
    dc.url = "https://httpbin.org/bytes/1048576";   // 1MB 测试文件
    dc.downloadDir = "downloads";
    dc.filename = "demo.bin";
    dc.timeoutMs = 30000;
    dc.overwrite = true;

    const uint64_t id = http.downloadAsync(
        dc,
        [&](const net_sdk::DownloadResult& r) {
            if (r.ok()) {
                std::cout << "download ok: " << r.filePath
                          << " bytes=" << r.downloadedBytes << std::endl;
            } else {
                std::cout << "download failed code=" << static_cast<int>(r.code)
                          << " msg=" << r.message << std::endl;
            }
            done = true;
        },
        [&](int64_t downloaded, int64_t total) {
            if (total <= 0) return;
            const int64_t percent = downloaded * 100 / total;
            if (percent != lastPercent.load()) {
                lastPercent = percent;
                std::cout << "\rprogress: " << percent << "% (" << downloaded << "/" << total << ")"
                          << std::flush;
            }
        });
    std::cout << "download task id=" << id << std::endl;

    for (int i = 0; i < 600 && !done.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // 取消演示：再发一个，200ms 后取消；worker 会删掉半成品再回调 Canceled
    done = false;
    dc.filename = "canceled.bin";
    const uint64_t id2 = http.downloadAsync(dc, [&](const net_sdk::DownloadResult& r) {
        std::cout << "\ncanceled task result code=" << static_cast<int>(r.code)
                  << " (Canceled=" << static_cast<int>(net_sdk::NetErrorCode::Canceled) << ")"
                  << std::endl;
        done = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    std::cout << "cancel(" << id2 << ") = " << (http.cancel(id2) ? "true" : "false") << std::endl;
    for (int i = 0; i < 600 && !done.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

    const auto s = sdk.getStats();
    std::cout << "stats: downloads=" << s.downloads
              << " downloadBytes=" << s.downloadBytes
              << " httpBytes=" << s.httpBytesReceived << std::endl;

    sdk.shutdown();
    return 0;
}
