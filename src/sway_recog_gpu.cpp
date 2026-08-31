// ============================================================================
// sway_recog_gpu.cpp — #1694 v13 树林/草地物理数据识别 (纯贝塞尔曲线直算)
//
// 风主指令 (#8000/#8221): 直接根据【线框贝塞尔曲线】计算, 完全不分析像素!
//   线框有多少个上部凸起 → 就输出多少个树冠/草丛/草叶 (一一对应, 无过滤)!
//
// 管线: 线框 Catmull-Rom 采样多边形 (调用方, 与渲染一致) → 上/下包络
//   (1024 分箱线性插值, 光滑无噪) → 峰谷检测 (平台中心化) → 每峰=1段 →
//   分类 (三角/弧模型残差; 草槽窄条→叶) → 几何补齐 (三角冠/椭圆冠/中线
//   树干/三角丛/半椭圆丛/窄条叶) → 贝塞尔物理数据 → JSON/叠加图导出。
// ============================================================================
#include "sway_recog_gpu.h"
#include "log.h"
#include "platform_time.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// stb_image_write 实现体在 image_save.cpp (PNG 叠加图导出)
extern "C" int stbi_write_png(char const* filename, int w, int h, int comp,
                              const void* data, int stride_in_bytes);

namespace swayrecog {

static constexpr int kMaxSegs = 4096;   // 段上限 (×2 槽)

const char* plantTypeName(int t) {
    switch (t) {
    case PT_Pine: return "pine-tri";
    case PT_Broadleaf: return "broadleaf-ell";
    case PT_GrassTuftTri: return "tuft-tri";
    case PT_GrassTuftArc: return "tuft-arc";
    case PT_GrassBlade: return "blade";
    default: return "?";
    }
}
const char* curveKindName(int k) {
    switch (k) {
    case CK_Trunk: return "trunk";
    case CK_Crown: return "crown";
    case CK_WillowBranch: return "willow";
    case CK_Blade: return "blade";
    case CK_Tuft: return "tuft";
    default: return "?";
    }
}

namespace {

/// 单条线框的上/下包络: 采样多边形线性插值入 1024 分箱
/// 空箱: top=+INF, bot=-INF
struct Env {
    int res = 0;
    std::vector<float> top, bot;
    int lo = 0, hi = 0;          // 有效列范围 (含)
};

void buildEnv(const std::vector<Vec2>& poly, int res, Env& env) {
    env.res = res;
    env.top.assign((size_t)res, 1e9f);
    env.bot.assign((size_t)res, -1e9f);
    env.lo = res;
    env.hi = -1;
    size_t n = poly.size();
    if (n < 3) return;
    for (size_t i = 0; i < n; i++) {
        const Vec2& p0 = poly[i];
        const Vec2& p1 = poly[(i + 1) % n];
        float x0 = p0.x, y0 = p0.y, x1 = p1.x, y1 = p1.y;
        if (x0 == x1) {   // 垂直段: 单点入箱
            int c = (int)(x0 * res);
            c = (std::max)(0, (std::min)(res - 1, c));
            env.top[c] = (std::min)(env.top[c], (std::min)(y0, y1));
            env.bot[c] = (std::max)(env.bot[c], (std::max)(y0, y1));
            env.lo = (std::min)(env.lo, c);
            env.hi = (std::max)(env.hi, c);
            continue;
        }
        if (x0 > x1) { std::swap(x0, x1); std::swap(y0, y1); }
        int c0 = (int)(x0 * res), c1 = (int)(x1 * res);
        c0 = (std::max)(0, (std::min)(res - 1, c0));
        c1 = (std::max)(0, (std::min)(res - 1, c1));
        float slope = (y1 - y0) / (x1 - x0);
        for (int c = c0; c <= c1; c++) {
            float xc = (c + 0.5f) / (float)res;   // 箱中心 x
            xc = (std::max)(x0, (std::min)(x1, xc));
            float y = y0 + slope * (xc - x0);
            env.top[c] = (std::min)(env.top[c], y);
            env.bot[c] = (std::max)(env.bot[c], y);
        }
        env.lo = (std::min)(env.lo, c0);
        env.hi = (std::max)(env.hi, c1);
    }
}

/// 凸起段 (UV 浮点; 箱单位仅内部 x 索引)
struct Seg {
    int xl = 0, xr = 0;         // 领地列 (相邻峰间谷为界, 包含)
    int xL = 0, xR = 0;         // 实际凸起范围 (FWHM)
    int xp = 0;                 // 峰列
    float peakV = 0, baseV = 0; // 峰 v / 基线 v (领地两端谷较高者)
    float botV = 0;             // 线框底 v (峰列下包络)
    float width = 0, depth = 0; // W = FWHM 宽 (UV), H = baseV-peakV (UV)
    bool tri = false;
    bool blade = false;
};

/// 段轮廓 vs 模型归一残差; tri: 左右直边; arc: 半椭圆
float modelResidual(const Env& env, const Seg& s, bool tri) {
    float sum = 0;
    int n = 0;
    float xc = 0.5f * (s.xL + s.xR);
    float halfW = (std::max)(0.5f * float(s.xR - s.xL + 1), 0.5f);
    for (int x = s.xL; x <= s.xR; x++) {
        if (env.top[x] > 1e8f) continue;
        float tn = (s.baseV - env.top[x]) / (std::max)(s.depth, 1e-5f);
        tn = (std::max)(0.0f, (std::min)(1.2f, tn));
        float m;
        if (tri) {
            float t = (x <= s.xp)
                ? (float)(x - s.xL) / (std::max)(float(s.xp - s.xL), 0.5f)
                : (float)(s.xR - x) / (std::max)(float(s.xR - s.xp), 0.5f);
            m = (std::max)(0.0f, (std::min)(1.0f, t));
        } else {
            float t = (x - xc) / halfW;
            if (fabsf(t) > 1.0f) t = (t > 0) ? 1.0f : -1.0f;
            m = sqrtf((std::max)(0.0f, 1.0f - t * t));
        }
        sum += fabsf(tn - m);
        n++;
    }
    return n > 0 ? sum / n : 1e9f;
}

/// 线框底 v: 峰列 ±2 箱的下包络中位 (干/丛中线处真实底)
float segBotMedian(const Env& env, int xp, int w) {
    std::vector<float> v;
    for (int x = xp - w; x <= xp + w; x++) {
        if (x < 0 || x >= env.res) continue;
        if (env.bot[x] > -1e8f) v.push_back(env.bot[x]);
    }
    if (v.empty()) return -1e9f;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

/// 单条线框多边形 → 凸起段 (每个上部凸起 = 1 段, 一一对应)
void splitSegs(const std::vector<Vec2>& poly, bool isForest,
               const RecogParams& rp, std::vector<Seg>& segs) {
    Env env;
    buildEnv(poly, (int)rp.envRes, env);
    if (env.hi < env.lo) return;
    const auto& top = env.top;

    // ── 峰候选: 局部极小 + 平台中心化 (光滑贝塞尔输入, 无噪声) ──
    std::vector<int> peaks;
    for (int x = env.lo + 1; x <= env.hi - 1; x++) {
        if (top[x] < top[x - 1] && top[x] <= top[x + 1]) {
            int a = x, b = x;
            while (a > env.lo && top[a - 1] == top[x]) a--;
            while (b < env.hi && top[b + 1] == top[x]) b++;
            peaks.push_back((a + b) / 2);
            x = b;
        }
    }
    if (peaks.empty()) {
        // 单调轮廓: 全线框 = 1 个大凸起 (峰 = argmin)
        int p = env.lo;
        for (int x = env.lo; x <= env.hi; x++)
            if (top[x] < top[p]) p = x;
        peaks.push_back(p);
    }

    // ── 段: 领地 = 相邻峰间谷 (top 最大处 = 轮廓最低点); 深度过滤仅去
    //    锚点抖动 (minDepth UV) — 用户画的凸起全部保留 (风主: 凸起数 =
    //    实体数, 一一对应) ──
    auto valleyBetween = [&](int a, int b, float& vOut) {
        int gx = a;
        float gv = top[a];
        for (int x = a; x <= b; x++)
            if (top[x] > gv) { gv = top[x]; gx = x; }
        vOut = gv;
        return gx;
    };
    for (size_t i = 0; i < peaks.size() && (int)peaks.size() <= kMaxSegs;
         i++) {
        int p = peaks[i];
        int xl, xr;
        float baseL, baseR;
        if (i == 0) {
            xl = env.lo;
            baseL = top[env.lo];
        } else {
            xl = valleyBetween(peaks[i - 1], p, baseL);
        }
        if (i + 1 == peaks.size()) {
            xr = env.hi;
            baseR = top[env.hi];
        } else {
            xr = valleyBetween(p, peaks[i + 1], baseR);
        }
        Seg s;
        s.xl = xl; s.xr = xr; s.xp = p;
        s.peakV = top[p];
        s.baseV = (std::max)(baseL, baseR);
        s.depth = s.baseV - s.peakV;
        if (s.depth < rp.minDepth) continue;           // 去锚点抖动
        // FWHM 实际范围: topV 升到 基线-15%深 之上停
        float thr = s.baseV - 0.15f * s.depth;
        int a = p, b = p;
        while (a > xl && top[a - 1] < thr) a--;
        while (b < xr && top[b + 1] < thr) b++;
        s.xL = a; s.xR = b;
        s.width = float(b - a + 1) / (float)env.res;   // UV
        s.botV = segBotMedian(env, p, 2);
        if (s.botV < -1e8f) continue;
        // 分类
        if (!isForest && s.width <= rp.bladeMaxW &&
            s.depth >= rp.bladeMinDepth) {
            s.blade = true;
        } else {
            float rTri = modelResidual(env, s, true);
            float rArc = modelResidual(env, s, false);
            s.tri = (rTri <= rArc);
        }
        segs.push_back(s);
        {
            static int s_diag = [] {
                char b[8] = {};
                return !!GetEnvironmentVariableA("FCC_SEG_DIAG", b,
                                                 sizeof(b)) &&
                       b[0] == '1';
            }();
            if (s_diag)
                printf("[SEG] %s [%d,%d]FWHM[%d,%d]p%d v=%.3f base=%.3f d=%.3f w=%.4f %s\n",
                       isForest ? "F" : "G", s.xl, s.xr, s.xL, s.xR, s.xp,
                       s.peakV, s.baseV, s.depth, s.width,
                       s.blade ? "blade" : (s.tri ? "tri" : "arc"));
        }
    }
}

/// 贝塞尔直线段
BezSeg bezLine(float x0, float y0, float x1, float y1) {
    return {x0, y0, x0, y0, x1, y1, x1, y1};
}

/// 折线 → Catmull-Rom 贝塞尔样条 (C1 连续; closed 末段回到 P0)
void polylineToBez(Curve& C) {
    const int n = (int)C.u.size();
    C.bez.clear();
    if (n < 2) return;
    if (n == 2) {
        C.bez.push_back(bezLine(C.u[0], C.v[0], C.u[1], C.v[1]));
        return;
    }
    auto at = [&](int i, float& u, float& v) {
        int ii = C.closed ? (i + n) % n : (std::max)(0, (std::min)(n - 1, i));
        u = C.u[ii]; v = C.v[ii];
    };
    int segs = C.closed ? n : n - 1;
    for (int i = 0; i < segs; i++) {
        float u0, v0, u1, v1, u2, v2, u3, v3;
        at(i - 1, u0, v0); at(i, u1, v1); at(i + 1, u2, v2); at(i + 2, u3, v3);
        BezSeg B;
        B.x0 = u1; B.y0 = v1;
        B.cx1 = u1 + (u2 - u0) / 6.0f; B.cy1 = v1 + (v2 - v0) / 6.0f;
        B.cx2 = u2 - (u3 - u1) / 6.0f; B.cy2 = v2 - (v3 - v1) / 6.0f;
        B.x1 = u2; B.y1 = v2;
        C.bez.push_back(B);
    }
}

/// 单段 → Entity/Curve/SwayLine (输入已 UV)
void emitSeg(const Seg& s, bool isForest, const RecogParams& rp,
             Result& out) {
    const float peakU = (s.xp + 0.5f) / rp.envRes;
    const float peakV = s.peakV;
    const float baseV = s.baseV;
    const float botV = s.botV;
    const float midU = (s.xL + s.xR + 1.0f) * 0.5f / rp.envRes;
    const float halfWu = 0.5f * s.width;   // UV (width 已是 UV)
    const float inv = 1.0f / rp.envRes;

    Entity E;
    E.isForest = isForest;
    E.vTop = peakV;
    E.baseV = baseV;
    E.rootY = botV;
    E.rootX = peakU;
    E.trunkX = peakU;

    if (isForest) {
        // ── 树: 冠 + 干 ──
        Curve crown;
        crown.kind = CK_Crown;
        crown.isForest = true;
        crown.closed = true;
        float crownV, radius;
        if (s.tri) {
            // 三角形树冠: 顶点=峰点, 斜边沿凸起两侧斜率向下延伸到冠底
            crownV = baseV + rp.triCrownExt * s.depth;
            crownV = (std::min)(crownV, botV);
            float cotL = (s.xp > s.xL)
                ? float(s.xp - s.xL) * inv / (std::max)(s.depth, 1e-4f)
                : 0.3f;
            float cotR = (s.xR > s.xp)
                ? float(s.xR - s.xp) * inv / (std::max)(s.depth, 1e-4f)
                : 0.3f;
            float hEx = crownV - peakV;
            float uL = (std::max)(0.0f, peakU - hEx * cotL);
            float uR = (std::min)(1.0f, peakU + hEx * cotR);
            crown.species = PT_Pine;
            E.type = PT_Pine;
            E.crownV = crownV;
            radius = 0.5f * (uR - uL);
            crown.u = {uL, peakU, uR};
            crown.v = {crownV, peakV, crownV};
            // 三角形 = 3 段直边贝塞尔 (保尖峰直边)
            crown.bez.push_back(bezLine(uL, crownV, peakU, peakV));
            crown.bez.push_back(bezLine(peakU, peakV, uR, crownV));
            crown.bez.push_back(bezLine(uR, crownV, uL, crownV));
        } else {
            // 椭圆树冠: 弦=凸起基线, 弧高=短半轴 → 完整椭圆
            crownV = baseV + rp.ellCrownV * s.depth;
            crownV = (std::min)(crownV, botV);
            crown.species = PT_Broadleaf;
            E.type = PT_Broadleaf;
            E.crownV = crownV;
            radius = halfWu;
            constexpr int kN = 24;
            for (int i = 0; i < kN; i++) {
                float a = 6.2831853f * float(i) / float(kN);
                crown.u.push_back(midU + halfWu * cosf(a));
                crown.v.push_back(baseV + s.depth * sinf(a));
            }
            polylineToBez(crown);
        }
        E.cx = midU;
        E.cy = 0.5f * (crownV + botV);
        E.radius = radius;
        E.areaF = s.width * (std::max)(s.depth, 0.001f) +
                  s.width * (botV - crownV);
        out.curves.push_back(std::move(crown));
        // 树干 = 凸起竖直中线 (冠底 → 线框底)
        Curve trunk;
        trunk.kind = CK_Trunk;
        trunk.isForest = true;
        trunk.species = E.type;
        trunk.u = {peakU, peakU};
        trunk.v = {crownV, botV};
        polylineToBez(trunk);
        out.curves.push_back(std::move(trunk));
        SwayLine L;
        L.x = peakU; L.yRoot = botV; L.yTop = crownV;
        L.halfW = (std::max)(0.002f, 0.06f * radius);
        L.isForest = true;
        out.lines.push_back(L);
    } else if (s.blade) {
        // ── 草叶/草茎: 窄条中线到线框底部, 宽度 = 窄条宽 ──
        Curve bl;
        bl.kind = CK_Blade;
        bl.isForest = false;
        bl.species = PT_GrassBlade;
        float hw = halfWu;
        bl.u = {peakU, peakU};
        bl.v = {botV, peakV};            // v[0]=根 (底)
        bl.halfW = {hw, hw};
        polylineToBez(bl);
        out.curves.push_back(std::move(bl));
        E.type = PT_GrassBlade;
        E.cx = peakU; E.cy = 0.5f * (peakV + botV);
        E.crownV = peakV;
        E.radius = hw;
        E.grassW = s.width * inv;
        E.areaF = s.width * (botV - peakV);
        SwayLine L;
        L.x = peakU; L.yRoot = botV; L.yTop = peakV;
        L.halfW = hw; L.isForest = false;
        out.lines.push_back(L);
    } else {
        // ── 草丛: 三角形 / 半椭圆 (到线框底部) ──
        Curve tf;
        tf.kind = CK_Tuft;
        tf.isForest = false;
        tf.closed = true;
        if (s.tri) {
            tf.species = PT_GrassTuftTri;
            E.type = PT_GrassTuftTri;
            float cotL = (s.xp > s.xL)
                ? float(s.xp - s.xL) * inv / (std::max)(s.depth, 1e-4f)
                : 0.3f;
            float cotR = (s.xR > s.xp)
                ? float(s.xR - s.xp) * inv / (std::max)(s.depth, 1e-4f)
                : 0.3f;
            float hEx = botV - peakV;
            float uL = (std::max)(0.0f, peakU - hEx * cotL);
            float uR = (std::min)(1.0f, peakU + hEx * cotR);
            tf.u = {uL, peakU, uR};
            tf.v = {botV, peakV, botV};
            E.radius = 0.5f * (uR - uL);
            E.grassW = uR - uL;
            tf.bez.push_back(bezLine(uL, botV, peakU, peakV));
            tf.bez.push_back(bezLine(peakU, peakV, uR, botV));
            tf.bez.push_back(bezLine(uR, botV, uL, botV));
        } else {
            // 半椭圆草丛: 顶弧 + 底边直线闭合
            tf.species = PT_GrassTuftArc;
            E.type = PT_GrassTuftArc;
            constexpr int kN = 13;
            for (int i = 0; i < kN; i++) {
                float a = 3.14159265f * float(i) / float(kN - 1);
                tf.u.push_back(midU + halfWu * cosf(a));
                tf.v.push_back(botV - (botV - peakV) * sinf(a));
            }
            E.radius = halfWu;
            E.grassW = 2.0f * halfWu;
            polylineToBez(tf);
        }
        E.cx = midU;
        E.cy = 0.5f * (peakV + botV);
        E.crownV = peakV;
        E.areaF = s.width * (botV - peakV);
        out.curves.push_back(std::move(tf));
        SwayLine L;
        L.x = midU; L.yRoot = botV; L.yTop = peakV;
        L.halfW = (std::max)(0.002f, 0.15f * E.radius);
        L.isForest = false;
        out.lines.push_back(L);
    }
    out.entities.push_back(E);
}

void buildStatsLine(Result& out) {
    char buf[160];
    snprintf(buf, sizeof(buf),
             "segs=%d tree(tri=%d ell=%d) grass(tri=%d arc=%d blade=%d) "
             "ents=%d curves=%d %.2fms",
             out.segTotal, out.nTriF, out.nArcF, out.nTriG, out.nArcG,
             out.nBladeG, (int)out.entities.size(), (int)out.curves.size(),
             out.msTotal);
    out.statsLine = buf;
}

} // namespace

// ============================================================================
// 识别入口: 纯贝塞尔直算 (线框凸起 → 实体一一对应; 无像素分析)
// ============================================================================
bool recognize(const std::vector<std::vector<Vec2>>& forestPolys,
               const std::vector<std::vector<Vec2>>& grassPolys,
               Result& out, const RecogParams& rp) {
    out = Result{};
    double t0 = platformGetTime();
    for (const auto& poly : forestPolys) {
        std::vector<Seg> segs;
        splitSegs(poly, true, rp, segs);
        for (const auto& s : segs)
            (s.blade ? out.nTriF : (s.tri ? out.nTriF : out.nArcF))++;
        out.segTotal += (int)segs.size();
        for (const auto& s : segs) emitSeg(s, true, rp, out);
    }
    for (const auto& poly : grassPolys) {
        std::vector<Seg> segs;
        splitSegs(poly, false, rp, segs);
        for (const auto& s : segs) {
            if (s.blade) out.nBladeG++;
            else if (s.tri) out.nTriG++;
            else out.nArcG++;
        }
        out.segTotal += (int)segs.size();
        for (const auto& s : segs) emitSeg(s, false, rp, out);
    }
    out.msTotal = (float)((platformGetTime() - t0) * 1000.0);
    buildStatsLine(out);
    dbgPrint("[识别v13] %s\n", out.statsLine.c_str());
    return true;
}

// ============================================================================
// JSON 导出 (实体+曲线 — 人工检查物理数据)
// ============================================================================
static std::string jsonUtf(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 16);
    for (size_t i = 0; i < s.size(); ) {
        uint8_t b = (uint8_t)s[i];
        if (b < 0x80) {
            if (b == '"' || b == '\\') o += '\\';
            o += (char)b;
            i++;
            continue;
        }
        uint32_t cp = 0;
        int n = 0;
        if ((b & 0xE0) == 0xC0) { cp = b & 0x1Fu; n = 2; }
        else if ((b & 0xF0) == 0xE0) { cp = b & 0x0Fu; n = 3; }
        else if ((b & 0xF8) == 0xF0) { cp = b & 0x07u; n = 4; }
        else break;
        if (i + n > s.size()) break;
        bool ok = true;
        for (int k = 1; k < n; k++) {
            uint8_t cb = (uint8_t)s[i + k];
            if ((cb & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cb & 0x3Fu);
        }
        if (!ok) break;
        char buf[16];
        if (cp < 0x10000) {
            snprintf(buf, sizeof(buf), "\\u%04X", cp);
        } else {
            uint32_t v = cp - 0x10000;
            snprintf(buf, sizeof(buf), "\\u%04X\\u%04X",
                     0xD800u + (v >> 10), 0xDC00u + (v & 0x3FFu));
        }
        o += buf;
        i += (size_t)n;
    }
    return o;
}

static float bezEval(float p0, float p1, float p2, float p3, float t) {
    float u = 1.0f - t;
    return u * u * u * p0 + 3.0f * u * u * t * p1 +
           3.0f * u * t * t * p2 + t * t * t * p3;
}

bool exportJson(const Result& r, const char* imagePath, const char* outPath) {
    FILE* fp = fopen(outPath, "wb");
    if (!fp) return false;
    std::string img;
    if (imagePath)
        for (const char* p = imagePath; *p; p++) {
            if (*p == '\\' || *p == '"') img += '\\';
            img += *p;
        }
    fprintf(fp, "{\n  \"image\": \"%s\",\n  \"stats\": \"%s\",\n"
                "  \"msTotal\": %.2f,\n  \"entities\": [\n",
            imagePath ? img.c_str() : "", jsonUtf(r.statsLine).c_str(),
            r.msTotal);
    for (size_t i = 0; i < r.entities.size(); i++) {
        const Entity& E = r.entities[i];
        fprintf(fp, "    {\"i\":%zu,\"type\":\"%s\",\"slot\":\"%s\","
                    "\"cx\":%.4f,\"cy\":%.4f,\"rootY\":%.4f,\"vTop\":%.4f,"
                    "\"crownV\":%.4f,\"trunkX\":%.4f,\"baseV\":%.4f,"
                    "\"radius\":%.4f,\"grassW\":%.4f,\"area\":%.2f}%s\n",
                i, plantTypeName(E.type), E.isForest ? "forest" : "grass",
                E.cx, E.cy, E.rootY, E.vTop, E.crownV, E.trunkX, E.baseV,
                E.radius, E.grassW, E.areaF,
                (i + 1 < r.entities.size()) ? "," : "");
    }
    fprintf(fp, "  ],\n  \"curves\": [\n");
    for (size_t i = 0; i < r.curves.size(); i++) {
        const Curve& C = r.curves[i];
        fprintf(fp, "%s    {\"i\":%zu,\"kind\":\"%s\",\"species\":\"%s\","
                    "\"slot\":\"%s\",\"closed\":%s,\"bez\":%zu}%s",
                i ? ",\n" : "", i, curveKindName(C.kind),
                plantTypeName(C.species),
                C.isForest ? "forest" : "grass", C.closed ? "true" : "false",
                C.bez.size(), (i + 1 < r.curves.size()) ? "" : "\n");
    }
    fprintf(fp, "  ]\n}\n");
    fclose(fp);
    return true;
}

// ============================================================================
// 叠加图导出: 物理数据画在原图上 (风主验收色标: 树干=纯黄,
//   树冠/草丛/草叶=纯绿; 线框外无物理数据)
// ============================================================================
bool exportOverlay(const Result& r, const uint8_t* px, int pw, int ph,
                   const char* outPath) {
    if (!px || pw < 8 || ph < 8) return false;
    std::vector<uint8_t> img(px, px + (size_t)pw * ph * 4);
    auto putPx = [&](int x, int y, int cr, int cg, int cb, int a) {
        if (x < 0 || y < 0 || x >= pw || y >= ph) return;
        uint8_t* p = &img[((size_t)y * pw + x) * 4];
        p[0] = (uint8_t)((cr * a + p[0] * (255 - a)) / 255);
        p[1] = (uint8_t)((cg * a + p[1] * (255 - a)) / 255);
        p[2] = (uint8_t)((cb * a + p[2] * (255 - a)) / 255);
    };
    float thick = (std::max)(2.0f, pw / 1024.0f);
    auto line = [&](float u0, float v0, float u1, float v1, int cr, int cg,
                    int cb, int a) {
        float x0 = u0 * pw, y0 = v0 * ph, x1 = u1 * pw, y1 = v1 * ph;
        float dx = x1 - x0, dy = y1 - y0;
        float len = sqrtf(dx * dx + dy * dy);
        int steps = (std::max)(1, (int)(len / (thick * 0.5f)));
        int r0 = (int)thick / 2;
        for (int i = 0; i <= steps; i++) {
            float t = (float)i / steps;
            float cx = x0 + dx * t, cy = y0 + dy * t;
            for (int oy = -r0; oy <= r0; oy++)
                for (int ox = -r0; ox <= r0; ox++)
                    putPx((int)cx + ox, (int)cy + oy, cr, cg, cb, a);
        }
    };
    for (const auto& C : r.curves) {
        int cr, cg, cb;
        switch (C.kind) {
        case CK_Trunk: cr = 255; cg = 255; cb = 0; break;  // 纯黄 树干
        default:       cr = 0;   cg = 255; cb = 0; break;  // 纯绿 冠/丛/叶
        }
        for (const auto& B : C.bez) {
            float lu = B.x0, lv = B.y0;
            for (int k = 1; k <= 16; k++) {
                float t = k / 16.0f;
                float u = bezEval(B.x0, B.cx1, B.cx2, B.x1, t);
                float v = bezEval(B.y0, B.cy1, B.cy2, B.y1, t);
                line(lu, lv, u, v, cr, cg, cb, 255);
                lu = u; lv = v;
            }
        }
    }
    return stbi_write_png(outPath, pw, ph, 4, img.data(), pw * 4) != 0;
}

} // namespace swayrecog
