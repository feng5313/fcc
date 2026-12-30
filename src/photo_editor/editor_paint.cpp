// ============================================================================
// fcc Photo Editor — Painting & Selection Tools
// editor_paint.cpp: 画笔/橡皮擦/填充/渐变/文字/取色 + 选区操作
// ============================================================================
#include "editor_paint.h"
#include "../rand_util.h"
#include "editor_history.h"
#include "editor_ui.h"     // bakeAdjustForEdit (需求#2734-6)
#include "../viewer.h"     // g_viewer.needsUpdate (需求#2734: cut/paste/delete viewer缓存刷新)
#include "../renderer.h"   // buildImageMVP_FBO (#2738 copy合成GPU管线)
#include "../i18n.h"
#include "../curve.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <climits>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <queue>
#include <thread>
#include <unordered_map>

// UTF-8 → UTF-16 转换：由 str_convert.h 提供。
// 注意：必须放在 namespace editor 之外，否则 using 会嵌套出 editor::fcc::。
#include "str_convert.h"
#include "math_const.h"   // refine4 P1-4: PI 常量单源

namespace editor {

// 前向声明: GPU辅助定义在文件后部(#2738区), floodFill/drawGradient等
// 纯GPU化函数(editor_paint前部)使用点在定义之前
static render::TexHandle gpuLayerTex(Layer* l);
static void gpuSyncPixelsFromTex(Layer* l, int x0, int y0, int w, int h);

// ============================================================================
// 填充 — (#2741①) 纯GPU: compute shader scanline span队列传播(容差匹配+
// clipTex范围限制) + PS apply直写(blendOver公式); CPU零逐像素。
// readback仅undo持久层bbox落地(与#2738同一红线口径)。
// ============================================================================
void floodFill(Layer* l, int sx, int sy, const uint8_t fill[4],
               float tol, bool contig, const Selection* sel,
               int channelMask) {
    if (!l||sx<0||sx>=l->w||sy<0||sy>=l->h) return;
    if ((channelMask & 0xF) == 0) return;
    auto* B = render::g_backend;
    if (!B) { fprintf(stderr, "[editor] floodFill: no GPU backend\n"); return; }
    render::TexHandle tex = gpuLayerTex(l);
    if (!tex) { fprintf(stderr, "[editor] floodFill: layer texture unavailable\n"); return; }
    // 选区→clip纹理(A=强度, 无选区=全画布); GPU失败直接报错, 禁止CPU回退
    render::TexHandle clipTex = render::INVALID_TEX;
    bool hasSel = sel && sel->hasSelection() && sel->w > 0 &&
                  (int)sel->mask.size() == (size_t)sel->w * sel->h;
    if (hasSel) {
        static thread_local std::vector<uint8_t> rgba;
        rgba.assign((size_t)sel->w * sel->h * 4, 0);
        for (size_t i = 0; i < (size_t)sel->w * sel->h; i++)
            rgba[i * 4 + 3] = sel->mask[i];
        clipTex = B->createTexture(rgba.data(), sel->w, sel->h);
        if (!clipTex) { fprintf(stderr, "[editor] floodFill: clip upload failed\n"); return; }
    }
    int bbox[4];
    bool ok = B->floodFillPass(tex, l->w, l->h, sx, sy, tol, contig,
                               fill, channelMask, clipTex, bbox);
    if (clipTex) B->destroyTexture(clipTex);
    if (!ok) { fprintf(stderr, "[editor] floodFill: GPU pass unavailable\n"); return; }
    l->texDirty = false;   // GPU纹理=权威(调用方置texDirty=true时pixels已同步, 幂等)
    if (bbox[2] >= bbox[0])
        gpuSyncPixelsFromTex(l, bbox[0], bbox[1], bbox[2] - bbox[0] + 1, bbox[3] - bbox[1] + 1);
    editorCtx().markSceneDirtyFull();   // GPU层纹理已变→场景FBO重绘
    g_viewer.needsUpdate = true;
}

// ============================================================================
// 渐变
// ============================================================================
// ============================================================================
// 渐变 — (#2741③) 纯GPU: paintGradient单pass(per-pixel线性/径向/角度插值);
// CPU逐像素实现已删除 — GPU不可用(shader未就绪/无后端)直接报错返回,
// 禁止静默回退CPU(红线: 图像编辑计算禁止CPU逐像素)。
// ============================================================================
void drawGradient(Layer* l, float x0,float y0,float x1,float y1,
                  const uint8_t c1[4],const uint8_t c2[4],int type,const Selection* sel,
                  int channelMask) {
    if (!l) return;
    float dx=x1-x0,dy=y1-y0,len=std::sqrt(dx*dx+dy*dy);
    if (len<0.001f) return;
    if ((channelMask & 0xF) == 0) return;
    auto* B = render::g_backend;
    if (!B) { fprintf(stderr, "[editor] drawGradient: no GPU backend\n"); return; }
    render::TexHandle tex = gpuLayerTex(l);
    if (!tex) { fprintf(stderr, "[editor] drawGradient: layer texture unavailable\n"); return; }
    // 选区→clip纹理(A=强度; 层uv采样与paintGradient的selTex约定一致)
    render::TexHandle selTex = render::INVALID_TEX;
    bool hasSel = sel && sel->hasSelection() && sel->w > 0 &&
                  (int)sel->mask.size() == (size_t)sel->w * sel->h;
    if (hasSel) {
        static thread_local std::vector<uint8_t> rgba;
        rgba.assign((size_t)sel->w * sel->h * 4, 0);
        for (size_t i = 0; i < (size_t)sel->w * sel->h; i++)
            rgba[i * 4 + 3] = sel->mask[i];
        selTex = B->createTexture(rgba.data(), sel->w, sel->h);
        if (!selTex) { fprintf(stderr, "[editor] drawGradient: clip upload failed\n"); return; }
    }
    if (!B->beginPaintTarget(tex)) {
        if (selTex) B->destroyTexture(selTex);
        fprintf(stderr, "[editor] drawGradient: beginPaintTarget failed\n");
        return;
    }
    bool ok = B->paintGradient(
        x0, y0, x1, y1,
        c1[0]/255.f, c1[1]/255.f, c1[2]/255.f, c1[3]/255.f,
        c2[0]/255.f, c2[1]/255.f, c2[2]/255.f, c2[3]/255.f,
        type, l->w, l->h, selTex, channelMask);
    B->endPaintTarget();
    if (selTex) B->destroyTexture(selTex);
    if (!ok) {
        // shader未就绪已kick后台编译: 明确报错, 不静默回退CPU
        fprintf(stderr, "[editor] drawGradient: GPU pass unavailable (shader pending)\n");
        return;
    }
    l->texDirty = false;   // GPU纹理=权威(调用方置texDirty=true时pixels已同步, 幂等)
    l->markFullChange();   // 渐变: 保守全图undo增量
    // undo落地: 全层单次回读(持久层)
    gpuSyncPixelsFromTex(l, 0, 0, l->w, l->h);
    editorCtx().markSceneDirtyFull();   // GPU层纹理已变→场景FBO重绘
    g_viewer.needsUpdate = true;
}

// ============================================================================
// 文字 — (#2741②) 纯GPU: 字形图集 + GPU字形quad合成
// 资产准备边界: 字形位图光栅化(GDI白字)仅在首次使用某(字体,字号,码点)时
// 执行一次, 产物=字形图集纹理并缓存复用 — 属一次性资产准备(等同字体加载/
// 贴图解码), 非编辑期计算。编辑期(每次落字)严格GPU: 布局→quad顶点数据
// →textGlyphPass直写合成→bbox单次回读落地undo持久层, CPU零逐像素。
// ============================================================================
namespace {
struct GlyphInfo {
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;   // 图集uv
    int gw = 0, gh = 0;                     // 字形像素尺寸
    int adv = 0;                            // 水平步进(像素)
};
struct GlyphAtlas {
    render::TexHandle tex = render::INVALID_TEX;
    int w = 0, h = 0;
    int shelfX = 0, shelfY = 0, shelfRowH = 0;   // shelf packing(每字形1px间隔)
    std::unordered_map<uint32_t, GlyphInfo> glyphs;   // key=UTF-32码点
};
static std::unordered_map<std::string, GlyphAtlas>& glyphAtlasCache() {
    static std::unordered_map<std::string, GlyphAtlas> c;
    return c;
}

// UTF-8 → UTF-32码点序列
static void utf8ToCodepoints(const std::string& s, std::vector<uint32_t>& out) {
    size_t i = 0, n = s.size();
    while (i < n) {
        uint8_t c = (uint8_t)s[i];
        uint32_t cp = 0; int len = 0;
        if (c < 0x80) { cp = c; len = 1; }
        else if ((c >> 5) == 0x6) { cp = c & 0x1F; len = 2; }
        else if ((c >> 4) == 0xE) { cp = c & 0x0F; len = 3; }
        else if ((c >> 3) == 0x1E) { cp = c & 0x07; len = 4; }
        else { i++; continue; }
        if (i + len > n) break;
        for (int k = 1; k < len; k++) cp = (cp << 6) | ((uint8_t)s[i + k] & 0x3F);
        out.push_back(cp);
        i += len;
    }
}

#ifdef _WIN32
// 单字形光栅化(一次性资产准备): 白字DIB→图集shelf分配→纹理局部上传。
// font已SelectObject到memDC。返回false=图集满(调用方扩容重建后重试)。
static bool rasterizeGlyphIntoAtlas(GlyphAtlas& at, uint32_t cp, HDC memDC) {
    auto exist = at.glyphs.find(cp);
    if (exist != at.glyphs.end()) return true;
    wchar_t wc[3]; int cnt = 0;
    if (cp < 0x10000) {
        wc[cnt++] = (wchar_t)cp;
    } else {
        uint32_t v = cp - 0x10000;
        wc[cnt++] = (wchar_t)(0xD800 + (v >> 10));
        wc[cnt++] = (wchar_t)(0xDC00 + (v & 0x3FF));
    }
    wc[cnt] = 0;
    RECT rcm = {0, 0, 0, 0};
    DrawTextW(memDC, wc, -1, &rcm, DT_CALCRECT | DT_NOPREFIX);
    int gw = rcm.right, gh = rcm.bottom;
    SIZE sz = {};
    int adv = GetTextExtentPoint32W(memDC, wc, cnt, &sz) ? (int)sz.cx : gw;
    if (gw <= 0 || gh <= 0) {   // 空白字符: 仅步进
        GlyphInfo gi; gi.adv = adv;
        at.glyphs[cp] = gi;
        return true;
    }
    if (at.shelfX + gw + 1 > at.w) {
        at.shelfX = 0; at.shelfY += at.shelfRowH + 1; at.shelfRowH = 0;
    }
    if (at.shelfY + gh + 1 > at.h) return false;   // 图集满
    int ax = at.shelfX, ay = at.shelfY;
    at.shelfX += gw + 1;
    at.shelfRowH = std::max(at.shelfRowH, gh);
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = gw;
    bmi.bmiHeader.biHeight = -gh;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    uint8_t* dib = nullptr;
    HBITMAP hBmp = CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, (void**)&dib, nullptr, 0);
    if (!hBmp || !dib) return false;
    HGDIOBJ oldBmp = SelectObject(memDC, hBmp);
    memset(dib, 0, (size_t)gw * gh * 4);
    SetTextColor(memDC, RGB(255, 255, 255));
    SetBkMode(memDC, TRANSPARENT);
    RECT rcd = {0, 0, gw, gh};
    DrawTextW(memDC, wc, -1, &rcd, DT_NOPREFIX);
    // 图集RGBA: rgb=白, a=字形强度(DIB的R通道, 白字黑底)
    static thread_local std::vector<uint8_t> rgba;
    rgba.resize((size_t)gw * gh * 4);
    for (int py = 0; py < gh; py++)
        for (int px = 0; px < gw; px++) {
            uint8_t a8 = dib[((size_t)py * gw + px) * 4 + 2];
            uint8_t* o = rgba.data() + ((size_t)py * gw + px) * 4;
            o[0] = o[1] = o[2] = 255;
            o[3] = a8;
        }
    SelectObject(memDC, oldBmp);
    DeleteObject(hBmp);
    render::g_backend->updateTextureSubData(at.tex, rgba.data(), ax, ay, gw, gh);
    GlyphInfo gi;
    gi.u0 = ax / (float)at.w;        gi.v0 = ay / (float)at.h;
    gi.u1 = (ax + gw) / (float)at.w; gi.v1 = (ay + gh) / (float)at.h;
    gi.gw = gw; gi.gh = gh; gi.adv = adv;
    at.glyphs[cp] = gi;
    return true;
}
#endif
}   // namespace

