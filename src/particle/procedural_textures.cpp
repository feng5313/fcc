// ============================================================================
// procedural_textures.cpp — 程序化贴图生成器实现 (Part 1: 树叶+花瓣+纸张)
// ============================================================================
#include "procedural_textures.h"
#include "noise_engine.h"
#include <cmath>
#include <cstring>
#include <algorithm>

namespace ptex {

// ============================================================================
// 辅助：初始化Texture
// ============================================================================
static Texture makeTex(int w, int h) {
    Texture t;
    t.width = w;
    t.height = h;
    t.data.resize((size_t)w * h * 4, 0);
    return t;
}

// ============================================================================
// 柏林噪声纹理
// ============================================================================
Texture generatePerlin(int w, int h, uint32_t seed, float scale, int octaves) {
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(seed);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float fx = (float)x / w * scale;
            float fy = (float)y / h * scale;
            float n = fbm2D(perlin, fx, fy, octaves);
            float v = clamp01(n * 0.5f + 0.5f);
            uint8_t* p = t.pixel(x, y);
            p[0] = p[1] = p[2] = (uint8_t)(v * 255);
            p[3] = 255;
        }
    }
    return t;
}

namespace {
// 植物局部坐标 [-100,100]，向上为尖端。轮廓、脉络和柄共用形变。
struct Point {
    float x, y;
    Point operator+(Point b) const { return {x+b.x, y+b.y}; }
    Point operator-(Point b) const { return {x-b.x, y-b.y}; }
    Point operator*(float k) const { return {x*k, y*k}; }
    float length() const { return sqrtf(x*x + y*y); }
};

Point quad(Point a, Point b, Point c, float t) {
    return a*((1-t)*(1-t)) + b*(2*t*(1-t)) + c*(t*t);
}

float ramp(float a, float b, float x) {
    return smoothstep(clamp01((x-a)/(b-a)));
}

float bell(float x) { return expf(-x*x); }

struct Tissue {
    float cover = 0, stem = 0, vein = 0, relief = 0, depth = 200;
};

struct Blade {
    static constexpr float extent = 105; // 为轮廓扰动和双线性过滤留边
    int w, h;
    PerlinNoise2D noise;
    std::vector<Tissue> pixels;
    float bow = 0, twist = 0, ripple = 0, teeth = 0, pitch = 9;
    bool doubleTeeth = false;

    Blade(int width, int height, uint32_t seed)
        : w(width), h(height), noise(seed), pixels(size_t(w)*h) {}

    float axis(float y) const {
        float t = (y+100)*.005f;
        return bow*sinf(3.141593f*t) + twist*sinf(6.283185f*t) + 3*noise.noise(5.3f,t*2);
    }

    Point screen(Point p) const {
        float x = p.x + axis(p.y) + 2.4f*noise.noise(p.x*.021f,p.y*.017f);
        float y = p.y + 2.8f*noise.noise(p.x*.015f+7,p.y*.022f);
        return {(extent+x)*w/(2*extent), (extent-y)*h/(2*extent)};
    }

    // 半轮廓由起点和若干组「控制点、终点」组成；沿弧长添加不等距齿缘。
    template<size_t N>
    void outline(const Point (&path)[N]) {
        static_assert(N>=3 && N%2==1, "Expected a start and control/end pairs");
        constexpr int samples = 4;
        std::vector<std::vector<float>> cuts(size_t(h)*samples);
        for (float sign : {-1.f, 1.f}) {
            auto it = path;
            Point a = *it++, prev = screen(a);
            float arc = 0;
            while (it != path+N) {
                Point b = *it++, c = *it++;
                int n = 1 + int(((b-a).length()+(c-b).length())*1.6f);
                Point last = a;
                for (int i=1; i<=n; ++i) {
                    Point q = quad(a,b,c,float(i)/n);
                    Point d = q-last;
                    last = q;
                    float len = d.length();
                    arc += len;
                    float jitter = noise.noise(arc*.046f,3.6f*sign);
                    float phase = arc/pitch + .36f*jitter + .14f*sign;
                    auto tooth = [](float f) {
                        f -= floorf(f);
                        return std::min(f/.78f,(1-f)/.22f)-.5f;
                    };
                    float serration = tooth(phase);
                    if (doubleTeeth) serration += .42f*tooth(phase*3);
                    float offset = teeth*serration*(1+.45f*jitter)
                                 + ripple*(.68f*sinf(arc*.24f+sign) + jitter);
                    // 尖角两侧法线不连续，在段端收掉扰动。
                    offset *= ramp(0,5,float(std::min(i,n-i)));
                    offset *= ramp(0,12,q.x) / std::max(len,.001f);
                    Point cur = screen({sign*(q.x+d.y*offset),q.y-d.x*offset});
                    Point lo = prev, hi = cur;
                    prev = cur;
                    if (hi.y < lo.y) std::swap(lo,hi);
                    int start = std::max(0,int(ceilf(lo.y*samples-.5f)));
                    int end = std::min(h*samples,int(ceilf(hi.y*samples-.5f)));
                    for (int row=start; row<end; ++row) {
                        float t = ((row+.5f)/samples-lo.y)/(hi.y-lo.y);
                        cuts[row].push_back(lerp(lo.x,hi.x,t));
                    }
                }
                a = c;
            }
        }
        // 每条子扫描线按像素实际覆盖长度积分，保留细齿和凹口。
        for (int row=0; row<h*samples; ++row) {
            auto& xs = cuts[row];
            std::sort(xs.begin(),xs.end());
            for (size_t i=1; i<xs.size(); i+=2) {
                float left = xs[i-1], right = xs[i];
                for (int x=std::max(0,int(left)); x<w && x<right; ++x) {
                    float area = std::min(right,x+1.f)-std::max(left,float(x));
                    pixels[row/samples*w+x].cover += area/samples;
                }
            }
        }
    }

