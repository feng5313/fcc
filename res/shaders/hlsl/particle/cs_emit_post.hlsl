// ============================================================================
// [cs_emit_post.hlsl] 发射CS公共尾段 (#2597 cs_emit拆分§3.1)
// = 原 cs_emit.hlsl L901-1128 原样(pt8钳/isVolType块/无限寿命/装配写回/
// 烟花色/fwKindAlive/fwSfx迫击炮), 类型块按宿主宏门裁剪:
//   pt8钳=SNOW / isVolType体=GEN|FIRE(条件在mid已按宿主折叠, 非此二单元
//   恒false走else) / 烟花色+烟花尾=FW。
// 鱼spawn预检片段(type/cs_emit_fishspawn.hlsl)的include点在宿主文件中
// 本文件之前(与原cs_emit.hlsl L900位置对应)。
// ============================================================================
#if defined(EMIT_U_SNOW)
    if(pt==8u){
        // 雪雹: 分家族尺寸在case8内完成 — 上限160对齐UI大小滑条, 尊重sizeOverride
        // 大小滑条最小值0全类型 — 下限0 (0=不可见合法值)
        psize = clamp(psize, 0.0, 160.0);
        // 寿命分化 — 雪flake=面板寿命(默认10s, 漫天飘舞);
        // 冰雹/陨石(hv4-9)坠落很快出画钳短防堆积 — #10150雹(hv4-5)放宽5.5s:
        // 反推出生在视野上方+坠速600px/s, 落底部水线需~4.2s, 短钳会半路消亡
        if(variant >= 6u) life = min(life, 2.8);
        else if(variant >= 4u) life = min(life, 5.5);
    }
