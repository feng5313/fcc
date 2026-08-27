
// ============================================================================
// #1697 挂饰 GPU 摆动 — 纯GPU后处理 Pixel Shader (v5.2 弹性介质场)
// 需求 (#8006/#8025/#8038/#8052): 每线框单独mask; 类型自动识别; 摆动=单摆物理;
//   ★线框外像素要被"拉伸/压缩"(弹性介质排挤)而不是刚性搬移!
//
// 类型: Chain 链 / Pendant 坠 / Pendulum 锤 / Tassel 穗 (#8049/#8050 长度定频)
//
// v5.2 关键设计:
//   [场] 位移是位置的光滑函数(C¹): 本体区全额, 外部按椭圆距离 flat-top
//        gaussian 衰减 → 采样密度自动变化 = 前缘压缩/尾缘拉伸, 无断层无重影
//   [归属] 双最近椭圆场平滑混合(owner切换处零跳变), 替换掉 mask 纹理陡边
// ============================================================================
// cbuffer 布局: 8个float4行 (128字节, 与 C++ CBOrn 严格一致)
cbuffer CB : register(b0) {
    float4 r0;   // xy=imageCenter(DX像素), zw=imageDisp(DX像素)
    float4 r1;   // xy=cosSin(旋转), z=useMask, w=time(相位秒)
    float4 r2;   // xy=screenSize(DX), zw=windDir(图片UV单位向量)
    float4 r3;   // x=windAmp(0~1), y=turbAmp, z=gustAmp, w=ornCount
    float4 r4;   // x=chainBend, y=pendantBend, z=pendulumBend, w=tasselBend
    float4 r5;   // x=吊穗备用(#8025), y=kickAmp冲量幅(±), z=kickT0激发时刻, w=保留
    float4 r6;   // 保留
    float4 r7;   // x=波浪波长(1/UV), y=波浪相速, z=impulseX冲量角, w=保留
};
#define imageCenter   r0.xy
#define imageDisp     r0.zw
#define cosSin        r1.xy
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
#define kickAmp       r5.y   // #8061: 松手冲量幅(±1, 单次事件)
#define kickT0        r5.z   // #8061: 冲量激发时刻(s_phase口径)

Texture2D sceneTex : register(t0);
Texture2DArray<float> ornMaskArr : register(t1);   // 保留绑定(归属已解析化)
StructuredBuffer<float4> ornBuf0 : register(t2);   // x=anchorU,y=anchorV,z=lenV,w=typeAndSeed
StructuredBuffer<float4> ornBuf1 : register(t3);   // x=bbMinU,y=bbMinV,z=bbMaxU,w=bbMaxV
SamplerState samp : register(s0);
SamplerState sampMask : register(s1);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

// ── hash / value noise ──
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
// 摆角驱动场: #1697v5.1 单摆物理 —
//   ω=√(g/L) 长度定频(短者快); phaseRad 由调用方累计(含h²柔性滞后)
// ============================================================================
float driveAngle(float seed, float phaseRad, float posU) {
    float bias = (oHash(float2(seed, 7.31)) - 0.5) * 0.7;
    float osc = sin(phaseRad);
    osc += (oNoise(float2(seed * 0.41, phaseRad * 0.11)) - 0.5) * 0.55;
    float wavePh = posU * 6.2831853 / max(waveLen, 0.01) - time * waveSpd;
    float waveMod = 0.72 + 0.28 * sin(wavePh);
    return (bias + osc) * waveMod * (1.0 + gustAmp * 0.8);
}