    // 只在每段曲线的包围盒内计算渐细的脉芯和两侧浅浮雕。
    void stroke(Point a, Point b, Point c, float radius, float strength, bool stem=false) {
        int steps = 2 + int(((b-a).length()+(c-b).length())*.14f);
        Point prev = screen(a);
        for (int i=1; i<=steps; ++i) {
            Point end = screen(quad(a,b,c,float(i)/steps));
            Point d = end-prev;
            float inv = 1/std::max(.0001f,d.x*d.x+d.y*d.y);
            float r = radius*w/(2*extent);
            float pad = 2*r+1;
            int x0 = std::max(0,int(std::min(prev.x,end.x)-pad));
            int y0 = std::max(0,int(std::min(prev.y,end.y)-pad));
            int x1 = std::min(w,int(std::max(prev.x,end.x)+pad)+1);
            int y1 = std::min(h,int(std::max(prev.y,end.y)+pad)+1);
            for (int y=y0; y<y1; ++y) for (int x=x0; x<x1; ++x) {
                Point v = Point{x+.5f,y+.5f}-prev;
                float u = clamp01((v.x*d.x+v.y*d.y)*inv);
                float t = (i-1+u)/steps;
                float dist = (v-d*u).length();
                float width = r*(1-(stem ? .22f : .83f)*t);
                float core = clamp01(width+.5f-dist)*clamp01(2*width);
                Tissue& p = pixels[y*w+x];
                if (stem) p.stem = std::max(p.stem,core);
                p.vein = std::max(p.vein,core*strength);
                float flank = strength*clamp01(width*1.6f)*bell((dist-width)/(width+.6f));
                p.relief = std::max(p.relief,flank);
            }
            prev = end;
        }
    }

    // 近似内部边距，用于边缘透光和色素变化，不改变轮廓覆盖率。
    void edgeDistance() {
        for (auto& p : pixels) if (p.cover < .999f) p.depth = p.cover;
        for (int dir : {1,-1}) {
            for (int j=0; j<h; ++j) for (int i=0; i<w; ++i) {
                int x = dir==1 ? i : w-1-i, y = dir==1 ? j : h-1-j;
                int k = y*w+x;
                float& d = pixels[k].depth;
                if (i) d = std::min(d,pixels[k-dir].depth+1);
                if (j) {
                    d = std::min(d,pixels[k-dir*w].depth+1);
                    if (x) d = std::min(d,pixels[k-dir*w-1].depth+1.4142f);
                    if (x+1<w) d = std::min(d,pixels[k-dir*w+1].depth+1.4142f);
                }
            }
        }
    }

