
// ============================================================================
// 挂饰 GPU 摆动 — 纯GPU后处理 Pixel Shader (弹性介质场)
// 每线框单独mask; 类型自动识别; 摆动=单摆物理;
//   线框外像素要被"拉伸/压缩"(弹性介质排挤)而不是刚性搬移!
//
// 类型: Chain 链 / Tassel 穗 (长度定频; 摆锤/吊坠线框一律归链柔性摆)
//
// 关键设计:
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
    float4 r4;   // x=chainBend, z=tasselBend, y/w=保留
    float4 r5;   // x=保留, y=kickAmp(停用恒0), z=kickT0(保留), w=保留
    float4 r6;   // x=保留, y=ornLayerIdx, z=ornAmax挖孔边界幅(UV), w=保留
    float4 r7;   // x=波浪波长(1/UV), y=波浪相速, z=pendTheta摆角, w=保留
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
#define tasselBend    r4.z
#define waveLen       r7.x
#define waveSpd       r7.y
#define kickAmp       r5.y   // 松手冲量幅(±1, 单次事件)
#define kickT0        r5.z   // 冲量激发时刻(s_phase口径)
#define ornLayerIdx   r6.y   // 本draw挂饰层号(每线框独立draw)
#define ornAmax       r6.z   // 挖孔边界幅(UV): 位移软限幅渐近值
#define pendTheta     r7.z   // CPU单摆物理积分态(摆角θ)

Texture2D sceneTex : register(t0);
Texture2DArray<float> ornMaskArr : register(t1);   // 保留绑定(归属已解析化)
StructuredBuffer<float4> ornBuf0 : register(t2);   // x=anchorU,y=anchorV,z=lenV,w=typeAndSeed
StructuredBuffer<float4> ornBuf1 : register(t3);   // x=bbMinU,y=bbMinV,z=bbMaxU,w=bbMaxV
StructuredBuffer<float4> ornTheta : register(t4);  // 链段角度 (th0..3),(th4,th5,_,_)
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
// 摆角驱动场: 单摆物理 —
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
// 链段角度采样: θ(h) — 沿挂饰长度 6 段摆角的平滑插值
//   th0=顶端(悬点侧) ... th5=底端. 段间角度差 = 弯曲形态 (CPU 链式摆积分)
// ============================================================================
float ornThetaAt(float2 iuv, float4 o0, int kN) {
    float lenV = max(o0.z, 1e-4);
    float h = saturate((iuv.y - o0.y) / lenV);
    float4 A = ornTheta[kN * 2];
    float4 B = ornTheta[kN * 2 + 1];
    float seg[6] = { A.x, A.y, A.z, A.w, B.x, B.y };
    float hf = saturate(h) * 5.0;                 // 0~5 段坐标
    int si = (int)min(hf, 4.999);
    float ft = hf - (float)si;
    ft = ft * ft * (3.0 - 2.0 * ft);              // smoothstep 段间过渡
    return lerp(seg[si], seg[si + 1], ft);
}

