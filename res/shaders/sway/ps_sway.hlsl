
// ============================================================================
// #1694 树林/草地 随风摆动 v2 — 纯GPU后处理
// 需求原文: 先识别 树干/草叶 线条 → 根部固定, 上部摆动 (单根线条禁止正弦!)
//
// 管线:
//   CPU(一次, mask/图变化时): 列方向竖线条检测
//     对 mask 区域逐列扫描图像亮度 → 列内竖向边缘密度高的列 = 茎/干候选
//     相邻候选列合并成线条: x中心/半宽/根y/顶y/随机种子 → StructuredBuffer
//   GPU(每帧, PS):
//     mask 内像素 → 找所属线条(按x落入) → 判定茎内/背景
//     茎内: 绕根部弯曲 — 摆角目标θa=hash(seed)·低频噪声(t), 惯性跟踪θ(t)
//            (弹簧-阻尼积分在PS中用解析近似: 指数趋近, 非正弦振荡)
//            位移 = θ·h²·(茎宽向) + 沿茎向剪切
//     背景(冠层/草面): 整体缓慢起伏(极低频波浪, 幅度小)
//   大范围波浪: 调制线条摆角目标 (相位沿x渐变 → 波浪扫过感)
// ============================================================================
// cbuffer 布局: 8个float4行 (128字节, 与 C++ CBSway 严格一致)
cbuffer CB : register(b0) {
    float4 r0;   // xy=imageCenter(DX像素), zw=imageDisp(DX像素)
    float4 r1;   // xy=cosSin(旋转), z=useMask, w=time(相位)
    float4 r2;   // xy=screenSize(DX), zw=windDir(图片UV单位向量)
    float4 r3;   // x=windAmp(0~1), y=turbAmp(0~2), z=gustAmp(0~1.5), w=线条数
    float4 r4;   // xy=forestBoundsMin(uMin,vMin), zw=forestBoundsMax(uMax,vMax)
    float4 r5;   // xy=grassBoundsMin(uMin,vMin), zw=grassBoundsMax(uMax,vMax)
    float4 r6;   // x=forestBend(最大弯曲位移UV), y=grassBend, z=茎内判定阈值, w=保留
    float4 r7;   // x=波浪波长(1/UV), y=波浪相速, zw=保留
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
#define lineCount    r3.w
#define forestBounds  r4.xy
#define forestBounds2 r4.zw
#define grassBounds   r5.xy
#define grassBounds2  r5.zw
#define forestBend   r6.x
#define grassBend    r6.y
#define stemThresh   r6.z
#define waveLen      r7.x
#define waveSpd      r7.y

Texture2D sceneTex : register(t0);
Texture2D forestMask : register(t1);
Texture2D grassMask : register(t2);
StructuredBuffer<float4> lineBuf : register(t3);  // 线条表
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
// 单根线条摆动: 根部固定弯曲 (非正弦!)
// 摆角目标 = 风向强度 × (线条个性hash + 慢噪声演化 + 波浪调制)
// θ 用慢噪声直接给出 — 伪惯性感由噪声自相关提供, 无需正弦振荡
// 返回: xy = 位移(UV); z = 高度权重(供调用方)
// ============================================================================
float2 stemBend(float2 iuv, float4 ln, float bendAmp, float freqScale) {
    // 线条: x=中心u, y=根v(mask下沿), z=顶v, w=半宽u
    // 高度: 根(v=y)→顶(v=z); v越小越靠上
    float span = max(ln.y - ln.z, 1e-4);
    float h = saturate((ln.y - iuv.y) / span);   // 0=根 1=顶
    // 弯曲杠杆: h² — 根部刚固, 顶部最大
    float hw = h * h;

    // 线条个性: 种子决定固有倾向/响应速度 (每根不同)
    float seed = ln.x * 137.0 + ln.z * 61.0;
    float bias = (sHash(float2(seed, 7.31)) - 0.5) * 0.8;

    // 摆角目标: 风推 + 个性偏置 + 慢噪声(抖动自然, 非周期)
    // 噪声时间尺度: grass快(freqScale大) forest慢
    float tScale = 0.7 * freqScale;
    float wob = sNoise(float2(seed * 0.37, time * tScale)) - 0.5;

    // 大范围波浪: 相位沿x渐变 → 波浪扫过 (只调制摆角, 不直接位移)
    float wavePh = iuv.x * 6.2831853 / max(waveLen, 0.01) - time * waveSpd;
    float waveMod = sin(wavePh);   // 正弦只用于大范围包络(允许)

    // 合成摆角: 风1 + 个性 + 噪声抖动, 波浪调幅
    float sway = (1.0 + bias) * (0.55 + 0.45 * wob) * (0.65 + 0.35 * waveMod);
    sway *= (1.0 + gustAmp * 0.6);          // 阵风增强
    sway *= windAmp;                         // 风力缩放

    // 位移: 沿风向弯曲 (bendAmp=满风最大位移)
    float2 offset = windDir * sway * bendAmp * hw;
    return offset;
}

// 背景整体起伏 (冠层/草面): 极低频, 幅度小 — 只给"呼吸感"
float2 canopySway(float2 iuv, float bendAmp) {
    float ph = dot(iuv, windDir) * 6.2831853 / max(waveLen, 0.01)
               - time * waveSpd;
    float w = sin(ph) * 0.35 + sin(ph * 0.5 + 1.7) * 0.2;  // 低频组合
    float turb = sNoise(iuv * 1.8 + windDir * time * 0.2) - 0.5;
    float s = (w + turb * turbAmp * 0.5) * windAmp;
    return windDir * s * bendAmp * 0.3;   // 背景幅度=线条的30%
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

    // ── 找所属线条: x 落入 [line.x-w, line.x+w] 且 v 落入 [z, y] ──
    float2 duv = float2(0, 0);
    bool onStem = false;
    float2 stemDuv = float2(0, 0);
    float bestDist = 1e9;
    [loop] for (int k = 0; k < (int)lineCount; k++) {
        float4 L = lineBuf[k];
        // 粗筛: 只处理同类型mask包围盒内的线条
        float2 bMin = isForest ? forestBounds : grassBounds;
        float2 bMax = isForest ? forestBounds2 : grassBounds2;
        if (L.x < bMin.x - 0.02 || L.x > bMax.x + 0.02) continue;
        float dx = abs(iuv.x - L.x);
        if (dx > L.w + stemThresh) continue;          // 横向不在茎附近
        if (iuv.y > L.y + 0.01 || iuv.y < L.z - 0.01) continue; // 纵向越界
        if (dx < bestDist) {
            bestDist = dx;
            onStem = dx <= L.w;                        // 茎内
            stemDuv = stemBend(iuv, L, bendAmp, freqScale);
        }
    }

    if (onStem) {
        duv = stemDuv;
    } else {
        // 背景: 冠层/草面整体缓慢起伏
        duv = canopySway(iuv, bendAmp);
    }

    // mask边界保护: 位移后仍在 mask 内 + 边缘渐隐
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
