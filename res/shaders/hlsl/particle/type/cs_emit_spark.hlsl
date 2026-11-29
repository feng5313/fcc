// [cs_emit|switch] Spark 流光 (pt4) — 10种发光模型, 行为按变体分化
// 0光影 1星芒 2十字 3螺旋 4六角 5萤火虫(漂浮) 6熔滴 7电弧 8流星 9光斑(同光影)
if(pt==4u){
    shapeParam = float(min(variant, 9u)); // 记录变体供CS物理variant分支
    if (variant == 5u) {
        // 萤火虫:
        // 水平慢飞 + 长寿命30±10 (流光默认3s) + size14±4 + speed90±50水平随机
        iyv = (rnd() - 0.5) * 1.0;                 // 近水平发射
        psize = 14.0 + (rnd() - 0.5) * 8.0;        // size 14±4
        life = 30.0 + (rnd() - 0.5) * 20.0;        // life 30±10
        initLife = life;
        float spd = 90.0 + (rnd() - 0.5) * 100.0;  // speed 90±50
        float angE = rnd() * 6.2831853;            // 水平面随机方向
        vel = float3(cos(angE) * spd, (rnd() - 0.5) * 40.0, (rnd() - 0.5) * 60.0);
    }
    // v9光斑行为=光影(默认发射), 无特殊分支
    // 真实流星(sv8): 陨石高速斜向划落 — 绝非普通流光的慢速漂移!
    //  - 初速 900~1600 px/s 斜向下 (倾角10°~35°)
    //  - 寿命 1.0~2.2s: 短暂划过画面即烧蚀殆尽
    //  - 头部 11~17px (VS按速度再拉伸成火球+长尾)
    //  - 水平方向: 发射域在图片内(UI锚定), dirCone.x≠0时沿进场方向
    //    (逆风侧UI设dirX=进场向), 否则随机左/右划入
    if (variant == 8u) {
        // 尊重面板「寿命」/「大小」滑条 — 面板值=均值(±20%/±15%随机)
        // (默认1.8s/12px; 用户拉大寿命/大小流星必须实时响应)
        life = max(e.lifeParams.x * (0.8 + rnd() * 0.4), 0.3);
        initLife = life;
        psize = max(e.lifeParams.z * (0.85 + rnd() * 0.3), 4.0);
        float mSpd = 900.0 + rnd() * 700.0;
        float mDirX = (abs(e.dirCone.x) > 0.01)
                          ? sign(e.dirCone.x)
                          : ((rnd() > 0.5) ? 1.0 : -1.0);
        float mPitch = radians(10.0 + rnd() * 25.0);
        vel = normalize(float3(mDirX * cos(mPitch), -sin(mPitch),
                               (rnd() - 0.5) * 0.06)) * mSpd;
        iyv = 0.0; ipv = 0.0; irv = 0.0;   // 禁角速度扰动尾迹朝向
        meteRoll = atan2(-vel.x, vel.y);    // 与物理CS sv8对齐公式一致
    }
    // (#2919) sv7电场出生态(满能量/强度随机/影响半径)在 cs_emit_post 扩展槽
    // 清零之后写入(本片段先于post, 直写会被归零) — 见cs_emit_post电场块
    // 速度系数 vfxF(emitParams.w, 面板0~5, 默认1): <0.1=静止(初速清零),
    // 否则初速×系数 — 全部流光变体生效(光影/星芒/萤火虫/流星…);
    // 存量粒子的持续运动由物理CS b4积分同源缩放(实时拖动即时生效)
    {
        float spdK = clamp(e.emitParams.w, 0.0, 5.0);
        if (spdK < 0.1) spdK = 0.0;
        vel *= spdK;
    }
    // 光影(sv0)/彩虹(sv9)+发射位置=固定位置 → 钉住的点光/彩虹衬景粒
    // (#11605/#12378): 出生零速, 与物理CS sparkPin4同源判据 — 存储状态不留速度, 光心钉死在发射点
    if ((variant == 0u || variant == 9u) && abs(e.emitShift.w - 4.0) < 0.5) {
        vel = float3(0.0, 0.0, 0.0);
        // 彩虹锁定变体(extraParams.z=1): 衬景粒零尺寸(零像素quad不可见) —
        // 彩虹本体=全屏FS弧, 风主令"删除光斑"; 随机域(z=0)sv9光斑粒子保留
        if (variant == 9u && e.extraParams.z > 0.5)
            psize = 0.0;
    }
}
