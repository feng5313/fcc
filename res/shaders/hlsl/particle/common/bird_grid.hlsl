// ============================================================================
// hlsl/particle/common/bird_grid.hlsl — 鸟群 BioGrid 住户网格 (#2327 v11)
// (风主钦定: ①不复用鱼BioGrid缓冲 — 鱼域在水下, 鸟域在水面(#10942);
//  ②照鱼群架构直接三维网格, 去哈希零碰撞(#10988); ③每格容量4(#10995钦定);
//  ④格子保存粒子id + 粒子移动更新自身格子坐标和格内id(本次v11落地))
//
// 架构(与鱼群 bio_grid.hlsl 同构轻量版):
//   三维直接映射: cellIdx = cx + nx*(cy + ny*cz), 域=图片内容域×z深度带,
//   格步24px(超262144格预算时按立方根放大保覆盖), 每格4槽, 容量硬约束。
//   槽值=粒子idx+1(0=空槽)。
//   布局(C++单源): [鱼cells 262144×8][鱼owner pool×8][鸟cells 262144×4]
//   [鸟owner pool×2]; 鸟cells基址=uBirdGridB.w(=2097152+pool×8),
//   鸟owner基址=鸟cells尾(+1048576)。
//   birdOwner[idx] = {cell, slot+1} 两u32 — 每鸟户籍; 移动跨格claim新格
//   空槽(CAS)/释放旧格自己的槽(鱼群同款迁移语义); 满格=拒迁留旧格
//   (密度硬约束)。
//
// 住户语义(v10n"stamp轮转桶"废弃 — 只登记不删除=容量规则形同虚设):
//   查询直接读邻居格4槽拿真实id。单dispatch内claim/release并发时序噪声
//   ≈同格链容忍(boids软力, 1帧数据年龄无碍)。cs_physics鸟块每帧注册迁移;
//   死亡/孤儿(b1_recycle/d3)调birdGridRelease释放槽位; killAll整块清零。
//
// ⚠ 使用者须先 include bio_grid.hlsl(bioBuf@u7 声明) 与 decl_core.hlsl
//   (uBirdGridA/B 声明) — cs_physics.hlsl 两者均已先序引入。
// ============================================================================
#ifndef BIRD_GRID_HLSL_
#define BIRD_GRID_HLSL_

static const uint BIRD_GRID_SLOTS = 4u;   // 每格槽位(风主钦定容量4=密度硬上限)

// 世界pos → 直接映射格号(域外=false)
bool birdCellOf(float3 p, out uint cellIdx){
    float3 rel = (p - uBirdGridB.xyz) / max(uBirdGridA.w, 1.0);
    int3 c = int3(floor(rel));
    int3 dim = int3(uBirdGridA.xyz);
    if (any(c < int3(0, 0, 0)) || any(c >= dim)) return false;
    cellIdx = uint(c.x) + uint(dim.x) * (uint(c.y) + uint(dim.y) * uint(c.z));
    return true;
}

// 邻格格号(±1偏移; 越界=false) — 直接映射零碰撞
bool birdCellIdxN(int3 c, out uint cellIdx){
    int3 dim = int3(uBirdGridA.xyz);
    if (any(c < int3(0, 0, 0)) || any(c >= dim)) return false;
    cellIdx = uint(c.x) + uint(dim.x) * (uint(c.y) + uint(dim.y) * uint(c.z));
    return true;
}

// 槽基址(uBirdGridB.w=鸟格区起始uint偏移)
uint birdCellBase(uint cell){ return uint(uBirdGridB.w) + cell * BIRD_GRID_SLOTS; }

// 槽读(原始uint=粒子idx+1, 0空)
uint birdSlotLoad(uint cell, uint s){ return bioBuf[birdCellBase(cell) + s]; }

// 鸟owner表(基址=鸟格区尾262144×4槽): birdOwner[idx]={cell, slot+1}两u32
uint birdOwnerBase(){ return uint(uBirdGridB.w) + 1048576u; }
void birdOwnerSet(uint idx, uint cell, uint slot1){
    uint ob = birdOwnerBase() + idx * 2u;
    bioBuf[ob] = cell;
    bioBuf[ob + 1u] = slot1;
}

// 注册/迁移: pid=粒子idx。同格幂等快路(自己id仍在本格槽)→claim空槽CAS→
// 满格=false拒迁(户籍不动=留旧格密度硬约束)→更新户籍→释放旧格自己的槽
// (CAS校验自己id; idx复用后幽灵槽自愈)。仅本粒子线程写自己户籍=无并发写。
bool birdGridRegister(uint cell, uint pid){
    uint idp = pid + 1u;
    uint ob = birdOwnerBase() + pid * 2u;
    uint oldCell = bioBuf[ob];
    uint oldSlot1 = bioBuf[ob + 1u];
    // 同格幂等快路: 户籍指向本格且槽值仍是自己id
    if (oldCell == cell && oldSlot1 != 0u
        && birdSlotLoad(cell, oldSlot1 - 1u) == idp)
        return true;
    // claim本格空槽(CAS全或无)
    uint base = birdCellBase(cell);
    uint newSlot = 0xFFFFFFFFu;
    [loop] for (uint s = 0u; s < BIRD_GRID_SLOTS; s++){
        uint prev;
        InterlockedCompareExchange(bioBuf[base + s], 0u, idp, prev);
        if (prev == 0u){ newSlot = s; break; }
    }
    if (newSlot == 0xFFFFFFFFu) return false;    // 满格拒迁(户籍不动)
    birdOwnerSet(pid, cell, newSlot + 1u);
    // 跨格迁移: 释放旧槽(CAS校验仍是自己id — 防误释放继任者)
    if (oldSlot1 != 0u && oldCell != cell){
        uint prevIgnored;
        InterlockedCompareExchange(
            bioBuf[birdCellBase(oldCell) + (oldSlot1 - 1u)],
            idp, 0u, prevIgnored);
    }
    return true;
}

// 死亡/孤儿释放: 释放自己槽并清户籍(b1_recycle/d3死亡路径调用;
// CAS只释放仍属自己的槽; 未注册者owner=0为安全no-op)
void birdGridRelease(uint pid){
    uint ob = birdOwnerBase() + pid * 2u;
    uint oldCell = bioBuf[ob];
    uint oldSlot1 = bioBuf[ob + 1u];
    if (oldSlot1 != 0u){
        uint prevIgnored;
        InterlockedCompareExchange(
            bioBuf[birdCellBase(oldCell) + (oldSlot1 - 1u)],
            pid + 1u, 0u, prevIgnored);
    }
    bioBuf[ob] = 0u;
    bioBuf[ob + 1u] = 0u;
}

#endif // BIRD_GRID_HLSL_
