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
#include "../../src/fcp_str.h"    // P5(#2859): FCP纯字符串编解码(实现在compat.cpp)
#include "../../src/image_meta.h" // P7读收口: migrateJsonString(实现在compat.cpp)
#include "../../src/svg_geom.h"   // (#3037) CR→SVG贝塞尔精确转换(独立纯数学TU, 同批编译直测)

using json = nlohmann::json;
namespace fs = std::filesystem;
namespace fcps = fcp;   // F组调用短别名（fcps::FcpVectorStyle/编解码在namespace fcp）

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
        CHECK_EQ_I(r, 2);
        CHECK(j.contains("config_version") && j["config_version"].get<int>() == 2);
        CHECK(j.contains("update") && j["update"].contains("remind_enabled") &&
              j["update"]["remind_enabled"].get<bool>() == true);
        // v2(#3550): auto_enabled 经 v0→v1 补 false 再经 v1→v2 迁为 true（静默后台自动更新）
        CHECK(j["update"].contains("auto_enabled") &&
              j["update"]["auto_enabled"].get<bool>() == true);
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
        CHECK_EQ_I(r2, 2);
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
    // T4: 损坏版本号容错（负数/字符串/浮点 → 按 v0 迁移修复，落章 v2）
    {
        json j = loadJsonFixture("fcc_json_v0.json");
        j["config_version"] = -5;
        int r = compat::migrateConfigJson(j);
        CHECK_EQ_I(r, 2);
        CHECK(j["config_version"].get<int>() == 2);

        json j2 = loadJsonFixture("fcc_json_v0.json");
        j2["config_version"] = "one";
        CHECK_EQ_I(compat::migrateConfigJson(j2), 2);
        CHECK(j2["config_version"].get<int>() == 2);

        json j3 = loadJsonFixture("fcc_json_v0.json");
        j3["config_version"] = 1.5; // 浮点非整数
        CHECK_EQ_I(compat::migrateConfigJson(j3), 2);
    }

    // T5: 用户已自定义 update 子键 → 只补缺失键，不覆盖
    //     （auto_enabled 例外：v1→v2 迁移 #3550 把 false 迁为 true — 旧默认值）
    {
        json j = json::object();
        j["update"]["remind_enabled"] = false;   // 用户自定义
        int r = compat::migrateConfigJson(j);
        CHECK_EQ_I(r, 2);
        CHECK(j["update"]["remind_enabled"].get<bool>() == false);      // 保留
        CHECK(j["update"]["auto_enabled"].get<bool>() == true);         // v0→v1 补 false → v1→v2 迁 true
        CHECK(j["update"]["last_check"].get<long long>() == 0);         // 补默认
    }

    // T5b: v1→v2 迁移矩阵（#3550）：false→true；已是 true 不动；非布尔不动；
    //      update 非对象不动；remind_enabled 不受影响
    {
        json j = json::object();
        j["config_version"] = 1;
        j["update"]["auto_enabled"] = false;
        j["update"]["remind_enabled"] = false;
        CHECK_EQ_I(compat::migrateConfigJson(j), 2);
        CHECK(j["update"]["auto_enabled"].get<bool>() == true);
        CHECK(j["update"]["remind_enabled"].get<bool>() == false);
        CHECK_EQ_I(compat::migrateConfigJson(j), 2);  // 幂等
        CHECK(j["update"]["auto_enabled"].get<bool>() == true);

        json j2 = json::object();
        j2["config_version"] = 1;
        j2["update"]["auto_enabled"] = "weird";
        CHECK_EQ_I(compat::migrateConfigJson(j2), 2);
        CHECK(j2["update"]["auto_enabled"].get<std::string>() == "weird");

        json j3 = json::object();
        j3["config_version"] = 1;
        j3["update"] = "oops";
        CHECK_EQ_I(compat::migrateConfigJson(j3), 2);
        CHECK(j3["update"].get<std::string>() == "oops");
    }
    // T6: update 为非对象（用户误改）→ 不删不覆盖，仅落 config_version
    {
        json j = json::object();
        j["update"] = "oops";
        std::string before = j["update"].dump();
        int r = compat::migrateConfigJson(j);
        CHECK_EQ_I(r, 2);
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
        CHECK(!compat::fcpReadOnly(1));   // 当前明文版本可写
        CHECK(!compat::fcpReadOnly(2));   // (#3038) v2=加密档, 本版可读写
        CHECK(compat::fcpReadOnly(3));    // 更高版本只读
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
        CHECK_EQ_I(compat::kConfigVersion, 2);   // v2 #3550: update.auto_enabled 静默后台自动更新迁移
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
    CHECK_EQ_I(compat::migrateConfigJson(j), 2);   // v1 → v2 链
    CHECK_EQ_I(compat::lastConfigVersion(), 2);
}

