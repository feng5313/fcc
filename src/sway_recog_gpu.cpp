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
    float xpf = 0;              // 亚箱峰 x (箱单位; 抛物线插值 — 尖部精确匹配 #8232)
    float peakV = 0, baseV = 0; // 峰 v / 基线 v (领地两端谷较高者)
    float botV = 0;             // 线框底 v (峰列下包络)
    float width = 0, depth = 0; // W = FWHM 宽 (UV), H = baseV-peakV (UV)
    float slopeL = 0, slopeR = 0; // 峰两侧包络拟合斜率 (d top/d u; 草斜向)
    bool tri = false;
    bool blade = false;
    // 凸起弧线折线采样 (UV, 左谷→峰→右谷; 上缘逐点跟随线框凸出部分
    //   — 风主 #8237: 尖部(整个凸出段)与线框精确匹配)
    std::vector<float> arcU, arcV;
    // 左/右谷的延伸方向与流出切线 (相邻实体共享同一条谷边界曲线 →
    //   并集填满线框且互不重叠 #8237; 向下单位向量)
    float dirLx = 0, dirLy = 1, tanLx = 0, tanLy = 1;
    float dirRx = 0, dirRy = 1, tanRx = 0, tanRy = 1;
    // 端部实体侧边界 = 线框多边形实际边界点列 (bndL*=首实体左端/
    //   bndR*=末实体右端; 线框端部无垂直线 → 侧边界沿用户画的边 #8238)
    std::vector<float> bndLU, bndLV;   // 首实体: 弧首 → 底 (顺序)
    std::vector<float> bndRU, bndRV;   // 末实体: 弧尾 → 底 (顺序)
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

/// 峰侧包络线性拟合斜率 (最小二乘, d top/d u; 草斜向对齐用)
///   左侧 [xa,xp]: 斜率 < 0 (top 随 u 增而降); 右侧: > 0。
///   缓侧 (|m| 小) = 斜草丛/草叶的杆方向侧 — 沿其向底延伸即根锚。
float fitSlopeTop(const Env& env, int xa, int xb, float inv) {
    float sx = 0, sy = 0, sxx = 0, sxy = 0;
    int n = 0;
    for (int x = xa; x <= xb; x++) {
        if (x < 0 || x >= env.res) continue;
        if (env.top[x] > 1e8f) continue;
        float xv = (x + 0.5f) * inv, yv = env.top[x];
        sx += xv; sy += yv; sxx += xv * xv; sxy += xv * yv;
        n++;
    }
    if (n < 2) return 0.0f;
    float den = n * sxx - sx * sx;
    if (fabsf(den) < 1e-12f) return 0.0f;
    return (n * sxy - sx * sy) / den;
}

/// 凸起弧线采样 (UV): 峰点向两侧扩到 top=baseV 交点 (亚箱线性插值;
/// 未交 = 领地界), 沿包络列采样 (≤~20 内点), 峰点 (peakU,peakV) 精确
/// 插入。上弧逐点跟随线框凸出部分 — 需求: 尖部与线框凸出部分精确
/// 匹配 (#8237); 交点 (谷分隔) 保证相邻物理数据不重叠。
void segArcPts(const Env& env, const Seg& s, float inv,
               std::vector<float>& au, std::vector<float>& av) {
    const auto& top = env.top;
    au.clear(); av.clear();
    // 基线交点 x (UV): 从峰列向 dir 扫第一个 top≥baseV 的列, 与靠峰侧
    //   邻列线性插值 (峰列 top=peakV<baseV 必不触发; 谷列 top=base≤baseV
    //   必触发 → 必有交点)
    auto crossX = [&](int dir) -> float {
        int xe = (dir < 0) ? s.xl : s.xr;
        for (int x = s.xp; (dir > 0) ? x <= xe : x >= xe; x += dir) {
            if (top[x] < 1e8f && top[x] >= s.baseV) {
                int px = x - dir;                       // 靠峰侧邻列
                if (px < env.lo || px > env.hi || top[px] > 1e8f)
                    return (x + 0.5f) * inv;
                float d = top[x] - top[px];             // ≥0 (离峰渐低)
                float t = (d > 1e-9f) ? (s.baseV - top[px]) / d : 0.0f;
                t = (std::max)(0.0f, (std::min)(1.0f, t));
                return (px + 0.5f + t * float(dir)) * inv;
            }
        }
        return (xe + 0.5f) * inv;   // 防御 (理论不可达)
    };
    float uL = crossX(-1);
    float uR = crossX(+1);
    if (uR < uL) std::swap(uL, uR);
    au.push_back(uL); av.push_back(s.baseV);
    int xa = (std::max)(s.xl, (int)ceilf(uL * env.res - 0.5f));
    int xb = (std::min)(s.xr, (int)floorf(uR * env.res - 0.5f));
    int n = (std::max)(0, xb - xa + 1);
    int step = (std::max)(1, n / 20);
    for (int x = xa; x <= xb; x += step) {
        float u = (x + 0.5f) * inv;
        if (u <= uL || u >= uR || top[x] > 1e8f) continue;
        au.push_back(u); av.push_back(top[x]);
    }
    float pu = s.xpf * inv;
    if (pu > uL && pu < uR) {
        size_t i = 0;
        while (i < au.size() && au[i] < pu) i++;
        au.insert(au.begin() + i, pu);
        av.insert(av.begin() + i, s.peakV);
    }
    au.push_back(uR); av.push_back(s.baseV);
}

