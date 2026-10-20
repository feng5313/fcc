#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "pay_channel.h"
#include "pay_crypto.h"
#include "net/net_http.h"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ws2_32.lib")

namespace pay {
namespace channel {

namespace {

std::mutex g_mx;
std::atomic<uint32_t> g_cancelGen{ 0 };
std::atomic<int> g_gwCalls{ 0 };

AlipayCreds g_ali;
PaypalCreds g_pp;
bool g_aliSet = false;
bool g_ppSet = false;

GatewayFn g_gw = nullptr;
DelayFn g_delay = nullptr;
OpenUrlFn g_openUrl = nullptr;
int g_pollIntervalMs = 2000;
int g_pollMax = 150;

LiveInfo g_live;

const char kAlipayGateway[] = "https:" "/" "/openapi.alipay.com/gateway.do";
const char kPaypalBase[] = "https:" "/" "/api-m.paypal.com";
const char kPaypalSandboxBase[] = "https:" "/" "/api-m.sandbox.paypal.com";
const char kPaypalHostedBtnDefault[] = "WAGJNGGMCPWXY";
const char kPaypalWebscr[] = "https:" "/" "/www.paypal.com/cgi-bin/webscr";

bool envFlag(const char* name) {
    char buf[8] = {};
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    return n > 0 && n < sizeof(buf) && buf[0] == '1' && buf[1] == 0;
}

// Orders API 基址：env FCC_PAY_SANDBOX=1 切沙箱（作者联调，凭据经
// FCC_PAY_CREDS_FILE 注入；沙箱凭据与 live 互不通用）
const char* paypalBase() {
    return envFlag("FCC_PAY_SANDBOX") ? kPaypalSandboxBase : kPaypalBase;
}

// 本地回环监听器：捕获 PayPal 托管按钮付款完成后重定向回来的 tx token。
// 本地收到的任何参数（st/amt/cc 等）一律不信，仅提取 tx 提交 PayPal PDT
// 接口验真（cmd=_notify-synch 由服务器返回真实交易数据）。
struct LoopbackListener {
    SOCKET s = INVALID_SOCKET;
    int port = 0;

    bool start() {
        WSADATA wd;
        static bool wsaInit = false;
        if (!wsaInit) {
            if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) return false;
            wsaInit = true;
        }
        s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return false;
        sockaddr_in a = {};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        if (bind(s, (sockaddr*)&a, sizeof(a)) != 0 || listen(s, 1) != 0) {
            stop();
            return false;
        }
        sockaddr_in b = {};
        int bl = sizeof(b);
        if (getsockname(s, (sockaddr*)&b, &bl) != 0) {
            stop();
            return false;
        }
        port = ntohs(b.sin_port);
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
        return true;
    }

    // waitMs 内探测连接；命中 → 读请求行 → 提取 tx= 查询参数 → 回 200 → true
    bool pollTx(uint32_t waitMs, std::string& outTx) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(s, &rd);
        timeval tv = { (long)(waitMs / 1000), (int)((waitMs % 1000) * 1000) };
        int r = select(0, &rd, nullptr, nullptr, &tv);
        if (r <= 0) return false;
        SOCKET c = accept(s, nullptr, nullptr);
        if (c == INVALID_SOCKET) return false;
        DWORD tmo = 1000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tmo, sizeof(tmo));
        char buf[2048];
        int n = recv(c, buf, sizeof(buf) - 1, 0);
        if (n <= 0) {
            closesocket(c);
            return false;
        }
        buf[n] = 0;
        std::string tx;
        const char* q = strstr(buf, "/pp-return?");
        if (q) {
            const char* p = strstr(q, "tx=");
            if (p) {
                p += 3;
                while (*p && *p != '&' && *p != ' ' && *p != '\r' && *p != '\n')
                    tx += *p++;
            }
        }
        static const char resp[] =
            "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
            "Connection: close\r\nContent-Length: 0\r\n\r\n";
        send(c, resp, (int)strlen(resp), 0);
        closesocket(c);
        if (tx.empty()) return false;
        outTx = tx;
        return true;
    }

    void stop() {
        if (s != INVALID_SOCKET) {
            closesocket(s);
            s = INVALID_SOCKET;
        }
    }
    ~LoopbackListener() { stop(); }
};

const char* b64Tab() {
    static const char t[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    return t;
}

std::string b64Encode(const uint8_t* data, size_t len) {
    std::string out;
    out.reserve((len + 2) / 3 * 4 + 4);
    size_t i = 0;
    for (; i + 2 < len; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16 | (uint32_t)data[i + 1] << 8 | data[i + 2];
        out += b64Tab()[(v >> 18) & 63];
        out += b64Tab()[(v >> 12) & 63];
        out += b64Tab()[(v >> 6) & 63];
        out += b64Tab()[v & 63];
    }
    if (i + 1 == len) {
        uint32_t v = (uint32_t)data[i] << 16;
        out += b64Tab()[(v >> 18) & 63];
        out += b64Tab()[(v >> 12) & 63];
        out += "==";
    } else if (i + 2 == len) {
        uint32_t v = (uint32_t)data[i] << 16 | (uint32_t)data[i + 1] << 8;
        out += b64Tab()[(v >> 18) & 63];
        out += b64Tab()[(v >> 12) & 63];
        out += b64Tab()[(v >> 6) & 63];
        out += '=';
    }
    return out;
}

int b64Val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

bool b64Decode(const std::string& in, std::vector<uint8_t>& out) {
    out.clear();
    uint32_t acc = 0;
    int bits = 0;
    for (char c : in) {
        if (c == '=') break;
        int v = b64Val(c);
        if (v < 0) continue;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((uint8_t)(acc >> bits));
        }
    }
    return !out.empty();
}

std::string urlEncode(const std::string& s) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~') {
            out += (char)c;
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

std::string nowTimestamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[32];
    snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return std::string(buf);
}

std::string centsToAmount(uint64_t cents) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%llu.%02llu",
             (unsigned long long)(cents / 100), (unsigned long long)(cents % 100));
    return std::string(buf);
}

std::string genOutTradeNo() {
    static std::atomic<uint32_t> s_seq{ 0 };
    SYSTEMTIME st;
    GetLocalTime(&st);
    uint8_t rnd[4] = {};
    paycrypto::randBytes(rnd, sizeof(rnd));
    uint32_t r = (uint32_t)rnd[0] << 24 | (uint32_t)rnd[1] << 16 |
                 (uint32_t)rnd[2] << 8 | rnd[3];
    r ^= s_seq.fetch_add(1) * 2654435761u + 1;
    char buf[48];
    snprintf(buf, sizeof(buf), "FCC%04u%02u%02u%02u%02u%02u%08x",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, r);
    return std::string(buf);
}

void publishLive(const LiveInfo& li) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_live = li;
}

bool cancelRaised(uint32_t flowGen) {
    return g_cancelGen.load(std::memory_order_acquire) != flowGen;
}

void defaultDelay(int ms) {
    uint32_t gen = g_cancelGen.load(std::memory_order_acquire);
    int waited = 0;
    while (waited < ms) {
        int chunk = ms - waited;
        if (chunk > 200) chunk = 200;
        Sleep(chunk);
        waited += chunk;
        if (g_cancelGen.load(std::memory_order_acquire) != gen) return;
    }
}

bool defaultOpenUrl(const std::string& url) {
    if (url.empty()) return false;
    int len = MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, nullptr, 0);
    if (len <= 0) return false;
    std::wstring w(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, &w[0], len);
    HINSTANCE h = ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return (INT_PTR)h > 32;
}

void doDelay(int ms) {
    DelayFn fn = g_delay;
    if (fn) { fn(ms); return; }
    defaultDelay(ms);
}

bool openBrowser(const std::string& url) {
    OpenUrlFn fn = g_openUrl;
    if (fn) return fn(url);
    return defaultOpenUrl(url);
}

int mockGateway(const GatewayRequest& gr, std::string& body);

int gwCall(const GatewayRequest& gr, std::string& body) {
    g_gwCalls.fetch_add(1);
    GatewayFn fn = g_gw;
    if (fn) {
        body.clear();
        return fn(gr, body);
    }
    if (envFlag("FCC_PAY_MOCK_ALIPAY") || envFlag("FCC_PAY_MOCK_PAYPAL") ||
        envFlag("FCC_PAY_MOCK")) {
        body.clear();
        return mockGateway(gr, body);
    }
    net::HttpHeaders hdrs;
    if (!gr.contentType.empty()) hdrs.emplace_back("Content-Type", gr.contentType);
    if (!gr.authHeader.empty()) hdrs.emplace_back("Authorization", gr.authHeader);
    net::HttpResult r;
    if (gr.method == "GET") {
        r = net::get(gr.url, hdrs, 15000);
    } else {
        r = net::post(gr.url, gr.body, hdrs, 15000);
    }
    body = r.body;
    return (int)r.status;
}

