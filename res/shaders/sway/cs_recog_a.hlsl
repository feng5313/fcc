// ============================================================================
// cs_recog_a.hlsl — #1694 v10 GPU识别 管线A (特征/种子/JFA分割/聚合/行跨度)
//  (管线B: cs_recog_b.hlsl — 分型+树干曲线+树冠封闭曲线+草叶/柳枝链)
//  SM5 CS 最多 8 UAV → 两文件分开编, UAV 寄存器各自独立分配.
//
// 风主指令链: #8053(分树种/草种) → #8086(物理数据=曲线,匹配像素轮廓)
//           → 最新: 完全重写, 用 GPU Compute Shader 识别
// ============================================================================
#define WORK    1024
#define MSSCL   4            // WORK/MRES
#define MAXCAND 32768
#define MAXSEED 2560
#define CELLN   128          // 格元网格边长 (WORK/CELLSZ; CELLSZ=8)

cbuffer CB : register(b0) {
    float4 r0;   // x=imgW y=imgH z=maskMres w=0
    float4 r1;   // x=slot(0=F/1=G) y=gHi z=gLo w=maskMeanL
    float4 r2;   // x=lumHi y=lumLo z=minCells w=cellSize
    float4 r3;   // x=candCount y=seedCount z=fillCount w=jfaStep
    float4 r4;   // x=chainMinRows y=chainStep z=contourMaxSide w=trunkStep
    float4 r5;   // x=willowMaxHalfW(work px) y=fillValue z=0 w=ampQ门限
    float4 r6;   // x=测地LAM(亮度差代价权重) yzw=保留
};
#define IMGW     r0.x
#define IMGH     r0.y
#define MRES     r0.z
#define SLOT     r1.x
#define GHI      r1.y
#define GLO      r1.z
#define MEANL    r1.w
#define LUMHI    r2.x
#define LUMLO    r2.y
#define MINCELLS r2.z
#define CELLSZ   r2.w
#define CANDN    r3.x
#define SEEDN    r3.y
#define FILLCNT  r3.z
#define JSTEP    r3.w
#define FILLVAL  r5.y
#define FILLOFF  r5.z
#define AMPQ     r5.w   // 纹理幅值门限 (量化后: ampQ=amp/2, 0..63)
#define PINETH   r6.y   // r27d: 松树三角响应门限 (csConePick; 密林内out侧也是
                        //   植被 → cover≈0.4 平台, 0.58 保天空剪影/亮缝强响应)

// ── SRV ────────────────────────────────────────────────────────────────
Texture2D<float4> imageTex   : register(t0);   // WORK² RGBA 下采样原图
Texture2D<float>  forestMask : register(t1);   // MRES² R8
Texture2D<float>  grassMask  : register(t2);
Texture2D<uint>   featTex    : register(t3);   // 打包: lum|grn+128<<8|yel+128<<16|bits<<24
Texture2D<uint>   labelIn    : register(t4);   // JFA 读

// ── UAV (8个: u0..u7) ──────────────────────────────────────────────────
RWTexture2D<uint>        uFeat   : register(u0);
RWStructuredBuffer<uint> uMisc   : register(u1);
// uMisc: [0]sumL_F [1]cnt_F [2]sumL_G [3]cnt_G [4]ptCnt [5]hdrCnt
//        [6]candCnt [7]seedCnt [8..15]备用
RWStructuredBuffer<uint4> uCand  : register(u2);   // 候选[0..MAXCAND) 种子[MAXCAND..)
RWStructuredBuffer<uint> uCell   : register(u3);   // CELLN² 格元冠军
RWTexture2D<uint>        uLabel  : register(u4);
RWStructuredBuffer<uint> uStatsE : register(u5);   // 2048×10 per-seed统计
RWStructuredBuffer<uint> uSpMin  : register(u6);   // 2048×WORK 行最小x
RWStructuredBuffer<uint> uSpMax  : register(u7);   // 2048×WORK 行最大x+1

// ── 工具 (特征打包: R=lum G=green+128 B=yell+128 A=slotbits+ampQ<<2 → u32)
//   ampQ = 局部绿优势纹理幅值/2 (5×5 步长2 max-min): 树冠/草=斑点纹理(高),
//   水面倒影/天空雾霭=平滑渐变(低) → 植被可信度纹理判据 (#1694 fb审计:
//   湖面绿褐水色度与树冠不可分, 唯纹理可辨)
float featLum(uint p)   { return (float)(p & 255u); }
float featGreen(uint p) { return (float)((p >> 8) & 255u) - 128.0; }
float featYell(uint p)  { return (float)((p >> 16) & 255u) - 128.0; }
uint  featBits(uint p)  { return (p >> 24) & 255u; }
uint  featAmpQ(uint p)  { return (featBits(p) >> 2) & 63u; }
// slotBit = 槽掩码 AND 纹理可信 (全下游: 种子/聚合/span/游程链 统一语义)
//   纹理阈亮度自适应 (#1694 二轮): 暗森林 green 绝对变化小, 固定阈值会把
//   阴影针叶林误杀 (黑洞) → ampThrQ = max(AMPQ, lum*0.07): 暗区(40)→5,
//   中亮(83)→6, 亮草(150)→11, 云雪(240)→17 (亮区要求更强斑驳纹理)
bool  slotBit(uint p) {
    if ((featBits(p) & (SLOT < 0.5 ? 1u : 2u)) == 0u) return false;
    // r28c: 森林槽横条纹否决 (ampQ LSB=涟漪/岸滩水线) — 倒影带不长实体
    if (SLOT < 0.5 && (featAmpQ(p) & 1u)) return false;
    float g = featGreen(p), l = featLum(p);
    // r27: 植被度 = 绿优势 ∨ 黄橙度×0.6 — 秋色杨树/落叶林 (橙红叶 green≈0,
    //  yell=r-b 高) 被纯绿优势门全拒 (右坡杨树丛零实体根因, 特征位图审计);
    //  强植被度免纹理检查 — 平滑大冠 (亮黄绿/橙黄平滑团, amp 5-12) 被
    //  纹理幅值门误杀; 水面/倒影 veg≤10
    float veg = max(g, featYell(p) * 0.6f);
    // r27d: 豁免路径加纹理下限 — 平滑水面倒影 (veg 14+, l 60+) 无此豁免
    //   时成片进入 slotBit → 对岸水面绿圈垃圾; ampQ≥3 (amp≥6) 真植被冠
    //   斑驳纹理必过, 平滑倒影/水皮被拒。
    if (veg >= 14.0 && l >= 60.0 && featAmpQ(p) >= 3u) return true;
    float thr = max(AMPQ, l * 0.05);
    return featAmpQ(p) >= (uint)clamp(thr, 0.0, 63.0);
}
uint  slotBase()        { return SLOT < 0.5 ? 0u : 1024u; }

// ============================================================================
// csFeatures: 原图(已下采样 WORK²) + 双 mask → 特征纹理 (uint32 打包)
//   含 5×5(步长2) 绿优势纹理幅值 amp (水面/天空平滑 vs 树冠/草斑驳)
// ============================================================================
float recogGreenAt(int2 p) {
    p = clamp(p, int2(0, 0), int2(WORK - 1, WORK - 1));
    float4 px = imageTex.Load(int3(p, 0)) * 255.0;
    return px.g - 0.5f * (px.r + px.b);
}

