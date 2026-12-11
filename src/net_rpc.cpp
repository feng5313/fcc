// ============================================================================
// net_rpc.cpp — 网络域 RPC (fccRpcDispatch "net"): TCP/WebSocket
//
// 纯lua无限扩展底座: 联机游戏/实时数据流/AI远程服务接入。
//   connect   — {host?, port?, url?, proto=tcp|ws(默认tcp), timeout_ms?=8000}
//               → {ok, id}。url=ws://host[:port]/path(默认80); TCP直连
//               host:port。异步握手, 结果经 poll 取(connect/error/close)。
//   listen    — {port, backlog?=16} TCP服务端→{ok,id}; accept的新连接自动
//               入池, poll 取 {type:"accept", id:新连接id, peer:"ip:port"}
//   send      — {id, data(文本) | data_b64(二进制), binary?=false}
//               WS=text(0x1)/binary(0x2)帧; TCP=原始字节流
//   poll      — {id?, max?=256} 取走新事件(取走即清):
//               connect{id} / accept{id,peer} / message{text?|b64?} /
//               close{message?} / error{message}
//   close     — {id} (id<=0=全部) 关闭并回收
//   status    — {id?} 连接清单{id,kind,proto,peer,alive,sent,recv,inbox}
//
// 线程: 每连接独立线程(connect握手/accept/recv循环)→事件队列; RPC线程
//       仅操作池与队列(内部互斥)。close 触发 shutdown+detach, 线程自然
//       退出(所有线程对 conn 的写仅: alive/s/inbox/counters — close 后
//       不再解引用池外对象的生命周期问题: shared_ptr 线程自持)。
// 协议: WS RFC6455 — 客户端发帧必mask(随机key); 收帧mask/非mask兼容;
//       分片聚合(FIN); ping→pong自动回执; close帧回执; 消息上限16MB。
//       wss:// 不支持(无TLS, 报错提示)。TCP为字节流: 每recv块=一事件。
// ============================================================================
#include "fcc_rpc.h"
#include "rand_util.h"
#include "worker_pool.h"   // #3115 命名线程生命周期（连接线程入注册表，退出屏障 wake+有界join）
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#define SOCKET int
#define INVALID_SOCKET (-1)
#define SOCKET_ERROR (-1)
#define closesocket close
#endif

namespace fccrpc {
namespace {

// ---- b64 ----
std::string b64Enc(const uint8_t* p, size_t n) {
    static const char* T =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    o.reserve((n + 2) / 3 * 4);
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = p[i] << 16;
        if (i + 1 < n) v |= p[i + 1] << 8;
        if (i + 2 < n) v |= p[i + 2];
        o += T[(v >> 18) & 63];
        o += T[(v >> 12) & 63];
        o += (i + 1 < n) ? T[(v >> 6) & 63] : '=';
        o += (i + 2 < n) ? T[v & 63] : '=';
    }
    return o;
}
bool b64Dec(const std::string& in, std::vector<uint8_t>& out) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    out.clear();
    out.reserve(in.size() / 4 * 3);
    uint32_t acc = 0;
    int bits = 0;
    for (char c : in) {
        if (c == '=' || c == '\n' || c == '\r' || c == ' ') continue;
        int v = val(c);
        if (v < 0) return false;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((uint8_t)(acc >> bits));
        }
    }
    return true;
}

// ---- WSA/socket 基础 ----
bool wsaEnsure() {
#ifdef _WIN32
    static std::once_flag fl;
    static bool ok = false;
    std::call_once(fl,
                   [] { WSADATA w; ok = WSAStartup(MAKEWORD(2, 2), &w) == 0; });
    return ok;
#else
    return true;
#endif
}

void setNonBlock(SOCKET s, bool nb) {
#ifdef _WIN32
    u_long m = nb ? 1 : 0;
    ioctlsocket(s, FIONBIO, &m);
#else
    int fl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, nb ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
#endif
}

// ---- 连接对象 ----
struct NetEvent {
    std::string type;       // connect/accept/message/close/error
    std::string text;       // message文本(可含二进制污染, text=true时有效)
    std::string b64;        // message二进制
    bool isText = true;
    std::string peer;       // accept: ip:port
    std::string message;    // error/close附注
    int connId = 0;         // accept: 新连接id
};

constexpr size_t kInboxCap = 512;     // 每连接事件上限(满丢最旧非vital)
constexpr size_t kWsMaxMsg = 16 * 1024 * 1024;

