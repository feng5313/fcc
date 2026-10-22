// ============================================================================
// [cs_physics·body/b1_recycle.hlsl] 死粒子孤儿回收(rotation.z标记→网格槽释放→配额归还→窄写死态→入freeList)
// (DX11译自 glsl/particle/physics/body/b1_recycle.glsl)
// 管线位置: main()体
// ============================================================================

    uint idx=DTid.x;
    if(idx>=uint(uFrameParams.y))return;
    Particle p=particles[idx];
    uint ep0=slotEpoch[idx]; // 帧首epoch快照(环抢索取比对基准)
    if(p.velLife.w<=0.0){
        // === 孤儿粒子回收 (self-healing) ===
        // rotation.z(initLife) > 0 表示待回收。必须先写回清空标记, 再入 freeList —
        // 若先入栈再写回, 同帧 spawn 复用后会被本线程死态覆盖并丢槽。
        if(p.rotation.z>0.0){
            // 生物网格: 孤儿回收安全网释放槽位 (正常死亡在帧末dead分支已
            // 释放并清owner; 此处兜底撕裂/异常路径残留。CAS只释放仍属于自己的槽)
            // 多格占用版本(体轴分段多槽)
            if(uBioGrid.x > 0.5){
                bioReleaseOwner(idx + 1u, idx);
            }
            // 鸟住户网格: 同上兜底释放(owner=0未注册者安全no-op)
            if(uint(p.typeColor.x)==5u) birdGridRelease(idx);
            if(p.extra.z>0.5){
                uint emId=uint(p.extra.y);
                if(emId<64u){  // 与emitterAlive[64]同宽, 越界将泄漏配额
                    uint old;   // GL: atomicAdd(emitterAlive[emId],0xFFFFFFFFu)
                    InterlockedAdd(counters[0].emitterAlive[emId],0xFFFFFFFFu,old);
                    if(old==0u){ uint ign; InterlockedAdd(counters[0].emitterAlive[emId],1u,ign); }
                }
                // 烟花壳/配额占位消亡: 归还随机种类计数 (TEX_FW_BASE=132)
                if(uint(p.typeColor.x)==13u){
                    uint vk=uint(clamp(p.typeColor.y-132.0,0.0,9.0));
                    uint ok;   // GL: atomicAdd(fwKindAlive[vk],0xFFFFFFFFu)
                    InterlockedAdd(counters[0].fwKindAlive[vk],0xFFFFFFFFu,ok);
                    if(ok==0u){ uint ign; InterlockedAdd(counters[0].fwKindAlive[vk],1u,ign); }
                }
                p.extra.z=0.0;
            }
            p.rotation.z=0.0;
            // 死亡回收窄写(4B原子分量) — 整体96B写回与同帧pop者96B新粒子写
            // 交错会撕裂出"死壳快照extra.w=0×新粒子velLife.w>0"伪壳
            // (phase=0活壳)→以壳身份每帧喷子→指数雪崩。窄写交错极限=误杀
            // 新粒子(有界丢失), 任何交错组合不可能产生 velLife>0+extra.w=0 伪壳。
            if(slotEpoch[idx]!=ep0) return;
            particles[idx].extra.z=0.0;
            particles[idx].rotation.z=0.0;
            // GL: memoryBarrier() — D3D11同上下文UAV顺序保证, 无需barrier(规范§4)
            if(slotEpoch[idx]!=ep0) return; // 写回中被索取: 不入栈(偷取者接管)
            // 守卫=uMaxParticlesPhys(缓冲真实容量) — 用uFrameParams.y
            // (≈alive*2+512)当栈容量, 排水期入栈位置超窗被丢但freeCount已++ → 死槽
            // 永久泄漏+计数虚高 → 池假满 → 全走环抢(撕裂写温床)
            uint slot;   // GL: atomicAdd(freeCount,1)
            InterlockedAdd(counters[0].freeCount,1u,slot);
            if(slot<uint(uMaxParticlesPhys))freeIndices[slot]=idx;
        }
        return;
    }
