// ============================================================================
// [cs_physics·species/fish/f2i_spacing_shore.hlsl] 编队间距基(成员编号/体型系数/spacing)/群锚点岸界让行(mask梯度连续偏移+锚速衰减)/锚点域心黄金收缩(0.75^k×8步取水值最大点)/深水点拉回
// (f2_waypoint_school.hlsl行为域拆分#3343纯搬运; 源DX11译自 glsl/particle/physics/species/fish/f2_waypoint_school.glsl)
// 管线位置: main()体
// ============================================================================

            // 编队槽位: seed派生稳定成员编号 (0..31)
            memberFF = frac(sin(seed * 0.7193) * 43758.5453);
            memberN = int(memberFF * 31.0);
            // 体型系数 (鱼mesh全长 = size×spScale×1.75, 编队间距按体型)
            // 群槽=成员物种dup(5小鱼/6大鱼/7锦鲤/8鲑鱼/9洄游鲑)
            float spScaleF;
            {
                // GL: float spSF[10]=float[10](...) → HLSL数组初始化列表
                float spSF[10] = {1.00,3.00,5.00,5.00,4.00,1.00,3.00,5.00,4.00,4.00};
                spScaleF = spSF[fsv];
            }
            spacing = max(26.0 * pxS, size * 0.5) * packMulF;

            // === 群锚点岸界让行 — 鱼群(非逆风侧洄游模式)
            // 被水岸阻挡时整体转向(行为驱动: 只改锚点目标, 不硬改成员位置/速度) ===
            // 锚点是无状态Lissajous游走, 游上陆地后各成员目标被黄金收缩
            // 拉向"各自位置方向的首个水点"=全贴在岸线上 → 全群在mask边界排成
            // 一条线。锚点接近/越过岸线(mask值<0.85)时, 沿mask梯度(指向
            // 水内法向)连续偏移锚点 — 锚点沿解析路径滑过岸段期间有效锚位贴水
            // 内侧滑行, 成员seek偏移后锚点=全群整体转向绕岸; 梯度退化(深陆)
            // 时8向探测最近水向; 偏移量钳在活动域内(不把锚点推出鱼域); 锚速
            // 顺带衰减(×(1-0.6·margin))抑制"冲向岸"的解析速度偏置。
            // 平滑性: margin=smoothstep(0.85,0.55,w)在blur mask上是连续场,
            // 偏移随锚点移动连续变化=无逐帧跳变(转向弧线自然)。
            // 判定=锚点±群半径4向最小值 — 只
            // 保证锚点贴缘(0.85带)会让槽位圈(60条约4.4×spacing≈176px)半侧伸出
            // 水界→外围成员seek岸上槽位出界→目标收缩贴边排竖线。
            // Rg=5×spacing≥群散布半径, 4向最小值<0.85=任一侧
            // 岸线进入群圈=提前让行, 为槽位圈留出水内余量; 梯度方向仍用锚点
            // 自身梯度(水内法向)。
            // 判定域=屏幕(锚点视投影anchorS): mask几何/梯度/等值线投影全在
            // 屏幕域做; 偏移结果经方向逆映射(n4.x, n4.y·ce)应用回平面锚点。
            float2 anchorS = fishScrXY(anchorF, fishViewCe, fishViewSe);
            if(inWaterF && !schoolShow
               && waterAt3Scr(anchorS) < 0.5){
                float RgA4 = spacing * 5.0;
                float wA4 = min(min(waterAt3Scr(anchorS + float2(RgA4, 0.0)),
                                    waterAt3Scr(anchorS - float2(RgA4, 0.0))),
                                min(waterAt3Scr(anchorS + float2(0.0, RgA4)),
                                    waterAt3Scr(anchorS - float2(0.0, RgA4))));
                float mgn4 = smoothstep(0.85, 0.55, wA4);   // 0=深水, →1=近岸/上岸
                if(mgn4 > 0.001){
                    float dS4 = max(size * 0.875 * spScaleF, 24.0 * pxS);
                    float2 g4 = float2(
                        waterAt3Scr(anchorS + float2( dS4, 0.0))
                      - waterAt3Scr(anchorS + float2(-dS4, 0.0)),
                        waterAt3Scr(anchorS + float2(0.0,  dS4))
                      - waterAt3Scr(anchorS + float2(0.0, -dS4)));
                    float2 n4 = float2(0.0, 0.0);
                    if(dot(g4, g4) > 1e-6){
                        n4 = normalize(g4);                  // 指向水深增大=离岸向
                    } else {
                        // 梯度退化(深陆全0/开阔水域全1不进本分支): 指向最近
                        // 水点(场查询, 窄水带45°射线漏检免); 无水场=不偏移
                        // (下游域心收缩+回水兜底)
                        if(waterFieldOk())
                            n4 = normalize(waterFieldAt(anchorS, false)
                                           - anchorS + float2(1e-4, 1e-4));
                    }
                    if(dot(n4, n4) > 1e-6){
                        // 偏移=沿离岸向**连续投影**到
                        // 0.85等值线内侧 — 步进24px(≈mask软边半宽: blur软边=
                        // 7/256图宽, RT2560≈70px全宽/35px半宽)×8步=192px近岸带;
                        // 等值点随锚点连续变化=零跳变。步进全<0.85(岸深>192px)
                        // =取最大偏移, 域心级错位由域心水内化处理, 深陆
                        // 残余由回水块兜底(罕见)。
                        float wRef4 = 0.85;
                        float stp4 = 24.0;
                        float wPr4 = wA4;
                        bool prOk4 = false;
                        [loop] for(int kP4 = 1; kP4 <= 8; kP4++){
                            float2 pT4 = anchorS + n4 * (stp4 * float(kP4));
                            float wT4 = waterAt3Scr(pT4);
                            if(wT4 >= wRef4){
                                float tI4 = (wRef4 - wPr4) / max(wT4 - wPr4, 1e-4);
                                float dI4 = stp4 * (float(kP4 - 1) + clamp(tI4, 0.0, 1.0));
                                // 屏幕偏移方向逆映射平面(保屏幕模长dI4)
                                float2 dirP4 = float2(n4.x, n4.y * fishViewCe);
                                float dpL4 = length(dirP4);
                                if(dpL4 > 1e-4)
                                    anchorF.xy += dirP4 / dpL4 * dI4;
                                prOk4 = true;
                                break;
                            }
                            wPr4 = wT4;
                        }
                        if(!prOk4){
                            float2 dirP4 = float2(n4.x, n4.y * fishViewCe);
                            float dpL4 = length(dirP4);
                            if(dpL4 > 1e-4)
                                anchorF.xy += dirP4 / dpL4 * (stp4 * 8.0);
                        }
                        // 偏移钳在活动域内 (mode4=位置圆盘内接方, mode1/2=发射盒)
                        anchorF.xy = clamp(anchorF.xy,
                                           boundsCnF.xy - boundsExtF.xy * 0.98,
                                           boundsCnF.xy + boundsExtF.xy * 0.98);
                        anchorVelF.xy *= 1.0 - 0.6 * mgn4;
                        anchorS = fishScrXY(anchorF, fishViewCe, fishViewSe);
                    }
                }
                // === 锚点域心黄金收缩 ===
                // 让行push有限(200pxS/6×spacing), 锚点Lissajous游走域(Rx=0.55×
                // boundsExt)常大于水域时让行后仍在岸上(waterAt3<0.5) → 下游
                // 目标黄金收缩逐鱼把成员压在岸线=全群贴岸排成岸线形状(V形湾
                // →V字队形)。域心→锚点方向黄金收缩
                // (0.75^k×8步)到水内=锚点恒贴岸内侧游走(沿岸巡游生态), 群槽位
                // 以水内锚点为基散布。全败(域心也深陆/路径无水)保持让行位置
                // (下游目标收缩兜底)。参考点=域心,
                // 全员一致=编队整体绕岸不打架。屏幕域收缩, 结果逆映射平面。
                anchorS = fishScrXY(anchorF, fishViewCe, fishViewSe);
                if(waterAt3Scr(anchorS) < 0.5){
                    float2 cnS8 = fishScrXY(boundsCnF, fishViewCe, fishViewSe);
                    float2 toA8 = anchorS - cnS8;
                    bool okA8 = false;
                    // 收缩取路径上水值最大点(非首个≥0.5点) — 首个0.5点=水面
                    // 边界, 锚点恒贴边→群槽位圈半侧出界=成员全方位贴边徘徊。
                    // 最大值点=路径最深处, 锚点沉入水内为槽位圈(Rg=5×spacing)
                    // 留出余量。
                    float bWA8 = -1.0; float2 bestA8 = anchorS;
                    [loop] for(int kA8 = 0; kA8 < 8; kA8++){
                        float tA8 = pow(0.75, float(kA8 + 1));
                        float2 pA8 = cnS8 + toA8 * tA8;
                        float wA8 = waterAt3Scr(pA8);
                        if(wA8 > bWA8){ bWA8 = wA8; bestA8 = pA8; }
                    }
                    if(bWA8 >= 0.5){
                        anchorF.xy = float2(bestA8.x,
                                            fishPlaneY(bestA8.y, anchorF.z,
                                                       fishViewCe, fishViewSe));
                        okA8 = true;
                    }
                    // 收缩全败(域心深陆, 如域心恰在桥/岛上)时拉回最近深水点 —
                    // 保持让行位置会让锚点滞留图外岸区, 群目标恒在图外导致
                    // 鱼贴边堆积。场点=屏幕px, 逆映射平面(保持z)。
                    if(!okA8 && waterFieldOk()){
                        float2 fldA8 = waterFieldAt(anchorS, true);
                        anchorF.xy = float2(fldA8.x,
                                            fishPlaneY(fldA8.y, anchorF.z,
                                                       fishViewCe, fishViewSe));
                    }
                }
            }
