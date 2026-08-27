
// ============================================================================
// #1697 挂饰 GPU 摆动 — 纯GPU后处理 Pixel Shader
// 需求 (#8006/#8025): 挂饰不再作特殊布料; 每线框单独mask到GPU(Texture2DArray
//   每层=一个挂饰线框); PS 实现摆动, 受微风/声浪; 类型按形状自动识别:
//   Chain 链条   — 细长: 悬点摆动 + 链身弯曲波传播(滞后相位, 甩尾)
//   Pendant 吊坠 — 水滴: 绕悬点整体刚性摆动 + 轻微回弹
//   Pendulum 摆锤 — 大型: 惯量大, 低频大幅慢摆, 强衰减
//   Tassel 吊穗  — 倒三角(上重下轻): 顶部惯性主导, 下端高频微颤
//
// 管线: CPU 每挂饰线框栅格化 R8 mask → Texture2DArray 一层 (独立精确);
//   StructuredBuffer<orn0/orn1> 每线框参数(悬点/挂长/类型/种子/包围盒)。
// GPU: 像素遍历挂饰(包围盒粗筛→层mask确认) → 按类型摆动位移 → 位移采样写回。
// ============================================================================
// cbuffer 布局: 8个float4行 (128字节, 与 C++ CBOrn 严格一致)
cbuffer CB : register(b0) {
    float4 r0;   // xy=imageCenter(DX像素), zw=imageDisp(DX像素)
    float4 r1;   // xy=cosSin(旋转), z=useMask, w=time(相位)
    float4 r2;   // xy=screenSize(DX), zw=windDir(图片UV单位向量)
    float4 r3;   // x=windAmp(0~1), y=turbAmp(0~2), z=gustAmp(0~1.5), w=挂饰数
    float4 r4;   // x=chainBend, y=pendantBend, z=pendulumBend, w=tasselBend
    float4 r5;   // xy=保留, zw=保留
    float4 r6;   // xy=保留, zw=保留
    float4 r7;   // x=波浪波长(1/UV), y=波浪相速, zw=保留
};
#define imageCenter   r0.xy
#define imageDisp     r0.zw
#define cosSin        r1.xy
#define useMask       r1.z
#define time          r1.w
#define screenSize    r2.xy
#define windDir       r2.zw
#define windAmp       r3.x
#define turbAmp       r3.y
#define gustAmp       r3.z
#define ornCount      r3.w
#define chainBend     r4.x
#define pendantBend   r4.y
#define pendulumBend  r4.z
#define tasselBend    r4.w
#define waveLen       r7.x
#define waveSpd       r7.y

Texture2D sceneTex : register(t0);
Texture2DArray<float> ornMaskArr : register(t1);   // #1697: 每挂饰一层独立mask
StructuredBuffer<float4> ornBuf0 : register(t2);   // x=anchorU, y=anchorV, z=lenV, w=typeAndSeed
StructuredBuffer<float4> ornBuf1 : register(t3);   // x=bbMinU, y=bbMinV, z=bbMaxU, w=bbMaxV
SamplerState samp : register(s0);
SamplerState sampMask : register(s1);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

