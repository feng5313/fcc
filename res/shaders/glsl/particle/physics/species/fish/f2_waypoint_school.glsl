// ============================================================================
// [cs_physics·species/fish/f2_waypoint_school.glsl] 鱼群(type6)②: 行为优先级门/事件航点/单鱼航点决策/头鱼选举与解散/成员跟随/锚点鼠标导向/岸界让行/黄金收缩/编队槽位
// 管线位置: main()体 | 源: 原cs_physics.glsl L3031-L3801 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================
        // === #2033(风主#9267): 行为优先级 逃离 > 夺食 > 捕食 > 群游 ===
        // 威胁在场(bioThreatD有效, 躲避/逃离/驱离激活)时吸引语义让位 —
        // fishSteerW清零(仅orbit>1.5吸引分支; 鼠标驱离/点击散开不受影响,
        // 逃命方向不折中)。冷却期(逃离后10s不夺食, 下方extra2.x=time+10)
        // 的前置门在type6块首L2246(扫描前, 覆盖速度强化等早期消费者);
        // 本门覆盖扫描后全部消费者(航点决策/目标偏转/seek/模锁)。
        if(fishSteerW > 0.001 && fishSteerOrbit > 1.5 && bioThreatD < 1e8)
            fishSteerW = 0.0;
        // #2033: 夺食激活(优先级门后) — 方向变化唯一源=下方航点状态机
        bool attOn = (fishSteerW > 0.001 && fishSteerOrbit > 1.5
                      && fishModeF != 3);
        // #9226/#9231(风主): 航点决策=目标驱动(目标=航点, 到达后重决策) — 3~6s
        // 时间窗口/航向锁定(cruiseLock/cruiseYaw/extra2.w俯仰槽)全部删除;
        // 转向由seek朝航点自然产生, 无窗口换向跳变。
        // 事件(驱离/逃离/躲避/捕食) → 事件驱动的**新航点决策**
        // (最高速度挡位×固定2秒, 方向=远离鼠标/威胁)。
        // #2033(风主#9267钦定): 吸引不走事件航点/不走连续场偏转 — 夺食转向
        // 由四阶段航点状态机(attractWpCell)唯一承载: 旧连续场(穿掠-回转)的
        // 期望方向为**航向相对**(dT=鼠标+航向ĥ旋转偏转), 转向→航向旋转→目标
        // 跟随旋转=正反馈闭环, ×交互刚度10/C-start 32rad/s = 原地自旋根源
        // (俯视Δ=0全在可视平面最明显); 状态机航点全部世界锚定(鼠标投影点/
        // 前方快照/鼠标侧方切向点), 与鱼航向零耦合=无反馈回路。
        bool evtW = (fishSteerW > 0.001 && fishSteerOrbit < 1.5)
                    || (bioThreatD < 1e8);
        // ★#9273(风主): 事件航点时长=逃出影响域所需距离(驱离半径围圈根治)
        // — 旧固定2s(maxSpdF×2≈180~240px)常小于影响半径, 鱼逃到半径
        // 边缘即脱靶回归=在驱离半径处围圈。改: 航点距离=当前鱼位到
        // "影响域外+缓冲"的差额 — 鼠标驱离逃出influenceR+30%; 威胁逃出
        // 感知圈(max(3×体长,90pxS))+50%; 下限2s保底冲刺段(距离=maxSpdF
        // ×dur, bioStepWp内换算格数, 60格上限天然钳)。
        float evtDurW = 2.0;
        if(evtW){
            float needPx = 60.0 * pxS;
            if(bioThreatD < 1e8){
                // 威胁: 逃出感知圈2倍(出圈后航点仍保持远距, 不贴边徘徊)
                needPx += max(max(3.0 * bioMyLen, 90.0 * pxS) * 2.0
                              - min(bioThreatD, 1e6),
                              max(3.0 * bioMyLen, 90.0 * pxS));
            } else {
                // 鼠标驱离: influenceR与检测端同式(|attract|×imgW/2×0.165
                // ×uMouseRadiusScale), 鱼距=屏面视线垂距(#2018同式)。
                // #9276(风主): 逃出**2倍影响半径**且出圈后保持恒定远距
                // (旧1.3×随鱼移动动态收缩=出圈即停=贴圈边徘徊根因)
                float imgW_E = uBoundsMax.x - uBoundsMin.x;
                float inflR_E = abs(fishMouseAttract) * imgW_E * 0.5
                              * ((fishMouseAttract < 0.0) ? 0.165 : 1.0)
                              * uMouseRadiusScale.x;
                vec2 toM_E = vec2(uMouse.x - pos.x,
                                  uMouse.y - (pos.y * fishViewCe
                                              - pos.z * fishViewSe));
                needPx += max(inflR_E * 1.7,
                              inflR_E * 2.0 - length(toM_E));
            }
            evtDurW = max(needPx / max(maxSpdF, 1.0), 2.0);
        }
        vec3 dirWpW = vel;
        if(fishSteerW > 0.001 && fishSteerOrbit < 1.5){
            // #2032: 事件航点方向=3D背离向(#2018视补偿链fishSteerDir2/Z,
            // 与力级/目标偏转同源; 旧xy平面z=0=鼠标驱离航点恒不向纵深逃)
            vec3 away3W = vec3(fishSteerDir2, fishSteerDirZ);
            float aL3W = length(away3W);
            if(aL3W > 1e-3) dirWpW = away3W / aL3W;
        } else if(bioThreatD < 1e8){
            dirWpW = -normalize(bioThreatDir + vec3(1e-5));
        }
        // ★#9270(风主): 吸引(夺食)全过程群游鱼脱离群游 — 走单鱼路径:
        // 每鱼独立四阶段夺食航点状态机(冲鼠标→越过头→绕行→循环)+单鱼
        // arrive-seek速度节奏, 不跟头鱼/不占群档/无编队锚点; 吸引结束后
        // 自动恢复群游(头鱼槽不释放, 成员靠近头鱼即重新入群)。
        // ★#9272R2(风主#9276钦定): 逃离**不解散群** — evtW时保持群游结构
        // (头鱼领航带整群逃, 成员跟随头鱼航点); 头鱼事件航点足够远
        // (evtDurW=逃出影响域+缓冲, 见evtW定义处)。
        if(!isSchool || attOn){
            // #9226(风主): 航点决策 — 目标=航点本身(逐帧seek朝航点), 到达后
            // 重新决策; 无3~6s时间窗口、无航向锁定。转向由seek朝航点自然
            // 产生(航点=速度×3~6s距离的长航段, 换点即长程自然转向)。
            targetF = pos;
            if(uBioGrid.x > 0.5 && bioInGrid){
                bool haveWpS = p.extra3.x < -1.5;
                int ipS = haveWpS ? int(-p.extra3.x - 1.0 + 0.5) : 0;
                int cellS = ipS - (ipS / 262144) * 262144;
                bool cellWpS = haveWpS && cellS >= 0 && cellS < 262144;
                vec3 wpS = cellWpS ? bioCellCenter(cellS) : pos;
                // 到达判定: 距航点 < max(速度×0.6s, 30pxS) → 重新决策
                float reachRS = max(length(vel) * 0.6, 30.0 * pxS);
                if(attOn){
                    // ★#2033: 夺食四阶段航点状态机(冲鼠标→越过头→绕行→循环)
                    // — 目标/转向完全由航点决策承载, 零连续场直改方向
                    vec2 toMA = vec2(uMouse.x - pos.x,
                                     uMouse.y - (pos.y * fishViewCe
                                                 - pos.z * fishViewSe));
                    float phA = clamp(p.extra3.y, 0.0, 3.0);
                    float t0A = (p.extra2.w > 0.0 && p.extra2.w <= time + 1.0)
                              ? p.extra2.w : 0.0;
                    float phN, t0N;
                    int cellA = attractWpCell(pos, vel, wpS, cellWpS, toMA,
                                              fishViewCe, fishViewSe, fishO3,
                                              seed, time, reachRS, phA, t0A,
                                              phN, t0N);
                    p.extra3.y = phN; p.extra2.w = t0N;
                    if(cellA >= 0){
                        p.extra3.x = -(float(cellA) + 1.0);
                        wpS = bioCellCenter(cellA);
                        cellWpS = true;
                    }
                } else {
                    if(p.extra3.y > 0.5) p.extra3.y = 0.0;   // 失活清态
                    if(!cellWpS || length(wpS - pos) < reachRS || evtW){
                        ivec3 ccS = ivec3(int(myCellBg & 63u),
                                          int((myCellBg >> 6u) & 63u),
                                          int((myCellBg >> 12u) & 63u));
                        float saltS = fract(sin((float(idx + 1u) * 17.13
                                                 + time * 1.7321) * 43758.5453))
                                      * 977.0 + seed * 78.233;
                        int pickS = bioStepWp(ccS, dirWpW, saltS, pos, boundsCnF, boundsExtF,
                                              diskWp, evtW ? maxSpdF : 0.0, evtW ? evtDurW : 0.0);
                        // #2032: 事件航点z=方向步进承载(朝鼠标/背离深度不被随机
                        // 稀释); 常规航点z=习性全域抽取
                        if(!evtW)
                            pickS = wpZhabit(pickS, altF, uBioGridMin, uBioGridMax, saltS);
                        // ★#9275: 常规航点避驱离圈(航点引群回圈边对冲根治)
                        pickS = wpAvoidMouse(pickS, fishMouseAttract,
                                             fishViewCe, fishViewSe, pxS);
                        p.extra3.x = -(float(pickS) + 1.0);
                        cellS = pickS;
                        cellWpS = true;
                        wpS = bioCellCenter(pickS);
                    }
                }
                if(cellWpS)
                    targetF = wpS;   // 目标=航点 → seek朝航点自然转向
            }
        } else {
            // === 群 #1749R2同构: 恒速行进锚点 + 锚速解析导数 + 编队槽位 ===
            // #9270: 清夺食相位残留(吸引期成员各自跑状态机会写extra3.y;
            // 恢复群游时归零, 下轮吸引从①重新起步)
            if(p.extra3.y > 0.5) p.extra3.y = 0.0;
            // 群体整体恒速行进不原地停留 — 锚点椭圆恒速(|v|无零点无折返),
            // 成员速度匹配锚速(移动编队控制, 见seek块)
            // #1776(风主#8343): vfxD编队紧凑度已删除 — 群游间距类型物理标定,
            // CPU强制windEnv.w=1.0, packMul恒1.0 (旧0.4~1.8滑条消费移除)
            float packMulF = 1.0;
            // 行进锚点: #1778R6(风主#8346-3"排成一条横线"根治) — 旧xz平面主椭圆
            // (y仅0.30·viewCos微波)→屏幕上锚点=水平线段往返+编队沿x拉长=横线。
            // 改xy双频Lissajous游走(x主频+黄金比0.618非公度副频y, 路径永不重复,
            // 每群按flockSeed异相) + z独立慢波(深度穿越近大远小保留);
            // ω自适应=锚速峰值≈0.55×巡航 ≤ 成员cap(1.12×) → 永不掉队。
            // #1955 v11: mask激活且域心在岸上(如mode0发射盒心在水面外)时,
            // Lissajous中心从域心钳到最近水点 — v17改**最近水点场查询**(CPU
            // BFS预计算, 一次texelFetch精确取深水点; 旧8向径向步进曾增到
            // 28步硬编码1456px, 窄水带45°射线整体漏检+图尺寸/缩放即失效,
            // 风主#8983/#8984)。钳制结果逐帧恒定(场静态)=锚点域零跳变,
            // 并把椭圆xy半径对折(域被拉向水域后收缩游走范围, 减少越岸概率)。
            vec2 ancC11 = boundsCnF.xy;
            float rShr11 = 1.0;
            if(inWaterF && waterAt3(ancC11) < 0.5 && waterFieldOk()){
                ancC11 = waterFieldAt(ancC11, true);   // 深水点(无深水域=任意水点)
                rShr11 = 0.5;
            }
            float RxF = max(boundsExtF.x * 0.55 * rShr11, 40.0*pxS);
            float RyF = max(boundsExtF.y * 0.55 * rShr11, 40.0*pxS);
            float RzF = max(boundsExtF.z * 0.60, 40.0*pxS);
            // 群的目标点. 方向=朝这个点, 由后面的 seek 去游. 侧视目标几乎在同一水深层.
            if(schoolShow){
                anchorF = boundsCnF;
                anchorVelF = vec3(0.0);
            } else {
                // 头鱼: 同种且本届. 死了换. 活着也按物种固定的 3~10 秒换一条.
                // 每物种独立槽[88+slot]: 多种类同时各有头鱼, 互不干扰.
                float termLen = mix(3.0, 10.0, fract(sin(float(bioSpecies) * 12.9898) * 43758.5453));
                uint termNow = uint(floor(time / termLen)) & 2047u;
                int shSlot = (bioSpecies <= 9)
                           ? int(bioSpecies)
                           : (bioSpecies >= 256 && bioSpecies <= 291
                              ? int(bioSpecies - 246) : -1);
                bool headOk = false;
                bool amHead = false;
                uint hid = 0u;
                uint curH = 0u;   // #9269: 提升到块外(成员到达航点夺槽CAS消费; shSlot<0恒0不可达)
                if(shSlot >= 0){
                curH = schoolHeads[shSlot];
                hid = curH & 0x1FFFFFu;
                uint termBits = curH >> 21;
                bool slotAlive = false;
                bool speciesOk = false;
                if(hid > 0u && hid <= uint(uMaxParticlesPhys)){
                    Particle hq = particles[hid - 1u];
                    if(hq.velLife.w > 0.0){
                        slotAlive = true;
                        uint tpQ = uint(hq.typeColor.x + 0.5);
                        bool aliasQ = (uBehaviorAlias[min(tpQ, 63u)] != tpQ);
                        uint spQ = aliasQ ? (256u + uint(clamp(hq.angVel.z, 0.0, 255.0)))
                                         : uint(clamp(int(hq.angVel.z + 0.5), 0, 9));
                        speciesOk = (spQ == bioSpecies);
                        if(speciesOk && termBits == termNow){
                            headOk = true;
                            schoolHeadPos = hq.posSize.xyz;
                            schoolHeadVel = hq.velLife.xyz;
                            schoolHaveHead = true;
                        }
                    }
                }
                bool expired = slotAlive && speciesOk && (termBits != termNow);
                bool stale = slotAlive && !speciesOk;   // 槽被异种占据: 无条件夺回
                if(!headOk && (!slotAlive || expired || stale)){
                    // 有同伴时旧头鱼不连任. 只剩自己才续任.
                    // #9274: 解散冷却期内禁止选举(3秒不组群); 到期槽仍空
                    // → 本门放行, 自然重建头鱼.
                    bool disbandCool = (schoolDisband > 0u)
                                       && (uint(time) < schoolDisband);
                    bool outgoing = (hid == idx + 1u);
                    if(!disbandCool && (!outgoing || bioNSame < 1)){
                        uint mine = (termNow << 21) | (idx + 1u);
                        atomicCompSwap(schoolHeads[shSlot], curH, mine);
                    }
                    curH = schoolHeads[shSlot];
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
                                bool aliasQ = (uBehaviorAlias[min(tpQ, 63u)] != tpQ);
                                uint spQ = aliasQ ? (256u + uint(clamp(hq2.angVel.z, 0.0, 255.0)))
                                                 : uint(clamp(int(hq2.angVel.z + 0.5), 0, 9));
                                if(spQ == bioSpecies){
                                    headOk = true;
                                    schoolHeadPos = hq2.posSize.xyz;
                                    schoolHeadVel = hq2.velLife.xyz;
                                    schoolHaveHead = true;
                                }
                            }
                        }
                    }
                }
                // ★#9274(风主): 头鱼速度低于脱群阈值(schoolFloor) → 解散鱼群
                // — 清头鱼槽(全员当帧转无头鱼分支: 自选航点+群游速度巡游)
                // +3秒组群冷却(schoolDisband=截止秒, 冷却期内选举禁止).
                // 全员同读槽头鱼速度→一致检测; CAS清槽多鱼并发仅首者胜
                // (余no-op无害). 头鱼受阻减速(满格/岸线)即失领航能力,
                // 解散各自疏散后3秒再重组.
                if(headOk && length(schoolHeadVel) < schoolFloor){
                    atomicMax(schoolDisband, uint(time + 3.0));
                    atomicCompSwap(schoolHeads[shSlot], curH, 0u);
                    headOk = false;
                    schoolHaveHead = false;
                }
                // #9275: 镜像到块级(迁移块头鱼受阻解散CAS消费)
                disbandSlot = shSlot;
                disbandCurH = curH;
                } // shSlot >= 0
                amHead = headOk && (hid == idx + 1u);
                if(amHead) schoolAmHead = true;
                // ★#9277(风主): 头鱼航点统一读取 — 任何原因脱群的鱼(落群/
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
                            schoolHeadWp = bioCellCenter(cellW);
                    }
                }
                // 邻格同种已入群: 入群判定(仅计数; #9269成员航点统一=头鱼
                // 航点, 旧临近鱼航点/航点拷贝收集已废).
                int nJ = 0;
                if(bioInGrid && !amHead){
                    ivec3 ccJ = ivec3(int(myCellBg & 63u),
                                      int((myCellBg >> 6u) & 63u),
                                      int((myCellBg >> 12u) & 63u));
                    for(int dzJ = -1; dzJ <= 1; dzJ++)
                    for(int dyJ = -1; dyJ <= 1; dyJ++)
                    for(int dxJ = -1; dxJ <= 1; dxJ++){
                        ivec3 ncJ = ccJ + ivec3(dxJ, dyJ, dzJ);
                        if(any(lessThan(ncJ, ivec3(0)))
                           || any(greaterThanEqual(ncJ, ivec3(BIO_DIM))))
                            continue;
                        uint ciJ = uint(ncJ.x) + 64u * (uint(ncJ.y) + 64u * uint(ncJ.z));
                        uvec4 idsJ = bioCells[ciJ].ids;
                        uvec4 infJ = bioCells[ciJ].info;
                        for(int sJ = 0; sJ < 4; sJ++){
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
                vec3 goalP = pos;
                bool haveGoal = false;
                if(amHead){
                    // #9226/#9231(风主): 头鱼航点决策 — 目标=航点, 到达后重新
                    // 决策; 事件(驱离/逃离) → 事件航点(最高速度挡位×2秒)
                    // #2033: 吸引=四阶段航点状态机(同单鱼, 方向唯一源=航点)
                    schoolJoin = true;
                    bool mouseEvtH = (fishSteerW > 0.001 && fishSteerOrbit < 1.5);
                    bool fleeEvtH = (bioThreatD < 1e8);
                    bool evtH = mouseEvtH || fleeEvtH;
                    vec3 dirWpH = vel;
                    if(mouseEvtH){
                        // #2032: 事件航点方向=3D背离向(同单鱼dirWpW, #2018
                        // 视补偿链fishSteerDir2/Z; 旧xy平面z=0同款纵深盲区)
                        vec3 away3H = vec3(fishSteerDir2, fishSteerDirZ);
                        float aL3H = length(away3H);
                        if(aL3H > 1e-3) dirWpH = away3H / aL3H;
                    } else if(fleeEvtH){
                        dirWpH = -normalize(bioThreatDir + vec3(1e-5));
                    }
                    bool haveWp = p.extra3.x < -1.5;
                    int ipH = haveWp ? int(-p.extra3.x - 1.0 + 0.5) : 0;
                    int cellH = ipH - (ipH / 262144) * 262144;
                    vec3 headWp = pos;
                    bool cellWp = haveWp && cellH >= 0 && cellH < 262144;
                    if(cellWp)
                        headWp = bioCellCenter(cellH);
                    float reachRH = max(length(vel) * 0.6, 30.0 * pxS);
                    if(attOn){
                        // ★#2033: 夺食四阶段航点状态机(头鱼决策, 成员跟随)
                        vec2 toMH = vec2(uMouse.x - pos.x,
                                         uMouse.y - (pos.y * fishViewCe
                                                     - pos.z * fishViewSe));
                        float phH = clamp(p.extra3.y, 0.0, 3.0);
                        float t0H = (p.extra2.w > 0.0 && p.extra2.w <= time + 1.0)
                                  ? p.extra2.w : 0.0;
                        float phN, t0N;
                        int cellAh = attractWpCell(pos, vel, headWp, cellWp, toMH,
                                                   fishViewCe, fishViewSe, fishO3,
                                                   seed, time, reachRH, phH, t0H,
                                                   phN, t0N);
                        p.extra3.y = phN; p.extra2.w = t0N;
                        if(cellAh >= 0){
                            p.extra3.x = -(float(cellAh) + 1.0);
                            headWp = bioCellCenter(cellAh);
                            cellWp = true;
                        }
                    } else {
                        if(p.extra3.y > 0.5) p.extra3.y = 0.0;   // 失活清态
                        if(!cellWp || length(headWp - pos) < reachRH || evtH){
                            if(bioInGrid){
                                ivec3 ccH = ivec3(int(myCellBg & 63u),
                                                  int((myCellBg >> 6u) & 63u),
                                                  int((myCellBg >> 12u) & 63u));
                                float saltH = fract(sin((float(idx + 1u) * 17.13
                                                         + time * 1.7321) * 43758.5453))
                                              * 977.0 + seed * 78.233;
                                // 头鱼步进方向=自身3D速度(常规)/事件方向(逃向)
                                int bestCell = bioStepWp(ccH, dirWpH, saltH, pos, boundsCnF, boundsExtF,
                                                         diskWp, evtH ? maxSpdF : 0.0, evtH ? evtDurW : 0.0);
                                // #2032: 事件航点z=方向步进承载; 常规航点z=习性全域抽取
                                if(!evtH)
                                    bestCell = wpZhabit(bestCell, altF, uBioGridMin, uBioGridMax, saltH);
                                // ★#9269(风主): 航点6邻格有同类 → 向前延伸重决策
                                bestCell = wpAvoidSameSpecies(bestCell, ccH, dirWpH, saltH,
                                                              evtH ? maxSpdF : 0.0, evtH ? evtDurW : 0.0,
                                                              bioSpecies, idx + 1u, pos, boundsCnF,
                                                              boundsExtF, diskWp, altF);
                                // ★#9275: 常规航点避驱离圈(避让同类延伸后兜底)
                                if(!evtH)
                                    bestCell = wpAvoidMouse(bestCell, fishMouseAttract,
                                                            fishViewCe, fishViewSe, pxS);
                                cellH = bestCell;
                                p.extra3.x = -(float(bestCell) + 1.0);
                                headWp = bioCellCenter(bestCell);
                                cellWp = true;
                            }
                        }
                    }
                    if(cellWp){
                        goalP = headWp;
                        haveGoal = true;
                    }
                } else if(headOk && length(vel) < schoolFloor){
                    // 低于群游下限=落群: 不跟邻居, 加速追赶群去向。
                    // #9277(风主): 目标=头鱼航点(旧=头鱼当前位置, 追移动
                    // 靶永远追不上; 航点=汇合点)。
                    // #9278(风主): 自己被驱离 → 背离远点(驱离必须对
                    // 所有鱼生效, 头鱼位置可能在圈边=无效)。
                    schoolJoin = false;
                    schoolToHead = true;
                    goalP = (dot(schoolHeadWp, schoolHeadWp) > 1.0)
                          ? schoolHeadWp : schoolHeadPos;
                    if(fishSteerW > 0.001 && fishSteerOrbit < 1.5)
                        goalP = pos + dirWpW * max(maxSpdF * evtDurW, 200.0);
                    haveGoal = true;
                } else if(headOk && nJ > 0){
                    // 入群: 目标=头鱼航点(逐帧跟随, seek自然转向; 无航向锁定)
                    // #9269(风主): 已入群成员跟随航点统一=头鱼航点 — 旧"头鱼
                    // 航点无效时 fallback 临近鱼航点(folWp)"废除(临近鱼航点
                    // =群内目标分裂源); 头鱼暂无有效航点(瞬态)追头鱼当前位置。
                    schoolJoin = true;
                    Particle hqF = particles[hid - 1u];
                    bool gotH = false;
                    if(hqF.extra3.x < -1.5){
                        int ipF = int(-hqF.extra3.x - 1.0 + 0.5);
                        int cellF = ipF - (ipF / 262144) * 262144;
                        if(cellF >= 0 && cellF < 262144){
                            vec3 wpH = bioCellCenter(cellF);
                            if(bioWpInside(wpH, boundsCnF, boundsExtF, diskWp)
                               && !(uWaterMaskActive > 0.5 && waterAt3(wpH.xy) < 0.5)){
                                // ★#9269(风主): 到达头鱼航点 → 夺槽切换为头鱼
                                // + 立即重新决策航点(轮流领航; CAS失败=他人
                                // 先到, 本帧继续跟随)
                                float reachRJ = max(length(vel) * 0.6, 30.0 * pxS);
                                bool takeOver = false;
                                if(length(wpH - pos) < reachRJ && bioInGrid){
                                    uint mineJ = (termNow << 21) | (idx + 1u);
                                    if(atomicCompSwap(schoolHeads[shSlot], curH, mineJ) == curH){
                                        // 新头鱼航点决策: 常规沿自身速度/事件沿
                                        // 逃向(同头鱼链, 含6邻格同类避让延伸)
                                        ivec3 ccJ2 = ivec3(int(myCellBg & 63u),
                                                           int((myCellBg >> 6u) & 63u),
                                                           int((myCellBg >> 12u) & 63u));
                                        float saltJ2 = fract(sin((float(idx + 1u) * 17.13
                                                                  + time * 1.7321) * 43758.5453))
                                                     * 977.0 + seed * 78.233;
                                        int pickJ2 = bioStepWp(ccJ2, dirWpW, saltJ2, pos, boundsCnF,
                                                               boundsExtF, diskWp,
                                                               evtW ? maxSpdF : 0.0, evtW ? evtDurW : 0.0);
                                        if(!evtW)
                                            pickJ2 = wpZhabit(pickJ2, altF, uBioGridMin, uBioGridMax, saltJ2);
                                        pickJ2 = wpAvoidSameSpecies(pickJ2, ccJ2, dirWpW, saltJ2,
                                                                    evtW ? maxSpdF : 0.0, evtW ? evtDurW : 0.0,
                                                                    bioSpecies, idx + 1u, pos, boundsCnF,
                                                                    boundsExtF, diskWp, altF);
                                        // ★#9275: 常规航点避驱离圈
                                        if(!evtW)
                                            pickJ2 = wpAvoidMouse(pickJ2, fishMouseAttract,
                                                                  fishViewCe, fishViewSe, pxS);
                                        p.extra3.x = -(float(pickJ2) + 1.0);
                                        goalP = bioCellCenter(pickJ2);
                                        haveGoal = true;
                                        gotH = true;
                                        takeOver = true;
                                        // 本帧即头鱼状态(下方paceSp锁巡游档/
                                        // 模锁消费schoolAmHead)
                                        amHead = true;
                                        schoolAmHead = true;
                                    }
                                }
                                if(!takeOver){
                                    // ★#9278(风主): 成员自己被驱离(圈内
                                    // fishSteerW>0) → 目标=自己的背离远点
                                    // (evtDurW同款2R距离) — 头鱼在圈外时
                                    // evtH=false其航点不在逃逸向, 傻跟=
                                    // 驱离对成员无效; 各自背离向≈同向
                                    // (背离同一鼠标)=群方向一致不散。
                                    if(fishSteerW > 0.001 && fishSteerOrbit < 1.5){
                                        float needPx8 = max(maxSpdF * evtDurW, 200.0);
                                        goalP = pos + dirWpW * needPx8;
                                    } else {
                                        goalP = wpH;
                                    }
                                    p.extra3.x = hqF.extra3.x;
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
                } else if(headOk){
                    // 未入群: 目标=头鱼航点(每帧更新)。
                    // #9277(风主): 旧=头鱼当前位置(追移动靶)。
                    // #9278(风主): 自己被驱离 → 背离远点。
                    schoolJoin = false;
                    schoolToHead = true;
                    goalP = (dot(schoolHeadWp, schoolHeadWp) > 1.0)
                          ? schoolHeadWp : schoolHeadPos;
                    if(fishSteerW > 0.001 && fishSteerOrbit < 1.5)
                        goalP = pos + dirWpW * max(maxSpdF * evtDurW, 200.0);
                    haveGoal = true;
                } else if(uBioGrid.x > 0.5 && bioInGrid){
                    // 本物种暂无头鱼(换届竞争帧): 自选航点巡游, 不站桩.
                    bool haveWpL = p.extra3.x < -1.5;
                    int ipL = haveWpL ? int(-p.extra3.x - 1.0 + 0.5) : 0;
                    int cellL = ipL - (ipL / 262144) * 262144;
                    bool cellWpL = haveWpL && cellL >= 0 && cellL < 262144;
                    vec3 wpL = cellWpL ? bioCellCenter(cellL) : pos;
                    float reachRL = max(length(vel) * 0.6, 30.0 * pxS);
                    if(!cellWpL || length(wpL - pos) < reachRL || evtW){
                        ivec3 ccL = ivec3(int(myCellBg & 63u),
                                          int((myCellBg >> 6u) & 63u),
                                          int((myCellBg >> 12u) & 63u));
                        float saltL = fract(sin((float(idx + 1u) * 17.13
                                                 + time * 1.7321) * 43758.5453))
                                      * 977.0 + seed * 78.233;
                        int pickL = bioStepWp(ccL, dirWpW, saltL, pos, boundsCnF, boundsExtF,
                                              diskWp, evtW ? maxSpdF : 0.0, evtW ? evtDurW : 0.0);
                        // #2032: 事件航点z=方向步进承载; 常规航点z=习性全域抽取
                        if(!evtW)
                            pickL = wpZhabit(pickL, altF, uBioGridMin, uBioGridMax, saltL);
                        // ★#9275: 常规航点避驱离圈(无头鱼自巡游同避)
                        pickL = wpAvoidMouse(pickL, fishMouseAttract,
                                             fishViewCe, fishViewSe, pxS);
                        p.extra3.x = -(float(pickL) + 1.0);
                        cellL = pickL;
                        cellWpL = true;
                        wpL = bioCellCenter(pickL);
                    }
                    if(cellWpL){
                        goalP = wpL;
                        haveGoal = true;
                    }
                }
                if(schoolToHead && haveGoal){
                    vec3 toG = goalP - pos;
                    float dG = length(toG);
                    float spdG = schoolPace * 1.5;
                    vec3 dirS = (dG > 1.0) ? (toG / dG) : vel;
                    float dlS = length(dirS);
                    anchorVelF = (dlS > 0.5) ? (dirS / dlS) * spdG : vec3(0.0);
                    anchorF = goalP;
                } else if(haveGoal){
                    // #9226: 目标=航点(逐帧seek朝航点自然转向; 无航向锁定)
                    vec3 toG = goalP - pos;
                    float dG = length(toG);
                    vec3 dirS = (dG > 1.0) ? (toG / dG) : vel;
                    float dlS = length(dirS);
                    anchorVelF = (dlS > 0.5) ? (dirS / dlS) * schoolPace : vec3(0.0);
                    anchorF = goalP;
                } else {
                    anchorVelF = vec3(0.0);
                    anchorF = pos;
                }
                if(schoolToHead)
                    paceSp = max(paceSp, schoolPace * 1.5);
                // 头鱼: 已入群, 不落群, 速度锁在巡游档.
                // #9279: schoolPace已统一(去wobSp)=头鱼恒群速, 不再领跑脱群
                if(amHead){
                    schoolJoin = true;
                    schoolToHead = false;
                    paceSp = schoolPace;
                }
            }

            // === #1790R4(风主#8400/#8402): 群锚点鼠标统一导向(行为目标级) ===
            // 锚点=群的家基地: 旧版锚点无视鼠标 — 驱散时槽位弹簧把躲开的
            // 成员拉回原锚点=整群缩团对抗驱散; 吸引时锚点仍在发射区游走
            // =偏离鼠标漂移团。改锚点纯函数偏移(全体成员同值=编队一致,
            // 无状态无速度/位置硬改; 下游黄金收缩仍把锚点钳在水内):
            //   吸引: 锚点向鼠标60%滑移(鼠标进入1.6R范围线性渐入)
            //         → 群团以鼠标位置为中心;
            //   驱散: 锚点被推离至1.5R外(线性连续) → 整群让位被驱离。
            // R=|发射器attract|×图宽/2(与per-fish影响半径同式, 负值×0.165同缩#9276,
            // #1867: ×uMouseRadiusScale.x与per-fish影响半径同步缩放)。
            if(isSchool && !schoolShow && abs(fishMouseAttract) > 0.001){
                float RAnc = abs(fishMouseAttract)
                           * (uBoundsMax.x - uBoundsMin.x) * 0.5
                           * ((fishMouseAttract < 0.0) ? 0.165 : 1.0)
                           * uMouseRadiusScale.x;
                vec2 anchP6 = anchorF.xy;
                // #2018(风主#9142): 锚点视补偿 — aDv.y=光标屏y−锚点视投影y
                // (锚点自身y/z经Rx(Δ); 旧fishMouseCpS.y为per-particle补偿值,
                // 混入本粒子z=锚点域错位)。Δ=0时≡旧fishMouseCpS-anchP6零回归。
                vec2 aDv = vec2(fishMouseCpS.x - anchP6.x,
                                uMouse.y - (anchP6.y * fishViewCe
                                            - anchorF.z * fishViewSe));
                float aD = length(aDv);
                if(aD > 1.0){
                    if(fishMouseAttract > 0.0){
                        float pullA = clamp(1.0 - aD / max(RAnc * 1.6, 1.0),
                                            0.0, 1.0);
                        anchorF += vec3(aDv, 0.0) * (0.6 * pullA);
                    } else {
                        float pushA = max(0.0, RAnc * 1.5 - aD);
                        anchorF -= vec3(aDv, 0.0) / aD * pushA;
                    }
                }
            }

            // 编队槽位: seed派生稳定成员编号 (0..31)
            memberFF = fract(sin(seed * 0.7193) * 43758.5453);
            memberN = int(memberFF * 31.0);
            // 体型系数 (鱼mesh全长 = size×spScale×1.75, 编队间距按体型)
            // #1784新表: 群槽=成员物种dup(5小鱼/6大鱼/7锦鲤/8鲑鱼/9洄游鲑)
            float spScaleF;
            {
                float spSF[10] = float[10](1.00,3.00,5.00,5.00,4.00,1.00,3.00,5.00,4.00,4.00);
                spScaleF = spSF[fsv];
            }
            spacing = max(26.0 * pxS, size * 0.5) * packMulF;

            // === #1800(风主#8413-4): 群锚点岸界让行 — 鱼群(非逆风侧洄游模式)
            // 被水岸阻挡时整体转向(行为驱动: 只改锚点目标, 不硬改成员位置/速度) ===
            // 根因: 锚点是无状态Lissajous游走, 游上陆地后各成员目标被黄金收缩
            // 拉向"各自位置方向的首个水点"=全贴在岸线上 → 全群在mask边界排成
            // 一条线。修: 锚点接近/越过岸线(mask值<0.85)时, 沿mask梯度(指向
            // 水内法向)连续偏移锚点 — 锚点沿解析路径滑过岸段期间有效锚位贴水
            // 内侧滑行, 成员seek偏移后锚点=全群整体转向绕岸; 梯度退化(深陆)
            // 时8向探测最近水向; 偏移量钳在活动域内(不把锚点推出鱼域); 锚速
            // 顺带衰减(×(1-0.6·margin))抑制"冲向岸"的解析速度偏置。
            // 平滑性: margin=smoothstep(0.85,0.55,w)在blur mask上是连续场,
            // 偏移随锚点移动连续变化=无逐帧跳变(转向弧线自然)。
            // #1955 v6: 判定从锚点自身mask值→锚点±群半径4向最小值 — 旧版只
            // 保证锚点贴缘(0.85带), 槽位圈(60条约4.4×spacing≈176px)半侧伸出
            // 水界→外围成员seek岸上槽位出界→目标收缩贴边排竖线(实测11/60钉
            // x≈-1195缘线)。Rg=5×spacing≥群散布半径, 4向最小值<0.85=任一侧
            // 岸线进入群圈=提前让行, 为槽位圈留出水内余量; 梯度方向仍用锚点
            // 自身梯度(水内法向)。
            if(inWaterF && !schoolShow && waterAt3(anchorF.xy) < 0.5){
                float RgA4 = spacing * 5.0;
                float wA4 = min(min(waterAt3(anchorF.xy + vec2(RgA4, 0.0)),
                                    waterAt3(anchorF.xy - vec2(RgA4, 0.0))),
                                min(waterAt3(anchorF.xy + vec2(0.0, RgA4)),
                                    waterAt3(anchorF.xy - vec2(0.0, RgA4))));
                float mgn4 = smoothstep(0.85, 0.55, wA4);   // 0=深水, →1=近岸/上岸
                if(mgn4 > 0.001){
                    float dS4 = max(size * 0.875 * spScaleF, 24.0 * pxS);
                    vec2 g4 = vec2(
                        waterAt3(anchorF.xy + vec2( dS4, 0.0))
                      - waterAt3(anchorF.xy + vec2(-dS4, 0.0)),
                        waterAt3(anchorF.xy + vec2(0.0,  dS4))
                      - waterAt3(anchorF.xy + vec2(0.0, -dS4)));
                    vec2 n4 = vec2(0.0);
                    if(dot(g4, g4) > 1e-6){
                        n4 = normalize(g4);                  // 指向水深增大=离岸向
                    } else {
                        // 梯度退化(深陆全0/开阔水域全1不进本分支): 指向最近
                        // 水点(#1955 v17 场查询替代8向径向步进 — 窄水带45°
                        // 射线漏检+52px步长硬编码已根除); 无水场=不偏移
                        // (下游域心收缩+回水兜底)
                        if(waterFieldOk())
                            n4 = normalize(waterFieldAt(anchorF.xy, false)
                                           - anchorF.xy + vec2(1e-4));
                    }
                    if(dot(n4, n4) > 1e-6){
                        // #1955 v10/v11(软边趋势): 偏移=沿离岸向**连续投影**到
                        // 0.85等值线内侧 — 步进24px(≈mask软边半宽: blur软边=
                        // 7/256图宽, RT2560≈70px全宽/35px半宽)×8步=192px近岸带;
                        // 等值点随锚点连续变化=零跳变。步进全<0.85(岸深>192px)
                        // =取最大偏移, 域心级错位由上方v11域心水内化根除, 深陆
                        // 残余由回水块兜底(罕见)。
                        float wRef4 = 0.85;
                        float stp4 = 24.0;
                        float wPr4 = wA4;
                        bool prOk4 = false;
                        for(int kP4 = 1; kP4 <= 8; kP4++){
                            vec2 pT4 = anchorF.xy + n4 * (stp4 * float(kP4));
                            float wT4 = waterAt3(pT4);
                            if(wT4 >= wRef4){
                                float tI4 = (wRef4 - wPr4) / max(wT4 - wPr4, 1e-4);
                                float dI4 = stp4 * (float(kP4 - 1) + clamp(tI4, 0.0, 1.0));
                                anchorF.xy += n4 * dI4;
                                prOk4 = true;
                                break;
                            }
                            wPr4 = wT4;
                        }
                        if(!prOk4) anchorF.xy += n4 * (stp4 * 8.0);
                        // 偏移钳在活动域内 (mode4=位置圆盘内接方, mode1/2=发射盒)
                        anchorF.xy = clamp(anchorF.xy,
                                           boundsCnF.xy - boundsExtF.xy * 0.98,
                                           boundsCnF.xy + boundsExtF.xy * 0.98);
                        anchorVelF.xy *= 1.0 - 0.6 * mgn4;
                    }
                }
                // === #1802(风主#8416"排成V字"根治第二链): 锚点域心黄金收缩 ===
                // 让行push有限(200pxS/6×spacing), 锚点Lissajous游走域(Rx=0.55×
                // boundsExt)常大于水域时让行后仍在岸上(waterAt3<0.5) → 下游
                // 目标黄金收缩逐鱼把成员压在岸线=全群贴岸排成岸线形状(V形湾
                // →V字队形, 模拟实证755×2px)。修: 域心→锚点方向黄金收缩
                // (0.75^k×8步)到水内=锚点恒贴岸内侧游走(沿岸巡游生态), 群槽位
                // 以水内锚点为基散布。全败(域心也深陆/路径无水)保持让行位置
                // (下游目标收缩兜底)。参考点=域心(非旧逐鱼pos版—见下方死代码
                // 删除注记), 全员一致=编队整体绕岸不打架。
                if(waterAt3(anchorF.xy) < 0.5){
                    vec2 toA8 = anchorF.xy - boundsCnF.xy;
                    bool okA8 = false;
                    // #1955 v8: 收缩取路径上水值最大点(非首个≥0.5点) — 首个
                    // 0.5点=水面边界, 锚点恒贴边→群槽位圈半侧出界=成员全方位
                    // 贴边徘徊(RT2560实测82~90%不收敛)。最大值点=路径最深处,
                    // 锚点沉入水内为槽位圈(Rg=5×spacing)留出余量。
                    float bWA8 = -1.0; vec2 bestA8 = anchorF.xy;
                    for(int kA8 = 0; kA8 < 8; kA8++){
                        float tA8 = pow(0.75, float(kA8 + 1));
                        vec2 pA8 = boundsCnF.xy + toA8 * tA8;
                        float wA8 = waterAt3(pA8);
                        if(wA8 > bWA8){ bWA8 = wA8; bestA8 = pA8; }
                    }
                    if(bWA8 >= 0.5){
                        anchorF.xy = bestA8;
                        okA8 = true;
                    }
                    // #1915-R2(风主"鱼群角落/边缘聚集"): 收缩全败(域心深陆, 如
                    // mode0域心=世界域心恰在桥/岛上)→旧版保持让行位置=锚点滞留
                    // 图外岸区=群目标恒在图外=鱼贴边堆积根源(实测mode0 35%贴边,
                    // x=-532精确钳位带)。修: 拉回最近深水点(#1955 v17 场查询
                    // 替代8向径向步进深水优先重走 — 同深水化理由且无漏检)。
                    if(!okA8 && waterFieldOk()){
                        anchorF.xy = waterFieldAt(anchorF.xy, true);
                    }
                }
            }

            // === 分离力 (飞鸟邻域扫描同构; 只防撞不聚拢) ===
            // #1790R3(风主#8400"大鱼群过于集中成团, 平均间距应1/2身长"):
            // 分离半径0.6×size(≈0.34身长)→0.875×size(=0.5×全长size·1.75·
            // spScale)=平衡间距≈半身长; 增益300→340压过槽位弹簧聚拢分量。
            // #1915: 网格开启时分离力由下方统一网格力块承担(跨发射器/跨物种/
            // 含非编队单鱼=防重叠强化); 本O(N²)扫描保留为 uBioGrid.x=0 回退路径。
            if(uBioGrid.x < 0.5){
                float sepRadF = max(size * 0.875 * spScaleF, 10.0 * pxS) * packMulF;
                vec3 sepF = vec3(0.0);
                int nSd = 0;
                int spanS = int(uFrameParams.y);
                if(spanS > 4096) spanS = 4096;
                for(int k = 0; k < spanS; k++){
                    if(k == int(idx)) continue;
                    Particle q = particles[k];
                    if(q.velLife.w <= 0.0) continue;
                    // #1873R3 动态类型: 邻居含行为域6的动态类型(查表, 零硬编码)
                    if(uBehaviorAlias[min(uint(q.typeColor.x), 63u)] != 6u) continue;
                    // #1784: typeColor.y=渲染texIdx(62-66, cs_emit映射)而非shapeParam
                    // — 锦鲤群成员红(64)/金(65)随机混合必须互不分离: 判定放宽为
                    // 渲染物种域62-66内(|diff|<5.5)+同发射器(群归属由发射器区分)
                    // #1873R3: 动态类型own-domain槽段=同类型鱼互相分离(混养合理)
                    if(abs(q.typeColor.y - p.typeColor.y) > 5.5) continue;  // 同群渲染域
                    if(abs(q.extra.y - p.extra.y) > 0.5) continue;          // 同发射器
                    vec3 dqF = q.posSize.xyz - pos;
                    float d2F = dot(dqF, dqF);
                    if(d2F < sepRadF*sepRadF && d2F > 1e-3){
                        float dF = sqrt(d2F);
                        sepF -= dqF * ((1.0 - dF/sepRadF) / max(dF, 0.5));
                        nSd++;
                    }
                    if(nSd > 23) break;   // 飞鸟式截断
                }
                accel += sepF * 340.0;
            }

            // === 编队槽位 (鱼群特有形态: 饵球/纺锤; 飞鸟槽位+锚点架构) ===
            // 行进向=锚速方向(编队长轴恒与群行进一致, 真洄游语义)
            // #1784: 小鱼群(5)=饵球; 大鱼群/锦鲤群/鲑鱼群(6/7/8)=松散纺锤;
            //        洄游群(9)flock0永不入isSchool — 旧海豚侧展分支删除
            // ★#1984: type6侧视带槽位显示面 — 编队前向/横向取锚速显示面
            // 分量(fwd=(vx,vz), lat⊥), 纵深偏移轴换y(原z=显示竖直会撕裂
            // 阵形); 俯视原(x,y)面零回归。
            vec2 fwdF2 = anchorVelF.xy;
            float fwdLenF = length(fwdF2);
            fwdF2 = (fwdLenF > 0.5) ? fwdF2 / fwdLenF : vec2(1.0, 0.0);
            vec2 latF2 = vec2(-fwdF2.y, fwdF2.x);
            // 槽位贴在锚的航向上, 慢漂交换位置. 不绕锚转圈.
            float colF = fract(sin(seed * 12.9898) * 43758.5453);
            float rowF = fract(sin(seed * 78.233) * 24634.634);
            float alongF = (rowF - 0.5) * spacing * (fsv == 5 ? 1.6 : 2.4);
            float wideF = (colF * 2.0 - 1.0) * spacing * (fsv == 5 ? 1.4 : 2.0);
            vec2 driftF = vec2(sin(time * 0.23 + seed * 6.1),
                               cos(time * 0.19 + seed * 4.7)) * spacing * 0.45;
            vec3 slot8 = vec3(fwdF2 * alongF + latF2 * wideF + driftF,
                              (fract(sin(seed * 4.1) * 917.1) - 0.5) * spacing * 0.35);
            targetF = anchorF;
        }

