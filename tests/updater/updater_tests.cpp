// =====================================================================================
// updater_tests.cpp — P5 自动更新单元测试（独立 main，不引 gtest；不接入 CMake 主目标）
// =====================================================================================
// 覆盖：
//   1. SHA-256 KAT（FIPS 180-4 官方向量：空串/abc/56字节块边界）
//   2. semver 向量：相等/各段大小（数值非字典序）/v 前缀/短版本/四段/垃圾/前导零
//   3. body `sha256: <64hex>` 解析：正常/缺失/大写hex/杂文本/dash 形式/63位/多处取首
//   4. releases/latest JSON 解析：完整/tag 垃圾/无 assets/asset 名不匹配/无 sha/非 JSON
//   5. 状态机（http 注入三态+auto 链）：AVAILABLE / UP_TO_DATE / FAILED(网络/解析/校验失败)
//      + auto=true 链 DOWNLOADING→VERIFYING→READY（确定性 payload，落注入临时目录）
//      + sha 不匹配 → 删除产物 → FAILED
//   6. 备份/回滚（目录注入，绝不触碰真实 %LOCALAPPDATA%）
//   7. 24h 节流（shouldSkipCheck 边界）
//   8. 失败不重试（#12500）：网络/解析失败也记录 last_check → <24h 跳过
//   9. 自动重试纯逻辑（#3550）：延迟表 1/5/15/30/60 分钟、上限 5 次、
//      注册表记录编解码、安装结果标记 ok/rollback 解析
//
// 编译运行：见 tests/updater/README.md（cl 命令行，产物 build_pay_tests/）。
// 测试工作目录全部位于 build_pay_tests\upd_work\（build_* 已 gitignore）。
// =====================================================================================
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define _WIN32_WINNT 0x0A00
#include <windows.h>

#include <cstdint>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "../../src/updater.h"
#include "../../src/fcc_version.h"   // extern 先行声明：下方定义获得外部链接

// fcc_version.h 外部符号（updater.cpp / net_http.cpp 的 FCC_VERSION_STR）
const char g_fcc_version[] = "9.9.9-updtests";
const char g_fcc_build_type[] = "Test";

// log.cpp 桩（测试不编 log.cpp；updater 核心路径的 LOGD/LOGI 静默）
void setDebugEnabled(bool, const std::string &) {}
bool logDebugEnabled() { return false; }
std::string getLogDir() { return {}; }
void dbgPrint(const char *, ...) {}
void dbgPrintLevel(int, const char *, ...) {}

// ---------------------------------------------------------------- 微型断言框架
static int g_pass = 0, g_fail = 0;
static void chk(bool ok, const char *expr, int line) {
    if (ok) { g_pass++; return; }
    g_fail++;
    printf("  [FAIL] line %d: %s\n", line, expr);
}
#define CHECK(cond) chk((cond) ? true : false, #cond, __LINE__)
#define CHECK_EQ_I(a, b) do { \
    long long _va = (long long)(a), _vb = (long long)(b); \
    chk(_va == _vb, #a " == " #b, __LINE__); \
    if (_va != _vb) printf("        got=%lld want=%lld\n", _va, _vb); \
} while (0)

static void banner(const char *name) { printf("[%s]\n", name); }

// ---------------------------------------------------------------- 测试工作目录
static std::filesystem::path g_work;  // build_pay_tests\upd_work

static std::string wideToUtf8Str(const std::wstring &ws) {
    if (ws.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), (int)ws.size(), nullptr, 0,
                                nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), (int)ws.size(), &s[0], n, nullptr,
                        nullptr);
    return s;
}

static void writeFileBytes(const std::filesystem::path &p, const std::string &data) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << data;
}

