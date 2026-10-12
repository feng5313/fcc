// ============================================================================
// hlsl/common/bio_grid.hlsl — 生物粒子空间管理系统公共库 (DX11译自 glsl/common/bio_grid.glsl)
//
// 纯GPU空间网格: 3D场景分割为 nx×ny×nz 格(轴向均分场景包围盒,
// #9361: xy按图片/屏幕长宽比、z=min(x,y), CPU经uBioDim传入; 总格数
// 守恒≤BIO_CELLS_MAX=8MB), 每格4个粒子槽位。管理粒子(鱼, 行为域6)
// 以中心位置为准:
//   - 槽位映射(按实际渲染大小): 体长lenPx → 体积当量
//     ratio=lenPx/格对角线, total=round(ratio)钳1..8:
//       total≤1 → 占1格×1槽(小鱼);
//       total≥2 → 占最多2格(头尾两点 pos±fwd×0.30len, 同格去重后1~2格)
//                 ×每格nSlot槽(1~4, =ceil(total/2)) — 大鱼以多槽表达体积,
//                 单鱼总槽位=nSlot×实际格数(≤8);
//   - 迁移(游动): 目标覆盖格集与旧格集diff — 每格占满nSlot个槽(含保留己方
//     旧占补差额), 全或无CAS(失败回滚本次新占=满格拒绝, 不得进入), 成功后
//     释放不再覆盖的旧格槽位, 消费方cs_physics鱼块负责滑行试探/整体回退;
//   - 出生: 覆盖格集任一空槽数<nSlot → 拒绝重投(cs_emit bioBirthBlocked);
//   - 死亡(帧首orphan/帧末dead)释放全部槽位; killAll时CPU整块清零。
//
// 体型互判(悬殊=≥1.5倍槽位): threat=邻居
// 总槽位≥1.5×自身总槽位(小鱼逃离大鱼); prey=反向(大鱼追猎物)。槽位量化由
// lenPx经bioShapeOf派生, scan端
// 无需邻居实际格数(理论槽位, 不受头尾偶然同格影响)。
//
// info槽位打包: 高16位=有效体长px(round=实际渲染全长; 动态类型由
// cs_fish_params注入fishBioLenF精确传递), 低16位=speciesQ
// (内置鱼群=fsv 0-9; 动态behavior=6类型=256+variant)。
//
// ⚠ 使用者必须在 #include 之前可访问以下 cbuffer b1 成员 (HLSL禁止重复声明):
//    float4 uBioGrid;     // x=enable(1开/0关零回归) y=predation z=悬殊槽位倍率(默认1.5) w=eatScale (xyzw直用, vec4)
//    float3 uBioGridMin;  // 网格域下界(=env bounds min)
//    float3 uBioGridMax;  // 网格域上界(=env bounds max)
//    float3 uBioDim;      // 每轴格数(nx,ny,nz) — #9361 xy按图/屏
//                         // 长宽比, z=min(x,y); 0=未设(防御钳1)
// ⚠ bioOwnerN 索引上界=粒子池容量×BIO_SEGS: buffer按 maxParticles*4*8 分配
//   (每粒子最多2格×4槽=8槽, 正好填满8项owner段)。
// ============================================================================
#ifndef BIO_GRID_HLSL_
#define BIO_GRID_HLSL_

static const int   BIO_SEGS = 8;                // 每鱼最大占用槽位数(2格×4槽)
static const uint  BIO_CELLS_MAX = 262144u;     // 格数上限(SSBO 8MB守恒, CPU钳)

// 格子槽数组(8MB) + 每粒子槽位归属表(32MB@1M池×8段) — GL binding=15单SSBO单绑定;
// DX11: 单UAV单视图 RWStructuredBuffer<uint>, 内存布局与GL std430逐字节一致:
// bioCells区[cellIdx*8+i] (ids=+0..3, info=+4..7),
// bioOwnerN区[BIO_OWNER_BASE + pidIdx*BIO_SEGS+k] = cellIdx*4+slot+1; 0=无
// (单缓冲原因: cs_physics UAV预算恰好8个u0..u7, bio拆双UAV会超CS5.0上限)
// 消费方可在include前 #define BIO_GRID_UAV uX 改槽(cs_emit默认u7即可, 其表u6/u7空闲)
#ifndef BIO_GRID_UAV
#define BIO_GRID_UAV u7
#endif
RWStructuredBuffer<uint> bioBuf : register(BIO_GRID_UAV);
static const uint BIO_OWNER_BASE = BIO_CELLS_MAX * 8u;
struct BioCell { uint4 ids; uint4 info; };   // ids[i]=0空槽 / 粒子idx+1; info[i]=打包(lengthQ<<16|speciesQ)
uint4 bioCellIds(uint c){ return uint4(bioBuf[c*8u+0u], bioBuf[c*8u+1u], bioBuf[c*8u+2u], bioBuf[c*8u+3u]); }
uint4 bioCellInfo(uint c){ return uint4(bioBuf[c*8u+4u], bioBuf[c*8u+5u], bioBuf[c*8u+6u], bioBuf[c*8u+7u]); }
void  bioCellSetInfo(uint c, int s, uint v){ bioBuf[c*8u+4u+uint(s)] = v; }
uint  bioOwnerAt(uint idx, int k){ return bioBuf[BIO_OWNER_BASE + idx*uint(BIO_SEGS) + uint(k)]; }
void  bioOwnerSet(uint idx, int k, uint v){ bioBuf[BIO_OWNER_BASE + idx*uint(BIO_SEGS) + uint(k)] = v; }

