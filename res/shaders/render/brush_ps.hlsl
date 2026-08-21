
    cbuffer BrushCB : register(b0) {
        float4 brushParams;   // radius, hardness, opacity, blendMode
        float4 brushColor;    // r, g, b, unused
        float4 brushDim;      // texW, texH, invTexW, invTexH
        float4 brushPad;      // hasSelection, shape, frameSeed, pad3
    };
    Texture2D selTex : register(t0);
    SamplerState selSamp : register(s0);
    struct PS_IN { float4 pos : SV_POSITION; float2 corner : TEXCOORD0; float dabSeed : TEXCOORD1; };
    // smoothstep helper (与CPU paintDot完全一致)
    float smoothFade(float m, float innerR, float r) {
        if (m <= innerR) return 1.0;
        if (m >= r) return 0.0;
        float invSoft = 1.0 / max(r - innerR, 0.1);
        float t = (m - innerR) * invSoft;
        return max(0.0, 1.0 - t * t * (3.0 - 2.0 * t));
    }

    float4 main(PS_IN i) : SV_Target {
        // corner是[-1,1]归一化quad坐标, quad物理尺寸 = 2*(r+1)像素
        // 像素偏移(与CPU paintDot的dx,dy完全一致):
        float r = brushParams.x;          // brush radius in pixels
        float hardness = brushParams.y;
        float opacity = brushParams.z;
        int shape = (int)brushPad.y;
        float pdx = i.corner.x * (r * 2.0);  // 像素偏移x (quad half-size = 2r)
        float pdy = i.corner.y * (r * 2.0);  // 像素偏移y
        float pixelDist = sqrt(pdx*pdx + pdy*pdy);
        float innerR = r * hardness;

        // 每个shape完全独立计算alpha (精确匹配CPU brushShapeStrength)
        // shape 0=圆形 1=斜条 2=喷枪 3=粉笔
        float alpha;
        if (shape == 0) {
            // 圆形 (CPU default分支)
            alpha = smoothFade(pixelDist, innerR, r);
        } else if (shape == 1) {
            // 斜条 (CPU case 1): 45度旋转矩形, 长轴=r, 短轴=r*0.35
            float c45 = 0.7071, s45 = 0.7071;
            float lx = -pdx*c45 + pdy*s45;
            float ly = pdx*s45 + pdy*c45;
            float nx = abs(lx) / r;        // 归一化长轴
            float ny = abs(ly) / (r*0.35); // 归一化短轴
            float m = max(nx, ny) * r;
            alpha = smoothFade(m, innerR, r);
        } else if (shape == 2) {
            // 喷枪: 颗粒状喷洒 — per-dab种子使重叠dab颗粒互补
            // hardness控制基础密度: 0.15(稀疏) ~ 0.7(密集)
            // 边界平滑过渡: r以内正常密度, r到2r之间density平滑降到0
            float sigma = r * 0.4;
            float nd = pixelDist / sigma;
            float gauss = exp(-0.5 * nd * nd);
            float density = gauss * lerp(0.15, 0.7, hardness);
            // 平滑边缘衰减: pixelDist在[r, 2r]区间线性降到0, >2r直接discard
            if (pixelDist > r * 2.0) discard;
            float edgeFade = saturate(1.0 - (pixelDist - r) / r);
            density *= edgeFade;
            // 用像素坐标 + per-dab种子 做hash → 每个dab独立的颗粒图案, 重叠dab互相填补
            uint ix = (uint)i.pos.x;
            uint iy = (uint)i.pos.y;
            uint seed = (uint)i.dabSeed;
            uint h = ix * 374761393u + iy * 668265263u + seed * 1442695040u;
            h = (h ^ (h >> 13)) * 1274126177u;
            float rnd = float(h & 0xFFFF) / 65535.0;
            if (rnd > density) discard;
            alpha = 0.12;
        } else if (shape == 3) {
            // 粉笔: per-stroke种子discard + MAX blend
            // density=hardness: h=0→0%保留, h=1→100%保留
            // hash包含dabSeed: 不同笔画/图层的颗粒图案不同 → 合并时叠加效果
            // 同一笔画内dabSeed相同(由CPU统一设置) → 重叠dab不互相填补 → 颗粒感保持
            if (pixelDist > r) discard;
            float base = smoothFade(pixelDist, innerR, r);
            float density = hardness;
            uint ix = (uint)i.pos.x;
            uint iy = (uint)i.pos.y;
            uint seed = (uint)i.dabSeed;
            uint h = ix * 374761393u + iy * 668265263u + seed * 1442695040u;
            h = (h ^ (h >> 13)) * 1274126177u;
            float rnd = float(h & 0xFFFF) / 65535.0;
            if (rnd > density) discard;
            alpha = base;
        } else {
            alpha = smoothFade(pixelDist, innerR, r);
        }

        alpha *= opacity;
        // selection mask
        if (brushPad.x > 0.5) {
            float2 uv = i.pos.xy * float2(brushDim.z, brushDim.w);
            float selStrength = selTex.Sample(selSamp, uv).a;
            alpha *= selStrength;
        }
        if (alpha < 0.003) discard;
        return float4(brushColor.rgb, alpha);
    }
