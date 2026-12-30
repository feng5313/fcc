// ============================================================================
// svg_anim.cpp — SMIL/CSS 动画解析与求值核心实现 (#3042 #15385 SVG动画S3)
// 详见 svg_anim.h 头注释。纯 std 实现, 无编辑器/渲染依赖。
// ============================================================================
#include "svg_anim.h"
#include <charconv>
#include <string_view>
#include <algorithm>
#include <cmath>
#include <cstring>
#include "math_const.h"   // refine4 P1-4: PI 常量单源

namespace svganim {

// ── 基础 XML 属性提取(与 image_decoder svgExtractAttr 同口径的独立实现) ──
static bool xattr(const std::string& body, const char* key, std::string& out) {
    size_t kl = strlen(key), p = 0;
    while ((p = body.find(key, p)) != std::string::npos) {
        if (p > 0 && body[p-1] != ' ' && body[p-1] != '\t' &&
            body[p-1] != '\n' && body[p-1] != '\r' && body[p-1] != '/') { p += kl; continue; }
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
static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return std::string();
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}
static std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t p = 0;
    while (p <= s.size()) {
        auto q = s.find(sep, p);
        std::string tok = (q == std::string::npos) ? s.substr(p) : s.substr(p, q - p);
        if (!tok.empty()) out.push_back(tok);
        if (q == std::string::npos) break;
        p = q + 1;
    }
    return out;
}

// (refine4 P1-6) atof → std::from_chars 双精度解析(尾指针由调用方扫描器保证/
// 校验)。回退语义与 atof 对齐: 无数字/非法输入 → 0。注: from_chars 不支持
// inf/nan/atof 可消费的前导空白, 本文件全部调用点 token 均为纯数字扫描器
// 截取或 '%' 选择器数字前缀, 不触该边界。
static double numOr0(std::string_view sv) {
    double v = 0.0;
    std::from_chars(sv.data(), sv.data() + sv.size(), v);
    return v;
}

bool extractAttr(const std::string& body, const char* key, std::string& out) {
    return xattr(body, key, out);
}
bool parseTimeVal(const std::string& s, float& outSec) {
    if (s.empty()) return false;
    size_t e = 0;
    while (e < s.size() && (isdigit((unsigned char)s[e]) || s[e] == '.' || s[e] == '-')) e++;
    std::string_view num{s.data(), e}, unit{s.data() + e};
    if (!num.empty() && num.find(':') != std::string_view::npos) {   // 时钟 MM:SS.mmm
        float acc = 0.f, scale = 60.f;
        size_t p = 0;
        while (p <= num.size()) {
            auto c = num.find(':', p);
            std::string_view tok = (c == std::string_view::npos) ? num.substr(p) : num.substr(p, c - p);
            float t = 0.f;
            std::from_chars(tok.data(), tok.data() + tok.size(), t);
            acc += t * scale;
            scale /= 60.f;
            if (c == std::string_view::npos) break;
            p = c + 1;
        }
        outSec = acc; return true;
    }
    if (num.empty()) return false;
    float v = 0.f;
    std::from_chars(num.data(), num.data() + num.size(), v);
    if (unit == "ms") v /= 1000.f;
    else if (!unit.empty() && unit != "s") return false;
    outSec = v;
    return true;
}

// ── SMIL 轨道解析 ──
static bool isAnimTag(const std::string& n) {
    return n == "animate" || n == "animateTransform" || n == "set" || n == "animateMotion";
}

// (#3332) animateMotion 路径扁平化: SVG path d → 折线+累计弧长表。
// 曲线(C/S/Q/T)与圆弧(A)固定细分; 数字扫描容错(空白/逗号分隔、符号作分隔、指数)。
namespace {
constexpr float kMPi = kPi;

bool mpNum(const std::string& s, size_t& p, float& out) {
    while (p < s.size() && (s[p] == ' ' || s[p] == ',' || s[p] == '\t' ||
                            s[p] == '\n' || s[p] == '\r')) p++;
    if (p >= s.size()) return false;
    size_t start = p;
    if (s[p] == '+' || s[p] == '-') p++;
    while (p < s.size() && isdigit((unsigned char)s[p])) p++;
    if (p < s.size() && s[p] == '.') { p++; while (p < s.size() && isdigit((unsigned char)s[p])) p++; }
    if (p < s.size() && (s[p] == 'e' || s[p] == 'E')) {
        size_t save = p; p++;
        if (p < s.size() && (s[p] == '+' || s[p] == '-')) p++;
        while (p < s.size() && isdigit((unsigned char)s[p])) p++;
        if (p <= save + 1) p = save;                     // 非法指数回退
    }
    if (p == start) return false;
    out = (float)numOr0(std::string_view(s).substr(start, p - start));
    return true;
}

void mpAddPt(std::vector<float>& pts, std::vector<float>& cum, float x, float y) {
    if (!pts.empty()) {
        float dx = x - pts[pts.size() - 2], dy = y - pts[pts.size() - 1];
        cum.push_back(cum.back() + std::sqrt(dx * dx + dy * dy));
    } else {
        cum.push_back(0.f);
    }
    pts.push_back(x); pts.push_back(y);
}

void mpBez(float x0, float y0, float c1x, float c1y, float c2x, float c2y,
           float x1, float y1, int n, std::vector<float>& pts, std::vector<float>& cum) {
    for (int i = 1; i <= n; i++) {
        float t = (float)i / n, mt = 1.f - t;
        float a = mt * mt * mt, b = 3.f * mt * mt * t, c = 3.f * mt * t * t, d = t * t * t;
        mpAddPt(pts, cum, a * x0 + b * c1x + c * c2x + d * x1,
                        a * y0 + b * c1y + c * c2y + d * y1);
    }
}

// 圆弧端点→中心参数化(SVG 规范 F.6.6) + 角度细分
void mpArc(float x1, float y1, float rx, float ry, float angDeg, int fA, int fS,
           float x2, float y2, int n, std::vector<float>& pts, std::vector<float>& cum) {
    rx = std::fabs(rx); ry = std::fabs(ry);
    if (rx < 1e-6f || ry < 1e-6f ||
        (std::fabs(x1 - x2) < 1e-9f && std::fabs(y1 - y2) < 1e-9f)) {
        mpAddPt(pts, cum, x2, y2);
        return;
    }
    float ph = angDeg * (kMPi / 180.f), cp = std::cos(ph), sp = std::sin(ph);
    float dx2 = (x1 - x2) * 0.5f, dy2 = (y1 - y2) * 0.5f;
    float x1p = cp * dx2 + sp * dy2, y1p = -sp * dx2 + cp * dy2;
    float lam = x1p * x1p / (rx * rx) + y1p * y1p / (ry * ry);
    if (lam > 1.f) { float s = std::sqrt(lam); rx *= s; ry *= s; }
    float num = rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p;
    float den = rx * rx * y1p * y1p + ry * ry * x1p * x1p;
    float co = 0.f;
    if (den > 1e-12f) {
        float q = num / den; if (q < 0.f) q = 0.f;
        co = std::sqrt(q);
        if (fA == fS) co = -co;                          // 规范: fA≠fS 取正根
    }
    float cxp = co * rx * y1p / ry, cyp = -co * ry * x1p / rx;
    float cx = cp * cxp - sp * cyp + (x1 + x2) * 0.5f;
    float cy = sp * cxp + cp * cyp + (y1 + y2) * 0.5f;
    float ux = (x1 - cx) / rx, uy = (y1 - cy) / ry;
    float vx = (x2 - cx) / rx, vy = (y2 - cy) / ry;
    float th1 = std::atan2(uy, ux), dth = std::atan2(vy, vx) - th1;
    if (fS) { while (dth <= 0.f) dth += 2.f * kMPi; }    // sweep=1 正向
    else    { while (dth >= 0.f) dth -= 2.f * kMPi; }    // sweep=0 负向
    for (int i = 1; i <= n; i++) {
        float t = th1 + dth * ((float)i / n);
        mpAddPt(pts, cum, cx + rx * std::cos(t), cy + ry * std::sin(t));
    }
}
} // namespace

// path d → 折线+累计弧长(曲线细分16/圆弧细分按扫掠角≥8段每90°)
static void buildMotionPath(const std::string& d, std::vector<float>& pts,
                            std::vector<float>& cum, float& total) {
    pts.clear(); cum.clear(); total = 0.f;
    if (d.empty()) return;
    size_t p = 0;
    float cx = 0.f, cy = 0.f;          // 当前点
    float sx = 0.f, sy = 0.f;          // 子路径起点(Z 回连)
    float lcx = 0.f, lcy = 0.f;        // 上一控制点(S/T 反射用)
    char prevCmd = 0;
    while (p < d.size()) {
        while (p < d.size() && (isspace((unsigned char)d[p]) || d[p] == ',')) p++;
        if (p >= d.size()) break;
        char cmd = d[p];
        if (!isalpha((unsigned char)cmd)) { if (prevCmd) { p++; continue; } break; }
        p++;
        bool rel = (cmd >= 'a' && cmd <= 'z');
        char uc = (char)toupper((unsigned char)cmd);
        float a, b, c2, dd, e, f;
        switch (uc) {
        case 'M': {
            if (!mpNum(d, p, a) || !mpNum(d, p, b)) return;
            if (rel) { a += cx; b += cy; }
            cx = a; cy = b; sx = a; sy = b;
            mpAddPt(pts, cum, cx, cy);
            prevCmd = uc;
            break;
        }
        case 'L': {
            if (!mpNum(d, p, a) || !mpNum(d, p, b)) return;
            if (rel) { a += cx; b += cy; }
            mpAddPt(pts, cum, a, b); cx = a; cy = b; prevCmd = uc;
            break;
        }
        case 'H': {
            if (!mpNum(d, p, a)) return;
            if (rel) a += cx;
            mpAddPt(pts, cum, a, cy); cx = a; prevCmd = uc;
            break;
        }
        case 'V': {
            if (!mpNum(d, p, a)) return;
            if (rel) a += cy;
            mpAddPt(pts, cum, cx, a); cy = a; prevCmd = uc;
            break;
        }
        case 'C': {
            if (!mpNum(d, p, a) || !mpNum(d, p, b) || !mpNum(d, p, c2) ||
                !mpNum(d, p, dd) || !mpNum(d, p, e) || !mpNum(d, p, f)) return;
            if (rel) { a += cx; b += cy; c2 += cx; dd += cy; e += cx; f += cy; }
            mpBez(cx, cy, a, b, c2, dd, e, f, 16, pts, cum);
            lcx = c2; lcy = dd; cx = e; cy = f; prevCmd = uc;
            break;
        }
        case 'S': {
            if (!mpNum(d, p, c2) || !mpNum(d, p, dd) || !mpNum(d, p, e) || !mpNum(d, p, f)) return;
            if (rel) { c2 += cx; dd += cy; e += cx; f += cy; }
            float rx2 = (prevCmd == 'C' || prevCmd == 'S') ? 2.f * cx - lcx : cx;
            float ry2 = (prevCmd == 'C' || prevCmd == 'S') ? 2.f * cy - lcy : cy;
            mpBez(cx, cy, rx2, ry2, c2, dd, e, f, 16, pts, cum);
            lcx = c2; lcy = dd; cx = e; cy = f; prevCmd = uc;
            break;
        }
        case 'Q': {
            if (!mpNum(d, p, a) || !mpNum(d, p, b) || !mpNum(d, p, c2) || !mpNum(d, p, dd)) return;
            if (rel) { a += cx; b += cy; c2 += cx; dd += cy; }
            // 二次→三次升阶: C1=P0+2/3(Q-P0), C2=P1+2/3(Q-P1)
            mpBez(cx, cy, cx + 2.f / 3.f * (a - cx), cy + 2.f / 3.f * (b - cy),
                  c2 + 2.f / 3.f * (a - c2), dd + 2.f / 3.f * (b - dd), c2, dd, 12, pts, cum);
            lcx = a; lcy = b; cx = c2; cy = dd; prevCmd = uc;
            break;
        }
        case 'T': {
            if (!mpNum(d, p, c2) || !mpNum(d, p, dd)) return;
            if (rel) { c2 += cx; dd += cy; }
            float qx = (prevCmd == 'Q' || prevCmd == 'T') ? 2.f * cx - lcx : cx;
            float qy = (prevCmd == 'Q' || prevCmd == 'T') ? 2.f * cy - lcy : cy;
            mpBez(cx, cy, cx + 2.f / 3.f * (qx - cx), cy + 2.f / 3.f * (qy - cy),
                  c2 + 2.f / 3.f * (qx - c2), dd + 2.f / 3.f * (qy - dd), c2, dd, 12, pts, cum);
            lcx = qx; lcy = qy; cx = c2; cy = dd; prevCmd = uc;
            break;
        }
        case 'A': {
            // A: rx ry x-axis-rotation large-arc-flag sweep-flag x y (7数)
            float g;
            if (!mpNum(d, p, a) || !mpNum(d, p, b) || !mpNum(d, p, c2) ||
                !mpNum(d, p, dd) || !mpNum(d, p, e) || !mpNum(d, p, f) ||
                !mpNum(d, p, g)) return;
            if (rel) { f += cx; g += cy; }
            int fA = (int)dd, fS = (int)e;
            mpArc(cx, cy, a, b, c2, fA, fS, f, g, 16, pts, cum);   // 固定16细分
            cx = f; cy = g; prevCmd = uc;
            break;
        }
        case 'Z': {
            mpAddPt(pts, cum, sx, sy); cx = sx; cy = sy; prevCmd = uc;
            break;
        }
        default: return;               // 未知命令→截断(保守)
        }
    }
    total = cum.empty() ? 0.f : cum.back();
}

bool motionPointAt(const Track& tr, float u, float& px, float& py, float& tangentDeg) {
    const size_t n = tr.motionPts.size() / 2;
    if (n < 2 || tr.motionLen <= 1e-6f || tr.motionCum.size() != n) return false;
    u = std::clamp(u, 0.f, 1.f);
    float target = u * tr.motionLen;
    // 二分: 最大 i 使 cum[i] <= target
    int lo = 0, hi = (int)n - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (tr.motionCum[mid] <= target) lo = mid; else hi = mid - 1;
    }
    int i = lo;
    if (i >= (int)n - 1) {           // 末点
        px = tr.motionPts[(n - 1) * 2]; py = tr.motionPts[(n - 1) * 2 + 1];
        float dx = px - tr.motionPts[(n - 2) * 2], dy = py - tr.motionPts[(n - 2) * 2 + 1];
        tangentDeg = std::atan2(dy, dx) * 180.f / kMPi;
        return true;
    }
    float x0 = tr.motionPts[i * 2], y0 = tr.motionPts[i * 2 + 1];
    float x1 = tr.motionPts[(i + 1) * 2], y1 = tr.motionPts[(i + 1) * 2 + 1];
    float segLen = tr.motionCum[i + 1] - tr.motionCum[i];
    float f = segLen > 1e-9f ? (target - tr.motionCum[i]) / segLen : 0.f;
    px = x0 + (x1 - x0) * f; py = y0 + (y1 - y0) * f;
    tangentDeg = std::atan2(y1 - y0, x1 - x0) * 180.f / kMPi;
    return true;
}