// 维度防御读取(warmup等uniform默认0场景除零防护)
float3 bioDim(){
    return max(uBioDim, float3(1.0, 1.0, 1.0));
}
// 格尺寸(轴向) — (max−min)/n
float3 bioGridStep(){
    return (uBioGridMax - uBioGridMin) / bioDim();
}

// cellIdx ←→ 格坐标 互转(单源: 维度非2幂时位运算编码失效, 全消费方
// 统一经此, #9361)
int3 bioCellXYZ(uint cellIdx){
    int3 d = int3(bioDim());
    int ci = int(cellIdx);
    return int3(ci % d.x, (ci / d.x) % d.y, ci / (d.x * d.y));
}
uint bioCellIndex(int3 c){
    int3 d = int3(bioDim());
    return uint(c.x) + uint(d.x) * (uint(c.y) + uint(d.y) * uint(c.z));
}

// pos → 格子坐标; 返回false=域外(不参与网格: 不claim/不约束/查询不可见)
bool bioCellOf(float3 pos, out uint cellIdx){
    // rel换算到格子单位[0,n): ×uBioDim/(max-min) — 漏乘会全鱼塌缩cell(0,0,0)
    float3 dim = bioDim();
    float3 rel = (pos - uBioGridMin) * dim
               / max(uBioGridMax - uBioGridMin, float3(1e-4, 1e-4, 1e-4));
    if(rel.x < 0.0 || rel.x >= dim.x || rel.y < 0.0 || rel.y >= dim.y
       || rel.z < 0.0 || rel.z >= dim.z) return false;
    int3 c = int3(floor(rel));
    c = clamp(c, int3(0, 0, 0), int3(dim) - int3(1, 1, 1));
    cellIdx = uint(c.x) + uint(dim.x) * (uint(c.y) + uint(dim.y) * uint(c.z));
    return true;
}

// 格子空槽数 (excludePid=排除自身idx+1的槽, 0=不排除) — 满格判定按
// 空槽数比较(每鱼每格占nSlot槽, 4-nUsed不一定够)
int bioCellFree(uint cellIdx, uint excludePid){
    uint4 ids = bioCellIds(cellIdx);
    int nFree = 0;
    [loop] for(int s = 0; s < 4; s++){
        uint id = ids[s];
        if(id == 0u || id == excludePid) nFree++;
    }
    return nFree;
}

// claim: 在cellIdx找一个空槽原子占位(0→pid), 成功写info并返回slot(0-3), 失败-1
int bioClaim(uint cellIdx, uint pid, uint packedInfo){
    [loop] for(int s = 0; s < 4; s++){
        uint prev;   // GL: atomicCompSwap(bioCells[cellIdx].ids[s], 0u, pid)
        InterlockedCompareExchange(bioBuf[cellIdx*8u+uint(s)], 0u, pid, prev);
        if(prev == 0u){
            bioCellSetInfo(cellIdx, s, packedInfo);
            return s;
        }
    }
    return -1;
}

// release: 释放自己占有的槽(CAS校验仍是自己的pid, 防误释放他人槽)
void bioRelease(uint cellIdx, int slot, uint pid){
    if(cellIdx >= BIO_CELLS_MAX || slot < 0 || slot > 3) return;
    uint prevIgnored;   // GL: atomicCompSwap(bioCells[cellIdx].ids[slot], pid, 0u)
    InterlockedCompareExchange(bioBuf[cellIdx*8u+uint(slot)], pid, 0u, prevIgnored);
}

// info打包: 体长px(高16位, 1px精度) + speciesQ(低15位) + bit15=捕食状态位
// (大鱼hunt标记 — 小鱼scan零成本读取判定"被动碰上不算捕食")
uint bioPackInfo(float lenPx, uint speciesQ, bool hunt, bool joined){
    uint lq = uint(clamp(round(lenPx), 0.0, 65535.0));
    // bit14=已入群. 物种值≤511, 不占bit14.
    return (lq << 16) | (hunt ? 0x8000u : 0u) | (joined ? 0x4000u : 0u)
         | (speciesQ & 0x3FFFu);
}
float bioInfoLen(uint info)  { return float(info >> 16); }
uint  bioInfoSpecies(uint info){ return info & 0x3FFFu; }
bool  bioInfoHunt(uint info) { return (info & 0x8000u) != 0u; }
bool  bioInfoJoined(uint info){ return (info & 0x4000u) != 0u; }

// ==== 槽位化体型管理(每鱼最多2格, 每格1~4槽) ====

