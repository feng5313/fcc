
// ============================================================================
// ps_sky.hlsl — 动态天空合成 (全分辨率通道)
//
// 天空线框 mask 内用全程序化动态天空替代原像素:
//   解析大气 (瑞利/米氏) + 太阳盘 (临边昏暗) + 月亮 (月相/陨石坑/地照)
//   + 程序化星空 (多层/闪烁/色温/银河) + 体积云合成 (ps_clouds 半分辨率RT)
//   + 地平线雾 + mask 边缘柔性融合 (保持原图无缝)
// ============================================================================
#include "hlsl/common/sky_common.hlsl"
#include "hlsl/common/deform_warp.hlsl"   // #2191 布料变形场 UV 校正

cbuffer CB : register(b0) {
    float4 r0;   // xy=imageCenter(DX像素), zw=imageDisp(DX像素)
    float4 r1;   // xy=cosSin, z=horizonV, w=fovV(弧度)
    float4 r2;   // x=aspect, y=time(秒), z=exposure, w=edgeFade
    float4 r3;   // xyz=sunDir, w=sunDiskSize(度)
    float4 r4;   // xyz=moonDir, w=moonIntensity
    float4 r5;   // xyz=sunColor, w=turbidity
    float4 r6;   // xyz=moonColor, w=moonPhase(0新月..0.5满月..1)
    float4 r7;   // x=starIntensity, y=fogDensity, z=dayFactor, w=cloudOn
    float4 r8;  // xy=screenSize, z=cloudCoverage, w=遮挡层位掩码 bit0障碍|bit1树林|bit2草地
    float4 r9;  // x=图片平均亮度CB fallback(GPU直通优先#2316), y=光照影响强度, z=闪电亮度, w=保留
    float4 r10;  // 天球旋转矩阵行0 (#9656二轮)
    float4 r11;  // 行1
    float4 r12;  // 行2
    float4 r13;  // 行星0: xyz=世界方向 w=亮度 (#9656二轮)
    float4 r14;  // 行星1
    float4 r15;  // 行星2
    float4 r16;  // 行星3
    float4 r17;  // xy=云风向(XZ m/s), z=云海拔m, w=保留 (#2100 advection)
    float4 r18;  // x=当前快照年龄s, y=前快照年龄s, zw=保留 (#2100)
    float4 r19;  // x=deformOn(布料变形场有效), y=deformDiv(网格分度) (#2191), z=moonDiskSz月亮盘直径(#2762 滚轮缩放), w=aq档位
    float4 r20;  // x=live闪核振幅, yz=闪点图片UV, w=保留 (#10323 闪电同步)
    float4 r21;  // #2804 纯trail合成裁剪盒: xy=min图片UV zw=max图片UV; x>z=禁用
                 // (coverage≈0 时 dome 非零域=trail AABB屏幕投影, 盒外dome恒空)
    float4 r22;  // #2804/#13987 脏块live直写: x=override激活 y=live窗(s, 场年龄
                 // 超窗=已烘焙交还crossfade) zw=本shader未消费 (CPU填云底/柱高诊断)
    float4 r23;  // #2865 x=合成裁剪开关 (CPU 由 dome baked 内容镜像判定: show与
                  // prev 皆无天然云 + 域投影良定义); y=#2873 show冻结云底高度m
                  // (合成端远距雾化 distKm 与 march 同源); zw=保留
     float4 r24;  // #2887 木星环: xyz=环平面法向wd(与行星同链, CPU锚定+天球旋转)
                  // w=启用(1)
     float4 r25;  // #2887 土星环: xyz=法向wd w=启用(1)
};
#define imageCenter  r0.xy
#define imageDisp    r0.zw
#define cosSin       r1.xy
#define horizonV     r1.z
#define fovV         r1.w
#define aspect       r2.x
#define time         r2.y
#define exposure     r2.z
#define edgeFade     r2.w
#define sunDir       r3.xyz
#define sunDiskSize  r3.w
#define moonDir      r4.xyz
#define moonI        r4.w
#define sunColor     r5.xyz
#define turbidity    r5.w
#define moonColor    r6.xyz
#define moonPhase    r6.w
#define starInt      r7.x
#define fogDensity   r7.y
#define dayF         r7.z
#define cloudOn      r7.w
#define screenSize   r8.xy
#define cloudCov     r8.z
#define occlBits     r8.w
#define lightInfl    r9.y
#define flashI       r9.z
#define cloudBlend   r9.w
#define rotM0        r10
#define rotM1        r11
#define rotM2        r12
#define planet0      r13
#define planet1      r14
#define planet2      r15
#define planet3      r16
#define cloudWind2   r17.xy
#define cloudAltM    r17.z
#define cloudGateY   r17.w   // 云合成仰角门限 (CPU=clamp(cloudAltitude/40km,0.0015,0.02); 云底=0 → 贴地平线)
#define ageShow      r18.x
#define agePrev      r18.y
// r18.z (#2793): hoverCon 悬停星座 idx+1 (0=无) — 命中星座星点
// σ/亮度 ×1.3 (#13708-6: 旧×2 过大)
#define hoverCon     r18.z
// r18.w (#13708-5): lineCon 连线绘制域 — 0=无 / 1..88=hover 单星座 /
// 999=全显 (全显时 hover 不清连线, 与 hoverCon 独立)
#define lineCon      r18.w
#define deformOn     r19.x
#define deformDiv    r19.y
// r19.z (#2762): moonDiskSz 月亮盘直径(度, 滚轮悬停缩放; 旧#2335保留位启用)
#define moonDiskSz   r19.z
#define aqMode       r19.w   // #2281 I5 aq档位 (1=低: 云采样双线性降级)
#define flashCore    r20.x
#define flashPos     r20.yz
// r20.w (#2564): hdrOut 1=主RT线性光 — 输出写线性·exposure(ACES收口于
// 统一出口合成), scene 采样=线性域; 默认0=显示空间(与旧8bit行为一致)
#define hdrOut       r20.w
// (#2804/#13987) 脏块live直写 blend override: 脏块内容已在 show 上逐帧刷新,
// 新材质 (<live窗, 未烘焙进快照对) 即时呈现, 旧材质照常 crossfade
#define trailLiveOn  r22.x
#define trailLiveWin r22.y
#define trailLiveBase r22.z  // #2851 云底基准高度(地板后, m) — 生成柱域标度
#define trailLiveRodH r22.w  // #2851 柱高 famTop·cloudThickness (m) — mask 跨度上限
#define cloudClipOn  r23.x   // #2865 合成裁剪开关 (CPU baked 内容镜像判定)
#define cloudBaseF   r23.y   // #2873 show 冻结云底高度 m — 远距雾化 distKm 同源
// (#3139) prev 自己的冻结风·kAdvectK — prev 采样 advection 回查用, 与
// prev 烘焙域精确同源 (风滑条变化期不再与实时风错位 = 消除回退抖动)
#define cloudWindPrev2 r23.zw

Texture2D sceneTex : register(t0);    // 已渲染画面 (image+softbody)
Texture2D cloudTex : register(t1);    // 体积云 dome 当前快照 (#2873: 散射基
                                      // r=直射标量/g=地反弹/b=天空环境 + a=遮挡)
Texture2D maskTex  : register(t2);    // 天空线框 mask (R8, 图片UV)
Texture2D obstTex  : register(t3);    // 遮挡层1: 障碍线框 (Prop/Face/Cloth)
Texture2D forestTex : register(t4);   // 遮挡层2: 树林线框 (#9641 树冠遮挡天空)
Texture2D grassTex : register(t5);    // 遮挡层3: 草地线框 (#9641 草丛遮挡天空)
StructuredBuffer<float4> starBuf : register(t6);  // 真实星表 (Yale BSC, 桶序)
Texture2D cloudPrevTex : register(t7); // #2100 上一快照 (时域混合 crossfade 源)
StructuredBuffer<float4> microBuf : register(t8);     // #2100 微星表 (白噪声)
StructuredBuffer<uint2> microCell : register(t9);     // #2100 桶索引 (start,count)
StructuredBuffer<uint2> starCell : register(t10);    // #风主十一轮 星表桶索引
Texture2D waterTex : register(t11);   // 遮蔽层4: 水面线框 (#10112 天空优先级最低, 水面遮蔽天空)
StructuredBuffer<float4> deformBuf : register(t12);  // 布料变形场 (#2191 主图 VS 同款)
// t13: (#2341) 均值归约纹理槽位保留绑定 (消费者已迁 ps_light)
// #2793 星座连线 GPU 数据 (#13708: CPU 每帧投影段表 + tile CSR —
// 像素只查本瓦片线段, 零全表扫描/零超越函数):
StructuredBuffer<float4> conSeg : register(t14);   // [i*2]=uvA.xy [i*2+1]=(uvB.xy, fade)
StructuredBuffer<uint2> conTile : register(t15);    // [0]=(gx,gy) 头; [1+t]=(start,count)
StructuredBuffer<uint> conRef : register(t16);      // tile → 段索引引用
Texture2D skyRadLutTex : register(t17);   // #2795 天空辐射LUT (海洋帧每帧重绘; A=0回退解析)
Texture2D trailLiveT : register(t18);     // #2804/#13987 trail活场 (R=生成幅 G=驱散幅
                                          // B=生成年龄 A=驱散年龄; live直写override mask)
Texture2D cloudLightTex : register(t19);  // #2873 云重光照常量 2×2 (ps_clouds
                                          // lightPack pass: atmoSun/ambS/atmoGnd/haze
                                          // — 合成端逐像素实时重光照, 太阳移动当帧生效)
Texture2D<float4> milkyMap : register(t20);
Texture2D<float4> lunarMap : register(t21);
SamplerState samp : register(s0);
SamplerState sampMask : register(s1);
// (#3959) LIT_VS: cloudLightTex 2×2 四常量 texel 由 vs_full_lit(LIT_CLOUD_LIGHT)
// VS 每顶点采一次插值传入; 未定义走原每像素采样 (VS 编译失败回退路径)。
#ifdef LIT_VS
struct PS_IN {
    float4 pos : SV_POSITION; float2 uv : TEXCOORD0;
    noperspective float4 cLit0 : TEXCOORD1;
    noperspective float4 cLit1 : TEXCOORD2;
    noperspective float4 cLit2 : TEXCOORD3;
    noperspective float4 cLit3 : TEXCOORD4;
};
#else
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
#endif

float2 pixelToImageUV(float2 px) {
    float2 d = px - imageCenter;
    float2 l = float2(cosSin.x * d.x + cosSin.y * d.y,
                      -cosSin.y * d.x + cosSin.x * d.y);
    return float2(l.x / max(imageDisp.x, 1e-3) + 0.5,
                  l.y / max(imageDisp.y, 1e-3) + 0.5);
}

// ----------------------------------------------------------------------------
// (bicubic 上采样已回退 #9656三改 — 见 main 内体积云合成注释)
// ----------------------------------------------------------------------------