struct NetConn {
    int id = 0;
    std::string kind;       // "tcp" | "ws" | "listen"
    std::string peer;       // host:port / url
    std::atomic<SOCKET> s{INVALID_SOCKET};   // closeConn/recvLoop并发shutdown交换
    std::atomic<bool> alive{false};
    std::atomic<bool> closing{false};
    std::thread thr;        // connect握手/accept/recv循环
    std::mutex mu;          // inbox + sent/recv计数
    std::deque<NetEvent> inbox;
    uint64_t sent = 0, recvd = 0;

    void push(const NetEvent& ev) {
        std::lock_guard<std::mutex> lk(mu);
        bool vital = ev.type == "close" || ev.type == "error";
        while (inbox.size() >= kInboxCap && !inbox.empty()) {
            size_t di = 0;
            if (vital) {
                // 优先丢非vital旧事件
                for (size_t i = 0; i < inbox.size(); i++)
                    if (inbox[i].type != "close" &&
                        inbox[i].type != "error") {
                        di = i;
                        break;
                    }
            }
            inbox.erase(inbox.begin() + (long)di);
        }
        inbox.push_back(ev);
    }
    void countRecv(size_t n) {
        std::lock_guard<std::mutex> lk(mu);
        recvd += n;
    }
    void countSent(size_t n) {
        std::lock_guard<std::mutex> lk(mu);
        sent += n;
    }
};

std::mutex g_poolMu;
std::map<int, std::shared_ptr<NetConn>> g_pool;
std::atomic<int> g_nextId{1};

std::shared_ptr<NetConn> findConn(int id) {
    std::lock_guard<std::mutex> lk(g_poolMu);
    auto it = g_pool.find(id);
    return it == g_pool.end() ? nullptr : it->second;
}

void addConn(const std::shared_ptr<NetConn>& c) {
    std::lock_guard<std::mutex> lk(g_poolMu);
    g_pool[c->id] = c;
}

// 关闭连接(shutdown唤醒阻塞recv; 线程detach自然退出)
void closeConn(const std::shared_ptr<NetConn>& c) {
    if (!c) return;
    c->closing = true;
    SOCKET s = c->s.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET) {
        shutdown(s, 2 /*SD_BOTH*/);
        closesocket(s);
    }
    {
        std::lock_guard<std::mutex> lk(g_poolMu);
        g_pool.erase(c->id);
    }
    if (c->thr.joinable()) c->thr.detach();
}

// ---- 字节流工具 ----
bool recvAll(SOCKET s, uint8_t* p, size_t n) {
    size_t got = 0;
    while (got < n) {
        int r = ::recv(s, (char*)p + got, (int)(n - got), 0);
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}
bool sendAll(SOCKET s, const uint8_t* p, size_t n) {
    size_t sentB = 0;
    while (sentB < n) {
        int r = ::send(s, (const char*)p + sentB, (int)(n - sentB), 0);
        if (r <= 0) return false;
        sentB += (size_t)r;
    }
    return true;
}

// 带超时connect(非阻塞+select)
int connectTimeout(SOCKET s, const sockaddr* addr, socklen_t alen, int ms) {
    setNonBlock(s, true);
    int r = ::connect(s, addr, alen);
    if (r == 0) {
        setNonBlock(s, false);
        return 0;
    }
#ifdef _WIN32
    if (WSAGetLastError() != WSAEWOULDBLOCK) return -1;
#else
    if (errno != EINPROGRESS) return -1;
#endif
    fd_set ws;
    FD_ZERO(&ws);
    FD_SET(s, &ws);
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    if (select((int)s + 1, nullptr, &ws, nullptr, ms > 0 ? &tv : nullptr) <= 0)
        return -1;
    int err = 0;
    socklen_t el = sizeof(err);
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &el) < 0 || err)
        return -1;
    setNonBlock(s, false);
    return 0;
}

// 地址解析(host:port → sockaddr; host可为域名/IPv4)
bool resolveAddr(const std::string& host, int port, sockaddr_storage& ss,
                 socklen_t& alen) {
    memset(&ss, 0, sizeof(ss));
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints,
                    &res) != 0 ||
        !res)
        return false;
    memcpy(&ss, res->ai_addr, res->ai_addrlen);
    alen = (socklen_t)res->ai_addrlen;
    freeaddrinfo(res);
    return true;
}

