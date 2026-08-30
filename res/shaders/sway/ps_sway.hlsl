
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
    float4 r6;   // x=树θ→位移增益(常数), y=草位移增益(常数), z=茎判定余量, w=线条数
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
#define bladeCurveN  r7.z   // r27d: 草叶曲线数 (0=表空)
#define bladeGridRes r7.w   // r27d: 曲线网格分辨率 (128)

Texture2D sceneTex : register(t0);
Texture2D forestMask : register(t1);
Texture2D grassMask : register(t2);
StructuredBuffer<float4> entA : register(t3);  // 实体A表(质心x/根v/锥底半宽/冠顶v)
StructuredBuffer<float4> lineBuf : register(t4); // 树干线条(茎个性叠加)
Texture2D heightTex : register(t5);            // R=forest高度 G=grass高度(根0→顶1)
StructuredBuffer<float4> entB : register(t6);  // 实体B表(干轴trunkX/冠底v/面积归一/槽位+类型)
Texture2D<uint2> entGrid : register(t7);       // 64×64 粗网格 (offset,count → CSR)
StructuredBuffer<uint> entIdx : register(t8);  // CSR实体索引表 (v9.1)
// ── r27d: 草叶物理曲线表 (识别输出的黄色曲线 = 摆动数据源, 与显示同源) ──
StructuredBuffer<float4> bladePts : register(t9);   // (u, v, halfW, t根→梢)
StructuredBuffer<float4> bladeHdrA : register(t10); // (ptOff, nPt, species, areaN)
StructuredBuffer<float4> bladeHdrB : register(t11); // (rootU, rootV, 0, 0)
Texture2D<uint2> bladeGrid : register(t12);         // 128² CSR (offset,count)
StructuredBuffer<uint> bladeIdx : register(t13);    // CSR曲线索引
// r29g4: 屏幕空间最近链场 (烘焙) + CPU 每帧链θ表 — PS 每像素 O(1)
//   采样替代 O(链×段) 遍历 (4K 草区 9 亿次段计算/帧 = 90FPS 根因)
Texture2D<float4> nearestTex : register(t15);   // (chain+0.5, t, hw, d)
Texture2D<float4> nearestTexB : register(t17);  // v11: 次近链场 (top-2)
StructuredBuffer<float> thetaTable : register(t16); // 每链 θ (CPU 逐帧)
RWTexture2D<float4> uNearest : register(u1);    // 烘焙输出 (512²)
RWTexture2D<float4> uNearestB : register(u2);   // v11: 次近链烘焙输出

// r29g4 烘焙 CS: 草 bbox 内 texel 查最近链 (与旧 PS 遍历同算法, 一次性);
//   bbox 外由 ClearUnorderedAccessViewFloat 预置 d=999 — 线框外零算力
// v11 (风主 #8000): top-2 最近链 — 单链硬归属在链间中线两侧位移突变
//   (两侧像素分属不同链, θ 不同 → 撕裂); 双链场供 PS 做 1/(d²+ε)
//   连续混合 (树实体场同款) → 位移场连续 = 周边像素拉伸/压缩
cbuffer BakeCB : register(b2) {
    float4 bk0;   // bboxTexelMin.xy, bboxTexelMax.xy (512 texel 空间)
    float4 bk1;   // gridRes, chainN, 0, 0
};

