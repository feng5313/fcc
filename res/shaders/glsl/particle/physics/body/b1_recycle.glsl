// ============================================================================
// [cs_physics·body/b1_recycle.glsl] 死粒子孤儿回收(rotation.z标记→网格槽释放→配额归还→窄写死态→入freeList)
// 管线位置: main()体 | 源: 原cs_physics.glsl L678-L726 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================

    uint idx=gl_GlobalInvocationID.x;
    if(idx>=uint(uFrameParams.y))return;
    Particle p=particles[idx];
    uint ep0=slotEpoch[idx]; // #1766-R3: 帧首epoch快照(环抢索取比对基准)
    if(p.velLife.w<=0.0){
        // === 孤儿粒子回收 (self-healing) ===
        // rotation.z(initLife) > 0 表示待回收。必须先写回清空标记, 再入 freeList —
        // 若先入栈再写回, 同帧 spawn 复用后会被本线程死态覆盖并丢槽。
        if(p.rotation.z>0.0){
            // #1915 生物网格: 孤儿回收安全网释放槽位 (正常死亡在帧末dead分支已
            // 释放并清owner; 此处兜底撕裂/异常路径残留。CAS只释放仍属于自己的槽)
            // #8832: 多格占用版本(体轴分段多槽)
            if(uBioGrid.x > 0.5){
                bioReleaseOwner(idx + 1u, idx);
            }
            if(p.extra.z>0.5){
                uint emId=uint(p.extra.y);
                if(emId<64u){  // #1873: 32→64 (emitterAlive[64]扩容同步, 36发射器时emId32-35泄漏配额)
                    uint old=atomicAdd(emitterAlive[emId],0xFFFFFFFFu);
                    if(old==0u)atomicAdd(emitterAlive[emId],1u);
                }
                // 烟花壳/配额占位消亡: 归还随机种类计数 (TEX_FW_BASE=132)
                if(uint(p.typeColor.x)==13u){
                    uint vk=uint(clamp(p.typeColor.y-132.0,0.0,9.0));
                    uint ok=atomicAdd(fwKindAlive[vk],0xFFFFFFFFu);
                    if(ok==0u)atomicAdd(fwKindAlive[vk],1u);
                }
                p.extra.z=0.0;
            }
            p.rotation.z=0.0;
            // #1766-R5(伪壳根治): 死亡回收改窄写(4B原子分量) — 旧版整体96B写回与
            // 同帧pop者96B新粒子写交错撕裂, "死壳快照extra.w=0×新粒子velLife.w>0"
            // 组合出伪壳(phase=0活壳)→以壳身份每帧喷子→死亡入栈→更多pop交错→
            // 指数雪崩(fwprobe10: crackle95万/GHOST槽49324)。窄写交错极限=误杀
            // 新粒子(有界丢失), 任何交错组合不可能产生 velLife>0+extra.w=0 伪壳。
            if(slotEpoch[idx]!=ep0) return;
            particles[idx].extra.z=0.0;
            particles[idx].rotation.z=0.0;
            memoryBarrier();
            if(slotEpoch[idx]!=ep0) return; // 写回中被索取: 不入栈(偷取者接管)
            // #1766(风主#8321): 守卫改uMaxParticlesPhys(缓冲真实容量) — 旧uFrameParams.y
            // (≈alive*2+512)当栈容量, 排水期入栈位置超窗被丢但freeCount已++ → 死槽
            // 永久泄漏+计数虚高 → 池假满 → 全走环抢(撕裂写温床)
            uint slot=atomicAdd(freeCount,1);
            if(slot<uint(uMaxParticlesPhys))freeIndices[slot]=idx;
        }
        return;
    }
