// ============================================================================
// fcc DX11 渲染后端 — render::Backend 实现
// D3D11 HLSL 着色器, 纹理/网格管理, 预乘 Alpha 混合
// ============================================================================
#include "render_backend.h"

#ifdef FCC_USE_DX11

#include "dx11_context.h"
#include "log.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>
#include <vector>
#include <unordered_map>

namespace render {

// MSAA resolve标志: drawInvertCursor已执行resolve, dx11Present应跳过
bool s_cursorAlreadyResolved = false;

Backend* g_backend = nullptr;

// HLSL 着色器源码
// 顶点着色器: 支持从compute shader输出缓冲读取变形位置
// 当g_DeformEnabled=1时, 使用StructuredBuffer中的位置替换原始位置
static const char* kVS = R"(
cbuffer Constants : register(b0) { float4x4 uMVP; };
cbuffer DeformCB : register(b1) { uint g_DeformEnabled; uint g_VertexCount; float2 g_pad; };
StructuredBuffer<float4> g_DeformBuffer : register(t0);
struct VS_IN { float3 pos : POSITION; float2 uv : TEXCOORD0; };
struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VS_OUT main(VS_IN i, uint vid : SV_VertexID) {
    VS_OUT o;
    float2 xy = i.pos.xy;
    if (g_DeformEnabled != 0 && vid < g_VertexCount) {
        float4 def = g_DeformBuffer[vid];
        xy = def.xy;
    }
    o.pos = mul(uMVP, float4(xy, 0, 1));
    o.uv = i.uv;
    return o;
}
)";

static const char* kPS = R"(
Texture2D uTex : register(t0);
SamplerState uSamp : register(s0);
cbuffer PSConst : register(b0) { 
    float uAlpha; float2 uShadowPad; float uShadowOpacity; 
    float uForceOpaque; float uCheckerMode; float2 uCheckerScale;
};
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PS_IN i) : SV_Target {
    float2 mn = uShadowPad; float2 mx = float2(1,1) - uShadowPad;
    bool in_ = (i.uv.x>=mn.x && i.uv.x<=mx.x && i.uv.y>=mn.y && i.uv.y<=mx.y);
    if (in_) {
        float2 tu = (i.uv - mn) / max(mx - mn, float2(0.0001,0.0001));
        if (uCheckerMode > 0.5f) {
            // GPU直接计算棋盘格: 每格uCheckerScale个纹理像素
            float2 c = floor(tu * uCheckerScale);
            float checker = fmod(c.x + c.y, 2.0);
            float g = lerp(102.0/255.0, 153.0/255.0, checker);
            float a = uAlpha;
            return float4(g, g, g, a);
        }
        float4 c = uTex.Sample(uSamp, tu);
        float a = (uForceOpaque > 0.5) ? uAlpha : c.a * uAlpha;
        return float4(c.rgb * a, a);
    } else {
        float dx=0,dy=0;
        if(i.uv.x<mn.x) dx=(mn.x-i.uv.x)/max(uShadowPad.x,0.0001);
        else if(i.uv.x>mx.x) dx=(i.uv.x-mx.x)/max(uShadowPad.x,0.0001);
        if(i.uv.y<mn.y) dy=(mn.y-i.uv.y)/max(uShadowPad.y,0.0001);
        else if(i.uv.y>mx.y) dy=(i.uv.y-mx.y)/max(uShadowPad.y,0.0001);
        float d=sqrt(dx*dx+dy*dy);
        float s=uShadowOpacity*exp(-4.0*d*d)*(1.0-smoothstep(0.85,1.0,d));
        return float4(0,0,0,s*uAlpha);
    }
}
)";

// DX11 纹理池
struct DX11Tex { ID3D11Texture2D* tex=nullptr; ID3D11ShaderResourceView* srv=nullptr; int w=0,h=0; bool dynamic=false; };
std::unordered_map<uint32_t, DX11Tex> g_dx11Textures;
uint32_t g_nextTexId = 1;

// ── #7702: 延迟纹理销毁(帧内安全) ──
// ImGui draw data 本帧录制后引用SRV裸指针; 在ImGui frame内(UI回调/插件render)
// 销毁纹理时, Present前驱动仍会解引用这些SRV → NVIDIA驱动AV(nvwgf2umx 0x300fba)。
// 方案: destroyTexture将对象移入retire队列, 下一帧beginFrame(上一帧已Present
// 完毕, 所有GPU引用已解除)再真正Release。两代队列保证至少隔一帧。
static std::vector<DX11Tex> g_texRetireNow;   // 待释放(下一帧flush)
static std::vector<DX11Tex> g_texRetirePrev;  // 上一代(本帧flush后清空)
void dx11FlushRetiredTextures() {
    // 两代轮换: 当前帧释放的是"上上帧"retire的对象 — 确保隔帧
    for (auto& t : g_texRetirePrev) { SAFE_RELEASE(t.srv); SAFE_RELEASE(t.tex); }
    g_texRetirePrev.clear();
    g_texRetirePrev.swap(g_texRetireNow);
}

// Krita-style dab brush shaders
static const char* kBrushVSSrc = R"(
    cbuffer BrushCB : register(b0) {
        float4 brushParams;
        float4 brushColor;
        float4 brushDim;
        float4 brushPad;
    };
    struct VS_IN { float2 pos : POSITION; float2 corner : TEXCOORD0; float dabSeed : TEXCOORD1; };
    struct VS_OUT { float4 pos : SV_POSITION; float2 corner : TEXCOORD0; float dabSeed : TEXCOORD1; };
    VS_OUT main(VS_IN i) {
        VS_OUT o;
        float2 ndc;
        ndc.x = i.pos.x * brushDim.z * 2.0 - 1.0;
        ndc.y = -(i.pos.y * brushDim.w * 2.0 - 1.0);
        o.pos = float4(ndc, 0, 1);
        o.corner = i.corner;
        o.dabSeed = i.dabSeed;
        return o;
    }
)";

static const char* kBrushPSSrc = R"(
    cbuffer BrushCB : register(b0) {
        float4 brushParams;   // radius, hardness, opacity, blendMode
        float4 brushColor;    // r, g, b, unused
        float4 brushDim;      // texW, texH, invTexW, invTexH
        float4 brushPad;      // hasSelection, shape, frameSeed, pad3
    };
    Texture2D selTex : register(t0);
    SamplerState selSamp : register(s0);
    struct PS_IN { float4 pos : SV_POSITION; float2 corner : TEXCOORD0; float dabSeed : TEXCOORD1; };
    // smoothstep helper (与CPU paintDot完全一致)
    float smoothFade(float m, float innerR, float r) {
        if (m <= innerR) return 1.0;
        if (m >= r) return 0.0;
        float invSoft = 1.0 / max(r - innerR, 0.1);
        float t = (m - innerR) * invSoft;
        return max(0.0, 1.0 - t * t * (3.0 - 2.0 * t));
    }

    float4 main(PS_IN i) : SV_Target {
        // corner是[-1,1]归一化quad坐标, quad物理尺寸 = 2*(r+1)像素
        // 像素偏移(与CPU paintDot的dx,dy完全一致):
        float r = brushParams.x;          // brush radius in pixels
        float hardness = brushParams.y;
        float opacity = brushParams.z;
        int shape = (int)brushPad.y;
        float pdx = i.corner.x * (r * 2.0);  // 像素偏移x (quad half-size = 2r)
        float pdy = i.corner.y * (r * 2.0);  // 像素偏移y
        float pixelDist = sqrt(pdx*pdx + pdy*pdy);
        float innerR = r * hardness;

        // 每个shape完全独立计算alpha (精确匹配CPU brushShapeStrength)
        // shape 0=圆形 1=斜条 2=喷枪 3=粉笔
        float alpha;
        if (shape == 0) {
            // 圆形 (CPU default分支)
            alpha = smoothFade(pixelDist, innerR, r);
        } else if (shape == 1) {
            // 斜条 (CPU case 1): 45度旋转矩形, 长轴=r, 短轴=r*0.35
            float c45 = 0.7071, s45 = 0.7071;
            float lx = -pdx*c45 + pdy*s45;
            float ly = pdx*s45 + pdy*c45;
            float nx = abs(lx) / r;        // 归一化长轴
            float ny = abs(ly) / (r*0.35); // 归一化短轴
            float m = max(nx, ny) * r;
            alpha = smoothFade(m, innerR, r);
        } else if (shape == 2) {
            // 喷枪: 颗粒状喷洒 — per-dab种子使重叠dab颗粒互补
            // hardness控制基础密度: 0.15(稀疏) ~ 0.7(密集)
            // 边界平滑过渡: r以内正常密度, r到2r之间density平滑降到0
            float sigma = r * 0.4;
            float nd = pixelDist / sigma;
            float gauss = exp(-0.5 * nd * nd);
            float density = gauss * lerp(0.15, 0.7, hardness);
            // 平滑边缘衰减: pixelDist在[r, 2r]区间线性降到0, >2r直接discard
            if (pixelDist > r * 2.0) discard;
            float edgeFade = saturate(1.0 - (pixelDist - r) / r);
            density *= edgeFade;
            // 用像素坐标 + per-dab种子 做hash → 每个dab独立的颗粒图案, 重叠dab互相填补
            uint ix = (uint)i.pos.x;
            uint iy = (uint)i.pos.y;
            uint seed = (uint)i.dabSeed;
            uint h = ix * 374761393u + iy * 668265263u + seed * 1442695040u;
            h = (h ^ (h >> 13)) * 1274126177u;
            float rnd = float(h & 0xFFFF) / 65535.0;
            if (rnd > density) discard;
            alpha = 0.12;
        } else if (shape == 3) {
            // 粉笔: per-stroke种子discard + MAX blend
            // density=hardness: h=0→0%保留, h=1→100%保留
            // hash包含dabSeed: 不同笔画/图层的颗粒图案不同 → 合并时叠加效果
            // 同一笔画内dabSeed相同(由CPU统一设置) → 重叠dab不互相填补 → 颗粒感保持
            if (pixelDist > r) discard;
            float base = smoothFade(pixelDist, innerR, r);
            float density = hardness;
            uint ix = (uint)i.pos.x;
            uint iy = (uint)i.pos.y;
            uint seed = (uint)i.dabSeed;
            uint h = ix * 374761393u + iy * 668265263u + seed * 1442695040u;
            h = (h ^ (h >> 13)) * 1274126177u;
            float rnd = float(h & 0xFFFF) / 65535.0;
            if (rnd > density) discard;
            alpha = base;
        } else {
            alpha = smoothFade(pixelDist, innerR, r);
        }

        alpha *= opacity;
        // selection mask
        if (brushPad.x > 0.5) {
            float2 uv = i.pos.xy * float2(brushDim.z, brushDim.w);
            float selStrength = selTex.Sample(selSamp, uv).a;
            alpha *= selStrength;
        }
        if (alpha < 0.003) discard;
        return float4(brushColor.rgb, alpha);
    }
)";

// ============================================================================
// GPU 调光调色/滤镜 Shaders
// ============================================================================

// 全屏quad顶点着色器: 4顶点覆盖整个NDC空间
static const char* kAdjustVSSrc = R"(
    struct VS_IN { float2 pos : POSITION; float2 uv : TEXCOORD0; };
    struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
    VS_OUT main(VS_IN i) {
        VS_OUT o;
        o.pos = float4(i.pos, 0, 1);
        o.uv = i.uv;
        return o;
    }
)";

// 调光调色像素着色器: HDR/亮度对比度/HSL/色阶/色彩平衡/锐化/噪点/暗角
// 所有操作按顺序应用，单pass完成 (模糊除外)
static const char* kAdjustPSSrc = R"(
    cbuffer AdjustCB : register(b0) {
        float4 p0;  // hdrExposure, hdrHighlight, hdrShadow, bcBrightness
        float4 p1;  // bcContrast, hslHue, hslSaturation, hslLightness
        float4 p2;  // levelsBlack, levelsWhite, levelsGamma, cbTemp
        float4 p3;  // cbTint, sharpenAmount, noiseAmount, vignetteAmount
        float4 p4;  // vignetteSize, imgW, imgH, pad0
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
)";

// Separable高斯模糊像素着色器
// direction: 0=水平, 1=垂直; radius通过cbuffer传入
static const char* kBlurPSSrc = R"(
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
)";

// ============================================================================
// GPU 美颜 Shaders
// ============================================================================

// 美颜 bilateral 磨皮: 边缘保持平滑 (单pass, 5x5邻域)
// 不同于高斯模糊, bilateral考虑颜色差异: 颜色相近的像素权重高, 颜色差异大的权重低
// 这样可以平滑皮肤纹理而保留五官边缘
static const char* kBeautySmoothPSSrc = R"(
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
)";

