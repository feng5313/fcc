    if(type==6u){
        float3 aimF = (length(pVel) > 1.0) ? normalize(pVel) : float3(0.0, 0.0, -1.0);
        // 世界系(水面xy, z=水深+背朝上) → mesh水平系: Rx(−fishAnchorAng)常量
        // (锚90°: (x,y,z)→(x,z,−y); 特写展台锚0°恒等)
        float cCamF = cos(fishAnchorAng), sCamF = sin(fishAnchorAng);
        // 基准是常量锚角(世界姿态与视角无关), 禁回退实时camPitchAng
        // (Rx(−θ)预旋转=heading随视角重算=伪3D"旋转模型", 禁用)
        aimF = float3(aimF.x,
                    aimF.y * cCamF + aimF.z * sCamF,
                    -aimF.y * sCamF + aimF.z * cCamF);
        // 俯仰直接消费CS pitchEMA状态机(cs_physics: 目标=atan(vz,|vx,vy|),
        // τ≈0.4s EMA+不对称快充+低速信任门+软死区, 编码存typeColor.z=base+18
        // =pitchEMA-4.0)。pitchEMA与pitchRaw同域同符号(锚90°: aimF.y
        // ≡vz), 直接替换零约定差异; 解码守卫rawH∈(-6.0,-2.6)与诊断端
        // (particle_system_opengl)同源, 用户自定义色相[0,361)/本色-1
        // 出域→回退原始atan(零回归)。行为驱动: pitchEMA由CS行为状态机平滑,
        // 非硬编码改写位置/方向。
        float rawHF = pdF(base+18);
        // 锚90°(世界系)门控: pitchEMA目标=atan(vz,|vx,vy|)与锚90°旋转后
        // pitchRaw=atan(aimF.y=vz,|aimF.xz|=|vx,vy|)同域同符号; 特写展台锚0°
        // 时mesh局部俯仰基准=世界y≠pitchEMA的z基准 → 回退原始atan零回归。
        float pitchHF = (fishAnchorAng > 0.5 && rawHF > -6.0 && rawHF < -2.6)
                      ? clamp(rawHF + 4.0, -1.30, 1.30)
                      : atan2(aimF.y, max(length(aimF.xz), 1e-4));
        // 渲染头朝向唯一权威=CS heading EMA槽(base+11/12, 真角度
        // EMA+单帧角步钳+trust低速冻结)。全带消费EMA: 60fps钳步2400°/s
        // (转弯速度×2后C-start 0.1s×180°=1800°/s不受损, 转弯跟随τ0.0625s),
        // 连续大步零瞬跳;
        // trust=0冻结保持, 行为驱动(CS状态机平滑, 非硬编码)。
        float yawHF;
        {
            float latS = pdF(base+11);
            float latC = pdF(base+12);
            float2 lat = float2(latS, latC);
            if(dot(lat, lat) < 0.25) lat = float2(0.0, 1.0);   // 出生退化+x
            else lat = normalize(lat);
            yawHF = atan2(lat.x, lat.y);
        }
        float pcaF = cos(pitchHF), psaF = sin(pitchHF);
        float rpy_xF = rp.y*pcaF - rp.z*psaF;
        float rpz_xF = rp.y*psaF + rp.z*pcaF;
        rp = float3(rp.x, rpy_xF, rpz_xF);
        float rny_xF = rn.y*pcaF - rn.z*psaF;
        float rnz_xF = rn.y*psaF + rn.z*pcaF;
        rn = float3(rn.x, rny_xF, rnz_xF);
        // 真实法线同步旋转 (heading pitch)
        float rnyT_xF = rnr.y*pcaF - rnr.z*psaF;
        float rnzT_xF = rnr.y*psaF + rnr.z*pcaF;
        rnr = float3(rnr.x, rnyT_xF, rnzT_xF);

        float ycaF = cos(yawHF), ysaF = sin(yawHF);
        // 远侧眼剔除 — 眼quad法线局部(±1,0,0), 经yaw(ycaF,ysaF)+camPitch
        // (cca=cos(camPitchAng)≥0)旋转后z分量=∓ysaF*cca。相机在+Z侧(viewZ=cameraDist
        // -worldPos.z, FS"N.z<0=背面"同源印证) → z分量<0=背面朝相机=远侧眼。
        // 游向无关(任意yaw符号都正确)。远侧眼镜像到近侧对称位置(与近侧眼顶点重合:
        // 同UV同相位零撕裂), 法线x同步翻转→与近侧眼完全一致。
        // |ysaF|<0.05死区: 正面对称视角双眼均在轮廓边缘, 不剔除。
        if(abs(ysaF) > 0.05 && muv.x > 5.5 && muv.x < 6.5 && ((rp.x > 0.0) == (ysaF > 0.0))){
            rp.x = -rp.x;
            rn.x = -rn.x;
            rnr.x = -rnr.x;
        }
        float rpx_yF = rp.x*ycaF + rp.z*ysaF;
        float rpz_yF = -rp.x*ysaF + rp.z*ycaF;
        rp = float3(rpx_yF, rp.y, rpz_yF);
        float rnx_yF = rn.x*ycaF + rn.z*ysaF;
        float rnz_yF = -rn.x*ysaF + rn.z*ycaF;
        rn = float3(rnx_yF, rn.y, rnz_yF);
        // 真实法线同步旋转 (heading yaw)
        float rnxT_yF = rnr.x*ycaF + rnr.z*ysaF;
        float rnzT_yF = -rnr.x*ysaF + rnr.z*ycaF;
        rnr = float3(rnxT_yF, rnr.y, rnzT_yF);
        float rtx_yF = rtan.x*ycaF + rtan.z*ysaF;
        float rtz_yF = -rtan.x*ysaF + rtan.z*ycaF;
        rtan = float3(rtx_yF, rtan.y, rtz_yF);
        float rbx_yF = rbit.x*ycaF + rbit.z*ysaF;
        float rbz_yF = -rbit.x*ysaF + rbit.z*ycaF;
        rbit = float3(rbx_yF, rbit.y, rbz_yF);
    }