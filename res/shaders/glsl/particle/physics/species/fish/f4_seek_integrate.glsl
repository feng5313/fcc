// ============================================================================
// [cs_physics·species/fish/f4_seek_integrate.glsl] 鱼群(type6)④: 特写静态/出水回水/越域目标回返/Reynolds arrive-seek/软推回水/追赶力/二次积分/3D转弯限幅/速度钳/3D航向状态机
// 管线位置: main()体 | 源: 原cs_physics.glsl L4553-L5224 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================
        // === Reynolds速度匹配转向 (飞鸟核心同构) ===
        // 期望速度=巡航×目标方向(单鱼arrive近目标减速) 或 锚速+槽位恢复(群),
        // 比例控制器alignK收敛 → 转向率有界=平滑弧线, 速度方向恒连续可微
        float yawStepF = 0.0;   // 本帧偏航步进(尾摆beatE转弯响应消费)
        // #1869(风主"转身必须伴随大幅度摆尾")R3: 机动需求=EMA目标与当前头
        // 的角差|dF|(**限幅前**, 转身全程持续高值) — 限幅后yawStep被ω钳制
        // 约束+R2e掉头减速v↓→kinC↓, 旧激励源|yawStep|/dt与频率kinC双崩=
        // 慢速转身时尾鳍几乎不动(最不自然); 摆尾激励与限幅后角速度解耦,
        // 由目标角差驱动=转身必见大幅快摆。⚠须声明于fishStatic块外
        // (航向块else内赋值, 尾摆块消费 — 跨块同层可见)。
        float turnNavF = 0.0;
        // #1873R10(风主"掉头/转身必须大幅摆尾"): 行为级掉头激励 — vel与
        // 期望速度velDes的**真实夹角**(180°掉头cos=-1满档)直通尾摆; 旧激励
        // turnNavF=|dF|/0.8是EMA目标残差(EMA τ0.13s+trust²双重磨平→峰值
        // 仅0.4~0.7且滞后半程)=甩尾疲软根因#1。seek块内更新, 尾摆块消费
        // (跨块同层可见, 同turnNavF声明语义)。
        float turnSeekF = 0.0;
        // 期望航向(3D)与转弯激励(带符号: 3D转向角速度的行为平面法线z投影)
        vec3 turnAim3D = vec3(0.0);
        bool turnAimOn = false;
        float turnPhase = -1.0;
        float turnOmegaF = 0.0;
        if(fishStatic){
            // 特写静态锁定: 位置/速度冻结+头朝屏幕右(侧影展示)
            vel = vec3(0.0);
            yawVel = -1.5707963; pitchVel = 0.0; rollVel = 1.0;
            roll = 0.0; pitch = 0.30;
        } else {
            // #1955(风主17:15钦定最终语义): 鱼每帧检测自身是否在水面内,
            // **不在水面(裸mask<0.5, 图外=0自动含)→立刻自杀淡出**(life快速
            // 衰减~0.4s, 走统一死亡回收) — 终极兜底, 任何漏网(出生异常/游出/
            // 瞬态)都活不过一帧检测; 软边带0.5~0.95不算"水面外"(保留v22b拉回
            // 深水的活动自由度)。特写(fishStatic)/展台(schoolShow)语义豁免。
            // ⚠改本地life变量(L343声明, L6062写回p.velLife=vec4(vel,life)) —
            // 直改p.velLife.w被写回覆盖=死码(v22b阀块同款教训)。
            // #1955(风主17:33 probe23: 贴图底y-350~352各年龄鱼持续自杀): 水面
            // 线框下部画出图外→栅格化图底blur尾<0.5→追到线框下部意图水域的鱼
            // 被误杀。图边带14px内(waterAt3同款dE语义)豁免自杀 — 贴边由v22b
            // 0.95判定拉回深水(不滞留), 线框画入图内的意图水域不误杀。
            {
                vec2 rHSu; vec2 lSu = maskLocal19(pos.xy, rHSu);
                float dESu = min(rHSu.x - abs(lSu.x), rHSu.y - abs(lSu.y));
                bool edgeSu = dESu < 14.0 && waterAt3(pos.xy) > 0.25; // 贴边+非深陆
                // #1955(风主18:19"鱼游出水面过1秒才自杀"): 首试阈值0.8过杀
                // (23→320), 二试v22b 12×力过冲甩对岸(→381)均已回退 — 1秒
                // 视觉延迟的真身=淡出动画时长(8×dt≈0.4s衰减+感知) — 淡出
                // 速率8→20×dt(0.15s衰完), 视觉"游出即消失"。
                if(uWaterMaskActive > 0.5 && !schoolShow && !edgeSu
                   && waterMaskAt(pos.xy) < 0.5){
                    life *= max(0.0, 1.0 - 20.0 * dt);
                    vel *= 0.85;   // 淡出期快速减速
                }
            }
            // #1955 v19g(风主#8985"出水立刻回水"): 出水鱼**全速返水** — arrive
            // 减速使岸上鱼7~30px/s磨蹭(实测), mask场景出水鱼巡航×1.6直到入水
            // (行为级赶回; 配合v19h深水场点目标=一次直线冲刺回河)
            // v21: outWF21布尔下放seek块消费(v21b群游全速回归/单鱼arrive豁免)
            // #1955(风主#8989实拍153807"图底边一排鱼"): waterAt3图外=贴边最近点
            // 求值(#1800图边放行语义, 贴水边=水) → 图外鱼恒判"在水"=outWF21
            // 永false → 游出图的鱼不回水, 滞留图边徘徊。修复: 图外(局部坐标超
            // mask矩形)显式视为水外触发回水 — waterFieldAt的clamp贴边cell场点
            // =图内最近水, 拉回方向正确; 图内判定改裸mask值(waterMaskAt<0.5,
            // 去掉waterAt3的图边14px软边赦免 — 赦免带内鱼被视为"在水"不回水
            // =贴图边徘徊根因之一)。
            // #1955(风主16:41精确定位"2~4s贴水面外+5~10s游到天空, 13s才收敛"):
            // 新生鱼恒向巡游直线四散(实测y上限2s=-29→13s=409图外), 回水收敛
            // 慢5倍于理论 — 出生后即拉回+下限提速。
            vec2 rHW21o; vec2 lW21o = maskLocal19(pos.xy, rHW21o);
            bool outsideImg21 = abs(lW21o.x) > rHW21o.x || abs(lW21o.y) > rHW21o.y;
            // #1955(风主16:52终审probe12: 30%鱼游出椭圆19s不收敛, y到图外162px):
            // ①去掉fishModeF!=3排除 — 洄游鱼(mode3)出水同样回水(风主#8985钦定
            // "每帧检测是否在水里, 出水立刻切换目标回水"适用于全部鱼; 洄游的
            // 顺流穿越由入水后行为恢复, 水域约束优先于物种语义);
            // ②判定阈值0.5→0.95 — blur软带(0.5~0.99)的贴岸/贴缘徘徊鱼
            // (probe17实测y上限-85=椭圆上缘外19px稳态滞留=风主"水面外部
            // 附近"根源)全部纳入回水, 回水目标=场深水点(实心内) — 与出生
            // 实心0.99钦定对齐(出生禁软边, 活动同样不留软边)。
            bool outWF21 = uWaterMaskActive > 0.5 && !schoolShow
                           && (outsideImg21 || waterMaskAt(pos.xy) < 0.75)
                           && waterFieldOk();
            if(outWF21){
                // 回水下限=绝对180px/s(不随pxS缩水, RT≈0.65×时旧78px/s拖13s;
                // 180实测≈1.5s回200px, 视觉"立即回水")
                maxSpdF = max(maxSpdF * 1.6, 180.0);
                // v22b(风主#8989实测3~15px/s滞留根治): 出水期力级替换 — accel=
                // 6×maxSpd向水(场最近深水点)+切向30%保留, 对抗分量丢弃。
                // #1992(风主#9109"边缘方向/弯曲跳变"): 0.95全软带硬替换=力
                // 阶跃根因 → 阈值降至水线0.75且力按水深渐入(0.75→0.35满档,
                // 出图恒满档); 软带(0.75~0.95)由航点水前视提前换向平滑承载。
                float mW21 = waterMaskAt(pos.xy);
                vec2 toWV = waterFieldAt(pos.xy, true) - pos.xy;
                float twV = length(toWV);
                if(twV > 1.0){
                    vec2 dirWV = toWV / twV;
                    vec2 aTanV = accel.xy - dirWV * dot(accel.xy, dirWV);
                    float kW21 = outsideImg21 ? 1.0 : smoothstep(0.75, 0.35, mW21);
                    accel.xy = mix(accel.xy,
                                   dirWV * (maxSpdF * 6.0) + aTanV * 0.3,
                                   kW21);
                }
            }
            // === #1992(风主#9109) 越域目标回返: 目标驱动, 替代硬位钳 ===
            // 出域鱼的目标=域内最近点(0.9×余量), seek行为转向回域; 回域后
            // 航点系统自然接管。mode3洄游恒向穿越/展台豁免; mask场景mode2
            // 的xy由水面域承载(只回z), 同旧位钳豁免语义。
            // #2032(风主钦定"航点决策的深度抑制去除干净"): z(水深)越域判定
            // /回返=生物网格全域(格1..62外才回返) — 旧按boundsExtF(0.4×缩放
            // /发射盒z带)判z越域=单鱼巡游深度钉死中部~40%根因(wpZhabit全域
            // 抽取的航点z被本块目标改写抵消); xy仍按活动域(游动域语义保留)。
            if(fishModeF != 3 && !schoolShow){
                float zCnG = (uBioGridMin.z + uBioGridMax.z) * 0.5;
                float halfZG = max((uBioGridMax.z - uBioGridMin.z) * 0.5, 1.0);
                if(diskWp > 0.5){
                    vec2 relDR = pos.xy - boundsCnF.xy;
                    float rlDR = length(relDR);
                    if(rlDR > diskWp * 0.98){
                        vec2 inDR = (rlDR > 1.0) ? relDR / rlDR : vec2(1.0, 0.0);
                        // #2032: z保持鱼当前深度(旧=boundsCnF.z拉回域心=圆盘
                        // 模式深度抑制), 盘外只回xy盘
                        targetF = vec3(boundsCnF.xy + inDR * diskWp * 0.90, pos.z);
                    }
                } else {
                    vec3 relBR = pos - boundsCnF;
                    vec3 limBR = boundsExtF * 0.98;
                    bool maskXYR = (fishModeF == 2 && inWaterF);
                    bool outBR = (!maskXYR && (abs(relBR.x) > limBR.x
                                              || abs(relBR.y) > limBR.y))
                              || abs(pos.z - zCnG) > halfZG;
                    if(outBR){
                        vec3 tgtTR = clamp(relBR, -limBR * 0.90, limBR * 0.90);
                        if(maskXYR) tgtTR.xy = relBR.xy;
                        targetF = boundsCnF + tgtTR;
                        // z回返目标=网格界内最近点(0.92余量, 保持深度)
                        targetF.z = clamp(pos.z, zCnG - halfZG * 0.92,
                                                zCnG + halfZG * 0.92);
                    }
                }
            }
            vec3 toTgtF = targetF - pos;
            float distF = length(toTgtF);
            // #1869(风主#8621"原地快速旋转/抖动")R2e/f: velDes与vel夹角余弦
            // — 大夹角(掉头中)时R2e减速转身+R2f豁免vmin。dump根因: 驱散交互
            // 高刚度seek(×3.2)+vmin钳(0.55maxSpd恒拉)=鱼被迫恒速小半径
            // (dump实测20px)螺旋打转280°+; 真实鱼掉头=先减速→转身→加速。
            float cosSeekF = 1.0;
            if(distF > 1.0 && maxSpdF > 1.0){
                // 夹角>~72°(cos<0.3)期望速度模长衰减至30~100%线性(cos=-0.5
                // →30%地板): 方向引导保留, 速度期望↓=自然减速入弯转身
                float vlBF = length(vel);
                // #9270(风主): 夺食全过程脱离群游 — attOn走单鱼arrive-seek
                // (夺食四阶段速度节奏: 冲刺/前冲/绕行0.45×慢速游/掉头减速)
                // #9272R2: 逃离(evtW)保持群游seek(头鱼带群, 成员跟随)
                if(isSchool && !attOn){
                    // #1955 v21b(风主#8989"出水鱼没有立刻回归"根治): 群游成员
                    // 出水→期望速度=**全速直指场最近深水点**(z=0) — 旧"锚速+
                    // 1.6×槽位恢复"=比例控制器, 近距槽位/慢锚期velDes仅6~22px/s
                    // =水外磨蹭(实测spd 6~8px/s, dTgt=14px也爬行); 水域约束优先
                    // 于编队, 全速直线回归(maxSpdF已由v19g抬到≥120pxS), 入水后
                    // 槽位恢复自动归队。场查询=水cell中心, 方向恒有效。
                    vec3 velDesF;
                    if(outWF21){
                        vec2 dwR21 = waterFieldAt(pos.xy, true);
                        float dwL21 = max(length(dwR21 - pos.xy), 1.0);
                        velDesF = vec3((dwR21 - pos.xy) / dwL21, 0.0) * maxSpdF;
                    } else {
                        // 群: 移动编队控制 — 期望速度=锚速+槽位恢复项(比例1.6/s);
                        // 成员速度匹配锚点=随群整体游动, 限幅1.12×巡航(短暂超速追槽)
                        // #1790R4(风主#8402"驱散不分群/单鱼"): 群/单鱼统一目标偏转
                        // (mixCap块对所有鱼同构); 群的整体鼠标响应由锚点导向块
                        // 承载(吸引=锚滑向鼠标=以鼠标为中心的团; 驱散=锚保持
                        // 1.5R外=整群让位), 成员不再有交互期特殊分支。
                        if(fishSteerW > 0.001 && fishSteerOrbit > 1.5){
                            velDesF = anchorVelF + toTgtF * 1.6;
                        } else {
                            // 到了点也不把期望速度写成 0, 否则整群被刹在下限上.
                            vec3 dirSeek = (distF > 1.0) ? (toTgtF / distF)
                                         : ((length(anchorVelF) > 1.0) ? normalize(anchorVelF)
                                                                       : vec3(0.0));
                            velDesF = dirSeek * paceSp;
                        }
                    }
                    float capF = (fishSteerW > 0.001 && fishSteerOrbit > 1.5)
                               ? maxSpdF * 1.12 : max(paceSp, 1.0);
                    float vdLenF = length(velDesF);
                    if(vdLenF > capF) velDesF *= capF / vdLenF;
                    // #2032(风主钦定"不应该有任何轴向偏好或压制"): 旧#1909R3
                    // 垂直分量限幅35%巡航(非交互期)整体删除 — 期望速度3D各向
                    // 同性, 深度变化与水平变化同权; 总速上限capF已保证速度预算
                    // 不超支(槽位z恢复的分量也在capF内竞争, 无预算独占)。
                    if(length(velDesF) > 1.0){
                        turnAim3D = normalize(velDesF);
                        turnAimOn = true;
                    }
                    if(vlBF > 1.0 && vdLenF > 1.0){
                        cosSeekF = dot(velDesF, vel) / (vlBF * vdLenF);
                        // #9201: 掉头减速折扣仅吸引语义(回转抢食减速入弯) —
                        // 驱离=逃命, 掉头期期望速度全额(#1873R9g掉头不减速
                        // 延伸): 旧驱离掉头期velDes砍到30%≈当前巡航速=零加速,
                        // 掉头完成后才向2.1×maxSpdF起步, 0.3s达速不达标根因
                        if(cosSeekF < 0.3 && fishSteerW > 0.001
                           && fishSteerOrbit > 1.5)
                            velDesF *= 0.30 + 0.70 * clamp((cosSeekF + 0.5) / 0.8, 0.0, 1.0);
                    }
                    accel += (velDesF - vel) * alignKF;
                } else {
                    // 单鱼: arrive-seek (近目标35%减速盘旋)
                    // #1993: arrive减速带统一120pxS固定(内置鱼群原语义;
                    // 原#8854R11鱼缸O3带随R14双轨删除)
                    float arrRF = 120.0 * pxS;
                    vec3 seekDirF = toTgtF / distF;
                    // #1955 v21b: 出水鱼arrive减速豁免 — 近距目标0.35×减速=
                    // 岸边低速徘徊; 出水期期望速度恒满档(maxSpdF≥120pxS),
                    // 入水后恢复正常arrive语义。
                    // #1967 R23: nearTgtF(钳制妥协点/延伸后仍贴身<240pxS)
                    // 同豁免 — 妥协点不是目的地(到达后走廊换新目标), arrive
                    // 减速盘旋=金枪减速到0.35×不动/贴边徘徊/驱离卡住三症状
                    // 根因; 豁免后恒速巡游/逃离, 快速摆尾由turnSeekF跟随。
                    float arriveF = (outWF21 || nearTgtF) ? 1.0
                                       : smoothstep(0.0, arrRF, distF);
                    float paceF = (fishSteerW > 0.001)
                                ? (0.35 + 0.65 * arriveF) : 1.0;
                    // #2033: 状态机③绕行相=慢速游(extra3.y>2.5, 期望速度钳
                    // 0.45× — 减速转弯绕鼠标慢速游2~3秒)
                    if(fishSteerW > 0.001 && p.extra3.y > 2.5)
                        paceF = min(paceF, 0.45);
                    vec3 velDesiredF = seekDirF * ((fishSteerW > 0.001)
                                      ? maxSpdF * paceF : paceSp);
                    float vdLenBF = length(velDesiredF);
                    if(vlBF > 1.0 && vdLenBF > 1.0){
                        cosSeekF = dot(velDesiredF, vel) / (vlBF * vdLenBF);
                        if(cosSeekF < 0.3 && fishSteerW > 0.001){
                            // #1871: 掉头减速下限按交互回转权重插值 — 非交互
                            // 巡游掉头0.30(#1869 减速入弯转身)。
                            // #8854R11(风主#8857钦定夺食时序"超越3~8身长后
                            // 减速转向掉头"): 吸引回转段0.30→0.45 — 旧0.85
                            // "C-start不减速"+vmin地板=高速小半径绕掠过点
                            // =原地疯狂旋转; 减速掉头=慢速大弧转身(位置上
                            // 不再高速绕圈), 对准后orbA→0加速冲回鼠标。
                            // #9201: 驱离(fishSteerOrbit<1.5)=逃命掉头不减速
                            // (loKF=1.0全额期望速度; 600px远点大半径无小半径
                            // 绕圈风险) — 旧驱离orbit∈[0,1.5)落mix(0.30,0.45)
                            // 同款减速=逃离0.3s达速不达标根因之一
                            float loKF = (fishSteerW > 0.001)
                                       ? (fishSteerOrbit > 1.5
                                          ? mix(0.30, 0.45, fishSteerOrbit - 2.0)
                                          : 1.0)
                                       : 0.30;
                            velDesiredF *= loKF + (1.0 - loKF)
                                         * clamp((cosSeekF + 0.5) / 0.8, 0.0, 1.0);
                        }
                    }
                    accel += (velDesiredF - vel) * alignKF;
                    if(length(velDesiredF) > 1.0){
                        turnAim3D = normalize(velDesiredF);
                        turnAimOn = true;
                    }
                }
                // #1873R10: turnSeekF=行为级掉头甩尾激励 — cosSeekF(vel·velDes
                // 归一)直通: 掉头107°+开始激励(cos=0.30), 180°满档(cos=-0.55
                // 饱和); ×速度信任门(0.35~0.55巡航)。
                // ★#9161: 信任基准cruiseBaseF(强化前巡航, L2458定义) — 旧门
                // 比vl/maxSpdF在交互期被maxSpdF×(1+1.2w)≈2.2稀释(vl≈0.9×
                // 巡航→比值0.41→信任仅30%), C-start初期爆发被磨平; 非交互期
                // cruiseBaseF≡maxSpdF零变化。
                turnSeekF = smoothstep(0.30, -0.55, cosSeekF)
                          * smoothstep(0.35, 0.55, vlBF / cruiseBaseF);
            }

            // 单鱼微扰fbm3每帧噪声力已删除(#9167风主: 方向变化必须行为/目标
            // 驱动, 禁止每帧噪声) — 旧块以30×activity×pxS噪声力持续注入accel,
            // 巡航鱼方向≈43°/s持续摆动源; #9106速度门/#1992只是治标。游动
            // 有机感由航点系统承载(bioStepWp随机偏转±20~72°+2~10格步进+
            // wpZhabit带重抽+3~6s窗口), 群游本就零扰动力。

            // #9231(风主"转向原因只能是航点变化"): 水面mask软推(力级转向)已删
            // — 边界/水域规避由航点决策承载(bioStepWp避边2格/出水域落选/越界
            // 截断至界内)。

            // === 软推回水(积分前力语义): 岸上鱼向水内推+向岸动量阻尼 ===
            // 门控场景级(inWaterF=false的出水鱼同样回推); mode3豁免
            {
                float landChkH = (fishModeF==3 && !schoolShow)
                               ? 1.0 : waterAt3(pos.xy);
                if(uWaterMaskActive > 0.5 && !schoolShow && landChkH < 0.5){
                    vec2 eH = vec2(2.0, 0.0);
                    float gxH = waterAt3(pos.xy + eH) - waterAt3(pos.xy - eH);
                    float gyH = waterAt3(pos.xy + eH.yx) - waterAt3(pos.xy - eH.yx);
                    vec2 nInH = vec2(gxH, gyH);
                    if(dot(nInH, nInH) < 1e-10){
                        // 梯度退化(深陆0区): 指向最近水点; 无水场→流浪者消散
                        if(waterFieldOk()){
                            nInH = waterFieldAt(pos.xy, false) - pos.xy;
                        } else {
                            nInH = vec2(0.0);
                            life = min(life, 0.66);
                        }
                    }
                    if(dot(nInH, nInH) > 1e-12){
                        nInH = normalize(nInH);
                        float vnH = dot(vel.xy, nInH);
                        accel.xy += nInH * 400.0;
                        if(vnH < 0.0) accel.xy += nInH * (-vnH) * 5.0;
                    }
                }
            }
            // === 生物网格行为力(积分前): 逃离/追击/群游追赶, 全力驱动 ===
            if(uBioGrid.x > 0.5 && !fishStatic && length(vel) > 1.0){
                if(bioThreatD < 1e8){
                    float urgN = clamp(1.0 - bioThreatD / max(2.0 * bioThreatLen, 1.0),
                                       0.0, 1.0);
                    if(urgN > 0.001){
                        // #9231(风主): 逃离/躲避=事件驱动**新航点决策**(最高速度
                        // 挡位×固定2秒, 方向=远离威胁, 见航点决策块) — 力级转向
                        // 删除; 仅保留panic状态标记(渲染摆尾/姿态/强化消费)。
                        p.extra2.y = clamp(max(p.extra2.y, urgN), 0.0, 0.98);
                        // #2033(风主#9267): 小鱼加速逃离后10秒内不再夺食
                        // (块首L2246门消费 — 吸引fishSteerW清零)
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
            // #9270: attOn夺食期跳过 — schoolHeadPos/anchorVelF未维护(群游
            // 决策链已旁路), 朝其加速=朝原点假目标拉扯
            // #9272R2: 逃离(evtW)保持群游(成员追头鱼, 群不散)
            if(isSchool && !attOn && life > 0.7 && schoolPace > 1.0){
                if(schoolAmHead){
                    float sHdL = length(vel);
                    if(sHdL <= 1.0 && length(anchorVelF) > 1.0)
                        accel += normalize(anchorVelF) * schoolPace * 2.0;
                } else {
                    float sNowF = length(vel);
                    if(sNowF < schoolFloor && bioThreatD >= 1e8){
                        // #9277(风主): 追赶方向=头鱼航点(群去向汇合点;
                        // 旧=头鱼当前位置追移动靶); evtW/schoolHeadWp
                        // 无效时回退头鱼当前位置
                        vec2 dirL = (dot(schoolHeadWp.xy, schoolHeadWp.xy) > 1.0)
                                  ? schoolHeadWp.xy - pos.xy
                                  : schoolHeadPos.xy - pos.xy;
                        if(!schoolHaveHead || length(dirL) < 8.0 * pxS){
                            if(length(schoolHeadVel.xy) > 1.0) dirL = schoolHeadVel.xy;
                            else if(length(vel.xy) > 0.5) dirL = vel.xy;
                            else dirL = anchorVelF.xy;
                        }
                        if(length(dirL) > 0.5)
                            accel += vec3(normalize(dirL), 0.0) * schoolPace * 2.0;
                    } else if(sNowF <= 0.5 && length(anchorVelF) > 1.0){
                        accel += normalize(anchorVelF) * schoolPace * 2.0;
                    }
                }
            }

            // idle悬停阻尼(渐停, 方向保持)
            if(fishSteerW <= 0.001 && !isSchool && paceSp < 1.0 && !fishStatic)
                accel -= vel * 8.0;

            // === 游动力二次积分 (飞鸟/昆虫同构) ===
            // #1778R8x(风主#8366"抖动没修好"): mode3消亡鱼(life<0.66)
            // **力拦截** — flightAccelF替换为速度指数衰减(4/s, 0.3s冻结),
            // 覆盖seek/wander/分离/槽位全部力源(单点拦截); 消亡鱼静止
            // 渐隐(⊥)或滑行渐隐(∥), 恒速钳/下限钳已另行豁免
            // #1800: 洄游群(fsv9)经fishModeF同享(旧仅真实mode3=parity缺口)
            vec3 flightAccelF = accel - basicAccelF;
            if(fishModeF==3 && !schoolShow && life < 0.66){
                flightAccelF = -vel * 4.0;
            }
            // === 转弯检测(3D): 速度方向变化=转弯, 与视角/轴向无关 ===
            // 积分前的速度方向: 本帧全部力造成的净转向共用一个角速度上限.
            vec3 velDir0F = vec3(0.0);
            bool velDirOkF = length(vel) > 1.0;
            float spd0F = velDirOkF ? length(vel) : 0.0;
            if(velDirOkF) velDir0F = normalize(vel);
            vel += flightAccelF * dt;
            pos += flightAccelF * dt * dt * 0.5;
             // 角速度与实际游速成正比: 6×(v/慢游基准) — 巡航速π掉头约0.5s,
             // 慢鱼更慢(弧度建立时间与游速匹配; 原2π=0.2s急转变嫌太快).
             // 转弯本身要求至少慢游速度, idle 鱼先提速再转, 不原地转.
             // ★#9161 C-start爆发转向: 行为急转需求(turnSeekF=velDes与vel
             // 大夹角, 行为目标级)时ω上限摆脱"∝当前速度"耦合 — w.jpg实测
             // 大掉头120°需0.78~0.92s(旧3×vl/slowRef=155°/s钳制精确吻合),
             // 钦定0.2s强力摆尾急转; 真实鱼C-start stage1(20~60ms)全身
             // S形发力ω可达2000°/s+, 不依赖前进速度。
             // ★#2029(风主#9236): 全鱼转弯速度×2(耗时减半) — ①常规上限
             // 3→6×(v/slowRef); ②C-start地板3+13=16rad/s(0.2s转180°)→
             // 6+26=32rad/s(0.1s转180°); 掉头完成cosSeekF>0.30→激励归零
             // →ω自然回落。摆尾/身体弯曲自动跟随: turnSeekF→beatE快充
             // τ0.055s+turnOmega→bendTgtB(κ=ω/v随ω×2自动加倍), 既有链路
             // 零新增。
             if(velDirOkF && length(vel) > 1.0){
                 float slowRef = max(baseNow * 1.5 * wobSp, 1.0);
                 float vl = length(vel);
                 float wMax = 6.0 * vl / slowRef;             // #2029: 3→6 转弯速度×2
                 wMax = max(wMax, 6.0 + 26.0 * turnSeekF);   // #2029: 16→32rad/s(180°掉头0.2s→0.1s)
                vec3 vn = vel / vl;
                // 3D航向变化: 轴=axisW(模=sin dAng), 角=dAng∈[0,π]
                vec3 axisW = cross(velDir0F, vn);
                float dAng = atan(length(axisW),
                                  clamp(dot(velDir0F, vn), -1.0, 1.0));
                // 反向奇异兜底: v0≈-v1时axisW→0, 取与世界天顶(z, #1993统一)
                // 垂直方向兜底
                if(dot(axisW, axisW) < 1e-10 && dAng > 1.0){
                    axisW = cross(velDir0F, vec3(0,0,1));
                    if(dot(axisW, axisW) < 1e-10) axisW = vec3(1,0,0);
                }
                float ang = 0.0;
                if(turnAimOn){
                    // 与期望航向的3D夹角(turnPhase判定): 符号取与axisW同侧
                    vec3 crsA = cross(vn, turnAim3D);
                    float angA = atan(length(crsA),
                                      clamp(dot(vn, turnAim3D), -1.0, 1.0));
                    ang = (dot(crsA, axisW) >= 0.0) ? angA : -angA;
                }
                // 转向率随剩余角差衰减(接近对准减速, 防过冲回摆S形)
                wMax *= mix(0.35, 1.0, smoothstep(0.05, 0.50, abs(ang)));
                float lim = wMax * dt;
                // 弯曲激励: 实际执行角位移在行为平面法线(z)的投影/dt(带符号)。
                // 纯俯仰(上浮/下潜)投影恒0=不弯; 水面转弯全额; 直线穿越恒0。
                float execK = min(1.0, lim / max(dAng, 1e-4));
                turnOmegaF = axisW.z * execK / max(dt, 1e-4);
                // 掉头提速仅水平转弯生效(非水平=纯俯仰/深度往返不提速)
                if(turnAimOn && abs(ang) > 0.35 && vl < slowRef
                   && (paceSp > 1.0 || fishSteerW > 0.001)
                   && abs(turnOmegaF) > 0.25)
                    vl = slowRef;
                // 转弯中不减速: 对向分力先抵掉的速度补回来, 走等速弧线.
                if(abs(ang) > 0.20) vl = max(vl, spd0F);
                // 限幅: 超出ω上限时把速度方向绕axisW旋转回lim (Rodrigues)
                if(dAng > lim && dot(axisW, axisW) > 1e-12){
                    vec3 axN = normalize(axisW);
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
                // #1778R8o(风主#8366"点击驱离效果微弱, 参考飞鸟"): 恢复mode3
                // 鼠标boost且系数0.6→1.0=飞鸟同款×2 — R8n误禁boost致点击
                // 驱离只剩转向无加速(效果微弱); "越来越快"根因(槽位恢复渐涨
                // +软推+6.4绕过cap)已另行根治, boost是0.5s瞬发冲量非渐涨源
                float scatterBoostF = clamp(uMouse.w * 2.0, 0.0, 1.0);
                float maxSpdEffF = max(maxSpdF * (1.0 + scatterBoostF), paceSp);
                float spd3F = length(vel);
                // #1790R3: 交互期上限钳**下行软化** — 吸引穿掠→回转段切换
                // 速度目标骤降, 硬钳一帧急刹=瞬移观感; 10/s指数逼近自然减速
                // 入弧。上行钳(防速度渐涨)与非交互期硬钳语义不变。
                if(spd3F > maxSpdEffF){
                    float kCapF = (fishSteerW > 0.001) ? min(1.0, 10.0 * dt) : 1.0;
                    vel *= mix(1.0, maxSpdEffF / spd3F, kCapF);
                }
                // 巡航下限: 群成员0.55(移动编队下槽位跟踪不减速停悬);
                // maxSpdF=0(vfxF=0特写)时下限同为0 → 与上限钳0不冲突
                // #1778R8w(风主#8366"垂直阻挡淡出变疯狂抖动"): 下限钳豁免
                // 消亡中鱼(life<0.7) — ⊥冻结鱼在blur带0.5±翻转, 0.55侧帧
                // 被下限钳唤醒vmin=24px/s, 0.45侧帧再冻结=速度0↔24振荡+
                // 位置两侧抖动根因; 消亡鱼应静止渐隐(⊥)或滑行渐隐(∥)
                // #1909R3(风主#8824"群游效果微弱"): 群成员vmin跟随锚速 —
                // 旧0.55×巡航恒生效: 慢锚期(锚16px/s)成员被迫43~54px/s不停
                // 冲过槽位往返=编队松散嗡嗡作响; 新地板=max(28%巡航, 1.15×
                // 锚速): 群快成员快(移动编队), 群停成员随停(槽位轨道自转维持
                // 活性, 饵球差速旋转=饵球活着); 单鱼0.45原语义不变。
                float vminF = isSchool
                    ? max(maxSpdF * 0.08, length(anchorVelF) * 0.85)
                    : maxSpdF * 0.45;
                // #1873R11(风主"快速鱼任何时候都应该快速, 慢下来就会死"):
                // ram ventilation — 远洋速游鱼(巡航≥115px/s@1080: 蓝枪150/
                // 黄鳍135/蓝旗140/鲣128/银鲨122)呼吸依赖持续游动, 无悬停
                // 行为 → 巡游下限0.72×maxSpd; 慢速鱼0.45悬停巡游语义保持。
                if(fishCruiseF > 115.0) vminF = max(vminF, maxSpdF * 0.72);
                // #1873R9g(风主钦定终版): **掉头一律不减速+大幅摆尾** —
                // vmin恒生效(旧cosSeekF<0.25急转豁免/"减速转身本能"注释
                // 已废, 与钦定对抗): 掉头=速度保持+快速转向(yaw ω上限)+
                // beatE满档大幅摆尾(C-start甩尾), 逃离目标600px远点保证
                // 大半径弧线(无小半径原地螺旋回归风险——旧#8621原地转圈
                // 根因是seek小半径对抗, 已由逃离行为状态机根治)。
                // 豁免仅保留: 消亡鱼(life<0.7)与特写(maxSpdF=0)。
                // #1909R3(风主#8824"小鱼群群游效果微弱"续): 群成员vmin改按
                // 【锚系水平速度】兜底 — 旧按总速length(vel): z速大时(垂直
                // 限幅前258px/s)总速恒过阈=水平面停滞无兜底=俯视成员呆立。
                // 群: 水平分量<地板→只放大水平分量(z保持)。
                // #1967 R24(根因1修复): 单鱼同构改水平分量兜底 — z深度带
                // 重抽→z速大→总速恒过阈=xy停滞无兜底(8620实测19/60卡住,
                // alignDeg 77~103°=yaw⊥3D速度实锤); 水平分量<地板→只放大
                // 水平分量(z保持), z振荡不再掩盖xy停滞。
                // #2032(风主钦定"不应该有任何轴向偏好或压制"): 下限钳改3D
                // 总速地板(方向不变, 纯垂直游同样保活) — 旧#1909R3/#1967R24
                // 水平分量地板(hSpdF<vmin只放大vel.xy)=水平轴向偏好: z全域
                // 漫游后垂直游被强拉水平分量=深度变化的水平陪衬压制。
                if(maxSpdF > 1.0 && life > 0.7){
                    float spdVF = length(vel);
                    if(spdVF < vminF && spdVF > 0.01)
                        vel *= min(vminF / spdVF, 1.25);
                }
                // 非鼠标: 速度停在当前档. 分离不能再往上抬.
                // #9201: 捕食威胁期(bioThreatD<1e8)豁免下行钳 — 威胁逃离
                // 全速(模带地板maxSpdF承载), 旧钳paceSp把威胁逃离压回巡航速
                if(fishSteerW <= 0.001 && bioThreatD >= 1e8 && !isSchool){
                    if(paceSp < 1.0){
                        // idle残余模钳(渐停阻尼在积分前; 方向保留)
                        float sCr = length(vel);
                        if(sCr > 2.0 * pxS) vel *= (2.0 * pxS) / sCr;
                    }
                    else {
                        float sCr = length(vel);
                        if(sCr > paceSp) vel *= paceSp / sCr;
                    }
                }
                if(isSchool && fishSteerW <= 0.001 && bioThreatD >= 1e8){
                    float sCr = length(vel);
                    if(sCr > max(paceSp, 1.0)) vel *= paceSp / sCr;
                }
                // 头鱼先锁巡游速度, 后面朝向跟这个速度走.
                // #9201: 逃离期(鼠标驱离/捕食威胁)豁免模锁 — 模锁双向钳到
                // schoolPace≈0.9maxSpdF, 头鱼被恒压回巡航速=逃离0.3s达速
                // 不达标头号根因; 逃离期头鱼速度由行为力承载(E1驱离velDes
                // 全额+seek刚度, dt守卫钳0.85仍一步85%)
                // #9279: schoolPace已统一(去wobSp)=头鱼恒群速
                if(schoolAmHead && life > 0.7 && schoolPace > 1.0
                   && fishSteerW <= 0.001 && bioThreatD >= 1e8){
                    float sHd = length(vel);
                    if(sHd > 1.0)
                        vel *= schoolPace / sHd;
                    else if(length(anchorVelF) > 1.0)
                        vel = normalize(anchorVelF) * schoolPace;
                }
            }

            // #1790R4(风主#8403"行为驱动, 禁止硬改位置/速度"): 旧C-start逃逸块
            // (速度矢量直转+幅度硬提升)已整体删除 — 100ms级摆尾转向+加速由
            // 行为强化块唯一承载: 刚度×(1+9w)(τ≈40~70ms全转)+期望速度
            // ×(1+1.2w)(seek比例控制器=力, 合法行为驱动); 转身中途惯性减速≈
            // ln2/τ≈25~35ms=真实鱼类C-start急停急转节律。

            // #1992(风主#9109"禁止硬编码改写位置"): 域盒保险位钳(1.15×硬钳
            // pos)已删除 — 越域由上游"越域目标回返"(目标驱动)+航点前视提前
            // 转向承载, 位置变化全部走速度积分。

            // #1778R9: 硬投影块删除 — 触碰∥/⊥分流功能已并入上游统一
            // 状态机(R9三态); 本块位置在cap/积分之后属架构倒挂(速度修改
            // 绕过cap=多层补丁相互覆盖的结构性根因)。


            // 软推回水/威胁/捕食方向修正已移积分前(力语义)

            // === 3D航向状态机 (飞鸟同构: yaw=atan(-vx,-vz)) ===
            // #1778R8n(风主#8366"逆风侧游动速度越来越快"根治): mode3恒速
            // 行进钳放在**所有速度修改源之后**(cap块/硬投影/软推+6.4每帧/
            // R8h加速度) — 实测群形成期meanSpd 40→55渐涨(槽位恢复+分离力
            // 随密度增强)+cap后软推恒定+6.4超速绕过cap; 洄游=严格恒速巡游
            // (生物学正确), maxSpdF=0(vfxF=0特写)不钳。
            // #1778R8x(风主#8366"换姿势疯狂抖动"): 恒速钳**豁免消亡鱼**
            // (life<0.7) — ⊥冻结鱼(vel=0)下帧seek加速到2px/s→恒速钳直接
            // 拉满55px/s→飞出→再撞岸再冻结=抖动换姿势根因; 消亡鱼速度
            // 由冻结(⊥)或滑行(∥)语义决定, 严禁拉起
            if(fishModeF==3 && !schoolShow && maxSpdF > 1.0 && life > 0.7){
                float spd3mF = length(vel);
                if(spd3mF > 1.0) vel *= maxSpdF / spd3mF;
            }
            // 头≡3D速度的水平方向; VS侧pitch=atan(vy,|vxz|)补垂直 → 头≡3D速度。
            // 分量EMA仅作平滑中间量, 权威朝向yawVel用角度最短弧直接平滑;
            // 大角差(>45°)立即贴合(头必须跟速度), 小角差快速平滑;
            // 门限随巡航速度缩放 — 慢鱼(鲸15px/s)巡游时trust不全冻结
            {
                // #1909R3(风主#8824/#8825): trust门水平速度按【锚系水平面】取模 —
                // 旧spdHF=length(vel.xz)是平视锚(0°)的水平面; 锚90°(内置鱼,俯视
                // 水面)的水平面=屏幕xy! R2b锚角化时漏改 → 垂直/斜向游动鱼
                // spdHF≈0 → trust=0 → yaw冻结在出生值 = 头-运动方向失配残留+
                // heading-first后"出生统一方向冲边缘钉死"的直接根因之一。
                float spdHF = length(vel.xy);
                // #1873R7(#8806风主"鱼群/鱼缸都有原地朝向疯狂跳变"彻查):
                // 旧门限min(15pxS,0.55maxSpd)/min(35pxS,1.15maxSpd)=绝对像素值
                // (4K下30~70px/s)恰落速度噪声带 — 行为力平衡残余使vel方向
                // 帧间翻转, yawRaw=atan(-vx,az)满程噪声角以trustF²权重进EMA
                // =朝向疯狂抖动(非行为驱动违规: 瞬时速度噪声≠转向决策)。
                // #1909R3改写: heading-first(#8824头≡运动方向按构造)后速度噪声
                // 不再旋转路径(投影钉到heading, 转向只走EMA+ω物理钳) — 门限
                // 降为噪声地板(6~20pxS)仅滤近停抖动, 巡航全程快速转向(旧35%
                // 巡航以下trust→0=转向冻结, 是"宁可错过鼠标也不把头转向鼠标"
                // 的转向瓶颈); trust²降单次(EMA τ0.13s+ω钳已双重滤噪)。
                float thrLoF = 6.0 * pxS;
                float thrHiF = 20.0 * pxS;
                float trustF = smoothstep(thrLoF, thrHiF, spdHF);
                float yawCurF = yawVel;
                // #1873R7c(左右晃动回归修正): R7b的emaCF=cos(yawVel)每帧从
                // 当前yaw重置→EMA丧失历史记忆(EMA状态=历史yawRaw向量和,
                // 必须跨帧持久)→yawRaw噪声无平均直接进yaw=左右疯狂晃动。
                // 恢复原版: emaCF/emaSF持久槽=base+12/base+11(yaw EMA专用,
                // 槽位已被占→pitch EMA无槽可用, 俯仰改VS端vy死区方案R7d)。
                float emaCF = pitchVel, emaSF = rollVel;
                yawCurF = mod(yawCurF + 3.14159265, 6.2831853) - 3.14159265;
                if(trustF > 0.001){
                    // #1802(风主#8416"出生后几秒平移"根治): 头≡**屏幕**运动方向 —
                    // 渲染是伪3D(pos.xy=屏幕, camPitch只转mesh姿态不转位置投影):
                    // 俯视下头屏幕投影=(-sinYaw·cosP, cosYaw·cosP), 其y分量∝-vz
                    // 而屏幕移动y分量=vy → yaw吃vz时vz≠0即侧身平移(出生z扰动大
                    // =出生后数秒平移; 稳态锚点z波/槽位z带持续注入vz)。按视角把
                    // yaw的z消费连续替换为y消费: 平视(|sinθ|=0)=atan(-vx,-vz)原
                    // 语义零变化; 纯俯视(sinθ=+1)=atan(-vx,vy)头恒贴屏幕运动;
                    // 纯仰视(sinθ=-1)=atan(-vx,-vy)(仰视头投影y'=-cosYaw·cosP)。
                    // 行为驱动: 只改朝向目标方向, 不动速度/位置。
                    // #1805(风主#8423"还会横着平移向上/向下"): mode3豁免废除 —
                    // 旧豁免保"俯视转纵深"(yaw吃vz), 但mode3 vy保底0.70使屏幕
                    // 纵向移动来自vy而z带钳反弹(R12)后vz≈0 → yaw=atan(-vx,~0)
                    // 水平头+纯vy垂直移动=侧身平移(违反行为驱动准则)。纵深语义
                    // 由pitch(全3D速度)承载; 头≡屏幕运动全部模式统一。
                    // (kPitF已在本块顶部#1909R3锚系水平面处计算, 此处直接复用)
                    // 头朝向=速度方向. 不平滑、不限角速度, 避免头和位移分开.
                    float yawRawF = atan(-vel.x, vel.y);
                    float dF = yawRawF - yawCurF;
                    dF = mod(dF + 3.14159265, 6.2831853) - 3.14159265;
                    yawStepF = dF;
                    turnNavF = clamp(abs(dF) / 0.8, 0.0, 1.0);
                    yawCurF = yawRawF;
                    // ★#9163: emaCF/emaSF(yawEMA槽)=真角度EMA(τ≈0.18s, 最短弧)
                    // — 旧逐帧直写cos/sin(yawRaw)使槽≡当帧vel方向, vel水平方向
                    // 瞬变(数值噪声/阀门剪分量/水平过零投影放大)同帧透传=
                    // VS低速头保持门(F5)锚点失效(混合门跟着跳)。EMA滤高频瞬变,
                    // 真实转向(C-start 0.2s级)以τ跟随不滞后观感; 高速渲染头
                    // 仍≡vel(VS conf=1纯yawRaw), EMA仅低速/深潜带生效。
                    // 步进率×trustF: 低速带(6~20pxS渐变)EMA同步冻结 — 实测
                    // hspd≈12pxS鱼trust=0.5时EMA满速5.5/s转动, VS头=EMA主导
                    // (confA≈0.1)=头以280°/s跳变的漏网通道。
                    float emaYawF = atan(emaSF, emaCF);
                    float dYawEF = mod(yawRawF - emaYawF + 3.14159265,
                                       6.2831853) - 3.14159265;
                    emaYawF += dYawEF * min(1.0, dt * 5.5) * trustF;
                    emaCF = cos(emaYawF);
                    emaSF = sin(emaYawF);
                }
                yawVel = yawCurF;
                pitchVel = emaCF;
                rollVel  = emaSF;
            }

            // 速度方向只由行为目标决定. 朝向跟速度, 不把速度钉回朝向.
            // #1873R7d: 旧"pitch=0.0清零"删除 — 它在尾摆beatE EMA之前执行,
            // 把EMA基线(上帧beatE)清零 → EMA退化为beatTgt×dt×2.2≈恒0.05,
            // 摆尾幅度与速度完全脱钩(恒底幅微摆)。rotation.y出生即0
            // (cs_emit case6无initPitch), 鱼块内heading不再写此槽
            // (heading pitch由VS从vel计算) → 清零本就无对象, 删除后
            // EMA从槽值跨帧正确衔接。
        }

