// ============================================================================
// procedural_textures3.cpp — 程序化贴图生成器 (Part 3: 蒸汽+激光+墨渍+毛玻璃+裂纹+图集)
// ============================================================================
#include "procedural_textures.h"
#include "noise_engine.h"
#include <cmath>
#include <algorithm>

namespace ptex {

static Texture makeTex(int w, int h) {
    Texture t;
    t.width = w;
    t.height = h;
    t.data.resize((size_t)w * h * 4, 0);
    return t;
}

// ============================================================================
// 蒸汽粒子贴图 — 真实弥散蒸汽 (非预乘alpha)
// 不规则形状 + 多层噪声密度 + 底密顶疏 + 软边缘
// ============================================================================
Texture generateSteam(const SteamParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    PerlinNoise2D perlin2(p.seed + 30);
    PerlinNoise2D perlin3(p.seed + 70);
    float cx = w * 0.5f, cy = h * 0.5f;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float nx = (x - cx) / (w * 0.5f);
            float ny = -(y - cy) / (h * 0.5f); // 上=正
            // 非对称形状: 底部宽, 向上扩散并变稀
            float spread = 1.0f + std::max(0.0f, ny) * 0.4f; // 上部更宽
            float ax = nx / spread;
            float r = sqrtf(ax * ax + ny * ny * 0.8f);
            // 多频率边缘扰动: 大尺度(形态) + 中尺度(团块) + 小尺度(细节)
            float warp1 = fbm2D(perlin, nx * 1.8f, ny * 2.5f, 4) * 0.3f;
            float warp2 = turbulence2D(perlin2, nx * 4.0f, ny * 5.0f, 4) * 0.12f;
            float shape = p.softness * 0.8f + warp1 + warp2 - r;
            float aa = clamp01(shape * 2.5f);
            aa = aa * aa * (3.0f - 2.0f * aa); // smoothstep
            if (aa < 0.005f) continue;
            // 密度: 多层翻滚
            // 大尺度: 蒸汽团块分布
            float billow1 = turbulence2D(perlin2, nx * p.billowScale * 0.5f, ny * p.billowScale * 0.7f, 5);
            // 小尺度: 蒸汽纤维感
            float billow2 = turbulence2D(perlin3, nx * p.billowScale * 2.0f, ny * p.billowScale * 1.5f, 3) * 0.3f;
            // 底部密度高(刚产生的蒸汽浓密), 上部稀疏(消散中)
            float heightFade = 1.0f - clamp01(ny * 0.6f) * 0.5f;
            float density = aa * (0.35f + billow1 * 0.55f + billow2) * heightFade;
            density = clamp01(density);
            // 白色蒸汽, 非预乘; 轻微暖色调 (非冷蓝)
            Color c = {0.94f + billow1 * 0.03f, 0.94f + billow1 * 0.03f, 0.93f + billow1 * 0.02f, density};
            packRGBA(t.pixel(x, y), c);
        }
    }
    return t;
}

