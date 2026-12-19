// ============================================================================
// [cs_physics·species/fish/f0_wp_lib.hlsl] 水域采样waterAt3 + 生物格航点库(bioStepWp/wpAvoid*/attractWpCell) — 鱼域专用
// (DX11译自 glsl/particle/physics/species/fish/f0_wp_lib.glsl)
// 管线位置: 翻译单元声明区
// ============================================================================


// mask感知采样(判定域=屏幕px) — 图内=mask真值(边缘带赦blur软边)。
// 边缘带(距矩形边<14px)也
// 视为水 — mask栅格blur软边(256res×blur1≈4-8px渐变)在图片最后几像素
// 值<0.5, 软推把它当岸推回=边缘隐形墙; 边缘带放行=鱼流畅穿出图。
// 边缘带只豁免blur软边(raw>0.25), 不豁免深地(raw≈0)。
// 图外=贴边最近点求值 — local钳到矩形内, 逆变换
// 回屏幕采样(maskLocal19逆: pos=center+(c·lx−s·ly, −(s·lx+c·ly))同源y翻转):
//   水贴边处=水面延续(=水, 放行穿出图边, 不改速度方向; 鱼整体出图由oob
//   销毁处理, 不滞留图外);
//   陆贴边处=陆(延伸常量场: 不穿越陆地, 梯度≈0不再产生图边推回)。
// #2100 海洋3D模式(uOceanAlignA.x>0.5): 水面=图内mask域(3D海洋几何,
// 折射/波面以图片域为界) → 图外=岸硬拒(2D水波"无限水面延伸"语义关闭;
// 实测鱼y分布131.8%出域/60%沉图片底部外的根因=图外贴边放行)。
float waterAt3Scr(float2 scrPx){
    float2 rH19;
    float2 l19 = maskLocal19(scrPx, rH19);
    float2 sPx = scrPx;
    if(abs(l19.x) > rH19.x || abs(l19.y) > rH19.y){
        if(uOceanAlignA.x > 0.5) return 0.0;   // 海洋模式: 图外=岸
        // 图外: 贴边最近点(角域clamp=角点)
        float2 lc19 = clamp(l19, -rH19, rH19);
        sPx = float2(uFishMaskRect.x + uWaterMaskCosSin.x*lc19.x
                                            - uWaterMaskCosSin.y*lc19.y,
                     uFishMaskRect.y - uWaterMaskCosSin.y*lc19.x
                                            - uWaterMaskCosSin.x*lc19.y);
    }
    float dE = min(rH19.x - abs(l19.x), rH19.y - abs(l19.y));  // 图外为负<14恒赦
    float raw3 = waterMaskAt(sPx);
    if(dE < 14.0 && raw3 > 0.25) return 1.0;  // 只赦blur软边, 不赦深地
    return raw3;
}
// 水面mask采样(平面3D点视投影版) — 鱼位置判定统一出口:
// pos平面系+ce/se(b3修正链fishViewCe/fishViewSe)→屏幕px→waterAt3Scr。
// Δ=0(ce=1,se=0)恒等旧平面采样。
float waterAt3P(float3 p, float ce, float se){
    return waterAt3Scr(fishScrXY(p, ce, se));
}

float3 bioCellCenter(int cell){
    float3 gsz = bioGridStep();
    return uBioGridMin + (float3(bioCellXYZ(uint(cell))) + 0.5) * gsz;
}

// #2079 航点亚格抖动中心: 格中心精度使小水域轨迹=固定网格多边形
// (循环转圈无随机性观感) — 确定性hash(cell,航点所有者idx,~3s纪元)偏移:
// xy±0.40格/z±0.25格(z偏收紧=带沿目标不推z出带)。跨帧稳定免存储,
// 不同格/不同鱼各异; 纪元floor(time/3)使同格重访点也变化(彻底破环,
// 纪元切换目标点仅跳±5px=seek平滑无感); 偏移恒格内(同格水值语义
// 不变, 决策/终检/避让仍格级零风险, 仅seek消费端轨迹自然化)。
// 所有者idx传航点归属鱼(成员消费头鱼航点传头鱼idx=与头鱼自身消费
// 同点, 群目标不分裂)。
// #10478(风主): 航点=格内任意精确3D坐标 — 本hash重建已被精确偏移
// 存储(wpExact, extra.x槽)取代, 保留仅供历史参考(无调用)。
float3 wpJitCenter(int cellJ, uint ownerJ){
    float3 cJ = bioCellCenter(cellJ);
    float3 gszJ = bioGridStep();
    float fJ = float(cellJ) + floor(uWindParams.z * 0.33) * 17.0;
    float oJ = float(ownerJ);
    float h1 = frac(sin(fJ * 12.9898 + oJ * 78.233) * 43758.5453);
    float h2 = frac(sin(fJ * 39.3467 + oJ * 12.1231) * 43758.5453);
    float h3 = frac(sin(fJ * 73.1562 + oJ * 93.9872) * 43758.5453);
    return cJ + float3((h1 - 0.5) * gszJ.x * 0.80,
                       (h2 - 0.5) * gszJ.y * 0.80,
                       (h3 - 0.5) * gszJ.z * 0.50);
}

// === #10478/#10488 精确航点坐标(风主: 航点=格内任意精确3D坐标) ===
// 存储: extra3.x=格索引(域合法性/到达判定/事件编码锚, 不变) +
// extra.x=格内xyz偏移编码(各8bit量化[-0.5,0.5]格, 打包2^24=
// float32尾数精确域, 精度格/256≈0.3px) — x/y/z三轴全连续,
// 决策意图(方向×距离)零格离散(z=格点阵是轴向倾向源头, #10488)。
// 决策端写编码(决策意图点: 扇区命中=fromPos+ndR×dK/兜底事件=连续点),
// 消费端解码=格中心+精确偏移。
float wpEncOff(float3 offG){
    float3 c = clamp(offG, float3(-0.5, -0.5, -0.5), float3(0.5, 0.5, 0.5))
             + 0.5;
    return float(int(clamp(c.x, 0.0, 1.0) * 255.0 + 0.5) * 65536
               + int(clamp(c.y, 0.0, 1.0) * 255.0 + 0.5) * 256
               + int(clamp(c.z, 0.0, 1.0) * 255.0 + 0.5));
}
float3 wpExact(int cellE, float packedE){
    float3 cE = bioCellCenter(cellE);
    float3 gszE = bioGridStep();
    float nE = max(packedE, 0.0);
    if(nE > 16777215.0) nE = 0.0;   // 域外防御(负/NaN/脏数据→格中心)
    int kE = int(nE + 0.5);
    float ox = float(kE / 65536) / 255.0 - 0.5;
    float oy = float((kE / 256) % 256) / 255.0 - 0.5;
    float oz = float(kE % 256) / 255.0 - 0.5;
    return float3(cE.x + ox * gszE.x, cE.y + oy * gszE.y, cE.z + oz * gszE.z);
}

// 格子中心必须在鱼真正能停住的域里. 圆盘/方盒外的空格会被边墙挡成贴边滑行.
// diskR>0.5 用圆盘, 否则用方盒. mask开时还得在水里. 不读视角.
// z(水深)域=生物网格全域 — 深水/浅水由网格决定(格1..62
// 全合法), 与游动域(domExt=0.4×缩放)/视角无关; xy仍按活动域验收。
bool bioWpInside(float3 ctr, float3 domCn, float3 domExt, float diskR){
    float3 gsz = bioGridStep();
    float padX = gsz.x * 0.75;
    float padY = gsz.y * 0.75;
    if(diskR > 0.5){
        float lim = max(diskR - max(padX, padY), diskR * 0.55);
        if(length(ctr.xy - domCn.xy) > lim) return false;
    } else {
        if(abs(ctr.x - domCn.x) > max(domExt.x - padX, domExt.x * 0.55)) return false;
        if(abs(ctr.y - domCn.y) > max(domExt.y - padY, domExt.y * 0.55)) return false;
    }
    float gzZi = max(bioGridStep().z, 1e-4);
    return (ctr.z > uBioGridMin.z + gzZi * 1.5 && ctr.z < uBioGridMax.z - gzZi * 1.5);
}