Track parseSmilTrack(const std::string& raw, const std::string& href,
                     const std::string& parentId) {
    Track tr;
    tr.rawXml = raw;
    auto h = href; if (h.size() && h[0] == '#') h.erase(0, 1);
    tr.targetId = !h.empty() ? h : parentId;
    // 标签名(set=离散; animateTransform=attribute 取 type)
    size_t sp = raw.find_first_of(" \t\r\n");
    std::string tag = trim(raw.substr(1, sp == std::string::npos ? std::string::npos : sp - 1));
    std::string s;
    if (tag == "set") {
        // set = 单值离散切换: to 即目标值
        std::string to;
        if (xattr(raw, "to", to) && !to.empty()) {
            Key k; k.value = to; k.t = 0.f; k.calcMode = 1;
            tr.keys.push_back(k);
        }
        tr.attribute.clear();
        xattr(raw, "attributeName", tr.attribute);
        std::string bgn;
        if (xattr(raw, "begin", bgn)) { if (!parseTimeVal(bgn, tr.begin)) tr.begin = 0.f; }
        if (xattr(raw, "dur", s)) parseTimeVal(s, tr.dur);
        if (tr.dur <= 0.f) tr.dur = 0.001f;          // set 即时生效
        if (xattr(raw, "end", s)) parseTimeVal(s, tr.end);
        if (xattr(raw, "repeatCount", s)) {
            if (s == "indefinite") tr.repeatCount = -1;
            else tr.repeatCount = std::max(1, atoi(s.c_str()));
        }
        if (xattr(raw, "fill", s)) tr.freeze = (s == "freeze");
        return tr;
    }
    xattr(raw, "attributeName", tr.attribute);
    if (tag == "animateTransform") {
        std::string type;
        if (xattr(raw, "type", type) && !type.empty()) tr.attribute = type;   // translate/scale/rotate/skewX/skewY
    }
    // (#3332) animateMotion: path 属性运动路径 + rotate(auto/数值角)。attribute=
    // 内部标记"motion"(applyTarget motion 分支); keys 恒空(trackTiming 放行);
    // 时间属性(dur/begin/repeatCount/…)走下方通用解析。mpath/keyPoints 不支持。
    if (tag == "animateMotion") {
        tr.isMotion = true;
        tr.attribute = "motion";
        xattr(raw, "path", tr.motionPath);
        std::string rot;
        if (xattr(raw, "rotate", rot)) {
            std::string r = trim(rot);
            if (r == "auto") tr.motionRotateMode = 1;
            else {
                std::vector<float> ns;
                if (parseNums(r, ns) && !ns.empty()) {
                    tr.motionRotateMode = 2; tr.motionRotateDeg = ns[0];
                }
            }
        }
        buildMotionPath(tr.motionPath, tr.motionPts, tr.motionCum, tr.motionLen);
    }
    // (#3065 F4) S4 渐变帧轨道标记: fcc-stop=0/1(渐变双 stop 的 stop-color 轨道
    // → fill-g1/fill-g2 内部 attr); fcc-gpos(渐变端点轨道→fill-gpos)。
    // 浏览器忽略未知属性(合法 SMIL), fcc 重载/装载/物化按内部 attr 求值。
    {
        std::string fs;
        if (xattr(raw, "fcc-stop", fs) && (fs == "0" || fs == "1")
            && tr.attribute == "stop-color")
            tr.attribute = (fs == "0") ? "fill-g1" : "fill-g2";
        else if (tr.attribute == "fcc-gpos")
            tr.attribute = "fill-gpos";
    }
    if (xattr(raw, "dur", s)) parseTimeVal(s, tr.dur);
    if (xattr(raw, "begin", s)) { if (!parseTimeVal(s, tr.begin)) tr.begin = 0.f; }
    if (xattr(raw, "end", s) && !parseTimeVal(s, tr.end)) tr.end = -1.f;
    if (xattr(raw, "repeatCount", s)) {
        if (s == "indefinite") tr.repeatCount = -1;
        else tr.repeatCount = std::max(1, atoi(s.c_str()));
    }
    if (xattr(raw, "repeatDur", s)) parseTimeVal(s, tr.repeatDur);
    if (xattr(raw, "additive", s)) tr.additive = (s == "sum") ? 1 : (s == "base" ? 2 : 0);
    if (xattr(raw, "accumulate", s)) tr.accumulate = (s == "sum");
    if (xattr(raw, "fill", s)) tr.freeze = (s == "freeze");
    int calcMode = 0;
    if (xattr(raw, "calcMode", s)) {
        calcMode = (s == "discrete") ? 1 : (s == "spline") ? 2 : (s == "paced") ? 3 : 0;
    }
    // values / from+to / from+by / to(相对基础值)
    std::vector<std::string> vals;
    bool toAnim = false;
    if (xattr(raw, "values", s)) {
        vals = split(s, ';');
    } else if (xattr(raw, "to", s) && !s.empty()) {
        std::string from;
        xattr(raw, "from", from);
        std::string by;
        bool hasBy = xattr(raw, "by", by) && !by.empty();
        if (!from.empty()) { vals.push_back(from); vals.push_back(s); }
        else if (hasBy) { vals.push_back("0"); vals.push_back(by); }   // by 动画≈0→by(数值域)
        else { vals.push_back(s); toAnim = true; }
    } else if (xattr(raw, "by", s) && !s.empty()) {
        vals.push_back("0"); vals.push_back(s);
    }
    std::vector<float> keyTimes;
    if (xattr(raw, "keyTimes", s))
        for (auto& tok : split(s, ';')) keyTimes.push_back((float)numOr0(tok));
    std::vector<float> splines;                       // keySplines(分隔符容错)
    if (xattr(raw, "keySplines", s)) {
        for (size_t p = 0; p < s.size(); ) {
            while (p < s.size() && (s[p] == ' ' || s[p] == ',' || s[p] == ';')) p++;
            size_t q = p;
            while (q < s.size() && s[q] != ' ' && s[q] != ',' && s[q] != ';') q++;
            if (q > p) splines.push_back((float)numOr0(std::string_view(s).substr(p, q - p)));
            p = q;
        }
    }
    int n = (int)vals.size();
    for (int i = 0; i < n; i++) {
        Key k;
        k.value = trim(vals[i]);
        k.t = (i < (int)keyTimes.size()) ? std::clamp(keyTimes[i], 0.f, 1.f)
                                         : (n > 1 ? (float)i / (float)(n - 1) : 0.f);
        k.calcMode = calcMode;
        if (calcMode == 2 && i < n - 1 && i * 4 + 3 < (int)splines.size()) {
            k.spline[0] = splines[i*4]; k.spline[1] = splines[i*4+1];
            k.spline[2] = splines[i*4+2]; k.spline[3] = splines[i*4+3];
        }
        tr.keys.push_back(std::move(k));
    }
    (void)toAnim;   // to 相对动画: 单关键帧轨道由 applyTarget 按 base+进度处理
    return tr;
}

// 引号感知的开标签尾 '>' 位置
static size_t tagEndPos(const std::string& text, size_t lt) {
    bool inQ = false; char q = 0;
    for (size_t i = lt + 1; i < text.size(); i++) {
        char c = text[i];
        if (inQ) { if (c == q) inQ = false; }
        else if (c == '"' || c == '\'') { inQ = true; q = c; }
        else if (c == '>') return i;
    }
    return std::string::npos;
}
static std::string firstTag(const std::string& raw) {
    size_t sp = raw.find_first_of(" \t\r\n>");
    return trim(raw.substr(1, sp == std::string::npos ? std::string::npos : sp - 1));
}

// 提取元素内部的子级动画元素(shape 内嵌 animate)
void extractEmbeddedTracks(const std::string& elemRaw, const std::string& parentId,
                           std::vector<Track>& out) {
    // 定位宿主开标签尾(跳过宿主自身)再向内扫描
    size_t start = 0;
    {
        size_t lt = elemRaw.find('<');
        if (lt == std::string::npos) return;
        size_t gt = tagEndPos(elemRaw, lt);
        if (gt == std::string::npos) return;
        start = gt + 1;
    }
    size_t pos = start;
    while (pos < elemRaw.size()) {
        size_t lt = elemRaw.find('<', pos);
        if (lt == std::string::npos) break;
        if (elemRaw.compare(lt, 4, "<!--") == 0) {
            size_t e = elemRaw.find("-->", lt + 4);
            pos = (e == std::string::npos) ? elemRaw.size() : e + 3;
            continue;
        }
        if (lt + 1 < elemRaw.size() && (elemRaw[lt+1] == '?' || elemRaw[lt+1] == '!')) {
            size_t e = elemRaw.find('>', lt + 2);
            pos = (e == std::string::npos) ? elemRaw.size() : e + 1;
            continue;
        }
        size_t gt = tagEndPos(elemRaw, lt);
        if (gt == std::string::npos) break;
        std::string body = elemRaw.substr(lt + 1, gt - lt - 1);
        bool selfClose = !body.empty() && body.back() == '/';
        if (selfClose) body.pop_back();
        std::string nm = body;
        size_t e = nm.find_first_of(" \t\r\n");
        if (e != std::string::npos) nm.resize(e);
        size_t endPos = gt + 1;
        if (!selfClose && isAnimTag(nm)) {   // 动画元素可有子内容(罕见), 深度配平
            size_t depth = 1, p2 = gt + 1;
            while (p2 < elemRaw.size() && depth > 0) {
                size_t l2 = elemRaw.find('<', p2);
                if (l2 == std::string::npos) break;
                if (elemRaw.compare(l2, 2, "</") == 0) {
                    if (elemRaw.compare(l2 + 2, nm.size(), nm) == 0) {
                        char nx = l2 + 2 + nm.size() < elemRaw.size() ? elemRaw[l2 + 2 + nm.size()] : '>';
                        if (nx == '>' || nx == ' ' || nx == '\t' || nx == '\r' || nx == '\n') depth--;
                    }
                } else {
                    std::string b2 = elemRaw.substr(l2 + 1);
                    std::string n2 = firstTag("<" + b2);
                    if (n2 == nm) depth++;
                }
                size_t g2 = tagEndPos(elemRaw, l2);
                if (g2 == std::string::npos) break;
                p2 = g2 + 1;
            }
            if (depth == 0) {
                size_t c = elemRaw.find('>', p2 > 0 ? p2 - 1 : 0);
                endPos = (c == std::string::npos) ? elemRaw.size() : c + 1;
            }
        }
        if (isAnimTag(nm)) {
            std::string href;
            if (!xattr(body, "xlink:href", href)) xattr(body, "href", href);
            out.push_back(parseSmilTrack(elemRaw.substr(lt, endPos - lt), href, parentId));
            out.back().hostElem = elemRaw;   // (#3065) 宿主元素原文(曲线精确配对)
        }
        pos = endPos;
    }
}