// ============================================================================
// 该像素所在行的水平位移量(UV) — v5.2: 纯标量场, 二级项全部显式水平
// (#8052: 位移轴=钟摆水平切向 ±x, 风矢量只定镜面; per-image竖直风不再阉割)
// ============================================================================
float ornDispScalarX(float2 iuv, float4 o0) {
    float anchorV = o0.y;
    float lenV = max(o0.z, 1e-4);
    float typeAndSeed = o0.w;
    int type = (int)floor(typeAndSeed / 1024.0);
    float seed = typeAndSeed - type * 1024.0;
    float anchorU = o0.x;

    // 像素到悬挂点的纵向归一距离 (0=悬点, 1=最远端)
    float h = saturate((iuv.y - anchorV) / lenV);

    // ── 单摆物理: ω=√(g/L) f∝1/√L 越短越快 (#8049/#8050 加倍) ──
    const float gRef = 3.2f;
    float typeOmega = (type == 2) ? 0.60f :
                      (type == 3) ? 1.50f :
                      (type == 1) ? 1.18f : 1.0f;
    typeOmega *= 0.85 + oHash(float2(seed * 0.73, 5.19)) * 0.30;
    float omega = sqrt(gRef / max(lenV, 0.006)) * typeOmega;

    // h²相位滞后: 悬点先动末端甩尾 = 柔性鞭摆非纸条
    // #8060 逐类型差异化: 坠=刚体全形同相(lag 0, 整体摆动无局部弯曲!)
    //                     穗=越向下越柔软(lag 加倍3.6rad, 底端拖后~0.57周期)
    float lagK = (type == 1) ? 0.0f : (type == 3) ? 3.6f : 1.885f;
    float phaseRad = time * omega - h * h * lagK + seed * 17.0;

    // ★#8061(二次变更): 冲量=激发【各挂饰自身固有频率】的低阻尼自由振荡 —
    //   静态角偏置只会"单次歪斜"(且固有振项被windAmp包络压制无风不可见);
    //   余弦踢 A0·e^(-Δt/2.2)·cos(Δt·ω): 以本挂饰ω来回摆,
    //   τ2.2s低阻尼 → 3秒时仍余~25%(满幅峰值下≈6px可见)满足"至少3秒",
    //   独立于风力包络; 7秒硬截断省算力.
    float oscVal = driveAngle(seed, phaseRad, anchorU);
    float driveComb = oscVal * windAmp;
    if (kickAmp != 0.0f) {
        float dtk = time - kickT0;
        if (dtk >= 0.0f && dtk < 7.0f)
            driveComb += kickAmp * exp(-dtk / 2.2f) * cos(dtk * omega);
    }

    // 位移轴镜面符号(风来自左则镜像; 强度全由 windAmp 承载)
    float axX = (windDir.x >= 0.0f) ? 1.0f : -1.0f;

    float bendAmp = chainBend;
    if (type == 1) bendAmp = pendantBend;
    else if (type == 2) bendAmp = pendulumBend;
    else if (type == 3) bendAmp = tasselBend;

    float dxs = 0.0;
    if (type == 0) {
        // 链: 悬点摆 + S形二阶弯(水平显式)
        float phLag = h * 2.2;
        float wob2 = oNoise(float2(seed * 0.41 + 13.7,
                                   (time - phLag * 0.35))) - 0.5;
        dxs = axX * driveComb * h * h * bendAmp;
        // S弯属行内主形变 → 不再乘windAmp(防双乘; bendAmp已预乘包络)
        dxs += wob2 * sin(phLag * 1.5 + time * 2.0) * h * h * bendAmp * 0.35;
    } else if (type == 1) {
        // 坠: 整体摆(刚体#8060, lag=0全形同相) + 回弹荡(次级项随包络)
        float lever = lerp(h * h, h, 0.85);
        dxs = axX * driveComb * lever * bendAmp;
        dxs += sin(time * 3.1 + seed) * 0.08 * (1.0 - h * 0.5) * bendAmp * windAmp;
    } else if (type == 3) {
        // 穗: 越向下越柔软 (#8060): 杠杆下移(.55→.30)+末梢颤加权(pow1.7)
        float lever = lerp(h * h, h, 0.30f);
        dxs = axX * driveComb * lever * bendAmp;
        float flut = oNoise(float2(seed * 0.77 + 31.3, time * 5.5));
        flut = (flut - 0.5) * 2.0;
        dxs += (flut * 0.6 + sin(time * 6.0 + seed * 3.0) * 0.4)
               * pow(h, 1.7) * bendAmp * 0.8 * windAmp * (1.0 + gustAmp);
    } else {
        // 锤: 低频大幅 + 过冲
        float lever = h * h * (0.7 + 0.3 * h);
        dxs = axX * driveComb * lever * bendAmp;
        dxs += axX * sin(time * 0.9 + seed * 2.0) * 0.12 * lever * bendAmp * windAmp;
    }
    return dxs;
}

// ============================================================================
// ★#8058 v5.4 果冻模式: 本体横向"拖尾渐弱"(jelly) + 底缘竖直牵拉(dy)
//   病根: 本体刚体整块平移 → 轮廓对面静止背景=必然硬切, 5px外带吸不掉26px
//   阶跃! 果冻化让拖尾侧列位移按横向位置渐弱(轮廓熔延出去),
//   外带只需吸收已减半的落差 → 拉伸侧无切; dy 对角牵拉消除底角切断感.
// ============================================================================
float2 ornDispJelly(float2 iuv, float4 o0, float4 o1) {
    float dxRow = ornDispScalarX(iuv, o0);
    if (abs(dxRow) < 1e-6) return float2(0, 0);
    float bbW = max(o1.z - o1.x, 1e-4);
    // 拖尾侧归一位置: 向右甩→左缘是拖尾(tN≈0), 反之右缘
    float tN = saturate((iuv.x - o1.x) / bbW);
    float trail = (dxRow >= 0.0f) ? tN : (1.0f - tN);
    // 前半段(0~35%)刚体保持, 后段平滑衰减到58% — 形状熔延但主形仍在
    float jelly = 1.0f - 0.42f * pow(saturate((trail - 0.35f) / 0.65f), 1.5f);
    float dx = dxRow * jelly;
    // x/y 同担: 贴底缘±wV 内竖直微牵拉(≤2px级, 对角熔接防角切; #8032 的
    // "禁纵向伸缩"针对摆动主体伸缩, 此处为边界像素混融微量, 幅度差一个量级)
    const float wVe = 5.0f / max(imageDisp.y, 64.0f);
    float tb = 1.0f - saturate(abs(iuv.y - o1.w) / wVe);
    float dy = -tb * abs(dx) * 0.22f;      // 负=向上回收(贴底对角拉)
    return float2(dx, dy);
}