// 美颜调色: 美白/红润/锐化/亮眼 (在磨皮后应用)
static const char* kBeautyAdjustPSSrc = R"(
    cbuffer BeautyCB : register(b0) {
        float4 beauty0; // smooth(unused here), whiten, redden, sharpen
        float4 beauty1; // eyeBrighten, imgW, imgH, pad
    };
    Texture2D srcTex : register(t0);
    SamplerState srcSamp : register(s0);
    struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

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

    // 皮肤检测: 基于颜色判断当前像素是否为肤色区域
    // 返回0~1的皮肤概率
    float skinMask(float3 rgb) {
        float3 hsl = rgb2hsl(rgb);
        // 肤色色相范围: 约0.0~0.12 (红橙色调)
        float hueMask = 1.0 - smoothstep(0.05, 0.15, abs(hsl.x - 0.05));
        // 肤色饱和度范围: 0.1~0.6
        float satMask = 1.0 - smoothstep(0.3, 0.6, hsl.y);
        // 肤色亮度范围: 0.2~0.95
        float lumMask = smoothstep(0.15, 0.3, hsl.z) * (1.0 - smoothstep(0.9, 1.0, hsl.z));
        return hueMask * satMask * lumMask;
    }

    float4 main(PS_IN i) : SV_Target {
        float4 col = srcTex.Sample(srcSamp, i.uv);
        float a = col.a;
        float3 rgb = col.rgb;

        float whiten = beauty0.y;
        float redden = beauty0.z;
        float sharpen = beauty0.w;
        float eyeBrighten = beauty1.x;
        float imgW = beauty1.y;
        float imgH = beauty1.z;

        // 皮肤概率mask
        float skin = skinMask(rgb);

        // 1. 美白: 在肤色区域提亮 (保持对比度, 不发灰)
        if (whiten > 0.001) {
            float3 hsl = rgb2hsl(rgb);
            // 提亮亮度, 降低饱和度 (使肤色更白皙)
            float newL = clamp(hsl.z + whiten * 0.12 * skin, 0.0, 1.0);
            float newS = clamp(hsl.y * (1.0 - whiten * 0.2 * skin), 0.0, 1.0);
            // 色相微调: 向暖白偏移
            float newH = hsl.x;
            float3 whiteRgb = hsl2rgb(newH, newS, newL);
            rgb = whiteRgb;
        }

        // 2. 红润: 增加肤色区域的暖红色调
        if (redden > 0.001) {
            float3 hsl = rgb2hsl(rgb);
            // 饱和度微增, 色相向红偏移
            float newS = clamp(hsl.y + redden * 0.08 * skin, 0.0, 1.0);
            float newH = hsl.x + redden * 0.01 * skin;
            newH = fmod(newH + 1.0, 1.0);
            float3 warmRgb = hsl2rgb(newH, newS, hsl.z);
            rgb = warmRgb;
        }

        // 3. 锐化: 增强高频细节 (unsharp mask, 全图)
        if (sharpen > 0.001) {
            float2 px = float2(1.0 / imgW, 1.0 / imgH);
            float3 blur = (srcTex.Sample(srcSamp, i.uv + float2(px.x, 0)).rgb +
                           srcTex.Sample(srcSamp, i.uv - float2(px.x, 0)).rgb +
                           srcTex.Sample(srcSamp, i.uv + float2(0, px.y)).rgb +
                           srcTex.Sample(srcSamp, i.uv - float2(0, px.y)).rgb) * 0.25;
            float3 highFreq = rgb - blur;
            // 锐化强度, 但限制在合理范围
            rgb += highFreq * sharpen * 3.0;
        }

        // 4. 亮眼: 提亮高光区域 (模拟眼白/瞳孔反光增亮)
        if (eyeBrighten > 0.001) {
            float lum = dot(rgb, float3(0.299, 0.587, 0.114));
            // 高光区域mask: 亮度>0.6的区域增强
            float highlightMask = smoothstep(0.5, 0.85, lum);
            // 在高光区增强亮度和微增对比度
            rgb = lerp(rgb, rgb * (1.0 + eyeBrighten * 0.3), highlightMask);
            // 微增高光区饱和度, 避免发灰
            float3 hsl = rgb2hsl(rgb);
            hsl.y = clamp(hsl.y + eyeBrighten * 0.05 * highlightMask, 0.0, 1.0);
            rgb = hsl2rgb(hsl.x, hsl.y, hsl.z);
        }

        rgb = clamp(rgb, 0.0, 1.0);
        return float4(rgb, a);
    }
)";

// GPU反色光标 shader源码 (在namespace render内, 供DX11Backend和precompile使用)
static const char* kCursorVSSrc = R"(
    cbuffer CursorCB : register(b0) {
        float4 cursorPos;   // xy=屏幕坐标, z=1/screenW, w=1/screenH
        float4 cursorParam; // x=radius, y=shape, zw=pad
    };
    struct VS_IN { float2 pos : POSITION; };
    struct VS_OUT { float4 pos : SV_POSITION; float2 local : TEXCOORD0; };
    VS_OUT main(VS_IN i) {
        VS_OUT o;
        float2 screenPos = cursorPos.xy + i.pos * cursorParam.x;
        o.pos.x = screenPos.x * cursorPos.z * 2.0 - 1.0;
        o.pos.y = -(screenPos.y * cursorPos.w * 2.0 - 1.0);
        o.pos.z = 0.0; o.pos.w = 1.0;
        o.local = i.pos;
        return o;
    }
)";

static const char* kCursorPSSrc = R"(
    cbuffer CursorCB : register(b0) {
        float4 cursorPos;   // xy=屏幕坐标, z=1/screenW, w=1/screenH
        float4 cursorParam; // x=radius, y=shape, zw=pad
    };
    struct PS_IN { float4 pos : SV_POSITION; float2 local : TEXCOORD0; };

    // 哈希函数: 匹配CPU brushShapeStrength的颗粒随机
    float hash21(float x, float y) {
        uint h = (uint)(x * 127.1 + y * 311.7) * 2654435761u;
        h = (h ^ (h >> 16)) * 0x85ebca6b;
        return (float)(h & 0xFFFF) / 65535.0;
    }

    float4 main(PS_IN i) : SV_Target {
        float radius = cursorParam.x;
        int shape = (int)cursorParam.y;
        // 使用SV_POSITION的像素中心坐标做hash (MSAA下子样本值一致)
        float2 pxCenter = floor(i.pos.xy);
        float2 pxPos = i.local * radius; // 像素坐标(以光标中心为原点)
        float dist = length(pxPos);

        // shape 0: 圆形 — 空心1px线条
        // shape 1: 斜条 — 空心1px线条 (45度旋转矩形轮廓)
        if (shape == 0 || shape == 1) {
            float edgeDist; // 到轮廓线的像素距离
            if (shape == 0) {
                edgeDist = abs(dist - radius);
            } else {
                // 斜条: 45度旋转矩形
                float c45 = 0.7071, s45 = 0.7071;
                float lx = -pxPos.x * c45 + pxPos.y * s45;
                float ly = pxPos.x * s45 + pxPos.y * c45;
                float hw = radius, hh = radius * 0.35;
                // 到矩形边缘的距离
                float dx = abs(lx) - hw;
                float dy = abs(ly) - hh;
                // 外部: 到最近边的距离; 内部: 到最近边的距离
                if (dx > 0.0 && dy > 0.0) {
                    edgeDist = sqrt(dx*dx + dy*dy); // 角点外
                } else {
                    edgeDist = max(dx, dy); // 在边的内侧或外侧
                    edgeDist = abs(edgeDist);
                }
            }
            // 1px线条: 在轮廓0.5px范围内反色
            if (edgeDist > 0.5) discard;
            return float4(1.0, 1.0, 1.0, 1.0);
        }

        // shape 2: 喷枪 — 高斯密度 + 随机颗粒 (匹配CPU airbrush算法)
        if (shape == 2) {
            if (dist > radius) discard;
            float sigma = radius * 0.4;
            float nd = dist / max(sigma, 0.001);
            float gauss = exp(-0.5 * nd * nd);
            // 使用默认hardness=0.8时的density系数
            float density = gauss * (0.15 + 0.55 * 0.8);
            // 颗粒随机 (使用像素中心坐标, MSAA下子样本一致)
            float rnd = hash21(pxCenter.x, pxCenter.y);
            if (rnd > density) discard;
            return float4(1.0, 1.0, 1.0, 1.0);
        }

        // shape 3: 粉笔 — 均匀颗粒 (匹配CPU chalk算法, 硬度x0.3使效果更柔和)
        // density = 0.26 + 0.74 * (hardness*0.3), hardness=0.8 → effective=0.24 → density≈0.438
        if (shape == 3) {
            if (dist > radius) discard;
            float density = 0.438; // 0.26 + 0.74 * 0.24
            float rnd = hash21(pxCenter.x, pxCenter.y);
            if (rnd > density) discard;
            return float4(1.0, 1.0, 1.0, 1.0);
        }

        discard;
        return float4(0,0,0,0);
    }
)";

class DX11Backend : public Backend {
public:
    bool init(void*, const BackendConfig& cfg) override {
        m_cfg = cfg;
        if (!g_dx11.device) { dbgPrint("[DX11后端] DX11 设备未初始化\n"); return false; }
        if (!compileShaders()) return false;
        D3D11_BLEND_DESC bd = {};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_dx11.device->CreateBlendState(&bd, &m_blendState);

        // 橡皮擦混合: dst *= (1 - srcAlpha), src贡献为0
        // SrcBlend=ZERO, DestBlend=INV_SRC_ALPHA → dst = 0*src + dst*(1-srcA)
        D3D11_BLEND_DESC ebd = {};
        ebd.RenderTarget[0].BlendEnable = TRUE;
        ebd.RenderTarget[0].SrcBlend = D3D11_BLEND_ZERO;
        ebd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        ebd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        ebd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        ebd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        ebd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        ebd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_dx11.device->CreateBlendState(&ebd, &m_eraseBlendState);

        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        g_dx11.device->CreateSamplerState(&sd, &m_samplerState);
        // WRAP采样器 (棋盘格平铺)
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        g_dx11.device->CreateSamplerState(&sd, &m_samplerWrap);
        // POINT采样器 (像素点对点, 编辑器>=100%缩放)
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        g_dx11.device->CreateSamplerState(&sd, &m_samplerPoint);

        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = FALSE;
        g_dx11.device->CreateRasterizerState(&rd, &m_rasterizerState);
        return true;
    }

    void shutdown() override {
        for (auto& [id, m] : m_meshes) { SAFE_RELEASE(m.vb); SAFE_RELEASE(m.ib); }
        m_meshes.clear();
        for (auto& [id, t] : g_dx11Textures) { SAFE_RELEASE(t.srv); SAFE_RELEASE(t.tex); }
        g_dx11Textures.clear();
        // #7702: retire队列一并释放(进程关闭路径, 无需隔帧)
        for (auto& t : g_texRetireNow) { SAFE_RELEASE(t.srv); SAFE_RELEASE(t.tex); }
        g_texRetireNow.clear();
        for (auto& t : g_texRetirePrev) { SAFE_RELEASE(t.srv); SAFE_RELEASE(t.tex); }
        g_texRetirePrev.clear();
        SAFE_RELEASE(m_vs); SAFE_RELEASE(m_ps);
        SAFE_RELEASE(m_inputLayout); SAFE_RELEASE(m_inputLayoutDyn);
        SAFE_RELEASE(m_vsBlob);
        SAFE_RELEASE(m_blendState); SAFE_RELEASE(m_eraseBlendState); SAFE_RELEASE(m_samplerState); SAFE_RELEASE(m_rasterizerState); SAFE_RELEASE(m_samplerWrap); SAFE_RELEASE(m_samplerPoint);
        SAFE_RELEASE(m_cbufVS); SAFE_RELEASE(m_cbufPS);
        if (m_deformCB) { m_deformCB->Release(); m_deformCB = nullptr; }
        // GPU画笔资源
        SAFE_RELEASE(m_brushVS); SAFE_RELEASE(m_brushPS);
        SAFE_RELEASE(m_brushCB);
        SAFE_RELEASE(m_brushVB);
        SAFE_RELEASE(m_brushIL);
        SAFE_RELEASE(m_brushPaintBlend); SAFE_RELEASE(m_brushAirbrushBlend); SAFE_RELEASE(m_brushEraseBlend);
        SAFE_RELEASE(m_brushRS); SAFE_RELEASE(m_brushRSNoScissor);
        for (auto& [id, rtv] : g_brushRTVs) { SAFE_RELEASE(rtv); }
        g_brushRTVs.clear();
        // GPU调光调色资源
        SAFE_RELEASE(m_adjustVS); SAFE_RELEASE(m_adjustPS); SAFE_RELEASE(m_blurPS);
        SAFE_RELEASE(m_adjustCB); SAFE_RELEASE(m_blurCB);
        SAFE_RELEASE(m_fullscreenVB); SAFE_RELEASE(m_adjustIL);
        SAFE_RELEASE(m_adjustBlend);
        // GPU美颜资源
        SAFE_RELEASE(m_beautySmoothPS); SAFE_RELEASE(m_beautyAdjustPS);
        SAFE_RELEASE(m_beautySmoothCB); SAFE_RELEASE(m_beautyAdjustCB);
    }
    void resize(int w, int h) override { dx11Resize(w, h); }
    void beginFrame() override { dx11BeginFrame(); }
    void endFrame() override {}
    void clear(float r, float g, float b, float a) override { dx11Clear(r, g, b, a); }
    void clearCurrentTarget(float r, float g, float b, float a) override {
        // 清除当前OMSetRenderTargets绑定的RTV (用于beginPaintTarget后的清除)
        ID3D11RenderTargetView* rtv = nullptr;
        g_dx11.context->OMGetRenderTargets(1, &rtv, nullptr);
        if (rtv) {
            float color[4] = { r, g, b, a };
            g_dx11.context->ClearRenderTargetView(rtv, color);
            rtv->Release();
        }
    }
    void setForceOpaque(bool v) override { m_forceOpaque = v ? 1.0f : 0.0f; }
    void setNearestFilter(bool v) override { m_nearestFilter = v; }
    void setTileMode(bool v) override { m_tileMode = v; }
    void setCheckerMode(bool v, float sx, float sy) override { m_checkerMode = v ? 1.0f : 0.0f; m_checkerScaleX = sx; m_checkerScaleY = sy; }
    void setBlendMode(int mode) override { m_blendMode = mode; }
    int getBlendMode() override { return m_blendMode; }