    template<class Shade>
    Texture paint(Shade shade) {
        edgeDistance();
        Texture result = makeTex(w,h);
        for (int y=0; y<h; ++y) for (int x=0; x<w; ++x) {
            Tissue p = pixels[y*w+x];
            if (p.cover+p.stem <= 0) continue;
            float v = extent-(y+.5f)*(2*extent)/h;
            float u = (x+.5f)*(2*extent)/w-extent-axis(v);
            p.depth *= 2*extent/h;
            Color c = shade(u,v,p);
            c.a *= clamp01(std::max(p.cover,p.stem));
            packRGBA(result.pixel(x,y),c);
        }
        // 图集使用直通 RGBA 双线性采样，向透明区外扩一圈 RGB，避免黑边。
        for (int y=0; y<h; ++y) for (int x=0; x<w; ++x) {
            uint8_t* dst = result.pixel(x,y);
            if (dst[3]) continue;
            int best = 0;
            for (int j=std::max(0,y-1); j<=std::min(y+1,h-1); ++j)
                for (int i=std::max(0,x-1); i<=std::min(x+1,w-1); ++i) {
                    const uint8_t* src = result.pixel(i,j);
                    if (src[3]>best) {
                        best = src[3];
                        memcpy(dst,src,3);
                    }
                }
        }
        return result;
    }
};

// 羽状侧脉从中脉弧升，末段分叉。掌状叶的支脉改为沿各裂片分布。
void branch(Blade& b, Point a, Point c, float radius, float bend, int forks) {
    Point d = c-a;
    Point normal = {-d.y,d.x};
    Point mid = (a+c)*.5f + normal*bend;
    b.stroke(a,mid,c,radius,1);
    for (int i=0; i<forks; ++i) {
        float t = .24f + .56f*(i+.5f)/forks;
        for (float s : {-1.f,1.f}) {
            Point start = quad(a,mid,c,t+.025f*s);
            float reach = (1-t)*(.32f+.09f*b.noise.noise(start.x*.1f,start.y*.1f));
            Point end = start + d*reach + normal*(reach*s*.76f);
            b.stroke(start,(start+end)*.5f + d*.025f,end,radius*.46f,.73f);
        }
    }
}

void leafPattern(Blade& b, const LeafParams& p) {
    b.teeth = p.serration*5.6f;
    b.ripple = .52f;
    float root = -64;
    float stemWidth = 2;
    int count = std::max(1,p.veins);
    switch (p.shape) {
    case LEAF_WILLOW:
        root = -79; stemWidth = 3; b.bow = -13; b.twist = 9; b.pitch = 5;
        b.outline({{0,root}, {22,-73},{36,-36}, {53,4},{24,49}, {9,74},{0,96}});
        break;
    case LEAF_MAPLE:
        root = -52; b.pitch = 9; b.ripple = .22f;
        b.outline({{0,root}, {15,-44},{36,-55}, {34,-48},{32,-45},
            {51,-48},{67,-43}, {61,-39},{59,-35}, {78,-33},{91,-17},
            {74,-15},{66,-12}, {71,-7},{73,-3}, {56,-8},{41,-5},
            {52,4},{74,12}, {68,14},{64,17}, {81,23},{87,43},
            {70,38},{60,40}, {61,45},{64,51}, {49,45},{40,35},
            {32,26},{24,23}, {24,38},{37,55}, {29,54},{23,53},
            {23,61},{24,70}, {16,65},{14,65}, {7,79},{0,96}});
        break;
    case LEAF_BAMBOO:
        root = -81; stemWidth = 3.8f; b.bow = 10; b.twist = -4;
        b.outline({{0,root}, {32,-77},{50,-46}, {68,-15},{48,25},
                   {37,48},{18,69}, {8,82},{0,96}});
        break;
    case LEAF_SYCAMORE:
        // 梧桐：心形基部，宽而浅的掌状裂片，全缘。
        root = -46;
        b.outline({{0,root}, {27,-72},{61,-52}, {81,-40},{90,-17},
                   {71,-18},{66,-8}, {65,9},{85,49}, {61,44},{44,34},
                   {35,28},{30,37}, {14,73},{0,95}});
        break;
    case LEAF_IVY:
        root = -48;
        b.outline({{0,root}, {19,-67},{54,-61}, {46,-43},{48,-31},
                   {52,-17},{79,9}, {58,9},{40,17}, {22,24},{0,94}});
        break;
    case LEAF_GINKGO:
        root = -38; b.ripple = 2.1f;
        b.outline({{0,root}, {20,-9},{83,6}, {99,10},{93,27},
                   {87,53},{63,70}, {40,87},{14,86}, {7,86},{0,55}});
        break;
    case LEAF_MULBERRY:
        root = -54; b.pitch = 9; b.bow = 3;
        b.outline({{0,root}, {22,-81},{57,-63}, {86,-47},{81,-8},
                   {76,35},{30,64}, {9,76},{0,95}});
        break;
    case LEAF_CHERRY:
        b.bow = -4; b.pitch = 6.5f; b.doubleTeeth = true;
        b.outline({{0,root}, {62,-61},{78,-20}, {96,22},{43,57},
                   {10,79},{0,95}});
        break;
    case LEAF_OAK:
        root = -73; b.bow = 4;
        b.outline({{0,root}, {42,-82},{53,-62}, {59,-51},{38,-47},
                   {18,-43},{48,-36}, {83,-32},{74,-14}, {70,-6},{45,-6},
                   {25,-5},{53,3}, {94,10},{86,27}, {82,38},{51,32},
                   {27,29},{50,43}, {86,61},{57,69}, {47,72},{32,65},
                   {22,60},{28,78}, {31,94},{0,95}});
        break;
    case LEAF_BIRCH:
        root = -56; b.pitch = 13; b.doubleTeeth = true;
        b.outline({{0,root}, {33,-56},{76,-34}, {94,-22},{79,2},
                   {58,35},{27,61}, {10,77},{0,95}});
        break;
    }

    Point base = {0,root};
    b.stroke({-7,-94},{2,lerp(-94.f,root,.48f)},{0,root+4},stemWidth,.5f,true);
    if (p.shape != LEAF_GINKGO)
        b.stroke(base,{0,10},{0,95},p.shape==LEAF_IVY ? 2.4f : 1.95f,1);

    for (float s : {-1.f,1.f}) {
        switch (p.shape) {
        case LEAF_MAPLE:
            branch(b,base,{87*s,43},1.75f,-.06f*s,5);
            branch(b,base,{91*s,-17},1.55f,-.05f*s,4);
            branch(b,base,{67*s,-43},1.2f,-.04f*s,2);
            branch(b,{0,-7},{37*s,55},1.1f,-.05f*s,3);
            branch(b,{0,28},{24*s,70},.9f,-.07f*s,2);
            break;
        case LEAF_SYCAMORE:
            branch(b,base,{85*s,49},1.9f,-.08f*s,5);
            branch(b,base,{90*s,-17},1.65f,-.06f*s,4);
            branch(b,base,{61*s,-52},1.1f,-.09f*s,3);
            branch(b,{0,-14},{35*s,34},1.28f,-.08f*s,3);
            branch(b,{0,19},{20*s,58},.95f,-.05f*s,2);
            break;
        case LEAF_IVY:
            branch(b,base,{79*s,9},2.05f,-.04f*s,4);
            branch(b,base,{54*s,-61},1.72f,-.06f*s,3);
            branch(b,{0,-19},{38*s,17},1.22f,-.09f*s,2);
            branch(b,{0,11},{21*s,41},.97f,-.08f*s,2);
            break;
        case LEAF_GINKGO:
            // 银杏脉从柄端二歧分叉，不设中脉。
            for (int i=0; i<count; ++i) {
                float angle = (i+.5f)*1.19f/count;
                auto ray = [s,root](float a, float r) -> Point {
                    return {s*r*sinf(a),root+r*cosf(a)};
                };
                Point split = ray(angle*.84f,36+5*sinf(i*2.f));
                b.stroke(base,ray(angle*.69f,18),split,1.24f,.86f);
                for (float j : {-.25f,.25f}) {
                    float a = angle+j*1.19f/count;
                    Point fork = ray(a*.94f,76+6*cosf(i*4.f+j));
                    b.stroke(split,ray(a*.89f,56),fork,1.03f,.9f);
                    for (float k : {-.125f,.125f})
                        b.stroke(fork,ray(a,101),ray(a+k*1.19f/count,135),.89f,.98f);
                }
            }
            break;
        case LEAF_BAMBOO:
            for (int i=1; i<=count; ++i) {
                float x = 110*s*i/count;
                b.stroke(base,{x,4},{0,96},1.04f,.84f);
            }
            break;
        case LEAF_OAK:
            branch(b,{0,-68},{53*s,-59},1.35f,-.10f*s,2);
            branch(b,{0,-51},{74*s,-18},1.42f,-.09f*s,3);
            branch(b,{0,-22},{86*s,23},1.39f,-.04f*s,4);
            branch(b,{0,17},{66*s,62},1.21f,-.03f*s,3);
            branch(b,{0,50},{24*s,86},.96f,-.05f*s,2);
            break;
        default:
            if (p.shape==LEAF_MULBERRY) {
                branch(b,base,{81*s,-9},1.66f,-.21f*s,4);
                branch(b,base,{58*s,-61},1.23f,-.1f*s,2);
            }
            for (int i=0; i<count; ++i) {
                float t = (i+.5f+.13f*s)/count;
                float y = lerp(root,68,t);
                float span = 1-t;
                Point tip;
                if (p.shape==LEAF_WILLOW)
                    tip = {s*(44-34*t*t),y+9+17*span};
                else if (p.shape==LEAF_BIRCH)
                    tip = {s*100*span,y+14+12*span};
                else if (p.shape==LEAF_MULBERRY)
                    tip = {s*85*span,y+16+37*span};
                else
                    tip = {s*86*(1-t*t),y+11+21*span};
                branch(b,{0,y},tip,1.26f-.43f*t,-s*(.09f+.06f*t),3);
            }
            break;
        }
    }
}

float wrapHue(float h) {
    return h-360*floorf(h/360);
}
} // namespace

