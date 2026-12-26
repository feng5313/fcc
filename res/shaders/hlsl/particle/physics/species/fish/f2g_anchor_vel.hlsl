// ============================================================================
// [cs_physics·species/fish/f2g_anchor_vel.hlsl] 锚速解析(goalP→anchorF/anchorVelF)/追赶档1.5×schoolPace/群节律档锚速(idle停/慢游半速)/amHead速度锁巡游档 — schoolShow else块收口
// (f2_waypoint_school.hlsl行为域拆分#3343纯搬运; 源DX11译自 glsl/particle/physics/species/fish/f2_waypoint_school.glsl)
// 管线位置: main()体
// ============================================================================
                if(haveGoal){
                    // 目标=航点(逐帧seek朝航点自然转向; 无航向锁定)
                    float3 toG = goalP - pos;
                    float dG = length(toG);
                    float3 dirS = (dG > 1.0) ? (toG / dG) : vel;
                    float dlS = length(dirS);
                    // #2212 群节律档锚速: idle=0(锚停, vmin地板/追赶力按
                    // paceSp门豁免)/慢游=半速/巡航=schoolPace(#3543 活跃期≥soundFloor6)
                    float paceAnc6 = max(schoolPace, soundFloor6);
                    if(restOn6)
                        paceAnc6 = (legState6 < 4.5) ? 0.0 : schoolPace * 0.5;
                    anchorVelF = (dlS > 0.5) ? (dirS / dlS) * paceAnc6
                               : float3(0.0, 0.0, 0.0);
                    anchorF = goalP;
                } else {
                    anchorVelF = float3(0.0, 0.0, 0.0);
                    anchorF = pos;
                }
                // 成员按剩余时间和队形点距离配速，落后最多追到 1.5 倍群速。
                // 声浪航段保持群速，靠近队形点时不降到下限。
                if(followF && haveGoal && !restOn6 && p.extra2.w < 0.0){
                    float remainG = max(-p.extra2.w - time, dt);
                    float needG = distance(pos, goalP) / remainG;
                    if(soundLegF || soundEvtW)
                        paceSp = clamp(max(needG, schoolPace), schoolPace, schoolPace * 1.5);
                    else
                        paceSp = clamp(needG, schoolFloor, schoolPace * 1.5);
                }
                // 头鱼: 已入群, 不落群, 速度锁在巡游档.
                // schoolPace已统一(去wobSp)=头鱼恒群速, 不领跑脱群
                // (#3543 声浪活跃期头鱼速度≥RatioSL×体长, 全群随锚速同提)
                if(amHead){
                    schoolJoin = true;
                    schoolToHead = false;
                    paceSp = max(schoolPace, soundFloor6);
                    // #2212 头鱼节律档: 整群idle(0)/慢游(半速) — f1已按
                    // restOn6设档, 此处防止巡游锁覆盖
                    if(restOn6)
                        paceSp = (legState6 < 4.5) ? 0.0 : schoolPace * 0.5;
                }
            }