[numthreads(8, 8, 1)]
void csFeatures(uint3 id : SV_DispatchThreadID) {
    if (id.x >= WORK || id.y >= WORK) return;
    float4 px = imageTex.Load(int3(id.xy, 0)) * 255.0;      // RGBA 0..255
    float mf = forestMask.Load(int3(id.xy / MSSCL, 0));
    float mg = grassMask.Load(int3(id.xy / MSSCL, 0));
    uint bits = (mf > 0.5 ? 1u : 0u) | (mg > 0.5 ? 2u : 0u);
    float lum   = 0.299f * px.r + 0.587f * px.g + 0.114f * px.b;
    float green = clamp(px.g - 0.5f * (px.r + px.b), -128.0, 127.0);  // 绿优势
    float yell  = clamp(px.r - px.b, -128.0, 127.0);                  // 黄度(柳判别)
    // 青绿色相拒绝 (#1694 三轮: 绿松石浅水 hue>150° 与植被重叠):
    //   b>r 且 b≥g 且 2b>r+g (真蓝青) → 非植被, 槽位清零。
    //   r27d: 加 b≥g 条件 — 旧式 (仅 b>r && 2b>r+g) 把阴影针叶林整片误杀
    //   (阴影偏蓝 g 略大于 b 仍被杀 → 右坡暗林 slotBit 全空零数据);
    //   水面青色 b≥g (蓝≥绿) 与阴影植被 (g>b) 以此区分。
    //   v14: 加亮度地板 60 — 天空阴影针叶 (暗青绿, lum 20-60) 是真植被,
    //   曾被此规则整片清位 → 密林 vegBit 全空 → 行宽剖面 w=0 → Hs<8
    //   单树全灭 (v14 复审 518/541 尺寸拒根因)。青绿拒绝本意是亮水面。
    if (lum >= 60.0f && px.b > px.r && px.b >= px.g && 2.0f * px.b > px.r + px.g)
        bits = 0u;
    // 纹理幅值: 5×5 步长2 采样 green max-min (9次Load, 水面平滑<8 树冠>12)
    float gmn = 1e9, gmx = -1e9;
    [unroll] for (int dy = -2; dy <= 2; dy += 2)
        [unroll] for (int dx = -2; dx <= 2; dx += 2) {
            float gv = recogGreenAt(id.xy + int2(dx, dy));
            gmn = min(gmn, gv); gmx = max(gmx, gv);
        }
    float amp = clamp(gmx - gmn, 0.0, 126.0);
    // r28c: 横条纹检测 (涟漪/岸滩水线) — 垂直±2行 green 范围 ampV:
    //   植被斑点纹理各向同性 ampV≥2; 水纹水平锯齿 ampH≥6 而 ampV≤1。
    //   编码进 ampQ 最低位 (森林槽 slotBit 否决; 草槽忽略, 草叶竖向渐变
    //   不受影响) — ampQ 精度损失 ≤1 (阈值 3-6 可容忍)。
    float avn = 1e9, avx = -1e9;
    [unroll] for (int dyv = -2; dyv <= 2; dyv += 2) {
        float gv = recogGreenAt(id.xy + int2(0, dyv));
        avn = min(avn, gv); avx = max(avx, gv);
    }
    float ampV = clamp(avx - avn, 0.0, 126.0);
    uint streak = (amp >= 6.0 && ampV <= 1.0) ? 1u : 0u;
    uint ampQ = (((uint)round(amp * 0.5)) & ~1u) | streak;  // LSB=条纹位
    bits |= ampQ << 2;
    uint packv = (uint)clamp(lum, 0.0, 255.0)
               | ((uint)round(green + 128.0) << 8)
               | ((uint)round(yell + 128.0) << 16)
               | (bits << 24);
    uFeat[id.xy] = packv;
}

// ============================================================================
// csSlotStats: mask 内亮度总和/计数 → CPU 算均值 (受光判据基准)
// ============================================================================
[numthreads(8, 8, 1)]
void csSlotStats(uint3 id : SV_DispatchThreadID) {
    if (id.x >= WORK || id.y >= WORK) return;
    uint p = featTex.Load(int3(id.xy, 0));
    if (!slotBit(p)) return;
    uint b = SLOT < 0.5 ? 0u : 2u;
    InterlockedAdd(uMisc[b + 0], (uint)featLum(p));
    InterlockedAdd(uMisc[b + 1], 1u);
}

// ============================================================================
// csSeeds: 受光植被 (绿优势+高于均值亮度) 5×5 局部极大 → 候选 + 格元冠军
//   (#1694 风主"一棵一棵": 去掉 LUMHI 亮度门 — 暗色远林/密林暗株 无受光中
//   心 → 整片无实体; 绿门 GHI + slotBit(格掩码∧纹理) 已足够拒水面/岩石.
//   sc 仍含亮度项 → 亮心优先, 暗区在 24px NMS 外自成长株中心)
[numthreads(8, 8, 1)]
void csSeeds(uint3 id : SV_DispatchThreadID) {
    if (id.x >= WORK || id.y >= WORK) return;
    uint p = featTex.Load(int3(id.xy, 0));
    if (!slotBit(p)) return;
    float g = featGreen(p), l = featLum(p);
    float veg = max(g, featYell(p) * 0.6f);   // 秋色叶兼容 (橙红冠 yell 高)
    if (veg < GHI) return;
    // r27: 宽松亮度下限 (0.72×槽均值) — 抑制水面倒影亮心成种子 (倒影
    //   亮度低于植被均值; 暗林受光亮心 l≈0.8+ 均值保留, r8 "整片无实体"
    //   教训的宽松版)
    if (l * 100.0f < MEANL * 72.0f) return;
    float sc = veg + 0.25f * l;
    // 完整 5×5 邻域抑制 (步长1, 25邻居): 含 ±1 邻居 → 同格等分候选互见,
    //   字典序唯一胜者, 消除 idx 原子竞争的非确定性
    [loop] for (int dy = -2; dy <= 2; dy++)
        [loop] for (int dx = -2; dx <= 2; dx++) {
            if (!dx && !dy) continue;
            int2 q = int2(id.xy) + int2(dx, dy);
            if (any(q < 0) || any(q >= WORK)) continue;
            uint pn = featTex.Load(int3(q, 0));
            if (!slotBit(pn)) continue;
            float gn = featGreen(pn);
            if (gn < GHI) continue;
            float scn = gn + 0.25f * featLum(pn);
            if (scn > sc || (scn == sc &&
                (q.y < (int)id.y || (q.y == (int)id.y && q.x < (int)id.x))))
                return;                                     // 被更强邻域抑制
        }
    uint idx;
    InterlockedAdd(uMisc[6], 1u, idx);
    if (idx >= MAXCAND) { InterlockedAdd(uMisc[6], -1u); return; }
    uCand[idx] = uint4(id.x, id.y, (uint)sc, 0u);
    // 格元冠军打包: sc*2^20 + 坐标键 y*1024+x (原子最大 = sc 最大, 平局坐标大者
    //   胜 — 与候选 idx 原子分配顺序无关 → 确定; sc<4096, xy<2^20)
    // 格元 8px/格 (CELLN=128): 树粒度 (#1694 风主"一棵一棵": 16px格+3×3格NMS
    //   =48px 抑制半径把相邻树并成巨实体 — 旧版沿岸整排树 1 巨圈)
    uint2 cell = min(id.xy / (uint)CELLSZ, uint2(CELLN - 1u, CELLN - 1u));
    InterlockedMax(uCell[cell.y * CELLN + cell.x],
                   (uint)sc * 1048576u + id.y * 1024u + id.x);
}