bool extractSignedPart(const std::string& body, const char* nodeKey,
                       std::string& part) {
    std::string key = std::string("\"") + nodeKey + "\"";
    size_t k = body.find(key);
    if (k == std::string::npos) return false;
    size_t brace = body.find('{', k + key.size());
    if (brace == std::string::npos) return false;
    int depth = 0;
    bool inStr = false;
    for (size_t i = brace; i < body.size(); i++) {
        char c = body[i];
        if (inStr) {
            if (c == '\\') { i++; continue; }
            if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') { inStr = true; continue; }
        if (c == '{') { depth++; continue; }
        if (c == '}') {
            depth--;
            if (depth == 0) {
                part = body.substr(brace, i - brace + 1);
                return true;
            }
        }
    }
    return false;
}

uint8_t gExp[512];
uint8_t gLog[256];
bool gGfInit = false;

void gfInit() {
    if (gGfInit) return;
    uint8_t x = 1;
    for (int i = 0; i < 255; i++) {
        gExp[i] = x;
        gLog[x] = (uint8_t)i;
        uint8_t nx = (uint8_t)(x << 1);
        if (x & 0x80) nx = (uint8_t)(nx ^ 0x1D);
        x = nx;
    }
    for (int i = 255; i < 512; i++) gExp[i] = gExp[i - 255];
    gGfInit = true;
}

uint8_t gfMul(uint8_t a, uint8_t b) {
    if (!a || !b) return 0;
    return gExp[(int)gLog[a] + (int)gLog[b]];
}

std::vector<uint8_t> rsGen(int ecLen) {
    std::vector<uint8_t> g(ecLen + 1, 0);
    g[0] = 1;
    for (int i = 0; i < ecLen; i++) {
        for (int j = i; j >= 0; j--) {
            g[j + 1] = (uint8_t)(g[j + 1] ^ gfMul(g[j], gExp[i]));
        }
    }
    return g;
}

std::vector<uint8_t> rsEncode(const std::vector<uint8_t>& data, int ecLen) {
    std::vector<uint8_t> gen = rsGen(ecLen);
    std::vector<uint8_t> res(ecLen, 0);
    for (uint8_t b : data) {
        uint8_t factor = (uint8_t)(b ^ res[0]);
        for (int i = 0; i + 1 < ecLen; i++) res[i] = res[i + 1];
        res[ecLen - 1] = 0;
        if (factor) {
            for (int i = 0; i < ecLen; i++)
                res[i] = (uint8_t)(res[i] ^ gfMul(gen[i + 1], factor));
        }
    }
    return res;
}

struct QrSpec { int ec; int g1; int d1; int g2; int d2; };

const QrSpec kEcTable[10][2] = {
    { { 7, 1, 19, 0, 0 },   { 10, 1, 16, 0, 0 } },
    { { 10, 1, 34, 0, 0 },  { 16, 1, 28, 0, 0 } },
    { { 15, 1, 55, 0, 0 },  { 26, 1, 44, 0, 0 } },
    { { 20, 1, 80, 0, 0 },  { 18, 2, 32, 0, 0 } },
    { { 26, 1, 108, 0, 0 }, { 24, 2, 43, 0, 0 } },
    { { 18, 2, 68, 0, 0 },  { 16, 4, 27, 0, 0 } },
    { { 20, 2, 78, 0, 0 },  { 18, 4, 31, 0, 0 } },
    { { 24, 2, 97, 0, 0 },  { 22, 2, 38, 2, 39 } },
    { { 30, 2, 116, 0, 0 }, { 22, 3, 36, 2, 37 } },
    { { 18, 2, 68, 2, 69 }, { 26, 4, 43, 1, 44 } },
};

const int kAlignCount[11] = { 0, 0, 2, 2, 2, 2, 2, 3, 3, 3, 3 };
const int kAlignPos[11][3] = {
    { 0, 0, 0 },   { 0, 0, 0 },   { 6, 18, 0 },  { 6, 22, 0 },
    { 6, 26, 0 },  { 6, 30, 0 },  { 6, 34, 0 },  { 6, 22, 38 },
    { 6, 24, 42 }, { 6, 26, 46 }, { 6, 28, 50 },
};

struct BitW {
    std::vector<uint8_t> bytes;
    uint32_t acc = 0;
    int nbits = 0;
    void u32(uint32_t v, int n) {
        for (int i = n - 1; i >= 0; i--) {
            acc = (acc << 1) | ((v >> i) & 1u);
            nbits++;
            if (nbits == 8) {
                bytes.push_back((uint8_t)acc);
                acc = 0;
                nbits = 0;
            }
        }
    }
    void alignByte() {
        if (nbits) { bytes.push_back((uint8_t)acc); acc = 0; nbits = 0; }
    }
};

bool encodeDataCodewords(const std::string& text, int ver, int levelIdx,
                         std::vector<uint8_t>& cw) {
    const QrSpec& sp = kEcTable[ver - 1][levelIdx];
    int dataCw = sp.d1 * sp.g1 + sp.d2 * sp.g2;
    int countBits = ver <= 9 ? 8 : 16;
    long long used = 4 + countBits + 8LL * (long long)text.size();
    if (used > (long long)dataCw * 8) return false;
    BitW bw;
    bw.u32(4, 4);
    bw.u32((uint32_t)text.size(), countBits);
    for (unsigned char c : text) bw.u32(c, 8);
    int room = dataCw * 8 - (int)used;
    int term = room < 4 ? room : 4;
    if (term > 0) bw.u32(0, term);
    bw.alignByte();
    bool alt = true;
    while ((int)bw.bytes.size() < dataCw) {
        bw.bytes.push_back(alt ? (uint8_t)0xEC : (uint8_t)0x11);
        alt = !alt;
    }
    cw = bw.bytes;
    cw.resize(dataCw);
    return true;
}

std::vector<uint8_t> interleaveBlocks(const std::vector<uint8_t>& data,
                                      const QrSpec& sp) {
    int nb = sp.g1 + sp.g2;
    std::vector<std::vector<uint8_t>> blk(nb), ecc(nb);
    size_t off = 0;
    for (int b = 0; b < nb; b++) {
        int dl = b < sp.g1 ? sp.d1 : sp.d2;
        blk[b].assign(data.begin() + (long)off, data.begin() + (long)(off + dl));
        off += (size_t)dl;
        ecc[b] = rsEncode(blk[b], sp.ec);
    }
    std::vector<uint8_t> out;
    out.reserve(data.size() + (size_t)nb * (size_t)sp.ec);
    int maxD = sp.d1 > sp.d2 ? sp.d1 : sp.d2;
    for (int i = 0; i < maxD; i++)
        for (int b = 0; b < nb; b++)
            if (i < (int)blk[b].size()) out.push_back(blk[b][i]);
    for (int i = 0; i < sp.ec; i++)
        for (int b = 0; b < nb; b++) out.push_back(ecc[b][i]);
    return out;
}

struct QrMat {
    int size = 0;
    std::vector<uint8_t> mod;
    std::vector<uint8_t> fn;
    void init(int ver) {
        size = 17 + 4 * ver;
        mod.assign((size_t)size * size, 0);
        fn.assign((size_t)size * size, 0);
    }
    bool get(int x, int y) const { return mod[(size_t)y * size + x] != 0; }
    void setFn(int x, int y, bool dark) {
        mod[(size_t)y * size + x] = dark ? 1 : 0;
        fn[(size_t)y * size + x] = 1;
    }
    bool isFn(int x, int y) const { return fn[(size_t)y * size + x] != 0; }
    void set(int x, int y, bool dark) { mod[(size_t)y * size + x] = dark ? 1 : 0; }
};

bool getBitU32(uint32_t v, int i) { return ((v >> i) & 1u) != 0; }

bool maskFormula(int msk, int x, int y) {
    switch (msk) {
    case 0: return (x + y) % 2 == 0;
    case 1: return y % 2 == 0;
    case 2: return x % 3 == 0;
    case 3: return (x + y) % 3 == 0;
    case 4: return (x / 3 + y / 2) % 2 == 0;
    case 5: return x * y % 2 + x * y % 3 == 0;
    case 6: return (x * y % 2 + x * y % 3) % 2 == 0;
    default: return ((x + y) % 2 + x * y % 3) % 2 == 0;
    }
}

void drawFinder(QrMat& m, int cx, int cy) {
    for (int dy = -4; dy <= 4; dy++) {
        for (int dx = -4; dx <= 4; dx++) {
            int dist = dx < 0 ? -dx : dx;
            int dyAbs = dy < 0 ? -dy : dy;
            if (dyAbs > dist) dist = dyAbs;
            int x = cx + dx, y = cy + dy;
            if (x < 0 || x >= m.size || y < 0 || y >= m.size) continue;
            m.setFn(x, y, dist != 2 && dist != 4);
        }
    }
}

void drawFunctionPatterns(QrMat& m, int ver, int levelIdx, int msk) {
    int n = m.size;
    drawFinder(m, 3, 3);
    drawFinder(m, n - 4, 3);
    drawFinder(m, 3, n - 4);
    for (int i = 8; i < n - 8; i++) {
        bool dark = (i % 2) == 0;
        m.setFn(i, 6, dark);
        m.setFn(6, i, dark);
    }
    int ac = kAlignCount[ver];
    const int* ap = kAlignPos[ver];
    for (int ai = 0; ai < ac; ai++) {
        for (int aj = 0; aj < ac; aj++) {
            int cx = ap[ai], cy = ap[aj];
            if ((cx == 6 && cy == 6) || (cx == 6 && cy == ap[ac - 1]) ||
                (cx == ap[ac - 1] && cy == 6))
                continue;
            for (int dy = -2; dy <= 2; dy++) {
                for (int dx = -2; dx <= 2; dx++) {
                    int dist = dx < 0 ? -dx : dx;
                    int dyAbs = dy < 0 ? -dy : dy;
                    if (dyAbs > dist) dist = dyAbs;
                    m.setFn(cx + dx, cy + dy, dist != 1);
                }
            }
        }
    }
    int levelBits = levelIdx == 0 ? 1 : 0;
    int data5 = (levelBits << 3) | msk;
    uint32_t rem = (uint32_t)data5;
    for (int i = 0; i < 10; i++)
        rem = (rem << 1) ^ ((rem >> 9) * 0x537u);
    uint32_t bits = (((uint32_t)data5 << 10) | rem) ^ 0x5412u;
    for (int i = 0; i <= 5; i++) m.setFn(8, i, getBitU32(bits, i));
    m.setFn(8, 7, getBitU32(bits, 6));
    m.setFn(8, 8, getBitU32(bits, 7));
    m.setFn(7, 8, getBitU32(bits, 8));
    for (int i = 9; i < 15; i++) m.setFn(14 - i, 8, getBitU32(bits, i));
    for (int i = 0; i < 8; i++) m.setFn(n - 1 - i, 8, getBitU32(bits, i));
    for (int i = 8; i < 15; i++) m.setFn(8, n - 15 + i, getBitU32(bits, i));
    m.setFn(8, n - 8, true);
    if (ver >= 7) {
        uint32_t vrem = (uint32_t)ver;
        for (int i = 0; i < 12; i++)
            vrem = (vrem << 1) ^ ((vrem >> 11) * 0x1F25u);
        uint32_t vbits = ((uint32_t)ver << 12) | vrem;
        for (int i = 0; i < 18; i++) {
            bool bit = getBitU32(vbits, i);
            int a = n - 11 + i % 3;
            int b = i / 3;
            m.setFn(a, b, bit);
            m.setFn(b, a, bit);
        }
    }
}

void drawCodewords(QrMat& m, const std::vector<uint8_t>& cw) {
    int n = m.size;
    size_t i = 0;
    size_t total = cw.size() * 8;
    for (int right = n - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < n; vert++) {
            for (int j = 0; j < 2; j++) {
                int x = right - j;
                bool up = ((right + 1) & 2) == 0;
                int y = up ? n - 1 - vert : vert;
                if (!m.isFn(x, y) && i < total) {
                    m.set(x, y, ((cw[i >> 3] >> (7 - (int)(i & 7))) & 1) != 0);
                    i++;
                }
            }
        }
    }
}