// ── 颜色解析 ──
struct NamedColor { const char* n; uint8_t r, g, b; };
static const NamedColor kNamed[] = {
    {"black",0,0,0},{"white",255,255,255},{"red",255,0,0},{"green",0,128,0},
    {"blue",0,0,255},{"yellow",255,255,0},{"orange",255,165,0},{"purple",128,0,128},
    {"gray",128,128,128},{"grey",128,128,128},{"silver",192,192,192},{"maroon",128,0,0},
    {"navy",0,0,128},{"teal",0,128,128},{"aqua",0,255,255},{"cyan",0,255,255},
    {"fuchsia",255,0,255},{"magenta",255,0,255},{"lime",0,255,0},{"olive",128,128,0},
    {"pink",255,192,203},{"brown",165,42,42},{"gold",255,215,0},
};
static int hexV(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
bool parseColor(const std::string& str, uint8_t out[4]) {
    std::string s = trim(str);
    if (s.empty()) return false;
    auto clampB = [](float v) { return (uint8_t)std::clamp((int)(v + 0.5f), 0, 255); };
    if (s[0] == '#') {
        s.erase(0, 1);
        for (auto& c : s) { int v = hexV(c); if (v < 0) return false; }
        if (s.size() == 3 || s.size() == 4) {
            for (int i = 0; i < 3; i++) out[i] = (uint8_t)(hexV(s[i]) * 17);
            out[3] = s.size() == 4 ? (uint8_t)(hexV(s[3]) * 17) : 255;
            return true;
        }
        if (s.size() == 6 || s.size() == 8) {
            for (int i = 0; i < 3; i++) out[i] = (uint8_t)(hexV(s[i*2]) * 16 + hexV(s[i*2+1]));
            out[3] = s.size() == 8 ? (uint8_t)(hexV(s[6]) * 16 + hexV(s[7])) : 255;
            return true;
        }
        return false;
    }
    if (s.compare(0, 4, "rgb(") == 0 || s.compare(0, 5, "rgba(") == 0) {
        bool rgba = s[3] == 'a';
        size_t open = s.find('('), close = s.rfind(')');
        if (open == std::string::npos || close == std::string::npos) return false;
        std::vector<float> nums;
        bool pct = false;
        for (auto& tok : split(s.substr(open + 1, close - open - 1), ',')) {
            std::string t = trim(tok);
            if (!t.empty() && t.back() == '%') { pct = true; t.pop_back(); }
            nums.push_back((float)numOr0(t));
        }
        if (nums.size() < 3) return false;
        for (int i = 0; i < 3; i++) out[i] = clampB(pct ? nums[i] * 2.55f : nums[i]);
        out[3] = rgba && nums.size() > 3 ? clampB(nums[3] * 255.f) : 255;
        return true;
    }
    for (auto& c : s) c = (char)tolower((unsigned char)c);   // 命名色大小写不敏感
    for (const auto& nc : kNamed) {
        if (s == nc.n) { out[0] = nc.r; out[1] = nc.g; out[2] = nc.b; out[3] = 255; return true; }
    }
    return false;
}

// ── 数字表解析("1,2,3" / "1 2" / "1, 2") ──
bool parseNums(const std::string& s, std::vector<float>& out) {
    out.clear();
    std::string t = trim(s);
    if (t.empty()) return false;
    size_t p = 0;
    while (p < t.size()) {
        size_t q = p;
        while (q < t.size() && (isdigit((unsigned char)t[q]) || t[q] == '.' ||
                                t[q] == '-' || t[q] == '+' || t[q] == 'e' || t[q] == 'E')) q++;
        if (q > p) out.push_back((float)numOr0(std::string_view(t).substr(p, q - p)));
        else return false;
        while (q < t.size() && (t[q] == ',' || t[q] == ' ' || t[q] == '\t')) q++;
        p = q;
    }
    return !out.empty();
}

// ── CSS animation/@keyframes 子解析器 ──
// CSS 文本片段级扫描: @keyframes 规则表 + animation 绑定规则。选择器口径:
// .class / tag(元素名); 内联 style="animation:..." 直取。时间函数:
// linear→线性 / ease*/cubic-bezier→spline(同缓动全段) / steps(n[,j])→discrete。
struct KeyframeDef { float off = 0.f; std::string prop, value; };
struct AnimBinding {          // animation-* 简写/长属性归一结果
    std::string name;
    float dur = 0.f, delay = 0.f;
    int repeat = 1;           // -1=infinite
    int dir = 0;              // 0=normal 1=alternate 2=reverse 3=alternate-reverse
    bool forwards = false, backwards = false;
    int calcMode = 0;         // timing-function → 0/1/2
    float spline[4] = {0.25f, 0.1f, 0.25f, 1.f};   // ease 默认
};

static void cssParseTimingFn(const std::string& tf, AnimBinding& b) {
    std::string s = trim(tf);
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    if (s == "linear") { b.calcMode = 0; }
    else if (s.compare(0, 5, "steps") == 0) { b.calcMode = 1; }
    else if (s == "ease") { b.calcMode = 2; b.spline[0]=0.25f; b.spline[1]=0.1f; b.spline[2]=0.25f; b.spline[3]=1.f; }
    else if (s == "ease-in") { b.calcMode = 2; b.spline[0]=0.42f; b.spline[1]=0.f; b.spline[2]=1.f; b.spline[3]=1.f; }
    else if (s == "ease-out") { b.calcMode = 2; b.spline[0]=0.f; b.spline[1]=0.f; b.spline[2]=0.58f; b.spline[3]=1.f; }
    else if (s == "ease-in-out") { b.calcMode = 2; b.spline[0]=0.42f; b.spline[1]=0.f; b.spline[2]=0.58f; b.spline[3]=1.f; }
    else if (s.compare(0, 13, "cubic-bezier(") == 0) {
        std::vector<float> ns;
        if (parseNums(s.substr(13), ns) && ns.size() >= 4) {
            b.calcMode = 2;
            b.spline[0] = ns[0]; b.spline[1] = ns[1]; b.spline[2] = ns[2]; b.spline[3] = ns[3];
        }
    }
}

// animation 声明文本(简写或长属性) → 绑定; 返回是否有 name。统一按 ';' 分条:
// key=="animation"=简写 rhs; key∈{animation-name/-duration/-delay/...}=长属性。
static bool cssParseAnimDecl(const std::string& decl, AnimBinding& b) {
    std::string s = trim(decl);
    std::string nm, durS, delayS, iterS, dirS, fillS, tfS;
    bool shorthandRhs = false;
    for (auto& tok : split(s, ';')) {
        std::string d = trim(tok);
        size_t c = d.find(':');
        if (c == std::string::npos) continue;
        std::string k = trim(d.substr(0, c));
        std::string v = trim(d.substr(c + 1));
        for (auto& ch : k) ch = (char)tolower((unsigned char)ch);
        if (k == "animation") { shorthandRhs = true; }
        else if (k == "animation-name") nm = v;
        else if (k == "animation-duration") durS = v;
        else if (k == "animation-delay") delayS = v;
        else if (k == "animation-iteration-count") iterS = v;
        else if (k == "animation-direction") dirS = v;
        else if (k == "animation-fill-mode") fillS = v;
        else if (k == "animation-timing-function") tfS = v;
    }
    if (shorthandRhs) {
        // 简写 rhs(空格分词; cubic-bezier()/steps() 带括号整体取): 时间值首个=dur
        // 次个=delay; 无单位纯整数=迭代数; 函数/关键字各自识别; 剩余=动画名
        std::string rhs;
        {   // 取 "animation:" 之后的 rhs
            size_t cp = s.find(':');
            size_t cs = s.find(';', cp);
            rhs = trim(s.substr(cp + 1, cs == std::string::npos ? std::string::npos : cs - cp - 1));
        }
        std::vector<std::string> toks;
        size_t q = 0;
        while (q < rhs.size()) {
            while (q < rhs.size() && (rhs[q] == ' ' || rhs[q] == '\t')) q++;
            size_t r = q;
            if (r < rhs.size() && rhs[r] == 'c' && rhs.compare(r, 13, "cubic-bezier(") == 0) {
                r = rhs.find(')', r); r = (r == std::string::npos) ? rhs.size() : r + 1;
            } else if (r < rhs.size() && rhs[r] == 's' && rhs.compare(r, 5, "steps") == 0) {
                r = rhs.find(')', r); r = (r == std::string::npos) ? rhs.size() : r + 1;
            } else {
                while (r < rhs.size() && rhs[r] != ' ' && rhs[r] != '\t') r++;
            }
            if (r > q) toks.push_back(rhs.substr(q, r - q));
            q = r;
        }
        std::string leftover;
        bool timeSeen = false;
        for (auto& tk : toks) {
            std::string low = tk; for (auto& ch : low) ch = (char)tolower((unsigned char)ch);
            if (low == "infinite") iterS = "infinite";
            else if (low == "alternate" || low == "reverse" || low == "alternate-reverse") dirS = low;
            else if (low == "forwards" || low == "backwards" || low == "both" || low == "none") fillS = low;
            else if (low == "normal" || low == "running" || low == "paused") { /* 缺省 */ }
            else if (low == "linear" || low.compare(0, 4, "ease") == 0 ||
                     low.compare(0, 13, "cubic-bezier(") == 0 || low.compare(0, 5, "steps") == 0) tfS = low;
            else {
                float v;
                bool isTime = !low.empty() && (isdigit((unsigned char)low[0]) || low[0] == '.') && parseTimeVal(low, v);
                bool bareInt = isTime && low.find('s') == std::string::npos &&
                               low.find('.') == std::string::npos;
                if (isTime && !bareInt) { if (!timeSeen) { durS = low; timeSeen = true; } else delayS = low; }
                else if (bareInt) iterS = low;
                else leftover = tk;
            }
        }
        if (nm.empty()) nm = leftover;
    }
    if (nm.empty() || nm == "none") return false;
    b.name = nm;
    if (!durS.empty()) parseTimeVal(durS, b.dur);
    if (!delayS.empty()) parseTimeVal(delayS, b.delay); else b.delay = 0.f;
    if (!iterS.empty()) b.repeat = (iterS == "infinite") ? -1 : std::max(1, atoi(iterS.c_str()));
    if (!dirS.empty()) {
        std::string d = dirS; for (auto& ch : d) ch = (char)tolower((unsigned char)ch);
        b.dir = (d == "alternate") ? 1 : (d == "reverse") ? 2 : (d == "alternate-reverse") ? 3 : 0;
    }
    if (!fillS.empty()) {
        std::string f = fillS; for (auto& ch : f) ch = (char)tolower((unsigned char)ch);
        b.forwards = (f == "forwards" || f == "both");
        b.backwards = (f == "backwards" || f == "both");
    }
    if (!tfS.empty()) cssParseTimingFn(tfS, b); else b.calcMode = 2;   // CSS 默认 ease
    return true;
}

// 轨道 → SMIL 元素串(编辑后载体/导出注入权威; CSS=合成 animate)。attributeName
// 含 transform 类型时输出 animateTransform type="…"(translate/scale/rotate/…)。
std::string synthSmilElement(const Track& tr) {
    // (#3332) motion 轨道重生成: animateMotion path + rotate + 时间属性全字段保真
    if (tr.isMotion) {
        std::string s = "<animateMotion path=\"" + tr.motionPath + "\"";
        if (tr.motionRotateMode == 1) s += " rotate=\"auto\"";
        else if (tr.motionRotateMode == 2) {
            char bf[32]; snprintf(bf, sizeof bf, " rotate=\"%g\"", (double)tr.motionRotateDeg); s += bf;
        }
        s += " dur=\""; { char bf[32]; snprintf(bf, sizeof bf, "%gs", (double)tr.dur); s += bf; }
        s += "\"";
        if (tr.repeatCount < 0) s += " repeatCount=\"indefinite\"";
        else if (tr.repeatCount > 1) { char bf[32]; snprintf(bf, sizeof bf, " repeatCount=\"%d\"", tr.repeatCount); s += bf; }
        if (tr.begin > 0.f) { char bf[32]; snprintf(bf, sizeof bf, " begin=\"%gs\"", (double)tr.begin); s += bf; }
        if (tr.end >= 0.f) { char bf[32]; snprintf(bf, sizeof bf, " end=\"%gs\"", (double)tr.end); s += bf; }
        if (tr.repeatDur > 0.f) { char bf[32]; snprintf(bf, sizeof bf, " repeatDur=\"%gs\"", (double)tr.repeatDur); s += bf; }
        if (tr.additive == 1) s += " additive=\"sum\"";
        else if (tr.additive == 2) s += " additive=\"base\"";
        if (tr.accumulate) s += " accumulate=\"sum\"";
        if (tr.freeze) s += " fill=\"freeze\"";
        if (!tr.targetId.empty() && tr.targetId[0] != '@') s += " href=\"#" + tr.targetId + "\"";
        s += "/>";
        return s;
    }
    bool isXform = tr.attribute == "translate" || tr.attribute == "scale" ||
                   tr.attribute == "rotate" || tr.attribute == "skewX" ||
                   tr.attribute == "skewY";
    std::string tag = isXform ? "animateTransform" : "animate";
    std::string s = "<" + tag;
    if (isXform) s += " attributeName=\"transform\" type=\"" + tr.attribute + "\"";
    else if (!tr.attribute.empty()) s += " attributeName=\"" + tr.attribute + "\"";
    s += " values=\"";
    for (size_t i = 0; i < tr.keys.size(); i++) s += (i ? ";" : "") + tr.keys[i].value;
    // (#3085 F11-问题2) calcMode="paced" 仅 animateMotion 合法, 本函数产出的
    // animate/animateTransform 写 paced = 非法 → 播放器退化(离散/默认)。统一预
    // 折算 linear + 等速等价 keyTimes(见 pacedToLinearTimes)。
    const bool emitPaced = !tr.keys.empty() && tr.keys[0].calcMode == 3;
    const std::vector<float> ktLinear = emitPaced ? pacedToLinearTimes(tr.keys)
                                                  : std::vector<float>();
    s += "\" keyTimes=\"";
    for (size_t i = 0; i < tr.keys.size(); i++) {
        const float kt = emitPaced ? (i < ktLinear.size() ? ktLinear[i] : tr.keys[i].t)
                                   : tr.keys[i].t;
        char bf[32]; snprintf(bf, sizeof bf, "%s%g", i ? ";" : "", (double)kt); s += bf;
    }
    s += "\" dur=\""; { char bf[32]; snprintf(bf, sizeof bf, "%gs", (double)tr.dur); s += bf; }
    s += "\"";
    if (tr.repeatCount < 0) s += " repeatCount=\"indefinite\"";
    else if (tr.repeatCount > 1) { char bf[32]; snprintf(bf, sizeof bf, " repeatCount=\"%d\"", tr.repeatCount); s += bf; }
    if (tr.begin > 0.f) { char bf[32]; snprintf(bf, sizeof bf, " begin=\"%gs\"", (double)tr.begin); s += bf; }
    if (tr.end >= 0.f) { char bf[32]; snprintf(bf, sizeof bf, " end=\"%gs\"", (double)tr.end); s += bf; }
    if (tr.repeatDur > 0.f) { char bf[32]; snprintf(bf, sizeof bf, " repeatDur=\"%gs\"", (double)tr.repeatDur); s += bf; }
    if (tr.additive == 1) s += " additive=\"sum\"";
    else if (tr.additive == 2) s += " additive=\"base\"";
    if (tr.accumulate) s += " accumulate=\"sum\"";
    if (tr.freeze) s += " fill=\"freeze\"";
    if (!tr.keys.empty() && tr.keys[0].calcMode == 1) s += " calcMode=\"discrete\"";
    // (#3085 F11-问题2) paced 已在 keyTimes 预折算, 不再输出(非法值退化=离散);
    // fcc-interp=等速标记(导入还原 frameInterp=4), fcc-fr=折算**前**的帧边界串
    // (导入按此还原帧时刻/帧时长, hold 尾键不含) — 外部播放器忽略未知属性。
    else if (!tr.keys.empty() && tr.keys[0].calcMode == 3) {
        s += " fcc-interp=\"4\" fcc-fr=\"";
        for (size_t i = 0; i < tr.keys.size(); i++) {
            const auto& k = tr.keys[i];
            const bool holdTail = (i > 0 && i + 1 == tr.keys.size() &&
                                   std::abs((double)k.t - 1.0) < 1e-6 &&
                                   k.value == tr.keys[i - 1].value);
            if (holdTail) break;
            char bf[24];
            snprintf(bf, sizeof bf, "%s%.6g", i ? ";" : "", (double)k.t);
            s += bf;
        }
        s += "\"";
    }
    else if (!tr.keys.empty() && tr.keys[0].calcMode == 2) {
        s += " calcMode=\"spline\" keySplines=\"";
        for (size_t i = 0; i + 1 < tr.keys.size(); i++)
            { char bf[64]; snprintf(bf, sizeof bf, "%s%g %g %g %g", i ? "; " : "", tr.keys[i].spline[0], tr.keys[i].spline[1], tr.keys[i].spline[2], tr.keys[i].spline[3]); s += bf; }
        s += "\"";
    }
    if (!tr.targetId.empty() && tr.targetId[0] != '@') s += " href=\"#" + tr.targetId + "\"";
    s += "/>";
    return s;
}

// CSS 轨道 → 合成 SMIL 元素串(fcc T token 载体; 导出重生成按 isCss/cssName 走 CSS)
static std::string cssSynthSmil(const Track& tr) {
    return synthSmilElement(tr);
}

void parseCssAnimations(const std::string& svgText, std::vector<Track>& out) {
    // 元素扫描辅助: 逐元素 (tag,id,class,style)。@keyframes 展开 + animation
    // 绑定匹配(.class/tag/内联) → 逐属性独立轨道(时间参数归一)。CSS 特有语义
    // (direction/fill-mode/backwards)存扩展字段; rawXml=合成 SMIL 元素串
    // (fcc 载体往返用, 导出重生成按 isCss/扩展字段另走 CSS 语法)。
    // 1) <style> 体收集( defs 内外均可能)
    std::string css;
    {
        size_t pos = 0;
        while ((pos = svgText.find("<style", pos)) != std::string::npos) {
            size_t gt = tagEndPos(svgText, pos);
            if (gt == std::string::npos) break;
            size_t close = svgText.find("</style", gt);
            if (close == std::string::npos) break;
            css += svgText.substr(gt + 1, close - gt - 1) + "\n";
            pos = close + 1;
        }
    }
    if (css.empty()) return;
    // 去注释
    {
        std::string clean; size_t p = 0;
        while (p < css.size()) {
            size_t c = css.find("/*", p);
            if (c == std::string::npos) { clean += css.substr(p); break; }
            clean += css.substr(p, c - p);
            size_t e = css.find("*/", c + 2);
            p = (e == std::string::npos) ? css.size() : e + 2;
        }
        css.swap(clean);
    }
    // 2) @keyframes 展开: name → (off,prop,value) 表
    struct KfRule { std::string name; std::vector<KeyframeDef> kf; };
    std::vector<KfRule> kfRules;
    {
        size_t pos = 0;
        while ((pos = css.find("@keyframes", pos)) != std::string::npos) {
            size_t p = pos + 10;
            while (p < css.size() && (css[p] == ' ' || css[p] == '\t' || css[p] == '\n')) p++;
            size_t q = p;
            while (q < css.size() && css[q] != '{' && css[q] != ' ' && css[q] != '\t' && css[q] != '\n') q++;
            std::string name = css.substr(p, q - p);
            size_t block = css.find('{', q);
            if (block == std::string::npos) break;
            int depth = 1; size_t e = block + 1;
            while (e < css.size() && depth > 0) {
                if (css[e] == '{') depth++;
                else if (css[e] == '}') depth--;
                e++;
            }
            std::string inner = css.substr(block + 1, e - block - 2);
            KfRule rule; rule.name = name;
            // 帧选择器: 0%/from / 50% / 100%/to → { decls }
            size_t r = 0;
            while (r < inner.size()) {
                size_t rb = inner.find('{', r);
                if (rb == std::string::npos) break;
                std::string sel = trim(inner.substr(r, rb - r));
                size_t re = inner.find('}', rb);
                if (re == std::string::npos) break;
                std::string decls = inner.substr(rb + 1, re - rb - 1);
                for (auto& stok : split(sel, ',')) {
                    std::string s = trim(stok);
                    float off = 0.f;
                    if (s == "from") off = 0.f;
                    else if (s == "to") off = 1.f;
                    else if (!s.empty() && s.back() == '%') off = std::clamp((float)numOr0(s) / 100.f, 0.f, 1.f);
                    else { continue; }   // 非百分比选择器忽略
                    for (auto& dtok : split(decls, ';')) {
                        std::string d = trim(dtok);
                        size_t c = d.find(':');
                        if (c == std::string::npos) continue;
                        std::string prop = trim(d.substr(0, c));
                        std::string val = trim(d.substr(c + 1));
                        for (auto& ch : prop) ch = (char)tolower((unsigned char)ch);
                        if (prop == "animation-timing-function") continue;   // 逐段缓动下方处理
                        KeyframeDef kd; kd.off = off; kd.prop = prop; kd.value = val;
                        rule.kf.push_back(kd);
                    }
                }
                r = re + 1;
            }
            if (!rule.kf.empty()) kfRules.push_back(std::move(rule));
            pos = e;
        }
    }
    if (kfRules.empty()) return;
    // 3) 绑定规则: selector { ... animation ... } — 逐规则扫描(声明块级)
    struct SelBinding { std::string sel; AnimBinding b; };
    std::vector<SelBinding> bindings;
    {
        size_t pos = 0;
        while (pos < css.size()) {
            size_t rb = css.find('{', pos);
            if (rb == std::string::npos) break;
            if (css.compare(pos, 10, "@keyframes") == 0 || css.compare(pos, 12, "@media") == 0) {
                // @块整体跳过(平衡)
                int depth = 1; size_t e = rb + 1;
                while (e < css.size() && depth > 0) { if (css[e] == '{') depth++; else if (css[e] == '}') depth--; e++; }
                pos = e; continue;
            }
            size_t re = css.find('}', rb);
            if (re == std::string::npos) break;
            std::string sel = trim(css.substr(pos, rb - pos));
            std::string body = css.substr(rb + 1, re - rb - 1);
            // animation(简写)或 animation-* 长属性
            size_t ap = body.find("animation");
            if (ap != std::string::npos) {
                // 从声明起始到 ';' 取完整声明段
                size_t ds = body.rfind(';', ap); ds = (ds == std::string::npos) ? 0 : ds + 1;
                size_t de = body.find(';', ap + 9); de = (de == std::string::npos) ? body.size() : de;
                AnimBinding b;
                if (cssParseAnimDecl(body.substr(ds, de - ds), b)) {
                    for (auto& stok : split(sel, ',')) {
                        std::string s = trim(stok);
                        if (!s.empty()) bindings.push_back({s, b});
                    }
                }
            }
            pos = re + 1;
        }
    }
    // 4) 元素扫描: id/class/style/tag → 匹配绑定 → @keyframes 展开轨道。
    //    defsDepth/display:none/shape 计数与 image_decoder svgPreScanShapes 同口径
    //    (无 id 元素合成 "@shapeN" 目标 = 预扫描 docShapeIdx)。
    size_t pos = 0;
    int defsDepth = 0, shapeCount = 0;
    auto isShapeTag = [](const std::string& n) {
        return n == "path" || n == "rect" || n == "circle" || n == "ellipse" ||
               n == "line" || n == "polyline" || n == "polygon";
    };
    while (pos < svgText.size()) {
        size_t lt = svgText.find('<', pos);
        if (lt == std::string::npos) break;
        if (svgText.compare(lt, 4, "<!--") == 0) {
            size_t e = svgText.find("-->", lt + 4);
            pos = (e == std::string::npos) ? svgText.size() : e + 3;
            continue;
        }
        if (lt + 1 < svgText.size() && (svgText[lt+1] == '?' || svgText[lt+1] == '!')) {
            size_t e = svgText.find('>', lt + 2);
            pos = (e == std::string::npos) ? svgText.size() : e + 1;
            continue;
        }
        size_t gt = tagEndPos(svgText, lt);
        if (gt == std::string::npos) break;
        std::string body = svgText.substr(lt + 1, gt - lt - 1);
        bool selfClose = !body.empty() && body.back() == '/';
        std::string nm = body;
        size_t e0 = nm.find_first_of(" \t\r\n");
        if (e0 != std::string::npos) nm.resize(e0);
        if (nm == "defs") { if (!selfClose) defsDepth++; pos = gt + 1; continue; }
        if (!nm.empty() && nm[0] == '/' && defsDepth > 0) { defsDepth--; pos = gt + 1; continue; }
        pos = gt + 1;
        if (nm.empty()) continue;
        if (defsDepth > 0) continue;                      // defs 内容不参与(同预扫描口径)
        if (isShapeTag(nm)) {
            // (#3353) opacity=0 形状入序(与 image_decoder svgPreScanShapes/visShapes
            // 口径对齐, 防 @shapeN 文档序索引错位)
            std::string disp;
            xattr(body, "display", disp);
            if (disp != "none") shapeCount++;
        }
        int myShapeIdx = isShapeTag(nm) ? shapeCount - 1 : -1;
        std::string idv, cls, stylev;
        xattr(body, "id", idv);
        xattr(body, "class", cls);
        xattr(body, "style", stylev);
        {   // display:none 元素不参与绑定(预扫描同口径: 该 shape 不入序)
            std::string disp;
            if (xattr(body, "display", disp) && disp == "none") continue;
        }
        // 候选绑定: 选择器 .class / tag / 内联 style
        std::vector<AnimBinding> cands;
        if (!stylev.empty()) {
            AnimBinding b;
            if (cssParseAnimDecl("animation:" + stylev, b)) cands.push_back(b);
        }
        for (const auto& sb : bindings) {
            bool hit = false;
            if (!sb.sel.empty() && sb.sel[0] == '.') {
                std::string want = sb.sel.substr(1);
                for (auto& cl : split(cls, ' '))
                    if (trim(cl) == want) { hit = true; break; }
            } else if (sb.sel == nm) hit = true;
            if (hit) cands.push_back(sb.b);
        }
        if (cands.empty()) continue;
        for (const auto& b : cands) {
            // 匹配 name 的 @keyframes → 逐属性分组展开
            const KfRule* rule = nullptr;
            for (const auto& r : kfRules) if (r.name == b.name) { rule = &r; break; }
            if (!rule) continue;
            // 按属性分组(同属性多帧=一条轨道; 不同属性=独立轨道)
            std::vector<std::string> props;
            for (const auto& kd : rule->kf)
                if (std::find(props.begin(), props.end(), kd.prop) == props.end()) props.push_back(kd.prop);
            for (const auto& prop : props) {
                Track tr;
                tr.isCss = true;
                tr.cssDir = b.dir;
                tr.cssBackwards = b.backwards;
                tr.freeze = b.forwards;
                tr.dur = b.dur;
                tr.begin = b.delay > 0.f ? b.delay : 0.f;
                tr.repeatCount = b.repeat;
                // 目标: 元素 id 优先; shape 元素无 id → "@shapeN"(解码期按 docShapeIdx 解析)
                if (!idv.empty()) tr.targetId = idv;
                else if (myShapeIdx >= 0) tr.targetId = "@shape" + std::to_string(myShapeIdx);
                std::string tfx;   // transform 合成: transform 属性动画走类型化轨道
                for (const auto& kd : rule->kf) if (kd.prop == prop) {
                    Key k; k.t = kd.off; k.value = kd.value; k.calcMode = b.calcMode;
                    for (int i = 0; i < 4; i++) k.spline[i] = b.spline[i];
                    tr.keys.push_back(std::move(k));
                    if (prop == "transform") tfx += kd.value + ";";
                }
                std::sort(tr.keys.begin(), tr.keys.end(), [](const Key& a, const Key& b2) { return a.t < b2.t; });
                if (tr.keys.size() < 1) continue;
                if (prop == "transform") {
                    // transform 关键帧 → 首帧类型作为 attribute 口径(CSS 全矩阵近似:
                    // 取 translate/rotate/scale 分量, 与 SMIL animateTransform 同域)
                    tr.attribute = "css-transform";
                } else {
                    tr.attribute = prop;   // opacity/fill/stroke/stroke-width/... 
                }
                tr.rawXml = cssSynthSmil(tr);   // 合成 SMIL 串(fcc T token 载体)
                tr.cssName = rule->name;        // @keyframes 名(导出 CSS 重生成定位)
                out.push_back(std::move(tr));
            }
        }
    }
}

// ── 求值 ──
static bool valueFromKey(const std::string& v, Value& out) {
    if (v.empty()) return false;
    uint8_t col[4];
    if (parseColor(v, col)) { out.kind = Value::Color; memcpy(out.col, col, 4); return true; }
    std::vector<float> ns;
    if (parseNums(v, ns)) {
        if (ns.size() == 1) { out.kind = Value::Num; out.num = ns[0]; }
        else { out.kind = Value::NumList; out.nums = std::move(ns); }
        return true;
    }
    return false;
}

// cubic-bezier(x1,y1,x2,y2) 缓动: 输入 u(时间比) → 输出进度比。牛顿+二分兜底。
// (#3067 F5) 导出供FcpAnimPlayer像素插值共用(样条时间重整同数学)。
float bezierEase(const float sp[4], float u) {
    if (u <= 0.f) return 0.f;
    if (u >= 1.f) return 1.f;
    float x1 = std::clamp(sp[0], 0.f, 1.f), y1 = sp[1], x2 = std::clamp(sp[2], 0.f, 1.f), y2 = sp[3];
    auto bez = [](float a, float b, float t) {
        float mt = 1.f - t;
        return 3.f * mt * mt * t * a + 3.f * mt * t * t * b + t * t * t;
    };
    float lo = 0.f, hi = 1.f, t = u;
    for (int i = 0; i < 24; i++) {
        float x = bez(x1, x2, t);
        if (std::fabs(x - u) < 1e-4f) break;
        if (x < u) lo = t; else hi = t;
        // 牛顿步(导数)与二分混合: 导数退化时纯二分
        float d = 3.f * (1.f - t) * (1.f - t) * x1 + 6.f * (1.f - t) * t * (x2 - x1) + 3.f * t * t * (1.f - x2);
        t = (d > 1e-6f) ? std::clamp(t - (x - u) / d, lo, hi) : (lo + hi) * 0.5f;
    }
    return bez(y1, y2, std::clamp(t, 0.f, 1.f));
}

// 值距离(paced 等速分段权重)
static float valueDistance(const Value& a, const Value& b) {
    auto distOf = [](const Value& x, const Value& y) -> float {
        double acc = 0;
        if (x.kind == Value::Color && y.kind == Value::Color) {
            for (int i = 0; i < 4; i++) { double d = (int)x.col[i] - (int)y.col[i]; acc += d * d; }
        } else if (x.kind == Value::Num && y.kind == Value::Num) {
            acc = (double)(x.num - y.num) * (x.num - y.num);
        } else if (x.kind == Value::NumList && y.kind == Value::NumList) {
            size_t n = std::min(x.nums.size(), y.nums.size());
            for (size_t i = 0; i < n; i++) acc += (double)(x.nums[i] - y.nums[i]) * (x.nums[i] - y.nums[i]);
        } else return -1.0f;
        return (float)std::sqrt(acc);
    };
    float d = distOf(a, b);
    return (d < 0.f || d < 1e-6f) ? 1.f : d;   // 不可测/零距离=等权1(退化均分)
}

// paced 段真实权重(导出预折算用, 与求值器 valueDistance 的类型口径一致):
// 零距离=0(SMIL paced: 零距离段零时长), 类型不同/不可测=等权1(退化均分)。
static float pacedSegWeight(const Value& a, const Value& b) {
    if (a.kind == Value::Color && b.kind == Value::Color) {
        double acc = 0;
        for (int i = 0; i < 4; i++) { double d = (int)a.col[i] - (int)b.col[i]; acc += d * d; }
        return (float)std::sqrt(acc);
    }
    if (a.kind == Value::Num && b.kind == Value::Num) return std::abs(a.num - b.num);
    if (a.kind == Value::NumList && b.kind == Value::NumList) {
        const size_t m = std::min(a.nums.size(), b.nums.size());
        double acc = 0;
        for (size_t i = 0; i < m; i++) { double d = a.nums[i] - b.nums[i]; acc += d * d; }
        return (float)std::sqrt(acc);
    }
    return 1.f;
}

std::vector<float> pacedToLinearTimes(const std::vector<Key>& keys) {
    const size_t n = keys.size();
    std::vector<float> out(n, 0.f);
    if (n <= 1) return out;
    std::vector<Value> vals(n);
    bool measurable = true;
    for (size_t i = 0; i < n; i++) {
        if (!valueFromKey(keys[i].value, vals[i]) || vals[i].kind == Value::None) {
            measurable = false;
            break;
        }
    }
    std::vector<float> w(n - 1, 1.f);
    float total = 0.f;
    for (size_t i = 0; i + 1 < n; i++) {
        w[i] = measurable ? pacedSegWeight(vals[i], vals[i + 1]) : 1.f;
        if (w[i] < 0.f) w[i] = 0.f;
        total += w[i];
    }
    if (total <= 1e-6f) {                      // 全同值=按帧等分(无位移恒值)
        for (size_t i = 0; i < n; i++) out[i] = (float)i / (float)(n - 1);
        return out;
    }
    float acc = 0.f;
    for (size_t i = 1; i < n; i++) { acc += w[i - 1]; out[i] = std::min(1.f, acc / total); }
    out[0] = 0.f;
    out[n - 1] = 1.f;                          // keyTimes 末值须=1
    return out;
}

bool lerpValue(const Value& a, const Value& b, float u, Value& out) {
    if (a.kind != b.kind) return false;
    u = std::clamp(u, 0.f, 1.f);
    if (a.kind == Value::Color) {
        for (int i = 0; i < 4; i++) out.col[i] = (uint8_t)(a.col[i] + (b.col[i] - a.col[i]) * u + 0.5f);
        out.kind = Value::Color; return true;
    }
    if (a.kind == Value::Num) { out.kind = Value::Num; out.num = a.num + (b.num - a.num) * u; return true; }
    if (a.kind == Value::NumList && a.nums.size() == b.nums.size()) {
        out.kind = Value::NumList; out.nums.resize(a.nums.size());
        for (size_t i = 0; i < a.nums.size(); i++) out.nums[i] = a.nums[i] + (b.nums[i] - a.nums[i]) * u;
        return true;
    }
    return false;
}

// 轨道表关键帧值缓存(解析一次/轨道; paced 距离与末值需要)
struct EvalCache { std::vector<Value> vals; bool ok = false; };

static bool buildVals(const Track& tr, EvalCache& c) {
    c.vals.clear();
    for (const auto& k : tr.keys) {
        Value v;
        if (!valueFromKey(k.value, v)) return false;
        c.vals.push_back(v);
    }
    return !c.vals.empty();
}

// 段内插值(u∈[0,1] 全局归一化时间) — calcMode 分派 + paced 距离映射
static void interpAt(const Track& tr, double u, Value& out) {
    int n = (int)tr.keys.size();
    if (n == 0) { out.kind = Value::None; return; }   // (#3332) 防御: 空 keys(motion 轨)
    if (n == 1) { out.kind = Value::None; valueFromKey(tr.keys[0].value, out); return; }
    const Key& k0 = tr.keys[0];
    if (k0.calcMode == 1) {           // discrete: u 达到第 j+1 帧 keyTime 即切换该帧值
        int i = 0;
        for (int j = 0; j < n - 1; j++) if (u >= tr.keys[j+1].t) i = j + 1;
        out.kind = Value::None; valueFromKey(tr.keys[i].value, out);
        return;
    }
    EvalCache c;
    if (!buildVals(tr, c)) return;
    if (k0.calcMode == 3) {           // paced: 等速 — 段时长∝距离
        // (refine4 P0-1) 填充/消费统一 clamp 到 64 段: 键数>65 的 paced 轨道降级
        // 为前 64 段等速(旧消费循环无上限读 dists[64..] 未初始化栈 = 崩溃级 UB,
        // 且 total 只累加前 64 段语义本就失真)
        float dists[64]; float total = 0.f;
        int segs = std::min(n - 1, 64);
        for (int i = 0; i < segs; i++) { dists[i] = valueDistance(c.vals[i], c.vals[i+1]); total += dists[i]; }
        float want = (float)u * total, acc = 0.f;
        for (int i = 0; i < segs; i++) {
            if (want <= acc + dists[i] || i == segs - 1) {
                float su = dists[i] > 0.f ? (want - acc) / dists[i] : 1.f;
                lerpValue(c.vals[i], c.vals[i+1], su, out);
                return;
            }
            acc += dists[i];
        }
        out = c.vals.back(); return;
    }
    int i = 0;
    for (int j = 0; j < n - 1; j++) if (u >= tr.keys[j].t) i = j;
    float span = tr.keys[i+1].t - tr.keys[i].t;
    float su = span > 1e-6f ? (float)((u - tr.keys[i].t) / span) : 1.f;
    if (tr.keys[i].calcMode == 2) su = bezierEase(tr.keys[i].spline, su);
    lerpValue(c.vals[i], c.vals[i+1], std::clamp(su, 0.f, 1.f), out);
}

// 时间轴求值(与值域无关): 激活状态 + 循环内进度 u(方向处理后) + 已完成轮数 iter。
// SMIL: begin/dur/repeatCount/repeatDur/end/freeze; CSS: direction/fill-mode。
static bool trackTiming(const Track& tr, double t, float& u, int& iter) {
    if ((tr.keys.empty() && !tr.isMotion) || tr.dur <= 0.f) return false;   // (#3332) motion 轨无 keys
    double rel = t - tr.begin;
    double activeDur;
    if (tr.repeatDur > 0.f) activeDur = tr.repeatDur;
    else if (tr.repeatCount < 0) activeDur = 1e18;
    else activeDur = (double)tr.dur * tr.repeatCount;
    if (tr.end >= 0.f && activeDur > tr.end - tr.begin) activeDur = tr.end - tr.begin;
    if (activeDur <= 0.f) return false;
    if (rel < 0.0) {
        if (!tr.cssBackwards) return false;
        u = 0.f; iter = 0; return true;
    }
    if (rel >= activeDur) {
        if (!tr.freeze) return false;
        u = 1.f; iter = tr.repeatCount > 0 ? tr.repeatCount - 1 : 0;
        return true;
    }
    double uu = rel / (double)tr.dur;
    iter = (int)std::floor(uu);
    float cu = (float)(uu - iter);
    if (tr.cssDir) {
        bool rev = (tr.cssDir == 2) || ((tr.cssDir == 1 && (iter & 1)) || (tr.cssDir == 3 && !(iter & 1)));
        if (rev) cu = 1.f - cu;
    }
    u = cu;
    return true;
}

bool evalTrack(const Track& tr, double t, Value& out, float* outU, int* outIter) {
    out.kind = Value::None;
    if (tr.isMotion) return false;   // (#3332) motion 轨非值轨(applyTarget motion 分支专用)
    float u = 0.f; int iter = 0;
    if (!trackTiming(tr, t, u, iter)) return false;
    if (outU) *outU = u;
    if (outIter) *outIter = iter;
    interpAt(tr, u, out);
    return out.kind != Value::None;
}

// (#3158) 几何轨道求值: 时间轴同 interpAt 语义(discrete/线性段插值),
// 值域=子路径锚点表(结构一致时逐点 lerp, 不一致退化离散帧切换)。
bool evalTrackGeo(const Track& tr, double t, int curveIdx, std::vector<float>& outPts) {
    outPts.clear();
    // (#3363) 堆踩坏防御: 轨道内vector指针域合法性(用户态范围; 空=0合法)。
    // 布局敏感的越界写会把 begin 等字段踩成 -1/碎片 → 本函数读崩 → 每帧
    // SEH 中断 physics 渲染链(路面/肢体残缺与实例挂死的直接成因)。踩坏时
    // 跳过本轨求值并一次性告警(渲染链不中断); 根因(上游写越界)另行追查。
    {
        auto okPtr = [](const void* p) {
            uintptr_t v = (uintptr_t)p;
            return v == 0 || (v >= 0x10000 && v < 0x7FF000000000ull);
        };
        if (!okPtr(tr.targetCurves.data()) || !okPtr(tr.geoKeys.data()) ||
            !okPtr(tr.geoSubOf.data()) || !okPtr(tr.keys.data())) {
            static int s_bad = 0;
            if (s_bad++ < 4)
                fprintf(stderr, "[svganim] evalTrackGeo坏轨防御: tr=%p ci=%d tcData=%p "
                                "gkData=%p gsData=%p keysData=%p (踩坏, 跳过)\n",
                        (const void*)&tr, curveIdx, (const void*)tr.targetCurves.data(),
                        (const void*)tr.geoKeys.data(), (const void*)tr.geoSubOf.data(),
                        (const void*)tr.keys.data());
            return false;
        }
    }
    if (tr.geoKeys.empty() || tr.targetCurves.empty()) return false;
    int sub = -1;
    for (size_t k = 0; k < tr.targetCurves.size() && k < tr.geoSubOf.size(); k++)
        if (tr.targetCurves[k] == curveIdx) { sub = tr.geoSubOf[k]; break; }
    if (sub < 0) return false;
    float u = 0.f; int iter = 0;
    if (!trackTiming(tr, t, u, iter)) return false;
    const size_t nk = tr.geoKeys.size();
    if (nk == 0 || nk > tr.keys.size() || sub >= (int)tr.geoKeys[0].size()) return false;
    const std::vector<float>& f0 = tr.geoKeys[0][sub];
    if (f0.empty()) return false;
    if (nk == 1) { outPts = f0; return true; }
    // discrete: u 达到第 j+1 帧 keyTime 即切换该帧值
    int i = 0;
    for (int j = 0; j + 1 < (int)nk; j++) if (u >= tr.keys[j+1].t) i = j + 1;
    if (i + 1 >= (int)nk || tr.keys.empty() || (tr.keys[0].calcMode == 1)) {
        if (i < (int)nk && sub < (int)tr.geoKeys[i].size()) outPts = tr.geoKeys[i][sub];
        return !outPts.empty();
    }
    // 线性段: keys[i].t..keys[i+1].t 内插值(表结构一致才 lerp, 否则取段首帧)
    if (i < (int)nk && i + 1 < (int)nk &&
        sub < (int)tr.geoKeys[i].size() && sub < (int)tr.geoKeys[i+1].size()) {
        const std::vector<float>& a = tr.geoKeys[i][sub];
        const std::vector<float>& b = tr.geoKeys[i+1][sub];
        if (!a.empty() && a.size() == b.size()) {
            float span = tr.keys[i+1].t - tr.keys[i].t;
            float su = span > 1e-6f ? (float)((u - tr.keys[i].t) / span) : 1.f;
            outPts.resize(a.size());
            for (size_t q = 0; q < a.size(); q++)
                outPts[q] = a[q] + (b[q] - a[q]) * su;
            return true;
        }
        outPts = a;
        return !outPts.empty();
    }
    return false;
}

// ── transform 轨道 → 仿射 ──
static void xfIdentity(float m[6]) { m[0] = 1; m[1] = 0; m[2] = 0; m[3] = 1; m[4] = 0; m[5] = 0; }
static void xfMul(const float a[6], const float b[6], float out[6]) {   // out = a·b(nsvg 行向量约定同 nsvg__xformMultiply)
    out[0] = a[0]*b[0] + a[2]*b[1];
    out[1] = a[1]*b[0] + a[3]*b[1];
    out[2] = a[0]*b[2] + a[2]*b[3];
    out[3] = a[1]*b[2] + a[3]*b[3];
    out[4] = a[0]*b[4] + a[2]*b[5] + a[4];
    out[5] = a[1]*b[4] + a[3]*b[5] + a[5];
}

// 单条 transform 函数串(translate(a[,b])/scale(a[,b])/rotate(a[,cx,cy])/skewX(a)/skewY(a)/matrix(...)) → 仿射
static bool parseXformFn(const std::string& s, float m[6]) {
    std::string t = trim(s);
    xfIdentity(m);
    size_t open = t.find('(');
    if (open == std::string::npos) return false;
    std::string fn = trim(t.substr(0, open));
    std::vector<float> ns;
    parseNums(t.substr(open + 1), ns);
    const float PI = kPi;
    if (fn == "translate") {
        m[4] = ns.size() > 0 ? ns[0] : 0.f;
        m[5] = ns.size() > 1 ? ns[1] : 0.f;
    } else if (fn == "scale") {
        m[0] = ns.size() > 0 ? ns[0] : 1.f;
        m[3] = (ns.size() > 1) ? ns[1] : (ns.size() > 0 ? ns[0] : 1.f);
    } else if (fn == "rotate") {
        float a = (ns.size() > 0 ? ns[0] : 0.f) * PI / 180.f;
        float c = std::cos(a), s2 = std::sin(a);
        m[0] = c; m[1] = s2; m[2] = -s2; m[3] = c;
        if (ns.size() >= 3) {   // rotate(a,cx,cy)=T·R·T⁻¹
            float cx = ns[1], cy = ns[2];
            m[4] = cx - c * cx + s2 * cy;
            m[5] = cy - s2 * cx - c * cy;
        }
    } else if (fn == "skewX") {
        float a = (ns.size() > 0 ? ns[0] : 0.f) * PI / 180.f;
        m[2] = std::tan(a);
    } else if (fn == "skewY") {
        float a = (ns.size() > 0 ? ns[0] : 0.f) * PI / 180.f;
        m[1] = std::tan(a);
    } else if (fn == "matrix") {
        if (ns.size() >= 6) { m[0]=ns[0]; m[1]=ns[1]; m[2]=ns[2]; m[3]=ns[3]; m[4]=ns[4]; m[5]=ns[5]; }
        else return false;
    } else return false;
    return true;
}

bool trackToMatrix(const Track& tr, const Value& v, float out[6]) {
    xfIdentity(out);
    if (tr.attribute == "css-transform") {
        // CSS transform 关键帧=函数列表串; 数值插值不可行 → 按当前帧原文再解析
        return false;
    }
    if (tr.attribute == "transform") {
        // animate attributeName="transform" values="translate(...);scale(...)" 逐值=完整列表
        return false;   // 由 css-transform 同口径处理(调用方按 keys value 串解析)
    }
    if (v.kind == Value::Num) {
        std::string fn = tr.attribute + "(" + std::to_string(v.num) + ")";
        return parseXformFn(fn, out);
    }
    if (v.kind == Value::NumList) {
        std::string fn = tr.attribute + "(";
        for (size_t i = 0; i < v.nums.size(); i++) fn += (i ? "," : "") + std::to_string(v.nums[i]);
        fn += ")";
        return parseXformFn(fn, out);
    }
    return false;
}

// (#3158) 仿射逆(行向量 6 元)
static void xfInverse(const float m[6], float out[6]) {
    float det = m[0]*m[3] - m[1]*m[2];
    if (std::fabs(det) < 1e-12f) { xfIdentity(out); return; }
    float inv = 1.f / det;
    out[0] =  m[3]*inv; out[1] = -m[1]*inv;
    out[2] = -m[2]*inv; out[3] =  m[0]*inv;
    out[4] = (m[2]*m[5] - m[3]*m[4])*inv;
    out[5] = (m[1]*m[4] - m[0]*m[5])*inv;
}

void xformDomAdjust(const float hostL[6], const float hostR[6],
                    const float m[6], float out[6]) {
    // (#3290根修) out = hostL·m·hostR⁻¹(行向量复合; 双恒等直通)。
    // 旧式 hostL⁻¹·m·hostR 方向反: replace 语义 base=p·selfT·A、新锚点=p·M·A
    // → X=(selfT·A)⁻¹? 行向量下 X=hostL·m·hostR⁻¹ 才使 base·X=p·M·A
    // (辐条 rotate 绕画布原点大圈乱飞根因; s5.svg 首个栈深≥2+祖先transform
    // SVG 显形 — 旧 clipChain=I 世界 hostL=hostR=S=I 直通掩盖)。
    static const float kTol = 1e-6f;
    bool idL = std::fabs(hostL[0]-1.f) < kTol && std::fabs(hostL[1]) < kTol &&
                std::fabs(hostL[2]) < kTol && std::fabs(hostL[3]-1.f) < kTol &&
                std::fabs(hostL[4]) < kTol && std::fabs(hostL[5]) < kTol;
    bool idR = std::fabs(hostR[0]-1.f) < kTol && std::fabs(hostR[1]) < kTol &&
                std::fabs(hostR[2]) < kTol && std::fabs(hostR[3]-1.f) < kTol &&
                std::fabs(hostR[4]) < kTol && std::fabs(hostR[5]) < kTol;
    if (idL && idR) { memcpy(out, m, 24); return; }
    float inv[6], t1[6];
    xfInverse(hostR, inv);
    xfMul(hostL, m, t1);
    xfMul(t1, inv, out);
}

// 完整 transform 列表串(函数序列左乘合成) → 仿射; 失败=false
static bool parseXformList(const std::string& s, float m[6]) {
    xfIdentity(m);
    size_t p = 0;
    bool any = false;
    while (p < s.size()) {
        while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == ',')) p++;
        if (p >= s.size()) break;
        size_t open = s.find('(', p);
        if (open == std::string::npos) break;
        size_t close = s.find(')', open);
        if (close == std::string::npos) break;
        float fn[6];
        if (!parseXformFn(s.substr(p, close - p + 1), fn)) { p = close + 1; continue; }
        float acc[6]; xfMul(m, fn, acc); memcpy(m, acc, 24);
        any = true;
        p = close + 1;
    }
    return any;
}

