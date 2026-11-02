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
                float cutDir = glMod((float)pvariant, 2.0) > 0.5 ? 1.0 : -1.0;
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
            // Slight random bend for all — bend>0时覆盖随机弯曲量(每变体可调)
            // #2551 落水展平: 浮态起0.6s静态弯曲随paperFlatW摊平(vs_particle_mesh计算)
            float bendV = muv.y*2.0-1.0;
            float bendAmt = (bend > 0.001) ? bend : (0.1 + seedN*0.2);
            bendAmt *= paperFlatW;
            mpos.z += bendV*bendV * bendAmt;
            mnor = normalize(float3(mnor.xy, mnor.z + 0.3));
        }  
