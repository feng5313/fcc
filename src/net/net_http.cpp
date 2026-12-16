// =====================================================================================
// net_http.cpp — WinHTTP 薄封装实现（明文通用设施）
// =====================================================================================
// 实现说明：
//   * 同步 WinHTTP：Open→CrackUrl→Connect→OpenRequest→Send→Receive→Read 循环。
//   * 超时通过 WinHttpSetTimeouts 一次设置（resolve/connect/send/receive）。
//   * UA = "fcc/<FCC_VERSION_STR>"（GitHub API 要求带 UA；更新检查同）。
//   * 不解读任何响应内容语义 —— 只搬运字节。
//   * 同步调用仅限 worker 线程，主线程（渲染线程）禁用（阻塞会卡帧）。
// =====================================================================================
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <winhttp.h>
#include <ws2tcpip.h>

#include <cstring>
#include <functional>

#include "net_http.h"
#include "../fcc_version.h"
#include "../log.h"   // downloadToFile 失败诊断 LOGW（stage/worker 日志文件）

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "ws2_32.lib")

namespace net {

// ---- 内部: WSAStartup(供getaddrinfo; 进程级一次) ----
static void ensureWSA() {
    static WSADATA wsa = {};
    static bool init = [] {
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    (void)init;
}

// ---- 内部: 主机名强制IPv4解析并重写URL(连接失败重试用) ----
// 场景: 内网主机名(如LLM服务"epyc")仅经LLMNR解析为链路本地IPv6
// (fe80::%scope), WinHttp直连易失败(12029); 强制AF_INET解析出IPv4后
// 重写host再连(curl的happy-eyeballs等价行为)。
static std::string rewriteUrlIpv4(const std::string& url) {
    ensureWSA();
    // 取host段: scheme://[user@]host[:port]/path
    size_t p = url.find("://");
    if (p == std::string::npos) return url;
    size_t hs = p + 3;
    size_t he = url.find('/', hs);
    if (he == std::string::npos) he = url.size();
    std::string hostport = url.substr(hs, he - hs);
    // 去userinfo
    size_t at = hostport.rfind('@');
    std::string userinfo;
    if (at != std::string::npos) {
        userinfo = hostport.substr(0, at + 1);
        hostport = hostport.substr(at + 1);
    }
    if (!hostport.empty() && hostport[0] == '[') return url;   // 已是IPv6字面量
    std::string host, port;
    size_t c = hostport.rfind(':');
    if (c != std::string::npos) {
        host = hostport.substr(0, c);
        port = hostport.substr(c + 1);
    } else {
        host = hostport;
    }
    if (host.empty()) return url;
    // 已是IPv4/数字host则不重写
    bool numeric = true;
    for (char ch : host)
        if (!((ch >= '0' && ch <= '9') || ch == '.')) { numeric = false; break; }
    if (numeric) return url;

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res)
        return url;
    char ip[64] = {};
    sockaddr_in* sa = (sockaddr_in*)res->ai_addr;
    if (sa->sin_family == AF_INET)
        inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof(ip));
    freeaddrinfo(res);
    if (!ip[0]) return url;
    std::string rebuilt = url.substr(0, hs) + userinfo + ip;
    if (!port.empty()) rebuilt += ":" + port;
    rebuilt += url.substr(he);
    return rebuilt;
}

// 连接类失败(可IPv4重试): 12029 CANNOT_CONNECT / 12007 NAME_NOT_RESOLVED
static bool isConnectClassError(uint32_t err) {
    return err == 12029 || err == 12007;
}

// ---- 内部：窄字符串(UTF-8) → 宽字符串 ----
static std::wstring toWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (len <= 0) return std::wstring();
    std::wstring w(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], len);
    return w;
}

