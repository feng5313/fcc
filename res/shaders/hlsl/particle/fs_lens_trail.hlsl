// fs_lens_trail.hlsl — (#2904) 滑落滴尾迹写入wetMask(RTV, add blend
// 顺序无关): R=微滴清除量(滴+路径完全擦除微滴层→3A标志性"干净水道",
// 弱尾部分清除), G=尾迹水量(湿痕折射/高光强度, 帧率无关×uDt)。
// 光栅化写入天然解决多滴路径交叠写竞争; SPLAT撞击同步溅湿小域。
// b1=LensDropRenderParams; RTV=wetMask(半分辨率R32G32F, C++绑RTV+viewport)。
// ====================================================================
#include "lens_drop_shared.hlsli"

cbuffer LensRenderParams : register(b1) {
    float2 uScreenSize; float uTime; float uIntensity;
    float2 uWind; float uLensStrength; float uOpacity;
    float uWeatherLight[3]; float uHasScene;
    float uMicroDens; float uTrailRefr; float uDt; float _padLR;
};

struct VSOut {
    float4 pos : SV_Position;
    float2 duv : TEXCOORD0;
    float4 d0   : TEXCOORD1;
    float4 d1   : TEXCOORD2;
};

float4 PSMain(VSOut i) : SV_Target {
    float state = i.d0.y;
    float trailRU = i.d1.z;
    float speedK = saturate(length(i.d1.xy) * 22.0);
    float clearAmt = 0, wetAmt = 0;

    if (state == LENS_ST_SLIDE) {
        // 尾迹域: 滴本体+后方路径(duv.x∈[-trailRU, 0.9])
        float t = saturate(-i.duv.x / max(trailRU, 1e-3));
        if (i.duv.x > 0.9) discard;
        // 横向收窄: 头=滴宽(1r), 尾端0.3r
        float halfW = lerp(1.0, 0.3, t);
        if (abs(i.duv.y) > halfW) discard;
        // 清除: 头部完全清除, 弱尾渐弱(微滴被路径带走的物理渐变)
        clearAmt = (i.duv.x > -0.2) ? 1.0 : lerp(1.0, 0.25, t);
        // 水量: 头湿尾干, 速度越快越湿; ×uDt帧率无关
        wetAmt = pow(1 - t, 1.5) * (0.25 + 0.75 * speedK) * uDt * 11.0;
    } else if (state == LENS_ST_SPLAT) {
        // 撞击瞬间溅湿: 滴域内小量湿润+半清除(出生点雨痕)
        float dd = length(i.duv);
        if (dd > 1.15) discard;
        float k = (1 - saturate(i.d0.w / LENS_SPLAT_T));
        clearAmt = 0.5 * k;
        wetAmt = 0.3 * k * uDt * 11.0;
    } else {
        discard;   // REST不写尾迹
    }
    // wetMask为R32G32F(R=clearance, G=wet); add blend累积
    return float4(clearAmt, wetAmt, 0, 1);
}
