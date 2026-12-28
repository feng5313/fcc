// [cs_emit|switch] Spark 流光 (pt4) — 10种发光模型, 行为按变体分化
// 0光影 1星芒 2十字 3螺旋 4六角 5萤火虫(漂浮) 6极光(独立绘制) 7电弧 8流星 9光斑(同光影)
const float meteorPlayback = 0.25;
float meteorKms = 0.0;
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
    // 流星：面板大小为入射直径，速度按入射方向分解。
    if (variant == 8u) {
        life = max(e.lifeParams.x, 0.001);
        initLife = life;
        psize = max(e.lifeParams.z, 0.0);
        // NASA/JPL Fireball API req-vel=true，363 个峰值亮度时速度样本（km/s）。
        // 低速段每 8 个秩一个节点，最高 11 个样本逐个保留。
        static const float speedQ[45] = {
            9.8,11.5,11.7,12.2,12.3,12.7,13.0,13.3,13.6,13.8,14.1,14.3,
            14.5,14.9,15.1,15.3,15.7,15.9,16.2,16.4,16.7,16.9,17.1,17.4,
            17.6,17.8,18.1,18.3,18.7,19.2,19.6,19.8,20.1,20.7,21.0,21.5,
            21.9,22.6,23.3,24.2,25.1,26.6,28.3,30.8,36.5
        };
        static const float fastQ[11] = {36.5,36.5,37.3,39.2,40.4,42.3,44.8,46.4,49.0,69.2,71.1};
        float rankM = min(362.0, floor(rnd() * 363.0));
        uint binM = min(43u, uint(rankM) >> 3);
        meteorKms = rankM >= 352.0 ? fastQ[uint(max(0.0,rankM - 352.0))]
                  : lerp(speedQ[binM],speedQ[binM+1u],frac(rankM * 0.125));
        // 同一播放倍率用于天空世界和普通粒子域，烧蚀仍按实测速度计算。
        float mSpd = meteorKms * meteorPlayback * 70.0;
        float mDirX = abs(e.dirCone.x) > 0.01 ? sign(e.dirCone.x) : (rnd() > 0.5 ? 1.0 : -1.0);
        float mPitch = radians(lerp(21.0, 53.0, rnd()));
        vel = normalize(float3(mDirX * cos(mPitch), -sin(mPitch), (rnd() - 0.5) * 0.06)) * mSpd;
        iyv = 0.0; ipv = 0.0; irv = 0.0;
        meteRoll = atan2(-vel.x, vel.y);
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