// ----------------------------------------------------------------------------
// 程序化星空 — 真实天球 (#9656二轮): 天球绕北天极(纬35°N)随 timeOfDay 旋转
//   背景: 三层网格 hash (az/el 取自赤道系 → 整体随天球转)
//   前景: 亮星星表 t6 (~56颗主要星座骨干, 真实 RA/Dec/星等/色温)
//   行星: 金星/火星/木星/土星 (CB 方向含天球旋转, 黄道圆轨道)
//   银河: 沿银道面 (J2000 银极) 的云絮带, 随天球转
// 星星尺寸以 像素/弧度 标定 (#9633); 角距离 chord²=2-2·dot 各向同性。
// ----------------------------------------------------------------------------
// ----------------------------------------------------------------------------
// cellular 星点采样 (#2100风主五轮 格子纹根治): 3x3 邻域 score=hash-k·d²
// 竞争, 仅赢家格出星 = Poisson-disk 样 min-distance 分布 (蓝噪声), 替代
// 纯格网 hash (近满存活率下格子节奏可见 = "格子纹/汉字"根因)。
// gate: 参赛格 hash 门限 (密度语义); 返回 float4=(格xy, 格内连续位置xy),
// scoreWin<=-1e8 表示邻域无参赛星。
// ----------------------------------------------------------------------------
float4 skStarCellular(float2 sc, float2 seed, float gate, out float scoreWin) {
    float2 base = floor(sc);
    float best = -1e9;
    float4 bestv = 0.0;
    [unroll] for (int py = -1; py <= 1; py++) {
        [unroll] for (int px = -1; px <= 1; px++) {
            float2 cell = base + float2(px, py);
            float h = skHash12(cell + seed);
            if (h < gate) continue;
            float2 pos = cell + 0.5 + (float2(skHash12(cell + seed + 3.1),
                                              skHash12(cell + seed + 9.7)) - 0.5) * 0.8;
            float2 d = sc - pos;
            float score = h - dot(d, d) * 0.13;
            if (score > best) { best = score; bestv = float4(cell, pos); }
        }
    }
    scoreWin = best;
    return bestv;
}

// #2100风主八轮: 星场专用正确梯度噪声 — 共享 skNoise3 梯度
// normalize(h)*2-1 = 单位向量再线性变换, 分量偏斜 [-2.15,0.15]
// (方向性偏差 → 双噪声交集峰锁在格点 = 柏林星场"格子纹"顽固根源,
// 实测放大图斜向行列结构)。星场独立使用正确单位向量梯度。
// (共享 skFbm3 服务银河/云的已认可观感, 不动)
float starNoise3(float3 p) {
    float3 i = floor(p), f = frac(p);
    float3 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);   // quintic C2
    float n = 0.0;
    [unroll] for (int c = 0; c < 8; c++) {
        float3 o = float3(c & 1, (c >> 1) & 1, (c >> 2) & 1);
        float3 g = normalize(skHash13(i + o) * 2.0 - 1.0);  // 正确: 单位向量
        n += dot(g, f - o)
           * ((c & 1) ? u.x : 1.0 - u.x)
           * (((c >> 1) & 1) ? u.y : 1.0 - u.y)
           * (((c >> 2) & 1) ? u.z : 1.0 - u.z);
    }
    return saturate(n * 1.2 + 0.5);
}

