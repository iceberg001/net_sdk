// 基础设施韧性回归：线程池有界队列/停止后拒绝、命令请求取消契约、日志异步落盘。
// 全部本机执行，不依赖外网。
#include "test_util.h"
#include <net_sdk/NetSdk.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <string>
#include <thread>

using namespace net_sdk;

static void waitMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

int main() {
    auto& sdk = NetSdk::getInstance();
    sdk.init(4, 2);
    Logger::getInstance().setConsoleOutput(false);

    // ================= A. ThreadPool：有界队列 + 拒绝不抛异常 =================
    {
        ThreadPool pool(1);
        pool.setMaxQueueSize(1);
        std::atomic<bool> release{false};
        std::atomic<int> started{0};

        testutil::check(pool.submitVoid([&] {
            started.fetch_add(1);
            while (!release.load()) waitMs(5);
        }), "pool: first task accepted");
        for (int i = 0; i < 100 && started.load() == 0; ++i) waitMs(10);
        testutil::check(started.load() == 1, "pool: worker picked up the blocking task");

        const bool queued = pool.submitVoid([] {});
        const bool rejected = pool.submitVoid([] {});
        testutil::check(queued, "pool: task accepted while queue has capacity");
        testutil::check(!rejected, "pool: over-capacity task rejected via return value (no throw)");
        testutil::check(pool.getRejectedTaskCount() >= 1, "pool: rejected counter incremented");

        release = true;
        waitMs(150);
        pool.shutdown();
        testutil::check(!pool.submitVoid([] {}),
                        "pool: submit after shutdown returns false instead of throwing");
    }

    // ================= B. CommandRequest：cancel 必须回调一次，且不重复 =================
    {
        ThreadPool pool(4);
        CommandRequest cmd;
        cmd.setThreadPool(&pool);

        cmd.setRequestHandler(3001, [](const CommandConfig& cfg) {
            waitMs(250);   // 模拟慢 handler，保证 cancel 发生在结果返回之前
            CommandResult r;
            r.requestId = cfg.requestId;
            r.cmdId = cfg.cmdId;
            r.code = 0;
            r.message = "late-ok";
            return r;
        });

        std::atomic<int> canceled{0}, other{0};
        CommandConfig cfg;
        cfg.cmdId = 3001;
        cfg.cmd = "slow";
        cfg.requestId = "req-cancel-1";
        cfg.timeoutMs = 5000;
        cmd.send(cfg, [&](const CommandResult& r) {
            if (r.code == -3) canceled.fetch_add(1);
            else other.fetch_add(1);
        });
        waitMs(60);
        cmd.cancel("req-cancel-1");
        for (int i = 0; i < 100 && canceled.load() == 0; ++i) waitMs(10);
        testutil::check(canceled.load() == 1, "command: cancel delivered exactly one callback (code -3)");
        waitMs(350);   // 等 handler 真正返回
        testutil::check(other.load() == 0, "command: late handler result did not produce a second callback");
        testutil::check(cmd.getPendingCount() == 0, "command: pending map cleared after cancel");

        // cancelAll：两个在途请求都被逐个回调
        std::atomic<int> allCanceled{0};
        for (int i = 0; i < 2; ++i) {
            CommandConfig c2;
            c2.cmdId = 3001;
            c2.cmd = "slow";
            c2.requestId = "req-all-" + std::to_string(i);
            c2.timeoutMs = 5000;
            cmd.send(c2, [&](const CommandResult& r) {
                if (r.code == -3) allCanceled.fetch_add(1);
            });
        }
        waitMs(30);
        cmd.cancelAll();
        for (int i = 0; i < 100 && allCanceled.load() < 2; ++i) waitMs(10);
        testutil::check(allCanceled.load() == 2, "command: cancelAll callbacks every pending request");
        waitMs(300);
        testutil::check(allCanceled.load() == 2, "command: cancelAll produced no duplicate callbacks");
        testutil::check(cmd.getPendingCount() == 0, "command: pending empty after cancelAll");
    }

    // ================= C. Logger：异步写盘可 flush，内容完整 =================
    {
        const std::string dir =
            std::string(std::getenv("TEMP") ? std::getenv("TEMP") : ".");
        const std::string baseName = "netsdk_async";
        // SDK 统一使用 "<dir><YYYY-MM-DD>_<base>.log" 命名，先清掉当天旧文件。
        std::time_t now = std::time(nullptr);
        std::tm tmVal{};
#ifdef _WIN32
        localtime_s(&tmVal, &now);
#else
        localtime_r(&now, &tmVal);
#endif
        char dateBuf[16] = {0};
        std::strftime(dateBuf, sizeof(dateBuf), "%Y-%m-%d", &tmVal);
        const std::string logPath = dir + "\\" + dateBuf + "_" + baseName + ".log";
        std::remove(logPath.c_str());

        auto& log = Logger::getInstance();
        log.setConsoleOutput(false);
        log.setFileOutput(true, dir + "\\" + baseName);
        log.setAsyncFileOutput(true);
        log.setLevel(LogLevel::Info);

        constexpr int kLines = 2000;
        for (int i = 0; i < kLines; ++i) {
            log.info("AsyncTest", "line-" + std::to_string(i));
        }
        log.flush();

        std::ifstream f(logPath, std::ios::binary);
        testutil::check(f.good(), "logger: async log file created");
        int found = 0;
        std::string line;
        while (std::getline(f, line)) {
            if (line.find("line-") != std::string::npos) ++found;
        }
        testutil::check(found >= kLines,
                        "logger: all queued lines flushed to disk (found=" +
                        std::to_string(found) + "/" + std::to_string(kLines) + ")");
        testutil::check(log.getDroppedLogCount() == 0, "logger: no drops under normal volume");
        log.setAsyncFileOutput(false);
    }

    sdk.shutdown();
    return testutil::finish("resilience");
}
