// ============================================================================
// fcc — 图像解码管线实现
// ============================================================================
#include "image_decoder.h"
#include "image_list.h"  // utf8ToPath
#include "log.h"
#include "plugins/fcc_plugin_api.h"
#include "texture_cache.h"  // getAvailableImageBudget / clampMaxDimByBudget
#include "fcp_format.h"
#include "compat.h"    // (#3046) parseFccOffAttrs: ORA/fcc单遍合成折叠offset偏移
#include "fcp_anim_player.h"  // fcp动画帧解码(导入图层全帧)
#include "avif_codec.h"
#include "raw_codec.h"   // RAW 数码底片解码(LibRaw)
#include "psd_codec.h"   // PSD/PSB 解码(psd_sdk: 图层/蒙版/16-32位深)
#include "webm_facade.h"    // WebM(AV1) 首帧解码(插件门面)
#include "fpk.h"

// libwebp — WebP 解码
#include "webp/decode.h"
#include "webp/encode.h"
#include "webp/demux.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <cstdlib>
#include <fstream>

// zip_reader — 最小ZIP读取 (OpenRaster .ora 格式)
#include "zip_reader.h"
#include "mmap_file.h"  // (#3045) .fcc mmap零拷贝读取
#include <chrono>       // (#3045) 缩略图秒开路径计时

namespace fs = std::filesystem;

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <wincodec.h>
#include <objbase.h>
#endif

// stb_image（单头文件，此处实现）
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

// SVG 支持 via nanosvg（头文件库）
#define NANOSVG_IMPLEMENTATION
#include "nanosvg.h"
#define NANOSVGRAST_IMPLEMENTATION
#include "nanosvgrast.h"

// ============================================================================
// 辅助：读取文件字节（Windows 下 Unicode 安全）
// ============================================================================
std::vector<unsigned char> readFileBytes(const std::string& path) {
    std::vector<uint8_t> data;
    if (!fpk::vfsRead(path, data)) return {};
    return data;
}

// ============================================================================
// 动画 GIF 检查
// ============================================================================
bool isAnimatedGif(const std::string& path) {
    fs::path fp = utf8ToPath(path);
    std::string ext = fp.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    if (ext != ".gif") return false;
    // 将所有 GIF 视为潜在动画；视频播放器处理单帧情况
    return true;
}

// ============================================================================
// SVG 解码（nanosvg）
// ============================================================================
static void svgExtractVectors(NSVGimage* image, SvgVectorDoc& out, const std::string& srcText);   // 定义在矢量导出节
static void svgCacheViewerLayers(const std::string& path, const SvgVectorDoc& doc);

// 解析源（文件优先，失败回退 vfs/内存字节）— decodeSVG 与 decodeSvgVectors 共用
// (#3037 #15372) outText: 输出 SVG 源文本(矢量旁路/D token/文档级原文需要; 已去BOM)
static NSVGimage* nsvgParseSvgSource(const std::string& path, std::string* outText = nullptr) {
    std::vector<uint8_t> bytes;
    if (fpk::vfsRead(path, bytes)) {
        size_t b = 0;
        if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) b = 3;
        if (outText) outText->assign((const char*)bytes.data() + b, bytes.size() - b);
    }
    NSVGimage* image = nsvgParseFromFile(path.c_str(), "px", 96.0f);
    if (!image && !bytes.empty()) {
        std::vector<char> svgMem(bytes.size() + 1);
        memcpy(svgMem.data(), bytes.data(), bytes.size());
        svgMem.back() = 0;
        image = nsvgParse(svgMem.data(), "px", 96.0f);
    }
    return image;
}

// ============================================================================
// SVG 元素原文预扫描(#3037 #15372) — 轻量XML扫描器按文档序提取可绘制形状元素
// (path/rect/circle/ellipse/line/polyline/polygon, 跳过 defs 内容与注释/PI)
// 的原始片段, 供与 nanosvg shapes 配对(id 优先/顺序兜底)。未编辑时导出逐字节
// 还原原文 = SVG 对等转换的无损往返通道。近似: 仅过滤 inline display="none";
// CSS类规则/继承导致与 shape 序失配时容忍(导出侧回退模型重生成)。
// ============================================================================
namespace {
struct SvgSrcElem { std::string id; std::string raw; };
struct SvgAnimRaw { std::string href, parentId, raw; };

static bool svgIsShapeTag(const std::string& n) {
    return n == "path" || n == "rect" || n == "circle" || n == "ellipse" ||
           n == "line" || n == "polyline" || n == "polygon";
}
static bool svgIsAnimTag(const std::string& n) {
    return n == "animate" || n == "animateTransform" || n == "set" || n == "animateMotion";
}
static bool svgExtractAttr(const std::string& body, const char* key, std::string& out) {
    size_t kl = strlen(key), p = 0;
    while ((p = body.find(key, p)) != std::string::npos) {
        if (p > 0 && body[p - 1] != ' ' && body[p - 1] != '\t' &&
            body[p - 1] != '\n' && body[p - 1] != '\r') { p += kl; continue; }
        size_t q = p + kl;
        while (q < body.size() && (body[q] == ' ' || body[q] == '\t')) q++;
        if (q < body.size() && body[q] == '=') {
            q++;
            char quote = q < body.size() ? body[q] : 0;
            if (quote == '"' || quote == '\'') {
                size_t e = body.find(quote, q + 1);
                out = body.substr(q + 1, e == std::string::npos ? std::string::npos : e - q - 1);
                return true;
            }
        }
        p += kl;
    }
    return false;
}
static void svgPreScanShapes(const std::string& text,
                             std::vector<SvgSrcElem>& shapes,
                             std::vector<SvgAnimRaw>* anims) {
    shapes.clear();
    if (anims) anims->clear();
    size_t pos = 0, defsDepth = 0;
    std::vector<std::string> parentIds;             // 容器(svg/g/defs…) id栈: 动画缺省target=父元素
    while (pos < text.size()) {
        size_t lt = text.find('<', pos);
        if (lt == std::string::npos) break;
        if (text.compare(lt, 4, "<!--") == 0) {
            size_t e = text.find("-->", lt + 4);
            pos = (e == std::string::npos) ? text.size() : e + 3;
            continue;
        }
        if (lt + 1 < text.size() && (text[lt + 1] == '?' || text[lt + 1] == '!')) {
            size_t e = text.find('>', lt + 2);
            pos = (e == std::string::npos) ? text.size() : e + 1;
            continue;
        }
        if (lt + 1 < text.size() && text[lt + 1] == '/') {          // 闭合标签
            size_t gt = text.find('>', lt);
            if (gt == std::string::npos) break;
            std::string nm = text.substr(lt + 2, gt - lt - 2);
            size_t e = nm.find_first_of(" \t\r\n");
            if (e != std::string::npos) nm.resize(e);
            if (nm == "defs" && defsDepth > 0) defsDepth--;
            if (!parentIds.empty()) parentIds.pop_back();
            pos = gt + 1;
            continue;
        }
        size_t gt = lt + 1; bool inQ = false; char q = 0;           // 引号感知找 '>'
        while (gt < text.size()) {
            char c = text[gt];
            if (inQ) { if (c == q) inQ = false; }
            else if (c == '"' || c == '\'') { inQ = true; q = c; }
            else if (c == '>') break;
            gt++;
        }
        if (gt >= text.size()) break;
        std::string body = text.substr(lt + 1, gt - lt - 1);
        bool selfClose = !body.empty() && body.back() == '/';
        if (selfClose) body.pop_back();
        std::string nm = body;
        size_t e = nm.find_first_of(" \t\r\n");
        if (e != std::string::npos) nm.resize(e);
        size_t endPos = gt + 1;                                     // 非自闭合 → 找闭合尾
        if (!selfClose) {
            size_t c = text.find("</" + nm, gt + 1);
            endPos = (c == std::string::npos) ? gt + 1 : text.find('>', c) + 1;
            if (endPos == 0) endPos = gt + 1;
        }
        if (nm == "defs") { defsDepth++; pos = gt + 1; if (!selfClose) parentIds.push_back(""); continue; }
        if (defsDepth > 0 && !svgIsAnimTag(nm)) { pos = endPos; continue; }
        std::string idv, disp, hrefv;
        svgExtractAttr(body, "id", idv);
        svgExtractAttr(body, "display", disp);
        svgExtractAttr(body, "xlink:href", hrefv);
        if (hrefv.empty()) svgExtractAttr(body, "href", hrefv);
        if (!selfClose) parentIds.push_back(idv);                  // 容器/元素开标签入栈(闭合时pop)
        if (svgIsShapeTag(nm)) {
            if (disp != "none") shapes.push_back({idv, text.substr(lt, endPos - lt)});
        } else if (svgIsAnimTag(nm) && anims) {
            anims->push_back({hrefv, parentIds.size() > 1 ? parentIds[parentIds.size() - 2] : std::string(),
                              text.substr(lt, endPos - lt)});
        }
        pos = endPos;
    }
}

// (#3037) shape级提取中间量: gradient级字段按 paint 分列(fillSpread/strokeSpread),
// fx为渐变单位圆坐标(hasFx=非圆心), fxPx/fyPx=inv变换后的画布px。
struct SvgBypassInfo {
    int fillRule = 0, cap = 0, join = 0, paintOrder = 0;
    float miter = 4.f;
    int dashCount = 0; float dashOff = 0.f; float dash[8] = {};
    std::vector<SvgStop> fillStops, strokeStops;
    int fillSpread = 0, strokeSpread = 0, smode = 0;
    float sgx[4] = {0.f, 0.f, 1.f, 1.f};
    bool hasFx = false; float fxPx = 0.f, fyPx = 0.f;
    std::string srcXml;
};

// (#3037 #15385) SMIL 时间值解析: "1.5s"/"1500ms"/"1.5"/时钟"MM:SS.mmm"→秒;
// event 引用("x.click")/sync 基值不支持(返回 false, 显示侧按静态基础值)。
static bool svgParseTimeVal(const std::string& s, float& outSec) {
    if (s.empty()) return false;
    size_t e = 0;
    while (e < s.size() && (isdigit((unsigned char)s[e]) || s[e] == '.' || s[e] == '-')) e++;
    std::string num = s.substr(0, e), unit = s.substr(e);
    if (!num.empty() && num.find(':') != std::string::npos) {   // 时钟格式 MM:SS.mmm
        float acc = 0.f, scale = 60.f;
        size_t p = 0;
        while (p <= num.size()) {
            auto c = num.find(':', p);
            std::string tok = (c == std::string::npos) ? num.substr(p) : num.substr(p, c - p);
            acc += (float)atof(tok.c_str()) * scale;
            scale /= 60.f;
            if (c == std::string::npos) break;
            p = c + 1;
        }
        outSec = acc; return true;
    }
    if (num.empty()) return false;
    float v = (float)atof(num.c_str());
    if (unit == "ms") v /= 1000.f;
    else if (!unit.empty() && unit != "s") return false;
    outSec = v;
    return true;
}

// SMIL 动画元素原文 → 结构化 AnimTrack(raw 保留, 导出以原文为准)。
// values/from+to(+by)/keyTimes/keySplines/calcMode/dur/begin/repeatCount/additive
// 解析口径; discrete/spline 的 spline 组不足时补线性默认。
static SvgVectorDoc::AnimTrack svgParseAnimTrack(const std::string& raw,
                                                 const std::string& href,
                                                 const std::string& parentId) {
    SvgVectorDoc::AnimTrack tr;
    tr.rawXml = raw;
    auto h = href; if (h.size() && h[0] == '#') h.erase(0, 1);
    tr.targetId = !h.empty() ? h : parentId;
    svgExtractAttr(raw, "attributeName", tr.attribute);
    std::string s;
    if (svgExtractAttr(raw, "dur", s)) svgParseTimeVal(s, tr.dur);
    if (svgExtractAttr(raw, "begin", s)) { if (!svgParseTimeVal(s, tr.begin)) tr.begin = 0.f; }
    if (svgExtractAttr(raw, "repeatCount", s)) {
        if (s == "indefinite") tr.repeatCount = -1;
        else tr.repeatCount = std::max(1, atoi(s.c_str()));
    }
    if (svgExtractAttr(raw, "repeatDur", s) && svgParseTimeVal(s, tr.repeatDur)) {}
    if (svgExtractAttr(raw, "additive", s)) tr.additive = (s == "sum") ? 1 : (s == "base" ? 2 : 0);
    int calcMode = 0;
    if (svgExtractAttr(raw, "calcMode", s)) {
        calcMode = (s == "discrete") ? 1 : (s == "spline") ? 2 : (s == "paced") ? 3 : 0;
    }
    std::vector<std::string> vals;
    if (svgExtractAttr(raw, "values", s)) {
        size_t p = 0;
        while (p <= s.size()) {
            auto q = s.find(';', p);
            std::string tok = (q == std::string::npos) ? s.substr(p) : s.substr(p, q - p);
            if (!tok.empty()) vals.push_back(tok);
            if (q == std::string::npos) break;
            p = q + 1;
        }
    } else if (svgExtractAttr(raw, "to", s)) {
        std::string from; svgExtractAttr(raw, "from", from);
        if (!from.empty()) { vals.push_back(from); vals.push_back(s); }
        else vals.push_back(s);                       // 相对基础值(to/set语义)
    }
    std::vector<float> keyTimes;
    if (svgExtractAttr(raw, "keyTimes", s)) {
        size_t p = 0;
        while (p <= s.size()) {
            auto q = s.find(';', p);
            std::string tok = (q == std::string::npos) ? s.substr(p) : s.substr(p, q - p);
            if (!tok.empty()) keyTimes.push_back((float)atof(tok.c_str()));
            if (q == std::string::npos) break;
            p = q + 1;
        }
    }
    std::vector<float> splines;                       // keySplines: 每组4值(分隔符空格/逗号/分号混排容错)
    if (svgExtractAttr(raw, "keySplines", s)) {
        for (size_t p = 0; p < s.size(); ) {
            while (p < s.size() && (s[p] == ' ' || s[p] == ',' || s[p] == ';')) p++;
            size_t q = p;
            while (q < s.size() && s[q] != ' ' && s[q] != ',' && s[q] != ';') q++;
            if (q > p) splines.push_back((float)atof(s.substr(p, q - p).c_str()));
            p = q;
        }
    }
    int n = (int)vals.size();
    for (int i = 0; i < n; i++) {
        SvgVectorDoc::AnimKey k;
        k.value = vals[i];
        k.t = (i < (int)keyTimes.size()) ? std::clamp(keyTimes[i], 0.f, 1.f)
                                         : (n > 1 ? (float)i / (float)(n - 1) : 0.f);
        k.calcMode = calcMode;
        if (calcMode == 2 && i < n - 1 && i * 4 + 3 < (int)splines.size()) {
            k.spline[0] = splines[i*4]; k.spline[1] = splines[i*4+1];
            k.spline[2] = splines[i*4+2]; k.spline[3] = splines[i*4+3];
        }
        tr.keys.push_back(std::move(k));
    }
    return tr;
}
} // namespace

PixelData decodeSVG(const std::string& path) {
    PixelData result;
    std::string srcText;   // (#3037) 源文本: 矢量旁路元素原文配对需要
    NSVGimage* image = nsvgParseSvgSource(path, &srcText);
    if (!image) {
        dbgPrint("[解码] SVG 解析失败: %s\n", path.c_str());
        return result;
    }

    int w = (int)image->width;
    int h = (int)image->height;
    if (w <= 0 || h <= 0) { w = 1024; h = 1024; }
    if (w > 4096) w = 4096;
    if (h > 4096) h = 4096;

    NSVGrasterizer* rast = nsvgCreateRasterizer();
    if (!rast) { nsvgDelete(image); return result; }

    auto pixels = std::make_shared<std::vector<uint8_t>>((size_t)w * h * 4, 0);
    nsvgRasterize(rast, image, 0, 0, 1.0f, pixels->data(), w, h, w * 4);

    // (#15263风主令) 看图模式 SVG=矢量渲染(无极放大): 同一次解析顺带导出矢量几何并
    // 登记虚拟FCP图层集(单一矢量曲线层)，看图侧据此走与 .fcc 矢量层完全相同的
    // GPU 叠加链(按显示比例重光栅化)。像素档保留: 缩略图/回退/合成底图仍需要。
    SvgVectorDoc vdoc;
    svgExtractVectors(image, vdoc, srcText);
    svgCacheViewerLayers(path, vdoc);

    nsvgDeleteRasterizer(rast);
    nsvgDelete(image);

    result.pixels = pixels;
    result.w = w;
    result.h = h;
    dbgPrint("[解码] SVG: %dx%d\n", w, h);
    return result;
}