// 网格最外层, 以及活动域墙内一圈, 都是边界格. 边界格算越界.
// z rim=格1/62(网格深度域墙1格让行, 与x/y域墙rim同语义 — z深度
// 端不再无条件合法, 航点不贴深度极值格=钉顶/钉底防御#9333)。
bool bioCellRim(int3 c, float3 domCn, float3 domExt, float diskR){
    int3 dimR = int3(bioDim());
    int3 rimMx = dimR - int3(1, 1, 1);
    if(any(c <= int3(0, 0, 0)) || any(c >= rimMx))
        return true;
    if(c.z <= 1 || c.z >= dimR.z - 2)
        return true;
    float3 gsz = bioGridStep();
    float3 ctr = bioCellCenter(int(bioCellIndex(c)));
    if(diskR > 0.5){
        float lim = max(diskR - max(gsz.x, gsz.y), diskR * 0.55);
        if(length(ctr.xy - domCn.xy) > lim) return true;
    } else {
        if(abs(ctr.x - domCn.x) > max(domExt.x - gsz.x, domExt.x * 0.55)) return true;
        if(abs(ctr.y - domCn.y) > max(domExt.y - gsz.y, domExt.y * 0.55)) return true;
    }
    return false;
}

int bioMirrorAxis(int v){
    if(v < 0) v = -v;
    if(v > 63){
        v = 126 - v;
        if(v < 0) v = 0;
        if(v > 63) v = 63;
    }
    return v;
}


// === 事件逃离方向(背离鼠标3D射线/威胁点位置, 调用方构建)归一 ===
float3 fleeDirStable(float3 away3, float3 velV){
    float aL = length(away3);
    if(aL < 1e-3){
        float vl0 = length(velV);
        return (vl0 > 1e-3) ? velV / vl0 : float3(1.0, 0.0, 0.0);
    }
    return away3 / aL;
}

// === 沿背离向取网格域内最远可达点(射线-盒出口截断=保满距离) ===
// 逃离几何与轴向无关: 方向=背离鼠标射线/威胁点(调用方构建), 航点=沿该
// 方向在网格域内的射线出口(满距离截断); 出口可达<50%期望距(墙/角遮挡)
// →前向扇形摆向(0/±45/±90°, dot≥0)取可达最长者; 前向扇全空才允许
// 回头兜底(±135/180°) — 距离优先只在前向扇内做, 否则远离边界处回头
// 出口恒最长=航点掉头=边界环带振荡。落岸(mask)候选无效取次优。
// 一次事件一次决策由调用方承载。
// ceW/seW=判定视投影角(b3修正链): 候选点平面3D视投影屏幕px采样mask。
// wmOn=水面mask约束有效性(#2225: 全屏mode5鱼恒false=候选不验水)。
float3 fleeRayGoal(float3 fromPos, float3 dirAway, float wantD,
                 float3 domCn, float3 domExt, float diskR,
                 float ceW, float seW, bool wmOn){
    float3 d = (length(dirAway) > 1e-3) ? normalize(dirAway)
                                      : float3(1.0, 0.0, 0.0);
    float3 gszC = bioGridStep();
    float3 loB = uBioGridMin + gszC * 1.5;
    float3 hiB = uBioGridMax - gszC * 1.5;
    float minD = wantD * 0.5;
    float bestTF = -1.0, bestTB = -1.0, bestFwdF = -2.0;
    float3 bestPF = fromPos, bestPB = fromPos;
    [loop] for(int kR = 0; kR < 7; ++kR){
        float aR = (kR == 0) ? 0.0
                 : ((kR % 2 == 1) ? 0.7853982 * float((kR + 1) / 2)
                                  : -0.7853982 * float(kR / 2));
        float caR = cos(aR), saR = sin(aR);
        float3 nR = float3(caR * d.x - saR * d.y,
                           saR * d.x + caR * d.y, d.z);
        // 射线-盒出口距离(网格域∩活动域)
        float tEx = 1e9;
        if(nR.x >  1e-5) tEx = min(tEx, (hiB.x - fromPos.x) / nR.x);
        else if(nR.x < -1e-5) tEx = min(tEx, (loB.x - fromPos.x) / nR.x);
        if(nR.y >  1e-5) tEx = min(tEx, (hiB.y - fromPos.y) / nR.y);
        else if(nR.y < -1e-5) tEx = min(tEx, (loB.y - fromPos.y) / nR.y);
        if(nR.z >  1e-5) tEx = min(tEx, (hiB.z - fromPos.z) / nR.z);
        else if(nR.z < -1e-5) tEx = min(tEx, (loB.z - fromPos.z) / nR.z);
        if(domExt.x > 1.0){
            if(nR.x >  1e-5) tEx = min(tEx, (domCn.x + domExt.x - fromPos.x) / nR.x);
            else if(nR.x < -1e-5) tEx = min(tEx, (domCn.x - domExt.x - fromPos.x) / nR.x);
            if(nR.y >  1e-5) tEx = min(tEx, (domCn.y + domExt.y - fromPos.y) / nR.y);
            else if(nR.y < -1e-5) tEx = min(tEx, (domCn.y - domExt.y - fromPos.y) / nR.y);
            if(nR.z >  1e-5) tEx = min(tEx, (domCn.z + domExt.z - fromPos.z) / nR.z);
            else if(nR.z < -1e-5) tEx = min(tEx, (domCn.z - domExt.z - fromPos.z) / nR.z);
        }
        if(diskR > 0.5){
            // 射线-圆盘出口(活动域为圆盘时xy按半径截断)
            float2 rvD = fromPos.xy - domCn.xy;
            float bD = dot(rvD, nR.xy);
            float rD = max(diskR - gszC.x * 1.5, diskR * 0.55);
            float cD = dot(rvD, rvD) - rD * rD;
            float disc = bD * bD - cD;
            tEx = (disc > 0.0) ? min(tEx, max(-bD + sqrt(disc), 0.0)) : 0.0;
        }
        tEx = clamp(tEx, 0.0, wantD);
        if(tEx < 1.0) continue;
        float3 pB = fromPos + nR * tEx;
        if(wmOn && waterAt3P(pB, ceW, seW) < 0.5) continue;
        if(kR == 0 && tEx >= minD) return pB;   // 原方向可达过半=保方向直出
        // 前向扇(dot≥0, 含±90°贴墙滑行)内距离优先; 回头候选(±135/180°)
        // 仅当前向扇全空时兜底 — 远离边界处回头出口恒最长, 距离优先选中
        // 它=航点掉头=边界环带振荡(实测dmed冻结785px抖动根源)
        float fwdR = nR.x * d.x + nR.y * d.y;
        if(fwdR >= -0.001){
            // 平手带(±10px)内按与背离向对齐度(fwdR)择优 — 纯几何基准
            // (d随鱼移动慢变=跨帧稳定), 禁用速度参考(振荡反馈=放大抖动)
            if(tEx > bestTF + 10.0){
                bestTF = tEx; bestPF = pB; bestFwdF = fwdR;
            } else if(tEx > bestTF - 10.0 && fwdR > bestFwdF){
                bestTF = max(bestTF, tEx); bestPF = pB; bestFwdF = fwdR;
            }
        } else {
            if(tEx > bestTB){ bestTB = tEx; bestPB = pB; }
        }
    }
    if(bestTF > 0.0) return bestPF;
    if(bestTB > 0.0) return bestPB;
    return fromPos + d * min(wantD, 60.0);
}

float3 fleeGoalShape(float3 fromPos, float3 dirAway, float dist,
                   float3 domCn, float3 domExt,
                   float ceW, float seW, bool wmOn){
    // 成员/单鱼逃离目标: 同事件航点射线几何(参数保留兼容调用方)
    return fleeRayGoal(fromPos, dirAway, max(dist, 60.0),
                       domCn, domExt, 0.0, ceW, seW, wmOn);
}

