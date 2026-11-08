// =====================================================================================
// pay_site.cpp — fcc.zyfun.com 站点 API 客户端实现（事务#2625）
// =====================================================================================
// 协议（与 web/server 一致）：
//   POST /api/v1/orders  {"id":64hex,"orders":[{"no","ch","amt","at","txn"}]}
//     → 200 {"id","accepted","deduped","total"} | 429 配额 | 4xx 校验
//   GET  /api/v1/orders?id=64hex
//     → 200 {"id","count","paid_at":[unix...]} | 429 配额
// 流量控制：本地注册表计数（当日 yyyymmdd，上传/查询各 2 次）先行拦截；
// 传输失败(0)不计次；服务器 4xx/5xx/429 计次（服务器同样计次）。
// =====================================================================================
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "pay_site.h"
#include "pay_core.h"
#include "pay_crypto.h"
#include "../net/net_http.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <mutex>
#include <thread>

using json = nlohmann::json;

namespace pay {
namespace site {

// ---- 配置常量 ----
static const wchar_t* kQuotaKeyDefault = L"Software\\FlowSeeSee\\site";
static const char* kBaseDefault = "https://fcc.zyfun.com";
static const char* kVisitMarker = "fccweb-visit-v1";
// 访问令牌共享密钥（与服务端 /etc/fccweb.env VISIT_KEY 一致; 风主令 #12400）
static const char* kVisitKeyHex =
    "d4e544066d47c834c340985383a8d2ef354f52cfd3955335babba88f5c0fbc2b";
// 订单上传防伪共享密钥（与服务端 /etc/fccweb.env ORDER_KEY 一致; 风主令 #12402）
static const char* kOrderKeyHex =
    "bf48bcabdb08d8871914f1ee25916fafd6218dc0ad0e8a95d9e25a48c0244c4a";
static const uint32_t kTimeoutMs = 10000;        // 订单上传/查询 10s(风主令)
static const uint32_t kTeleTimeoutMs = 3000;     // 遥测 3s(风主令: 严禁拖慢体验; 超时当日不重发)
static const int kDailyQuota = 2;          // 上传/查询 各 2 次/日（风主令）
static const size_t kMaxOrdersPerUpload = 32;  // 服务端单请求上限

// ---- 测试钩子状态 ----
#ifdef PAY_TESTS
static HttpFn g_httpForTest = nullptr;
static std::wstring g_quotaKeyForTest;
static std::string g_baseForTest;
#endif

static const wchar_t* quotaKey() {
#ifdef PAY_TESTS
    if (!g_quotaKeyForTest.empty()) return g_quotaKeyForTest.c_str();
#endif
    return kQuotaKeyDefault;
}

static std::string baseUrl() {
#ifdef PAY_TESTS
    if (!g_baseForTest.empty()) return g_baseForTest;
#endif
    return kBaseDefault;
}

// ---------------------------------------------------------------------------
// 传输（生产=net:: 同步调用；PAY_TESTS 注入）。仅 worker 线程调用！
// ---------------------------------------------------------------------------
static int productionHttp(const HttpRequest& r, std::string& respBody) {
    net::HttpHeaders headers;
    if (!r.visitToken.empty())
        headers.push_back({"X-Visit-Token", r.visitToken});   // 站点识别访问来源(#12400)
    if (r.method == "POST" && !r.contentType.empty())
        headers.push_back({"Content-Type", r.contentType});
    const uint32_t tmo = r.timeoutMs ? r.timeoutMs : kTimeoutMs;
    net::HttpResult res = (r.method == "GET")
        ? net::get(r.url, headers, tmo)
        : net::post(r.url, r.body, headers, tmo);
    respBody = std::move(res.body);
    return (int)res.status;   // 0 = 传输层失败
}

#ifdef PAY_TESTS
static int testHttpStub(const HttpRequest&, std::string&) { return 0; }  // 默认桩：传输失败
static HttpFn g_http = &testHttpStub;
#else
static HttpFn g_http = &productionHttp;
#endif

static int httpCall(const HttpRequest& r, std::string& respBody) {
    return g_http(r, respBody);
}

// ---------------------------------------------------------------------------
// 设备标识: SHA256( lower(账户utf8) "|" hex(hwid16) )
// ---------------------------------------------------------------------------
std::string deviceId() {
    std::string acct = accountNameUtf8();   // pay_core: 已小写归一
    for (auto& c : acct)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');   // 双保险
    uint8_t hw[16] = {};
    paycrypto::hwidFingerprint(hw);
    std::string mat = acct;
    mat += '|';
    mat += paycrypto::toHex(hw, sizeof(hw));
    uint8_t d[32] = {};
    paycrypto::sha256((const uint8_t*)mat.data(), mat.size(), d);
    return paycrypto::toHex(d, sizeof(d));
}

// ---------------------------------------------------------------------------
// 访问令牌(#12400): AES-256-GCM( "<设备id>|fccweb-visit-v1" ) → base64url(iv|ct|tag)
// 设备id = SHA-256(账户名|硬件指纹) 单向散列——令牌不含硬件/账户原文, 无隐私可泄露;
// 服务端以共享 VISIT_KEY 解密验标记 → 识别访问来源（限次主体=设备id 而非 IP）
// ---------------------------------------------------------------------------
static void hexToBytes(const char* hex, uint8_t* out, size_t n) {
    static const char* hexd = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        const char* hi = strchr(hexd, hex[i * 2]);
        const char* lo = strchr(hexd, hex[i * 2 + 1]);
        out[i] = (uint8_t)(((hi ? hi - hexd : 0) << 4) | (lo ? lo - hexd : 0));
    }
}

static std::string b64url(const uint8_t* d, size_t n) {
    static const char* tbl =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve((n * 8 + 5) / 6);
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < n; i++) {
        acc = (acc << 8) | d[i];
        bits += 8;
        while (bits >= 6) {
            bits -= 6;
            out += tbl[(acc >> bits) & 63];
        }
    }
    if (bits > 0) out += tbl[(acc << (6 - bits)) & 63];
    return out;
}