// ---- WebSocket 帧层 ----
struct WsFrame {
    int op = 0;                     // 0=cont 1=text 2=bin 8=close 9=ping 10=pong
    bool fin = true;
    std::vector<uint8_t> payload;
};

std::string wsMakeKey() {
    uint8_t r[16];
    for (auto& b : r) b = (uint8_t)(frand::u32() & 0xFF);
    return b64Enc(r, 16);
}

// WS发帧(客户端必mask)
bool wsSendFrame(SOCKET s, int opcode, const uint8_t* p, size_t n) {
    std::vector<uint8_t> f;
    f.reserve(n + 14);
    f.push_back((uint8_t)(0x80 | opcode));   // FIN=1
    uint8_t mk[4] = {(uint8_t)(frand::u32() & 0xFF),
                     (uint8_t)(frand::u32() & 0xFF),
                     (uint8_t)(frand::u32() & 0xFF),
                     (uint8_t)(frand::u32() & 0xFF)};
    if (n < 126) {
        f.push_back((uint8_t)(0x80 | n));
    } else if (n <= 0xFFFF) {
        f.push_back(0x80 | 126);
        f.push_back((uint8_t)(n >> 8));
        f.push_back((uint8_t)(n & 0xFF));
    } else {
        f.push_back(0x80 | 127);
        for (int i = 7; i >= 0; i--)
            f.push_back((uint8_t)((uint64_t)n >> (i * 8)));
    }
    f.insert(f.end(), mk, mk + 4);
    size_t head = f.size();
    f.resize(head + n);
    for (size_t i = 0; i < n; i++) f[head + i] = (uint8_t)(p[i] ^ mk[i & 3]);
    return sendAll(s, f.data(), f.size());
}

// WS收单帧(阻塞; false=连接断/协议错)
bool wsRecvFrame(SOCKET s, WsFrame& f) {
    uint8_t h[2];
    if (!recvAll(s, h, 2)) return false;
    f.fin = (h[0] & 0x80) != 0;
    f.op = h[0] & 0x0F;
    bool masked = (h[1] & 0x80) != 0;
    uint64_t len = h[1] & 0x7F;
    if (len == 126) {
        uint8_t e[2];
        if (!recvAll(s, e, 2)) return false;
        len = ((uint64_t)e[0] << 8) | e[1];
    } else if (len == 127) {
        uint8_t e[8];
        if (!recvAll(s, e, 8)) return false;
        len = 0;
        for (int i = 0; i < 8; i++) len = (len << 8) | e[i];
    }
    if (len > kWsMaxMsg) return false;
    uint8_t mk[4] = {0, 0, 0, 0};
    if (masked && !recvAll(s, mk, 4)) return false;
    f.payload.resize((size_t)len);
    if (len && !recvAll(s, f.payload.data(), (size_t)len)) return false;
    if (masked)
        for (size_t i = 0; i < f.payload.size(); i++)
            f.payload[i] ^= mk[i & 3];
    return true;
}

// WS消息事件投递(text: 优先原样字符串; 二进制污染时b64)
void wsPushMessage(NetConn& c, int op, const std::vector<uint8_t>& pl) {
    NetEvent ev;
    ev.type = "message";
    if (op == 1) {
        // text: 尝试原样(非法UTF-8污染时b64兜底)
        bool utf8 = true;
        for (size_t i = 0; i < pl.size();) {
            uint8_t ch = pl[i];
            size_t need = 1;
            if (ch >= 0xF0) need = 4;
            else if (ch >= 0xE0) need = 3;
            else if (ch >= 0xC0) need = 2;
            if (ch >= 0x80 && ch < 0xC0) { utf8 = false; break; }  // 裸续字节
            if (i + need > pl.size()) { utf8 = false; break; }
            i += need;
        }
        if (utf8) {
            ev.isText = true;
            ev.text.assign((const char*)pl.data(), pl.size());
        } else {
            ev.isText = false;
            ev.b64 = b64Enc(pl.data(), pl.size());
        }
    } else {
        ev.isText = false;
        ev.b64 = b64Enc(pl.data(), pl.size());
    }
    c.countRecv(pl.size());
    c.push(ev);
}

