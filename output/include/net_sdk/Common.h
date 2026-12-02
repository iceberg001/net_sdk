/**
 * @file Common.h
 * @brief NetSDK 公共类型定义
 *
 * 定义了 NetSDK 所有模块共用的基础类型，包括错误码、请求/响应结构体、
 * 回调函数类型、配置结构体等。这些类型是 SDK 各模块之间通信的基础契约。
 *
 * @author NetSDK Team
 * @version 1.0.0
 * @date 2026-11-18
 */

#pragma once

#include <string>
#include <functional>
#include <memory>
#include <chrono>
#include <atomic>
#include <cstdint>
#include <map>
#include <vector>

namespace net_sdk {

/**
 * @brief 网络错误码枚举
 *
 * 定义了 SDK 中所有可能出现的错误类型，用于在 NetResult 和回调中标识错误原因。
 */
enum class NetErrorCode {
    Ok = 0,                ///< 操作成功
    ConnectFailed = 1,     ///< 连接失败
    SendFailed = 2,        ///< 发送数据失败
    ReceiveFailed = 3,     ///< 接收数据失败
    Timeout = 4,           ///< 操作超时
    InvalidUrl = 5,        ///< URL 格式无效
    InvalidParam = 6,      ///< 参数无效
    DnsResolveFailed = 7,  ///< DNS 解析失败
    SslHandshakeFailed = 8,///< SSL 握手失败
    ConnectionClosed = 9,  ///< 连接已关闭
    CommandTimeout = 10,   ///< 命令请求超时
    CommandFailed = 11,    ///< 命令请求失败
    JsonParseError = 12,   ///< JSON 解析错误
    SqliteError = 13,      ///< SQLite 数据库错误
    Superseded = 14,       ///< 同 key 的更新请求到来，本请求被取代（旧请求立即回调，不再等待网络返回）
    Canceled = 15,         ///< 请求被显式取消
    FrameTooLarge = 16,    ///< 单帧 / 分帧累积缓冲超过上限，连接已主动断开
    HttpStatusError = 17,  ///< HTTP 返回 4xx/5xx（statusCode 与 body 有效）
    QueueFull = 18,        ///< 异步队列 / 在途请求已达上限，请求被背压拒绝
    ProtocolError = 19,    ///< 协议解析失败（响应格式非法、分帧器异常等）
    ConnectTimeout = 20,   ///< 连接建立超时
    UnknownError = 99      ///< 未知错误
};

/**
 * @brief 网络请求结果结构体
 *
 * 用于封装 HTTP 请求或 TCP 操作的返回结果，包含状态码、响应体、头部信息等。
 */
struct NetResult {
    NetErrorCode code = NetErrorCode::Ok;              ///< 错误码
    std::string message;                                ///< 错误或状态描述信息
    int statusCode = 0;                                 ///< HTTP 状态码（仅 HTTP 请求有效）
    std::string body;                                   ///< 响应体内容
    std::map<std::string, std::string> headers;         ///< 响应头部键值对

