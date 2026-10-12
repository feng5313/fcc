// ============================================================================
// [cs_physics·species/lightning.hlsl] 闪电领袖粒子(type9): 整条电弧由FS SDF绘制, CS只管领袖生长进度
// (DX11译自 glsl/particle/physics/species/lightning.glsl)
// 管线位置: main()体
// ============================================================================
    // === 闪电: 仅领袖粒子; 整条电弧由 FS SDF 绘制 (禁段粒子铁丝/方边) ===
    if(type==9u && life > 0.0 && initLife > 1e-4){
        float phase = p.extra.w;
        if(phase > 1.5){
            // 残留段粒子直接灭
            life = 0.0;
        } else {
            vel = float3(0.0, 0.0, 0.0);
            roll = 0.0; pitch = 0.0; rollVel = 0.0;
            if(yawVel < 8.0) yawVel = max(size, 80.0);
            // 大小跟面板: 默认100; 禁强制抬到140+
            float boltScale = clamp(max(yawVel, size), 60.0, 400.0);
            size = boltScale;
            // pitchVel 复用为生长进度 0..1
            float ageL = clamp(1.0 - life/initLife, 0.0, 1.0);
            float growDur = 0.18;
            pitchVel = clamp(ageL / growDur, 0.0, 1.0);
        }
    }