// ---- 内部：读响应体（ReceiveResponse 之后调用，循环直到 EOF） ----// cancel 非空时每个分块间检查，置位即中止（err=ERROR_CANCELLED）。
// onProgress 非空时每接收一块回调 (已收字节, 总字节)。
static bool readBody(HINTERNET hRequest, std::string& out,
                     const std::atomic<bool>* cancel, uint64_t total = 0,
                     const std::function<void(uint64_t, uint64_t)>& onProgress =
                         {}) {
    out.clear();
    for (;;) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            SetLastError(ERROR_CANCELLED);
            return false;
        }
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hRequest, &avail)) return false;
        if (avail == 0) return true;  // EOF
        if (out.size() + avail > 512u * 1024 * 1024) return false;  // 512MB 防失控
        size_t old = out.size();
        out.resize(old + avail);
        DWORD read = 0;
        if (!WinHttpReadData(hRequest, &out[old], avail, &read)) return false;
        out.resize(old + read);
        if (onProgress) onProgress((uint64_t)out.size(), total);
        if (read == 0) return true;
    }
}

// ---- 内部：追加请求头（Content-Type 等） ----
static void addHeaders(HINTERNET hRequest, const HttpHeaders& headers) {
    for (const auto& kv : headers) {
        if (kv.first.empty()) continue;
        std::wstring line = toWide(kv.first) + L": " + toWide(kv.second) + L"\r\n";
        WinHttpAddRequestHeaders(hRequest, line.c_str(), (DWORD)-1,
                                 WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    }
}

// ---- 进程级 session 复用（refine3 项18a）: 每请求 WinHttpOpen→双单例 ----
// hSession 多线程并发用于 WinHttpConnect 安全(每请求独立 request handle);
// 按代理模式分两个单例(NO_PROXY=本地/LAN直连, DEFAULT_PROXY=系统代理)。
// 超时为 per-request 差异参数, 移至 hRequest 级设置(session 级会互相覆盖)。
static wchar_t* uaWide() {
    static wchar_t ua[64];
    static bool init = [] { swprintf_s(ua, L"fcc/%hs", FCC_VERSION_STR); return true; }();
    (void)init;
    return ua;
}
static HINTERNET sharedSession(bool noProxy) {
    static HINTERNET s_noProxy = WinHttpOpen(uaWide(), WINHTTP_ACCESS_TYPE_NO_PROXY,
                                             WINHTTP_NO_PROXY_NAME,
                                             WINHTTP_NO_PROXY_BYPASS, 0);
    static HINTERNET s_defProxy = WinHttpOpen(uaWide(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                              WINHTTP_NO_PROXY_NAME,
                                              WINHTTP_NO_PROXY_BYPASS, 0);
    return noProxy ? s_noProxy : s_defProxy;
}

// ---- 内部：一次同步请求（GET/POST 通用；body 为空 = GET） ----
// connectIp 非空时：WinHttpConnect 直连该 IP（Host 头由调用方覆盖、
// HTTPS 忽略证书 CN 不匹配 — 见 net_http.h get() 注释）。
static HttpResult requestOnce(const std::string& method, const std::string& url,
                               const std::string& body, const HttpHeaders& headers,
                               uint32_t timeoutMs,
                               const std::atomic<bool>* cancel = nullptr,
                               bool noProxy = false,
                               const std::function<void(uint64_t, uint64_t)>&
                                   onProgress = {},
                               const char* connectIp = nullptr) {
    HttpResult rv;

    if (cancel && cancel->load(std::memory_order_relaxed)) {
        rv.err = ERROR_CANCELLED;
        return rv;
    }

    // UA: fcc/<ver>; session 进程级复用(项18a), 不再每请求 Open/Close
    HINTERNET hSession = sharedSession(noProxy);
    if (!hSession) { rv.err = GetLastError(); return rv; }

    std::wstring wurl = toWide(url);
    URL_COMPONENTSW uc = {};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {}, path[2048] = {}, extra[2048] = {};
    uc.lpszHostName = host;   uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;    uc.dwUrlPathLength = 2048;
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 2048;   // ?query（并入 UrlPath）
    if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0, &uc)) {
        rv.err = GetLastError();
        return rv;
    }
    std::wstring fullPath = path;
    if (uc.dwExtraInfoLength > 0) fullPath += extra;
    if (fullPath.empty()) fullPath = L"/";

    // connectIp 非空：直连 IP（URL host 段仅决定路径/端口；Host 头由调用方覆盖）
    std::wstring ipHostW;
    if (connectIp) ipHostW = toWide(connectIp);
    const wchar_t* connectHost = connectIp ? ipHostW.c_str() : host;
    HINTERNET hConnect = WinHttpConnect(hSession, connectHost,
                                        (INTERNET_PORT)uc.nPort, 0);
    if (!hConnect) { rv.err = GetLastError(); return rv; }

    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, toWide(method).c_str(),
                                            fullPath.c_str(), nullptr,
                                            WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) {
        rv.err = GetLastError();
        WinHttpCloseHandle(hConnect);
        return rv;
    }
    // 超时(共享session不能设session级): resolve=5s, connect=5s, send/receive=timeoutMs
    WinHttpSetTimeouts(hRequest, 5000, 5000, (int)timeoutMs, (int)timeoutMs);
    if (connectIp && uc.nScheme == INTERNET_SCHEME_HTTPS) {
        // SNI=IP 时服务端证书 CN/SAN 必然与 IP 不匹配：仅忽略名称不匹配，
        // 证书链校验保持完整（自签/劫持证书仍被拒绝）
        DWORD sec = SECURITY_FLAG_IGNORE_CERT_CN_INVALID;
        WinHttpSetOption(hRequest, WINHTTP_OPTION_SECURITY_FLAGS, &sec,
                         sizeof(sec));
    }

    // 请求头：调用方自定义 + Content-Type 缺省
    HttpHeaders hdrs = headers;
    bool hasCt = false;
    for (auto& kv : hdrs)
        if (_stricmp(kv.first.c_str(), "Content-Type") == 0) hasCt = true;
    if (!hasCt && !body.empty() && method == "POST")
        hdrs.emplace_back("Content-Type", "application/json");
    addHeaders(hRequest, hdrs);

    const char* pBody = body.empty() ? nullptr : body.data();
    BOOL sent = WinHttpSendRequest(hRequest,
                                   WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                   (LPVOID)pBody, (DWORD)body.size(),
                                   (DWORD)body.size(), 0);
    if (sent && WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD status = 0, sz = sizeof(status);
        if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                                WINHTTP_NO_HEADER_INDEX)) {
            rv.status = status;
            // Content-Length(缺失/chunked=0) — 供进度回调
            uint64_t total = 0;
            {
                DWORD cl = 0, clSz = sizeof(cl);
                if (WinHttpQueryHeaders(hRequest,
                                        WINHTTP_QUERY_CONTENT_LENGTH |
                                            WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &cl, &clSz,
                                        WINHTTP_NO_HEADER_INDEX))
                    total = cl;
            }
            if (!readBody(hRequest, rv.body, cancel, total, onProgress)) {
                rv.err = GetLastError();
                rv.status = 0;
            }
        } else {
            rv.err = GetLastError();
        }
    } else {
        rv.err = GetLastError();
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    return rv;
}

