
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
// (#3193) t20 已退役 — 槽位上限 = 20 (t0..t19), 与 dx11_sky.cpp drawQuadSub
// 绑定数严格一致。退役原因: 旧「逐方向等效高度场」把云自身密度结构注入了
// advection 投影高度, 采样映射随内容起伏 → 云层水波样扭曲 (详见 main 内
// 云合成段注释)。回查高度改用层几何常量 cloudAltM。
SamplerState samp : register(s0);
SamplerState sampMask : register(s1);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float2 pixelToImageUV(float2 px) {
    float2 d = px - imageCenter;
    float2 l = float2(cosSin.x * d.x + cosSin.y * d.y,
                      -cosSin.y * d.x + cosSin.x * d.y);
    return float2(l.x / max(imageDisp.x, 1e-3) + 0.5,
                  l.y / max(imageDisp.y, 1e-3) + 0.5);
}

// (#2892 风主令#14638) trail 活场高阶重建 — B-spline 4×4 (C1 连续)。
// override blend mask (L~1300) 的等值带 = live 直写域的 crossfade 混合带:
// 单 LINEAR tap 的等值线是 texel 网格对齐折线 (κ 压缩方向域 1 texel 屏幕
// 10~30px) → 新划驱散洞的边缘外圈混合带呈折线锯齿。与 ps_clouds march 端
// trailFieldHQ 同核同源 (场分辨率 2048² 常量, CPU kTrailRes 同值)。
float4 trailLiveBs(float2 uv) {
    float2 uvw = uv * 2048.0 - 0.5;
    float2 fl = floor(uvw);
    float2 f = uvw - fl;
    float2 f2 = f * f;
    float2 f3 = f2 * f;
    float4 bx = float4(-f3.x + 3.0 * f2.x - 3.0 * f.x + 1.0,
                        3.0 * f3.x - 6.0 * f2.x + 4.0,
                       -3.0 * f3.x + 3.0 * f2.x + 3.0 * f.x + 1.0,
                        f3.x) / 6.0;
    float4 by = float4(-f3.y + 3.0 * f2.y - 3.0 * f.y + 1.0,
                        3.0 * f3.y - 6.0 * f2.y + 4.0,
                       -3.0 * f3.y + 3.0 * f2.y + 3.0 * f.y + 1.0,
                        f3.y) / 6.0;
    float4 acc = 0.0;
    [unroll] for (int yy = 0; yy < 4; yy++) {
        float4 row = 0.0;
        [unroll] for (int xx = 0; xx < 4; xx++)
            row += bx[xx] * trailLiveT.SampleLevel(samp,
                     (fl + float2(xx, yy) + 0.5) * (1.0 / 2048.0), 0);
        acc += by[yy] * row;
    }
    return acc;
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
    // 银河 (#9656十三轮b 随天球旋转根修): 风主"天球旋转时银河和非常见
    // 星座部分要一起旋转" — 旧五轮世界锚定(带静止)与亮星/背景星(随天球
    // 转)脱节=观感割裂根源。现改回赤道系 rq (与背景星同系):
    //   法线=J2000北银极 (RA192.85° Dec27.13°) 在赤道系固定 → 银河带
    //   是天球固定图案, 随天球旋转 (银河转到视野外=真实天文现象,
    //   autoCycle 下周期性升落)。
    // 十五轮b: mwN 真赤道系修正 — 旧值(-0.1997,0.4560,-0.8671)把"el当dec"
    // 参数图的向量误当赤道系向量(银极与天极夹角错成150°, 真值63°) → 带与
    // 旋转轴几何全错 = 任何相位下夜间带都不入画(几何复算实证)。
    // 真J2000北银极(RA192.86° Dec27.13°, NCP=+z系): (-0.8677,-0.1981,0.4560)
    // #9656三改 (风主: 银河"太偏→居中/覆盖减半/与地平线75°向右倾斜"):
    // 带法线数值解 — tod24 视图天空区中心 (u=0.5,v=0.3, horizonV=0.6) 过带
    // + 带切向右倾75° (校验: db(P)=0, 切向≡设计T)。带内正交标架 mwE1/mwE2
    // 给出带内经度 (2π 周期连续, 替代赤道 lon — 带面与天极轴解耦后赤道经度
    // 参数化错误)。银心亮核锚 lonC-0.35。推导: temp/galaxy_geom.py
    // #2100风主令 (最高优先级): "24点时银河在图片外部上方形状好, 图片内
    // 部分太空 → 整体下移" — 带中心 v0.10 (自动hv=0.27天空mask底边, 可见
    // 天空区中部)。两处根修: ①shader 102行 rq=R·rd(rotM=R行) — 旧解误用
    // R^T, 带形/倾角全错; ②horizonV实为自动mask底边0.27 非0.6 — pitch
    // 基准差20.5°。现参数 galaxy_geom.py (hv0.27) 重解, mw_line.py 验证:
    // 带线精确过(0.500,0.100), 屏幕倾角78.7°≈75°设计, 斜穿可见区。
    // #2100 风主令(红框校准+绿箭头): 倾角对齐绿箭头60.6°负倾("\"),
    // 带心(0.45,0.20)。mw_final53.py数值解(tau=53°), R_sim探针已验证。
    // #2100 风主令23:17 (截图fcc_screenshot_20261006_231646绿箭头): 刚性平移
    // Δuv=(+0.155,-0.210)·0.261UV (尾390,142→头542,5), tau不变 → 带心
    // P'=(0.605,-0.010)。mw_move.py数值解, lonC=-0.5172 (δ=+0.3083, 全部
    // lon锚点常数C'=C-δ同步平移=图案随带刚移)。
    // ── #13708 银河现实化 (风主令: 天球位置/覆盖符合现实) —
    //    J2000 真银道几何: 北银极 RA192.86° Dec27.13° / 银心 (Sgr A*)
    //    RA266.405° Dec-29.01° 人马座方向。E1=银心 (带内经度 lon=0),
    //    E2=N×E1。与真实星表 (hyg RA/Dec) 同赤道系 → 自然对齐:
    //    亮核在盾牌-人马, 带过天鹅/天鹰/仙后, 反银心 ( Aur/Tau) 暗窄。
    //    (旧值 = #2100 数值解设计值, 银河与星座几何关系任意)
    float3 mwN  = float3(-0.8673, -0.1983,  0.4560);  // 真J2000北银极
    float3 mwE1 = float3(-0.0534, -0.8730, -0.4848);  // 银心 Sgr A*
    float3 mwE2 = float3( 0.4943, -0.4450,  0.7468);  // N×E1 归一化
    float bd = dot(rq, mwN);
    // ── #9750 十五轮D 银河重构 (风主: "右侧有硬边界 / 中心应是分形暗区 /
    //    两侧不规则薄雾状 / 明暗层次不够, 中心应偏暗") ──
    // 硬边界实证 (fine_profile y=80: x=782→784 亮度 70→40, 2px 落差):
    // 根源 = ①`if(bd∈±0.55)` 分支裁剪把带缘已有亮度整块丢弃 (bandGate 虽
    // 在 0.55 归零, 但带内**密点星**层按 thrM 门限生成, 出分支瞬间消失)
    // ②带缘是高斯解析式直接截幅。现: 无分支 + 无阈值门控密度 — 全部连续
    // 强度场 (带辉光 = 窄核 + 宽薄雾双量, 密星按连续 alpha 权重叠加)。
    {
        float lon = atan2(dot(rq, mwE2), dot(rq, mwE1));  // 带内经度 (#13708
        // 现实化: E1=银心 → lon=0 在人马座亮核, ±π 在反银心 ( Aur/Tau)
        float wel = asin(clamp(rq.y, -1.0, 1.0));
        // 带心弯曲: 银道面翘曲 (warp) 多谐波近似 (#13708 幅值减半 — 真实
        // 翘曲主要在外盘, 中段近直; 相位沿新 lon 语义任意近似)
        float bandC = 0.0
                    + 0.030 * sin(lon * 2.0 + 0.5917)
                    + 0.020 * sin(lon * 3.0 - 1.5083)
                    + 0.012 * sin(lon * 5.0 + 1.8917);
        float db = bd - bandC;
        // #2100 银河宽度×0.66 — db域统一缩放 1/0.66=1.5152,
        // 下游 core/haze/gc/centerDark/rift暗缝/红框边 全部按比例收窄
        // (带缘雾扰动 fogW*0.15 保持db域值 → 物理 raggedness 同步×0.66,
        // 造型比例不变)
        db *= 1.5152;
        // #2100 带外早退: |db|>2.6 时 core≈exp(-110) haze≈exp(-38) 全部
        // 指数归零, 密星 densM=0 (残 0.03×pow5 底亮 ≈1/255 不可见) —
        // 23 octaves 3D fbm + 密星 3 层全跳过 (深夜天空 ~90% 像素, GPU
        // Prof 实测 sky 为渲染最大头)。fogW 扰动域 ±0.075 已含在余量内。
        // (SIMT: quad 混合区两边都执行, 大片带外区域整 quad 真跳过)
        float band = 0.0;
        if (abs(db) <= 2.6) {
        // (#2316令1方案②) 中低档 fbm 降频: 银河 5 处 skFbm3 的 octaves
        // 各 -1 (带外早退+oct 减半 ≈ 深夜银河段成本 -40%; 带形/暗缝/枝杈
        // 大造型由低频主导, 高频细节中低档语义内可减)
        const int nq = (aqMode < 2.5) ? 1 : 0;
        // 带宽沿银经变化 — #9750 硬边界根修: 旧 lon*1.7 非 2π 周期, atan2 在
        // lon=±π 回绕 → wMod 0.842→1.292 跳变 54% → 带核 (∝σ²) 亮度翻倍 =
        // 实测银河右侧 1px 硬边 (fine_profile y=160: x=764 56 → x=766 38,
        // 沿 y 斜向延伸 = 银道面与 lon=±π 大圆的交线)。全部 lon 项改整次谐波
        // 带宽沿银经变化 — #13708 现实化: 银心 (lon=0) 最宽 (盾牌-人马
        // 复杂亮区), 反银心 (±π) 最窄 (御夫-金牛暗淡); cos 2π 周期
        // 银心对称 (旧 2/3 次谐波相位=设计值任意)
        float wMod = 1.0 + 0.35 * cos(lon);
        // 薄雾扰动场: 大尺度 fbm 扭曲带缘 → 两侧不规则 (旧版带缘是完美高斯
        // = "两侧规整无薄雾"; 扰动幅度 0.085 ≈ 薄雾宽度的 1/3)
        // #9750: 输入 = 球面方向 rq (旧 lon*2.4 非 2π 周期 = lon=±π 处 fbm
        // 值跳变 = 硬边; rq 参数化天然周期连续且随天球旋转)
        float fogW = skFbm3(rq * 6.2 + 5.3, 4 - nq, 2.3, 0.55) - 0.5;
        float dbF = db + fogW * 0.15;
        // #9750 三改 + #9656十八轮: 覆盖再减半 (风主"覆盖范围过大,减半!") —
        // 薄雾宽 1.10→0.60×wMod, 主带核 9.0→32.0 (σ≈wMod/5.7, 带核宽减半)
        float wF = wMod * 0.60;
        float core = exp(-db * db * (32.0 / (wMod * wMod)));      // 主带窄核
        float haze = exp(-dbF * dbF / (wF * wF * 0.25)) * 0.24;   // 外缘薄雾
        band = core + haze;
        // #13708 现实化: 亮弧包络以银心 (lon=0, 人马座) 为峰, 反银心
        // 光滑归零 (2π 周期无硬边; 真实银河银心区最亮最复杂)
        band *= pow(saturate(0.5 + 0.5 * cos(lon)), 2.2);
        // 固定柏林云絮结构 — #9750: 输入改**赤道系方向 rq** (旧用世界系 rd =
        // 屏幕上静止图案, 与随天球旋转的带体脱节; 且 lon 参数化的 fbm 在
        // lon=±π 处不连续 = 第二处硬边源。rq 球面函数天然周期且随天球转)
        float3 fq = rq * 5.5;
        float neb = skFbm3(fq, 3 - nq, 2.6, 0.55) * 0.62
                  + skFbm3(fq * 3.1 + 7.7, 2 - nq, 2.7, 0.55) * 0.38;
        neb = lerp(0.45, 1.45, saturate(neb * 1.7 - 0.18));
        // 尘埃暗缝: 真实 Great Rift (天鹅→人马/半人马大裂缝, 银心侧
        // lon≈-0.6) + 船底暗缝 (lon≈1.2) + 带内暗缝 (整次谐波 2π 周期)
        float rift = 0.52 + 0.24 * sin(lon * 2.0 + 1.3917)
                   - 0.46 * exp(-pow(sin(lon + 0.6), 2.0) * 7.0)
                   - 0.20 * exp(-pow(sin(lon - 1.2), 2.0) * 10.0)
                   - 0.18 * exp(-pow((db + 0.045) * 13.0, 2.0))
                     * saturate(sin(lon * 2.0 + 1.6917));
        rift = saturate(rift);
        // ── 银心分形枝状暗区 (风主: 中间分形枝状暗区 — #9656十八轮 ridged
        //    枝杈化) ──
        // 定位: #13708 现实化 — 银心 = lon 0 (人马座 Sgr A*)
        // (尘埃大裂缝斜切核缘 = galaxy.jpeg 经典造型)。枝状 = ridged fbm
        // (1-|2n-1| 多频叠 = 细长枝杈裂缝网络, 替代旧碎块状暗斑): 暗枝之间透出亮尘环
        float gc = exp(-db * db * 85.0) * exp(-pow(sin(lon), 2.0) * 1.8);
        float dustA = skFbm3(rq * 15.0 + 21.7, 4 - nq, 2.4, 0.55);
        float dustR = 1.0 - abs(2.0 * skFbm3(rq * 11.0 + 33.9, 4 - nq, 2.6, 0.55) - 1.0);
        dustR *= 1.0 - abs(2.0 * skFbm3(rq * 23.0 + 51.2, 3 - nq, 2.7, 0.55) - 1.0) * 0.5;
        float coreDark = 1.0 - gc * (0.24 + 0.74 * smoothstep(0.24, 0.80,
                                        dustR * 0.72 + dustA * 0.28));
        // 深紫 H-alpha 斑块 (#9656十八轮: 部分区域深紫, 参考 galaxy.jpeg
        // 紫块 (141,112,129)/255 玫紫 → 饱和核心深紫): 独立高频 fbm 门控,
        // 只在带内 rift 亮尘区散布
        float purpF = smoothstep(0.60, 0.86, skFbm3(rq * 9.7 + 61.3, 3 - nq, 2.5, 0.55))
                    * saturate(rift * 1.2) * saturate(gc * 1.3 + core * 0.5);
        // 色分布: 带中冷蓝白 → 银心暖金 → 尘缘暗红紫
        float3 mwCol = lerp(lerp(float3(0.42, 0.52, 0.80), float3(0.98, 0.82, 0.55),
                                 saturate(gc * 1.6)),
                            float3(0.44, 0.26, 0.50),
                            saturate((0.55 - rift) * 1.7) * 0.60);
        mwCol = lerp(mwCol, float3(0.52, 0.28, 0.55), purpF * 0.75);
        // 层次分离: 薄雾只带低辉光 (蓝灰, 无纹理), 主带带完整明暗结构 —
        // 风主"两侧不规则薄雾状, 中心分形暗区"的读向 = 三层 (雾/带/暗区)
        float mwI = band * rift * neb * coreDark;
        // #2798 风主令: 银河从星空强度0.3开始出现 → 2.0线性到峰值,
        float mwGate = 8.0 * saturate((intensity - 0.3) / 1.7);
        float hazeLayer = haze * (0.55 + 0.45 * neb)
                        * saturate(1.0 - core * 0.9);   // 薄雾不侵入主带
        col += float3(0.46, 0.52, 0.78) * hazeLayer * 0.22 * mwGate;
        // #9656十八轮亮度: starInt=2 时银河带亮度=galaxy.jpeg 的 1/2
        // (参考量化: 带峰155-200/带均70-80 → 目标带峰≈78/带均≈35)
        // #2100风主令23:11+23:15: 对比度再×2+亮度×2+中心带×0.1 —
        // 中间调0.06/高光2.5(明暗差≈4x), 整体×2; centerDark=带心线
        // (db≈0)压至0.1 = 中央枝状暗区+两侧亮带 (galaxy.jpeg造型)
         float centerDark = 1.0 - 0.9 * exp(-db * db * 300.0);
         // #9849 银河细密噪点 (风主: 均匀雾状): 雾光乘双频 fbm 碎絮
         // (0.24°/0.1° 特征 = 屏 8px/3px 细粒), 星沙门 0.30→0.15 加密
         // #2890d 横纹根修 (风主#14614: 银河亮区横线细条纹): 双频 fbm
         // 的 (lon, wel) equirect 2D 参数化 + wel:lon 频率 2:1 — 屏幕上
         // 两轴每px角当量近似相等 → y 向噪声频率恒为 x 向 2 倍 = 颗粒
         // 水平拉长 + value-noise 格边平行屏幕轴 = 亮区横竖交叉纹 (横
         // 线切断倾斜带体 = "横线细条纹")。银河系其余噪声 (neb/fogW/
         // dust/purpF) 全为 rq 3D 球面参数化, grainMW 是唯一 2D 孤儿。
         // 改 rq 3D (3D 格点无屏幕轴向锁定 + 天然各向同性 + lon±π 接
         // 缝连续); 频率按屏幕采样密度自适应 (最高octave 每px步长≤0.25
         // 格=特征≥4px, 消低分屏欠采样混叠); 双频层次 2.46 保持。
         float kGrain2 = min(1280.0, 0.104 * pxPerRad);  // 细层: 特征≈9.6px
         float kGrain1 = kGrain2 * 0.40625;              // 粗层: ≈23.6px
         float nebFine = skFbm3(rq * kGrain1, 2, 2.4, 0.55);
         float nebFine2 = skFbm3(rq * kGrain2 + float3(7.7, 13.1, 5.3), 2, 2.4, 0.55);
          float grainMW = 0.55 + 0.45 * nebFine * nebFine2;
          float dens = saturate((intensity - 1.0) * 0.35);   // 高强度→银河密度升
          col += mwCol * (core * rift * neb * coreDark * 0.06
                          + mwI * mwI * 2.5) * centerDark * grainMW
               * (0.5 + 0.5 * dens) * mwGate * 2.0;
        // 密集点星 3层: 带内密度加权 (星河"沙"质感; 全固定hash网格)
        // #9750: 密星**无阈值门控** — 亮度连续乘 densM (旧 thrM 在带缘阶跃
        // = 硬边界主因), 硬边彻底消除
        [unroll] for (int m = 0; m < 3; m++) {
            float cs = (m == 0) ? 840.0 : (m == 1) ? 430.0 : 215.0;
            // #2890d 密星各向同性格: 旧 wel 格密度 = 2×lon (equirect 角
            // 度域补偿) — 屏幕两轴每px角当量相等 → 格 2.4:1 横长 (4K
            // m0=9×3.7px) → 星点 y 行密度 2.4× 于 x + 格边平行屏幕轴
            // = 带内水平星线纹 ("亮区横线细条纹"主源之一, 与 grainMW
            // 同构)。√2 互换两轴密度 (几何平均, 总星数密度不变): 格近
            // 方形 → 星点均匀分布, 行纹消除; 随机星沙无"已认可位置"。
            float2 sc = float2(lon * cs * 1.4142 / SKY_PI,
                               wel * cs * 2.0 / 1.4142 / SKY_PI);
            float2 cellM = floor(sc);
            float hm = skHash12(cellM + 900.7 + m * 37.1);
            if (hm < 0.15) continue;                  // #9849 密星门 0.30→0.15 加密
            // #2887 (风主令#14642): 密星同面积律 — 保留域 [0.15, 0.15+0.85A]
            // ∝ 面积比 (角域 hash 网格全天星数恒定, 缩图须收缩; A=1 时上界
            // =1 与原 85% 门逐位一致)
            if (hm > 0.15 + 0.85 * dsA) continue;
            float densM = band * rift * neb;
            float2 spM = 0.5 + (float2(skHash12(cellM + 51.3),
                                       skHash12(cellM + 77.9)) - 0.5) * 0.9;
            float lonC = (cellM.x + spM.x) * SKY_PI / (cs * 1.4142);
            float elC  = (cellM.y + spM.y) * SKY_PI / (cs * 2.0 / 1.4142);
            float ceM = cos(elC);
            float3 dirM = float3(sin(lonC) * ceM, sin(elC), cos(lonC) * ceM);
            float ch2 = dot(rq - dirM, rq - dirM);  // 差向量防消差(随天球转)
            float sgM = ((m == 0) ? 0.5 : (m == 1) ? 0.8 : 1.15) / pxPerRad;
            float gM = ch2 / (2.0 * sgM * sgM);
            float bM = pow(skHash12(cellM + 13.7), 5.0) * (0.03 + 0.95 * densM);
            // #9656十八轮: 最细层(840格)带外衰减 ×0.22 — 星距≈1.2px 全天
            // 分布连成灰霭 (实测新月夜背景 p50=47 vs 参考图≈20), 银河对比
            // 被淹没; 带内保留星河"沙"质感
            float bGate = saturate(band * 3.0);
            if (m == 0) bM *= lerp(0.22, 1.0, bGate);
            float3 tintM = lerp(float3(0.74, 0.82, 1.0), float3(1.0, 0.88, 0.72),
                                skHash12(cellM + 29.9) * 0.45 + saturate(gc) * 0.4);
            // #2100: 密星同步实测分布 (galaxy.jpeg 235颗: 蓝54.5/蓝白25.1/
            // 纯白11.5/黄白5.5/橙金3.0/橙红0.4 — 旧30%橙红/40%黄白暖主导
            // = 单一感); 带内密星与参考图同为长曝光银道面星场
            float hsc = skHash12(cellM + 63.1);
            float3 tintExt = (hsc < 0.545) ? lerp(float3(0.70, 0.82, 1.00),
                                                  float3(0.80, 0.90, 1.00),
                                                  hsc / 0.545)
                           : (hsc < 0.796) ? lerp(float3(0.82, 0.86, 1.00),
                                                  float3(0.93, 0.95, 1.00),
                                                  (hsc - 0.545) / 0.251)
                           : (hsc < 0.911) ? lerp(float3(0.96, 0.97, 1.00),
                                                  float3(1.00, 0.97, 0.98),
                                                  (hsc - 0.796) / 0.115)
                           : (hsc < 0.996) ? lerp(float3(1.00, 0.90, 0.75),
                                                  float3(1.00, 0.80, 0.60),
                                                  (hsc - 0.911) / 0.085)
                                           : lerp(float3(1.00, 0.71, 0.51),
                                                  float3(1.00, 0.62, 0.42),
                                                  (hsc - 0.996) / 0.004);
            tintM = lerp(tintM, tintExt, 0.72);
            col += tintM * exp(-gM) * bM * mwGate * (m == 2 ? 0.85 : 1.0);
        }
        } // 带外早退闭合 (|db|>2.6)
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

// ----------------------------------------------------------------------------
// 太阳盘 — 参考直译 nishita_sky L278-282: 盘形=max(cosA-cosR,0) 线性渐变
// (边缘0中心亮) — 无硬边无bloom无截止=无圆环; 大气透射色衰减
// #2100 亮度根修 (#风主: 太阳太淡无发光感): 旧 disk×200 未归一化 —
// 1-cos(1.35°)≈2.8e-4 → 峰值 0.056 比天空背景(0.3-0.5)还暗 = 太阳不可见。
// disk 归一化 0..1 × HDR 强度 60 (tonemap 后纯白发光体, 边缘线性渐变保留)
// ----------------------------------------------------------------------------
// ----------------------------------------------------------------------------
// (#2524) 落日盘色 — 太阳越接近地平线越橙红 (风主令):
// 物理透射色在盘亮度 60·HDR 下被 ACES 高亮域压白 (地平线 G≈0.061·60=
// 3.7 HDR → 显示 0.985 ≈ 白), 色彩被亮度淹没。低仰角朝显示域标定的
// 落日目标色 (R 盈亮/G 半压/B 近零 = 橙红球) 过渡; 目标色按 trans.r
// 保留浊度暗化方向 (高浊 → 深红暗日)。ramp (0.06,0.45): 27°→3° 宽域
// 缓变 (风主: 白亮→橙红太快太突兀 — 白→金→橙红渐进, 高仰角零变化)。
// sunDisk(高挡)/sunDiskSoft(中低挡) 共用 = 档位切换无观感跳变。
// ----------------------------------------------------------------------------
float3 duskSunDisc(float3 trans, float sunY) {
    // 色相/晨昏 ramp/亮度权重 = sky_common 同源常量 (#3028 上迁, 与海面耀斑共链)
    float3 hue = skDuskSunHue;
    float hueLum = skSunLum(hue);                              // ≈1.60
    float lumIn = skSunLum(trans) * 60.0;
    return lerp(trans * 60.0, hue * (lumIn / max(hueLum, 1e-3)), skDuskAmt(sunY));
}

// #13708-1 世界方向 → 图片uv (skImageUVToRay 精确逆; 星点/连线/行星同式)
float2 skDirToUV(float3 wd) {
    float fovH = 2.0 * atan(tan(fovV * 0.5) * max(aspect, 1e-4));
    return float2(0.5 + atan2(wd.x, wd.z) / fovH,
                  horizonV - asin(clamp(wd.y, -1.0, 1.0)) / fovV);
}

// (#2335根修) 中低档太阳盘 — 撤销cache纹理链路, 改逐像素解析评估: 十字光晕根因
// = 笛卡尔mip网格采样的几何各向异性 (径向渐变等照度线退化为轴对齐多边形;
// 量化无关 — 数值仿真对照 R8=23.2, 满精度浮点纹理=24.0, 逐像素解析=0.17/255;
// #10929①加宽过渡带只治量化未根治). 形状=原烘焙函数 (lin·smoothstep, kSoft=0.30),
// 过渡带 footprint 自适应 max(0.30, 1.5·footR): 常规尺寸与原烘焙一致(≈14px@4K),
// 盘缩小时自动加宽保AA. 纯float逐像素 = 零网格各向异性, 零量化, 零采样成本.
// ----------------------------------------------------------------------------
// (#2524) 返回类型 float→float4: rgb=盘色, a=盘形遮罩 (供调用处遮天
// 替换合成); 旧 float 隐式截断取 R 单通道 = 中低档太阳盘灰度化
// (与高档全彩盘跳变) — 存量缺陷, 落日橙红化后色差不可再容忍
float4 sunDiskSoft(float3 rd, float3 sd, float radius, float2 iuv) {
    float sinR = sin(radians(radius));
    // #13708-1 屏幕px域圆形判定 (扁图恒圆; 旧角域圆=横向拉伸椭圆)
    float2 uvd = skDirToUV(sd);
    float sx = (iuv.x - uvd.x) * imageDisp.x;
    float sy = (iuv.y - uvd.y) * imageDisp.y;
    float rPx = sinR * imageDisp.y / max(fovV, 1e-3);
    float r2 = (sx * sx + sy * sy) / max(rPx * rPx, 1e-12);
    if (r2 > 1.0) return 0.0;                        // r>1 → lin=0 (同原烘焙分支语义)
    float pxPerRad = max(screenSize.y / max(fovV, 1e-3), 40.0);
    float footR = 1.0 / max(pxPerRad * sinR, 1e-3);  // 像素足迹(盘半径单位)
    float k = max(0.30, 1.5 * footR);
    float lin = 1.0 - r2;
    float t = saturate((1.0 + k - sqrt(r2)) / (2.0 * k));
    float soft = t * t * (3.0 - 2.0 * t);
    float d = lin * soft;
    if (d <= 0.0) return 0.0;
    // #风主令(晨昏黑日): 盘色用浊度0基线透射 — 晨昏 am 大+高浊 τM 使 trans 跌破
    // 背景亮度 → 盘比天空暗=黑日; 浊度遮蔽改走合成端可见度 alpha (雾隐非变暗),
    // 本函数只保留太阳高度效应 (晨昏暖红/落山 smoothstep 渐隐)
    float3 trans = skSunTransmit(sd.y, 0.0);
    // #2524 rgb 不乘 d: 盘形衰减只进 alpha (调用处遮天替换 lerp) — 旧
    // rgb×d + alpha=d 双重衰减 → 盘缘 d² 暗环 = 风主 "太阳有黑边"
    return float4(duskSunDisc(trans, sd.y), d);   // 强度链=原路径 trans·disk·60, 档位切换无观感跳变
}

float4 sunDisk(float3 rd, float3 sd, float2 iuv) {
    float radius = max(sunDiskSize, 0.05);
    // 中低档 (#2335): 逐像素解析 sunDiskSoft (十字根修); High 档保留原解析式 (画质不动)。
    // ⚠️ 结构说明: "分支中调用+赋值"而非"分支中 return func()" — 后者
    // 触发 fxc X4000 流分析误报 (函数名当未初始化变量), 前者零警告
    float4 cRes = 0.0;
    if (aqMode < 2.5)
        cRes = sunDiskSoft(rd, sd, radius, iuv);
    if (aqMode < 2.5)
        return cRes;
    // #13708-1 屏幕px域圆形 (扁图恒圆; 线性渐变同旧式 edge0→center1)
    float2 uvd = skDirToUV(sd);
    float sx = (iuv.x - uvd.x) * imageDisp.x;
    float sy = (iuv.y - uvd.y) * imageDisp.y;
    float rPx = sin(radians(radius)) * imageDisp.y / max(fovV, 1e-3);
    float disk = saturate(1.0 - sqrt(sx * sx + sy * sy) / max(rPx, 1e-6));
    if (disk <= 0.0) return 0.0;
    float3 trans = skSunTransmit(sd.y, 0.0);   // 浊度0基线 (同 sunDiskSoft 晨昏黑日根修)
    return float4(duskSunDisc(trans, sd.y), disk);   // rgb 不乘盘形 (同 sunDiskSoft 黑边根修)
}

// ----------------------------------------------------------------------------
// 月面反照率 (#2528) — 真实近月面布局 + 随机噪声 (风主认可版本):
//   14月海基元(真实月海天文坐标拟合, 阴影区+20%) + 域扭曲FBM软偏移 +
//   四层连续噪声调制 + 高地三层颗粒 + 天文坐标射纹亮坑(第谷/哥白尼/
//   阿里斯塔克/开普勒); 全程无阈值二值化 (无硬边/无迷彩纹)。
// ----------------------------------------------------------------------------
// 高斯软域: C∞ 平滑, 中心 1 → 无限远 0, 永无硬边
float moonGauss(float2 p, float2 c, float2 r) {
    float2 d = (p - c) / r;
    return exp(-dot(d, d) * 1.35);
}
float moonAlbedo(float2 p) {
    // 域扭曲 (随机噪声): FBM 软偏移打碎规则椭圆
    float2 wuv = p + 0.095 * float2(
        skFbm2(p * 2.6 + float2(9.4, 3.7), 3, 2.4, 0.55) - 0.47,
        skFbm2(p * 2.6 + float2(1.8, 7.1), 3, 2.4, 0.55) - 0.47);
    // ── 月海软域 (真实月海天文坐标拟合, 14基元; 风主令: 阴影区+20% 半径×1.2) ──
    float m = 0.0;
    m += 0.538 * moonGauss(wuv, float2( 0.054,  0.262), float2(0.574, 0.574)); // 雨海
    m += 0.860 * moonGauss(wuv, float2( 0.207,  0.410), float2(0.227, 0.312)); // 澄海
    m += 1.930 * moonGauss(wuv, float2( 0.396,  0.101), float2(0.186, 0.208)); // 静海
    m += 1.500 * moonGauss(wuv, float2( 0.763,  0.316), float2(0.091, 0.125)); // 危海
    m += 0.839 * moonGauss(wuv, float2( 0.751, -0.074), float2(0.284, 0.445)); // 丰海
    m += 0.638 * moonGauss(wuv, float2( 0.494, -0.333), float2(0.115, 0.167)); // 酒海
    m += 0.498 * moonGauss(wuv, float2(-0.186, -0.380), float2(0.358, 0.244)); // 云海
    m += 2.500 * moonGauss(wuv, float2(-0.779, -0.136), float2(0.138, 0.191)); // 湿海
    m += 1.331 * moonGauss(wuv, float2(-0.025,  0.139), float2(0.122, 0.073)); // 汽海
    m += 0.843 * moonGauss(wuv, float2(-0.251, -0.011), float2(0.176, 0.149)); // 知海
    m += 0.394 * moonGauss(wuv, float2(-0.041,  0.784), float2(0.551, 0.090)); // 冷海
    m += 1.456 * moonGauss(wuv, float2(-0.369,  0.466), float2(0.278, 0.316)); // 风暴洋北
    m += 1.646 * moonGauss(wuv, float2(-0.841,  0.346), float2(0.325, 0.587)); // 风暴洋中
    m += 0.880 * moonGauss(wuv, float2(-0.527, -0.361), float2(0.328, 0.545)); // 风暴洋南
    // 软饱和 + smoothstep 锐化 (宽过渡带, 无硬边)
    float mare0 = 1.0 - exp(-m * 1.6);
    float tt = saturate((mare0 - 0.025) / 0.95);
    float mare = tt * tt * (3.0 - 2.0 * tt);
    // 四层连续噪声调制 (海缘海湾/半岛 + 海内斑驳 + 细尺度)
    mare *= 0.86 + 0.28 * skFbm2(wuv * 3.4 + 4.7, 4, 2.6, 0.55);
    mare *= 0.82 + 0.36 * skFbm2(wuv * 9.0 + 21.3, 2, 2.3, 0.55);
    mare *= 0.92 + 0.16 * skFbm2(wuv * 18.0 + float2(31.7, 11.9), 2, 2.4, 0.5);
    mare *= 0.94 + 0.12 * skFbm2(wuv * 36.0 + float2(41.3, 27.9), 2, 2.4, 0.5);
    // ── 高地细粒粗糙 (三层颗粒, 连续噪声无阈值) ──
    float highland = 0.08 * skFbm2(p * 9.0 + 7.7, 3, 2.3, 0.55)
                   + 0.07 * skFbm2(p * 20.0 + float2(3.3, 9.9), 2, 2.4, 0.5)
                   + 0.05 * skFbm2(p * 38.0 + float2(15.1, 5.9), 2, 2.4, 0.5);
    float south = 0.02 * smoothstep(-0.10, -0.55, p.y);   // 南方高地微亮
    // ── 射纹亮坑 (天文坐标: 第谷/哥白尼/阿里斯塔克/开普勒) ──
    float ray = 0.05 * moonGauss(p, float2(-0.34, -0.52), float2(0.30, 0.26))  // 第谷射纹晕
              + 0.10 * moonGauss(p, float2(-0.34, -0.52), float2(0.05, 0.05))  // 第谷亮核
              + 0.10 * moonGauss(p, float2(-0.48,  0.12), float2(0.05, 0.05))  // 哥白尼
              + 0.10 * moonGauss(p, float2(-0.60,  0.28), float2(0.03, 0.03))  // 阿里斯塔克
              + 0.07 * moonGauss(p, float2(-0.72,  0.00), float2(0.04, 0.04)); // 开普勒
    // 合成: 高地亮底/月海暗底 连续 lerp (幅度与导出脚本一致)
    float albedo = (0.469 + highland + south) * (1.0 - mare) + 0.300 * mare + ray;
    return albedo;
}

// ----------------------------------------------------------------------------
// 月亮盘 — 球面明暗 + 月相 + 程序化月海/环形山 + 地照
// #2100 返回 float4: rgb=月面辐射, a=盘体遮罩 — 调用处 lerp 替换背景
// (#风主: 月亮暗区没有挡住天空球, 月亮球体应该完全不透明): 旧版纯加法
// 合成, 暗区(lam≈0)加 0 = 星空/天空透出 = 月亮半透明; 盘内改实体替换后
// 暗区=地照微光深灰实体, 挡住背后星空 ✓
// ----------------------------------------------------------------------------
float4 moonDisk(float3 rd, float3 md, float2 iuv) {
    float cosA = dot(rd, md);
    float angDeg = degrees(acos(clamp(cosA, -1.0, 1.0)));
    float radius = max(moonDiskSz, 0.2);   // #2762 CB 传入 (滚轮缩放, 默认
                                            // 1.24 = 与太阳盘 1.35 平衡 #8)
    if (angDeg > radius * 2.6) return 0.0;
    // #13708-3b 屏幕px域圆形判定 (扁图角域圆投影横向拉伸=扁月根因):
    // 盘边界/临边AA/纹理/法线全链统一屏幕域归一化盘坐标 pd=(sx,sy)/rPx,
    // |pd|≤1 完整铺满圆盘 — 旧角域 duv 在扁图上仅覆盖水平±0.57 窄条
    // = 月海暗区与程序化纹理错位根因 (风主: 暗区没对齐纹理)
    float2 uvm = skDirToUV(md);
    float sx = (iuv.x - uvm.x) * imageDisp.x;
    float sy = (iuv.y - uvm.y) * imageDisp.y;
    float rPx = sin(radians(radius)) * imageDisp.y / max(fovV, 1e-3);
    float r2 = (sx * sx + sy * sy) / max(rPx * rPx, 1e-12);
    if (r2 > 1.0) return 0.0;
    // #13708-2c: pd.y 取负 — 屏幕 uv y 向下, 天文月面坐标 y 向上 (老版本
    // 角域 dot(rd,by) 上方为正), 不翻 = 月海/暗区上下镜像 (风主实锤)
    float2 pd = float2(sx, -sy) / max(rPx, 1e-6);
    float3 N = float3(pd, sqrt(1.0 - min(r2, 0.9999)));  // 球面法线 (朝向观察者)
    // 月面纹理 (#2528): 真实近月面布局 (moonAlbedo, 参照满月照片)
    float albedo = moonAlbedo(pd);
    // 月相: 相位角绕月轴旋转的太阳方向
    float ang = 2.0 * SKY_PI * moonPhase - SKY_PI;
    float3 Lm = normalize(float3(sin(ang), 0.18, cos(ang)));
    float lam = saturate(dot(N, Lm));
    lam = pow(lam, 0.8) * smoothstep(-0.02, 0.12, lam); // 明暗界线柔化
    // 地照: 暗面微弱蓝光 (地球反照)
    float earthshine = 0.012 * (1.0 - lam) * smoothstep(0.0, 0.35, moonPhase)
                     * smoothstep(1.0, 0.3, abs(moonPhase - 0.5) * 2.0 + 0.3);
    // 显示域标定 (#2528): albedo → 认可导出纹理观感 — 导出灰度域 d=(a-0.13)/0.49
    // (月海88灰/高地176灰) 经 ACES+gamma 逆映射到线性HDR (锚点 d=0.347/0.69)。
    // 中性月色: 导出图为中性灰, moonColor的蓝偏(0.155/0.18/0.25)会染蓝月亮 —
    // 盘内改用中性亮度色 (月光蓝色只留给云照/月晕, 不染盘面)
    float d = saturate((albedo - 0.13) / 0.49);
    float aCal = max(0.4032 * d - 0.0851, 0.0);
    // 风主令: 弯月/满月亮区亮度一致 — 盘面亮度只由 albedo·lam 决定,
    // moonI(相位照度)只调光晕/云照, 不调盘面 (弯月亮区不随相位变暗)
    // 风主令: 月亮亮区亮度 ×1.2 再×1.2 再×2 (9.0→12.96→25.92)
    float3 col = float3(0.175, 0.175, 0.175) * aCal * (lam + earthshine) * 25.92;
    float edge = smoothstep(1.0, 0.92, r2);             // 临边
    return float4(col, edge);
}

// 月晕 (薄, 加性 — 盘外)
// #风主七轮: 外圈硬边界根修 — 旧 if(angDeg>radius*2.6)return 0 截止在
// smoothstep(radius*5, radius*2, angDeg) 值仍 0.8 处 = 硬切; 截止点移到
// smoothstep 归零点外, exp+smoothstep 双衰减自然趋零
float3 moonGlow(float3 rd, float3 md, float2 iuv) {
    float cosA = dot(rd, md);
    float angDeg = degrees(acos(clamp(cosA, -1.0, 1.0)));
    float radius = 1.24;
    if (angDeg > radius * 5.2) return 0.0;
    // #13708-1 屏幕px域距离 (同 moonDisk 圆形; 扁图恒圆)
    float2 uvm = skDirToUV(md);
    float sx = (iuv.x - uvm.x) * imageDisp.x;
    float sy = (iuv.y - uvm.y) * imageDisp.y;
    float angScreen = degrees(sqrt(sx * sx + sy * sy) /
                              max(imageDisp.y / max(fovV, 1e-3), 1e-6));
    return moonColor * moonI * exp(-angScreen / (radius * 1.6)) * 0.10
         * smoothstep(radius * 5.0, radius * 2.0, angScreen);
}

// ----------------------------------------------------------------------------
// 太阳圣光 (#风主 #9888轮次10: 必须多参数动态计算, 禁止静态圣光) —
//   动态云隙光 (god rays): 沿太阳→像素角路径积分云 dome 透明度 —
//     云缝方向亮/云挡方向暗, 云漂移演化 (dome advection 同参数化=与
//     可见云逐点对齐) → 光柱形态随 cloudTex 实时内容变化;
//     覆盖率/厚度/密度 由 dome alpha 内容本身承载
//   相对地平线位置: 仰角门控 (地平线=蛋黄大气路径长 Mie光再吸收=无光晕)
//   大气混浊度: 气溶胶=散射介质 — 低浊紧凑晕弱光柱, 高浊大弥散强光柱
//   云遮挡: 调用处 occGlow 松门 + 路径积分双重衰减
// trans 由调用方传入 (循环不变量, 免每像素 2×acos+2×pow)
// ----------------------------------------------------------------------------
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
    // (#2873) dome 只存未雾化的遮挡度 u; 远距衰减与主合成同式 (Beer 视程消光)
    // = god rays 遮挡与可见云逐位一致
    float4 cl = cloudTex.Sample(samp, uv);
    // (#3139十轮b) prev 域同式回查 + crossfade 混合 (与主合成同口径, 共用
    // hEff): 单域查询在轮换帧内容跳一周期演化 = 光柱光影层 4Hz 跳变
    // (风主#15900「低分辨率光影延迟错位抖动」残余根因)。prev 空窗
    // (首周期/重置) CPU 强制 cloudBlend=1 → 本分支不执行。
    if (cloudBlend < 0.999) {
        float2 uvP = skOctEncode(normalize(pBase
            - float3(cloudWindPrev2.x, 0.0, cloudWindPrev2.y) * agePrev));
        cl = lerp(cloudPrevTex.Sample(samp, uvP), cl, cloudBlend);
    }
    cl = cloudBody(cl, solid);
    // (#16140) 视距=可见云体实际远近 (解绑, 见 skCloudVisDistKm)
    float distKm = skCloudVisDistKm(cl, rd.y);
    return cl.a * (1.0 - 0.33 * (1.0 - skCloudTrans(distKm, turbidity)));
}

float3 sunGlow(float3 rd, float3 sd, float3 trans, float solid) {
    float mu = dot(rd, sd);
    float elevK = smoothstep(-0.02, 0.14, sd.y);
    // (#2873 风主令#14446③) 旧下限 0.03 (≈日仰角1.7°) 使低日晨昏晕圈整体
    // 消失并在 1.7° 处突然出现 — 而真实黄昏最亮的正是贴地平线的前向散射晕;
    // 现太阳落到地平线附近仍保留 (trans 的气团消光已自然压低能量)
    if (elevK < 0.001 || mu < -0.06) return 0.0;  // 夜侧/深背向 (域内平滑归零)
    // 角距近似 cosθ≈1-θ²/2 → θ≈sqrt(2(1-μ)) (省 acos, 小角误差<2%)
    float ang = sqrt(max(2.0 * (1.0 - mu), 0.0));
    // #2762 光晕角尺度随盘径缩放 (滚轮缩放太阳盘同步): 归一化角 a 以默认
    // 盘径 1.35° 为基准 — halo/inner/rays 的衰减系数与窗全基于 a, 盘缩放
    // 时光晕整体×dsScale; 默认盘 dsScale=1 与旧版逐位一致
    float dsScale = max(sunDiskSize, 0.05) / 1.35;
    float a = ang / dsScale;
    if (a > 1.0) return 0.0;                      // 窗外零贡献区 (随盘缩放)
    float hz = saturate((turbidity - 0.8) / 9.2);
    // 宽halo: Mie前向散射 (#风主 04:33 规格: 范围减半+浊度联动, 浊度0时
    // 光晕全直径=3×太阳直径(2.7°→8.1°, 半径4.05°=0.0707rad处融入背景)):
    // 主项 lerp(65,26,hz) — hz=0 时 4.05° 处 exp(-4.6)≈1% 融入 (半衰0.6°
    // 紧凑), hz=1 半衰1.6° 大弥散; 雾霭 lerp(25,4.5,hz)·0.16·(0.3+0.7hz)
    // — 低浊快速归零(4.05°处~2.4%), 高浊半衰5°=30°拖尾融入天空
    float halo = exp(-a * lerp(65.0, 26.0, hz)) * (0.9 + 0.7 * hz)
               + exp(-a * lerp(25.0, 4.5, hz)) * 0.16 * (0.3 + 0.7 * hz);
    // 内晕: 盘→halo 过渡 (无环带) — 峰值0.35 (#风主04:37: 太阳盘永远
    // 可见: 旧1.4使晕心达12HDR→ACES≈盘=融合看不出圆盘)
    float inner = exp(-a * 110.0) * 0.35;
    // ── 动态云隙光: 沿太阳→像素角路径积分云透明度 ──
    // T 高=该方向云缝畅通=光柱亮; 途中云挡=T 低=光柱灭; 云动→T 动
    // LOD/早退 (#性能): 内圈(ang<0.45) 4步=光柱核心, 外圈 2步=低频尾;
    // Tsum 累计早退 (厚云方向快速退出)
    // #9895 (风主: 太阳圆盘有黑边): 旧下限 ang>0.025(1.43°) > 盘半径
    // sunDiskSize=1.35°(0.0236 rad) — 盘缘至 1.43° 间 rays 空洞环带
    // 只有 halo+inner(~1.1·trans), 内侧盘白/外侧 rays 环(~4.9·trans)
    // = 暗环夹两亮区 = 黑边。删下限: 盘内 rays 叠加于 60·disk 之上无
    // 视觉影响, 盘缘处 (halo+inner+rays)·2.6≈5·trans 与盘内 ACES 同段
    // 平滑衔接
    float rays = 0.0;
    if (a < 0.92) {
        const int n = 4;   // 固定4步 (#风主硬边界: 旧ang<0.45切2步=采样数跳变→T跳变→26°同心圆)
        float Tsum = 0.0;
        [loop] for (int k = 0; k < 4; k++) {
            if (k >= n || Tsum < -0.85f * n) break;
            float t = 0.15 + (k + 0.5) * (0.80 / n);
            Tsum -= sunCloudA(normalize(lerp(sd, rd, t)), solid);
        }
        float T = saturate(1.0 + Tsum / n);
        // 径向衰减 (#风主 04:33 规格同halo: 低浊紧凑高浊星芒): lerp(65,9,hz)
        // — hz=0 时 4.05° 处≈4%融入(半径规格), hz=1 半衰4.4°=20°+星芒
        // (参考 sun1/sun2 高浊场景); 峰值 1.3+2.2hz
        rays = T * exp(-a * lerp(65.0, 9.0, hz)) * (1.3 + 2.2 * hz);
    }
    // #风主 硬边界根修: rays 域截断 (旧 ang<0.9 跳 0) = 52° 半径圆上亮度
    // 跳变 (高浊度 exp(-0.9·2.6)·3.5·3·trans ≈1.0 HDR 直接跳 0 = 明显
    // 硬圆边); 0.70→0.92 平滑窗淡出。背向 (mu) 与远场 (ang) 域界同理平滑。
    rays *= smoothstep(0.92, 0.70, a);
    float edge = smoothstep(-0.06, 0.05, mu) * smoothstep(1.70, 1.52, ang);
    // #风主04:37 太阳盘永远可见: 晕心总HDR≤2.2 (ACES≈0.73 vs 盘60→1.0
    // = 27%对比清晰可辨; 旧总强3.0时晕心~12HDR→ACES 0.99与盘融合)。
    // 总强浊度联动: 低浊0.8/高浊0.45 (高浊rays峰3.5更高需压更多)。
    // 峰值自检: 低浊(0.99+0.35+1.59T)·0.8·0.93≈2.2 / 高浊(1.6+0.35+
    // 3.5T)·0.45·0.93≈2.3 — 两端晕心一致且盘清晰; 范围衰减不变(8.1°
    // 规格浊度联动)
    return trans * (halo + inner + rays) * elevK * lerp(0.8, 0.45, hz) * edge;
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
    // (dot>0.985≈10°, LUT 1.4°/列双线性在 Mie 前向峰带状) / 深俯角域外
    // (rd.y<-0.84 即 asin<-1 超出 LUT pitch 行0, CLAMP 外推不可信)。
    float3 lin;
    {
        float4 lutV = skyRadLutTex.SampleLevel(samp, float2(
            frac(atan2(rd.x, rd.z) / 6.28318531 + 0.5) * (256.0 / 257.0),
            saturate((asin(clamp(rd.y, -1.0, 1.0)) + 1.0) / 2.57079637)
                * (127.5 / 129.0)), 0);
        if (lutV.a > 0.5 && dot(rd, sunDir) < 0.985 && rd.y > -0.84)
            lin = lutV.rgb;
        else
            lin = skSkyRadiance(rd, sunDir, turbidity, moonI, moonColor);
    }

    // 天体辐射 (云后合成 — #风主: 云覆盖率/密度拉满仍遮不住星空/太阳):
    // 旧版天体在云合成前直加 lin, 云合成 lin*(1-cloudA) 线性衰减对 HDR
    // 星值 (tonemap 高段压缩) 不彻底 = 拉满仍有星透出。现云合成后按
    // occ=(1-cloudA·1.2)^2.5 叠加: cloudA→1 时 occ→0 完全遮蔽
    float3 starsC = starField(rd, starInt, iuv);
    float4 sunD4 = sunDisk(rd, sunDir, iuv);          // rgb=盘色, a=盘形 (落日遮天替换)
    sunD4.a *= smoothstep(-0.06, 0.02, sunDir.y);
    float4 moon4 = 0.0;
    if (moonI > 0.001) moon4 = moonDisk(rd, moonDir, iuv);
    float3 moonG = (moonI > 0.001) ? moonGlow(rd, moonDir, iuv) : 0.0;

    // ── 体积云合成: C = base*T + L (#2873: L 由 dome 散射基 ×当帧光照重光照) ──
    // #9656三改: 回退358e7132 — ①删除[探针]遗留(图片左上角红色矩形=测试
    // 残留, 风主定罪) ②bicubic上采样回退双线性 (Catmull-Rom负权重在云alpha
    // 高梯度区产生方块状ringing+边缘光晕 = "云层严重倒退/无立体感"根因,
    // 未验收的观感变更违反规则16)
    float cloudA = 0.0;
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
        float2 fl = floor(uvw);
        float2 f = uvw - fl;
        // cubic B-spline 基函数 (offsets -1,0,1,2; 参考同式, 权重和恒=1)
        float2 f2 = f * f;
        float2 f3 = f2 * f;
        float4 cw = float4(-f3.x + 3.0 * f2.x - 3.0 * f.x + 1.0,
                            3.0 * f3.x - 6.0 * f2.x + 4.0,
                           -3.0 * f3.x + 3.0 * f2.x + 3.0 * f.x + 1.0,
                            f3.x) / 6.0;
        float4 ch = float4(-f3.y + 3.0 * f2.y - 3.0 * f.y + 1.0,
                            3.0 * f3.y - 6.0 * f2.y + 4.0,
                           -3.0 * f3.y + 3.0 * f2.y + 3.0 * f.y + 1.0,
                            f3.y) / 6.0;
        float4 cl = 0.0;
        if (aqMode >= 2.5) {   // (#2316令1) 仅 High: 4×4 B-spline (原路径)。
        // ⚠️ #2281 I5 原条件 aqMode<1.5 写反 — 低档走了 B-spline 16 采样,
        // Mid/High 反走双线性 = 高档画质意外降级 5 天。修复 + 中低档
        // (Low 512²/Mid 768² dome)统一双线性: dome 降分后 B-spline 增益
        // 微弱, 采样 16→1 = 合成端上采样质量与档位联动
        [unroll] for (int yy = 0; yy < 4; yy++) {
            float4 row = 0.0;
            [unroll] for (int xx = 0; xx < 4; xx++)
                row += cw[xx] * cloudTex.Sample(samp,
                    (fl + float2(xx, yy) + 0.5) / dims);
            cl += ch[yy] * row;
        }
        } else {
            // (#2316令1) 中低档: 双线性单采样 (dome 降分本糊, B-spline
            // 增益微弱; 采样 16→1, mask 内天空像素主成本项)
            cl = cloudTex.Sample(samp, cduv);
        }
        // (#2804/#13987) 脏块 live 直写 blend override: 命中 stamp AABB 的块
        // 已用 show 快照参数+活场逐帧重写 (trail 内容=当下, ambient=确定性复
        // 现) — 新材质 (<live窗, 尚未烘焙进快照对) blend 拉满即时呈现; 旧材
        // 料/域外照常 crossfade = 轮换/激活/退出零跳变。mask=活场当前覆盖
        // (R=生成幅×2 同 march bandMask 核 / G=驱散幅) × 新鲜度 (B/A 年龄)。
        float blendEff = cloudBlend;
        if (trailLiveOn > 0.5 && r21.x <= r21.z &&
            all(iuv > r21.xy - 0.02) && all(iuv < r21.zw + 0.02)) {
            // #2851/#14288: mask 必须与 march live 直写**同域采样** (规则见 sky_common
            // skTrailRefH), 否则 blend 拉不满 = 驱散洞随 crossfade (~0.9s) 才显现
            // (风主#14288「有时1秒延迟」根因)。方向取被烘焙的 dBake (=直写时 march
            // 用的 rd), 风补偿 cloudWind2·ageShow (=直写 CB trailOff 同值)。
            // 方向域坐标沿整条视线恒定 → 一次采样同时覆盖 R(立柱整段跨度)与
            // G(洞整条直线), 无需按柱高取两端 (旧双采样系柱域遗留, #2851 已改单域)。
            float3 dBake = normalize(pBase - windV * ageShow);
            float2 cT = skTrailRayC(dBake);   // #2851 κ压缩方向域 (与 march 同式)
            float2 windOff = cloudWind2 * ageShow;
            // (#2892) B-spline 高阶重建 (与 march trailFieldHQ 同核) —
            // LINEAR 折线等值线会使洞缘 crossfade 混合带呈 texel 级锯齿
            float4 tr = trailLiveBs((cT + windOff + 40960.0) * (1.0 / 81920.0));
            // (#2865) blend 拉满按 **材质存在** 判定 (旧乘 fresh 新鲜度衰减):
            // show/prev 两张纹理的 advection 基准不同 (ageShow≠agePrev), 同一笔迹
            // 在两者中的显示位置差 = kCloudAdvectK·wind·(agePrev−ageShow)·(refH/
            // cloudAltM−1) → crossfade 期两套错位重复带 = 大风速下"块边界/斜切边"
            // (风主#14335②实测)。笔迹覆盖处强制 blend=1 → 只显示 show 一套位置;
            // 域外天然云照旧 crossfade (#2804/#13987 周期率恒定语义不变)。
            float m = saturate(max(min(tr.r, 1.0) * 2.0, tr.g));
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
            float2 fl2 = floor(puv);
            float2 g = puv - fl2;
            float2 g2 = g * g;
            float2 g3 = g2 * g;
            float4 cw2 = float4(-g3.x + 3.0 * g2.x - 3.0 * g.x + 1.0,
                                 3.0 * g3.x - 6.0 * g2.x + 4.0,
                                -3.0 * g3.x + 3.0 * g2.x + 3.0 * g.x + 1.0,
                                 g3.x) / 6.0;
            float4 ch2 = float4(-g3.y + 3.0 * g2.y - 3.0 * g.y + 1.0,
                                 3.0 * g3.y - 6.0 * g2.y + 4.0,
                                -3.0 * g3.y + 3.0 * g2.y + 3.0 * g.y + 1.0,
                                 g3.y) / 6.0;
            [unroll] for (int yy2 = 0; yy2 < 4; yy2++) {
                float4 row2 = 0.0;
                [unroll] for (int xx2 = 0; xx2 < 4; xx2++)
                    row2 += cw2[xx2] * cloudPrevTex.Sample(samp,
                        (fl2 + float2(xx2, yy2) + 0.5) / dims);
                cp += ch2[yy2] * row2;
            }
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
        float4 lp0 = cloudLightTex.SampleLevel(samp, float2(0.25, 0.25), 0);
        float4 lp1 = cloudLightTex.SampleLevel(samp, float2(0.75, 0.25), 0);
        float4 lp2 = cloudLightTex.SampleLevel(samp, float2(0.25, 0.75), 0);
        float4 lp3 = cloudLightTex.SampleLevel(samp, float2(0.75, 0.75), 0);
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
    // #风主令(晨昏黑日): 浊度>5 太阳降可见度而非降亮度 — 盘色已用浊0基线
    // (恒亮, 晨昏红/落山渐隐保留), 雾遮改乘 alpha: turb≤5 完整可见,
    // 5→9 朦胧淡出 (雾中亮斑, 背景透出), ≥9 浓雾全隐
    float sunVis = 1.0 - smoothstep(5.0, 9.0, turbidity);
    lin = lerp(lin, sunD4.rgb, sunD4.a * occ * sunVis);
    // 太阳圣光 (#风主: 光晕圣光): 松occ (1.2次幂) — 大气散射在云前仍
    // 可见=薄云透晕 (sun2 云间光晕), 厚云 cloudA→1 归零
    float occGlow = pow(saturate(1.0 - cloudA * 1.2), 1.2);
    lin += sunGlow(rd, sunDir, skSunTransmit(sunDir.y, turbidity), solid) * occGlow;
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