// (#3363交互) parseXformList 导出面(命中测试: 与渲染同矩阵语义应用到元素bbox)
bool parseXformMatrix(const std::string& s, float out[6]) {
    return parseXformList(s, out);
}

// ── 目标合成 ──
void applyTarget(const std::vector<const Track*>& tracks, double t,
                 const Base& base, Overrides& ovr) {
    xfIdentity(ovr.xform);
    for (const Track* tp : tracks) {
        const Track& tr = *tp;
        Value v; float u = 0.f; int iter = 0;
        // (#3332) animateMotion: trackTiming→弧长分数插值→translate(pos)·rotate(角)
        // 矩阵(列向量域 T·R=R 先作用), 同 transform 轨域修正/累积管线。
        if (tr.isMotion) {
            if (!trackTiming(tr, t, u, iter)) continue;
            float px = 0.f, py = 0.f, tang = 0.f;
            if (!motionPointAt(tr, u, px, py, tang)) continue;
            float m0[6]; xfIdentity(m0);
            m0[4] = px; m0[5] = py;
            float angRad = (tr.motionRotateMode == 1) ? tang * (kMPi / 180.f)
                         : (tr.motionRotateMode == 2) ? tr.motionRotateDeg * (kMPi / 180.f)
                                                      : 0.f;
            if (angRad != 0.f) {
                float r[6]; xfIdentity(r);
                float c = std::cos(angRad), s = std::sin(angRad);
                r[0] = c; r[1] = s; r[2] = -s; r[3] = c;
                float t2[6]; xfMul(m0, r, t2);   // T·R(旋转先作用于元素局部域)
                memcpy(m0, t2, 24);
            }
            if (tr.hasDom) {
                float adj[6];
                xformDomAdjust(tr.hostL, tr.hostR, m0, adj);
                memcpy(m0, adj, 24);
            }
            float acc[6];
            xfMul(ovr.xform, m0, acc); memcpy(ovr.xform, acc, 24);
            ovr.xformSet = true;
            continue;
        }
        // transform 类: attribute∈{translate,scale,rotate,skewX,skewY} 或列表串型
        bool isXform = tr.attribute == "translate" || tr.attribute == "scale" ||
                       tr.attribute == "rotate" || tr.attribute == "skewX" ||
                       tr.attribute == "skewY" || tr.attribute == "transform" ||
                       tr.attribute == "css-transform";
        if (isXform) {
            float m0[6];
            bool ok = false;
            xfIdentity(m0);
            if (tr.attribute == "css-transform" || tr.attribute == "transform") {
                // 函数列表关键帧: trackTiming 取进度 → 段内矩阵线性混合(同类函数=分量插值精确)
                if (!trackTiming(tr, t, u, iter)) continue;
                int n = (int)tr.keys.size();
                if (n >= 2) {
                    int i = 0; for (int j = 0; j < n - 1; j++) if (u >= tr.keys[j].t) i = j;
                    float mA[6], mB[6];
                    bool okA = parseXformList(tr.keys[i].value, mA);
                    bool okB = parseXformList(tr.keys[i+1].value, mB);
                    if (okA && okB) {
                        float span = tr.keys[i+1].t - tr.keys[i].t;
                        float su = span > 1e-6f ? (float)((u - tr.keys[i].t) / span) : 1.f;
                        if (tr.keys[i].calcMode == 2) su = bezierEase(tr.keys[i].spline, std::clamp(su, 0.f, 1.f));
                        for (int k2 = 0; k2 < 6; k2++) m0[k2] = mA[k2] + (mB[k2] - mA[k2]) * su;
                        ok = true;
                    } else if (okA) { memcpy(m0, mA, 24); ok = true; }
                } else if (n == 1) {
                    ok = parseXformList(tr.keys[0].value, m0);
                }
                if (!ok) continue;
            } else {
                if (!evalTrack(tr, t, v, &u, &iter)) continue;
                if (!trackToMatrix(tr, v, m0)) continue;
                ok = true;
            }
            if (iter > 0 && tr.accumulate) {   // 每轮累加末-首增量(矩阵幂近似)
                Value vf; valueFromKey(tr.keys.back().value, vf);
                Value v0; valueFromKey(tr.keys[0].value, v0);
                float mEnd[6], mBeg[6];
                if (trackToMatrix(tr, vf, mEnd) && trackToMatrix(tr, v0, mBeg)) {
                    // Δ = mEnd·mBeg⁻¹; 累加 = Δ^iter(平移类精确; 旋转/缩放近似复合)
                    float inv[6];
                    float det = mBeg[0]*mBeg[3] - mBeg[1]*mBeg[2];
                    if (std::fabs(det) > 1e-9f) {
                        inv[0] = mBeg[3]/det; inv[1] = -mBeg[1]/det;
                        inv[2] = -mBeg[2]/det; inv[3] = mBeg[0]/det;
                        inv[4] = (mBeg[2]*mBeg[5] - mBeg[3]*mBeg[4])/det;
                        inv[5] = (mBeg[1]*mBeg[4] - mBeg[0]*mBeg[5])/det;
                        float dlt[6]; xfMul(mEnd, inv, dlt);
                        for (int i2 = 0; i2 < iter && i2 < 64; i2++) xfMul(m0, dlt, m0);
                    } else if (v.kind == Value::Num) {
                        m0[4] += (vf.num - v0.num) * iter;   // translate 数值累加兜底
                    }
                }
            }
            float acc[6];
            // (#3158) 域修正: 动画矩阵作用于宿主局部坐标系, 而基础锚点已含
            // 祖先+自身 transform 烘焙(画布 px 域) → hostL⁻¹·m0·hostR 搬运到
            // 锚点域(replace=selfT 替换语义 / sum=叠加后域 / 祖先链保留)。
            if (tr.hasDom) {
                float adj[6];
                xformDomAdjust(tr.hostL, tr.hostR, m0, adj);
                memcpy(m0, adj, 24);
            }
            // (#3182③复核) 叠加序保持右乘: xfMul=列向量3x3积(dst=t·n, nsvg
            // 点变换ax+cy+e=列向量域), m0在右=先作用于p=元素局部域 — 与SMIL
            // 动画sandwich post-multiply(新轨在先前结果坐标系中变换)逐位一致;
            // OOB轨迹(-47,417)实测=translate values第3点(-60,430)的正确取模
            // 插值(叶子飘出画布左缘是动画设计本身), 非叠加序bug。
            xfMul(ovr.xform, m0, acc); memcpy(ovr.xform, acc, 24);
            ovr.xformSet = true;
            continue;
        }
        // 数值/颜色属性轨道
        if (!evalTrack(tr, t, v, &u, &iter)) continue;
        const std::string& a = tr.attribute;
        // (#3067 F5) 值属性 additive="sum": 轨道值叠加到基础值(浏览器SMIL同口径),
        // 与toAnim相对插值互斥(后写者胜)。作用面=Base有基值的属性(fill/stroke/
        // fill-opacity/stroke-opacity/opacity/stroke-width/stroke-dashoffset);
        // fill-g1/g2/gpos为fcc虚属性无Base基值、d/display非值轨 → 保持replace。
        const bool vsum = (tr.additive == 1);
        if (a == "fill" && v.kind == Value::Color) {
            if (tr.toAnim) for (int i = 0; i < 4; i++) ovr.fill[i] = (uint8_t)(base.fill[i] + (v.col[i] - base.fill[i]) * u + 0.5f);
            else if (vsum) for (int i = 0; i < 4; i++)
                ovr.fill[i] = (uint8_t)std::clamp((int)base.fill[i] + (int)v.col[i], 0, 255);
            else memcpy(ovr.fill, v.col, 4);
            ovr.fillSet = true;
        } else if (a == "stroke" && v.kind == Value::Color) {
            if (tr.toAnim) for (int i = 0; i < 4; i++) ovr.stroke[i] = (uint8_t)(base.stroke[i] + (v.col[i] - base.stroke[i]) * u + 0.5f);
            else if (vsum) for (int i = 0; i < 4; i++)
                ovr.stroke[i] = (uint8_t)std::clamp((int)base.stroke[i] + (int)v.col[i], 0, 255);
            else memcpy(ovr.stroke, v.col, 4);
            ovr.strokeSet = true;
        } else if (a == "fill-opacity" && v.kind == Value::Num) {
            ovr.fillOp = tr.toAnim ? base.fillOp + (v.num - base.fillOp) * u
                                    : (vsum ? std::clamp(base.fillOp + v.num, 0.f, 1.f) : v.num);
            ovr.fillOpSet = true;
        } else if (a == "stroke-opacity" && v.kind == Value::Num) {
            ovr.strokeOp = tr.toAnim ? base.strokeOp + (v.num - base.strokeOp) * u
                                     : (vsum ? std::clamp(base.strokeOp + v.num, 0.f, 1.f) : v.num);
            ovr.strokeOpSet = true;
        } else if (a == "opacity" && v.kind == Value::Num) {
            ovr.op = tr.toAnim ? base.op + (v.num - base.op) * u
                               : (vsum ? std::clamp(base.op + v.num, 0.f, 1.f) : v.num);
            ovr.opSet = true;
        } else if (a == "stroke-width" && v.kind == Value::Num) {
            ovr.width = tr.toAnim ? base.width + (v.num - base.width) * u
                                  : (vsum ? std::max(0.f, base.width + v.num) : v.num);
            ovr.widthSet = true;
        } else if (a == "stroke-dashoffset" && v.kind == Value::Num) {
            ovr.dashOff = tr.toAnim ? base.dashOff + (v.num - base.dashOff) * u
                                    : (vsum ? base.dashOff + v.num : v.num);
            ovr.dashOffSet = true;
        } else if (a == "fill-g1" && v.kind == Value::Color) {
            // (#3065 F4) 帧差异渐变双轨: 值=帧层 gc1 原值(evalTrack 已插值)
            memcpy(ovr.fillG1, v.col, 4);
            ovr.fillG1Set = true;
        } else if (a == "fill-g2" && v.kind == Value::Color) {
            memcpy(ovr.fillG2, v.col, 4);
            ovr.fillG2Set = true;
        } else if (a == "fill-gpos" && v.kind == Value::NumList) {
            for (int i = 0; i < 4 && i < (int)v.nums.size(); i++)
                ovr.fillGpos[i] = v.nums[i];
            ovr.fillGposSet = true;
        } else if (a == "baseFrequency" &&
                   (v.kind == Value::Num ||
                    (v.kind == Value::NumList && !v.nums.empty()))) {
            // (#3358) feTurbulence 噪声频率轨(水面涟漪): 宿主=引用该 filter 的曲线,
            // 轨道由 svgScanFilterFur 从 filter defs 内嵌 animate 提取(见 image_decoder)。
            // 值域口径与静态提取一致(#3208): 单值×2, 两分量 a+b → 毛绒噪声频率。
            float f = (v.kind == Value::Num) ? v.num * 2.f
                     : (v.nums.size() >= 2 ? v.nums[0] + v.nums[1]
                                            : v.nums[0] * 2.f);
            ovr.furFreq = tr.toAnim ? base.furFreq + (f - base.furFreq) * u
                                    : (vsum ? base.furFreq + f : f);
            ovr.furFreqSet = true;
        } else if (a == "furScale" && v.kind == Value::Num) {
            // (#3390) feDisplacementMap 位移强度轨(JS setAttribute('scale') —
            // 毛绒抖动幅度): 宿主=引用该 filter 的曲线(JS合成轨/defs内嵌animate)。
            // effAttr已改名"furScale"(SVG驱动端): 不进isXform几何分支, 数值轨
            // (无单值×2口径 — scale 为标量)。
            ovr.furScale = tr.toAnim ? base.furScale + (v.num - base.furScale) * u
                                     : (vsum ? base.furScale + v.num : v.num);
            ovr.furScaleSet = true;
        } else if (a == "display" && v.kind == Value::Num) {
            // (#3363) display 显隐轨: JS setAttribute('display') 合成轨(svgJsDrive
            // 预转换 "none"→"0"/其余→"1") + SMIL set/animate display 数值同分支。
            ovr.displaySet = true;
            ovr.display = v.num > 0.5f;
        } else if (tr.attribute.empty() && tr.keys.size() == 1 && tr.isCss == false) {
            // set(无 attributeName): 单值离散, 由调用方忽略
        }
    }
}
// ── 显示应用(看图/编辑共用唯一实现) ──
void baseFromXml(const std::string& srcXml, Base& b) {
    auto opAttr = [&srcXml](const char* key, float dflt) {
        std::string v;
        if (!srcXml.empty() && xattr(srcXml, key, v))
            return std::clamp((float)numOr0(v), 0.f, 1.f);
        return dflt;
    };
    b.fillOp = opAttr("fill-opacity", 1.f);
    b.strokeOp = opAttr("stroke-opacity", 1.f);
    b.op = opAttr("opacity", 1.f);
}