    TexHandle createTexture(const uint8_t* rgba, int w, int h) override {
        if (!rgba || w <= 0 || h <= 0) return INVALID_TEX;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA srd = {}; srd.pSysMem = rgba; srd.SysMemPitch = w * 4;
        DX11Tex e;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, &srd, &e.tex))) return INVALID_TEX;
        D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
        svd.Format = td.Format; svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; svd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) { e.tex->Release(); return INVALID_TEX; }
        e.w = w; e.h = h;
        uint32_t id = g_nextTexId++;
        g_dx11Textures[id] = e;
        return (TexHandle)id;
    }
    TexHandle createStreamingTexture(int w, int h) override {
        // 创建DYNAMIC纹理用于高频更新（视频帧）
        // Map(DISCARD) 比 UpdateSubresource 更快：省去内部staging buffer拷贝
        if (w <= 0 || h <= 0) return INVALID_TEX;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DYNAMIC; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        DX11Tex e;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &e.tex))) return INVALID_TEX;
        D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
        svd.Format = td.Format; svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; svd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) { e.tex->Release(); return INVALID_TEX; }
        e.w = w; e.h = h; e.dynamic = true;
        uint32_t id = g_nextTexId++;
        g_dx11Textures[id] = e;
        return (TexHandle)id;
    }
    TexHandle createStagingTexture(int w, int h) override {
        // 创建DEFAULT纹理, 支持UpdateSubresource(box)局部更新
        // 用于编辑器图层: 避免DYNAMIC纹理DISCARD导致的全量重写
        // 同时支持RENDER_TARGET (GPU画笔render-to-texture)
        if (w <= 0 || h <= 0) return INVALID_TEX;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        // 初始内容全0
        std::vector<uint8_t> zeros((size_t)w * h * 4, 0);
        D3D11_SUBRESOURCE_DATA srd = {}; srd.pSysMem = zeros.data(); srd.SysMemPitch = w * 4;
        DX11Tex e;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, &srd, &e.tex))) return INVALID_TEX;
        D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
        svd.Format = td.Format; svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; svd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) { e.tex->Release(); return INVALID_TEX; }
        e.w = w; e.h = h; e.dynamic = false;
        uint32_t id = g_nextTexId++;
        g_dx11Textures[id] = e;
        return (TexHandle)id;
    }
    void destroyTexture(TexHandle id) override {
        auto it = g_dx11Textures.find(id);
        if (it != g_dx11Textures.end()) {
            // #7702: 帧内可能仍被draw data引用 → 延迟到隔帧释放(见dx11FlushRetiredTextures)
            g_texRetireNow.push_back(it->second);
            g_dx11Textures.erase(it);
        }
        // 清理缓存的RTV
        auto rit = g_brushRTVs.find(id);
        if (rit != g_brushRTVs.end()) { if (rit->second) rit->second->Release(); g_brushRTVs.erase(rit); }
    }
    void getTextureSize(TexHandle id, int& w, int& h) override {
        auto it = g_dx11Textures.find(id);
        if (it != g_dx11Textures.end()) { w = it->second.w; h = it->second.h; } else { w = h = 0; }
    }
    void updateTextureData(TexHandle id, const uint8_t* rgba, int w, int h) override {
        auto it = g_dx11Textures.find(id);
        if (it == g_dx11Textures.end() || !it->second.tex) return;
        auto& entry = it->second;
        // 动态纹理: Map(DISCARD)直接写入GPU可见内存，无staging buffer拷贝
        if (entry.dynamic && entry.w == w && entry.h == h) {
            D3D11_MAPPED_SUBRESOURCE mp = {};
            if (SUCCEEDED(g_dx11.context->Map(entry.tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
                // mp.RowPitch可能与 w*4 不同（对齐），需逐行拷贝
                if ((int)mp.RowPitch == w * 4) {
                    memcpy(mp.pData, rgba, (size_t)w * h * 4);
                } else {
                    for (int row = 0; row < h; row++)
                        memcpy((uint8_t*)mp.pData + (size_t)row * mp.RowPitch,
                               rgba + (size_t)row * w * 4, w * 4);
                }
                g_dx11.context->Unmap(entry.tex, 0);
            }
            return;
        }
        // 静态纹理: 尺寸匹配时直接更新子资源
        if (entry.w == w && entry.h == h) {
            g_dx11.context->UpdateSubresource(it->second.tex, 0, nullptr, rgba, w * 4, 0);
        } else {
            // 尺寸不匹配: 重建纹理
            SAFE_RELEASE(it->second.srv);
            SAFE_RELEASE(it->second.tex);
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA srd = {}; srd.pSysMem = rgba; srd.SysMemPitch = w * 4;
            if (FAILED(g_dx11.device->CreateTexture2D(&td, &srd, &it->second.tex))) return;
            D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
            svd.Format = td.Format; svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; svd.Texture2D.MipLevels = 1;
            g_dx11.device->CreateShaderResourceView(it->second.tex, &svd, &it->second.srv);
            it->second.w = w; it->second.h = h;
        }
    }
    void updateTextureSubData(TexHandle id, const uint8_t* rgba,
                              int offsetX, int offsetY, int subW, int subH) override {
        auto it = g_dx11Textures.find(id);
        if (it == g_dx11Textures.end() || !it->second.tex) return;
        auto& entry = it->second;
        if (offsetX < 0 || offsetY < 0 || subW <= 0 || subH <= 0) return;
        if (offsetX + subW > entry.w || offsetY + subH > entry.h) return;
        // 动态纹理: Map(WRITE_NO_OVERWRITE) + partial copy
        // 注意: DYNAMIC纹理不支持Map_NO_OVERWRITE, 用DISCARD会丢弃整张, 因此仍全量Map+局部写
        if (entry.dynamic) {
            D3D11_MAPPED_SUBRESOURCE mp = {};
            if (SUCCEEDED(g_dx11.context->Map(entry.tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
                for (int row = 0; row < subH; row++)
                    memcpy((uint8_t*)mp.pData + (size_t)(row + offsetY) * mp.RowPitch + (size_t)offsetX * 4,
                           rgba + (size_t)row * subW * 4, (size_t)subW * 4);
                g_dx11.context->Unmap(entry.tex, 0);
            }
            return;
        }
        // 静态纹理: UpdateSubresource with box (GPU driver uses staging internally)
        D3D11_BOX box;
        box.left = offsetX; box.top = offsetY; box.front = 0;
        box.right = offsetX + subW; box.bottom = offsetY + subH; box.back = 1;
        g_dx11.context->UpdateSubresource(entry.tex, 0, &box, rgba, subW * 4, 0);
    }

    MeshHandle createMesh() override { return buildMesh(m_cfg.meshDivisions); }

    MeshHandle createQuadMesh() override {
        // 4顶点 stride=5: x,y,z,u,v (与主网格格式完全一致, 使用m_inputLayout)
        float verts[] = {
            -1.f, -1.f, 0.f,  0.f, 0.f,
             1.f, -1.f, 0.f,  1.f, 0.f,
             1.f,  1.f, 0.f,  1.f, 1.f,
            -1.f,  1.f, 0.f,  0.f, 1.f,
        };
        unsigned int indices[] = { 0, 1, 2, 0, 2, 3 };
        D3D11_BUFFER_DESC vbd = {}; vbd.Usage = D3D11_USAGE_DYNAMIC;
        vbd.ByteWidth = 4 * 5 * sizeof(float); vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        D3D11_SUBRESOURCE_DATA vsd = {}; vsd.pSysMem = verts;
        ID3D11Buffer* vb = nullptr; g_dx11.device->CreateBuffer(&vbd, &vsd, &vb);
        D3D11_BUFFER_DESC ibd = {}; ibd.ByteWidth = 6 * sizeof(unsigned int); ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        D3D11_SUBRESOURCE_DATA isd = {}; isd.pSysMem = indices;
        ID3D11Buffer* ib = nullptr; g_dx11.device->CreateBuffer(&ibd, &isd, &ib);
        MeshHandle h = m_nextMeshId++; m_meshes[h] = {vb, ib, 6, 4, 5*(UINT)sizeof(float), false}; m_meshDiv[h]=2;
        return h;
    }

    MeshHandle createDynamicMesh(const float* vertices, int vc, const unsigned int* indices, int ic) override {
        D3D11_BUFFER_DESC vbd = {}; vbd.Usage = D3D11_USAGE_DYNAMIC;
        vbd.ByteWidth = vc * 4 * sizeof(float); vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        D3D11_SUBRESOURCE_DATA vsd = {}; vsd.pSysMem = vertices;
        ID3D11Buffer* vb = nullptr; g_dx11.device->CreateBuffer(&vbd, &vsd, &vb);
        D3D11_BUFFER_DESC ibd = {}; ibd.ByteWidth = ic * sizeof(unsigned int); ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        D3D11_SUBRESOURCE_DATA isd = {}; isd.pSysMem = indices;
        ID3D11Buffer* ib = nullptr; g_dx11.device->CreateBuffer(&ibd, &isd, &ib);
        MeshHandle h = m_nextMeshId++; m_meshes[h] = {vb, ib, ic, vc, 4*(UINT)sizeof(float), true}; return h;
    }
    void updateDynamicMesh(MeshHandle mesh, const float* vertices, int vc) override {
        auto it = m_meshes.find(mesh); if (it == m_meshes.end()) return;
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(g_dx11.context->Map(it->second.vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, vertices, vc * 4 * sizeof(float));
            g_dx11.context->Unmap(it->second.vb, 0); it->second.vertexCount = vc;
        }
    }
    void updateMeshVertices(MeshHandle mesh, const float* vertices, int vc) override {
        auto it = m_meshes.find(mesh); if (it == m_meshes.end()) return;
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(g_dx11.context->Map(it->second.vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, vertices, vc * 5 * sizeof(float));
            g_dx11.context->Unmap(it->second.vb, 0);
        }
    }
    int getMeshVertexCount(MeshHandle mesh) override { auto it=m_meshes.find(mesh); return it!=m_meshes.end()?it->second.vertexCount:0; }
    int getMeshDivisions(MeshHandle mesh) override { auto it=m_meshDiv.find(mesh); return it!=m_meshDiv.end()?it->second:0; }
    void setSoftBodyCurves(const float*,int,float,float,float) override {}
    void setSoftBodyParams(float,float,float,float,float,float) override {}

    ID3D11ShaderResourceView* m_deformSRV = nullptr;
    int m_deformVertexCount = 0;
    ID3D11Buffer* m_deformCB = nullptr;
    bool m_deformCBReady = false;

    void setDeformBuffer(void* srv, int vertexCount) override {
        m_deformSRV = (ID3D11ShaderResourceView*)srv;
        m_deformVertexCount = vertexCount;
        if (srv && !m_deformCBReady) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = 16;
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_deformCB);
            m_deformCBReady = true;
        }
    }

    void destroyMesh(MeshHandle id) override { auto it=m_meshes.find(id); if(it!=m_meshes.end()){SAFE_RELEASE(it->second.vb);SAFE_RELEASE(it->second.ib);m_meshes.erase(it);} }
    void renderDynamicMesh(MeshHandle mesh, TexHandle tex, const Mat4& mvp, float alpha) override {
        renderMesh(mesh, tex, mvp, alpha, 0, 0, 0);
    }

    void renderMesh(MeshHandle mesh, TexHandle tex, const Mat4& mvp, float alpha,
                    float shadowPadX, float shadowPadY, float shadowOpacity) override {
        auto mit = m_meshes.find(mesh); if (mit == m_meshes.end()) return;
        auto tit = g_dx11Textures.find(tex); if (tit == g_dx11Textures.end()) return;
        auto& m = mit->second; auto* ctx = g_dx11.context;

        struct { float mvp[16]; } vsData; memcpy(vsData.mvp, mvp, 64);
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_cbufVS, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) { memcpy(mp.pData, &vsData, sizeof(vsData)); ctx->Unmap(m_cbufVS, 0); }
        struct PSData { float a,padX,padY,so,forceOpaque,checkerMode,checkerScaleX,checkerScaleY; } psData = { alpha, shadowPadX, shadowPadY, shadowOpacity, m_forceOpaque, m_checkerMode, m_checkerScaleX, m_checkerScaleY };
        if (SUCCEEDED(ctx->Map(m_cbufPS, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) { memcpy(mp.pData, &psData, sizeof(psData)); ctx->Unmap(m_cbufPS, 0); }

        ctx->VSSetShader(m_vs, nullptr, 0); ctx->PSSetShader(m_ps, nullptr, 0);
        ctx->IASetInputLayout(m.isDynamic ? m_inputLayoutDyn : m_inputLayout);
        UINT stride = m.stride, off = 0;
        ctx->IASetVertexBuffers(0, 1, &m.vb, &stride, &off);
        ctx->IASetIndexBuffer(m.ib, DXGI_FORMAT_R32_UINT, 0);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetConstantBuffers(0, 1, &m_cbufVS);
        ctx->PSSetConstantBuffers(0, 1, &m_cbufPS);

        // 绑定GPU变形缓冲到VS (compute shader输出)
        if (m_deformSRV && m_deformCBReady && m_deformVertexCount > 0) {
            struct DeformCBData { uint32_t enabled; uint32_t count; float pad[2]; } dcb;
            dcb.enabled = 1; dcb.count = (uint32_t)m_deformVertexCount; dcb.pad[0] = dcb.pad[1] = 0;
            if (SUCCEEDED(ctx->Map(m_deformCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
                memcpy(mp.pData, &dcb, sizeof(dcb)); ctx->Unmap(m_deformCB, 0);
            }
            ctx->VSSetConstantBuffers(1, 1, &m_deformCB);
            ID3D11ShaderResourceView* srvs[] = { m_deformSRV };
            ctx->VSSetShaderResources(0, 1, srvs);
        } else {
            struct DeformCBData { uint32_t enabled; uint32_t count; float pad[2]; } dcb;
            dcb.enabled = 0; dcb.count = 0; dcb.pad[0] = dcb.pad[1] = 0;
            if (m_deformCBReady) {
                if (SUCCEEDED(ctx->Map(m_deformCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
                    memcpy(mp.pData, &dcb, sizeof(dcb)); ctx->Unmap(m_deformCB, 0);
                }
                ctx->VSSetConstantBuffers(1, 1, &m_deformCB);
            }
            ID3D11ShaderResourceView* nullSRV[] = { nullptr };
            ctx->VSSetShaderResources(0, 1, nullSRV);
        }

        ctx->PSSetShaderResources(0, 1, &tit->second.srv);
        // 采样器选择: nearestFilter优先 > tileMode > 默认线性
        ID3D11SamplerState* samp = m_samplerState;
        if (m_nearestFilter && m_samplerPoint) samp = m_samplerPoint;
        else if (m_tileMode) samp = m_samplerWrap;
        ctx->PSSetSamplers(0, 1, &samp);
        // 根据混合模式选择blend state
        ID3D11BlendState* bs = (m_blendMode == 1 && m_eraseBlendState) ? m_eraseBlendState : m_blendState;
        ctx->OMSetBlendState(bs, nullptr, 0xFFFFFFFF);
        ctx->RSSetState(m_rasterizerState);
        ctx->DrawIndexed(m.indexCount, 0, 0);

        // 清理VS SRV绑定
        ID3D11ShaderResourceView* nullSRV[] = { nullptr };
        ctx->VSSetShaderResources(0, 1, nullSRV);
    }

    void readPixels(uint8_t* buf, int w, int h) override { dx11Readback(buf, w, h); }
    void getFramebufferSize(int& w, int& h) override { w = g_dx11.width; h = g_dx11.height; }
    void imguiNewFrame() override {}
    void imguiRenderDrawData() override {}

    // ==================== GPU画笔 (render-to-texture) ====================
    ID3D11RenderTargetView* getOrCreateRTV(TexHandle tex) {
        auto it = g_dx11Textures.find(tex);
        if (it == g_dx11Textures.end() || !it->second.tex) return nullptr;
        // 检查是否已有RTV
        auto rit = g_brushRTVs.find(tex);
        if (rit != g_brushRTVs.end() && rit->second) return rit->second;
        // 创建RTV — 需要纹理有RENDER_TARGET bind flag
        // 正常情况下createStagingTexture已带RT flag, 此处为安全后备
        D3D11_TEXTURE2D_DESC desc;
        it->second.tex->GetDesc(&desc);
        if (!(desc.BindFlags & D3D11_BIND_RENDER_TARGET)) {
            // 备份当前像素数据 (通过staging copy)
            D3D11_TEXTURE2D_DESC copyDesc = desc;
            copyDesc.Usage = D3D11_USAGE_STAGING;
            copyDesc.BindFlags = 0;
            copyDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            copyDesc.MiscFlags = 0;
            ID3D11Texture2D* copyTex = nullptr;
            std::vector<uint8_t> savedData;
            int savedW = (int)desc.Width, savedH = (int)desc.Height;
            if (SUCCEEDED(g_dx11.device->CreateTexture2D(&copyDesc, nullptr, &copyTex))) {
                g_dx11.context->CopyResource(copyTex, it->second.tex);
                D3D11_MAPPED_SUBRESOURCE mp = {};
                if (SUCCEEDED(g_dx11.context->Map(copyTex, 0, D3D11_MAP_READ, 0, &mp))) {
                    savedData.resize((size_t)savedW * savedH * 4);
                    for (int row = 0; row < savedH; row++)
                        memcpy(savedData.data() + (size_t)row * savedW * 4,
                               (uint8_t*)mp.pData + (size_t)row * mp.RowPitch, savedW * 4);
                    g_dx11.context->Unmap(copyTex, 0);
                }
                copyTex->Release();
            }
            // 重建纹理同时支持SRV+RT, 保留原有像素数据
            SAFE_RELEASE(it->second.srv);
            SAFE_RELEASE(it->second.tex);
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            D3D11_SUBRESOURCE_DATA srd = {};
            if (!savedData.empty()) {
                srd.pSysMem = savedData.data(); srd.SysMemPitch = desc.Width * 4;
            } else {
                static std::vector<uint8_t> zeros;
                zeros.assign((size_t)desc.Width * desc.Height * 4, 0);
                srd.pSysMem = zeros.data(); srd.SysMemPitch = desc.Width * 4;
            }
            if (FAILED(g_dx11.device->CreateTexture2D(&desc, &srd, &it->second.tex))) return nullptr;
            D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
            svd.Format = desc.Format; svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; svd.Texture2D.MipLevels = 1;
            if (FAILED(g_dx11.device->CreateShaderResourceView(it->second.tex, &svd, &it->second.srv))) return nullptr;
        }
        ID3D11RenderTargetView* rtv = nullptr;
        if (SUCCEEDED(g_dx11.device->CreateRenderTargetView(it->second.tex, nullptr, &rtv))) {
            g_brushRTVs[tex] = rtv;
        }
        return rtv;
    }

    bool beginPaintTarget(TexHandle tex) override {
        // 解绑PS SRV, 避免纹理同时绑定为SRV和RTV (resource hazard)
        ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
        g_dx11.context->PSSetShaderResources(0, 1, nullSRV);
        
        ID3D11RenderTargetView* rtv = getOrCreateRTV(tex);
        if (!rtv) return false;
        // 保存当前RT和viewport
        ID3D11RenderTargetView* prevRTV = nullptr;
        ID3D11DepthStencilView* prevDSV = nullptr;
        g_dx11.context->OMGetRenderTargets(1, &prevRTV, &prevDSV);
        m_savedRTV = prevRTV;
        m_savedDSV = prevDSV;
        // 保存当前viewport
        UINT numVp = 1;
        g_dx11.context->RSGetViewports(&numVp, &m_savedViewport);
        m_hasSavedViewport = (numVp > 0);
        // 设置画笔RT
        g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
        m_paintTexId = tex;
        // 编译画笔着色器(惰性)
        if (!m_brushPS) compileBrushShaders();
        return true;
    }

    void endPaintTarget() override {
        // 恢复后台缓冲
        ID3D11RenderTargetView* rtv = m_savedRTV;
        g_dx11.context->OMSetRenderTargets(1, &rtv, m_savedDSV);
        if (m_savedRTV) { m_savedRTV->Release(); m_savedRTV = nullptr; }
        if (m_savedDSV) { m_savedDSV->Release(); m_savedDSV = nullptr; }
        // 恢复viewport
        if (m_hasSavedViewport) {
            g_dx11.context->RSSetViewports(1, &m_savedViewport);
            m_hasSavedViewport = false;
        }
        // 恢复默认rasterizer (关闭scissor)
        if (m_rasterizerState)
            g_dx11.context->RSSetState(m_rasterizerState);
        m_paintTexId = 0;
    }

    void paintDabs(const float* dabX, const float* dabY, int dabCount,
                   float radius, float hardness, float opacity,
                   float r, float g, float b,
                   int blendMode, int texW, int texH,
                   TexHandle selTex = INVALID_TEX,
                   int shape = 0) override {
        if (dabCount <= 0 || texW <= 0 || texH <= 0) return;
        if (!m_brushPS) compileBrushShaders();
        if (!m_brushPS || !m_brushVS) return;
        // DEBUG: airbrush trace
        if (shape == 2) {
            static int s_airbrushCalls = 0;
            s_airbrushCalls++;
            if (s_airbrushCalls <= 3) dbgPrint("[AIRBRUSH] paintDabs: count=%d shape=%d blendMode=%d opacity=%.3f radius=%.1f\n", dabCount, shape, blendMode, opacity, radius);
        }

        auto* ctx = g_dx11.context;

        // 更新constant buffer — 必须与HLSL cbuffer布局完全一致
        // HLSL: float4 brushParams, float4 brushColor, float4 brushDim, float4 brushPad
        struct BrushCB {
            float radius, hardness, opacity, blendMode;   // brushParams
            float colorR, colorG, colorB, colorUnused;    // brushColor
            float texW, texH, invTexW, invTexH;           // brushDim
            float hasSelection, shape, frameSeed, pad3;       // brushPad (hasSelection>0.5=有选区, shape=笔刷形状, frameSeed=喷枪每帧随机种子)
        };
        BrushCB cbData = {};
        cbData.radius = radius; cbData.hardness = hardness;
        cbData.opacity = opacity; cbData.blendMode = (float)blendMode;
        cbData.colorR = r; cbData.colorG = g; cbData.colorB = b;
        cbData.texW = (float)texW; cbData.texH = (float)texH;
        cbData.invTexW = 1.f / texW; cbData.invTexH = 1.f / texH;
        cbData.hasSelection = (selTex != INVALID_TEX) ? 1.f : 0.f;
        cbData.shape = (float)shape;
        // 喷枪需要每帧变化的随机种子 — 用静态计数器
        static uint32_t s_frameSeed = 0;
        if (shape == 2 || shape == 3) s_frameSeed++;
        cbData.frameSeed = (float)s_frameSeed;

        if (!m_brushCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = sizeof(BrushCB);
            cbd.ByteWidth = (cbd.ByteWidth + 15) & ~15; // 16字节对齐
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_brushCB);
        }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_brushCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &cbData, sizeof(cbData));
            ctx->Unmap(m_brushCB, 0);
        }

        // 构建顶点数据: 每个dab = 4顶点quad (triangle strip)
        // 顶点格式: float2 pos (像素坐标), float2 cornerOffset (-1..1), float dabSeed (per-dab随机种子)
        int totalVerts = dabCount * 4;
        std::vector<float> verts(totalVerts * 5);
        float r2 = radius * 2.f; // quad half-size = 2*radius (放大一倍, 供边缘平滑过渡)
        int vi = 0;
        // 种子策略:
        // - 喷枪(shape==2): per-dab种子(frameSeed*1000+d), 重叠dab颗粒互补 → 连续笔迹
        // - 粉笔(shape==3): per-stroke种子(frameSeed), 同一笔画所有dab共用 → 重叠不互补 → 颗粒感
        //   不同笔画/图层的frameSeed递增 → 颗粒图案不同 → 合并时自然叠加
        for (int d = 0; d < dabCount; d++) {
            float dx = dabX[d], dy = dabY[d];
            float dabSeed = (shape == 3) ? (float)s_frameSeed
                                         : (float)(s_frameSeed * 1000 + (uint32_t)d);
            verts[vi++] = dx - r2; verts[vi++] = dy - r2; verts[vi++] = -1; verts[vi++] = -1; verts[vi++] = dabSeed;
            verts[vi++] = dx + r2; verts[vi++] = dy - r2; verts[vi++] =  1; verts[vi++] = -1; verts[vi++] = dabSeed;
            verts[vi++] = dx - r2; verts[vi++] = dy + r2; verts[vi++] = -1; verts[vi++] =  1; verts[vi++] = dabSeed;
            verts[vi++] = dx + r2; verts[vi++] = dy + r2; verts[vi++] =  1; verts[vi++] =  1; verts[vi++] = dabSeed;
        }

        // 创建/更新动态顶点缓冲
        UINT stride = 5 * sizeof(float);
        if (!m_brushVB || m_brushVBCap < (size_t)totalVerts * stride) {
            SAFE_RELEASE(m_brushVB);
            D3D11_BUFFER_DESC vbd = {};
            vbd.Usage = D3D11_USAGE_DYNAMIC;
            vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
            vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            vbd.ByteWidth = totalVerts * stride;
            g_dx11.device->CreateBuffer(&vbd, nullptr, &m_brushVB);
            m_brushVBCap = totalVerts * stride;
        }
        if (m_brushVB) {
            D3D11_MAPPED_SUBRESOURCE vmp = {};
            if (SUCCEEDED(ctx->Map(m_brushVB, 0, D3D11_MAP_WRITE_DISCARD, 0, &vmp))) {
                memcpy(vmp.pData, verts.data(), totalVerts * stride);
                ctx->Unmap(m_brushVB, 0);
            }
        }

        // 设置viewport到整个纹理
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)texW; vp.Height = (float)texH;
        vp.MaxDepth = 1.0f;
        ctx->RSSetViewports(1, &vp);

        // 关闭scissor (dab可能在纹理任意位置)
        if (!m_brushRSNoScissor) {
            D3D11_RASTERIZER_DESC rd = {};
            rd.FillMode = D3D11_FILL_SOLID;
            rd.CullMode = D3D11_CULL_NONE;
            rd.DepthClipEnable = FALSE;
            rd.ScissorEnable = FALSE;
            g_dx11.device->CreateRasterizerState(&rd, &m_brushRSNoScissor);
        }

        // 设置着色器
        ctx->PSSetShader(m_brushPS, nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, &m_brushCB);
        ctx->VSSetShader(m_brushVS, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &m_brushCB);

        // 输入布局: position(xy) + cornerOffset(xy) + dabSeed(x)
        if (!m_brushIL) {
            D3D11_INPUT_ELEMENT_DESC lay[] = {
                {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
            };
            // 需要VS blob创建input layout
            ID3DBlob* vsBlob = nullptr;
            dx11CompileShader(kBrushVSSrc, "main", "vs_5_0", &vsBlob);
            if (vsBlob) {
                g_dx11.device->CreateInputLayout(lay, 3, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &m_brushIL);
                vsBlob->Release();
            }
        }
        if (m_brushIL) {
            ctx->IASetInputLayout(m_brushIL);
            UINT off = 0;
            ctx->IASetVertexBuffers(0, 1, &m_brushVB, &stride, &off);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        }

        // 混合模式
        if (blendMode == 1) {
            // 擦除: dst *= (1 - srcAlpha)
            if (!m_brushEraseBlend) {
                D3D11_BLEND_DESC ebd = {};
                ebd.RenderTarget[0].BlendEnable = TRUE;
                ebd.RenderTarget[0].SrcBlend = D3D11_BLEND_ZERO;
                ebd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
                ebd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
                ebd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
                ebd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
                ebd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
                ebd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
                g_dx11.device->CreateBlendState(&ebd, &m_brushEraseBlend);
            }
            ctx->OMSetBlendState(m_brushEraseBlend, nullptr, 0xFFFFFFFF);
        } else if (shape == 2) {
            // 喷枪: 颗粒喷洒, RGB=REPLACE(保持非预乘), Alpha=ADD累积
            // 重叠dab通过ADD累积填补颗粒间隙 → 连续笔迹
            if (!m_brushAirbrushBlend) {
                D3D11_BLEND_DESC abd = {};
                abd.RenderTarget[0].BlendEnable = TRUE;
                abd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;          // src.rgb 直接写入(非预乘)
                abd.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;        // 忽略dst.rgb → RGB=REPLACE
                abd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
                abd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;     // src.a
                abd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;    // dst.a
                abd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;   // result.a = min(1, src.a + dst.a)
                abd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
                g_dx11.device->CreateBlendState(&abd, &m_brushAirbrushBlend);
            }
            ctx->OMSetBlendState(m_brushAirbrushBlend, nullptr, 0xFFFFFFFF);
        } else {
            // 绘画 (Krita-style): RGB=REPLACE, Alpha=MAX
            // 每个dab写入笔刷颜色和dab mask alpha
            // 重叠dab取alpha最大值 → 同一笔画不会累积超过opacity → 真正的半透明笔迹
            // 柔软边缘: alpha从center(=opacity) smoothstep falloff到edge(=0)
            if (!m_brushPaintBlend) {
                D3D11_BLEND_DESC bd = {};
                bd.RenderTarget[0].BlendEnable = TRUE;
                bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;      // src.rgb直接写入
                bd.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;    // 忽略dst.rgb
                bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;    // result.rgb = src.rgb
                bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
                bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
                bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_MAX; // result.a = max(src.a, dst.a)
                bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
                g_dx11.device->CreateBlendState(&bd, &m_brushPaintBlend);
            }
            ctx->OMSetBlendState(m_brushPaintBlend, nullptr, 0xFFFFFFFF);
        }

        ctx->RSSetState(m_brushRSNoScissor);

        // 绑定selection纹理SRV到PS slot 0 (无选区时绑nullptr)
        if (selTex != INVALID_TEX) {
            auto selIt = g_dx11Textures.find(selTex);
            if (selIt != g_dx11Textures.end() && selIt->second.srv) {
                ctx->PSSetShaderResources(0, 1, &selIt->second.srv);
                ctx->PSSetSamplers(0, 1, &m_samplerState);
            } else {
                ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
                ctx->PSSetShaderResources(0, 1, nullSRV);
            }
        } else {
            ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
            ctx->PSSetShaderResources(0, 1, nullSRV);
        }

        // 绘制: 每个dab 4顶点triangle strip
        for (int d = 0; d < dabCount; d++) {
            ctx->Draw(4, d * 4);
        }
    }

    void readbackTexture(TexHandle tex, uint8_t* out, int offsetX, int offsetY, int subW, int subH) override {
        auto it = g_dx11Textures.find(tex);
        if (it == g_dx11Textures.end() || !it->second.tex) return;
        auto& entry = it->second;
        // 创建staging纹理
        D3D11_TEXTURE2D_DESC desc;
        entry.tex->GetDesc(&desc);
        int readW = subW > 0 ? subW : (int)desc.Width;
        int readH = subH > 0 ? subH : (int)desc.Height;
        int ox = std::max(0, offsetX);
        int oy = std::max(0, offsetY);

        D3D11_TEXTURE2D_DESC sd = desc;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        sd.Width = readW; sd.Height = readH;
        ID3D11Texture2D* staging = nullptr;
        if (FAILED(g_dx11.device->CreateTexture2D(&sd, nullptr, &staging))) return;

        D3D11_BOX box;
        box.left = ox; box.top = oy; box.front = 0;
        box.right = ox + readW; box.bottom = oy + readH; box.back = 1;
        g_dx11.context->CopySubresourceRegion(staging, 0, 0, 0, 0, entry.tex, 0, &box);

        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(g_dx11.context->Map(staging, 0, D3D11_MAP_READ, 0, &mp))) {
            int srcPitch = (int)mp.RowPitch;
            int dstPitch = readW * 4;
            if (srcPitch == dstPitch) {
                memcpy(out, mp.pData, (size_t)readW * readH * 4);
            } else {
                for (int row = 0; row < readH; row++)
                    memcpy(out + (size_t)row * dstPitch, (uint8_t*)mp.pData + (size_t)row * srcPitch, dstPitch);
            }
            g_dx11.context->Unmap(staging, 0);
        }
        staging->Release();
    }

    // ---- GPU 调光调色/滤镜 ----
    void copyTexture(TexHandle dstTex, TexHandle srcTex) override {
        auto dit = g_dx11Textures.find(dstTex);
        auto sit = g_dx11Textures.find(srcTex);
        if (dit == g_dx11Textures.end() || sit == g_dx11Textures.end()) return;
        if (!dit->second.tex || !sit->second.tex) return;
        if (dit->second.w != sit->second.w || dit->second.h != sit->second.h) return;
        g_dx11.context->CopyResource(dit->second.tex, sit->second.tex);
    }

    void applyAdjustments(TexHandle srcTex, TexHandle dstTex,
                          int w, int h, const AdjustParams& params) override {
        if (!m_adjustPS) compileAdjustShaders();
        if (!m_adjustPS || !m_adjustVS) return;

        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return;
        auto dit = g_dx11Textures.find(dstTex);
        if (dit == g_dx11Textures.end() || !dit->second.tex) return;

        ID3D11RenderTargetView* rtv = getOrCreateRTV(dstTex);
        if (!rtv) return;

        auto* ctx = g_dx11.context;

        // 更新constant buffer
        struct AdjCB {
            float p0[4], p1[4], p2[4], p3[4], p4[4];
        };
        AdjCB cbData = {};
        cbData.p0[0]=params.hdrExposure; cbData.p0[1]=params.hdrHighlight; cbData.p0[2]=params.hdrShadow; cbData.p0[3]=params.bcBrightness;
        cbData.p1[0]=params.bcContrast; cbData.p1[1]=params.hslHue; cbData.p1[2]=params.hslSaturation; cbData.p1[3]=params.hslLightness;
        cbData.p2[0]=params.levelsBlack; cbData.p2[1]=params.levelsWhite; cbData.p2[2]=params.levelsGamma; cbData.p2[3]=params.cbTemp;
        cbData.p3[0]=params.cbTint; cbData.p3[1]=params.sharpenAmount; cbData.p3[2]=params.noiseAmount; cbData.p3[3]=params.vignetteAmount;
        cbData.p4[0]=params.vignetteSize; cbData.p4[1]=(float)w; cbData.p4[2]=(float)h; cbData.p4[3]=0.f;

        if (!m_adjustCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = sizeof(AdjCB);
            cbd.ByteWidth = (cbd.ByteWidth + 15) & ~15;
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_adjustCB);
        }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_adjustCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &cbData, sizeof(cbData));
            ctx->Unmap(m_adjustCB, 0);
        }

        // 设置RT
        ID3D11RenderTargetView* prevRTV = nullptr;
        ID3D11DepthStencilView* prevDSV = nullptr;
        ctx->OMGetRenderTargets(1, &prevRTV, &prevDSV);
        UINT numVp = 1;
        D3D11_VIEWPORT prevVP;
        ctx->RSGetViewports(&numVp, &prevVP);

        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)w; vp.Height = (float)h; vp.MaxDepth = 1.f;
        ctx->RSSetViewports(1, &vp);

        drawFullscreenQuad(m_adjustVS, m_adjustPS, m_adjustIL, m_fullscreenVB,
                           m_adjustCB, sizeof(AdjCB), sit->second.srv);

        // 恢复
        ctx->OMSetRenderTargets(1, &prevRTV, prevDSV);
        if (prevRTV) prevRTV->Release();
        if (prevDSV) prevDSV->Release();
        ctx->RSSetViewports(1, &prevVP);
    }

    void applyBlurPass(TexHandle srcTex, TexHandle dstTex,
                       int w, int h, float radius, int direction) override {
        if (!m_blurPS) compileAdjustShaders();
        if (!m_blurPS || !m_adjustVS) return;

        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return;
        ID3D11RenderTargetView* rtv = getOrCreateRTV(dstTex);
        if (!rtv) return;

        auto* ctx = g_dx11.context;

        // 更新blur constant buffer
        struct BlurCB { float radius, direction, texW, texH; };
        BlurCB bcb = {radius, (float)direction, (float)w, (float)h};
        if (!m_blurCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = sizeof(BlurCB);
            cbd.ByteWidth = (cbd.ByteWidth + 15) & ~15;
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_blurCB);
        }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_blurCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &bcb, sizeof(bcb));
            ctx->Unmap(m_blurCB, 0);
        }

        // 设置RT
        ID3D11RenderTargetView* prevRTV = nullptr;
        ID3D11DepthStencilView* prevDSV = nullptr;
        ctx->OMGetRenderTargets(1, &prevRTV, &prevDSV);
        UINT numVp = 1;
        D3D11_VIEWPORT prevVP;
        ctx->RSGetViewports(&numVp, &prevVP);

        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)w; vp.Height = (float)h; vp.MaxDepth = 1.f;
        ctx->RSSetViewports(1, &vp);

        drawFullscreenQuad(m_adjustVS, m_blurPS, m_adjustIL, m_fullscreenVB,
                           m_blurCB, sizeof(BlurCB), sit->second.srv);

        // 恢复
        ctx->OMSetRenderTargets(1, &prevRTV, prevDSV);
        if (prevRTV) prevRTV->Release();
        if (prevDSV) prevDSV->Release();
        ctx->RSSetViewports(1, &prevVP);
    }

    void compileBeautyShaders() {
        if (m_beautySmoothPS) return;
        // 编译beauty smooth PS
        ID3D11PixelShader* smoothPS = nullptr;
        ID3DBlob* smoothBlob = nullptr;
        if (!dx11CompileShader(kBeautySmoothPSSrc, "main", "ps_5_0", &smoothBlob) || !smoothBlob) {
            dbgPrint("[DX11] beauty smooth PS compilation failed!\n");
        } else {
            g_dx11.device->CreatePixelShader(smoothBlob->GetBufferPointer(), smoothBlob->GetBufferSize(), nullptr, &m_beautySmoothPS);
            smoothBlob->Release();
        }
        // 编译beauty adjust PS
        ID3DBlob* adjBlob = nullptr;
        if (!dx11CompileShader(kBeautyAdjustPSSrc, "main", "ps_5_0", &adjBlob) || !adjBlob) {
            dbgPrint("[DX11] beauty adjust PS compilation failed!\n");
        } else {
            g_dx11.device->CreatePixelShader(adjBlob->GetBufferPointer(), adjBlob->GetBufferSize(), nullptr, &m_beautyAdjustPS);
            adjBlob->Release();
        }
        // 创建constant buffers
        D3D11_BUFFER_DESC cbd = {};
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        cbd.ByteWidth = 16; // 4 floats (16 bytes), 16-aligned
        cbd.ByteWidth = (cbd.ByteWidth + 15) & ~15;
        g_dx11.device->CreateBuffer(&cbd, nullptr, &m_beautySmoothCB);
        cbd.ByteWidth = 32; // 8 floats (32 bytes), 16-aligned
        cbd.ByteWidth = (cbd.ByteWidth + 15) & ~15;
        g_dx11.device->CreateBuffer(&cbd, nullptr, &m_beautyAdjustCB);
    }

    void applyBeautySmooth(TexHandle srcTex, TexHandle dstTex,
                            int w, int h, float strength) override {
        if (!m_beautySmoothPS) compileBeautyShaders();
        if (!m_beautySmoothPS || !m_adjustVS) return;

        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return;
        ID3D11RenderTargetView* rtv = getOrCreateRTV(dstTex);
        if (!rtv) return;

        auto* ctx = g_dx11.context;

        // 更新constant buffer
        struct BeautySmoothCB { float strength, texW, texH, radius; };
        BeautySmoothCB cbData = { strength, (float)w, (float)h, 4.0f }; // radius=4 (9x9 kernel)
        if (!m_beautySmoothCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = sizeof(BeautySmoothCB);
            cbd.ByteWidth = (cbd.ByteWidth + 15) & ~15;
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_beautySmoothCB);
        }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_beautySmoothCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &cbData, sizeof(cbData));
            ctx->Unmap(m_beautySmoothCB, 0);
        }

        // 设置RT
        ID3D11RenderTargetView* prevRTV = nullptr;
        ID3D11DepthStencilView* prevDSV = nullptr;
        ctx->OMGetRenderTargets(1, &prevRTV, &prevDSV);
        UINT numVp = 1;
        D3D11_VIEWPORT prevVP;
        ctx->RSGetViewports(&numVp, &prevVP);

        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)w; vp.Height = (float)h; vp.MaxDepth = 1.f;
        ctx->RSSetViewports(1, &vp);

        drawFullscreenQuad(m_adjustVS, m_beautySmoothPS, m_adjustIL, m_fullscreenVB,
                           m_beautySmoothCB, sizeof(BeautySmoothCB), sit->second.srv);

        // 恢复
        ctx->OMSetRenderTargets(1, &prevRTV, prevDSV);
        if (prevRTV) prevRTV->Release();
        if (prevDSV) prevDSV->Release();
        ctx->RSSetViewports(1, &prevVP);
    }

    void applyBeautyAdjust(TexHandle srcTex, TexHandle dstTex,
                            int w, int h, const BeautyParams& params) override {
        if (!m_beautyAdjustPS) compileBeautyShaders();
        if (!m_beautyAdjustPS || !m_adjustVS) return;

        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return;
        ID3D11RenderTargetView* rtv = getOrCreateRTV(dstTex);
        if (!rtv) return;

        auto* ctx = g_dx11.context;

        // 更新constant buffer
        struct BeautyCB { float b0[4], b1[4]; };
        BeautyCB cbData = {};
        cbData.b0[0] = params.smooth;    // unused in adjust pass, kept for consistency
        cbData.b0[1] = params.whiten;
        cbData.b0[2] = params.redden;
        cbData.b0[3] = params.sharpen;
        cbData.b1[0] = params.eyeBrighten;
        cbData.b1[1] = params.imgW;
        cbData.b1[2] = params.imgH;
        cbData.b1[3] = 0.f;
        if (!m_beautyAdjustCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = sizeof(BeautyCB);
            cbd.ByteWidth = (cbd.ByteWidth + 15) & ~15;
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_beautyAdjustCB);
        }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_beautyAdjustCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &cbData, sizeof(cbData));
            ctx->Unmap(m_beautyAdjustCB, 0);
        }

        // 设置RT
        ID3D11RenderTargetView* prevRTV = nullptr;
        ID3D11DepthStencilView* prevDSV = nullptr;
        ctx->OMGetRenderTargets(1, &prevRTV, &prevDSV);
        UINT numVp = 1;
        D3D11_VIEWPORT prevVP;
        ctx->RSGetViewports(&numVp, &prevVP);

        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)w; vp.Height = (float)h; vp.MaxDepth = 1.f;
        ctx->RSSetViewports(1, &vp);

        drawFullscreenQuad(m_adjustVS, m_beautyAdjustPS, m_adjustIL, m_fullscreenVB,
                           m_beautyAdjustCB, sizeof(BeautyCB), sit->second.srv);

        // 恢复
        ctx->OMSetRenderTargets(1, &prevRTV, prevDSV);
        if (prevRTV) prevRTV->Release();
        if (prevDSV) prevDSV->Release();
        ctx->RSSetViewports(1, &prevVP);
    }

    void compileCursorShaders() {
        if (m_cursorVS) return;
        ID3DBlob* vsBlob = nullptr;
        if (!dx11CompileShader(kCursorVSSrc, "main", "vs_5_0", &vsBlob) || !vsBlob) { dbgPrint("[DX11] cursor VS compile failed!\n"); return; }
        g_dx11.device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_cursorVS);
        ID3DBlob* psBlob = nullptr;
        if (!dx11CompileShader(kCursorPSSrc, "main", "ps_5_0", &psBlob) || !psBlob) { dbgPrint("[DX11] cursor PS compile failed!\n"); vsBlob->Release(); return; }
        g_dx11.device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_cursorPS);
        psBlob->Release();

        // InputLayout: float2 pos
        D3D11_INPUT_ELEMENT_DESC lay[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        };
        g_dx11.device->CreateInputLayout(lay, 1, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &m_cursorIL);
        vsBlob->Release();

        // 4顶点triangle strip quad: [-1,-1]~[1,1]
        float verts[] = { -1.f,-1.f,  1.f,-1.f,  -1.f,1.f,  1.f,1.f };
        D3D11_BUFFER_DESC vbd = {};
        vbd.Usage = D3D11_USAGE_IMMUTABLE; vbd.ByteWidth = sizeof(verts); vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA vsd = {}; vsd.pSysMem = verts;
        g_dx11.device->CreateBuffer(&vbd, &vsd, &m_cursorVB);

        // Constant buffer: 32 bytes (8 floats)
        D3D11_BUFFER_DESC cbd = {};
        cbd.Usage = D3D11_USAGE_DYNAMIC; cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE; cbd.ByteWidth = 32; // 16-aligned
        g_dx11.device->CreateBuffer(&cbd, nullptr, &m_cursorCB);

        // 反色blend: result = src.rgb * (1 - dst.rgb)
        // SrcBlend=INV_DEST_COLOR: src*(1-dst), DestBlend=ZERO, BlendOp=ADD
        // 当src=白色(1,1,1)时: result = 1*(1-dst) = 1-dst → 完美反色
        D3D11_BLEND_DESC bd = {};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_INV_DEST_COLOR;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        // Alpha通道不变
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_dx11.device->CreateBlendState(&bd, &m_cursorInvertBlend);
    }

    void drawInvertCursor(float sx, float sy, float radius, int shape) override {
        if (radius < 1.0f) return;
        if (!g_dx11.context) return;
        compileCursorShaders();
        if (!m_cursorVS || !m_cursorPS || !m_cursorVB || !m_cursorIL || !m_cursorCB || !m_cursorInvertBlend) return;

        auto* ctx = g_dx11.context;
        int fbW = g_dx11.width, fbH = g_dx11.height;

        // 更新constant buffer
        struct CursorCBData {
            float sx, sy, invW, invH;  // cursorPos
            float radius, shape, pad1, pad2; // cursorParam
        };
        CursorCBData cbData = { sx, sy, 1.0f/fbW, 1.0f/fbH, radius, (float)shape, 0, 0 };
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_cursorCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &cbData, sizeof(cbData));
            ctx->Unmap(m_cursorCB, 0);
        }

        // MSAA模式: 先将MSAA RT resolve到backbuffer, 然后切换到非MSAA backbuffer绘制光标
        // 原因: 颗粒随机hash在MSAA下每个子样本结果不同, 导致"半颗粒半圆饼"
        if (g_dx11.msaaTex && g_dx11.msaaCount > 1) {
            // 解绑RT (resolve前必须解绑)
            ID3D11RenderTargetView* nullRTV = nullptr;
            ctx->OMSetRenderTargets(1, &nullRTV, nullptr);
            // MSAA → backbuffer resolve
            ID3D11Texture2D* backBuf = nullptr;
            g_dx11.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backBuf);
            if (backBuf) {
                ctx->ResolveSubresource(backBuf, 0, g_dx11.msaaTex, 0, DXGI_FORMAT_B8G8R8A8_UNORM);
                backBuf->Release();
            }
            // 标记: dx11Present需要知道已resolve, 避免重复resolve覆盖光标
            s_cursorAlreadyResolved = true;
        }

        // 保存当前RT/viewport
        ID3D11RenderTargetView* prevRTV = nullptr;
        ID3D11DepthStencilView* prevDSV = nullptr;
        ctx->OMGetRenderTargets(1, &prevRTV, &prevDSV);
        UINT numVp = 1; D3D11_VIEWPORT prevVP;
        ctx->RSGetViewports(&numVp, &prevVP);

        // 绑定非MSAA backbuffer RT (避免MSAA导致颗粒shader每子样本结果不一致)
        ID3D11RenderTargetView* rtv = g_dx11.rtv;
        if (!rtv) { if (prevRTV) prevRTV->Release(); if (prevDSV) prevDSV->Release(); return; }
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)fbW; vp.Height = (float)fbH; vp.MaxDepth = 1.f;
        ctx->RSSetViewports(1, &vp);

        // 设置shader
        ctx->VSSetShader(m_cursorVS, nullptr, 0);
        ctx->PSSetShader(m_cursorPS, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &m_cursorCB);
        ctx->PSSetConstantBuffers(0, 1, &m_cursorCB);

        // 设置顶点缓冲
        UINT stride = 2 * sizeof(float), off = 0;
        ctx->IASetInputLayout(m_cursorIL);
        ctx->IASetVertexBuffers(0, 1, &m_cursorVB, &stride, &off);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

        // 关闭depth/cull
        if (m_rasterizerState) ctx->RSSetState(m_rasterizerState);

        // 反色blend
        float blendFactor[4] = {0,0,0,0};
        ctx->OMSetBlendState(m_cursorInvertBlend, blendFactor, 0xFFFFFFFF);

        // 绘制4顶点quad
        ctx->Draw(4, 0);

        // 恢复
        ctx->OMSetRenderTargets(1, &prevRTV, prevDSV);
        if (prevRTV) prevRTV->Release();
        if (prevDSV) prevDSV->Release();
        ctx->RSSetViewports(1, &prevVP);
    }

