// 内置叶片按贴图槽取形态；花瓣和扩展网格仍使用自身的立体轮廓。
bool builtinLeaf(uint rawType, int variant) {
    return rawType == 0u && variant >= 0 && variant < 10;
}

struct LeafCurl {
    float tip, base, cup, bias, twist;
    float ripple, phase;
    bool fan;
};

LeafCurl sampleLeafCurl(int species, float seed) {
    // 累计百分位：轻弯、纵弓、两侧内卷、扭转，余量为叶尖回卷。
    // 后四项：纵弯、横卷、扭转倍率，叶缘起伏占半宽的比例。
    struct Profile { float4 cdf, scale; };
    static const Profile profiles[10] = {
        {float4(26, 61, 69, 94), float4(1.14, 1.10, 1.35, .018)}, // 柳
        {float4(38, 55, 83, 95), float4( .81,  .94,  .80, .060)}, // 枫
        {float4(32, 62, 81, 97), float4(1.02, 1.24, 1.04, .010)}, // 竹
        {float4(34, 54, 85, 93), float4( .90, 1.05,  .72, .044)}, // 梧桐
        {float4(62, 76, 93, 99), float4( .62,  .64,  .52, .014)}, // 常春藤
        {float4(43, 55, 87, 98), float4( .68,  .82,  .65, .042)}, // 银杏
        {float4(35, 57, 82, 95), float4( .86,  .95,  .86, .036)}, // 桑
        {float4(36, 63, 82, 94), float4( .96,  .98, 1.00, .023)}, // 樱桃
        {float4(28, 49, 79, 92), float4( .92, 1.10,  .94, .065)}, // 橡
        {float4(40, 62, 79, 96), float4( .90,  .90, 1.08, .031)}  // 桦
    };
    Profile p = profiles[species];

    // 只取出生种子。分开抽取形态、方向和各轴强度，VS 与触水 CS 共用。
    uint2 h = asuint(seed) ^ uint2(0x9e3779b9u, 0x85ebca6bu);
    h = (h ^ (h >> 16)) * 0x7feb352du;
    h = (h ^ (h >> 15)) * 0x846ca68bu;
    h ^= h >> 16;
    float pick = (h.x & 65535u) * (100.0 / 65536.0);
    float4 r = ((h.y >> uint4(0, 8, 16, 24)) & 255u) / 255.0;
    float3 dir = float3((h.x & 65536u) ? -1 : 1, (h.x & 131072u) ? -1 : 1,
                        (h.x & 262144u) ? -1 : 1);

    // 半叶弧的转角（弧度）。强卷集中在单一方向，避免同时收成碗状。
    float3 angles = pick < p.cdf.x ? float3(.20, .22, .10) :
                    pick < p.cdf.y ? float3(.82, .23, .12) :
                    pick < p.cdf.z ? float3(.22, 1.12, .13) :
                    pick < p.cdf.w ? float3(.28, .24, .57) :
                                     float3(1.82, .15, .06);
    angles *= dir * p.scale.xyz * lerp(.65, 1.2, r.xyz);
    LeafCurl c;
    c.tip = angles.x;
    c.base = angles.x * (pick >= p.cdf.w ? .08 : (h.x & 524288u) ? -.39 : .54);
    c.cup = angles.y;
    c.bias = (r.w - .5) * .85;
    c.twist = angles.z;
    c.ripple = p.scale.w * lerp(.5, 1.0, float((h.x >> 20) & 15u) / 15.0);
    c.phase = (h.x >> 24) * (6.2831853 / 256.0);
    c.fan = species == 5;
    return c;
}

// 从展开 UV 重建曲面，避免叠加基础网格的固定拱高。v=0 是叶尖，v=1 是叶柄。
float3 leafSurface(LeafCurl c, float shape, float2 uv, out float3 normal, out float3 tangent) {
    float w = clamp(shape, .1, 1.5);
    float x = uv.x * 2.0 - 1.0, y = uv.y * 2.0 - 1.0;
    float ky = y < 0.0 ? c.tip : c.base;
    float kx = c.cup * (x < 0.0 ? 1.0 - c.bias : 1.0 + c.bias);

    // 中脉和横截面各按弧长弯曲，左右半叶在中脉处共切线。
    float sy, cy, st, ct, sx, cx;
    sincos(ky * y, sy, cy);
    sincos(c.twist * y, st, ct);
    sincos(c.twist * y + kx * x, sx, cx);
    float lateral = w * (sx - st) / kx;
    float depth = w * (ct - cx) / kx;
    float3 spine = float3(0, sy, 1.0 - cy) / ky;
    float3 along = float3(0, cy, sy);
    float3 up = float3(0, -sy, cy);

    // 银杏褶纹向柄端收拢；其余叶片沿两侧叶缘起伏。
    float freqX = c.fan ? 14.0 + 6.0 * y : 2.5;
    float freqY = c.fan ? 6.0 * x : 7.5;
    float sw, cw;
    sincos(c.phase + freqX * x + (c.fan ? 0.0 : 7.5 * y), sw, cw);
    float envelope = x*x + (c.fan ? min(y, 0.0) * min(y, 0.0) : 0.0);
    float wave = c.ripple * envelope;
    float height = depth + w * wave * sw;

    // 曲面偏导同步生成切线和法线，触水路径仅消费位置。
    float dx = 2.0 * c.ripple * x * sw + wave * cw * freqX;
    float dy = (c.fan ? 2.0 * c.ripple * min(y, 0.0) * sw : 0.0) + wave * cw * freqY;
    float3 du = float3(cx, 0, 0) + up * (sx + dx);
    float3 dv = float3(-c.twist * depth, 0, 0) + along * (1.0 - ky * height)
              + up * (c.twist * lateral + w * dy);
    tangent = normalize(du);
    normal = normalize(cross(du, dv));
    return spine + float3(lateral, 0, 0) + up * height;
}
