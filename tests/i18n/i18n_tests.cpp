// ============================================================================
// tests/i18n — i18n 运行期语种注册单元测试 (#2400)
// 模式同 tests/compat: 独立 main, 不引 gtest, 不接 CMake 主目标。
// stub log/fpk 符号, 只链 src/i18n.cpp; 工作产物全部位于 build_pay_tests\
// i18n_work\; 不触碰任何真实配置/用户数据。
//
// 守门重点:
//   T3 — 运行期注册键不被官方 res/i18n json 懒加载覆盖(恢复#2233前优先级;
//        #2400检查阶段实测曾反转: lua先注册→首查json赢)
//   T4 — 非官方(插件/lua注册)语种不读res/i18n文件
//   T5 — loadLanguageFile任意路径json(单语种/languages包装/dumpAll三形态)
//   T6 — language.json(load)用户自定义覆盖仍有效
//   T7 — 运行期注册 vs 查询并发冒烟(锁覆盖)
// ============================================================================
#include "i18n.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

// ---- stubs (log/fpk: i18n.cpp 引用符号) ------------------------------------
void dbgPrint(const char *fmt, ...) { va_list ap; va_start(ap, fmt); va_end(ap); }
void dbgPrintLevel(int level, const char *fmt, ...) { va_list ap; va_start(ap, fmt); (void)level; va_end(ap); }
namespace fpk {
bool vfsDirExists(const std::string &path) { (void)path; return false; }
bool vfsRead(const std::string &path, std::vector<uint8_t> &out) { (void)path; (void)out; return false; }
bool dirExists(const std::string &path) { (void)path; return false; } // initDefaults兜底探测
} // namespace fpk

