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
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "pay_channel.h"
#include "pay_crypto.h"
#include "pay_core.h"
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
bool g_noDefaultPdt = false;  // PAY_TESTS：禁用内嵌默认 PDT 令牌

GatewayFn g_gw = nullptr;
DelayFn g_delay = nullptr;
OpenUrlFn g_openUrl = nullptr;
int g_pollIntervalMs = 2000;
int g_pollMax = 150;

LiveInfo g_live;

// 支付宝新版网关要求 charset 显式放在 URL query（form 内 charset 不参与网关验签解码）
const char kAlipayGateway[] = "https:" "/" "/openapi.alipay.com/gateway.do?charset=utf-8";
const char kPaypalHostedBtnDefault[] = "WAGJNGGMCPWXY";
const char kPaypalWebscr[] = "https:" "/" "/www.paypal.com/cgi-bin/webscr";
// PDT 身份令牌（风主 paypal.com 开启 Payment Data Transfer 所得）。仅交易
// 查询权限，泄露无法支付/退款，可随分发内嵌；seal 期随 src/pay 整体加密。
const char kPaypalPdtTokenDefault[] =
    "UV7X5lDCMpXd9xKj--BHGs12Y0GTLTMqhhY0URbHoNMHJbOtmlQtqDK0PfS";

bool envFlag(const char* name) {
    char buf[8] = {};
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    return n > 0 && n < sizeof(buf) && buf[0] == '1' && buf[1] == 0;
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

// ---- 事件驱动会话（#10811：Working 页未点按钮不自动轮询；单会话——付费对话框唯一）----
namespace {
struct Session {
    bool active = false;
    int kind = 0;
    std::string outTradeNo;
    uint64_t amountCents = 0;
    AlipayCreds ali;
    PaypalCreds pp;
    bool mock = false;
    LoopbackListener* lb = nullptr;  // paypal 真实回环监听（会话拥有）
    std::string capturedTx;          // 回跳事件捕获的 tx（按钮检测用）
};
Session g_sess;
}  // namespace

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
    // 支付宝新版网关实测：待验签串包含 sign_type=RSA2（仅排除 sign 与空值）
    for (const auto& kv : ps) {
        if (kv.first == "sign" || kv.second.empty())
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
        // BCRYPT_RSAFULLPRIVATE_BLOB 布局（MS文档）：e,n,p,q,dp,dq,qi,d —— d 在最后
        BCRYPT_RSAKEY_BLOB* kb = (BCRYPT_RSAKEY_BLOB*)full.data();
        const uint8_t* e = full.data() + sizeof(BCRYPT_RSAKEY_BLOB);
        const uint8_t* n = e + kb->cbPublicExp;
        const uint8_t* p1 = n + kb->cbModulus;
        const uint8_t* p2 = p1 + kb->cbPrime1;
        const uint8_t* e1 = p2 + kb->cbPrime2;
        const uint8_t* e2 = e1 + kb->cbPrime1;
        const uint8_t* cft = e2 + kb->cbPrime2;
        const uint8_t* d = cft + kb->cbPrime1;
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
    if (gr.url.find("webscr") != std::string::npos) {
        // PDT 验真 mock：tx 即 invoice 单号，回同额 SUCCESS（年付固定 3600 分）
        size_t p = gr.body.find("tx=");
        std::string tx = "MOCKTX";
        if (p != std::string::npos) {
            size_t e = gr.body.find('&', p + 3);
            tx = gr.body.substr(p + 3, e == std::string::npos
                                           ? std::string::npos
                                           : e - (p + 3));
        }
        body = "SUCCESS\npayment_status=Completed\nmc_gross=36.00\n"
               "mc_currency=USD\ninvoice=" + tx + "\ntxn_id=" + tx + "\n";
        return 200;
    }
    body = "{}";
    return 404;
}

// ---- 支付宝当面付拆分（事件驱动 #10811）：start 出码 / check 单次真实 query /
// 无主动推送事件（pollEvent 恒 Pending）；不自动重试、无脑轮询 ----
AlipayCreds aliCredsSnapshot(bool mock) {
    if (mock) return mockAlipayCreds();
    std::lock_guard<std::mutex> lk(g_mx);
    return g_aliSet ? g_ali : AlipayCreds();
}

// #11348 风主令：PayPal REST app 凭据快照（Transaction Search 回查用；未配置返回空）
PaypalCreds ppCredsSnapshot(bool mock) {
    std::lock_guard<std::mutex> lk(g_mx);
    if (mock && !g_ppSet) return PaypalCreds();
    return g_ppSet ? g_pp : PaypalCreds();
}

TransferOutcome alipayStart(const ChannelRequest& req) {
    AlipayCreds creds = aliCredsSnapshot(g_sess.mock);
    LiveInfo live;
    live.active = true;
    live.kind = 0;
    live.phase = 0;
    live.amountCents = g_sess.amountCents;
    live.outTradeNo = g_sess.outTradeNo;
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
                         "\",\"total_amount\":\"" + centsToAmount(g_sess.amountCents) +
                         "\",\"subject\":\"fcc support\"}";
    std::string body;
    int st = 0;
    if (!alipaySignAndPost(creds, pre, body, st)) {
        publishLive(live);
        return TransferOutcome::Fail;
    }
    if (st == 0) {
        publishLive(live);
        return TransferOutcome::Timeout;
    }
    if (st < 200 || st >= 300) {
        publishLive(live);
        return TransferOutcome::Fail;
    }
    nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.contains("alipay_trade_precreate_response")) {
        publishLive(live);
        return TransferOutcome::Fail;
    }
    const auto& resp = j["alipay_trade_precreate_response"];
    if (!resp.contains("code") || resp["code"].get<std::string>() != "10000" ||
        !resp.contains("qr_code")) {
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
        publishLive(live);
        return TransferOutcome::Fail;
    }
    live.qrPayload = resp["qr_code"].get<std::string>();
    std::vector<uint8_t> qm;
    int qside = 0;
    if (!qr::encode(live.qrPayload, true, qm, qside)) {
        publishLive(live);
        return TransferOutcome::Fail;
    }
    live.qrModules = std::move(qm);
    live.qrSide = qside;
    live.phase = 1;
    publishLive(live);
    return TransferOutcome::Pending;  // 二维码就绪：等待用户付款后点按钮
}