private:
    struct MeshInfo { ID3D11Buffer* vb=nullptr; ID3D11Buffer* ib=nullptr; int indexCount=0,vertexCount=0; UINT stride=0; bool isDynamic=false; };
    BackendConfig m_cfg;
    ID3D11VertexShader* m_vs=nullptr; ID3D11PixelShader* m_ps=nullptr;
    ID3D11InputLayout* m_inputLayout=nullptr; ID3D11InputLayout* m_inputLayoutDyn=nullptr;
    ID3DBlob* m_vsBlob=nullptr;
    ID3D11BlendState* m_blendState=nullptr; ID3D11BlendState* m_eraseBlendState=nullptr;
    ID3D11SamplerState* m_samplerState=nullptr;
    ID3D11RasterizerState* m_rasterizerState=nullptr;
    int m_blendMode = 0; // 0=Normal, 1=Erase
    ID3D11Buffer* m_cbufVS=nullptr; ID3D11Buffer* m_cbufPS=nullptr;
    float m_forceOpaque = 0.0f;  // shader标志：强制不透明渲染
    float m_checkerMode = 0.0f;  // shader标志：棋盘格模式
    float m_checkerScaleX = 64.0f, m_checkerScaleY = 64.0f; // 棋盘格密度(每轴)
    bool m_tileMode = false; // WRAP寻址模式
    bool m_nearestFilter = false; // 最近邻过滤(像素点对点)
    ID3D11SamplerState* m_samplerWrap = nullptr;
    ID3D11SamplerState* m_samplerPoint = nullptr; // POINT过滤(像素点对点)
    std::unordered_map<MeshHandle, MeshInfo> m_meshes;
    std::unordered_map<MeshHandle, int> m_meshDiv;
    MeshHandle m_nextMeshId = 1;

    // GPU画笔
    ID3D11VertexShader* m_brushVS = nullptr;
    ID3D11PixelShader* m_brushPS = nullptr;
    ID3D11Buffer* m_brushCB = nullptr;
    ID3D11Buffer* m_brushVB = nullptr;
    size_t m_brushVBCap = 0;
    ID3D11InputLayout* m_brushIL = nullptr;
    ID3D11BlendState* m_brushPaintBlend = nullptr;   // MAX alpha (圆形/斜条/扁平)
    ID3D11BlendState* m_brushAirbrushBlend = nullptr; // ADD alpha (喷枪: 累积)
    ID3D11BlendState* m_brushEraseBlend = nullptr;
    ID3D11RasterizerState* m_brushRS = nullptr;
    ID3D11RasterizerState* m_brushRSNoScissor = nullptr;
    ID3D11RenderTargetView* m_savedRTV = nullptr;
    ID3D11DepthStencilView* m_savedDSV = nullptr;
    D3D11_VIEWPORT m_savedViewport = {};
    bool m_hasSavedViewport = false;
    TexHandle m_paintTexId = 0;
    std::unordered_map<TexHandle, ID3D11RenderTargetView*> g_brushRTVs;

    // GPU调光调色/模糊
    ID3D11VertexShader* m_adjustVS = nullptr;
    ID3D11PixelShader* m_adjustPS = nullptr;
    ID3D11PixelShader* m_blurPS = nullptr;
    ID3D11Buffer* m_adjustCB = nullptr;
    ID3D11Buffer* m_blurCB = nullptr;
    ID3D11Buffer* m_fullscreenVB = nullptr;

    // GPU反色光标
    ID3D11VertexShader* m_cursorVS = nullptr;
    ID3D11PixelShader* m_cursorPS = nullptr;
    ID3D11Buffer* m_cursorCB = nullptr;
    ID3D11Buffer* m_cursorVB = nullptr;  // 4顶点quad: [-1,-1] ~ [1,1]
    ID3D11InputLayout* m_cursorIL = nullptr;
    ID3D11BlendState* m_cursorInvertBlend = nullptr;  // dst = src*(1-dst) → 反色
    ID3D11InputLayout* m_adjustIL = nullptr;
    ID3D11BlendState* m_adjustBlend = nullptr;

    // Beauty shaders
    ID3D11PixelShader* m_beautySmoothPS = nullptr;
    ID3D11PixelShader* m_beautyAdjustPS = nullptr;
    ID3D11Buffer* m_beautySmoothCB = nullptr;
    ID3D11Buffer* m_beautyAdjustCB = nullptr;

    void compileAdjustShaders();
    void drawFullscreenQuad(ID3D11VertexShader* vs, ID3D11PixelShader* ps,
                            ID3D11InputLayout* il, ID3D11Buffer* vb,
                            ID3D11Buffer* cb, int cbSize,
                            ID3D11ShaderResourceView* srv);

    // Krita-style dab brush shaders
    void compileBrushShaders();

    bool compileShaders() {
        if (!dx11CompileShader(kVS, "main", "vs_5_0", &m_vsBlob)) return false;
        if (FAILED(g_dx11.device->CreateVertexShader(m_vsBlob->GetBufferPointer(), m_vsBlob->GetBufferSize(), nullptr, &m_vs))) return false;
        ID3DBlob* psBlob=nullptr;
        if (!dx11CompileShader(kPS, "main", "ps_5_0", &psBlob)) return false;
        if (FAILED(g_dx11.device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_ps))) { psBlob->Release(); return false; }
        psBlob->Release();

        D3D11_INPUT_ELEMENT_DESC lay5f[] = {
            {"POSITION",0,DXGI_FORMAT_R32G32B32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"TEXCOORD",0,DXGI_FORMAT_R32G32_FLOAT,0,12,D3D11_INPUT_PER_VERTEX_DATA,0},
        };
        if (FAILED(g_dx11.device->CreateInputLayout(lay5f, 2, m_vsBlob->GetBufferPointer(), m_vsBlob->GetBufferSize(), &m_inputLayout))) return false;

        D3D11_INPUT_ELEMENT_DESC lay4f[] = {
            {"POSITION",0,DXGI_FORMAT_R32G32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"TEXCOORD",0,DXGI_FORMAT_R32G32_FLOAT,0,8,D3D11_INPUT_PER_VERTEX_DATA,0},
        };
        if (FAILED(g_dx11.device->CreateInputLayout(lay4f, 2, m_vsBlob->GetBufferPointer(), m_vsBlob->GetBufferSize(), &m_inputLayoutDyn))) return false;

        D3D11_BUFFER_DESC cbd = {};
        cbd.Usage = D3D11_USAGE_DYNAMIC; cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        cbd.ByteWidth = 64; g_dx11.device->CreateBuffer(&cbd, nullptr, &m_cbufVS);
        cbd.ByteWidth = 32; g_dx11.device->CreateBuffer(&cbd, nullptr, &m_cbufPS);
        return true;
    }

    MeshHandle buildMesh(int div) {
        int vc = div*div, ic = (div-1)*(div-1)*6;
        std::vector<float> verts(vc*5);
        for (int j=0;j<div;++j) for(int i=0;i<div;++i){int o=(j*div+i)*5;verts[o]=(float)i/(div-1)*2-1;verts[o+1]=(float)j/(div-1)*2-1;verts[o+2]=0;verts[o+3]=(float)i/(div-1);verts[o+4]=(float)j/(div-1);}
        std::vector<unsigned int> idx(ic); int n=0;
        for(int j=0;j<div-1;++j) for(int i=0;i<div-1;++i){unsigned int tl=j*div+i,tr=tl+1,bl=(j+1)*div+i,br=bl+1;idx[n++]=tl;idx[n++]=bl;idx[n++]=tr;idx[n++]=tr;idx[n++]=bl;idx[n++]=br;}
        D3D11_BUFFER_DESC vbd={}; vbd.Usage=D3D11_USAGE_DYNAMIC; vbd.ByteWidth=verts.size()*sizeof(float); vbd.BindFlags=D3D11_BIND_VERTEX_BUFFER; vbd.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
        D3D11_SUBRESOURCE_DATA vsd={}; vsd.pSysMem=verts.data();
        ID3D11Buffer* vb=nullptr; g_dx11.device->CreateBuffer(&vbd,&vsd,&vb);
        D3D11_BUFFER_DESC ibd={}; ibd.ByteWidth=idx.size()*sizeof(unsigned int); ibd.BindFlags=D3D11_BIND_INDEX_BUFFER;
        D3D11_SUBRESOURCE_DATA isd={}; isd.pSysMem=idx.data();
        ID3D11Buffer* ib=nullptr; g_dx11.device->CreateBuffer(&ibd,&isd,&ib);
        MeshHandle h=m_nextMeshId++; m_meshes[h]={vb,ib,ic,vc,5*(UINT)sizeof(float),false}; m_meshDiv[h]=div; return h;
    }
};