// ---- harness ---------------------------------------------------------------
static int g_pass = 0, g_fail = 0;
#define CHECK(cond)                                                            \
    do {                                                                       \
        if (cond) g_pass++;                                                    \
        else { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)
static void checkStr(const char *what, const std::string &got, const std::string &want) {
    if (got == want) g_pass++;
    else { g_fail++; printf("FAIL %s: got=\"%s\" want=\"%s\"\n", what, got.c_str(), want.c_str()); }
}
static void banner(const char *t) { printf("-- %s\n", t); }

namespace fs = std::filesystem;

static std::string workDir() { return "build_pay_tests/i18n_work"; }

static bool writeFile(const std::string &path, const std::string &content) {
    std::error_code ec;
    fs::create_directories(fs::path(workDir()), ec);
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs << content;
    return ofs.good();
}

static bool listHas(I18n &i, const std::string &code, const std::string &name) {
    for (auto &p : i.availableLanguages())
        if (p.first == code && p.second == name) return true;
    return false;
}

int main() {
    // 定位校验: 懒加载须能找到仓库 res/i18n(单测exe在build_pay_tests下,
    // initDefaults向上≤4级探测) — 找不到则T3无法守门, 直接判失败。
    I18n &i = I18n::instance();
    i.init();

    banner("T0 res/i18n 官方json可用性(懒加载前提)");
    {
        // 官方json键(不在runtimeKeys) → 懒加载生效返回json值
        checkStr("T0 en_US official", i.trIn("en_US", "\xe5\xa4\x8d\xe5\x88\xb6\xe6\x96\x87\xe4\xbb\xb6"),
                 "Copy File"); // res/i18n/en_US.json: 复制文件
    }

    banner("T3 运行期注册优先于官方json懒加载(#2400修复守门)");
    {
        // 先注册(懒加载已发生在T0 → 此处验证"已注册键不被后续路径覆盖"),
        // 再用未查询过的官方语言验证"注册→首次查询→运行期赢":
        const char *key = "\xe5\xa4\x8d\xe5\x88\xb6\xe6\x96\x87\xe4\xbb\xb6"; // 复制文件(在ja_JP.json)
        i.setTranslation("ja_JP", key, "RUNTIME-WINS-JA");
        checkStr("T3 runtime wins over lazy json", i.trIn("ja_JP", key), "RUNTIME-WINS-JA");
        // 对照组: 同语言未运行期注册的json键 → json值
        checkStr("T3 control non-runtime key", i.trIn("ja_JP", "\u8bbe\u7f6e"), "\u8a2d\u5b9a"); // 設定
    }

    banner("T4 非官方语种注册+不读文件");
    {
        i.addLanguage("xx_XX", "TestLang");
        CHECK(listHas(i, "xx_XX", "TestLang"));
        i.setTranslation("xx_XX", "probe_key", "HELLO-XX");
        checkStr("T4 runtime lang query", i.trIn("xx_XX", "probe_key"), "HELLO-XX");
        checkStr("T4 unknown key fallback", i.trIn("xx_XX", "no_such_key_xyz"), "no_such_key_xyz");
    }

    banner("T2 setTranslation 新code自动入可选列表");
    {
        i.setTranslation("yy_ZZ", "k1", "V1");
        checkStr("T2 query", i.trIn("yy_ZZ", "k1"), "V1");
        CHECK(listHas(i, "yy_ZZ", "")); // name空→UI显示code(条目存空name)
    }

    banner("T5 loadLanguageFile 任意路径三形态");
    {
        std::string p1 = workDir() + "/lang_single.json";
        std::string p2 = workDir() + "/lang_wrapper.json";
        std::string p3 = workDir() + "/lang_dumpall.json";
        CHECK(writeFile(p1, "{\"name\":\"TestZh2\",\"translations\":{\"hello\":\"NiHao\"}}"));
        CHECK(i.loadLanguageFile(p1, "qq_QQ")); // 单语种形态需langCode
        checkStr("T5 single merged", i.trIn("qq_QQ", "hello"), "NiHao");
        CHECK(listHas(i, "qq_QQ", "TestZh2"));

        CHECK(writeFile(p2, "{\"languages\":{\"de_CUSTOM\":{\"name\":\"DeCustom\",\"translations\":{\"hello\":\"HalloC\"}}}}"));
        CHECK(i.loadLanguageFile(p2, "")); // wrapper形态全量合并
        checkStr("T5 wrapper merged", i.trIn("de_CUSTOM", "hello"), "HalloC");
        CHECK(listHas(i, "de_CUSTOM", "DeCustom"));

        CHECK(writeFile(p3, "{\"it_IT\":{\"name\":\"Italiano\",\"translations\":{\"hello\":\"Ciao\"}}}"));
        CHECK(i.loadLanguageFile(p3, "")); // dumpAll形态
        checkStr("T5 dumpall merged", i.trIn("it_IT", "hello"), "Ciao");
        CHECK(listHas(i, "it_IT", "Italiano"));

        CHECK(!i.loadLanguageFile(p1, "")); // 单语种无langCode → 失败
        CHECK(!i.loadLanguageFile("build_pay_tests/i18n_work/nope.json", "xx_XX"));
    }

    banner("T6 load(language.json) 用户自定义覆盖有效");
    {
        std::string pj = workDir() + "/language.json";
        CHECK(writeFile(pj, "{\"languages\":{\"en_US\":{\"name\":\"English\",\"translations\":{\"hello\":\"USER-OVERRIDE\"}}}}"));
        i.load(pj);
        checkStr("T6 user override", i.trIn("en_US", "hello"), "USER-OVERRIDE");
    }

    banner("T7 运行期注册 vs 查询并发冒烟");
    {
        std::thread w([&] {
            for (int n = 0; n < 2000; n++)
                i.setTranslation("cc_CC", "thr_key_" + std::to_string(n), "v" + std::to_string(n));
        });
        int ok = 0;
        for (int n = 0; n < 500; n++) {
            std::string v = i.trIn("cc_CC", "thr_key_1999");
            if (v.size()) ok++;
        }
        w.join();
        CHECK(ok >= 1); // 至少后期可见(不崩不死锁)
        checkStr("T7 final consistent", i.trIn("cc_CC", "thr_key_1999"), "v1999");
    }

    printf("i18n tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
