// ============================================================================
// [cs_physics·body/c2_life_ground.glsl] 寿命衰减/清除脉冲(uKillFire/uKillType/uKillEmitters/烟花杂交体)/地面碰撞(雨即灭/陨石爆裂子粒子/纸片柔着陆/雪融化/轻粒子/弹跳)
// 管线位置: main()体 | 源: 原cs_physics.glsl L6104-L6261 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================
    // === 寿命 ===
    life -= dt;
    // #1674: 火焰清除脉冲 (发射器销毁/隐藏) — 无限寿命火焰随发射器消亡
    // 走下方统一死亡回收 (写死态+入freeList), 无需单独分支
    if(type==10u && uKillFire == 1){
        life = 0.0;
    }
    // #1675: 指定类型清除脉冲 (参数变更→旧参数粒子即时消亡, 新参数重发)
    // #1873修复(#8729"鱼缸关不掉/坏鱼清不掉"): 动态注册类型本帧type已被
    // uBehaviorAlias重映射(17→行为域6), 与uKillType(原始17)永不相等 =
    // kill_type 对动态类型完全失效(永生鱼27.7h寿命积压成幽灵群)。
    // 改按**原始typeColor.x**匹配 — 内置类型两者恒等, 零回归。
    if(uKillType >= 0 && int(p.typeColor.x) == uKillType){
        life = 0.0;
    }
    // #1818: 指定发射器清除脉冲 (面板删除slot→该slot存量粒子立刻消亡;
    // 走下方统一死亡回收: 写死态+入freeList+counter清账)
    // #1873: 8→64 — 批量移除(生态让位36发射器)全量命中; extra.y=稳定槽位
    // (#1873稳定槽位: ==CPU数组下标, kill脉冲CPU id直接精确命中)
    for(int ke = 0; ke < 64; ke++){
        if(uKillEmitters[ke] >= 0 && int(p.extra.y) == uKillEmitters[ke]){
            life = 0.0;
        }
    }
    // #1766-R8: 烟花撕裂杂交体处决 — 96B撕裂写在killAll后全零背景上的残留
    // "活life×initLife=0×phase<0.5"(fwprobe14 GHOST: trail的posSize/velLife/
    // typeColor落地+rot/angVel/extra保持零)。initLife<1e-4使其进不了下方烟花块
    // (2659行门), 走通用物理以其残留life(实测可达2.4s)渲染成杂点。真烟花粒子
    // initLife恒>0(壳20/拖尾0.06+/配额3.5), 该组合只可能是杂交体 → life=0即死,
    // 本帧compact即不绘制; 死态走type13窄写(rotation.z=1 orphan标记)下帧回收。
    if(type==13u && initLife < 1e-4 && p.extra.w < 0.5){
        life = 0.0;
    }

    // === 地面碰撞 (真实物理响应驱动后续体积相位) ===
    // 雨配套假水花: 非水面区域 FS 绘制; 水面 mask 内避让 (DX 真水波), 可同屏共存
    // mesh 雨丝碰地即灭, 避免错误 mesh 相位
    float groundY = uGround.x;
    // 烟花自管物理/寿命, 禁地面阻尼毁掉 rollVel(gravity)/pitchVel(decay)
    // #1699: 鱼群(t6)禁地面交互 — 域边界由游泳块管理(固定位置水下域)
    if(type!=13u && type!=6u){
    if(type==7u){
        if(pos.y < groundY){
            pos.y = groundY;
            life = 0.0;
            p.extra.w = 0.0;
            vel = vec3(0.0);
        }
    } else if(pos.y < groundY) {
        pos.y = groundY;
        // #1699 雪雹家族分流: hv6-9陨石触地爆裂 / hv0-3雪flake融化着陆
        uint hvG = uint(clamp(p.typeColor.y - 82.0, 0.0, 9.0));
        if(type==8u && hvG >= 6u){
            // === 陨石落地爆炸 (#1699R7 四种爆炸方式完全不同, 风主#8039) ===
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
            float hashG = fract(sin(float(idx)*12.9898 + time*3.71)*43758.5453);
            // 每变体独立: 数量/速度域/仰角域/尺寸域/寿命域
            float nExF, spdLo, spdHi, elLo, elHi, szLo, szHi, lifeLo, lifeHi, alG;
            if(hvG==6u){
                nExF=20.0; spdLo=60.0; spdHi=380.0; elLo=0.25; elHi=1.20;
                szLo=10.0; szHi=30.0; lifeLo=0.20; lifeHi=0.45; alG=0.95;
            } else if(hvG==7u){
                nExF=16.0; spdLo=50.0; spdHi=170.0; elLo=0.55; elHi=1.35;
                szLo=14.0; szHi=34.0; lifeLo=0.80; lifeHi=1.50; alG=0.90;
            } else if(hvG==8u){
                nExF=32.0; spdLo=120.0; spdHi=420.0; elLo=0.35; elHi=1.50;
                szLo=6.0;  szHi=14.0; lifeLo=0.50; lifeHi=0.90; alG=0.85;
            } else {
                // 9金焰焰星: 冲击波环+金焰喷发 — #1699R8(vision实测: 尘埃14-40px
                // 渲染成白色小点, 爆裂观感弱于其余3种): 放大金焰粒子+延长喷发窗口
                nExF=30.0; spdLo=90.0; spdHi=380.0; elLo=0.05; elHi=1.10;
                szLo=20.0; szHi=52.0; lifeLo=0.40; lifeHi=1.10; alG=0.92;
            }
            int nEx = int(nExF*0.6) + int(hashG * (nExF*0.4));
            nEx = min(nEx, int(nExF));
            for(int m=0;m<34;m++){
                if(m>=nEx) break;
                uint ciG;
                if(!fwAllocChild(ciG)) break;
                float raG = fract(sin((float(idx)+float(m)*17.31)*91.173)*43758.5453);
                float rbG = fract(sin((float(idx)+float(m)*29.77)*123.456)*43758.5453);
                float rcG = fract(sin((float(idx)+float(m)*41.19)*543.21 )*876.543);
                float angG = raG*6.2831853;
                float elG = mix(elLo, elHi, rbG);
                // #1699R7 hv9冲击波环: 环面粒子(m前2/3)压低仰角→水平扩散环
                if(hvG==9u && m < nEx*2/3) elG = mix(0.04, 0.22, rbG);
                float spdG = mix(spdLo, spdHi, rcG);
                // 尺寸双峰: 陨铁碎片大(m偶数=碎片径)/其余随rc
                float szG = szLo + rbG * (szHi - szLo);
                if(hvG==6u && (m & 1) == 0) szG = szHi * (0.75 + rcG*0.25);  // 大碎片
                float lifeG = mix(lifeLo, lifeHi, rbG);
                Particle mg;
                mg.posSize = vec4(pos.x + cos(angG)*size*0.3,
                                  pos.y + size*0.35,
                                  pos.z + sin(angG)*size*0.3,
                                  szG);
                mg.velLife = vec4(cos(angG)*cos(elG)*spdG,
                                  sin(elG)*spdG,
                                  sin(angG)*cos(elG)*spdG*0.55,
                                  lifeG);
                mg.rotation = vec4(0.0, 0.0, lifeG, raG*1.2);
                mg.angVel   = vec4(0.0, seed + raG*100.0, 0.0, 0.0);
                mg.typeColor = vec4(4.0, 165.0, floor(clamp(dHueU,0.0,360.0)) + 0.96, alG);
                mg.extra = vec4(0.95, 0.0, 0.0, 0.0);           // extra.z=0 不占发射器配额
                mg.extra2 = vec4(0.0); mg.extra3 = vec4(0.0);   // #1940新槽清零
                particles[ciG] = mg;
            }
            life = 0.0;          // 走统一死亡回收
            vel = vec3(0.0);
        } else if(type==3u) {
            // === #1822(风主#8504"纸片落地不应该有反弹"): 纸片柔着陆 ===
            // 纸片本走else弹跳分支(groundBounce=max(typeBounce,uGround.y),
            // uGround.y默认0.3恒>0 → 纸落地弹跳违背轻纸物理)。纸落地=
            // 贴地短滑行静止, 不弹不消亡加速(保持寿命语义, 躺地到寿终淡出)
            vel = vec3(vel.x * 0.25, 0.0, vel.z * 0.25);
            pitchVel *= 0.4; rollVel *= 0.4; yawVel *= 0.4;
        } else if(type==8u && hvG <= 3u){
            // === 雪flake柔着陆融化 (原isLight路径同款) ===
            vel = vec3(vel.x*0.05, 0.0, vel.z*0.05);
            pitchVel = 0.0; rollVel = 0.0; yawVel = 0.0;
            life -= dt * 4.0;
        } else if(type==14u || type==15u) {
            // 独立水花/水波: 保持发射 Y, 仅阻尼水平扩散 (位置模式必须生效)
            vel.y = 0.0;
            vel.xz *= max(0.0, 1.0 - 4.0*dt);
            if(type==15u) vel = vec3(0.0);
        } else if(isLight) {
            // 轻粒子(叶/花瓣/蒲公英): 柔和着陆, 不弹跳
            vel = vec3(vel.x*0.05, 0.0, vel.z*0.05);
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
                vel = vec3(0);
            }
            life -= dt * 2.5;
        }
    }
    } // type!=13u ground
