// ============================================================================
// cs_recog_b.hlsl — #1694 v10 GPU识别 管线B (分型/树干曲线/树冠封闭曲线/
//                   草叶垂柳枝条链)
//  (管线A: cs_recog_a.hlsl — 特征/种子/JFA/聚合/行跨度)
//
// 输出 = 风主 #8086 物理数据模型:
//   kind0 树干:  1条曲线 (根→冠底中心线, 带半宽)
//   kind1 树冠:  1条封闭曲线包围树冠 (行凸包裂缝多边形, 精确匹配像素轮廓)
//   kind2 垂柳枝条 / kind3 草茎叶: 1条曲线带宽度
// ============================================================================
#define WORK    1024
#define MAXCAND 32768
#define MAXSEED 1024
#define MAXCURVE 6144
#define MAXPT   (1 << 20)
#define MAXRUN  131072    // r9: 局部峰60%阈浅谷拆分 → 游程数暴涨 (旧65536
                          //   会截断草甸底部拆分段)

cbuffer CB : register(b0) {
    float4 r0;   // x=imgW y=imgH z=maskMres w=0
    float4 r1;   // x=slot(0=F/1=G) y=gHi z=gLo w=maskMeanL
    float4 r2;   // x=lumHi y=lumLo z=minCells w=cellSize
    float4 r3;   // x=candCount y=seedCount z=fillCount w=jfaStep
    float4 r4;   // x=chainMinRows y=chainStep z=contourMaxSide w=trunkStep
    float4 r5;   // x=willowMaxHalfW(work px) y=fillValue z=0 w=0
};
#define IMGW     r0.x
#define IMGH     r0.y
#define SLOT     r1.x
#define GHI      r1.y   // 绿优势种子门 (r10 列扫描叶尖轮廓用, 同管线A)
#define GLO      r1.z
#define MINCELLS r2.z
#define CHMIN    r4.x
#define CHSTEP   r4.y
#define CTMAX    r4.z
#define TRSTEP   r4.w
#define WMAXHW   r5.x
#define AMPQ     r5.w   // 纹理幅值门限 (与管线A一致)

// ── SRV ────────────────────────────────────────────────────────────────
Texture2D<uint> featTex      : register(t3);   // 打包特征 (见管线A工具注释)
Texture2D<float> maskTex     : register(t5);   // v12: 槽 mask (PineEmit 底收缩)
StructuredBuffer<uint>   spanMinRd : register(t6);
StructuredBuffer<uint>   spanMaxRd : register(t7);
StructuredBuffer<uint>   statsRd   : register(t8);  // 10 uint/seed
StructuredBuffer<uint4>  runRd     : register(t9);
StructuredBuffer<uint>   runPrevRd : register(t10);
StructuredBuffer<uint>   rowOffRd  : register(t11); // WORK+1
StructuredBuffer<float4> entRd     : register(t12); // EntityG 4×float4
StructuredBuffer<uint>   tipsRd   : register(t13); // 叶尖段索引 (csTips GPU 提取)
StructuredBuffer<uint>   childCntRd : register(t14); // 段子计数 (csStitch 累计)

// uAux(r25): 复用寄存器槽4 的通用辅助缓冲 (旧 uRowCnt 声明并入此名) —
//   csRunCount/csRowPrefix 期绑 bRowCnt (每行子游程数), csStitch 期绑
//   bChildCnt (段子计数原子累计), csTips 期绑 bTips (叶尖紧凑输出)。
//   D3D11 UAV 绑定按 dispatch 动态换, 寄存器声明按核独立, 单声明无冲突。
RWStructuredBuffer<uint> uAux : register(u4);

// ── UAV (8个: u0..u7) ──────────────────────────────────────────────────
RWStructuredBuffer<uint>   uMisc   : register(u0);
// uMisc: [4]ptCnt [5]hdrCnt [10]诊断:最大实体面积 [11]剔:area不足
//        [12]剔:行稀疏 [13]轮廓keep到达 [14]轮廓发出 [15]剔:绿优势低/fill弥散
//        [26]叶尖计数(csTips)
RWStructuredBuffer<float4> uEnt    : register(u1);  // 1024×4 float4 实体
RWStructuredBuffer<int4>   uCHdr   : register(u2);  // 曲线头 MAXCURVE
RWStructuredBuffer<float4> uCPt    : register(u3);  // 曲线点 MAXPT
RWStructuredBuffer<uint>   uRowOff : register(u5);  // WORK+1
RWStructuredBuffer<uint4>  uRun    : register(u6);  // MAXRUN
RWStructuredBuffer<uint>   uRunPrev: register(u7);  // MAXRUN
// r27b 松树通道 (csPinePurge/csPineEmit 引用; u4/u5 与 uAux/uRowOff 同
//   寄存器 — 各核独立引用, fxc 按入口解析)
RWStructuredBuffer<uint4> uPine    : register(u4);   // 尾段=松树表
RWStructuredBuffer<uint>  uPineSlot: register(u5);   // 松树→槽位
// v16: 根游程ID随曲线导出 (csChainEmit 经 kindSpecies 高位打包, CPU 解析
//   后按同根分组做方向聚类 — 见 appendHdr 注释), 无需 GPU 选举表。


// ── 工具 (特征打包同管线A: lum|grn+128<<8|yel+128<<16|slotbits+ampQ<<2) ──
float featLum(uint p)   { return (float)(p & 255u); }
float featGreen(uint p) { return (float)((p >> 8) & 255u) - 128.0; }
float featYell(uint p)  { return (float)((p >> 16) & 255u) - 128.0; }
uint  featBits(uint p)  { return (p >> 24) & 255u; }
uint  featAmpQ(uint p)  { return (featBits(p) >> 2) & 63u; }
// slotBit = 槽掩码 AND 纹理可信 (与管线A统一: 树干采样/游程链只走真实植被;
//   纹理阈亮度自适应 — 暗森林保护, 见管线A slotBit 注释)
bool  slotBit(uint p) {
    if ((featBits(p) & (SLOT < 0.5 ? 1u : 2u)) == 0u) return false;
    // r28c: 森林槽横条纹否决 (ampQ LSB=涟漪/岸滩水线) — 干/冠采样不入倒影
    if (SLOT < 0.5f && (featAmpQ(p) & 1u)) return false;
    float thr = max(AMPQ, featLum(p) * 0.05);
    return featAmpQ(p) >= (uint)clamp(thr, 0.0, 63.0);
}
uint  slotBase()          { return SLOT < 0.5 ? 0u : 1024u; }
uint  slotId()            { return SLOT < 0.5 ? 0u : 1u; }
// r27b: 植被可信位 (松树干采样用) — 槽 mask ∧ 植被色相, 无纹理门 (平滑冠)
bool  vegBitB(uint p) {
    if ((featBits(p) & (SLOT < 0.5 ? 1u : 2u)) == 0u) return false;
    return max(featGreen(p), featYell(p) * 0.6f) >= GLO - 3.0f;
}