bool applyOverridesToStyle(const Overrides& ovr, const Base& base, StyleIO& st) {
    auto mulA = [](float a, float m) { return (uint8_t)std::clamp(a * m, 0.f, 255.f); };
    bool chg = false;
    // (#3353) base.op=0(原文 opacity=0): 有 opacity 动画按 ovr.op 绝对驱动
    // (paint alpha 已烘焙 op=1); 无 opacity 动画 opMult=0 保持不可见。
    // base.op>1e-6 维持原相对乘子口径(ovr.op/base.op)。
    float opMult;
    if (ovr.opSet)
        opMult = (base.op > 1e-6f) ? std::clamp(ovr.op / base.op, 0.f, 8.f) : ovr.op;
    else
        opMult = (base.op > 1e-6f) ? 1.f : 0.f;
    float foMult = (ovr.fillOpSet && base.fillOp > 1e-6f) ? std::clamp(ovr.fillOp / base.fillOp, 0.f, 8.f) : 1.f;
    if (ovr.fillSet) {
        // 动画 paint=纯色覆盖(渐变旁路失效); alpha=基础链×opacity系乘子,
        // rgba() 动画值自带 paint alpha 时按基础 fill-opacity 除权替换
        float a = (float)st.gc1[3] * foMult * opMult;
        if (ovr.fill[3] < 255 && base.fillOp > 1e-6f)
            a = (float)st.gc1[3] / base.fillOp * (ovr.fill[3] / 255.f) * opMult;
        st.gc1[0] = ovr.fill[0]; st.gc1[1] = ovr.fill[1]; st.gc1[2] = ovr.fill[2];
        st.gc1[3] = mulA(a, 1.f);
        memcpy(st.gc2, st.gc1, 4);
        st.nstops = 0;
        st.gradFill = true;
        chg = true;
    }
    // (#3065 F4) 渐变双轨: 逐端覆盖 gc1/gc2(保留渐变性, 纯色帧=双端同值退化),
    // alpha=帧层原值×opacity系乘子; gpos 端点直接覆盖(归一坐标)
    if (ovr.fillG1Set) {
        st.gc1[0] = ovr.fillG1[0]; st.gc1[1] = ovr.fillG1[1]; st.gc1[2] = ovr.fillG1[2];
        st.gc1[3] = mulA((float)ovr.fillG1[3], foMult * opMult);
        chg = true;
    }
    if (ovr.fillG2Set) {
        st.gc2[0] = ovr.fillG2[0]; st.gc2[1] = ovr.fillG2[1]; st.gc2[2] = ovr.fillG2[2];
        st.gc2[3] = mulA((float)ovr.fillG2[3], foMult * opMult);
        chg = true;
    }
    if (ovr.fillG1Set || ovr.fillG2Set) {
        // (#3065 F4) 渲染侧 SVG 曲线 nstops>=2 读 stopCol 表(gc1/gc2 只是首尾
        // 镜像) → 双端新色须同步进表: 首尾=新 gc1/gc2, 中间 stop 按 offset 在新
        // 端色线上插值(帧间平滑, 对齐看图帧像素 lerp 观感); 无表时建双 stop 表
        if (st.nstops < 2) {
            st.stopPos[0] = 0.f; st.stopPos[1] = 1.f;
            memcpy(st.stopCol, st.gc1, 4);
            memcpy(st.stopCol + 4, st.gc2, 4);
            st.nstops = 2;
        } else {
            int ns = std::min(st.nstops, 16);
            for (int k = 0; k < ns; k++) {
                float u = std::clamp(st.stopPos[k], 0.f, 1.f);
                uint8_t* c = st.stopCol + k * 4;
                for (int q = 0; q < 4; q++)
                    c[q] = (uint8_t)std::lround(st.gc1[q] + (st.gc2[q] - st.gc1[q]) * u);
            }
        }
        chg = true;
    }
    if (ovr.fillGposSet) {
        for (int i = 0; i < 4; i++) st.gpos[i] = ovr.fillGpos[i];
        chg = true;
    }
    if (ovr.furFreqSet) {  // (#3358) feTurbulence baseFrequency 轨 → 毛绒噪声频率
        st.furFreq = ovr.furFreq;
        chg = true;
    }
    if (ovr.furScaleSet) { // (#3390) feDisplacementMap scale 轨 → 位移强度
        st.furScale = ovr.furScale;
        chg = true;
    }
    if (!ovr.fillSet && (foMult != 1.f || opMult != 1.f)) {
        st.gc1[3] = mulA(st.gc1[3], foMult * opMult);
        st.gc2[3] = mulA(st.gc2[3], foMult * opMult);
        int ns = std::min(st.nstops, 16);
        for (int k = 0; k < ns; k++) st.stopCol[k*4+3] = mulA(st.stopCol[k*4+3], foMult * opMult);
        chg = true;
    }
    float soMult = (ovr.strokeOpSet && base.strokeOp > 1e-6f) ? std::clamp(ovr.strokeOp / base.strokeOp, 0.f, 8.f) : 1.f;
    if (ovr.strokeSet) {
        st.lineRGB[0] = ovr.stroke[0]; st.lineRGB[1] = ovr.stroke[1]; st.lineRGB[2] = ovr.stroke[2];
        st.snstops = 0;
        chg = true;
    }
    if (ovr.strokeSet || soMult != 1.f || opMult != 1.f) {
        st.strokeOp = std::clamp(st.strokeOp * soMult * opMult, 0.f, 1.f);
        chg = true;
    }
    if (ovr.widthSet) { st.size = std::clamp(ovr.width, 0.f, 100.f); chg = true; }
    if (ovr.dashOffSet) { st.dashOff = ovr.dashOff; chg = true; }   // (#3158) 允许负dashoffset(SMIL "0;-24"等), svgDashOnRanges j平铺正确处理
    return chg;
}