void applyMask(QrMat& m, int msk) {
    for (int y = 0; y < m.size; y++) {
        for (int x = 0; x < m.size; x++) {
            if (m.isFn(x, y)) continue;
            if (maskFormula(msk, x, y)) m.set(x, y, !m.get(x, y));
        }
    }
}

int penaltyScore(const QrMat& m) {
    int n = m.size;
    int pen = 0;
    int dark = 0;
    for (int y = 0; y < n; y++) {
        int run = 1;
        for (int x = 1; x < n; x++) {
            if (m.get(x, y) == m.get(x - 1, y)) run++;
            else {
                if (run >= 5) pen += 3 + run - 5;
                run = 1;
            }
        }
        if (run >= 5) pen += 3 + run - 5;
    }
    for (int x = 0; x < n; x++) {
        int run = 1;
        for (int y = 1; y < n; y++) {
            if (m.get(x, y) == m.get(x, y - 1)) run++;
            else {
                if (run >= 5) pen += 3 + run - 5;
                run = 1;
            }
        }
        if (run >= 5) pen += 3 + run - 5;
    }
    for (int y = 0; y + 1 < n; y++) {
        for (int x = 0; x + 1 < n; x++) {
            bool a = m.get(x, y);
            if (a == m.get(x + 1, y) && a == m.get(x, y + 1) && a == m.get(x + 1, y + 1))
                pen += 3;
        }
    }
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++)
            if (m.get(x, y)) dark++;
    int total = n * n;
    int k = (dark * 100) / total;
    int dev = k >= 50 ? k - 50 : 50 - k;
    pen += (dev / 5) * 10;
    static const bool p1[11] = { false, false, false, false, true, false, true, true, true, false, true };
    static const bool p2[11] = { true, false, true, true, true, false, true, false, false, false, false };
    for (int y = 0; y < n; y++) {
        for (int i = 0; i + 10 < n; i++) {
            bool m1 = true, m2 = true;
            for (int j = 0; j < 11; j++) {
                bool b = m.get(i + j, y);
                if (b != p1[j]) m1 = false;
                if (b != p2[j]) m2 = false;
            }
            if (m1) pen += 40;
            if (m2) pen += 40;
        }
    }
    for (int x = 0; x < n; x++) {
        for (int i = 0; i + 10 < n; i++) {
            bool m1 = true, m2 = true;
            for (int j = 0; j < 11; j++) {
                bool b = m.get(x, i + j);
                if (b != p1[j]) m1 = false;
                if (b != p2[j]) m2 = false;
            }
            if (m1) pen += 40;
            if (m2) pen += 40;
        }
    }
    return pen;
}

void buildMatrix(const std::string& text, int ver, int levelIdx, int msk,
                 QrMat& m) {
    std::vector<uint8_t> cw;
    encodeDataCodewords(text, ver, levelIdx, cw);
    std::vector<uint8_t> all = interleaveBlocks(cw, kEcTable[ver - 1][levelIdx]);
    m.init(ver);
    drawFunctionPatterns(m, ver, levelIdx, 0);
    drawCodewords(m, all);
    applyMask(m, msk);
    drawFunctionPatterns(m, ver, levelIdx, msk);
}

bool alipaySignAndPost(const AlipayCreds& creds,
                       const std::map<std::string, std::string>& params,
                       std::string& bodyOut, int& statusOut) {
    std::map<std::string, std::string> ps = params;
    std::string signBase;
    for (const auto& kv : ps) {
        if (kv.first == "sign" || kv.first == "sign_type" || kv.second.empty())
            continue;
        if (!signBase.empty()) signBase += '&';
        signBase += kv.first + '=' + kv.second;
    }
    std::vector<uint8_t> sig;
    if (!rsa::signSha256Pkcs1(creds.appPrivateKeyPkcs8Pem,
                              (const uint8_t*)signBase.data(), signBase.size(), sig)) {
        statusOut = -1;
        return false;
    }
    ps["sign"] = b64Encode(sig.data(), sig.size());
    ps["sign_type"] = "RSA2";
    std::string body;
    for (const auto& kv : ps) {
        if (!body.empty()) body += '&';
        body += urlEncode(kv.first) + '=' + urlEncode(kv.second);
    }
    GatewayRequest gr;
    gr.url = kAlipayGateway;
    gr.method = "POST";
    gr.body = body;
    gr.contentType = "application/x-www-form-urlencoded";
    statusOut = gwCall(gr, bodyOut);
    return true;
}

struct MockKeys {
    std::string pkcs8Pem;
    std::string spkiPem;
};

std::string pemWrap(const std::vector<uint8_t>& der, const char* label) {
    std::string b = b64Encode(der.data(), der.size());
    std::string out = std::string("-----BEGIN ") + label + "-----\n";
    for (size_t i = 0; i < b.size(); i += 64) {
        out += b.substr(i, 64);
        out += '\n';
    }
    out += std::string("-----END ") + label + "-----\n";
    return out;
}