void renderTextToLayer(Layer* l, float x, float y, const std::string& text,
                       float fontSize, const std::string& fontFamily,
                       const uint8_t color[4], const Selection* sel,
                       int channelMask) {
    if (!l || text.empty()) return;
    if ((channelMask & 0xF) == 0) return;
    auto* B = render::g_backend;
    if (!B) { fprintf(stderr, "[editor] renderTextToLayer: no GPU backend\n"); return; }
#ifdef _WIN32
    render::TexHandle tex = gpuLayerTex(l);
    if (!tex) { fprintf(stderr, "[editor] renderTextToLayer: layer texture unavailable\n"); return; }
    int fs = std::max(1, (int)fontSize);
    std::string key = fontFamily + "#" + std::to_string(fs);
    auto& cache = glyphAtlasCache();
    auto it = cache.find(key);
    if (it == cache.end()) {
        GlyphAtlas at;
        at.w = 1024; at.h = 1024;
        at.tex = B->createStagingTexture(at.w, at.h);
        if (!at.tex) { fprintf(stderr, "[editor] renderTextToLayer: atlas texture failed\n"); return; }
        it = cache.emplace(key, std::move(at)).first;
    }
    GlyphAtlas& at = it->second;
    std::vector<uint32_t> cps;
    utf8ToCodepoints(text, cps);
    HDC hdc = GetDC(nullptr);
    HDC memDC = CreateCompatibleDC(hdc);
    ReleaseDC(nullptr, hdc);
    if (!memDC) { fprintf(stderr, "[editor] renderTextToLayer: DC failed\n"); return; }
    std::wstring wfont = fontFamily.empty() ? L"Microsoft YaHei UI" : fcc::utf8ToWide(fontFamily);
    HFONT hFont = CreateFontW(-fs, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_OUTLINE_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, VARIABLE_PITCH, wfont.c_str());
    if (!hFont) { DeleteDC(memDC); fprintf(stderr, "[editor] renderTextToLayer: font failed\n"); return; }
    HGDIOBJ oldFont = SelectObject(memDC, hFont);
    TEXTMETRICW tm = {};
    GetTextMetricsW(memDC, &tm);
    int lineH = std::max(1, (int)(tm.tmHeight + tm.tmExternalLeading));
    bool ok = true;
    for (uint32_t cp : cps) {
        if (cp == '\n' || cp == '\r') continue;
        if (rasterizeGlyphIntoAtlas(at, cp, memDC)) continue;
        // 图集满: 扩容2×重建(旧字形惰性重光栅化)
        int nw = at.w * 2, nh = at.h * 2;
        render::TexHandle nt = (nw <= 8192 && nh <= 8192)
            ? B->createStagingTexture(nw, nh) : render::INVALID_TEX;
        if (!nt) { ok = false; break; }
        B->destroyTexture(at.tex);
        at.tex = nt; at.w = nw; at.h = nh;
        at.shelfX = at.shelfY = at.shelfRowH = 0;
        at.glyphs.clear();
        if (!rasterizeGlyphIntoAtlas(at, cp, memDC)) { ok = false; break; }
    }
    // 布局+quad顶点(几何数据准备, 非像素计算)
    std::vector<float> verts;
    int penX = (int)x, penY = (int)y;
    int minX = INT_MAX, minY = INT_MAX, maxX = INT_MIN, maxY = INT_MIN;
    int quads = 0;
    for (uint32_t cp : cps) {
        if (cp == '\n') { penX = (int)x; penY += lineH; continue; }
        if (cp == '\r') continue;
        auto git = at.glyphs.find(cp);
        if (git == at.glyphs.end()) continue;
        const GlyphInfo& g = git->second;
        if (g.gw > 0 && g.gh > 0) {
            float x0 = (float)penX, y0 = (float)penY;
            float x1 = x0 + g.gw, y1 = y0 + g.gh;
            float v[20] = {
                x0, y0, g.u0, g.v0, 0.f,   x1, y0, g.u1, g.v0, 0.f,
                x0, y1, g.u0, g.v1, 0.f,   x1, y1, g.u1, g.v1, 0.f,
            };
            verts.insert(verts.end(), v, v + 20);
            quads++;
            minX = std::min(minX, penX); minY = std::min(minY, penY);
            maxX = std::max(maxX, penX + g.gw - 1);
            maxY = std::max(maxY, penY + g.gh - 1);
        }
        penX += g.adv;
    }
    SelectObject(memDC, oldFont);
    DeleteObject(hFont);
    DeleteDC(memDC);
    if (!ok) { fprintf(stderr, "[editor] renderTextToLayer: glyph atlas overflow\n"); return; }
    if (quads == 0) return;   // 无可绘制字形
    // 选区→clip纹理(A=强度, 层uv采样与画笔/paintGradient管线一致)
    render::TexHandle clipTex = render::INVALID_TEX;
    bool hasSel = sel && sel->hasSelection() && sel->w > 0 &&
                  (int)sel->mask.size() == (size_t)sel->w * sel->h;
    if (hasSel) {
        static thread_local std::vector<uint8_t> clr;
        clr.assign((size_t)sel->w * sel->h * 4, 0);
        for (size_t i = 0; i < (size_t)sel->w * sel->h; i++)
            clr[i * 4 + 3] = sel->mask[i];
        clipTex = B->createTexture(clr.data(), sel->w, sel->h);
        if (!clipTex) { fprintf(stderr, "[editor] renderTextToLayer: clip upload failed\n"); return; }
    }
    // 层旧值副本(dst读源) + GPU字形合成直写
    render::TexHandle srcCopy = B->createStagingTexture(l->w, l->h);
    if (!srcCopy) {
        if (clipTex) B->destroyTexture(clipTex);
        fprintf(stderr, "[editor] renderTextToLayer: snapshot texture failed\n");
        return;
    }
    B->copyTexture(srcCopy, tex);
    B->textGlyphPass(tex, srcCopy, at.tex, clipTex, verts.data(), quads,
                     l->w, l->h,
                     color[0] / 255.f, color[1] / 255.f,
                     color[2] / 255.f, color[3] / 255.f,
                     channelMask);
    B->destroyTexture(srcCopy);
    if (clipTex) B->destroyTexture(clipTex);
    l->texDirty = false;   // GPU纹理=权威(调用方置texDirty=true时pixels已同步, 幂等)
    // undo落地: 文字包围盒单次回读(持久层)
    gpuSyncPixelsFromTex(l, minX, minY, maxX - minX + 1, maxY - minY + 1);
    editorCtx().markSceneDirtyFull();   // GPU层纹理已变→场景FBO重绘
    g_viewer.needsUpdate = true;
#else
    fprintf(stderr, "[editor] renderTextToLayer: 非Win32平台不支持\n");
#endif
}


// ============================================================================
// 选区创建 (#2531: 高质量alpha抗锯齿)
// ============================================================================
// (#2741④) 精确解析覆盖多边形光栅化 — 梯形面积闭式积分+绕组累积(纯GPU):
// shader poly_coverage_ps.hlsl 每像素对全边做同数学闭式积分(clamp(z,0,1)
// 原函数 H(v): v<=0→0, 0<v<1→v²/2, v>=1→v-1/2; avg=(H(v1)-H(v0))/dv),
// 数学上恒等于旧CPU差分前缀+穿越列积分和, 无采样误差仅u8量化。
// GPU直写coverage RT后单次回读落地Selection.mask(选区状态=持久层数据,
// 回读合规)。边数据(px,py,qx,qy)为几何准备(非像素计算), 经StructuredBuffer
// 上传GPU, 无边数上限(任意复杂线框/一笔画曲线均可光栅化)。
static void rasterizePolygonCoverage(Selection& s, int cw, int ch,
                                     const std::vector<float>& pts) {
    if (s.w != cw || s.h != ch) s.reset(cw, ch);
    else s.clear();
    int n = (int)pts.size() / 2;
    if (n >= 3) {
        auto* B = render::g_backend;
        if (!B) { fprintf(stderr, "[editor] selectLasso: no GPU backend\n"); }
        else {
            // 边数据+包围盒(几何准备)
            static thread_local std::vector<float> edges;
            edges.resize((size_t)n * 4);
            float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
            for (int i = 0; i < n; i++) {
                int j = (i + 1) % n;
                float px = pts[i * 2], py = pts[i * 2 + 1];
                float qx = pts[j * 2], qy = pts[j * 2 + 1];
                edges[i * 4] = px;     edges[i * 4 + 1] = py;
                edges[i * 4 + 2] = qx; edges[i * 4 + 3] = qy;
                minX = std::min(minX, std::min(px, qx));
                maxX = std::max(maxX, std::max(px, qx));
                minY = std::min(minY, std::min(py, qy));
                maxY = std::max(maxY, std::max(py, qy));
            }
            int bbox[4] = {
                std::max(0, (int)std::floor(minX)),
                std::max(0, (int)std::floor(minY)),
                std::min(cw - 1, (int)std::ceil(maxX)),
                std::min(ch - 1, (int)std::ceil(maxY)),
            };
            if (bbox[2] >= bbox[0] && bbox[3] >= bbox[1]) {
                render::TexHandle rt = B->createStagingTexture(cw, ch);
                if (!rt) {
                    fprintf(stderr, "[editor] selectLasso: RT create failed\n");
                } else {
                    B->beginPaintTarget(rt);
                    B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
                    B->endPaintTarget();
                    if (!B->polygonCoveragePass(rt, cw, ch, edges.data(), n, bbox)) {
                        fprintf(stderr, "[editor] selectLasso: GPU pass unavailable (shader pending)\n");
                    } else {
                        // 回读coverage(RGBA8 R通道)→mask(持久层数据整理)
                        static thread_local std::vector<uint8_t> rgba;
                        rgba.resize((size_t)cw * ch * 4);
                        B->readbackTexture(rt, rgba.data(), 0, 0, cw, ch);
                        for (size_t i = 0; i < (size_t)cw * ch; i++)
                            s.mask[i] = rgba[i * 4];
                    }
                    B->destroyTexture(rt);
                }
            }
        }
    }
    bool anySel = false;
    for (auto v : s.mask) if (v > 0) { anySel = true; break; }
    s.isEmpty = !anySel;
    ++s.version;
}

// 矩形选区: 轴对齐解析覆盖(每行O(1)边界+区间memset, 拖拽每帧调用性能同旧版;
// 分数坐标精确子像素覆盖, 整数坐标时含端点语义=[x0,x1+1)=列x0..x1)
void selectRect(Selection& s, int cw, int ch, float x0, float y0, float x1, float y1, float feather) {
    if (s.w != cw || s.h != ch) s.reset(cw, ch);
    else s.clear();
    const float ax0 = std::min(x0, x1), ax1 = std::max(x0, x1) + 1.f;
    const float ay0 = std::min(y0, y1), ay1 = std::max(y0, y1) + 1.f;
    if (ax1 > ax0 && ay1 > ay0) {
        const int yLo = std::max(0, (int)std::floor(ay0));
        const int yHi = std::min(ch - 1, (int)std::ceil(ay1) - 1);
        const int kLo = std::max(0, (int)std::floor(ax0));
        const int kHi = std::min(cw - 1, (int)std::ceil(ax1) - 1);
        for (int y = yLo; y <= yHi; y++) {
            const float fy = std::clamp(
                std::min((float)y + 1.f, ay1) - std::max((float)y, ay0), 0.f, 1.f);
            uint8_t* row = s.mask.data() + (size_t)y * cw;
            // 中间满覆盖列一次memset, 两端分数列单独写
            int full0 = -1, full1 = -2;
            for (int k = kLo; k <= kHi; k++) {
                const float fx = std::clamp(
                    std::min((float)k + 1.f, ax1) - std::max((float)k, ax0), 0.f, 1.f);
                if (fx >= 1.f) {
                    if (full0 < 0) full0 = k;
                    full1 = k;
                } else {
                    row[k] = (uint8_t)(fx * fy * 255.f + 0.5f);
                }
            }
            if (full0 >= 0)
                std::memset(row + full0, (int)std::clamp(fy * 255.f + 0.5f, 0.f, 255.f),
                            full1 - full0 + 1);
        }
        bool anySel = false;
        for (auto v : s.mask) if (v > 0) { anySel = true; break; }
        s.isEmpty = !anySel;
        ++s.version;
    }
    if (!s.isEmpty && feather > 0) featherSelection(s, feather);
}

// 椭圆选区: SDF解析抗锯齿 — 像素中心到椭圆边缘的物理距离
// dist ≈ (r-1)/|∇r| (r=归一化半径; 圆时精确), coverage = clamp(0.5-dist,0,1)
void selectEllipse(Selection& s, int cw, int ch, float cx, float cy, float rx, float ry, float feather) {
    if (s.w != cw || s.h != ch) s.reset(cw, ch);
    else s.clear();
    if (rx >= 0.5f && ry >= 0.5f) {
        const float irx2 = 1.f / (rx * rx), iry2 = 1.f / (ry * ry);
        // 包围盒+1px过渡带
        const int yLo = std::max(0, (int)std::floor(cy - ry) - 1);
        const int yHi = std::min(ch - 1, (int)std::ceil(cy + ry) + 1);
        const int xLo = std::max(0, (int)std::floor(cx - rx) - 1);
        const int xHi = std::min(cw - 1, (int)std::ceil(cx + rx) + 1);
        for (int y = yLo; y <= yHi; y++) {
            uint8_t* row = s.mask.data() + (size_t)y * cw;
            const float dy = (float)y + 0.5f - cy;
            for (int x = xLo; x <= xHi; x++) {
                const float dx = (float)x + 0.5f - cx;
                const float r = std::sqrt(dx * dx * irx2 + dy * dy * iry2);
                if (r > 1.3f) continue; // 外部(过渡带≤0.5px, 1.3余量)
                float cov;
                if (r < 1e-4f) {
                    cov = 1.f; // 中心(极小椭圆)
                } else {
                    // |∇r|·r = sqrt((dx/rx²)²+(dy/ry²)²) → dist=(r-1)·r/|∇r|·...化简为:
                    const float gx = dx * irx2, gy = dy * iry2; // ∝∇r
                    const float gnorm = std::sqrt(gx * gx + gy * gy);
                    cov = gnorm < 1e-9f
                        ? 1.f
                        : std::clamp(0.5f - (r - 1.f) * r / gnorm, 0.f, 1.f);
                }
                row[x] = (uint8_t)(cov * 255.f + 0.5f);
            }
        }
        bool anySel = false;
        for (auto v : s.mask) if (v > 0) { anySel = true; break; }
        s.isEmpty = !anySel;
        ++s.version;
    }
    if (!s.isEmpty && feather > 0) featherSelection(s, feather);
}

