// =====================================================================================
// pay_tests.cpp — 付费体系 P1 单元测试（独立 main，不引 gtest；不接入 CMake 主目标）
// =====================================================================================
// 覆盖：
//   1. 密码学：SHA-256/HMAC-SHA256 官方向量、HKDF RFC 5869 官方向量、AES-GCM 往返+防篡改
//   2. HWID 稳定性：同机两次派生一致
//   3. 计费向量：0/1/29/30/31/182/365/366/730/1000 天 pCents/owe/封顶（两年不累计）
//   4. 月付/年付/结清/顶格 72 重置后 anchor/owe/inst/paidCents 状态断言
//   5. 三副本：R1 破坏→仲裁恢复同步；全毁→首装；counter 回滚→被拒
//   6. 删除事件：unl 写入后 daysUsed 停止增长（时钟注入）
//   7. 时钟回拨防护：days 只增不减；chFail 豁免（冲抵 90 天等值+提醒延迟）
//   8. 奖励冻结（D6）：冻结不增长，期满恢复追缴
//
// 编译运行：见 tests/pay/README.md（cl 命令行，产物 build_pay_tests/）。
// 测试使用独立注册表键与 build_pay_tests/ 下文件，绝不触碰真实 Software\FlowSeeSee。
// =====================================================================================
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

// 付费源码位置：开发期明文直编 src/pay/（上线前才
// seal 加密，FCC_PAY_SEAL 开关见 CMakeLists.txt）；
// secrets/plaintext/ 保留为 seal 用明文主档。测试直编 src/pay 明文
// （-DPAY_TESTS 暴露钩子，交付版不含）。
// pay_ui.cpp 以 -DPAY_UI_CORE_ONLY 编入（纯逻辑；ImGui/Env/i18n 段被裁掉）。
// 密封后 src/pay 明文不存在，头文件经 include 路径解析：
// 开发模式 /Isrc\pay，secrets 模式 /Isecrets\plaintext（README 配方）
#include "pay_core.h"
#include "pay_crypto.h"
#include "pay_site.h"
#include "pay_state_fmt.h"
#include "pay_ui.h"
#include "pay_channel.h"
#include "../../src/fcc_version.h"

const char g_fcc_version[] = "1.0.0-paytests";   // 非0首数字=正常计费态（#2332；T23 测免费态）
const char g_fcc_build_type[] = "Test";

// ---------------------------------------------------------------- 微型断言框架
static int g_pass = 0, g_fail = 0;
static void chk(bool ok, const char* expr, int line) {
    if (ok) { g_pass++; return; }
    g_fail++;
    printf("  [FAIL] line %d: %s\n", line, expr);
}
#define CHECK(cond) chk((cond) ? true : false, #cond, __LINE__)
#define CHECK_EQ_U64(a, b) do { \
    unsigned long long _va = (unsigned long long)(a), _vb = (unsigned long long)(b); \
    chk(_va == _vb, #a " == " #b, __LINE__); \
    if (_va != _vb) printf("        got=%llu want=%llu\n", _va, _vb); \
} while (0)

// ---------------------------------------------------------------- 测试常量
static const uint64_t kDay = 86400ULL * 10000000ULL;     // FILETIME 天
static const uint64_t kSec = 10000000ULL;
static const uint64_t kBase = 134116992000000000ULL;      // 2026-01-01 00:00:00 UTC
static uint64_t dayFT(unsigned d) { return kBase + (uint64_t)d * kDay; }
static uint64_t secFT(uint64_t base, unsigned s) { return base + (uint64_t)s * kSec; }

// 测试主密钥（仅测试用；生产密钥 P2 由 paycrypt 注入）
static const uint8_t kTestKey[32] = {
    0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
    0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00,
    0x0f, 0x1e, 0x2d, 0x3c, 0x4b, 0x5a, 0x69, 0x78,
    0x87, 0x96, 0xa5, 0xb4, 0xc3, 0xd2, 0xe1, 0xf0,
};

static const wchar_t* kTestRegKey = L"Software\\fcc_pay_tests";
static const wchar_t* kTestRegVal = L"pay";
static std::wstring g_r2Path, g_r3Path;

// ---------------------------------------------------------------- 注册表/文件原始读写（测试侧）
static bool testReadReg(std::vector<uint8_t>& out) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kTestRegKey, 0, KEY_READ, &k) != ERROR_SUCCESS)
        return false;
    DWORD type = 0, cb = 0;
    if (RegQueryValueExW(k, kTestRegVal, nullptr, &type, nullptr, &cb) != ERROR_SUCCESS ||
        type != REG_BINARY) { RegCloseKey(k); return false; }
    out.resize(cb);
    bool ok = RegQueryValueExW(k, kTestRegVal, nullptr, nullptr, out.data(), &cb) == ERROR_SUCCESS;
    RegCloseKey(k);
    return ok;
}

static bool testWriteReg(const std::vector<uint8_t>& v) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kTestRegKey, 0, nullptr, 0, KEY_WRITE,
                        nullptr, &k, nullptr) != ERROR_SUCCESS)
        return false;
    LONG rc = RegSetValueExW(k, kTestRegVal, 0, REG_BINARY, v.data(), (DWORD)v.size());
    RegCloseKey(k);
    return rc == ERROR_SUCCESS;
}

static bool testReadFile(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    out.clear();
    uint8_t buf[8192];
    DWORD got = 0;
    while (ReadFile(f, buf, sizeof(buf), &got, nullptr) && got > 0)
        out.insert(out.end(), buf, buf + got);
    CloseHandle(f);
    return !out.empty();
}

// ---------------------------------------------------------------- 每测试统一开局
static void setup() {
    pay::setPathsForTest(kTestRegKey, kTestRegVal,
                         g_r2Path.c_str(), g_r3Path.c_str());
    pay::setMasterKeyForTest(kTestKey);
    pay::setClockForTest(kBase);
    pay::resetForTest();      // 删除测试键/文件 + 清内存态
    pay::setClockForTest(kBase);
}

// 模拟新进程启动（重读三副本）
static void relaunch(uint64_t now) {
    pay::setClockForTest(now);
    pay::reinitForTest();
    pay::init();
}

static void banner(const char* name) { printf("[%s]\n", name); }