// 单次真实查询（仅按钮触发；不重试）：查无交易 = Unknown（无法确认，留在页面）；
// 网络/服务真实故障如实上报（UI 层按通道故障豁免处理）
TransferOutcome alipayCheck(const ChannelRequest& req) {
    AlipayCreds creds = aliCredsSnapshot(g_sess.mock);
    LiveInfo live = liveInfo();
    live.active = true;
    live.polls++;
    std::map<std::string, std::string> q;
    q["app_id"] = creds.appId;
    q["method"] = "alipay.trade.query";
    q["format"] = "JSON";
    q["charset"] = "utf-8";
    q["sign_type"] = "RSA2";
    q["timestamp"] = nowTimestamp();
    q["version"] = "1.0";
    q["biz_content"] = "{\"out_trade_no\":\"" + g_sess.outTradeNo + "\"}";
    std::string qbody;
    int qs = 0;
    if (!alipaySignAndPost(creds, q, qbody, qs)) {
        publishLive(live);
        return TransferOutcome::Fail;
    }
    if (qs == 0) {
        publishLive(live);
        return TransferOutcome::Timeout;
    }
    if (qs < 200 || qs >= 300) {
        publishLive(live);
        return TransferOutcome::Fail;
    }
    nlohmann::json jq = nlohmann::json::parse(qbody, nullptr, false);
    if (jq.is_discarded() || !jq.contains("alipay_trade_query_response")) {
        publishLive(live);
        return TransferOutcome::Fail;
    }
    const auto& qr_ = jq["alipay_trade_query_response"];
    std::string code = qr_.contains("code") ? qr_["code"].get<std::string>() : "";
    if (code == "40004") {  // 查无交易 = 尚未支付：无法确认
        publishLive(live);
        return TransferOutcome::Unknown;
    }
    if (code != "10000") {
        publishLive(live);
        return TransferOutcome::Fail;
    }
    std::string ts =
        qr_.contains("trade_status") ? qr_["trade_status"].get<std::string>() : "";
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
        publishLive(live);
        return ok2 ? TransferOutcome::Ok : TransferOutcome::Fail;
    }
    if (ts == "TRADE_CLOSED") {
        publishLive(live);
        return TransferOutcome::Fail;
    }
    publishLive(live);
    return TransferOutcome::Unknown;  // WAIT_BUYER_PAY 等 = 尚未支付
}

