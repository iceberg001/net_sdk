// 服务端连接级 API 回归测试：connId 点对点回包、连接回调时序、closeConnection 并发安全、双向帧上限。
// 全部使用本机 loopback，不依赖外网。
#include "test_util.h"
#include <net_sdk/NetSdk.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace net_sdk;

static void waitMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

static bool waitConnected(TcpClient& c, int timeoutMs) {
    for (int i = 0; i < timeoutMs / 10; ++i) {
        if (c.isConnected()) return true;
        waitMs(10);
    }
    return c.isConnected();
}

struct Waiter {
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::string> frames;
    std::vector<NetErrorCode> errs;

    void onFrame(const std::string& f) {
        std::lock_guard<std::mutex> lk(m);
        frames.push_back(f);
        cv.notify_all();
    }
    void onErr(int, NetErrorCode code, const std::string&) {
        std::lock_guard<std::mutex> lk(m);
        errs.push_back(code);
        cv.notify_all();
    }
    bool waitFrames(size_t n, int timeoutMs) {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                           [&] { return frames.size() >= n; });
    }
    bool waitErrs(size_t n, int timeoutMs) {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                           [&] { return errs.size() >= n; });
    }
    size_t errCount() {
        std::lock_guard<std::mutex> lk(m);
        return errs.size();
    }
    size_t frameCount() {
        std::lock_guard<std::mutex> lk(m);
        return frames.size();
    }
    bool hasErr(NetErrorCode c) {
        std::lock_guard<std::mutex> lk(m);
        for (auto e : errs) if (e == c) return true;
        return false;
    }
    bool hasFrame(const std::string& f) {
        std::lock_guard<std::mutex> lk(m);
        for (auto& x : frames) if (x == f) return true;
        return false;
    }
};

