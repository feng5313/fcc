if(vType==13u){
    float3 rgb=float3(0,0,0); float a=0.0; renderFirework(rgb, a);
    // (a*=atmosW顺序突变+discard+fragSet的SSA形态触发fxc优化器内部bug
    //  "argument pulled into unrelated predicate"; 改直接乘, 数学等价:
    //  a=tc.a*max(vColor.a,0.85)≥0, atmosW∈[0,1] → a*atmosW与改后a同值)
    if(a * atmosW < 0.004) discard;
    fragSet(float4(rgb * atmosW, a * atmosW)); // additive SRC_ALPHA,ONE
    return;
}
