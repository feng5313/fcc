            // 原地休息与起步直游不抽方向。其他航段先选点，再按最终格内坐标确定转向。
            int pickS;
            float3 wpExS = pos;
            if(restS == 4 || fromIdleS){
                pickS = int(bioCellIndex(clamp(ccS, int3(1,1,1), int3(bioDim()) - int3(2,2,2))));
            } else {
                float speedS = evtW ? escSpdF : (soundEvtW ? spdWpS : 0.0);
                float durS = evtW ? evtDurW : (soundEvtW ? -1.0 : 0.0);
                pickS = bioStepWp(ccS, dirWpW, saltS, pos, domCnW, domExtW,
                                  diskWp, speedS, durS, mouseWpP, inflR_W, spdWpS,
                                  fishViewCe, fishViewSe, wmOn6, wpExS);
                if(amHead && pickS >= 0){
                    float3 retryS;
                    pickS = wpAvoidSameSpecies(pickS, ccS, dirWpW, saltS, speedS, durS,
                                               bioSpecies, idx + 1u, pos, domCnW, domExtW, diskWp,
                                               mouseWpP, inflR_W, spdWpS, fishViewCe, fishViewSe,
                                               wmOn6, retryS);
                    if(retryS.x < 9e8) wpExS = retryS;
                }
                if(pickS >= 0 && !evtW){
                    pickS = wpAvoidMouse(pickS, fishMouseAttract, fishViewCe, fishViewSe, pxS);
                    if(restS == 5) pickS = wpClampDz1(pickS, ccS, fishViewCe, fishViewSe, wmOn6);
                }
            }
            if(pickS >= 0){
                p.extra3.x = -(float(pickS) + (evtW ? 262145.0 : 1.0));
                p.extra.x = wpEncOff((wpExS - bioCellCenter(pickS)) / bioGridStep());
                p.extra3.y = soundEvtW ? soundTagF : (fromIdleS && restS == 5 ? 4.5 : float(restS));
                p.extra2.w = -(time + (evtW ? evtDurW : FISH_LEG_SEC));
                goalP = wpExact(pickS, p.extra.x);
                haveGoal = true;
                newLegF = true;
            }
        }
        if(newLegF){
            legState6 = p.extra3.y;
            restOn6 = legState6 > 3.5 && legState6 < 5.5;
            float tierF = legState6 == 4.0 ? 0.0 : (restOn6 ? 1.5 : 3.0);
            paceSp = max(soundFloor6, baseNow * tierF * (isSchool ? 1.0 : wobSp));
        }
        targetF = goalP;
        if(isSchool && !attOn){
            float packMulF = 1.0;
            if(schoolShow){
                anchorF = boundsCnF;
            } else {
