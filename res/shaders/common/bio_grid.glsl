// ============================================================================
// common/bio_grid.glsl — 生物粒子空间管理系统公共库 (#1915 消息#8831)
//
// 纯GPU空间网格: 3D场景分割为 64×64×64 立方格(轴向均分场景包围盒), 每格
// 4个粒子槽位。管理粒子(鱼, 行为域6)以中心位置为准:
//   - 出生/迁移时 claim 新格子槽位(atomicCAS, 满格拒绝);
//   - claim成功后 release 旧槽位, 并更新 bioOwner[粒子idx] = cell*4+slot+1
//     (0=无槽位/gridless) — 单写者恒为粒子自身线程, 无锁安全;
//   - 移动约束: 目标格4槽全满 → 不得进入(滑动/回退, 消费方cs_physics鱼块);
//   - 死亡(帧首orphan/帧末dead分支)释放槽位; killAll时CPU整块清零。
//
// info槽位打包: 高16位=有效体长px(round, 跨物种交互的统一尺度; 出生claim时
// 以 size×spScale×1.75×pxS 计算一次, 静态), 低16位=speciesQ
// (内置鱼群=fsv 0-9; 动态behavior=6类型=256+variant)。
//
// ⚠ 使用者必须在 #include 之前声明以下 uniform (GLSL禁止重复声明):
//    uniform vec4 uBioGrid;     // x=enable(1开/0关零回归) y=predation z=sizeRatio w=eatScale
//    uniform vec3 uBioGridMin;  // 网格域下界(=env bounds min)
//    uniform vec3 uBioGridMax;  // 网格域上界(=env bounds max)
// ⚠ bioOwner 索引上界=粒子池容量: buffer按 maxParticles*4 分配(CPU同尺寸创建)。
// ============================================================================
#ifndef BIO_GRID_GLSL_
#define BIO_GRID_GLSL_

const int   BIO_DIM   = 64;              // 每轴格子数 (默认64×64×64)
const uint  BIO_CELLS = 64u * 64u * 64u; // 262144 格

// binding=15: 格子槽数组(8MB) + 每粒子槽位归属表(4MB@1M池) — 单SSBO单绑定
struct BioCell { uvec4 ids; uvec4 info; };   // ids[i]=0空槽 / 粒子idx+1; info[i]=打包(lengthQ<<16|speciesQ)
layout(std430, binding = 15) coherent buffer BioGridBuffer {
    BioCell bioCells[BIO_CELLS];
    uint    bioOwner[];                      // [粒子idx] = cellIdx*4+slot+1; 0=无槽位
};

// pos → 格子坐标(未钳制); 返回false=域外(不参与网格: 不claim/不约束/查询不可见)
bool bioCellOf(vec3 pos, out uint cellIdx){
    // rel换算到格子单位[0,64): ×BIO_DIM/(max-min) — 旧版漏乘64(rel∈[0,1)与64比较
    // 且floor恒0 → 全部鱼塌缩进cell(0,0,0), 4槽外全员gridless, #1915实测82/86吻合)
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

#endif // BIO_GRID_GLSL_