// 套索/曲线多边形选区: 解析覆盖光栅化(alpha抗锯齿, 线框→选区共用路径)
void selectLasso(Selection& s, int cw, int ch, const std::vector<float>& pts, float feather) {
    rasterizePolygonCoverage(s, cw, ch, pts);
    if (!s.isEmpty && feather > 0) featherSelection(s, feather);
}

// ============================================================================
// (#2849风主令) 矢量线框覆盖位图纯GPU光栅化
// ============================================================================
// 线框锚点集→画布空间覆盖蒙版RT(R8): 每条闭合曲线CR采样(8段/弧, isRect直角化,
// 几何准备)→polygonCoveragePass解析覆盖(梯形闭式积分+绕组, 与旧selectLasso同
// 数学)→按需GPU羽化→面积降序组合(正相maskCombinePass并集MAX/反相挖孔
// dst*=(1-cov), 语义同旧CPU cur*(255-sub)/255)。零CPU逐像素、零同步回读
// (选区/范围限制在GPU纹理完成, CPU持久副本按需异步落地, 见下方落地registry)。
// 三态返回语义见editor_paint.h声明处注释。
// GPU羽化: blur_ps与CPU featherSelection同数学(σ=max(r/2,0.5), 核界ceil(r),
// 边界clamp); shader核宽上限16 → 半径>16按σ合成分解为多趟(Σσi²=σ², 每趟
// ri≤16, H/V两方向ping-pong) — σ_total=R/2逐字成立, 仅u8量化次数增多。
static void featherMaskRT(render::TexHandle cov, render::TexHandle tmp,
                          int w, int h, float radius) {
    auto* B = render::g_backend;
    if (!B || radius <= 0.f) return;
    int passes = 1;
    float r = radius;
    if (radius > 16.f) {
        passes = (int)std::ceil(radius * radius / 256.f);
        r = radius / std::sqrt((float)passes);
    }
    for (int k = 0; k < passes; k++) {
        B->applyBlurPass(cov, tmp, w, h, r, 0);
        B->applyBlurPass(tmp, cov, w, h, r, 1);
    }
}

render::TexHandle rasterizeCurveAnchorsToRT(const std::vector<std::vector<ImVec2>>& anchors,
                                            const std::vector<char>& isRect,
                                            const std::vector<char>& isInverted,
                                            int canvasW, int canvasH, float feather,
                                            bool* outAnyCurve,
                                            const std::vector<char>* isOpen) {
    if (outAnyCurve) *outAnyCurve = false;
    auto* B = render::g_backend;
    if (!B || canvasW <= 0 || canvasH <= 0) return render::INVALID_TEX;
    // —— 几何准备(锚点采样+边集+面积, 非像素计算) ——
    struct CurveRTInfo {
        std::vector<float> edges;   // (px,py,qx,qy)×n 画布像素
        int bbox[4];
        bool inverted;
        int area;
    };
    std::vector<CurveRTInfo> infos;
    for (size_t ci = 0; ci < anchors.size(); ci++) {
        const auto& curvePts = anchors[ci];
        // (#2820/#13998风主令) 非闭合曲线不具限制范围功能: 不参与mask
        if (isOpen && ci < isOpen->size() && (*isOpen)[ci]) continue;
        if (curvePts.size() < 3) continue;
        bool r = ci < isRect.size() ? isRect[ci] != 0 : false;
        bool inv = ci < isInverted.size() ? isInverted[ci] != 0 : false;
        std::vector<ImVec2> anchorsPx = curvePts;   // 归一化锚点采样(同显示口径)
        std::vector<ImVec2> sampled = sampleClosedCurve(anchorsPx, 8, r);
        if (sampled.size() < 3) continue;
        CurveRTInfo info;
        info.inverted = inv;
        info.edges.reserve(sampled.size() * 4);
        float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
        for (int i = 0; i < (int)sampled.size(); i++) {
            const ImVec2& a = sampled[i];
            const ImVec2& b = sampled[(i + 1) % sampled.size()];
            info.edges.push_back(a.x * canvasW);
            info.edges.push_back(a.y * canvasH);
            info.edges.push_back(b.x * canvasW);
            info.edges.push_back(b.y * canvasH);
            minX = std::min(minX, a.x); minY = std::min(minY, a.y);
            maxX = std::max(maxX, a.x); maxY = std::max(maxY, a.y);
        }
        info.bbox[0] = std::max(0, (int)std::floor(minX * canvasW));
        info.bbox[1] = std::max(0, (int)std::floor(minY * canvasH));
        info.bbox[2] = std::min(canvasW - 1, (int)std::ceil(maxX * canvasW));
        info.bbox[3] = std::min(canvasH - 1, (int)std::ceil(maxY * canvasH));
        info.area = (int)((maxX - minX) * (maxY - minY) * canvasW * canvasH);
        infos.push_back(std::move(info));
    }
    if (outAnyCurve) *outAnyCurve = !infos.empty();
    // 累积RT: R8(>8MB不预置须显式清零); 锚点全无效=清零RT(空mask语义)
    render::TexHandle accum = B->createMaskTexture(canvasW, canvasH);
    render::TexHandle cov = B->createMaskTexture(canvasW, canvasH);
    render::TexHandle blur = feather > 0.f ? B->createMaskTexture(canvasW, canvasH)
                                           : render::INVALID_TEX;
    if (accum == render::INVALID_TEX || cov == render::INVALID_TEX ||
        (feather > 0.f && blur == render::INVALID_TEX)) {
        if (accum != render::INVALID_TEX) B->destroyTexture(accum);
        if (cov != render::INVALID_TEX) B->destroyTexture(cov);
        if (blur != render::INVALID_TEX) B->destroyTexture(blur);
        return render::INVALID_TEX;
    }
    auto clearRT = [&](render::TexHandle t) {
        if (!B->beginPaintTarget(t)) return false;
        B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
        B->endPaintTarget();
        return true;
    };
    // 失败清理: 半成品RT全部销毁, INVALID+anyCurve=true → 调用方下帧重试
    auto failAll = [&]() {
        B->destroyTexture(accum);
        B->destroyTexture(cov);
        if (blur != render::INVALID_TEX) B->destroyTexture(blur);
        return render::INVALID_TEX;
    };
    if (!clearRT(accum)) return failAll();
    // 面积降序: 嵌套挖孔语义(大曲线先并集, 小反相曲线后挖孔) — 同旧CPU口径
    std::sort(infos.begin(), infos.end(),
              [](const CurveRTInfo& a, const CurveRTInfo& b) { return a.area > b.area; });
    for (const auto& info : infos) {
        // cov清零(coverage pass带bbox scissor, 场外残留须擦)
        if (!clearRT(cov)) return failAll();
        int n = (int)info.edges.size() / 4;
        if (!B->polygonCoveragePass(cov, canvasW, canvasH, info.edges.data(), n,
                                    info.bbox))
            return failAll();
        if (feather > 0.f) featherMaskRT(cov, blur, canvasW, canvasH, feather);
        bool ok = info.inverted ? B->maskCombinePass(accum, cov, 2)
                                : B->maskCombinePass(accum, cov, 1);
        if (!ok) return failAll();   // shader未就绪: 已kick后台编译
    }
    B->destroyTexture(cov);
    if (blur != render::INVALID_TEX) B->destroyTexture(blur);
    return accum;
}

// (#2921) 矢量渲像素→隐式像素蒙版RT: alpha通道提取(清零R8+maskUnionPass
// MAX累积, RGBA采样自动取A) + 可选羽化(featherMaskRT同σ数学)。
render::TexHandle vectorAlphaMaskRT(render::TexHandle srcRgba, int w, int h, float feather) {
    auto* B = render::g_backend;
    if (!B || !srcRgba || srcRgba == render::INVALID_TEX || w <= 0 || h <= 0)
        return render::INVALID_TEX;
    render::TexHandle rt = B->createMaskTexture(w, h);
    render::TexHandle tmp = feather > 0.f ? B->createMaskTexture(w, h)
                                          : render::INVALID_TEX;
    if (rt == render::INVALID_TEX || (feather > 0.f && tmp == render::INVALID_TEX)) {
        if (rt != render::INVALID_TEX) B->destroyTexture(rt);
        if (tmp != render::INVALID_TEX) B->destroyTexture(tmp);
        return render::INVALID_TEX;
    }
    if (!B->beginPaintTarget(rt)) { B->destroyTexture(rt); return render::INVALID_TEX; }
    B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
    B->endPaintTarget();
    // maskCombinePass(mode1=并集, 清零底=alpha拷贝): 失败返回false(shader后台
    // 编译中, 已kick) → 丢弃半成品由调用方下帧重试(maskUnionPass会静默丢内容)
    if (!B->maskCombinePass(rt, srcRgba, 1, false)) {
        B->destroyTexture(rt);
        if (tmp != render::INVALID_TEX) B->destroyTexture(tmp);
        return render::INVALID_TEX;
    }
    featherMaskRT(rt, tmp, w, h, feather);
    if (tmp != render::INVALID_TEX) B->destroyTexture(tmp);
    return rt;
}

// ============================================================================
// (#2849) 曲线蒙版异步落地 — GPU权威RT→CPU持久副本(eraseMask/选区)
// ============================================================================
// 协议与笔画/取色器同一: beginAsyncReadback仅记录GPU命令立即返回 → 每帧
// editorPollCurveMaskReadbacks非阻塞轮询(完成才Map拷贝) → endAsyncReadback释放。
// 零同步回读。token防护: 层槽=maskRev代数(重建换代丢弃), 选区槽=选区代数
// (fromCurves被像素选区替换/换代重建丢弃); 层销毁悬垂丢弃(指针活性校验)。
// modal前置(undo快照/保存): editorFlushCurveMaskReadbacks冲刷(阻塞≤1次GPU
// 拷贝时长, 同#2678笔画冲刷口径 — 快照时序正确性优先)。
struct CurveMaskRb {
    Layer* layer = nullptr;             // null=选区槽
    uint32_t token = 0;
    int w = 0, h = 0;
    render::TexHandle rt = render::INVALID_TEX;   // 选区槽持有RT(读毕销毁)
    render::Backend::AsyncReadback* rb = nullptr;
};
static std::vector<CurveMaskRb> s_curveMaskRb;
static uint32_t s_curveSelToken = 0;

static bool curveMaskLayerAlive(const Layer* l) {
    if (!l) return false;
    for (auto& lyr : editorCtx().layers)
        if (lyr.get() == l) return true;
    return false;
}

// 完成帧应用(R8 staging, pitch可能对齐 → 逐行拷贝)
static void curveMaskApply(CurveMaskRb& s, const uint8_t* ptr, int pitch) {
    if (s.layer) {
        Layer* l = s.layer;
        if (!curveMaskLayerAlive(l)) return;
        if (l->maskRev != s.token) return;   // 已重建换代: 丢弃陈旧内容
        if (!l->isCurveLayer || (int)l->eraseMask.size() != s.w * s.h) return;
        for (int y = 0; y < s.h; y++)
            memcpy(l->eraseMask.data() + (size_t)y * s.w,
                   ptr + (size_t)y * pitch, (size_t)s.w);
        l->invalidateMaskDirtyRect();   // CPU副本=GPU权威; 若走上传须全量
    } else {
        auto& sel = editorCtx().selection;
        if (!sel.fromCurves || s.token != s_curveSelToken) return;
        if ((int)sel.mask.size() != s.w * s.h) return;
        for (int y = 0; y < s.h; y++)
            memcpy(sel.mask.data() + (size_t)y * s.w,
                   ptr + (size_t)y * pitch, (size_t)s.w);
        bool any = false;
        for (uint8_t v : sel.mask)
            if (v) { any = true; break; }
        sel.isEmpty = !any;
        ++sel.version;   // selTex等GPU缓存失效 → 下次访问重建
    }
}

void curveMaskQueueReadback(Layer* l) {
    auto* B = render::g_backend;
    if (!l || !B) return;
    // 换代: 丢弃该层旧回读(RT是层持有, 不销毁)
    for (auto it = s_curveMaskRb.begin(); it != s_curveMaskRb.end();) {
        if (it->layer == l) {
            if (it->rb) B->endAsyncReadback(it->rb);
            it = s_curveMaskRb.erase(it);
        } else {
            ++it;
        }
    }
    render::TexHandle rt = (render::TexHandle)l->maskTexHandle;
    if (!rt || l->w <= 0 || l->h <= 0 ||
        l->eraseMask.size() != (size_t)l->w * l->h)
        return;
    auto* rb = B->beginAsyncReadback(rt, 0, 0, l->w, l->h);
    if (!rb) return;
    s_curveMaskRb.push_back({l, l->maskRev, l->w, l->h, render::INVALID_TEX, rb});
}