    bool ok() const { return code == NetErrorCode::Ok; }   ///< 判断是否成功
    operator bool() const { return ok(); }                  ///< 隐式转换为 bool
};

/// HTTP 异步请求回调函数类型
using NetCallback = std::function<void(const NetResult&)>;

/**
 * @brief 宿主回调投递器（v1.3.0 起，解决「回调不在宿主 UI 主线程」的根因）
 *
 * SDK 的异步回调默认由内部线程池 / dispatcher 泵线程执行，并不等于宿主 UI
 * 主线程。宿主通过 setCallbackPoster() 注入一个「把任务投递到指定线程」的函数，
 * SDK 的所有异步结果回调（含 requestAsyncTyped 的模板解析结果）都会经它投递，
 * 业务层因此无需、也不应再自行做二次线程切换。
 *
 * 契约（务必遵守）：
 * - 会被 SDK 的任意工作线程并发调用，实现必须线程安全；
 * - 必须保证 task 最终被执行且仅执行一次，不可静默丢弃
 *   （不要用非线程安全的 WeakPtrFactory / ScopedRunnableMethodFactory）；
 * - 若宿主消息循环尚未就绪，应就地执行 task 兜底，避免回调永久丢失；
 * - 传空函数可取消注入，回到 SDK 默认（dispatcher / 直接调用）行为。
 *
 * 示例（UI 应用）：
 * @code
 *   net_sdk::NetSdk::getInstance().setCallbackPoster([](std::function<void()> task) {
 *       // MessageLoop::PostTask 可从任意线程调用，且 NewRunnableFunction
 *       // 不依赖非线程安全的 WeakPtrFactory。
 *       if (Util::IsInitAsyncMsgLoop() && Util::GetMainThreadLoop())
 *           Util::GetMainThreadLoop()->PostTask(async_task::NewRunnableFunction(std::move(task)));
 *       else
 *           task();
 *   });
 * @endcode
 */
using CallbackPoster = std::function<void(std::function<void()> task)>;

/**
 * @brief HTTP 请求配置结构体
 *
 * 用于配置 HTTP 请求的各项参数，包括 URL、方法、头部、超时等。
 */
struct HttpRequestConfig {
    std::string url;                            ///< 请求 URL
    std::string method = "GET";                 ///< HTTP 方法（GET/POST/PUT/DELETE 等）
    std::map<std::string, std::string> headers; ///< 请求头部键值对
    std::string body;                           ///< 请求体内容
    int timeoutMs = 30000;                      ///< 超时时间（毫秒）
    bool followRedirect = true;                 ///< 是否自动跟随重定向
    int maxResponseBytes = 0;                   ///< 响应体上限（字节，0 = 不限；超限返回 FrameTooLarge）

    /// 网络层失败（连接失败 / DNS / 超时 / 连接被重置）自动重试次数，0 = 不重试。
    /// 仅对幂等方法（GET / HEAD / OPTIONS / PUT / DELETE）生效；HTTP 4xx/5xx 不重试。
    int retryCount = 0;
    /// 首次重试退避（毫秒），之后按 2 倍指数递增，上限 5000ms。
    int retryBackoffMs = 200;

