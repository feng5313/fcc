// ============================================================================
// (#3358) svg_anim 动画轨道核心单测 — feTurbulence 内嵌 baseFrequency 动画轨
// (水面涟漪) 的 提取→求值→覆盖→样式应用 全链程序化验证。
//
// 背景: s6.svg waterFilter 的 feTurbulence 内嵌
//   <animate attributeName="baseFrequency" values="0.01 0.06;0.015 0.08;
//    0.01 0.06" dur="6s" repeatCount="indefinite"/> — 此前 defs 内非 shape
// 元素不被常规轨道扫描采集 → 滤镜噪声频率恒定 → 涟漪静止。本测试锁定:
//   1. extractEmbeddedTracks 能从 feTurbulence 元素原文提取内嵌 animate 轨;
//   2. evalTrack 对两分量 NumList values 线性插值 + repeatCount=indefinite 循环;
//   3. applyTarget 的 baseFrequency 分支: 值域口径(单值×2/两分量 a+b)与静态
//      提取(svgScanFilterFur #3208)一致 → ovr.furFreq 时变;
//   4. applyOverridesToStyle 把 furFreq 透传进 StyleIO(渲染端时变噪声载体);
//   5. 自闭合 feTurbulence(无内嵌动画)零轨道回归。
// ============================================================================

#include "svg_anim.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const char* what) {
    if (ok) { g_pass++; printf("  [PASS] %s\n", what); }
    else    { g_fail++; printf("  [FAIL] %s\n", what); }
}
static bool nearf(float a, float b, float eps = 1e-4f) {
    return std::fabs(a - b) <= eps;
}

// s6.svg waterFilter 的 feTurbulence 元素结构(两分量 baseFrequency + 内嵌 animate)
static const char* kTurbTwo =
    "<feTurbulence type=\"fractalNoise\" baseFrequency=\"0.01 0.06\" "
    "numOctaves=\"2\" seed=\"0\" result=\"wnoise\">"
    "<animate attributeName=\"baseFrequency\" "
    "values=\"0.01 0.06;0.015 0.08;0.01 0.06\" dur=\"6s\" "
    "repeatCount=\"indefinite\"/>"
    "</feTurbulence>";
// 单值 baseFrequency 变体(口径: 单值×2)
static const char* kTurbOne =
    "<feTurbulence type=\"fractalNoise\" baseFrequency=\"0.5\" numOctaves=\"2\">"
    "<animate attributeName=\"baseFrequency\" values=\"0.5;0.9;0.5\" "
    "dur=\"4s\" repeatCount=\"indefinite\"/>"
    "</feTurbulence>";
// 自闭合(无内嵌动画) — 提取必须零轨道
static const char* kTurbSelf =
    "<feTurbulence type=\"fractalNoise\" baseFrequency=\"0.4\" "
    "numOctaves=\"2\" seed=\"7\"/>";

