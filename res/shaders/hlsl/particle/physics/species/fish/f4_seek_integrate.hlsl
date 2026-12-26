// 鱼群运动：航段只确定一次有符号转角，推进与渲染共享同一个方向。
        float yawStepF = 0.0;
        float yawStartF = yawVel;
        float yawLeftF = 0.0;
        bool storeTurnF = false;
        // 声浪事件加速: 节律事件+30% / 大音量重低音驱散+50% (脉冲0.15s由CPU包络) —
        // 期望速度/速度上限/群速档 同步缩放 = 整群同步加速不散群
        // (schoolPace 不缩放会经头鱼模锁(f4/f5)把整群压回巡游速=加速失效)
        {
            float sndSpdF = soundSpeedMul(sndAF);
            paceSp *= sndSpdF;
            maxSpdF *= sndSpdF;
            schoolPace *= sndSpdF;
        }
        // 声浪事件转向强化(0.15s脉冲内全体转向同一共享方向): seek刚度×(1+3w)
        // (显式积分稳定域守卫同f1: k·dt≤0.85) — 鱼既有转向率低, 不强化则
        // 0.15s内转不到位=同拍同向的群体响应看不见
        float sndTurnW = min(sndAF.x + sndAF.y, 1.0);
        float alignKFs = min(alignKF * (1.0 + 3.0 * sndTurnW),
                             0.85 / max(dt, 1e-4));
        if(fishStatic){
            // 特写静态锁定: 位置/速度冻结+头朝屏幕右(侧影展示)
            // 三载体数学同步: yawVel=-π/2, cos=0, sin=-1
            // (atan2(sin,cos)=-90°=头(1,0)朝+x)
            vel = float3(0.0, 0.0, 0.0);
            yawVel = -1.5707963; pitchVel = 0.0; rollVel = -1.0;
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
            // === 越域目标回返: 目标钳制(连续映射), 替代硬位钳 ===
            // #2580方案C根治双态乒乓: 旧版"出域帧目标=域内最近点, 界内帧
            // 目标=原目标"逐帧替换=目标方向双值交替(track14实测-15.7°↔
            // +12.1°)=限角速度下持续满ω摆动。改为出域时把**当前目标整体
            // 钳到界内**(幂等连续映射): 目标本在界内(航点/幻影)时钳制
            // 无操作=界内帧与出域帧目标完全一致=零切换; 目标=自身点(idle
            // 出域)被钳=朝域内最近方向, 方向随位置连续变化。回域后航点
            // 系统自然接管。mode3洄游恒向穿越/展台/逃离豁免(逃离目标=
            // 事件航点界内截断已保证); mask场景mode2的xy由水面域承载
            // (只钳z)。
            if(fishModeF != 3 && !schoolShow && !fleeAll6
               && p.extra3.x >= -1.5){
                float zCnG = (uBioGridMin.z + uBioGridMax.z) * 0.5;
                float halfZG = max((uBioGridMax.z - uBioGridMin.z) * 0.5, 1.0);
                if(diskWp > 0.5){
                    float2 relDR = pos.xy - boundsCnF.xy;
                    float rlDR = length(relDR);
                    if(rlDR > diskWp * 0.98){
                        // 盘外: 目标xy径向钳到0.92盘内(幂等), z保持鱼
                        // 当前深度(拉回域心=圆盘模式深度抑制)
                        float2 relTD = targetF.xy - boundsCnF.xy;
                        float rlTD = length(relTD);
                        if(rlTD > diskWp * 0.92){
                            float2 inTD = (rlTD > 1.0) ? relTD / rlTD
                                                       : float2(1.0, 0.0);
                            targetF.xy = boundsCnF.xy + inTD * diskWp * 0.92;
                        }
                        targetF.z = pos.z;
                    }
                } else {
                    float3 relBR = pos - boundsCnF;
                    float3 limBR = boundsExtF * 0.98;
                    bool maskXYR = (fishModeF == 2 && inWaterF);
                    bool outBR = (!maskXYR && (abs(relBR.x) > limBR.x
                                              || abs(relBR.y) > limBR.y))
                              || abs(pos.z - zCnG) > halfZG;
                    if(outBR){
                        // 盒外: 目标钳到0.92盒内(幂等: 界内目标不变);
                        // z目标钳到0.92网格带(保持深度方向)
                        if(!maskXYR){
                            targetF.xy = boundsCnF.xy
                                       + clamp(targetF.xy - boundsCnF.xy,
                                               -boundsExtF.xy * 0.92,
                                                boundsExtF.xy * 0.92);
                        }
                        targetF.z = clamp(targetF.z, zCnG - halfZG * 0.92,
                                                  zCnG + halfZG * 0.92);
                    }
                }
            }
            // 悬停和恢复直游只保持当前头向，推进速度由节律档决定。
            if(restOn6 && legState6 <= 4.5) targetF = pos;
            float3 toTgtF = targetF - pos;
            float2 forwardF = float2(-sin(yawVel), cos(yawVel));
            float radiusF = max(28.0 * pxS, min(0.25 * bioMyLen, 50.0 * pxS));
            bool fixedLegF = !attOn && fishModeF != 3 && !schoolShow && p.extra2.w < 0.0;
            bool huntingF = condT < 0.0 && bioPreyFarD < 1e8 && !escRun6 && !attOn;
            bool holdFlowF = flowOnF && paceSp < 1.0 && !escRun6 && !attOn && !outWF21;
            bool liveAimF = !fixedLegF || outWF21 || huntingF || holdFlowF;
            storeTurnF = !liveAimF;
            if(outWF21){
                float2 waterDirF = waterFieldAt(scrW21, true) - scrW21;
                toTgtF = fishScrDir3(waterDirF, fishViewCe, fishViewSe);
            } else if(huntingF){
                toTgtF = bioPreyFarDir * bioPreyFarD;
            }
            float distF = length(toTgtF);
            // extra3.z 存剩余转角。仅新航段和实时目标可以重新定向。
            float deltaF = 0.0;
            if(newLegF || liveAimF){
                float planarF = length(toTgtF.xy);
                if(planarF > max(1.0, 2.0 * pxS)){
                    float alongF = dot(forwardF, toTgtF.xy);
                    float sideF = dot(float2(-forwardF.y, forwardF.x), toTgtF.xy);
                    deltaF = atan2(sideF, alongF);
                    // 巡游取转弯圆到航点的前向切线，近点和掉头最多转半圈。
                    if(!liveAimF && !soundEvtW && !escRun6){
                        float lateralF = abs(sideF) - radiusF;
                        float armF = length(float2(alongF, lateralF));
                        if(armF > radiusF){
                            float arcF = atan2(lateralF, alongF) + asin(saturate(radiusF / armF));
                            if(arcF < -0.001) arcF += 6.2831853;
                            deltaF = (sideF < 0.0 ? -1.0 : 1.0) * clamp(arcF, 0.0, 3.14159265);
                        }
                    }
                }
                if(abs(deltaF) < 0.01) deltaF = 0.0;
            } else if(haveGoal && -p.extra2.w > time){
                deltaF = p.extra3.z;
            }
            // 航点不触发制动，直航只在前方受限时减速。
            float speedGoalF = paceSp;
            if(!liveAimF && deltaF == 0.0 && !soundEvtW && !escRun6 && paceSp > 0.0){
                float2 relF = swimOriginF.xy - boundsCnF.xy;
                float roomF;
                if(diskWp > 0.5){
                    float alongF = dot(relF, forwardF);
                    float discF = alongF * alongF + diskWp * diskWp - dot(relF, relF);
                    roomF = sqrt(max(discF, 0.0)) - alongF;
                } else {
                    float2 edgeF = (boundsExtF.xy - sign(forwardF) * relF)
                                 / max(abs(forwardF), float2(1e-5, 1e-5));
                    roomF = min(edgeF.x, edgeF.y);
                }
                // 按航段剩余时间分配到边界的行程，留出下次转身的空间。
                float remainingF = max(-p.extra2.w - time + dt, dt);
                float edgeSpeedF = max(roomF, 0.0) / (remainingF + radiusF / paceSp);
                speedGoalF = min(paceSp, max(edgeSpeedF, schoolFloor));
                if(fishCruiseF > 115.0) speedGoalF = max(speedGoalF, 0.72 * maxSpdF);
                if(wmOn6 && !flowOnF && !soundLegF){
                    float lookF = radiusF + 0.5 * paceSp;
                    float3 probeF = pos + float3(forwardF, 0.0) * lookF;
                    if(waterAt3P(probeF, fishViewCe, fishViewSe) < 0.75)
                        speedGoalF = 0.0;
                }
                if(soundLegF && isSchool)
                    speedGoalF = max(speedGoalF, schoolPace);
            }
            if(escRun6 || attOn){
                float burstF = 0.35 + 0.65 * smoothstep(0.0, 120.0 * pxS, distF);
                if(attOn && p.extra3.y > 2.5) burstF = min(burstF, 0.45);
                speedGoalF = escSpdF * burstF;
            }
            if(outWF21) speedGoalF = maxSpdF;
            float depthSlopeF = toTgtF.z / max(distF, 1.0);
            float3 desiredF = normalize(float3(forwardF, depthSlopeF)) * speedGoalF;
            if(holdFlowF){
                desiredF = -flowPx3;
                deltaF = atan2(dot(float2(-forwardF.y, forwardF.x), desiredF.xy),
                               dot(forwardF, desiredF.xy));
            }
            accel += (desiredF - vel) * alignKFs;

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
            // 力只改变推进速度和深度，横向转弯由航段的角行程控制。
            float3 flightAccelF = accel - basicAccelF;
            if(fishModeF == 3 && !schoolShow && life < 0.66)
                flightAccelF = -vel * 4.0;
            vel += flightAccelF * dt;
            float maxSwimF = max(maxSpdF * (1.0 + saturate(uMouse.w * 2.0)),
                                 max(paceSp, escRun6 ? escSpdF : 0.0));
            if(flowOnF && !schoolShow) maxSwimF = maxSpdF;
            float speedF = length(vel);
            if(speedF > maxSwimF && speedF > 1e-4)
                vel *= lerp(1.0, maxSwimF / speedF, attOn ? saturate(10.0 * dt) : 1.0);
            if(!flowOnF && !escRun6 && !attOn && !outWF21 && life > 0.7){
                float capF = max(paceSp, 0.0);
                float nowF = length(vel);
                if(fishModeF == 3 && !schoolShow && nowF > 1.0){
                    vel *= maxSpdF / nowF;
                } else if(capF < 1.0){
                    vel *= exp(-4.0 * dt);
                } else if(nowF > 1e-4){
                    float floorF = min(speedGoalF, isSchool ? schoolPace : 0.45 * maxSpdF);
                    if(fishCruiseF > 115.0) floorF = max(floorF, 0.72 * maxSpdF);
                    vel *= min(max(nowF, floorF), capF) / nowF;
                }
            }
            float speedXYF = length(vel.xy);
            // 每帧转角同时受实际行程与角速率限制，低速和零位移不解锁急转。
            float rateF = min(6.0, speedXYF / max(radiusF, 1e-3));
            if(fleeAll6) rateF = min(32.0, speedXYF / max(8.0 * pxS, 1e-3));
            else if(sndTurnW > 0.01)
                rateF = max(rateF, min(12.0 * sndTurnW, speedXYF / max(10.0 * pxS, 1e-3)));
            float movingF = smoothstep(5.0 * pxS, 24.0 * pxS, speedXYF);
            float limitF = rateF * movingF * dt;
            yawStepF = clamp(deltaF, -limitF, limitF);
            yawLeftF = deltaF - yawStepF;
            yawVel += yawStepF;
            if(abs(yawVel) > 3.14159265) yawVel -= sign(yawVel) * 6.2831853;
            pitchVel = cos(yawVel);
            rollVel = sin(yawVel);
            vel.xy = float2(-rollVel, pitchVel) * speedXYF;

            // 通用积分已推进 velStep；用同帧游速替换该步，保留视图变换及洄游回绕。
            float3 driftF = (flowOnF && inWaterCur6 && !schoolShow) ? flowPx3 : float3(0.0, 0.0, 0.0);
            pos += (vel - velStep + driftF) * dt;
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
        }