Texture generateLeaf(const LeafParams& p) {
    Blade b(p.width,p.height,p.seed);
    leafPattern(b,p);
    return b.paint([&](float x, float y, Tissue f) {
        float t = (y+100)*.005f;
        float patch = fbm2D(b.noise,x*.026f+3,y*.026f,4);
        float fine = b.noise.noise(x*.31f,y*.31f);
        float edge = bell(f.depth/5);
        float age = ramp(.26f,.94f,.53f*t+.22f*edge+.8f*patch);
        float hue = p.hue + 14*patch - 12*age;
        float sat = p.saturation + .08f*patch;
        float lit = p.lightness + .12f*patch + .019f*fine + .042f*(t-.5f);
        if (p.shape==LEAF_MAPLE) {
            hue += 24*(.52f-t) + 26*patch;
            lit += .053f*(.5f-t);
        } else if (p.shape==LEAF_GINKGO) {
            float a = atan2f(x,y+38);
            hue += 12*(.61f-t);
            lit += .021f*sinf(44*a+3*patch) + .047f*t;
        } else if (p.shape==LEAF_BAMBOO) {
            lit += .022f*b.noise.noise(.36f*x,.019f*y) + .027f*sinf(x*.057f);
        } else {
            // 网脉只占低对比的细节层，主侧脉决定结构。
            float web = voronoi2D(x+5*patch,y+3*patch,.134f,p.seed).edge;
            lit += .018f*bell(web/.105f) + .022f*sinf(x*.072f+patch);
        }
        lit += .023f*edge - .035f*age + p.veinContrast*(.43f*f.vein-.108f*f.relief);
        sat *= 1-.54f*p.veinContrast*f.vein;
        hue -= 24*f.vein*p.veinContrast;
        Color c = hsl2rgb(wrapHue(hue),clamp01(sat),clamp01(lit));
        float stemHue = p.shape==LEAF_MAPLE ? 18.f : lerp(p.hue,39.f,.54f);
        Color stem = hsl2rgb(stemHue,.54f,.34f+.16f*f.vein+.045f*patch);
        return lerpColor(c,stem,clamp01(f.stem/(f.cover+.001f))*(1-ramp(.1f,.9f,f.cover)));
    });
}

