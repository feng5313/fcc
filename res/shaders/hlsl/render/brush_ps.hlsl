
    cbuffer BrushCB : register(b0) {
        float4 brushParams;   // radius, hardness, opacity, blendMode(2=渐变填充)
        float4 brushColor;    // r, g, b, a(渐变c1的alpha)
        float4 brushDim;      // texW, texH, invTexW, invTexH
        float4 brushPad;      // hasSelection, shape, frameSeed, aMode(0正常 1仅勾A亮度转A 2强制不透明)
        float4 brushGrad;     // (#2678渐变) x0, y0, x1, y1 (图层像素坐标)
        float4 brushGrad2;    // (#2678渐变) c2.r, c2.g, c2.b, c2.a
        float4 brushGrad3;    // (#2678渐变) type(0线性1径向2角度), pad, pad, pad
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
        // (#2678) 渐变填充模式(blendMode==2): 单quad覆盖全图层, per-pixel按
        // 位置计算t, 颜色=c1/c2线性插值(含alpha), 输出预乘形式配合
        // ONE/INV_SRC_ALPHA混合(直alpha图层的src-over), 选区强度乘alpha。
        if ((int)brushParams.w == 2) {
            float2 p = i.pos.xy;                    // 图层像素坐标
            float2 g0 = brushGrad.xy, g1 = brushGrad.zw;
            float dx = g1.x - g0.x, dy = g1.y - g0.y;
            float len = sqrt(dx*dx + dy*dy);
            if (len < 0.001) discard;
            float invLen = 1.0 / len;
            float t;
            int type = (int)brushGrad3.x;
            if (type == 0) {        // 线性
                t = ((p.x - g0.x) * dx + (p.y - g0.y) * dy) * invLen * invLen;
            } else if (type == 1) { // 径向
                float ddx = p.x - g0.x, ddy = p.y - g0.y;
                t = sqrt(ddx*ddx + ddy*ddy) * invLen;
            } else {                // 角度
                float ang = atan2(p.y - g0.y, p.x - g0.x);
                float ba = atan2(dy, dx);
                t = fmod((ang - ba) / 6.28318530718 + 1.0, 1.0);
            }
            t = saturate(t);
            float3 rgb = lerp(brushColor.rgb, brushGrad2.rgb, t);
            float a = lerp(brushColor.w, brushGrad2.w, t);   // c1.a→c2.a插值
            // 通道模式 aMode(与dab一致): 2=A不勾强制不透明 1=仅勾A亮度转A
            if (brushPad.w > 1.5) a = 1.0;
            else if (brushPad.w > 0.5) a *= dot(rgb, float3(0.299, 0.587, 0.114));
            // 选区强度
            if (brushPad.x > 0.5) {
                float2 uv = p * float2(brushDim.z, brushDim.w);
                a *= selTex.Sample(selSamp, uv).a;
            }
            if (a < 0.003) discard;
            return float4(rgb * a, a);   // 预乘输出(src-over混合: ONE/INV_SRC_ALPHA)
        }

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
            // (#14072-8) blendMode==3(矢量边线, MAX混合): 基alpha=1 → 像素alpha=
            // opacity, 覆盖连续且透明度精确; 像素笔迹喷枪仍用0.12靠重叠ADD累积
            alpha = ((int)brushParams.w == 3) ? 1.0 : 0.12;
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
        // 通道模式 brushPad.w: 0=正常 1=仅勾A(亮度转A) 2=A不勾(强制不透明,写所有通道)
        float shapeAlpha = alpha; // dab形状+强度 (discard裁剪用, 保持笔刷形状)
        if (brushPad.w > 1.5) {
            alpha = 1.0; // 强制不透明: 输出A=1 (形状裁剪由shapeAlpha负责, 避免dab变方块)
        } else if (brushPad.w > 0.5) {
            // 仅勾A: 颜色亮度转换为A通道绘制值 (RGB不写, 只有alpha携带亮度)
            alpha *= dot(brushColor.rgb, float3(0.299, 0.587, 0.114));
        }
        // selection mask
        if (brushPad.x > 0.5) {
            float2 uv = i.pos.xy * float2(brushDim.z, brushDim.w);
            float selStrength = selTex.Sample(selSamp, uv).a;
            alpha *= selStrength;
            shapeAlpha *= selStrength;
        }
        if (shapeAlpha < 0.003) discard;
        return float4(brushColor.rgb, alpha);
    }