// 预留曲线点区段: 返回起始索引; 容量满 → -1
int reservePts(uint n) {
    uint old;
    InterlockedAdd(uMisc[4], n, old);
    if (old + n > MAXPT) {
        InterlockedAdd(uMisc[4], -(int)n);
        InterlockedAdd(uMisc[22], 1u);          // 诊断: 点容量拒
        return -1;
    }
    return (int)old;
}
// v16: rootRun = 链头游程索引 (同根游程=同一叶基; 打包进 kindSpecies 高
//   位 — kind*16+species ≤111 占8位, rootRun ≤131071 占17位, 共25<32)。
//   CPU 据此同根分组做方向聚类 (平行脊=同叶合并, 发散方向=独立叶保留)。
bool appendHdr(int start, uint n, uint kindSpecies, uint slot, uint rootRun) {
    uint old;
    InterlockedAdd(uMisc[5], 1, old);
    if (old >= MAXCURVE) {
        InterlockedAdd(uMisc[5], -1);
        InterlockedAdd(uMisc[23], 1u);          // 诊断: 头容量拒
        return false;
    }
    uCHdr[old] = int4(start, (int)n,
                      (int)(kindSpecies + (rootRun << 8)), (int)slot);
    return true;
}
void writeCurve(in float4 pts[32], uint n, uint kind, uint species,
                uint rootRun) {
    if (n < 2u) {
        InterlockedAdd(uMisc[24], 1u);          // 诊断: 点数<2
        return;
    }
    int s = reservePts(n);
    if (s < 0) return;
    [loop] for (uint k = 0; k < n; k++) uCPt[s + k] = pts[k];
    appendHdr(s, n, kind * 16u + species, slotId(), rootRun);
}
// 行宽 (无效行=0)
uint rowWidth(uint base, uint row) {
    uint mn = spanMinRd[base * WORK + row], mx = spanMaxRd[base * WORK + row];
    return (mx == 0u || mx <= mn) ? 0u : mx - mn;
}
// 行内最近 on 像素及其连续段半宽 (工作px; 无 on → x=-1) — 树干物理采样
// (x 扫描与段扩展均带绝对保险丝 ≤1100 步: 数据损坏也不会长跑)
// r27d: win>0 时只在 [fromX-win, fromX+win] 窗口内找 on — 全span搜索会把
//   合并流域里其它树的像素当干点 (干/冠错位随机, fb 审计黄线乱落根因)
float4 rowOn(uint base, uint row, uint fromX, uint win) {
    if (row >= WORK) return float4(-1, 0, 0, 0);
    uint mn = spanMinRd[base * WORK + row], mx = spanMaxRd[base * WORK + row];
    if (mx <= mn || mx == 0u) return float4(-1, 0, 0, 0);
    if (mn >= WORK || mx > WORK) return float4(-1, 0, 0, 0);
    int lo = (fromX > win) ? (int)(fromX - win) : 0;
    int hi = (int)min(fromX + win, mx - 1u);
    if (lo < (int)mn) lo = (int)mn;
    if (hi < lo) return float4(-1, 0, 0, 0);
    int best = -1; uint bestD = 0xFFFFFFFFu;
    uint guard = 0;
    [loop] for (int x = lo; x <= hi && guard < 1100u; x++, guard++) {
        if (!slotBit(featTex.Load(int3(x, row, 0)))) continue;
        uint d = (x > (int)fromX) ? x - fromX : fromX - x;
        if (d < bestD) { bestD = d; best = x; }
    }
    if (best < 0) return float4(-1, 0, 0, 0);
    int a = best, b = best + 1;                      // 含 best 的连续 on 段
    [loop] while (a > (int)mn &&
                  slotBit(featTex.Load(int3(a - 1, row, 0))) &&
                  (uint)(best - a) < 1100u) a--;
    [loop] while (b < (int)mx &&
                  slotBit(featTex.Load(int3(b, row, 0))) &&
                  (uint)(b - best) < 1100u) b++;
    return float4((float)best, (float)(b - a) * 0.5f, 0, 0);
}
// r29g5c: 干贯通采样 — 域span把冠底以下划给别域/无主 (测地分割沿冠间
//   暗缝走, 树干区常被切出) → rowOn 域空 miss≥3 → 干线短小不贯通冠底到
//   地面 (crop_treeL 1:1 实证黄杆只有几像素)。本版: 域内有 span 走域内
//   (严格防劫持, r27d 行为); 域空行回退窗口内全行扫 — 冠下地面/干区
//   真植被像素支撑干贯通; 窗口 (±12%峰宽 clamp 2..14) 仍防远邻树劫持
float4 rowOnTrunk(uint base, uint row, uint fromX, uint win) {
    float4 s = rowOn(base, row, fromX, win);
    if (s.x >= 0.0f) return s;
    if (row >= WORK) return float4(-1, 0, 0, 0);
    int lo = (fromX > win) ? (int)(fromX - win) : 0;
    int hi = (int)min(fromX + win, (uint)(WORK - 1));
    int best = -1; uint bestD = 0xFFFFFFFFu;
    uint guard = 0;
    [loop] for (int x = lo; x <= hi && guard < 1100u; x++, guard++) {
        if (!slotBit(featTex.Load(int3(x, row, 0)))) continue;
        uint d = (x > (int)fromX) ? x - fromX : fromX - x;
        if (d < bestD) { bestD = d; best = x; }
    }
    if (best < 0) return float4(-1, 0, 0, 0);
    int a = best, b = best + 1;
    [loop] while (a > 0 &&
                  slotBit(featTex.Load(int3(a - 1, row, 0))) &&
                  (uint)(best - a) < 1100u) a--;
    [loop] while (b < (int)WORK &&
                  slotBit(featTex.Load(int3(b, row, 0))) &&
                  (uint)(b - best) < 1100u) b++;
    return float4((float)best, (float)(b - a) * 0.5f, 0, 0);
}

