# net_sdk

面向生产环境的 **C++17 网络 SDK**，底层基于 [libhv](https://github.com/ithewei/libhv) + OpenSSL。
设计目标是「业务只传参数、拿结果」：异步、并发、超时、重试、退避、背压、JSON 解析、日志、线程切换、运行指标全部由 SDK 底层完成，异步回调可直接落到宿主 UI 主线程。

当前版本：**1.4.0**（生产可用基线，详见 `CHANGELOG.md`）。

## 能力一览

| 模块 | 能力 |
| --- | --- |
| `HttpClient` | 同步/异步请求、强类型解析、同 key 覆盖、流式下载（真·分块落盘）、可取消、watchdog 超时、错误码细化、幂等重试 + 指数退避、在途上限背压、默认 HTTPS 证书校验 |
| `TcpClient` | 自动重连（指数退避 + 抖动）、连接中发送排队、请求/响应配对、同 key 覆盖、心跳与入站静默判活、帧上限、在途上限背压 |
| `TcpServer` | 多 IO worker、连接级回调（`connId`）、连接回调内即可写、安全 `closeConnection`、连接数上限、帧上限、广播 |
| `CommandRequest` | 命令级超时、取消必须回调、状态共享（析构安全）、线程池背压 |
| `ThreadPool` | 有界队列 + 拒绝计数、`submitVoid` 返回 `bool`（不抛异常） |
| `EventLoopPool` | 可重复 start/stop、并发安全 |
| `Logger` | 异步批量写盘、有界队列 + 丢弃计数、按大小轮转、线程标识 |
| `NetStats` | 进程级指标：连接/帧/字节/HTTP 失败/超时/下载量/背压拒绝 |
| 其他 | `SignalSlot`、`JsonHelper`、`SqliteHelper`、`MainThreadDispatcher` |

## 构建

```bash
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DNET_SDK_BUILD_EXAMPLES=OFF
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

关键选项：

| 选项 | 说明 |
| --- | --- |
| `NET_SDK_BUILD_SHARED` | 默认 OFF。Windows 下共享库 + 静态 CRT 跨 DLL 传 STL 对象会破坏堆，生产请用静态库 |
| `NET_SDK_CRT_DYNAMIC` | ON 时改用 `/MD`，供以 `/MD` 编译的宿主工程使用（需同时换 `/MD` 版 libhv） |
| `NET_SDK_WITH_SSL` | 默认 ON（HTTPS 支持） |
| `NET_SDK_BUILD_TESTS` | 默认 ON，13 套回归测试，全部走本机 loopback，不依赖外网 |
| `NET_SDK_SANITIZE` | 开启 AddressSanitizer 跑测试：必须同时 `-DNET_SDK_CRT_DYNAMIC=ON` 且 `-DNET_SDK_LIBHV_LIB_DIR=thirdparty/libhv/lib_md`（仓库已带 /MD 版 libhv），仅开发/CI 使用 |

产物：`output/lib/static/<Config>/net_sdk.lib`（/MD 构建为 `output/lib/static_md/`）+ `output/include`；`cmake --install build --prefix install` 可刷新 `install/` 自包含发布树（`find_package(NetSdk)` 可直接消费）。

### ASAN 流水线

```bash
cmake -S . -B build-asan -G "Visual Studio 17 2022" -A x64 \
  -DNET_SDK_CRT_DYNAMIC=ON \
  -DNET_SDK_LIBHV_LIB_DIR=thirdparty/libhv/lib_md \
  -DNET_SDK_SANITIZE=ON \
  -DNET_SDK_BUILD_EXAMPLES=OFF
cmake --build build-asan --config Release
ctest --test-dir build-asan -C Release --output-on-failure
```

说明：随库发布的 libhv 是预编译静态库（未插桩），MSVC ASAN 的 STL 注解会与它产生 `LNK2038 annotate_*`，
因此 CMake 在 ASAN 模式下统一加了 `_DISABLE_STRING_ANNOTATION/_DISABLE_VECTOR_ANNOTATION`；
结果是**SDK 自身代码的堆/栈/越界/UAF 全部受检**，libhv 内部访问不受检。测试程序需要的
`clang_rt.asan_dynamic-x86_64.dll` 由 CMake 自动拷贝到 exe 同目录。

## 快速上手

### HTTP：异步 + 强类型 + 回主线程

```cpp
#include "net_sdk/NetSdk.h"

net_sdk::NetSdk::getInstance().init();               // 默认 4 工作线程 + 2 事件循环
// UI 应用注入主线程投递函数后，下面所有回调都在 UI 线程执行
net_sdk::NetSdk::getInstance().setCallbackPoster([](std::function<void()> t) {
    PostToMyUiThread(std::move(t));
});

net_sdk::HttpRequestConfig cfg;
cfg.url = "https://api.example.com/login";
cfg.method = "POST";
cfg.body = R"({"user":"icebergwang"})";
cfg.timeoutMs = 8000;

net_sdk::NetSdk::getInstance().getHttpClient().requestAsyncTyped<LoginRsp>(
    cfg,
    [](const net_sdk::NetResult& r, LoginRsp& out) { ParseInto(r, out); },   // 工作线程解析
    [](const LoginRsp& rsp) { OnLoginRsp(rsp); },                            // 主线程回调
    "login");                                                                // 同 key 覆盖旧请求
```

### 流式下载（可取消、可看进度）

```cpp
net_sdk::DownloadConfig dc;
dc.url = "https://cdn.example.com/pkg.zip";
dc.downloadDir = "D:/downloads";
dc.filename = "pkg.zip";
uint64_t id = http.downloadAsync(dc,
    [](const net_sdk::DownloadResult& r) { /* Ok / Canceled / Timeout ... */ },
    [](int64_t done, int64_t total) { UpdateProgressBar(done, total); });
http.cancel(id);   // 生效：清理半成品文件后再回调 Canceled
```

### TCP 服务端：连接级点对点回包

```cpp
net_sdk::TcpServer server;
server.setLineFrameMode('\n');
server.setMaxFrameBytes(64 * 1024);              // 超限即断开，防内存型 DoS
server.setConnectionCallback([&](int connId) {
    server.send(connId, "welcome\n");            // 回调触发时连接已可写
});
server.setMessageCallbackWithConnId([&](int connId, const std::string& msg) {
    server.send(connId, "echo:" + msg + "\n");   // 精确回给来源连接，不再是 broadcast
});

net_sdk::TcpServerConfig sc;
sc.host = "0.0.0.0"; sc.port = 9000; sc.threadNum = 4; sc.maxConnections = 2000;
server.start(sc);
```

### TCP 客户端：请求/响应 + 断线重连

```cpp
net_sdk::TcpClient client;
client.setLineFrameMode('\n');
client.setMaxFrameBytes(8 * 1024 * 1024);

net_sdk::TcpClientConfig cc;
cc.host = "127.0.0.1"; cc.port = 9000;
cc.autoReconnect = true;              // 指数退避 + 抖动，首次连接失败同样重连
cc.maxQueuedSends = 256;              // 连接建立前 send() 先排队，连上后按序刷出
client.connect(cc);

client.sendRequest("PING\n", 3000,
    [](const net_sdk::NetResult& r) { /* Ok / Timeout / ConnectionClosed */ },
    [](const std::string& frame) { return frame == "PONG"; });
```

### 运行指标

```cpp
auto s = net_sdk::NetSdk::getInstance().getStats();
// s.tcpAccepted / tcpFrames / tcpBytesSent / httpFailed / httpTimeouts / downloads / rejected ...
net_sdk::NetSdk::getInstance().resetStats();   // 压测前清零
```

## 线程模型与约定

- `init(threads, loops)`：`threads` 个工作线程执行 HTTP/命令/下载等阻塞任务，`loops` 个事件循环线程承载 TCP。
- TCP 回调在事件循环线程执行，**不要在回调里做阻塞操作**；需要 UI 更新请经 `setCallbackPoster` 投递。
- 所有公开 API 线程安全；`send`/`closeConnection` 等可跨线程调用。
- 错误统一走 `NetErrorCode`：`Timeout`、`ConnectFailed`、`ConnectionClosed`、`FrameTooLarge`、`HttpStatusError`、`QueueFull`、`Canceled`、`Superseded` 等，不再一律归为模糊错误。
- 收包通道边界：`sendRequest()` 的回包只进请求回调，**不再重复进入** `setMessageCallback()`；后者只收到服务端主动推送（如 `WELCOME`）和普通 `send()` 的响应。服务端侧 `setMessageCallbackWithConnId()` 不受影响。
- 背压语义：超过 `maxPendingRequests` / `maxQueuedSends` / 线程池队列上限时**立即失败**（`QueueFull`），绝不无限堆积。

## 生产注意事项

1. HTTPS 默认开启证书校验；仅在自签内网环境才 `configureSsl(false)`，此时会打印 SECURITY 告警。
2. 帧上限（`maxFrameBytes`）与连接上限（`maxConnections`）请按业务实际设定，不要依赖默认值。
3. 静态库 + 静态 CRT 是唯一安全的生产配置（Windows）。
4. 异步日志建议开启 `setAsyncFileOutput(true)`，关注 `getDroppedLogCount()`。
5. 上线前建议以 `NET_SDK_SANITIZE=ON` 跑一遍全量 CTest。

## 目录结构

```
include/net_sdk/   公共头（含 json.hpp、NetStats.h）
src/               SDK 实现
tests/             回归测试（loopback，不依赖外网）
examples/          示例程序
thirdparty/        libhv / OpenSSL / sqlite
cmake/             find_package(NetSdk) 配置模板
install/           自包含发布树（cmake --install 生成）
```