#endif
    if(isVolType){
#if defined(EMIT_U_GEN) || defined(EMIT_U_FIRE)
        vel.z = clamp(vel.z + (rnd()-0.5)*sp*0.04, -18.0, 18.0);
        if(pt==7u) psize = clamp(psize, 4.0, 16.0);
        else if(pt==10u) psize = clamp(psize, 0.0, 220.0); // 大小滑条0~160, 下限0 (大小0=极小火舌)
        else if(pt==11u || pt==12u){
            // 语义: paramSize = 云絮团块半宽(像素)
            // (#12902①)云烟统一发射式: 随机30%~100%体量(per-particle多样性
            // 出生定型; 旧云组psize=D恒定+VS/splat端uTypeVfx[12].w重算覆盖
            // =滑条size失效+vfxD归一化域崩塌双重根因, 重算已全删)
            // 云组CS物理微胀(0.025)保悬浮团形态; 烟组CS按年龄扩散生长1.35×
            float D=max(e.lifeParams.z, 0.0);
            if(pt==11u){
                psize=D;
                psize=clamp(psize, 0.0, 1500.0);
            } else {
                psize = lerp(D*0.30, D, rnd());
                psize = clamp(psize, 4.0, 1500.0);
            }
         }
         else if(pt==14u) psize = clamp(psize, 36.0, 88.0);
        else if(pt==15u) psize = clamp(psize, 42.0, 100.0);
        else if(pt==8u) psize = clamp(psize, 5.0, 30.0);
        // 鱼缸: fbx鱼按物种编码size(13~58), 可见全长=psize×sizeMul×0.43×sS
        // (sizeMul=fsv钳档5.26~6.38); 上限300容纳大鱼种
        // 大小滑条下限0全类型 (0=不可见合法值)
         else if(pt==6u) psize = clamp(psize, 0.0, 300.0);
         // 流光: 光影(sv0)=点光, 光照半径需要大画布 — 上限400(UI滑条同源);
         // 其余变体保持36(发光点形态)
         else if(pt==4u) psize = (variant==0u) ? clamp(psize, 0.0, 400.0)
                                               : clamp(psize, 0.0, 36.0);
         else psize = clamp(psize, 0.0, 36.0);
        // 火焰寿命 — 滑条顶格(>=29.9)→无限寿命(1e5秒≈27.7h, float32下 life-=dt 正常),
        // 随发射器销毁/隐藏消亡 (CPU置uKillFire单帧脉冲, 物理CS对type=10置life=0);
        // 寿命0.3~30全范围有效(无1.8硬钳)
        if(pt==10u){
            if(life >= 29.9) life = 100000.0;
            else life = clamp(life, 0.3, 30.0);
        }
        if(pt==11u || pt==12u) life = clamp(life, 2.0, 30.0); // 与UI寿命上限一致; 生消按比例25%/25%
        // 雨寿命由发射器给出: 天气雨从屏顶落到水面, 高分屏行程可超过旧2.8s硬钳
        if(pt==7u) life = clamp(life, 0.4, 16.0);
        // v57 烟雾(升腾系)与云雾分流: 烟组=明确上升初速 + per-variant 体量/寿命
        if(pt==11u || pt==12u){
            vel.x *= 0.15; vel.z = 0.0;
            // (#2641)云雾并入烟雾 — 云组变体(sv0-4)=旧云雾, 烟组(sv5-9)=升腾烟系
            bool clGrpEmit = (pt==11u) || (variant < 5u);
            // v60: 烟组/云组发射时分配【不重叠】的z带→相对深度顺序恒定→交叠区over混合顺序稳定→消除两者间z-fighting闪烁。
            //      默认平视(viewAngle≈0.5,pitchCam≈0)时渲染深度∝pos.z且z大=远:
            //      烟组(前景/更近)=更负z带[-8,-4.5]; 云组(背景/更远)=较浅z带[-4,-0.5]; 中间[-4.5,-4]留空隔离带。
            if(clGrpEmit){
                pos.z = -(0.5 + rnd() * 3.5);   // 云组背景带 [-4,-0.5]
            } else {
                pos.z = -(4.5 + rnd() * 3.5);   // 烟组前景带 [-8,-4.5]
            }
            if(!clGrpEmit){
                // 升腾烟系: 初速取发射速度向上 (speedBase=1, UI「速度」可调);
                // 后续每帧由物理CS按「升腾速度」滑条目标趋近, 这里只管起步
                vel.y = abs(vel.y);
                uint sv=min(variant, 9u);
                // 寿命严格=参数(无各变体系数; 系数会让参数30时部分变体27s,
                // 跨29.9无限寿命边界生死混合)。psize乘数保留 (#2641新序:
                // sv5热汽/6酸雾/7炊烟/8黑烟/9燃香)
                if(sv==5u){                // 热汽(旧沸腾水汽): 大团蓬松
                    psize *= lerp(0.85, 1.20, rnd());
                } else if(sv==6u){         // 酸雾(旧火山酸雾): 宽展薄纱
                    psize *= lerp(1.05, 1.35, rnd());
                } else if(sv==7u || sv==9u){ // 炊烟/燃香: 细瘦
                    psize *= lerp(0.42, 0.68, rnd());
                } else {                   // 黑烟(8): 粗大浓重
                    psize *= lerp(1.00, 1.40, rnd());
                }
            } else {
                // 云组(旧云雾): 基础缓升 + per-variant分化(#2641新序:
                // sv0白云/1乌云/2蒸气/3雾气/4毒气; 乌云/毒气走基础)
                vel.y = max(abs(vel.y), 6.0) * 0.35;
                uint sv=min(variant, 9u);
                if(sv==2u){ // 蒸气(旧水蒸气): 更快上升、略瘦
                    vel.y = max(abs(vel.y), 9.0) * 0.55;
                    psize *= lerp(0.70, 0.95, rnd());
                } else if(sv==0u){ // 白云(旧棉花白云): 慢漂、更大更蓬
                    vel.y = max(abs(vel.y), 2.5) * 0.16;
                    vel.x *= 0.35;
                    psize *= lerp(1.20, 1.55, rnd());
                    psize=clamp(psize, 0.0, 1500.0);
                } else if(sv==3u){ // 雾气: 几乎不升、很散
                    vel.y = max(abs(vel.y), 1.5) * 0.12;
                    psize *= lerp(1.10, 1.40, rnd());
                    psize=clamp(psize, 0.0, 1500.0);
                }
            }
        }
        initLife = life;
#endif
    } else {
        if(pt!=9u && !leafRT && !precipRT) vel.z += (rnd()-0.5)*sp*0.3;
        // (#2919)闪电(pt9)专属出生(vel清零/psize 140~520/life≤0.9)随独立类别删除
    }
    // 流星顶格仍是有限上限，其他类型顶格常驻。
    if(life >= 29.9 && !(pt == 4u && variant == 8u)){
        life = 100000.0;
        initLife = life;
    }
    Particle p;
    p.posSize=float4(pos,psize); p.velLife=float4(vel,life);
    // 闪电/烟花/火焰: 禁止随机 roll (否则带状/电弧绕心拧转、方边外露)
    // 昆虫/飞鸟: roll=banking倾角, 初始必须0(平飞); 朝向yaw由CS状态机管理
    // 鱼群(t6)同样禁随机roll(否则鱼出生随机翻转: 背鳍忽上忽下/
    //          countershading背腹色颠倒, 侧视对称无法察觉)
    // 流星(sv8): 首帧roll即对齐速度方向 (尾迹拖后, 等不到下一帧物理CS)
    float initRoll = (pt==9u || pt==10u || pt==13u || pt==16u || pt==5u || pt==6u) ? 0.0
                   : (meteRoll > -99.0) ? meteRoll : rnd()*6.2832;
    if(pt==9u || pt==10u){ initPitch=0.0; irv=0.0; }
    // 飞鸟初始水平平飞, pitch=0
    if(pt==5u){ initPitch=0.0; }
    // t12烟组变体 roll槽复用=发射基准尺寸(有界扩散的生长下限锚点);
    //        rollVel(irv)清零防物理累积漂移污染基准值。烟组渲染不用roll。
    //        云组变体(#2641旧云雾并入)=随机roll(渲染无消费, 云物理不用roll槽)
    if(pt==12u && variant >= 5u){ irv=0.0; initRoll=psize; }
    if(pt==13u){ initPitch=0.0; } // 保留 irv=gravity (fireworks-master)
    // #12362 器物域下落随机小幅旋转初速(风主令): 出生pitchVel/yawVel随机
    // ±0.4~0.8rad/s + c1持续噪声扭矩 = 实体坠落tumble观感; 摆放钉定
    // (emitShift.z)在下方L~220清零不转; 碎片出生走碎裂块(自angVel随机)
    // (#2587移植: 原在旧单体cs_emit.hlsl, 退役时等价迁入七单元共享尾段)
    if(ptOrig >= 18u){
        ipv = (rnd() - 0.5) * 1.6;
        iyv = (rnd() - 0.5) * 1.2;
    }
    p.rotation=float4(initRoll,initPitch,life,irv); // pitch: 扁平粒子随机倾角, billboard类型=0
    p.angVel=float4(ipv,rnd()*1000.0,shapeParam,iyv);  // w=初始yawVel; 烟花=seed
    // 鱼群槽位(variant5-9)出生时映射渲染物种texIdx=62-66 —
    // shapeParam保留群槽位(cs_physics群行为/mode3洄游), 渲染mesh/皮肤=成员物种:
    // 小鱼群→小鱼(62) / 大鱼群→大鱼(63) / 锦鲤群→红金锦鲤随机混合(64/65)
    // / 鲑鱼群·洄游群→鲑鱼(66); atlas槽67-71=dup皮肤(存档兼容)
    // 仅内置群槽5-9重映射 — 动态类型own-domain槽段=真实物种
    if(pt==6u && !aliasE && variant >= 5u && variant < 10u){
        float rSp = (variant==5u) ? 0.0 : (variant==6u) ? 1.0
                  : (variant==7u) ? ((rnd() < 0.5) ? 2.0 : 3.0) : 4.0;
        texIdx = typeBase + rSp;
    }
    p.typeColor=float4(e.typeParams.x,texIdx,e.typeParams.z,e.typeParams.w);