// WS接收循环(线程体): 分片聚合+控制帧处理
void wsRecvLoop(std::shared_ptr<NetConn> c) {
    std::vector<uint8_t> frag;
    int fragOp = -1;
    bool err = false;
    while (!c->closing) {
        WsFrame f;
        if (!wsRecvFrame(c->s, f)) {
            err = true;
            break;
        }
        switch (f.op) {
        case 0x8:   // close: 回执后结束
            wsSendFrame(c->s, 0x8, nullptr, 0);
            goto done;
        case 0x9:   // ping → pong
            wsSendFrame(c->s, 0xA, f.payload.data(), f.payload.size());
            continue;
        case 0xA:   // pong: 忽略
            continue;
        case 0:     // continuation
            if (fragOp < 0) { err = true; goto done; }   // 无首片
            frag.insert(frag.end(), f.payload.begin(), f.payload.end());
            if (frag.size() > kWsMaxMsg) { err = true; goto done; }
            if (f.fin) {
                wsPushMessage(*c, fragOp, frag);
                frag.clear();
                fragOp = -1;
            }
            break;
        case 1:
        case 2:
            if (fragOp >= 0) { err = true; goto done; }   // 上一片未FIN
            if (f.fin) {
                wsPushMessage(*c, f.op, f.payload);
            } else {
                fragOp = f.op;
                frag = f.payload;
            }
            break;
        default:
            err = true;
            goto done;
        }
    }
done:
    NetEvent ev;
    ev.type = "close";
    if (err) ev.message = "recv failed/protocol error";
    c->push(ev);
    c->alive = false;
    SOCKET s = c->s.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET) { shutdown(s, 2); closesocket(s); }
}

// WS握手(连接线程): HTTP Upgrade → 101 → 启动接收循环
void wsConnectThread(std::shared_ptr<NetConn> c, std::string host, int port,
                     std::string path, int timeoutMs) {
    sockaddr_storage ss;
    socklen_t alen = 0;
    if (!resolveAddr(host, port, ss, alen)) {
        NetEvent ev;
        ev.type = "error";
        ev.message = "resolve failed: " + host;
        c->push(ev);
        closeConn(c);
        return;
    }
    SOCKET s = socket(ss.ss_family, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) {
        NetEvent ev;
        ev.type = "error";
        ev.message = "socket create failed";
        c->push(ev);
        closeConn(c);
        return;
    }
    if (connectTimeout(s, (sockaddr*)&ss, alen, timeoutMs) != 0) {
        closesocket(s);
        NetEvent ev;
        ev.type = "error";
        ev.message = "connect timeout/failed: " + host + ":" +
                     std::to_string(port);
        c->push(ev);
        closeConn(c);
        return;
    }
    // 握手请求
    std::string key = wsMakeKey();
    std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + host +
                      (port == 80 ? "" : ":" + std::to_string(port)) +
                      "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      "Sec-WebSocket-Key: " + key +
                      "\r\nSec-WebSocket-Version: 13\r\n\r\n";
    if (!sendAll(s, (const uint8_t*)req.data(), req.size())) {
        closesocket(s);
        NetEvent ev;
        ev.type = "error";
        ev.message = "handshake send failed";
        c->push(ev);
        closeConn(c);
        return;
    }
    // 响应头(读至\r\n\r\n, 上限8KB)
    std::string resp;
    resp.reserve(1024);
    while (resp.find("\r\n\r\n") == std::string::npos) {
        if (resp.size() > 8192) break;
        char buf[512];
        int r = ::recv(s, buf, sizeof(buf), 0);
        if (r <= 0) break;
        resp.append(buf, (size_t)r);
    }
    // 状态行验证101(不严格校验Sec-WebSocket-Accept: 无SHA1依赖;
    // 服务器正确性由上层协议自证)
    if (resp.size() < 12 || resp.compare(0, 9, "HTTP/1.1 ") != 0 ||
        resp.compare(9, 3, "101") != 0) {
        closesocket(s);
        NetEvent ev;
        ev.type = "error";
        ev.message = "handshake rejected: " +
                     resp.substr(0, std::min<size_t>(resp.size(), 64));
        c->push(ev);
        closeConn(c);
        return;
    }
    // 残余字节(响应头后已到帧数据)留在线内由recv循环读
    // (recv循环从socket继续读; 极少见服务器同包发帧——容忍丢弃提示)
    c->s = s;
    c->alive = true;
    {
        NetEvent ev;
        ev.type = "connect";
        c->push(ev);
    }
    wsRecvLoop(c);
}

