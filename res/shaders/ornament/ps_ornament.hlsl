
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
#define impulseX      r7.z   // #8029: 惯性直驱水平位移(UV, 已含衰减平滑)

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
// 摆角驱动场 (所有类型共享): #1697v5 单摆物理 (#8049 摆动僵硬/频率与长度无关修复)
//   单摆固有角频率 ω = √(g/L) → 频率 f = ω/2π ∝ 1/√L:
//     越短的挂饰晃动频率越快 (物理必然, 不再按类型拍脑袋定频!)
//   phaseRad 由 ornDisplace 按 t·ω·2π 累计 — 本函数只做波形合成.
//   本体=有符号振荡(绕悬点来回摆) + 个性偏置 + 波浪包络;
//   风力只缩放摆幅, 声浪阵风加抖颤.
// 返回: 有符号摆角 ~-1.9..1.9
// ============================================================================
float driveAngle(float seed, float phaseRad, float posU) {
    float bias = (oHash(float2(seed, 7.31)) - 0.5) * 0.7;    // 固有平衡点偏移 ±0.35
    // 钟摆主振荡: 相位由长度算出 (越短相位跑得越快)
    float osc = sin(phaseRad);
    // 慢噪声"呼吸": 让摆动非严格正弦的活物感
    osc += (oNoise(float2(seed * 0.41, phaseRad * 0.11)) - 0.5) * 0.55;
    float wavePh = posU * 6.2831853 / max(waveLen, 0.01) - time * waveSpd;
    float waveMod = 0.72 + 0.28 * sin(wavePh);   // 大范围风扫过: 只调幅不改向
    return (bias + osc) * waveMod * (1.0 + gustAmp * 0.8);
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

    // ── #1697v5.1 单摆物理: ω=√(g/L), f∝1/√L — 越短晃动越快 (#8049/#8050) ──
    // lenV 为图片UV单位; gRef=3.2 → L=0.05 时 ω=8.0rad/s(f≈1.27Hz,T≈0.79s)
    //   (#8050 要求在v5基础上频率加倍: gRef 0.80→3.2, ω²关系 ×4=频率×2)
    //   校准锚(T): 链L.075≈0.95s / 坠L.047≈0.66s / 锤L.16×0.6≈2.4s / 穗L.03×1.5≈0.47s
    const float gRef = 3.2f;
    float typeOmega = (type == 2) ? 0.60f :      // 摆锤: 重, 慢
                      (type == 3) ? 1.50f :      // 吊穗: 轻, 快
                      (type == 1) ? 1.18f : 1.0f;// 坠/链
    typeOmega *= 0.85 + oHash(float2(seed * 0.73, 5.19)) * 0.30;  // 个性±15%
    float omega = sqrt(gRef / max(lenV, 0.006)) * typeOmega;

    // 主驱动相位 + #1697v5 全类型柔性: 相位沿 h²·0.30 个周期滞后
    // (悬点先动 → 末端甩尾拖后) — 链/坠/锤/穗全部有鞭摆柔感, 根除纸条!
    float phaseRad = time * omega - h * h * 1.885   // 0.30周期≈1.885rad
                     + seed * 17.0;                  // 挂饰个性初相

    // ★#8051 根治: 摆角 = 固有振荡 + 冲量角(拖拽惯性, CPU端已平滑;
    //    单位=归一摆角而非UV偏置 → 与风摆共用 lever/bend 成形,
    //    表现=瞬间甩出大角度后随振荡回弹, 永远不会"歪在一边不动")
    float driveRaw = driveAngle(seed, phaseRad, anchorU);
    driveRaw += impulseX * 1.1;

    float drive = driveRaw * windAmp;

    // ★#8051 位移轴=纯水平切向 ±(1,0)! 钟摆绕悬点的弧线本来就是水平的,
    // 旧式 windDir*drive 在竖直风(per-image windDirection=0, dirX≈0.05)
    // 下把横向位移阉割剩~5% → 大部分挂饰看似冻结("只有一个在晃"的元凶)!
    // 风向的存在感已完全由 windAmp(风力包络)承载.
    float axX = (windDir.x >= 0.0f) ? 1.0f : -1.0f;

    float bendAmp = chainBend;
    if (type == 1) bendAmp = pendantBend;
    else if (type == 2) bendAmp = pendulumBend;
    else if (type == 3) bendAmp = tasselBend;

    float2 disp = float2(0, 0);
    if (type == 0) {
        // ── 链条: 悬点摆 + 沿链身弯曲波传播 (甩尾) ──
        float phLag = h * 2.2;                       // 额外弯曲波相位滞后(弧度)
        float wob2 = oNoise(float2(seed * 0.41 + 13.7,
                                   (time - phLag * 0.35))) - 0.5;
        float lever = h * h;                         // 悬点刚固端部最大
        disp.x = axX * drive * lever * bendAmp;
        // 链身 S 形弯曲扭动 (水平向二阶弯曲, 强制水平不再是会消失的perp!)
        float sBend = wob2 * sin(phLag * 1.5 + time * 2.0);
        disp.x += sBend * h * h * bendAmp * 0.35 * windAmp;
    } else if (type == 1) {
        // ── 吊坠: 整体摆动+轻回弹 (钟摆) ──
        float lever = lerp(h * h, h, 0.85);
        disp.x = axX * drive * lever * bendAmp;
        // 回弹: 水平二阶阻尼荡(原perp在竖直风下本就水平—统一为显式水平)
        float bounce = sin(time * 3.1 + seed) * 0.08 * (1.0 - h * 0.5);
        disp.x += bounce * bendAmp * windAmp;
    } else if (type == 3) {
        // ── 吊穗: 上重下轻 (倒三角) ──
        float lever = lerp(h * h, h, 0.55);
        disp.x = axX * drive * lever * bendAmp;
        // 末端高频微颤: 水平抖动(长度定频已由ω承担; 微颤为表面纹理颤动)
        float flut = oNoise(float2(seed * 0.77 + 31.3, time * 5.5));
        flut = (flut - 0.5) * 2.0;
        float flutter = (flut * 0.6 + sin(time * 6.0 + seed * 3.0) * 0.4);
        disp.x += flutter * h * h * bendAmp * 0.8 * windAmp * (1.0 + gustAmp);
    } else {
        // ── 摆锤: 重, 低频大幅慢摆 ──
        float lever = h * h * (0.7 + 0.3 * h);
        disp.x = axX * drive * lever * bendAmp;
        float overshoot = sin(time * 0.9 + seed * 2.0) * 0.12;
        disp.x += axX * overshoot * lever * bendAmp * windAmp;
    }
    return disp;
}