float3 starField(float3 rd, float intensity, float2 iuv) {
    float night = (1.0 - dayF);
    if (rd.y < 0.01 || night < 0.03 || intensity <= 0.001) return 0.0;
    // 世界 → 赤道系 (R^T·rd): 背景星/银河在赤道系固定 → 随天球旋转
    // (天球相位偏移已烘焙进 dx11_sky.cpp Δ=0.5h — tod24 银河带入画标定)
    float3 rq = float3(dot(rd, rotM0.xyz), dot(rd, rotM1.xyz), dot(rd, rotM2.xyz));
    float az = atan2(rq.x, rq.z);                 // -π..π
    float el = asin(clamp(rq.y, -1.0, 1.0));      // -π/2..π/2
    // 大气消光: 地平线方向穿大气最厚 → 星最暗; 天顶=1 (#9656二轮修正:
    // 旧公式 exp(-el*5) 方向反了(天顶0.2/地平线1.0)且用赤道系el —
    // 高空行星/亮星全被压到20%不可见)
    float horizExt = 0.22 + 0.78 * saturate(1.0 - exp(-max(rd.y, 0.0) * 3.2));
    // pxPerRad=显示区域 (图片缩小星随之小); 微星恒定密度域=窗口域
    // (21:12风主令: 门控角域不随图片缩放 — 小图微星不暴密)
    // #13708-1: 星点/行星/月亮/太阳已全部改屏幕px域精确圆形判定
    // (skDirToUV 投影), kAniso 角域近似已废除 (扁图椭圆根因)
    float pxPerRad = max(imageDisp.y / max(fovV, 1e-3), 40.0);
    // #2887 (风主令: 微星永远单像素, 放大方块根修): 微星门控域改天空
    // 实际显示像素 imageDisp — 旧 screenSize 窗口域在放大图片时低估
    // 天空像素角密度 N 倍 (恒定角阈 → 星斑 N×N 方块且放大); imageDisp
    // 域=渲染像素 1:1 → 恒单像素。缩图稀疏化行为移交 rankGate 密度补偿
    float pxPerRadC = max(imageDisp.y / max(fovV, 1e-3), 4.0);
    float fovHr = 2.0 * atan(tan(fovV * 0.5) * max(aspect, 1e-4));

    // #2887 (风主令#14642): 屏幕px密度恒定 — 不论图片大小, 单位屏幕硬件
    // 面积星数固定 = 星数∝显示像素面积。imageDisp 为 CPU 直填 xf.dw/dh
    // 真实显示域 (skyLo RT 分辨率无关), 星表星/密星/微星三层密度门控统一
    // 消费面积比 A=(dh/2160)²; ≤4K(2160) 满密度 A=1 原行为逐位不变
    // (黑名单教训: rankGate 消费端是 sd.w<rankGate 即下限 — 旧各律把
    // "保留比例"直接乘在下限上=方向弄反, 缩图 rankGate 暴跌星数反暴增)
    float dsD = saturate(imageDisp.y / 2160.0);
    float dsA = dsD * dsD;

    float3 col = 0.0;
    // ── 真实星表 t6/t10 (#风主十一轮: Yale BSC 全量 9069 颗, 真实
    //    RA/Dec/星等/光谱色卡, 数据源 open-sky/stars.js)。
    //    桶 CSR 索引 3x3 邻桶查找 (#2100 桶 512x256, 均 0.07 星/桶
    //    ≈ 0.62 候选/像素, 与 C++ kStarGX/GY 同步)。
    //    星表数据在锚定域 (C++ T_eq 已乘, 猎户群入画面可见带), 桶查找
    //    前把 rq 转到锚定域 (rqA = T_eq^T·rq); 银河/微星域不动。
    //    星等→亮度: 每等 ×2.05 (视觉可辨层次); 色卡饱和度 ×1.5 ──
    {
        // #2100四轮 星座错位根修: 旧版 rqA=mul(kStarT,rq) 与星表存储侧
        // (C++ kStarAlign·e) 同域查找 → 锚定互消 (A·rq ≡ A·e ⟺ rq≡e),
        // 星座呈无锚定自然位置 (猎户冬季群 pitch53° 在画外, GPU Prof信标
        // 实测363/374命中H0互消假设)。锚定单侧化: 星表保持锚定域存储
        // (A·e, 桶网格=锚定az/el), 查找用赤道系 rq 直接查 → 匹配 rq≈A·e
        // → 屏幕 rd=R^T·A·e = 设计锚定位 (推导: A·e(猎户)≈rq(yaw0,pitch13)
        // ✓ T_eq=M0⁻¹·Tw·M0 原设计)。
        float azS = atan2(rq.x, rq.z);
        float elS = asin(clamp(rq.y, -1.0, 1.0));
        float gxS = (azS / 6.2831853 + 0.5) * 512.0;
        float gyS = (elS / 3.14159265 + 0.5) * 256.0;
        // #2795: 循环不变量外提 (原每候选重算 — 候选循环内 radPerPx 恒定)
        float radPerPx = max(fovHr / max(imageDisp.x, 1.0),
                             fovV / max(imageDisp.y, 1.0));
        [unroll] for (int dyS = -1; dyS <= 1; dyS++) {
            [unroll] for (int dxS = -1; dxS <= 1; dxS++) {
                uint cx = (uint)((int)floor(gxS) + dxS) & 511u;
                int  cyi = (int)floor(gyS) + dyS;
                if (cyi < 0 || cyi > 255) continue;
                uint2 sc = starCell[cyi * 512 + cx];
                uint cnt = min(sc.y, 64u);
                [loop] for (uint k = 0; k < cnt; k++) {
                    uint si = (sc.x + k) * 2u;
                    float4 sd = starBuf[si];       // dir_eq.xyz, mag (锚定域)
                    float mag = sd.w;
                    // #13719 (风主令): 中特效星数减半 (mag≤11.8), 低特效
                    // 1/4 (mag≤6.3), 高档全量禁妥协
                    if (aqMode < 1.5) { if (mag > 6.3) continue; }
                    else if (aqMode < 2.5) { if (mag > 11.8) continue; }
                    // 星等→点尺寸: 亮骨干段光斑放大 (σ→1.3px 级) — 光晕
                    // 尺寸是单像素微星无法模仿的区分器 (#风主: 星座恒星被
                    // 微星海淹没不可辨 = "星座没显示"; 4c0fdbab 微星让位
                    // 被 ad14627f/0ba41ece 提升层(峰值10.5)反超骨干(7-8)
                    // 破坏后重建压制关系)。分段: mag<2.5: 1.30→0.95px,
                    // 暗段 0.95→0.55px (2.5 处连续)
                    float sigPx = (mag < 2.5)
                        ? lerp(1.30, 0.95, saturate((mag + 1.5) / 4.0))
                        : lerp(0.95, 0.55, saturate((mag - 2.5) / 3.5));
                    // #3032 (风主令#15359): 星斑跟随图片缩放 — 旧 min(1,
                    // dh/512) 基准过低, 512~2160 中小图 σ 恒原最大 = 小图
                    // 占比过大突兀。改与 #2887 密度体系同基准 saturate(
                    // dh/2160) (4K=满尺寸封顶: 大图仍原最大像素数, 星斑∝
                    // 显示px 与星数∝px² 同构), 缩图线性跟随不提前钉死;
                    // 下限 σ=0.25px (σ 单位=显示像素): 高斯能量集中于
                    // 单个显示像素内 (邻像素 exp(-8)≈0.3% 不可见) = 星点
                    // 最小 1 像素, 到底后恒 1px 不再膨胀
                    sigPx = max(sigPx * saturate(imageDisp.y / 2160.0), 0.25);
                    // #13708-1 (风主令): 星空强度→大小 线性 (2.0=基准,
                    // 0=25%): scale=0.25+0.375·starInt
                    sigPx *= 0.25 + 0.375 * starInt;
                    // #13708-6 hover 星座联动: 尺寸+30% 亮度+30% (旧 σ×2 过大)
                    float ampK = 1.0;
                    if (hoverCon > 0.5 && hoverCon < 88.5) {
                        float4 mtH = starBuf[si + 1u];   // w=星座idx+1 (0=无)
                        if (abs(mtH.w - hoverCon) < 0.5) { sigPx *= 1.3; ampK = 1.3; }
                    }
                    // 远星剔除: 粗筛=角域弦长 (每px角当量取两轴最大=保守上界)
                    float rMaxPx = 2.1 * sigPx;
                    float3 dvS = rq - sd.xyz;
                    float chord2 = dot(dvS, dvS);
                    float cMax = rMaxPx * radPerPx;   // #2795 radPerPx 已外提
                    if (chord2 > cMax * cMax) continue;
                    // #2887 (风主令#14642): 星表星屏幕密度门控 — 星数∝显示
                    // px² (缩图只留骨干亮星, 低分辨率暗星拥挤不可辨物理语义)。
                    // 骨干星 (mag≤4.5, 星座连线) 豁免恒渲染; 暗星按方向哈希
                    // rank 均匀保留 A 比例 (星数精确∝A, 无星等分布假设;
                    // CPU hover skyAstroHitTest 同式同步 — 两端同值 sd)
                    if (mag > 4.5 && skHash12(float2(
                            sd.x * 127.1 + sd.z * 311.7,
                            sd.y * 269.5 + sd.z * 183.3)) > dsA) continue;
                    // #13708-1 屏幕px域精确距离: wd=Rᵀ·sd → uv (skImageUVToRay
                    // 精确逆, 与星点渲染同式) → 显示px — 任意画面比例/仰角恒圆
                    // (旧 east/north 切向×kAniso 角域近似 = 扁图椭圆根因)
                    float3 wd = float3(dot(sd.xyz, float3(rotM0.x, rotM1.x, rotM2.x)),
                                       dot(sd.xyz, float3(rotM0.y, rotM1.y, rotM2.y)),
                                       dot(sd.xyz, float3(rotM0.z, rotM1.z, rotM2.z)));
                    float2 uvS = float2(0.5 + atan2(wd.x, wd.z) / fovHr,
                                        horizonV - asin(clamp(wd.y, -1.0, 1.0)) / fovV);
                    float sxP = (iuv.x - uvS.x) * imageDisp.x;
                    float syP = (iuv.y - uvS.y) * imageDisp.y;
                    float d2px = sxP * sxP + syP * syP;
                    if (d2px > rMaxPx * rMaxPx) continue;
                    // rgb 色卡 — 弦长剔除后加载 (~99% 候选被剔,
                    // SB 加载是深夜 sky pass 主要成本之一)
                    float4 mt = starBuf[si + 1u];
                    // 星等→HDR 强度; #风主十二轮: 整体×2
                    // #9656七轮 (#风主: 预定义星座没有正确显示): 实测锚定
                    // 位置正确但腰带三星 (mag1.7-2.23) 峰值仅 20-55/255 =
                    // 星座骨干暗淡不可辨 = "星座没显示"观感根因 (与微星
                    // 混淆, 图案不可读)。星等斜率分段 (层次压缩换可读性):
                    // 骨干段 mag<2.5 每等×1.35 / 暗段每等×1.7 (2.5 连续)
                    // #9656八轮: 基点 12→18 — 微星提升层 (0ba41ece 峰值
                    // ~10.5) 反超骨干 (7-8) = 星座淹没根因; ×1.5 重建
                    // 0..2px 邻域全面压制 (≥1.2x) 且补偿 σ 放大的能量摊薄
                    float amp = (mag < 2.5)
                        ? 18.0 * exp2(-mag * 0.475)
                        : 18.0 * exp2(-2.5 * 0.475) * exp2(-(mag - 2.5) * 1.176);
                    amp *= ampK;   // #13708-6 hover 星座亮度+30%
                    float g = d2px / (2.0 * sigPx * sigPx);   // σpx 屏幕域
                    float core = exp(-g) + 0.15 * exp(-g * 1.0);
                    // 亮星闪烁: 低频独立 (亮星视宁静度高, ±20%更慢)
                    float h = frac(mag * 13.73 + 0.31);
                    float hTw = frac(h * 7.13);
                    float twA = 0.80 + 0.20 * sin(time * (0.23 + 0.71 * h) + hTw * 71.3)
                                            * sin(time * (0.41 + 0.63 * hTw) + h * 19.7);
                    float tw = lerp(1.0, twA,
                                    0.40 * horizExt * lerp(0.15, 1.0, saturate(cloudCov)));
                    // 真实光谱色卡: 乘性 γ 增强 (#13708 风主令: 蓝/橙可辨 —
                    // 旧居中对称 0.5+(rgb-0.5)k 在窄色域(0.55-1)上高通道恒
                    // 撞饱和上限 = 蓝星被拉平成白); rgb^2.2 白星(≈1)不变,
                    // 彩色星差分加深: 橙(1,0.83,0.71)→(1,0.66,0.46),
                    // 蓝白(0.82,0.9,1)→(0.65,0.79,1); ±6% 抖动自然色散
                    float3 jit = 0.94 + 0.06 * float3(skHash12(float2(mag, si) * 71.3),
                                                      skHash12(float2(si, mag) * 47.9),
                                                      skHash12(float2(mag + si, si) * 29.7));
                    float3 tint = pow(saturate(mt.rgb), 2.2) * jit;
                    // #13708 (风主令: 恒星按数据渲染颜色): 亮部色保软滚降 —
                    // 星点 HDR 核心 9-18 直接进 ACES = 肩部全饱和洗白
                    // ("全白"根因); 最大通道软钳 1+(lum-1)·0.05, 色比
                    // (tint) 完整保留 → 核心微白+晕环全色, 暗星零影响
                    float3 sc = tint * core * amp * tw;
                    float scMax = max(sc.r, max(sc.g, sc.b));
                    if (scMax > 1.0)
                        sc *= (1.0 + (scMax - 1.0) * 0.05) / scMax;
                    col += sc;
                }
            }
        }
    }
    // ── #2793 星座连线 (风主令#13708: 纯GPU + 500fps): CPU 每帧投影一次
    //    (Rᵀ·sd → uv, 与星点渲染/连线端点同式同源) → 段表+tile CSR;
    //    像素只查本瓦片线段 (1 次 CSR load + 本瓦片数段距离计算),
    //    夜间/地平线消光/云遮/浊雾与星点同链继承 (本返回值经
    //    brightK·night²·horizExt + 合成端 astroExt·occ)。
    //    粗细上限 1.1px (#13708-7: 旧 2.2px 过粗减半) ──
    if (lineCon > 0.5) {
        uint2 grid = conTile[0];                     // (gx, gy)
        uint gx = grid.x, gy = grid.y;
        uint tx = (uint)(saturate(iuv.x) * (float)gx);
        uint ty = (uint)(saturate(iuv.y) * (float)gy);
        if (tx >= gx) tx = gx - 1u;
        if (ty >= gy) ty = gy - 1u;
        uint2 tc = conTile[1u + ty * gx + tx];
        float lineSum = 0.0;
        [loop] for (uint k = 0; k < tc.y; k++) {
            uint si = conRef[tc.x + k] * 2u;
            float4 A = conSeg[si];
            float4 B = conSeg[si + 1u];
            // 显示 px 域点到线段距离 (与星点 σpx 同域)
            float2 abPx = (B.xy - A.xy) * imageDisp;
            float2 pAPx = (iuv - A.xy) * imageDisp;
            float h = saturate(dot(pAPx, abPx) / max(dot(abPx, abPx), 1e-6));
            float dist = length(pAPx - h * abPx);
            float w = saturate(1.0 - dist / 1.1);
            lineSum += w * w * B.z;                  // B.z=两端点可见度min
        }
        col += float3(0.55, 0.72, 1.0) * (lineSum * 0.55);
    }
    // ── 4行星 (金星/火星/木星/土星): CB 世界方向(含天球旋转), 圆盘+光晕
    //    不闪 (角直径大, 湍流平均) ──
    {
        static const float3 kPCol[4] = {
            float3(1.00, 0.96, 0.88),   // 金星 暖白
            float3(1.00, 0.58, 0.40),   // 火星 红
            float3(1.00, 0.94, 0.82),   // 木星 米白
            float3(1.00, 0.90, 0.66),   // 土星 金黄
        };
        float4 pl[4] = { planet0, planet1, planet2, planet3 };
        [unroll] for (int pi = 0; pi < 4; pi++) {
            float3 dvP = rd - pl[pi].xyz;
            // 粗筛: 角域弦长 (光晕半径 ~8px 等效角, 两轴每px角当量最大)
            // #风主十轮: 行星同恒星 ≤6px — σ=1.4px (边界 3px 半径)
            float radPerPxP = max(fovHr / max(imageDisp.x, 1.0),
                                  fovV / max(imageDisp.y, 1.0));
            float cMaxP = 8.0 * radPerPxP;
            if (dot(dvP, dvP) > cMaxP * cMaxP) continue;
            // #13708-1 屏幕px域精确圆形 (同星点段; 任意画面比例恒圆)
            float2 uvP = float2(0.5 + atan2(pl[pi].x, pl[pi].z) / fovHr,
                                horizonV - asin(clamp(pl[pi].y, -1.0, 1.0)) / fovV);
            float sxPp = (iuv.x - uvP.x) * imageDisp.x;
            float syPp = (iuv.y - uvP.y) * imageDisp.y;
            float d2p = sxPp * sxPp + syPp * syPp;
            // #13708-3 行星σ随显示尺寸同缩 (与星点段同式);
            // #13708-1 星空强度→大小线性同星点 (2.0=基准, 0=25%);
            // #13725: min 封顶 — 缩小跟随, 放大不超 100% 基准
            // #2887 风主令: 行星跟随图片缩放 (去 #13725 min封顶 — 放大也
            // 变大; 恒星σ封顶不变=背景前景层级); 0.21=两轮减半×0.3基准
            float sigP = 0.21 * (imageDisp.y / 512.0)
                       * (0.25 + 0.375 * starInt);
            float g = d2p / (2.0 * sigP * sigP);
            float core = saturate(1.0 - g * 0.5) * 1.5;  // plateau 圆斑 (缩面积提亮度)
            float halo = exp(-g * 0.55) * 0.25;
            col += kPCol[pi] * (core + halo) * pl[pi].w;
        }
        // ── #2887 木/土星环 (真实特征): 土星 C暗环(1.24-1.53R)/B主环
        //    (最亮1.53-1.95R)/卡西尼缝(1.95-2.03R)/A环(2.03-2.27R)/
        //    恩克缝(@2.21R), 水冰亮暖白; 木星主环1.72-1.81R极暗(尘埃)。
        //    几何: 环法向n(CB r24/r25与行星同链挂天球) → 屏幕椭圆:
        //    短轴=n屏幕切向投影, 压缩率=|n·p̂|(侧对成线/正对成圆);
        //    盘基准=行星core斑半径2σ, 半径比例=真实值 ──
        {
            float4 rgs[2] = { r24, r25 };
            static const int rgPi[2] = { 2, 3 };        // 木/土 (kPCol同序)
            static const float3 rgCol[2] = {
                float3(0.70, 0.60, 0.52),               // 木: 暗红灰尘埃
                float3(0.96, 0.93, 0.86),               // 土: 亮暖白水冰
            };
            // 土星: 风主令两级×0.2 (1.05→0.042); 木星: 窄带视觉积分低,
            // 0.16看不出效果→0.3 (窄环×暗于行星, 保持真实暗窄特征可辨)
            static const float rgAmp[2] = { 0.09, 0.042 };  // 木0.3×0.3/土两级×0.2 (风主令)
            [unroll] for (int ri = 0; ri < 2; ri++) {
                if (rgs[ri].w < 0.5) continue;
                int pi = rgPi[ri];
                float4 plR = pl[pi];
                float3 dvP = rd - plR.xyz;
                float radPerPxP = max(fovHr / max(imageDisp.x, 1.0),
                                      fovV / max(imageDisp.y, 1.0));
                // 环自尺度 (px): 行星光点仅~2σ≈2px, 真实比例环直径~10px
                // = 视觉不可辨 (#2887首版教训); 环系放大到可见尺寸,
                // 径向比例结构保持真实 (土星外缘2.27R/木星1.81R)
                float ringK = imageDisp.y / 512.0;             // 跟随缩放(去封顶, 与行星同)
                float ROut = ((ri == 1) ? 1.35 : 0.675) * ringK; // 环外缘 px (风主令×0.3, 随行星0.21σ)
                float cMaxR = (ROut + 2.0) * radPerPxP;        // 粗筛: 外缘+余量
                if (dot(dvP, dvP) > cMaxR * cMaxR) continue;
                float2 uvP = float2(0.5 + atan2(plR.x, plR.z) / fovHr,
                                    horizonV - asin(clamp(plR.y, -1.0, 1.0)) / fovV);
                float2 dPx = (iuv - uvP) * imageDisp;
                float3 p = normalize(plR.xyz);
                float3 n = normalize(rgs[ri].xyz);
                float cosI = abs(dot(n, p));
                float2 uvN = float2(0.5 + atan2(n.x, n.z) / fovHr,
                                    horizonV - asin(clamp(n.y, -1.0, 1.0)) / fovV);
                float2 dSv = (uvN - uvP) * imageDisp;   // n屏幕切向分量
                float lenN = length(dSv);
                float dL, dS;
                if (lenN < 1e-4) {          // n∥p̂ 环正对: 圆
                    dL = dPx.x; dS = dPx.y;
                } else {
                    float2 eS = dSv / lenN; // 短轴单位 (px域)
                    float2 eL = float2(-eS.y, eS.x);
                    dS = dot(dPx, eS) / max(cosI, 1e-3);   // 还原真实短轴
                    dL = dot(dPx, eL);
                }
                float rr = sqrt(dL * dL + dS * dS);
                // ρ = 真实半径比例 (r → R单位): 土星环系 1.1~2.31R,
                // 木星主环 1.72~1.81R (真实结构)
                float rho = rr / ROut * ((ri == 1) ? 2.27 : 1.81);
                float prof = 0.0;
                if (ri == 1) {  // 土星: C/B/卡西尼缝/A+恩克缝 (smoothstep软化)
                    float cC = smoothstep(1.17, 1.27, rho) *
                              (1.0 - smoothstep(1.48, 1.58, rho));
                    prof += 0.32 * cC;
                    float cB = smoothstep(1.49, 1.58, rho) *
                              (1.0 - smoothstep(1.89, 1.99, rho));
                    prof += 1.00 * cB;
                    float cA = smoothstep(1.99, 2.07, rho) *
                              (1.0 - smoothstep(2.23, 2.31, rho));
                    prof += 0.74 * cA;
                    // 恩克缝 (A环内 @2.21R): 高斯凹口
                    prof -= 0.74 * cA * 0.7 * exp(-(rho - 2.21) * (rho - 2.21) * 550.0);
                } else {        // 木星: 薄主环 (真实1.72-1.81R; 7.5px外缘
                                // 下窄带积分低, 展宽+提亮到可辨=0.3)
                    prof = 0.9 * smoothstep(1.52, 1.68, rho) *
                           (1.0 - smoothstep(1.92, 2.08, rho));
                }
                col += rgCol[ri] * (prof * rgAmp[ri]) * plR.w;
            }
        }
    }
    {
        // Undo kStarAlign, then rotate J2000 into Galactic coordinates.
        float3 eq = mul(rq, float3x3(
             0.993717, -0.104444, 0.040219,
             0.050916,  0.741887, 0.668589,
            -0.099668, -0.662341, 0.742544));
        float band = 0.0;
        float sinLat = dot(eq, float3(-0.86766615, -0.19807637, 0.45598378));
        [branch] if (intensity > 0.3 && abs(sinLat) < 0.382684) {
            float gx = dot(eq, float3(-0.05487556, -0.87343709, -0.48383502));
            float gy = dot(eq, float3( 0.49410943, -0.44482963,  0.74698224));
            // 4096 x 512 strip, 16 wrap texels on either side. Preserve the
            // angular scale of the dust lanes and the positions of catalogue stars.
            float2 uv = 0.5 + float2(atan2(gy, gx) * (2048.0 / 4128.0),
                                    -asin(sinLat) * 4.0) / SKY_PI;
            float lod = max(0.0, log2(2048.0 / (SKY_PI * pxPerRad)) - 0.35);
            float3 flux = milkyMap.SampleLevel(samp, uv, lod).rgb;
            flux *= flux;
            float gate = saturate((intensity - 0.3) / 1.7);
            band = dot(flux, float3(0.213, 0.715, 0.072)) * gate;
            col += flux * (0.72 * gate);
        }
        // ── #2100 全天微星: 白噪声星表桶查找 (#9656 格子纹终局) ──
        // 格子hash各变体"每格一星"拓扑=格子纹根源, 柏林噪声密度受限;
        // 白噪声球面均匀星表 (C++ 生成 t8/t9) = 位置完全去相关, 数学上
        // 无格子结构。rank 门控 = 星等密度语义: 亮星先现, starIntensity
        // 拉高见更多暗星 (星距 ~8px→~3.2px); 亮度=rank 幂律固定分布。
        // 桶 256x128 (赤道系 equirect), 星点 σ0.55px 跨桶 → 3x3 邻桶查询
        {
            // #9656六轮 (风主: 单像素恒星密度要跟随星空强度变化): 旧斜率
            // 1.1 使 densG 在 intensity=1.41 即饱和 → 实测 si 1.4→2.0 星峰
            // 零变化 (7564→7546); 滑条范围 0~2, 斜率 1/1.5 → 0.5..2.0 全段
            // 线性且 si=2.0 恰满密度:
            // si=1: 28% / 1.4: 51% / 2.0: 85%
            // #9888 (风主: 微星太多太亮): 密度×0.3 — 系数 0.85→0.255,
            // si=2.0 满密度 85%→25.5%
            float densG = saturate((intensity - 0.5) * 0.667);   // 0.5零点: 低强度也有星
            // (#10929②二轮 风主令: ÷10过稀"不能几乎没有") 中低档微星
            // 密度 ÷10→÷5 (0.0255→0.051, 满密度 2.55%→5.1%): 星座骨干星表
            // (t6)与银河不受影响, 微星海让位 — UHD620 深夜微星桶查找是
            // sky pass 主要剩余成本, 减量同时保住性能预算
            float microK = (aqMode < 2.5) ? 0.051 : 0.255;
            float bandGate = saturate(1.0 - band * 3.0);
            if (densG > 0.01 && bandGate > 0.01) {
                // #2887 (风主令#14642): 微星数∝显示px面积 — keep=
                // microK·densG·A (rank 均匀分布: 消费端 sd.w≥rankGate 的
                // 保留比例=keep ∝A; A=1 与原密度逐位一致)
                float rankGate = 1.0 - microK * densG * dsA;
                // #13708 (风主令): 低特效微星密度 1/8, 中特效 1/4 (高档不动)
                if (aqMode < 1.5) rankGate *= 0.125;
                else if (aqMode < 2.5) rankGate *= 0.25;
                float azC = atan2(rq.x, rq.z);
                float elC = asin(clamp(rq.y, -1.0, 1.0));
                float gx = (azC / 6.2831853 + 0.5) * 2048.0;
                float gy = (elC / 3.14159265 + 0.5) * 1024.0;
                float sgMs = 0.55 / pxPerRadC;         // 单像素星 σ (恒定密度域)
                float pxCh = 0.5 / pxPerRadC;          // 0.5px 弦长门控 (循环不变量外提)
                // #2100六轮 autoCycle滑动闪烁根修 (#风主: 自动昼夜循环时单像素
                // 恒星严重闪烁): 旧欧氏 0.5px 门控 = "最近像素"实现, 但星滑向
                // 像素角落 (对角 0.707px) 时必然 >0.5px 熄灭 → 天球旋转 0.34px/帧
                // 下星沿路径周期性熄灭复亮 ≈3Hz = "严重闪烁"。改分量式 round
                // 门控 (屏幕 x/y 各 |d|<0.5px): 唯一像素语义保持 (无双像素哑铃=
                // 十三轮格子纹修复保持), 角落星不灭 (密度 ×0.79→×1.0 恢复),
                // 滑动跨像素边界瞬间两像素分量距对称 (0.5,dy) → 亮度连续交接
                // 无跳变。屏幕轴投影: east/north 切向 (像素级常量, 一阶角近似)
                float3 eE = float3(rq.z, 0.0, -rq.x);
                eE /= max(length(eE), 1e-5);
                float3 eN = cross(eE, rq);
                [unroll] for (int dyC = -1; dyC <= 1; dyC++) {
                    [unroll] for (int dxC = -1; dxC <= 1; dxC++) {
                        uint cx = (uint)((int)floor(gx) + dxC) & 2047u;
                        int  cyi = (int)floor(gy) + dyC;
                        if (cyi < 0 || cyi > 1023) continue;
                        uint2 sc = microCell[cyi * 2048 + cx];
                        uint cnt = min(sc.y, 16u);
                        [loop] for (uint k = 0; k < cnt; k++) {
                            uint si = (sc.x + k) * 2u;
                            float4 sd = microBuf[si];       // dir_eq.xyz, rank
                            if (sd.w < rankGate) continue;
                            // #风主九轮: 屏幕空间严格单像素 — 无视窗口
                            // 缩放/分辨率; #风主十三轮格子纹根修: 旧 1px
                            // 弦长门控在星中心近像素边界时同时点亮相邻
                            // 2 像素 (横界→横哑铃/角→对角) = 大量星的
                            // 0°/90°/45° 方向偏好 = 方格纹 (实测 NND 方向
                            // 直方图峰/中位 1.63>1.6 阈值)。
                            // #2100六轮: 欧氏0.5px门控→分量式round (见上注释)
                            float3 dvM = rq - sd.xyz;
                            float dPx = dot(dvM, eE) * pxPerRadC;
                            float dPy = dot(dvM, eN) * pxPerRadC;
                            if (abs(dPx) >= 0.5 || abs(dPy) >= 0.5) continue;
                            // tint/闪烁相位 — 弦长+rank 剔除后加载
                            // (候选 ~5.6 星/像素, ~99% 在此之前被剔)
                            float4 mtM = microBuf[si + 1u];
                            // #2100四轮 亮度随机感知化: 旧 pow4 经 ACES 低端压缩+
                            // 夜空背景地板, 可见大部队挤 66-84/255 窄带 (实测
                            // p25-p75 极差比 1.27 = "完全一样亮度"观感)。
                            // pow4→pow3: 中段星 ×2-3 (中位 79→~105), 顶星不变
                            // (rank1 amp 恒 2.7·j, 骨干让位保持) + 独立hash
                            // 门控亮度提升层 (~27%星 0..3.2·rank^1.4)
                            // #9656七轮 (风主: 差异还是太小): 抖动带宽
                            // 0.25-2.05 (8:1) → 0.12-2.40 (20:1, 暗星压进背景
                            // 亮星拉开); 提升层门 0.45-0.85→0.40-0.88 (~35%星)
                            // 幅度 3.2→4.0 (双峰分布更明显)
                            // #9656八轮 (风主: 单像素恒星太亮): bM 整体
                            // ×0.66; #9888 ×0.33 — 均无效: 星值 0.3-3.5 处
                            // ACES 肩部 (0.3→0.44, 3.5→0.93), 减半经 tonemap
                            // 仅降 5-10% (实测星峰 243→230, p50=187/255)。
                            // #9943 根修: 整体迁入 ACES 线性区 — ×0.055
                            // (实测全链增益校准): 中位星 187→~85, p90
                            // 232→~150, 顶星骨干 ~200 (锚点保留), 20:1
                            // 带宽分布在线性区真实可见 (层次不再被肩部压平)
                            float hB = skHash12(float2(mtM.y, si) * 37.1);
                            float bM = (pow(sd.w, 3.0) * 2.7 * (0.12 + 2.28 * hB)
                                     + smoothstep(0.40, 0.88,
                                         skHash12(float2(si, mtM.y) * 53.7))
                                       * pow(sd.w, 1.4) * 4.0) * 0.055;
                            float twM = 0.8 + 0.2 * sin(time * (0.9 + mtM.y)
                                                       + mtM.y * 71.3);
                            // 色温四档全谱 (#2100四轮: 旧链暖门 mtM.x>0.8 太窄
                            // → 可见暖星仅2%, ACES+蓝背景洗白暗暖星 = "完全
                            // 一样颜色"): 深蓝/蓝白/暖金/橙红 25/25/28/22%,
                            // 暖类饱和加深 (star flux>~90 后类色压过背景),
                            // 仅 rank>0.85 亮星趋白 (视锥显色特性保留)
                            // #9656七轮 (风主: 饱和度太低): 四档深度饱和 —
                            // 深蓝 G 0.66→0.50 / 暖金 B 0.55→0.40 / 橙红
                            // G 0.55→0.42 B 0.28→0.18; 趋白门收紧 rank
                            // 0.85→0.90 且幅度 0.7→0.6 (更多星保持彩色)
                            float3 tM = (mtM.x < 0.25) ? float3(0.30, 0.50, 1.00)
                                      : (mtM.x < 0.50) ? float3(0.75, 0.88, 1.00)
                                      : (mtM.x < 0.78) ? float3(1.00, 0.78, 0.40)
                                                       : float3(1.00, 0.42, 0.18);
                            tM = lerp(tM, 1.0, saturate((sd.w - 0.90) * 3.5) * 0.6);
                            col += tM * bM * twM * bandGate;
                        }
                    }
                }
            }
        }
    }
    // #风主七轮: starIntensity = 密度语义 — >1 只加星数不加亮度;
    // ≤1 保留压暗 (阴雨/月光天气预设)
    float brightK = min(intensity, 1.0);
    return col * brightK * night * night * horizExt;
}

