// school-plan: 成员接收头鱼航段。队形点只在接计划时计算一次，截止时间与头鱼相同。
        if(followF && !haveGoal && !evtW){
            Particle headF = particles[hid - 1u];
            bool headSoundF = headF.extra3.y >= 6.0 && headF.extra3.y < 7.0;
            bool headReadyF = headF.extra3.x < -1.5 && headF.extra3.x >= -262144.5
                           && -headF.extra2.w > time;
            // 声浪当帧头鱼可能尚未写出新航点，成员仍立刻按头鱼航向做同向收拢。
            bool soundJoinF = soundEvtW && (newSoundF || headSoundF || soundLegF);
            if(headReadyF || (newSoundF && soundJoinF)){
                float yawHF = headF.angVel.w + headF.extra3.z;
                if(abs(yawHF) > 3.14159265) yawHF -= sign(yawHF) * 6.2831853;
                float3 fwdHF = float3(-sin(yawHF), cos(yawHF), 0.0);
                float3 toWpF = schoolHeadWp - schoolHeadPos;
                float distWpF = length(toWpF);
                bool soundFreshF = soundJoinF && !headSoundF;
                if(headReadyF && !soundFreshF && distWpF > 1.0) fwdHF = toWpF / distWpF;
                if(soundFreshF){
                    float3 dirHF = soundTurnFrom(fwdHF, int(p.extra.y), type);
                    float3 fdHF = soundForceDir();
                    if(sndAF.y > 0.01 && dot(fdHF, fdHF) > 0.5) dirHF = fdHF;
                    float2 xyHF = float2(dirHF.x, dirHF.y + ((dirHF.z < 0.0) ? abs(dirHF.z) : -abs(dirHF.z)));
                    float lenHF = length(xyHF);
                    fwdHF = (lenHF > 1e-3) ? float3(xyHF / lenHF, 0.0) : float3(0.0, 1.0, 0.0);
                }
                float3 sideHF = float3(-fwdHF.y, fwdHF.x, 0.0);
                float gapF = max(spacing, bioMyLen);
                float remainF = (headReadyF && !soundFreshF) ? max(-headF.extra2.w - time, dt) : FISH_LEG_SEC;
                float3 anchorF2 = (headReadyF && !soundFreshF)
                                ? schoolHeadPos + fwdHF * min(distWpF, schoolPace * remainF)
                                : schoolHeadPos + fwdHF * schoolPace * 1.5;
                // 声浪队形点留在头鱼前方，避免成员游到近点后减速停住。
                if(soundJoinF && dot(anchorF2 - schoolHeadPos, fwdHF) < schoolPace * 1.2)
                    anchorF2 = schoolHeadPos + fwdHF * schoolPace * 1.5;
                float3 offF = fwdHF * ((frac(seed * 12.9898) - 0.5) * gapF * 2.2)
                            + sideHF * ((frac(seed * 78.233) * 2.0 - 1.0) * gapF * 1.6)
                            + float3(0.0, 0.0, (frac(seed * 4.1) - 0.5) * gapF * 0.45);
                float3 slotF = anchorF2 + offF;
                float3 pullF = (headReadyF && !soundFreshF) ? schoolHeadWp : anchorF2;
                // 先到队形点时，全员改用头鱼前方同一个续游锚点，不从各自位置散开。
                if(headReadyF && !soundFreshF && (arrivedF || distance(slotF, pos) <= max(reachF, gapF * 0.35)
                   || (haveWpF && distance(slotF, savedWpF) <= reachF)))
                    slotF = schoolHeadWp + fwdHF * max(schoolPace * remainF, gapF * 3.0) + offF;
                if(wmOn6){
                    [loop] for(int k = 0; k < 3 && waterAt3P(slotF, fishViewCe, fishViewSe) < 0.5; ++k)
                        slotF = lerp(slotF, pullF, 0.5);
                }
                float3 gszJ = bioGridStep();
                int3 cJ = clamp(int3(floor((slotF - uBioGridMin) / gszJ)),
                                int3(1,1,1), int3(bioDim()) - int3(2,2,2));
                int slotJ = int(bioCellIndex(cJ));
                float packedJ = wpEncOff((slotF - bioCellCenter(slotJ)) / gszJ);
                p.extra3.x = -(float(slotJ) + 1.0);
                p.extra.x = packedJ;
                float headStateJ = headF.extra3.y;
                bool restJ = restGate6 && headStateJ >= 4.0 && headStateJ <= 5.0;
                if(soundJoinF) p.extra3.y = headSoundF ? headStateJ : soundTagF;
                else p.extra3.y = restJ ? ((noIdle6 && headStateJ == 4.0) ? 5.0 : headStateJ) : 0.0;
                p.extra2.w = (headReadyF && !soundFreshF) ? headF.extra2.w : -(time + FISH_LEG_SEC);
                goalP = wpExact(slotJ, packedJ);
                haveGoal = true;
                newLegF = true;
            } else if(!amHead && haveWpF && headF.extra3.x >= -262144.5){
                // 头鱼尚未写出新航点时沿用本鱼已有航点，避免到点判定扫过当前位置。
                goalP = savedWpF;
                haveGoal = true;
            }
        }