#if defined(EMIT_U_SPARK)
    if(pt == 16u) p.typeColor.x = float(pt);
#endif
#if defined(EMIT_U_FW)
    // 烟花随机色: 禁止白色主粒子 — 仅彩色 (S=0.99 L=0.5)
    if(pt==13u && e.typeParams.z < 0.0){
        const int N = 13;
        static const float fH[13] = {
            2.0, 8.0, 28.0, 32.0, 48.0, 55.0,
            128.0, 135.0,
            215.0, 222.0,
            290.0, 300.0,
            330.0
        };
        int ci = int(floor(rnd() * float(N)));
        ci = clamp(ci, 0, N - 1);
        // 彩色: S=0.99 L=0.5
        p.typeColor = float4(13.0, texIdx, floor(fH[ci]) + 0.99, 0.50);
        // 特殊模型在随机池中保留经典主体色, 便于辨认效果
        if(abs(iyv - 4.0) < 0.5) p.typeColor = float4(13.0, texIdx, 55.99, 0.50);      // 满天星 黄
        else if(abs(iyv - 5.0) < 0.5) p.typeColor = float4(13.0, texIdx, 55.99, 0.50); // 盘龙 黄
        else if(abs(iyv - 6.0) < 0.5) p.typeColor = float4(13.0, texIdx, 128.99, 0.50); // 大椰树 绿
    } else if(pt==13u){
        // 非随机模型: 完整尊重自定义主体色 (H/S/L), 不强制冲成 S=1 L=0.5
        float hInt = floor(e.typeParams.z);
        float sIn = frac(e.typeParams.z);
        if(sIn < 0.001) sIn = 0.0;
        float sUse = clamp(sIn, 0.0, 0.99);
        float L = clamp(e.typeParams.w, 0.0, 1.0);
        // 禁止白色主粒子: 低饱和+高亮度 → 提升饱和度并限制亮度
        if(sUse < 0.15 && L > 0.82){
            sUse = max(sUse, 0.15);
            L = min(L, 0.80);
        }
        if(sUse < 0.01) sUse = 0.01; // 避免 VS 着色当成无色崩掉
        p.typeColor = float4(13.0, texIdx, hInt + sUse, L);
    }
