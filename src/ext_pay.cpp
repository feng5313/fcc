// ============================================================================
// ext_pay.cpp — 插件/扩展单独付费实现(仅 Windows, 独立于 src/pay/ 主体付费)
// ============================================================================
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>  // BCryptGenRandom(机器盐生成)
#pragma comment(lib, "bcrypt.lib")

#include "ext_pay.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <shellapi.h>

#include <imgui.h>
#include <nlohmann/json.hpp>

#include "i18n.h"
#include "str_convert.h"

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace extpay {

namespace {

constexpr const wchar_t* kRootKey = L"Software\\FlowSeeSee\\ExtPay";
constexpr uint64_t kDayFt = 10000000ULL * 86400;
constexpr size_t kMaxDataBytes = 4096;

// ---- SHA-256（公有域算法; 防手改校验用） ----
struct Sha256 {
    uint32_t h[8];
    uint64_t len = 0;
    uint8_t buf[64];
    size_t buflen = 0;
    static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    Sha256() { reset(); }
    void reset() {
        static const uint32_t H0[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372,
                                       0xa54ff53a, 0x510e527f, 0x9b05688c,
                                       0x1f83d9ab, 0x5be0cd19};
        memcpy(h, H0, sizeof(h));
        len = 0;
        buflen = 0;
    }
    void update(const void* data, size_t n) {
        const uint8_t* p = (const uint8_t*)data;
        len += n;
        while (n > 0) {
            size_t take = std::min(n, (size_t)64 - buflen);
            memcpy(buf + buflen, p, take);
            buflen += take;
            p += take;
            n -= take;
            if (buflen == 64) {
                block();
                buflen = 0;
            }
        }
    }
    void finish(uint8_t out[32]) {
        uint64_t bits = len * 8;
        uint8_t pad = 0x80, z = 0;
        update(&pad, 1);
        while (buflen != 56) update(&z, 1);
        uint8_t lb[8];
        for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - i * 8));
        update(lb, 8);
        for (int i = 0; i < 8; i++) {
            out[i * 4] = (uint8_t)(h[i] >> 24);
            out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
            out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
            out[i * 4 + 3] = (uint8_t)h[i];
        }
    }
    void block() {
        static const uint32_t K[64] = {
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,
            0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
            0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,
            0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
            0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
            0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
            0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,
            0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,
            0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
            0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)buf[i * 4] << 24) | ((uint32_t)buf[i * 4 + 1] << 16) |
                   ((uint32_t)buf[i * 4 + 2] << 8) | (uint32_t)buf[i * 4 + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5],
                 g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
};

std::string sha256Hex(const std::string& s) {
    Sha256 c;
    c.update(s.data(), s.size());
    uint8_t d[32];
    c.finish(d);
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", d[i]);
    return std::string(hex, 64);
}

// ---- 机器盐（根键下 ".k"; 手改/删除=既有记录全部失效, 保守自愈） ----
std::mutex g_saltMx;
std::string g_salt;
bool g_saltReady = false;

std::wstring rootPathWith(const std::wstring& leaf) {
    return std::wstring(kRootKey) + L"\\" + leaf;
}

bool ensureSaltLocked() {
    if (g_saltReady) return true;
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRootKey, 0, nullptr, 0,
                        KEY_READ | KEY_WRITE, nullptr, &k,
                        nullptr) != ERROR_SUCCESS)
        return false;
    wchar_t v[256] = {};
    DWORD sz = sizeof(v);
    DWORD ty = 0;
    LONG r = RegQueryValueExW(k, L".k", nullptr, &ty, (LPBYTE)v, &sz);
    if (r == ERROR_SUCCESS && ty == REG_SZ && v[0]) {
        g_salt = fcc::wideToUtf8(v);
        g_saltReady = true;
        RegCloseKey(k);
        return true;
    }
    // 首次生成: CNG 随机 32 字节 → 64 hex
    std::string s;
    {
        unsigned char raw[32] = {};
        if (BCryptGenRandom(nullptr, raw, sizeof(raw),
                            BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
            RegCloseKey(k);
            return false;
        }
        char hex[65];
        for (int i = 0; i < 32; i++)
            snprintf(hex + i * 2, 3, "%02x", raw[i]);
        s.assign(hex, 64);
    }
    s.resize(64);
    std::wstring w = fcc::utf8ToWide(s);
    if (RegSetValueExW(k, L".k", 0, REG_SZ, (const BYTE*)w.c_str(),
                       (DWORD)((w.size() + 1) * sizeof(wchar_t))) != ERROR_SUCCESS) {
        RegCloseKey(k);
        return false;
    }
    g_salt = s;
    g_saltReady = true;
    RegCloseKey(k);
    return true;
}