bool mockKeyPair(MockKeys& out) {
    static MockKeys cached;
    static bool ready = false;
    static std::mutex mx;
    std::lock_guard<std::mutex> lk(mx);
    if (ready) { out = cached; return true; }
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_RSA_ALGORITHM,
                                                    nullptr, 0)))
        return false;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    bool ok = false;
    do {
        if (!BCRYPT_SUCCESS(BCryptGenerateKeyPair(hAlg, &hKey, 2048, 0))) break;
        if (!BCRYPT_SUCCESS(BCryptFinalizeKeyPair(hKey, 0))) break;
        DWORD cbFull = 0, cbPub = 0, cbIgn = 0;
        if (!BCRYPT_SUCCESS(BCryptExportKey(hKey, nullptr, BCRYPT_RSAFULLPRIVATE_BLOB,
                                            nullptr, 0, &cbFull, 0)))
            break;
        if (!BCRYPT_SUCCESS(BCryptExportKey(hKey, nullptr, BCRYPT_RSAPUBLIC_BLOB,
                                            nullptr, 0, &cbPub, 0)))
            break;
        std::vector<uint8_t> full(cbFull), pub(cbPub);
        if (!BCRYPT_SUCCESS(BCryptExportKey(hKey, nullptr, BCRYPT_RSAFULLPRIVATE_BLOB,
                                            full.data(), cbFull, &cbIgn, 0)))
            break;
        if (!BCRYPT_SUCCESS(BCryptExportKey(hKey, nullptr, BCRYPT_RSAPUBLIC_BLOB,
                                            pub.data(), cbPub, &cbIgn, 0)))
            break;
        BCRYPT_RSAKEY_BLOB* kb = (BCRYPT_RSAKEY_BLOB*)full.data();
        const uint8_t* e = full.data() + sizeof(BCRYPT_RSAKEY_BLOB);
        const uint8_t* n = e + kb->cbPublicExp;
        const uint8_t* d = n + kb->cbModulus;
        const uint8_t* p1 = d + kb->cbModulus;
        const uint8_t* p2 = p1 + kb->cbPrime1;
        const uint8_t* e1 = p2 + kb->cbPrime2;
        const uint8_t* e2 = e1 + kb->cbPrime1;
        const uint8_t* cft = e2 + kb->cbPrime2;
        std::vector<uint8_t> ev(e, e + kb->cbPublicExp);
        std::vector<uint8_t> nv(n, n + kb->cbModulus);
        std::vector<uint8_t> dv(d, d + kb->cbModulus);
        std::vector<uint8_t> p1v(p1, p1 + kb->cbPrime1);
        std::vector<uint8_t> p2v(p2, p2 + kb->cbPrime2);
        std::vector<uint8_t> dpv(e1, e1 + kb->cbPrime1);
        std::vector<uint8_t> dqv(e2, e2 + kb->cbPrime2);
        std::vector<uint8_t> qiv(cft, cft + kb->cbPrime1);
        std::vector<uint8_t> pk8;
        if (!der::buildPkcs8Rsa(nv, ev, dv, p1v, p2v, dpv, dqv, qiv, pk8)) break;
        std::vector<uint8_t> spki;
        if (!der::buildSpkiRsa(nv, ev, spki)) break;
        cached.pkcs8Pem = pemWrap(pk8, "PRIVATE KEY");
        cached.spkiPem = pemWrap(spki, "PUBLIC KEY");
        ready = true;
        ok = true;
        out = cached;
    } while (0);
    if (hKey) BCryptDestroyKey(hKey);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

AlipayCreds mockAlipayCreds() {
    AlipayCreds c;
    c.appId = "2026000000000000";
    MockKeys k;
    if (mockKeyPair(k)) {
        c.appPrivateKeyPkcs8Pem = k.pkcs8Pem;
        c.alipayPublicKeyPem = k.spkiPem;
    }
    return c;
}

std::string mockSign(const std::string& inner) {
    MockKeys k;
    if (!mockKeyPair(k)) return std::string();
    std::vector<uint8_t> sig;
    if (!rsa::signSha256Pkcs1(k.pkcs8Pem, (const uint8_t*)inner.data(), inner.size(),
                              sig))
        return std::string();
    return b64Encode(sig.data(), sig.size());
}

std::string mockQrUrl() {
    uint8_t rnd[8] = {};
    paycrypto::randBytes(rnd, sizeof(rnd));
    char hex[24];
    snprintf(hex, sizeof(hex), "%02x%02x%02x%02x%02x%02x%02x%02x", rnd[0], rnd[1],
             rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7]);
    return std::string("https:") + "/" + "/qr.alipay.com/mock" + hex;
}

std::atomic<int> g_mockAliQuery{ 0 };
std::atomic<int> g_mockPpPoll{ 0 };

int mockGateway(const GatewayRequest& gr, std::string& body) {
    if (gr.url.find("gateway.do") != std::string::npos) {
        std::string inner;
        if (gr.body.find("alipay.trade.precreate") != std::string::npos) {
            g_mockAliQuery.store(0);
            inner = "{\"code\":\"10000\",\"msg\":\"Success\",\"qr_code\":\"" +
                    mockQrUrl() + "\"}";
            std::string sig = mockSign(inner);
            body = "{\"alipay_trade_precreate_response\":" + inner + ",\"sign\":\"" +
                   sig + "\"}";
            return 200;
        }
        int q = g_mockAliQuery.fetch_add(1) + 1;
        if (q < 3) {
            inner = "{\"code\":\"40004\",\"msg\":\"Trade Not Exist\","
                    "\"sub_code\":\"ACQ.TRADE_NOT_EXIST\",\"out_trade_no\":\"MOCK\"}";
            body = "{\"alipay_trade_query_response\":" + inner + "}";
            return 200;
        }
        inner = "{\"code\":\"10000\",\"msg\":\"Success\",\"out_trade_no\":\"MOCK\","
                "\"trade_status\":\"TRADE_SUCCESS\"}";
        std::string sig = mockSign(inner);
        body = "{\"alipay_trade_query_response\":" + inner + ",\"sign\":\"" + sig +
               "\"}";
        return 200;
    }
    if (gr.url.find("/v1/oauth2/token") != std::string::npos) {
        body = "{\"access_token\":\"MOCK_TOKEN_21\",\"token_type\":\"Bearer\","
               "\"expires_in\":3200}";
        return 200;
    }
    if (gr.url.find("/v2/checkout/orders") != std::string::npos) {
        if (gr.method == "POST" && gr.url.find("/capture") == std::string::npos) {
            g_mockPpPoll.store(0);
            body = "{\"id\":\"MOCKORD9F21\",\"status\":\"CREATED\",\"links\":["
                   "{\"href\":\"https:" "/" "/www.sandbox.paypal.com/checkoutnow?token=MOCKORD9F21\",\"rel\":\"approve\"}]}";
            return 201;
        }
        if (gr.url.find("/capture") != std::string::npos) {
            body = "{\"id\":\"MOCKORD9F21\",\"status\":\"COMPLETED\"}";
            return 201;
        }
        int q = g_mockPpPoll.fetch_add(1) + 1;
        if (q < 3) {
            body = "{\"id\":\"MOCKORD9F21\",\"status\":\"CREATED\"}";
        } else {
            body = "{\"id\":\"MOCKORD9F21\",\"status\":\"APPROVED\"}";
        }
        return 200;
    }
    body = "{}";
    return 404;
}

