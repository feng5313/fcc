// [cs_emit|switch] Bird 飞鸟 (pt5) — 3D飞行(真纵深/俯仰)+翅膀扇动(VS驱动)+鸟群编队(CS物理驱动)
if(pt==5u){
    shapeParam = float(min(variant, 9u)); // 记录鸟种索引(0..9)供VS/FS/CS使用
    irv = 0.0;  // rotation.w复用为yaw方向EMA sin分量状态, 初始0 (同鱼)
    ipv = 0.0;  // angVel.x复用为yaw方向EMA cos分量, 初始0
    // 横穿种(#10592): 大雁3/白鹤4/火烈鸟9 全图模式默认川流横穿
    // (椋鸟7不横穿#2327 — murmuration涌现鸟浪; 同群≥4只即从群背缘出生
    // (#10927/#10931直接成群无孤鸟), 仅最初几只走发射盒; 满群后无常规新生)
    // 批方向hash(批周期32~48s+发射器seed): 同批同向, 前进出口销毁,
    // 新批反向图外缘随机重生(往返川流); 出生=起点侧盒外带(40~120px随机,
    // 物理域上半部#2336), 初速朝图内水平主导; extra.w=方向±1(0=非横穿; 鸟域空闲
    // 槽 — 鱼swimPhase/水花相位与鸟互斥, CS物理鸟块读extra.w定航向)
    {
        int bsv5 = int(min(variant, 9u));
        int emitMode5 = int(e.extraParams.x + 0.5);
        if(emitMode5 == 0 && (bsv5 == 3 || bsv5 == 4 || bsv5 == 9)){
            // (#2336 发射时机18~28s加快; 出生带60~260→40~120px缩小=快速成阵)
            float batchPer5 = 18.0 + frac(float(em) * 0.371) * 10.0;
            float batchNo5 = floor(uElapsedTime / batchPer5);
            float dirX5 = (frac(sin(batchNo5 * 12.9898 + float(em) * 78.233)
                                * 43758.5453) > 0.5) ? 1.0 : -1.0;
            float boxHalfX5 = abs(e.sizeDir.x) * 0.5;
            pos.x = e.posShape.x - dirX5 * (boxHalfX5 + 40.0 + rnd() * 80.0);
            // #2336 出生点=图片上半部(域=图片内容域uEmitImgBounds, 非物理域):
            // y带[中心+5%..中心+31%]全高(走廊底之上+顶部裕量); zw≤1=不可用盒采样
            if(uEmitImgBounds.w > 1.0){
                float yLo5 = uEmitImgBounds.y + uEmitImgBounds.w * 0.10;
                float yHi5 = uEmitImgBounds.y + uEmitImgBounds.w * 0.62;
                pos.y = lerp(yLo5, yHi5, rnd());
            }
            dir = normalize(float3(dirX5, (rnd() - 0.5) * 0.18,
                                   (rnd() - 0.5) * 0.25));
            sp = max(sp, 40.0);
            birdCross5 = dirX5;
        } else if(bsv5 == 7 && emitMode5 != 3){
            // 椋鸟出生(#10927/#10931/#10933): 只要全球(跨发射器)已有≥4只椋鸟,
            // 新鸟一律从鸟群背面边缘附近出生(扫描全部椋鸟活鸟→质心/群航向/
            // 群半径→背缘散布+随群初速) — 直接成群无集结期无孤鸟; 仅最初几只
            // (无群可依)紧凑簇生在发射器中心。
            float3 cR7 = float3(0.0, 0.0, 0.0);
            float3 vR7 = float3(0.0, 0.0, 0.0);
            int nR7 = 0;
            // 背面出生锚点采样(风主钦定: 紧贴群背面成群出生, 不突兀)
            float3 ancP7[4] = { float3(0,0,0), float3(0,0,0), float3(0,0,0), float3(0,0,0) };
            float3 ancV7[4] = { float3(0,0,0), float3(0,0,0), float3(0,0,0), float3(0,0,0) };
            int nAn7 = 0;
            int spanR7 = uPhysRange;
            if(spanR7 > 4096) spanR7 = 4096;
            // 同种过滤: typeColor.y=全局图集槽位(texIdx, 椋鸟变体7→52+7=59),
            // 非变体号! 硬编码7.0永不匹配=背缘出生失效(v7修复)
            [loop] for(int k7 = 0; k7 < spanR7; k7++){
                Particle q7 = particles[k7];
                if(q7.velLife.w <= 0.0) continue;
                if(uint(q7.typeColor.x) != 5u) continue;
                if(abs(q7.typeColor.y - texIdx) > 0.5) continue;
                cR7 += q7.posSize.xyz;
                vR7 += q7.velLife.xyz;
                nR7++;
                if(nAn7 < 4 && rnd() < 0.12){
                    ancP7[nAn7] = q7.posSize.xyz;
                    ancV7[nAn7] = q7.velLife.xyz;
                    nAn7++;
                }
            }
            if(nR7 >= 4){
                float3 cen7 = cR7 / float(nR7);
                float3 fwd7 = vR7 / float(nR7);
                float fw7 = length(fwd7);
                fwd7 = (fw7 > 1.0) ? fwd7 / fw7
                     : normalize(float3(dir.x, 0.0, dir.z) + float3(1e-4, 0.0, 0.0));
            float rMx7 = 0.0;
            [loop] for(int k8 = 0; k8 < spanR7; k8++){
                Particle q8 = particles[k8];
                if(q8.velLife.w <= 0.0) continue;
                if(uint(q8.typeColor.x) != 5u) continue;
                if(abs(q8.typeColor.y - texIdx) > 0.5) continue;
                rMx7 = max(rMx7, distance(q8.posSize.xyz, cen7));
            }
                float3 sd7 = normalize(cross(float3(0.0, 1.0, 0.0), fwd7) + float3(1e-4, 0.0, 0.0));
                float3 up7 = cross(fwd7, sd7);
                // v10b: 散布半径下限60px — 塌缩群(实际rMx≈40)出生散布也±36px,
                // 破"群扁→出生扁→更扁"的y薄片自锁
                float rSp7 = max(rMx7, 60.0);
                if(nAn7 > 0){
                    // 背面锚点出生(风主钦定#10927重申): 采样板中取航向投影最靠后的
                    // (背面最背), 紧贴其正后方→立即被邻居包围成群, 无空域突兀冒出
                    int iA7 = 0;
                    float bestA7 = 1e9f;
                    [unroll] for(int j7a = 0; j7a < 4; j7a++){
                        if(j7a >= nAn7) break;
                        float dA7 = dot(ancP7[j7a] - cen7, fwd7);
                        if(dA7 < bestA7){ bestA7 = dA7; iA7 = j7a; }
                    }
                    pos = ancP7[iA7] - fwd7 * (24.0 + rnd() * 56.0)
                        + float3((rnd() - 0.5) * 44.0, (rnd() - 0.5) * 44.0,
                                 (rnd() - 0.5) * 44.0);
                    dir = fwd7;
                    sp = max(sp, fw7);
                } else {
                    pos = cen7 - fwd7 * rSp7 * 0.9
                        + sd7 * ((rnd() - 0.5) * rSp7 * 0.6)
                        + up7 * ((rnd() - 0.5) * rSp7 * 0.6)
                        + float3(0.0, 0.0, (rnd() - 0.5) * 60.0);  // v10h z散布破深度塌扁
                    dir = fwd7;
                    sp = max(sp, fw7);
                }
            } else {
                // 无群可依(最初几只): 种子簇生发射器中心 — v18d散布±160px:
                // 旧±40px盒=27格×4槽≈百只上限, 且冷启动uPhysRange小→扫描窗
                // 看不到≥4同类→困死种子分支="打开图片只发几十只, 开特效面板
                // (csRange升档)才放量"根因(风主报bug)。宽散布=出生即有容量,
                // 头鸟/对齐链自然收拢成群。
                pos = e.posShape.xyz + float3((rnd() - 0.5) * 320.0,
                                              (rnd() - 0.5) * 320.0,
                                              (rnd() - 0.5) * 240.0);
                float dirX7 = (frac(sin(float(em) * 91.7) * 43758.5453)
                               > 0.5) ? 1.0 : -1.0;
                dir = normalize(float3(dirX7, (rnd() - 0.5) * 0.2,
                                       (rnd() - 0.5) * 0.3));
            }
            // v18g出生点逐环搜索(风主钦定: 26万格不能只试4个): 锚点格满→按
            // 切比雪夫距离逐环外扩(r=0..6, 累计2197格≈±144px)直到occ<4;
            // 群均值1.1/格时r≤1即命中, 密核最坏r=6也必中。格内随机落点。
            {
                float3 orgB7 = uBirdGridEmOrg.xyz;
                float stpB7 = max(uBirdGridEmOrg.w, 1.0);
                int3 dB7 = int3(uBirdGridEm.xyz);
                int3 c0B7 = int3(floor((pos - orgB7) / stpB7));
                bool bornOk7 = false;
                [loop] for(int r7g = 0; r7g <= 6 && !bornOk7; r7g++){
                    [loop] for(int dz7b = -r7g; dz7b <= r7g && !bornOk7; dz7b++){
                    [loop] for(int dy7b = -r7g; dy7b <= r7g && !bornOk7; dy7b++){
                    [loop] for(int dx7b = -r7g; dx7b <= r7g && !bornOk7; dx7b++){
                        if(max(max(abs(dx7b), abs(dy7b)), abs(dz7b)) != r7g)
                            continue;                          // 只扫当前环
                        int3 cB7 = c0B7 + int3(dx7b, dy7b, dz7b);
                        if(cB7.x < 0 || cB7.y < 0 || cB7.z < 0
                           || cB7.x >= dB7.x || cB7.y >= dB7.y || cB7.z >= dB7.z)
                            continue;
                        uint cellB7 = uint(cB7.x) + uint(dB7.x)
                                    * (uint(cB7.y) + uint(dB7.y) * uint(cB7.z));
                        uint baseB7 = uint(uBirdGridEm.w) + cellB7 * 4u;
                        uint occB7 = 0u;
                        [unroll] for(uint sB7 = 0u; sB7 < 4u; sB7++)
                            if(bioBuf[baseB7 + sB7] != 0u) occB7++;
                        if(occB7 < 4u){
                            pos = orgB7 + (float3(cB7)
                                + float3(0.2 + 0.6 * rnd(), 0.2 + 0.6 * rnd(),
                                         0.2 + 0.6 * rnd())) * stpB7;
                            bornOk7 = true;
                        }
                    }}}
                }
                if(!bornOk7){
                    // ±144px全满(极端密核): 归还配额本帧不出生
                    if(emMax > 0u)
                        InterlockedAdd(counters[0].emitterAlive[em],
                                       0xFFFFFFFFu);
                    return;
                }
            }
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