// ── fcc 载体 T token ──
// payload = 各独立轨道 rawXml 逐行 + 尾注释行
//   "#fccanim <i>|<targetId>|<c,c,...>|<flags>|<cssName>"(;分隔)
// flags 位: bit0=isCss bit1-2=cssDir bit3=cssBackwards(解析扩展语义, SMIL 原文
// 不携带 CSS 特有属性; cssName=@keyframes 名, 导出重生成定位)。
std::string encodeAnimPayload(const std::vector<Track>& tracks) {
    std::string out;
    // (#3085 F11-问题1) 映射行须覆盖全部已编码轨道并按 payload 行序索引:
    // edited 合成轨道(rawXml 空, attachVectorFrameAnimTracks 帧差产物)同样携带
    // targetCurves — 此前映射行过滤 rawXml.empty() → 矢量帧动画轨道全丢映射 →
    // 解码无目标曲线 → perCurve 空 → 时钟走但求值无处应用 = 看图完全没动画;
    // 且映射用原数组索引而 payload 跳轨编行 → 混编时回填错位。
    std::vector<int> rowOf(tracks.size(), -1);
    int row = 0;
    for (size_t i = 0; i < tracks.size(); i++) {
        const Track& tr = tracks[i];
        if (tr.rawXml.empty() && !tr.edited) continue;
        if (!out.empty()) out += "\n";
        // (#3158) 行规范: rawXml 内嵌换行会拆断 payload 行(decodeAnimPayload 按
        // '\n' 分行 → 轨道字段残缺+映射行序错位) — SMIL 属性间空白等价替换。
        std::string lineRaw = tr.edited ? synthSmilElement(tr) : tr.rawXml;
        for (auto& c : lineRaw) {
            if (c == '\n' || c == '\r') c = ' ';
        }
        out += lineRaw;
        rowOf[i] = row++;
    }
    std::string map;
    for (size_t i = 0; i < tracks.size(); i++) {
        const Track& tr = tracks[i];
        if (rowOf[i] < 0) continue;   // 未编行 = 无回填对象
        if (tr.targetId.empty() && tr.targetCurves.empty() && !tr.isCss &&
            !tr.hasDom && tr.geoKeys.empty()) continue;
        if (!map.empty()) map += ";";
        int flags = (tr.isCss ? 1 : 0) | ((tr.cssDir & 3) << 1) | (tr.cssBackwards ? 8 : 0);
        map += std::to_string(rowOf[i]) + "|" + tr.targetId + "|";
        for (size_t k = 0; k < tr.targetCurves.size(); k++)
            map += (k ? "," : "") + std::to_string(tr.targetCurves[k]);
        map += "|" + std::to_string(flags) + "|" + tr.cssName;
        // (#3158) 段6/7: transform 物化域修正 hostL/hostR(六元, 画布 px 行向量域)
        if (tr.hasDom) {
            char bf[96]; snprintf(bf, sizeof bf, "%.6g,%.6g,%.6g,%.6g,%.6g,%.6g",
                                  (double)tr.hostL[0], (double)tr.hostL[1],
                                  (double)tr.hostL[2], (double)tr.hostL[3],
                                  (double)tr.hostL[4], (double)tr.hostL[5]);
            map += std::string("|") + bf;
            snprintf(bf, sizeof bf, "%.6g,%.6g,%.6g,%.6g,%.6g,%.6g",
                     (double)tr.hostR[0], (double)tr.hostR[1],
                     (double)tr.hostR[2], (double)tr.hostR[3],
                     (double)tr.hostR[4], (double)tr.hostR[5]);
            map += std::string("|") + bf;
        }
    }
    if (!map.empty()) { if (!out.empty()) out += "\n"; out += "#fccanim " + map; }
    // (#3158) 几何轨道物化表: 每轨道一行
    //   "#fccgeo <row>|<s0,s1,...>|<帧0: <n>,<x,y,...>/<n>,...>|<帧1: ...>"
    //   段1=轨道行号; 段2=geoSubOf(与映射行 targetCurves 平行, -1=未标定);
    //   段3..=每关键帧子路径锚点表('/'分隔子路径, 表=n,flat xy, 画布 px)。
    for (size_t i = 0; i < tracks.size(); i++) {
        const Track& tr = tracks[i];
        if (rowOf[i] < 0 || tr.geoKeys.empty()) continue;
        std::string g = "#fccgeo " + std::to_string(rowOf[i]) + "|";
        for (size_t k = 0; k < tr.geoSubOf.size(); k++)
            g += (k ? "," : "") + std::to_string(tr.geoSubOf[k]);
        for (const auto& frame : tr.geoKeys) {
            g += "|";
            for (size_t s = 0; s < frame.size(); s++) {
                if (s) g += "/";
                char bf[32]; snprintf(bf, sizeof bf, "%zu,", frame[s].size());
                g += bf;
                for (size_t q = 0; q < frame[s].size(); q++) {
                    snprintf(bf, sizeof bf, "%s%.6g", q ? "," : "", (double)frame[s][q]);
                    g += bf;
                }
            }
        }
        if (!out.empty()) out += "\n";
        out += g;
    }
    return out;
}