void curveSelectionQueueReadback(render::TexHandle selRT, int w, int h) {
    auto* B = render::g_backend;
    if (!B || selRT == render::INVALID_TEX || w <= 0 || h <= 0) return;
    // 选区槽唯一: 丢弃旧读+销毁旧RT; token内部自增(换代即弃)
    for (auto it = s_curveMaskRb.begin(); it != s_curveMaskRb.end();) {
        if (it->layer == nullptr) {
            if (it->rb) B->endAsyncReadback(it->rb);
            if (it->rt != render::INVALID_TEX) B->destroyTexture(it->rt);
            it = s_curveMaskRb.erase(it);
        } else {
            ++it;
        }
    }
    auto* rb = B->beginAsyncReadback(selRT, 0, 0, w, h);
    if (!rb) {
        B->destroyTexture(selRT);
        return;
    }
    s_curveMaskRb.push_back({nullptr, ++s_curveSelToken, w, h, selRT, rb});
}

bool curveMaskReadbacksBusy() { return !s_curveMaskRb.empty(); }

void editorPollCurveMaskReadbacks() {
    auto* B = render::g_backend;
    if (!B || s_curveMaskRb.empty()) return;
    for (auto it = s_curveMaskRb.begin(); it != s_curveMaskRb.end();) {
        const uint8_t* ptr = nullptr; int pitch = 0;
        if (!B->pollAsyncReadback(it->rb, ptr, pitch)) { ++it; continue; }
        if (ptr) curveMaskApply(*it, ptr, pitch);
        if (it->rb) B->endAsyncReadback(it->rb);
        if (it->rt != render::INVALID_TEX) B->destroyTexture(it->rt);
        it = s_curveMaskRb.erase(it);
    }
}

void editorFlushCurveMaskReadbacks() {
    auto* B = render::g_backend;
    if (!B) { s_curveMaskRb.clear(); return; }
    while (!s_curveMaskRb.empty()) {
        const uint8_t* ptr = nullptr; int pitch = 0;
        if (!B->pollAsyncReadback(s_curveMaskRb[0].rb, ptr, pitch)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        if (ptr) curveMaskApply(s_curveMaskRb[0], ptr, pitch);
        if (s_curveMaskRb[0].rb) B->endAsyncReadback(s_curveMaskRb[0].rb);
        if (s_curveMaskRb[0].rt != render::INVALID_TEX)
            B->destroyTexture(s_curveMaskRb[0].rt);
        s_curveMaskRb.erase(s_curveMaskRb.begin());
    }
}


// 魔术棒: 在给定RGBA像素缓冲区(合成图像)上执行flood fill选区
// pixels/w/h = 合成后的像素 (所有可见图层合成结果)
static void selectMagicWandOnPixels(Selection& s, const uint8_t* pixels, int w, int h,
                                     int sx, int sy, float tol, bool contig, float feather) {
    if (!pixels||sx<0||sx>=w||sy<0||sy>=h) return;
    if (s.w!=w||s.h!=h) s.reset(w,h); s.clear();
    const uint8_t* seed = pixels + ((size_t)sy*w+sx)*4;
    int tol2=(int)(tol*tol*4);
    auto match=[&](int x,int y){const uint8_t* p=pixels+((size_t)y*w+x)*4;
        int dr=p[0]-seed[0],dg=p[1]-seed[1],db=p[2]-seed[2],da=p[3]-seed[3];
        return(dr*dr+dg*dg+db*db+da*da)<=tol2;};
    if(contig){
        std::vector<uint8_t> vis((size_t)w*h,0);
        std::queue<std::pair<int,int>> q; q.push({sx,sy}); vis[(size_t)sy*w+sx]=1;
        while(!q.empty()){auto[x,y]=q.front();q.pop();s.mask[(size_t)y*w+x]=255;
            int nb[4][2]={{x+1,y},{x-1,y},{x,y+1},{x,y-1}};
            for(auto&nn:nb){int nx=nn[0],ny=nn[1];if(nx<0||nx>=w||ny<0||ny>=h)continue;if(vis[(size_t)ny*w+nx])continue;if(match(nx,ny)){vis[(size_t)ny*w+nx]=1;q.push({nx,ny});}}}
    } else {for(int y=0;y<h;y++)for(int x=0;x<w;x++)if(match(x,y))s.mask[(size_t)y*w+x]=255;}
    s.isEmpty=false; ++s.version; if(feather>0) featherSelection(s,feather);
}

void selectMagicWand(Selection& s, Layer* l, int sx, int sy, float tol, bool contig, float feather) {
    if (!l||sx<0||sx>=l->w||sy<0||sy>=l->h) return;
    selectMagicWandOnPixels(s, l->pixels.data(), l->w, l->h, sx, sy, tol, contig, feather);
}

// 魔术棒在合成图像上操作: 合成所有可见图层 → flood fill
// 这样魔术棒能在用户看到的实际图像上选区, 而非单个图层
void selectMagicWandComposite(Selection& s, const std::vector<std::unique_ptr<Layer>>& layers,
                               int canvasW, int canvasH, int sx, int sy,
                               float tol, bool contig, float feather) {
    if (canvasW<=0||canvasH<=0||sx<0||sx>=canvasW||sy<0||sy>=canvasH) return;
    // 合成所有可见图层到一个临时缓冲区
    static thread_local std::vector<uint8_t> composite;
    composite.assign((size_t)canvasW*canvasH*4, 0);
    compositeLayers(layers, canvasW, canvasH, composite.data());
    selectMagicWandOnPixels(s, composite.data(), canvasW, canvasH, sx, sy, tol, contig, feather);
}

// 可分离高斯模糊 — 用于选区羽化
void featherSelection(Selection& s, float radius) {
    if (radius<=0||s.isEmpty) return;
    int w=s.w,h=s.h,r=(int)std::ceil(radius); if(r<1) return;
    float sigma=radius/2.f; if(sigma<0.5f)sigma=0.5f;
    float t2s2=2.f*sigma*sigma;
    std::vector<float> k(r*2+1); float sum=0;
    for(int i=-r;i<=r;i++){k[i+r]=std::exp(-(float)(i*i)/t2s2);sum+=k[i+r];}
    float inv=1.f/sum; for(auto&v:k)v*=inv;
    std::vector<float> tmp((size_t)w*h);
    for(int y=0;y<h;y++){const uint8_t* sr=s.mask.data()+(size_t)y*w;
        for(int x=0;x<w;x++){float a=0;for(int kk=-r;kk<=r;kk++){int nx=std::clamp(x+kk,0,w-1);a+=sr[nx]*k[kk+r];}tmp[(size_t)y*w+x]=a;}}
    for(int y=0;y<h;y++){uint8_t* dr=s.mask.data()+(size_t)y*w;
        for(int x=0;x<w;x++){float a=0;for(int kk=-r;kk<=r;kk++){int ny=std::clamp(y+kk,0,h-1);a+=tmp[(size_t)ny*w+x]*k[kk+r];}dr[x]=(uint8_t)std::clamp(a,0.f,255.f);}}
}

void invertSelection(Selection& s){if(s.isEmpty)return;for(auto&v:s.mask)v=255-v; ++s.version;}

// ============================================================================
// 魔术棒 → 贝塞尔曲线: 从选区mask追踪轮廓 → 曲率自适应锚点提取
// ============================================================================
// 1. Moore-Neighborhood边界追踪: 找到选区mask的所有外轮廓
// 2. Ramer-Douglas-Peucker简化: 根据曲率自适应保留锚点(直线上少点, 曲线处多点)
// 3. 转换为归一化坐标[0,1]²

// Ramer-Douglas-Peucker: 自适应简化闭合多边形
// epsilon = 容差(像素), 越小保留越多细节
static std::vector<std::pair<float,float>> rdpSimplify(
    const std::vector<std::pair<float,float>>& pts, float epsilon) {
    if (pts.size() < 3) return pts;
    int n = (int)pts.size();
    std::vector<bool> keep(n, false);
    keep[0] = keep[n-1] = true;
    
    // 递归标记(用栈模拟)
    std::vector<std::pair<int,int>> stack;
    stack.push_back({0, n-1});
    while (!stack.empty()) {
        auto [s, e] = stack.back();
        stack.pop_back();
        if (e - s < 2) continue;
        
        // 找到离线段pts[s]→pts[e]最远的点
        float maxDist = 0;
        int maxIdx = s;
        float dx = pts[e].first - pts[s].first;
        float dy = pts[e].second - pts[s].second;
        float segLen = std::sqrt(dx*dx + dy*dy);
        if (segLen < 1e-6f) {
            // 退化为点: 用欧氏距离
            for (int i = s+1; i < e; i++) {
                float ddx = pts[i].first - pts[s].first;
                float ddy = pts[i].second - pts[s].second;
                float d = std::sqrt(ddx*ddx + ddy*ddy);
                if (d > maxDist) { maxDist = d; maxIdx = i; }
            }
        } else {
            float invSegLen = 1.f / segLen;
            for (int i = s+1; i < e; i++) {
                // 点到线段的垂直距离
                float px = pts[i].first - pts[s].first;
                float py = pts[i].second - pts[s].second;
                // 叉积 / 线段长度 = 垂直距离
                float cross = std::abs(px*dy - py*dx) * invSegLen;
                if (cross > maxDist) { maxDist = cross; maxIdx = i; }
            }
        }
        
        if (maxDist > epsilon) {
            keep[maxIdx] = true;
            stack.push_back({s, maxIdx});
            stack.push_back({maxIdx, e});
        }
    }
    
    std::vector<std::pair<float,float>> result;
    for (int i = 0; i < n; i++) {
        if (keep[i]) result.push_back(pts[i]);
    }
    return result;
}

// Moore-Neighborhood边界追踪: 从mask中追踪一条闭合轮廓
// 起始点: 扫描找到的第一个mask>0像素
// 返回轮廓点列表(像素坐标), 如果没有找到返回空
static std::vector<std::pair<float,float>> traceBoundary(
    const uint8_t* mask, int w, int h, int startX, int startY) {
    // 8邻域方向: 顺时针从东开始
    // 方向编码: 0=E, 1=SE, 2=S, 3=SW, 4=W, 5=NW, 6=N, 7=NE
    static const int dx8[8] = {1, 1, 0, -1, -1, -1, 0, 1};
    static const int dy8[8] = {0, 1, 1, 1, 0, -1, -1, -1};
    
    auto isInside = [&](int x, int y) -> bool {
        return x >= 0 && x < w && y >= 0 && y < h && mask[y*w+x] > 0;
    };
    
    if (!isInside(startX, startY)) return {};
    
    std::vector<std::pair<float,float>> contour;
    contour.push_back({(float)startX, (float)startY});
    
    // Jacob's stopping criterion: 当回到起点且方向相同时停止
    // Moore追踪: 从当前像素出发, 顺时针扫描邻域找到下一个边界像素
    int cx = startX, cy = startY;
    int prevDir = 0; // 上次移动方向
    
    // 第一次: 找到第一个边界方向
    int startDir = 7; // 从上方开始(逆时针回溯一步)
    bool found = false;
    for (int i = 0; i < 8; i++) {
        int d = (startDir + i) % 8;
        int nx = cx + dx8[d], ny = cy + dy8[d];
        if (isInside(nx, ny)) {
            cx = nx; cy = ny; prevDir = d; found = true;
            contour.push_back({(float)cx, (float)cy});
            break;
        }
    }
    if (!found) return contour; // 单像素
    
    int maxIter = w * h * 2; // 安全限制
    for (int iter = 0; iter < maxIter; iter++) {
        // 从prevDir的逆时针第2个位置开始扫描
        // 左手追踪法则: backtrace方向 + 1开始顺时针
        int scanStart = (prevDir + 6) % 8; // 前进方向的反方向 + 1
        bool moved = false;
        for (int i = 0; i < 8; i++) {
            int d = (scanStart + i) % 8;
            int nx = cx + dx8[d], ny = cy + dy8[d];
            if (isInside(nx, ny)) {
                cx = nx; cy = ny; prevDir = d;
                contour.push_back({(float)cx, (float)cy});
                moved = true;
                break;
            }
        }
        if (!moved) break; // 孤立点
        
        // Jacob停止准则: 回到起点(或起点的邻域)且方向匹配
        if (cx == startX && cy == startY) break;
        // 也检查是否回到起点附近(避免无限循环)
        if (iter > 8 && std::abs(cx - startX) <= 1 && std::abs(cy - startY) <= 1 && prevDir == 0) break;
    }
    
    return contour;
}

std::vector<std::vector<std::pair<float,float>>> magicWandToAnchors(const Selection& sel, int canvasW, int canvasH, float precision) {
    std::vector<std::vector<std::pair<float,float>>> result;
    if (sel.isEmpty || sel.w <= 0 || sel.h <= 0) return result;
    
    int w = sel.w, h = sel.h;
    const uint8_t* mask = sel.mask.data();
    
    // 二值化mask (阈值128)
    std::vector<uint8_t> binMask((size_t)w*h, 0);
    for (size_t i = 0; i < (size_t)w*h; i++) {
        binMask[i] = mask[i] > 64 ? 1 : 0;
    }
    
    // 追踪所有外轮廓
    // 使用已访问标记避免重复追踪同一条轮廓
    std::vector<uint8_t> visited((size_t)w*h, 0);
    std::vector<std::vector<std::pair<float,float>>> allContours;
    
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            if (binMask[y*w+x] && !visited[y*w+x]) {
                // 标记已访问(粗略: 标记该像素周围的3x3)
                // 这里用简单方法: 追踪后将轮廓点标记
                auto contour = traceBoundary(binMask.data(), w, h, x, y);
                if (contour.size() >= 8) { // 最小轮廓点数
                    // 标记此区域的像素为已访问(避免重复追踪)
                    // 用flood fill标记
                    std::queue<std::pair<int,int>> fq;
                    fq.push({x, y});
                    while (!fq.empty()) {
                        auto [fx, fy] = fq.front(); fq.pop();
                        if (fx < 0 || fx >= w || fy < 0 || fy >= h) continue;
                        if (visited[fy*w+fx] || !binMask[fy*w+fx]) continue;
                        visited[fy*w+fx] = 1;
                        fq.push({fx+1,fy}); fq.push({fx-1,fy});
                        fq.push({fx,fy+1}); fq.push({fx,fy-1});
                    }
                    allContours.push_back(std::move(contour));
                } else {
                    // 小区域也标记
                    std::queue<std::pair<int,int>> fq;
                    fq.push({x, y});
                    while (!fq.empty()) {
                        auto [fx, fy] = fq.front(); fq.pop();
                        if (fx < 0 || fx >= w || fy < 0 || fy >= h) continue;
                        if (visited[fy*w+fx] || !binMask[fy*w+fx]) continue;
                        visited[fy*w+fx] = 1;
                        fq.push({fx+1,fy}); fq.push({fx-1,fy});
                        fq.push({fx,fy+1}); fq.push({fx,fy-1});
                    }
                }
            }
        }
    }
    
    // 对每条轮廓: RDP简化 → 转归一化坐标
    // precision: 曲率精度, 值越小→锚点越多(细节越丰富), 值越大→锚点越少(更平滑)
    // CR补偿 ×2 — CR插值偏差≈弦高1/4, 弦高容差翻倍后渲染精度
    // 不变而平滑轮廓锚点约减半
    float epsilon = precision * 2.0f;
    float minContourLen = 20.0f; // 最小轮廓周长(像素), 过滤噪点
    
    for (auto& contour : allContours) {
        // 计算轮廓周长
        float perim = 0;
        int nc = (int)contour.size();
        for (int i = 0; i < nc; i++) {
            int j = (i+1) % nc;
            float ddx = contour[j].first - contour[i].first;
            float ddy = contour[j].second - contour[i].second;
            perim += std::sqrt(ddx*ddx + ddy*ddy);
        }
        if (perim < minContourLen) continue;
        
        // RDP简化(开放路径模式: 闭合轮廓拆成开放路径处理)
        // 将闭合轮廓的首尾相同点作为起止点
        auto simplified = rdpSimplify(contour, epsilon);
        
        // 确保至少3个锚点
        if (simplified.size() < 3) {
            // fallback: 均匀采样4个点
            simplified.clear();
            for (int i = 0; i < 4; i++) {
                int idx = i * nc / 4;
                simplified.push_back(contour[idx]);
            }
        }
        
        // CR拐角结构化 — 拐角(转角≥60°且邻边≥6px)替换为
        // [入,角,角,出]4锚(入段切线精确沿入边/出段沿出边):
        // 直边0中间点, 精确匹配下控制点最少; 噪声转角保留单点防4×膨胀;
        // minRounding=epsilon 偏差驱动: 圆角偏差≤容差的小弯保留单锚
        // (自然轮廓免C×2重复控制点)
        simplified = crCornerStructureAnchorsP(simplified, 60.0f, 6.0f,
                                               epsilon);
        
        // 限制最大锚点数(避免过于复杂) — 上限与精度联动: 精度越低(值越小)允许锚点越多
        // 0.1→256, 0.5→128, 1.0→64, 3.0→32; 保证低精度时精确匹配轮廓细节
        // 硬上限 kWireframeMaxAnchors=256 — 单线框控制点不得超过256
        int maxAnchors = std::clamp((int)std::lround(64.0f / precision), 32,
                                    (int)kWireframeMaxAnchors);
        if (simplified.size() > maxAnchors) {
            // 用更大的epsilon重新简化
            simplified = rdpSimplify(contour, epsilon * 4);
            if (simplified.size() > maxAnchors) {
                // 强制均匀下采样 — ceil分步: 结果≤maxAnchors且尽量接近上限
                std::vector<std::pair<float,float>> downsampled;
                int step = ((int)simplified.size() + maxAnchors - 1) / maxAnchors;
                if (step < 1) step = 1;
                for (int i = 0; i < (int)simplified.size(); i += step) {
                    downsampled.push_back(simplified[i]);
                }
                simplified = std::move(downsampled);
            }
        }
        
        // 转归一化坐标 [0,1]² (相对于canvasW/canvasH)
        std::vector<std::pair<float,float>> anchors;
        anchors.reserve(simplified.size());
        for (const auto& [px, py] : simplified) {
            anchors.push_back({px / canvasW, py / canvasH});
        }
        result.push_back(std::move(anchors));
    }
    
    return result;
}