namespace {
// 瓣爪、肩部、瓣缘分段建形。脉序用不同展幅的曲线束描述。
struct PetalFan {
    float spread, shoulder;
    int rays;
    float folds, veins;
};

PetalFan petalPattern(Blade& b, PetalShape shape) {
    switch (shape) {
    case PETAL_ROSE:
        b.bow = -3; b.twist = 2; b.ripple = 2.6f;
        b.outline({{0,-89}, {15,-89},{31,-71}, {53,-49},{77,-34},
            {97,-22},{91,25}, {89,58},{75,72}, {56,93},{28,89}, {11,86},{0,78}});
        return {104,94,8,.065f,.034f};
    case PETAL_SAKURA:
        b.bow = 3; b.ripple = .53f;
        b.outline({{0,-94}, {9,-95},{17,-78}, {31,-53},{64,-26},
            {91,-3},{89,35}, {88,78},{43,91}, {27,96},{17,91}, {9,88},{0,67}});
        return {94,91,6,.024f,.051f};
    case PETAL_PEACH:
        b.bow = -4; b.twist = 2; b.ripple = .8f;
        b.outline({{0,-94}, {16,-92},{30,-65}, {48,-41},{69,-11},
            {88,15},{73,51}, {60,83},{21,90}, {9,92},{0,96}});
        return {77,89,6,.035f,.065f};
    case PETAL_MAGNOLIA:
        b.bow = 5; b.twist = -3;
        b.outline({{0,-95}, {23,-95},{31,-83}, {78,-42},{87,10},
            {94,52},{56,77}, {30,94},{0,95}});
        return {42,143,9,.034f,.021f};
    case PETAL_JASMINE:
        b.bow = -3;
        b.outline({{0,-94}, {12,-96},{18,-84}, {22,-65},{48,-45},
            {83,-17},{79,30}, {73,86},{0,93}});
        return {67,108,5,.022f,.024f};
    case PETAL_SPIDER_LILY:
        b.bow = 25; b.twist = -33; b.ripple = 7.2f;
        b.outline({{0,-92}, {18,-93},{25,-79}, {38,-55},{41,-15},
            {51,33},{32,65}, {19,83},{0,96}});
        return {20,72,3,.059f,.063f};
    case PETAL_CHRYSANTHEMUM:
        b.bow = -6; b.twist = 3; b.ripple = 1;
        b.outline({{0,-95}, {29,-96},{34,-77}, {45,-38},{60,1},
            {78,40},{78,72}, {77,88},{45,92}, {35,93},{29,86}, {12,97},{0,95}});
        return {79,70,4,.047f,.043f};
    case PETAL_HYACINTH:
        b.bow = -8; b.twist = 8; b.ripple = 1.6f;
        b.outline({{0,-95}, {23,-94},{37,-90}, {32,-60},{58,-28},
            {87,5},{66,44}, {55,69},{0,95}});
        return {34,115,4,.051f,.048f};
    case PETAL_PRIMROSE:
        b.bow = 2; b.ripple = 1.65f;
        b.outline({{0,-94}, {13,-93},{27,-68}, {43,-45},{69,-26},
            {95,-7},{93,38}, {91,78},{58,88}, {30,99},{0,77}});
        return {105,105,8,.036f,.061f};
    case PETAL_CAMELLIA:
        b.bow = 4; b.twist = -3; b.ripple = 1.15f;
        b.outline({{0,-93}, {24,-94},{39,-70}, {57,-42},{72,-29},
            {93,-7},{86,40}, {83,80},{49,88}, {27,94},{0,91}});
        return {90,102,8,.035f,.045f};
    case PETAL_PLUM:
        b.bow = -2; b.ripple = .44f;
        b.outline({{0,-92}, {12,-92},{24,-78}, {89,-51},{89,7},
            {90,44},{66,67}, {41,93},{0,93}});
        return {89,112,6,.023f,.045f};
    case PETAL_WINTERSWEET:
        b.bow = 6; b.ripple = .51f;
        b.outline({{0,-94}, {27,-96},{50,-57}, {79,-6},{55,45},
            {35,80},{0,95}});
        return {30,101,5,.035f,.037f};
    }
    return {};
}
} // namespace

