// ============================================================================
// [cs_drop_events.hlsl] #3016 粒子触水事件 → 高度场落点展开 (纯GPU)
//
// 取代旧 CPU 链: physics CS 写 waterEvents → staging 回读 → CPU 解包/队列/
// kind策略/半径换算 → injectDropAt 逐落点全幅 pass。本 CS 直接在 GPU 上把
// 事件展开成批落点槽 (ps_drop_batch 单次全幅注入), CPU 零回读零逐事件工作。
//
// t0 = waterEvents (布局与 particle/physics/decl_env_water.hlsl WaterEventsBuf
//      一致: 头16B(count+pad) + ev[64]=(图片uv, refPx半径, 强度比) + kind[64])
// u0 = 批落点槽 float4[128] (每落点2槽: (dropUV.xy,rX,rY) / (segEnd.xy,strength,_,_))
// u1 = 计数 int[4]: [0]=已收录总数(ps_drop_batch 消费), [1..3]=kind1/2/3 限流计数
// ============================================================================
struct WaterEvtBuf { uint count; uint pad0[3]; float4 ev[64]; float kind[64]; };
StructuredBuffer<WaterEvtBuf> events : register(t0);

cbuffer CB : register(b0) {
    float2 adv;            // HF 平流补偿 (海洋内容域 = 采样域 - adv)
    float imgAspect;       // 图片 dw/dh
    float imgLenPx;        // max(dw,dh) — 半径 px→HF UV 归一
    float imgDh;           // 图片显示高 px (海洋世界半径→像素换算分母)
    float hfRes;           // 高度场分辨率 (最小半径 2 texel)
    float dropRadiusPx;    // rp.dropRadiusPx (叶族/器物兜底半径)
    float strengthScale;   // rp.strengthScale (水面线框 vfxC)
    float persp;           // 水波透视衰减 (hCoef = 1 - persp·高度)
    float fovV;            // 海洋相机俯仰 FOV rad
    float horizonV;        // 海洋几何地平线 (图片v)
    float camH;            // 相机离水面高 m
    float oceanOn;         // 1=海洋模式 (地平线以上拒绝注入)
    float oceanWorld;      // 1=海洋3D真渲染消费 (世界恒定半径换算 + 强度×3 + adv补偿)
};

RWBuffer<float4> drops : register(u0);   //  typed R32G32B32A32, 128元 (CPU可清/PS直读)
RWBuffer<uint> cnt : register(u1);       //  typed R32_UINT, 4元 ([0]=总数, [1..3]=kind限流)

// 图片UV → 高度场UV (与 dx11_ripples imageUVToHf 同式: 短边压缩)
float2 imgToHf(float2 iuv, float asp) {
    return (asp < 1.0) ? float2(iuv.x * asp, iuv.y) : float2(iuv.x, iuv.y / asp);
}

[numthreads(32, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint e = tid.x;
    uint n = min(events[0].count, 64u);
    if (e >= n) return;

    float4 ev = events[0].ev[e];
    int kind = (int)events[0].kind[e];
    int k = clamp(kind, 1, 3);

    // kind 限流 (与旧 main_dx11 CPU drain 同策: 叶族≤2/帧, 器物≤4/帧)
    uint cap = (k == 1) ? 2u : (k == 2) ? 4u : 64u;
    uint rank;
    InterlockedAdd(cnt[k], 1u, rank);
    if (rank >= cap) return;

    float2 iuv = ev.xy;              // 图片UV (v=0 顶)
    float radiusPx = max(ev.z, 0.05);   // injectDropAt 同式下限
    float strength = ev.w;
    if (iuv.x < 0.0 || iuv.x > 1.0 || iuv.y < 0.0 || iuv.y > 1.0) return;  // injectDropAt 同式拒绝
    if (strength <= 0.0) strength = 1e-4;   // kind1/2 随后覆写; 原值≤0兜底可注入

    // kind 策略 (旧 CPU drain 逐式同源):
    //   1=叶族轻物 → 雨滴同级 (rad=dropRadiusPx·0.3·0.4, str=0.14·scale·0.405)
    //   2=器物     → 物理σ直出 rad(>0.05 否则 dropRadiusPx·2), str=0.14·scale·比
    //   3=陨石等   → 事件原值
    if (kind == 1) {
        radiusPx = dropRadiusPx * 0.3 * 0.4;
        strength = 0.14 * strengthScale * 0.405;
    } else if (kind == 2) {
        radiusPx = (radiusPx > 0.05) ? radiusPx : dropRadiusPx * 2.0;
        strength = 0.14 * strengthScale * (strength > 0.0 ? strength : 1.0);
        if (!(radiusPx > 1.0 && strength > 1e-5)) return;
    }

    // 透视高度衰减: 仅 kind1(旧 injectDropAt(...,false,false)=skipPerspFade false)
    // kind2/3 旧走默认 skipPerspFade=true → hCoef=1 (器物沉波不因高度削弱)
    if (kind == 1) {
        float hCoef = max(0.1, 1.0 - persp * (1.0 - iuv.y));
        strength *= hCoef;
    }

    // 海洋模式: 地平线以上/贴线带(t>225m)无水面 → 拒绝
    if (oceanOn > 0.5) {
        float sinP = sin((horizonV - iuv.y) * fovV);
        if (sinP >= -0.02) return;
        if (oceanWorld > 0.5) {
            // 注入半径=世界恒定 m (近大远小由透视自然呈现): ref 20px = 0.65m σ
            float Rm = radiusPx * (0.65 / 20.0);
            float t = camH / (-sinP);
            float vSpanM = 2.0 * t * tan(fovV * 0.5);
            radiusPx = Rm / vSpanM * imgDh;
            strength *= 3.0;   // #2527风主令: 海洋水波实际强度×3
        }
    }

    float2 hf = imgToHf(iuv, imgAspect);
    if (oceanWorld > 0.5) hf -= adv;      // 平流=采样域偏移 (与消费端 -adv 同源)
    hf -= floor(hf);                      // 跨缝回卷
    float radiusUV = max(radiusPx / max(imgLenPx, 1.0), 2.0 / max(hfRes, 1.0));

    uint slot;
    InterlockedAdd(cnt[0], 1u, slot);
    if (slot >= 64u) return;
    drops[slot * 2]     = float4(hf.x, hf.y, radiusUV, radiusUV);
    drops[slot * 2 + 1] = float4(hf.x, hf.y, strength, 0.0);   // segEnd=drop (单点)
}
