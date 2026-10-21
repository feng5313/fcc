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
        float vfxA = uTypeBuoyancy[4].x;
        {
            int emIdF = int(p.extra.y);
            if(emIdF >= 0 && emIdF < uEmitterWindCount){
                vfxA = emitters[emIdF].velParams.w;
            }
        }
        float freqMul = 0.3 + vfxA * 1.4;
        float wingFreq = baseFreq * freqMul;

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
                emitModeI = int(emitters[emIdEI].extraParams.x + 0.5);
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
            // 逃离惊飞1.5×(快于巡航, 鸟同构)
            float spdMul16 = (orbEnc16 > 2.0) ? 0.8 : 1.5;
            velDes = lerp(velDes, sdir16 * maxSpeed * spdMul16, fishSteerW * 0.85);
            alignK = alignK * (1.0 + 5.0 * fishSteerW);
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
        if(hoverTend > 0.01){
            // 把速度拉回零 → 定点悬停效果
            accel -= vel * hoverTend * 2.0 * massInv;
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
            // steer行为期放宽最高+0.6 (#10887鸟同构): 惊逃/快环绕快于巡航 —
            // 原硬钳制把鼠标行为力中和=反应迟钝根源
            float steerBoost = clamp(fishSteerW, 0.0, 1.0) * 0.6;
            float maxSpeedEff = maxSpeed * (1.0 + scatterBoost + steerBoost);
            float spd3D = length(vel);
            if(spd3D > maxSpeedEff){ vel *= maxSpeedEff / spd3D; }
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
        //   方向先经EMA滤波(τ=0.12s)再最短弧追踪(12rad/s) → 急转无跳变(90°/s绕圈滞后<0.8rad)。
        // 存储: yawCur=持久化朝向(angVel.w); EMA分量复用昆虫恒0的槽位:
        //   emaC=pitchVel(angVel.x, 昆虫pitch恒0), emaS=rollVel(rotation.w, 昆虫rollVel恒0)。
        {
            float spdH = length(vel.xz);
            float yawCur = yawVel;        // 持久化当前朝向
            float emaC = pitchVel;        // angVel.x 复用: 速度方向EMA cos分量
            float emaS = rollVel;         // rotation.w 复用: 速度方向EMA sin分量
            yawCur = glslMod(yawCur + 3.14159265, 6.2831853) - 3.14159265;
            // 初始哨兵: 发射器写入0 → EMA(0,0)合法(首次trust>0时快速建立)
            float trust = smoothstep(50.0, 90.0, spdH);
            if(trust > 0.001){
                float yawRaw = atan2(-vel.x, -vel.z); // 与VS同基准: 头(-Z)对齐vel
                float k = 1.0 - exp(-dt / 0.12);
                emaC += (cos(yawRaw) - emaC) * k;
                emaS += (sin(yawRaw) - emaS) * k;
                float yawTgt = atan2(emaS, emaC);
                float d = yawTgt - yawCur;
                d = glslMod(d + 3.14159265, 6.2831853) - 3.14159265;  // 最短弧
                yawCur += d * min(1.0, 12.0 * dt) * trust;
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

        // === Banking roll: 转弯倾斜 ===
        // 原理: 向心力方向倾斜 = 转弯内侧
        // 数据来源: vel.xy当前速度方向 vs 上一帧(近似用toTarget方向)
        {
            float bankFactor = 0.0;
            float spdXY2 = length(vel.xy);
            if(spdXY2 > 5.0 && distToTarget > 10.0){
                // 幅度乘trust(与朝向状态机同参 smoothstep(50,90)) —
                // 悬停时roll严格归0, 消除低速toTarget随机方向导致的banking噪声抖动
                float2 vDir = vel.xy / spdXY2;
                float2 tDir = toTarget.xy / max(distToTarget, 1.0);
                float crossV = vDir.x * tDir.y - vDir.y * tDir.x;  // >0左转, <0右转
                float trust = smoothstep(50.0, 90.0, spdXY2);
                bankFactor = clamp(crossV * 2.0, -0.35, 0.35) * trust;
            }
            // 蝶类叠加翅膀拍动摇摆 (甲虫isv==5除外: 鞘翅不振动, 笨重直线飞行)
            // 同样乘trust — 悬停时无摇摆(真实悬停昆虫翅膀高频但身体平稳)
            if(isv <= 3 || isv == 4 || isv >= 8){
                float spdF2 = smoothstep(50.0, 90.0, length(vel.xy));
                bankFactor += sin(time * wingFreq * 0.5 + flapPhase) * 0.06 * spdF2;
            }
            roll = bankFactor;
        }
        // pitch=0! heading的pitch由VS从vel计算
        // CS的pitch变量必须清零, 否则发射初始值导致随机翻转!
        pitch = 0.0;
    }