// === 逃生寻路(粗格波前扩张, GPU侧生物网格寻路 #9303) ===
// 逃离距离/速度优先于方向: 从鱼位置在16×16粗格(4×生物格步长)上按
// 水面mask做波前最短路扩张(8邻, 对角×1.414, 陆地/图外不可通行) —
// 路径深度=真实可游距离(自动绕开陆地/半岛/海湾), 角落第一次决策即
// 得足够远的逃生航点。评分: 路径深度为主(饱和到wantD后同分), 背离向
// 对齐加成封顶<1步(距离恒优先), 刺激圈(鼠标影响圈1.2R内)重罚2~8步
// (不穿刺激区, 绝境兜底可穿)。预算: 256格×≤32轮×8邻+每格1次mask
// 采样, 仅事件决策帧执行(一次事件一次决策, 调用方存储粘滞), GPU可忽略。
// ceW/seW=判定视投影角: 粗格平面xy网(格心z=fromPos.z深度横切面)视投影采样。
// wmOn=水面mask约束有效性(#2225: 全屏mode5鱼恒false=不设不可通行)。
float3 fleePathGoal(float3 fromPos, float3 dirAway, float wantD,
                  float2 mousePx, float inflR,
                  float ceW, float seW, bool wmOn){
    float3 d = (length(dirAway) > 1e-3) ? normalize(dirAway)
                                      : float3(1.0, 0.0, 0.0);
    float3 gszP = bioGridStep();
    float stepL = max(gszP.x, gszP.y) * 4.0;
    const int PN = 16;
    // -1=不可通行(陆/图外), 1e9=可通行未达, ≥0=已达路径深度
    float pd[PN * PN];
    float2 orgP = fromPos.xy - float2(float(PN / 2) - 0.5, float(PN / 2) - 0.5) * stepL;
    bool maskOn = wmOn;   // #2225 调用方按mode5豁免后的mask有效性
    [loop] for(int j = 0; j < PN; ++j)
    [loop] for(int i = 0; i < PN; ++i){
        float st = 1e9;
        float2 cP = orgP + float2(float(i), float(j)) * stepL;
        if(cP.x < uBioGridMin.x + gszP.x * 1.5
        || cP.x > uBioGridMax.x - gszP.x * 1.5
        || cP.y < uBioGridMin.y + gszP.y * 1.5
        || cP.y > uBioGridMax.y - gszP.y * 1.5
        || (maskOn && waterAt3P(float3(cP, fromPos.z), ceW, seW) < 0.5))
            st = -1.0;
        pd[j * PN + i] = st;
    }
    // 起点粗格=鱼自身(豁免mask采样: 鱼在水内但粗格中心可能落岸blur带)
    float2 fi = clamp((fromPos.xy - orgP) / stepL, float2(0.0, 0.0),
                      float2(float(PN - 1), float(PN - 1)));
    pd[int(fi.y) * PN + int(fi.x)] = 0.0;
    // 波前松弛(不动点迭代至收敛, 上限32轮)
    [loop] for(int it = 0; it < 32; ++it){
        bool chg = false;
        [loop] for(int j = 0; j < PN; ++j)
        [loop] for(int i = 0; i < PN; ++i){
            float m = pd[j * PN + i];
            if(m < -0.5) continue;                  // 不可通行
            float best = m;
            [loop] for(int q = 0; q < 9; ++q){
                int ni = q % 3 - 1, nj = q / 3 - 1;
                if((ni | nj) == 0) continue;
                int qi = i + ni, qj = j + nj;
                if((qi | qj) < 0 || qi >= PN || qj >= PN) continue;
                float pq = pd[qj * PN + qi];
                if(pq < -0.5 || pq > 1e8) continue; // 不可行/未达
                float cand = pq + ((ni * ni + nj * nj) > 1 ? 1.414 : 1.0);
                if(cand < best - 1e-3){ best = cand; chg = true; }
            }
            pd[j * PN + i] = best;
        }
        if(!chg) break;
    }
    // 评分选格: 深度为主(饱和wantD后同分→对齐择优), 对齐加成封顶0.6步
    // (<1步=距离恒优先), 刺激圈重罚; 遍历序固定+严格大于=平手首遇稳定
    float depthCap = max(wantD / stepL, 2.0);
    float bestSc = -1e9;
    float2 bestC = fromPos.xy;
    bool got = false;
    [loop] for(int j = 0; j < PN; ++j)
    [loop] for(int i = 0; i < PN; ++i){
        float dep = pd[j * PN + i];
        if(dep < 0.5 || dep > 1e8) continue;        // 不可行/未达/起点
        float2 cP = orgP + float2(float(i), float(j)) * stepL;
        float2 rel = cP - fromPos.xy;
        float rl = length(rel);
        if(rl < stepL * 0.75) continue;             // 贴身格非航点
        float depC = min(dep, depthCap);
        float aln = dot(rel / max(rl, 1.0), d.xy);
        float sc = depC + 0.20 * (aln * 0.5 + 0.5) * min(dep, 3.0);
        float2 toM = cP - mousePx;
        float dM = length(toM);
        if(dM < inflR * 1.2)
            sc -= 2.0 + 6.0 * (1.0 - dM / max(inflR * 1.2, 1.0));
        if(sc > bestSc){ bestSc = sc; bestC = cP; got = true; }
    }
    if(!got) return fromPos + d * min(wantD, 60.0); // 全堵兜底(直向短步)
    // z按方向俯仰随水平程传播(无轴向偏好#2044), 钳z带
    float hzG = max(length(d.xy), 0.25);
    float gzPz = bioGridStep().z;
    float zGoal = fromPos.z + (d.z / hzG)
                * length(bestC - fromPos.xy);
    zGoal = clamp(zGoal, uBioGridMin.z + gzPz, uBioGridMax.z - gzPz);
    return float3(bestC.x, bestC.y, zGoal);
}

// fromPos→航点连线穿岸检查(9内点采样, 任一点水值<0.5=阻断)
// ceW/seW=判定视投影角: 连线平面插值点(z线性插值)视投影采样。
// wmOn=水面mask约束有效性(#2225: 全屏mode5鱼恒false=恒通)。
bool wpPathBlocked(float3 fromP, float3 toP, float ceW, float seW, bool wmOn){
    if(!wmOn) return false;
    [loop] for(int kPB = 1; kPB <= 9; kPB++){
        float3 qPB = lerp(fromP, toP, float(kPB) * 0.1);
        if(waterAt3P(qPB, ceW, seW) < 0.5) return true;
    }
    return false;
}