TransferOutcome alipayFlow(const ChannelRequest& req, uint32_t flowGen) {
    bool mock = mockAlipayEnabled();
    AlipayCreds creds;
    if (mock) {
        creds = mockAlipayCreds();
    } else {
        std::lock_guard<std::mutex> lk(g_mx);
        creds = g_aliSet ? g_ali : AlipayCreds();
    }
    LiveInfo live;
    live.active = true;
    live.kind = 0;
    live.phase = 0;
    live.amountCents = req.amountCents;
    live.pollMax = g_pollMax;
    live.outTradeNo = genOutTradeNo();
    publishLive(live);

    std::map<std::string, std::string> pre;
    pre["app_id"] = creds.appId;
    pre["method"] = "alipay.trade.precreate";
    pre["format"] = "JSON";
    pre["charset"] = "utf-8";
    pre["sign_type"] = "RSA2";
    pre["timestamp"] = nowTimestamp();
    pre["version"] = "1.0";
    pre["biz_content"] = "{\"out_trade_no\":\"" + live.outTradeNo +
                         "\",\"total_amount\":\"" + centsToAmount(req.amountCents) +
                         "\",\"subject\":\"fcc support\"}";
    std::string body;
    int st = 0;
    if (!alipaySignAndPost(creds, pre, body, st)) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Fail;
    }
    if (st == 0) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Timeout;
    }
    if (st < 200 || st >= 300) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Fail;
    }
    nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.contains("alipay_trade_precreate_response")) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Fail;
    }
    const auto& resp = j["alipay_trade_precreate_response"];
    if (!resp.contains("code") || resp["code"].get<std::string>() != "10000" ||
        !resp.contains("qr_code")) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Fail;
    }
    std::string signedPart;
    std::vector<uint8_t> sigBytes;
    bool sigOk = false;
    if (extractSignedPart(body, "alipay_trade_precreate_response", signedPart) &&
        j.contains("sign")) {
        std::string sigStr = j["sign"].get<std::string>();
        if (b64Decode(sigStr, sigBytes)) {
            sigOk = rsa::verifySha256Pkcs1(
                creds.alipayPublicKeyPem, (const uint8_t*)signedPart.data(),
                signedPart.size(), sigBytes.data(), sigBytes.size());
        }
    }
    if (!sigOk) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Fail;
    }
    live.qrPayload = resp["qr_code"].get<std::string>();
    std::vector<uint8_t> qm;
    int qside = 0;
    if (!qr::encode(live.qrPayload, true, qm, qside)) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Fail;
    }
    live.qrModules = std::move(qm);
    live.qrSide = qside;
    live.phase = 1;
    publishLive(live);
    live.phase = 2;

    int netErr = 0;
    int bizErr = 0;
    for (int i = 0; i < g_pollMax; i++) {
        if (cancelRaised(flowGen)) {
            live.active = false;
            publishLive(live);
            return TransferOutcome::Fail;
        }
        doDelay(g_pollIntervalMs);
        if (cancelRaised(flowGen)) {
            live.active = false;
            publishLive(live);
            return TransferOutcome::Fail;
        }
        std::map<std::string, std::string> q;
        q["app_id"] = creds.appId;
        q["method"] = "alipay.trade.query";
        q["format"] = "JSON";
        q["charset"] = "utf-8";
        q["sign_type"] = "RSA2";
        q["timestamp"] = nowTimestamp();
        q["version"] = "1.0";
        q["biz_content"] = "{\"out_trade_no\":\"" + live.outTradeNo + "\"}";
        std::string qbody;
        int qs = 0;
        if (!alipaySignAndPost(creds, q, qbody, qs)) {
            live.active = false;
            publishLive(live);
            return TransferOutcome::Fail;
        }
        live.polls = i + 1;
        if (qs == 0) {
            netErr++;
            publishLive(live);
            if (netErr >= 3) {
                live.active = false;
                publishLive(live);
                return TransferOutcome::Timeout;
            }
            continue;
        }
        netErr = 0;
        if (qs < 200 || qs >= 300) {
            live.active = false;
            publishLive(live);
            return TransferOutcome::Fail;
        }
        nlohmann::json jq = nlohmann::json::parse(qbody, nullptr, false);
        if (jq.is_discarded() || !jq.contains("alipay_trade_query_response")) {
            bizErr++;
            publishLive(live);
            if (bizErr >= 3) {
                live.active = false;
                publishLive(live);
                return TransferOutcome::Fail;
            }
            continue;
        }
        const auto& qr_ = jq["alipay_trade_query_response"];
        std::string code = qr_.contains("code") ? qr_["code"].get<std::string>() : "";
        if (code == "10000") {
            std::string ts = qr_.contains("trade_status")
                                 ? qr_["trade_status"].get<std::string>()
                                 : "";
            if (ts == "TRADE_SUCCESS" || ts == "TRADE_FINISHED") {
                std::string part2;
                std::vector<uint8_t> sb2;
                bool ok2 = false;
                if (extractSignedPart(qbody, "alipay_trade_query_response", part2) &&
                    jq.contains("sign")) {
                    std::string s2 = jq["sign"].get<std::string>();
                    if (b64Decode(s2, sb2)) {
                        ok2 = rsa::verifySha256Pkcs1(
                            creds.alipayPublicKeyPem, (const uint8_t*)part2.data(),
                            part2.size(), sb2.data(), sb2.size());
                    }
                }
                live.active = false;
                publishLive(live);
                return ok2 ? TransferOutcome::Ok : TransferOutcome::Fail;
            }
            if (ts == "TRADE_CLOSED") {
                live.active = false;
                publishLive(live);
                return TransferOutcome::Fail;
            }
        } else if (code != "40004") {
            bizErr++;
            publishLive(live);
            if (bizErr >= 3) {
                live.active = false;
                publishLive(live);
                return TransferOutcome::Fail;
            }
        }
        publishLive(live);
    }
    live.active = false;
    publishLive(live);
    return TransferOutcome::Timeout;
}

// PDT 响应解析：SUCCESS 首行 + 逐行 key=value；提取字段并核对
// payment_status=Completed / mc_gross=应付金额 / mc_currency=USD / invoice=本次单号
bool pdtVerify(const std::string& resp, const std::string& invoiceNo,
               uint64_t amountCents, std::string& failReason) {
    size_t nl = resp.find_first_of("\r\n");
    std::string head = nl == std::string::npos ? resp : resp.substr(0, nl);
    if (head != "SUCCESS") {
        failReason = "pdt-reject";
        return false;
    }
    std::map<std::string, std::string> kv;
    size_t pos = nl;
    while (pos != std::string::npos && pos < resp.size()) {
        size_t e = resp.find_first_of("\r\n", pos);
        std::string line = resp.substr(pos == 0 ? 0 : pos,
                                        e == std::string::npos ? std::string::npos : e - pos);
        pos = e == std::string::npos ? std::string::npos : e + 1;
        // 跳过开头的换行残段
        size_t bs = line.find_first_not_of("\r\n");
        if (bs == std::string::npos) continue;
        line = line.substr(bs);
        size_t eq = line.find('=');
        if (eq != std::string::npos)
            kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    auto it = kv.find("payment_status");
    if (it == kv.end() || it->second != "Completed") {
        failReason = "status";
        return false;
    }
    char amt[32];
    snprintf(amt, sizeof(amt), "%llu.%02llu",
             (unsigned long long)(amountCents / 100),
             (unsigned long long)(amountCents % 100));
    it = kv.find("mc_gross");
    if (it == kv.end() || it->second != amt) {
        failReason = "amount";
        return false;
    }
    it = kv.find("mc_currency");
    if (it == kv.end() || it->second != "USD") {
        failReason = "currency";
        return false;
    }
    it = kv.find("invoice");
    if (it == kv.end() || it->second != invoiceNo) {
        failReason = "invoice";
        return false;
    }
    return true;
}

TransferOutcome paypalHostedFlow(const ChannelRequest& req, uint32_t flowGen,
                                 const std::string& buttonId,
                                 const std::string& pdtToken) {
    LiveInfo live;
    live.active = true;
    live.kind = 1;
    live.phase = 3;
    live.amountCents = req.amountCents;
    live.pollMax = g_pollMax;
    live.outTradeNo = genOutTradeNo();

    // 无 PDT 验真令牌 → 通道未配置：诚实失败，绝不落账
    if (pdtToken.empty()) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Fail;
    }

    LoopbackListener lb;
    if (!lb.start()) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Fail;
    }
    char retUrl[96];
    snprintf(retUrl, sizeof(retUrl), "http://127.0.0.1:%d/pp-return", lb.port);
    live.approveUrl = std::string(kPaypalWebscr) +
        "?cmd=_s-xclick&hosted_button_id=" + urlEncode(buttonId) +
        "&currency_code=USD&amount=" + urlEncode(centsToAmount(req.amountCents)) +
        "&invoice=" + urlEncode(live.outTradeNo) +
        "&return=" + urlEncode(retUrl) + "&rm=1" +
        "&charset=utf-8&no_shipping=1";
    publishLive(live);
    if (!openBrowser(live.approveUrl)) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Fail;
    }

    // 轮询回跳（短 select 探测 + 间隔休眠；预算耗尽=Timeout）
    std::string tx;
    for (int i = 0; i < live.pollMax; i++) {
        if (cancelRaised(flowGen)) {
            live.active = false;
            publishLive(live);
            return TransferOutcome::Fail;
        }
        if (lb.pollTx(200, tx)) break;
        doDelay(g_pollIntervalMs > 200 ? (uint32_t)g_pollIntervalMs - 200 : 0);
        live.polls++;
        publishLive(live);
    }
    if (tx.empty()) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Timeout;
    }

    // tx 提交 PayPal PDT 官方接口验真（不信任何本地回跳参数）
    GatewayRequest gr;
    gr.url = std::string(kPaypalWebscr);
    gr.method = "POST";
    gr.body = "cmd=_notify-synch&tx=" + urlEncode(tx) +
              "&at=" + urlEncode(pdtToken);
    gr.contentType = "application/x-www-form-urlencoded";
    std::string resp;
    int st = gwCall(gr, resp);
    live.polls++;
    if (st < 200 || st >= 300) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Fail;
    }
    std::string why;
    bool ok = pdtVerify(resp, live.outTradeNo, req.amountCents, why);
    live.active = false;
    publishLive(live);
    return ok ? TransferOutcome::Ok : TransferOutcome::Fail;
}

