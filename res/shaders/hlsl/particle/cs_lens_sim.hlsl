// cs_lens_sim.hlsl — (#2904) 镜头水滴对象池状态机(每线程一滴, 256槽)
// 每滴独立对象全生命周期: FREE→(雨滴撞击镜头, 泊松预算原子抢占)
// SPLAT出生环→REST静止[蒸发/补击增重/接触线钉扎]→(质量超临界失稳,
// 风降低阈值)→SLIDE滑落[粘滑stick-slip+重力风加速度+速度阻尼+
// 吞并路径滴(brute-force扫描, 被吞者自杀登记质量)]→(出屏/寿命30s)回收。
// 风主令: 平均≤3滴/s(C++控制预算), 寿命≤30s, 大雨大滴小雨细碎,
// 滑落姿态受风力风向(风=加速度项, 轨迹倾斜+失稳提前)。
// b0=LensDropSimParams; u0=池UAV(40B×256), u1=counter UAV
// ([0]spawn预算+[1+i]槽i被吞体积, 量化1e-8)。
// ====================================================================
#include "lens_drop_shared.hlsli"

cbuffer LensSimParams : register(b0) {
    float2 uScreenSize; float uDt; float uTime;
    float uIntensity; float2 uWind; float uLensStrength;
    float uEvapScale; float2 uWetSize; float uHumidity;
};

RWStructuredBuffer<LensDrop> pool : register(u0);
RWStructuredBuffer<uint> counter : register(u1);   // [0]预算 [1+i]被吞