// ============================================================================
// SVG 矢量几何导出（#3003风主令 msg#15259）
// nanosvg 几何（三次贝塞尔 + fill/stroke paint）→ 可编辑矢量曲线集：编辑模式据此
// 建矢量图层（锚点/样式），而不是编辑 nsvgRasterize 后的像素。坐标系与 decodeSVG
// 一致（SVG px @96dpi，path->pts 解析时已套用 transform）。
// ============================================================================
namespace {
constexpr double kSvgFlatTolPx = 0.25;    // 细分容差: 控制点到弦的垂距(px)
constexpr int    kSvgFlatDepth = 12;      // 细分递归上限
constexpr size_t kSvgMaxPts    = 8192;    // 单曲线锚点预算(防病态超长路径)
constexpr double kSvgCornerCos = 0.866;   // 尖角判定阈值(两切线夹角>30°)


// nanosvg color 打包: byte0=r,1=g,2=b,3=a(该 paint 自身 opacity); shape opacity 另乘
void svgUnpackColor(unsigned int c, float shapeOpacity, uint8_t out[4]) {
    out[0] = (uint8_t)(c & 0xff);
    out[1] = (uint8_t)((c >> 8) & 0xff);
    out[2] = (uint8_t)((c >> 16) & 0xff);
    float a = (float)((c >> 24) & 0xff) / 255.0f * shapeOpacity;
    out[3] = (uint8_t)(a * 255.0f + 0.5f);
}

// 三次贝塞尔 → 折线(out 末元素须为起点; 追加中间点与终点)。de Casteljau t=0.5 分裂，
// 直到两控制点到弦垂距 ≤ 容差或达预算/深度上限。
void svgFlattenBezier(float x0, float y0, float x1, float y1,
                      float x2, float y2, float x3, float y3,
                      int depth, std::vector<SvgVecPt>& out) {
    double dx = (double)x3 - x0, dy = (double)y3 - y0;
    double len = sqrt(dx * dx + dy * dy);
    double dev1, dev2;
    if (len > 1e-9) {
        dev1 = fabs(((double)x1 - x0) * dy - ((double)y1 - y0) * dx) / len;
        dev2 = fabs(((double)x2 - x0) * dy - ((double)y2 - y0) * dx) / len;
    } else {
        dev1 = sqrt(((double)x1 - x0) * (x1 - x0) + ((double)y1 - y0) * (y1 - y0));
        dev2 = sqrt(((double)x2 - x0) * (x2 - x0) + ((double)y2 - y0) * (y2 - y0));
    }
    if (depth <= 0 || out.size() >= kSvgMaxPts || (dev1 <= kSvgFlatTolPx && dev2 <= kSvgFlatTolPx)) {
        out.push_back({x3, y3});
        return;
    }
    double ax = (x0 + x1) * 0.5, ay = (y0 + y1) * 0.5;
    double bx = (x1 + x2) * 0.5, by = (y1 + y2) * 0.5;
    double cx = (x2 + x3) * 0.5, cy = (y2 + y3) * 0.5;
    double mx1 = (ax + bx) * 0.5, my1 = (ay + by) * 0.5;
    double mx2 = (bx + cx) * 0.5, my2 = (by + cy) * 0.5;
    double midx = (mx1 + mx2) * 0.5, midy = (my1 + my2) * 0.5;
    svgFlattenBezier(x0, y0, (float)ax, (float)ay, (float)mx1, (float)my1,
                     (float)midx, (float)midy, depth - 1, out);
    svgFlattenBezier((float)midx, (float)midy, (float)mx2, (float)my2, (float)cx, (float)cy,
                     x3, y3, depth - 1, out);
}

// 直线段精确判定: nanosvg 把 L/H/V/Q 之外的折线转成控制点落在弦 1/3、2/3 处的贝塞尔
bool svgIsStraightSeg(float x0, float y0, float x1, float y1,
                      float x2, float y2, float x3, float y3) {
    double dx = (double)x3 - x0, dy = (double)y3 - y0;
    double len2 = dx * dx + dy * dy;
    if (len2 <= 1e-12) {
        return ((double)x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0) <= 1e-12 &&
               ((double)x2 - x0) * (x2 - x0) + (y2 - y0) * (y2 - y0) <= 1e-12;
    }
    double len = sqrt(len2);
    double tolPx = 1e-6 + len * 1e-7;   // 变换缩放后的浮点舍入容差
    if (fabs(((double)x1 - x0) * dy - ((double)y1 - y0) * dx) / len > tolPx) return false;
    if (fabs(((double)x2 - x0) * dy - ((double)y2 - y0) * dx) / len > tolPx) return false;
    double t1 = (((double)x1 - x0) * dx + (y1 - y0) * dy) / len2;
    double t2 = (((double)x2 - x0) * dx + (y2 - y0) * dy) / len2;
    return t1 >= -1e-6 && t1 <= 1.000001 && t2 >= -1e-6 && t2 <= 1.000001;
}

// 段端切线方向(退化时向更远的控制点回退)
void svgSegTangent(float x0, float y0, float x1, float y1, float x2, float y2,
                   float x3, float y3, bool atEnd, float& tx, float& ty) {
    if (!atEnd) {
        tx = x1 - x0; ty = y1 - y0;
        if (tx * tx + ty * ty < 1e-18f) { tx = x2 - x0; ty = y2 - y0; }
        if (tx * tx + ty * ty < 1e-18f) { tx = x3 - x0; ty = y3 - y0; }
    } else {
        tx = x3 - x2; ty = y3 - y2;
        if (tx * tx + ty * ty < 1e-18f) { tx = x3 - x1; ty = y3 - y1; }
        if (tx * tx + ty * ty < 1e-18f) { tx = x3 - x0; ty = y3 - y0; }
    }
}

// 两方向构成尖角(夹角>30°): 需重复锚点让 Catmull-Rom 产生精确尖角
bool svgIsCorner(float ax, float ay, float bx, float by) {
    double la = sqrt((double)ax * ax + ay * ay), lb = sqrt((double)bx * bx + by * by);
    if (la < 1e-9 || lb < 1e-9) return false;
    return ((double)ax * bx + ay * by) / (la * lb) < kSvgCornerCos;
}
} // namespace

// 从已解析的 NSVGimage 提取可编辑矢量曲线（锚点 px + fill/stroke 样式）；不改几何。
// (#3037 #15372) srcText: SVG 源文本 — 预扫描形状元素原文与 shapes 配对(id优先/
// 顺序兜底), 填充 SVG 原生语义旁路字段(多stop渐变/焦点/spread/fillRule/cap/join/
// miter/paintOrder/dash/元素原文), 供 fcc 持久化与导出无损还原。
static void svgExtractVectors(NSVGimage* image, SvgVectorDoc& out, const std::string& srcText) {
    out.width = out.height = 0;
    out.curves.clear();
    if (!image) return;

    int w = (int)image->width;
    int h = (int)image->height;
    if (w <= 0 || h <= 0) { w = 1024; h = 1024; }
    if (w > 4096) w = 4096;
    if (h > 4096) h = 4096;
    out.width = w;
    out.height = h;

    // (#3037) 元素原文配对: 可见 shape 序与预扫描列表匹配(主循环跳过条件同步)
    std::vector<SvgSrcElem> srcElems;
    std::vector<SvgAnimRaw> animRaw;
    svgPreScanShapes(srcText, srcElems, &animRaw);
    std::vector<NSVGshape*> visShapes;
    for (NSVGshape* s = image->shapes; s != NULL; s = s->next) {
        if (!(s->flags & NSVG_FLAGS_VISIBLE)) continue;
        if (nsvg__clampf(s->opacity, 0.0f, 1.0f) <= 0.0f) continue;
        visShapes.push_back(s);
    }
    std::vector<std::string> srcForShape(visShapes.size());
    std::vector<char> used(srcElems.size(), 0);
    for (size_t i = 0; i < visShapes.size(); i++) {           // pass1: id 精确配对
        const char* sid = visShapes[i]->id;
        if (!sid[0]) continue;
        for (size_t j = 0; j < srcElems.size(); j++) {
            if (!used[j] && srcElems[j].id == sid) { srcForShape[i] = srcElems[j].raw; used[j] = 1; break; }
        }
    }
    size_t scanCursor = 0;                                    // pass2: 文档序兜底
    for (size_t i = 0; i < visShapes.size(); i++) {
        if (!srcForShape[i].empty()) continue;
        while (scanCursor < srcElems.size() && used[scanCursor]) scanCursor++;
        if (scanCursor < srcElems.size()) { srcForShape[i] = srcElems[scanCursor].raw; used[scanCursor] = 1; scanCursor++; }
    }

    // (#3037 #15385) SMIL 动画结构化提取: shape 内嵌动画随该元素原文(srcXml)
    // 保真, 独立元素经 href/父 id 关联目标; 原文入 rawXml(导出还原权威来源)。
    out.anims.clear();
    for (const auto& a : animRaw) {
        out.anims.push_back(svgParseAnimTrack(a.raw, a.href, a.parentId));
    }

    int visIdx = -1;
    for (NSVGshape* sh = image->shapes; sh != NULL; sh = sh->next) {
        if (!(sh->flags & NSVG_FLAGS_VISIBLE)) continue;
        float op = nsvg__clampf(sh->opacity, 0.0f, 1.0f);
        if (op <= 0.0f) continue;
        visIdx++;

        // (#3037) shape级 SVG 原生属性旁路(nanosvg 已解析; 两条曲线共享同一份)
        SvgBypassInfo bp;
        bp.fillRule   = sh->fillRule;
        bp.cap        = sh->strokeLineCap;
        bp.join       = sh->strokeLineJoin;
        bp.miter      = sh->miterLimit;
        bp.paintOrder = sh->paintOrder;
        bp.dashCount  = sh->strokeDashCount > 8 ? 8 : sh->strokeDashCount;
        for (int i = 0; i < bp.dashCount; i++) bp.dash[i] = sh->strokeDashArray[i];
        bp.dashOff = sh->strokeDashOffset;
        if (bp.dashOff < 0.f && bp.dashCount > 0) {           // 负offset按周期归一化(等价语义)
            float sum = 0.f;
            for (int i = 0; i < bp.dashCount; i++) sum += bp.dash[i];
            if (sum > 1e-6f) { bp.dashOff = std::fmod(bp.dashOff, sum); if (bp.dashOff < 0.f) bp.dashOff += sum; }
            else bp.dashOff = 0.f;
        }
        if (visIdx >= 0 && visIdx < (int)srcForShape.size()) bp.srcXml = srcForShape[visIdx];

        // 旁路写入曲线(填充/描边共享同一份shape级数据; srcXml仅首条承载,
        // 导出侧据相同串识别同源并去重还原)
        bool firstCurve = true;
        auto assignBypass = [&](SvgVecCurve& c) {
            c.fillRule   = bp.fillRule;
            c.cap        = bp.cap;
            c.join       = bp.join;
            c.miter      = bp.miter;
            c.paintOrder = bp.paintOrder;
            c.spread     = bp.fillSpread;
            c.fx         = bp.hasFx ? bp.fxPx : -1e30f;
            c.fy         = bp.hasFx ? bp.fyPx : -1e30f;
            c.fillStops  = bp.fillStops;
            c.strokeStops = bp.strokeStops;
            c.sgx[0] = bp.sgx[0]; c.sgx[1] = bp.sgx[1];
            c.sgx[2] = bp.sgx[2]; c.sgx[3] = bp.sgx[3];
            c.smode    = bp.smode;
            c.dash     = (bp.dashCount > 0)
                ? std::vector<float>(bp.dash, bp.dash + bp.dashCount) : std::vector<float>();
            c.dashOff  = bp.dashOff;
            if (firstCurve) { c.srcXml = bp.srcXml; firstCurve = false; }
            else { c.siblingOfPrev = true; }   // 同源第二曲线(导出还原去重标记)
        };

        // ── 填充(矢量层填充=gradFill 双端色; 纯色=两端同色) ──
        bool hasFill = false;
        uint8_t fc0[4] = {0,0,0,255}, fc1[4] = {0,0,0,255};
        int fillMode = 0;
        float gx0 = 0.f, gy0 = 0.f, gx1 = (float)w, gy1 = (float)h;
        if (sh->fill.type == NSVG_PAINT_COLOR) {
            svgUnpackColor(sh->fill.color, op, fc0);
            if (fc0[3] > 0) { hasFill = true; memcpy(fc1, fc0, 4); }
        } else if (sh->fill.type == NSVG_PAINT_LINEAR_GRADIENT ||
                   sh->fill.type == NSVG_PAINT_RADIAL_GRADIENT) {
            NSVGgradient* g = sh->fill.gradient;
            if (g && g->nstops > 0) {
                svgUnpackColor(g->stops[0].color, op, fc0);
                svgUnpackColor(g->stops[g->nstops - 1].color, op, fc1);
                if (g->nstops == 1) memcpy(fc1, fc0, 4);
                if (fc0[3] > 0 || fc1[3] > 0) {
                    hasFill = true;
                    // grad->xform 解析收尾已求逆(nsvg__updateShapes)=用户px→渐变参数空间;
                    // 线性按 v 轴取色(v=0→col0/v=1→col1)，径向按 |(u,v)| 半径
                    float inv[6] = {1.f, 0.f, 0.f, 1.f, 0.f, 0.f};
                    nsvg__xformInverse(inv, g->xform);
                    if (sh->fill.type == NSVG_PAINT_RADIAL_GRADIENT) {
                        fillMode = 1;
                        nsvg__xformPoint(&gx0, &gy0, 0.f, 0.f, inv);   // 圆心
                        nsvg__xformPoint(&gx1, &gy1, 1.f, 0.f, inv);   // 半径端点
                        // (#3037) 焦点旁路: nanosvg fx/fy=绝对px/r(未减cx),
                        // 圆心的参数偏移=-cx/r 在已逆 xform 平移分量(用户px→参数,
                        // #3037 updateShapes收尾求逆) → 焦点参数=g->fx+xform[4],
                        // 经 inv(参数→用户px) 还原焦点绝对px(与锚点同空间)。
                        // gradientTransform/shapeTransform 含缩放的复合场景为
                        // 近似(r 不可从复合矩阵分离, Phase C 精确化)。
                        if (std::abs(g->fx) > 1e-4f || std::abs(g->fy) > 1e-4f) {
                            bp.hasFx = true;
                            nsvg__xformPoint(&bp.fxPx, &bp.fyPx,
                                             g->fx + g->xform[4], g->fy + g->xform[5], inv);
                        }
                    } else {
                        fillMode = 0;
                        nsvg__xformPoint(&gx0, &gy0, 0.f, 0.f, inv);   // t=0 端
                        nsvg__xformPoint(&gx1, &gy1, 0.f, 1.f, inv);   // t=1 端
                    }
                    bp.fillSpread = g->spread;
                    // (#3037) 全stop表旁路(>2才含双端之外信息; >16等距采样保首尾)
                    bp.fillStops.clear();
                    int nst = g->nstops;
                    if (nst <= 16) {
                        for (int i = 0; i < nst; i++) {
                            SvgStop s; s.off = g->stops[i].offset;
                            svgUnpackColor(g->stops[i].color, op, s.col);
                            bp.fillStops.push_back(s);
                        }
                    } else {
                        for (int i = 0; i < 16; i++) {
                            int k = (i == 15) ? nst - 1 : (int)((long long)i * (nst - 1) / 15);
                            SvgStop s; s.off = g->stops[k].offset;
                            svgUnpackColor(g->stops[k].color, op, s.col);
                            bp.fillStops.push_back(s);
                        }
                    }
                    dbgPrint("[svgvec] 渐变填充 mode=%d g0=(%.2f,%.2f) g1=(%.2f,%.2f) "
                             "c0=%02X%02X%02X c1=%02X%02X%02X stops=%d\n",
                             fillMode, gx0, gy0, gx1, gy1,
                             fc0[0], fc0[1], fc0[2], fc1[0], fc1[1], fc1[2],
                             g ? g->nstops : 0);
                }
            }
        }

        // ── 描边(矢量层边线=画笔: size=线宽, hardness=1, 单色+透明度) ──
        bool hasStroke = false;
        uint8_t sc[4] = {0,0,0,255};
        float sOp = 1.f;
        float sW = sh->strokeWidth;
        if (sh->stroke.type == NSVG_PAINT_COLOR) {
            svgUnpackColor(sh->stroke.color, op, sc);
            sOp = sc[3] / 255.f;
            hasStroke = sOp > 0.01f && sW > 0.01f;
        } else if (sh->stroke.type == NSVG_PAINT_LINEAR_GRADIENT ||
                   sh->stroke.type == NSVG_PAINT_RADIAL_GRADIENT) {
            NSVGgradient* g = sh->stroke.gradient;
            if (g && g->nstops > 0) {
                uint8_t c0[4], c1[4];
                svgUnpackColor(g->stops[0].color, op, c0);
                svgUnpackColor(g->stops[g->nstops - 1].color, op, c1);
                // 边线画笔不支持渐变 → 两端色均值 + 较大 alpha(近似)
                sc[0] = (uint8_t)((c0[0] + c1[0]) / 2);
                sc[1] = (uint8_t)((c0[1] + c1[1]) / 2);
                sc[2] = (uint8_t)((c0[2] + c1[2]) / 2);
                sOp = (float)std::max(c0[3], c1[3]) / 255.f;
                hasStroke = sOp > 0.01f && sW > 0.01f;
                // (#3037) 描边渐变全语义旁路(渲染降级, 导出还原用): stop表+端点
                bp.strokeSpread = g->spread;
                bp.smode = (sh->stroke.type == NSVG_PAINT_RADIAL_GRADIENT) ? 1 : 0;
                float invs[6] = {1.f, 0.f, 0.f, 1.f, 0.f, 0.f};
                nsvg__xformInverse(invs, g->xform);
                if (bp.smode == 1) {
                    nsvg__xformPoint(&bp.sgx[0], &bp.sgx[1], 0.f, 0.f, invs);   // 圆心
                    nsvg__xformPoint(&bp.sgx[2], &bp.sgx[3], 1.f, 0.f, invs);   // 半径端点
                } else {
                    nsvg__xformPoint(&bp.sgx[0], &bp.sgx[1], 0.f, 0.f, invs);   // t=0 端
                    nsvg__xformPoint(&bp.sgx[2], &bp.sgx[3], 0.f, 1.f, invs);   // t=1 端
                }
                bp.strokeStops.clear();
                int nst = g->nstops;
                if (nst <= 16) {
                    for (int i = 0; i < nst; i++) {
                        SvgStop s; s.off = g->stops[i].offset;
                        svgUnpackColor(g->stops[i].color, op, s.col);
                        bp.strokeStops.push_back(s);
                    }
                } else {
                    for (int i = 0; i < 16; i++) {
                        int k = (i == 15) ? nst - 1 : (int)((long long)i * (nst - 1) / 15);
                        SvgStop s; s.off = g->stops[k].offset;
                        svgUnpackColor(g->stops[k].color, op, s.col);
                        bp.strokeStops.push_back(s);
                    }
                }
            }
        }
        sc[3] = 255;   // 边线不透明度走 st.opacity(dab alpha)，色通道不带 alpha
        if (!hasFill && !hasStroke) continue;

        // (#3037) nanosvg addPath 为头插法 → 链表序 = d 串文档序的**逆序**。
        // 挖孔判定必须按文档序: 求每个子路径的"包含深度"(被其余子路径 bbox
        // 严格包含的层数)。奇数 = 孔(even-odd 嵌套洞), 偶数 = 实体
        // (0 = 主形状 / 2 = 孔中岛…); 旧"落入前序并集"在链序逆序时失效
        // (内孔先遍历 → 两 path 均判实体, 挖孔语义丢失)。
        std::vector<NSVGpath*> docOrder;
        for (NSVGpath* pa = sh->paths; pa != NULL; pa = pa->next) docOrder.push_back(pa);
        std::reverse(docOrder.begin(), docOrder.end());
        const size_t nPath = docOrder.size();
        std::vector<char> depth(nPath, 0);
        for (size_t i = 0; i < nPath; i++) {
            for (size_t j = 0; j < nPath; j++) {
                if (i == j) continue;
                const float* bi = docOrder[i]->bounds;
                const float* bj = docOrder[j]->bounds;
                const bool encloses = bi[0] <= bj[0] + 0.5f && bi[1] <= bj[1] + 0.5f &&
                                      bi[2] >= bj[2] - 0.5f && bi[3] >= bj[3] - 0.5f &&
                                      (bi[0] < bj[0] - 0.5f || bi[1] < bj[1] - 0.5f ||
                                       bi[2] > bj[2] + 0.5f || bi[3] > bj[3] + 0.5f);
                if (encloses) depth[j]++;
            }
        }
        for (size_t paIdx = 0; paIdx < nPath; paIdx++) {
            NSVGpath* pa = docOrder[paIdx];
            const bool hole = (depth[paIdx] & 1) != 0;
            // nanosvg: pts 点数 = 1 + N*3 (N=三次贝塞尔段数，每段 c1/c2/end 三点)，
            // 浮点步长 6；旧式 (npts-2)/6 只处理了约一半段 → 几何大面积丢失。
            int nseg = (pa->npts - 1) / 3;
            if (nseg < 1) continue;

            // 段表: 直线判定 + 相邻段切线尖角判定(细分前一次算清)
            struct Seg { float p[8]; bool straight; bool corner; };
            std::vector<Seg> segs;
            segs.reserve((size_t)nseg);
            float px = pa->pts[0], py = pa->pts[1];
            float etx = 0.f, ety = 0.f;   // 上一段终点切线
            for (int i = 0; i < nseg; i++) {
                const float* q = pa->pts + 2 + i * 6;
                float c1x = q[0], c1y = q[1], c2x = q[2], c2y = q[3], ex = q[4], ey = q[5];
                double ddx = (double)ex - px, ddy = (double)ey - py;
                if (ddx * ddx + ddy * ddy <= 1e-12) { px = ex; py = ey; continue; }
                Seg s;
                s.p[0] = px; s.p[1] = py; s.p[2] = c1x; s.p[3] = c1y;
                s.p[4] = c2x; s.p[5] = c2y; s.p[6] = ex; s.p[7] = ey;
                s.straight = svgIsStraightSeg(px, py, c1x, c1y, c2x, c2y, ex, ey);
                float stx = 0.f, sty = 0.f;
                svgSegTangent(px, py, c1x, c1y, c2x, c2y, ex, ey, false, stx, sty);
                s.corner = !segs.empty() && svgIsCorner(etx, ety, stx, sty);
                svgSegTangent(px, py, c1x, c1y, c2x, c2y, ex, ey, true, etx, ety);
                px = ex; py = ey;
                segs.push_back(s);
            }
            if (segs.empty()) continue;

            std::vector<SvgVecPt> pts;
            pts.reserve(segs.size() * 2 + 2);
            pts.push_back({segs[0].p[0], segs[0].p[1]});
            // (#15264) 统一走 Catmull-Rom: 尖角处重复锚点即精确尖角，共线锚点即精确
            // 直边(curve.cpp crCornerStructureAnchors 同口径)。不再置 isRect/polyline —
            // 直角采样分支对 SVG 多边形不可靠(实测纯色矩形/三角填充不显示)。
            for (const Seg& s : segs) {
                if (s.corner) pts.push_back(pts.back());
                if (s.straight) {
                    pts.push_back({s.p[6], s.p[7]});
                } else {
                    svgFlattenBezier(s.p[0], s.p[1], s.p[2], s.p[3], s.p[4], s.p[5],
                                     s.p[6], s.p[7], kSvgFlatDepth, pts);
                }
            }
            const Seg& f = segs[0];
            float ft = 0.f, fy = 0.f;
            svgSegTangent(f.p[0], f.p[1], f.p[2], f.p[3], f.p[4], f.p[5], f.p[6], f.p[7],
                          false, ft, fy);
            if (pa->closed && svgIsCorner(etx, ety, ft, fy)) pts.push_back(pts.front());


            // SVG 语义(#15263 与原图完全一致): 未 'Z' 的子路径**填充时隐式闭合**
            // (thunder.svg 全是无 Z 的填充路径 — 当作开放曲线会整片不渲染)。
            // 填充与描边拆为两条曲线: 填充曲线恒闭合; 描边曲线按真实闭合态
            // (SVG 描边不画闭合弦)，次序=先填充后描边(与SVG绘制次序一致)。

            // 几何 = SVG 真值, 不做任何外扩补丁。旧 #15264"相邻填充交界深灰锯齿/
            // #15276/#15291 黑色线框"的真实根因是渲染侧两处缺陷, 与几何无关:
            // ① 无描边形状沿用 strokeWidth=1 → 沿每个填充轮廓描 1px 黑边(#15276);
            // ② 矢量RT按 straight 约定二次乘 alpha → AA 带 cov² 暗化(#15290)。
            // 二者修后"内缩≈1px"观感消失; 外扩补丁会让轮廓随放大按比例变肥, 废除。

            if (hasFill) {
                SvgVecCurve c{};
                c.pts = pts;                       // 描边曲线另需一份
                c.closed = true;
                c.polyline = false;
                c.hole = hole;
                c.hasFill = true;
                c.fillMode = fillMode;
                memcpy(c.fillCol0, fc0, 4);
                memcpy(c.fillCol1, fc1, 4);
                c.gx0 = gx0; c.gy0 = gy0; c.gx1 = gx1; c.gy1 = gy1;
                assignBypass(c);
                out.curves.push_back(std::move(c));
            }
            if (hasStroke) {
                SvgVecCurve c{};
                c.pts = std::move(pts);
                c.closed = pa->closed != 0;
                c.polyline = false;
                c.hole = false;                    // 描边不参与挖孔差集
                c.hasStroke = true;
                c.strokeWidth = sW;
                memcpy(c.strokeCol, sc, 4);
                c.strokeOpacity = sOp;
                assignBypass(c);
                out.curves.push_back(std::move(c));
            }
        }
    }
}

