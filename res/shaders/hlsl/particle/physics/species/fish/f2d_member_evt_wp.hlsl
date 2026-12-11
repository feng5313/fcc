// ============================================================================
// [cs_physics·species/fish/f2d_member_evt_wp.hlsl] 成员稳定散布偏移(seed哈希格级)/成员逃离事件航点(M分支: 一次事件一次决策/事件接管/水值复检/意图点编码)
// (f2_waypoint_school.hlsl行为域拆分#3343纯搬运; 源DX11译自 glsl/particle/physics/species/fish/f2_waypoint_school.glsl)
// 管线位置: main()体
// ============================================================================
                // 成员稳定散布偏移(seed哈希, 格级, ±3格xy/±2格z):
                // 成员目标=头鱼航点+偏移 — 全员同点收敛=到达格满claim
                // 逐帧回退冻结(#9328原地不动); 目标由头鱼航点决策唯一
                // 派生(非逐帧场, 铁律#9305), 偏移跨帧恒定无抖动
                // #2100 3×3 zone(半径~334px)下offJ±3格(±90px)群不跨区合并。
                float3 gszJ = bioGridStep();
                float3 offJ = float3((frac(seed * 7.13) - 0.5) * 6.0,
                                     (frac(seed * 3.71) - 0.5) * 6.0,
                                     (frac(seed * 11.37) - 0.5) * 4.0)
                           * float3(gszJ.x, gszJ.y, gszJ.z);
                float3 goalP = pos;
                bool haveGoal = false;
                // === 成员逃离事件航点(一次事件一次决策, 铁律#9305) ===
                // evtW激活或持有事件航点时, 成员目标=自己的事件航点
                // (决策/验证/60px真到达/事件编码同单鱼S分支语义), 持有
                // 期间短路整个跟随链(不拷贝头鱼航点)。旧逐帧fleeGoalShape
                // 目标在墙角±45°候选精确平手(实测两出口均109px)时argmax
                // 逐帧翻转=帧率级目标交替=逃离抖动根源; 存储航点一次决策
                // +粘滞根治。到达且信号已失→重决策常规航点→恢复跟随头鱼。
                if(!amHead && !attOn
                   && (evtW || p.extra3.x < -262144.5)){
                    bool haveWpM = p.extra3.x < -1.5;
                    bool isEvtWpM = haveWpM && p.extra3.x < -262144.5;
                    int ipM = haveWpM ? int(-p.extra3.x - 1.0 + 0.5) : 0;
                    int cellM = ipM - (ipM / 262144) * 262144;
                    bool cellWpM = haveWpM && cellM >= 0 && cellM < 262144;
                    float3 wpM = cellWpM ? wpExact(cellM, p.extra.x) : pos;
                    float reachRM = max(length(vel) * 0.6, 30.0 * pxS);
                    if(isEvtWpM) reachRM = min(reachRM, 60.0 * pxS);
                    // 事件航点接管: 新事件或航点方向与逃离向不符(同S)
                    bool evtReM = (evtW && !isEvtWpM);
                    if(evtW && isEvtWpM && cellWpM && length(wpM - pos) > 1.0
                       && length(dirWpW) > 0.5
                       && dot(normalize(wpM - pos), normalize(dirWpW)) < 0.3)
                        evtReM = true;
                    // 存储航点水值复检(#2079, 同S分支; #2225 wmOn6旁路)
                    bool wpBadW_M = (wmOn6 && cellWpM
                                     && !evtW
                                     && waterAt3P(wpM, fishViewCe,
                                                  fishViewSe) < 0.85);
                    if(!cellWpM || !isEvtWpM
                       || length(wpM - pos) < reachRM || evtReM
                       || wpBadW_M
                       || (!bioInGrid && cellWpM)){
                        int3 ccM = bioCellXYZ(myCellBg);
                        float saltM = frac(sin((float(idx + 1u) * 17.13
                                                 + time * 1.7321) * 43758.5453))
                                      * 977.0 + seed * 78.233;
                        float3 wpExM = pos;   // #10478 意图精确点
                        int pickM = bioStepWp(ccM, dirWpW, saltM, pos, boundsCnF,
                                              boundsExtF, diskWp,
                                              evtW ? escSpdF : 0.0,
                                              evtW ? evtDurW : 0.0,
                                              mouseWpP, inflR_W, paceSp,
                                              fishViewCe, fishViewSe, wmOn6,
                                              wpExM);
                        // -1=无合规航点, 保持旧航点(同S)
                        if(pickM >= 0){
                            pickM = wpAvoidMouse(pickM, fishMouseAttract,
                                                  fishViewCe, fishViewSe, pxS);
                            p.extra3.x = evtW ? -(float(pickM) + 262145.0)
                                              : -(float(pickM) + 1.0);
                            // #2212 成员自持航点=脱离整群节律, 清休游态
                            // (事件/追赶期全速; 归队后重新拷贝头鱼状态)
                            p.extra3.y = 0.0;
                            // 持有期时间戳(同S/H; 事件清0)
                            p.extra2.w = evtW ? 0.0
                                     : -(time + 1.3 + frac(saltM * 2.13) * 0.9);
                            cellM = pickM;
                            cellWpM = true;
                            isEvtWpM = evtW;
                            // #10478/#10488 意图点编码(最终格内xyz偏移)
                            {
                                float3 gszExM = bioGridStep();
                                p.extra.x = wpEncOff((wpExM - bioCellCenter(pickM))
                                                     / gszExM);
                            }
                            wpM = wpExM;
                        }
                    }
                    if(cellWpM && isEvtWpM){
                        goalP = wpM;      // 目标=自己的事件航点(存储, 粘滞)
                        haveGoal = true;
                        schoolJoin = true;
                    }
                }