float4 main(PS_IN i) : SV_Target {
    float4 plain = sceneTex.Sample(samp, i.uv);
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) return plain;
    if (windAmp <= 1e-4) return plain;

    // ── 找所属挂饰: 包围盒粗筛 → 层 mask 场权重; 重叠取面积小者 ──
    // #8038 平滑拉伸: 不做二值归属截断 — mask 柔边灰度作连续跟随权重,
    // 线框边缘外的过渡环带像素以衰减后的位移一起动 → 拉伸感而非整体平移+边界撕裂
    int owner = -1;
    float ownM = 0.0;
    float ownArea = 1e9;
    [loop] for (int k = 0; k < (int)ornCount; k++) {
        float4 o1 = ornBuf1[k];
        if (iuv.x < o1.x || iuv.x > o1.z || iuv.y < o1.y || iuv.y > o1.w)
            continue;                                // 包围盒外
        float mk = ornMaskArr.SampleLevel(sampMask, float3(iuv, k), 0).r;
        if (mk < 0.02) continue;                     // 场外
        float area = (o1.z - o1.x) * (o1.w - o1.y);
        if (area < ownArea) {                        // 更小者更精确
            ownArea = area;
            owner = k;
            ownM = mk;
        }
    }
    if (owner < 0) return plain;                     // 无归属

    // ── #8038 平滑拉伸场(#1697v5重做): 核心mask保持锐利 + 向悬点回抽采样的
    //    halo 环带连续权重 — 线框外部像素按距离衰减地跟随摆动(拉伸),
    //    而非核心刚性平移 + 一圈无用的1纹素AA边!
    // 回抽比例相对 lenV 自适应: 挂饰越大 halo 越宽;
    // 权重上限 0.55/0.28 保证核心永远主导(细链幅度不被稀释)
    {
        float4 oSel = ornBuf0[owner];
        float2 aUv = float2(oSel.x, oSel.y);
        float mNear = ornMaskArr.SampleLevel(
            sampMask, float3(lerp(iuv, aUv, 0.30), owner), 0).r;
        float mFar = ornMaskArr.SampleLevel(
            sampMask, float3(lerp(iuv, aUv, 0.55), owner), 0).r;
        ownM = max(ownM, max(0.55 * mNear, 0.28 * mFar));
    }

    float2 duv = ornDisplace(iuv, ornBuf0[owner]);
    duv.y = 0.0;   // #8032 挂饰刚性: 禁纵向位移(悬点固定, 只横向摆, 非弹簧伸缩!)
                   // (#8051: 冲量已并入摆角drive, 不再独立加duv偏置)

    duv *= ownM;   // #8038 柔边灰度→位移随层场连续衰减: 线框中心满幅, 边缘外环带渐弱=平滑拉伸

    // 采样位置保护
    float2 iuv2 = iuv + duv;
    float edgeFade = smoothstep(0.05, 0.5, ownM);

    bool sampleOk = all(iuv2 >= 0.0) && all(iuv2 <= 1.0) && edgeFade > 0.01;
    float4 bg = plain;
    if (sampleOk)
        bg = sceneTex.Sample(samp, saturate(imageUVToScreenUV(iuv2)));

    return lerp(plain, bg, edgeFade);
}