std::string visitToken() {
    uint8_t key[32];
    hexToBytes(kVisitKeyHex, key, sizeof(key));
    uint8_t iv[12];
    if (!paycrypto::randBytes(iv, sizeof(iv))) return "";
    const std::string plain = deviceId() + "|" + kVisitMarker;
    std::vector<uint8_t> ct(plain.size());
    uint8_t tag[16];
    if (!paycrypto::aesGcm(key, iv, nullptr, 0,
                           (const uint8_t*)plain.data(), plain.size(),
                           ct.data(), tag, true))
        return "";
    std::vector<uint8_t> blob;
    blob.reserve(sizeof(iv) + ct.size() + sizeof(tag));
    blob.insert(blob.end(), iv, iv + sizeof(iv));
    blob.insert(blob.end(), ct.begin(), ct.end());
    blob.insert(blob.end(), tag, tag + sizeof(tag));
    return b64url(blob.data(), blob.size());
}

std::string visitUrl() {
    // #12415 风主令：有效设备令牌访问白名单不做次数限制——直返带令牌 URL
    std::string tok = visitToken();
    if (tok.empty()) return kBaseDefault;   // 极端失败降级: 裸 URL(匿名限次)
    return std::string(kBaseDefault) + "/?v=" + tok;
}

// ---------------------------------------------------------------------------
// 订单防伪签名(#12402): HMAC-SHA256(ORDER_KEY, "fcc-order-v1|no|ch|amt|at|txn")
// 仅真实结算账本(status==1)上传路径能产生——服务端验签拒绝一切无签名订单
// ---------------------------------------------------------------------------
static std::string orderSig(const std::string& no, int ch, int64_t amt,
                            int64_t at, const std::string& txn) {
    uint8_t key[32];
    hexToBytes(kOrderKeyHex, key, sizeof(key));
    char head[80];
    snprintf(head, sizeof(head), "fcc-order-v1|%s|%d|", no.c_str(), ch);
    std::string mat = head;
    mat += std::to_string(amt);
    mat += '|';
    mat += std::to_string(at);
    mat += '|';
    mat += txn;
    uint8_t d[32];
    paycrypto::hmacSha256(key, sizeof(key), (const uint8_t*)mat.data(), mat.size(), d);
    return paycrypto::toHex(d, sizeof(d));
}

#ifdef PAY_TESTS
std::string orderSigForTest(const char* no, int ch, int64_t amt, int64_t at,
                            const char* txn) {
    return orderSig(no ? no : "", ch, amt, at, txn ? txn : "");
}
#endif

// ---------------------------------------------------------------------------
// 本地日配额（注册表；worker 线程串行访问，仅异步上传路径加锁）
// ---------------------------------------------------------------------------
struct QuotaState {
    std::wstring day;   // yyyymmdd（本机本地日期）
    int up = 0;
    int q = 0;
};