static bool readFileStr(const std::filesystem::path &p, std::string &out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// 注入 http：返回当前 g_releaseBody（nullptr 模拟传输失败）
static std::string g_releaseBody;
static bool g_httpFail = false;
static const char *injectHttp(const char *url) {
    (void)url;
    if (g_httpFail) return nullptr;
    return g_releaseBody.c_str();
}

static std::string makeReleaseJson(const std::string &tag, const std::string &sha,
                                   const char *assetName = nullptr) {
    // 真实 GitHub release 形态：tag 带 v 前缀，asset 名不含 v（CMake 生成
    // fcc-setup-<ver>-x64.exe，ver = M.m.b）— 助手按同一规则构造。
    std::string bare = tag;
    if (!bare.empty() && (bare[0] == 'v' || bare[0] == 'V')) bare = bare.substr(1);
    std::string name = assetName ? assetName
                                 : ("fcc-setup-" + bare + "-x64.exe");
    std::string j = "{\"tag_name\":\"" + tag + "\",\"body\":\"release notes\\n"
                    "sha256: " + sha + "\\nthanks\\n\",\"assets\":[{"
                    "\"name\":\"" + name + "\","
                    "\"browser_download_url\":\"https://mock.local/" + name +
                    "\"}]}";
    return j;
}

// =====================================================================================
// T1 SHA-256 KAT
// =====================================================================================
static void testSha256Kat() {
    banner("sha256 KAT (FIPS 180-4)");
    std::string h;
    upd::sha256HexForTest("", 0, h);
    CHECK(h == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    upd::sha256HexForTest("abc", 3, h);
    CHECK(h == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    const char *v3 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    upd::sha256HexForTest(v3, strlen(v3), h);
    CHECK(h == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    // mock payload 自洽：mockPayloadShaForTest == 对 kMockPayload 内容再算
    // （payload 常量在 upd 内部，经由 auto 链 T5 落盘文件校验覆盖，此处只验非空/64hex）
    const char *m = upd::mockPayloadShaForTest();
    CHECK(strlen(m) == 64);
    bool hex = true;
    for (int i = 0; i < 64; i++)
        if (!isxdigit((unsigned char)m[i])) hex = false;
    CHECK(hex);
}

// =====================================================================================
// T2 semver 向量
// =====================================================================================
static void testSemver() {
    banner("semver vectors");
    int v[3];
    CHECK(upd::parseVersion("1.2.13", v) && v[0] == 1 && v[1] == 2 && v[2] == 13);
    CHECK(upd::parseVersion("v1.2.13", v) && v[0] == 1 && v[1] == 2 && v[2] == 13);
    CHECK(upd::parseVersion("V2.0.0", v) && v[0] == 2 && v[1] == 0 && v[2] == 0);
    CHECK(upd::parseVersion("1.2", v) && v[0] == 1 && v[1] == 2 && v[2] == 0);   // 短版本补 0
    CHECK(upd::parseVersion("1", v) && v[0] == 1 && v[1] == 0 && v[2] == 0);
    CHECK(upd::parseVersion("01.02.003", v) && v[0] == 1 && v[1] == 2 && v[2] == 3);
    // build 段 3 位零填充格式（001..999）: 解析数值等价，跨位比较数值序
    CHECK(upd::parseVersion("0.38.066", v) && v[0] == 0 && v[1] == 38 && v[2] == 66);
    CHECK(upd::parseVersion("0.38.100", v) && v[0] == 0 && v[1] == 38 && v[2] == 100);
    CHECK(!upd::parseVersion("1.2.13.0", v));  // 四段=格式异常
    CHECK(!upd::parseVersion("1.2.", v));      // 尾随点
    CHECK(!upd::parseVersion("x.y.z", v));
    CHECK(!upd::parseVersion("", v));
    CHECK(!upd::parseVersion("1.2.x", v));
    CHECK(!upd::parseVersion("1..2", v));

    CHECK_EQ_I(upd::compareVersion("1.2.13", "1.2.13"), 0);
    CHECK_EQ_I(upd::compareVersion("v1.2.13", "1.2.13"), 0);   // v 前缀等价
    CHECK_EQ_I(upd::compareVersion("1.2.13", "1.2.14"), -1);
    CHECK_EQ_I(upd::compareVersion("1.9.0", "1.10.0"), -1);    // 数值比较（非字典序）
    CHECK_EQ_I(upd::compareVersion("1.2.13", "1.3.0"), -1);
    CHECK_EQ_I(upd::compareVersion("1.2.13", "2.0.0"), -1);
    CHECK_EQ_I(upd::compareVersion("1.10.0", "1.9.9"), 1);
    CHECK_EQ_I(upd::compareVersion("2.0.0", "1.99.99"), 1);
    CHECK_EQ_I(upd::compareVersion("1.2.099", "1.2.100"), -1);  // 3位零填充跨位（99<100）
    CHECK_EQ_I(upd::compareVersion("1.2.099", "1.2.099"), 0);   // 零填充等值
    CHECK_EQ_I(upd::compareVersion("garbage", "1.0.0"), 0);    // 解析失败=不更新
    CHECK_EQ_I(upd::compareVersion("1.2", "1.2.0"), 0);        // 短版本补 0 后相等
}

// =====================================================================================
// T3 body sha256 解析
// =====================================================================================
static void testShaParse() {
    banner("body sha256 parse");
    const std::string good = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    std::string out;
    // 正常
    CHECK(upd::extractSha256("notes\nsha256: " + good + "\nend", out) && out == good);
    // 大写 hex → 归一小写
    std::string upper = good;
    for (auto &c : upper) c = (char)toupper((unsigned char)c);
    CHECK(upd::extractSha256("SHA marker\nsha256:  " + upper, out) && out == good);
    // 缺失
    CHECK(!upd::extractSha256("no hash here", out));
    CHECK(!upd::extractSha256("", out));
    // 63 位（不完整）
    CHECK(!upd::extractSha256("sha256: " + good.substr(0, 63), out));
    // 杂文本前后 + 多余字段
    CHECK(upd::extractSha256("tag v1\r\nsha256: " + good + " \r\nassets 3\r\nsha md5: xx", out) && out == good);
    // dash 形式 sha256 - <hex>
    CHECK(upd::extractSha256("sha256 - " + good, out) && out == good);
    // 多处出现取首个
    const std::string second = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    CHECK(upd::extractSha256("sha256: " + good + "\nsha256: " + second, out) && out == good);
    // 非十六进制字符混入
    std::string bad = good;
    bad[7] = 'g';
    CHECK(!upd::extractSha256("sha256: " + bad, out));
}

// =====================================================================================
// T4 release JSON 解析
// =====================================================================================
static void testReleaseParse() {
    banner("release json parse");
    const std::string sha = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    upd::ReleaseInfo ri;
    // 完整有效
    CHECK(upd::parseReleaseJson(makeReleaseJson("v1.2.14", sha), ri));
    CHECK(ri.version == "1.2.14");
    CHECK(ri.sha256 == sha);
    CHECK(ri.assetUrl == "https://mock.local/fcc-setup-1.2.14-x64.exe");
    // tag 无 v 前缀
    CHECK(upd::parseReleaseJson(makeReleaseJson("1.2.14", sha), ri) && ri.version == "1.2.14");
    // tag 垃圾
    CHECK(!upd::parseReleaseJson(makeReleaseJson("latest", sha), ri));
    CHECK(!upd::parseReleaseJson(makeReleaseJson("1.2.x", sha), ri));
    // asset 名不匹配
    CHECK(!upd::parseReleaseJson(makeReleaseJson("v1.2.14", sha, "fcc-setup-1.2.14-x86.exe"), ri));
    CHECK(!upd::parseReleaseJson(makeReleaseJson("v1.2.14", sha, "fcc-setup-1.2.13-x64.exe"), ri));
    // 无 assets
    CHECK(!upd::parseReleaseJson("{\"tag_name\":\"v1.2.14\",\"body\":\"sha256: " + sha + "\"}", ri));
    // body 缺 sha
    CHECK(!upd::parseReleaseJson("{\"tag_name\":\"v1.2.14\",\"body\":\"no hash\",\"assets\":[{\"name\":\"fcc-setup-1.2.14-x64.exe\",\"browser_download_url\":\"u\"}]}", ri));
    // (#3476) asset.digest 为主 sha256 源：body 无 sha 也能解析（GitHub 链恢复）
    CHECK(upd::parseReleaseJson("{\"tag_name\":\"v1.2.14\",\"body\":\"no hash\",\"assets\":[{\"name\":\"fcc-setup-1.2.14-x64.exe\",\"browser_download_url\":\"u\",\"digest\":\"sha256:" + sha + "\"}]}", ri)
          && ri.sha256 == sha && ri.assetUrl == "u");
    // digest 优先于 body（两者不一致时取 digest）
    const std::string other = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    CHECK(upd::parseReleaseJson("{\"tag_name\":\"v1.2.14\",\"body\":\"sha256: " + other + "\",\"assets\":[{\"name\":\"fcc-setup-1.2.14-x64.exe\",\"browser_download_url\":\"u\",\"digest\":\"sha256:" + sha + "\"}]}", ri)
          && ri.sha256 == sha);
    // digest 大写 hex → 归一小写；非法 digest 回退 body
    std::string upperSha = sha;
    for (auto &c : upperSha) c = (char)toupper((unsigned char)c);
    CHECK(upd::parseReleaseJson("{\"tag_name\":\"v1.2.14\",\"body\":\"no hash\",\"assets\":[{\"name\":\"fcc-setup-1.2.14-x64.exe\",\"browser_download_url\":\"u\",\"digest\":\"sha256:" + upperSha + "\"}]}", ri)
          && ri.sha256 == sha);
    CHECK(upd::parseReleaseJson("{\"tag_name\":\"v1.2.14\",\"body\":\"sha256: " + sha + "\",\"assets\":[{\"name\":\"fcc-setup-1.2.14-x64.exe\",\"browser_download_url\":\"u\",\"digest\":\"sha256:short\"}]}", ri)
          && ri.sha256 == sha);
    // 非 JSON
    CHECK(!upd::parseReleaseJson("<html>404</html>", ri));
    CHECK(!upd::parseReleaseJson("", ri));
}

// =====================================================================================
// T4b 站点回退 JSON 解析（fcc.zyfun.com /api/v1/update，#13830）
// =====================================================================================
static std::string makeSiteJson(const std::string &tag, const std::string &sha,
                                const char *url = "https://fcc.zyfun.com/dl/fcc-setup-1.2.14-x64.exe") {
    return "{\"tag\":\"" + tag + "\",\"asset\":\"fcc-setup-" + tag +
           "-x64.exe\",\"url\":\"" + (url ? url : "") +
           "\",\"sha256\":\"" + sha + "\",\"size\":12345}";
}

static void testSiteUpdateParse() {
    banner("site update json parse (#13830)");
    const std::string sha = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    upd::ReleaseInfo ri;
    // 完整有效（站点 /dl/ 形态）
    CHECK(upd::parseSiteUpdateJson(makeSiteJson("1.2.14", sha), ri));
    CHECK(ri.version == "1.2.14");
    CHECK(ri.sha256 == sha);
    CHECK(ri.assetUrl == "https://fcc.zyfun.com/dl/fcc-setup-1.2.14-x64.exe");
    // GitHub 直链形态（缓存未就绪时服务端返回）
    CHECK(upd::parseSiteUpdateJson(makeSiteJson("1.2.14", sha,
            "https://github.com/feng5313/fcc/releases/download/v1.2.14/fcc-setup-1.2.14-x64.exe"), ri));
    // tag 带 v 前缀 → 归一
    CHECK(upd::parseSiteUpdateJson(makeSiteJson("v1.2.14", sha), ri) && ri.version == "1.2.14");
    // tag 垃圾
    CHECK(!upd::parseSiteUpdateJson(makeSiteJson("latest", sha), ri));
    CHECK(!upd::parseSiteUpdateJson(makeSiteJson("1.2.x", sha), ri));
    // sha 长度/字符非法
    CHECK(!upd::parseSiteUpdateJson(makeSiteJson("1.2.14", sha.substr(0, 63)), ri));
    std::string badSha = sha; badSha[7] = 'g';
    CHECK(!upd::parseSiteUpdateJson(makeSiteJson("1.2.14", badSha), ri));
    // 大写 hex → 归一小写
    std::string upper = sha;
    for (auto &c : upper) c = (char)toupper((unsigned char)c);
    CHECK(upd::parseSiteUpdateJson(makeSiteJson("1.2.14", upper), ri) && ri.sha256 == sha);
    // url 非 https 拒绝
    CHECK(!upd::parseSiteUpdateJson(makeSiteJson("1.2.14", sha, "http://fcc.zyfun.com/dl/x.exe"), ri));
    // url 缺失/空
    CHECK(!upd::parseSiteUpdateJson(makeSiteJson("1.2.14", sha, nullptr), ri));
    // 字段缺失 / 非 JSON
    CHECK(!upd::parseSiteUpdateJson("{\"tag\":\"1.2.14\",\"url\":\"https://x/y.exe\"}", ri));
    CHECK(!upd::parseSiteUpdateJson("<html>no release</html>", ri));
    CHECK(!upd::parseSiteUpdateJson("", ri));
}

// =====================================================================================
// T5 状态机（http 注入）
// =====================================================================================
static void testStateMachine() {
    banner("state machine (injected http)");
    auto dir = [](const char *name) {
        std::filesystem::path p = g_work / name;
        std::error_code ec;
        std::filesystem::create_directories(p, ec);
        return p;
    };
    std::string tempUtf8 = wideToUtf8Str(dir("temp").wstring());
    std::string instUtf8 = wideToUtf8Str(dir("install").wstring());
    std::string bakUtf8 = wideToUtf8Str((g_work / "backup").wstring());

    upd::resetForTest();
    upd::setDirsForTest(instUtf8.c_str(), bakUtf8.c_str(), tempUtf8.c_str(), "9.9.9");
    upd::setAutoForTest(false, true);
    upd::setHttpForTest(injectHttp);

    // ① 有新版（auto 关）→ AVAILABLE + latest
    g_httpFail = false;
    g_releaseBody = makeReleaseJson("v99.0.0", upd::mockPayloadShaForTest());
    upd::runCheckOnceForTest();
    CHECK(strcmp(upd::stateStrForTest(), "AVAILABLE") == 0);
    CHECK(strcmp(upd::latestForTest(), "99.0.0") == 0);

    // ② 同版本 → UP_TO_DATE
    g_releaseBody = makeReleaseJson("v9.9.9", upd::mockPayloadShaForTest());
    upd::runCheckOnceForTest();
    CHECK(strcmp(upd::stateStrForTest(), "UP_TO_DATE") == 0);

    // ③ 网络失败 → FAILED（静默）
    g_httpFail = true;
    upd::runCheckOnceForTest();
    CHECK(strcmp(upd::stateStrForTest(), "FAILED") == 0);
    g_httpFail = false;

    // ④ 解析失败 → FAILED
    g_releaseBody = "<html>rate limited</html>";
    upd::runCheckOnceForTest();
    CHECK(strcmp(upd::stateStrForTest(), "FAILED") == 0);

    // ⑤ auto 开 → 全链 DOWNLOADING→VERIFYING→READY（确定性 payload 落注入临时目录）
    std::filesystem::path dl = dir("temp") / L"fcc_update_99.0.0.exe";
    DeleteFileW(dl.c_str());
    upd::resetForTest();
    upd::setDirsForTest(instUtf8.c_str(), bakUtf8.c_str(), tempUtf8.c_str(), "9.9.9");
    upd::setAutoForTest(true, false);
    upd::setHttpForTest(injectHttp);
    g_httpFail = false;
    g_releaseBody = makeReleaseJson("v99.0.0", upd::mockPayloadShaForTest());
    upd::runCheckOnceForTest();
    CHECK(strcmp(upd::stateStrForTest(), "READY") == 0);   // 测试形态停在 READY
    std::string got;
    CHECK(readFileStr(dl, got) && got.find("fcc-update-mock-payload-v99.0.0") == 0);

    // ⑥ sha 不匹配 → 删除产物 → FAILED
    DeleteFileW(dl.c_str());
    upd::resetForTest();
    upd::setDirsForTest(instUtf8.c_str(), bakUtf8.c_str(), tempUtf8.c_str(), "9.9.9");
    upd::setAutoForTest(true, false);
    upd::setHttpForTest(injectHttp);
    std::string wrongSha(64, '0');
    g_releaseBody = makeReleaseJson("v99.0.0", wrongSha);
    upd::runCheckOnceForTest();
    CHECK(strcmp(upd::stateStrForTest(), "FAILED") == 0);
    CHECK(!readFileStr(dl, got));   // 校验失败产物已删除

    // ⑦ remind 开 + 新版 → AVAILABLE（Toast 投递在 UI 形态；核心不崩溃即覆盖）
    upd::resetForTest();
    upd::setDirsForTest(instUtf8.c_str(), bakUtf8.c_str(), tempUtf8.c_str(), "9.9.9");
    upd::setAutoForTest(false, true);
    upd::setHttpForTest(injectHttp);
    g_releaseBody = makeReleaseJson("v99.0.0", upd::mockPayloadShaForTest());
    upd::runCheckOnceForTest();
    CHECK(strcmp(upd::stateStrForTest(), "AVAILABLE") == 0);

    upd::setHttpForTest(nullptr);
    upd::resetForTest();
}

// =====================================================================================
// T6 备份/回滚（目录注入）
// =====================================================================================
static void testBackupRollback() {
    banner("backup/rollback (injected dirs)");
    auto inst = g_work / "br_install";
    auto bakRoot = g_work / "br_backup";
    std::error_code ec;
    std::filesystem::remove_all(inst, ec);
    std::filesystem::remove_all(bakRoot, ec);
    std::filesystem::create_directories(inst, ec);

    // 场景1：fcc.json 齐全（#2624: language.json 已废除, 不再备份）
    writeFileBytes(inst / "fcc.json", "{\"cfg\":1}");
    auto bak1 = bakRoot / "1.0.0";
    CHECK(upd::backupConfigsForTest(wideToUtf8Str(inst.wstring()).c_str(),
                                    wideToUtf8Str(bak1.wstring()).c_str()));
    CHECK(std::filesystem::exists(bak1 / "fcc.json", ec));
    // 破坏原件 → 回滚恢复
    writeFileBytes(inst / "fcc.json", "corrupted");
    CHECK_EQ_I(upd::rollbackConfigsForTest(wideToUtf8Str(bak1.wstring()).c_str(),
                                           wideToUtf8Str(inst.wstring()).c_str()), 1);
    std::string s;
    CHECK(readFileStr(inst / "fcc.json", s) && s == "{\"cfg\":1}");

    // 场景2：仅 fcc.json → 备份/回滚往返
    std::filesystem::remove_all(inst, ec);
    std::filesystem::create_directories(inst, ec);
    writeFileBytes(inst / "fcc.json", "{\"only\":1}");
    auto bak2 = bakRoot / "2.0.0";
    CHECK(upd::backupConfigsForTest(wideToUtf8Str(inst.wstring()).c_str(),
                                    wideToUtf8Str(bak2.wstring()).c_str()));
    CHECK(std::filesystem::exists(bak2 / "fcc.json", ec));
    DeleteFileW((inst / "fcc.json").c_str());
    CHECK_EQ_I(upd::rollbackConfigsForTest(wideToUtf8Str(bak2.wstring()).c_str(),
                                           wideToUtf8Str(inst.wstring()).c_str()), 1);
    CHECK(readFileStr(inst / "fcc.json", s) && s == "{\"only\":1}");

    // 场景3：空安装目录（无任何配置文件）→ 备份成功，回滚恢复 0 个
    std::filesystem::remove_all(inst, ec);
    std::filesystem::create_directories(inst, ec);
    auto bak3 = bakRoot / "3.0.0";
    CHECK(upd::backupConfigsForTest(wideToUtf8Str(inst.wstring()).c_str(),
                                    wideToUtf8Str(bak3.wstring()).c_str()));
    CHECK_EQ_I(upd::rollbackConfigsForTest(wideToUtf8Str(bak3.wstring()).c_str(),
                                           wideToUtf8Str(inst.wstring()).c_str()), 0);

    // 场景4：回滚目标目录不存在 → 不崩溃、恢复 0
    CHECK_EQ_I(upd::rollbackConfigsForTest(
                   wideToUtf8Str((bakRoot / "nope").wstring()).c_str(),
                   wideToUtf8Str(inst.wstring()).c_str()), 0);

    // 场景5(#3296/refine3 项7)：程序文件备份/回滚——半安装状态恢复旧版
    std::filesystem::remove_all(inst, ec);
    std::filesystem::create_directories(inst / L"bin", ec);
    writeFileBytes(inst / "FanSeeSee.exe", "old-exe");
    writeFileBytes(inst / L"bin" / "codec.dll", "old-dll");
    writeFileBytes(inst / "fcc.json", "{\"cfg\":1}");
    auto bak5 = bakRoot / "5.0.0";
    CHECK(upd::backupProgramsForTest(wideToUtf8Str(inst.wstring()).c_str(),
                                     wideToUtf8Str(bak5.wstring()).c_str()));
    CHECK(std::filesystem::exists(bak5 / L"program" / "FanSeeSee.exe", ec));
    CHECK(std::filesystem::exists(bak5 / L"program" / L"bin" / "codec.dll", ec));
    // 模拟半安装: 新版覆盖同名 + 新增文件 + 删除旧文件
    writeFileBytes(inst / "FanSeeSee.exe", "new-exe-v2");
    writeFileBytes(inst / "newplugin.dll", "brand-new");
    std::filesystem::remove(inst / L"bin" / "codec.dll", ec);
    CHECK(upd::rollbackProgramsForTest(wideToUtf8Str(bak5.wstring()).c_str(),
                                       wideToUtf8Str(inst.wstring()).c_str()));
    CHECK(readFileStr(inst / "FanSeeSee.exe", s) && s == "old-exe");      // 同名覆盖恢复
    CHECK(readFileStr(inst / L"bin" / "codec.dll", s) && s == "old-dll");  // 误删恢复
    CHECK(!std::filesystem::exists(inst / "newplugin.dll", ec));    // 新版新增已清
    CHECK(readFileStr(inst / "fcc.json", s) && s == "{\"cfg\":1}"); // 无关文件保留

    // 场景6：程序备份缺失 → 回滚返回 false(无处恢复)
    CHECK(!upd::rollbackProgramsForTest(
        wideToUtf8Str((bakRoot / "nope").wstring()).c_str(),
        wideToUtf8Str(inst.wstring()).c_str()));

    // 场景7：备份残留清理幂等 — 二次备份清掉旧 program 重备
    writeFileBytes(inst / "FanSeeSee.exe", "old-exe-v3");
    CHECK(upd::backupProgramsForTest(wideToUtf8Str(inst.wstring()).c_str(),
                                     wideToUtf8Str(bak5.wstring()).c_str()));
    CHECK(readFileStr(bak5 / L"program" / "FanSeeSee.exe", s) && s == "old-exe-v3");
    // 场景8(#3476)：真实布局——installDir 含 legacy 嵌套 backup 垃圾 + 深路径，
    // copyTreeRecursive 须完整复制任意深度条目（win10 备份失败回归防护）
    std::filesystem::remove_all(inst, ec);
    std::filesystem::remove_all(bakRoot / "8.0.0", ec);
    std::filesystem::create_directories(inst, ec);
    writeFileBytes(inst / "FanSeeSee.exe", "real-exe");
    writeFileBytes(inst / L"backup" / "0.50.800" / "program" / "FanSeeSee.exe", "legacy-nested");
    writeFileBytes(inst / L".cache" / "shader_cache" / L"a" / L"b" / L"c.bin", "deep");
    auto bak8 = bakRoot / "8.0.0";
    CHECK(upd::backupProgramsForTest(wideToUtf8Str(inst.wstring()).c_str(),
                                     wideToUtf8Str(bak8.wstring()).c_str()));
    CHECK(readFileStr(bak8 / L"program" / "FanSeeSee.exe", s) && s == "real-exe");
    CHECK(readFileStr(bak8 / L"program" / L"backup" / "0.50.800" / "program" / "FanSeeSee.exe", s)
          && s == "legacy-nested");
    CHECK(readFileStr(bak8 / L"program" / L".cache" / "shader_cache" / L"a" / L"b" / "c.bin", s)
          && s == "deep");
    // 回滚往返：深路径+嵌套垃圾恢复后 installDir 与备份一致
    writeFileBytes(inst / L".cache" / "shader_cache" / L"a" / L"b" / "c.bin", "corrupted");
    CHECK(upd::rollbackProgramsForTest(wideToUtf8Str(bak8.wstring()).c_str(),
                                       wideToUtf8Str(inst.wstring()).c_str()));
    CHECK(readFileStr(inst / L".cache" / "shader_cache" / L"a" / L"b" / "c.bin", s)
          && s == "deep");
}

// =====================================================================================
// T7 24h 节流
// =====================================================================================
static void testThrottle() {
    banner("24h throttle");
    const int64_t h1 = 3600LL * 10000000LL;
    const int64_t day = 24 * h1;
    const int64_t now = 134116992000000000LL;  // 2026-01-01 UTC
    CHECK(!upd::shouldSkipCheck(0, now));              // 从未检查
    CHECK(!upd::shouldSkipCheck(-5, now));             // 脏数据
    CHECK(upd::shouldSkipCheck(now - 23 * h1, now));   // <24h → 跳过
    CHECK(upd::shouldSkipCheck(now - day + 1, now));   // 差 1 tick 满 24h → 跳过
    CHECK(!upd::shouldSkipCheck(now - day, now));      // 恰满 24h → 执行检查
    CHECK(!upd::shouldSkipCheck(now - day - 1, now));
    CHECK(!upd::shouldSkipCheck(now - 25 * h1, now));
}

// =====================================================================================
// T8 失败不重试（#12500：检查发起即记录 last_check，无论成败）
// =====================================================================================
static void testFailNoRetry() {
    banner("fail records last_check, no retry within 24h (#12500)");
    auto dir = [](const char *name) {
        std::filesystem::path p = g_work / name;
        std::error_code ec;
        std::filesystem::create_directories(p, ec);
        return p;
    };
    std::string tempUtf8 = wideToUtf8Str(dir("t8_temp").wstring());
    std::string instUtf8 = wideToUtf8Str(dir("t8_install").wstring());
    std::string bakUtf8 = wideToUtf8Str((g_work / "t8_backup").wstring());
    const int64_t h1 = 3600LL * 10000000LL;
    const int64_t day = 24 * h1;

    // ① 网络失败 → FAILED 且 last_check 已记录（发起即记录，非成功才记录）
    upd::resetForTest();
    upd::setDirsForTest(instUtf8.c_str(), bakUtf8.c_str(), tempUtf8.c_str(),
                        "9.9.9");
    upd::setAutoForTest(false, false);
    upd::setHttpForTest(injectHttp);
    g_httpFail = true;
    CHECK(upd::lastCheckFtForTest() == 0);  // reset 基线
    upd::runCheckOnceForTest();
    CHECK(strcmp(upd::stateStrForTest(), "FAILED") == 0);
    long long last = upd::lastCheckFtForTest();
    CHECK(last > 0);                                   // 失败也记录
    CHECK(upd::shouldSkipCheck(last, last + 1));       // <24h → 不重试
    CHECK(upd::shouldSkipCheck(last, last + day - 1)); // 差 1 tick 满 24h
    CHECK(!upd::shouldSkipCheck(last, last + day));    // 恰满 24h → 允许下次

    // ② 解析失败同样记录（last_check 单调推进）
    g_httpFail = false;
    g_releaseBody = "<html>rate limited</html>";
    upd::runCheckOnceForTest();
    CHECK(strcmp(upd::stateStrForTest(), "FAILED") == 0);
    CHECK(upd::lastCheckFtForTest() >= last);

    // ③ 成功路径照常记录（语义不变）
    g_releaseBody = makeReleaseJson("v9.9.9", upd::mockPayloadShaForTest());
    upd::runCheckOnceForTest();
    CHECK(strcmp(upd::stateStrForTest(), "UP_TO_DATE") == 0);
    CHECK(upd::lastCheckFtForTest() > 0);

    upd::setHttpForTest(nullptr);
    upd::resetForTest();
}

// T9 自动重试纯逻辑（#3550）：延迟表 / 上限 / 记录编解码 / 安装结果标记解析
static void testRetryLogic() {
    banner("retry logic (#3550)");
    // 延迟表：1/5/15/30/60 分钟；越界 → 0（不再重试）
    CHECK_EQ_I(upd::retryDelayMsFor(1), 60 * 1000);
    CHECK_EQ_I(upd::retryDelayMsFor(2), 5 * 60 * 1000);
    CHECK_EQ_I(upd::retryDelayMsFor(3), 15 * 60 * 1000);
    CHECK_EQ_I(upd::retryDelayMsFor(4), 30 * 60 * 1000);
    CHECK_EQ_I(upd::retryDelayMsFor(5), 60 * 60 * 1000);
    CHECK_EQ_I(upd::retryDelayMsFor(0), 0);
    CHECK_EQ_I(upd::retryDelayMsFor(6), 0);
    CHECK_EQ_I(upd::kMaxAutoRetries, 5);
    // 上限：失败次数 ≤5 仍可安排重试；第 6 次失败（=第 5 次重试失败）耗尽
    for (int n = 1; n <= 5; n++) CHECK(!upd::retriesExhausted(n));
    CHECK(upd::retriesExhausted(6));
    CHECK(upd::retriesExhausted(100));

    // 记录编解码往返
    upd::RetryRec r;
    r.ver = "0.38.68";
    r.count = 2;
    r.nextFt = 133000000000000000LL;
    std::string s = upd::formatRetryRec(r);
    upd::RetryRec back;
    CHECK(upd::parseRetryRec(s, back));
    CHECK(back.ver == "0.38.68");
    CHECK_EQ_I(back.count, 2);
    CHECK(back.nextFt == r.nextFt);
    // 非法输入：空串 / 缺字段 / 版本垃圾 / count<1 / 负时刻
    upd::RetryRec bad;
    CHECK(!upd::parseRetryRec("", bad));
    CHECK(!upd::parseRetryRec("0.38.68 2", bad));
    CHECK(!upd::parseRetryRec("garbage 2 100", bad));
    CHECK(!upd::parseRetryRec("0.38.68 0 100", bad));
    CHECK(!upd::parseRetryRec("0.38.68 2 -5", bad));
    CHECK(upd::formatRetryRec(upd::RetryRec{}).empty());  // 无记录 → 空

    // 安装结果标记：ok <ver>
    std::string ver;
    CHECK(upd::parseOkResult("ok 0.38.68", ver) && ver == "0.38.68");
    CHECK(!upd::parseOkResult("ok not-a-version", ver) && ver.empty());
    CHECK(!upd::parseOkResult("rollback x", ver));
    CHECK(!upd::parseOkResult("", ver));
    // rollback <reason...> [<ver>]：带版本尾注提取；旧格式无尾注 → ver 空
    CHECK(upd::parseRollbackVer("rollback installer_exit_1 0.38.68", ver) &&
          ver == "0.38.68");
    CHECK(upd::parseRollbackVer("rollback installer_timeout 0.38.68", ver) &&
          ver == "0.38.68");
    CHECK(upd::parseRollbackVer("rollback installer_exit_1", ver) && ver.empty());
    CHECK(upd::parseRollbackVer("rollback", ver) && ver.empty());
    CHECK(!upd::parseRollbackVer("ok 0.38.68", ver));
}


int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::filesystem::path p(exe);
        g_work = p.parent_path() / L"upd_work";
        std::error_code ec;
        std::filesystem::remove_all(g_work, ec);
        std::filesystem::create_directories(g_work, ec);
    }

    testSha256Kat();
    testSemver();
    testShaParse();
    testReleaseParse();
    testSiteUpdateParse();
    testStateMachine();
    testBackupRollback();
    testThrottle();
    testFailNoRetry();
    testRetryLogic();

    printf("\n=====================================================\n");
    printf("updater tests: %d passed, %d failed\n", g_pass, g_fail);
    printf("=====================================================\n");
    return g_fail == 0 ? 0 : 1;
}
