// =====================================================================================
// net_http.h — WinHTTP 薄封装（明文通用设施，docs/pay.md §3.1 白名单）
// =====================================================================================
//
// 边界声明（docs/pay.md §3.1）：
//   * 本模块是纯传输设施（updater / crash_report / 未来的 pay_channel 使用），
//     不解读任何响应内容语义，不含任何金额/资格判定逻辑。
//   * 全部为【同步阻塞】API：仅允许在 worker 线程调用，主线程（渲染线程）禁用！
//     （付费/更新场景轮询足够，不实现异步。）
//   * 零第三方依赖：仅 winhttp.dll（系统 DLL，/MT 静态 CRT 兼容，无 CRT 冲突）。
//   * UA 固定 fcc/<FCC_VERSION_STR>；支持 http/https；超时可配（默认 15s）。
// =====================================================================================
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include <utility>

namespace net {

// HTTP 请求头键值对（UTF-8；Content-Length 由实现自动设置，无需传入）
using HttpHeaders = std::vector<std::pair<std::string, std::string>>;

// 请求结果。status=HTTP 状态码；err=失败 WinHTTP/Win32 错误码（0=传输层成功）。
// body 为响应体（downloadToFile 场景为空）。
struct HttpResult {
    uint32_t status = 0;   // 200/404/... ；传输层失败时为 0
    uint32_t err = 0;      // GetLastError()；0 = 传输层成功
    std::string body;      // 响应体（原始字节）

    // 传输成功且 HTTP 2xx
    bool ok() const { return err == 0 && status >= 200 && status < 300; }
};

// 默认超时：解析 5s / 连接 5s / 发送 10s / 接收 15s（毫秒）
constexpr uint32_t kDefaultTimeoutMs = 15000;

// 系统(浏览器/WinINET)代理是否已配置 — 首次调用探测并缓存。
// true 时调用方可依次尝试 [默认(走代理), noProxy(直连)] 两种情况(#10650)。
bool systemProxyConfigured();

// GET 请求。url 形如 https://host/path?query（http 也支持）。
// cancel 非空时在请求前与每个接收分块间检查，置位即中止
// （err=ERROR_CANCELLED；供大文件下载的即时取消）。
// noProxy=true 绕过系统代理直连(搜索类请求避免代理出口被降级)。
// onProgress(可选): 每接收一块调用 (已收字节, 总字节; Content-Length 缺失
// 或 chunked 时 total=0)。调用线程=本函数调用线程(worker)。
// connectIp 非空时(#13830)：TCP 直连该 IP 字面量（WinHttpConnect 用 IP，
// 绕过域名解析/DNS 污染），URL 的 host 段仅用于请求路径；HTTPS 下证书
// 仅忽略 CN/SAN 与主机名不匹配（证书链仍完整校验，自签/中间人仍被拒）。
// 注意 Host 头由 IP 生成，调用方需在 headers 自带 {"Host", 域名} 覆盖。
HttpResult get(const std::string& url,
               const HttpHeaders& headers = {},
               uint32_t timeoutMs = kDefaultTimeoutMs,
               const std::atomic<bool>* cancel = nullptr,
               bool noProxy = false,
               const std::function<void(uint64_t, uint64_t)>& onProgress = {},
               const char* connectIp = nullptr);

// POST 请求（body 原始字节；Content-Type 等由 headers 传入，缺省 application/json）。
HttpResult post(const std::string& url,
                const std::string& body,
                const HttpHeaders& headers = {},
                uint32_t timeoutMs = kDefaultTimeoutMs);

// 流式 POST(SSE等): 每收到一个分块调用 onData(可多次); onData返回false=中止
// (err=ERROR_CANCELLED)。noProxy=true 绕过系统代理直连(本地/LAN服务, 避免
// Clash等代理劫持localhost)。仍为同步阻塞API: 仅 worker 线程调用。
HttpResult postStream(const std::string& url,
                      const std::string& body,
                      const HttpHeaders& headers,
                      uint32_t timeoutMs,
                      const std::atomic<bool>* cancel,
                      bool noProxy,
                      const std::function<bool(const char* data, size_t len)>& onData);

// 下载到文件（分块写盘；成功返回 true）。失败时可能留下部分文件，由调用方清理。
// onProgress(可选): 每接收一块调用 (已收字节, 总字节; Content-Length 缺失
// 或 chunked 时 total=0)。调用线程=本函数调用线程(worker)。
// cancel(可选,#10359): 非空时每个接收分块间检查, 置位即中止(返回 false,
// 与传输失败不可区分 — 调用方自查 cancel 定性)。10s 无进展的停滞取消由
// 调用方在 onProgress 回调侧计时置位 *cancel。
bool downloadToFile(const std::string& url,
                    const std::wstring& destPath,
                    uint32_t timeoutMs = kDefaultTimeoutMs,
                    const std::function<void(uint64_t, uint64_t)>& onProgress = {},
                    const std::atomic<bool>* cancel = nullptr);

} // namespace net