[numthreads(16, 16, 1)]
void csBakeNearest(uint3 id : SV_DispatchThreadID) {
    // r29i 修复 (#8178 草像素不动根因): dispatch 线程 id 从 (0,0) 起,
    //   必须加 bbox 偏移才是 512 场坐标 — 旧版直接拿 id 当 tid → 永远只
    //   烘 [0,W)×[0,H) 左上角 (草区在 v>0.6 → 全 999) → 近链场 0% 覆盖
    //   → PS 曲线位移分支死路 → 黄线摆而像素不动
    uint2 tid = id.xy + (uint2)bk0.xy;
    tid = min(tid, uint2(511, 511));        // bk0.zw=ceil(1.0*512)=512 防OOB
    if (any(tid < (uint2)bk0.xy) || any(tid > (uint2)bk0.zw)) return;
    float BN = 512.0;
    float2 uv = (tid + 0.5) / BN;
    int2 gc0 = clamp((int2)(uv * bk1.x), int2(0, 0),
                     (int2)(bk1.x - 1.0, bk1.x - 1.0));
    float bestD2 = 1e9, bestD2b = 1e9;
    float bestC = -1, bestT = 0, bestHW = 0;
    float bestCb = -1, bestTb = 0, bestHWb = 0;
    [loop] for (int oy = -1; oy <= 1; oy++)
        [loop] for (int ox = -1; ox <= 1; ox++) {
            int2 g = clamp(gc0 + int2(ox, oy), int2(0, 0),
                           (int2)(bk1.x - 1.0, bk1.x - 1.0));
            uint2 oc2 = bladeGrid.Load(int3(g, 0));
            [loop] for (uint kk = 0; kk < oc2.y; kk++) {
                uint ci = bladeIdx[oc2.x + kk];
                float4 HA = bladeHdrA[ci];
                uint off = (uint)HA.x;
                uint np2 = min((uint)HA.y, 64u);
                float4 P0 = bladePts[off];
                float4 P9 = bladePts[off + np2 - 1u];
                float2 blo = min(P0.xy, P9.xy), bhi = max(P0.xy, P9.xy);
                float2 dq = max(max(blo - uv, uv - bhi), float2(0, 0));
                if (dot(dq, dq) > bestD2b) continue;
                [loop] for (uint si = 0; si + 1u < np2; si++) {
                    float4 Pa = bladePts[off + si];
                    float4 Pb = bladePts[off + si + 1u];
                    float2 e = Pb.xy - Pa.xy;
                    float L2 = max(dot(e, e), 1e-10);
                    float tt = saturate(dot(uv - Pa.xy, e) / L2);
                    float2 dv = uv - (Pa.xy + e * tt);
                    float d2 = dot(dv, dv);
                    // top-2 维护 (次优仅当链不同 — 同链更近段只更新 top1)
                    if (d2 < bestD2) {
                        if (bestC != (float)ci) {
                            bestD2b = bestD2; bestCb = bestC;
                            bestTb = bestT; bestHWb = bestHW;
                        }
                        bestD2 = d2; bestC = (float)ci;
                        bestT = lerp(Pa.w, Pb.w, tt);
                        bestHW = lerp(Pa.z, Pb.z, tt);
                    } else if (d2 < bestD2b && bestC != (float)ci) {
                        bestD2b = d2; bestCb = (float)ci;
                        bestTb = lerp(Pa.w, Pb.w, tt);
                        bestHWb = lerp(Pa.z, Pb.z, tt);
                    }
                }
            }
        }
    if (bestC >= 0)
        uNearest[tid] = float4(bestC + 0.5, bestT, bestHW, sqrt(bestD2));
    if (bestCb >= 0)
        uNearestB[tid] = float4(bestCb + 0.5, bestTb, bestHWb, sqrt(bestD2b));
}
// r29c: 树弹簧积分状态 (θ, vel, 0, 0)/实体 — csSwaySolver 每帧更新
StructuredBuffer<float4> oscRd : register(t14);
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
// r29c: 树 = 大型竖直弹簧 (风主) — 有状态受迫阻尼谐振子, csSwaySolver 逐步
//   积分 (本文件尾部), ps 主路径直接读积分结果 θ。惯性: 风停后欠阻尼自由
//   振荡 e^(−ζωt) 慢慢停; 固有节奏 ωn = 树种×大小 (不随风力节奏变化)。
// ============================================================================