// ---- 内部: 系统(浏览器/WinINET)代理配置探测(缓存; #10650) ----
bool systemProxyConfigured() {
    static bool cached = [] {
        WINHTTP_CURRENT_USER_IE_PROXY_CONFIG cfg = {};
        // 无用户会话的服务上下文会失败 → 视为无代理(直连)
        if (!WinHttpGetIEProxyConfigForCurrentUser(&cfg)) return false;
        bool has = cfg.fAutoDetect ||
                    (cfg.lpszProxy && cfg.lpszProxy[0]) ||
                    (cfg.lpszAutoConfigUrl && cfg.lpszAutoConfigUrl[0]);
        if (cfg.lpszProxy) GlobalFree(cfg.lpszProxy);
        if (cfg.lpszProxyBypass) GlobalFree(cfg.lpszProxyBypass);
        if (cfg.lpszAutoConfigUrl) GlobalFree(cfg.lpszAutoConfigUrl);
        return has;
    }();
    return cached;
}

HttpResult get(const std::string& url, const HttpHeaders& headers,
               uint32_t timeoutMs, const std::atomic<bool>* cancel,
               bool noProxy, const std::function<void(uint64_t, uint64_t)>& onProgress,
               const char* connectIp) {
    HttpResult rv = requestOnce("GET", url, std::string(), headers, timeoutMs,
                                cancel, noProxy, onProgress, connectIp);
    if (!rv.ok() && !connectIp && isConnectClassError(rv.err))
        rv = requestOnce("GET", rewriteUrlIpv4(url), std::string(), headers,
                         timeoutMs, cancel, noProxy, onProgress);
    return rv;
}