// ============================================================================
// csClassify: 行宽剖面 → crownV/锥度/干柱 → 树种/草种判别 + 树干物理曲线
//   阈值 = CPU v9.1 离线校准值 (松=锥形三角冠 coneT>1.45, 柳=亮黄绿
//   ymean>24, 阔叶=圆冠 fill>0.55, 灌木=宽扁贴地; 芦苇=高瘦 aspect>2.6,
//   苜蓿=致密团 fill>0.72, 短叶=贴地薄层 hU<0.015, 长叶=其余)
// ============================================================================
[numthreads(64, 1, 1)]
void csClassify(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= MAXSEED) return;
    uint base = slotBase() + i;
    uint sb = base * 10u;                       // 每 seed 10 个字段的扁平索引
    uint area = statsRd[sb + 0];
    uint prevMax;
    InterlockedMax(uMisc[10], min(area, 0xFFFFFFFEu), prevMax);
    if (area < (uint)MINCELLS) {
        if (area > 0u) InterlockedAdd(uMisc[11], 1u);   // 空种子槽位不计数
        uEnt[base * 4u + 2u] = float4(0, 0, 0, 0);          // keep=0
        return;
    }
    uint minX = statsRd[sb + 3], maxX = statsRd[sb + 4] - 1u;   // 存储为+1
    uint minY = statsRd[sb + 5], maxY = statsRd[sb + 6] - 1u;   // → 含端行号
    if (maxY <= minY || maxX <= minX) {
        InterlockedAdd(uMisc[11], 1u);
        uEnt[base * 4u + 2u] = float4(0, 0, 0, 0);
        return;
    }
    // ── 主连续带 (#1694 三轮根治): Voronoi 域=全图剖分, 域的 slotBit 像素
    //   不连续 (远端杂散像素拉大 bbox → 行覆盖失真, 97% 实体被行稀误杀).
    //   实体主体 = 自根向上扫连续 nonEmpty 带 (空行间隙≤2 容忍), 带外忽略 ──
    uint bandTop = minY;
    {
        int gap = 0;
        bool started = false;
        [loop] for (int r = (int)maxY; r >= (int)minY; r--) {
            uint w = rowWidth(base, (uint)r);
            if (w > 0u) { started = true; gap = 0; bandTop = (uint)r; }
            else if (started) { if (++gap > 2u) break; }
        }
    }
    uint bandRows = maxY - bandTop + 1u;
    if (bandRows < 6u) {
        InterlockedAdd(uMisc[12], 1u);
        uEnt[base * 4u + 2u] = float4(0, 0, 0, 0);          // keep=0
        return;
    }
    // ── 行宽剖面: 峰宽/锥度/冠底行 (带内, 自底向上首个 ≥45% 峰宽) ──
    uint peakW = 0;
    uint nonEmpty = 0;                                  // 带内非空行数
    [loop] for (uint r = bandTop; r <= maxY; r++) {
        uint w = rowWidth(base, r);
        peakW = max(peakW, w);
        if (w > 0u) nonEmpty++;
    }
    uint hpx = bandRows;
    // 带内行覆盖 <40% = 杂散碎片 → 剔除 (#1694: 33%挡不住, 50%误杀密林)
    if (nonEmpty * 5u < hpx * 2u) {
        InterlockedAdd(uMisc[12], 1u);
        uEnt[base * 4u + 2u] = float4(0, 0, 0, 0);      // keep=0
        return;
    }
    float wUp = 0, wLo = 0;
    [loop] for (uint r = bandTop; r <= maxY; r++) {
        float w = rowWidth(base, r);
        if (r < bandTop + hpx / 2u) wUp += w; else wLo += w;
    }
    uint nU = hpx / 2u, nL = hpx - nU;
    wUp = nU ? wUp / nU : 0.0f;
    wLo = nL ? wLo / nL : 0.0f;
    float coneT = wUp > 0.5f ? wLo / wUp : 1.0f;
    uint crownRow = bandTop;
    [loop] for (uint r = maxY; r > bandTop; r--)
        if (rowWidth(base, r) >= peakW * 45u / 100u) { crownRow = r; break; }
    // ── 几何/光谱特征 ──
    float inv = 1.0 / WORK;
    float cx = (statsRd[sb + 1] + 0.5f) / area * inv;
    float cy = (statsRd[sb + 2] + 0.5f) / area * inv;
    // 带内 x 极值 (全域极值被远端杂散像素污染 → fill/aspect/宽失真)
    uint bMinX = 0xFFFFFFFFu, bMaxX = 0;
    [loop] for (uint r = bandTop; r <= maxY; r++) {
        uint mn = spanMinRd[base * WORK + r], mx = spanMaxRd[base * WORK + r];
        if (mx == 0u || mx <= mn) continue;
        bMinX = min(bMinX, mn);
        bMaxX = max(bMaxX, mx);
    }
    if (bMaxX <= bMinX) {
        InterlockedAdd(uMisc[12], 1u);
        uEnt[base * 4u + 2u] = float4(0, 0, 0, 0);
        return;
    }
    // 植被门控: 实体平均植被度 (绿优势∨黄橙度×0.6) < 10 = 天空/岩石/水面
    //   聚合 (#1694 fb审计: 用户线框盖住天空时, 天空像素被 Voronoi 聚合成
    //   "树冠"包住天空 — 垃圾)。r27 黄橙兼容: 秋色杨树/落叶冠 meanGreen≈0
    //   但 meanYell 高
    float gmean = (float)statsRd[sb + 9] / (float)area - 128.0f;
    float ymeanPre = (float)statsRd[sb + 8] / (float)area - 128.0f;
    float vegMean = max(gmean, ymeanPre * 0.6f);
    // 域弥散: fill<0.10 = 带内像素极稀疏且分散 (碎片 Voronoi 域), 轮廓必然
    //   跨 mask 空洞 → 剔除 (#1694 二轮审计)
    float bbox = (float)hpx * (float)(bMaxX - bMinX + 1u);
    float fillPre = area / max(bbox, 1.0f);
    if (vegMean < 10.0f || fillPre < 0.10f) {
        InterlockedAdd(uMisc[15], 1u);
        uEnt[base * 4u + 2u] = float4(0, 0, 0, 0);          // keep=0
        return;
    }
    // r27: 横向带状实体剔除 (森林槽) — 湖面倒影/岸线水草条 (aspect<0.30
    //   且宽>61工作px) 非单树; 真单树冠 aspect 0.6-2.5, 对岸树带已被测地
    //   分割成单树 (树间天空缝隙=屏障)。aspect/wU 定义见下方 (269/265行)
    float rootY = (maxY + 0.5f) * inv;
    float vTop  = (bandTop + 0.5f) * inv;               // 带顶=冠顶 (杂散剔除后)
    float hU = hpx * inv;
    float wU = (bMaxX - bMinX) * inv;
    float fill = fillPre;                                // 同一式 (含+1防除0)
    float meanL = statsRd[sb + 7] / (float)area;
    float ymean = statsRd[sb + 8] / (float)area - 128.0f;
    float aspect = (hpx * IMGH) / max((float)(bMaxX - bMinX) * IMGW, 1.0f);
    if (SLOT < 0.5f && aspect < 0.30f) {   // 倒影条 wU 0.02-0.04 也剔 (小
        InterlockedAdd(uMisc[15], 1u);     // 倒影圈与远岸真树同宽, 纯aspect
        uEnt[base * 4u + 2u] = float4(0, 0, 0, 0);   // 区分: 条<0.30 树≥0.4)
        return;
    }
    // r29i #8180: 森林槽 = 松树专用 — 通用通道 (测地Voronoi域) 在密林产生
    //   锯齿纹理拼块"树冠" + 柳/阔/灌木误分类 (风主: 只有松树的图应该只有
    //   三角形树冠) → 森林实体一律 keep=0; 树实体/三角冠(kind5)/干(kind6)
    //   全部由松树模板通道 csPineEmit 产出。草槽 (SLOT≥0.5) 不受影响。
    if (SLOT < 0.5f) {
        uEnt[base * 4u + 2u] = float4(0, 0, 0, 0);          // keep=0
        return;
    }
    uint trunkRows = maxY - crownRow;
    // ── 分型 (#8053, CPU v9.1 阈值; 二轮审计收紧) ──
    //   柳树: 真柳=中大型宽冠+明显黄绿+锥度低 (山脊矮草甸 yell 噪声排除:
    //   ymean 24→32, 加 hU/aspect 下限)
    uint sp;
    if (SLOT < 0.5f) {
        if (hU < 0.045 && aspect < 0.62 && fill > 0.50 &&
            trunkRows * inv < hU * 0.35f)                          sp = 3;
        else if (ymean > 32.0 && meanL > 55.0 && coneT < 1.10 &&
                 hU > 0.05 && aspect < 1.6)                        sp = 1;
        else if (coneT > 1.45 && aspect > 0.8)                     sp = 0;
        else if (fill > 0.55 && aspect > 0.55 && aspect < 1.7)     sp = 2;
        else sp = (coneT > 1.2) ? 0u : 2u;
    } else {
        if (aspect > 2.6 && hU > 0.028)                            sp = 6;
        else if (fill > 0.72 && hU < 0.022)                        sp = 7;
        else if (hU < 0.015)                                       sp = 5;
        else                                                       sp = 4;
    }
    // ── 树干探测 (#8053): 冠底以下各行中轴均值 (干 = 根部真正锚) ──
    // r27: 干区行数 > 带高60% = 无可见短干 (冠悬空/干被冠遮) → 落地型处理
    //   (实测 marronbells: 湖岸树冠悬空, 旧判据输出从地面贯穿树冠的假长干)
    float trunkX = cx, rootX = cx;
    bool grounded = trunkRows <= 1u || trunkRows * 5u > bandRows * 3u;
    if (!grounded) {
        float tSum = 0; uint tN = 0;
        [loop] for (uint r = crownRow; r <= maxY; r++) {
            uint mn = spanMinRd[base * WORK + r], mx = spanMaxRd[base * WORK + r];
            if (mx == 0u || mx <= mn) continue;
            tSum += (mn + mx) * 0.5f; tN++;
        }
        if (tN > 0) trunkX = tSum / tN * inv;
    } else {
        trunkX = cx; rootX = cx;          // 根锚=冠底中轴 (不延伸进背景)
    }
    // ── 树干物理曲线 (kind0: 根→冠底 中心线带半宽) ──
    //  自底向上扫连续实心段 (#8086 匹配像素轮廓): 干轴=行内最近 on 像素,
    //  半宽=该处连续 on 段一半; 连续 3 采样行无 on 像素 → 干顶(冠底).
    //  曲线点 100% 落在槽 mask 内; 根端=干底, 实体根锚同步该位置.
    //  (局部数组 32: 老版 NVIDIA 驱动 JIT 对 CS 大局部数组+动态索引有
    //   已知 device-hung 缺陷 #1694, 2080B→512B 降低触发面)
    float4 pts[32]; uint np = 0;
    // r27: 树干半宽上限 6 工作px (真实干径; 旧无上限时冠内宽段被当干宽
    //   → 显示为粗黄柱, 风主审计打回)
    const float trunkHWMax = 6.0f;
    // r28c: 干搜索窗口 = ±12%峰宽 (clamp 2..14px) — 窗口过宽时干点沿
    //   岸滩亮条纹左右游走成波浪线 (fb 审计 "3"形抖动)
    uint trunkWin = (uint)clamp(peakW * 0.12f, 2.0f, 14.0f);
    if (!grounded) {
        // 根端: 自底向上最多回退8行找 span 有效行 (r29g5c: 4→8, 坡地冠底
        //   碎域容错). rowOnTrunk 失败不兜底 (均值/质心坐标偏离像素, 违反
        //   #8086 匹配像素轮廓)
        int rootRow = -1;
        float4 g = float4(-1, 0, 0, 0);
        [loop] for (uint k = 0u; k < 8u; k++) {
            uint rr = (maxY >= k) ? maxY - k : 0u;
            float4 s = rowOnTrunk(base, rr, (uint)(trunkX * WORK), trunkWin);
            if (s.x >= 0.0f) { rootRow = (int)rr; g = s; break; }
            if (rr == 0u) break;
        }
        if (rootRow >= 0) {
            rootX = g.x * inv;
            pts[np++] = float4(rootX, (rootRow + 0.5f) * inv,
                               min(g.y, trunkHWMax) * inv, 0);
            // r27: 干长上限 = 带高25%; r29g5c: 45% — 冠底到地面贯通
            //   (rowOnTrunk 域空回退全行扫后干可延伸; 45% 仍 < 带高一半,
            //   不至于戳穿草甸到 mask 底)
            uint maxTrunkLen = max(6u, bandRows * 45u / 100u);
            uint miss = 0;
            uint guard = 0;
            uint r = (uint)rootRow;
            [loop] while (np < 30u && miss < 3u && guard < 1100u) {
                guard++;
                if (r <= minY + 1u) break;
                if ((uint)rootRow - r > maxTrunkLen) break;   // 干长上限
                r = (r > minY + (uint)TRSTEP) ? r - (uint)TRSTEP : minY;
                float4 s2 = rowOnTrunk(base, r, (uint)(trunkX * WORK), trunkWin);
                if (s2.x < 0.0f) { miss++; continue; }  // 空洞行
                miss = 0;
                pts[np++] = float4(s2.x * inv, (r + 0.5f) * inv,
                                   min(s2.y, trunkHWMax) * inv, 0);
            }
        }
    } else {
        // 冠落地型(松): 干=冠底中轴短竖线 — 逐行向上采 on 点 (每点100%
        //   在mask内); 底/顶两点斜连线会横穿树冠 (#8104 视觉审计)
        // r27d: 起点用底行 span 中心 (cx 质心在合并流域偏移 → 干落偏)
        uint bmn = spanMinRd[base * WORK + maxY];
        uint bmx = spanMaxRd[base * WORK + maxY];
        uint bc = (bmx > bmn && bmx <= WORK) ? (bmn + bmx) / 2u
                                             : (uint)(cx * WORK);
        float4 g = rowOn(base, maxY, bc, trunkWin);
        if (g.x >= 0.0f) {
            trunkX = g.x * inv;
            rootX = trunkX;              // 根锚=干根像素 (配对校验 ≤0.02UV)
            pts[np++] = float4(g.x * inv, (maxY + 0.5f) * inv,
                               min(g.y, trunkHWMax) * inv, 0);
            [loop] for (uint k2 = 1u; k2 <= 4u && np < 30u; k2++) {
                if (maxY < k2) break;
                float4 t = rowOn(base, maxY - k2, (uint)g.x, trunkWin);
                if (t.x < 0.0f) break;
                pts[np++] = float4(t.x * inv, (maxY - k2 + 0.5f) * inv,
                                   min(t.y, trunkHWMax) * inv, 0);
                if (k2 >= 3u) break;        // 短竖干 ≥3 行即止
            }
        }
    }
    // 树干曲线仅森林槽 (#8086: 草的物理数据 = 草叶链曲线 kind3, 无树干)
    // r29g6: 带高<10行的碎域不发干 — 落地型 3 行短竖干落在草坡碎域上
    //   = 草坡假干线 (crop_treeL 1:1: 草丛中孤立黄短线), 真树带高≥10
    if (SLOT < 0.5f && np >= 2u && bandRows >= 10u)
        writeCurve(pts, np, 0u, sp, 0u);
    // ── 实体输出 (与 dx11_sway A/B 表同布局: GPU 摆动直接消费) ──
    uEnt[base * 4u + 0u] = float4(cx, cy, rootX, rootY);
    uEnt[base * 4u + 1u] = float4(vTop, crownRow * inv, wU * 0.5f, (float)area);
    uEnt[base * 4u + 2u] = float4(trunkX, crownRow * inv, (float)sp, 1.0f);
    uEnt[base * 4u + 3u] = float4(coneT, fill, meanL, ymean);
}

