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
#define FIELD_PULSE_DUR 0.35   // 活动量冲击基准时长(s) — 与 type/bb_fn_efield.hlsl 同值
                               // (#14936: 放电本身持续0.5~8s逐事件随机, 此处只管冲击抬升)
#define FIELD_ARC_DUR  0.20   // 贯通电弧时长(s) — #14902风主暂定0.2秒, 弧尽即双方销毁
#define FIELD_ARC_MIN_ENERGY 0.5 // 贯通放电最低储能(击穿电位恢复半程) — 防每帧重燃=常亮
#define FIELD_ION_COST 0.004     // 单电场单次电离能量损失比例(风主令"只损失部分能量")。
                                 // #14904: 「闪烁频率」语义=单电场随机放电**平均频率**,
                                 // 可持续事件率=1/(chargeT·cost)=250/chargeT 须覆盖滑条
                                 // 上限20Hz(默认chargeT=10→25/s✅); 旧0.05时上限仅
                                 // 20/chargeT(chargeT=10→2/s) → 实测平均频率远低于参数。
#define FIELD_TIP_BASE 0.46    // 单极电离最远距离比例 = 影响半径×(BASE+RANGE×过电压饱和度)
#define FIELD_TIP_RANGE 0.42   // — 与 type/bb_fn_efield.hlsl 的 tipMax 同式(#14902:
                               // 异性对"双方单极放电最远距离之和"内即贯通, 不再吸到相撞)
#define FIELD_TIP_MAX 0.86
#define FIELD_TIP_MIN 0.20
#define FIELD_SCAN_MAX 262144u   // 伙伴扫描上限(活粒子窗口远超此值时截断, 成本界)
// ---- #14878 多电场相互作用: 同性相斥/异性相吸 + 异性放电一起销毁 ----
#define FIELD_COULOMB   120.0    // 库仑系数(px²·万伏⁻²米⁻²标定): a = K·|S1|·|S2|/d² px/s²
#define FIELD_VDRAG     1.2      // 速度弛豫(s⁻¹): 终端漂移速度≈a/FIELD_VDRAG(过阻尼语义)
#define FIELD_DRIFT_MAX 500.0    // 电场间漂移速度上限(px/s) — 防近距奇点爆炸
#define FIELD_ELEC_MIN_R 26.0    // 电极等效半径下限(px, 本体极小时仍可贯通)