// =====================================================================================
// F. FCP 纯字符串编解码（#2859 P5 — 自 fcp_format.cpp 迁入 compat.cpp 后直测）
//    A2: 样式token内嵌fcc_curves(配对依赖消除), 旧版解析器零破坏
// =====================================================================================
static void testFcpStrCodecs() {
    banner("fcp str codecs (vstyle token / curves)");

    // T29: token编解码roundtrip — 自定义样式(全字段非默认)无损往返
    {
        fcps::FcpVectorStyle st;
        st.size = 55.5f; st.hardness = 0.25f; st.opacity = 0.75f;
        st.shape = 2; st.fill = 1;
        st.line[0] = 12; st.line[1] = 34; st.line[2] = 56; st.line[3] = 78;
        st.c1[0] = 200; st.c1[1] = 100; st.c1[2] = 50; st.c1[3] = 25;
        st.c2[0] = 1; st.c2[1] = 2; st.c2[2] = 3; st.c2[3] = 4;
        st.p[0] = 0.1f; st.p[1] = 0.2f; st.p[2] = 0.8f; st.p[3] = 0.9f;
        st.mode = 2;
        std::string tok = fcps::encodeVStyleToken(st);
        // 转义安全契约: token内无逗号无分号(旧版曲线解析器视非点token跳过)
        CHECK(tok.find(',') == std::string::npos);
        CHECK(tok.find(';') == std::string::npos);
        CHECK(tok.size() >= 2 && tok[0] == 'S');
        fcps::FcpVectorStyle back;
        CHECK(fcps::decodeVStyleToken(tok, back));
        CHECK(back.size == st.size && back.hardness == st.hardness &&
              back.opacity == st.opacity);
        CHECK(back.shape == st.shape && back.fill == st.fill && back.mode == st.mode);
        CHECK(memcmp(back.line, st.line, 4) == 0 &&
              memcmp(back.c1, st.c1, 4) == 0 && memcmp(back.c2, st.c2, 4) == 0);
        for (int i = 0; i < 4; i++) CHECK(back.p[i] == st.p[i]);
    }

    // T30: token解码失败矩阵 — 空串/单S/非S前缀(垃圾体=宽松解析出1条默认值,
    //      与parseFccVStyleAttr字段级容错口径一致, 调用方拿默认样式无害)
    {
        fcps::FcpVectorStyle st;
        CHECK(!fcps::decodeVStyleToken("", st));
        CHECK(!fcps::decodeVStyleToken("S", st));
        CHECK(!fcps::decodeVStyleToken("X123", st));
        fcps::FcpVectorStyle junk;
        CHECK(fcps::decodeVStyleToken("S垃圾内容", junk));   // 宽松: 1条+字段默认
        CHECK(junk.size == 0.f);                       // atof("垃圾内容")=0
    }

    // T31: parseFccCurvesAttr + token — 锚点提取不受token影响(旧版口径),
    //      token按曲线捕获对齐
    {
        fcps::FcpVectorStyle st;
        st.size = 42.f; st.hardness = 0.5f;
        std::string tok = fcps::encodeVStyleToken(st);
        // 两条曲线: 第二条带R:前缀+尾随token
        std::string curves = "0.1,0.2;0.3,0.4;0.5,0.6" + std::string("|R:") +
                             "0.7,0.8;0.9,1.0;1.1,1.2;" + tok;
        std::vector<std::vector<std::pair<float,float>>> a1, a2;
        std::vector<char> r1, i1, o1, r2, i2, o2;
        std::vector<std::string> t1;
        fcps::parseFccCurvesAttr(curves, a1, r1, i1, &o1, &t1);
        // 无token出口(旧调用方式)解析同一串 → 锚点口径一致(旧版读者行为)
        fcps::parseFccCurvesAttr(curves, a2, r2, i2, &o2);
        CHECK_EQ_I((int)a1.size(), 2);
        CHECK(a1.size() == a2.size());
        if (a1.size() == a2.size()) {
            for (size_t k = 0; k < a1.size(); k++) {
                CHECK(a1[k].size() == a2[k].size());
                for (size_t m = 0; m < a1[k].size() && m < a2[k].size(); m++)
                    CHECK(a1[k][m].first == a2[k][m].first &&
                          a1[k][m].second == a2[k][m].second);
            }
        }
        CHECK_EQ_I(r1[1], 1);   // 第二条R:前缀生效
        // token对齐: 第一条无, 第二条有且可解码
        CHECK_EQ_I((int)t1.size(), 2);
        if (t1.size() == 2) {
            CHECK(t1[0].empty());
            fcps::FcpVectorStyle dec;
            CHECK(fcps::decodeVStyleToken(t1[1], dec));
            CHECK(dec.size == st.size && dec.hardness == st.hardness);
        }
    }

    // T32: 无效曲线(锚点不足)被丢弃 → 其token同步丢弃保持对齐
    {
        fcps::FcpVectorStyle st;
        std::string tok = fcps::encodeVStyleToken(st);
        // 第1条仅1点(闭合需≥3)→丢弃; 第2条3点有效
        std::string curves = "0.1,0.2;" + tok + "|0.3,0.4;0.5,0.6;0.7,0.8";
        std::vector<std::vector<std::pair<float,float>>> a;
        std::vector<char> r, i, o;
        std::vector<std::string> t;
        fcps::parseFccCurvesAttr(curves, a, r, i, &o, &t);
        CHECK_EQ_I((int)a.size(), 1);
        CHECK_EQ_I((int)t.size(), 1);
        if (!t.empty()) CHECK(t[0].empty());   // 第1条token随曲线丢弃, 第2条无token
    }

    // T33: formatFccVStyle/parseFccVStyleAttr 基础口径(位置配对/缺项默认)
    {
        fcps::FcpVectorStyle st;
        st.size = 30.f; st.hardness = 0.9f; st.mode = 1;
        std::string two = fcps::formatFccVStyle(st) + "|" + fcps::formatFccVStyle(fcps::FcpVectorStyle{});
        std::vector<fcps::FcpVectorStyle> v;
        fcps::parseFccVStyleAttr(two, v);
        CHECK_EQ_I((int)v.size(), 2);
        if (v.size() == 2) {
            CHECK(v[0].size == 30.f && v[0].mode == 1);
            CHECK(v[1].size == fcps::FcpVectorStyle{}.size);   // 缺省默认
        }
        // 缺项串(截断): 前3字段
        std::vector<fcps::FcpVectorStyle> v2;
        fcps::parseFccVStyleAttr("10.0;0.5;1.0", v2);
        CHECK_EQ_I((int)v2.size(), 1);
        if (!v2.empty()) {
            CHECK(v2[0].size == 10.f && v2[0].hardness == 0.5f);
            CHECK(v2[0].line[0] == fcps::FcpVectorStyle{}.line[0]);   // 其余默认
        }
        // 空串/空段
        std::vector<fcps::FcpVectorStyle> v3;
        fcps::parseFccVStyleAttr("", v3);
        CHECK(v3.empty());
    }

    // T34: manifest版本常量契约(写侧serializeManifest使用, 读端守卫比对)
    {
        CHECK_EQ_I(compat::kFcpManifestVersion, 1);
    }

    // T34a: (#3037 #15372) SVG语义旁路 roundtrip — 多stop渐变/焦点/dash/cap/join
    //       /spread/paintOrder/sibling 无损往返; token转义契约(全非负无','';')
    {
        fcps::FcpVectorStyle st;
        st.size = 3.f; st.svg = 1; st.sibling = 1;
        st.fillRule = 1; st.cap = 2; st.join = 0; st.miter = 7.5f;
        st.paintOrder = 5; st.spread = 2;
        st.fx = -3.25f; st.fy = 1.5f;
        st.nstops = 3;
        st.stopPos[0] = 0.f; st.stopPos[1] = 0.45f; st.stopPos[2] = 1.f;
        st.stopCol[0] = 0x10; st.stopCol[1] = 0x20; st.stopCol[2] = 0x30; st.stopCol[3] = 0xFF;
        st.stopCol[4] = 0x11; st.stopCol[5] = 0x22; st.stopCol[6] = 0x33; st.stopCol[7] = 0x80;
        st.stopCol[8] = 0x44; st.stopCol[9] = 0x55; st.stopCol[10] = 0x66; st.stopCol[11] = 0xFF;
        st.snstops = 2;
        st.sstopPos[0] = 0.2f; st.sstopPos[1] = 0.8f;
        st.sstopCol[0] = 0xAA; st.sstopCol[1] = 0xBB; st.sstopCol[2] = 0xCC; st.sstopCol[3] = 0xDD;
        st.sstopCol[4] = 0xEE; st.sstopCol[5] = 0x01; st.sstopCol[6] = 0x02; st.sstopCol[7] = 0x03;
        st.sgx[0] = 0.1f; st.sgx[1] = 0.2f; st.sgx[2] = 0.8f; st.sgx[3] = 0.9f; st.smode = 1;
        st.dashCount = 3; st.dash[0] = 5.f; st.dash[1] = 2.f; st.dash[2] = 1.f; st.dashOff = 0.75f;
        std::string tok = fcps::encodeVStyleToken(st);
        CHECK(tok.find(',') == std::string::npos);
        CHECK(tok.find(';') == std::string::npos);
        fcps::FcpVectorStyle back;
        CHECK(fcps::decodeVStyleToken(tok, back));
        CHECK(back.svg == 1 && back.sibling == 1);
        CHECK(back.fillRule == 1 && back.cap == 2 && back.join == 0);
        CHECK(back.miter == 7.5f && back.paintOrder == 5 && back.spread == 2);
        CHECK(back.fx == st.fx && back.fy == st.fy);
        CHECK_EQ_I(back.nstops, 3);
        CHECK(back.stopPos[1] == 0.45f);
        CHECK(back.stopCol[0] == 0x10 && back.stopCol[3] == 0xFF &&
              back.stopCol[7] == 0x80 && back.stopCol[11] == 0xFF);
        CHECK_EQ_I(back.snstops, 2);
        CHECK(back.sstopPos[0] == 0.2f && back.sstopCol[0] == 0xAA && back.sstopCol[7] == 0x03);
        CHECK(back.smode == 1 && back.sgx[0] == 0.1f && back.sgx[3] == 0.9f);
        CHECK_EQ_I(back.dashCount, 3);
        CHECK(back.dash[0] == 5.f && back.dash[1] == 2.f && back.dashOff == 0.75f);
        // 非SVG样式默认态: svg段不输出 → 解码回全默认(svg=0)
        fcps::FcpVectorStyle plain; plain.size = 9.f;
        std::string ptok = fcps::encodeVStyleToken(plain);
        fcps::FcpVectorStyle pback;
        CHECK(fcps::decodeVStyleToken(ptok, pback));
        CHECK(pback.svg == 0 && pback.nstops == 0 && pback.dashCount == 0);
        CHECK(pback.fx <= -1e29f);   // 无焦点哨兵保持
    }

    // T34b: (#3037) D token(SVG元素原文) 百分编码往返 + curves串集成(锚点对齐)
    {
        std::string xml = "<path d=\"M0 0L1 1Z\" fill=\"#f00;|%\" style=\"a\r\nb\"/>";
        std::string tok = fcps::encodeSvgSrcToken(xml);
        CHECK(tok.size() > 1 && tok[0] == 'D');
        CHECK(tok.find(';') == std::string::npos && tok.find('|') == std::string::npos);
        std::string back;
        CHECK(fcps::decodeSvgSrcToken(tok, back));
        CHECK(back == xml);
        CHECK(!fcps::decodeSvgSrcToken("", back));
        CHECK(!fcps::decodeSvgSrcToken("S123", back));   // 前缀必须是D/T
        // (#3037 #15385) 'T' 文档级前token(独立SMIL动画载荷): 编码/解码往返
        std::string animRaw = "<animate attributeName=\"fill\" values=\"#f00;#0f0\" dur=\"2s\"/>";
        std::string ttok = fcps::encodeSvgSrcToken(animRaw, 'T');
        CHECK(ttok.size() > 2 && ttok[0] == 'T');
        CHECK(fcps::decodeSvgSrcToken(ttok, back) && back == animRaw);
        // curves串: 曲线1带 S+D token → 锚点提取不受影响, 两token按位捕获
        std::string curves = "0.1,0.2;0.3,0.4;0.5,0.6;" + tok + "|0.7,0.8;0.9,1.0;1.1,1.2";
        std::vector<std::vector<std::pair<float,float>>> a;
        std::vector<char> r, i, o;
        std::vector<std::string> ts, ds;
        fcps::parseFccCurvesAttr(curves, a, r, i, &o, &ts, nullptr, &ds);
        CHECK_EQ_I((int)a.size(), 2);
        CHECK_EQ_I((int)a[0].size(), 3);   // D token不产生锚点
        if (ds.size() == 2) {
            std::string dec;
            CHECK(!ds[0].empty() && fcps::decodeSvgSrcToken(ds[0], dec) && dec == xml);
            CHECK(ds[1].empty());
        }
    }

    // T34c: (#3037) svg_geom — centripetal CR→三次贝塞尔精确转换(与curve.cpp
    //       采样口径逐位等价): 闭合/开放/尖角重复锚点偏差=0(float容差); path生成。
    {
        std::vector<svggeom::DPt> closedPts = { {0,0}, {1,0.3}, {2,0}, {2.5,1}, {1.2,2}, {-0.4,1} };
        CHECK(svggeom::selfTestMaxDeviation(closedPts, true) < 1e-12);
        std::vector<svggeom::DPt> openPts = { {0,0}, {0.5,1}, {1.5,0.2}, {3,1.5} };
        CHECK(svggeom::selfTestMaxDeviation(openPts, false) < 1e-12);
        std::vector<svggeom::DPt> corner = { {0,0}, {1,0}, {1,0}, {2,1} };   // 尖角重复锚点结构
        CHECK(svggeom::selfTestMaxDeviation(corner, false) < 1e-12);
        std::string d = svggeom::crAnchorsToSvgPath(openPts, false, 100.0, 2);
        CHECK(!d.empty() && d[0] == 'M' && d.find('C') != std::string::npos);
        std::string dc = svggeom::crAnchorsToSvgPath(closedPts, true, 100.0, 2);
        CHECK(dc.size() > 2 && dc.back() == 'Z');
    }
}

