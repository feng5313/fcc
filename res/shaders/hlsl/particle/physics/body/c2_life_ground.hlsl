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
    float leafCamera = 2.0 * max(uWorldScreen.y, uCollision2.x);
    float leafProj = 1.0;
    float2 leafScreen = posScr;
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
        if(type <= 3u){
            leafProj = leafCamera / max(leafCamera - zScr, leafCamera * 0.08);
            leafScreen = posScr * leafProj;
        }
        float wAt = waterAt3Scr(type <= 3u ? leafScreen : posScr);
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
            bool wetFar = p.extra3.w > 0.5;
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
                           oceanHitUV(posScr, floorYW));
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
    bool contactNow = false;
    float contactY = floorYW;
    float2 hitUV = 0.0;
    bool dryLeaf = type <= 3u && p.extra2.x < 0.5;
    float contactScalePx = 0.0;
    int hitVariant = 0;
    if(overWater && life > 0.0 && (dryLeaf || buoyRhoT > 0.0)){
        float mulSize = type == 2u ? 2.5 : 1.0;
        if(type == 2u && p.typeColor.y >= 28.0 && p.typeColor.y <= 30.0) mulSize *= 1.5;
        if(type == 3u) mulSize *= lerp(0.3, 1.0, smoothstep(0.0, 0.60, initLife - life)
                                            * smoothstep(0.0, 0.60, life));
        contactScalePx = size * mulSize * uCollision2.x / 1080.0;
        hitVariant = contactVariant(uint(p.typeColor.x), type, p.typeColor.y);
        bool orbit = type == 17u || type == 18u;
        float3 hit = meshWaterContact(uint(p.typeColor.x), p.typeColor.y, hitVariant,
            orbit ? p.extra2.y : pitch, orbit ? p.extra2.x : 0.0, roll, viewAngL,
            type, float3(posScr, zScr), contactScalePx,
            shapeParam, seed, seedA, length(vel), p.extra3.z);
        if(hit.y < 1e8){
            float4 surface = oceanSurfAt(oceanHitUV(hit.xy, floorYW));
            if(surface.w >= 0.0) contactY += surface.r * oceanPxPerM(surfPitchC, surfDM);
            float2 touch = float2(hit.x, contactY);
            contactNow = hit.y <= contactY && waterAt3Scr(touch) > 0.5;
            // 与水域判定共用图片矩形和旋转。已越过水线时，落点不能脱离可见轮廓。
            if (dryLeaf) touch.y = min(contactY, max(hit.y, leafScreen.y));
            float2 halfRect;
            float2 localHit = maskLocal19(touch, halfRect);
            hitUV = 0.5 + localHit / max(2.0 * halfRect, 1.0);
            if(buoyRhoT > 0.0 && vel.y > 0.0 && hit.y > contactY + max(8.0, hullVB.z * 0.25))
                p.extra3.w = 0.0;
        }
    }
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
                        if(contactNow && p.extra3.w < 0.5 && vel.y < 0.0){
                            float pxMsh = particlePxPerM();
                            emitParticleImpact(uint(p.typeColor.x), 0u, 0u, size,
                                               hullScalePx, pxMsh,
                                               typeMassSlider(uint(p.typeColor.x), p.extra.y),
                                               -vel.y / pxMsh, hitUV);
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
    } else if(type <= 3u && p.extra2.x > 0.5 && uOceanAlignA.x > 0.5 && !overWater){
        // 离开水域后保持最后一帧的位置，不落入地面碰撞分支。
        vel = 0.0;
        p.extra2.x = 2.0;
        life = min(life, 4.0 + seedB * 3.0);
    } else if(pos.y < floorY
              || contactNow
              || (type <= 3u && p.extra2.x > 0.5 && overWater)
              || (buoyRhoT > 0.0 && overWater && p.extra3.w > 0.5)) {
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
                                   oceanHitUV(posScr, floorYW));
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
                // 搁浅后原地淡出，不再投到新的水线上。
                vel = 0.0;
                pitchVel = 0.0; rollVel = 0.0; yawVel = 0.0;
                life = min(life, 4.0 + seedB * 3.0);
            } else if(type <= 3u){
                float sink = (1.0 - saturate(life / 3.0)) * 6.0 * screenScale;
                float draft = sink + 2.5 * screenScale * (0.7 + seedB * 0.6);
                float rtHalf = uCollision2.x * 0.5;
                if(p.extra2.x < 0.5){
                    if(contactNow && life > 0.0 && vel.y < 0.0){
                        emitSheetImpact(type, hitVariant, shapeParam, contactScalePx,
                                        typeMassSlider(type, p.extra.y), -vel.y, hitUV);
                        // 尖端触水时保留中心离水差，初始收拢速度不超过投影落速。
                        float vy = vel.y * vCe - vel.z * vSe;
                        float vz = vel.y * vSe + vel.z * vCe;
                        if(zScr < leafCamera * 0.92) vy += leafScreen.y * vz / leafCamera;
                        float target = contactY - draft;
                        if(uOceanAlignD.w < 0.5) target = max(target, -rtHalf + 6.0);
                        float gap = leafScreen.y - target;
                        float downPx = max(-vy * leafProj, 0.0);
                        p.extra3.y = gap > 0.0 ? min(5.0, downPx / max(gap, 1e-4)) : 5.0;
                        p.extra2 = float4(1.0, gap, contactY - floorYW, time);
                        if(type==3u && hitVariant==8) p.extra3.w = length(vel);
                        // 入水后由水流和风重新驱动，不继承空中的侧滑和深度速度。
                        vel = 0.0;
                        life = min(life, 7.0 + seedB * 9.0);
                    }
                } else {
                    // 漂浮只在视空间积分一次，深度从实际触点延续，不追逐出生预估值。
                    float pxPerM = oceanPxPerM(surfPitchC, surfDM);
                    float sinceHit = time - p.extra2.w;
                    float wet = smoothstep(0.0, 0.6, sinceHit);
                    // X 与视深的投影尺度不同，先转 m/s 再求相对水速。
                    float2 pxM = float2(pxPerM / leafProj, rcp(max(uOceanAlignA.z, 1e-6)));
                    float2 flow = float2(uOceanAlignD.x, -uOceanAlignD.y) * oceanCurrentSpeed();
                    int variant = type == 3u ? contactVariant(uint(p.typeColor.x), type, p.typeColor.y) : 0;
                    float massArea = sheetMassPerArea(type, variant, typeMassSlider(type, p.extra.y));
                    // 单位面积附加水质量 0.04 kg/m²。
                    float inertia = massArea + 0.04;
                    // b3 风源固定放大 100 倍，与图片缩放无关。每单位风输入按 0.4 Pa 推力标定。
                    float2 windPressure = (accel.xz / 100.0) * 0.40;
                    float2 freeRel = vel.xz / pxM - flow + windPressure * (dt / inertia);
                    // 隐式水阻：低速线性阻尼 + ½ρCf|v|v，Cf≈0.006。
                    float linearTerm = 1.0 + 3.0 * dt;
                    float quadTerm = 0.5 * 1000.0 * 0.006 * dt / inertia;
                    float denom = linearTerm + sqrt(linearTerm * linearTerm + 4.0 * quadTerm * length(freeRel));
                    vel.xz = (flow + 2.0 * freeRel / denom) * pxM;
                    vel.y = 0.0;
                    if(uOceanAlignD.w < 0.5 && vel.z > 0.0){
                        float shore = smoothstep(-rtHalf + 24.0, -rtHalf + 72.0, floorYW);
                        vel.z *= shore;
                        if(shore < 0.98) life = min(life, 5.0);
                    }
                    float newZ = zScr + vel.z * dt;
                    float newProj = leafCamera / max(leafCamera - newZ, leafCamera * 0.08);
                    float3 sp = oceanSurfPx(leafScreen, newZ);
                    float newX = pos.x + vel.x * dt;
                    float2 uv = oceanHitUV(float2(newX * newProj, 0.0), sp.x);
                    float4 surf = oceanSurfAt(uv);
                    if(surf.w >= 0.0){
                        float wave = surf.r * oceanPxPerM(sp.y, sp.z);
                        p.extra2.z = lerp(p.extra2.z, wave, 1.0 - exp(-2.5 * dt));
                    }
                    float targetY = max(sp.x, groundY) + p.extra2.z - draft;
                    if(uOceanAlignD.w < 0.5) targetY = max(targetY, -rtHalf + 6.0);

                    // 波面跟踪和展平分开。浪峰托住或侧视时投影落速可为零，浸润后仍要贴水。
                    float surfaceY = leafScreen.y - p.extra2.y;
                    float settleRate = max(p.extra3.y, smoothstep(0.6, 1.6, sinceHit));
                    p.extra2.y *= exp(-settleRate * dt);
                    float nextY = lerp(surfaceY, targetY, 1.0 - exp(-8.0 * dt)) + p.extra2.y;
                    // 先撤销透视，再对 y,z 成对逆旋转，侧视也无需除以 cos。
                    float viewY = nextY / newProj;
                    pos = float3(newX, viewY * vCe + newZ * vSe, newZ * vCe - viewY * vSe);
                    float flatA = 1.5707963 - abs(sp.y) + (surf.w >= 0.0 ? surf.g * 0.55 : 0.0);
                    float tgt = (abs(pitch - flatA) <= abs(pitch + flatA)) ? flatA : -flatA;
                    pitch = lerp(pitch, tgt, 1.0 - exp(-5.0 * wet * dt));
                    pitchVel = 0.0;
                    rollVel *= 0.5; yawVel *= 0.5;
                    roll += yawVel * dt * 0.3;
                }
            } else if(type == 8u && hvG <= 3u){
                life = 0.0;
                vel = float3(0.0, 0.0, 0.0);
            } else if(type == 8u && hvG <= 5u){
                if(frac(seed * 17.173 + p.typeColor.y * 0.37) < 0.06){  // #3902风主令: 冰雹海洋波密度x3 (0.01→0.03)
                    float pxMh = particlePxPerM();
                    emitParticleImpact(8u, hvG, 0u, size,
                                       max(size * (uCollision2.x / 1080.0), 1.0),
                                       pxMh, typeMassSlider(8u, p.extra.y),
                                       length(vel) / max(pxMh, 1e-3),
                                       oceanHitUV(posScr, floorYW));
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
                // 触水与冲击使用同一个顶点；足迹平均水高只驱动后续浮力。
                bool enterHull = contactNow && p.extra3.w < 0.5 && life > 0.0;
                if(enterHull){
                    p.extra3.w = 1.0;
                    float pxM = particlePxPerM();
                    float down = -vel.y / pxM;
                    if(down > 0.0){
                        vel.y *= 0.25;
                        if(down > 0.5){
                            float unitM = hullScalePx / pxM;
                            float volume = 4.0 * hullB.x * hullB.w * (hullB.z - hullB.y)
                                         * unitM * unitM * unitM;
                            emitImpactWave(hitUV, max(hullB.x * unitM, 1e-3),
                                           buoyRhoT * 1000.0 * max(volume, 1e-5), down);
                        }
                    }
                }
                // #11328 远场法线防护: 512²图远行量化+岸坡截断 → 法线可病态
                // 近水平(nUpY<0.3浮力被侧倾困水底); 水平幅度钳≤0.6(nUpY≥0.8)
                float nBL = length(nB);
                if(nBL > 0.6) nB = nB * (0.6 / nBL);
                // 浸没比: 船体竖直跨度被局部波面覆盖的比例(底部↔顶部)
                float uSub = clamp((waterYB - hullBottom) / max(hullVB.z, 1e-3),
                                   0.0, 1.0);
                // 水平输运只用水流速度，世界 +Z 与粒子视深方向相反。
                float cFl = oceanCurrentSpeed();
                float driftFar = saturate((pxPerM_B - 1.0) * 0.5);
                float3 vFlow = float3(uOceanAlignD.x * cFl * pxPerM_B, 0.0,
                                      -uOceanAlignD.y * cFl * driftFar
                                      / max(uOceanAlignA.z, 1e-6));
                float nUpY = sqrt(max(1.0 - dot(nB, nB), 0.0));
                // #3483: 浮力沿反重力轴(buoyHullAccel内修正, 阿基米德方向),
                // 波面法线nB仅供下方姿态随波(tgtR/tgtP)与near-field倾斜消费
                float4 bf = buoyHullAccel(uSub, buoyRhoT, vel - vFlow,
                                          kBuoyG * worldK, hullVB.z, dt);
                if(bf.w > 0.0 && p.extra3.w > 0.5 && !enterHull){
                    vel += bf.xyz * dt;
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
                    vel.y = clamp(vel.y, -260.0 * worldK, 260.0 * worldK);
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
                // 低吃水时补充随流阻尼，静水中也保留风驱速度。
                if(p.extra3.w >= 0.5){
                    vel.xz = vFlow.xz + (vel.xz - vFlow.xz) / (1.0 + 5.0 * dt);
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
                                           oceanHitUV(posScr, floorYW));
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