// 云雾 10 模型预览贴图 (体积外观由 FS dens 主导; 此处供图集/命名一致)
Texture generateSteamVariant(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    SteamParams sp;
    sp.width = 256; sp.height = 256;
    sp.seed = seed + (uint32_t)variant * 17u;
    // 形态略分: 汽/毒偏竖, 云中等, 雾更软更散
    static const float soft[10]  = {0.55f,0.68f,0.52f,0.58f,0.72f,0.70f,0.65f,0.62f,0.80f,0.78f};
    static const float billow[10]= {3.2f,2.6f,3.8f,3.5f,2.2f,2.0f,2.4f,2.3f,1.6f,1.8f};
    sp.softness = soft[variant];
    sp.billowScale = billow[variant];
    Texture t = generateSteam(sp);
    // 染色: 白汽/白云保持亮白; 毒气上色; 乌云压暗
    float R=0.96f, G=0.97f, B=0.98f, mul=1.0f;
    switch (variant) {
    case 0: R=0.96f; G=0.98f; B=1.00f; break;          // 水蒸气01
    case 1: R=1.00f; G=0.97f; B=0.93f; break;          // 水蒸气02
    case 2: R=0.55f; G=0.90f; B=0.20f; mul=0.95f; break; // 毒气01
    case 3: R=0.65f; G=0.35f; B=0.85f; mul=0.95f; break; // 毒气02
    case 4: R=1.00f; G=1.00f; B=1.00f; break;          // 水汽白云
    case 5: R=0.95f; G=0.97f; B=1.00f; break;          // 白云02
    case 6: R=0.35f; G=0.37f; B=0.42f; mul=0.85f; break; // 乌云01
    case 7: R=0.28f; G=0.30f; B=0.36f; mul=0.80f; break; // 乌云02
    case 8: R=0.94f; G=0.96f; B=0.97f; mul=0.90f; break; // 雾气01
    default:R=0.88f; G=0.93f; B=0.98f; mul=0.88f; break; // 雾气02
    }
    for (int i = 0; i < t.width * t.height; i++) {
        uint8_t* p = &t.data[i * 4];
        if (p[3] < 2) continue;
        p[0] = (uint8_t)std::min(255.0f, p[0] * R * mul);
        p[1] = (uint8_t)std::min(255.0f, p[1] * G * mul);
        p[2] = (uint8_t)std::min(255.0f, p[2] * B * mul);
    }
    return t;
}

// ============================================================================
// 激光纹理
// ============================================================================
Texture generateLaser(const LaserParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float fx = (float)x / w, fy = (float)y / h;
            float distFromCenter = fabsf(fx - 0.5f) * 2.0f; // [0,1]
            // 核心
            float core = clamp01(1.0f - distFromCenter / (p.coreWidth * 2.0f));
            // 辉光
            float glow = clamp01(1.0f - distFromCenter);
            glow = powf(glow, p.glowFalloff);
            // 沿长度方向轻微脉动
            float pulse = 0.9f + sinf(fy * 20.0f) * 0.1f;
            Color coreColor = hsl2rgb(p.hue, 0.3f, 0.95f);
            Color glowColor = hsl2rgb(p.hue, 1.0f, 0.5f);
            Color c = {
                lerp(glowColor.r, coreColor.r, core) * pulse,
                lerp(glowColor.g, coreColor.g, core) * pulse,
                lerp(glowColor.b, coreColor.b, core) * pulse,
                std::max(core, glow * 0.6f)
            };
            packRGBA(t.pixel(x, y), c);
        }
    }
    return t;
}

// ============================================================================
// 墨渍纹理
// ============================================================================
Texture generateInk(const InkParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    PerlinNoise2D perlin2(p.seed + 600);

    float cx = w * 0.5f, cy = h * 0.5f;
    float radius = std::min(w, h) * 0.5f * p.spread;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float dx = (x - cx) / radius;
            float dy = (y - cy) / radius;
            float r = sqrtf(dx * dx + dy * dy);
            // 不规则边缘 (噪声扰动)
            float angle = atan2f(dy, dx);
            float edgeNoise = fbm2D(perlin, cosf(angle) * 2.0f, sinf(angle) * 2.0f, 4) * 0.3f + 0.7f;
            float inkShape = edgeNoise;
            float aa = clamp01((inkShape - r) * 8.0f);
            if (aa > 0.01f) {
                // 内部纹理 (浓淡变化)
                float inner = turbulence2D(perlin2, dx * 3.0f + 0.5f, dy * 3.0f + 0.5f, 4);
                float density = clamp01(aa * (0.6f + inner * 0.4f));
                Color c = hsl2rgb(p.hue, p.saturation, 0.2f + inner * 0.15f, density);
                packRGBA(t.pixel(x, y), c);
            }
        }
    }
    // 飞溅点
    for (int i = 0; i < p.splatterCount; i++) {
        float sa = perlin.noise(i * 17.3f, 3) * 3.14159f;
        float sd = 0.5f + fabsf(perlin2.noise(i * 7.1f, 2)) * 0.5f;
        float sr = 0.03f + fabsf(perlin.noise(i * 11.0f, 1)) * 0.05f;
        float sx = cx / w + cosf(sa) * sd * 0.4f;
        float sy = cy / h + sinf(sa) * sd * 0.4f;
        int sxi = (int)(sx * w), syi = (int)(sy * h);
        int srad = (int)(sr * std::min(w, h));
        for (int dy2 = -srad; dy2 <= srad; dy2++) {
            for (int dx2 = -srad; dx2 <= srad; dx2++) {
                int px = sxi + dx2, py = syi + dy2;
                if (px < 0 || px >= w || py < 0 || py >= h) continue;
                float d = sqrtf((float)(dx2*dx2 + dy2*dy2)) / srad;
                if (d < 1.0f) {
                    float a = (1.0f - d) * 0.8f;
                    uint8_t* p4 = t.pixel(px, py);
                    Color c = hsl2rgb(p.hue, p.saturation, 0.2f, a);
                    p4[0] = (uint8_t)(c.r * 255 * a + p4[0] * (1-a));
                    p4[1] = (uint8_t)(c.g * 255 * a + p4[1] * (1-a));
                    p4[2] = (uint8_t)(c.b * 255 * a + p4[2] * (1-a));
                    p4[3] = (uint8_t)std::max((float)p4[3], a * 255);
                }
            }
        }
    }
    return t;
}

