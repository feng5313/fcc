// 近场雨丝按图高 10 m 标定。厘米波低于世界波盒的采样间距，直接求波包。
float4 rainRandom(float3 cell) {
    float4 p = frac(cell.xyzz * float4(0.1031, 0.1030, 0.0973, 0.1099));
    p += dot(p, p.wzxy + 33.33);
    return frac((p.xxyz + p.yzzw) * p.zywx);
}

// 返回法线扰动 xy 和物理波高 m。只检查能覆盖本像素的四个相邻格。
float3 rainImpact(float2 uv) {
    const float pi = 3.14159265;
    const float rho = 1000.0, tension = 0.072;
    const float cellM = 0.48;
    float slope = (1.0 - oceanHorizon) * tan(0.5 * fovV);
    float sinPitch = max(slope * rsqrt(1.0 + slope * slope), 0.2);
    float2 scale = float2(aspect, rcp(sinPitch)) * (10.0 / cellM);
    float2 p = uv * scale;
    // 归一化降雨强度映射至 0~50 mm/h。Marshall–Palmer 谱按水滴体积加权。
    float rate = 50.0 * rainIntensity * sqrt(rainIntensity);
    float invLambda = pow(max(rate, 0.001), 0.21) / 4.1;
    float probability = 0.48 * sqrt(rate / 50.0);  // #3902风主令: 雨海洋波密度x3 (0.16→0.48)
    float3 wave = 0.0;
    [loop] for (int j = 0; j < 4; ++j) {
        float2 cell = floor(p - 0.5) + float2(j & 1, j >> 1);
        float tick = rainClock * 2.0 + rainRandom(float3(cell, 0.0)).w;
        float4 rnd = rainRandom(float3(cell, floor(tick) + 1.0));
        if (rnd.z >= probability) continue;
        float2 center = cell + rnd.xy;
        float2 deltaM = (p - center) * cellM;
        float r = length(deltaM);
        if (r >= 0.5 * cellM) continue;
        float2 hit = center / scale;
        if (any(hit < 0.0) || any(hit > 1.0) || maskTex.SampleLevel(sampMask, hit, 0).r < 0.5) continue;
        if (obstOn > 0.5 && obstTex.SampleLevel(sampMask, hit, 0).r > 0.5) continue;

        float4 u = rainRandom(float3(cell, floor(tick) + 917.0));
        float mm = clamp(-log(max(u.x * u.y * u.z * u.w, 1e-8)) * invLambda, 0.5, 5.5);
        float d = mm * 0.001;
        float v = 9.65 - 10.3 * exp(-0.6 * mm); // Atlas 终端速度 m/s
        float energy = rho * pi * d * d * d * v * v / 12.0;
        // 半球凹坑势能标度，宽度 w=直径；估计 1% 动能进入外传波。
        float w2 = 4.0 * sqrt(4.0 * energy / (rho * G_ACC * pi));
        float amp = sqrt(0.08 * energy / (pi * (rho * G_ACC * w2 + 6.0 * tension)));
        float k = 2.0 * rsqrt(w2);
        float cap = tension * k * k / rho;
        float omega = sqrt(k * (G_ACC + cap));
        float groupV = (G_ACC + 3.0 * cap) / (2.0 * omega);
        float age = frac(tick) * 0.5;
        float dr = r - groupV * age;
        float envelope = exp(-0.5 * dr * dr / w2 - 2e-6 * k * k * age)
                       * rsqrt(1.0 + r * k) * (1.0 - smoothstep(0.32, 0.5, age))
                       * (1.0 - smoothstep(0.18, 0.24, r));
        float sn, cs;
        sincos(k * r - omega * age, sn, cs);
        float h = amp * envelope;
        wave.z -= h * cs;
        float grad = h * (k * sn + (dr / w2 + 0.5 * k / (1.0 + r * k)) * cs);
        wave.xy += grad * deltaM / max(r, 0.001);
    }
    return float3(wave.xy * 5.0, wave.z);
}