// ============================================================================
// r29c 树弹簧状态积分器 (CPU 每帧 dispatch; θ/vel 状态在 GPU osc 缓冲)
//   θ'' = F(t)·kDrive − ωn²·θ − 2ζωn·θ'   (半隐式欧拉, dt=真实帧时间)
//   ωn = 2π·baseFreq × 树种系数 × 大小系数  — 固有节奏(周期1~4s),
//        不跟随风力变化节奏 (r29d #8159: 旧式漏 2π → 周期7~26s 冰川慢,
//        强迫响应主导=树节奏跟风抽搐)
//   kDrive = 0.06 → θ_ss ≈ F·0.06 ≈ 0.035 rad (真实树冠摆角量级,
//        顶部位移=θ×|根→像素| ≈ 10px@4K; 旧 1.2 → θ 0.5rad 300px 过猛)
//   F(t) = windAmp × 位置波浪包络 × 顺风侧 (低频确定性激励; 阵风并入幅值,
//        经同一慢包络注入 — r29d: 旧 gust 项 sin(2.6·ωn·t) 高频抖动=抽搐源)
//   风停 → F=0 → 欠阻尼自由振荡 e^(−ζωn t) 继续摆、慢慢停 (风主要求)
//   半隐式欧拉无条件稳定 (ωn·dt ≤ 0.12 @ dt=1/30)
// ============================================================================
cbuffer SolverCB : register(b1) {
    float4 sw0;   // dt, windAmp(平滑,真实值可=0), gustAmp(平滑), turbAmp
    float4 sw1;   // windDirX, windDirY, baseFreq(Hz), waveLen
    float4 sw2;   // time(phase), entityCount, 0, 0
};
RWStructuredBuffer<float4> oscState : register(u0);  // (θ, vel, 0, 0)/实体

[numthreads(64, 1, 1)]
void csSwaySolver(uint3 id : SV_DispatchThreadID) {
    uint k = id.x;
    if (k >= (uint)sw2.y || k >= 2048u) return;
    float4 B = entB[k];
    float packed = B.w;
    if (packed < 8.0) return;                 // 仅树 (forest = 16+type)
    float type = packed - 16.0;
    float4 A = entA[k];
    // 固有频率 = 2π·baseFreq(Hz) × 树种系数 × 大小系数 (大 0.75 慢 / 小 1.25 快)
    //   → ωn ≈ 1.5~5.7 rad/s, 摆动周期 1.1~4.2s (真实大树口径)
    float fMul = (type < 0.5) ? 0.50 : (type < 1.5) ? 0.40 :
                 (type < 2.5) ? 0.55 : 0.90;  // 松/柳/阔叶/灌木
    float wn = sw1.z * 6.2831853 * fMul * lerp(1.25, 0.75, saturate(B.z));
    float zeta = 0.09 + 0.06 * frac((float)k * 0.618034);   // 欠阻尼 0.09~0.15
    // 激励: 风 × 位置波浪包络 (确定性低频) — 顺风侧驱动
    //   r29d: 时间相位固定慢速(0.9 rad/s), 不随 wn 缩放 — 风包络节奏
    //   独立于树固有频率 (旧 ×0.8·ωn → 驱动以固有频率抖=节奏跟风)
    float proj = dot(float2(A.x, A.y * 0.65), sw1.xy);
    float env = 0.62 + 0.38 * sin(proj * 6.2831853 / max(sw1.w, 0.02)
                                  - sw2.x * 0.9 + (float)k * 0.618);
    float side = (sw1.x >= 0.0) ? 1.0 : -1.0;
    float F = sw0.y * env * 0.45 * side * (1.0 + 0.3 * sw0.w);
    // r29d: 阵风经同一慢包络注入 (旧 sin(2.6·ωn·t) 高频项 = 树抽搐源)
    F += sw0.z * 0.30 * env;
    // 半隐式欧拉积分 (kDrive=0.06: θ_ss≈0.035rad, 见头部注释)
    float th = oscState[k].x;
    float vel = oscState[k].y;
    vel += (F * (wn * wn * 0.06) - wn * wn * th - 2.0 * zeta * wn * vel) * sw0.x;
    th += vel * sw0.x;
    oscState[k] = float4(th, vel, 0, 0);
}

