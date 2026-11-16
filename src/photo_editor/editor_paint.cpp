// ============================================================================
// fcc Photo Editor — Painting & Selection Tools
// editor_paint.cpp: 画笔/橡皮擦/填充/渐变/文字/取色 + 选区操作
// ============================================================================
#include "editor_paint.h"
#include "editor_history.h"
#include "editor_ui.h"     // bakeAdjustForEdit (需求#2734-6)
#include "../i18n.h"
#include "../curve.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <random>
#include <queue>

// UTF-8 → UTF-16 转换：由 str_convert.h 提供。
// 注意：必须放在 namespace editor 之外，否则 using 会嵌套出 editor::fcc::。
#include "str_convert.h"

namespace editor {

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
// 填充 — scanline flood fill
// ============================================================================
void floodFill(Layer* l, int sx, int sy, const uint8_t fill[4],
               float tol, bool contig, const Selection* sel,
               int channelMask) {
    if (!l||sx<0||sx>=l->w||sy<0||sy>=l->h) return;
    uint8_t seed[4]; getPixel(l,sx,sy,seed);
    int w=l->w,h=l->h,tol2=(int)(tol*tol*4);
    bool hasSel=sel&&sel->hasSelection();
    // 实际填充包围盒统计(undo增量用)
    int bMinX=INT_MAX,bMinY=INT_MAX,bMaxX=INT_MIN,bMaxY=INT_MIN;
    auto markBBox=[&](int x,int y){
        bMinX=std::min(bMinX,x); bMinY=std::min(bMinY,y);
        bMaxX=std::max(bMaxX,x); bMaxY=std::max(bMaxY,y);
    };
    auto match=[&](int x,int y){uint8_t p[4];getPixel(l,x,y,p);int dr=p[0]-seed[0],dg=p[1]-seed[1],db=p[2]-seed[2],da=p[3]-seed[3];return(dr*dr+dg*dg+db*db+da*da)<=tol2;};
    auto doFill=[&](int x,int y){
        float st=1.f; if(hasSel){st=sel->strengthAt(x,y);if(st<0.01f)return;}
        blendOver(l->rowPtr(y)+x*4, fill, st, channelMask);
        markBBox(x,y);
    };
    if (contig) {
        std::vector<uint8_t> vis((size_t)w*h,0);
        std::vector<int> stk; stk.reserve(h); stk.push_back(sy);
        while(!stk.empty()){
            int y=stk.back(); stk.pop_back();
            int lx=0;
            while(lx<w&&!vis[(size_t)y*w+lx]&&match(lx,y)) lx++;
            // 找到第一个匹配且未访问
            bool found=false;
            for(int x=0;x<w;x++){if(!vis[(size_t)y*w+x]&&match(x,y)){lx=x;found=true;break;}}
            if(!found) continue;
            while(lx>0&&!vis[(size_t)y*w+lx-1]&&match(lx-1,y)) lx--;
            int rx=lx;
            while(rx<w-1&&!vis[(size_t)y*w+rx+1]&&match(rx+1,y)) rx++;
            for(int x=lx;x<=rx;x++){vis[(size_t)y*w+x]=1;doFill(x,y);}
            for(int dy=-1;dy<=1;dy+=2){int ny=y+dy;if(ny<0||ny>=h)continue;for(int x=lx;x<=rx;x++){if(!vis[(size_t)ny*w+x]&&match(x,ny)){stk.push_back(ny);break;}}}
        }
    } else {
        for(int y=0;y<h;y++)for(int x=0;x<w;x++)if(match(x,y))doFill(x,y);
    }
    if(bMinX<=bMaxX) l->markChangeRect(bMinX,bMinY,bMaxX,bMaxY); // 实际填充区域
    l->texDirty=true;
}

// ============================================================================
// 渐变
// ============================================================================
void drawGradient(Layer* l, float x0,float y0,float x1,float y1,
                  const uint8_t c1[4],const uint8_t c2[4],int type,const Selection* sel,
                  int channelMask) {
    if (!l) return;
    float dx=x1-x0,dy=y1-y0,len=std::sqrt(dx*dx+dy*dy);
    if (len<0.001f) return;
    float nx=dx/len,ny=dy/len,inv=1.f/len,twoPi=6.28318530718f;
    bool hasSel=sel&&sel->hasSelection();
    for(int y=0;y<l->h;y++){
        uint8_t* row=l->rowPtr(y);
        const uint8_t* selRow=hasSel?sel->mask.data()+(size_t)y*sel->w:nullptr;
        for(int x=0;x<l->w;x++){
            float t;
            if(type==0)t=((x-x0)*nx+(y-y0)*ny)*inv;
            else if(type==1){float ddx=x-x0,ddy=y-y0;t=std::sqrt(ddx*ddx+ddy*ddy)*inv;}
            else{float a=std::atan2((float)(y-y0),(float)(x-x0)),ba=std::atan2(dy,dx);t=std::fmod((a-ba)/twoPi+1.f,1.f);}
            t=std::clamp(t,0.f,1.f);
            uint8_t col[4]; for(int c=0;c<4;c++)col[c]=(uint8_t)(c1[c]*(1-t)+c2[c]*t);
            float st=1.f; if(hasSel&&selRow){st=selRow[x]/255.f;if(st<0.01f)continue;}
            blendOver(row+x*4,col,st,channelMask);
        }
    }
    l->markFullChange(); // 渐变: 保守全图
    l->texDirty=true;
}

// ============================================================================
// 文字 — Win32 GDI (高质量抗锯齿, 支持中文+自定义字体)
// ============================================================================
// UTF-8 → UTF-16 转换：fcc::utf8ToWide（文件头部已引入 str_convert.h）

void renderTextToLayer(Layer* l, float x, float y, const std::string& text,
                       float fontSize, const std::string& fontFamily,
                       const uint8_t color[4], const Selection* sel,
                       int channelMask) {
    if (!l||text.empty()) return;
#ifdef _WIN32
    HDC hdc=GetDC(nullptr);
    HDC memDC=CreateCompatibleDC(hdc);
    ReleaseDC(nullptr,hdc);
    if(!memDC) return;
    std::wstring wfont=fontFamily.empty()?L"Microsoft YaHei UI":fcc::utf8ToWide(fontFamily);
    HFONT hFont=CreateFontW(-(int)fontSize,0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,
        DEFAULT_CHARSET,OUT_OUTLINE_PRECIS,CLIP_DEFAULT_PRECIS,CLEARTYPE_QUALITY,VARIABLE_PITCH,wfont.c_str());
    if(!hFont){DeleteDC(memDC);return;}
    HGDIOBJ oldFont=SelectObject(memDC,hFont);
    std::wstring wtext=fcc::utf8ToWide(text);
    RECT rcm={0,0,0,0};
    DrawTextW(memDC,wtext.c_str(),-1,&rcm,DT_CALCRECT|DT_NOPREFIX);
    int tw=rcm.right,th=rcm.bottom;
    if(tw<=0||th<=0){SelectObject(memDC,oldFont);DeleteObject(hFont);DeleteDC(memDC);return;}
    BITMAPINFO bmi={}; bmi.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth=tw; bmi.bmiHeader.biHeight=-th;
    bmi.bmiHeader.biPlanes=1; bmi.bmiHeader.biBitCount=32;
    bmi.bmiHeader.biCompression=BI_RGB;
    uint8_t* dib=nullptr;
    HBITMAP hBmp=CreateDIBSection(memDC,&bmi,DIB_RGB_COLORS,(void**)&dib,nullptr,0);
    if(!hBmp||!dib){SelectObject(memDC,oldFont);DeleteObject(hFont);DeleteDC(memDC);return;}
    HGDIOBJ oldBmp=SelectObject(memDC,hBmp);
    std::memset(dib,0,(size_t)tw*th*4);
    // 用白色渲染文字 → DIB的RGB就是alpha掩码 (背景黑=0, 字白=255)
    // 然后用color着色, 大小由亮度决定
    SetTextColor(memDC,RGB(255,255,255));
    SetBkMode(memDC,TRANSPARENT);
    RECT rcd={0,0,tw,th}; DrawTextW(memDC,wtext.c_str(),-1,&rcd,DT_NOPREFIX);
    int dstX=(int)x,dstY=(int)y;
    bool hasSel=sel&&sel->hasSelection();
    for(int py=0;py<th;py++){
        int ly=dstY+py; if(ly<0||ly>=l->h) continue;
        uint8_t* lr=l->rowPtr(ly);
        const uint8_t* selRow=hasSel&&ly<sel->h?sel->mask.data()+(size_t)ly*sel->w:nullptr;
        for(int px=0;px<tw;px++){
            int lx=dstX+px; if(lx<0||lx>=l->w) continue;
            const uint8_t* src=dib+((size_t)py*tw+px)*4;
            // DIB是白色文字在黑色透明背景上 → 用任意通道作为alpha掩码
            int mask=src[2]; // BGRA中R通道 = 白色文字强度
            if(mask<2) continue;
            float a=(mask/255.f)*(color[3]/255.f);
            if(hasSel&&selRow&&lx<sel->w) a*=selRow[lx]/255.f;
            if(a<0.004f) continue;
            blendOver(lr+lx*4,color,a,channelMask);
        }
    }
    SelectObject(memDC,oldBmp); SelectObject(memDC,oldFont);
    DeleteObject(hBmp); DeleteObject(hFont); DeleteDC(memDC);
#else
    // 非Win32: 简化矩形占位
    int tw=(int)(text.size()*fontSize*0.6f), th=(int)fontSize;
    for(int py=0;py<th;py++)for(int px=0;px<tw;px++){
        int lx=(int)x+px,ly=(int)y+py;
        if(lx<0||lx>=l->w||ly<0||ly>=l->h) continue;
        blendOver(l->rowPtr(ly)+lx*4,color,1.f,channelMask);
    }
    int dstX=(int)x,dstY=(int)y;
#endif
    // 文字: 局部区域(dstX,dstY)~(dstX+tw,dstY+th), clamp由markChangeRect处理
    l->markChangeRect(dstX, dstY, dstX+tw-1, dstY+th-1);
    l->texDirty=true;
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

// 画布空间有效裁剪 = 选区 ∩ 范围蒙版(选中线框/蒙版图层并集); 空=无限制(全画布)
void buildCanvasClip(EditorContext& ctx, std::vector<uint8_t>& clip) {
    clip.clear();
    std::vector<uint8_t> range;
    bool hasRange = ctx.computeRangeMask(range);
    bool hasSel = ctx.selection.hasSelection() &&
                  ctx.selection.w == ctx.canvasW && ctx.selection.h == ctx.canvasH;
    if (!hasRange && !hasSel) return;
    int n = ctx.canvasW * ctx.canvasH;
    clip.assign((size_t)n, 255);
    for (int i = 0; i < n; i++) {
        int v = 255;
        if (hasRange) v = std::min(v, (int)range[i]);
        if (hasSel) v = std::min(v, (int)ctx.selection.mask[i]);
        clip[i] = (uint8_t)v;
    }
}

// 清除图层在画布裁剪范围内的像素(straight RGB和A同乘(1-强度), 变换感知)
// 与eraseMask合成语义一致(erase擦除RGB和A); clip空=清空整层
void clearLayerPixelsInCanvasClip(Layer* l, const std::vector<uint8_t>& clip,
                                  int canvasW, int canvasH) {
    if (!l || l->w <= 0 || l->h <= 0 ||
        l->pixels.size() != (size_t)l->w * l->h * 4) return;
    if (clip.empty()) {   // 无限制: 清空整层
        std::memset(l->pixels.data(), 0, l->pixels.size());
        l->markFullChange(); l->texDirty = true;
        return;
    }
    for (int y = 0; y < l->h; y++) {
        for (int x = 0; x < l->w; x++) {
            float cx, cy;
            layerLocalToCanvas(l, (float)x, (float)y, cx, cy);
            if (cx < 0 || cx >= canvasW || cy < 0 || cy >= canvasH) continue;
            int v = clip[(int)cy * canvasW + (int)cx];
            if (v <= 0) continue;
            float f = 1.f - v / 255.f;
            uint8_t* p = l->rowPtr(y) + x * 4;
            p[0] = (uint8_t)(p[0] * f); p[1] = (uint8_t)(p[1] * f);
            p[2] = (uint8_t)(p[2] * f); p[3] = (uint8_t)(p[3] * f);
        }
    }
    l->markFullChange();   // 保守: 变换映射区域复杂, undo走全量
    l->texDirty = true;
}

// 复制: 选中的所有像素图层在作用范围内的合并内容 (需求#2734-9)
// 合并=compositeLayers(含变换/eraseMask烘焙/blendMode/opacity, 截图语义)
// 作用范围=选区∩范围蒙版; straight alpha输出(含透明通道)
bool copySelection(EditorContext& ctx, ClipboardData& out) {
    auto targets = ctx.collectSelectedPixelLayers();
    if (targets.empty() || ctx.canvasW <= 0 || ctx.canvasH <= 0) return false;
    static thread_local std::vector<uint8_t> comp;
    comp.assign((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
    compositeLayers(ctx.layers, ctx.canvasW, ctx.canvasH, comp.data(), &targets);
    std::vector<uint8_t> clip;
    buildCanvasClip(ctx, clip);
    // 提取clip内非零内容bbox
    int W = ctx.canvasW, H = ctx.canvasH;
    int minX = W, minY = H, maxX = -1, maxY = -1;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            size_t i = (size_t)y * W + x;
            if (comp[i*4+3] == 0) continue;
            if (!clip.empty() && clip[i] == 0) continue;
            if (x < minX) minX = x; if (x > maxX) maxX = x;
            if (y < minY) minY = y; if (y > maxY) maxY = y;
        }
    if (maxX < minX || maxY < minY) return false;   // 空内容
    int w = maxX - minX + 1, h = maxY - minY + 1;
    out.w = w; out.h = h; out.offsetX = minX; out.offsetY = minY;
    out.pixels.assign((size_t)w * h * 4, 0);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t si = (size_t)(minY + y) * W + (minX + x);
            float st = clip.empty() ? 1.f : clip[si] / 255.f;
            if (st < 0.01f) continue;
            const uint8_t* src = comp.data() + si * 4;
            float aOut = (src[3] / 255.f) * st;
            if (aOut <= 0.003f) continue;
            uint8_t* dst = out.pixels.data() + ((size_t)y * w + x) * 4;
            dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2];
            dst[3] = (uint8_t)std::clamp(aOut * 255.f + 0.5f, 0.f, 255.f);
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
    std::vector<uint8_t> clip;
    buildCanvasClip(ctx, clip);
    for (Layer* l : targets)
        clearLayerPixelsInCanvasClip(l, clip, ctx.canvasW, ctx.canvasH);
    ctx.markDirty();
    pushHistorySnapshot();
    return true;
}

// 粘贴: 剪贴板内容直接合成到选中且未锁定的所有像素图层 (需求#2734-10)
// 位置=剪贴板复制时画布位置(offsetX/Y), 作用范围=选区∩范围蒙版
void pasteSelection(EditorContext& ctx, const ClipboardData& clip) {
    if (clip.w <= 0 || clip.h <= 0 ||
        clip.pixels.size() != (size_t)clip.w * clip.h * 4) return;
    auto targets = ctx.collectPaintTargets();
    if (targets.empty()) return;
    editorFlushPendingStrokeReadbacks();
    for (Layer* l : targets) bakeAdjustForEdit(l);   // 调色层先烘焙 (需求#2734-6)
    std::vector<uint8_t> cl;
    buildCanvasClip(ctx, cl);
    int cmask = ctx.channelMask();
    for (Layer* l : targets) {
        if (l->w <= 0 || l->h <= 0) continue;
        for (int y = 0; y < l->h; y++) {
            for (int x = 0; x < l->w; x++) {
                float cx, cy;
                layerLocalToCanvas(l, (float)x, (float)y, cx, cy);
                int bx = (int)cx - clip.offsetX, by = (int)cy - clip.offsetY;
                if (bx < 0 || bx >= clip.w || by < 0 || by >= clip.h) continue;
                const uint8_t* s = clip.pixels.data() + ((size_t)by * clip.w + bx) * 4;
                if (!s[3]) continue;
                uint8_t s2[4] = {s[0], s[1], s[2], s[3]};
                if (!cl.empty()) {   // 作用范围内强度调制alpha
                    int v = cl[(int)cy * ctx.canvasW + (int)cx];
                    if (v <= 0) continue;
                    s2[3] = (uint8_t)(s2[3] * (v / 255.f));
                    if (!s2[3]) continue;
                }
                blendOver(l->rowPtr(y) + x * 4, s2, 1.f, cmask);
            }
        }
        l->markFullChange();   // 保守: 变换映射区域复杂, undo走全量
        l->texDirty = true;
    }
    ctx.markDirty();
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

// ============================================================================
// (#2735 需求4) 线框编辑同步变换像素内容 — MLS相似变形(Schaefer 2006)
// 锚点对(会话起始→当前)为控制点: 全锚点按同一相似变换移动(线框移动/旋转/
// 缩放)时精确复原该变换; 个别锚点移动(拖控制点)时钉住其余锚点, 拖点附近
// 局部缩放。每帧从会话起始像素快照整帧重算(旧区域羽化裁切+新区域羽化贴入),
// 无逐帧累积重采样误差。锚点数变化=拓扑变化, 由调用方重启会话基线。
// ============================================================================
namespace {

// 最小二乘拟合相似变换 S→D: p' = cD + k·R(a)·(p−cS); 返回最大残差(画布px)
struct WarpSim {
    float cSx = 0, cSy = 0, cDx = 0, cDy = 0;
    float k = 1, cosA = 1, sinA = 0;
    bool valid = false;
};
float warpFitSimilarity(const std::vector<ImVec2>& S, const std::vector<ImVec2>& D,
                        WarpSim& out) {
    const int n = (int)S.size();
    ImVec2 cS(0, 0), cD(0, 0);
    for (int i = 0; i < n; i++) {
        cS.x += S[i].x; cS.y += S[i].y;
        cD.x += D[i].x; cD.y += D[i].y;
    }
    float invN = 1.f / n;
    cS.x *= invN; cS.y *= invN; cD.x *= invN; cD.y *= invN;
    // 复数式Procrustes: z=Σ(S−cS)·conj(D−cD); k=|z|/Σ|S−cS|²; a=arg(z)
    float zr = 0, zi = 0, ss = 0;
    for (int i = 0; i < n; i++) {
        float sx = S[i].x - cS.x, sy = S[i].y - cS.y;
        float dx = D[i].x - cD.x, dy = D[i].y - cD.y;
        zr += sx * dx + sy * dy;
        zi += sy * dx - sx * dy;
        ss += sx * sx + sy * sy;
    }
    if (ss < 1e-6f) return 1e9f;
    float k = std::sqrt(zr * zr + zi * zi) / ss;
    // u·conj(v)=k·e^{-ia}·|u|² → arg为−a, 取反得实际旋转角
    float a = std::atan2(-zi, zr);
    out.cSx = cS.x; out.cSy = cS.y; out.cDx = cD.x; out.cDy = cD.y;
    out.k = k;
    out.cosA = std::cos(a); out.sinA = std::sin(a);
    out.valid = k > 1e-3f && k < 1e3f;
    if (!out.valid) return 1e9f;
    float worst = 0;
    for (int i = 0; i < n; i++) {
        float sx = S[i].x - cS.x, sy = S[i].y - cS.y;
        float px = cD.x + k * (out.cosA * sx - out.sinA * sy);
        float py = cD.y + k * (out.sinA * sx + out.cosA * sy);
        worst = std::max(worst, std::max(std::abs(px - D[i].x), std::abs(py - D[i].y)));
    }
    return worst;
}

// MLS相似变形: 控制点映射P→Q, 求q的变形像(权重1/(|q−P_i|²+eps2)); 退化=恒等
// 逆映射用法: 传(P=new, Q=old)得目标→源近似逆(全局相似情形下精确)
ImVec2 warpMlsSim(const std::vector<ImVec2>& P, const std::vector<ImVec2>& Q,
                  const ImVec2& q, float eps2) {
    const int n = (int)P.size();
    float W = 0, mux = 0, muy = 0, mqx = 0, mqy = 0;
    for (int i = 0; i < n; i++) {
        float dx = q.x - P[i].x, dy = q.y - P[i].y;
        float w = 1.f / (dx * dx + dy * dy + eps2);
        W += w;
        mux += w * P[i].x; muy += w * P[i].y;
        mqx += w * Q[i].x; mqy += w * Q[i].y;
    }
    if (W < 1e-12f) return q;
    float iW = 1.f / W;
    mux *= iW; muy *= iW; mqx *= iW; mqy *= iW;
    // num=Σw·(Q−μ̂)⊗conj(P−μ), den=Σw·|P−μ|²(实); f(q)=μ̂+(num/den)⊗(q−μ)
    float nr = 0, ni = 0, den = 0;
    for (int i = 0; i < n; i++) {
        float dx = q.x - P[i].x, dy = q.y - P[i].y;
        float w = 1.f / (dx * dx + dy * dy + eps2);
        float px = P[i].x - mux, py = P[i].y - muy;
        float qx = Q[i].x - mqx, qy = Q[i].y - mqy;
        nr += w * (qx * px + qy * py);
        ni += w * (qy * px - qx * py);
        den += w * (px * px + py * py);
    }
    if (den < 1e-9f) return q;
    float kr = nr / den, ki = ni / den;
    float vx = q.x - mux, vy = q.y - muy;
    return ImVec2(mqx + kr * vx - ki * vy, mqy + ki * vx + kr * vy);
}

// straight RGBA双线性采样(逐tap预乘), 越界tap计透明; 输出预乘色+alpha
void warpSampleBilinear(const std::vector<uint8_t>& px, int w, int h,
                        float x, float y, float& r, float& g, float& b, float& a) {
    x -= 0.5f; y -= 0.5f; // 像素中心(x+0.5)对齐采样坐标
    int x0 = (int)std::floor(x), y0 = (int)std::floor(y);
    float fx = x - x0, fy = y - y0;
    r = g = b = a = 0.f;
    for (int ty = 0; ty <= 1; ty++) {
        int sy = y0 + ty;
        if (sy < 0 || sy >= h) continue;
        float wy = ty ? fy : 1.f - fy;
        for (int tx = 0; tx <= 1; tx++) {
            int sx = x0 + tx;
            if (sx < 0 || sx >= w) continue;
            float wx = (tx ? fx : 1.f - fx) * wy;
            const uint8_t* p = px.data() + ((size_t)sy * w + sx) * 4;
            float al = (p[3] / 255.f) * wx;
            r += p[0] * al; g += p[1] * al; b += p[2] * al; a += al;
        }
    }
}

// 单通道双线性采样(eraseMask 0-255), 越界=0
float warpSampleMaskBilinear(const std::vector<uint8_t>& m, int w, int h,
                             float x, float y) {
    x -= 0.5f; y -= 0.5f;
    int x0 = (int)std::floor(x), y0 = (int)std::floor(y);
    float fx = x - x0, fy = y - y0;
    float v = 0.f;
    for (int ty = 0; ty <= 1; ty++) {
        int sy = y0 + ty;
        if (sy < 0 || sy >= h) continue;
        float wy = ty ? fy : 1.f - fy;
        for (int tx = 0; tx <= 1; tx++) {
            int sx = x0 + tx;
            if (sx < 0 || sx >= w) continue;
            v += m[(size_t)sy * w + sx] * (tx ? fx : 1.f - fx) * wy;
        }
    }
    return v;
}

// 归一化锚点→画布区域蒙版(与curve mask重建同源: sampleClosedCurve+套索+羽化)
void warpAnchorsToMask(Selection& s, int cw, int ch,
                       const std::vector<ImVec2>& anchors, bool isRect, float feather) {
    s.reset(cw, ch);
    if (anchors.size() < 3) return;
    std::vector<ImVec2> sampled = sampleClosedCurve(anchors, 8, isRect);
    if (sampled.size() < 3) return;
    std::vector<float> flat;
    flat.reserve(sampled.size() * 2);
    for (const auto& p : sampled) {
        flat.push_back(p.x * cw);
        flat.push_back(p.y * ch);
    }
    selectLasso(s, cw, ch, flat, feather);
}

} // namespace

void warpCurveRegionPixels(EditorContext& ctx,
                           const std::vector<float>& oldAnchors,
                           const std::vector<float>& newAnchors, bool isRect,
                           std::vector<Layer*>& targets,
                           const std::vector<std::vector<uint8_t>>& snapPixels,
                           const std::vector<std::vector<uint8_t>>& snapMasks) {
    const size_t n = newAnchors.size() / 2;
    if (oldAnchors.size() != newAnchors.size() || n < 3 || targets.empty()) return;
    if (snapPixels.size() != targets.size() || snapMasks.size() != targets.size())
        return;
    const int cw = ctx.canvasW, ch = ctx.canvasH;
    if (cw <= 0 || ch <= 0) return;

    // 1. 锚点→画布像素坐标 + union bbox
    static thread_local std::vector<ImVec2> S, D;
    S.clear(); D.clear();
    S.reserve(n); D.reserve(n);
    float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
    for (size_t i = 0; i < n; i++) {
        ImVec2 s(oldAnchors[i * 2] * cw, oldAnchors[i * 2 + 1] * ch);
        ImVec2 d(newAnchors[i * 2] * cw, newAnchors[i * 2 + 1] * ch);
        S.push_back(s); D.push_back(d);
        minX = std::min({minX, s.x, d.x}); minY = std::min({minY, s.y, d.y});
        maxX = std::max({maxX, s.x, d.x}); maxY = std::max({maxY, s.y, d.y});
    }
    const float margin = 4.f + ctx.selectionFeather;
    int x0 = std::max(0, (int)std::floor(minX - margin));
    int y0 = std::max(0, (int)std::floor(minY - margin));
    int x1 = std::min(cw - 1, (int)std::ceil(maxX + margin));
    int y1 = std::min(ch - 1, (int)std::ceil(maxY + margin));
    if (x0 > x1 || y0 > y1) return;
    const int bw = x1 - x0 + 1, bh = y1 - y0 + 1;

    // 2. 全锚点一致相似变换(线框移动/旋转/缩放) → 精确逆映射快路径
    WarpSim sim;
    const bool useSim = warpFitSimilarity(S, D, sim) < 0.5f;

    // 3. 非相似(拖个别控制点): MLS逆位移场 — 粗网格(边≤128节点)+逐像素插值
    int gStep = 1, gnw = 1, gnh = 1;
    static thread_local std::vector<float> dispX, dispY;
    dispX.clear(); dispY.clear();
    if (!useSim) {
        gStep = std::max(1, (std::max(bw, bh) + 127) / 128);
        gnw = bw / gStep + 1;
        gnh = bh / gStep + 1;
        dispX.assign((size_t)gnw * gnh, 0.f);
        dispY.assign((size_t)gnw * gnh, 0.f);
        const float eps2 = 0.25f; // 权重正则化: (0.5px)²
        for (int gy = 0; gy < gnh; gy++) {
            for (int gx = 0; gx < gnw; gx++) {
                ImVec2 q((float)(x0 + gx * gStep), (float)(y0 + gy * gStep));
                ImVec2 p = warpMlsSim(D, S, q, eps2); // 逆: 新→旧
                dispX[(size_t)gy * gnw + gx] = p.x - q.x;
                dispY[(size_t)gy * gnw + gx] = p.y - q.y;
            }
        }
    }

    // 4. 新旧区域羽化蒙版(切旧贴新的裁切/贴入强度)
    static thread_local Selection oldSel, newSel;
    std::vector<ImVec2> oldA, newA;
    oldA.reserve(n); newA.reserve(n);
    for (size_t i = 0; i < n; i++) {
        oldA.push_back(ImVec2(oldAnchors[i * 2], oldAnchors[i * 2 + 1]));
        newA.push_back(ImVec2(newAnchors[i * 2], newAnchors[i * 2 + 1]));
    }
    warpAnchorsToMask(oldSel, cw, ch, oldA, isRect, ctx.selectionFeather);
    warpAnchorsToMask(newSel, cw, ch, newA, isRect, ctx.selectionFeather);
    if (!oldSel.hasSelection() && !newSel.hasSelection()) return;

    // 5. 逐目标图层(变换感知): 图层本地bbox内逐像素 —
    //    画布坐标→裁切/贴入强度→源点逆变换→快照采样→premult over合成
    for (size_t t = 0; t < targets.size(); t++) {
        Layer* L = targets[t];
        if (!L || L->w <= 0 || L->h <= 0) continue;
        const std::vector<uint8_t>& snap = snapPixels[t];
        if (snap.size() != (size_t)L->w * L->h * 4) continue;
        const std::vector<uint8_t>& snapM = snapMasks[t];
        const bool hasM = L->hasEraseMask() &&
                          snapM.size() == (size_t)L->w * L->h;

        // union bbox四角→图层本地处理范围
        float lx0 = 1e30f, ly0 = 1e30f, lx1 = -1e30f, ly1 = -1e30f;
        for (int c = 0; c < 4; c++) {
            float tlx, tly;
            canvasToLayerLocal(L, (c & 1) ? (float)x1 : (float)x0,
                               (c & 2) ? (float)y1 : (float)y0, tlx, tly);
            lx0 = std::min(lx0, tlx); ly0 = std::min(ly0, tly);
            lx1 = std::max(lx1, tlx); ly1 = std::max(ly1, tly);
        }
        int ix0 = std::max(0, (int)std::floor(lx0));
        int iy0 = std::max(0, (int)std::floor(ly0));
        int ix1 = std::min(L->w - 1, (int)std::ceil(lx1));
        int iy1 = std::min(L->h - 1, (int)std::ceil(ly1));
        if (ix0 > ix1 || iy0 > iy1) continue;

        for (int ly = iy0; ly <= iy1; ly++) {
            uint8_t* row = L->pixels.data() + (size_t)ly * L->w * 4;
            uint8_t* mrow = hasM ? L->eraseMask.data() + (size_t)ly * L->w : nullptr;
            for (int lx = ix0; lx <= ix1; lx++) {
                float cxp, cyp; // 像素中心→画布
                layerLocalToCanvas(L, lx + 0.5f, ly + 0.5f, cxp, cyp);
                float aCut = oldSel.strengthAt((int)cxp, (int)cyp);
                float aPlace = newSel.strengthAt((int)cxp, (int)cyp);
                if (aCut <= 0.f && aPlace <= 0.f) continue;
                // 源画布点(变形逆映射)
                float sxp, syp;
                if (useSim) {
                    float dx = cxp - sim.cDx, dy = cyp - sim.cDy;
                    float ir = 1.f / sim.k;
                    sxp = sim.cSx + ir * (sim.cosA * dx + sim.sinA * dy);
                    syp = sim.cSy + ir * (-sim.sinA * dx + sim.cosA * dy);
                } else {
                    float gx = std::clamp((cxp - x0) / (float)gStep, 0.f, (float)(gnw - 1));
                    float gy = std::clamp((cyp - y0) / (float)gStep, 0.f, (float)(gnh - 1));
                    int gxi = std::min((int)gx, gnw - 2);
                    int gyi = std::min((int)gy, gnh - 2);
                    float gfx = gx - gxi, gfy = gy - gyi;
                    int b00 = gyi * gnw + gxi;
                    float w00 = (1.f - gfx) * (1.f - gfy), w10 = gfx * (1.f - gfy);
                    float w01 = (1.f - gfx) * gfy, w11 = gfx * gfy;
                    sxp = cxp + dispX[b00] * w00 + dispX[b00 + 1] * w10 +
                          dispX[b00 + gnw] * w01 + dispX[b00 + gnw + 1] * w11;
                    syp = cyp + dispY[b00] * w00 + dispY[b00 + 1] * w10 +
                          dispY[b00 + gnw] * w01 + dispY[b00 + gnw + 1] * w11;
                }
                // 源画布点→图层本地(快照采样)
                float slx, sly;
                canvasToLayerLocal(L, sxp, syp, slx, sly);
                float pr, pg, pb, pa;
                warpSampleBilinear(snap, L->w, L->h, slx, sly, pr, pg, pb, pa);
                // premult over: 底=当前×(1−aCut), 面=变形内容×aPlace
                uint8_t* dst = row + (size_t)lx * 4;
                float topA = pa * aPlace;
                float baseA = (dst[3] / 255.f) * (1.f - aCut);
                float outA = topA + baseA * (1.f - topA);
                if (outA < 1.f / 255.f) {
                    dst[0] = dst[1] = dst[2] = dst[3] = 0;
                } else {
                    float inv = 1.f / outA;
                    float k = 1.f - topA;
                    dst[0] = (uint8_t)std::clamp((pr * aPlace + dst[0] * baseA * k) * inv + 0.5f, 0.f, 255.f);
                    dst[1] = (uint8_t)std::clamp((pg * aPlace + dst[1] * baseA * k) * inv + 0.5f, 0.f, 255.f);
                    dst[2] = (uint8_t)std::clamp((pb * aPlace + dst[2] * baseA * k) * inv + 0.5f, 0.f, 255.f);
                    dst[3] = (uint8_t)std::clamp(outA * 255.f + 0.5f, 0.f, 255.f);
                }
                if (mrow) {
                    // mask同步: 贴入变形mask + 裁切后的原mask(强度乘积过渡)
                    float sm = warpSampleMaskBilinear(snapM, L->w, L->h, slx, sly) / 255.f;
                    float mPlace = sm * aPlace;
                    float outM = mPlace + (mrow[lx] / 255.f) * (1.f - aCut) * (1.f - mPlace);
                    mrow[lx] = (uint8_t)std::clamp(outM * 255.f + 0.5f, 0.f, 255.f);
                }
            }
        }
        L->markDirtyRect(ix0, iy0, ix1, iy1);
        L->texDirty = true;
        L->markChangeRect(ix0, iy0, ix1, iy1); // undo增量: 变形区域
        if (hasM) {
            L->markMaskDirtyRect(ix0, iy0, ix1, iy1);
            L->maskTexDirty = true;
        }
    }
}

} // namespace editor
