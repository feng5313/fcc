// ============================================================================
// plugin_market.cpp — 插件/扩展市场实现(仅 Windows, 依赖 net_http/zip_reader)
// ============================================================================
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "plugin_market.h"
#include "worker_pool.h"   // #3115 命名线程生命周期（市场 worker 入注册表，退出屏障有界回收）
#include "log.h"           // LOGW(更新检查兜底诊断)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <share.h>
#include <cstdio>
#include <thread>

#include <nlohmann/json.hpp>

#include "zip_reader.h"
#include "net/net_http.h"
#include "str_convert.h"
#include "crash_report.h"  // ghAuthToken(GitHub PAT, 已配置时提升匿名限流)
#include "hot_reload.h"    // unloadExtensionPackage(删除后运行期清场; #2059)
#include "ext_pay.h"       // 付费声明解析/登记(仓库根 fcc_market.json)
#include "self_installer.h"  // extWarmSchedule(安装完成后台预生成 atlas/shader cache; #2758)
#include "autostart.h"       // (#16629) 移除时清除引用该扩展/插件的登录自启动项

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace market {

namespace {

// ---- GitHub 端点 ----
constexpr const char* kApiBase = "https://api.github.com";
// gh-proxy 镜像(zip 直下与 API 代理共用; 出口 IP 限额独立)
constexpr const char* kMirrorBase = "https://gh-proxy.com/";
constexpr uint32_t kApiTimeoutMs = 30000;    // API/搜索
// zip 下载超时(接收=操作间隔语义, 流式大文件不受影响): 20s 兼作连接停滞
// 上限 — 封顶取消延迟(net 层取消钩子只在数据块间生效)
constexpr uint32_t kZipTimeoutMs = 20000;
constexpr size_t kZipMaxBytes = 200u * 1024 * 1024;  // 200MB 上限

// 搜索前缀(客户端精确过滤; GitHub in:name 检索为子串召回)
const char* const kPrefixes[] = {"fcc-plugin-", "fcc-extension-"};

std::mutex g_searchMx;
SearchSt g_searchSt = SearchSt::Idle;
std::vector<Repo> g_searchRepos;
std::string g_searchErr;
std::atomic<bool> g_searchRunning{false};

std::mutex g_dlMx;
DlSt g_dlSt = DlSt::Idle;
DlPhase g_dlPhase = DlPhase::Downloading;
std::string g_dlRepo, g_dlMsg;
bool g_dlPendingRestart = false;
uint64_t g_dlTaskSeq = 0;   // 任务代次(每次启动+1)
uint64_t g_dlTask = 0;      // 当前任务代次(快照带出, UI Done一次性处理去重)
uint64_t g_dlGot = 0, g_dlTotal = 0;  // Downloading 进度(net层onProgress上报)
std::atomic<bool> g_dlRunning{false};
std::atomic<bool> g_dlCancel{false};  // 取消请求(net层分块间+落盘逐文件检查)

std::mutex g_rmMx;
RmSt g_rmSt = RmSt::Idle;
RmKind g_rmKind = RmKind::Extension;
std::string g_rmName, g_rmMsg;
std::atomic<bool> g_rmRunning{false};

// 更新检测(#9321): 已安装扩展 marker 与 GitHub pushed_at 比对
std::mutex g_updMx;
std::map<std::string, UpdateInfo> g_updPkgs;  // pkg → {pkg, repo, branch}
std::atomic<bool> g_updRunning{false};
// 上次触发时刻(UI线程读写; 10分钟限频)。负初始: steady_clock epoch 不定
// (可能=开机), 0 初值会在开机后10分钟内抑制首次检测, 故取 -∞ 保证首检必发。
double g_updLastSec = -1e18;

// UA/Accept 头(GitHub API 要求 UA; net 层已设 fcc/<ver> UA)。
// 已配置 GitHub PAT(关于页管理, DPAPI 存储)时附加 Authorization —
// 匿名限流(core 60/h, search 10/min)极易触发, token 为 5000/h。
net::HttpHeaders apiHeaders(bool raw) {
    net::HttpHeaders h{
        {"Accept", raw ? "application/vnd.github.raw+json"
                       : "application/vnd.github+json"}};
    std::string pat = crashrep::ghAuthToken();
    if (!pat.empty()) h.push_back({"Authorization", "Bearer " + pat});
    return h;
}

bool startsWithCI(const std::string& s, const char* prefix) {
    size_t n = strlen(prefix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; i++)
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)prefix[i]))
            return false;
    return true;
}

// GitHub API GET: api.github.com 直连优先, 传输失败/403/429(匿名限额 core 60/h
// 极易触发)回退 gh-proxy 镜像代理(出口 IP 限额独立); 系统配有浏览器代理时
// 再按 [走代理, 绕代理] 两种情况补试(#10650 — 代理对 GitHub 不通/绕代理更快
// 均可能)。镜像也失败时返回最后一次结果(错误信息真实)。
// path 形如 "/repos/owner/repo"。cancel 非空时透传 net 层(分块间中止,
// err=ERROR_CANCELLED)。
net::HttpResult apiGet(const std::string& path, bool raw = false,
                       const std::atomic<bool>* cancel = nullptr) {
    net::HttpHeaders h = apiHeaders(raw);
    net::HttpResult r, last;
    // 候选序: [api直连, gh-proxy镜像]×[默认代理, 绕代理(仅系统配有代理时)]
    const char* bases[] = {kApiBase, kMirrorBase};
    const bool hasProxy = net::systemProxyConfigured();
    for (int round = 0; round < 2; round++) {
        bool noProxy = hasProxy && round == 1;
        if (round == 1 && !hasProxy) break;
        for (auto* base : bases) {
            std::string url =
                (base == kApiBase)
                    ? (std::string(kApiBase) + path)
                    : (std::string(kMirrorBase) + kApiBase + path);
            r = net::get(url, h, kApiTimeoutMs, cancel, noProxy);
            if (r.ok() && r.status != 403 && r.status != 429) return r;
            if (r.ok()) last = r;   // 403/429 也留档(真实限额信息)
            if (cancel && cancel->load(std::memory_order_relaxed)) return r;
        }
    }
    return last.status != 0 ? last : r;
}

bool startsWithAnyPrefix(const std::string& name) {
    for (auto* p : kPrefixes)
        if (startsWithCI(name, p)) return true;
    return false;
}

