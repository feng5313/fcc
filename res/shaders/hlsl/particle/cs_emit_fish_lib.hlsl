// ============================================================================
// [cs_emit_fish_lib.hlsl] 鱼出生采样库 (#2597 cs_emit拆分§3.1)
// = 原 cs_emit.hlsl L143-339 原样抽取(生物网格出生预检/图内水域采样/
// 水流源头/随机格/圆柱盘/z限带), 仅 fish 单元消费(fishspawn片段依赖);
// 其余单元不展开(fxc对未引用函数本可剔除, 独立文件=热重载依赖更精确)。
// 依赖: cs_emit_base.hlsl(rnd/water_mask/bio_grid) 必须先include。
// ============================================================================
// 出生覆盖格集是否空槽不足(域外=false不限制 — 网格只管域内)。
// lenB=渲染全长近似(psize×spScale×1.75×pxS, 物理帧按fishBioLenF精确值重算
// claim — 预检只需保守近似; 动态类型近似偏低=乐观预检, 首帧claim失败走
// gridless疏散自愈); fwdB=体轴(出生速度方向)。
float bioSpScaleE(uint fsvE){
    return (fsvE == 0u || fsvE == 5u) ? 1.00
         : (fsvE == 1u || fsvE == 6u) ? 2.60
         : (fsvE == 4u || fsvE == 8u || fsvE == 9u) ? 2.40 : 2.20;
}
bool bioBirthBlocked(float3 posB, float3 fwdB, float lenB){
    if(uBioGrid.x < 0.5) return false;
    // HLSL: 预初始化满足fxc"out数组完全初始化"检查(GLSL无此要求; 值由bioCoverCells覆写)
    uint cellsB[BIO_SEGS] = {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    int  nB;
    if(!bioCoverCells(posB, fwdB, lenB, cellsB, nB)) return false;
    int nCellB, nSlotB;
    bioShapeOf(lenB, nCellB, nSlotB);
    for(int i = 0; i < nB; i++)
        if(bioCellFree(cellsB[i], 0u) < nSlotB) return true;
    return false;
}
// 图内水域出生采样 — 采样域=mask矩形鱼域全域(uFishMaskRect单源)。
// ⚠ 必须定义在rnd()之后(消费rnd)。
// 首选**最近水点场**采样 — 矩形内均匀随机探针→场查询返回其最近深水点
// (分布=深水Voronoi权重: 大水域多生小水洼少生=自然; 返回点=水cell中心,
// 出生水内**数学保证**; 两级阈值随机重投命中率≈水域占比, 窄水带近似全败)。
// 场不可用(mask无水)退回两级阈值随机循环(首级>0.72深水避开岸带, 降级>0.5)。
// 采样点必须**实心水内**(waterMaskAt>0.99, 软边blur带=视觉岸线不出生):
// 场路径=多探针取场点+实心复检(场点cell中心≠实心时换探针重试,
// Voronoi自然分布保留); 全域无实心水=不出生。
// ⚠ xyOut=屏幕px(判定域); 调用方经fishPlaneY逆映射回平面出生pos.xy。
bool fishBirthWaterSample(out float2 xyOut){
    if(waterFieldOk()){
        float wWs = 2.0 * uFishMaskRect.z;
        float wHs = 2.0 * uFishMaskRect.w;
        for(int tF = 0; tF < 8; tF++){
            float2 pTry = float2(uFishMaskRect.x + (rnd() - 0.5) * wWs,
                                 uFishMaskRect.y + (rnd() - 0.5) * wHs);
            float2 pFld = waterFieldAt(pTry, true);
            if(waterMaskAt(pFld) > 0.99){ xyOut = pFld; return true; }
        }
        return false;
    }
    float wWs = 2.0 * uFishMaskRect.z;
    float wHs = 2.0 * uFishMaskRect.w;
    float cxS = uFishMaskRect.x, cyS = uFishMaskRect.y;
    for(int tR = 0; tR < 16; tR++){
        float2 pTry = float2(cxS + (rnd() - 0.5) * wWs, cyS + (rnd() - 0.5) * wHs);
        if(waterMaskAt(pTry) > 0.99){ xyOut = pTry; return true; }
    }
    return false;
}
// === #2210 水流源头出生采样 ===
// 水流激活(海洋+flowSpeed>0)时新鱼从源头带进入 — 被冲出图的鱼销毁后
// emitter自动补发到源头=生态循环闭环(源头进鱼→逆流顶水/顺流漂移→
// 出图销毁→源头再补)。源带=源点(uFlowSpawn.xy, CPU=mask矩形沿逆流向
// 边中点)沿源边(垂直流向)±0.85×投影半长 + 顺流向0~0.22×图短边; 采样
// 语义与fishBirthWaterSample同构(场收缩到最近深水点+实心0.99复检;
// 源边全旱=带内无水, 调用方fallback全域水域保活)。生物3D网格/航点/
// 锚点相对图片2D固定(#10286), 源头出生不迁移网格域。
// ⚠ xyOut=屏幕px(判定域); 调用方经fishPlaneY逆映射回平面出生pos.xy。
bool fishFlowSrcSample(out float2 xyOut){
    float2 fS = uFlowSpawn.zw;
    if(dot(fS, fS) < 0.5) return false;   // 模0=未激活(单位向量模≈1)
    fS = normalize(fS);
    float2 perp = float2(-fS.y, fS.x);
    // 源边半长=perp方向矩形投影(斜流向时对角分量)
    float eH = abs(perp.x) * uFishMaskRect.z + abs(perp.y) * uFishMaskRect.w;
    float band = 0.22 * min(uFishMaskRect.z, uFishMaskRect.w);
    for(int tQ = 0; tQ < 9; tQ++){
        float2 pQ = uFlowSpawn.xy
                  + perp * ((rnd() - 0.5) * 1.70 * eH)
                  + fS * (rnd() * band);
        if(waterFieldOk()){
            float2 pFq = waterFieldAt(pQ, true);
            if(waterMaskAt(pFq) > 0.99){ xyOut = pFq; return true; }
        } else if(waterMaskAt(pQ) > 0.99){
            xyOut = pQ; return true;
        }
    }
    return false;
}
// === 鱼出生点=生物网格随机格子(nx×ny×nz) ===
// 从网格随机取一格→格内均匀随机点(纯世界系, 与视角参数零相关), 调用方随后
// 检测水面mask。domLo/domHi=出生域盒: xy=模式水面域(mode0/5=全网格, mode1/2=
// 发射盒), z=全网格nz层(3D分布)。域盒∩网格域空=本试失败。
bool fishGridSpawn(float3 domLo, float3 domHi, out float3 pOut){
    float3 dim4 = bioDim();
    float3 csz4 = bioGridStep();
    float3 lo4 = max(domLo, uBioGridMin);
    float3 hi4 = min(domHi, uBioGridMax);
    if(any(hi4 < lo4)) return false;
    float3 kLo4 = clamp(floor((lo4 - uBioGridMin) / csz4), float3(0.0, 0.0, 0.0), dim4 - 1.0);
    float3 kHi4 = clamp(floor((hi4 - uBioGridMin) / csz4), float3(0.0, 0.0, 0.0), dim4 - 1.0);
    float3 k4 = floor(kLo4 + float3(rnd(), rnd(), rnd()) * (kHi4 - kLo4 + 1.0));
    pOut = clamp(uBioGridMin + (k4 + float3(rnd(), rnd(), rnd())) * csz4, lo4, hi4);
    return true;
}
// mode4固定位置xyr圆柱(按视角计算): 圆柱=屏幕系椭圆盘(中心=
// 发射器屏幕投影, 半径r)沿视轴拉伸。ceF=鱼camEff角(camPitch−锚90°, 与VS
// Rx同式): 俯视ceF=0→盘在水面xy(z=视轴全自由), 侧视ceF=−90°→盘在(x,z)
// 竖直面(y=视轴全自由), 斜视=斜盘(屏幕投影判定统一承载)。随机格=圆柱世界
// bbox∩网格(x∈px±r, y/z按|cos|/|sin|分摊盘半径+轴向全幅), 格内点投影盘内
// 验收(盘外换新格重投)。半径<1.5格(格量化无意义+验收率塌缩)退化柱坐标精确
// 采样(盘内(a,b)+轴向d均匀, 半径0单点线由此覆盖)。特写展台(closeup4, 锚0
// 静态展示)豁免: 平面盘+窄z带zSlab4(构图确定性)。
bool fishDiskSpawn4(float3 cn4, float rx4, float ry4, float viewA4,
                    bool closeup4, float zSlab4, out float3 pOut){
    if(closeup4){
        float a4 = rnd() * 6.2831853, r4 = sqrt(rnd());
        pOut = float3(cn4.x + cos(a4) * r4 * rx4,
                      cn4.y + sin(a4) * r4 * ry4,
                      (rnd() * 2.0 - 1.0) * zSlab4);
        return true;
    }
    float tV = clamp(viewA4, 0.0, 1.0);
    float cpA = (tV < 0.5) ? lerp(1.5708, 0.0, tV * 2.0)
                           : lerp(0.0, -1.5708, (tV - 0.5) * 2.0);
    float ceF = cpA - 1.5708;
    float cS = cos(ceF), sS = sin(ceF);
    float rMax4 = max(rx4, ry4);
    float3 dimD4 = bioDim();
    float3 csz4 = bioGridStep();
    if(rMax4 < max(csz4.x, csz4.y) * 1.5){
        // 柱坐标精确采样: 盘内(a,b)+视轴d — p=cn+a·ex+b·u+d·v
        // (u=屏幕y世界轴(0,cS,−sS), v=视轴(0,sS,cS)); d范围=轴向穿越网格域
        // 的可行区间(y/z两约束求交, 盘偏移by4计入), 区间空=贴边钳。
        float a4 = rnd() * 6.2831853, r4 = sqrt(rnd());
        float ax4 = cos(a4) * r4 * rx4, by4 = sin(a4) * r4 * ry4;
        float dLo4 = -1e9, dHi4 = 1e9;
        if(abs(sS) > 1e-4){
            float yA4 = (uBioGridMin.y - cn4.y - by4 * cS) / sS;
            float yB4 = (uBioGridMax.y - cn4.y - by4 * cS) / sS;
            dLo4 = max(dLo4, min(yA4, yB4));
            dHi4 = min(dHi4, max(yA4, yB4));
        }
        if(abs(cS) > 1e-4){
            float zA4 = (uBioGridMin.z - cn4.z + by4 * sS) / cS;
            float zB4 = (uBioGridMax.z - cn4.z + by4 * sS) / cS;
            dLo4 = max(dLo4, min(zA4, zB4));
            dHi4 = min(dHi4, max(zA4, zB4));
        }
        if(dHi4 < dLo4) dHi4 = dLo4;
        float d4 = dLo4 + rnd() * (dHi4 - dLo4);
        pOut = cn4 + float3(ax4, by4 * cS + d4 * sS, -by4 * sS + d4 * cS);
        pOut = clamp(pOut, uBioGridMin, uBioGridMax);  // 轴⊥残量(亚格)贴边
        return true;
    }
    float3 lo4, hi4;
    lo4.x = max(cn4.x - rMax4, uBioGridMin.x);
    hi4.x = min(cn4.x + rMax4, uBioGridMax.x);
    float extY4 = rMax4 * abs(cS) + (uBioGridMax.y - uBioGridMin.y) * 0.5 * abs(sS);
    float extZ4 = rMax4 * abs(sS) + (uBioGridMax.z - uBioGridMin.z) * 0.5 * abs(cS);
    lo4.y = max(cn4.y - extY4, uBioGridMin.y);
    hi4.y = min(cn4.y + extY4, uBioGridMax.y);
    lo4.z = max(cn4.z - extZ4, uBioGridMin.z);
    hi4.z = min(cn4.z + extZ4, uBioGridMax.z);
    if(any(hi4 < lo4)) return false;
    float3 kLo4 = clamp(floor((lo4 - uBioGridMin) / csz4), float3(0.0, 0.0, 0.0), dimD4 - 1.0);
    float3 kHi4 = clamp(floor((hi4 - uBioGridMin) / csz4), float3(0.0, 0.0, 0.0), dimD4 - 1.0);
    float3 k4 = floor(kLo4 + float3(rnd(), rnd(), rnd()) * (kHi4 - kLo4 + 1.0));
    float3 p4 = clamp(uBioGridMin + (k4 + float3(rnd(), rnd(), rnd())) * csz4, lo4, hi4);
    float2 d4 = float2(p4.x - cn4.x,
                       (p4.y - cn4.y) * cS - (p4.z - cn4.z) * sS)
             / max(float2(rx4, ry4), float2(1e-3, 1e-3));
    if(dot(d4, d4) > 1.0) return false;
    pOut = p4;
    return true;
}
// 深度带内随机z格(mode3洄游专用: 物理z钳带±max(|sz.z|,176)内取格, 带边半格
// 钳回 — 恒向洄游硬钳外出生=瞬跳, 故mode3不走全网格z)
float fishCellZ(float zC4, float zHalf4){
    float csz4 = bioGridStep().z;
    float lo4 = max(zC4 - zHalf4, uBioGridMin.z);
    float hi4 = min(zC4 + zHalf4, uBioGridMax.z);
    if(hi4 - lo4 <= csz4 * 0.5) return clamp(zC4, lo4, hi4);
    float dimZ4 = bioDim().z - 1.0;
    float kLo4 = clamp(floor((lo4 - uBioGridMin.z) / csz4), 0.0, dimZ4);
    float kHi4 = clamp(floor((hi4 - uBioGridMin.z) / csz4), 0.0, dimZ4);
    float k4 = floor(kLo4 + rnd() * (kHi4 - kLo4 + 1.0));
    return clamp(uBioGridMin.z + (k4 + rnd()) * csz4, lo4, hi4);
}
// #2079 出生z限带(mask场景): 水面mask判定=投影域(sy=y·ce−z·se), (y,z)
// 等值线自由度全放行 — 全网格z均匀出生会落等值线远端(z=−255实锤):
// 屏幕看在水内但3D出池, 出生后由航点z带(f0 F3)渐进拉回浪费~10s/条
// +过渡期垃圾航点。出生钳到与航点带同源带内(zBand=水域屏高半幅/|se|,
// 俯视|se|→0带=半域上限=不钳, 大水域全图span同=零回归)。调用时机=
// 出生点采样后/投影mask检查前(先钳后查, 判定与出生点3D自洽)。
float fishSpawnZBand(float zIn, float ceB, float seB){
    float gzB = max(bioGridStep().z, 1e-3);
    float zMidB = (uBioGridMin.z + uBioGridMax.z) * 0.5;
    float spanB = max(uFishPerspSpan.y - uFishPerspSpan.x, 0.02)
                * 2.0 * uFishMaskRect.w;
    float bandB = clamp(spanB * 0.5 / max(abs(seB), 0.15),
                        3.0 * gzB, (uBioGridMax.z - uBioGridMin.z) * 0.5);
    return clamp(zIn, zMidB - bandB, zMidB + bandB);
}