void DX11Backend::compileBrushShaders() {
    ID3DBlob* vsBlob = nullptr, *psBlob = nullptr;
    if (!dx11CompileShader(kBrushVSSrc, "main", "vs_5_0", &vsBlob) || !vsBlob) {
        dbgPrint("[DX11] brush VS compilation failed!\n");
    }
    if (!dx11CompileShader(kBrushPSSrc, "main", "ps_5_0", &psBlob) || !psBlob) {
        dbgPrint("[DX11] brush PS compilation failed!\n");
    }
    if (vsBlob) { g_dx11.device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_brushVS); vsBlob->Release(); }
    if (psBlob) { g_dx11.device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_brushPS); psBlob->Release(); }
}

void DX11Backend::compileAdjustShaders() {
    ID3DBlob* vsBlob = nullptr, *psBlob = nullptr, *blurBlob = nullptr;
    // 编译adjust VS
    if (!dx11CompileShader(kAdjustVSSrc, "main", "vs_5_0", &vsBlob) || !vsBlob) {
        dbgPrint("[DX11] adjust VS compilation failed!\n");
        return;
    }
    g_dx11.device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_adjustVS);
    // input layout: float2 pos, float2 uv
    D3D11_INPUT_ELEMENT_DESC lay[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    g_dx11.device->CreateInputLayout(lay, 2, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &m_adjustIL);
    vsBlob->Release();

    // 编译adjust PS
    if (!dx11CompileShader(kAdjustPSSrc, "main", "ps_5_0", &psBlob) || !psBlob) {
        dbgPrint("[DX11] adjust PS compilation failed!\n");
        return;
    }
    g_dx11.device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_adjustPS);
    psBlob->Release();

    // 编译blur PS
    if (!dx11CompileShader(kBlurPSSrc, "main", "ps_5_0", &blurBlob) || !blurBlob) {
        dbgPrint("[DX11] blur PS compilation failed!\n");
    } else {
        g_dx11.device->CreatePixelShader(blurBlob->GetBufferPointer(), blurBlob->GetBufferSize(), nullptr, &m_blurPS);
        blurBlob->Release();
    }

    // 创建全屏quad顶点缓冲: 4顶点 triangle strip, 2 triangles covering [-1,1]
    // pos(xy), uv
    float verts[] = {
        -1.f, -1.f,  0.f, 1.f,
         1.f, -1.f,  1.f, 1.f,
        -1.f,  1.f,  0.f, 0.f,
         1.f,  1.f,  1.f, 0.f,
    };
    D3D11_BUFFER_DESC vbd = {};
    vbd.Usage = D3D11_USAGE_IMMUTABLE;
    vbd.ByteWidth = sizeof(verts);
    vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vsd = {};
    vsd.pSysMem = verts;
    g_dx11.device->CreateBuffer(&vbd, &vsd, &m_fullscreenVB);

    // 不透明blend state (替换模式: 直接写入)
    D3D11_BLEND_DESC bd = {};
    bd.RenderTarget[0].BlendEnable = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    g_dx11.device->CreateBlendState(&bd, &m_adjustBlend);
}