// ============================================================================
// csSeedCompact: 格冠军经 3×3 格邻域非最大抑制进入种子表
//   (种子=受光中心 ≈ 株数; uCand 尾段 MAXCAND..2*MAXCAND)
//   v11 (风主 #8000 "松树多少"): 5×5格(40px)→3×3格(24px) — 40px 抑制半径
//   把种子数封顶在 ~25×25 格网, 左坡密林 300+ 棵只能出 82 棵 (实测)。
//   24px 旧倒退 ("碎块域蜘蛛网") 的根因是阶梯包络冠 (已被 csCrownRay 径向
//   贴像素轮廓替代) + 种子打洞/组距不配套; v11 三角通道接管密林主体,
//   通用域只覆盖松树间缝隙, 小域由 kMinCells 120 过滤。
// ============================================================================
[numthreads(64, 1, 1)]
void csSeedCompact(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= CANDN || i >= MAXCAND) return;
    uint4 c = uCand.Load(i);
    uint2 cell = min(c.xy / (uint)CELLSZ, uint2(CELLN - 1u, CELLN - 1u));
    uint v = uCell.Load(cell.y * CELLN + cell.x);
    if ((v & 1048575u) != (c.y * 1024u + c.x)) return;      // 非格冠军
    uint sc = c.z;
    // v14: 林槽仅同格冠军 (8px 间距对齐密林冠距 6-16px; 3×3=24px 使 2-3 棵
    //   并一个种子 = 数量×3 不足)。草槽维持 3×3 (草链密度不加剧)。
    if (SLOT >= 0.5f) {
        [loop] for (int dy = -1; dy <= 1; dy++)                 // 3×3 格 NMS (24px)
            [loop] for (int dx = -1; dx <= 1; dx++) {
                if (!dx && !dy) continue;
                int2 q = (int2)cell + int2(dx, dy);
                if (any(q < 0) || any(q >= CELLN)) continue;
                if ((uCell.Load((uint)q.y * CELLN + (uint)q.x) >> 20) > sc) return;
            }
    }
    uint si;
    InterlockedAdd(uMisc[7], 1u, si);
    if (si >= MAXSEED) { InterlockedAdd(uMisc[7], -1u); return; }
    uCand[MAXCAND + si] = uint4(c.xy, c.z, 1u);   // w=1 有效 (r27b: 0=松树
                                                  //  三角内打洞, SeedLabel跳)
}


// csSeedLabel: 种子像素写标签纹理 (测地源)。r27b: w=0 (松树三角内打洞)
//   的槽位跳过 — 该三角区由 B 期 csPineEmit 直接构造实体+曲线
[numthreads(64, 1, 1)]
void csSeedLabel(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= SEEDN || i >= MAXSEED) return;
    uint4 c = uCand.Load(MAXCAND + i);
    if (c.w == 0u) return;      // 松树区种子已打洞
    uLabel[min(c.xy, uint2(WORK - 1u, WORK - 1u))] = i + 1u;
}

// ============================================================================
// csJFA 已废弃 (r27): 纯欧氏 Voronoi 在密林产生规则网格实体 (每个等距 cell
//   一个"树"→ 八边形冠+中心干 = 网格垃圾, 风主审计打回)。分割改为测地
//   Voronoi (csGeoInit + csGeoStep 迭代松弛):
//     cost(p) = min_q [ cost(q) + 步长(1/√2) + λL·|lum(p)-lum(q)| ]
//   亮度跳变 (树冠间暗缝) 构成高墙 → 流域边界沿暗缝走, 每个 label = 一棵
//   树冠纹理团块 (真实单株), 而不是等距网格 cell。代价传播限 K 步, 远于
//   K·步长的弱纹理区保持 label=0 → 不产生实体 (JFA 会强归属全 mask)。
// ============================================================================
// costIn (t5): R32U (float bits); uCost (u6): csGeo 专用寄存器
//   (与 csFill6 的 uSpMin 同寄存器号 — 核间独立声明, dispatch 各绑各的)
Texture2D<uint>   costIn    : register(t5);
RWTexture2D<uint> uCost     : register(u6);

[numthreads(8, 8, 1)]
void csGeoInit(uint3 id : SV_DispatchThreadID) {
    if (id.x >= WORK || id.y >= WORK) return;
    uint2 p = id.xy;
    uint f = featTex.Load(int3(p, 0));
    if (!slotBit(f)) { uLabel[p] = 0u; uCost[p] = 0u; return; }  // mask外屏障
    uint l = labelIn.Load(int3(p, 0));
    uLabel[p] = l;
    uCost[p] = l ? 0u : 0x7F800000u;        // 种子 cost=0; 未到达=+inf
}

// λL: 亮度差代价权重 (跨暗缝1-2px |Δlum|≈40-80 vs 冠内渐变2.5/px)
#define LAM r6.x

// ============================================================================
// r27b 松树通道 (全 GPU): 密林松树=金字塔形, 测地流域产任意多边形拼块
//   (风主: "认不出松树的三角形树冠" → 三角模板匹配, 单棵=1个三角形冠)。
//   csConeMatch: 每线程 7 尺度三角核 (核内植被覆盖高+核外少→响应高)
//   csConePick:  3×3 局部极大+阈值 → 候选+16px 格冠军
//   csPineCompact: 3×3 格 NMS → 松树表 (uPine 尾段, uMisc[9]=pineN)
//   csSeedFilter: 三角形内测地种子打洞 (w=0, 槽位让给松树, uPineSlot 映射)
//   csPineEmit:   写实体表 (B 期 Classify 后调度, 覆盖空槽 keep=0) +
//                 三角形冠闭合曲线 (kind5→解析映射 crown, 跳 mask 校验)
//                 + 干曲线 (kind0, 冠底中点向下 vegBit 采样)
// ============================================================================
#define MAXPINE 2560
RWStructuredBuffer<uint4> uPine    : register(u7);  // [0,MAXPINE)=候选
                                                    // [MAXPINE,2M)=松树表
RWStructuredBuffer<uint>  uPCell   : register(u0);  // 64×64 16px 格冠军
                                                    // (与 uFeat 同寄存器,
                                                    //  各核独立声明)
RWStructuredBuffer<uint>  uPineSlot: register(u3);  // 松树→实体槽位
                                                    // (csSeedFilter 专用,
                                                    //  与 uCell 同寄存器)
Texture2D<float2> respRd  : register(t5);           // 响应 (resp, W)
RWTexture2D<float2> uResp : register(u6);

bool vegBit(uint p) {
    if ((featBits(p) & (SLOT < 0.5 ? 1u : 2u)) == 0u) return false;
    // r29f: 绿门 GLO-3→GLO — 3 的宽容度让山脊绿雾/亮岩边缘绿纹过门
    //   (三角核内覆盖率高 → 假松候选 emit 成天上三角, #8164)
    return max(featGreen(p), featYell(p) * 0.6f) >= GLO;
}