static std::wstring todayStr() {
    time_t t = time(nullptr);
    tm lt{};
    localtime_s(&lt, &t);
    wchar_t buf[16];
    swprintf(buf, 16, L"%04d%02d%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
    return buf;
}

static std::mutex g_quotaMx;

static bool quotaLoad(QuotaState& out) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, quotaKey(), 0, KEY_READ, &k) != ERROR_SUCCESS)
        return false;
    wchar_t day[16] = {};
    DWORD dayLen = sizeof(day);
    DWORD up = 0, q = 0, type = 0, cb = sizeof(DWORD);
    bool ok = true;
    if (RegQueryValueExW(k, L"day", nullptr, &type, (LPBYTE)day, &dayLen) != ERROR_SUCCESS ||
        type != REG_SZ)
        ok = false;
    else {
        out.day.assign(day, dayLen / sizeof(wchar_t));
        while (!out.day.empty() && out.day.back() == L'\0') out.day.pop_back();
    }
    if (RegQueryValueExW(k, L"up", nullptr, nullptr, (LPBYTE)&up, &cb) == ERROR_SUCCESS)
        out.up = (int)up;
    cb = sizeof(DWORD);
    if (RegQueryValueExW(k, L"q", nullptr, nullptr, (LPBYTE)&q, &cb) == ERROR_SUCCESS)
        out.q = (int)q;
    RegCloseKey(k);
    return ok;
}

static bool quotaSave(const QuotaState& s) {
    HKEY k = nullptr;
    DWORD disp = 0;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, quotaKey(), 0, nullptr,
                        REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &k, &disp) != ERROR_SUCCESS)
        return false;
    RegSetValueExW(k, L"day", 0, REG_SZ, (const BYTE*)s.day.c_str(),
                   (DWORD)((s.day.size() + 1) * sizeof(wchar_t)));
    DWORD up = (DWORD)s.up, q = (DWORD)s.q;
    RegSetValueExW(k, L"up", 0, REG_DWORD, (const BYTE*)&up, sizeof(up));
    RegSetValueExW(k, L"q", 0, REG_DWORD, (const BYTE*)&q, sizeof(q));
    RegCloseKey(k);
    return true;
}

// 计次；返回 false=当日已耗尽（不计次）
static bool quotaTake(bool upload) {
    std::lock_guard<std::mutex> lk(g_quotaMx);
    QuotaState s;
    quotaLoad(s);
    std::wstring today = todayStr();
    if (s.day != today) { s.day = today; s.up = 0; s.q = 0; }
    int& v = upload ? s.up : s.q;
    if (v >= kDailyQuota) return false;
    ++v;
    return quotaSave(s);
}

// 传输失败回滚（请求未到达服务器，不计次）
static void quotaRollback(bool upload) {
    std::lock_guard<std::mutex> lk(g_quotaMx);
    QuotaState s;
    quotaLoad(s);
    if (s.day != todayStr()) return;
    int& v = upload ? s.up : s.q;
    if (v > 0) { --v; quotaSave(s); }
}

// ---------------------------------------------------------------------------
// 安装/活跃遥测（#12413 风主令）。注册表值（quotaKey() 下, 测试可重定向）:
//   tele_ibday  安装基准日 yyyymmdd（active 周期起点; 老用户首次激活时=今天）
//   tele_aday   上次 active 成功日（每日模式去重）
//   tele_amonth 上次 active 成功月 yyyymm（每月模式去重）
//   tele_atry   上次 active 尝试日（失败也记, 当日不再试——宁错过不多发）
// ---------------------------------------------------------------------------
static int daySerial(const std::wstring& ymd) {   // yyyymmdd → 天序号（差值=天数）
    if (ymd.size() != 8) return -1;
    std::tm t = {};
    swscanf(ymd.c_str(), L"%4d%2d%2d", &t.tm_year, &t.tm_mon, &t.tm_mday);
    t.tm_year -= 1900;
    t.tm_mon -= 1;
    return (int)(_mkgmtime(&t) / 86400);
}

static std::wstring regGetStr(HKEY k, const wchar_t* name) {
    wchar_t buf[16] = {};
    DWORD len = sizeof(buf), type = 0;
    if (RegQueryValueExW(k, name, nullptr, &type, (LPBYTE)buf, &len) != ERROR_SUCCESS ||
        type != REG_SZ)
        return L"";
    std::wstring s(buf, len / sizeof(wchar_t));
    while (!s.empty() && s.back() == L'\0') s.pop_back();
    return s;
}

