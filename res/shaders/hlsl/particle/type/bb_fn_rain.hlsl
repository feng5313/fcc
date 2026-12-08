void renderRain(inout float3 rgb, inout float alpha){
    float va = uTypeVfx[7].x, vb = uTypeVfx[7].y, vc = uTypeVfx[7].z;
    if(vSplash > 1.5){ renderRipple(rgb, alpha, va, vb, vc); return; }
    if(vSplash > 0.5){ renderSplash(rgb, alpha, va, vb, vc); return; }
    float2 p = vUV * 2.0 - 1.0;
    // 速度拉伸胶囊: 细长雨痕
    float stretch = 2.2 + 1.6 * va;
    float2 q = float2(p.x * stretch, p.y);
    // capsule along Y
    float halfLen = 0.70;
    float2 pa = float2(q.x, clamp(q.y, -halfLen, halfLen));
    float dCap = length(q - float2(0.0, pa.y)) - (0.16 + 0.06*va);
    float body = 1.0 - smoothstep(0.0, 0.10, dCap);
    // 头端水珠
    float head = 1.0 - smoothstep(0.0, 0.14, length(float2(p.x*stretch, p.y + halfLen*0.92)) - 0.13);
    // 尾迹
    float tail = exp(-max(0.0, -p.y)*2.5) * (1.0 - abs(p.x)*stretch*0.75);
    float dens = max(max(body, head*0.95), clamp(tail*0.6,0.0,1.0));
    // 高光条 (假折射)
    float hl = exp(-length(float2(p.x*stretch*1.8, (p.y+0.15)*0.7))*22.0);
    float rimF = clamp(1.0 - abs(dCap)*6.0, 0.0, 1.0);   // #3113 pow(x,2)→x*x
    float rim = rimF * rimF * body;
    float3 water = applyUserColor(float3(0.91,0.93,0.95));
    float3 col = water * dens;
    col += hl * float3(1.0,1.0,1.0) * 0.95;
    col += rim * water * 0.4;
    float a = dens * dens * vColor.a * smoothstep(0.0, 0.05, vLifeRatio);
    rgb = col;
    alpha = clamp(a, 0.0, 1.0);
}