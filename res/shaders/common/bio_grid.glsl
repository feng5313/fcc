// ============================================================================
// common/bio_grid.glsl — 生物粒子空间管理系统公共库 v2 (#1915 + #8832)
//
// 纯GPU空间网格: 3D场景分割为 64×64×64 立方格(轴向均分场景包围盒), 每格
// 4个粒子槽位。管理粒子(鱼, 行为域6)以中心位置为准:
//   - 小鱼(体长≤格对角线): 占1格1槽(=#8831语义);
//   - 中大型鱼(#8832): 沿体轴分段(体长/格对角线取整, 上限BIO_SEGS=8段),
//     每段中心所在格各占1槽(同格去重) — 大鱼占据其身体覆盖的多个立方格;
//   - 迁移(游动): 目标覆盖格集与旧格集diff — 新增格全或无CAS占位(失败回滚
//     本次新占=满格拒绝, 不得进入), 成功后释放不再覆盖的旧格(claim-then-
//     release恒持≥1槽), 消费方cs_physics鱼块负责滑行试探/整体回退;
//   - 出生: 覆盖格集任一满格 → 拒绝重投(cs_emit bioBirthBlocked);
//   - 死亡(帧首orphan/帧末dead)释放全部槽位; killAll时CPU整块清零。
//
// info槽位打包: 高16位=有效体长px(round=VS实际渲染全长 size×spScale×1.75
// ×pxS, 跨物种交互统一尺度 #8832"按实际渲染大小"), 低16位=speciesQ
// (内置鱼群=fsv 0-9; 动态behavior=6类型=256+variant)。
//
// ⚠ 使用者必须在 #include 之前声明以下 uniform (GLSL禁止重复声明):
//    uniform vec4 uBioGrid;     // x=enable(1开/0关零回归) y=predation z=sizeRatio w=eatScale
//    uniform vec3 uBioGridMin;  // 网格域下界(=env bounds min)
//    uniform vec3 uBioGridMax;  // 网格域上界(=env bounds max)
// ⚠ bioOwnerN 索引上界=粒子池容量×BIO_SEGS: buffer按 maxParticles*4*8 分配。
// ============================================================================
#ifndef BIO_GRID_GLSL_
#define BIO_GRID_GLSL_

const int   BIO_DIM   = 64;              // 每轴格子数 (默认64×64×64)
const uint  BIO_CELLS = 64u * 64u * 64u; // 262144 格
const int   BIO_SEGS  = 8;               // #8832: 每鱼最大占用格数(体轴分段上限)

// binding=15: 格子槽数组(8MB) + 每粒子槽位归属表(32MB@1M池×8段) — 单SSBO单绑定
struct BioCell { uvec4 ids; uvec4 info; };   // ids[i]=0空槽 / 粒子idx+1; info[i]=打包(lengthQ<<16|speciesQ)
layout(std430, binding = 15) coherent buffer BioGridBuffer {
    BioCell bioCells[BIO_CELLS];
    uint    bioOwnerN[];                     // [粒子idx*BIO_SEGS+k] = cellIdx*4+slot+1; 0=无
};

// pos → 格子坐标; 返回false=域外(不参与网格: 不claim/不约束/查询不可见)
bool bioCellOf(vec3 pos, out uint cellIdx){
    // rel换算到格子单位[0,64): ×BIO_DIM/(max-min) — 漏乘64会全鱼塌缩cell(0,0,0)
    vec3 rel = (pos - uBioGridMin) * float(BIO_DIM)
             / max(uBioGridMax - uBioGridMin, vec3(1e-4));
    if(rel.x < 0.0 || rel.x >= float(BIO_DIM) || rel.y < 0.0 || rel.y >= float(BIO_DIM)
       || rel.z < 0.0 || rel.z >= float(BIO_DIM)) return false;
    ivec3 c = ivec3(floor(rel));
    c = clamp(c, ivec3(0), ivec3(BIO_DIM - 1));
    cellIdx = uint(c.x) + 64u * (uint(c.y) + 64u * uint(c.z));
    return true;
}

// 格子4槽是否全满 (excludePid=排除自身idx+1的槽, 0=不排除)
bool bioCellFull(uint cellIdx, uint excludePid){
    uvec4 ids = bioCells[cellIdx].ids;
    int nUsed = 0;
    for(int s = 0; s < 4; s++){
        uint id = ids[s];
        if(id == 0u || id == excludePid) continue;
        nUsed++;
    }
    return nUsed >= 4;
}