std::string salt() {
    std::lock_guard<std::mutex> lk(g_saltMx);
    ensureSaltLocked();
    return g_salt;
}

std::string signOf(const std::string& id, const std::string& payload) {
    return sha256Hex(id + "\n" + payload + "\n" + salt()).substr(0, 32);
}

// 记录序列化（nlohmann 转义 data 任意字符串）
std::string serializeRec(uint64_t trialStart, int trialDays, bool paid,
                         uint64_t paidAt, const std::string& data) {
    json j;
    j["trial_start"] = trialStart;
    j["trial_days"] = trialDays;
    j["paid"] = paid ? 1 : 0;
    j["paid_at"] = paidAt;
    j["data"] = data;
    return j.dump();
}

bool deserializeRec(const std::string& payload, Info& out) {
    json j = json::parse(payload, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return false;
    auto u64 = [&](const char* k) -> uint64_t {
        auto it = j.find(k);
        if (it == j.end() || !it->is_number_unsigned()) return 0;
        return it->get<uint64_t>();
    };
    auto itD = j.find("trial_days");
    auto itP = j.find("paid");
    out.trialStartFt = u64("trial_start");
    out.trialDays =
        (itD != j.end() && itD->is_number_integer()) ? itD->get<int>() : 0;
    out.paid = itP != j.end() && itP->is_number_integer() && itP->get<int>() != 0;
    out.paidAtFt = u64("paid_at");
    auto itData = j.find("data");
    if (itData != j.end() && itData->is_string())
        out.data = itData->get<std::string>();
    return true;
}

bool readValueRaw(HKEY k, const wchar_t* name, std::string& out) {
    DWORD ty = 0, sz = 0;
    if (RegQueryValueExW(k, name, nullptr, &ty, nullptr, &sz) != ERROR_SUCCESS ||
        (ty != REG_SZ && ty != REG_EXPAND_SZ))
        return false;
    std::wstring w(sz / sizeof(wchar_t) + 1, L'\0');
    if (RegQueryValueExW(k, name, nullptr, &ty, (LPBYTE)&w[0], &sz) !=
        ERROR_SUCCESS)
        return false;
    w.resize(wcsnlen(w.c_str(), w.size()));
    out = fcc::wideToUtf8(w);
    return true;
}

// 写单条记录(v+s); 全部-or-无(先写s后写v不成立 — 以最后写v为准, 顺序: v后s,
// 中断=校验失败按无记录处理, 保守安全)
bool writeRecord(const std::string& id, const std::string& payload) {
    HKEY k = nullptr;
    std::wstring sub = rootPathWith(fcc::utf8ToWide(id));
    if (RegCreateKeyExW(HKEY_CURRENT_USER, sub.c_str(), 0, nullptr, 0,
                        KEY_WRITE, nullptr, &k,
                        nullptr) != ERROR_SUCCESS)
        return false;
    std::wstring wv = fcc::utf8ToWide(payload);
    std::string sig = signOf(id, payload);
    std::wstring ws = fcc::utf8ToWide(sig);
    bool ok =
        RegSetValueExW(k, L"v", 0, REG_SZ, (const BYTE*)wv.c_str(),
                       (DWORD)((wv.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS &&
        RegSetValueExW(k, L"s", 0, REG_SZ, (const BYTE*)ws.c_str(),
                       (DWORD)((ws.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    RegCloseKey(k);
    return ok;
}

// ---- 声明表 ----
std::mutex g_declMx;
std::map<std::string, Decl> g_decls;

// ---- 对话框状态 ----
std::mutex g_dlgMx;
bool g_dlgOpen = false;
bool g_dlgReq = false;
std::string g_dlgId;
// 快照(打开后首帧填充; Info 每0.5s刷新)
bool g_dlgSnap = false;
bool g_dlgHasDecl = false;
Decl g_dlgDecl;
Info g_dlgInfo;
double g_dlgInfoAt = 0;

fs::path exeDirPath() {
    wchar_t buf[MAX_PATH * 4] = {};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH * 4);
    if (n == 0 || n >= MAX_PATH * 4) return fs::path();
    return fs::path(buf).parent_path();
}

}  // namespace

// ---- 公共接口 ----

bool safeId(const std::string& id) {
    if (id.empty() || id.size() > 128 || id[0] == '.') return false;
    if (id.find('/') != std::string::npos ||
        id.find('\\') != std::string::npos || id.find("..") != std::string::npos)
        return false;
    return true;
}

uint64_t nowFileTime() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return u.QuadPart;
}

Info query(const std::string& id) {
    Info out;
    if (!safeId(id)) return out;
    HKEY k = nullptr;
    std::wstring sub = rootPathWith(fcc::utf8ToWide(id));
    if (RegOpenKeyExW(HKEY_CURRENT_USER, sub.c_str(), 0, KEY_READ, &k) !=
        ERROR_SUCCESS)
        return out;
    std::string v, s;
    bool gotV = readValueRaw(k, L"v", v);
    readValueRaw(k, L"s", s);
    RegCloseKey(k);
    if (!gotV || v.empty() || v.size() > 4096) return out;
    if (s.empty() || s != signOf(id, v)) return out;  // 篡改/损坏 → 无记录
    if (!deserializeRec(v, out)) return out;
    out.has = true;
    return out;
}

bool record(const std::string& id, const std::string& data) {
    if (!safeId(id) || data.size() > kMaxDataBytes) return false;
    Info cur = query(id);
    uint64_t now = nowFileTime();
    uint64_t ts = cur.has ? cur.trialStartFt : now;
    int days = cur.has ? cur.trialDays : 30;
    return writeRecord(id, serializeRec(ts, days, true, now, data));
}

bool beginTrial(const std::string& id, int days) {
    if (!safeId(id)) return false;
    if (days < 30) days = 30;  // 风主令: 收费必须提供1个月试用(保底)
    Info cur = query(id);
    if (cur.has) return false;  // 幂等: 已有记录不动
    return writeRecord(id, serializeRec(nowFileTime(), days, false, 0, ""));
}

int trialLeftDays(const Info& info) {
    if (!info.has || info.paid || info.trialDays <= 0 ||
        info.trialStartFt == 0)
        return 0;
    uint64_t endFt = info.trialStartFt + (uint64_t)info.trialDays * kDayFt;
    uint64_t now = nowFileTime();
    if (now >= endFt) return 0;
    return (int)((endFt - now + kDayFt - 1) / kDayFt);
}

bool trialExpired(const Info& info) {
    return info.has && !info.paid && trialLeftDays(info) == 0;
}

bool parseDecl(const std::string& js, Decl& out) {
    json j = json::parse(js, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return false;
    auto sField = [&](const char* k) -> std::string {
        auto it = j.find(k);
        return (it != j.end() && it->is_string()) ? it->get<std::string>() : "";
    };
    auto itPaid = j.find("paid");
    out.paid = itPaid != j.end() && itPaid->is_boolean() && itPaid->get<bool>();
    out.price = sField("price");
    out.payUrl = sField("pay_url");
    out.payDesc = sField("pay_desc");
    out.name = sField("name");
    out.id = sField("id");
    auto itDays = j.find("trial_days");
    out.trialDays = 30;
    if (itDays != j.end() && itDays->is_number_integer()) {
        int v = itDays->get<int>();
        out.trialDays = v > 0 ? v : 30;
    }
    return true;
}

void setDecl(const std::string& id, const Decl& d) {
    std::lock_guard<std::mutex> lk(g_declMx);
    g_decls[id] = d;
}

bool getDecl(const std::string& id, Decl& out) {
    std::lock_guard<std::mutex> lk(g_declMx);
    auto it = g_decls.find(id);
    if (it == g_decls.end()) return false;
    out = it->second;
    return true;
}

std::vector<std::string> declaredIds() {
    std::vector<std::string> v;
    std::lock_guard<std::mutex> lk(g_declMx);
    v.reserve(g_decls.size());
    for (auto& kv : g_decls) v.push_back(kv.first);
    return v;
}

bool loadDeclFile(const std::string& relPathUtf8) {
    try {
        // 绝对路径直接用(本地目录扩展清单); 相对路径基于 exe 目录, 禁 ".."
        fs::path p = fcc::utf8ToPath(relPathUtf8);
        if (p.is_relative()) {
            if (relPathUtf8.find("..") != std::string::npos) return false;
            p = exeDirPath() / p;
        }
        std::ifstream f(p, std::ios::binary);
        if (!f) return false;
        std::string js((std::istreambuf_iterator<char>(f)),
                       std::istreambuf_iterator<char>());
        Decl d;
        if (!parseDecl(js, d)) return false;
        // 记账 id: 清单自定义 > 推导(清单在 extensions/<pkg>/ → pkg;
        // plugins/<base>.market.json → base)
        std::string id = d.id;
        if (id.empty()) {
            std::string norm = relPathUtf8;
            std::replace(norm.begin(), norm.end(), '\\', '/');
            size_t last = norm.find_last_of('/');
            std::string file = last == std::string::npos ? norm
                                                         : norm.substr(last + 1);
            if (_stricmp(file.c_str(), "fcc_market.json") == 0) {
                size_t prev = norm.find_last_of('/', last - 1);
                id = prev == std::string::npos
                         ? norm
                         : norm.substr(prev + 1, last - prev - 1);
            } else {
                const char* suf = ".market.json";
                if (file.size() > strlen(suf) && _stricmp(
                        file.c_str() + file.size() - strlen(suf), suf) == 0)
                    file.resize(file.size() - strlen(suf));
                id = file;
            }
        }
        if (!safeId(id)) return false;
        setDecl(id, d);
        return true;
    } catch (...) {
        return false;
    }
}

void requestDialog(const std::string& id) {
    if (!safeId(id)) return;
    std::lock_guard<std::mutex> lk(g_dlgMx);
    g_dlgId = id;
    g_dlgReq = true;
}

bool dialogActive() {
    std::lock_guard<std::mutex> lk(g_dlgMx);
    return g_dlgOpen;
}

void renderDialog() {
    std::string id;
    bool open = false;
    {
        std::lock_guard<std::mutex> lk(g_dlgMx);
        if (g_dlgReq) {
            g_dlgReq = false;
            g_dlgOpen = true;
            g_dlgSnap = false;
        }
        open = g_dlgOpen;
        id = g_dlgId;
    }
    if (!open || id.empty()) return;

    // 首帧快照: 声明(getDecl → 磁盘清单兜底)
    if (!g_dlgSnap) {
        g_dlgSnap = true;
        g_dlgHasDecl = getDecl(id, g_dlgDecl);
        if (!g_dlgHasDecl) {
            // 兜底: 扩展包清单 / 插件清单
            if (loadDeclFile("extensions/" + id + "/fcc_market.json"))
                g_dlgHasDecl = getDecl(id, g_dlgDecl);
            else if (loadDeclFile("plugins/" + id + ".market.json"))
                g_dlgHasDecl = getDecl(id, g_dlgDecl);
        }
    }
    // Info 每 0.5s 刷新(record 后状态自动跟进)
    if (ImGui::GetTime() - g_dlgInfoAt > 0.5) {
        g_dlgInfoAt = ImGui::GetTime();
        g_dlgInfo = query(id);
    }

    ImGui::SetNextWindowPos(
        ImVec2(ImGui::GetIO().DisplaySize.x * 0.5f,
               ImGui::GetIO().DisplaySize.y * 0.5f),
        ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(ImGui::GetIO().DisplaySize.x * 0.42f, 0),
                             ImGuiCond_Appearing);
    if (!ImGui::Begin((std::string(_("插件付费")) + "###ExtPayDlg##" + id)
                          .c_str(),
                      &open, ImGuiWindowFlags_AlwaysAutoResize |
                                 ImGuiWindowFlags_NoCollapse |
                                 ImGuiWindowFlags_NoSavedSettings)) {
        if (!open) {
            std::lock_guard<std::mutex> lk(g_dlgMx);
            g_dlgOpen = false;
        }
        ImGui::End();
        return;
    }

    std::string title =
        (!g_dlgHasDecl || g_dlgDecl.name.empty()) ? id : g_dlgDecl.name;
    ImGui::TextColored(ImVec4(0.45f, 0.75f, 1.0f, 1), "%s", title.c_str());
    ImGui::Separator();
    if (g_dlgHasDecl && g_dlgDecl.paid) {
        if (!g_dlgDecl.price.empty())
            ImGui::Text("%s %s", _("价格:"), g_dlgDecl.price.c_str());
        // 状态行
        if (g_dlgInfo.paid) {
            ImGui::TextColored(ImVec4(0.3f, 1.0f, 0.3f, 1), "%s",
                               _("已付费"));
        } else if (!g_dlgInfo.has) {
            ImGui::TextUnformatted(
                _("尚未开始试用（下载本插件时自动开始 30 天试用）"));
        } else if (trialExpired(g_dlgInfo)) {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1), "%s",
                               _("试用已过期，请付费后继续使用"));
        } else {
            ImGui::Text(_("试用剩余 %d 天"), trialLeftDays(g_dlgInfo));
        }
        if (!g_dlgDecl.payDesc.empty()) {
            ImGui::Spacing();
            ImGui::TextWrapped("%s", g_dlgDecl.payDesc.c_str());
        }
        if (!g_dlgDecl.payUrl.empty()) {
            ImGui::Spacing();
            if (ImGui::Button(_("打开付费页面"))) {
                ShellExecuteW(nullptr, L"open",
                              fcc::utf8ToWide(g_dlgDecl.payUrl).c_str(),
                              nullptr, nullptr, SW_SHOWNORMAL);
            }
        }
        ImGui::Spacing();
        ImGui::TextDisabled(
            "%s",
            _("支付与激活由插件作者自行提供；完成付款后按作者说明激活，"
              "本机将记录付费状态。"));
    } else if (g_dlgInfo.has) {
        // 无声明(清单丢失/插件已卸载)但有本机记录: 仍展示记录状态
        if (g_dlgInfo.paid) {
            ImGui::TextColored(ImVec4(0.3f, 1.0f, 0.3f, 1), "%s", _("已付费"));
        } else if (trialExpired(g_dlgInfo)) {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1), "%s",
                               _("试用已过期，请付费后继续使用"));
        } else {
            ImGui::Text(_("试用剩余 %d 天"), trialLeftDays(g_dlgInfo));
        }
        ImGui::TextDisabled("%s", _("未找到付费声明（插件可能已卸载）"));
    } else {
        ImGui::TextDisabled("%s", _("该插件未声明付费信息"));
    }
    ImGui::Separator();
    if (ImGui::Button(_("关闭"))) {
        open = false;
        std::lock_guard<std::mutex> lk(g_dlgMx);
        g_dlgOpen = false;
    }
    ImGui::End();
}

}  // namespace extpay

#endif  // _WIN32
