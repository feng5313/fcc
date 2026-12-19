// ============================================================================
// [cs_physics·species/fish/f2b_solo_wp.hlsl] 单鱼航点决策(S分支): 夺食四阶段航点状态机/事件航点接管/航段节律掷骰(idle/慢游/巡航)/持有期/意图点编码
// (f2_waypoint_school.hlsl行为域拆分#3343纯搬运; 源DX11译自 glsl/particle/physics/species/fish/f2_waypoint_school.glsl)
// 管线位置: main()体
// ============================================================================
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
                // 持有期(#2079 铁律#9497): 常规1.3~2.2s/声浪航点0.9s(<节律事件冷却1s)
                // extra2.w负区编码-(到期time); 夺食相位机用正time零冲突。
                bool holdWpS = (p.extra2.w < -0.5 && -p.extra2.w > time);
                // 声浪航点标记(extra3.y=-1, f2决策写入; 其余状态域0~5.5/10~12不冲突)
                bool sndWpS = (p.extra3.y < -0.5);
                // 声浪航点腿(三类决策, 均写 -1 标记):
                //  ① 持有期内重决策(出格事件航点/水值复检等其他触发): 保持本腿方向,
                //     不按当前速度方向重新旋转(脉冲包络期多次重决策累计超转根因)
                //  ② 新事件(事件驱动门, 非方向门): 当前航点非声浪航点→事件当帧接管;
                //     已是声浪航点→仅持有期满后的新事件再决策。⚠方向门(dot<0.95/0.3)
                //     在转向途中恒失配 = 同一脉冲内逐帧重决策 = 来回抖动
                //  ③ 腿出口(到达/期满后首次常规决策): 头前直行(零偏转, 巡航档)
                bool sndKeepS = sndWpS && holdWpS;
                bool sndNewS = soundEvtW && !sndKeepS;
                bool sndReS = sndNewS && cellWpS && length(wpS - pos) > 1.0
                              && length(dirWpW) > 0.5;
                bool sndExitS = sndWpS && !holdWpS && !soundEvtW && !evtW;
                bool sndLegS = sndKeepS || sndNewS;
                // 航点方向: 出口=头朝向(方向权威, 零噪声); 持有期重决策=本腿方向
                // (到达后沿航段方向重放1秒航程=转向后直行, 不回头朝向)
                float3 dirPickS = sndExitS ? float3(-sin(yawVel), cos(yawVel), 0.0)
                                 : (sndKeepS && length(wpS - pos) > 1.0)
                                   ? normalize(wpS - pos) : dirWpW;
                // 转向侧: 声浪航点(保持/出口)=标记编码; 新事件=航点方向相对速度的左/右
                float sndSideS = sndWpS ? ((p.extra3.y <= -1.25) ? -1.0 : 1.0)
                                : sndSideOf(vel, dirPickS);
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
                    // #2212 idle/慢游航段: 持有期承载航段时长(idle鱼不位移
                    // 无到达, 慢游半速到达可超时) — 持有期满即重决策。
                    bool restLegS = (p.extra3.y > 3.5 && p.extra3.y < 5.5);
                    // #2225 存量idle腿作废(游速≥1): 强制重决策绕过持有期
                    // (防巡游档速度磨蹭邻格idle航点=绕点打磨)。
                    bool idleInvS = (noIdle6 && p.extra3.y > 3.5
                                     && p.extra3.y < 4.5);
                    if(!cellWpS || evtReS || sndReS || wpBadW_S || idleInvS
                       // 出格鱼强制重决策仅限事件航点(事件航点可在域外, 无人回域);
                       // 常规/声浪航点恒在回域路径上, 逐帧强制重决策=掷骰逐帧翻转
                       // (巡航/慢游速度逐帧闪烁)+声浪腿方向逐帧重旋转
                       || (!bioInGrid && isEvtWpS)
                       || ((restLegS || length(wpS - pos) < reachRS)
                           && (!holdWpS || sndWpS))){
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
                         if(restGate6 && !evtW && !sndLegS && !sndExitS && !firstWpS){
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
                         } else if(!evtW && !sndLegS && !sndExitS && fromIdleS && !firstWpS){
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
                         if((restS == 4 || (fromIdleS && !sndLegS)) && !firstWpS){
                            pickS = int(bioCellIndex(clamp(ccS, int3(1, 1, 1),
                                     int3(bioDim()) - int3(2, 2, 2))));
                        } else {
                            // 声浪事件航点: 零偏转(相对转向方向)+扇区搜索(水域鲁棒),
                            // 航程=1秒群速 — 常规寻路±20~72°随机偏转会把转向转歪;
                            // 声浪腿出口直行: 零偏转+常规航段时长(durOv=-2 编码)
                            pickS = bioStepWp(ccS, dirPickS, saltS, pos, boundsCnF, boundsExtF,
                                               diskWp, evtW ? escSpdF
                                                            : (sndLegS ? spdWpS : 0.0),
                                               evtW ? evtDurW
                                                    : (sndLegS ? sndDurOf(sndSideS, false)
                                                               : (sndExitS ? sndDurOf(sndSideS, true) : 0.0)),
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
                            // #2212 航段节律状态(事件=全速语义, 清休游态; 声浪航点
                            // =-1 标记, f1 节律域外=巡航档);
                            // #10478 原方向慢游=4.5编码(f4消费端幻影直行)
                            p.extra3.y = evtW ? 0.0
                                      : (sndLegS ? sndMarkOf(sndSideS)
                                      : ((restS == 5 && fromIdleS) ? 4.5
                                                                   : float(restS)));
                            // 持有期时间戳: 常规1.3~2.2s; idle航段2.2~5.4s
                            // /慢游3.0~6.0s(三档腿时长近似=决策概率即时间
                            // 占比, 30/30/40); 新声浪航点0.9s(<事件冷却1s), 持有期内
                            // 重决策沿用原截止; 事件清0(到达即恢复) (#2212 时长哈希避开saltS大幅值sin)
                            p.extra2.w = evtW ? 0.0
                                     : (sndNewS) ? -(time + 0.9)
                                     : (sndKeepS) ? p.extra2.w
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
                if(cellWpS){
                    // 持有期内已到达(非idle/慢游腿): 目标=头前方保持航向滑行,
                    // 不朝身后航点掉头; 声浪航点=沿航段方向前探(短程航点落在
                    // 到达半径内时头前幻影=转向前旧航向=不转)
                    bool holdA6 = (p.extra2.w < -0.5 && -p.extra2.w > time);
                    bool restLegA6 = (p.extra3.y > 3.5 && p.extra3.y < 5.5);
                    float3 hdA6 = (sndWpS && length(wpS - pos) > 1.0)
                                ? normalize(wpS - pos)
                                : float3(-sin(yawVel), cos(yawVel), 0.0);
                    targetF = (holdA6 && !restLegA6 && length(wpS - pos) < reachRS)
                             ? pos + hdA6 * reachRS
                             : wpS;   // 目标=航点 → seek朝航点自然转向
                }
            }
