
// ============================================================================
// 树林/草地 随风摆动 — 纯GPU后处理 (形态学几何物理数据驱动)
//
//   - 草的摆动完全复用树的摆动代码 (同一受迫阻尼弹簧积分器 csSwaySolver)。
//   - 树: 幅度上限 CAP_T, 幅度跟随风力 (微风+声浪叠加 windAmp), 频率固定
//     (固有节奏 ωn 不随风力变化)。
//   - 草: 幅度上限 3×CAP_T, 幅度+频率跟随风力; 频率范围 0.5~2 Hz
//     (grassFreq = 0.5 + 1.5×windAmp, CPU 传入)。
//   - #2223v3 草地 (per-线框 草高/硬度 → 全内部推导, 无调参):
//       长草(草高≈1, 芦苇): 摆动完全复用树的弹簧θ刚体旋转 (#10384 参考
//         树林线框实现) — 受迫阻尼弹簧(惯性/共振/风停余振), 每顶部凸起
//         一根 (#10381), 整根绕底锚摆动; 幅度×lerp(1.3,0.35,硬度)
//         (硬度大→弯曲小);
//       矮草(0.05~0.25): 行波场 φ(s,t)=2π·s/λ−ω·t (相位全局连续),
//         λ=区域宽×lerp(0.08,1.1,草高) → 短波密浪沿风向横扫草高带=草浪,
//         波幅×lerp(1.35,0.30,硬度) (硬度大→波幅小);
//       权重 smoothstep(0.35,0.60,草高) 长草/草浪连续混合;
//       声场 (CBSF b2 ≤8事件, CPU包络) 两路: solver 草实体中心高斯驱动力
//         (长草弹簧受迫="声音位置触发小范围风力") + 行波门增益 (矮草翻涌);
//         树不消费声场。
//   - 草附加两向波动 (频率=摆动频率):
//       纵向弯曲: 沿高度正弦 (波长=高度/2, 波幅=宽度/5) — 左右弯;
//       横向波动: 沿横向正弦 (波长=宽度/3) — 水波式像素伸缩。
//
// 识别 (sway_recog_gpu, 纯 CPU 形态学): 上部凸起 → 椭圆树冠+中线树干;
//   草: 三角丛/半椭圆丛/窄条叶。物理数据与摆动同源。
//
// 实体类型 (B.w = 16*槽位 + type):
//   树: 2=椭圆冠 (0 保留兼容不再输出) | 草: 4=三角丛 5=半椭圆丛 6=窄条叶
// 坐标约定: mask = 图片 UV [0,1]² (v 向下, 根=底)
// ============================================================================
// cbuffer 布局: 9个float4行 (144字节, 与 C++ CBSway 严格一致)
// #2223v2: 草地效果全部由 per-线框 草高/硬度 行波场内部推导, 草调参行已删
cbuffer CB : register(b0) {
    float4 r0;   // xy=imageCenter(DX像素), zw=imageDisp(DX像素)
    float4 r1;   // xy=cosSin(旋转), z=useMask, w=time(相位秒)
    float4 r2;   // xy=screenSize(DX), zw=windDir(图片UV单位向量)
    float4 r3;   // x=windAmp(0~1), y=turbAmp(0~2), z=gustAmp(0~1.5), w=实体数
    float4 r4;   // xy=forestBoundsMin, zw=forestBoundsMax
    float4 r5;   // xy=grassBoundsMin, zw=grassBoundsMax
    float4 r6;   // x=树位移cap(UV), y=草位移cap(UV,=树×3), z=grassFreq(Hz), w=线条数
    float4 r7;   // x=波浪波长(UV), y=树基频(Hz,弃用), z=森林段线条数(分槽), w=保留
    float4 r8;   // x=树位移系数, y=茎判定余量(UV), z=声场半径UV, w=声场增益倍率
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
#define capTree      r6.x
#define capGrass     r6.y
#define grassFreq    r6.z
#define lineCount    r6.w
#define waveLen      r7.x
#define baseFreq     r7.y
#define lineCountF   r7.z   // 森林段线条数 (线条分槽布局 [0..nF)=forest)
#define treeBendAmp  r8.x   // 树弹簧角→UV位移系数
#define stemThresh   r8.y   // 茎判定余量(UV)
#define sfRadius     r8.z   // 声场事件→小范围风 半径 (imageUV)
#define sfGainBase   r8.w   // 声场事件增益倍率

Texture2D sceneTex : register(t0);
Texture2D forestMask : register(t1);
Texture2D grassMask : register(t2);
StructuredBuffer<float4> entA : register(t3);  // 实体A表(cx/根v/半宽/顶v)
StructuredBuffer<float4> lineBuf : register(t4); // 树干/草茎线条(茎微弯)
Texture2D heightTex : register(t5);            // R=forest G=grass 高度 B/A=列底距
StructuredBuffer<float4> entB : register(t6);  // 实体B表(干轴/冠底/面积/槽位+类型)
Texture2D<uint2> entGrid : register(t7);       // 64×64 粗网格 (offset,count)
StructuredBuffer<uint> entIdx : register(t8);  // CSR实体索引表
// 弹簧状态 (θ, vel, 0, 0)/实体 — csSwaySolver 每帧更新 (树+草共用)
StructuredBuffer<float4> oscRd : register(t9);
// #2223: 草地参数表 — x=草高(0~1), y=硬度(0~1), zw=保留 (识别从源曲线继承)
StructuredBuffer<float4> entP : register(t10);

// #2223 声场事件 (与 C++ CBSF 144B 严格一致) — xy=imageUV位置(全图),
// z=当前幅度(CPU包络: 快攻0.05s+指数衰τ0.6s, TTL2.5s), w=年龄s
cbuffer CBSF : register(b2) {
    int sfCount; int sfP0; int sfP1; int sfP2;
    float4 sfEvents[8];
};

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
// 树+草共用弹簧状态积分器 (CPU 每帧 dispatch; θ/vel 状态在 GPU osc 缓冲)
//   θ'' = F(t)·kDrive − ωn²·θ − 2ζωn·θ'   (半隐式欧拉, dt=真实帧时间)
//   树 ωn = 2π·fTree, fTree = lerp(treeFreqShort, treeFreqTall, 树高归一)
//     ∈ [0.5,1]Hz 按高低 (高树慢0.5/矮树快1.0, 固有不随风力);
//   草 ωn = 2π·grassFreq × 大小系数, grassFreq = 0.5+1.5·windAmp ∈ [0.5,2]Hz
//     (草幅度和频率跟随风力, 频率范围 0.5~2Hz)
//   F(t) = windAmp × 位置波浪包络 × 顺风侧 × 类型增益 (微风/声浪已并入
//     windAmp/gustAmp; 阵风经同一慢包络注入); 树包络时间项以自身 ωn 推进
//     (0.5~1Hz 共振可见摆动), 草保持全局慢相位 (可见频率在 PS 两向波动)
//   草驱动增益 ×2 (轻质 — 同风下草丛响应比树明显) + 常在呼吸底噪
// ============================================================================
cbuffer SolverCB : register(b1) {
    float4 sw0;   // dt, windAmp(平滑), gustAmp(平滑), turbAmp
    float4 sw1;   // windDirX, windDirY, sfGain(声场增益, #2223v3), waveLen
    float4 sw2;   // time(phase), entityCount, grassFreq(Hz草), grassDriveGain
    float4 sw3;   // treeFreqShort(矮树Hz), treeFreqTall(高树Hz), treeFreqHeightRef(UV), sfRadius(#2223v3)
};
RWStructuredBuffer<float4> oscState : register(u0);  // (θ, vel, 0, 0)/实体

[numthreads(64, 1, 1)]
void csSwaySolver(uint3 id : SV_DispatchThreadID) {
    uint k = id.x;
    if (k >= (uint)sw2.y || k >= 2048u) return;
    float4 B = entB[k];
    float packed = B.w;
    bool isForest = packed >= 8.0;
    float type = packed - (isForest ? 16.0 : 0.0);
    float4 A = entA[k];
    bool isTree = isForest;
    // 固有频率:
    //   树: 频率按高低直接映射 (范围0.5~1Hz — 高树慢矮树快):
    //     hNorm = saturate(树高UV / treeFreqHeightRef)
    //     fTree = lerp(treeFreqShort, treeFreqTall, hNorm) ∈ [0.5,1]Hz
    //   草: 2π·grassFreq × 大小 (grassFreq=0.5~2Hz 随风力, CPU 传入)
    float hTree = max(A.y - A.w, 0.001);   // 树高 UV (根→顶)
    float hNorm = saturate(hTree / max(sw3.z, 0.01));
    float wn = isTree
        ? 6.2831853 * lerp(sw3.x, sw3.y, hNorm)
        : sw2.z * 6.2831853 * lerp(1.15, 0.85, saturate(B.z));
    float zeta = 0.09 + 0.06 * frac((float)k * 0.618034);   // 欠阻尼 0.09~0.15
    // 激励: 风 × 位置波浪包络 (确定性低频) — 顺风侧驱动
    //   纯位置连续场 (无实体序号相位): 相邻草丛/树位移同向渐变 —
    //   消除实体独立相位造成的边界反相撕裂
    float proj = dot(float2(A.x, A.y * 0.65), sw1.xy);
    // 时间项: 树 = 以自身固有频率 wn 推进 (0.5~1Hz 固有节奏可见摆动);
    //   草 = 全局慢相位 (草可见频率由 PS 两向波动 grassFreq 承担)
    float envRate = isTree ? wn : 0.9;
    float env = 0.62 + 0.38 * sin(proj * 6.2831853 / max(sw1.w, 0.02)
                                  - envRate * sw2.x);
    // 顺风侧驱动强度 = 恒 1 — 弹簧受迫振荡本身即"来回摆"(θ 绕平衡振
    //   荡), 驱动幅=windAmp 全量; 恒 1 无跳变无死区, 方向感由 env
    //   空间波形(proj)承担
    float side = 1.0f;
    float gGain = isTree ? 1.0 : max(sw2.w, 0.1); // 草驱动增益 (config)
    float F = sw0.y * env * 0.45 * side * (1.0 + 0.3 * sw0.w) * gGain;
    F += sw0.z * 0.30 * env * gGain;
    // #2223v3 声场→草实体小范围受风 (事件中心高斯 σ=R/2, 参照水波落点冲击
    //   原理: 以全图为声场, 声音位置触发小范围风力; 树不消费声场)
    if (!isTree) {
        float sfB = 0.0;
        float2 c = float2(A.x, 0.5 * (A.y + A.w));   // 实体中心
        [loop] for (int i = 0; i < sfCount; i++) {
            float2 dd = c - sfEvents[i].xy;
            sfB += sfEvents[i].z * exp(-dot(dd, dd) / (0.5 * sw3.w * sw3.w));
        }
        F += sw1.z * sfB * 0.45 * env;
    }
    // 半隐式欧拉积分 (kDrive=0.06: θ_ss≈0.035rad 满风)
    float th = oscState[k].x;
    float vel = oscState[k].y;
    vel += (F * (wn * wn * 0.06) - wn * wn * th - 2.0 * zeta * wn * vel) * sw0.x;
    th += vel * sw0.x;
    oscState[k] = float4(th, vel, 0, 0);
}

// 树干/草茎线条内: 茎自身微弯个性 (细结构高频小幅)
float stemFlex(float4 L, float freqScale) {
    float seed = L.x * 137.0 + abs(L.z) * 61.0;
    float rate = 0.3 * freqScale;
    return sNoise(float2(seed * 0.29, time * rate)) - 0.5;
}

// #2223 声场局部增益 (草地专属; "以全图为声场, 在声音相应位置触发小范围风力"):
// 事件半径内高斯响应 (σ=半径/2), 无事件/无声音场 → 0 (不改变现状行为)
float sfBoostAt(float2 uv) {
    float s = 0.0;
    [loop] for (int i = 0; i < sfCount; i++) {
        float2 d = uv - sfEvents[i].xy;
        s += sfEvents[i].z * exp(-dot(d, d) / (0.5 * sfRadius * sfRadius));
    }
    return s;
}

// ============================================================================
// 实体归属距离² (形态学域 — 与识别几何同形):
//   椭圆冠树 (全椭圆): 中心(trunkX, vTop+b),
//     b=(crownV-vTop)/2 (识别同形)
//   草披针形域: 中轴 lerp(根cx→尖trunkX), 半宽钟形
//     根0.3r→基线(≈40%高)r→顶尖0 — 与识别披针形同形
// ============================================================================
float entityDist2(float2 iuv, float4 A, float4 B, float type) {
    float trunkX = B.x, crownV = B.y, rootY = A.y;
    float radius = max(A.z, 0.002);
    float vTop = A.w;
    if (type < 2.5) {
        // ── 椭圆冠树 ──
        // (b=(crownV-vTop)/2, 中心=vTop+b — 与识别同形)
        float b = max((crownV - vTop) * 0.5, 0.01);
        float cy = vTop + b;
        float dxn = (iuv.x - trunkX) / max(radius * 1.15, 0.005);
        float dyn = (iuv.y - cy) / max(b * 1.15, 0.02);
        return dxn * dxn + dyn * dyn;
    }
    // ── 草披针形域 (丛/叶): 中轴 lerp(根A.x→尖trunkX), 半宽钟形
    //    根0.3r → 基线附近 r → 顶尖 0; trunkX=尖x (斜丛/叶中轴终点) ──
    float tH = saturate((rootY - iuv.y) / max(rootY - vTop, 0.01)); // 0根→1尖
    float hwG = radius * max(0.3, sin(3.14159 * min(tH * 1.25, 1.0)));
    float cxG = lerp(A.x, trunkX, tH);
    float dxn = (iuv.x - cxG) / max(hwG, 0.004);
    float dyn = (iuv.y > rootY) ? (iuv.y - rootY) / 0.03
              : (iuv.y < vTop) ? (vTop - iuv.y) / 0.02 : 0.0;
    return dxn * dxn + dyn * dyn;
}

float4 main(PS_IN i) : SV_Target {
    float4 plain = sceneTex.Sample(samp, i.uv);
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) return plain;

    float mf = forestMask.Sample(sampMask, iuv).r;
    float mg = grassMask.Sample(sampMask, iuv).r;
    float m = max(mf, mg);
    // 树=有状态弹簧: 风停后 θ 自由振荡继续 (不早退); 草=呼吸底噪同理
    if (m < 0.25) return plain;

    bool isForest = mf >= mg;

    // ── 归属实体: 粗网格索引 + 加权混合最近2实体 (边界柔拉伸) ──
    float bestD1 = 1e9, bestD2 = 1e9;
    float4 eA1 = float4(0, 0, 0, 0), eB1 = float4(0, 0, 0, 0);
    float4 eA2 = float4(0, 0, 0, 0), eB2 = float4(0, 0, 0, 0);
    float4 eP1 = float4(0.2, 0.8, 0, 0), eP2 = float4(0.2, 0.8, 0, 0);  // #2223
    uint bestK1 = 0, bestK2 = 0;
    int2 gc = clamp((int2)(iuv * 64.0), int2(0, 0), int2(63, 63));
    uint2 oc = entGrid.Load(int3(gc, 0));
    [loop] for (uint ii = 0; ii < oc.y; ii++) {
        uint k = entIdx[oc.x + ii];
        float4 B0 = entB[k];
        bool entF = B0.w >= 8.0;            // 槽位打包: forest=16+tp, grass=tp
        if (entF != isForest) continue;     // 同槽实体才参与归属
        float4 A = entA[k];
        float tp0 = B0.w - (entF ? 16.0 : 0.0);
        float dd = entityDist2(iuv, A, B0, tp0);
        if (dd < bestD1) {
            bestD2 = bestD1; eA2 = eA1; eB2 = eB1; bestK2 = bestK1; eP2 = eP1;
            bestD1 = dd; eA1 = A; eB1 = B0; bestK1 = k; eP1 = entP[k];
        } else if (dd < bestD2) {
            bestD2 = dd; eA2 = A; eB2 = B0; bestK2 = k; eP2 = entP[k];
        }
    }
    if (bestD1 > 9.0 || !(bestD1 < 1e8)) return plain;  // 远离任何实体

    // 权重: 近端主导, 过渡带渐变 (相邻2实体位移插值 → 无缝)
    float w1 = 1.0 / (bestD1 + 0.35);
    float w2 = (bestD2 < 1e8) ? 1.0 / (bestD2 + 0.35) : 0.0;
    float wSum = w1 + w2;
    w1 /= wSum;
    w2 /= wSum;

    // 高度杠杆: 按归属实体几何解析求值 (每像素已知归属实体, 零列污染):
    //   hN = (rootY−v)/(rootY−vTop) 0根→1顶, 逐实体求值后按 w1/w2 混合
    float hGeo1 = max(eA1.y - eA1.w, 1e-4);
    float hN1 = saturate((eA1.y - iuv.y) / hGeo1);
    float hN2 = (bestD2 < 1e8)
        ? saturate((eA2.y - iuv.y) / max(eA2.y - eA2.w, 1e-4))
        : hN1;
    // 根锁边界条件 — 像素到归属实体根锚竖距 <0.008UV 位移绝对归零,
    //   0.035UV 渐开 (悬臂梁固定端: 近地面位移一律锁零)
    float rootLock = smoothstep(0.008, 0.035, max(eA1.y - iuv.y, 0.0));

    // 实体角位移 — 树+草全走弹簧积分结果
    float th1 = (bestD1 < 1e8) ? oscRd[bestK1].x : 0.0;
    float th2 = (bestD2 < 1e8) ? oscRd[bestK2].x : 0.0;

    // 刚体旋转位移(小角度): 绕根锚转θ → 像素位移=垂直于(根→像素)方向×角度×距离
    //   支点 x: 树=干轴(trunkX, 竖直中线); 草=底锚(cx, 斜丛/叶根部)
    // lev 高度梯度: 干区 (rootY→crownV) 0→0.15 线性 (干近刚性微弯);
    //   冠/丛区 (crownV→vTop) 0.15→1.0 线性 (顶部摆幅最大)
    float2 rel1 = iuv - float2(isForest ? eB1.x : eA1.x, eA1.y);
    float len1 = max(length(rel1), 1e-4);
    float span1 = max(eA1.y - eB1.y, 0.02);
    float crownH1 = max(eB1.y - eA1.w, 0.02);
    float lev1 = (iuv.y >= eB1.y)
        ? 0.15 * saturate((eA1.y - iuv.y) / span1)
        : 0.15 + 0.85 * saturate((eB1.y - iuv.y) / crownH1);
    float2 rel2 = iuv - float2(isForest ? eB2.x : eA2.x, eA2.y);
    float len2 = max(length(rel2), 1e-4);
    float span2 = max(eA2.y - eB2.y, 0.02);
    float crownH2 = max(eB2.y - eA2.w, 0.02);
    float lev2 = (iuv.y >= eB2.y)
        ? 0.15 * saturate((eA2.y - iuv.y) / span2)
        : 0.15 + 0.85 * saturate((eB2.y - iuv.y) / crownH2);

    float big1 = min(eB1.z * 2.5 + 0.35, 1.4);   // 大实体杠杆略强
    float big2 = min(eB2.z * 2.5 + 0.35, 1.4);

    float2 d1 = (float2(-rel1.y, rel1.x) / len1) * th1;  // 垂直方向×θ
    float2 d2 = (float2(-rel2.y, rel2.x) / len2) * th2;

    if (hN1 * hN1 < 1e-4) return plain;        // mask根部行不动

    // ── #2223v3 草地: 长草=树式弹簧 / 矮草=行波草浪 (权重连续混合) ──
    //   长草(草高≈1, 芦苇; #10381 每顶部凸起=一根): #10384 参考树林线框实现 —
    //     弹簧θ刚体旋转 (位移=垂直于(根→像素)×θ×半径), 杠杆 hN²(底0顶满),
    //     惯性/共振/风停余振与树同款; 幅度×lerp(1.3,0.35,硬度)(硬度大弯曲小)
    //   矮草(0.05~0.25): 行波场 φ(s,t)=2π·s/λ−ω·t (相位全局连续),
    //     λ=区域宽×lerp(0.08,1.1,草高) → 短波密浪横扫草高带=草浪,
    //     波幅×lerp(1.35,0.30,硬度)(硬度大波幅小);
    //     风源 gate=windAmp(微风+声浪)+声场局部增益(声音位置矮草翻涌)
    //   reed=smoothstep(0.35,0.60,草高) 连续混合无跳变
    float2 duv;
    if (isForest) {
        // 树: 弹簧θ刚体旋转路径 (现状 — 草参数不消费)
        duv = lerp(d1 * lev1 * big1 * hN1 * hN1,
                   d2 * lev2 * big2 * hN2 * hN2,
                   1.0 - w1) * treeBendAmp;
    } else {
        // 草: 草高/硬度 → 长草弹簧/矮草行波 全内部推导, 无调参
        float gpH = lerp(eP1.x, eP2.x, w2);   // 草高 (归属两实体混合连续)
        float gpK = lerp(eP1.y, eP2.y, w2);   // 硬度
        float reed = smoothstep(0.35, 0.60, gpH);    // 长草权重 (草高→1)
        // ① 长草: 树式弹簧θ刚体旋转 — 与树同构 (绕底锚整根摆, 惯性余振)
        //    幅度自标定 reedAmp=5 (树treeBendAmp不适用): 芦苇细长轻质,
        //    微风顶摆≈自身高8% (θ0.023×len×5), 满风≈15%~capGrass;
        //    硬度大→弯曲小 (lerp单调)
        float hardS = lerp(1.3, 0.35, gpK);          // 硬度→弯曲幅度 (单调降)
        float2 dSp = lerp(d1 * hN1 * hN1, d2 * hN2 * hN2, 1.0 - w1)
                   * 5.0 * hardS;
        // ② 矮草: 行波草浪
        float hFull = max(eA1.y - eA1.w, 0.005);        // 实体高 (根→顶)
        float hNc = saturate((eA1.y - iuv.y) / hFull);  // 0根→1顶
        float sfB = sfBoostAt(iuv);                     // 声场局部增益
        float spanW = max(grassBounds2.x - grassBounds.x, 0.05);
        float lam = spanW * lerp(0.08, 1.1, gpH);       // 波长 ∝ 草高 × 区域宽
        float amp = lam * 0.25 * lerp(1.35, 0.30, gpK);// 波幅 (硬度大→波幅小;
                                                        //  0.25标定: h0.15带
                                                        //  波幅≈λ/4×响应→像素错切感明显)
        float s2 = dot(iuv - 0.5 * (grassBounds + grassBounds2), windDir);
        float omg = 6.2831853 * max(grassFreq, 0.05);
        float ph = 6.2831853 * s2 / max(lam, 0.01) - omg * time;
        float gate = saturate(windAmp + sfGainBase * sfB); // 微风/声浪 + 声场
        // 草高带门(带顶羽化; 草高=1全域) + 带内杠杆平方(底0顶满=绕底摆)
        float band = 1.0 - smoothstep(max(gpH - 0.03, 0.0), gpH, hNc);
        float lever = min(hNc, gpH) / max(gpH, 0.03);
        lever *= lever;
        duv = dSp * reed
            + windDir * (amp * sin(ph)) * (1.0 - reed) * band * lever * gate;
    }

    // ── 实体晕界平滑衰减: bestD1>9 硬截断会使位移在实体覆盖边界从满幅
    //   跳0(共振大摆幅时成为可见割裂缝) → d²6→9 smoothstep 渐降至0,
    //   覆盖边界位移连续 → 无缝
    float halo = 1.0 - smoothstep(6.0, 9.0, bestD1);
    duv *= halo;

    // ── 位移上限 (树上限 capTree; 草=3×, cbuffer capGrass) ──
    float cap = isForest ? capTree : capGrass;
    float dMag = length(duv);
    if (dMag > cap) duv *= cap / dMag;

    // ── 树干/草茎线条: 茎内微弯叠加 ──
    // 分槽遍历: buffer 布局 [0..lineCountF)=forest, [lineCountF..lineCount)=grass
    //   (uploadLines 同槽保序 → 首条匹配语义一致, 遍历次数减半)
    int l0 = 0, l1 = (int)lineCountF;
    if (!isForest) { l0 = l1; l1 = (int)lineCount; }
    [loop] for (int k2 = l0; k2 < l1; k2++) {
        float4 L = lineBuf[k2];
        float hf = abs(L.w);
        float dxl = min(abs(iuv.x - L.x), abs(iuv.x - eB1.x)); // 支点=干轴
        if (dxl > hf + stemThresh) continue;
        if (iuv.y > L.y + 0.01 || iuv.y < L.z - 0.01) continue;
        float spanL = max(L.y - L.z, 1e-4);
        float stemH = saturate((L.y - iuv.y) / spanL);
        float sw2g = saturate(1.0 - dxl / (hf + stemThresh));
        // 茎微弯跟随弹簧能量 (θ→0 全静止); 幅度基准=树位移上限 (config)
        float stemAmp = saturate(abs(th1) * 30.0);
        float freqScale = isForest ? 0.8 : 1.6;    // 树慢草快
        duv += windDir * (stemFlex(L, freqScale) * capTree * 0.6 *
                          stemAmp * stemH * stemH * sw2g);
        break;
    }

    // 根锁统一作用 — 实体场/草浪/茎弯全部位移过闸 (悬臂梁固定端)
    duv *= rootLock;

    // 最终位移上限二次钳: 摆幅绝不能超上限 — 茎内微弯在首轮cap后叠加,
    //   根锁缩放后总量仍须 ≤ cap; 软缩放无硬切感
    dMag = length(duv);
    if (dMag > cap) duv *= cap / dMag;

    // mask边界保护: 沿位移方向二分回缩贴边 — 草尖沿轮廓平滑滑动不回跳
    //   (位移后出mask直接回跳plain会造成边缘撕裂抽动);
    //   首采样在mask渐变带内(≥0.5)则保留羽化
    float2 iuv2 = iuv + duv;
    float m2 = isForest
        ? forestMask.Sample(sampMask, saturate(iuv2)).r
        : grassMask.Sample(sampMask, saturate(iuv2)).r;
    if (m2 < 0.5 && dMag > 1e-6) {
        float lo = 0.0f, hi = 1.0f;   // iuv 在mask内, iuv+duv 在外
        [unroll] for (int bit = 0; bit < 4; bit++) {
            float mid = 0.5f * (lo + hi);
            float2 pm = iuv + duv * mid;
            float mm = isForest
                ? forestMask.Sample(sampMask, saturate(pm)).r
                : grassMask.Sample(sampMask, saturate(pm)).r;
            if (mm >= 0.5) lo = mid; else hi = mid;
        }
        iuv2 = iuv + duv * lo;
        m2 = 1.0f;
    }
    float edgeFade = smoothstep(0.25, 0.75, m2);

    bool sampleOk = all(iuv2 >= 0.0) && all(iuv2 <= 1.0) && edgeFade > 0.01;
    float4 bg = plain;
    if (sampleOk)
        bg = sceneTex.Sample(samp, saturate(imageUVToScreenUV(lerp(iuv, iuv2, edgeFade))));

    return lerp(plain, bg, m);
}