// 剪贴板 — ClipboardData定义在editor_paint.h中
// (#2531) 输出统一为straight alpha(非预乘): RGB=图层原色, A=层alpha×选区
// 覆盖率×(1-erase) — 图层像素/系统剪贴板PNG都按straight alpha消费,
// 半透明边缘颜色不发暗; 变换路径用预乘双线性采样(边缘高质量平滑)。

// ══════ 剪贴板 (需求#2734-9/10: 作用于选中的所有像素图层) ══════

// ══════ (#2740) 范围蒙版GPU管线 (纯GPU化Wave3) ══════
// 线框/蒙版图层并集+选区交集全GPU化(maskUnionPass MAX累积/取反组合),
// 禁止CPU逐像素union/min。消费端: paintDabs/paintGradient(RGBA.A约定)/
// applyEraseClipPass/compositeTexPass(R8.r自动判定); CPU仅剩undo增量
// bbox的R8回读+扫描(持久层数据整理, 同#2738口径)。

// (#2738, 定义于下方GPU化辅助区) 图层本地↔画布仿射(行主序2x3)
static void layerCanvasAffine(const Layer* l, float l2c[6], float c2l[6]);

// maskUnionPass的mvp: 画布dst像素NDC(y向上)→c2l→层本地→层蒙版采样uv。
// 列主序同renderMesh/applyEraseClipPass: shader suv=(mul(mvp,ndc).xy/w)*0.5
// +0.5, ndc=(uv.x*2-1, 1-uv.y*2); suv出[0,1]层外由shader返回0(不贡献并集)。
// 无变换(offset=0/scale=1/rot=0)=单位阵=uv直通。变换感知与显示路径
// buildLayerCanvasMVP同口径(canvasToLayerLocal同源数学) — 语义修正:
// 变换后图层的作用范围=用户可见范围(旧CPU版仅offset平铺与显示不一致)。
static void buildMaskSampleMVP(render::Mat4& mvp, const Layer* l,
                               int canvasW, int canvasH) {
    float l2c[6], c2l[6];
    layerCanvasAffine(l, l2c, c2l);
    float A = c2l[0], B = c2l[1], C = c2l[2];
    float D = c2l[3], E = c2l[4], F = c2l[5];
    float lw = (float)l->w, lh = (float)l->h;
    float CW = (float)canvasW, CH = (float)canvasH;
    for (int i = 0; i < 16; i++) mvp[i] = 0.f;
    mvp[0] = A * CW / lw;   mvp[4] = -B * CH / lw;
    mvp[12] = (A * CW + B * CH + 2.f * C) / lw - 1.f;
    mvp[1] = D * CW / lh;   mvp[5] = -E * CH / lh;
    mvp[13] = (D * CW + E * CH + 2.f * F) / lh - 1.f;
    mvp[10] = 1.f; mvp[15] = 1.f;
}

// (#2749) 显式线框/蒙版图层集的并集RT: 逐层maskUnionPass(MAX)累积进R8画布空间RT。
// curve层inverted取反; 变换感知完整仿射(见buildMaskSampleMVP)。
// (#2750) 蒙版层内容=完整RGBA像素(texHandle): maskUnionPass采样RGBA自动取A=强度;
// 线框层内容=eraseMask纹理(A=强度)。
// 空集合/无有效蒙版=INVALID_TEX(不限制范围); 调用方负责destroyTexture。
render::TexHandle buildMaskUnionRT(EditorContext& ctx, const std::vector<Layer*>& layers) {
    auto* B = render::g_backend;
    if (!B || ctx.canvasW <= 0 || ctx.canvasH <= 0) return render::INVALID_TEX;
    render::TexHandle clipRT = render::INVALID_TEX;
    for (Layer* l : layers) {
        if (!l || !(l->isMaskLayer || l->isCurveLayer || l->isTextLayer)) continue;
        render::TexHandle srcTex = render::INVALID_TEX;
        bool invert = false;
        if (l->isMaskLayer || l->isTextLayer) {
            // (#2947) 文本层作模版: 烘焙像素 RGBA 的 A 通道即强度(同蒙版层口径)
            if (l->pixels.empty() || l->w <= 0 || l->h <= 0) continue;
            if (!l->texHandle || l->texDirty) l->uploadTexture();
            srcTex = (render::TexHandle)l->texHandle;   // RGBA采样取A=强度
        } else {
            if (!l->hasEraseMask() || l->w <= 0 || l->h <= 0) continue;
            if (!l->maskTexHandle || l->maskTexDirty) l->uploadMaskTexture();
            srcTex = (render::TexHandle)l->maskTexHandle;
            invert = l->inverted;
        }
        if (!srcTex) continue;
        if (clipRT == render::INVALID_TEX) {
            clipRT = B->createMaskTexture(ctx.canvasW, ctx.canvasH);
            if (clipRT == render::INVALID_TEX) return render::INVALID_TEX;
        }
        render::Mat4 mvp;
        buildMaskSampleMVP(mvp, l, ctx.canvasW, ctx.canvasH);
        B->maskUnionPass(clipRT, srcTex, invert, &mvp);
    }
    return clipRT;
}

// 范围蒙版并集RT: 选中mask/curve图层(蒙版=像素alpha/线框=eraseMask, A=强度)
// 逐层maskUnionPass(MAX)累积进R8画布空间RT(255=生效)。curve层inverted取反
// (与编辑选区重建语义一致)。语义修正: 变换感知完整仿射(见buildMaskSampleMVP)。
// curveOnly(#2750-4): 蒙版层作为画笔编辑目标时, 范围限制仅来自选中的线框图层。
render::TexHandle buildRangeMaskRT(EditorContext& ctx, bool curveOnly) {
    std::vector<Layer*> maskLayers;
    for (int i : ctx.getSelectedIndices()) {
        if (i < 0 || i >= (int)ctx.layers.size()) continue;
        Layer* l = ctx.layers[i].get();
        if (!l) continue;
        if (curveOnly) {
            if (!l->isCurveLayer) continue;   // 蒙版绘制模式: 仅线框限制范围
        } else if (!(l->isMaskLayer || l->isCurveLayer || l->isTextLayer)) {
            continue;   // (#2947) 文本层可作模版(与像素/模版层同时选中起效, 可多选)
        }
        maskLayers.push_back(l);
    }
    return buildMaskUnionRT(ctx, maskLayers);
}

// 画布空间有效裁剪RT = 选区 ∩ 范围蒙版; R8单通道画布空间(255=生效)。
// 交集 = 1 - max(1-range, 1-sel) 三pass(MAX+取反组合, CPU零逐像素)。
// INVALID_TEX=无限制(全画布); 调用方负责destroyTexture。
render::TexHandle buildCanvasClipRT(EditorContext& ctx, bool curveOnly) {
    auto* B = render::g_backend;
    if (!B) return render::INVALID_TEX;
    render::TexHandle rangeRT = buildRangeMaskRT(ctx, curveOnly);
    bool hasSel = ctx.selection.hasSelection() &&
                  (int)ctx.selection.mask.size() == ctx.canvasW * ctx.canvasH;
    if (rangeRT == render::INVALID_TEX && !hasSel) return render::INVALID_TEX;
    if (rangeRT == render::INVALID_TEX) {
        // 仅选区: RGBA选区纹理(A=强度)→R8
        render::TexHandle selTex = getSelectionTexture();
        render::TexHandle out = B->createMaskTexture(ctx.canvasW, ctx.canvasH);
        if (out && selTex) B->maskUnionPass(out, selTex);
        else { if (out) B->destroyTexture(out); out = render::INVALID_TEX; }
        return out;
    }
    if (!hasSel) return rangeRT;   // 仅范围
    // 范围∩选区
    render::TexHandle selTex = getSelectionTexture();
    render::TexHandle inv = B->createMaskTexture(ctx.canvasW, ctx.canvasH);
    render::TexHandle out = B->createMaskTexture(ctx.canvasW, ctx.canvasH);
    if (!selTex || !inv || !out) {
        if (inv) B->destroyTexture(inv);
        if (out) B->destroyTexture(out);
        B->destroyTexture(rangeRT);
        return render::INVALID_TEX;
    }
    B->maskUnionPass(inv, rangeRT, true);    // inv = 1-range
    B->maskUnionPass(inv, selTex, true);     // inv = max(1-range, 1-sel)
    B->maskUnionPass(out, inv, true);        // out = 1-inv = min(range, sel)
    B->destroyTexture(inv);
    B->destroyTexture(rangeRT);
    return out;
}

