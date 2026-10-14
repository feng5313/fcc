
// ============================================================================
// vs_ocean_grid.hlsl — 3D 海洋网格顶点位移 VS (#2180 风主钦定方案B)
//
// 参考 GodotOceanWaves water.gdshader vertex() 直译: UV=VERTEX.xz; 逐cascade
// displacement += texture(displacements, uv*scales.xy, i).xyz * scales.z;
// distance_factor=exp衰减(150m起); VERTEX += displacement — 全位移(xyz),
// 同 xz 同位移 → clipmap 环共享边界顶点焊接天然水密。
// 投影: fcc 虚拟相机角度模型 (skImageUVToRay 逆运算) → iuv → 屏幕 → NDC;
// w=1 → 插值对世界 xz/距离线性 (仿射语义, 位移幅度物理正确)。
// cbuffer = dx11_ocean.cpp CBOcean (r16/r17=级联 uvScale/dispScale/normScale)。
// ============================================================================
#include "hlsl/ocean/ocean_shared_vs.hlsl"

struct VS_IN {
    float3 pos : POSITION;    // 世界 xz 网格点 (y=0 静水面), CPU 生成焊接
};
struct VS_OUT {
    float4 pos : SV_POSITION;
    // noperspective 必须与 ps_ocean_grid PS_IN 一致 — w=1 仿射下两种模式数值
    // 等价, 但 VS/PS 签名插值模式不匹配 = D3D11 linkage 非法 → 驱动崩溃
    noperspective float2 iuv : TEXCOORD0;   // 图片UV (投影链终点, PS mask/折射用)
    noperspective float2 scrUV : TEXCOORD1; // 屏幕UV (scene/hist 采样用)
    noperspective float3 wp : TEXCOORD2;    // 位移后世界点 (t/rd 用)
    noperspective float2 xz0 : TEXCOORD3;   // #2201 未位移平面域坐标 (FFT
                                            // 法线/泡沫场采样 — 场定义在
                                            // Euler 平面网格上; 仿射插值精确
                                            // = 顶点 xz 线性, H=0 时与
                                            // wp.xz 恒等)
};

