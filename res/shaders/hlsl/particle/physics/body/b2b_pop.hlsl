// ============================================================================
// [cs_physics·body/b2b_pop.hlsl] 泡泡/气球鼠标破裂 (#2483)
//
// 风主钦定(07:55/07:58): 要真实, 不花哨不亮瞎眼 — 肥皂泡破裂=变成2~5个
// 小水滴飞溅消失; 气球破裂=变成2~3个小碎片飞溅消失。风主08:07令: 泡泡自身
// 1/4透明渲染做水滴=完全看不出 → 水滴用t8雪雹hv8"幽蓝星尘"光滑柔球变体。
// 风主08:16令: 快速划过必须破 — 连续鼠标轨迹判定(当前光标+mousesample统一
// 采样层轨迹环uMouseTrail逐点测试), 禁止只测离散当前点!
//
// 实现: 精确命中(粒子真实屏占域: 泡泡=半径r圆, 气球=体表椭圆) → 本体即灭
// (life=0走统一死亡回收) + fwAllocChild直生子粒子继承观感:
//   泡泡 → t8/hv8幽蓝星尘柔球×4-6(现成3D受光mesh=真实水珠观感, 非加色;
//          extra3.y=1.1=免雪雹家族坠速强对齐#2491, 自然重力弹道可见)
//   气球 → type3 v3皱缩纸屑×3-4(预乘over+光照+翻滚气动=乳胶碎片; 气球色
//          hue+sat编码继承; extra3.x=3=b2气动豁免匹配值)
// 命中门控: uMouseRadiusScale.y(mouseInside, CPU端上传; 调试覆盖强制1)。
// 视角补偿: 家族A锚0°光标按b3同款Rx(Δ)反变换。
// ============================================================================
    if(type==2u && life > 0.05 && p.extra.y >= 0.0){
        // p.extra.y<0=直生子粒子不经cs_emit不参与命中 — 禁级联保证单次破裂确定性
        float vrtPp = clamp(p.typeColor.y - 22.0, 0.0, 9.0);
        bool bubPp = (vrtPp >= 8.5);                 // v9肥皂泡
        bool balPp = (vrtPp >= 5.5 && vrtPp < 8.5);  // v6-8气球
        if(bubPp || balPp){
            // 命中判定窗口: 当前光标在域(uMouseRadiusScale.y) 或 存在新鲜轨迹
            // 样本(环内z=有效且未过期) — 连续轨迹判定窗口独立于当前帧在域
            // (E2E注入序列/极快划扫的帧间隙: 光标采样点在环里, 当前点可能
            // 已跳离, 不得因当前帧光标在域外而放弃轨迹判定)
            bool inDomPp = uMouseRadiusScale.y > 0.5;
            bool trailOkPp = false;
            [loop] for(int gPp = 0; gPp < 8; gPp++){
                // #2491 轨迹老化: 有效样本须新鲜(w<1.0s, 风主15:24漏判加固) — 免清环后残留旧段
                // 误判; 1.0s窗口覆盖慢GPU 30Hz档+任意帧率下环内全部8样本
                if(uMouseTrail[gPp].z > 0.5 && uMouseTrail[gPp].w < 1.0){
                    trailOkPp = true; break;
                }
            }
            if(inDomPp || trailOkPp){
            // 光标视补偿准备(家族A锚0°, 与b3鼠标块同源): 按本粒子视深反变换
            float cdVp = 1.0, sdVp = 0.0;
            {
                int emIdVp = int(p.extra.y);
                if(emIdVp >= 0 && emIdVp < uEmitterWindCount){
                    float tVp = clamp(emitters[emIdVp].viewParams.x, 0.0, 1.0);
                    float angVp = (tVp < 0.5) ? lerp(1.5708, 0.0, tVp * 2.0)
                                              : lerp(0.0, -1.5708, (tVp - 0.5) * 2.0);
                    if(abs(angVp) > 1e-5){
                        cdVp = cos(angVp); sdVp = sin(angVp);
                    }
                }
            }
            float zVv = pos.y * sdVp + pos.z * cdVp;   // [Rx(Δ)pos].z (b3同款)
            float rPxPp = max(size, 3.0) * (uCollision2.x / 1080.0);  // RT域半径
            // ——— #2483 连续轨迹命中(风主09:06令根治漏判): 线段判定(水波dropSeg
            // 点到线段SDF同款几何) — 环内相邻采样点两两连线+最新点连到当前光标,
            // 域(泡泡圆/气球椭圆仿射缩放成单位圆)到线段最近距离<半径即命中。
            // 线段连续=任意速度/帧率无采样死角(点判定帧间隙>域径必漏的根治) ———
            // 域参数: 椭圆经 (p-c)/r 仿射缩放→单位圆, 线段仿射后仍线段, 命中
            // 语义精确等价(圆心到线段最近点距离<1 ⟺ 线段与椭圆域相交)
            float2 domCPp, domRPp;
            if(bubPp){
                domCPp = pos.xy;  domRPp = float2(rPxPp, rPxPp);
            } else {
                // 气球体表椭圆域(mesh单位含vs_type2 scF1.15: 心c(0,0.18)
                // rx0.63 ry0.84, 绳不触发)
                domCPp = float2(pos.x, pos.y + rPxPp * 0.18);
                domRPp = float2(rPxPp * 0.63, rPxPp * 0.84);
            }
            // 光标样本→粒子视空间(补偿为线性映射, 线段保持线段)
            bool hitPp = false;
            float2 prevPp = float2(0.0, 0.0);
            bool hasPrevPp = false;
            [loop] for(int sPp = 0; sPp < 9 && !hitPp; sPp++){
                // sPp 0..7=轨迹环(时间序, 尾段=最新样本→当前光标仅inDom时);
                // 环空且inDom时当前点自成零长段(点判定退化情形)
                bool okPp; float4 trPp;
                if(sPp < 8){
                    trPp = uMouseTrail[sPp];
                    okPp = (trPp.z > 0.5 && trPp.w < 1.0);   // #2491风主15:24: 新鲜期1.0s(与预检一致)
                } else {
                    trPp = float4(uMouse.xy, 1.0, 0.0);
                    okPp = inDomPp;
                }
                if(!okPp){ hasPrevPp = false; continue; }
                float2 curPp = float2(trPp.x, trPp.y * cdVp + zVv * sdVp);
                if(hasPrevPp){
                    // 缩放空间线段判定: 域心(0,0)到线段最近点距离² < 1
                    float2 aPp = (prevPp - domCPp) / domRPp;
                    float2 bPp = (curPp - domCPp) / domRPp;
                    float2 dPp = segClosestPp(float2(0.0, 0.0), aPp, bPp);
                    hitPp = dot(dPp, dPp) < 1.0;
                }
                prevPp = curPp;
                hasPrevPp = true;
            }
            if(hitPp){
                life = 0.0;   // 本体即灭(统一死亡回收, 配额/freeList全链路)
                if(bubPp){
                    // 风主#11646/#11648钦定: 飞溅=程序化小水滴点(零贴图mesh)。
                    // 载体=流光slot42+extra3.x=1星尘小点渲染路径(FS程序化圆点);
                    // extra3.y=1.1=弹道豁免标志(b2_type_params: 强制标准重力
                    // 下坠+免浮力/免家族坠速), 快速飞溅+短寿命消散。
                    // 风主#11654钦定: 数量减半(2-4颗), 飞溅速度加倍(520-1280px/s)
                    uint nDropPp = 2u + uint(frac(sin(seed * 0.719 + time * 3.1) * 43758.5453) * 3.0);
                    [loop] for(uint iPp = 0u; iPp < nDropPp; iPp++){
                        uint cSlotPp;
                        if(!fwAllocChild(cSlotPp)) break;
                        float h1 = frac(sin(seed * 0.017 + time * 9.7 + float(iPp) * 7.31) * 43758.5453);
                        float h2 = frac(sin(seed * 0.043 + time * 13.7 + float(iPp) * 3.97) * 16384.0);
                        float h3 = frac(sin(seed * 0.089 + time * 7.3 + float(iPp) * 5.71) * 8192.0);
                        float h4 = frac(sin(seed * 0.061 + time * 5.1 + float(iPp) * 9.13) * 24634.1);
                        float angPp = h1 * 6.2831853;
                        // 全向喷溅+微向上偏置(薄膜破裂飞沫)
                        float3 dirPp = normalize(float3(cos(angPp), sin(angPp) * 0.9 + 0.35, (h3 - 0.5) * 0.6));
                        float spPp = 1040.0 + h2 * 1520.0;   // #2491风主14:57令: 飞溅速度再加倍(1040-2560px/s)
                        Particle cp;
                        cp.posSize = float4(pos + dirPp * (rPxPp * (0.25 + 0.45 * h4)),
                                            3.0 + h3 * 4.0);
                        cp.velLife = float4(dirPp * spPp + vel * 0.3, 0.30 + h4 * 0.25);
                        cp.rotation = float4(0.0, 0.0, cp.velLife.w, 0.0);
                        cp.angVel  = float4(0.0, seed + float(iPp) * 13.7, 0.0, 0.0);
                        // 白微蓝亮水滴(整数hue+小数sat编码): 208°低sat=清亮水色
                        cp.typeColor = float4(4.0, 42.0, 208.06, 0.95);
                        cp.extra  = float4(max(p.extra.x, 0.85), -1.0, 0.0, 0.0);
                        cp.extra2 = float4(0.0, 0.0, 0.0, 0.0);
                        cp.extra3 = float4(1.0, 1.1, 0.0, 0.0);   // x=1星尘小点渲染; y=1.1弹道豁免
                        particles[cSlotPp] = cp;
                    }
                } else {
                    // 风主#11648钦定: 碎片=原气球材质的快速飞溅小面片。
                    // texIdx=35(v3皱缩纸屑mesh面片) + FS texIdx35专属分支
                    // (fs_type2_family: vColor染色×乳胶光照=气球同材质观感)
                    // 风主14:57钦定: 数量2~3片; 颜色=原气球本体颜色(全碎片同色=母气球seed/hue直传)
                    uint nShrPp = 2u + uint(frac(sin(seed * 0.533 + time * 2.7) * 43758.5453) * 2.0);
                    // 气球色编码: 母体typeColor.z原样直传(整数hue+小数sat编码与VS同源,
                    // VS染色链自动分域: hue<0默认色→vAtlasColor=1, hue>=0自定义色→vAtlasColor=0)
                    float huePp = p.typeColor.z;
                    [loop] for(uint jPp = 0u; jPp < nShrPp; jPp++){
                        uint cSlotPp;
                        if(!fwAllocChild(cSlotPp)) break;
                        float g1 = frac(sin(seed * 0.113 + time * 8.3 + float(jPp) * 11.37) * 43758.5453);
                        float g2 = frac(sin(seed * 0.297 + time * 12.1 + float(jPp) * 7.63) * 16384.0);
                        float g3 = frac(sin(seed * 0.371 + time * 6.7 + float(jPp) * 4.19) * 8192.0);
                        float g4 = frac(sin(seed * 0.457 + time * 4.9 + float(jPp) * 2.87) * 24634.1);
                        float angPp = g1 * 6.2831853;
                        float3 dirPp = normalize(float3(cos(angPp), sin(angPp) * 0.9 + 0.15, (g3 - 0.5) * 0.8));
                        float spPp = 480.0 + g2 * 480.0;   // 快速迸溅(风主#11654)
                        Particle cp;
                        // 风主15:24钦定: 小面片(尺寸减半, 不再是"大块彩色方块纸片")
                        cp.posSize = float4(pos + dirPp * (rPxPp * (0.3 + 0.45 * g4)),
                                            max(size * (0.18 + 0.10 * g3), 5.0));
                        cp.velLife = float4(dirPp * spPp + vel * 0.4
                                            + float3((g1 - 0.5) * 80.0, g4 * 50.0, (g3 - 0.5) * 60.0),
                                            0.8 + g4 * 0.5);
                        cp.rotation = float4(g1 * 6.2831853, g3 * 3.14159, cp.velLife.w, (g2 - 0.5) * 40.0);
                        // angVel.y=seed槽: 全碎片继承母气球seed(FS vSeed派生色=母气球同色, 风主14:57)
                        cp.angVel  = float4((g3 - 0.5) * 24.0, seed,
                                            0.30 + 0.50 * g2, (g4 - 0.5) * 26.0);
                        cp.typeColor = float4(3.0, 35.0, huePp, p.typeColor.w);
                        // #2491 alpha托底0.85: 碎片走纸片Pass1a01真深度cutout通道
                        // (uPaperDepthPass=1, a<0.5整片discard), 气球面板不透明度
                        // 调低时碎片会整体消失 — 托底保飞溅可见
                        cp.extra  = float4(max(p.extra.x, 0.85), -1.0, 0.0, 0.0);
                        cp.extra2 = float4(0.0, 0.0, 0.0, 0.0);
                        cp.extra3 = float4(3.0, 0.0, 0.0, 0.0);   // 标志3=破裂碎片(b2气动豁免匹配值)
                        particles[cSlotPp] = cp;
                    }
                }
            }
            }
        }
    }