// ============================================================================
// 毛玻璃纹理
// ============================================================================
Texture generateFrostedGlass(const FrostedGlassParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    PerlinNoise2D perlin2(p.seed + 80);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float fx = (float)x / w, fy = (float)y / h;
            // 多层噪声叠加
            float n1 = fbm2D(perlin, fx * p.noiseScale, fy * p.noiseScale, 5) * 0.5f + 0.5f;
            float n2 = turbulence2D(perlin2, fx * p.noiseScale * 2.0f, fy * p.noiseScale * 2.0f, 4);
            // 毛玻璃效果: 高频噪声 + 半透明
            float frost = n1 * 0.6f + n2 * 0.4f;
            // 细微划痕
            float scratch = 0;
            for (int s = 0; s < 3; s++) {
                float angle = perlin.noise(s * 10, 0) * 3.14159f;
                float proj = fx * cosf(angle) + fy * sinf(angle);
                scratch += clamp01(1.0f - fabsf(sinf(proj * 50.0f + s)) * 0.1f) * 0.05f;
            }
            frost = clamp01(frost + scratch);
            Color c = {
                0.85f + frost * 0.15f,
                0.88f + frost * 0.12f,
                0.92f + frost * 0.08f,
                p.opacity + frost * 0.2f
            };
            packRGBA(t.pixel(x, y), c);
        }
    }
    return t;
}

// ============================================================================
// 裂纹纹理
// ============================================================================
Texture generateCrack(const CrackParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float fx = (float)x / w, fy = (float)y / h;
            VoronoiResult vor = voronoi2D(fx, fy, p.density, p.seed);
            // 裂纹宽度 (f2-f1差值小的地方 = 边缘)
            float edgeNarrow = clamp01(vor.edge * 20.0f);
            // 裂纹粗糙度
            float rough = turbulence2D(perlin, fx * p.density * 5.0f, fy * p.density * 5.0f, 4);
            float crackMask = 1.0f - edgeNarrow;
            crackMask *= (0.7f + rough * 0.3f);
            // 裂纹宽度
            float crackWidth = clamp01(1.0f - vor.edge * p.density * 10.0f / p.crackWidth);
            crackWidth = powf(crackWidth, 3.0f);
            if (crackWidth > 0.01f) {
                Color dark = {0.1f, 0.08f, 0.06f, crackWidth};
                packRGBA(t.pixel(x, y), dark);
            } else {
                // 非裂纹区域: 半透明背景
                float n = fbm2D(perlin, fx * 3.0f, fy * 3.0f, 3) * 0.5f + 0.5f;
                Color c = {0.5f + n * 0.3f, 0.48f + n * 0.3f, 0.45f + n * 0.3f, 0.15f};
                packRGBA(t.pixel(x, y), c);
            }
        }
    }
    return t;
}