float coneRespAt(float cx, float cy, float W) {
    float H = W * 1.55f;
    float sumIn = 0, cntIn = 0, sumOut = 0, cntOut = 0;
    float lumIn = 0, lumOut = 0;
    float rowLum[8];                       // 各枝层行亮度 (层理判据)
    float rowTexSum = 0;                   // 行内亮差累计 (冠斑驳纹理)
    float minRowLum = 1e9;
    float sumOutHi = 0, cntOutHi = 0;      // 顶部行核外 (t≤0.35, 灌木顶融入坡地判据)
    // v11: 大尺度 (W≥48) 行内 5 采样 (±0.75hw 覆盖) — 3 点只罩 ±0.55hw,
    //   W=120 时 33px 采样间距漏冠缘 (近景大树冠宽 100+ 工作px)
    bool big = W >= 48.0f;
    [loop] for (float t = 0.18f; t <= 1.0f; t += 0.115f) {
        int ri = (int)((t - 0.17f) / 0.115f + 0.5f);
        ri = clamp(ri, 0, 7);
        int y = (int)(cy + t * H);
        if (y < 0 || y >= WORK) return -1.0f;
        float hw = max(1.0f, W * 0.5f * t);
        float mnL = 1e9, mxL = -1e9;
        [unroll] for (int k = 0; k < 5; k++) {
            float off = big ? (float)(k - 2) * 0.375f : (float)(k - 1) * 0.55f;
            if (!big && k > 2) continue;   // 小尺度只用中心 3 点
            int x = (int)(cx + off * hw);
            x = clamp(x, 0, WORK - 1);
            uint pv = featTex.Load(int3(x, y, 0));
            float lv = featLum(pv);
            mnL = min(mnL, lv); mxL = max(mxL, lv);
            if (vegBit(pv)) { sumIn += 1.0f; lumIn += lv; }
            cntIn += 1.0f;
        }
        rowLum[ri] = (mnL + mxL) * 0.5f;
        minRowLum = min(minRowLum, (mnL + mxL) * 0.5f);
        rowTexSum += mxL - mnL;
        [unroll] for (int k2 = 0; k2 < 2; k2++) {
            int x2 = (int)(cx + (k2 ? 1.0f : -1.0f) * hw * 1.5f);
            x2 = clamp(x2, 0, WORK - 1);
            uint po = featTex.Load(int3(x2, y, 0));
            if (vegBit(po)) {
                sumOut += 1.0f; lumOut += featLum(po);
                if (t <= 0.35f) sumOutHi += 1.0f;
            }
            cntOut += 1.0f;
            if (t <= 0.35f) cntOutHi += 1.0f;
        }
    }
    // r27c: 受光面亮度项 — 密林松树受光冠亮于阴影冠/缝隙 (人眼单株辨识
    //   依据), 纯覆盖响应在密林纹理平台化; lum差±60 → 项±0.24 显著分峰
    // r29g5b 顶部加权核外: 真松树冠顶突出于背景 (顶部两侧=天空/远山 非
    //   植被), 灌木丛顶融入坡地 (顶部两侧=坡植被) — 顶部行 (t≤0.35) 核外
    //   植被重罚 ×0.8 拒灌木假三角 (crop_treeL 顶部岩坡实证); 底部均匀
    //   0.7 不动 — 底部加权 (r29g5 首版) 在山坡场景失败: 山坡松冠底两侧
    //   =坡地植被被误罚, 松 81→52 (实测)。仅大三角 (W≥25) 启用 — 密林
    //   小冠 (W<25) 顶部核外也是树, 罚则杀密林唯一信号
    // v12j: 核外罚恢复统一 (v12i 的 W≥150 轻罚使密林巨核 cover 0.75
    //   碾压响应图 → 密林候选全部 bigTree 化 175→54); 巨树改走树干扫描
    //   专用通道 (csTrunkScan, 用户要求匹配"树干"关键特征)
    float cover;
    if (W >= 25.0f) {
        float coverHi = sumOutHi / max(cntOutHi, 1.0f);
        cover = (sumIn / cntIn) - 0.7f * (sumOut / cntOut) - 0.8f * coverHi;
    } else {
        cover = (sumIn / cntIn) - 0.7f * (sumOut / cntOut);
    }
    float lumBoost = (lumIn / max(cntIn, 1.0f) - lumOut / max(cntOut, 1.0f))
                     * 0.004f;
    // r29g5 形状可信度调制 (1:1 审计三大误判根因):
    //   ①草坡/岩面假三角: 核内全植被 cover=1 → 旧公式轻松过门 —
    //     草地行间平滑无枝层理 → layer 惩罚
    //   ②密林真松: 核外也是树 cover≈0.3 平台 → 旧门 0.68 永不过 →
    //     密林零三角 (右坡密集林只 25 棵根因) — layer 层理奖励找回
    //   ③真松冠 = 枝层明暗交替 (行亮度 std 10-25) + 冠内斑驳纹理
    //     (行内亮差 10+) + 阴影枝缝暗层 (min 行亮 << 均值)
    float meanRL = 0;
    [unroll] for (int i = 0; i < 8; i++) meanRL += rowLum[i];
    meanRL *= 0.125f;
    float varRL = 0;
    [unroll] for (int j = 0; j < 8; j++) {
        float dd = rowLum[j] - meanRL;
        varRL += dd * dd;
    }
    float layer = saturate(sqrt(varRL * 0.125f) * 0.07f);   // std 14→1
    float tex = saturate(rowTexSum * 0.011375f);            // 行均差 11→1
    float darkLayer = (minRowLum < meanRL - 18.0f) ? 0.12f : 0.0f;
    // 无层理无纹理 = 草坡/岩面/均匀冠 → ×0.35 强惩罚; 真枝层冠全额
    float trust = 0.35f + 0.65f * max(layer, tex * 0.7f);
    return (cover + lumBoost + 0.25f * layer + darkLayer) * trust;
}

[numthreads(8, 8, 1)]
void csConeMatch(uint3 id : SV_DispatchThreadID) {
    if (id.x >= WORK || id.y >= WORK) return;
    float best = -1.0f, bestW = 0.0f;
    // r29g5: 尺度表 7→10 级 {8..60} — 旧上限 30(H=46px) 覆盖不到左坡
    //   大松树 (冠宽 40-80 工作px) → 大松全部漏配 → 落入测地 Voronoi
    //   通用通道被分类成阔叶 → 不规则绿圈罩群 (crop_treeL 1:1 实证)。
    // v11 (风主 #8000 "多大"): 10→13 级 {8..120} — 近景大松冠宽 60-150
    //   工作px (左下 350px 高树), W=60 三角只罩局部 → 核外=自身树冠
    //   cover 惩罚 → 漏配; 95/120 大核罩整冠。行距 0.115H 随 W 缩放
    //   (W=120 → 21px 行距 ≈ 大树冠层理周期), 采样密度自适应。
    // v13 通用化: 指数尺度链 Ws=8×1.25^s (每倍频程 3 尺度, scale-space
    //   标准惯例), 覆盖冠团 8→227 工作px; 覆盖率型响应本身尺度无关
    //   (0..1 比率), 无需幅值规范化; 松树锥比 H/W=1.55 为针叶形态学先验
    const float kS[16] = { 8.0f, 10.0f, 12.5f, 15.6f, 19.5f, 24.4f, 30.5f,
                           38.1f, 47.7f, 59.6f, 74.5f, 93.1f, 116.4f,
                           145.5f, 181.9f, 227.4f };
    [unroll] for (int s = 0; s < 16; s++) {
        float W = kS[s];
        if ((float)id.y + W * 1.55f >= (float)WORK) continue;
        float r = coneRespAt((float)id.x, (float)id.y, W);
        if (r > best) { best = r; bestW = W; }
    }
    uResp[id.xy] = float2(best, bestW);
}