float4 main(PS_IN i) : SV_Target {
    float4 plain = sceneTex.Sample(samp, i.uv);
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) return plain;
    if (windAmp <= 1e-4) return plain;

    // ── #8054 v5.3 紧致影响带 (#8052弹性场收紧版) ──
    //   风主实测 v5.2 全向椭圆高斯扩散过大 → 收敛:
    //   · 本体 = mask 多边形精确判定(恢复纹理用途), 全额摆动
    //   · 外部 = 左右侧带 + 底部带, 各自宽度≤5屏幕像素(#8054上限!)
    //   · 拉伸侧 quintic C² 落差禁切边; 压缩侧半宽同落差(严于"允许切边")
    //   · 底部 quintic 5px 根治 h 饱和竖直延伸; 顶上位移∝h²天然归零免带
    const float wH = 5.0f / max(imageDisp.x, 64.0f);   // 5屏px → 图片UV(横)
    const float wV = 5.0f / max(imageDisp.y, 64.0f);   // 同(纵)
    const int kN = (int)ornCount;

    // Pass A: mask 本体命中(取面积最小者, 重叠取精确)
    int coreK = -1;
    float coreArea = 1e9;
    [loop] for (int k = 0; k < kN; k++) {
        float4 o1 = ornBuf1[k];
        if (iuv.x < o1.x || iuv.x > o1.z || iuv.y < o1.y || iuv.y > o1.w)
            continue;                                    // 包围盒粗筛
        float mk = ornMaskArr.SampleLevel(sampMask, float3(iuv, k), 0).r;
        if (mk < 0.02) continue;                         // 多边形外
        float area = (o1.z - o1.x) * (o1.w - o1.y);
        if (area < coreArea) { coreArea = area; coreK = k; }
    }
    if (coreK >= 0) {
        // 本体: 果冻模式(#8058) — 拖尾侧横向渐弱 + 底缘 y 向微牵拉,
        // 轮廓熔延消除对静止背景的硬切; 外带衔接值连续(quintic≈1起步)
        float4 o1c = ornBuf1[coreK];
        float2 dxy = ornDispJelly(iuv, ornBuf0[coreK], o1c);
        float2 iuv2 = iuv + dxy;
        if (any(iuv2 < 0.0) || any(iuv2 > 1.0)) return plain;
        return sceneTex.Sample(samp, saturate(imageUVToScreenUV(iuv2)));
    }

    // Pass B: 外部紧致带 (≤5px) — 只有当某挂饰的行位移带符号方向确定
    // 左/右哪侧是拉伸侧(∂dxs/∂x<0 侧), 拉伸侧最平滑(C²禁切),
    // 压缩侧半宽收紧(等效更"陡", 即使出轻微切边也已获风主许可).
    float extW = 0.0f;
    int extK = -1;
    [loop] for (int k2 = 0; k2 < kN; k2++) {
        float4 o12 = ornBuf1[k2];
        float4 o02 = ornBuf0[k2];
        // 快速剔除: 水平须在本体±5px 内, 纵向须在 top..bottom+wV 内
        if (iuv.x < o12.x - wH || iuv.x > o12.z + wH) continue;
        if (iuv.y < o12.y || iuv.y > o12.w + wV) continue;
        // 该行符号位移(复用同一公式, 决定拉伸/压缩侧归属)
        float dRow = ornDispScalarX(float2(iuv.x, min(iuv.y, o12.w)), o02);
        bool stretchRight = (dRow >= 0.0f);
        // 水平侧距
        float dR = iuv.x - o12.z;                // >0 在右侧
        float dL = o12.x - iuv.x;                // >0 在左侧
        float fH = 0.0f;
        if (dR > 0.0f) {
            float w = stretchRight ? wH : wH * 0.5f;      // 拉=5px 压=2.5px
            float t = saturate(1.0f - dR / w);
            float q = t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f); // quintic C²
            fH = q;
        } else if (dL > 0.0f) {
            bool stretchLeft = !stretchRight;
            float w = stretchLeft ? wH : wH * 0.5f;
            float t = saturate(1.0f - dL / w);
            float q = t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
            fH = q;
        } else {
            fH = 1.0f;                           // 横向在包络内(bb 间隙)
        }
        // 底部侧距 (纵向 only 向下; 向上位移≈0 免带)
        float dB = iuv.y - o12.w;
        float fV = 1.0f;
        if (dB > 0.0f) {
            float t = saturate(1.0f - dB / wV);
            fV = t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
        }
        float fw = fH * fV;
        if (fw > extW) { extW = fw; extK = k2; }         // 重叠取最强者
    }

    if (extK < 0 || extW < 0.02f) return plain;          // 无人问津
    float dxsE = ornDispScalarX(iuv, ornBuf0[extK]) * extW;
    if (abs(dxsE) < 1e-6f) return plain;
    float2 iuvB = iuv + float2(dxsE, 0.0);
    if (any(iuvB < 0.0) || any(iuvB > 1.0)) return plain;
    return sceneTex.Sample(samp, saturate(imageUVToScreenUV(iuvB)));
}
