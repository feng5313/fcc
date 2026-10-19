    if(type==5u){
        float emaC5 = pdF(base+12);  // angVel.x: yaw方向EMA cos (CS写)
        float emaS5 = pdF(base+11);  // rotation.w: yaw方向EMA sin (CS写)
        float emaLen5 = length(float2(emaC5, emaS5));
        float spdH5 = length(pVel.xz);
        // 门限低于CS(20/45): CS已按巡航速度门控, VS只需"有可信速度"做pitch/微调
        float trust5 = smoothstep(20.0, 45.0, spdH5);
        float yawTgt5;
        if(emaLen5 > 0.01){
            yawTgt5 = atan2(emaS5, emaC5);
        } else {
            // EMA未建立(出生首帧) → 原始速度方向 (iyv出生已对齐同公式)
            yawTgt5 = (spdH5 > 0.5) ? atan2(-pVel.x, -pVel.z) : 0.0;
        }
        float yawCur5 = pdF(base+15);  // angVel.w: CS持久化航向
        yawCur5 = glMod(yawCur5 + 3.14159265, 6.2831853) - 3.14159265;
        float dyaw5 = glMod(yawTgt5 - yawCur5 + 3.14159265, 6.2831853) - 3.14159265;
        float yawH = yawCur5 + dyaw5 * (trust5 * 0.25);
        // Pitch: 消费CS pitchEMA状态机(τ≈0.33s EMA+不对称快充+水平速信任门+
        // 软死区, extra2.z编码-4.0守卫域) — 原直取瞬时atan2(vy,|vxz|)为俯仰
        // 跳变源(边界反弹vy翻转/8Hz扇翅/航段切换1:1瞬时映射=短距离快速俯仰,
        // 违反飞行惯性), 鱼管线同构已证EMA状态机为标准解。出域(未初始化/
        // Lua fx通道占用)回退原始atan2×trust5零回归。
        float rawPB5 = pdF(base+26);   // extra2.z: CS pitchEMA编码槽
        float pitchH5 = (rawPB5 > -6.0 && rawPB5 < -2.6)
                      ? clamp(rawPB5 + 4.0, -1.05, 1.05)
                      : clamp(atan2(pVel.y, max(spdH5, 0.001)) * trust5, -1.05, 1.05);
        // Step1: Pitch — 绕X轴(局部): 头(0,0,-1)经Rx(θ): y'=sinθ → pitchH>0头朝上
        float pca5 = cos(pitchH5), psa5 = sin(pitchH5);
        float rpy5 = rp.y*pca5 - rp.z*psa5;
        float rpz5 = rp.y*psa5 + rp.z*pca5;
        rp = float3(rp.x, rpy5, rpz5);
        float rny5 = rn.y*pca5 - rn.z*psa5;
        float rnz5 = rn.y*psa5 + rn.z*pca5;
        rn = float3(rn.x, rny5, rnz5);
        float rnyT5 = rnr.y*pca5 - rnr.z*psa5;
        float rnzT5 = rnr.y*psa5 + rnr.z*pca5;
        rnr = float3(rnr.x, rnyT5, rnzT5);
        float rty5 = rtan.y*pca5 - rtan.z*psa5;
        float rtz5 = rtan.y*psa5 + rtan.z*pca5;
        rtan = float3(rtan.x, rty5, rtz5);
        float rby5 = rbit.y*pca5 - rbit.z*psa5;
        float rbz5 = rbit.y*psa5 + rbit.z*pca5;
        rbit = float3(rbit.x, rby5, rbz5);
        // Step2: Yaw — 绕Y轴(世界): 头对齐水平飞行方向
        // Ry(θ): x'=x*cos+z*sin, z'=-x*sin+z*cos; 头(0,0,-1)→(-sinθ,0,-cosθ)
        float yca5 = cos(yawH), ysa5 = sin(yawH);
        float rpx5 = rp.x*yca5 + rp.z*ysa5;
        float rpz5y = -rp.x*ysa5 + rp.z*yca5;
        rp = float3(rpx5, rp.y, rpz5y);
        float rnx5 = rn.x*yca5 + rn.z*ysa5;
        float rnz5y = -rn.x*ysa5 + rn.z*yca5;
        rn = float3(rnx5, rn.y, rnz5y);
        float rnxT5 = rnr.x*yca5 + rnr.z*ysa5;
        float rnzT5y = -rnr.x*ysa5 + rnr.z*yca5;
        rnr = float3(rnxT5, rnr.y, rnzT5y);
        float rtx5 = rtan.x*yca5 + rtan.z*ysa5;
        float rtz5y = -rtan.x*ysa5 + rtan.z*yca5;
        rtan = float3(rtx5, rtan.y, rtz5y);
        float rbx5 = rbit.x*yca5 + rbit.z*ysa5;
        float rbz5y = -rbit.x*ysa5 + rbit.z*yca5;
        rbit = float3(rbx5, rbit.y, rbz5y);
    }