[numthreads(8, 8, 1)]
void csConePick(uint3 id : SV_DispatchThreadID) {
    if (id.x >= WORK || id.y >= WORK) return;
    float2 rw = respRd.Load(int3(id.xy, 0));
    // v14 顶尖通道 (密林单树一棵一棵 — 风主 #8000 复审: 巨三角罩树团):
    //   旧门限 (全尺度最优 cover≥PINETH) 只放受光树团 → 团级巨三角+单树
    //   全灭。单树关键特征 = 受光树尖: 林冠亮度局部极大 (半径6 步2 ≈ 针叶
    //   最小冠径形态学先验) + ≤64 单树尺度域内的响应峰 (密林树尖处大模板
    //   cover 更高会淹没小尺度真峰, 必须独立子尺度链取峰) + 噪声地板
    //   0.22。更大质量归 csTrunkScan 巨树通道。草坡假尖防御: slotBit +
    //   csPineCompact 三角线性度剖面 + crownOK 框内占比 下游过滤。
    float aResp = 0.0f, aW = 0.0f;
    bool apex = false;
    uint fx0 = featTex.Load(int3(id.xy, 0));
    if (slotBit(fx0)) {                       // 早退: 非植被不做子尺度链
        const float kSa[10] = { 8.0f, 10.0f, 12.5f, 15.6f, 19.5f, 24.4f,
                                30.5f, 38.1f, 47.7f, 59.6f };
        [unroll] for (int s = 3; s < 10; s++) {   // s≥3: 冠径≥12.5 最小可辨
            float W = kSa[s];
            if ((float)id.y + W * 1.55f >= (float)WORK) break;
            float r = coneRespAt((float)id.x, (float)id.y, W);
            if (r > aResp) { aResp = r; aW = W; }
        }
        if (aW >= 4.0f && aResp >= 0.22f) {
            float lumC = featLum(fx0);
            apex = true;
            [loop] for (int ay = -6; ay <= 6 && apex; ay += 2)
                [loop] for (int ax = -6; ax <= 6; ax += 2) {
                    if (!ax && !ay) continue;
                    int2 q = (int2)id.xy + int2(ax, ay);
                    if (any(q < 0) || any(q >= WORK)) continue;
                    if (featLum(featTex.Load(int3(q, 0))) > lumC) {
                        apex = false; break;
                    }
                }
            InterlockedAdd(uMisc[22], 1u);    // 诊断: aResp 过地板
            if (apex) InterlockedAdd(uMisc[24], 1u);  // 诊断: +亮度局部极大 (B阶段前空闲)
        }
    }
    if (!apex) {
        // 团块通道: 大模板 cover 门限 (开阔大冠; W<25 分段补丁废除 —
        //   密林小冠由顶尖通道接管, r29g6 补丁退役)
        if (rw.x < PINETH || rw.y < 4.0f) return;
        // 3×3 局部极大 + 字典序 tie-break (密林响应平台大片同值, 严格>
        //   判据让平台全保留 → 512 候选爆表; 邻居≥自己 或 (==且字典序小)
        //   即退 → 每平台唯一胜者)
        [loop] for (int dy = -1; dy <= 1; dy++)
            [loop] for (int dx = -1; dx <= 1; dx++) {
                if (!dx && !dy) continue;
                int2 q = (int2)id.xy + int2(dx, dy);
                if (any(q < 0) || any(q >= WORK)) continue;
                float2 rq = respRd.Load(int3(q, 0));
                if (rq.x > rw.x ||
                    (rq.x == rw.x && (q.y < (int)id.y ||
                                      (q.y == (int)id.y && q.x < (int)id.x))))
                    return;
            }
    }
    uint2 cell = min(id.xy / 8u, uint2(127, 127));
    // v14: 冠军合成按通道取响应 — 顶尖用 aResp (子尺度域), 团块用 rw.x
    //   (全尺度); 否则 NMS 比较跨域 (全尺度响应恒≥子尺度) → 顶尖全灭
    InterlockedMax(uCell[cell.y * 128 + cell.x],
                   (uint)((apex ? aResp : rw.x) * 1000.0f) * 1048576u +
                   id.y * 1024u + id.x);
    uint idx;
    InterlockedAdd(uMisc[8], 1u, idx);
    if (idx >= MAXPINE) { InterlockedAdd(uMisc[8], -1u); return; }
    // v14: 顶尖候选记录自己子尺度链的峰 (W,resp), 团块候选仍用全尺度最优
    uPine[idx] = uint4(id.x, id.y,
                       (apex ? (0x8000u | (uint)aW) : (uint)rw.y),
                       (uint)((apex ? aResp : rw.x) * 1000.0f));
}

// v12 行宽剖面工具: (cx,y) 行 vegBit 宽度 (中心→两侧, 步2px, 扫到暗缝断)
int rowWAt(int cx, int y, int scan) {
    if (y < 0 || y >= WORK) return 0;
    // v14: 中心非植被时水平吸附最近 veg (≤4px) — 树尖行中心常是暗枝缝
    //   (顶尖过 slotBit 纹理判据但 vegBit 绿门更严), 不吸附则 w=0 → Hs=0
    //   → 单树全灭 (实测 尺寸拒 504/541)
    if (!vegBit(featTex.Load(int3(cx, y, 0)))) {
        bool found = false;
        [loop] for (int d = 1; d <= 4 && !found; d++) {
            int xr = clamp(cx + d, 0, WORK - 1);
            int xl = clamp(cx - d, 0, WORK - 1);
            if (vegBit(featTex.Load(int3(xr, y, 0)))) { cx = xr; found = true; }
            else if (vegBit(featTex.Load(int3(xl, y, 0)))) { cx = xl; found = true; }
        }
        if (!found) return 0;
    }
    int w = 0;
    [loop] for (int xl = cx; xl >= max(cx - scan, 0); xl -= 2) {
        if (!vegBit(featTex.Load(int3(xl, y, 0)))) break;
        w += 2;
    }
    [loop] for (int xr = cx + 1; xr <= min(cx + scan, WORK - 1); xr += 2) {
        if (!vegBit(featTex.Load(int3(xr, y, 0)))) break;
        w += 2;
    }
    return w;
}

