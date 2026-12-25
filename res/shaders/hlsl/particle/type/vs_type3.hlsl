        if(type==3u){
        // === Paper: 10内置+6动态变体; 外形参数改读variantParams
        //    SSBO(lua可实时改); CPU端已上传registry内置默认(#2549: 原
        //    papers.lua参数表迁入initBuiltinPaperDefaults)
            int pvariant = fvidx;              // = clamp(texIdxF-32, 0, 15)
            float4 psh = varParams[3*1024 + pvariant*4 + 0];   // (mode, aspect, scale, bend)
            float4 pUser = varParams[3*1024 + pvariant*4 + 3]; // user通道(lua注入代码消费)
            float asp = psh.y;
            float scl = psh.z;
            int mode = (int)(psh.x + 0.5);
            float bend = psh.w;

            mpos.x *= asp;
            mpos.xy *= scl;
            mpos.z *= (0.3 + seedN * 0.5);

            if(mode==1){
                // Triangle: cut one corner
                float cutDir = (pvariant & 1) != 0 ? 1.0 : -1.0;
                if(muv.y > 0.7 && muv.x * cutDir > 0.0){
                    // clip upper-right or upper-left corner
                    float t = (muv.y - 0.7) / 0.3;
                    mpos.x -= sign(mpos.x) * t * scl * 0.5;
                }
            } else if(mode==2){
                // Torn edges: irregular boundary
                float tear = perlin3D(float3(muv.x*8.0, muv.y*8.0, seed*0.1)) * 0.15;
                mpos.x += tear;
                mpos.y += perlin3D(float3(muv.x*6.0+17.0, muv.y*6.0, seed*0.1)) * 0.1;
            } else if(mode==3){
                // Small scrap: crumpled
                mpos.z += perlin3D(float3(muv.x*12.0, muv.y*12.0, seed*0.2)) * 0.2;
                mpos.x += perlin3D(float3(muv.x*10.0+5.0, muv.y*10.0, seed*0.2)) * 0.08;
            } else if(mode==4){
                // 不规则多边形 — 径向谐波边界R(θ)(2/3/5次,
                // seed驱动相位)超界顶点径向收缩 → 硬边多角碎片轮廓, 每片形状都不同
                // (mpos已含asp/scl缩放 → 边界为矩形内缩R比例的多边形; 4x4细分
                //  mesh棱角=多边形特征而非缺陷)
                float ang4 = atan2(mpos.y, mpos.x);
                float r4   = length(mpos.xy);
                // 矩形边界半径(角度相关): x∈±asp*scl, y∈±scl
                float rB4  = 1.0 / max(abs(cos(ang4)) / max(asp*scl, 1e-4),
                                       abs(sin(ang4)) / max(scl, 1e-4));
                float n4a = frac(sin(seed*0.0173)*43758.5453);
                float n4b = frac(sin(seed*0.0291)*43758.5453);
                float R4 = 0.80 + 0.15*sin(ang4*2.0 + n4a*6.2832)
                                + 0.10*sin(ang4*3.0 - n4b*6.2832)
                                + 0.05*sin(ang4*5.0 + n4a*12.566);
                R4 = clamp(R4, 0.45, 1.0);
                if(r4 > R4 * rB4) mpos.xy *= (R4 * rB4) / max(r4, 1e-4);
            } else if(mode==5){
                // 真三角形 — muv.y>0.3起x向中轴平方收缩(顶点
                // 归零) + seed随机歪斜 → 下宽上尖三角碎片(每片尖角偏移不同)
                float t5 = clamp((muv.y - 0.3) / 0.7, 0.0, 1.0);
                mpos.x *= (1.0 - t5*t5);
                float sk5 = frac(sin(seed*0.0437)*43758.5453) - 0.5;
                mpos.x += sk5 * t5 * t5 * scl;
            }
            float sPaper = muv.y * 2.0 - 1.0;
            float hand = frac(seed * 0.317) < 0.5 ? -1.0 : 1.0;
            float phaseP = seed * 0.83 + paperTime * (3.0 + frac(seed * 0.173) * 2.0);
            float flowP = saturate(paperSpeed / 260.0);
            if(mode == 6){
                // 等弧长圆柱弯曲，绕质心翻滚；迎风时弹性开合。
                float k = max(0.001, bend * (0.26 + 0.74 * seedN) * paperFlatW
                              * (1.0 + flowP * 0.16 * sin(phaseP * 1.7)));
                float aStrip = k * sPaper;
                mpos.y = scl * sin(aStrip) / k;
                mpos.z = hand * scl * (sin(k) / k - cos(aStrip)) / k;
                mnor = float3(0, -hand * sin(aStrip), cos(aStrip));
            } else if(mode == 7){
                // 一端收紧、两端松散或不等距卷曲；局部螺距与轴向伸长互补。
                float turns = max(0.1, bend * lerp(0.36, 1.38, seedN));
                float omega = turns * 3.14159265;
                float tight = frac(seed * 0.47);
                float asym = 2.0 * frac(seed * 0.239) - 1.0;
                float w = paperFlatW;
                float circ = 0.49 + 0.38 * tight + 0.05 * flowP * sin(phaseP);
                float axial = sqrt(1.0 - circ*circ*w*w);
                float waveP = phaseP - (2.0 + 2.0 * frac(seed * 0.61)) * sPaper;
                float slopeP = 0.28 * asym;
                float taper = 1.0 + slopeP * sPaper;
                float radiusP = circ / omega;
                float winding = sPaper - slopeP * 0.5 * sPaper*sPaper;
                float ripple = 0.26 * sin(waveP) + 0.25 * sin(3.14159265*sPaper + seed);
                float spinP = (frac(seed * 0.51) - 0.5) * 6.2831853;
                float theta = 1.57079633 + w * (hand * omega * winding + spinP + ripple);
                float3 radial = float3(cos(theta), 0, sin(theta));
                float3 around = float3(-radial.z, 0, radial.x);
                float3 axisP = float3(0, 1, 0);
                float3 offsetP = radial - (1.0-w) * float3(0,0,1);
                float dWave = -(2.0 + 2.0 * frac(seed * 0.61));
                float dTheta = w * (hand * omega * (1.0 - slopeP*sPaper)
                    + 0.26 * dWave * cos(waveP) + 0.78539816 * cos(3.14159265*sPaper + seed));
                float3 centerP = axial * sPaper * axisP + radiusP * taper * offsetP;
                float3 tangentP = axial * axisP + radiusP * (slopeP * offsetP + taper * dTheta * around);
                // 行波弯曲螺旋轴；带宽方向始终垂直于中心线。
                float bow = w * (0.045 + 0.065 * flowP);
                centerP.x += bow * sin(waveP);
                tangentP.x += bow * dWave * cos(waveP);
                // 带面从切向转向径向，形成受轴向来流驱动的螺旋叶面。
                float eccentric = w * (0.085 + 0.08 * abs(asym));
                centerP.z += eccentric * (sPaper*sPaper - 0.333333);
                tangentP.z += 2.0 * eccentric * sPaper;
                float3 alongP = normalize(tangentP);
                float3 sideP = normalize(cross(alongP, radial));
                float bladeP = w * (0.92 + 0.38 * tight + 0.18 * sin(waveP));
                float3 across = cos(bladeP)*sideP + sin(bladeP)*cross(sideP, alongP);
                // 偏心轴和自由端随整条带一起旋转，刚体自转同时作用于法线和接触点。
                mpos = scl * centerP + mpos.x * across;
                mnor = normalize(cross(across, tangentP));
                float spinSin, spinCos;
                sincos(w * paperSpin, spinSin, spinCos);
                mpos.xz = spinCos * mpos.xz + spinSin * float2(-mpos.z, mpos.x);
                mnor.xz = spinCos * mnor.xz + spinSin * float2(-mnor.z, mnor.x);
            } else {
                float bendAmt = (bend > 0.001) ? bend : (0.1 + seedN*0.2);
                mpos.z += sPaper*sPaper * bendAmt * paperFlatW;
                mnor = normalize(float3(mnor.xy, mnor.z + 0.3));
            }
        }  