VS_OUT main(VS_IN i) {
    VS_OUT o;
    float2 xz = i.pos.xz;

    // ── 参考 vertex() 直译: 全 cascade 位移累加 (物理量, 无假增益) ──
    // #2209 水流平流: FFT 位移采样域沿水流向量偏移 (r24.xy·time —
    // 输运=flowSpeed 纯值与 ocean_shared flowOff 同式) — 几何波峰随水流
    // 输运, 与 PS 波场法线/泡沫采样域对齐; WRAP 采样无缝
    float2 flowOff = r24.xy * r2.y;
    float3 disp = 0.0;
    [unroll] for (int c = 0; c < 2; c++) {
        float4 sc = (c == 0) ? r16 : r17;
        if (sc.x == 0.0 && sc.y == 0.0) continue;   // 未初始化级联跳过
        disp += fftDispTex.SampleLevel(sampWLin, float3((xz - flowOff) * sc.xy, (float)c), 0).xyz
              * sc.z;
    }
    // 位移软钳 (水密: 同 xz 同钳) — 极端波高 (滑条 16m → 位移 ±13m) 对
    // clipmap cell 过采样 → 几何自交/深度撕裂; soft-limit 保平滑波峰
    // #2201v5 波峰陡度根修 — y 波高与陡度彻底解耦:
    // 旧版软钳因子 f 作用于含 xz 增益的 3D 模长 → y 钳后波高随 choppy
    // 漂移 (增益放大 dm=波高被压 / dmax 随增益放大=波高暴涨, v1/v4 两次
    // 翻车同因), 且 saturate 把 [1,2] 上半程钳死 + 高波高域增益被钳吸收
    // = 调节无感。v5: f 统一按默认档增益 (2.4×0.669=1.606) 的 dm 计算 →
    // y 输出与旧版 choppy=1 逐字节一致且与滑条无关 (浪高唯一由波高滑条
    // 决定, 历史标定不变); xz = 谱位移 × 陡度增益 g × f (默认档 g=旧版
    // 同值); 独立水平软钳 (半波长级) 只防极端自交撕裂, 与波高标定无关。
    float dm = length(float2(length(disp.xz) * 1.606, disp.y));
    float dmax = max(2.0, waveHeight * 0.3);
    float f = (dm > dmax) ? dmax * (1.0 - exp(-dm / dmax)) / dm : 1.0;
    disp.y *= f;
    float g = ((choppy < 1.0) ? lerp(0.4, 2.4, max(choppy, 0.0))
                              : lerp(2.4, 3.2, min(choppy, 2.0) - 1.0)) * 0.669;
    disp.xz *= g * f;
    float um = length(disp.xz);
    float umax = max(2.0, waveLength * 0.48);
    if (um > umax) disp.xz *= umax * (1.0 - exp(-um / umax)) / um;
    // ── #10150 岸坡物理: 距离场驱动 (CPU EDT 连续场, 根治多层硬边界) ──
    //   水深 d = max(shoreM,0)·slope; 浅水幅度 k = d/(d+d0), d0=H/1.56
    //   (Miche 0.78d=H/2 锚点); 坡面截断: 浪头 ≤ H−slope·D (岸沿高=波高,
    //   钦定 — 水不越过 mask 边界); 岸外 (shoreM<0) 幅度→0。
    {
        float2 iuvS = worldToImageUV(float3(xz.x, 0.0, xz.y));
        float shoreM = shoreDistTexVS.SampleLevel(sampMaskVS, saturate(iuvS), 0).r;
        float depth = max(shoreM, 0.0) * shoreSlope;          // 水深 m
        float cap = waveHeight - shoreSlope * max(shoreM, 0.0);
        // H=0 时 d0=0，与陆地侧顶点 (shoreM≤0 → depth=0) 组成 0/0=NaN →
        // 顶点全 NaN 被光栅器整三角形丢弃 = 岸带大块三角缺 (#10262)。
        // 下限 0.1mm: H→0 水域 k→1 / 陆地 k=0 全程连续, H>0 行为不变。
        float d0 = max(waveHeight / 1.56, 1e-4);               // 浅水幅度半衰锚点
        float k = depth / (depth + d0);                        // 连续 0→1 (防0/0 NaN)
        // ── #2209 交互波 3D 化 (#10283): 鼠标/声场/雨/雹涟漪进顶点位移 ──
        // #10288 平流=采样域偏移: HF内容不动, 采样 -r24.zw (与ps_ocean/
        // 注入端同源); WRAP采样环流出界回卷。数值链: 涟漪σ=0.65m(细节波=
        // 1%图宽权威定义, 见 dx11_ripples dropSegAtImageUV); 环小于网格cell
        // (1.25m@Mid) → 顶点只响应粗包络, 增益×0.8 防欠采样锯齿放大;
        // 高频视觉主力=PS 法线链 interactionRipple×0.55 (毛细纹理);
        // 采样 sampWLin(LINEAR, #10150 同理); ×rippleStr 面板; 浅水k+cap同治
        float ripH = 0.0;
        if (rippleOnVS > 0.5 && rippleStrVS > 0.001) {
            float2 hfUV = imageToHfVS(saturate(iuvS)) - r24.zw;
            ripH = rippleTexVS.SampleLevel(sampWLin, hfUV, 0).r
                 * rippleStrVS * 0.8;
        }
        disp.y *= k;
        disp.y += ripH * k;
        disp.y = min(disp.y, max(cap, 0.0));   // 浪头 ≤ 坡面轨迹 (不越岸沿)
        disp.xz *= k;                          // 水平位移同步衰减 (不穿墙)
    }
    float dc = length(xz - camXZ);                  // 相机足迹距离 (参考 CAMERA_POSITION_WORLD.xz)
    float df = min(exp(-(dc - 150.0) * 0.007), 1.0);   // 参考 vertex() 衰减式
    float3 P = float3(xz.x, 0.0, xz.y) + disp * df;

    // #10178 相机平面防御剔除: 身后顶点 (P.z<=0.5) tan(yaw≈±90°) 爆炸值,
    // 与前方顶点构成的三角形跨 NDC±∞ 被裁剪成横贯屏幕水平长线。
    // 索引侧已剔除身后 quad (buildMesh), 此处防御跨界残余/位移拉回的顶点。
    if (P.z < 0.5) {
        o.pos = float4(-4.0, -4.0, 0.5, 1.0);   // 屏外固定点 (iuv=2 亦出界)
        o.iuv = float2(2.0, 2.0);
        o.scrUV = float2(2.0, 2.0);
        o.wp = P;
        o.xz0 = xz;
        return o;
    }

    // ── #10178 GPU侧取证 (r21.y=ohPad[0]真保留位, env FCC_GRID_DEBUG):
    // ⚠️ 标志勿用 r22.w(=gridRadius 320) 或 r20.w(=morphPhase 云演化相位
    // 随时间>0.5) — 两者恒/频>0.5 会劫持正常渲染, 均已踩坑实锤。
    // mode1: 正交直出 VS 计算后顶点 (x→NDC.x, z→NDC.y), P.y 由 PS 上色 —
    //   网格结构/位移场成像 (已验证: 零错乱, |Δh|中位0.05m)。
    // mode2: 直出角度投影链终点 scrUV — 实锤角度线性模型压扁+身后顶点
    //   tan 爆炸 → tan 透视+身后剔除根修依据。
    if (r21.y > 1.5) {
        float2 su = imageUVToScreenUV(worldToImageUV(P));
        o.pos = float4(su.x * 2.0 - 1.0, 1.0 - su.y * 2.0, 0.3, 1.0);
        o.iuv = float2(0.5, 0.5);
        o.scrUV = su;
        o.wp = P;
        o.xz0 = xz;
        return o;
    }
    if (r21.y > 0.5) {
        o.pos = float4(P.x / 1600.0, P.z / 1600.0, 0.3, 1.0);
        o.iuv = float2(0.5, 0.5);
        o.scrUV = float2(0.5, 0.5);
        o.wp = P;
        o.xz0 = xz;
        return o;
    }

    // ── 投影链 (角度模型逆运算; camH=虚拟眼高) ──
    float2 iuv = worldToImageUV(P);
    o.iuv = iuv;
    o.scrUV = imageUVToScreenUV(iuv);
    o.wp = P;
    o.xz0 = xz;
    // iuv → 屏幕像素 → NDC (y 翻转: 图片V向下, D3D NDC y向上)
    float2 spPx = o.scrUV * screenSize;
    o.pos = float4(spPx.x / max(screenSize.x, 1.0) * 2.0 - 1.0,
                   1.0 - spPx.y / max(screenSize.y, 1.0) * 2.0,
                   0.0, 1.0);
    // 硬件深度: w=1 → z 插值对世界线性; z=sat(相机到顶点距离/1600) (#10150
    // 200m取景标定后网格半径 1600m — 与全屏 ray-plane t 钳一致) — D3D11 NDC
    // z∈[0,1], LESS = 近者胜
    float d3 = length(P - float3(0.0, camH, 0.0));
    o.pos.z = saturate(d3 / 1600.0);
    return o;
}
