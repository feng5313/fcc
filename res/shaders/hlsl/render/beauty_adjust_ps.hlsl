
    cbuffer BeautyCB : register(b0) {
        float4 beauty0; // smooth(unused here), whiten, redden, sharpen
        float4 beauty1; // eyeBrighten, imgW, imgH, pad
    };
    Texture2D srcTex : register(t0);
    SamplerState srcSamp : register(s0);
    struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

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

    // 皮肤检测: 基于颜色判断当前像素是否为肤色区域
    // 返回0~1的皮肤概率
    float skinMask(float3 rgb) {
        float3 hsl = rgb2hsl(rgb);
        // 肤色色相范围: 约0.0~0.12 (红橙色调)
        float hueMask = 1.0 - smoothstep(0.05, 0.15, abs(hsl.x - 0.05));
        // 肤色饱和度范围: 0.1~0.6
        float satMask = 1.0 - smoothstep(0.3, 0.6, hsl.y);
        // 肤色亮度范围: 0.2~0.95
        float lumMask = smoothstep(0.15, 0.3, hsl.z) * (1.0 - smoothstep(0.9, 1.0, hsl.z));
        return hueMask * satMask * lumMask;
    }

    float4 main(PS_IN i) : SV_Target {
        float4 col = srcTex.Sample(srcSamp, i.uv);
        float a = col.a;
        float3 rgb = col.rgb;

        float whiten = beauty0.y;
        float redden = beauty0.z;
        float sharpen = beauty0.w;
        float eyeBrighten = beauty1.x;
        float imgW = beauty1.y;
        float imgH = beauty1.z;

        // 皮肤概率mask
        float skin = skinMask(rgb);

        // 1. 美白: 在肤色区域提亮 (保持对比度, 不发灰)
        if (whiten > 0.001) {
            float3 hsl = rgb2hsl(rgb);
            // 提亮亮度, 降低饱和度 (使肤色更白皙)
            float newL = clamp(hsl.z + whiten * 0.12 * skin, 0.0, 1.0);
            float newS = clamp(hsl.y * (1.0 - whiten * 0.2 * skin), 0.0, 1.0);
            // 色相微调: 向暖白偏移
            float newH = hsl.x;
            float3 whiteRgb = hsl2rgb(newH, newS, newL);
            rgb = whiteRgb;
        }

        // 2. 红润: 增加肤色区域的暖红色调
        if (redden > 0.001) {
            float3 hsl = rgb2hsl(rgb);
            // 饱和度微增, 色相向红偏移
            float newS = clamp(hsl.y + redden * 0.08 * skin, 0.0, 1.0);
            float newH = hsl.x + redden * 0.01 * skin;
            newH = fmod(newH + 1.0, 1.0);
            float3 warmRgb = hsl2rgb(newH, newS, hsl.z);
            rgb = warmRgb;
        }

        // 3. 锐化: 增强高频细节 (unsharp mask, 全图)
        if (sharpen > 0.001) {
            float2 px = float2(1.0 / imgW, 1.0 / imgH);
            float3 blur = (srcTex.Sample(srcSamp, i.uv + float2(px.x, 0)).rgb +
                           srcTex.Sample(srcSamp, i.uv - float2(px.x, 0)).rgb +
                           srcTex.Sample(srcSamp, i.uv + float2(0, px.y)).rgb +
                           srcTex.Sample(srcSamp, i.uv - float2(0, px.y)).rgb) * 0.25;
            float3 highFreq = rgb - blur;
            // 锐化强度, 但限制在合理范围
            rgb += highFreq * sharpen * 3.0;
        }

        // 4. 亮眼: 提亮高光区域 (模拟眼白/瞳孔反光增亮)
        if (eyeBrighten > 0.001) {
            float lum = dot(rgb, float3(0.299, 0.587, 0.114));
            // 高光区域mask: 亮度>0.6的区域增强
            float highlightMask = smoothstep(0.5, 0.85, lum);
            // 在高光区增强亮度和微增对比度
            rgb = lerp(rgb, rgb * (1.0 + eyeBrighten * 0.3), highlightMask);
            // 微增高光区饱和度, 避免发灰
            float3 hsl = rgb2hsl(rgb);
            hsl.y = clamp(hsl.y + eyeBrighten * 0.05 * highlightMask, 0.0, 1.0);
            rgb = hsl2rgb(hsl.x, hsl.y, hsl.z);
        }

        rgb = clamp(rgb, 0.0, 1.0);
        return float4(rgb, a);
    }
