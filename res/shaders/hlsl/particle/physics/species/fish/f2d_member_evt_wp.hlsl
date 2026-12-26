// extra2.w：负值为航段截止时间，零为待决策，正值为夺食阶段起点。
        float3 goalP = pos;
        bool haveGoal = false;
        bool newLegF = false;
        bool haveWpF = p.extra3.x < -1.5;
        bool eventLegF = p.extra3.x < -262144.5;
        int cellF = haveWpF ? int(-p.extra3.x - 1.0) % 262144 : 0;
        float3 savedWpF = haveWpF ? wpExact(cellF, p.extra.x) : pos;
        float3 swimOriginF = posBegF - velStep * dt;
        float reachF = max(1.0, pxS);
        // 悬停和恢复直游存的是起点，不是待抵达的目标。
        bool timedRestF = restOn6 && legState6 <= 4.5;
        bool arrivedF = haveWpF && !timedRestF && p.extra2.w <= 0.0
                     && (p.extra2.w == 0.0 || distance(swimOriginF, savedWpF) <= reachF);
        bool soundLegF = p.extra3.y >= 6.0 && p.extra3.y < 7.0;
        bool followF = schoolNavF && headOk && !amHead;
        schoolJoin = amHead || followF;
        schoolToHead = false;
        // 成员只沿用与头鱼同一截止时间的航段；头鱼换点后改跟新计划。
        bool samePlanF = false;
        bool leaderReadyF = false;
        if(followF && hid > 0u && hid <= uint(uMaxParticlesPhys)){
            Particle headPlanF = particles[hid - 1u];
            leaderReadyF = headPlanF.extra3.x < -1.5 && headPlanF.extra3.x >= -262144.5
                        && -headPlanF.extra2.w > time;
            samePlanF = leaderReadyF && abs(p.extra2.w - headPlanF.extra2.w) < 0.001;
        }
        // 头鱼到点后的空窗里，成员继续走完当前航段，不把目标改成原地。
        bool holdLegF = haveWpF && !arrivedF && -p.extra2.w > time
                     && (!followF || samePlanF || !leaderReadyF || eventLegF || soundLegF);
        if(holdLegF && !attOn && !newSoundF && (!evtW || eventLegF)){
            goalP = savedWpF;
            haveGoal = true;
        }
        if(!haveGoal && attOn && bioInGrid){
            float2 toMA = float2(uMouse.x - pos.x,
                                 uMouse.y - (pos.y * fishViewCe
                                             - pos.z * fishViewSe));
            float phA = clamp((p.extra3.y > 3.5 && p.extra3.y < 9.5)
                              ? 0.0 : p.extra3.y, 0.0, 3.0);
            float t0A = (p.extra2.w > 0.0 && p.extra2.w <= time + 1.0)
                      ? p.extra2.w : 0.0;
            float phN, t0N;
            float3 wpExA;
            int cellA = attractWpCell(pos, vel, savedWpF, haveWpF, toMA,
                                      fishViewCe, fishViewSe, fishO3,
                                      seed, time, max(length(vel) * 0.6, 30.0 * pxS), phA, t0A,
                                      phN, t0N, wpExA);
            p.extra3.y = phN; p.extra2.w = t0N;
            if(cellA >= 0){
                p.extra3.x = -(float(cellA) + 1.0);
                // #10478/#10488 夺食意图点编码(格内xyz偏移)
                float3 gszA = bioGridStep();
                p.extra.x = wpEncOff((wpExA - bioCellCenter(cellA))
                                     / gszA);
                savedWpF = wpExA;
                haveWpF = true;
            }
            goalP = savedWpF;
            haveGoal = haveWpF;
        }
        escRun6 = evtW || (eventLegF && haveGoal && !attOn);
        if(escRun6){
            schoolToHead = false;
            schoolJoin = isSchool;
        }