// TCP客户端连接线程(连接成功→connect事件→recv循环)
void tcpConnectThread(std::shared_ptr<NetConn> c, std::string host, int port,
                      int timeoutMs) {
    sockaddr_storage ss;
    socklen_t alen = 0;
    if (!resolveAddr(host, port, ss, alen)) {
        NetEvent ev;
        ev.type = "error";
        ev.message = "resolve failed: " + host;
        c->push(ev);
        closeConn(c);
        return;
    }
    SOCKET s = socket(ss.ss_family, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) {
        NetEvent ev;
        ev.type = "error";
        ev.message = "socket create failed";
        c->push(ev);
        closeConn(c);
        return;
    }
    if (connectTimeout(s, (sockaddr*)&ss, alen, timeoutMs) != 0) {
        closesocket(s);
        NetEvent ev;
        ev.type = "error";
        ev.message = "connect timeout/failed: " + host + ":" +
                     std::to_string(port);
        c->push(ev);
        closeConn(c);
        return;
    }
    c->s = s;
    c->alive = true;
    {
        NetEvent ev;
        ev.type = "connect";
        c->push(ev);
    }
    // TCP字节流recv循环: 每块=一message事件(b64)
    while (!c->closing) {
        uint8_t buf[65536];
        int r = ::recv(c->s, (char*)buf, sizeof(buf), 0);
        if (r <= 0) break;
        NetEvent ev;
        ev.type = "message";
        ev.isText = false;
        ev.b64 = b64Enc(buf, (size_t)r);
        c->countRecv((size_t)r);
        c->push(ev);
    }
    NetEvent ev;
    ev.type = "close";
    c->push(ev);
    c->alive = false;
    SOCKET s2 = c->s.exchange(INVALID_SOCKET);
    if (s2 != INVALID_SOCKET) { shutdown(s2, 2); closesocket(s2); }
}

// TCP服务端accept线程: accept→新连接入池(accept事件)+独立recv线程
// (accepted conn 的 recv 线程由本线程再spawn — 简化为: accept循环内
//  std::thread(lambda) 分离执行 tcpServeRecv)
void tcpServeRecv(std::shared_ptr<NetConn> cli) {
    while (!cli->closing) {
        uint8_t buf[65536];
        int r = ::recv(cli->s, (char*)buf, sizeof(buf), 0);
        if (r <= 0) break;
        NetEvent ev;
        ev.type = "message";
        ev.isText = false;
        ev.b64 = b64Enc(buf, (size_t)r);
        cli->countRecv((size_t)r);
        cli->push(ev);
    }
    NetEvent ev;
    ev.type = "close";
    cli->push(ev);
    cli->alive = false;
    SOCKET s2 = cli->s.exchange(INVALID_SOCKET);
    if (s2 != INVALID_SOCKET) { shutdown(s2, 2); closesocket(s2); }
    // 服务端accepted连接结束时从池移除(保留listener)
    {
        std::lock_guard<std::mutex> lk(g_poolMu);
        g_pool.erase(cli->id);
    }
}

void tcpAcceptThread(std::shared_ptr<NetConn> srv) {
    while (!srv->closing) {
        sockaddr_storage peer{};
        socklen_t plen = sizeof(peer);
        SOCKET cs = accept(srv->s, (sockaddr*)&peer, &plen);
        if (cs == INVALID_SOCKET) {
            if (srv->closing) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        char ip[64] = "?";
        int pport = 0;
        if (peer.ss_family == AF_INET) {
            auto* a = (sockaddr_in*)&peer;
            inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));
            pport = ntohs(a->sin_port);
        } else if (peer.ss_family == AF_INET6) {
            auto* a = (sockaddr_in6*)&peer;
            inet_ntop(AF_INET6, &a->sin6_addr, ip, sizeof(ip));
            pport = ntohs(a->sin6_port);
        }
        auto cli = std::make_shared<NetConn>();
        cli->id = g_nextId.fetch_add(1);
        cli->kind = "tcp";
        cli->peer = std::string(ip) + ":" + std::to_string(pport);
        cli->s = cs;
        cli->alive = true;
        addConn(cli);
        NetEvent ev;
        ev.type = "accept";
        ev.connId = cli->id;
        ev.peer = cli->peer;
        srv->push(ev);
        // 客户端recv线程(#3115: 命名注册，wake=shutdown(SD_BOTH)解阻塞recv → 退出屏障回收)
        fcc::threads::spawn("net/recv", [cli] { tcpServeRecv(cli); },
                            [cli] { SOCKET s = cli->s.load(); if (s != INVALID_SOCKET) shutdown(s, SD_BOTH); });
    }
}