// ---- raw.githubusercontent 拉文件(付费清单; CDN 不占 API 限额) ----
// 候选: [raw直连, gh-proxy镜像] × [默认代理, 绕代理(仅配置了代理时)];
// 全失败返回空串。
std::string fetchRawFile(const std::string& fullName, const std::string& branch,
                         const std::string& path) {
    if (fullName.empty() || branch.empty() || path.empty()) return "";
    std::string urlDirect = "https://raw.githubusercontent.com/" + fullName +
                            "/" + branch + "/" + path;
    std::string urlMirror = "https://gh-proxy.com/" + urlDirect;
    const char* urls[] = {urlDirect.c_str(), urlMirror.c_str()};
    const bool hasProxy = net::systemProxyConfigured();
    for (int round = 0; round < 2; round++) {
        bool noProxy = hasProxy && round == 1;
        if (round == 1 && !hasProxy) break;
        for (auto* u : urls) {
            net::HttpResult r = net::get(u, {}, 10000, nullptr, noProxy);
            if (r.ok() && !r.body.empty()) return r.body;
        }
    }
    return "";
}

// 付费声明拉取并并入搜索结果(失败=按免费显示; paid 时登记声明表,
// 付费对话框/列表入口共用内存兜底)
void fetchDeclOne(Repo& r) {
    r.declFetched = true;
    std::string body = fetchRawFile(r.fullName, r.branch, "fcc_market.json");
    if (body.empty()) return;
    extpay::Decl d;
    if (!extpay::parseDecl(body, d)) return;
    r.paid = d.paid;
    r.price = d.price;
    r.trialDays = d.trialDays;
    r.payUrl = d.payUrl;
    r.payId = d.id;
    if (d.paid) {
        std::string id = d.id.empty() ? r.name : d.id;
        extpay::setDecl(id, d);
    }
}

// ---- URL/字符串 → "owner/repo" ----
// 支持: https://github.com/<o>/<r>(/...) | github.com/<o>/<r> | <o>/<r>
std::string parseRepoRef(const std::string& in) {
    std::string s = in;
    // 去空白
    auto isSp = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    size_t a = 0, b = s.size();
    while (a < b && isSp(s[a])) a++;
    while (b > a && isSp(s[b - 1])) b--;
    s = s.substr(a, b - a);
    if (s.empty()) return "";
    const char* markers[] = {"https://github.com/", "http://github.com/",
                             "https://www.github.com/", "github.com/"};
    for (auto* m : markers) {
        if (startsWithCI(s, m)) {
            s = s.substr(strlen(m));
            break;
        }
    }
    // 去协议残留与 www
    size_t sp = s.find('/');
    if (sp != std::string::npos && s.find("://") != std::string::npos) {
        // 形如 //github.com/... 或其他宿主 — 仅接受 github
        if (!startsWithCI(s.substr(s.find("://") + 3), "github.com")) return "";
        s = s.substr(s.find("://") + 3 + strlen("github.com") + 1);
    }
    // owner/repo[/...]
    size_t s1 = s.find('/');
    if (s1 == std::string::npos || s1 == 0) return "";
    std::string rest = s.substr(s1 + 1);
    size_t s2 = rest.find('/');
    std::string repo = s2 == std::string::npos ? rest : rest.substr(0, s2);
    // 去 .git 尾巴
    if (repo.size() >= 4 &&
        _stricmp(repo.c_str() + repo.size() - 4, ".git") == 0)
        repo = repo.substr(0, repo.size() - 4);
    std::string owner = s.substr(0, s1);
    if (owner.empty() || repo.empty()) return "";
    // 合法字符白名单(owner/repo: 字母数字-_.)
    auto okChar = [](char c) {
        return isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.';
    };
    for (char c : owner)
        if (!okChar(c)) return "";
    for (char c : repo)
        if (!okChar(c)) return "";
    return owner + "/" + repo;
}

// ---- 目录定位 ----
fs::path exeDir() {
    wchar_t buf[MAX_PATH * 4] = {};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH * 4);
    if (n == 0 || n >= MAX_PATH * 4) return fs::path(".");
    return fs::path(buf).parent_path();
}

// (#2624风主令) 市场安装的插件/扩展属用户下载内容, 不随卸载删除 —
// 不再登记 uninstall_manifest.txt(旧版登记的遗留行由卸载器
// IsUserContentRel 过滤兜底; 用户卸载插件/扩展时 removeManifestLines
// 仍会清掉历史行)。

// 二进制落盘(UTF-8路径)。overwriteLockedAsNew=true 时目标被占用改写 <名>.new
// 返回: 0=成功 1=成功(.new占位, 重启生效) -1=失败
int writeFileResilient(const fs::path& dst, const std::vector<uint8_t>& data,
                       bool dllNewFallback) {
    std::error_code ec;
    fs::create_directories(dst.parent_path(), ec);
    // 直接写目标(截断); dll 被本进程加载时 CreateFile 失败 → .new 占位
    {
        FILE* f = _wfsopen(dst.wstring().c_str(), L"wb", _SH_DENYNO);
        if (f) {
            bool ok = data.empty() ||
                      fwrite(data.data(), 1, data.size(), f) == data.size();
            fclose(f);
            return ok ? 0 : -1;
        }
    }
    if (!dllNewFallback) return -1;
    fs::path alt = dst;
    alt += L".new";
    FILE* f = _wfsopen(alt.wstring().c_str(), L"wb", _SH_DENYNO);
    if (!f) return -1;
    bool ok = data.empty() || fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    return ok ? 1 : -1;
}

// ---- GitHub API ----
// JSON字段安全取值(GitHub API 对缺失字段返回 null → json.value() 抛
// type_error.302; 分离线程未捕获异常=std::terminate。一律类型校验取值)
static std::string jStr(const json& j, const char* k, const char* dflt = "") {
    auto it = j.find(k);
    if (it == j.end() || !it->is_string()) return dflt;
    return it->get<std::string>();
}
static int jInt(const json& j, const char* k) {
    auto it = j.find(k);
    if (it == j.end() || !it->is_number_integer()) return 0;
    return it->get<int>();
}

// 无关项目黑名单: 仓库名碰巧匹配 fcc-plugin-/fcc-extension- 前缀但与 fcc
// 无关(风主指示过滤); 按 owner/repo 精确匹配, 后续同类可追加
constexpr const char* kBlockedRepos[] = {
    "openfcci/fcc-plugin-template",
};

bool isBlockedRepo(const std::string& fullName) {
    for (auto* b : kBlockedRepos)
        if (_stricmp(fullName.c_str(), b) == 0) return true;
    return false;
}