// 树干线条内: 茎自身微弯个性 (细结构高频小幅)
float stemFlex(float4 L, float freqScale) {
    float seed = L.x * 137.0 + L.z * 61.0;
    float rate = 0.3 * freqScale;
    return sNoise(float2(seed * 0.29, time * rate)) - 0.5;
}

// ============================================================================
// r29: 草叶连贯弯曲角 — 专用 θ 场 (不再复用 entityTheta!)
//   entityTheta 的 个体倾向侧 S *= ±1 和 全随机 phase 使相邻叶反相摆动
//   → 草丛被相邻反向位移撕裂成碎片 (风主: "严重割裂成碎片")。
//   真实草丛: 同丛叶片相位连贯 (整丛一起摆, 叶间小差异), 稳态=顺风弯,
//   振荡=低频空间噪声相位 (连续场, 不突变)。
// ============================================================================
float bladeTheta(float2 root) {
    float hSeed = sHash(float2(root.x * 97.31, root.y * 57.17));
    // 相位场 = 低频空间噪声 (root×21 连续 → 相邻叶相位相近)
    float cohPhase = sNoise(float2(root.x * 21.0 + 7.3, root.y * 21.0))
                     * 6.2831853;
    // 顺风稳态弯 (风主: 摆动沿风向; 幅度=0.30×windAmp)
    float proj = dot(root, windDir);
    float env = 0.62 + 0.38 * sin(proj * 6.2831853 / max(waveLen, 0.02)
                                  - time * baseFreq * 1.8 * 0.8);
    // r29d: 常在呼吸底噪 — 不乘 windAmp (无风时草也有微幅活感; 树靠弹簧
    //   惯性存活。CPU kSwayMinAmp 假风幅底线已废除 → 底噪移入 θ 场)
    float breath = 0.015 * sin(time * baseFreq * 1.3 + cohPhase)
                   * (0.6 + 0.4 * hSeed);
    float S = env * windAmp * 0.30 + breath;
    // 连贯振荡 (低频相位 + 叶间 ±25% 频差)
    float wn = baseFreq * 1.8 * (0.75 + 0.5 * hSeed);
    float A1 = 0.20 * (0.75 + 0.35 * turbAmp) * windAmp * cos(wn * time + cohPhase);
    // 叶尖高频小抖 (细节)
    float leaf = (sNoise(float2(hSeed * 31.0, time * 5.5)) - 0.5) * windAmp * 0.22;
    return S + A1 + leaf;
}

