// [cs_emit|switch] Fireworks 烟花 (pt13)
if(pt==13u){
    // lifeParams.z=弹体上限; 在 [≥75%上限, 上限] 抽, 避免 20+rand*max 抽到暗淡稀疏劣质弹
    float maxS = clamp(e.lifeParams.z, 40.0, 350.0);
    // 对齐原版 fireworks.js: size = 20 + rand * min(350, maxSize)
    // maxSize 从 20 起每发烟花 +20 (原版 this.maxSize += 20)
    // 用 elapsedTime × emitRate 近似发射次数; 5 发后 maxSize 才到 120, 后期才偶有大烟花
    float launchCount = uElapsedTime * 3.0;  // emitRate≈3/s
    // 斜坡下限对齐160 — uElapsedTime是系统全局时间, 首次选烟花时≈0;
    // CPU侧s_fwMaxSize已160起步("勿从过低起步爬出劣质头几发",
    // GPU侧launchCount斜坡对齐同一下限(20起步的首批弹bsz仅40px=稀疏粗颗粒)
    float maxSizeCur = min(maxS, max(160.0, 20.0 + floor(launchCount) * 20.0));
    // 按既定意图 [≥75%上限, 上限] 采样 —
    // 20+rnd*max会让maxS=160时bsz中位仅100、25%概率<60px=暗淡稀疏劣质弹
    float bsz = maxSizeCur * (0.75 + rnd() * 0.25);
    bsz = clamp(bsz, 40.0, 350.0);
    psize = bsz;
    shapeParam = bsz;
    // 按模型变体映射 seed; 随机模型也走完整 10 种 (含满天星/盘龙/大椰树)
    float seedF = float(variant % 4u);
    if(variant == 4u) seedF = 6.0;      // 大椰树
    else if(variant == 5u) seedF = 4.0; // 满天星
    else if(variant == 7u) seedF = 5.0; // 盘龙升天
    iyv = seedF;
    ipv = 10.0 + rnd() * 20.0;
    irv = -9.82;
    vel = float3(0.0, 10.0 + min(bsz / 30.0, 7.0), 0.0);
    life = 20.0; initLife = 20.0;
    // 盘龙: 隐形引导壳, 持续螺旋上冲 (无迫击炮火星/无开爆)
    if(abs(seedF - 5.0) < 0.5){
        psize = 0.25;
        irv = -0.5;
        vel = float3(0.0, 12.0 + min(bsz / 40.0, 5.0), 0.0);
    }
}
