// ============================================================================
// debug_server.cpp — #1815 HTTP 远程调试服务实现 (WinSock2, 零第三方依赖)
//
// 设计要点:
//   - HTTP/1.1 子集: 请求行 + 头部 + Content-Length body; 响应一律
//     Connection: close(curl/浏览器/python requests 全兼容);
//   - /lua 结果路由: fcc_lua_poll 弹出的是全局完成队列, 可能是并发任务的
//     结果 → 非本任务结果 stash 到 map 供其它等待者命中;
//   - 全部 JSON 响应带 CORS 头(允许浏览器控制台直接 fetch 远程调试)。
// ============================================================================
#define _CRT_SECURE_NO_WARNINGS
#include "debug_server.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

#include <nlohmann/json.hpp>

#include "env.h"
#include "fcc_rpc.h"
#include "fcc_version.h"
#include "log.h"
#include "plugins/plugin_host.h"

namespace {

constexpr int kDefaultPort = 8620;
constexpr size_t kMaxBody = 8 * 1024 * 1024;  // 8MB(大lua脚本)
constexpr int kMaxConcurrent = 8;

std::atomic<bool> s_running{false};
std::atomic<int> s_port{-1};
std::atomic<int> s_active{0};
std::thread s_acceptThread;
SOCKET s_listenSock = INVALID_SOCKET;
std::atomic<bool> s_wsaInited{false};

// ---- /lua 结果路由(跨连接共享: 并发请求各等各的 taskid) ----
std::mutex s_resultMtx;
std::map<int64_t, std::string> s_stashedResults;  // taskId → output(他任务结果暂存)

// ----------------------------------------------------------------------------
// 小工具
// ----------------------------------------------------------------------------
std::string urlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            int h = hex(s[i + 1]), l = hex(s[i + 2]);
            if (h >= 0 && l >= 0) {
                out += (char)((h << 4) | l);
                i += 2;
                continue;
            }
        }
        if (s[i] == '+') { out += ' '; continue; }
        out += s[i];
    }
    return out;
}

bool sendAll(SOCKET s, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, data + sent, (int)(len - sent), 0);
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

void sendJson(SOCKET s, int httpStatus, const nlohmann::json& j) {
    std::string body = j.dump();
    const char* statusText = (httpStatus == 200) ? "OK"
                             : (httpStatus == 404) ? "Not Found"
                             : (httpStatus == 400) ? "Bad Request"
                                                   : "Internal Server Error";
    char header[512];
    int hn = snprintf(header, sizeof(header),
                      "HTTP/1.1 %d %s\r\n"
                      "Content-Type: application/json; charset=utf-8\r\n"
                      "Access-Control-Allow-Origin: *\r\n"
                      "Content-Length: %zu\r\n"
                      "Connection: close\r\n\r\n",
                      httpStatus, statusText, body.size());
    if (hn > 0) {
        sendAll(s, header, (size_t)hn);
        sendAll(s, body.data(), body.size());
    }
}

