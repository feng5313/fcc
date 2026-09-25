// ============================================================================
// [cs_physics·species/fish/f0_wp_lib.glsl] 水域采样waterAt3 + 生物格航点库(bioStepWp/wpZhabit/wpAvoid*/attractWpCell) — 鱼域专用
// 管线位置: 翻译单元声明区 | 源: 原cs_physics.glsl L211-L636 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================


// #1778R6曾在此定义maskRectIn(图内判定) — #1800后waterAt3图外改贴边最近点
// 求值(不再需要独立图内判定), 无调用者已删; 图内/图外语义见waterAt3。

// #1778R6: mask感知采样 — 图内=mask真值(边缘带赦blur软边)。
// #1778R6b(风主"图片底部等边界还是减速阻挡"): 边缘带(距矩形边<14px)也
// 视为水 — mask栅格blur软边(256res×blur1≈4-8px渐变)在图片最后几像素
// 值<0.5, 软推把它当岸推回=边缘隐形墙; 边缘带放行=鱼流畅穿出图。
// #1778R14c: 边缘带只豁免blur软边(raw>0.25), 不豁免深地(raw≈0)。
// #1778R16曾改"图外=恒陆(图矩形硬边界)"根治"鱼在桌面背景巡游" — 但图边
// 重现隐形墙(#1800风主#8413-5"图边/与图边重叠的mask边不得阻挡鱼的游动")。
// #1800(风主#8413-5): 图外恢复R14f贴边最近点求值 — local钳到矩形内, 逆变换
// 回鱼域采样(maskLocal19逆: pos=center+(c·lx−s·ly, −(s·lx+c·ly))同源y翻转):
//   水贴边处=水面延续(=水, 放行穿出图边, 不改速度方向; "桌面巡游"由oob整鱼
//   出图销毁根治——已扩展到全部鱼模式, 鱼整体出图即刻销毁不滞留);
//   陆贴边处=陆(延伸常量场: 不穿越陆地, 梯度≈0不再产生图边推回)。
// 全部水域消费点(黄金收缩/mode3触岸状态机/软推/锚点让行)单源生效。
float waterAt3(vec2 posPx){
    vec2 rH19;
    vec2 l19 = maskLocal19(posPx, rH19);
    vec2 sPx = posPx;
    if(abs(l19.x) > rH19.x || abs(l19.y) > rH19.y){
        // 图外: 贴边最近点(角域clamp=角点)
        vec2 lc19 = clamp(l19, -rH19, rH19);
        sPx = vec2(uFishMaskRect.x + uWaterMaskCosSin.x*lc19.x
                                    - uWaterMaskCosSin.y*lc19.y,
                   uFishMaskRect.y - uWaterMaskCosSin.y*lc19.x
                                    - uWaterMaskCosSin.x*lc19.y);
    }
    float dE = min(rH19.x - abs(l19.x), rH19.y - abs(l19.y));  // 图外为负<14恒赦
    float raw3 = waterMaskAt(sPx);
    if(dE < 14.0 && raw3 > 0.25) return 1.0;  // 只赦blur软边, 不赦深地
    return raw3;
}

vec3 bioCellCenter(int cell){
    vec3 gsz = (uBioGridMax - uBioGridMin) / float(BIO_DIM);
    return uBioGridMin + (vec3(float(cell & 63),
                               float((cell >> 6) & 63),
                               float((cell >> 12) & 63)) + 0.5) * gsz;
}

