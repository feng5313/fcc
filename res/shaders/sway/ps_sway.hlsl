
// ============================================================================
// #1694 树林/草地 随风摆动 v4 — 纯GPU后处理 (植株单元化)
//
// #8027 反馈修正:
//   v3 整体像素位移错误 — 大范围波浪必须通过【不同区域 树/草摆动幅度差异】
//   实现, 不是整体位移; 必须看到单棵树/丛草的独立摆动.
//
// v4 结构:
//   CPU(一次, mask/图变化时):
//     1) 植株单元表 unitBuf(512): mask 按列带划分, 每单元一列植株
//        (x中心 / yRoot / yTop / halfW) — 覆盖全部 mask
//     2) 树干线条表 lineBuf: 竖条纹识别(水平梯度+z-score), 茎个性弯曲用
//     3) 高度场 heightTex(RG8): 每列 根0→顶1, h² 杠杆=根部固定
//   GPU(每帧, PS):
//     像素 → 归属植株单元 → 单元级摆角:
//       swayU = 波浪包络(沿风向行进, 相位加单元hash扰动)
//               × 个体慢noise演化(每株不同, 非正弦)
//               × (1 + gust)
//     位移 = windDir · swayU · bend · h²   ← 单元内根固定顶摆
//     波浪相位相邻单元渐变 → 扫过时不同区域先后/大小摆 = 大范围起伏
//     茎(树干线条)内: 额外慢弯曲个性叠加
// ============================================================================
// cbuffer 布局: 8个float4行 (128字节, 与 C++ CBSway 严格一致)
cbuffer CB : register(b0) {
    float4 r0;   // xy=imageCenter(DX像素), zw=imageDisp(DX像素)
    float4 r1;   // xy=cosSin(旋转), z=useMask, w=time(相位秒)
    float4 r2;   // xy=screenSize(DX), zw=windDir(图片UV单位向量)
    float4 r3;   // x=windAmp(0~1), y=turbAmp(0~2), z=gustAmp(0~1.5), w=植株单元数
    float4 r4;   // xy=forestBoundsMin(uMin,vMin), zw=forestBoundsMax(uMax,vMax)
    float4 r5;   // xy=grassBoundsMin(uMin,vMin), zw=grassBoundsMax(uMax,vMax)
    float4 r6;   // x=forestBend(最大弯曲位移UV), y=grassBend, z=茎判定余量, w=线条数
    float4 r7;   // x=波浪波长(UV), y=波浪频率(Hz), zw=保留
};
#define imageCenter  r0.xy
#define imageDisp    r0.zw
#define cosSin       r1.xy
#define useMask      r1.z
#define time         r1.w
#define screenSize   r2.xy
#define windDir      r2.zw
#define windAmp      r3.x
#define turbAmp      r3.y
#define gustAmp      r3.z
#define unitCount    r3.w
#define forestBounds  r4.xy
#define forestBounds2 r4.zw
#define grassBounds   r5.xy
#define grassBounds2  r5.zw
#define forestBend   r6.x
#define grassBend    r6.y
#define stemThresh   r6.z
#define lineCount    r6.w
#define waveLen      r7.x
#define waveSpd      r7.y

Texture2D sceneTex : register(t0);
Texture2D forestMask : register(t1);
Texture2D grassMask : register(t2);
StructuredBuffer<float4> unitBuf : register(t3);  // 植株单元表
StructuredBuffer<float4> lineBuf : register(t4);  // 树干/草叶线条表
Texture2D heightTex : register(t5);               // R=forest高度 G=grass高度(根0→顶1)
SamplerState samp : register(s0);
SamplerState sampMask : register(s1);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

