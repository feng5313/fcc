// ============================================================================
// fcc Photo Editor — Painting & Selection Tools
// editor_paint.cpp: 画笔/橡皮擦/填充/渐变/文字/取色 + 选区操作
// ============================================================================
#include "editor_paint.h"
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
#include <cstdio>
#include <cstring>
#include <random>
#include <queue>
#include <unordered_map>

// UTF-8 → UTF-16 转换：由 str_convert.h 提供。
// 注意：必须放在 namespace editor 之外，否则 using 会嵌套出 editor::fcc::。
#include "str_convert.h"

namespace editor {

// 前向声明: GPU辅助定义在文件后部(#2738区), floodFill/drawGradient等
// 纯GPU化函数(editor_paint前部)使用点在定义之前
static render::TexHandle gpuLayerTex(Layer* l);
static void gpuSyncPixelsFromTex(Layer* l, int x0, int y0, int w, int h);

// ============================================================================
// 辅助
// ============================================================================
void getPixel(const Layer* l, int x, int y, uint8_t out[4]) {
    if (x<0||x>=l->w||y<0||y>=l->h) { out[0]=out[1]=out[2]=out[3]=0; return; }
    const uint8_t* p = l->rowPtr(y)+x*4;
    out[0]=p[0]; out[1]=p[1]; out[2]=p[2]; out[3]=p[3];
}

void setPixel(Layer* l, int x, int y, const uint8_t c[4]) {
    if (x<0||x>=l->w||y<0||y>=l->h) return;
    uint8_t* p=l->rowPtr(y)+x*4; p[0]=c[0];p[1]=c[1];p[2]=c[2];p[3]=c[3];
}

void applyToSelection(Layer* l, const Selection* sel,
                      std::function<void(int,int,uint8_t*)> fn) {
    int w=l->w, h=l->h;
    if (!sel||!sel->hasSelection()) {
        for (int y=0;y<h;y++){uint8_t*row=l->rowPtr(y);for(int x=0;x<w;x++)fn(x,y,row+x*4);}
        l->texDirty=true;
        l->markFullChange(); // undo增量: 全图滤镜
        return;
    }
    int sw=std::min(sel->w,w), sh=std::min(sel->h,h);
    for (int y=0;y<sh;y++){
        const uint8_t* sr=sel->mask.data()+(size_t)y*sel->w;
        for (int x=0;x<sw;x++){
            float st=sr[x]/255.f; if (st<0.01f) continue;
            uint8_t* p=l->rowPtr(y)+x*4;
            uint8_t orig[4]={p[0],p[1],p[2],p[3]}; fn(x,y,p);
            for(int c=0;c<4;c++) p[c]=(uint8_t)std::clamp(orig[c]*(1-st)+p[c]*st,0.f,255.f);
        }
    }
    l->texDirty=true;
    l->markFullChange(); // undo增量: 保守全图(选区可能任意形状)
}

static void rgbToHSL(int r,int g,int b,float&h,float&s,float&l){
    float rf=r/255.f,gf=g/255.f,bf=b/255.f,mx=std::max({rf,gf,bf}),mn=std::min({rf,gf,bf});
    l=(mx+mn)*0.5f;
    if(mx==mn){h=s=0;return;}
    float d=mx-mn; s=l>0.5f?d/(2-mx-mn):d/(mx+mn);
    if(mx==rf)h=(gf-bf)/d+(gf<bf?6.f:0.f);
    else if(mx==gf)h=(bf-rf)/d+2.f;
    else h=(rf-gf)/d+4.f;
    h/=6.f;
}
static void hslToRGB(float h,float s,float l,int&r,int&g,int&b){
    if(s==0){r=g=b=(int)(l*255);return;}
    auto h2r=[](float p,float q,float t){if(t<0)t+=1;if(t>1)t-=1;if(t<1.f/6)return p+(q-p)*6*t;if(t<.5f)return q;if(t<2.f/3)return p+(q-p)*(2.f/3-t)*6;return p;};
    float q=l<.5f?l*(1+s):l+s-l*s, p=2*l-q;
    r=(int)std::clamp(h2r(p,q,h+1.f/3)*255,0.f,255.f);
    g=(int)std::clamp(h2r(p,q,h)*255,0.f,255.f);
    b=(int)std::clamp(h2r(p,q,h-1.f/3)*255,0.f,255.f);
}

// ============================================================================
// 画笔形状强度: 精确匹配GPU shader (render_backend_dx11.cpp kBrushPSSrc)
// dx,dy = 像素偏移, dist = sqrt(dx²+dy²), r = radius, innerR = r*hardness
// shape 0=Round, 1=Calligraphy, 2=Airbrush, 3=Flat
// ============================================================================
float brushShapeStrengthCPU(float dx, float dy, float dist, float r, float innerR, float invSoft, int shape){
    auto fade=[&](float m)->float{
        if(m<=innerR)return 1.f;
        if(m>=r)return 0.f;
        float t=(m-innerR)*invSoft;
        return std::max(0.f,1.f-(t*t*(3.f-2.f*t)));
    };
    switch(shape){
        case 1: { // 斜条: 45度旋转矩形, 长轴=r, 短轴=r*0.35
            float c45=0.7071f,s45=0.7071f;
            float lx=-dx*c45+dy*s45, ly=dx*s45+dy*c45;
            // 归一化到r: 长轴方向除r, 短轴方向除(r*0.35)
            float nx=std::abs(lx)/r, ny=std::abs(ly)/(r*0.35f);
            return fade(std::max(nx,ny)*r);
        }
        case 2: { // 喷枪: 高斯density + 随机颗粒, 低alpha累积
            // 边界平滑过渡: r以内正常density, r到2r之间平滑降到0, >2r返回0
            if (dist > r * 2.f) return 0.f;
            extern uint32_t g_airbrushSeed; // 声明在editor_ui.cpp
            float hardness = (r > 0.001f) ? (innerR / r) : 0.5f;
            float sigma = r * 0.4f;
            float nd = dist / sigma;
            float gauss = std::exp(-0.5f * nd * nd);
            float density = gauss * (0.15f + 0.55f * hardness);
            float edgeFade = std::clamp(1.f - (dist - r) / r, 0.f, 1.f);
            density *= edgeFade;
            uint32_t h = (uint32_t)(dx*127.1f + dy*311.7f + g_airbrushSeed * 0.73f) * 2654435761u;
            h = (h ^ (h >> 16)) * 0x85ebca6b;
            float rnd = (h & 0xFFFF) / 65535.f;
            if (rnd > density) return 0.f;
            return 0.12f;
        }
        case 3: { // 粉笔: 均匀颗粒喷洒, 硬度x0.3使效果更柔和
            extern uint32_t g_airbrushSeed;
            if (dist > r) return 0.f;
            float hardness = (r > 0.001f) ? (innerR / r) : 0.5f;
            hardness *= 0.3f; // 粉笔有效硬度
            float density = 0.26f + 0.74f * hardness;
            uint32_t h = (uint32_t)(dx*127.1f + dy*311.7f + g_airbrushSeed * 0.73f) * 2654435761u;
            h = (h ^ (h >> 16)) * 0x85ebca6b;
            float rnd = (h & 0xFFFF) / 65535.f;
            if (rnd > density) return 0.f;
            return 0.12f; // 固定alpha, 重叠累积
        }
        default: return fade(dist); // 圆形
    }
}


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
// 精确解析覆盖多边形光栅化 — 梯形面积闭式积分 + 绕组累积:
// 像素(k,y)的覆盖率 = Σ_edge d·∫clamp(x(τ)-k,0,1)dτ (边段按行裁剪, τ为行内位置)
// clamp线性函数的积分有闭式原像 H(v)=∫_{-∞}^v clamp(z,0,1)dz:
//   v<=0→0, 0<v<1→v²/2, v>=1→v-1/2;  avg=(H(v1)-H(v0))/(v1-v0)∈[0,1]
// 完全位于边左侧的列(前缀区间)经差分carry累加, 越界边自动钳制。
// 数学精确(无采样), 覆盖率误差仅来自最终uint8量化。
static void rasterizePolygonCoverage(Selection& s, int cw, int ch,
                                     const std::vector<float>& pts) {
    if (s.w != cw || s.h != ch) s.reset(cw, ch);
    else s.clear();
    int n = (int)pts.size() / 2;
    if (n >= 3) {
        static thread_local std::vector<float> deltaBuf, partialBuf;
        deltaBuf.assign(cw + 1, 0.f);
        partialBuf.assign(cw + 1, 0.f);
        // clamp(z,0,1)的原函数
        auto hInt = [](float v) -> float {
            if (v <= 0.f) return 0.f;
            if (v >= 1.f) return v - 0.5f;
            return 0.5f * v * v;
        };
        for (int y = 0; y < ch; y++) {
            bool any = false;
            std::fill(deltaBuf.begin(), deltaBuf.end(), 0.f);
            std::fill(partialBuf.begin(), partialBuf.end(), 0.f);
            const float rowTop = (float)y, rowBot = (float)y + 1.f;
            for (int i = 0; i < n; i++) {
                const int j = (i + 1) % n;
                const float py = pts[i * 2 + 1], qy = pts[j * 2 + 1];
                if (py == qy) continue;
                const float d = (qy > py) ? 1.f : -1.f;
                // 边段与该行的交(裁剪), 方向无关地取[segTop,segBot]
                const float segTop = std::max(std::min(py, qy), rowTop);
                const float segBot = std::min(std::max(py, qy), rowBot);
                if (segBot <= segTop) continue;
                const float px = pts[i * 2], qx = pts[j * 2];
                const float invDy = 1.f / (qy - py);
                const float x0 = px + (qx - px) * (segTop - py) * invDy;
                const float x1 = px + (qx - px) * (segBot - py) * invDy;
                const float h = segBot - segTop;
                const float m = std::min(x0, x1), M = std::max(x0, x1);
                const int km = (int)std::floor(m), kM = (int)std::floor(M);
                // 完全在边左侧的列 = [0, km-1] (k+1<=m ⟺ k<=km-1): 差分区间加
                const int dk = std::min(km, cw);
                if (dk >= 1) {
                    deltaBuf[0] += d * h;
                    deltaBuf[dk] -= d * h;
                }
                // 穿越列(含两端分数部分): 精确梯形面积贡献
                const int kLo = std::max(km, 0), kHi = std::min(kM, cw - 1);
                for (int k = kLo; k <= kHi; k++) {
                    const float v0 = x0 - (float)k, v1 = x1 - (float)k;
                    const float dv = v1 - v0;
                    const float avg = (std::abs(dv) < 1e-6f)
                        ? std::clamp((v0 + v1) * 0.5f, 0.f, 1.f)
                        : (hInt(v1) - hInt(v0)) / dv;
                    partialBuf[k] += d * h * avg;
                }
                any = true;
            }
            if (!any) continue;
            uint8_t* row = s.mask.data() + (size_t)y * cw;
            float carry = 0.f;
            for (int k = 0; k < cw; k++) {
                carry += deltaBuf[k];
                const float cov = carry + partialBuf[k];
                row[k] = (uint8_t)std::clamp(cov * 255.f + 0.5f, 0.f, 255.f);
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

// 范围蒙版并集RT: 选中mask/curve图层eraseMask(蒙版纹理A=强度)逐层
// maskUnionPass(MAX)累积进R8画布空间RT(255=生效)。curve层inverted取反
// (与编辑选区重建语义一致)。语义修正: 变换感知完整仿射(见buildMaskSampleMVP)。
render::TexHandle buildRangeMaskRT(EditorContext& ctx) {
    auto* B = render::g_backend;
    if (!B || ctx.canvasW <= 0 || ctx.canvasH <= 0) return render::INVALID_TEX;
    render::TexHandle clipRT = render::INVALID_TEX;
    for (int i : ctx.getSelectedIndices()) {
        if (i < 0 || i >= (int)ctx.layers.size()) continue;
        Layer* l = ctx.layers[i].get();
        if (!l || !(l->isMaskLayer || l->isCurveLayer) || !l->hasEraseMask()) continue;
        if (l->w <= 0 || l->h <= 0) continue;
        if (!l->maskTexHandle || l->maskTexDirty) l->uploadMaskTexture();
        if (!l->maskTexHandle) continue;
        if (clipRT == render::INVALID_TEX) {
            clipRT = B->createMaskTexture(ctx.canvasW, ctx.canvasH);
            if (clipRT == render::INVALID_TEX) return render::INVALID_TEX;
        }
        render::Mat4 mvp;
        buildMaskSampleMVP(mvp, l, ctx.canvasW, ctx.canvasH);
        B->maskUnionPass(clipRT, (render::TexHandle)l->maskTexHandle,
                         l->isCurveLayer && l->inverted, &mvp);
    }
    return clipRT;
}

// 画布空间有效裁剪RT = 选区 ∩ 范围蒙版; R8单通道画布空间(255=生效)。
// 交集 = 1 - max(1-range, 1-sel) 三pass(MAX+取反组合, CPU零逐像素)。
// INVALID_TEX=无限制(全画布); 调用方负责destroyTexture。
render::TexHandle buildCanvasClipRT(EditorContext& ctx) {
    auto* B = render::g_backend;
    if (!B) return render::INVALID_TEX;
    render::TexHandle rangeRT = buildRangeMaskRT(ctx);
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
    float rot = l->rotation * 3.14159265358979f / 180.f;
    float c = std::cos(rot), s = std::sin(rot);
    l2c[0] = sx * c;  l2c[1] = -sy * s;
    l2c[2] = l->offsetX + lcx - lcx * l2c[0] - lcy * l2c[1];
    l2c[3] = sx * s;  l2c[4] = sy * c;
    l2c[5] = l->offsetY + lcy - lcx * l2c[3] - lcy * l2c[4];
    c2l[0] = c / sx;  c2l[1] = s / sx;
    c2l[2] = lcx - (l->offsetX + lcx) * c2l[0] - (l->offsetY + lcy) * c2l[1];
    c2l[3] = -s / sy; c2l[4] = c / sy;
    c2l[5] = lcy - (l->offsetX + lcx) * c2l[3] - (l->offsetY + lcy) * c2l[4];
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

// canvas空间图层MVP(editor.cpp buildLayerCanvasMVP同数学): copy合成GPU管线用
static void buildLayerCanvasMvpLocal(render::Mat4& mvp, Layer* l,
                                     int canvasW, int canvasH) {
    float canvasAnchorX = (l->offsetX + l->w * 0.5f - canvasW * 0.5f);
    float canvasAnchorY = (l->offsetY + l->h * 0.5f - canvasH * 0.5f);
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
    float lrad = l->rotation * 3.14159265358979f / 180.0f;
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
// 调光调色 & 滤镜
// ============================================================================
void adjustBrightnessContrast(Layer* l, float b, float c, const Selection* sel) {
    float bv=b*2.55f, cf=(c+100)/100.f;
    applyToSelection(l,sel,[&](int,int,uint8_t*p){for(int i=0;i<3;i++){float v=(p[i]-128)*cf+128+bv;p[i]=(uint8_t)std::clamp(v,0.f,255.f);}});
}
void adjustHSL(Layer* l, float h, float s, float li, const Selection* sel) {
    float ha=h/360.f,sa=s/100.f,la=li/100.f;
    applyToSelection(l,sel,[&](int,int,uint8_t*p){float hh,ss,ll;rgbToHSL(p[0],p[1],p[2],hh,ss,ll);hh=std::fmod(hh+ha+1.f,1.f);ss=std::clamp(ss+sa,0.f,1.f);ll=std::clamp(ll+la,0.f,1.f);int r,g,b;hslToRGB(hh,ss,ll,r,g,b);p[0]=r;p[1]=g;p[2]=b;});
}
void adjustLevels(Layer* l, int bp, int wp, float gamma, const Selection* sel) {
    float range=wp-bp; if(range<1.f)range=1.f; float ig=1.f/std::max(gamma,0.01f);
    applyToSelection(l,sel,[&](int,int,uint8_t*p){for(int i=0;i<3;i++){float v=(p[i]-bp)/range;v=std::clamp(v,0.f,1.f);v=std::pow(v,ig);p[i]=(uint8_t)std::clamp(v*255.f,0.f,255.f);}});
}
void gaussianBlur(Layer* l, float radius, const Selection* sel) {
    if(radius<0.5f||!l) return;
    int r=(int)std::ceil(radius),w=l->w,h=l->h;
    float sigma=radius/2.f; if(sigma<0.5f)sigma=0.5f;
    float t2s2=2.f*sigma*sigma;
    std::vector<float> k(r*2+1); float sum=0;
    for(int i=-r;i<=r;i++){k[i+r]=std::exp(-(float)(i*i)/t2s2);sum+=k[i+r];}
    float inv=1.f/sum; for(auto&v:k)v*=inv;
    std::vector<float> tmp((size_t)w*h*4);
    for(int y=0;y<h;y++){const uint8_t* sr=l->pixels.data()+(size_t)y*w*4;float*dr=tmp.data()+(size_t)y*w*4;
        for(int x=0;x<w;x++){float a[4]={};for(int kk=-r;kk<=r;kk++){int nx=std::clamp(x+kk,0,w-1);float wt=k[kk+r];const uint8_t*p=sr+nx*4;for(int c=0;c<4;c++)a[c]+=p[c]*wt;}float*o=dr+x*4;for(int c=0;c<4;c++)o[c]=a[c];}}
    bool hasSel=sel&&sel->hasSelection();
    for(int y=0;y<h;y++){uint8_t*dr=l->pixels.data()+(size_t)y*w*4;const uint8_t*selRow=hasSel?sel->mask.data()+(size_t)y*sel->w:nullptr;
        for(int x=0;x<w;x++){float a[4]={};for(int kk=-r;kk<=r;kk++){int ny=std::clamp(y+kk,0,h-1);float wt=k[kk+r];const float*p=tmp.data()+((size_t)ny*w+x)*4;for(int c=0;c<4;c++)a[c]+=p[c]*wt;}
            float st=1.f; if(hasSel&&selRow)st=selRow[x]/255.f; uint8_t*o=dr+x*4;
            for(int c=0;c<4;c++)o[c]=(uint8_t)std::clamp(a[c]*st+o[c]*(1-st),0.f,255.f);}}
    l->texDirty=true;
    l->markFullChange(); // undo增量: 全图模糊
}
void motionBlur(Layer* l, float radius, float angle, const Selection* sel) {
    if(radius<0.5f||!l) return;
    float rad=angle*3.14159265f/180.f,dx=std::cos(rad),dy=std::sin(rad);
    int r=(int)std::ceil(radius),w=l->w,h=l->h;
    std::vector<uint8_t> src=l->pixels; bool hasSel=sel&&sel->hasSelection();
    for(int y=0;y<h;y++){const uint8_t*selRow=hasSel?sel->mask.data()+(size_t)y*sel->w:nullptr;
        for(int x=0;x<w;x++){float a[4]={};int cnt=0;for(int t=-r;t<=r;t++){int nx=(int)(x+dx*t),ny=(int)(y+dy*t);if(nx<0||nx>=w||ny<0||ny>=h)continue;const uint8_t*p=src.data()+((size_t)ny*w+nx)*4;for(int c=0;c<4;c++)a[c]+=p[c];cnt++;}
            float st=1.f;if(hasSel&&selRow)st=selRow[x]/255.f;uint8_t*o=l->pixels.data()+((size_t)y*w+x)*4;
            for(int c=0;c<4;c++){float v=a[c]/std::max(cnt,1);o[c]=(uint8_t)std::clamp(v*st+o[c]*(1-st),0.f,255.f);}}}
    l->texDirty=true;
    l->markFullChange(); // undo增量: 全图模糊
}
static void convolve3x3(Layer* l, const float kern[9], const Selection* sel, bool bias128=false) {
    if (!l) return; int w=l->w,h=l->h; std::vector<uint8_t> src=l->pixels; bool hasSel=sel&&sel->hasSelection();
    for(int y=1;y<h-1;y++){const uint8_t*selRow=hasSel?sel->mask.data()+(size_t)y*sel->w:nullptr;
        for(int x=1;x<w-1;x++){float a[4]={};const float*kp=kern;
            for(int ky=-1;ky<=1;ky++)for(int kx=-1;kx<=1;kx++){const uint8_t*p=src.data()+((size_t)(y+ky)*w+(x+kx))*4;float wt=*kp++;for(int c=0;c<4;c++)a[c]+=p[c]*wt;}
            float st=1.f;if(hasSel&&selRow)st=selRow[x]/255.f;uint8_t*o=l->pixels.data()+((size_t)y*w+x)*4;
            for(int c=0;c<3;c++){float v=bias128?a[c]+128:a[c];o[c]=(uint8_t)std::clamp(v*st+o[c]*(1-st),0.f,255.f);}}}
    l->texDirty=true;
    l->markFullChange(); // undo增量: 全图卷积
}
void sharpen(Layer* l, float amt, const Selection* sel) { if(!l||amt<=0)return; float k[9]={0,-amt,0,-amt,1+4*amt,-amt,0,-amt,0}; convolve3x3(l,k,sel); }
void emboss(Layer* l, const Selection* sel) { float k[9]={-2,-1,0,-1,1,1,0,1,2}; convolve3x3(l,k,sel,true); }
void edgeDetect(Layer* l, const Selection* sel) {
    if(!l) return; int w=l->w,h=l->h; std::vector<uint8_t> src=l->pixels; bool hasSel=sel&&sel->hasSelection();
    for(int y=1;y<h-1;y++){const uint8_t*selRow=hasSel?sel->mask.data()+(size_t)y*sel->w:nullptr;
        for(int x=1;x<w-1;x++){float gx=0,gy=0;for(int c=0;c<3;c++){int sx=0,sy=0;
            sx+=-src[((size_t)(y-1)*w+(x-1))*4+c]+src[((size_t)(y-1)*w+(x+1))*4+c];
            sx+=-2*src[((size_t)y*w+(x-1))*4+c]+2*src[((size_t)y*w+(x+1))*4+c];
            sx+=-src[((size_t)(y+1)*w+(x-1))*4+c]+src[((size_t)(y+1)*w+(x+1))*4+c];
            sy+=-src[((size_t)(y-1)*w+(x-1))*4+c]-2*src[((size_t)(y-1)*w+x)*4+c]-src[((size_t)(y-1)*w+(x+1))*4+c];
            sy+=src[((size_t)(y+1)*w+(x-1))*4+c]+2*src[((size_t)(y+1)*w+x)*4+c]+src[((size_t)(y+1)*w+(x+1))*4+c];
            gx+=std::abs(sx);gy+=std::abs(sy);}
            float mag=std::sqrt(gx*gx+gy*gy)/3.f; float st=1.f;if(hasSel&&selRow)st=selRow[x]/255.f;
            uint8_t*o=l->pixels.data()+((size_t)y*w+x)*4;
            for(int c=0;c<3;c++)o[c]=(uint8_t)std::clamp(mag*st+o[c]*(1-st),0.f,255.f);}}
    l->texDirty=true;
    l->markFullChange(); // undo增量: 全图边缘检测
}
void invertColors(Layer* l, const Selection* sel) { applyToSelection(l,sel,[](int,int,uint8_t*p){p[0]=255-p[0];p[1]=255-p[1];p[2]=255-p[2];}); }
void toGrayscale(Layer* l, const Selection* sel) { applyToSelection(l,sel,[](int,int,uint8_t*p){uint8_t g=(uint8_t)(0.299f*p[0]+0.587f*p[1]+0.114f*p[2]);p[0]=p[1]=p[2]=g;}); }
void sepia(Layer* l, const Selection* sel) { applyToSelection(l,sel,[](int,int,uint8_t*p){float r=p[0],g=p[1],b=p[2];p[0]=(uint8_t)std::clamp(0.393f*r+0.769f*g+0.189f*b,0.f,255.f);p[1]=(uint8_t)std::clamp(0.349f*r+0.686f*g+0.168f*b,0.f,255.f);p[2]=(uint8_t)std::clamp(0.272f*r+0.534f*g+0.131f*b,0.f,255.f);}); }
// 胶片噪点: 基于亮度增强暗部噪点, 高斯分布近似, RGB独立通道
void addNoise(Layer* l, float amt, const Selection* sel) {
    thread_local std::mt19937 rng(42);
    std::normal_distribution<float> dist(0.f, 1.f);
    applyToSelection(l,sel,[&](int,int,uint8_t*p){
        float lum=(0.299f*p[0]+0.587f*p[1]+0.114f*p[2])/255.f;
        float darkBoost=1.f+(1.f-lum)*0.8f;
        float strength=amt*darkBoost*0.15f*255.f;
        for(int c=0;c<3;c++) p[c]=(uint8_t)std::clamp((int)p[c]+(int)(dist(rng)*strength),0,255);
    });
}
void adjustColorBalance(Layer* l, float temp, float tint, const Selection* sel) { applyToSelection(l,sel,[temp,tint](int,int,uint8_t*p){p[0]=(uint8_t)std::clamp(p[0]+temp,0.f,255.f);p[2]=(uint8_t)std::clamp(p[2]-temp,0.f,255.f);p[1]=(uint8_t)std::clamp(p[1]+tint,0.f,255.f);}); }
// HDR调节: 曝光(exposure, -2~+2档), 高光恢复(highlight, 0~100), 阴影恢复(shadow, 0~100)
// 线性曝光: pixel *= 2^exposure
// 高光恢复: 对高亮度区域降低亮度 (保护高光不溢出)
// 阴影恢复: 对低亮度区域提升亮度 (提亮暗部细节)
void adjustHDR(Layer* l, float exposure, float highlight, float shadow, const Selection* sel) {
    float expMul = std::pow(2.f, exposure);
    float hlAmt = highlight / 100.f;
    float shAmt = shadow / 100.f;
    applyToSelection(l, sel, [=](int, int, uint8_t* p) {
        for (int c = 0; c < 3; c++) {
            // 线性空间近似: 曝光
            float v = p[c] * expMul;
            // 高光恢复: 亮度>128时逐渐压缩
            if (hlAmt > 0.f) {
                float lum = v / 255.f;
                if (lum > 0.5f) {
                    float hlFactor = 1.f - hlAmt * (lum - 0.5f) * 1.5f;
                    v *= std::clamp(hlFactor, 0.3f, 1.f);
                }
            }
            // 阴影恢复: 亮度<128时逐渐提亮
            if (shAmt > 0.f) {
                float lum = v / 255.f;
                if (lum < 0.5f) {
                    float shFactor = 1.f + shAmt * (0.5f - lum) * 1.5f;
                    v *= std::clamp(shFactor, 1.f, 3.f);
                }
            }
            p[c] = (uint8_t)std::clamp(v, 0.f, 255.f);
        }
    });
}
void vignette(Layer* l, float amt, float sz, const Selection* sel) {
    if(!l)return;int w=l->w,h=l->h;float cx=w*0.5f,cy=h*0.5f,md=std::sqrt(cx*cx+cy*cy);
    // sz=0时无暗角, sz越大暗角越深/范围越大 (与GPU shader一致)
    float edge0=std::max(0.001f,1.f-sz);
    auto smoothstep=[](float e0,float e1,float x){float t=std::clamp((x-e0)/(e1-e0),0.f,1.f);return t*t*(3.f-2.f*t);};
    applyToSelection(l,sel,[&](int x,int y,uint8_t*p){float dx=x-cx,dy=y-cy,d=std::sqrt(dx*dx+dy*dy)/md;float v=1.f-smoothstep(edge0,1.f,d)*amt;for(int c=0;c<3;c++)p[c]=(uint8_t)(p[c]*v);});
}

// ── 风格化滤镜: 胶片/复古 (公式与GPU adjust_ps.hlsl一致) ──────────────
// 胶片效果 (彩色负片Portra风格): 通道串扰矩阵(乳剂渗透签名)+特征密度曲线
// (趾部上浮/肩部滚降/S对比)+分离色调(青蓝阴影/琥珀高光)+卤化晕光
// (不加噪点/不降饱和度/不带暗角 — 由对应滑杆实现)
void filmEffect(Layer* l, float amt, const Selection* sel) {
    if(!l||amt<=0)return;
    int w=l->w,h=l->h;
    // Halation源: 亮部提取(阈值0.60, 与GPU同) — 13点黄金角螺旋晕光累积
    std::vector<float> bright((size_t)w*h*3), halo((size_t)w*h*3,0.f);
    const uint8_t* px=l->pixels.data();
    for(size_t i=0;i<(size_t)w*h;i++){
        float r=px[i*4]/255.f,g=px[i*4+1]/255.f,b=px[i*4+2]/255.f;
        float lum=0.299f*r+0.587f*g+0.114f*b;
        float bp=std::clamp((lum-0.60f)/0.40f,0.f,1.f); bp*=bp;
        bright[i*3]=r*bp; bright[i*3+1]=g*bp; bright[i*3+2]=b*bp;
    }
    const float GA=2.39996323f;
    int Rpx=std::max(4,(int)(std::min(w,h)*0.03f));
    for(int i=0;i<13;i++){
        float fi=(float)i;
        float rn=std::sqrt((fi+0.5f)/13.f);
        int rr=std::max(1,(int)(rn*Rpx));
        float ang=GA*fi;
        int ox=(int)(std::cos(ang)*rr), oy=(int)(std::sin(ang)*rr);
        float wgt=1.0f-0.6f*rn;
        for(int y=0;y<h;y++){
            int sy=std::clamp(y+oy,0,h-1);
            const float* sr=&bright[(size_t)sy*w*3];
            float* dr=&halo[(size_t)y*w*3];
            for(int x=0;x<w;x++){
                int sx=std::clamp(x+ox,0,w-1);
                dr[x*3]+=sr[sx*3]*wgt; dr[x*3+1]+=sr[sx*3+1]*wgt; dr[x*3+2]+=sr[sx*3+2]*wgt;
            }
        }
    }
    const float hn=4.0f/13.f;
    auto sstep=[](float v){v=std::clamp(v,0.f,1.f);return v*v*(3.f-2.f*v);};
    applyToSelection(l,sel,[&](int x,int y,uint8_t*p){
        float r=p[0]/255.f,g=p[1]/255.f,b=p[2]/255.f;
        // 1. 通道串扰矩阵: 乳剂层对R/G/B相互渗透(行和=1白平衡中性) — 胶片色彩签名
        float xr= 0.96f*r+0.10f*g-0.06f*b;
        float xg= 0.02f*r+0.95f*g+0.03f*b;
        float xb= 0.02f*r+0.09f*g+0.89f*b;
        r+= (std::clamp(xr,0.f,1.f)-r)*amt;
        g+= (std::clamp(xg,0.f,1.f)-g)*amt;
        b+= (std::clamp(xb,0.f,1.f)-b)*amt;
        // 2. 特征密度曲线: 中间调S对比+趾部上浮(褪色负片底)+肩部软滚降(高光不过曝)
        auto curve=[&](float v){
            float s=v*v*(3.f-2.f*v);
            v+= (s-v)*(0.5f*amt);
            float toe=sstep((v-0.30f)/-0.30f);
            v+= ((0.05f+0.95f*v)-v)*(toe*0.85f*amt);
            float sh=sstep((v-0.62f)/0.38f);
            v+= ((0.42f+0.54f*v)-v)*(sh*0.8f*amt);
            return v;};
        r=curve(r); g=curve(g); b=curve(b);
        // 3. 分离色调: 阴影偏青蓝/高光偏琥珀
        float lum=0.299f*r+0.587f*g+0.114f*b;
        float shW=sstep((lum-0.55f)/-0.55f), hlW=sstep((lum-0.45f)/0.55f);
        r+=0.10f*hlW*amt; g+=(0.03f*shW+0.045f*hlW)*amt; b+=(0.07f*shW-0.02f*hlW)*amt;
        // 4. Halation卤化晕光: 亮部红橙渗光 (胶片最显著光学签名)
        const float* hp=&halo[((size_t)y*w+x)*3];
        r+=hp[0]*hn*amt*0.55f; g+=hp[1]*hn*amt*0.55f*0.42f; b+=hp[2]*hn*amt*0.55f*0.22f;
        p[0]=(uint8_t)std::clamp(r*255.f,0.f,255.f);
        p[1]=(uint8_t)std::clamp(g*255.f,0.f,255.f);
        p[2]=(uint8_t)std::clamp(b*255.f,0.f,255.f);
    });
}
// 复古效果 (老照片/交叉冲洗): 交叉冲洗曲线(蓝压碎/红绿中间调提升)+暗部黄变
// (相纸老化)+sepia泛黄加强+褪色 (不加噪点/降饱和/暗角/暖调 — 由对应滑杆实现)
void vintageEffect(Layer* l, float amt, const Selection* sel) {
    if(!l||amt<=0)return;
    applyToSelection(l,sel,[amt](int,int,uint8_t*p){
        float r=p[0]/255.f,g=p[1]/255.f,b=p[2]/255.f;
        // 1. 交叉冲洗(per-channel特征曲线): 红绿中间调提升, 蓝通道压碎带黄偏
        float mr=r*(1.f-r)*4.f, mg=g*(1.f-g)*4.f, mb=b*(1.f-b)*4.f;
        r+=(0.06f+0.05f*mr)*amt;
        g+=(0.03f+0.04f*mg)*amt;
        b+=(-0.10f*mb-0.06f*(1.f-mb)*b)*amt;
        r=std::clamp(r,0.f,2.f); g=std::clamp(g,0.f,2.f); b=std::clamp(b,0.f,2.f);
        // 2. 暗部黄变: 老相纸乳剂老化发黄 (越黑越黄)
        float rr=std::clamp(r,0.f,1.f),gg=std::clamp(g,0.f,1.f),bb=std::clamp(b,0.f,1.f);
        float lum=0.299f*rr+0.587f*gg+0.114f*bb;
        float blackW=1.f-lum;
        r+=0.09f*blackW*blackW*amt; g+=0.07f*blackW*blackW*amt; b+=0.03f*blackW*blackW*amt;
        // 3. sepia矩阵泛黄加强
        float sr=0.393f*r+0.769f*g+0.189f*b;
        float sg=0.349f*r+0.686f*g+0.168f*b;
        float sb=0.272f*r+0.534f*g+0.131f*b;
        float k=0.65f*amt;
        r+= (std::clamp(sr,0.f,1.f)-r)*k;
        g+= (std::clamp(sg,0.f,1.f)-g)*k;
        b+= (std::clamp(sb,0.f,1.f)-b)*k;
        // 4. 褪色: 黑位大幅上浮+白场下压 (老照片签名特征)
        float comp=1.f-0.28f*amt, lift=0.10f*amt;
        r=r*comp+lift; g=g*comp+lift; b=b*comp+lift;
        p[0]=(uint8_t)std::clamp(r*255.f,0.f,255.f);
        p[1]=(uint8_t)std::clamp(g*255.f,0.f,255.f);
        p[2]=(uint8_t)std::clamp(b*255.f,0.f,255.f);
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