// ============================================================================
// csContour: 树冠封闭曲线 (kind1) = 行span并集的阶梯多边形 — 左缘下行 +
//   右缘上行, span 变化处落 垂直+水平 角点, 多边形精确等于各行 span 矩形
//   并集 (#8086: 封闭曲线包围树冠, 贴合像素轮廓)
// ============================================================================
[numthreads(64, 1, 1)]
void csContour(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= MAXSEED) return;
    uint base = slotBase() + i;
    float4 c = entRd[base * 4u + 2u];
    if (c.w < 0.5f) return;                                 // 未保留
    if (c.z > 3.5f) return;   // 草种无冠轮廓 (草物理数据=草叶链 kind3, #8086)
    InterlockedAdd(uMisc[13], 1u);                          // 诊断: keep通过
    // 带内行范围: vTop(带顶)=主连续带上界 (stats minY 含远端杂散像素行);
    // stats maxY 含端
    float4 b4 = entRd[base * 4u + 1u];
    uint minY = (uint)(b4.x * WORK + 0.5f);
    uint maxY = statsRd[base * 10u + 6] - 1u;
    // 轮廓内缩 (#8104: 线框外无物理数据 — 阶梯轮廓缩 2 工作像素, 贝塞尔
    //   切角/采样永不越线框; 顶底各缩 1 行)
    if (maxY <= minY + 3u) return;
    minY += 1u;
    maxY -= 1u;
    if (maxY <= minY) return;
    float inv = 1.0 / WORK;
    // 容量按实体带宽定 (#1694: MAXSEED 512→1024 一棵一棵后, 固定
    //   4×CTMAX 冠预留 2004 点/冠 × 700 树 = 1.4M > MAXPT 1M 会爆;
    //   实际角点数 ≤ 4×带行数+8, 带宽 clamp 4×CTMAX+4)
    uint cap = min(4u * (maxY - minY + 1u) + 8u,
                   4u * (uint)CTMAX + 4u);
    int s = reservePts(cap);
    if (s < 0) return;
    uint n = 0;
    uint prevMn = 0xFFFFFFFFu, prevMx = 0xFFFFFFFFu;
    // 左缘阶梯下行: mn 变化行界落 垂直+水平 角点
    // (写点与 n 自增分开: HLSL 对 s+n++ 副作用顺序无明确定义)
    [loop] for (uint r = minY; r <= maxY && n < cap - 6u; r++) {
        // 行span 3行中值 (空行邻居钳位为当前行): 单行mask离群毛刺不再形成
        //   深锯齿凹角, 真实形态凹凸(≥2行宽)保留 (#8104 乱线根治)
        uint rm = max(r - 1u, minY), rp2 = min(r + 1u, maxY);
        uint b0 = spanMinRd[base * WORK + r];
        uint am0 = spanMinRd[base * WORK + rm];
        uint ap0 = spanMinRd[base * WORK + rp2];
        uint b1 = spanMaxRd[base * WORK + r];
        uint am1 = spanMaxRd[base * WORK + rm];
        uint ap1 = spanMaxRd[base * WORK + rp2];
        if (am1 == 0u || am1 <= am0) am0 = b0;              // 左邻空行
        if (ap1 == 0u || ap1 <= ap0) ap0 = b0;              // 右邻空行
        uint mn0 = max(min(am0, b0), min(max(am0, b0), ap0));
        uint mx0 = max(min(am1, b1), min(max(am1, b1), ap1));
        if (mx0 == 0u || mx0 <= mn0) continue;              // 空行
        uint mn = mn0 + 2u;                                 // 左缘内缩 2px
        if (mx0 - 2u <= mn) continue;                       // 窄行内缩后无效
        if (prevMn == 0xFFFFFFFFu) {                        // 首有效行: 左上角
            uCPt[s + n] = float4((float)mn * inv, (float)r * inv, 0, 0);
            n++;
        } else if (mn != prevMn) {
            uCPt[s + n] = float4((float)prevMn * inv, (float)r * inv, 0, 0);
            n++;
            uCPt[s + n] = float4((float)mn * inv, (float)r * inv, 0, 0);
            n++;
        }
        prevMn = mn;
    }
    if (prevMn != 0xFFFFFFFFu && n < cap - 5u) {            // 左下角收底
        uCPt[s + n] = float4((float)prevMn * inv,
                             (float)(maxY + 1u) * inv, 0, 0);
        n++;
    }
    // 右缘阶梯上行: mx 变化处在上带底界 y=r2+1 落 垂直+水平 角点
    [loop] for (uint r2 = maxY + 1u; r2 > minY && n < cap - 4u; ) {
        r2--;
        uint rm2 = max(r2 - 1u, minY), rp3 = min(r2 + 1u, maxY);
        uint c0 = spanMinRd[base * WORK + r2];
        uint cm0 = spanMinRd[base * WORK + rm2];
        uint cp0 = spanMinRd[base * WORK + rp3];
        uint c1 = spanMaxRd[base * WORK + r2];
        uint cm1 = spanMaxRd[base * WORK + rm2];
        uint cp1 = spanMaxRd[base * WORK + rp3];
        if (cm1 == 0u || cm1 <= cm0) cm0 = c0;              // 邻行空
        if (cp1 == 0u || cp1 <= cp0) cp0 = c0;
        uint mn2 = max(min(cm0, c0), min(max(cm0, c0), cp0));
        uint mx0 = max(min(cm1, c1), min(max(cm1, c1), cp1));
        if (mx0 == 0u || mx0 <= mn2) continue;              // 空行
        uint mx = mx0 - 2u;                                 // 右缘内缩 2px
        if (mx <= mn2 + 2u) continue;                       // 窄行内缩后无效
        if (prevMx == 0xFFFFFFFFu) {                        // 首有效行: 右下角
            uCPt[s + n] = float4((float)mx * inv,
                                 (float)(r2 + 1u) * inv, 0, 0);
            n++;
        } else if (mx != prevMx) {
            uCPt[s + n] = float4((float)prevMx * inv,
                                 (float)(r2 + 1u) * inv, 0, 0);
            n++;
            uCPt[s + n] = float4((float)mx * inv,
                                 (float)(r2 + 1u) * inv, 0, 0);
            n++;
        }
        prevMx = mx;
    }
    if (prevMx != 0xFFFFFFFFu && n < cap - 3u) {            // 右上角收顶
        uCPt[s + n] = float4((float)prevMx * inv, (float)minY * inv, 0, 0);
        n++;
    }
    if (n >= 5u) {   // 最小闭合=左缘2+收底+右缘2+收顶+闭合 (均匀窄带无变点)
        uCPt[s + n] = uCPt[s];                              // 闭合回起点
        n++;
        // 不归还容量: 并发归还使 ptCnt 计数器回退, 后续 reserve 复用高位区间,
        // 已发头的 start+n 会超过回退后的 ptCnt 被 CPU 丢弃 (点容量充裕)
        appendHdr(s, n, 1u * 16u + (uint)(c.z + 0.5f), slotId(), 0u);
        InterlockedAdd(uMisc[14], 1u);                      // 诊断: 发出轮廓
    }
}
// ============================================================================
// csCrownRay (r27d): 径向扫描树冠轮廓 — 替代行span阶梯包络。
//   阶梯包络 = 逐行 [minX,maxX] 并集 → 斜条带/凹形流域的冠覆盖水面与
//   树间大空隙 (对岸绿圈盖湖 = fb 审计打回, 违反"线框外无物理数据")。
//   本核: 每保留森林实体 1 线程, 自该实体种子像素 (必在标签域内) 发射
//   CRAYS 根射线, 每根沿半径 1px 步进采样标签纹理, 首个离开本实体标签
//   域的半径处收点 → 多边形顶点 100% 落在实体自身像素集内 (测地流域=
//   单株团块) → 轮廓永不越线框/水面/树间缝隙; 顶点按角度序输出+闭合
//   (kind1 树冠闭合曲线; Chaikin/贝塞尔平滑由 CPU 校验段完成)。
// ============================================================================
// r29g6: 24→60 射线 — 1:1 审查冠轮廓棱角感 (射线收点稀疏, 凹形冠两个
//   射线间直线跨越凹口=星形凸包化) ; 60 射线顶点密度 2.5x, 凹口跨越
//   距离减半, Chaikin 后闭合贝塞尔贴合凹凸
#define CRAYS 60
Texture2D<uint> labelCrownRd : register(t15);
RWStructuredBuffer<uint4> uCandCR : register(u6);   // 复用管线A候选/种子表