Texture generatePetal(const PetalParams& p) {
    Blade b(p.width,p.height,p.seed);
    PetalFan fan = petalPattern(b,p.shape);
    for (int i=-fan.rays; i<=fan.rays; ++i) {
        float u = float(i)/fan.rays;
        float jitter = b.noise.noise(i*1.31f,4.3f);
        Point a = {u*5,-94};
        Point m = {fan.shoulder*u+6*jitter,-19-23*fabsf(u)};
        Point c = {fan.spread*u+5*jitter,99-33*u*u+8*jitter};
        b.stroke(a,m,c,1.42f,.92f);
        if (fan.rays < 5) continue;
        for (float s : {-1.f,1.f}) {
            float t = .37f+.14f*s+.09f*jitter;
            Point start = quad(a,m,c,t);
            Point control = m*(1-t)+c*t;
            b.stroke(start,control+Point{s*4,0},c+Point{s*12,-5},.96f,.79f);
        }
    }
    float hueSpan = std::remainder(p.hue2-p.hue1,360.f);
    return b.paint([&](float x, float y, Tissue f) {
        float t = clamp01((y+94)/188);
        float edge = bell(f.depth/7);
        float cloud = fbm2D(b.noise,x*.028f,y*.024f,3);
        float throat = bell(t/.31f)*bell(x/43);
        float opening = lerp(5.f,fan.shoulder,t*2*(1-t)) + (fan.spread-5)*t*t;
        float u = x/opening;
        float fiber = b.noise.noise(u*39,t*5);
        float grain = b.noise.noise(x*.43f,y*.43f);
        float folds = b.noise.noise(u*4.3f+cloud*.42f,t*2.1f);
        float relief = fan.folds*(folds*1.6f+.38f*fiber)*ramp(.02f,.38f,t);
        float pigment = f.vein+.26f*f.relief;
        float hue = p.hue1+hueSpan*t+cloud*5;
        float sat = p.saturation + cloud*.055f;
        float lit = p.lightness+.029f*cloud+.012f*grain+relief
                  - fan.veins*pigment + .018f*edge;
        float alpha = .99f-.048f*edge;
        float mid = bell(u/.24f);
        switch (p.shape) {
        case PETAL_ROSE: {
            // 丝绒面与不规则的反卷瓣缘。
            float roll = bell((f.depth-6-4*cloud)/5)*ramp(.48f,.92f,t);
            lit += .085f*(t-.55f) + p.curl*(.20f*roll-.12f*bell((f.depth-15)/6)*t);
            sat -= .19f*roll;
            break;
        }
        case PETAL_SAKURA:
            lit += .041f*t - .19f*throat - .026f*edge;
            sat += .21f*throat + .1f*edge;
            alpha -= .08f*t;
            break;
        case PETAL_PEACH:
            lit += .12f*(t-.38f) - .21f*throat - .036f*pigment*(1-t);
            sat += .14f*throat;
            break;
        case PETAL_MAGNOLIA:
            lit += .033f*t-.123f*throat-.053f*bell((fabsf(u)-.72f)/.23f);
            sat += .35f*throat;
            break;
        case PETAL_JASMINE:
            lit += .02f*t-.082f*throat-.029f*mid;
            sat += .5f*throat;
            break;
        case PETAL_SPIDER_LILY:
            lit += .112f*mid+.103f*throat-.062f*edge;
            hue += 11*mid;
            break;
        case PETAL_CHRYSANTHEMUM:
            lit += .108f*t-.097f*throat-.055f*mid+.023f*cosf(11*u);
            break;
        case PETAL_HYACINTH:
            lit += .086f*t-.156f*mid-.124f*throat+.09f*edge;
            sat += .13f*mid-.16f*edge;
            break;
        case PETAL_PRIMROSE:
            lit += .097f*t-.18f*throat-.04f*f.vein;
            alpha -= .09f*t;
            break;
        case PETAL_CAMELLIA: {
            float white = 1-ramp(2,32,f.depth+cloud*9+f.vein*4);
            lit += .235f*white-.102f*throat;
            sat *= 1-.86f*white;
            break;
        }
        case PETAL_PLUM:
            lit += .061f*t-.2f*throat;
            sat += .24f*throat;
            break;
        case PETAL_WINTERSWEET:
            lit += .105f*t+.072f*edge+.064f*bell((u+.41f)/.24f);
            alpha -= .07f+.12f*edge+.048f*t;
            break;
        }
        Color c = hsl2rgb(wrapHue(hue),clamp01(sat),clamp01(lit),alpha);
        if (p.shape==PETAL_WINTERSWEET)
            c = lerpColor(c,{.52f,.14f,.12f,alpha},.83f*bell(t/.19f)*(.76f+.24f*pigment));
        if (p.shape==PETAL_ROSE)
            c = lerpColor(c,{1,.79f,.48f,alpha},.64f*bell(t/.13f));
        return c;
    });
}

