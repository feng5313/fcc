// ============================================================================
// [cs_physics·decl_fw_alloc.glsl] 烟花子粒子分配器 fwAllocChildSteal/fwAllocChild/fwAllocStar (epoch防撕裂协议)
// 管线位置: 翻译单元声明区 | 源: 原cs_physics.glsl L79-L157 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================

// 烟花子粒子 — 对齐 fireworks-master ParticlePool 环形覆盖:
// 1) freeList (陈旧活槽丢弃清堵, 不回滚 freeCount); 2) 覆盖 1.5<phase<2.9 拖尾/crackle。
// 禁抢壳弹/爆星/配额占位(phase≥3); 禁占已在 freeList 的死槽 (双重分配会瞬灭)。
// 环抢范围=span(=物理CS扫描窗口): 保证活粒子索引恒<span → 渲染/物理无需满池实例化
// (满池1M实例×昆虫mesh数千顶点会GPU饱和; 见 csRange 计算)
// 烟花子粒子 — 对齐 fireworks-master ParticlePool 环形覆盖:
// 1) freeList (陈旧活槽丢弃清堵, 不回滚 freeCount);
// #1766-R3(风主"椰树转圈喷发/连续爆发+满天星空爆"): ②安全环抢 — freeList弹尽
// (窗口饥饿: 拖尾需求>>span=alive*2+512且pop丢弃≥span条目)时回收普通拖尾槽
// (严格1.5<phase<2.4, 不含crackle 2.5/2.6让其完整活到终结, 不含配额2.9防停发)。
// 撕裂防护(epoch协议): 偷取者 atomicCompSwap(slotEpoch[cand]→+1) 原子索取; 槽主
// (死亡/orphan/主写回)帧首快照ep0, 写回前比对≠即被索取→放弃写回→偷取者独占写。
// 壳/爆星/配额永不被偷(仅偷拖尾), 撕裂仅存"死拖尾×新子粒子"交错=有界无雪崩链。
// 旧版无索取协议, 偷取与死亡写回无序交错128B撕裂→幽灵壳(phase=0语义)→乘数雪崩
// (12s alive 100万/crackle 31万)。
// 索取后复核+水位门 版本见下; critical=爆星环专用(无条件), 其余乘数型走水位门
bool fwAllocChildSteal(out uint ti, bool critical){
    uint maxP = uint(uMaxParticlesPhys);
    uint span = max(uint(uFrameParams.y), 512u);
    // H2水位门: 乘数型子粒子(拖尾/头/尾迹)池饱和时禁环抢 — 盘龙头尾迹/椰树拖尾
    // 的潜在负载(头1800×4/帧×多秒)可达数十万, 池紧曾是事实上的限流器, 环抢解锁
    // 后必须以水位重建预算 (csRange≈alive*2+512 → 阈值maxP/8 ≈ alive<6%池)
    if(!critical && uint(uFrameParams.y) >= (maxP >> 3)) return false;
    uint base = atomicAdd(fwRing, 1u);
    for(int k = 0; k < 64; k++){
        uint cand = (base + uint(k) * 40503u + base * 2654435761u) % span;
        // H1双读一致性: velLife→extra→重读velLife (emit主分配写壳时 velLife先落
        // extra后落 — 单读会把"新壳命+旧拖尾phase"误判为活拖尾 → 索取→与壳写
        // 交错→伪壳(extra.w=0+子粒子命)→伪壳每帧喷子粒子=乘数雪崩(#1766-R4探针
        // 实测盘龙段808壳→5.3万头→95万crackle, R1幽灵壳的真正母源))
        float lf1 = particles[cand].velLife.w;
        if(lf1 <= 0.0) continue;
        if(uint(particles[cand].typeColor.x) != 13u) continue;
        float pw = particles[cand].extra.w;
        if(pw <= 1.5 || pw >= 2.4) continue;
        if(particles[cand].velLife.w <= 0.0) continue; // 写序已变, 弃
        // epoch CAS 索取
        uint ep = slotEpoch[cand];
        if(atomicCompSwap(slotEpoch[cand], ep, ep + 1u) != ep) continue;
        // H1索取后复核: CAS到写之间存在被换防窗口 — 状态不再是活普通拖尾则
        // 放弃(槽保持他人写入的状态; epoch多+1仅令原主跳过一帧写回, 无害)
        if(uint(particles[cand].typeColor.x) != 13u) continue;
        float pw2 = particles[cand].extra.w;
        float lf2 = particles[cand].velLife.w;
        if(lf2 <= 0.0 || pw2 <= 1.5 || pw2 >= 2.4) continue;
        atomicMax(maxLiveSlot, cand); // #1766-R10: 记录分配索引(窗口回落安全下限)
        ti = cand; return true;
    }
    return false;
}
bool fwAllocChild(out uint ti){
    uint maxP = uint(uMaxParticlesPhys);
    for(int t = 0; t < 8; t++){
        uint pf = atomicAdd(freeCount, 0xFFFFFFFFu);
        if(pf == 0u || pf > maxP){ atomicAdd(freeCount, 1u); break; }
        uint cand = freeIndices[pf - 1u];
        if(cand < uint(uFrameParams.y) && particles[cand].velLife.w <= 0.0){
            atomicMax(maxLiveSlot, cand); // #1766-R10
            ti = cand; return true;
        }
        // 陈旧条目: 已消耗, 不 restore (清堵)
    }
    return fwAllocChildSteal(ti, false);
}
// 爆星环专用: 爆星必须瞬间齐全(转圈喷发根因), 环抢不受水位门限制
bool fwAllocStar(out uint ti){
    uint maxP = uint(uMaxParticlesPhys);
    for(int t = 0; t < 8; t++){
        uint pf = atomicAdd(freeCount, 0xFFFFFFFFu);
        if(pf == 0u || pf > maxP){ atomicAdd(freeCount, 1u); break; }
        uint cand = freeIndices[pf - 1u];
        if(cand < uint(uFrameParams.y) && particles[cand].velLife.w <= 0.0){
            atomicMax(maxLiveSlot, cand); // #1766-R10
            ti = cand; return true;
        }
    }
    return fwAllocChildSteal(ti, true);
}
