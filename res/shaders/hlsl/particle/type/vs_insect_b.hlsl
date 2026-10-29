    if(type==16u){
        // === 朝向输入源 = CS持久化EMA方向(水平) + 原始vel(垂直, trust门控) ===
        // emaC/emaS: CS侧速度方向EMA(cos,sin) — 悬停时保持(冻结), 高速时=速度方向。
        // 编码: yawRaw=atan(-vx,-vz), emaC=cos(yawRaw), emaS=sin(yawRaw)
        //       → EMA方向角=atan(emaS,emaC); 单位水平前向=(-emaS,0,-emaC)
        float emaC = pdF(base+12);  // angVel.x 复用 = EMA cos
        float emaS = pdF(base+11);  // rotation.w 复用 = EMA sin
        float emaLen = length(float2(emaC, emaS));
        float spdH = length(pVel.xz);
        // trust与CS同参: 悬停(<50px/s)=0, 巡航(>90px/s)=1
        float trust = smoothstep(50.0, 90.0, spdH);

        // yaw基准角: EMA方向(悬停冻结); 出生未建立EMA时退回原始速度方向+低速混合
        float yawTgt;
        if(emaLen > 0.01){
            yawTgt = atan2(emaS, emaC);
        } else {
            float3 fwd = pVel;
            float fwdLen3D = length(fwd);
            if(fwdLen3D < 1.0){
                float blend = fwdLen3D / 1.0;  // 0→默认方向(头朝-Z), 1→真实方向
                fwd = lerp(float3(0.0, 0.0, -1.0), fwd / max(fwdLen3D, 0.001), blend);
            }
            yawTgt = atan2(-fwd.x, -fwd.z);
        }

        int isv = clamp((int)texIdxF_early - 148, 0, 9);

        // 变换顺序: 先Pitch(局部俯仰)后Yaw(世界转向)!
        // 原因: Pitch绕X轴旋转YZ分量, 对头(0,0,-1)产生Y分量(头朝上);
        //       然后Yaw绕Y轴旋转XZ分量, 把头转到飞行水平方向.
        //       如果先Yaw后Pitch, yaw后头的Y/Z=0, Rx不再产生Y偏移→头部不会朝上!

        // Step1: Pitch — 绕X轴旋转, 抬高头部 (在yaw之前, 局部空间)
        // 头(0,0,-1)经Rx(θ): y'=sin(θ), z'=-cos(θ)
        // pitchH>0→y'>0→头朝上 ✓
        // velPitch乘trust — 悬停时pitch→0(身体水平, 真实蜻蜓悬停姿态),
        //        悬停vel.y微扰噪声不再引起俯仰抖动; 巡航时完整跟随垂直机动。
        float velPitch = atan2(pVel.y, max(spdH, 0.001)) * trust;
        float pitchH = velPitch;  // 基础: 跟随垂直速度
        // 蝶/蜂/甲虫(isv!=6,7): 头部45°朝上偏置
        // 展示模式(#2482): 全昆虫物种立姿 — 身体贴墙面(转90°), 翅面正对
        // 相机(标本钉板式正面展开图); 平视(viewAngle=0.5)即完整翅面
        if(uInsectDisplayMode > 0.5){
            pitchH = 1.5708;  // 展示立姿: 身体转90°躺平, 翅膀竖立面向相机
        } else if(isv != 6 && isv != 7){
            pitchH += 0.7854;  // +45°: 头朝上
        }
        // 限制俯仰范围: ±60°(防止翻转)
        pitchH = clamp(pitchH, -1.0472, 1.0472);
        float pca = cos(pitchH), psa = sin(pitchH);
        // Rx(pitchH): y'=y*cos-z*sin, z'=y*sin+z*cos
        float rpy_x = rp.y*pca - rp.z*psa;
        float rpz_x = rp.y*psa + rp.z*pca;
        rp = float3(rp.x, rpy_x, rpz_x);
        float rny_x = rn.y*pca - rn.z*psa;
        float rnz_x = rn.y*psa + rn.z*pca;
        rn = float3(rn.x, rny_x, rnz_x);
        float rty_x = rtan.y*pca - rtan.z*psa;
        float rtz_x = rtan.y*psa + rtan.z*pca;
        rtan = float3(rtan.x, rty_x, rtz_x);
        float rby_x = rbit.y*pca - rbit.z*psa;
        float rbz_x = rbit.y*psa + rbit.z*pca;
        rbit = float3(rbit.x, rby_x, rbz_x);

        // Step2: Yaw — 绕Y轴旋转, 头对齐飞行水平方向 (在世界空间)
        // 头现在是(sin(pitchH), 0, -cos(pitchH)) (pitch后), Y不变
        // Ry(θ): x'=x*cos+z*sin, z'=-x*sin+z*cos
        // 验证: 向右飞(vel=(1,0,0))→yawTgt=-π/2→头x'方向=+X ✓
        //
        // yaw=CS持久化朝向(angVel.w, 见cs_physics状态机),
        //   高速(>90px/s)CS已EMA平滑追踪; 悬停(<50px/s)CS冻结朝向。
        //   yawTgt=EMA方向角(块首已算, 悬停冻结); VS端仅做轻度渲染微调:
        //   高速25%, 悬停0 — 渲染与物理状态一致且连续。
        float yawCur = pdF(base+15);  // angVel.w = CS持久化朝向
        yawCur = glMod(yawCur + 3.14159265, 6.2831853) - 3.14159265;  // 归一化[-π,π]
        float alignBlend = trust * 0.25;  // 0~0.25: 悬停0, 高速0.25
        float dyaw = yawTgt - yawCur;
        dyaw = glMod(dyaw + 3.14159265, 6.2831853) - 3.14159265;      // 最短弧
        float yawH = yawCur + dyaw * alignBlend;
        if(uInsectDisplayMode > 0.5){
            yawH = 0.0;  // 展示(#2482): 全物种头朝-Z(相机), 不随速度转向 — 翅膀左右对称展开
        }
        float yca = cos(yawH), ysa = sin(yawH);
        // Ry(yawH): x'=x*cos+z*sin, z'=-x*sin+z*cos
        float rpx_y = rp.x*yca + rp.z*ysa;
        float rpz_y = -rp.x*ysa + rp.z*yca;
        rp = float3(rpx_y, rp.y, rpz_y);
        float rnx_y = rn.x*yca + rn.z*ysa;
        float rnz_y = -rn.x*ysa + rn.z*yca;
        rn = float3(rnx_y, rn.y, rnz_y);
        float rtx_y = rtan.x*yca + rtan.z*ysa;
        float rtz_y = -rtan.x*ysa + rtan.z*yca;
        rtan = float3(rtx_y, rtan.y, rtz_y);
        float rbx_y = rbit.x*yca + rbit.z*ysa;
        float rbz_y = -rbit.x*ysa + rbit.z*yca;
        rbit = float3(rbx_y, rbit.y, rbz_y);
    }