// ============================================================================
// 纸张纹理 — #2549: 纸片10变体程序化贴图(原 lua/particle-papers.lua 生成器移植)
// 确定性LCG → 与原lua产物逐字节一致; 贴图为整幅不透明矩形(轮廓由VS
// vs_type3 按变体shape参数程序化形变, 不在贴图alpha里)。
// 变体: 0报纸 1纸巾 2信纸 3揉皱 4撕裂 5碎屑 6彩红 7彩金 8彩蓝 9彩虹
// ============================================================================
namespace {
// lua mkRng: s=(s*1103515245+12345)%2^31 确定性LCG — lua数字=double,
// 乘积≈2^61超出2^53精度存在IEEE舍入 → 必须用double状态+fmod复现
// (uint64精确算术≠LuaJIT实际序列, 噪声表会错位)
struct PaperLCG {
    double s;
    explicit PaperLCG(uint32_t seed) : s((double)(seed ? seed : 1)) {}
    double operator()() {
        s = std::fmod(s * 1103515245.0 + 12345.0, 2147483648.0);
        return s / 2147483648.0;
    }
};
// lua % 为向下取整模(负左操作数结果非负, 与C++ %不同!)
inline int pmod(int a, int b) { int r = a % b; return r < 0 ? r + b : r; }
// lua string.char: clamp后向零截断(值域已非负)
inline uint8_t pxct(double v) {
    if (v < 0.0) v = 0.0;
    if (v > 255.0) v = 255.0;
    return (uint8_t)v;
}

constexpr int kPaperW = 128, kPaperH = 128;
using PaperPixelFn = void (*)(int, int, const double*, uint8_t*);

// 行拼接构建整幅贴图(对应lua buildTex; noise=按LCG序填充的均匀噪声表)
static Texture paperBuild(PaperPixelFn fn, uint32_t seed, bool needNoise) {
    Texture t = makeTex(kPaperW, kPaperH);
    std::vector<double> noise;
    if (needNoise) {
        noise.resize((size_t)kPaperW * kPaperH);
        PaperLCG rnd(seed);
        for (auto& v : noise) v = rnd();
    }
    uint8_t* d = t.data.data();
    for (int y = 0; y < kPaperH; y++)
        for (int x = 0; x < kPaperW; x++, d += 4) {
            fn(x, y, noise.data(), d);
            d[3] = 255;
        }
    return t;
}

// 0: 报纸 — 报头黑条/日期行/右上照片/正文双栏密排/中缝/页脚, 泛黄纸底
static void paperPixNewspaper(int x, int y, const double* noise, uint8_t* o) {
    if (y >= 3 && y <= 10) {                                // 报头黑条
        if (x >= 14 && x <= 50 && y >= 5 && y <= 8
            && pmod(x + y, 7) < 5) { o[0] = 208; o[1] = 206; o[2] = 198; return; }
        int n = pmod(x * 7 + y * 3, 9);
        o[0] = (uint8_t)(40 + n); o[1] = (uint8_t)(40 + n); o[2] = (uint8_t)(46 + n);
        return;
    }
    if (y == 12) { o[0] = 150; o[1] = 148; o[2] = 140; return; }  // 报头下细线
    if (y >= 14 && y <= 16 && x >= 6 && x <= 90              // 日期行
        && pmod(x * 17 + y * 5, 11) < 7) { o[0] = 96; o[1] = 96; o[2] = 100; return; }
    if (x >= 70 && x <= 122 && y >= 22 && y <= 52) {        // 右上照片框
        if (x <= 72 || x >= 120 || y <= 24 || y >= 50) { o[0] = 88; o[1] = 88; o[2] = 90; return; }
        double n = noise[(size_t)y * kPaperW + x] * 72.0;
        o[0] = pxct(118.0 + n); o[1] = pxct(116.0 + n); o[2] = pxct(114.0 + n);
        return;
    }
    if (y >= 20 && y <= 124) {                              // 正文双栏密排
        int band = (y - 20) / 5;
        if (band % 2 == 0) {
            int cx = -1;
            if (x >= 6 && x <= 58) cx = x - 6;
            else if (x >= 70 && x <= 122) cx = x - 70;
            if (cx >= 0) {
                int col = cx / 13, fx = cx % 13;
                if (fx >= 2 && fx <= 10) {
                    if (pmod(x * 61 + band * 89 + col * 47, 13) < 8) {
                        int v = 58 + pmod(x * 29 + band * 13 + col * 7, 5) * 9
                              + pmod(x + band * 5, 21);
                        o[0] = (uint8_t)v; o[1] = (uint8_t)v; o[2] = (uint8_t)(v + 3);
                        return;
                    }
                } else if ((fx == 0 || fx == 12)
                           && pmod(x * 31 + col * 17, 29) < 4) {
                    o[0] = 92; o[1] = 92; o[2] = 95; return;
                }
            }
        }
    }
    if (x >= 62 && x <= 64 && y >= 20 && y <= 124) {        // 中缝
        if (x == 63) { o[0] = 172; o[1] = 170; o[2] = 162; return; }
        o[0] = 208; o[1] = 205; o[2] = 197; return;
    }
    if (y >= 126 && y <= 127) { o[0] = 158; o[1] = 156; o[2] = 148; return; }  // 页脚线
    double n = noise[(size_t)y * kPaperW + x] * 7.0;        // 泛黄纸底
    o[0] = pxct(224.0 + n); o[1] = pxct(221.0 + n); o[2] = pxct(213.0 + n);
}

// 1: 纸巾 — 白色细纹(横竖压花+微噪声)
static void paperPixTissue(int x, int y, const double* noise, uint8_t* o) {
    int base = 250;
    if (pmod(x + y * 3, 24) < 2) base -= 16;
    if (pmod(x * 2 - y, 31) < 2) base -= 10;
    base -= (int)(noise[(size_t)y * kPaperW + x] * 8.0);
    o[0] = pxct((double)base); o[1] = pxct((double)base); o[2] = pxct((double)(base - 2));
}

// 2: 信纸 — 红色竖线+蓝色横线+抬头条
static void paperPixLetter(int x, int y, const double*, uint8_t* o) {
    if (x >= 16 && x <= 18) { o[0] = 212; o[1] = 88; o[2] = 88; return; }
    if (y % 14 == 4 && y >= 10) { o[0] = 148; o[1] = 182; o[2] = 224; return; }
    if (y >= 4 && y <= 7 && x >= 24 && x <= 88) { o[0] = 120; o[1] = 130; o[2] = 160; return; }
    o[0] = 255; o[1] = 255; o[2] = 251;
}

// 3: 揉皱 — 皱缩团块(斜纹折痕+噪声, 米黄)
static void paperPixCrumpled(int x, int y, const double* noise, uint8_t* o) {
    int d = 0;
    if (pmod(x + y, 34) < 3) d -= 46;
    if (pmod(x * 2 - y, 46) < 3) d -= 30;
    d -= (int)(noise[(size_t)y * kPaperW + x] * 22.0);
    o[0] = pxct(172.0 + d); o[1] = pxct(152.0 + d); o[2] = pxct(120.0 + d);
}

// 4: 撕裂 — 不规则边缘暗化+噪声
static void paperPixTorn(int x, int y, const double* noise, uint8_t* o) {
    int d = 0;
    if (pmod(x - y * 2, 30) < 4) d -= 42;
    if (x < 6 || x > 122 || y < 5 || y > 123) d -= 26;
    d -= (int)(noise[(size_t)y * kPaperW + x] * 14.0);
    o[0] = pxct(192.0 + d); o[1] = pxct(190.0 + d); o[2] = pxct(184.0 + d);
}

// 5: 碎屑 — 碎纸机条(高频条纹)
static void paperPixShredded(int x, int y, const double*, uint8_t* o) {
    int v = 125 + pmod(x * 29 + y * 17, 97) - 48;
    if (v < 0) v = 0; if (v > 255) v = 255;
    int vg = v - 3; if (vg < 0) vg = 0;
    int vb = v - 6; if (vb < 0) vb = 0;
    o[0] = (uint8_t)v; o[1] = (uint8_t)vg; o[2] = (uint8_t)vb;
}

// 彩纸屑底色 — shimmer=false: 垂直渐变(+18*y/H); true: 闪光条纹
static void paperConfettiPx(int x, int y, int r, int g, int b, bool shimmer,
                            uint8_t* o) {
    double dr = 0.0, dg = 0.0, db = 0.0;
    if (shimmer) {
        if (pmod(x + y * 2, 36) < 5) { dr = 25.0; dg = 22.0; db = 15.0; }
    } else {
        dr = dg = db = 18.0 * (double)y / (double)kPaperH;
    }
    o[0] = pxct(r + dr); o[1] = pxct(g + dg); o[2] = pxct(b + db);
}
static void paperPixConfettiRed(int x, int y, const double*, uint8_t* o)
    { paperConfettiPx(x, y, 225, 45, 60, false, o); }
static void paperPixConfettiGold(int x, int y, const double*, uint8_t* o)
    { paperConfettiPx(x, y, 250, 202, 62, true, o); }
static void paperPixConfettiBlue(int x, int y, const double*, uint8_t* o)
    { paperConfettiPx(x, y, 58, 140, 235, false, o); }

// 9: 彩虹 — 6停靠点横向渐变(+14*y/H纵向提亮)
static void paperPixRainbow(int x, int y, const double*, uint8_t* o) {
    static const int stX[6] = { 0, 40, 78, 100, 118, 127 };
    static const int stR[6] = { 255, 255, 30, 30, 130, 230 };
    static const int stG[6] = { 20, 205, 230, 200, 60, 40 };
    static const int stB[6] = { 20, 30, 70, 255, 255, 190 };
    double gy = 14.0 * (double)y / (double)kPaperH;
    for (int i = 0; i < 5; i++) {
        if (x >= stX[i] && x <= stX[i + 1]) {
            int span = stX[i + 1] - stX[i];
            if (span < 1) span = 1;
            double t = (double)(x - stX[i]) / (double)span;
            o[0] = pxct(stR[i] + (stR[i + 1] - stR[i]) * t + gy);
            o[1] = pxct(stG[i] + (stG[i + 1] - stG[i]) * t + gy);
            o[2] = pxct(stB[i] + (stB[i + 1] - stB[i]) * t + gy);
            return;
        }
    }
    o[0] = 230; o[1] = 40; o[2] = 190;
}
}  // namespace

Texture generatePaperVariant(int variant, uint32_t seed) {
    (void)seed;   // 各变体固定种子(确定性, 与原lua硬编码种子一致)
    switch (variant) {
        case 0:  return paperBuild(paperPixNewspaper,     18150, true);
        case 1:  return paperBuild(paperPixTissue,        18151, true);
        case 2:  return paperBuild(paperPixLetter,        0,     false);
        case 3:  return paperBuild(paperPixCrumpled,      18153, true);
        case 4:  return paperBuild(paperPixTorn,          18154, true);
        case 5:  return paperBuild(paperPixShredded,      18155, false);
        case 6:  return paperBuild(paperPixConfettiRed,   0,     false);
        case 7:  return paperBuild(paperPixConfettiGold,  0,     false);
        case 8:  return paperBuild(paperPixConfettiBlue,  0,     false);
        default: return paperBuild(paperPixRainbow,       0,     false);
    }
}

} // namespace ptex