// GET /search/repositories 单前缀查询(返回false=传输失败; *statusOut=HTTP码)
bool searchOne(const std::string& prefix, std::vector<Repo>& out,
               int* statusOut) {
    *statusOut = 0;
    std::string path = "/search/repositories?q=" + prefix +
                       "%20in%3Aname&sort=stars&order=desc&per_page=50";
    net::HttpResult r = apiGet(path);
    *statusOut = r.status;
    if (!r.ok()) return false;
    json j = json::parse(r.body, nullptr, false);
    if (j.is_discarded() || !j.contains("items") || !j["items"].is_array())
        return false;
    for (auto& it : j["items"]) {
        Repo rp;
        rp.fullName = jStr(it, "full_name");
        rp.name = jStr(it, "name");
        rp.description = jStr(it, "description");
        rp.stars = jInt(it, "stargazers_count");
        rp.branch = jStr(it, "default_branch", "main");
        if (rp.branch.empty()) rp.branch = "main";
        rp.htmlUrl = jStr(it, "html_url");
        rp.updatedAt = jStr(it, "updated_at");
        if (rp.fullName.empty() || rp.name.empty()) continue;
        if (!startsWithAnyPrefix(rp.name)) continue;  // 前缀精确过滤
        if (isBlockedRepo(rp.fullName)) continue;  // 无关项目(名称碰巧匹配)
        out.push_back(std::move(rp));
    }
    return true;
}

// 仓库元信息(默认分支); 失败返回空
std::string fetchDefaultBranch(const std::string& fullName,
                               const std::atomic<bool>* cancel = nullptr) {
    net::HttpResult r = apiGet("/repos/" + fullName, false, cancel);
    if (!r.ok()) return "";
    json j = json::parse(r.body, nullptr, false);
    if (j.is_discarded()) return "";
    return jStr(j, "default_branch");
}

void setDl(DlSt st, DlPhase phase, const std::string& msg, bool pending) {
    std::lock_guard<std::mutex> lk(g_dlMx);
    g_dlSt = st;
    g_dlPhase = phase;
    g_dlMsg = msg;
    g_dlPendingRestart = pending;
    g_dlGot = 0;   // 阶段切换进度归零(Downloading 期间由 setDlProgress 刷新)
    g_dlTotal = 0;
}

// Downloading 进度上报(net 层 onProgress → worker 线程; UI 每帧经 dlSnap 读)
void setDlProgress(uint64_t got, uint64_t total) {
    std::lock_guard<std::mutex> lk(g_dlMx);
    g_dlGot = got;
    g_dlTotal = total;
}

// ---- 删除已安装插件/扩展 ----
// 名称白名单校验(防路径穿越): 非空、不以'.'开头、无分隔符、无".."
bool safePkgName(const std::string& n) {
    if (n.empty() || n[0] == '.') return false;
    if (n.find('/') != std::string::npos ||
        n.find('\\') != std::string::npos ||
        n.find("..") != std::string::npos)
        return false;
    return true;
}

