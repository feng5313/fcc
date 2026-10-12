// cs_fill_sentinel.glsl → HLSL (DX11 移植, 规范 docs/dx11-glsl2hlsl-spec.md)
// cs_fill_sentinel — 排序范围哨兵填充 CS
// UAV 局部表(规范2B): u0=meshIdx(GL binding=6), u1=bbIdx(GL binding=8),
//                     u2=aliveCounter(GL binding=7)
cbuffer FillSentinelParams : register(b1)
{
    int uPadded;   // 2的幂排序范围
    int uMode;     // 0=填meshIdx, 1=填bbIdx
    int2 _pad0;
}
// 等价 C++ struct (particle_dx11_bindings.h 收录):
// struct alignas(16) FillSentinelParams {
//     int padded; int mode; int pad[2];                  // 16B
// };
RWStructuredBuffer<uint> meshIdx : register(u0);   // GL binding=6
RWStructuredBuffer<uint> bbIdx : register(u1);     // GL binding=8
struct AliveCounter {   // GL binding=7 (cs_fill_sentinel仅声明3成员; 第4分量见规范§3)
    uint meshAlive;   // [0] 合并mesh pass实例数
    uint bbAlive;     // [1] billboard pass实例数
    uint hailAlive;   // [2] 冰雹写深度pass实例数
    uint fishAlive;   // [3] 鱼群专属pass实例数
};
RWStructuredBuffer<AliveCounter> aliveCounter : register(u2);

[numthreads(256,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    uint i = DTid.x;
    if (i >= uint(uPadded)) return;
    if (uMode == 0) {
        if (i >= aliveCounter[0].meshAlive) meshIdx[i] = 0xffffffffu;
    } else {
        if (i >= aliveCounter[0].bbAlive) bbIdx[i] = 0xffffffffu;
    }
}