bool decodeSvgVectors(const std::string& path, SvgVectorDoc& out) {
    std::string srcText;   // (#3037) 源文本: 元素原文旁路 + 文档级原文(未编辑导出逐字节还原)
    NSVGimage* image = nsvgParseSvgSource(path, &srcText);
    if (!image) {
        dbgPrint("[解码] SVG 矢量解析失败: %s\n", path.c_str());
        out.width = out.height = 0;
        out.curves.clear();
        return false;
    }
    svgExtractVectors(image, out, srcText);
    out.sourceXml = std::move(srcText);
    nsvgDelete(image);
    if (out.curves.empty()) {
        dbgPrint("[解码] SVG 无可见矢量形状: %s\n", path.c_str());
        return false;
    }
    dbgPrint("[解码] SVG 矢量: %dx%d curves=%zu (%s)\n", out.width, out.height,
             out.curves.size(), path.c_str());
    return true;
}

// (#15263风主令) 看图模式 SVG=矢量渲染(无极放大): 矢量几何登记为虚拟FCP图层集
// (单一矢量曲线层: canvas=SVG px、锚点归一化、fcc_vstyle样式串+A2逐曲线token)。
// renderer 据此走与 .fcc 矢量层完全相同的链路 — 曲线层不参与像素合成(底图透明)，
// 内容经 vectorDisplaySuperSample/ensureVectorDisplayRTShared 按显示比例纯GPU重
// 光栅化叠加 → 任意放大清晰。像素档保留(缩略图/导出/GPU未就绪回退)。
static void svgCacheViewerLayers(const std::string& path, const SvgVectorDoc& doc) {
    if (doc.width <= 0 || doc.height <= 0 || doc.curves.empty()) return;
    const float iw = (float)doc.width, ih = (float)doc.height;
    fcp::FcpLayerRaw raw;
    raw.w = doc.width;
    raw.h = doc.height;
    raw.offX = raw.offY = 0;
    raw.opacity = 1.f;
    raw.visible = true;
    raw.fccType = "curve";
    raw.vectorMode = true;
    raw.layerId = 1;   // 曲线层几何/身份进指纹 → fp≠0 → 看图走GPU合成+矢量叠加链
    std::string curvesStr, vstyleStr;
    char buf[48];
    for (const SvgVecCurve& c : doc.curves) {
        if (!curvesStr.empty()) curvesStr += "|";
        if (c.polyline) curvesStr += "R:";   // 全直线 → 直角采样(尖角零偏差)
        if (c.hole)     curvesStr += "I:";   // 嵌套子路径 → 反相挖孔
        if (!c.closed)  curvesStr += "O:";   // 开放曲线(仅描边)
        for (size_t k = 0; k < c.pts.size(); k++) {
            snprintf(buf, sizeof buf, "%s%.9g,%.9g", k ? ";" : "",
                     (double)(c.pts[k].x / iw), (double)(c.pts[k].y / ih));
            curvesStr += buf;
        }
        fcp::FcpVectorStyle st;
        // 边线只在 SVG 确有描边时存在(#15276/#15301 根修): 无描边形状 size/opacity=0
        // → 渲染链跳过边线(否则沿每个填充轮廓打 1px 黑 dab = 黑色线框)。
        // hardness/line 留默认值, 与 editorLoadSvgVector(#3003) 逐字段同口径 →
        // 看图/编辑样式同 sig → 命中同一张矢量显示RT(两模式观感必须相同 #15291)。
        st.shape = 0;
        if (c.hasStroke) {
            st.size = c.strokeWidth;              // SVG 描边线宽(px, 已含 transform)
            st.hardness = 1.f;                    // 描边=硬边
            st.opacity = c.strokeOpacity;         // stroke-opacity×shape opacity
            memcpy(st.line, c.strokeCol, 4);
        } else {
            st.size = 0.f; st.opacity = 0.f;      // 无边线(仅填充)
        }
        st.fill = c.hasFill ? 1 : 0;
        memcpy(st.c1, c.fillCol0, 4);
        memcpy(st.c2, c.fillCol1, 4);
        st.p[0] = (float)(c.gx0 / iw); st.p[1] = (float)(c.gy0 / ih);
        st.p[2] = (float)(c.gx1 / iw); st.p[3] = (float)(c.gy1 / ih);
        st.mode = c.fillMode;
        // (#3037 #15372) SVG语义旁路序列化: 原生paint属性+渐变stop表+元素原文。
        // 渲染近似(主模型口径), 编辑器/导出侧据本数据无损还原SVG。
        st.svg = 1;
        st.sibling = c.siblingOfPrev ? 1 : 0;
        st.fillRule = c.fillRule;
        st.cap = c.cap; st.join = c.join; st.miter = c.miter;
        st.paintOrder = c.paintOrder; st.spread = c.spread;
        st.fx = (c.fx <= -1e29f) ? -1e30f : c.fx / iw;   // 哨兵保持哨兵(归一化不破坏判定)
        st.fy = (c.fy <= -1e29f) ? -1e30f : c.fy / ih;
        int nst = (int)c.fillStops.size();
        if (nst > fcp::FcpVectorStyle::kMaxStops) nst = fcp::FcpVectorStyle::kMaxStops;
        st.nstops = nst;
        for (int i = 0; i < nst; i++) {
            st.stopPos[i] = c.fillStops[i].off;
            memcpy(st.stopCol + i * 4, c.fillStops[i].col, 4);
        }
        int snst = (int)c.strokeStops.size();
        if (snst > fcp::FcpVectorStyle::kMaxStops) snst = fcp::FcpVectorStyle::kMaxStops;
        st.snstops = snst;
        for (int i = 0; i < snst; i++) {
            st.sstopPos[i] = c.strokeStops[i].off;
            memcpy(st.sstopCol + i * 4, c.strokeStops[i].col, 4);
        }
        st.sgx[0] = (float)(c.sgx[0] / iw); st.sgx[1] = (float)(c.sgx[1] / ih);
        st.sgx[2] = (float)(c.sgx[2] / iw); st.sgx[3] = (float)(c.sgx[3] / ih);
        st.smode = c.smode;
        st.dashCount = (int)c.dash.size() > 8 ? 8 : (int)c.dash.size();
        for (int i = 0; i < st.dashCount; i++) st.dash[i] = c.dash[i];
        st.dashOff = c.dashOff;
        if (!vstyleStr.empty()) vstyleStr += "|";
        vstyleStr += fcp::formatFccVStyle(st);
        curvesStr += ";" + fcp::encodeVStyleToken(st);   // A2(#2859): 逐曲线自携样式
        if (!c.srcXml.empty())
            curvesStr += ";" + fcp::encodeSvgSrcToken(c.srcXml);   // (#3037) D: SVG源元素原文
    }
    // (#3037 #15385) 独立 SMIL 动画(shape 外, href/g 父级关联)文档级承载:
    // curvesStr 尾 'T' token(百分编码, 多元素以换行拼接)。shape 内嵌动画原文
    // 已随该曲线 srcXml 携带(sub串包含判定), 不重复。解析器按前缀分派, T 对
    // 曲线/样式捕获透明(无逗号=非点token跳过), 看图渲染不受影响。
    {
        std::string animsTok;
        for (const auto& a : doc.anims) {
            bool covered = false;
            for (const auto& c : doc.curves) {
                if (!c.srcXml.empty() && c.srcXml.find(a.rawXml) != std::string::npos) { covered = true; break; }
            }
            if (!covered) { if (!animsTok.empty()) animsTok += "\n"; animsTok += a.rawXml; }
        }
        if (!animsTok.empty()) curvesStr += ";" + fcp::encodeSvgSrcToken(animsTok, 'T');
    }
    raw.curves = std::move(curvesStr);
    raw.vstyles = std::move(vstyleStr);
    std::vector<fcp::FcpLayerRaw> layers;
    layers.push_back(std::move(raw));
    fcp::cacheFcpLayersRaw(path, doc.width, doc.height, std::move(layers));
}

// ============================================================================
// WIC 工厂（ICO / WebP / TIFF 共用）
// ============================================================================
#ifdef _WIN32
static bool ensureDecoderCOM() {
    // COM初始化是per-thread语义。旧实现static-once只在首个调用线程
    // CoInitializeEx — 若该线程是短命worker(纹理缓存/截图/lua spawn等),
    // 线程退出隐式CoUninitialize, 当其为最后一个MTA引用时拆掉整个MTA →
    // windowscodecs.dll 卸载 → 共享factory悬空 → 其余解码线程下一次COM
    // 调用(CreateStream vtable+0x70)踩野指针 c0000005 (风主 w2.jpg 目录
    // 预加载崩溃实锤; sfx_file.cpp:347 / main_dx11.cpp:2795 XAudio2 同类
    // 事故同根因)。修复: thread_local — 每个解码线程自行加入MTA(引用
    // 计数制, 线程退出隐式CoUninitialize即正确配对)。
    static thread_local int s_comState = 0;   // 0=未初始化 1=MTA 2=STA(可用)
    if (s_comState == 0) {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr))
            s_comState = 1;                    // S_OK/S_FALSE 均持有MTA引用
        else if (hr == RPC_E_CHANGED_MODE)
            s_comState = 2;                    // 本线程已是STA: 工厂agile可用
    }
    return s_comState != 0;
}

static IWICImagingFactory* getDecoderWICFactory() {
    // thread_local 工厂: 每线程独立CoCreateInstance, 生存期严格随本线程
    // (退出隐式CoUninitialize配对) — 无跨线程COM生存期耦合。共享static
    // 工厂会被首个短命线程引发的MTA拆除悬空 (见ensureDecoderCOM注释)。
    // 不显式Release: thread_local析构与线程退出隐式CoUninitialize顺序
    // 不定, Release晚于卸载有二次AV风险; 每线程一个工厂对象成本可忽略。
    static thread_local IWICImagingFactory* s_factory = []() -> IWICImagingFactory* {
        if (!ensureDecoderCOM()) return nullptr;
        IWICImagingFactory* factory = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                      CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        return SUCCEEDED(hr) ? factory : nullptr;
    }();
    return s_factory;
}

// ============================================================================
// ICO 解码（Win32）
// 多分辨率 ICO：选面积最大的一帧（目录项宽高字节无法表达 >255，须读实际帧尺寸）
// ============================================================================
static PixelData decodeICOViaWIC(const std::string& path) {
    PixelData result;
    if (!ensureDecoderCOM()) return result;
    IWICImagingFactory* factory = getDecoderWICFactory();
    if (!factory) return result;

    auto fdata = readFileBytes(path);
    if (fdata.empty()) return result;

    IWICStream* stream = nullptr;
    HRESULT hr = factory->CreateStream(&stream);
    if (FAILED(hr) || !stream) return result;

    hr = stream->InitializeFromMemory(fdata.data(), (DWORD)fdata.size());
    if (FAILED(hr)) { stream->Release(); return result; }

    IWICBitmapDecoder* pDecoder = nullptr;
    hr = factory->CreateDecoderFromStream(stream, nullptr,
          WICDecodeMetadataCacheOnDemand, &pDecoder);
    if (FAILED(hr) || !pDecoder) { stream->Release(); return result; }

    UINT frameCount = 0;
    pDecoder->GetFrameCount(&frameCount);
    if (frameCount == 0) {
        pDecoder->Release(); stream->Release();
        return result;
    }

    UINT bestIdx = 0;
    UINT bestArea = 0;
    for (UINT i = 0; i < frameCount; i++) {
        IWICBitmapFrameDecode* pProbe = nullptr;
        if (FAILED(pDecoder->GetFrame(i, &pProbe)) || !pProbe) continue;
        UINT fw = 0, fh = 0;
        pProbe->GetSize(&fw, &fh);
        pProbe->Release();
        UINT area = fw * fh;
        if (area > bestArea) {
            bestArea = area;
            bestIdx = i;
        }
    }

    IWICBitmapFrameDecode* pFrame = nullptr;
    hr = pDecoder->GetFrame(bestIdx, &pFrame);
    if (FAILED(hr) || !pFrame) {
        pDecoder->Release(); stream->Release();
        return result;
    }

    UINT w = 0, h = 0;
    pFrame->GetSize(&w, &h);
    if (w == 0 || h == 0 || w > 65535 || h > 65535) {
        pFrame->Release(); pDecoder->Release(); stream->Release();
        return result;
    }

    IWICFormatConverter* pConv = nullptr;
    hr = factory->CreateFormatConverter(&pConv);
    if (FAILED(hr) || !pConv) {
        pFrame->Release(); pDecoder->Release(); stream->Release();
        return result;
    }

    hr = pConv->Initialize(pFrame, GUID_WICPixelFormat32bppRGBA,
                           WICBitmapDitherTypeNone, nullptr, 0.0,
                           WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) {
        pConv->Release(); pFrame->Release(); pDecoder->Release(); stream->Release();
        return result;
    }

    auto pixels = std::make_shared<std::vector<uint8_t>>((size_t)w * h * 4);
    hr = pConv->CopyPixels(nullptr, w * 4, (UINT)pixels->size(), pixels->data());
    pConv->Release(); pFrame->Release(); pDecoder->Release(); stream->Release();
    if (FAILED(hr)) return result;

    result.pixels = pixels;
    result.w = (int)w;
    result.h = (int)h;
    return result;
}

