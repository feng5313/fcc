// ============================================================================
// [cs_physics·body/b2b_pop.hlsl] 泡泡/气球鼠标破裂 (#2483/#2491 → #2503彻底重写)
//
// #2503 风主令(#11671): 旧实现快扫漏判严重+海洋飘浮完全不响应 → 删除重写。
// 根因与根治:
//   1. 旧视角补偿只读emitters[].viewParams.x, 无uViewAngle全局回退(VS有) —
//      海洋全局俯仰下渲染位置与命中域错位z·sin(ang)数百px → 完全不响应。
//      新版视角链与VS严格同源: per-emitter覆盖, 无归属/越界回退uViewAngle。
//   2. 旧判定在粒子深度平面补偿鼠标(逐粒子平面提升) — 新版直接屏幕空间:
//      uMouseTrail.xy=光标RT屏幕坐标(cursorRaw映射=渲染像面位, 光标在屏幕上
//      不在世界z=0平面, 禁旋转/投影); 粒子表观位=渲染位(视角Rx+透视persp,
//      与vs_particle_mesh L1033-1093严格同源: type2家族alias=2≠17/18→persp
//      生效, persp=2camH/(2camH−z2), 气球椭圆ry按ca缩放, ca钳0.25防退化)。
//      旧版域缺persp(z2=±600@f=2880→渲染位偏158px≫域半径)+采样被错误y·ca
//      旋转 = 快扫漏判+海洋全失效双根因。
//   3. 旧轨迹=平滑pos(τ=18ms滞后)+scope严格门控+uMouse.xy残留端点 — 快扫
//      边缘带漏判。新版轨迹环(#2503 CPU重写): raw光标物理路径, 粒子边界域
//      内恒记录, 跳变断链(z=2, GPU不跨链连线), 绝对时钟老化(新鲜期0.35s)。
//      GPU只消费环内采样, 不再读uMouse.xy(残留/平滑滞后全免疫)。
//
// 命中域(所见即所判):
//   泡泡v9  = 圆域 r=max(size,3)·rtK, 下限12px(rtK域) — 小泡快扫可命中
//   气球v6-8= 体表椭圆 心(0,+0.18r) rx0.63r ry0.84r(mesh标定, 绳不触发),
//             屏幕空间ry×ca
// 破裂产物:
//   泡泡 → t8星尘柔球水滴×2-4(slot42, 弹道豁免, 风主钦定保留)
//   气球 → family v10(texIdx=32)弧形乳胶碎片mesh×3-5 — 弧形卷曲真碎片
//          (旧纸片quad"彩色方块纸片"废除), 母色hue/seed直传+翻滚气动
// ============================================================================
    if(type==2u && life > 0.05 && p.extra.y >= 0.0){
        // p.extra.y<0=直生子粒子不经本判定 — 禁级联保证单次破裂确定性
        float vrtPp = p.typeColor.y - 22.0;          // 家族变体号(不clamp: v10=碎片域)
        bool bubPp = (vrtPp >= 8.5 && vrtPp < 9.5);  // v9肥皂泡
        bool balPp = (vrtPp >= 5.5 && vrtPp < 8.5);  // v6-8气球
        if(bubPp || balPp){
            // 新鲜轨迹预检(环内任一有效未过期采样)
            bool trailOkPp = false;
            [loop] for(int gPp = 0; gPp < 8; gPp++){
                if(uMouseTrail[gPp].z > 0.5 && uMouseTrail[gPp].w < 0.35){
                    trailOkPp = true; break;
                }
            }
            if(trailOkPp){
            // 视角俯仰 — 与VS同源链: per-emitter覆盖, 回退uViewAngle
            // (旧版缺全局回退=海洋飘浮粒子命中域整体错位根因)
            float cdVp = 1.0, sdVp = 0.0;
            {
                float tVp = uViewAngle;
                int emIdVp = int(p.extra.y);
                if(emIdVp >= 0 && emIdVp < uEmitterWindCount)
                    tVp = emitters[emIdVp].viewParams.x;
                tVp = clamp(tVp, 0.0, 1.0);
                float angVp = (tVp < 0.5) ? lerp(1.5708, 0.0, tVp * 2.0)
                                          : lerp(0.0, -1.5708, (tVp - 0.5) * 2.0);
                if(abs(angVp) > 1e-5){
                    cdVp = cos(angVp); sdVp = sin(angVp);
                }
            }
            float rtKPp = uCollision2.x / 1080.0;    // RT↔1080基准换算
            float rPxPp = max(size, 3.0) * rtKPp;    // 世界域半径(RT px)
            float caCPp = max(cdVp, 0.25);           // 俯视ca→0退化钳制
            // ——— 透视(vs_particle_mesh L1033-1093同源): type2家族渲染位=
            // worldPos.xy·persp, persp=f/viewZ, f=2·max(世界屏高,RT高),
            // viewZ=f−z2(z2=Rx后深度, 钳0.08f)。域心/半径×persp=所见即所判 ———
            float camHPp  = max(uWorldScreen.y, uScreenRT.y);
            float focPp   = camHPp * 2.0;
            float z2Pp    = pos.y * sdVp + pos.z * cdVp;
            float perspPp = focPp / max(focPp - z2Pp, 0.08 * focPp);
            // 命中域(渲染像面RT px): 心=表观位(Rx+透视); 气球0.18r偏移按VS
            // 语义加在旋转后y2上(mesh halo不随Rx旋转)
            float2 domCPp, domRPp;
            if(bubPp){
                domCPp = float2(pos.x * perspPp,
                                (pos.y * cdVp - pos.z * sdVp) * perspPp);
                float rBubPp = max(rPxPp, 12.0 * rtKPp);   // 小泡下限(快扫可命中)
                domRPp = float2(rBubPp * perspPp,
                                rBubPp * caCPp * perspPp);
            } else {
                // 气球体表椭圆(mesh标定: 心(0,+0.18r) rx0.63r ry0.84r, 绳不触发)
                domCPp = float2(pos.x * perspPp,
                                (pos.y * cdVp - pos.z * sdVp
                                 + rPxPp * 0.18) * perspPp);
                domRPp = float2(rPxPp * 0.63 * perspPp,
                                rPxPp * 0.84 * caCPp * perspPp);
            }
            // ——— 连续扫掠段判定: 采样=光标RT屏幕坐标(cursorRaw映射即渲染
            // 像面位, 禁旋转/投影); 相邻采样连线任意速度无采样死角; 链头采样
            // (z≥1.5)不与前一采样连线(瞬移/断链防幻影段); 缩放空间点到段最近
            // 距离<1 ⟺ 段与椭圆域相交 ———
            bool hitPp = false;
            float2 prevPp = float2(0.0, 0.0);
            bool hasPrevPp = false;
            [loop] for(int sPp = 0; sPp < 8 && !hitPp; sPp++){
                float4 trPp = uMouseTrail[sPp];
                if(trPp.z < 0.5 || trPp.w > 0.35){ hasPrevPp = false; continue; }
                float2 curPp = trPp.xy;    // 光标渲染像面位(RT px)
                if(hasPrevPp){
                    float2 aPp = (prevPp - domCPp) / domRPp;
                    float2 bPp = (curPp - domCPp) / domRPp;
                    float2 dPp = segClosestPp(float2(0.0, 0.0), aPp, bPp);
                    hitPp = dot(dPp, dPp) < 1.0;
                }
                if(trPp.z < 1.5){ prevPp = curPp; hasPrevPp = true; }
                else               hasPrevPp = false;   // 链头: 不携带前点
            }
            if(hitPp){
                life = 0.0;   // 本体即灭(统一死亡回收, 配额/freeList全链路)
                if(bubPp){
                    // 泡泡 → 程序化小水滴(风主#11646/#11648/#11654钦定保留):
                    // 流光slot42+extra3.x=1星尘小点, extra3.y=1.1弹道豁免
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
                        float spPp = 1040.0 + h2 * 1520.0;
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
                    // 气球 → family v10(texIdx=32)弧形乳胶碎片×3-5
                    // (#2503重做: 旧纸片v3 quad"彩色方块纸片"废除)
                    // 颜色=母气球hue编码直传(VS链: extra.y=-1无归属→粒子自带
                    // typeColor.z回退=母色; vAtlasColor=1默认色→vSeed=母seed同色)
                    uint nShrPp = 3u + uint(frac(sin(seed * 0.533 + time * 2.7) * 43758.5453) * 2.99);
                    float huePp = p.typeColor.z;
                    [loop] for(uint jPp = 0u; jPp < nShrPp; jPp++){
                        uint cSlotPp;
                        if(!fwAllocChild(cSlotPp)) break;
                        float g1 = frac(sin(seed * 0.113 + time * 8.3 + float(jPp) * 11.37) * 43758.5453);
                        float g2 = frac(sin(seed * 0.297 + time * 12.1 + float(jPp) * 7.63) * 16384.0);
                        float g3 = frac(sin(seed * 0.371 + time * 6.7 + float(jPp) * 4.19) * 8192.0);
                        float g4 = frac(sin(seed * 0.457 + time * 4.9 + float(jPp) * 2.87) * 24634.1);
                        float angPp = g1 * 6.2831853;
                        // 迸溅偏上(破裂皮片向上外翻抛洒)
                        float3 dirPp = normalize(float3(cos(angPp), sin(angPp) * 0.9 + 0.25, (g3 - 0.5) * 0.7));
                        float spPp = 520.0 + g2 * 620.0;   // 快速迸溅
                        Particle cp;
                        // 弧形碎片片幅≈气球0.24-0.37(mesh弧域~1.1单位, 观感≈本体1/3)
                        cp.posSize = float4(pos + dirPp * (rPxPp * (0.25 + 0.40 * g4)),
                                            max(size * (0.24 + 0.13 * g3), 4.0));
                        cp.velLife = float4(dirPp * spPp + vel * 0.4
                                            + float3((g1 - 0.5) * 90.0, g4 * 60.0, (g3 - 0.5) * 70.0),
                                            0.50 + g4 * 0.35);
                        cp.rotation = float4(g1 * 6.2831853, g3 * 3.14159, cp.velLife.w, (g2 - 0.5) * 50.0);
                        // angVel.y=seed槽: vSeed=母气球seed(默认色路径同色);
                        // xz强翻滚=皮片空中乱翻+轻质量family气动自然飘坠
                        cp.angVel  = float4((g3 - 0.5) * 30.0, seed,
                                            0.35 + 0.50 * g2, (g4 - 0.5) * 32.0);
                        cp.typeColor = float4(2.0, 32.0, huePp, p.typeColor.w);
                        // extra2.x必须0(=海洋漂浮钉水面marker, 碎片不得贴水)
                        cp.extra  = float4(max(p.extra.x, 0.85), -1.0, 0.0, 0.0);
                        cp.extra2 = float4(0.0, 0.0, 0.0, 0.0);
                        cp.extra3 = float4(0.0, 0.0, 0.0, 0.0);
                        particles[cSlotPp] = cp;
                    }
                }
            }
            }
        }
    }
