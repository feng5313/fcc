// ============================================================================
// hlsl/particle/type/vs_morph.hlsl — 通用GPU morph target模块 (#2605)
// 行业标准blend shape: base mesh + per-variant morph target(Δpos/Δnor增量流),
// 连续权重GPU混合: pos+=w·Δpos, nor=normalize(nor+w·Δnor) — 平滑形变+法线
// 渐变。纯GPU: 帧零CPU参与; 未声明类型=1次Load+分支零开销。
//
// 数据(t20/t21, CPU setMorphData上传, 双系统同源):
//   t20 morphVB   float4流, 每morph顶点2×float4 [Δpos.xyz,_][Δnor.xyz,_]
//   t21 morphInfo int4[128] — 交错布局: [t*2]=A行(声明) [t*2+1]=B行(偏移)
//                A: (vbBase顶点|-1未声明, 变体位图低16位, target数, wMin千分位)
//                B: (off0, off1, off2, off3) 各target域顶点偏移
//   target顺序=位图变体升序; 变体v的target序=countbits(mask&((1<<v)-1))
//
// 权重源: 归属emitter vfxB(velParams.y)经 [wMin/1000,1]→[0,1] 线性映射
// (器物场景wMin=800: 破损滑条>0.8开始变瘪)。
// 调用点: vs_particle_mesh mesh顶点/蒙皮读出后、一切家族形变旋转前
// (模型本体级形变; flakeBB billboard无morph)。
// ============================================================================
void meshMorphApply(inout float3 pos, inout float3 nor, inout float3 norTrue,
                    uint typeRaw, int texBaseRaw, float texIdx,
                    int vertIdx, int emId) {
    int tSel = min(typeRaw, 63u);
    int4 mA = morphInfo[tSel * 2];               // A行(声明)
    if (mA.x < 0 || mA.y <= 0) return;           // 未声明/空
    int varIdx = (int)texIdx - texBaseRaw;
    if (varIdx < 0 || varIdx >= 16) return;
    if (((uint)mA.y & (1u << varIdx)) == 0u) return;   // 本变体无target
    if (emId < 0 || emId >= uEmitterWindCount) return;
    // 权重: emitter vfxB → [wMin,1]→[0,1]
    float vbW = emitters[emId].velParams.y;
    float wMin = (float)mA.w * 0.001;
    float w = saturate((vbW - wMin) / max(1.0 - wMin, 0.001));
    if (w <= 0.002) return;
    // target域偏移(位图popcnt定位, 最多4 target)
    int tOrd = countbits((uint)mA.y & ((1u << varIdx) - 1u));
    int4 mB = morphInfo[tSel * 2 + 1];           // B行(偏移)
    int tOff = (tOrd == 0) ? mB.x : (tOrd == 1) ? mB.y
              : (tOrd == 2) ? mB.z : mB.w;
    int addr = (mA.x + tOff + vertIdx) * 2;
    float4 dP = morphVB[addr];
    float4 dN = morphVB[addr + 1];
    pos += dP.xyz * w;
    nor = normalize(nor + dN.xyz * w);
    norTrue = normalize(norTrue + dN.xyz * w);
}