/// 单条线框多边形 → 凸起段 (每个上部凸起 = 1 段, 一一对应)
void splitSegs(const std::vector<Vec2>& poly, bool isForest,
               const RecogParams& rp, std::vector<Seg>& segs) {
    Env env;
    buildEnv(poly, (int)rp.envRes, env);
    if (env.hi < env.lo) return;
    auto& top = env.top;                           // 边缘列置无效需可写
    const float inv1 = 1.0f / rp.envRes;
    float frameBot = -1e9f;
    for (int x = env.lo; x <= env.hi; x++)
        if (env.bot[x] > -1e8f && env.bot[x] > frameBot)
            frameBot = env.bot[x];
    // 图片边缘 3 列包络置无效 (clip 裁剪切面不生成贴边实体 #8238)
    for (int x = env.lo; x <= (std::min)(env.hi, 2); x++) top[x] = 1e9f;
    for (int x = (std::max)(env.lo, env.res - 3); x <= env.hi; x++)
        top[x] = 1e9f;
    // 贴图片顶的切面列无效 (线框出顶 → clip 顶边切面假峰 #8238)
    for (int x = env.lo; x <= env.hi; x++)
        if (top[x] < 1e8f && top[x] < 0.008f) top[x] = 1e9f;
    // INF 邻接传播 ×3 (clip 切面列 = 与无效区邻接的有效列 → 无效;
    //   根治切面假峰/长竖线 #8238; 副本快照防链式全灭; 邻接判定限制
    //   在 [lo,hi] 内 — 包络外初始 1e9 不是 INF 源)
    for (int pass = 0; pass < 3; pass++) {
        std::vector<float> orig = top;
        for (int x = env.lo; x <= env.hi; x++) {
            if (orig[x] > 1e8f) continue;
            if ((x - 1 >= env.lo && orig[x - 1] > 1e8f) ||
                (x + 1 <= env.hi && orig[x + 1] > 1e8f))
                top[x] = 1e9f;
        }
    }

    // ── 峰候选: 局部极小 + 平台中心化 (光滑贝塞尔输入, 无噪声) ──
    {
        int nInf = 0;
        for (int x = env.lo; x <= env.hi; x++)
            if (top[x] > 1e8f) nInf++;
        printf("[SEGIN] %s n=%zu x[%.3f,%.3f] y[%.3f,%.3f] cols[%d,%d] inf=%d "
               "top[lo]=%.3f top[hi]=%.3f\n",
               isForest ? "F" : "G", poly.size(),
               poly.empty() ? 0.f : poly.front().x,
               poly.empty() ? 0.f : poly.front().x,
               poly.empty() ? 0.f : poly.front().y,
               poly.empty() ? 0.f : poly.back().y, env.lo, env.hi, nInf,
               top[env.lo] < 1e8f ? top[env.lo] : -1.f,
               top[env.hi] < 1e8f ? top[env.hi] : -1.f);
        fflush(stdout);
    }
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
        int gx = -1;
        float gv = -1e9f;
        for (int x = a; x <= b; x++) {
            if (top[x] > 1e8f) continue;           // 跳过无效列 (边缘/空)
            if (top[x] > gv) { gv = top[x]; gx = x; }
        }
        if (gx < 0) { gx = (a + b) / 2; gv = top[(std::max)(a, (std::min)(b, gx))]; }
        vOut = gv;
        return gx;
    };
    for (size_t i = 0; i < peaks.size() && (int)peaks.size() <= kMaxSegs;
         i++) {
        int p = peaks[i];
        int xl, xr;
        float baseL, baseR;
        // 线框端点基线: env.lo/hi 列可能被边缘无效化 → 向内找最近有效列
        auto endBase = [&](int xe, int dir) {
            for (int x = xe; x >= env.lo && x <= env.hi; x += dir)
                if (top[x] < 1e8f) return top[x];
            return top[xe];
        };
        if (i == 0) {
            xl = env.lo;
            baseL = endBase(env.lo, +1);
        } else {
            xl = valleyBetween(peaks[i - 1], p, baseL);
        }
        if (i + 1 == peaks.size()) {
            xr = env.hi;
            baseR = endBase(env.hi, -1);
        } else {
            xr = valleyBetween(p, peaks[i + 1], baseR);
        }
        Seg s;
        s.xl = xl; s.xr = xr; s.xp = p;
        // 亚箱峰 x: 抛物线插值 top[p±1] — 尖部与线框凸起精确匹配 (#8232)
        s.xpf = float(p) + 0.5f;
        if (p > env.lo && p < env.hi && top[p - 1] < 1e8f &&
            top[p + 1] < 1e8f) {
            float den = top[p - 1] - 2.0f * top[p] + top[p + 1];
            if (fabsf(den) > 1e-9f) {
                float d = 0.5f * (top[p - 1] - top[p + 1]) / den;
                d = (std::max)(-0.5f, (std::min)(0.5f, d));
                s.xpf += d;
            }
        }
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
        s.botV = isForest ? segBotMedian(env, p, 2) : frameBot;
        // 草: 线框全局底 (并集填满线框底部); 树: 峰列局部底 (干到坡面)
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
        // 峰两侧包络斜率拟合 (草斜丛/斜叶根锚对齐凸出方向)
        s.slopeL = fitSlopeTop(env, s.xL, s.xp, inv1);
        s.slopeR = fitSlopeTop(env, s.xp, s.xR, inv1);
        // 凸起弧线折线采样 (草/树物理数据上弧 = 线框凸出部分精确跟随
        //   — 完全以线框上部凸起为标准 #8237)
        segArcPts(env, s, inv1, s.arcU, s.arcV);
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

    // ── 谷边界共享方向 (#8237: 填满线框且不重叠) ──
    //   相邻实体在共享谷点的延伸边 = 同一条曲线 (由谷点统一决定:
    //   方向 = 两侧凸起中轴向下向量的平均; 流出切线 = 两侧弧线端点
    //   切线的平均) → 并集无缝覆盖线框, 互不重叠
    auto axisDown = [&](const Seg& sg, float& vx, float& vy) {
        // 中轴向下向量 = 弧线端点(弦)中点 - 峰点 (向下)
        float cxx = sg.arcU.size() >= 2
            ? 0.5f * (sg.arcU.front() + sg.arcU.back())
            : 0.5f * (float)(sg.xl + sg.xr + 1) / (float)rp.envRes;
        float px = sg.xpf / (float)rp.envRes;
        vx = cxx - px;
        vy = sg.baseV - sg.peakV;                  // >0 (向下)
        float l = sqrtf(vx * vx + vy * vy);
        if (l < 1e-5f) { vx = 0.0f; vy = 1.0f; }
        else { vx /= l; vy /= l; }
    };
    auto arcTan = [&](const Seg& sg, bool tail, float& vx, float& vy) {
        size_t n = sg.arcU.size();
        if (n < 2) { vx = 0.0f; vy = 1.0f; return; }
        if (tail) {
            vx = sg.arcU[n - 1] - sg.arcU[n - 2];
            vy = sg.arcV[n - 1] - sg.arcV[n - 2];
        } else {
            vx = sg.arcU[1] - sg.arcU[0];
            vy = sg.arcV[1] - sg.arcV[0];
        }
        float l = sqrtf(vx * vx + vy * vy);
        if (l < 1e-6f) { vx = 0.0f; vy = 1.0f; }
        else { vx /= l; vy /= l; }
        if (vy < 0.0f) { vx = -vx; vy = -vy; }     // 统一向向下
    };
    for (size_t i = 0; i < segs.size(); i++) {
        segs[i].dirLx = segs[i].dirRx = 0.0f;
        segs[i].dirLy = segs[i].dirRy = 1.0f;
        segs[i].tanLx = segs[i].tanRx = 0.0f;
        segs[i].tanLy = segs[i].tanRy = 1.0f;
    }
    for (size_t i = 0; i + 1 < segs.size(); i++) {
        Seg& A = segs[i];
        Seg& B = segs[i + 1];
        float ax1, ay1, ax2, ay2;
        axisDown(A, ax1, ay1);
        axisDown(B, ax2, ay2);
        float gx = 0.5f * (ax1 + ax2), gy = 0.5f * (ay1 + ay2);
        float gl = sqrtf(gx * gx + gy * gy);
        if (gl < 1e-5f) { gx = 0.0f; gy = 1.0f; }
        else { gx /= gl; gy /= gl; }
        float tx1, ty1, tx2, ty2;
        arcTan(A, true, tx1, ty1);      // A 弧尾切线 (流出)
        arcTan(B, false, tx2, ty2);     // B 弧首切线 (流出)
        float ttx = 0.5f * (tx1 + tx2), tty = 0.5f * (ty1 + ty2);
        float tl = sqrtf(ttx * ttx + tty * tty);
        if (tl < 1e-5f) { ttx = gx; tty = gy; }
        else { ttx /= tl; tty /= tl; }
        A.dirRx = B.dirLx = gx;
        A.dirRy = B.dirLy = gy;
        A.tanRx = B.tanLx = ttx;
        A.tanRy = B.tanLy = tty;
    }

    // ── 端部实体侧边界 = 线框多边形实际边界 (#8238: 线框端部无垂直线) ──
    //   首实体左边界 / 末实体右边界 = 沿用户画的线框边 (从弧线端点到底)
    if (!segs.empty() && (int)poly.size() > 2) {
        auto collectBnd = [&](Seg& sg, bool atRight) {
            float uEnd = atRight ? sg.arcU.back() : sg.arcU.front();
            size_t n = poly.size(), i0 = 0;
            float best = 1e9f;
            for (size_t i = 0; i < n; i++) {
                float d = fabsf(poly[i].x - uEnd) +
                          fabsf(poly[i].y - sg.baseV) * 0.5f;
                if (d < best) { best = d; i0 = i; }
            }
            // 边界方向 = 相邻两点 v 更大 (向下) 的方向
            Vec2 nx0 = poly[(i0 + 1) % n], pv0 = poly[(i0 + n - 1) % n];
            int stp = (nx0.y >= pv0.y) ? 1 : -1;
            std::vector<float>& bu = atRight ? sg.bndRU : sg.bndLU;
            std::vector<float>& bv = atRight ? sg.bndRV : sg.bndLV;
            bu.clear();
            bv.clear();
            bu.push_back(uEnd);
            bv.push_back(atRight ? sg.arcV.back() : sg.arcV.front());
            for (int k = 0; k <= (int)n; k++) {
                size_t i = ((size_t)((long long)i0 + stp * k) % n + n) % n;
                bu.push_back(poly[i].x);
                bv.push_back(poly[i].y);
                if (poly[i].y >= sg.botV - 0.002f) break;   // 到线框底
            }
        };
        collectBnd(segs.front(), false);           // 首实体左边界
        collectBnd(segs.back(), true);             // 末实体右边界
    }
}