static PixelData decodeICOViaLoadImage(const std::string& path) {
    PixelData result;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return result;
    std::wstring wpath(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);

    // 从 ICONDIR 取最大名义尺寸，避免 LR_DEFAULTSIZE 落到系统 32x32
    int wantW = 0, wantH = 0;
    {
        auto data = readFileBytes(path);
        if (data.size() >= 6) {
            const uint16_t type = (uint16_t)(data[2] | (data[3] << 8));
            const uint16_t count = (uint16_t)(data[4] | (data[5] << 8));
            if ((type == 1 || type == 2) && count > 0 &&
                data.size() >= 6u + (size_t)count * 16u) {
                for (uint16_t i = 0; i < count; i++) {
                    const uint8_t* e = data.data() + 6 + (size_t)i * 16;
                    int ew = e[0] ? (int)e[0] : 256;
                    int eh = e[1] ? (int)e[1] : 256;
                    if ((size_t)ew * (size_t)eh > (size_t)wantW * (size_t)wantH) {
                        wantW = ew;
                        wantH = eh;
                    }
                }
            }
        }
    }

    HICON hIcon = (HICON)LoadImageW(nullptr, wpath.c_str(), IMAGE_ICON,
                                     wantW, wantH, LR_LOADFROMFILE);
    if (!hIcon) {
        dbgPrint("[解码] ICO 加载失败: %s 错误=%lu\n", path.c_str(), GetLastError());
        return result;
    }

    ICONINFO ii = {};
    if (!GetIconInfo(hIcon, &ii)) {
        DestroyIcon(hIcon);
        return result;
    }

    BITMAP bm = {};
    if (ii.hbmColor)
        GetObjectW(ii.hbmColor, sizeof(bm), &bm);
    int w = bm.bmWidth;
    int h = bm.bmHeight;

    if (w > 0 && h > 0 && ii.hbmColor) {
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h; // 自顶向下
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;

        auto pixels = std::make_shared<std::vector<uint8_t>>((size_t)w * h * 4, 0);
        HDC hdc = GetDC(nullptr);
        int rows = GetDIBits(hdc, ii.hbmColor, 0, h, pixels->data(), &bi, DIB_RGB_COLORS);
        ReleaseDC(nullptr, hdc);

        if (rows > 0) {
            for (size_t i = 0; i + 3 < pixels->size(); i += 4)
                std::swap((*pixels)[i], (*pixels)[i + 2]); // B <-> R
            result.pixels = pixels;
            result.w = w;
            result.h = h;
        }
    }

    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    DestroyIcon(hIcon);
    return result;
}

PixelData decodeICO(const std::string& path) {
    // WIC 能读出各帧真实像素尺寸（含 PNG 压缩的 512 等）
    PixelData result = decodeICOViaWIC(path);
    if (!result.pixels)
        result = decodeICOViaLoadImage(path);
    if (result.pixels)
        dbgPrint("[解码] ICO: %dx%d\n", result.w, result.h);
    return result;
}

// ============================================================================
// WebP 解码（libwebp）
// ============================================================================
// ============================================================================
// AVIF 解码 (libavif + libaom; 硬件检测见 avif_codec)
// ============================================================================
static PixelData decodeAVIFFromMemory(const uint8_t* data, size_t size) {
    PixelData result;
    if (!avifc::isAvifData(data, size)) return result;
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    std::string err;
    if (!avifc::decodeRGBA(data, size, rgba, w, h, &err)) {
        // 单帧解码失败: 可能是序列(avis) → 取第一帧
        std::vector<avifc::AnimFrame> frames;
        if (avifc::decodeAnimFrames(data, size, frames, &err) && !frames.empty()) {
            w = frames[0].w;
            h = frames[0].h;
            rgba = std::move(frames[0].rgba);
        } else {
            dbgPrint("[解码] AVIF: %s\n", err.c_str());
            return result;
        }
    }
    result.pixels = std::make_shared<std::vector<uint8_t>>(std::move(rgba));
    result.w = w;
    result.h = h;
    result.origW = w;
    result.origH = h;
    return result;
}

// ============================================================================
// WebM(AV1) 首帧解码 (mkvparser + libaom → 静态显示)
// ============================================================================
static PixelData decodeWebMFirstFrameFromMemory(const uint8_t* data, size_t size) {
    PixelData result;
    if (!webmc::isWebMData(data, size)) return result;
    std::vector<webmc::WebMFrame> frames;
    std::string err;
    if (!webmc::decodeWebMFrames(data, size, frames, &err) || frames.empty()) {
        dbgPrint("[解码] WebM: %s\n", err.c_str());
        return result;
    }
    int w = 0, h = 0;
    webmc::probeSize(data, size, w, h);
    if (w <= 0 || h <= 0) w = h = 0;
    result.pixels = std::make_shared<std::vector<uint8_t>>(std::move(frames[0].rgba));
    result.w = w > 0 ? w : 0;
    result.h = h > 0 ? h : 0;
    // probe失败时从像素量推尺寸
    if (result.w <= 0 && result.pixels && result.pixels->size() >= 4) {
        dbgPrint("[解码] WebM: probeSize失败但已有首帧\n");
        result.w = result.h = 0;
    }
    if (result.w <= 0) { result.pixels.reset(); return result; }
    result.origW = result.w;
    result.origH = result.h;
    return result;
}

PixelData decodeWebP(const std::string& path) {
    PixelData result;
    auto fdata = readFileBytes(path);
    if (fdata.empty()) return result;

    // 先探测尺寸
    int w = 0, h = 0;
    if (!WebPGetInfo(fdata.data(), fdata.size(), &w, &h)) {
        dbgPrint("[解码] WebP: 非法文件头 %s\n", path.c_str());
        return result;
    }
    if (w <= 0 || h <= 0 || w > 65535 || h > 65535) return result;

    uint8_t* rgba = WebPDecodeRGBA(fdata.data(), fdata.size(), &w, &h);
    if (!rgba) {
        // 可能是 Animated WebP (VP8X) — WebPDecodeRGBA 不支持
        // 用 WebPDemux 取第一帧解码
        WebPData wd;
        wd.bytes = fdata.data();
        wd.size = fdata.size();
        WebPDemuxer* demux = WebPDemux(&wd);
        if (demux) {
            uint32_t canvasW = WebPDemuxGetI(demux, WEBP_FF_CANVAS_WIDTH);
            uint32_t canvasH = WebPDemuxGetI(demux, WEBP_FF_CANVAS_HEIGHT);
            WebPIterator iter;
            if (WebPDemuxGetFrame(demux, 1, &iter)) {
                int fw = 0, fh = 0;
                // 解码第一帧的 fragment
                uint8_t* frameData = WebPDecodeRGBA(iter.fragment.bytes,
                                                    iter.fragment.size, &fw, &fh);
                if (frameData) {
                    // 合成到画布（第一帧通常占满画布，但为安全起见做合成）
                    w = (int)canvasW;
                    h = (int)canvasH;
                    auto buf = std::make_shared<std::vector<uint8_t>>((size_t)w * h * 4, 0);
                    // 将帧合成到画布
                    int xOff = iter.x_offset;
                    int yOff = iter.y_offset;
                    for (int y = 0; y < fh && yOff + y < h; y++) {
                        for (int x = 0; x < fw && xOff + x < w; x++) {
                            size_t srcOff = ((size_t)y * fw + x) * 4;
                            size_t dstOff = ((size_t)(yOff + y) * w + (xOff + x)) * 4;
                            (*buf)[dstOff + 0] = frameData[srcOff + 0];
                            (*buf)[dstOff + 1] = frameData[srcOff + 1];
                            (*buf)[dstOff + 2] = frameData[srcOff + 2];
                            (*buf)[dstOff + 3] = frameData[srcOff + 3];
                        }
                    }
                    WebPFree(frameData);
                    result.pixels = buf;
                    result.w = w;
                    result.h = h;
                    result.origW = w;
                    result.origH = h;
                    dbgPrint("[解码] WebP(animated frame1): %dx%d (%s)\n", w, h, path.c_str());
                }
                WebPDemuxReleaseIterator(&iter);
            }
            WebPDemuxDelete(demux);
            if (result.pixels) return result;
        }
        dbgPrint("[解码] WebP: 解码失败 %s\n", path.c_str());
        return result;
    }

    auto pixels = std::make_shared<std::vector<uint8_t>>(rgba, rgba + (size_t)w * h * 4);
    WebPFree(rgba);

    result.pixels = pixels;
    result.w = w;
    result.h = h;
    result.origW = w;
    result.origH = h;
    dbgPrint("[解码] WebP: %dx%d (%s)\n", w, h, path.c_str());
    return result;
}

// 从内存解码 WebP（不读文件，用于缓存命中检测等）
static PixelData decodeWebPFromMemory(const uint8_t* data, size_t size) {
    PixelData result;
    if (!data || size == 0) return result;

    int w = 0, h = 0;
    if (!WebPGetInfo(data, size, &w, &h)) return result;
    if (w <= 0 || h <= 0 || w > 65535 || h > 65535) return result;

    uint8_t* rgba = WebPDecodeRGBA(data, size, &w, &h);
    if (!rgba) return result;

    auto pixels = std::make_shared<std::vector<uint8_t>>(rgba, rgba + (size_t)w * h * 4);
    WebPFree(rgba);

    result.pixels = pixels;
    result.w = w;
    result.h = h;
    result.origW = w;
    result.origH = h;
    return result;
}


// ============================================================================
// WIC 解码（TIFF 等，WebP 已由 libwebp 处理）
// ============================================================================
static bool decodeWICFromMemory(const uint8_t* data, size_t size,
                                std::vector<uint8_t>& outRGBA, int& outW, int& outH) {
    if (!data || size == 0 || !ensureDecoderCOM()) return false;
    IWICImagingFactory* factory = getDecoderWICFactory();
    if (!factory) return false;

    IWICStream* stream = nullptr;
    HRESULT hr = factory->CreateStream(&stream);
    if (FAILED(hr) || !stream) return false;

    hr = stream->InitializeFromMemory(const_cast<BYTE*>(data), (DWORD)size);
    if (FAILED(hr)) { stream->Release(); return false; }

    IWICBitmapDecoder* pDecoder = nullptr;
    hr = factory->CreateDecoderFromStream(stream, nullptr,
          WICDecodeMetadataCacheOnDemand, &pDecoder);
    if (FAILED(hr) || !pDecoder) { stream->Release(); return false; }

    IWICBitmapFrameDecode* pFrame = nullptr;
    hr = pDecoder->GetFrame(0, &pFrame);
    if (FAILED(hr) || !pFrame) {
        pDecoder->Release(); stream->Release();
        return false;
    }

    UINT w = 0, h = 0;
    pFrame->GetSize(&w, &h);
    if (w == 0 || h == 0 || w > 65535 || h > 65535) {
        pFrame->Release(); pDecoder->Release(); stream->Release();
        return false;
    }

    IWICFormatConverter* pConv = nullptr;
    hr = factory->CreateFormatConverter(&pConv);
    if (FAILED(hr) || !pConv) {
        pFrame->Release(); pDecoder->Release(); stream->Release();
        return false;
    }

    hr = pConv->Initialize(pFrame, GUID_WICPixelFormat32bppRGBA,
                           WICBitmapDitherTypeNone, nullptr, 0.0,
                           WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) {
        pConv->Release(); pFrame->Release(); pDecoder->Release(); stream->Release();
        return false;
    }

    outRGBA.resize((size_t)w * h * 4);
    hr = pConv->CopyPixels(nullptr, w * 4, (UINT)outRGBA.size(), outRGBA.data());
    pConv->Release(); pFrame->Release(); pDecoder->Release(); stream->Release();
    if (FAILED(hr)) { outRGBA.clear(); return false; }

    outW = (int)w;
    outH = (int)h;
    return true;
}

PixelData decodeViaWIC(const std::string& path) {
    PixelData result;
    auto fdata = readFileBytes(path);
    if (fdata.empty()) return result;
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    if (!decodeWICFromMemory(fdata.data(), fdata.size(), rgba, w, h))
        return result;
    result.pixels = std::make_shared<std::vector<uint8_t>>(std::move(rgba));
    result.w = w;
    result.h = h;
    dbgPrint("[解码] WIC: %dx%d (%s)\n", w, h, path.c_str());
    return result;
}

// ============================================================================
// decodeViaWICQuick — JPEG DCT 级缩放（IWICBitmapSourceTransform）
// 关键设计: 完全放弃 IWICBitmapScaler (Fant/Linear 在 Win11 24H2 + 大缩放比
// 下有"单色块"输出 bug, 全局/分块抽样检测也会漏判, 用户已多次反馈).
// 改用 IWICBitmapSourceTransform::CopyPixels: 让 JPEG 解码器在 DCT 级
// 直接缩放到 1/2/1/4/1/8 (解码过程中缩放, 不经 BitmapScaler).
//   - JPEG: 原生支持 1/2/1/4/1/8 → 极快且无单色 bug
//   - PNG/WebP/TIFF/BMP: 不支持 transform 缩放 → 返回空, 由 decodeFileQuick
//     回退到 decodeFileDownsampled (stb_image 全量+box-filter, 稳定但慢)
// 档位策略(#2567): GetClosestSize 取"最近"档, 请求按 maxDim*1.25 偏置 —
// 0.5~1x 缩放比时选中更大 DCT 档(4096 请求在 5606/2803 间选 5606),
// 超出 maxDim 的部分在 worker 内 box-filter 收回; 产物即最终尺寸,
// 上传路径零主线程降采样, hi-res 升级零重复解码。
// ============================================================================
static PixelData applyMaxDim(PixelData pd, int maxDim);  // 前置声明(下方定义)

