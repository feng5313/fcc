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
#define FIELD_SCAN_MAX 262144u // 伙伴扫描上限(活粒子窗口远超此值时截断, 成本界)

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

    // ---- 正负电场贯通放电: 扫描异号最近伙伴(互在影响范围内) ----
    // 泊松事件率 = 闪烁频率×过电压门控(与单电场电离同源骰面); 须双方储能≥阈值,
    // 否则放电后下一帧微量充能即再燃 → 电弧常亮(失去随机回击节奏)。
    float pGate = clamp((k - 1.0) / (k + 1.0), 0.0, 1.0);
    float pEv = blinkHz * dt * pGate;
    uint scanN = min(uint(uFrameParams.y), FIELD_SCAN_MAX);
    int bestJ = -1;
    float bestD = 1e9;
    for(uint j = 0u; j < scanN; j++){
        if(j == idx) continue;
        Particle q = particles[j];
        if(q.velLife.z <= 0.0) continue;                 // 死槽
        if(q.typeColor.x != 4.0 || q.typeColor.y != 49.0) continue;  // 非电场
        float Sq = q.extra2.w;
        if(S * Sq >= 0.0) continue;                      // 需异号(正↔负)
        if(q.extra2.x < FIELD_ARC_MIN_ENERGY) continue;  // 伙伴储能须达阈值
        float2 dxy = q.posSize.xy - pos.xy;
        float dd = length(dxy);
        float Rq = max(q.extra3.w, q.extra3.z);          // 上一帧有效半径
        if(dd > min(R, Rq)) continue;                    // 互达才贯通
        if(dd < bestD){ bestJ = int(j); }
    }

    float arcLife = max(p.extra3.y - dt, 0.0);
    float r1 = frac(sin(seed * 0.017 + time * 9.7 + float(idx) * 1.31) * 43758.5453);
    if(bestJ >= 0 && energy >= FIELD_ARC_MIN_ENERGY && k > 1.0 && pEv > 0.0 && r1 < pEv){
        energy = 0.0;                    // 贯通放电: 全部能量损失
        arcLife = FIELD_ARC_DUR;
        p.extra3.x = float(bestJ + 1);   // 伙伴idx+1(VS按此取伙伴位置)
    } else if(arcLife <= 0.0){
        p.extra3.x = 0.0;
    }

    // ---- 单电场电离(#14852电辉光球): 活动量模型 ----
    // act 慢衰减(decay≈blink*0.35 → τ≈2.9×平均事件间隔) + 每次泊松事件抬升;
    // cost=1/(chargeT·blink) 使平均消耗≡充电率 → 动态平衡时 act 恒>0,
    // 电离亮线永不消失(而非完全随机闪现)。种子extra2.z保持出生值=形态基线。
    float decay = max(blinkHz, 0.5) * 0.35;
    float act = max(p.extra2.y - dt * decay, 0.0);
    float cost = clamp(1.0 / (chargeT * max(blinkHz, 0.2)), 0.02, 1.0);
    if(blinkHz > 0.05 && arcLife <= 0.0 && energy >= cost && pGate > 0.0){
        float r2 = frac(sin(seed * 0.113 + time * 5.9 + float(idx) * 3.77) * 24631.713);
        if(r2 < pEv){
            act = min(act + FIELD_BOLT_DUR * 0.75, FIELD_BOLT_DUR * 2.2);
            energy -= cost;                       // 只损失部分能量
        }
    }

    p.extra2.x = energy;
    p.extra2.y = act;
    p.extra3.y = arcLife;
}
