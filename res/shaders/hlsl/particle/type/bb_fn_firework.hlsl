void renderFirework(inout float3 rgb, inout float alpha){
    // 原版: gl_FragColor = vColor * spark; Additive
    float4 tc = sampleAtlas(vUV);
    if(tc.a < 0.08){ alpha = 0.0; return; }
    float3 colUse = applyUserColor(vColor.rgb);
    float phase = vSplash;
    float inten = 1.5;
    if(phase < 0.5) inten = 1.25;
    else if(phase < 1.5) inten = 2.0;            // 头部
    else if(phase > 2.55) inten = 1.7;           // 末期 crackle (phase=2.6)
    else if(phase > 2.45) inten = 1.5;           // 盘龙定制 crackle (phase=2.5, 持续喷不末期)
    else inten = 1.9 * 0.66;                     // 普通拖尾亮度×0.66
    float boom = 1.0 + 0.35 * clamp(uTypeVfx[13].x, 0.0, 1.5);
    // (cond&&cond)?value:1.0 形态触发fxc优化器内部bug(argument pulled into
    // unrelated predicate), 改if/else等价形式 (GL: (phase>1.5&&phase<2.4)?...:1.0)
    float trailBoost;
    if(phase > 1.5 && phase < 2.4)
        trailBoost = 0.85 + 0.45 * clamp(uTypeVfx[13].y, 0.0, 1.5);
    else
        trailBoost = 1.0;
    rgb = colUse * inten * boom * trailBoost * max(tc.rgb, float3(0.55,0.55,0.55));
    alpha = tc.a * max(vColor.a, 0.85);
}