[numthreads(64, 1, 1)]
void csPineCompact(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    uint cnt = uMisc[8];
    if (i >= cnt || i >= MAXPINE) return;
    uint4 c = uPine[i];
    // r27c: 8px 格 (uCell 128², 松树通道内清零复用) — 16px 格的 3×3
    //   NMS=48px 抑制把密林近邻松树 (间距 20-35px) 合并 (33棵)
    uint2 cell = min(c.xy / 8u, uint2(127, 127));
    uint v = uCell[cell.y * 128 + cell.x];
    if ((v & 1048575u) != (c.y * 1024u + c.x)) {
        InterlockedAdd(uMisc[18], 1u);   // 诊断: 非格冠军
        return;
    }
    // ── v12 行宽剖面树尺寸提取 (风主 #8000 "那么大的松树瞎了吗"):
    //   固定尺度三角核与实际树冠失配 — 最大松树 (高225工作px) 超尺度表
    //   且大核核外=邻树植被 → cover 崩 → 漏配; 密林平台响应偏小 → 中小
    //   树三角只有树冠一半。直接从像素量树 (响应只做候选触发):
    //   · 树尖: 种子行向上扫到行宽<4 (种子常在冠中部受光团, 顶要上修)
    //   · 冠底: 行宽停止增长 (连续6行) 或暗缝闭合或上限
    //   · W*/H* = 实测冠底宽/树高 (多大 = 像素说的算, 编码 P.z=W|(H<<8))
    //   · 三角线性度: 剖面 8 行采样 vs 相似三角预测 — 拒草坡/岩面
    //     (剖面无界=被 scan 截断平顶) 与非三角树; 密林暗缝扰动 → 响应
    //     强 (≥0.34) 时豁免 (模板+像素双证据)
    int cx = (int)c.x, cy = (int)c.y;
    // v13 (通用几何先验, 无图特化参数):
    // · 峰上溯: 响应图值=以该点为核顶的最佳尺度, 种子(受光冠心)常在冠
    //   中部 → 沿列向上找响应峰 (尺度更大且响应更强的位置=真实树尖)。
    //   上溯半径 2×种子尺度 (树尖到冠心 ≤ 一个模板高, 锥比先验)。
    // · 尺寸: 从峰向下剖面量行宽, 深度 = 2×锥比×尺度 (覆盖模板底 2 倍),
    //   Ws ∈ [0.5, 2]×尺度 (单树感知宽边界, 超界=树团截断)
    // v14: 顶尖候选 c.z bit15=1 (aW≤64 高位空闲) — 树尖=亮度局部极大,
    //   本身就是冠顶, 跳过峰上溯 (上溯会把 yTop 拖进上方邻树 → Hs 异常)
    bool isApex = (c.z & 0x8000u) != 0u;
    float2 rwp = float2((float)c.w * 0.001f, (float)(c.z & 0x7FFFu));
    // v14: 尺度域守卫 — respRd 存的是全尺度最优, 密林里树尖上方必有更大
    //   团级响应, 无守卫的上溯让 respW 跳变团级 → 巨三角复活 (实测 pineN
    //   194→三角仍 300px+)。上溯/剖面全部锁定在候选自身尺度域 ≤1.3×。
    int respW0 = max((int)(c.z & 0x7FFFu), 4);
    int yPeak = cy;
    int upMax = (int)rwp.y * 2;
    if (isApex) upMax = 0;
    [loop] for (int dy = -2; dy >= -upMax; dy -= 2) {
        int qy = cy + dy;
        if (qy < 0) break;
        float2 rq = respRd.Load(int3(int2(cx, qy), 0));
        if (rq.y > respW0 * 13 / 10 + 4) break;   // 跳出自身尺度域=邻团
        if (rq.x > rwp.x) { rwp = rq; yPeak = qy; }
    }
    int respW = min(max((int)rwp.y, 4), respW0 * 13 / 10 + 4);
    // v14: 剖面深度/宽度全部收敛到匹配模板尺度 (单树) — 旧 3.1×深度+2×宽
    //   让行宽剖面在密林沿树团连续增长 → 团级 Ws/Hs → 巨三角+超大 NMS
    //   互抑半径 → 一团一三角 (风主 #8000 复审实锤)。锥比先验: H=1.55W。
    int scanDepth = respW * 2;
    int yTop = yPeak;
    [loop] for (int yu = yPeak - 2; yu >= max(yPeak - respW, 0); yu -= 2) {
        if (rowWAt(cx, yu, 200) < 4) break;
        yTop = yu;
    }
    int wMax = max(rowWAt(cx, yTop, 200), respW / 2);
    int yBase = yTop, stall = 0, gap = 0;
    [loop] for (int y = yTop + 2; y < min(yTop + scanDepth, WORK - 1); y += 2) {
        int w = rowWAt(cx, y, 200);
        if (w <= 0) {
            // v14: 暗缝容忍 8 行 (16px) — 受光树尖正下方常是自阴影暗带
            //   (lum极大=亮梢, 下方冠体暗), 立断致 Hs<8 全灭
            if (++gap > 8) break;
            continue;
        }
        gap = 0;
        yBase = y;
        if (w > wMax) { wMax = w; stall = 0; }
        else if (++stall >= 6) break;            // 冠底 (宽不再增)
    }
    int Hs = yBase - yTop;
    if (Hs > respW * 2) Hs = respW * 2;          // v14: 锥比先验上限
    int Ws = clamp(wMax, respW / 2, respW * 13 / 10);
    if (Hs < 8) {
        InterlockedAdd(uMisc[19], 1u);   // 诊断: Hs<8
        return;
    }
    if (Ws < 4) {
        InterlockedAdd(uMisc[25], 1u);   // 诊断: Ws<4 (打印值含 trunkScan hit)
        return;
    }
    // NMS 半径 = 三角底半宽的格数 (半宽/16px, 上限 8) — 互抑距离=树心
    //   间距下限, 连续公式替代查表
    uint sc = c.w;
    int R = clamp(Ws / 20, 1, 6);
    [loop] for (int dy = -R; dy <= R; dy++)
        [loop] for (int dx = -R; dx <= R; dx++) {
            if (!dx && !dy) continue;
            int2 q = (int2)cell + int2(dx, dy);
            if (any(q < 0) || any(q >= 128)) continue;
            if ((uCell[(uint)q.y * 128u + (uint)q.x] >> 20) > sc + 60u) {
                // v14: 主导阈值 0.06 — 0.01 让同亮度近邻尖峰互灭到只剩 2
                InterlockedAdd(uMisc[26], 1u);   // 诊断: NMS 互抑
                return;
            }
        }
    uint idx;
    InterlockedAdd(uMisc[9], 1u, idx);
    if (idx >= MAXPINE) { InterlockedAdd(uMisc[9], -1u); return; }
    // 输出: P.xy=树尖修正顶点 P.z=W|(H<<8) P.w=resp (NMS 排序不变)
    uPine[MAXPINE + idx] = uint4((uint)cx, (uint)yTop,
                                 (uint)Ws | ((uint)clamp(Hs, 8, 400) << 8u),
                                 c.w);
}

