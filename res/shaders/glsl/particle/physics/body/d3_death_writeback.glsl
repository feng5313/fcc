// ============================================================================
// [cs_physics·body/d3_death_writeback.glsl] 死亡路径(烟花窄写/网格槽释放/配额归还/freeList入栈) + 昆虫星尘子粒子 + 存活写回(epoch守卫)
// 管线位置: main()体 | 源: 原cs_physics.glsl L7040-L7137 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================
    if(life<=0.0){
        // (#1778R14: TEMP-DIAG死因码已删 — 标记只改局部life/vel, death分支
        // 无return落空后主写回写的是陈旧p(velLife只在else存活分支更新),
        // 标记永不持久化=仪器失效; oob执行性已由R13判框数学+runw25实测
        // 推翻"鱼在图外"前提(旧outRect判据忘了center偏移+旋转), 恢复真死)
        if(type==13u){
            // #1766-R5(伪壳根治,同orphan/非烟花死亡): 烟花死亡不走主写回整体96B写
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
            // #1915 生物网格: 死亡必释放槽位(先于入freeList — 新生儿首帧读到
            // owner=0, 不会误认旧槽位; 槽位id清零后查询立即不可见)
            // #8832: 多格占用版本(体轴分段多槽全释放)
            if(uBioGrid.x > 0.5){
                bioReleaseOwner(idx + 1u, idx);
            }
            if(p.extra.z>0.5){
                uint emId=uint(p.extra.y);
                if(emId<64u){  // #1873: 32→64 (emitterAlive[64]扩容同步, 36发射器时emId32-35泄漏配额)
                    uint old=atomicAdd(emitterAlive[emId],0xFFFFFFFFu);
                    if(old==0u)atomicAdd(emitterAlive[emId],1u);
                }
                p.extra.z=0.0;
            }
            p.velLife.w=0.0; p.rotation.z=0.0;
            // #1766-R5(伪壳根治,同orphan处): 窄写4B原子分量防与同帧pop者96B写
            // 交错撕裂出伪壳(velLife>0+extra.w=0); 交错极限=误杀新粒子(有界丢失)
            if(slotEpoch[idx]!=ep0) return;
            particles[idx].velLife.w=0.0;
            particles[idx].rotation.z=0.0;
            memoryBarrier();
            if(slotEpoch[idx]!=ep0) return; // 写回中被索取: 不入栈不计alive
            memoryBarrier();
            // #1766: 守卫同orphan处 — uMaxParticlesPhys防泄漏(见上)
            uint slot=atomicAdd(freeCount,1);
            if(slot<uint(uMaxParticlesPhys))freeIndices[slot]=idx;
            atomicAdd(aliveCount,1u);
            return;
        }
    } else {
        // === 虚幻昆虫星尘粒子 ===
        // variant >= 8 (炫彩蝶/小精灵) 飞行时持续散落星尘粒子
        // 参考烟花crackle粒子, 持续少量发射(~10/s), 颜色跟随昆虫自定义颜色
        // uTypeBuoyancy[4].y = 星尘开关 (1.0=开, 0.0=关) — per-type OR 兜底
        // #1667: 星尘 per-emitter — windEnv.w = stardustEnabled (CPU uploadEmitterData 打包),
        // 多昆虫发射器各自开关, 不再互相牵连; 无归属(emId越界)回退per-type OR值
        bool emStardust = uTypeBuoyancy[4].y > 0.5;
        {
            int emIdSd = int(p.extra.y);
            if(emIdSd >= 0 && emIdSd < uEmitterWindCount){
                emStardust = emitters[emIdSd].windEnv.w > 0.5;
            }
        }
        if(type==16u && shapeParam >= 8.0 && emStardust){
            float dustChance = fract(sin(seed * 0.017 + time * 9.7) * 43758.5453);
            if(dustChance > 0.83){ // ~17% per frame ≈ 10/s (v3: 密度加倍, 原0.915/8.5%)
                uint dustSlot;
                if(fwAllocChild(dustSlot)){
                    float insectHue = p.typeColor.z;
                    float ds = fract(sin(seed * 0.043 + time * 13.7) * 16384.0);
                    float ds2 = fract(sin(seed * 0.089 + time * 7.3) * 8192.0);
                    float ds3 = fract(sin(seed * 0.061 + time * 5.1) * 24634.1);
                    vec3 dpos = pos + vec3((ds-0.5)*size*0.8, (ds2-0.5)*size*0.5, (ds3-0.5)*size*0.4);
                    vec3 dvel = vel * 0.15 + vec3((ds-0.5)*8.0, -15.0 - ds2*10.0, (ds3-0.5)*4.0);
                    float dLife = (0.6 + ds * 1.2) * 0.333; // v3: 生命减为1/3
                    // v2: 大小减为1/3 (风主: 4~12px太大)
                    float dSize = (4.0 + ds2 * 8.0) * 0.333;
                    // v2: 颜色完全跟随昆虫自定义色参数 (无随机偏移, 不再±30°/随机色相)
                    // typeColor.z编码: 整数=hue, 小数=sat override → 直接复制昆虫的值
                    float dHue = (insectHue < 0.0) ? 222.0 : insectHue;
                    Particle dust;
                    dust.posSize = vec4(dpos, dSize);
                    dust.velLife = vec4(dvel, dLife);
                    dust.rotation = vec4(0.0, 0.0, dLife, 0.0);
                    dust.angVel = vec4(0.0, seed + ds * 100.0, 0.0, 0.0);
                    dust.typeColor = vec4(4.0, 42.0, dHue, 0.50); // type=4 Spark, texIdx=42, hue完全=昆虫
                    dust.extra = vec4(0.9, 0.0, 0.0, 0.0);
                    dust.extra2 = vec4(0.0); dust.extra3 = vec4(0.0); // #1940新槽清零
                    particles[dustSlot] = dust;
                }
            }
        }
        p.posSize=vec4(pos,size); p.velLife=vec4(vel,life);
        p.rotation=vec4(roll,pitch,initLife,rollVel);
        p.angVel.x=pitchVel; p.angVel.z=shapeParam; p.angVel.w=yawVel;
    }
    // #1766-R3: 帧内epoch被环抢bump → 槽已易主, 放弃本帧写回(丢一帧更新无害;
    // 壳/爆星永不被偷, 撕裂仅存"死拖尾×新子粒子"交错=有界无雪崩链)
    if(slotEpoch[idx]==ep0) particles[idx]=p;