std::vector<Track> decodeAnimPayload(const std::string& payload) {
    std::vector<Track> out;
    if (payload.empty()) return out;
    // 逐行: '<' 开头=SMIL 元素原文; "#fccanim" 开头=映射注释(回填 targetCurves/targetId/扩展)
    size_t p = 0;
    while (p <= payload.size()) {
        size_t q = payload.find('\n', p);
        std::string line = (q == std::string::npos) ? payload.substr(p) : payload.substr(p, q - p);
        if (!line.empty() && line[0] == '<') {
            out.push_back(parseSmilTrack(line, "", ""));
        } else if (line.compare(0, 8, "#fccanim") == 0) {
            std::string map = trim(line.substr(8));
            for (auto& ent : split(map, ';')) {
                std::vector<std::string> parts;
                size_t rp = 0;
                while (rp <= ent.size()) {
                    auto c = ent.find('|', rp);
                    parts.push_back((c == std::string::npos) ? ent.substr(rp) : ent.substr(rp, c - rp));
                    if (c == std::string::npos) break;
                    rp = c + 1;
                }
                if (parts.size() < 3) continue;
                int idx = atoi(parts[0].c_str());
                if (idx < 0 || idx >= (int)out.size()) continue;
                out[idx].targetId = parts[1];
                for (auto& cs : split(parts[2], ',')) {
                    int ci = atoi(cs.c_str());
                    if (ci >= 0) out[idx].targetCurves.push_back(ci);
                }
                if (parts.size() >= 4) {
                    int flags = atoi(parts[3].c_str());
                    out[idx].isCss = (flags & 1) != 0;
                    out[idx].cssDir = (flags >> 1) & 3;
                    out[idx].cssBackwards = (flags & 8) != 0;
                }
                if (parts.size() >= 5) out[idx].cssName = parts[4];
                // (#3158) 段6/7: hostL/hostR(逗号六元, 行向量域)
                if (parts.size() >= 7) {
                    std::vector<float> bl, br;
                    if (parseNums(parts[5], bl) && bl.size() >= 6 &&
                        parseNums(parts[6], br) && br.size() >= 6) {
                        for (int q = 0; q < 6; q++) {
                            out[idx].hostL[q] = bl[q];
                            out[idx].hostR[q] = br[q];
                        }
                        out[idx].hasDom = true;
                    }
                }
            }
        } else if (line.compare(0, 7, "#fccgeo") == 0) {
            // (#3158) 几何轨道物化表回填: 行号|geoSubOf|帧(子路径表)…
            std::vector<std::string> segs = split(line, '|');
            if (segs.size() >= 3) {
                int row = -1;
                if (sscanf(segs[0].c_str(), "#fccgeo %d", &row) == 1 &&
                    row >= 0 && row < (int)out.size()) {
                    Track& tr = out[row];
                    tr.geoSubOf.clear();
                    for (auto& s : split(segs[1], ','))
                        tr.geoSubOf.push_back(atoi(s.c_str()));
                    tr.geoKeys.clear();
                    for (size_t k = 2; k < segs.size(); k++) {
                        std::vector<std::vector<float>> frame;
                        for (auto& sp : split(segs[k], '/')) {
                            std::vector<float> ns;
                            if (parseNums(sp, ns) && !ns.empty()) {
                                size_t n = (size_t)(int)ns[0];   // 首=元素数
                                std::vector<float> flat(
                                    ns.begin() + 1,
                                    ns.begin() + 1 + std::min(n, ns.size() - 1));
                                frame.push_back(std::move(flat));
                            } else {
                                frame.push_back(std::vector<float>());
                            }
                        }
                        tr.geoKeys.push_back(std::move(frame));
                    }
                }
            }
        }
        if (q == std::string::npos) break;
        p = q + 1;
    }
    return out;
}


// 从 fcc_curves 串提取 T token(parseFccCurvesAttr 按 ';'/'|' 分段, 'T' 前缀
// 无逗号 token 被其静默跳过; D token 同族)。百分解码同 decodeSvgSrcToken。
static int hexVal2(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
std::string extractAnimToken(const std::string& curvesStr) {
    size_t p = 0;
    while (p < curvesStr.size()) {
        auto semi = curvesStr.find(';', p);
        std::string tok = (semi == std::string::npos) ? curvesStr.substr(p)
                                                      : curvesStr.substr(p, semi - p);
        if (!tok.empty() && tok[0] == 'T' && tok.find(',') == std::string::npos) {
            std::string s;
            for (size_t i = 1; i < tok.size(); i++) {
                if (tok[i] == '%' && i + 2 < tok.size()) {
                    int hi = hexVal2(tok[i+1]), lo = hexVal2(tok[i+2]);
                    if (hi >= 0 && lo >= 0) { s += (char)(hi * 16 + lo); i += 2; continue; }
                }
                s += tok[i];
            }
            return s;
        }
        if (semi == std::string::npos) break;
        p = semi + 1;
    }
    return std::string();
}

// (#3363) 'J' token 提取(内嵌JS载荷) — 与 extractAnimToken 同口径, 前缀 'J'。
std::string extractJsToken(const std::string& curvesStr) {
    size_t p = 0;
    while (p < curvesStr.size()) {
        auto semi = curvesStr.find(';', p);
        std::string tok = (semi == std::string::npos) ? curvesStr.substr(p)
                                                      : curvesStr.substr(p, semi - p);
        if (!tok.empty() && tok[0] == 'J' && tok.find(',') == std::string::npos) {
            std::string s;
            for (size_t i = 1; i < tok.size(); i++) {
                if (tok[i] == '%' && i + 2 < tok.size()) {
                    int hi = hexVal2(tok[i+1]), lo = hexVal2(tok[i+2]);
                    if (hi >= 0 && lo >= 0) { s += (char)(hi * 16 + lo); i += 2; continue; }
                }
                s += tok[i];
            }
            return s;
        }
        if (semi == std::string::npos) break;
        p = semi + 1;
    }
    return std::string();
}

// ── 轨道表规范哈希(编辑检测) ──
uint64_t tracksSignature(const std::vector<Track>& tracks) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](uint64_t v) { h ^= v; h *= 1099511628211ull; };
    auto mixF = [&mix](float f) { uint32_t b; memcpy(&b, &f, 4); mix(b); };
    for (const auto& tr : tracks) {
        mix((uint64_t)tr.targetId.size());
        for (char c : tr.targetId) mix((uint64_t)(unsigned char)c);
        mix((uint64_t)tr.attribute.size());
        for (char c : tr.attribute) mix((uint64_t)(unsigned char)c);
        mixF(tr.dur); mixF(tr.begin); mixF(tr.end); mixF(tr.repeatDur);
        mix((uint64_t)tr.repeatCount); mix((uint64_t)tr.additive);
        mix(tr.freeze ? 1 : 2); mix(tr.accumulate ? 3 : 4); mix(tr.toAnim ? 5 : 6);
        mix((uint64_t)tr.cssDir); mix(tr.cssBackwards ? 7 : 8); mix(tr.isCss ? 9 : 10);
        for (const auto& k : tr.keys) {
            mixF(k.t); mix((uint64_t)k.calcMode);
            mix((uint64_t)k.value.size());
            for (char c : k.value) mix((uint64_t)(unsigned char)c);
            for (int i = 0; i < 4; i++) mixF(k.spline[i]);
        }
        mix((uint64_t)tr.rawXml.size());
        for (char c : tr.rawXml) mix((uint64_t)(unsigned char)c);
        for (int ci : tr.targetCurves) mix((uint64_t)ci + 1);
        // (#3158) 几何物化/域修正入签名(物化确定性 → 同输入同签名, 编辑检测稳定)
        mix(tr.hasDom ? 11 : 12);
        for (int i = 0; i < 6; i++) { mixF(tr.hostL[i]); mixF(tr.hostR[i]); }
        mix((uint64_t)tr.geoKeys.size());
        for (const auto& frame : tr.geoKeys) {
            mix((uint64_t)frame.size());
            for (const auto& sub : frame) {
                mix((uint64_t)sub.size());
                for (float v : sub) mixF(v);
            }
        }
        for (int gs : tr.geoSubOf) mix((uint64_t)(gs + 2));
    }
    return h ? h : 1ull;
}

// ── 看图侧 SVG 动画文档时钟 ──
namespace {
double s_docTime = 0.0;          // 文档时间(秒)
uint64_t s_activeKey = 0;        // overlay 内容签名(键变=换文档, 归零)
bool s_active = false;           // 当前文档含可显示轨道
bool s_paused = false;           // (#3085) 控制面板暂停态(矢量帧动画统一链)
double s_speed = 1.0;            // (#3085) 控制面板倍速
double s_frameDur = 0.0;         // (#3085) 矢量帧动画一轮时长(Σ帧时长; 0=无)
std::vector<double> s_frameTimes;  // (#3085) 各帧起始时刻(秒, 升序)
double s_smilDur = 0.0;          // (#3282) SMIL/CSS 动画一轮时长(0=无)
}

double docTime() { return s_docTime; }
void advanceClock(double dt) {
    if (s_active && !s_paused && dt > 0.0 && dt < 1.0) s_docTime += dt * s_speed;
}
void resetClock() { s_docTime = 0.0; }
void setActive(uint64_t docKey, bool hasTracks) {
    if (docKey != s_activeKey) {   // 换文档: 归零时钟并恢复播放(播放器同款语义)
        s_activeKey = docKey; s_docTime = 0.0; s_paused = false; s_speed = 1.0;
        s_smilDur = 0.0;           // (#3282) 时长随文档重置(渲染帧重新登记)
    }
    s_active = hasTracks;
}
bool active() { return s_active; }
uint64_t activeKey() { return s_activeKey; }
void deactivate() {                // (#3405) 切换文档: 从内存销毁看图动画上下文
    s_activeKey = 0;               // 键归零: 同文档重载也走换文档路径(时钟归零恢复播放)
    s_active = false;              // 面板判定(hasFrameAnim||active)立即失效→动画面板关闭
    s_docTime = 0.0;
    s_paused = false;
    s_speed = 1.0;
    s_frameDur = 0.0;
    s_frameTimes.clear();
    s_smilDur = 0.0;
}

// (#3085 F11) 矢量帧动画时钟控制 — 看图控制面板适配器路由(统一链是唯一渲染源,
// 控件契约与位图播放器一致: 暂停/倍速/seek/帧步进均作用于同一 docTime)。
void setDocTime(double t) { if (t < 0.0) t = 0.0; s_docTime = t; }
void setPaused(bool x) { s_paused = x; }
bool paused() { return s_paused; }
void setSpeed(double s) { s_speed = (s > 0.01 && s < 100.0) ? s : 1.0; }
double speed() { return s_speed; }
void registerFrameAnim(double duration, const std::vector<double>& frameTimes) {
    s_frameDur = duration > 1e-6 ? duration : 0.0;
    s_frameTimes = frameTimes;
}
bool hasFrameAnim() { return s_frameDur > 0.0; }
double frameAnimDuration() { return s_frameDur; }
const std::vector<double>& frameAnimTimes() { return s_frameTimes; }
void setSmilDuration(double d) { s_smilDur = d > 1e-6 ? d : 0.0; }
double smilDuration() { return s_smilDur; }

