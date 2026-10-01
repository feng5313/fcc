#version 430 core
layout(local_size_x=64) in;
// ============================================================================
// cs_lua_setstate.glsl — Lua活粒子属性批更新 CS (set_state RPC)
//
// 用途: 长寿粒子(如棋盘格)按tag原地改渲染/行为属性 — 材质variant/色相/
// 光照/图钉模式, 全程零kill零respawn(渲染层=数据的纯函数差分)。
//
// staging SSBO (binding=18): [0]=条目数(uint) [1..3]=pad, 每条目12f(3×vec4):
//   match = (type, tag, 0, 0)          — 精确匹配: typeColor.x==type &&
//                                          uint(extra3.x)==uint(tag)
//   attrs = (variant, hueEnc, light, pin) — 条目内偏移16B(f4..f7);
//                                          各字段-1=该项不改
//   attrs2 = (alpha, 0, 0, 0)          — 偏移32B(f8..f11); alpha写入
//                                          extra.x(渲染vColor.a, -1=不改)
//     variant: own-domain texIdx重算(base+clamp(0,count-1), 与spawn同源)
//     hueEnc : 昆虫式编码写入typeColor.z
//     light  : 写入typeColor.w
//     pin    : 0=非钉住 1/2=钉住(编码10/11) 3=休眠(编码12, 不占bio格)
//              映射与cs_lua_spawn一致(+9), -1=不改
//
// 全池扫描(每线程=粒子): 活粒子对条目线性匹配(条目典型≤200, 池扫描与
// cs_lua_clear同宽)。窄写命中的槽位字段; 帧内于Pass0b出生之后/物理之前
// 消费 — 同帧物理即可按新pin/bio语义运行。
// ============================================================================
struct Particle{vec4 posSize,velLife,rotation,angVel,typeColor,extra,extra2,extra3;};
layout(std430,binding=0) buffer ParticleBuffer{Particle particles[];};
struct LuaSetItem { vec4 match; vec4 attrs; vec4 attrs2; };
layout(std430,binding=18) buffer LuaSetBuffer {
    uint stCount; uint _stPad[3];
    LuaSetItem sitems[];
};
uniform int  uMaxParticles;        // 粒子池真实容量
uniform int  uTypeVariantCount[64];
uniform int  uTexBase[64];
void main(){
    uint idx = gl_GlobalInvocationID.x;
    if (idx >= uint(uMaxParticles)) return;
    if (stCount == 0u || stCount > 2048u) return;
    Particle p = particles[idx];
    if (p.velLife.w <= 0.0) return;           // 死粒子交由回收路径
    int ty = int(p.typeColor.x);
    if (ty < 0 || ty >= 64) return;
    uint tagU = uint(max(p.extra3.x, 0.0));
    int vc = max(uTypeVariantCount[ty], 1);
    bool hit = false;
    for (uint i = 0u; i < stCount; i++) {
        LuaSetItem it = sitems[i];
        if (int(it.match.x) != ty) continue;
        if (uint(max(it.match.y, 0.0)) != tagU) continue;
        hit = true;
        // 窄写: 只写显式请求的字段(-1哨兵跳过)
        if (it.attrs.x >= -0.5)
            p.typeColor.y = float(uTexBase[ty])
                          + float(clamp(int(it.attrs.x), 0, vc - 1));
        if (it.attrs.y >= -0.5) p.typeColor.z = it.attrs.y;
        if (it.attrs.z >= -0.5) p.typeColor.w = it.attrs.z;
        if (it.attrs.w >= -0.5) {
            float pin = it.attrs.w;
            p.extra3.y = (pin > 0.5) ? (pin + 9.0) : 0.0;  // 1/2/3→10/11/12
        }
        if (it.attrs2.x >= -0.5)
            p.extra.x = clamp(it.attrs2.x, 0.0, 1.0);      // 渲染alpha
    }
    if (hit) particles[idx] = p;
}