PixelData decodeViaWICQuick(const std::string& path, int maxDim) {
    PixelData result;
    if (maxDim <= 0) return result;

    // 仅 JPEG 走此路径; 其它格式由调用方回退 stb
    size_t dotPos = path.find_last_of('.');
    std::string ext;
    if (dotPos != std::string::npos) {
        ext = path.substr(dotPos);
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
    }
    if (ext != ".jpg" && ext != ".jpeg") return result;

    if (!ensureDecoderCOM()) return result;
    IWICImagingFactory* factory = getDecoderWICFactory();
    if (!factory) return result;

    auto fdata = readFileBytes(path);
    if (fdata.empty()) return result;

    IWICStream* stream = nullptr;
    HRESULT hr = factory->CreateStream(&stream);
    if (FAILED(hr) || !stream) return result;

    hr = stream->InitializeFromMemory(fdata.data(), (DWORD)fdata.size());
    if (FAILED(hr)) { stream->Release(); return result; }

    IWICBitmapDecoder* pDecoder = nullptr;
    hr = factory->CreateDecoderFromStream(stream, nullptr,
          WICDecodeMetadataCacheOnDemand, &pDecoder);
    if (FAILED(hr) || !pDecoder) { stream->Release(); return result; }

    IWICBitmapFrameDecode* pFrame = nullptr;
    hr = pDecoder->GetFrame(0, &pFrame);
    if (FAILED(hr) || !pFrame) {
        pDecoder->Release(); stream->Release();
        return result;
    }

    // 探测原始尺寸
    UINT origW = 0, origH = 0;
    pFrame->GetSize(&origW, &origH);
    if (origW == 0 || origH == 0 || origW > 65535 || origH > 65535) {
        pFrame->Release(); pDecoder->Release(); stream->Release();
        return result;
    }

    // ====== 内存预算预检 ======
    {
        size_t budget = getAvailableImageBudget();
        int clamped = clampMaxDimByBudget((int)origW, (int)origH, maxDim, budget);
        if (clamped < maxDim) {
            dbgPrint("[解码] WIC缩略图预算钳制: maxDim %d -> %d (orig %dx%d, budget %.1f MB)\n",
                     maxDim, clamped, origW, origH, (double)budget / (1024.0 * 1024.0));
            maxDim = clamped;
        }
    }

    // 已在 maxDim 内: 直接全分辨率解码 (FormatConverter 无缩放, 不涉及 BitmapScaler)
    if ((int)origW <= maxDim && (int)origH <= maxDim) {
        IWICFormatConverter* pConv = nullptr;
        hr = factory->CreateFormatConverter(&pConv);
        if (FAILED(hr) || !pConv) {
            pFrame->Release(); pDecoder->Release(); stream->Release();
            return result;
        }
        hr = pConv->Initialize(pFrame, GUID_WICPixelFormat32bppRGBA,
                               WICBitmapDitherTypeNone, nullptr, 0.0,
                               WICBitmapPaletteTypeCustom);
        if (SUCCEEDED(hr)) {
            auto pixels = std::make_shared<std::vector<uint8_t>>((size_t)origW * origH * 4);
            hr = pConv->CopyPixels(nullptr, origW * 4, (UINT)pixels->size(), pixels->data());
            if (SUCCEEDED(hr)) {
                result.pixels = pixels;
                result.w = (int)origW;
                result.h = (int)origH;
                result.origW = (int)origW;
                result.origH = (int)origH;
                result.downsampled = false;
                dbgPrint("[解码] WIC全分辨率: %dx%d (%s)\n", origW, origH, path.c_str());
            }
        }
        pConv->Release();
        pFrame->Release(); pDecoder->Release(); stream->Release();
        return result;
    }

    // ====== JPEG DCT 级缩放 (核心) ======
    // QueryInterface 拿 IWICBitmapSourceTransform, 它在 JPEG 解码器上原生支持.
    // 这是解码器在解码过程中直接输出缩放后像素, 完全绕过 BitmapScaler → 无单色 bug.
    IWICBitmapSourceTransform* pTransform = nullptr;
    hr = pFrame->QueryInterface(IID_PPV_ARGS(&pTransform));
    if (FAILED(hr) || !pTransform) {
        dbgPrint("[解码DCT] QueryInterface 失败 hr=0x%08x (orig %ux%u) (%s)\n",
                 (unsigned)hr, origW, origH, path.c_str());
        if (pTransform) pTransform->Release();
        pFrame->Release(); pDecoder->Release(); stream->Release();
        return result;
    }

    // (#2351/#2567→#2678重做) DCT 档精确选择: JPEG DCT 仅支持 1/1,1/2,1/4,1/8。
    // 旧版偏置请求 maxDim*1.25 经 GetClosestSize"≥请求升档"语义会撞回 1/1 全量
    // (xin实锤: 7008x4672 req4096→请求宽5120>1/2档3504→返回全量, 解码1.66s)。
    // 新算法直接取"长边不小于maxDim的最大缩放档": d从8逐级试降, 首个满足者;
    // 都不满足→d=1全量(codec档=精确整除, GetClosestSize吸附无升档)。
    UINT dctDiv = 1;
    for (UINT d = 8; d >= 2; d >>= 1) {
        if (origW / d >= (UINT)maxDim || origH / d >= (UINT)maxDim) {
            dctDiv = d;
            break;
        }
    }
    UINT targetW = (UINT)(origW / dctDiv);
    UINT targetH = (UINT)(origH / dctDiv);
    if (targetW < 1) targetW = 1;
    if (targetH < 1) targetH = 1;
    if (targetW > origW) targetW = origW;
    if (targetH > origH) targetH = origH;

    hr = pTransform->GetClosestSize(&targetW, &targetH);
    if (FAILED(hr)) {
        dbgPrint("[解码DCT] GetClosestSize 失败 hr=0x%08x (%s)\n",
                 (unsigned)hr, path.c_str());
        pTransform->Release(); pFrame->Release(); pDecoder->Release(); stream->Release();
        return result;
    }
    if (targetW < 1 || targetH < 1 || targetW > 65535 || targetH > 65535) {
        dbgPrint("[解码DCT] GetClosestSize 非法尺寸 %ux%u (%s)\n",
                 (unsigned)targetW, (unsigned)targetH, path.c_str());
        pTransform->Release(); pFrame->Release(); pDecoder->Release(); stream->Release();
        return result;
    }
    // (#2351/#2567) codec 不支持 transform 缩放检测: GetClosestSize 对不支持
    // DCT 缩放的 codec 原样返回原始尺寸。仅当原样返回且原图远超 maxDim
    // (>2.5x, 全量像素成本过高)时才回退 stb; 略超(0.5~1x)则照常 CopyPixels
    // 全量输出, 尾部 box-filter 收回 maxDim — WIC 全量解码远快于 stb
    // (旧版此场景误判"不支持"回退 stb 全量, 邻居预载 160ms/张纯浪费)。
    if ((double)targetW > (double)origW * 0.99 &&
        (double)targetH > (double)origH * 0.99 &&
        ((int)origW > maxDim * 5 / 2 || (int)origH > maxDim * 5 / 2)) {
        dbgPrint("[解码DCT] codec不支持DCT缩放(原样返回 %ux%u, req %d), "
                 "回退stb降采样 (%s)\n",
                 (unsigned)targetW, (unsigned)targetH, maxDim, path.c_str());
        pTransform->Release(); pFrame->Release(); pDecoder->Release(); stream->Release();
        return result;
    }
    dbgPrint("[解码DCT] %ux%u -> %ux%u (req %d) [step1 ok] (%s)\n",
             origW, origH, targetW, targetH, maxDim, path.c_str());

    // 查询解码器原生支持的像素格式 (JPEG 通常是 24bpp BGR 或 32bpp BGRX).
    // 不强制 RGBA — IWICBitmapSourceTransform::CopyPixels 的像素格式转换支持
    // 因 codec 而异, 强制传 RGBA 常导致 WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT 失败 →
    // 之前会回退 stb 全量解码 (慢 1-2 秒). 现在用原生格式 CopyPixels 再自己转 RGBA.
    WICPixelFormatGUID nativeFormat = GUID_WICPixelFormat32bppRGBA;
    hr = pTransform->GetClosestPixelFormat(&nativeFormat);
    if (FAILED(hr)) {
        dbgPrint("[解码] WIC GetClosestPixelFormat 失败 hr=0x%08x, 回退stb (%s)\n",
                 (unsigned)hr, path.c_str());
        pTransform->Release(); pFrame->Release(); pDecoder->Release(); stream->Release();
        return result;
    }

    // 确定每像素字节数与是否需要转换
    int bpp = 4;
    bool needSwapBGRA = false;       // BGR(X) -> RGB(A) 交换 R/B
    bool sourceHasAlpha = false;
    if (nativeFormat == GUID_WICPixelFormat32bppBGRA ||
        nativeFormat == GUID_WICPixelFormat32bppBGR) {
        bpp = 4; needSwapBGRA = true;
        sourceHasAlpha = (nativeFormat == GUID_WICPixelFormat32bppBGRA);
    } else if (nativeFormat == GUID_WICPixelFormat32bppPBGRA) {
        bpp = 4; needSwapBGRA = true; sourceHasAlpha = true;
    } else if (nativeFormat == GUID_WICPixelFormat24bppBGR ||
               nativeFormat == GUID_WICPixelFormat24bppRGB) {
        bpp = 3; needSwapBGRA = (nativeFormat == GUID_WICPixelFormat24bppBGR);
    } else if (nativeFormat == GUID_WICPixelFormat32bppRGBA ||
               nativeFormat == GUID_WICPixelFormat32bppPRGBA) {
        bpp = 4; needSwapBGRA = false; sourceHasAlpha = true;
    } else {
        // 其它格式: 尝试强制 RGBA (某些 codec 支持)
        nativeFormat = GUID_WICPixelFormat32bppRGBA;
        bpp = 4; needSwapBGRA = false;
    }

    // 用原生格式 CopyPixels (最快, codec 内部无需转换)
    UINT srcStride = targetW * bpp;
    UINT srcBufSize = srcStride * targetH;
    std::vector<uint8_t> rawPixels(srcBufSize);

    dbgPrint("[解码DCT] CopyPixels: fmt=%s bpp=%d %ux%u [step2 ok] (%s)\n",
             (nativeFormat == GUID_WICPixelFormat32bppBGRA) ? "BGRA32" :
             (nativeFormat == GUID_WICPixelFormat32bppBGR) ? "BGRX32" :
             (nativeFormat == GUID_WICPixelFormat24bppBGR) ? "BGR24" :
             (nativeFormat == GUID_WICPixelFormat24bppRGB) ? "RGB24" :
             (nativeFormat == GUID_WICPixelFormat32bppRGBA) ? "RGBA32" : "other",
             bpp, targetW, targetH, path.c_str());

    hr = pTransform->CopyPixels(nullptr,            // 全图
                                targetW, targetH,
                                &nativeFormat,
                                WICBitmapTransformRotate0,
                                srcStride, srcBufSize, rawPixels.data());

    if (FAILED(hr)) {
        dbgPrint("[解码DCT] CopyPixels(原生)失败 hr=0x%08x, 尝试RGBA (%s)\n",
                 (unsigned)hr, path.c_str());
        // 原生格式也失败: 再试 RGBA (兼容老 codec)
        nativeFormat = GUID_WICPixelFormat32bppRGBA;
        bpp = 4; needSwapBGRA = false; sourceHasAlpha = true;
        srcStride = targetW * 4;
        srcBufSize = srcStride * targetH;
        rawPixels.resize(srcBufSize);
        hr = pTransform->CopyPixels(nullptr, targetW, targetH, &nativeFormat,
                                    WICBitmapTransformRotate0,
                                    srcStride, srcBufSize, rawPixels.data());
        if (FAILED(hr)) {
            dbgPrint("[解码DCT] CopyPixels(RGBA)也失败 hr=0x%08x, 回退stb (%s)\n",
                     (unsigned)hr, path.c_str());
            pTransform->Release(); pFrame->Release(); pDecoder->Release(); stream->Release();
            return result;
        }
    }

    pTransform->Release(); pFrame->Release();
    pDecoder->Release(); stream->Release();

    // 转换成 RGBA (如果需要)
    auto pixels = std::make_shared<std::vector<uint8_t>>((size_t)targetW * targetH * 4);
    if (bpp == 4 && !needSwapBGRA) {
        // 已经是 RGBA, 直接拷贝
        memcpy(pixels->data(), rawPixels.data(), (size_t)targetW * targetH * 4);
    } else if (bpp == 4 && needSwapBGRA) {
        // BGRA -> RGBA (交换 R/B)
        const uint8_t* src = rawPixels.data();
        uint8_t* dst = pixels->data();
        size_t cnt = (size_t)targetW * targetH;
        for (size_t i = 0; i < cnt; i++) {
            dst[i*4+0] = src[i*4+2];  // R <- B
            dst[i*4+1] = src[i*4+1];  // G
            dst[i*4+2] = src[i*4+0];  // B <- R
            dst[i*4+3] = sourceHasAlpha ? src[i*4+3] : 255;
        }
    } else if (bpp == 3) {
        // 24bpp -> RGBA
        const uint8_t* src = rawPixels.data();
        uint8_t* dst = pixels->data();
        size_t cnt = (size_t)targetW * targetH;
        if (needSwapBGRA) {
            for (size_t i = 0; i < cnt; i++) {
                dst[i*4+0] = src[i*3+2];  // R <- B
                dst[i*4+1] = src[i*3+1];  // G
                dst[i*4+2] = src[i*3+0];  // B <- R
                dst[i*4+3] = 255;
            }
        } else {
            for (size_t i = 0; i < cnt; i++) {
                dst[i*4+0] = src[i*3+0];
                dst[i*4+1] = src[i*3+1];
                dst[i*4+2] = src[i*3+2];
                dst[i*4+3] = 255;
            }
        }
    }

    // 单色兜底检测: DCT transform 理论上不该出单色, 但某些异常 JPEG 或驱动 bug
    // 可能导致全黑/全白输出. 全局抽样 RGB 极差 < 8 且大图 → 判定单色, 回退 stb.
    {
        const uint8_t* px = pixels->data();
        uint8_t mnR = 255, mxR = 0, mnG = 255, mxG = 0, mnB = 255, mxB = 0;
        const size_t step = (pixels->size() >= 4096 * 4) ? 4096 : 4;
        for (size_t i = 0; i + 3 < pixels->size(); i += step) {
            uint8_t r = px[i], g = px[i+1], b = px[i+2];
            if (r < mnR) mnR = r; if (r > mxR) mxR = r;
            if (g < mnG) mnG = g; if (g > mxG) mxG = g;
            if (b < mnB) mnB = b; if (b > mxB) mxB = b;
        }
        if (((int)mxR - mnR < 8) && ((int)mxG - mnG < 8) && ((int)mxB - mnB < 8) &&
            ((size_t)origW * origH > 200000)) {
            dbgPrint("[解码] WIC DCT单色检测命中 R[%u..%u] G[%u..%u] B[%u..%u] "
                     "(orig %ux%u) 回退stb (%s)\n",
                     mnR, mxR, mnG, mxG, mnB, mxB, origW, origH, path.c_str());
            return result;  // 返回空, 让 decodeFileQuick 回退 stb
        }
    }

    result.pixels = pixels;
    result.w = (int)targetW;
    result.h = (int)targetH;
    result.origW = (int)origW;
    result.origH = (int)origH;
    result.downsampled = true;
    // DCT 档位粒度粗(1/2,1/4,1/8): 1.25x 偏置请求常返回略超 maxDim 的尺寸
    // (如 11212@req4096 → 5606)。在解码 worker 内 box-filter 收回 maxDim,
    // 保证产物即上传尺寸 — 主线程零降采样、hi-res 零重复解码。
    if (result.w > maxDim || result.h > maxDim)
        result = applyMaxDim(std::move(result), maxDim);
    dbgPrint("[解码] WIC DCT缩放: %dx%d (orig %dx%d, 缩放比 1/%.2f) (%s)\n",
             result.w, result.h, origW, origH,
             (double)origW / result.w, path.c_str());
    return result;
}
#endif // _WIN32

// ============================================================================
// 内置 PCX 解码（常见 8bpp / 24bpp RLE）
// ============================================================================
PixelData decodePCX(const std::string& path) {
    PixelData result;
    auto data = readFileBytes(path);
    if (data.size() < 128) return result;

    const uint8_t* hdr = data.data();
    if (hdr[0] != 0x0A) return result; // manufacturer
    const uint8_t encoding = hdr[2];
    const uint8_t bitsPerPixel = hdr[3];
    const int xmin = hdr[4] | (hdr[5] << 8);
    const int ymin = hdr[6] | (hdr[7] << 8);
    const int xmax = hdr[8] | (hdr[9] << 8);
    const int ymax = hdr[10] | (hdr[11] << 8);
    const int nPlanes = hdr[65];
    const int bytesPerLine = hdr[66] | (hdr[67] << 8);
    int w = xmax - xmin + 1;
    int h = ymax - ymin + 1;
    if (w <= 0 || h <= 0 || w > 65535 || h > 65535) return result;
    if (bytesPerLine <= 0 || nPlanes <= 0 || nPlanes > 4) return result;
    if (bitsPerPixel != 1 && bitsPerPixel != 8) return result;

    const size_t planeBytes = (size_t)bytesPerLine * (size_t)nPlanes;
    std::vector<uint8_t> scan(planeBytes);
    size_t pos = 128;

    auto readScanline = [&]() -> bool {
        size_t out = 0;
        while (out < planeBytes) {
            if (pos >= data.size()) return false;
            uint8_t b = data[pos++];
            if (encoding == 1 && (b & 0xC0) == 0xC0) {
                int count = b & 0x3F;
                if (pos >= data.size()) return false;
                uint8_t val = data[pos++];
                while (count-- > 0 && out < planeBytes)
                    scan[out++] = val;
            } else {
                scan[out++] = b;
            }
        }
        return true;
    };

    auto pixels = std::make_shared<std::vector<uint8_t>>((size_t)w * h * 4, 0);
    uint8_t palette[768] = {};
    bool hasPalette = false;

    // 8bpp 单平面：文件末尾 0x0C + 768 字节调色板
    if (bitsPerPixel == 8 && nPlanes == 1 && data.size() >= 128 + 1 + 768) {
        size_t palOff = data.size() - 769;
        if (data[palOff] == 0x0C) {
            memcpy(palette, data.data() + palOff + 1, 768);
            hasPalette = true;
        }
    }
    // 无 VGA 调色板时用 header 16 色调色板扩展
    if (!hasPalette && bitsPerPixel == 8 && nPlanes == 1) {
        for (int i = 0; i < 16; i++) {
            palette[i * 3 + 0] = hdr[16 + i * 3 + 0];
            palette[i * 3 + 1] = hdr[16 + i * 3 + 1];
            palette[i * 3 + 2] = hdr[16 + i * 3 + 2];
        }
        hasPalette = true;
    }

    for (int y = 0; y < h; y++) {
        if (!readScanline()) return PixelData{};
        uint8_t* dst = pixels->data() + (size_t)y * w * 4;
        if (bitsPerPixel == 8 && nPlanes == 1) {
            for (int x = 0; x < w; x++) {
                uint8_t idx = scan[x];
                dst[x * 4 + 0] = palette[idx * 3 + 0];
                dst[x * 4 + 1] = palette[idx * 3 + 1];
                dst[x * 4 + 2] = palette[idx * 3 + 2];
                dst[x * 4 + 3] = 255;
            }
        } else if (bitsPerPixel == 8 && nPlanes == 3) {
            const uint8_t* r = scan.data();
            const uint8_t* g = scan.data() + bytesPerLine;
            const uint8_t* b = scan.data() + bytesPerLine * 2;
            for (int x = 0; x < w; x++) {
                dst[x * 4 + 0] = r[x];
                dst[x * 4 + 1] = g[x];
                dst[x * 4 + 2] = b[x];
                dst[x * 4 + 3] = 255;
            }
        } else if (bitsPerPixel == 8 && nPlanes == 4) {
            const uint8_t* r = scan.data();
            const uint8_t* g = scan.data() + bytesPerLine;
            const uint8_t* b = scan.data() + bytesPerLine * 2;
            const uint8_t* a = scan.data() + bytesPerLine * 3;
            for (int x = 0; x < w; x++) {
                dst[x * 4 + 0] = r[x];
                dst[x * 4 + 1] = g[x];
                dst[x * 4 + 2] = b[x];
                dst[x * 4 + 3] = a[x];
            }
        } else if (bitsPerPixel == 1 && nPlanes == 1) {
            for (int x = 0; x < w; x++) {
                uint8_t bit = (scan[x / 8] >> (7 - (x % 8))) & 1;
                uint8_t v = bit ? 255 : 0;
                dst[x * 4 + 0] = v;
                dst[x * 4 + 1] = v;
                dst[x * 4 + 2] = v;
                dst[x * 4 + 3] = 255;
            }
        } else {
            return PixelData{};
        }
    }

    result.pixels = pixels;
    result.w = w;
    result.h = h;
    dbgPrint("[解码] PCX: %dx%d (%s)\n", w, h, path.c_str());
    return result;
}

// ============================================================================
// 光标文件解码 (.cur / .xcur — 静态首帧；ANI 动画由 CursorPlayer 处理)
// ============================================================================
#include "cursor_format.h"

PixelData decodeCursor(const std::string& path) {
    PixelData result;
    auto fdata = readFileBytes(path);
    if (fdata.empty()) return result;

    const uint8_t* data = fdata.data();
    size_t size = fdata.size();

    std::vector<cursor::CursorFrame> frames;
    bool ok = false;

    if (cursor::isCUR(data, size)) {
        ok = cursor::decodeCUR(data, size, frames);
    } else if (cursor::isXCursor(data, size)) {
        ok = cursor::decodeXCursor(data, size, frames);
    } else if (cursor::isANI(data, size)) {
        // ANI 静态首帧（预览条缩略图场景）
        ok = cursor::decodeANI(data, size, frames);
    }

    if (!ok || frames.empty() || frames[0].images.empty()) return result;

    const auto& img = frames[0].images[0];
    if (img.rgba.empty() || img.width <= 0 || img.height <= 0) return result;

    result.pixels = std::make_shared<std::vector<uint8_t>>(img.rgba);
    result.w = img.width;
    result.h = img.height;
    result.origW = img.width;
    result.origH = img.height;
    dbgPrint("[解码] Cursor: %dx%d (%s, %zu帧)\n", img.width, img.height, path.c_str(), frames.size());
    return result;
}

// ============================================================================
// Helper: try decoding via plugin
// ============================================================================
// 多页虚拟条目路径约定: 物理路径 + "#pN"(N=0-based页号)。扩展名与路径均
// 剥后缀后路由: 带 #pN 走插件 extract_page(指定页), 无后缀走 decode_image。
// maxDim∈(0, kPluginReducedMaxDim] = 缩略图/先行档 → 优先插件 create_thumbnail
// (按目标尺寸直接光栅化, path 原样含 #pN 页键由插件自解析), 免去插件固定 DPI
// 整页光栅化 + 宿主 box-filter 二次降采样。实测(PDFium 150DPI A3 页):
// 预载每页先出 2917x4167(12M px, ~55ms)再降到 1209 — 逐页入队时整档翻页被
// 插件互斥锁串行放大数倍, 是 PDF 目录浏览慢的根因。
// 口径依据: --gen-thumb∈[32,512]、预览条 256、先行/预载 displayQuickDim
// (屏幕短边×0.8, ≤~1500)、enqueueQuickDecode 2048; 最终高清升级档
// uploadCapDim(=屏幕长边×2, ≥1024)与主链 g_maxTextureSize 恒 > 本阈值 →
// 保真度路径仍走全 DPI decode_image, 画质不变(先行图随后被替换)。
static constexpr int kPluginReducedMaxDim = 2048;
// 纯缩略图档上限(--gen-thumb 钳制 512/预览条 256): 该档不做高清升级, 无需查
// get_metadata 折算固有尺寸, 省一次文档结构解析。
static constexpr int kPluginThumbOnlyMaxDim = 512;

