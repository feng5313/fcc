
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
    float4 r5;   // x=吊穗备用(#8025), yzw=保留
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
#define impulseX      r7.z   // #8029: 冲量角(归一摆角, CPU端快攻慢衰平滑)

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

    // h²相位滞后(0.30周期): 悬点先动末端甩尾 = 柔性鞭摆非纸条
    float phaseRad = time * omega - h * h * 1.885 + seed * 17.0;

    // 冲量角并入驱动(#8051): 拖拽瞬间大角度甩出后随固有振荡回弹
    float driveRaw = driveAngle(seed, phaseRad, anchorU);
    driveRaw += impulseX * 1.1;
    float drive = driveRaw * windAmp;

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
        dxs = axX * drive * h * h * bendAmp;
        dxs += wob2 * sin(phLag * 1.5 + time * 2.0) * h * h * bendAmp * 0.35 * windAmp;
    } else if (type == 1) {
        // 坠: 整体摆 + 回弹荡
        float lever = lerp(h * h, h, 0.85);
        dxs = axX * drive * lever * bendAmp;
        dxs += sin(time * 3.1 + seed) * 0.08 * (1.0 - h * 0.5) * bendAmp * windAmp;
    } else if (type == 3) {
        // 穗: 上重下轻 + 末端高频颤
        float lever = lerp(h * h, h, 0.55);
        dxs = axX * drive * lever * bendAmp;
        float flut = oNoise(float2(seed * 0.77 + 31.3, time * 5.5));
        flut = (flut - 0.5) * 2.0;
        dxs += (flut * 0.6 + sin(time * 6.0 + seed * 3.0) * 0.4)
               * h * h * bendAmp * 0.8 * windAmp * (1.0 + gustAmp);
    } else {
        // 锤: 低频大幅 + 过冲
        float lever = h * h * (0.7 + 0.3 * h);
        dxs = axX * drive * lever * bendAmp;
        dxs += axX * sin(time * 0.9 + seed * 2.0) * 0.12 * lever * bendAmp * windAmp;
    }
    return dxs;
}

float4 main(PS_IN i) : SV_Target {
    float4 plain = sceneTex.Sample(samp, i.uv);
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) return plain;
    if (windAmp <= 1e-4) return plain;

    // ── #8052 弹性介质场: 找最近的两个挂饰椭圆场做平滑叠加 ──
    //   dn = |((uv-center)/halfSize)| 椭圆归一距离; 本体 dn≤1, halo>1 衰减
    //   位移场 C¹连续(flat-top gaussian, 斜率0起) → 采样密度渐变 =
    //   挂饰前缘像素压缩/尾部拉伸 — 数学家面上不可能出现整块搬移断层!
    int sel0 = -1, sel1 = -1;
    float dn0 = 1e9, dn1 = 1e9;
    [loop] for (int k = 0; k < (int)ornCount; k++) {
        float4 o1 = ornBuf1[k];
        float4 o0 = ornBuf0[k];
        float halfW = max((o1.z - o1.x) * 0.5f, 0.006);
        float halfH = max((o1.w - o1.y) * 0.5f, 0.006);
        // 悬挂锚定为椭圆顶心: 本体高位静止末端甩 — 用bb中心即可(场只管对称衰减)
        float2 ctr = float2((o1.x + o1.z) * 0.5f, (o1.y + o1.w) * 0.5f);
        float2 q = (iuv - ctr) / float2(halfW, halfH);
        float dn = length(q);
        if (dn >= dn0 && dn >= dn1) continue;
        if (dn < dn0) { dn1 = dn0; sel1 = sel0; dn0 = dn; sel0 = k; }
        else if (dn < dn1) { dn1 = dn; sel1 = k; }
    }
    if (sel0 < 0) return plain;

    // flat-top gaussian 形状函数: 本体1.0, halo从1起以零斜率平滑跌落
    #define ORN_FFIELD(dn) ((dn) <= 1.0f ? 1.0f \
        : exp(-(dn - 1.0f) * (dn - 1.0f) * 3.0f))
    float f0 = ORN_FFIELD(dn0);
    float shiftX = f0 * ornDispScalarX(iuv, ornBuf0[sel0]);
    if (sel1 >= 0 && dn1 <= 2.3f) {
        float f1 = ORN_FFIELD(dn1);
        shiftX += f1 * ornDispScalarX(iuv, ornBuf0[sel1]);
    }
    #undef ORN_FFIELD

    // 远端快速早退(场值<千分之一 → 逐像素原样)
    if (abs(shiftX) < 1e-5) return plain;

    float2 duv = float2(shiftX, 0.0);   // #8032/#8038: 纯横摆, 纵向禁伸缩
    float2 iuv2 = iuv + duv;

    bool ok = all(iuv2 >= 0.0) && all(iuv2 <= 1.0);
    if (!ok) return plain;
    return sceneTex.Sample(samp, saturate(imageUVToScreenUV(iuv2)));
}
