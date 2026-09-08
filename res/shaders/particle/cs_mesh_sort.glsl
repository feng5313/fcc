#version 430 core
layout(local_size_x = 256) in;
struct Particle { vec4 posSize; vec4 velLife; vec4 rotation; vec4 angVel; vec4 typeColor; vec4 extra; };
layout(std430, binding=0) readonly buffer ParticleBuffer { Particle particles[]; };
layout(std430, binding=6) buffer MeshDrawIndices { uint meshIdx[]; };
uniform int uCount;      // 排序范围 (2的幂, 含哨兵)
uniform int uStage;      // bitonic 阶段 k (外层)
uniform int uPass;       // bitonic 子步 j (内层)
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= uint(uCount)) return;
    uint k = uint(uStage);
    uint j = uint(uPass);
    uint l = i ^ j;
    if (l <= i) return;
    bool ascending = (i & k) == 0u;
    uint ai = meshIdx[i];
    uint al = meshIdx[l];
    // #1618: t11云雾键=-z-1e6 恒小于其他类型 → 云雾沉到列表最前(最先绘制,在最底层)
    float ka = (ai == 0xffffffffu) ? 1e30
             : -particles[ai].posSize.z - ((uint(particles[ai].typeColor.x)==11u) ? 1e6 : 0.0);
    float kl = (al == 0xffffffffu) ? 1e30
             : -particles[al].posSize.z - ((uint(particles[al].typeColor.x)==11u) ? 1e6 : 0.0);
    // #1837 z-fighting全局根治 — 两层机制:
    // ① band量化: 排序键按16px深度带粗化(floor(k/BAND)) — 物理湍流使粒子z
    //   持续微漂(随机游走), 旧连续键下两片重叠叶子的相对z每帧随机交叉→层序
    //   高频切换=疯狂闪烁。量化后: 深度差<16px的粒子(≈屏幕重叠粒子)锁定同一
    //   band→层序稳定; 真实分离(跨带)仍按深度序正确遮挡。band边界穿越是低频
    //   事件(需漂移16px), 观感=自然遮挡变化而非抖动。
    // ② id决胜: 同band内按槽位id(活粒子帧间恒定)决胜 → (band,id)构成全序 →
    //   bitonic排序输出与compact顺序无关的唯一确定结果 → 同band粒子帧间层序
    //   恒定, 闪烁根除。哨兵(key=1e30)量化后仍沉尾。
    const float BAND = 16.0;
    float qa = floor(ka / BAND);
    float ql = floor(kl / BAND);
    bool bFirst = (qa != ql) ? (ql < qa) : (al < ai);
    if (bFirst == ascending) {
        meshIdx[i] = al;
        meshIdx[l] = ai;
    }
}
