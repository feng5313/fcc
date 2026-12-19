// ============================================================================
// [cs_physics·species/fish/f2f_join_takeover.hlsl] 成员跟随链: 落群加速追赶/入群判定(头鱼航点逐帧跟随+到达夺槽CAS换届J2重决策)/未入群追头鱼航点/无头鱼自巡游(L分支)
// (f2_waypoint_school.hlsl行为域拆分#3343纯搬运; 源DX11译自 glsl/particle/physics/species/fish/f2_waypoint_school.glsl)
// 管线位置: main()体
// ============================================================================
                } else if(!haveGoal && headOk && length(vel) < schoolFloor
                          && paceSp > 1.0){
                    // 低于群游下限=落群: 不跟邻居, 加速追赶群去向。
                    // 目标=头鱼航点(非头鱼当前位置, 追移动
                    // 靶永远追不上; 航点=汇合点)。
                    // 自己被驱离 → 背离远点(驱离必须对
                    // 所有鱼生效, 头鱼位置可能在圈边=无效)。
                    // #2212 整群idle航段(paceSp=0)豁免: 悬停成员不误判
                    // 落群(追赶力会破坏整群休游)。
                    schoolJoin = false;
                    schoolToHead = true;
                    goalP = (dot(schoolHeadWp, schoolHeadWp) > 1.0)
                          ? schoolHeadWp + offJ : schoolHeadPos;
                    // (逃离目标由上方成员事件航点块承载; 逐帧radial覆盖已废)
                    haveGoal = true;
                } else if(!haveGoal && headOk && nJ > 0 && nJ <= 12){
                    // 入群: 目标=头鱼航点(逐帧跟随, seek自然转向; 无航向锁定)
                    // #2100 群密度上限: 邻域(27格)已入群同种>12=本地群满,
                    // 不再入群(自巡游=别处汇入/成新群种子) — 局部密度软
                    // 上限遏制巨群(472条实测), 群规模~25-35条。
                    // 已入群成员跟随不受限(无边界抖动)。
                    // 已入群成员跟随航点统一=头鱼航点 — 不做
                    // "头鱼航点无效时 fallback 临近鱼航点"(临近鱼航点
                    // =群内目标分裂源); 头鱼暂无有效航点(瞬态)追头鱼当前位置。
                    schoolJoin = true;
                    Particle hqF = particles[hid - 1u];
                    bool gotH = false;
                    if(hqF.extra3.x < -1.5){
                        int ipF = int(-hqF.extra3.x - 1.0 + 0.5);
                        int cellF = ipF - (ipF / 262144) * 262144;
                        if(cellF >= 0 && cellF < 262144){
                            float3 wpH = wpExact(cellF, hqF.extra.x);  // #10478 头鱼精确点
                            if(bioWpInside(wpH, boundsCnF, boundsExtF, diskWp)
                               && !(wmOn6
                                    && waterAt3P(wpH, fishViewCe, fishViewSe) < 0.5)){
                                // 到达头鱼航点 → 夺槽切换为头鱼
                                // + 立即重新决策航点(轮流领航; CAS失败=他人
                                // 先到, 本帧继续跟随)
                                float reachRJ = max(length(vel) * 0.6, 30.0 * pxS);
                                // 事件期真到达60px才夺槽(防伪到达频繁换头)
                                if(evtW) reachRJ = min(reachRJ, 60.0 * pxS);
                                bool takeOver = false;
                                // #2212 头鱼休游航段(idle/慢游)禁夺槽: 休游
                                // 航点近在咫尺, 成员到达即CAS+重掷骰=帧级
                                // 打断整群节律(实测0.13s级5↔0翻转链) —
                                // 休游期头鱼锁定, 航段由头鱼持有期自然结束
                                // (换届由term轮换/巡航期夺槽承载)。
                                bool headRestJ = (hqF.extra3.y > 3.5
                                                  && hqF.extra3.y < 5.5);
                                if(length(wpH - pos) < reachRJ && bioInGrid
                                   && !headRestJ){
                                    uint mineJ = (termNow << 21) | (idx + 1u);
                                    uint casOrigJ;   // GL: atomicCompSwap(...)==curH
                                    InterlockedCompareExchange(counters[0].schoolHeads[shSlot], curH, mineJ, casOrigJ);
                                    if(casOrigJ == curH){
                                        // 新头鱼航点决策: 常规沿自身速度/事件沿
                                        // 逃向(同头鱼链, 含6邻格同类避让延伸)
                                        int3 ccJ2 = bioCellXYZ(myCellBg);
                                         float saltJ2 = frac(sin((float(idx + 1u) * 17.13
                                                                  + time * 1.7321) * 43758.5453))
                                                     * 977.0 + seed * 78.233;
                                        // #2212 新头鱼航段节律掷骰(群游概率表,
                                        // 同H分支: 整群节律随头鱼)
                                        // #10475 idle出口约束(同S/H)。
                                        bool restLegJ2 = (p.extra3.y > 3.5
                                                          && p.extra3.y < 5.5);
                                         // #12176低速出口约束+死锁解锁+escape豁免(同S)
                                         bool fromIdleJ2 = (restLegJ2
                                                            && p.extra3.y < 4.5)
                                               || (!fleeAll6 && !evtW
                                                   && !(restLegJ2 && p.extra3.y > 4.4)
                                                   && dot(vel.xy, vel.xy)
                                                      < (20.0 * pxS) * (20.0 * pxS));
                                         int restJ2 = 0;
                                          if(restGate6 && !evtW && !soundEvtW){
                                             // #12181 慢游期满必巡航(单向链, 同S)
                                             if(restLegJ2 && p.extra3.y > 4.4){
                                                 restJ2 = 0;
                                             } else {
                                              float diceJ2 = frac(sin(seed * 173.7
                                                                      + time * 91.7
                                                                      + saltJ2 * 0.618)
                                                                  * 43758.5453);
                                              // #2225 游速≥1不进idle(同S分支)
                                              if(diceJ2 < 0.10 && !noIdle6) restJ2 = 4;
                                              else if(diceJ2 < 0.40) restJ2 = 5;
                                              else if(fromIdleJ2) restJ2 = 5;
                                             }
                                          } else if(!evtW && !soundEvtW && fromIdleJ2){
                                              // #12170/#12176 idle出口约束覆盖
                                              // 掷骰跳过路径(同S分支)
                                              restJ2 = 5;
                                          }
                                         float spdWpJ2 = paceSp;
                                         if(restJ2 == 4) spdWpJ2 = 1.0;
                                         else if(restJ2 == 5) spdWpJ2 = baseNow * 1.75;
                                         else if(paceSp < 1.0) spdWpJ2 = baseNow * 3.0;
                                         // #10475/#10478 航点构造(同S/H)。
                                         int pickJ2;
                                         float3 wpExJ2 = pos;   // #10478 意图精确点
                                         if(restJ2 == 4 || (fromIdleJ2 && !soundEvtW)){
                                             pickJ2 = int(bioCellIndex(clamp(ccJ2,
                                                      int3(1, 1, 1),
                                                      int3(bioDim()) - int3(2, 2, 2))));
                                         } else {
                                             // 声浪事件期夺槽: 同声浪航点编码(零偏转, 航程1秒)
                                             pickJ2 = bioStepWp(ccJ2, dirWpW, saltJ2, pos, boundsCnF,
                                                                  boundsExtF, diskWp,
                                                                  evtW ? escSpdF : (soundEvtW ? spdWpJ2 : 0.0),
                                                                  evtW ? evtDurW : (soundEvtW ? sndDurOf(sndSideOf(vel, dirWpW), false) : 0.0),
                                                                  mouseWpP, inflR_W, spdWpJ2,
                                                                  fishViewCe, fishViewSe, wmOn6,
                                                                  wpExJ2);
                                         }
                                            // -1=无合规航点, 保持旧航点(同S)
                                            if(pickJ2 >= 0){
                                            if(restJ2 != 4){
                                                float3 wpExAvJ2;   // 哨兵1e9=未重决策
                                                pickJ2 = wpAvoidSameSpecies(pickJ2, ccJ2, dirWpW, saltJ2,
                                                                         evtW ? escSpdF : (soundEvtW ? spdWpJ2 : 0.0),
                                                                         evtW ? evtDurW : (soundEvtW ? sndDurOf(sndSideOf(vel, dirWpW), false) : 0.0),
                                                                        bioSpecies, idx + 1u, pos, boundsCnF,
                                                                        boundsExtF, diskWp,
                                                                        mouseWpP, inflR_W, spdWpJ2,
                                                                        fishViewCe, fishViewSe, wmOn6,
                                                                        wpExAvJ2);
                                                if(wpExAvJ2.x < 9e8) wpExJ2 = wpExAvJ2;
                                            }
                                        // 常规航点避驱离圈
                                        if(!evtW)
                                            pickJ2 = wpAvoidMouse(pickJ2, fishMouseAttract,
                                                                  fishViewCe, fishViewSe, pxS);
                                        // #2212 idle/慢游航点深度钳: 深度变化≤1格
                                        if(restJ2 > 0)
                                            pickJ2 = wpClampDz1(pickJ2, ccJ2,
                                                                fishViewCe, fishViewSe, wmOn6);
                                        // 事件区段编码(逃离语义标记, 同S/H)
                                        p.extra3.x = evtW ? -(float(pickJ2) + 262145.0)
                                                          : -(float(pickJ2) + 1.0);
                                         // #2212 新头鱼航段节律状态(同H)
                                          // #10478 原方向慢游=4.5编码(同S/H); 声浪航点=-1 标记
                                          p.extra3.y = evtW ? 0.0
                                                    : (soundEvtW ? sndMarkOf(sndSideOf(vel, dirWpW))
                                                    : ((restJ2 == 5 && fromIdleJ2) ? 4.5
                                                                                   : float(restJ2)));
                                          // 持有期时间戳(同S/H; 夺槽一次性
                                          // 决策后进入头鱼持有节律; idle
                                          // 2.2~5.4s/慢游3.0~6.0s/声浪0.9s, 哈希避开
                                          // salt大幅值sin)
                                          p.extra2.w = evtW ? 0.0
                                                   : (soundEvtW) ? -(time + 0.9)
                                                   : (restJ2 == 4)
                                                    ? -(time + 2.2 + frac(seed * 2.17
                                                                        + time * 3.71) * 3.2)
                                                : (restJ2 == 5)
                                                  ? -(time + 3.0 + frac(seed * 2.17
                                                                      + time * 3.71) * 3.0)
                                                   : -(time + 1.3 + frac(saltJ2 * 2.13) * 0.9);
                                         // #10478/#10488 意图点编码(最终格内
                                         // xyz偏移)
                                         {
                                             float3 gszExJ2 = bioGridStep();
                                             p.extra.x = wpEncOff((wpExJ2 - bioCellCenter(pickJ2))
                                                                  / gszExJ2);
                                         }
                                        goalP = wpExJ2;
                                        haveGoal = true;
                                        gotH = true;
                                        takeOver = true;
                                        }
                                        // 本帧即头鱼状态(下方paceSp锁巡游档/
                                        // 模锁消费schoolAmHead)
                                        amHead = true;
                                        schoolAmHead = true;
                                    }
                                }
                                if(!takeOver){
                                    // 成员目标=头鱼航点+本鱼散布(水外
                                    // 逐级折半收缩回航点; 逃离期由上方
                                    // 成员事件航点块短路, 仅常规跟随)
                                    goalP = wpH + offJ;
                                    if(wmOn6){
                                        [loop] for(int kOF = 0; kOF < 3
                                            && waterAt3P(goalP, fishViewCe, fishViewSe) < 0.5; kOF++)
                                            goalP = lerp(goalP, wpH, 0.5);
                                    }
                                    // 声浪事件: 成员目标=自身+头鱼声浪航段方向×3s行程 — 方向取
                                    // 头鱼航点(持有期内恒定); 按自身速度方向逐帧重算=目标随转向
                                    // 追逐(转角超调/来回抖动); 头鱼无航段方向时退自身相对转向
                                    if(soundEvtW && length(dirWpW) > 0.5){
                                        float3 hLegJ = wpH - schoolHeadPos;
                                        float3 dirJ = (dot(hLegJ.xy, hLegJ.xy) > 1.0)
                                                    ? float3(normalize(hLegJ.xy), 0.0) : dirWpW;
                                        goalP = pos + normalize(dirJ) * max(paceSp * 3.0, 100.0 * pxS);
                                    }
                                    p.extra3.x = hqF.extra3.x;
                                    p.extra.x = hqF.extra.x;   // #10478 同步头鱼精确点
                                    // #2212 成员同步头鱼航段节律(idle/慢游
                                    // 整群一致; 头鱼巡航则清自身休游态)
                                    {
                                        float hStJ = hqF.extra3.y;
                                        p.extra3.y = (hStJ > 3.5 && hStJ < 5.5)
                                                   ? hStJ : 0.0;
                                    }
                                    haveGoal = true;
                                    gotH = true;
                                }
                            }
                        }
                    }
                    if(!gotH){
                        // 头鱼暂无有效航点: 追头鱼当前位置(航点源统一=头鱼)
                        goalP = schoolHeadPos;
                        haveGoal = true;
                    }
                } else if(!haveGoal && headOk){
                    // 未入群: 目标=头鱼航点(每帧更新)。
                    // (不用头鱼当前位置=追移动靶。)
                    // 自己被驱离 → 背离远点。
                    schoolJoin = false;
                    schoolToHead = true;
                    goalP = (dot(schoolHeadWp, schoolHeadWp) > 1.0)
                          ? schoolHeadWp + offJ : schoolHeadPos;
                    // (逃离目标由上方成员事件航点块承载; 逐帧radial覆盖已废)
                    haveGoal = true;
                } else if(!haveGoal && uBioGrid.x > 0.5 && bioInGrid){
                    // 本物种暂无头鱼(换届竞争帧): 自选航点巡游, 不站桩.
                    bool haveWpL = p.extra3.x < -1.5;
                    // 事件航点区段编码-(cell+1+262144), 同单鱼S分支
                    bool isEvtWpL = haveWpL && p.extra3.x < -262144.5;
                    int ipL = haveWpL ? int(-p.extra3.x - 1.0 + 0.5) : 0;
                    int cellL = ipL - (ipL / 262144) * 262144;
                     bool cellWpL = haveWpL && cellL >= 0 && cellL < 262144;
                     float3 wpL = cellWpL ? wpExact(cellL, p.extra.x) : pos;   // #10478
                    float reachRL = max(length(vel) * 0.6, 30.0 * pxS);
                    if(isEvtWpL) reachRL = min(reachRL, 60.0 * pxS);
                    // 事件航点接管: 新事件或航点方向与逃离向不符(同S)
                    bool evtReL = (evtW && !isEvtWpL);
                    if(evtW && isEvtWpL && cellWpL && length(wpL - pos) > 1.0
                       && length(dirWpW) > 0.5
                       && dot(normalize(wpL - pos), normalize(dirWpW)) < 0.3)
                        evtReL = true;
                     // 声浪重决策门(事件驱动, 同S/H): 声浪航点标记 extra3.y=-1
                     // 声浪航点腿(同S/H 三类): 持有期重决策保持本腿方向 / 新事件(事件驱动门) / 出口头前直行
                     bool holdWpL = (p.extra2.w < -0.5 && -p.extra2.w > time);
                     bool sndWpL = (p.extra3.y < -0.5);
                     bool sndKeepL = sndWpL && holdWpL;
                     bool sndNewL = soundEvtW && !sndKeepL;
                     bool sndExitL = sndWpL && !holdWpL && !soundEvtW && !evtW;
                     bool sndLegL = sndKeepL || sndNewL;
                     bool sndReL = sndNewL && cellWpL && length(wpL - pos) > 1.0
                                   && length(dirWpW) > 0.5;
                     float3 dirPickL = sndExitL ? float3(-sin(yawVel), cos(yawVel), 0.0)
                                      : (sndKeepL && length(wpL - pos) > 1.0)
                                        ? normalize(wpL - pos) : dirWpW;
                     // 转向侧(同S/H): 新事件=航点方向相对速度; 重决策=标记编码
                     float sndSideL = sndWpL ? ((p.extra3.y <= -1.25) ? -1.0 : 1.0)
                                      : sndSideOf(vel, dirPickL);
                     // 存储航点水值复检(#2079, 同S分支; #2225 wmOn6旁路)
                     bool wpBadW_L = (wmOn6 && cellWpL
                                      && !evtW
                                      && waterAt3P(wpL, fishViewCe,
                                                   fishViewSe) < 0.85);
                       // #2212 idle/慢游航段=持有期满即重决策(同S/H)
                      bool restLegL = (p.extra3.y > 3.5 && p.extra3.y < 5.5);
                      // #2225 存量idle腿作废(游速≥1, 同S分支)
                      bool idleInvL = (noIdle6 && p.extra3.y > 3.5
                                       && p.extra3.y < 4.5);
                      if(!cellWpL || evtReL || sndReL || wpBadW_L || idleInvL
                         || ((restLegL || length(wpL - pos) < reachRL)
                             && (!holdWpL || sndWpL))){
                         int3 ccL = bioCellXYZ(myCellBg);
                         float saltL = frac(sin((float(idx + 1u) * 17.13
                                                  + time * 1.7321) * 43758.5453))
                                       * 977.0 + seed * 78.233;
                         // #2212 自巡游航段节律掷骰(群游概率表, 同H —
                         // 换届竞争帧自巡游与整群节律一致)
                         // #10475 idle出口约束(同S/H/J2)。
                           // #12176低速出口约束+死锁解锁+escape豁免(同S)
                           bool fromIdleL = (restLegL && p.extra3.y < 4.5)
                                 || (!fleeAll6 && !evtW
                                     && !(restLegL && p.extra3.y > 4.4)
                                     && dot(vel.xy, vel.xy)
                                        < (20.0 * pxS) * (20.0 * pxS));
                           // #12342 出生首决策强制巡航(同S/H分支)
                           bool firstWpL = !haveWpL;
                           int restL = 0;
                             if(restGate6 && !evtW && !sndLegL && !sndExitL && !firstWpL){
                               // #12181 慢游期满必巡航(单向链, 同S)
                               if(restLegL && p.extra3.y > 4.4){
                                   restL = 0;
                               } else {
                                float diceL = frac(sin(seed * 173.7 + time * 91.7
                                                       + saltL * 0.618)
                                                   * 43758.5453);
                               // #2225 游速≥1不进idle(同S分支)
                               if(diceL < 0.10 && !noIdle6) restL = 4;
                               else if(diceL < 0.40) restL = 5;
                               else if(fromIdleL) restL = 5;
                               }
                             } else if(!evtW && !sndLegL && !sndExitL && fromIdleL && !firstWpL){
                                // #12170/#12176 idle出口约束覆盖掷骰跳过
                                // 路径(同S分支)
                                restL = 5;
                            }
                          float spdWpL = paceSp;
                          if(restL == 4) spdWpL = 1.0;
                          else if(restL == 5) spdWpL = baseNow * 1.75;
                          else if(paceSp < 1.0) spdWpL = baseNow * 3.0;
                          // #10475/#10478 航点构造(同S/H/J2)。
                            int pickL;
                            float3 wpExL = pos;   // #10478 意图精确点
                            // #12342 首决策不走自身格(同S/H分支)
                             if((restL == 4 || (fromIdleL && !sndLegL)) && !firstWpL){
                                pickL = int(bioCellIndex(clamp(ccL,
                                         int3(1, 1, 1),
                                         int3(bioDim()) - int3(2, 2, 2))));
                            } else {
                                // 声浪航点(新事件/持有期重决策): 零偏转+扇区搜索, 航程1秒群速;
                                // 声浪腿出口直行: 头前零偏转+常规航段时长(durOv=-2-侧码)
                                pickL = bioStepWp(ccL, dirPickL, saltL, pos, boundsCnF, boundsExtF,
                                                   diskWp, evtW ? escSpdF
                                                                : (sndLegL ? spdWpL : 0.0),
                                                   evtW ? evtDurW
                                                        : (sndLegL ? sndDurOf(sndSideL, false)
                                                                   : (sndExitL ? sndDurOf(sndSideL, true) : 0.0)),
                                                   mouseWpP, inflR_W, spdWpL,
                                                   fishViewCe, fishViewSe, wmOn6,
                                                   wpExL);
                            }
                         // -1=无合规航点, 保持旧航点(同S)
                         if(pickL >= 0){
                             // 常规航点避驱离圈(无头鱼自巡游同避)
                             pickL = wpAvoidMouse(pickL, fishMouseAttract,
                                                  fishViewCe, fishViewSe, pxS);
                              // #2212 idle/慢游航点深度钳: 深度变化≤1格
                              if(restL > 0)
                                  pickL = wpClampDz1(pickL, ccL,
                                                     fishViewCe, fishViewSe, wmOn6);
                             // 事件区段编码(逃离语义标记, 同S/H/J2)
                             p.extra3.x = evtW ? -(float(pickL) + 262145.0)
                                               : -(float(pickL) + 1.0);
                               // #2212 航段节律状态(同S/H/J2)
                               // #10478 原方向慢游=4.5编码(同S/H/J2); 声浪航点=-1 标记
                               p.extra3.y = evtW ? 0.0
                                         : (sndLegL ? sndMarkOf(sndSideL)
                                         : ((restL == 5 && fromIdleL) ? 4.5
                                                                      : float(restL)));
                                // 持有期时间戳(同S/H/J2; idle 2.2~5.4s/
                                // 慢游3.0~6.0s, 新声浪航点0.9s/持有期重决策沿用原截止,
                                // #2212 时长哈希避开salt大幅值sin)
                                p.extra2.w = evtW ? 0.0
                                         : (sndNewL) ? -(time + 0.9)
                                         : (sndKeepL) ? p.extra2.w
                                         : (restL == 4)
                                          ? -(time + 2.2 + frac(seed * 2.17
                                                              + time * 3.71) * 3.2)
                                      : (restL == 5)
                                        ? -(time + 3.0 + frac(seed * 2.17
                                                            + time * 3.71) * 3.0)
                                        : -(time + 1.3 + frac(saltL * 2.13) * 0.9);
                              cellL = pickL;
                              cellWpL = true;
                               // #10478/#10488 意图点编码(最终格内xyz偏移)
                               {
                                   float3 gszExL = bioGridStep();
                                   p.extra.x = wpEncOff((wpExL - bioCellCenter(pickL))
                                                        / gszExL);
                               }
                              wpL = wpExL;
                         }
                     }
                    if(cellWpL){
                        // 持有期内已到达(非idle/慢游腿): 目标=头前方保持航向滑行,
                        // 不朝身后航点掉头(同S分支); 声浪航点=沿航段方向前探(短程航点
                        // 落在到达半径内时头前幻影=转向前旧航向=不转)
                        bool holdAL = (p.extra2.w < -0.5 && -p.extra2.w > time);
                        bool restLegAL = (p.extra3.y > 3.5 && p.extra3.y < 5.5);
                        float3 hdAL = (sndWpL && length(wpL - pos) > 1.0)
                                    ? normalize(wpL - pos)
                                    : float3(-sin(yawVel), cos(yawVel), 0.0);
                        goalP = (holdAL && !restLegAL && length(wpL - pos) < reachRL)
                                ? pos + hdAL * reachRL
                                : wpL;
                        haveGoal = true;
                    }
                }
