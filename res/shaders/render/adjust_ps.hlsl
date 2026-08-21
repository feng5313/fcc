
    cbuffer AdjustCB : register(b0) {
        float4 p0;  // hdrExposure, hdrHighlight, hdrShadow, bcBrightness
        float4 p1;  // bcContrast, hslHue, hslSaturation, hslLightness
        float4 p2;  // levelsBlack, levelsWhite, levelsGamma, cbTemp
        float4 p3;  // cbTint, sharpenAmount, noiseAmount, vignetteAmount
        float4 p4;  // vignetteSize, imgW, imgH, pad0
    };
    Texture2D srcTex : register(t0);
    SamplerState srcSamp : register(s0);

    struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

    // RGB <-> HSV (HSL)
    float3 rgb2hsl(float3 c) {
        float maxc = max(c.r, max(c.g, c.b));
        float minc = min(c.r, min(c.g, c.b));
        float l = (maxc + minc) * 0.5;
        float d = maxc - minc;
        float h = 0, s = 0;
        if (d > 1e-6) {
            if (maxc == c.r) h = fmod((c.g - c.b) / d, 6.0);
            else if (maxc == c.g) h = (c.b - c.r) / d + 2.0;
            else h = (c.r - c.g) / d + 4.0;
            h /= 6.0;
            s = (l < 0.5) ? d / (maxc + minc) : d / (2.0 - maxc - minc);
        }
        return float3(h, s, l);
    }
    float hue2rgb(float p, float q, float t) {
        if (t < 0) t += 1;
        if (t > 1) t -= 1;
        if (t < 1.0/6.0) return p + (q - p) * 6.0 * t;
        if (t < 1.0/2.0) return q;
        if (t < 2.0/3.0) return p + (q - p) * (2.0/3.0 - t) * 6.0;
        return p;
    }
    float3 hsl2rgb(float h, float s, float l) {
        if (s < 1e-6) return float3(l, l, l);
        float q = (l < 0.5) ? l * (1.0 + s) : l + s - l * s;
        float p = 2.0 * l - q;
        float r = hue2rgb(p, q, h + 1.0/3.0);
        float g = hue2rgb(p, q, h);
        float b = hue2rgb(p, q, h - 1.0/3.0);
        return float3(r, g, b);
    }

    // 简单hash噪声
    float hash(float2 p) {
        return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453);
    }

    // 噪点hash函数 (必须在main外部定义, HLSL不支持嵌套函数)
    float iqhash(float2 p) {
        float2 p2 = fmod(p, float2(1024.0, 1024.0));
        return frac(sin(dot(p2, float2(127.1, 311.7)) +
            sin(dot(p2.yx, float2(269.5, 183.3))) * 0.5) * 43758.5453);
    }

    float4 main(PS_IN i) : SV_Target {
        float4 col = srcTex.Sample(srcSamp, i.uv);
        float a = col.a;

        float exposure = p0.x;
        float highlight = p0.y;
        float shadow = p0.z;
        float brightness = p0.w;
        float contrast = p1.x;
        float hueShift = p1.y;
        float sat = p1.z;
        float lightness = p1.w;
        float levelsBlack = p2.x;
        float levelsWhite = p2.y;
        float levelsGamma = p2.z;
        float cbTemp = p2.w;
        float cbTint = p3.x;
        float sharpenAmt = p3.y;
        float noiseAmt = p3.z;
        float vignetteAmt = p3.w;
        float vignetteSize = p4.x;
        float imgW = p4.y;
        float imgH = p4.z;

        float3 rgb = col.rgb;

        // 1. HDR 曝光
        if (exposure != 0.0) {
            rgb *= pow(2.0, exposure);
        }
        // HDR 高光恢复
        if (highlight > 0.0) {
            float hlAmt = highlight / 100.0;
            [unroll] for (int c = 0; c < 3; c++) {
                float lum = rgb[c];
                if (lum > 0.5) {
                    float f = 1.0 - hlAmt * (lum - 0.5) * 1.5;
                    rgb[c] *= clamp(f, 0.3, 1.0);
                }
            }
        }
        // HDR 阴影恢复
        if (shadow > 0.0) {
            float shAmt = shadow / 100.0;
            [unroll] for (int c = 0; c < 3; c++) {
                float lum = rgb[c];
                if (lum < 0.5) {
                    float f = 1.0 + shAmt * (0.5 - lum) * 1.5;
                    rgb[c] *= clamp(f, 1.0, 3.0);
                }
            }
        }

        // 2. 亮度/对比度
        if (brightness != 0.0) {
            rgb += brightness / 100.0;
        }
        if (contrast != 0.0) {
            float cf = (contrast + 100.0) / 100.0;
            rgb = (rgb - 0.5) * cf + 0.5;
        }

        // 3. HSL (色相/饱和度/明度)
        if (hueShift != 0.0 || sat != 0.0 || lightness != 0.0) {
            float3 hsl = rgb2hsl(rgb);
            hsl.x = fmod(hsl.x + hueShift / 360.0 + 1.0, 1.0);
            hsl.y = clamp(hsl.y + sat / 100.0, 0.0, 1.0);
            hsl.z = clamp(hsl.z + lightness / 100.0, 0.0, 1.0);
            rgb = hsl2rgb(hsl.x, hsl.y, hsl.z);
        }

        // 4. 色阶
        float lRange = levelsWhite - levelsBlack;
        if (lRange > 1.0) {
            float ig = 1.0 / max(levelsGamma, 0.01);
            [unroll] for (int c2 = 0; c2 < 3; c2++) {
                float v = (rgb[c2] * 255.0 - levelsBlack) / lRange;
                v = clamp(v, 0.0, 1.0);
                v = pow(v, ig);
                rgb[c2] = v;
            }
        }

        // 5. 色彩平衡
        if (cbTemp != 0.0) {
            rgb.r = clamp(rgb.r + cbTemp / 255.0, 0.0, 1.0);
            rgb.b = clamp(rgb.b - cbTemp / 255.0, 0.0, 1.0);
        }
        if (cbTint != 0.0) {
            rgb.g = clamp(rgb.g + cbTint / 255.0, 0.0, 1.0);
        }

        // 6. 锐化 (unsharp mask: 增强原始图像高频信息, 叠加到调整后结果)
        // CPU内核 {-amt,1+4*amt,-amt} 等价于: center + 4*amt*(center - avg4邻居)
        if (sharpenAmt > 0.001) {
            float2 px = float2(1.0 / imgW, 1.0 / imgH);
            float3 origCenter = srcTex.Sample(srcSamp, i.uv).rgb;
            float3 origBlur = (srcTex.Sample(srcSamp, i.uv + float2(px.x, 0)).rgb +
                              srcTex.Sample(srcSamp, i.uv - float2(px.x, 0)).rgb +
                              srcTex.Sample(srcSamp, i.uv + float2(0, px.y)).rgb +
                              srcTex.Sample(srcSamp, i.uv - float2(0, px.y)).rgb) * 0.25;
            float3 highFreq = origCenter - origBlur;
            rgb += highFreq * sharpenAmt * 4.0;
        }

        // 7. 胶片噪点 (真实胶片效果: 基于亮度增强暗部噪点, 高斯分布, RGB独立)
        if (noiseAmt > 0.001) {
            // 使用整数像素坐标做hash, 避免float精度问题导致斜条纹
            float px = floor(i.pos.x);
            float py = floor(i.pos.y);
            // 暗部噪声增强: lum越低, 噪点越明显 (模拟胶片ISO噪声)
            float lum = dot(rgb, float3(0.299, 0.587, 0.114));
            float darkBoost = 1.0 + (1.0 - lum) * 0.8;
            // 高斯近似 (3次uniform求和→更接近高斯分布)
            float strength = noiseAmt * darkBoost * 0.35;
            float nr = (iqhash(float2(px+31.7, py)) + iqhash(float2(px, py+48.9)) + iqhash(float2(px+7.3, py+22.1)) - 1.5) * strength;
            float ng = (iqhash(float2(px+73.2, py+5.0)) + iqhash(float2(px+1.0, py+91.5)) + iqhash(float2(px+44.0, py+33.0)) - 1.5) * strength;
            float nb = (iqhash(float2(px+12.4, py+88.0)) + iqhash(float2(px+99.0, py+65.8)) + iqhash(float2(px+55.0, py+11.0)) - 1.5) * strength;
            rgb.r += nr; rgb.g += ng; rgb.b += nb;
        }

        // 8. 暗角: vignetteSize=0时无暗角, 越大暗角越强/范围越大
        if (vignetteAmt > 0.001) {
            float2 d = i.uv - 0.5;
            float maxDiag = length(float2(0.5, 0.5));
            float dist = length(d) / maxDiag; // 0=center, 1=corner
            // vignetteSize越大, 暗角起始位置越往中心延伸; vignetteAmt是基础强度
            float v = 1.0 - smoothstep(max(0.001, 1.0 - vignetteSize), 1.0, dist) * vignetteAmt;
            rgb *= v;
        }

        rgb = clamp(rgb, 0.0, 1.0);
        return float4(rgb, a);
    }