// claim: 在cellIdx找一个空槽原子占位(0→pid), 成功写info并返回slot(0-3), 失败-1
int bioClaim(uint cellIdx, uint pid, uint packedInfo){
    for(int s = 0; s < 4; s++){
        uint prev = atomicCompSwap(bioCells[cellIdx].ids[s], 0u, pid);
        if(prev == 0u){
            bioCells[cellIdx].info[s] = packedInfo;
            return s;
        }
    }
    return -1;
}

// release: 释放自己占有的槽(CAS校验仍是自己的pid, 防误释放他人槽)
void bioRelease(uint cellIdx, int slot, uint pid){
    if(cellIdx >= BIO_CELLS || slot < 0 || slot > 3) return;
    atomicCompSwap(bioCells[cellIdx].ids[slot], pid, 0u);
}

// info打包: 体长px(高16位, 1px精度) + speciesQ(低16位)
uint bioPackInfo(float lenPx, uint speciesQ){
    uint lq = uint(clamp(round(lenPx), 0.0, 65535.0));
    return (lq << 16) | (speciesQ & 0xFFFFu);
}
// 解包
float bioInfoLen(uint info)  { return float(info >> 16); }
uint  bioInfoSpecies(uint info){ return info & 0xFFFFu; }

// ==== #8832: 多格占用(体轴分段) ====

// 格对角线长度(段数换算基准: 体长跨多少格)
float bioCellDiag(){
    return length((uBioGridMax - uBioGridMin) / float(BIO_DIM));
}

// 体轴分段覆盖格收集: 沿fwd把鱼身分nSeg段(≤BIO_SEGS), 每段中心所在格各占1槽
// (同格去重; 段中心出域跳过该段 — 域外无格子; 中心域内即参与)。
// 返回false=完全出域(0段在域内=整体域外)。
bool bioCoverCells(vec3 pos, vec3 fwd, float lenPx, out uint cells[BIO_SEGS], out int n){
    n = 0;
    float segLen = lenPx * 0.9;                       // 采样体长90%(头尾鳍让出)
    int nSeg = clamp(int(round(lenPx / bioCellDiag())), 1, BIO_SEGS);
    for(int i = 0; i < nSeg; i++){
        float t = (float(i) + 0.5) / float(nSeg) - 0.5;
        vec3 sp = pos + fwd * (t * segLen);
        uint c;
        if(!bioCellOf(sp, c)) continue;               // 段出域: 跳过
        bool dup = false;
        for(int k = 0; k < n; k++) if(cells[k] == c){ dup = true; break; }
        if(!dup) cells[n++] = c;
    }
    return n > 0;
}

// 格集claim(全或无): 对cells[0..n)逐格占位 — 该格ids已含pid则跳过(保留旧占,
// 兼容格集重叠迁移), 否则CAS空槽。全部成功返回true并输出每格槽位号; 任一
// 失败回滚本次新占的槽(旧占不动)返回false — 调用方保持旧格集不动即安全。
bool bioClaimSet(uint cells[BIO_SEGS], int n, uint pid, uint packedInfo, out int slots[BIO_SEGS]){
    uint newCells[BIO_SEGS];
    int  newSlots[BIO_SEGS];
    int  nNew = 0;
    for(int i = 0; i < n; i++){
        // 旧占检查: 该格已有自己的槽(撕裂自愈: owner与ids不一致时按ids为准)
        uvec4 ids = bioCells[cells[i]].ids;
        int own = -1;
        for(int s = 0; s < 4; s++) if(ids[s] == pid){ own = s; break; }
        if(own < 0){
            own = bioClaim(cells[i], pid, packedInfo);
            if(own < 0){
                for(int r = 0; r < nNew; r++)          // 回滚本次新占
                    bioRelease(newCells[r], newSlots[r], pid);
                return false;
            }
            newCells[nNew] = cells[i]; newSlots[nNew] = own; nNew++;
        }
        slots[i] = own;
    }
    return true;
}

// 释放粒子idx在owner表记录的全部槽位(死亡/出域), 顺带清零owner段
void bioReleaseOwner(uint pid, uint idx){
    for(int k = 0; k < BIO_SEGS; k++){
        uint ow = bioOwnerN[idx * uint(BIO_SEGS) + uint(k)];
        if(ow == 0u) continue;
        bioRelease((ow - 1u) >> 2, int((ow - 1u) & 3u), pid);
        bioOwnerN[idx * uint(BIO_SEGS) + uint(k)] = 0u;
    }
}

#endif // BIO_GRID_GLSL_