// ============================================================================
// 该像素所在行的水平位移量(UV) — 纯标量场, 二级项全部显式水平
// (位移轴=钟摆水平切向 ±x, 风矢量只定镜面)
// ============================================================================
float ornDispScalarX(float2 iuv, float4 o0, int kN) {
    float anchorV = o0.y;
    float lenV = max(o0.z, 1e-4);
    float typeAndSeed = o0.w;
    int type = (int)floor(typeAndSeed / 1024.0);
    float seed = typeAndSeed - type * 1024.0;
    float anchorU = o0.x;

    // 像素到悬挂点的纵向归一距离 (0=悬点, 1=最远端)
    float h = saturate((iuv.y - anchorV) / lenV);

    // 摆角θ(h)由CPU多段链积分提供(t4) — 链/穗沿长度θ变化=柔性弯曲
    //   (全部线框非穗即链).
    float driveComb = ornThetaAt(iuv, o0, kN);
    // 驱动=CPU单摆状态积分 θ''=-ω0²·sinθ-c·θ'+F_wind+F_gust,
    //   kick=事件帧一次性Δω注入(速度突变位移连续) — 微风/声浪/kick全是
    //   "力", 位移是二阶积分产物, 无瞬移/跳变. 本shader只读θ(r7.z)做
    //   形状展开(h结构·bendAmp), 无任何独立驱动代码.

    // 位移轴镜面符号(风来自左则镜像; 强度全由 windAmp 承载)
    float axX = (windDir.x >= 0.0f) ? 1.0f : -1.0f;

    float bendAmp = chainBend;
    if (type == 3) bendAmp = tasselBend;

    float dxs = 0.0;
    if (type == 3) {
        // 穗: 上重下轻 — CPU端m_s=lerp(2.2,0.30)底段响应快,
        //   θ(h)沿段大幅增长=底端大甩尾; 保留末梢高频颤(噪声)
        dxs = axX * driveComb * pow(h, 1.25) * bendAmp;
        float flut = oNoise(float2(seed * 0.77 + 31.3, time * 5.5));
        flut = (flut - 0.5) * 2.0;
        dxs += (flut * 0.6 + sin(time * 6.0 + seed * 3.0) * 0.4)
               * pow(h, 1.7) * bendAmp * 0.8 * (1.0 + gustAmp);
    } else {
        // 链: 柔性链式摆 —
        //   θ(h)沿段变化(行波滞后)=S形弯曲, 杠杆h线性(质量均匀).
        //   非穗type统一走本公式, 天然安全.
        dxs = axX * driveComb * h * bendAmp;
    }
    return dxs;
}

// ============================================================================
// 果冻模式: 本体横向"拖尾渐弱"(jelly) + 底缘竖直牵拉(dy)
//   本体刚体整块平移会在轮廓处产生大幅阶跃; 果冻化让拖尾侧列位移按
//   横向位置渐弱(轮廓熔延出去), 外带只需吸收已减半的落差 → 拉伸侧无切;
//   dy 对角牵拉消除底角切断感.
// ============================================================================
float2 ornDispJelly(float2 iuv, float4 o0, float4 o1, int kN) {
    float dxRow = ornDispScalarX(iuv, o0, kN);
    if (abs(dxRow) < 1e-6) return float2(0, 0);

    // 非穗一律走jelly拖尾路径, 与链条同一柔性呈现
    float bbW = max(o1.z - o1.x, 1e-4);
    // 拖尾侧归一位置: 向右甩→左缘是拖尾(tN≈0), 反之右缘
    float tN = saturate((iuv.x - o1.x) / bbW);
    float trail = (dxRow >= 0.0f) ? tN : (1.0f - tN);
    // 前半段(0~35%)刚体保持, 后段平滑衰减到58% — 形状熔延但主形仍在
    float jelly = 1.0f - 0.42f * pow(saturate((trail - 0.35f) / 0.65f), 1.5f);
    float dx = dxRow * jelly;
    // x/y 同担: 贴底缘±wV 内竖直微牵拉(≤2px级, 对角熔接防角切;
    // "禁纵向伸缩"针对摆动主体伸缩, 此处为边界像素混融微量, 幅度差一个量级)
    const float wVe = 5.0f / max(imageDisp.y, 64.0f);
    float tb = 1.0f - saturate(abs(iuv.y - o1.w) / wVe);
    float dy = -tb * abs(dx) * 0.22f;      // 负=向上回收(贴底对角拉)
    return float2(dx, dy);
}