/// 贝塞尔直线段
BezSeg bezLine(float x0, float y0, float x1, float y1) {
    return {x0, y0, x0, y0, x1, y1, x1, y1};
}

/// 折线 → Catmull-Rom 贝塞尔样条 (C1 连续; closed 末段回到 P0)
///   shapePreserve: 保形模式 — 极值点切线归零 (锯齿峰/谷精确到达、
///   无过冲乱线 #8235), 其余点切线幅度限幅 — 光滑且贴形
void polylineToBez(Curve& C, bool shapePreserve = false) {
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
        float tx1 = (u2 - u0) / 6.0f, ty1 = (v2 - v0) / 6.0f;
        float tx2 = (u3 - u1) / 6.0f, ty2 = (v3 - v1) / 6.0f;
        if (shapePreserve) {
            // 端点 i: 若相邻段反向 (极值) → 切线 0; 否则限幅 ≤|短段|×1.5
            auto lim = [](float d1, float d2, float& t) {
                if (d1 * d2 < 0.0f) t = 0.0f;
                else {
                    float m = 1.5f * (std::min)(fabsf(d1), fabsf(d2));
                    t = (std::max)(-m, (std::min)(m, t));
                }
            };
            lim(u1 - u0, u2 - u1, tx1);
            lim(v1 - v0, v2 - v1, ty1);
            lim(u2 - u1, u3 - u2, tx2);
            lim(v2 - v1, v3 - v2, ty2);
        }
        BezSeg B;
        B.x0 = u1; B.y0 = v1;
        B.cx1 = u1 + tx1; B.cy1 = v1 + ty1;
        B.cx2 = u2 - tx2; B.cy2 = v2 - ty2;
        B.x1 = u2; B.y1 = v2;
        C.bez.push_back(B);
    }
}