int main() {
    NetSdk::getInstance().init(4, 3);
    Logger::getInstance().setConsoleOutput(false);

    // ============ A. connId 点对点回包 + 连接回调时序（回调内即可写） ============
    {
        TcpServer server;
        server.setLineFrameMode('\n');
        server.setMaxFrameBytes(65536);

        std::atomic<int> latestConnId{-1};
        std::atomic<int> welcomeWritten{0};
        std::atomic<int> echoWritten{0};

        // 连接回调里立刻写：修复前 io 尚未 attach，这次写入会丢弃/崩溃。
        server.setConnectionCallback([&server, &latestConnId, &welcomeWritten](int cid) {
            latestConnId.store(cid);
            if (server.send(cid, "welcome\n")) welcomeWritten.fetch_add(1);
        });
        // 消息回调里直接回写给来源连接（修复前只有 broadcast 可用，会串包）。
        server.setMessageCallbackWithConnId(
            [&server, &echoWritten](int cid, const std::string& d) {
                if (server.send(cid, "echo:" + d + "\n")) echoWritten.fetch_add(1);
            });

        TcpServerConfig sc;
        sc.host = "127.0.0.1";
        sc.port = 25711;
        sc.threadNum = 2;
        sc.readTimeoutMs = 60000;
        testutil::check(server.start(sc), "connid: server start");

        std::vector<std::unique_ptr<TcpClient>> clients;
        std::vector<std::unique_ptr<Waiter>> waiters;
        for (int i = 0; i < 4; ++i) {
            auto w = std::make_unique<Waiter>();
            auto c = std::make_unique<TcpClient>();
            c->setLineFrameMode('\n');
            c->setMessageCallback([w = w.get()](const std::string& f) { w->onFrame(f); });
            TcpClientConfig cc;
            cc.host = "127.0.0.1";
            cc.port = 25711;
            cc.autoReconnect = false;
            cc.readTimeoutMs = 60000;
            c->connect(cc);
            clients.push_back(std::move(c));
            waiters.push_back(std::move(w));
        }
        bool allConnected = true;
        for (auto& c : clients) allConnected = waitConnected(*c, 3000) && allConnected;
        testutil::check(allConnected, "connid: 4 clients connected");
        testutil::check(server.getConnectionCount() == 4, "connid: server sees 4 connections");

        for (auto& w : waiters) w->waitFrames(1, 3000);
        bool allWelcome = true;
        for (auto& w : waiters) allWelcome = w->hasFrame("welcome") && allWelcome;
        testutil::check(allWelcome, "connid: welcome written inside connection callback reached every client");

        // 每个客户端发不同负载，服务端按 connId 精确回给来源连接。
        std::vector<std::string> payloads;
        for (int i = 0; i < 4; ++i) payloads.push_back("hello-" + std::to_string(i));

        struct ReqRec {
            std::mutex m;
            std::condition_variable cv;
            int count = 0;
            std::string body;
            NetErrorCode code = NetErrorCode::UnknownError;
            void on(const NetResult& r) {
                std::lock_guard<std::mutex> lk(m);
                body = r.body;
                code = r.code;
                ++count;
                cv.notify_all();
            }
            bool wait(int timeoutMs) {
                std::unique_lock<std::mutex> lk(m);
                return cv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                                   [&] { return count > 0; });
            }
        };
        std::vector<std::unique_ptr<ReqRec>> recs;
        for (int i = 0; i < 4; ++i) recs.push_back(std::make_unique<ReqRec>());

        std::vector<uint64_t> rids;
        for (int i = 0; i < 4; ++i) {
            std::string body = payloads[i];
            rids.push_back(clients[i]->sendRequest(body + "\n", 3000,
                [rec = recs[i].get()](const NetResult& r) { rec->on(r); },
                [body](const std::string& f) { return f == "echo:" + body; }));
        }
        bool allAccept = true;
        for (auto r : rids) allAccept = (r > 0) && allAccept;
        testutil::check(allAccept, "connid: 4 point-to-point requests accepted");

        bool allMatched = true;
        for (int i = 0; i < 4; ++i) {
            const bool got = recs[i]->wait(3000);
            allMatched = got &&
                         recs[i]->code == NetErrorCode::Ok &&
                         recs[i]->body == "echo:" + payloads[i] && allMatched;
        }
        testutil::check(allMatched, "connid: each client received only its own echo (no cross-talk)");

        // 请求通道消费掉的回包不应再进通用 messageCallback（避免同一帧被处理两次）
        bool noDuplicate = true;
        for (auto& w : waiters) {
            if (w->frameCount() != 1 || !w->hasFrame("welcome")) noDuplicate = false;
        }
        testutil::check(noDuplicate,
            "connid: request replies are not re-delivered to setMessageCallback");

        // 其他客户端不能看到别人的回包（broadcast 实现会失败）
        bool noCross = true;
        for (int i = 0; i < 4; ++i) {
            for (int j = 0; j < 4; ++j) {
                if (i == j) continue;
                if (waiters[i]->hasFrame("echo:" + payloads[j])) noCross = false;
            }
        }
        testutil::check(noCross, "connid: no client received another client's echo");
        testutil::check(echoWritten.load() == 4, "connid: server wrote exactly 4 echoes");

        // ---- closeConnection 与持续写入并发：不得 UAF ----
        int victim = latestConnId.load();
        std::atomic<bool> stop{false};
        std::thread flood([&] {
            while (!stop.load()) {
                for (auto& c : clients) c->send("tick\n");
                waitMs(1);
            }
        });
        waitMs(120);
        // 重复关闭同一连接，且与业务写入交叉
        for (int i = 0; i < 20; ++i) server.closeConnection(victim);
        waitMs(120);
        stop.store(true);
        flood.join();
        testutil::check(true, "connid: closeConnection under concurrent writes did not crash");
        waitMs(200);
        testutil::check(server.getConnectionCount() <= 4, "connid: connection map left consistent");

        for (auto& c : clients) c->disconnect();
        waitMs(150);
        server.stop();
    }

    // ============ B. 服务端帧上限：超长帧触发 FrameTooLarge 并关闭连接 ============
    {
        TcpServer server;
        server.setLineFrameMode('\n');
        server.setMaxFrameBytes(1024);
        std::atomic<int> tooLarge{0};
        server.setErrorCallback([&tooLarge](int, NetErrorCode code, const std::string&) {
            if (code == NetErrorCode::FrameTooLarge) tooLarge.fetch_add(1);
        });
        server.setMessageCallback([](const std::string&) {});
        TcpServerConfig sc;
        sc.host = "127.0.0.1";
        sc.port = 25712;
        sc.threadNum = 1;
        testutil::check(server.start(sc), "framelimit: server start (maxFrameBytes=1024)");
        waitMs(100);

        TcpClient client;
        client.setLineFrameMode('\n');
        TcpClientConfig cc;
        cc.host = "127.0.0.1";
        cc.port = 25712;
        cc.autoReconnect = false;
        client.connect(cc);
        testutil::check(waitConnected(client, 3000), "framelimit: client connected");

        // 单行 4096 字节，超过服务端 1024 上限
        std::string big(4096, 'x');
        big += '\n';
        testutil::check(client.send(big), "framelimit: oversized frame sent");
        for (int i = 0; i < 60 && tooLarge.load() == 0; ++i) waitMs(20);
        testutil::check(tooLarge.load() == 1, "framelimit: server reported FrameTooLarge exactly once");
        for (int i = 0; i < 100 && client.isConnected(); ++i) waitMs(10);
        testutil::check(!client.isConnected(), "framelimit: server closed the offending connection");
        testutil::check(server.getConnectionCount() == 0, "framelimit: server map cleaned up");

        // 上限之内的帧仍正常处理
        TcpClient okClient;
        okClient.setLineFrameMode('\n');
        Waiter w;
        okClient.setMessageCallback([&w](const std::string& f) { w.onFrame(f); });
        okClient.connect(cc);
        testutil::check(waitConnected(okClient, 3000), "framelimit: second client connected");
        okClient.send(std::string(512, 'y') + "\n");
        waitMs(200);
        testutil::check(tooLarge.load() == 1, "framelimit: normal frame does not trigger limit");
        okClient.disconnect();
        waitMs(120);
        server.stop();
    }

    // ============ C. 客户端帧上限：服务端回包过大时客户端自我保护 ============
    {
        TcpServer server;
        server.setLineFrameMode('\n');
        std::atomic<int> connId{-1};
        server.setConnectionCallback([&connId](int cid) { connId.store(cid); });
        server.setMessageCallbackWithConnId([&server](int cid, const std::string& d) {
            if (d == "bigreq") server.send(cid, std::string(4096, 'z') + "\n");
        });
        TcpServerConfig sc;
        sc.host = "127.0.0.1";
        sc.port = 25713;
        sc.threadNum = 1;
        testutil::check(server.start(sc), "clientlimit: server start");

        TcpClient client;
        client.setLineFrameMode('\n');
        client.setMaxFrameBytes(1024);
        Waiter w;
        client.setErrorCallback([&w](int cid, NetErrorCode code, const std::string& msg) {
            w.onErr(cid, code, msg);
        });
        TcpClientConfig cc;
        cc.host = "127.0.0.1";
        cc.port = 25713;
        cc.autoReconnect = false;
        client.connect(cc);
        testutil::check(waitConnected(client, 3000), "clientlimit: client connected");
        client.send("bigreq\n");
        testutil::check(w.waitErrs(1, 2000), "clientlimit: error callback fired");
        testutil::check(w.hasErr(NetErrorCode::FrameTooLarge),
            "clientlimit: error code == FrameTooLarge");
        for (int i = 0; i < 100 && client.isConnected(); ++i) waitMs(10);
        testutil::check(!client.isConnected(), "clientlimit: client closed the connection");
        server.stop();
    }

    NetSdk::getInstance().shutdown();
    return testutil::finish("tcp_connid");
}