// ---- 随机(wang hash域[0,1)) ----
float hash1(uint n) {
    n = (n ^ 61u) ^ (n >> 16);
    n = n + (n << 3);
    n = n ^ (n >> 4);
    n = n * 0x27d4eb2du;
    n = n ^ (n >> 15);
    return float(n & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

// 屏幕风(uWind语义与雨帘同源: x=屏幕右, y=世界Z深处)→滴滑落2D加速度域
float2 windScreen2D(float wind01) {
    float2 d = normalize(uWind.xy + 1e-6);
    // z深处分量对贴镜头滴只产生微弱向下拖拽(35%), 横向分量全量
    return d * float2(1.0, -abs(d.y) * 0.35) * (LENS_WIND_ACC * wind01);
}

[numthreads(64, 1, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID) {
    const uint i = tid.x;
    if (i >= LENS_DROP_MAX) return;
    LensDrop d = pool[i];
    const float wind01 = saturate(length(uWind) / 3.0);
    const float inten01 = saturate((uIntensity - 0.35) / 1.85);
    const float dt = uDt;

    if (d.state == LENS_ST_FREE) {
        // ---- 出生: 原子抢预算(剩余≥1才出生; C++帧首按≤3滴/s写预算) ----
        uint old;
        InterlockedAdd(counter[0], 0xFFFFFFFFu, old);   // -1
        if (old >= 1) {
            float s1 = hash1(i * 73377713u + uint(uTime * 977.0));
            float s2 = hash1(i * 1299721u + uint(uTime * 17331.0));
            float s3 = hash1(i * 316331u + uint(uTime * 55111.0));
            counter[1 + i] = 0;      // 换主人: 清残留被吞登记(防新滴凭空增重)
            // 出生半径: 大雨大滴/小雨细碎(#14772), seed取域内值;
            // 迎风侧偏置: 风把雨斜打向镜头, 上风半屏略密
            float rLo = lerp(LENS_R_LO_SMALL, LENS_R_LO_BIG, inten01);
            float rHi = lerp(LENS_R_HI_SMALL, LENS_R_HI_BIG, inten01);
            d.pos = float2(saturate(s1 + sign(uWind.x) * wind01 * 0.06),
                           0.04 + 0.92 * s2);
            d.vel = float2(0, 0);
            d.r = lerp(rLo, rHi, s3);
            d.state = LENS_ST_SPLAT;
            d.age = 0;
            d.life = 0;
            d.seed = s3;
            d.stuck = 0;
            pool[i] = d;
        }
        return;
    }

    // ---- 活滴通用: 寿命令(≤30s) ----
    d.life += dt;
    d.age += dt;
    if (d.life > LENS_LIFE_MAX) { d.state = LENS_ST_FREE; pool[i] = d; return; }

    if (d.state == LENS_ST_SPLAT) {
        // 出生撞击环动画→静止(FS消费age渲染扩散环)
        if (d.age > LENS_SPLAT_T) { d.state = LENS_ST_REST; d.age = 0; }
        pool[i] = d;
        return;
    }

    if (d.state == LENS_ST_REST) {
        // ---- 蒸发: 小滴数秒蒸干, 大滴长期滞留 ----
        float evap = LENS_EVAP_BASE * uEvapScale * (0.7 + 0.6 * d.seed);
        float m = d.r * d.r * d.r - evap * dt;
        // ---- 补击: 后续雨滴砸中同位置增重(大雨更频) ----
        float hitP = inten01 * 0.6 * dt;
        float rh = hash1(i * 7717u + uint(uTime * 3119.0));
        if (rh < hitP) m += m * (0.18 + 0.35 * rh / max(hitP, 1e-4));
        if (m < 1.0e-9) { d.state = LENS_ST_FREE; pool[i] = d; return; }  // 蒸干
        d.r = pow(m, 1.0 / 3.0);
        if (d.r > LENS_R_MAX) d.r = LENS_R_MAX;
        // ---- 失稳: 表面张力临界半径(每滴seed变异; 风推侧力降阈值42%) ----
        float rCrit = lerp(LENS_RCRIT_LO, LENS_RCRIT_HI, d.seed)
                      * (1.0 - 0.42 * wind01);
        if (d.r > rCrit) {
            d.state = LENS_ST_SLIDE;
            d.age = 0;
            d.stuck = 0;
            d.vel = float2(0, 0.004);   // 微起步(打破对称)
        } else {
            // ---- 被吞检查: 扫描SLIDE滴, 落入其路径→自杀登记质量 ----
            for (uint j = 0; j < LENS_DROP_MAX; j++) {
                LensDrop s = pool[j];
                if (s.state != LENS_ST_SLIDE) continue;
                float dist = length(s.pos - d.pos);
                if (dist < s.r * 0.92 + d.r * 0.2) {
                    // 体积量化1e-8原子登记到吞并者(其帧首读走合并)
                    InterlockedAdd(counter[1 + j],
                                   uint(d.r * d.r * d.r * 1.0e8 + 0.5));
                    d.state = LENS_ST_FREE;   // 自杀
                    break;
                }
            }
        }
        pool[i] = d;
        return;
    }

    // ---- SLIDE: 粘滑动力学 + 吞并吸收 + 出屏回收 ----
    {
        // 帧首吸收被吞质量(竞争丢失≈单帧量, 等效微蒸发, 无状态撕裂)
        uint v = counter[1 + i];
        if (v > 0) {
            counter[1 + i] = 0;
            float m = d.r * d.r * d.r + float(v) * 1.0e-8;
            d.r = min(pow(m, 1.0 / 3.0), LENS_R_MAX);
        }
        // 动力学: 质量项放大重力(大滴滑快), 粘滞阻尼(小滴摩擦强)
        float rCrit = lerp(LENS_RCRIT_LO, LENS_RCRIT_HI, d.seed);
        float mf = saturate((d.r * d.r * d.r) / (rCrit * rCrit * rCrit));
        float g = LENS_G_ACC * (0.55 + 0.45 * mf);
        float dragK = lerp(LENS_DRAG_LO, LENS_DRAG_HI,
                           saturate((d.r - 0.006) / 0.012));
        float2 a = float2(0, g) + windScreen2D(wind01) - dragK * d.vel;
        d.vel += a * dt;
        d.pos += d.vel * dt;
        // stick-slip: 低速累积钉住(走走停停=真实玻璃观感), 0.45s重钉扎
        if (length(d.vel) < LENS_V_STOP) {
            d.stuck += dt;
            d.vel *= 0.5;
            if (d.stuck > LENS_STUCK_MAX) {
                d.state = LENS_ST_REST;   // 重钉扎(质量保留, 可再失稳)
                d.age = 0;
                d.stuck = 0;
            }
        } else {
            d.stuck = 0;
        }
        // 出屏回收(含余量)
        if (d.pos.y > 1.0 + d.r * 3.0 || d.pos.x < -d.r * 2.0 ||
            d.pos.x > 1.0 + d.r * 2.0)
            d.state = LENS_ST_FREE;
        pool[i] = d;
    }
}
