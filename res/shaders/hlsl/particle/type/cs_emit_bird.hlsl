// [cs_emit|switch] Bird 飞鸟 (pt5) — 3D飞行(真纵深/俯仰)+翅膀扇动(VS驱动)+鸟群编队(CS物理驱动)
if(pt==5u){
    shapeParam = float(min(variant, 9u)); // 记录鸟种索引(0..9)供VS/FS/CS使用
    irv = 0.0;  // rotation.w复用为yaw方向EMA sin分量状态, 初始0 (同鱼)
    ipv = 0.0;  // angVel.x复用为yaw方向EMA cos分量, 初始0
    // 横穿种(#10592): 大雁3/白鹤4/火烈鸟9 全图模式默认川流横穿
    // (椋鸟7不横穿#2327 — murmuration整群域内盘旋, 出生=发射盒内随机,
    // CS侧2.3×恢复+1.35×巡航追赶入群=黄昏集结观感, 满群后无新生)
    // 批方向hash(批周期32~48s+发射器seed): 同批同向, 前进出口销毁,
    // 新批反向图外缘随机重生(往返川流); 出生=起点侧盒外带(60~260px
    // 随机), 初速朝图内水平主导; extra.w=方向±1(0=非横穿; 鸟域空闲
    // 槽 — 鱼swimPhase/水花相位与鸟互斥, CS物理鸟块读extra.w定航向)
    {
        int bsv5 = int(min(variant, 9u));
        int emitMode5 = int(e.extraParams.x + 0.5);
        if(emitMode5 == 0 && (bsv5 == 3 || bsv5 == 4 || bsv5 == 9)){
            float batchPer5 = 32.0 + frac(float(em) * 0.371) * 16.0;
            float batchNo5 = floor(uElapsedTime / batchPer5);
            float dirX5 = (frac(sin(batchNo5 * 12.9898 + float(em) * 78.233)
                                * 43758.5453) > 0.5) ? 1.0 : -1.0;
            float boxHalfX5 = abs(e.sizeDir.x) * 0.5;
            pos.x = e.posShape.x - dirX5 * (boxHalfX5 + 60.0 + rnd() * 200.0);
            dir = normalize(float3(dirX5, (rnd() - 0.5) * 0.18,
                                   (rnd() - 0.5) * 0.35));
            sp = max(sp, 40.0);
            birdCross5 = dirX5;
        }
    }
    // 出生头即对齐3D初速 — yaw公式与CS状态机/VS heading同源:
    // yaw=atan(-vx,-vz) (头(0,0,-1)经Ry(yaw)指向水平速度方向)
    iyv = atan2(-dir.x, -dir.z);
    // 鸟寿命完全遵守设置 — 顶格30=无限寿命(写1e5≈27.7h; FS生消=固定
    // 0.66s绝对时间, 无限寿命不破坏fade)。
    // 有限寿命=精确等于设置值, 禁±15%错峰(错峰由发射率控制)。
    life = clamp(life, 0.3, 30.0);
    if (life >= 29.9) life = 100000.0;
    initLife = life;
    // 发射率保真 — 无条件从边缘带发射, 不做集结门槛丢弃
    // (集结窗口仅~2.4s的门槛会让低发射率下表观出生率暴跌)。
    // 中途出生的鸟由CS侧1.6×巡航追赶: 追上则入队; 追不上=队尾散兵
    // 快速横穿不停留; 老队伍出图(oob逐个杀)时新鸟自动成为新前沿
    // → 新队伍无缝衔接。
}