// ── hash / value noise (与 ps_sway 同源风格) ──
float oHash(float2 p) {
    return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453123);
}
float oNoise(float2 p) {
    float2 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = oHash(i);
    float b = oHash(i + float2(1, 0));
    float c = oHash(i + float2(0, 1));
    float d = oHash(i + float2(1, 1));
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
// 摆角驱动场 (所有类型共享): 风推 + 个性偏置 + 慢噪声抖动 + 大范围波浪包络
// seed: 挂饰个性种子; freqScale: 时间尺度(摆锤慢/吊坠快);
// posU: 挂饰悬点u (波浪相位参考, 同一挂饰整体同步)
// 返回: 目标摆角 -0.2~2.2 (乘 bendAmp*windAmp 后为位移)
// ============================================================================
float driveAngle(float seed, float t, float freqScale, float posU) {
    float bias = (oHash(float2(seed, 7.31)) - 0.5) * 0.7;   // 固有倾向
    float wob = oNoise(float2(seed * 0.41, t * freqScale)) - 0.5; // 慢噪声(非正弦)
    float wavePh = posU * 6.2831853 / max(waveLen, 0.01) - time * waveSpd;
    float waveMod = sin(wavePh);   // 大范围波浪包络(允许正弦)
    float a = (1.0 + bias) * (0.55 + 0.45 * wob) * (0.65 + 0.35 * waveMod);
    a *= (1.0 + gustAmp * 0.8);
    return a;
}

// ============================================================================
// 四类挂饰位移 (图片UV空间), type: 0=Chain 1=Pendant 2=Pendulum 3=Tassel
// iuv: 当前像素UV; o0: 悬点/挂长/类型种子; 返回位移向量
// ============================================================================
float2 ornDisplace(float2 iuv, float4 o0) {
    float anchorU = o0.x, anchorV = o0.y;
    float lenV = max(o0.z, 1e-4);               // 悬点到线框底部挂长(v跨度)
    float typeAndSeed = o0.w;
    int type = (int)floor(typeAndSeed / 1024.0);   // 高位=类型
    float seed = typeAndSeed - type * 1024.0;      // 低位=种子

    // 像素到悬挂点的纵向归一距离 (0=悬点, 1=最远端)
    float h = saturate((iuv.y - anchorV) / lenV);

    float bendAmp = chainBend;
    float freqScale = 1.0;
    if (type == 1) { bendAmp = pendantBend; freqScale = 1.4; }
    else if (type == 2) { bendAmp = pendulumBend; freqScale = 0.35; }
    else if (type == 3) { bendAmp = tasselBend; freqScale = 2.2; }

    // #1699: 频率按挂饰长度自动计算 (单摆 ω=√(g/L)): 长挂饰慢摆, 短挂饰快摆
    // lenF = √(L0/L), L0=0.15(UV)为归一参考挂长 (lenV=0.15时因子=1)
    float lenF = sqrt(0.15 / max(lenV, 0.02));
    freqScale = clamp(freqScale * lenF, 0.2, 3.0);

    float drive = driveAngle(seed, time, freqScale, anchorU) * windAmp;

    float2 perp = float2(-windDir.y, windDir.x);
    float2 disp = float2(0, 0);
    if (type == 0) {
        // ── 链条: 悬点摆 + 沿链身弯曲波传播 (甩尾) ──
        // 摆动相位沿 h 滞后: 越靠下越晚响应 → 弯曲波向下传播
        float phLag = h * 2.2;                       // 相位滞后量(弧度)
        float wob2 = oNoise(float2(seed * 0.41 + 13.7,
                                   (time - phLag * 0.35))) - 0.5;
        float lever = h * h;                         // 悬点刚固端部最大
        disp = windDir * drive * lever * bendAmp;
        // 链身 S 形弯曲扭动 (垂直风向, 二次噪声+滞后正弦)
        float sBend = wob2 * sin(phLag * 1.5 + time * 2.0 * lenF);
        disp += perp * sBend * h * h * bendAmp * 0.35 * windAmp;
    } else if (type == 1) {
        // ── 吊坠: 整体刚性小幅摆动 + 轻微回弹 (钟摆) ──
        // 刚体绕悬点旋转线性近似: 位移 ∝ h; 少量 h² 给弧线感
        float lever = lerp(h * h, h, 0.85);
        disp = windDir * drive * lever * bendAmp;
        // 回弹: 小幅垂直阻尼振荡 (幅度随接近悬点衰减; 频率随挂长 #1699)
        float bounce = sin(time * 3.1 * lenF + seed) * 0.08 * (1.0 - h * 0.5);
        disp += perp * bounce * bendAmp * windAmp;
    } else if (type == 3) {
        // ── 吊穗: 上重下轻 (倒三角) ──
        // 顶部质量大惯性主导: 主体慢摆 (h 一次杠杆, 惯性感);
        // 下端轻飘: 快速小幅微颤叠加 (高频噪声+短正弦, 只在 h 大处)
        float lever = lerp(h * h, h, 0.55);
        disp = windDir * drive * lever * bendAmp;
        // 末端高频微颤: 高频噪声项 (h² 末端权重) + 阵风增强颤动
        float flut = oNoise(float2(seed * 0.77 + 31.3, time * 3.5 * freqScale));
        flut = (flut - 0.5) * 2.0;
        float flutter = (flut * 0.6 + sin(time * 6.0 * lenF + seed * 3.0) * 0.4);
        disp += perp * flutter * h * h * bendAmp * 0.5 * windAmp * (1.0 + gustAmp);
    } else {
        // ── 摆锤: 惯量大, 低频大幅慢摆 (freqScale 已放慢) ──
        // h²(0.7+0.3h): 悬点固定, 末端更大且滞后(h³ 模拟大质量末端惯性)
        float lever = h * h * (0.7 + 0.3 * h);
        disp = windDir * drive * lever * bendAmp;
        // 惯性过冲: 与慢驱动不同相的少量回摆 (频率随挂长 #1699)
        float overshoot = sin(time * 0.9 * lenF + seed * 2.0) * 0.12;
        disp += windDir * overshoot * lever * bendAmp * windAmp;
    }
    // #1699: 摆幅上限 (受最大幅度限制): 位移不超过挂长0.9倍, 防脱离悬点观感
    float dMax = 0.9 * lenV;
    float dm = length(disp);
    if (dm > dMax) disp *= dMax / dm;
    return disp;
}

float4 main(PS_IN i) : SV_Target {
    float4 plain = sceneTex.Sample(samp, i.uv);
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) return plain;
    if (windAmp <= 1e-4) return plain;

    // ── 找所属挂饰: 包围盒粗筛 → 层 mask 确认; 重叠取面积小者 ──
    int owner = -1;
    float ownM = 0.0;
    float ownArea = 1e9;
    [loop] for (int k = 0; k < (int)ornCount; k++) {
        float4 o1 = ornBuf1[k];
        if (iuv.x < o1.x || iuv.x > o1.z || iuv.y < o1.y || iuv.y > o1.w)
            continue;                                // 包围盒外
        float mk = ornMaskArr.SampleLevel(sampMask, float3(iuv, k), 0).r;
        if (mk < 0.25) continue;                     // 层mask外
        float area = (o1.z - o1.x) * (o1.w - o1.y);
        if (area < ownArea) {                        // 更小者更精确
            ownArea = area;
            owner = k;
            ownM = mk;
        }
    }
    if (owner < 0 || ownM < 0.25) return plain;      // 不属于任何挂饰

    float2 duv = ornDisplace(iuv, ornBuf0[owner]);

    // mask边界保护: 位移后仍在 所属层 mask 内 + 边缘渐隐 (层内精确)
    float2 iuv2 = iuv + duv;
    float m2 = ornMaskArr.SampleLevel(sampMask, float3(saturate(iuv2), owner), 0).r;
    float edgeFade = smoothstep(0.25, 0.75, m2);

    bool sampleOk = all(iuv2 >= 0.0) && all(iuv2 <= 1.0) && edgeFade > 0.01;
    float4 bg = plain;
    if (sampleOk)
        bg = sceneTex.Sample(samp, saturate(imageUVToScreenUV(lerp(iuv, iuv2, edgeFade))));

    return lerp(plain, bg, ownM);
}
