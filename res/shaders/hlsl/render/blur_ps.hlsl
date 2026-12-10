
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

        // (#3191 glow) alpha 加权模糊: straight-alpha 纹理(矢量RT/画笔层/辉光RT
        // 均为 straight 约定)透明区 rgb=0(黑)直接参与线性平均会把颜色稀释发黑
        // (太阳辉光 blur 后变暗变灰=天空蓝透出根因)。premul 采样(rgb*a)平均后
        // unpremul(rgb/a): 不透明区等价直通, 半透明区颜色按 alpha 权重正确扩散。
        // 全部调用方(renderer 调光层/editor_paint 喷枪 R32F cov/矢量辉光)均为
        // straight 域或单通道(采样 .a=1 恒等权), 语义恒更正确零回归。
        float4 acc = 0;
        float wsum = 0;
        float w0 = exp(0);
        {
            float4 s = srcTex.Sample(srcSamp, i.uv);
            s.rgb *= s.a;
            acc += s * w0;
            wsum += w0;
        }

        [loop] for (int k = 1; k <= 16; k++) {
            if (k > r) break;
            float w = exp(-(float)(k * k) / (2.0 * sigma * sigma));
            float4 s1 = srcTex.Sample(srcSamp, i.uv + px * k);
            float4 s2 = srcTex.Sample(srcSamp, i.uv - px * k);
            s1.rgb *= s1.a;
            s2.rgb *= s2.a;
            acc += (s1 + s2) * w;
            wsum += 2.0 * w;
        }
        acc /= wsum;
        if (acc.a > 1e-5) acc.rgb /= acc.a;   // unpremul(straight 输出域保持)
        else acc.rgb = 0;
        return acc;
    }