// ── hash / value noise ──
float sHash(float2 p) {
    return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453123);
}
float sNoise(float2 p) {
    float2 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = sHash(i);
    float b = sHash(i + float2(1, 0));
    float c = sHash(i + float2(0, 1));
    float d = sHash(i + float2(1, 1));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float2 pixelToImageUV(float2 px) {
    float2 d = px - imageCenter;
    float lx = cosSin.x * d.x + cosSin.y * d.y;
    float ly = -cosSin.y * d.x + cosSin.x * d.y;
    return float2(lx / max(imageDisp.x, 1e-3) + 0.5,
                  ly / max(imageDisp.y, 1e-3) + 0.5);
}
float2 imageUVToScreenUV(float2 iuv) {
    float2 local = (iuv - 0.5) * imageDisp;
    float2 sp = imageCenter + float2(
        cosSin.x * local.x - cosSin.y * local.y,
        cosSin.y * local.x + cosSin.x * local.y);
    return sp / max(screenSize, float2(1, 1));
}

// ============================================================================
// 植株单元摆动 (v4 核心 — 单棵树/丛草独立摆)
//   返回摆角系数(约 -1.6 ~ +1.6), 乘 bend·h² 得位移
//   波浪: 相位 = 沿风向投影/waveLen + 单元hash相位扰动 → 不同区域先后摆
//   个体: 慢noise演化(hash种子, 响应速率不同) — 非正弦
// ============================================================================
float unitSway(float4 U, float uPix, float freqScale) {
    float seed = U.x * 137.0 + U.z * 61.0;

    // 大范围波浪包络: 沿风向行进的调幅场(0.15~1.0)
    float proj = dot(float2(U.x, (U.y + U.z) * 0.5), windDir);
    float ph = proj * 6.2831853 / max(waveLen, 0.02);
    float phJit = (sHash(float2(seed, 5.9)) - 0.5) * 1.2;   // 单元相位扰动
    float ts = time * waveSpd * 6.2831853;
    float wave = 0.575 + 0.425 * sin(ph - ts + phJit);       // 0.15~1.0

    // 个体慢演化: 每株固有相位+响应速率, noise非周期
    float rate = (0.35 + 0.55 * sHash(float2(seed, 9.1))) * freqScale;
    float wob = sNoise(float2(seed * 0.37, time * rate + phJit)) - 0.5;

    // 湍流小尺度加扰
    float trb = (sNoise(float2(seed * 1.7, time * rate * 1.9)) - 0.5)
                * min(turbAmp, 2.0) * 0.35;

    return (wave * (0.65 + 0.7 * wob) + trb) * (1.0 + gustAmp * 0.5);
}

// 树干线条慢弯曲个性 (茎内叠加, 更慢更柔)
float stemFlex(float4 L, float freqScale) {
    float seed = L.x * 137.0 + L.z * 61.0;
    float rate = 0.3 * freqScale;
    return sNoise(float2(seed * 0.29, time * rate)) - 0.5;
}

float4 main(PS_IN i) : SV_Target {
    float4 plain = sceneTex.Sample(samp, i.uv);
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) return plain;

    float mf = forestMask.Sample(sampMask, iuv).r;
    float mg = grassMask.Sample(sampMask, iuv).r;
    float m = max(mf, mg);
    if (m < 0.25 || windAmp <= 1e-4) return plain;

    bool isForest = mf >= mg;
    float bendAmp = isForest ? forestBend : grassBend;
    float freqScale = isForest ? 0.55 : 1.3;   // 树慢草快

    // 高度场: 根0 → 顶1; h²杠杆 = 根部固定
    float2 ht = heightTex.Sample(sampMask, iuv).rg;
    float h = isForest ? ht.r : ht.g;
    float hh = h * h;
    if (hh < 1e-4) return plain;               // 根部/无高度: 不动

    // ── 归属植株单元: dx < halfW 且 y ∈ [yTop, yRoot] ──
    float2 duv = float2(0, 0);
    bool hit = false;
    float bestDist = 1e9;
    float bestSway = 0.0;
    float2 bMin = isForest ? forestBounds : grassBounds;
    float2 bMax = isForest ? forestBounds2 : grassBounds2;
    [loop] for (int k = 0; k < (int)unitCount; k++) {
        float4 U = unitBuf[k];
        if (U.x < bMin.x - 0.02 || U.x > bMax.x + 0.02) continue;
        float dx = abs(iuv.x - U.x);
        if (dx > U.w) continue;
        if (iuv.y > U.y + 0.01 || iuv.y < U.z - 0.01) continue;
        if (dx < bestDist) {
            bestDist = dx;
            bestSway = unitSway(U, iuv.x, freqScale);
            hit = true;
        }
    }
    if (!hit) return plain;                    // mask外/单元外: 零位移(无整体位移!)

    // 单元摆动位移 (windDir 方向, h² 杠杆)
    duv = windDir * (bestSway * bendAmp * hh);

    // ── 树干/草叶线条: 茎内慢弯曲叠加 (细于单元, 个性更强) ──
    [loop] for (int k2 = 0; k2 < (int)lineCount; k2++) {
        float4 L = lineBuf[k2];
        if (L.x < bMin.x - 0.02 || L.x > bMax.x + 0.02) continue;
        float dx = abs(iuv.x - L.x);
        if (dx > L.w + stemThresh) continue;
        if (iuv.y > L.y + 0.01 || iuv.y < L.z - 0.01) continue;
        float span = max(L.y - L.z, 1e-4);
        float stemH = saturate((L.y - iuv.y) / span);
        float sw = saturate(1.0 - dx / (L.w + stemThresh));
        duv += windDir * (stemFlex(L, freqScale) * bendAmp * 0.7 *
                          stemH * stemH * sw);
        break;
    }

    // mask边界保护: 位移后仍在 mask 内 + 边缘渐隐 (防拉丝)
    float2 iuv2 = iuv + duv;
    float m2 = isForest
        ? forestMask.Sample(sampMask, saturate(iuv2)).r
        : grassMask.Sample(sampMask, saturate(iuv2)).r;
    float edgeFade = smoothstep(0.25, 0.75, m2);

    bool sampleOk = all(iuv2 >= 0.0) && all(iuv2 <= 1.0) && edgeFade > 0.01;
    float4 bg = plain;
    if (sampleOk)
        bg = sceneTex.Sample(samp, saturate(imageUVToScreenUV(lerp(iuv, iuv2, edgeFade))));

    return lerp(plain, bg, m);
}