// 格子中心必须在鱼真正能停住的域里. 圆盘/方盒外的空格会被边墙挡成贴边滑行.
// diskR>0.5 用圆盘, 否则用方盒. mask开时还得在水里. 不读视角.
// #2032(风主钦定): z(水深)域=生物网格全域 — 深水/浅水由网格决定(格1..62
// 全合法), 与游动域(domExt=0.4×缩放)/视角无关; xy仍按活动域验收。
bool bioWpInside(vec3 ctr, vec3 domCn, vec3 domExt, float diskR){
    vec3 gsz = (uBioGridMax - uBioGridMin) / float(BIO_DIM);
    float padX = gsz.x * 0.75;
    float padY = gsz.y * 0.75;
    if(diskR > 0.5){
        float lim = max(diskR - max(padX, padY), diskR * 0.55);
        if(length(ctr.xy - domCn.xy) > lim) return false;
    } else {
        if(abs(ctr.x - domCn.x) > max(domExt.x - padX, domExt.x * 0.55)) return false;
        if(abs(ctr.y - domCn.y) > max(domExt.y - padY, domExt.y * 0.55)) return false;
    }
    float gzZi = max((uBioGridMax.z - uBioGridMin.z) / float(BIO_DIM), 1e-4);
    return (ctr.z > uBioGridMin.z + gzZi * 1.5 && ctr.z < uBioGridMax.z - gzZi * 1.5);
}

