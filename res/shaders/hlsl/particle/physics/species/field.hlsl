// ============================================================================
// [cs_physics·species/field.hlsl] 电场(流光 sv7, #2919): 空气电离放电模拟
// 位置: cs_phys_post d3写回之前 — 只改本线程自己的 p(随守卫宽写落盘), 伙伴槽
// 只读 → 无跨线程撕裂。闪电独立类别已删, 分形电弧渲染复用于 bb_fn_efield。
//
// 槽位语义:
//   extra2: x=能量0~1(满能量出生, 损失后按充能时间自动补), y=电离活动量s(慢衰减
//           +事件抬升, 平衡时恒>0 → 亮线不消失), z=boltSeed(出生稳定种子),
//           w=电场强度S(万伏/米, 带号; 随机模式出生随机)
//   extra3: x=伙伴粒子idx+1(0=无), y=贯通电弧剩余s, z=面板影响半径px(出生快照),
//           w=本帧有效影响半径px(VS/CS单源)
// 物理(真实电力学): 干燥空气击穿场强 Eb0=300万伏/米; 湿度h降低Eb(潮湿更易电离);
//   过电压比 k=|S|/Eb(h)>1 才放电; 单电场单次电离只损失部分能量,
//   正负电场贯通放电损失全部能量。
// ============================================================================
#define FIELD_BOLT_DUR 0.22   // 电离闪光时长(s) — 与 type/bb_fn_efield.hlsl 同值
#define FIELD_ARC_DUR  0.30   // 贯通电弧时长(s) — 同上
#define FIELD_ARC_MIN_ENERGY 0.5 // 贯通放电最低储能(击穿电位恢复半程) — 防每帧重燃=常亮
#define FIELD_ION_COST 0.05      // 单电场单次电离能量损失比例(风主令"只损失部分能量");
                                 // 可持续事件率=1/(chargeT*FIELD_ION_COST)=20/chargeT →
                                 // 充能时间效果明显, 且高强度(λ≤1.6/s)不被能量耗尽压暗(#14879实测
                                 // S=1000 反而比 S=800 暗: cost=0.10时 λ_max=1/s 顶到耗尽)
#define FIELD_SCAN_MAX 262144u   // 伙伴扫描上限(活粒子窗口远超此值时截断, 成本界)
// ---- #14878 多电场相互作用: 同性相斥/异性相吸 + 异性放电一起销毁 ----
#define FIELD_COULOMB   120.0    // 库仑系数(px²·万伏⁻²米⁻²标定): a = K·|S1|·|S2|/d² px/s²
#define FIELD_VDRAG     1.2      // 速度弛豫(s⁻¹): 终端漂移速度≈a/FIELD_VDRAG(过阻尼语义)
#define FIELD_DRIFT_MAX 500.0    // 电场间漂移速度上限(px/s) — 防近距奇点爆炸
#define FIELD_ELEC_FRAC 0.34     // 电极等效半径 = 影响半径×此比例(超导体球等效尺寸)
#define FIELD_ELEC_MIN_R 26.0    // 电极等效半径下限(px, 本体极小时仍可贯通)