int main() {
    printf("== svg_anim baseFrequency track ==\n");

    // ── 1. 提取: feTurbulence 内嵌 animate ──
    std::vector<svganim::Track> trs;
    svganim::extractEmbeddedTracks(kTurbTwo, "waterFilter", trs);
    check(trs.size() == 1, "extract: one embedded animate track");
    if (trs.empty()) { printf("FATAL: no track, abort remaining checks\n"); goto summary; }
    check(trs[0].attribute == "baseFrequency", "extract: attribute=baseFrequency");
    check(trs[0].targetId == "waterFilter", "extract: targetId=filter id");
    check(trs[0].dur > 5.9 && trs[0].dur < 6.1, "extract: dur=6s parsed");
    check(trs[0].keys.size() == 3, "extract: 3 value keys");
    check(trs[0].repeatCount == -1, "extract: repeatCount=indefinite");
    check(!trs[0].hostElem.empty(), "extract: hostElem=feTurbulence raw");
    check(!trs[0].rawXml.empty() &&
          trs[0].rawXml.find("0.015 0.08") != std::string::npos,
          "extract: rawXml keeps values source");

    // ── 2. 求值: 两分量 NumList 线性插值 + 无限循环回卷 ──
    // values="0.01 0.06;0.015 0.08;0.01 0.06" dur=6s(无keyTimes→均分0/3/6s)
    {
        svganim::Value v;
        check(svganim::evalTrack(trs[0], 0.0, v) && v.kind == svganim::Value::NumList
              && v.nums.size() == 2 && nearf(v.nums[0], 0.01f) && nearf(v.nums[1], 0.06f),
              "eval: t=0 -> (0.01, 0.06)");
        check(svganim::evalTrack(trs[0], 1.5, v) && v.nums.size() == 2
              && nearf(v.nums[0], 0.0125f) && nearf(v.nums[1], 0.07f),
              "eval: t=1.5s first-segment midpoint -> (0.0125, 0.07)");
        check(svganim::evalTrack(trs[0], 3.0, v) && v.nums.size() == 2
              && nearf(v.nums[0], 0.015f) && nearf(v.nums[1], 0.08f),
              "eval: t=3s peak -> (0.015, 0.08)");
        check(svganim::evalTrack(trs[0], 4.5, v) && v.nums.size() == 2
              && nearf(v.nums[0], 0.0125f) && nearf(v.nums[1], 0.07f),
              "eval: t=4.5s return quarter -> (0.0125, 0.07)");
        check(svganim::evalTrack(trs[0], 6.0, v) && v.nums.size() == 2
              && nearf(v.nums[0], 0.01f) && nearf(v.nums[1], 0.06f),
              "eval: t=6s cycle wrap -> (0.01, 0.06)");
        check(svganim::evalTrack(trs[0], 7.5, v) && v.nums.size() == 2
              && nearf(v.nums[0], 0.0125f) && nearf(v.nums[1], 0.07f),
              "eval: t=7.5s next cycle midpoint -> (0.0125, 0.07)");
    }

    // ── 3. applyTarget: baseFrequency 轨 → ovr.furFreq 时变 ──
    // 口径: 两分量 a+b(=0.07 基准) — 与 svgScanFilterFur 静态提取一致
    {
        svganim::Base base;
        base.furFreq = 0.07f;   // 静态提取口径: (0.01+0.06)
        std::vector<const svganim::Track*> tp{&trs[0]};

        svganim::Overrides ovr;
        svganim::applyTarget(tp, 0.0, base, ovr);
        check(ovr.furFreqSet && nearf(ovr.furFreq, 0.07f), "apply: t=0 furFreq=0.07");
        ovr = svganim::Overrides{};
        svganim::applyTarget(tp, 1.5, base, ovr);
        check(ovr.furFreqSet && nearf(ovr.furFreq, 0.0825f), "apply: t=1.5 furFreq=0.0825");
        ovr = svganim::Overrides{};
        svganim::applyTarget(tp, 3.0, base, ovr);
        check(ovr.furFreqSet && nearf(ovr.furFreq, 0.095f), "apply: t=3 furFreq=0.095");
        ovr = svganim::Overrides{};
        svganim::applyTarget(tp, 7.5, base, ovr);
        check(ovr.furFreqSet && nearf(ovr.furFreq, 0.0825f), "apply: t=7.5 wrap furFreq=0.0825");

        // 无轨道 → Set 标志不置(静态基线)
        svganim::Overrides ovrNo;
        svganim::applyTarget({}, 3.0, base, ovrNo);
        check(!ovrNo.furFreqSet, "apply: no track -> furFreqSet clear (static baseline)");

        // ── 4. applyOverridesToStyle: furFreq 透传 StyleIO ──
        svganim::StyleIO io;
        io.furFreq = 0.07f;
        bool chg = svganim::applyOverridesToStyle(ovr, base, io);
        check(chg && nearf(io.furFreq, 0.0825f), "style: furFreq transported to StyleIO");
        svganim::StyleIO io2;
        io2.furFreq = 0.07f;
        svganim::applyOverridesToStyle(ovrNo, base, io2);
        check(nearf(io2.furFreq, 0.07f), "style: no override keeps static furFreq");
    }

    // ── 5. 单值 baseFrequency 映射(×2 口径) ──
    {
        std::vector<svganim::Track> trs1;
        svganim::extractEmbeddedTracks(kTurbOne, "f", trs1);
        check(trs1.size() == 1, "extract: single-value track");
        if (!trs1.empty()) {
            svganim::Base base;
            base.furFreq = 1.0f;   // 静态口径: 0.5×2
            std::vector<const svganim::Track*> tp{&trs1[0]};
            svganim::Overrides ovr;
            svganim::applyTarget(tp, 0.0, base, ovr);
            check(ovr.furFreqSet && nearf(ovr.furFreq, 1.0f), "apply: single t=0 -> 2*0.5");
            ovr = svganim::Overrides{};
            svganim::applyTarget(tp, 2.0, base, ovr);
            check(ovr.furFreqSet && nearf(ovr.furFreq, 1.8f), "apply: single t=2 peak -> 2*0.9");
        }
    }

    // ── 6. 自闭合 feTurbulence: 零轨道(回归保护) ──
    {
        std::vector<svganim::Track> trsS;
        svganim::extractEmbeddedTracks(kTurbSelf, "f", trsS);
        check(trsS.empty(), "extract: self-closed feTurbulence -> no tracks");
    }

    // ── 7. (refine4 P0-1) paced >65 键: dists[64] 消费越界回归 ──
    // 修复前消费循环无上限读 dists[64..segs) 未初始化栈(崩溃级 UB)。修复后
    // 填充/消费统一 clamp 到前 64 段等速: 70 键(69段) 只取前 64 段距离。
    {
        std::string vals, kt;
        for (int i = 0; i < 70; i++) {
            char b[64];
            snprintf(b, sizeof b, "%s%d", i ? ";" : "", i);       // values = 0;1;...;69
            vals += b;
            snprintf(b, sizeof b, "%s%.6g", i ? ";" : "", i / 69.0);   // keyTimes 均分
            kt += b;
        }
        std::string xml = std::string("<animate attributeName=\"opacity\" calcMode=\"paced\" ")
                        + "values=\"" + vals + "\" keyTimes=\"" + kt + "\" dur=\"69s\"/>";
        svganim::Track tr = svganim::parseSmilTrack(xml, "", "");
        check(tr.keys.size() == 70 && tr.keys[0].calcMode == 3,
              "paced: 70-key track parsed (calcMode=paced)");
        // clamp 语义: paced 时间轴只用前 64 段距离(total=64, 段距等权1), 求值
        // 映射 u→值只在该 64 段链内插值; u=1 钳到第 64 段末端(值=64, 降级口径)。
        // dur=69s → u=t/69; 段 i 边界 t=69·i/64, 值=i。
        const double TK = 69.0 / 64.0;   // 钳内段时长(u 空间 1/64 × dur)
        svganim::Value v;
        check(svganim::evalTrack(tr, 0.0, v) && v.kind == svganim::Value::Num
              && nearf(v.num, 0.f), "paced70: t=0 -> 0");
        check(svganim::evalTrack(tr, TK, v) && nearf(v.num, 1.f),
              "paced70: t=69/64 -> 1 (boundary of clamped segment 1)");
        check(svganim::evalTrack(tr, 0.5 * TK, v) && nearf(v.num, 0.5f),
              "paced70: seg0 midpoint -> 0.5");
        check(svganim::evalTrack(tr, 34.5 * TK, v) && nearf(v.num, 34.5f),
              "paced70: seg34 midpoint -> 34.5 (inside clamp)");
        check(svganim::evalTrack(tr, 63.0 * TK, v) && nearf(v.num, 63.f),
              "paced70: boundary of segment 63 -> 63");
        // t=69 恰为 dur 边界(u=1, rel>=dur 未 freeze → 非活跃); 取 u 逼近 1
        check(svganim::evalTrack(tr, 69.0 * (1.0 - 1e-7), v) && nearf(v.num, 64.f, 1e-3f),
              "paced70: u->1 -> clamped last seg end = 64 (uniform over first 64 only)");
    }

summary:
    printf("== %d passed, %d failed ==\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