// ----------------------------------------------------------------------------
// /lua — 异步执行 + 等待结果
// ----------------------------------------------------------------------------
nlohmann::json handleLuaExec(const std::string& code, int timeoutMs) {
    nlohmann::json out;
    int64_t taskId = plugins().luaExec(code.c_str());
    if (taskId <= 0) {
        out["ok"] = false;
        out["error"] = "lua plugin not ready (fcc_lua_plugin.dll missing or "
                       "not initialized)";
        return out;
    }
    // 先查 stash(结果可能早已被别的连接 poll 出来)
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeoutMs);
    char buf[65536];
    while (true) {
        {
            std::lock_guard<std::mutex> lk(s_resultMtx);
            auto it = s_stashedResults.find(taskId);
            if (it != s_stashedResults.end()) {
                out["ok"] = true;
                out["output"] = it->second;
                s_stashedResults.erase(it);
                return out;
            }
        }
        int64_t rid = plugins().luaPoll(buf, sizeof(buf));
        if (rid == taskId) {
            std::string result(buf);
            // 错误标记(fcc_lua_poll 追加 "[LUA_ERROR: msg]")
            size_t epos = result.find("[LUA_ERROR: ");
            if (epos != std::string::npos) {
                out["ok"] = false;
                out["output"] = result.substr(0, epos);
                out["error"] = result.substr(epos + 12,
                                              result.size() - epos - 13);
            } else {
                out["ok"] = true;
                out["output"] = std::move(result);
            }
            return out;
        }
        if (rid > 0) {
            // 其它任务的结果 → stash
            std::lock_guard<std::mutex> lk(s_resultMtx);
            if (s_stashedResults.size() > 64) s_stashedResults.clear();
            s_stashedResults[rid] = buf;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            out["ok"] = false;
            out["error"] = "timeout waiting lua result";
            return out;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

// ----------------------------------------------------------------------------
// 连接处理
// ----------------------------------------------------------------------------
void handleClient(SOCKET client) {
    struct Guard {
        ~Guard() {
            closesocket(client);
            s_active--;
        }
        SOCKET client;
    } guard{client};

    // 读请求头(直到 \r\n\r\n)
    std::string req;
    char tmp[8192];
    size_t headerEnd = std::string::npos;
    while (req.size() < kMaxBody + 65536) {
        int n = recv(client, tmp, sizeof(tmp), 0);
        if (n <= 0) return;
        req.append(tmp, (size_t)n);
        headerEnd = req.find("\r\n\r\n");
        if (headerEnd != std::string::npos) break;
    }
    if (headerEnd == std::string::npos) {
        sendJson(client, 400, {{"error", "no http header terminator"}});
        return;
    }

    // 请求行: METHOD PATH?QUERY HTTP/1.1
    std::string headerBlock = req.substr(0, headerEnd);
    size_t lineEnd = headerBlock.find("\r\n");
    std::string requestLine =
        lineEnd != std::string::npos ? headerBlock.substr(0, lineEnd)
                                     : headerBlock;
    char method[16] = {}, rawTarget[8192] = {};
    if (sscanf(requestLine.c_str(), "%15s %8191s", method, rawTarget) != 2) {
        sendJson(client, 400, {{"error", "malformed request line"}});
        return;
    }
    std::string target = urlDecode(rawTarget);

    // Content-Length → body
    size_t contentLen = 0;
    {
        const char* cl = strstr(headerBlock.c_str(), "Content-Length:");
        if (!cl) cl = strstr(headerBlock.c_str(), "content-length:");
        if (cl) contentLen = (size_t)atoll(cl + 15);
        if (contentLen > kMaxBody) {
            sendJson(client, 400, {{"error", "body too large"}});
            return;
        }
    }
    std::string body = req.substr(headerEnd + 4);
    while (body.size() < contentLen) {
        int n = recv(client, tmp,
                     (int)(sizeof(tmp) < contentLen - body.size()
                               ? sizeof(tmp)
                               : contentLen - body.size()),
                     0);
        if (n <= 0) break;
        body.append(tmp, (size_t)n);
    }
    body.resize(std::min(body.size(), contentLen));

    // 拆 path / query
    std::string path = target, query;
    size_t qpos = target.find('?');
    if (qpos != std::string::npos) {
        path = target.substr(0, qpos);
        query = target.substr(qpos + 1);
    }
    auto queryParam = [&query](const char* key) -> std::string {
        std::string k = std::string(key) + "=";
        size_t p = query.find(k);
        if (p == std::string::npos) return {};
        size_t s = p + k.size();
        size_t e = query.find('&', s);
        return urlDecode(query.substr(s, e == std::string::npos
                                                ? std::string::npos
                                                : e - s));
    };
    bool isGet = !strcmp(method, "GET");
    bool isPost = !strcmp(method, "POST");

    dbgPrint("[debug-server] %s %s (%zu body)\n", method, path.c_str(),
             body.size());

    // ---- 路由 ----
    if (isGet && path == "/") {
        nlohmann::json info;
        info["service"] = "fcc debug-server";
        info["version"] = (const char*)FCC_VERSION_STR;  // 外部未定界数组需显式指针化
        nlohmann::json eps = nlohmann::json::array({
            "GET /health", "GET /env?prefix=", "GET /env/<name>",
            "POST /env/<name> (body=JSON value)",
            "POST /lua (body=code, ?timeout=ms)",
            "POST /rpc/<domain>/<op> (body=JSON args)"});
        info["endpoints"] = std::move(eps);
        sendJson(client, 200, info);
        return;
    }
    if (isGet && path == "/health") {
        nlohmann::json h;
        h["status"] = "ok";
        h["version"] = std::string(FCC_VERSION_STR);
        h["app"] = Env::instance().dumpJson("app.");
        sendJson(client, 200, h);
        return;
    }
    if (isGet && path == "/env") {
        sendJson(client, 200,
                 Env::instance().dumpJson(queryParam("prefix")));
        return;
    }
    if (path.rfind("/env/", 0) == 0) {
        std::string name = path.substr(5);
        if (isGet) {
            Env::JsonRef v;
            if (!Env::instance().getJson(name, v)) {
                sendJson(client, 404,
                         {{"error", "field not found: " + name}});
                return;
            }
            nlohmann::json out;
            out["name"] = name;
            out["value"] = std::move(v);
            sendJson(client, 200, out);
            return;
        }
        if (isPost) {
            nlohmann::json v = nlohmann::json::parse(body, nullptr, false);
            if (v.is_discarded()) {
                sendJson(client, 400, {{"error", "invalid JSON body"}});
                return;
            }
            if (!Env::instance().setJson(name, v)) {
                sendJson(client, 400,
                         {{"error", "set failed (not found / read-only / type)"}});
                return;
            }
            sendJson(client, 200, {{"ok", true}});
            return;
        }
    }
    if (isPost && path == "/lua") {
        int timeout = atoi(queryParam("timeout").c_str());
        if (timeout <= 0 || timeout > 120000) timeout = 15000;
        sendJson(client, 200, handleLuaExec(body, timeout));
        return;
    }
    if (isPost && path.rfind("/rpc/", 0) == 0) {
        std::string rest = path.substr(5);
        size_t slash = rest.find('/');
        if (slash == std::string::npos || slash == 0 ||
            slash + 1 >= rest.size()) {
            sendJson(client, 400,
                     {{"error", "expected /rpc/<domain>/<op>"}});
            return;
        }
        std::string domain = rest.substr(0, slash);
        std::string op = rest.substr(slash + 1);
        const char* result = fccRpcDispatch(domain.c_str(), op.c_str(),
                                            body.c_str());
        nlohmann::json out = nlohmann::json::parse(result ? result : "{}",
                                                   nullptr, false);
        if (out.is_discarded()) out = {{"error", "invalid rpc result"}};
        sendJson(client, 200, out);
        return;
    }

    sendJson(client, 404, {{"error", "unknown endpoint: " + path}});
}

void acceptLoop(int port) {
    sockaddr_in addr;
    addr.sin_family = AF_INET;
    // #1815 需求: 远程lua调试和控制(--host <addr>跨机访问) → 绑定全部接口。
    // 安全边界: 本服务仅在显式传 --debug-server 时启动, 属调试模式。
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((u_short)port);
    if (bind(s_listenSock, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        dbgPrint("[debug-server] bind 127.0.0.1:%d 失败 (WSAGetLastError=%d)\n",
                 port, WSAGetLastError());
        closesocket(s_listenSock);
        s_listenSock = INVALID_SOCKET;
        s_running.store(false);
        return;
    }
    if (listen(s_listenSock, 8) == SOCKET_ERROR) {
        dbgPrint("[debug-server] listen 失败 (%d)\n", WSAGetLastError());
        closesocket(s_listenSock);
        s_listenSock = INVALID_SOCKET;
        s_running.store(false);
        return;
    }
    s_port.store(port);
    s_running.store(true);
    dbgPrint("[debug-server] HTTP 调试服务已启动: http://127.0.0.1:%d "
             "(endpoints: /health /env /lua /rpc)\n", port);

    while (s_running.load()) {
        sockaddr_in cli;
        int cliLen = sizeof(cli);
        SOCKET client = accept(s_listenSock, (sockaddr*)&cli, &cliLen);
        if (client == INVALID_SOCKET) {
            if (!s_running.load()) break;
            continue;
        }
        if (s_active.load() >= kMaxConcurrent) {
            closesocket(client);
            continue;
        }
        s_active++;
        std::thread(handleClient, client).detach();
    }
}

} // namespace

// ============================================================================
// 公开接口
// ============================================================================
int debugServerStart(int port) {
    if (s_running.load()) return s_port.load();
    if (port <= 0) port = kDefaultPort;

    if (!s_wsaInited.exchange(true)) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            s_wsaInited.store(false);
            dbgPrint("[debug-server] WSAStartup 失败\n");
            return -1;
        }
    }

    s_listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s_listenSock == INVALID_SOCKET) {
        dbgPrint("[debug-server] socket 创建失败\n");
        return -1;
    }
    // 允许退出后快速重启(SO_REUSEADDR)
    BOOL reuse = TRUE;
    setsockopt(s_listenSock, SOL_SOCKET, SO_REUSEADDR,
               (const char*)&reuse, sizeof(reuse));

    if (s_acceptThread.joinable()) s_acceptThread.join();
    s_port.store(-1);
    s_acceptThread = std::thread(acceptLoop, port);
    // 等待绑定结果(bind 失败会清 s_running)
    for (int i = 0; i < 100 && !s_running.load() && port > 0; i++) {
        if (s_listenSock == INVALID_SOCKET) break;  // bind 失败路径
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return s_running.load() ? s_port.load() : -1;
}