// ─────────────────────────────────────────────────────────────────────────────
// (#3390) JS几何工具 — path d 串展平 + SVG transform 解析
// 消费方: 渲染侧 d-geo 合成轨(腿形变)/动态元素mini-SVG祖先变换复合。
// 矩阵约定与nanosvg逐位一致: t={a,b,c,d,e,f}, x'=a*x+c*y+e, y'=b*x+d*y+f。
// ─────────────────────────────────────────────────────────────────────────────
void svgXfIdentity(float* t) {
    t[0] = 1; t[1] = 0; t[2] = 0; t[3] = 1; t[4] = 0; t[5] = 0;
}
void svgXfMul(float* t, const float* s) {   // t = s∘t ("先t后s", nsvg__xformMultiply同式)
    float t0 = t[0], t1 = t[1], t2 = t[2], t3 = t[3], t4 = t[4], t5 = t[5];
    t[0] = s[0] * t0 + s[2] * t1;
    t[1] = s[1] * t0 + s[3] * t1;
    t[2] = s[0] * t2 + s[2] * t3;
    t[3] = s[1] * t2 + s[3] * t3;
    t[4] = s[0] * t4 + s[2] * t5 + s[4];
    t[5] = s[1] * t4 + s[3] * t5 + s[5];
}
// (#3390) 2x3仿射求逆: [a c e; b d f]列向量约定。det≈0(退化, 纯缩0/奇异)
// 返回false(out=恒等) — 调用方跳过替换按原值直出。
bool svgXfInvert(float* out, const float* m) {
    float det = m[0] * m[3] - m[1] * m[2];
    svgXfIdentity(out);
    if (std::fabs(det) < 1e-12f) return false;
    float id = 1.f / det;
    out[0] =  m[3] * id;
    out[1] = -m[1] * id;
    out[2] = -m[2] * id;
    out[3] =  m[0] * id;
    out[4] = (m[2] * m[5] - m[3] * m[4]) * id;
    out[5] = (m[1] * m[4] - m[0] * m[5]) * id;
    return true;
}
// SVG transform 列表解析: 多算子左→右(SVG语义: 先列出的先作用于局部坐标),
bool svgParseXform(float* out, const std::string& str) {
    svgXfIdentity(out);
    bool any = false;
    size_t i = 0;
    const auto skipWs = [&]() { while (i < str.size() && (str[i]==' '||str[i]=='\t'||str[i]=='\r'||str[i]=='\n'||str[i]==',')) i++; };
    const auto readNums = [&](float* a, int n, int& got) {
        got = 0;
        for (int k = 0; k < n; k++) {
            skipWs();
            if (i >= str.size()) break;
            size_t b = i;
            if (str[i] == '-' || str[i] == '+') i++;
            bool dot = false;
            while (i < str.size() && ((str[i]>='0'&&str[i]<='9') || (str[i]=='.' && !(dot && true)) || str[i]=='e' || str[i]=='E' ||
                                      ((str[i]=='-'||str[i]=='+') && (str[i-1]=='e'||str[i-1]=='E')))) {
                if (str[i]=='.') { if (dot) break; dot = true; }
                i++;
            }
            if (i == b) break;
            a[got++] = (float)numOr0(std::string_view(str).substr(b, i - b));
            skipWs();
            if (i < str.size() && str[i] == ',') i++;
        }
    };
    while (i < str.size()) {
        skipWs();
        if (i >= str.size()) break;
        if (!isalpha((unsigned char)str[i])) break;
        size_t nb = i;
        while (i < str.size() && isalpha((unsigned char)str[i])) i++;
        std::string op = str.substr(nb, i - nb);
        skipWs();
        if (i < str.size() && str[i] == '(') i++;
        float a[6] = {0, 0, 0, 0, 0, 0};
        int got = 0;
        readNums(a, 6, got);
        skipWs();
        if (i < str.size() && str[i] == ')') i++;
        float m[6];
        svgXfIdentity(m);
        if (op == "matrix" && got >= 6) {
            memcpy(m, a, sizeof(m));
        } else if (op == "translate" && got >= 1) {
            m[4] = a[0]; m[5] = (got >= 2) ? a[1] : 0.f;
        } else if (op == "scale" && got >= 1) {
            m[0] = a[0]; m[3] = (got >= 2) ? a[1] : a[0];
        } else if (op == "rotate" && got >= 1) {
            const float pi = kPi;
            float rad = a[0] * pi / 180.f, cs = cosf(rad), sn = sinf(rad);
            m[0] = cs; m[1] = sn; m[2] = -sn; m[3] = cs;
            if (got >= 3) {   // rotate(a,cx,cy) = T+∘R∘T- 列向量(T-先作用, 与
                // nsvg__parseRotate/parseXformFn(e=cx-cs·cx+sn·cy)同数学)。
                // 旧版 m=tPlus∘tMinus∘R(R先作用) = 序反, 绕原点旋转根因之一。
                m[4] = a[1] - cs * a[1] + sn * a[2];
                m[5] = a[2] - sn * a[1] - cs * a[2];
            }
        } else if (op == "skewX" && got >= 1) {
            m[2] = tanf(a[0] * kPi / 180.f);
        } else if (op == "skewY" && got >= 1) {
            m[1] = tanf(a[0] * kPi / 180.f);
        } else {
            continue;   // 未知算子跳过
        }
        // (#3390根修) SVG列表复合序: "A B" = 矩阵A·B(B先作用) — nanosvg
        // nsvg__parseTransform 的 Premultiply(新算子左乘flat)同结果。
        // 旧版 out=m∘out(先out后m) = 序反: "translate(662,558) rotate(a)"被
        // 解析成"先translate再绕原点rotate" → 预转换 M=(R·T)·T⁻¹=纯R(e=f=0)
        // → 锚点绕原点飞出画布(wheelR/crank/tailG 全SKIP不可见, xfdbg铁证)。
        {   // out = out∘m (m先作用, svgXfMul(t,s)=s∘t 交换参数实现右乘)
            float acc[6];
            memcpy(acc, out, 24);
            memcpy(out, m, 24);
            svgXfMul(out, acc);   // out = acc∘out(=m) = 旧out∘m
        }
        any = true;
    }
    return any;
}

// path d 串展平 → 扁平(x,y)折线。全语法 M/m L/l H/h V/v C/c S/s Q/q T/t A/a Z/z;
// 贝塞尔定步细分(C:16, Q:8), 圆弧endpoint参数化→三段cubic(标准SVG近似)。
// 输出为用户单位直出(变换由调用方复合)。false=空/非法。
bool svgFlattenPathD(const std::string& d, std::vector<float>& outPts) {
    outPts.clear();
    auto isCmd = [](char c) {
        return (c>='A'&&c<='Z')||(c>='a'&&c<='z');
    };
    size_t i = 0;
    char cmd = 0;                 // 当前指令(保持重复语义: 后续隐式同指令)
    double cx = 0, cy = 0;        // 当前点
    double sx = 0, sy = 0;        // 子路径起点(Z回填)
    double lc[2] = {0, 0};        // 上一控制点(C/S与Q/T反射)
    bool haveLc = false;
    auto num = [&](double& v) -> bool {
        while (i < d.size() && (d[i]==' '||d[i]=='\t'||d[i]=='\r'||d[i]=='\n'||d[i]==',')) i++;
        if (i >= d.size()) return false;
        size_t b = i;
        if (d[i]=='-'||d[i]=='+') i++;
        bool dot = false;
        while (i < d.size()) {
            char c = d[i];
            if (c>='0'&&c<='9') { i++; }
            else if (c=='.' && !dot) { dot = true; i++; }
            else if ((c=='e'||c=='E') && i+1 < d.size()) { i++; }
            else break;
        }
        if (i == b) return false;
        v = numOr0(std::string_view(d).substr(b, i - b));
        return true;
    };
    auto pt = [&](double& x, double& y) {
        return num(x) && num(y);
    };
    auto emit = [&](double x, double y) {
        outPts.push_back((float)x); outPts.push_back((float)y);
    };
    auto cubic = [&](double x0, double y0, double x1, double y1,
                     double x2, double y2, double x3, double y3) {
        const int N = 16;
        for (int k = 1; k <= N; k++) {
            double u = (double)k / N, v = 1 - u;
            emit(v*v*v*x0 + 3*v*v*u*x1 + 3*v*u*u*x2 + u*u*u*x3,
                 v*v*v*y0 + 3*v*v*u*y1 + 3*v*u*u*y2 + u*u*u*y3);
        }
    };
    auto quad = [&](double x0, double y0, double x1, double y1, double x2, double y2) {
        const int N = 8;
        for (int k = 1; k <= N; k++) {
            double u = (double)k / N, v = 1 - u;
            emit(v*v*x0 + 2*v*u*x1 + u*u*x2, v*v*y0 + 2*v*u*y1 + u*u*y2);
        }
    };
    auto arcTo = [&](double x0, double y0, double rx0, double ry0, double phiDeg,
                     double laf, double sf, double x3, double y3) {
        // endpoint→center参数化(W3C SVG附录F.6.5)→cubic细分(每段≤90°)
        if (rx0 <= 0 || ry0 <= 0 || (fabs(x3-x0) < 1e-9 && fabs(y3-y0) < 1e-9)) {
            emit(x3, y3); cx = x3; cy = y3; return;
        }
        double rx = fabs(rx0), ry = fabs(ry0);
        double phi = phiDeg * kPi / 180.0;
        double cp = cos(phi), sp = sin(phi);
        double dx2 = (x0 - x3) / 2, dy2 = (y0 - y3) / 2;
        double x1p =  cp * dx2 + sp * dy2;
        double y1p = -sp * dx2 + cp * dy2;
        double lr = x1p*x1p/(rx*rx) + y1p*y1p/(ry*ry);
        if (lr > 1) { double srt = sqrt(lr); rx *= srt; ry *= srt; }
        double sign = (laf != sf) ? 1.0 : -1.0;
        double den = rx*rx*ry*ry - rx*rx*y1p*y1p - ry*ry*x1p*x1p;
        double co = (den < 1e-12) ? 0.0 : sign * sqrt(den / (rx*rx*y1p*y1p + ry*ry*x1p*x1p));
        double cxp = co * rx * y1p / ry;
        double cyp = co * (-ry) * x1p / rx;
        double cx0 = cp*cxp - sp*cyp + (x0+x3)/2;
        double cy0 = sp*cxp + cp*cyp + (y0+y3)/2;
        auto ang = [&](double ux, double uy, double vx, double vy) {
            double dotc = ux*vx + uy*vy;
            double l = sqrt((ux*ux+uy*uy)*(vx*vx+vy*vy));
            double a = (l < 1e-12) ? 0 : acos(std::max(-1.0, std::min(1.0, dotc/l)));
            if (ux*vy - uy*vx < 0) a = -a;
            return a;
        };
        double th1 = ang(1, 0, (x1p-cxp)/rx, (y1p-cyp)/ry);
        double dth = ang((x1p-cxp)/rx, (y1p-cyp)/ry, (-x1p-cxp)/rx, (-y1p-cyp)/ry);
        if (!sf && dth > 0) dth -= 2*kPi;
        if (sf && dth < 0) dth += 2*kPi;
        int segs = (int)ceil(fabs(dth) / (kPi/2));
        if (segs < 1) segs = 1;
        for (int k = 1; k <= segs; k++) {
            double t1 = th1 + dth * k / segs, t0 = th1 + dth * (k - 1) / segs;
            double e1x = cp*rx*cos(t1) - sp*ry*sin(t1) + cx0;
            double e1y = sp*rx*cos(t1) + cp*ry*sin(t1) + cy0;
            double d1x = (-rx*sin(t0)*cp - ry*cos(t0)*sp);
            double d1y = (-rx*sin(t0)*sp + ry*cos(t0)*cp);
            double d2x = ( rx*sin(t1)*cp + ry*cos(t1)*sp);
            double d2y = ( rx*sin(t1)*sp - ry*cos(t1)*cp);
            double kk = 4.0/3.0 * tan((t1 - t0) / 4.0);
            cubic(x0, y0, x0 + kk*d1x, y0 + kk*d1y, e1x - kk*d2x, e1y - kk*d2y, e1x, e1y);
            cx = x0 = e1x; cy = y0 = e1y;
        }
    };
    while (i < d.size()) {
        while (i < d.size() && (d[i]==' '||d[i]=='\t'||d[i]=='\r'||d[i]=='\n'||d[i]==',')) i++;
        if (i >= d.size()) break;
        if (isCmd(d[i])) { cmd = d[i++]; haveLc = false; }
        else if (!cmd) { break; }   // 首个token必须是指令
        bool rel = (cmd >= 'a' && cmd <= 'z');
        char up = (char)(cmd & ~0x20);
        double a = 0, b2 = 0, c2 = 0, dd = 0, e = 0, f = 0, g = 0;
        switch (up) {
        case 'M':
            if (!pt(a, b2)) goto done;
            cx = rel ? cx + a : a; cy = rel ? cy + b2 : b2;
            emit(cx, cy); sx = cx; sy = cy;
            haveLc = false;
            cmd = rel ? 'l' : 'L';    // M后隐式L
            break;
        case 'L':
            if (!pt(a, b2)) goto done;
            cx = rel ? cx + a : a; cy = rel ? cy + b2 : b2;
            emit(cx, cy); haveLc = false;
            break;
        case 'H':
            if (!num(a)) goto done;
            cx = rel ? cx + a : a;
            emit(cx, cy); haveLc = false;
            break;
        case 'V':
            if (!num(a)) goto done;
            cy = rel ? cy + a : a;
            emit(cx, cy); haveLc = false;
            break;
        case 'C':
            if (!num(a)) goto done; if (!num(b2)) goto done; if (!num(c2)) goto done;
            if (!num(dd)) goto done; if (!num(e)) goto done; if (!num(f)) goto done;
            {   double x1 = rel ? cx + a : a, y1 = rel ? cy + b2 : b2;
                double x2 = rel ? cx + c2 : c2, y2 = rel ? cy + dd : dd;
                double x3 = rel ? cx + e : e, y3 = rel ? cy + f : f;
                cubic(cx, cy, x1, y1, x2, y2, x3, y3);
                lc[0] = x2; lc[1] = y2; haveLc = true;
                cx = x3; cy = y3; }
            break;
        case 'S':
            if (!num(c2)) goto done; if (!num(dd)) goto done;
            if (!num(e)) goto done; if (!num(f)) goto done;
            {   double x1 = haveLc ? 2*cx - lc[0] : cx, y1 = haveLc ? 2*cy - lc[1] : cy;
                double x2 = rel ? cx + c2 : c2, y2 = rel ? cy + dd : dd;
                double x3 = rel ? cx + e : e, y3 = rel ? cy + f : f;
                cubic(cx, cy, x1, y1, x2, y2, x3, y3);
                lc[0] = x2; lc[1] = y2; haveLc = true;
                cx = x3; cy = y3; }
            break;
        case 'Q':
            if (!num(a)) goto done; if (!num(b2)) goto done;
            if (!num(c2)) goto done; if (!num(dd)) goto done;
            {   double x1 = rel ? cx + a : a, y1 = rel ? cy + b2 : b2;
                double x2 = rel ? cx + c2 : c2, y2 = rel ? cy + dd : dd;
                quad(cx, cy, x1, y1, x2, y2);
                lc[0] = x1; lc[1] = y1; haveLc = true;
                cx = x2; cy = y2; }
            break;
        case 'T':
            if (!pt(c2, dd)) goto done;
            {   double x1 = haveLc ? 2*cx - lc[0] : cx, y1 = haveLc ? 2*cy - lc[1] : cy;
                double x2 = rel ? cx + c2 : c2, y2 = rel ? cy + dd : dd;
                quad(cx, cy, x1, y1, x2, y2);
                lc[0] = x1; lc[1] = y1; haveLc = true;
                cx = x2; cy = y2; }
            break;
        case 'A':
            if (!num(a)) goto done; if (!num(b2)) goto done; if (!num(c2)) goto done;
            if (!num(dd)) goto done; if (!num(e)) goto done;
            if (!num(f)) goto done; if (!num(g)) goto done;
            arcTo(cx, cy, a, b2, c2, dd, e, rel ? cx + f : f, rel ? cy + g : g);
            // arcTo内已推进cx/cy
            haveLc = false;
            break;
        case 'Z':
            if (!outPts.empty()) emit(sx, sy);
            cx = sx; cy = sy;
            haveLc = false;
            break;
        default:
            goto done;
        }
    }
done:
    return outPts.size() >= 2;
}
} // namespace svganim