// =====================================================================================
// G. image_meta::migrateJsonString — P7 读收口(内嵌元数据 APP2/tEXt 迁移)
// =====================================================================================
static void testMigrateJsonString() {
    banner("image_meta::migrateJsonString");

    // T35: v0(无meta_version)→落章dump; v1→原样返回(未变零序列化)
    {
        json j = loadJsonFixture("meta_v0.json");
        std::string raw = j.dump();
        std::string out = image_meta::migrateJsonString(raw);
        json parsed = json::parse(out);
        CHECK(parsed.contains("meta_version") &&
              parsed["meta_version"].get<int>() == 1);
        CHECK(parsed.contains("user_future_thing"));   // 未知键保留
        // v1 → 原样(字节一致, 未变不重dump)
        json j1 = loadJsonFixture("meta_v1.json");
        std::string raw1 = j1.dump();
        std::string out1 = image_meta::migrateJsonString(raw1);
        CHECK(out1 == raw1);
    }

    // T36: 空壳/损坏/非对象/未来版本 — 原样返回
    {
        CHECK(image_meta::migrateJsonString("").empty());
        CHECK(image_meta::migrateJsonString("{}") == "{}");   // 空壳短路(调用方空判断语义不变)
        CHECK(image_meta::migrateJsonString("not json") == "not json");
        CHECK(image_meta::migrateJsonString("[1,2,3]") == "[1,2,3]");
        json j = json::object();
        j["meta_version"] = 9;   // 未来版本: 不降级不破坏
        std::string raw = j.dump();
        CHECK(image_meta::migrateJsonString(raw) == raw);
    }
}

