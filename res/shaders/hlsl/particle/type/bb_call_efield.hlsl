// (#2919) 流光·电场(sv7, texIdx=TEX_SPARK_BASE+7=49) 调用片段 —
// 粒子本体(超导体)不显示, quad=影响范围, 只画空气电离放电辉光。
if(vType==4u && vTexIdx == 49){
    float3 rgb = float3(0.0, 0.0, 0.0); float a = 0.0;
    renderFieldIonization(rgb, a);
    if(a * atmosW < 0.002) discard;
    // additive(SRC_ALPHA,ONE): 直通色×形状alpha (自发光体不吃昼夜/天气光照)
    fragSet(float4(rgb * atmosW, a * atmosW));
    return;
}