// =====================================================================================
// T1 密码学官方向量
// =====================================================================================
static void testCryptoVectors() {
    banner("crypto vectors (SHA-256 / HMAC / HKDF RFC)");

    // SHA-256("abc")
    uint8_t h[32];
    paycrypto::sha256((const uint8_t*)"abc", 3, h);
    CHECK(paycrypto::toHex(h, 32) ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    // HMAC-SHA256 RFC 4231 TC2: key="Jefe", data="what do ya want for nothing?"
    uint8_t m[32];
    paycrypto::hmacSha256((const uint8_t*)"Jefe", 4,
                          (const uint8_t*)"what do ya want for nothing?", 28, m);
    CHECK(paycrypto::toHex(m, 32) ==
          "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");

    // HKDF-SHA256 RFC 5869 TC1
    uint8_t ikm[22];  memset(ikm, 0x0b, sizeof(ikm));
    uint8_t salt[13]; for (int i = 0; i < 13; i++) salt[i] = (uint8_t)i;
    uint8_t info[10]; for (int i = 0; i < 10; i++) info[i] = (uint8_t)(0xf0 + i);
    uint8_t okm[42];
    paycrypto::hkdfSha256(ikm, 22, salt, 13, info, 10, okm, 42);
    CHECK(paycrypto::toHex(okm, 42) ==
          "3cb25f25faacd57a90434f64d0362f2a"
          "2d2d0a90cf1a5a4c5db02d56ecc4c5bf"
          "34007208d5b887185865");

    // AES-256-GCM 往返 + 防篡改（decrypt 的 tag 参数 = 待验证标签）
    uint8_t key[32]; memset(key, 0xA5, 32);
    uint8_t iv[12] = { 1,2,3,4,5,6,7,8,9,10,11,12 };
    uint8_t aad[20]; memset(aad, 0x77, sizeof(aad));
    uint8_t plain[160]; for (int i = 0; i < 160; i++) plain[i] = (uint8_t)i;
    uint8_t ct[160], tag[16], rt[160], badTag[16];
    CHECK(paycrypto::aesGcm(key, iv, aad, 20, plain, 160, ct, tag, true));
    CHECK(memcmp(ct, plain, 160) != 0);
    CHECK(paycrypto::aesGcm(key, iv, aad, 20, ct, 160, rt, tag, false));
    CHECK(memcmp(rt, plain, 160) == 0);
    // 篡改密文 1 字节 → 认证失败
    ct[60] ^= 0xFF;
    CHECK(!paycrypto::aesGcm(key, iv, aad, 20, ct, 160, rt, tag, false));
    ct[60] ^= 0xFF;
    // 篡改 tag → 认证失败
    memcpy(badTag, tag, 16); badTag[0] ^= 1;
    CHECK(!paycrypto::aesGcm(key, iv, aad, 20, ct, 160, rt, badTag, false));
    // 篡改 AAD → 认证失败
    aad[0] ^= 1;
    CHECK(!paycrypto::aesGcm(key, iv, aad, 20, ct, 160, rt, tag, false));
    aad[0] ^= 1;
    // 错误密钥 → 失败
    uint8_t badKey[32]; memset(badKey, 0x01, 32);
    CHECK(!paycrypto::aesGcm(badKey, iv, aad, 20, ct, 160, rt, tag, false));
}

// =====================================================================================
// T2 HWID 稳定性
// =====================================================================================
static void testHwidStable() {
    banner("hwid stability");
    std::string m1 = paycrypto::hwidMaterial();
    std::string m2 = paycrypto::hwidMaterial();
    CHECK(m1 == m2);
    CHECK(!m1.empty());
    uint8_t f1[16], f2[16];
    paycrypto::hwidFingerprint(f1);
    paycrypto::hwidFingerprint(f2);
    CHECK(memcmp(f1, f2, 16) == 0);
}

// =====================================================================================
// T3 计费向量（整年阶梯：应付 = 满整年 × 固定年费，无上限）
// =====================================================================================
static void testBillingVectors() {
    banner("billing: fixed yearly fee ladder (no cap)");

    // 单一计费模式：应付 = 满整年 × 固定年费 3600（无上限；超两年多次付费）
    struct Vec { uint64_t d; uint64_t owe; };
    const Vec v[] = {
        { 0,    0 },      // 未使用
        { 1,    0 },      // 当年未满 → 无应付（提前付费=捐赠+倍率）
        { 364,  0 },      // 差一天满首年 → 0
        { 365,  3600 },   // 满首年 → 应付一年费
        { 366,  3600 },
        { 729,  3600 },   // 差一天满 2 年
        { 730,  7200 },   // 满 2 年（超两年 → 多次付费，无封顶）
        { 1000, 7200 },
        { 1095, 10800 },  // 满 3 年，线性累计
    };
    for (const auto& e : v)
        CHECK_EQ_U64(pay::oweForBillDays(e.d), e.owe);
    // 边界复核
    CHECK_EQ_U64(pay::oweForBillDays(364), 0);
    CHECK_EQ_U64(pay::oweForBillDays(365), 3600);
    CHECK_EQ_U64(pay::oweForBillDays(729), 3600);
    CHECK_EQ_U64(pay::oweForBillDays(730), 7200);
}

// =====================================================================================
// T4 支付落账：固定年费 + 提前付费随机倍率（LICENSE 2.6）+ 满年多周期多次付费
// =====================================================================================
static void testPaymentsLifecycle() {
    banner("payments: fixed yearly fee + early-pay bonus + multi-year chain");

    setup();
    pay::init();                                     // 首装 T0
    CHECK_EQ_U64(pay::daysUsed(), 0);
    CHECK_EQ_U64(pay::oweCents(), 0);

    // day182（账期182，提前付费=捐赠）：付固定 3600；注入倍率 r=2 →
    // 捐赠跨度 (365-182)×2 = 366d ≤730 → 暂停计费 366 天（T182 起）
    relaunch(dayFT(182));
    CHECK_EQ_U64(pay::oweCents(), 0);                // 首年未满 → 无应付（捐赠区）
    pay::setBonusRandomForTest(2);
    CHECK(pay::applyYearlyPayment());
    CHECK_EQ_U64(pay::paidCents(), 3600);
    CHECK_EQ_U64(pay::lastPayBonusDays(), 366);      // (365-182)×2（暂停计费天数）
    CHECK_EQ_U64(pay::lastPayBonusMult(), 2);        // 内部倍率（UI 不提及）
    CHECK(!pay::permFreeActive());                   // ≤730 → 暂停而非永久
    CHECK_EQ_U64(pay::oweCents(), 0);                // 暂停期内账期冻结在 T182

    // day500：仍在暂停窗口 [T182, T548) 内，无应付
    relaunch(dayFT(500));
    CHECK_EQ_U64(pay::oweCents(), 0);

    // day609：暂停期满（T548）→ anchor 豁免推进 366d=T366，恢复计费；
    // 账期 elapsed(T366,T609)=243 <365 → 再捐 r=2 → 跨度 (365-243)×2=244d 暂停
    relaunch(dayFT(609));
    CHECK_EQ_U64(pay::oweCents(), 0);                // 账期 243 < 365 → 无应付
    CHECK(pay::applyYearlyPayment());
    CHECK_EQ_U64(pay::paidCents(), 7200);
    CHECK_EQ_U64(pay::lastPayBonusDays(), 244);      // (365-243)×2
    CHECK_EQ_U64(pay::oweCents(), 0);

    // 捐赠大倍率（注入 r=10）：跨度 (365-30)×10 = 3350d > 730 →
    // 本机本账户永久停止计费（#10810）
    setup();
    pay::init();
    relaunch(dayFT(30));
    pay::setBonusRandomForTest(10);
    CHECK(pay::applyYearlyPayment());
    CHECK_EQ_U64(pay::lastPayBonusDays(), 3350);
    CHECK_EQ_U64(pay::lastPayBonusMult(), 10);
    CHECK_EQ_U64(pay::paidCents(), 3600);
    CHECK(pay::permFreeActive());                    // >730 → 永久停止计费
    relaunch(dayFT(1000));
    CHECK_EQ_U64(pay::oweCents(), 0);                // 冻结在 pauseFrom=T30
    CHECK(pay::permFreeActive());                    // 永久，不随时间失效

    // 暂停期满恢复计费（anchor 豁免暂停跨度后追缴）：day182 r=2 暂停366d；
    // T548 期满 anchor→T366；day800 账期 elapsed(T366,T800)=434 满一年 → 应付一笔
    setup();
    pay::init();
    relaunch(dayFT(182));
    pay::setBonusRandomForTest(2);
    CHECK(pay::applyYearlyPayment());                // 暂停 [T182, T548)
    relaunch(dayFT(549));                            // 期满：anchor=T0+366=T366
    CHECK_EQ_U64(pay::oweCents(), 0);                // 账期 elapsed(T366,T549)=183
    relaunch(dayFT(800));
    CHECK_EQ_U64(pay::oweCents(), 3600);             // 账期 434 满一年 → 应付

    // 年付@day400（满首年应付一笔）：付款覆盖首年 → 第 2 年度进行中 → 应付 0
    setup();
    pay::init();
    relaunch(dayFT(400));
    CHECK_EQ_U64(pay::oweCents(), 3600);             // 满首年应付年费
    CHECK(pay::applyYearlyPayment());                // 覆盖首个使用年度
    CHECK_EQ_U64(pay::paidCents(), 3600);
    CHECK_EQ_U64(pay::oweCents(), 0);
    relaunch(dayFT(500));
    CHECK_EQ_U64(pay::oweCents(), 0);                // 第 2 年度未满

    // 满两年多次付费链（无封顶，风主令 #10787）：day731 → 应付 7200 →
    // 付一年费覆盖首年 → 仍欠第 2 年 → 再付一次清结
    setup();
    pay::init();
    relaunch(dayFT(731));
    CHECK_EQ_U64(pay::oweCents(), 7200);             // 两整年（无封顶）
    CHECK(pay::badgeVisible());
    CHECK(pay::applyYearlyPayment());
    CHECK_EQ_U64(pay::paidCents(), 3600);
    CHECK_EQ_U64(pay::oweCents(), 3600);             // 第 2 年仍欠 → 多次付费
    CHECK(pay::applyYearlyPayment());
    CHECK_EQ_U64(pay::paidCents(), 7200);
    CHECK_EQ_U64(pay::oweCents(), 0);

    // 重启后状态持久（三副本）
    relaunch(dayFT(732));
    CHECK_EQ_U64(pay::daysUsed(), 732);              // 计时连续（无重置机制）
    CHECK_EQ_U64(pay::oweCents(), 0);
    CHECK_EQ_U64(pay::paidCents(), 7200);

    pay::setBonusRandomForTest(-1);                  // 恢复真实随机
}

// =====================================================================================
// T5 三副本仲裁：R1 破坏 → R2 恢复同步；全毁 → 首装
// =====================================================================================
static void testArbitration() {
    banner("arbitration: R1 corrupt -> R2 recovery + resync");

    setup();
    pay::init();                                     // counter=1，三副本同步
    CHECK(pay::lastWriteAllOkForTest());
    CHECK_EQ_U64(pay::rawCounterForTest(), 1);

    // 破坏 R1 密文区 1 字节（offset 100 ∈ ciphertext）
    {
        std::vector<uint8_t> raw;
        CHECK(testReadReg(raw));
        CHECK_EQ_U64(raw.size(), payfmt::kBlobSize);
        raw[100] ^= 0xFF;
        CHECK(testWriteReg(raw));
    }

    // day10 重启：R1 非法 → 仲裁取 R2 → 状态恢复 + R1 回写同步
    relaunch(dayFT(10));
    CHECK_EQ_U64(pay::daysUsed(), 10);
    std::vector<uint8_t> r1, r2;
    CHECK(testReadReg(r1));
    CHECK(testReadFile(g_r2Path, r2));
    CHECK(r1.size() == payfmt::kBlobSize && r1 == r2);   // 仲裁同步后字节一致

    // --- 破坏 MAC（HMAC 区）同样判非法 ---
    {
        std::vector<uint8_t> raw;
        CHECK(testReadReg(raw));
        raw[5] ^= 0x01;
        CHECK(testWriteReg(raw));
    }
    relaunch(dayFT(11));
    CHECK_EQ_U64(pay::daysUsed(), 11);

    // --- 三副本全毁 → 首装新态 ---
    {
        std::vector<uint8_t> junk = { 0xFF, 0xEE, 0xDD };
        CHECK(testWriteReg(junk));
        DeleteFileW(g_r2Path.c_str());
        DeleteFileW(g_r3Path.c_str());
    }
    relaunch(dayFT(12));
    CHECK_EQ_U64(pay::daysUsed(), 0);                // 诚实重置
    CHECK_EQ_U64(pay::oweCents(), 0);
    CHECK_EQ_U64(pay::rawCounterForTest(), 1);
}

// =====================================================================================
// T6 counter 回滚攻击：写回旧 counter 副本 → 被拒（仲裁取最大 + 重同步覆盖）
// =====================================================================================
static void testCounterRollback() {
    banner("counter rollback attack rejected");

    setup();
    pay::init();                                     // counter=1
    std::vector<uint8_t> oldBlob;
    CHECK(testReadFile(g_r2Path, oldBlob));          // 保存 counter=1 旧副本

    // 前进时间 + 年付 → counter 多次递增
    relaunch(dayFT(40));
    CHECK(pay::applyYearlyPayment());
    // counter 链: 1(init) → 2(relaunch day40, lastRun 前进) → 3(年付)
    CHECK_EQ_U64(pay::rawCounterForTest(), 3);

    // 攻击：把旧 counter=1 副本写回 R3
    {
        HANDLE f = CreateFileW(g_r3Path.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(f != INVALID_HANDLE_VALUE);
        DWORD wr = 0;
        CHECK(WriteFile(f, oldBlob.data(), (DWORD)oldBlob.size(), &wr, nullptr) &&
              wr == oldBlob.size());
        CloseHandle(f);
    }

    // 重启：仲裁拒绝旧 counter 副本（R1/R2=3 > R3=1），并把 R3 重同步
    relaunch(dayFT(41));
    // relaunch 后 counter 再 +1（lastRun 前进）= 4；关键是 daysUsed 来自 counter=3
    // 的胜出副本（=41 天），而非被回滚副本
    CHECK_EQ_U64(pay::rawCounterForTest(), 4);
    CHECK_EQ_U64(pay::daysUsed(), 41);
    std::vector<uint8_t> r1, r3;
    CHECK(testReadReg(r1));
    CHECK(testReadFile(g_r3Path, r3));
    CHECK(r1 == r3);                                 // 旧副本已被覆盖同步
    CHECK(!(r3 == oldBlob));
}

// =====================================================================================
// T7 删除事件：unl 写入后 daysUsed 停止增长（重装继承，删除期不计时）
// =====================================================================================
static void testUninstallEvent() {
    banner("uninstall event: daysUsed freezes during deletion period");

    setup();
    pay::init();                                     // T0 首装
    relaunch(dayFT(100));                            // 用 100 天
    CHECK_EQ_U64(pay::daysUsed(), 100);
    CHECK_EQ_U64(pay::oweCents(), 0);                // 首年内（账期100）→ 无应付

    // 卸载：unl=now(T0+100d)，counter++
    uint64_t before = pay::rawCounterForTest();
    pay::notifyUninstallEvent();
    CHECK(pay::rawCounterForTest() > before);

    // 90 天后重装运行：删除期折算 → daysUsed 仍=100（停止增长），应付不涨
    relaunch(dayFT(190));
    CHECK_EQ_U64(pay::daysUsed(), 100);
    CHECK_EQ_U64(pay::oweCents(), 0);

    // 再用 10 天 → 恢复增长（110）
    relaunch(dayFT(200));
    CHECK_EQ_U64(pay::daysUsed(), 110);
}

// =====================================================================================
// T8 时钟回拨防护：days 只增不减
// =====================================================================================
static void testClockRollback() {
    banner("clock rollback protection");

    setup();
    pay::init();
    relaunch(dayFT(400));
    CHECK_EQ_U64(pay::daysUsed(), 400);
    CHECK_EQ_U64(pay::oweCents(), 3600);             // 满首年 → 应付年费一笔
    CHECK(pay::badgeVisible());                      // 应付>0 且未延迟 → 提示

    // 时钟回拨到 day100：days/owe 不回退（lastRun 峰值）
    relaunch(dayFT(100));
    CHECK_EQ_U64(pay::daysUsed(), 400);
    CHECK_EQ_U64(pay::oweCents(), 3600);
    CHECK(pay::badgeVisible());

    // 时钟回拨到过去极远：同上
    relaunch(dayFT(1));
    CHECK_EQ_U64(pay::daysUsed(), 400);
}

// =====================================================================================
// T9 chFail：付费失败 → 一个月（30 天）内不再提示付费（badge 延迟）+ 冷却；无费用冲抵；
//            badge 门槛 = 计费满 13 个月（395 天）且 应付>0（未满 13 个月绝不提示）
// =====================================================================================
static void testChannelFailExemption() {
    banner("channel failure: 30d reminder delay + cooldown + 395d badge gate");

    // 13 个月边界：394 天不提示，395 天起提示
    setup();
    pay::init();
    relaunch(dayFT(394));
    CHECK_EQ_U64(pay::oweCents(), 3600);             // 满首年 → 应付一笔年费
    CHECK(pay::channelOk());
    CHECK(!pay::badgeVisible());                     // 未满 13 个月，绝不提示
    relaunch(dayFT(395));
    CHECK(pay::badgeVisible());                      // 满 13 个月

    // 故障：仅记录 chFail（不冲抵费用），付费提醒延迟 30 天
    CHECK(pay::recordChannelFailure());
    CHECK(!pay::channelOk());                        // 30 天内通道不健康
    CHECK(!pay::badgeVisible());                     // 提醒延迟 30 天
    CHECK_EQ_U64(pay::oweCents(), 3600);             // 应付不变（无冲抵）
    CHECK_EQ_U64(pay::chFailExemptUntilFt(), dayFT(395 + 30));

    // 30 天冷却内重复故障不记
    relaunch(dayFT(410));
    CHECK(!pay::recordChannelFailure());

    // day424（chFail+29d）：仍未到期
    relaunch(dayFT(424));
    CHECK(!pay::channelOk());
    CHECK(!pay::badgeVisible());

    // day426（chFail+31d）：恢复提醒；应付仍为满首年一笔 3600（无冲抵）
    relaunch(dayFT(426));
    CHECK(pay::channelOk());
    CHECK_EQ_U64(pay::oweCents(), 3600);
    CHECK(pay::badgeVisible());
    CHECK_EQ_U64(pay::chFailExemptUntilFt(), 0);     // 过期后不再显示
}

// =====================================================================================
// T12 密文包格式常量自检（布局防漂移）
// =====================================================================================
static void testFormatConstants() {
    banner("blob format constants");
    CHECK_EQ_U64(payfmt::kBlobSize, 212);
    CHECK_EQ_U64(payfmt::kPlainSize, 144);
    CHECK_EQ_U64(payfmt::kStateVersion, 2);   // v2：捐赠暂停字段
    CHECK_EQ_U64(payfmt::kMacLen + sizeof(payfmt::kMagic) + 4 + payfmt::kIvLen, 52);
}

// =====================================================================================
// T13 pay_ui 金额/日期格式化（纯函数）
// =====================================================================================
static void testPayUiFormatting() {
    banner("pay_ui: money/date formatting");

    CHECK(pay::formatCents(1999) == "19.99");
    CHECK(pay::formatCents(7200) == "72.00");
    CHECK(pay::formatCents(0) == "0.00");
    CHECK(pay::formatCents(5) == "0.05");
    CHECK(pay::formatCents(12) == "0.12");
    CHECK(pay::formatCents(200) == "2.00");
    CHECK(pay::formatCents(123456) == "1234.56");

    CHECK(strcmp(pay::currencySymbolFor(0), "\xc2\xa5") == 0);  // ¥
    CHECK(strcmp(pay::currencySymbolFor(1), "$") == 0);

    int y = -1, m = -1, d = -1;
    pay::splitUsedDays(0, y, m, d);
    CHECK(y == 0 && m == 0 && d == 0);
    pay::splitUsedDays(30, y, m, d);
    CHECK(y == 0 && m == 1 && d == 0);
    pay::splitUsedDays(365, y, m, d);
    CHECK(y == 1 && m == 0 && d == 0);
    pay::splitUsedDays(428, y, m, d);
    CHECK(y == 1 && m == 2 && d == 3);
    pay::splitUsedDays(766, y, m, d);
    CHECK(y == 2 && m == 1 && d == 6);

    CHECK(pay::ftToDateStr(0).empty());
    CHECK(pay::ftToDateStr(kBase) == "2026-01-01");
    CHECK(pay::ftToDateStr(kBase + 86400ULL * 10000000ULL) == "2026-01-02");
}

// =====================================================================================
// T15 pay_ui 方案金额（单一模式：仅年度付费，固定年费）
// =====================================================================================
static void testPayUiPlans() {
    banner("pay_ui: plan amounts (single yearly plan)");

    setup();
    pay::init();
    relaunch(dayFT(0));
    CHECK_EQ_U64(pay::planAmountCents((int)pay::PayPlan::Year), 3600);   // 固定年费 36.00
    CHECK(pay::planAvailable((int)pay::PayPlan::Year));                  // 唯一可选方案

    relaunch(dayFT(182));
    CHECK_EQ_U64(pay::planAmountCents((int)pay::PayPlan::Year), 3600);   // 恒定（无时点定价）
    CHECK(pay::planAvailable((int)pay::PayPlan::Year));

    relaunch(dayFT(730));
    CHECK_EQ_U64(pay::planAmountCents((int)pay::PayPlan::Year), 3600);   // 满两年付款仍单笔年费（多次付费）
    CHECK(pay::planAvailable((int)pay::PayPlan::Year));
}

// =====================================================================================
// T16 pay_ui 事件驱动状态机（桩注入 ChannelApi：单次豁免/按钮检测/Unknown/取消/事件落账）
// =====================================================================================
static void payDlgWalkToConfirm() {
    pay::payDlgOpen();
    CHECK(strcmp(pay::uiStateStr(), "dlg:confirm") == 0);  // 打开即确认页（通道自动决策，无选择页）
}

// 测试桩：脚本化事件驱动 ChannelApi（pay_ui 状态机手动驱动，无真实通道）
static struct { std::string start, check, poll; int stops; } g_uiScript;

static pay::TransferOutcome uiStubOc(const std::string& m) {
    if (m == "ok") return pay::TransferOutcome::Ok;
    if (m == "timeout") return pay::TransferOutcome::Timeout;
    if (m == "fail") return pay::TransferOutcome::Fail;
    if (m == "unknown") return pay::TransferOutcome::Unknown;
    return pay::TransferOutcome::Pending;
}
static pay::TransferOutcome uiStubStart(const pay::ChannelRequest&) { return uiStubOc(g_uiScript.start); }
static pay::TransferOutcome uiStubCheck(const pay::ChannelRequest&) { return uiStubOc(g_uiScript.check); }
static pay::TransferOutcome uiStubPoll(const pay::ChannelRequest&) { return uiStubOc(g_uiScript.poll); }
static void uiStubStop(void) { g_uiScript.stops++; }
static pay::ChannelApi uiStubApi() {
    pay::ChannelApi a;
    a.start = &uiStubStart;
    a.check = &uiStubCheck;
    a.pollEvent = &uiStubPoll;
    a.stop = &uiStubStop;
    return a;
}

static void uiScriptReset(const char* start, const char* check, const char* poll) {
    g_uiScript.start = start;
    g_uiScript.check = check;
    g_uiScript.poll = poll;
    g_uiScript.stops = 0;
}

static void testPayUiChannelMachine() {
    banner("pay_ui: event-driven state machine (buttons, single-strike, unknown)");

    pay::setChannelApiForTest(uiStubApi());
    pay::setDefaultChannelForTest(0);

    // ① start=Fail → 单次故障直接豁免（不再×3）：chFail 入账 dlg:fail
    setup();
    pay::init();
    relaunch(dayFT(400));
    uiScriptReset("fail", "unknown", "pending");
    payDlgWalkToConfirm();
    CHECK(pay::payDlgBusy() == false);
    pay::payDlgStartTransfer();                      // CORE_ONLY：同步 start→dispatch
    CHECK(strcmp(pay::uiStateStr(), "dlg:fail") == 0);
    CHECK(!pay::channelOk());                        // chFail 已入账 → 30 天提醒延迟
    CHECK(!pay::badgeVisible());                     // 一个月内不再提示付费
    pay::payDlgClose();
    CHECK(strcmp(pay::uiStateStr(), "idle") == 0);

    // ② start=Timeout → 同样单次豁免走 Fail 页
    setup();
    pay::init();
    relaunch(dayFT(400));
    uiScriptReset("timeout", "unknown", "pending");
    payDlgWalkToConfirm();
    pay::payDlgStartTransfer();
    CHECK(strcmp(pay::uiStateStr(), "dlg:fail") == 0);
    CHECK(!pay::channelOk());
    pay::payDlgClose();

    // ③ start=Ok（注入即时成功）→ 立即落账 dlg:ok（年付固定 3600 @day182）
    setup();
    pay::init();
    relaunch(dayFT(182));
    uiScriptReset("ok", "pending", "pending");
    payDlgWalkToConfirm();
    pay::payDlgStartTransfer();
    CHECK(strcmp(pay::uiStateStr(), "dlg:ok") == 0);
    CHECK_EQ_U64(pay::paidCents(), 3600);
    pay::payDlgClose();

    // ④ 按钮检测 Unknown → 留在页面提示（无脑不重试）
    setup();
    pay::init();
    relaunch(dayFT(182));
    uiScriptReset("pending", "unknown", "pending");
    payDlgWalkToConfirm();
    pay::payDlgStartTransfer();                      // Pending → 留 Working
    CHECK(strcmp(pay::uiStateStr(), "dlg:paying") == 0);
    CHECK(pay::payDlgPumpOnce() == pay::TransferOutcome::Pending);  // 无按钮无事件：不动作
    CHECK(strcmp(pay::uiStateStr(), "dlg:paying") == 0);
    pay::payDlgCheckClicked();                       // 「我已完成支付」
    CHECK(pay::payDlgPumpOnce() == pay::TransferOutcome::Unknown);
    CHECK(strcmp(pay::uiStateStr(), "dlg:paying") == 0);   // 无法确认 → 留在页面
    CHECK(pay::payDlgLastCheckUnknownForTest());            // UI 提示行点亮

    // ⑤ 被动事件 pollEvent=Ok（paypal 回跳验真）→ 即刻落账
    g_uiScript.poll = "ok";
    CHECK(pay::payDlgPumpOnce() == pay::TransferOutcome::Ok);
    CHECK(strcmp(pay::uiStateStr(), "dlg:ok") == 0);
    CHECK_EQ_U64(pay::paidCents(), 3600);            // 同一笔：④未落账，此处落账
    pay::payDlgClose();

    // ⑥ 「取消支付」未确认付款 → api.check 一次后关对话框 + stop
    setup();
    pay::init();
    relaunch(dayFT(182));
    uiScriptReset("pending", "unknown", "pending");
    payDlgWalkToConfirm();
    pay::payDlgStartTransfer();
    pay::payDlgCancelClicked();                      // 「取消支付」也先检测
    CHECK(pay::payDlgPumpOnce() == pay::TransferOutcome::Unknown);
    CHECK(strcmp(pay::uiStateStr(), "idle") == 0);   // 未付款 → 直接关闭
    CHECK_EQ_U64(pay::paidCents(), 0);               // 不落账
    CHECK_EQ_U64(g_uiScript.stops, 1u);              // 已调 api.stop

    // ⑦ 「取消支付」但实际已付（check=Ok）→ 照常落账（两按钮均检测）
    setup();
    pay::init();
    relaunch(dayFT(182));
    uiScriptReset("pending", "ok", "pending");
    payDlgWalkToConfirm();
    pay::payDlgStartTransfer();
    pay::payDlgCancelClicked();
    CHECK(pay::payDlgPumpOnce() == pay::TransferOutcome::Ok);
    CHECK(strcmp(pay::uiStateStr(), "dlg:ok") == 0);
    CHECK_EQ_U64(pay::paidCents(), 3600);            // 取消按钮也落账（#10811）
    pay::payDlgClose();

    pay::setChannelApiForTest(pay::ChannelApi{});    // 桩解除
    pay::setDefaultChannelForTest(-1);
}

// =====================================================================================
// T18 QR 编码器：RS 官方向量 KAT + 独立解码器往返 + 结构检查
// =====================================================================================
namespace qrtest {

uint8_t tExp[512];
uint8_t tLog[256];
bool tGfReady = false;

void tGfInit() {
    if (tGfReady) return;
    uint8_t x = 1;
    for (int i = 0; i < 255; i++) {
        tExp[i] = x;
        tLog[x] = (uint8_t)i;
        uint8_t nx = (uint8_t)(x << 1);
        if (x & 0x80) nx = (uint8_t)(nx ^ 0x1D);
        x = nx;
    }
    for (int i = 255; i < 512; i++) tExp[i] = tExp[i - 255];
    tGfReady = true;
}

bool tMask(int msk, int x, int y) {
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

struct TSpec { int ec; int g1; int d1; int g2; int d2; };
const TSpec tEc[10][2] = {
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
const int tAlignN[11] = { 0, 0, 2, 2, 2, 2, 2, 3, 3, 3, 3 };
const int tAlignP[11][3] = {
    { 0, 0, 0 },   { 0, 0, 0 },   { 6, 18, 0 },  { 6, 22, 0 },
    { 6, 26, 0 },  { 6, 30, 0 },  { 6, 34, 0 },  { 6, 22, 38 },
    { 6, 24, 42 }, { 6, 26, 46 }, { 6, 28, 50 },
};

bool decodeRoundTrip(const std::string& in, bool levelM, std::string& out,
                     int& sideOut) {
    using namespace pay::channel;
    std::vector<uint8_t> mod;
    int side = 0;
    if (!qr::encode(in, levelM, mod, side)) return false;
    sideOut = side;
    int ver = (side - 17) / 4;
    int n = side;
    auto get = [&](int x, int y) { return mod[(size_t)y * n + x] != 0; };
    std::vector<uint8_t> fn((size_t)n * n, 0);
    auto mark = [&](int x, int y) { fn[(size_t)y * n + x] = 1; };
    auto isFn = [&](int x, int y) { return fn[(size_t)y * n + x] != 0; };
    int centers[3][2] = { { 3, 3 }, { n - 4, 3 }, { 3, n - 4 } };
    for (auto& c : centers)
        for (int dy = -4; dy <= 4; dy++)
            for (int dx = -4; dx <= 4; dx++) {
                int x = c[0] + dx, y = c[1] + dy;
                if (x >= 0 && x < n && y >= 0 && y < n) mark(x, y);
            }
    for (int i = 8; i < n - 8; i++) { mark(i, 6); mark(6, i); }
    {
        int cnt = tAlignN[ver];
        const int* p = tAlignP[ver];
        for (int ai = 0; ai < cnt; ai++)
            for (int aj = 0; aj < cnt; aj++) {
                int cx = p[ai], cy = p[aj];
                if ((cx == 6 && cy == 6) || (cx == 6 && cy == p[cnt - 1]) ||
                    (cx == p[cnt - 1] && cy == 6))
                    continue;
                for (int dy = -2; dy <= 2; dy++)
                    for (int dx = -2; dx <= 2; dx++) mark(cx + dx, cy + dy);
            }
    }
    for (int i = 0; i <= 5; i++) mark(8, i);
    mark(8, 7); mark(8, 8); mark(7, 8);
    for (int i = 9; i < 15; i++) mark(14 - i, 8);
    for (int i = 0; i < 8; i++) mark(n - 1 - i, 8);
    for (int i = 8; i < 15; i++) mark(8, n - 15 + i);
    mark(8, n - 8);
    if (ver >= 7) {
        for (int i = 0; i < 18; i++) {
            int a = n - 11 + i % 3, b = i / 3;
            mark(a, b); mark(b, a);
        }
    }
    auto fbit = [&](int i) -> int {
        if (i <= 5) return get(8, i);
        if (i == 6) return get(8, 7);
        if (i == 7) return get(8, 8);
        if (i == 8) return get(7, 8);
        return get(14 - i, 8);
    };
    uint32_t fbits = 0;
    for (int i = 0; i < 15; i++) fbits |= (uint32_t)fbit(i) << i;
    fbits ^= 0x5412u;
    uint32_t data5 = fbits >> 10;
    uint32_t rem = fbits & 0x3FFu;
    uint32_t r2 = data5;
    for (int i = 0; i < 10; i++) r2 = (r2 << 1) ^ ((r2 >> 9) * 0x537u);
    r2 &= 0x3FFu;
    if (r2 != rem) return false;
    uint32_t f2 = 0;
    for (int i = 0; i < 8; i++) f2 |= (uint32_t)get(n - 1 - i, 8) << i;
    for (int i = 8; i < 15; i++) f2 |= (uint32_t)get(8, n - 15 + i) << i;
    f2 ^= 0x5412u;
    if (f2 != fbits) return false;
    int levelBits = (int)((data5 >> 3) & 3);
    int msk = (int)(data5 & 7);
    if (levelBits != (levelM ? 0 : 1)) return false;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            if (isFn(x, y)) continue;
            if (tMask(msk, x, y)) {
                size_t idx = (size_t)y * n + x;
                mod[idx] = mod[idx] ? 0 : 1;
            }
        }
    std::vector<uint8_t> cw;
    uint32_t acc = 0;
    int nb = 0;
    auto pushBit = [&](bool b) {
        acc = (acc << 1) | (b ? 1u : 0u);
        nb++;
        if (nb == 8) { cw.push_back((uint8_t)acc); acc = 0; nb = 0; }
    };
    for (int right = n - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < n; vert++) {
            for (int j = 0; j < 2; j++) {
                int x = right - j;
                bool up = ((right + 1) & 2) == 0;
                int y = up ? n - 1 - vert : vert;
                if (!isFn(x, y)) pushBit(get(x, y));
            }
        }
    }
    const TSpec& sp = tEc[ver - 1][levelM ? 1 : 0];
    int nbk = sp.g1 + sp.g2;
    std::vector<std::vector<uint8_t>> db, eb;
    {
        size_t pos = 0;
        int maxD = sp.d1 > sp.d2 ? sp.d1 : sp.d2;
        std::vector<std::vector<uint8_t>> dcol(nbk), ecol(nbk);
        for (int i = 0; i < maxD; i++)
            for (int b = 0; b < nbk; b++) {
                int dl = b < sp.g1 ? sp.d1 : sp.d2;
                if (i < dl) dcol[b].push_back(cw[pos++]);
            }
        for (int i = 0; i < sp.ec; i++)
            for (int b = 0; b < nbk; b++) ecol[b].push_back(cw[pos++]);
        if (pos != cw.size()) return false;
        db = dcol;
        eb = ecol;
    }
    tGfInit();
    for (int b = 0; b < nbk; b++) {
        std::vector<uint8_t> poly = db[b];
        poly.insert(poly.end(), eb[b].begin(), eb[b].end());
        for (int s = 0; s < sp.ec; s++) {
            uint8_t acc2 = 0;
            for (uint8_t c : poly) {
                if (acc2) acc2 = tExp[(int)tLog[acc2] + s];
                acc2 = (uint8_t)(acc2 ^ c);
            }
            if (acc2 != 0) return false;
        }
    }
    std::vector<uint8_t> data;
    for (int b = 0; b < nbk; b++)
        data.insert(data.end(), db[b].begin(), db[b].end());
    size_t bp = 0;
    auto rd = [&](int bits) -> uint32_t {
        uint32_t v = 0;
        for (int i = 0; i < bits; i++) {
            v = (v << 1) | ((data[bp / 8] >> (7 - (bp % 8))) & 1u);
            bp++;
        }
        return v;
    };
    if (rd(4) != 4) return false;
    int cbits = ver <= 9 ? 8 : 16;
    uint32_t cnt = rd(cbits);
    if (cnt != in.size()) return false;
    out.clear();
    for (uint32_t i = 0; i < cnt; i++) out.push_back((char)rd(8));
    return out == in;
}

}  // namespace qrtest

static void testQrEncoder() {
    banner("qr: RS KAT + independent decode round-trip + structure");

    {
        std::vector<uint8_t> data = { 16, 32, 12, 86, 97, 128, 236, 17,
                                      236, 17, 236, 17, 236, 17, 236, 17 };
        std::vector<uint8_t> ecc;
        CHECK(pay::channel::qr::ecCodewordsForTest(data, 10, ecc));
        const uint8_t want[10] = { 165, 36, 212, 193, 237, 54, 199, 135, 44, 85 };
        CHECK(ecc.size() == 10);
        CHECK(memcmp(ecc.data(), want, 10) == 0);
    }

    std::string url41 = std::string("https:") + "/" +
                        "/qr.alipay.com/bax0mock12345678";   // 41 字节 → v3-M(42)
    std::string url46 = std::string("https:") + "/" +
                        "/qr.alipay.com/bax0mock1234567890abcde";  // 46 → v4-M
    std::string long271(271, 'K');
    const struct { const char* text; bool m; int wantSide; } v[] = {
        { "a", true, 21 },
        { "HELLO FCC PAY 2026", true, 25 },
        { "HELLO FCC PAY 2026", false, 25 },
        { "0123456789abcdef", true, 25 },
        { "x", false, 21 },
    };
    for (const auto& e : v) {
        std::string out;
        int side = 0;
        CHECK(qrtest::decodeRoundTrip(e.text, e.m, out, side));
        CHECK(out == e.text);
        CHECK(side == e.wantSide);
    }
    {
        std::string out;
        int side = 0;
        CHECK(qrtest::decodeRoundTrip(url41, true, out, side));
        CHECK(out == url41);
        CHECK(side == 29);                        // 41 字节恰好 v3-M(42)
    }
    {
        std::string out;
        int side = 0;
        CHECK(qrtest::decodeRoundTrip(url46, true, out, side));
        CHECK(out == url46);
        CHECK(side == 33);                        // 46 字节超 v3-M → v4-M 回退
    }
    {
        std::string out;
        int side = 0;
        CHECK(qrtest::decodeRoundTrip(long271, false, out, side));
        CHECK(out == long271);
        CHECK(side == 57);
    }
    {
        std::string tooLong(272, 'K');
        std::vector<uint8_t> mod;
        int side = 0;
        CHECK(!pay::channel::qr::encode(tooLong, false, mod, side));
    }

    {
        std::vector<uint8_t> mod;
        int side = 0;
        CHECK(pay::channel::qr::encode("structure", true, mod, side));
        auto get = [&](int x, int y) { return mod[(size_t)y * side + x] != 0; };
        for (int i = 8; i < side - 8; i++) {
            CHECK(get(i, 6) == (i % 2 == 0));      // timing 横（8..n-9）
            CHECK(get(6, i) == (i % 2 == 0));      // timing 纵
        }
        for (int dy = 0; dy < 7; dy++)
            for (int dx = 0; dx < 7; dx++) {
                bool border = dx == 0 || dx == 6 || dy == 0 || dy == 6;
                bool core = dx >= 2 && dx <= 4 && dy >= 2 && dy <= 4;
                CHECK(get(dx, dy) == (border || core));
                CHECK(get(side - 7 + dx, dy) == (border || core));
                CHECK(get(dx, side - 7 + dy) == (border || core));
            }
        CHECK(get(8, side - 8));
        CHECK(side == 21);
    }
}

// =====================================================================================
// T19 RSA-2048/SHA256/PKCS#1 + PKCS#8/SPKI DER 解析（合法/截断/错标）
// =====================================================================================
static void testRsaDer() {
    banner("rsa/der: CNG keypair sign-verify + tamper + DER tri-state");

    std::string priv1, pub1, priv2, pub2;
    CHECK(pay::channel::mockKeyPairForTest(priv1, pub1));
    CHECK(pay::channel::mockKeyPairForTest(priv2, pub2));
    CHECK(priv1.size() > 100 && pub1.size() > 80);

    std::string data = "fcc pay alipay RSA2 sign content 2026";
    std::vector<uint8_t> sig;
    CHECK(pay::channel::rsa::signSha256Pkcs1(
        priv1, (const uint8_t*)data.data(), data.size(), sig));
    CHECK(sig.size() == 256);
    CHECK(pay::channel::rsa::verifySha256Pkcs1(
        pub1, (const uint8_t*)data.data(), data.size(), sig.data(), sig.size()));

    {
        std::string bad = data;
        bad[0] ^= 1;
        CHECK(!pay::channel::rsa::verifySha256Pkcs1(
            pub1, (const uint8_t*)bad.data(), bad.size(), sig.data(), sig.size()));
    }
    {
        std::vector<uint8_t> badSig = sig;
        CHECK(badSig.size() > 10);
        badSig[badSig.size() / 2] ^= 0xFF;
        CHECK(!pay::channel::rsa::verifySha256Pkcs1(
            pub1, (const uint8_t*)data.data(), data.size(), badSig.data(),
            badSig.size()));
    }

    std::vector<uint8_t> pk8, spki;
    CHECK(pay::channel::pemToDer(priv1, "-----BEGIN PRIVATE KEY-----", pk8));
    CHECK(pay::channel::pemToDer(pub1, "-----BEGIN PUBLIC KEY-----", spki));
    pay::channel::der::RsaPrivate rp;
    pay::channel::der::RsaPublic rpub;
    CHECK(pay::channel::der::parsePkcs8Rsa(pk8.data(), pk8.size(), rp));
    CHECK(pay::channel::der::parseSpkiRsa(spki.data(), spki.size(), rpub));
    CHECK(rp.n.size() == 256);
    CHECK(rp.e.size() == 3 && rp.e[0] == 0x01 && rp.e[1] == 0x00 && rp.e[2] == 0x01);
    CHECK(rpub.n == rp.n && rpub.e == rp.e);

    std::vector<uint8_t> spki2;
    CHECK(pay::channel::der::buildSpkiRsa(rpub.n, rpub.e, spki2));
    pay::channel::der::RsaPublic rpub2;
    CHECK(pay::channel::der::parseSpkiRsa(spki2.data(), spki2.size(), rpub2));
    CHECK(rpub2.n == rpub.n && rpub2.e == rpub.e);
    CHECK(spki2 == spki);

    {
        std::vector<uint8_t> pk8b;
        CHECK(pay::channel::der::buildPkcs8Rsa(rp.n, rp.e, rp.d, rp.p, rp.q, rp.dp,
                                               rp.dq, rp.qinv, pk8b));
        pay::channel::der::RsaPrivate rp2;
        CHECK(pay::channel::der::parsePkcs8Rsa(pk8b.data(), pk8b.size(), rp2));
        CHECK(rp2.n == rp.n && rp2.e == rp.e && rp2.d == rp.d);
        CHECK(rp2.p == rp.p && rp2.q == rp.q && rp2.dp == rp.dp);
        CHECK(rp2.dq == rp.dq && rp2.qinv == rp.qinv);
        CHECK(pay::channel::rsa::signSha256Pkcs1(
            pay::channel::pemWrapForTest(pk8b, "PRIVATE KEY"),
            (const uint8_t*)data.data(), data.size(), sig));
        CHECK(pay::channel::rsa::verifySha256Pkcs1(
            pub1, (const uint8_t*)data.data(), data.size(), sig.data(), sig.size()));
    }

    CHECK(!pay::channel::der::parsePkcs8Rsa(pk8.data(), pk8.size() / 2, rp));
    CHECK(!pay::channel::der::parseSpkiRsa(spki.data(), spki.size() - 7, rpub));
    {
        std::vector<uint8_t> wrong = pk8;
        wrong[0] = 0x31;
        CHECK(!pay::channel::der::parsePkcs8Rsa(wrong.data(), wrong.size(), rp));
    }
    {
        std::vector<uint8_t> wrong = spki;
        wrong[0] = 0x05;
        CHECK(!pay::channel::der::parseSpkiRsa(wrong.data(), wrong.size(), rpub));
    }
    CHECK(!pay::channel::rsa::signSha256Pkcs1(
        "not a pem", (const uint8_t*)data.data(), data.size(), sig));
}

// =====================================================================================
// T20 支付宝当面付客户端三态矩阵（注入网关；Ok/Timeout/Fail/取消/唯一性/落账）
// =====================================================================================
static std::string tb64(const std::vector<uint8_t>& v) {
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i + 2 < v.size(); i += 3) {
        uint32_t x = (uint32_t)v[i] << 16 | (uint32_t)v[i + 1] << 8 | v[i + 2];
        out += t[(x >> 18) & 63]; out += t[(x >> 12) & 63];
        out += t[(x >> 6) & 63];  out += t[x & 63];
    }
    if (v.size() % 3 == 1) {
        uint32_t x = (uint32_t)v.back() << 16;
        out += t[(x >> 18) & 63]; out += t[(x >> 12) & 63]; out += "==";
    } else if (v.size() % 3 == 2) {
        uint32_t x = (uint32_t)v[v.size() - 2] << 16 | (uint32_t)v.back() << 8;
        out += t[(x >> 18) & 63]; out += t[(x >> 12) & 63];
        out += t[(x >> 6) & 63];  out += '=';
    }
    return out;
}

struct AliScript {
    std::string mode;
    std::string privPem, pubPem;
    std::string qrUrl =
        "https://qr.alipay.com/bax0mock1234567890123456789abcd";  // 50 字节
    int queries = 0;
    int precreateCount = 0;
    std::vector<int> delays;
};
static AliScript g_ali;

static std::string aliSign(const std::string& inner) {
    std::vector<uint8_t> sig;
    if (!pay::channel::rsa::signSha256Pkcs1(
            g_ali.privPem, (const uint8_t*)inner.data(), inner.size(), sig))
        return std::string();
    return tb64(sig);
}

static int aliGateway(const pay::channel::GatewayRequest& gr, std::string& body) {
    if (gr.body.find("alipay.trade.precreate") != std::string::npos) {
        g_ali.queries = 0;
        g_ali.precreateCount++;
        CHECK(gr.body.find("app_id=2026111122223333") != std::string::npos);
        CHECK(gr.body.find("sign_type=RSA2") != std::string::npos);
        CHECK(gr.body.find("%7B") != std::string::npos);  // biz_content JSON 已 URL 编码（'{'→%7B 恒存在；勿断言 %2F：body 中 '/' 仅来自 sign 的 base64 且是否出现随 timestamp 变化，flaky）
        if (g_ali.mode == "pre500") { body.clear(); return 500; }
        if (g_ali.mode == "preNet0") { body.clear(); return 0; }
        std::string inner = "{\"code\":\"10000\",\"msg\":\"Success\",\"qr_code\":\"" +
                            g_ali.qrUrl + "\"}";
        if (g_ali.mode == "verifail") {
            body = "{\"alipay_trade_precreate_response\":" + inner +
                   ",\"sign\":\"AAAAinvalid\"}";
            return 200;
        }
        std::string sig = aliSign(inner);
        CHECK(!sig.empty());
        body = "{\"alipay_trade_precreate_response\":" + inner + ",\"sign\":\"" +
               sig + "\"}";
        return 200;
    }
    g_ali.queries++;
    if (g_ali.mode == "queryNetErr") { body.clear(); return 0; }
    if (g_ali.mode == "query500") { body.clear(); return 500; }
    if (g_ali.mode == "exhaust") {
        body = "{\"alipay_trade_query_response\":{\"code\":\"40004\","
               "\"sub_code\":\"ACQ.TRADE_NOT_EXIST\"}}";
        return 200;
    }
    if (g_ali.mode == "biz") {
        body = "{\"alipay_trade_query_response\":{\"code\":\"20000\","
               "\"sub_code\":\"ISP_UNKNOWN_ERROR\"}}";
        return 200;
    }
    if (g_ali.mode == "closed") {
        std::string inner = "{\"code\":\"10000\",\"trade_status\":\"TRADE_CLOSED\"}";
        body = "{\"alipay_trade_query_response\":" + inner + ",\"sign\":\"" +
               aliSign(inner) + "\"}";
        return 200;
    }
    if (g_ali.mode == "now") {   // 即刻 TRADE_SUCCESS（pay_ui 集成按钮检测落账用）
        std::string inner =
            "{\"code\":\"10000\",\"out_trade_no\":\"X\",\"trade_status\":"
            "\"TRADE_SUCCESS\"}";
        body = "{\"alipay_trade_query_response\":" + inner + ",\"sign\":\"" +
               aliSign(inner) + "\"}";
        return 200;
    }
    if (g_ali.queries <= 2) {
        body = "{\"alipay_trade_query_response\":{\"code\":\"40004\","
               "\"sub_code\":\"ACQ.TRADE_NOT_EXIST\"}}";
        return 200;
    }
    std::string inner =
        "{\"code\":\"10000\",\"out_trade_no\":\"X\",\"trade_status\":"
        "\"TRADE_SUCCESS\"}";
    body = "{\"alipay_trade_query_response\":" + inner + ",\"sign\":\"" +
           aliSign(inner) + "\"}";
    return 200;
}

static void aliDelay(int ms) { g_ali.delays.push_back(ms); }

static void clearMockEnvs() {
    SetEnvironmentVariableA("FCC_PAY_MOCK_ALIPAY", nullptr);
    SetEnvironmentVariableA("FCC_PAY_MOCK_PAYPAL", nullptr);
    SetEnvironmentVariableA("FCC_PAY_MOCK", nullptr);
}

static void testAlipayChannelMatrix() {
    banner("pay_channel alipay: tri-state matrix + cancel + uniqueness");

    clearMockEnvs();
    CHECK(pay::channel::mockKeyPairForTest(g_ali.privPem, g_ali.pubPem));
    pay::channel::AlipayCreds ac;
    ac.appId = "2026111122223333";
    ac.appPrivateKeyPkcs8Pem = g_ali.privPem;
    ac.alipayPublicKeyPem = g_ali.pubPem;
    pay::channel::setAlipayCredsForTest(ac);
    pay::channel::setGatewayForTest(&aliGateway);
    pay::channel::setDelayForTest(&aliDelay);
    pay::channel::setPollParamsForTest(7, 150);

    pay::ChannelRequest req;
    req.kind = 0;
    req.plan = (int)pay::PayPlan::Year;
    req.amountCents = 3600;
    pay::ChannelApi api = pay::channel::channelApi();

    // ① 成功链：precreate 出码 → check 三态（查无×2=Unknown → TRADE_SUCCESS 验签 Ok）
    g_ali.mode = "ok";
    g_ali.delays.clear();
    g_ali.precreateCount = 0;
    int before1 = pay::channel::gatewayCallCountForTest();
    CHECK(api.start(req) == pay::TransferOutcome::Pending);   // 码就绪等按钮
    CHECK(api.check(req) == pay::TransferOutcome::Unknown);   // 查无交易
    CHECK(api.check(req) == pay::TransferOutcome::Unknown);
    CHECK(api.check(req) == pay::TransferOutcome::Ok);        // 验签通过落账
    CHECK(g_ali.precreateCount == 1);
    CHECK_EQ_U64(pay::channel::gatewayCallCountForTest() - before1, 4u);
    {
        pay::channel::LiveInfo li = pay::channel::liveInfo();
        CHECK(li.kind == 0);
        CHECK(li.qrSide > 0);
        CHECK(li.qrPayload == g_ali.qrUrl);
        CHECK_EQ_U64((uint64_t)li.qrModules.size(), (uint64_t)li.qrSide * li.qrSide);
        CHECK_EQ_U64(li.polls, 3u);                           // 3 次按钮检测
        CHECK(li.active);                                     // 会话进行中
        CHECK(li.outTradeNo.size() == 25);
        CHECK(li.outTradeNo.compare(0, 3, "FCC") == 0);
    }

    // 会话结束（关闭对话框路径）：live active 落定
    api.stop();
    CHECK(!pay::channel::liveInfo().active);                  // 卸载监听/清理

    // ② precreate HTTP 500 → Fail（start 即终态，1 次调用）
    g_ali.mode = "pre500";
    int before500 = pay::channel::gatewayCallCountForTest();
    CHECK(api.start(req) == pay::TransferOutcome::Fail);
    CHECK_EQ_U64(pay::channel::gatewayCallCountForTest() - before500, 1u);

    // ③ precreate 传输层超时（status 0）→ Timeout
    g_ali.mode = "preNet0";
    CHECK(api.start(req) == pay::TransferOutcome::Timeout);

    // ④ query 传输层失败 → Timeout（单次检测如实上报；无脑重试已废除）
    g_ali.mode = "queryNetErr";
    CHECK(api.start(req) == pay::TransferOutcome::Pending);
    CHECK(api.check(req) == pay::TransferOutcome::Timeout);

    // ⑤ query HTTP 500 → Fail
    g_ali.mode = "query500";
    CHECK(api.start(req) == pay::TransferOutcome::Pending);
    CHECK(api.check(req) == pay::TransferOutcome::Fail);

    // ⑥ 网关业务异常（20000）→ Fail
    g_ali.mode = "biz";
    CHECK(api.start(req) == pay::TransferOutcome::Pending);
    CHECK(api.check(req) == pay::TransferOutcome::Fail);

    // ⑦ precreate 验签失败（响应 sign 无效）→ Fail（start 阶段即终）
    g_ali.mode = "verifail";
    CHECK(api.start(req) == pay::TransferOutcome::Fail);

    // ⑧ TRADE_CLOSED → Fail
    g_ali.mode = "closed";
    CHECK(api.start(req) == pay::TransferOutcome::Pending);
    CHECK(api.check(req) == pay::TransferOutcome::Fail);

    // ⑨ 查无交易（未付款）→ Unknown 留在页面（不凭空落账、不自动重试）
    g_ali.mode = "exhaust";
    CHECK(api.start(req) == pay::TransferOutcome::Pending);
    CHECK(api.check(req) == pay::TransferOutcome::Unknown);

    // ⑩ 支付宝无主动推送事件：pollEvent 恒 Pending；stop 幂等可重入
    CHECK(api.pollEvent(req) == pay::TransferOutcome::Pending);
    api.stop();
    api.stop();

    // ⑪ out_trade_no 唯一性（12 轮互异）
    g_ali.mode = "ok";
    std::vector<std::string> nos;
    for (int i = 0; i < 12; i++) {
        CHECK(api.start(req) == pay::TransferOutcome::Pending);
        nos.push_back(pay::channel::liveInfo().outTradeNo);
        api.stop();
    }
    for (size_t i = 0; i < nos.size(); i++)
        for (size_t j = i + 1; j < nos.size(); j++)
            CHECK(nos[i] != nos[j]);

    // ⑫ pay_ui 集成：注入真通道 api + mock 网关，按钮检测落账（年付固定 3600 @day182）
    setup();
    pay::init();
    relaunch(dayFT(182));
    g_ali.mode = "now";   // check 即刻 TRADE_SUCCESS（验签链全程真实）
    pay::setChannelApiForTest(api);
    pay::setDefaultChannelForTest(0);
    payDlgWalkToConfirm();
    pay::payDlgStartTransfer();                       // 同步 start→Pending（码就绪）
    CHECK(strcmp(pay::uiStateStr(), "dlg:paying") == 0);
    pay::payDlgCheckClicked();                        // 用户扫码付款后点按钮
    CHECK(pay::payDlgPumpOnce() == pay::TransferOutcome::Ok);
    CHECK(strcmp(pay::uiStateStr(), "dlg:ok") == 0);
    CHECK_EQ_U64(pay::paidCents(), 3600);
    pay::payDlgClose();

    // ⑬ 集成：单次真实故障（HTTP 500）→ 立即豁免 Fail（不再×3）
    setup();
    pay::init();
    relaunch(dayFT(400));
    g_ali.mode = "query500";
    pay::setChannelApiForTest(api);
    pay::setDefaultChannelForTest(0);
    payDlgWalkToConfirm();
    pay::payDlgStartTransfer();                       // start 正常（gateway mode 只影响 query）
    CHECK(strcmp(pay::uiStateStr(), "dlg:paying") == 0);
    pay::payDlgCheckClicked();
    CHECK(pay::payDlgPumpOnce() == pay::TransferOutcome::Fail);
    CHECK(strcmp(pay::uiStateStr(), "dlg:fail") == 0);
    CHECK(!pay::channelOk());
    CHECK(!pay::badgeVisible());
    pay::payDlgClose();

    pay::setChannelApiForTest(pay::ChannelApi{});
    pay::setDefaultChannelForTest(-1);
    pay::channel::setGatewayForTest(nullptr);
    pay::channel::setDelayForTest(nullptr);
    pay::channel::setPollParamsForTest(-1, -1);
    pay::channel::clearCredsForTest();
}

// =====================================================================================
// T21 PayPal Orders 客户端三态矩阵
// =====================================================================================
struct PpScript {
    std::string mode;
};
static PpScript g_pp;

static int ppGateway(const pay::channel::GatewayRequest& gr, std::string& body) {
    if (gr.url.find("webscr") != std::string::npos) {
        // PDT 验真（hosted 托管按钮流程）
        CHECK(gr.method == "POST");
        CHECK(gr.body.find("cmd=_notify-synch") != std::string::npos);
        CHECK(gr.body.find("tx=TXTEST") != std::string::npos);
        if (g_pp.mode == "defpdt")  // 零配置场景：内嵌默认 PDT 令牌生效
            CHECK(gr.body.find(
                      "at=UV7X5lDCMpXd9xKj--BHGs12Y0GTLTMqhhY0URbHoNMHJbOtmlQtqDK0PfS")
                  != std::string::npos);
        else
            CHECK(gr.body.find("at=TESTPDT") != std::string::npos);
        if (g_pp.mode == "pdt500") { body.clear(); return 500; }
        if (g_pp.mode == "pdtfail") { body = "FAIL\n"; return 200; }
        std::string inv = pay::channel::liveInfo().outTradeNo;
        if (g_pp.mode == "invbad") inv = "FCCOTHER000000000000";
        const char* gross = g_pp.mode == "amtbad" ? "1.00" : "36.00";
        body = std::string("SUCCESS\npayment_status=Completed\nmc_gross=") +
               gross + "\nmc_currency=USD\ninvoice=" + inv + "\ntxn_id=TESTTX\n";
        return 200;
    }
    return 404;
}

static void noopDelay(int) {}

// =====================================================================================
// T21b PayPal 托管按钮（hosted button）流程：URL 构造（return=127.0.0.1 回跳口）/
// 本地回跳捕获 tx（pollEvent 事件即刻验真）/ PDT 官方验真四重校验（Completed+金额+
// 币种+invoice）/ 无事件诚实 Unknown / stop 幂等 / 打开失败 / 凭据文件覆盖 /
// 零配置内嵌默认值（默认按钮+默认 PDT 令牌）
// =====================================================================================
static std::vector<std::string> g_hostUrls;
static std::string g_lastHostUrl;
static bool g_hostOpenOk = true;

static bool hostOpenUrl(const std::string& url) {
    if (g_hostOpenOk) {
        g_hostUrls.push_back(url);
        g_lastHostUrl = url;
    }
    return g_hostOpenOk;
}

// 模拟用户在浏览器完成付款后 PayPal 重定向回本地端口（携带 tx token）
static void loopbackKick(const std::string& approveUrl) {
    static bool wsa = false;
    if (!wsa) {
        WSADATA wd;
        WSAStartup(MAKEWORD(2, 2), &wd);
        wsa = true;
    }
    const std::string needle = "return=http%3A%2F%2F127.0.0.1%3A";
    size_t p = approveUrl.find(needle);
    CHECK(p != std::string::npos);
    int port = atoi(approveUrl.c_str() + p + needle.size());
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(s != INVALID_SOCKET);
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((u_short)port);
    if (connect(s, (sockaddr*)&a, sizeof(a)) != 0) {
        closesocket(s);
        CHECK(!"loopback connect failed");
        return;
    }
    const char req[] =
        "GET /pp-return?tx=TXTEST&st=Completed&amt=36.00&cc=USD HTTP/1.0\r\n"
        "Host: 127.0.0.1\r\n\r\n";
    send(s, req, (int)strlen(req), 0);
    // send 后直接关闭不等响应：数据进监听 backlog，由随后的 pollEvent（pollTx）
    // accept+recv 处理；测试同线程 recv 会自死锁
    closesocket(s);
}

// 事件驱动一步跑通：start（开浏览器+回环监听）→ kick（模拟付款回跳）→ pollEvent 即刻验真
static pay::TransferOutcome ppRun(const pay::ChannelRequest& req, bool doKick) {
    pay::ChannelApi api = pay::channel::channelApi();
    pay::TransferOutcome oc = api.start(req);
    if (oc != pay::TransferOutcome::Pending) return oc;   // 未配置/开浏览器失败：即时终态
    if (doKick) loopbackKick(g_lastHostUrl);
    oc = api.pollEvent(req);
    api.stop();
    return oc;
}

static void testPaypalHostedFlow() {
    banner("paypal hosted: event-driven loopback tx + PDT verify matrix");

    clearMockEnvs();
    pay::channel::clearCredsForTest();
    pay::channel::setGatewayForTest(&ppGateway);  // PDT 验真走注入网关
    pay::channel::setOpenUrlForTest(&hostOpenUrl);

    pay::ChannelRequest req;
    req.kind = 1;
    req.plan = 0;
    req.amountCents = 3600;

    // ① 无 PDT 验真令牌 → 通道未配置：诚实 Fail（不开浏览器、零网关调用）
    {
        pay::channel::setNoDefaultPdtForTest(true);  // 禁用内嵌默认令牌
        pay::channel::PaypalCreds pc;
        pc.hostedButtonId = "WAGJNGGMCPWXY";
        pay::channel::setPaypalCredsForTest(pc);   // 仅按钮、无验真令牌
        g_hostUrls.clear();
        g_hostOpenOk = true;
        int before1 = pay::channel::gatewayCallCountForTest();
        CHECK(pay::channel::channelApi().start(req) == pay::TransferOutcome::Fail);
        CHECK(g_hostUrls.empty());
        CHECK_EQ_U64(pay::channel::gatewayCallCountForTest() - before1, 0u);  // 零网关
        pay::channel::setNoDefaultPdtForTest(false);
    }

    // ② 全凭据：webscr URL（return=127.0.0.1 回跳口 + rm=1）→ 付款回跳携带 tx →
    //    PDT 官方验真 SUCCESS 且四重校验通过 → Ok
    {
        pay::channel::PaypalCreds pc;
        pc.hostedButtonId = "WAGJNGGMCPWXY";
        pc.pdtIdentityToken = "TESTPDT";
        pay::channel::setPaypalCredsForTest(pc);
        g_pp.mode.clear();
        g_hostUrls.clear();
        int before2 = pay::channel::gatewayCallCountForTest();
        CHECK(ppRun(req, true) == pay::TransferOutcome::Ok);
        CHECK(g_hostUrls.size() == 1);
        {
            const std::string& u = g_hostUrls[0];
            CHECK(u.rfind(std::string("https:") + "/" + "/www.paypal.com/cgi-bin/webscr",
                          0) == 0);
            CHECK(u.find("cmd=_s-xclick") != std::string::npos);
            CHECK(u.find("hosted_button_id=WAGJNGGMCPWXY") != std::string::npos);
            CHECK(u.find("currency_code=USD") != std::string::npos);
            CHECK(u.find("amount=36.00") != std::string::npos);
            CHECK(u.find("invoice=FCC") != std::string::npos);
            CHECK(u.find("return=http%3A%2F%2F127.0.0.1%3A") != std::string::npos);
            CHECK(u.find("%2Fpp-return") != std::string::npos);
            CHECK(u.find("rm=1") != std::string::npos);
            CHECK(u.find("no_shipping=1") != std::string::npos);
            CHECK(u.find("charset=utf-8") != std::string::npos);
        }
        CHECK_EQ_U64(pay::channel::gatewayCallCountForTest() - before2, 1u);  // 仅 PDT 验真 1 次
        {
            pay::channel::LiveInfo li = pay::channel::liveInfo();
            CHECK(li.kind == 1);
            CHECK(!li.active);   // ppRun 已 stop
            CHECK(li.outTradeNo.rfind("FCC", 0) == 0);
        }
    }

    // ③~⑥ PDT 验真失败矩阵：FAIL 拒绝 / 金额不符 / invoice 不符 / HTTP 500 → 均 Fail
    {
        const char* modes[] = { "pdtfail", "amtbad", "invbad", "pdt500" };
        for (const char* m : modes) {
            g_pp.mode = m;
            CHECK(ppRun(req, true) == pay::TransferOutcome::Fail);
        }
        g_pp.mode.clear();
    }

    // ⑦ 无回跳（用户未付款）→ pollEvent 恒 Pending、按钮检测诚实 Unknown：绝不凭空落账
    {
        pay::ChannelApi api = pay::channel::channelApi();
        CHECK(api.start(req) == pay::TransferOutcome::Pending);
        CHECK(api.pollEvent(req) == pay::TransferOutcome::Pending);  // 无事件
        CHECK(api.check(req) == pay::TransferOutcome::Unknown);      // 无已捕获 tx
        api.stop();
    }

    // ⑧ 取消/结束会话：stop 后监听释放，pollEvent 恒 Pending（幂等可重入）
    {
        pay::ChannelApi api = pay::channel::channelApi();
        CHECK(api.start(req) == pay::TransferOutcome::Pending);
        api.stop();
        api.stop();
        CHECK(api.pollEvent(req) == pay::TransferOutcome::Pending);
    }

    // ⑨ 浏览器打开失败 → Fail（不进入等待）
    g_hostUrls.clear();
    g_hostOpenOk = false;
    CHECK(pay::channel::channelApi().start(req) == pay::TransferOutcome::Fail);
    CHECK(g_hostUrls.empty());
    g_hostOpenOk = true;

    // ⑩ FCC_PAY_CREDS_FILE JSON：hosted_button_id + pdt_identity_token 覆盖
    {
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        std::wstring path = std::wstring(tmp) + L"fcc_pay_creds_hosted_test.json";
        FILE* f = _wfopen(path.c_str(), L"wb");
        CHECK(f != nullptr);
        if (f) {
            fputs("{\"paypal\":{\"hosted_button_id\":\"XXTESTBTN01\","
                  "\"pdt_identity_token\":\"TESTPDT\"}}", f);
            fclose(f);
        }
        CHECK(pay::channel::loadCredentialsFromFile(path.c_str()));
        g_hostUrls.clear();
        CHECK(ppRun(req, true) == pay::TransferOutcome::Ok);
        CHECK(g_hostUrls.size() == 1);
        CHECK(g_hostUrls[0].find("hosted_button_id=XXTESTBTN01") != std::string::npos);
        DeleteFileW(path.c_str());
        pay::channel::clearCredsForTest();
    }

    // ⑪ 零配置（无 creds 覆盖）：内嵌默认按钮 + 内嵌默认 PDT 令牌生效
    pay::channel::setGatewayForTest(&ppGateway);  // 重置网关调用计数
    g_pp.mode = "defpdt";
    g_hostUrls.clear();
    CHECK(ppRun(req, true) == pay::TransferOutcome::Ok);
    CHECK(g_hostUrls.size() == 1);
    CHECK(g_hostUrls[0].find("hosted_button_id=WAGJNGGMCPWXY") != std::string::npos);
    CHECK(g_hostUrls[0].find("webscr") != std::string::npos);
    g_pp.mode.clear();

    pay::channel::setGatewayForTest(nullptr);
    pay::channel::setDelayForTest(nullptr);
    pay::channel::setOpenUrlForTest(nullptr);
    pay::channel::setPollParamsForTest(-1, -1);
    pay::channel::clearCredsForTest();
}

// =====================================================================================
// T22 mock env 注入点：FCC_PAY_MOCK_ALIPAY / FCC_PAY_MOCK_PAYPAL 端到端
// =====================================================================================
static void testMockEnvInjection() {
    banner("pay_channel mock env: FCC_PAY_MOCK_ALIPAY/FCC_PAY_MOCK_PAYPAL");

    clearMockEnvs();
    pay::channel::setGatewayForTest(nullptr);   // 内置 mockGateway（注入表为空时默认）

    pay::ChannelRequest req;
    req.kind = 0;
    req.plan = (int)pay::PayPlan::Year;
    req.amountCents = 3600;
    pay::ChannelApi api = pay::channel::channelApi();

    SetEnvironmentVariableA("FCC_PAY_MOCK_ALIPAY", "1");
    CHECK(pay::channel::mockAlipayEnabled());
    CHECK(api.start(req) == pay::TransferOutcome::Pending);              // 出码
    CHECK(api.check(req) == pay::TransferOutcome::Unknown);             // mock：第 1 次查无
    CHECK(api.check(req) == pay::TransferOutcome::Unknown);             // 第 2 次查无
    CHECK(api.check(req) == pay::TransferOutcome::Ok);                   // 第 3 次 TRADE_SUCCESS
    {
        pay::channel::LiveInfo li = pay::channel::liveInfo();
        CHECK(li.kind == 0);
        CHECK(li.qrSide > 0);
        CHECK(li.qrPayload.rfind(std::string("https:") + "/" + "/qr.alipay.com/mock",
                                 0) == 0);
        CHECK_EQ_U64(li.polls, 3u);  // mock：2 次查无 + 1 次成功（按钮检测计数）
    }
    api.stop();
    clearMockEnvs();
    CHECK(!pay::channel::mockAlipayEnabled());

    req.kind = 1;
    SetEnvironmentVariableA("FCC_PAY_MOCK_PAYPAL", "1");
    CHECK(pay::channel::mockPaypalEnabled());
    CHECK(api.start(req) == pay::TransferOutcome::Pending);             // mock：不开浏览器不监听
    CHECK(api.check(req) == pay::TransferOutcome::Ok);                  // mock 模拟即时回跳→PDT 回显
    {
        pay::channel::LiveInfo li = pay::channel::liveInfo();
        CHECK(li.kind == 1);
        CHECK(li.approveUrl.find("webscr") != std::string::npos);  // hosted 路径
        CHECK(li.outTradeNo.rfind("FCC", 0) == 0);                 // invoice 单号
    }
    api.stop();
    SetEnvironmentVariableA("FCC_PAY_MOCK", "1");
    CHECK(pay::channel::mockAlipayEnabled());
    CHECK(pay::channel::mockPaypalEnabled());
    clearMockEnvs();

    pay::channel::setPollParamsForTest(-1, -1);
}



// =====================================================================================
// T22 #2332 丙案：嵌入凭据装载（明文常量 + 密封主档私钥；真实密钥可用性）
// =====================================================================================
static void testEmbeddedCreds() {
    banner("embedded creds (plan-C): load + real-key usability + cross-key separation");
    using namespace pay::channel;
    pay::channel::clearCredsForTest();
    CHECK(pay::channel::loadEmbeddedCredentials());
    // app_id 明文常量值断言（直读头常量；主档私钥经行为断言验证）
    CHECK(strcmp(kCmAppIdEmb, "2021007111621297") == 0);
    CHECK(strncmp(kCmPrivPem, "-----BEGIN PRIVATE KEY-----", 27) == 0);
    CHECK(strncmp(kCmPubPemEmb, "-----BEGIN PUBLIC KEY-----", 26) == 0);
    // 私钥可用（生产 CNG 路径）：签名成功且长度 256
    std::string data = "embedded-creds-usability-check";
    std::vector<uint8_t> sig;
    CHECK(pay::channel::rsa::signSha256Pkcs1(kCmPrivPem,
          (const uint8_t*)data.data(), data.size(), sig));
    CHECK(sig.size() == 256);
    // 公钥可解析（SPKI RSA-2048）
    std::vector<uint8_t> derBytes;
    CHECK(pay::channel::pemToDer(kCmPubPemEmb, "-----BEGIN PUBLIC KEY-----", derBytes));
    pay::channel::der::RsaPublic rp;
    CHECK(pay::channel::der::parseSpkiRsa(derBytes.data(), derBytes.size(), rp));
    CHECK(rp.n.size() == 256 && rp.e.size() == 3);
    // 两把钥匙互验 FAIL（应用私钥签名 vs 支付宝平台公钥）——防复制粘贴错位
    CHECK(!pay::channel::rsa::verifySha256Pkcs1(kCmPubPemEmb,
           (const uint8_t*)data.data(), data.size(), sig.data(), sig.size()));
    pay::channel::clearCredsForTest();  // 复位全局状态
}

// =====================================================================================
// T23 #2332 限时免费策略：版本首数字0不计费；免费期成功捐赠者永不计费（内置规则）
// =====================================================================================
static void testVersion0Policy() {
    banner("version-0 free policy: no billing; successful donor => permanent free");
    // 版本判定纯函数（首数字=major）
    CHECK(pay::versionZeroStrTest("0.33.77"));
    CHECK(pay::versionZeroStrTest("0.0.0-x"));
    CHECK(!pay::versionZeroStrTest("1.2.13"));
    CHECK(!pay::versionZeroStrTest("10.0.0"));
    CHECK(!pay::versionZeroStrTest(nullptr));

    setup();
    pay::init();                                        // 首装 T0
    pay::setVersion0ForTest(1);                         // 模拟 0.x 构建=免费态
    relaunch(dayFT(800));                               // 账期 800d：正常模式应付 7200
    CHECK_EQ_U64(pay::oweCents(), 0);                   // 免费期不计费
    CHECK(!pay::badgeVisible());                        // 不提示（内置规则）
    CHECK(pay::applyYearlyPayment());                   // 主动付费=捐赠成功落账
    CHECK_EQ_U64(pay::paidCents(), 3600);               // 实付照常累计
    CHECK(pay::permFreeActive());                       // 成功捐赠者 → 立即永久免计费
    CHECK(pay::version0FreeActive());                   // 免费态（确认页捐赠提示分支）
    CHECK_EQ_U64(pay::lastPayBonusDays(), 0);           // 随机倍率提示不触发（界面无提示）
    // 回到计费态（fixture 版本 1.0.0）：免费期捐赠者仍然永不计费 —— 核心内置规则
    pay::setVersion0ForTest(-1);
    relaunch(dayFT(900));
    CHECK(pay::permFreeActive());                       // 成功页既有 perm 提示仍覆盖此分支
    CHECK(!pay::version0FreeActive());
    CHECK_EQ_U64(pay::oweCents(), 0);                   // 永久停止计费（冻结）
    CHECK(!pay::badgeVisible());
}

// =====================================================================================
// T25 #11336 计费状态显示优先级：永久停止 > 暂停剩余 > 限时免费不计费 > 正常计费
// =====================================================================================
static void testBillingStatusRank() {
    banner("billing status rank priority: perm > pause > version0-free > normal");

    // ① 计费态（fixture 版本 1.0.0）、无捐赠 → 正常计费
    setup();
    pay::init();
    relaunch(dayFT(0));
    CHECK_EQ_U64((uint64_t)pay::billingStatusRank(), 3u);

    // ② 限时免费态（0.x 构建）→ 不计费优先于"正常计费"
    pay::setVersion0ForTest(1);
    CHECK_EQ_U64((uint64_t)pay::billingStatusRank(), 2u);

    // ③ 免费期捐赠落账 → 立即永久停止计费（最高优先级）
    CHECK(pay::applyYearlyPayment());
    CHECK(pay::permFreeActive());
    CHECK_EQ_U64((uint64_t)pay::billingStatusRank(), 0u);

    // ④ 计费态捐赠（倍率 2 → 跨度 (365-0)*2=730，未超 730）→ 暂停计费
    setup();
    pay::setVersion0ForTest(-1);   // 回计费态（覆盖钩子不被 resetForTest 清除）
    pay::init();
    relaunch(dayFT(0));
    pay::setBonusRandomForTest(2);
    CHECK(pay::applyYearlyPayment());
    CHECK_EQ_U64(pay::pauseDaysRemaining(), 730u);
    CHECK_EQ_U64((uint64_t)pay::billingStatusRank(), 1u);

    pay::setBonusRandomForTest(-1);
    pay::setVersion0ForTest(-1);
}

// =====================================================================================
// T24 #11336 订单账本：持久化 + 启动补检测（支付宝服务端单查）+ 幂等/不确认保持
// =====================================================================================
static void testOrderLedgerRedetect() {
    banner("order ledger: persistence + startup redetect settle/detach/keep + idempotence");

    CHECK(pay::channel::mockKeyPairForTest(g_ali.privPem, g_ali.pubPem));
    pay::channel::AlipayCreds ac;
    ac.appId = "2026111122223333";
    ac.appPrivateKeyPkcs8Pem = g_ali.privPem;
    ac.alipayPublicKeyPem = g_ali.pubPem;
    pay::channel::setAlipayCredsForTest(ac);
    pay::channel::setGatewayForTest(&aliGateway);
    clearMockEnvs();

    setup();
    pay::init();

    // ① 通道 start 成功 → pending 订单登记并持久化（mock precreate）
    pay::ChannelRequest req;
    req.kind = 0;
    req.plan = (int)pay::PayPlan::Year;
    req.amountCents = 3600;
    pay::ChannelApi api = pay::channel::channelApi();
    g_ali.mode = "ok";
    CHECK(api.start(req) == pay::TransferOutcome::Pending);
    std::string no1 = pay::channel::liveInfo().outTradeNo;
    CHECK(!no1.empty());
    {
        std::vector<pay::OrderRec> pend;
        CHECK_EQ_U64((uint64_t)pay::orderListPending(pend), 1u);
        CHECK(pend[0].channel == 0);
        CHECK_EQ_U64(pend[0].amountCents, 3600u);
    }

    // ② 模拟重启后启动补检测：网关确认收款 → 落账 + settled
    relaunch(dayFT(5));
    g_ali.mode = "now";
    pay::channel::redetectPendingOrders();
    CHECK_EQ_U64(pay::paidCents(), 3600u);
    {
        std::vector<pay::OrderRec> all;
        pay::orderListAll(all);
        CHECK_EQ_U64((uint64_t)all.size(), 1u);
        CHECK(!all.empty() && all[0].status == 1);
    }

    // ③ 幂等：再次补检测不重复落账
    relaunch(dayFT(6));
    g_ali.mode = "now";
    pay::channel::redetectPendingOrders();
    CHECK_EQ_U64(pay::paidCents(), 3600u);

    // ④ 查无交易 → detached，不落账
    setup();
    pay::init();
    CHECK(pay::orderRegister("FCC20261026000001deadbeef", 0, 3600));
    g_ali.mode = "exhaust";
    relaunch(dayFT(7));
    pay::channel::redetectPendingOrders();
    CHECK_EQ_U64(pay::paidCents(), 0u);
    {
        std::vector<pay::OrderRec> all;
        pay::orderListAll(all);
        CHECK_EQ_U64((uint64_t)all.size(), 1u);
        CHECK(!all.empty() && all[0].status == 2);
    }

    // ⑤ 传输故障 → 保持 pending（不落账不误免）
    setup();
    pay::init();
    CHECK(pay::orderRegister("FCC20261026000002feedface", 0, 3600));
    g_ali.mode = "queryNetErr";
    relaunch(dayFT(8));
    pay::channel::redetectPendingOrders();
    CHECK_EQ_U64(pay::paidCents(), 0u);
    {
        std::vector<pay::OrderRec> pend;
        CHECK_EQ_U64((uint64_t)pay::orderListPending(pend), 1u);
    }

    // ⑥ PayPal 订单（重启无 tx，无服务端查询能力）→ 保持原状
    setup();
    pay::init();
    CHECK(pay::orderRegister("FCC20261026000003cafebabe", 1, 3600));
    relaunch(dayFT(9));
    pay::channel::redetectPendingOrders();
    CHECK_EQ_U64(pay::paidCents(), 0u);
    {
        std::vector<pay::OrderRec> pend;
        CHECK_EQ_U64((uint64_t)pay::orderListPending(pend), 1u);
    }

    // ⑦ UI 主动流程已落账（markSettled）→ 启动补检测跳过
    setup();
    pay::init();
    CHECK(pay::orderRegister("FCC20261026000004abcdef01", 0, 3600));
    CHECK(pay::orderMarkSettled("FCC20261026000004abcdef01"));   // UI 已落账路径的账本标记
    relaunch(dayFT(10));
    g_ali.mode = "now";
    pay::channel::redetectPendingOrders();                        // settled 跳过，不触网关
    CHECK_EQ_U64(pay::paidCents(), 0u);                           // 未落账（主动路径自己完成）
    {
        std::vector<pay::OrderRec> all;
        pay::orderListAll(all);
        CHECK_EQ_U64((uint64_t)all.size(), 1u);
        CHECK(!all.empty() && all[0].status == 1);
    }

    // ⑧ #11343 风主令：渲染线程只读内存快照；刷新走后台入口，账本变更即时可见
    {
        std::vector<pay::OrderRec> snap;
        pay::ledgerRefresh();                                   // 唯一允许扫注册表的刷新入口
        CHECK_EQ_U64((uint64_t)pay::ledgerSnapshot(snap), 1u);
        CHECK(!snap.empty() && strcmp(snap[0].orderNo, "FCC20261026000004abcdef01") == 0);
        CHECK(!snap.empty() && snap[0].status == 1);
    }
    {
        CHECK(pay::orderRegister("FCC20261026000005a5a5a5a5", 0, 3600));
        std::vector<pay::OrderRec> snap;
        pay::ledgerSnapshot(snap);
        CHECK_EQ_U64((uint64_t)snap.size(), 2u);                // 新登记即时进快照（免重扫）
        bool found = false;
        for (const auto& r : snap)
            if (strcmp(r.orderNo, "FCC20261026000005a5a5a5a5") == 0 && r.status == 0) found = true;
        CHECK(found);
        CHECK(pay::orderMarkDetached("FCC20261026000005a5a5a5a5"));
        snap.clear();
        pay::ledgerSnapshot(snap);
        found = false;
        for (const auto& r : snap)
            if (strcmp(r.orderNo, "FCC20261026000005a5a5a5a5") == 0 && r.status == 2) found = true;
        CHECK(found);                                           // 状态变更即时反映到快照
    }

    // ⑨ #11350 风主令：绑定本机硬件ID+账户名——注册表信息转移到别处不作数
    {
        setup();
        pay::init();
        CHECK(pay::orderRegister("FCC20261026000006b1nd1ng1", 0, 3600));   // 本机本账户写入
        std::vector<pay::OrderRec> v;
        CHECK_EQ_U64((uint64_t)pay::orderListAll(v), 1u);

        uint8_t foreign[16] = {};                              // 模拟"别的电脑"硬件指纹
        for (int i = 0; i < 16; i++) foreign[i] = (uint8_t)(0xA0 + i);
        pay::setHwidForTest(foreign);
        v.clear();
        CHECK_EQ_U64((uint64_t)pay::orderListAll(v), 0u);      // 他机记录读不出
        pay::ledgerRefresh();
        CHECK_EQ_U64(pay::ledgerSnapshot(v), 0u);              // 快照同样不认

        pay::setHwidForTest(nullptr);
        pay::setAccountNameForTest("otheruser");               // 模拟"别的账户"
        v.clear();
        CHECK_EQ_U64((uint64_t)pay::orderListAll(v), 0u);

        pay::setAccountNameForTest("");                        // 恢复本机本账户 → 又能认出
        v.clear();
        CHECK_EQ_U64((uint64_t)pay::orderListAll(v), 1u);
    }

    pay::channel::setGatewayForTest(nullptr);
}

// =====================================================================================
// T24 #11348 风主令：PayPal 重启补账（Transaction Search API 按 invoice 单号回查）
// =====================================================================================
static std::string g_ppsMode;   // ok/amount/pending/denied/empty/oauthFail

static std::string ppsInvoiceFromUrl(const std::string& url) {
    size_t p = url.find("invoice_number=");
    if (p == std::string::npos) return std::string();
    size_t e = url.find('&', p);
    return url.substr(p + 15, e == std::string::npos ? std::string::npos : e - (p + 15));
}

static int ppsGateway(const pay::channel::GatewayRequest& gr, std::string& body) {
    if (gr.url.find("/v1/oauth2/token") != std::string::npos) {
        if (g_ppsMode == "oauthFail") return 500;
        body = "{\"access_token\":\"TESTTOKEN\",\"token_type\":\"Bearer\"}";
        return 200;
    }
    if (gr.url.find("/v1/reporting/transactions") != std::string::npos) {
        if (g_ppsMode == "empty") { body = "{\"transaction_details\":[]}"; return 200; }
        const std::string inv = ppsInvoiceFromUrl(gr.url);
        const char* status = g_ppsMode == "pending" ? "Pending"
                           : g_ppsMode == "denied"  ? "Denied" : "Processed";
        const char* value  = g_ppsMode == "amount" ? "35.00" : "36.00";
        body = std::string("{\"transaction_details\":[{\"invoice_number\":\"") + inv +
               "\",\"status\":\"" + status + "\",\"gross_amount\":{\"currency_code\":\"USD\",\"value\":\"" +
               value + "\"}}]}";
        return 200;
    }
    return 404;
}

static int ppLedgerStatus(const char* no) {   // -1=账本里读不出这条
    std::vector<pay::OrderRec> v;
    pay::orderListAll(v);
    for (const auto& r : v)
        if (strcmp(r.orderNo, no) == 0) return r.status;
    return -1;
}

static void testPaypalRedetectSearch() {
    banner("paypal redetect (#11348): transaction search by invoice -> settle/keep/detach");
    const char* kNo = "FCC20261026000099ppsrch01";
    pay::channel::PaypalCreds pc;
    pc.clientId = "TESTCLIENTID";
    pc.clientSecret = "TESTSECRET";
    pay::channel::setPaypalCredsForTest(pc);
    pay::channel::setGatewayForTest(&ppsGateway);

    struct Case { const char* mode; int wantStatus; uint64_t wantPaid; };
    const Case cases[] = {
        { "ok",        1, 3600 },   // Processed + 金额币种相符 → 落账
        { "amount",    0, 0    },   // 金额不符 → 不落账，保持 pending
        { "pending",   0, 0    },   // Pending → 保持 pending
        { "denied",    2, 0    },   // 终态未付 → 置失联
        { "empty",     0, 0    },   // 检索无结果（索引延迟）→ 保持 pending
        { "oauthFail", 0, 0    },   // OAuth 故障 → 保持 pending，绝不凭空落账
    };
    unsigned day = 11;
    for (const auto& c : cases) {
        setup();
        pay::init();
        CHECK(pay::orderRegister(kNo, 1, 3600));
        g_ppsMode = c.mode;
        relaunch(dayFT(day++));
        pay::channel::redetectPendingOrders();
        CHECK_EQ_U64((uint64_t)ppLedgerStatus(kNo), (uint64_t)c.wantStatus);
        CHECK_EQ_U64(pay::paidCents(), c.wantPaid);
    }

    // 无 REST app 凭据 → 诚实跳过（零网关调用），保持 pending
    setup();
    pay::init();
    pay::channel::clearCredsForTest();
    CHECK(pay::orderRegister(kNo, 1, 3600));
    g_ppsMode = "ok";
    pay::channel::setGatewayForTest(&ppsGateway);   // 重置调用计数
    relaunch(dayFT(day++));
    pay::channel::redetectPendingOrders();
    CHECK_EQ_U64((uint64_t)pay::channel::gatewayCallCountForTest(), 0u);
    CHECK_EQ_U64((uint64_t)ppLedgerStatus(kNo), 0u);

    pay::channel::setGatewayForTest(nullptr);
    pay::channel::clearCredsForTest();
}

// =====================================================================================
// T25 #2332 风主令（tx 落盘）：PayPal 回跳 tx 获取即落盘，重启后直接 PDT 验真补账
// （仅内嵌 token，不依赖 REST 凭据）——落盘→重读可见→回查用落盘 tx→状态机矩阵
// =====================================================================================
static std::string g_ptMode;    // ok/denied/pending/amount/fail/neterr
static std::string g_ptLastTx;  // mock 网关收到的 tx（验证用的是落盘那份）
static const char* kPtInvoice = "FCC20261026000098txnpt01";   // 测试单号（mock invoice 回显用）

static int ptGateway(const pay::channel::GatewayRequest& gr, std::string& body) {
    if (gr.url.find("webscr") == std::string::npos) return 404;
    g_ptLastTx.clear();
    if (g_ptMode == "neterr") return 0;
    size_t p = gr.body.find("tx=");
    if (p != std::string::npos) {
        size_t e = gr.body.find('&', p);
        g_ptLastTx = gr.body.substr(p + 3, e == std::string::npos ? std::string::npos : e - (p + 3));
    }
    if (g_ptMode == "fail") { body = "FAIL"; return 200; }
    const char* status = g_ptMode == "denied" ? "Denied"
                       : g_ptMode == "pending" ? "Pending" : "Completed";
    const char* gross = g_ptMode == "amount" ? "35.00" : "36.00";
    body = std::string("SUCCESS\npayment_status=") + status + "\nmc_gross=" + gross +
           "\nmc_currency=USD\ninvoice=" + kPtInvoice + "\ntxn_id=" + g_ptLastTx + "\n";
    return 200;
}

static void testPaypalTxnRedetect() {
    banner("paypal txn persist (#2332): tx落盘即持久, 重启PDT验真 settle/detach/keep");
    const char* kNo2 = "FCC20261026000098txnpt01";
    pay::channel::clearCredsForTest();   // 无 REST 凭据：仅内嵌 PDT token 也要能补账
    pay::channel::setGatewayForTest(&ptGateway);

    struct Case { const char* mode; int wantStatus; uint64_t wantPaid; };
    const Case cases[] = {
        { "ok",      1, 3600 },  // SUCCESS+Completed+金额币种单号全符 → 落账
        { "denied",  2, 0    },  // SUCCESS+Denied 终态未达成 → 置失联
        { "pending", 0, 0    },  // SUCCESS+Pending 未定 → 保持 pending
        { "amount",  0, 0    },  // 金额不符 → 无法确认，不落账
        { "fail",    0, 0    },  // FAIL（PDT 查无）→ 保持 pending 下次再查
        { "neterr",  0, 0    },  // 传输故障 → 保持 pending
    };
    unsigned day = 21;
    for (const auto& c : cases) {
        setup();
        pay::init();
        CHECK(pay::orderRegister(kNo2, 1, 3600));
        CHECK(pay::orderSetTxn(kNo2, "TSTX0001"));   // #2332 tx 即刻落盘
        {   // 落盘后立即回读可见（解码 txn 区）
            std::vector<pay::OrderRec> v;
            pay::orderListAll(v);
            bool found = false;
            for (const auto& r : v)
                if (strcmp(r.orderNo, kNo2) == 0) {
                    found = true;
                    CHECK(strcmp(r.txn, "TSTX0001") == 0);
                }
            CHECK(found);
        }
        g_ptMode = c.mode;
        relaunch(dayFT(day++));
        pay::channel::redetectPendingOrders();
        if (c.mode != "neterr")
            CHECK(strcmp(g_ptLastTx.c_str(), "TSTX0001") == 0);  // 重启后用落盘 tx 回查
        CHECK_EQ_U64((uint64_t)ppLedgerStatus(kNo2), (uint64_t)c.wantStatus);
        CHECK_EQ_U64(pay::paidCents(), c.wantPaid);
    }

    // 幂等：已落账单再补检测不重复（settled 跳过，零网关调用）
    setup();
    pay::init();
    CHECK(pay::orderRegister(kNo2, 1, 3600));
    CHECK(pay::orderSetTxn(kNo2, "TSTX0002"));
    g_ptMode = "ok";
    relaunch(dayFT(day++));
    pay::channel::redetectPendingOrders();
    CHECK_EQ_U64(pay::paidCents(), 3600u);
    pay::channel::setGatewayForTest(&ptGateway);   // 重置调用计数
    relaunch(dayFT(day++));
    pay::channel::redetectPendingOrders();
    CHECK_EQ_U64((uint64_t)pay::channel::gatewayCallCountForTest(), 0u);
    CHECK_EQ_U64(pay::paidCents(), 3600u);

    // 无 tx 且无凭据（旧形态）→ 诚实跳过零调用，保持 pending
    setup();
    pay::init();
    pay::channel::clearCredsForTest();
    CHECK(pay::orderRegister(kNo2, 1, 3600));
    g_ptMode = "ok";
    pay::channel::setGatewayForTest(&ptGateway);
    relaunch(dayFT(day++));
    pay::channel::redetectPendingOrders();
    CHECK_EQ_U64((uint64_t)pay::channel::gatewayCallCountForTest(), 0u);
    CHECK_EQ_U64((uint64_t)ppLedgerStatus(kNo2), 0u);

    pay::channel::setGatewayForTest(nullptr);
}

// =====================================================================================
// T26 #2332 风主令：当日支付订单生成限 5 —— ordersTodayCount 内存快照按本地日期计数
// =====================================================================================
static uint64_t ftNowReal() {   // 机器真实当下（FILETIME UTC；当日计数测试锚点）
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

static void testOrdersTodayLimit() {
    banner("orders today limit (#2332): snapshot count by local date, boundary 5");
    setup();
    pay::init();
    const uint64_t now = ftNowReal();
    pay::setClockForTest(now);   // 落戳=真实当天 → 计入当日
    CHECK_EQ_U64((uint64_t)pay::ordersTodayCount(), 0u);   // setup 后账本干净
    char no[40];
    for (int i = 1; i <= 5; i++) {
        snprintf(no, sizeof(no), "FCC2026TESTTODAY%03daa", i);
        CHECK(pay::orderRegister(no, 0, 3600));            // 生成即登记（任何状态均计入）
    }
    pay::ledgerRefresh();                                  // 激活快照缓存（运行期=后台线程）
    CHECK_EQ_U64((uint64_t)pay::ordersTodayCount(), 5u);   // 达上限=UI 禁用确认（>=5）
    pay::setClockForTest(now + kDay);                      // "明天"生成 → 不计入当日
    CHECK(pay::orderRegister("FCC2026TESTTODAY99aa", 1, 3600));
    CHECK_EQ_U64((uint64_t)pay::ordersTodayCount(), 5u);
    pay::setClockForTest(now - kDay);                      // "昨天"生成 → 不计入当日
    CHECK(pay::orderRegister("FCC2026TESTTODAY98aa", 1, 3600));
    CHECK_EQ_U64((uint64_t)pay::ordersTodayCount(), 5u);
    pay::setClockForTest(now);                             // 第 6 笔当日单：计数准确无遗漏
    CHECK(pay::orderRegister("FCC2026TESTTODAY06aa", 0, 3600));
    CHECK_EQ_U64((uint64_t)pay::ordersTodayCount(), 6u);
    pay::resetForTest();
}

// =====================================================================================
// T27 #2625 风主令：站点订单上传/查询（fcc.zyfun.com API v1）
// —— 设备标识规范锚定 / 本地日配额(2次/日) / 传输失败回滚 / 服务器429 / 查询解析
// =====================================================================================
static int g_siteHttpCalls = 0;
static std::string g_siteLastUrl, g_siteLastBody, g_siteLastMethod;
static std::string g_siteLastToken;
static int g_siteStatus = 200;
static std::string g_siteResp = "{}";
static uint32_t g_siteLastTmo = 0;

static int fakeSiteHttp(const pay::site::HttpRequest& r, std::string& body) {
    g_siteHttpCalls++;
    g_siteLastUrl = r.url;
    g_siteLastBody = r.body;
    g_siteLastMethod = r.method;
    g_siteLastToken = r.visitToken;
    g_siteLastTmo = r.timeoutMs;
    body = g_siteResp;
    return g_siteStatus;
}

static bool allLowerHex64(const std::string& s) {
    if (s.size() != 64) return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

static void testPaySite() {
    banner("pay site (#2625): device id / daily quota / upload / query (http injected)");
    pay::site::setRegKeyForTest(L"Software\\fcc_pay_tests\\site");
    pay::site::setBaseForTest("https://site.test");
    pay::site::setHttpForTest(&fakeSiteHttp);
    pay::site::resetQuotaForTest();

    // ---- 1. 设备标识: 规范锚定 sha256(小写账户名 "|" hw16hex) → 64 小写 hex ----
    pay::setHwidForTest(nullptr);   // 恢复本机 hw（测试只验证恒定与规范形状）
    pay::setAccountNameForTest("alice");
    const std::string idAlice = pay::site::deviceId();
    CHECK(allLowerHex64(idAlice));
    CHECK(idAlice == pay::site::deviceId());   // 同参恒定
    {
        uint8_t hw[16];
        paycrypto::hwidFingerprint(hw);
        std::string mat = std::string("alice") + "|" + paycrypto::toHex(hw, sizeof(hw));
        uint8_t d[32];
        paycrypto::sha256((const uint8_t*)mat.data(), mat.size(), d);
        CHECK(idAlice == paycrypto::toHex(d, sizeof(d)));   // 钉死规范定义
    }
    pay::setAccountNameForTest("ALICE");   // 大小写归一后相同 → 同 id
    CHECK(pay::site::deviceId() == idAlice);
    pay::setAccountNameForTest("bob2");  // 换账户 → id 变化
    CHECK(pay::site::deviceId() != idAlice);
    pay::setAccountNameForTest("");

    // ---- 2. 上传: 仅已结算单、JSON 形状、accepted/total 解析 ----
    setup();
    pay::init();
    CHECK(pay::orderRegister("FCC2026PAYSITE01aa", 0, 3600));
    CHECK(pay::orderRegister("FCC2026PAYSITE02ab", 1, 3600));
    CHECK(pay::orderMarkSettled("FCC2026PAYSITE01aa"));
    pay::ledgerRefresh();
    g_siteHttpCalls = 0;
    g_siteStatus = 200;
    g_siteResp = "{\"id\":\"x\",\"accepted\":1,\"deduped\":0,\"total\":1}";
    auto up = pay::site::uploadSettled();
    CHECK(up.ok);
    CHECK_EQ_U64((uint64_t)up.accepted, 1u);
    CHECK_EQ_U64((uint64_t)up.total, 1u);
    CHECK(g_siteHttpCalls == 1);
    CHECK(g_siteLastMethod == "POST");
    CHECK(g_siteLastUrl == "https://site.test/api/v1/orders");
    CHECK(g_siteLastTmo == 0);   // 订单路径默认超时(生产 10s; 遥测才带 3s, #12413 风主令)
    CHECK(g_siteLastBody.find("\"FCC2026PAYSITE01aa\"") != std::string::npos);   // 已结算单在内
    CHECK(g_siteLastBody.find("FCC2026PAYSITE02ab") == std::string::npos);       // pending 不上传
    CHECK(g_siteLastBody.find("\"id\":\"") != std::string::npos);

    // ---- 2b. 防伪签名(#12402): body 每单带 64hex sig; 与 orderSigForTest 同参重算一致 ----
    {
        const char* p = strstr(g_siteLastBody.c_str(), "\"sig\":\"");
        CHECK(p != nullptr);
        if (p) {
            std::string sig(p + 7, 64);
            CHECK(allLowerHex64(sig));
            // 已知单: no=FCC2026PAYSITE01aa ch=0 amt=3600 txn=""(未调 orderSetTxn)
            long long at = 0;
            if (const char* q = strstr(g_siteLastBody.c_str(), "\"at\":"))
                sscanf(q + 5, "%lld", &at);
            CHECK(at > 0);
            CHECK(sig == pay::site::orderSigForTest("FCC2026PAYSITE01aa", 0, 3600, at, ""));
            // 规范形状: 异参异签名 / 同参恒定
            CHECK(pay::site::orderSigForTest("FCC20261108000000deadbe01", 0, 3600, 1794110000, "T1")
               != pay::site::orderSigForTest("FCC20261108000000deadbe02", 0, 3600, 1794110000, "T1"));
            CHECK(pay::site::orderSigForTest("FCC20261108000000deadbe01", 0, 3600, 1794110000, "T1")
               == pay::site::orderSigForTest("FCC20261108000000deadbe01", 0, 3600, 1794110000, "T1"));
        }
    }

    // ---- 3. 上报标记(#12411): 成功后注册表标记, 严格避免重复上传 ----
    // (第 2 节 FCC2026PAYSITE01aa 已成功上报并被标记)
    pay::site::resetQuotaForTest();
    g_siteHttpCalls = 0;
    up = pay::site::uploadSettled();
    CHECK(up.ok && !up.quotaHit);
    CHECK(g_siteHttpCalls == 0);   // 无待上报单: 零网络零配额
    {
        std::vector<pay::OrderRec> led;
        pay::ledgerSnapshot(led);
        bool found = false;
        for (const auto& r : led)
            if (strcmp(r.orderNo, "FCC2026PAYSITE01aa") == 0) {
                found = true;
                CHECK(r.status == 1 && r.uploaded == 1);   // 快照带已上报标记
            }
        CHECK(found);
    }
    // 新结算单 → 重新进入待传队列; 本地配额 2 次/日, 第 3 次本地拦截零网络
    CHECK(pay::orderRegister("FCC2026PAYSITE03ab", 0, 3600));
    CHECK(pay::orderMarkSettled("FCC2026PAYSITE03ab"));
    pay::ledgerRefresh();
    g_siteResp = "{\"id\":\"x\",\"accepted\":1,\"deduped\":0,\"total\":1}";
    up = pay::site::uploadSettled();                        // 耗 1 次
    CHECK(up.ok && !up.quotaHit && g_siteHttpCalls == 1);
    up = pay::site::uploadSettled();                        // 已标记: 零网络不耗次
    CHECK(up.ok && !up.quotaHit && g_siteHttpCalls == 1);
    CHECK(pay::orderRegister("FCC2026PAYSITE04cd", 1, 3600));
    CHECK(pay::orderMarkSettled("FCC2026PAYSITE04cd"));
    pay::ledgerRefresh();
    up = pay::site::uploadSettled();                        // 耗 2 次
    CHECK(up.ok && g_siteHttpCalls == 2);
    CHECK(pay::orderRegister("FCC2026PAYSITE05ef", 0, 3600));
    CHECK(pay::orderMarkSettled("FCC2026PAYSITE05ef"));
    pay::ledgerRefresh();
    up = pay::site::uploadSettled();
    CHECK(up.quotaHit && !up.ok && g_siteHttpCalls == 2);   // 本地拦截: 网络零调用

    // ---- 4. 失败不标记: 传输失败(0)回滚不计次, 单仍待传; 成功后标记 ----
    pay::site::resetQuotaForTest();
    g_siteStatus = 0;
    up = pay::site::uploadSettled();                        // FCC...05ef 仍在队列
    CHECK(!up.ok && !up.quotaHit);
    CHECK(g_siteHttpCalls == 3);
    g_siteStatus = 200;
    up = pay::site::uploadSettled();                        // 回滚生效: 配额未被占
    CHECK(up.ok);
    CHECK(g_siteHttpCalls == 4);
    up = pay::site::uploadSettled();                        // 成功已标记: 零网络
    CHECK(up.ok && g_siteHttpCalls == 4);

    // ---- 5. 查询: count/paid_at 解析、GET 形态、查询配额独立 ----
    pay::site::resetQuotaForTest();
    g_siteStatus = 200;
    g_siteResp = "{\"id\":\"x\",\"count\":2,\"paid_at\":[100,200]}";
    auto qr = pay::site::queryOrders();
    CHECK(qr.ok);
    CHECK_EQ_U64((uint64_t)qr.count, 2u);
    CHECK(qr.paidAt.size() == 2 && qr.paidAt[0] == 100 && qr.paidAt[1] == 200);
    CHECK(g_siteLastMethod == "GET");
    CHECK(g_siteLastUrl.rfind("https://site.test/api/v1/orders?id=", 0) == 0);
    CHECK(g_siteLastUrl.size() > strlen("https://site.test/api/v1/orders?id="));
    qr = pay::site::queryOrders();
    CHECK(qr.ok);
    qr = pay::site::queryOrders();
    CHECK(qr.quotaHit && !qr.ok);   // 查询第 3 次: 本地拦截

    // ---- 6. 访问令牌/URL(#12400)；#12415 跳转不限次 ----
    //      （可逆性由部署侧 mktoken -in 解密回 id|marker 端到端验证） ----
    pay::site::setBaseForTest(nullptr);   // 恢复默认域名
    std::string url = pay::site::visitUrl();
    CHECK(url.rfind("https://fcc.zyfun.com/?v=", 0) == 0);
    std::string tok = url.substr(strlen("https://fcc.zyfun.com/?v="));
    CHECK(tok.size() >= 140 && tok.size() <= 200);   // iv12+ct81+tag16 → b64≈144
    bool b64ok = !tok.empty();
    for (char c : tok)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_'))
            b64ok = false;
    CHECK(b64ok);
    CHECK(pay::site::visitUrl() != url);       // 每次随机 iv → 令牌不重复
    CHECK(pay::site::visitUrl() != url);       // #12415: 不限次数, 始终有效 URL

    // ---- 收尾: 恢复默认（防污染后续测试与真实注册表） ----
    pay::site::resetQuotaForTest();
    pay::site::setHttpForTest(nullptr);
    pay::site::setRegKeyForTest(nullptr);
    pay::site::setBaseForTest(nullptr);
    pay::resetForTest();
}

// =====================================================================================
// T28 #2625 风主令(#12413)：安装/活跃遥测 — 3s 双超时 / active 周期规则 /
// 当日至多 1 次尝试（宁错过不多发）/ 异步路径测试禁用
// =====================================================================================
static void testPayTelemetry() {
    banner("pay telemetry (#12413): send shape / 3s timeout / active rules");
    pay::site::setRegKeyForTest(L"Software\\fcc_pay_tests\\site");
    pay::site::setBaseForTest("https://site.test");
    pay::site::setHttpForTest(&fakeSiteHttp);
    pay::site::resetQuotaForTest();
    pay::setAccountNameForTest("alice");

    // ---- 1. telemetrySend: POST 形状 + 遥测 3s 超时(风主令: 活跃 3s/订单 10s) ----
    g_siteHttpCalls = 0;
    g_siteStatus = 200;
    CHECK(pay::site::telemetrySend("install", "0.35.24", "zh-CN"));
    CHECK(g_siteHttpCalls == 1);
    CHECK(g_siteLastMethod == "POST");
    CHECK(g_siteLastUrl == "https://site.test/api/v1/telemetry");
    CHECK(g_siteLastTmo == 3000);   // 遥测 3s
    CHECK(g_siteLastBody.find("\"event\":\"install\"") != std::string::npos);
    CHECK(g_siteLastBody.find("\"ver\":\"0.35.24\"") != std::string::npos);
    CHECK(g_siteLastBody.find("\"lang\":\"zh-CN\"") != std::string::npos);

    // ---- 2. active: 首日发送 1 次; 同日再调不发(try 标记, 宁错过不多发) ----
    g_siteHttpCalls = 0;
    CHECK(pay::site::telemetryActive("0.35.24", "zh-CN"));
    CHECK(g_siteHttpCalls == 1);
    CHECK(g_siteLastBody.find("\"event\":\"active\"") != std::string::npos);
    CHECK(pay::site::telemetryActive("0.35.24", "zh-CN"));
    CHECK(g_siteHttpCalls == 1);   // 当日已尝试: 零网络

    // ---- 3. 超时当日不重发(风主令): 传输失败后当日再调仍零网络 ----
    pay::site::resetQuotaForTest();   // 清标记模拟新的一天
    g_siteStatus = 0;                  // 传输层失败(超时)
    CHECK(!pay::site::telemetryActive("0.35.24", "zh-CN"));
    CHECK(g_siteHttpCalls == 2);
    g_siteStatus = 200;
    CHECK(pay::site::telemetryActive("0.35.24", "zh-CN"));
    CHECK(g_siteHttpCalls == 2);   // 失败当日已记 try: 不重发

    // ---- 4. 异步路径测试禁用(PAY_TESTS 确定性: 不产生网络调用) ----
    pay::site::resetQuotaForTest();
    pay::site::telemetrySendAsync("install", "0.35.24", "zh-CN");
    pay::site::telemetryActiveAsync("0.35.24", "zh-CN");
    CHECK(g_siteHttpCalls == 2);

    pay::site::resetQuotaForTest();
    pay::site::setHttpForTest(nullptr);
    pay::site::setRegKeyForTest(nullptr);
    pay::site::setBaseForTest(nullptr);
    pay::setAccountNameForTest("");
}

// =====================================================================================
// T29 #2800 风主令：分享程序 — 嵌入令牌(可逆加密禁明文) / 安装上报(once防重 /
// 防伪拒绝) / 汇总合并拉取(一次请求分享+订单, URL 零 ident 明文)
// =====================================================================================
static bool isB64UrlChr(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_';
}

static void testPayShare() {
    banner("pay share (#2800): embed token / report once / summary merged fetch");
    pay::site::setRegKeyForTest(L"Software\\fcc_pay_tests\\site");
    pay::site::setBaseForTest("https://site.test");
    pay::site::setHttpForTest(&fakeSiteHttp);
    pay::site::resetQuotaForTest();
    pay::setHwidForTest(nullptr);

    // ---- 1. 嵌入令牌: b64url 形状 / 无 ident 明文(安全红线) / 随机 iv 不重复 ----
    pay::setAccountNameForTest("alice");
    const std::string idSharer = pay::site::deviceId();
    std::string emb = pay::site::shareEmbedToken();
    CHECK(!emb.empty());
    CHECK(emb.size() >= 140 && emb.size() <= 200);   // iv12+ct81+tag16 → b64≈146
    bool b64ok = true;
    for (char c : emb)
        if (!isB64UrlChr(c)) b64ok = false;
    CHECK(b64ok);
    CHECK(emb.find(idSharer) == std::string::npos);  // 红线: 令牌内无 ident 明文
    CHECK(pay::site::shareEmbedToken() != emb);      // 随机 iv → 每次不同

    // ---- 2. 上报: 报告令牌 POST /api/v1/share + X-Visit-Token(安装者) + 3s ----
    pay::setAccountNameForTest("bob");
    const std::string idInstaller = pay::site::deviceId();
    CHECK(idInstaller != idSharer);
    g_siteHttpCalls = 0;
    g_siteStatus = 200;
    g_siteResp = "{\"ok\":true,\"dup\":false}";
    CHECK(pay::site::shareReport(emb.c_str()));
    CHECK(g_siteHttpCalls == 1);
    CHECK(g_siteLastMethod == "POST");
    CHECK(g_siteLastUrl == "https://site.test/api/v1/share");
    CHECK(g_siteLastTmo == 3000);
    CHECK(!g_siteLastToken.empty() && g_siteLastToken != emb);   // 安装者访问令牌
    CHECK(g_siteLastBody.find(idSharer) == std::string::npos);   // 红线: body 无明文
    CHECK(g_siteLastBody.find(idInstaller) == std::string::npos);
    CHECK(g_siteLastBody.rfind("{\"t\":\"", 0) == 0);            // {"t":"<b64url>"}

    // ---- 3. once 标记: 成功后终身不再发(服务端全局去重兜底) ----
    g_siteHttpCalls = 0;
    CHECK(pay::site::shareReport(emb.c_str()));
    CHECK(g_siteHttpCalls == 0);

    // ---- 4. 服务端 dup 应答也视为完成(ok=true) ----
    pay::site::resetQuotaForTest();
    g_siteHttpCalls = 0;
    g_siteResp = "{\"ok\":true,\"dup\":true}";
    CHECK(pay::site::shareReport(emb.c_str()));
    CHECK(g_siteHttpCalls == 1);
    g_siteHttpCalls = 0;
    CHECK(pay::site::shareReport(emb.c_str()));
    CHECK(g_siteHttpCalls == 0);   // dup 后同样 once

    // ---- 5. 失败不置 once: 网络失败/ok=false 下次可重试 ----
    pay::site::resetQuotaForTest();
    g_siteHttpCalls = 0;
    g_siteStatus = 0;              // 传输失败
    CHECK(!pay::site::shareReport(emb.c_str()));
    CHECK(g_siteHttpCalls == 1);
    g_siteStatus = 200;
    g_siteResp = "{\"ok\":false}"; // 服务器拒绝(坏令牌/错误等)
    CHECK(!pay::site::shareReport(emb.c_str()));
    CHECK(g_siteHttpCalls == 2);

    // ---- 6. 防伪拒绝(零网络): 乱串 / 访问令牌冒充(marker 不符) / 自我分享 ----
    g_siteHttpCalls = 0;
    CHECK(!pay::site::shareReport("garbage"));
    CHECK(!pay::site::shareReport(""));
    CHECK(!pay::site::shareReport(nullptr));
    pay::site::setBaseForTest(nullptr);   // visitUrl 需真实域名形态
    std::string vurl = pay::site::visitUrl();
    std::string vtok =
        vurl.substr(strlen("https://fcc.zyfun.com/?v="));
    pay::site::setBaseForTest("https://site.test");
    CHECK(!pay::site::shareReport(vtok.c_str()));   // fccweb-visit-v1 ≠ share-v1
    pay::setAccountNameForTest("alice");            // sharer==installer → 拒绝
    CHECK(!pay::site::shareReport(pay::site::shareEmbedToken().c_str()));
    pay::setAccountNameForTest("bob");
    CHECK(g_siteHttpCalls == 0);                    // 全部本地拒绝零网络

    // ---- 7. 汇总合并拉取: GET /api/v1/summary 仅令牌头, URL 零 ident; 快照 ----
    pay::site::resetQuotaForTest();
    g_siteStatus = 200;
    g_siteResp = "{\"orders\":3,\"shares\":5}";
    CHECK(pay::site::fetchSummary());
    CHECK(g_siteHttpCalls == 1);
    CHECK(g_siteLastMethod == "GET");
    CHECK(g_siteLastUrl.rfind("https://site.test/api/v1/summary", 0) == 0);   // 无 ?id=（#13745 起带 ?since= 增量游标）
    CHECK(g_siteLastUrl.find(idInstaller) == std::string::npos);  // 红线: URL 零明文
    CHECK(!g_siteLastToken.empty());
    CHECK(g_siteLastTmo == 3000);
    auto sum = pay::site::lastSummary();
    CHECK(sum.ok);
    CHECK_EQ_U64((uint64_t)sum.orders, 3u);
    CHECK_EQ_U64((uint64_t)sum.shares, 5u);

    // ---- 8. 汇总走愿望独立配额通道(w=20/日): 与订单查询 q(2/日)互不依赖; 传输失败回滚 ----
    pay::site::resetQuotaForTest();      // 各通道清零
    g_siteHttpCalls = 0;
    g_siteStatus = 0;
    CHECK(!pay::site::fetchSummary());                  // 传输失败: w 回滚不占额 (call1)
    g_siteStatus = 200;
    CHECK(!pay::site::queryOrders().quotaHit);          // q=1 (call2)
    CHECK(!pay::site::queryOrders().quotaHit);          // q=2 (call3)
    CHECK(pay::site::queryOrders().quotaHit);           // q 尽: 本地拦截零网络
    CHECK(g_siteHttpCalls == 3);
    CHECK(pay::site::fetchSummary());                   // w=1: q 已尽，summary 独立跑通 (call4)
    CHECK(g_siteHttpCalls == 4);
    for (int i = 0; i < 19; ++i) CHECK(pay::site::fetchSummary());   // w=2..20 (calls5..23)
    CHECK(!pay::site::fetchSummary());                  // w 尽: 本地拦截零网络
    CHECK(g_siteHttpCalls == 23);
    sum = pay::site::lastSummary();
    CHECK(sum.ok && sum.orders == 3);    // 旧快照保持(失败未覆盖)

    // ---- 9. 异步路径测试禁用(PAY_TESTS 确定性) ----
    pay::site::resetQuotaForTest();
    pay::site::shareReportAsync(emb.c_str());
    pay::site::fetchSummaryAsync();
    CHECK(g_siteHttpCalls == 23);

    pay::site::resetQuotaForTest();
    pay::site::setHttpForTest(nullptr);
    pay::site::setRegKeyForTest(nullptr);
    pay::site::setBaseForTest(nullptr);
    pay::setAccountNameForTest("");
}

// =====================================================================================
// T25 愿望星暂停计费（#13745）：星数≥5 冻结计费时钟，解冻后账期不补暂停天数；
//     与捐赠暂停重叠时只入账一次（不重复计入）
// =====================================================================================
static void testWishStarPauseBilling() {
    banner("wish star billing pause (#13745)");
    setup();
    pay::init();
    relaunch(dayFT(400));                    // 满首年 → 已有欠费 3600（暂停不清旧账）
    CHECK_EQ_U64(pay::oweCents(), 3600);
    CHECK(pay::billingStatusRank() == 3);

    pay::wishStarsUpdate(5);                 // 达标 → 暂停计费（附加条件：停止累积，不抹欠费）
    CHECK_EQ_U64(pay::wishStars(), 5);
    CHECK(pay::wishPauseActive());
    CHECK_EQ_U64(pay::oweCents(), 3600);
    CHECK(pay::billingStatusRank() == 1);

    relaunch(dayFT(800));                    // 暂停期内重启：星数持久化，账期冻结在起点
    CHECK_EQ_U64(pay::wishStars(), 5);
    CHECK_EQ_U64(pay::oweCents(), 3600);     // 400..800 的 400 天未计费

    pay::wishStarsUpdate(4);                 // 跌破 → 结束冻结（暂停天数不补入账）
    relaunch(dayFT(1130));                   // 解冻后推进：账期 = 400 + (1130-800) = 730 天
    CHECK_EQ_U64(pay::oweCents(), 7200);     // 无暂停则此时刻应为 10800（1130 天）→ 证明暂停生效
    CHECK(!pay::wishPauseActive());

    // 与其他不计费条件共存：永久免费优先（星数不影响 permFree 语义）
    setup();
    pay::init();
    relaunch(dayFT(30));
    pay::setBonusRandomForTest(10);          // 捐赠倍率 10 → 跨度 >730 天 = 永久停止计费
    CHECK(pay::applyYearlyPayment());
    CHECK(pay::permFreeActive());
    pay::wishStarsUpdate(3);
    CHECK(pay::permFreeActive());            // 星数变化不破坏永久免费
    CHECK_EQ_U64(pay::oweCents(), 0);

    // 捐赠暂停与愿望星暂停重叠：入账一次（账期不因重叠被多算）
    setup();
    pay::init();
    relaunch(dayFT(182));
    CHECK_EQ_U64(pay::oweCents(), 0);        // 首年内无应付
    pay::setBonusRandomForTest(2);
    CHECK(pay::applyYearlyPayment());        // 捐赠暂停 [T182, T548)
    CHECK_EQ_U64(pay::lastPayBonusDays(), 366);
    pay::wishStarsUpdate(5);                 // 星暂停与捐赠暂停重叠（起点同为 T182）
    relaunch(dayFT(700));                    // 捐赠到期后星仍≥5 → 继续冻结
    CHECK_EQ_U64(pay::oweCents(), 0);
    pay::wishStarsUpdate(3);                 // 解冻：入账只到捐赠终点 T548（重叠不重复计）
    relaunch(dayFT(701));
    CHECK_EQ_U64(pay::oweCents(), 0);        // 账期 = 701-548 = 153 天 < 365 → 无应付
    relaunch(dayFT(920));                    // 解冻后账期正常推进
    CHECK_EQ_U64(pay::oweCents(), 3600);     // 920-548 = 372 天满一年 → 应付一笔
}

// =====================================================================================
// T26 愿望树同步与动作（#13745）：汇总合并拉取增量、墓碑删子树、游标推进/dmore 保留、
//     动作结果映射、文本 2048 字节截断、注册表持久化
// =====================================================================================
static void testPayWish() {
    banner("pay wish (#13745): summary delta merge / actions / truncate / persist");
    pay::site::setRegKeyForTest(L"Software\\fcc_pay_tests\\site");
    pay::site::setBaseForTest("https://site.test");
    pay::site::setHttpForTest(&fakeSiteHttp);
    pay::site::resetQuotaForTest();
    g_siteStatus = 200;

    // ---- 1. 汇总合并拉取：uid/stars + 增量行（窗口根 + 子节点） ----
    g_siteResp = "{\"orders\":2,\"shares\":1,\"uid\":7,\"stars\":5,"
                 "\"wish\":{\"rows\":[[100,0,2,3,\"root wish\",1700,false,true],"
                 "[101,100,1,1,\"child wish\",1701,false,true]],"
                 "\"more\":true,\"end\":30,\"now\":1795123456,\"dmore\":false}}";
    CHECK(pay::site::fetchSummary());
    auto sum = pay::site::lastSummary();
    CHECK(sum.ok && sum.uid == 7 && sum.stars == 5);
    auto w = pay::site::wishSnapshot();
    CHECK(w.ok && w.nodes.size() == 2);
    CHECK(w.nodes[0].id == 100 && w.nodes[0].inWindow);
    CHECK(w.nodes[1].id == 101 && w.nodes[1].parent == 100);
    CHECK(w.more && w.rankEnd == 30 && w.syncAt == 1795123456);
    CHECK(g_siteLastUrl.find("/api/v1/summary?since=0") != std::string::npos);

    // ---- 2. 增量：墓碑删除整棵子树；窗口外根保留但不渲染 ----
    pay::site::resetQuotaForTest();
    g_siteResp = "{\"orders\":2,\"shares\":1,\"uid\":7,\"stars\":4,"
                 "\"wish\":{\"rows\":[[101,100,0,0,\"child wish\",1702,true,false],"
                 "[200,0,1,1,\"other root\",1703,false,false]],"
                 "\"more\":true,\"end\":30,\"now\":1795123500,\"dmore\":false}}";
    CHECK(pay::site::fetchSummary());
    w = pay::site::wishSnapshot();
    CHECK(w.nodes.size() == 2);              // 101 已删（连同其子树），100/200 保留
    CHECK(w.nodes[0].id == 100 && w.nodes[0].inWindow);
    CHECK(w.nodes[1].id == 200 && !w.nodes[1].inWindow);
    CHECK_EQ_U64(w.stars, 4);
    CHECK_EQ_U64(w.syncAt, 1795123500);
    CHECK(g_siteLastUrl.find("since=1795123456") != std::string::npos);   // 按时间差异增量

    // ---- 3. dmore=true：增量未传完 → 游标保留（下次续传） ----
    pay::site::resetQuotaForTest();
    g_siteResp = "{\"orders\":2,\"shares\":1,\"uid\":7,\"stars\":4,"
                 "\"wish\":{\"rows\":[],\"more\":true,\"end\":30,\"now\":1795123600,\"dmore\":true}}";
    CHECK(pay::site::fetchSummary());
    CHECK_EQ_U64(pay::site::wishSnapshot().syncAt, 1795123500);

    // ---- 4. 显示更多：按已拉取排名 rankEnd 续传 ----
    pay::site::resetQuotaForTest();
    g_siteResp = "{\"uid\":7,\"stars\":4,"
                 "\"wish\":{\"rows\":[[300,0,1,1,\"more root\",1710,false,true]],"
                 "\"more\":false,\"end\":35,\"now\":1795123700,\"dmore\":false}}";
    CHECK(pay::site::wishPullMore());
    CHECK(g_siteLastUrl.find("/api/v1/wish?rank=30") != std::string::npos);
    w = pay::site::wishSnapshot();
    CHECK(!w.more && w.rankEnd == 35 && w.nodes.size() == 3);

    // ---- 4b. "显示更多"周限（本地 mw<10）：第11次拒绝且零网络 ----
    pay::site::resetQuotaForTest();
    g_siteResp = "{\"uid\":7,\"stars\":4,"
                 "\"wish\":{\"rows\":[],\"more\":false,\"end\":35,\"now\":1795123800,\"dmore\":false}}";
    for (int i = 0; i < 10; i++) CHECK(pay::site::wishPullMore());
    CHECK(!pay::site::wishMoreAllowed());
    int moreBefore = g_siteHttpCalls;
    CHECK(!pay::site::wishPullMore());
    CHECK(g_siteHttpCalls == moreBefore);   // 本地周限拒绝：不发请求
    CHECK(pay::site::fetchSummary());       // 合并拉取走 w 通道，不受周限影响

    // ---- 5. 动作：发布/支持/否定/审查返还/无星/服务端429/传输失败 ----
    pay::site::resetQuotaForTest();
    int callsBefore = g_siteHttpCalls;
    CHECK(pay::site::wishPerform(pay::site::WishPublish, 0, "") == pay::site::WishBadText);
    CHECK(g_siteHttpCalls == callsBefore);   // 空文本零网络

    g_siteResp = "{\"stars\":3,\"wish_id\":500,\"rejected\":false}";
    CHECK(pay::site::wishPerform(pay::site::WishPublish, 0, "new root wish") == pay::site::WishOK);
    CHECK(g_siteLastMethod == "GET" && g_siteLastUrl.find("/api/v1/wish?rank=0") != std::string::npos);   // 成功后自动增量回拉
    w = pay::site::wishSnapshot();
    CHECK_EQ_U64(w.stars, 3);
    CHECK_EQ_U64(w.lastWishId, 500);
    CHECK(w.lastCode == pay::site::WishOK);

    g_siteResp = "{\"stars\":4,\"rejected\":true,\"message\":\"review rejected\"}";
    CHECK(pay::site::wishPerform(pay::site::WishSplit, 100, "unsuitable wish") == pay::site::WishRejected);
    CHECK(g_siteLastMethod == "POST" && g_siteLastBody.find("\"a\":\"split\"") != std::string::npos);     // 拒绝不回拉，POST 形状可见
    CHECK_EQ_U64(pay::site::wishSnapshot().stars, 4);   // 审查拒绝 → 星返还（服务端计数回升）

    g_siteStatus = 400;
    g_siteResp = "{\"error\":\"no_star\",\"message\":\"x\"}";
    CHECK(pay::site::wishPerform(pay::site::WishSupport, 100, "") == pay::site::WishNoStar);
    g_siteStatus = 429;
    CHECK(pay::site::wishPerform(pay::site::WishNegate, 100, "") == pay::site::WishQuota);
    g_siteStatus = 500;
    CHECK(pay::site::wishPerform(pay::site::WishSupport, 100, "") == pay::site::WishTransport);
    g_siteStatus = 0;                       // 传输失败：动作无本地配额，无需回滚
    CHECK(pay::site::wishPerform(pay::site::WishNegate, 100, "") == pay::site::WishTransport);
    g_siteStatus = 200;
    g_siteResp = "{\"stars\":2,\"rejected\":false}";
    CHECK(pay::site::wishPerform(pay::site::WishSupport, 100, "") == pay::site::WishOK);

    // ---- 5b. 动作不受次数限制：连续12次发布均发请求且全部成功 ----
    pay::site::resetQuotaForTest();
    g_siteResp = "{\"stars\":0,\"rejected\":false}";
    int actBefore = g_siteHttpCalls;
    for (int i = 0; i < 12; i++)
        CHECK(pay::site::wishPerform(pay::site::WishPublish, 0, "wish text ok") == pay::site::WishOK);
    CHECK(g_siteHttpCalls == actBefore + 24);   // POST + 成功后增量回拉 GET 各一次

    // ---- 5c. 大模型不可用→服务端暂存（WishQueued）：星数更新、无回拉 ----
    pay::site::resetQuotaForTest();
    int qBefore = g_siteHttpCalls;
    g_siteResp = "{\"stars\":3,\"queued\":true}";
    CHECK(pay::site::wishPerform(pay::site::WishPublish, 0, "queued wish") == pay::site::WishQueued);
    CHECK(g_siteHttpCalls == qBefore + 1);   // 仅 POST（暂存无新行，不回拉）
    {
        pay::site::WishSnapshot s = pay::site::wishSnapshot();
        CHECK(s.stars == 3 && s.lastCode == pay::site::WishQueued);
    }

    // ---- 5d. #13958：negate 反对垃圾 refund+notice 透传 / rejected notice 透传 / 无 notice 清空 ----
    pay::site::resetQuotaForTest();
    g_siteResp = "{\"stars\":3,\"refund\":true,\"notice\":\"junk confirmed, star refunded +1 bonus\"}";
    CHECK(pay::site::wishPerform(pay::site::WishNegate, 100, "") == pay::site::WishOK);
    {
        pay::site::WishSnapshot s = pay::site::wishSnapshot();
        CHECK(s.lastCode == pay::site::WishOK);
        CHECK(s.lastNotice == "junk confirmed, star refunded +1 bonus");
    }
    g_siteResp = "{\"stars\":4,\"rejected\":true,\"notice\":\"rejected, no more refund\"}";
    CHECK(pay::site::wishPerform(pay::site::WishSplit, 100, "x") == pay::site::WishRejected);
    CHECK(pay::site::wishSnapshot().lastNotice == "rejected, no more refund");
    g_siteResp = "{\"stars\":2,\"rejected\":false}";   // 无 notice → 清空（维持现有行为）
    CHECK(pay::site::wishPerform(pay::site::WishSupport, 100, "") == pay::site::WishOK);
    CHECK(pay::site::wishSnapshot().lastNotice.empty());
    g_siteStatus = 400;                                // 失败路径 → 清空
    g_siteResp = "{\"error\":\"no_star\",\"message\":\"x\"}";
    CHECK(pay::site::wishPerform(pay::site::WishSupport, 100, "") == pay::site::WishNoStar);
    CHECK(pay::site::wishSnapshot().lastNotice.empty());
    g_siteStatus = 200;

    // ---- 6. 文本上限 2048 字节（UTF-8 字符边界安全） ----
    std::string ascii(3000, 'a');
    CHECK_EQ_U64(pay::site::wishTruncateUtf8(ascii), 952);
    CHECK_EQ_U64(ascii.size(), 2048);
    std::string zh;
    for (int i = 0; i < 700; i++) zh += "\xe6\x84\xbf";   // "愿" 3B ×700 = 2100B
    CHECK_EQ_U64(pay::site::wishTruncateUtf8(zh), 54);
    CHECK_EQ_U64(zh.size(), 2046);          // 回退到字符边界（2048 落在多字节中间）
    CHECK(zh.size() % 3 == 0);

    // ---- 7. 注册表持久化（重启后可恢复快照） ----
    HKEY k = nullptr;
    CHECK(RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\fcc_pay_tests\\site", 0, KEY_READ, &k) == ERROR_SUCCESS);
    DWORD type = 0, cb = 0;
    CHECK(RegQueryValueExW(k, L"wish", nullptr, &type, nullptr, &cb) == ERROR_SUCCESS);
    CHECK(type == REG_BINARY && cb > 20);
    RegCloseKey(k);

    pay::site::resetQuotaForTest();
    pay::site::setHttpForTest(nullptr);
    pay::site::setRegKeyForTest(nullptr);
    pay::site::setBaseForTest(nullptr);
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    // R2/R3 路径 = 测试 exe 所在目录（build_pay_tests/）
    {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring dir(exe);
        size_t p = dir.find_last_of(L'\\');
        dir = dir.substr(0, p);
        g_r2Path = dir + L"\\r2_pay.dat";
        g_r3Path = dir + L"\\r3_pay.dat";
    }

    testCryptoVectors();
    testHwidStable();
    testBillingVectors();
    testFormatConstants();
    testPaymentsLifecycle();
    testArbitration();
    testCounterRollback();
    testUninstallEvent();
    testClockRollback();
    testChannelFailExemption();
    testPayUiFormatting();
    testPayUiPlans();
    testPayUiChannelMachine();
    testQrEncoder();
    testRsaDer();
    testAlipayChannelMatrix();
    testPaypalHostedFlow();
    testMockEnvInjection();
    testEmbeddedCreds();
    testVersion0Policy();
    testBillingStatusRank();
    testOrderLedgerRedetect();
    testPaypalRedetectSearch();
    testPaypalTxnRedetect();
    testOrdersTodayLimit();
    testPaySite();
    testPayTelemetry();
    testPayShare();
    testWishStarPauseBilling();
    testPayWish();

    // 收尾清理测试产物（注册表键 + 文件）
    pay::resetForTest();
    RegDeleteTreeW(HKEY_CURRENT_USER, kTestRegKey);

    printf("\n=====================================================\n");
    printf("pay tests: %d passed, %d failed\n", g_pass, g_fail);
    printf("=====================================================\n");
    return g_fail == 0 ? 0 : 1;
}
