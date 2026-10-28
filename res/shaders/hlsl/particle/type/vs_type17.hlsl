        if(type==2u && fvidx==9){
            // === 肥皂泡 (#2439并入轻飘物家族v9): 风力/速度驱动变形 + 表面行波 ===
            // vfxC=风力变形灵敏度(面板); vfxA虹彩强度/vfxB透明度由PS消费
            // #2481: 速度门槛250px/s — 缓降(~70)/湍流飘摆(<250)表面张力恒球体, 仅强风/高速气流拉伸(受风变形)。

            float sens = clamp(uTypeVfx[2].z, 0.0, 1.0);
            float2 wTot = uGlobalWind.xy + uEnvWindExt.xy;
            float wLen = length(wTot);
            float wStr = clamp(wLen / 60.0, 0.0, 1.0);
            float vSpd = length(pVel);
            float vStr = clamp((vSpd - 250.0) / 450.0, 0.0, 1.0);
            float def = clamp(max(wStr, vStr * 0.8) * sens * 1.33, 0.0, 1.0);
            // 变形方向: 高速飞行时速度方向优先, 否则风向
            float2 ddef = (vSpd > 250.0 && length(pVel.xy) > 1e-5) ? normalize(pVel.xy)
                    : ((wLen > 1e-5) ? normalize(wTot) : float2(1.0, 0.0));
            float2 perp = float2(-ddef.y, ddef.x);
            float sA = 1.0 + 0.38 * def, sB = 1.0 - 0.20 * def;
            // 位置: 沿ddef拉伸/垂直压缩 (屏幕平面xy; z保持)
            float wd = dot(mpos.xy, ddef), wp = dot(mpos.xy, perp);
            mpos.xy = ddef * (wd * sA) + perp * (wp * sB);
            // 法线: 逆transpose变换(小变形各向异性缩放)
            float nd = dot(mnor.xy, ddef) / sA, np = dot(mnor.xy, perp) / sB;
            mnor = normalize(float3(ddef * nd + perp * np, mnor.z));
            // 表面行波: 薄膜厚度呼吸起伏 + 高频颤动(风驱动)
            float wave = sin(muv.x * 12.6 + uTime * 1.7 + seedN * 6.28) * 0.014 * (0.35 + def)
                       + sin(muv.y * 19.3 - uTime * 2.9 + seedN * 12.1) * 0.008 * def;
            mpos += mnor * wave;
        }
