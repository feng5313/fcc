// ============================================================================
// procedural_textures7.cpp — 器物专用结构化法线贴图 (#2662风主#12541)
//
// 根治: 器物FS法线原采样通用uPerlinNormalTex(无结构噪声) → 板缝/桶箍/
// 标签处毫无凹凸。本文件为10种器物各生成与其albedo同布局同特征的高度场
// (板缝槽/框沿凸/钉坑/筋带/开裂纹/轮纹/缝线), 中心差分编码成梯度图:
//   R = 局部浮雕幅度amp[0,1](FS侧再缩放, 玻璃/釉面低木石高)
//   G = dhdx/4+0.5, B = dhdy/4+0.5 (与uPerlinNormalTex同编码, FS: *4-2)
// 差分u向wrap(经度无缝), v向clamp。特征公式与procedural_textures6逐段
// 对齐(同seed同布局), 生成种子须与albedo一致(2605+kind)。
// ============================================================================
#include "procedural_textures.h"
#include "noise_engine.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace ptex {
namespace {

const float PI7 = 3.14159265f;

// 周期value noise(与textures6同式 — 特征对齐前提)
inline float vnoiseP(float x, float y, int period) {
    int xi = (int)floorf(x), yi = (int)floorf(y);
    float xf = x - (float)xi, yf = y - (float)yi;
    auto h = [period](int a, int b) {
        a = ((a % period) + period) % period;
        return ptex::hash01(a * 73856093 + b * 19349663);
    };
    float u = smootherstep(xf), v = smootherstep(yf);
    return lerp(lerp(h(xi, yi), h(xi + 1, yi), u),
                lerp(h(xi, yi + 1), h(xi + 1, yi + 1), u), v);
}
inline float fbmP7(float x, float y, int period, uint32_t seedShift) {
    float sum = 0.0f, amp = 0.5f;
    for (int o = 0; o < 3; o++) {
        sum += vnoiseP(x, y + (float)seedShift * 0.017f, period << o) * amp;
        amp *= 0.5f;
        x *= 2.0f;
    }
    return sum;
}

// 高度场采样结果: h=高度(基0.5, 凸+凹-), amp=浮雕幅度[0,1]
struct Hx { float h, amp; };

// 噪声实例缓存(每纹理一次构造, 逐像素零构造开销)
struct NCtx {
    PerlinNoise2D s0, s2, s3, s4, s7, s8, s9, s11, s21;
    explicit NCtx(uint32_t seed)
        : s0(seed), s2(seed + 2), s3(seed + 3), s4(seed + 4), s7(seed + 7),
          s8(seed + 8), s9(seed + 9), s11(seed + 11), s21(seed + 21) {}
};

// 椭圆盘命中(与ArtTex.disc同几何)
inline bool discHit(float u, float v, float cu, float cv, float ru, float rv) {
    float dx = u - cu, dy = v - cv;
    return dx * dx / (ru * ru + 1e-9f) + dy * dy / (rv * rv + 1e-9f) <= 1.0f;
}

// 木箱竖板条几何(与planksVertical分区一致): 返回板内坐标/板号
inline void plankUV(float u, float v0, float v1, float v, int planks,
                    int& pi, float& inP, bool& inBand) {
    inBand = (v >= v0 && v <= v1);
    if (!inBand) { pi = 0; inP = 0.0f; return; }
    const float u0 = 8.0f / 255.0f, u1 = 247.0f / 255.0f;
    float fu = (u - u0) / (u1 - u0) * (float)planks;
    pi = (int)fu;
    if (pi >= planks) pi = planks - 1;
    inP = fu - (float)pi;
}

// ---- 各器物高度场(u,v∈[0,1]; 特征区段与albedo逐段一致) ----
Hx artHeight(int kind, float u, float v, uint32_t seed, const NCtx& nc) {
    float h = 0.5f, amp = 0.3f;
    switch (kind) {
    case 0: {  // 啤酒瓶: 玻璃波纹+纸标凸+金箔带凸+盖锯齿
        h += nc.s0.noise(u * 6.0f, v * 3.0f) * 0.035f;
        if (v < 0.02f) {
            h -= 0.06f; amp = 0.5f;                       // 底环
        } else if (v < 0.83f) {
            if (v >= 0.10f && v <= 0.38f) {               // 纸标凸贴
                h += 0.32f; amp = 0.55f;
                h += nc.s11.noise(u * 10.0f, v * 10.0f) * 0.03f;
                if (v > 0.100f && v < 0.116f) h += 0.05f; // 上缘棱
                if (v > 0.352f && v < 0.368f) h += 0.05f; // 下缘棱
            }
            if (v >= 0.72f) {                             // 金箔颈带凸
                h += 0.28f; amp = 0.5f;
                h += nc.s3.noise(u * 9.0f, v * 30.0f) * 0.025f;
                if (v > 0.745f && v < 0.768f) h += 0.05f; // 红颈环
            }
        } else if (v < 0.855f) {                          // 盖下沿24瓣锯齿
            amp = 1.0f;
            h += 0.10f * (0.5f + 0.5f * sinf(u * 48.0f * PI7));
        } else {                                          // 盖顶
            amp = 0.35f;
            h += nc.s7.noise(u * 8.0f, v * 14.0f) * 0.03f;
        }
        for (int i = 0; i < 18; i++) {                    // 压纹点环坑
            float cu = (float)i / 18.0f + 1.0f / 36.0f;
            if (discHit(u, v, cu, 0.052f, 0.012f, 0.008f)) {
                h -= 0.08f; amp = 0.8f;
            }
        }
        break;
    }
    case 1: {  // 易拉罐: 水平拉丝+翻缘棱+拉环面板凸
        if (v < 0.035f) {
            h -= 0.05f; amp = 0.5f;                       // 底环
        } else if (v < 0.784f) {                          // 罐身拉丝横纹
            amp = 0.5f;
            h += nc.s0.noise(u * 3.0f, v * 190.0f) * 0.045f;
            if (v > 0.278f) h += 0.03f;                   // 印刷带微凸
        } else if (v < 0.855f) {
            amp = 0.6f;
            if (v < 0.831f) {
                h += nc.s0.noise(u * 3.0f, v * 150.0f) * 0.03f;
            } else {
                h += 0.14f;                               // 翻缘亮环棱
            }
        } else {                                          // 盖
            amp = 0.55f;
            h += nc.s2.noise(u * 30.0f, v * 60.0f) * 0.02f;
            float dx = (u - 0.5f) / 0.145f, dy = (v - 0.933f) / 0.036f;
            float d2 = dx * dx + dy * dy;
            if (d2 <= 1.0f) {                             // 拉环面板
                h += (d2 > 0.5f) ? 0.10f : 0.05f; amp = 0.9f;
            }
            if (dx * dx + dy * dy < 0.05f) h += 0.06f;    // 铆钉凸
        }
        break;
    }
    case 2: {  // 瓷花瓶: 橘皮釉+开片槽+青花微凸
        amp = 0.3f;
        h += nc.s0.noise(u * 18.0f, v * 18.0f) * 0.022f;  // 橘皮釉
        float cn = nc.s9.noise(u * 11.0f, v * 11.0f);     // 开片(同albedo seed+9)
        if (fabsf(cn) < 0.028f) { h -= 0.10f; amp = 1.0f; }
        float bw = fbmP7(u * 9.0f, v * 7.0f, 9, seed + 8);// 青花残凸
        if (bw > 0.52f && vnoiseP(u * 24.0f, v * 4.0f, 24) > 0.30f) {
            h += 0.03f; amp = std::max(amp, 0.5f);
        }
        if (v > 0.935f) { h += 0.02f; amp = 0.15f; }      // 内腔平滑
        if (v > 0.033f && v < 0.043f) h += 0.045f;        // 足环线
        if (v > 0.052f && v < 0.062f) h += 0.045f;
        if (v > 0.938f && v < 0.949f) h += 0.04f;         // 口沿线
        break;
    }
    case 3: {  // 瓦罐: 粗陶颗粒+轮纹槽+脊线凸+窑斑
        amp = 0.7f;
        h += nc.s0.noise(u * 26.0f, v * 26.0f) * 0.06f;
        if (v > 0.04f && v < 0.90f)                       // 拉坯轮纹槽
            h -= 0.055f * (0.5f + 0.5f * sinf(v * 107.1f));
        for (float cc : {0.42f, 0.60f}) {                 // 拉坯脊线凸
            float yy = cc * 255.0f + sinf(u * 4.0f * PI7) * 2.0f;
            if (fabsf(v * 255.0f - yy) < 2.2f) {
                h += 0.07f; amp = std::max(amp, 0.9f);
            }
        }
        for (int i = 0; i < 34; i++) {                    // 窑斑凸点(同albedo hash)
            float hv2 = hash01(i * 131 + (int)seed + 9);
            float hu = hash01(i * 57 + (int)seed);
            float hv = hash01(i * 91 + (int)seed + 5);
            float r = 0.004f + hv2 * 0.006f;
            if (discHit(u, v, hu, 0.08f + hv * 0.68f, r, r)) {
                h += 0.045f; amp = std::max(amp, 0.85f);
            }
        }
        if (v > 0.955f && v < 0.978f) h += 0.10f;         // 厚口沿
        if (v >= 0.978f) { h -= 0.05f; amp = 0.4f; }      // 内腔
        if (v < 0.025f) h -= 0.04f;                       // 底火痕
        break;
    }
    case 4: {  // 木箱(#2662新分区): 竖板缝深槽+横板缝+框木纹+钉坑
        if (v >= 0.9255f && v <= 0.9961f) {               // FRAME v[0.93,0.995]
            amp = 0.85f;
            h += nc.s21.noise(u * 42.0f, v * 5.0f) * 0.035f;
            for (int i = 0; i < 8; i++) {                 // 钉坑×8
                float cu = 0.03f + ((float)i + 0.5f) / 8.0f * 0.94f;
                if (discHit(u, v, cu, 0.9625f, 0.010f, 0.010f)) {
                    h -= 0.30f; amp = 1.0f;
                }
            }
        } else if (v >= 0.7451f && v <= 0.9020f) {        // TOP v[0.75,0.90] 4横板
            amp = 1.0f;
            float fv = (v - 0.75f) / 0.15f;
            float fy = fv * 4.0f;
            int pi = std::min(3, (int)fy);
            float inP = fy - (float)pi;
            h += (hash01(pi * 41 + (int)seed + 7) - 0.5f) * 0.07f;
            float g2 = nc.s7.noise(u * 3.0f, inP * 46.0f);
            if (g2 > 0.42f) h -= 0.05f * (g2 - 0.42f) * 2.0f;
            if (inP > 0.94f) h -= 0.55f;                  // 横板缝槽
        } else if (v >= 0.5294f && v <= 0.7216f) {        // SIDE v[0.53,0.72]
            int pi; float inP; bool inB;
            plankUV(u, 0.5294f, 0.7216f, v, 5, pi, inP, inB);
            amp = 1.0f;
            h += (hash01(pi * 97 + (int)seed + 3) - 0.5f) * 0.07f;
            float vLoc = (v - 0.5294f) / 0.1922f;
            float g2 = nc.s3.noise(inP * 26.0f, vLoc * 20.0f);
            if (g2 > 0.42f) h -= 0.05f * (g2 - 0.42f) * 2.2f;
            if (inP > 0.96f) h -= 0.55f;                  // 竖板缝槽
        } else if (v >= 0.0294f && v <= 0.5020f) {        // FACE v[0.03,0.50]
            int pi; float inP; bool inB;
            plankUV(u, 0.0294f, 0.5020f, v, 5, pi, inP, inB);
            amp = 1.0f;
            h += (hash01(pi * 97 + (int)seed) - 0.5f) * 0.07f;
            float vLoc = (v - 0.0294f) / 0.4726f;
            float g2 = nc.s0.noise(inP * 26.0f, vLoc * 20.0f);
            if (g2 > 0.42f) h -= 0.05f * (g2 - 0.42f) * 2.2f;
            if (inP > 0.96f) h -= 0.55f;                  // 竖板缝槽
        } else {
            amp = 0.25f;                                  // 分区缝带平
        }
        break;
    }
    case 5: {  // 宝箱: 板缝槽+铁箍凸+铆钉+锁牌凸+钥匙孔凹
        if (v >= 0.882f) {
            if (u >= 0.0392f && u <= 0.1216f) {           // 铁箍条凸
                h += 0.22f; amp = 0.9f;
                h += nc.s4.noise(u * 8.0f, v * 40.0f) * 0.02f;
                for (int k = 0; k < 3; k++) {             // 3铆钉凸
                    if (discHit(u, v, 0.08f, 0.895f + (float)k * 0.045f,
                                0.0075f, 0.0075f))
                        h += 0.09f;
                }
            } else if (u >= 0.40f && u <= 0.604f) {       // 铜锁牌凸台
                h += 0.28f; amp = 0.9f;
                if (u < 0.416f || u > 0.588f || v < 0.898f || v > 0.980f)
                    h -= 0.06f;                           // 边缘斜面
                if (discHit(u, v, 0.5f, 0.925f, 0.014f, 0.016f))
                    h -= 0.15f;                           // 钥匙孔
                if (u > 0.486f && u < 0.514f && v > 0.922f && v < 0.965f)
                    h -= 0.15f;                           // 孔下槽
                if (v < 0.906f && u > 0.463f && u < 0.537f)
                    h -= 0.10f;                           // 锁梁豁口
            } else { amp = 0.4f; }
        } else {
            // 三段板条(face/lid/side): 板缝横槽
            struct Band { float y0, y1; int rows; };
            const Band bands[3] = {{8.0f, 97.0f, 3}, {102.0f, 179.0f, 3},
                                   {184.0f, 219.0f, 2}};
            float yy = v * 255.0f;
            for (int b = 0; b < 3; b++) {
                if (yy < bands[b].y0 || yy > bands[b].y1) continue;
                float ph = (bands[b].y1 - bands[b].y0) / (float)bands[b].rows;
                float fy = (yy - bands[b].y0) / ph;
                int pi = (int)fy;
                if (pi >= bands[b].rows) pi = bands[b].rows - 1;
                float inP = fy - (float)pi;
                amp = 0.95f;
                uint32_t sd = seed + (uint32_t)b;
                h += (hash01(pi * 41 + (int)sd) - 0.5f) * 0.06f;
                if (inP > 0.93f) h -= 0.50f;              // 板缝横槽
                break;
            }
            h += nc.s0.noise(u * 20.0f, v * 8.0f) * 0.03f;
        }
        break;
    }
    case 6: {  // 油桶: 双筋凸带+锈斑粗糙+焊缝槽
        amp = 0.3f;
        h += nc.s0.noise(u * 6.0f, v * 5.0f) * 0.03f;
        for (float cv : {0.218f, 0.782f}) {               // 双加强筋余弦凸带
            float dv = fabsf(v - cv);
            if (dv < 0.030f) {
                h += 0.26f * 0.5f * (1.0f + cosf(dv / 0.030f * PI7));
                amp = 1.0f;
            }
        }
        for (int i = 0; i < 40; i++) {                    // 锈斑粗糙(同albedo hash)
            float hv = hash01(i * 117 + (int)seed + 3);
            float hu = hash01(i * 63 + (int)seed);
            float vv = (hv < 0.5f) ? 0.02f + hv * 0.16f
                                   : 0.86f + (hv - 0.5f) * 0.12f;
            float r = 0.008f + hv * 0.010f;
            if (discHit(u, v, hu, vv, r, r * 0.8f)) {
                h += (hash01(i * 31 + (int)seed) - 0.5f) * 0.07f;
                amp = std::max(amp, 0.75f);
            }
        }
        if (u < 0.012f || u > 0.994f) { h -= 0.07f; amp = 0.8f; } // 焊缝
        if (v > 0.965f) amp = 0.3f;                       // 顶盘平滑
        if (v < 0.035f) { h -= 0.04f; amp = 0.5f; }
        break;
    }
    case 7: {  // 橡木桶: 桶板缝竖槽+木纹+箍凸+铆钉+端面年轮
        amp = 0.85f;
        int stave = std::min(15, (int)(u * 16.0f));
        float fu = u * 16.0f - (float)stave;
        PerlinNoise2D pnp(seed + (uint32_t)stave * 173u); // 板内木纹(每板同albedo)
        float g2 = pnp.noise(fu * 30.0f, v * 16.0f);
        if (g2 > 0.42f) h -= 0.05f * (g2 - 0.42f) * 2.2f;
        h += (hash01(stave * 53 + (int)seed) - 0.5f) * 0.06f;
        if (fu > 0.955f) h -= 0.50f;                      // 板缝槽
        if (u >= 0.30f && u <= 0.40f && v >= 0.90f) {     // 镀锌箍凸
            h += 0.22f; amp = 0.9f;
            for (int k = 0; k < 3; k++)
                if (discHit(u, v, 0.315f + (float)k * 0.035f, 0.942f,
                            0.005f, 0.005f))
                    h += 0.10f;                           // 铆钉凸
        } else if (u >= 0.439f && u <= 0.522f && v >= 0.90f) {
            h += 0.10f; amp = 0.5f;                       // 木塞凸
        }
        if (v < 0.02f || v > 0.98f) {                     // 端面年轮
            h += 0.03f * sinf(sqrtf((u - 0.5f) * (u - 0.5f)
                                    + (v - 0.5f) * (v - 0.5f)) * 90.0f);
            amp = 0.6f;
        }
        break;
    }
    case 8: {  // 足球: Voronoi缝槽(与albedo同构)+皮面毛孔
        struct Socc { float V[12][3]; float F[20][3]; };
        static const Socc sc = [] {
            const float PHI = 1.618034f;
            Socc s;
            float cand[12][3];
            int k = 0;
            for (int sy = -1; sy <= 1; sy += 2)
                for (int sz = -1; sz <= 1; sz += 2) {
                    cand[k][0] = 0; cand[k][1] = (float)sy;
                    cand[k][2] = PHI * (float)sz; k++;
                }
            for (int sx = -1; sx <= 1; sx += 2)
                for (int sy = -1; sy <= 1; sy += 2) {
                    cand[k][0] = (float)sx; cand[k][1] = PHI * (float)sy;
                    cand[k][2] = 0; k++;
                }
            for (int sx = -1; sx <= 1; sx += 2)
                for (int sz = -1; sz <= 1; sz += 2) {
                    cand[k][0] = PHI * (float)sx; cand[k][1] = 0;
                    cand[k][2] = (float)sz; k++;
                }
            for (int i = 0; i < 12; i++) {
                float l = sqrtf(cand[i][0] * cand[i][0] + cand[i][1] * cand[i][1]
                                + cand[i][2] * cand[i][2]);
                for (int c = 0; c < 3; c++) s.V[i][c] = cand[i][c] / l;
            }
            float dmin = 1e9f;
            for (int i = 0; i < 12; i++)
                for (int j = i + 1; j < 12; j++) {
                    float dx = s.V[i][0] - s.V[j][0],
                          dy = s.V[i][1] - s.V[j][1],
                          dz = s.V[i][2] - s.V[j][2];
                    float d = dx * dx + dy * dy + dz * dz;
                    if (d < dmin) dmin = d;
                }
            float d2t = dmin * 1.10f;
            int f = 0;
            for (int i = 0; i < 12 && f < 20; i++)
                for (int j = i + 1; j < 12 && f < 20; j++)
                    for (int m = j + 1; m < 12 && f < 20; m++) {
                        auto dist2 = [&](int a, int b) {
                            float dx = s.V[a][0] - s.V[b][0],
                                  dy = s.V[a][1] - s.V[b][1],
                                  dz = s.V[a][2] - s.V[b][2];
                            return dx * dx + dy * dy + dz * dz;
                        };
                        if (dist2(i, j) < d2t && dist2(j, m) < d2t
                            && dist2(i, m) < d2t) {
                            float sx = s.V[i][0] + s.V[j][0] + s.V[m][0];
                            float sy = s.V[i][1] + s.V[j][1] + s.V[m][1];
                            float sz = s.V[i][2] + s.V[j][2] + s.V[m][2];
                            float l = sqrtf(sx * sx + sy * sy + sz * sz);
                            s.F[f][0] = sx / l; s.F[f][1] = sy / l;
                            s.F[f][2] = sz / l;
                            f++;
                        }
                    }
            return s;
        }();
        float phi = v * PI7;
        float spv = sinf(phi), cpv = cosf(phi);
        float th = u * 2.0f * PI7;
        float dx = spv * cosf(th), dy = cpv, dz = spv * sinf(th);
        float d1 = 1e9f, d2n = 1e9f;
        auto ang = [](const float* a, float bx, float by, float bz) {
            return acosf(std::clamp(a[0] * bx + a[1] * by + a[2] * bz,
                                    -1.0f, 1.0f));
        };
        for (int i = 0; i < 12; i++) {
            float d = ang(sc.V[i], dx, dy, dz);
            if (d < d1) { d2n = d1; d1 = d; } else if (d < d2n) d2n = d;
        }
        for (int i = 0; i < 20; i++) {
            float d = ang(sc.F[i], dx, dy, dz);
            if (d < d1) { d2n = d1; d1 = d; } else if (d < d2n) d2n = d;
        }
        float sw = d2n - d1;
        if (sw < 0.030f) {                                // 缝槽V形
            h -= 0.34f * (1.0f - sw / 0.030f * 0.45f);
            amp = 1.0f;
        } else {                                          // 皮面毛孔微凹
            h -= 0.018f * hash01((int)(dx * 421.0f) * 31
                                 + (int)(dy * 421.0f) * 17
                                 + (int)(dz * 421.0f) * 7);
            amp = 0.3f;
        }
        break;
    }
    case 9: default: {  // 网球: 缝槽V形+缝缘凸+绒毛
        amp = 0.9f;
        h += nc.s0.noise(u * 9.0f, v * 9.0f) * 0.05f;     // 绒毛
        float phi = v * PI7 - PI7 * 0.5f;
        float th = u * 2.0f * PI7;
        float dv = fabsf(phi - 1.05f * sinf(2.0f * th));
        if (dv < 0.075f) {                                // 缝槽
            h -= 0.30f * (1.0f - dv / 0.075f * 0.5f);
            amp = 1.0f;
        } else if (dv < 0.105f) {
            h += 0.035f;                                  // 缝缘凸
        }
        break;
    }
    }
    return {h, amp};
}

}  // namespace