void DX11Backend::drawFullscreenQuad(ID3D11VertexShader* vs, ID3D11PixelShader* ps,
                                      ID3D11InputLayout* il, ID3D11Buffer* vb,
                                      ID3D11Buffer* cb, int cbSize,
                                      ID3D11ShaderResourceView* srv) {
    auto* ctx = g_dx11.context;

    // 解绑PS SRV避免resource hazard
    ID3D11ShaderResourceView* nullSRV[1] = { nullptr };

    // 设置shader
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &cb);
    ctx->PSSetConstantBuffers(0, 1, &cb);

    // 设置顶点缓冲
    UINT stride = 4 * sizeof(float);
    UINT off = 0;
    ctx->IASetInputLayout(il);
    ctx->IASetVertexBuffers(0, 1, &vb, &stride, &off);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

    // 绑定src texture
    ctx->PSSetShaderResources(0, 1, &srv);
    ctx->PSSetSamplers(0, 1, &m_samplerState);

    // 关闭depth, 关闭culling
    if (m_rasterizerState) ctx->RSSetState(m_rasterizerState);
    // 不透明blend
    float blendFactor[4] = {0,0,0,0};
    ctx->OMSetBlendState(m_adjustBlend, blendFactor, 0xFFFFFFFF);

    // 绘制4顶点triangle strip
    ctx->Draw(4, 0);

    // 解绑SRV
    ctx->PSSetShaderResources(0, 1, nullSRV);
}

