void renderRipple(inout float3 rgb, inout float alpha, float va, float vb, float vc){
    float2 p = vUV * 2.0 - 1.0;
    float t = clamp(1.0 - vLifeRatio, 0.0, 1.0);
    float fade = (1.0 - t);
    fade = fade * fade * (3.0 - 2.0 * fade);
    float rad = length(p);
    float aAcc = 0.0;
    float crest = 0.0;
    int rings = 2 + (int)clamp(va * 2.5, 0.0, 3.0);
    for(int k=0;k<5;k++){
        if(k >= rings) break;
        float kk = float(k);
        float ringR = 0.08 + t * (0.48 + 0.38*vc + kk*0.13);
        float ring = abs(rad - ringR);
        float sharp = 110.0 + 90.0 * vb - kk*16.0;
        float w = exp(-ring*ring*sharp) * fade * (1.0 - kk*0.18);
        float wIn = 1.0 - clamp(ring*8.0,0.0,1.0);   // #3113 pow(x,2)→x*x
        w *= 0.75 + 0.45 * wIn * wIn;
        aAcc += w;
        crest += exp(-ring*ring*sharp*2.4) * fade * (1.0 - kk*0.18);
    }
    float hollow = smoothstep(0.04, 0.18 + 0.1*t, rad);
    aAcc *= hollow;
    crest *= hollow;
    float aniso = pow(clamp(1.0 - abs(p.y)*0.4, 0.0, 1.0), 3.5);
    float spec = pow(clamp(crest, 0.0, 1.0), 10.0) * aniso * 1.2;
    float3 body = float3(0.05,0.12,0.20)*(0.5+0.5*aniso);
    float bodyA = clamp(aAcc*0.26, 0.0, 0.40) * vColor.a * smoothstep(0.0, 0.04, vLifeRatio);
    float specA = clamp(spec, 0.0, 0.28) * vColor.a;
    float outA = clamp(bodyA + specA, 0.0, 0.55);
    rgb = body*bodyA + float3(0.9,0.95,1.0)*specA;
    alpha = outA;
}