// cs_fill_sentinel.glsl → HLSL (DX11 移植, 规范 docs/dx11-glsl2hlsl-spec.md)
// cs_fill_sentinel — 排序范围哨兵填充 CS
// UAV 局部表(规范2B): u0=meshIdx(GL binding=6), u1=bbIdx(GL binding=8),
//                     u2=aliveCounter(GL binding=7),
//                     u3=hailIdx/u4=fishIdx/u5=flakeIdx(专属列表, 同帧无条件哨兵化)
//                     u6=typeIdx(#2597 B1: per-mesh-type四域并置单buffer,
//                       域序bird[0,N)/insect[N,2N)/paper[2N,3N)/smoke[3N,4N),
//                       域宽=uTypeDomStride — D3D11 CS 5_0 UAV上限8个, 与
//                       cs_compact共用并置设计)
// #2485: 四列表每帧无条件填 [本帧真实活数, padded) 哨兵 — draw实例数
// 与padded一致, 计数快照滞后帧不再截断活粒子(淡入淡出计数波动期
// 排序尾部粒子"消失一帧又出现"闪烁根治; 哨兵由VS剔除)。
// #2527: flakeIdx(雪flake billboard专属)第五列表同机制。
// #2597 B1: bird/insect/smoke(参与bitonic排序,padPow2)/paper(真深度
// pass顺序无关,padSlack)四域同机制。
cbuffer FillSentinelParams : register(b1)
{
    int uPadded;   // 2的幂排序范围
    int uMode;     // 0=meshIdx, 1=bbIdx, 2=hailIdx, 3=fishIdx, 4=flakeIdx,
                   // 5=bird域, 6=insect域, 7=paper域, 8=smoke域 (#2597 B1)
    int uTypeDomStride;   // typeIdx域宽(#2597 B1)
    int _pad0;
}
// 等价 C++ struct (particle_dx11_bindings.h 收录):
// struct alignas(16) FillSentinelParams {
//     int padded; int mode; int typeDomStride; int pad; // 16B
// };
RWStructuredBuffer<uint> meshIdx : register(u0);   // GL binding=6
RWStructuredBuffer<uint> bbIdx : register(u1);     // GL binding=8
RWStructuredBuffer<uint> hailIdx : register(u3);   // 冰雹专属(计数快照波动期截断同源)
RWStructuredBuffer<uint> fishIdx : register(u4);   // 鱼群专属(同上)
RWStructuredBuffer<uint> flakeIdx : register(u5);  // 雪flake专属(#2527, 同上)
RWStructuredBuffer<uint> typeIdx : register(u6);   // per-mesh-type四域并置(#2597 B1)
struct AliveCounter {   // GL binding=7 (声明全9成员; 布局见规范§3)
    uint meshAlive;   // [0] 合并mesh pass实例数
    uint bbAlive;     // [1] billboard pass实例数
    uint hailAlive;   // [2] 冰雹写深度pass实例数
    uint fishAlive;   // [3] 鱼群专属pass实例数
    uint flakeAlive;  // [4] 雪flake billboard pass实例数 (#2527)
    uint birdAlive;   // [5] 鸟类专批实例数 (#2597 B1)
    uint insectAlive; // [6] 昆虫专批实例数 (#2597 B1)
    uint paperAlive;  // [7] 纸片专批实例数 (#2597 B1)
    uint smokeAlive;  // [8] 烟雾专批实例数 (#2597 B1)
};
RWStructuredBuffer<AliveCounter> aliveCounter : register(u2);

[numthreads(256,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    uint i = DTid.x;
    if (i >= uint(uPadded)) return;
    if (uMode == 0) {
        if (i >= aliveCounter[0].meshAlive) meshIdx[i] = 0xffffffffu;
    } else if (uMode == 1) {
        if (i >= aliveCounter[0].bbAlive) bbIdx[i] = 0xffffffffu;
    } else if (uMode == 2) {
        if (i >= aliveCounter[0].hailAlive) hailIdx[i] = 0xffffffffu;
    } else if (uMode == 3) {
        if (i >= aliveCounter[0].fishAlive) fishIdx[i] = 0xffffffffu;
    } else if (uMode == 4) {
        if (i >= aliveCounter[0].flakeAlive) flakeIdx[i] = 0xffffffffu;
    } else if (uMode >= 5 && uMode <= 8) {
        // #2597 B1: 四域并置typeIdx — 域基址=(mode-5)*stride
        uint dom = uint(uMode - 5);
        uint cnt = (dom == 0u) ? aliveCounter[0].birdAlive
               : (dom == 1u) ? aliveCounter[0].insectAlive
               : (dom == 2u) ? aliveCounter[0].paperAlive
                             : aliveCounter[0].smokeAlive;
        if (i >= cnt) typeIdx[uint(uTypeDomStride) * dom + i] = 0xffffffffu;
    }
}