// ============================================================================
// csPineFromSeed (r29i #8180): 松树候选 = 受光种子 (一棵一棵) — 每个种子
//   (受光冠心, 5×5格NMS后 ≥40px 间距) 在三角响应图取该点最佳尺度, 响应
//   ≥ 下限 → 松树候选。旧 csConePick 3×3 局部极大在密林响应平台只产
//   14-16 棵 (平台=整片冠区一个胜者, 与"一棵一棵"矛盾); 种子通道保证
//   每受光冠心 1 三角形。响应下限 PINETH-0.10: 平滑草斑/岩纹 (trust 地板
//   0.35 → resp≈0.1) 拒, 密林冠 (cover0.3+层理→0.3+) 过。
//   输出布局与 csConePick 一致: uPine[0..]=候选 + uCell 格冠军
//   (csPineCompact 无改动消费: 格冠军校验 + NMS → uPine[512..] 尾段)。
// ============================================================================
[numthreads(64, 1, 1)]
void csPineFromSeed(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= (uint)SEEDN || i >= MAXSEED) return;
    uint4 c = uCand[MAXCAND + i];
    if (c.w == 0u) return;                                  // 无效/已打洞
    int2 p = clamp((int2)c.xy, int2(0, 0), int2(WORK - 1, WORK - 1));
    float2 rw = respRd.Load(int3(p, 0));
    if (rw.x < PINETH || rw.y < 4.0f) return;   // v13: 门限统一 (分段补丁废除)
    InterlockedMax(uCell[(uint)min(p.y / 8u, 127u) * 128u +
                         (uint)min(p.x / 8u, 127u)],
                   (uint)(rw.x * 1000.0f) * 1048576u +
                   (uint)p.y * 1024u + (uint)p.x);
    uint idx;
    InterlockedAdd(uMisc[8], 1u, idx);
    if (idx >= MAXPINE) { InterlockedAdd(uMisc[8], -1u); return; }
    uPine[idx] = uint4(c.xy, (uint)rw.y, (uint)(rw.x * 1000.0f));
}

// 三角形内种子打洞: uCand[MAXCAND+i].w=0 (SeedLabel 跳洞, 槽位空出);
// 被删槽位让给松树 (uPineSlot[p]=i, InterlockedExchange 优先占用)
[numthreads(64, 1, 1)]
void csSeedFilter(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= (uint)SEEDN || i >= MAXSEED) return;
    uint4 c = uCand[MAXCAND + i];
    if (c.w == 0u) return;
    float sx = (float)c.x, sy = (float)c.y;
    uint pn = uMisc[9];
    [loop] for (uint p = 0; p < pn && p < MAXPINE; p++) {
        uint4 P = uPine[MAXPINE + p];
        float dx = sx - (float)P.x, dy = sy - (float)P.y;
        // v12: P.z=W|(H<<8) 编码 (实测树宽/高), P.xy=树尖修正顶点
        float W = (float)(P.z & 255u), H = (float)(P.z >> 8u);
        float hw = W * 0.5f;
        float lim = hw * ((dy > 0.0f) ? (dy / H) : 0.2f) * 1.35f + 2.0f;
        if (dy > -H * 0.15f && dy < H * 1.05f && abs(dx) < lim) {
            uint prev;
            InterlockedExchange(uPineSlot[p], i, prev);
            if (prev == 0xFFFFFFFFu) uCand[MAXCAND + i].w = 0u;
            return;
        }
    }
}

// ============================================================================
// csTrunkScan (v12j→v13): 近景巨树通道 — 湖岸巨杉高 400-600 工作px (冠幅
//   150-240) 超出三角响应尺度有效域, 且冠稀疏 (透光枝叶) 使核内覆盖崩 →
//   响应路线结构性漏配。巨树最显著的关键特征 = 树干 (用户: 匹配"树干"关
//   键特征!): 竖向干色线段 (连续 ≥32 行) 顶部连接植被冠 (冠底)。
//   干段顶=冠底 → 向上无界剖面量冠 (W*/H*) → 追加 uPine 尾段 (编码
//   P.z=W|(H<<8) 同 compact; emit/Purge/SeedFilter 全兼容)。
//   去重: uPineSlot 列组独占 (x/8, 此阶段 uPineSlot 未用)。
// ============================================================================
// v13: 干像素三态 (色彩系先验 — 树干=棕/灰系 yell=r-b≥-15; 水面/天空=
//   蓝系 yell<-15; 植被=vegBit) + 干色连续宽 ≤48 (岩壁/土壤大块排除)。
//   纯系分类, 与具体图的亮度无关
int trunkColAt(int x, int y) {
    if (y < 0 || y >= WORK || x < 0 || x >= WORK) return 999;
    uint pv = featTex.Load(int3(x, y, 0));
    if (vegBit(pv)) return 0;                   // 植被 = 冠
    if (featYell(pv) < -15.0f) return 999;      // 蓝系 (水/天/冷阴影)
    int l = 0, r = 0;
    [loop] for (int xl = x - 2; xl >= max(x - 24, 0); xl -= 2) {
        uint p2 = featTex.Load(int3(xl, y, 0));
        if (vegBit(p2) || featYell(p2) < -15.0f) break;
        l += 2;
    }
    [loop] for (int xr = x + 2; xr <= min(x + 24, WORK - 1); xr += 2) {
        uint p2 = featTex.Load(int3(xr, y, 0));
        if (vegBit(p2) || featYell(p2) < -15.0f) break;
        r += 2;
    }
    if (2 + l + r > 48) return 999;             // 干色宽 >48 = 岩壁/土壤块
    return 1;                                   // 干色 (棕/灰系窄条)
}