float4 main(PS_IN i) : SV_Target {
    float4 plain = sceneTex.Sample(samp, i.uv);
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) return plain;

    float mf = forestMask.Sample(sampMask, iuv).r;
    float mg = grassMask.Sample(sampMask, iuv).r;
    float m = max(mf, mg);
    // r29d: 移除 windAmp<=1e-4 早退 — 树=有状态弹簧(#8159 风主), 风停后
    //   θ 自由振荡仍在进行, 冻结整 pass = 惯性摆动不可见。无风时树位移=纯
    //   oscRd 输出(衰减中), 草位移=呼吸底噪, 均自然收敛到 0。
    if (m < 0.25) return plain;

    bool isForest = mf >= mg;
    // r29d: 位移增益为常数 — 幅度全部由 θ 场承载 (树=弹簧 oscRd 输出;
    //   草=bladeTheta 内含 windAmp 响应+呼吸底噪), 不再乘风幅
    float bendAmp = isForest ? forestBend : grassBend;
    float freqScale = isForest ? 0.8 : 1.6;    // 树慢草快

    // ── 归属实体: 粗网格索引 (v9.1) + 加权混合最近2实体 (边界柔和 #8042) ──
    //   实体中心区: 主导实体≈100%; 交界带: 两侧各~50% → 位移矢量线性渐变,
    //   边界像素被平滑拉伸而不是硬切出分割线.
    float bestD1 = 1e9, bestD2 = 1e9;
    float4 eA1 = float4(0, 0, 0, 0), eB1 = float4(0, 0, 0, 0);
    float4 eA2 = float4(0, 0, 0, 0), eB2 = float4(0, 0, 0, 0);
    uint bestK1 = 0, bestK2 = 0;            // r29c: 弹簧状态槽索引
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
            bestD2 = bestD1; eA2 = eA1; eB2 = eB1; bestK2 = bestK1;
            bestD1 = dd; eA1 = A; eB1 = B0; bestK1 = k;
        } else if (dd < bestD2) {
            bestD2 = dd; eA2 = A; eB2 = B0; bestK2 = k;
        }
    }
    if (bestD1 > 9.0 || !(bestD1 < 1e8)) return plain;  // 远离任何实体

    // 权重: 近端主导, 过渡带渐变 (相邻2实体位移插值 → 无缝)
    float w1 = 1.0 / (bestD1 + 0.35);
    float w2 = (bestD2 < 1e8) ? 1.0 / (bestD2 + 0.35) : 0.0;
    float wSum = w1 + w2;
    w1 /= wSum;
    w2 /= wSum;

    // 高度杠杆: 该点到根的径向权重 (高度场 根底0→顶1) + 列底距 (r29e)
    float4 ht = heightTex.Sample(sampMask, iuv);
    float hN = isForest ? ht.r : ht.g;
    // r29e #8159: 根锁边界条件 — 像素到该列 mask 底缘绝对距离 <0.008UV
    //   (≈31px@4K) 位移绝对归零, 0.035UV 渐开。悬臂梁固定端: 无论像素被
    //   哪条曲线/实体劫持, 近地面位移一律锁零 (帧间diff实证跨叶劫持使
    //   草根带 33-50 的伪位移, 启发式闸门堵不死, 物理边界条件根治)。
    float rootLock = smoothstep(0.008, 0.035, isForest ? ht.b : ht.a);

    // 实体1/2角位移 — r29c: 树 = 有状态弹簧积分结果 (csSwaySolver 每帧
    //   更新 osc 缓冲: 固有节奏+惯性衰减); 草实体仍用 bladeTheta 连贯场
    float tp1 = eB1.w - (eB1.w >= 8.0 ? 16.0 : 0.0);
    float tp2 = eB2.w - (eB2.w >= 8.0 ? 16.0 : 0.0);
    float th1 = (bestD1 < 1e8)
        ? (tp1 < 4.5 ? oscRd[bestK1].x
                     : bladeTheta(float2(eA1.x, eA1.y)))
        : 0.0;
    float th2 = (bestD2 < 1e8)
        ? (tp2 < 4.5 ? oscRd[bestK2].x
                     : bladeTheta(float2(eA2.x, eA2.y)))
        : 0.0;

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

    if (hN * hN < 1e-4) return plain;          // mask根部行不动

    // ── v11: 草叶物理曲线驱动摆动 — 双链 1/(d²+ε) 连续混合场 ──
    //   (风主 #8000: 摆动 = 物理数据黄色曲线弯曲 + 周边像素拉伸/压缩。
    //    旧"最近单链 + 窄带 wCurve": 链间中线两侧像素硬切换归属不同链
    //    (θ 不同) → 位移跳变撕裂; 窄带外像素完全不动 → 草叶动背景不动。
    //    新: 双链归一化混合 (树实体场同款 1/(d²+ε)) → 位移场在链间连续
    //    渐变 = 像素被平滑拉伸; env 包络使远背景牵引衰减到 0。θ 仍来自
    //    CPU thetaTable = 显示层黄色曲线同源 → 摆动与曲线完全同步。)
    float2 duv = float2(0.0, 0.0);
    bool grassCurve = false;
    if (!isForest && bladeCurveN > 0.5) {
        int2 nt = clamp((int2)(iuv * 512.0), int2(0, 0), int2(511, 511));
        float4 nA = nearestTex.Load(int3(nt, 0));
        float4 nB = nearestTexB.Load(int3(nt, 0));
        float hGate = smoothstep(0.015, 0.09, hN);
        float2 Dsum = float2(0.0, 0.0);
        float wSum = 0.0, envSum = 0.0;
        [unroll] for (int ch = 0; ch < 2; ch++) {
            float4 nf = (ch == 0) ? nA : nB;
            if (nf.x < 0.5) continue;                   // 空槽 (无次近链)
            float dch = nf.w;
            if (dch >= 0.2) continue;                   // bbox 外 999 早退
            int ci = (int)nf.x - 1;
            if (ci >= (int)bladeCurveN) continue;
            float tch = nf.y, hwch = max(nf.z, 0.002);
            float4 HB = bladeHdrB[ci];
            float thC = thetaTable[ci];
            float shape = tch * tch * (3.0 - 2.0 * tch);
            float tGate = smoothstep(0.10, 0.25, tch);
            float2 toRoot = iuv - HB.xy;
            float rLen = max(length(toRoot), 1e-5);
            float2 rootPerp = float2(-toRoot.y, toRoot.x) / rLen;
            float2 Di = rootPerp * (thC * shape * rLen *
                                    grassBend * 180.0) * (hGate * tGate);
            float wch = 1.0 / (dch * dch + 2.5e-5);     // 树场同款权重
            float r1 = max(hwch * 4.0, 0.035);          // 链影响半径 (丛尺度)
            float ech = 1.0 - smoothstep(hwch, r1, dch);
            Dsum += Di * wch;
            wSum += wch;
            envSum += wch * ech;
        }
        if (wSum > 1e-6 && envSum > 1e-4) {
            // 归一化混合: 链上像素 100% 跟随本链弯曲; 链间过渡带双链各半
            // (位移连续); ×加权 env → 远背景牵引→0。草丛整体连续变形。
            duv = (Dsum / wSum) * (envSum / wSum);
            // 位移上限防过冲 (阵风 θ 峰值 × 长杠杆; 0.025UV≈95px@4K)
            float dMag = length(duv);
            if (dMag > 0.025) duv *= 0.025 / dMag;
            grassCurve = true;
        }
    }

    // 实体场位移 — 树全走此路 (弹簧+锥形/椭圆域, 压缩/拉伸已验证);
    //   草仅在曲线场未覆盖时兜底 (识别漏叶的草区, 物理数据缺 → 次级近似)
    if (!grassCurve) {
        float2 duvEnt = lerp(d1 * lev1 * big1, d2 * lev2 * big2, 1.0 - w1) *
                        hN * hN;                   // 高度场杠杆统一调制
        duvEnt *= bendAmp * 55.0;                  // 弧度→UV比例系数
        duv = duvEnt;
    }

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
        // r29d: 树茎微弯跟随弹簧能量 (θ→0 全静止, 风停树不自摆); 草茎=
        //   真实风幅+呼吸底线 (旧 bendAmp 含 ampSafe 的假风调制已废)
        float stemAmp = isForest ? saturate(abs(th1) * 30.0)
                                 : max(windAmp, 0.12);
        duv += windDir * (stemFlex(L, freqScale) * bendAmp * 0.6 *
                          stemAmp * stemH * stemH * sw2);
        break;
    }

    // r29e #8159: 根锁统一作用 — 实体场/曲线场/茎弯全部位移过闸
    //   (悬臂梁固定端边界条件; 近地面 0.008UV 内绝对静止)
    duv *= rootLock;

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