HttpResult post(const std::string& url, const std::string& body,
                const HttpHeaders& headers, uint32_t timeoutMs) {
    HttpResult rv = requestOnce("POST", url, body, headers, timeoutMs);
    if (!rv.ok() && isConnectClassError(rv.err))
        rv = requestOnce("POST", rewriteUrlIpv4(url), body, headers, timeoutMs);
    return rv;
}

// ---- 流式POST(SSE): 每分块回调onData; noProxy=绕过系统代理直连 ----
// 连接类失败(12029/12007, 如内网主机名解析为链路本地IPv6)自动IPv4重试一次
static HttpResult postStreamOnce(const std::string& url, const std::string& body,
                                 const HttpHeaders& headers, uint32_t timeoutMs,
                                 const std::atomic<bool>* cancel, bool noProxy,
                                 const std::function<bool(const char*, size_t)>& onData) {
    HttpResult rv;
    if (cancel && cancel->load(std::memory_order_relaxed)) {
        rv.err = ERROR_CANCELLED;
        return rv;
    }
    // session 进程级复用(项18a); noProxy=本地/LAN服务直连避免代理劫持
    HINTERNET hSession = sharedSession(noProxy);
    if (!hSession) { rv.err = GetLastError(); return rv; }

    std::wstring wurl = toWide(url);
    URL_COMPONENTSW uc = {};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {}, path[2048] = {}, extra[2048] = {};
    uc.lpszHostName = host;   uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;    uc.dwUrlPathLength = 2048;
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 2048;
    if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0, &uc)) {
        rv.err = GetLastError();
        return rv;
    }
    std::wstring fullPath = path;
    if (uc.dwExtraInfoLength > 0) fullPath += extra;
    if (fullPath.empty()) fullPath = L"/";

    HINTERNET hConnect = WinHttpConnect(hSession, host,
                                        (INTERNET_PORT)uc.nPort, 0);
    if (!hConnect) { rv.err = GetLastError(); return rv; }
    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", fullPath.c_str(),
                                            nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) {
        rv.err = GetLastError();
        WinHttpCloseHandle(hConnect);
        return rv;
    }
    // 超时设 request 级(共享session级设置会互相覆盖)
    WinHttpSetTimeouts(hRequest, 5000, 5000, (int)timeoutMs, (int)timeoutMs);
    // 头部(缺省Content-Type)
    HttpHeaders hdrs = headers;
    bool hasCt = false;
    for (auto& kv : hdrs)
        if (_stricmp(kv.first.c_str(), "Content-Type") == 0) hasCt = true;
    if (!hasCt) hdrs.emplace_back("Content-Type", "application/json");
    addHeaders(hRequest, hdrs);

    if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            (LPVOID)body.data(), (DWORD)body.size(),
                            (DWORD)body.size(), 0) ||
        !WinHttpReceiveResponse(hRequest, nullptr)) {
        rv.err = GetLastError();
        WinHttpCloseHandle(hRequest); WinHttpCloseHandle(hConnect);
        return rv;
    }
    DWORD status = 0, sz = sizeof(status);
    if (!WinHttpQueryHeaders(hRequest,
                             WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                             WINHTTP_NO_HEADER_INDEX)) {
        rv.err = GetLastError();
    } else {
        rv.status = status;
        if (status >= 200 && status < 300) {
            // 流式读取: 每分块回调; 取消/回调中止→ERROR_CANCELLED
            for (;;) {
                if (cancel && cancel->load(std::memory_order_relaxed)) {
                    rv.err = ERROR_CANCELLED;
                    rv.status = 0;
                    break;
                }
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(hRequest, &avail)) {
                    rv.err = GetLastError();
                    rv.status = 0;
                    break;
                }
                if (avail == 0) break;   // EOF
                if (rv.body.size() + avail > 512u * 1024 * 1024) {
                    rv.err = ERROR_HANDLE_EOF;
                    rv.status = 0;
                    break;
                }
                size_t old = rv.body.size();
                rv.body.resize(old + avail);
                DWORD got = 0;
                if (!WinHttpReadData(hRequest, &rv.body[old], avail, &got)) {
                    rv.err = GetLastError();
                    rv.status = 0;
                    break;
                }
                rv.body.resize(old + got);
                if (got == 0) break;
                if (onData && !onData(rv.body.data() + old, got)) {
                    // 中止: 调用方语义(用户取消或已收到完整流的正常完成)。
                    // err=CANCELLED供调用方区分; 保留status(非2xx中止也可见)
                    rv.err = ERROR_CANCELLED;
                    break;
                }
            }
        } else {
            // 非成功状态: 收完body供错误诊断
            readBody(hRequest, rv.body, cancel);
        }
    }
    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    return rv;
}