// 转向后沿"速度挡位×3~6秒"的生物格前进(越界/出水/出圆盘→截断至界内).
// 人已经贴在边界上时, 新方向改向域内.
// spdOv/durOv>阈值=事件航点(逃离/躲避/捕食/驱离: 最高速度挡位
// ×固定2秒); 否则常规(当前速度×3~6秒)。
// 转向后沿"生物格前进"(事件航点=fleePathGoal粗格寻路; 常规=越界/出水/
// 出圆盘→截断至界内, 全败兜底射线几何)。
// spdOv/durOv>阈值=事件航点(逃离/躲避/捕食/驱离: 最高速度挡位
// ×固定2秒); 否则常规(当前速度×3~6秒)。mousePx/inflR=刺激圈几何
// (事件寻路的鼠标惩罚消费)。ceW/seW=判定视投影角(候选点视投影采样)。
// wmOn=水面mask约束有效性(#2225: 全屏mode5鱼恒false=航点不验水/无z带钳)。
// #10478 wpExOut=决策意图精确点(扇区命中=fromPos+ndR×命中距离/兜底事件=
// 连续点pB): 格修正链(rim内推/终审锥/z推离/水值复检)只改格锚(合法性),
// 意图点保留(消费端extra.x编码存储)。
// 声浪航点转向侧: dir 相对速度的左(+1)/右(−1)/不可判(0), 扇区偏差沿同侧先试;
// 侧编码进声浪航点标记 extra3.y(−1.0 左/−1.5 右), 持有期内重决策沿用(速度已对齐
// 航段时 cross≈0 不可判)
float sndSideOf(float3 vel, float3 d){
    float cr = vel.x * d.y - vel.y * d.x;
    if(abs(cr) < 1e-3 || dot(vel.xy, vel.xy) < 1.0) return 0.0;
    return (cr >= 0.0) ? 1.0 : -1.0;
}
float sndMarkOf(float side){ return (side < 0.0) ? -1.5 : -1.0; }
// durOv 编码(见 bioStepWp): 腿 -1-侧码 / 出口 -2-侧码
float sndDurOf(float side, bool exitZ){
    float sc = (side > 0.0) ? 0.25 : ((side < 0.0) ? 0.5 : 0.0);
    return -(1.0 + sc + (exitZ ? 1.0 : 0.0));
}
int bioStepWp(int3 cc, float3 dir, float salt, float3 fromPos,
              float3 domCn, float3 domExt, float diskR,
              float spdOv, float durOv, float2 mousePx, float inflR,
              float cruiseSpd, float ceW, float seW, bool wmOn,
              out float3 wpExOut){
    float3 d = dir;
    if(length(d) < 0.2)
        d = float3(cos(salt), sin(salt * 1.3), 0.0);
    d = normalize(d);
    wpExOut = fromPos;
    bool evtC = (spdOv > 0.5);   // 事件航点(逃离/躲避/捕食/驱离)
    // 声浪事件航点(durOv<0 编码): 零随机偏转但仍走方向搜索(水域/岸线/域界逐档回退
    // =水面场景鲁棒; evtC 直线射线寻路在窄水域常失败)
    // 编码 sOv=-durOv: 整数部 1=声浪腿(精确转向方向, 距离 wantD→0.4×wantD, 零角度
    // 偏差 — 偏差链=到达重放沿偏差方向再被挡再偏=螺旋超转/回摆) 2=出口直行(常规时长,
    // 允许同侧±20°展开); 小数部 0 对称 / .25 转向左侧先试 / .5 转向右侧先试
    float sOv = -durOv;
    bool sndZ = (sOv > 0.1);
    bool sndExitZ = (sOv > 1.8);
    float scOv = sOv - floor(sOv);
    float sndSide = (abs(scOv - 0.25) < 0.05) ? 1.0
                  : ((abs(scOv - 0.5) < 0.05) ? -1.0 : 0.0);
    // 航段偏转角: 常规巡游±20°~±72°; 事件/声浪航点零偏转
    float ang = (evtC || sndZ) ? 0.0
              : (frac(salt * 1.7) < 0.5 ? -1.0 : 1.0) * lerp(0.35, 1.25, frac(salt * 3.11));
    float3 up = (abs(d.z) < 0.85) ? float3(0.0, 0.0, 1.0) : float3(0.0, 1.0, 0.0);
    float3 side = normalize(cross(d, up));
    float3 nd = normalize(d * cos(ang) + side * sin(ang));
    float pitR = 0.0;
    // 巡游3D重瞄俯仰: 浅偏置分布(平方偏置) — 帽~30°/均值~12°,
    // 深俯仰(>45°)占比~0: 大角度俯仰腿=鱼正朝/背朝镜头游动(#10488
    // 镜头向实测~35%巡航腿俯仰>45°的根治); 事件航点保持逃离方向纯净
    if(!evtC && !sndZ){
        float pwP = frac(salt * 3.11 + 0.37);
        pitR = (frac(salt * 7.31) < 0.5 ? -1.0 : 1.0)
             * lerp(0.06, 0.52, pwP * pwP);
    }
    float gszW = max(bioGridStep().x, 1e-3);
    float3 nOut = float3(0.0, 0.0, 0.0);
    bool hit = false;
    // 边缘附近2格内 → 常规航点决策避开边缘(方向改向内, 不选朝外);
    // 事件航点走fleeRayGoal射线几何(背离射线/威胁点, 无轴向特判)
    float edgeRW = 2.0 * gszW;
    if(!evtC && !sndZ){
        if(diskR > 0.5){
            float2 rv = fromPos.xy - domCn.xy;
            float rl = length(rv);
            if(rl > max(diskR - edgeRW, diskR * 0.5) && rl > 1.0){
                hit = true;
                nOut = float3(rv / rl, 0.0);
            }
        } else {
            float3 rel = fromPos - domCn;
            float3 lim = max(domExt, float3(1.0, 1.0, 1.0));
            if(abs(rel.x) > lim.x - edgeRW){ hit = true; nOut.x = sign(rel.x); }
            if(abs(rel.y) > lim.y - edgeRW){ hit = true; nOut.y = sign(rel.y); }
            float gzZw = max(bioGridStep().z, 1e-3);
            if(fromPos.z < uBioGridMin.z + 2.0 * gzZw){ hit = true; nOut.z = 1.0; }
            else if(fromPos.z > uBioGridMax.z - 2.0 * gzZw){ hit = true; nOut.z = -1.0; }
            if(hit && dot(nOut, nOut) > 0.5) nOut = normalize(nOut);
            if(hit && dot(nd, nOut) > -0.35)
                nd = normalize(nd - nOut * (dot(nd, nOut) + 0.65));
        }
    }
    // 航点距离=速度×3~6s(巡航速度下限 — 掉头减速期不缩短航段);
    // 步进格向量=方向×距离/各轴格宽(长方格各轴独立换算)
    float spdWp = (spdOv > 0.5) ? spdOv : max(cruiseSpd, max(length(dir), 1.0));
    // 声浪航点腿=航程1秒; 出口直行=零随机偏转+常规航段时长
    float durWp = (durOv > 0.1) ? durOv
                : ((sndZ && !sndExitZ) ? 1.0 : (3.0 + frac(salt * 5.7) * 3.0));
    float wantD = spdWp * durWp;
    float3 gszW3 = max(bioGridStep(), float3(1e-3, 1e-3, 1e-3));
    // 巡游3D重瞄俯仰应用: 绕水平侧轴旋转nd(过航向的竖直面) — z位移与
    // xy位移同权进航点方向; z边缘带(上58格/下5格)俯仰强制朝内(钉边:
    // 朝外候选被拒+全败兜底随速度向贴边→钉死循环, 用户#9333顶底堆积)
    if(!evtC && !sndZ){
        float zcF = (fromPos.z - uBioGridMin.z) / max(gszW3.z, 1e-3);
        if(zcF > 58.0) pitR = min(pitR, -0.25);
        else if(zcF < 5.0) pitR = max(pitR, 0.25);
        float3 upP = (abs(nd.z) < 0.9) ? float3(0.0, 0.0, 1.0) : float3(0.0, 1.0, 0.0);
        float3 axP = normalize(cross(nd, upP));      // 水平侧轴(pitR>0=上爬)
        nd = normalize(nd * cos(pitR) + cross(axP, nd) * sin(pitR));
    }
    // (主步进st零填充+30°锥已删 — 扇区搜索自算stR, 近竖直防御由
    //  终审60°锥承载)
    // 事件航点: 寻路最远可达点 → 转格; 一次事件一次决策由调用方承载。
    // 驱离距离下限=8格(寻路在窄河/遮挡截短时射线几何补足, 仍不足沿nd
    // 外推至8格并钳网格域内)。
    int3 use = cc;
    float dAccW = wantD;   // #2079: 扇区命中档实际距离(距离终检同步自适应)
    // 事件逃离(威胁/驱离)走射线寻路 fleePathGoal; 声浪事件航点(sndZ)虽传
    // spdOv>0.5(evtC) 但方向=共享转向方向硬约束, 走 else 扇区搜索(精确方向
    // 按距离递减) — 射线寻路会把航点方向改到背离射线/域内=节律转向失效根因
    if(evtC && !sndZ){
        float durE = (durOv > 0.1) ? durOv : 2.0;
        float3 pB = fleePathGoal(fromPos, nd, max(spdOv, 1.0) * durE,
                                mousePx, inflR, ceW, seW, wmOn);
        float3 gszB = bioGridStep();
        // 逃程下限=min(8格#9328, 决策距离wantD): 弱驱离(#2040)不被抬升
        float minEvtD = min(8.0 * max(gszB.x, gszB.y), wantD);
        if(length(pB - fromPos) < minEvtD){
            float3 pB2 = fleeRayGoal(fromPos, nd,
                                     max(max(spdOv, 1.0) * durE, minEvtD),
                                     domCn, domExt, diskR, ceW, seW, wmOn);
            if(length(pB2 - fromPos) > length(pB - fromPos)) pB = pB2;
            pB = clamp(pB, uBioGridMin + gszB, uBioGridMax - gszB);
            // 外推点仍在刺激圈内(角落clamp钳回)→切向滑出(垂直于鱼→
            // 鼠标连线, 域内clamp; 沿边离开角落再正常逃离)
            if(length(pB.xy - mousePx) < inflR * 1.2){
                float2 toM = fromPos.xy - mousePx;
                float tmL = length(toM);
                float2 dirT = (tmL > 1.0)
                            ? float2(-toM.y, toM.x) / tmL : float2(1.0, 0.0);
                if(dot(dirT, nd.xy) < 0.0) dirT = -dirT;
                float3 pT = clamp(float3(fromPos.xy + dirT * minEvtD, pB.z),
                                  uBioGridMin + gszB, uBioGridMax - gszB);
                if(length(pT.xy - mousePx) > length(pB.xy - mousePx))
                    pB = pT;
            }
            if(length(pB - fromPos) < minEvtD
               && length(pB.xy - mousePx) < inflR * 1.2){
                pB = clamp(fromPos + nd * minEvtD,
                           uBioGridMin + gszB, uBioGridMax - gszB);
            }
        }
        float3 relB = (pB - uBioGridMin) / gszB - 0.5;
        use = clamp(int3(round(relB)), int3(1, 1, 1), int3(bioDim()) - int3(2, 2, 2));
        // 塌缩回自身格守卫: 沿nd主轴推1格(防贴身目标=到达即重决策)
        if(all(use == cc)){   // GL: if(use == cc) — GLSL向量==返回标量bool
            int3 stD = int3(0, 0, 0);
            if(abs(nd.x) >= abs(nd.y) && abs(nd.x) >= abs(nd.z))
                stD.x = (nd.x >= 0.0) ? 1 : -1;
            else if(abs(nd.y) >= abs(nd.z))
                stD.y = (nd.y >= 0.0) ? 1 : -1;
            else
                stD.z = (nd.z >= 0.0) ? 1 : -1;
            use = clamp(cc + stD, int3(1, 1, 1), int3(bioDim()) - int3(2, 2, 2));
        }
        wpExOut = pB;   // #10478 事件腿意图点=寻路连续点
    } else {
        // 方向扇区搜索: 主向候选不满足(界内/域内/非rim/深水/连线通)时
        // 对称旋转档位重试, 距离恒=速度×3~6s; 起始角=主向±30°随机
        // (直游偏好+边缘鱼方向多样化, 防统一沿边环游); 候选实际距离
        // <0.8×wantD跳过(长方格量化缩水防御)
        // #2079 窄水域距离自适应: 前档保持wantD长航段; 后档(kR≥8)距离
        // 逐档收缩至最低0.35×wantD(步进向量同步缩短=z分量同比收敛),
        // 距离门随档放宽 — wantD>水域对角线时前档全灭, 后档在池内
        // 找到合法近点(有合法航点优先于航段长度, 铁律#9497节律由
        // 调用方最小持有期承载)。
        int3 useS = cc;
        bool okS = false;
        const bool fromOutWp = sndZ && !bioWpInside(fromPos, domCn, domExt, diskR);
        // 声浪航点腿(sndZ 非出口)=方向硬约束: 零角度偏差, 精确方向按距离 wantD→0.4×wantD
        // 逐档(下限2.5格) — 方向被域界挡住时短程航点+沿航段方向前探仍完成转向;
        // 出口直行(sndExitZ)=零随机偏转, 转向同侧 ±20° 对称展开(至±80°)重试;
        // 巡游=方向软约束扇区展开
        float rotOff = sndZ ? 0.0 : (frac(salt * 13.7) - 0.5) * 1.0472;  // ±30°
        [loop] for(int kR = 0; kR < 19 && !okS; kR++){
            if(sndZ && !sndExitZ && kR > 0) break;   // 声浪腿: 零角度偏差
            if(sndExitZ && kR > 8) break;             // 出口: 角度展开至±80° 止
            float sgnR = (kR == 0) ? 0.0
                       : (((kR % 2 == 1) ? 1.0 : -1.0) * float((kR + 1) / 2) * 0.3491);
            if(sndExitZ && sndSide < 0.0) sgnR = -sgnR;   // 右转: 同侧(−角)先试
            float angR = sndZ ? sgnR : (rotOff + sgnR);
            float caR = cos(angR), saR = sin(angR);
            float3 ndR = float3(nd.x * caR - nd.y * saR,
                                nd.x * saR + nd.y * caR, nd.z);
            // 声浪腿: 距离 wantD→0.4×wantD(13档); 巡游/出口: 前8档 wantD 方向展开,
            // 后档收缩至0.35×wantD
            float dC = (kR < 8) ? wantD : wantD * max(1.0 - 0.09 * float(kR - 7), 0.35);
            [loop] for(int kD = 0; kD < ((sndZ && !sndExitZ) ? 13 : 1) && !okS; kD++){
            float dK = (sndZ && !sndExitZ) ? max(wantD * (1.0 - 0.05 * float(kD)), 2.5 * gszW3.x)
                                           : dC;
            int3 stR = int3(int(round(ndR.x * dK / gszW3.x)),
                            int(round(ndR.y * dK / gszW3.y)),
                            int(round(ndR.z * dK / gszW3.z)));
            if(stR.x == 0 && stR.y == 0 && stR.z == 0) continue;
            int3 cand = cc + stR;
            int3 dimC = int3(bioDim()) - int3(2, 2, 2);
            if(any(cand < int3(1, 1, 1)) || any(cand > dimC)) continue;
            float3 ctrC = bioCellCenter(int(bioCellIndex(cand)));
            if(length(ctrC - fromPos) < dK * 0.8) continue;
            // 声浪事件航点(sndZ)方向硬约束: 鱼已在活动域外时不要求候选在域内
            // (越域回返由 f4 承载); 否则域外鱼候选全败→兜底拉回域内=方向偏转
            if(!bioWpInside(ctrC, domCn, domExt, diskR) && !fromOutWp) continue;
            if(bioCellRim(cand, domCn, domExt, diskR) && !fromOutWp) continue;
            if(wmOn && waterAt3P(ctrC, ceW, seW) < 0.85) continue;
            if(wpPathBlocked(fromPos, ctrC, ceW, seW, wmOn)) continue;
            useS = cand; okS = true; dAccW = dK;
            wpExOut = fromPos + ndR * dK;   // #10478 命中档意图点
            }
        }
        use = useS;
        if(!okS){
            // 兜底: 扇区全败(极窄水域)→射线几何; 点距<0.75×wantD→
            // 直航点(沿速度方向wantD, 3档±45°避岸, 域内clamp) — 直游
            // 穿越窄角后自然恢复正常决策, 无死锁无近点
            float3 pB = fleeRayGoal(fromPos, nd, wantD,
                                  domCn, domExt, diskR, ceW, seW, wmOn);
            if(length(pB - fromPos) < wantD * 0.75){
                float3 dirV = (length(dir) > 1.0) ? normalize(dir) : nd;
                float3 gszB0 = bioGridStep();
                pB = clamp(fromPos + dirV * wantD,
                           uBioGridMin + gszB0, uBioGridMax - gszB0);
                if(wmOn && waterAt3P(pB, ceW, seW) < 0.85){
                        [loop] for(int kV = 1; kV <= 3; kV++){
                        float aV = 0.7854 * float(kV);   // 45°
                        float3 dV = float3(dirV.x * cos(aV) - dirV.y * sin(aV),
                                           dirV.x * sin(aV) + dirV.y * cos(aV),
                                           dirV.z);
                        float3 pV = clamp(fromPos + dV * wantD,
                                          uBioGridMin + gszB0,
                                          uBioGridMax - gszB0);
                        if(waterAt3P(pV, ceW, seW) >= 0.85){ pB = pV; break; }
                        dV = float3(dirV.x * cos(-aV) - dirV.y * sin(-aV),
                                    dirV.x * sin(-aV) + dirV.y * cos(-aV),
                                    dirV.z);
                        pV = clamp(fromPos + dV * wantD,
                                   uBioGridMin + gszB0,
                                   uBioGridMax - gszB0);
                        if(waterAt3P(pV, ceW, seW) >= 0.85){ pB = pV; break; }
                    }
                }
            }
            // 兜底航点落岸(窄水带/blur岸线候选全灭)时改用水场深水点
            // (恒在水内); 场点fishPlaneY逆映射回平面。#2079: 保鱼自身z
            // (弃pB.z) — 保远z会把航点放到(y,z)等值线远端=3D出池
            // (z火箭/贴岸等值线滑行), 投影水检查对等值线全放行拦不住。
            if(wmOn && waterAt3P(pB, ceW, seW) < 0.85
               && waterFieldOk()){
                float2 fldB0 = waterFieldAt(fishScrXY(pB, ceW, seW), true);
                pB = float3(fldB0.x, fishPlaneY(fldB0.y, fromPos.z, ceW, seW),
                            fromPos.z);
            }
            float3 gszB = bioGridStep();
            float3 relB = (pB - uBioGridMin) / gszB - 0.5;
            use = clamp(int3(round(relB)), int3(1, 1, 1), int3(bioDim()) - int3(2, 2, 2));
            wpExOut = pB;   // #10478 兜底意图点=射线/直航连续点
        }
    }
    // rim内推: 常规航点离边(域墙内一圈); 事件航点豁免(保持逃离方向,
    // 内推朝域心与逃离打架)
    [loop] for(int k = 0; k < 4; ++k){
        if(evtC || !bioCellRim(use, domCn, domExt, diskR)) break;
        float3 inward = domCn - bioCellCenter(int(bioCellIndex(use)));
        if(abs(inward.x) >= abs(inward.y) && abs(inward.x) >= abs(inward.z))
            use.x += (inward.x >= 0.0) ? 1 : -1;
        else if(abs(inward.y) >= abs(inward.z))
            use.y += (inward.y >= 0.0) ? 1 : -1;
        else
            use.z += (inward.z >= 0.0) ? 1 : -1;
        use = clamp(use, int3(1, 1, 1), int3(bioDim()) - int3(2, 2, 2));
    }
    // 终审: 近竖直航点(仰角>60°, dh²<dz²/3)拉回自身z层(dz=0必在锥外).
    // 事件航点跳过(同evtC — 无轴向压制); 旧30°锥压制z位移=深度呆滞根源
    if(!evtC){
        float3 ctrE = bioCellCenter(int(bioCellIndex(use)));
        float dzE = ctrE.z - fromPos.z;
        float2 dhE = ctrE.xy - fromPos.xy;
        if(abs(dzE) > 0.0 && dot(dhE, dhE) < dzE * dzE * 0.34){
            use.z = clamp(cc.z, 1, int(bioDim().z) - 2);
            wpExOut.z = fromPos.z;   // #10488 意图点同步(格z拉回=意图z同回鱼层)
        }
    }
    // 巡航航点距离终检(rim内推/z拉回缩水防御): <0.75×命中档距离→直航点
    // (同兜底语义, 无死锁); 事件航点不受限(8格下限独立保障)。
    // #2079: 阈值/直航点距离用dAccW(扇区命中档) — 窄水域后档短距命中
    // 若按wantD终检会被替换回远直航点(撤销距离自适应)。
    if(!evtC){
        int ciF = int(bioCellIndex(use));
        if(length(bioCellCenter(ciF) - fromPos) < dAccW * 0.75){
            float3 dirV = (length(dir) > 1.0) ? normalize(dir) : nd;
            float3 gszF = bioGridStep();
            float3 pF = clamp(fromPos + dirV * dAccW,
                              uBioGridMin + gszF, uBioGridMax - gszF);
            // 终检直航点落岸时改用水场深水点(同上兜底; #2079保鱼层z)
            if(wmOn && waterAt3P(pF, ceW, seW) < 0.85
               && waterFieldOk()){
                float2 fldF0 = waterFieldAt(fishScrXY(pF, ceW, seW), true);
                pF = float3(fldF0.x, fishPlaneY(fldF0.y, fromPos.z, ceW, seW),
                            fromPos.z);
            }
            float3 relF = (pF - uBioGridMin) / gszF - 0.5;
            use = clamp(int3(round(relF)), int3(1, 1, 1), int3(bioDim()) - int3(2, 2, 2));
            wpExOut = pF;   // #10488 直航点替换格同步意图点(防意图/格错位)
        }
    }
    // z边缘带深度位移下限(#9333顶底钉边根治): 边缘带常规航点z向内至少
    // 8格, 上限24格随机(salt) — 固定8格推离落点聚集(zc≈13/53高周转带,
    // 回流5格快于出带)=U型双臂; 随机落点摊薄。pitR边缘强制经wantD短距
    // +格量化稀释仅1-2格/次不够。距离终检后=最终修正, 不被终审锥/距离
    // 重建覆盖。与事件逃离下限(L366)同尺度起点。
    if(!evtC){
        float zcG = (fromPos.z - uBioGridMin.z) / max(gszW3.z, 1e-3);
        float zMxG = bioDim().z - 2.0;
        int zcI = clamp(int(zcG + 0.5), 1, int(zMxG));
        int push8 = 8 + int(frac(salt * 3.71) * 17.0);   // 8..24格
        if(zcG < 5.0 && use.z - zcI < push8){
            use.z = clamp(zcI + push8, 1, int(zMxG));
            wpExOut.z = clamp(fromPos.z + float(push8) * gszW3.z,
                              uBioGridMin.z + 1.5 * gszW3.z,
                              uBioGridMax.z - 1.5 * gszW3.z);
        }
        else if(zcG > zMxG - 4.0 && zcI - use.z < push8){
            use.z = clamp(zcI - push8, 1, int(zMxG));
            wpExOut.z = clamp(fromPos.z - float(push8) * gszW3.z,
                              uBioGridMin.z + 1.5 * gszW3.z,
                              uBioGridMax.z - 1.5 * gszW3.z);
        }
    }
    // 出口水值终检(#2079): 后处理链(rim内推/终审锥/距离终检/z边缘
    // 推离)可把已验证候选改写到屏幕水外格 — 最终格水值<0.85时回退
    // 水场深水点(z对齐鱼层)。事件航点豁免(逃离方向优先)。
    if(!evtC && wmOn){
        float3 ctrFin = bioCellCenter(int(bioCellIndex(use)));
        if(waterAt3P(ctrFin, ceW, seW) < 0.85 && waterFieldOk()){
            float2 fldFin = waterFieldAt(fishScrXY(ctrFin, ceW, seW), true);
            float3 pFin = float3(fldFin.x,
                                 fishPlaneY(fldFin.y, fromPos.z, ceW, seW),
                                 fromPos.z);
            float3 relFin = (pFin - uBioGridMin) / max(bioGridStep(), float3(1e-4, 1e-4, 1e-4)) - 0.5;
            use = clamp(int3(round(relFin)), int3(1, 1, 1),
                        int3(bioDim()) - int3(2, 2, 2));
            wpExOut = pFin;   // #10488 水场回退点同步意图点
        }
    }
    // #2079 mask场景z带+每腿Δz帽(最终修正, 在终检后防其回退远z):
    // 投影水检查对(y,z)等值线全放行 — 远z航点=3D出池(z火箭
    // |vz|≈150/z顶rim钉死16s, 终检fromPos.z逆映射把z边缘推离锁回)。
    // ①|wp.z−鱼z|≤5格: 单腿深度渐进(多腿链仍可全域, 3~6s节律自然);
    // ②|wp.z−网格z心|≤zBand: zBand=水域屏幕高半幅/|se|(俯视se→0
    //   时带→全网格零回归), 下限3格 — 小池自动收紧深带, 大水域
    // (全图span)带=网格半域=原#9331全域语义保留。非mask场景零改动。
    // #2079R2: 事件航点不再豁免 — 逃离航点z带外照样3D出池=贴边滑行+
    // z火箭源头; 逃离xy方向自由保留, 深度自由度与常规航点同钳。
    // #2225: wmOn=false(全屏mode5)整块跳过=z自由度归生物网格全域。
    if(wmOn){
        float gzZb = max(bioGridStep().z, 1e-3);
        float zMidZb = (uBioGridMin.z + uBioGridMax.z) * 0.5;
        float spanZb = max(uFishPerspSpan.y - uFishPerspSpan.x, 0.02)
                     * 2.0 * uFishMaskRect.w;
        float zBandZb = clamp(spanZb * 0.5 / max(abs(seW), 0.15),
                              3.0 * gzZb, (uBioGridMax.z - uBioGridMin.z) * 0.5);
        float ctrZZb = uBioGridMin.z + (float(use.z) + 0.5) * gzZb;
        // 带外鱼(历史远z): Δz窗与带窗求交可空(下界>上界=clamp未定义)
        // — min/max保序; 带外时窗=[带边,鱼∓5格]=逐腿向带内渐进返回
        float zLoZb = max(fromPos.z - 5.0 * gzZb, zMidZb - zBandZb);
        float zHiZb = min(fromPos.z + 5.0 * gzZb, zMidZb + zBandZb);
        ctrZZb = clamp(ctrZZb, min(zLoZb, zHiZb), max(zLoZb, zHiZb));
        ctrZZb = clamp(ctrZZb, uBioGridMin.z + 1.5 * gzZb,
                       uBioGridMax.z - 1.5 * gzZb);
        // #2079 z→格取整+格中心窗内双向校正(完备闭环):
        // ① 纯int()向下截断: 格中心可低于窗下界半格(带下沿−76→格21中心
        //   −81.7带外)→鱼到带沿格再钳带沿再落同格=z冻结钟摆(57s实锤);
        // ② 纯round: 下界侧格中心恒≥窗下界, 但上界侧中心=round+0.5可
        //   超窗最多1格(带上沿76→idx34.04→round34→中心81.7带外)→窗外格
        //   成吸引子=z钉死带外(z=82钉cell34实测)。
        // 修=round取整后按格中心与保序窗双向校正(超上界退1格/低下界进
        // 1格): 格中心恒窗内, 带外鱼渐进窗语义不变(中心不越带边一步)。
        int kzZb = int(round((ctrZZb - uBioGridMin.z) / gzZb));
        float ctrKz = uBioGridMin.z + (float(kzZb) + 0.5) * gzZb;
        if(ctrKz > max(zLoZb, zHiZb) && kzZb > 1) kzZb -= 1;
        else if(ctrKz < min(zLoZb, zHiZb)
                && kzZb < int(bioDim().z) - 2) kzZb += 1;
        use.z = clamp(kzZb, 1, int(bioDim().z) - 2);
        // #10488 z带格钳同步意图点z(钳入窗内=保亚格相位, 格/意图不错位)
        wpExOut.z = clamp(wpExOut.z, min(zLoZb, zHiZb), max(zLoZb, zHiZb));
    }
    return int(bioCellIndex(use));
}