#endif
    float phaseW = 0.0;
    if(uint(e.typeParams.x)==14u) phaseW = 1.0; // Splash
    if(uint(e.typeParams.x)==15u) phaseW = 2.0; // Ripple
    // 鱼出生尾摆相位均匀随机[0,2π) — 否则全群同相位起步=齐刷刷同步摆尾;
    // CS swimPhase累加器从此值连续积分 (extra.w槽位按type与splash/ripple互斥复用)
    if(pt==6u) phaseW = 6.2831853 * rnd();
    // 鱼 typeColor.w征用为捕食状态机计时槽condT (全链路唯一无消费者
    // 分量; 出生lightness无读者) — 0=哨兵未计时, >0=计时起点, <0=hunt触发时刻
    if(pt==6u) p.typeColor.w = 0.0;
    // 鱼(t6) extra.z=出生墙钟时间戳 — VS用
    // smoothstep(0,0.9,uTime+0.6-stamp)做纯尺寸渐变(1px→全尺寸)。
    // +0.6偏移编码: 保配额语义(全代码extra.z仅布尔">0.5=已计额"; 物理CS
    // 活鱼期间从不写extra.z, 死亡归还按>0.5判定与时间戳恒≥0.6兼容);
    // 不用ageSec=(1-lifeRatio)*initLife(无限寿命initLife=1e5+
    // physDeferred生命冻结期间恒0, 出图后鱼会隐形数秒)。
    float quotaZ = (pt==6u) ? (uElapsedTime + 0.6) : 1.0;
    p.extra=float4(e.sizeDir.w,float(em),quotaZ,phaseW); // x=alpha, y=发射器索引, z=配额标记/鱼出生时间戳, w=水花/水波相位/鱼swimPhase
    p.extra2=float4(0.0,0.0,0.0,0.0); p.extra3=float4(0.0,0.0,0.0,0.0); // 扩展自定义状态槽: 出生清零(自定义状态默认无效)
#if defined(EMIT_U_SPARK)
    if(pt==4u && variant==8u){
        uint key = asuint(p.angVel.y) * 747796405u + 2891336453u;
        key = ((key >> ((key >> 28u) + 4u)) ^ key) * 277803737u;
        float4 m = float4(uint4(key,key >> 8,key >> 16,key >> 24) & 255u) / 256.0;
        float metal = m.x < 0.94 ? 0.0 : (m.x < 0.99 ? 1.0 : 0.5);
        float strength = lerp(0.74,1.26,m.y) * (1.0 + 1.35 * metal);
        float capacity = max(0.01, psize * strength / 15.0);
        float splitProb = smoothstep(5.0,32.0,psize) * (0.94 - 0.62 * metal);
        float splitAt = m.z < splitProb ? lerp(0.23,0.56,m.w) : 100.0;
        // 烧蚀时钟独立于寿命。反解 dose(t)=0.25t+0.75t²=capacity。
        float thermalSec = 1.8 * pow(17.2 / meteorKms, 1.5);
        float burnout = thermalSec * (sqrt(0.0625 + 3.0 * capacity) - 0.25) / 1.5;
        // 余迹冷却时间随粒径增大；画面投影过长时由 VS 收窄。
        p.extra.w = lerp(0.12, 0.20, smoothstep(2.0, 30.0, psize));
        float endSec = min(life, burnout + p.extra.w);
        p.velLife.w = endSec;
        p.rotation.z = endSec;
        p.extra2 = float4(meteorKms * meteorPlayback, thermalSec, capacity, splitAt);
        p.extra3.yzw = float3(metal, m.y, m.w);
    }