TransferOutcome paypalFlow(const ChannelRequest& req, uint32_t flowGen) {
    bool mock = mockPaypalEnabled();
    PaypalCreds creds;
    if (mock) {
        creds.clientId = "mock-client-id";
        creds.clientSecret = "mock-client-secret";
    } else {
        bool useHosted = false;
        std::string btn, pdt;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            if (g_ppSet) creds = g_pp;
            if (creds.clientId.empty() || creds.clientSecret.empty()) {
                useHosted = true;
                btn = !g_pp.hostedButtonId.empty()
                          ? g_pp.hostedButtonId
                          : std::string(kPaypalHostedBtnDefault);
                pdt = creds.pdtIdentityToken;
            }
        }
        if (useHosted) return paypalHostedFlow(req, flowGen, btn, pdt);
    }
    LiveInfo live;
    live.active = true;
    live.kind = 1;
    live.phase = 0;
    live.amountCents = req.amountCents;
    live.pollMax = g_pollMax;
    publishLive(live);

    std::string basic = b64Encode((const uint8_t*)(creds.clientId + ":" +
                                                   creds.clientSecret).data(),
                                  (creds.clientId + ":" + creds.clientSecret).size());
    GatewayRequest gr;
    gr.url = std::string(paypalBase()) + "/v1/oauth2/token";
    gr.method = "POST";
    gr.body = "grant_type=client_credentials";
    gr.contentType = "application/x-www-form-urlencoded";
    gr.authHeader = "Basic " + basic;
    std::string body;
    int st = gwCall(gr, body);
    if (st == 0) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Timeout;
    }
    if (st < 200 || st >= 300) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Fail;
    }
    nlohmann::json jt = nlohmann::json::parse(body, nullptr, false);
    if (jt.is_discarded() || !jt.contains("access_token")) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Fail;
    }
    std::string tok = jt["access_token"].get<std::string>();

    GatewayRequest gc;
    gc.url = std::string(paypalBase()) + "/v2/checkout/orders";
    gc.method = "POST";
    gc.body = "{\"intent\":\"CAPTURE\",\"purchase_units\":[{\"amount\":"
              "{\"currency_code\":\"USD\",\"value\":\"" +
              centsToAmount(req.amountCents) + "\"}}]}";
    gc.contentType = "application/json";
    gc.authHeader = "Bearer " + tok;
    std::string cbody;
    int cs = gwCall(gc, cbody);
    if (cs == 0) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Timeout;
    }
    if (cs < 200 || cs >= 300) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Fail;
    }
    nlohmann::json jc = nlohmann::json::parse(cbody, nullptr, false);
    if (jc.is_discarded() || !jc.contains("id") || !jc.contains("links")) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Fail;
    }
    live.outTradeNo = jc["id"].get<std::string>();
    std::string approve;
    for (const auto& ln : jc["links"]) {
        if (ln.contains("rel") && ln["rel"].get<std::string>() == "approve" &&
            ln.contains("href")) {
            approve = ln["href"].get<std::string>();
            break;
        }
    }
    if (approve.empty()) {
        live.active = false;
        publishLive(live);
        return TransferOutcome::Fail;
    }
    live.approveUrl = approve;
    live.phase = 3;
    publishLive(live);
    if (!mock) openBrowser(approve);
    live.phase = 2;
    publishLive(live);

    int netErr = 0;
    for (int i = 0; i < g_pollMax; i++) {
        if (cancelRaised(flowGen)) {
            live.active = false;
            publishLive(live);
            return TransferOutcome::Fail;
        }
        doDelay(g_pollIntervalMs);
        if (cancelRaised(flowGen)) {
            live.active = false;
            publishLive(live);
            return TransferOutcome::Fail;
        }
        GatewayRequest gq;
        gq.url = std::string(paypalBase()) + "/v2/checkout/orders/" + live.outTradeNo;
        gq.method = "GET";
        gq.authHeader = "Bearer " + tok;
        std::string qbody;
        int qs = gwCall(gq, qbody);
        live.polls = i + 1;
        if (qs == 0) {
            netErr++;
            publishLive(live);
            if (netErr >= 3) {
                live.active = false;
                publishLive(live);
                return TransferOutcome::Timeout;
            }
            continue;
        }
        netErr = 0;
        if (qs < 200 || qs >= 300) {
            live.active = false;
            publishLive(live);
            return TransferOutcome::Fail;
        }
        nlohmann::json jq = nlohmann::json::parse(qbody, nullptr, false);
        if (jq.is_discarded() || !jq.contains("status")) {
            live.active = false;
            publishLive(live);
            return TransferOutcome::Fail;
        }
        std::string stat = jq["status"].get<std::string>();
        if (stat == "COMPLETED") {
            live.active = false;
            publishLive(live);
            return TransferOutcome::Ok;
        }
        if (stat == "VOIDED") {
            live.active = false;
            publishLive(live);
            return TransferOutcome::Fail;
        }
        if (stat == "APPROVED") {
            GatewayRequest gcap;
            gcap.url = std::string(paypalBase()) + "/v2/checkout/orders/" +
                       live.outTradeNo + "/capture";
            gcap.method = "POST";
            gcap.body = "{}";
            gcap.contentType = "application/json";
            gcap.authHeader = "Bearer " + tok;
            std::string capBody;
            int cps = gwCall(gcap, capBody);
            if (cps < 200 || cps >= 300) {
                live.active = false;
                publishLive(live);
                return TransferOutcome::Fail;
            }
            nlohmann::json jcap = nlohmann::json::parse(capBody, nullptr, false);
            bool done = !jcap.is_discarded() && jcap.contains("status") &&
                        jcap["status"].get<std::string>() == "COMPLETED";
            live.active = false;
            live.phase = 4;
            publishLive(live);
            return done ? TransferOutcome::Ok : TransferOutcome::Fail;
        }
        publishLive(live);
    }
    live.active = false;
    publishLive(live);
    return TransferOutcome::Timeout;
}

}

bool pemToDer(const std::string& pem, const char* beginMarker,
              std::vector<uint8_t>& out) {
    out.clear();
    if (!beginMarker) return false;
    size_t b = pem.find(beginMarker);
    if (b == std::string::npos) return false;
    b += strlen(beginMarker);
    size_t e = pem.find("-----END", b);
    if (e == std::string::npos) return false;
    std::string sub = pem.substr(b, e - b);
    return b64Decode(sub, out);
}