// 航点z与xy统一3D决策: nd含z分量(俯仰与偏航同角度律), 航点=3D方向×
// 3~6s距离; 深度全域自由穿越(z rim=格1/62让行), 无轴向偏好(#9331)。

// === 头鱼航点同类避让 ===
// 航点格上下左右前后6个轴向邻格(±x/±y/±z)是否有同种活鱼 — bioCells 直接
// 读格槽(info的species位, ids=0/自身=跳过; 槽释放即ids清零, info残影无害)。
bool wpHasSameSpecies(int cell, uint species, uint selfPid){
    int3 c = bioCellXYZ(uint(cell));
    [loop] for(int a = 0; a < 6; a++){
        int3 n = c + ((a == 0) ? int3( 1, 0, 0) : (a == 1) ? int3(-1, 0, 0)
                        : (a == 2) ? int3( 0, 1, 0) : (a == 3) ? int3( 0,-1, 0)
                        : (a == 4) ? int3( 0, 0, 1) : int3( 0, 0,-1));
        if(any(n < int3(0, 0, 0)) || any(n >= int3(bioDim())))
            continue;
        uint ciA = bioCellIndex(n);
        uint4 idsA = bioCellIds(ciA);
        // (#3124) 逐位等价访存削减: 四槽全空→跳过bioCellInfo 4次读
        // (infA仅在ids!=0槽被消费, L727), 语义不变。
        if(idsA.x == 0u && idsA.y == 0u && idsA.z == 0u && idsA.w == 0u)
            continue;
        uint4 infA = bioCellInfo(ciA);
        [loop] for(int s = 0; s < 4; s++){
            if(idsA[s] == 0u || idsA[s] == selfPid) continue;
            if(bioInfoSpecies(infA[s]) == species) return true;
        }
    }
    return false;
}