TransferOutcome alipayPollEvent(const ChannelRequest&) {
    return TransferOutcome::Pending;  // 支付宝无主动推送事件，仅按钮检测
}

// PDT 响应解析（#2332 抽出公共）：SUCCESS 首行 + 逐行 key=value → kv；非 SUCCESS 假
bool pdtParseResp(const std::string& resp, std::map<std::string, std::string>& kv) {
    size_t nl = resp.find_first_of("\r\n");
    std::string head = nl == std::string::npos ? resp : resp.substr(0, nl);
    if (head != "SUCCESS") return false;
    size_t pos = nl;
    while (pos != std::string::npos && pos < resp.size()) {
        size_t e = resp.find_first_of("\r\n", pos);
        std::string line = resp.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        pos = e == std::string::npos ? std::string::npos : e + 1;
        size_t eq = line.find('=');
        if (eq != std::string::npos)
            kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return true;
}

// PDT 响应核对：payment_status=Completed / mc_gross=应付金额 / mc_currency=USD / invoice=本次单号
bool pdtVerify(const std::string& resp, const std::string& invoiceNo,
               uint64_t amountCents, std::string& failReason) {
    std::map<std::string, std::string> kv;
    if (!pdtParseResp(resp, kv)) {
        failReason = "pdt-reject";
        return false;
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

// ---- PayPal 托管按钮+PDT 拆分（事件驱动 #10811）：start 开浏览器+回环监听；
// pollEvent 回跳事件到达即刻 PDT 验真（事件驱动，非重试）；按钮 check：有事件
// 则验真、无事件诚实 Unknown（mock 无监听，check 模拟即时回跳事件）----
TransferOutcome paypalVerifyTx(const std::string& tx) {
    LiveInfo live = liveInfo();
    live.active = true;
    live.polls++;
    // tx 提交 PayPal PDT 官方接口验真（不信任何本地回跳参数）
    GatewayRequest gr;
    gr.url = std::string(kPaypalWebscr);
    gr.method = "POST";
    gr.body = "cmd=_notify-synch&tx=" + urlEncode(tx) +
              "&at=" + urlEncode(g_sess.pp.pdtIdentityToken);
    gr.contentType = "application/x-www-form-urlencoded";
    std::string resp;
    int st = gwCall(gr, resp);
    if (st == 0) {
        publishLive(live);
        return TransferOutcome::Timeout;
    }
    if (st < 200 || st >= 300) {
        publishLive(live);
        return TransferOutcome::Fail;
    }
    std::string why;
    bool ok = pdtVerify(resp, g_sess.outTradeNo, g_sess.amountCents, why);
    publishLive(live);
    return ok ? TransferOutcome::Ok : TransferOutcome::Fail;
}

TransferOutcome paypalStart(const ChannelRequest& req) {
    LiveInfo live;
    live.active = true;
    live.kind = 1;
    live.phase = 3;
    live.amountCents = g_sess.amountCents;
    live.outTradeNo = g_sess.outTradeNo;
    // 无 PDT 验真令牌 → 通道未配置：诚实失败，绝不落账
    if (g_sess.pp.pdtIdentityToken.empty()) {
        publishLive(live);
        return TransferOutcome::Fail;
    }
    if (!g_sess.mock) {
        g_sess.lb = new LoopbackListener();
        if (!g_sess.lb->start()) {
            delete g_sess.lb;
            g_sess.lb = nullptr;
            publishLive(live);
            return TransferOutcome::Fail;
        }
    }
    char retUrl[96];
    snprintf(retUrl, sizeof(retUrl), "http://127.0.0.1:%d/pp-return",
             g_sess.lb ? (int)g_sess.lb->port : 0);
    live.approveUrl = std::string(kPaypalWebscr) +
        "?cmd=_s-xclick&hosted_button_id=" + urlEncode(g_sess.pp.hostedButtonId) +
        "&currency_code=USD&amount=" + urlEncode(centsToAmount(g_sess.amountCents)) +
        "&invoice=" + urlEncode(g_sess.outTradeNo) +
        "&return=" + urlEncode(retUrl) + "&rm=1" +
        "&charset=utf-8&no_shipping=1";
    publishLive(live);
    if (!g_sess.mock && !openBrowser(live.approveUrl)) {
        if (g_sess.lb) {
            g_sess.lb->stop();
            delete g_sess.lb;
            g_sess.lb = nullptr;
        }
        publishLive(live);
        return TransferOutcome::Fail;
    }
    return TransferOutcome::Pending;
}

TransferOutcome paypalCheck(const ChannelRequest& req) {
    std::string tx = g_sess.capturedTx;
    if (tx.empty() && g_sess.mock) tx = g_sess.outTradeNo;  // mock 模拟回跳事件
    if (tx.empty()) return TransferOutcome::Unknown;  // 无回跳事件：无法确认
    return paypalVerifyTx(tx);
}

TransferOutcome paypalPollEvent(const ChannelRequest& req) {
    if (!g_sess.lb) return TransferOutcome::Pending;
    std::string tx;
    if (!g_sess.lb->pollTx(0, tx)) return TransferOutcome::Pending;
    g_sess.capturedTx = tx;
    // #2332 风主令：tx 获取即刻落盘（先落盘再验真，崩溃也有据可查；失败不阻流程）
    pay::orderSetTxn(g_sess.outTradeNo.c_str(), tx.c_str());
    return paypalVerifyTx(tx);  // 事件到达即刻验真
}

// ---- 事件驱动 API（#10811：Working 页未点按钮不自动轮询）----
TransferOutcome finishStart(const ChannelRequest& req);

TransferOutcome startChannel(const ChannelRequest& req) {
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_sess.active = true;
        g_sess.kind = req.kind;
        g_sess.outTradeNo = genOutTradeNo();
        g_sess.amountCents = req.amountCents;
        g_sess.capturedTx.clear();
        if (req.kind == 0) {
            g_sess.mock = mockAlipayEnabled();
            g_sess.ali = g_aliSet ? g_ali : AlipayCreds();
        } else {
            g_sess.mock = mockPaypalEnabled();
            // 凭据装配：文件/测试注入优先，否则内嵌默认（token 缺失诚实 Fail）
            g_sess.pp = g_pp;
            if (g_sess.pp.hostedButtonId.empty())
                g_sess.pp.hostedButtonId = kPaypalHostedBtnDefault;
            if (g_sess.pp.pdtIdentityToken.empty() && !g_noDefaultPdt)
                g_sess.pp.pdtIdentityToken = kPaypalPdtTokenDefault;
        }
    }
    return finishStart(req);
}

// start 成功后登记订单（#11336：Pending=已就绪进入付费流程，此刻起订单可能
// 在服务端达成而客户端意外退出）；Fail 不登记
TransferOutcome finishStart(const ChannelRequest& req) {
    TransferOutcome oc = req.kind == 0 ? alipayStart(req) : paypalStart(req);
    if (oc == TransferOutcome::Pending) {
        std::string no;
        uint64_t cents = 0;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            no = g_sess.outTradeNo;
            cents = g_sess.amountCents;
        }
        if (!no.empty()) pay::orderRegister(no.c_str(), req.kind, cents);
    }
    return oc;
}

TransferOutcome checkChannel(const ChannelRequest& req) {
    if (!g_sess.active) return TransferOutcome::Fail;
    return req.kind == 0 ? alipayCheck(req) : paypalCheck(req);
}

TransferOutcome pollEventChannel(const ChannelRequest& req) {
    if (!g_sess.active) return TransferOutcome::Pending;
    return req.kind == 0 ? alipayPollEvent(req) : paypalPollEvent(req);
}

void stopChannel() {
    if (g_sess.lb) {
        g_sess.lb->stop();
        delete g_sess.lb;
        g_sess.lb = nullptr;
    }
    std::lock_guard<std::mutex> lk(g_mx);
    g_sess.active = false;
    g_sess.capturedTx.clear();
    LiveInfo live = g_live;
    live.active = false;
    g_live = live;
}

}

