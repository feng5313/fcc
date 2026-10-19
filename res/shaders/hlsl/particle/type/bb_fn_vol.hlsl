void volumetricRaymarch(inout float3 rgb, inout float alpha){
    float2 p = vUV * 2.0 - 1.0;
    if(vFlipScale<0.0) p.x = -p.x;
    if(vType==10u){ renderFire(rgb, alpha); return; }

    // 蒸汽体积域 (type12烟雾不走billboard, 无需分支)
    float3 scale = (vType==10u) ? float3(1.55, 0.78, 1.55) :
                 float3(1.05, 0.85, 1.05);
    if(vType==10u){
        int fsv=clamp(vTexIdx-102,0,9);
        if(fsv==1||fsv==8) scale=float3(2.10,0.70,2.10);
        else if(fsv==0||fsv==3) scale=float3(1.35,0.82,1.35);
        else if(fsv==9||fsv==7) scale=float3(1.20,0.90,1.20);
    }
    float2 pe = p * scale.xy;
    float rr = length(pe);
    // 火: 软边界, 绝不硬 return 出椭圆剪影
    float edgeCut = (vType==10u) ? 1.05 : 1.08;
    if(vType!=10u && rr > edgeCut){ alpha=0.0; return; }
    float zHalf = (vType==10u)
        ? lerp(0.55, 1.0, 1.0 - smoothstep(0.15, 1.0, rr)) * 0.95
        : sqrt(max(0.0, 1.0 - min(rr*rr/(edgeCut*edgeCut), 1.0)));
    float3 seedOff = float3(frac(vSeed*0.013)*50.0, frac(vSeed*0.029)*50.0, frac(vSeed*0.071)*50.0);
    float lifeFade = smoothstep(0.0,0.07,vLifeRatio)*smoothstep(0.0,0.18,1.0-vLifeRatio*0.08);
    if(vType==11u||vType==12u){
        // 寿命前25%淡入 / 后25%淡出 (线性; 与 mesh FS 一致)
        float ageN=clamp(1.0-vLifeRatio,0.0,1.0);
        lifeFade=clamp(ageN/0.25,0.0,1.0)*clamp(vLifeRatio/0.25,0.0,1.0);
    }

    const int STEPS = 16;
    const int LSTEPS = 4;
    float stepLen = (2.0 * zHalf) / float(STEPS);
    float3 pos = float3(pe, zHalf);
    float3 accum = float3(0.0,0.0,0.0);
    float transm = 1.0;
    float tAnim = uTime;
    float3 Ldir = normalize(float3(0.35, 0.85, 0.4));
    float lStep = 0.11;

    for(int i=0;i<STEPS;i++){
        if(transm < 0.008) break;
        float shell = 1.0 - length(float3(pos.x*scale.x, pos.y*scale.y, pos.z*scale.z));
        shell = clamp(shell, 0.0, 1.0);
        shell = shell*shell*(3.0-2.0*shell);
        // 火: 不靠椭球 shell 剪影(会成实心椭圆球); 烟/汽仍用 shell
        if(vType!=10u && shell < 0.001){ pos.z -= stepLen; continue; }

        float dens = 0.0;
        float3 emit = float3(0.0,0.0,0.0);
        float absorb = 0.0;
        float3 albedo = float3(1.0,1.0,1.0);

        if(vType==10u){
            // 泪滴火舌: 底宽顶尖 + 强噪声镂空 (禁实心椭圆/平头棍)
            int sv = clamp(vTexIdx-102, 0, 9);
            float fInt = 0.7 + 1.15 * uTypeVfx[10].x;
            float fTurb = 0.5 + 1.5 * uTypeVfx[10].y;
            float fHeat = 0.6 + 1.0 * uTypeVfx[10].z;
            float fat=1.0, tip=0.10, warp=0.14;
            if(sv==0){ fat=1.25; tip=0.12; warp=0.16; }
            else if(sv==1){ fat=0.55; tip=0.06; warp=0.08; }
            else if(sv==2){ fat=0.90; tip=0.10; warp=0.12; }
            else if(sv==3){ fat=1.45; tip=0.14; warp=0.18; }
            else if(sv==4){ fat=0.70; tip=0.08; warp=0.10; }
            else if(sv==5){ fat=0.85; tip=0.10; warp=0.15; }
            else if(sv==6){ fat=0.75; tip=0.09; warp=0.08; }
            else if(sv==7){ fat=1.15; tip=0.18; warp=0.16; }
            else if(sv==8){ fat=0.40; tip=0.05; warp=0.06; }
            else { fat=1.55; tip=0.16; warp=0.14; }
            float yN = clamp((pos.y+1.0)*0.5, 0.0, 1.0);
            // 底宽→顶尖 (火焰轮廓), 非上下等宽椭圆
            float rad = lerp(0.62*fat, tip, pow(yN, 0.55));
            float3 np = float3(pos.x/fat*2.1, pos.y*1.55 - tAnim*(2.2+0.8*fTurb), pos.z/fat*2.1) + seedOff*0.05;
            np = domainWarp(np, warp*fTurb);
            float n = fbm3Rot(np)*0.5+0.5;
            float n2 = perlin3D(np*2.6)*0.5+0.5;
            float rXZ = length(float2(pos.x/fat, pos.z/fat));
            float axis = exp(-(rXZ*rXZ)/(max(rad*rad,1e-4)*1.15));
            float edge = 1.0 - smoothstep(rad*0.35, rad*1.05, rXZ);
            float env = axis * edge;
            // 底部柔入 / 顶部尖灭 — 禁止上下平直硬切
            env *= smoothstep(-1.05, -0.55, pos.y) * smoothstep(1.05, 0.15, pos.y);
            // 气态: 强镂空, 保留连通火核
            float gas = lerp(0.05, 1.2, pow(smoothstep(0.22,0.72,n), 1.35)) * lerp(0.45,1.2,n2);
            dens = env * gas;
            // UV 软灭: 远早于面片边界归零
            float uvR = length(float2(p.x*1.35, p.y*0.95));
            dens *= pow(1.0 - smoothstep(0.25, 0.82, uvR), 1.6);
            dens = max(dens, 0.0);
            if(sv==7) dens *= lerp(0.15, 1.0, smoothstep(0.35, 0.75, n2));
            float temp = clamp((0.12+dens*0.85)*(0.55+0.55*(-pos.y+0.15)+0.35*axis)*fHeat, 0.0, 0.90);
            float3 bb = blackbodyApprox(temp);
            if(sv==4) bb=lerp(float3(0.05,0.18,0.85),float3(0.55,0.85,1.0),temp);
            else if(sv==5) bb=lerp(float3(0.04,0.30,0.06),float3(0.40,0.95,0.30),temp);
            else if(sv==6) bb=lerp(float3(0.85,0.30,0.05),float3(1.0,0.95,0.85),temp);
            emit = bb * dens * (2.8+1.2*fInt);
            emit = min(emit, float3(1.25, 0.80, 0.35)*fInt);
            if(vAtlasColor==0) emit = applyUserColor(emit);
            absorb = dens * 0.28;
            albedo = bb;
        } else if(vType==11u){
            // 蒸汽: +100% dens/对比
            float sDens = 1.2 + 2.8 * uTypeVfx[11].x;
            float sSoft = lerp(0.08, 0.28, uTypeVfx[11].y);
            float eCtrl = clamp(uTypeVfx[11].z, 0.0, 1.0);
            float eRate = eCtrl * eCtrl * 0.02;
            float3 np = float3(pos.x*1.7, pos.y*1.5 - tAnim*0.85*eRate, pos.z*1.7) + seedOff*0.035;
            np = domainWarp(np, 0.45*max(eRate*20.0, 0.05));
            float n = fbm3Rot(np)*0.5+0.5;
            float n2 = fbm3Rot(np*1.9+21.0)*0.5+0.5;
            dens = shell * pow(smoothstep(sSoft, 0.78, n), 0.85) * (0.5+0.5*n2) * sDens * 1.6;
            albedo = applyUserColor(float3(0.90,0.92,0.94));
            emit = albedo * dens * 1.35;
            absorb = dens * lerp(0.40, 0.90, uTypeVfx[11].y);
        } else {
            // 烟雾(type12)不走billboard路径(VS已剔除) — 此分支不可达, 保留壳防语法错误
            dens = 0.0;
            emit = float3(0.0,0.0,0.0);
            absorb = 0.0;
        }


        float shadow = 1.0;
        if(dens > 0.002){
            float3 lp = pos;
            float shE = 1.0;
            if(vType==11u || vType==12u){
                float zc = (vType==11u) ? uTypeVfx[11].z : uTypeVfx[12].z;
                zc = clamp(zc, 0.0, 1.0);
                shE = zc * zc * 0.02;
            }
            for(int j=0;j<LSTEPS;j++){
                lp += Ldir * lStep;
                float shShell = 1.0 - length(float3(lp.x*scale.x, lp.y*scale.y, lp.z*scale.z));
                if(shShell <= 0.0) break;
                shShell = clamp(shShell,0.0,1.0);
                float3 snp = domainWarp(float3(lp.x*2.1, lp.y*1.5 - tAnim*1.7*shE, lp.z*2.1)+seedOff*0.04, 0.35);
                float sn = fbm3Rot(snp)*0.5+0.5;
                float sd = shShell * smoothstep(0.18, 0.74, sn);
                shadow *= exp(-sd * lStep * ((vType==10u) ? 1.7 : 2.2));
            }
        }

        float phase = (vType==11u || vType==12u) ? 0.95 : ((vType==10u) ? 0.5 : 0.7);
        float ambient = (vType!=10u) ? 0.22 : 0.22;
        if(vType!=10u){
            emit = albedo * dens * (ambient + shadow * phase);
        } else {
            emit *= (0.5 + 0.6 * shadow);
        }

        float stepAbsorb = absorb * stepLen * 2.9;
        float stepTrans = exp(-stepAbsorb);
        accum += transm * emit * stepLen * ((vType==10u) ? 2.0 : 2.5);
        transm *= stepTrans;
        pos.z -= stepLen;
    }

    float a = (1.0 - transm) * vColor.a * lifeFade;
    if(vType==10u){
        float e = dot(accum, float3(0.299,0.587,0.114));
        a = clamp(e * 0.70 * vColor.a * lifeFade, 0.0, 0.88);
        rgb = min(accum * lifeFade, float3(1.15, 0.75, 0.32));
        // 强制软灭到面片外缘透明
        float er = length(float2(p.x*1.25, p.y*0.9));
        a *= pow(1.0 - smoothstep(0.35, 0.88, er), 1.4);
    } else {
        rgb = accum * lifeFade;
        a = clamp(a, 0.0, 1.0);
    }
    alpha = a;
}