HttpResult postStream(const std::string& url, const std::string& body,
                      const HttpHeaders& headers, uint32_t timeoutMs,
                      const std::atomic<bool>* cancel, bool noProxy,
                      const std::function<bool(const char*, size_t)>& onData) {
    HttpResult rv = postStreamOnce(url, body, headers, timeoutMs, cancel,
                                   noProxy, onData);
    if (!rv.ok() && isConnectClassError(rv.err))
        rv = postStreamOnce(rewriteUrlIpv4(url), body, headers, timeoutMs,
                            cancel, noProxy, onData);
    return rv;
}

// ---- 内部: 单次下载尝试（返回错误码, 0=成功; 非2xx时err=状态码） ----
static uint32_t downloadOnce(const std::string& url, const std::wstring& destPath,
                             uint32_t timeoutMs,
                             const std::function<void(uint64_t, uint64_t)>& onProgress,
                             const std::atomic<bool>* cancel) {
    // session 进程级复用(项18a)
    HINTERNET hSession = sharedSession(false);
    if (!hSession) return ERROR_INTERNAL_ERROR;

    std::wstring wurl = toWide(url);
    URL_COMPONENTSW uc = {};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {}, path[2048] = {}, extra[2048] = {};
    uc.lpszHostName = host;   uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;    uc.dwUrlPathLength = 2048;
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 2048;
    uint32_t err = 0;
    HANDLE hFile = INVALID_HANDLE_VALUE;
    HINTERNET hConnect = nullptr, hRequest = nullptr;
    uint64_t progTotal = 0, progGot = 0;   // (#2219) 须声明于全部 goto 之前

    if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0, &uc)) {
        err = GetLastError(); goto done;
    }
    {
        std::wstring fullPath = path;
        if (uc.dwExtraInfoLength > 0) fullPath += extra;
        if (fullPath.empty()) fullPath = L"/";

        hConnect = WinHttpConnect(hSession, host, (INTERNET_PORT)uc.nPort, 0);
        if (!hConnect) { err = GetLastError(); goto done; }
        DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
        hRequest = WinHttpOpenRequest(hConnect, L"GET", fullPath.c_str(), nullptr,
                                      WINHTTP_NO_REFERER,
                                      WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hRequest) { err = GetLastError(); goto done; }
        // 超时设 request 级(共享session级设置会互相覆盖)
        WinHttpSetTimeouts(hRequest, 5000, 5000, (int)timeoutMs, (int)timeoutMs);

        if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
            err = GetLastError(); goto done;
        }
        if (!WinHttpReceiveResponse(hRequest, nullptr)) {
            err = GetLastError(); goto done;
        }

        DWORD status = 0, sz = sizeof(status);
        if (!WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                                 WINHTTP_NO_HEADER_INDEX)) {
            err = GetLastError(); goto done;
        }
        if (status < 200 || status >= 300) { err = status; goto done; }

        // 先写 .part 临时文件，成功后原子改名（避免半截文件被当完整产物）
        std::wstring tmp = destPath + L".part";
        hFile = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) { err = GetLastError(); goto done; }

        // (#2219) Content-Length 总量(缺失/chunked=0, 进度显示为仅已收字节)
        {
            DWORD cl = 0, clSz = sizeof(cl);
            if (WinHttpQueryHeaders(hRequest,
                                    WINHTTP_QUERY_CONTENT_LENGTH |
                                        WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &cl, &clSz,
                                    WINHTTP_NO_HEADER_INDEX))
                progTotal = cl;
        }
        for (;;) {
            // (#10359) 取消检查: 用户"取消下载"/停滞看门狗置位即中止
            if (cancel && cancel->load(std::memory_order_relaxed)) {
                err = ERROR_CANCELLED; goto done;
            }
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hRequest, &avail)) { err = GetLastError(); goto done; }
            if (avail == 0) break;
            char buf[64 * 1024];
            DWORD toRead = avail < sizeof(buf) ? avail : (DWORD)sizeof(buf);
            DWORD got = 0;
            if (!WinHttpReadData(hRequest, buf, toRead, &got)) { err = GetLastError(); goto done; }
            if (got == 0) break;
            DWORD written = 0;
            if (!WriteFile(hFile, buf, got, &written, nullptr) || written != got) {
                err = GetLastError(); goto done;
            }
            if (onProgress) {
                progGot += got;
                onProgress(progGot, progTotal);
            }
        }
        CloseHandle(hFile); hFile = INVALID_HANDLE_VALUE;
        if (!MoveFileExW(tmp.c_str(), destPath.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
            err = GetLastError();
            DeleteFileW(tmp.c_str());
            goto done;
        }
    }
done:
    if (hFile != INVALID_HANDLE_VALUE) CloseHandle(hFile);
    if (hRequest) WinHttpCloseHandle(hRequest);
    if (hConnect) WinHttpCloseHandle(hConnect);
    if (err)
        LOGW("[net] downloadToFile 失败: url=%s err=%lu got=%llu/%llu\n",
              url.c_str(), (unsigned long)err,
              (unsigned long long)progGot, (unsigned long long)progTotal);
    return err;
}

bool downloadToFile(const std::string& url, const std::wstring& destPath,
                    uint32_t timeoutMs,
                    const std::function<void(uint64_t, uint64_t)>& onProgress,
                    const std::atomic<bool>* cancel) {
    uint32_t err = downloadOnce(url, destPath, timeoutMs, onProgress, cancel);
    // 连接类失败 → 强制IPv4解析重试一次(与postStream一致; 内网主机IPv6场景)
    if (err && isConnectClassError(err)) {
        std::string ipv4 = rewriteUrlIpv4(url);
        if (ipv4 != url)
            err = downloadOnce(ipv4, destPath, timeoutMs, onProgress, cancel);
    }
    return err == 0;
}

} // namespace net
