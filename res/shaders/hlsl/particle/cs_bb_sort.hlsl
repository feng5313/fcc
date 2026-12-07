// cs_bb_sort.glsl → HLSL (DX11 移植, 规范 docs/dx11-glsl2hlsl-spec.md)
// cs_bb_sort — billboard pass bitonic 排序 CS
// UAV 局部表(规范2B): u0=particles(GL binding=0), u1=bbIdx(GL binding=8),
//                     u2=emitters(GL binding=3)
cbuffer BbSortParams : register(b1)
{
    int uEmitterWindCount;
    int uCount;
    int uStage;
    int uPass;
    float uViewAngle; // 回退: 无归属粒子 (特写/benchmark)
    float3 _pad0;
}
// 等价 C++ struct (particle_dx11_bindings.h 收录):
// struct alignas(16) BbSortParams {
//     int emitterWindCount; int count; int stage; int pass; // 16B (r0)
//     float viewAngle; float pad[3];                        // 16B (r1)
// };
struct Particle { float4 posSize; float4 velLife; float4 rotation; float4 angVel; float4 typeColor; float4 extra; float4 extra2; float4 extra3; }; // extra2/extra3=扩展自定义状态槽(96B→128B)
RWStructuredBuffer<Particle> particles : register(u0);
// per-emitter 视角 — 结构与 uploadEmitterData EmitterGPUData 严格一致 (14×vec4)
struct EmitterGPU { float4 posShape, sizeDir, velParams, typeParams, lifeParams, emitParams, extraParams, dirCone, windEnv, lightParams, anisoParams, normalWind, emitShift, viewParams; };
RWStructuredBuffer<EmitterGPU> emitters : register(u2);   // EmitterSortBuffer(GL binding=3)
RWStructuredBuffer<uint> bbIdx : register(u1);   // BbDrawIndices(GL binding=8)

float bbDepth(uint ai) {
    float3 p = particles[ai].posSize.xyz;
    // 按粒子归属emitter的视角计算排序键 (调一个粒子视角不影响其它粒子排序)
    float t = uViewAngle;
    int emId = int(particles[ai].extra.y);
    if(emId >= 0 && emId < uEmitterWindCount)
        t = emitters[emId].viewParams.x;
    t = clamp(t, 0.0, 1.0);
    float pitchCam = (t < 0.5) ? lerp(1.10, 0.0, t*2.0) : lerp(0.0, -0.50, (t-0.5)*2.0);
    return -(p.y * sin(pitchCam) + p.z * cos(pitchCam));  // 负z2升序=z2降序=远→近
}

// (#3119) 单组链内全排序: uStage=-1(仅host保证uCount<=256且单组dispatch时使用)。
// bitonic (k,j)网络在组内shared memory推进 — 比较交换序列与逐pass dispatch版
// 逐元素相同(键=particles[]只读函数) → bbIdx[]输出位相同(构造性无损)。
groupshared uint gsIdx[256];
groupshared float gsQ[256];

[numthreads(256,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    uint i = DTid.x;
    if (uStage < 0) {
        uint n = uint(uCount);
        if (i < n) {
            uint a = bbIdx[i];
            gsIdx[i] = a;
            float ka = (a == 0xffffffffu) ? 1e30 : bbDepth(a);
            gsQ[i] = floor(ka / 16.0);
        }
        GroupMemoryBarrierWithGroupSync();
        for (uint k = 2; k <= n; k <<= 1) {
            for (uint j = k >> 1; j > 0; j >>= 1) {
                if (i < n) {
                    uint l = i ^ j;
                    if (l > i) {
                        bool ascending = (i & k) == 0u;
                        uint ai = gsIdx[i];
                        uint al = gsIdx[l];
                        float qa = gsQ[i];
                        float ql = gsQ[l];
                        bool bFirst = (qa != ql) ? (ql < qa) : (al < ai);
                        if (bFirst == ascending) {
                            gsIdx[i] = al; gsIdx[l] = ai;
                            gsQ[i] = ql;   gsQ[l] = qa;
                        }
                    }
                }
                GroupMemoryBarrierWithGroupSync();
            }
        }
        if (i < n) bbIdx[i] = gsIdx[i];
        return;
    }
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
    // z-fighting治理: ①深度键16px band量化 — 湍流z微漂使重叠billboard
    // (流光/闪电/烟花)层序高频切换闪烁, 量化后同band层序稳定、真实跨带仍正确;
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
