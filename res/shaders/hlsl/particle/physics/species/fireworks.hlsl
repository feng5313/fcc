// ============================================================================
// [cs_physics·species/fireworks.hlsl] 烟花(type13) fireworks-master完整层次: phase状态机/弹道空气阻力/壳弹升空/7种爆裂模型(盘龙/椰树/满天星…)/crackle/配额占位 — 双读撕裂防护入口
// (DX11译自 glsl/particle/physics/species/fireworks.glsl)
// 管线位置: main()体
// ============================================================================
    if(type==13u && life > 0.0 && initLife > 1e-4){
        // 双读校验: pop者96B写分6块乱序落地,
        // 槽主帧首可能读到中间态(velLife块已落=活 + extra块未落=旧值0) →
        // "extra.w=0×活"杂交体会以壳身份进入盘龙分支每帧喷子粒子=乘数雪崩。
        // 重读不一致=撕裂中间态, 跳过本帧(下帧块全落地稳定), 损失1帧更新无害。
        // GL: memoryBarrier() — D3D11同上下文UAV顺序保证, 无需barrier(规范§4)
        if(particles[idx].extra.w != p.extra.w
           || particles[idx].velLife.w != p.velLife.w
           || particles[idx].typeColor.x != p.typeColor.x) return;
        // ================================================================
        // fireworks-master: particle.js + fireworks.js (完整层次)
        // phase: 0=shell 1=flair 2=trail/mortar 3=quota-hold(隐形占「烟花个数」)
        // pitchVel=decay  rollVel=gravity  shapeParam=bombSize  yawVel=seed(0-6)
        // 壳弹 pitch=已喷爆星计数; explodeEffect 已删
        // 拖尾/crackle 走 fwAllocChild 环形覆盖 (对齐原版 ParticlePool)
        // fwSfx: 0 mortar / 1 lightBoom / 2 heavyBoom / 3 crackle
        // 「烟花个数」= 壳弹+爆花占位 (extra.z=1); 爆星/曳尾 extra.z=0 不占配额
        // ================================================================
        float phase = p.extra.w;
        int seedT = int(clamp(yawVel, 0.0, 6.0));
        float bombSize = max(shapeParam, 20.0);
        float decay = max(pitchVel, 0.0);
        float pgrav = rollVel;
        float pmass = (phase > 2.5) ? 0.02 : ((phase > 1.5) ? 0.002 : ((phase > 0.5) ? 0.001 : 0.5));

        // 配额占位: 爆开后隐形倒数, 期满 orphan 才归还名额 (避免爆花仍在空又连发新壳)
        if(phase >= 2.9){
            size = 0.0;
            vel = float3(0.0, 0.0, 0.0);
            roll = 0.0; pitch = 0.0;
        } else if(phase < 0.5) size = max(size - dt * decay * 0.25, bombSize * 0.35);
        else size = size - dt * decay;

        float Cd = 0.47, rho = 1.22, A = 3.14159265 / 10000.0;
        float Fx = (abs(vel.x) > 1e-8) ? (-0.5 * Cd * A * rho * vel.x * abs(vel.x)) : 0.0;
        float Fy = (abs(vel.y) > 1e-8) ? (-0.5 * Cd * A * rho * vel.y * abs(vel.y)) : 0.0;
        float Fz = (abs(vel.z) > 1e-8) ? (-0.5 * Cd * A * rho * vel.z * abs(vel.z)) : 0.0;
        vel.x += (Fx / max(pmass, 1e-6)) * dt;
        vel.y += (pgrav + Fy / max(pmass, 1e-6)) * dt;
        vel.z += (Fz / max(pmass, 1e-6)) * dt;
        // 升空高度: 相对可见顶 (≈±H/2), 非带 margin 的 uBoundsMax
        // bound 跨度=1.3H → 可见半高=span/2.6; 禁止再写死超大 moveScale
        float vLaunch = 10.0 + min(bombSize / 30.0, 7.0);
        float peakPhys = (vLaunch * vLaunch) / (2.0 * 9.82); // ~5..15
        float spanY = max(uBoundsMax.y - uBoundsMin.y, 100.0);
        float viewTop = spanY / 2.6 - 40.0; // ≈ H/2 - 40
        float roomUp = max(viewTop - pos.y, 40.0);
        float shellScale = clamp(roomUp / max(peakPhys, 0.5), 4.0, 12.0);
        float moveScale = (phase < 0.5) ? shellScale : 100.0;
        pos.x += vel.x * dt * moveScale;
        pos.y += vel.y * dt * moveScale;
        pos.z += vel.z * dt * moveScale;
        // 触可见顶强制回落 + 硬钳制 (留爆花余量); 仅炮弹, 爆片可略超; 盘龙不回落
        if(phase < 0.5 && seedT != 5){
            if(pos.y > viewTop - 30.0){
                pos.y = viewTop - 30.0;
                if(vel.y > 0.0) vel.y = -0.01;
            }
            pos.y = min(pos.y, viewTop);
        }

        roll = 0.0;
        // 壳弹: pitch 复用「已喷爆星数」, 升空/续喷期间禁止清零
        if(phase >= 0.5) pitch = 0.0;
        rollVel = pgrav;

        // 子粒子: 只在 freeList 真正耗尽时停; 禁人为砍数量/预算
        float trailMul = clamp(typeBounce, 0.15, 1.5);

        // 喷发逻辑只对真壳开放 — extra.z=1.0=壳弹配额标记
        // (cs_emit出生写1, orphan回收清0); 爆星/拖尾/crackle z=0。撕裂杂交体/伪壳
        // (R7双读漏网的极窄窗口)无配额标记 → 跳过全部喷发(升空拖尾/爆星/盘龙46子每帧)
        // → 沉默物理滑落至死, 乘数链彻底断绝。真壳一生 z 恒1(转配额phase3.0时喷发已完)。
        // 嵌套而非并联: phase<0.5且z≤0.5的杂交体不得落入 else if(phase<1.5) 星分支
        // (盘龙头每帧仍喷4 crackle) — 内层 else 留空=纯沉默。
        if(phase < 0.5){
            if(p.extra.z > 0.5){
            float ageSec = initLife - life;
            if(seedT == 5){
                // 盘龙升天: 无普通升空/无开爆 — 隐形壳螺旋上冲;
                // 主体/拖尾都以零速落在路径上: 头短寿命成密集体, 尾长寿命成跟随尾迹
                size = 0.25;
                float ang = time * 9.5 + seed * 0.07;
                vel.y = max(vel.y, 9.0);
                vel.x = cos(ang) * 1.35;
                vel.z = sin(ang) * 1.35;
                pos.x += cos(ang) * 5.5;
                pos.z += sin(ang) * 5.5;
                int nBody = 10 + int(clamp(trailMul, 0.2, 1.5) * 8.0);
                nBody = min(nBody, 18);
                [loop] for(int i = 0; i < 18; i++){
                    if(i >= nBody) break;
                    uint ti;
                    if(!fwAllocChild(ti)) break;
                    float hs = frac(sin((seed + float(i)*19.1 + time)*0.017)*43758.5);
                    float hs2 = frac(sin((seed + float(i)*7.3)*0.029)*24634.1);
                    float phi = ang + float(i) * 0.37 + hs * 0.9;
                    float rad = 1.2 + hs2 * 3.2;
                    float bLife = 0.18 + hs * 0.28; // 短命亮头, 贴路径
                    Particle bd;
                    bd.posSize = float4(pos.x + cos(phi)*rad, pos.y + (hs-0.5)*4.0, pos.z + sin(phi)*rad,
                                        max(bombSize * 0.22, 28.0) * (0.80 + hs * 0.45));
                    // 零速: 不向上喷, 留在壳当前位置形成主体
                    bd.velLife = float4(0.0, 0.0, 0.0, bLife);
                    bd.rotation = float4(0.0, 0.0, bLife, -0.02);
                    bd.angVel = float4(18.0 + hs * 28.0, seed + float(i)*13.0, bombSize, 5.0);
                    bd.typeColor = p.typeColor;
                    bd.extra = float4(p.extra.x, p.extra.y, 0.0, 1.0);
                    bd.extra2 = float4(0.0, 0.0, 0.0, 0.0); bd.extra3 = float4(0.0, 0.0, 0.0, 0.0); // 扩展槽清零
                    particles[ti] = bd;
                }
                // 盘龙升空 crackle (定制效果): 落在路径后方的密集火星。
                // 60% 白色 + 40% 彩色 (跟主体色), 统一 phase=2.5 (盘龙定制 crackle)
                // 跟普通末期 crackle (phase=2.6) 分开, 避免语义混淆。
                int nTrail = 14 + int(clamp(trailMul, 0.2, 1.5) * 12.0);
                nTrail = min(nTrail, 28);
                int spawnedCrackle = 0;
                [loop] for(int i = 0; i < 28; i++){
                    if(i >= nTrail) break;
                    uint ti;
                    if(!fwAllocChild(ti)) break;
                    float hs = frac(sin((seed + float(i)*23.7 + time*1.7)*0.019)*43758.5);
                    float hs2 = frac(sin((seed + float(i)*11.3)*0.031)*24634.1);
                    float hs3 = frac(sin((seed + float(i)*31.9 + time)*0.047)*19283.7);
                    float phi = ang + float(i) * 0.29 + hs * 1.1;
                    float rad = 0.6 + hs2 * 4.5;
                    float back = 2.0 + hs * 10.0;
                    float3 tp = float3(pos.x + cos(phi)*rad - vel.x * back * 0.15,
                                       pos.y - back,
                                       pos.z + sin(phi)*rad - vel.z * back * 0.15);
                    float cLife = (hs3 < 0.60) ? (0.12 + hs * 1.6) : (1.6 + hs * 2.8);
                    float cSize = (hs3 < 0.60) ? max(hs2 * 70.0, 4.0)
                                               : max(bombSize * 0.10, 12.0) * (0.55 + hs * 0.70);
                    float decay = (hs3 < 0.60) ? max(hs * 50.0, 1.0) : (12.0 + hs * 22.0);
                    Particle cr;
                    cr.posSize = float4(tp, cSize);
                    cr.velLife = float4(1.0-hs*2.0, 1.0-hs2*2.0, 1.0-hs3*2.0, cLife);
                    cr.rotation = float4(0.0, 0.0, cLife, -0.2);
                    cr.angVel = float4(decay, seed + float(i)*17.0 + hs * 80.0, bombSize, 5.0);
                    // 60% 白色 (盘龙招牌亮闪) / 40% 彩色 (跟主体色)
                    cr.typeColor = (hs3 < 0.60) ? float4(13.0, p.typeColor.y, 0.01, 0.97)
                                                : p.typeColor;
                    cr.extra = float4(max(p.extra.x, 0.95), p.extra.y, 0.0, 2.5); // 盘龙定制 crackle
                    cr.extra2 = float4(0.0, 0.0, 0.0, 0.0); cr.extra3 = float4(0.0, 0.0, 0.0, 0.0); // 扩展槽清零
                    particles[ti] = cr;
                    spawnedCrackle++;
                }
                if(spawnedCrackle > 0 && frac(sin((seed+floor(time*8.0))*0.091)*43758.5) < 0.35)
                    InterlockedAdd(counters[0].fwSfx[3], 1u);
                if((pos.y >= viewTop - 35.0 && ageSec > 0.20) || ageSec > 4.5){
                    // 盘龙结束: 占配额至尾迹消散
                    life = 3.5; initLife = 3.5; size = 0.0; vel = float3(0.0, 0.0, 0.0);
                    p.extra.w = 3.0; phase = 3.0;
                }
            } else {
                {
                    float maxN = 1.0;
                    float tvx = 0.0, tvz = 0.0;
                    float tick = floor(time * 60.0);
                    if(seedT == 1) maxN = frac(sin((seed+tick)*0.017)*43758.5) * 14.0 * trailMul;
                    else if(seedT == 2){
                        pos.x += cos(6.2831853 * time) * frac(sin(seed*0.019)*43758.5) * 3.0;
                        pos.z += sin(6.2831853 * time) * frac(sin(seed*0.023)*43758.5) * 3.0;
                        maxN = 1.0 * trailMul;
                    } else if(seedT == 3){
                        float hs = frac(sin((seed+floor(time*30.0))*0.029)*24634.1);
                        size = (hs > 0.5) ? max(size, 150.0) : max(size * 0.5, 10.0);
                        maxN = frac(sin((seed+tick)*0.031)*19283.7) * 8.0 * trailMul;
                        tvx = 2.0 - frac(sin(seed*0.031)*19283.7) * 4.0;
                        tvz = 2.0 - frac(sin(seed*0.037)*15247.3) * 4.0;
                    } else if(seedT == 4){
                        maxN = 0.0; // 满天星升空无拖尾
                    } else if(seedT == 6){
                        maxN = 0.0; // 大椰树: 下方单独喷主体色普通拖尾
                    } else {
                        maxN = max(1.0, trailMul);
                    }
                    int nSpawn = int(clamp(maxN, 0.0, 14.0));
                    [loop] for(int i = 0; i < 14; i++){
                        if(i >= nSpawn) break;
                        uint ti;
                        if(!fwAllocChild(ti)) break;
                        float hs = frac(sin((seed + float(i)*19.1 + time)*0.017)*43758.5);
                        float tLife = max(hs * 1.8, 0.06);
                        Particle tr;
                        tr.posSize = float4(pos, 28.0 + hs * 42.0);
                        tr.velLife = float4(tvx, 0.0, tvz, tLife);
                        tr.rotation = float4(0.0, 0.0, tLife, -0.2);
                        tr.angVel = float4(10.0 + hs * 14.0, seed + hs * 80.0, bombSize, float(seedT));
                        tr.typeColor = float4(13.0, p.typeColor.y, 0.01, 0.97);
                        tr.extra = float4(p.extra.x, p.extra.y, 0.0, 2.0);
                        tr.extra2 = float4(0.0, 0.0, 0.0, 0.0); tr.extra3 = float4(0.0, 0.0, 0.0, 0.0); // 扩展槽清零
                        particles[ti] = tr;
                    }
                    // 大椰树升空: 大量跟随主体色的普通拖尾 (非 crackle)
                    if(seedT == 6){
                        int nTr = 10 + int(clamp(trailMul, 0.2, 1.5) * 12.0);
                        nTr = min(nTr, 24);
                        [loop] for(int i = 0; i < 24; i++){
                            if(i >= nTr) break;
                            uint ti;
                            if(!fwAllocChild(ti)) break;
                            float hs = frac(sin((seed + float(i)*21.3 + time)*0.023)*43758.5);
                            float hs2 = frac(sin((seed + float(i)*9.7)*0.037)*24634.1);
                            float tLife = 0.55 + hs * 1.8;
                            Particle tr;
                            tr.posSize = float4(pos.x + (hs-0.5)*4.0, pos.y - hs * 3.0, pos.z + (hs2-0.5)*4.0,
                                                max(bombSize * 0.14, 22.0) * (0.65 + hs * 0.65));
                            tr.velLife = float4(0.0, 0.0, 0.0, tLife);
                            tr.rotation = float4(0.0, 0.0, tLife, -0.05);
                            tr.angVel = float4(8.0 + hs * 12.0, seed + float(i)*29.0, bombSize, 6.0);
                            tr.typeColor = p.typeColor;
                            tr.extra = float4(max(p.extra.x, 0.90), p.extra.y, 0.0, 2.0);
                            tr.extra2 = float4(0.0, 0.0, 0.0, 0.0); tr.extra3 = float4(0.0, 0.0, 0.0, 0.0); // 扩展槽清零
                            particles[ti] = tr;
                        }
                    }
                }
                // 过顶即爆 — 原版 action; 池不足跨帧续喷, 喷完立刻 Reset
                bool peaked = (vel.y <= 0.0 && ageSec > 0.35)
                           || (ageSec > 3.5)
                           || (pos.y >= viewTop - 50.0 && ageSec > 0.20);
                if(peaked){
                    if(vel.y > 0.0) vel.y = 0.0;
                    vel.x *= 0.5; vel.z *= 0.5;

                    int already = int(max(pitch, 0.0));
                    int nFlair = int(clamp(bombSize, 40.0, 350.0));
                    if(seedT == 4) nFlair = int(clamp(bombSize * 1.55, 80.0, 350.0));
                    else if(seedT == 6) nFlair = int(clamp(bombSize * 1.15, 90.0, 320.0));
                    int spawned = 0;

                    if(already == 0){
                        if(bombSize > 200.0) InterlockedAdd(counters[0].fwSfx[2], 1u);
                        else InterlockedAdd(counters[0].fwSfx[1], 1u);
                    }

                    float grav = -0.1 - frac(sin(seed*0.053)*43758.5) * 2.0;
                    // 主体爆星寿命相对旧值×0.5, 再乘 UI「大小」系数 (不影响 crackle)
                    float maxLife = 1.0 + frac(sin(seed*0.059)*24634.1) * 6.0;
                    float speed = 2.0 + frac(sin(seed*0.061)*19283.7) * 2.0;
                    // 满天星: 爆炸初速×2 → crackle 覆盖约×2
                    if(seedT == 4) speed *= 1.25 * 2.0;
                    else if(seedT == 6){
                        speed *= 1.35;
                        // 更强重力 → 盘状射出后下垂成椰冠伞形
                        grav = -1.2 - frac(sin(seed*0.053)*43758.5) * 2.2;
                        maxLife = 1.4 + frac(sin(seed*0.059)*24634.1) * 4.5;
                    }
                    float starLifeMul = 0.5 * fwStarLifeScale;
                    // 盘旋喷泉/橙盘旋(seed2)、大椰树(seed6): 主体寿命×1.3
                    if(seedT == 2 || seedT == 6) starLifeMul *= 1.3;
                    float offset = 2.0 / max(bombSize, 1.0);
                    float inc = 3.14159265 * (3.0 - sqrt(5.0));
                    [loop] for(int i = 0; i < 350; i++){
                        int idxF = already + i;
                        if(idxF >= nFlair) break;
                        uint ti;
                        // 必须 fwAllocStar(爆星专用): freeList 耗尽时抢拖尾槽不受
                        // 水位门限制 — 爆星必须瞬间齐全, 水位门截流会造成转圈喷发
                        if(!fwAllocStar(ti)) break;
                        float fi = float(idxF);
                        float vx, vy, vz;
                        if(seedT == 1){
                            vy = abs(((fi * offset) - 1.0) + (offset * 0.5));
                            float rr = sqrt(max(1.0 - vy * vy, 0.0));
                            float phi = glslMod(fi + 1.0, float(nFlair)) * inc;
                            vx = cos(phi) * rr * speed; vz = sin(phi) * rr * speed; vy *= speed;
                        } else if(seedT == 2){
                            float hs = frac(sin((seed + fi)*0.029)*24634.1);
                            vy = 1.0 + hs * 2.0;
                            vx = sin(fi * 6.2831853 * speed) * (2.0 - frac(hs*3.0)*4.0);
                            vz = sin(fi * 6.2831853 * speed) * (2.0 - frac(hs*5.0)*4.0);
                        } else if(seedT == 4){
                            float hs = frac(sin((seed + fi)*0.029)*24634.1);
                            float hs2 = frac(sin((seed + fi)*0.041)*19283.7);
                            float hs3 = frac(sin((seed + fi)*0.053)*15247.3);
                            vy = ((fi * offset) - 1.0) + (offset * 0.5);
                            float rr = sqrt(max(1.0 - vy * vy, 0.0));
                            float phi = glslMod(fi + 1.0, float(nFlair)) * inc;
                            vx = cos(phi) * rr * speed; vz = sin(phi) * rr * speed; vy *= speed;
                            vx += (hs - 0.5) * speed * 1.4;
                            vy += (hs2 - 0.5) * speed * 1.0;
                            vz += (hs3 - 0.5) * speed * 1.4;
                        } else if(seedT == 6){
                            // 盘状伞形: 近水平径向环 + 轻微仰角; 初速度×0.5
                            float hs = frac(sin((seed + fi)*0.029)*24634.1);
                            float hs2 = frac(sin((seed + fi)*0.041)*19283.7);
                            float phi = fi * 6.2831853 / max(float(nFlair), 1.0) + hs * 0.15;
                            float elev = 0.18 + hs * 0.32;
                            float spd = speed * (1.05 + hs2 * 0.55) * 0.5;
                            float ch = cos(elev), sh = sin(elev);
                            vx = cos(phi) * ch * spd;
                            vz = sin(phi) * ch * spd;
                            vy = sh * spd * (0.85 + hs2 * 0.35);
                        } else {
                            vy = ((fi * offset) - 1.0) + (offset * 0.5);
                            float rr = sqrt(max(1.0 - vy * vy, 0.0));
                            float phi = glslMod(fi + 1.0, float(nFlair)) * inc;
                            vx = cos(phi) * rr * speed; vz = sin(phi) * rr * speed; vy *= speed;
                        }
                        float hl = frac(sin((seed + fi * 13.7)*0.031)*19283.7);
                        float fLife = (0.5 + hl * maxLife) * starLifeMul;
                        if(seedT == 4) fLife = (0.55 + hl * 0.85) * starLifeMul;
                        else if(seedT == 6) fLife = (0.9 + hl * maxLife) * 0.5 * starLifeMul; // 椰树原已×0.5
                        float fSize = bombSize;
                        if(seedT == 4) fSize = 0.25;
                        else if(seedT == 6) fSize = max(bombSize * 0.75, 36.0);
                        Particle fl;
                        fl.posSize = float4(pos, fSize);
                        fl.velLife = float4(vx, vy, vz, fLife);
                        fl.rotation = float4(0.0, 0.0, fLife, grav);
                        fl.angVel = float4(max(hl * 100.0, 1.0), seed + fi * 17.0, bombSize, float(seedT));
                        fl.typeColor = p.typeColor;
                        fl.extra = float4(p.extra.x, p.extra.y, 0.0, 1.0);
                        fl.extra2 = float4(0.0, 0.0, 0.0, 0.0); fl.extra3 = float4(0.0, 0.0, 0.0, 0.0); // 扩展槽清零
                        particles[ti] = fl;
                        spawned++;
                    }

                    int total = already + spawned;
                    pitch = float(total);
                    if(total >= nFlair || ageSec > 10.0){
                        // 喷完爆星后不立刻归还配额: 隐形占位至爆花大致消散
                        float hold = clamp(maxLife * 0.85 * starLifeMul, 0.05, 3.25);
                        life = hold; initLife = hold; size = 0.0; vel = float3(0.0, 0.0, 0.0);
                        p.extra.w = 3.0; phase = 3.0;
                    } else {
                        // 跨帧续喷直至爆星齐全 (池紧时靠 fwAllocChild 抢拖尾)
                        life = max(life, 1.0);
                        size = max(size, bombSize * 0.35);
                        vel = float3(0.0, 0.0, 0.0);
                    }
                }
            }
            } // 真壳配额门闭合 — phase<0.5且z≤0.5杂交体纯沉默
        } else if(phase < 1.5){
            if(seedT == 5){
                // 盘龙主体头: 贴路径零速亮点; 再落长尾迹跟随, 到顶消失
                size = max(size, 22.0);
                vel = float3(0.0, 0.0, 0.0);
                if(pos.y >= viewTop - 40.0){ life = 0.0; size = 0.0; }
                else {
                    // 盘龙主体头部 crackle (定制效果): 60% 白色 + 40% 彩色, 统一 phase=2.5
                    int nWake = 2 + int(clamp(trailMul, 0.2, 1.5) * 2.0);
                    nWake = min(nWake, 4);
                    [loop] for(int w = 0; w < 4; w++){
                        if(w >= nWake) break;
                        uint ti;
                        if(!fwAllocChild(ti)) break;
                        float hs = frac(sin((seed + float(w)*9.1 + time)*0.021)*43758.5);
                        float hs2 = frac(sin((seed + float(w)*17.3)*0.037)*24634.1);
                        float3 tp = float3(pos.x + (hs-0.5)*3.0, pos.y - hs * 2.5, pos.z + (frac(hs*7.0)-0.5)*3.0);
                        float cLife = (hs2 < 0.60) ? (0.10 + hs * 1.4) : (1.4 + hs * 2.6);
                        float cSize = (hs2 < 0.60) ? max(hs * 60.0, 4.0)
                                                   : max(size * 0.45, 10.0) * (0.50 + hs * 0.55);
                        float decay = (hs2 < 0.60) ? max(hs * 45.0, 1.0) : (10.0 + hs * 20.0);
                        Particle cr;
                        cr.posSize = float4(tp, cSize);
                        cr.velLife = float4(1.0-hs*2.0, 1.0-hs2*2.0, 1.0-frac(hs*5.0)*2.0, cLife);
                        cr.rotation = float4(0.0, 0.0, cLife, -0.2);
                        cr.angVel = float4(decay, seed + float(w)*19.0, bombSize, 5.0);
                        cr.typeColor = (hs2 < 0.60) ? float4(13.0, p.typeColor.y, 0.01, 0.97)
                                                    : p.typeColor;
                        cr.extra = float4(max(p.extra.x, 0.95), p.extra.y, 0.0, 2.5); // 盘龙定制 crackle
                        cr.extra2 = float4(0.0, 0.0, 0.0, 0.0); cr.extra3 = float4(0.0, 0.0, 0.0, 0.0); // 扩展槽清零
                        particles[ti] = cr;
                    }
                }
            } else if(seedT == 4){
                size = 0.25; // 满天星: 锁定隐形, 禁 decay 误杀
            } else if(seedT == 1){
                float hs = frac(sin((seed + floor(time*20.0))*0.019)*43758.5);
                size = (hs > 0.5) ? 250.0 : 10.0;
            } else if(seedT == 2 && vel.y < 0.0){
                pos.x += cos(6.2831853 * time) * frac(sin(seed*0.013)*43758.5) * 3.0;
                pos.z += sin(6.2831853 * time) * frac(sin(seed*0.017)*43758.5) * 3.0;
            } else if(seedT == 3){
                float hs = frac(sin((seed + floor(time*15.0))*0.023)*24634.1);
                size = (hs > 0.5) ? 150.0 : 10.0;
            }
            // crackle: 严格对齐原版 fireworks.js 末期随机触发
            //   原版: if(size>250 && particle.life<1.0) if(Math.random()<0.05) {...Reset();}
            //   原版 maxLife=1+rand*6≈1~7s (平均 4s), life<1.0 等价于「最后 ~25% 寿命」。
            //   fcc 短寿命下照搬 1.0 会让粒子出生即在末期 → 改用相对末期 life<initLife*0.25,
            //   即主粒子飞完 75% 寿命后才进入 5%/帧 触发窗口。盘龙 (seedT==5) 无原版对应。
            //   用 phase==1.0 作为「未触发」锁存: 触发后置 1.1, 防止同一主粒子重复爆发。
            //   注意 starLifeMul=0.5 把视觉寿命砍半, 故末期阈值用绝对值 0.5s
            //   (等价于原版 life<1.0 在原版 2× 寿命下的「真正临死前」)。
            //   但需保证已飞过至少 50% 寿命 (initLife*0.5), 否则短寿命粒子一出生即触发。
            bool doCrackle = false;
            const float kCrackleLifeThr = 0.5;
            float ageRatio = (initLife > 1e-4) ? (1.0 - life / initLife) : 1.0;
            // ageRatio>0.8: 不论寿命长短, 必须飞过 80% 寿命才进末期窗口
            // phase==1.0 锁存: 触发后置 1.1, 防止同一主粒子重复爆发
            // 对齐原版: 每粒子每帧独立 5% 概率
            // 满天星(seedT=4)爆星隐形(size=0.25),
            // crackle是其唯一视觉 — bsz均匀抽取[20,上限]仅~30%超250 → 70%整壳全空炮,
            // 故豁免250门(其余种类保持原版fireworks.js size>250对齐)
            if(seedT != 5 && (bombSize > 250.0 || seedT == 4) && life < kCrackleLifeThr && ageRatio > 0.8 && abs(phase - 1.0) < 0.05){
                float r = frac(sin(dot(float2(float(idx), time), float2(12.9898, 78.233))) * 43758.5453);
                if(r < 0.05){ doCrackle = true; phase = 1.1; p.extra.w = 1.1; }
            }
            if(doCrackle){
                // 单星数量: 对齐原版 10+rand*150 (上限 160)
                int nCr = 10 + int(frac(sin(seed*0.083)*43758.5) * 150.0);
                nCr = min(nCr, 160);
                int spawnedCr = 0;
                [loop] for(int c = 0; c < 160; c++){
                    if(c >= nCr) break;
                    uint ti;
                    if(!fwAllocChild(ti)) break;
                    float hc = frac(sin((seed + float(c)*7.1 + time)*0.027)*24634.1);
                    float hc2 = frac(sin((seed + float(c)*13.3)*0.041)*19283.7);
                    float hc3 = frac(sin((seed + float(c)*19.7)*0.053)*15247.3);
                    float hc4 = frac(sin((seed + float(c)*23.9)*0.067)*31415.9);
                    float cLife = 0.1 + hc * 2.0;
                    float cSize = hc2 * 80.0;             // 对齐原版: 无下限, 多数粒子很小很暗
                    float cDecay = hc3 * 50.0;            // 对齐原版: 可为 0 (粒子靠 life 终结)
                    Particle cr;
                    cr.posSize = float4(pos, cSize);
                    cr.velLife = float4(1.0-hc*2.0, 1.0-hc2*2.0, 1.0-hc3*2.0, cLife);
                    cr.rotation = float4(0.0, 0.0, cLife, -0.2);
                    cr.angVel = float4(cDecay, seed + float(c)*31.0, bombSize, float(seedT));
                    if(seedT == 6){
                        // 大椰树: 与蓝球同尺寸/速度, 仅改橙色
                        float oHue = 22.0 + hc4 * 16.0;
                        cr.typeColor = float4(13.0, p.typeColor.y, floor(oHue) + 0.99, 0.50);
                    } else if(seedT == 4){
                        // 满天星: 一半主体色(默认黄/可自定义), 一半白
                        if(hc4 > 0.5) cr.typeColor = p.typeColor;
                        else cr.typeColor = float4(13.0, p.typeColor.y, 0.01, 0.97);
                    } else if(seedT == 3){
                        cr.typeColor = p.typeColor;
                    } else if(seedT == 2 && hc4 > 0.5){
                        cr.typeColor = p.typeColor;
                    } else {
                        cr.typeColor = float4(13.0, p.typeColor.y, 0.01, 0.97);
                    }
                    cr.extra = float4(max(p.extra.x, 0.95), p.extra.y, 0.0, 2.6);
                    cr.extra2 = float4(0.0, 0.0, 0.0, 0.0); cr.extra3 = float4(0.0, 0.0, 0.0, 0.0); // 扩展槽清零
                    particles[ti] = cr;
                    spawnedCr++;
                }
                if(spawnedCr > 0){
                    if(seedT == 2) InterlockedAdd(counters[0].fwSfx[1], 1u);
                    else if(seedT == 3) InterlockedAdd(counters[0].fwSfx[2], 1u);
                    else InterlockedAdd(counters[0].fwSfx[3], 1u);
                    life = 0.0; size = 0.0;
                }
            }
            // flair 拖尾: 仅普通尾迹; 大椰树跟主体色; 满天星/盘龙无; 其它白点
            if(seedT != 4 && seedT != 5 && life > 0.0){
                int nTr = (seedT == 6) ? (2 + int(clamp(trailMul, 0.2, 1.5) * 2.0)) : 1;
                nTr = min(nTr, 4);
                [loop] for(int t = 0; t < 4; t++){
                    if(t >= nTr) break;
                    uint ti;
                    if(!fwAllocChild(ti)) break;
                    float hs = frac(sin((seed + time * 7.0 + float(t)*13.0)*0.017)*43758.5);
                    float tLife = max(hs * 2.5, 0.08);
                    if(seedT == 6) tLife = 0.9 + hs * 2.2;
                    Particle tr;
                    tr.posSize = float4(pos, 36.0 + hs * 52.0);
                    tr.velLife = float4(0.0, 0.0, 0.0, tLife);
                    tr.rotation = float4(0.0, 0.0, tLife, -0.2);
                    tr.angVel = float4(10.0 + hs * 14.0, seed + hs * 100.0, bombSize, float(seedT));
                    // 拖尾配色: 多分支 (勿简化为单一主体色)
                    //   大椰树 / 部分爆球 → 主体色; 其它 → 白色 (与 crackle 同色但不走 crackle 渲染路径)
                    if(seedT == 6 || (seedT == 3 && hs > 0.5)) tr.typeColor = p.typeColor;
                    else tr.typeColor = float4(13.0, p.typeColor.y, 0.01, 0.97);
                    tr.extra = float4(max(p.extra.x, 0.85), p.extra.y, 0.0, 2.0);
                    tr.extra2 = float4(0.0, 0.0, 0.0, 0.0); tr.extra3 = float4(0.0, 0.0, 0.0, 0.0); // 扩展槽清零
                    particles[ti] = tr;
                }
            }
        }

        // hold(phase≥3) 允许 size=0 继续占配额; 其它零尺寸/零寿命才灭
        if(p.extra.w < 2.9 && (life <= 0.0 || size <= 0.0)){ life = 0.0; size = 0.0; }
    }
