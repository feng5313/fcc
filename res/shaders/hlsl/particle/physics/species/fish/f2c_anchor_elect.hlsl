// 头鱼按物种和分区选举。切换角色不打断已接收的航段。
        bool schoolNavF = isSchool && !attOn && !schoolShow && !fishStatic && uBioGrid.x > 0.5;
        bool headOk = false;
        bool amHead = false;
        uint hid = 0u;
        uint curH = 0u;
        int shSlot = -1;
        uint termNow = 0u;
        if(schoolNavF){
            // 头鱼: 同种且本届. 死了换. 活着也按物种固定的 3~10 秒换一条.
            // 每物种独立槽[88+slot]: 多种类同时各有头鱼, 互不干扰.
            float termLen = lerp(3.0, 10.0, frac(sin(float(bioSpecies) * 12.9898) * 43758.5453));
            termNow = uint(floor(time / termLen)) & 2047u;
            shSlot = (bioSpecies <= 9)
                       ? int(bioSpecies)
                       : (bioSpecies >= 256 && bioSpecies <= 291
                          ? int(bioSpecies - 246) : -1);
            // #2100 海洋3D对齐: 物种槽×9空间zone(bioGrid xy 3×3, 按鱼
            // 当前位置) — 同物种多群分布全水域; zone=选举+锚定分区。
            // ⚠勿超3×3: 6×6实测GPU爆炸(fps6/CS 50ms+) — zone域<15格
            // 时bioStepWp航点搜索恒败=每帧全量重决策(头鱼轮流+邻格
            // 扫描风暴), 3×3(zone~48×29格)搜索域充足零慢帧(d1dd4实测)。
            if(shSlot >= 0){
                float3 zg3 = clamp((pos - uBioGridMin)
                                   / max(uBioGridMax - uBioGridMin,
                                         float3(1e-4, 1e-4, 1e-4)),
                                   float3(0.0, 0.0, 0.0), float3(0.999, 0.999, 0.999));
                shSlot = shSlot * 9 + int(zg3.y * 3.0) * 3
                       + int(zg3.x * 3.0);
            }
            if(shSlot >= 0){
            curH = counters[0].schoolHeads[shSlot];
            hid = curH & 0x1FFFFFu;
            uint termBits = curH >> 21;
            bool slotAlive = false;
            bool speciesOk = false;
            bool legHoldQ = false;
             if(hid > 0u && hid <= uint(uMaxParticlesPhys)){
                 Particle hq = particles[hid - 1u];
                 if(hq.velLife.w > 0.0){
                     slotAlive = true;
                     legHoldQ = hq.extra2.w < 0.0 && -hq.extra2.w > time;
                     // #2100 zone失效: 头鱼游出槽zone(跨区巡游)→槽视
                     // 为stale→本zone留守成员重选新头鱼(群分裂); 头鱼
                     // 进入邻zone后按当前位置抢槽/入群=新群种子 —
                     // 群吸附zone, 遏制群合并富集(全图1巨群缺陷)。
                     float3 hzQ = clamp((hq.posSize.xyz - uBioGridMin)
                                      / max(uBioGridMax - uBioGridMin,
                                            float3(1e-4, 1e-4, 1e-4)),
                                      float3(0.0, 0.0, 0.0), float3(0.999, 0.999, 0.999));
                     if(int(hzQ.y * 3.0) * 3 + int(hzQ.x * 3.0)
                        != shSlot - (shSlot / 9) * 9){
                         slotAlive = false;
                     } else {
                     uint tpQ = uint(hq.typeColor.x + 0.5);
                     bool aliasQ = (uBehaviorAliasAt(min(tpQ, 63u)) != tpQ);
                     uint spQ = aliasQ ? (256u + uint(clamp(hq.angVel.z, 0.0, 255.0)))
                                      : uint(clamp(int(hq.angVel.z + 0.5), 0, 9));
                     speciesOk = (spQ == bioSpecies);
                      // 航段未结束时不换届，避免全群中途改跟另一条头鱼。
                      if(speciesOk && (termBits == termNow || legHoldQ)){
                          headOk = true;
                          schoolHeadPos = hq.posSize.xyz;
                          schoolHeadVel = hq.velLife.xyz;
                          schoolHaveHead = true;
                          // #2212 头鱼航段休游态(idle/慢游)
                          schoolHeadRest = (hq.extra3.y > 3.5
                                            && hq.extra3.y < 5.5);
                      }
                     }
                 }
             }
            bool expired = slotAlive && speciesOk && (termBits != termNow) && !legHoldQ;
            bool stale = slotAlive && !speciesOk;   // 槽被异种占据: 无条件夺回
            if(!headOk && (!slotAlive || expired || stale)){
                // 有同伴时旧头鱼不连任. 只剩自己才续任.
                // 解散冷却期内禁止选举(3秒不组群); 到期槽仍空
                // → 本门放行, 自然重建头鱼.
                bool disbandCool = (counters[0].schoolDisband > 0u)
                                   && (uint(time) < counters[0].schoolDisband);
                bool outgoing = (hid == idx + 1u);
                if(!disbandCool && (!outgoing || bioNSame < 1)){
                    uint mine = (termNow << 21) | (idx + 1u);
                    uint casIgn;   // GL: atomicCompSwap(schoolHeads[shSlot], curH, mine)
                    InterlockedCompareExchange(counters[0].schoolHeads[shSlot], curH, mine, casIgn);
                }
                curH = counters[0].schoolHeads[shSlot];
                hid = curH & 0x1FFFFFu;
                if(hid > 0u && hid <= uint(uMaxParticlesPhys)){
                    if(hid == idx + 1u){
                        headOk = true;
                        schoolHeadPos = pos;
                        schoolHeadVel = vel;
                        schoolHaveHead = true;
                    } else {
                        Particle hq2 = particles[hid - 1u];
                        if(hq2.velLife.w > 0.0){
                            uint tpQ = uint(hq2.typeColor.x + 0.5);
                            bool aliasQ = (uBehaviorAliasAt(min(tpQ, 63u)) != tpQ);
                            uint spQ = aliasQ ? (256u + uint(clamp(hq2.angVel.z, 0.0, 255.0)))
                                             : uint(clamp(int(hq2.angVel.z + 0.5), 0, 9));
                            if(spQ == bioSpecies){
                                headOk = true;
                                schoolHeadPos = hq2.posSize.xyz;
                                schoolHeadVel = hq2.velLife.xyz;
                                schoolHaveHead = true;
                                // #2212 头鱼航段休游态(idle/慢游)
                                schoolHeadRest = (hq2.extra3.y > 3.5
                                                  && hq2.extra3.y < 5.5);
                            }
                        }
                    }
                }
            }
            // 头鱼速度低于脱群阈值(schoolFloor) → 解散鱼群
            // — 清头鱼槽(全员当帧转无头鱼分支: 自选航点+群游速度巡游)
            // +3秒组群冷却(schoolDisband=截止秒, 冷却期内选举禁止).
            // 全员同读槽头鱼速度→一致检测; CAS清槽多鱼并发仅首者胜
            // (余no-op无害). 头鱼受阻减速(满格/岸线)即失领航能力,
            // 解散各自疏散后3秒再重组.
            // #2212 头鱼休游航段(整群idle/慢游)速度低=节律不是受阻,
            // 解散检测豁免(否则群刚休下就被误解散)。
            bool headWaitingF = false;
            if(headOk){
                float deadlineF = -particles[hid - 1u].extra2.w;
                headWaitingF = deadlineF == 0.0 || deadlineF > time;
            }
            if(headOk && length(schoolHeadVel) < schoolFloor
               && !schoolHeadRest && !headWaitingF){
                InterlockedMax(counters[0].schoolDisband, uint(time + 3.0));
                uint casIgn2;   // GL: atomicCompSwap(schoolHeads[shSlot], curH, 0u)
                InterlockedCompareExchange(counters[0].schoolHeads[shSlot], curH, 0u, casIgn2);
                headOk = false;
                schoolHaveHead = false;
            }
            // 镜像到块级(迁移块头鱼受阻解散CAS消费)
            disbandSlot = shSlot;
            disbandCurH = curH;
            } // shSlot >= 0
            amHead = headOk && (hid == idx + 1u);
            if(amHead) schoolAmHead = true;
            // 头鱼航点统一读取 — 任何原因脱群的鱼(落群/
            // 未入群)目标=头鱼航点而非头鱼当前位置(追移动靶永远追
            // 不上; 航点=群去向汇合点)。逃离/夺食/解散期除外:
            // attOn单鱼路径/evtW回归追头鱼位置(追赶群体语义)/
            // 解散冷却槽空headOk=false自然旁路。
            if(headOk && !amHead && !evtW && hid > 0u
               && hid <= uint(uMaxParticlesPhys)){
                Particle hqW = particles[hid - 1u];
                if(hqW.extra3.x < -1.5){
                    int ipW = int(-hqW.extra3.x - 1.0 + 0.5);
                    int cellW = ipW - (ipW / 262144) * 262144;
                    if(cellW >= 0 && cellW < 262144)
                        schoolHeadWp = wpExact(cellW, hqW.extra.x);  // #10478
                }
            }
        }