// 单通道蒙版RT非零包围盒: R8单次回读+行扫描(undo增量/回读区域, 持久层)
void computeMaskBBox(render::TexHandle maskRT, int w, int h, int bbox[4]) {
    bbox[0] = w; bbox[1] = h; bbox[2] = -1; bbox[3] = -1;
    auto* B = render::g_backend;
    if (!B || !maskRT || w <= 0 || h <= 0) return;
    static thread_local std::vector<uint8_t> buf;
    buf.resize((size_t)w * h);
    B->readbackTexture(maskRT, buf.data(), 0, 0, w, h);   // R8: 1字节/像素
    for (int y = 0; y < h; y++) {
        const uint8_t* row = buf.data() + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            if (!row[x]) continue;
            if (x < bbox[0]) bbox[0] = x;
            if (x > bbox[2]) bbox[2] = x;
            if (y < bbox[1]) bbox[1] = y;
            if (y > bbox[3]) bbox[3] = y;
        }
    }
}

// ══════ (#2738) 剪贴板GPU化辅助 ══════
// 图像编辑计算全GPU(pass/renderMesh); CPU仅剩红线允许的数据持久层:
// clip蒙版构建展开上传(输入准备)/回读后undo快照副本/剪贴板DIB整理。

// 图层GPU纹理就绪: 不存在或pixels权威(texDirty)时上传
static render::TexHandle gpuLayerTex(Layer* l) {
    if (!render::g_backend || !l) return render::INVALID_TEX;
    if (!l->texHandle || l->texDirty) l->uploadTexture();
    return (render::TexHandle)l->texHandle;
}

// 图层本地↔画布仿射(2x3行主序): 与canvasToLayerLocal/layerLocalToCanvas同源数学
static void layerCanvasAffine(const Layer* l, float l2c[6], float c2l[6]) {
    float lcx = l->w * 0.5f, lcy = l->h * 0.5f;
    float sx = l->scaleX, sy = l->scaleY;
    if (std::abs(sx) < 0.001f) sx = sx < 0.f ? -0.001f : 0.001f;
    if (std::abs(sy) < 0.001f) sy = sy < 0.f ? -0.001f : 0.001f;
    float rot = l->rotation * kPi / 180.f;
    float c = std::cos(rot), s = std::sin(rot);
    l2c[0] = sx * c;  l2c[1] = -sy * s;
    l2c[2] = l->effOffX() + lcx - lcx * l2c[0] - lcy * l2c[1];   // (#3046) 有效偏移
    l2c[3] = sx * s;  l2c[4] = sy * c;
    l2c[5] = l->effOffY() + lcy - lcx * l2c[3] - lcy * l2c[4];
    c2l[0] = c / sx;  c2l[1] = s / sx;
    c2l[2] = lcx - (l->effOffX() + lcx) * c2l[0] - (l->effOffY() + lcy) * c2l[1];
    c2l[3] = -s / sy; c2l[4] = c / sy;
    c2l[5] = lcy - (l->effOffX() + lcx) * c2l[3] - (l->effOffY() + lcy) * c2l[4];
}

// (#2737①)applyEraseClipPass的mvp: 层像素uv(行0=ly0)→l2c→画布→clip采样uv。
// 列主序同renderMesh; shader侧 cuv=(mul(mvp,ndc).xy/w)*0.5+0.5,
// ndc=(uv.x*2-1, 1-uv.y*2) — 已变换图层对齐画布空间蒙版。
static void buildLocalEraseMVP(render::Mat4& mvp, const Layer* l,
                               int canvasW, int canvasH) {
    float l2c[6], c2l[6];
    layerCanvasAffine(l, l2c, c2l);
    float a = l2c[0], b = l2c[1], c0 = l2c[2];
    float d = l2c[3], e = l2c[4], f = l2c[5];
    float lw = (float)l->w, lh = (float)l->h;
    float CW = (float)canvasW, CH = (float)canvasH;
    for (int i = 0; i < 16; i++) mvp[i] = 0.f;
    mvp[0] = a * lw / CW;   mvp[4] = -b * lh / CW;
    mvp[12] = (a * lw + b * lh + 2.f * c0) / CW - 1.f;
    mvp[1] = d * lw / CH;   mvp[5] = -e * lh / CH;
    mvp[13] = (d * lw + e * lh + 2.f * f) / CH - 1.f;
    mvp[10] = 1.f; mvp[15] = 1.f;
}

// (#2749) 层像素uv→画布uv 的 clip 采样矩阵(与applyEraseClipPass同构造):
// 调色范围合成pass以此在画布空间蒙版RT上采样。
void buildLayerCanvasClipMVP(render::Mat4& mvp, const Layer* l,
                             int canvasW, int canvasH) {
    buildLocalEraseMVP(mvp, l, canvasW, canvasH);
}

// (#2749 看图侧) 数据版: Layer替身只带 w/h/offset(缓存图层无缩放/旋转), 走同仿射
void buildLayerCanvasClipMVPFromRect(render::Mat4& mvp, int w, int h,
                                     int offX, int offY, int canvasW, int canvasH) {
    Layer stand;
    stand.w = w; stand.h = h;
    stand.offsetX = (float)offX; stand.offsetY = (float)offY;
    buildLocalEraseMVP(mvp, &stand, canvasW, canvasH);
}

// (#2749) 调色范围并集: 按 adjust.maskLinks 解析的线框/蒙版图层并集;
// 无链接=INVALID_TEX(不限制范围)。调用方负责destroyTexture。
// (#2759/#13506风主裁决) 可见性唯一作用=图层内容是否显示, 不影响功能:
// 隐藏的链接层照常参与并集
render::TexHandle buildAdjustMaskRT(EditorContext& ctx, const EditorAdjustData& a) {
    if (!a.hasLinks()) return render::INVALID_TEX;
    // (#2759/#13506风主裁决) 可见性唯一作用=图层内容是否显示, 不影响功能:
    // 隐藏的链接线框/蒙版层照常参与调色范围并集
    return buildMaskUnionRT(ctx, ctx.resolveAdjustMaskLayers(a));
}

// (#2749 看图侧) 缓存原始数据版并集: eraseMask(1字节/像素)展开成RGBA(A=强度)
// 暂存纹理, 逐层 maskUnionPass(MAX) 累积进R8画布空间RT; curve层 inverted取反。
// (#2750) rgba=蒙版层完整RGBA像素(直通alpha=强度): 暂存纹理直传(采样自动取A)。
// 缓存图层只有 offset(无 scale/rotation) — 用轻量 Layer 替身走同一仿射数学。
render::TexHandle buildMaskUnionRTFromData(int canvasW, int canvasH,
                                           const std::vector<MaskRefData>& refs) {
    auto* B = render::g_backend;
    if (!B || canvasW <= 0 || canvasH <= 0) return render::INVALID_TEX;
    render::TexHandle out = render::INVALID_TEX;
    static thread_local std::vector<uint8_t> rgbaBuf;
    for (const auto& r : refs) {
        // (#2849) GPU直通蒙版(画布空间R8, rasterizeCurveAnchorsToRT产物):
        // 零CPU展开/上传, 放置同CPU位图口径(w/h/offX仿射), 用后按owned销毁
        if (r.maskTex != 0) {
            if (out == render::INVALID_TEX) {
                out = B->createMaskTexture(canvasW, canvasH);
                if (out == render::INVALID_TEX) {
                    if (r.maskTexOwned)
                        B->destroyTexture((render::TexHandle)r.maskTex);
                    return render::INVALID_TEX;
                }
            }
            Layer stand;
            stand.w = r.w; stand.h = r.h;
            stand.offsetX = (float)r.offX; stand.offsetY = (float)r.offY;
            render::Mat4 mvp;
            buildMaskSampleMVP(mvp, &stand, canvasW, canvasH);
            B->maskUnionPass(out, (render::TexHandle)r.maskTex, r.inverted, &mvp);
            if (r.maskTexOwned) B->destroyTexture((render::TexHandle)r.maskTex);
            continue;
        }
        const bool useRgba = r.rgba && (size_t)r.w * r.h * 4 == r.rgba->size();
        if (!useRgba && (!r.mask || r.w <= 0 || r.h <= 0)) continue;
        if (!useRgba && (size_t)r.w * r.h != r.mask->size()) continue;
        if (out == render::INVALID_TEX) {
            out = B->createMaskTexture(canvasW, canvasH);
            if (out == render::INVALID_TEX) return render::INVALID_TEX;
        }
        render::TexHandle mt = render::INVALID_TEX;
        if (useRgba) {
            mt = B->createStagingTexture(r.w, r.h);
            if (mt != render::INVALID_TEX)
                B->updateTextureData(mt, r.rgba->data(), r.w, r.h);
        } else {
            rgbaBuf.resize((size_t)r.w * r.h * 4);
            for (size_t i = 0; i < (size_t)r.w * r.h; i++) {
                rgbaBuf[i*4+0] = 0; rgbaBuf[i*4+1] = 0; rgbaBuf[i*4+2] = 0;
                rgbaBuf[i*4+3] = (*r.mask)[i];
            }
            mt = B->createStagingTexture(r.w, r.h);
            if (mt != render::INVALID_TEX)
                B->updateTextureData(mt, rgbaBuf.data(), r.w, r.h);
        }
        if (mt == render::INVALID_TEX) continue;
        Layer stand;
        stand.w = r.w; stand.h = r.h;
        stand.offsetX = (float)r.offX; stand.offsetY = (float)r.offY;
        render::Mat4 mvp;
        buildMaskSampleMVP(mvp, &stand, canvasW, canvasH);
        B->maskUnionPass(out, mt, r.inverted, &mvp);
        B->destroyTexture(mt);
    }
    return out;
}


// canvas空间图层MVP(editor.cpp buildLayerCanvasMVP同数学): copy合成GPU管线用
static void buildLayerCanvasMvpLocal(render::Mat4& mvp, Layer* l,
                                     int canvasW, int canvasH) {
    float canvasAnchorX = (l->effOffX() + l->w * 0.5f - canvasW * 0.5f);   // (#3046) 有效偏移
    float canvasAnchorY = (l->effOffY() + l->h * 0.5f - canvasH * 0.5f);
    bool hasRot = std::abs(l->rotation) > 0.01f;
    bool hasScale = std::abs(l->scaleX - 1.f) > 0.01f ||
                    std::abs(l->scaleY - 1.f) > 0.01f;
    if (!hasRot && !hasScale) {
        buildImageMVP_FBO(mvp, (float)l->w, (float)l->h, 1.0f, 0.0f,
                          canvasAnchorX, canvasAnchorY,
                          (float)canvasW, (float)canvasH, 0.0f);
        return;
    }
    render::Mat4 ortho;
    for (int j = 0; j < 16; ++j) ortho[j] = 0.0f;
    ortho[0] = 2.0f / canvasW;
    ortho[5] = -2.0f / canvasH;
    ortho[10] = 1.0f;
    ortho[12] = -1.0f; ortho[13] = 1.0f; ortho[15] = 1.0f;
    render::Mat4 Tview;
    render::mat4Identity(Tview);
    Tview[12] = canvasW * 0.5f + canvasAnchorX;
    Tview[13] = canvasH * 0.5f + canvasAnchorY;
    render::Mat4 Slayer;
    for (int j = 0; j < 16; ++j) Slayer[j] = 0.0f;
    Slayer[0] = std::max(l->scaleX, 0.001f);
    Slayer[5] = std::max(l->scaleY, 0.001f);
    Slayer[10] = 1.0f; Slayer[15] = 1.0f;
    float lrad = l->rotation * kPi / 180.0f;
    float lrc = cosf(lrad), lrs = sinf(lrad);
    render::Mat4 Rlayer;
    for (int j = 0; j < 16; ++j) Rlayer[j] = 0.0f;
    Rlayer[0] = lrc; Rlayer[1] = lrs;
    Rlayer[4] = -lrs; Rlayer[5] = lrc;
    Rlayer[10] = 1.0f; Rlayer[15] = 1.0f;
    render::Mat4 Sview;
    for (int j = 0; j < 16; ++j) Sview[j] = 0.0f;
    Sview[0] = (float)l->w * 0.5f;
    Sview[5] = (float)l->h * 0.5f;
    Sview[10] = 1.0f; Sview[15] = 1.0f;
    render::Mat4 tmp1, tmp2, tmp3;
    render::mat4Mul(tmp1, Sview, Slayer);
    render::mat4Mul(tmp2, Rlayer, tmp1);
    render::mat4Mul(tmp3, Tview, tmp2);
    render::mat4Mul(mvp, ortho, tmp3);
}

// 画布矩形(4角c2l变换)→图层本地保守包围盒∩层(含端点)
static void canvasRectToLayerBBox(const Layer* l, float cx0, float cy0,
                                  float cx1, float cy1, int out[4]) {
    float corners[4][2] = {{cx0, cy0}, {cx1, cy0}, {cx1, cy1}, {cx0, cy1}};
    float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
    for (auto& c : corners) {
        float lx, ly;
        canvasToLayerLocal(l, c[0], c[1], lx, ly);
        minX = std::min(minX, lx); maxX = std::max(maxX, lx);
        minY = std::min(minY, ly); maxY = std::max(maxY, ly);
    }
    out[0] = std::max(0, (int)std::floor(minX));
    out[1] = std::max(0, (int)std::floor(minY));
    out[2] = std::min(l->w - 1, (int)std::ceil(maxX));
    out[3] = std::min(l->h - 1, (int)std::ceil(maxY));
}