// ----------------------------------------------------------------------------
// generateArtifactNormal — 器物kind专用结构化法线贴图 256×256
// kind 0..9 与generateArtifactTexture同布局; seed须与albedo一致(特征对齐)
// ----------------------------------------------------------------------------
Texture generateArtifactNormal(int kind, uint32_t seed) {
    const int W = 256, H = 256;
    Texture tex;
    tex.width = W;
    tex.height = H;
    tex.channels = 4;
    tex.data.assign((size_t)W * H * 4, 255);
    NCtx nc(seed);
    // 高度/幅度场(与albedo同采样u=x/255, v=y/255)
    std::vector<float> hh((size_t)W * H), aa((size_t)W * H);
    for (int y = 0; y < H; y++) {
        float v = (float)y / 255.0f;
        for (int x = 0; x < W; x++) {
            float u = (float)x / 255.0f;
            Hx r = artHeight(kind, u, v, seed, nc);
            hh[(size_t)y * W + x] = r.h;
            aa[(size_t)y * W + x] = r.amp;
        }
    }
    // 中心差分(u向wrap=经度无缝, v向clamp) → 梯度/4编码(同perlin法线)
    const float GAIN = 6.0f;
    auto enc = [](float g) {
        return (uint8_t)(clamp01(g * 0.25f + 0.5f) * 255.0f + 0.5f);
    };
    for (int y = 0; y < H; y++) {
        int yu = (y > 0) ? y - 1 : 0;
        int yd = (y < H - 1) ? y + 1 : H - 1;
        for (int x = 0; x < W; x++) {
            float hl = hh[(size_t)y * W + (x + W - 1) % W];
            float hr = hh[(size_t)y * W + (x + 1) % W];
            float hd = hh[(size_t)yu * W + x];
            float hu2 = hh[(size_t)yd * W + x];
            float dhdx = (hr - hl) * 0.5f * GAIN;
            float dhdy = (hu2 - hd) * 0.5f * GAIN;
            uint8_t* p = &tex.data[((size_t)y * W + x) * 4];
            p[0] = (uint8_t)(clamp01(aa[(size_t)y * W + x]) * 255.0f + 0.5f);
            p[1] = enc(dhdx);
            p[2] = enc(dhdy);
            p[3] = 255;
        }
    }
    return tex;
}

}  // namespace ptex