namespace der {

namespace {

struct Rd {
    const uint8_t* p;
    const uint8_t* end;
    bool tag(uint8_t expect) {
        if (end - p < 1 || *p != expect) return false;
        p++;
        return true;
    }
    bool len(size_t& out) {
        if (end - p < 1) return false;
        uint8_t b = *p++;
        if ((b & 0x80) == 0) {
            out = b;
        } else {
            int n = b & 0x7F;
            if (n == 0 || n > 4 || end - p < n) return false;
            size_t v = 0;
            for (int i = 0; i < n; i++) v = (v << 8) | *p++;
            out = v;
        }
        return (size_t)(end - p) >= out;
    }
    bool integer(std::vector<uint8_t>& out) {
        out.clear();
        if (!tag(0x02)) return false;
        size_t l = 0;
        if (!len(l)) return false;
        if (l == 0 || (size_t)(end - p) < l) return false;
        const uint8_t* q = p;
        p += l;
        while (l > 1 && q[0] == 0) {
            q++;
            l--;
        }
        out.assign(q, q + l);
        return !out.empty();
    }
};

void putLen(std::vector<uint8_t>& b, size_t l) {
    if (l < 0x80) {
        b.push_back((uint8_t)l);
    } else if (l < 0x100) {
        b.push_back(0x81);
        b.push_back((uint8_t)l);
    } else {
        b.push_back(0x82);
        b.push_back((uint8_t)(l >> 8));
        b.push_back((uint8_t)(l & 0xFF));
    }
}

void putInt(std::vector<uint8_t>& b, const std::vector<uint8_t>& v) {
    b.push_back(0x02);
    std::vector<uint8_t> m = v;
    if (m.empty() || (m[0] & 0x80) != 0) m.insert(m.begin(), 0);
    putLen(b, m.size());
    b.insert(b.end(), m.begin(), m.end());
}

}

bool parsePkcs8Rsa(const uint8_t* d, size_t n, RsaPrivate& out) {
    if (!d || n == 0) return false;
    Rd r{ d, d + n };
    if (!r.tag(0x30)) return false;
    size_t sl = 0;
    if (!r.len(sl)) return false;
    r.end = r.p + sl;
    std::vector<uint8_t> ver;
    if (!r.integer(ver)) return false;
    if (ver.size() > 1 || ver[0] != 0) return false;
    if (!r.tag(0x30)) return false;
    size_t al = 0;
    if (!r.len(al)) return false;
    if ((size_t)(r.end - r.p) < al) return false;
    r.p += al;
    if (!r.tag(0x04)) return false;
    size_t ol = 0;
    if (!r.len(ol)) return false;
    if ((size_t)(r.end - r.p) < ol) return false;
    Rd r2{ r.p, r.p + ol };
    if (!r2.tag(0x30)) return false;
    size_t il = 0;
    if (!r2.len(il)) return false;
    r2.end = r2.p + il;
    std::vector<uint8_t> tmp;
    if (!r2.integer(tmp)) return false;
    return r2.integer(out.n) && r2.integer(out.e) && r2.integer(out.d) &&
           r2.integer(out.p) && r2.integer(out.q) && r2.integer(out.dp) &&
           r2.integer(out.dq) && r2.integer(out.qinv);
}

bool parseSpkiRsa(const uint8_t* d, size_t n, RsaPublic& out) {
    if (!d || n == 0) return false;
    Rd r{ d, d + n };
    if (!r.tag(0x30)) return false;
    size_t sl = 0;
    if (!r.len(sl)) return false;
    r.end = r.p + sl;
    if (!r.tag(0x30)) return false;
    size_t al = 0;
    if (!r.len(al)) return false;
    if ((size_t)(r.end - r.p) < al) return false;
    r.p += al;
    if (!r.tag(0x03)) return false;
    size_t bl = 0;
    if (!r.len(bl)) return false;
    if (bl < 1 || (size_t)(r.end - r.p) < bl) return false;
    if (r.p[0] != 0) return false;
    Rd r2{ r.p + 1, r.p + bl };
    if (!r2.tag(0x30)) return false;
    size_t il = 0;
    if (!r2.len(il)) return false;
    r2.end = r2.p + il;
    return r2.integer(out.n) && r2.integer(out.e);
}

bool buildSpkiRsa(const std::vector<uint8_t>& n, const std::vector<uint8_t>& e,
                  std::vector<uint8_t>& out) {
    out.clear();
    if (n.empty() || e.empty()) return false;
    std::vector<uint8_t> inner;
    inner.push_back(0x30);
    std::vector<uint8_t> body;
    putInt(body, n);
    putInt(body, e);
    putLen(inner, body.size());
    inner.insert(inner.end(), body.begin(), body.end());
    std::vector<uint8_t> bits;
    bits.push_back(0x03);
    std::vector<uint8_t> bitBody;
    bitBody.push_back(0);
    bitBody.insert(bitBody.end(), inner.begin(), inner.end());
    putLen(bits, bitBody.size());
    bits.insert(bits.end(), bitBody.begin(), bitBody.end());
    static const uint8_t algId[15] = { 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48,
                                       0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01, 0x05,
                                       0x00 };
    out.push_back(0x30);
    std::vector<uint8_t> rest(algId, algId + sizeof(algId));
    rest.insert(rest.end(), bits.begin(), bits.end());
    putLen(out, rest.size());
    out.insert(out.end(), rest.begin(), rest.end());
    return true;
}

bool buildPkcs8Rsa(const std::vector<uint8_t>& n, const std::vector<uint8_t>& e,
                   const std::vector<uint8_t>& d, const std::vector<uint8_t>& p,
                   const std::vector<uint8_t>& q, const std::vector<uint8_t>& dp,
                   const std::vector<uint8_t>& dq, const std::vector<uint8_t>& qinv,
                   std::vector<uint8_t>& out) {
    out.clear();
    if (n.empty() || e.empty() || d.empty() || p.empty() || q.empty() ||
        dp.empty() || dq.empty() || qinv.empty())
        return false;
    std::vector<uint8_t> rk;
    rk.push_back(0x30);
    std::vector<uint8_t> rb;
    putInt(rb, std::vector<uint8_t>(1, 0));
    putInt(rb, n);
    putInt(rb, e);
    putInt(rb, d);
    putInt(rb, p);
    putInt(rb, q);
    putInt(rb, dp);
    putInt(rb, dq);
    putInt(rb, qinv);
    putLen(rk, rb.size());
    rk.insert(rk.end(), rb.begin(), rb.end());
    std::vector<uint8_t> oct;
    oct.push_back(0x04);
    putLen(oct, rk.size());
    oct.insert(oct.end(), rk.begin(), rk.end());
    static const uint8_t algId[15] = { 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48,
                                       0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01, 0x05,
                                       0x00 };
    std::vector<uint8_t> alg(algId, algId + sizeof(algId));
    std::vector<uint8_t> ver;
    ver.push_back(0x02);
    ver.push_back(0x01);
    ver.push_back(0x00);
    std::vector<uint8_t> seqBody;
    seqBody.insert(seqBody.end(), ver.begin(), ver.end());
    seqBody.insert(seqBody.end(), alg.begin(), alg.end());
    seqBody.insert(seqBody.end(), oct.begin(), oct.end());
    out.push_back(0x30);
    putLen(out, seqBody.size());
    out.insert(out.end(), seqBody.begin(), seqBody.end());
    return true;
}

}

namespace rsa {

namespace {

bool sha256Once(const uint8_t* d, size_t n, uint8_t out[32]) {
    BCRYPT_ALG_HANDLE h = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM,
                                                    nullptr, 0)))
        return false;
    NTSTATUS st = BCryptHash(h, nullptr, 0, (PUCHAR)d, (ULONG)n, out, 32);
    BCryptCloseAlgorithmProvider(h, 0);
    return BCRYPT_SUCCESS(st);
}

std::vector<uint8_t> leftPad(const std::vector<uint8_t>& v, size_t sz) {
    if (v.size() >= sz) return v;
    std::vector<uint8_t> r(sz - v.size(), 0);
    r.insert(r.end(), v.begin(), v.end());
    return r;
}

}

bool signSha256Pkcs1(const std::string& pem, const uint8_t* data, size_t len,
                     std::vector<uint8_t>& sig) {
    sig.clear();
    std::vector<uint8_t> derBytes;
    if (!pemToDer(pem, "-----BEGIN PRIVATE KEY-----", derBytes)) return false;
    der::RsaPrivate k;
    if (!der::parsePkcs8Rsa(derBytes.data(), derBytes.size(), k)) return false;
    size_t cbE = k.e.size(), cbN = k.n.size(), cbP = k.p.size(), cbQ = k.q.size();
    size_t blobSz = sizeof(BCRYPT_RSAKEY_BLOB) + cbE + cbN + cbN + cbP + cbQ +
                    cbP + cbQ + cbP;
    std::vector<uint8_t> blob(blobSz, 0);
    BCRYPT_RSAKEY_BLOB* h = (BCRYPT_RSAKEY_BLOB*)blob.data();
    h->Magic = BCRYPT_RSAFULLPRIVATE_MAGIC;
    h->BitLength = (ULONG)(cbN * 8);
    h->cbPublicExp = (ULONG)cbE;
    h->cbModulus = (ULONG)cbN;
    h->cbPrime1 = (ULONG)cbP;
    h->cbPrime2 = (ULONG)cbQ;
    uint8_t* p = blob.data() + sizeof(BCRYPT_RSAKEY_BLOB);
    memcpy(p, k.e.data(), cbE); p += cbE;
    memcpy(p, k.n.data(), cbN); p += cbN;
    std::vector<uint8_t> dBig = leftPad(k.d, cbN);
    memcpy(p, dBig.data(), cbN); p += cbN;
    memcpy(p, k.p.data(), cbP); p += cbP;
    memcpy(p, k.q.data(), cbQ); p += cbQ;
    std::vector<uint8_t> dp = leftPad(k.dp, cbP);
    std::vector<uint8_t> dq = leftPad(k.dq, cbQ);
    std::vector<uint8_t> qi = leftPad(k.qinv, cbP);
    memcpy(p, dp.data(), cbP); p += cbP;
    memcpy(p, dq.data(), cbQ); p += cbQ;
    memcpy(p, qi.data(), cbP);
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_RSA_ALGORITHM,
                                                    nullptr, 0)))
        return false;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    bool ok = false;
    do {
        if (!BCRYPT_SUCCESS(BCryptImportKeyPair(hAlg, nullptr,
                                                BCRYPT_RSAFULLPRIVATE_BLOB, &hKey,
                                                blob.data(), (ULONG)blobSz, 0)))
            break;
        uint8_t hash[32];
        if (!sha256Once(data, len, hash)) break;
        BCRYPT_PKCS1_PADDING_INFO pi;
        memset(&pi, 0, sizeof(pi));
        pi.pszAlgId = BCRYPT_SHA256_ALGORITHM;
        sig.resize(cbN + 32);
        ULONG cbSig = 0;
        if (!BCRYPT_SUCCESS(BCryptSignHash(hKey, &pi, hash, 32, sig.data(),
                                           (ULONG)sig.size(), &cbSig,
                                           BCRYPT_PAD_PKCS1)))
            break;
        sig.resize(cbSig);
        ok = !sig.empty();
    } while (0);
    if (hKey) BCryptDestroyKey(hKey);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

