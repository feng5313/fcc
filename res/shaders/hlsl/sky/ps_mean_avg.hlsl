
// ============================================================================
// ps_mean_avg.hlsl — 场景均值 GPU 归约 (#2316 风主令#10899: 功能路径零回读)
//
// 输入 t0 = ps_mean(内联) 渲染的 16×16 均值纹理 (显示空间 UNORM, 区域外 a=0);
// 输出 1×1 RT = R16G16F (sum=线性亮度和, cnt=有效计数) — 消费端 ps_sky.hlsl
// t13 Load, cnt>8 时 sum/cnt 生效 (逐式复现旧 CPU 统计: pow(2.2) sRGB解码/
// a=0 跳过/clamp 0.02-1.0), 否则回退 CB 默认亮度。
// 替代旧 staging CopyResource+Map(READ) 每 4s 同步排空 GPU 队列的回读。
// ============================================================================

Texture2D<float4> meanSrc : register(t0);

float4 main() : SV_Target {
    float sum = 0.0;
    float cnt = 0.0;
    [unroll] for (int y = 0; y < 16; y++) {
        [unroll] for (int x = 0; x < 16; x++) {
            float4 c = meanSrc.Load(int3(x, y, 0));
            if (c.a <= 0.0) continue;   // 图片区域外 (ps_mean 输出 a=0)
            // 存储值(sRGB编码) → 线性亮度 (与旧 CPU pow(p/255,2.2) 一致)
            sum += 0.2126 * pow(c.r, 2.2) + 0.7152 * pow(c.g, 2.2)
                 + 0.0722 * pow(c.b, 2.2);
            cnt += 1.0;
        }
    }
    return float4(sum, cnt, 0.0, 1.0);
}
