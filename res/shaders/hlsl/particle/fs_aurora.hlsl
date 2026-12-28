#include "hlsl/common/sky_common.hlsl"

cbuffer AuroraParams : register(b1) {
    float2 screen;
    float seconds, brightness;
    float2 center, displaySize;
    float2 rotation;
    float localUV, masked;
    float mode;
    float2 origin;
    float seed;
    float4 mCamera, mWind, mFrame, mPrevious, mBounds;
};
Texture2D<float4> maskTex : register(t34);
SamplerState s0 : register(s0);
#include "hlsl/particle/sky_strata.hlsl"

float aurHash(float x) {
    x = frac(x * 0.1031);
    x *= x + 33.33;
    return frac(x * (x + x));
}
float aurNoise(float x) {
    float f = frac(x);
    return lerp(aurHash(floor(x)), aurHash(floor(x)+1), f*f*(3-2*f));
}

// 沿磁力线投影到各层弧面；距离与高度单位 km。
float3 curtain(float2 slope, float t, float layer, float pixelWidth) {
    float phase = seed + 8.37 * layer;
    float x = slope.x + phase;
    float drift = x + 0.024*t;
    float fold = aurNoise(3.5*drift) - 0.5;
    float arc = 3.7*x + 0.14*t + 2.6*fold;
    float wrinkle = sin(3.1*arc + 3.5*aurNoise(7*x-0.09*t));
    float pleat = sin(8.0*arc + 1.8*wrinkle + 0.33*t);
    float distanceKm = (190 + 101*layer) * (1 + 0.26*sin(arc) + 0.19*fold
                         + 0.056*wrinkle + 0.012*pleat);
    // 地球曲率与粒子沉降能量共同决定光幕下缘。
    float h = slope.y * distanceKm + distanceKm*distanceKm / 12742.0;
    float energy = aurNoise(5.4*drift + 0.4*wrinkle);
    float base = 103 - 11*energy + 3*pleat;
    float z = h - base;
    float u = drift + 0.038*wrinkle + 0.031*fold + 0.007*pleat;
    float stream = aurNoise(38*u - 0.48*t);
    float rays = aurNoise(167*u + 2.7*stream + 0.56*t);
    float fine = aurNoise(490*u + 2*rays - 1.3*t);
    rays = lerp(0.5, rays, saturate(2 - 190*pixelWidth));
    fine = lerp(0.5, fine, saturate(2 - 530*pixelWidth));
    float flux = (0.11 + 1.35*energy*energy) * (0.32 + stream + rays*rays + 0.33*fine);
    float onset = smoothstep(-5, 8, z);
    // 绿氧 557.7nm，低空氮分子紫边，高空稀薄红氧 630nm。
    float green = onset * exp2(-max(z-9,0)/(25 + 23*energy));
    float violet = exp2(-0.026*z*z)*energy;
    float red = smoothstep(35, 115, z) * exp2(-max(z-115,0)/63);
    float haze = exp2(-abs(z-15)/39);
    float3 light = green*float3(0.085,1,0.52) + violet*float3(0.64,0.13,0.82);
    light += red * float3(0.38,0.065,0.23);
    return (light * flux + haze * float3(0.012,0.082,0.069)) / (1+0.49*layer);
}

float4 PSMain(float4 pos : SV_Position) : SV_Target0 {
    float2 uv = pos.xy / screen;
    float visibility = 1;
    float horizon = 0.86;
    float fov = 1.19;
    float aspect = screen.x / screen.y;
    if (masked > 0.5) {
        if (localUV < 0.5) {
            float2 d = pos.xy-center;
            uv = 0.5 + float2(dot(rotation,d), dot(float2(-rotation.y,rotation.x),d)) / max(displaySize,1);
        }
        if (any(uv < 0) || any(uv > 1)) discard;
        visibility = maskTex.SampleLevel(s0, uv, 0).r;
        if (visibility <= 0) discard;
        if (mCamera.y > 0) {
            horizon = mCamera.x;
            fov = mCamera.y;
            aspect = mCamera.z;
        }
        if (insideCloudDome(uv)) {
            float3 rd = meteorRay(uv);
            if (rd.y > 0.0002) visibility *= saturate(1-dot(skyStrata(rd),float4(1,1,1,1)));
        }
    } else if (mode == 2) {
        uv.y = 1-uv.y;
    } else if (mode == 4) {
        uv += float2(0.5,0.48) - origin;
    } else if (mode == 3) {
        uv.x += 0.5-origin.x;
    }
    float elevation = (horizon-uv.y)*fov;
    if (elevation <= 0 || visibility <= 0) discard;
    float yaw = (uv.x-0.5)*2*atan(tan(0.5*fov)*aspect);
    float pitch = tan(min(elevation,1.46));
    // 视线趋近磁天顶时，平行射线向消失点汇聚。
    float2 slope = float2(yaw*(1+0.24*pitch)-0.09*pitch, pitch);
    float3 sum = 0;
    [unroll] for(int i=0; i<3; ++i)
        sum += curtain(slope,seconds,i,2.0/screen.x);
    float3 emission = (1-exp2(-1.12*sum)) * (brightness * visibility);
    return float4(emission, 0);
}
