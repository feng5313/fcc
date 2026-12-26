// school-plan: 成员接收头鱼航段。队形点只在接计划时计算一次，截止时间与头鱼相同。
        if(followF && !haveGoal && !evtW && !soundEvtW){
            Particle headF = particles[hid - 1u];
            bool headReadyF = headF.extra3.x < -1.5 && headF.extra3.x >= -262144.5
                           && -headF.extra2.w > time;
            if(headReadyF){
                float yawHF = headF.angVel.w + headF.extra3.z;
                if(abs(yawHF) > 3.14159265) yawHF -= sign(yawHF) * 6.2831853;
                float3 fwdHF = float3(-sin(yawHF), cos(yawHF), 0.0);
                float3 toWpF = schoolHeadWp - schoolHeadPos;
                float distWpF = length(toWpF);
                if(distWpF > 1.0) fwdHF = toWpF / distWpF;
                float3 sideHF = float3(-fwdHF.y, fwdHF.x, 0.0);
                float gapF = max(spacing, bioMyLen);
                float remainF = max(-headF.extra2.w - time, dt);
                float3 anchorF2 = schoolHeadPos + fwdHF * min(distWpF, schoolPace * remainF);
                float3 offF = fwdHF * ((frac(seed * 12.9898) - 0.5) * gapF * 2.2)
                            + sideHF * ((frac(seed * 78.233) * 2.0 - 1.0) * gapF * 1.6)
                            + float3(0.0, 0.0, (frac(seed * 4.1) - 0.5) * gapF * 0.45);
                float3 slotF = anchorF2 + offF;
                // 先到队形点时，全员改用头鱼前方同一个续游锚点，不从各自位置散开。
                if(arrivedF || distance(slotF, pos) <= max(reachF, gapF * 0.35)
                   || (haveWpF && distance(slotF, savedWpF) <= reachF))
                    slotF = schoolHeadWp + fwdHF * max(schoolPace * remainF, gapF * 3.0) + offF;
                if(wmOn6){
                    [loop] for(int k = 0; k < 3 && waterAt3P(slotF, fishViewCe, fishViewSe) < 0.5; ++k)
                        slotF = lerp(slotF, schoolHeadWp, 0.5);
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
                p.extra3.y = restJ ? ((noIdle6 && headStateJ == 4.0) ? 5.0 : headStateJ) : 0.0;
                p.extra2.w = headF.extra2.w;
                goalP = wpExact(slotJ, packedJ);
                haveGoal = true;
                newLegF = true;
            } else if(!amHead && haveWpF && headF.extra3.x >= -262144.5){
                // 头鱼尚未写出新航点时沿用本鱼已有航点，避免到点判定扫过当前位置。
                goalP = savedWpF;
                haveGoal = true;
            }
        }