/// 单段 → Entity/Curve/SwayLine (输入已 UV)
void emitSeg(const Seg& s, bool isForest, const RecogParams& rp,
             Result& out) {
    const float peakU = s.xpf / rp.envRes;   // 亚箱峰点 (尖部精确匹配 #8232)
    const float peakV = s.peakV;
    const float baseV = s.baseV;
    const float botV = s.botV;
    const float midU = (s.xL + s.xR + 1.0f) * 0.5f / rp.envRes;
    const float halfWu = 0.5f * s.width;   // UV (width 已是 UV)
    const float inv = 1.0f / rp.envRes;
    // 水平硬界 (物理数据禁重叠 #8232):
    //   terr = 领地界 (相邻峰间谷列中心; 相邻段共享谷列 → 边界精确相接)
    const float terrL = (s.xl + 0.5f) * inv, terrR = (s.xr + 0.5f) * inv;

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
            // 三角形树冠: 顶点=亚箱峰点 (精确匹配 #8232), 斜边沿峰侧包络
            // 拟合斜率 (贴合实际凸起边缘) 向下延伸到冠底; 水平 clamp 领地
            // (禁重叠 #8232)
            crownV = baseV + rp.triCrownExt * s.depth;
            crownV = (std::min)(crownV, botV);
            float cotL = (s.slopeL < -1e-4f)
                ? -s.slopeL / (std::max)(s.depth, 1e-4f)
                : ((s.xp > s.xL)
                    ? float(s.xp - s.xL) * inv / (std::max)(s.depth, 1e-4f)
                    : 0.3f);
            float cotR = (s.slopeR > 1e-4f)
                ? s.slopeR / (std::max)(s.depth, 1e-4f)
                : ((s.xR > s.xp)
                    ? float(s.xR - s.xp) * inv / (std::max)(s.depth, 1e-4f)
                    : 0.3f);
            float hEx = crownV - peakV;
            float uL = (std::min)(peakU,
                (std::max)(terrL, peakU - hEx * cotL));
            float uR = (std::max)(peakU,
                (std::min)(terrR, peakU + hEx * cotR));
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
            // 椭圆树冠: 顶点 = 亚箱峰点 peakV (尖部精确匹配 #8232 — 压缩
            // 也不低于峰点); 垂直半径 b = min(凸起深, 到线框底距离一半) →
            // 冠底 crownV=peakV+2b ≤ botV 永不出框; 水平半径收缩到领地内
            // 峰点两侧 (禁重叠); GPU 归属域 b=(crownV-vTop)/2 同形
            float b = (std::min)(s.depth,
                (std::max)((botV - peakV) * 0.5f, 0.002f));
            crownV = peakV + 2.0f * b;
            crown.species = PT_Broadleaf;
            E.type = PT_Broadleaf;
            E.crownV = crownV;
            E.vTop = peakV;
            float rx = (std::min)(halfWu,
                (std::min)(peakU - terrL, terrR - peakU));
            rx = (std::max)(rx, 0.0008f);
            radius = rx;
            constexpr int kN = 24;
            for (int i = 0; i < kN; i++) {
                float a = 6.2831853f * float(i) / float(kN);
                crown.u.push_back(peakU + rx * cosf(a));
                crown.v.push_back(peakV + b + b * sinf(a));
            }
            polylineToBez(crown, true);   // 保形: 无过冲穿插邻冠 #8238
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
    } else {
        // ── 草丛/草叶 (风主需求逐字, 完整叶形): 完全以线框上部凸起为
        //    标准 — 上弧 = 凸起弧线光滑样条 (谷→峰→谷 逐点, 尖部精确);
        //    叶身 = 沿凸起中轴向下【平滑弯曲】延伸到线框底 (共享谷边界
        //    曲线 → 相邻叶无缝拼合: 并集填满线框且不重叠);
        //    纯绿封闭贝塞尔曲线 (尖+身完整, 非只尖尖) ──
        Curve tf;
        tf.kind = s.blade ? CK_Blade : CK_Tuft;
        tf.isForest = false;
        tf.closed = true;
        tf.species = s.blade ? PT_GrassBlade
                   : (s.tri ? PT_GrassTuftTri : PT_GrassTuftArc);
        E.type = tf.species;
        float uL = terrL, uR = terrR;
        if (s.arcU.size() >= 2) {
            uL = (std::max)(s.arcU.front(), terrL);
            uR = (std::min)(s.arcU.back(), terrR);
            // 上弧: 凸起弧线 → 保形 Catmull-Rom (极值点切线归零 →
            //   峰谷精确、光滑无过冲)
            Curve arc;
            arc.u = s.arcU;
            arc.v = s.arcV;
            arc.closed = false;
            polylineToBez(arc, true);
            tf.bez = std::move(arc.bez);
        }
        if (uR < uL) std::swap(uL, uR);
        if (tf.bez.empty()) {
            // 防御: 弧线退化 → 峰点三角
            tf.bez.push_back(bezLine(uL, baseV, peakU, peakV));
            tf.bez.push_back(bezLine(peakU, peakV, uR, baseV));
        }
        // 沿共享谷方向平滑弯曲延伸到线框底 (dir/tan 由 splitSegs 后处理
        //   按谷统一给出 → 相邻叶共享同一条边界曲线 → 无缝填满不重叠)
        float dxnL = s.dirLx, dynL = s.dirLy;          // 左谷延伸方向
        float dxnR = s.dirRx, dynR = s.dirRy;          // 右谷延伸方向
        float drop = (std::max)(botV - baseV, 0.0f);
        float tR = (dynR > 1e-4f) ? drop / dynR : 0.0f;
        float tL = (dynL > 1e-4f) ? drop / dynL : 0.0f;
        float xRe = (std::max)(0.0f, (std::min)(1.0f, uR + dxnR * tR));
        float xLe = (std::max)(0.0f, (std::min)(1.0f, uL + dxnL * tL));
        // 右延伸边: 出发沿谷流出切线 tanR, 平滑弯向谷方向 dirR
        BezSeg BR;
        BR.x0 = uR; BR.y0 = baseV;
        BR.cx1 = uR + s.tanRx * 0.28f * drop;
        BR.cy1 = baseV + s.tanRy * 0.28f * drop;
        BR.cx2 = xRe - dxnR * 0.28f * drop;
        BR.cy2 = botV - dynR * 0.28f * drop;
        BR.x1 = xRe; BR.y1 = botV;
        // 左延伸边 (反向: 底左 → 弧首; 与左邻的右延伸边精确重合)
        BezSeg BL;
        BL.x0 = xLe; BL.y0 = botV;
        BL.cx1 = xLe - dxnL * 0.28f * drop;
        BL.cy1 = botV - dynL * 0.28f * drop;
        BL.cx2 = uL - s.tanLx * 0.28f * drop;
        BL.cy2 = baseV - s.tanLy * 0.28f * drop;
        BL.x1 = uL; BL.y1 = baseV;
        // 右延伸边: 末实体 = 线框右端实际边界 (无垂直线); 中间 = 共享谷曲线
        bool hasBR = !s.bndRU.empty();
        bool hasBL = !s.bndLV.empty();
        float bxR = xRe, bxL = xLe;
        if (hasBR) {
            Curve b;
            b.u = s.bndRU;
            b.v = s.bndRV;
            b.closed = false;
            polylineToBez(b, true);
            for (const auto& Z : b.bez) tf.bez.push_back(Z);
            bxR = s.bndRU.back();
        } else {
            tf.bez.push_back(BR);
        }
        // 左延伸边 (反向: 底左 → 弧首); 首实体 = 线框左端实际边界
        if (hasBL) {
            std::vector<float> ru(s.bndLU.rbegin(), s.bndLU.rend());
            std::vector<float> rv(s.bndLV.rbegin(), s.bndLV.rend());
            Curve b;
            b.u = std::move(ru);
            b.v = std::move(rv);
            b.closed = false;
            polylineToBez(b, true);
            for (const auto& Z : b.bez) tf.bez.push_back(Z);
            bxL = s.bndLU.back();
        } else {
            tf.bez.push_back(BL);
        }
        tf.bez.push_back(bezLine(bxR, botV, bxL, botV));
        float cxm = 0.5f * (bxL + bxR);
        tf.rU = cxm;                     // 底边中点 (叶摆显示支点)
        tf.rV = botV;
        // 折线 (u/v: 诊断/重叠断言; bez 为最终物理数据)
        tf.u = s.arcU;
        tf.v = s.arcV;
        tf.u.push_back(xRe); tf.v.push_back(botV);
        tf.u.push_back(xLe); tf.v.push_back(botV);
        E.cx = cxm;                      // 底边中点 (GPU 摆动支点/归属根)
        E.rootX = cxm;
        E.cy = 0.5f * (peakV + botV);
        E.crownV = peakV;
        E.trunkX = peakU;                // 尖 x (横波斜中轴 lerp 到顶)
        E.radius = (std::max)(0.5f * (uR - uL), 0.0008f);
        E.grassW = uR - uL;              // 全宽 (草波动波长/波幅基准)
        E.areaF = (uR - uL) * (botV - peakV);
        out.curves.push_back(std::move(tf));
        SwayLine L;
        L.x = E.cx; L.yRoot = botV; L.yTop = peakV;
        L.halfW = s.blade ? E.radius                  // 叶: 窄条半宽 (茎弯域)
                          : (std::max)(0.002f, 0.15f * E.radius);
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
/// 多边形裁剪到 [0,1]² 图片矩形 (Sutherland-Hodgman) — 出图线框段
///   不生成物理数据 (风主: 画到图片外的绿色线条 = 狗屎, 根治)
static std::vector<Vec2> clipPolyRect(const std::vector<Vec2>& poly) {
    auto clipEdge = [](std::vector<Vec2> in, bool xAxis, float lo,
                       float hi, bool keepGe) {
        std::vector<Vec2> out;
        auto inside = [&](const Vec2& p) {
            float v = xAxis ? p.x : p.y;
            return keepGe ? v >= lo : v <= hi;
        };
        auto hit = [&](const Vec2& a, const Vec2& b) {
            float va = xAxis ? a.x : a.y;
            float vb = xAxis ? b.x : b.y;
            float bd = keepGe ? lo : hi;    // 交点在正确边界上 (#8238 修复:
            float t = (bd - va) / (vb - va); //  上界误用 lo 致多边形塌缩)
            if (vb - va == 0.0f) return a;   // 平行防御
            return Vec2{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
        };
        size_t n = in.size();
        for (size_t i = 0; i < n; i++) {
            Vec2 a = in[i], b = in[(i + 1) % n];
            bool inA = inside(a), inB = inside(b);
            if (inA) {
                out.push_back(a);
                if (!inB) out.push_back(hit(a, b));
            } else if (inB) {
                out.push_back(hit(a, b));
            }
        }
        return out;
    };
    std::vector<Vec2> p = poly;
    p = clipEdge(p, true, 0.0f, 1.0f, true);    // x ≥ 0
    p = clipEdge(p, true, 0.0f, 1.0f, false);   // x ≤ 1
    p = clipEdge(p, false, 0.0f, 1.0f, true);   // y ≥ 0
    p = clipEdge(p, false, 0.0f, 1.0f, false);  // y ≤ 1
    return p;
}

bool recognize(const std::vector<std::vector<Vec2>>& forestPolys,
               const std::vector<std::vector<Vec2>>& grassPolys,
               Result& out, const RecogParams& rp) {
    out = Result{};
    double t0 = platformGetTime();
    for (const auto& poly0 : forestPolys) {
        std::vector<Vec2> poly = clipPolyRect(poly0);
        if (poly.size() < 3) continue;
        std::vector<Seg> segs;
        splitSegs(poly, true, rp, segs);
        for (const auto& s : segs)
            (s.blade ? out.nTriF : (s.tri ? out.nTriF : out.nArcF))++;
        out.segTotal += (int)segs.size();
        for (const auto& s : segs) emitSeg(s, true, rp, out);
    }
    for (const auto& poly0 : grassPolys) {
        std::vector<Vec2> poly = clipPolyRect(poly0);
        if (poly.size() < 3) continue;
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
                    "\"slot\":\"%s\",\"closed\":%s,\"bez\":[",
                i ? ",\n" : "", i, curveKindName(C.kind),
                plantTypeName(C.species),
                C.isForest ? "forest" : "grass", C.closed ? "true" : "false");
        // bez 控制点全量导出 (草丛物理数据 log 数值分析 #8238)
        for (size_t j = 0; j < C.bez.size(); j++) {
            const BezSeg& B = C.bez[j];
            fprintf(fp, "%s[%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f]",
                    j ? "," : "", B.x0, B.y0, B.cx1, B.cy1, B.cx2, B.cy2,
                    B.x1, B.y1);
        }
        fprintf(fp, "]}");
    }
    fprintf(fp, "\n  ]\n}\n");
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

/// 线框多边形可视化 (诊断: 树=红, 草=蓝 — 物理数据隔离审查 #8235)
bool exportPolys(const std::vector<std::vector<Vec2>>& forestPolys,
                 const std::vector<std::vector<Vec2>>& grassPolys,
                 const uint8_t* px, int pw, int ph, const char* outPath) {
    if (!px || pw < 8 || ph < 8) return false;
    std::vector<uint8_t> img(px, px + (size_t)pw * ph * 4);
    auto putPx = [&](int x, int y, int cr, int cg, int cb) {
        if (x < 0 || y < 0 || x >= pw || y >= ph) return;
        uint8_t* p = &img[((size_t)y * pw + x) * 4];
        p[0] = (uint8_t)cr; p[1] = (uint8_t)cg; p[2] = (uint8_t)cb;
    };
    float thick = (std::max)(2.0f, pw / 1024.0f);
    auto line = [&](float u0, float v0, float u1, float v1, int cr, int cg,
                    int cb) {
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
                    putPx((int)cx + ox, (int)cy + oy, cr, cg, cb);
        }
    };
    auto drawPolys = [&](const std::vector<std::vector<Vec2>>& ps, int cr,
                         int cg, int cb) {
        for (const auto& poly : ps) {
            size_t n = poly.size();
            if (n < 2) continue;
            for (size_t i = 0; i < n; i++) {
                const Vec2& a = poly[i];
                const Vec2& b = poly[(i + 1) % n];
                line(a.x, a.y, b.x, b.y, cr, cg, cb);
            }
        }
    };
    drawPolys(forestPolys, 255, 60, 60);   // 树线框 = 红
    drawPolys(grassPolys, 60, 120, 255);   // 草线框 = 蓝
    return stbi_write_png(outPath, pw, ph, 4, img.data(), pw * 4) != 0;
}

} // namespace swayrecog