// ============================================================================
// 纹理图集构建 — shelf行排(支持140+贴图) + #1873(风主#8718)硬件受限分页
// ============================================================================
 TextureAtlas TextureAtlas::build(const Texture* textures, int count,
                                  int padding, int maxDim) {
    TextureAtlas atlas;
    if (count <= 0) return atlas;
    if (maxDim <= 0) maxDim = 8192;   // 无GL上下文兜底(正常路径传硬件限制)

    // === Shelf rect packing — 按高度分行, 每行从左到右放置 ===
    struct Item { int idx; int w; int h; };
    std::vector<Item> items;
    items.reserve(count);
    for (int i = 0; i < count; i++) {
        // 跳过0x0纹理(从atlas移除的类型: 闪电/蒸汽/烟雾/蒲公英等)
        if (textures[i].width <= 0 || textures[i].height <= 0) continue;
        items.push_back({i, textures[i].width + padding * 2,
                         textures[i].height + padding * 2});
    }
    std::sort(items.begin(), items.end(),
              [](const Item& a, const Item& b) {
                  if (a.h != b.h) return a.h > b.h;
                  return a.w > b.w;
              });

    int64_t totalArea = 0;
    int maxW = 0;
    for (auto& it : items) {
        totalArea += (int64_t)it.w * it.h;
        maxW = std::max(maxW, it.w);
    }
    int pageW = (int)std::sqrt((double)totalArea) + 16;
    pageW = std::max(pageW, maxW);
    pageW = (pageW + 63) & ~63;
    // #1873(风主#8718): 页宽只受硬件限制钳制 — 超限内容溢出到新页而非截断
    if (pageW > maxDim) pageW = maxDim;

    struct Shelf { int y; int h; int curX; };
    std::vector<Shelf> shelves;
    std::vector<int> posX(count), posY(count), pageOf(count, 0);
    int pageCount = 1;
    int curH = 0;          // 当前页内容高度
    int maxPageH = 0;      // 全页最大内容高度(统一页尺寸)

    for (auto& it : items) {
        int placed = 0;
        for (auto& sh : shelves) {
            if (sh.h >= it.h && pageW - sh.curX >= it.w) {
                posX[it.idx] = sh.curX;
                posY[it.idx] = sh.y;
                sh.curX += it.w;
                placed = 1;
                break;
            }
        }
        if (!placed) {
            // 页高度溢出硬件限制 → 开新页(shelves清空重排)
            if (curH + it.h > maxDim) {
                maxPageH = std::max(maxPageH, curH);
                ++pageCount;
                shelves.clear();
                curH = 0;
            }
            shelves.push_back({curH, it.h, it.w});
            posX[it.idx] = 0;
            posY[it.idx] = curH;
            pageOf[it.idx] = pageCount - 1;
            curH += it.h;
        }
    }
    maxPageH = std::max(maxPageH, curH);
    int pageH = (maxPageH + 63) & ~63;
    if (pageH > maxDim) pageH = maxDim;   // 单槽≤maxDim时不可达(防病态)

    // 统一页尺寸分配CPU镜像(GL_TEXTURE_2D_ARRAY同层尺寸要求)
    atlas.pages.assign(pageCount, makeTex(pageW, pageH));

    for (int i = 0; i < count; i++) {
        const Texture& src = textures[i];
        // 跳过0x0纹理(从atlas移除的类型)
        if (src.width <= 0 || src.height <= 0) {
            atlas.entries.push_back(AtlasEntry{}); // 占位，保持索引对齐
            continue;
        }
        int px = posX[i] + padding;
        int py = posY[i] + padding;

        AtlasEntry e;
        e.page = pageOf[i];
        e.x = px; e.y = py;
        e.w = src.width; e.h = src.height;
        e.u0 = (float)px / (float)pageW;
        e.v0 = (float)py / (float)pageH;
        e.u1 = (float)(px + src.width) / (float)pageW;
        e.v1 = (float)(py + src.height) / (float)pageH;

        for (int y = 0; y < src.height; y++) {
            if (!src.data.empty())
                memcpy(atlas.pages[e.page].pixel(px, py + y),
                       src.pixel(0, y), src.width * 4);
        }
        atlas.entries.push_back(e);
    }

    return atlas;
}

} // namespace ptex
