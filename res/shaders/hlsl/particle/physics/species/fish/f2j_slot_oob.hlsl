// ============================================================================
// [cs_physics·species/fish/f2j_slot_oob.hlsl] 编队槽位(饵球/纺锤: 槽位贴锚航向慢漂交换, targetF=anchorF)+出格回返兜底(无航点出格鱼钳回格内) — f2域收口
// (f2_waypoint_school.hlsl行为域拆分#3343纯搬运; 源DX11译自 glsl/particle/physics/species/fish/f2_waypoint_school.glsl)
// 管线位置: main()体
// ============================================================================


            // === 编队槽位 (鱼群特有形态: 饵球/纺锤; 飞鸟槽位+锚点架构) ===
            // 行进向=锚速方向(编队长轴恒与群行进一致, 真洄游语义)
            // 小鱼群(5)=饵球; 大鱼群/锦鲤群/鲑鱼群(6/7/8)=松散纺锤;
            // 洄游群(9)flock0永不入isSchool
            // type6侧视带槽位显示面 — 编队前向/横向取锚速显示面分量
            // (fwd=(vx,vz), lat⊥), 纵深偏移轴取y(z=显示竖直轴, 用z会撕裂
            // 阵形)。
            float2 fwdF2 = anchorVelF.xy;
            float fwdLenF = length(fwdF2);
            fwdF2 = (fwdLenF > 0.5) ? fwdF2 / fwdLenF : float2(1.0, 0.0);
            float2 latF2 = float2(-fwdF2.y, fwdF2.x);
            // 槽位贴在锚的航向上, 慢漂交换位置. 不绕锚转圈.
            float colF = frac(sin(seed * 12.9898) * 43758.5453);
            float rowF = frac(sin(seed * 78.233) * 24634.634);
            float alongF = (rowF - 0.5) * spacing * (fsv == 5 ? 1.6 : 2.4);
            float wideF = (colF * 2.0 - 1.0) * spacing * (fsv == 5 ? 1.4 : 2.0);
            float2 driftF = float2(sin(time * 0.23 + seed * 6.1),
                                   cos(time * 0.19 + seed * 4.7)) * spacing * 0.45;
            float3 slot8 = float3(fwdF2 * alongF + latF2 * wideF + driftF,
                                  (frac(sin(seed * 4.1) * 917.1) - 0.5) * spacing * 0.35);
            targetF = anchorF;
        }
        // === 出格回返(无航点兜底) — 出格鱼决策已不设格内门(航点=格内
        // 点自然带回); 本块仅接管**无存储航点**的出格鱼(旧注释场景:
        // 航点机器全跳过的停摆), 有航点时覆写targetF=身后最近格内点=
        // 擦边180°掉头(出格→掉头→回格→再出格乒乓), 已修复不覆写。
        // 洄游恒向(mode3)/展台静态豁免(各自主行为承载)。
        if(uBioGrid.x > 0.5 && !bioInGrid && !fleeAll6
           && p.extra3.x >= -1.5
           && fishModeF != 3 && !schoolShow && !fishStatic){
            float3 gszR = bioGridStep();
            float3 tgtR = clamp(pos,
                                uBioGridMin + gszR * 1.5,
                                uBioGridMax - gszR * 1.5);
            targetF = tgtR;
            if(isSchool && !attOn){
                float3 toR = tgtR - pos;
                float dR = length(toR);
                anchorF = tgtR;
                anchorVelF = (dR > 1.0 && schoolPace > 1.0)
                           ? (toR / dR) * schoolPace : float3(0.0, 0.0, 0.0);
            }
        }