// 网格最外层, 以及活动域墙内一圈, 都是边界格. 边界格算越界.
// #2032: z rim=纯网格层边界(格0/63已在上方判定), 深水/浅水端格1..62全合法
// (旧z域墙rim判定按domExt.z×0.55把两端30%格全标rim=航点内推回中部根源)。
bool bioCellRim(ivec3 c, vec3 domCn, vec3 domExt, float diskR){
    if(c.x <= 0 || c.x >= 63 || c.y <= 0 || c.y >= 63 || c.z <= 0 || c.z >= 63)
        return true;
    vec3 gsz = (uBioGridMax - uBioGridMin) / float(BIO_DIM);
    int ci = c.x + 64 * (c.y + 64 * c.z);
    vec3 ctr = bioCellCenter(ci);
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

// 转向后沿"速度挡位×3~6秒"的生物格前进(越界/出水/出圆盘→截断至界内).
// 人已经贴在边界上时, 新方向改向域内.
// #9231(风主): spdOv/durOv>阈值=事件航点(逃离/躲避/捕食/驱离: 最高速度挡位
// ×固定2秒); 否则常规(当前速度×3~6秒)。
int bioStepWp(ivec3 cc, vec3 dir, float salt, vec3 fromPos,
              vec3 domCn, vec3 domExt, float diskR,
              float spdOv, float durOv){
    vec3 d = dir;
    if(length(d) < 0.2)
        d = vec3(cos(salt), sin(salt * 1.3), 0.0);
    d = normalize(d);
    // 航段偏转角: ±20°~±72°(单段不掉头, 掉头由边界折返/逃离承载)
    float ang = (fract(salt * 1.7) < 0.5 ? -1.0 : 1.0) * mix(0.35, 1.25, fract(salt * 3.11));
    vec3 up = (abs(d.z) < 0.85) ? vec3(0.0, 0.0, 1.0) : vec3(0.0, 1.0, 0.0);
    vec3 side = normalize(cross(d, up));
    vec3 nd = normalize(d * cos(ang) + side * sin(ang));
    float gszW = max((uBioGridMax.x - uBioGridMin.x) / float(BIO_DIM), 1e-3);
    vec3 nOut = vec3(0.0);
    bool hit = false;
    // #9226(风主): 边缘附近2格内 → 航点决策避开边缘(方向改向内/切向, 不选朝外)
    float edgeRW = 2.0 * gszW;
    if(diskR > 0.5){
        vec2 rv = fromPos.xy - domCn.xy;
        float rl = length(rv);
        if(rl > max(diskR - edgeRW, diskR * 0.5) && rl > 1.0){
            hit = true;
            nOut = vec3(rv / rl, 0.0);
        }
    } else {
        vec3 rel = fromPos - domCn;
        vec3 lim = max(domExt, vec3(1.0));
        if(abs(rel.x) > lim.x - edgeRW){ hit = true; nOut.x = sign(rel.x); }
        if(abs(rel.y) > lim.y - edgeRW){ hit = true; nOut.y = sign(rel.y); }
        // #2032(风主钦定): z(水深)边缘=生物网格层两端(2格内才内向) — 深水/
        // 浅水端为合法活动区, 旧按domExt.z(0.4×缩放)判边缘=极端层鱼方向恒
        // 被推向中部根源; xy仍按活动域边缘回避。
        float gzZw = max((uBioGridMax.z - uBioGridMin.z) / float(BIO_DIM), 1e-3);
        if(fromPos.z < uBioGridMin.z + 2.0 * gzZw){ hit = true; nOut.z = 1.0; }
        else if(fromPos.z > uBioGridMax.z - 2.0 * gzZw){ hit = true; nOut.z = -1.0; }
        if(hit && dot(nOut, nOut) > 0.5) nOut = normalize(nOut);
    }
    if(hit && dot(nd, nOut) > -0.35)
        nd = normalize(nd - nOut * (dot(nd, nOut) + 0.65));
    // #9226(风主): 航点距离=速度挡位×3~6秒（生物格折算） — 旧"2~10格"固定步
    // 数使快鱼航段过短(频繁换点=边界方向抖动源); 慢鱼相对过长(到达迟滞)。
    // #9231: 事件航点=最高速度挡位×固定2秒(spdOv/durOv覆盖)
    float spdWp = (spdOv > 0.5) ? spdOv : max(length(dir), 1.0);
    float durWp = (durOv > 0.1) ? durOv : (3.0 + fract(salt * 5.7) * 3.0);
    int steps = clamp(int(spdWp * durWp / gszW + 0.5), 1, 60);
    ivec3 st = ivec3(int(round(nd.x * float(steps))),
                     int(round(nd.y * float(steps))),
                     int(round(nd.z * float(steps))));
    if(st.x == 0 && st.y == 0 && st.z == 0){
        if(abs(nd.x) >= abs(nd.y) && abs(nd.x) >= abs(nd.z))
            st.x = (nd.x >= 0.0) ? steps : -steps;
        else if(abs(nd.y) >= abs(nd.z))
            st.y = (nd.y >= 0.0) ? steps : -steps;
        else
            st.z = (nd.z >= 0.0) ? steps : -steps;
    }
    // 航点不得在正上/正下方30°锥内(逃离不经此函数): 竖直步长≤水平步长×√3.
    // #2032(风主钦定"不应该有任何轴向偏好或压制"): 事件航点(spdOv>0.5)
    // 跳过锥约束 — 朝鼠标/逃离方向的深度位移不被水平陪衬稀释; 常规巡游
    // 航点保留锥(生态: 巡游主水平, 深潜/上浮斜向)。
    bool evtC = (spdOv > 0.5);
    if(!evtC && st.z != 0){
        float hxW = sqrt(float(st.x * st.x + st.y * st.y));
        if(hxW < 0.75){
            // 水平被取整抹零: 沿nd水平分量(无则随机)补一条水平步.
            vec2 hW = nd.xy;
            float hlW = length(hW);
            if(hlW < 1e-4){
                hW = vec2(cos(salt * 7.31), sin(salt * 7.31));
                hlW = 1.0;
            }
            hW /= hlW;
            if(abs(hW.x) >= abs(hW.y)) st.x = (hW.x >= 0.0) ? steps : -steps;
            else                        st.y = (hW.y >= 0.0) ? steps : -steps;
        }
        hxW = sqrt(float(st.x * st.x + st.y * st.y));
        float capW = 1.7320508 * hxW;
        if(abs(float(st.z)) > capW)
            st.z = (st.z > 0 ? 1 : -1) * max(int(capW), 1);
    }
    // #9226(风主): 越界/出水/出固定位置圆盘 → 沿方向缩距**截断至界内**
    // (保持方向) — 替代旧"反向(cc-st)+镜像": 反向=到边界掉头, 是底部/边缘
    // 方向跳变源; 截断=鱼朝边界继续游到最近界内点, 下段决策再自然回域。
    ivec3 use = cc;
    {
        for(int kT = 0; kT < 10; ++kT){
            ivec3 cand = cc + st;
            if(cand.x >= 1 && cand.x <= 62 && cand.y >= 1 && cand.y <= 62
               && cand.z >= 1 && cand.z <= 62){
                int ciC = cand.x + 64 * (cand.y + 64 * cand.z);
                vec3 ctrC = bioCellCenter(ciC);
                // 按目标格中心实际仰角复核30°锥(补水平步去竖直步)
                // #2032: 事件航点跳过(同上evtC — 无轴向压制)
                float dzC = ctrC.z - fromPos.z;
                vec2 dhC = ctrC.xy - fromPos.xy;
                if(!evtC && abs(dzC) > 0.0 && dot(dhC, dhC) < dzC * dzC * 3.0){
                    vec2 hW2 = nd.xy;
                    float hlW2 = length(hW2);
                    if(hlW2 < 1e-4) hW2 = vec2(cos(salt * 7.31), sin(salt * 7.31));
                    else            hW2 /= hlW2;
                    ivec3 st2 = ivec3(0);
                    if(abs(hW2.x) >= abs(hW2.y))
                        st2.x = (hW2.x >= 0.0) ? max(steps, 1) : -max(steps, 1);
                    else
                        st2.y = (hW2.y >= 0.0) ? max(steps, 1) : -max(steps, 1);
                    ivec3 cand2 = cc + st2;
                    if(cand2.x >= 1 && cand2.x <= 62 && cand2.y >= 1 && cand2.y <= 62
                       && cand2.z >= 1 && cand2.z <= 62){
                        cand = cand2;
                        ctrC = bioCellCenter(cand2.x + 64 * (cand2.y + 64 * cand2.z));
                    }
                }
                if(bioWpInside(ctrC, domCn, domExt, diskR)
                   && !bioCellRim(cand, domCn, domExt, diskR)
                   && !(uWaterMaskActive > 0.5 && waterAt3(ctrC.xy) < 0.5)){
                    use = cand;
                    break;
                }
            }
            ivec3 stN = ivec3(int(round(float(st.x) * 0.72)),
                              int(round(float(st.y) * 0.72)),
                              int(round(float(st.z) * 0.72)));
            if(stN.x == 0 && stN.y == 0 && stN.z == 0) break;
            st = stN;
        }
        // 缩距到0仍无界内点 → 朝域心1格(兜底, 防航点=自身死循环)
        if(use.x == cc.x && use.y == cc.y && use.z == cc.z){
            vec3 inward = domCn - fromPos;
            ivec3 stI = ivec3(0);
            if(abs(inward.x) >= abs(inward.y) && abs(inward.x) >= abs(inward.z))
                stI.x = (inward.x >= 0.0) ? 1 : -1;
            else if(abs(inward.y) >= abs(inward.z))
                stI.y = (inward.y >= 0.0) ? 1 : -1;
            else
                stI.z = (inward.z >= 0.0) ? 1 : -1;
            use = cc + stI;
        }
    }
    for(int k = 0; k < 4; ++k){
        if(!bioCellRim(use, domCn, domExt, diskR)) break;
        int ciU = use.x + 64 * (use.y + 64 * use.z);
        vec3 inward = domCn - bioCellCenter(ciU);
        if(abs(inward.x) >= abs(inward.y) && abs(inward.x) >= abs(inward.z))
            use.x += (inward.x >= 0.0) ? 1 : -1;
        else if(abs(inward.y) >= abs(inward.z))
            use.y += (inward.y >= 0.0) ? 1 : -1;
        else
            use.z += (inward.z >= 0.0) ? 1 : -1;
        use = ivec3(clamp(use.x, 1, 62), clamp(use.y, 1, 62), clamp(use.z, 1, 62));
    }
    // 终审: 边界内推可能又步回竖直, 仍进30°锥则拉回自身z层(dz=0必在锥外).
    // #2032: 事件航点跳过(同evtC — 无轴向压制).
    if(!evtC){
        int ciE = use.x + 64 * (use.y + 64 * use.z);
        vec3 ctrE = bioCellCenter(ciE);
        float dzE = ctrE.z - fromPos.z;
        vec2 dhE = ctrE.xy - fromPos.xy;
        if(abs(dzE) > 0.0 && dot(dhE, dhE) < dzE * dzE * 3.0)
            use.z = clamp(cc.z, 1, 62);
    }
    return use.x + 64 * (use.y + 64 * use.z);
}

// #1991: 航点z层抽取 — 物种垂直习性在网格z层上的承载。
// #2032(风主钦定): 深水/浅水区完全由生物网格决定, 与游动域(boundsExtF
// 0.4×缩放)/视角无关 — z抽取域=生物网格z全域[gMin.z,gMax.z]均匀+altF
// 习性偏置(±25%全域, clamp域内): 习性只构成分布倾向, 不构成子带限制
// (旧带幅(0.06+0.12×zUse)×domExt.z等一切以domExt为基准的窄带语义废除)。
// 目标层抽取=目标选择(x/y同为随机抽取), 非力/速度/位置钳制; x/y仍由
// bioStepWp沿动量方向步进。全鱼统一调用(#1993: 鱼缸双轨豁免已删)。
int wpZhabit(int cell, float altW, vec3 gMin, vec3 gMax, float salt){
    float rZ = fract(sin(salt * 43.17 + 11.5) * 43758.5453);
    float zQ = clamp(rZ + altW * 0.25, 0.0, 1.0);
    float zTgt = mix(gMin.z, gMax.z, zQ);
    float gzW = max((gMax.z - gMin.z) / 64.0, 1e-3);
    int zc = clamp(int(floor((zTgt - gMin.z) / gzW)), 1, 62);
    ivec3 pc = ivec3(cell & 63, (cell >> 6) & 63, (cell >> 12) & 63);
    if(pc.z != zc) return pc.x + 64 * (pc.y + 64 * zc);
    return cell;
}

// === #9269(风主): 头鱼航点同类避让 ===
// 航点格上下左右前后6个轴向邻格(±x/±y/±z)是否有同种活鱼 — bioCells 直接
// 读格槽(info的species位, ids=0/自身=跳过; 槽释放即ids清零, info残影无害)。
bool wpHasSameSpecies(int cell, uint species, uint selfPid){
    ivec3 c = ivec3(cell & 63, (cell >> 6) & 63, (cell >> 12) & 63);
    for(int a = 0; a < 6; a++){
        ivec3 n = c + ((a == 0) ? ivec3( 1, 0, 0) : (a == 1) ? ivec3(-1, 0, 0)
                        : (a == 2) ? ivec3( 0, 1, 0) : (a == 3) ? ivec3( 0,-1, 0)
                        : (a == 4) ? ivec3( 0, 0, 1) : ivec3( 0, 0,-1));
        if(any(lessThan(n, ivec3(0))) || any(greaterThanEqual(n, ivec3(BIO_DIM))))
            continue;
        uint ciA = uint(n.x) + 64u * (uint(n.y) + 64u * uint(n.z));
        uvec4 idsA = bioCells[ciA].ids;
        uvec4 infA = bioCells[ciA].info;
        for(int s = 0; s < 4; s++){
            if(idsA[s] == 0u || idsA[s] == selfPid) continue;
            if(bioInfoSpecies(infA[s]) == species) return true;
        }
    }
    return false;
}

// #9269(风主): 航点6邻格有同类 → 向前延伸寻找新航点 — 决策起点(cc)沿
// 行进向(dir)每次前移2格重新bioStepWp(航点更前更远, salt递变重抽偏转角),
// 最多4次仍拥挤则接受(防把头鱼推越界/死循环)。事件航点保持事件参数
// (spdOv/durOv); 常规航点经wpZhabit z层抽取。夺食状态机不经此(航点=鼠标锚定)。
int wpAvoidSameSpecies(int cellIn, ivec3 ccIn, vec3 dir, float saltIn,
                       float spdOv, float durOv, uint species, uint selfPid,
                       vec3 fromPos, vec3 domCn, vec3 domExt, float diskR,
                       float altW){
    int cell = cellIn;
    ivec3 cc = ccIn;
    float salt = saltIn;
    for(int kA = 0; kA < 4; kA++){
        if(!wpHasSameSpecies(cell, species, selfPid)) break;
        vec3 dA = (length(dir) > 0.2) ? normalize(dir) : vec3(1.0, 0.0, 0.0);
        cc += ivec3(round(dA * 2.0));                 // 向前延伸2格
        cc = clamp(cc, ivec3(1), ivec3(62));
        salt += 0.618034;                             // 盐递变 → 偏转重抽
        cell = bioStepWp(cc, dir, salt, fromPos, domCn, domExt, diskR, spdOv, durOv);
        if(spdOv < 0.5)
            cell = wpZhabit(cell, altW, uBioGridMin, uBioGridMax, salt);
    }
    return cell;
}

// === #9275(风主): 常规航点避驱离圈 ===
// 驱离激活(attract<0)时常规航点落在影响圈附近会把鱼群引回圈边反复
// 进出(进圈逃→出圈被群游目标拉回=对冲拥堵/满格方格堆积根源);
// #9276(风主钦定): 航点推到**2倍影响半径外**(与事件航点同标准);
// 航点xy沿背离鼠标向推出(世界格clamp 1..62, z层保持)。
// 事件航点不经此(evtDurW已保证出圈距离); 吸引(>0)/无交互原样返回。
int wpAvoidMouse(int cell, float attractM, float vCeM, float vSeM, float pxsM){
    if(attractM >= -0.001) return cell;
    float imgW_M = uBoundsMax.x - uBoundsMin.x;
    float inflR_M = -attractM * imgW_M * 0.5 * 0.165 * uMouseRadiusScale.x;
    vec3 ctr = bioCellCenter(cell);
    vec2 toM_M = vec2(uMouse.x - ctr.x,
                      uMouse.y - (ctr.y * vCeM - ctr.z * vSeM));
    float dM_M = length(toM_M);
    float limM = inflR_M * 2.0;
    if(dM_M >= limM) return cell;                     // 已在2倍圈外
    // 屏面背离向 → 世界xy(#2018逆映射, z小量并入x向近似)
    vec2 awayS = (dM_M > 1.0) ? -toM_M / dM_M : vec2(1.0, 0.0);
    vec2 pushW = vec2(awayS.x, awayS.y * vCeM);
    float pW = length(pushW);
    if(pW < 1e-4) pushW = vec2(1.0, 0.0);
    else          pushW /= pW;
    float needM = limM - dM_M + 60.0 * pxsM;
    vec3 tgtM = vec3(ctr.xy + pushW * needM, ctr.z);
    vec3 relM = (tgtM - uBioGridMin) * float(BIO_DIM)
              / max(uBioGridMax - uBioGridMin, vec3(1e-4));
    ivec3 cM = clamp(ivec3(floor(relM)), ivec3(1), ivec3(62));
    return cM.x + 64 * (cM.y + 64 * cM.z);
}

// === #2033(风主#9267钦定): 夺食四阶段航点状态机 ===
// ①快速转身加速冲向鼠标(航点=鼠标投影点, 逐帧跟随) ②到达后不减速继续前冲
// 3~6身长(航点=前方位置, 进入②时快照) ③减速转弯绕鼠标慢速游2~3秒(航点=
// 鼠标侧方切向点=绕鼠标圆周游) ④循环回①。
// 位置/方向变化唯一源=航点变化 — 废除一切连续场/每帧直改方向(旧穿掠-回转
// 场的航向相对方向正反馈 + #2032事件航点每帧重抽随机方向 = 原地自旋根源)。
// 状态槽: extra3.y=相位(0=未激活/1/2/3), extra2.w=相位起始time(出生清零)。
// 返回航点格(1..62); -1=保持当前航点(②前冲快照段); phOut/t0Out=新状态
// (调用方写回槽; 吸引失活时由调用方清extra3.y=0)。
int attractWpCell(vec3 posW, vec3 velW, vec3 wpCur, bool wpValid,
                  vec2 toM, float vCe, float vSe, float o3,
                  float seedF, float timeF, float reachR,
                  float phIn, float t0In,
                  out float phOut, out float t0Out){
    // 鼠标→世界投影(#2018映射: 屏面(u1,u2)→世界(u1, u2·ce, −u2·se); 俯视
    // Δ=0时恒等鼠标xy — 目标点世界锚定, 与鱼自身航向零耦合=无自旋反馈)
    float tmL = length(toM);
    vec3 dirM = (tmL > 1e-3)
              ? normalize(vec3(toM.x, toM.y * vCe, -toM.y * vSe))
              : vec3(1.0, 0.0, 0.0);
    vec3 mW = posW + dirM * tmL;
    // 绕行侧: 慢变hash(~6s换侧, 与检测端fishO3同周期)
    float tcA = timeF * 0.16 + seedF * 7.13;
    float cycA = floor(tcA);
    float fA = smoothstep(0.85, 1.0, fract(tcA));
    float hA2 = mix(fract(sin(cycA * 93.989 + seedF * 15.781) * 16384.0),
                    fract(sin((cycA + 1.0) * 93.989 + seedF * 15.781) * 16384.0),
                    fA);
    float sideA = (hA2 > 0.5) ? 1.0 : -1.0;
    float orbR = o3 * mix(0.6, 0.9, fract(sin(seedF * 43.7) * 43758.5453));
    // 鼠标侧方切向点(水平面内垂直于鱼→鼠标连线, 同侧保持=绕圆周)
    vec3 rv = posW - mW;
    rv.z = 0.0;
    float rl = length(rv);
    vec3 perp = (rl > 1e-3) ? vec3(-rv.y, rv.x, 0.0) / rl : vec3(0.0, 1.0, 0.0);
    vec3 sideW = mW + perp * sideA * orbR;
    sideW.z = mW.z;
    float ph = (phIn < 0.5) ? 1.0 : phIn;
    float t0 = (phIn < 0.5) ? timeF : t0In;
    vec3 wp = mW;
    bool keep = false;
    if(ph < 1.5){
        // ① 冲向鼠标(逐帧跟随); 到达/超时 → ②
        if(tmL < reachR || timeF - t0 > 4.0){
            vec3 hd = (length(velW) > 1.0) ? normalize(velW) : dirM;
            wp = posW + hd * o3;                  // 前方3~6身长快照
            ph = 2.0; t0 = timeF;
        }
    } else if(ph < 2.5){
        // ② 前冲(航点=快照); 航点丢失重建; 到达/超时 → ③
        if(!wpValid){
            vec3 hd = (length(velW) > 1.0) ? normalize(velW) : dirM;
            wp = posW + hd * o3;
        } else if(length(wpCur - posW) < reachR || timeF - t0 > 2.5){
            wp = sideW;
            ph = 3.0; t0 = timeF;
        } else keep = true;
    } else {
        // ③ 绕行: 航点=鼠标侧方切向点(随位置绕圆); 时长(2~3s)到 → ①
        wp = sideW;
        float dur3 = mix(2.0, 3.0, fract(sin(seedF * 91.13) * 43758.5453));
        if(timeF - t0 > dur3){
            ph = 1.0; t0 = timeF;
            wp = mW;                              // ④ 回①
        }
    }
    phOut = ph; t0Out = t0;
    if(keep) return -1;
    // 世界点→网格格(1..62避rim, 与捕食重生块同法)
    vec3 relA = (wp - uBioGridMin) * float(BIO_DIM)
              / max(uBioGridMax - uBioGridMin, vec3(1e-4));
    ivec3 cA = clamp(ivec3(floor(relA)), ivec3(1), ivec3(62));
    return cA.x + 64 * (cA.y + 64 * cA.z);
}