Backend* createBackend() { return new DX11Backend(); }
void destroyBackend(Backend* b) { delete b; }

int precompileBuiltinShaders() {
    struct Item { const char* src; const char* target; };
    const Item items[] = {
        {kVS, "vs_5_0"},
        {kPS, "ps_5_0"},
    };
    int ok = 0;
    for (const auto& it : items) {
        ID3DBlob* blob = nullptr;
        if (dx11CompileShader(it.src, "main", it.target, &blob) && blob) {
            ++ok;
            blob->Release();
        }
    }
    return ok;
}

} // namespace render

extern "C" void* dx11GetTextureSRV(uint32_t handle) {
    auto it = render::g_dx11Textures.find(handle);
    return it != render::g_dx11Textures.end() ? (void*)it->second.srv : nullptr;
}

extern "C" uint32_t dx11CreateTexture(const uint8_t* rgba, int w, int h) {
    return render::g_backend ? (uint32_t)render::g_backend->createTexture(rgba, w, h) : 0;
}
extern "C" void dx11DestroyTexture(uint32_t h) {
    if (render::g_backend) render::g_backend->destroyTexture((render::TexHandle)h);
}
extern "C" void dx11UpdateTexture(uint32_t handle, const uint8_t* rgba, int w, int h) {
    if (render::g_backend) render::g_backend->updateTextureData((render::TexHandle)handle, rgba, w, h);
}

