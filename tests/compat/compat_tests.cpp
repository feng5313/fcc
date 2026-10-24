// =====================================================================================
// compat_tests.cpp — P7 版本兼容管理单测（独立 main，不引 gtest；不接入 CMake 主目标）
// =====================================================================================
// 覆盖（P7 兼容矩阵）：
//   A. fcc.json 迁移链：v0→v1（config_version 落章 + update 节默认值）；
//      未知自定义键全程保留；airwave/sway 局部 version 不被触碰；幂等；
//      已是 v1 不变；损坏版本号（负数/字符串/浮点）容错按 v0 修复；
//      用户已自定义 update 子键不覆盖；update 非对象不覆盖；
//      步骤失败回滚（注入失败链）；链完整性（单调、首 from=0、尾 to=kConfigVersion）；
//      未来版本（fromVer>链尾）原样返回不降级
//   B. .fcc.json meta：v0 推断=0 → 迁移落章 meta_version=1（未知键保留/幂等）；
//      v1 推断=1 不变；损坏 meta_version 容错；空对象；非对象原样
//   C. FCP：stack.xml fcc_version 解析（缺失=v1/正常/更高/垃圾/负数/子串边界）；
//      fcpReadOnly 判定；metadata.json format_version 落章（未知键保留/损坏透传）；
//      真实 fixture ZIP（STORED）逐条目读取：mimetype 首位 + 版本属性 + 未知键
//   D. Lua：`-- fcc-api: >=N [<=M]` 头部解析与宿主版本判定；代码行后声明忽略；
//      空行容忍；损坏声明 malformed
//
// 编译运行：见 tests/compat/README.md（cl 直编，产物 build_pay_tests/compat_tests.exe）。
// 只读 tests\compat\fixtures\，工作产物全部位于 build_pay_tests\compat_work\。
// =====================================================================================
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "../../src/compat.h"

using json = nlohmann::json;
namespace fs = std::filesystem;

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

// ---------------------------------------------------------------- 文件辅助
static std::filesystem::path g_fixDir;   // tests\compat\fixtures（只读）
static std::filesystem::path g_workDir;  // build_pay_tests\compat_work

