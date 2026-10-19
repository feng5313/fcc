// [cs_emit|switch] Fire 火焰 (pt10)
if(pt==10u){
    static const float fsz[10] = {1.35,0.55,0.95,1.55,0.70,0.85,0.80,1.10,0.42,1.70};
    psize *= fsz[min(variant,9u)];
    // 火焰强度 vfxA(velParams.w, 默认0.9) — 强度0→几乎无火:
    // 发射尺寸随强度坍缩 (0.9=1.0×, 0=0.15×; FS 再乘密度存在度)
    float fA = clamp(e.velParams.w / 0.9, 0.0, 1.67);
    psize *= 0.15 + 0.85 * pow(fA, 1.2);
    // 喷射方向 emitParams.w = vfxE 角度0~360°(0=上,90=右,顺时针);
    // θ持久存 angVel.w — VS 按变体旋转画布朝向(喷枪恒定/其他回正),
    // 物理CS 按变体维持喷射速度 (不再只是出射瞬间剪切)
    float jetAng = clamp(e.emitParams.w, 0.0, 360.0);
    if (e.emitParams.w <= -0.5) jetAng = 0.0; // 未初始化(-1) → 默认上
    iyv = radians(jetAng);
    uint svF = min(variant, 9u);
    if (svF == 4u) {
        // 烛火: 火苗大小约半, 根固定原地 (焰体形态/升腾全在FS/VS)
        psize *= 0.85;
        vel = float3(0.0, 0.0, 0.0);
    } else if (svF == 5u) {
        // 喷枪火焰: 大小减半, 根固定;
        // 喷射长度由VS画布拉伸(∝强度), 焰层(心/内/外)在FS
        psize *= 0.35;
        vel = float3(0.0, 0.0, 0.0);
    } else if (svF == 8u) {
        // 喷射火舌: 根固定, 长度=力度
        vel = float3(0.0, 0.0, 0.0);
    }
    shapeParam=float(svF); irv=(rnd()-0.5)*0.3;
}
