
    cbuffer BlurCB : register(b0) {
        float4 blurParams; // radius, direction, texW, texH
        float4 blurMode;   // x=premulIn(1=输入已premul:矢量链RT(阴影/辉光), 0=straight旧口径)
    };
    Texture2D srcTex : register(t0);
    SamplerState srcSamp : register(s0);
    struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

    float4 main(PS_IN i) : SV_Target {
    // (#3296) 采样窗硬上限 64 与 sigma 恒匹配: 旧上限 16 时 radius>16(UI 滑条
    // 上限 50)核静默截断畸变(sigma 按大 radius 算、实际采样窗只到 ±16);
    // >64 clamp(128 taps/pass 已极重, 不再有失配)
    float radius = min(blurParams.x, 64.0);
    int dir = (int)blurParams.y;
    float texW = blurParams.z;
    float texH = blurParams.w;
    int premulIn = (int)blurMode.x;
    float sigma = max(radius * 0.5, 0.5);
    int r = (int)ceil(radius);
        float2 px = (dir == 0) ? float2(1.0 / texW, 0) : float2(0, 1.0 / texH);

        // (#3191 glow) alpha 加权模糊: straight-alpha 纹理(矢量RT/画笔层/辉光RT
        // 均为 straight 约定)透明区 rgb=0(黑)直接参与线性平均会把颜色稀释发黑
        // (太阳辉光 blur 后变暗变灰=天空蓝透出根因)。premul 采样(rgb*a)平均后
        // unpremul(rgb/a): 不透明区等价直通, 半透明区颜色按 alpha 权重正确扩散。
        // 全部调用方(renderer 调光层/editor_paint 喷枪 R32F cov/矢量辉光)均为
        // straight 域或单通道(采样 .a=1 恒等权), 语义恒更正确零回归。
        // (#3208) 矢量链RT实际=premul域(vectorShadePass SRC_ALPHA blend写入,
        // render_backend.h premulSample=2铁证): premulIn=1时rgb已含a不再乘,
        // 输出保持premul域(消费端composite_tex_ps srcPremul=1 premul over直出)
        // — 旧straight口径对premul输入rgb*=a二次乘+unpremul除回=域双重错。
        float4 acc = 0;
        float wsum = 0;
        float w0 = exp(0);
        {
            float4 s = srcTex.Sample(srcSamp, i.uv);
            s.rgb *= premulIn ? 1.0 : s.a;
            acc += s * w0;
            wsum += w0;
        }

        [loop] for (int k = 1; k <= 64; k++) {
            if (k > r) break;
            float w = exp(-(float)(k * k) / (2.0 * sigma * sigma));
            float4 s1 = srcTex.Sample(srcSamp, i.uv + px * k);
            float4 s2 = srcTex.Sample(srcSamp, i.uv - px * k);
            s1.rgb *= premulIn ? 1.0 : s1.a;
            s2.rgb *= premulIn ? 1.0 : s2.a;
            acc += (s1 + s2) * w;
            wsum += 2.0 * w;
        }
        acc /= wsum;
        if (premulIn) return acc;             // premul域输出(输入已premul,平均保持premul)
        if (acc.a > 1e-5) acc.rgb /= acc.a;   // unpremul(straight 输出域保持)
        else acc.rgb = 0;
        return acc;
    }
