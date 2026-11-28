// vs_lens_quad.hlsl — (#2904) 镜头水滴实例quad VS(每滴1实例×4顶点
// TRIANGLESTRIP, SV_InstanceID=池槽位, 零输入装配)
// 读池SRV(t0)展开滴+尾迹覆盖quad; 局部坐标duv=滴中心系r单位
// (x=速度方向, 滑落=+y像素下; y=垂直)。一个VS服务双FS:
// fs_lens_quad(本体: 形状域|duv|<~1.5) + fs_lens_trail(尾迹:
// duv.x∈[-trailRU,0]写wetMask)。死滴/出屏→4顶点压裁剪外(零光栅)。
// b1=LensDropRenderParams; t0=池SRV。
// ====================================================================
#include "lens_drop_shared.hlsli"

cbuffer LensRenderParams : register(b1) {
    float2 uScreenSize; float uTime; float uIntensity;
    float2 uWind; float uLensStrength; float uOpacity;
    float uWeatherLight[3]; float uHasScene;
    float uMicroDens; float uTrailRefr; float uDt; float _padLR;
};

StructuredBuffer<LensDrop> pool : register(t0);

struct VSOut {
    float4 pos : SV_Position;   // RT像素
    float2 duv : TEXCOORD0;     // 滴中心系局部坐标(r单位, x=速度方向)
    float4 d0   : TEXCOORD1;    // [r, state, seed, age]
    float4 d1   : TEXCOORD2;    // [vel.x, vel.y, trailRU, -]
};

VSOut VSMain(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    VSOut o;
    LensDrop d = pool[iid];
    // 死滴退化: 4顶点同点压到裁剪空间外(零面积, 无光栅开销)
    if (d.state == LENS_ST_FREE) {
        o.pos = float4(4, 4, 0.5, 1);
        o.duv = 0; o.d0 = 0; o.d1 = 0;
        return o;
    }
    // quad覆盖域(r单位): SPLAT出生环2.4r; REST圆1.6r; SLIDE拉伸
    // (速度方向半长=尾迹+1.6r, 垂直1.6r) — 尾长∝速度(高速大滴
    // 拖长尾, 上限LENS_TRAIL_LEN_MAX uv)
    float trailRU = 0;
    float halfU = 1.6, halfV = 1.6;
    if (d.state == LENS_ST_SPLAT) { halfU = 2.4; halfV = 2.4; }
    if (d.state == LENS_ST_SLIDE) {
        float speed = length(d.vel);
        trailRU = min(speed / max(d.r, 1e-4) * 0.55,
                      LENS_TRAIL_LEN_MAX / max(d.r, 1e-4));
        halfU = trailRU + 1.6;
    }
    // 轴: 速度方向(SLIDE)/竖直(静止滴: 尾迹无关, duv.y=垂直)
    float2 axisU = (d.state == LENS_ST_SLIDE)
                       ? normalize(d.vel + float2(0, 1e-5))
                       : float2(0, 1);
    float2 axisV = float2(-axisU.y, axisU.x);
    // quad角(vid: 0=左下 1=右下 2=左上 3=右上, TRIANGLESTRIP)
    float2 cuv = float2((vid & 1) ? halfU : -halfU, (vid & 2) ? halfV : -halfV);
    // duv→像素: 中心posPx, rPx=r×屏高(uv域y单位), axisU/V展开
    float2 posPx = d.pos * uScreenSize;
    float rPx = max(d.r * uScreenSize.y, 1.5);
    float2 px = posPx + axisU * (cuv.x * rPx) + axisV * (cuv.y * rPx);
    o.pos = float4(px, 0.5, 1);
    o.duv = cuv;
    o.d0 = float4(d.r, d.state, d.seed, d.age);
    o.d1 = float4(d.vel, trailRU, 0);
    return o;
}