if(type==4u && svSp4==7u && life > 0.0){
    int emIdE = int(p.extra.y);
    float chargeT = 10.0, blinkHz = 3.0, sevE = 0.0, lockE = 0.0, modeE = 4.0;
    if(emIdE >= 0 && emIdE < uEmitterWindCount){
        chargeT = max(emitters[emIdE].velParams.z, 0.05);   // vfxC 充能时间(s)
        blinkHz = max(emitters[emIdE].velParams.w, 0.0);    // vfxA 平均电离频率(Hz)
        sevE = emitters[emIdE].velParams.y;                 // vfxB 电场强度(万伏/米, 带号)
        lockE = emitters[emIdE].extraParams.z;              // 1=锁定变体(sv7), 0=随机变体域
        modeE = emitters[emIdE].emitShift.w;                // 出生位置模式(流光域上传)
    }
    // 强度: **仅"固定位置(mode4)+锁定sv7"取面板滑条**(改值即时生效); 非固定位置或
    // 随机变体域一律用出生逐粒子随机值(#14899风主令"非固定位置模式电场强度要随机
    // ±1000"; 旧此处无条件取面板值 → 出生随机被每帧覆盖, 实测mode1粒子S恒=面板值)。
    // 判定式与 cs_emit_post 电场出生块同口径(单源规则)。
    float S = (lockE > 0.5 && abs(sevE) > 0.001 && abs(modeE - 4.0) <= 0.5)
            ? sevE : p.extra2.w;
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

    // ---- #14878/#14902 多电场相互作用(#2919): 扫描全部电场粒子 ----
    // 库仑力: a = FIELD_COULOMB·|S1|·|S2|/d², 同号反向(斥)/异号同向(吸)。
    // 异性贯通判据(强度·湿度·距离): 每方单极电离最远距离 tip = 影响半径×
    //   (FIELD_TIP_BASE+FIELD_TIP_RANGE×过电压饱和度)(与FS丝束长度同式), 距离进入
    //   tipOwn+tipQ(两端电离域相接)即贯通 — 旧E_gap式需贴近才击穿, 表现为"异性吸到
    //   相撞"(#14902)。贯通节奏由弱场过电压比×「闪烁频率」决定; 放电: 全部能量损失 +
    //   双方寿命截到弧长(0.2s) → 弧尽同时销毁, 发射器补发新粒子后重复吸引→放电循环。
    // 过电压门控: k>1即接近满速(#14904「闪烁频率」语义=平均放电频率);
    // 旧 (k-1)/(k+1) 在 k=2 只有0.33 → 实测平均频率≈参数的1/3, 远低于设定。
    float pGate = clamp((k - 1.0) * 2.0, 0.0, 1.0);
    float pEv = blinkHz * dt * pGate;                    // 单电场电离泊松概率
    // 本粒子单极电离最远距离(与FS丝束tipMax同式): 过电压越强/半径越大→ reach越远
    float tipOwn = clamp(FIELD_TIP_BASE + FIELD_TIP_RANGE * clamp((k - 1.0) / 2.0, 0.0, 1.0),
                         FIELD_TIP_MIN, FIELD_TIP_MAX) * R;
    // (#3298 refine3项15) O(N_f×N)全扫→紧凑索引表扫描: cs_phys_field_list预收集
    // 电场槽位(t51), 本循环只遍历有效槽位; 条目已按活/电场过滤, 死槽检查保留
    // (同dispatch d3写回竞态窗口)。带宽≈N_f×count×128B ≪ N_f×N×128B。
    float2 coulomb = float2(0.0, 0.0);
    float bestReach = 0.0;
    int bestJ = -1;
    uint scanN = min(fieldListCount[0], FIELD_SCAN_MAX);
    for(uint k = 0u; k < scanN; k++){
        uint j = fieldList[k];
        if(j == idx) continue;
        Particle q = particles[j];
        if(q.velLife.w <= 0.0) continue;                 // 死槽(life在velLife.w)
        float Sq = q.extra2.w;
        if(Sq == 0.0) continue;
        float2 dxy = q.posSize.xy - pos.xy;
        float dd = max(length(dxy), 8.0);
        float2 dirij = dxy / dd;
        float fmag = FIELD_COULOMB * abs(S) * abs(Sq) / (dd * dd);
        coulomb += (S * Sq < 0.0 ? dirij : -dirij) * fmag;
        if(S * Sq < 0.0 && q.extra2.x >= FIELD_ARC_MIN_ENERGY && energy >= FIELD_ARC_MIN_ENERGY){
            float kq = abs(Sq) / max(Eb, 1.0);
            float rQ = max(q.extra3.w, q.extra3.z);
            if(rQ < 1.0) rQ = halfDiag * clamp(kq / 3.0, 0.12, 1.0);
            float tipQ = clamp(FIELD_TIP_BASE + FIELD_TIP_RANGE * clamp((kq - 1.0) / 2.0, 0.0, 1.0),
                               FIELD_TIP_MIN, FIELD_TIP_MAX) * rQ;
            // #14902: 距离进入"双方单极放电最远距离之和"即贯通(旧E_gap式要求贴近
            // 才击穿 → 异性对吸到相撞); 取最远可达伙伴为贯通对象
            if(dd <= tipOwn + tipQ && (tipOwn + tipQ) > bestReach){
                bestReach = tipOwn + tipQ; bestJ = int(j);
            }
        }
    }

    // 静电力→加速度并入**局部vel**: d3写回前用 p.velLife=float4(vel,life)/p.posSize=
    // float4(pos,size) 从局部变量重建, 直改p.*会被覆盖丢弃(extra2/extra3不受影响)。
    // 弛豫阻尼防 runaway, 终端速度≈coulomb/FIELD_VDRAG, 上限钳制防近距奇点。
    // (#14904)「固定位置」发射的电极=锚定(特斯拉线圈/云地闪语义): 旧库仑吸引把正负
    // 对拉到一起 → 天气闪电通道越放越短(风主实测"太短")。锚定域禁用库仑漂移, 改为向
    // 发射点位弹性归位(仍可被风吹偏但回位); 其余发射模式保持自由漂移(异性对须相互
    // 靠近才进入贯通域)。
    bool anchored = (modeE > 3.5 && emIdE >= 0 && emIdE < uEmitterWindCount);
    float2 vF = vel.xy + (anchored ? float2(0.0, 0.0) : coulomb * dt);
    vF *= exp(-dt * FIELD_VDRAG);
    if(anchored){
        float2 dA = emitters[emIdE].posShape.xy - pos.xy;
        vF = vF * exp(-dt * 2.0) + dA * dt * 6.0;
    }
    float vsF = length(vF);
    if(vsF > FIELD_DRIFT_MAX) vF = vF * (FIELD_DRIFT_MAX / max(vsF, 1e-4));
    vel.xy = vF;

    float arcLife = max(p.extra3.y - dt, 0.0);
    if(bestJ >= 0){
        // (#14956风主令)贯通判据(双方电离域相接)命中即**立刻**放电 — 不再按
        // 「闪烁频率」概率等待, 也**没有回击**: 一次放电把双方寿命截到弧长(0.2s),
        // 弧尽即同时销毁; 放电中(arcLife>0)与已放电(能量枯竭)一律不重燃。
        p.extra3.x = float(bestJ + 1);            // 伙伴idx+1(VS取位置画贯通线)
        if(arcLife <= 0.0 && energy >= FIELD_ARC_MIN_ENERGY){
            energy = 0.0;                         // 异性贯通: 全部能量损失
            arcLife = FIELD_ARC_DUR;
            life = min(life, FIELD_ARC_DUR);      // 双方寿命截到弧时长→弧尽同时销毁(#14902)
        } else if(arcLife <= 0.0){
            p.extra3.x = 0.0;                     // 已放电未死: 不再登记贯通对象
        }
    } else if(arcLife <= 0.0){
        p.extra3.x = 0.0;
    }

    // ---- 单电场电离(#14852特斯拉喷流): 活动量模型(冲击抬升, 供FS电极核/微抖) ----
    // act = Σ事件抬升 × 指数衰减(τ=2s, 与blink无关): 平衡值 act_ss = λ·0.35·PULSE_DUR·τ
    // = 0.245λ。旧抬升1.2/上限2.4使 λ≥0.29 即顶到饱和 → 「闪烁频率」「充能时间」
    // 几乎无观感差异(#14875实测), 现抬升0.35/上限4.0。放电丝存活时长由FS按事件
    // 各自随机(#14936 0.5~8s), 本活动量不再代表闪光时长。
    // 能量: 单次电离只损失固定比例 FIELD_ION_COST(风主令), 可持续事件率
    // =1/(chargeT·FIELD_ION_COST) → 充能时间越长越稀疏暗淡(#14875)。
    float tauInv = 0.5;
    float act = p.extra2.y * exp(-dt * tauInv);
    float cost = FIELD_ION_COST;
    if(blinkHz > 0.05 && arcLife <= 0.0 && energy >= cost && pGate > 0.0){
        float r2 = frac(sin(seed * 0.113 + time * 5.9 + float(idx) * 3.77) * 24631.713);
        if(r2 < pEv){
            act = min(act + FIELD_PULSE_DUR * 0.35, FIELD_PULSE_DUR * 4.0);
            energy -= cost;                       // 只损失部分能量
        }
    }

    p.extra2.x = energy;
    p.extra2.y = act;
    p.extra3.y = arcLife;
}