// ---- URL解析: ws://host[:port]/path → {host, port, path} ----
bool parseWsUrl(const std::string& url, std::string& host, int& port,
                std::string& path) {
    std::string u = url;
    if (u.rfind("ws://", 0) == 0) u = u.substr(5);
    else if (u.rfind("wss://", 0) == 0) return false;   // 无TLS
    else if (u.find("://") != std::string::npos) return false;
    size_t slash = u.find('/');
    std::string hp = (slash == std::string::npos) ? u : u.substr(0, slash);
    path = (slash == std::string::npos) ? "/" : u.substr(slash);
    if (hp.empty()) return false;
    size_t colon = hp.rfind(':');
    if (colon != std::string::npos && hp.find(']') == std::string::npos) {
        host = hp.substr(0, colon);
        port = atoi(hp.c_str() + colon + 1);
        if (port <= 0) port = 80;
    } else {
        host = hp;
        port = 80;
    }
    return !host.empty();
}

} // namespace

// ---- net 域入口 ----
bool rpcNet(const char* op, const nlohmann::json& args, nlohmann::json& out) {
    namespace j = nlohmann;
    if (!strcmp(op, "connect")) {
        if (!wsaEnsure()) {
            out["error"] = "connect: WSA init failed";
            return true;
        }
        std::string proto = args.value("proto", "tcp");
        std::string host;
        int port = 0;
        std::string path = "/";
        int timeoutMs = args.value("timeout_ms", 8000);
        if (proto == "ws") {
            std::string url = args.value("url", "");
            if (url.empty() && args.contains("host")) {
                // 也支持 {host, port} 构造 ws://host:port/
                host = args.value("host", "");
                port = args.value("port", 80);
                path = args.value("path", "/");
            } else if (!parseWsUrl(url, host, port, path)) {
                out["error"] =
                    "connect: bad url (expect ws://host[:port]/path)";
                return true;
            }
        } else if (proto == "tcp") {
            host = args.value("host", "");
            port = args.value("port", 0);
            if (host.empty() || port <= 0) {
                out["error"] = "connect: host/port required";
                return true;
            }
        } else {
            out["error"] = "connect: bad proto (tcp|ws)";
            return true;
        }
        auto c = std::make_shared<NetConn>();
        c->id = g_nextId.fetch_add(1);
        c->kind = proto;
        c->peer = host + ":" + std::to_string(port) +
                  (proto == "ws" ? path : "");
        addConn(c);
        // 握手/连接线程(#3115: 命名注册；connect 自带超时，退出屏障兜底回收)
        std::string h = host;
        fcc::threads::spawn("net/connect", [c, h, port, path, proto, timeoutMs] {
            if (proto == "ws") wsConnectThread(c, h, port, path, timeoutMs);
            else tcpConnectThread(c, h, port, timeoutMs);
        }, [c] { SOCKET s = c->s.load(); if (s != INVALID_SOCKET) shutdown(s, SD_BOTH); });
        out["ok"] = true;
        out["id"] = c->id;
        out["note"] = "async; poll net.poll";
        return true;
    }
    if (!strcmp(op, "listen")) {
        if (!wsaEnsure()) {
            out["error"] = "listen: WSA init failed";
            return true;
        }
        int port = args.value("port", 0);
        int backlog = args.value("backlog", 16);
        if (port <= 0) {
            out["error"] = "listen: port required";
            return true;
        }
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_ANY);
        sa.sin_port = htons((u_short)port);
        SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
        if (s == INVALID_SOCKET ||
            bind(s, (sockaddr*)&sa, sizeof(sa)) != 0 ||
            listen(s, backlog) != 0) {
            if (s != INVALID_SOCKET) closesocket(s);
            out["error"] = "listen: bind/listen failed (port in use?)";
            return true;
        }
        auto c = std::make_shared<NetConn>();
        c->id = g_nextId.fetch_add(1);
        c->kind = "listen";
        c->peer = "0.0.0.0:" + std::to_string(port);
        c->s = s;
        c->alive = true;
        addConn(c);
        // #3115: 命名注册（wake=shutdown 监听socket解阻塞accept → 退出屏障回收）
        fcc::threads::spawn("net/accept", [c] { tcpAcceptThread(c); },
                            [c] { SOCKET s = c->s.load(); if (s != INVALID_SOCKET) shutdown(s, SD_BOTH); });
        out["ok"] = true;
        out["id"] = c->id;
        return true;
    }
    if (!strcmp(op, "send")) {
        int id = args.value("id", 0);
        auto c = findConn(id);
        if (!c || !c->alive) {
            out["error"] = "send: no live connection " + std::to_string(id);
            return true;
        }
        std::vector<uint8_t> data;
        bool binary = args.value("binary", false);
        if (args.contains("data_b64")) {
            if (!b64Dec(args["data_b64"].get<std::string>(), data)) {
                out["error"] = "send: bad data_b64";
                return true;
            }
            binary = true;
        } else if (args.contains("data")) {
            std::string t = args["data"].get<std::string>();
            data.assign(t.begin(), t.end());
        } else {
            out["error"] = "send: data or data_b64 required";
            return true;
        }
        if (c->kind == "listen") {
            out["error"] = "send: cannot send on listener";
            return true;
        }
        bool ok;
        if (c->kind == "ws") {
            ok = wsSendFrame(c->s, binary ? 0x2 : 0x1, data.data(),
                             data.size());
        } else {
            ok = sendAll(c->s, data.data(), data.size());
        }
        if (ok) c->countSent(data.size());
        out["ok"] = ok;
        if (!ok) {
            out["error"] = "send: failed (connection closed?)";
            closeConn(c);
        }
        return true;
    }
    if (!strcmp(op, "poll")) {
        int id = args.value("id", 0);
        int maxEv = args.value("max", 256);
        j::json arr = j::json::array();
        int n = 0;
        std::lock_guard<std::mutex> lk(g_poolMu);
        for (auto& [cid, c] : g_pool) {
            if (id > 0 && cid != id) continue;
            std::lock_guard<std::mutex> lkc(c->mu);
            while (!c->inbox.empty() && n < maxEv) {
                NetEvent ev = std::move(c->inbox.front());
                c->inbox.pop_front();
                j::json e;
                e["conn"] = cid;
                e["type"] = ev.type;
                if (ev.type == "message") {
                    if (ev.isText) e["text"] = ev.text;
                    else e["b64"] = ev.b64;
                }
                if (ev.type == "accept") {
                    e["id"] = ev.connId;
                    e["peer"] = ev.peer;
                }
                if (!ev.message.empty()) e["message"] = ev.message;
                arr.push_back(std::move(e));
                n++;
            }
            if (n >= maxEv) break;
        }
        out["ok"] = true;
        out["events"] = std::move(arr);
        out["count"] = n;
        return true;
    }
    if (!strcmp(op, "close")) {
        int id = args.value("id", 0);
        if (id <= 0) {
            std::vector<std::shared_ptr<NetConn>> all;
            {
                std::lock_guard<std::mutex> lk(g_poolMu);
                for (auto& [cid, c] : g_pool) all.push_back(c);
            }
            for (auto& c : all) closeConn(c);
            out["ok"] = true;
            return true;
        }
        auto c = findConn(id);
        if (!c) {
            out["error"] = "close: unknown id " + std::to_string(id);
            return true;
        }
        // ws: 发close帧礼貌关闭(尽力)
        if (c->kind == "ws" && c->alive)
            wsSendFrame(c->s, 0x8, nullptr, 0);
        closeConn(c);
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "status")) {
        int id = args.value("id", 0);
        j::json arr = j::json::array();
        std::lock_guard<std::mutex> lk(g_poolMu);
        for (auto& [cid, c] : g_pool) {
            if (id > 0 && cid != id) continue;
            std::lock_guard<std::mutex> lkc(c->mu);
            j::json e;
            e["id"] = cid;
            e["kind"] = c->kind;
            e["peer"] = c->peer;
            e["alive"] = (bool)c->alive;
            e["sent"] = c->sent;
            e["recv"] = c->recvd;
            e["inbox"] = (int)c->inbox.size();
            arr.push_back(std::move(e));
        }
        out["ok"] = true;
        out["connections"] = std::move(arr);
        return true;
    }
    out["error"] = std::string("net: unknown op '") + op + "'";
    return true;
}

} // namespace fccrpc
