// ============================================================================
// [cs_physics·species/fish/f2e_head_wp.hlsl] 头鱼航点决策(H分支): 夺食四阶段状态机/事件航点接管/头鱼航段节律掷骰(整群节律)/zone子域钳制/6邻格同类避让延伸/持有期与意图点编码
// (f2_waypoint_school.hlsl行为域拆分#3343纯搬运; 源DX11译自 glsl/particle/physics/species/fish/f2_waypoint_school.glsl)
// 管线位置: main()体
// ============================================================================
                if(amHead){
                    // 头鱼航点决策 — 目标=航点, 到达后重新
                    // 决策; 事件(驱离/逃离) → 事件航点(最高速度挡位×2秒)
                    // 吸引=四阶段航点状态机(同单鱼, 方向唯一源=航点)
                    schoolJoin = true;
                    bool mouseEvtH = (fishSteerW > 0.001 && fishSteerOrbit < 1.5);
                    bool fleeEvtH = (bioThreatD < 1e8);
                    bool evtH = mouseEvtH || fleeEvtH;
                    // 头鱼声浪事件(节律/驱散): 航点重决策 — 成员随头鱼航点整体转向,
                    // 不各自响应(成员M分支/J2链不吃声浪事件)
                    float3 dirWpH = vel;
                    if(mouseEvtH){
                        // 事件航点方向=3D背离向(同单鱼dirWpW; 混速向
                        // 定贴壁滑行侧同款)
                        dirWpH = fleeDirStable(float3(fishSteerDir2, fishSteerDirZ), vel);
                    } else if(fleeEvtH){
                        dirWpH = -normalize(bioThreatDir + float3(1e-5, 1e-5, 1e-5));
                    } else if(soundEvtW){
                        // 声浪事件方向(同单鱼): 节律=相对当前移动方向平面转 90°×
                        // 声浪系数(0.5→45°), 转侧全体共享; 驱散期 = 声浪力度方向
                        float3 fdSH = soundForceDir();
                        dirWpH = (sndAF.y > 0.01 && dot(fdSH, fdSH) > 0.5)
                               ? fdSH : soundRhythmTurnDir(dirWpH, soundCoeffAmp(int(p.extra.y), type));
                    }
                     // 事件俯仰同dirWpW(均匀[-60°,+60°]含0°, 无轴向偏好)
                     if(evtH && length(dirWpH) > 0.5){
                         float3 upEh = (abs(dirWpH.z) < 0.9) ? float3(0.0, 0.0, 1.0)
                                                           : float3(0.0, 1.0, 0.0);
                         float3 axEh = normalize(cross(dirWpH, upEh));
                         dirWpH = normalize(dirWpH * cos(pitEvtW)
                                            + cross(axEh, dirWpH) * sin(pitEvtW));
                     }
                    bool haveWp = p.extra3.x < -1.5;
                    // 声浪航点标记(同S分支 extra3.y=-1; 幻影块/决策块共用)
                    bool sndWpH = (p.extra3.y < -0.5);
                    // 事件航点区段编码-(cell+1+262144), 同单鱼S分支
                    bool isEvtWpH = haveWp && p.extra3.x < -262144.5;
                    int ipH = haveWp ? int(-p.extra3.x - 1.0 + 0.5) : 0;
                    int cellH = ipH - (ipH / 262144) * 262144;
                     float3 headWp = pos;
                     bool cellWp = haveWp && cellH >= 0 && cellH < 262144;
                     if(cellWp)
                         headWp = wpExact(cellH, p.extra.x);  // #10478
                    float reachRH = max(length(vel) * 0.6, 30.0 * pxS);
                    if(isEvtWpH) reachRH = min(reachRH, 60.0 * pxS);
                    if(attOn){
                        // 夺食四阶段航点状态机(头鱼决策, 成员跟随)
                        float2 toMH = float2(uMouse.x - pos.x,
                                             uMouse.y - (pos.y * fishViewCe
                                                         - pos.z * fishViewSe));
                        float phH = clamp((p.extra3.y > 3.5 && p.extra3.y < 9.5)
                                          ? 0.0 : p.extra3.y, 0.0, 3.0);
                        float t0H = (p.extra2.w > 0.0 && p.extra2.w <= time + 1.0)
                                  ? p.extra2.w : 0.0;
                        float phN, t0N;
                        float3 wpExAh;
                        int cellAh = attractWpCell(pos, vel, headWp, cellWp, toMH,
                                                   fishViewCe, fishViewSe, fishO3,
                                                   seed, time, reachRH, phH, t0H,
                                                   phN, t0N, wpExAh);
                        p.extra3.y = phN; p.extra2.w = t0N;
                        if(cellAh >= 0){
                            p.extra3.x = -(float(cellAh) + 1.0);
                            // #10478/#10488 夺食意图点编码(格内xyz偏移)
                            float3 gszAh = bioGridStep();
                            p.extra.x = wpEncOff((wpExAh - bioCellCenter(cellAh))
                                                 / gszAh);
                            headWp = wpExAh;
                            cellWp = true;
                        }
                    } else {
                        // 事件航点接管: 新事件或航点方向与逃离向不符(同S)
                        bool evtReH = (evtH && !isEvtWpH);
                        if(evtH && isEvtWpH && cellWp
                           && length(headWp - pos) > 1.0
                           && length(dirWpH) > 0.5
                           && dot(normalize(headWp - pos), normalize(dirWpH)) < 0.3)
                            evtReH = true;
                          // 持有期(同S分支, 铁律#9497): 声浪航点0.9s(<事件冷却1s)
                          bool holdWpH = (p.extra2.w < -0.5 && -p.extra2.w > time);
                          // 声浪航点腿(同S分支三类): 持有期重决策保持本腿方向 / 新事件
                          // (事件驱动门) / 出口头前直行
                          bool sndKeepH = sndWpH && holdWpH;
                          bool sndNewH = soundEvtW && !sndKeepH;
                          bool sndExitH = sndWpH && !holdWpH && !soundEvtW && !evtH;
                          bool sndLegH = sndKeepH || sndNewH;
                          if(sndNewH && cellWp && length(headWp - pos) > 1.0
                             && length(dirWpH) > 0.5)
                             evtReH = true;
                          float3 dirPickH = sndExitH ? float3(-sin(yawVel), cos(yawVel), 0.0)
                                             : (sndKeepH && length(headWp - pos) > 1.0)
                                               ? normalize(headWp - pos) : dirWpH;
                          // 转向侧(同S): 新事件=航点方向相对速度; 重决策=标记编码
                          float sndSideH = sndWpH ? ((p.extra3.y <= -1.25) ? -1.0 : 1.0)
                                            : sndSideOf(vel, dirPickH);
                          // 存储航点水值复检(#2079, 同S分支; 头鱼航点被成员拷贝)
                          // #2225: wmOn6(全屏mode5=false)旁路。
                          bool wpBadW_H = (wmOn6 && cellWp
                                           && !evtH
                                           && waterAt3P(headWp, fishViewCe,
                                                        fishViewSe) < 0.85);
                           // #2079 最小持有期(同S分支, 铁律#9497): 头鱼节律
                           // 即全群节律(成员拷贝头鱼航点)。
                           // #2212 idle/慢游航段=持有期满即重决策(同S; 头鱼
                          // 节律即全群节律)
                          bool restLegH = (p.extra3.y > 3.5 && p.extra3.y < 5.5);
                          // #2225 存量idle腿作废(游速≥1, 同S分支)
                          bool idleInvH = (noIdle6 && p.extra3.y > 3.5
                                           && p.extra3.y < 4.5);
                           if(!cellWp || evtReH || wpBadW_H || idleInvH
                              || (!bioInGrid && isEvtWpH)
                             || ((restLegH || length(headWp - pos) < reachRH)
                                 && (!holdWpH || sndWpH))){
                             // 决策不设格内门(同S分支: 出格头鱼贴边格仍有效)
                             {
                                 int3 ccH = bioCellXYZ(myCellBg);
                                 float saltH = frac(sin((float(idx + 1u) * 17.13
                                                           + time * 1.7321) * 43758.5453))
                                                * 977.0 + seed * 78.23;
                                 // #2212 头鱼航段节律掷骰(整群节律决策点):
                                 // 群游概率表10%idle+30%慢游; 状态extra3.y
                                 // (4/5)随航点被成员拷贝=整群同档。
                                 // (哈希=捕食dice同款, 见S分支注)
                                 // #10475 idle出口约束(同S): 只允许idle续/
                                 // 原方向慢游。
                                   // #12176低速出口约束+死锁解锁+escape豁免(同S)
                                   bool fromIdleH = (restLegH && p.extra3.y < 4.5)
                                         || (!fleeAll6 && !evtH
                                             && !(restLegH && p.extra3.y > 4.4)
                                             && dot(vel.xy, vel.xy)
                                                < (20.0 * pxS) * (20.0 * pxS));
                                   // #12342 出生首决策强制巡航(同S分支;
                                   // 头鱼出生idle=整群出生即悬停)
                                   bool firstWpH = !haveWp;
                                   int restH = 0;
                                      if(restGate6 && !evtH && !sndLegH && !sndExitH && !firstWpH){
                                       // #12181 慢游期满必巡航(单向链, 同S)
                                       if(restLegH && p.extra3.y > 4.4){
                                           restH = 0;
                                       } else {
                                       float diceH = frac(sin(seed * 173.7
                                                              + time * 91.7
                                                              + saltH * 0.618)
                                                          * 43758.5453);
                                       // #2225 游速≥1不进idle(同S分支)
                                       if(diceH < 0.10 && !noIdle6) restH = 4;
                                       else if(diceH < 0.40) restH = 5;
                                       else if(fromIdleH) restH = 5;
                                       }
                                     } else if(!evtH && !sndLegH && !sndExitH && fromIdleH && !firstWpH){
                                        // #12170/#12176 idle出口约束覆盖掷骰
                                        // 跳过路径(同S分支)
                                        restH = 5;
                                    }
                                 // 航段参考速度(同S分支语义)
                                 float spdWpH = paceSp;
                                 if(restH == 4) spdWpH = 1.0;
                                 // #2212 群慢游1.75×base: 实测慢游超速~20%
                                 // (动量/槽位力), 腿时长=cruise×0.76→补偿对齐
                                 else if(restH == 5) spdWpH = baseNow * 1.75;
                                 else if(paceSp < 1.0) spdWpH = baseNow * 3.0;
                                 // #2100 群吸附zone: 头鱼常规航点域=本zone子域
                                 // (bioGrid xy 3×3宫格之一, z全深度带) — 群中心
                                 // 恒锚定zone内巡游=稳定多群分布; 事件逃离航点
                                 // 保持全域(逃离距离不受zone钳)。
                                 float3 zStepW = (uBioGridMax - uBioGridMin) / 3.0;
                                 int zIdxW = shSlot - (shSlot / 9) * 9;
                                 float3 zCnW = uBioGridMin
                                             + float3(float(zIdxW % 3) + 0.5,
                                                      float(zIdxW / 3) + 0.5, 0.5)
                                               * zStepW;
                                 float3 zExtW = float3(zStepW.x * 0.5, zStepW.y * 0.5,
                                                       (uBioGridMax.z - uBioGridMin.z) * 0.5);
                                  // 声浪事件同事件域: 全(bounds)域=90°转向不受zone子域钳制
                                  float3 domCnW = (evtH || soundEvtW) ? boundsCnF : zCnW;
                                  float3 domExtW = (evtH || soundEvtW) ? boundsExtF : zExtW;
                                   // #10475/#10478 航点构造(同S): idle与
                                   // 原方向慢游=自身格标记/其余=bioStepWp。
                                     int bestCell;
                                     float3 wpExH = pos;   // #10478 意图精确点
                                     // #12342 首决策不走自身格(同S分支)
                                      if((restH == 4 || (fromIdleH && !sndLegH)) && !firstWpH){
                                        bestCell = int(bioCellIndex(clamp(ccH,
                                                 int3(1, 1, 1),
                                                 int3(bioDim()) - int3(2, 2, 2))));
                                    } else {
                                        // 声浪事件航点: 零偏转(相对转向方向)+扇区搜索, 航程1秒群速;
                                        // 声浪腿出口直行: 头前零偏转+常规航段时长(durOv=-2-侧码)
                                        bestCell = bioStepWp(ccH, dirPickH, saltH, pos, domCnW, domExtW,
                                                                    diskWp, evtH ? escSpdF
                                                                                 : (sndLegH ? spdWpH : 0.0),
                                                                    evtH ? evtDurW
                                                                         : (sndLegH ? sndDurOf(sndSideH, false)
                                                                              : (sndExitH ? sndDurOf(sndSideH, true) : 0.0)),
                                                                    mouseWpP, inflR_W, spdWpH,
                                                                    fishViewCe, fishViewSe, wmOn6,
                                                                    wpExH);
                                    }
                                      // -1=无合规航点, 保持旧航点(同S)
                                      if(bestCell >= 0){
                                      // 航点6邻格有同类 → 向前延伸重决策
                                      // (#10475 idle原地豁免: 邻格同类必然
                                      // 存在, 避让会把原地推走)
                                      // 声浪事件航点延伸重抽仍走 sndZ(方向硬约束
                                      // 零偏转): 巡游模式重抽会±30°偏转 → 航点方向
                                      // 偏离共享转向方向 → dot<0.95 每帧重决策
                                       if(restH != 4){
                                           float3 wpExAvH;   // 哨兵1e9=未重决策
                                            bestCell = wpAvoidSameSpecies(bestCell, ccH, dirPickH, saltH,
                                                                       sndLegH ? spdWpH : (evtH ? escSpdF : 0.0),
                                                                       sndLegH ? sndDurOf(sndSideH, false)
                                                                              : (sndExitH ? sndDurOf(sndSideH, true) : (evtH ? evtDurW : 0.0)),
                                                                      bioSpecies, idx + 1u, pos, domCnW,
                                                                      domExtW, diskWp,
                                                                      mouseWpP, inflR_W, spdWpH,
                                                                      fishViewCe, fishViewSe, wmOn6,
                                                                      wpExAvH);
                                           if(wpExAvH.x < 9e8) wpExH = wpExAvH;
                                       }
                                  // 常规航点避驱离圈(避让同类延伸后兜底)
                                 if(!evtH)
                                     bestCell = wpAvoidMouse(bestCell, fishMouseAttract,
                                                             fishViewCe, fishViewSe, pxS);
                                  // #2212 idle/慢游航点深度钳: 深度变化≤1格
                                  if(restH > 0)
                                      bestCell = wpClampDz1(bestCell, ccH,
                                                            fishViewCe, fishViewSe, wmOn6);
                                 cellH = bestCell;
                                 // 事件区段编码: 逃离语义标记(成员拷贝传递全群)
                                 p.extra3.x = evtH ? -(float(bestCell) + 262145.0)
                                                   : -(float(bestCell) + 1.0);
                                   // #2212 头鱼航段节律状态(事件=全速, 清休游态;
                                   // 成员拷贝extra3.x时同步拷贝此状态);
                                   // #10478 原方向慢游=4.5编码(同S); 声浪航点=-1 标记
                                   p.extra3.y = evtH ? 0.0
                                             : (sndLegH ? sndMarkOf(sndSideH)
                                             : ((restH == 5 && fromIdleH) ? 4.5
                                                                          : float(restH)));
                                   // 持有期时间戳(同S分支; idle 2.2~5.4s/
                                   // 慢游3.0~6.0s, 新声浪航点0.9s/持有期重决策沿用原截止,
                                   // #2212 时长哈希避开salt大幅值sin)
                                   p.extra2.w = evtH ? 0.0
                                            : (sndNewH) ? -(time + 0.9)
                                            : (sndKeepH) ? p.extra2.w
                                            : (restH == 4)
                                             ? -(time + 2.2 + frac(seed * 2.17
                                                                   + time * 3.71) * 3.2)
                                         : (restH == 5)
                                           ? -(time + 3.0 + frac(seed * 2.17
                                                                 + time * 3.71) * 3.0)
                                            : -(time + 1.3 + frac(saltH * 2.13) * 0.9);
                                   // #10478/#10488 意图点编码(最终格内xyz
                                   // 偏移; idle/幻影腿消费端构造)
                                   {
                                       float3 gszExH = bioGridStep();
                                       p.extra.x = wpEncOff((wpExH - bioCellCenter(bestCell))
                                                            / gszExH);
                                   }
                                  headWp = wpExH;
                                  cellWp = true;
                                 }
                             }
                         }
                    }
                    if(cellWp){
                        // 持有期内已到达(非idle/慢游腿): 目标=头前方保持航向滑行,
                        // 不朝身后航点掉头(同S分支); 声浪航点=沿航段方向前探(短程航点
                        // 落在到达半径内时头前幻影=转向前旧航向=不转)
                        bool holdAH = (p.extra2.w < -0.5 && -p.extra2.w > time);
                        bool restLegAH = (p.extra3.y > 3.5 && p.extra3.y < 5.5);
                        float3 hdAH = (sndWpH && length(headWp - pos) > 1.0)
                                    ? normalize(headWp - pos)
                                    : float3(-sin(yawVel), cos(yawVel), 0.0);
                        goalP = (holdAH && !restLegAH && length(headWp - pos) < reachRH)
                                ? pos + hdAH * reachRH
                                : headWp;
                        haveGoal = true;
                    }