PixelData decodeViaPlugin(const std::string& path, const std::string& extArg,
                          int maxDim = 0) {
    PixelData result;
    std::string ext = extArg;
    std::string realPath = path;
    int page = -1;
    {
        auto hashPos = path.find("#p");
        if (hashPos != std::string::npos) {
            page = atoi(path.c_str() + hashPos + 2);
            // (#2983-R11) 只剥 "#pN" 数字段, 保留后续 "#dM" 分辨率档段(插件
            // decode_image/extract_page 自解析); 旧版 resize(hashPos) 会把
            // #pN 之后的一切连带截掉 = 高清档请求退化为默认 150DPI 档。
            size_t end = hashPos + 2;
            while (end < path.size() && path[end] >= '0' && path[end] <= '9') end++;
            realPath = path.substr(0, hashPos) + path.substr(end);
        }
        auto hashExt = ext.find('#');
        if (hashExt != std::string::npos) ext.resize(hashExt);
    }
    // Check if a file format plugin supports this extension
    extern const void* findPluginDecoder(const std::string& ext);
    auto* funcs = findPluginDecoder(ext);
    if (!funcs) return result;

    auto* ff = (const FccFileFormatPluginFuncs*)funcs;
    if (!ff->free_pixels) return result;

    // ---- 低分辨率快路径: 插件自带缩略渲染器(仅 PDF 等实现) ----
    // 输出必 ≤maxDim → 调用方 applyMaxDim 成为空操作。矢量格式无固有像素尺寸,
    // 而高清升级链(main_dx11/image_ops: tex.downsampled && orig>w 才补解)依赖
    // "真实等效原始尺寸" → 非缩略档(maxDim>512)时用 get_metadata 的矢量页面
    // pt×dpi 折算 orig 并置 downsampled=true, 保证最终仍按 uploadCapDim/全 DPI
    // 补一次保真解码; 纯缩略档不必查 metadata(预览条/Explorer 不做升级)。
    // (#2983-R11) 含 "#dM" 分辨率档段的请求不走缩略快路径(插件缩略渲染器
    // 不解析该段会按自身默认档渲染, 忽略目标 M) — 落到 extract_page/
    // decode_image(插件已支持 #dM 自解析按档光栅化)。
    const bool hasResTag = path.find("#d") != std::string::npos;
    if (!hasResTag && maxDim > 0 && maxDim <= kPluginReducedMaxDim && ff->create_thumbnail) {
        uint8_t* tpx = nullptr;
        int tw = 0, th = 0;
        if (ff->create_thumbnail(path.c_str(), &tpx, &tw, &th, maxDim) && tpx &&
            tw > 0 && th > 0) {
            result.pixels = std::make_shared<std::vector<uint8_t>>(
                tpx, tpx + (size_t)tw * th * 4);
            result.w = tw;
            result.h = th;
            result.origW = tw;
            result.origH = th;
            ff->free_pixels(tpx);
            if (maxDim > kPluginThumbOnlyMaxDim && ff->get_metadata) {
                char meta[512] = {};
                if (ff->get_metadata(path.c_str(), meta, sizeof(meta))) {
                    auto numAt = [&](const char* key) -> double {
                        const char* p = strstr(meta, key);
                        return p ? atof(p + strlen(key)) : 0.0;
                    };
                    double wPt = numAt("\"widthPt\":");
                    double hPt = numAt("\"heightPt\":");
                    double dpi = numAt("\"dpi\":");
                    if (wPt > 0.0 && hPt > 0.0 && dpi > 0.0) {
                        int iw = (int)(wPt * dpi / 72.0 + 0.5);
                        int ih = (int)(hPt * dpi / 72.0 + 0.5);
                        if (iw > tw || ih > th) {
                            result.origW = iw;
                            result.origH = ih;
                            result.downsampled = true;
                        }
                    }
                }
            }
            dbgPrint("[解码] Plugin thumb %dx%d (maxDim=%d, orig %dx%d%s) (%s)\n",
                     tw, th, maxDim, result.origW, result.origH,
                     result.downsampled ? ", 待高清升级" : "", realPath.c_str());
            return result;
        }
    }

    uint8_t* pixels = nullptr;
    int w = 0, h = 0, origW = 0, origH = 0;
    if (page >= 0 && ff->extract_page) {
        // 多页虚拟条目: 插件按页提取(extract_page 输出即原始尺寸)
        if (!ff->extract_page(realPath.c_str(), page, &pixels, &w, &h) || !pixels)
            return result;
        origW = w > 0 ? w : 0;
        origH = h > 0 ? h : 0;
        dbgPrint("[解码] Plugin page %d: %dx%d (%s)\n", page, w, h, realPath.c_str());
    } else {
        if (!ff->decode_image || !ff->decode_image(realPath.c_str(), &pixels, &w, &h, &origW, &origH) || !pixels) {
            return result;
        }
    }
    result.pixels = std::make_shared<std::vector<uint8_t>>(pixels, pixels + (size_t)w * h * 4);
    result.w = w;
    result.h = h;
    result.origW = origW > 0 ? origW : w;
    result.origH = origH > 0 ? origH : h;
    ff->free_pixels(pixels);
    if (page < 0)
        dbgPrint("[解码] Plugin: %dx%d (%s)\n", w, h, realPath.c_str());
    return result;
}

// Box-filter 降采样到 maxDim（最长边）
static PixelData applyMaxDim(PixelData pd, int maxDim) {
    if (!pd.pixels || maxDim <= 0 || (pd.w <= maxDim && pd.h <= maxDim))
        return pd;
    if (pd.origW <= 0) pd.origW = pd.w;
    if (pd.origH <= 0) pd.origH = pd.h;

    double scale = std::min((double)maxDim / pd.w, (double)maxDim / pd.h);
    int targetW = (int)(pd.w * scale);
    int targetH = (int)(pd.h * scale);
    if (targetW < 1) targetW = 1;
    if (targetH < 1) targetH = 1;

    auto out = std::make_shared<std::vector<uint8_t>>((size_t)targetW * targetH * 4);
    const uint8_t* src = pd.pixels->data();
    const int w = pd.w, h = pd.h;
    for (int dy = 0; dy < targetH; dy++) {
        int srcY0 = (int)((double)dy / scale);
        int srcY1 = (int)((double)(dy + 1) / scale);
        if (srcY1 > h) srcY1 = h;
        if (srcY0 >= h) srcY0 = h - 1;
        for (int dx = 0; dx < targetW; dx++) {
            int srcX0 = (int)((double)dx / scale);
            int srcX1 = (int)((double)(dx + 1) / scale);
            if (srcX1 > w) srcX1 = w;
            if (srcX0 >= w) srcX0 = w - 1;
            long long r = 0, g = 0, b = 0, a = 0;
            int cnt = 0;
            for (int sy = srcY0; sy < srcY1; sy++) {
                for (int sx = srcX0; sx < srcX1; sx++) {
                    const uint8_t* p = src + ((size_t)sy * w + sx) * 4;
                    r += p[0]; g += p[1]; b += p[2]; a += p[3];
                    cnt++;
                }
            }
            if (cnt == 0) cnt = 1;
            uint8_t* q = out->data() + ((size_t)dy * targetW + dx) * 4;
            q[0] = (uint8_t)(r / cnt);
            q[1] = (uint8_t)(g / cnt);
            q[2] = (uint8_t)(b / cnt);
            q[3] = (uint8_t)(a / cnt);
        }
    }
    pd.pixels = out;
    pd.w = targetW;
    pd.h = targetH;
    pd.downsampled = true;
    return pd;
}

// ============================================================================
// decodeMemory — 从内存字节解码（无文件路径；音乐内嵌封面等场景）
// 优先级: FCP 容器 → libwebp → stb_image → WIC(系统编解码器) → RAW(LibRaw)
// 与 decodeImageData(插件旧私有实现) 的层级顺序保持一致，行为完全对齐：
// stb 覆盖 JPEG/PNG/BMP/GIF/PSD/TGA/HDR/PNM/PIC；libwebp 覆盖 WebP（不依赖
// 系统编解码器）；WIC 兜底 TIFF/HEIF/ICO 等系统编解码器格式。
// ============================================================================
PixelData decodeMemory(const uint8_t* data, size_t size, int maxDim) {
    PixelData result;
    if (!data || size == 0) return result;

    // 1. FCP 容器 (fcc 多层格式, ZIP: mimetype=image/x-fcp) → 图层合成
    // (静态显示只需首帧, 动画播放由FcpAnimPlayer渐进解码全帧)
    {
        fcp::FcpDocument doc;
        if (fcp::parseFcp(data, size, doc, true)) {
            std::vector<uint8_t> composited;
            // 内存解码无图层缓存登记(看图侧GPU逐层起效按path命中), 故CPU效果直接起效(#2790)
            if (fcp::compositeFcp(doc, composited, true)) {
                result.pixels = std::make_shared<std::vector<uint8_t>>(std::move(composited));
                result.w = doc.canvasW;
                result.h = doc.canvasH;
                result.origW = doc.canvasW;
                result.origH = doc.canvasH;
                return applyMaxDim(std::move(result), maxDim);
            }
        }
    }

    // 2. libwebp (WebP — 不依赖系统编解码器; 须在 stb 前探测,
    //    stb 不支持 WebP 会直接失败, 但为避免误判先做显式 WebP 探测)
    {
        int w = 0, h = 0;
        if (WebPGetInfo(data, size, &w, &h) && w > 0 && h > 0) {
            uint8_t* px = WebPDecodeRGBA(data, size, &w, &h);
            if (px) {
                result.pixels = std::make_shared<std::vector<uint8_t>>(px, px + (size_t)w * h * 4);
                WebPFree(px);
                result.w = w;
                result.h = h;
                result.origW = w;
                result.origH = h;
                return applyMaxDim(std::move(result), maxDim);
            }
        }
    }

    // 2.5 AVIF (libavif + libaom, 不依赖系统编解码器; ftyp+avif/avis 品牌)
    {
        PixelData r = decodeAVIFFromMemory(data, size);
        if (r.pixels) {
            dbgPrint("[解码] AVIF(memory): %dx%d\n", r.w, r.h);
            return applyMaxDim(std::move(r), maxDim);
        }
    }

    // 2.6 WebM(AV1) (mkvparser+libaom 首帧 → 静态显示; 动画由mpv)
    {
        PixelData r = decodeWebMFirstFrameFromMemory(data, size);
        if (r.pixels) {
            dbgPrint("[解码] WebM(memory): %dx%d\n", r.w, r.h);
            return applyMaxDim(std::move(r), maxDim);
        }
    }

    // 2.7 PSD/PSB (psd_sdk — 优先于stb: 16/32位深、灰度/CMYK、无内嵌合成图、PSB大文档)
    if (psdc::isPsdData(data, size)) {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        if (psdc::decodePsdRGBA(data, size, rgba, w, h)) {
            result.pixels = std::make_shared<std::vector<uint8_t>>(std::move(rgba));
            result.w = w;
            result.h = h;
            result.origW = w;
            result.origH = h;
            dbgPrint("[解码] PSD(memory): %dx%d\n", w, h);
            return applyMaxDim(std::move(result), maxDim);
        }
    }

    // 3. stb_image (JPEG, PNG, BMP, GIF, PSD, TGA, HDR, PNM, PIC)
    {
        int w = 0, h = 0, ch = 0;
        unsigned char* px = stbi_load_from_memory(data, (int)size, &w, &h, &ch, 4);
        if (px) {
            result.pixels = std::make_shared<std::vector<uint8_t>>(px, px + (size_t)w * h * 4);
            stbi_image_free(px);
            result.w = w;
            result.h = h;
            result.origW = w;
            result.origH = h;
            return applyMaxDim(std::move(result), maxDim);
        }
    }

    // 4. WIC (TIFF, HEIF, ICO — 依赖系统编解码器)
#ifdef _WIN32
    {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        if (decodeWICFromMemory(data, size, rgba, w, h)) {
            result.pixels = std::make_shared<std::vector<uint8_t>>(std::move(rgba));
            result.w = w;
            result.h = h;
            result.origW = w;
            result.origH = h;
            return applyMaxDim(std::move(result), maxDim);
        }
    }
#endif

    // 5. RAW (LibRaw 按内容识别 — 前面格式均未命中时的兜底)
    {
        PixelData r = decodeRawFromMemory(data, size, maxDim);
        if (r.pixels) {
            dbgPrint("[解码] RAW(memory): %dx%d\n", r.w, r.h);
            return applyMaxDim(std::move(r), maxDim);
        }
    }

    return result;
}

