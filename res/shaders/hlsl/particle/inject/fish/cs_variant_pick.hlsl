// ============================================================================
// cs_variant_pick.hlsl — @LUA_INJECT:cs_variant_pick 注入体片段 (HLSL)
// 本文件非独立编译单元: 由 extensions/fish/fish.lua 读取本文件 + bake
// 占位符后经 shader.set_inject(hook=cs_variant_pick, id=fish) 整行替换
// 宿主 res/shaders/hlsl/particle/cs_emit.hlsl 中的标记行
// `// @LUA_INJECT:cs_variant_pick` (对应GLSL版 inject/fish/cs_variant_pick.glsl)。
// 作用域(宿主CSMain局部, 随机变体else分支内): ptOrig(uint)/e(EmitterGPU)/
// pi(uint)/em(uint)/emMax(uint)/typeBase(float)/numVariants(float)/
// texIdx(float)/rnd()/particles(u0 RWStructuredBuffer<Particle>)/
// freeIndices(u1)/counters(u2, counters[0].freeCount/emitterAlive[em])/spanE(uint)。
// 占位符: __TT__=动态type id, __NV__=变体数, __CAPS__=各变体配额CSV —
// fish.lua bake() 替换。
// 语法验证: temp/hlslC_inj_variant_pick.hlsl harness (fxc cs_5_0 0错误)。
// ============================================================================
// === #1822 lua注入: 鱼缸 cs_variant_pick — 随机模式容量加权抽取
// (#8774v3风主"随机到群游鱼种时也要生成此鱼种的数量, 要设为其默认最大
//  粒子数") — cs_emit随机变体分支标记行处替换, CS每帧GPU执行 ===
// (#2020 模板外置: 源出 extensions/fish/fish.lua buildCSPick, fish.lua 读取
//  本文件 + bake 占位符后经 shader.set_inject(hook=cs_variant_pick,
//  id=fish) 提交)
// 旧版均匀随机+满员重采样 — 群种(霓虹24/孔雀16)被抽中概率仍=1/36, 观感
// "抽中群游种只出生一两条"。改按 wv=max(CAPS-occ,0) 加权直接抽取: 群种
// 剩余容量大→持续高概率中选→短时间成形整群(群种数量→其默认最大粒子数),
// 长期分布收敛到各物种配额比例; 全物种满员→归还槽位/配额中止出生。
// 上限表CAPS与register_variant count同源(eco.n)。锁定变体模式不经此注入
// (用户显式选择走粒数滑条)。无状态扫描=天然免疫killAll/重建后的计数漂移。
// 占位符: __TT__=动态type id, __NV__=变体数, __CAPS__=各变体配额CSV —
// fish.lua bake() 替换
if (ptOrig == __TT__u) {
    static const int CAPS[__NV__] = { __CAPS__ };
    int occ[__NV__];
    for (int q = 0; q < __NV__; q++) occ[q] = 0;
    // 发射器总量帽: 按extra.y==em统计同发射器活鱼总数, ≥emMax即拒生
    int totQ = 0;
    uint pLenQ, pStrQ; particles.GetDimensions(pLenQ, pStrQ);
    uint scanLim = min(spanE, pLenQ);
    for (uint q = 0u; q < scanLim; q++) {
        if (particles[q].velLife.w <= 0.0) continue;
        if ((uint)particles[q].typeColor.x != ptOrig) continue;
        float eyT = particles[q].extra.y;
        if (abs(eyT - (float)em) < 0.5) totQ++;
        int vi = (int)particles[q].typeColor.y - (int)typeBase;
        if (vi >= 0 && vi < __NV__) occ[vi]++;
    }
    if (emMax > 0u && totQ >= (int)emMax) {
        uint fcpT; InterlockedAdd(counters[0].freeCount, 1u, fcpT);
        freeIndices[fcpT] = pi;
        if (emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
        return;
    }
    float wsum = 0.0; float wv[__NV__];
    for (int q = 0; q < __NV__; q++) {
        float rq = (float)(CAPS[q] - occ[q]);
        wv[q] = max(rq, 0.0); wsum += wv[q];
    }
    if (wsum > 0.5) {
        float pk = rnd() * wsum;
        for (int q = 0; q < __NV__; q++) {
            pk -= wv[q];
            if (pk <= 0.0) { texIdx = e.typeParams.y + (float)q; break; }
        }
    } else {
        uint fcp; InterlockedAdd(counters[0].freeCount, 1u, fcp);
        freeIndices[fcp] = pi;
        if (emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
        return;
    }
}