bool telemetrySend(const char* event, const char* ver, const char* lang) {
    if (!event || !*event) return false;
    std::string id = deviceId();
    if (id.empty()) return false;
    json body = {{"id", id},
                 {"event", event},
                 {"ver", ver ? ver : ""},
                 {"lang", lang ? lang : ""}};
    HttpRequest r;
    r.url = baseUrl() + "/api/v1/telemetry";
    r.method = "POST";
    r.body = body.dump();
    r.contentType = "application/json";
    r.visitToken = visitToken();
    r.timeoutMs = kTeleTimeoutMs;   // 遥测 3s(风主令)
    std::string resp;
    return httpCall(r, resp) == 200;
}

bool telemetryActive(const char* ver, const char* lang) {
    std::unique_lock<std::mutex> lk(g_quotaMx);
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, quotaKey(), 0, nullptr,
                        REG_OPTION_NON_VOLATILE, KEY_READ | KEY_WRITE, nullptr,
                        &k, nullptr) != ERROR_SUCCESS)
        return false;   // 注册表异常: 宁错过
    std::wstring today = todayStr(), month = today.substr(0, 6);
    if (regGetStr(k, L"tele_atry") == today) {
        RegCloseKey(k);
        return true;    // 今日已尝试（成功或失败）——当日发送动作至多 1 次
    }
    std::wstring ibday = regGetStr(k, L"tele_ibday");
    if (ibday.empty()) {
        ibday = today;  // 老用户首次带遥测版本: 以今天为周期基准
        RegSetValueExW(k, L"tele_ibday", 0, REG_SZ, (const BYTE*)ibday.c_str(),
                       (DWORD)((ibday.size() + 1) * sizeof(wchar_t)));
    }
    int ib = daySerial(ibday), cur = daySerial(today);
    bool dailyPhase = (ib < 0 || cur < 0) ? true : (cur - ib < 7);   // 前 7 日每日 1 次
    bool need = dailyPhase ? regGetStr(k, L"tele_aday") != today
                           : regGetStr(k, L"tele_amonth") != month;
    if (!need) {
        RegCloseKey(k);
        return true;
    }
    RegSetValueExW(k, L"tele_atry", 0, REG_SZ, (const BYTE*)today.c_str(),
                   (DWORD)((today.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    lk.unlock();
    bool ok = telemetrySend("active", ver, lang);
    lk.lock();
    HKEY k2 = nullptr;
    if (ok && RegCreateKeyExW(HKEY_CURRENT_USER, quotaKey(), 0, nullptr,
                              REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr,
                              &k2, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(k2, L"tele_aday", 0, REG_SZ, (const BYTE*)today.c_str(),
                       (DWORD)((today.size() + 1) * sizeof(wchar_t)));
        RegSetValueExW(k2, L"tele_amonth", 0, REG_SZ, (const BYTE*)month.c_str(),
                       (DWORD)((month.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(k2);
    }
    return ok;
}

void telemetrySendAsync(const char* event, const char* ver, const char* lang) {
#ifdef PAY_TESTS
    return;   // 测试确定性: 异步路径禁用（直接调 telemetrySend 验证）
#else
    std::string ev = event ? event : "", v = ver ? ver : "", l = lang ? lang : "";
    std::thread([ev, v, l] { telemetrySend(ev.c_str(), v.c_str(), l.c_str()); }).detach();
#endif
}

void telemetryActiveAsync(const char* ver, const char* lang) {
#ifdef PAY_TESTS
    return;   // 测试确定性: 异步路径禁用（直接调 telemetryActive 验证）
#else
    std::string v = ver ? ver : "", l = lang ? lang : "";
    std::thread([v, l] { telemetryActive(v.c_str(), l.c_str()); }).detach();
#endif
}

// ---------------------------------------------------------------------------
// 上传
// ---------------------------------------------------------------------------
UploadResult uploadSettled() {
    UploadResult out;
    std::vector<OrderRec> led;
    ledgerSnapshot(led);

    json orders = json::array();
    std::vector<json> items;
    std::vector<std::string> pickedNos;   // 本次实际发送的单号（成功后逐单标记）
    items.reserve(led.size());
    for (const auto& r : led) {
        // 仅已结算且未成功上报过的订单（#12411 风主令：注册表标记严格防重复上传）
        if (r.status != 1 || r.uploaded) continue;
        json o;
        // 支付时间：账本仅存订单创建 FILETIME（落账时刻未持久化；当面付/PDT 从
        // 创建到结算差异数分钟内），以创建时间作为 paid_at 上报
        int64_t at = (int64_t)((r.createdFt - 116444736000000000ULL) / 10000000ULL);
        o["no"] = std::string(r.orderNo);
        o["ch"] = r.channel;
        o["amt"] = (int64_t)r.amountCents;
        o["at"] = at;
        o["txn"] = std::string(r.txn);
        o["sig"] = orderSig(std::string(r.orderNo), r.channel,
                            (int64_t)r.amountCents, at, std::string(r.txn));
        items.push_back(o);
    }
    if (items.empty()) { out.ok = true; return out; }   // 无待上报订单：不耗配额

    // 服务端单请求 ≤32：超限取最近 32 单（其余留待下日轮转）
    if (items.size() > kMaxOrdersPerUpload) {
        // 按时间降序取前 32（简单选择：逐个剔除最旧）
        std::vector<size_t> idx(items.size());
        for (size_t i = 0; i < idx.size(); i++) idx[i] = i;
        std::sort(idx.begin(), idx.end(), [&](size_t a, size_t b) {
            return items[a]["at"].get<int64_t>() > items[b]["at"].get<int64_t>();
        });
        json picked = json::array();
        for (size_t i = 0; i < kMaxOrdersPerUpload; i++) picked.push_back(items[idx[i]]);
        orders = picked;
    } else {
        orders = json(items);
    }
    for (const auto& o : orders) pickedNos.push_back(o["no"].get<std::string>());

    if (!quotaTake(true)) { out.quotaHit = true; return out; }

    json req;
    req["id"] = deviceId();
    req["orders"] = orders;
    HttpRequest hreq;
    hreq.url = baseUrl() + "/api/v1/orders";
    hreq.method = "POST";
    hreq.contentType = "application/json";
    hreq.body = req.dump();
    hreq.visitToken = visitToken();   // 站点识别访问来源(#12400)
    std::string resp;
    int st = httpCall(hreq, resp);
    if (st == 0) { quotaRollback(true); return out; }   // 传输失败不计次
    if (st == 429) { out.quotaHit = true; return out; }
    if (st < 200 || st >= 300) return out;
    try {
        json j = json::parse(resp);
        out.accepted = j.value("accepted", 0);
        out.total = j.value("total", (int64_t)0);
        out.ok = true;
        // 服务器 2xx = 本批全部登记成功（新接受或幂等去重）→ 逐单标记，
        // 之后永不再传（#12411 防重复上传）
        for (const auto& no : pickedNos) orderMarkUploaded(no.c_str());
    } catch (...) {
        // 2xx 但响应异常：视为失败（配额已计次，服务器已收到；不标记，下次重传由服务端幂等）
    }
    return out;
}

// ---------------------------------------------------------------------------
// 查询
// ---------------------------------------------------------------------------
QueryResult queryOrders() {
    QueryResult out;
    if (!quotaTake(false)) { out.quotaHit = true; return out; }
    HttpRequest hreq;
    hreq.url = baseUrl() + "/api/v1/orders?id=" + deviceId();
    hreq.method = "GET";
    hreq.visitToken = visitToken();   // 站点识别访问来源(#12400)
    std::string resp;
    int st = httpCall(hreq, resp);
    if (st == 0) { quotaRollback(false); return out; }
    if (st == 429) { out.quotaHit = true; return out; }
    if (st != 200) return out;
    try {
        json j = json::parse(resp);
        out.count = j.value("count", (int64_t)0);
        if (j.contains("paid_at") && j["paid_at"].is_array())
            for (const auto& t : j["paid_at"]) out.paidAt.push_back(t.get<int64_t>());
        out.ok = true;
    } catch (...) {
    }
    return out;
}

// ---------------------------------------------------------------------------
// 落账后的后台尽力上传（多单连发只允许一个在途线程；快照含此前全部已结算单）
// ---------------------------------------------------------------------------
static std::atomic<bool> g_inFlight{false};

void notifySettledAsync() {
#ifdef PAY_TESTS
    return;   // 测试确定性：异步路径禁用（直接调 uploadSettled 验证逻辑）
#else
    bool expect = false;
    if (!g_inFlight.compare_exchange_strong(expect, true)) return;
    std::thread([] {
        uploadSettled();   // 静默尽力；失败不打扰（次日或下次落账再试）
        g_inFlight.store(false);
    }).detach();
#endif
}

#ifdef PAY_TESTS
void setHttpForTest(HttpFn fn) { g_http = fn ? fn : &testHttpStub; }
void setRegKeyForTest(const wchar_t* path) { g_quotaKeyForTest = path ? path : L""; }
void setBaseForTest(const char* url) { g_baseForTest = url ? url : ""; }
void resetQuotaForTest() {
    std::lock_guard<std::mutex> lk(g_quotaMx);
    RegDeleteTreeW(HKEY_CURRENT_USER, quotaKey());
}
#endif

}  // namespace site
}  // namespace pay
