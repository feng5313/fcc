// ============================================================================
// [cs_physics·body/b1p_lua_pin.hlsl] Lua钉住粒子 — 位置冻结/生物格占用/击杀脉冲
// (DX11译自 glsl/particle/physics/body/b1p_lua_pin.glsl)
// 管线位置: main()体, b1孤儿回收之后 b2类型参数之前
//
// extra3.y=pin模式编码(cs_lua_spawn写入, cs_lua_setstate可改): 10=落地块
// (hunt=0阻挡) 11=下落块(hunt=1驱离) 12=休眠空格(不占bio格不驱鱼,
// set_state专用); extra3.x=tag(kill_tagged位掩码匹配);
// extra2.x=infoLen(bio格info体长px).
// ⚠编码=10/11而非1/2: 鱼夺食相位槽extra3.y={1,2,3}(f0_wp_lib)与
// [1,2]判定区间重叠=相位1/2的鱼会被误判pin永久冻结。
//
// 钉住语义: 跳过全部行为物理(b2..c2), 仅保留视图跟随(与b4同式)+发射器
// 平移+视图增量; 生物网格幂等占格: 格不变=刷新info, 换格/出域=释放旧槽
// 重claim(满格/被鱼占失败→下帧重试, 下落块威胁驱离自然疏散)。
// 占格id=粒子idx+1: f1邻居扫描读particles[id-1](vel=0→chase=0不吃鱼,
// species=0x3FFF不与鱼同种), 体型比触发威胁驱离; 槽位占用→鱼满格阻挡+
// cs_emit出生拒绝。死亡(b1孤儿/d3)对所有类型通用bioReleaseOwner=自动释放。
//
// 击杀脉冲(钉住粒子不经过c2, 此处自查): uKillType/uKillEmitters[64]/
// uLuaKillTag[8]批量(x=type, y=tag值, z=掩码, w=enable; (tag&mask)==(值&mask)
// 命中; 首个w<=0.5即止)。
// 命中→velLife.w=-1 不return → 流经b2..d3标准死亡路径(bio槽释放+配额+freeList)。
// ============================================================================
    {
        float pinF = p.extra3.y;
        if (pinF >= 9.5 && pinF <= 12.5) {
            bool killP = (uKillType == int(p.typeColor.x));
            if (!killP) {
                int emIdK = int(p.extra.y);
                if (emIdK >= 0 && emIdK < 64 && uKillEmitterAt(emIdK) >= 0)
                    killP = true;
            }
            if (!killP) {
                // Lua标签击杀批量(8条, 首个w<=0.5即止)
                // w编码=1+排除代/256: 排除代∈[0,15]时命中块的gen位
                // 等于排除代则跳过(换血时杀旧代不误杀紧随出生的新代)
                [loop] for (int kt = 0; kt < 8 && !killP; kt++) {
                    if (uLuaKillTag[kt].w <= 0.5) break;
                    if (int(p.typeColor.x) != int(uLuaKillTag[kt].x)) continue;
                    uint tagFull = uint(max(p.extra3.x, 0.0));
                    uint tagU = tagFull & uint(uLuaKillTag[kt].z);
                    if (tagU == (uint(uLuaKillTag[kt].y)
                                 & uint(uLuaKillTag[kt].z))) {
                        float exG = floor((uLuaKillTag[kt].w - 1.0) * 256.0 + 0.5);
                        if (exG < -0.5 || exG > 15.5
                            || ((tagFull & 0xF00000u)
                                != uint(exG) * 1048576u))
                            killP = true;
                    }
                }
            }
            if (killP) {
                // 死亡路径: d3统一处理(bio槽释放/入freeList), 此帧不再钉住
                p.velLife.w = -1.0;
                if (slotEpoch[idx] == ep0) particles[idx] = p;
            } else {
                // 标签批量变换(move_tagged, 4槽): 命中→围绕pivot缩放+平移+size缩放
                bool mvHit = false;
                [loop] for (int mv = 0; mv < 4; mv++) {
                    if (uLuaMove[mv * 3].w <= 0.5) break;
                    if (int(p.typeColor.x) != int(uLuaMove[mv * 3].x))
                        continue;
                    uint tagM = uint(max(p.extra3.x, 0.0))
                              & uint(uLuaMove[mv * 3].z);
                    if (tagM == (uint(uLuaMove[mv * 3].y)
                                 & uint(uLuaMove[mv * 3].z))) {
                        float2 pvM = float2(uLuaMove[mv * 3 + 1].w,
                                            uLuaMove[mv * 3 + 2].x);
                        float scM = uLuaMove[mv * 3 + 1].z;
                        p.posSize.xy = pvM + (p.posSize.xy - pvM) * scM
                                     + uLuaMove[mv * 3 + 1].xy;
                        p.posSize.w *= uLuaMove[mv * 3 + 2].y;
                        mvHit = true;
                    }
                }
                // --- 视图跟随: 锚点绝对定位(幂等) ---
                // extra3.zw=出生锚(图片归一化坐标, +10哨兵编码[7.5,13.5]):
                // pos = imgRect.min + anchor×imgRect.size — 物理CS多次
                // dispatch/跳帧/RT量化跳变(含图像居中平移分量)/cap降采样
                // 全免疫。旧增量比例法(uWindParams.w/uViewScale2绕枢轴)
                // 在RT量化帧丢失平移分量+多dispatch重复应用=累计漂移
                // (实测纵横压扁2:1), 仅作无锚点旧粒子兜底保留。
                // 尺寸出生时定死(与鱼一致): VS按rtH基准显示, 缩放自动等比。
                bool ancOK = uImgContent.z > 1.0 && uImgContent.w > 1.0
                          && abs(p.extra3.z - 10.0) < 4.5
                          && abs(p.extra3.w - 10.0) < 4.5;
                if (ancOK) {
                    // move/发射器位移后重导出锚点(防绝对定位回弹覆盖位移)
                    int emIdP = int(p.extra.y);
                    if (emIdP >= 0 && emIdP < uEmitterWindCount) {
                        float2 shP = emitters[emIdP].emitShift.xy;
                        if (abs(shP.x) > 1e-6 || abs(shP.y) > 1e-6) {
                            p.posSize.xy += shP;
                            mvHit = true;
                        }
                    }
                    if (abs(uFrameParams.z) + abs(uFrameParams.w) > 1e-9) {
                        p.posSize.xy += uFrameParams.zw;
                        mvHit = true;
                    }
                    if (mvHit) {
                        float2 aN = (p.posSize.xy - uImgContent.xy)
                                  / uImgContent.zw;
                        p.extra3.zw = clamp(aN, float2(-2.5, -2.5), float2(3.5, 3.5))
                                    + float2(10.0, 10.0);
                        // move的sizeScale同样重导出进尺寸锚(防覆盖);
                        // 锚语义=size/h×rtH/1080(消费式的逆运算)
                        if (p.extra.w > 0.0 && uScreenRT.y > 1.0)
                            p.extra.w = p.posSize.w * uScreenRT.y
                                      / (uImgContent.w * 1080.0);
                    }
                    p.posSize.xy = uImgContent.xy
                                 + (p.extra3.zw - float2(10.0, 10.0)) * uImgContent.zw;
                    // 尺寸锚(extra.w>0): size=锚×imgRect.h×1080/rtH; 不变式
                    // imgRect≡RT世界域(main_dx11帧末按最终FBO推送) ⇒
                    // size≡锚×1080出生定死; VS×(rtH/1080)绘制=锚×rtH RTpx,
                    // overlay整幅RT→AABB拉伸后屏上∝AABB_H(图片高), 与格距
                    // (cell=imgRect.h/20)恒定比例 — cap/量化滞回/RT步进/窗口
                    // resize/缩放全幂等, 出生后零重算(#9511)。
                    // (imgRect≠RT域时: 滞回期RT滞留1344vs图片668 → 锚点压至
                    //  RT中央半高+屏上半尺寸=#9513根因; 旧式size=锚×h的
                    //  0.68~1.30漂移为同类问题的无量化版本)
                    if (p.extra.w > 0.0 && uScreenRT.y > 1.0)
                        p.posSize.w = p.extra.w * uImgContent.w
                                    * 1080.0 / uScreenRT.y;
                } else {
                    float viewScaleP = uWindParams.w;
                    float viewScaleYP = uViewScale2.x;
                    if (abs(viewScaleP - 1.0) > 1e-4
                        || abs(viewScaleYP - 1.0) > 1e-4) {
                        float2 pivotP = float2(uBoundsMin.w, uBoundsMax.w);
                        p.posSize.xy = pivotP
                                     + (p.posSize.xy - pivotP)
                                       * float2(viewScaleP, viewScaleYP);
                    }
                    // z同步等比: pin粒子xyz都是世界空间坐标, bio占格按xyz
                    // 寻址, 只缩xy会使z滞留旧域(缩放后网格域变化→占格漂移)
                    int emIdP = int(p.extra.y);
                    if (emIdP >= 0 && emIdP < uEmitterWindCount) {
                        float2 shP = emitters[emIdP].emitShift.xy;
                        if (abs(shP.x) > 1e-6 || abs(shP.y) > 1e-6) {
                            p.posSize.x += shP.x;
                            p.posSize.y += shP.y;
                        }
                    }
                    p.posSize.xy += uFrameParams.zw;
                }
                // --- 尺寸跟随(无锚粒子: 出生定死+增量等比) ---
                // size×=√(vs×vsY)与b4水花/水波同式: 缩放事件增量乘法。
                // (uWindParams.w=本帧RT比, CPU上传后复位, 单次消费防重复施加)
                // 尺寸锚粒子(extra.w>0)豁免: 锚已绝对恒定(≡锚×1080, 见上),
                // 再乘RT比=同帧瞬态误差(下帧锚覆盖自愈, 但RT量化步进密集时
                // 表现为尺寸抖动)。
                if (p.extra.w <= 0.0
                    && (abs(uWindParams.w - 1.0) > 1e-4
                    || abs(uViewScale2.x - 1.0) > 1e-4)) {
                    p.posSize.w = clamp(
                        p.posSize.w * sqrt(uWindParams.w * uViewScale2.x),
                        2.0, 400.0);
                }
                // z宽比等比跟随(两路径共用): 比例乘积telescoping; z无居中
                // 平移分量; 缩放帧多dispatch重复应用有界且bio占格自愈
                if (abs(uWindParams.w - 1.0) > 1e-4) p.posSize.z *= uWindParams.w;
                // --- 生物网格幂等占格 (pin12休眠=空格: 不占格不驱鱼) ---
                bool dormantP = pinF >= 11.5;
                if (uBioGrid.x > 0.5 && !dormantP) {
                    uint pidP = idx + 1u;
                    bool huntP = (pinF >= 10.5);   // 11=下落块(hunt驱离)
                    uint packP = bioPackInfo(max(p.extra2.x, 1.0),
                                             0x3FFFu, huntP, false);
                    uint cellP;
                    bool inGridP = bioCellOf(p.posSize.xyz, cellP);
                    uint ownP0 = bioOwnerAt(idx, 0);
                    bool needP = !inGridP
                              || ownP0 == 0u
                              || ((ownP0 - 1u) >> 2) != cellP;
                    if (needP) {
                        // 出域/换格/未占: 释放全部旧槽后重claim
                        bioReleaseOwner(pidP, idx);
                        if (inGridP) {
                            int sP = bioClaim(cellP, pidP, packP);
                            if (sP >= 0)
                                bioOwnerSet(idx, 0,
                                    cellP * 4u + uint(sP) + 1u);
                            // claim失败(满格): 下帧重试
                        }
                    } else {
                        // 格不变: info单写者刷新(hunt位/体长动态可信)
                        bioCellSetInfo(((ownP0 - 1u) >> 2),
                                       int((ownP0 - 1u) & 3u), packP);
                    }
                }
                if (slotEpoch[idx] == ep0) particles[idx] = p;
                return;
            }
        }
    }