// 航点6邻格有同类 → 向前延伸寻找新航点 — 决策起点(cc)沿
// 行进向(dir)每次前移2格重新bioStepWp(航点更前更远, salt递变重抽偏转角),
// 最多4次仍拥挤则接受(防把头鱼推越界/死循环)。事件航点保持事件参数
// (spdOv/durOv)。夺食状态机不经此(航点=鼠标锚定)。
// wmOn=水面mask约束有效性(#2225, 转发bioStepWp)。
// #10478 wpExOut透传(内部bioStepWp重决策时更新)。
int wpAvoidSameSpecies(int cellIn, int3 ccIn, float3 dir, float saltIn,
                       float spdOv, float durOv, uint species, uint selfPid,
                       float3 fromPos, float3 domCn, float3 domExt, float diskR,
                       float2 mousePx, float inflR, float cruiseSpd,
                       float ceW, float seW, bool wmOn,
                       out float3 wpExOut){
    int cell = cellIn;
    int3 cc = ccIn;
    float salt = saltIn;
    wpExOut = float3(1e9, 1e9, 1e9);   // 哨兵: 未重决策(调用方保留原意图点)
    [loop] for(int kA = 0; kA < 4; kA++){
        if(!wpHasSameSpecies(cell, species, selfPid)) break;
        float3 dA = (length(dir) > 0.2) ? normalize(dir) : float3(1.0, 0.0, 0.0);
        cc += int3(round(dA * 2.0));                 // 向前延伸2格
        cc = clamp(cc, int3(1, 1, 1), int3(bioDim()) - int3(2, 2, 2));
        salt += 0.618034;                             // 盐递变 → 偏转重抽
        cell = bioStepWp(cc, dir, salt, fromPos, domCn, domExt, diskR, spdOv, durOv,
                         mousePx, inflR, cruiseSpd, ceW, seW, wmOn, wpExOut);
        if(cell < 0) break;   // 无合规航点, 保持上一轮结果
    }
    return cell;
}