// ============================================================================
// decodeFileDownsampled — 带尺寸上限的解码
// fcpGen: (#3045④) >0时fcp解析逐层检查代数, 落代即中止(调用方丢弃结果)
// ============================================================================
PixelData decodeFileDownsampled(const std::string& path, int maxDim, bool fcpEffects,
                                uint64_t fcpGen) {
    PixelData result;

    // 内嵌图片由 loadTextureSync 直接从内存处理，不走文件解码
    if (path.substr(0, 10) == "embedded:/")
        return result;

    // (#3002风主令) 多页虚拟条目: source = 物理路径 + "#pN"。文件IO/扩展名分派一律
    // 用剥离后的物理路径; 页号交 FCP 逐页解码(归属其他页的层连像素都不解压),
    // 图层缓存仍以完整 source 为键(逐页独立条目, 与 renderer 侧取用同键)。
    std::string physPath;
    int page = -1;
    splitSourcePageKey(path, physPath, page);

    fs::path fp = utf8ToPath(physPath);
    // 音视频不是可解码图: 禁止整文件读入。
    // 视频缩略图由 thumbWorker → libmpv vp_video_thumbnail，不经过此函数。
    if (ImageList::isMusicFile(fp) || ImageList::isVideoFile(fp))
        return result;
    // 3D模型(.fbx/.glb/.gltf): 非图片, 主链走loadFbxScene; 若落入此函数
    // 会一路坠入WIC系统解码器探测黑洞(实测对glb不返回>7s, 白占线程)。
    if (ImageList::isFbxFile(fp))
        return result;

    std::string ext = fp.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

    // SVG/ICO/PCX/WIC：先完整解码，再强制 maxDim（缩略图绝不能留下全分辨率 RGBA）
    if (ext == ".svg") {
        result = decodeSVG(path);
        result.origW = result.w;
        result.origH = result.h;
        return applyMaxDim(std::move(result), maxDim);
    }
#ifdef _WIN32
    if (ext == ".ico") {
        result = decodeICO(path);
        result.origW = result.w;
        result.origH = result.h;
        return applyMaxDim(std::move(result), maxDim);
    }
#endif
    if (ext == ".pcx") {
        PixelData r = decodePCX(path);
        if (r.pixels) {
            r.origW = r.w;
            r.origH = r.h;
            return applyMaxDim(std::move(r), maxDim);
        }
    }
    // Cursor: .cur / .ani / .xcur — 首帧 RGBA
    if (ext == ".cur" || ext == ".ani" || ext == ".xcur") {
        PixelData r = decodeCursor(path);
        if (r.pixels) {
            return applyMaxDim(std::move(r), maxDim);
        }
    }
    // WebP: libwebp 解码（不依赖 WIC 编解码器）
    if (ext == ".webp") {
        PixelData r = decodeWebP(path);
        if (r.pixels) {
            return applyMaxDim(std::move(r), maxDim);
        }
    }
    // AVIF: libavif+libaom 解码（不依赖 WIC/系统 AV1 扩展）
    if (ext == ".avif") {
        auto fdata_avif = readFileBytes(physPath);
        PixelData r = decodeAVIFFromMemory(fdata_avif.data(), fdata_avif.size());
        if (r.pixels) {
            dbgPrint("[解码] AVIF: %dx%d (%s)\n", r.w, r.h, path.c_str());
            return applyMaxDim(std::move(r), maxDim);
        }
    }
    // PSD/PSB: psd_sdk 解码(优于stb: 16/32位深、灰度/CMYK、无内嵌合成图时图层合成、PSB)
    if (ext == ".psd" || ext == ".psb") {
        auto fdata_psd = readFileBytes(path);
        if (!fdata_psd.empty() && psdc::isPsdData(fdata_psd.data(), fdata_psd.size())) {
            std::vector<uint8_t> rgba;
            int w = 0, h = 0;
            if (psdc::decodePsdRGBA(fdata_psd.data(), fdata_psd.size(), rgba, w, h)) {
                result.pixels = std::make_shared<std::vector<uint8_t>>(std::move(rgba));
                result.w = w;
                result.h = h;
                result.origW = w;
                result.origH = h;
                dbgPrint("[解码] PSD: %dx%d (%s)\n", w, h, path.c_str());
                return applyMaxDim(std::move(result), maxDim);
            }
        }
        // psd_sdk失败 → 落到下方stb/WIC通用路径兜底
    }
    // RAW: LibRaw 数码底片解码（maxDim 传入启用 half_size 缩略图加速）
    if (isRawExt(ext)) {
        PixelData r = decodeRawFile(path, maxDim);
        if (r.pixels) {
            dbgPrint("[解码] RAW: %dx%d (原 %dx%d) (%s)\n", r.w, r.h,
                     r.origW, r.origH, path.c_str());
            return applyMaxDim(std::move(r), maxDim);
        }
    }
    // OpenRaster (.ora): ZIP包, 提取 mergedimage.png 解码
    // fcc自身保存的ora不含mergedimage.png(省空间), 需从stack.xml合成图层
    if (ext == ".ora" || ext == ".fcc") {
        // (#3045④) mmap零拷贝优先: 数百MB大档条目按需换页(部分条目I/O,
        // pageFilter跳页不触盘), 失败回退 readFileBytes 全量读入
        MappedFile fdataMap;
        std::vector<uint8_t> fdata_fallback;
        const uint8_t* fdata_ptr = nullptr;
        size_t fdata_size = 0;
        if (fdataMap.open(physPath) && fdataMap.ok() && fdataMap.size() > 0) {
            fdata_ptr = fdataMap.data();
            fdata_size = fdataMap.size();
        } else {
            fdata_fallback = readFileBytes(physPath);
            if (fdata_fallback.empty()) return result;
            fdata_ptr = fdata_fallback.data();
            fdata_size = fdata_fallback.size();
        }
        // FCP 格式: mimetype=image/x-fcp, 图层为webp/png, 走专用合成器
        // (静态显示只需首帧, 动画播放由FcpAnimPlayer渐进解码全帧)
        if (ext == ".fcc") {
            fcp::FcpDocument doc;
            // (#3002) page>=0 = 逐页条目 → 只解析该页+公共层
            if (fcp::parseFcp(fdata_ptr, fdata_size, doc, true, false, page,
                                physPath,      // (#3038) 加密条目按会话路径解密
                                fcpGen)) {     // (#3045④) 落代中止(视图切换)
                std::vector<uint8_t> composited;
                // fcpEffects: 缩略图/封面等无GPU产出需CPU效果链起效(#2790);
                // 看图侧=false(原始像素, GPU逐层起效 #2746)
                if (fcp::compositeFcp(doc, composited, fcpEffects)) {
                    // 图层原始像素+未应用调色参数数值登记(#2746):
                    // 看图侧渲染主线程用它们走GPU shader逐层起效(合成不做效果计算)
                    fcp::cacheFcpLayers(path, doc);
                    result.pixels = std::make_shared<std::vector<uint8_t>>(std::move(composited));
                    result.w = doc.canvasW; result.h = doc.canvasH;
                    result.origW = doc.canvasW; result.origH = doc.canvasH;
                    return applyMaxDim(std::move(result), maxDim);
                }
            }
            // fcp是fcc自有格式, 专用解析失败=文件损坏(如层数据无效),
            // (#3045④) 落代中止(视图切换)≠损坏: 静默退出, 不刷损坏日志
            if (fcpGen != 0 && fcpGen < fcp::fcpParseGenCurrent()) {
                dbgPrint("[解码] (#3045) fcp解析中止(已切走): %s\n", path.c_str());
                return result;
            }
            // .fcc 损坏 = 格式错误: 直接失败(loadFailed跳过), 不走下方ora容错 —
            // 宽松ora合成器会产出1x1空画布"成功"→用户看到"切换不显示"
            dbgPrint("[解码] fcp文件损坏, 解码失败: %s\n", path.c_str());
            return result;
        }
        auto entries = zipReadEntries(fdata_ptr, fdata_size);
        // 注: FCP 走上方专用解析器, 不会到这; ora 无 mergedimage.png 时合成图层
        int idx = zipFindFile(entries, "mergedimage.png");
        if (idx < 0) { // 尝试带路径前缀
            for (size_t i = 0; i < entries.size(); i++) {
                if (entries[i].name.find("mergedimage.png") != std::string::npos) { idx = (int)i; break; }
            }
        }
        if (idx >= 0) {
            // 有mergedimage.png, 直接解码
            auto pngBuf = zipExtractFile(fdata_ptr, fdata_size, entries[idx]);
            if (!pngBuf.empty()) {
                int w2 = 0, h2 = 0, ch2 = 0;
                unsigned char* rgba = stbi_load_from_memory(pngBuf.data(), (int)pngBuf.size(), &w2, &h2, &ch2, 4);
                if (rgba) {
                    auto pd = std::make_shared<std::vector<uint8_t>>(rgba, rgba + (size_t)w2 * h2 * 4);
                    stbi_image_free(rgba);
                    result.pixels = pd;
                    result.w = w2; result.h = h2;
                    result.origW = w2; result.origH = h2;
                    return applyMaxDim(std::move(result), maxDim);
                }
            }
        }
        // (#2790) 无mergedimage.png 且要求效果起效: 走 parseOraOrFcp + compositeFcp(带效果)。
        // fcc 自身保存的 ora 带 fcc_adjust/fcc_adjust_mask/fcc_curves 属性, 下面的
        // 手工合成器不读这些属性 → 缩略图缺调光调色/滤镜/美颜(与.fcc同缺陷)
        if (fcpEffects) {
            fcp::FcpDocument oraDoc;
            if (fcp::parseOraOrFcp(fdata_ptr, fdata_size, oraDoc,
                                    physPath)) {   // (#3038) 加密条目按会话路径解密
                std::vector<uint8_t> oraComp;
                if (fcp::compositeFcp(oraDoc, oraComp, true)) {
                    result.pixels = std::make_shared<std::vector<uint8_t>>(std::move(oraComp));
                    result.w = oraDoc.canvasW; result.h = oraDoc.canvasH;
                    result.origW = oraDoc.canvasW; result.origH = oraDoc.canvasH;
                    dbgPrint("[解码] ora(带效果合成): %dx%d (%s)\n", result.w, result.h, path.c_str());
                    return applyMaxDim(std::move(result), maxDim);
                }
            }
        }

        // 没有mergedimage.png, 从stack.xml解析图层并合成
        int sIdx = zipFindFile(entries, "stack.xml");
        if (sIdx >= 0) {
            auto xmlData = zipExtractFile(fdata_ptr, fdata_size, entries[sIdx]);
            std::string stackXml(xmlData.begin(), xmlData.end());
            // 解析画布尺寸
            int canvasW = 0, canvasH = 0;
            {
                auto pos = stackXml.find("w=\"");
                if (pos != std::string::npos) canvasW = std::atoi(stackXml.c_str() + pos + 3);
                pos = stackXml.find("h=\"");
                if (pos != std::string::npos) canvasH = std::atoi(stackXml.c_str() + pos + 3);
            }
            if (canvasW > 0 && canvasH > 0) {
                // 收集所有图层信息(第一遍), 用于检测图层顺序
                struct OraLayerInfo {
                    std::string src;
                    int offX, offY;
                    float opacity;
                    bool visible;
                    bool isMask;
                    bool isCurve;
                    int lw, lh; // PNG尺寸
                };
                std::vector<OraLayerInfo> oraLayers;
                size_t searchPos = 0;
                while (true) {
                    auto layerPos = stackXml.find("<layer", searchPos);
                    if (layerPos == std::string::npos) break;
                    auto layerEnd = stackXml.find("/>", layerPos);
                    if (layerEnd == std::string::npos) break;
                    std::string layerTag = stackXml.substr(layerPos, layerEnd - layerPos + 2);
                    searchPos = layerEnd + 2;

                    OraLayerInfo info;
                    info.offX = 0; info.offY = 0;
                    info.opacity = 1.f;
                    info.visible = true;
                    info.isMask = (layerTag.find("fcc_type=\"mask\"") != std::string::npos);
                    info.isCurve = (layerTag.find("fcc_type=\"curve\"") != std::string::npos);
                    info.lw = 0; info.lh = 0;
                    // 提取src
                    auto srcPos = layerTag.find("src=\"");
                    if (srcPos != std::string::npos) {
                        auto srcEnd = layerTag.find('"', srcPos + 5);
                        info.src = layerTag.substr(srcPos + 5, srcEnd - srcPos - 5);
                    }
                    // 提取opacity
                    auto opPos = layerTag.find("opacity=\"");
                    if (opPos != std::string::npos) info.opacity = (float)std::atof(layerTag.c_str() + opPos + 9);
                    // 提取visibility
                    if (layerTag.find("visibility=\"hidden\"") != std::string::npos) info.visible = false;
                    // 提取x,y offset
                    // 提取x,y offset (边界限定: 防止 y=" 误匹配 opacity="..." 尾部)
                    {
                        auto xPos = layerTag.find(" x=\"");
                        if (xPos == std::string::npos) xPos = layerTag.find("<x=\"");
                        if (xPos != std::string::npos) info.offX = std::atoi(layerTag.c_str() + xPos + 4);
                        auto yPos = layerTag.find(" y=\"");
                        if (yPos == std::string::npos) yPos = layerTag.find("<y=\"");
                        if (yPos != std::string::npos) info.offY = std::atoi(layerTag.c_str() + yPos + 4);
                        // (#3046) offset偏移折算进有效摆放(单遍合成=编辑器同口径)
                        float fox = 0.f, foy = 0.f;
                        if (compat::parseFccOffAttrs(layerTag, fox, foy)) {
                            info.offX += (int)std::lroundf(fox);
                            info.offY += (int)std::lroundf(foy);
                        }
                    }
                    // 读取PNG尺寸(不解码像素)
                    if (!info.src.empty()) {
                        int fi2 = zipFindFile(entries, info.src);
                        if (fi2 >= 0) {
                            auto pngBuf2 = zipExtractFile(fdata_ptr, fdata_size, entries[fi2]);
                            if (!pngBuf2.empty())
                                stbi_info_from_memory(pngBuf2.data(), (int)pngBuf2.size(), &info.lw, &info.lh, nullptr);
                        }
                    }
                    oraLayers.push_back(std::move(info));
                }
                // 检测是否为第三方工具(Krita等)保存的ORA:
                // Krita使用TOP-DOWN图层顺序(第一个=最顶层), 与OpenRaster规范相反(第一个=最底层)
                // fcc自身保存的ORA使用bottom-up顺序且每层尺寸=画布尺寸
                // 检测: 存在尺寸≠画布尺寸的图层 = Krita格式, 需要反转图层顺序
                bool isKritaFormat = false;
                for (auto& li : oraLayers) {
                    if (li.lw > 0 && li.lh > 0 && (li.lw != canvasW || li.lh != canvasH)) {
                        isKritaFormat = true; break;
                    }
                }
                if (isKritaFormat)
                    std::reverse(oraLayers.begin(), oraLayers.end());

                // 单遍合成: 按图层顺序从下到上, 与editor.cpp compositeLayers语义一致
                // normal图层alpha合成; 蒙版层只限编辑范围不产生像素输出(跳过),
                // curve图层跳过
                std::vector<uint8_t> composited((size_t)canvasW * canvasH * 4, 0);
                for (auto& info : oraLayers) {
                    if (!info.visible || info.src.empty() || info.isCurve) continue;
                    if (info.isMask) continue;   // (#2734语义纠正) 蒙版层不参与输出像素
                    int fi = zipFindFile(entries, info.src);
                    if (fi < 0) continue;
                    auto pngBuf = zipExtractFile(fdata_ptr, fdata_size, entries[fi]);
                    if (pngBuf.empty()) continue;
                    int lw = 0, lh = 0;
                    std::vector<uint8_t> rgbaVec;
                    // 统一解码: PNG→stb, WebP→libwebp (FCP图层数据可能是webp)
                    int srcComp = 0;
                    unsigned char* rgba = nullptr;
                    if (fcp::decodeLayerRGBA(pngBuf.data(), pngBuf.size(), lw, lh, rgbaVec, &srcComp)) {
                        rgba = rgbaVec.data();
                    }
                    if (!rgba || lw <= 0 || lh <= 0) continue;
                    // normal图层: 非预乘Alpha合成 (与editor.cpp compositeLayers一致)
                    for (int y = 0; y < lh && y + info.offY < canvasH; y++) {
                        if (y + info.offY < 0) continue;
                        for (int x = 0; x < lw && x + info.offX < canvasW; x++) {
                            if (x + info.offX < 0) continue;
                            int si = (y * lw + x) * 4;
                            int di = ((y + info.offY) * canvasW + (x + info.offX)) * 4;
                            float sa = (rgba[si+3] / 255.f) * info.opacity;
                            if (sa <= 0.f) continue;
                            float da = composited[di+3] / 255.f;
                            float outA = sa + da * (1.f - sa);
                            if (outA < 1e-6f) continue;
                            float invOutA = 1.f / outA;
                            for (int c = 0; c < 3; c++) {
                                float s = rgba[si+c] / 255.f;
                                float d = composited[di+c] / 255.f;
                                composited[di+c] = (uint8_t)std::clamp((s*sa + d*da*(1.f-sa)) * invOutA * 255.f, 0.f, 255.f);
                            }
                            composited[di+3] = (uint8_t)std::clamp(outA * 255.f, 0.f, 255.f);
                        }
                    }

                }
                result.pixels = std::make_shared<std::vector<uint8_t>>(std::move(composited));
                result.w = canvasW; result.h = canvasH;
                result.origW = canvasW; result.origH = canvasH;
                return applyMaxDim(std::move(result), maxDim);
            }
        }
        return result;
    }
#ifdef _WIN32
    if (ext == ".tiff" || ext == ".tif") {
        PixelData r = decodeViaWIC(path);
        if (r.pixels) {
            r.origW = r.w;
            r.origH = r.h;
            return applyMaxDim(std::move(r), maxDim);
        }
    }
    // JPEG: 优先 WIC DCT 级缩放(#2567) — 大图(80MP)hi-res 升级从 stb 全量
    // 解码(~580ms + 323MB 峰值) 变为 DCT 1/2(5606)+box(4096), 快约 5 倍且
    // 内存减半; 原图在 maxDim 内时走全分辨率 WIC 分支(SIMD 快于 stb)。
    if ((ext == ".jpg" || ext == ".jpeg") && maxDim > 0) {
        PixelData r = decodeViaWICQuick(path, maxDim);
        if (r.pixels && r.w > 0 && r.h > 0) return r;
        dbgPrint("[解码] WIC DCT失败, 回退stb box-filter maxDim=%d (%s)\n",
                 maxDim, path.c_str());
    }
#endif

    // Try plugin-based decoder first (v4)
    result = decodeViaPlugin(path, ext, maxDim);
    if (result.pixels)
        return applyMaxDim(std::move(result), maxDim);

    auto fdata = readFileBytes(path);
    if (fdata.empty()) return result;

    // 先探测原始尺寸（用于追踪 origW/origH）
    int probedW = 0, probedH = 0, probedCh = 0;
    stbi_info_from_memory(fdata.data(), (int)fdata.size(), &probedW, &probedH, &probedCh);

    // ====== 内存预算预检 ======
    // stb_image 解码会一次性分配 origW*origH*4 字节，大图可能撑爆内存。
    // 如果探测到的全分辨率 RGBA 字节数超过可用预算，按预算钳制 maxDim。
    // 注意：此处只钳制 maxDim，不阻止 stb 解码本身——若原图 ≤ maxDim 但仍超预算，
    // stb 仍会全分辨率解码。这种情况极少见（仅当 maxDim 已经被人为设很大）。
    if (probedW > 0 && probedH > 0) {
        size_t budget = getAvailableImageBudget();
        int clamped = clampMaxDimByBudget(probedW, probedH, maxDim, budget);
        if (clamped < maxDim) {
            dbgPrint("[解码] 预算钳制: maxDim %d -> %d (orig %dx%d, budget %.1f MB)\n",
                     maxDim, clamped, probedW, probedH, (double)budget / (1024.0 * 1024.0));
            maxDim = clamped;
        }
    }

    int w = 0, h = 0;
    unsigned char* rgbaData = nullptr;
    bool mustFreeStbi = false;
    bool didDownsample = false;

    // stb_image 解码（始终请求 RGBA；含 GIF 首帧）
    {
        int ch;
        rgbaData = stbi_load_from_memory(fdata.data(), (int)fdata.size(), &w, &h, &ch, 4);
        mustFreeStbi = rgbaData != nullptr;
    }

#ifdef _WIN32
    // stb 失败时再试 WIC（扩展名未识别的 WebP/TIFF 等）
    if (!rgbaData) {
        std::vector<uint8_t> rgba;
        int ww = 0, hh = 0;
        if (decodeWICFromMemory(fdata.data(), fdata.size(), rgba, ww, hh)) {
            rgbaData = (unsigned char*)malloc(rgba.size());
            if (rgbaData) {
                memcpy(rgbaData, rgba.data(), rgba.size());
                w = ww; h = hh;
                mustFreeStbi = false;
                if (probedW <= 0) { probedW = ww; probedH = hh; }
            }
        }
    }
#endif

    // 降采样：如果图像尺寸超过 maxDim，用 box-filter 缩小
    // maxDim<=0 = 不降采样（保持原始分辨率，编辑器加载/保存不允许改变分辨率）
    if (rgbaData && maxDim > 0 && (w > maxDim || h > maxDim)) {
        double scale = std::min((double)maxDim / w, (double)maxDim / h);
        int targetW = (int)(w * scale);
        int targetH = (int)(h * scale);
        if (targetW < 1) targetW = 1;
        if (targetH < 1) targetH = 1;

        unsigned char* downscaled = (unsigned char*)malloc((size_t)targetW * targetH * 4);
        if (downscaled) {
            // Box-filter（区域平均），适合缩小降采样
            for (int dy = 0; dy < targetH; dy++) {
                int srcY0 = (int)((double)dy / scale);
                int srcY1 = (int)((double)(dy + 1) / scale);
                if (srcY1 > h) srcY1 = h;
                if (srcY0 >= h) srcY0 = h - 1;
                for (int dx = 0; dx < targetW; dx++) {
                    int srcX0 = (int)((double)dx / scale);
                    int srcX1 = (int)((double)(dx + 1) / scale);
                    if (srcX1 > w) srcX1 = w;
                    if (srcX0 >= w) srcX0 = w - 1;
                    // 平均 srcX0..srcX1-1 × srcY0..srcY1-1
                    long long r = 0, g = 0, b = 0, a = 0;
                    int cnt = 0;
                    for (int sy = srcY0; sy < srcY1; sy++) {
                        for (int sx = srcX0; sx < srcX1; sx++) {
                            const unsigned char* p = rgbaData + (sy * w + sx) * 4;
                            r += p[0]; g += p[1]; b += p[2]; a += p[3];
                            cnt++;
                        }
                    }
                    if (cnt == 0) cnt = 1;
                    unsigned char* q = downscaled + (dy * targetW + dx) * 4;
                    q[0] = (unsigned char)(r / cnt);
                    q[1] = (unsigned char)(g / cnt);
                    q[2] = (unsigned char)(b / cnt);
                    q[3] = (unsigned char)(a / cnt);
                }
            }
            // 释放原始数据，用降采样后的替换
            if (mustFreeStbi) stbi_image_free(rgbaData);
            else free(rgbaData);
            rgbaData = downscaled;
            mustFreeStbi = false;
            w = targetW;
            h = targetH;
            didDownsample = true;
            dbgPrint("[解码] 降采样 -> %dx%d (%s)\n", w, h, path.c_str());
        }
    }
    if (!rgbaData) return result;

    result.pixels = std::make_shared<std::vector<uint8_t>>(rgbaData, rgbaData + (size_t)w * h * 4);
    result.w = w;
    result.h = h;
    // 原始尺寸：优先使用 stbi_info 探测值，否则使用解码尺寸
    result.origW = (probedW > 0) ? probedW : w;
    result.origH = (probedH > 0) ? probedH : h;
    result.downsampled = didDownsample;
    if (mustFreeStbi) stbi_image_free(rgbaData);
    else free(rgbaData);
    return result;
}

