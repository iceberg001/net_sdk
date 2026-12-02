// TCP 客户端示例：请求/响应配对、断线重连（指数退避）、连接中发送排队、帧上限。
#include "net_sdk/NetSdk.h"
#include <chrono>
#include <iostream>
#include <thread>

static bool waitConnected(net_sdk::TcpClient& c, int timeoutMs) {
    for (int i = 0; i < timeoutMs / 20; ++i) {
        if (c.isConnected()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return c.isConnected();
}

int main() {
    auto& sdk = net_sdk::NetSdk::getInstance();
    sdk.init();
    sdk.setLogLevel(net_sdk::LogLevel::Info);
    sdk.enableFileLog(true, "app");

    std::cout << "=== TCP Client Example ===" << std::endl;

    {
        // client 必须在 sdk.shutdown() 之前析构：析构会向绑定的 loop 投递清理事件。
        net_sdk::TcpClient client;
        client.setEventLoopPool(&sdk.getEventLoopPool());
        client.setLineFrameMode('\n');
        client.setMaxFrameBytes(1024 * 1024);

        // 只收到「未与 sendRequest 配对消费」的帧：服务端主动推送（如 WELCOME）
        // 和普通 send() 的业务回显都会走这里。
        client.setMessageCallback([](const std::string& data) {
            std::cout << "messageCallback: " << data << std::endl;
        });
        client.setConnectionCallback([](int connId) {
            std::cout << (connId > 0 ? "Connected, connId=" : "Disconnected, connId=")
                      << connId << std::endl;
        });
        client.setErrorCallback([](int connId, net_sdk::NetErrorCode code, const std::string& msg) {
            std::cout << "Error(" << static_cast<int>(code) << ") connId=" << connId
                      << ": " << msg << std::endl;
        });

        net_sdk::TcpClientConfig config;
        config.host = "127.0.0.1";
        config.port = 12345;
        config.autoReconnect = true;          // 首次连接失败也会重连
        config.reconnectIntervalMs = 1000;    // 退避起点
        config.reconnectMaxIntervalMs = 10000; // 退避上限（含 ±10% 抖动）
        config.heartbeatIntervalMs = 5000;    // 心跳发送
        config.heartbeatTimeoutMs = 15000;    // 入站静默超过该值判定链路失效
        config.maxQueuedSends = 64;           // 连接建立中 send() 先排队，连上按序刷出
        config.connectTimeoutMs = 5000;
        config.readTimeoutMs = 60000;
        config.writeTimeoutMs = 60000;

        if (!client.connect(config)) {
            std::cout << "connect() rejected" << std::endl;
            return 1;
        }
        if (!waitConnected(client, 5000)) {
            std::cout << "not connected yet, will keep reconnecting in background" << std::endl;
        } else {
            // 请求/响应配对：matcher 只认自己的回包，超时/取消各自独立
            const uint64_t id = client.sendRequest(
                "PING\n", 3000,
                [](const net_sdk::NetResult& r) {
                    if (r.ok()) {
                        std::cout << "PONG received: " << r.body << std::endl;
                    } else {
                        std::cout << "request failed, code=" << static_cast<int>(r.code)
                                  << " msg=" << r.message << std::endl;
                    }
                },
                [](const std::string& frame) { return frame == "PONG"; });
            std::cout << "sendRequest id=" << id << std::endl;

            // 普通单向发送（不需要回包时）
            client.send("hello from client\n");
            std::this_thread::sleep_for(std::chrono::seconds(3));
        }

        client.disconnect();
    }   // client 析构，loop 仍有效

    const auto s = sdk.getStats();
    std::cout << "stats: accepted=" << s.tcpAccepted << " closed=" << s.tcpDisconnected
              << " framesOut=" << s.tcpFrames << " bytesOut=" << s.tcpBytesSent
              << " rejected=" << s.rejected << std::endl;

    sdk.shutdown();
    return 0;
}
