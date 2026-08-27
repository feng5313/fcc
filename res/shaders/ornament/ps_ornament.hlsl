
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
    float4 r6;   // x=dbgView, y=ornLayerIdx, z=ornAmax挖孔边界幅(UV), w=保留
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
#define dbgView       r6.x   // #8067 TEMP诊断开关(FCC_ORN_DEBUG=1)
#define ornLayerIdx   r6.y   // ★#8069 本draw挂饰层号(每线框独立draw)
#define ornAmax       r6.z   // ★#8090 挖孔边界幅(UV): 位移软限幅渐近值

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

    float oscVal = driveAngle(seed, phaseRad, anchorU);
    // ★v9.5: bendAmp(cb.r4)在CPU端已预乘 ampSafe(=windAmp), 此处不再乘 —
    //   v9.4及之前 osc·windAmp·(bend·windAmp) = windAmp² 双乘, 实际幅度
    //   ∝风幅平方, 弱风(0.3)时只剩9%设计值; 现恢复线性风响应(探针同口径)
    float driveComb = oscVal;
    // ★#8061(四次变更量化): kick 受迫摆 — 频率×2(ω'=2ω次数翻倍)·
    //   幅度×1.2 · τ=3.2s低阻尼(3秒时余39%满幅≥3秒可见) · 10s硬截断;
    //   独立于风力包络(#8059 无风归静不受影响)
    if (kickAmp != 0.0f) {
        float dtk = time - kickT0;
        if (dtk >= 0.0f && dtk < 10.0f)
            // ★#8079 x3后又#8082减半: 1.2→3.6→1.8 (探针公式CPU端同步)
            // ★#8092 频率减半: ×2→×1 (#8074-3 "拖动惯性摆动频率太快要减半";
            //   松手受迫摆以挂饰固有ω回荡, ×2过密促)
            // ★#8095 幅度加倍 1.8→3.6; #8096 再x3 3.6→10.8 (风主连续
            //   两轮反馈仍太小; 超限由 ornAmax 软限幅渐近兜底不再挖孔)
            driveComb += kickAmp * 10.8f * exp(-dtk / 3.2f)
                         * cos(dtk * omega);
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
        // ★#8083(#8060复诉) 吊坠=纯刚体绕悬点旋转: lever=h 线性,
        //   删除一切随h变化的次级项 — 整体摆动绝无局部弯曲
        dxs = axX * driveComb * h * bendAmp;
    } else if (type == 3) {
        // 穗: 越向下越柔软 (#8060): 杠杆下移(.55→.30)+末梢颤加权(pow1.7)
        float lever = lerp(h * h, h, 0.30f);
        dxs = axX * driveComb * lever * bendAmp;
        float flut = oNoise(float2(seed * 0.77 + 31.3, time * 5.5));
        flut = (flut - 0.5) * 2.0;
        dxs += (flut * 0.6 + sin(time * 6.0 + seed * 3.0) * 0.4)
               * pow(h, 1.7) * bendAmp * 0.8 * (1.0 + gustAmp);
    } else {
        // 锤: 低频大幅 + 过冲
        float lever = h * h * (0.7 + 0.3 * h);
        dxs = axX * driveComb * lever * bendAmp;
        dxs += axX * sin(time * 0.9 + seed * 2.0) * 0.12 * lever * bendAmp;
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

    // ★★v9.5 屏幕空间严格刚体旋转(#8074-1终修): 吊坠 = 绕悬挂点旋转(小角度)
    //   v9.3旧实现两处数学硬伤(#8076逐行自查抓获):
    //   ① dx=theta·pyv 中 theta=dxRow/max(h,0.08)=A, dx=A·h·lenV — 比标量场
    //     dxRow=A·h 缩水 lenV 倍(0.054~0.09) → 坠底端仅~1px, 形同静止!
    //   ② dy=-theta·pxu 缺宽高比校正: UV域旋转在屏幕上是各向异性剪切,
    //     9:16竖图竖直分量超 (Hd/Wd)²=3.16倍 → 水滴被竖向剪切=“还是弯曲”。
    //   修正推导: 标量场 dxRow(h)=A·h (h线性+lagK=0全同相) 本身就是刚体
    //   旋转的水平位移场; 旋转角 phi=A/lenV(UV径), 刚体要求:
    //     dx_uv = phi·pyv = A·h = dxRow (恢复满幅, 悬点0底端A)
    //     dy_uv = -phi·pxu·(Wd/Hd)² (非正方形图各向异性补偿)
    //   形状零变形: 应变仅来自旋转角φ≈0.012rad, 天然无撕裂无挖孔。
    if ((int)floor(o0.w / 1024.0) == 1) {
        float lenV = max(o0.z, 1e-4f);
        float h = saturate((iuv.y - o0.y) / lenV);
        float asp = imageDisp.x / max(imageDisp.y, 1.0f);
        float phi = dxRow / max(h, 0.08f) / lenV;   // = A/lenV 常数角
        // dx直接用标量场(其h已saturate, 线框下方恒A不发散 — 用未饱和pyv
        // 会使裙边区位移超本体1.5倍, 违背"裙边≤本体"的渐衰原则)
        float dx = dxRow;                           // 刚体水平位移(h≥0.08)
        float dy = -phi * (iuv.x - o0.x) * asp * asp;
        return float2(dx, dy);
    }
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

// quintic smootherstep C² (输入已饱和)
float ornQuintic(float t) {
    return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

float4 main(PS_IN i) : SV_Target {
    // ★#8069 小viewport修正: i.uv是quad参数域(0~1), 缩放绘制到局部矩形后
    //   与屏幕位置脱钩 → 原样输出(plane)必须按SV_Position换算真实屏幕UV,
    //   否则写回的是错位拷贝(风主看到的"图片变黑/花纹"由此来!)
    float2 sUvFix = saturate(i.pos.xy / max(screenSize, float2(1, 1)));
    float4 plain = sceneTex.Sample(samp, sUvFix);
    float2 iuv = pixelToImageUV(i.pos.xy);
    // ★v9.8 viewport重叠保护: v9.7外扩64px后相邻挂饰viewport必然重叠
    //   (实测风主图#1/#2 bb间隙仅29px), 后draw若返回plain(本帧截图=静止)
    //   会把前draw的摆动结果抹平=新的裁切感! 全部早退改discard:
    //   跳过写入保留RT现状(前draw结果或原始场景), 不透明写无alpha问题.
    if (any(iuv < 0.0) || any(iuv > 1.0)) discard;
    // ★#8067 TEMP诊断(FCC_ORN_DEBUG=1→r6.x): 每draw只画本层(r6.y),
    //   绿色按权重叠加在原图上(q=0处必须还原plain,否则整屏近黑=#8075!)
    if (dbgView > 0.5f) {
        float md = ornMaskArr.SampleLevel(
            sampMask, float3(saturate(iuv), ornLayerIdx), 0);
        // 与主路径不对称窗同口径(#8086): 本体满幅/裙边衰减
        float q = (md >= 0.5f) ? 1.0f : ornQuintic(saturate(md * 2.0f));
        if (q < 0.02f) return plain;
        float3 dcol = float3(0.10f, 0.90f, 0.05f);
        return float4(lerp(plain.rgb, dcol, saturate(q * 1.8f)), 1);
    }
    if (windAmp <= 1e-4) discard;   // v9.8: 保留RT现状(同帧=原图, 免覆盖)

    // ── ★#8069 v6.9 每挂饰独立shader计算 (一线框一draw, r6.y=层号) ──
    //   归属 = 本层线框mask(#8006原始架构; v5.x的bb矩形三边窗已废:
    //   "动矩形"直线接缝=五轮裁切感病根)。512res下mask过渡≈2屏幕px,
    //   轮廓为不规则曲线 — 平滑拉伸天然贴形。
    const int kN = (int)(ornLayerIdx + 0.5f);
    float4 o1 = ornBuf1[kN];

    float mK = ornMaskArr.SampleLevel(sampMask,
                                      float3(saturate(iuv), (float)kN), 0);
    // ★★#8086 自查抓获重大bug: 5轮柔边双向扩散, 线框边缘以内20px的图案
    //   像素mK被削到0.5~0.9, 乘bestW后位移只剩65~95%且向边缘递减 →
    //   图案自身边缘滞后弯曲(=吊坠"还是弯曲"的真因, 对宽30~40px小挂饰
    //   裙边覆盖主体大半)! 根治=不对称窗:
    //     · mK>=0.5(线框内含削峰边缘) → bestW=1 满幅, 图案零滞后零弯曲
    //     · mK<0.5(线框外背景裙边)   → 平滑衰减到0
    //   ★#8088 衰减曲线 quintic→线性 + 窗口0.5→0.9: 线性=恒定应变(均匀
    //   透视缩放) — 人眼对均匀缩放不敏感, 对梯度变化(二阶导)敏感 =
    //   "平滑拉伸"的本质. 窗口提到0.9后有效衰减带= mK0.9(+1.28σ)~0.02
    //   (−2.05σ) = 3.33σ ≈ 26px(U向), 位移在线性带上均匀衰减.
    //   本体满幅区向内延伸1.28σ≈10px(图案边缘内10px仍满幅, 滞后可忽略).
    float bestW = (mK >= 0.9f) ? 1.0f : saturate(mK * (1.0f / 0.9f));

    float2 dxy = ornDispJelly(iuv, ornBuf0[kN], o1);
    // ★★#8090 挖孔边界软限幅(风主指令: 挖孔效应作为摆动幅度的边界):
    //   位移超过裙边可平滑吸收的量(≈3.33σ带宽)必出断层/挖孔 →
    //   软限幅 y = x/(1+|x|/L): 小幅线性忠实(风感不变), 大幅平滑渐近L,
    //   C∞连续无拐点=限幅本身不产生新的不连续. L=0.9·3.33σ·texel/res.
    dxy.x = dxy.x / (1.0f + abs(dxy.x) / max(ornAmax, 1e-4f));
    float dxs = dxy.x * bestW;                               // 拉伸/压缩裙边
    float dyv = dxy.y * bestW;                               // 对角熔接(#8058)
    if (bestW < 0.02f) discard;      // v9.8: 场外保留RT现状(护前draw摆动)
    if (abs(dxs) + abs(dyv) < 1e-6f) discard;   // v9.8: 零位移保留RT现状

    // ── ★#8062b 带内像素平滑拉伸(拖尾侧水平3-tap各向异性晕染) ──
    //   · 仅拖尾侧(露出区需平滑衔接背景); 压缩侧保持锐利(#8054 允许切)
    //   · 半径 eBlur=(1-bestW)·|dx|·0.35 ~≤1.2px 随局部应变自适应,
    //     把切痕晕成单向拉丝而非硬棱
    bool doBlur = false;
    if (bestW < 0.985f) {
        int side = (iuv.x > o1.z) ? 1 : ((iuv.x < o1.x) ? -1 : 0);
        float dBst = ornDispScalarX(float2(iuv.x, min(iuv.y, o1.w)),
                                    ornBuf0[kN]);
        bool trail = (side > 0) ? (dBst >= 0.0f)
                                : (side < 0) ? (dBst < 0.0f) : true;
        if (trail) doBlur = true;
    }

    float2 iuv2 = iuv + float2(dxs, dyv);
    if (any(iuv2 < 0.0) || any(iuv2 > 1.0)) discard;  // v9.8: 保留RT现状
    if (!doBlur)
        return sceneTex.Sample(samp, saturate(imageUVToScreenUV(iuv2)));

    float eB = (1.0f - bestW) * abs(dxs) * 0.6f;             // 局部应变半径(#8088: 0.35→0.6 掩盖线性窗角点残余)
    float2 suC = imageUVToScreenUV(iuv2);
    float2 suL = imageUVToScreenUV(iuv2 - float2(eB, 0.0f));
    float2 suR = imageUVToScreenUV(iuv2 + float2(eB, 0.0f));
    return (sceneTex.Sample(samp, saturate(suL)) +
            sceneTex.Sample(samp, saturate(suC)) +
            sceneTex.Sample(samp, saturate(suR))) / 3.0f;
}
