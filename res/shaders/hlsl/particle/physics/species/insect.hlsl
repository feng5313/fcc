// ============================================================================
// [cs_physics·species/insect.hlsl] 昆虫(type16)3D飞行: 物种特征/目标驱动seek/翅拍升力/悬停/zigzag/二次积分/yaw状态机/Banking
// (DX11译自 glsl/particle/physics/species/insect.glsl)
// 管线位置: main()体
// ============================================================================

    // === 昆虫3D飞行物理 — 目标驱动 + 物种特征 ===
    // 要点: 目标驱动飞行! 目标随机且3-20秒变化! 期望速度式arrive无过冲
    //   不绕圈打转不原地旋转(#10887)! 到点全停悬停(朝向冻结带)!
    //   蝶/蜂/甲虫头部45°朝上朝向飞行方向! 蜻蜓/豆娘身体与xz平面平行!
    //   每种昆虫符合其独特飞行特征! 不自转不随机翻转!
    //
    // 设计原理: 目标驱动为主(80%), 噪声微扰为辅(20%)
    //   主力 = 期望速度arrive(velDes比例控制, 一阶收敛无过冲/无盘旋)
    //   辅力 = 低频wander(有机蜿蜒感, 悬停时×0.25衰减入朝向冻结带)
    //   物种差异 = 速度/对齐刚度/翅膀升力/悬停倾向
    //
    // CRITICAL: 积分步骤(vel+=accel*dt)已在上方执行, 此处飞行力需要二次积分
    //           (vel += flightAccel*dt; pos += flightAccel*dt²/2)
    if(type==16u){
        float3 basicAccel = accel;
        int isv = clamp(int(shapeParam + 0.5), 0, 9);
        float flapPhase = frac(seed * 0.013) * 6.2832;

        // GL: float speciesFreq[10]=float[10](...) → HLSL数组初始化列表
        float speciesFreq[10] = {
            7.0, 8.0, 9.0, 7.5, 14.0, 6.0, 28.0, 30.0, 6.5, 12.0
        };
        float baseFreq = speciesFreq[isv];
        // 翅膀频率 per-emitter (velParams.w=vfxA) — 多昆虫发射器不互串;
        // 无归属(emId越界)回退 per-type uTypeBuoyancy[4].x
        bool firefly = false;
        float vfxA = uTypeBuoyancy[4].x;
        {
            int emIdF = int(p.extra.y);
            if(emIdF >= 0 && emIdF < uEmitterWindCount){
                firefly = emitters[emIdF].typeParams.x == 4.0;
                vfxA = emitters[emIdF].velParams.w;
            }
        }
        float freqMul = 0.3 + vfxA * 1.4;
        float wingFreq = firefly ? 20.0 : baseFreq * freqMul;

        // === 每粒子独特参数 ===
        float activity = 0.5 + seedC * 1.0;  // 活跃度 0.5~1.5

        // === 物种飞行特征参数 ===
        // maxSpeed: 最大飞行速度(px/s) — 蜻蜓/豆娘最快, 甲虫最慢
        float maxSpeed;
        // alignK: 速度对齐刚度(/s) — 期望速度式arrive的转向敏捷度(鸟alignKB同构)
        float alignK;
        // flapLift: 翅膀拍动升力 — 蝶类大(漂浮), 蜻蜓小(高速)
        float flapLiftCoef;
        // hover: 悬停倾向 — 蜻蜓/豆娘高(定点悬停), 其他低
        float hoverTend;

        if(isv <= 3 || isv == 8 || isv == 9){
            // 蝶类(0-3,8,9): 慢速漂浮, 大幅拍翅升力, 螺旋蜿蜒
            maxSpeed = 120.0 + activity * 40.0;
            alignK = 2.0;
            flapLiftCoef = 70.0;
            hoverTend = 0.0;
        } else if(isv == 4){
            // 蜜蜂: 中速zigzag采蜜, 高频拍翅, 有方向性
            maxSpeed = 180.0 + activity * 50.0;
            alignK = 3.2;
            flapLiftCoef = 50.0;
            hoverTend = 0.1;
        } else if(isv == 5){
            // 甲虫: 笨重直线, 低速, 弱升力
            maxSpeed = 90.0 + activity * 30.0;
            alignK = 1.6;
            flapLiftCoef = 30.0;
            hoverTend = 0.0;
        } else {
            // 蜻蜓/豆娘(6,7): 高速悬停+突发冲刺
            maxSpeed = 300.0 + activity * 80.0;
            alignK = 4.0;
            flapLiftCoef = 35.0;
            hoverTend = 0.7;  // 强悬停倾向
        }

        // 飞行速度倍率 — per-emitter (emitParams.w=vfxF), 无归属回退 per-type uTypeBuoyancy[4].z
        // 1=各物种原生速度; 0=悬停导向; 乘 maxSpeed/zigzag (对齐刚度不缩放, 悬停阻尼仍满刚度)
        float flyMul = 1.0;
        {
            int emIdFly = int(p.extra.y);
            float vfxF = uTypeBuoyancy[4].z;
            if(emIdFly >= 0 && emIdFly < uEmitterWindCount){
                vfxF = emitters[emIdFly].emitParams.w;
            }
            flyMul = clamp(vfxF, 0.0, 3.0);
        }
        maxSpeed *= flyMul;
        // alignK不随flyMul缩放 — 悬停导向(flyMul=0, maxSpeed=0→velDes=0)时
        // 对齐=纯阻尼仍需满刚度, 否则悬停减速拖沓(鸟alignKB同构不乘flyMul)

        // === 目标驱动飞行 (核心!) ===
        // 目标用seed+floor(time/period)确定性生成, 3-20秒周期
        float3 boundsCenter = (uBoundsMin.xyz + uBoundsMax.xyz) * 0.5;
        float3 boundsExtent = (uBoundsMax.xyz - uBoundsMin.xyz) * 0.4;
        // 固定位置模式 — 飞行活动范围=位置+半径圆盘
        // 半径==0 → 活动范围=全图 (不覆盖目标域, 目标=uBounds)
        int emitModeI = 0;
        {
            int emIdEI = int(p.extra.y);
            if(emIdEI >= 0 && emIdEI < uEmitterWindCount){
                emitModeI = int((firefly ? emitters[emIdEI].emitShift.w : emitters[emIdEI].extraParams.x) + 0.5);
                if(emitModeI == 4){
                    // 全尺寸sizeDir(=出生盘半径) — 半尺寸会把出生盘外圈
                    // 首帧clamp拽回(单帧瞬移)
                    float3 esz = emitters[emIdEI].sizeDir.xyz;
                    if(max(esz.x, max(esz.y, esz.z)) > 0.5){
                        boundsCenter = emitters[emIdEI].posShape.xyz;
                        boundsExtent = float3(max(esz.x, 40.0),
                                              max(esz.y, 40.0),
                                              max(esz.z, 40.0));
                    }
                }
            }
        }
        // === 物种行为节奏(真实习性, #10887呆立修复) ===
        // 旧统一3-20s(均值10s)+到点全停 → 悬停占比90%=呆立发呆。
        // 巡逻物种(蜻蜓)真实行为=悬停1-2s+急速移位高频循环。
        float turnPerA, turnPerB;
        if(isv == 6){        turnPerA = 1.5; turnPerB = 2.5; }  // 蜻蜓: 1.5-4s巡逻冲刺
        else if(isv == 7){   turnPerA = 2.0; turnPerB = 4.0; }  // 豆娘: 2-6s草丛安静
        else if(isv == 4){   turnPerA = 2.0; turnPerB = 3.0; }  // 蜜蜂: 2-5s采蜜节奏
        else if(isv == 5){   turnPerA = 3.0; turnPerB = 7.0; }  // 甲虫: 3-10s直线巡航
        else {               turnPerA = 2.0; turnPerB = 5.0; }  // 蝶类: 2-7s花间巡飞
        float turnPeriod = turnPerA + frac(seed * 0.371) * turnPerB;
        float cycleId = floor(time / turnPeriod + seed * 0.01);
        float ts1 = frac(sin(cycleId * 12.9898 + seed * 78.233) * 43758.5453);
        float ts2 = frac(sin(cycleId * 93.989 + seed * 15.781) * 16384.0);
        float ts3 = frac(sin(cycleId * 45.123 + seed * 31.717) * 8192.0);
        float3 target = boundsCenter + float3(
            (ts1 - 0.5) * 2.0 * boundsExtent.x,
            (ts2 - 0.5) * 2.0 * boundsExtent.y,
            (ts3 - 0.5) * 1.7 * boundsExtent.z  // Z范围扩大(1.7倍): 更多前后景深飞舞
        );

        // === Seek: 期望速度式arrive (鸟同构, #10887根因之二修复) ===
        // 纯力seek+全域随机目标 = 欠阻尼到点过冲盘旋(ζ≈0.31绕目标打转=
        // 原地旋转; bird.hlsl块首注释已点名此方案缺陷)。
        // 期望速度比例控制: velDes=朝目标×maxSpeed×到达系数, 速度一阶
        // 追踪velDes(τ=1/alignK) → 无过冲无盘旋。
        // 到达策略物种分化(真实习性): 蜂/蜻蜓/豆娘到点全停悬停(定点采蜜/
        // 巡逻悬停, 朝向冻结); 蝶/甲虫永续飞舞(45%底速绕花盘旋不停歇,
        // 底速>trust门限50=盘旋朝向持续跟随)。
        bool hoverStop = (isv == 4 || isv == 6 || isv == 7);
        float arriveR = hoverStop ? 55.0 : 80.0;
        float3 toTarget = target - pos;
        float distToTarget = length(toTarget);
        float distFactor = smoothstep(0.0, arriveR, distToTarget);  // 0=到点, 1=全力
        float3 velDes = float3(0.0, 0.0, 0.0);
        if(distToTarget > 1.0){
            float3 seekDir = toTarget / distToTarget;
            float spdDes = hoverStop ? maxSpeed * distFactor
                                     : maxSpeed * (0.45 + 0.55 * distFactor);
            velDes = seekDir * spdDes;
        }
        // === 鼠标交互行为强化消费 (#10887参照鸟steer架构, b3产出语义) ===
        // steer混合期望速度(满舵权重0.85)+对齐刚度增强×(1+5w) — b3直推已降
        // 份额(25~30%)只做快速起反应, 主导权在行为层; 速度上限放宽见下方钳制块
        // (原钳制把鼠标力中和=迟钝根源)。悬停物种steer期期望速度非0自然解冻
        // yaw状态机(转向跟随), falloff→0自动回位原arrive巡逻逻辑。
        if(fishSteerW > 0.001){
            float3 sdir16 = normalize(float3(fishSteerDir2, fishSteerDirZ)
                                      + float3(1e-5, 0.0, 0.0));
            // steerOrbit编码: >2=吸引环绕(2+强度), 0=驱散/点击炸开背离
            float orbEnc16 = fishSteerOrbit;
            // 期望速度倍率: 吸引环绕0.8×(E2E实测校准——巡航满速在小轨道上
            // 角速度过激甩出轨道, 温和速度+半径下限50px→ω≈5rad/s自然绕飞);
            // 逃离惊飞3.0×(快于巡航, 鸟同构; #15665逃离速度加倍1.5→3.0)
            float spdMul16 = (orbEnc16 > 2.0) ? 0.8 : 3.0;
            velDes = lerp(velDes, sdir16 * maxSpeed * spdMul16, fishSteerW * 0.85);
            alignK = alignK * (1.0 + 5.0 * fishSteerW);
        }

        // === 声浪事件驱动响应(节律/大音量重低音) ===
        // 期望速度层注入(行为驱动, 与鼠标steer同构): 节律事件 = 全部昆虫转向
        // 同一共享方向(CPU每事件在上次方向垂直平面内随机90°) + 加速30% 0.15s;
        // 大音量重低音 = 沿声浪力度方向加速50%驱散; 强度受声浪系数节制。
        // 昆虫目标为无状态随机 seek(无持久航点), 航向由 uSoundEvents2.w 保持包络
        // (事件后 0.65s 平台+0.3s 衰减)持续主导 — 原仅脉冲 0.15s 内替换 velDes, 结束即回原
        // 巡游方向 = 来回抖一下(#17142)。
        // 保持期模长 = 事件首帧常态 seek 模长快照 spd0: extra3.w 记已见事件序号
        // (节律+驱散序号和, 出生0), 序号变化帧捕获并写 extra3.z(+8 守卫域, 出生0=无效→0),
        // 之后冻结 — 必须首帧捕获: 脉冲平台期 0.15s 昆虫已位移 ~15px, arrive 距离增长会把
        // 逐帧捕获的模长抬到 1/3 满速。禁用实时 |velDes_seek|: 昆虫沿共享方向远离 seek
        // 目标, arrive 距离单调增长 → 模长爬升至满速, 悬停/近目标昆虫保持 ~0.95s 满速
        // 直线 = 加速观感远超 0.15s(#3678); 悬停者 spd0≈0 → 脉冲冲刺后随 velDes→0
        // 自然减速回悬停。extra3.z/w 槽位昆虫独占(鱼/电场/lua钉住/泡泡按类型守卫)
        float soundSpdMul16 = 1.0;
        float sndW16 = 0.0;           // 声浪脉冲权重(速度钳块加速回收用)
        float sndHoldSpd16 = 0.0;     // 事件时刻常态 seek 模长(保持/加速回收基准)
        {
            float evIdx = uSoundEvents.z + uSoundEvents.w;
            if(evIdx != p.extra3.w){
                p.extra3.w = evIdx;
                p.extra3.z = length(velDes) + 8.0;
            }
            float3 sndA = soundEventAmp(int(p.extra.y), type);
            float holdW = saturate(uSoundEvents2.w);
            if(sndA.x > 0.01 || sndA.y > 0.01 || holdW > 0.01){
                float sndW = min(sndA.x + sndA.y, 1.0);
                float rawS0 = p.extra3.z;
                float spd0 = (rawS0 > 8.0) ? rawS0 - 8.0 : 0.0;
                // 转向角 θ=声浪档位×45°(UI 系数 0.5→45°, 1.0→90°, 鱼群 soundTurnFrom
                // 同构, 角度∝系数); 俯仰×1.6(共享 ±37°→±60°)含爬升/俯冲=3D 转向(#3678);
                // 悬停(vel≈0)无航向 → 直达共享方向起飞
                float3 dirS = soundTurnFrom(vel, int(p.extra.y), type, 1.6);
                float3 fdS = soundForceDir();
                if(sndA.y > 0.01 && dot(fdS, fdS) > 0.5) dirS = fdS;   // 驱散: 声浪力度方向
                soundSpdMul16 = soundSpeedMul(sndA);
                // 脉冲期: 常态模长 + 满速×倍率增量(+30%/+50% 满速, 悬停者=0.3×满速
                // 冲刺起飞, 巡飞者=+30%); 保持期: 常态模长(速度不变只换方向)
                sndW16 = sndW;
                sndHoldSpd16 = spd0;
                float spdS = (sndW > 0.01) ? (spd0 + maxSpeed * (soundSpdMul16 - 1.0)) : spd0;
                velDes = lerp(velDes, dirS * spdS, max(sndW, holdW));
                alignK = alignK * (1.0 + 3.0 * sndW);
            }
        }

        // === 刚性稳定钳(显式欧拉) ===
        // seek/hover均为∝速度力, 收敛速率 rate=(alignK+hoverTend*2)*massInv;
        // 显式积分稳定域 rate·dt≤1, 超出则逐帧过冲=速度方向隔帧左右翻转,
        // 朝向随之来回跳变。steer把alignK×(1+5w): 蜻蜓/豆娘(alignK=4,
        // hoverTend=0.7, massInv=5)满舵rate=127/s, dt=16.7ms→λ=2.1失稳
        // (其余物种alignK≤3.2/hover≈0不触发)。按dt折算上限留0.85余量。
        float hoverK = hoverTend * 2.0 * massInv;
        float stiffRate = alignK * massInv + hoverK;
        if(dt > 1e-5 && stiffRate * dt > 0.85){
            float kScale = 0.85 / (stiffRate * dt);
            alignK *= kScale;
            hoverK *= kScale;
        }
        accel += (velDes - vel) * alignK * massInv;

        // === 翅膀拍动升力 ===
        // 蝶类(0-3,8,9): 高频sin产生浮动颠簸效果 (蝴蝶特有飞行姿态)
        // 其他物种(蜜蜂/甲虫/蜻蜓/豆娘): 常数升力, 平稳飞行不颠簸
        // 原因: 非蝶类wingFreq高(甲虫20Hz/蜜蜂30Hz), sin在60fps下严重走样
        //   导致力在帧间剧烈跳变→整个昆虫(含鞘翅)高频抖动
        float flapLift;
        if(isv <= 3 || isv >= 8){
            flapLift = max(0.0, sin(time * wingFreq + flapPhase)) * flapLiftCoef * massInv;
        } else {
            flapLift = flapLiftCoef * massInv * 0.5;  // 常数平均升力, 无振荡
        }
        accel.y += flapLift;

        // === 悬停倾向 (蜻蜓/豆娘) ===
        if(hoverK > 0.01){
            // 把速度拉回零 → 定点悬停效果(系数=稳定钳后的hoverK)
            accel -= vel * hoverK;
        }

        // === 有机微扰 (低频蜿蜒, 只增加自然感不改变大方向) ===
        // 幅度悬停衰减(#10887): 到点(distFactor→0)时×0.25 → 悬停稳态游走
        // <1px/s, 远低于yaw状态机trust门限50(朝向冻结带) — 叠加低频阵风
        // (b3残留gustDir×0.18)后仍<10px/s, 朝向稳定无自旋;
        // 飞行中(distFactor=1)全额保留蜿蜒有机感。
        float tF = time * (0.5 + seedA * 0.5);
        float3 np = float3(seed * 0.073, seed * 0.131, seed * 0.271);
        // 低频蜿蜒 (3-8秒周期, 幅度小)
        float wanderX = fbm3(np + float3(tF * 0.2, 0.0, 0.0)) - 0.5;
        float wanderY = fbm3(np + float3(0.0, tF * 0.2, 0.0)) - 0.5;
        float wanderZ = fbm3(np + float3(0.0, 0.0, tF * 0.2)) - 0.5;
        float wanderStrength = 28.0 * activity * massInv * lerp(0.25, 1.0, distFactor);
        accel += float3(wanderX, wanderY * 0.7, wanderZ * 0.9) * wanderStrength;

        // 蜜蜂(isv==4)特有: 中频zigzag (采蜜飞行标志)
        if(isv == 4){
            float zigzagT = time * (3.0 + seedB * 2.0);
            float zx = sin(zigzagT + seed * 10.0);
            float zy = cos(zigzagT * 1.3 + seed * 5.0);
            accel.xy += float2(zx, zy) * 50.0 * activity * massInv * flyMul; // zigzag×飞行速度
        }

        // === 飞行力二次积分 ===
        float3 flightAccel = accel - basicAccel;
        vel += flightAccel * dt;
        pos += flightAccel * dt * dt * 0.5;

        // 速度上限: per-species
        // 鼠标点击驱散速度加倍 — 散开冲量期间速度上限临时×2
        //   (scatter峰值0.5 → clamp(uMouse.w*2)=1 → maxSpeed×2), 随冲量衰减平滑回落
        {
            float scatterBoost = clamp(uMouse.w * 2.0, 0.0, 1.0);
            // steer行为期放宽(#10887鸟同构): 上限须≥steer期望速度(spdMul×0.85),
            // 否则硬钳制把鼠标行为力中和=反应迟钝根源。
            // 吸引环绕(orbit>2)期望0.8×沿用+0.6; 驱离逃离3.0×需+2.0(#15665加倍)
            float steerCap = (fishSteerOrbit > 2.0) ? 0.6 : 2.0;
            float steerBoost = clamp(fishSteerW, 0.0, 1.0) * steerCap;
            float maxSpeedEff = maxSpeed * (1.0 + scatterBoost + steerBoost)
                              * soundSpdMul16;   // 声浪事件加速上限同步放宽
            float spd3D = length(vel);
            if(spd3D > maxSpeedEff){ vel *= maxSpeedEff / spd3D; }
            // 声浪加速回收(鸟同构): 脉冲回落段(sndW 0.001~0.5)把 |vel| 超过事件时刻
            // 常态模长 spd0 的部分以 τ=0.04s 拉回 — 否则仅靠 alignK×massInv(τ=0.05~0.125s)
            // 自然回落, 悬停/近目标昆虫从 +30% 回常态拖 ~0.3s, 加速观感远超 0.15s(#3609)
            if(sndW16 > 0.001 && sndW16 < 0.5 && soundSpdMul16 > 1.001){
                float vLenR = length(vel);
                if(vLenR > sndHoldSpd16 * 1.02){
                    float overR = (vLenR - sndHoldSpd16) * exp(-dt / 0.04);
                    vel *= (sndHoldSpd16 + overR) / vLenR;
                }
            }
        }

        // 固定位置模式 — 钳在位置+半径圆盘内 (软约束: 目标圈已限制,
        // 此处仅兜底硬钳防wander/zigzag把昆虫带出圈外太远)
        if(emitModeI == 4){
            float2 cLo = boundsCenter.xy - boundsExtent.xy;
            float2 cHi = boundsCenter.xy + boundsExtent.xy;
            if(pos.x < cLo.x){ pos.x = cLo.x; vel.x = abs(vel.x); }
            if(pos.x > cHi.x){ pos.x = cHi.x; vel.x = -abs(vel.x); }
            if(pos.y < cLo.y){ pos.y = cLo.y; vel.y = abs(vel.y); }
            if(pos.y > cHi.y){ pos.y = cHi.y; vel.y = -abs(vel.y); }
        }

        // === 朝向yaw状态机 — 防悬停自旋 ===
        // 悬停稳态速度谱(#10887修复后): wander悬停衰减×0.25 + b3漂移仅低频
        //   阵风×0.18 → 稳态<15px/s(4K湍流满档<40) → trust≡0 → 朝向完全冻结;
        //   巡航(>90px/s) trust=1 全速追踪; 50~90 起飞/减速平滑过渡。
        //   方向先经EMA滤波(τ=0.13s, 权重×trust²)再最短弧追踪(26rad/s,
        //   大角差高信任立即贴合) → VS直取本持久化朝向, 不再叠瞬时速度偏置。
        // 存储: yawCur=持久化朝向(angVel.w); EMA分量复用昆虫恒0的槽位:
        //   emaC=pitchVel(angVel.x, 昆虫pitch恒0), emaS=rollVel(rotation.w, 昆虫rollVel恒0)。
        // 信任门按总速度(50~90 同带) × 水平占比淡出(近竖直 yaw 无定义→冻结): 原仅水平
        // 速度 |vel.xz| — 声浪 ±60° 爬升/俯冲时水平分量仅半速, 蜂/甲虫 trust≈0 朝向
        // 不跟随转向(#3678)
        {
            float spdH = length(vel.xz);
            float yawCur = yawVel;        // 持久化当前朝向
            float emaC = pitchVel;        // angVel.x 复用: 速度方向EMA cos分量
            float emaS = rollVel;         // rotation.w 复用: 速度方向EMA sin分量
            yawCur = glslMod(yawCur + 3.14159265, 6.2831853) - 3.14159265;
            // 初始哨兵: 发射器写入0 → EMA(0,0)合法(首次trust>0时快速建立)
            float horFrac = spdH / max(length(vel), 1e-4);
            float trust = smoothstep(50.0, 90.0, length(vel)) * smoothstep(0.15, 0.45, horFrac);
            if(trust > 0.001){
                float yawRaw = atan2(-vel.x, -vel.z); // 与VS同基准: 头(-Z)对齐vel
                // EMA权重×trust²(鸟同构): 近门限yawRaw噪声翻转把分量EMA塌缩到
                // 对顶方向, 归一化放大残差=朝向随机跳变; 临界区强抑制更新。
                float k = (1.0 - exp(-dt / 0.13)) * trust * trust;
                emaC += (cos(yawRaw) - emaC) * k;
                emaS += (sin(yawRaw) - emaS) * k;
                float yawTgt = atan2(emaS, emaC);
                float d = yawTgt - yawCur;
                d = glslMod(d + 3.14159265, 6.2831853) - 3.14159265;  // 最短弧
                // 大角差(>45°)且高信任=立即贴合(头必跟速度); 小角差快速平滑
                float kA = (abs(d) > 0.7853 && trust > 0.5) ? 1.0
                                                            : min(1.0, 26.0 * dt);
                yawCur += d * kA * trust;
                yawCur = glslMod(yawCur + 3.14159265, 6.2831853) - 3.14159265;
                // 归一化EMA防长期漂移
                float emaN = max(length(float2(emaC, emaS)), 1e-4);
                emaC /= emaN; emaS /= emaN;
            }
            // trust=0(悬停): yaw/EMA全部保持 — 朝向冻结, 无自旋
            yawVel = yawCur;
            pitchVel = emaC;
            rollVel = emaS;
        }

        // === 俯仰EMA状态机(鸟同构) — pitch获得时间常数 ===
        // VS原直取瞬时atan2(vy,|vxz|)×trust: 边界反弹vy翻号/wander垂直噪声/
        // trust临界带通断全部1:1映射为俯仰跳变(违反飞行惯性)。EMA(τ≈0.33s,
        // 大角差不对称快充τ≈0.1s)滤除高频噪声, 行为级俯冲拉起渐变跟随。
        // 低速信任门按总速度(悬停俯仰目标锁零, 身体水平; 与 yaw 状态机同带 50~90):
        // 原按水平速度 |vel.xz| — 声浪 ±60° 爬升/俯冲时半速以下 trust→0, 目标锁零
        // = 昆虫陡爬升而身体水平(#3678)
        // 状态槽: base+26(extra2.z)编码=pitchEMA-4.0∈[-5.05,-2.95]恒<0;
        // 出生清零(域外)→初值0平飞。槽位昆虫独占: 鱼/bird/器物/浮态写入均按
        // 类型守卫, VS RGB8材质分支仅17/18。
        {
            float spdHP = length(vel.xz);
            float pitTrust = smoothstep(50.0, 90.0, length(vel));
            float rawP = p.extra2.z;
            float pitchPrev = (rawP > -5.05 && rawP < -2.95) ? rawP + 4.0 : 0.0;
            float pitchTgt = atan2(vel.y, max(spdHP, 1.0)) * pitTrust;
            float kPit = (abs(pitchTgt - pitchPrev) > 0.12) ? 10.0 : 3.0;
            pitchPrev += (pitchTgt - pitchPrev) * min(1.0, dt * kPit);
            pitchPrev = clamp(pitchPrev, -1.05, 1.05);
            // 软死区(0.57°~2.3°)灭EMA后残余微抖(平飞俯仰归零)
            pitchPrev *= smoothstep(0.01, 0.04, abs(pitchPrev));
            p.extra2.z = pitchPrev - 4.0;
        }

        // === Banking roll: 转弯倾斜 ===
        // 原理: 向心力方向倾斜 = 转弯内侧; 源=vel.xy与toTarget.xy叉积。
        // 旧硬门(spdXY>5 && dist>10)+瞬时叉积在临界区逐帧通断/翻号 =
        // 机身±20°倾斜隔帧跳变, 故改软门(smoothstep)并EMA平滑(τ≈0.125s):
        // 状态槽base+25(extra2.y)编码=bank+2.0∈[1.65,2.35], 出生清零=域外初值0。
        {
            float bankTgt = 0.0;
            float spdXY2 = length(vel.xy);
            float gate = smoothstep(5.0, 25.0, spdXY2)
                       * smoothstep(10.0, 30.0, distToTarget);
            if(gate > 0.001){
                float2 vDir = vel.xy / max(spdXY2, 1e-4);
                float2 tDir = toTarget.xy / max(distToTarget, 1.0);
                float crossV = vDir.x * tDir.y - vDir.y * tDir.x;  // >0左转, <0右转
                // 幅度乘trust(与朝向状态机同参 smoothstep(50,90)) —
                // 悬停时roll严格归0, 消除低速toTarget随机方向导致的banking噪声抖动
                bankTgt = clamp(crossV * 2.0, -0.35, 0.35)
                        * smoothstep(50.0, 90.0, spdXY2) * gate;
            }
            float rawB = p.extra2.y;
            float bankPrev = (rawB > 1.65 && rawB < 2.35) ? rawB - 2.0 : 0.0;
            bankPrev += (bankTgt - bankPrev) * min(1.0, dt * 8.0);
            p.extra2.y = bankPrev + 2.0;
            // 蝶类叠加翅膀拍动摇摆(高频动画分量, 不参与EMA平滑;
            // 甲虫isv==5除外: 鞘翅不振动, 笨重直线飞行) — 同乘trust门
            if(isv <= 3 || isv == 4 || isv >= 8){
                bankPrev += sin(time * wingFreq * 0.5 + flapPhase) * 0.06
                          * smoothstep(50.0, 90.0, spdXY2);
            }
            roll = clamp(bankPrev, -0.6, 0.6);
        }
        // pitch=0! heading的pitch由VS从vel计算
        // CS的pitch变量必须清零, 否则发射初始值导致随机翻转!
        pitch = 0.0;
    }