#endif
    // 电场：固定位置且锁定变体时可指定非零强度，其余随机正负电场。
    if(pt==4u && variant==7u){
        float erE = e.dirCone.z;
        float sgnE = (e.extraParams.z < 0.5 || abs(e.emitShift.w - 4.0) > 0.5
                      || abs(e.velParams.y) < 0.5)
                   ? (rnd() * 2.0 - 1.0) * 5000.0 : e.velParams.y;
        p.extra2 = float4(1.0, 0.11, rnd() * 1e5, sgnE);   // y=出生活动量(防重生~1s暗窗, ≈BOLT_DUR/2)
        p.extra3 = float4(0.0, 0.0, erE, erE);   // z/w=影响半径px(出生快照, CS逐帧更新w)
    }
    // #12295 摆放模式出生即钉: 冻结发射器(emitShift.z=1)首帧(帧序=
    // physics→emit→render, pin在下一物理帧才接管)即正确姿态+零速度 —
    // 否则max=1静物每次重生闪一帧随机roll/默认朝向。mesh域(17/18)=
    // extra2.xy轨道相机姿态(VS同源消费); 叶族=rotation.xy(roll/翻折)。
    // #2617 域门(同CPU placeTy): emitShift.z被流光(4)复用为亮度vfxD
    // (默认0.9>0.5), 仅摆放域(bev∈[0,3]∪[18,∞))才钉 — 否则流光出生
    // 速度被误清零+姿态误设为dirCone.xy(merge 0540ef77a回归)。
    if(e.emitShift.z > 0.5){
        uint bevPn2 = uBehaviorAlias[min(ptOrig, 63u) >> 2][min(ptOrig, 63u) & 3];
        if(bevPn2 <= 3u || bevPn2 >= 18u){
            if(bevPn2 == 17u || bevPn2 == 18u){
                p.extra2.x = e.dirCone.x;   // yaw
                p.extra2.y = e.dirCone.y;   // pitch
            } else {
                p.rotation.x = e.dirCone.x; // roll(屏幕平面自旋)
                p.rotation.y = e.dirCone.y; // pitch(翻折)
            }
            p.velLife.x = 0.0; p.velLife.y = 0.0; p.velLife.z = 0.0;
            p.angVel.x = 0.0; p.angVel.w = 0.0; // 角速度清零(yz=seed/形状参数保留)
        }
    }
    // 出生水域限制=“发射位置=固定位置(mode4)且发射点在水面mask内” —
    // mode4出生圆盘rejection已在上方案6块内同源实现;
    // 全图/顶部/底部模式不做出生限制(发射位置非固定位置, 参照飞鸟行为)
    particles[pi]=p;
#if defined(EMIT_U_FW)
    // 烟花壳占配额: 计入随机种类存活数 (与 orphan 归还成对)
    if(pt==13u){
        uint vk=min(variant,9u);
        InterlockedAdd(counters[0].fwKindAlive[vk],1u);
    }
    // fireworks-master mortarEffect: 升空音 + 少量地面火花 (禁 80 颗抽干 freeList)
    // 盘龙升天无普通升空/迫击炮火花
    if(pt==13u && abs(iyv - 5.0) > 0.5){
        InterlockedAdd(counters[0].fwSfx[0], 1u);
        int nM = 12 + int(rnd()*12.0);
        nM = min(nM, 24);
        for(int m=0;m<24;m++){
            if(m>=nM) break;
            uint mi;
            if(!fwAllocChild(mi)) break;
            float hm=rnd();
            float mLife=max(hm*2.5,0.12);
            Particle mp;
            mp.posSize=float4(pos.x+(rnd()-0.5)*16.0, pos.y+rnd()*6.0, pos.z+(rnd()-0.5)*16.0, 10.0+hm*22.0);
            mp.velLife=float4(0.0,0.0,0.0,mLife);
            mp.rotation=float4(0.0,0.0,mLife,rnd()*0.6);
            mp.angVel=float4(20.0+rnd()*20.0, rnd()*1000.0, psize, iyv);
            mp.typeColor=float4(13.0, texIdx, 30.05, 0.35);
            mp.extra=float4(e.sizeDir.w,float(em),0.0,2.0);
            mp.extra2=float4(0.0,0.0,0.0,0.0); mp.extra3=float4(0.0,0.0,0.0,0.0); // 扩展槽清零
            particles[mi]=mp;
        }
    }
#endif