    // ---- 以下字段已废弃：SSL 校验是进程级全局配置，请使用
    // HttpClient::configureSsl(verify, caFile, caPath)，单请求粒度不支持。保留仅为兼容旧代码。
    [[deprecated("per-request SSL switch is not supported; use HttpClient::configureSsl()")]]
    bool verifySsl = true;
    [[deprecated("per-request CA path is not supported; use HttpClient::configureSsl()")]]
    std::string caPath;
    [[deprecated("client certificate (mTLS) is not supported yet")]]
    std::string certPath;
    [[deprecated("client certificate (mTLS) is not supported yet")]]
    std::string keyPath;
    [[deprecated("maxRedirect is not configurable; libhv uses its internal limit")]]
    int maxRedirect = 5;
};

/**
 * @brief TCP 客户端配置结构体
 *
 * 用于配置 TCP 客户端连接参数，包括主机、端口、超时、心跳、自动重连等。
 */
struct TcpClientConfig {
    std::string host;                    ///< 目标主机地址
    int port = 0;                        ///< 目标端口
    int connectTimeoutMs = 10000;        ///< 连接超时时间（毫秒）
    int readTimeoutMs = 30000;           ///< 读空闲超时（毫秒）；0 = 不启用；建议大于 sendRequest 的 timeoutMs
    int writeTimeoutMs = 30000;          ///< 写超时（毫秒，0 表示不启用）
    bool keepAlive = true;               ///< 保留字段：长连接（当前实现始终为长连接）
    bool autoReconnect = false;          ///< 是否启用自动重连（首次连接失败同样会重试）
    int reconnectIntervalMs = 3000;      ///< 重连基准间隔（毫秒），实际按指数退避 + 抖动
    int reconnectMaxIntervalMs = 30000;  ///< 单次重连最大间隔上限（毫秒）
    int heartbeatIntervalMs = 0;         ///< 心跳间隔时间（毫秒，0 表示不发送心跳）
    int heartbeatTimeoutMs = 0;          ///< 心跳判活超时（毫秒，0 = 自动取 3 倍间隔；超时视为链路已死）
    int maxRetryCount = 3;               ///< 最大连续重连次数（0 表示不限制；连接成功后清零）
    int maxPendingRequests = 256;        ///< 在途请求上限（背压）；达到上限时 sendRequest 返回 0
    int maxQueuedSends = 256;            ///< 连接建立前可排队的原始发送帧数上限
    int maxFrameBytes = 8 * 1024 * 1024; ///< 单帧最大字节数（0 = 不限）；超限断开连接，防内存型 DoS
};

/**
 * @brief TCP 服务端配置结构体
 *
 * 用于配置 TCP 服务端监听参数，包括监听地址、端口、线程数等。
 */
struct TcpServerConfig {
    std::string host = "0.0.0.0";        ///< 监听地址
    int port = 0;                        ///< 监听端口
    int threadNum = 1;                   ///< IO 工作线程数（1 = acceptor 独占单 loop；>1 启用多 worker loop 并发）
    int readTimeoutMs = 60000;           ///< 读空闲超时（毫秒，0 表示不启用）
    bool enableHeartbeat = false;        ///< 是否用心跳周期作为读空闲检测周期
    int heartbeatIntervalMs = 30;        ///< 心跳间隔时间（秒，enableHeartbeat=true 时覆盖 readTimeoutMs）
    int maxFrameBytes = 8 * 1024 * 1024; ///< 单帧最大字节数（0 = 不限）；超限断开该连接
    int maxConnections = 0;              ///< 最大并发连接数（0 = 不限）；超限的新连接直接关闭
};

/// TCP 消息接收回调函数类型（原始流式通道）
using TcpMessageCallback = std::function<void(const std::string& data)>;
/**
 * @brief 带连接 ID 的服务端消息回调
 *
 * 服务端一条消息必须知道来自哪个连接，否则无法点对点应答。
 * 设置该回调后优先级高于 TcpMessageCallback（后者仅用于"只做广播/统计"的旧用法）。
 */
using TcpServerMessageCallback = std::function<void(int connId, const std::string& data)>;
/// TCP 连接状态变化回调函数类型（connId > 0 表示连接，connId < 0 表示断开）
using TcpConnectionCallback = std::function<void(int connId)>;
/// TCP 错误回调函数类型
using TcpErrorCallback = std::function<void(int connId, NetErrorCode code, const std::string& msg)>;

/**
 * @brief TCP 请求级响应回调
 *
 * 由 sendRequest()/sendRequestLatest() 使用，在事件循环线程执行；
 * 如需更新 UI 请通过 MainThreadDispatcher 切换。
 * - code == Ok           : body 为匹配到的回包数据
 * - code == Timeout      : 请求级 watchdog 超时，迟到回包会被丢弃
 * - code == Superseded   : 同 key 的更新请求到来，本请求被取代
 * - code == Canceled     : 被 cancelRequest()/cancelAllRequests() 取消
 * - code == ConnectionClosed : 连接在回包前断开
 */
using TcpResponseCallback = std::function<void(const NetResult&)>;

/**
 * @brief 可选的响应匹配器
 *
 * TCP 是流式协议，SDK 默认按 FIFO（先发先收）把收到的帧配给最早的在途请求。
 * 若业务协议带请求 ID / 序列号，可提供 matcher 精确匹配：
 * 收到一帧时按请求发起顺序调用各 matcher，首个返回 true 的请求获得该帧。
 * 为空（默认）时该请求走 FIFO 配对。
 */
using TcpResponseMatcher = std::function<bool(const std::string& frame)>;

/**
 * @brief TCP 帧解码器（解决粘包 / 半包）
 *
 * TCP 是字节流，一次 read 可能包含多个业务帧，也可能只包含半个帧。
 * 未设置解码器时，SDK 默认把每次 read 的数据当作一帧。
 *
 * 解码器契约：
 * - 从累积接收缓冲 buffer 中尝试解析出一帧；
 * - 成功：把该帧写入 frame，从 buffer 中移除已消费字节，返回 true
 *   （SDK 会循环调用，直到返回 false）；
 * - 数据不足：保持 buffer 不变，返回 false。
 *
 * 可直接用 TcpClient::setLineFrameMode() / TcpServer::setLineFrameMode()
 * 启用按分隔符分帧，无需自己实现。
 */
using TcpFrameDecoder = std::function<bool(std::string& buffer, std::string& frame)>;

/**
 * @brief 通用命令请求配置结构体
 *
 * 用于配置基于 cmd/cmdId 的通用命令请求，支持超时、请求 ID 等参数。
 * 适用于业务层通过统一接口发送不同类型的命令请求。
 */
struct CommandConfig {
    int cmdId = 0;                       ///< 命令 ID（业务自定义）
    std::string cmd;                     ///< 命令名称
    int timeoutMs = 30000;               ///< 超时时间（毫秒）
    std::string requestId;               ///< 请求唯一标识（自动生成）
    std::map<std::string, std::string> params; ///< 请求参数键值对
    std::string body;                    ///< 请求体内容（JSON 格式）