// === 常规航点避驱离圈 ===
// 驱离激活(attract<0)时常规航点落在影响圈附近会把鱼群引回圈边反复
// 进出(进圈逃→出圈被群游目标拉回=对冲拥堵/满格方方格堆积);
// 航点推到**2倍影响半径外**(与事件航点同标准);
// 航点xy沿背离鼠标向推出(世界格clamp 1..62, z层保持)。
// 事件航点不经此(evtDurW已保证出圈距离); 吸引(>0)/无交互原样返回。
int wpAvoidMouse(int cell, float attractM, float vCeM, float vSeM, float pxsM){
    if(attractM >= -0.001) return cell;
    float imgW_M = uBoundsMax.x - uBoundsMin.x;
    float inflR_M = -attractM * imgW_M * 0.5 * 0.165 * uMouseRadiusScale.x;
    // 驱离半径(#2040): |attract|线性映射1~20格(与检测端同源)
    float gszM6 = max(bioGridStep().x, bioGridStep().y);
    inflR_M = lerp(gszM6, 20.0 * gszM6, clamp(-attractM, 0.0, 1.0));
    float3 ctr = bioCellCenter(cell);
    float2 toM_M = float2(uMouse.x - ctr.x,
                          uMouse.y - (ctr.y * vCeM - ctr.z * vSeM));
    float dM_M = length(toM_M);
    float limM = inflR_M * 2.0;
    if(dM_M >= limM) return cell;                     // 已在2倍圈外
    // 屏面背离向 → 世界xy(逆映射, z小量并入x向近似)
    float2 awayS = (dM_M > 1.0) ? -toM_M / dM_M : float2(1.0, 0.0);
    float2 pushW = float2(awayS.x, awayS.y * vCeM);
    float pW = length(pushW);
    if(pW < 1e-4) pushW = float2(1.0, 0.0);
    else          pushW /= pW;
    float needM = limM - dM_M + 60.0 * pxsM;
    float3 tgtM = float3(ctr.xy + pushW * needM, ctr.z);
    float3 relM = (tgtM - uBioGridMin) * bioDim()
                / max(uBioGridMax - uBioGridMin, float3(1e-4, 1e-4, 1e-4));
    int3 cM = clamp(int3(floor(relM)), int3(1, 1, 1), int3(bioDim()) - int3(2, 2, 2));
    return int(bioCellIndex(cM));
}

