#version 430 core
layout(local_size_x=64) in;
// ============================================================================
// cs_lua_clear.glsl — Lua快照清场 CS (snapshot_batch的clear阶段)
//
// uniform uClearType匹配的活粒子 → 窄写死态(velLife.w=0) + orphan标记
// (rotation.z=initLife保持>0) → 同帧后续physics的b1_recycle统一回收
// (bio槽释放/emitter配额归还/freeList入栈全套, 与自然死亡同路径)。
// 本帧紧随的lua_spawn CS可直接复用刚清的死槽(弹槽8试协议验证
// velLife.w<=0即用), 同帧"清+写"原子完成 = 渲染层数据纯函数快照,
// 零残留零闪烁(snapshot_batch与staging中旧快照项互斥, 见引擎侧)。
// ============================================================================
struct Particle{vec4 posSize,velLife,rotation,angVel,typeColor,extra,extra2,extra3;};
layout(std430,binding=0) buffer ParticleBuffer{Particle particles[];};

uniform int uMaxParticles;   // 粒子池真实容量
uniform int uClearType;      // 待清类型id

void main(){
    uint idx = gl_GlobalInvocationID.x;
    if (idx >= uint(uMaxParticles)) return;
    Particle p = particles[idx];
    if (p.velLife.w <= 0.0) return;          // 已死: 交由回收路径
    if (int(p.typeColor.x) != uClearType) return;
    // orphan标记: initLife(rotation.z)活粒子恒>0, 保持原值即可被
    // b1_recycle识别; 死态窄写最后(先标记后死=回收只看死粒子, 顺序无关)
    if (p.rotation.z <= 0.0) particles[idx].rotation.z = 1.0;
    particles[idx].velLife.w = 0.0;
}