    CommandConfig() = default;
    CommandConfig(int id, const std::string& c) : cmdId(id), cmd(c) {}
};

/**
 * @brief 通用命令请求结果结构体
 *
 * 封装命令请求的响应数据，包含请求 ID、命令 ID、业务码、原始数据等。
 */
struct CommandResult {
    std::string requestId;               ///< 请求唯一标识
    int cmdId = 0;                       ///< 命令 ID
    int code = 0;                        ///< 业务返回码（0 表示成功）
    std::string message;                 ///< 业务返回消息
    std::string rawData;                 ///< 原始响应数据（JSON 格式字符串）

    bool ok() const { return code == 0; }    ///< 判断是否成功
    operator bool() const { return ok(); }    ///< 隐式转换为 bool
};

/// 命令请求回调函数类型（回调在主线程执行）
using CommandCallback = std::function<void(const CommandResult&)>;

/**
 * @brief 文件下载配置结构体
 *
 * 用于配置异步文件下载请求，包括下载地址、保存目录、文件名等。
 */
struct DownloadConfig {
    std::string url;                    ///< 下载地址
    std::string downloadDir;            ///< 下载保存目录（目录不存在时自动创建）
    std::string filename;               ///< 保存文件名（为空时从 URL 自动提取）
    int timeoutMs = 0;                  ///< 超时时间（毫秒，0 表示使用默认值）
    bool overwrite = true;              ///< 是否覆盖已存在的文件
    std::map<std::string, std::string> headers; ///< 自定义请求头部
};

/**
 * @brief 文件下载结果结构体
 *
 * 封装异步下载的结果信息，包括下载状态、文件路径、文件大小等。
 */
struct DownloadResult {
    NetErrorCode code = NetErrorCode::Ok;  ///< 错误码
    std::string message;                    ///< 状态描述信息
    std::string url;                        ///< 下载地址
    std::string filePath;                   ///< 最终保存的完整文件路径
    int64_t totalBytes = 0;                 ///< 文件总字节数（-1 表示未知）
    int64_t downloadedBytes = 0;            ///< 已下载字节数

    bool ok() const { return code == NetErrorCode::Ok; }  ///< 判断是否成功
    operator bool() const { return ok(); }                 ///< 隐式转换为 bool
};

/// 文件下载完成回调函数类型（回调在主线程执行）
using DownloadCallback = std::function<void(const DownloadResult&)>;

/// 文件下载进度回调函数类型（回调在主线程执行，频率约每秒一次）
using DownloadProgressCallback = std::function<void(int64_t downloadedBytes, int64_t totalBytes)>;

} // namespace net_sdk