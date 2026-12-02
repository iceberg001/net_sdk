/**
 * @file NetStats.h
 * @brief NetSDK 运行指标（只读计数器）
 *
 * 生产环境排查/告警必需的轻量指标：连接数、收发字节、帧数、HTTP 成功率、
 * 超时、下载量、背压拒绝数。全部是原子自增，读侧无锁快照。
 *
 * 用法：
 * @code
 *   auto s = net_sdk::NetStats::instance().snapshot();
 *   printf("connects=%llu fails=%llu\n",
 *          (unsigned long long)s.tcpAccepted, (unsigned long long)s.httpFailed);
 * @endcode
 */

#pragma once

#include <atomic>
#include <cstdint>

namespace net_sdk {

/// 指标快照（一次性拷贝，可在任意线程读取）
struct NetStatsSnapshot {
    uint64_t tcpAccepted = 0;        ///< TCP 成功建立的连接数（客户端 + 服务端）
    uint64_t tcpDisconnected = 0;    ///< TCP 断开次数
    uint64_t tcpFrames = 0;          ///< 发出的 TCP 帧数（请求 + 原始 send）
    uint64_t tcpFramesReceived = 0;  ///< 收到的 TCP 帧数
    uint64_t tcpBytesSent = 0;       ///< TCP 发送字节
    uint64_t tcpBytesReceived = 0;   ///< TCP 接收字节

    uint64_t httpRequests = 0;       ///< 发起的 HTTP 请求数（含下载）
    uint64_t httpFailed = 0;         ///< 网络层失败的 HTTP 请求数
    uint64_t httpTimeouts = 0;       ///< 超时（watchdog / 网络超时）
    uint64_t httpBytesReceived = 0;  ///< HTTP 收到字节

    uint64_t downloads = 0;          ///< 下载完成次数
    uint64_t downloadBytes = 0;      ///< 下载字节

    uint64_t rejected = 0;           ///< 因背压/队列满被拒绝的请求数
};

/**
 * @brief 进程级指标单例
 *
 * 所有字段均为 atomic，可在 IO 线程/业务线程并发自增；snapshot() 返回普通值拷贝。
 */
class NetStats {
public:
    static NetStats& instance() {
        static NetStats* inst = new NetStats();   // 常驻，避免退出阶段析构顺序问题
        return *inst;
    }

    std::atomic<uint64_t> tcpAccepted{0};
    std::atomic<uint64_t> tcpDisconnected{0};
    std::atomic<uint64_t> tcpFrames{0};
    std::atomic<uint64_t> tcpFramesReceived{0};
    std::atomic<uint64_t> tcpBytesSent{0};
    std::atomic<uint64_t> tcpBytesReceived{0};

    std::atomic<uint64_t> httpRequests{0};
    std::atomic<uint64_t> httpFailed{0};
    std::atomic<uint64_t> httpTimeouts{0};
    std::atomic<uint64_t> httpBytesReceived{0};

    std::atomic<uint64_t> downloads{0};
    std::atomic<uint64_t> downloadBytes{0};

    std::atomic<uint64_t> rejected{0};

    NetStatsSnapshot snapshot() const {
        NetStatsSnapshot s;
        s.tcpAccepted = tcpAccepted.load();
        s.tcpDisconnected = tcpDisconnected.load();
        s.tcpFrames = tcpFrames.load();
        s.tcpFramesReceived = tcpFramesReceived.load();
        s.tcpBytesSent = tcpBytesSent.load();
        s.tcpBytesReceived = tcpBytesReceived.load();
        s.httpRequests = httpRequests.load();
        s.httpFailed = httpFailed.load();
        s.httpTimeouts = httpTimeouts.load();
        s.httpBytesReceived = httpBytesReceived.load();
        s.downloads = downloads.load();
        s.downloadBytes = downloadBytes.load();
        s.rejected = rejected.load();
        return s;
    }

    void reset() {
        tcpAccepted.store(0);
        tcpDisconnected.store(0);
        tcpFrames.store(0);
        tcpFramesReceived.store(0);
        tcpBytesSent.store(0);
        tcpBytesReceived.store(0);
        httpRequests.store(0);
        httpFailed.store(0);
        httpTimeouts.store(0);
        httpBytesReceived.store(0);
        downloads.store(0);
        downloadBytes.store(0);
        rejected.store(0);
    }
};

} // namespace net_sdk