// 事件驱动通道 API（pay_channel.h 公开声明；内部实现在上方匿名段）
ChannelApi channelApi() {
    ChannelApi a;
    a.start = &startChannel;
    a.check = &checkChannel;
    a.pollEvent = &pollEventChannel;
    a.stop = &stopChannel;
    return a;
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
    // BCRYPT_RSAFULLPRIVATE_BLOB 布局（MS文档）：e,n,p,q,dp,dq,qi,d —— d 在最后
    uint8_t* p = blob.data() + sizeof(BCRYPT_RSAKEY_BLOB);
    memcpy(p, k.e.data(), cbE); p += cbE;
    memcpy(p, k.n.data(), cbN); p += cbN;
    memcpy(p, k.p.data(), cbP); p += cbP;
    memcpy(p, k.q.data(), cbQ); p += cbQ;
    std::vector<uint8_t> dp = leftPad(k.dp, cbP);
    std::vector<uint8_t> dq = leftPad(k.dq, cbQ);
    std::vector<uint8_t> qi = leftPad(k.qinv, cbP);
    memcpy(p, dp.data(), cbP); p += cbP;
    memcpy(p, dq.data(), cbQ); p += cbQ;
    memcpy(p, qi.data(), cbP); p += cbP;
    std::vector<uint8_t> dBig = leftPad(k.d, cbN);
    memcpy(p, dBig.data(), cbN);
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

void requestCancel() { g_cancelGen.fetch_add(1, std::memory_order_acq_rel); }

// ---- #11336 启动补检测 ----
// 支付宝订单服务端单查：返回 1=确认收款（TRADE_SUCCESS/FINISHED 且验签过）
// 2=查无交易/已关闭（对账本置 detached）0=无法确认（保持 pending 下次再查）
int alipayQueryOnceForOrder(const std::string& no, const AlipayCreds& creds) {
    std::map<std::string, std::string> q;
    q["app_id"] = creds.appId;
    q["method"] = "alipay.trade.query";
    q["format"] = "JSON";
    q["charset"] = "utf-8";
    q["sign_type"] = "RSA2";
    q["timestamp"] = nowTimestamp();
    q["version"] = "1.0";
    q["biz_content"] = "{\"out_trade_no\":\"" + no + "\"}";
    std::string qbody;
    int qs = 0;
    if (!alipaySignAndPost(creds, q, qbody, qs)) return 0;
    if (qs == 0 || qs < 200 || qs >= 300) return 0;
    nlohmann::json jq = nlohmann::json::parse(qbody, nullptr, false);
    if (jq.is_discarded() || !jq.contains("alipay_trade_query_response")) return 0;
    const auto& resp = jq["alipay_trade_query_response"];
    std::string code = resp.contains("code") ? resp["code"].get<std::string>() : "";
    std::string ts = resp.contains("trade_status") ? resp["trade_status"].get<std::string>() : "";
    if (code == "10000" && (ts == "TRADE_SUCCESS" || ts == "TRADE_FINISHED")) {
        std::string part;
        std::vector<uint8_t> sigBytes;
        if (!extractSignedPart(qbody, "alipay_trade_query_response", part) ||
            !jq.contains("sign"))
            return 0;
        std::string sigStr = jq["sign"].get<std::string>();
        if (!b64Decode(sigStr, sigBytes)) return 0;
        if (!rsa::verifySha256Pkcs1(creds.alipayPublicKeyPem,
                (const uint8_t*)part.data(), part.size(), sigBytes.data(), sigBytes.size()))
            return 0;  // 验签不过：响应字段一律不可信
        return 1;
    }
    if (code == "40004" || (code == "10000" && ts == "TRADE_CLOSED")) return 2;
    return 0;  // WAIT_BUYER_PAY 等 = 尚未支付：保持 pending
}

// FILETIME → Transaction Search 时间参数（UTC yyyy-MM-ddTHH:mm:ssZ）
std::string ftToIsoUtc(uint64_t ft) {
    FILETIME ftm{};
    ftm.dwLowDateTime = (DWORD)(ft & 0xFFFFFFFFull);
    ftm.dwHighDateTime = (DWORD)(ft >> 32);
    SYSTEMTIME st{};
    if (!FileTimeToSystemTime(&ftm, &st)) return std::string();
    char buf[32];
    snprintf(buf, sizeof(buf), "%04u-%02u-%02dT%02u:%02u:%02uZ",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

uint64_t nowFileTime() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

// #11348 风主令：PayPal 重启补账。PDT 是推送式（意外退出后 tx 丢失），跨重启只能
// 用官方 Transaction Search API 按 invoice 单号回查（REST app client_id/secret，
// OAuth2 client_credentials）。返回 1=到账(Processed+金额币种相符)→落账；
// 2=终态未付(Denied/Returned/Voided/Cancelled)→置失联；0=无法确认（无凭据/故障/
// 检索索引延迟/Pending）→保持 pending 下次启动再查，绝不凭空落账。
int paypalSearchOnceForOrder(const std::string& no, const PaypalCreds& creds,
                             uint64_t cents, uint64_t createdFt) {
    if (creds.clientId.empty() || creds.clientSecret.empty()) return 0;
    std::string body;
    GatewayRequest tok;
    tok.url = "https://api-m.paypal.com/v1/oauth2/token";
    tok.method = "POST";
    tok.body = "grant_type=client_credentials";
    tok.contentType = "application/x-www-form-urlencoded";
    std::string basic = creds.clientId + ":" + creds.clientSecret;
    tok.authHeader = "Basic " + b64Encode((const uint8_t*)basic.data(), basic.size());
    int st = gwCall(tok, body);
    if (st < 200 || st >= 300) return 0;
    nlohmann::json jt = nlohmann::json::parse(body, nullptr, false);
    if (jt.is_discarded() || !jt.contains("access_token") ||
        !jt["access_token"].is_string())
        return 0;
    const uint64_t kDayFt = 86400ull * 10000000ull;
    uint64_t nowFt = nowFileTime();
    std::string isoStart = ftToIsoUtc(createdFt ? createdFt - kDayFt : nowFt - 90 * kDayFt);
    std::string isoEnd = ftToIsoUtc(nowFt + kDayFt);   // 右边界放宽，防时钟/索引边界抖动
    if (isoStart.empty() || isoEnd.empty()) return 0;
    GatewayRequest sq;
    sq.method = "GET";
    sq.authHeader = "Bearer " + jt["access_token"].get<std::string>();
    sq.url = "https://api-m.paypal.com/v1/reporting/transactions?start_date=" +
             urlEncode(isoStart) + "&end_date=" + urlEncode(isoEnd) +
             "&invoice_number=" + urlEncode(no);
    st = gwCall(sq, body);
    if (st < 200 || st >= 300) return 0;
    nlohmann::json js = nlohmann::json::parse(body, nullptr, false);
    if (js.is_discarded() || !js.contains("transaction_details") ||
        !js["transaction_details"].is_array())
        return 0;
    std::string wantAmt = centsToAmount(cents);   // 美元区固定年付 "36.00"
    for (const auto& it : js["transaction_details"]) {
        if (!it.is_object()) continue;
        if (it.contains("invoice_number") && it["invoice_number"].is_string() &&
            it["invoice_number"].get<std::string>() != no)
            continue;                             // 服务端已按 invoice 过滤，双保险
        std::string status = it.contains("status") && it["status"].is_string()
                                 ? it["status"].get<std::string>() : std::string();
        for (auto& c : status)
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        bool amtOk = false;
        if (it.contains("gross_amount") && it["gross_amount"].is_object()) {
            const auto& ga = it["gross_amount"];
            amtOk = ga.contains("value") && ga["value"].is_string() &&
                    ga["value"].get<std::string>() == wantAmt &&
                    ga.contains("currency_code") && ga["currency_code"].is_string() &&
                    ga["currency_code"].get<std::string>() == "USD";
        }
        if (amtOk && status == "processed") return 1;
        if (status == "denied" || status == "returned" || status == "voided" ||
            status == "cancelled" || status == "reversed")
            return 2;
    }
    return 0;
}

// #2332 风主令（tx 落盘）：重启补账优先走 PDT——回跳时 tx 已即刻落盘，跨重启直接
// 用存的 tx 提交官方 _notify-synch 验真（内嵌 token 即可，不再依赖 REST 凭据）。
// 返回 1=Completed 且金额币种单号全符→落账；2=终态未付/退款→置失联；
// 0=无法确认（pdt-reject/待定/故障）→保持 pending 下次启动再查，绝不凭空落账。
int paypalPdtOnceForOrder(const std::string& no, const PaypalCreds& creds,
                          const char* txn, uint64_t cents) {
    if (!txn || !txn[0]) return 0;
    std::string token = creds.pdtIdentityToken;
    if (token.empty() && !g_noDefaultPdt) token = kPaypalPdtTokenDefault;
    if (token.empty()) return 0;
    GatewayRequest gr;
    gr.url = std::string(kPaypalWebscr);
    gr.method = "POST";
    gr.body = "cmd=_notify-synch&tx=" + urlEncode(txn) + "&at=" + urlEncode(token);
    gr.contentType = "application/x-www-form-urlencoded";
    std::string resp;
    int st = gwCall(gr, resp);
    if (st == 0 || st < 200 || st >= 300) return 0;
    std::map<std::string, std::string> kv;
    if (!pdtParseResp(resp, kv)) return 0;   // FAIL/Invalid：查无或未定→保持 pending
    char amt[32];
    snprintf(amt, sizeof(amt), "%llu.%02llu",
             (unsigned long long)(cents / 100), (unsigned long long)(cents % 100));
    if (kv["invoice"] != no || kv["mc_gross"] != amt || kv["mc_currency"] != "USD")
        return 0;                            // 任一不符=无法确认，绝不凭空落账
    std::string ps = kv["payment_status"];
    for (auto& c : ps)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    if (ps == "completed") return 1;
    if (ps == "denied" || ps == "declined" || ps == "cancelled" || ps == "voided" ||
        ps == "expired" || ps == "failed" || ps == "refunded")
        return 2;                            // 终态未达成→置失联
    return 0;                                // pending 等未定状态：保持原状下次再查
}

// 对账本中状态未更新的订单补检测一次（#11336/#11348）：支付宝走 alipay.trade.query
// 服务端单查；PayPal 走 Transaction Search 按 invoice 回查。账本条目已绑定本机
// 硬件ID+账户名（#11350），别机/别账户的记录根本列不出来。
void redetectPendingOrders() {
    std::vector<pay::OrderRec> pending;
    if (pay::orderListPending(pending) == 0) return;
    for (const auto& rec : pending) {
        std::string no(rec.orderNo);
        if (no.empty()) continue;
        int r = 0;
        if (rec.channel == 0) {
            AlipayCreds creds = aliCredsSnapshot(mockAlipayEnabled());
            if (creds.appId.empty() || creds.appPrivateKeyPkcs8Pem.empty()) continue;
            r = alipayQueryOnceForOrder(no, creds);
        } else {
            PaypalCreds pp = ppCredsSnapshot(mockPaypalEnabled());
            // #2332 风主令：tx 已落盘的单直接 PDT 验真（内嵌 token 即可，跨重启
            // 对账不再依赖 REST 凭据）；未拿到 tx 的单才走 Transaction Search
            if (rec.txn[0])
                r = paypalPdtOnceForOrder(no, pp, rec.txn, rec.amountCents);
            else {
                if (pp.clientId.empty() || pp.clientSecret.empty())
                    continue;                       // 无 tx 且无凭据：保持原状
                r = paypalSearchOnceForOrder(no, pp, rec.amountCents, rec.createdFt);
            }
        }
        if (r == 1) pay::orderSettleFromRestart(no.c_str());
        else if (r == 2) pay::orderMarkDetached(no.c_str());
    }
}

void install() {
    setChannelApi(channelApi());
    setChannelCancelHook(&requestCancel);
    loadEmbeddedCredentials();
    char buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableA("FCC_PAY_CREDS_FILE", buf, sizeof(buf));
    if (n > 0 && n < sizeof(buf)) {
        wchar_t w[MAX_PATH] = {};
        MultiByteToWideChar(CP_UTF8, 0, buf, -1, w, MAX_PATH);
        loadCredentialsFromFile(w);
    }
#ifndef PAY_TESTS
    // #11343 风主令：账本枚举/解密与网关补检测全在后台线程，启动关键路径零注册表 I/O
    std::thread([] {
        Sleep(5000);  // 等出图/网络/凭据就绪后再刷新账本缓存并补检测
        pay::ledgerRefresh();
        redetectPendingOrders();
    }).detach();
#endif
}

bool loadEmbeddedCredentials() {
    if (!kCmAppIdEmb[0] || !kCmPubPemEmb[0] || !kCmPrivPem[0]) return false;
    std::lock_guard<std::mutex> lk(g_mx);
    g_ali.appId = kCmAppIdEmb;
    g_ali.appPrivateKeyPkcs8Pem = kCmPrivPem;
    g_ali.alipayPublicKeyPem = kCmPubPemEmb;
    g_aliSet = true;
    return true;
}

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
            if (pp.contains("hosted_button_id") && pp["hosted_button_id"].is_string())
                g_pp.hostedButtonId = pp["hosted_button_id"].get<std::string>();
            if (pp.contains("pdt_identity_token") && pp["pdt_identity_token"].is_string())
                g_pp.pdtIdentityToken = pp["pdt_identity_token"].get<std::string>();
            if (pp.contains("client_id") && pp["client_id"].is_string())
                g_pp.clientId = pp["client_id"].get<std::string>();
            if (pp.contains("client_secret") && pp["client_secret"].is_string())
                g_pp.clientSecret = pp["client_secret"].get<std::string>();
            if (!g_pp.hostedButtonId.empty() || !g_pp.pdtIdentityToken.empty() ||
                !g_pp.clientId.empty()) {
                g_ppSet = true;
                any = true;
            }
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
    g_noDefaultPdt = false;
}

void setNoDefaultPdtForTest(bool noDefault) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_noDefaultPdt = noDefault;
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