[numthreads(64, 1, 1)]
void csCrownRay(uint3 id : SV_DispatchThreadID) {
    uint e = id.x;
    if (e >= 1024u) return;
    float4 keep = entRd[e * 4u + 2u];
    if (keep.w < 0.5f) return;                              // 未保留
    if (keep.z > 3.5f) return;                              // 草种无冠
    if (e >= 864u) return;      // 高槽区留给 csPineEmit (防松树槽双冠)
    uint4 sd = uCandCR[MAXCAND + e];
    if (sd.w == 0u) return;                                 // 种子无效/打洞
    int2 seed = clamp(int2(sd.xy), int2(0, 0), int2(WORK - 1, WORK - 1));
    uint lab = labelCrownRd.Load(int3(seed, 0));
    if (!lab) return;
    InterlockedAdd(uMisc[13], 1u);                          // 诊断: 到达
    float inv = 1.0 / WORK;
    float4 pts[CRAYS + 1];
    uint n = 0;
    [loop] for (uint ry = 0u; ry < CRAYS; ry++) {
        float ang = 6.2831853f * ((float)ry + 0.5f) / (float)CRAYS;
        float2 dir = float2(cos(ang), sin(ang));
        int2 hitP = seed;                                   // 默认=种子(域内)
        [loop] for (int r = 1; r <= 1100; r++) {
            int2 q = seed + (int2)round(dir * (float)r);
            if (any(q < 0) || any(q >= int2(WORK, WORK))) break;
            if (labelCrownRd.Load(int3(q, 0)) != lab) break;
            hitP = q;
        }
        // r28c: 顶点向种子内缩 2 工作px — 相邻冠共享测地边界时留出暗缝
        //   开口 (旧 csContour 同款内缩; 否则冠相贴呈镶嵌网"蜘蛛网")
        int back = (hitP.x != seed.x || hitP.y != seed.y) ? 2 : 0;
        int2 ip = hitP - (int2)round(dir * (float)back);
        ip = clamp(ip, int2(0, 0), int2(WORK - 1, WORK - 1));
        pts[n] = float4((ip.x + 0.5f) * inv, (ip.y + 0.5f) * inv, 0, 0);
        n++;
    }
    // 重复点收紧: 相邻射线收同一点时保留一份 (凹陷深缝两侧)
    float4 red[CRAYS + 1];
    uint rn = 0;
    [loop] for (uint k = 0u; k < n; k++) {
        if (rn > 0) {
            float dx = pts[k].x - red[rn - 1].x;
            float dy = pts[k].y - red[rn - 1].y;
            if (dx * dx + dy * dy < 1e-10f) continue;
        }
        red[rn++] = pts[k];
    }
    if (rn > 1) {
        float dx = red[0].x - red[rn - 1].x;
        float dy = red[0].y - red[rn - 1].y;
        if (dx * dx + dy * dy < 1e-10f) rn--;               // 首尾同点
    }
    if (rn < 5u) return;                                    // 退化
    red[rn] = red[0];                                       // 显式闭合
    rn++;
    int s = reservePts((uint)rn);
    if (s < 0) return;
    [loop] for (uint k2 = 0u; k2 < rn; k2++) uCPt[s + k2] = red[k2];
    if (appendHdr(s, rn, 1u * 16u + (uint)(keep.z + 0.5f), slotId(), 0u))
        InterlockedAdd(uMisc[14], 1u);                      // 诊断: 发出
}
// ============================================================================
// 草叶: 行域游程拆分 + 叶尖驱动回溯链 (#1694 r13 — 列域法/旧链法均废弃)
//   r12 列域上轮廓法实测: 横向连绵密草丛 → 段=横向带 → 曲线成水平短线
//   (与叶片方向正交)。行域法方向正确 (链=根→尖竖向路径), r8/r9 失败在
//   链接图结构: 底部密草行内段横向紧邻 → 链接成网, chainNext 单子遍历
//   丢分支 + 巨链。r13: csStitch 构父子网 (唯一父) + csChainCnt 子计数
//   (原子累计入段表 w 字段); 叶尖 = 无子段 (下行死端); 每叶尖沿 runPrev
//   回溯至链头 = 完整 根→尖 路径 = 1 条曲线。多尖共茎 → 多条完整路径
//   (茎段共享), 零分支丢失。点序反转 → pts[0]=根 (风主: root=底部端点)。
// ============================================================================
// r25 脊响应判据: 叶片可见中线 = 横向亮脊 (2阶导极大)。r13-r24 全系列
//   教训: 阈"绿强度≥局部峰k%"在缠结亮丛内大片过阈 → 段=整丛横切宽块 →
//   链游走不贴叶。改为 脊响应 = 2G[x]-G[x-2]-G[x+2] ≥ kRidgeMin 且
//   G[x]≥GLO-2: 段=叶片亮脊横截面 (1-3px), 宽丛内只在真中线处成段,
//   链天然沿叶片中线走。阈值 8/255: 亮叶间浅暗谷 (G 55/45/55→20) 可拆,
//   均匀亮区响应≈0 不拆。
bool bladeRidge(int x, int y) {
    int c = (int)featGreen(featTex.Load(int3(x, y, 0)));
    if (c < (int)GLO - 2) return false;
    int xl = x > 2 ? x - 2 : 0;
    int xr = x < (int)WORK - 3 ? x + 2 : (int)WORK - 3;
    int l = (int)featGreen(featTex.Load(int3(xl, y, 0)));
    int r = (int)featGreen(featTex.Load(int3(xr, y, 0)));
    return 2 * c - l - r >= 8;
}
uint bladeSplitN(uint x0, uint x1, uint y) {
    if (SLOT < 0.5f || x1 <= x0) return x1 > x0 ? 1u : 0u;
    uint cnt = 0;
    bool inB = false;
    [loop] for (uint x = x0; x < x1; x++) {
        bool b = bladeRidge((int)x, (int)y);
        if (b && !inB) { cnt++; inB = true; }
        else if (!b) inB = false;
    }
    return cnt;
}
// 第 s 个子游程边界 [bx0,bx1) (与 bladeSplitN 同一遍扫描规则 → 行前缀和
//   一致)。段=连续脊像素横截面, 半宽=段宽/2 (真实叶片可见宽度)。
bool bladeSub(uint x0, uint x1, uint y, uint s, out uint bx0, out uint bx1) {
    uint cnt = 0;
    bool inB = false;
    uint segStart = 0;
    [loop] for (uint x = x0; x < x1; x++) {
        bool b = bladeRidge((int)x, (int)y);
        if (b && !inB) {
            if (cnt == s) { bx0 = x; inB = true; }
            else inB = true;
        } else if (!b && inB) {
            if (cnt == s) { bx1 = x; return true; }
            cnt++;
            inB = false;
        }
    }
    if (inB && cnt == s && x1 > x0) { bx1 = x1; return true; }
    return false;
}