// =====================================================================================
// H. (#3046) fcc_offX/fcc_offY 图层offset偏移属性编解码 — 往返/边界/层组合
// 数据载体=stack.xml图层属性(像素,默认0/0); 写读共用compat实现(全链路零分歧)。
// =====================================================================================
static void testFccOffAttrs() {
    banner("fcc offset attrs (#3046)");

    // T37: 基础往返 — 双0=空串(未偏移工程字节兼容); 非零/负值; %.9g小数无损
    {
        CHECK(compat::formatFccOffAttrs(0.f, 0.f).empty());
        std::string s1 = compat::formatFccOffAttrs(100.f, -50.f);
        float x = 0, y = 0;
        CHECK(compat::parseFccOffAttrs(s1, x, y));
        CHECK(x == 100.f && y == -50.f);
        std::string s2 = compat::formatFccOffAttrs(0.5f, 0.f);
        float x2 = -1, y2 = -2;
        CHECK(compat::parseFccOffAttrs(s2, x2, y2));
        CHECK(x2 == 0.5f && y2 == 0.f);
        std::string s3 = compat::formatFccOffAttrs(123.456789f, 2048.25f);
        float x3 = 0, y3 = 0;
        CHECK(compat::parseFccOffAttrs(s3, x3, y3));
        CHECK(x3 == 123.456789f && y3 == 2048.25f);
    }

    // T38: 完整layer标签往返 — 普通层/页面图层/帧图层/嵌套组(页+帧双归属)/摆放并存
    // (组offset=组行递归全选成员上delta累积; 属性层面=每层独立fcc_off, 往返一致)
    {
        auto roundtrip = [](const std::string& tag, float ox, float oy) {
            std::string full = tag + compat::formatFccOffAttrs(ox, oy) + "/>";
            float x = 0, y = 0;
            CHECK(compat::parseFccOffAttrs(full, x, y));
            CHECK(x == ox && y == oy);
        };
        roundtrip("<layer src=\"data/layer0.avif\" name=\"tile\" fcc_type=\"normal\" opacity=\"1.00\" x=\"0\" y=\"0\"",
                  100.f, 200.f);
        roundtrip("<layer src=\"data/layer1.avif\" name=\"P1 bg\" fcc_type=\"normal\" fcc_page=\"0\" x=\"0\" y=\"0\"",
                  512.f, 0.f);
        roundtrip("<layer src=\"data/anim.webp\" name=\"frame\" fcc_type=\"normal\" fcc_anim_frame=\"1\" fcc_anim_idx=\"2\" fcc_frame_dur=\"100\" x=\"0\" y=\"0\"",
                  -64.f, 38.f);
        roundtrip("<layer src=\"data/layer2.avif\" name=\"P1 f0\" fcc_page=\"0\" fcc_anim_idx=\"0\" x=\"10\" y=\"10\"",
                  0.5f, -0.5f);
        roundtrip("<layer src=\"data/layer3.avif\" name=\"placed\" opacity=\"0.50\" x=\"-30\" y=\"77\"",
                  1000.f, 2000.f);
    }

    // T39: 边界安全 — 前缀名不误命中; 双缺失=入参不动+false; 损坏值容错(atof口径)
    {
        float x = 5.f, y = 6.f;
        CHECK(!compat::parseFccOffAttrs("<layer xffcc_offX=\"9\" name=\"t\"/>", x, y));
        CHECK(x == 5.f && y == 6.f);
        CHECK(!compat::parseFccOffAttrs("<layer name=\"plain\" x=\"0\" y=\"0\"/>", x, y));
        CHECK(x == 5.f && y == 6.f);
        CHECK(compat::parseFccOffAttrs("<layer fcc_offX=\"abc\" fcc_offY=\"12.5\"/>", x, y));
        CHECK(x == 0.f && y == 12.5f);
    }

    // T40: 属性串规范 — 名称/引号/成对写; %.9g无多余尾零
    {
        CHECK(compat::formatFccOffAttrs(100.f, -50.f) == " fcc_offX=\"100\" fcc_offY=\"-50\"");
        CHECK(compat::formatFccOffAttrs(0.5f, 0.f) == " fcc_offX=\"0.5\" fcc_offY=\"0\"");
    }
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
    testFcpStrCodecs();
    testMigrateJsonString();
    testFccOffAttrs();

    printf("\ncompat tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
