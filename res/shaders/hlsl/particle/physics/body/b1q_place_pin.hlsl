// ============================================================================
// [cs_physics·body/b1q_place_pin.hlsl] #12295 摆放模式冻结粒子
// 管线位置: main()体, b1p_lua_pin之后 b2_type_params之前
//
// 命中条件: 归属发射器emitters[extra.y].emitShift.z>0.5(CPU上传——发射位置=
// 固定位置(mode4)+半径0(Box0点发射)的叶族/纸片/动态mesh域(器物/导入模型)),
// 且粒子类型=发射器本类型(同发射器spawn的子粒子如器物碎片不钉, 见块内);
// #2617 槽位冲突根修: emitShift.z被流光(4)复用为亮度vfxD(默认0.9>0.5),
// 仅z>0.5单判必误冻流光 — 须加摆放域门(bev∈[0,3]∪[18,∞), 同CPU placeTy)。
//
// 语义: 粒子=图片上的静物 —
//  · 位置钉死=发射器中心posShape.xy(CPU每帧applyEmitterPose/
//    syncAllEmitterTransforms维护: 位置滑条/图片缩放/RT量化全跟随;
//    b4的shiftXY/frameDelta增量对位置冗余, 尺寸经VS screenScale=rtH/1080
//    自动等比, 均无需再消费)
//  · 尺寸实时同步=lifeParams.z(面板大小/滚轮)×uTypeSizeScale(registry
//    #12296器物=5) — 与cs_emit出生同式, 滑条/滚轮拖动当帧生效
//  · 姿态实时同步=dirCone.xy(前缀十字标记右键拖拽placeYaw/Pitch):
//    mesh域(17/18)→extra2.xy轨道相机(VS同源Ry·Rx消费); 叶族→rotation.xy
//    (roll屏幕自旋/pitch翻折)
//  · 免一切物理(重力/风力/气浪/浮力/扭矩/鼠标), 寿命正常流逝(默认30顶格
//    =1e5≈27.7h常驻; 有限寿命到寿走d3统一回收→发射器重生)
//  · kill脉冲(uKillType/uKillEmitters)与出图销毁(#12294, d2同款3D bounds)
//    仍生效 — 命中→velLife.w=-1不return, 流经b2..d3标准死亡路径
//    (配额归还/freeList入栈全链不变)
// ============================================================================
    {
        int emIdQ = int(p.extra.y);
        // typeParams.x=发射器本类型 — 仅钉住本类型粒子: 同发射器quota外
        // spawn的子粒子(器物碎片type=19≠母体18)不钉, 碎片需自有物理
        // (自由落体/落水浮沉), extra.y=母体emId仅作参数查表归属。
        uint tyQ = min(uint(p.typeColor.x), 63u);
        uint bevQ = uBehaviorAliasAt(tyQ);
        // #2617 摆放域门(同CPU placeTy口径): 流光(4)亮度vfxD复用emitShift.z
        // 槽(默认0.9>0.5), 仅摆放域(叶族[0,3]∪mesh[18,∞))粒子可被冻结 —
        // 否则流光被误钉死发射器中心+速度清零(merge 0540ef77a回归)。
        bool placeDomQ = (bevQ <= 3u) || (bevQ >= 18u);
        if (emIdQ >= 0 && emIdQ < 64 && emIdQ < uEmitterWindCount
            && placeDomQ
            && emitters[emIdQ].emitShift.z > 0.5
            && emitters[emIdQ].typeParams.x == p.typeColor.x) {
            bool killQ = (uKillType == int(p.typeColor.x));
            if (!killQ && uKillEmitterAt(emIdQ) >= 0) killQ = true;
            if (killQ) {
                p.velLife.w = -1.0;   // 死亡路径: d3统一回收
                if (slotEpoch[idx] == ep0) particles[idx] = p;
            } else {
                EmitterGPU emQ = emitters[emIdQ];
                // --- 位置钉死 = 发射器中心 ---
                p.posSize.x = emQ.posShape.x;
                p.posSize.y = emQ.posShape.y;
                p.posSize.z = emQ.posShape.z;
                // --- 尺寸实时同步(面板大小/滚轮) × sizeScale ---
                float szScQ = (tyQ >= 18u) ? uTypeSizeScaleAt(tyQ) : 1.0;
                if (tyQ <= 1u)
                    szScQ = plantShape(tyQ, p.typeColor.y, emQ.extraParams.w).y;
                p.posSize.w = max(emQ.lifeParams.z, 0.1) * max(szScQ, 0.0001);
                // (#12366尺寸根治: 真实比例已烘焙进mesh顶点
                //  kArtMeshScale — 钉定尺寸不再乘变体user.w)
                // --- 姿态实时同步(右键拖拽旋转) ---
                if (bevQ == 17u || bevQ == 18u) {
                    p.extra2.x = emQ.dirCone.x;   // yaw
                    p.extra2.y = emQ.dirCone.y;   // pitch
                } else {
                    p.rotation.x = emQ.dirCone.x; // roll
                    p.rotation.y = emQ.dirCone.y; // pitch(翻折)
                }
                // --- 速度/角速度清零(yz=seed/形状参数保留) ---
                p.velLife.x = 0.0; p.velLife.y = 0.0; p.velLife.z = 0.0;
                p.angVel.x = 0.0; p.angVel.w = 0.0;
                // --- 寿命正常流逝(位置/姿态冻结≠寿命冻结; 默认30顶格=1e5
                //     ≈27.7h常驻): 有限寿命静物到寿→-1走d3统一回收+发射器
                //     重生; FS出生淡入经ageSec(=initLife−life)自然完成 ---
                p.velLife.w -= uFrameParams.x;
                // --- 出图销毁(#12294): d2同款3D bounds ---
                bool oobQ = p.posSize.x < uBoundsMin.x ||
                            p.posSize.x > uBoundsMax.x ||
                            p.posSize.y < uBoundsMin.y ||
                            p.posSize.y > uBoundsMax.y ||
                            p.posSize.z < uBoundsMin.z ||
                            p.posSize.z > uBoundsMax.z;
                bool deadQ = oobQ || p.velLife.w <= 0.0;
                if (deadQ) p.velLife.w = -1.0;
                // --- 破损=1.0完全碎裂(#12292/#12304): 不再钉住 — 落回标准链,
                //     c2碎裂块从钉定位置spawn切割碎片(碎片自有自由落体/
                //     浮沉物理+配额持锁#12349), 母体c2即亡(d3回收)。门控与
                //     c2碎裂块逐字同源(behavior18+density>0已在域内+user.y
                //     哨兵∈[100,164)+非球变体vvQ<8 — 球类泄气变瘪不碎裂
                //     #12304) — 叶族/导入模型等vfxB语义不同的摆放类型满档
                //     vfxB不误触发解冻; 破损<0.999=VS piece位移/缺片+FS脏旧,
                //     保持冻结。 ---
                bool shatterQ = false;
                if (bevQ == 18u && emQ.velParams.y >= 0.999f) {  // velParams.y=vfxB
                    int tbQ = uTexBaseAt((int)tyQ);
                    if (tbQ >= 0) {
                        uint vvQ = uint(clamp(p.typeColor.y - float(tbQ),
                                              0.0, 255.0));
                        if (vvQ != 1u && vvQ != 6u && vvQ < 8u) {   // 变瘪类(易拉罐1/油桶6/球8/9)不碎裂走morph
                            float4 usrQ = varParams[tyQ * 1024u + vvQ * 4u + 3u];
                            shatterQ = (usrQ.y >= 100.0 && usrQ.y < 164.0);
                        }
                    }
                }
                // #12349 破损前值存档(未碎裂存活帧): 碎裂帧c2按上帧状态
                // 选片(组成当前可见状态); 出生extra2.z=0→出生即碎=完整全片
                if (!deadQ && !shatterQ)
                    p.extra2.z = clamp(emQ.velParams.y, 0.0, 1.0);
                if (slotEpoch[idx] == ep0) particles[idx] = p;
                if (!deadQ && !shatterQ) return;  // 冻结存活: 跳过b2..d3全部后续
            }
        }
    }