float4 main(PS_IN i) : SV_Target {
    // 小viewport修正: i.uv是quad参数域(0~1), 缩放绘制到局部矩形后
    //   与屏幕位置脱钩 → 原样输出(plane)必须按SV_Position换算真实屏幕UV,
    //   否则写回的是错位拷贝
    float2 iuv = pixelToImageUV(i.pos.xy);
    // viewport重叠保护: 相邻挂饰viewport可重叠, 后draw若返回原样(本帧
    // 截图=静止)会把前draw的摆动结果抹平=新的裁切感! 全部早退改discard:
    // 跳过写入保留RT现状(前draw结果或原始场景), 不透明写无alpha问题.
    if (any(iuv < 0.0) || any(iuv > 1.0)) discard;
    if (windAmp <= 1e-4) discard;   // 保留RT现状(同帧=原图, 免覆盖)

    // ── 每挂饰独立shader计算 (一线框一draw, r6.y=层号) ──
    //   归属 = 本层线框mask。512res下mask过渡≈2屏幕px,
    //   轮廓为不规则曲线 — 平滑拉伸天然贴形。
    const int kN = (int)(ornLayerIdx + 0.5f);
    float4 o1 = ornBuf1[kN];

    float mK = ornMaskArr.SampleLevel(sampMask,
                                      float3(saturate(iuv), (float)kN), 0);
    // 不对称窗: mK经柔边扩散后, 线框内图案边缘的mK会被削到0.5~0.9,
    //   对称窗会使图案自身边缘滞后弯曲(对宽30~40px小挂饰裙边覆盖主体大半):
    //     · mK>=0.9(线框内含削峰边缘) → bestW=1 满幅, 图案零滞后零弯曲
    //     · mK<0.9(线框外背景裙边)   → 线性衰减到0
    //   线性=恒定应变(均匀透视缩放) — 人眼对均匀缩放不敏感, 对梯度变化
    //   (二阶导)敏感 = "平滑拉伸"的本质. 有效衰减带= mK0.9(+1.28σ)~0.02
    //   (−2.05σ) = 3.33σ ≈ 26px(U向), 位移在线性带上均匀衰减.
    //   本体满幅区向内延伸1.28σ≈10px(图案边缘内10px仍满幅, 滞后可忽略).
    float bestW = (mK >= 0.9f) ? 1.0f : saturate(mK * (1.0f / 0.9f));

    float2 dxy = ornDispJelly(iuv, ornBuf0[kN], o1, kN);
    // 挖孔边界软限幅(挖孔效应作为摆动幅度的边界):
    //   位移超过裙边可平滑吸收的量(≈3.33σ带宽)必出断层/挖孔 →
    //   软限幅 y = x/(1+|x|/L): 小幅线性忠实(风感不变), 大幅平滑渐近L,
    //   C∞连续无拐点=限幅本身不产生新的不连续. L=0.9·3.33σ·texel/res.
    dxy.x = dxy.x / (1.0f + abs(dxy.x) / max(ornAmax, 1e-4f));
    float dxs = dxy.x * bestW;                               // 拉伸/压缩裙边
    float dyv = dxy.y * bestW;                               // 对角熔接
    if (bestW < 0.02f) discard;      // 场外保留RT现状(护前draw摆动)
    if (abs(dxs) + abs(dyv) < 1e-6f) discard;   // 零位移保留RT现状

    // ── 带内像素平滑拉伸(拖尾侧水平3-tap各向异性晕染) ──
    //   · 仅拖尾侧(露出区需平滑衔接背景); 压缩侧保持锐利(允许切)
    //   · 半径 eBlur=(1-bestW)·|dx|·0.35 ~≤1.2px 随局部应变自适应,
    //     把切痕晕成单向拉丝而非硬棱
    bool doBlur = false;
    if (bestW < 0.985f) {
        int side = (iuv.x > o1.z) ? 1 : ((iuv.x < o1.x) ? -1 : 0);
        float dBst = ornDispScalarX(float2(iuv.x, min(iuv.y, o1.w)),
                                    ornBuf0[kN], kN);
        bool trail = (side > 0) ? (dBst >= 0.0f)
                                : (side < 0) ? (dBst < 0.0f) : true;
        if (trail) doBlur = true;
    }

    float2 iuv2 = iuv + float2(dxs, dyv);
    if (any(iuv2 < 0.0) || any(iuv2 > 1.0)) discard;  // 保留RT现状
    if (!doBlur)
        return sceneTex.Sample(samp, saturate(imageUVToScreenUV(iuv2)));

    float eB = (1.0f - bestW) * abs(dxs) * 0.6f;             // 局部应变半径(0.6 掩盖线性窗角点残余)
    float2 suC = imageUVToScreenUV(iuv2);
    float2 suL = imageUVToScreenUV(iuv2 - float2(eB, 0.0f));
    float2 suR = imageUVToScreenUV(iuv2 + float2(eB, 0.0f));
    return (sceneTex.Sample(samp, saturate(suL)) +
            sceneTex.Sample(samp, saturate(suC)) +
            sceneTex.Sample(samp, saturate(suR))) / 3.0f;
}
