// ============================================================================
// [cs_physics·species/fish/f2_waypoint_school.hlsl] 鱼群(type6)②: 行为优先级门/事件航点/单鱼航点决策/头鱼选举与解散/成员跟随/锚点鼠标导向/岸界让行/黄金收缩/编队槽位
// (DX11译自 glsl/particle/physics/species/fish/f2_waypoint_school.glsl)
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
        bool evtW = (fishSteerW > 0.001 && fishSteerOrbit < 1.5)
                    || (bioThreatD < 1e8);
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
        }
        if(evtW && length(dirWpW) > 0.5){
            float3 upEw = (abs(dirWpW.z) < 0.9) ? float3(0.0, 0.0, 1.0)
                                                : float3(0.0, 1.0, 0.0);
            float3 axEw = normalize(cross(dirWpW, upEw));
            dirWpW = normalize(dirWpW * cos(pitEvtW)
                               + cross(axEw, dirWpW) * sin(pitEvtW));
        }
        // 吸引(夺食)全过程群游鱼脱离群游 — 走单鱼路径:
        // 每鱼独立四阶段夺食航点状态机(冲鼠标→越过头→绕行→循环)+单鱼
        // arrive-seek速度节奏, 不跟头鱼/不占群档/无编队锚点; 吸引结束后
        // 自动恢复群游(头鱼槽不释放, 成员靠近头鱼即重新入群)。
        // 逃离统一流程(#9337): 驱离/点击/威胁同一条事件航点链(dirWpW/
        // evtDurW/dot重定向/60px到达/EVT编码), 成员M分支各自决策保持群结构
        if(!isSchool || attOn){
            // 航点决策 — 目标=航点本身(逐帧seek朝航点), 到达后
            // 重新决策; 无3~6s时间窗口、无航向锁定。转向由seek朝航点自然
            // 产生(航点=速度×3~6s距离的长航段, 换点即长程自然转向)。
            targetF = pos;
            // 出格鱼(!bioInGrid)同样消费已存储航点(航点=格内点, seek
            // 自然带回格内); 仅新决策需在格内(myCellBg有效)。
            if(uBioGrid.x > 0.5){
                bool haveWpS = p.extra3.x < -1.5;
                // 事件航点区段编码-(cell+1+262144): 逃离语义粘滞载体
                // (信号消失后仍持有, 到达才恢复; mod解码自动兼容两区段)
                bool isEvtWpS = haveWpS && p.extra3.x < -262144.5;
                int ipS = haveWpS ? int(-p.extra3.x - 1.0 + 0.5) : 0;
                int cellS = ipS - (ipS / 262144) * 262144;
                bool cellWpS = haveWpS && cellS >= 0 && cellS < 262144;
                float3 wpS = cellWpS ? wpExact(cellS, p.extra.x) : pos;
                // #10478 航点=格内精确3D坐标(extra.x偏移编码)
                // 到达判定: 距航点 < max(速度×0.6s, 30pxS) → 重新决策;
                // 事件航点真到达60px — 逃离速284时170px半径对200~300px
                // 截断航点=出发30px即伪到达≈10Hz重决策=逃离中摆动源
                float reachRS = max(length(vel) * 0.6, 30.0 * pxS);
                if(isEvtWpS) reachRS = min(reachRS, 60.0 * pxS);
                if(attOn && bioInGrid){
                    // 夺食四阶段航点状态机(冲鼠标→越过头→绕行→循环)
                    // — 目标/转向完全由航点决策承载, 零连续场直改方向
                    float2 toMA = float2(uMouse.x - pos.x,
                                         uMouse.y - (pos.y * fishViewCe
                                                     - pos.z * fishViewSe));
                    float phA = clamp((p.extra3.y > 3.5 && p.extra3.y < 9.5)
                                      ? 0.0 : p.extra3.y, 0.0, 3.0);
                    float t0A = (p.extra2.w > 0.0 && p.extra2.w <= time + 1.0)
                              ? p.extra2.w : 0.0;
                    float phN, t0N;
                    float3 wpExA;
                    int cellA = attractWpCell(pos, vel, wpS, cellWpS, toMA,
                                              fishViewCe, fishViewSe, fishO3,
                                              seed, time, reachRS, phA, t0A,
                                              phN, t0N, wpExA);
                    p.extra3.y = phN; p.extra2.w = t0N;
                    if(cellA >= 0){
                        p.extra3.x = -(float(cellA) + 1.0);
                        // #10478/#10488 夺食意图点编码(格内xyz偏移)
                        float3 gszA = bioGridStep();
                        p.extra.x = wpEncOff((wpExA - bioCellCenter(cellA))
                                             / gszA);
                        wpS = wpExA;
                        cellWpS = true;
                    }
                } else {
                    // 事件航点接管: 新事件(常规航点持有)或航点方向与当前
                    // 逃离向严重不符(dot<0.3 — 威胁点移动后旧航点失效,
                    // 允许±70°绕行); 寻路航点方向可背离威胁向, 不逐帧验证。
                    // dirWpW长度门0.5(非1.0): 威胁分支dirWpW=-normalize(...)
                    // 输出长度精确=1.0, 1.0>1.0恒false=威胁中鱼重定向死锁
                    // (实测EVT航点冻结2s+, DIAG-2060实证43条dot门永不评估)。
                    bool evtReS = (evtW && !isEvtWpS);
                    if(evtW && isEvtWpS && cellWpS && length(wpS - pos) > 1.0
                       && length(dirWpW) > 0.5
                       && dot(normalize(wpS - pos), normalize(dirWpW)) < 0.3)
                        evtReS = true;
                    // 决策不设格内门(出格鱼myCellBg=上帧贴边格仍有效,
                    // 寻路航点恒格内=自然带回; 旧门=到达无法重决策→追已
                    // 越过的航点=擦边掉头); 出格鱼强制重决策(事件航点
                    // 粘滞在域外无人回域 — 航点恒格内带回)
                    // 存储航点水值复检(#2079): 水外航点的seek被单向阀
                    // 截停=永不到达, 到达门控的刷新永不触发 — 非事件期
                    // 水值<0.85(与选点终检同阈)强制重决策。
                    // #2225: wmOn6(全屏mode5=false)旁路。
                    bool wpBadW_S = (wmOn6 && cellWpS
                                     && !evtW
                                     && waterAt3P(wpS, fishViewCe,
                                                  fishViewSe) < 0.85);
                    // #2079 常规航点最小持有期(铁律#9497): 到达触发的
                    // 重决策需持有≥1.3~2.2s — 小池航点收敛同格时防帧级
                    // 重决策(到达→当帧重决策同结果→再到达=钉死循环)。
                    // 事件接管/wpBad/出格/无航点豁免(安全优先于节律)。
                    // extra2.w负区编码-(到期time); 夺食相位机用正time零冲突。
                    bool holdWpS = (p.extra2.w < -0.5 && -p.extra2.w > time);
                    // #2212 idle/慢游航段: 持有期承载航段时长(idle鱼不位移
                    // 无到达, 慢游半速到达可超时) — 持有期满即重决策。
                    bool restLegS = (p.extra3.y > 3.5 && p.extra3.y < 5.5);
                    // #2225 存量idle腿作废(游速≥1): 强制重决策绕过持有期
                    // (防巡游档速度磨蹭邻格idle航点=绕点打磨)。
                    bool idleInvS = (noIdle6 && p.extra3.y > 3.5
                                     && p.extra3.y < 4.5);
                    if(!cellWpS || evtReS || wpBadW_S || idleInvS
                       || (!bioInGrid && cellWpS)
                       || ((restLegS || length(wpS - pos) < reachRS)
                           && !holdWpS)){
                        int3 ccS = bioCellXYZ(myCellBg);
                        float saltS = frac(sin((float(idx + 1u) * 17.13
                                                 + time * 1.7321) * 43758.5453))
                                      * 977.0 + seed * 78.233;
                        // #2212 航段节律掷骰(决策点): 非快速鱼静水非事件期
                        // — idle/慢游/巡游, 概率非群游30%/30%、群游10%/30%
                        // (此S分支=非群游或夺食期, attOn已豁免); 状态写
                        // extra3.y(4/5), 持续整个航段(f1消费)。
                        // ⚠哈希用捕食dice同款(seed*173.7+time*91.7, sin参数
                        // ~3e4精确区): saltS自身sin参数~3e8, GPU大幅值sin
                        // 精度塌缩=每鱼常数, 不可作逐决策随机源。
                        // #10475 idle出口约束: 当前腿idle时只允许idle续/
                        // 原方向慢游(巡航骰归慢游)。
                        // #12176低速出口约束+死锁解锁+escape豁免:
                        // 低速(<20pxS)悬停重决策出口=idle续/头前慢游, 但
                        // ①慢游4.5期满必放行巡航(慢游没起速→巡航强制加速
                        // 脱离, 否则低速→4.5→没起速→期满又低速锁→永久
                        // 循环=鱼群渐进卡死); ②evtW事件/威胁(fleeAll6)期间
                        // 不锁(驱离航点严禁被自身格覆盖=只摆尾不移动根因)
                        bool fromIdleS = (restLegS && p.extra3.y < 4.5)
                              || (!fleeAll6 && !evtW
                                  && !(restLegS && p.extra3.y > 4.4)
                                  && dot(vel.xy, vel.xy)
                                     < (20.0 * pxS) * (20.0 * pxS));
                         // #12342 出生首决策(从未持有航点, extra3.x出生
                         // 清零/槽位复用同置0): 强制巡航 — 掷骰30%/10%
                         // idle+30%慢游会让新鱼出生即悬停/磨蹭数秒(风主
                         // "新发射鱼状态诡异"); 节律自第二个航点(到达重
                         // 决策)起正常掷骰。
                         bool firstWpS = !haveWpS;
                         int restS = 0;
                         if(restGate6 && !evtW && !firstWpS){
                            // #12181 慢游期满必巡航(idle→慢游→巡航单向链):
                            // 慢速种慢游速度(1.5×baseNow≈20~30pxS)在低速锁
                            // 阈值20pxS附近(wobSp±30%个体差半数以下)→期满
                            // 掷骰60%又回idle/慢游=长期循环=鱼群渐进卡死
                            // (风主实例88%卡死铁证); 单向链=最长2个低周期
                            // (~11s)后必巡航游走, 鱼群恒有活性
                            if(restLegS && p.extra3.y > 4.4){
                                restS = 0;
                            } else {
                            float diceS = frac(sin(seed * 173.7 + time * 91.7
                                                   + saltS * 0.618)
                                               * 43758.5453);
                            float pIdlS = (!isSchool) ? 0.30 : 0.10;
                            // #2225 游速≥1不进idle: idle骰值落入慢游分支
                            if(diceS < pIdlS && !noIdle6) restS = 4;
                            else if(diceS < pIdlS + 0.30) restS = 5;
                            else if(fromIdleS) restS = 5;
                            }
                         } else if(!evtW && fromIdleS && !firstWpS){
                            // #12170/#12176 风主铁律: idle出口只能是idle续/
                            // 头前慢游, 无方向变化 — restGate6=false(威胁/
                            // 快速种/模式3等)掷骰被跳过时restS=0直达巡航=
                            // 任意方向大掉头(track20铁证: 167/213出口2s内
                            // 净转>20°, max180°全速掉头) — 掷骰外路径同样
                            // 兑现约束(restS=5→下方4.5编码=头前幻影直行);
                            // 真威胁升级fleeAll6时f3逃离目标接管(C-start
                            // 32rad/s豁免), evtW驱离通道豁免不变
                            restS = 5;
                        }
                        // 航段参考速度: idle退化距离(原地休游)/慢游半速×
                        // 3~6s/idle航段后恢复巡航按全速放置(防0速链式短航段)
                        float spdWpS = paceSp;
                        if(restS == 4) spdWpS = 1.0;
                        else if(restS == 5) spdWpS = baseNow * 1.5;
                        else if(paceSp < 1.0) spdWpS = baseNow * 3.0;
                        // #10475/#10478 航点构造: idle与原方向慢游=自身格
                        // (原地/方向标记, 消费端f4构造原地或头向前方幻影
                        // 目标 — 格量化会把短距方向吸附轴向格=轴向倾向+
                        // 跳变, 风主#10478); 其余=bioStepWp扇区搜索
                        // (wpExS=意图精确点)。
                         int pickS;
                         float3 wpExS = pos;
                         // #12342 首决策不走低速fromIdle自身格(出生低速非
                         // idle醒来, 航点=正常扇区搜索; 方向基准低速时已由
                         // 上方dirWpW头朝向门承载)
                         if((restS == 4 || fromIdleS) && !firstWpS){
                            pickS = int(bioCellIndex(clamp(ccS, int3(1, 1, 1),
                                     int3(bioDim()) - int3(2, 2, 2))));
                        } else {
                            pickS = bioStepWp(ccS, dirWpW, saltS, pos, boundsCnF, boundsExtF,
                                              diskWp, evtW ? escSpdF : 0.0, evtW ? evtDurW : 0.0,
                                              mouseWpP, inflR_W, spdWpS,
                                              fishViewCe, fishViewSe, wmOn6, wpExS);
                        }
                        // -1=无合规航点(极窄水域), 保持旧航点粘滞
                        if(pickS >= 0){
                            // 常规航点避驱离圈(防航点引群回圈边对冲)
                            pickS = wpAvoidMouse(pickS, fishMouseAttract,
                                                  fishViewCe, fishViewSe, pxS);
                            // #2212 idle/慢游航点深度钳: 深度变化≤1格
                            if(restS > 0)
                                pickS = wpClampDz1(pickS, ccS,
                                                   fishViewCe, fishViewSe, wmOn6);
                            // 事件区段编码: 逃离语义标记(夺食抑制/锚点豁免消费)
                            p.extra3.x = evtW ? -(float(pickS) + 262145.0)
                                              : -(float(pickS) + 1.0);
                            // #2212 航段节律状态(事件=全速语义, 清休游态);
                            // #10478 原方向慢游=4.5编码(f4消费端幻影直行)
                            p.extra3.y = evtW ? 0.0
                                      : ((restS == 5 && fromIdleS) ? 4.5
                                                                   : float(restS));
                            // 持有期时间戳: 常规1.3~2.2s; idle航段2.2~5.4s
                            // /慢游3.0~6.0s(三档腿时长近似=决策概率即时间
                            // 占比, 30/30/40); 事件清0(到达即恢复)
                            // (#2212 时长哈希避开saltS大幅值sin)
                            p.extra2.w = evtW ? 0.0
                                     : (restS == 4)
                                       ? -(time + 2.2 + frac(seed * 2.17
                                                             + time * 3.71) * 3.2)
                                   : (restS == 5)
                                     ? -(time + 3.0 + frac(seed * 2.17
                                                           + time * 3.71) * 3.0)
                                     : -(time + 1.3 + frac(saltS * 2.13) * 0.9);
                            // #10478/#10488 意图点编码(最终格内xyz偏移;
                            // idle/幻影腿消费端构造, extra.x编码pos偏移)
                            {
                                float3 gszExS = bioGridStep();
                                p.extra.x = wpEncOff((wpExS - bioCellCenter(pickS))
                                                     / gszExS);
                            }
                            cellS = pickS;
                            cellWpS = true;
                            wpS = wpExS;
                        }
                    }
                }
                if(cellWpS)
                    targetF = wpS;   // 目标=航点 → seek朝航点自然转向
            }
        } else {
            // === 群(飞鸟同构): 恒速行进锚点 + 锚速解析导数 + 编队槽位 ===
            // extra3.y=夺食相位槽(仅attractWpCell读写)
            // 群体整体恒速行进不原地停留 — 锚点椭圆恒速(|v|无零点无折返),
            // 成员速度匹配锚速(移动编队控制, 见seek块)
            // 群游间距类型物理标定, CPU强制windEnv.w=1.0, packMul恒1.0
            float packMulF = 1.0;
            // 行进锚点: — xz平面主椭圆
            // (y仅0.30·viewCos微波)会使屏幕上锚点=水平线段往返+编队沿x拉长=横线。
            // 用xy双频Lissajous游走(x主频+黄金比0.618非公度副频y, 路径永不重复,
            // 每群按flockSeed异相) + z独立慢波(深度穿越近大远小保留);
            // ω自适应=锚速峰值≈0.55×巡航 ≤ 成员cap(1.12×) → 永不掉队。
            // mask激活且域心在岸上(如mode0发射盒心在水面外)时,
            // Lissajous中心从域心钳到最近水点 — 用**最近水点场查询**(CPU
            // BFS预计算, 一次Load精确取深水点; 8向径向步进硬编码
            // 步数在窄水带45°射线会整体漏检+图尺寸/缩放即失效)。
            // 钳制结果逐帧恒定(场静态)=锚点域零跳变,
            // 并把椭圆xy半径对折(域被拉向水域后收缩游走范围, 减少越岸概率)。
            // 域心判定/场点=屏幕域(视投影): 场返回屏幕点逆映射回平面(保持域心z)
            float2 ancC11 = boundsCnF.xy;
            float rShr11 = 1.0;
            if(inWaterF
               && waterAt3P(float3(boundsCnF.xy, 0.0), fishViewCe, fishViewSe) < 0.5
               && waterFieldOk()){
                float2 fldC11 = waterFieldAt(
                    fishScrXY(float3(boundsCnF.xy, 0.0), fishViewCe, fishViewSe), true);
                ancC11 = float2(fldC11.x,
                                fishPlaneY(fldC11.y, 0.0, fishViewCe, fishViewSe));
                rShr11 = 0.5;
            }
            float RxF = max(boundsExtF.x * 0.55 * rShr11, 40.0*pxS);
            float RyF = max(boundsExtF.y * 0.55 * rShr11, 40.0*pxS);
            float RzF = max(boundsExtF.z * 0.60, 40.0*pxS);
            // 群的目标点. 方向=朝这个点, 由后面的 seek 去游. 侧视目标几乎在同一水深层.
            if(schoolShow){
                anchorF = boundsCnF;
                anchorVelF = float3(0.0, 0.0, 0.0);
            } else {
                // 头鱼: 同种且本届. 死了换. 活着也按物种固定的 3~10 秒换一条.
                // 每物种独立槽[88+slot]: 多种类同时各有头鱼, 互不干扰.
                float termLen = lerp(3.0, 10.0, frac(sin(float(bioSpecies) * 12.9898) * 43758.5453));
                uint termNow = uint(floor(time / termLen)) & 2047u;
                int shSlot = (bioSpecies <= 9)
                           ? int(bioSpecies)
                           : (bioSpecies >= 256 && bioSpecies <= 291
                              ? int(bioSpecies - 246) : -1);
                // #2100 海洋3D对齐: 物种槽×9空间zone(bioGrid xy 3×3, 按鱼
                // 当前位置) — 同物种多群分布全水域; zone=选举+锚定分区。
                // ⚠勿超3×3: 6×6实测GPU爆炸(fps6/CS 50ms+) — zone域<15格
                // 时bioStepWp航点搜索恒败=每帧全量重决策(头鱼轮流+邻格
                // 扫描风暴), 3×3(zone~48×29格)搜索域充足零慢帧(d1dd4实测)。
                if(shSlot >= 0){
                    float3 zg3 = clamp((pos - uBioGridMin)
                                       / max(uBioGridMax - uBioGridMin,
                                             float3(1e-4, 1e-4, 1e-4)),
                                       float3(0.0, 0.0, 0.0), float3(0.999, 0.999, 0.999));
                    shSlot = shSlot * 9 + int(zg3.y * 3.0) * 3
                           + int(zg3.x * 3.0);
                }
                bool headOk = false;
                bool amHead = false;
                uint hid = 0u;
                uint curH = 0u;   // 提升到块外(成员到达航点夺槽CAS消费; shSlot<0恒0不可达)
                if(shSlot >= 0){
                curH = counters[0].schoolHeads[shSlot];
                hid = curH & 0x1FFFFFu;
                uint termBits = curH >> 21;
                bool slotAlive = false;
                bool speciesOk = false;
                 if(hid > 0u && hid <= uint(uMaxParticlesPhys)){
                     Particle hq = particles[hid - 1u];
                     if(hq.velLife.w > 0.0){
                         slotAlive = true;
                         // #2100 zone失效: 头鱼游出槽zone(跨区巡游)→槽视
                         // 为stale→本zone留守成员重选新头鱼(群分裂); 头鱼
                         // 进入邻zone后按当前位置抢槽/入群=新群种子 —
                         // 群吸附zone, 遏制群合并富集(全图1巨群缺陷)。
                         float3 hzQ = clamp((hq.posSize.xyz - uBioGridMin)
                                          / max(uBioGridMax - uBioGridMin,
                                                float3(1e-4, 1e-4, 1e-4)),
                                          float3(0.0, 0.0, 0.0), float3(0.999, 0.999, 0.999));
                         if(int(hzQ.y * 3.0) * 3 + int(hzQ.x * 3.0)
                            != shSlot - (shSlot / 9) * 9){
                             slotAlive = false;
                         } else {
                         uint tpQ = uint(hq.typeColor.x + 0.5);
                         bool aliasQ = (uBehaviorAliasAt(min(tpQ, 63u)) != tpQ);
                         uint spQ = aliasQ ? (256u + uint(clamp(hq.angVel.z, 0.0, 255.0)))
                                          : uint(clamp(int(hq.angVel.z + 0.5), 0, 9));
                         speciesOk = (spQ == bioSpecies);
                          if(speciesOk && termBits == termNow){
                              headOk = true;
                              schoolHeadPos = hq.posSize.xyz;
                              schoolHeadVel = hq.velLife.xyz;
                              schoolHaveHead = true;
                              // #2212 头鱼航段休游态(idle/慢游)
                              schoolHeadRest = (hq.extra3.y > 3.5
                                                && hq.extra3.y < 5.5);
                          }
                         }
                     }
                 }
                bool expired = slotAlive && speciesOk && (termBits != termNow);
                bool stale = slotAlive && !speciesOk;   // 槽被异种占据: 无条件夺回
                if(!headOk && (!slotAlive || expired || stale)){
                    // 有同伴时旧头鱼不连任. 只剩自己才续任.
                    // 解散冷却期内禁止选举(3秒不组群); 到期槽仍空
                    // → 本门放行, 自然重建头鱼.
                    bool disbandCool = (counters[0].schoolDisband > 0u)
                                       && (uint(time) < counters[0].schoolDisband);
                    bool outgoing = (hid == idx + 1u);
                    if(!disbandCool && (!outgoing || bioNSame < 1)){
                        uint mine = (termNow << 21) | (idx + 1u);
                        uint casIgn;   // GL: atomicCompSwap(schoolHeads[shSlot], curH, mine)
                        InterlockedCompareExchange(counters[0].schoolHeads[shSlot], curH, mine, casIgn);
                    }
                    curH = counters[0].schoolHeads[shSlot];
                    hid = curH & 0x1FFFFFu;
                    if(hid > 0u && hid <= uint(uMaxParticlesPhys)){
                        if(hid == idx + 1u){
                            headOk = true;
                            schoolHeadPos = pos;
                            schoolHeadVel = vel;
                            schoolHaveHead = true;
                        } else {
                            Particle hq2 = particles[hid - 1u];
                            if(hq2.velLife.w > 0.0){
                                uint tpQ = uint(hq2.typeColor.x + 0.5);
                                bool aliasQ = (uBehaviorAliasAt(min(tpQ, 63u)) != tpQ);
                                uint spQ = aliasQ ? (256u + uint(clamp(hq2.angVel.z, 0.0, 255.0)))
                                                 : uint(clamp(int(hq2.angVel.z + 0.5), 0, 9));
                                if(spQ == bioSpecies){
                                    headOk = true;
                                    schoolHeadPos = hq2.posSize.xyz;
                                    schoolHeadVel = hq2.velLife.xyz;
                                    schoolHaveHead = true;
                                    // #2212 头鱼航段休游态(idle/慢游)
                                    schoolHeadRest = (hq2.extra3.y > 3.5
                                                      && hq2.extra3.y < 5.5);
                                }
                            }
                        }
                    }
                }
                // 头鱼速度低于脱群阈值(schoolFloor) → 解散鱼群
                // — 清头鱼槽(全员当帧转无头鱼分支: 自选航点+群游速度巡游)
                // +3秒组群冷却(schoolDisband=截止秒, 冷却期内选举禁止).
                // 全员同读槽头鱼速度→一致检测; CAS清槽多鱼并发仅首者胜
                // (余no-op无害). 头鱼受阻减速(满格/岸线)即失领航能力,
                // 解散各自疏散后3秒再重组.
                // #2212 头鱼休游航段(整群idle/慢游)速度低=节律不是受阻,
                // 解散检测豁免(否则群刚休下就被误解散)。
                if(headOk && length(schoolHeadVel) < schoolFloor
                   && !schoolHeadRest){
                    InterlockedMax(counters[0].schoolDisband, uint(time + 3.0));
                    uint casIgn2;   // GL: atomicCompSwap(schoolHeads[shSlot], curH, 0u)
                    InterlockedCompareExchange(counters[0].schoolHeads[shSlot], curH, 0u, casIgn2);
                    headOk = false;
                    schoolHaveHead = false;
                }
                // 镜像到块级(迁移块头鱼受阻解散CAS消费)
                disbandSlot = shSlot;
                disbandCurH = curH;
                } // shSlot >= 0
                amHead = headOk && (hid == idx + 1u);
                if(amHead) schoolAmHead = true;
                // 头鱼航点统一读取 — 任何原因脱群的鱼(落群/
                // 未入群)目标=头鱼航点而非头鱼当前位置(追移动靶永远追
                // 不上; 航点=群去向汇合点)。逃离/夺食/解散期除外:
                // attOn单鱼路径/evtW回归追头鱼位置(追赶群体语义)/
                // 解散冷却槽空headOk=false自然旁路。
                if(headOk && !amHead && !evtW && hid > 0u
                   && hid <= uint(uMaxParticlesPhys)){
                    Particle hqW = particles[hid - 1u];
                    if(hqW.extra3.x < -1.5){
                        int ipW = int(-hqW.extra3.x - 1.0 + 0.5);
                        int cellW = ipW - (ipW / 262144) * 262144;
                        if(cellW >= 0 && cellW < 262144)
                            schoolHeadWp = wpExact(cellW, hqW.extra.x);  // #10478
                    }
                }
                // 邻格同种已入群: 入群判定(仅计数; 成员航点统一=头鱼
                // 航点, 不做临近鱼航点/航点拷贝收集).
                int nJ = 0;
                if(bioInGrid && !amHead){
                    int3 ccJ = bioCellXYZ(myCellBg);
                    [loop] for(int dzJ = -1; dzJ <= 1; dzJ++)
                    [loop] for(int dyJ = -1; dyJ <= 1; dyJ++)
                    [loop] for(int dxJ = -1; dxJ <= 1; dxJ++){
                        int3 ncJ = ccJ + int3(dxJ, dyJ, dzJ);
                        if(any(ncJ < int3(0, 0, 0))
                           || any(ncJ >= int3(bioDim())))
                            continue;
                        uint ciJ = bioCellIndex(ncJ);
                        uint4 idsJ = bioCellIds(ciJ);
                        // (#3124) 逐位等价访存削减: 四槽全空→跳过bioCellInfo
                        // 4次读(infJ仅在id!=0槽被消费, L523/L524), 语义不变。
                        if(idsJ.x == 0u && idsJ.y == 0u &&
                           idsJ.z == 0u && idsJ.w == 0u) continue;
                        uint4 infJ = bioCellInfo(ciJ);
                        [loop] for(int sJ = 0; sJ < 4; sJ++){
                            uint idJ = idsJ[sJ];
                            if(idJ == 0u || idJ == idx + 1u) continue;
                            if(bioInfoSpecies(infJ[sJ]) != bioSpecies) continue;
                            bool jBit = bioInfoJoined(infJ[sJ]) || (headOk && idJ == hid);
                            if(!jBit) continue;
                            Particle qJ = particles[idJ - 1u];
                            if(qJ.velLife.w <= 0.0) continue;
                            nJ++;
                        }
                    }
                }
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
                if(amHead){
                    // 头鱼航点决策 — 目标=航点, 到达后重新
                    // 决策; 事件(驱离/逃离) → 事件航点(最高速度挡位×2秒)
                    // 吸引=四阶段航点状态机(同单鱼, 方向唯一源=航点)
                    schoolJoin = true;
                    bool mouseEvtH = (fishSteerW > 0.001 && fishSteerOrbit < 1.5);
                    bool fleeEvtH = (bioThreatD < 1e8);
                    bool evtH = mouseEvtH || fleeEvtH;
                    float3 dirWpH = vel;
                    if(mouseEvtH){
                        // 事件航点方向=3D背离向(同单鱼dirWpW; 混速向
                        // 定贴壁滑行侧同款)
                        dirWpH = fleeDirStable(float3(fishSteerDir2, fishSteerDirZ), vel);
                    } else if(fleeEvtH){
                        dirWpH = -normalize(bioThreatDir + float3(1e-5, 1e-5, 1e-5));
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
                         // 存储航点水值复检(#2079, 同S分支; 头鱼航点被成员拷贝)
                         // #2225: wmOn6(全屏mode5=false)旁路。
                         bool wpBadW_H = (wmOn6 && cellWp
                                          && !evtH
                                          && waterAt3P(headWp, fishViewCe,
                                                       fishViewSe) < 0.85);
                          // #2079 最小持有期(同S分支, 铁律#9497): 头鱼节律
                          // 即全群节律(成员拷贝头鱼航点)。
                          bool holdWpH = (p.extra2.w < -0.5 && -p.extra2.w > time);
                          // #2212 idle/慢游航段=持有期满即重决策(同S; 头鱼
                          // 节律即全群节律)
                          bool restLegH = (p.extra3.y > 3.5 && p.extra3.y < 5.5);
                          // #2225 存量idle腿作废(游速≥1, 同S分支)
                          bool idleInvH = (noIdle6 && p.extra3.y > 3.5
                                           && p.extra3.y < 4.5);
                          if(!cellWp || evtReH || wpBadW_H || idleInvH
                             || (!bioInGrid && cellWp)
                             || ((restLegH || length(headWp - pos) < reachRH)
                                 && !holdWpH)){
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
                                    if(restGate6 && !evtH && !firstWpH){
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
                                    } else if(!evtH && fromIdleH && !firstWpH){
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
                                 float3 domCnW = evtH ? boundsCnF : zCnW;
                                 float3 domExtW = evtH ? boundsExtF : zExtW;
                                   // #10475/#10478 航点构造(同S): idle与
                                   // 原方向慢游=自身格标记/其余=bioStepWp。
                                     int bestCell;
                                     float3 wpExH = pos;   // #10478 意图精确点
                                     // #12342 首决策不走自身格(同S分支)
                                     if((restH == 4 || fromIdleH) && !firstWpH){
                                        bestCell = int(bioCellIndex(clamp(ccH,
                                                 int3(1, 1, 1),
                                                 int3(bioDim()) - int3(2, 2, 2))));
                                    } else {
                                        bestCell = bioStepWp(ccH, dirWpH, saltH, pos, domCnW, domExtW,
                                                                  diskWp, evtH ? escSpdF : 0.0, evtH ? evtDurW : 0.0,
                                                                  mouseWpP, inflR_W, spdWpH,
                                                                  fishViewCe, fishViewSe, wmOn6,
                                                                  wpExH);
                                    }
                                      // -1=无合规航点, 保持旧航点(同S)
                                      if(bestCell >= 0){
                                     // 航点6邻格有同类 → 向前延伸重决策
                                     // (#10475 idle原地豁免: 邻格同类必然
                                     // 存在, 避让会把原地推走)
                                      if(restH != 4){
                                          float3 wpExAvH;   // 哨兵1e9=未重决策
                                          bestCell = wpAvoidSameSpecies(bestCell, ccH, dirWpH, saltH,
                                                                     evtH ? escSpdF : 0.0, evtH ? evtDurW : 0.0,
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
                                  // #10478 原方向慢游=4.5编码(同S)
                                  p.extra3.y = evtH ? 0.0
                                            : ((restH == 5 && fromIdleH) ? 4.5
                                                                         : float(restH));
                                  // 持有期时间戳(同S分支; idle 2.2~5.4s/
                                  // 慢游3.0~6.0s, #2212 时长哈希避开salt
                                  // 大幅值sin)
                                  p.extra2.w = evtH ? 0.0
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
                        goalP = headWp;
                        haveGoal = true;
                    }
                } else if(!haveGoal && headOk && length(vel) < schoolFloor
                          && paceSp > 1.0){
                    // 低于群游下限=落群: 不跟邻居, 加速追赶群去向。
                    // 目标=头鱼航点(非头鱼当前位置, 追移动
                    // 靶永远追不上; 航点=汇合点)。
                    // 自己被驱离 → 背离远点(驱离必须对
                    // 所有鱼生效, 头鱼位置可能在圈边=无效)。
                    // #2212 整群idle航段(paceSp=0)豁免: 悬停成员不误判
                    // 落群(追赶力会破坏整群休游)。
                    schoolJoin = false;
                    schoolToHead = true;
                    goalP = (dot(schoolHeadWp, schoolHeadWp) > 1.0)
                          ? schoolHeadWp + offJ : schoolHeadPos;
                    // (逃离目标由上方成员事件航点块承载; 逐帧radial覆盖已废)
                    haveGoal = true;
                } else if(!haveGoal && headOk && nJ > 0 && nJ <= 12){
                    // 入群: 目标=头鱼航点(逐帧跟随, seek自然转向; 无航向锁定)
                    // #2100 群密度上限: 邻域(27格)已入群同种>12=本地群满,
                    // 不再入群(自巡游=别处汇入/成新群种子) — 局部密度软
                    // 上限遏制巨群(472条实测), 群规模~25-35条。
                    // 已入群成员跟随不受限(无边界抖动)。
                    // 已入群成员跟随航点统一=头鱼航点 — 不做
                    // "头鱼航点无效时 fallback 临近鱼航点"(临近鱼航点
                    // =群内目标分裂源); 头鱼暂无有效航点(瞬态)追头鱼当前位置。
                    schoolJoin = true;
                    Particle hqF = particles[hid - 1u];
                    bool gotH = false;
                    if(hqF.extra3.x < -1.5){
                        int ipF = int(-hqF.extra3.x - 1.0 + 0.5);
                        int cellF = ipF - (ipF / 262144) * 262144;
                        if(cellF >= 0 && cellF < 262144){
                            float3 wpH = wpExact(cellF, hqF.extra.x);  // #10478 头鱼精确点
                            if(bioWpInside(wpH, boundsCnF, boundsExtF, diskWp)
                               && !(wmOn6
                                    && waterAt3P(wpH, fishViewCe, fishViewSe) < 0.5)){
                                // 到达头鱼航点 → 夺槽切换为头鱼
                                // + 立即重新决策航点(轮流领航; CAS失败=他人
                                // 先到, 本帧继续跟随)
                                float reachRJ = max(length(vel) * 0.6, 30.0 * pxS);
                                // 事件期真到达60px才夺槽(防伪到达频繁换头)
                                if(evtW) reachRJ = min(reachRJ, 60.0 * pxS);
                                bool takeOver = false;
                                // #2212 头鱼休游航段(idle/慢游)禁夺槽: 休游
                                // 航点近在咫尺, 成员到达即CAS+重掷骰=帧级
                                // 打断整群节律(实测0.13s级5↔0翻转链) —
                                // 休游期头鱼锁定, 航段由头鱼持有期自然结束
                                // (换届由term轮换/巡航期夺槽承载)。
                                bool headRestJ = (hqF.extra3.y > 3.5
                                                  && hqF.extra3.y < 5.5);
                                if(length(wpH - pos) < reachRJ && bioInGrid
                                   && !headRestJ){
                                    uint mineJ = (termNow << 21) | (idx + 1u);
                                    uint casOrigJ;   // GL: atomicCompSwap(...)==curH
                                    InterlockedCompareExchange(counters[0].schoolHeads[shSlot], curH, mineJ, casOrigJ);
                                    if(casOrigJ == curH){
                                        // 新头鱼航点决策: 常规沿自身速度/事件沿
                                        // 逃向(同头鱼链, 含6邻格同类避让延伸)
                                        int3 ccJ2 = bioCellXYZ(myCellBg);
                                         float saltJ2 = frac(sin((float(idx + 1u) * 17.13
                                                                  + time * 1.7321) * 43758.5453))
                                                     * 977.0 + seed * 78.233;
                                        // #2212 新头鱼航段节律掷骰(群游概率表,
                                        // 同H分支: 整群节律随头鱼)
                                        // #10475 idle出口约束(同S/H)。
                                        bool restLegJ2 = (p.extra3.y > 3.5
                                                          && p.extra3.y < 5.5);
                                         // #12176低速出口约束+死锁解锁+escape豁免(同S)
                                         bool fromIdleJ2 = (restLegJ2
                                                            && p.extra3.y < 4.5)
                                               || (!fleeAll6 && !evtW
                                                   && !(restLegJ2 && p.extra3.y > 4.4)
                                                   && dot(vel.xy, vel.xy)
                                                      < (20.0 * pxS) * (20.0 * pxS));
                                        int restJ2 = 0;
                                         if(restGate6 && !evtW){
                                             // #12181 慢游期满必巡航(单向链, 同S)
                                             if(restLegJ2 && p.extra3.y > 4.4){
                                                 restJ2 = 0;
                                             } else {
                                              float diceJ2 = frac(sin(seed * 173.7
                                                                      + time * 91.7
                                                                      + saltJ2 * 0.618)
                                                                  * 43758.5453);
                                              // #2225 游速≥1不进idle(同S分支)
                                              if(diceJ2 < 0.10 && !noIdle6) restJ2 = 4;
                                              else if(diceJ2 < 0.40) restJ2 = 5;
                                              else if(fromIdleJ2) restJ2 = 5;
                                             }
                                         } else if(!evtW && fromIdleJ2){
                                             // #12170/#12176 idle出口约束覆盖
                                             // 掷骰跳过路径(同S分支)
                                             restJ2 = 5;
                                         }
                                        float spdWpJ2 = paceSp;
                                        if(restJ2 == 4) spdWpJ2 = 1.0;
                                        else if(restJ2 == 5) spdWpJ2 = baseNow * 1.75;
                                        else if(paceSp < 1.0) spdWpJ2 = baseNow * 3.0;
                                        // #10475/#10478 航点构造(同S/H)。
                                        int pickJ2;
                                        float3 wpExJ2 = pos;   // #10478 意图精确点
                                        if(restJ2 == 4 || fromIdleJ2){
                                            pickJ2 = int(bioCellIndex(clamp(ccJ2,
                                                     int3(1, 1, 1),
                                                     int3(bioDim()) - int3(2, 2, 2))));
                                        } else {
                                            pickJ2 = bioStepWp(ccJ2, dirWpW, saltJ2, pos, boundsCnF,
                                                                 boundsExtF, diskWp,
                                                                 evtW ? escSpdF : 0.0, evtW ? evtDurW : 0.0,
                                                                 mouseWpP, inflR_W, spdWpJ2,
                                                                 fishViewCe, fishViewSe, wmOn6,
                                                                 wpExJ2);
                                        }
                                            // -1=无合规航点, 保持旧航点(同S)
                                            if(pickJ2 >= 0){
                                            if(restJ2 != 4){
                                                float3 wpExAvJ2;   // 哨兵1e9=未重决策
                                                pickJ2 = wpAvoidSameSpecies(pickJ2, ccJ2, dirWpW, saltJ2,
                                                                        evtW ? escSpdF : 0.0, evtW ? evtDurW : 0.0,
                                                                        bioSpecies, idx + 1u, pos, boundsCnF,
                                                                        boundsExtF, diskWp,
                                                                        mouseWpP, inflR_W, spdWpJ2,
                                                                        fishViewCe, fishViewSe, wmOn6,
                                                                        wpExAvJ2);
                                                if(wpExAvJ2.x < 9e8) wpExJ2 = wpExAvJ2;
                                            }
                                        // 常规航点避驱离圈
                                        if(!evtW)
                                            pickJ2 = wpAvoidMouse(pickJ2, fishMouseAttract,
                                                                  fishViewCe, fishViewSe, pxS);
                                        // #2212 idle/慢游航点深度钳: 深度变化≤1格
                                        if(restJ2 > 0)
                                            pickJ2 = wpClampDz1(pickJ2, ccJ2,
                                                                fishViewCe, fishViewSe, wmOn6);
                                        // 事件区段编码(逃离语义标记, 同S/H)
                                        p.extra3.x = evtW ? -(float(pickJ2) + 262145.0)
                                                          : -(float(pickJ2) + 1.0);
                                         // #2212 新头鱼航段节律状态(同H)
                                         // #10478 原方向慢游=4.5编码(同S/H)
                                         p.extra3.y = evtW ? 0.0
                                                   : ((restJ2 == 5 && fromIdleJ2) ? 4.5
                                                                                  : float(restJ2));
                                         // 持有期时间戳(同S/H; 夺槽一次性
                                         // 决策后进入头鱼持有节律; idle
                                         // 2.2~5.4s/慢游3.0~6.0s, 哈希避开
                                         // salt大幅值sin)
                                         p.extra2.w = evtW ? 0.0
                                                  : (restJ2 == 4)
                                                    ? -(time + 2.2 + frac(seed * 2.17
                                                                        + time * 3.71) * 3.2)
                                                : (restJ2 == 5)
                                                  ? -(time + 3.0 + frac(seed * 2.17
                                                                      + time * 3.71) * 3.0)
                                                   : -(time + 1.3 + frac(saltJ2 * 2.13) * 0.9);
                                         // #10478/#10488 意图点编码(最终格内
                                         // xyz偏移)
                                         {
                                             float3 gszExJ2 = bioGridStep();
                                             p.extra.x = wpEncOff((wpExJ2 - bioCellCenter(pickJ2))
                                                                  / gszExJ2);
                                         }
                                        goalP = wpExJ2;
                                        haveGoal = true;
                                        gotH = true;
                                        takeOver = true;
                                        }
                                        // 本帧即头鱼状态(下方paceSp锁巡游档/
                                        // 模锁消费schoolAmHead)
                                        amHead = true;
                                        schoolAmHead = true;
                                    }
                                }
                                if(!takeOver){
                                    // 成员目标=头鱼航点+本鱼散布(水外
                                    // 逐级折半收缩回航点; 逃离期由上方
                                    // 成员事件航点块短路, 仅常规跟随)
                                    goalP = wpH + offJ;
                                    if(wmOn6){
                                        [loop] for(int kOF = 0; kOF < 3
                                            && waterAt3P(goalP, fishViewCe, fishViewSe) < 0.5; kOF++)
                                            goalP = lerp(goalP, wpH, 0.5);
                                    }
                                    p.extra3.x = hqF.extra3.x;
                                    p.extra.x = hqF.extra.x;   // #10478 同步头鱼精确点
                                    // #2212 成员同步头鱼航段节律(idle/慢游
                                    // 整群一致; 头鱼巡航则清自身休游态)
                                    {
                                        float hStJ = hqF.extra3.y;
                                        p.extra3.y = (hStJ > 3.5 && hStJ < 5.5)
                                                   ? hStJ : 0.0;
                                    }
                                    haveGoal = true;
                                    gotH = true;
                                }
                            }
                        }
                    }
                    if(!gotH){
                        // 头鱼暂无有效航点: 追头鱼当前位置(航点源统一=头鱼)
                        goalP = schoolHeadPos;
                        haveGoal = true;
                    }
                } else if(!haveGoal && headOk){
                    // 未入群: 目标=头鱼航点(每帧更新)。
                    // (不用头鱼当前位置=追移动靶。)
                    // 自己被驱离 → 背离远点。
                    schoolJoin = false;
                    schoolToHead = true;
                    goalP = (dot(schoolHeadWp, schoolHeadWp) > 1.0)
                          ? schoolHeadWp + offJ : schoolHeadPos;
                    // (逃离目标由上方成员事件航点块承载; 逐帧radial覆盖已废)
                    haveGoal = true;
                } else if(!haveGoal && uBioGrid.x > 0.5 && bioInGrid){
                    // 本物种暂无头鱼(换届竞争帧): 自选航点巡游, 不站桩.
                    bool haveWpL = p.extra3.x < -1.5;
                    // 事件航点区段编码-(cell+1+262144), 同单鱼S分支
                    bool isEvtWpL = haveWpL && p.extra3.x < -262144.5;
                    int ipL = haveWpL ? int(-p.extra3.x - 1.0 + 0.5) : 0;
                    int cellL = ipL - (ipL / 262144) * 262144;
                     bool cellWpL = haveWpL && cellL >= 0 && cellL < 262144;
                     float3 wpL = cellWpL ? wpExact(cellL, p.extra.x) : pos;   // #10478
                    float reachRL = max(length(vel) * 0.6, 30.0 * pxS);
                    if(isEvtWpL) reachRL = min(reachRL, 60.0 * pxS);
                    // 事件航点接管: 新事件或航点方向与逃离向不符(同S)
                    bool evtReL = (evtW && !isEvtWpL);
                    if(evtW && isEvtWpL && cellWpL && length(wpL - pos) > 1.0
                       && length(dirWpW) > 0.5
                       && dot(normalize(wpL - pos), normalize(dirWpW)) < 0.3)
                        evtReL = true;
                    // 存储航点水值复检(#2079, 同S分支; #2225 wmOn6旁路)
                    bool wpBadW_L = (wmOn6 && cellWpL
                                     && !evtW
                                     && waterAt3P(wpL, fishViewCe,
                                                  fishViewSe) < 0.85);
                      // #2079 最小持有期(同S/H, 铁律#9497)
                      bool holdWpL = (p.extra2.w < -0.5 && -p.extra2.w > time);
                      // #2212 idle/慢游航段=持有期满即重决策(同S/H)
                      bool restLegL = (p.extra3.y > 3.5 && p.extra3.y < 5.5);
                      // #2225 存量idle腿作废(游速≥1, 同S分支)
                      bool idleInvL = (noIdle6 && p.extra3.y > 3.5
                                       && p.extra3.y < 4.5);
                      if(!cellWpL || evtReL || wpBadW_L || idleInvL
                         || ((restLegL || length(wpL - pos) < reachRL)
                             && !holdWpL)){
                         int3 ccL = bioCellXYZ(myCellBg);
                         float saltL = frac(sin((float(idx + 1u) * 17.13
                                                  + time * 1.7321) * 43758.5453))
                                       * 977.0 + seed * 78.233;
                         // #2212 自巡游航段节律掷骰(群游概率表, 同H —
                         // 换届竞争帧自巡游与整群节律一致)
                         // #10475 idle出口约束(同S/H/J2)。
                           // #12176低速出口约束+死锁解锁+escape豁免(同S)
                           bool fromIdleL = (restLegL && p.extra3.y < 4.5)
                                 || (!fleeAll6 && !evtW
                                     && !(restLegL && p.extra3.y > 4.4)
                                     && dot(vel.xy, vel.xy)
                                        < (20.0 * pxS) * (20.0 * pxS));
                           // #12342 出生首决策强制巡航(同S/H分支)
                           bool firstWpL = !haveWpL;
                           int restL = 0;
                            if(restGate6 && !evtW && !firstWpL){
                               // #12181 慢游期满必巡航(单向链, 同S)
                               if(restLegL && p.extra3.y > 4.4){
                                   restL = 0;
                               } else {
                                float diceL = frac(sin(seed * 173.7 + time * 91.7
                                                       + saltL * 0.618)
                                                   * 43758.5453);
                               // #2225 游速≥1不进idle(同S分支)
                               if(diceL < 0.10 && !noIdle6) restL = 4;
                               else if(diceL < 0.40) restL = 5;
                               else if(fromIdleL) restL = 5;
                               }
                            } else if(!evtW && fromIdleL && !firstWpL){
                                // #12170/#12176 idle出口约束覆盖掷骰跳过
                                // 路径(同S分支)
                                restL = 5;
                            }
                          float spdWpL = paceSp;
                          if(restL == 4) spdWpL = 1.0;
                          else if(restL == 5) spdWpL = baseNow * 1.75;
                          else if(paceSp < 1.0) spdWpL = baseNow * 3.0;
                          // #10475/#10478 航点构造(同S/H/J2)。
                            int pickL;
                            float3 wpExL = pos;   // #10478 意图精确点
                            // #12342 首决策不走自身格(同S/H分支)
                            if((restL == 4 || fromIdleL) && !firstWpL){
                               pickL = int(bioCellIndex(clamp(ccL,
                                        int3(1, 1, 1),
                                        int3(bioDim()) - int3(2, 2, 2))));
                           } else {
                               pickL = bioStepWp(ccL, dirWpW, saltL, pos, boundsCnF, boundsExtF,
                                                  diskWp, evtW ? escSpdF : 0.0, evtW ? evtDurW : 0.0,
                                                  mouseWpP, inflR_W, spdWpL,
                                                  fishViewCe, fishViewSe, wmOn6,
                                                  wpExL);
                           }
                         // -1=无合规航点, 保持旧航点(同S)
                         if(pickL >= 0){
                             // 常规航点避驱离圈(无头鱼自巡游同避)
                             pickL = wpAvoidMouse(pickL, fishMouseAttract,
                                                  fishViewCe, fishViewSe, pxS);
                              // #2212 idle/慢游航点深度钳: 深度变化≤1格
                              if(restL > 0)
                                  pickL = wpClampDz1(pickL, ccL,
                                                     fishViewCe, fishViewSe, wmOn6);
                             // 事件区段编码(逃离语义标记, 同S/H/J2)
                             p.extra3.x = evtW ? -(float(pickL) + 262145.0)
                                               : -(float(pickL) + 1.0);
                              // #2212 航段节律状态(同S/H/J2)
                              // #10478 原方向慢游=4.5编码(同S/H/J2)
                              p.extra3.y = evtW ? 0.0
                                        : ((restL == 5 && fromIdleL) ? 4.5
                                                                     : float(restL));
                               // 持有期时间戳(同S/H/J2; idle 2.2~5.4s/
                               // 慢游3.0~6.0s, #2212 时长哈希避开salt
                               // 大幅值sin)
                               p.extra2.w = evtW ? 0.0
                                        : (restL == 4)
                                          ? -(time + 2.2 + frac(seed * 2.17
                                                              + time * 3.71) * 3.2)
                                      : (restL == 5)
                                        ? -(time + 3.0 + frac(seed * 2.17
                                                            + time * 3.71) * 3.0)
                                        : -(time + 1.3 + frac(saltL * 2.13) * 0.9);
                              cellL = pickL;
                              cellWpL = true;
                               // #10478/#10488 意图点编码(最终格内xyz偏移)
                               {
                                   float3 gszExL = bioGridStep();
                                   p.extra.x = wpEncOff((wpExL - bioCellCenter(pickL))
                                                        / gszExL);
                               }
                              wpL = wpExL;
                         }
                     }
                    if(cellWpL){
                        goalP = wpL;
                        haveGoal = true;
                    }
                }
                if(schoolToHead && haveGoal){
                    float3 toG = goalP - pos;
                    float dG = length(toG);
                    float spdG = schoolPace * 1.5;
                    float3 dirS = (dG > 1.0) ? (toG / dG) : vel;
                    float dlS = length(dirS);
                    anchorVelF = (dlS > 0.5) ? (dirS / dlS) * spdG : float3(0.0, 0.0, 0.0);
                    anchorF = goalP;
                } else if(haveGoal){
                    // 目标=航点(逐帧seek朝航点自然转向; 无航向锁定)
                    float3 toG = goalP - pos;
                    float dG = length(toG);
                    float3 dirS = (dG > 1.0) ? (toG / dG) : vel;
                    float dlS = length(dirS);
                    // #2212 群节律档锚速: idle=0(锚停, vmin地板/追赶力按
                    // paceSp门豁免)/慢游=半速/巡航=schoolPace
                    float paceAnc6 = schoolPace;
                    if(restOn6)
                        paceAnc6 = (legState6 < 4.5) ? 0.0 : schoolPace * 0.5;
                    anchorVelF = (dlS > 0.5) ? (dirS / dlS) * paceAnc6
                               : float3(0.0, 0.0, 0.0);
                    anchorF = goalP;
                } else {
                    anchorVelF = float3(0.0, 0.0, 0.0);
                    anchorF = pos;
                }
                if(schoolToHead)
                    paceSp = max(paceSp, schoolPace * 1.5);
                // 头鱼: 已入群, 不落群, 速度锁在巡游档.
                // schoolPace已统一(去wobSp)=头鱼恒群速, 不领跑脱群
                if(amHead){
                    schoolJoin = true;
                    schoolToHead = false;
                    paceSp = schoolPace;
                    // #2212 头鱼节律档: 整群idle(0)/慢游(半速) — f1已按
                    // restOn6设档, 此处防止巡游锁覆盖
                    if(restOn6)
                        paceSp = (legState6 < 4.5) ? 0.0 : schoolPace * 0.5;
                }
            }

            // === 群锚点鼠标统一导向(行为目标级) ===
            // 锚点=群的家基地: 锚点若无视鼠标 — 驱散时槽位弹簧把躲开的
            // 成员拉回原锚点=整群缩团对抗驱散; 吸引时锚点仍在发射区游走
            // =偏离鼠标漂移团。故锚点纯函数偏移(全体成员同值=编队一致,
            // 无状态无速度/位置硬改; 下游黄金收缩仍把锚点钳在水内):
            //   吸引: 锚点向鼠标60%滑移(鼠标进入1.6R范围线性渐入)
            //         → 群团以鼠标位置为中心;
            //   驱散: 锚点被推离至1.5R外(线性连续) → 整群让位被驱离。
            // R=|发射器attract|×图宽/2(与per-fish影响半径同式, 负值×0.165同缩,
            // ×uMouseRadiusScale.x与per-fish影响半径同步缩放)。
            if(isSchool && !schoolShow && abs(fishMouseAttract) > 0.001){
                float RAnc = abs(fishMouseAttract)
                           * (uBoundsMax.x - uBoundsMin.x) * 0.5
                           * ((fishMouseAttract < 0.0) ? 0.165 : 1.0)
                           * uMouseRadiusScale.x;
                // 驱离半径(#2040): |attract|线性映射1~20格(同检测端)
                {
                    float gszA6 = max(bioGridStep().x, bioGridStep().y);
                    if(fishMouseAttract < 0.0)
                        RAnc = lerp(gszA6, 20.0 * gszA6,
                                    clamp(abs(fishMouseAttract), 0.0, 1.0));
                }
                float2 anchP6 = anchorF.xy;
                // 锚点视补偿 — aDv.y=光标屏y−锚点视投影y
                // (锚点自身y/z经Rx(Δ); per-particle补偿值混入本粒子z=锚点域错位)。
                // Δ=0时≡fishMouseCpS-anchP6。
                float2 aDv = float2(fishMouseCpS.x - anchP6.x,
                                    uMouse.y - (anchP6.y * fishViewCe
                                                - anchorF.z * fishViewSe));
                float aD = length(aDv);
                if(aD > 1.0){
                    // 吸引拉拽豁免逃离期(事件航点持有 extra3.x<-262144.5
                    // /威胁冷却extra2.x): 逃离航段游完前锚点保持Lissajous
                    // 基准 — 否则锚点被拽回点击点=驱离被抵消(连点环带抖动
                    // 成因之一); 到达后恢复拉拽=自然回游。全体成员同帧同写
                    // 同值=编队一致不撕裂。驱离push(attract<0)不受影响。
                    bool anchSup = ((p.extra2.x > time
                                     && p.extra2.x < time + 60.0)
                                    || p.extra3.x < -262144.5);
                    if(fishMouseAttract > 0.0 && !anchSup){
                        float pullA = clamp(1.0 - aD / max(RAnc * 1.6, 1.0),
                                            0.0, 1.0);
                        anchorF += float3(aDv, 0.0) * (0.6 * pullA);
                    } else if(fishMouseAttract < 0.0){
                        float pushA = max(0.0, RAnc * 1.5 - aD);
                        anchorF -= float3(aDv, 0.0) / aD * pushA;
                    }
                }
            }

            // 编队槽位: seed派生稳定成员编号 (0..31)
            memberFF = frac(sin(seed * 0.7193) * 43758.5453);
            memberN = int(memberFF * 31.0);
            // 体型系数 (鱼mesh全长 = size×spScale×1.75, 编队间距按体型)
            // 群槽=成员物种dup(5小鱼/6大鱼/7锦鲤/8鲑鱼/9洄游鲑)
            float spScaleF;
            {
                // GL: float spSF[10]=float[10](...) → HLSL数组初始化列表
                float spSF[10] = {1.00,3.00,5.00,5.00,4.00,1.00,3.00,5.00,4.00,4.00};
                spScaleF = spSF[fsv];
            }
            spacing = max(26.0 * pxS, size * 0.5) * packMulF;

            // === 群锚点岸界让行 — 鱼群(非逆风侧洄游模式)
            // 被水岸阻挡时整体转向(行为驱动: 只改锚点目标, 不硬改成员位置/速度) ===
            // 锚点是无状态Lissajous游走, 游上陆地后各成员目标被黄金收缩
            // 拉向"各自位置方向的首个水点"=全贴在岸线上 → 全群在mask边界排成
            // 一条线。锚点接近/越过岸线(mask值<0.85)时, 沿mask梯度(指向
            // 水内法向)连续偏移锚点 — 锚点沿解析路径滑过岸段期间有效锚位贴水
            // 内侧滑行, 成员seek偏移后锚点=全群整体转向绕岸; 梯度退化(深陆)
            // 时8向探测最近水向; 偏移量钳在活动域内(不把锚点推出鱼域); 锚速
            // 顺带衰减(×(1-0.6·margin))抑制"冲向岸"的解析速度偏置。
            // 平滑性: margin=smoothstep(0.85,0.55,w)在blur mask上是连续场,
            // 偏移随锚点移动连续变化=无逐帧跳变(转向弧线自然)。
            // 判定=锚点±群半径4向最小值 — 只
            // 保证锚点贴缘(0.85带)会让槽位圈(60条约4.4×spacing≈176px)半侧伸出
            // 水界→外围成员seek岸上槽位出界→目标收缩贴边排竖线。
            // Rg=5×spacing≥群散布半径, 4向最小值<0.85=任一侧
            // 岸线进入群圈=提前让行, 为槽位圈留出水内余量; 梯度方向仍用锚点
            // 自身梯度(水内法向)。
            // 判定域=屏幕(锚点视投影anchorS): mask几何/梯度/等值线投影全在
            // 屏幕域做; 偏移结果经方向逆映射(n4.x, n4.y·ce)应用回平面锚点。
            float2 anchorS = fishScrXY(anchorF, fishViewCe, fishViewSe);
            if(inWaterF && !schoolShow
               && waterAt3Scr(anchorS) < 0.5){
                float RgA4 = spacing * 5.0;
                float wA4 = min(min(waterAt3Scr(anchorS + float2(RgA4, 0.0)),
                                    waterAt3Scr(anchorS - float2(RgA4, 0.0))),
                                min(waterAt3Scr(anchorS + float2(0.0, RgA4)),
                                    waterAt3Scr(anchorS - float2(0.0, RgA4))));
                float mgn4 = smoothstep(0.85, 0.55, wA4);   // 0=深水, →1=近岸/上岸
                if(mgn4 > 0.001){
                    float dS4 = max(size * 0.875 * spScaleF, 24.0 * pxS);
                    float2 g4 = float2(
                        waterAt3Scr(anchorS + float2( dS4, 0.0))
                      - waterAt3Scr(anchorS + float2(-dS4, 0.0)),
                        waterAt3Scr(anchorS + float2(0.0,  dS4))
                      - waterAt3Scr(anchorS + float2(0.0, -dS4)));
                    float2 n4 = float2(0.0, 0.0);
                    if(dot(g4, g4) > 1e-6){
                        n4 = normalize(g4);                  // 指向水深增大=离岸向
                    } else {
                        // 梯度退化(深陆全0/开阔水域全1不进本分支): 指向最近
                        // 水点(场查询, 窄水带45°射线漏检免); 无水场=不偏移
                        // (下游域心收缩+回水兜底)
                        if(waterFieldOk())
                            n4 = normalize(waterFieldAt(anchorS, false)
                                           - anchorS + float2(1e-4, 1e-4));
                    }
                    if(dot(n4, n4) > 1e-6){
                        // 偏移=沿离岸向**连续投影**到
                        // 0.85等值线内侧 — 步进24px(≈mask软边半宽: blur软边=
                        // 7/256图宽, RT2560≈70px全宽/35px半宽)×8步=192px近岸带;
                        // 等值点随锚点连续变化=零跳变。步进全<0.85(岸深>192px)
                        // =取最大偏移, 域心级错位由域心水内化处理, 深陆
                        // 残余由回水块兜底(罕见)。
                        float wRef4 = 0.85;
                        float stp4 = 24.0;
                        float wPr4 = wA4;
                        bool prOk4 = false;
                        [loop] for(int kP4 = 1; kP4 <= 8; kP4++){
                            float2 pT4 = anchorS + n4 * (stp4 * float(kP4));
                            float wT4 = waterAt3Scr(pT4);
                            if(wT4 >= wRef4){
                                float tI4 = (wRef4 - wPr4) / max(wT4 - wPr4, 1e-4);
                                float dI4 = stp4 * (float(kP4 - 1) + clamp(tI4, 0.0, 1.0));
                                // 屏幕偏移方向逆映射平面(保屏幕模长dI4)
                                float2 dirP4 = float2(n4.x, n4.y * fishViewCe);
                                float dpL4 = length(dirP4);
                                if(dpL4 > 1e-4)
                                    anchorF.xy += dirP4 / dpL4 * dI4;
                                prOk4 = true;
                                break;
                            }
                            wPr4 = wT4;
                        }
                        if(!prOk4){
                            float2 dirP4 = float2(n4.x, n4.y * fishViewCe);
                            float dpL4 = length(dirP4);
                            if(dpL4 > 1e-4)
                                anchorF.xy += dirP4 / dpL4 * (stp4 * 8.0);
                        }
                        // 偏移钳在活动域内 (mode4=位置圆盘内接方, mode1/2=发射盒)
                        anchorF.xy = clamp(anchorF.xy,
                                           boundsCnF.xy - boundsExtF.xy * 0.98,
                                           boundsCnF.xy + boundsExtF.xy * 0.98);
                        anchorVelF.xy *= 1.0 - 0.6 * mgn4;
                        anchorS = fishScrXY(anchorF, fishViewCe, fishViewSe);
                    }
                }
                // === 锚点域心黄金收缩 ===
                // 让行push有限(200pxS/6×spacing), 锚点Lissajous游走域(Rx=0.55×
                // boundsExt)常大于水域时让行后仍在岸上(waterAt3<0.5) → 下游
                // 目标黄金收缩逐鱼把成员压在岸线=全群贴岸排成岸线形状(V形湾
                // →V字队形)。域心→锚点方向黄金收缩
                // (0.75^k×8步)到水内=锚点恒贴岸内侧游走(沿岸巡游生态), 群槽位
                // 以水内锚点为基散布。全败(域心也深陆/路径无水)保持让行位置
                // (下游目标收缩兜底)。参考点=域心,
                // 全员一致=编队整体绕岸不打架。屏幕域收缩, 结果逆映射平面。
                anchorS = fishScrXY(anchorF, fishViewCe, fishViewSe);
                if(waterAt3Scr(anchorS) < 0.5){
                    float2 cnS8 = fishScrXY(boundsCnF, fishViewCe, fishViewSe);
                    float2 toA8 = anchorS - cnS8;
                    bool okA8 = false;
                    // 收缩取路径上水值最大点(非首个≥0.5点) — 首个0.5点=水面
                    // 边界, 锚点恒贴边→群槽位圈半侧出界=成员全方位贴边徘徊。
                    // 最大值点=路径最深处, 锚点沉入水内为槽位圈(Rg=5×spacing)
                    // 留出余量。
                    float bWA8 = -1.0; float2 bestA8 = anchorS;
                    [loop] for(int kA8 = 0; kA8 < 8; kA8++){
                        float tA8 = pow(0.75, float(kA8 + 1));
                        float2 pA8 = cnS8 + toA8 * tA8;
                        float wA8 = waterAt3Scr(pA8);
                        if(wA8 > bWA8){ bWA8 = wA8; bestA8 = pA8; }
                    }
                    if(bWA8 >= 0.5){
                        anchorF.xy = float2(bestA8.x,
                                            fishPlaneY(bestA8.y, anchorF.z,
                                                       fishViewCe, fishViewSe));
                        okA8 = true;
                    }
                    // 收缩全败(域心深陆, 如域心恰在桥/岛上)时拉回最近深水点 —
                    // 保持让行位置会让锚点滞留图外岸区, 群目标恒在图外导致
                    // 鱼贴边堆积。场点=屏幕px, 逆映射平面(保持z)。
                    if(!okA8 && waterFieldOk()){
                        float2 fldA8 = waterFieldAt(anchorS, true);
                        anchorF.xy = float2(fldA8.x,
                                            fishPlaneY(fldA8.y, anchorF.z,
                                                       fishViewCe, fishViewSe));
                    }
                }
            }


            // === 编队槽位 (鱼群特有形态: 饵球/纺锤; 飞鸟槽位+锚点架构) ===
            // 行进向=锚速方向(编队长轴恒与群行进一致, 真洄游语义)
            // 小鱼群(5)=饵球; 大鱼群/锦鲤群/鲑鱼群(6/7/8)=松散纺锤;
            // 洄游群(9)flock0永不入isSchool
            // type6侧视带槽位显示面 — 编队前向/横向取锚速显示面分量
            // (fwd=(vx,vz), lat⊥), 纵深偏移轴取y(z=显示竖直轴, 用z会撕裂
            // 阵形)。
            float2 fwdF2 = anchorVelF.xy;
            float fwdLenF = length(fwdF2);
            fwdF2 = (fwdLenF > 0.5) ? fwdF2 / fwdLenF : float2(1.0, 0.0);
            float2 latF2 = float2(-fwdF2.y, fwdF2.x);
            // 槽位贴在锚的航向上, 慢漂交换位置. 不绕锚转圈.
            float colF = frac(sin(seed * 12.9898) * 43758.5453);
            float rowF = frac(sin(seed * 78.233) * 24634.634);
            float alongF = (rowF - 0.5) * spacing * (fsv == 5 ? 1.6 : 2.4);
            float wideF = (colF * 2.0 - 1.0) * spacing * (fsv == 5 ? 1.4 : 2.0);
            float2 driftF = float2(sin(time * 0.23 + seed * 6.1),
                                   cos(time * 0.19 + seed * 4.7)) * spacing * 0.45;
            float3 slot8 = float3(fwdF2 * alongF + latF2 * wideF + driftF,
                                  (frac(sin(seed * 4.1) * 917.1) - 0.5) * spacing * 0.35);
            targetF = anchorF;
        }
        // === 出格回返(无航点兜底) — 出格鱼决策已不设格内门(航点=格内
        // 点自然带回); 本块仅接管**无存储航点**的出格鱼(旧注释场景:
        // 航点机器全跳过的停摆), 有航点时覆写targetF=身后最近格内点=
        // 擦边180°掉头(出格→掉头→回格→再出格乒乓), 已修复不覆写。
        // 洄游恒向(mode3)/展台静态豁免(各自主行为承载)。
        if(uBioGrid.x > 0.5 && !bioInGrid && !fleeAll6
           && p.extra3.x >= -1.5
           && fishModeF != 3 && !schoolShow && !fishStatic){
            float3 gszR = bioGridStep();
            float3 tgtR = clamp(pos,
                                uBioGridMin + gszR * 1.5,
                                uBioGridMax - gszR * 1.5);
            targetF = tgtR;
            if(isSchool && !attOn){
                float3 toR = tgtR - pos;
                float dR = length(toR);
                anchorF = tgtR;
                anchorVelF = (dR > 1.0 && schoolPace > 1.0)
                           ? (toR / dR) * schoolPace : float3(0.0, 0.0, 0.0);
            }
        }