// #13708-1 世界方向 → 图片uv (skImageUVToRay 精确逆; 星点/连线/行星同式)
float2 skDirToUV(float3 wd) {
    float fovH = 2.0 * atan(tan(fovV * 0.5) * max(aspect, 1e-4));
    return float2(0.5 + atan2(wd.x, wd.z) / fovH,
                  horizonV - asin(clamp(wd.y, -1.0, 1.0)) / fovV);
}

// 光球层：覆盖率只负责轮廓 AA，亮度由球面视角和分波段临边昏暗决定。
float3 sunPhotosphere(float r, float radiusPx, float rayY, float horizonPx, float haze) {
    float aa = 0.75 + radiusPx * (0.012 + 0.12 * haze);
    float distPx = r * radiusPx;
    if (distPx > radiusPx + max(aa, 2.5) || horizonPx <= -0.75) return 0.0;

    float cover = smoothstep(-aa, aa, radiusPx - distPx);
    float limb = 1.0 - sqrt(saturate(1.0 - r * r));
    float3 profile = 1.0 - limb * (float3(0.41, 0.52, 0.65) + 0.14 * limb);
    // 小于数个像素时以光球面积和平均临边亮度归一化像素滤波核。
    if (radiusPx < 1.8) {
        float variance = 0.24 + 0.22 * radiusPx * radiusPx;
        float flux = 0.5 * radiusPx * radiusPx / variance * exp(-0.5 * distPx * distPx / variance);
        float3 filtered = flux * float3(0.84, 0.80, 0.76);
        profile = lerp(filtered, profile * cover, smoothstep(0.75, 1.8, radiusPx));
    } else {
        profile *= cover;
    }

    // 逐视线算气团：散射场封顶 12，直射光在最后几度仍有垂直色差。
    float y = max(rayY, 0.0);
    float3 beam = skSunViewHue(y, turbidity) * skSunLum(skSunTransmit(y, turbidity));
    beam *= exp(-skTauRayleigh * max(skAirMass(y) - 12.0, 0.0));
    float visibility = smoothstep(-0.75, 0.75, horizonPx) * (1.0 - smoothstep(5.0, 9.0, turbidity));
    return beam * profile * (lerp(5.6, 9.0, skDuskAmt(y)) * visibility);
}

