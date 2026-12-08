void renderSplash(inout float3 rgb, inout float alpha, float va, float vb, float vc){
    float2 p = vUV * 2.0 - 1.0;
    float t = clamp(1.0 - vLifeRatio, 0.0, 1.0);
    float fade = (1.0 - t); fade *= fade;
    float crownR = 0.12 + t * (0.42 + 0.28 * vc);
    float rad = length(p);
    float crown = exp(-pow(abs(rad - crownR) * (18.0 + 14.0 * va), 1.6)) * fade;
    float crownLift = exp(-abs(p.y - crownR * 0.35) * 6.0) * crown;
    float foam = 0.0;
    float ang = atan2(p.y, p.x);
    float spokes = 0.0;
    float tipHi = 0.0;
    for(int s=0;s<14;s++){
        float sa = float(s)*0.4488 + vSeed*0.11;
        float dAng = abs(atan2(sin(ang-sa), cos(ang-sa)));
        float dropR = 0.18 + t*(0.62+0.28*vb) * (0.5+0.5*frac(vSeed*0.07+float(s)*0.17));
        float bead = exp(-dAng*dAng*(90.0+40.0*vb)) * exp(-abs(rad-dropR)*26.0);
        float elev = exp(-max(0.0, -(p.y - dropR*0.2))*5.0);
        spokes += bead * (0.55 + 0.45 * elev);
        tipHi += pow(bead, 3.5) * elev;
        float fr = frac(sin((vSeed+float(s)*19.1)*0.013)*43758.5);
        float2 fp = float2(cos(sa),sin(sa)) * (crownR*(0.7+0.3*fr));
        foam += exp(-dot(p-fp,p-fp)*180.0) * fade * vb;
    }
    spokes *= fade * (0.7 + 1.1 * vb);
    float centerHole = smoothstep(0.08, 0.22 + 0.1*vc, rad);
    float aAcc = clamp((crown*1.4 + crownLift + spokes*1.9 + foam*0.8) * centerHole, 0.0, 1.0);
    float aniso = pow(clamp(1.0 - abs(p.y)*0.55, 0.0, 1.0), 3.5);
    float rimE = abs(rad - crownR) * 22.0;   // #3113 pow(x,2)→x*x
    float rimEdge = exp(-rimE * rimE) * fade;
    // billboard 兜底: 深色玻璃体 + 极稀刀口 (禁止 tipHi 刷白面片)
    float spec = (pow(tipHi, 4.5)*0.55 + pow(rimEdge, 5.0)*aniso*0.8);
    float3 body = float3(0.05,0.12,0.20)*(0.55+0.45*aniso);
    float bodyA = clamp(aAcc*0.28, 0.0, 0.42) * vColor.a * smoothstep(0.0, 0.05, vLifeRatio);
    float specA = clamp(spec, 0.0, 0.28) * vColor.a;
    float outA = clamp(bodyA + specA, 0.0, 0.55);
    rgb = body*bodyA + float3(0.9,0.95,1.0)*specA;
    alpha = outA;
}