void debugServerStop() {
    if (!s_running.exchange(false)) return;
    if (s_listenSock != INVALID_SOCKET) {
        // 唤醒阻塞的 accept
        closesocket(s_listenSock);
        s_listenSock = INVALID_SOCKET;
    }
    if (s_acceptThread.joinable()) s_acceptThread.join();
    dbgPrint("[debug-server] 已停止\n");
}

bool debugServerRunning() { return s_running.load(); }

// lua 结果共享 stash(主循环 --lua pump 转发非本任务结果; 防跨消费者丢失)
void debugServerStashLuaResult(int64_t taskId, const char* output) {
    if (taskId <= 0 || !output) return;
    std::lock_guard<std::mutex> lk(s_resultMtx);
    if (s_stashedResults.size() > 64) s_stashedResults.clear();
    s_stashedResults[taskId] = output;
}

// ============================================================================
// --host 客户端: POST → 远程 debug-server (fcc --host <addr[:port]> --lua ...)
// ============================================================================
bool debugServerHttpPost(const std::string& host, int port,
                         const std::string& path, const std::string& body,
                         int timeoutMs, std::string& respBody,
                         std::string& errMsg) {
    if (host.empty() || port <= 0) {
        errMsg = "invalid host/port";
        return false;
    }
    if (!s_wsaInited.exchange(true)) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            s_wsaInited.store(false);
            errMsg = "WSAStartup failed";
            return false;
        }
    }
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { errMsg = "socket() failed"; return false; }
    // 连接超时(非阻塞 connect + select)
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    addr.sin_addr.s_addr = inet_addr(host.c_str());
    if (addr.sin_addr.s_addr == INADDR_NONE) {
        // 域名解析(支持主机名)
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) {
            errMsg = "cannot resolve host: " + host;
            closesocket(s);
            return false;
        }
        addr.sin_addr = ((sockaddr_in*)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }
    connect(s, (sockaddr*)&addr, sizeof(addr));
    fd_set wset;
    FD_ZERO(&wset);
    FD_SET(s, &wset);
    // 连接超时上限15s(不可达主机快速失败; 整体读超时仍为 timeoutMs)
    int connTimeout = timeoutMs < 15000 ? timeoutMs : 15000;
    timeval tv{(long)(connTimeout / 1000),
               (long)((connTimeout % 1000) * 1000)};
    if (select(0, nullptr, &wset, nullptr, &tv) <= 0) {
        errMsg = "connect timeout: " + host + ":" + std::to_string(port);
        closesocket(s);
        return false;
    }
    // 恢复阻塞 + 收发超时
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    DWORD rcvTimeout = (DWORD)timeoutMs;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcvTimeout,
               sizeof(rcvTimeout));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&rcvTimeout,
               sizeof(rcvTimeout));

    char header[1024];
    int hn = snprintf(header, sizeof(header),
                      "POST %s HTTP/1.1\r\n"
                      "Host: %s:%d\r\n"
                      "Content-Type: text/plain; charset=utf-8\r\n"
                      "Content-Length: %zu\r\n"
                      "Connection: close\r\n\r\n",
                      path.c_str(), host.c_str(), port, body.size());
    if (hn <= 0 || !sendAll(s, header, (size_t)hn) ||
        !sendAll(s, body.data(), body.size())) {
        errMsg = "send failed";
        closesocket(s);
        return false;
    }
    // 读全部响应
    std::string resp;
    char tmp[16384];
    while (true) {
        int n = recv(s, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        resp.append(tmp, (size_t)n);
    }
    closesocket(s);
    size_t hdrEnd = resp.find("\r\n\r\n");
    if (hdrEnd == std::string::npos) {
        errMsg = "invalid http response";
        return false;
    }
    // 状态码
    int status = 0;
    sscanf(resp.c_str(), "HTTP/1.%*d %d", &status);
    respBody = resp.substr(hdrEnd + 4);
    if (status != 200) {
        errMsg = "http status " + std::to_string(status);
        return false;
    }
    return true;
}