// 卸载清单清理: 剔除 prefixMode? 前缀匹配行 : 精确行, 原地回写
// (清单仅已安装布局存在; 行不存在则无操作)
void removeManifestLines(const std::string& key, bool prefixMode) {
    std::error_code ec;
    fs::path mf = exeDir() / "uninstall_manifest.txt";
    if (!fs::exists(mf, ec)) return;
    std::ifstream fin(mf);
    if (!fin) return;
    std::vector<std::string> keep;
    std::string line;
    while (std::getline(fin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        bool drop = prefixMode ? line.rfind(key, 0) == 0 : line == key;
        if (!drop && !line.empty()) keep.push_back(std::move(line));
    }
    fin.close();
    std::ofstream f(mf, std::ios::binary | std::ios::trunc);
    for (auto& l : keep) f << l << "\n";
}

void setRm(RmSt st, RmKind kind, const std::string& name,
           const std::string& msg) {
    std::lock_guard<std::mutex> lk(g_rmMx);
    g_rmSt = st;
    g_rmKind = kind;
    g_rmName = name;
    g_rmMsg = msg;
}

// ---- 插件安装标记(plugins/.fcc_market.json) ----
// 市场安装的插件 dll 记 {"<dll文件名>":{repo,branch,t}} — 更新检测据此
// 与 GitHub pushed_at 比对(与扩展 extensions/<pkg>/.fcc_install.json 同
// 机制; #2981)。dot 文件: plugin_host 扫描只认 fcc_*.dll, 不受影响。
struct PluginMark {
    std::string repo, branch;
    long long t = 0;
};
std::map<std::string, PluginMark> loadPluginMarks() {
    std::map<std::string, PluginMark> out;
    std::error_code ec;
    fs::path mf = exeDir() / "plugins" / L".fcc_market.json";
    if (!fs::exists(mf, ec)) return out;
    std::ifstream fin(mf);
    std::string body((std::istreambuf_iterator<char>(fin)),
                     std::istreambuf_iterator<char>());
    fin.close();
    json j = json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return out;
    for (auto it = j.begin(); it != j.end(); ++it) {
        PluginMark m;
        m.repo = jStr(*it, "repo");
        m.branch = jStr(*it, "branch");
        auto tt = it->find("t");
        if (tt == it->end() || !tt->is_number_integer()) continue;
        m.t = tt->get<long long>();
        if (!m.repo.empty() && m.t > 0) out[it.key()] = std::move(m);
    }
    return out;
}
void savePluginMarks(const std::map<std::string, PluginMark>& marks) {
    json j = json::object();
    for (auto& kv : marks)
        j[kv.first] = {{"repo", kv.second.repo},
                       {"branch", kv.second.branch},
                       {"t", kv.second.t}};
    fs::path mf = exeDir() / "plugins" / L".fcc_market.json";
    std::ofstream f(mf, std::ios::binary | std::ios::trunc);
    if (f) f << j.dump();
}
// 安装/重装时写入(重装刷新 t → 下次检测从新时刻起算)
void upsertPluginMark(const std::string& dll, const std::string& repo,
                      const std::string& branch) {
    if (dll.empty() || repo.empty()) return;
    std::lock_guard<std::mutex> lk(g_dlMx);  // 与安装 worker 互斥(逐文件落盘)
    auto marks = loadPluginMarks();
    marks[dll] = {repo, branch, (long long)time(nullptr)};
    savePluginMarks(marks);
}
// 删除插件时清理对应条目(标记残留=dll不存在, 检测侧也会跳过)
void erasePluginMark(const std::string& dll) {
    std::lock_guard<std::mutex> lk(g_dlMx);
    auto marks = loadPluginMarks();
    if (marks.erase(dll) > 0) savePluginMarks(marks);
}

// 内置组件黑名单(删除按钮仅对非内置展示; RPC 路径同样强制)
bool builtinGuard(const std::string& dllName) {
    static const char* const kGuard[] = {
        "fcc_mpv_plugin.dll", "fcc_webm_plugin.dll", "fcc_lua_plugin.dll",
        "fcc_js_plugin.dll", "fcc_videoenc_plugin.dll", "libmpv-2.dll"};
    for (auto* g : kGuard)
        if (_stricmp(dllName.c_str(), g) == 0) return true;
    return false;
}

void removeWorker(RmKind kind, std::string name) {
    setRm(RmSt::Working, kind, name, "");
    try {
        if (kind == RmKind::Extension) {
            if (!safePkgName(name)) {
                setRm(RmSt::Failed, kind, name, "非法的扩展名");
            } else {
                fs::path dir = exeDir() / "extensions" /
                               fcc::utf8ToPath(name);
                std::error_code ec;
                if (!fs::exists(dir, ec)) {
                    setRm(RmSt::Failed, kind, name, "扩展不存在: " + name);
                } else {
                    DWORD attr = GetFileAttributesW(dir.wstring().c_str());
                    if (attr != INVALID_FILE_ATTRIBUTES &&
                        (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
                        // 本地目录挂载链接 — 仅移除链接本体
                        fs::remove(dir, ec);
                        if (ec)
                            setRm(RmSt::Failed, kind, name,
                                  "删除失败: " + ec.message());
                        else
                            setRm(RmSt::Done, kind, name,
                                  "已取消挂载扩展 " + name +
                                      "（本地目录未删除）");
                    } else {
                        fs::remove_all(dir, ec);
                        if (ec) {
                            // 文件被占用(如 res.fpk 被运行中实例映射) —
                            // 改名 .deleted 兜底(目录内句柄未阻断时可行);
                            // 改名也被阻断则写删除标记, 启动期整目录清场
                            fs::path dead = dir;
                            dead += L".deleted";
                            std::error_code ec2;
                            fs::rename(dir, dead, ec2);
                            if (!ec2) {
                                removeManifestLines("extensions/" + name + "/",
                                                    true);
                                hotreload::unloadExtensionPackage(
                                    name, (exeDir() / "extensions" /
                                           fcc::utf8ToPath(name)).u8string() +
                                              "\\");
                                // (#16629) 自启动项引用该扩展 → 清除
                                autostartClearIfReferences(dir.wstring());
                                setRm(RmSt::Done, kind, name,
                                      "已删除扩展 " + name +
                                          "（部分文件被占用，重启程序后完全移除）");
                            } else {
                                // 点开头: hot_reload 扫描跳过 dot 文件,
                                // 避免标记创建本身触发该包重跑而复活
                                std::ofstream mk(dir / ".__fcc_deleted__",
                                                 std::ios::binary |
                                                     std::ios::trunc);
                                mk.close();
                                removeManifestLines("extensions/" + name + "/",
                                                    true);
                                hotreload::unloadExtensionPackage(
                                    name, (exeDir() / "extensions" /
                                           fcc::utf8ToPath(name)).u8string() +
                                              "\\");
                                // (#16629) 自启动项引用该扩展 → 清除
                                autostartClearIfReferences(dir.wstring());
                                setRm(RmSt::Done, kind, name,
                                      "已删除扩展 " + name +
                                          "（部分文件被占用，重启程序后完全移除）");
                            }
                        } else {
                            removeManifestLines("extensions/" + name + "/",
                                                true);
                            // 运行期清场: 卸掉该包回调 + lua.extensions 摘除
                            hotreload::unloadExtensionPackage(
                                name, (exeDir() / "extensions" /
                                       fcc::utf8ToPath(name)).u8string() +
                                          "\\");
                            // (#16629) 自启动项引用该扩展 → 清除
                            autostartClearIfReferences(dir.wstring());
                            setRm(RmSt::Done, kind, name,
                                  "已删除扩展 " + name + "（已卸载）");
                        }
                    }
                }
            }
        } else {  // Plugin
            bool okDll = name.size() > 4 &&
                         _stricmp(name.c_str() + name.size() - 4, ".dll") == 0;
            if (!safePkgName(name) || !okDll) {
                setRm(RmSt::Failed, kind, name, "非法的插件文件名");
            } else if (builtinGuard(name)) {
                setRm(RmSt::Failed, kind, name,
                      "内置组件不可删除: " + name);
            } else {
                fs::path p = exeDir() / "plugins" / fcc::utf8ToPath(name);
                std::error_code ec;
                if (!fs::exists(p, ec)) {
                    setRm(RmSt::Failed, kind, name, "插件不存在: " + name);
                } else {
                    fs::path dead = p;
                    dead += L".deleted";  // 被加载的 dll 不能删但可改名
                    fs::rename(p, dead, ec);
                    if (ec) {
                        setRm(RmSt::Failed, kind, name,
                              "删除失败: " + ec.message());
                    } else {
                        removeManifestLines("plugins/" + name, false);
                        erasePluginMark(name);  // #2981: 清安装标记(残留
                                                // 也无害: 检测侧跳过缺失dll)
                        // (#16629) 自启动项引用该插件(dll全路径/文件名) → 清除
                        autostartClearIfReferences(p.wstring());
                        autostartClearIfReferences(fs::path(name).filename().wstring());
                        setRm(RmSt::Done, kind, name,
                              "已删除插件 " + name + "（重启程序后完全移除）");
                    }
                }
            }
        }
    } catch (const std::exception& e) {
        setRm(RmSt::Failed, kind, name, std::string("删除异常: ") + e.what());
    } catch (...) {
        setRm(RmSt::Failed, kind, name, "删除异常");
    }
    g_rmRunning.store(false, std::memory_order_release);
}

// ---- 更新检测(#9321: 设置窗口打开时 UI 异步触发) ----
// "2026-09-28T05:00:00Z" → unix秒(UTC)
static time_t parseGithubTime(const std::string& iso) {
    std::tm tmv = {};
    if (sscanf_s(iso.c_str(), "%d-%d-%dT%d:%d:%d", &tmv.tm_year, &tmv.tm_mon,
               &tmv.tm_mday, &tmv.tm_hour, &tmv.tm_min, &tmv.tm_sec) < 6)
        return 0;
    tmv.tm_year -= 1900;
    tmv.tm_mon -= 1;
    return _mkgmtime(&tmv);
}

static double updNowSec() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void updateWorker() {
    try {
        fs::path extDir = exeDir() / "extensions";
        std::error_code ec;
        if (fs::is_directory(extDir, ec)) {
        for (auto& pkg : fs::directory_iterator(extDir, ec)) {
            if (ec) break;
            if (!pkg.is_directory(ec)) continue;
            std::string name = fcc::pathToUtf8(pkg.path().filename());
            if (name.size() > 8 &&
                _stricmp(name.c_str() + name.size() - 8, ".deleted") == 0)
                continue;
            fs::path mf = pkg.path() / ".fcc_install.json";
            std::error_code ec2;
            if (!fs::exists(mf, ec2)) continue;  // 非市场安装(本地/手放)
            std::ifstream fin(mf);
            std::string j((std::istreambuf_iterator<char>(fin)),
                          std::istreambuf_iterator<char>());
            fin.close();
            size_t p = j.find("\"repo\":\"");
            if (p == std::string::npos) continue;
            size_t q = j.find('"', p + 8);
            if (q == std::string::npos) continue;
            std::string repo = j.substr(p + 8, q - p - 8);
            std::string branch;   // 旧标记无 branch → 空(更新时回退API查询)
            size_t bp = j.find("\"branch\":\"");
            if (bp != std::string::npos) {
                size_t bq = j.find('"', bp + 10);
                if (bq != std::string::npos)
                    branch = j.substr(bp + 10, bq - bp - 10);
            }
            size_t tp = j.find("\"t\":");
            if (repo.empty() || tp == std::string::npos) continue;
            long long t = atoll(j.c_str() + tp + 4);
            if (t <= 0) continue;
            // GET /repos/<owner>/<repo> → pushed_at(核心API, 失败/限流静默跳过;
            // 403 限额时经 apiGet 自动回退 gh-proxy 镜像)
            net::HttpResult r = apiGet("/repos/" + repo);
            if (!r.ok()) continue;
            json jj = json::parse(r.body, nullptr, false);
            if (jj.is_discarded()) continue;
            time_t pushed = parseGithubTime(jStr(jj, "pushed_at"));
            if (pushed > t + 60) {
                std::lock_guard<std::mutex> lk(g_updMx);
                g_updPkgs[name] = {name, repo, branch};
            }
        }
        }
        // ---- 插件安装标记(#2981): plugins/.fcc_market.json 同机制比对 ----
        // 多 dll 同 repo 时 API 查询去重(缓存); dll 已删除的残留标记跳过。
        // 读标记持 g_dlMx(与安装/删除写互斥, 皆非持锁调用无死锁)。
        std::map<std::string, PluginMark> pmarks;
        {
            std::lock_guard<std::mutex> lk(g_dlMx);
            pmarks = loadPluginMarks();
        }
        std::map<std::string, time_t> pushedCache;
        for (auto& kv : pmarks) {
            const std::string& dll = kv.first;
            const PluginMark& m = kv.second;
            if (!fs::exists(exeDir() / "plugins" / fcc::utf8ToPath(dll), ec))
                continue;  // dll 已删(标记残留), 跳过
            time_t pushed;
            auto cit = pushedCache.find(m.repo);
            if (cit != pushedCache.end()) {
                pushed = cit->second;
            } else {
                net::HttpResult r = apiGet("/repos/" + m.repo);
                pushed = 0;
                if (r.ok()) {
                    json jj = json::parse(r.body, nullptr, false);
                    if (!jj.is_discarded())
                        pushed = parseGithubTime(jStr(jj, "pushed_at"));
                }
                pushedCache[m.repo] = pushed;
            }
            if (pushed > m.t + 60) {
                std::lock_guard<std::mutex> lk(g_updMx);
                g_updPkgs[dll] = {dll, m.repo, m.branch};
            }
        }
    } catch (const std::exception& e) {
        LOGW("[市场] 更新检查异常: %s\n", e.what());
    } catch (...) {
        LOGW("[市场] 更新检查未知异常\n");
    }
    g_updRunning.store(false, std::memory_order_release);
}

// ---- zip 安装核心 ----
// zipBuf: 仓库 zip 字节; repoName: 仓库名(扩展目录名)
// repoFull: "owner/repo"(写入安装标记供更新检测; 可空=无标记)
// branch: 默认分支(写入标记, 更新时跳过元信息查询; 可空)
// cancel: 非空时逐文件检查, 取消即清理半装产物并返回 "已取消"
// 返回空串=成功(msgOut填成功提示), 否则错误消息
std::string installFromZip(const std::vector<uint8_t>& zipBuf,
                           const std::string& repoName,
                           const std::string& repoFull,
                           const std::string& branch,
                           std::string& msgOut, bool& pendingOut,
                           const std::atomic<bool>* cancel = nullptr) {
    if (zipBuf.size() < 22 || zipBuf[0] != 'P' || zipBuf[1] != 'K')
        return "下载内容不是有效的 zip 文件";
    auto entries = zipReadEntries(zipBuf.data(), zipBuf.size());
    if (entries.empty()) return "zip 内无文件";

    // 剥 GitHub zip 根目录 <repo>-<ref>/
    size_t rootLen = 0;
    {
        const std::string& n0 = entries[0].name;
        size_t p = n0.find('/');
        if (p != std::string::npos) rootLen = p + 1;
        for (auto& e : entries)  // 根目录必须一致(防混合包)
            if (e.name.size() < rootLen ||
                memcmp(e.name.data(), n0.data(), rootLen) != 0) {
                rootLen = 0;
                break;
            }
    }

    // 收集相对路径条目(过滤目录项/隐藏文件/.git)
    struct Item {
        std::string rel;       // '/'分隔
        const ZipFileEntry* e;
    };
    std::vector<Item> items;
    bool anyLua = false, anyRootDll = false;
    std::set<std::string> seen;  // 防zip重复条目
    for (auto& e : entries) {
        if (!e.name.empty() && e.name.back() == '/') continue;
        std::string rel = rootLen ? e.name.substr(rootLen) : e.name;
        if (rel.empty()) continue;
        // 跳过隐藏文件/目录(.git/.github/.gitignore 等)
        bool hidden = rel[0] == '.';
        if (!hidden && rel.find("/.") != std::string::npos) {
            size_t q = rel.find("/.");
            while (q != std::string::npos) {
                if (rel[q + 2] && rel[q + 2] != '/') { hidden = true; break; }
                q = rel.find("/.", q + 1);
            }
        }
        if (hidden) continue;
        if (!seen.insert(rel).second) continue;
        items.push_back({rel, &e});
        if (rel.size() > 4 && _stricmp(rel.c_str() + rel.size() - 4, ".lua") == 0)
            anyLua = true;
        if (rel.find('/') == std::string::npos && rel.size() > 4 &&
            _stricmp(rel.c_str() + rel.size() - 4, ".dll") == 0)
            anyRootDll = true;
    }
    if (items.empty()) return "zip 内无有效文件";

    // 分类: 前缀优先, 无前缀按内容嗅探
    //  - 插件: 提取全部 *.dll(任意深度, 文件名展平到 plugins/)
    //  - 扩展: 整包 → extensions/<repoName>/
    bool asPlugin;
    if (startsWithCI(repoName, "fcc-plugin-")) asPlugin = true;
    else if (startsWithCI(repoName, "fcc-extension-")) asPlugin = false;
    else asPlugin = anyRootDll && !anyLua;

    fs::path base = exeDir();
    pendingOut = false;

    if (asPlugin) {
        fs::path dstDir = base / "plugins";
        int nDll = 0, nNew = 0;
        std::vector<fs::path> written;  // 已落盘文件(取消时回滚清理)
        // 付费清单(仓库根 fcc_market.json) → 每个插件dll一份
        // plugins/<dll去扩展名>.market.json(列表/付费对话框读取源)
        std::string declJson;
        for (auto& it : items) {
            if (it.rel != "fcc_market.json") continue;
            std::vector<uint8_t> d =
                zipExtractFile(zipBuf.data(), zipBuf.size(), *it.e);
            declJson.assign(d.begin(), d.end());
            break;
        }
        extpay::Decl declParsed;
        bool declOk = !declJson.empty() && extpay::parseDecl(declJson, declParsed);
        for (auto& it : items) {
            if (cancel && cancel->load(std::memory_order_relaxed)) {
                for (auto& w : written) fs::remove(w, std::error_code{});
                return "已取消";
            }
            if (it.rel.size() < 5 ||
                _stricmp(it.rel.c_str() + it.rel.size() - 4, ".dll") != 0)
                continue;
            std::vector<uint8_t> data =
                zipExtractFile(zipBuf.data(), zipBuf.size(), *it.e);
            if (data.empty()) return "解压失败: " + it.rel;
            // 展平文件名(依赖dll与插件dll同居 plugins/)
            std::string fn = it.rel.substr(it.rel.find_last_of('/') + 1);
            fs::path dst = dstDir / fcc::utf8ToPath(fn);
            int rc = writeFileResilient(dst, data,
                                        /*dllNewFallback*/ true);
            if (rc < 0) return "写入失败: plugins/" + fn;
            written.push_back(rc == 1 ? fs::path(dst.wstring() + L".new") : dst);
            nDll++;
            if (rc == 1) {
                nNew++;
                pendingOut = true;
            }
            // 付费清单跟随落盘(收费项登记声明表, 记账id=dll主名)
            if (declOk) {
                std::string stem = fn;
                if (stem.size() > 4 &&
                    _stricmp(stem.c_str() + stem.size() - 4, ".dll") == 0)
                    stem.resize(stem.size() - 4);
                std::vector<uint8_t> dj(declJson.begin(), declJson.end());
                writeFileResilient(dstDir / fcc::utf8ToPath(stem +
                                                           ".market.json"),
                                   dj, false);
                extpay::Decl d2 = declParsed;
                d2.id = stem;
                extpay::setDecl(stem, d2);
            }
        }
        if (nDll == 0) return "仓库中未找到 DLL(插件需含 *.dll)";
        // 安装标记(#2981): 每个落盘 dll 记 repo/branch/安装时刻 — 更新
        // 检测据 pushed_at 比对(与扩展 .fcc_install.json 同机制)。
        // .new 占位文件名剥尾(最终生效名), dll 删除时按同名清理
        if (!repoFull.empty())
            for (auto& w : written) {
                std::string fn = fcc::pathToUtf8(w.filename());
                if (fn.size() > 4 && _stricmp(fn.c_str() + fn.size() - 4, ".new") == 0)
                    fn.resize(fn.size() - 4);
                upsertPluginMark(fn, repoFull, branch);
            }
        msgOut = pendingOut
                     ? "已下载 " + std::to_string(nDll) +
                           " 个文件到 plugins/（dll被占用，重启程序后生效）"
                     : "已下载 " + std::to_string(nDll) +
                           " 个文件到 plugins/（重启程序后生效）";
    } else {
        fs::path dstDir = base / "extensions" / fcc::utf8ToPath(repoName);
        int n = 0;
        for (auto& it : items) {
            if (cancel && cancel->load(std::memory_order_relaxed)) {
                // 半装目录整体清掉(防 watcher 装载残缺包)
                fs::remove_all(dstDir, std::error_code{});
                return "已取消";
            }
            std::vector<uint8_t> data =
                zipExtractFile(zipBuf.data(), zipBuf.size(), *it.e);
            if (data.empty()) return "解压失败: " + it.rel;
            fs::path dst = dstDir / fcc::utf8ToPath(it.rel);
            if (writeFileResilient(dst, data, /*dllNewFallback*/ false) < 0)
                return "写入失败: extensions/" + repoName + "/" + it.rel;
            n++;
        }
        if (!anyLua) {
            // 无 lua 的包不算扩展(防误装纯文档仓库)
            fs::remove_all(dstDir, std::error_code{});
            return "仓库中未找到 Lua 脚本(扩展需含 *.lua)";
        }
        // 安装标记(dot文件: lua扫描/watcher均跳过): 仓库全名+默认分支+安装
        // 时刻, 更新检测据此比对 GitHub pushed_at, branch 供更新时跳过
        // 元信息查询(旧标记无 branch 字段, 兼容读取)
        if (!repoFull.empty()) {
            std::string marker = "{\"repo\":\"" + repoFull + "\"" +
                                 (branch.empty() ? "" : ",\"branch\":\"" + branch + "\"") +
                                 ",\"t\":" + std::to_string(time(nullptr)) +
                                 "}";
            std::ofstream mk(dstDir / ".fcc_install.json",
                             std::ios::binary | std::ios::trunc);
            mk << marker;
            mk.close();
        }
        msgOut = "扩展已安装到 extensions/" + repoName + "（自动加载，立即生效）";
    }
    return "";
}

// ---- 后台任务 ----
// 分离线程未捕获异常 = std::terminate → fastfail, 所有 worker 整体兜底
void searchWorker() {
    std::vector<Repo> merged;
    bool anyOk = false;
    bool rateLimited = false;
    {
        std::lock_guard<std::mutex> lk(g_searchMx);
        g_searchSt = SearchSt::Searching;
        g_searchErr.clear();
        g_searchRepos.clear();
    }
    try {
        for (auto* p : kPrefixes) {
            std::vector<Repo> part;
            int status = 0;
            if (searchOne(p, part, &status)) {
                anyOk = true;
                for (auto& r : part) merged.push_back(std::move(r));
            } else if (status == 403 || status == 429) {
                rateLimited = true;  // GitHub 匿名限流(核心60/h/搜索10/min)
            }
        }
    } catch (const std::exception& e) {
        std::lock_guard<std::mutex> lk(g_searchMx);
        g_searchErr = std::string("搜索异常: ") + e.what();
        g_searchSt = SearchSt::Failed;
        g_searchRunning.store(false, std::memory_order_release);
        return;
    } catch (...) {
        std::lock_guard<std::mutex> lk(g_searchMx);
        g_searchErr = "搜索异常";
        g_searchSt = SearchSt::Failed;
        g_searchRunning.store(false, std::memory_order_release);
        return;
    }
    // 合并去重(同仓库可能双前缀命中) + 排序: 星数降序, 同星按全名字典序
    // (必须为严格弱序: 混合"星数+名字"二级序不可用名字不等短路, 否则
    //  同名不同星数构成等价环 → std::sort UB 崩溃)
    std::sort(merged.begin(), merged.end(),
              [](const Repo& a, const Repo& b) {
                  if (a.stars != b.stars) return a.stars > b.stars;
                  return a.fullName < b.fullName;
              });
    merged.erase(std::unique(merged.begin(), merged.end(),
                             [](const Repo& a, const Repo& b) {
                                 return a.fullName == b.fullName;
                             }),
                 merged.end());
    // 付费声明: 逐仓库并发拉取 raw 清单(6并发; 单仓库失败不影响其余)
    {
        std::atomic<size_t> idx{0};
        auto declWorker = [&]() {
            for (;;) {
                size_t i = idx.fetch_add(1, std::memory_order_relaxed);
                if (i >= merged.size()) break;
                try {
                    fetchDeclOne(merged[i]);
                } catch (...) {
                    merged[i].declFetched = true;
                }
            }
        };
        int nth = (int)std::min<size_t>(6, std::max<size_t>(1, merged.size()));
        std::vector<std::thread> ths;
        ths.reserve((size_t)nth);
        for (int i = 0; i < nth; i++) ths.emplace_back(declWorker);
        for (auto& t : ths) t.join();
    }
    std::lock_guard<std::mutex> lk(g_searchMx);
    if (anyOk) {
        g_searchRepos = std::move(merged);
        g_searchSt = SearchSt::Done;
    } else {
        g_searchErr = rateLimited
            ? "GitHub API 匿名额度已用完（60次/小时），请稍后重试；"
              "或在「关于」页配置 gh.token 提升为 5000次/小时"
            : "搜索失败，请检查网络后重试";
        g_searchSt = SearchSt::Failed;
    }
    g_searchRunning.store(false, std::memory_order_release);
}

// ---- zip 下载候选构建 ----
// 每分支 [codeload直连, gh-proxy镜像] × [系统浏览器代理, 绕代理直连](#10650
// 自动尝试两种情况; 未配置代理时不重复)。慢速看门狗对非最终候选在
// kSlowWinSec 窗口内平均速度 < kSlowMinBps 时中止换下一个 — 直连 GitHub
// 慢网络(实测~12KB/s)自动切镜像(~100KB/s); 最终候选只靠接收超时防死停
// (再慢也熬完, 保证可得性)。
struct DlAttempt {
    std::string url;
    bool noProxy = false;
};
constexpr double kSlowWinSec = 15.0;             // 测速窗口(含首块起宽限)
constexpr uint64_t kSlowMinBps = 32ull * 1024;   // <32KB/s 视为慢源

void downloadWorker(std::string repoRef, std::string branchHint) {
    g_dlCancel.store(false, std::memory_order_release);
    std::string fullName = parseRepoRef(repoRef);
    {
        std::lock_guard<std::mutex> lk(g_dlMx);
        g_dlTaskSeq++;
        g_dlTask = g_dlTaskSeq;
        g_dlSt = DlSt::Working;
        g_dlPhase = DlPhase::FetchingMeta;
        g_dlRepo = fullName;
        g_dlMsg.clear();
        g_dlPendingRestart = false;
        g_dlGot = 0;
        g_dlTotal = 0;
    }
    auto cancelled = [&] {
        return g_dlCancel.load(std::memory_order_acquire);
    };
    auto finishCancelled = [&] {
        setDl(DlSt::Cancelled, DlPhase::Downloading, "已取消", false);
    };
    do {  // 单层错误退出块(整体 try/catch 兜底异常)
        try {
        if (fullName.empty()) {
            setDl(DlSt::Failed, DlPhase::Downloading,
                  "无法识别的仓库地址（示例: https://github.com/owner/repo）",
                  false);
            break;
        }
        std::string repoName = fullName.substr(fullName.find('/') + 1);
        // 1. 默认分支: 已知 hint(搜索结果/安装标记)直接用, 省元信息 API
        //    (慢网络下 fetchDefaultBranch 直连+回退可达数分钟); 未知才查
        std::string branch = branchHint;
        if (branch.empty()) {
            setDl(DlSt::Working, DlPhase::FetchingMeta, "", false);
            branch = fetchDefaultBranch(fullName, &g_dlCancel);
        }
        if (cancelled()) { finishCancelled(); break; }
        std::vector<std::string> branches;
        if (!branch.empty()) branches.push_back(branch);
        for (auto* b : {"main", "master"})
            if (std::find(branches.begin(), branches.end(), b) == branches.end())
                branches.push_back(b);

        // 2. 下载 zip 候选序列(分支×[直连,镜像]×[代理,绕代理]), 逐个尝试:
        //    传输失败/非 zip/慢速(看门狗) → 下一个候选
        std::vector<DlAttempt> attempts;
        {
            const bool hasProxy = net::systemProxyConfigured();
            for (auto& br : branches) {
                std::string direct =
                    "https://codeload.github.com/" + fullName +
                    "/zip/refs/heads/" + br;
                std::string mirror = "https://gh-proxy.com/https://github.com/" +
                                     fullName + "/archive/refs/heads/" + br +
                                     ".zip";
                if (hasProxy) {
                    attempts.push_back({direct, false});  // 浏览器代理→codeload
                    attempts.push_back({mirror, false});  // 浏览器代理→镜像
                    attempts.push_back({direct, true});   // 绕代理直连
                    attempts.push_back({mirror, true});
                } else {
                    attempts.push_back({direct, false});  // 无代理配置=直连
                    attempts.push_back({mirror, false});
                }
            }
        }
        std::string zipBody, gotBranch;
        bool got = false;
        for (size_t ai = 0; ai < attempts.size() && !got; ai++) {
            if (cancelled()) break;
            const DlAttempt& at = attempts[ai];
            const bool isFinal = (ai + 1 == attempts.size());
            std::atomic<bool> abortFlag{false};  // 用户取消|慢速中止(net层分块间生效)
            double tFirst = 0, tWin = 0;
            uint64_t gotWin = 0;
            setDl(DlSt::Working, DlPhase::Downloading, "", false);
            net::HttpResult r = net::get(
                at.url, {}, kZipTimeoutMs, &abortFlag, at.noProxy,
                [&](uint64_t g, uint64_t total) {
                    setDlProgress(g, total);
                    if (g_dlCancel.load(std::memory_order_relaxed)) {
                        abortFlag.store(true, std::memory_order_relaxed);
                        return;
                    }
                    if (isFinal) return;  // 最终候选不因慢速放弃
                    double now = updNowSec();
                    if (tFirst == 0) {
                        tFirst = tWin = now;
                        gotWin = 0;
                        return;
                    }
                    if (now - tWin >= kSlowWinSec) {
                        double bps = (double)(g - gotWin) / (now - tWin);
                        if (bps < (double)kSlowMinBps) {
                            abortFlag.store(true, std::memory_order_relaxed);
                            return;
                        }
                        tWin = now;
                        gotWin = g;   // 滚动窗口
                    }
                });
            if (cancelled()) break;
            if (r.ok() && r.body.size() >= 22 && r.body.size() < kZipMaxBytes &&
                (unsigned char)r.body[0] == 'P' && (unsigned char)r.body[1] == 'K') {
                zipBody = std::move(r.body);
                gotBranch = branches[ai / (net::systemProxyConfigured() ? 4 : 2)];
                got = true;
                break;
            }
        }
        if (cancelled()) { finishCancelled(); break; }
        if (!got) {
            setDl(DlSt::Failed, DlPhase::Downloading,
                  "下载失败，请检查网络后重试", false);
            break;
        }

        // 3. 解压安装(逐文件取消检查, 半装清理在 installFromZip 内)
        setDl(DlSt::Working, DlPhase::Installing, "", false);
        std::vector<uint8_t> zipBuf(zipBody.begin(), zipBody.end());
        std::string msg, err;
        bool pending = false;
        err = installFromZip(zipBuf, repoName, fullName, gotBranch, msg,
                             pending, &g_dlCancel);
        if (cancelled()) { finishCancelled(); break; }
        if (!err.empty()) {
            setDl(DlSt::Failed, DlPhase::Installing, err, false);
            break;
        }
        setDl(DlSt::Done, DlPhase::Installing, msg, pending);
        // (#2758) 安装完成 → 后台派生 gen 子进程一次性预生成全部纹理 atlas
        // cache(含本包动态槽/法线槽)+预编译全部 shader(含扩展注入版): 此后
        // 每次运行贴图零解码(鱼类扩展 36×decode+Sobel 免除)、注入 shader 零
        // 现场编译。插件包同样触发(内容寻址增量, 无 GPU 资源的包近乎零成本)。
        selfinst::extWarmSchedule("market-install");
        }  // try
        catch (const std::exception& e) {
            setDl(DlSt::Failed, DlPhase::Downloading,
                  std::string("下载异常: ") + e.what(), false);
        } catch (...) {
            setDl(DlSt::Failed, DlPhase::Downloading, "下载异常", false);
        }
    } while (false);
    g_dlRunning.store(false, std::memory_order_release);
}

}  // namespace

// ---- 公共接口 ----

void searchAsync() {
    if (g_searchRunning.exchange(true, std::memory_order_acq_rel)) return;
    fcc::threads::spawn("market/search", searchWorker);   // #3115: 命名注册（退出屏障兜底回收）
}

SearchSnap searchSnap() {
    std::lock_guard<std::mutex> lk(g_searchMx);
    SearchSnap s;
    s.st = g_searchSt;
    s.repos = g_searchRepos;
    s.error = g_searchErr;
    return s;
}

bool downloadAsync(const std::string& repoOrUrl, const std::string& branchHint) {
    if (g_dlRunning.exchange(true, std::memory_order_acq_rel)) return false;
    // #3115: 命名注册（wake=置 g_dlCancel，worker 在接收/落盘间隙响应）
    fcc::threads::spawn("market/download",
                        [repoOrUrl, branchHint] { downloadWorker(repoOrUrl, branchHint); },
                        [] { g_dlCancel.store(true, std::memory_order_release); });
    return true;
}

DlSnap dlSnap() {
    std::lock_guard<std::mutex> lk(g_dlMx);
    DlSnap s;
    s.st = g_dlSt;
    s.phase = g_dlPhase;
    s.task = g_dlTask;
    s.repo = g_dlRepo;
    s.message = g_dlMsg;
    s.pendingRestart = g_dlPendingRestart;
    s.got = g_dlGot;
    s.total = g_dlTotal;
    return s;
}

void cancelDownload() {
    if (g_dlRunning.load(std::memory_order_acquire))
        g_dlCancel.store(true, std::memory_order_release);
}

void cancelDownloadAndWait(uint32_t maxMs) {
    if (!g_dlRunning.load(std::memory_order_acquire)) return;
    g_dlCancel.store(true, std::memory_order_release);
    // Installing 阶段逐文件检查+清理半装产物(毫秒级); Downloading 阶段无
    // 落盘可即时放弃 — 停滞连接最迟一个接收超时窗口响应, 超时直接返回
    // (调用方退出进程, worker 线程随进程终止)
    uint32_t waited = 0;
    while (g_dlRunning.load(std::memory_order_acquire) && waited < maxMs) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        waited += 25;
    }
}

