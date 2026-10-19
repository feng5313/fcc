void renderLightning(inout float3 rgb, inout float alpha){
    // 分形闪电: 中点位移 (Midpoint Displacement) + 分支 — 参考 fl.html
    float2 p = vUV * 2.0 - 1.0;
    float va = uTypeVfx[9].x, vb = uTypeVfx[9].y, vc = uTypeVfx[9].z;
    int sv = clamp(vTexIdx - 92, 0, 9);
    float seedN = frac(vSeed * 0.013);
    float strokeId = (sv==8) ? floor(uTime * 5.0 + seedN * 3.0) : 0.0;
    float pathSeed = vSeed * 0.017 + strokeId * 19.7;
    float grow = clamp((1.0 - vLifeRatio) / 0.18, 0.0, 1.0);
    float flash = 0.72 + 0.28 * vBlink;
    float3 colCore = max(vColor.rgb, float3(0.05,0.05,0.05)); // 主颜色 = 中心热芯
    float3 colGlow = (length(uLtGlow) > 0.01) ? uLtGlow : float3(0.40, 0.58, 1.0); // 光晕颜色
    if(sv==5){ colCore=lerp(colCore, float3(0.92,0.78,1.0), 0.35); colGlow=lerp(colGlow, float3(0.55,0.25,0.95), 0.5); }
    else if(sv==6){ colCore=lerp(colCore, float3(0.75,1.0,0.95), 0.35); colGlow=lerp(colGlow, float3(0.15,0.85,0.75), 0.5); }
    if(sv==7){
        float r=length(p);
        float dens=exp(-r*r*9.0)*1.2+exp(-r*r*2.5)*0.22;
        dens*=(1.0-smoothstep(0.65,0.95,r))*flash;
        dens*=smoothstep(0.0,0.04,vLifeRatio)*lerp(1.0,0.1,pow(1.0-vLifeRatio,1.2));
        rgb=min(colCore * 1.15, float3(1.5,1.5,1.5));
        alpha=clamp(dens*0.75,0.0,0.95)*vColor.a; return;
    }
    if(sv==4){
        float densS=0.0;
        for(int k=0;k<5;k++){
            float fk=float(k);
            float hx=ltHash(pathSeed+fk*13.1);
            float2 aa=float2((hx-0.5)*1.4, 0.85-fk*0.28);
            float2 bb=aa+float2((ltHash(hx*5.0)-0.5)*0.55, -0.35-0.1*hx);
            densS+=exp(-sdSegment2(p,aa,bb)*sdSegment2(p,aa,bb)*80.0)*0.85;
        }
        densS*=flash*(1.0-smoothstep(0.85,1.0,max(abs(p.x),abs(p.y))));
        densS*=smoothstep(0.0,0.04,vLifeRatio)*lerp(1.0,0.1,pow(1.0-vLifeRatio,1.2));
        rgb=min(colGlow*0.70+colCore*0.45, float3(1.15,1.15,1.15));
        alpha=clamp(densS*0.68,0.0,0.92)*vColor.a; return;
    }

    float2 startPt = (sv==2) ? float2(-0.92, 0.0) : float2(0.0, 0.96);
    float2 endPt   = (sv==2) ? float2( 0.92, 0.0) : float2(0.0,-0.96);
    // fl.html 参数: A=粗细(1-10) B=抖动(10-300) C=分支(0-1) W=深度(1-8)
    // 主干固定 32 段(深度5)以保证 FS 可编译; UI 深度只放大抖动/分支数
    float lineW = clamp(va, 1.0, 10.0);
    float uiDepth = clamp(uTypeVfx[9].w, 1.0, 8.0);
    float displace0 = (clamp(vb, 10.0, 300.0) / 150.0) * 0.55 * ((sv==3) ? 0.35 : 1.0);
    displace0 *= lerp(0.55, 1.35, clamp((uiDepth - 1.0) / 7.0, 0.0, 1.0));
    float branchProb = clamp(vc, 0.0, 1.0);
    if(sv==1 || sv==9) branchProb = max(branchProb, min(branchProb + 0.25, 1.0));

    // ---- 主干: 中点位移 深度5 → 32 段 (常量循环, 禁动态大数组) ----
    const int N = 32;
    float2 pts[33];
    pts[0] = startPt; pts[N] = endPt;
    float disp = displace0;
    for(int level=0; level<5; level++){
        int step = N >> level;
        int halfStep = step >> 1;
        for(int i=0; i<N; i+=step){
            float2 a = pts[i], b = pts[i+step];
            float2 mid = 0.5 * (a + b);
            float2 d = b - a;
            float len = max(length(d), 1e-5);
            float2 nrm = float2(-d.y, d.x) / len;
            float h = ltHash(pathSeed + float(level) * 17.13 + float(i) * 3.71);
            pts[i+halfStep] = mid + nrm * ((h - 0.5) * 2.0 * disp);
        }
        disp *= 0.5;
    }

    float dRaw = 1e5;
    float dNorm = 1e5;
    int nShow = max((int)(grow * float(N) + 0.5), 1);
    float thickMul = lineW / 2.0;
    for(int i=0; i<N; i++){
        if(i >= nShow) break;
        float along = float(i) / float(N);
        float thick = lerp(0.028, 0.008, pow(along, 0.75)) * thickMul;
        float d = sdSegment2(p, pts[i], pts[i+1]);
        dRaw = min(dRaw, d);
        dNorm = smin2(dNorm, d / max(thick, 1e-4), 0.12);
    }

    // ---- 分支: 最多5条, 各 8 段 ----
    int nBranch = clamp((int)(branchProb * 6.0 + 0.5), 0, 5);
    const int BN = 8;
    for(int b=0; b<5; b++){
        if(b >= nBranch) break;
        float hb = ltHash(pathSeed + 71.0 + float(b) * 13.7);
        if(hb > branchProb) continue;
        int idx = 2 + (int)(ltHash(pathSeed + 5.0 + float(b) * 9.1) * 28.0);
        idx = clamp(idx, 1, N - 1);
        if(float(idx) > float(nShow)) continue;
        float2 bStart = pts[idx];
        float2 tang = normalize(pts[min(idx+1, N)] - pts[max(idx-1, 0)] + float2(1e-4,1e-4));
        float ang = (ltHash(pathSeed + 21.0 + float(b) * 7.3) - 0.5) * 1.55;
        float ca = cos(ang), sa = sin(ang);
        float2 bDir = float2(tang.x * ca - tang.y * sa, tang.x * sa + tang.y * ca);
        float trunkLen = length(endPt - startPt);
        float bLen = trunkLen * (0.28 + 0.42 * ltHash(pathSeed + 33.0 + float(b)));
        float2 bEnd = bStart + bDir * bLen;

        float2 bp[9];
        bp[0] = bStart; bp[BN] = bEnd;
        float bdisp = displace0 * 0.8;
        for(int level=0; level<3; level++){
            int step = BN >> level;
            int halfStep = step >> 1;
            for(int i=0; i<BN; i+=step){
                float2 a = bp[i], bb = bp[i+step];
                float2 mid = 0.5 * (a + bb);
                float2 d = bb - a;
                float len = max(length(d), 1e-5);
                float2 nrm = float2(-d.y, d.x) / len;
                float h = ltHash(pathSeed + 100.0 + float(b) * 20.0 + float(level) * 8.0 + float(i));
                bp[i+halfStep] = mid + nrm * ((h - 0.5) * 2.0 * bdisp);
            }
            bdisp *= 0.5;
        }
        float bGrow = clamp((grow * float(N) - float(idx)) / max(float(N) * 0.2, 1.0), 0.0, 1.0);
        int bShow = max((int)(bGrow * float(BN) + 0.5), 0);
        for(int i=0; i<BN; i++){
            if(i >= bShow) break;
            float along = float(i) / float(BN);
            float thick = lerp(0.016, 0.0025, pow(along, 0.65)) * thickMul * 0.65;
            float d = sdSegment2(p, bp[i], bp[i+1]);
            dRaw = min(dRaw, d);
            dNorm = smin2(dNorm, d / max(thick, 1e-4), 0.10);
        }
    }

    // 热芯宽度 = 3 像素 (直径); UV 半宽 = 1.5 / billboardPx
    float pxUV = 1.5 / max(vBillRs, 1.0);
    float hot = 1.0 - smoothstep(0.0, pxUV, dRaw);
    float core = exp(-dNorm * dNorm * 3.5) * 1.40;
    float glow = exp(-dNorm * 0.90) * 0.55;
    float dens = (core * 1.35 + glow) * flash;
    dens = max(dens, hot * 1.85);
    float edge = 1.0 - smoothstep(0.82, 0.995, max(abs(p.x), abs(p.y)));
    dens *= edge * edge;
    dens *= smoothstep(0.0, 0.03, vLifeRatio) * lerp(1.0, 0.12, pow(1.0 - vLifeRatio, 1.15));
    if(dens < 0.008){ alpha = 0.0; return; }
    // 芯=主颜色, 晕=光晕颜色 (禁 applyUserColor 把芯洗成白/把晕染成主色)
    float3 col = lerp(colGlow, colCore, clamp(core / (core + glow + 1e-4), 0.0, 1.0));
    col = lerp(col, colCore * 1.25, hot * 0.65);
    rgb = min(col * flash * (1.0 + 0.35 * hot), float3(1.55,1.55,1.55));
    alpha = clamp(dens * 0.96, 0.0, 1.0) * vColor.a;
}