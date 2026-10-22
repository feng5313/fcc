// ============================================================================
// [cs_physics·body/d3_death_writeback.hlsl] 死亡路径(烟花窄写/网格槽释放/配额归还/freeList入栈) + 昆虫星尘子粒子 + 存活写回(epoch守卫)
// (DX11译自 glsl/particle/physics/body/d3_death_writeback.glsl)
// 管线位置: main()体
// ============================================================================
    if(life<=0.0){
        if(type==13u){
            // 烟花死亡不走主写回整体96B写
            // — velLife.w=0落地瞬间槽变死, 同帧pop者(陈旧条目)96B新粒子写与主写回
            // 剩余字段交错可重组出伪壳(新粒子velLife.w>0×主写回extra.w=0壳phase)。
            // 窄写4B原子分量: 交错极限=新粒子单字段被清(误杀,有界), 无伪壳组合可能。
            // 保留 initLife>0 供 orphan 入栈; 勿清 extra.z (壳弹配额由 orphan 归还)
            if(initLife < 1e-4) initLife = 1.0;
            if(slotEpoch[idx]!=ep0) return; // 被偷取 → 偷取者独占, 放弃死态写
            particles[idx].velLife.w = 0.0;
            particles[idx].posSize.w   = 0.0;
            particles[idx].rotation.z  = initLife; // orphan标记(下帧orphan路径回收入栈)
            return;
        } else {
            // 非烟花: 先写死态再入栈, 与 orphan 同序, 防同帧复用被覆盖丢槽
            // 生物网格: 死亡必释放槽位(先于入freeList — 新生儿首帧读到
            // owner=0, 不会误认旧槽位; 槽位id清零后查询立即不可见)
            // 多格占用版本(体轴分段多槽全释放)
            if(uBioGrid.x > 0.5){
                bioReleaseOwner(idx + 1u, idx);
            }
            // 鸟住户网格: 死亡必释放槽位(先于入freeList — 新生儿首帧读
            // owner=0不会误认旧槽; owner=0未注册者安全no-op)
            if(uint(p.typeColor.x)==5u) birdGridRelease(idx);
            if(p.extra.z>0.5){
                uint emId=uint(p.extra.y);
                if(emId<64u){  // 与emitterAlive[64]同宽, 越界将泄漏配额
                    uint old;   // GL: atomicAdd(emitterAlive[emId],0xFFFFFFFFu)
                    InterlockedAdd(counters[0].emitterAlive[emId],0xFFFFFFFFu,old);
                    if(old==0u){ uint ign; InterlockedAdd(counters[0].emitterAlive[emId],1u,ign); }
                }
                p.extra.z=0.0;
            }
            p.velLife.w=0.0; p.rotation.z=0.0;
            // 窄写4B原子分量防与同帧pop者96B写
            // 交错撕裂出伪壳(velLife>0+extra.w=0); 交错极限=误杀新粒子(有界丢失)
            if(slotEpoch[idx]!=ep0) return;
            particles[idx].velLife.w=0.0;
            particles[idx].rotation.z=0.0;
            // GL: memoryBarrier() — D3D11同上下文UAV顺序保证, 无需barrier(规范§4)
            if(slotEpoch[idx]!=ep0) return; // 写回中被索取: 不入栈不计alive
            // GL: memoryBarrier() — 同上
            // 守卫同orphan处 — uMaxParticlesPhys防泄漏(见上)
            uint slot;   // GL: atomicAdd(freeCount,1)
            InterlockedAdd(counters[0].freeCount,1u,slot);
            if(slot<uint(uMaxParticlesPhys))freeIndices[slot]=idx;
            InterlockedAdd(counters[0].aliveCount,1u);
            return;
        }
    } else {
        // === 虚幻昆虫星尘粒子 ===
        // variant >= 8 (炫彩蝶/小精灵) 飞行时持续散落星尘粒子
        // 参考烟花crackle粒子, 持续少量发射(~10/s), 颜色跟随昆虫自定义颜色
        // uTypeBuoyancy[4].y = 星尘开关 (1.0=开, 0.0=关) — per-type OR 兜底
        // 星尘 per-emitter — windEnv.w = stardustEnabled (CPU uploadEmitterData 打包),
        // 多昆虫发射器各自开关, 不再互相牵连; 无归属(emId越界)回退per-type OR值
        bool emStardust = uTypeBuoyancy[4].y > 0.5;
        {
            int emIdSd = int(p.extra.y);
            if(emIdSd >= 0 && emIdSd < uEmitterWindCount){
                emStardust = emitters[emIdSd].windEnv.w > 0.5;
            }
        }
        if(type==16u && shapeParam >= 8.0 && emStardust){
            float dustChance = frac(sin(seed * 0.017 + time * 9.7) * 43758.5453);
            if(dustChance > 0.83){ // ~17% per frame ≈ 10/s
                uint dustSlot;
                if(fwAllocChild(dustSlot)){
                    float insectHue = p.typeColor.z;
                    float ds = frac(sin(seed * 0.043 + time * 13.7) * 16384.0);
                    float ds2 = frac(sin(seed * 0.089 + time * 7.3) * 8192.0);
                    float ds3 = frac(sin(seed * 0.061 + time * 5.1) * 24634.1);
                    float3 dpos = pos + float3((ds-0.5)*size*0.8, (ds2-0.5)*size*0.5, (ds3-0.5)*size*0.4);
                    float3 dvel = vel * 0.15 + float3((ds-0.5)*8.0, -15.0 - ds2*10.0, (ds3-0.5)*4.0);
                    float dLife = (0.6 + ds * 1.2) * 0.333;
                    float dSize = (4.0 + ds2 * 8.0) * 0.333;   // 小星尘点
                    // 颜色完全跟随昆虫自定义色参数 (无随机偏移)
                    // typeColor.z编码: 整数=hue, 小数=sat override → 直接复制昆虫的值
                    float dHue = (insectHue < 0.0) ? 222.0 : insectHue;
                    Particle dust;
                    dust.posSize = float4(dpos, dSize);
                    dust.velLife = float4(dvel, dLife);
                    dust.rotation = float4(0.0, 0.0, dLife, 0.0);
                    dust.angVel = float4(0.0, seed + ds * 100.0, 0.0, 0.0);
                    dust.typeColor = float4(4.0, 42.0, dHue, 0.50); // type=4 Spark, texIdx=42, hue完全=昆虫
                    dust.extra = float4(0.9, 0.0, 0.0, 0.0);
                    // extra3.x=星尘标志(vs/fs判别): slot42被火星sv0光点共用,
                    // 无标志的42=火星光点正常渲染(尺寸/颜色), 有标志=星尘小点
                    dust.extra2 = float4(0.0, 0.0, 0.0, 0.0); dust.extra3 = float4(1.0, 0.0, 0.0, 0.0);
                    particles[dustSlot] = dust;
                }
            }
        }
        p.posSize=float4(pos,size); p.velLife=float4(vel,life);
        p.rotation=float4(roll,pitch,initLife,rollVel);
        p.angVel.x=pitchVel; p.angVel.z=shapeParam; p.angVel.w=yawVel;
    }
    // 帧内epoch被环抢bump → 槽已易主, 放弃本帧写回(丢一帧更新无害;
    // 壳/爆星永不被偷, 撕裂仅存"死拖尾×新子粒子"交错=有界无雪崩链)
    if(slotEpoch[idx]==ep0) particles[idx]=p;