// csRunCount: 每行拆分后子游程数 → uAux (槽4=bRowCnt)
[numthreads(64, 1, 1)]
void csRunCount(uint3 id : SV_DispatchThreadID) {
    uint y = id.x;
    if (y >= WORK) return;
    uint cnt = 0;
    bool inRun = false;
    uint x0 = 0;
    [loop] for (uint x = 0; x < WORK; x++) {
        bool b = slotBit(featTex.Load(int3(x, y, 0)));
        if (b && !inRun) { x0 = x; inRun = true; }
        else if (!b && inRun) {
            cnt += bladeSplitN(x0, x, y);
            inRun = false;
        }
    }
    if (inRun) cnt += bladeSplitN(x0, WORK, y); // 游程延伸到行尾
    uAux[y] = cnt;                              // 槽4=bRowCnt
}

// csRowPrefix: 行前缀和 → uRowOff[0..WORK]
[numthreads(1, 1, 1)]
void csRowPrefix() {
    uint sum = 0;
    [loop] for (uint y = 0; y < WORK; y++) {
        uRowOff[y] = sum;
        sum += uAux.Load(y);
    }
    uRowOff[WORK] = min(sum, MAXRUN);
}

// csRunEmit: 每 RUN 一线程; 二分定位行 → 走行找第 nth 子游程 (与 Count
//   同规则) → 段表 uRun[t]={sx0,sx1,y,子计数0}
[numthreads(64, 1, 1)]
void csRunEmit(uint3 id : SV_DispatchThreadID) {
    uint t = id.x;
    uint total = rowOffRd[WORK];
    if (t >= total || t >= MAXRUN) return;
    uint lo = 0, hi = WORK;
    [loop] while (lo + 1u < hi) {
        uint mid = (lo + hi) / 2u;
        if (rowOffRd[mid] <= t) lo = mid; else hi = mid;
    }
    uint y = lo;
    uint nth = t - rowOffRd[y];
    bool inRun = false;
    bool found = false;
    uint sx0 = 0, sx1 = 0;
    uint x0 = 0, seen = 0;
    [loop] for (uint x = 0; x < WORK && !found; x++) {
        bool b = slotBit(featTex.Load(int3(x, y, 0)));
        if (b && !inRun) { x0 = x; inRun = true; }
        else if (!b && inRun) {
            uint k = bladeSplitN(x0, x, y);
            if (nth < seen + k) {
                bladeSub(x0, x, y, nth - seen, sx0, sx1);
                found = true;
            }
            seen += k;
            inRun = false;
        }
    }
    if (!found && inRun) {                      // 游程延伸到行尾
        uint k = bladeSplitN(x0, WORK, y);
        if (nth < seen + k) {
            bladeSub(x0, WORK, y, nth - seen, sx0, sx1);
            found = true;
        }
    }
    if (found) uRun[t] = uint4(sx0, sx1, y, 0u);      // 循环外唯一一次写
}

// csStitch: 与上一行子游程链接 (唯一父 → uRunPrev)。双判据 (r8):
//   重叠≥最短边50% OR 中心距 ≤ (宽N+宽P)/2+2px 且绝对上限 6px。
//   r14 关键修复: 无绝对上限时宽段(半宽和 20px+)把横移 10px 的不相干
//   段全链上 → 仅 26 条巨链, 每链挂 ~447 个碎段端点全部当"叶尖"重复
//   回溯输出; 6px 绝对上限 = 叶间间隙判据, 间隙>6px 视为不同叶正确
//   断链 → 每片草叶独立成链。合法段中取重叠最大者; 无重叠合法段时
//   取中心距最近者。
//   r13: 段表读改 uRun UAV 自读 (bRun 不绑 SRV 无 hazard)。
[numthreads(64, 1, 1)]
void csStitch(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= rowOffRd[WORK]) return;
    uint4 rn = uRun[i];
    if (rn.z == 0u) { uRunPrev[i] = 0xFFFFFFFFu; return; }
    uint lo = rowOffRd[rn.z - 1u], hi = rowOffRd[rn.z];
    int cN = (int)(rn.x + rn.y) / 2;
    int wN = (int)(rn.y - rn.x);
    uint best = 0xFFFFFFFFu;
    int bestOv = 0;
    int bestCd = 0x7fffffff;
    [loop] for (uint j = lo; j < hi && j < MAXRUN; j++) {
        uint4 rp = uRun[j];
        int ov = (int)min(rn.y, rp.y) - (int)max(rn.x, rp.x);
        int cP = (int)(rp.x + rp.y) / 2;
        int wP = (int)(rp.y - rp.x);
        int cd = cN > cP ? cN - cP : cP - cN;
        // r25: 脊段纤细 (1-3px), 绝对上限 6px→3px — 6px 会把 3px 间距的
        //   相邻平行叶并成一条链; 3px 容 45° 斜叶每行 1px 横移+弧叶 2px。
        int slack = min((wN + wP) / 2 + 2, 3);
        bool ok = (ov * 2 >= (int)min(rn.y - rn.x, rp.y - rp.x))
               || (cd <= slack);
        if (!ok) continue;
        if (ov > 0 && ov > bestOv) { bestOv = ov; best = j; }
        else if (ov <= 0 && best == 0xFFFFFFFFu && cd < bestCd) {
            bestCd = cd; best = j;
        }
    }
    uRunPrev[i] = best;
    // r25: 子计数 GPU 并行统计 — 专用 uAux 缓冲 (cpp 绑 uChildCnt 到槽4),
    //   不再用 uRun[p].w (老 NVIDIA 驱动对 uint4 分量原子累计失效历史) 也不
    //   走 CPU 回读 (#8112 纯 GPU 并行)。
    if (best != 0xFFFFFFFFu) InterlockedAdd(uAux[best], 1u);
}

