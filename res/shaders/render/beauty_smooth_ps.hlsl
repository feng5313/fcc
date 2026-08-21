
    cbuffer BeautySmoothCB : register(b0) {
        float4 smoothParams; // strength, texW, texH, radius
    };
    Texture2D srcTex : register(t0);
    SamplerState srcSamp : register(s0);
    struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

    // 颜色空间距离权重 (高斯)
    float spatialWeight(float2 offset) {
        float d = length(offset);
        // sigma ~ radius/2, 让整个kernel范围内的像素都有合理权重
        return exp(-d * d * 0.25);
    }
    // 色彩空间距离权重 (双边滤波核心)
    float colorWeight(float3 c1, float3 c2) {
        float diff = length(c1 - c2);
        // sigmaColor: 颜色差异阈值, 越大越容易跨边缘模糊
        float sigma = 0.3;
        return exp(-diff * diff / (2.0 * sigma * sigma));
    }

    float4 main(PS_IN i) : SV_Target {
        float strength = smoothParams.x;
        float texW = smoothParams.y;
        float texH = smoothParams.z;
        int radius = (int)smoothParams.w;

        float2 px = float2(1.0 / texW, 1.0 / texH);
        float3 centerColor = srcTex.Sample(srcSamp, i.uv).rgb;
        float centerA = srcTex.Sample(srcSamp, i.uv).a;

        float3 sum = centerColor;
        float wsum = 1.0;

        [loop] for (int dy = -radius; dy <= radius; dy++) {
            [loop] for (int dx = -radius; dx <= radius; dx++) {
                if (dx == 0 && dy == 0) continue;
                float2 offset = float2(dx, dy);
                float2 sampleUV = i.uv + offset * px;
                float3 sampleColor = srcTex.Sample(srcSamp, sampleUV).rgb;

                float sw = spatialWeight(offset);
                float cw = colorWeight(centerColor, sampleColor);
                float w = sw * cw;

                sum += sampleColor * w;
                wsum += w;
            }
        }

        float3 result = sum / wsum;
        // 根据强度混合原始和平滑结果
        result = lerp(centerColor, result, strength);

        return float4(result, centerA);
    }
