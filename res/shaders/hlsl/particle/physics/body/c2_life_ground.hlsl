// ============================================================================
// [cs_physics·body/c2_life_ground.hlsl] 寿命衰减/清除脉冲(uKillFire/uKillType/uKillEmitters/烟花杂交体)/地面碰撞(雨即灭/陨石爆裂子粒子/纸片柔着陆/雪融化/轻粒子/弹跳)
// (DX11译自 glsl/particle/physics/body/c2_life_ground.glsl)
// 管线位置: main()体
// ============================================================================
    // === 寿命 ===
    life -= dt;
    // 火焰清除脉冲 (发射器销毁/隐藏) — 无限寿命火焰随发射器消亡
    // 走下方统一死亡回收 (写死态+入freeList), 无需单独分支
    if(type==10u && uKillFire == 1){
        life = 0.0;
    }
    // 指定类型清除脉冲 (参数变更→旧参数粒子即时消亡, 新参数重发)
    // 按**原始typeColor.x**匹配 — 动态注册类型本帧type已被
    // uBehaviorAlias重映射(17→行为域6), 与uKillType(原始17)永不相等,
    // 按重映射后type匹配会漏杀动态类型(永生鱼积压成幽灵群);
    // 内置类型两者恒等。
    if(uKillType >= 0 && int(p.typeColor.x) == uKillType){
        life = 0.0;
    }
    // 指定发射器清除脉冲 (面板删除slot→该slot存量粒子立刻消亡;
    // 走下方统一死亡回收: 写死态+入freeList+counter清账)
    // [64]批量移除全量命中; extra.y=稳定槽位
    // (==CPU数组下标, kill脉冲CPU id直接精确命中)
    [loop] for(int ke = 0; ke < 64; ke++){
        if(uKillEmitterAt(ke) >= 0 && int(p.extra.y) == uKillEmitterAt(ke)){
            life = 0.0;
        }
    }
    // Lua标签击杀批量 — 非钉住粒子统一消费(钉住粒子在b1p自查);
    // 按**原始typeColor.x**匹配(与uKillType同理, 动态类型不被alias重映射干扰);
    // tag=extra3.x(cs_lua_spawn写入), 位掩码命中即灭(8条, 首个w<=0.5即止)
    // w编码=1+排除代/256: 排除代∈[0,15]时命中块gen位等于排除代则跳过
    [loop] for(int kt = 0; kt < 8; kt++){
        if(uLuaKillTag[kt].w <= 0.5) break;
        if(int(p.typeColor.x) == int(uLuaKillTag[kt].x)){
            uint tagFullC2 = uint(max(p.extra3.x, 0.0));
            uint tagC2 = tagFullC2 & uint(uLuaKillTag[kt].z);
            if(tagC2 == (uint(uLuaKillTag[kt].y) & uint(uLuaKillTag[kt].z))){
                float exGC2 = floor((uLuaKillTag[kt].w - 1.0) * 256.0 + 0.5);
                if(exGC2 < -0.5 || exGC2 > 15.5
                   || ((tagFullC2 & 0xF00000u)
                       != uint(exGC2) * 1048576u)){
                    life = 0.0;
                }
            }
        }
    }
    // 烟花撕裂杂交体处决 — 96B撕裂写在killAll后全零背景上的残留
    // "活life×initLife=0×phase<0.5"(trail的posSize/velLife/
    // typeColor落地+rot/angVel/extra保持零)。initLife<1e-4使其进不了下方烟花块
    // (2659行门), 走通用物理以其残留life(可达2.4s)渲染成杂点。真烟花粒子
    // initLife恒>0(壳20/拖尾0.06+/配额3.5), 该组合只可能是杂交体 → life=0即死,
    // 本帧compact即不绘制; 死态走type13窄写(rotation.z=1 orphan标记)下帧回收。
    if(type==13u && initLife < 1e-4 && p.extra.w < 0.5){
        life = 0.0;
    }

    // === 地面碰撞 (真实物理响应驱动后续体积相位) ===
    // 雨配套假水花: 非水面区域 FS 绘制; 水面 mask 内避让 (DX 真水波), 可同屏共存
    // mesh 雨丝碰地即灭, 避免错误 mesh 相位
    float groundY = uGround.x;
    // === #9888 海洋3D水面地板 ===
    // 海洋模式+水mask内: 有效地板从屏幕底抬升到3D水面(y=0平面)在粒子当前
    // 深度的投影线(oceanSurfPx 与天空/海洋相机同源)。类型按特性交互:
    // 叶/瓣/蒲/纸=落水波纹+随波漂浮+展平, 雪=落水消失, 冰雹=消失+水花+波纹,
    // 陨石=水面爆裂+大波纹, 火星/水花回落=熄灭, 鸟/虫/火/云/烟=顶回水上
    // (oceanMinHtM最小离水高度, 3D一致px换算), 雨=碰线即灭。
    // 陆地路径(overWater=false) floorY≡groundY, 行为与旧版严格一致。
    // 判定域=渲染屏幕px: mesh家族A(t0-3/5/8/16, vs_particle_mesh±90°)与
    // billboard(t4/9/10/13, vs_particle压缩角+1.10~-0.50)渲染时pos被Rx(Δ)
    // 旋转 → mask采样/水线深度/水线比较/事件UV全链用旋转后屏幕位置;
    // 雨7/云11/烟12/水花14/水波15/静态17渲染不旋转=恒等。Δ=0(滑条0.5)
    // 恒等旧平面直采(零回归); 平面y落地=屏幕线在固定plane z的逆Rx。
    float floorY = groundY;
    float floorYW = -1e9;      // 原始水线(屏幕px, 未加离水margin)
    bool overWater = false;
    float surfPitchC = 0.0;    // 水线处射线俯仰(rad<0)
    float surfDM = 1.0;        // 相机→水面点距离m
    float2 posScr = pos.xy;     // 渲染屏幕px(RT心y上)
    float zScr  = pos.z;       // 渲染视深px
    float vCe = 1.0, vSe = 0.0;   // Rx(Δ)因子
    float vCeC = 1.0;             // |ce|≥0.15侧视钳(逆映射病态防护, fishPlaneY同款)
    if(uOceanAlignA.x > 0.5 && type != 6u){
        bool meshFam = (type <= 3u || type == 5u || type == 8u || type == 16u);
        bool bbFam   = (type == 4u || type == 9u || type == 10u || type == 13u);
        if(meshFam || bbFam){
            // per-emitter视角+无归属回退(vs/sort CS同源链)
            float tV = uViewAngle;
            int emIdV = int(p.extra.y);
            if(emIdV >= 0 && emIdV < uEmitterWindCount)
                tV = emitters[emIdV].viewParams.x;
            tV = clamp(tV, 0.0, 1.0);
            float angV = meshFam
                ? ((tV < 0.5) ? lerp(1.5708, 0.0, tV*2.0)
                              : lerp(0.0, -1.5708, (tV-0.5)*2.0))
                : ((tV < 0.5) ? lerp(1.10, 0.0, tV*2.0)
                              : lerp(0.0, -0.50, (tV-0.5)*2.0));
            vCe = cos(angV); vSe = sin(angV);
            posScr = float2(pos.x, pos.y*vCe - pos.z*vSe);
            zScr   = pos.y*vSe + pos.z*vCe;
            vCeC = (abs(vCe) < 0.15) ? (vCe >= 0.0 ? 0.15 : -0.15) : vCe;
        }
        float wAt = waterAt3Scr(posScr);      // 海洋模式图外=岸(屏幕域)
        if(wAt > 0.5){
            float3 spC = oceanSurfPx(posScr, zScr);   // 水线@渲染视深
            if(spC.x > groundY){              // 水线在屏底上方才成为地板
                overWater = true;
                floorYW = spC.x;
                surfPitchC = spC.y;
                surfDM = spC.z;
                float mHtM = oceanMinHtM(type);
                if(mHtM > 0.0){
                    float pxPerM = uCollision2.x
                                 / max(cos(surfPitchC) * surfDM * uOceanAlignB.y, 1e-3);
                    floorY = (max(groundY, floorYW + mHtM * pxPerM) + pos.z*vSe) / vCeC;
                } else {
                    floorY = (floorYW + pos.z*vSe) / vCeC;
                }
            }
        }
    }
    // 烟花碎片落水熄灭 (#9888): 自管物理块在c2后运行, 此处先判水线(屏幕域)
    if(type == 13u && overWater && posScr.y < floorYW) life = 0.0;
    // 闪电体积整体保持水上 (#9888): 螺栓quad体积底=中心-size·sS·0.45
    if(type == 9u && overWater){
        float boltBot = size * screenScale * 0.45;
        if(posScr.y - boltBot < floorYW)
            pos.y = (floorYW + boltBot + pos.z*vSe) / vCeC;
    }
    // 烟花自管物理/寿命, 禁地面阻尼毁掉 rollVel(gravity)/pitchVel(decay)
    // 鱼群(t6)禁地面交互 — 域边界由游泳块管理(固定位置水下域)
    if(type!=13u && type!=6u){
    if(type==7u){
        if(pos.y < floorY){
            pos.y = floorY;
            life = 0.0;
            p.extra.w = 0.0;
            vel = float3(0.0, 0.0, 0.0);
        }
    } else if(type <= 3u && p.extra2.x > 0.5 && uOceanAlignA.x > 0.5
              && !overWater && pos.y > floorY){
        // === #9951/#9954 搁浅: 曾漂浮的叶/瓣/蒲/纸漂出水mask(斜边/岸线) ===
        // 冻结y+水平阻尼=沿岸搁浅静止(extra2.x=2.0终态标记, c1翻滚门控/
        // bob单发事件不重触发; 漂回水内由#9954搁浅终态分支接管=钉静水线,
        // 不再回浮bob — 旧版冻结y↔波线y往复跳变+vel.x再激励=斜边乱抖)。
        vel.y = 0.0;
        vel.x *= max(0.0, 1.0 - 2.5 * dt);
        vel.z = 0.0;
        p.extra2.x = 2.0;   // 搁浅终态
    // #9971: 已漂浮叶族(extra2.x>0.5)恒进水交互 — 随波漂移使水线floorYW
    // 持续下降, 旧"pos.y<floorY穿透"判定在下降水线上大量翻false → 漂浮
    // 钉线帧间失联 → 重力自由坠-再钉线循环 = 落水后上下快速跳动(实测
    // w3浮叶半秒坠50px再钉, 周期振荡)。漂浮态每帧强制钉线, 穿透判定
    // 仅服务首次落水(未漂浮者)与其他类型。
    } else if(pos.y < floorY
              || (type <= 3u && p.extra2.x > 0.5 && overWater)) {
        // 雪雹家族分流: hv6-9陨石触地爆裂 / hv0-3雪flake融化着陆
        uint hvG = uint(clamp(p.typeColor.y - 82.0, 0.0, 9.0));
        // 陨石爆裂(陆地/水面同链): 水面在波线上爆+大波纹, 陆地在屏底爆
        if(type==8u && hvG >= 6u){
            pos.y = floorY;
            if(overWater)
                waterEvent(posScr * uOceanAlignC.xy + uOceanAlignC.zw,
                           max(18.0, size * 0.8) * screenScale, 0.13);
            // === 陨石落地爆炸 (四种爆炸方式完全不同) ===
            // 6陨铁=金属碎裂: 少量大碎片弹跳 + 白黄火花高速迸射
            // 7熔岩核=岩浆喷溅: 中速熔岩滴高抛 + 长燃残渣
            // 8幽蓝星尘=星尘迸散: 大量细光尘全向放射飘散
            // 9金焰焰星=火焰冲击: 地面冲击波环(低仰角高速环面) + 金焰喷发
            float hueIn = p.typeColor.z;
            float dHueG;
            if      (hvG==6u) dHueG = 48.0;   // 白黄火花
            else if (hvG==7u) dHueG = 22.0;   // 熔岩橙红
            else if (hvG==8u) dHueG = 205.0;  // 幽蓝光尘
            else              dHueG = 45.0;   // 金焰
            float dHueU = (hueIn < 0.0) ? dHueG : hueIn;   // 锁色尊重用户色相
            float hashG = frac(sin(float(idx)*12.9898 + time*3.71)*43758.5453);
            // 每变体独立: 数量/速度域/仰角域/尺寸域/寿命域
            // #10077 风主裁决: 陨铁碎裂=烟尘(受光烟雾, 非自发光) — 旧炽热
            // 火星迸射群视觉=自发光亮烟, 夜间过亮; 熔岩/星尘/金焰为熔融/
            // 光尘/火焰语义, 保留发光火星渲染。
            float nExF, spdLo, spdHi, elLo, elHi, szLo, szHi, lifeLo, lifeHi, alG;
            if(hvG==6u){
                nExF=20.0; spdLo=45.0; spdHi=190.0; elLo=0.30; elHi=1.25;
                szLo=16.0; szHi=42.0; lifeLo=0.70; lifeHi=1.60; alG=0.85;
            } else if(hvG==7u){
                nExF=16.0; spdLo=50.0; spdHi=170.0; elLo=0.55; elHi=1.35;
                szLo=14.0; szHi=34.0; lifeLo=0.80; lifeHi=1.50; alG=0.90;
            } else if(hvG==8u){
                nExF=32.0; spdLo=120.0; spdHi=420.0; elLo=0.35; elHi=1.50;
                szLo=6.0;  szHi=14.0; lifeLo=0.50; lifeHi=0.90; alG=0.85;
            } else {
                // 9金焰焰星: 冲击波环+金焰喷发 — (放大金焰粒子+延长喷发窗口,
                // 细尘埃渲染成白色小点爆裂观感弱)
                nExF=30.0; spdLo=90.0; spdHi=380.0; elLo=0.05; elHi=1.10;
                szLo=20.0; szHi=52.0; lifeLo=0.40; lifeHi=1.10; alG=0.92;
            }
            int nEx = int(nExF*0.6) + int(hashG * (nExF*0.4));
            nEx = min(nEx, int(nExF));
            [loop] for(int m=0;m<34;m++){
                if(m>=nEx) break;
                uint ciG;
                if(!fwAllocChild(ciG)) break;
                float raG = frac(sin((float(idx)+float(m)*17.31)*91.173)*43758.5453);
                float rbG = frac(sin((float(idx)+float(m)*29.77)*123.456)*43758.5453);
                float rcG = frac(sin((float(idx)+float(m)*41.19)*543.21 )*876.543);
                float angG = raG*6.2831853;
                float elG = lerp(elLo, elHi, rbG);
                // hv9冲击波环: 环面粒子(m前2/3)压低仰角→水平扩散环
                if(hvG==9u && m < nEx*2/3) elG = lerp(0.04, 0.22, rbG);
                float spdG = lerp(spdLo, spdHi, rcG);
                // 尺寸双峰: 陨铁碎片大(m偶数=碎片径)/其余随rc
                float szG = szLo + rbG * (szHi - szLo);
                if(hvG==6u && (m & 1) == 0) szG = szHi * (0.75 + rcG*0.25);  // 大碎片
                float lifeG = lerp(lifeLo, lifeHi, rbG);
                Particle mg;
                mg.posSize = float4(pos.x + cos(angG)*size*0.3,
                                  pos.y + size*0.35,
                                  pos.z + sin(angG)*size*0.3,
                                  szG);
                mg.velLife = float4(cos(angG)*cos(elG)*spdG,
                                  sin(elG)*spdG,
                                  sin(angG)*cos(elG)*spdG*0.55,
                                  lifeG);
                mg.rotation = float4(0.0, 0.0, lifeG, raG*1.2);
                mg.angVel   = float4(0.0, seed + raG*100.0, 0.0, 0.0);
                // #10077: 陨铁碎裂子粒子=烟雾(t12/sv128炊烟灰白, 受光 — 出口
                // 乘昼夜/天气光照); 其余变体=炽热火星(t4/slot165, 自发光豁免)
                mg.typeColor = (hvG==6u)
                    ? float4(12.0, 128.0, 0.0, alG)
                    : float4(4.0, 165.0, floor(clamp(dHueU,0.0,360.0)) + 0.96, alG);
                mg.extra = float4(0.95, 0.0, 0.0, 0.0);           // extra.z=0 不占发射器配额
                mg.extra2 = float4(0.0, 0.0, 0.0, 0.0); mg.extra3 = float4(0.0, 0.0, 0.0, 0.0);   // 扩展槽清零
                particles[ciG] = mg;
            }
            life = 0.0;          // 走统一死亡回收
            vel = float3(0.0, 0.0, 0.0);
        } else if(overWater){
            // === #9888 水面交互 (类型特性分流) ===
            if(type <= 3u && p.extra2.x >= 1.5){
                // #9954 搁浅终态: 曾漂出水mask的叶族(斜边/岸线搁浅)不再回浮 —
                // 钉静水线+速度清零。旧版mask翻转回水内时重回浮分支: bob相位
                // 跳变+vel.x再激励(冻结y↔波线y差值)=斜边乱抖根源; 终态化后
                // 一次落定(岸线搁浅观感, 租约到期自然消亡)
                pos.y = (floorYW + pos.z * vSe) / vCeC;
                vel = float3(0.0, 0.0, 0.0);
                pitchVel = 0.0; rollVel *= 0.5; yawVel = 0.0;
            } else if(type <= 3u){
                // 落叶/花瓣/蒲公英/纸片: 落水涟漪 + 随波漂浮 + 展平 + 租约内浸没消亡
                bool firstW = (p.extra2.x < 0.5);
                if(firstW){
                    p.extra2.x = 1.0;      // 浮态标记(c1停翻滚扭矩)
                    waterEvent(posScr * uOceanAlignC.xy + uOceanAlignC.zw,
                               max(6.0, 8.0 + size * 0.10) * screenScale, 0.045);
                    life = min(life, 7.0 + seedB * 9.0);  // 漂浮租约(无限寿命也消亡=防水面积累)
                }
                // #9951 漂浮深度重采样(惰性初始化: extra2.y≈0=未设; 覆盖存量
                // 浮叶): 钉线y=f(z)把任意z坍缩成一条屏线(f平坦: z跨460px仅摊
                // ~130px屏y, 风主: 只落中间一条线) — 目标屏v均匀采自水域纵向
                // 范围(uFishPerspSpan), 逆投影f⁻¹得漂浮深度z*, 漂浮期z缓漂到
                // z* = 叶摊开到全水面(近处叶大且低, 远处小且近岸, 透视自然)
                // #10287 水流模式禁重采样: 目标vT可越mask顶 → z缓漂拉叶出
                // 水面 = 漂浮物浮空/超mask根因之一; 流模式目标=当前z随流走
                if(uOceanAlignD.w > 0.5){
                    // 流模式: 目标=自身(仅惰性锚定, 之后随下方 += vel.z·dt 走);
                    // 禁重采样摊开 — 目标vT可越mask顶把叶拉出水面
                    if(abs(p.extra2.y) < 1e-4) p.extra2.y = pos.z;
                } else if(abs(p.extra2.y) < 1e-4){
                    // vT钳[0.90上限]: 水面多边形常画超出图底(v>1), 逆投影
                    // z*会钉到图外不可见; 且近底带水线随z穿出RT底(#9971跳变源)
                    // — 重采样目标保守收紧, 叶保持在图内水面
                    float vT = lerp(uFishPerspSpan.x,
                                   min(uFishPerspSpan.y, 0.90),
                                   frac(seed * 5.137));
                    float pcT = (uOceanAlignB.x - vT) * uOceanAlignB.y;
                    float sT = sin(pcT);             // <0(水域在地平线下)
                    float dMT = (sT < -0.02) ? (-uOceanAlignA.y / sT) : 1e9;
                    p.extra2.y = clamp(uOceanAlignA.w
                                       - dMT / max(uOceanAlignA.z, 1e-7),
                                       -uOceanAlignA.w * 0.50,
                                       uOceanAlignA.w * 0.62);
                }
                // 随波起伏: 解析涌浪(幅度∝pxPerM·波高, 全GPU无FFT场近似) + GL交互波场
                float pxPerM = uCollision2.x
                             / max(cos(surfPitchC) * surfDM * uOceanAlignB.y, 1e-3);
                float ampPx = uOceanAlignB.w * 0.33 * pxPerM;
                float bob = (sin(time * 1.15 + pos.x * 0.011 + seed * 6.28) * 0.62
                           + sin(time * 1.90 + pos.x * 0.006 - seed * 4.19) * 0.38) * ampPx;
                if(uRippleHFOn > 0.5){
                    float2 hfUV = (posScr + float2(uCollision.w, uCollision2.x) * 0.5)
                                / float2(uCollision.w, uCollision2.x);
                    bob += uRippleHFPhy.SampleLevel(s0,
                              clamp(hfUV, float2(0.001, 0.001), float2(0.999, 0.999)), 0.0).r
                         * min(ampPx * 0.9, 10.0 * screenScale);
                }
                // === #10284/#10287 水流模式: 波面信息图=水面权威 ===
                // R=真实波面高度贴面(grid+FFT主/细节+交互波叠加+岸坡截断,
                // 与屏幕所见同源); G,B=浮力方向倾斜(叶贴浪);
                // #10287 风主令: 图片边界不得阻挡漂浮物 — 顺流出图(uv出
                // ±0.03裕量)即销毁; 图内mask外=岸线, 走既有搁浅链(overWater
                // 翻false→#9954真水线钉定, 不浮空不跳变); 漂移永不人为停驻
                float buoyNX = 0.0, buoyNZ = 0.0;
                if(uOceanAlignD.w > 0.5){
                    float2 iuvL = posScr * uOceanAlignC.xy + uOceanAlignC.zw;
                    if(iuvL.x < -0.03 || iuvL.x > 1.03 ||
                       iuvL.y < -0.03 || iuvL.y > 1.03){
                        life = 0.0;   // 顺流出图: 销毁回收
                    } else {
                        float4 sInfo = oceanSurfAt(iuvL);
                        if(sInfo.w >= 0.0){   // 水面有效: 真实波高+浮力贴面
                            bob = sInfo.r * pxPerM;
                            buoyNX = sInfo.g;
                            buoyNZ = sInfo.b;
                        }
                        // 图内mask外: 不改bob(回退解析), 搁浅链接管
                    }
                }
                // #10287 跳变根治: bob 时间平滑 (~0.13s) — 波面图512²远场行
                // 量化 + mask边缘有效性帧间翻转 → bob 离散台阶; extra2.z 存
                // 上帧平滑值 (浮叶族未占用槽), 连续贴面起伏无跳变
                p.extra2.z += (bob - p.extra2.z) * min(1.0, 8.0 * dt);
                bob = p.extra2.z;
                // 末期浸没下沉(最后3s最多6px, 淡出即沉没观感)
                float sink = (1.0 - clamp(life * 0.333, 0.0, 1.0)) * 6.0 * screenScale;
                // #9951 深度缓漂到重采样目标(extra2.y): 摊开期间y=f(z)随之
                // 平滑滑动(落点→漂浮位=水流携带观感), 帧间连续无跳变
                pos.z += (p.extra2.y - pos.z) * min(1.0, 0.6 * dt);
                // #9964 随波漂移(风主令): 方向=云风向, 速度=波速1/2 —
                // x=屏幕px/s(峰波相速·pxPerM), z=RT深度px/s(÷A.z m/px;
                // 世界+z远处=RT z减小故取负); 静风D.xy=(0,0)自然零漂移;
                // 保留小幅轨道摆动(自然漂浮感)
                // #10284 水流模式(D.w≥0.5): 方向=水流方向, 速度=流速全速
                // (真实输运; D.xy=流向单位, D.z=flowSpeed m/s)
                float driftMul = (uOceanAlignD.w > 0.5) ? 1.0 : 0.5;
                vel.x = uOceanAlignD.x * uOceanAlignD.z * driftMul * pxPerM
                      + sin(time * 0.5 + seed * 7.0) * 3.0 * screenScale;
                vel.z = -uOceanAlignD.y * uOceanAlignD.z * driftMul
                      / max(uOceanAlignA.z, 1e-6);
                // #9971 近岸停驻(随波模式): 水线随z向近漂移持续下沉, 穿出RT底时
                // overWater翻false→搁浅/地面分支边界都不命中→1帧自由落体
                // →地面isLight快速消亡→slot循环重生 = 固定位置上下快速跳动
                // (实测w3浮叶钉-352死循环)。近底带内z向近分量平滑衰减:
                // 浮叶聚在近岸带稳定漂浮到租约淡出(岸线堆积观感)。
                // #10287 流模式跳过: 顺流出图销毁, 边界不得阻挡
                float rtHL = uCollision2.x * 0.5;
                if(uOceanAlignD.w < 0.5 && vel.z > 0.0)
                    vel.z *= smoothstep(-rtHL + 24.0, -rtHL + 72.0, floorYW);
                p.extra2.y += vel.z * dt;  // 重采样目标同步漂移(防缓漂拉回)
                vel.y = 0.0;
                pos.y = (floorYW + bob - sink + pos.z*vSe) / vCeC;   // 屏幕线逆Rx落地
                // #9971 穿底贴底防护(随波模式); 水流模式跳过 — 顺流出图
                // (uv>1.03)销毁, 图片边界不得阻挡漂浮物(#10287 风主令)
                if(uOceanAlignD.w < 0.5)
                    pos.y = max(pos.y, -rtHL + 6.0);
                // 展平: pitch→±(π/2-|pitchC|)=平贴波面的透视压缩(任意距离恒符);
                // 取最近路径防跳变; 慢速收敛=自然展平过程
                float flatA = 1.5707963 - abs(surfPitchC);
                // #10284 浮力方向倾斜: 波面法线x分量(迎视坡度)使叶随波面
                // 微倾(贴浪感); 水流模式外 buoyNX=0 恒等旧式
                flatA += buoyNX * 0.55;
                float tgt = (abs(pitch - flatA) <= abs(pitch + flatA)) ? flatA : -flatA;
                pitch += (tgt - pitch) * min(1.0, 5.0 * dt);
                pitchVel = 0.0;
                rollVel *= 0.5; yawVel *= 0.5;
                roll += yawVel * dt * 0.3;    // 残余慢速水面旋转(自然)
            } else if(type == 8u && hvG <= 3u){
                // 雪: 落水消失 (风主令: 消失即可, 雨涟漪由DX雨drop负责)
                // #10150: 3D出生深度分布(见cs_emit) → 各flake落自深水线, 天然摊开
                life = 0.0;
                vel = float3(0.0, 0.0, 0.0);
            } else if(type == 8u && hvG <= 5u){
                // 冰雹: 落水消失 + 水花子粒子(锥形上抛) + 波纹 (风主令)
                // #10150: 水花要可见 — 旧spawn 14-24px×VS sizeMul0.345=5-8px
                // 肉眼只见白点; 对齐雨配套水花的~70px量级(60-96→21-33px冠)
                // #10268风主令: 冠尺寸∝降水强度且=雨冠×3 — 父雹size∝I
                // (0.93~3.6), cbH=32+38·size ≈ 66+102·I (雨CPU冠22+34·I的3倍;
                // I=1→168, 弱雹→~67)
                pos.y = (floorYW + pos.z*vSe) / vCeC;   // 屏幕水线逆Rx落地
                life = 0.0;
                vel = float3(0.0, 0.0, 0.0);
                waterEvent(posScr * uOceanAlignC.xy + uOceanAlignC.zw,
                           max(14.0, 16.0 + size * 0.6) * screenScale, 0.16);
                float cbH = 32.0 + 38.0 * size;
                [loop] for(int m = 0; m < 3; m++){
                    uint ciH;
                    if(!fwAllocChild(ciH)) break;
                    float rH1 = frac(sin((float(idx) + float(m) * 19.7) * 91.17) * 43758.5453);
                    float rH2 = frac(sin((float(idx) + float(m) * 7.31) * 23.71) * 87654.321);
                    float angH = rH1 * 6.2831853;
                    float spdH = lerp(90.0, 210.0, rH2);   // px/s (cs_emit同单位域)
                    float lifeH = lerp(0.30, 0.50, rH2);
                    Particle mp;
                    mp.posSize = float4(pos.x + cos(angH) * 3.0,
                                      pos.y + 2.0,
                                      pos.z + sin(angH) * 3.0,
                                      lerp(cbH * 0.66, cbH, rH1));  // 水花冠(∝强度)
                    mp.velLife = float4(cos(angH) * spdH * 0.35, spdH,
                                      sin(angH) * spdH * 0.20, lifeH);
                    mp.rotation = float4(0.0, 0.0, lifeH, 0.0);
                    // angVel: (pitchVel, seed, shapeParam, iyv) — seed随机化防同相
                    mp.angVel = float4(0.0, rH2 * 1000.0, 0.0, 0.0);
                    mp.typeColor = float4(14.0, -1.0, -1.0, 0.85);  // 独立水花(无贴图域)
                    mp.extra = float4(0.85, 0.0, 0.0, 1.0);  // w=1水花相位标记, z=0不占配额
                    mp.extra2 = float4(0.0, 0.0, 0.0, 0.0); mp.extra3 = float4(0.0, 0.0, 0.0, 0.0);
                    particles[ciH] = mp;
                }
            } else if(type == 4u || type == 14u){
                // 火星落水熄灭 / 水花子粒子回落入水 (#9888 空中实体恒水上)
                life = 0.0;
                vel = float3(0.0, 0.0, 0.0);
            } else if(type == 15u) {
                // 独立水波环: 保持发射 Y(贴波面), 仅阻尼水平扩散
                vel.y = 0.0;
                vel.xz *= max(0.0, 1.0 - 4.0*dt);
                vel = float3(0.0, 0.0, 0.0);
            } else {
                // 鸟/虫/火/云/烟(地板含离水margin): 顶回水面之上 + 上反弹
                pos.y = floorY;
                if(vel.y < 0.0) vel.y = -vel.y * 0.3 + 40.0 * screenScale;
            }
        } else {
        pos.y = groundY;
        if(type==3u) {
            // === 纸片柔着陆 ===
            // 纸片不走通用弹跳分支(groundBounce=max(typeBounce,uGround.y),
            // uGround.y默认0.3恒>0 → 纸落地弹跳违背轻纸物理)。纸落地=
            // 贴地短滑行静止, 不弹不消亡加速(保持寿命语义, 躺地到寿终淡出)
            vel = float3(vel.x * 0.25, 0.0, vel.z * 0.25);
            pitchVel *= 0.4; rollVel *= 0.4; yawVel *= 0.4;
        } else if(type==8u && hvG <= 3u){
            // === 雪flake柔着陆融化 (同轻粒子路径) ===
            vel = float3(vel.x*0.05, 0.0, vel.z*0.05);
            pitchVel = 0.0; rollVel = 0.0; yawVel = 0.0;
            life -= dt * 4.0;
        } else if(type==14u || type==15u) {
            // 独立水花/水波: 保持发射 Y, 仅阻尼水平扩散 (位置模式必须生效)
            vel.y = 0.0;
            vel.xz *= max(0.0, 1.0 - 4.0*dt);
            if(type==15u) vel = float3(0.0, 0.0, 0.0);
        } else if(isLight) {
            // 轻粒子(叶/花瓣/蒲公英): 柔和着陆, 不弹跳
            vel = float3(vel.x*0.05, 0.0, vel.z*0.05);
            pitchVel = 0.0; rollVel = 0.0; yawVel = 0.0;
            life -= dt * 4.0; // 快速消亡
        } else {
            // 冰雹等: 优先类型 bounce, 否则全局地面 bounce
            float groundBounce = max(typeBounce, uGround.y);
            if(groundBounce > 0.0) {
                vel.y = -vel.y * groundBounce;
                vel.x *= 0.55 + 0.2*groundBounce;
                vel.z *= 0.55 + 0.2*groundBounce;
                pitchVel *= 0.35; rollVel *= 0.35;
                // 撞击强度供体积着色
                shapeParam = max(shapeParam, clamp(abs(vel.y)/300.0, 0.1, 2.0));
            } else {
                vel = float3(0.0, 0.0, 0.0);
            }
            life -= dt * 2.5;
        }
    }
    }
    } // type!=13u ground