extern "C" uint32_t dx11CreateSharedColorTexture(int w, int h, void** outTex2D) {
    if (outTex2D) *outTex2D = nullptr;
    if (!g_dx11.device || w <= 0 || h <= 0) return 0;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    render::DX11Tex e;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &e.tex)))
        return 0;
    D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
    svd.Format = td.Format;
    svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    svd.Texture2D.MipLevels = 1;
    if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) {
        e.tex->Release();
        return 0;
    }
    e.w = w;
    e.h = h;
    uint32_t id = render::g_nextTexId++;
    render::g_dx11Textures[id] = e;
    if (outTex2D)
        *outTex2D = e.tex;
    return id;
}

// 非共享 DEFAULT 纹理 — 展示帧采样用 (禁直接采 interop 共享纹理, 否则每帧 GL↔DX 同步锁死 ~100fps)
extern "C" uint32_t dx11CreateColorTexture(int w, int h) {
    if (!g_dx11.device || w <= 0 || h <= 0) return 0;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    render::DX11Tex e;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &e.tex)))
        return 0;
    D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
    svd.Format = td.Format;
    svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    svd.Texture2D.MipLevels = 1;
    if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) {
        e.tex->Release();
        return 0;
    }
    e.w = w;
    e.h = h;
    uint32_t id = render::g_nextTexId++;
    render::g_dx11Textures[id] = e;
    return id;
}

extern "C" bool dx11CopyTexture(uint32_t dstId, uint32_t srcId) {
    if (!g_dx11.context || !dstId || !srcId) return false;
    auto dit = render::g_dx11Textures.find(dstId);
    auto sit = render::g_dx11Textures.find(srcId);
    if (dit == render::g_dx11Textures.end() || sit == render::g_dx11Textures.end())
        return false;
    if (!dit->second.tex || !sit->second.tex) return false;
    if (dit->second.w != sit->second.w || dit->second.h != sit->second.h)
        return false;
    g_dx11.context->CopyResource(dit->second.tex, sit->second.tex);
    return true;
}

extern "C" uint32_t dx11CreateStreamingTexture(int w, int h) {
    return render::g_backend
               ? (uint32_t)render::g_backend->createStreamingTexture(w, h)
               : 0;
}

// ============================================================================
// 全屏 alpha-blend 叠加渲染（粒子系统用）
// ============================================================================
static ID3D11VertexShader* s_overlayVS = nullptr;
static ID3D11VertexShader* s_overlayVSFlip = nullptr;
static ID3D11PixelShader* s_overlayPS = nullptr;
static ID3D11InputLayout* s_overlayIL = nullptr;

static const char* kOverlayVS = R"(
struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VS_OUT main(uint vid : SV_VertexID) {
    VS_OUT o;
    float2 pts[4] = { float2(-1,-1), float2(1,-1), float2(-1,1), float2(1,1) };
    // PBO回读路径: glReadPixels bottom-up → DX row0=GL底 → 需V翻转
    float2 uvs[4] = { float2(0,0), float2(1,0), float2(0,1), float2(1,1) };
    o.pos = float4(pts[vid], 0, 1);
    o.uv = uvs[vid];
    return o;
}
)";
static const char* kOverlayVSFlip = R"(
struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VS_OUT main(uint vid : SV_VertexID) {
    VS_OUT o;
    float2 pts[4] = { float2(-1,-1), float2(1,-1), float2(-1,1), float2(1,1) };
    // 零拷贝 interop: GL FBO 与 DX 共享同一 D3D 纹理，屏幕Y与纹理V同向
    float2 uvs[4] = { float2(0,1), float2(1,1), float2(0,0), float2(1,0) };
    o.pos = float4(pts[vid], 0, 1);
    o.uv = uvs[vid];
    return o;
}
)";
static const char* kOverlayPS = R"(
cbuffer CB : register(b0) {
    float useMask;
    float _pad0;
    float2 imageCenter;
    float2 imageDisp;
    float2 cosSin;
};
Texture2D uTex : register(t0);
Texture2D uMask : register(t1);
SamplerState uSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PS_IN i) : SV_Target {
    float4 c = uTex.Sample(uSamp, i.uv);
    if (useMask > 0.5) {
        float2 d = i.pos.xy - imageCenter;
        float lx = cosSin.x * d.x + cosSin.y * d.y;
        float ly = -cosSin.y * d.x + cosSin.x * d.y;
        float2 iuv = float2(lx / max(imageDisp.x, 1e-3) + 0.5,
                            ly / max(imageDisp.y, 1e-3) + 0.5);
        float m = 0.0;
        if (all(iuv >= 0.0) && all(iuv <= 1.0))
            m = uMask.Sample(uSamp, iuv).r;
        c *= m; // 预乘 alpha: 曲线外完全透明
    }
    return c;
}
)";

struct OverlayCB {
    float useMask;
    float pad0;
    float imageCenter[2];
    float imageDisp[2];
    float cosSin[2];
};
static ID3D11Buffer* s_overlayCB = nullptr;

void dx11DrawTexturedRect(uint32_t texId, int x, int y, int w, int h, bool alphaBlend, bool flipY);
void dx11DrawTexturedRectMasked(uint32_t texId, int x, int y, int w, int h, bool alphaBlend, bool flipY,
                                ID3D11ShaderResourceView* maskSrv, const float* imageMap8);

void dx11DrawFullscreen(uint32_t texId, bool alphaBlend, bool flipY) {
    dx11DrawTexturedRect(texId, 0, 0, g_dx11.width, g_dx11.height, alphaBlend, flipY);
}

// imageMap8: useMask, pad, centerX, centerY, dispW, dispH, cosR, sinR (可空)
void dx11DrawTexturedRectMasked(uint32_t texId, int x, int y, int w, int h, bool alphaBlend, bool flipY,
                                ID3D11ShaderResourceView* maskSrv, const float* imageMap8) {
    if (!g_dx11.context || !g_dx11.rtv || w <= 0 || h <= 0) return;

    ID3D11RenderTargetView* rtv = g_dx11.msaaRtv ? g_dx11.msaaRtv : g_dx11.rtv;
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);

    if (!s_overlayVS) {
        ID3DBlob* vsBlob = nullptr, *psBlob = nullptr, *vsFlipBlob = nullptr;
        dx11CompileShader(kOverlayVS, "main", "vs_5_0", &vsBlob);
        dx11CompileShader(kOverlayVSFlip, "main", "vs_5_0", &vsFlipBlob);
        dx11CompileShader(kOverlayPS, "main", "ps_5_0", &psBlob);
        if (vsBlob) g_dx11.device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &s_overlayVS);
        if (vsFlipBlob) g_dx11.device->CreateVertexShader(vsFlipBlob->GetBufferPointer(), vsFlipBlob->GetBufferSize(), nullptr, &s_overlayVSFlip);
        if (psBlob) g_dx11.device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &s_overlayPS);
        if (vsBlob) vsBlob->Release();
        if (vsFlipBlob) vsFlipBlob->Release();
        if (psBlob) psBlob->Release();
    }
    ID3D11VertexShader* vs = (flipY && s_overlayVSFlip) ? s_overlayVSFlip : s_overlayVS;
    if (!vs || !s_overlayPS) return;

    ID3D11ShaderResourceView* srv = (ID3D11ShaderResourceView*)dx11GetTextureSRV(texId);
    if (!srv) return;

    if (!s_overlayCB) {
        D3D11_BUFFER_DESC cbd = {};
        cbd.ByteWidth = 32;
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g_dx11.device->CreateBuffer(&cbd, nullptr, &s_overlayCB);
    }

    OverlayCB cb = {};
    if (maskSrv && imageMap8) {
        cb.useMask = imageMap8[0];
        cb.imageCenter[0] = imageMap8[2];
        cb.imageCenter[1] = imageMap8[3];
        cb.imageDisp[0] = imageMap8[4];
        cb.imageDisp[1] = imageMap8[5];
        cb.cosSin[0] = imageMap8[6];
        cb.cosSin[1] = imageMap8[7];
    }
    if (s_overlayCB) {
        D3D11_MAPPED_SUBRESOURCE mapped;
        if (SUCCEEDED(g_dx11.context->Map(s_overlayCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            memcpy(mapped.pData, &cb, sizeof(cb));
            g_dx11.context->Unmap(s_overlayCB, 0);
        }
        g_dx11.context->PSSetConstantBuffers(0, 1, &s_overlayCB);
    }

    D3D11_VIEWPORT vp = {};
    vp.TopLeftX = (float)x;
    vp.TopLeftY = (float)y;
    vp.Width = (float)w;
    vp.Height = (float)h;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);

    g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_dx11.context->IASetInputLayout(nullptr);
    g_dx11.context->VSSetShader(vs, nullptr, 0);
    g_dx11.context->PSSetShader(s_overlayPS, nullptr, 0);
    ID3D11ShaderResourceView* srvs[2] = { srv, maskSrv };
    g_dx11.context->PSSetShaderResources(0, 2, srvs);

    static ID3D11SamplerState* s_overlaySamp = nullptr;
    if (!s_overlaySamp) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        g_dx11.device->CreateSamplerState(&sd, &s_overlaySamp);
    }
    g_dx11.context->PSSetSamplers(0, 1, &s_overlaySamp);

    static ID3D11BlendState* s_overlayBlend = nullptr;
    if (alphaBlend && !s_overlayBlend) {
        D3D11_BLEND_DESC bd = {};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_dx11.device->CreateBlendState(&bd, &s_overlayBlend);
    }
    if (s_overlayBlend) {
        g_dx11.context->OMSetBlendState(s_overlayBlend, nullptr, 0xFFFFFFFF);
    }

    g_dx11.context->Draw(4, 0);

    ID3D11ShaderResourceView* nullSrv[2] = {};
    g_dx11.context->PSSetShaderResources(0, 2, nullSrv);

    D3D11_VIEWPORT full = {};
    full.Width = (float)g_dx11.width;
    full.Height = (float)g_dx11.height;
    full.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &full);
}

// 仅在目标矩形内混合 — ImageArea 小图粒子勿全屏 4K blend (否则帧率锁死 ~100)
void dx11DrawTexturedRect(uint32_t texId, int x, int y, int w, int h, bool alphaBlend, bool flipY) {
    dx11DrawTexturedRectMasked(texId, x, y, w, h, alphaBlend, flipY, nullptr, nullptr);
}

void dx11DrawFullscreen(uint32_t texId, bool alphaBlend) {
    dx11DrawFullscreen(texId, alphaBlend, false);
}

int dx11PrecompileRenderShaders() {
    int ok = render::precompileBuiltinShaders();
    struct Item { const char* src; const char* target; };
    const Item items[] = {
        {kOverlayVS, "vs_5_0"},
        {kOverlayVSFlip, "vs_5_0"},
        {kOverlayPS, "ps_5_0"},
        {render::kCursorVSSrc, "vs_5_0"},
        {render::kCursorPSSrc, "ps_5_0"},
    };
    for (const auto& it : items) {
        ID3DBlob* blob = nullptr;
        if (dx11CompileShader(it.src, "main", it.target, &blob) && blob) {
            ++ok;
            blob->Release();
        }
    }
    return ok;
}

#endif // FCC_USE_DX11