// === #2212 idle/慢游航点深度钳 ===
// 下一航段状态为idle/慢游时, 航点深度变化不超过生物网格1格(悬停/慢游鱼
// 不做深度穿越) — 航点z格钳到鱼当前z格±1; 钳后落岸(mask<0.85)时退回鱼
// 自身格(鱼在水内=格必合法, 原地休游)。调用点=各航点决策写入前
// (wpAvoidMouse/wpAvoidSameSpecies等后处理完成后的最终格)。
// wmOn=水面mask约束有效性(#2225: 全屏mode5鱼恒false=免落岸复检)。
int wpClampDz1(int cell, int3 ccRef, float ceW, float seW, bool wmOn){
    int3 cD1 = bioCellXYZ(uint(cell));
    if(abs(cD1.z - ccRef.z) <= 1) return cell;
    cD1.z = clamp(clamp(cD1.z, ccRef.z - 1, ccRef.z + 1), 1, int(bioDim().z) - 2);
    int cN1 = int(bioCellIndex(cD1));
    if(wmOn
       && waterAt3P(bioCellCenter(cN1), ceW, seW) < 0.85){
        int3 cSelf1 = clamp(ccRef, int3(1, 1, 1), int3(bioDim()) - int3(2, 2, 2));
        cN1 = int(bioCellIndex(cSelf1));
    }
    return cN1;
}

// === 夺食四阶段航点状态机 ===
// ①快速转身加速冲向鼠标(航点=鼠标投影点, 逐帧跟随) ②到达后不减速继续前冲
// 3~6身长(航点=前方位置, 进入②时快照) ③减速转弯绕鼠标慢速游2~3秒(航点=
// 鼠标侧方切向点=绕鼠标圆周游) ④循环回①。
// 位置/方向变化唯一源=航点变化 — 不用连续场/每帧直改方向(航向相对方向
// 正反馈会造成原地自旋)。
// 状态槽: extra3.y=相位(0=未激活/1/2/3), extra2.w=相位起始time(出生清零)。
// 返回航点格(1..62); -1=保持当前航点(②前冲快照段); phOut/t0Out=新状态
// (调用方写回槽; 吸引失活时由调用方清extra3.y=0)。
// #10478 wpExOut=夺食航点意图点(wp连续点: 鼠标投影/前冲快照/绕行切向)。
int attractWpCell(float3 posW, float3 velW, float3 wpCur, bool wpValid,
                  float2 toM, float vCe, float vSe, float o3,
                  float seedF, float timeF, float reachR,
                  float phIn, float t0In,
                  out float phOut, out float t0Out,
                  out float3 wpExOut){
    wpExOut = float3(1e9, 1e9, 1e9);   // 哨兵: keep=-1时调用方保留原值
    // 鼠标→世界投影(映射: 屏面(u1,u2)→世界(u1, u2·ce, −u2·se); 俯视
    // Δ=0时恒等鼠标xy — 目标点世界锚定, 与鱼自身航向零耦合=无自旋反馈)
    float tmL = length(toM);
    float3 dirM = (tmL > 1e-3)
                ? normalize(float3(toM.x, toM.y * vCe, -toM.y * vSe))
                : float3(1.0, 0.0, 0.0);
    float3 mW = posW + dirM * tmL;
    // 绕行侧: 慢变hash(~6s换侧, 与检测端fishO3同周期)
    float tcA = timeF * 0.16 + seedF * 7.13;
    float cycA = floor(tcA);
    float fA = smoothstep(0.85, 1.0, frac(tcA));
    float hA2 = lerp(frac(sin(cycA * 93.989 + seedF * 15.781) * 16384.0),
                     frac(sin((cycA + 1.0) * 93.989 + seedF * 15.781) * 16384.0),
                     fA);
    float sideA = (hA2 > 0.5) ? 1.0 : -1.0;
    float orbR = o3 * lerp(0.6, 0.9, frac(sin(seedF * 43.7) * 43758.5453));
    // 鼠标侧方切向点(水平面内垂直于鱼→鼠标连线, 同侧保持=绕圆周)
    float3 rv = posW - mW;
    rv.z = 0.0;
    float rl = length(rv);
    float3 perp = (rl > 1e-3) ? float3(-rv.y, rv.x, 0.0) / rl : float3(0.0, 1.0, 0.0);
    float3 sideW = mW + perp * sideA * orbR;
    sideW.z = mW.z;
    float ph = (phIn < 0.5) ? 1.0 : phIn;
    float t0 = (phIn < 0.5) ? timeF : t0In;
    float3 wp = mW;
    bool keep = false;
    if(ph < 1.5){
        // ① 冲向鼠标(逐帧跟随); 到达/超时 → ②
        if(tmL < reachR || timeF - t0 > 4.0){
            float3 hd = (length(velW) > 1.0) ? normalize(velW) : dirM;
            wp = posW + hd * o3;                  // 前方3~6身长快照
            ph = 2.0; t0 = timeF;
        }
    } else if(ph < 2.5){
        // ② 前冲(航点=快照); 航点丢失重建; 到达/超时 → ③
        if(!wpValid){
            float3 hd = (length(velW) > 1.0) ? normalize(velW) : dirM;
            wp = posW + hd * o3;
        } else if(length(wpCur - posW) < reachR || timeF - t0 > 2.5){
            wp = sideW;
            ph = 3.0; t0 = timeF;
        } else keep = true;
    } else {
        // ③ 绕行: 航点=鼠标侧方切向点(随位置绕圆); 时长(2~3s)到 → ①
        wp = sideW;
        float dur3 = lerp(2.0, 3.0, frac(sin(seedF * 91.13) * 43758.5453));
        if(timeF - t0 > dur3){
            ph = 1.0; t0 = timeF;
            wp = mW;                              // ④ 回①
        }
    }
    phOut = ph; t0Out = t0;
    if(keep) return -1;
    wpExOut = wp;   // #10478 夺食意图点(鼠标投影/前冲快照/绕行切向)
    // 世界点→网格格(1..dim-2避rim, 与捕食重生块同法)
    float3 relA = (wp - uBioGridMin) * bioDim()
              / max(uBioGridMax - uBioGridMin, float3(1e-4, 1e-4, 1e-4));
    int3 cA = clamp(int3(floor(relA)), int3(1, 1, 1), int3(bioDim()) - int3(2, 2, 2));
    return int(bioCellIndex(cA));
}