// GPU层纹理区域→CPU pixels单次同步回读落地(undo/保存持久层副本)
// + texDirty=false(GPU权威) + markChangeRect + invalidateDirtyRect(#2742联动)
static void gpuSyncPixelsFromTex(Layer* l, int x0, int y0, int w, int h) {
    auto* B = render::g_backend;
    if (!B || !l || !l->texHandle) return;
    x0 = std::max(0, x0); y0 = std::max(0, y0);
    w = std::min(w, l->w - x0); h = std::min(h, l->h - y0);
    if (w <= 0 || h <= 0) return;
    static thread_local std::vector<uint8_t> tmp;
    tmp.resize((size_t)w * h * 4);
    B->readbackTexture((render::TexHandle)l->texHandle, tmp.data(), x0, y0, w, h);
    if (l->pixels.size() != (size_t)l->w * l->h * 4)
        l->pixels.assign((size_t)l->w * l->h * 4, 0);   // 补齐期底图: 持久层副本补零
    for (int y = 0; y < h; y++)
        memcpy(l->pixels.data() + ((size_t)(y0 + y) * l->w + x0) * 4,
               tmp.data() + (size_t)y * w * 4, (size_t)w * 4);
    l->texDirty = false;
    l->markChangeRect(x0, y0, x0 + w - 1, y0 + h - 1);
    l->invalidateDirtyRect();
}

// 清除图层在画布裁剪范围内的像素(straight RGB和A同乘(1-强度), 变换感知)
// 与eraseMask合成语义一致(erase擦除RGB和A); clipRT=INVALID_TEX清空整层
// (#2738) 纯GPU: applyEraseClipPass(层RT, clip蒙版纹理, mvp) — 已变换图层经
// mvp采样画布空间clip; 完成后单次回读bbox落地pixels(undo持久层副本)。
// (#2740) clipRT=R8单通道(buildCanvasClipRT产物, 采样自动取.r);
// cbbox=clip非零包围盒(computeMaskBBox产物, undo回读区域; null=保守全量)。
void clearLayerPixelsInCanvasClip(Layer* l, render::TexHandle clipRT,
                                  int canvasW, int canvasH,
                                  const int cbbox[4]) {
    auto* B = render::g_backend;
    if (!l || l->w <= 0 || l->h <= 0 || !B) return;
    render::TexHandle tex = gpuLayerTex(l);
    if (!tex) return;
    if (clipRT == render::INVALID_TEX) {   // 无限制: GPU清空整层RT
        B->beginPaintTarget(tex);
        B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
        B->endPaintTarget();
        if (l->pixels.size() == (size_t)l->w * l->h * 4)
            std::memset(l->pixels.data(), 0, l->pixels.size());
        l->texDirty = false;   // GPU纹理=权威(全0)
        l->markFullChange();   // undo全量 + 强制全量上传联动(#2742)
        editorCtx().markSceneDirtyFull();   // (#2742) GPU纹理已变→场景FBO重绘
        g_viewer.needsUpdate = true;   // #2734: delete路径viewer缓存刷新信号
        return;
    }
    render::Mat4 mvp;
    buildLocalEraseMVP(mvp, l, canvasW, canvasH);
    B->applyEraseClipPass(tex, clipRT, &mvp);
    l->texDirty = false;   // GPU纹理=权威
    // undo落地: clip非零bbox(l2c四角包围盒∩层)单次回读; 变换映射区域复杂时
    // 回退全量标记(与旧CPU版markFullChange保守语义一致)
    int bb[4];
    if (cbbox && cbbox[2] >= cbbox[0])
        canvasRectToLayerBBox(l, (float)cbbox[0], (float)cbbox[1],
                              (float)(cbbox[2] + 1), (float)(cbbox[3] + 1), bb);
    if (cbbox && cbbox[2] >= cbbox[0] && bb[2] >= bb[0] && bb[3] >= bb[1])
        gpuSyncPixelsFromTex(l, bb[0], bb[1], bb[2] - bb[0] + 1, bb[3] - bb[1] + 1);
    else
        l->markFullChange();   // cbbox缺省/clip全零/映射出界: 保守全量undo
    editorCtx().markSceneDirtyFull();   // (#2742) GPU纹理已变→场景FBO重绘
    g_viewer.needsUpdate = true;   // #2734: cut/delete路径viewer缓存刷新信号
}

// 复制: 选中的所有像素图层在作用范围内的合并内容 (需求#2734-9)
// (#2738) 纯GPU: 逐层renderMesh(变换/eraseMask烘焙/opacity)合成到临时画布RT
// → clip调制(maskUnionPass取反+applyEraseClipPass, GPU交并) → readbackTexture
// 单次回读 → CPU仅做剪贴板数据整理(bbox提取, 持久层)。
// (#2743) F16合成RT+回读float域精确unpremul: 旧8bit预乘回读后CPU除法
// 还原straight在低alpha边缘放大量化误差(±0.5/a=淡黑边进剪贴板),
// F16(10bit尾数)使回读unpremul后误差≤1LSB, 整理循环零转换直拷贝。
bool copySelection(EditorContext& ctx, ClipboardData& out) {
    auto targets = ctx.collectSelectedPixelLayers();
    if (targets.empty() || ctx.canvasW <= 0 || ctx.canvasH <= 0) return false;
    auto* B = render::g_backend;
    if (!B) return false;
    int W = ctx.canvasW, H = ctx.canvasH;
    render::TexHandle compRT = B->createStagingTextureF16(W, H);   // (#2743) F16
    render::MeshHandle quad = B->createQuadMesh();
    bool ok = compRT && quad;
    if (ok) {
        B->beginPaintTarget(compRT);
        B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
        B->setDeformBuffer(nullptr, 0);
        B->setBlendMode(0);
        B->setNearestFilter(true);
        for (Layer* l : targets) {
            if (!l || l->w <= 0 || l->h <= 0 || l->opacity <= 0.f) continue;
            render::TexHandle tex = gpuLayerTex(l);
            if (!tex) continue;
            render::Mat4 mvp;
            buildLayerCanvasMvpLocal(mvp, l, W, H);
            B->renderMesh(quad, tex, mvp, l->opacity, 0, 0, 0);
        }
        B->setNearestFilter(false);
        B->endPaintTarget();
    }
    // clip调制(GPU): (#2740) clipRT=选区∩范围蒙版(R8, GPU并集/交集) →
    // inv=1-clip(max并集取反) → comp *= 1-inv = comp *= clip
    render::TexHandle clipRT = buildCanvasClipRT(ctx);
    if (ok && clipRT != render::INVALID_TEX) {
        render::TexHandle invRT = B->createMaskTexture(W, H);
        if (invRT) {
            B->maskUnionPass(invRT, clipRT, true);
            // compRT为renderMesh预乘产物: rgb同乘变体(预乘空间擦除一致性)
            B->applyEraseClipPass(compRT, invRT, nullptr, /*straightAlpha=*/false);
            B->destroyTexture(invRT);
        }
    }
    if (clipRT != render::INVALID_TEX) B->destroyTexture(clipRT);
    // 单次回读(供系统剪贴板, 持久层): (#2743) float域精确unpremul→straight
    static thread_local std::vector<uint8_t> comp;
    comp.assign((size_t)W * H * 4, 0);
    if (ok)
        B->readbackTextureF16Unpremul(compRT, comp.data(), 0, 0, W, H);
    if (compRT) B->destroyTexture(compRT);
    if (quad) B->destroyMesh(quad);
    if (!ok) return false;
    // bbox提取(回读数据=剪贴板持久层数据整理, CPU允许)
    int minX = W, minY = H, maxX = -1, maxY = -1;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            if (comp[((size_t)y * W + x) * 4 + 3] == 0) continue;
            if (x < minX) minX = x; if (x > maxX) maxX = x;
            if (y < minY) minY = y; if (y > maxY) maxY = y;
        }
    if (maxX < minX || maxY < minY) return false;   // 空内容
    int w = maxX - minX + 1, h = maxY - minY + 1;
    out.w = w; out.h = h; out.offsetX = minX; out.offsetY = minY;
    out.pixels.assign((size_t)w * h * 4, 0);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const uint8_t* src = comp.data() + ((size_t)(minY + y) * W + minX + x) * 4;
            uint8_t a = src[3];
            if (a == 0) continue;   // clip==0处已被GPU调制为a=0
            uint8_t* dst = out.pixels.data() + ((size_t)y * w + x) * 4;
            dst[0] = src[0];   // (#2743) 回读已straight, 零转换直拷贝
            dst[1] = src[1];
            dst[2] = src[2];
            dst[3] = a;
        }
    return true;
}

// 剪切: 复制合并内容 + 删除选中未锁定像素图层作用范围内像素 (需求#2734-10)
bool cutSelection(EditorContext& ctx, ClipboardData& out) {
    if (!copySelection(ctx, out)) return false;
    auto targets = ctx.collectPaintTargets();   // 未锁定且可见
    if (targets.empty()) return true;           // 复制成功但无可剪切层(全锁定): 只复制
    editorFlushPendingStrokeReadbacks();
    for (Layer* l : targets) bakeAdjustForEdit(l);   // 调色层先烘焙 (需求#2734-6)
    // (#2740) GPU clipRT + R8回读bbox(undo增量, 持久层)
    render::TexHandle clipRT = buildCanvasClipRT(ctx);
    int cbbox[4];
    if (clipRT != render::INVALID_TEX)
        computeMaskBBox(clipRT, ctx.canvasW, ctx.canvasH, cbbox);
    const int* clipBB = (clipRT != render::INVALID_TEX) ? cbbox : nullptr;
    for (Layer* l : targets)
        clearLayerPixelsInCanvasClip(l, clipRT, ctx.canvasW, ctx.canvasH, clipBB);
    if (clipRT != render::INVALID_TEX) render::g_backend->destroyTexture(clipRT);
    ctx.markDirty();
    pushHistorySnapshot();
    return true;
}

// 粘贴: 剪贴板内容直接合成到选中且未锁定的所有像素图层 (需求#2734-10)
// 位置=剪贴板复制时画布位置(offsetX/Y), 作用范围=选区∩范围蒙版
// (#2738) 纯GPU两步; (#2743) 根治粘贴黑边: ①画布空间src RT改F16+clear
// (straight-over就位到全透明底=premul数据, F16零量化; 旧8bit RT未clear
// =垃圾底混入+premul量化) ②renderMesh替换为pasteApplyPass(层快照+PS
// blendOver公式直写): premul域bilinear重采样(无straight采样黑边)→
// float域精确unpremul→straight over含除法(与老CPU blendOver(strength=1)
// 同语义)→Replace直写straight层RT — 消灭double-premul(rgb*a²进straight
// 纹理=淡黑边主源)与纹理约定混用(premul over blend无法表达straight dst
// 的除法合成)。
void pasteSelection(EditorContext& ctx, const ClipboardData& clip) {
    if (clip.w <= 0 || clip.h <= 0 ||
        clip.pixels.size() != (size_t)clip.w * clip.h * 4) return;
    auto targets = ctx.collectPaintTargets();
    if (targets.empty()) return;
    editorFlushPendingStrokeReadbacks();
    auto* B = render::g_backend;
    if (!B) return;
    for (Layer* l : targets) bakeAdjustForEdit(l);   // 调色层先烘焙 (需求#2734-6)
    // (#2740) GPU clipRT: 选区∩范围蒙版(R8, GPU并集/交集; INVALID=无限制)
    render::TexHandle clipRT = buildCanvasClipRT(ctx);
    int cmask = ctx.channelMask();
    // ① 画布空间src RT(#2743 F16+clear): straight-over就位+clip调制+通道
    // 掩码 → 全透明底上=premul数据(F16零量化); 未clear=内容未定义垃圾底
    render::MeshHandle quad = B->createQuadMesh();
    render::TexHandle srcTex = B->createTexture(clip.pixels.data(), clip.w, clip.h);
    render::TexHandle srcRT = render::INVALID_TEX;
    if (quad && srcTex && (srcRT = B->createStagingTextureF16(ctx.canvasW, ctx.canvasH))) {
        B->beginPaintTarget(srcRT);
        B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
        B->endPaintTarget();
        B->compositeTexPass(srcRT, srcTex, clipRT, clip.offsetX, clip.offsetY, cmask);
    }
    // ② 逐层: 层快照+pasteApplyPass(premul重采样+blendOver直写) + undo回读落地
    bool any = false;
    if (srcRT != render::INVALID_TEX && quad) {
        for (Layer* l : targets) {
            if (!l || l->w <= 0 || l->h <= 0) continue;
            render::TexHandle tex = gpuLayerTex(l);
            if (!tex) continue;
            render::TexHandle snap = B->createStagingTexture(l->w, l->h);
            if (!snap) continue;
            B->copyTexture(snap, tex);   // dst快照(读写同纹理禁止)
            render::Mat4 mvp;
            buildLocalEraseMVP(mvp, l, ctx.canvasW, ctx.canvasH);
            if (!B->pasteApplyPass(tex, snap, srcRT, mvp, cmask)) {
                B->destroyTexture(snap);   // shader未就绪: 层保持原状, 调用方重试
                continue;
            }
            B->destroyTexture(snap);
            l->texDirty = false;   // GPU纹理=权威
            // undo落地: src画布矩形(c2l四角包围盒∩层)单次回读
            int bb[4];
            canvasRectToLayerBBox(l, (float)clip.offsetX, (float)clip.offsetY,
                                  (float)(clip.offsetX + clip.w),
                                  (float)(clip.offsetY + clip.h), bb);
            if (bb[2] >= bb[0] && bb[3] >= bb[1])
                gpuSyncPixelsFromTex(l, bb[0], bb[1], bb[2] - bb[0] + 1, bb[3] - bb[1] + 1);
            else
                l->markFullChange();
            any = true;
        }
    }
    if (srcRT != render::INVALID_TEX) B->destroyTexture(srcRT);
    if (srcTex) B->destroyTexture(srcTex);
    if (clipRT != render::INVALID_TEX) B->destroyTexture(clipRT);
    if (quad) B->destroyMesh(quad);
    if (!any) return;
    editorCtx().markSceneDirtyFull();   // (#2742) GPU层纹理已变→场景FBO重绘
    ctx.markDirty();
    g_viewer.needsUpdate = true;   // #2734: paste路径viewer缓存刷新信号
    pushHistorySnapshot();
}