// LROC reflectance and LOLA slopes in orthographic near-side projection.
float4 lunarSample(float2 offset, float rPx) {
    float dist = length(offset);
    float edge = 1.0 - smoothstep(-0.95, 0.95, dist - rPx);

    float2 p = offset * float2(1, -1) / max(dist, rPx);
    float3 N = float3(p, sqrt(saturate(1.0 - dot(p, p))));
    float lod = max(0.0, log2(384.0 / rPx));
    float3 data = lunarMap.SampleLevel(samp, 0.5 + p * float2(0.5, -0.5), lod).rgb;
    float2 slope = (data.gb * 255.0 - 128.0) / 300.0;
    float3 east = float3(N.z, 0, -N.x) / max(length(N.xz), 1e-4);
    float3 north = cross(N, east);
    float3 normal = normalize(N + slope.x * east + slope.y * north);
    float angle = (moonPhase - 0.5) * (2.0 * SKY_PI);
    float3 light = float3(-sin(angle), 0.0, cos(angle));
    float incidence = dot(normal, light);
    float mu = max(normal.z, 0.01);
    float mu0 = saturate(incidence);
    // Lommel-Seeliger scattering keeps the full moon bright up to the limb.
    float scatter = 2.0 * mu0 / (mu + mu0);
    float penumbra = max(0.0046, 0.55 / rPx);
    float visibility = smoothstep(-penumbra, penumbra, incidence);
    float earthshine = 0.025 * (0.5 - 0.5 * light.z);
    float albedo = pow(saturate(data.r), 1.65) * 1.85;
    float radiance = albedo * (scatter * visibility + earthshine * (1.0 - visibility));
    return float4(radiance.xxx * edge, edge);
}

// Shared screen-space footprint for the lunar limb and atmospheric aureole.
float4 moonDisk(float2 iuv, out float3 glow) {
    float scale = imageDisp.y / max(fovV, 1e-3);
    float rPx = max(sin(radians(max(moonDiskSz, 0.2))) * scale, 1e-4);
    float2 offset = (iuv - skDirToUV(moonDir)) * imageDisp.xy;
    float d = length(offset) - rPx;
    float width = max(rPx, scale * radians(0.48));
    float4 disk = 0.0;
    glow = 0.0;
    [branch] if (d < 10.0 * width) {
        float h = max(d, 0.0) / max(width, 1e-4);
        float corona = 0.125 * exp(-h * 3.8);
        float halo = 0.072 / (1.0 + h * h * 0.45);
        glow = moonI * (corona * float3(1.0, 0.96, 0.89) + halo * moonColor * 4.0)
             * (1.0 - smoothstep(6.0, 10.0, h));
    }
    [branch] if (d < 1.5) {
        // Rotated subpixel grid filters both the silhouette and the terminator.
        float2 a = float2(0.375, 0.125);
        float2 b = float2(-0.125, 0.375);
        float4 sum = lunarSample(offset + a, rPx) + lunarSample(offset - a, rPx)
                   + lunarSample(offset + b, rPx) + lunarSample(offset - b, rPx);
        disk = float4(sum.rgb / max(sum.a, 1e-5), sum.a * 0.25);
        glow *= 1.0 - disk.a;
    }
    return disk;
}

// (#16140 距离/密度解绑) 可见云体视距 — 距离只承载大气透视 (Beer 洗白+雾色
// 混入), 浓度/遮挡/明暗保持云自身属性与距离无关。有效视距 = 可见散射内容的
// 加权距离 Σw·t/Σw; 平板几何下 t = y/rd.y → Σw·y/Σw = 层内可见高度 hVis ⇒
// dist = hVis/rd.y 与加权距离严格同构 (首云贴层底入射时 hf→0 退化为旧式
// 入射距离)。层内高度由 dome g/b 代理 (#3139) 重建: b/(g+b) = Σw·sF/Σw —
// sF=smoothstep(0,1,hf) 对低层压缩 (hf=0.1→sF≈0.03, 远端带正是低层) ⇒
// 需逆 smoothstep x = 0.5−sin(asin(1−2s)/3) 精确还原 hf (s=0.028→x=0.10),
// 否则低云底远端带距离被低估 5~10× = 雾洗不生效 = 厚饼根因。
// 旧式 distKm=cloudBaseF/rd.y 取层底入射距离: 云底→0 时全天空 distKm≡0 =
// 零大气透视, 距离把浓度/暗度/均匀度单调放大 = 「越远越密实厚饼状」。
float skCloudVisDistKm(float4 cl, float rdY) {
    float sFbar = cl.b / max(cl.g + cl.b, 1e-4);
    float hfVis = 0.5 - sin(asin(clamp(1.0 - 2.0 * sFbar, -1.0, 1.0)) / 3.0);
    float hVis = cloudBaseF + hfVis * 2.0 * (cloudAltM - cloudBaseF);
    return min(hVis / max(rdY, cloudGateY), skCloudFarKm * 1000.0) / 1000.0;
}

// 密实云芯的可见透射 T → T³，薄缘保持原值。预乘散射与遮挡同乘 1+T+T²。
// 仅用于天空合成和云隙光，场景投影仍读取原始光学遮挡。
float4 cloudBody(float4 cl, float solid) {
    float tr = 1.0 - saturate(cl.a);
    return cl * (1.0 + solid * smoothstep(0.08, 0.48, cl.a) * tr * (1.0 + tr));
}

float sunCloudA(float3 rd, float solid) {
    // 与主合成完全同参数化 (advection 风偏移) = 遮挡与可见云逐点对齐;
    // 双线性 (光柱低频, 无需 B-spline)
    // (#3193) 回查高度 = 层几何常量 cloudAltM (与 ps_light 云影 CPU 端同源):
    // 逐方向内容高度 (旧 t20 hEff) 会把云图案自身注入投影高度 → 采样映射
    // 随内容起伏 = 云层水波样扭曲; 且与云影锚不同源 = 云影错位。
    float rdy = max(rd.y, 0.0002);
    float3 windV = float3(cloudWind2.x, 0.0, cloudWind2.y);
    float3 pBase = rd * (cloudAltM / rdy);
    float2 uv = skOctEncode(normalize(pBase - windV * ageShow));
    float4 cl = cloudTex.SampleLevel(samp, uv, 0);
    // (#3139十轮b) prev 域同式回查 + crossfade 混合 (与主合成同口径, 共用
    // hEff): 单域查询在轮换帧内容跳一周期演化 = 光柱光影层 4Hz 跳变
    // (风主#15900「低分辨率光影延迟错位抖动」残余根因)。prev 空窗
    // (首周期/重置) CPU 强制 cloudBlend=1 → 本分支不执行。
    if (cloudBlend < 0.999) {
        float2 uvP = skOctEncode(normalize(pBase
            - float3(cloudWindPrev2.x, 0.0, cloudWindPrev2.y) * agePrev));
        cl = lerp(cloudPrevTex.SampleLevel(samp, uvP, 0), cl, cloudBlend);
    }
    cl = cloudBody(cl, solid);
    // 雾化只改变云的出射亮度，不使远处的厚云透光。
    return saturate(cl.a) * smoothstep(0.0, cloudGateY, rd.y);
}

// 峰值归一的前向散射瓣，小角 HG 近似 (1 + θ²/σ²)^(-3/2)。
float sunLobe(float angle, float width) {
    float x = angle / width;
    float inv = rsqrt(1.0 + x * x);
    return inv * inv * inv;
}