// csTips(槽4绑uTips): 叶尖提取 GPU 并行 — 叶尖 = 无子段 (子计数0, 含无子
//   链尾)。原子紧凑写入 uAux, 计数入 uMisc[26] (cpp 回读后作 csChainEmit
//   dispatch 规模)。与 r13 CPU 回读方案等价, 纯 GPU (#8112)。
[numthreads(64, 1, 1)]
void csTips(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= rowOffRd[WORK] || i >= MAXRUN) return;
    if (childCntRd[i] != 0u) return;
    uint old;
    InterlockedAdd(uMisc[26], 1u, old);
    if (old < 16384u) uAux[old] = i;
}

// csChainEmit(槽6): 叶尖驱动回溯 — 叶尖= 子计数0 (含无子链尾); 沿
//   runPrev 回溯至链头 → 完整 根→尖 路径。两遍回溯 (首遍计长 → 自适应
//   步长 ≤30 点), 点序反转 → pts[0]=根。多尖共茎 → 多条完整路径。
//   r25: 段=叶片亮脊横截面 (bladeRidge), 链=沿叶片中线的脊点列 → 曲线
//   贴合叶片可见弧线。诊断: uMisc[16]=到达 [17]=短径拒 [18]=绿门拒
//   [19]=点数拒
[numthreads(64, 1, 1)]
void csChainEmit(uint3 id : SV_DispatchThreadID) {
    uint k = id.x;
    if (k >= (uint)r5.z) return;                // r5.z=tipN (B期复用 FILLOFF)
    if (SLOT < 0.5f) return;                    // 森林槽无草叶曲线
    uint i = tipsRd[k];                         // 叶尖段索引 (csTips GPU 提取)
    if (i >= MAXRUN) return;
    InterlockedAdd(uMisc[16], 1u);              // 诊断: 到达
    float inv = 1.0 / WORK;
    // 首遍: 回溯计长
    uint len = 0;
    uint cur = i;
    [loop] while (len < 4u * WORK) {
        len++;
        uint p = runPrevRd[cur];
        if (p == 0xFFFFFFFFu || p >= MAXRUN) break;
        cur = p;
    }
    if (len < (uint)CHMIN) {
        InterlockedAdd(uMisc[17], 1u);          // 诊断: 短径拒
        return;
    }
    // 第二遍: 自适应步长取点 (尖→根), pts 反转 → 根在前
    uint step = max(1u, (len + 27u) / 28u);
    float4 rev[32];
    uint np = 0;
    uint seen = 0;
    cur = i;
    [loop] while (np < 30u && seen < len) {
        uint4 rc = runRd[cur];
        if (seen % step == 0u) {
            rev[np] = float4((rc.x + rc.y) * 0.5f * inv, (rc.z + 0.5f) * inv,
                             (rc.y - rc.x) * 0.5f * inv, 0);
            np++;
        }
        seen++;
        uint p = runPrevRd[cur];
        if (p == 0xFFFFFFFFu || p >= MAXRUN) break;
        cur = p;
    }
    if (np < 2u) {
        InterlockedAdd(uMisc[19], 1u);          // 诊断: 点数拒
        return;
    }
    // 绿优势门控 (路径点中心平均, 拒天空雾霭/水面残余)
    float gSum = 0;
    [loop] for (uint k2 = 0; k2 < np; k2++) {
        int gx = (int)(rev[k2].x * WORK);
        int gy = (int)(rev[k2].y * WORK);
        gx = min(max(gx, 0), (int)WORK - 1);
        gy = min(max(gy, 0), (int)WORK - 1);
        gSum += featGreen(featTex.Load(int3(gx, gy, 0)));
    }
    if (gSum / (float)np < GLO) return;
    // r27 横链拒绝: 草丛顶部边缘游走的横向链 (高<宽×0.5) 不是叶片
    //   (叶片竖向 根→尖, 高≥宽; 横链=密丛上缘亮脊连成一线 → 描边黄线)
    {
        float mnU = 1e9, mxU = -1e9, mnV = 1e9, mxV = -1e9;
        [loop] for (uint k3 = 0; k3 < np; k3++) {
            mnU = min(mnU, rev[k3].x); mxU = max(mxU, rev[k3].x);
            mnV = min(mnV, rev[k3].y); mxV = max(mxV, rev[k3].y);
        }
        float hgt = max(mxV - mnV, 1e-4f);
        float wid = max(mxU - mnU, 1e-4f);
        if (hgt < wid * 0.5f) {
            InterlockedAdd(uMisc[18], 1u);      // 诊断: 横链拒
            return;
        }
    }
    // pts 反转 (根在前; root=底部端点 = v 最大端附近)
    float4 pts[32];
    [loop] for (uint k2 = 0; k2 < np; k2++) pts[k2] = rev[np - 1u - k2];
    // 种属归属: 最近草地实体 (路径中点)
    float midU = pts[np / 2u].x;
    float midV = pts[np / 2u].y;
    uint species;
    {
        float bd = 1e9;
        species = 4u;
        [loop] for (uint e = 1024u; e < 2048u; e++) {
            float4 cc = entRd[e * 4u + 2u];
            if (cc.w < 0.5f) continue;
            float4 a = entRd[e * 4u + 0u];
            float d = (midU - a.x) * (midU - a.x) + (midV - a.y) * (midV - a.y);
            if (d < bd) { bd = d; species = (uint)cc.z; }
        }
    }
    writeCurve(pts, np, 3u, species, cur);   // cur=链头游程 = 叶基身份
}

// ============================================================================
// csPinePurge (r27b): 测地实体质心落在松树三角扩展域内 → 剔 (keep=0) —
//   三角内种子已打洞, 但缝隙/边缘种子仍产生碎块实体, 与三角形冠混叠成
//   "蜘蛛网" (视觉审计)。调度: Classify 之后 / PineEmit 之前。
// ============================================================================
[numthreads(64, 1, 1)]
void csPinePurge(uint3 id : SV_DispatchThreadID) {
    uint e = id.x;
    if (e >= 1024u) return;
    float4 keep = uEnt[e * 4u + 2u];
    if (keep.w < 0.5f) return;
    float4 a = uEnt[e * 4u + 0u];
    float cx = a.x * (float)WORK;
    float cy = a.y * (float)WORK;
    uint pn = uMisc[9];
    float erad = uEnt[e * 4u + 1u].z * (float)WORK;   // 实体水平半宽(工作px)
    [loop] for (uint p = 0u; p < pn && p < 512u; p++) {
        uint4 P = uPine[2560u + p];
        float dx = cx - (float)P.x, dy = cy - (float)P.y;
        // v12: P.z=W|(H<<8) 编码 (实测树宽/高); r27c 模板偏小倾向的
        //   max(W,30) 下限不再需要 (W=像素实测)
        float W = (float)(P.z & 255u), H = (float)(P.z >> 8u);
        float hw = W * 0.5f + erad + 4.0f;
        float lim = hw * ((dy > 0.0f) ? (dy / H) * 0.8f + 0.2f : 0.35f);
        if (dy > -H * 0.3f && dy < H * 1.25f && abs(dx) < lim) {
            uEnt[e * 4u + 2u] = float4(0, 0, 0, 0);   // 松树覆盖 → 剔碎块
            InterlockedAdd(uMisc[28], 1u);
            return;
        }
    }
}

