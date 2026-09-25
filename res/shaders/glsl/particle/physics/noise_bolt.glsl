// ============================================================================
// [cs_physics·noise_bolt.glsl] 3D噪声公共库展开(perlin3D/fbm3) + 闪电路径点boltPathPoint
// 管线位置: 翻译单元声明区 | 源: 原cs_physics.glsl L637-L676 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================

// 3D噪声公共库: hash33/perlin3D/fbm3 (#1797 与vs/fs粒子shader同源统一)
#include "glsl/common/noise.glsl"
// 闪电路径点: t∈[0,1] 沿电弧延伸; 随 time 抖动 (CS 链式粒子)
vec3 boltPathPoint(vec3 root, float t, float seed, float time, int sv, float jag, float lenPx){
    vec3 p;
    if(sv==2){
        // 云间横闪
        p = root + vec3(mix(-lenPx, lenPx, t),
                        (fract(seed*0.13)-0.5)*40.0 + sin(t*6.0+time*8.0)*18.0*jag,
                        (fract(seed*0.27)-0.5)*50.0);
    } else if(sv==4){
        // 面闪: 扇形网格
        float row = floor(t*6.0);
        float col = fract(t*6.0);
        p = root + vec3((col-0.5)*lenPx*1.35,
                        (0.55-row/6.0)*lenPx*0.95,
                        sin(time*6.0+col*5.0+row)*28.0*jag);
    } else if(sv==7){
        // 球闪: 螺旋绕核
        float ang = t*12.566 + time*4.5 + seed*0.01;
        float rr = lenPx*0.18*(0.35+0.65*sin(t*3.14159));
        p = root + vec3(cos(ang)*rr, (t-0.5)*lenPx*0.55, sin(ang)*rr);
    } else {
        // 云地类: 顶→底延伸
        float drop = lenPx * (0.85 + 0.35*float(sv==1||sv==9));
        p = root + vec3((fract(seed*0.07)-0.5)*lenPx*0.12*jag,
                        mix(drop*0.15, -drop, t),
                        (fract(seed*0.19)-0.5)*lenPx*0.10*jag);
    }
    float w1 = sin(t*14.0 + time*28.0 + seed)*jag*lenPx*0.08;
    float w2 = cos(t*11.0 - time*22.0 + seed*1.7)*jag*lenPx*0.06;
    float w3 = sin(t*17.0 + time*31.0 + seed*0.5)*jag*lenPx*0.07;
    if(sv==2) p += vec3(0.0, w1, w2);
    else if(sv==4) p += vec3(w1*0.4, w2*0.3, w3);
    else if(sv==7) p += vec3(w1*0.3, w2*0.2, w3*0.3);
    else p += vec3(w1, w2*0.25, w3);
    return p;
}

