// ============================================================================
// [cs_physics·body/c1_torque_rotate.hlsl] 旋转气动力矩(叶/花瓣/蒲公英/纸片/雪雹/流光自旋)+旋转积分(物种排除表)+流星尾向对齐与烧蚀减速
// (DX11译自 glsl/particle/physics/body/c1_torque_rotate.glsl)
// 管线位置: main()体
// ============================================================================
    // ================================================================
    // 旋转力矩 (v4: 大幅增强随机性和混乱度)
    // 加入随机方向突变: 每粒子不同频率+相位的噪声力矩
    // 目标: 每片叶子/花瓣都有独特的翻滚节奏, 时快时慢, 方向随机变化
    // ================================================================
    float flutterFreq = 2.0 + seedA * 3.0 + seedB * 2.0;
    float dynamicPress = speed * speed * 0.0002;
    float pitchNoise = perlin3D(float3(seed*0.1, time*0.8, pos.y*0.008) + noiseOffset*0.01);
    float gustImpulse = perlin3D(float3(seed*0.05, time*0.5, seed*0.3) + noiseOffset*0.02);

    float aeroTorquePitch = 0.0;
    float aeroTorqueRoll = 0.0;
    float aeroTorqueYaw = 0.0;
    // 贴地后禁止翻滚扭矩 (避免雪花等落地仍滚)
    // 浮态叶/纸(#9888水面): extra2.x=1=c2置浮态标记 — 同禁翻滚扭矩
    // (c2每帧展平pitch+零速, 扭矩每帧重加会压过展平收敛=持续翻滚)
    bool floatingW = (type <= 3u && p.extra2.x > 0.5);
    bool grounded = (pos.y <= uGround.x + 0.75) || floatingW;

    if(type<=1u && !floatingW) {
        // === 叶子/花瓣: 翻滚(tumbling) + 随机突变 ===
        float rotDir = pitchVel >= 0.0 ? 1.0 : -1.0;
        if(abs(pitchVel) < 0.1) rotDir = (sin(seed*10.0) >= 0.0) ? 1.0 : -1.0;

        if(aspect < 0.3) {
            // 细长叶(柳/竹): 钟摆式yaw摆动, 像旗帜飘动
            aeroTorqueYaw = sin(time * flutterFreq + seed*10.0) * 40.0
                          + pitchNoise * turbFactor * 30.0
                          + gustImpulse * 25.0;
            aeroTorquePitch = sin(time * flutterFreq * 0.7 + seed*5.0) * 15.0
                            + rotDir * dynamicPress * massInv * 0.3;
            aeroTorqueRoll = perlin3D(float3(seed*0.3, time*0.5, pos.x*0.01)) * 12.0;
        } else {
            // 宽叶/中等叶: autorotation翻滚 + 阵风扰动
            aeroTorquePitch = rotDir * dynamicPress * massInv * 0.4
                            + sin(time * flutterFreq + seed*8.0) * 35.0
                            + pitchNoise * turbFactor * 25.0
                            + gustImpulse * 30.0; // 阵风冲击: 随机改变翻滚速度
            // yaw自旋 + 阵风
            aeroTorqueYaw = sin(time * 1.5 + seed*8.0) * 12.0
                          + gustImpulse * 8.0;
            aeroTorqueRoll = perlin3D(float3(seed*0.2, time*0.4, pos.x*0.01)) * 12.0;
        }
    } else if(type==2u && !floatingW) {
        // 蒲公英: 极轻, 缓慢摇摆 + 阵风
        aeroTorquePitch = pitchNoise * turbFactor * 15.0 + sin(time*1.5+seed*5.0)*10.0
                        + gustImpulse * 12.0;
        aeroTorqueYaw = sin(time + seed*15.0) * 10.0 + gustImpulse * 8.0;
        aeroTorqueRoll = perlin3D(float3(seed*0.2, time*0.3, pos.x*0.01)) * 8.0;
    } else if(type==3u && !floatingW) {
        // 纸片: 翻滚最明显 + 随机突变
        // per-variant倍率(variantParams, Lua可改):
        //   flutterMul×颤动频率 / tumbleMul×翻滚扭矩(整块) / yawSpin=追加自旋扭矩
        // #2551 报纸物理现实: tumbleMul≤0.02(报纸默认0) → 翻滚/自旋扭矩整块
        // 归零 — 大张报纸空中不旋转(水平摇摆飘降, 姿态收敛见b2报纸块)
        int curlIdx = int(p.typeColor.y) - int(uTexBaseAt(3));
        float handed = frac(seed * 0.317) < 0.5 ? -1.0 : 1.0;
        float loadP = dynamicPress / (dynamicPress + 5.0);
        if(curlIdx==7){
            float flutterP = sin(time * flutterFreq * paperFA.x + seed * 0.83);
            aeroTorquePitch = paperFA.y * loadP * (flutterP * 32.0 + gustImpulse * 24.0)
                            + handed * loadP * 22.0;
            aeroTorqueRoll = loadP * pitchNoise * 14.0;
            aeroTorqueYaw = handed * paperFA.z * loadP * 30.0;
        } else if(paperFA.y > 0.02){
            float flutP3 = flutterFreq * max(paperFA.x, 0.05);
            float rotDir = pitchVel >= 0.0 ? 1.0 : -1.0;
            if(abs(pitchVel) < 0.1) rotDir = (sin(seed*10.0) >= 0.0) ? 1.0 : -1.0;
            aeroTorquePitch = (rotDir * dynamicPress * massInv * 0.5
                            + sin(time * flutP3 * 1.5 + seed*8.0) * 45.0
                            + gustImpulse * 35.0) * max(paperFA.y, 0.05);
            aeroTorqueYaw = sin(time * 2.0 + seed*8.0) * 8.0 + paperFA.z * 30.0;
            if(curlIdx==8){
                // 将来流投影到螺旋轴，按导程求无滑移角速度；半径越小转速越高。
                float3 axisP = float3(cos(pitch)*sin(roll), cos(pitch)*cos(roll), -sin(pitch));
                float axialFlow = -dot(vel, axisP);
                float circP = 0.49 + 0.38 * frac(seed * 0.47);
                float halfLen = max(2.8 * size * (uCollision2.x / 1080.0), 1.0);
                float turnsP = 2.4 * lerp(0.36, 1.38, seedA);
                float leadP = 2.0 * halfLen * sqrt(1.0 - circP*circP) / turnsP;
                float targetSpin = handed * 6.2831853 * axialFlow / max(leadP, 1.0);
                targetSpin *= 0.76 / sqrt(1.0 + targetSpin*targetSpin * 0.0016);
                float response = 1.4 + 7.0 * loadP;
                aeroTorqueYaw = targetSpin * response; // 反向阻尼在下方隐式积分
                // 陀螺效应抵抗横向扰动，偏心卷尾在旋转中产生周期性进动。
                float gyro = saturate(abs(yawVel) / 14.0);
                aeroTorquePitch = aeroTorquePitch * (1.0 - gyro * 0.60)
                                + loadP * (rotDir * 6.0 + 11.0 * cos(p.extra3.z));
                aeroTorqueRoll = loadP * (pitchNoise * 16.0 + 15.0 * sin(p.extra3.z));
            }
        }
    // 鱼群(t6)姿态由游泳块+yaw状态机管理(无翻滚扭矩分支)
    } else if(isFlat && !grounded) {
        // 其他扁平粒子: 随机旋转 + 阵风
        aeroTorquePitch = pitchNoise * turbFactor * 12.0 + gustImpulse * 15.0;
        aeroTorqueRoll = perlin3D(float3(seed*0.2, time*0.3, pos.x*0.01)) * 8.0;
        aeroTorqueYaw = sin(time * 0.8 + seed*15.0) * 8.0;
    // 雪雹持续翻滚扭矩(emit随机初速会被0.5强阻尼1秒内衰减殆尽,
    // 陨石翻滚会中途"冻住"死板); 持续噪声扭矩+面板vfxF旋转倍率(windEnv.w)缩放:
    // hv0-3雪flake轻快摇曳 / hv4-5冰雹钝重滚落 / hv6-9陨石狂暴翻滚
    } else if(type==8u && !grounded) {
        // flake不消费"旋转翻滚"参数 — 自然轻快摇曳
        // (spinMul固定1.0, 不受vfxF滑条控制; 冰雹/陨石保留vfxF倍率)
        float spinMul = 1.0;
        int emIdSm = int(p.extra.y);
        if(hvPhys >= 4u && emIdSm >= 0 && emIdSm < uEmitterWindCount)
            spinMul = clamp(emitters[emIdSm].windEnv.w, 0.0, 3.0);
        // 姿态分化: 持续扭矩也按hv分级 — 陨铁狂暴9.5/熔岩核沉缓4.0/
        // 星尘轻摆2.5/焰星0.6(彗星弹道稳定, 头始终指向飞行方向)
        float spinBase = (hvPhys <= 3u) ? 11.0 : (hvPhys <= 5u ? 7.0
                        : (hvPhys==6u ? 9.5 : (hvPhys==7u ? 4.0 : (hvPhys==8u ? 2.5 : 0.6))));
        aeroTorquePitch = pitchNoise * turbFactor * spinBase * spinMul
                        + perlin3D(float3(seed*0.13, time*0.41, pos.y*0.01)) * 5.0 * spinMul;
        aeroTorqueRoll = perlin3D(float3(seed*0.2, time*0.33, pos.x*0.01)) * spinBase * spinMul;
        aeroTorqueYaw = sin(time * (0.9 + frac(seed*0.037)*0.5) + seed*15.0) * 8.0 * spinMul;
    } else if(type==18u && !grounded && p.extra3.w < 0.5){
        // #12362 器物/碎片下落随机小幅翻滚(风主令) — 实体坠落tumble:
        // 低频噪声扭矩持续缓转(非叶片高频颤动), 叠加出生随机初角速度
        // (cs_emit)与阵风扰动; 入水后(extra2.x≥1哨兵)浮态姿态由c2
        // 全权管理(展平+缓转), 落地(grounded)自然停驻 — 本分支退出
        aeroTorquePitch = pitchNoise * 4.0 + gustImpulse * 3.0;
        aeroTorqueRoll  = perlin3D(float3(seed*0.21, time*0.31, pos.x*0.011)) * 3.0;
        aeroTorqueYaw   = sin(time * (0.6 + frac(seed*0.043)*0.7) + seed*13.0) * 4.0
                        + perlin3D(float3(seed*0.17, time*0.37, pos.y*0.012)) * 2.5;
    }
    // 流光发光体自旋 — 星芒(1)/十字(2)/螺旋(3)/六角(4)按形状持续旋转;
    // 不同变体不同转速与方向 (萤火虫5/熔滴6/电弧7/流星8/光斑9不转: 有体态/轨迹语义)
    if(type==4u && svSp4 >= 1u && svSp4 <= 4u){
        float spinDir = (frac(seed * 0.317) > 0.5) ? 1.0 : -1.0;
        aeroTorqueRoll = spinDir * (4.0 + float(svSp4) * 2.0);
    }

    // 旋转积分 (闪电/烟花/昆虫自管旋转, 禁通用阻尼覆盖)
    // 火焰(10)排除 — angVel.w=喷射方向角由VS按粒子年龄衰减, CS阻尼会吃掉它
    // 鱼群(6)排除 — roll/pitch/yaw全部由游泳块+yaw EMA状态机管理
    // 飞鸟(5)排除 — angVel.w语义是"φ航向角"(非角速度), 此块
    //   yawVel*=yawDamp 每帧衰减φ 5-12%(向上飞φ=90°数帧内被拽回0°=侧面飞),
    //   roll+=yawVel*dt*0.3 把φ泄漏进banking, pitch/roll扭矩污染姿态。
    //   鸟的roll(banking)/pitch(恒0)/φ全部由type5块自管 — 与昆虫/鱼群并列排除。
    // 流光速度系数=0(静止, b2)时旋转姿态一并冻结 — "<0.1为静止"全语义
    // #2551 浮态叶/纸(extra2.x>0.5已落水): 旋转积分整块跳过 — 姿态由c2
    // 水面块全权管理(每帧展平pitch+清角速度), 此处任何残余积分都会
    // 与c2展平目标拉锯=水面持续晃动
    if(type!=9u && type!=13u && type!=16u && type!=10u && type!=6u && type!=5u
       && !floatingW
       // #2990 漂浮器物(extra2.x≥1=已入水哨兵): 姿态由c2船体浮力块全权管理
       // (扶正/微摇/残余yaw), 此处残余角速度积分会与c2拉锯=水面姿态抖跳
       && !(type == 18u && p.extra3.w > 0.5)
       && !(type==4u && sparkSpdMul <= 0.0)){
    // 雪flake扁平气动轻阻尼(持续摇曳); 冰雹/陨石中阻尼0.82(防翻滚瞬衰);
    // 器物(18)温和0.96 — 通用0.5会把tumble扭矩1-2帧掐死=下落姿态冻结
    float pitchDamp = (isFlat || flakeFlat) ? lerp(0.86, 0.94, seedB)
                    : ((type==8u) ? 0.82 : ((type==18u) ? 0.96 : 0.5));
    pitchVel += aeroTorquePitch*dt; pitchVel *= pitchDamp;
    // 限制最大角速度
    pitchVel = clamp(pitchVel, -20.0, 20.0);
    pitch += pitchVel*dt; pitch = glslMod(pitch+3.14159265, 6.2831853)-3.14159265;

    float rollDamp = lerp(0.90, 0.96, seedC);
    rollVel += aeroTorqueRoll*dt; rollVel *= rollDamp; roll += rollVel*dt;

    float yawDamp = lerp(0.88, 0.95, seedA);
    bool helicalPaper = type==3u && int(p.typeColor.y)-uTexBaseAt(3)==8;
    if(helicalPaper) yawDamp = rcp(1.0 + dt * (1.4 + 7.0 * dynamicPress / (dynamicPress + 5.0)));
    yawVel += aeroTorqueYaw*dt; yawVel *= yawDamp;
    if(helicalPaper){
        // extra3.z 保存绕纸带局部长轴的相位，不将轴转误投影为屏幕旋转。
        p.extra3.z = glslMod(p.extra3.z + yawVel*dt + 3.14159265, 6.2831853) - 3.14159265;
    }else roll += yawVel*dt * 0.3;
    // #2605 静态mesh域(18器物/导入模型/碎片): 姿态唯一事实源=extra2.xy
    // 轨道相机(VS同源消费, rotation.xy VS不读) — 翻滚积分同步进yaw/pitch:
    // 碎裂碎片(出生angVel非零)真实翻滚, 角速度阻尼衰减自然停驻/漂浮缓变
    if(type == 18u){
        p.extra2.x += yawVel * dt;
        p.extra2.y += pitchVel * dt;
    }
    }
    // 流光流星(sv8) — roll对齐速度反方向 (贴图头朝上, 尾迹拖后):
    // 速度向上飘 → 尾迹朝下; 重力下坠 → 尾迹朝上 (流星划落视觉)
    if(type==4u && svSp4==8u){
        float spdM = length(vel.xy);
        if(spdM > 8.0){
            roll = atan2(-vel.x, vel.y);  // 速度方向的"反方向角" (贴图头在上)
            rollVel = 0.0;               // 禁扭矩扰动尾迹朝向
        }
    }
    // 流星烧蚀末期: 生命最后25%速度骤减 — 陨石烧蚀殆尽的熄火减速
    // (配合VS色温白热→橙红, 末期呈暗红慢速余迹后消散)
    if(type==4u && svSp4==8u && initLife > 0.1 && life < initLife*0.25)
        vel *= max(0.0, 1.0 - 2.5*dt);