// 格对角线长度(槽位当量换算基准: 体长跨多少格)
float bioCellDiag(){
    return length(bioGridStep());
}

// 体长px → (理论占用格数nCellT 1~2, 每格槽位nSlot 1~4)。
// ratio=体长/格对角线(体积当量); total=round(ratio)钳1..8=总槽位当量:
//   total≤1 → 1格×1槽; 否则2格×ceil(total/2)槽(同格去重后实际1~2格)。
// 序列: ratio<1.5→1槽 | <2.5→2×1 | <4.5→2×2 | <6.5→2×3 | 其余2×4。
void bioShapeOf(float lenPx, out int nCellT, out int nSlot){
    float ratio = lenPx / bioCellDiag();
    int total = int(clamp(round(ratio), 1.0, 8.0));
    if(total <= 1){ nCellT = 1; nSlot = 1; }
    else { nCellT = 2; nSlot = clamp((total + 1) / 2, 1, 4); }
}
// 理论总槽位(体型互判尺度 — 与实际去重格数无关, 恒按理论格数)
int bioTotalOf(float lenPx){
    int nc, ns;
    bioShapeOf(lenPx, nc, ns);
    return nc * ns;
}

// 覆盖格收集: 头尾两点采样(pos±fwd×0.30len, 头前/尾后30%中心 — 鱼身两段
// 代表格), 同格去重; 点出域跳过(域外无格子)。
// 返回false=完全出域(0格在域内=整体域外)。
// ⚠ cells为inout而非out: fxc(cs_5_0) X4000跨过程检查要求out数组在函数出口
// 完全写入(本函数只写cells[0..n)), 调用方须先初始化数组(={0u}×BIO_SEGS)。
bool bioCoverCells(float3 pos, float3 fwd, float lenPx, inout uint cells[BIO_SEGS], out int n){
    int nCellT, nSlotC;
    bioShapeOf(lenPx, nCellT, nSlotC);
    n = 0;
    if(nCellT == 1){
        uint c1;
        if(!bioCellOf(pos, c1)) return false;
        cells[0] = c1; n = 1;
        return true;
    }
    float3 off = fwd * (lenPx * 0.30);
    [loop] for(int e = 0; e < 2; e++){
        float3 sp = pos + ((e == 0) ? off : -off);
        uint c;
        if(!bioCellOf(sp, c)) continue;               // 点出域: 跳过
        bool dup = false;
        [loop] for(int k = 0; k < n; k++) if(cells[k] == c){ dup = true; break; }
        if(!dup){ cells[n] = c; n++; }
    }
    return n > 0;
}

// 格集claim(全或无, 多槽版): 对cells[0..n)每格占nSlot个槽 — 该格已有自己的
// 槽则保留(记入own)并只补差额; 全部成功返回true并输出own[0..nOwn)=全部占有
// 槽(cellIdx*4+slot+1, 含保留+新占); 任一失败回滚本次新占的槽(保留槽不动)
// 返回false — 调用方保持旧格集不动即安全。
// ⚠ own为inout而非out: 同bioCoverCells的fxc X4000规避, 调用方须先初始化。
bool bioClaimSet(uint cells[BIO_SEGS], int n, int nSlot, uint pid, uint packedInfo,
                 inout uint own[BIO_SEGS], out int nOwn){
    // fxc X4000防御: newOwn被部分读(回滚循环), 显式清零
    uint newOwn[BIO_SEGS] = {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    int  nNew = 0;
    nOwn = 0;
    [loop] for(int i = 0; i < n; i++){
        // 己方旧槽(保留; 撕裂自愈: owner与ids不一致时按ids为准)
        uint4 ids = bioCellIds(cells[i]);
        int ownC = 0;
        [loop] for(int s = 0; s < 4; s++)
            if(ids[s] == pid){ own[nOwn] = cells[i] * 4u + uint(s) + 1u; nOwn++; ownC++; }
        [loop] for(int k = ownC; k < nSlot; k++){
            int s = bioClaim(cells[i], pid, packedInfo);
            if(s < 0){
                [loop] for(int r = 0; r < nNew; r++)          // 回滚本次新占
                    bioRelease((newOwn[r] - 1u) >> 2, int((newOwn[r] - 1u) & 3u), pid);
                return false;
            }
            newOwn[nNew] = cells[i] * 4u + uint(s) + 1u; nNew++;
        }
    }
    [loop] for(int r = 0; r < nNew; r++){ own[nOwn] = newOwn[r]; nOwn++; }
    return true;
}

// 释放粒子idx在owner表记录的全部槽位(死亡/出域), 顺带清零owner段
void bioReleaseOwner(uint pid, uint idx){
    [loop] for(int k = 0; k < BIO_SEGS; k++){
        uint ow = bioOwnerAt(idx, k);
        if(ow == 0u) continue;
        bioRelease((ow - 1u) >> 2, int((ow - 1u) & 3u), pid);
        bioOwnerSet(idx, k, 0u);
    }
}

#endif // BIO_GRID_HLSL_