[numthreads(256, 1, 1)]
void csTrunkScan(uint3 id : SV_DispatchThreadID) {
    int x = (int)id.x * 4 + 2;
    if (x >= WORK) return;
    // v13 竖向干段扫描 + gap 容忍 4 行 (形态学闭4px+竖腐蚀32行的逐列
    //   等价; 枝叶/光影横切干产生的 1-2 行断裂被闭合)。
    // 冠连接: 干段顶上方 400 行内有过冠行 (树干上接树冠 = 树; 岩缝/灯杆
    //   无冠连接, 通用几何排除)
    int n = 0, top = -1, gap = 0;
    int yTrunkBase = -1;
    [loop] for (int y = 0; y < WORK; y += 2) {
        int c = trunkColAt(x, y);
        if (c == 1) {
            if (n == 0) top = y;
            n += 2; gap = 0;
        } else {
            gap += 2;
            if (gap > 4) {
                if (n >= 32 && top >= 0) {
                    bool hasCrown = false;
                    [loop] for (int yc = max(top - 400, 0); yc < top; yc += 2) {
                        if (trunkColAt(x, yc) == 0) { hasCrown = true; break; }
                    }
                    if (hasCrown) { yTrunkBase = top; break; }  // 冠底=干段顶
                }
                n = 0; top = -1; gap = 0;
            }
        }
    }
    if (yTrunkBase < 0) return;
    InterlockedAdd(uMisc[25], 1u);          // 诊断: 干段命中数
    // 列组独占去重 (同干邻近列 2-5 线程命中)
    uint prev;
    InterlockedCompareExchange(uPineSlot[(uint)(x / 8u) & 511u],
                               0xFFFFFFFFu, 1u, prev);
    if (prev != 0xFFFFFFFFu) return;
    // 冠底向上无界剖面 — 零行容忍 3 (巨冠枝叶稀疏, vegBit 断续; 连续
    //   3 行无植被才视为冠顶/暗缝)
    // 冠底向上无界剖面 — 冠宽 = 从干中心到蓝系背景 (湖/天) 的行宽
    //   (巨冠枝叶 veg/干色交错, vegBit 一维扫描在叶隙即断 → 只量出受光
    //   冠团; 背景判据量出视觉冠宽)。行推进: 连续 3 行全蓝才视为冠顶。
    int wMax = 0, yTop = yTrunkBase, stall = 0, zeroRun = 0;
    [loop] for (int y2 = yTrunkBase; y2 >= max(yTrunkBase - 700, 0);
                y2 -= 2) {
        int w = 0;
        int l = 0, r = 0;
        [loop] for (int xl = x; xl >= max(x - 260, 0); xl -= 2) {
            uint p2 = featTex.Load(int3(xl, y2, 0));
            if (!vegBit(p2) && featYell(p2) < -15.0f) break;
            l += 2;
        }
        [loop] for (int xr = x + 1; xr <= min(x + 260, WORK - 1); xr += 2) {
            uint p2 = featTex.Load(int3(xr, y2, 0));
            if (!vegBit(p2) && featYell(p2) < -15.0f) break;
            r += 2;
        }
        w = l + r;
        if (w <= 0) {
            if (++zeroRun >= 3) break;
            continue;
        }
        zeroRun = 0;
        yTop = y2;
        if (w > wMax) { wMax = w; stall = 0; }
        else if (++stall >= 10) break;
    }
    int Hs = yTrunkBase - yTop;
    int Ws = clamp(wMax, 48, 240);
    if (Hs < 100 || Ws < 60) return;    // 最小巨树: 冠高 100 (~10% 图高),
                                        // 冠宽 60 (干宽上限 24 的 2.5 倍)
    uint idx;
    InterlockedAdd(uMisc[9], 1u, idx);
    InterlockedAdd(uMisc[23], 1u);          // 诊断: trunk 通过数
    if (idx >= MAXPINE) { InterlockedAdd(uMisc[9], -1u); return; }
    uPine[MAXPINE + idx] = uint4((uint)x, (uint)yTop,
                                 (uint)Ws | ((uint)clamp(Hs, 8, 400) << 8u),
                                 900u);               // P.w=高响应 (NMS排序)
}

[numthreads(8, 8, 1)]
void csGeoStep(uint3 id : SV_DispatchThreadID) {
    if (id.x >= WORK || id.y >= WORK) return;
    uint2 p = id.xy;
    uint f = featTex.Load(int3(p, 0));
    if (!slotBit(f)) { uLabel[p] = 0u; uCost[p] = 0u; return; }
    uint best = labelIn.Load(int3(p, 0));
    float bc = asfloat(costIn.Load(int3(p, 0)));
    float lumP = featLum(f);
    [loop] for (int dy = -1; dy <= 1; dy++)
        [loop] for (int dx = -1; dx <= 1; dx++) {
            if (!dx && !dy) continue;
            int2 q = int2(p) + int2(dx, dy);
            if (any(q < 0) || any(q >= WORK)) continue;
            uint l = labelIn.Load(int3(q, 0));
            if (!l) continue;                       // mask外/未到达: 不传播
            uint fn = featTex.Load(int3(q, 0));
            // r27 植被屏障: 非植被色相 (蓝天/白云/雪坡/裸岩) 传播不过去
            //   → 实体域天然限制在植被连续区内, 轮廓不包天空
            //   veg=GLO-4 弱植被下限: 树冠阴影 green 3-12 / 秋叶暗部
            //   yell 40+ 仍可通过
            float vegN = max(featGreen(fn), featYell(fn) * 0.6f);
            if (vegN < GLO - 4.0) continue;
            float c = asfloat(costIn.Load(int3(q, 0)));
            float st = (dx && dy) ? 1.4142 : 1.0;
            float nc = c + st + LAM * abs(lumP - featLum(fn));
            if (nc < bc) {
                if (best == 0u || nc < bc - 1e-4) best = l;  // 微差保label稳定
                bc = nc;
            }
        }
    uLabel[p] = best;
    uCost[p] = asuint(bc);
}

// ============================================================================
// csAggregate: per-seed 统计 (仅 slot mask 内)
//  [0]面积 [1]sumX [2]sumY [3]minX [4]maxX+1 [5]minY [6]maxY+1
//  [7]sumL [8]sumYell+128 [9]sumGreen+128
// ============================================================================
[numthreads(8, 8, 1)]
void csAggregate(uint3 id : SV_DispatchThreadID) {
    if (id.x >= WORK || id.y >= WORK) return;
    uint p = featTex.Load(int3(id.xy, 0));
    if (!slotBit(p)) return;
    uint l = labelIn.Load(int3(id.xy, 0));
    if (!l) return;
    uint b = (slotBase() + (l - 1u)) * 10u;     // 每 seed 10 个字段
    InterlockedAdd(uStatsE[b + 0], 1u);
    InterlockedAdd(uStatsE[b + 1], id.x);
    InterlockedAdd(uStatsE[b + 2], id.y);
    InterlockedMin(uStatsE[b + 3], id.x);
    InterlockedMax(uStatsE[b + 4], id.x + 1u);
    InterlockedMin(uStatsE[b + 5], id.y);
    InterlockedMax(uStatsE[b + 6], id.y + 1u);
    InterlockedAdd(uStatsE[b + 7], (uint)featLum(p));
    InterlockedAdd(uStatsE[b + 8], (uint)(featYell(p) + 128.0));
    InterlockedAdd(uStatsE[b + 9], (uint)(featGreen(p) + 128.0));
}

// ============================================================================
// csRowSpans: per-seed 每行 [minX, maxX)
// ============================================================================
[numthreads(8, 8, 1)]
void csRowSpans(uint3 id : SV_DispatchThreadID) {
    if (id.x >= WORK || id.y >= WORK) return;
    if (!slotBit(featTex.Load(int3(id.xy, 0)))) return;
    uint l = labelIn.Load(int3(id.xy, 0));
    if (!l) return;
    uint r = (slotBase() + (l - 1u)) * WORK + id.y;
    InterlockedMin(uSpMin[r], id.x);
    InterlockedMax(uSpMax[r], id.x + 1u);
}

// ============================================================================
// csFill1..7: 通用填充 — 目标=对应寄存器 (值=FILLVAL, 数量=FILLCNT)
//   (u0=特征纹理全区域写, 无需填充)
// ============================================================================
[numthreads(256, 1, 1)]
void csFill1(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)FILLCNT) uMisc[(uint)FILLOFF + id.x] = (uint)FILLVAL;
}
[numthreads(256, 1, 1)]
void csFill2(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)FILLCNT) uCand[id.x] = uint4(FILLVAL, FILLVAL, FILLVAL, FILLVAL);
}
[numthreads(256, 1, 1)]
void csFill3(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)FILLCNT) uCell[id.x] = (uint)FILLVAL;
}
[numthreads(256, 1, 1)]
void csFill5(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)FILLCNT) uStatsE[id.x] = (uint)FILLVAL;
}
[numthreads(256, 1, 1)]
void csFill6(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)FILLCNT) uSpMin[id.x] = (uint)FILLVAL;
}
[numthreads(256, 1, 1)]
void csFill7(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)FILLCNT) uSpMax[id.x] = (uint)FILLVAL;
}
