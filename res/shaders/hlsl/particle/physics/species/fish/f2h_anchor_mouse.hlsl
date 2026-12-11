// ============================================================================
// [cs_physics·species/fish/f2h_anchor_mouse.hlsl] 群锚点鼠标统一导向(行为目标级): 吸引锚点60%滑移/驱离推离1.5R外/逃离期拉拽豁免 — 锚点纯函数偏移(全体成员同值=编队一致)
// (f2_waypoint_school.hlsl行为域拆分#3343纯搬运; 源DX11译自 glsl/particle/physics/species/fish/f2_waypoint_school.glsl)
// 管线位置: main()体
// ============================================================================

            // === 群锚点鼠标统一导向(行为目标级) ===
            // 锚点=群的家基地: 锚点若无视鼠标 — 驱散时槽位弹簧把躲开的
            // 成员拉回原锚点=整群缩团对抗驱散; 吸引时锚点仍在发射区游走
            // =偏离鼠标漂移团。故锚点纯函数偏移(全体成员同值=编队一致,
            // 无状态无速度/位置硬改; 下游黄金收缩仍把锚点钳在水内):
            //   吸引: 锚点向鼠标60%滑移(鼠标进入1.6R范围线性渐入)
            //         → 群团以鼠标位置为中心;
            //   驱散: 锚点被推离至1.5R外(线性连续) → 整群让位被驱离。
            // R=|发射器attract|×图宽/2(与per-fish影响半径同式, 负值×0.165同缩,
            // ×uMouseRadiusScale.x与per-fish影响半径同步缩放)。
            if(isSchool && !schoolShow && abs(fishMouseAttract) > 0.001){
                float RAnc = abs(fishMouseAttract)
                           * (uBoundsMax.x - uBoundsMin.x) * 0.5
                           * ((fishMouseAttract < 0.0) ? 0.165 : 1.0)
                           * uMouseRadiusScale.x;
                // 驱离半径(#2040): |attract|线性映射1~20格(同检测端)
                {
                    float gszA6 = max(bioGridStep().x, bioGridStep().y);
                    if(fishMouseAttract < 0.0)
                        RAnc = lerp(gszA6, 20.0 * gszA6,
                                    clamp(abs(fishMouseAttract), 0.0, 1.0));
                }
                float2 anchP6 = anchorF.xy;
                // 锚点视补偿 — aDv.y=光标屏y−锚点视投影y
                // (锚点自身y/z经Rx(Δ); per-particle补偿值混入本粒子z=锚点域错位)。
                // Δ=0时≡fishMouseCpS-anchP6。
                float2 aDv = float2(fishMouseCpS.x - anchP6.x,
                                    uMouse.y - (anchP6.y * fishViewCe
                                                - anchorF.z * fishViewSe));
                float aD = length(aDv);
                if(aD > 1.0){
                    // 吸引拉拽豁免逃离期(事件航点持有 extra3.x<-262144.5
                    // /威胁冷却extra2.x): 逃离航段游完前锚点保持Lissajous
                    // 基准 — 否则锚点被拽回点击点=驱离被抵消(连点环带抖动
                    // 成因之一); 到达后恢复拉拽=自然回游。全体成员同帧同写
                    // 同值=编队一致不撕裂。驱离push(attract<0)不受影响。
                    bool anchSup = ((p.extra2.x > time
                                     && p.extra2.x < time + 60.0)
                                    || p.extra3.x < -262144.5);
                    if(fishMouseAttract > 0.0 && !anchSup){
                        float pullA = clamp(1.0 - aD / max(RAnc * 1.6, 1.0),
                                            0.0, 1.0);
                        anchorF += float3(aDv, 0.0) * (0.6 * pullA);
                    } else if(fishMouseAttract < 0.0){
                        float pushA = max(0.0, RAnc * 1.5 - aD);
                        anchorF -= float3(aDv, 0.0) / aD * pushA;
                    }
                }
            }