// ============================================================================
// 调光调色 & 滤镜 — (#2741④) 纯GPU: applyAdjustments/applyBlurPass/
// filterMiscPass; CPU逐像素实现已删除。editor_rpc filter端点/看图模式
// 兼容路径的调用者(活符号)保留→GPU化; 主路径adjust面板=实时GPU未受影响。
// ============================================================================

// 通用单pass调色: 层快照→AdjustParams→applyAdjustments→回读落地(undo持久层)
template <typename F>
static void gpuAdjustLayer(Layer* l, F&& fillParams) {
    if (!l || l->w <= 0 || l->h <= 0) return;
    auto* B = render::g_backend;
    if (!B) { fprintf(stderr, "[editor] adjust: no GPU backend\n"); return; }
    render::TexHandle tex = gpuLayerTex(l);
    if (!tex) { fprintf(stderr, "[editor] adjust: layer texture unavailable\n"); return; }
    render::TexHandle snap = B->createStagingTexture(l->w, l->h);
    if (!snap) { fprintf(stderr, "[editor] adjust: snapshot failed\n"); return; }
    B->copyTexture(snap, tex);
    render::Backend::AdjustParams p = {};
    p.levelsWhite = 255.f; p.levelsGamma = 1.f; p.vignetteSize = 1.f;   // 中性默认
    p.imgW = (float)l->w; p.imgH = (float)l->h;
    fillParams(p);
    B->applyAdjustments(snap, tex, l->w, l->h, p);
    B->destroyTexture(snap);
    l->texDirty = false;   // GPU纹理=权威(调用方置texDirty=true时pixels已同步, 幂等)
    l->markFullChange();   // 保守全图undo增量
    gpuSyncPixelsFromTex(l, 0, 0, l->w, l->h);
    editorCtx().markSceneDirtyFull();
    g_viewer.needsUpdate = true;
}

// 通用滤镜单pass: 层快照→filterMiscPass(6模式, 选区A纹理)→回读落地
static void gpuFilterLayer(Layer* l, int mode, float p0, float p1,
                           const Selection* sel) {
    if (!l || l->w <= 0 || l->h <= 0) return;
    auto* B = render::g_backend;
    if (!B) { fprintf(stderr, "[editor] filter: no GPU backend\n"); return; }
    render::TexHandle tex = gpuLayerTex(l);
    if (!tex) { fprintf(stderr, "[editor] filter: layer texture unavailable\n"); return; }
    render::TexHandle snap = B->createStagingTexture(l->w, l->h);
    if (!snap) { fprintf(stderr, "[editor] filter: snapshot failed\n"); return; }
    B->copyTexture(snap, tex);
    render::TexHandle clipTex = render::INVALID_TEX;
    bool hasSel = sel && sel->hasSelection() && sel->w > 0 &&
                  (int)sel->mask.size() == (size_t)sel->w * sel->h;
    if (hasSel) {
        static thread_local std::vector<uint8_t> rgba;
        rgba.assign((size_t)sel->w * sel->h * 4, 0);
        for (size_t i = 0; i < (size_t)sel->w * sel->h; i++)
            rgba[i * 4 + 3] = sel->mask[i];
        clipTex = B->createTexture(rgba.data(), sel->w, sel->h);
    }
    B->filterMiscPass(tex, snap, clipTex, l->w, l->h, mode, p0, p1);
    B->destroyTexture(snap);
    if (clipTex) B->destroyTexture(clipTex);
    l->texDirty = false;
    l->markFullChange();
    gpuSyncPixelsFromTex(l, 0, 0, l->w, l->h);
    editorCtx().markSceneDirtyFull();
    g_viewer.needsUpdate = true;
}

void adjustBrightnessContrast(Layer* l, float b, float c, const Selection* sel) {
    (void)sel;   // GPU调色pass为全图语义(旧sel混合路径随CPU实现删除; 调用方传null)
    gpuAdjustLayer(l, [&](render::Backend::AdjustParams& p) { p.bcBrightness = b; p.bcContrast = c; });
}
void adjustHSL(Layer* l, float h, float s, float li, const Selection* sel) {
    (void)sel;
    gpuAdjustLayer(l, [&](render::Backend::AdjustParams& p) { p.hslHue = h; p.hslSaturation = s; p.hslLightness = li; });
}
void adjustLevels(Layer* l, int bp, int wp, float gamma, const Selection* sel) {
    (void)sel;
    gpuAdjustLayer(l, [&](render::Backend::AdjustParams& p) {
        p.levelsBlack = (float)bp; p.levelsWhite = (float)wp; p.levelsGamma = gamma;
    });
}
void adjustColorBalance(Layer* l, float temp, float tint, const Selection* sel) {
    (void)sel;
    gpuAdjustLayer(l, [&](render::Backend::AdjustParams& p) { p.cbTemp = temp; p.cbTint = tint; });
}
void adjustHDR(Layer* l, float exposure, float highlight, float shadow, const Selection* sel) {
    (void)sel;
    gpuAdjustLayer(l, [&](render::Backend::AdjustParams& p) {
        p.hdrExposure = exposure; p.hdrHighlight = highlight; p.hdrShadow = shadow;
    });
}
void gaussianBlur(Layer* l, float radius, const Selection* sel) {
    if (radius < 0.5f || !l || l->w <= 0 || l->h <= 0) return;
    (void)sel;
    auto* B = render::g_backend;
    if (!B) { fprintf(stderr, "[editor] gaussianBlur: no GPU backend\n"); return; }
    render::TexHandle tex = gpuLayerTex(l);
    if (!tex) { fprintf(stderr, "[editor] gaussianBlur: layer texture unavailable\n"); return; }
    render::TexHandle snap = B->createStagingTexture(l->w, l->h);
    render::TexHandle tmp = B->createStagingTexture(l->w, l->h);
    if (!snap || !tmp) {
        if (snap) B->destroyTexture(snap);
        if (tmp) B->destroyTexture(tmp);
        fprintf(stderr, "[editor] gaussianBlur: temp textures failed\n");
        return;
    }
    B->copyTexture(snap, tex);
    B->applyBlurPass(snap, tmp, l->w, l->h, radius, 0);   // 水平
    B->applyBlurPass(tmp, tex, l->w, l->h, radius, 1);    // 垂直
    B->destroyTexture(snap);
    B->destroyTexture(tmp);
    l->texDirty = false;
    l->markFullChange();
    gpuSyncPixelsFromTex(l, 0, 0, l->w, l->h);
    editorCtx().markSceneDirtyFull();
    g_viewer.needsUpdate = true;
}
void motionBlur(Layer* l, float radius, float angle, const Selection* sel) {
    if (radius < 0.5f) return;
    gpuFilterLayer(l, 5, radius, angle, sel);   // mode5: 方向采样平均
}
void sharpen(Layer* l, float amt, const Selection* sel) {
    if (amt <= 0.f) return;
    (void)sel;
    gpuAdjustLayer(l, [&](render::Backend::AdjustParams& p) { p.sharpenAmount = amt; });
}
void emboss(Layer* l, const Selection* sel) {
    gpuFilterLayer(l, 3, 0.f, 0.f, sel);   // mode3: 3x3 emboss核+bias128
}
void edgeDetect(Layer* l, const Selection* sel) {
    gpuFilterLayer(l, 4, 0.f, 0.f, sel);   // mode4: Sobel
}
void invertColors(Layer* l, const Selection* sel) {
    gpuFilterLayer(l, 0, 0.f, 0.f, sel);
}
void toGrayscale(Layer* l, const Selection* sel) {
    gpuFilterLayer(l, 1, 0.f, 0.f, sel);
}
void sepia(Layer* l, const Selection* sel) {
    gpuFilterLayer(l, 2, 0.f, 0.f, sel);
}
void addNoise(Layer* l, float amt, const Selection* sel) {
    (void)sel;
    gpuAdjustLayer(l, [&](render::Backend::AdjustParams& p) { p.noiseAmount = amt; });
}
void vignette(Layer* l, float amt, float sz, const Selection* sel) {
    (void)sel;
    gpuAdjustLayer(l, [&](render::Backend::AdjustParams& p) {
        p.vignetteAmount = amt; p.vignetteSize = sz;
    });
}
void filmEffect(Layer* l, float amt, const Selection* sel) {
    if (amt <= 0.f) return;
    (void)sel;
    gpuAdjustLayer(l, [&](render::Backend::AdjustParams& p) { p.filmAmount = amt; });
}
void vintageEffect(Layer* l, float amt, const Selection* sel) {
    if (amt <= 0.f) return;
    (void)sel;
    float seed = (float)(frand::u32() % 100000 + 1);   // 划痕种子(与GPU vintage一致)
    gpuAdjustLayer(l, [&](render::Backend::AdjustParams& p) {
        p.vintageAmount = amt; p.scratchSeed = seed;
    });
}


// ── 多边形填充(CPU光栅化) — RPC编程绘画 ────────────────────────────────
// even-odd扫描线: 每行y取多边形边与扫描线的交点, 排序后成对填充。
// 与选区/通道过滤/blendOver混合语义一致; bbox只记实际混合(alpha>0)的像素。
size_t fillPolygonProg(Layer* l, const std::vector<std::pair<float,float>>& poly,
                       const uint8_t color[4], float opacity,
                       const Selection* sel, int channelMask, float outBBox[4]) {
    if (!l || l->w <= 0 || l->h <= 0 || poly.size() < 3) return 0;
    if (opacity <= 0.f || color[3] == 0) return 0;
    const int w = l->w, h = l->h;
    // 多边形y范围
    float minYf = poly[0].second, maxYf = poly[0].second;
    for (auto& p : poly) {
        minYf = std::min(minYf, p.second);
        maxYf = std::max(maxYf, p.second);
    }
    int y0 = std::max(0, (int)std::floor(minYf));
    int y1 = std::min(h - 1, (int)std::ceil(maxYf));
    if (y0 > y1) return 0;

    uint8_t src[4] = {color[0], color[1], color[2], color[3]};
    size_t written = 0;
    bool bboxValid = false;
    float bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
    std::vector<float> xs;
    xs.reserve(poly.size());
    for (int y = y0; y <= y1; y++) {
        float sy = y + 0.5f;   // 像素中心采样
        xs.clear();
        const size_t n = poly.size();
        for (size_t i = 0; i < n; i++) {
            const auto& a = poly[i];
            const auto& b = poly[(i + 1) % n];
            float ya = a.second, yb = b.second;
            if ((ya <= sy && yb > sy) || (yb <= sy && ya > sy)) {
                float t = (sy - ya) / (yb - ya);
                xs.push_back(a.first + t * (b.first - a.first));
            }
        }
        if (xs.size() < 2) continue;
        std::sort(xs.begin(), xs.end());
        for (size_t i = 0; i + 1 < xs.size(); i += 2) {
            int px0 = std::max(0, (int)std::ceil(xs[i] - 0.5f));
            int px1 = std::min(w - 1, (int)std::floor(xs[i + 1] - 0.5f));
            for (int x = px0; x <= px1; x++) {
                if (sel && !sel->isEmpty) {
                    float st = sel->strengthAt(x, y);
                    if (st <= 0.f) continue;
                    // 选区强度与不透明度相乘
                    uint8_t* dst = l->pixels.data() + ((size_t)y * w + x) * 4;
                    uint8_t s2[4] = {src[0], src[1], src[2],
                                     (uint8_t)(src[3] * st * opacity)};
                    blendOver(dst, s2, 1.f, channelMask);
                } else {
                    uint8_t* dst = l->pixels.data() + ((size_t)y * w + x) * 4;
                    uint8_t s2[4] = {src[0], src[1], src[2], src[3]};
                    blendOver(dst, s2, opacity, channelMask);
                }
                if (!bboxValid) {
                    bx0 = bx1 = (float)x; by0 = by1 = (float)y;
                    bboxValid = true;
                } else {
                    bx0 = std::min(bx0, (float)x); bx1 = std::max(bx1, (float)x);
                    by0 = std::min(by0, (float)y); by1 = std::max(by1, (float)y);
                }
                written++;
            }
        }
    }
    if (outBBox) {
        if (bboxValid) {
            outBBox[0] = bx0; outBBox[1] = by0; outBBox[2] = bx1; outBBox[3] = by1;
        } else {
            outBBox[0] = outBBox[1] = outBBox[2] = outBBox[3] = 0;
        }
    }
    return written;
}

} // namespace editor
