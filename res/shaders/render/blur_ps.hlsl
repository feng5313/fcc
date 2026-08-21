
    cbuffer BlurCB : register(b0) {
        float4 blurParams; // radius, direction, texW, texH
    };
    Texture2D srcTex : register(t0);
    SamplerState srcSamp : register(s0);
    struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

    float4 main(PS_IN i) : SV_Target {
        float radius = blurParams.x;
        int dir = (int)blurParams.y;
        float texW = blurParams.z;
        float texH = blurParams.w;

        float sigma = max(radius * 0.5, 0.5);
        int r = (int)ceil(radius);
        float2 px = (dir == 0) ? float2(1.0 / texW, 0) : float2(0, 1.0 / texH);

        float weight0 = exp(0);
        float wsum = weight0;
        float4 col = srcTex.Sample(srcSamp, i.uv) * weight0;

        [loop] for (int k = 1; k <= 16; k++) {
            if (k > r) break;
            float w = exp(-(float)(k * k) / (2.0 * sigma * sigma));
            wsum += 2.0 * w;
            col += srcTex.Sample(srcSamp, i.uv + px * k) * w;
            col += srcTex.Sample(srcSamp, i.uv - px * k) * w;
        }
        return col / wsum;
    }