// 日盘、近场泛光和气溶胶散射共用图片像素域；角直径与滚轮命中同源。
float3 solarRadiance(float2 iuv, float3 rd, float cloudOpacity, float layerT, float solid) {
    float radius = radians(clamp(sunDiskSize, 0.2, 30.0)) * 0.5;
    float pixel = max(fovV, 1e-3) / max(imageDisp.y, 1.0);
    float altitude = asin(clamp(sunDir.y, -1.0, 1.0));
    if (altitude < -radius - 0.06 || cloudOpacity >= 1.0 || layerT <= 0.0) return 0.0;

    float2 delta = (iuv - skDirToUV(sunDir)) * imageDisp * pixel;
    float angle = length(delta);
    float lowSun = 1.0 - smoothstep(0.0, 0.32, sunDir.y);
    float tau = skTauAerosol(turbidity);
    float haze = saturate(tau / 0.60);
    // 斜程气溶胶散射份额；直射消光由 skSunTransmit 单独计入。
    float airMass = min(skAirMass(max(sunDir.y, 0.0)), 12.0);
    float scattered = 1.0 - exp(-(tau + skAerosolFloor) * airMass);
    float scale = sqrt(radius / radians(0.675));
    // 近晕随光源展宽；宽瓣主要由大气决定，缩小日盘仍保留远场散射。
    float width = radius + radians(2.0 + 1.5 * scattered) * min(scale, 2.0);
    float wing = min(radians(10.0 + 8.0 * scattered) * lerp(1.0, scale, 0.35), radians(23.0));
    float reach = min(4.8 * wing, radians(74.0));
    float outside = max(angle - radius, 0.0);
    if (outside > max(reach, 2.5 * pixel)) return 0.0;

    // 折射梯度压扁贴近地平线的日盘；上缘和下缘各自穿过地平线。
    float height = radius * (1.0 - 0.14 * exp(-abs(altitude) / radians(1.6)));
    float r = length(delta / float2(radius, height));
    float horizonPx = (horizonV - iuv.y) * imageDisp.y;
    float trans = saturate(1.0 - cloudOpacity);
    float3 direct = sunPhotosphere(r, radius / pixel, rd.y, horizonPx, haze);
    direct *= trans * trans * smoothstep(0.0, 0.15, layerT);

    // 近场积分云隙光，远场平滑过渡到光源方向的云透射。
    float path = 1.0;
    [branch] if (cloudOn > 0.5) {
        path = 1.0 - sunCloudA(sunDir, solid);
        float shaftRange = min(2.0 * wing, radians(30.0));
        [branch] if (outside < shaftRange) {
            const int n = 6;
            float sum = path;
            [loop] for (int k = 1; k < n; ++k) {
                float t = (float)k / n;
                float3 dir = lerp(sunDir, rd, t * (0.4 + 0.6 * t));
                sum += 1.0 - sunCloudA(normalize(dir), solid);
            }
            path = lerp(sum / n, path, smoothstep(0.5 * shaftRange, shaftRange, outside));
        }
    }

    float visible = smoothstep(-height, height, altitude);
    float twilight = smoothstep(-height - 0.06, height, altitude);
    float blur = radius * radius / (radius * radius + 0.4 * pixel * pixel);
    float bloom = exp(-max(r * sqrt(blur) - 0.85, 0.0) * 2.9) * blur * visible;
    float aureole = sunLobe(angle, width) * visible;
    float veil = sunLobe(angle, wing) * twilight;
    float3 sunlight = skSunTransmit(max(sunDir.y, 0.0), turbidity);
    float3 scatter = sunlight * lerp(skAerosolTint, float3(1.0, 0.78, 0.55), lowSun);
    float core = (1.15 * bloom + 1.58 * aureole) * (1.0 - 0.65 * haze);
    float wide = (0.34 + 0.85 * scattered) * veil;
    float3 glow = sunlight * (core * path)
                + scatter * (wide * (0.18 + 0.82 * path * path));
    float fade = (1.0 - smoothstep(0.62 * reach, reach, outside))
               * smoothstep(-0.035, 0.01, rd.y);
    return direct + glow * (fade * trans * layerT);
}


// ----------------------------------------------------------------------------
// (#2341) 场景光照评分 (#9631) 已迁出至独立全屏 pass ps_light.hlsl:
// 旧实现光照在 ps_sky 内 + 天空合成 bbox scissor = 光照在 scissor 边缘
// 不连续 (夜间天际线以下暗带 + bbox 底边水平台阶)。现 frame() 在天空
// 合成前对 scene RT 全屏施加光照, 本 shader 的 sceneTex 已含光照。
// ----------------------------------------------------------------------------

