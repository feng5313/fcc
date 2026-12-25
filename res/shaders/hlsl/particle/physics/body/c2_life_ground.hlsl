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
    // 陨石=水面爆裂+大波纹, 流光/水花回落=熄灭, 鸟/虫/火/云/烟=顶回水上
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
    float wAtC = 1.0;             // #11328 水域mask值(搁浅/大浪瞬态豁免; 1=mask内默认)
    float viewAngL = 0.0;         // 叶族mesh视角(VS meshViewAng同源)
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
            if(type <= 3u) viewAngL = angV;
            vCe = cos(angV); vSe = sin(angV);
            posScr = float2(pos.x, pos.y*vCe - pos.z*vSe);
            zScr   = pos.y*vSe + pos.z*vCe;
            vCeC = (abs(vCe) < 0.15) ? (vCe >= 0.0 ? 0.15 : -0.15) : vCe;
        }
        float wAt = waterAt3Scr(posScr);      // 海洋模式图外=岸(屏幕域)
        wAtC = wAt;   // #11328 mask值传递(搁浅/瞬态豁免区分真岸/浪谷)
        if(wAt > 0.5){
            float3 spC = oceanSurfPx(posScr, zScr);   // 水线@渲染视深
            // #11328 远场水线跌破屏底(spC.x<=groundY): 漂浮态叶(mask内)
            // 仍按漂浮处理 — floorYW钳屏底(远场透视水线贴地平线渐隐)。
            // 旧判false→瞬态豁免/搁浅链砍life(1~3.5s)=远场叶高周转
            // 死亡-重生闪现循环(波全0仍疯狂抖动的根因)。
            // 近岸带收紧(≤150px): 略跌破=浪谷瞬态仍漂浮; 深跌=真岸带
            // (发射系统近岸出生带z>1100叶固有秒死循环, 老版同样存在;
            // 浮力版让它们落水漂浮+涟漪=高频波纹乱闪, 需回归老版直死)
            bool flBeach = (type <= 3u && p.extra2.x > 0.5
                            && spC.x > groundY - 150.0);
            // #2990 漂浮器物远场: 与叶族同款豁免 — 已入水物体漂到远场水线
            // 跌破屏底时不按陆地落地(否则mid-water突然坠屏底=跳变), 钳屏底
            // 继续随波; 深跌(>150px)=真岸带走陆地链。
            bool wetFar = (type == 18u) ? (p.extra3.w > 0.5) : (p.extra2.x > 0.5);
            if(!flBeach && wetFar
               && uTypeDensityAt(min(uint(p.typeColor.x), 63u)) > 0.0
               && spC.x > groundY - 150.0)
                flBeach = true;
            if(spC.x > groundY || flBeach){   // 水线在屏底上方才成为地板
                overWater = true;
                floorYW = max(spC.x, groundY);
                surfPitchC = spC.y;
                surfDM = spC.z;
                float mHtM = oceanMinHtM(type);
                if(mHtM > 0.0){
                    float pxPerM = oceanPxPerM(surfPitchC, surfDM);
                    floorY = (max(groundY, floorYW + mHtM * pxPerM) + pos.z*vSe) / vCeC;
                } else {
                    floorY = (floorYW + pos.z*vSe) / vCeC;
                }
            }
        }
    }
    // 烟花碎片落水熄灭 (#9888): 自管物理块在c2后运行, 此处先判水线(屏幕域)
    if(type == 13u && overWater && posScr.y < floorYW){
        float pxMfw = particlePxPerM();
        emitParticleImpact(13u, 0u, 0u, size,
                           max(size * (uCollision2.x / 1080.0), 1.0),
                           pxMfw, typeMassSlider(13u, p.extra.y),
                           length(vel) / max(pxMfw, 1e-3),
                           oceanHitUV(posScr, floorYW), 2.0);
        life = 0.0;
    }
    // 闪电体积整体保持水上 (#9888): 螺栓quad体积底=中心-size·sS·0.45
    if(type == 9u && overWater){
        float boltBot = size * screenScale * 0.45;
        if(posScr.y - boltBot < floorYW)
            pos.y = (floorYW + boltBot + pos.z*vSe) / vCeC;
    }
    // 烟花自管物理/寿命, 禁地面阻尼毁掉 rollVel(gravity)/pitchVel(decay)
    // 鱼群(t6)禁地面交互 — 域边界由游泳块管理(固定位置水下域)
    // #2412 3D浮力物体密度(原始类型id查表; 0=禁用, 内置类型恒0零回归)
    float buoyRhoT = uTypeDensityAt(min(uint(p.typeColor.x), 63u));
    // #2605 per-variant密度覆盖: varParams user.x(如"器物"按物种真实密度:
    // 木箱0.55上浮/瓷瓶2.4下沉/球0.15高浮) — 仅类型已声明密度(域门控,
    // user通道默认0=零回归; 纸片等lua注入消费user的类型不受影响)
    if(buoyRhoT > 0.0){
        uint tyBV = min(uint(p.typeColor.x), 63u);
        int tbBV = uTexBaseAt((int)tyBV);
        if(tbBV >= 0){
            uint vvBV = uint(clamp(p.typeColor.y - float(tbBV), 0.0, 255.0));
            float rhoBV = varParams[tyBV * 1024u + vvBV * 4u + 3u].x;
            // 边界修复(#2990): setDensity合法域含0.05(器物油桶/足球/网球声明
            // 0.05"高浮"), 旧 `> 0.05` 把这批变体踢回类型级密度(0.5)=高浮物
            // 半浸没; 改 >= 与CPU域一致(user通道默认0仍被排除, 零回归)。
            if(rhoBV >= 0.05) buoyRhoT = rhoBV;
        }
    }
    // === #2990 船体几何(t23变体包围盒, 局部单位域 = rx,yMin,yMax,rz) ===
    // 吃水/排水按真实mesh尺寸(瓶子/木箱/球各不相同); 无表(导入模型等)回退
    // 单位盒等效(≈旧球近似, 零回归)。竖直投影含pitch/roll, 与VS旋转链同源。
    // 世界尺度k与CPU/b2同源(#2720: 重力=980×k, k=图片渲染高/1000) — 浮力与
    // 扶正驱动必须同×k, 否则平衡吃水 u=ρ×k = 放大图片沉水/缩小图片上浮(#15218)。
    float worldK = (uWorldScale.x > 0.0) ? uWorldScale.x
                 : (uImgContent.w > 1.0) ? (uImgContent.w / 1000.0)
                 : (max(uCollision.w, uCollision2.x) / 1000.0);
    // 尺度须与VS绘制同源: worldPos = pos + rp*size*(RT高/1080) (beh17/18 persp=1)。
    // 物理域 screenScale=max(w,h)/1080 在横幅图下比VS大 w/h 倍(≈1.5) → 船体被放大
    // = 吃水恒偏深(放大图片沉水/缩小上浮的另一半根因, #2990风主#15218)。
    float hullScalePx = max(size * (uCollision2.x / 1080.0), 1.0);
    float4 hullB = float4(0.5, -0.5, 0.5, 0.5);
    if(buoyRhoT > 0.0){
        uint tyHB = min(uint(p.typeColor.x), 63u);
        int tbHB = uTexBaseAt((int)tyHB);
        if(tbHB >= 0){
            uint vvHB = uint(clamp(p.typeColor.y - float(tbHB), 0.0, 255.0));
            float4 hT = hullOf(tyHB, vvHB);
            if(hT.z > hT.y) hullB = hT;
        }
    }
    // 排水/吃水按**未倾侧**船体: 小倾角下排水体积近不变, 而姿态(pitch/roll)每帧
    // 随波扶正会改变竖直投影高 → 与垂荡形成正反馈 = 乒乓式持续快速震荡(风主#15218-2)。
    float3 hullVB = hullVertBox(hullB, hullScalePx, 0.0, 0.0);
    float hullBottom = posScr.y + hullVB.x - hullVB.y;   // 未倾侧船体最低点(浮力)
    // 触水最低点跟VS姿态: 器物 extra2.xy+roll, 叶族 pitch/roll+视角
    float hullBottomEvt = hullBottom;
    if(buoyRhoT > 0.0){
        float pitO = (type == 18u) ? p.extra2.y : pitch;
        float yawO = (type == 18u) ? p.extra2.x : 0.0;
        float hullLow = orientedHullLowestY(hullB, pitO, yawO, roll);
        if(overWater){
            float meshLowO = meshContactLowestY(uint(p.typeColor.x), p.typeColor.y,
                                                pitO, yawO, roll, 0.0, false);
            if(meshLowO < 1e8) hullLow = meshLowO;
        }
        hullBottomEvt = posScr.y + hullLow * hullScalePx;
    }
    float leafMul = 1.0;
    if(type == 2u){
        leafMul = 2.5;
        if(p.typeColor.y >= 28.0 && p.typeColor.y <= 30.0) leafMul *= 1.5;
    }
    float leafScale = max(size * leafMul * (uCollision2.x / 1080.0), 1.0);
    float leafLowU = orientedLowestY(1.0, 1.0, 0.55, pitch, roll, viewAngL);
    if(type <= 3u && overWater){
        float meshLowL = meshContactLowestY(uint(p.typeColor.x), p.typeColor.y,
                                            pitch, 0.0, roll, viewAngL, true);
        if(meshLowL < 1e8) leafLowU = meshLowL;
    }
    float leafLow = leafLowU * leafScale;
    float leafHalfH = max(-leafLow, 2.0);
    float leafBotScr = posScr.y + leafLow;
    // === #2605 器物碎裂(#12304重做/#12349修复): 破损滑条(vfxB)≥0.999 →
    // 母体分裂为真实切割碎片(per-variant mesh自动切割, CPU splitArtifactMesh) ===
    // #12349风主三则修复:
    //  · 只碎一次: 碎片持发射器配额(extra.z=1+emitterAlive加一) — 母体亡
    //    释放1配额但碎片占6 → cs_emit配额闸住补发, 碎片全消亡才重生; 新生
    //    母体出生即≥0.999=按完整状态碎裂(dmgPrev=0), 每母体恰一次无连发。
    //  · 对齐当前位置: 碎片出生位=母体位+R(yaw,pitch)·质心偏移×size×
    //    screenScale(旋转链与VS mesh域轨道相机逐字同源行向量序) — 各片
    //    拼合=母体原位完整形态; 尺寸=母体尺寸(piece几何=原物局部坐标)。
    //  · 组成当前状态: 前值(上帧破损, extra2.z存档; b1q/c2未碎帧维护)分档
    //    <0.8全片 / [0.8,0.9)缺piece0 / [0.9,0.99)缺piece0+1(VS缺片档同源)
    //    / ≥0.99(重度破损staging)=完整全片(风主令)。
    // 碎片=独立物理实体: 沿自身质心方向分离+上抛+翻滚, 自由落体/落地停驻/
    // 按材质浮沉; texIdx=fragBase+artVar*6+piece(60变体域, 碎片mesh=母体
    // piece几何+断面cap, 纹理=母体器物纹理)。
    // 球类(artVar≥8)不碎裂(#12304风主: 泄气变瘪走VS形变, 母体存活)。
    // 碎裂哨兵=user.y∈[100,164)(=100+碎片类型id; 常规lua user值<64零误触,
    // 碎片自身user.y=质心偏移∈(-1,1)不触发=无递归); 空片=user.yzw=99哨兵。
    if(type == 18u && buoyRhoT > 0.0 && life > 0.0){
        int emIdSh = int(p.extra.y);
        float dmgSh = -1.0;
        if(emIdSh >= 0 && emIdSh < uEmitterWindCount)
            dmgSh = emitters[emIdSh].velParams.y;   // vfxB=破损
        if(dmgSh >= 0.999){
            uint tySh = min(uint(p.typeColor.x), 63u);
            int tbSh = uTexBaseAt((int)tySh);
            if(tbSh >= 0){
                uint vvSh = uint(clamp(p.typeColor.y - float(tbSh), 0.0, 255.0));
                float4 usrSh = varParams[tySh * 1024u + vvSh * 4u + 3u];
                if(usrSh.y >= 100.0 && usrSh.y < 164.0
                    && usrSh.z >= 0.0 && usrSh.z < 16.0
                    && vvSh != 1u && vvSh != 6u && vvSh < 8u){   // 变瘪类(易拉罐1/油桶6/球8/9)不碎裂走morph
                    int fragTy = int(usrSh.y - 100.0 + 0.5);
                    int fragBase = uTexBaseAt(fragTy);
                    if(fragBase >= 0){
                        float dmgPrev = clamp(p.extra2.z, 0.0, 1.0);
                        bool fullSet = (dmgPrev >= 0.99);
                        float yawS = p.extra2.x, pitS = p.extra2.y;
                        float cyS = cos(yawS), syS = sin(yawS);
                        float cpS = cos(pitS), spS = sin(pitS);
                        [loop] for(int ms = 0; ms < 6; ms++){
                            float4 usrP = varParams[fragTy * 1024u
                                      + (vvSh * 6u + uint(ms)) * 4u + 3u];
                            if(usrP.y > 50.0) continue;   // 空片哨兵99
                            bool visP = fullSet
                                || (ms == 0 ? (dmgPrev < 0.80)
                                            : (ms == 1 ? (dmgPrev < 0.90)
                                                       : true));
                            if(!visP) continue;
                            uint ciSh;
                            if(!fwAllocChild(ciSh)) break;
                            float raS = frac(sin((float(idx)+float(ms)*13.37)*91.17)*43758.5453);
                            float rbS = frac(sin((float(idx)+float(ms)*27.19)*123.456)*876.543);
                            float rcS = frac(sin((float(idx)+float(ms)*39.53)*543.21)*987.654);
                            // 质心偏移→世界(母体姿态Rx·Ry行向量链, VS同源)
                            float3 offP = usrP.yzw;
                            float3 o1 = float3(offP.x,
                                               offP.y * cpS + offP.z * spS,
                                               -offP.y * spS + offP.z * cpS);
                            float3 o2 = float3(o1.x * cyS - o1.z * syS,
                                               o1.y,
                                               o1.x * syS + o1.z * cyS);
                            float3 sepD = o2;
                            float slS = length(sepD);
                            sepD = (slS > 1e-4)
                                ? sepD / slS
                                : float3(cos(raS * 6.2832), 0.0,
                                         sin(raS * 6.2832));
                            float spdS = 45.0 + rbS * 50.0;
                            // #12360 碎片寿命=继承母粒子剩余寿命(风主令)
                            float lifeS = max(life, 0.5);
                            Particle sg;
                            sg.posSize = float4(
                                pos + o2 * size * screenScale, size);
                            sg.velLife = float4(
                                vel.x * 0.72 + sepD.x * spdS,
                                vel.y * 0.72 + 30.0 + rcS * 45.0
                                              + sepD.y * spdS * 0.35,
                                vel.z * 0.72 + sepD.z * spdS,
                                lifeS);
                            sg.rotation = float4(0.0, 0.0, lifeS,
                                                 (raS - 0.5) * 4.0);
                            sg.angVel = float4((rbS - 0.5) * 8.0,
                                               rbS * 1000.0, 0.0,
                                               (rcS - 0.5) * 10.0);
                            sg.typeColor = float4((float)fragTy,
                                float(fragBase) + float(vvSh) * 6.0 + float(ms),
                                0.0, 1.0);
                            sg.extra = float4(p.extra.x, p.extra.y,
                                              1.0, 0.0);   // extra.z=1持配额
                            sg.extra2 = float4(yawS, pitS, 0.0, 0.0);
                            sg.extra3 = float4(0.0, 0.0, 0.0, 0.0);
                            particles[ciSh] = sg;
                            if(emIdSh >= 0 && emIdSh < 64)
                                InterlockedAdd(
                                    counters[0].emitterAlive[emIdSh], 1u);
                        }
                        // 碎裂冲击涟漪(水面处) — #2605风主令: 完全复用鼠标
                        // click/冰雹参数链, radius/strength由CPU消费端
                        // (main_dx11 kind==2)镜像rp滑条覆写, GPU只传位置
                        if(overWater && hullBottomEvt <= floorYW){
                            float pxMsh = particlePxPerM();
                            float vMsh = abs(vel.y) / max(pxMsh, 1e-3);
                            emitParticleImpact(uint(p.typeColor.x), 0u, 0u, size,
                                               hullScalePx, pxMsh,
                                               typeMassSlider(uint(p.typeColor.x), p.extra.y),
                                               max(vMsh, 0.5),
                                               oceanHitUV(posScr, floorYW), 2.0);
                        }
                        life = 0.0;   // 母体消亡(统一死亡回收)
                        vel = float3(0.0, 0.0, 0.0);
                    }
                }
            }
        } else if(dmgSh >= 0.0){
            // #12349 前值存档(未碎裂存活帧): 碎裂帧按上帧状态选片
            p.extra2.z = clamp(dmgSh, 0.0, 1.0);
        }
    }
    if(type!=13u && type!=6u){
    if(type==7u){
        if(pos.y < floorY){
            pos.y = floorY;
            life = 0.0;
            p.extra.w = 0.0;
            vel = float3(0.0, 0.0, 0.0);
        }
    } else if(type <= 3u && p.extra2.x > 0.5 && uOceanAlignA.x > 0.5
              && !overWater && pos.y > floorY && wAtC < 0.5){
        // === #9951/#9954 搁浅: 曾漂浮的叶/瓣/蒲/纸漂出水mask(斜边/岸线) ===
        // #11328 风主令: 边缘不卡住不堆积 — 冻结y+水平阻尼+**快速淡出销毁**
        // (1~1.6s VS deathScale平滑缩没; 旧版钉静水线躺岸到租约尽=堆积,
        // 且mask翻转时钉线丢bob=跳跃)。
        // #11328 大浪迟滞: 仅mask真失效(wAtC<0.5=真出水域)才搁浅 —
        // 远场水线瞬跌屏底=浪谷瞬态(overWater假翻转), 误搁浅=边缘叶
        // 帧间几百px乒乓跳跃根因; 浪谷叶走162行进水带继续漂浮。
        vel.y = 0.0;
        vel.x *= max(0.0, 1.0 - 2.5 * dt);
        vel.z = 0.0;
        p.extra2.x = 2.0;   // 搁浅终态
        life = min(life, 4.0 + seedB * 3.0);   // 缓淡出(不堆积不闪跳: 高频周转=抖动观感根因之一)
    // #9971: 已漂浮叶族(extra2.x>0.5)恒进水交互 — 随波漂移使水线floorYW
    // 持续下降, 旧"pos.y<floorY穿透"判定在下降水线上大量翻false → 漂浮
    // 钉线帧间失联 → 重力自由坠-再钉线循环 = 落水后上下快速跳动(实测
    // w3浮叶半秒坠50px再钉, 周期振荡)。漂浮态每帧强制钉线, 穿透判定
    // 仅服务首次落水(未漂浮者)与其他类型。
    // #2412 3D浮力物体(register_type{density=ρ})在水面附近(水线上方2.5r带)
    // 持续进块 — 穿透判定单帧触发会让浮/沉物体在块内外乒乓(帧率级抖动);
    // 带内恒进=块体浮力连续模拟, 高位(空中抛物线)自然回落通用物理。
    } else if(pos.y < floorY
              || (type <= 3u && p.extra2.x < 0.5 && overWater
                  && leafBotScr <= floorYW + max(leafHalfH, 16.0))
              || (type <= 3u && p.extra2.x > 0.5 && overWater)
              || (buoyRhoT > 0.0 && overWater
                  && hullBottomEvt < floorYW
                     + max(hullVB.y * 1.5, size * screenScale))) {
        // 雪雹家族分流: hv6-9陨石触地爆裂 / hv0-3雪flake融化着陆
        uint hvG = uint(clamp(p.typeColor.y - 82.0, 0.0, 9.0));
        // 陨石爆裂(陆地/水面同链): 水面在波线上爆+大波纹, 陆地在屏底爆
        if(type==8u && hvG >= 6u){
            pos.y = floorY;
            if(overWater){
                float pxMm = particlePxPerM();
                float vMm = length(vel) / max(pxMm, 1e-3);
                emitParticleImpact(8u, hvG, 0u, size,
                                   max(size * (uCollision2.x / 1080.0), 1.0),
                                   pxMm, typeMassSlider(8u, p.extra.y), vMm,
                                   oceanHitUV(posScr, floorYW), 3.0);
            }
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
            // 流光迸射群视觉=自发光亮烟, 夜间过亮; 熔岩/星尘/金焰为熔融/
            // 光尘/火焰语义, 保留发光流光渲染。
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
                // 乘昼夜/天气光照); 其余变体=炽热余烬(t4/slot165, 自发光豁免)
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
                // 速度清零+**快速淡出销毁**(#11328 风主令: 边缘不卡住不堆积;
                // 钉线含bob平滑值 extra2.z = 与漂浮弹簧位连续过渡不跳变,
                // 旧版mask翻转钉平面水线丢bob=bob量级跳跃根源)
                pos.y = (floorYW + p.extra2.z + pos.z * vSe) / vCeC;
                vel = float3(0.0, 0.0, 0.0);
                pitchVel = 0.0; rollVel *= 0.5; yawVel = 0.0;
                life = min(life, 4.0 + seedB * 3.0);   // 缓淡出(幂等收紧)
            } else if(type <= 3u){
                // 落叶/花瓣/蒲公英/纸片: 落水涟漪 + 随波漂浮 + 展平 + 租约内浸没消亡
                bool firstW = (p.extra2.x < 0.5);
                float vFallL = abs(vel.y);
                float pxPerML = oceanPxPerM(surfPitchC, surfDM);
                float surfL = floorYW;
                float2 iuvL = posScr * uOceanAlignC.xy + uOceanAlignC.zw;
                float4 sL = oceanSurfAt(iuvL);
                if(sL.w >= 0.0) surfL = floorYW + sL.r * pxPerML;
                bool leafWait = firstW && (leafBotScr > surfL);
                if(firstW && !leafWait){
                    p.extra2.x = 1.0;      // 浮态标记(c1停翻滚扭矩)
                    p.extra2.w = time;     // #2551 落水时刻(VS展平动画起点: 报纸V折+静态bend平滑摊平)
                    life = min(life, 7.0 + seedB * 9.0);  // 漂浮租约(无限寿命也消亡=防水面积累)
                }
                if(!leafWait){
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
                    // vT钳[0.72上限]: 水面多边形常画超出图底(v>1), 逆投影
                    // z*会钉到图外不可见; 且近底带水线随z穿出RT底(#9971跳变源)
                    // — 重采样目标收紧到水域中部(0.84仍落近岸=全池叶漂向
                    // 搁浅带高周转, #11328 抖动链一环)
                    float vT = lerp(uFishPerspSpan.x,
                                   min(uFishPerspSpan.y, 0.72),
                                   frac(seed * 5.137));
                    float pcT = oceanPitchFromV(vT, oceanAnchorV(), uOceanAlignB.y);
                    float sT = sin(pcT);             // <0(水域在地平线下)
                    float dMT = (sT < -0.02) ? (-uOceanAlignA.y / sT) : 1e9;
                    p.extra2.y = clamp(uOceanAlignA.w
                                       - dMT / max(uOceanAlignA.z, 1e-7),
                                       -uOceanAlignA.w * 0.50,
                                       uOceanAlignA.w * 0.62);
                }
                // 随波起伏: 解析涌浪(幅度∝pxPerM·波高, 全GPU无FFT场近似) + GL交互波场
                float pxPerM = oceanPxPerM(surfPitchC, surfDM);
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
                // === #10284/#11328 波面信息图=水面权威 (两模式通用) ===
                // R=真实波面高度贴面(grid+FFT主/细节+交互波叠加+岸坡截断,
                // 与屏幕所见同源); G,B=浮力方向倾斜(叶贴浪)。
                // #11328 风主令: 叶族严格跟随海洋grid波浪起伏 — 图采样不再
                // 限水流模式: 随波模式旧用解析正弦与屏幕grid波面不同步,
                // 波浪下降时目标线不动→弹簧拉不动→浮空后自由落体下追
                // (根因)。图有效即权威, mask外/无图回退解析涌浪。
                // #10287 风主令(流模式): 图片边界不得阻挡 — 顺流出图
                // (uv出±0.03裕量)即销毁; 随波模式出图回退解析不销毁,
                // 岸线由搁浅链接管(overWater翻false→#9954钉定不跳变)。
                float buoyNX = 0.0, buoyNZ = 0.0;
                bool surfMapOk = false;
                {
                    float2 iuvL = posScr * uOceanAlignC.xy + uOceanAlignC.zw;
                    bool oobL = (iuvL.x < -0.03 || iuvL.x > 1.03 ||
                                 iuvL.y < -0.03 || iuvL.y > 1.03);
                    if(oobL && uOceanAlignD.w > 0.5){
                        life = 0.0;   // 顺流出图: 销毁回收(仅流模式)
                    } else if(!oobL){
                        float4 sInfo = oceanSurfAt(iuvL);
                        if(sInfo.w >= 0.0){   // 水面有效: 真实波高+浮力贴面
                            bob = sInfo.r * pxPerM;
                            buoyNX = sInfo.g;
                            buoyNZ = sInfo.b;
                            surfMapOk = true;
                        }
                        // 图内mask外: 不改bob(回退解析), 搁浅链接管
                    }
                }
                // #10287 跳变根治 + #11328 抖动根治: bob 时间低通滤波。
                // 波面图R含FFT细节级联(1~3m波长)+flowOff平流(波场以流速
                // 移动) + 交互波涟漪(1~2Hz高频) → 叶下波峰以~2.5Hz穿过,
                // 近处pxPerM大时幅度被放大到±100~300px = 弹簧忠实追踪
                // 高频目标=胡乱抖动(薄片对毛细波物理不响应)。图模式
                // 2.5/s低通(时间常数400ms): 1~2Hz涟漪衰减到~10%(±1px不
                // 可见), <0.3Hz主浪全通过(严格跟随波浪起伏和移动);
                // 兼滤mask边缘图↔解析源切换跳变。解析回退25/s(平滑
                // 正弦无高频, 旧观感)。
                p.extra2.z += (bob - p.extra2.z)
                            * min(1.0, (surfMapOk ? 2.5 : 25.0) * dt);
                bob = p.extra2.z;
                // === #2412 波面垂直速度 (弹簧阻尼参考速度源) ===
                // #11328 风主令: 不自建FFT计算流程 — 图模式bob已低通,
                // 弹簧阻尼用静水衰减(vWaveY=0)即可稳定追踪; 解析回退
                // (无图mask外)保留解析求导。
                float vWaveY = 0.0;
                if(!surfMapOk){
                    float dbob = (cos(time * 1.15 + pos.x * 0.011 + seed * 6.28) * 0.62 * 1.15
                                + cos(time * 1.90 + pos.x * 0.006 - seed * 4.19) * 0.38 * 1.90)
                               * ampPx;
                    vWaveY = clamp(dbob, -180.0 * screenScale, 180.0 * screenScale);
                }
                // 末期浸没下沉(最后3s最多6px, 淡出即沉没观感)
                float sink = (1.0 - clamp(life * 0.333, 0.0, 1.0)) * 6.0 * screenScale;
                // #9951 深度缓漂到重采样目标(extra2.y): 摊开期间y=f(z)随之
                // 平滑滑动(落点→漂浮位=水流携带观感), 帧间连续无跳变
                pos.z += (p.extra2.y - pos.z) * min(1.0, 0.6 * dt);
                // #9964 随波漂移: 方向=云风向, 速度=波速 — x=屏幕px/s(峰波
                // 相速·pxPerM), z=RT深度px/s(÷A.z m/px; 世界+z远处=RT z减小
                // 故取负); 静风D.xy=(0,0)自然零漂移; 保留小幅轨道摆动(自然漂浮感)
                // #10284 水流模式(D.w≥0.5): 方向=水流方向, 速度=流速
                // (真实输运; D.xy=流向单位, D.z=flowSpeed m/s)
                // #2412 真实浮力: 漂移=水流对浮体的一阶拖拽(动量守恒) —
                // 旧版每帧硬置速度(零惯性), 现从当前速度平滑追踪到流速
                // #2551 风主令: 落叶/花瓣/纸片(t0/1/3)落水**完全跟随水流
                // 速度**(两模式全速+8/s快锁, 配b3/b4水平外力豁免=速度
                // 精确=流速); 轻飘物蒲公英(t2)落水半速随流(0.5×)+4/s
                // (轻飘体感, 风力照常作用)
                float driftMul = (type == 2u) ? 0.5 : 1.0;
                float followK  = (type == 2u) ? 4.0 : 8.0;
                float flowVX = uOceanAlignD.x * uOceanAlignD.z * driftMul * pxPerM
                             + sin(time * 0.5 + seed * 7.0) * 3.0 * screenScale;
                // #2412/#11328 水流跟随方向链(鱼系#2210同源裁定):
                // flowDir 0°=+Z画面深处(weather_system.h) → D.y=cos正
                // → 波峰沿世界+z=图顶移动(ps xzS=xz-flowOff) → 鱼系
                // flowPx3.y=+D.y(鱼y正=图顶/远处) — 而RT深度z大=近
                // (c2: z*=A.w-dMT/A.z, 图底近处dMT小z大) → 图顶=z减小
                // → 叶flowVZ取负(向远处=图顶随流, 与鱼/波峰三方同向)
                float flowVZ = -uOceanAlignD.y * uOceanAlignD.z * driftMul
                              / max(uOceanAlignA.z, 1e-6);
                vel.x += (flowVX - vel.x) * min(1.0, followK * dt);
                vel.z += (flowVZ - vel.z) * min(1.0, followK * dt);
                // #9971 近岸停驻(随波模式): 水线随z向近漂移持续下沉, 穿出RT底时
                // overWater翻false→搁浅/地面分支边界都不命中→1帧自由落体
                // →地面isLight快速消亡→slot循环重生 = 固定位置上下快速跳动
                // (实测w3浮叶钉-352死循环)。近底带内z向近分量平滑衰减:
                // 浮叶聚在近岸带稳定漂浮到租约淡出(岸线堆积观感)。
                // #11328 风主令: 近岸带不堆积 — 聚集带内租约收紧(≤3.5s淡出)。
                // #10287 流模式跳过: 顺流出图销毁, 边界不得阻挡
                float rtHL = uCollision2.x * 0.5;
                if(uOceanAlignD.w < 0.5 && vel.z > 0.0){
                    float shoreK = smoothstep(-rtHL + 24.0, -rtHL + 72.0, floorYW);
                    vel.z *= shoreK;
                    if(shoreK < 0.98)   // 已进近岸衰减带: 缓淡出防堆积
                        life = min(life, 5.0);
                }
                p.extra2.y += vel.z * dt;  // 重采样目标同步漂移(防缓漂拉回)
                // === #2412/#11328 叶族贴面: 一阶位置松弛(准静态运动学绑定) ===
                // 旧弹簧-阻尼(ω45半隐式欧拉)在饱和段欠阻尼+帧率抖动下失稳
                // =y±14px高频振荡(目标waterY稳定1.9px, 实测|dy|≫|dwY|)。
                // 薄片物理ω≈233超帧率=准静态贴水 — 一阶松弛无条件稳定
                // (k·dt钳1, 任意帧率): k=20/s滞后50ms贴面; 波浪起伏由bob
                // 低通(2.5/s)主导频率响应, 本处只做贴面速率。
                {
                    float yScr = pos.y * vCe - pos.z * vSe;   // 当前屏幕y
                    // #11328 吃水2.5px(半浸没贴面 — 浮空感根修: 叶缘沉入
                    // 波面而非骑在波面之上)
                    float dEq = 2.5 * screenScale * (0.7 + seedB * 0.6);
                    float waterY = floorYW + bob - sink - dEq;
                    float kRelax = 20.0;
                    float kDt = min(1.0, kRelax * dt);
                    yScr += (waterY - yScr) * kDt;
                    // 浸没上限: 叶厚级(最多沉 8px·screenScale)
                    yScr = max(yScr, waterY - 8.0 * screenScale);
                    pos.y = (yScr + pos.z * vSe) / vCeC;   // 逆Rx落地(平面域)
                    vel.y = (waterY - yScr) * kRelax * vCe; // 速度=松弛速度(一致性)
                }
                if(firstW && floorYW > groundY + 30.0 && leafBotScr <= surfL + 1.0){
                    float pxMl = particlePxPerM();
                    float vMl = vFallL / max(pxMl, 1e-3);
                    emitParticleImpact(type, 0u, 0u, size,
                                       max(size * (uCollision2.x / 1080.0), 1.0),
                                       pxMl, typeMassSlider(type, p.extra.y),
                                       vMl, oceanHitUV(posScr, floorYW), 1.0);
                }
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
                }
            } else if(type == 8u && hvG <= 3u){
                life = 0.0;
                vel = float3(0.0, 0.0, 0.0);
            } else if(type == 8u && hvG <= 5u){
                if(frac(seed * 17.173 + p.typeColor.y * 0.37) < 0.01){
                    float pxMh = particlePxPerM();
                    emitParticleImpact(8u, hvG, 0u, size,
                                       max(size * (uCollision2.x / 1080.0), 1.0),
                                       pxMh, typeMassSlider(8u, p.extra.y),
                                       length(vel) / max(pxMh, 1e-3),
                                       oceanHitUV(posScr, floorYW), 2.0);
                }
                pos.y = (floorYW + pos.z*vSe) / vCeC;
                life = 0.0;
                vel = float3(0.0, 0.0, 0.0);
            } else if(type == 14u){
                life = 0.0;
                vel = float3(0.0, 0.0, 0.0);
            } else if(type == 15u) {
                // 独立水波环: 保持发射 Y(贴波面), 仅阻尼水平扩散
                vel.y = 0.0;
                vel.xz *= max(0.0, 1.0 - 4.0*dt);
                vel = float3(0.0, 0.0, 0.0);
            } else if(buoyRhoT > 0.0){
                // === #2990 船体浮力 (真实mesh包围盒排水 + 足迹平均波面 + 姿态随波) ===
                // 取代 #2412 球近似: 浸没比=物体实际底部/顶部↔局部波面占比,
                // 平衡终态 u=ρ ⇒ 吃水=ρ×船高(木半浸/瓷全沉, 各器物各不相同);
                // 足迹5点平均波面=空间低通(滤除短于船体的FFT细节波/涟漪 — 旧版
                // 大物体忠实跟随毛细波乱跳根因); 姿态向平均波面坡度扶正(大物
                // 迟钝)+风致微摇, roll经rotation.x由VS beh17/18消费。
                // 水阻力(线性+二次·浸没比, #12359口径)/随流拖拽/附加质量同库。
                float pxPerM_B = oceanPxPerM(surfPitchC, surfDM);
                float2 iuvB = posScr * uOceanAlignC.xy + uOceanAlignC.zw;
                float halfVH = max(hullVB.y, 1.0);
                // 足迹低通下限18px: 小器物(屏幕高25~50px)若只按自身尺度取样,
                // 会忠实追逐FFT毛细波/涟漪 → 逐帧高频升沉(乒乓观感的一部分)。
                float tapPx = max(hullB.x * hullScalePx, max(halfVH, 18.0) * 0.8);
                float4 hsB = buoyHullSurf(iuvB, tapPx * uOceanAlignC.xy, pxPerM_B);
                float waterYB = floorYW + (hsB.w > 0.5 ? hsB.x : 0.0);
                float2 nB = (hsB.w > 0.5) ? float2(hsB.g, hsB.b) : float2(0.0, 0.0);
                // #2990 事件触发的真实接触波面: 中心tap波高(含波谷负值)。
                // 平均波面(浮力稳定用)在波谷上方 → uSub提前>0 = 器物未碰
                // 可见水面就发沫/涟漪(风主"还没落水就出现泡沫"); 表面扰动
                // 源必须接触真实自由面(波谷也是水面)。无效区r=0回退平面水线。
                float surfReal = floorYW;
                if(hsB.w > 0.5) surfReal = floorYW + oceanSurfAt(iuvB).r * pxPerM_B;
                float uSubEvt = clamp((surfReal - hullBottomEvt) / max(hullVB.z, 1e-3), 0.0, 1.0);
                // #2990 离面复位入水哨兵: 漂浮物被浪抛离真实波面(uSubEvt=0)
                // → 复位, 落回再发一次入水冲击(物理: 每次穿越自由面=一次
                // 冲击)。必须在 bf.w>0 块外(离面时 uSub=0→bf.w=0, 块内=死码)
                // 且抛高超带物体落回带内首帧(uSubEvt 仍=0)也先复位 → 接触
                // 瞬间走首次入水链。==1.0精确匹配浮体哨兵(轨道17/18带小数/
                // 搁浅2.0/内置类型不进浮力块, 均不受影响)。
                float surfVel = 0.0;
                if(p.extra2.w != 0.0)
                    surfVel = (surfReal - p.extra2.w) / max(dt, 1e-4);
                // 离面超过船体高度1/4且正在离开波面才清入水哨兵
                float leaveGap = max(8.0, hullVB.z * 0.25);
                bool leftSurf = hullBottomEvt > surfReal + leaveGap && vel.y > surfVel;
                if(type == 18u){
                    if(p.extra3.w > 0.5 && leftSurf)
                        p.extra3.w = 0.0;
                } else if(p.extra2.x == 1.0 && leftSurf)
                    p.extra2.x = 0.0;
                // #11328 远场法线防护: 512²图远行量化+岸坡截断 → 法线可病态
                // 近水平(nUpY<0.3浮力被侧倾困水底); 水平幅度钳≤0.6(nUpY≥0.8)
                float nBL = length(nB);
                if(nBL > 0.6) nB = nB * (0.6 / nBL);
                // 浸没比: 船体竖直跨度被局部波面覆盖的比例(底部↔顶部)
                float uSub = clamp((waterYB - hullBottom) / max(hullVB.z, 1e-3),
                                   0.0, 1.0);
                // 相对水速: 流向屏幕x px/s + RT深度z px/s (随波模式×0.5同叶族
                // driftMul语义; z分量÷A.z m/px不乘pxPerM — 量纲同叶族vel.z;
                // #11328: RT深度z大=近, 世界+z=图顶=远 → 取负顺流)
                float cFl = max(uOceanAlignD.z, 0.0)
                          * ((uOceanAlignD.w > 0.5) ? 1.0 : 0.5);
                float driftFar = saturate((pxPerM_B - 1.0) * 0.5);
                float3 vFlow = float3(uOceanAlignD.x * cFl * pxPerM_B, 0.0,
                                      -uOceanAlignD.y * cFl * driftFar
                                      / max(uOceanAlignA.z, 1e-6));
                float nUpY = sqrt(max(1.0 - dot(nB, nB), 0.0));
                // #3483: 浮力沿反重力轴(buoyHullAccel内修正, 阿基米德方向),
                // 波面法线nB仅供下方姿态随波(tgtR/tgtP)与near-field倾斜消费
                float4 bf = buoyHullAccel(uSub, buoyRhoT, vel - vFlow,
                                          kBuoyG * worldK, hullVB.z, dt);
                if(bf.w > 0.0){
                    vel += bf.xyz * dt;
                    // === #2990 落水波真实物理参数(风主#15218-2/20:25"按真实物理+
                    // 大部分看不出效果") ===
                    // pxPerM_B=该深度px/m → 足迹半径/全高/体积(m); 质量 m=ρ·1000·V;
                    // 落速 v=|vel.y|/pxPerM_B。
                    // σ=器物足迹与**高度场可分辨下限**取大(0.45m≈7texel@res1024,
                    // dx11ripples 权威口径"σ≥8texel 模拟可分辨"): 旧σ=足迹原值 →
                    // 啤酒瓶0.065m=1texel针尖注入 → 数值噪声 = 水波形态混乱根因;
                    // 次网格小源用**同能量等效已解析源**(能量守恒, 波长升到网格
                    // 尺度) — 数值物理标准做法, 大器物σ=足迹不变(波环与器物同尺)。
                    // crater振幅 a=½mv²/(ρw·g·πσ²)(动能→重力波, σ=已解析半径)。
                    // 强度映射: 真实a跨3个数量级(瓶~0.003m/木箱~0.19m), 线性归一
                    // →小器物1/10以下完全不可见(风主"大部分看不出效果"); 开方压缩
                    // **保物理序**(更重/更快→更强)同时抬小端到可感知(感知标定,
                    // 非伪造: 排序与比例关系保持)。
                    float pxM = particlePxPerM();
                    float hullRwM = hullB.x * hullScalePx / pxM;
                    float hullHyM = (hullB.z - hullB.y) * hullScalePx / pxM;
                    float hullRzM = hullB.w * hullScalePx / pxM;
                    float volM3 = max(2.0 * hullRwM * hullHyM * 2.0 * hullRzM, 1e-5);
                    // #3012 相对波面垂速(竖条纹根修): 波面速度=上帧存档差分
                    // (extra2.w=type5器物块空闲槽: 纸片w/鱼w均不进本块; 17/18
                    // 轨道只用x/y)。物理: 稳态随波漂浮(相对速度≈0)不辐射表面
                    // 波, 只有相对波面显著升沉(波峰抛落/入水冲击)才辐射 —
                    // 旧门=绝对垂速, 漂浮物随浪起伏恒>0.2 → 恒发事件,
                    // 波源沿水流漂移路径排串 = 水面竖条纹根因。首帧存档
                    // 哨兵(extra2.w出生=0)时surfVel=0 → vRel=|vel.y|(旧语义)。
                    p.extra2.w = surfReal;
                    float vRelMs = abs(vel.y - surfVel) / pxM;
                    float vDownMs = max(surfVel - vel.y, 0.0) / pxM;
                    float sigM = max(hullRwM, 1e-3);
                    float massKgB = buoyRhoT * 1000.0 * volM3;
                    float ampM = min(impactAmpM(massKgB, vRelMs, sigM),
                                     max(2.0 * sigM, 0.02));
                    // 首次入水: slamming强吸收 + 随机朝向 + 涟漪(物理参数)
                    // #2990 uSubEvt门: 真实接触波面才做冲击吸收/设入水哨兵
                    // /发事件(平均波面波谷上方提前触发根因A)。
                    bool firstHitB = (type == 18u) ? (p.extra3.w < 0.5)
                                                   : (p.extra2.x < 0.5);
                    bool fallingIn = (vel.y - surfVel) < 0.0;
                    if(firstHitB && fallingIn && hullBottomEvt <= surfReal){
                        // 入水冲击动量强吸收(#12359口径): 曾放宽到0.85 → 反弹更
                        // 夸张(风主#15218-2实测), 恢复0.25。
                        vel.y *= 0.25;
                        // 器物 extra2.xy 保持 yaw/pitch; 入水哨兵走 extra3.w
                        if(type == 18u){
                            p.extra3.w = 1.0;
                        } else if(type == 17u){
                            p.extra2.x = 1.0 + frac(seed * 0.7331) * 6.2832;
                            p.extra2.y = (frac(seed * 0.3719) - 0.5) * 0.8;
                        } else {
                            p.extra2.x = 1.0;
                        }
                         // #2990 门 v>0.5: 真实坠落接触才发冲击事件 —
                         // 场景加载出生即在水内的浮体(vel=0)与慢速放入不起沫
                         // (风主#15297: 加载即20个"入水冲击"沫爆=凭空圆沫)。
                         // #3012 vImpMs→vRelMs: 入水冲击动量=相对波面速度
                         // (波面上迎/下落方向叠加/抵消=物理真实; 首帧存档
                         // 哨兵surfVel=0时vRel=vImp, 旧行为兼容)。
                         if(vDownMs > 0.5){
                             waterEvent(oceanHitUV(posScr, surfReal), sigM, ampM, 2.0);
                         }
                    }
                    // === #2990 垂荡=临界阻尼伺服(一阶跟踪, 零过冲=无反弹) ===
                    // 目标吃水 u=ρ ⇒ vTgt=(uSub−ρ)·船高·2.2 px/s(限幅±420·worldK,
                    // ×worldK与重力同尺度使吃水与图片缩放无关); vy 以 rate=min(6,1.2/dt)
                    // 指数逼近 vTgt。旧"残差直驱加速度"((u−ρ)*600*worldK*dt)是弹簧式
                    // 激励, 与欠阻尼阻力叠加成蹦床弹跳(风主#15218-2"不符合物理");
                    // 一阶伺服无惯性积分, 不会越过平衡点: 扑通入水→升至吃水→贴浪。
                    // ρ>1且全浸时不拉平, 让净浮力<0继续沉底(物理自洽)。
                    if(!(buoyRhoT > 1.0 && uSub >= 0.999)){
                        float vTgt = clamp((uSub - min(buoyRhoT, 1.0))
                                           * max(hullVB.z, 8.0) * 2.2,
                                           -420.0, 420.0) * worldK;
                        vel.y += (vTgt - vel.y) * min(1.0,
                                     min(6.0, 1.2 / max(dt, 1e-4)) * dt);
                    }
                    // 已入水浮体垂荡限速: |vy| ≤ 260·worldK px/s(真实漂浮物升沉
                    // <1m/s) — FFT残波逐帧翻转驱动的小器物乒乓式快速震荡被钳住
                    // (风主#15218-2), 波浪缓升沉仍保留。
                    bool wetB = (type == 18u) ? (p.extra3.w >= 0.5)
                                              : (p.extra2.x >= 0.5);
                    if(wetB)
                        vel.y = clamp(vel.y, -260.0 * worldK, 260.0 * worldK);
                     // === #2990 浮体升沉持续扰动(交互波=水面形变, 与泡沫无关) ===
                     // 只在真实升沉时注入, 相位错峰≈1次/s/物体(frac门);
                     // σ/强度=同物理链, 强度×0.6(升沉弱于入水冲击)。
                     // kind=2: CPU(main_dx11 已在现有exe)消费端按水面线框
                     // vfxA/vfxC 缩放并每帧≤4限流 — wd.strength=归一比(非绝对量)。
                     // 门控水线带 0.001<uSubEvt<0.999(**真实波面横截船体**才辐射
                     // 表面波): 上界 — ρ>1 的下沉物体(瓷花瓶/金属)全浸后继续
                     // 下坠途中若仍注入 → 波源沿屏幕竖直下沉路径排成一线 =
                     // 水面"竖条纹"; 下界(#15297根修) — 被浪抛离水面的空中物体
                     // (uSubEvt=0)沿下落轨迹逐帧注入 = 同样竖条纹/凭空圆沫
                     // (R6只堵了全浸端, 空中端一直漏着=风主"根本没修复"实锤);
                     // 物理: 表面波源必须接触真实自由面。
                     // #2990 B修: buoyRhoT<=1.0 — 沉物(ρ>1)穿越0.001~0.999带
                     // 全程不再发周期事件(离面后水面无扰动源), 仅入水瞬间
                     // 一次冲击(#724); uSub→uSubEvt=根因A真实接触波面。
                     // #3012 根修(竖条纹): 绝对垂速→vRelMs(相对波面垂速)>0.4 —
                     // 漂浮物随波起伏vel.y≈波面速度(垂荡伺服贴浪)→vRel≈0不再
                     // 辐射(物理: 稳态随波漂浮=惯性系随动, 无相对动量交换不
                     // 生波); 波峰抛落/入水冲击vRel大→辐射。0.4m/s=0.4m高3s
                     // 周期波浪的峰值轨道速度量级。旧门恒真+frac节流1Hz →
                     // 波源沿漂移路径排串=竖条纹根因。ampM/evRatio已按相对
                     // 动能计算(辐射能量源=相对运动), 此处直接复用。
                     // 漂浮期周期波与首次触水无关, 不发交互波。
                    // === #2990 姿态随波: 向平均波面坡度扶正 + 风致微摇 ===
                    // roll(屏幕面侧倾)=波面法线x分量, pitch=法线深度分量;
                    // 松弛速率∝1/船体尺度(大木箱迟钝/小碎片灵敏) — 浮体恢复
                    // 力矩与惯性矩之比的准静态等价。
                    // 松弛速率∝1/船体尺度且上限2.2/s: 扶正若过快, 姿态与波浪同频
                    // 摆动 = 快速摇动观感(风主#15218-2); 浮体力矩响应本就迟钝。
                    float tiltK = clamp(4.5 / (1.0 + halfVH * 0.04), 0.5, 2.2);
                    float swayR = sin(time * (0.7 + seedB * 0.5) + seed * 6.2832)
                                * (0.012 + 0.05 * saturate(uOceanAlignB.w));
                    float tgtR = -atan2(nB.x, max(nUpY, 0.25)) * 0.7 + swayR;
                    float tgtP = atan2(nB.y, max(nUpY, 0.25)) * 0.7;
                    roll += (tgtR - roll) * min(1.0, tiltK * dt);
                    p.extra2.y += (tgtP - p.extra2.y) * min(1.0, tiltK * dt);
                    rollVel = 0.0; pitchVel = 0.0;
                    p.extra2.x += yawVel * dt;      // 残余转向惯性缓慢衰减
                    yawVel *= max(0.0, 1.0 - 2.5 * dt);
                }
                // === #3483 漂浮器物水平随流(水流携带, 叶族#2551同语义) ===
                // 物理拖拽下限问题: 浮体湿面积拖拽 dXZ=2.4·uSub — 低吃水
                // (ρ=0.05球/浮桶 uSub≈0)几乎不受水流(0.12/s), 波峰间悬空帧
                // (uSub=0)更是零拖拽 → 漂浮器物原地滞留(水流向上时应随流
                // 向图顶漂)。随流伺服5/s(0.2s时间常数, 比叶族8/s慢=重物
                // 惯性观感): 速度精确追踪水流; 仅漂浮态(extra2.x≥0.5已入水
                // 哨兵)生效, 空中坠落物不受影响。速度绝对值仍由浮力/阻力
                // 物理主导, 本伺服=水流拖拽的稳定下限(非叶族钉线式替代)。
                bool wetFlow = (type == 18u) ? (p.extra3.w >= 0.5)
                                             : (p.extra2.x >= 0.5);
                if(wetFlow){
                    float kFlow = min(1.0, 5.0 * dt);
                    vel.x += (vFlow.x - vel.x) * kFlow;
                    vel.z += (vFlow.z - vel.z) * kFlow;
                }
                // === #11328 风主令: 3D浮力物体真实边缘碰撞(不淡出) ===
                // 物体随流漂到水面mask岸带(w<0.6): 取最近水点(BFS场一次
                // Load精确)方向施加岸壁推回+法向反弹(e=0.35)+切向摩擦 =
                // 箱子碰岸停驻/缓慢弹回水内; 深mask外(w<0.03)overWater翻
                // false走地面链(冲岸躺地, 物理自洽)。
                if(uWaterMaskActive > 0.5){
                    float wEd = waterAt3Scr(posScr);
                    if(wEd < 0.6 && wEd > 0.03 && waterFieldOk()){
                        float2 wpt = waterFieldAt(posScr, false);
                        float2 toW = wpt - posScr;
                        float dW = length(toW);
                        if(dW > 1.0){
                            float2 dirW = toW / dW;   // 指向水内
                            float edgeR = 44.0;       // 岸带作用半径px
                            float push = 1.0 - clamp((dW - 8.0) / edgeR,
                                                     0.0, 1.0);
                            float2 v2 = vel.xy;
                            float vN = dot(v2, -dirW);   // 朝岸分量
                            if(vN > 0.0)
                                v2 -= dirW * vN * 1.35;  // 反弹 e=0.35
                            v2 += dirW * push * 900.0 * dt;   // 岸壁推回
                            v2 *= 1.0 - min(2.0 * dt, 1.0)
                                        * (0.5 + 0.5 * push); // 岸带摩擦
                            vel.xy = v2;
                        }
                    }
                }
                // 沉没物水下地板: 沉底停驻(重物观感)+水平摩擦
                if(pos.y < groundY){
                    pos.y = groundY;
                    if(vel.y < 0.0) vel.y = 0.0;
                    vel.x *= max(0.0, 1.0 - 4.0 * dt);
                    vel.z *= max(0.0, 1.0 - 4.0 * dt);
                    // #2990 沉底/离水: 姿态向水平收敛(躺底不再随波倾斜)
                    roll += (0.0 - roll) * min(1.0, 3.0 * dt);
                    p.extra2.y += (0.0 - p.extra2.y) * min(1.0, 3.0 * dt);
                }
            } else if(type == 12u){
                // #2713 风主令: 烟雾接触/低于海洋FFT 3D水面(烟雾空间域下界)
                // 淡出销毁 — 波面=平面水线(oceanSurfPx)+波面信息图真实波高
                // (浮叶bob同源链); 纯粒子级, 无像素级深度裁剪
                float pxPerMW = oceanPxPerM(surfPitchC, surfDM);
                float bobW = 0.0;
                float2 iuvW = posScr * uOceanAlignC.xy + uOceanAlignC.zw;
                if(iuvW.x > -0.03 && iuvW.x < 1.03
                   && iuvW.y > -0.03 && iuvW.y < 1.03){
                    float4 sW = oceanSurfAt(iuvW);
                    if(sW.w >= 0.0) bobW = sW.r * pxPerMW;  // FFT真实波高px
                }
                if(posScr.y < floorYW + bobW){
                    // 触水/水下: 水中阻尼+租约收紧(S1 lifeFade末段平滑
                    // 淡出→死回收); 无限寿(≥9e4)先转有限否则lifeFade恒0瞬隐
                    vel *= max(0.0, 1.0 - 3.0 * dt);
                    if(initLife > 4.0) initLife = 4.0;
                    life = min(life, 2.2 + seedB * 1.6);
                }
            } else {
                // 鸟/虫/流光等实体穿越水面: 按尺寸/质量/落速发一次冲击波。
                // 火焰/云/烟为气相, 不发表面波。
                if(type != 10u && type != 11u && type != 12u && type != 9u
                   && type != 15u){
                    float scrVy = vel.y * vCe - vel.z * vSe;
                    float prevScrY = posScr.y - scrVy * dt;
                    if(prevScrY >= floorYW && posScr.y < floorYW){
                        float pxMx = particlePxPerM();
                        uint svX = (type == 4u)
                            ? uint(clamp(p.typeColor.y - 42.0, 0.0, 9.0)) : 0u;
                        emitParticleImpact(uint(p.typeColor.x), 0u, svX, size,
                                           max(size * (uCollision2.x / 1080.0), 1.0),
                                           pxMx,
                                           typeMassSlider(uint(p.typeColor.x), p.extra.y),
                                           length(vel) / max(pxMx, 1e-3),
                                           oceanHitUV(posScr, floorYW), 2.0);
                    }
                }
                if(pos.y < groundY){
                    pos.y = groundY;
                    if(vel.y < 0.0) vel.y = 0.0;
                    vel.x *= max(0.0, 1.0 - 4.0 * dt);
                    vel.z *= max(0.0, 1.0 - 4.0 * dt);
                }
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
        } else if(buoyRhoT > 0.0) {
            // === #3483 水域近场坠落 vs 真陆地落地分流 ===
            // overWater=false两源: ①屏位在水mask外(真陆地/图外) — 保留#2605
            // 停驻+强阻尼+躺地渐隐(物理自洽); ②屏位在水mask内但水线@该深度
            // 跌破屏底(spC.x≤groundY, 近场) — 3D域物体在相机与可见近水之间
            // 的空中, 底部像素是水非地面, 钉groundY=悬空站在水上方(风主
            // #16960"下落到图片底部/显示在水面以上")。②应继续下坠出屏:
            // 低于屏底40px销毁回收(发射器补发, 防无限寿器物坠屏外泄漏配额)。
            if(wAtC > 0.5){
                if(pos.y < groundY - 40.0){
                    life = 0.0;   // 坠出屏回收(统一死亡回收链)
                    vel = float3(0.0, 0.0, 0.0);
                }
            } else {
            // === #2605 3D物体(器物/碎片)陆地落地: 停驻+强阻尼+躺地渐隐 ===
            // (弹跳分支的life-=dt*2.5秒杀违背实体观感; 高坠小弹跳一次,
            //  落定后翻滚衰减, 温和寿命衰减2~3s淡出)
            pos.y = groundY;
            vel.x *= 0.30; vel.z *= 0.30;
            if(vel.y < -150.0) vel.y = -vel.y * 0.18;   // 高坠单次小弹跳
            else vel.y = 0.0;
            pitchVel *= 0.25; rollVel *= 0.25; yawVel *= 0.25;
            life -= dt * 0.45;
            }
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
