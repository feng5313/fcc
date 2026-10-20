// ============================================================================
// 自动匹配轮廓 — 语义先验打分 pass (#2272 数据驱动改造①): 类别知识硬编码
// (lightcraft天空启发式+经典肤色/植被/水面色域) → texScore, 作为最终融合
// 分数的先验项。种子统计(cs_seed_stats)回读本纹理做加权直方图。
// ============================================================================
cbuffer CB : register(b0) {
    uint  gW;
    uint  gH;
    uint  gDir;
    uint  gUseHsv;
    float gTol2;
    float gHueW;
    float gSatW;
    float gValW;
    float gHsvSum;
    float gSigma2;
    uint  gSemantic; // 类别: ObjectKind (水面1/天空2/人脸6/树林7/草地8)
    float gSemThresh;
    uint  gSeedX;
    uint  gSeedY;
    uint  gCap;
    uint  gCount;
};

Texture2D<uint4>    gRgba  : register(t0); // R8G8B8A8_UINT (0-255字节)
RWTexture2D<float>  gScore : register(u0); // R32_FLOAT 先验分数输出

float smooth01(float a, float b, float x) {
    float t = saturate((x - a) / (b - a));
    return t * t * (3.0 - 2.0 * t);
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= gW || tid.y >= gH) return;
    int2 p = int2(tid.x, tid.y);
    float score = 0.0;

    uint4 c4 = gRgba[p];
    float3 c = c4.xyz / 255.0;
    float mx = max(c.r, max(c.g, c.b));
    float mn = min(c.r, min(c.g, c.b));
    float d = mx - mn;
    float v = mx;                                 // HSV V
    float s = mx > 1e-4 ? d / mx : 0.0;           // HSV S
    float h = 0.0;                                // HSV H (0-360)
    if (d > 1e-6) {
        if (mx == c.r)      h = 60.0 * fmod((c.g - c.b) / d, 6.0);
        else if (mx == c.g) h = 60.0 * ((c.b - c.r) / d + 2.0);
        else                h = 60.0 * ((c.r - c.g) / d + 4.0);
        if (h < 0.0) h += 360.0;
    }
    float luma = dot(c, float3(0.299, 0.587, 0.114));

    // 局部纹理度: 3×3 亮度标准差 (天空/皮肤平坦, 树冠粗糙)
    float lsum = 0.0, l2sum = 0.0;
    [unroll]
    for (int j = -1; j <= 1; j++) {
        [unroll]
        for (int i = -1; i <= 1; i++) {
            int2 q = clamp(p + int2(i, j), int2(0, 0), int2(gW - 1, gH - 1));
            float3 cq = gRgba[q].xyz / 255.0;
            float l = dot(cq, float3(0.299, 0.587, 0.114));
            lsum += l;
            l2sum += l * l;
        }
    }
    float lmean = lsum / 9.0;
    float tex = sqrt(max(l2sum / 9.0 - lmean * lmean, 0.0));

    if (gSemantic == 2) {              // ---- 天空 ----
        float blue = max(c.b - c.r, 0.0) / max(c.b, 1e-4);
        float blueScore = smooth01(0.02, 0.30, blue);
        // 黄昏/阴天暗天空+暗雨云入场: luma下限0.28(暗岩石0.15-0.25由
        // flat纹理项压制, 雨云平坦不受影响)
        float grayScore = smooth01(0.28, 0.55, luma) *
                          (1.0 - smooth01(0.10, 0.30, s));   // 阴天/雾霾高亮低饱和
        float app = 0.4 + 0.6 * max(blueScore,
                                    max(grayScore, 0.85 * smooth01(0.40, 0.62, luma)));
        // 云絮纹理属天空正常特征(白云tex 0.02-0.06): 惩罚带宽0.015-0.055
        // →0.05-0.15, 仅真3D结构(树冠/山脊0.1+)被压 — 白云=天空的一部分
        float flat = 1.0 - smooth01(0.05, 0.15, tex);
        // luma门0.22起(暗岩石0.15-0.2死, 黄昏暗天空0.35+入场)
        // topPrior带宽0.12-0.45: 天空带下界≈0.25(山脊线), 谷底平原/雾
        // (y0.3+, 数据与云同分布: 亮+低饱和)由位置硬区分
        float topPrior = 1.0 - smooth01(0.12, 0.45, tid.y / (float)gH);
        score = smooth01(0.22, 0.34, luma) * app * flat * (0.7 + 0.3 * topPrior);
    } else if (gSemantic == 1) {       // ---- 水面 ----
        float hueScore = smooth01(130.0, 155.0, h) * (1.0 - smooth01(250.0, 275.0, h));
        float satScore = smooth01(0.06, 0.18, s) * (1.0 - smooth01(0.80, 0.95, s));
        float lumScore = smooth01(0.06, 0.16, v) * (1.0 - smooth01(0.85, 0.97, v));
        float flat = 1.0 - smooth01(0.025, 0.08, tex);
        float blueBias = smooth01(-0.03, 0.06, c.b - c.g);
        // 微纹理判据(#10694去限距后防海→天蔓延): 水面有波纹/反光扰动
        // (tex 0.004+), 天空完美平坦(tex≈0) — 极平像素压至0.35倍
        float ripple = 0.35 + 0.65 * smooth01(0.003, 0.012, tex);
        score = hueScore * satScore * lumScore *
                (0.45 + 0.55 * flat) * (0.55 + 0.45 * blueBias) * ripple;
    } else if (gSemantic == 7) {       // ---- 树林 ----
        // 绿色主带宽域(70°起步,165°止): 树冠绿实际80~140°, 斜坡过窄会
        // 压低真实树冠pr(wand种子/生长全被卡); 阴影树冠v上限放宽到0.88
        float hueScore = smooth01(70.0, 82.0, h) * (1.0 - smooth01(165.0, 190.0, h));
        float lumScore = smooth01(0.03, 0.07, v) *
                         (1.0 - smooth01(0.72, 0.88, v));
        float satScore = smooth01(0.08, 0.18, s);
        float busy = smooth01(0.015, 0.05, tex);
        score = hueScore * lumScore * satScore * (0.8 + 0.2 * busy);
    } else if (gSemantic == 8) {       // ---- 草地 ----
        // 黄绿→纯绿带(色相<100°区分深绿树林), 含阴影草坡; 纹理仅轻加权。
        // hue底座0.25: 金黄秋草/枯黄草甸(用户线框分布会接管精确色域)仍保
        // 先验入场券, 不被硬拒
        float hueScore = 0.25 + 0.75 * smooth01(42.0, 58.0, h) *
                                 (1.0 - smooth01(100.0, 118.0, h));
        // 青绿带(118-200°)阴影草半票0.55: 晨光/逆光草坡阴影侧色相漂移
        // 至青绿, 与绿草同类 — 底座0.25×greenDom0.5会让整片阴影草断链
        hueScore = max(hueScore, 0.55 * smooth01(110.0, 132.0, h) *
                                       (1.0 - smooth01(185.0, 205.0, h)));
        float lumScore = smooth01(0.06, 0.15, v); // 黄昏暗草入场(v0.06+): 下限0.15→0.06
        float satScore = smooth01(0.12, 0.25, s);
        // 青绿带(hue135-185°)半票: 黄昏河面倒影+草混合区不硬拒
        // (g<b的倒影水色保0.5底票, 天空hue200+不受影响)
        float greenDom = smooth01(-0.06, 0.02, c.g - max(c.r, c.b));
        greenDom = max(greenDom, 0.5 * smooth01(135.0, 145.0, h) *
                                   (1.0 - smooth01(170.0, 185.0, h)));
        // 晨光/逆光阴影草坡呈蓝青调(g<b但g-r仍正, hue 150-200°):
        // g-r判据保底半票 — 否则整片阴影草地prior=0断链
        greenDom = max(greenDom, 0.5 * smooth01(-0.02, 0.05, c.g - c.r));
        float med = 1.0 - smooth01(0.08, 0.16, tex);
        score = hueScore * lumScore * satScore * greenDom * (0.7 + 0.3 * med);
    } else if (gSemantic == 6) {       // ---- 人脸 ----
        float cb = -0.169 * c4.x - 0.331 * c4.y + 0.5 * c4.z + 128.0;
        float cr = 0.5 * c4.x - 0.419 * c4.y - 0.081 * c4.z + 128.0;
        float env = smooth01(74.0, 80.0, cb) * (1.0 - smooth01(124.0, 132.0, cb)) *
                    smooth01(130.0, 137.0, cr) * (1.0 - smooth01(168.0, 177.0, cr));
        float rgbRule = smooth01(0.01, 0.08, c.r - c.g) *
                        smooth01(-0.02, 0.04, c.g - c.b) *
                        smooth01(0.0, 0.05, c.r - c.b);
        float lum = smooth01(0.12, 0.22, luma) *
                    (1.0 - smooth01(0.93, 0.985, luma));
        float skinFlat = 1.0 - smooth01(0.045, 0.12, tex);
        score = env * (0.45 + 0.55 * rgbRule) * lum * (0.55 + 0.45 * skinFlat);
    }

    gScore[p] = score;
}