float4 main(PS_IN i) : SV_Target {
    float4 scene = sceneTex.Sample(samp, i.uv);
    float2 iuv = pixelToImageUV(i.pos.xy);
    // (#3074) 图片域外像素 discard (不写 RT): #3072③ 光照生效时 ps_sky 全屏
    // 执行, 域外像素旧版 return scene = 读快照(可能陈旧的 letterbox 值)不透明
    // 写回主 RT — 快照/缓存任何失效路径漏检都会把旧画面整屏写回 = 滚轮缩放
    // 图片外围灰色残留反复复发的直接载体 (#3024三轮"写域=效果域"架构: 域外
    // 像素永不触碰, 主 RT 保持本帧清屏/ps_light 内容恒正确, 与快照协议解耦);
    // 同时省 4K letterbox 像素的采样+写回。skyLo 降分路径同步门控(全屏形态
    // 禁用, 见 dx11_sky.cpp) — discard 在 skyLo RT 上会保留旧帧内容, 上采样
    // blit 全屏铺回=残留经 skyLo 复发。
    if (any(iuv < 0.0) || any(iuv > 1.0)) discard;

    // #2191 布料变形场校正: 刚性反查 UV → 布料上真实 UV (mask/遮挡/rd
    // 全部用校正后 UV → 天空内容随全图布料晃动扭动; deformOn=0 布料
    // 未激活帧跳过, 与主图 deform 绑定状态同帧一致)
    if (deformOn > 0.5)
        iuv = deformWarpUV(deformBuf, iuv, (int)deformDiv);

    // #9656八轮 (风主: 天空mask没有严格对齐天空线框/线框有锐角mask没有):
    // 旧固定 blur 0.014 (≈20屏幕px) 对称羽化 = 天空渗出+锐角磨圆; 对齐 ocean
    // (a91a226f/70e3c876) 语义 — blur 半径由 edgeFade 控制, 且 blend 不对称:
    // mBlur<带下界 线框外 blend=0 严格零溢出。
    // #10112八轮: ef=0 也保留 1.5 texel 最小模糊基底 (mip=log2(1.5)≈0.58,
    // 三线性混 mip0/1) — mip 链修复后硬边档不再露底图/锯齿 (band 见行~920)
    float ef = saturate(edgeFade);
    float skBlurR = lerp(1.5 / 1024.0, 0.014, ef);
    float m = skMaskBlur(maskTex, sampMask, iuv, skBlurR);

    // 线框外 (及融合带的原图分量): sceneTex 已含 ps_light 全屏光照 (#2341)
    float3 sceneG = scene.rgb;
    if (m < 0.004) return float4(sceneG, scene.a);

    float3 rd = skImageUVToRay(iuv, horizonV, fovV, aspect);

    // ── 天空基底 (线性; 标定增益已烘焙于 skSkyRadiance/skSkyGain) ──
    // #2795: skSkyRadiance 解析链 (~300 ALU) → 天空辐射 LUT 查表 (257×129
    // 半球 yaw/pitch, 海洋反射链同款同帧参数 — ps_sky 消费上帧重建值, 大气
    // 慢变 1 帧滞后零感知)。回退解析: A=0 (LUT 未建) / 太阳强梯度邻域
    // (8°~12° 混合过渡，中心只取无日盘的大气场) / 深俯角域外
    // (rd.y<-0.84 即 asin<-1 超出 LUT pitch 行0, CLAMP 外推不可信)。
    float3 lin;
    {
        float4 lutV = skyRadLutTex.SampleLevel(samp, float2(
            frac(atan2(rd.x, rd.z) / 6.28318531 + 0.5) * (256.0 / 257.0),
            saturate((asin(clamp(rd.y, -1.0, 1.0)) + 1.0) / 2.57079637)
                * (127.5 / 129.0)), 0);
        float lutWeight = (lutV.a > 0.5 && rd.y > -0.84)
                        ? 1.0 - smoothstep(0.978, 0.99, dot(rd, sunDir)) : 0.0;
        if (lutWeight >= 1.0)
            lin = lutV.rgb;
        else
            lin = lerp(skSkyRadianceImpl(rd, sunDir, turbidity, moonI, moonColor, false),
                       lutV.rgb, lutWeight);
    }

    // 天体辐射 (云后合成 — #风主: 云覆盖率/密度拉满仍遮不住星空/太阳):
    // 旧版天体在云合成前直加 lin, 云合成 lin*(1-cloudA) 线性衰减对 HDR
    // 星值 (tonemap 高段压缩) 不彻底 = 拉满仍有星透出。现云合成后按
    // occ=(1-cloudA·1.2)^2.5 叠加: cloudA→1 时 occ→0 完全遮蔽
    float3 starsC = starField(rd, starInt, iuv);
    float4 moon4 = 0.0;
    float3 moonG = 0.0;
    if (moonI > 0.001) moon4 = moonDisk(iuv, moonG);

    // ── 体积云合成: C = base*T + L (#2873: L 由 dome 散射基 ×当帧光照重光照) ──
    // #9656三改: 回退358e7132 — ①删除[探针]遗留(图片左上角红色矩形=测试
    // 残留, 风主定罪) ②bicubic上采样回退双线性 (Catmull-Rom负权重在云alpha
    // 高梯度区产生方块状ringing+边缘光晕 = "云层严重倒退/无立体感"根因,
    // 未验收的观感变更违反规则16)
    float cloudA = 0.0;
    float solarCloudA = 0.0;
    float solarLayerT = 1.0;
    float solid = 0.0;
    // #2804/#2865 纯 trail 合成裁剪: 域外 dome 恒空 → 跳过双快照 B-spline 采样
    // (悬停激活 cloudOn 全天空 32 采样膨胀的性能优化, 数学等价)。开关由 CPU 按
    // **baked 内容镜像**判定 (r23.x): show 与 prev 都无天然云 + trail 域投影良定义
    // + 已过参数突变稳定窗。旧在此处用 cloudCov<=0.003 实时滑条判定 → 覆盖率下调
    // 瞬间把仍含云的 show 整段跳过 = 云层整体/部分被矩形硬切消失 (风主#14335①)。
    bool trailClip = cloudClipOn > 0.5 && r21.x <= r21.z &&
                     any(iuv < r21.xy || iuv > r21.zw);
    if (cloudOn > 0.5 && !trailClip) {
        // #2100 dome 架构: 云在 768² 八面体半球全景纹理 (参考 cloud_sky.gd),
        // 屏幕方向 → oct uv 采样 (屏幕端零 march); rd.y≤0 地平线下门控
        // #2100 advection: 快照冻结于各自 captureT — 合成端按
        // p_snap = p_now - wind·age 回查采样方向 (平板几何 p = rd·alt/rd.y,
        // 视距随仰角真实变化 = 近快远慢正确视差; wind·1.0 与 march 同标度)
        // → 漂移逐帧连续, 两快照各自对齐当前时刻 = crossfade 零重影,
        // 快照步进 ("2Hz跳变") 根治
        float domeGate = smoothstep(0.0, cloudGateY, rd.y);   // 云底低 → 门限放宽至贴地平线
        float2 dims;
        cloudTex.GetDimensions(dims.x, dims.y);
        // (#3139 体积锚根修) 回查/重投影锚平面 = 层体**中面** cloudAltM
        // (alt+0.5thick, CPU 填充): 厚层体积的重投影误差 = wind·age·|h−锚|/锚
        // — 锚=板底(旧 cloudBaseF)时层顶误差放大 thick/alt 倍 = 回退抖动
        // + crossfade 两态错位重影 = 阶段淡入淡出。锚=中面使误差对层体上下
        // 对称 (max=0.5thick/中面), 且 crossfade 把残差在整周期内插值平滑。
        // (#3193 水波样扭曲根修) 该锚必须是**与云内容无关的常量**: 旧 t20
        // 「逐方向等效高度场」(hf=b/(g+b) 的低频代理) 把云自身的密度/起伏
        // 结构注入投影高度 → 采样方向 = normalize(rd·h(rd)/rd.y − W·age) 的
        // 雅可比随 h 起伏翻转 (相邻云团 h 差 3~4 倍) = 云图案被自身平整版本
        // 揉皱, 且代理分辨率(可见带仅 ~7 texel)/各向异性 → 横向波纹状 →
        // 观感即「云层水波样扭曲」。视差修正的收益 (体积误差 55m) 远小于
        // 自参照形变的代价, 故回查高度统一取常量中面, 与 ps_light 云影 CPU
        // 端锚面 (cbLight 计算处同用 cloudAltM) 同源 → 云影与云不脱节。
        float rdy = max(rd.y, 0.0002);
        float3 windV = float3(cloudWind2.x, 0.0, cloudWind2.y);
        float3 pBase = rd * (cloudAltM / rdy);
        float2 cduv = skOctEncode(normalize(pBase - windV * ageShow));
        float2 uvw = cduv * dims - 0.5;
        float4 cl = 0.0;
        if (aqMode >= 2.5) {   // (#2316令1) 仅 High: 4×4 B-spline (原路径)。
        // ⚠️ #2281 I5 原条件 aqMode<1.5 写反 — 低档走了 B-spline 16 采样,
        // Mid/High 反走双线性 = 高档画质意外降级 5 天。修复 + 中低档
        // (Low 512²/Mid 768² dome)统一双线性: dome 降分后 B-spline 增益
        // 微弱, 采样 16→1 = 合成端上采样质量与档位联动
            // 双线性硬件 4 采样等价实现 (skBspline4x4), 采样 16→4
            cl = skBspline4x4(cloudTex, samp, uvw, dims);
        } else {
            // (#2316令1) 中低档: 双线性单采样 (dome 降分本糊, B-spline
            // 增益微弱; 采样 16→1, mask 内天空像素主成本项)
            cl = cloudTex.Sample(samp, cduv);
        }
        // 只有尚未进入上一张快照的新笔迹需要即时显示。消散和愈合始终随快照混合。
        float blendEff = cloudBlend;
        if (trailLiveOn > 0.5 && (r21.x > r21.z ||
            (all(iuv > r21.xy - 0.02) && all(iuv < r21.zw + 0.02)))) {
            float2 tuv = (skTrailRayC(rd) + 40960.0) * (1.0 / 81920.0);
            float2 age = trailLiveT.SampleLevel(samp, tuv, 0).ba;
            float2 fresh = 1.0 - smoothstep(0.0, 0.04, age - trailLiveWin);
            float2 tr = skTrailBs(trailLiveT, samp, tuv) * fresh;
            float m = saturate(max(tr.r * 2.0, tr.g));
            blendEff = max(blendEff, smoothstep(0.05, 0.55, m));
        }
        // #2100 时域混合: 前快照按自身年龄 advection 后 crossfade —
        // 两状态空间对齐, 残差仅剩形态演化 (风主"残影/2Hz跳变"根治)
        // (#3139) prev 回查用 prev 自己的冻结风 (与 prev 烘焙域同源):
        // 实时风在风滑条拖动期持续变 → prev 域(冻结风烘)回查错位 = 云位置
        // 偏移, 轮换时错位校正 = 移动回退抖动。
        if (blendEff < 0.999) {
            // (#3139) prev 回查: 与 show 共用同一常量锚面 cloudAltM → 两域
            // 采到的内容 = 场(0, rd·alt/y−W·now) 精确同一 = crossfade 零重影
            // 零摆动。windPrevV/agePrev 用 prev 自己的冻结域。
            float3 windPrevV = float3(cloudWindPrev2.x, 0.0, cloudWindPrev2.y);
            float2 puv = skOctEncode(normalize(pBase - windPrevV * agePrev))
                       * dims - 0.5;
            float4 cp = 0.0;
            if (aqMode >= 2.5) {   // (#2316令1) 仅 High: 4×4 B-spline (原路径)
                cp = skBspline4x4(cloudPrevTex, samp, puv, dims);   // 16→4 采样
            } else {
                // (#2316令1) 中低档: 双线性单采样 (crossfade 保留=快照步进平滑不回归)
                cp = cloudPrevTex.Sample(samp, skOctEncode(normalize(
                         pBase - windPrevV * agePrev)));
            }
            cl = lerp(cp, cl, blendEff);
        }
        // ── (#2873) 实时重光照: dome 存「与光源无关的散射基」, 光照色/相位/
        // 远距雾化用**当帧**太阳状态逐像素施加 ──
        // 旧式把 L 烘进 dome 纹理 → 太阳变更必须等整周期分块 march +
        // crossfade (~0.6s) 才显现 (风主#14446「移动太阳位置, 对应位置云层
        // 过600ms才被照亮」根因)。现 crossfade 只混合形态/光学基, 光照恒实时。
        // ⚠️ 与 ps_clouds main 累积式逐项同构 (r=Σw·beers(od), g/b=环境两基,
        //    a=遮挡); 光照常量取自 cloudLightTex (ps_clouds lightPack pass,
        //    skSkyRadiance/skSunTransmit/skHorizonColor 与天空背景同源)。
        // ⚠️ SV_Position=(x,y) 写行=y/列=x, 采样 uv=(u,v) 取 列=u/行=v —
        // pos(1,0)=(amb.g,amb.b,gnd.r,gnd.g) 在 uv(0.75,0.25);
        // pos(0,1)=(gnd.b,haze.rgb) 在 uv(0.25,0.75)。旧解包把两者写反 →
        // ambS=(ambR,gndB,hazeR) / atmoGnd=(hazeG,hazeB,ambG) / haze=(ambB,gndR,gndG)
        // = 云暗部绿调 + 远距雾色变暗 (风主#14452 天空云色两根因)。
        float4 lp0, lp1, lp2, lp3;
#ifdef LIT_VS
        // (#3959) 每帧常量 4 texel 由 vs_full_lit(LIT_CLOUD_LIGHT) VS 每顶点采一次
        // noperspective 插值传入 (4 顶点 vs 每像素 2.58M 次), 值逐位相同
        lp0 = i.cLit0; lp1 = i.cLit1; lp2 = i.cLit2; lp3 = i.cLit3;
#else
        lp0 = cloudLightTex.SampleLevel(samp, float2(0.25, 0.25), 0);
        lp1 = cloudLightTex.SampleLevel(samp, float2(0.75, 0.25), 0);
        lp2 = cloudLightTex.SampleLevel(samp, float2(0.25, 0.75), 0);
        lp3 = cloudLightTex.SampleLevel(samp, float2(0.75, 0.75), 0);
#endif
        float3 atmoSun = lp0.rgb;
        float3 ambS    = float3(lp0.w, lp1.x, lp1.y);
        float3 atmoGnd = float3(lp1.z, lp1.w, lp2.x);
        float3 hazeCol = lp2.yzw;
        // (#2873 风主令#14506①a) 层整体遮蔽系数 (ps_clouds cloudGloom): 太阳位于
        // 层**上方**且层厚/密/满铺 → 层下只剩逃逸通量 (满云≈0.02) ⇒ 天空几乎全黑;
        // 太阳在层下方 (黄昏) → 1 ⇒ 天空照常橙色、场景不被压黑。
        // 层下**所有**方向的天空背景都只被这份额逃逸通量照亮 (掠射视线即使穿不到
        // 层, 其气柱 airlight 的照明源也在层上; 缝隙方向看的是层后天空 → esc 里的
        // (1-coverage) 项已把它折回亮), 故整幅压暗而非只压掠射带。
        float gloomK = lp3.x;
        float sunTransK = lp3.y;   // 直射穿层透射 (cloudSunTrans, 无两流逃逸地板)
        solid = lp3.z;
        cl = cloudBody(cl, solid);
        // 光源方向 + 晨昏因子 (与 ps_clouds cloudLightTerms 同式: sunUp 宽过渡
        // -0.14→0.04, 云层海拔高日落后仍受照 ~10° #9625; duskRim #2524)
        float cSunUp = smoothstep(-0.14, 0.04, sunDir.y);
        float3 cL = (cSunUp > 0.5) ? sunDir : moonDir;
        float cDusk = (1.0 - smoothstep(0.06, 0.50, sunDir.y)) * cSunUp;
        // 相位 — 参考三叶 max (clouds.glsl L158-160, HG 未归一, 前向峰 0.8):
        // max(HG(0.6), HG(0.4-1.4·光源仰角), HG(-0.2)) — 太阳高中/后向叶主导
        // = 逆光云缘发光/向阳面亮, 太阳低前向叶主导 = 晨昏金边; + 银边窄叶
        // (g=0.92, 峰~24, ~8°半宽 = 贴云轮廓亮线, #风主: 太阳在云后云要有亮边;
        // #2524 太阳越低×1→×4.5, 夜间 duskRim→0 回落 ×1)。相位只依赖
        // (rd, L) → 每 texel 恒定, 从 march 求出和号外提出 = 严格等价。
        float cCos = dot(rd, cL);
        float cGmid = clamp(0.4 - 1.4 * cL.y, -0.95, 0.95);
        // 银边来自半透轮廓，云芯遮住前向窄峰。
        float rimK = smoothstep(0.25, 0.75, cl.a) * (1.0 - smoothstep(0.75, 1.0, cl.a));
        float phase = max(max(skHGCloud(cCos, 0.6), skHGCloud(cCos, cGmid)),
                          skHGCloud(cCos, -0.2));
        phase += skHGCloud(cCos, 0.92) * (1.0 + 3.5 * cDusk) * rimK;
        // (#2873 风主令#14446①②) 晨昏地照方向性 — atmoGnd 是逐帧常量 (打包小图),
        // 而真实黄昏云底受照来自**地平晨昏带**: 辉带随方位向阳递增但**不塌到零**
        // (暮光带横向延展 ±60°以上 + 全向暮空散射), 旧 pow(azSun,1.5)×0.62 使背阳
        // 侧压到 0.38 → 云底背阳面被压暗 (「过于暗淡」) 且向阳/背阳界限生硬。
        float3 rdH = normalize(float3(rd.x, 0.0, rd.z));
        float3 sdH = float3(sunDir.x, 0.0, sunDir.z);
        float azSun = saturate(dot(rdH, sdH / max(length(sdH), 1e-4f)));
        float gndAz = 1.0 - cDusk * (1.0 - pow(azSun, 0.5)) * 0.32;
        // 直射项按**穿层直射透射**门控 (sunTransK): 层内散射体要受照, 光必须沿
        // 太阳方向穿过本层未被挡 — 满云拉满 τ≈258 → ≈0 ⇒ 太阳方位侧不再出现亮斑
        // (旧只靠逐样本向光 od, 光程限程+场隙缝使 beersT 残值 ~0.008, 被 HG 前向
        // 峰+银边窄叶 ×24 放大成 HDR ≈0.6 = 「满云上仍明显照亮大片云」根因);
        // 薄层/缝隙 τ小 → sunTransK≈1 ⇒ 已验收的「太阳在云后云缘发亮」不回归。
        // 在乘自阴影前柔压前向高光，保留散射基的明暗比和光源色相。
        float3 incident = atmoSun * phase * sunTransK;
        float excess = max(skSunLum(incident) - 0.8, 0.0);
        float shoulder = 1.0 + 1.5 * rimK * smoothstep(0.94, 1.0, cCos);
        incident *= (0.8 + shoulder * excess / (shoulder + excess)) / (0.8 + excess);
        float3 cloudL = cl.r * incident
                      + cl.g * atmoGnd * gndAz + cl.b * ambS;
        // (#16140) 视距=可见云体实际远近 (距离/密度解绑, 见 skCloudVisDistKm);
        // 大气透视随实际内容距离单调 → 远端带雾洗递增 = 天际线云层特征
        float distKm = skCloudVisDistKm(cl, rd.y);
        float uOc = cl.a;
        // 远距大气透视: Beer 视程消光 (云自身光沿视线被分子/气溶胶移出) + 路径亮度。
        // 口径唯一 = skCloudTrans; 旧线性 fade×0.55 只混雾不衰减 → 掠射远云团比近处
        // 受照云更亮 (风主#14453「上暗下亮不符光照方向」), 且与浊度无关。
        float transV = skCloudTrans(distKm, turbidity);
        // 远距大气透视: Beer 视程消光 (云自身光沿视线被分子/气溶胶移出) + 路径亮度。
        // 口径唯一 = skCloudTrans; 旧线性 fade×0.55 只混雾不衰减 → 掠射远云团比近处
        // 受照云更亮 (风主#14453「上暗下亮不符光照方向」), 且与浊度无关。
        // (#2873①) 雾色方位随光源: hazeCol 是打包常量 (固定世界 +Z 向地平辐射) →
        // 全向同亮 = 「与太阳方位无关的固定明暗成分」; 前向散射雾霭真实随视方向与
        // 光源水平夹角递减 (昼/夜按各自光源 cL), 向阳侧雾亮、背阳侧收敛。
        float3 ldH = float3(cL.x, 0.0, cL.z);
        float azHaze = saturate(dot(rdH, ldH / max(length(ldH), 1e-4f)));
        float hazeAz = lerp(0.5, 1.0, pow(azHaze, 0.6));
        // 远距雾化 = 视程内气柱的**前向散射** airlight, 光源同样是沿视线方向的
        // 直射 → 满云挡死直射时按穿层直射透射压暗 (gloomK 的两流漫射地板不足以
        // 压住 HDR 前向峰, 实测在太阳方位侧留下一片亮橙雾幕 = N1「满云上仍照亮大片云」)
        // (#16140) 欠填充 0.75 移除: 旧式 distKm=层底入射距离 (低云底→0) 使雾项
        // 几乎不触发, 0.75 标定于该弱触发域; distKm 解绑为可见云体实际距离后,
        // 远端带 (1−transV)→0.85+ 需满额气柱亮度填充, 欠填充 = 远端云带残留
        // 深色密实读数 (厚饼状第二根因)。
        cloudL = cloudL * transV + hazeCol * uOc * (1.0 - transV) * hazeAz
                 * min(gloomK, sunTransK);
        // 白昼水滴多次散射弱化云芯的天光色偏，薄缘及晨昏保留光源色。
        float neutral = solid * smoothstep(0.15, 0.5, sunDir.y) * uOc;
        cloudL = lerp(cloudL, skSunLum(cloudL).xxx, 0.55 * neutral);
        cloudA = uOc * (1.0 - 0.33 * (1.0 - transV)) * domeGate;
        solarCloudA = saturate(uOc) * domeGate;
        solarLayerT = sunTransK;
        // (#2873 风主令#14446 N1) 日盘前向散射峰的压暗系数 — gloomK 的两流逃逸
        // 地板 (~2%) 对**直射路径**不成立: 峰/盘的光必须沿视线到太阳的整条路不被
        // 挡才存在, 光学厚层把它按 exp(-τ) 挡死 (缝隙仍透)。实测满云 (τ≈258) 时
        // 背景仍留一片亮橙前向峰 = 「太阳在满云上仍照亮大片云」。
        float peakW = smoothstep(0.955, 0.9965, dot(rd, sunDir));   // ~17°→4.6° 邻域
        lin *= lerp(gloomK, min(gloomK, sunTransK), peakW);
        lin = lin * (1.0 - cloudA) + max(cloudL, 0.0) * domeGate;
    }

    // ── 天体云遮蔽合成 (#风主: 云拉满遮不住星空/太阳) ──
    // occ: cloudA 拉满 → 0 (完全遮蔽); 云缝/薄云 → 天体透出
    float occ = pow(saturate(1.0 - cloudA * 1.2), 2.5);
    // #12675 风主令: 星空/月光受气溶胶消光 — 浊度↑星点明显变稀, 拉满全灭
    // (微星/星座/银河/行星全在 starField 内同吃本因子; 月盘/月光同源)。
    // 点源对比消光: 亚像素星点经气溶胶散射光被移出点像(且雾幕抬背景) → 有效
    // 消光显著强于天空漫射场, τM×8 ×气团 (与 CPU weather::astroVisibility
    // 同常数; 相对已验收 turb0 星空基线, 瑞利基线已烘焙):
    // turb0=1 不回归 / turb2 天顶0.57 地平0.01 / turb6 天顶0.02 / turb10≈0
    // (Beer-Lambert×气团: 低仰角星比天顶星先熄, 物理正确)
    float extAir = min(skAirMass(max(rd.y, 0.02)), skPathCap);
    float astroExt = exp(-skTauAerosol(turbidity) * 8.0 * extAir);
    // (#2873 风主令#14446) 白昼抑星 — 晨昏太阳已升起时天空亮度远超星点,
    // 星空与太阳同显不符现实: 随太阳仰角平滑归零 (旧域 -0.16→+0.02 在日仰角
    // −2.4° 仍留 29% 星点挂在显示值 ≈(163,100,75) 的亮橙天上 = 违和),
    // 现窗 −12.6°→−1.1°: 民用暮光末段渐显, 太阳出地平线即全隐; 气溶胶消光同源叠加
    float starDayK = 1.0 - smoothstep(-0.22, -0.02, sunDir.y);
    lin += starsC * astroExt * occ * starDayK;
    // 直射和散射在曝光前累加，保留前景云层自身的出射光。
    lin += solarRadiance(iuv, rd, solarCloudA, solarLayerT, solid);
    if (moonI > 0.001) {
        // 月亮盘: 不透明实体 (暗区=地照微光深灰), 云遮蔽降低盘可见度;
        // 同吃气溶胶消光 (月光与星光同为地外光源, 浓雾中月轮变暗)
        lin = lerp(lin, moon4.rgb, moon4.a * occ * astroExt);
        lin += moonG * occ * astroExt;
    }

    // ── 地平线雾 (海面/低空空气透视) ──
    if (fogDensity > 0.001) {
        float3 hazeCol = skHorizonColor(sunDir, turbidity, moonI, moonColor) * 1.35;
        float f = fogDensity * exp(-max(rd.y, 0.0) * 7.0);
        lin = lerp(lin, hazeCol, saturate(f));
    }

    // #2100 删风暴整幕压暗 (风主: >0.6 天空变黑完全是狗屎 — 旧 ×0.14
    // 把满铺云幕压成黑天; 覆盖率只控填充面积, 不做暗天 grade)

    // #10323 闪电同步 (风主令): 天空分支打光移到合成端逐像素施加 — 云 RT 是分块
    // 快照 (s_snap 冻结, 全 dome 一周期 ~0.5s), 快照内 flash 冻结 = 天空比水面/
    // 图片晚亮; 现全局项与云内闪核都吃 CB live 值, 与水面 (ocean r14.x)/
    // 图片 (sceneLight)/粒子 (partLight) 同帧同源, 增益式与 sceneLight 一致。
    if (lightInfl > 0.001) {
        float nf = 1.0 - dayF;
        float fg = flashI * lightInfl;
        lin *= 1.0 + fg * (2.6 + 1.6 * nf);
        lin = lerp(lin, lin * float3(0.85, 0.92, 1.12), saturate(fg * 0.35));
        float2 fd = iuv - flashPos;
        lin += float3(1.0, 0.97, 1.0) *
               (flashCore * exp(-dot(fd, fd) * 20.0) * 5.0 * saturate(cloudA) * lightInfl);
    }

    // ── 色调映射 (#2564 tonemap收口): LDR=显示空间(与旧8bit逐pass量化
    // 同式, 逐像素一致); HDR=输出线性·exposure, ACES 移至统一出口合成
    // (composite_exit_ps), 16F+PQ 10bit 无量化色带免 dither ──
    float3 skyOut;
    if (hdrOut > 0.5) {
        skyOut = max(lin, 0.0) * exposure;
    } else {
        skyOut = skTonemap(max(lin, 0.0), exposure);
        skyOut += skDither(i.pos.xy) / 255.0;   // 去色带
    }

    // mask 边缘柔性融合: edgeFade 控制融合带宽度 (mask 自带模糊柔边,
    // 带宽窄→锐利过渡; 宽→渐进过渡)
    // #9656五轮: bandW 2.2→0.9 (mask 外 m≈0.27 仍有 27% 天空内容
    // = "城市鬼影/白纱越界"); 低档 0.40→0.06 (硬边界)
    // #9656八轮 (风主: 天空mask没有严格对齐天空线框): 对称 smoothstep
    // (0.5±bandW/2) 在 mask 几何边缘处 blend=0.5 = 天空半渗线框外;
    // 改 ocean 同款不对称: 融合带只在 mask 内侧渐入, 线框外一律原图
    // 全GPU融合: ef=0 → 1.5texel窄AA, band(0.30,0.70) 用满覆盖坡
    // (m>0.70 即全天空, 不再在边界 texel 留 50% 半透底图带);
    // ef=1 → 宽融合带单侧渐入 (下界 0 起)
    float bandLo = lerp(0.30, 0.0, ef);
    float bandHi = lerp(0.70, 0.95, ef);
    float blend = smoothstep(bandLo, bandHi, m);

    // ── 前景遮挡 (#9634/#9641): 障碍(Prop/Face/Cloth)/树林(树冠)/草地(草丛)
    //    线框在天空线框内时, 其轮廓处保留原图 (树/山/塔挡住天空);
    //    位掩码按需采样未激活层, blend *= (1-遮挡度) 边缘柔化一致
    //    #10112(风主): 天空mask优先级最低 — bit3水面线框同样遮蔽天空,
    //    重叠带天空不渲染, 水面/海洋pass接管 (海洋后渲染覆盖) ──
    uint bits = (uint)occlBits;
    float occl = 0.0;
    if (bits & 1u)
        occl = max(occl, obstTex.Sample(sampMask, iuv).r);
    if (bits & 2u)
        occl = max(occl, forestTex.Sample(sampMask, iuv).r);
    if (bits & 4u)
        occl = max(occl, grassTex.Sample(sampMask, iuv).r);
    if (bits & 8u)
        occl = max(occl, skMaskBlur(waterTex, sampMask, iuv, skBlurR));
    if (occl > 0.001)
        blend *= (1.0 - saturate(occl));
    return float4(lerp(sceneG, skyOut, blend), scene.a);
}  