bool verifySha256Pkcs1(const std::string& pem, const uint8_t* data, size_t len,
                       const uint8_t* sig, size_t sigLen) {
    if (!sig || sigLen == 0) return false;
    std::vector<uint8_t> derBytes;
    if (!pemToDer(pem, "-----BEGIN PUBLIC KEY-----", derBytes)) return false;
    der::RsaPublic k;
    if (!der::parseSpkiRsa(derBytes.data(), derBytes.size(), k)) return false;
    size_t cbE = k.e.size(), cbN = k.n.size();
    size_t blobSz = sizeof(BCRYPT_RSAKEY_BLOB) + cbE + cbN;
    std::vector<uint8_t> blob(blobSz, 0);
    BCRYPT_RSAKEY_BLOB* h = (BCRYPT_RSAKEY_BLOB*)blob.data();
    h->Magic = BCRYPT_RSAPUBLIC_MAGIC;
    h->BitLength = (ULONG)(cbN * 8);
    h->cbPublicExp = (ULONG)cbE;
    h->cbModulus = (ULONG)cbN;
    uint8_t* p = blob.data() + sizeof(BCRYPT_RSAKEY_BLOB);
    memcpy(p, k.e.data(), cbE);
    p += cbE;
    memcpy(p, k.n.data(), cbN);
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_RSA_ALGORITHM,
                                                    nullptr, 0)))
        return false;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    bool ok = false;
    do {
        if (!BCRYPT_SUCCESS(BCryptImportKeyPair(hAlg, nullptr, BCRYPT_RSAPUBLIC_BLOB,
                                                &hKey, blob.data(), (ULONG)blobSz, 0)))
            break;
        uint8_t hash[32];
        if (!sha256Once(data, len, hash)) break;
        BCRYPT_PKCS1_PADDING_INFO pi;
        memset(&pi, 0, sizeof(pi));
        pi.pszAlgId = BCRYPT_SHA256_ALGORITHM;
        NTSTATUS st = BCryptVerifySignature(hKey, &pi, hash, 32, (PUCHAR)sig,
                                            (ULONG)sigLen, BCRYPT_PAD_PKCS1);
        ok = (st == 0);
    } while (0);
    if (hKey) BCryptDestroyKey(hKey);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

}

namespace qr {

bool encode(const std::string& text, bool preferLevelM,
            std::vector<uint8_t>& modules, int& side) {
    gfInit();
    int order[2] = { 0, 1 };
    if (preferLevelM) {
        order[0] = 1;
        order[1] = 0;
    }
    for (int oi = 0; oi < 2; oi++) {
        int lev = order[oi];
        for (int ver = 1; ver <= 10; ver++) {
            std::vector<uint8_t> cw;
            if (!encodeDataCodewords(text, ver, lev, cw)) continue;
            QrMat best;
            int bestPen = -1;
            for (int msk = 0; msk < 8; msk++) {
                QrMat m;
                buildMatrix(text, ver, lev, msk, m);
                int pen = penaltyScore(m);
                if (bestPen < 0 || pen < bestPen) {
                    bestPen = pen;
                    best = m;
                }
            }
            modules = best.mod;
            side = best.size;
            return true;
        }
    }
    return false;
}

#ifdef PAY_TESTS

bool encodeFixedForTest(const std::string& text, int version, bool levelM,
                        int forcedMask, std::vector<uint8_t>& modules, int& side) {
    if (version < 1 || version > 10) return false;
    gfInit();
    int lev = levelM ? 1 : 0;
    std::vector<uint8_t> cw;
    if (!encodeDataCodewords(text, version, lev, cw)) return false;
    if (forcedMask < 0) {
        QrMat best;
        int bestPen = -1;
        for (int msk = 0; msk < 8; msk++) {
            QrMat m;
            buildMatrix(text, version, lev, msk, m);
            int pen = penaltyScore(m);
            if (bestPen < 0 || pen < bestPen) {
                bestPen = pen;
                best = m;
            }
        }
        modules = best.mod;
        side = best.size;
        return true;
    }
    if (forcedMask > 7) return false;
    QrMat m;
    buildMatrix(text, version, lev, forcedMask, m);
    modules = m.mod;
    side = m.size;
    return true;
}

bool ecCodewordsForTest(const std::vector<uint8_t>& data, int ecLen,
                        std::vector<uint8_t>& ecc) {
    if (ecLen <= 0 || ecLen > 68) return false;
    gfInit();
    ecc = rsEncode(data, ecLen);
    return (int)ecc.size() == ecLen;
}

#endif

}

LiveInfo liveInfo() {
    std::lock_guard<std::mutex> lk(g_mx);
    return g_live;
}

TransferOutcome channelTransport(const ChannelRequest& req) {
    uint32_t flowGen = g_cancelGen.load(std::memory_order_acquire);
    if (req.kind == 0) return alipayFlow(req, flowGen);
    return paypalFlow(req, flowGen);
}

void requestCancel() { g_cancelGen.fetch_add(1, std::memory_order_acq_rel); }

void install() {
    setChannelTransport(&channelTransport);
    setChannelCancelHook(&requestCancel);
    loadEmbeddedCredentials();
    char buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableA("FCC_PAY_CREDS_FILE", buf, sizeof(buf));
    if (n > 0 && n < sizeof(buf)) {
        wchar_t w[MAX_PATH] = {};
        MultiByteToWideChar(CP_UTF8, 0, buf, -1, w, MAX_PATH);
        loadCredentialsFromFile(w);
    }
}

bool loadEmbeddedCredentials() { return false; }

bool loadCredentialsFromFile(const wchar_t* path) {
    if (!path || !*path) return false;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    std::string data;
    char buf[8192];
    DWORD got = 0;
    for (;;) {
        if (!ReadFile(f, buf, sizeof(buf), &got, nullptr) || got == 0) break;
        data.append(buf, got);
        if (data.size() > 1024 * 1024) break;
    }
    CloseHandle(f);
    nlohmann::json j = nlohmann::json::parse(data, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return false;
    bool any = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (j.contains("alipay") && j["alipay"].is_object()) {
            const auto& a = j["alipay"];
            if (a.contains("app_id") && a["app_id"].is_string())
                g_ali.appId = a["app_id"].get<std::string>();
            if (a.contains("app_private_key_pem") &&
                a["app_private_key_pem"].is_string())
                g_ali.appPrivateKeyPkcs8Pem = a["app_private_key_pem"].get<std::string>();
            if (a.contains("alipay_public_key_pem") &&
                a["alipay_public_key_pem"].is_string())
                g_ali.alipayPublicKeyPem = a["alipay_public_key_pem"].get<std::string>();
            if (!g_ali.appId.empty() && !g_ali.appPrivateKeyPkcs8Pem.empty() &&
                !g_ali.alipayPublicKeyPem.empty()) {
                g_aliSet = true;
                any = true;
            }
        }
        if (j.contains("paypal") && j["paypal"].is_object()) {
            const auto& pp = j["paypal"];
            if (pp.contains("client_id") && pp["client_id"].is_string())
                g_pp.clientId = pp["client_id"].get<std::string>();
            if (pp.contains("client_secret") && pp["client_secret"].is_string())
                g_pp.clientSecret = pp["client_secret"].get<std::string>();
            if (pp.contains("hosted_button_id") && pp["hosted_button_id"].is_string())
                g_pp.hostedButtonId = pp["hosted_button_id"].get<std::string>();
            if (pp.contains("pdt_identity_token") && pp["pdt_identity_token"].is_string())
                g_pp.pdtIdentityToken = pp["pdt_identity_token"].get<std::string>();
            if (!g_pp.clientId.empty() && !g_pp.clientSecret.empty()) {
                g_ppSet = true;
                any = true;
            }
            if (!g_pp.hostedButtonId.empty()) any = true;
            if (!g_pp.pdtIdentityToken.empty()) any = true;
        }
    }
    return any;
}

bool mockAlipayEnabled() {
    return envFlag("FCC_PAY_MOCK_ALIPAY") || envFlag("FCC_PAY_MOCK");
}

bool mockPaypalEnabled() {
    return envFlag("FCC_PAY_MOCK_PAYPAL") || envFlag("FCC_PAY_MOCK");
}

#ifdef PAY_TESTS

void setAlipayCredsForTest(const AlipayCreds& c) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_ali = c;
    g_aliSet = true;
}

void setPaypalCredsForTest(const PaypalCreds& c) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_pp = c;
    g_ppSet = true;
}

void clearCredsForTest() {
    std::lock_guard<std::mutex> lk(g_mx);
    g_ali = AlipayCreds();
    g_pp = PaypalCreds();
    g_aliSet = false;
    g_ppSet = false;
}

void setGatewayForTest(GatewayFn fn) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_gw = fn;
    g_gwCalls.store(0);
}

void setDelayForTest(DelayFn fn) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_delay = fn;
}

void setOpenUrlForTest(OpenUrlFn fn) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_openUrl = fn;
}

void setPollParamsForTest(int intervalMs, int maxPolls) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_pollIntervalMs = intervalMs > 0 ? intervalMs : 2000;
    g_pollMax = maxPolls > 0 ? maxPolls : 150;
}

int gatewayCallCountForTest() { return g_gwCalls.load(); }

bool mockKeyPairForTest(std::string& pkcs8Pem, std::string& spkiPem) {
    MockKeys k;
    if (!mockKeyPair(k)) return false;
    pkcs8Pem = k.pkcs8Pem;
    spkiPem = k.spkiPem;
    return true;
}

std::string pemWrapForTest(const std::vector<uint8_t>& der, const char* label) {
    return pemWrap(der, label);
}

#endif

}
}
