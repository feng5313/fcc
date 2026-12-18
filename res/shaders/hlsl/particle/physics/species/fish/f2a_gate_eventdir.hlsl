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
        // 声浪行为 (#3500 风主#17025/17035/17037/17042): 节律脉冲/超重低音驱散 = 事件刺激 →
        // 触发**航点决策**(鱼行为驱动, 不直接改速度/方向); 惊逃档×标准事件航程(1~3s,
        // 每拍至多一次决策=平滑转向冲刺, 不颤抖); 方向=每鱼随机转向(惊群散乱)/
        // 驱散期声浪力度方向。作用域(#17042): 仅 未入群鱼(单鱼S分支/无头自巡游L分支)
        // 与 头鱼(H分支) 并入各自事件, 已入群成员(M分支/J2链)不响应=随头鱼整体转向。
        // 不并入 fleeAll6: 逃离体态(ω地板/摆尾弯曲)随节拍通断会颤抖
        float3 sndAF = soundBehaviorAmp(int(p.extra.y), type);
        bool soundEvtW = sndAF.z > 0.0 && (sndAF.x > 0.35 || sndAF.y > 0.35);
        bool mouseEvtW = (fishSteerW > 0.001 && fishSteerOrbit < 1.5);
        // 统一逃离模式: 鼠标驱离(attract<0)/点击散开/大鱼威胁 — 同一惊吓
        // 语义(f4转向激励/ω豁免/EMA贴齐/越域豁免, f5摆尾/弯曲消费)
        bool fleeAll6 = mouseEvtW || bioThreatD < 1e8;
        // 夺食激活(优先级门后) — 方向变化唯一源=下方航点状态机
        bool attOn = (fishSteerW > 0.001 && fishSteerOrbit > 1.5
                      && fishModeF != 3);
        // 航点决策=目标驱动(目标=航点, 到达后重决策) — 3~6s
        // 时间窗口/航向锁定(cruiseLock/cruiseYaw/extra2.w俯仰槽)全部删除;
        // 转向由seek朝航点自然产生, 无窗口换向跳变。
        // 事件(驱离/逃离/躲避/捕食) → 事件驱动的**新航点决策**
        // (最高速度挡位×固定2秒, 方向=远离鼠标/威胁)。
        // 吸引不走事件航点/不走连续场偏转 — 夺食转向
        // 由四阶段航点状态机(attractWpCell)唯一承载: 连续场(穿掠-回转)的
        // 期望方向为**航向相对**(dT=鼠标+航向ĥ旋转偏转), 转向→航向旋转→目标
        // 跟随旋转=正反馈闭环, ×交互刚度10/C-start 32rad/s = 原地自旋
        // (俯视Δ=0全在可视平面最明显); 状态机航点全部世界锚定(鼠标投影点/
        // 前方快照/鼠标侧方切向点), 与鱼航向零耦合=无反馈回路。
        // evtW 不含声浪(#17042): 成员M分支/J2链消费此值不得响应声浪;
        // 声浪由 S分支(f2b)/L分支(f2f)/头鱼(f2e evtH) 各自并入
        bool evtW = mouseEvtW || (bioThreatD < 1e8);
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
        if(evtW || soundEvtW){  // 时长对声浪事件同样就绪(供S/L分支与头鱼H分支消费)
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
            // 纯声浪事件=短程冲刺0.5s(节律短加速; 航点在下一拍前到达释放evtRe锁存→每拍可再决策,
            // 不并入fleeAll6故无颤抖); 鼠标/威胁事件保持原1~3s
            evtDurW = (soundEvtW && !evtW) ? 0.5 : clamp(needPx / max(escSpdF, 1.0), 1.0, 3.0);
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
        } else if(soundEvtW){
            // 声浪惊逃方向: 以基准航向(dirWpW=速度向/慢速头朝向)为基准每鱼随机水平
            // 转向(惊群散乱); 驱散期偏向声浪力度方向(俯仰由下方pitEvtW统一施加)
            dirWpW = soundTurnDir(normalize(dirWpW + float3(1e-6, 0.0, 1e-6)), seed, 1.1, 0.0, floor(time * 2.0));
            float3 disSF = soundForceDirP();
            if(sndAF.y > 0.0 && dot(disSF, disSF) > 0.5){
                dirWpW = normalize(lerp(dirWpW, disSF, min(sndAF.y * 1.5, 1.0)));
            }
        }
        if((evtW || soundEvtW) && length(dirWpW) > 0.5){
            float3 upEw = (abs(dirWpW.z) < 0.9) ? float3(0.0, 0.0, 1.0)
                                                : float3(0.0, 1.0, 0.0);
            float3 axEw = normalize(cross(dirWpW, upEw));
            dirWpW = normalize(dirWpW * cos(pitEvtW)
                               + cross(axEw, dirWpW) * sin(pitEvtW));
        }