if(type==4u && svSp4==7u && life > 0.0){
    int emIdE = int(p.extra.y);
    float chargeT = 10.0, blinkHz = 3.0, sevE = 0.0, lockE = 0.0;
    if(emIdE >= 0 && emIdE < uEmitterWindCount){
        chargeT = max(emitters[emIdE].velParams.z, 0.05);   // vfxC 充能时间(s)
        blinkHz = max(emitters[emIdE].velParams.w, 0.0);    // vfxA 平均电离频率(Hz)
        sevE = emitters[emIdE].velParams.y;                 // vfxB 电场强度(万伏/米, 带号)
        lockE = emitters[emIdE].extraParams.z;              // 1=锁定变体(sv7), 0=随机变体域
    }
    // 强度: 锁定发射器实时取面板滑条(改值即时生效); 随机变体域取出生逐粒子随机值。
    float S = (lockE > 0.5 && abs(sevE) > 0.001) ? sevE : p.extra2.w;
    p.extra2.w = S;

    float h = uHumidity;                      // NaN防护: clamp(NaN)=NaN会毒化k/pGate全链
    h = (h > 0.0 && h <= 1.0) ? h : 0.0;
    float Eb = 300.0 * (1.0 - 0.55 * h);      // 湿度修正后的击穿场强(万伏/米)
    float k = abs(S) / max(Eb, 1.0);          // 过电压比(k>1方可电离)

    // 有效影响半径: 面板半径px>0用之; 0=按电场强度自动(画面半对角×k/3)
    float halfDiag = 0.5 * length(uWorldScreen.xy);
    float R = p.extra3.z;
    if(R < 1.0)
        R = halfDiag * clamp(k / 3.0, 0.12, 1.0);
    p.extra3.w = R;

    // 充能: 能量损失后自动补满 (满能量=1.0)
    float energy = min(p.extra2.x + dt / chargeT, 1.0);

    // ---- #14878 多电场相互作用(#2919): 扫描全部电场粒子 ----
    // 库仑力: a = FIELD_COULOMB·|S1|·|S2|/d², 同号反向(斥)/异号同向(吸)。
    // 异性电离贯通判据(强度·湿度·距离): 球面场S的电极电荷∝S·rEff²(rEff=影响半径
    // ×FIELD_ELEC_FRAC), 间隙中点场强 E_gap = 4(|S1|r1² + |S2|r2²)/d² — 对称式,
    // 两端线程算得同值 → 同帧一致判定; E_gap≥Eb(h)才可能击穿, 概率另受闪烁频率
    // 与双方储能门控(随机回击节奏)。放电: 全部能量损失 + 双方寿命截到电弧时长
    // → 弧灭即一起销毁(#14878), 发射器补发新粒子后重复吸引→放电循环。
    float pGate = clamp((k - 1.0) / (k + 1.0), 0.0, 1.0);
    float pEv = blinkHz * dt * pGate;                    // 单电场电离泊松概率
    float rOwn = max(R * FIELD_ELEC_FRAC, FIELD_ELEC_MIN_R);
    float2 coulomb = float2(0.0, 0.0);
    float bestGapE = 0.0;
    int bestJ = -1;
    uint scanN = min(uint(uFrameParams.y), FIELD_SCAN_MAX);
    for(uint j = 0u; j < scanN; j++){
        if(j == idx) continue;
        Particle q = particles[j];
        if(q.velLife.w <= 0.0) continue;                 // 死槽(life在velLife.w, 旧z判据误把vz=0当死槽→伙伴全漏)
        if(q.typeColor.x != 4.0 || q.typeColor.y != 49.0) continue;  // 非电场
        float Sq = q.extra2.w;
        if(Sq == 0.0) continue;
        float2 dxy = q.posSize.xy - pos.xy;
        float dd = max(length(dxy), 8.0);                // 近距截断防力奇点
        float2 dirij = dxy / dd;
        float fmag = FIELD_COULOMB * abs(S) * abs(Sq) / (dd * dd);
        coulomb += (S * Sq < 0.0 ? dirij : -dirij) * fmag;
        if(S * Sq < 0.0 && q.extra2.x >= FIELD_ARC_MIN_ENERGY && energy >= FIELD_ARC_MIN_ENERGY){
            float rEffQ = max(max(q.extra3.w, q.extra3.z) * FIELD_ELEC_FRAC, FIELD_ELEC_MIN_R);
            float gapE = 4.0 * (abs(S) * rOwn * rOwn + abs(Sq) * rEffQ * rEffQ) / (dd * dd);
            if(gapE > bestGapE){ bestGapE = gapE; bestJ = int(j); }
        }
    }

    // 静电力→加速度并入**局部vel**: d3写回前用 p.velLife=float4(vel,life)/p.posSize=
    // float4(pos,size) 从局部变量重建, 直改p.*会被覆盖丢弃(extra2/extra3不受影响)。
    // 弛豫阻尼防 runaway, 终端速度≈coulomb/FIELD_VDRAG, 上限钳制防近距奇点。
    float2 vF = vel.xy + coulomb * dt;
    vF *= exp(-dt * FIELD_VDRAG);
    float vsF = length(vF);
    if(vsF > FIELD_DRIFT_MAX) vF = vF * (FIELD_DRIFT_MAX / max(vsF, 1e-4));
    vel.xy = vF;

    float arcLife = max(p.extra3.y - dt, 0.0);
    if(bestJ >= 0){
        float kg = bestGapE / max(Eb, 1.0);              // 间隙过电压比(湿度已含在Eb)
        float pArc = blinkHz * dt * clamp((kg - 1.0) / (kg + 1.0), 0.0, 1.0);
        // 成对共享骰面(min索引+强度积) → 两端线程同帧判定一致(一起销毁)
        float r1 = frac(sin(float(min(idx, bestJ)) * 7.13 + abs(S) * 0.013 + time * 9.7) * 43758.5453);
        p.extra3.x = float(bestJ + 1);                   // 伙伴idx+1(VS取位置画贯通弧)
        if(pArc > 0.0 && r1 < pArc){
            energy = 0.0;                                // 异性贯通: 全部能量损失
            arcLife = FIELD_ARC_DUR;
            life = min(life, FIELD_ARC_DUR * 0.85);   // 双方寿命截到电弧时长→弧灭即一起销毁(#14878)
        } else if(arcLife <= 0.0){
            p.extra3.x = 0.0;
        }
    } else if(arcLife <= 0.0){
        p.extra3.x = 0.0;
    }

    // ---- 单电场电离(#14852特斯拉喷流): 活动量模型 ----
    // act = Σ事件抬升 × 指数衰减(τ=2s, 与blink无关): 平衡值 act_ss = λ·0.35·BOLT_DUR·τ
    // = 0.154λ (λ=blink×过电压门控)。旧抬升1.2/上限2.4使 λ≥0.29 即顶到饱和 →
    // 「闪烁频率」「充能时间」几乎无观感差异(#14875实测), 现抬升0.35/上限4.0。
    // 能量: 单次电离只损失固定比例 FIELD_ION_COST(风主令), 可持续事件率
    // =1/(chargeT·FIELD_ION_COST) → 充能时间越长越稀疏暗淡(#14875)。
    float tauInv = 0.5;
    float act = p.extra2.y * exp(-dt * tauInv);
    float cost = FIELD_ION_COST;
    if(blinkHz > 0.05 && arcLife <= 0.0 && energy >= cost && pGate > 0.0){
        float r2 = frac(sin(seed * 0.113 + time * 5.9 + float(idx) * 3.77) * 24631.713);
        if(r2 < pEv){
            act = min(act + FIELD_BOLT_DUR * 0.35, FIELD_BOLT_DUR * 4.0);
            energy -= cost;                       // 只损失部分能量
        }
    }

    p.extra2.x = energy;
    p.extra2.y = act;
    p.extra3.y = arcLife;
}
