// ============================================================================
// [cs_physics·species/fish/f2a_gate_eventdir.hlsl] 行为优先级门(逃离>夺食>捕食>群游)/统一逃离语义/刺激圈半径/事件航点距离与3D方向/事件俯仰
// (f2_waypoint_school.hlsl行为域拆分#3343纯搬运; 源DX11译自 glsl/particle/physics/species/fish/f2_waypoint_school.glsl)
// 管线位置: main()体
// ============================================================================
        // === 行为优先级 逃离 > 夺食 > 捕食 > 群游 ===
        // 威胁在场(bioThreatD有效, 躲避/逃离/驱离激活)时吸引语义让位 —
        // fishSteerW清零(仅orbit>1.5吸引分支; 鼠标驱离/点击散开不受影响,
        // 逃命方向不折中)。冷却期(逃离后10s不夺食, 下方extra2.x=time+10)
        // 的前置门在type6块首L2246(扫描前, 覆盖速度强化等早期消费者);
        // 本门覆盖扫描后全部消费者(航点决策/目标偏转/seek/模锁)。
        if(fishSteerW > 0.001 && fishSteerOrbit > 1.5 && bioThreatD < 1e8)
            fishSteerW = 0.0;
        // 统一逃离模式: 鼠标驱离(attract<0)/点击散开/大鱼威胁 — 同一惊吓
        // 语义(f4转向激励/ω豁免/EMA贴齐/越域豁免, f5摆尾/弯曲消费)
        bool fleeAll6 = (fishSteerW > 0.001 && fishSteerOrbit < 1.5)
                        || bioThreatD < 1e8;
        // 夺食激活(优先级门后) — 方向变化唯一源=下方航点状态机
        bool attOn = (fishSteerW > 0.001 && fishSteerOrbit > 1.5
                      && fishModeF != 3);
        bool evtW = fleeAll6;
        // 新节律或驱散立即打断巡游。同一事件的持续帧只加速，不重复选方向。
        float3 sndAF = soundEventAmp(int(p.extra.y), type);
        float sndPulseF = min(sndAF.x + sndAF.y, 1.0);
        bool soundEvtW = (sndPulseF > 0.01)
                         && !(fishSteerW > 0.001) && (bioThreatD >= 1e8) && !attOn;
        // 两个 16 位事件计数之和精确映射到 [6,7)，与休游、夺食相位分开。
        float soundTagF = 6.0 + (uSoundEvents.z + uSoundEvents.w) / 131072.0;
        bool newSoundF = soundEvtW && p.extra3.y != soundTagF;
        // 刺激圈半径: 鱼驱离=|attract|线性映射1~20格, 点击=20格(#2040)
        float imgW_W = uBoundsMax.x - uBoundsMin.x;
        float inflR_W = abs(fishMouseAttract) * imgW_W * 0.5
                      * ((fishMouseAttract < 0.0) ? 0.165 : 1.0)
                      * uMouseRadiusScale.x;
        {
            float gszW6 = max(bioGridStep().x, bioGridStep().y);
            if(fishMouseAttract < -0.001)
                inflR_W = lerp(gszW6, 20.0 * gszW6,
                              clamp(abs(fishMouseAttract), 0.0, 1.0));
            if(uMouse.w > 0.01)
                inflR_W = max(inflR_W, 20.0 * gszW6);
        }
        float2 toM_W = float2(uMouse.x - pos.x,
                              uMouse.y - (pos.y * fishViewCe
                                          - pos.z * fishViewSe));
        float2 mouseWpP = pos.xy + float2(toM_W.x, toM_W.y * fishViewCe);
        // 事件航点距离=逃离速度×1~2秒以外(#9336), 8格下限由bioStepWp承载
        float evtDurW = 2.0;
        if(evtW){
            float needPx = 60.0 * pxS;
            if(bioThreatD < 1e8){
                // 威胁: 逃出感知圈2倍(出圈后航点仍保持远距, 不贴边徘徊)
                needPx += max(max(3.0 * bioMyLen, 90.0 * pxS) * 2.0
                              - min(bioThreatD, 1e6),
                              max(3.0 * bioMyLen, 90.0 * pxS));
            } else {
                // 驱离/点击: 逃程∝驱离半径×2(出圈+缓冲)
                needPx += inflR_W * 2.0;
            }
            evtDurW = clamp(needPx / max(escSpdF, 1.0), 1.0, 3.0);
        }
        float3 dirWpW = vel;
        // #2580/#12150 低速航点决策基准=头朝向: 悬停/慢速残速方向=力
        // 噪声, 作基准=新航点随机方向=idle醒来随机转向; 头朝向(唯一
        // 方向权威, 限角速度跟随=稳定)作基准=idle醒来航点恒在头前方
        if(dot(vel.xy, vel.xy) < (20.0 * pxS) * (20.0 * pxS)){
            dirWpW = float3(-sin(yawVel), cos(yawVel), 0.0) * 32.0;
        }
        // 事件方向俯仰: 均匀[-60°,+60°]含0°, 平逃/潜逃同池上下对称
        // =无轴向偏好(#2044); seed跨帧稳定, z边缘带(顶58/底5格)朝内
        float pitEvtW = (frac(seed * 7.31) * 2.0 - 1.0) * 1.05;
        {
            float gzEw = bioGridStep().z;
            float zcEw = (pos.z - uBioGridMin.z) / max(gzEw, 1e-3);
            float zTopEw = bioDim().z - 6.0;   // 顶缘带(原64格58=91%同语义)
            if(zcEw > zTopEw) pitEvtW = min(pitEvtW, -0.25);
            else if(zcEw < 5.0) pitEvtW = max(pitEvtW, 0.25);
        }
        if(fishSteerW > 0.001 && fishSteerOrbit < 1.5){
            // 事件航点方向=3D背离向(视补偿链fishSteerDir2/Z, 与力级/目标
            // 偏转同源; 纯xy平面z=0会让鼠标驱离航点恒不向纵深逃);
            // fleeDirStable混入微量速度向=贴壁切向退化时定滑行侧。
            dirWpW = fleeDirStable(float3(fishSteerDir2, fishSteerDirZ), vel);
        } else if(bioThreatD < 1e8){
            dirWpW = -normalize(bioThreatDir + float3(1e-5, 1e-5, 1e-5));
        } else if(newSoundF){
            // 声浪事件方向: 全体鱼同一共享目标方向(CPU每事件相对上次方向±90°),
            // 转角=自身声浪档位×45°(UI 0.5→45°, 满档→90°, #3543); 大音量重低音
            // 驱散期 = 声浪力度方向; 声浪转向基准=头朝向
            dirWpW = soundTurnFrom(float3(-sin(yawVel), cos(yawVel), 0.0),
                                   int(p.extra.y), type);
            float3 fdSF = soundForceDir();
            if(sndAF.y > 0.01 && dot(fdSF, fdSF) > 0.5) dirWpW = fdSF;
            // 鱼为俯视 yaw 航向(xy 平面体轴推进, 深度 z 受边缘带/网格 z 域钳制):
            // 共享 3D 方向的深度 z 分量折算到 y(朝深处(−z)=屏幕 +y / 朝近处=−y),
            // 去掉 z 分量(带 z 的候选会出 z 网格域/落 rim → 全败兜底乱向)
            {
                float3 dS = dirWpW;
                float2 xyS = float2(dS.x, dS.y + ((dS.z < 0.0) ? abs(dS.z) : -abs(dS.z)));
                float lS = length(xyS);
                dirWpW = (lS > 1e-3) ? float3(xyS / lS, 0.0) : float3(0.0, 1.0, 0.0);
            }
        }
        if(evtW && length(dirWpW) > 0.5){
            float3 upEw = (abs(dirWpW.z) < 0.9) ? float3(0.0, 0.0, 1.0)
                                                : float3(0.0, 1.0, 0.0);
            float3 axEw = normalize(cross(dirWpW, upEw));
            dirWpW = normalize(dirWpW * cos(pitEvtW)
                               + cross(axEw, dirWpW) * sin(pitEvtW));
        }
