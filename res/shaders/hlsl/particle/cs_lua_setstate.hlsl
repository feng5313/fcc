// cs_lua_setstate.glsl → HLSL (DX11 移植, 规范 docs/dx11-glsl2hlsl-spec.md)
// ============================================================================
// cs_lua_setstate — Lua活粒子属性批更新 CS (set_state RPC)
//
// 用途: 长寿粒子(如棋盘格)按tag原地改渲染/行为属性 — 材质variant/色相/
// 光照/图钉模式, 全程零kill零respawn(渲染层=数据的纯函数差分)。
//
// staging (GL binding=18, 本shader绑u1): [0]=条目数(uint) [1..3]=pad,
// 每条目12f(3×vec4):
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
// HLSL访问: 统一float4视图(stride=16B): 元素0.x=条目数(位模式),
//   条目i = 元素[3i+1](match) [3i+2](attrs) [3i+3](attrs2)。
//
// 全池扫描(每线程=粒子): 活粒子对条目线性匹配(条目典型≤200, 池扫描与
// cs_lua_clear同宽)。窄写命中的槽位字段; 帧内于Pass0b出生之后/物理之前
// 消费 — 同帧物理即可按新pin/bio语义运行。
// ============================================================================
// UAV 局部表(规范2B): u0=particles(GL binding=0), u1=luaSetState(GL binding=18)
cbuffer LuaSetStateParams : register(b1)
{
    int uMaxParticles;        // 粒子池真实容量
    int3 _pad0;
    // GLSL int uTypeVariantCount[64] → int4[16]打包(规范2C: int数组4个/reg)
    int4 uTypeVariantCount[16];
    int4 uTexBase[16];
}
// 等价 C++ struct (particle_dx11_bindings.h 收录):
// struct alignas(16) LuaSetStateParams {
//     int maxParticles; uint32_t pad[3];                 // 16B
//     int32_t typeVariantCount[64];                      // 256B (4个/reg)
//     int32_t texBase[64];                               // 256B (4个/reg)
// };
// 粒子核心结构单一真源(#3113): 布局探针+CPU侧static_assert双侧锁定
#include "hlsl/particle/common/decl_structs.hlsl"
RWStructuredBuffer<Particle> particles : register(u0);
struct LuaSetItem { float4 match; float4 attrs; float4 attrs2; };
RWStructuredBuffer<float4> luaSetState : register(u1);   // 头16B+条目48B, 见上访问式

[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    uint idx = DTid.x;
    if (idx >= uint(uMaxParticles)) return;
    uint stCount = asuint(luaSetState[0].x);
    if (stCount == 0u || stCount > 2048u) return;
    Particle p = particles[idx];
    if (p.velLife.w <= 0.0) return;           // 死粒子交由回收路径
    int ty = int(p.typeColor.x);
    if (ty < 0 || ty >= 64) return;
    uint tagU = uint(max(p.extra3.x, 0.0));
    int vc = max(uTypeVariantCount[ty >> 2][ty & 3], 1);
    bool hit = false;
    for (uint i = 0u; i < stCount; i++) {
        LuaSetItem it;
        it.match  = luaSetState[3 * i + 1];
        it.attrs  = luaSetState[3 * i + 2];
        it.attrs2 = luaSetState[3 * i + 3];
        if (int(it.match.x) != ty) continue;
        if (uint(max(it.match.y, 0.0)) != tagU) continue;
        hit = true;
        // 窄写: 只写显式请求的字段(-1哨兵跳过)
        if (it.attrs.x >= -0.5)
            p.typeColor.y = float(uTexBase[ty >> 2][ty & 3])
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