static bool readFileStr(const fs::path &p, std::string &out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

static json loadJsonFixture(const char *name) {
    std::string s;
    if (!readFileStr(g_fixDir / name, s)) {
        chk(false, (std::string("fixture missing: ") + name).c_str(), __LINE__);
        return json::object();
    }
    json j = json::parse(s, nullptr, false);
    chk(!j.is_discarded(), (std::string("fixture parse: ") + name).c_str(), __LINE__);
    return j;
}

// ---------------------------------------------------------------- 最小 STORED ZIP 读取器
// （与 fcp_format.cpp 布局一致：本地头 30B + 名 + 数据；中央目录 46B + 名；
//   本测试 fixture 由 python zipfile ZIP_STORED 生成，无数据描述符）
struct ZipEntryMini {
    std::string name;
    std::string data;
};

static uint16_t rdU16(const std::string &s, size_t off) {
    return (uint16_t)((uint8_t)s[off] | ((uint16_t)(uint8_t)s[off + 1] << 8));
}
static uint32_t rdU32(const std::string &s, size_t off) {
    return (uint32_t)((uint8_t)s[off] | ((uint32_t)(uint8_t)s[off + 1] << 8) |
                      ((uint32_t)(uint8_t)s[off + 2] << 16) |
                      ((uint32_t)(uint8_t)s[off + 3] << 24));
}

static bool readStoredZip(const std::string &bytes, std::vector<ZipEntryMini> &out) {
    out.clear();
    if (bytes.size() < 22) return false;
    // EOCD 自尾扫描
    size_t eocd = std::string::npos;
    for (size_t i = bytes.size() - 22 + 1; i-- > 0;) {
        if (rdU32(bytes, i) == 0x06054b50) { eocd = i; break; }
    }
    if (eocd == std::string::npos) return false;
    uint16_t count = rdU16(bytes, eocd + 10);
    size_t cdOff = rdU32(bytes, eocd + 16);
    size_t p = cdOff;
    for (uint16_t i = 0; i < count; i++) {
        if (p + 46 > bytes.size() || rdU32(bytes, p) != 0x02014b50) return false;
        uint16_t method = rdU16(bytes, p + 10);
        uint32_t csize = rdU32(bytes, p + 20);
        uint16_t nameLen = rdU16(bytes, p + 28);
        uint16_t extraLen = rdU16(bytes, p + 30);
        uint16_t cmtLen = rdU16(bytes, p + 32);
        size_t lho = rdU32(bytes, p + 42);
        std::string name = bytes.substr(p + 46, nameLen);
        if (method != 0) return false; // 仅 STORED
        if (lho + 30 > bytes.size() || rdU32(bytes, lho) != 0x04034b50) return false;
        uint16_t lnameLen = rdU16(bytes, lho + 26);
        uint16_t lextraLen = rdU16(bytes, lho + 28);
        size_t dataOff = lho + 30 + lnameLen + lextraLen;
        if (dataOff + csize > bytes.size()) return false;
        out.push_back({name, bytes.substr(dataOff, csize)});
        p += 46 + (size_t)nameLen + extraLen + cmtLen;
    }
    return true;
}

// =====================================================================================
// A. fcc.json 迁移链
// =====================================================================================
static void testConfigChain() {
    banner("config chain (fcc.json)");

    // T1: v0 → v1：目标键出现、未知键保留、局部版本不动
    {
        json j = loadJsonFixture("fcc_json_v0.json");
        std::string beforeUnknown = j["user_future_thing"].dump();
        int beforeAirwaveVer = j["airwave"]["version"].get<int>();
        int beforeSwayVer = j["sway"]["version"].get<int>();
        json beforeDisplay = j["display"];

        int r = compat::migrateConfigJson(j);
        CHECK_EQ_I(r, 1);
        CHECK(j.contains("config_version") && j["config_version"].get<int>() == 1);
        CHECK(j.contains("update") && j["update"].contains("remind_enabled") &&
              j["update"]["remind_enabled"].get<bool>() == true);
        CHECK(j["update"].contains("auto_enabled") &&
              j["update"]["auto_enabled"].get<bool>() == false);
        CHECK(j["update"].contains("last_check") &&
              j["update"]["last_check"].get<long long>() == 0);
        CHECK(j["user_future_thing"].dump() == beforeUnknown);           // 未知键保留
        CHECK(j["airwave"]["version"].get<int>() == beforeAirwaveVer);   // 局部版本不动
        CHECK(j["sway"]["version"].get<int>() == beforeSwayVer);
        CHECK(j["display"].dump() == beforeDisplay.dump());              // 既有节不动
    }

    // T2: 幂等（跑两遍一致）
    {
        json j = loadJsonFixture("fcc_json_v0.json");
        compat::migrateConfigJson(j);
        std::string once = j.dump();
        int r2 = compat::migrateConfigJson(j);
        CHECK_EQ_I(r2, 1);
        CHECK(j.dump() == once);
    }

    // T3: v0 迁移结果 == 手工 v1 参照（差异仅无→有键，值一致）
    {
        json j0 = loadJsonFixture("fcc_json_v0.json");
        compat::migrateConfigJson(j0);
        json j1 = loadJsonFixture("fcc_json_v1.json");
        compat::migrateConfigJson(j1); // 幂等不变化
        CHECK(j0.dump() == j1.dump());  // 两 fixture 各字段值对齐构造
    }

    // T4: 损坏版本号容错（负数/字符串/浮点 → 按 v0 迁移修复）
    {
        json j = loadJsonFixture("fcc_json_v0.json");
        j["config_version"] = -5;
        int r = compat::migrateConfigJson(j);
        CHECK_EQ_I(r, 1);
        CHECK(j["config_version"].get<int>() == 1);

        json j2 = loadJsonFixture("fcc_json_v0.json");
        j2["config_version"] = "one";
        CHECK_EQ_I(compat::migrateConfigJson(j2), 1);
        CHECK(j2["config_version"].get<int>() == 1);

        json j3 = loadJsonFixture("fcc_json_v0.json");
        j3["config_version"] = 1.5; // 浮点非整数
        CHECK_EQ_I(compat::migrateConfigJson(j3), 1);
    }

    // T5: 用户已自定义 update 子键 → 只补缺失键，不覆盖
    {
        json j = json::object();
        j["update"]["remind_enabled"] = false;   // 用户自定义
        int r = compat::migrateConfigJson(j);
        CHECK_EQ_I(r, 1);
        CHECK(j["update"]["remind_enabled"].get<bool>() == false);      // 保留
        CHECK(j["update"]["auto_enabled"].get<bool>() == false);        // 补默认
        CHECK(j["update"]["last_check"].get<long long>() == 0);         // 补默认
    }

    // T6: update 为非对象（用户误改）→ 不删不覆盖，仅落 config_version
    {
        json j = json::object();
        j["update"] = "oops";
        std::string before = j["update"].dump();
        int r = compat::migrateConfigJson(j);
        CHECK_EQ_I(r, 1);
        CHECK(j["update"].dump() == before);
    }

    // T7: 步骤失败 → 整体失败 + json 原样保留（注入失败链验证铁律3）
    {
        json j = json::object();
        j["keep"] = "me";
        j["config_version"] = 0;
        std::string before = j.dump();
        auto failOnce = +[](nlohmann::json &) { return false; };
        compat::Step badChain[] = {{0, 1, failOnce}};
        int r = compat::migrateWithChain(j, 0, badChain, 1);
        CHECK_EQ_I(r, -3);
        CHECK(j.dump() == before); // 失败后原样（未写回损坏数据）
    }

    // T8: fromVer 非法（负数）
    {
        json j = json::object();
        CHECK_EQ_I(compat::migrateWithChain(j, -1, compat::kSteps(),
                                            compat::kStepCount()), -1);
    }

    // T9: 链断裂（1→3 无 0→1 出边起点不匹配）
    {
        auto ok = +[](nlohmann::json &) { return true; };
        compat::Step gap[] = {{1, 3, ok}};
        json j = json::object();
        CHECK_EQ_I(compat::migrateWithChain(j, 0, gap, 1), -2);
    }

    // T10: 未来版本（fromVer > 链尾）→ 原样返回不降级
    {
        json j = loadJsonFixture("fcc_json_v1.json");
        j["config_version"] = 9;
        std::string before = j.dump();
        // 注：migrateConfigJson 会落章=迁移结果，此处直接用链入口验证语义
        int r = compat::migrateWithChain(j, 9, compat::kSteps(),
                                         compat::kStepCount());
        CHECK_EQ_I(r, 9);
        CHECK(j.dump() == before);
    }

    // T11: 注册表完整性：单调、首步 from=0、尾步 to=kConfigVersion
    {
        const compat::Step *st = compat::kSteps();
        size_t n = compat::kStepCount();
        CHECK(n >= 1);
        CHECK_EQ_I(st[0].from, 0);
        for (size_t i = 0; i < n; i++) {
            CHECK(st[i].to > st[i].from); // 严格单调
            if (i + 1 < n) CHECK_EQ_I(st[i].to, st[i + 1].from); // 无断裂
        }
        CHECK_EQ_I(st[n - 1].to, compat::kConfigVersion);
    }
}

// =====================================================================================
// B. .fcc.json meta
// =====================================================================================
static void testImageMeta() {
    banner("image meta (.fcc.json)");

    // T12: v0 推断=0 → 迁移落章=1，未知键保留，幂等
    {
        json j = loadJsonFixture("meta_v0.json");
        CHECK_EQ_I(compat::inferImageMetaVersion(j), 0);
        std::string unknown = j["user_future_thing"].dump();
        json curves = j["curves"];
        int r = compat::migrateImageMeta(j);
        CHECK_EQ_I(r, 1);
        CHECK(j["meta_version"].get<int>() == 1);
        CHECK(j["user_future_thing"].dump() == unknown);
        CHECK(j["curves"].dump() == curves.dump());
        std::string once = j.dump();
        CHECK_EQ_I(compat::migrateImageMeta(j), 1);
        CHECK(j.dump() == once); // 幂等
    }

    // T13: v1 推断=1 → 不变
    {
        json j = loadJsonFixture("meta_v1.json");
        CHECK_EQ_I(compat::inferImageMetaVersion(j), 1);
        std::string before = j.dump();
        CHECK_EQ_I(compat::migrateImageMeta(j), 1);
        CHECK(j.dump() == before);
    }

    // T14: 损坏 meta_version（字符串/负数）→ 容错按 v0 → 迁移修复
    {
        json j = loadJsonFixture("meta_v0.json");
        j["meta_version"] = "yes";
        CHECK_EQ_I(compat::inferImageMetaVersion(j), 0);
        CHECK_EQ_I(compat::migrateImageMeta(j), 1);
        CHECK(j["meta_version"].get<int>() == 1);

        json j2 = loadJsonFixture("meta_v0.json");
        j2["meta_version"] = -2;
        CHECK_EQ_I(compat::inferImageMetaVersion(j2), 0);
        CHECK_EQ_I(compat::migrateImageMeta(j2), 1);
    }

    // T15: 空对象 → 合法落章；非对象 → 原样
    {
        json e = json::object();
        CHECK_EQ_I(compat::migrateImageMeta(e), 1);
        CHECK(e.contains("meta_version"));
        json arr = json::array({1, 2, 3});
        std::string before = arr.dump();
        CHECK_EQ_I(compat::migrateImageMeta(arr), 0);
        CHECK(arr.dump() == before);
    }

    // T16: meta 链完整性（当前单步 0→1；与 kImageMetaVersion 收敛）
    {
        CHECK_EQ_I(compat::kMetaStepCount(), 1);
        const compat::Step *st = compat::kMetaSteps();
        CHECK_EQ_I(st[0].from, 0);
        CHECK_EQ_I(st[0].to, compat::kImageMetaVersion);
        CHECK(st[0].fn != nullptr);
    }
}

// =====================================================================================
// C. FCP 版本
// =====================================================================================
static void testFcpVersion() {
    banner("fcp version (stack.xml / metadata.json)");

    // T17: stack.xml 解析矩阵
    {
        std::string v0 = "<?xml version=\"1.0\"?>\n<image w=\"8\" h=\"6\">\n</image>\n";
        CHECK_EQ_I(compat::stackXmlFccVersion(v0), 1);              // 缺失=v1
        std::string v1 = "<image w=\"8\" h=\"6\" fcc_version=\"1\">\n</image>\n";
        CHECK_EQ_I(compat::stackXmlFccVersion(v1), 1);
        std::string v99 = "<image fcc_version=\"99\" w=\"8\" h=\"6\">\n</image>\n";
        CHECK_EQ_I(compat::stackXmlFccVersion(v99), 99);
        CHECK_EQ_I(compat::stackXmlFccVersion("<image fcc_version=\"abc\" w=\"1\" h=\"1\">"),
                   1);                                              // 垃圾值容错
        CHECK_EQ_I(compat::stackXmlFccVersion("<image fcc_version=\"-3\" w=\"1\" h=\"1\">"),
                   1);                                              // 负数容错
        // 子串边界：带前缀的伪属性不得命中
        CHECK_EQ_I(compat::stackXmlFccVersion(
                       "<image xffcc_version=\"7\" w=\"1\" h=\"1\">"), 1);
        CHECK_EQ_I(compat::stackXmlFccVersion("no root element"), 1); // 非法xml→v1
        CHECK_EQ_I(compat::stackXmlFccVersion(""), 1);
    }

    // T18: 只读判定
    {
        CHECK(!compat::fcpReadOnly(0));
        CHECK(!compat::fcpReadOnly(1));   // 当前版本可写
        CHECK(compat::fcpReadOnly(2));    // 更高版本只读
        CHECK(compat::fcpReadOnly(99));
    }

    // T19: metadata.json format_version 落章
    {
        std::string out;
        json m;
        m["ts"] = 123;
        m["rotation"] = 90;
        m["user_future_thing"]["deep"]["keep"] = "me";
        CHECK(compat::stampFcpMetadataFormatVersion(m.dump(), out));
        json stamped = json::parse(out);
        CHECK(stamped["format_version"].get<int>() == compat::kFcpFormatVersion);
        CHECK(stamped["user_future_thing"] == m["user_future_thing"]); // 未知键保留
        CHECK(stamped["ts"].get<long long>() == 123);
        // 重复落章稳定
        std::string out2;
        CHECK(compat::stampFcpMetadataFormatVersion(out, out2));
        CHECK(json::parse(out2)["format_version"].get<int>() == compat::kFcpFormatVersion);
        // 损坏/空/非对象 → 原样透传返回 false
        CHECK(!compat::stampFcpMetadataFormatVersion("not json", out));
        CHECK(out == "not json");
        CHECK(!compat::stampFcpMetadataFormatVersion("", out));
        CHECK(out.empty());
        CHECK(!compat::stampFcpMetadataFormatVersion("[1,2]", out));
        CHECK(out == "[1,2]");
    }

    // T20: 真实 fixture ZIP（python ZIP_STORED 生成）：mimetype 首位 + 版本 + 未知键
    {
        struct { const char *file; int wantVer; bool wantRO; } cases[] = {
            {"fcp_v0.fcc", 1, false},      // 历史无属性 → v1 可写
            {"fcp_v1.fcc", 1, false},
            {"fcp_future.fcc", 99, true},  // 未知更高版本 → 只读
        };
        for (auto &c : cases) {
            std::string bytes;
            CHECK(readFileStr(g_fixDir / c.file, bytes));
            std::vector<ZipEntryMini> entries;
            CHECK(readStoredZip(bytes, entries));
            CHECK(!entries.empty() && entries[0].name == "mimetype"); // 必须首位
            CHECK(entries[0].data == "image/x-fcp");
            bool hasStack = false, hasMeta = false;
            for (auto &e : entries) {
                if (e.name == "stack.xml") {
                    hasStack = true;
                    int v = compat::stackXmlFccVersion(e.data);
                    CHECK_EQ_I(v, c.wantVer);
                    CHECK(compat::fcpReadOnly(v) == c.wantRO);
                } else if (e.name == "metadata.json") {
                    hasMeta = true;
                    json m = json::parse(e.data, nullptr, false);
                    CHECK(!m.is_discarded());
                    if (!m.is_discarded())
                        CHECK(m.contains("user_future_thing")); // 未知键在 fixture 中
                }
            }
            CHECK(hasStack);
            CHECK(hasMeta);
        }
    }
}

// =====================================================================================
// D. Lua API 版本声明
// =====================================================================================
static void testLuaApiDecl() {
    banner("lua api decl (-- fcc-api:)");

    using compat::LuaApiDecl;
    // T21: 无声明
    {
        LuaApiDecl d = compat::parseLuaApiDecl("-- just a comment\nlocal M = {}\n");
        CHECK(!d.has && !d.malformed);
        d = compat::parseLuaApiDecl("local M = {}\n-- fcc-api: >=5\n");
        CHECK(!d.has); // 代码行之后的声明不生效（仅头部注释区）
    }
    // T22: >=N
    {
        LuaApiDecl d = compat::parseLuaApiDecl("-- fcc-api: >=1\nlocal M = {}\n");
        CHECK(d.has && !d.malformed);
        CHECK_EQ_I(d.minVer, 1);
        CHECK_EQ_I(d.maxVer, 0); // 无上限
        d = compat::parseLuaApiDecl("-- fcc-api: >=2\nlocal M = {}\n");
        CHECK(d.has);
        CHECK_EQ_I(d.minVer, 2);
    }
    // T23: 区间 >=N <=M
    {
        LuaApiDecl d = compat::parseLuaApiDecl("-- fcc-api: >=1 <=3\nlocal x = 1\n");
        CHECK(d.has && !d.malformed);
        CHECK_EQ_I(d.minVer, 1);
        CHECK_EQ_I(d.maxVer, 3);
    }
    // T24: 只有 <=M
    {
        LuaApiDecl d = compat::parseLuaApiDecl("-- fcc-api: <=2\nlocal x = 1\n");
        CHECK(d.has && !d.malformed);
        CHECK_EQ_I(d.minVer, 0);
        CHECK_EQ_I(d.maxVer, 2);
    }
    // T25: 多行头部注释区（声明前有其他注释与空行）
    {
        std::string head =
            "-- =========================================\n"
            "-- my script header\n"
            "\n"
            "-- fcc-api: >=1 <=5\n"
            "-- more notes\n"
            "local M = {}\n";
        LuaApiDecl d = compat::parseLuaApiDecl(head);
        CHECK(d.has && !d.malformed);
        CHECK_EQ_I(d.minVer, 1);
        CHECK_EQ_I(d.maxVer, 5);
    }
    // T26: 损坏声明（数字无法解析）
    {
        LuaApiDecl d = compat::parseLuaApiDecl("-- fcc-api: >=abc\nlocal x = 1\n");
        CHECK(d.has && d.malformed);
        CHECK(compat::luaApiSatisfied(d, 1)); // malformed 放行（宿主日志告警后加载）
    }
    // T27: 宿主版本判定矩阵
    {
        LuaApiDecl d = compat::parseLuaApiDecl("-- fcc-api: >=2\n");
        CHECK(!compat::luaApiSatisfied(d, 1)); // 宿主过旧 → 跳过
        CHECK(compat::luaApiSatisfied(d, 2));
        CHECK(compat::luaApiSatisfied(d, 3));
        LuaApiDecl rng = compat::parseLuaApiDecl("-- fcc-api: >=2 <=3\n");
        CHECK(!compat::luaApiSatisfied(rng, 1));
        CHECK(compat::luaApiSatisfied(rng, 2));
        CHECK(compat::luaApiSatisfied(rng, 3));
        CHECK(!compat::luaApiSatisfied(rng, 4)); // 宿主过新 → 也跳过
        LuaApiDecl none{};
        CHECK(compat::luaApiSatisfied(none, 999)); // 未声明恒满足
    }
    // T28: 常量契约（与 docs/lua-api.md 同步维护）
    {
        CHECK_EQ_I(compat::kLuaApiVersion, 3);   // v3 #2400: i18n语种注册API族(add_language/load_language_file/languages/set_language)
        CHECK_EQ_I(compat::kConfigVersion, 1);
        CHECK_EQ_I(compat::kImageMetaVersion, 1);
        CHECK_EQ_I(compat::kFcpFormatVersion, 1);
    }
}

// =====================================================================================
// E. lastConfigVersion 状态（Env compat.configVersion 数据源）
// =====================================================================================
static void testLastConfigVersion() {
    banner("state");
    json j = json::object();
    j["config_version"] = 1;
    CHECK_EQ_I(compat::migrateConfigJson(j), 1);
    CHECK_EQ_I(compat::lastConfigVersion(), 1);
}

int main() {
    // 定位 fixtures：可执行文件位于 build_pay_tests\，仓库根 = 上两级
    fs::path repoRoot = fs::path(__FILE__).parent_path().parent_path().parent_path();
    g_fixDir = repoRoot / "tests" / "compat" / "fixtures";
    g_workDir = repoRoot / "build_pay_tests" / "compat_work";
    std::error_code ec;
    fs::create_directories(g_workDir, ec);
    if (!fs::exists(g_fixDir)) {
        printf("[FATAL] fixtures not found: %s\n", g_fixDir.string().c_str());
        return 1;
    }

    testConfigChain();
    testImageMeta();
    testFcpVersion();
    testLuaApiDecl();
    testLastConfigVersion();

    printf("\ncompat tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
