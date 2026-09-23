#version 430 core
layout(local_size_x = 256) in;
struct Particle { vec4 posSize; vec4 velLife; vec4 rotation; vec4 angVel; vec4 typeColor; vec4 extra; vec4 extra2; vec4 extra3; }; // #1940: extra2/extra3=扩展自定义状态槽(96B→128B)
layout(std430, binding=0) buffer ParticleBuffer { Particle particles[]; };
// #1699R6: per-emitter 视角 — 结构与 uploadEmitterData EmitterGPUData 严格一致 (14×vec4)
struct EmitterGPU { vec4 posShape, sizeDir, velParams, typeParams, lifeParams, emitParams, extraParams, dirCone, windEnv, lightParams, anisoParams, normalWind, emitShift, viewParams; };
layout(std430, binding=3) buffer EmitterSortBuffer { EmitterGPU emitters[]; };
uniform int uEmitterWindCount;
layout(std430, binding=8) buffer BbDrawIndices { uint bbIdx[]; };
uniform int uCount;
uniform int uStage;
uniform int uPass;
uniform float uViewAngle; // 回退: 无归属粒子 (特写/benchmark)
float bbDepth(uint ai) {
    vec3 p = particles[ai].posSize.xyz;
    // #1699R6: 按粒子归属emitter的视角计算排序键 (调一个粒子视角不影响其它粒子排序)
    float t = uViewAngle;
    int emId = int(particles[ai].extra.y);
    if(emId >= 0 && emId < uEmitterWindCount)
        t = emitters[emId].viewParams.x;
    t = clamp(t, 0.0, 1.0);
    float pitchCam = (t < 0.5) ? mix(1.10, 0.0, t*2.0) : mix(0.0, -0.50, (t-0.5)*2.0);
    return -(p.y * sin(pitchCam) + p.z * cos(pitchCam));  // 负z2升序=z2降序=远→近
}
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= uint(uCount)) return;
    uint k = uint(uStage);
    uint j = uint(uPass);
    uint l = i ^ j;
    if (l <= i) return;
    bool ascending = (i & k) == 0u;
    uint ai = bbIdx[i];
    uint al = bbIdx[l];
    float ka = (ai == 0xffffffffu) ? 1e30 : bbDepth(ai);
    float kl = (al == 0xffffffffu) ? 1e30 : bbDepth(al);
    // #1837 z-fighting全局根治: ①深度键16px band量化 — 湍流z微漂使重叠billboard
    // (火星/闪电/烟花)层序高频切换闪烁, 量化后同band层序稳定、真实跨带仍正确;
    // ②同band按槽位id决胜(全序) → bitonic输出确定, 帧间层序恒定。
    const float BAND = 16.0;
    float qa = floor(ka / BAND);
    float ql = floor(kl / BAND);
    bool bFirst = (qa != ql) ? (ql < qa) : (al < ai);
    if (bFirst == ascending) {
        bbIdx[i] = al;
        bbIdx[l] = ai;
    }
}