// ============================================================================
// csPineEmit (r27b, 全 GPU): 松树实体+三角形冠闭合曲线+干曲线。
//   输入: uPine 尾段 (A 期 csPineCompact) + uPineSlot (csSeedFilter 占位)。
//   调度在 B_Classify/B_Contour 之后 — 空槽 (keep=0) 被松树实体覆盖;
//   溢出槽 (无被删种子可占) 从高位找 keep=0 空槽。
//   三角冠曲线 kind=5 → CPU 解析映射 crown+跳 mask 校验 (几何先验形状:
//   边线允许穿树间暗缝, 顶点/底角在树冠上)。
//   uMisc: [29]=松树实体数 [30]=冠曲线 [31]=干曲线
// ============================================================================

[numthreads(64, 1, 1)]
void csPineEmit(uint3 id : SV_DispatchThreadID) {
    uint p = id.x;
    uint pn = uMisc[9];
    if (p >= pn || p >= 512u) return;
    uint slot = uPineSlot[p];
    if (slot >= 1024u) {
        // 无被删种子占位 → 原子递减分配高位空槽 (r27c: 并发搜索同一批
        //   空槽 → 后写覆盖先写, 210 棵只活 24; misc[27] 初始=1024,
        //   InterlockedAdd -1 → 唯一递减分配 1023,1022,...)
        uint newSlot;
        InterlockedAdd(uMisc[27], 0xFFFFFFFFu, newSlot);
        if (newSlot < 864u || newSlot > 1023u) return;   // 溢出区耗尽
        slot = newSlot;
    }
    uint4 P = uPine[2560u + p];
    // v12: P.z=W|(H<<8) 实测树宽/高, P.xy=树尖修正顶点 (多大=像素说的算)
    float W = (float)(P.z & 255u);
    float H = (float)(P.z >> 8u);
    float cx = (float)P.x, cy = (float)P.y;
    float inv = 1.0 / WORK;
    float cxU = cx * inv;
    // ── v12 框内底收缩: 树主体在线框内但三角底部越界 → 底行收缩到
    //   mask 内 (r29j 框内占比60%剔整树 → 跨边界大树全灭 = "那么大的
    //   松树没识别"; 收缩后框外零物理数据, 树的主体保留)
    float vDepth = cy + H;
    [loop] for (; vDepth > cy + H * 0.55f; vDepth -= 2.0f) {
        int mx = clamp((int)(cx / (WORK / 256.0)), 0, 255);
        int my = clamp((int)(vDepth / (WORK / 256.0)), 0, 255);
        if (maskTex.Load(int3(mx, my, 0)) > 0.5f) break;
    }
    float Hc = vDepth - cy;
    if (Hc < H * 0.55f) return;              // 树主体在框外 (r29j 语义)
    H = Hc;
    if (W > H * 2.0f) W = H * 2.0f;          // 底收缩后冠宽比兜底 (防扁三角)
    float rootY = (cy + H) * inv;
    float crownV = (cy + H * 0.62f) * inv;
    if (rootY > 1.0f) return;
    InterlockedAdd(uMisc[29], 1u);
    // ── 实体表 (布局同 csClassify: 松树=锥形三角冠) ──
    uEnt[slot * 4u + 0u] = float4(cxU, (cy + H * 0.40f) * inv, cxU, rootY);
    uEnt[slot * 4u + 1u] = float4(cy * inv, crownV, W * 0.5f * inv,
                                  W * H * 0.5f);
    uEnt[slot * 4u + 2u] = float4(cxU, crownV, 0.0f, 1.0f);   // sp=Pine, keep
    uEnt[slot * 4u + 3u] = float4(H / max(W, 1.0f), 0.5f, 0.0f, 0.0f); // v12 实测锥度
    // ── 三角形冠闭合曲线 (kind5: 金字塔轮廓, 7 点含闭合) ──
    int s = reservePts(8);
    if (s >= 0) {
        float hw = W * 0.46f * inv;
        uCPt[s + 0] = float4(cxU, cy * inv, 0, 0);
        uCPt[s + 1] = float4(cxU + hw * 0.58f, (cy + H * 0.55f) * inv, 0, 0);
        uCPt[s + 2] = float4(cxU + hw, rootY - 1.5f * inv, 0, 0);
        uCPt[s + 3] = float4(cxU, rootY - 1.0f * inv, 0, 0);
        uCPt[s + 4] = float4(cxU - hw, rootY - 1.5f * inv, 0, 0);
        uCPt[s + 5] = float4(cxU - hw * 0.58f, (cy + H * 0.55f) * inv, 0, 0);
        uCPt[s + 6] = uCPt[s + 0];
        if (appendHdr(s, 7u, 5u * 16u + 0u, slotId(), 0u))
            InterlockedAdd(uMisc[30], 1u);
    }
    // ── 干曲线 (kind0): 冠内下部短竖线 — 松树干多被冠遮不可见, 用冠内
    //   下部作干物理模型 (点取 vegBit 时吸附, 否则用几何位)。
    //   pts 反转: pts[0]=根(冠底端=底部) — 与草叶链 root=底部端点一致 ──
    float4 pts[32];
    [unroll] for (int zi = 0; zi < 32; zi++) pts[zi] = float4(0, 0, 0, 0);
    uint np = 0;
    int bx = clamp((int)cx, 2, WORK - 3);
    int y0 = (int)(cy + H * 0.80f);
    int y1 = (int)(cy + H * 0.90f);
    int y2 = (int)(cy + H * 0.98f);   // 收在冠内 (越冠底进缝隙 → mask 校验
                                      //   失败被剔, 实测 json 干=0 根因)
    float4 tmp[3];
    uint nt = 0;
    if (vegBitB(featTex.Load(int3(bx, clamp(y2, 0, WORK - 1), 0))))
        tmp[nt++] = float4((float)bx * inv, (y2 + 0.5f) * inv, 4.0f * inv, 0);
    if (vegBitB(featTex.Load(int3(bx, clamp(y1, 0, WORK - 1), 0))))
        tmp[nt++] = float4((float)bx * inv, (y1 + 0.5f) * inv, 5.0f * inv, 0);
    if (vegBitB(featTex.Load(int3(bx, clamp(y0, 0, WORK - 1), 0))))
        tmp[nt++] = float4((float)bx * inv, (y0 + 0.5f) * inv, 6.0f * inv, 0);
    if (nt == 0u) {                   // 冠底阴影区全非植被: ±5列扫描吸附
        //   最近冠内植被 (r29g: 纯几何位悬空在草坡/树间暗区, 1:1 实证
        //   干线不贴任何真实像素)
        [loop] for (int sy = (int)y2; sy >= (int)y0 && nt == 0u; sy -= 2) {
            int yy = clamp(sy, 0, (int)WORK - 1);
            [loop] for (int sx = (int)bx - 5; sx <= (int)bx + 5; sx += 2) {
                int xx = clamp(sx, 1, (int)WORK - 2);
                if (vegBitB(featTex.Load(int3(xx, yy, 0)))) {
                    tmp[nt++] = float4((float)xx * inv,
                                       (yy + 0.5f) * inv, 4.0f * inv, 0);
                    break;
                }
            }
        }
    }
    if (nt == 0u) {                   // v11: 几何位兜底 — 冠内下部 2 点
        //   (验收"每棵树 1 干": 三角冠内下部像素=植被 (候选源自 vegBit 响应,
        //   精修行宽也量的是植被宽度), 几何位悬空概率低; fromCpu 跳校验)
        //   旧版直接放弃 → 217 棵只出 182 干 (35 棵缺干违反验收)。
        //   点序: pts[0]=根(底 0.96H) — 配对判据 d=hypot(干根,实体根锚)
        //   <0.02UV, 根=0.96H → d=0.04H=0.062W (W<330 全过); 旧序
        //   根=0.86H → d=0.22W, 大三角 (>94px) 超阈配对失败 → 实体被剔
        tmp[nt++] = float4(cxU, (cy + H * 0.96f) * inv, 4.0f * inv, 0);
        tmp[nt++] = float4(cxU, (cy + H * 0.86f) * inv, 5.0f * inv, 0);
    }
    for (uint k = 0u; k < nt && np < 32u; k++) pts[np++] = tmp[k];
    if (np >= 2u) {
        writeCurve(pts, np, 6u, 0u, 0u);   // kind6: GPU 松树干 → 解析映射
        InterlockedAdd(uMisc[31], 1u); // CK_Trunk+fromCpu (跳 bezNear 校验)
    }
}