// ============================================================================
// decodeFile — 完整解码（无降采样）
// ============================================================================
PixelData decodeFile(const std::string& path) {
    PixelData result;
    // (#3002) 多页虚拟条目 source 带 "#pN" 页键: 扩展名分派/文件IO一律用物理路径,
    // 逐页合成经 decodeFileDownsampled(原 source, 内部按页过滤)。
    std::string physPath;
    int page = -1;
    splitSourcePageKey(path, physPath, page);
    fs::path fp = utf8ToPath(physPath);
    std::string ext = fp.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

    if (ext == ".svg") {
        result = decodeSVG(path);
        result.origW = result.w;
        result.origH = result.h;
        return result;
    }
#ifdef _WIN32
    if (ext == ".ico") {
        result = decodeICO(path);
        result.origW = result.w;
        result.origH = result.h;
        return result;
    }
#endif
    if (ext == ".pcx") {
        PixelData r = decodePCX(path);
        if (r.pixels) {
            r.origW = r.w;
            r.origH = r.h;
            return r;
        }
    }
    // Cursor: .cur / .ani / .xcur — 首帧 RGBA
    if (ext == ".cur" || ext == ".ani" || ext == ".xcur") {
        PixelData r = decodeCursor(path);
        if (r.pixels) {
            return r;
        }
    }
    // WebP: libwebp 解码（不依赖 WIC 编解码器）
    if (ext == ".webp") {
        PixelData r = decodeWebP(path);
        if (r.pixels) {
            return r;
        }
    }
    // AVIF: libavif+libaom 解码
    if (ext == ".avif") {
        auto fdata_avif = readFileBytes(path);
        PixelData r = decodeAVIFFromMemory(fdata_avif.data(), fdata_avif.size());
        if (r.pixels) return r;
    }
    // RAW: LibRaw 数码底片解码(CR3/NEF/ARW/DNG/RAF...)
    if (isRawExt(ext)) {
        PixelData r = decodeRawFile(path);
        if (r.pixels) return r;
    }
    // OpenRaster (.ora): 与decodeFileDownsampled相同的合成逻辑
    if (ext == ".ora" || ext == ".fcc") {
        PixelData r = decodeFileDownsampled(path, 0);
        if (r.pixels) return r;
    }
    // PSD/PSB: 与decodeFileDownsampled相同的psd_sdk解码逻辑(stb兜底)
    if (ext == ".psd" || ext == ".psb") {
        PixelData r = decodeFileDownsampled(path, 0);
        if (r.pixels) return r;
    }
#ifdef _WIN32
    if (ext == ".tiff" || ext == ".tif") {
        PixelData r = decodeViaWIC(path);
        if (r.pixels) {
            r.origW = r.w;
            r.origH = r.h;
            return r;
        }
    }
#endif

    // Try plugin-based decoder first (v4)
    result = decodeViaPlugin(path, ext);
    if (result.pixels) return result;

    auto fdata = readFileBytes(path);
    if (fdata.empty()) return result;

    int w = 0, h = 0;
    unsigned char* rgbaData = nullptr;
    bool mustFreeStbi = false;

    {
        int ch;
        rgbaData = stbi_load_from_memory(fdata.data(), (int)fdata.size(), &w, &h, &ch, 4);
        mustFreeStbi = rgbaData != nullptr;
        if (rgbaData) dbgPrint("[解码] stb: %dx%d (%s)\n", w, h, path.c_str());
    }
#ifdef _WIN32
    if (!rgbaData) {
        std::vector<uint8_t> rgba;
        int ww = 0, hh = 0;
        if (decodeWICFromMemory(fdata.data(), fdata.size(), rgba, ww, hh)) {
            result.pixels = std::make_shared<std::vector<uint8_t>>(std::move(rgba));
            result.w = ww;
            result.h = hh;
            result.origW = ww;
            result.origH = hh;
            dbgPrint("[解码] WIC: %dx%d (%s)\n", ww, hh, path.c_str());
            return result;
        }
    }
#endif
    if (!rgbaData) return result;

    result.pixels = std::make_shared<std::vector<uint8_t>>(rgbaData, rgbaData + (size_t)w * h * 4);
    result.w = w;
    result.h = h;
    result.origW = w;
    result.origH = h;

    if (mustFreeStbi) stbi_image_free(rgbaData);
    else free(rgbaData);
    return result;
}

// ============================================================================
// decodeFileQuick — 渐进式加载首屏：快速生成屏幕尺寸缩略图
// ============================================================================
PixelData decodeFileQuick(const std::string& path, int maxDim) {
    PixelData empty;

    // 内嵌图片由 loadTextureSync 直接从内存处理
    if (path.substr(0, 10) == "embedded:/")
        return empty;

    fs::path fp = utf8ToPath(path);
    // 音视频不走此路径
    if (ImageList::isMusicFile(fp) || ImageList::isVideoFile(fp))
        return empty;
    // 3D模型非图片(主链loadFbxScene), 且会坠入WIC探测黑洞 — 提前拒绝
    if (ImageList::isFbxFile(fp))
        return empty;

    std::string ext = fp.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

#ifdef _WIN32
    // JPEG: 优先 WIC IWICBitmapSourceTransform DCT 级缩放 (1/2/1/4/1/8)
    // 这是 JPEG 解码器在解码过程中直接输出缩放后像素, 完全绕过 BitmapScaler,
    // 不会出现 Windows 11 24H2 BitmapScaler 的单色块 bug.
    // 大 JPEG (如 5436x7680) 缩到屏幕尺寸 ~10ms, 远快于 stb 全量解码+box-filter.
    if (ext == ".jpg" || ext == ".jpeg") {
        PixelData r = decodeViaWICQuick(path, maxDim);
        if (r.pixels) return r;
        // WIC 失败 → 回退 stb_image box-filter (慢但稳定)
        dbgPrint("[解码] WIC DCT失败, 回退stb box-filter maxDim=%d (%s)\n", maxDim, path.c_str());
    }
#endif

    // (#3045①大图秒开) .fcc: 容器缩略图条目文件级定点直读(尾窗EOCD+中央目录+
    // STORED偏移直读, 零全档读入/零图层解码=毫秒级)。origW/H=画布尺寸 →
    // 主循环据 downsampled 排队后台全量解码无缝替换(enqueueHiResUpgrade,
    // 现有渐进框架)。失败(无缩略图/加密锁定/请求页≠stack序首个页组)回退
    // 下方全量路径。⑥与.fcc_cache/{name}.jpg盘缓存(shellext/thumb_gen专用,
    // 看图显示不读)零交集无冲突。
    // 页键#pN先拆分: "x.fcc#p0"整体extension=".fcc#p0"不判为fcc, 须按真实路径判;
    // 首页(=stack序首个页组)命中缩略图, 其余页回退pageFilter全量解码。
    std::string physPathFcc;
    int pageFcc = -1;
    splitSourcePageKey(path, physPathFcc, pageFcc);
    std::string extReal = utf8ToPath(physPathFcc).extension().string();
    std::transform(extReal.begin(), extReal.end(), extReal.begin(), ::tolower);
    if (extReal == ".fcc") {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0, cw = 0, chh = 0;
        auto t0 = std::chrono::steady_clock::now();
        if (fcp::loadFcpThumbnailQuick(physPathFcc, rgba, w, h, cw, chh, pageFcc, physPathFcc)) {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            dbgPrint("[解码] (#3045) fcp缩略图秒开: %s (%dx%d←画布%dx%d) 耗时%lldms\n",
                     path.c_str(), w, h, cw, chh, (long long)ms);
            PixelData r;
            r.pixels = std::make_shared<std::vector<uint8_t>>(std::move(rgba));
            r.w = w; r.h = h;
            r.origW = cw; r.origH = chh;
            r.downsampled = true;  // 容器缩略图恒为降采样预览, 全量替换待后台
            return r;
        }
    }

    // 其它格式 (PNG/WebP/TIFF/BMP/SVG/ICO/PCX/GIF): stb_image 完整解码 → box-filter
    return decodeFileDownsampled(path, maxDim);
}

// ============================================================================
// decodeAnimatedFrames — 解码动画/多帧文件为所有帧
// 支持: GIF, Animated WebP, ANI, ICO(多分辨率)
// ============================================================================
#include "gif_player.h"
#include "webp/mux_types.h"

bool decodeAnimatedFrames(const std::string& path, std::vector<AnimFrameData>& outFrames) {
    outFrames.clear();
    fs::path fp = utf8ToPath(path);
    std::string ext = fp.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

    // --- GIF: 使用 GifPlayer ---
    if (ext == ".gif") {
        GifPlayer gif;
        if (!gif.load(path)) return false;
        std::vector<const uint8_t*> framePtrs;
        std::vector<int> delays;
        int n = gif.getAllFrames(framePtrs, delays);
        if (n <= 0) return false;
        int gw = gif.getWidth(), gh = gif.getHeight();
        for (int i = 0; i < n; i++) {
            AnimFrameData fd;
            fd.w = gw; fd.h = gh;
            fd.delay = (delays[i] > 0) ? delays[i] / 1000.0 : 0.1;
            fd.rgba.assign(framePtrs[i], framePtrs[i] + (size_t)gw * gh * 4);
            outFrames.push_back(std::move(fd));
        }
        return !outFrames.empty();
    }

    // --- WebM (视频动画, #2974需求变更: webm进编辑=帧图层组) ---
    if (ext == ".webm") {
        auto fdata = readFileBytes(path);
        if (fdata.empty()) return false;
        if (!webmc::pluginAvailable()) return false;   // webm解码插件不可用
        std::vector<webmc::WebMFrame> wf;
        std::string werr;
        if (!webmc::decodeWebMFrames(fdata.data(), fdata.size(), wf, &werr) || wf.empty())
            return false;
        for (auto& f : wf) {
            if (f.w <= 0 || f.h <= 0) continue;
            AnimFrameData fd;
            fd.w = f.w; fd.h = f.h;
            fd.delay = f.durationSec > 0 ? f.durationSec : 0.1;
            fd.rgba = std::move(f.rgba);
            outFrames.push_back(std::move(fd));
        }
        if (!werr.empty())
            dbgPrint("[decoder] webm帧解码: %s (%zu帧)\n", werr.c_str(), outFrames.size());
        return !outFrames.empty();
    }

    // --- Animated WebP ---
    if (ext == ".webp") {
        auto fdata = readFileBytes(path);
        if (fdata.empty()) return false;
        WebPData wd;
        wd.bytes = fdata.data();
        wd.size = fdata.size();
        WebPDemuxer* demux = WebPDemux(&wd);
        if (!demux) return false;
        uint32_t frameCount = WebPDemuxGetI(demux, WEBP_FF_FRAME_COUNT);
        int canvasW = (int)WebPDemuxGetI(demux, WEBP_FF_CANVAS_WIDTH);
        int canvasH = (int)WebPDemuxGetI(demux, WEBP_FF_CANVAS_HEIGHT);
        if (frameCount <= 1 || canvasW <= 0 || canvasH <= 0) {
            WebPDemuxDelete(demux);
            return false;
        }
        // 逐帧解码 + 合成到画布
        std::vector<uint8_t> canvas((size_t)canvasW * canvasH * 4, 0);
        std::vector<uint8_t> frameRgba;
        WebPIterator iter;
        int prevX = 0, prevY = 0, prevW = 0, prevH = 0, prevDispose = 0;
        bool hasPrev = false;
        for (uint32_t fi = 1; fi <= frameCount; fi++) {
            if (!WebPDemuxGetFrame(demux, fi, &iter)) break;
            int fw = iter.width, fh = iter.height;
            if (fw <= 0 || fh <= 0) { WebPDemuxReleaseIterator(&iter); continue; }
            // 处理前一帧 disposal
            if (hasPrev && prevDispose == WEBP_MUX_DISPOSE_BACKGROUND) {
                for (int y = prevY; y < prevY + prevH && y < canvasH; y++)
                    for (int x = prevX; x < prevX + prevW && x < canvasW; x++) {
                        if (x < 0 || y < 0) continue;
                        size_t off = ((size_t)y * canvasW + x) * 4;
                        canvas[off]=canvas[off+1]=canvas[off+2]=canvas[off+3]=0;
                    }
            }
            frameRgba.resize((size_t)fw * fh * 4);
            uint8_t* decoded = WebPDecodeRGBAInto(iter.fragment.bytes, iter.fragment.size,
                                                   frameRgba.data(), (int)frameRgba.size(), fw * 4);
            if (decoded) {
                int xOff = iter.x_offset, yOff = iter.y_offset;
                int blend = iter.blend_method;
                for (int y = 0; y < fh; y++) {
                    int dy = yOff + y;
                    if (dy < 0 || dy >= canvasH) continue;
                    for (int x = 0; x < fw; x++) {
                        int dx = xOff + x;
                        if (dx < 0 || dx >= canvasW) continue;
                        size_t so = ((size_t)y * fw + x) * 4;
                        size_t doff = ((size_t)dy * canvasW + dx) * 4;
                        if (blend == WEBP_MUX_BLEND && frameRgba[so+3] > 0) {
                            uint8_t sa = frameRgba[so+3];
                            float a = sa/255.f, ia = 1.f-a;
                            canvas[doff]=(uint8_t)(frameRgba[so]*a+canvas[doff]*ia);
                            canvas[doff+1]=(uint8_t)(frameRgba[so+1]*a+canvas[doff+1]*ia);
                            canvas[doff+2]=(uint8_t)(frameRgba[so+2]*a+canvas[doff+2]*ia);
                            canvas[doff+3]=(uint8_t)(sa+canvas[doff+3]*ia);
                        } else if (blend != WEBP_MUX_BLEND || frameRgba[so+3] > 0) {
                            canvas[doff]=frameRgba[so]; canvas[doff+1]=frameRgba[so+1];
                            canvas[doff+2]=frameRgba[so+2]; canvas[doff+3]=frameRgba[so+3];
                        }
                    }
                }
            }
            prevX = iter.x_offset; prevY = iter.y_offset;
            prevW = fw; prevH = fh;
            prevDispose = iter.dispose_method;
            hasPrev = true;
            int durMs = (iter.duration > 0) ? (int)iter.duration : 100;
            WebPDemuxReleaseIterator(&iter);
            // 快照当前画布状态作为帧
            AnimFrameData fd;
            fd.w = canvasW; fd.h = canvasH;
            fd.delay = durMs / 1000.0;
            fd.rgba = canvas;
            outFrames.push_back(std::move(fd));
        }
        WebPDemuxDelete(demux);
        return !outFrames.empty();
    }

    // --- Animated AVIF (avis) ---
    if (ext == ".avif") {
        auto fdata = readFileBytes(path);
        if (fdata.empty()) return false;
        if (!avifc::isAvifData(fdata.data(), fdata.size())) return false;
        std::vector<avifc::AnimFrame> frames;
        std::string err;
        if (!avifc::decodeAnimFrames(fdata.data(), fdata.size(), frames, &err)) {
            dbgPrint("[解码] AVIF动画失败: %s (%s)\n", err.c_str(), path.c_str());
            return false;
        }
        for (auto& f : frames) {
            AnimFrameData fd;
            fd.w = f.w;
            fd.h = f.h;
            fd.delay = f.durationSec;
            fd.rgba = std::move(f.rgba);
            outFrames.push_back(std::move(fd));
        }
        return !outFrames.empty();
    }

    // --- WebM(AV1) (mkvparser+libaom 全帧解码) ---
    if (ext == ".webm") {
        auto fdata = readFileBytes(path);
        if (fdata.empty()) return false;
        if (!webmc::isWebMData(fdata.data(), fdata.size())) return false;
        std::vector<webmc::WebMFrame> frames;
        std::string err;
        if (!webmc::decodeWebMFrames(fdata.data(), fdata.size(), frames, &err)) {
            dbgPrint("[解码] WebM动画失败: %s (%s)\n", err.c_str(), path.c_str());
            return false;
        }
        for (auto& f : frames) {
            AnimFrameData fd;
            fd.w = f.w;
            fd.h = f.h;
            fd.delay = f.durationSec;
            fd.rgba = std::move(f.rgba);
            outFrames.push_back(std::move(fd));
        }
        return !outFrames.empty();
    }

    // --- FCP动画(导入ani.fcc为图层需全帧): FcpAnimPlayer全帧合成 ---
    if (ext == ".fcc") {
        if (!FcpAnimPlayer::isAnimatedFile(path)) return false;
        FcpAnimPlayer player;
        if (!player.load(path)) return false; // 同步load=等渐进全帧
        int n = player.getFrameCount();
        if (n <= 0) return false;
        int cw = player.getWidth(), ch = player.getHeight();
        for (int i = 0; i < n; i++) {
            player.startFromFrame(i);
            const uint8_t* rgba = player.getFrameRGBA();
            if (!rgba) continue;
            AnimFrameData fd;
            fd.w = cw; fd.h = ch;
            // 帧时长: startFromFrame后无法逐帧查询, 按全局fps近似
            // (编辑器保存时用户可再调整; 播放语义一致)
            fd.delay = 1.0 / 12.0;
            fd.rgba.assign(rgba, rgba + (size_t)cw * ch * 4);
            outFrames.push_back(std::move(fd));
        }
        return !outFrames.empty();
    }

    // --- ANI: 使用 cursor_format ---
    if (ext == ".ani") {
        auto fdata = readFileBytes(path);
        if (fdata.empty()) return false;
        std::vector<cursor::CursorFrame> cframes;
        if (!cursor::decodeANI(fdata.data(), fdata.size(), cframes)) return false;
        for (auto& cf : cframes) {
            if (cf.images.empty()) continue;
            const auto& img = cf.images[0];
            AnimFrameData fd;
            fd.w = img.width; fd.h = img.height;
            fd.delay = cf.delay;
            fd.rgba = img.rgba;
            outFrames.push_back(std::move(fd));
        }
        return !outFrames.empty();
    }

    // --- ICO: 使用 WIC 枚举所有分辨率帧 ---
#ifdef _WIN32
    if (ext == ".ico") {
        if (!ensureDecoderCOM()) return false;
        IWICImagingFactory* factory = getDecoderWICFactory();
        if (!factory) return false;
        auto fdata = readFileBytes(path);
        if (fdata.empty()) return false;
        IWICStream* stream = nullptr;
        HRESULT hr = factory->CreateStream(&stream);
        if (FAILED(hr) || !stream) return false;
        hr = stream->InitializeFromMemory(fdata.data(), (DWORD)fdata.size());
        if (FAILED(hr)) { stream->Release(); return false; }
        IWICBitmapDecoder* pDecoder = nullptr;
        hr = factory->CreateDecoderFromStream(stream, nullptr,
              WICDecodeMetadataCacheOnDemand, &pDecoder);
        if (FAILED(hr) || !pDecoder) { stream->Release(); return false; }
        UINT frameCount = 0;
        pDecoder->GetFrameCount(&frameCount);
        for (UINT i = 0; i < frameCount; i++) {
            IWICBitmapFrameDecode* pFrame = nullptr;
            if (FAILED(pDecoder->GetFrame(i, &pFrame)) || !pFrame) continue;
            UINT w = 0, h = 0;
            pFrame->GetSize(&w, &h);
            if (w == 0 || h == 0) { pFrame->Release(); continue; }
            IWICFormatConverter* pConv = nullptr;
            if (SUCCEEDED(factory->CreateFormatConverter(&pConv)) && pConv) {
                if (SUCCEEDED(pConv->Initialize(pFrame, GUID_WICPixelFormat32bppRGBA,
                       WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                    auto pixels = std::make_shared<std::vector<uint8_t>>((size_t)w * h * 4);
                    if (SUCCEEDED(pConv->CopyPixels(nullptr, w * 4, (UINT)pixels->size(), pixels->data()))) {
                        AnimFrameData fd;
                        fd.w = (int)w; fd.h = (int)h;
                        fd.delay = 0; // ICO 非动画
                        fd.rgba = *pixels;
                        outFrames.push_back(std::move(fd));
                    }
                }
                pConv->Release();
            }
            pFrame->Release();
        }
        pDecoder->Release(); stream->Release();
        return !outFrames.empty();
    }
#endif

    return false;
}
