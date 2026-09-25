// ============================================================================
// [cs_physics·species/insect.glsl] 昆虫(type16)3D飞行: 物种特征/目标驱动seek/翅拍升力/悬停/zigzag/二次积分/yaw状态机/Banking
// 管线位置: main()体 | 源: 原cs_physics.glsl L5718-L5978 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================

    // === v49: 昆虫3D飞行物理 — 目标驱动 + 物种特征 ===
    // 需求来源(消息#5518/5620): 
    //   目标驱动飞行! 目标随机且3-20秒变化! 不能原地转圈要绕圈转向!
    //   蝶/蜂/甲虫头部45°朝上朝向飞行方向! 蜻蜓/豆娘身体与xz平面平行!
    //   每种昆虫要符合其独特飞行特征! 不自转不随机翻转!
    //
    // 设计原理: 目标驱动为主(80%), 噪声微扰为辅(20%)
    //   主力 = seek力(朝目标) → 绕圈转向(不会原地转圈, 因为有速度惯性)
    //   辅力 = 微弱噪声(有机颤抖感, 不改变大方向)
    //   物种差异 = 速度/转弯率/翅膀升力/悬停倾向
    //
    // CRITICAL: 积分步骤(vel+=accel*dt)已在上方执行, 此处飞行力需要二次积分
    //           (vel += flightAccel*dt; pos += flightAccel*dt²/2)
    if(type==16u){
        vec3 basicAccel = accel;
        int isv = clamp(int(shapeParam + 0.5), 0, 9);
        float flapPhase = fract(seed * 0.013) * 6.2832;

        float speciesFreq[10] = float[10](
            7.0, 8.0, 9.0, 7.5, 14.0, 6.0, 28.0, 30.0, 6.5, 12.0
        );
        float baseFreq = speciesFreq[isv];
        // #1667: 翅膀频率 per-emitter (velParams.w=vfxA) — 多昆虫发射器不再互串;
        // 无归属(emId越界)回退 per-type uTypeBuoyancy[4].x (旧值)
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
        // seekForce: seek力度 — 决定转向快慢
        float seekForce;
        // flapLift: 翅膀拍动升力 — 蝶类大(漂浮), 蜻蜓小(高速)
        float flapLiftCoef;
        // hover: 悬停倾向 — 蜻蜓/豆娘高(定点悬停), 其他低
        float hoverTend;

        if(isv <= 3 || isv == 8 || isv == 9){
            // 蝶类(0-3,8,9): 慢速漂浮, 大幅拍翅升力, 螺旋蜿蜒
            maxSpeed = 120.0 + activity * 40.0;
            seekForce = 250.0;
            flapLiftCoef = 70.0;
            hoverTend = 0.0;
        } else if(isv == 4){
            // 蜜蜂: 中速zigzag采蜜, 高频拍翅, 有方向性
            maxSpeed = 180.0 + activity * 50.0;
            seekForce = 400.0;
            flapLiftCoef = 50.0;
            hoverTend = 0.1;
        } else if(isv == 5){
            // 甲虫: 笨重直线, 低速, 弱升力
            maxSpeed = 90.0 + activity * 30.0;
            seekForce = 200.0;
            flapLiftCoef = 30.0;
            hoverTend = 0.0;
        } else {
            // 蜻蜓/豆娘(6,7): 高速悬停+突发冲刺
            maxSpeed = 300.0 + activity * 80.0;
            seekForce = 500.0;
            flapLiftCoef = 35.0;
            hoverTend = 0.7;  // 强悬停倾向
        }

        // #1674: 飞行速度倍率 — per-emitter (emitParams.w=vfxF), 无归属回退 per-type uTypeBuoyancy[4].z
        // 1=各物种原生速度; 0=悬停; 乘 maxSpeed/seekForce/zigzag (悬停导向已含hoverTend)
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
        seekForce *= flyMul;

        // === 目标驱动飞行 (核心!) ===
        // 目标用seed+floor(time/period)确定性生成, 3-20秒周期
        vec3 boundsCenter = (uBoundsMin.xyz + uBoundsMax.xyz) * 0.5;
        vec3 boundsExtent = (uBoundsMax.xyz - uBoundsMin.xyz) * 0.4;
        // #1696: 固定位置模式 — 飞行活动范围=位置+半径圆盘
        // #1699R9e(风主#8039): 半径==0 → 活动范围=全图 (不覆盖目标域, 目标=uBounds)
        int emitModeI = 0;
        {
            int emIdEI = int(p.extra.y);
            if(emIdEI >= 0 && emIdEI < uEmitterWindCount){
                emitModeI = int(emitters[emIdEI].extraParams.x + 0.5);
                if(emitModeI == 4){
                    // R17a: 全尺寸sizeDir(=出生盘半径) — 旧·0.5同鱼块"出生盘外圈
                    // 首帧被clamp拽回"单帧瞬移bug (轨迹实证164.6→94.5同源)
                    vec3 esz = emitters[emIdEI].sizeDir.xyz;
                    if(max(esz.x, max(esz.y, esz.z)) > 0.5){
                        boundsCenter = emitters[emIdEI].posShape.xyz;
                        boundsExtent = vec3(max(esz.x, 40.0),
                                            max(esz.y, 40.0),
                                            max(esz.z, 40.0));
                    }
                }
            }
        }
        float turnPeriod = 3.0 + fract(seed * 0.371) * 17.0;  // 3-20秒
        float cycleId = floor(time / turnPeriod + seed * 0.01);
        float ts1 = fract(sin(cycleId * 12.9898 + seed * 78.233) * 43758.5453);
        float ts2 = fract(sin(cycleId * 93.989 + seed * 15.781) * 16384.0);
        float ts3 = fract(sin(cycleId * 45.123 + seed * 31.717) * 8192.0);
        vec3 target = boundsCenter + vec3(
            (ts1 - 0.5) * 2.0 * boundsExtent.x,
            (ts2 - 0.5) * 2.0 * boundsExtent.y,
            (ts3 - 0.5) * 1.7 * boundsExtent.z  // Z范围扩大(1.7倍): 更多前后景深飞舞
        );

        // Seek: 朝目标方向施加力 (有速度惯性 → 自动绕圈转向, 不会原地转圈!)
        vec3 toTarget = target - pos;
        float distToTarget = length(toTarget);
        if(distToTarget > 1.0){
            vec3 seekDir = toTarget / distToTarget;
            // 距离>100px全力, 近距离减弱(到达减速)
            float distFactor = smoothstep(0.0, 100.0, distToTarget);
            accel += seekDir * seekForce * distFactor * massInv;
        }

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

        // === 有机微扰 (噪声, 占总体力的20%, 只增加自然感不改变大方向) ===
        float tF = time * (0.5 + seedA * 0.5);
        vec3 np = vec3(seed * 0.073, seed * 0.131, seed * 0.271);
        // 低频蜿蜒 (3-8秒周期, 幅度小)
        float wanderX = fbm3(np + vec3(tF * 0.2, 0, 0)) - 0.5;
        float wanderY = fbm3(np + vec3(0, tF * 0.2, 0)) - 0.5;
        float wanderZ = fbm3(np + vec3(0, 0, tF * 0.2)) - 0.5;
        float wanderStrength = 40.0 * activity * massInv;
        accel += vec3(wanderX, wanderY * 0.7, wanderZ * 0.9) * wanderStrength;

        // 蜜蜂(isv==4)特有: 中频zigzag (采蜜飞行标志)
        if(isv == 4){
            float zigzagT = time * (3.0 + seedB * 2.0);
            float zx = sin(zigzagT + seed * 10.0);
            float zy = cos(zigzagT * 1.3 + seed * 5.0);
            accel.xy += vec2(zx, zy) * 50.0 * activity * massInv * flyMul; // #1674: zigzag×飞行速度
        }

        // === 飞行力二次积分 ===
        vec3 flightAccel = accel - basicAccel;
        vel += flightAccel * dt;
        pos += flightAccel * dt * dt * 0.5;

        // 速度上限: per-species
        // #7851: 鼠标点击驱散速度加倍 — 散开冲量期间速度上限临时×2
        //   (scatter峰值0.5 → clamp(uMouse.w*2)=1 → maxSpeed×2), 随冲量衰减平滑回落
        {
            float scatterBoost = clamp(uMouse.w * 2.0, 0.0, 1.0);
            float maxSpeedEff = maxSpeed * (1.0 + scatterBoost);
            float spd3D = length(vel);
            if(spd3D > maxSpeedEff){ vel *= maxSpeedEff / spd3D; }
        }

        // #1696: 固定位置模式 — 钳在位置+半径圆盘内 (软约束: 目标圈已限制,
        // 此处仅兜底硬钳防wander/zigzag把昆虫带出圈外太远)
        if(emitModeI == 4){
            vec2 cLo = boundsCenter.xy - boundsExtent.xy;
            vec2 cHi = boundsCenter.xy + boundsExtent.xy;
            if(pos.x < cLo.x){ pos.x = cLo.x; vel.x = abs(vel.x); }
            if(pos.x > cHi.x){ pos.x = cHi.x; vel.x = -abs(vel.x); }
            if(pos.y < cLo.y){ pos.y = cLo.y; vel.y = abs(vel.y); }
            if(pos.y > cHi.y){ pos.y = cHi.y; vel.y = -abs(vel.y); }
        }

        // === #1668: 朝向yaw状态机 — 悬停自旋根治 (v5, 经数值仿真定稿) ===
        // 根因: VS曾用atan2(vel)逐帧定朝向; 悬停时vel并非≈0而是0~40px/s低频游走
        //   (wander微扰 vs hover拉回的稳态), 方向缓变旋转 → 朝向持续追踪游走 = 自旋。
        // 方案(5组仿真验证: 真实悬停力学10只×60s完美冻结0漂移):
        //   trust = smoothstep(50,90,水平速度) — 悬停谱上限40px/s → trust≡0 → 朝向完全冻结;
        //   真实巡航(>90px/s) → trust=1 全速追踪; 50~90 起飞/减速平滑过渡。
        //   方向先经EMA滤波(τ=0.12s)再最短弧追踪(12rad/s) → 急转无跳变(90°/s绕圈滞后<0.8rad)。
        // 存储: yawCur=持久化朝向(angVel.w); EMA分量复用昆虫恒0的槽位:
        //   emaC=pitchVel(angVel.x, 昆虫pitch恒0), emaS=rollVel(rotation.w, 昆虫rollVel恒0)。
        {
            float spdH = length(vel.xz);
            float yawCur = yawVel;        // 持久化当前朝向
            float emaC = pitchVel;        // angVel.x 复用: 速度方向EMA cos分量
            float emaS = rollVel;         // rotation.w 复用: 速度方向EMA sin分量
            yawCur = mod(yawCur + 3.14159265, 6.2831853) - 3.14159265;
            // 初始哨兵: 发射器写入0 → EMA(0,0)合法(首次trust>0时快速建立)
            float trust = smoothstep(50.0, 90.0, spdH);
            if(trust > 0.001){
                float yawRaw = atan(-vel.x, -vel.z); // 与VS同基准: 头(-Z)对齐vel
                float k = 1.0 - exp(-dt / 0.12);
                emaC += (cos(yawRaw) - emaC) * k;
                emaS += (sin(yawRaw) - emaS) * k;
                float yawTgt = atan(emaS, emaC);
                float d = yawTgt - yawCur;
                d = mod(d + 3.14159265, 6.2831853) - 3.14159265;  // 最短弧
                yawCur += d * min(1.0, 12.0 * dt) * trust;
                yawCur = mod(yawCur + 3.14159265, 6.2831853) - 3.14159265;
                // 归一化EMA防长期漂移
                float emaN = max(length(vec2(emaC, emaS)), 1e-4);
                emaC /= emaN; emaS /= emaN;
            }
            // trust=0(悬停): yaw/EMA全部保持 — 朝向冻结, 自旋根治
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
                // #1668: 幅度乘trust(与朝向状态机同参 smoothstep(50,90)) —
                // 悬停时roll严格归0, 消除低速toTarget随机方向导致的banking噪声抖动
                vec2 vDir = vel.xy / spdXY2;
                vec2 tDir = toTarget.xy / max(distToTarget, 1.0);
                float cross = vDir.x * tDir.y - vDir.y * tDir.x;  // >0左转, <0右转
                float trust = smoothstep(50.0, 90.0, spdXY2);
                bankFactor = clamp(cross * 2.0, -0.35, 0.35) * trust;
            }
            // 蝶类叠加翅膀拍动摇摆 (甲虫isv==5除外: 鞘翅不振动, 笨重直线飞行)
            // #1668: 同样乘trust — 悬停时无摇摆(真实悬停昆虫翅膀高频但身体平稳)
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

