// (#2741④) 通用滤镜pass — editor_rpc filter端点/看图模式兼容路径的纯GPU实现
// (替代已删CPU逐像素版; 与旧CPU公式逐条对齐):
//   mode 0=invert      rgb=1-rgb, alpha不变
//   mode 1=grayscale   g=0.299/0.587/0.114
//   mode 2=sepia       经典sepia矩阵(clamp 0~1)
//   mode 3=emboss      k={-2,-1,0,-1,1,1,0,1,2} 卷积+bias 128/255, 边界1px不处理
//   mode 4=edgeDetect  Sobel: gx/gy=Σ_c|Sobel_c|, mag=sqrt(gx²+gy²)/3, rgb同值
//   mode 5=motionBlur  沿(cos a,sin a) ±ceil(radius)整数采样4通道平均, 越界skip
// 混合=filtered×sel+dst×(1-sel)(四通道, 同CPU applyToSelection/convolve语义;
// 旧API无channelMask语义); 边界/无计算像素输出dst原值。
cbuffer FilterCB : register(b0) {
    float4 fCtrl;   // x=mode, y=w, z=h, w=pad
    float4 fParam;  // x=p0(radius), y=p1(angle deg), z=hasClip, w=pad
};
Texture2D srcTex : register(t0);   // 层旧值(straight)
Texture2D clipTex : register(t1);  // 选区(A=强度)
SamplerState fSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    int2 px = (int2)i.pos.xy;
    int w = (int)fCtrl.y, h = (int)fCtrl.z;
    int mode = (int)fCtrl.x;
    float4 dst = srcTex.Load(int3(px, 0));
    float4 filtered = dst;
    bool inBorder = (px.x >= 1 && px.x < w - 1 && px.y >= 1 && px.y < h - 1);
    if (mode == 0) {
        filtered = float4(1.0 - dst.r, 1.0 - dst.g, 1.0 - dst.b, dst.a);
    } else if (mode == 1) {
        float g = dot(dst.rgb, float3(0.299, 0.587, 0.114));
        filtered = float4(g, g, g, dst.a);
    } else if (mode == 2) {
        filtered = float4(clamp(float3(
            0.393 * dst.r + 0.769 * dst.g + 0.189 * dst.b,
            0.349 * dst.r + 0.686 * dst.g + 0.168 * dst.b,
            0.272 * dst.r + 0.534 * dst.g + 0.131 * dst.b), 0.0, 1.0), dst.a);
    } else if (mode == 3) {
        if (!inBorder) return dst;   // CPU版边界1px不处理
        float k[9] = {-2, -1, 0, -1, 1, 1, 0, 1, 2};
        float3 acc = 0.0;
        int idx = 0;
        [unroll]
        for (int ky = -1; ky <= 1; ky++)
            [unroll]
            for (int kx = -1; kx <= 1; kx++) {
                float3 p = srcTex.Load(int3(px + int2(kx, ky), 0)).rgb;
                acc += p * k[idx++];
            }
        acc = clamp(acc + 128.0 / 255.0, 0.0, 1.0);   // bias128(255域)
        filtered = float4(acc, dst.a);
    } else if (mode == 4) {
        if (!inBorder) return dst;   // CPU版边界1px不处理
        float gx = 0.0, gy = 0.0;
        [unroll]
        for (int c = 0; c < 3; c++) {
            float sx =
                -srcTex.Load(int3(px + int2(-1, -1), 0))[c] + srcTex.Load(int3(px + int2(1, -1), 0))[c]
                - 2.0 * srcTex.Load(int3(px + int2(-1, 0), 0))[c] + 2.0 * srcTex.Load(int3(px + int2(1, 0), 0))[c]
                - srcTex.Load(int3(px + int2(-1, 1), 0))[c] + srcTex.Load(int3(px + int2(1, 1), 0))[c];
            float sy =
                -srcTex.Load(int3(px + int2(-1, -1), 0))[c] - 2.0 * srcTex.Load(int3(px + int2(0, -1), 0))[c] - srcTex.Load(int3(px + int2(1, -1), 0))[c]
                + srcTex.Load(int3(px + int2(-1, 1), 0))[c] + 2.0 * srcTex.Load(int3(px + int2(0, 1), 0))[c] + srcTex.Load(int3(px + int2(1, 1), 0))[c];
            gx += abs(sx);
            gy += abs(sy);
        }
        float mag = sqrt(gx * gx + gy * gy) / 3.0;
        filtered = float4(mag, mag, mag, dst.a);
    } else if (mode == 5) {
        float rad = fParam.y * 3.14159265 / 180.0;
        float dx = cos(rad), dy = sin(rad);
        int r = (int)ceil(fParam.x);
        float4 acc = 0.0;
        int cnt = 0;
        [loop]
        for (int t = -r; t <= r; t++) {
            int nx = (int)(px.x + dx * t), ny = (int)(px.y + dy * t);
            if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
            acc += srcTex.Load(int3(nx, ny, 0));
            cnt++;
        }
        filtered = acc / max((float)cnt, 1.0);
    }
    // 选区混合(四通道mix, 同CPU applyToSelection/convolve)
    float st = 1.0;
    if (fParam.z > 0.5) {
        float4 c = clipTex.SampleLevel(fSamp, i.uv, 0);
        st = c.a;
    }
    return filtered * st + dst * (1.0 - st);
}
