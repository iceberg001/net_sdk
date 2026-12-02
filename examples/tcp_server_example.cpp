// TCP 服务端示例：连接级点对点应答、帧上限、连接上限、运行指标。
// 1.4.0 起推荐 setMessageCallbackWithConnId()：拿到来源 connId 才能精确回包，
// 旧 setMessageCallback() 只有数据、没有来源，只能 broadcast（多客户端会串包）。
#include "net_sdk/NetSdk.h"
#include <chrono>
#include <iostream>
#include <thread>

int main() {
    auto& sdk = net_sdk::NetSdk::getInstance();
    sdk.init();
    sdk.setLogLevel(net_sdk::LogLevel::Info);
    sdk.enableFileLog(true, "app");

    std::cout << "=== TCP Server Example ===" << std::endl;

    net_sdk::TcpServer server;
    server.setEventLoopPool(&sdk.getEventLoopPool());
    server.setLineFrameMode('\n');          // 按行分帧，自动处理粘包/半包
    server.setMaxFrameBytes(64 * 1024);     // 单帧上限，超限连接直接断开（防内存型 DoS）

    // 连接回调触发时 io 已挂载，可以立即写（不用再等消息回调）
    server.setConnectionCallback([&server](int connId) {
        std::cout << "[conn " << connId << "] connected" << std::endl;
        server.send(connId, "WELCOME\n");
    });

    // 按 connId 精确回给来源连接
    server.setMessageCallbackWithConnId(
        [&server](int connId, const std::string& msg) {
            std::cout << "[conn " << connId << "] recv: " << msg << std::endl;
            if (msg == "PING") {
                server.send(connId, "PONG\n");
            } else {
                server.send(connId, "ECHO:" + msg + "\n");
            }
        });

    server.setDisconnectionCallback([](int connId) {
        std::cout << "[conn " << connId << "] closed" << std::endl;
    });
    server.setErrorCallback([](int connId, net_sdk::NetErrorCode code, const std::string& msg) {
        std::cout << "[conn " << connId << "] error(" << static_cast<int>(code) << "): " << msg
                  << std::endl;
    });

    net_sdk::TcpServerConfig config;
    config.host = "0.0.0.0";
    config.port = 12345;
    config.threadNum = 4;          // 4 个 IO worker loop
    config.maxConnections = 2000;  // 超过上限的新连接直接关闭
    config.readTimeoutMs = 60000;

    if (!server.start(config)) {
        std::cout << "Server start failed" << std::endl;
        return 1;
    }
    std::cout << "Server started on port 12345, waiting for connections..." << std::endl;

    std::this_thread::sleep_for(std::chrono::seconds(15));

    // 广播（通知类场景仍可用；点对点应答请用 connId）
    server.broadcast("NOTICE: server will close in 5s\n");
    std::cout << "Connection count: " << server.getConnectionCount() << std::endl;

    // 运行指标：排查/告警用
    const auto s = sdk.getStats();
    std::cout << "stats: accepted=" << s.tcpAccepted
              << " closed=" << s.tcpDisconnected
              << " framesIn=" << s.tcpFramesReceived
              << " bytesIn=" << s.tcpBytesReceived
              << " bytesOut=" << s.tcpBytesSent << std::endl;

    std::this_thread::sleep_for(std::chrono::seconds(5));

    server.stop();
    sdk.shutdown();
    return 0;
}