void removeAsync(RmKind kind, const std::string& name) {
    if (g_rmRunning.exchange(true, std::memory_order_acq_rel)) return;
    fcc::threads::spawn("market/remove", [kind, name] { removeWorker(kind, name); });   // #3115: 命名注册
}

RmSnap removeSnap() {
    std::lock_guard<std::mutex> lk(g_rmMx);
    RmSnap s;
    s.st = g_rmSt;
    s.kind = g_rmKind;
    s.name = g_rmName;
    s.message = g_rmMsg;
    return s;
}

void checkUpdatesAsync() {
    if (g_updRunning.load(std::memory_order_acquire)) return;
    double now = updNowSec();
    if (now - g_updLastSec < 600.0) return;  // 10分钟限频(匿名限额)
    if (g_updRunning.exchange(true, std::memory_order_acq_rel)) return;
    g_updLastSec = now;
    fcc::threads::spawn("market/update-check", updateWorker);   // #3115: 命名注册
}

std::vector<UpdateInfo> updatesSnap() {
    std::lock_guard<std::mutex> lk(g_updMx);
    std::vector<UpdateInfo> v;
    v.reserve(g_updPkgs.size());
    for (auto& kv : g_updPkgs) v.push_back(kv.second);
    return v;
}

void clearUpdateFlag(const std::string& pkg) {
    std::lock_guard<std::mutex> lk(g_updMx);
    g_updPkgs.erase(pkg);
}

}  // namespace market

#endif  // _WIN32
