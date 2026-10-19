
    cbuffer AdjustCB : register(b0) {
        float4 p0;  // hdrExposure, hdrHighlight, hdrShadow, bcBrightness
        float4 p1;  // bcContrast, hslHue, hslSaturation, hslLightness
        float4 p2;  // levelsBlack, levelsWhite, levelsGamma, cbTemp
        float4 p3;  // cbTint, sharpenAmount, noiseAmount, vignetteAmount
        float4 p4;  // vignetteSize, imgW, imgH, filmAmount
        float4 p5;  // vintageAmount, scratchSeed, pad, pad
    };
    Texture2D srcTex : register(t0);
    SamplerState srcSamp : register(s0);

    struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

    // RGB <-> HSV (HSL)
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

    // 简单hash噪声
    float hash(float2 p) {
        return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453);
    }

    // 噪点hash函数 (必须在main外部定义, HLSL不支持嵌套函数)
    float iqhash(float2 p) {
        float2 p2 = fmod(p, float2(1024.0, 1024.0));
        return frac(sin(dot(p2, float2(127.1, 311.7)) +
            sin(dot(p2.yx, float2(269.5, 183.3))) * 0.5) * 43758.5453);
    }

    // 胶片晕光(Halation): 亮部光线穿透乳剂层在片基反射回红橙渗光 —
    // 24点黄金角螺旋采样亮部(阈值0.60), 中心权重高, 半径达3%UV
    float3 halationGlow(float2 uv) {
        float3 acc = float3(0.0, 0.0, 0.0);
        const float GA = 2.39996323;
        const float R = 0.030;
        [unroll] for (int i = 0; i < 24; i++) {
            float fi = (float)i;
            float r = R * sqrt((fi + 0.5) / 24.0);
            float ang = GA * fi;
            float2 off = float2(cos(ang), sin(ang)) * r;
            float3 sc = srcTex.Sample(srcSamp, uv + off).rgb;
            float lum = dot(sc, float3(0.299, 0.587, 0.114));
            float bp = saturate((lum - 0.60) / 0.40);   // 亮部提取
            acc += sc * (bp * bp) * (1.0 - 0.6 * r / R); // 亮部²×中心衰减
        }
        return acc * (4.0 / 24.0);  // 归一化+增益
    }

    float4 main(PS_IN i) : SV_Target {
        float4 col = srcTex.Sample(srcSamp, i.uv);
        float a = col.a;

        float exposure = p0.x;
        float highlight = p0.y;
        float shadow = p0.z;
        float brightness = p0.w;
        float contrast = p1.x;
        float hueShift = p1.y;
        float sat = p1.z;
        float lightness = p1.w;
        float levelsBlack = p2.x;
        float levelsWhite = p2.y;
        float levelsGamma = p2.z;
        float cbTemp = p2.w;
        float cbTint = p3.x;
        float sharpenAmt = p3.y;
        float noiseAmt = p3.z;
        float vignetteAmt = p3.w;
        float vignetteSize = p4.x;
        float imgW = p4.y;
        float imgH = p4.z;
        float filmAmt = p4.w;
        float vintageAmt = p5.x;
        float scratchSeed = p5.y;

        float3 rgb = col.rgb;

        // 1. HDR 曝光
        if (exposure != 0.0) {
            rgb *= pow(2.0, exposure);
        }
        // HDR 高光恢复
        if (highlight > 0.0) {
            float hlAmt = highlight / 100.0;
            [unroll] for (int c = 0; c < 3; c++) {
                float lum = rgb[c];
                if (lum > 0.5) {
                    float f = 1.0 - hlAmt * (lum - 0.5) * 1.5;
                    rgb[c] *= clamp(f, 0.3, 1.0);
                }
            }
        }
        // HDR 阴影恢复
        if (shadow > 0.0) {
            float shAmt = shadow / 100.0;
            [unroll] for (int c = 0; c < 3; c++) {
                float lum = rgb[c];
                if (lum < 0.5) {
                    float f = 1.0 + shAmt * (0.5 - lum) * 1.5;
                    rgb[c] *= clamp(f, 1.0, 3.0);
                }
            }
        }

        // 2. 亮度/对比度
        if (brightness != 0.0) {
            rgb += brightness / 100.0;
        }
        if (contrast != 0.0) {
            float cf = (contrast + 100.0) / 100.0;
            rgb = (rgb - 0.5) * cf + 0.5;
        }

        // 3. HSL (色相/饱和度/明度)
        if (hueShift != 0.0 || sat != 0.0 || lightness != 0.0) {
            float3 hsl = rgb2hsl(rgb);
            hsl.x = fmod(hsl.x + hueShift / 360.0 + 1.0, 1.0);
            hsl.y = clamp(hsl.y + sat / 100.0, 0.0, 1.0);
            hsl.z = clamp(hsl.z + lightness / 100.0, 0.0, 1.0);
            rgb = hsl2rgb(hsl.x, hsl.y, hsl.z);
        }

        // 4. 色阶
        float lRange = levelsWhite - levelsBlack;
        if (lRange > 1.0) {
            float ig = 1.0 / max(levelsGamma, 0.01);
            [unroll] for (int c2 = 0; c2 < 3; c2++) {
                float v = (rgb[c2] * 255.0 - levelsBlack) / lRange;
                v = clamp(v, 0.0, 1.0);
                v = pow(v, ig);
                rgb[c2] = v;
            }
        }

        // 5. 色彩平衡
        if (cbTemp != 0.0) {
            rgb.r = clamp(rgb.r + cbTemp / 255.0, 0.0, 1.0);
            rgb.b = clamp(rgb.b - cbTemp / 255.0, 0.0, 1.0);
        }
        if (cbTint != 0.0) {
            rgb.g = clamp(rgb.g + cbTint / 255.0, 0.0, 1.0);
        }

        // 6. 锐化 (unsharp mask: 增强原始图像高频信息, 叠加到调整后结果)
        // CPU内核 {-amt,1+4*amt,-amt} 等价于: center + 4*amt*(center - avg4邻居)
        if (sharpenAmt > 0.001) {
            float2 px = float2(1.0 / imgW, 1.0 / imgH);
            float3 origCenter = srcTex.Sample(srcSamp, i.uv).rgb;
            float3 origBlur = (srcTex.Sample(srcSamp, i.uv + float2(px.x, 0)).rgb +
                              srcTex.Sample(srcSamp, i.uv - float2(px.x, 0)).rgb +
                              srcTex.Sample(srcSamp, i.uv + float2(0, px.y)).rgb +
                              srcTex.Sample(srcSamp, i.uv - float2(0, px.y)).rgb) * 0.25;
            float3 highFreq = origCenter - origBlur;
            rgb += highFreq * sharpenAmt * 4.0;
        }

        // 6.5 胶片效果 (彩色负片Portra风格, 与CPU filmEffect一致):
        // 通道串扰(乳剂渗透签名)→特征密度曲线(趾部/肩部/S对比)→分离色调→Halation
        // (风主要求: 不加噪点, 不降饱和度)
        if (filmAmt > 0.001) {
            // 1. 通道串扰矩阵: 模拟乳剂层对R/G/B的相互渗透(行和=1保持白平衡中性) —
            //    R受G正串扰/B负串扰→肤色暖调; B被R/G渗透→蓝区青染。饱和度工具无法产生此特征
            float3 xtalk = float3(
                dot(rgb, float3(0.96, 0.10, -0.06)),
                dot(rgb, float3(0.02, 0.95, 0.03)),
                dot(rgb, float3(0.02, 0.09, 0.89)));
            rgb = lerp(rgb, saturate(xtalk), filmAmt);
            // 2. 胶片特征密度曲线: 中间调S对比 + 趾部上浮(褪色负片底) + 肩部软滚降(高光不过曝)
            float sc = rgb * rgb * (3.0 - 2.0 * rgb);           // S对比
            rgb = lerp(rgb, sc, 0.5 * filmAmt);
            float toeMask = smoothstep(0.30, 0.0, rgb);          // 暗部区域
            rgb = lerp(rgb, 0.05 + 0.95 * rgb, toeMask * 0.85 * filmAmt);
            float shMask = smoothstep(0.62, 1.0, rgb);           // 亮部区域
            rgb = lerp(rgb, 0.42 + 0.54 * rgb, shMask * 0.8 * filmAmt); // y=1→0.96
            // 3. 分离色调: 阴影偏青蓝, 高光偏琥珀 (量级真实可感)
            float lum = dot(rgb, float3(0.299, 0.587, 0.114));
            float shW = smoothstep(0.55, 0.0, lum);
            float hlW = smoothstep(0.45, 1.0, lum);
            rgb += (float3(0.00, 0.03, 0.07) * shW + float3(0.10, 0.045, -0.02) * hlW) * filmAmt;
            // 4. Halation卤化晕光: 亮部红橙渗光 (胶片最显著的光学签名)
            rgb += halationGlow(i.uv) * (filmAmt * float3(1.0, 0.42, 0.22) * 0.55);
        }
        // 6.6 复古效果 (老照片/交叉冲洗, 与CPU vintageEffect一致):
        // 交叉冲洗曲线(蓝压碎/红绿中间调提升)→暗部黄变(相纸老化)→sepia泛黄→褪色
        // (风主要求: 不加噪点/不降饱和度/不带暗角/不带暖调—这些由对应滑杆实现)
        if (vintageAmt > 0.001) {
            // 1. 交叉冲洗(per-channel特征曲线): 红绿中间调提升, 蓝通道压碎带黄偏
            float mr = rgb.r * (1.0 - rgb.r) * 4.0;   // 中间调权重(两端归零)
            float mg = rgb.g * (1.0 - rgb.g) * 4.0;
            float mb = rgb.b * (1.0 - rgb.b) * 4.0;
            rgb.r += (0.06 + 0.05 * mr) * vintageAmt;
            rgb.g += (0.03 + 0.04 * mg) * vintageAmt;
            rgb.b += (-0.10 * mb - 0.06 * (1.0 - mb) * rgb.b) * vintageAmt;
            // 2. 暗部黄变: 老相纸乳剂老化发黄 (越黑越黄)
            float lum = dot(saturate(rgb), float3(0.299, 0.587, 0.114));
            float blackW = 1.0 - lum;
            rgb += float3(0.09, 0.07, 0.03) * (blackW * blackW) * vintageAmt;
            // 3. sepia矩阵泛黄加强
            float3 sepia = float3(
                dot(rgb, float3(0.393, 0.769, 0.189)),
                dot(rgb, float3(0.349, 0.686, 0.168)),
                dot(rgb, float3(0.272, 0.534, 0.131)));
            rgb = lerp(rgb, saturate(sepia), 0.65 * vintageAmt);
            // 4. 褪色: 黑位大幅上浮+白场下压 (老照片签名特征)
            rgb = rgb * (1.0 - 0.28 * vintageAmt) + 0.10 * vintageAmt;
        }

        // 6.7 复古随机损伤: 白色细划痕(短段微斜1px) + 小霉斑(不规则斑点) —
        // 每图种子驱动(不同图不同/会话稳定), 数量∝vintageAmt
        if (vintageAmt > 0.001 && scratchSeed > 0.0) {
            float2 ppx = float2(i.pos.x, i.pos.y);
            // -- 白色细小划痕: 最多84条∝amt(数量按强度递减); 每条=短划(长3%~18%H,
            //    长度∝amt按强度递减, 任意方向, 半宽0.5px, 亮度柔)
            int nScr = (int)floor(saturate(vintageAmt) * 84.0 + 0.001);
            [loop] for (int i = 0; i < 84; i++) {
                if (i >= nScr) break;
                float fi = (float)i;
                float hx = iqhash(float2(scratchSeed + fi * 17.31, 3.7));
                float hy = iqhash(float2(scratchSeed + fi * 29.7, 8.1));
                float hl = iqhash(float2(scratchSeed + fi * 41.9, 5.3));
                float ha = iqhash(float2(scratchSeed + fi * 57.1, 9.7));
                float hb = iqhash(float2(scratchSeed + fi * 73.3, 2.9));
                float2 sa = float2(hx * imgW, hy * imgH);
                float ang = ha * 6.2832;
                float2 sb = sa + float2(cos(ang), sin(ang)) *
                    ((0.03 + 0.15 * hl) * imgH * saturate(vintageAmt)); // 长度∝amt(按强度递减)
                float2 pa = ppx - sa, ba = sb - sa;
                float t = saturate(dot(pa, ba) / max(dot(ba, ba), 1.0));
                float d = length(pa - ba * t);
                float w = 0.5;                       // 半宽0.5px = 1px细线
                if (d < w) {
                    rgb += (0.06 + 0.16 * hb) * (1.0 - d / w) * vintageAmt; // 亮度0.06~0.22
                }
            }
            // -- 小霉斑: 最多5个, 可见数=floor(amt*5); 半径1.5~6px, 边缘不规则, 深褐/浅白两型
            int nSpot = (int)floor(saturate(vintageAmt) * 5.0 + 0.001);
            [loop] for (int j = 0; j < 5; j++) {
                if (j >= nSpot) break;
                float fj = (float)j;
                float cx = iqhash(float2(scratchSeed * 1.13 + fj * 23.7, 41.3)) * imgW;
                float cy = iqhash(float2(scratchSeed * 1.13 + fj * 37.9, 47.1)) * imgH;
                float cr = iqhash(float2(scratchSeed * 1.13 + fj * 51.1, 13.9));
                float ct = iqhash(float2(scratchSeed * 1.13 + fj * 67.3, 19.3));
                float rad = 1.5 + 4.5 * cr;
                // 边缘不规则: 像素级hash扰动半径
                float ir = 0.8 + 0.5 * iqhash(ppx * 0.9 + scratchSeed);
                float d = length(ppx - float2(cx, cy)) / (rad * ir);
                float spot = smoothstep(1.0, 0.55, d);
                if (spot > 0.001) {
                    float lum = dot(rgb, float3(0.299, 0.587, 0.114));
                    float3 moldC = (ct < 0.5) ? float3(0.32, 0.27, 0.19) * (0.4 + 0.8 * lum)
                                              : float3(0.90, 0.87, 0.80) * (0.6 + 0.5 * lum);
                    rgb = lerp(rgb, moldC, spot * 0.6 * vintageAmt);
                }
            }
        }

        // 7. 胶片噪点 (真实胶片效果: 基于亮度增强暗部噪点, 高斯分布, RGB独立)
        if (noiseAmt > 0.001) {
            // 使用整数像素坐标做hash, 避免float精度问题导致斜条纹
            float px = floor(i.pos.x);
            float py = floor(i.pos.y);
            // 暗部噪声增强: lum越低, 噪点越明显 (模拟胶片ISO噪声)
            float lum = dot(rgb, float3(0.299, 0.587, 0.114));
            float darkBoost = 1.0 + (1.0 - lum) * 0.8;
            // 高斯近似 (3次uniform求和→更接近高斯分布)
            float strength = noiseAmt * darkBoost * 0.35;
            float nr = (iqhash(float2(px+31.7, py)) + iqhash(float2(px, py+48.9)) + iqhash(float2(px+7.3, py+22.1)) - 1.5) * strength;
            float ng = (iqhash(float2(px+73.2, py+5.0)) + iqhash(float2(px+1.0, py+91.5)) + iqhash(float2(px+44.0, py+33.0)) - 1.5) * strength;
            float nb = (iqhash(float2(px+12.4, py+88.0)) + iqhash(float2(px+99.0, py+65.8)) + iqhash(float2(px+55.0, py+11.0)) - 1.5) * strength;
            rgb.r += nr; rgb.g += ng; rgb.b += nb;
        }

        // 8. 暗角: vignetteSize=0时无暗角, 越大暗角越强/范围越大
        if (vignetteAmt > 0.001) {
            float2 d = i.uv - 0.5;
            float maxDiag = length(float2(0.5, 0.5));
            float dist = length(d) / maxDiag; // 0=center, 1=corner
            // vignetteSize越大, 暗角起始位置越往中心延伸; vignetteAmt是基础强度
            float v = 1.0 - smoothstep(max(0.001, 1.0 - vignetteSize), 1.0, dist) * vignetteAmt;
            rgb *= v;
        }

        rgb = clamp(rgb, 0.0, 1.0);
        return float4(rgb, a);
    }
