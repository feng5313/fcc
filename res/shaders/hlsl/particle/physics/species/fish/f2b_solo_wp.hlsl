// 单鱼、头鱼、无头鱼和事件航段共用决策；常规到点或满三秒时重选。
        if(!haveGoal && uBioGrid.x > 0.5 && !schoolShow && !fishStatic && fishModeF != 3){
            int3 ccS = bioInGrid ? bioCellXYZ(myCellBg)
                     : clamp(int3(floor((pos - uBioGridMin) / bioGridStep())),
                             int3(1,1,1), int3(bioDim()) - int3(2,2,2));
            float saltS = frac(sin(seed * 17.13 + time * 1.7321) * 43758.5453) * 977.0;
            bool slowS = p.extra3.y >= 4.5 && p.extra3.y < 5.5;
            // 只有主动悬停才进入恢复直游。
            bool fromIdleS = haveWpF && p.extra3.y == 4.0 && !evtW && !soundEvtW;
            int restS = 0;
            if(restGate6 && haveWpF && !slowS && !evtW && !soundEvtW){
                float diceS = frac(sin(seed * 173.7 + time * 91.7 + saltS * 0.618) * 43758.5453);
                float idleOddsS = isSchool ? 0.10 : 0.30;
                if(!noIdle6 && diceS < idleOddsS) restS = 4;
                else if(diceS < idleOddsS + 0.30) restS = 5;
            }
            if(fromIdleS && restS != 4) restS = 5;
            float spdWpS = baseNow * (restS == 5 ? 1.5 : 3.0) * (isSchool ? 1.0 : wobSp);
            float3 domCnW = boundsCnF;
            float3 domExtW = boundsExtF;
            if(amHead && !evtW && !soundEvtW){
                float3 zStepW = (uBioGridMax - uBioGridMin) / 3.0;
                int zIdxW = shSlot - (shSlot / 9) * 9;
                float3 zCnW = uBioGridMin
                            + float3(float(zIdxW % 3) + 0.5,
                                     float(zIdxW / 3) + 0.5, 0.5)
                              * zStepW;
                float3 zExtW = float3(zStepW.x * 0.5, zStepW.y * 0.5,
                                      (uBioGridMax.z - uBioGridMin.z) * 0.5);
                domCnW = zCnW;
                domExtW = zExtW;
            }
