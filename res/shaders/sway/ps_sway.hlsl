
// ============================================================================
// #1694 树林/草地 随风摆动 v9 — 纯GPU后处理 (树种几何识别+锥形摆动)
//
// 风主反馈链: #8027(要左右摆+风力关联) → #8036(树草不绝对垂直, 识别树干/
//   树冠/草叶边界物理数据) → #8053(分树种/草种识别) → #8056(树顶晃幅=
//   同等尺寸柔体的1/5, forestBend=0.0038) → #8057(松树冠=三角锥形!)
//
// CPU(一次, v9 受光植被场): 受光亮绿连通域=单棵树冠 (树间暗缝天然为界),
//   按树种几何判据分类: 松=锥度coneT>1.45三角冠, 柳=黄绿ymean>24,
//   阔叶=fill>0.55圆冠, 灌木=贴地hU<0.045; 草: 芦苇aspect>2.6/
//   苜蓿fill>0.72/短叶hU<0.015/长叶其余; 冠底行宽骤缩→树干中轴trunkX
//     A表(t3): 质心cx / 根v / 锥底半宽 / 冠顶vTop
//     B表(t6): 干轴trunkX(摆动支点=锥轴) / 冠底界crownV / 面积归一 / 16*槽位+类型
//
// GPU 摆动物理 (每帧): 受迫阻尼弹簧【解析解】 — θ'' = ω²·u - 2ζω·θ'
//   松树锥形几何: 归属域=锥形(高度处半宽∝锥斜率), lev沿锥轴线性
//   (锥底0→锥顶1, 顶点摆幅最大=三角形摆); 干区(rootY→crownV)微弯0.15
//   其余类型: 椭圆归属域 + 干渐弯/冠饱和
//   双实体 1/(d²+ε) 权重插值 = 边界像素平滑拉伸 (#8042 无分割线)
// ============================================================================
// cbuffer 布局: 8个float4行 (128字节, 与 C++ CBSway 严格一致)
cbuffer CB : register(b0) {
    float4 r0;   // xy=imageCenter(DX像素), zw=imageDisp(DX像素)
    float4 r1;   // xy=cosSin(旋转), z=useMask, w=time(相位秒)
    float4 r2;   // xy=screenSize(DX), zw=windDir(图片UV单位向量)
    float4 r3;   // x=windAmp(0~1), y=turbAmp(0~2), z=gustAmp(0~1.5), w=实体数
    float4 r4;   // xy=forestBoundsMin, zw=forestBoundsMax
    float4 r5;   // xy=grassBoundsMin, zw=grassBoundsMax
    float4 r6;   // x=forestBend(UV), y=grassBend(UV), z=茎判定余量, w=线条数
    float4 r7;   // x=波浪波长(UV), y=基频(Hz,来自windFrequency), zw=保留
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
#define entityCount  r3.w
#define forestBounds  r4.xy
#define forestBounds2 r4.zw
#define grassBounds   r5.xy
#define grassBounds2  r5.zw
#define forestBend   r6.x
#define grassBend    r6.y
#define stemThresh   r6.z
#define lineCount    r6.w
#define waveLen      r7.x
#define baseFreq     r7.y

Texture2D sceneTex : register(t0);
Texture2D forestMask : register(t1);
Texture2D grassMask : register(t2);
StructuredBuffer<float4> entA : register(t3);  // 实体A表(质心x/根v/锥底半宽/冠顶v)
StructuredBuffer<float4> lineBuf : register(t4); // 树干线条(茎个性叠加)
Texture2D heightTex : register(t5);            // R=forest高度 G=grass高度(根0→顶1)
StructuredBuffer<float4> entB : register(t6);  // 实体B表(干轴trunkX/冠底v/面积归一/槽位+类型)
Texture2D<uint2> entGrid : register(t7);       // 64×64 粗网格 (offset,count → CSR)
StructuredBuffer<uint> entIdx : register(t8);  // CSR实体索引表 (v9.1)
SamplerState samp : register(s0);
SamplerState sampMask : register(s1);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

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
// 单实体受迫阻尼弹簧角位移 (#8036 GPU物理 + #8053 树/草种类型参数表)
//  个体参数由 seed 抖动; 类型决定物理基组:
//   松: 频率低/欠阻尼/稳态弯曲强 (刚性主干缓摆)
//   柳: 频率最低/极欠阻尼/振荡幅大 (柔枝长荡)
//   阔叶: 中频/中阻尼/冠层大幅晃
//   灌木: 中频/过阻尼/小幅短颤
//   芦苇: 茎硬杆弹性回摆(欠阻尼)+阵风敏感
//   长叶草: 高频飘摆+湍流抖
//   短叶草: 贴地高频微颤(波纹掠过感)
//   苜蓿: 低矮团叶轻颤
// 返回: 角度弧度 (~±0.4rad)
// ============================================================================
float entityTheta(float cxU, float rootV, float seed,
                  float areaN, float typeF) {
    float hSeed = sHash(float2(seed, 3.1));
    // ── 类型物理基组 [fMul, zBase, zVar, Sb, Am, Gg, lf] ──
    float fMul, zBase, zVar, Sb, Am, Gg, lf;
    if (typeF < 0.5)       { fMul=0.50; zBase=0.08; zVar=0.10; Sb=0.55; Am=0.34; Gg=0.90; lf=0.00; } // 松
    else if (typeF < 1.5)  { fMul=0.40; zBase=0.06; zVar=0.08; Sb=0.38; Am=0.52; Gg=1.10; lf=0.05; } // 柳
    else if (typeF < 2.5)  { fMul=0.55; zBase=0.12; zVar=0.12; Sb=0.50; Am=0.36; Gg=0.85; lf=0.03; } // 阔叶
    else if (typeF < 3.5)  { fMul=0.90; zBase=0.25; zVar=0.13; Sb=0.30; Am=0.18; Gg=0.50; lf=0.06; } // 灌木
    else if (typeF < 4.5)  { fMul=1.80; zBase=0.30; zVar=0.20; Sb=0.15; Am=0.22; Gg=1.00; lf=0.30; } // 长叶草
    else if (typeF < 5.5)  { fMul=2.60; zBase=0.45; zVar=0.20; Sb=0.08; Am=0.10; Gg=0.60; lf=0.40; } // 短叶草
    else if (typeF < 6.5)  { fMul=0.85; zBase=0.10; zVar=0.12; Sb=0.45; Am=0.42; Gg=1.20; lf=0.04; } // 芦苇
    else                   { fMul=2.20; zBase=0.40; zVar=0.20; Sb=0.10; Am=0.13; Gg=0.55; lf=0.35; } // 苜蓿
    float bigSlow = lerp(1.25, 0.75, saturate(areaN));      // 大团块惯性
    float wn = baseFreq * fMul * bigSlow * (0.75 + 0.5 * hSeed);
    float zeta = zBase + zVar * sHash(float2(seed, 7.7));
    float phase = sHash(float2(seed, 9.3)) * 6.2831853;

    float wd = wn * sqrt(max(1.0 - zeta * zeta, 0.05));
    float t = time;

    // 风偏置稳态 + 大范围波浪包络 (沿风向行程调幅 → 区域先后摆)
    float proj = dot(float2(cxU, lerp(rootV, 0.0, 0.35)), windDir);
    float env = 0.62 + 0.38 * sin(proj * 6.2831853 / max(waveLen, 0.02)
                                  - t * wn * 0.8 + phase);
    float S = env * windAmp * Sb;
    S *= (sHash(float2(seed, 11.9)) > 0.5) ? 1.0 : -1.0;    // 个体倾向侧

    // 自由振荡项 (个体差异; 幅度∝风力, 湍流增强)
    float A1 = Am * (0.75 + 0.35 * turbAmp) * windAmp * bigSlow;

    // 声浪阵风脉冲: 类型增益不同
    float gp = gustAmp * Gg * sin(t * wn * 2.6 + phase);

    // 叶片自身抖动噪声 (草种/垂枝高)
    float leaf = (sNoise(float2(seed * 31.0, time * 5.5)) - 0.5) * windAmp * lf;

    return S + A1 * cos(wd * t + phase) + gp + leaf;
}

// 树干线条内: 茎自身微弯个性 (细结构高频小幅)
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
    float freqScale = isForest ? 0.8 : 1.6;    // 树慢草快

    // ── 归属实体: 粗网格索引 (v9.1) + 加权混合最近2实体 (边界柔和 #8042) ──
    //   实体中心区: 主导实体≈100%; 交界带: 两侧各~50% → 位移矢量线性渐变,
    //   边界像素被平滑拉伸而不是硬切出分割线.
    float bestD1 = 1e9, bestD2 = 1e9;
    float4 eA1 = float4(0, 0, 0, 0), eB1 = float4(0, 0, 0, 0);
    float4 eA2 = float4(0, 0, 0, 0), eB2 = float4(0, 0, 0, 0);
    int2 gc = clamp((int2)(iuv * 64.0), int2(0, 0), int2(63, 63));
    uint2 oc = entGrid.Load(int3(gc, 0));
    [loop] for (uint ii = 0; ii < oc.y; ii++) {
        uint k = entIdx[oc.x + ii];
        float4 B0 = entB[k];
        bool entF = B0.w >= 8.0;            // 槽位打包: forest=16+tp, grass=tp
        if (entF != isForest) continue;     // #8036 同槽实体才参与归属
        float4 A = entA[k];
        float tp0 = B0.w - (entF ? 16.0 : 0.0);
        float dd;
        if (tp0 < 0.5) {
            // 松树: 锥形归属域 — 高度处半宽沿锥斜率收窄 (锥顶≈锥底×0.16)
            //   #8057 三角冠几何: 顶部只收锥轴附近像素, 不吞邻树
            float tC = saturate((A.y - iuv.y) / max(A.y - A.w, 0.02));
            float hwV = A.z * lerp(1.0, 0.16, tC);
            float dxn = (iuv.x - A.x) / max(hwV * 1.4, 0.006);
            float dyY = (iuv.y > A.y) ? (iuv.y - A.y)      // 根以下垂距
                                      : max(A.w - iuv.y, 0.0); // 冠顶以上垂距
            float dyn = dyY / max((A.y - A.w) * 0.4, 0.015);
            dd = dxn * dxn + dyn * dyn;
        } else {
            // 其余类型: 椭圆域 (横向/半宽, 纵向/干跨)
            float dxn = (iuv.x - A.x) / max(A.z * 1.6, 0.01);
            float dyn = (iuv.y - (A.y + B0.y) * 0.5) /
                        max(((A.y - B0.y) * 0.55 + 0.02), 0.01);
            dd = dxn * dxn + dyn * dyn;
        }
        if (dd < bestD1) {
            bestD2 = bestD1; eA2 = eA1; eB2 = eB1;
            bestD1 = dd; eA1 = A; eB1 = B0;
        } else if (dd < bestD2) {
            bestD2 = dd; eA2 = A; eB2 = B0;
        }
    }
    if (bestD1 > 9.0 || !(bestD1 < 1e8)) return plain;  // 远离任何实体

    // 权重: 近端主导, 过渡带渐变 (相邻2实体位移插值 → 无缝)
    float w1 = 1.0 / (bestD1 + 0.35);
    float w2 = (bestD2 < 1e8) ? 1.0 / (bestD2 + 0.35) : 0.0;
    float wSum = w1 + w2;
    w1 /= wSum;
    w2 /= wSum;

    // 高度杠杆: 该点到根的径向权重 (高度场 根底0→顶1)
    float2 ht = heightTex.Sample(sampMask, iuv).rg;
    float hN = isForest ? ht.r : ht.g;

    // 实体1/2角位移 (#8053 类型物理: 解码 type = w - 槽位基; 个体种子
    //   = sHash(质心,根v) — A.w 已让位给冠顶vTop)
    float tp1 = eB1.w - (eB1.w >= 8.0 ? 16.0 : 0.0);
    float tp2 = eB2.w - (eB2.w >= 8.0 ? 16.0 : 0.0);
    float th1 = entityTheta(eA1.x, eA1.y, sHash(float2(eA1.x, eA1.y)), eB1.z, tp1);
    float th2 = entityTheta(eA2.x, eA2.y, sHash(float2(eA2.x, eA2.y)), eB2.z, tp2);

    // 刚体旋转位移(小角度): 绕根锚转θ → 像素位移=垂直于(根→像素)方向×角度×距离
    // lev 锥形两级梯度 (#8057 松=三角摆):
    //   干区 (rootY→crownV): 0→0.15 线性 — 干近刚性微弯
    //   冠区 (crownV→vTop):  0.15→1.0 线性 — 沿锥轴向上摆幅渐大
    //   松树 crownV≈rootY → 冠段=整锥高 → 纯三角锥摆 (顶点摆幅最大)
    // 展开2实体 (HLSL无lambda)
    float2 rel1 = iuv - float2(eB1.x, eA1.y);
    float len1 = max(length(rel1), 1e-4);
    float span1 = max(eA1.y - eB1.y, 0.02);
    float crownH1 = max(eB1.y - eA1.w, 0.02);
    float lev1 = (iuv.y >= eB1.y)
        ? 0.15 * saturate((eA1.y - iuv.y) / span1)
        : 0.15 + 0.85 * saturate((eB1.y - iuv.y) / crownH1);
    float2 rel2 = iuv - float2(eB2.x, eA2.y);
    float len2 = max(length(rel2), 1e-4);
    float span2 = max(eA2.y - eB2.y, 0.02);
    float crownH2 = max(eB2.y - eA2.w, 0.02);
    float lev2 = (iuv.y >= eB2.y)
        ? 0.15 * saturate((eA2.y - iuv.y) / span2)
        : 0.15 + 0.85 * saturate((eB2.y - iuv.y) / crownH2);

    float big1 = min(eB1.z * 2.5 + 0.35, 1.4);   // 大实体杠杆略强
    float big2 = min(eB2.z * 2.5 + 0.35, 1.4);

    float2 d1 = (float2(-rel1.y, rel1.x) / len1) * th1;  // 垂直方向单位量×θ
    float2 d2 = (float2(-rel2.y, rel2.x) / len2) * th2;
    float2 duv = lerp(d1 * lev1 * big1, d2 * lev2 * big2, 1.0 - w1) *
                 hN * hN;                      // 高度场杠杆统一调制
    duv *= bendAmp * 55.0;                     // 弧度→UV比例系数

    if (hN * hN < 1e-4) return plain;          // mask根部行不动

    // ── 树干/草茎线条: 茎内微弯叠加 (#8036 槽位符号匹配) ──
    [loop] for (int k2 = 0; k2 < (int)lineCount; k2++) {
        float4 L = lineBuf[k2];
        bool lineF = L.w > 0.0;                // halfW符号=槽位
        if (lineF != isForest) continue;
        float hf = abs(L.w);
        float dxl = min(abs(iuv.x - L.x), abs(iuv.x - eB1.x)); // 支点=干轴trunkX
        if (dxl > hf + stemThresh) continue;
        if (iuv.y > L.y + 0.01 || iuv.y < L.z - 0.01) continue;
        float spanL = max(L.y - L.z, 1e-4);
        float stemH = saturate((L.y - iuv.y) / spanL);
        float sw2 = saturate(1.0 - dxl / (hf + stemThresh));
        duv += windDir * (stemFlex(L, freqScale) * bendAmp * 0.6 *
                          stemH * stemH * sw2);
        break;
    }

    // mask边界保护: 位移后仍在mask内 + 边缘渐隐 (防拉丝)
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
