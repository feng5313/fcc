// ============================================================================
// [cs_physics·species/fish/f4_seek_integrate.hlsl] 鱼群(type6)④: 特写静态/出水回水/越域目标回返/Reynolds arrive-seek/软推回水/追赶力/二次积分/3D转弯限幅/速度钳/3D航向状态机
// (DX11译自 glsl/particle/physics/species/fish/f4_seek_integrate.glsl)
// 管线位置: main()体
// ============================================================================
        // === Reynolds速度匹配转向 (飞鸟核心同构) ===
        // 期望速度=巡航×目标方向(单鱼arrive近目标减速) 或 锚速+槽位恢复(群),
        // 比例控制器alignK收敛 → 转向率有界=平滑弧线, 速度方向恒连续可微
        float yawStepF = 0.0;   // 本帧偏航步进(尾摆beatE转弯响应消费)
        // 机动需求=EMA目标与当前头的角差|dF|(限幅前, 转身全程持续高值) —
        // 限幅后yawStep被ω钳制约束+掉头减速v↓→kinC↓, |yawStep|/dt与频率
        // kinC双崩=慢速转身时尾鳍几乎不动; 摆尾激励与限幅后角速度解耦,
        // 由目标角差驱动=转身必见大幅快摆。⚠须声明于fishStatic块外
        // (航向块else内赋值, 尾摆块消费 — 跨块同层可见)。
        float turnNavF = 0.0;
        // 行为级掉头激励 — vel与期望速度velDes的真实夹角(180°掉头cos=-1
        // 满档)直通尾摆; turnNavF=|dF|/0.8是EMA目标残差(EMA τ0.13s+trust²
        // 双重磨平, 峰值低且滞后半程)。seek块内更新, 尾摆块消费
        // (跨块同层可见, 同turnNavF声明语义)。
        float turnSeekF = 0.0;
        // 期望航向(3D)与转弯激励(带符号: 3D转向角速度的行为平面法线z投影)
        float3 turnAim3D = float3(0.0, 0.0, 0.0);
        bool turnAimOn = false;
        float turnPhase = -1.0;
        float turnOmegaF = 0.0;
        if(fishStatic){
            // 特写静态锁定: 位置/速度冻结+头朝屏幕右(侧影展示)
            vel = float3(0.0, 0.0, 0.0);
            yawVel = -1.5707963; pitchVel = 0.0; rollVel = 1.0;
            roll = 0.0; pitch = 0.30;
        } else {
            // #2210 水流: 本帧在水内(下方自杀块赋值) — 平流门控
            bool inWaterCur6 = false;
            // 鱼每帧检测自身是否在水面内, 不在水面(裸mask<0.5, 图外=0自动含)
            // →立刻自杀淡出(life快速衰减~0.4s, 走统一死亡回收) — 终极兜底,
            // 任何漏网(出生异常/游出/瞬态)都活不过一帧检测; 软边带0.5~0.95
            // 不算"水面外"(保留拉回深水的活动自由度)。特写(fishStatic)/
            // 展台(schoolShow)语义豁免。
            // ⚠改本地life变量(块尾写回p.velLife=vec4(vel,life)) — 直改
            // p.velLife.w会被写回覆盖。
            // 水面线框下部画出图外→栅格化图底blur尾<0.5→追到线框下部意图
            // 水域的鱼会被误杀。图边带14px内(waterAt3同款dE语义)豁免自杀 —
            // 贴边由0.95判定拉回深水(不滞留), 线框画入图内的意图水域不误杀。
            {
                // 判定域=屏幕(视投影位置) — 与渲染所见一致
                float2 scrSu = fishScrXY(pos, fishViewCe, fishViewSe);
                float2 rHSu; float2 lSu = maskLocal19(scrSu, rHSu);
                float dESu = min(rHSu.x - abs(lSu.x), rHSu.y - abs(lSu.y));
                float wSu = waterAt3Scr(scrSu);
                // #2210 水流门控: 在水内(软判定, 图边放行带=水面延续)
                // — 平流只对水中鱼生效(岸/图外无水力)
                inWaterCur6 = wSu > 0.5;
                bool edgeSu = dESu < 14.0 && wSu > 0.25; // 贴边+非深陆
                // 图外判定共用(lSu/rHSu同源, 回水块outWF21复用)
                bool outsideImgSu = abs(lSu.x) > rHSu.x || abs(lSu.y) > rHSu.y;
                // #2210 顺流出图销毁: 水流激活时图外即杀(绕过edgeSu贴边
                // 豁免与图外钳制采样 — 下游边texel是水则waterMaskAt>0.5
                // 永不kill, 鱼无限外漂; 生态闭环: 出图杀→源头补发)
                bool flowKillSu = flowOnF && outsideImgSu;
                // 淡出速率20×dt(0.15s衰完) — 视觉"游出即消失"(1秒级视觉
                // 延迟主体=淡出动画时长)。kill值=waterMaskAt(图外UV钳制采
                // 边缘texel): 斜视驱离冲出图底的鱼贴边=水不kill, 由回水块
                // 拉回(#9951曾改waterAt3Scr图外=岸即杀 — 屏y≠plane y误诊,
                // 实际鱼从未图外滞留, 即杀让冲出图底的鱼消失而非游回=有害)。
                if(wmOn6 && !schoolShow
                   && (flowKillSu || (!edgeSu && waterMaskAt(scrSu) < 0.5))){
                    life *= max(0.0, 1.0 - 20.0 * dt);
                    vel *= 0.85;   // 淡出期快速减速
                }
            }
            // 出水鱼全速返水 — arrive减速使岸上鱼7~30px/s磨蹭, mask场景
            // 出水鱼巡航×1.6直到入水(行为级赶回; 深水场点目标=一次直线
            // 冲刺回河)。outWF21布尔下放seek块消费(群游全速回归/单鱼
            // arrive豁免)。
            // waterAt3图外=贴边最近点求值(图边放行语义, 贴水边=水)→图外鱼
            // 恒判"在水"=游出图的鱼不回水滞留图边。图外(局部坐标超mask
            // 矩形)显式视为水外触发回水 — waterFieldAt的clamp贴边cell场点
            // =图内最近水, 拉回方向正确; 图内判定改裸mask值(waterMaskAt<
            // 0.5, 去掉waterAt3的图边14px软边赦免 — 赦免带内鱼被视为
            // "在水"不回水=贴图边徘徊)。
            // 新生鱼恒向巡游直线四散, 出水后即拉回+下限提速保证回水收敛。
            float2 scrW21 = fishScrXY(pos, fishViewCe, fishViewSe);
            float2 rHW21o; float2 lW21o = maskLocal19(scrW21, rHW21o);
            bool outsideImg21 = abs(lW21o.x) > rHW21o.x || abs(lW21o.y) > rHW21o.y;
            // ①洄游鱼(mode3)出水同样回水(洄游的顺流穿越由入水后行为恢复,
            // 水域约束优先于物种语义);
            // ②判定阈值0.75 — blur软带(0.5~0.99)的贴岸/贴缘徘徊鱼全部
            // 纳入回水, 回水目标=场深水点(实心内) — 与出生实心0.99对齐
            // (出生禁软边, 活动同样不留软边)。
            bool outWF21 = wmOn6 && !schoolShow
                           && (outsideImg21 || waterMaskAt(scrW21) < 0.75)
                           && waterFieldOk()
                           // #2210 顺流豁免: 水流>maxSpd(顶不住)=被冲走鱼的
                           // 生态循环(平流推出图→自杀块销毁→源头补发), 回水
                           // 6×maxSpd拉回与平流对抗=边界秒级往复乒乓=疯狂
                           // 抖动。flow≤maxSpd(顶得住)不豁免: 鱼有能力逆流
                           // 游回深水, 回水语义不变。禁用dot(vel,flow)方向
                           // 判定 — 巡航鱼转向使dot帧级翻转=豁免开关抖动。
                           && !(flowOnF && length(flowPx3) > maxSpdF);
            if(outWF21){
                // 回水下限=绝对180px/s(不随pxS缩水; ≈1.5s回200px,
                // 视觉"立即回水")
                maxSpdF = max(maxSpdF * 1.6, 180.0);
                // 出水期力级替换 — accel=
                // 6×maxSpd向水(场最近深水点)+切向30%保留, 对抗分量丢弃。
                // 全软带硬替换会力阶跃(边缘方向/弯曲跳变) → 阈值取水线
                // 0.75且力按水深渐入(0.75→0.35满档,
                // 出图恒满档); 软带(0.75~0.95)由航点水前视提前换向平滑承载。
                // 回水向量=屏幕系(场点-视投影位置), 经fishScrDir3逆映射
                // 平面3D方向(含z分量=保持深度层自然回归)。
                float mW21 = waterMaskAt(scrW21);
                float2 toWV = waterFieldAt(scrW21, true) - scrW21;
                float twV = length(toWV);
                if(twV > 1.0){
                    float3 dirWV3 = fishScrDir3(toWV, fishViewCe, fishViewSe) / twV;
                    float3 aTanV = accel - dirWV3 * dot(accel, dirWV3);
                    float kW21 = outsideImg21 ? 1.0 : smoothstep(0.75, 0.35, mW21);
                    accel = lerp(accel,
                                 dirWV3 * (maxSpdF * 6.0) + aTanV * 0.3,
                                 kW21);
                }
            }
            // === 越域目标回返: 目标驱动, 替代硬位钳 ===
            // 出域鱼的目标=域内最近点(0.9×余量), seek行为转向回域; 回域后
            // 航点系统自然接管。mode3洄游恒向穿越/展台豁免; mask场景mode2
            // 的xy由水面域承载(只回z)。
            // 逃离期豁免 — 轴向clamp把边界鱼目标钉到角落(连续点击驱离=
            // 全群四角排队抖动); 逃离目标=事件航点(bioStepWp界内截断+
            // 边缘内推已保证界内)。
            // 越域目标回返(无航点兜底): 有存储航点的鱼由航点带回
            // (覆写=身后最近点→擦边掉头乒乓, 同f2出格回返修复)
            if(fishModeF != 3 && !schoolShow && !fleeAll6
               && p.extra3.x >= -1.5){
                float zCnG = (uBioGridMin.z + uBioGridMax.z) * 0.5;
                float halfZG = max((uBioGridMax.z - uBioGridMin.z) * 0.5, 1.0);
                if(diskWp > 0.5){
                    float2 relDR = pos.xy - boundsCnF.xy;
                    float rlDR = length(relDR);
                    if(rlDR > diskWp * 0.98){
                        float2 inDR = (rlDR > 1.0) ? relDR / rlDR : float2(1.0, 0.0);
                        // z保持鱼当前深度(拉回域心=圆盘
                        // 模式深度抑制), 盘外只回xy盘
                        targetF = float3(boundsCnF.xy + inDR * diskWp * 0.90, pos.z);
                    }
                } else {
                    float3 relBR = pos - boundsCnF;
                    float3 limBR = boundsExtF * 0.98;
                    bool maskXYR = (fishModeF == 2 && inWaterF);
                    bool outBR = (!maskXYR && (abs(relBR.x) > limBR.x
                                              || abs(relBR.y) > limBR.y))
                              || abs(pos.z - zCnG) > halfZG;
                    if(outBR){
                        float3 tgtTR = clamp(relBR, -limBR * 0.90, limBR * 0.90);
                        if(maskXYR) tgtTR.xy = relBR.xy;
                        targetF = boundsCnF + tgtTR;
                        // z回返目标=网格界内最近点(0.92余量, 保持深度)
                        targetF.z = clamp(pos.z, zCnG - halfZG * 0.92,
                                                zCnG + halfZG * 0.92);
                    }
                }
            }
            // #10475 idle腿原地: 目标=自身位置(原地原方向悬停) — 航点
            // 决策层语义(idle航点=自身格), 消费端seek目标归零=velDes=0,
            // vel渐停, |vel.xy|<信任门后头EMA冻结=idle入口朝向全程保持。
            // 事件航点(idleInv/evtW)期extra3.y被f2清0不触发。
            // #10478 原方向慢游(extra3.y=4.5专用编码, f1节律判定3.5~5.5
            // 区间内自然落慢游档): 目标=头向前方3格幻影点(mode3洄游同款,
            // 每帧构造零格化 — 格量化会把短距方向吸附轴向格=轴向倾向+
            // 入口跳变, 风主#10478); 跨格持续有效(标记非格匹配), 成员拷贝
            // 编码=整群各自原方向直行; 自洽P控制: velDes=hd×paceSp, 噪声
            // 被(velDes-vel)×alignK压制, 恒速直行至持有期满(幻影永不到达,
            // 持有期=唯一出口)。
            if(p.extra3.x >= -262144.5){
                if(p.extra3.y > 3.5 && p.extra3.y < 4.4){
                    targetF = pos;
                } else if(p.extra3.y > 4.4 && p.extra3.y < 4.6){
                    // #10482 域感知直行幻影: 原方向慢游朝墙时钳到墙前
                    // (余量2格) — 无界幻影驱动直行撞墙=贴壁切向滑行(轴向
                    // 平行源头)+边界驻留循环(实测12~14/21鱼聚边带, 贴壁
                    // ±2250~2477); 钳后=墙前减速悬停等持有期满(4.5腿非
                    // fromIdle→巡航骰可离墙)。域=决策链同源boundsCnF/
                    // boundsExtF/diskWp(盘/盒), 不改方向只界目标(与上方
                    // "越域目标回返=域内最近点"同族语义)。
                    float3 hdF4 = float3(-sin(yawVel), cos(yawVel), 0.0);
                    float tF4 = 3.0 * bioGridStep().x;
                    float mrgF4 = 2.0 * max(bioGridStep().x, bioGridStep().y);
                    if(diskWp > 0.5){
                        float2 fqF4 = pos.xy - boundsCnF.xy;
                        float rrF4 = max(diskWp - mrgF4, 1.0);
                        float rqF4 = dot(fqF4, fqF4);
                        if(rqF4 > rrF4 * rrF4){
                            tF4 = 0.0;   // 已在边带: 原地悬停
                        } else {
                            float bF4 = dot(fqF4, hdF4.xy);
                            float discF4 = bF4 * bF4 - (rqF4 - rrF4 * rrF4);
                            if(discF4 > 0.0){
                                float tHF4 = -bF4 - sqrt(discF4);
                                if(tHF4 > 0.0) tF4 = min(tF4, tHF4);
                            }
                        }
                    } else {
                        if(abs(pos.x - boundsCnF.x) > boundsExtF.x - mrgF4
                           || abs(pos.y - boundsCnF.y) > boundsExtF.y - mrgF4){
                            tF4 = 0.0;   // 已在边带: 原地悬停
                        } else {
                            [loop] for(int aiF4 = 0; aiF4 < 2; aiF4++){
                                float hAF4 = (aiF4 == 0) ? hdF4.x : hdF4.y;
                                if(abs(hAF4) < 1e-4) continue;
                                float pAF4 = (aiF4 == 0) ? pos.x : pos.y;
                                float cAF4 = (aiF4 == 0) ? boundsCnF.x
                                                          : boundsCnF.y;
                                float eAF4 = (aiF4 == 0) ? boundsExtF.x
                                                          : boundsExtF.y;
                                float tAF4 = ((hAF4 > 0.0)
                                              ? (cAF4 + eAF4 - mrgF4 - pAF4)
                                              : (cAF4 - eAF4 + mrgF4 - pAF4))
                                             / hAF4;
                                if(tAF4 > 0.0) tF4 = min(tF4, tAF4);
                            }
                        }
                    }
                    targetF = pos + hdF4 * tF4;
                }
            }
            float3 toTgtF = targetF - pos;
            float distF = length(toTgtF);
            // #2225 航点arrive制动: 持有期内接近航点(制动距=0.8s期望速度
            // 行程)时期望速度按距离比例衰减, 减速滑入航点悬停等重决策,
            // 不满速穿越航点折返。常规航段行程3~6s>持有期1.3~2.2s到达即
            // 重决策, 制动恒1。arrBrake6/arrMem6声明在f1(f5消费)。
            bool wpHoldA6 = (p.extra2.w < -0.5 && -p.extra2.w > time);
            arrBrake6 = (wpHoldA6 && p.extra3.x < -1.5
                         && !escRun6 && fishSteerW <= 0.001)
                      ? clamp(distF / max(paceSp * 0.8, 1.0), 0.0, 1.0)
                      : 1.0;
            // velDes与vel夹角余弦 — 大夹角(掉头中)时减速转身+豁免vmin。
            // 高刚度seek+vmin钳恒拉会迫使鱼恒速小半径螺旋打转;
            // 真实鱼掉头=先减速→转身→加速。
            float cosSeekF = 1.0;
            if(distF > 1.0 && maxSpdF > 1.0){
                // 夹角>~72°(cos<0.3)期望速度模长衰减至30~100%线性(cos=-0.5
                // →30%地板): 方向引导保留, 速度期望↓=自然减速入弯转身
                float vlBF = length(vel);
                // 夺食全过程脱离群游 — attOn走单鱼arrive-seek(夺食四阶段
                // 速度节奏: 冲刺/前冲/绕行0.45×慢速游/掉头减速)
                // 逃离统一流程(#9337): escRun6走单鱼arrive-seek(目标=
                // 各自事件航点, 速度=escSpdF), 成员锚速档会压成慢蹭
                if(isSchool && !attOn && !escRun6){
                    // 群游成员出水→期望速度=全速直指场最近深水点(z=0) —
                    // "锚速+1.6×槽位恢复"=比例控制器, 近距槽位/慢锚期
                    // velDes仅6~22px/s=水外磨蹭; 水域约束优先
                    // 于编队, 全速直线回归(maxSpdF已抬到≥120pxS), 入水后
                    // 槽位恢复自动归队。场查询=水cell中心, 方向恒有效。
                    float3 velDesF;
                    if(outWF21){
                        // 场点/方向=屏幕域, 逆映射平面3D(含z=深度层自然回归)
                        float2 dwR21 = waterFieldAt(scrW21, true);
                        float2 dScr21 = dwR21 - scrW21;
                        float dwL21 = max(length(dScr21), 1.0);
                        velDesF = fishScrDir3(dScr21, fishViewCe, fishViewSe)
                                  / dwL21 * maxSpdF;
                    } else {
                        // 群: 移动编队控制 — 期望速度=锚速+槽位恢复项(比例1.6/s);
                        // 成员速度匹配锚点=随群整体游动, 限幅1.12×巡航(短暂超速追槽)
                        // 群/单鱼统一目标偏转
                        // (mixCap块对所有鱼同构); 群的整体鼠标响应由锚点导向块
                        // 承载(吸引=锚滑向鼠标=以鼠标为中心的团; 驱散=锚保持
                        // 1.5R外=整群让位), 成员不再有交互期特殊分支。
                        if(fishSteerW > 0.001 && fishSteerOrbit > 1.5){
                            velDesF = anchorVelF + toTgtF * 1.6;
                        } else {
                            // 到了点也不把期望速度写成 0, 否则整群被刹在下限上.
                            float3 dirSeek = (distF > 1.0) ? (toTgtF / distF)
                                         : ((length(anchorVelF) > 1.0) ? normalize(anchorVelF)
                                                                       : float3(0.0, 0.0, 0.0));
                            // #2225 成员arrive驻留: 近距(0.5s行程)目标减速
                            // 驻留 — 慢游腿/换届封锁期全群收敛点各自满速穿越
                            // 偏移点=整群原地乒乓; 头鱼(arrBrake6)按自有持有期
                            if(isSchool && !schoolAmHead && !escRun6
                               && fishSteerW <= 0.001)
                                arrMem6 = clamp(distF / max(paceSp * 0.5, 1.0),
                                                0.0, 1.0);
                            velDesF = dirSeek * paceSp * arrBrake6 * arrMem6;
                        }
                    }
                    float capF = (fishSteerW > 0.001 && fishSteerOrbit > 1.5)
                               ? maxSpdF * 1.12 : max(paceSp, 1.0);
                    float vdLenF = length(velDesF);
                    if(vdLenF > capF) velDesF *= capF / vdLenF;
                    // 期望速度3D各向同性(无轴向偏好或压制), 深度变化与水平
                    // 变化同权; 总速上限capF已保证速度预算
                    // 不超支(槽位z恢复的分量也在capF内竞争, 无预算独占)。
                    if(length(velDesF) > 1.0){
                        turnAim3D = normalize(velDesF);
                        turnAimOn = true;
                    }
                    if(vlBF > 1.0 && vdLenF > 1.0){
                        cosSeekF = dot(velDesF, vel) / (vlBF * vdLenF);
                        // 掉头减速折扣仅吸引语义(回转抢食减速入弯) —
                        // 驱离=逃命, 掉头期期望速度全额:
                        // 驱离掉头期velDes砍到30%≈当前巡航速=零加速,
                        // 掉头完成后才向2.1×maxSpdF起步, 0.3s达速不达标
                        if(cosSeekF < 0.3 && fishSteerW > 0.001
                           && fishSteerOrbit > 1.5)
                            velDesF *= 0.30 + 0.70 * clamp((cosSeekF + 0.5) / 0.8, 0.0, 1.0);
                    }
                    // #2580 鱼类推力体轴约束(群分支): 低速时**期望速度方向
                    // 向体轴旋转**(模长保持, turnAim3D已用原始目标向=ω转头
                    // 驱动不变) — 鱼只能沿体轴推水: 悬停/低速鱼换腿启动沿
                    // 头方向推进+ω转头承载转向(弧线游向新航点); 任意向力把
                    // 鱼侧向反向拽出+EMA急转追=启动瞬间大掉头(实测头-速反
                    // 向135°)。速度>55%巡航全额恢复=巡游手感不变。
                    {
                        float vdL8 = length(velDesF);
                        if(vdL8 > 1.0){
                            float lowK8 = 1.0 - smoothstep(0.25, 0.55,
                                                     vlBF / max(cruiseBaseF, 1.0));
                            float3 hdN8 = float3(-sin(yawVel), cos(yawVel), 0.0);
                            float3 mix8 = lerp(velDesF / vdL8, hdN8, lowK8 * 0.9);
                            float mLen8 = length(mix8);
                            // 零向量守卫(目标恰在正反向+半程插值): 保持原
                            // velDesF, 下帧头转过ε脱离奇异(防NaN污染)
                            if(mLen8 > 1e-4) velDesF = mix8 / mLen8 * vdL8;
                        }
                    }
                    accel += (velDesF - vel) * alignKF;
                } else {
                    // 单鱼: arrive-seek (近目标35%减速盘旋)
                    // arrive减速带统一120pxS固定(内置鱼群原语义)
                    float arrRF = 120.0 * pxS;
                    // #10475 idle腿原地(distF=0)除零守卫: 无位移目标=
                    // 期望速度0(悬停); 其余按seek方向
                    float3 seekDirF = (distF > 1.0) ? toTgtF / distF
                                                    : float3(0.0, 0.0, 0.0);
                    // 出水鱼arrive减速豁免 — 近距目标0.35×减速=
                    // 岸边低速徘徊; 出水期期望速度恒满档(maxSpdF≥120pxS),
                    // 入水后恢复正常arrive语义。
                    float arriveF = outWF21 ? 1.0
                                       : smoothstep(0.0, arrRF, distF);
                    // 逃逸全程(活信号+粘滞航段)期望速度=escSpdF(#9336/#9337)
                    float paceF = (fishSteerW > 0.001 || escRun6)
                                ? (0.35 + 0.65 * arriveF) : 1.0;
                    // 状态机③绕行相=慢速游(extra3.y>2.5, 期望速度钳
                    // 0.45× — 减速转弯绕鼠标慢速游2~3秒)
                    if(fishSteerW > 0.001 && p.extra3.y > 2.5)
                        paceF = min(paceF, 0.45);
                    float3 velDesiredF = seekDirF * ((fishSteerW > 0.001
                                                     || escRun6)
                                      ? escSpdF * paceF
                                      : paceSp * arrBrake6);   // #2225 arrive
                    float vdLenBF = length(velDesiredF);
                    if(vlBF > 1.0 && vdLenBF > 1.0){
                        cosSeekF = dot(velDesiredF, vel) / (vlBF * vdLenBF);
                        if(cosSeekF < 0.3 && fishSteerW > 0.001){
                            // 掉头减速下限按交互回转权重插值 — 非交互
                            // 巡游掉头0.30(减速入弯转身)。
                            // 吸引回转段0.30→0.45(夺食时序"超越3~8身长后
                            // 减速转向掉头") — 掉头不减速+vmin地板=高速
                            // 小半径绕掠过点=原地疯狂旋转; 减速掉头=慢速
                            // 大弧转身(位置上不再高速绕圈), 对准后orbA→0
                            // 加速冲回鼠标。
                            // 驱离(fishSteerOrbit<1.5)=逃命掉头不减速
                            // (loKF=1.0全额期望速度; 600px远点大半径无小半径
                            // 绕圈风险) — 驱离同款减速=逃离0.3s达速不达标
                            float loKF = 0.30;
                            if(fishSteerW > 0.001){
                                loKF = (fishSteerOrbit > 1.5)
                                     ? lerp(0.30, 0.45, fishSteerOrbit - 2.0)
                                     : 1.0;
                            } else if(bioThreatD < 1e8){
                                loKF = 1.0;          // 威胁逃命掉头不减速
                            } else if(escRun6){
                                loKF = 0.45;         // 粘滞航段重定向(新航点在侧后)
                            }
                            velDesiredF *= loKF + (1.0 - loKF)
                                         * clamp((cosSeekF + 0.5) / 0.8, 0.0, 1.0);
                        }
                    }
                    // turnAim3D先取原始目标向(#2580: 体轴化只改力方向,
                    // ω转头目标=真实航点方向, 转向驱动不丢)
                    if(length(velDesiredF) > 1.0){
                        turnAim3D = normalize(velDesiredF);
                        turnAimOn = true;
                    }
                    // #2580 鱼类推力体轴约束(单鱼分支, 同群分支): 低速期望
                    // 速度方向向体轴旋转(模长保持) — 悬停鱼启动沿头方向
                    // 推进, 消除反向拽出+EMA急转追=启动瞬间大掉头。
                    {
                        float vdL9 = length(velDesiredF);
                        if(vdL9 > 1.0){
                            float lowK9 = 1.0 - smoothstep(0.25, 0.55,
                                                     vlBF / max(cruiseBaseF, 1.0));
                            float3 hdN9 = float3(-sin(yawVel), cos(yawVel), 0.0);
                            float3 mix9 = lerp(velDesiredF / vdL9, hdN9, lowK9 * 0.9);
                            float mLen9 = length(mix9);
                            if(mLen9 > 1e-4)   // 零向量守卫(同群分支)
                                velDesiredF = mix9 / mLen9 * vdL9;
                        }
                    }
                    accel += (velDesiredF - vel) * alignKF;
                }
                // turnSeekF=行为级掉头甩尾激励 — cosSeekF(vel·velDes
                // 归一)直通: 掉头107°+开始激励(cos=0.30), 180°满档(cos=-0.55
                // 饱和); ×速度信任门(0.35~0.55巡航)。
                // 信任基准cruiseBaseF(强化前巡航) — 比vl/maxSpdF
                // 在交互期被maxSpdF×(1+1.2w)≈2.2稀释(vl≈0.9×
                // 巡航→比值0.41→信任仅30%), C-start初期爆发被磨平; 非交互期
                // cruiseBaseF≡maxSpdF零变化。
                // 信任门: 逃离期下限0.5×巡航(慢游/悬停鱼同样满激励)
                float trustSrcF = fleeAll6 ? max(vlBF, 0.50 * cruiseBaseF) : vlBF;
                float seekRawF = smoothstep(0.30, -0.55, cosSeekF)
                               * smoothstep(0.35, 0.55, trustSrcF / cruiseBaseF);
                // 逃离期按未对准度(1-|cos|)激励: 60°满档, 对准归零
                if(fleeAll6)
                    seekRawF = max(seekRawF,
                                   smoothstep(0.10, 0.50, 1.0 - abs(cosSeekF)));
                turnSeekF = seekRawF;
            }

            // 不做单鱼微扰fbm3每帧噪声力(方向变化必须行为/目标驱动,
            // 禁止每帧噪声) — 噪声力持续注入accel会致巡航鱼方向持续摆动。
            // 游动有机感由航点系统承载(bioStepWp随机偏转±20~72°,
            // 航段=巡航速度×3~6s), 群游本就零扰动力。

            // 水面mask不做软推转向(转向原因只能是航点变化) — 边界/水域
            // 规避由航点决策承载(bioStepWp避边2格/出水域落选/越界
            // 截断至界内)。

            // === 软推回水(积分前力语义): 岸上鱼向水内推+向岸动量阻尼 ===
            // 门控场景级(inWaterF=false的出水鱼同样回推); mode3豁免
            // 判定/梯度=屏幕域(视投影); 法向经方向逆映射转平面单位向量
            {
                float2 scrH = fishScrXY(pos, fishViewCe, fishViewSe);
                float landChkH = (fishModeF==3 && !schoolShow)
                               ? 1.0 : waterAt3Scr(scrH);
                if(wmOn6 && !schoolShow && landChkH < 0.5){
                    float2 eH = float2(2.0, 0.0);
                    float gxH = waterAt3Scr(scrH + eH) - waterAt3Scr(scrH - eH);
                    float gyH = waterAt3Scr(scrH + eH.yx) - waterAt3Scr(scrH - eH.yx);
                    float2 nInH = float2(gxH, gyH);
                    if(dot(nInH, nInH) < 1e-10){
                        // 梯度退化(深陆0区): 指向最近水点; 无水场→流浪者消散
                        if(waterFieldOk()){
                            nInH = waterFieldAt(scrH, false) - scrH;
                        } else {
                            nInH = float2(0.0, 0.0);
                            life = min(life, 0.66);
                        }
                    }
                    if(dot(nInH, nInH) > 1e-12){
                        // 屏幕向→平面单位向(dot/推力平面系语义)
                        float2 nPlH = float2(nInH.x, nInH.y * fishViewCe);
                        float nPlL = length(nPlH);
                        if(nPlL > 1e-6){
                            float2 nIn2H = nPlH / nPlL;
                            float vnH = dot(vel.xy, nIn2H);
                            accel.xy += nIn2H * 400.0;
                            if(vnH < 0.0) accel.xy += nIn2H * (-vnH) * 5.0;
                        }
                    }
                }
            }
            // === 生物网格行为力(积分前): 逃离/追击/群游追赶, 全力驱动 ===
            if(uBioGrid.x > 0.5 && !fishStatic && length(vel) > 1.0){
                if(bioThreatD < 1e8){
                    float urgN = clamp(1.0 - bioThreatD / max(2.0 * bioThreatLen, 1.0),
                                       0.0, 1.0);
                    if(urgN > 0.001){
                        // 逃离/躲避=事件驱动新航点决策(最高速度
                        // 挡位×固定2秒, 方向=远离威胁, 见航点决策块);
                        // 仅保留panic状态标记(渲染摆尾/姿态/强化消费)。
                        p.extra2.y = clamp(max(p.extra2.y, urgN), 0.0, 0.98);
                        // 小鱼加速逃离后10秒内不再夺食
                        // (块首门消费 — 吸引fishSteerW清零)
                        if(urgN > 0.5) p.extra2.x = time + 10.0;
                    }
                } else if(bioMySlots >= 4 && bioPreyD < 2.0 * bioMyLen){
                    float r8PrevN = p.extra3.w;
                    bool coolN = (r8PrevN < -1.0) && (time + r8PrevN < 6.0);
                    if(!coolN && r8PrevN > 0.0 && time - r8PrevN > 2.0){
                        p.extra3.w = -time;
                        coolN = true;
                    }
                    if(!coolN){
                        p.extra3.w = time;
                        accel += normalize(bioPreyDir) * max(maxSpdF, 60.0) * 2.5;
                    }
                }
            }
            // 群游追赶力(方向部分; 模带匹配在积分后)
            // attOn夺食期跳过 — schoolHeadPos/anchorVelF未维护(群游
            // 决策链已旁路), 朝其加速=朝原点假目标拉扯
            // 逃离(evtW)保持群游(成员追头鱼, 群不散)
            // #2212 整群idle/慢游航段(paceSp≤1或节律档)豁免追赶/锚推力
            // — 否则悬停成员被锚速力拉起, 破坏整群休游。
            if(isSchool && !attOn && life > 0.7 && schoolPace > 1.0){
                if(schoolAmHead){
                    float sHdL = length(vel);
                    if(sHdL <= 1.0 && length(anchorVelF) > 1.0 && paceSp > 1.0
                       && arrBrake6 >= 1.0)
                        accel += normalize(anchorVelF) * max(paceSp, 1.0) * 2.0;
                } else {
                    float sNowF = length(vel);
                    if(sNowF < schoolFloor && bioThreatD >= 1e8
                       && !escRun6 && paceSp > 1.0 && arrMem6 >= 1.0){
                        // 追赶方向=头鱼航点(群去向汇合点,
                        // 不追头鱼当前位置移动靶); evtW/schoolHeadWp
                        // 无效时回退头鱼当前位置
                        float2 dirL = (dot(schoolHeadWp.xy, schoolHeadWp.xy) > 1.0)
                                  ? schoolHeadWp.xy - pos.xy
                                  : schoolHeadPos.xy - pos.xy;
                        if(!schoolHaveHead || length(dirL) < 8.0 * pxS){
                            if(length(schoolHeadVel.xy) > 1.0) dirL = schoolHeadVel.xy;
                            else if(length(vel.xy) > 0.5) dirL = vel.xy;
                            else dirL = anchorVelF.xy;
                        }
                        if(length(dirL) > 0.5)
                            accel += float3(normalize(dirL), 0.0) * schoolPace * 2.0;
                    } else if(sNowF <= 0.5 && length(anchorVelF) > 1.0
                               && paceSp > 1.0){
                        accel += normalize(anchorVelF) * max(paceSp, 1.0) * 2.0;
                    }
                }
            }

            // idle悬停阻尼(渐停, 方向保持) — 逃逸期豁免(事件航点seek驱动)
            // #2210 水流: 悬停目标=顶流悬停(vel→−flowPx=全力对抗水流;
            // flow>maxSpd时总速钳后vel=−maxSpd, 绝对速度=flow−maxSpd>0
            // =顶不住被慢冲顺流而下); 静水目标vel→0语义不变
            if(fishSteerW <= 0.001 && !isSchool && paceSp < 1.0 && !fishStatic
               && !escRun6)
                accel -= (flowOnF ? (vel + flowPx3) : vel) * 8.0;

            // === 游动力二次积分 (飞鸟/昆虫同构) ===
            // mode3消亡鱼(life<0.66)力拦截 — flightAccelF替换为速度指数
            // 衰减(4/s, 0.3s冻结), 覆盖seek/wander/分离/槽位全部力源
            // (单点拦截); 消亡鱼静止渐隐(⊥)或滑行渐隐(∥), 恒速钳/下限钳
            // 已另行豁免
            // 洄游群(fsv9)经fishModeF同享
            float3 flightAccelF = accel - basicAccelF;
            if(fishModeF==3 && !schoolShow && life < 0.66){
                flightAccelF = -vel * 4.0;
            }
            // === 转弯检测(3D): 速度方向变化=转弯, 与视角/轴向无关 ===
            // 积分前的速度方向: 本帧全部力造成的净转向共用一个角速度上限.
            float3 velDir0F = float3(0.0, 0.0, 0.0);
            bool velDirOkF = length(vel) > 1.0;
            float spd0F = velDirOkF ? length(vel) : 0.0;
            if(velDirOkF) velDir0F = normalize(vel);
            vel += flightAccelF * dt;
            pos += flightAccelF * dt * dt * 0.5;
             // 角速度与实际游速成正比: 6×(v/慢游基准) — 巡航速π掉头约0.5s,
             // 慢鱼更慢(弧度建立时间与游速匹配).
             // 转弯本身要求至少慢游速度, idle 鱼先提速再转, 不原地转.
             // C-start爆发转向: 行为急转需求(turnSeekF=velDes与vel大夹角,
             // 行为目标级)时ω上限摆脱"∝当前速度"耦合, 0.2s级强力摆尾
             // 急转; 真实鱼C-start stage1(20~60ms)全身S形发力ω可达2000°/s+,
             // 不依赖前进速度。
             // 全鱼转弯速度×2(耗时减半) — ①常规上限
             // 6×(v/slowRef); ②C-start地板
             // 6+26=32rad/s(0.1s转180°); 掉头完成cosSeekF>0.30→激励归零
             // →ω自然回落。摆尾/身体弯曲自动跟随: turnSeekF→beatE快充
             // τ0.055s+turnOmega→bendTgtB(κ=ω/v随ω×2自动加倍), 既有链路
             // 零新增。
             if(velDirOkF && length(vel) > 1.0){
                 float slowRef = max(baseNow * 1.5 * wobSp, 1.0);
                 float vl = length(vel);
                 float wMax = 6.0 * vl / slowRef;             // 转弯速度×2
                 // #10457/#10470: C-start地板仅逃离/交互期/速度信任开
                 // (≥0.30×巡航)且当前腿非idle/低速腿时放行 — idle腿
                 // (paceSp<1)残留巡航速度也不放行, ω回落速度耦合
                 // 6×v/slowRef, 低速不原地转向。
                 if(fleeAll6 || fishSteerW > 0.001
                    || (paceSp >= 1.0 && vl > 0.30 * max(cruiseBaseF, 1.0)))
                     wMax = max(wMax, 6.0 + 26.0 * turnSeekF);
                float3 vn = vel / vl;
                // 3D航向变化: 轴=axisW(模=sin dAng), 角=dAng∈[0,π]
                float3 axisW = cross(velDir0F, vn);
                float dAng = atan2(length(axisW),
                                  clamp(dot(velDir0F, vn), -1.0, 1.0));
                // 反向奇异兜底: v0≈-v1时axisW→0, 取与世界天顶(z)
                // 垂直方向兜底
                if(dot(axisW, axisW) < 1e-10 && dAng > 1.0){
                    axisW = cross(velDir0F, float3(0.0, 0.0, 1.0));
                    if(dot(axisW, axisW) < 1e-10) axisW = float3(1.0, 0.0, 0.0);
                }
                float ang = 0.0;
                if(turnAimOn){
                    // 与期望航向的3D夹角(turnPhase判定): 符号取与axisW同侧
                    float3 crsA = cross(vn, turnAim3D);
                    float angA = atan2(length(crsA),
                                      clamp(dot(vn, turnAim3D), -1.0, 1.0));
                    ang = (dot(crsA, axisW) >= 0.0) ? angA : -angA;
                }
                // 转向率随剩余角差衰减(防过冲回摆); 逃离期陡化(剩余>10°全速)
                float decayW = fleeAll6 ? smoothstep(0.04, 0.16, abs(ang))
                                      : smoothstep(0.05, 0.50, abs(ang));
                wMax *= lerp(0.35, 1.0, decayW);
                float lim = wMax * dt;
                // 逃离期: 直接转向/掉头, 无转弯过程
                // 弯曲激励: 实际执行角位移z投影/dt; 逃离期执行率=1
                float execK = fleeAll6 ? 1.0 : min(1.0, lim / max(dAng, 1e-4));
                turnOmegaF = axisW.z * execK / max(dt, 1e-4);
                // 掉头提速仅水平转弯生效(非水平=纯俯仰/深度往返不提速);
                // 目标在侧后(cosSeekF<−0.3=velDes与vel夹角>107°)不提速
                // (提速+vmin地板+ω限幅=稳定圆轨道原地转圈), 逃离/交互期
                // (fishSteerW)保持提速(逃命语义)
                if(turnAimOn && abs(ang) > 0.35 && vl < slowRef
                   && (paceSp > 1.0 || fishSteerW > 0.001)
                   && abs(turnOmegaF) > 0.25
                   && (fishSteerW > 0.001 || cosSeekF > -0.3))
                    vl = slowRef;
                // 转弯中不减速: 对向分力先抵掉的速度补回来, 走等速弧线.
                if(abs(ang) > 0.20) vl = max(vl, spd0F);
                // 限幅: 超出ω上限时旋转回lim (Rodrigues); 逃离期大角差豁免
                // (初掉头一帧跳变; 对准后恢复限幅=velDes微变不透传=防抖)
                bool scareSkip = fleeAll6 && abs(ang) > 0.5;
                if(!scareSkip && dAng > lim && dot(axisW, axisW) > 1e-12){
                    float3 axN = normalize(axisW);
                    float ca = cos(lim), sa = sin(lim);
                    vn = velDir0F * ca + cross(axN, velDir0F) * sa
                       + axN * dot(axN, velDir0F) * (1.0 - ca);
                }
                vel = vn * vl;
                float absAng = abs(ang);
                float startA = p.extra3.z;
                if(startA < 0.0 || startA > 3.2) startA = 0.0;
                if(absAng < 0.20 && startA < 0.20){
                    startA = 0.0;
                    turnPhase = -1.0;
                } else {
                    if(startA < 0.12 || absAng > startA + 0.25)
                        startA = absAng;
                    turnPhase = clamp(1.0 - absAng / max(startA, 0.12), 0.0, 1.0);
                    if(absAng < 0.06){
                        turnPhase = 1.0;
                        startA = 0.0;
                    }
                }
                p.extra3.z = startA;
            }

            // 速度上限 (散开冲量临时boost) + 巡航速度下限 (活鱼不停滞)
            {
                // mode3鼠标boost系数1.0=飞鸟同款×2 — boost是0.5s瞬发冲量
                // 非渐涨源(速度渐涨由cap钳另行根治)
                float scatterBoostF = clamp(uMouse.w * 2.0, 0.0, 1.0);
                float maxSpdEffF = max(maxSpdF * (1.0 + scatterBoostF),
                                       max(paceSp, escRun6 ? escSpdF : 0.0));
                float spd3F = length(vel);
                // 交互期上限钳下行软化 — 吸引穿掠→回转段切换
                // 速度目标骤降, 硬钳一帧急刹=瞬移观感; 10/s指数逼近自然减速
                // 入弧。上行钳(防速度渐涨)与非交互期硬钳语义不变。
                if(spd3F > maxSpdEffF){
                    float kCapF = (fishSteerW > 0.001) ? min(1.0, 10.0 * dt) : 1.0;
                    vel *= lerp(1.0, maxSpdEffF / spd3F, kCapF);
                }
                // 巡航下限: 群成员0.55(移动编队下槽位跟踪不减速停悬);
                // maxSpdF=0(vfxF=0特写)时下限同为0 → 与上限钳0不冲突
                // 下限钳豁免消亡中鱼(life<0.7) — 冻结鱼在blur带0.5±翻转
                // 被下限钳唤醒再冻结=速度振荡+位置两侧抖动;
                // 消亡鱼应静止渐隐(⊥)或滑行渐隐(∥)
                // 群成员vmin跟随锚速: 地板=max(8%巡航, 0.85×锚速) — 群快
                // 成员快(移动编队), 群停成员随停(槽位轨道自转维持
                // 活性, 饵球差速旋转=饵球活着); 单鱼0.45。
                float vminF = isSchool
                    ? max(maxSpdF * 0.08, length(anchorVelF) * 0.85)
                    : maxSpdF * 0.45;
                // #2212 群整群idle悬停(paceSp=0): 地板≈0 — 锚速地板
                // (0.85×锚速)会把悬停成员强行拉起, 破坏整群休游。
                // #2225(#10470): 单鱼/群idle腿地板归0 — 0.02×maxSpd对
                // 大maxSpdF鱼(600pxS→12pxS)超过yaw信任门低端(6pxS),
                // 静态拉升使idle稳态速度常驻信任带(trustF>0)=EMA头跟随
                // 分离力/噪声方向=idle直接转向; 归0后vel阻尼归零, 头冻结。
                if(paceSp < 1.0) vminF = 0.0;
                // #2225 arrive驻留豁免巡航/锚速地板 — 否则地板把穿越速度
                // 重新注回=满速折返乒乓复辟; 驻留地板归0同idle(信任带内
                // 静态拉升=头跟随)。
                // (ram ventilation地板在下方仍生效: 速游鱼物种无休游腿,
                // arrBrake6本就不触发, 成员驻留也保持0.72×minSpd不停游)
                if(arrBrake6 < 1.0 || arrMem6 < 1.0) vminF = 0.0;
                // ram ventilation(快速鱼任何时候都应该快速, 慢下来就会死) —
                // 远洋速游鱼(巡航≥115px/s@1080: 蓝枪150/
                // 黄鳍135/蓝旗140/鲣128/银鲨122)呼吸依赖持续游动, 无悬停
                // 行为 → 巡游下限0.72×maxSpd; 慢速鱼0.45悬停巡游语义保持。
                if(fishCruiseF > 115.0) vminF = max(vminF, maxSpdF * 0.72);
                // 掉头一律不减速+大幅摆尾 —
                // vmin恒生效: 掉头=速度保持+快速转向(yaw ω上限)+
                // beatE满档大幅摆尾(C-start甩尾), 逃离目标600px远点保证
                // 大半径弧线(无小半径原地螺旋)。
                // 豁免仅保留: 消亡鱼(life<0.7)与特写(maxSpdF=0)。
                // 下限钳=3D总速地板(方向不变, 纯垂直游同样保活) —
                // 水平分量地板会在z速大时掩盖xy停滞, 且把
                // 垂直游强拉水平分量=深度变化的水平陪衬压制。
                // #2210 水流豁免: 顶流悬停鱼vel=−flowPx≠0本在"游动"(相对
                // 水), 地板拉升会过补偿向上游爬; 静水悬停仍受地板
                if(maxSpdF > 1.0 && life > 0.7 && !flowOnF){
                    float spdVF = length(vel);
                    if(spdVF < vminF && spdVF > 0.01)
                        vel *= min(vminF / spdVF, 1.25);
                    else if(spdVF <= 0.01 && distF > 1.0){
                        // vel=0时上方守卫永不命中=速度永锁 — 注入地板速度
                        // 解锁。#2580 方向=体轴(yawVel信任门冻结的头方向):
                        // 沿seek目标方向直注=悬停鱼被反向拽出+EMA急转追
                        // =启动瞬间大掉头(实测头-速反向135°); 鱼只能沿
                        // 体轴推水, 转向由ω钳转头承载(弧线游向新目标)。
                        vel = float3(-sin(yawVel), cos(yawVel), 0.0) * vminF;
                    }
                }
                // 非鼠标: 速度停在当前档; 逃离期(威胁+escRun6粘滞航段)豁免
                // #2210 水流豁免: idle模钳(2pxS)会砍掉顶流速度=鱼被冲走;
                // 巡航/群模钳会削减全力顶流(|vel|=maxSpd)成慢速漂移
                if(fishSteerW <= 0.001 && bioThreatD >= 1e8 && !isSchool
                   && !escRun6 && !flowOnF){
                    if(paceSp < 1.0){
                        // idle残余模钳(渐停阻尼在积分前; 方向保留)
                        // #2212 渐停: 硬钳2pxS=巡航→idle一帧瞬停观感,
                        // 指数衰减(τ≈0.25s)平滑滑停
                        float sCr = length(vel);
                        if(sCr > 2.0 * pxS)
                            vel *= max((2.0 * pxS) / sCr, 1.0 - 4.0 * dt);
                    }
                    else {
                        float sCr = length(vel);
                        if(sCr > paceSp) vel *= paceSp / sCr;
                    }
                }
                if(isSchool && fishSteerW <= 0.001 && bioThreatD >= 1e8
                   && !escRun6 && !flowOnF){          // #2210 水流豁免(同上)
                    float sCr = length(vel);
                    // #2212 群整群idle渐停(硬钳0=瞬停; τ≈0.25s滑停);
                    // 慢游/巡游档原模钳不变
                    if(paceSp < 1.0){
                        if(sCr > 2.0 * pxS)
                            vel *= max((2.0 * pxS) / sCr, 1.0 - 4.0 * dt);
                    }
                    else if(sCr > max(paceSp, 1.0)) vel *= paceSp / sCr;
                }
                // 头鱼锁巡游速度; 逃离期(信号+粘滞航段)豁免(压回巡航=逃离变慢)
                if(schoolAmHead && life > 0.7 && schoolPace > 1.0
                   && fishSteerW <= 0.001 && bioThreatD >= 1e8
                   && !escRun6 && !flowOnF){          // #2210 水流豁免(头鱼顶流漂移=拖散群)
                    // #2212 头鱼节律档锁速(idle悬停豁免硬锁=渐停,
                    // 慢游锁半速 — 硬锁全速会破坏整群休游)
                    // #2225: arrive制动中豁免(锁速把驻留减速拉回=乒乓复辟)
                    if(paceSp >= 1.0 && arrBrake6 >= 1.0){
                        float lockHd4 = (paceSp < schoolPace) ? paceSp
                                                              : schoolPace;
                        float sHd = length(vel);
                        if(sHd > 1.0)
                            vel *= lockHd4 / sHd;
                        else if(length(anchorVelF) > 1.0)
                            vel = normalize(anchorVelF) * lockHd4;
                    } else {
                        float sHd = length(vel);
                        if(sHd > 2.0 * pxS)
                            vel *= max((2.0 * pxS) / sHd, 1.0 - 4.0 * dt);
                    }
                }
            }

            // 不做C-start逃逸硬改(速度矢量直转+幅度硬提升, 违反行为驱动
            // 禁止硬改位置/速度) — 100ms级摆尾转向+加速由
            // 行为强化块唯一承载: 刚度×(1+9w)(τ≈40~70ms全转)+期望速度
            // ×(1+1.2w)(seek比例控制器=力, 合法行为驱动); 转身中途惯性减速≈
            // ln2/τ≈25~35ms=真实鱼类C-start急停急转节律。

            // 不做域盒保险位钳(1.15×硬钳pos) — 越域由上游"越域目标回返"
            // (目标驱动)+航点前视提前转向承载, 位置变化全部走速度积分。

            // 不做硬投影 — 触碰∥/⊥分流已并入上游统一
            // 状态机(三态); cap后的位置修改会绕过速度钳相互覆盖。


            // 软推回水/威胁/捕食方向修正已移积分前(力语义)

            // === 3D航向状态机 (飞鸟同构: yaw=atan(-vx,-vz)) ===
            // mode3恒速行进钳放在所有速度修改源之后(cap块/软推每帧力/
            // 加速度) — 槽位恢复+分离力随密度增强会渐涨超速, 且cap后
            // 软推恒定力可绕过cap; 洄游=严格恒速巡游(生物学正确),
            // maxSpdF=0(vfxF=0特写)不钳。
            // 恒速钳豁免消亡鱼(life<0.7) — 冻结鱼(vel=0)下帧被seek再
            // 加速又被钳拉满→飞出→再撞岸再冻结=抖动换姿势;
            // 消亡鱼速度由冻结(⊥)或滑行(∥)语义决定, 严禁拉起
            if(fishModeF==3 && !schoolShow && maxSpdF > 1.0 && life > 0.7){
                float spd3mF = length(vel);
                if(spd3mF > 1.0) vel *= maxSpdF / spd3mF;
            }
            // === #2210 水流总速钳: vel=相对水速度(平流pos+=flow另加),
            // 钳|vel|≤maxSpd=最大游速物理上限(有限推力)。悬停阻尼目标
            // vel=−flow与群槽位恢复会推vel超maxSpd=无限推力(鱼完美无视
            // 水流: 横向游不被冲走/悬停鱼顶任意流速)。钳后: 横向游鱼绝对
            // 速度=(钳向+水流)斜漂, 悬停鱼flow>maxSpd被慢冲(顺流而下),
            // 巡航鱼顶流失败被冲退 — 绝对速度=vel+flow单一物理。
            // mode3恒速钳已含上限(模恒maxSpd); 消亡鱼豁免(同上语义)。
            if(flowOnF && !schoolShow && maxSpdF > 1.0 && life > 0.7){
                float sVlF = length(vel);
                if(sVlF > maxSpdF) vel *= maxSpdF / sVlF;
            }
            // === #2079 鱼位置z物理钳带(mask场景硬兜底) ===
            // F3钳航点z, 但鱼位置z可被事件逃离冲量/数值误差推出带 —
            // 投影出池后岸线力只在(vx,vy)平面发力, 深度自由度(等值线)
            // 无力约束=带外滞留~20s+贴边滑行+体轴扭曲(308次告警实测)。
            // 带边=水面投影域边界(zBand=水域屏高半幅/|se|, 与f0 F3/出生
            // 钳带三源同式): 出带即钳回+动量反弹(mode3 z钳同构语义,
            // 纵深动量转回屏幕平面)。大水域/俯视带=半域上限=无操作,
            // 特写vel=0不触发, 展台豁免, 无mask零改动。
            if(wmOn6 && !schoolShow){
                float gzPz = max(bioGridStep().z, 1e-3);
                float zMidPz = (uBioGridMin.z + uBioGridMax.z) * 0.5;
                float spanPz = max(uFishPerspSpan.y - uFishPerspSpan.x, 0.02)
                             * 2.0 * uFishMaskRect.w;
                float zBandPz = clamp(spanPz * 0.5 / max(abs(fishViewSe), 0.15),
                                      3.0 * gzPz,
                                      (uBioGridMax.z - uBioGridMin.z) * 0.5);
                if(pos.z > zMidPz + zBandPz){
                    pos.z = zMidPz + zBandPz;
                    vel.z = -abs(vel.z) * 0.5;
                } else if(pos.z < zMidPz - zBandPz){
                    pos.z = zMidPz - zBandPz;
                    vel.z = abs(vel.z) * 0.5;
                }
            }
            // 头≡3D速度的水平方向; VS侧pitch=atan(vy,|vxz|)补垂直 → 头≡3D速度。
            // 分量EMA仅作平滑中间量, 权威朝向yawVel用角度最短弧直接平滑;
            // 大角差(>45°)立即贴合(头必须跟速度), 小角差快速平滑;
            // 门限随巡航速度缩放 — 慢鱼(鲸15px/s)巡游时trust不全冻结
            {
                // trust门水平速度按锚系水平面取模 —
                // length(vel.xz)是平视锚(0°)的水平面; 锚90°(内置鱼,俯视
                // 水面)的水平面=屏幕xy, 按vel.xz取模会使垂直/斜向游动鱼
                // spdHF≈0 → trust=0 → yaw冻结在出生值=头-运动方向失配+
                // 出生统一方向冲边缘钉死。
                float spdHF = length(vel.xy);
                // 门限=噪声地板(6~20pxS)仅滤近停抖动, 巡航全程快速转向 —
                // 绝对像素门限(4K下30~70px/s)恰落速度噪声带: 行为力平衡
                // 残余使vel方向帧间翻转, 噪声角以trustF²权重进EMA=朝向
                // 疯狂抖动(瞬时速度噪声≠转向决策)。heading-first后速度噪声
                // 不再旋转路径(投影钉到heading, 转向只走EMA+ω物理钳);
                // trust²降单次(EMA τ0.13s+ω钳已双重滤噪)。
                float thrLoF = 6.0 * pxS;
                float thrHiF = 20.0 * pxS;
                float trustF = smoothstep(thrLoF, thrHiF, spdHF);
                float yawCurF = yawVel;
                // emaCF/emaSF持久槽=base+12/base+11(yaw EMA专用) — EMA状态
                // =历史yawRaw向量和, 必须跨帧持久(每帧重置则噪声无平均
                // 直接进yaw=左右晃动); 槽位已被占→pitch EMA无槽可用,
                // 俯仰改VS端vy死区方案。
                float emaCF = pitchVel, emaSF = rollVel;
                yawCurF = glslMod(yawCurF + 3.14159265, 6.2831853) - 3.14159265;
                if(trustF > 0.001){
                    // 头≡屏幕运动方向 —
                    // 渲染是伪3D(pos.xy=屏幕, camPitch只转mesh姿态不转位置投影):
                    // 俯视下头屏幕投影=(-sinYaw·cosP, cosYaw·cosP), 其y分量∝-vz
                    // 而屏幕移动y分量=vy → yaw吃vz时vz≠0即侧身平移(出生z扰动大
                    // =出生后数秒平移; 稳态锚点z波/槽位z带持续注入vz)。按视角把
                    // yaw的z消费连续替换为y消费: 平视(|sinθ|=0)=atan(-vx,-vz)原
                    // 语义; 纯俯视(sinθ=+1)=atan(-vx,vy)头恒贴屏幕运动;
                    // 纯仰视(sinθ=-1)=atan(-vx,-vy)(仰视头投影y'=-cosYaw·cosP)。
                    // 行为驱动: 只改朝向目标方向, 不动速度/位置。
                    // mode3不豁免 — mode3 vy保底0.70使屏幕
                    // 纵向移动来自vy而z带钳反弹后vz≈0 → yaw=atan(-vx,~0)
                    // 水平头+纯vy垂直移动=侧身平移(违反行为驱动准则)。纵深语义
                    // 由pitch(全3D速度)承载; 头≡屏幕运动全部模式统一。
                    // (kPitF已在本块顶部锚系水平面处计算, 此处直接复用)
                    // 头朝向=速度方向. 不平滑、不限角速度, 避免头和位移分开.
                    float yawRawF = atan2(-vel.x, vel.y);
                    float dF = yawRawF - yawCurF;
                    dF = glslMod(dF + 3.14159265, 6.2831853) - 3.14159265;
                    yawStepF = dF;
                    turnNavF = clamp(abs(dF) / 0.8, 0.0, 1.0);
                    yawCurF = yawRawF;
                    // emaCF/emaSF(yawEMA槽)=真角度EMA(τ≈0.18s, 最短弧)
                    // — 逐帧直写cos/sin(yawRaw)会使槽≡当帧vel方向, vel水平
                    // 方向瞬变(数值噪声/阀门剪分量/水平过零投影放大)同帧透传
                    // =VS低速头保持门(F5)锚点失效(混合门跟着跳)。EMA滤高频
                    // 瞬变, 真实转向(C-start 0.2s级)以τ跟随不滞后观感; 高速
                    // 渲染头仍≡vel(VS conf=1纯yawRaw), EMA仅低速/深潜带生效。
                    // 步进率×trustF: 低速带(6~20pxS渐变)EMA同步冻结 —
                    // 否则低速鱼EMA满速转动, VS头=EMA主导(confA≈0.1)=头
                    // 高速跳变通道。
                    float emaYawF = atan2(emaSF, emaCF);
                    float dYawEF = glslMod(yawRawF - emaYawF + 3.14159265,
                                       6.2831853) - 3.14159265;
                    // 逃离期大角差EMA一帧贴齐(渲染头跳变掉头);
                    // 小角差保持τ平滑(velDes微动不逐帧透传=防抖)
                    float kEmaF = min(1.0, dt * 5.5) * trustF;
                    if(fleeAll6 && abs(dYawEF) > 0.5) kEmaF = 1.0;
                    emaYawF += dYawEF * kEmaF;
                    emaCF = cos(emaYawF);
                    emaSF = sin(emaYawF);
                }
                yawVel = yawCurF;
                pitchVel = emaCF;
                rollVel  = emaSF;
            }

            // 速度方向只由行为目标决定. 朝向跟速度, 不把速度钉回朝向.
            // 不做"pitch=0.0清零" — 它在尾摆beatE EMA之前执行,
            // 会把EMA基线(上帧beatE)清零 → EMA退化
            // =摆尾幅度与速度完全脱钩(恒底幅微摆)。rotation.y出生即0
            // (cs_emit case6无initPitch), 鱼块内heading不再写此槽
            // (heading pitch由VS从vel计算) → EMA从槽值跨帧正确衔接。

            // #2210 水流平流: pos+=flow·dt(vel保持相对水); 头朝向/摆尾消费
            // vel=逆流顶水时头朝上游。出图由上方自杀块销毁+cs_emit源头
            // 补发闭环; 生物3D网格/航点/锚点图片域固定, 鱼由f5槽位换格迁移。
            if(flowOnF && inWaterCur6 && !schoolShow) pos += flowPx3 * dt;
        }
