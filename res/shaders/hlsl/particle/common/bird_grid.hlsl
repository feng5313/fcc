// ============================================================================
// hlsl/particle/common/bird_grid.hlsl — 鸟群专用空间哈希网格 (#2327 v10)
// (风主#10942钦定: 不复用鱼BioGrid — 鱼域在水下, 鸟域在水上;
//  #10943钦定: 鸟群按需定制数据结构, 每格多粒子)
//
// 存储: 复用 bioGrid 单缓冲(u7 bioBuf)的 bioCells 区尾空闲区
//   [245760, 262144) 格 = 16384 哈希格 × 16 槽 × uint = 1MB —
//   零新 UAV/零新 buffer(DX11 CS5.0 UAV u0..u7 已满, 追加不可能);
//   C++ 侧鱼格数上限 262144→245760(维度shrink兜底)保证零重叠。
//
// 槽位打包: uint = (stamp<<24) | (粒子idx+1)
//   stamp = uint(floor(time*30))&255 — 30Hz桶, 同dispatch内全体线程一致。
// 读旧写新零竞态(v10f语义): 查询接受**任何非本帧stamp**的槽(数据年龄
// 1~3帧, boids软力无碍, 永不为空) — 旧"只认上一桶"在30Hz桶×60fps下仅
// 进位后第一帧有效(其余帧prev桶已被本帧CAS覆盖清空=nNbr恒0全员掉队)。
// 本帧新写入(stamp==cur)被查询天然跳过 → 单dispatch零竞态免双缓冲免清零。
// 惰性CAS注册: 槽值==0或stamp≠当前帧即可占(读旧值精确CAS); 16槽全满=
// 本帧丢注册(该鸟不被查询, 下帧重试 — 高密度瞬时丢弃, boids软力无感)。
// 鸟群是柔性boids查询密集型负载: 无体积占用语义(鱼槽位claim满格拒绝/
// 出生blocked语义一概不需要), 哈希碰撞=同格链(容忍, 邻域扫描照常)。
//
// ⚠ 使用者须先 include bio_grid.hlsl(bioBuf@u7 声明) — cs_physics.hlsl
//   decl_env_water.hlsl 已引入, 本文件在其后 include。
// ============================================================================
#ifndef BIRD_GRID_HLSL_
#define BIRD_GRID_HLSL_

static const uint BIRD_GRID_CELLS  = 16384u;   // 2^14 (哈希掩码对齐)
static const uint BIRD_GRID_SLOTS  = 16u;      // 每格槽位(高密度团支持)
static const uint BIRD_GRID_CELL0  = 245760u;  // bioCells区尾鸟区起始格号
static const uint BIRD_GRID_BASE   = BIRD_GRID_CELL0 * 8u;  // uint偏移基址

// 30Hz时间桶stamp(time=uWindParams.z, 调用方传main局部time)
uint birdStamp(float time){
    return uint(floor(time * 30.0)) & 255u;
}

// 槽打包/解包
uint birdPackSlot(uint stamp, uint pid){ return (stamp << 24) | (pid + 1u); }
uint birdSlotStamp(uint v){ return v >> 24; }
uint birdSlotPid(uint v){ return v & 0x00FFFFFFu; }   // 粒子idx+1; 0非法

// 空间哈希格号 — step=格步世界px(自适应群规模), 域不限(全域可飞)
uint birdCellOf(float3 p, float step){
    float3 c = floor(p / max(step, 1.0));
    uint h = uint(c.x * 73856093.0) ^ uint(c.y * 19349663.0) ^ uint(c.z * 83492791.0);
    h ^= h >> 13;
    return (h & (BIRD_GRID_CELLS - 1u));
}
uint birdCellIdx3(int3 c){                            // 邻格格号(±1偏移直接算)
    uint h = uint(c.x * 73856093) ^ uint(c.y * 19349663) ^ uint(c.z * 83492791);
    h ^= h >> 13;
    return (h & (BIRD_GRID_CELLS - 1u));
}

// 槽读(原始uint)
uint birdSlotLoad(uint cell, uint s){
    return bioBuf[BIRD_GRID_BASE + cell * BIRD_GRID_SLOTS + s];
}

// 注册(惰性CAS): stamp=当前桶, pid=粒子idx。成功true。
// 空槽(0)或过期槽(stamp≠当前)精确CAS占位; 同槽竞争失败→下一槽。
bool birdGridRegister(uint cell, uint stamp, uint pid){
    uint packedMe = birdPackSlot(stamp, pid);
    [loop] for (uint s = 0u; s < BIRD_GRID_SLOTS; s++){
        uint v = bioBuf[BIRD_GRID_BASE + cell * BIRD_GRID_SLOTS + s];
        if (v == packedMe) return true;                 // 已注册(幂等)
        if (v != 0u && birdSlotStamp(v) == stamp) continue;  // 本桶他人
        uint prev;
        InterlockedCompareExchange(
            bioBuf[BIRD_GRID_BASE + cell * BIRD_GRID_SLOTS + s],
            v, packedMe, prev);
        if (prev == v) return true;                     // CAS成功=占位
    }
    return false;   // 16槽满/竞争激烈: 本帧丢弃注册(下帧重试)
}

#endif // BIRD_GRID_HLSL_
