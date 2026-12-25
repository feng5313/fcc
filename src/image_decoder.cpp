// ============================================================================
// fcc — 图像解码管线实现
// ============================================================================
#include "image_decoder.h"
#include "box_filter_util.h" // (#3307) box-filter 公共实现
#include "image_list.h"  // utf8ToPath
#include "log.h"
#include "plugins/fcc_plugin_api.h"
#include "texture_cache.h"  // getAvailableImageBudget / clampMaxDimByBudget
#include "fcp_format.h"
#include "fcp_crypto.h"  // (#3036) needsPassword — 全加密档未解锁旁路快速解码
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
#include <functional>
#include <map>

// zip_reader — 最小ZIP读取 (OpenRaster .ora 格式)
#include "zip_reader.h"
#include "mmap_file.h"  // (#3045) .fcc mmap零拷贝读取
#include <chrono>       // (#3045) 缩略图秒开路径计时
#include "thumb_guard.h"  // (#15378) 加密fcc缩略图占位/加密层排除
#include "js_facade.h"  // (#3363) JS可用性门控(隐藏元素产曲线仅JS文档)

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
// (#3363) 组帧区间表: svgPreScan(rewText口径, use展开与曲线域一致)的
// 带id容器(g/svg/a)→后代shape文档序区间[start,end) — 组级ci映射唯一权威
using SvgGroupRanges = std::vector<std::pair<std::string, std::pair<int, int>>>;
static void svgExtractVectors(NSVGimage* image, SvgVectorDoc& out, const std::string& srcText,
                              SvgGroupRanges* groupRanges = nullptr, bool srcHasJs = false);   // 定义在矢量导出节
static void svgCacheViewerLayers(const std::string& path, const SvgVectorDoc& doc);
static void svgScanJsPayload(const std::string& text, SvgVectorDoc& out,
                             const SvgGroupRanges& groupRanges);   // 定义在矢量导出节(内嵌JS扫描)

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
struct SvgSrcElem {
    std::string id;
    std::string raw;                    // 元素原文(重写文本中的实际片段)
    // (#3041 S2b) use 展开组耦合 + clipPath 引用
    std::string useRaw;                 // 非空=use 展开副本(曲线 srcXml 指向原 use 元素)
    bool useFirst = false;              // use 组首个 shape(承载 srcXml=useRaw; 其余 siblingOfPrev 耦合)
    std::string clipId;                 // 引用 clipPath id(容器继承链取最近; 空=无)
    float clipChain[6] = {1, 0, 0, 1, 0, 0};   // 引用元素累积变换(user space, 含自身 transform)
    int docShapeIdx = 0;                // 收集序(=shapes.size() at push)
    std::string groups;                 // (#3042) 祖先容器 id 链(空格分隔, 根→叶; 组级动画目标解析)
    std::string frameChain;             // (#3430) 祖先帧槽位链(逗号分隔, 含匿名容器唯一槽位; 同组判定)
    // (#3199) feDropShadow 组投影: 最近带 filter 属性祖先容器的引用 id + 该容器
    // 帧 append-only 槽位(匿名组也有唯一槽位 id → 组成员精确界定, 同槽位 shape
    // 集合 = 组员且 SVG 文档序连续)。仅记录最近祖先(嵌套 filter 组未支持)。
    std::string shadowFilter;
    int shadowFrame = -1;
};
struct SvgAnimRaw {
    std::string href, parentId, raw;
    // (#3158) 宿主(父容器)累积变换(nanosvg 口径, 含容器自身 transform)与
    // 宿主容器形状区间(文档序 docShapeIdx 表, 闭合后回填) — 无 id 容器的
    // 组级动画目标解析(SMIL: 动画目标=父元素, 影响其全部子孙 shape)。
    float hostXf[6] = {1.f, 0.f, 0.f, 1.f, 0.f, 0.f};
    std::vector<int> shapeIdx;
    int hostFrame = -1;
    float parentXf[6] = {1.f, 0.f, 0.f, 1.f, 0.f, 0.f};   // 宿主父帧矩阵(selfT=parent⁻¹·host)
    // (#3278) 宿主=use 展开帧(fcc-use 旁路): 原 use transform 属性矩阵 useXf。
    // use 的 x/y(及 symbol viewBox 缩放)不属于 transform 属性成分, SMIL 动画
    // replace/sum 作用域是 transform, 其余应保留 — 物化域修正:
    //   replace: hostR=useXf⁻¹·selfT·A (=Txy·[scale]·A)
    //   sum:    hostL=hostR=useXf⁻¹·selfT·A
    bool useHost = false;
    float useXf[6] = {1.f, 0.f, 0.f, 1.f, 0.f, 0.f};
};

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

// (#3041) 前向声明(定义在本节之后) — 预扫描下降遍历/clip 旁路解码需要
static size_t svgTagEnd(const std::string& text, size_t lt);
static size_t svgMatchClose(const std::string& text, size_t from, const std::string& nm);
static std::string svgPctDec(const std::string& s);
static std::string svgUrlId(const std::string& v);
// svgUnpackColor前向声明已删(#3406): 定义上移全局(1925区)供renderer.cpp跨TU复用

// (#3041) 下降遍历重写: 原版本(pos=endPos 整支跳过)不进入 g/svg/a → 组内 shape
// 漏采 + naive find("</g") 无深度匹配 → pass2 文档序配对错位。现按容器下降并以
// svgMatchClose 深度配对, 同步维护 transform/clip-path/fcc-use(use 展开组)栈,
// shape 记录引用 clipPath id + 累积坐标链(user space, 含自身 transform)。
static void svgPreScanShapes(const std::string& text,
                             std::vector<SvgSrcElem>& shapes,
                             std::vector<SvgAnimRaw>* anims,
                             SvgGroupRanges* groupRanges = nullptr) {
    shapes.clear();
    if (anims) anims->clear();
    size_t pos = 0, defsDepth = 0;
    std::vector<std::string> parentIds;             // 容器(svg/g/defs…) id栈: 动画缺省target=父元素
    std::vector<float> xfStack(6);                  // 容器累积矩阵(user space)
    nsvg__xformIdentity(xfStack.data());
    std::vector<std::string> clipStack(1);          // 容器 clip-path id 栈(空=该层无引用)
    struct UseFrame { std::string raw; bool taken; };
    std::vector<UseFrame> useStack(1);              // fcc-use 标记载体栈(use 展开组耦合)
    // (#3158根修) 容器帧表 append-only 唯一槽位: 每帧记录进入时 shape 计数(区间
    // 起点)、闭合时终点回填、帧矩阵(宿主累积变换含自身 transform)。槽位索引单调
    // 递增不随退栈复用(旧深度索引在遍历退栈后被覆盖/越界→回填兜底全文档→无 id
    // 容器动画目标错配全曲线=整图翻滚)。frameSlotStack 与 parentIds 平行存当前
    // 帧槽位; 动画记录宿主/父槽位, 遍历结束按槽位区间求目标 shape 集合。
    std::vector<int> frameShape0;
    std::vector<int> frameShapeEnd;
    std::vector<float> frameXf;
    std::vector<int> frameSlotStack;
    std::vector<std::string> frameFilter;           // (#3199) 每帧 filter 属性(url引用id; 空=无)
    std::vector<int> frameFilterSlot;               // (#3199) 最近带 filter 的祖先帧槽位(-1=无)
    // (#3426) 无id带class容器合成id计数(~cN, 文档序): 与svgScanJsPayload同规则
    // 计数对齐 → groupRanges ci映射 + JS快照querySelectorAll(.class)可选中。
    int classSynthN = 0;

    auto topClip = [&]() -> const std::string& {
        for (size_t i = clipStack.size(); i-- > 0; )
            if (!clipStack[i].empty()) return clipStack[i];
        return clipStack[0];
    };
    auto topUse = [&]() -> UseFrame* {          // 最近的 use 展开标记载体(嵌套 g 内仍耦合到该 use)
        for (size_t i = useStack.size(); i-- > 0; )
            if (!useStack[i].raw.empty()) return &useStack[i];
        return nullptr;
    };
    auto pushFrame = [&](const std::string& pid, const float* child,
                          const std::string& clip, const std::string& useRaw,
                          const std::string& filterId = std::string()) {
        float cf[6]; memcpy(cf, child, 24);   // (#3363) 自引用防护: defs分支传xfStack尾指针, insert触发realloc后child悬垂=UAF(PageHeap实证崩点)
        parentIds.push_back(pid);
        xfStack.insert(xfStack.end(), cf, cf + 6);
        clipStack.push_back(clip);
        useStack.push_back({useRaw, false});
        frameShape0.push_back((int)shapes.size());
        frameShapeEnd.push_back(-1);
        frameXf.insert(frameXf.end(), cf, cf + 6);
        frameSlotStack.push_back((int)frameShape0.size() - 1);   // append-only 槽位
        frameFilter.push_back(filterId);   // (#3199) filter 帧栈与最近带 filter 祖先槽位
        int lastF = frameFilterSlot.empty() ? -1 : frameFilterSlot.back();
        frameFilterSlot.push_back(!filterId.empty() ? (int)frameShape0.size() - 1 : lastF);
        // (#3363根修) 带id容器帧→区间表(尾部回填终点): 与曲线docShapeIdx同遍历
        // 同口径(use展开/隐藏shape一致), 组级ci映射权威来源
        if (!pid.empty() && groupRanges)
            groupRanges->push_back({pid, {(int)frameShape0.size() - 1, -1}});
    };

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
        if (lt + 1 < text.size() && text[lt + 1] == '/') {          // 闭合标签(仅下降过的容器会到达)
            size_t gt = text.find('>', lt);
            if (gt == std::string::npos) break;
            std::string nm = text.substr(lt + 2, gt - lt - 2);
            size_t e = nm.find_first_of(" \t\r\n");
            if (e != std::string::npos) nm.resize(e);
            if (nm == "defs" && defsDepth > 0) defsDepth--;
            // (#3051 处理轮7) <stop>非容器不入栈, 但为收集其内嵌<animate>经下方
            // "stop分支"下降(pos=gt+1)后会产生</stop>闭合标签——此处若参与帧栈
            // 配平, 每个</stop>都会错误弹出宿主渐变帧: 同一渐变第2个stop的
            // animate与渐变自身fcc-gpos轨失去渐变targetId→②'级解析跳过→
            // fill-g2/fill-gpos永不物化(帧2 gc2改色丢失根因)。非容器不配平。
            if (nm == "stop") { pos = gt + 1; continue; }
            if (parentIds.size() > 1) {                 // 根帧恒保留
                int slot = frameSlotStack.back();       // (#3158根修) 槽位唯一回填
                frameShapeEnd[slot] = (int)shapes.size();
                frameSlotStack.pop_back();
                parentIds.pop_back();
                xfStack.resize(xfStack.size() - 6);
                clipStack.pop_back();
                useStack.pop_back();
                frameFilterSlot.pop_back();   // (#3353) filter 槽位栈随退栈弹出(与 parentIds lockstep);
                                              // 防已闭合带 filter 组的槽位经 pushFrame lastF 泄漏给后续
                                              // 兄弟组(r3 speedLines 继承 pelican softShadow 误画阴影根因)。
                                              // frameFilter 保持 append-only(槽位索引稳定,frameFilter[fs]有效)
                // frameShape0/frameShapeEnd/frameXf append-only(槽位不随退栈弹出)
            }
            pos = gt + 1;
            continue;
        }
        size_t gt = svgTagEnd(text, lt);
        if (gt == std::string::npos) break;
        std::string body = text.substr(lt + 1, gt - lt - 1);
        bool selfClose = !body.empty() && body.back() == '/';
        if (selfClose) body.pop_back();
        std::string nm = body;
        size_t e = nm.find_first_of(" \t\r\n");
        if (e != std::string::npos) nm.resize(e);
        size_t endPos = gt + 1;
        if (!selfClose) {
            size_t c = svgMatchClose(text, gt + 1, nm);
            if (c != std::string::npos) endPos = text.find('>', c) + 1;
        }
        if (nm == "defs") {
            defsDepth++;
            // (#3290根修) 取栈顶(当前累积)而非 data()栈底 — 嵌套容器内 defs 的
            // frameXf/clipChain 语义与主 child 计算一致(append-only 栈)。
            if (!selfClose) pushFrame("", &xfStack[xfStack.size() - 6], "", "");
            pos = gt + 1; continue;
        }
        if (defsDepth > 0 && !svgIsAnimTag(nm) && nm != "linearGradient"
            && nm != "radialGradient" && nm != "stop") { pos = endPos; continue; }

        std::string idv, disp, hrefv, clipv, xfstr, useMark;
        svgExtractAttr(body, "id", idv);
        svgExtractAttr(body, "display", disp);
        svgExtractAttr(body, "xlink:href", hrefv);
        if (hrefv.empty()) svgExtractAttr(body, "href", hrefv);
        svgExtractAttr(body, "clip-path", clipv);
        svgExtractAttr(body, "transform", xfstr);
        svgExtractAttr(body, "fcc-use", useMark);       // (#3041) 重写器展开标记(百分编码原 use 元素)

        // 累积序: child := M·parent(xformMultiply: t:=s·t)。本函数全套(frameXf/selfT/P/Q/
        // xformDomAdjust)为行向量域 p·M·parent·S(≡ nanosvg 列向量 S·parent·M·p 的转置),
        // 自洽; 勿单点改 premultiply(破坏域一致性, #3332 探针实证)。
        float child[6]; memcpy(child, &xfStack[xfStack.size() - 6], 24);
        if (!xfstr.empty()) { float M[6]; nsvg__parseTransform(M, xfstr.c_str()); nsvg__xformMultiply(child, M); }
        std::string ownClip = svgUrlId(clipv);

        // (#3065 F4) defs 内渐变容器: 进入扫描(stop 的 fcc-stop 动画轨道→
        // animRaw, parentId=gradient id→⑤ fill=url(#gid) 曲线映射)
        if (defsDepth > 0 && (nm == "linearGradient" || nm == "radialGradient")) {
            if (!selfClose) pushFrame(idv, child, "", "");
            pos = gt + 1; continue;
        }
        // (#3065 F4) defs 内 stop: 进内容扫描子级 animate(非容器, 不入栈)
        if (defsDepth > 0 && nm == "stop" && !selfClose) {
            pos = gt + 1; continue;
        }

        if (svgIsShapeTag(nm)) {
            // (#3353) opacity=0 形状照常收集(与提取侧 visShapes/提取循环口径对齐,
            // 防 pass2 文档序兜底配对错位): 内嵌 opacity 动画者产曲线经动画显现,
            // 无动画者烘焙 alpha=0 不产曲线(静态不可见语义不变)。
            // (#3363) display:none 形状亦恒收集(JS 文档隐藏元素产曲线, 与
            // visShapes/提取循环三方口径一致; 提取侧 srcHasJs 门控产出)。
            {
                SvgSrcElem se;
                se.id = idv;
                se.raw = text.substr(lt, endPos - lt);
                se.clipId = ownClip.empty() ? topClip() : ownClip;
                memcpy(se.clipChain, child, 24);
                se.docShapeIdx = (int)shapes.size();
                for (size_t gi = 0; gi < parentIds.size(); gi++)
                    if (!parentIds[gi].empty()) { if (!se.groups.empty()) se.groups += " "; se.groups += parentIds[gi]; }
                for (size_t gi = 0; gi < frameSlotStack.size(); gi++) {   // (#3430) 帧槽位链(匿名容器亦有唯一槽位)
                    if (!se.frameChain.empty()) se.frameChain += ",";
                    se.frameChain += std::to_string(frameSlotStack[gi]);
                }
                {   // (#3199) 最近带 filter 属性祖先的引用 id + 帧槽位(匿名组也可界定)
                    int fs = frameFilterSlot.empty() ? -1 : frameFilterSlot.back();
                    if (fs >= 0 && (size_t)fs < frameFilter.size() && !frameFilter[fs].empty()) {
                        se.shadowFilter = frameFilter[fs];
                        se.shadowFrame = fs;
                    }
                }
                UseFrame* uf = topUse();
                if (uf) { se.useRaw = uf->raw; se.useFirst = !uf->taken; uf->taken = true; }
                shapes.push_back(std::move(se));
            }
            pos = endPos; continue;
        }
        if (svgIsAnimTag(nm) && anims) {
            SvgAnimRaw ar;
            ar.href = hrefv;
            ar.parentId = !parentIds.empty() ? parentIds.back() : std::string();
            ar.raw = text.substr(lt, endPos - lt);
            // (#3158根修) 宿主/父帧槽位(append-only 唯一索引, 非栈深度): hostFrame
            // 存宿主槽位, hostXf=宿主累积变换, parentXf=父槽位累积变换(selfT=parent⁻¹·host)。
            int slot = frameSlotStack.empty() ? -1 : (int)frameSlotStack.back();
            ar.hostFrame = slot;
            if (slot >= 0 && (size_t)(slot + 1) * 6 <= frameXf.size())
                memcpy(ar.hostXf, &frameXf[(size_t)slot * 6], 24);
            {   // (#3158) 父帧矩阵: selfT = parent⁻¹·host(宿主自身 transform 分离)
                int pslot = (frameSlotStack.size() >= 2)
                                ? (int)frameSlotStack[frameSlotStack.size() - 2] : -1;
                if (pslot >= 0 && (size_t)(pslot + 1) * 6 <= frameXf.size())
                    memcpy(ar.parentXf, &frameXf[(size_t)pslot * 6], 24);
                else nsvg__xformIdentity(ar.parentXf);
            }
            {   // (#3278) 宿主帧=use 展开(fcc-use 标记; useStack 与 frameSlotStack
                // 平行, 栈顶即宿主帧): 提取原 use transform 矩阵与 x/y → 域修正
                // 补偿量。仅取开标签防子内容属性误命中。
                if (!useStack.empty() && !useStack.back().raw.empty()) {
                    size_t ugt = svgTagEnd(useStack.back().raw, 0);
                    const std::string& uraw = useStack.back().raw;
                    std::string utag = uraw.substr(0, ugt == std::string::npos
                                                      ? uraw.size() : ugt);
                    std::string utf;   // x/y 经 selfT 分解(U⁻¹·selfT)隐式保留
                    if (svgExtractAttr(utag, "transform", utf) && !utf.empty())
                        nsvg__parseTransform(ar.useXf, utf.c_str());
                    ar.useHost = true;
                }
            }
            anims->push_back(std::move(ar));
            pos = endPos; continue;
        }
        // 容器下降(g/svg/a…): transform/clip/use/filter 链入栈, 闭合出栈配平
        if (!selfClose && (nm == "g" || nm == "svg" || nm == "a")) {
            std::string filt;                       // (#3199) 容器 filter="url(#id)"
            svgExtractAttr(body, "filter", filt);
            pushFrame(idv, child, ownClip, useMark.empty() ? "" : svgPctDec(useMark),
                      svgUrlId(filt));
            // (#3426) 无id带class容器 → 合成id ~cN 记groupRange(文档序计数, 与
            // svgScanJsPayload同规则对齐): JS querySelectorAll(.class)选中→setAttribute
            // 变更经ci映射到组内后代曲线(云opacity/transform轨生效)。
            if (idv.empty() && groupRanges) {
                std::string cls;
                svgExtractAttr(body, "class", cls);
                if (!cls.empty()) {
                    char sbuf[16];
                    snprintf(sbuf, sizeof sbuf, "~c%d", classSynthN++);
                    groupRanges->push_back({sbuf, {(int)frameShape0.size() - 1, -1}});
                }
            }
            pos = gt + 1; continue;
        }
        pos = endPos;
    }
    // (#3158) 动画宿主区间回填: 未闭合帧(根/截断文档)终点=全部 shape; 宿主帧
    // 区间 [start,end) 内 docShapeIdx 集 → 动画目标 shape 集(SMIL: 动画父元素
    // 影响其全部子孙)。hostFrame=-1(文档顶层) → 全文档。
    if (anims) {
        const int total = (int)shapes.size();
        for (auto& a : *anims) {
            int f = a.hostFrame;
            int s, e;
            if (f < 0 || f >= (int)frameShape0.size()) { s = 0; e = total; }
            else {
                s = frameShape0[f];
                e = frameShapeEnd[f] >= 0 ? frameShapeEnd[f] : total;
            }
            for (int k = s; k < e && k < total; k++)
                a.shapeIdx.push_back(shapes[k].docShapeIdx);
        }
    }
    // (#3363根修) 组帧区间回填: 槽位→[frameShape0, frameShapeEnd)(未闭合=全部)
    if (groupRanges) {
        const int total = (int)shapes.size();
        for (auto& gr : *groupRanges) {
            int slot = gr.second.first;
            int s = (slot >= 0 && slot < (int)frameShape0.size()) ? frameShape0[slot] : 0;
            int e = (slot >= 0 && slot < (int)frameShapeEnd.size() && frameShapeEnd[slot] >= 0)
                        ? frameShapeEnd[slot] : total;
            gr.second = {s, e};
        }
    }
}

// ============================================================================
// (#3041 S2b) SVG 导入方向扩展 — text/image/use+symbol/clipPath 独立扫描。
// nanosvg 不解析这些元素(clipPath/mask/pattern/filter/marker 内容会被当作普通
// shape 渲染)。本节在送入 nanosvg 前对源文本做**渲染模型重写**:
//   · <use> 解引用展开为副本 <g transform=…>(含 symbol viewBox 缩放; 递归嵌套、
//     环检测; 原文以 fcc-use 百分编码旁路在包装 g 上, 预扫描据此把展开曲线的
//     srcXml 指向原 use → 未编辑逐字节往返, 编辑后降级副本)
//   · clipPath/mask/pattern/filter/marker/symbol(非defs)/title/desc/metadata/script
//     整支剥离(不参与渲染; clipPath 内容另行解析映射 fcc curve-mask 链)。
// 文档级原文(svgSourceRaw)不受影响 = 无损往返通道保持。
// ============================================================================

// 自闭合/容器统一: 从 '<' 起引号感知找开标签尾 '>'
static size_t svgTagEnd(const std::string& text, size_t lt) {
    bool inQ = false; char q = 0;
    for (size_t i = lt + 1; i < text.size(); i++) {
        char c = text[i];
        if (inQ) { if (c == q) inQ = false; }
        else if (c == '"' || c == '\'') { inQ = true; q = c; }
        else if (c == '>') return i;
    }
    return std::string::npos;
}

// 同名嵌套深度匹配的闭合标签位置('<' 处); 跳过注释/PI。from=开标签尾后。
static size_t svgMatchClose(const std::string& text, size_t from, const std::string& nm) {
    size_t depth = 1, pos = from;
    while (pos < text.size()) {
        size_t lt = text.find('<', pos);
        if (lt == std::string::npos) return std::string::npos;
        if (text.compare(lt, 4, "<!--") == 0) {
            size_t e = text.find("-->", lt + 4);
            if (e == std::string::npos) return std::string::npos;
            pos = e + 3; continue;
        }
        if (lt + 1 < text.size() && (text[lt + 1] == '?' || text[lt + 1] == '!')) {
            size_t e = text.find('>', lt + 2);
            if (e == std::string::npos) return std::string::npos;
            pos = e + 1; continue;
        }
        if (text.compare(lt, 2, "</") == 0) {
            size_t a = lt + 2;
            if (text.compare(a, nm.size(), nm) == 0) {
                char nxt = a + nm.size() < text.size() ? text[a + nm.size()] : '>';
                if (nxt == '>' || nxt == ' ' || nxt == '\t' || nxt == '\n' || nxt == '\r') {
                    depth--;
                    if (depth == 0) return lt;
                }
            }
            pos = text.find('>', lt);
            if (pos == std::string::npos) return std::string::npos;
            pos++; continue;
        }
        // 开标签 <nm(边界校验), 自闭合不入深度
        if (text.compare(lt + 1, nm.size(), nm) == 0) {
            size_t a = lt + 1 + nm.size();
            char nxt = a < text.size() ? text[a] : '>';
            if (nxt == '>' || nxt == '/' || nxt == ' ' || nxt == '\t' || nxt == '\n' || nxt == '\r') {
                size_t gt = svgTagEnd(text, lt);
                if (gt == std::string::npos) return std::string::npos;
                if (text[gt - 1] != '/') depth++;
                pos = gt + 1; continue;
            }
        }
        size_t e = svgTagEnd(text, lt);
        if (e == std::string::npos) return std::string::npos;
        pos = e + 1;
    }
    return std::string::npos;
}

// SVG 长度单位 → px(96dpi, 与 nanosvg 同口径); '%' 无容器参照不解析(返回 false)。
static bool svgParseLenPx(const std::string& s, float& out) {
    size_t e = 0;
    while (e < s.size() && (isdigit((unsigned char)s[e]) || s[e] == '.' || s[e] == '-' || s[e] == '+')) e++;
    if (e == 0) return false;
    float v = (float)atof(s.substr(0, e).c_str());
    std::string unit = s.substr(e);
    size_t sp = unit.find_first_not_of(" \t");
    if (sp != std::string::npos) unit = unit.substr(sp);
    const float dpi = 96.f;
    if (unit.empty() || unit == "px") out = v;
    else if (unit == "pt") out = v * dpi / 72.f;
    else if (unit == "pc") out = v * dpi / 6.f;
    else if (unit == "mm") out = v * dpi / 25.4f;
    else if (unit == "cm") out = v * dpi / 2.54f;
    else if (unit == "in") out = v * dpi;
    else return false;   // em/ex/% 等降级不解析
    return true;
}

// 取坐标列表(x="10 20"多值)首值; 空=失败
static bool svgFirstNum(const std::string& s, float& out) {
    size_t e = 0;
    while (e < s.size() && (isdigit((unsigned char)s[e]) || s[e] == '.' || s[e] == '-' || s[e] == '+')) e++;
    if (e == 0) return false;
    out = (float)atof(s.substr(0, e).c_str());
    return true;
}

// 矩阵平均缩放(列范数均值; 平移/旋转不影响, 斜切取近似)
static float svgXformScale(const float m[6]) {
    float kx = sqrtf(m[0] * m[0] + m[1] * m[1]);
    float ky = sqrtf(m[2] * m[2] + m[3] * m[3]);
    return (kx + ky) * 0.5f;
}

static std::string svgMatrixStr(const float m[6]) {
    char buf[128];
    snprintf(buf, sizeof buf, "matrix(%g,%g,%g,%g,%g,%g)", m[0], m[1], m[2], m[3], m[4], m[5]);
    return buf;
}

// XML 实体解码(&amp;/&lt;/&gt;/&quot;/&apos;/&#NN;/&#xHH;) — 文本内容用
static std::string svgDecodeEntities(const std::string& s) {
    std::string out; out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] != '&') { out += s[i]; continue; }
        size_t e = s.find(';', i);
        if (e == std::string::npos || e - i > 10) { out += '&'; continue; }
        std::string ent = s.substr(i + 1, e - i - 1);
        if (ent == "amp") out += '&';
        else if (ent == "lt") out += '<';
        else if (ent == "gt") out += '>';
        else if (ent == "quot") out += '"';
        else if (ent == "apos") out += '\'';
        else if (ent.size() > 1 && ent[0] == '#') {
            unsigned cp = (ent[1] == 'x' || ent[1] == 'X')
                ? (unsigned)strtoul(ent.c_str() + 2, nullptr, 16)
                : (unsigned)strtoul(ent.c_str() + 1, nullptr, 10);
            if (cp >= 0x80 && cp <= 0x7FFFFF) {          // UTF-8 编码
                if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
                else if (cp < 0x10000) { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
                else { out += (char)(0xF0 | (cp >> 18)); out += (char)(0x80 | ((cp >> 12) & 0x3F)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
            } else if (cp > 0 && cp < 0x80) out += (char)cp;
            else out += "&" + ent + ";";                  // 无法解码保留原文
        } else out += "&" + ent + ";";
        i = e;
    }
    return out;
}

// 百分编码(非字母数字全转义) — fcc-use 旁路标记载体
static std::string svgPctEnc(const std::string& s) {
    std::string out; char buf[8];
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.') out += (char)c;
        else { snprintf(buf, sizeof buf, "%%%02X", c); out += buf; }
    }
    return out;
}
static std::string svgPctDec(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            char hex[3] = { s[i + 1], s[i + 2], 0 };
            out += (char)strtol(hex, nullptr, 16);
            i += 2;
        } else out += s[i];
    }
    return out;
}

// (#3182) shape 内嵌 animate 首值提取(仅 attributeName="d"): SMIL 语义下无初始
// d 的 path 几何由 animate d 提供(t=0=values[0]), 而 nanosvg 对无 d path 不创建
// shape → 曲线缺失 + 文档序配对错位连锁(双腿丢失/落叶轨道失配)。重写阶段注入
// 首帧 d 补齐宿主 shape(预扫描/srcXml 仍走原文 = 无损往返通道不变)。
static bool svgEmbeddedAnimFirstD(const std::string& text, size_t innerStart,
                                  size_t innerEnd, std::string& outD) {
    size_t pos = innerStart;
    while (pos < innerEnd) {
        size_t lt = text.find('<', pos);
        if (lt == std::string::npos || lt >= innerEnd) break;
        if (text.compare(lt, 4, "<!--") == 0) {
            size_t e = text.find("-->", lt + 4);
            pos = (e == std::string::npos) ? innerEnd : e + 3;
            continue;
        }
        if (lt + 1 < text.size() && (text[lt + 1] == '?' || text[lt + 1] == '!')) {
            size_t e = text.find('>', lt + 2);
            pos = (e == std::string::npos) ? innerEnd : e + 1;
            continue;
        }
        size_t gt = svgTagEnd(text, lt);
        if (gt == std::string::npos) break;
        std::string body = text.substr(lt + 1, gt - lt - 1);
        bool selfClose = !body.empty() && body.back() == '/';
        if (selfClose) body.pop_back();
        std::string nm = body;
        size_t e = nm.find_first_of(" \t\r\n");
        if (e != std::string::npos) nm.resize(e);
        if (nm == "animate") {
            std::string attr;
            svgExtractAttr(body, "attributeName", attr);
            if (attr == "d") {
                std::string vals;
                if (svgExtractAttr(body, "values", vals) && !vals.empty()) {
                    size_t semi = vals.find(';');
                    std::string first = vals.substr(0, semi);
                    size_t a = first.find_first_not_of(" \t\r\n");
                    size_t b = first.find_last_not_of(" \t\r\n");
                    if (a != std::string::npos) { outD = first.substr(a, b - a + 1); return true; }
                }
                std::string from, to;
                if (svgExtractAttr(body, "from", from) && svgExtractAttr(body, "to", to) &&
                    !from.empty()) { outD = from; return true; }
                if (svgExtractAttr(body, "to", to) && !to.empty()) { outD = to; return true; }
            }
        }
        pos = gt + 1;
    }
    return false;
}

// 非渲染容器(整支剥离/跳过) — nanosvg 会把它们内部 shape 当普通图形渲染(缺口),
// 重写侧剥离后由本事务的 clipPath 映射与旁路通道接管语义。
static bool svgIsNoRenderTag(const std::string& n) {
    return n == "clipPath" || n == "mask" || n == "pattern" || n == "filter" ||
           n == "marker" || n == "symbol" || n == "title" || n == "desc" ||
           n == "metadata" || n == "script";
}

// id → 元素信息(含 defs; 解引用展开用)
struct SvgElemInfo { std::string tag, full, inner; };
static void svgCollectIdElems(const std::string& text, std::map<std::string, SvgElemInfo>& out) {
    size_t pos = 0;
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
        if (text.compare(lt, 2, "</") == 0) { pos = text.find('>', lt) + 1; continue; }
        size_t gt = svgTagEnd(text, lt);
        if (gt == std::string::npos) break;
        std::string body = text.substr(lt + 1, gt - lt - 1);
        bool selfClose = !body.empty() && body.back() == '/';
        if (selfClose) body.pop_back();
        std::string nm = body;
        size_t e = nm.find_first_of(" \t\r\n");
        if (e != std::string::npos) nm.resize(e);
        size_t endPos = gt + 1;
        SvgElemInfo ei; ei.tag = nm;
        if (!selfClose) {
            size_t c = svgMatchClose(text, gt + 1, nm);
            if (c != std::string::npos) { endPos = text.find('>', c) + 1; ei.inner = text.substr(gt + 1, c - (gt + 1)); }
            else { endPos = gt + 1; ei.inner = text.substr(gt + 1); }
        }
        ei.full = text.substr(lt, endPos - lt);
        std::string idv;
        svgExtractAttr(body, "id", idv);
        if (!idv.empty()) out[idv] = std::move(ei);
        pos = gt + 1;    // 下降遍历: 嵌套容器内元素 id 也要收集(defs 内 g 包裹的 use 目标)
    }
}

// 扫描开标签属性对(key="value"/key='value'), 非排除键追加到 out(前导空格)
static void svgScanAttrPairs(const std::string& body, const char* const* excl, size_t nExcl, std::string& out) {
    size_t p = 0;
    while (p < body.size()) {
        while (p < body.size() && isspace((unsigned char)body[p])) p++;
        size_t k0 = p;
        while (p < body.size() && body[p] != '=' && !isspace((unsigned char)body[p])) p++;
        std::string key = body.substr(k0, p - k0);
        while (p < body.size() && isspace((unsigned char)body[p])) p++;
        if (p < body.size() && body[p] == '=') {
            p++;
            while (p < body.size() && isspace((unsigned char)body[p])) p++;
            char qq = p < body.size() ? body[p] : 0;
            size_t v0 = p + 1, v1 = v0;
            if (qq == '"' || qq == '\'') { v1 = body.find(qq, v0); if (v1 == std::string::npos) v1 = body.size(); }
            else { while (v1 < body.size() && !isspace((unsigned char)body[v1])) v1++; }
            std::string val = body.substr(v0, v1 - v0);
            bool skip = false;
            for (size_t i = 0; i < nExcl; i++) if (key == excl[i]) { skip = true; break; }
            if (!skip) out += " " + key + "=\"" + val + "\"";
            p = (v1 < body.size() && body[v1] == qq) ? v1 + 1 : v1;
        } else p++;
    }
}

// (#3353) 形状原文是否含内嵌 SMIL opacity 动画(<animate attributeName="opacity">)
static bool svgHasOpacityAnim(const std::string& raw) {
    size_t p = 0;
    while ((p = raw.find("<animate", p)) != std::string::npos) {
        size_t gt = raw.find('>', p);
        if (gt == std::string::npos) break;
        std::string tag = raw.substr(p, gt - p + 1);
        if (tag.find("attributeName=\"opacity\"") != std::string::npos ||
            tag.find("attributeName='opacity'") != std::string::npos)
            return true;
        p = gt + 1;
    }
    return false;
}

// use 展开 + 非渲染容器剥离的递归重写(active=引用链环检测)
static std::string svgRewriteRenderBody(const std::string& text, int depth,
                                        std::vector<std::string>& active,
                                        const std::map<std::string, SvgElemInfo>& idMap) {
    if (depth > 8) return text;      // 展开深度上限(嵌套 use 链)
    std::string out; out.reserve(text.size());
    size_t pos = 0, defsDepth = 0;
    while (pos < text.size()) {
        size_t lt = text.find('<', pos);
        if (lt == std::string::npos) { out += text.substr(pos); break; }
        out += text.substr(pos, lt - pos);
        if (text.compare(lt, 4, "<!--") == 0) {
            size_t e = text.find("-->", lt + 4);
            if (e == std::string::npos) break;
            out += text.substr(lt, e + 3 - lt); pos = e + 3; continue;
        }
        if (lt + 1 < text.size() && (text[lt + 1] == '?' || text[lt + 1] == '!')) {
            size_t e = text.find('>', lt + 2);
            if (e == std::string::npos) break;
            out += text.substr(lt, e + 1 - lt); pos = e + 1; continue;
        }
        if (text.compare(lt, 2, "</") == 0) {
            size_t e = text.find('>', lt);
            if (e == std::string::npos) break;
            std::string cnm = text.substr(lt + 2, e - lt - 2);
            size_t ce = cnm.find_first_of(" \t\r\n");
            if (ce != std::string::npos) cnm.resize(ce);
            if (cnm == "defs" && defsDepth > 0) defsDepth--;
            out += text.substr(lt, e + 1 - lt); pos = e + 1; continue;
        }
        size_t gt = svgTagEnd(text, lt);
        if (gt == std::string::npos) break;
        std::string body = text.substr(lt + 1, gt - lt - 1);
        bool selfClose = !body.empty() && body.back() == '/';
        if (selfClose) body.pop_back();
        std::string nm = body;
        size_t e = nm.find_first_of(" \t\r\n");
        if (e != std::string::npos) nm.resize(e);
        size_t endPos = gt + 1;
        if (!selfClose) {
            size_t c = svgMatchClose(text, gt + 1, nm);
            endPos = (c == std::string::npos) ? gt + 1 : text.find('>', c) + 1;
        }
        if (nm == "defs") { defsDepth++; out += text.substr(lt, gt + 1 - lt); pos = gt + 1; continue; }   // 走进 defs(内容逐元素原样保留)
        if (defsDepth > 0) { out += text.substr(lt, endPos - lt); pos = endPos; continue; }
        std::string disp;
        svgExtractAttr(body, "display", disp);
        if (svgIsNoRenderTag(nm)) {          // 整支剥离(渲染无关; clipPath 另行映射)
            pos = endPos; continue;
        }
        // (#3363根修) line→path 等价转换: nanosvg 不解析 <line> → 雨滴等 line 元素
        // 零曲线(JS 组级 opacity/逐滴 transform 目标全断, 风主 sr2 雨无效实锤)。
        // 转换 M x1 y1 L x2 y2, 其余属性(id/stroke/opacity...)原样透传 — svgPreScan
        // (rewText 口径)与 nanosvg 同见 path, docShapeIdx/组帧区间保持一致。
        if (nm == "line" && disp != "none") {
            std::string x1, y1v, x2, y2;
            svgExtractAttr(body, "x1", x1);
            svgExtractAttr(body, "y1", y1v);
            svgExtractAttr(body, "x2", x2);
            svgExtractAttr(body, "y2", y2);
            if (!x1.empty() && !y1v.empty() && !x2.empty() && !y2.empty()) {
                static const char* const kLineGeoAttr[] = {"x1", "y1", "x2", "y2"};
                // (#3363根修) 剥离前导tag名再解析: body含tag名"line"(无值键),
                // svgScanAttrPairs 对无值键只 p++1 → "id"的'i'被吞 → "d"成键,
                // id 全灭(取证 kept=[ d="rd0"] 实锤)
                std::string attrsBody = body;
                size_t sp3 = attrsBody.find_first_of(" \t\r\n");
                if (sp3 != std::string::npos) attrsBody = attrsBody.substr(sp3 + 1);
                else attrsBody.clear();
                std::string kept;
                svgScanAttrPairs(attrsBody, kLineGeoAttr, 4, kept);
                // (#3363) 局部端点快照(JS setAttribute x1/y1/x2/y2 动态重建锚点
                // 表用): 渲染侧 getViewerVecCache 从 srcXml 提取, 与曲线锚点
                // (画布域)两点解算均匀烘焙矩阵(lineMat), data-* 属性浏览器忽略。
                std::string prod = "<path" + kept + " data-fcc-line=\"" + x1 + "," +
                                   y1v + "," + x2 + "," + y2 + "\" d=\"M " + x1 +
                                   " " + y1v + " L " + x2 + " " + y2 + "\"";
                // (#3426根修) 非自闭合line(带子级animate/animateTransform): 保留子级 —
                // 输出 <path ...>子级</path>。旧版自闭合+pos=endPos跳过子级 → 路面虚线
                // translate/速度线opacity轨全丢(两问题根因)。prescan se.raw含子级 →
                // extractEmbeddedTracks内嵌轨提取(hostElem精确配对); nanosvg SAX
                // startElement("path")解析形状, animate子级无分支=忽略。
                if (selfClose) {
                    out += prod + "/>";
                } else {
                    out += prod + ">";
                    size_t c = svgMatchClose(text, gt + 1, nm);
                    if (c != std::string::npos)
                        out += text.substr(gt + 1, c - (gt + 1));   // 子级原文
                    out += "</path>";
                }
                pos = endPos; continue;
            }
        }
        if (nm == "use" && disp != "none") {
            std::string hrefv;
            svgExtractAttr(body, "xlink:href", hrefv);
            if (hrefv.empty()) svgExtractAttr(body, "href", hrefv);
            if (!hrefv.empty() && hrefv[0] == '#') hrefv.erase(0, 1);
            auto it = idMap.find(hrefv);
            // symbol/svg 是合法 use 模板(svgIsNoRenderTag 意为"不直接渲染的容器",
            // 模板恰需展开; mask/clipPath/marker 等作目标才不可渲染)
            if (it != idMap.end() && (!svgIsNoRenderTag(it->second.tag) ||
                it->second.tag == "symbol" || it->second.tag == "svg") &&
                it->second.tag != "linearGradient" && it->second.tag != "radialGradient" &&
                it->second.tag != "stop" &&
                std::find(active.begin(), active.end(), hrefv) == active.end()) {
                // 展开链: useXform · translate(ux,uy) [· scale(uw/vbw,uh/vbh) · translate(-vbx,-vby)]
                float M[6]; nsvg__xformIdentity(M);
                std::string tstr;
                svgExtractAttr(body, "transform", tstr);
                if (!tstr.empty()) nsvg__parseTransform(M, tstr.c_str());
                float ux = 0.f, uy = 0.f;
                std::string v;
                if (svgExtractAttr(body, "x", v)) svgFirstNum(v, ux);
                if (svgExtractAttr(body, "y", v)) svgFirstNum(v, uy);
                const SvgElemInfo& tgt = it->second;
                bool isTpl = tgt.tag == "symbol" || tgt.tag == "svg";
                if (isTpl) {
                    float vb[4] = { 0.f, 0.f, -1.f, -1.f };
                    if (svgExtractAttr(tgt.full, "viewBox", v)) {
                        size_t p = 0; int k = 0;
                        while (k < 4) {
                            while (p < v.size() && (v[p] == ' ' || v[p] == ',' || v[p] == '\t' || v[p] == '\n' || v[p] == '\r')) p++;
                            if (p >= v.size()) break;
                            float f; size_t q = p;
                            while (q < v.size() && (isdigit((unsigned char)v[q]) || v[q] == '.' || v[q] == '-' || v[q] == '+')) q++;
                            if (q == p) break;
                            f = (float)atof(v.substr(p, q - p).c_str());
                            vb[k++] = f; p = q;
                        }
                    }
                    float uw = -1.f, uh = -1.f;
                    if (svgExtractAttr(body, "width", v)) svgFirstNum(v, uw);
                    if (svgExtractAttr(body, "height", v)) svgFirstNum(v, uh);
                    // (#3904) SVG 规范 use 展开序: transform · translate(x,y) [· scale · translate(-vb)]
                    // (点先 translate 后 transform)。nanosvg xformMultiply(t,s) 为 t:=s·t, 故右乘
                    // 写作 mulRight(X): M := M·X。
                    auto mulRight = [&M](const float* X) {
                        float tmp[6]; memcpy(tmp, M, sizeof tmp);
                        float r[6]; memcpy(r, X, sizeof r);
                        nsvg__xformMultiply(r, tmp);     // r := tmp·r = M·X
                        memcpy(M, r, sizeof r);
                    };
                    float T[6];
                    nsvg__xformSetTranslation(T, ux, uy); mulRight(T);
                    if (vb[2] > 0 && vb[3] > 0) {
                        float sw = (uw > 0 ? uw : vb[2]) / vb[2], sh = (uh > 0 ? uh : vb[3]) / vb[3];
                        nsvg__xformSetScale(T, sw, sh); mulRight(T);
                        nsvg__xformSetTranslation(T, -vb[0], -vb[1]); mulRight(T);
                    }
                } else {
                    float T[6], tmp[6];
                    nsvg__xformSetTranslation(T, ux, uy);
                    memcpy(tmp, M, sizeof tmp);
                    nsvg__xformMultiply(T, tmp);         // (#3904) T := M·T, 点先 translate(x,y) 后 transform
                    memcpy(M, T, sizeof T);
                }
                // use 的呈现属性继承到副本(排除 use 专有属性)
                std::string gattr;
                {   static const char* useExcl[] = { "x", "y", "width", "height", "transform",
                        "xlink:href", "href", "style" };   // style 内 transform 亦不适用副本; 呈现属性照抄
                    svgScanAttrPairs(body.substr(nm.size()), useExcl, 8, gattr);
                }
                // (#3353) 非保留容器(symbol/自定义标签, content 取 inner): 目标自身呈现属性
                // 复制到包装 g(排除 id/transform/href/x/y/width/height/style), 否则展开后
                // 子元素无 fill → nanosvg 默认黑色。
                if (!svgIsShapeTag(tgt.tag) && tgt.tag != "g" && tgt.tag != "a") {
                    std::string tbody = tgt.full.substr(1 + tgt.tag.size());
                    if (!tbody.empty() && tbody.back() == '>') tbody.pop_back();
                    if (!tbody.empty() && tbody.back() == '/') tbody.pop_back();
                    static const char* const tgtExcl[] = { "id", "transform", "xlink:href", "href",
                        "x", "y", "width", "height", "style" };
                    svgScanAttrPairs(tbody, tgtExcl, 9, gattr);
                }
                // (#3353/#3904) use 目标为容器(g/a)时保留容器本身层次(深拷贝目标元素,
                // SVG use 语义): 目标自身呈现属性(#3353 fill 继承)随原开标签自然生效, 目标
                // transform 不再丢失; 容器内 SMIL 动画的宿主仍是该容器(非 use 包装 g) →
                // 域修正按宿主自身 transform 建模(use x/y 平移归入祖先域), 否则车轮等
                // <g id=wheel>+<use x y> 场景 animateTransform 绕画布原点旋转飞出画面。
                // 容器 id 剥离(多次 use 展开 id 重复; 目标解析走宿主区间/包装 g fcc-use)。
                // svg 模板(viewBox 缩放已并入 M, 保留会双重缩放)与其他标签维持取 inner。
                std::string content;
                active.push_back(hrefv);
                const bool keepContainer = tgt.tag == "g" || tgt.tag == "a";
                if (keepContainer) {
                    std::string tattrs = tgt.full.substr(1 + tgt.tag.size());
                    const size_t tg = tattrs.find('>');
                    if (tg != std::string::npos) tattrs = tattrs.substr(0, tg);
                    if (!tattrs.empty() && tattrs.back() == '/') tattrs.pop_back();   // 自闭合无 inner
                    std::string open = "<" + tgt.tag;
                    static const char* const keepExcl[] = { "id", "href" };
                    svgScanAttrPairs(tattrs, keepExcl, 2, open);   // 剥离 id/href(xlink:href 保留无损), 其余原样
                    open += ">";
                    content = open + svgRewriteRenderBody(tgt.inner, depth + 1, active, idMap) +
                              "</" + tgt.tag + ">";
                } else {
                    content = svgRewriteRenderBody(svgIsShapeTag(tgt.tag) ? tgt.full : tgt.inner,
                                                   depth + 1, active, idMap);
                }
                active.pop_back();
                // (#3158) use 子内容中的 SMIL 动画元素保留(追加展开副本尾部):
                // SMIL 语义=动画元素缺省目标是父元素(use 自身) → use 实例动画
                // (如 <use href="#tree"><animateTransform …/></use> 后掠效果)。
                // 非动画子内容按 SVG 规范不渲染(维持丢弃)。
                if (!selfClose) {
                    size_t c2 = svgMatchClose(text, gt + 1, "use");
                    if (c2 != std::string::npos) {
                        std::string useInner = text.substr(gt + 1, c2 - (gt + 1));
                        std::string kept;
                        size_t up = 0;
                        while (up < useInner.size()) {
                            size_t ult = useInner.find('<', up);
                            if (ult == std::string::npos) break;
                            if (useInner.compare(ult, 4, "<!--") == 0) {
                                size_t e = useInner.find("-->", ult + 4);
                                up = (e == std::string::npos) ? useInner.size() : e + 3;
                                continue;
                            }
                            size_t ugt = svgTagEnd(useInner, ult);
                            if (ugt == std::string::npos) break;
                            std::string ubody = useInner.substr(ult + 1, ugt - ult - 1);
                            bool uself = !ubody.empty() && ubody.back() == '/';
                            if (uself) ubody.pop_back();
                            std::string unm = ubody;
                            size_t ue = unm.find_first_of(" \t\r\n");
                            if (ue != std::string::npos) unm.resize(ue);
                            if (svgIsAnimTag(unm)) {
                                size_t uend = ugt + 1;
                                if (!uself) {   // 动画元素罕见子内容 → 深度配平
                                    size_t mc = svgMatchClose(useInner, ugt + 1, unm);
                                    if (mc != std::string::npos)
                                        uend = useInner.find('>', mc) + 1;
                                }
                                kept += useInner.substr(ult, uend - ult);
                                up = uend;
                            } else {
                                up = ugt + 1;
                            }
                        }
                        if (!kept.empty()) content += kept;
                    }
                }
                out += "<g" + gattr + " transform=\"" + svgMatrixStr(M) + "\"" +
                       " fcc-use=\"" + svgPctEnc(text.substr(lt, endPos - lt)) + "\">" +
                       content + "</g>";
            } else if (disp == "none") {
                // display=none: 直接丢弃
            } else {
                out += text.substr(lt, endPos - lt);   // 引用无效/环/渐变目标: 保留(nanosvg 忽略不渲染)
            }
            pos = endPos; continue;
        }
        if (!selfClose && (nm == "svg" || nm == "g" || nm == "a")) {   // 容器下降: 子内容继续重写
            out += text.substr(lt, gt + 1 - lt);
            pos = gt + 1; continue;
        }
        // (#3182) 无初始 d 的 path + 内嵌 animate d: 注入首帧 d(nanosvg 才创建
        // shape → 曲线/文档序配对/geo 物化全链补齐; 预扫描/srcXml 仍取原文,
        // 无损往返通道不变; t=0 帧值与动画求值起点一致无跳变)
        if (nm == "path" && disp != "none") {
            std::string dval;
            if (!svgExtractAttr(body, "d", dval) || dval.empty()) {
                size_t c = selfClose ? std::string::npos : svgMatchClose(text, gt + 1, "path");
                if (c != std::string::npos) {
                    std::string firstD;
                    if (svgEmbeddedAnimFirstD(text, gt + 1, c, firstD)) {
                        out += text.substr(lt, gt - lt);            // '<path …属性' (不含'>')
                        out += " d=\"" + firstD + "\"";
                        out += text.substr(gt, endPos - gt);        // '>…</path>' 原样
                        pos = endPos;
                        continue;
                    }
                }
            }
        }
        out += text.substr(lt, endPos - lt);   // 叶子/未知元素原样保留(整支)
        pos = endPos;
    }
    return out;
}

static std::string svgRewriteRender(const std::string& text) {
    std::map<std::string, SvgElemInfo> idMap;
    svgCollectIdElems(text, idMap);
    std::vector<std::string> active;
    return svgRewriteRenderBody(text, 0, active, idMap);
}

// viewBox → 画布px 视口变换(与 nanosvg nsvg__scaleToViewbox 同口径: meet/slice
// 均匀缩放 + preserveAspectRatio 对齐)。无 viewBox = 恒等。imgW/imgH=已解析画布。
static void svgViewXform(const std::string& text, float imgW, float imgH, float out[6]) {
    nsvg__xformIdentity(out);
    size_t lt = text.find("<svg");
    if (lt == std::string::npos) return;
    size_t gt = svgTagEnd(text, lt);
    if (gt == std::string::npos) return;
    std::string body = text.substr(lt + 1, gt - lt - 1), v;
    if (!svgExtractAttr(body, "viewBox", v)) return;
    float vb[4] = { 0.f, 0.f, -1.f, -1.f };
    size_t p = 0; int k = 0;
    while (k < 4) {
        while (p < v.size() && (v[p] == ' ' || v[p] == ',' || v[p] == '\t' || v[p] == '\n' || v[p] == '\r')) p++;
        if (p >= v.size()) break;
        size_t q = p;
        while (q < v.size() && (isdigit((unsigned char)v[q]) || v[q] == '.' || v[q] == '-' || v[q] == '+')) q++;
        if (q == p) break;
        vb[k++] = (float)atof(v.substr(p, q - p).c_str());
        p = q;
    }
    if (vb[2] <= 0 || vb[3] <= 0) return;
    float sx = imgW > 0 ? imgW / vb[2] : 1.f, sy = imgH > 0 ? imgH / vb[3] : 1.f;
    int alignX = 1, alignY = 1;                     // xMidYMid meet (SVG 默认)
    bool stretch = false;
    if (svgExtractAttr(body, "preserveAspectRatio", v)) {
        if (v == "none") stretch = true;
        else {
            if (v.find("xMin") != std::string::npos) alignX = 0;
            else if (v.find("xMax") != std::string::npos) alignX = 2;
            if (v.find("YMin") != std::string::npos) alignY = 0;
            else if (v.find("YMax") != std::string::npos) alignY = 2;
            if (v.find("slice") != std::string::npos) { sx = sy = nsvg__maxf(sx, sy); }
            else if (v.find("meet") != std::string::npos) { sx = sy = nsvg__minf(sx, sy); }
        }
    } else {
        sx = sy = nsvg__minf(sx, sy);               // 默认 meet
    }
    float tx = -vb[0], ty = -vb[1];
    if (!stretch) {
        tx += nsvg__viewAlign(vb[2] * sx, imgW, alignX) / sx;
        ty += nsvg__viewAlign(vb[3] * sy, imgH, alignY) / sy;
    }
    out[0] = sx; out[1] = 0.f; out[2] = 0.f; out[3] = sy;
    out[4] = tx * sx; out[5] = ty * sy;
}

// ---- (#3041) text/image/clipPath 独立扫描 ----

// base64(data URI 载体)
static bool svgB64Decode(const std::string& s, std::vector<uint8_t>& out) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    out.clear();
    unsigned acc = 0; int bits = 0;
    for (char c : s) {
        int v = val(c);
        if (v < 0) continue;                      // 忽略空白/填充
        acc = (acc << 6) | (unsigned)v; bits += 6;
        if (bits >= 8) { bits -= 8; out.push_back((uint8_t)((acc >> bits) & 0xFF)); }
    }
    return !out.empty();
}

// "url(#id)" → "id"
static std::string svgUrlId(const std::string& v) {
    size_t a = v.find("url(");
    if (a == std::string::npos) return "";
    size_t b = v.find('#', a);
    if (b == std::string::npos) return "";
    size_t c = v.find(')', b);
    return v.substr(b + 1, c == std::string::npos ? std::string::npos : c - b - 1);
}

// (#3182④) filter defs 扫描: feGaussianBlur stdDeviation 映射(filterId→σ画布px)。
// 渲染模型重写剥离 filter 容器前扫描, 供 shape 的 filter="url(#gid)" 引用解析辉光。
static void svgScanFilterBlurs(const std::string& text, std::map<std::string, float>& out) {
    size_t pos = 0;
    while (pos < text.size()) {
        size_t lt = text.find("<filter", pos);
        if (lt == std::string::npos) break;
        size_t gt = svgTagEnd(text, lt);
        if (gt == std::string::npos) break;
        std::string body = text.substr(lt + 1, gt - lt - 1);
        bool selfClose = !body.empty() && body.back() == '/';
        std::string idv;
        svgExtractAttr(body, "id", idv);
        size_t c = svgMatchClose(text, gt + 1, "filter");
        if (c == std::string::npos) { pos = gt + 1; continue; }
        if (!selfClose && !idv.empty()) {
            std::string inner = text.substr(gt + 1, c - (gt + 1));
            size_t fb = inner.find("<feGaussianBlur");
            if (fb != std::string::npos) {
                size_t fgt = svgTagEnd(inner, fb);
                if (fgt != std::string::npos) {
                    std::string sd;
                    svgExtractAttr(inner.substr(fb, fgt - fb), "stdDeviation", sd);
                    if (!sd.empty()) out[idv] = (float)atof(sd.c_str());
                }
            }
        }
        pos = c + 1;
    }
}

// (#3182①) filter defs 扫描: feTurbulence+feDisplacementMap 毛绒参数映射
// (filterId→(scale=位移振幅px, freq=baseFrequency 周期/px, oct=numOctaves))。fur/furFine类
// 滤镜组合(Turbulence fractalNoise 噪声源 + DisplacementMap in=SourceGraphic
// in2=noise scale=振幅) = SVG毛绒质感的标准写法; 渲染端对采样点做坐标
// 重映射扰动近似。
static void svgScanFilterFur(const std::string& text,
                              std::map<std::string, std::tuple<float, float, int, int>>& out,
                              std::vector<svganim::Track>* animOut = nullptr) {
    size_t pos = 0;
    while (pos < text.size()) {
        size_t lt = text.find("<filter", pos);
        if (lt == std::string::npos) break;
        size_t gt = svgTagEnd(text, lt);
        if (gt == std::string::npos) break;
        std::string body = text.substr(lt + 1, gt - lt - 1);
        bool selfClose = !body.empty() && body.back() == '/';
        std::string idv;
        svgExtractAttr(body, "id", idv);
        size_t c = svgMatchClose(text, gt + 1, "filter");
        if (c == std::string::npos) { pos = gt + 1; continue; }
        if (!selfClose && !idv.empty()) {
            std::string inner = text.substr(gt + 1, c - (gt + 1));
            // feDisplacementMap scale(必须有, 振幅本体)
            size_t fd = inner.find("<feDisplacementMap");
            float scale = 0.f, freq = 0.f;
            if (fd != std::string::npos) {
                size_t fgt = svgTagEnd(inner, fd);
                if (fgt != std::string::npos) {
                    std::string sv;
                    svgExtractAttr(inner.substr(fd, fgt - fd), "scale", sv);
                    if (!sv.empty()) scale = (float)atof(sv.c_str());
                }
            }
            int oct = 2;   // (#3196) numOctaves(缺省2=规范缺省; furFine=3)
            int seed = 0;  // (#3199) feTurbulence seed(规范缺省0; s2 fur=7/furFine=11)
            size_t ft = inner.find("<feTurbulence");
            if (ft != std::string::npos) {
                size_t tgt = svgTagEnd(inner, ft);
                if (tgt != std::string::npos) {
                    std::string fv, ov;
                    svgExtractAttr(inner.substr(ft, tgt - ft), "baseFrequency", fv);
                    if (!fv.empty()) {
                        // 允许 "0.55" 或 "0.55 0.8"(x y两分量→取均值)
                        size_t sp = fv.find(' ');
                        if (sp != std::string::npos) {
                            float a = (float)atof(fv.c_str());
                            float b = (float)atof(fv.c_str() + sp + 1);
                            freq = (a + b) * 0.5f;
                        } else freq = (float)atof(fv.c_str());
                        // (#3208 v16b风主令) 毛发密度加倍: baseFrequency×2
                        // (单位面积毛刺数翻倍, 振幅不变=毛刺长度不变更密实)
                        freq *= 2.0f;
                    }
                    // (#3196) numOctaves 提取(1..5 护性能)
                    svgExtractAttr(inner.substr(ft, tgt - ft), "numOctaves", ov);
                    if (!ov.empty()) {
                        int v = atoi(ov.c_str());
                        if (v >= 1 && v <= 5) oct = v;
                    }
                    // (#3199) seed 提取(feTurbulence 噪声图案种子; SVG 规范缺省 0)
                    svgExtractAttr(inner.substr(ft, tgt - ft), "seed", ov);
                    if (!ov.empty()) seed = atoi(ov.c_str());
                }
            }
            if (scale > 0.01f && freq > 1e-4f) {
                out[idv] = {scale, freq, oct, seed};
                // (#3358) feTurbulence 内嵌 animate(attributeName="baseFrequency")
                // 提取: 水面涟漪等 filter 噪声动画轨。defs 内非 shape 元素,
                // 常规轨道扫描(svgPreScanShapes)不采集 → 就地提取后并入轨道集
                // (调用点 2297+), 目标配对由 S3 的 filter 引用规则完成。
                if (animOut && ft != std::string::npos) {
                    size_t tgt = svgTagEnd(inner, ft);
                    if (tgt != std::string::npos) {
                        std::string tagBody = inner.substr(ft + 1, tgt - ft - 1);
                        std::string elem;
                        if (!tagBody.empty() && tagBody.back() == '/') {
                            elem = inner.substr(ft, tgt - ft);  // 自闭合=仅开标签
                        } else {
                            size_t tc = svgMatchClose(inner, tgt + 1, "feTurbulence");
                            size_t tcEnd = (tc == std::string::npos)
                                         ? inner.size() : tc + 14;  // len("</feTurbulence>")
                            elem = inner.substr(ft, tcEnd - ft);
                        }
                        std::vector<svganim::Track> tmp;
                        svganim::extractEmbeddedTracks(elem, idv, tmp);
                        for (auto& t : tmp) {
                            if (t.attribute != "baseFrequency") continue;
                            // 宿主为 defs 内 filter 元素而非渲染 shape: 清 hostElem,
                            // targetId=filter id → S3 按 filter="url(#id)" 找目标曲线。
                            t.hostElem.clear();
                            animOut->push_back(std::move(t));
                        }
                    }
                }
            }
        }
        pos = c + 1;
    }
}

// (#3199) filter defs 扫描: feDropShadow 组投影参数映射
// (filterId→(dx, dy, stdDeviation, flood-color×flood-opacity))。feDropShadow 规范
// 语义 = feGaussianBlur(SourceAlpha) + feOffset(dx,dy) + feFlood(in 合成) under
// SourceGraphic; fcc 渲染近似 = 组几何 coverage → flood 色层 → blur → 偏移合成
// 于组内容下方。同族 blur/fur 扫描模式。
struct SvgDropShadowParams {
    float dx = 0.f, dy = 0.f, sigma = 0.f;
    uint8_t col[4] = {0, 0, 0, 0};   // flood-color × flood-opacity (straight RGBA)
};
static void svgScanFilterShadow(const std::string& text,
                                std::map<std::string, SvgDropShadowParams>& out) {
    size_t pos = 0;
    while (pos < text.size()) {
        size_t lt = text.find("<filter", pos);
        if (lt == std::string::npos) break;
        size_t gt = svgTagEnd(text, lt);
        if (gt == std::string::npos) break;
        std::string body = text.substr(lt + 1, gt - lt - 1);
        bool selfClose = !body.empty() && body.back() == '/';
        std::string idv;
        svgExtractAttr(body, "id", idv);
        size_t c = svgMatchClose(text, gt + 1, "filter");
        if (c == std::string::npos) { pos = gt + 1; continue; }
        if (!selfClose && !idv.empty()) {
            std::string inner = text.substr(gt + 1, c - (gt + 1));
            size_t fds = inner.find("<feDropShadow");
            if (fds != std::string::npos) {
                size_t fgt = svgTagEnd(inner, fds);
                if (fgt != std::string::npos) {
                    std::string tag = inner.substr(fds, fgt - fds);
                    SvgDropShadowParams p;
                    std::string v;
                    if (svgExtractAttr(tag, "dx", v)) p.dx = (float)atof(v.c_str());
                    if (svgExtractAttr(tag, "dy", v)) p.dy = (float)atof(v.c_str());
                    if (svgExtractAttr(tag, "stdDeviation", v)) p.sigma = (float)atof(v.c_str());
                    float floodOp = 1.f;
                    if (svgExtractAttr(tag, "flood-opacity", v)) floodOp = (float)atof(v.c_str());
                    floodOp = std::clamp(floodOp, 0.f, 1.f);
                    std::string fc = "#000000";   // 规范缺省 flood-color=black
                    if (svgExtractAttr(tag, "flood-color", v) && !v.empty()) fc = v;
                    // (#3208根修) nsvg__parseColor只打包RGB(alpha=0, 见1229注释) —
                    // svgUnpackColor的out[3]=0×floodOp=0 → shadowCol alpha恒0 →
                    // ssp.opacity=0 → feDropShadow全透明不可见(阴影整体丢失根因)。
                    // flood-color语义=不透明色×flood-opacity: alpha显式组装。
                    unsigned fcc2 = nsvg__parseColor(fc.c_str());
                    p.col[0] = (unsigned char)(fcc2 & 0xff);
                    p.col[1] = (unsigned char)((fcc2 >> 8) & 0xff);
                    p.col[2] = (unsigned char)((fcc2 >> 16) & 0xff);
                    p.col[3] = (unsigned char)(floodOp * 255.0f + 0.5f);
                    if (p.sigma > 0.01f || std::abs(p.dx) > 0.01f || std::abs(p.dy) > 0.01f)
                        out[idv] = p;
                }
            }
        }
        pos = c + 1;
    }
}

// font-family 候选串 → 首选(去引号/空白); 通用族保留原样(渲染兜底链)
static std::string svgFirstFamily(const std::string& v) {
    size_t a = 0, b = v.find(',');
    std::string f = v.substr(a, b == std::string::npos ? std::string::npos : b - a);
    size_t s = f.find_first_not_of(" \t\"'");
    size_t e = f.find_last_not_of(" \t\"'");
    if (s == std::string::npos) return "";
    return f.substr(s, e - s + 1);
}

// xml:space=default 空白折叠: 连续空白→单空格(词间保留)
static std::string svgCollapseWs(const std::string& s) {
    std::string out; bool ws = false;
    for (char c : s) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') { ws = true; continue; }
        if (ws && !out.empty()) out += ' ';
        ws = false;
        out += c;
    }
    if (ws && !out.empty()) out += ' ';
    return out;
}

// 双线性重采样(straight RGBA): src sw×sh → dst dw×dh
static void svgResampleRGBA(const uint8_t* src, int sw, int sh,
                            std::vector<uint8_t>& dst, int dw, int dh) {
    dst.assign((size_t)dw * dh * 4, 0);
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    for (int y = 0; y < dh; y++) {
        float fy = ((float)y + 0.5f) * (float)sh / (float)dh - 0.5f;
        int y0 = (int)floorf(fy); if (y0 < 0) y0 = 0; if (y0 > sh - 1) y0 = sh - 1;
        int y1 = y0 + 1 < sh ? y0 + 1 : sh - 1;
        float wy = fy - (float)((int)floorf(fy)); if (wy < 0) wy = 0; if (wy > 1) wy = 1;
        for (int x = 0; x < dw; x++) {
            float fx = ((float)x + 0.5f) * (float)sw / (float)dw - 0.5f;
            int x0 = (int)floorf(fx); if (x0 < 0) x0 = 0; if (x0 > sw - 1) x0 = sw - 1;
            int x1 = x0 + 1 < sw ? x0 + 1 : sw - 1;
            float wx = fx - (float)((int)floorf(fx)); if (wx < 0) wx = 0; if (wx > 1) wx = 1;
            const uint8_t* p00 = src + ((size_t)y0 * sw + x0) * 4;
            const uint8_t* p01 = src + ((size_t)y0 * sw + x1) * 4;
            const uint8_t* p10 = src + ((size_t)y1 * sw + x0) * 4;
            const uint8_t* p11 = src + ((size_t)y1 * sw + x1) * 4;
            uint8_t* d = dst.data() + ((size_t)y * dw + x) * 4;
            for (int k = 0; k < 4; k++) {
                float a = p00[k] + (p01[k] - p00[k]) * wx;
                float b = p10[k] + (p11[k] - p10[k]) * wx;
                d[k] = (uint8_t)(a + (b - a) * wy + 0.5f);
              }
          }
      }
 }

// <text>/<tspan> + <image> + defs 内 gradient/clipPath 独立扫描(文档序)。
// text: nanosvg 不解析文本 → 本扫描器按继承栈(font/fill/opacity…) + 容器 transform
// 链 + viewBox 视口换算(与曲线档同坐标口径)产出 SvgTextItem。多值坐标列表取首值;
// 无定位续段并入前项(无字体度量不可推排, svg-todo §5)。渐变填充降级 stop 均值色,
// 引用串入 fillRef 旁路。image: href(data URI/相对路径)解码→双线性重采样内嵌化,
// preserveAspectRatio meet(默认居中)/slice/stretch 落位; transform 作用四角取包围盒
// (旋转/翻转显示近似, svg-todo §5)。clipPath 定义收集入 out.clipDefs(展开消费)。
static void svgScanTextImages(const std::string& text, const std::string& baseDir,
                              const float viewT[6], SvgVectorDoc& out) {
    out.textItems.clear(); out.imageItems.clear(); out.clipDefs.clear();
    std::map<std::string, std::vector<SvgStop>> grads;

    size_t pos = 0, defsDepth = 0, shapeCount = 0;
    std::vector<std::map<std::string, std::string>> inh;   // 呈现属性继承栈
    std::vector<float> opAcc;                              // opacity 累积链
    std::vector<float> xfStack;                            // 容器复合矩阵(6/帧)
    inh.push_back(std::map<std::string, std::string>());
    opAcc.push_back(1.f);
    float identity[6] = { 1.f, 0.f, 0.f, 1.f, 0.f, 0.f };
    xfStack.assign(identity, identity + 6);
    {   // root svg 呈现属性入栈
        size_t lt = text.find("<svg");
        if (lt != std::string::npos) {
            size_t gt = svgTagEnd(text, lt);
            if (gt != std::string::npos) {
                std::string body = text.substr(lt + 1, gt - lt - 1), v;
                const char* keys[] = { "font-family", "font-size", "font-weight", "font-style",
                                       "text-anchor", "text-decoration", "letter-spacing",
                                       "fill", "fill-opacity", "color" };
                for (const char* k : keys)
                    if (svgExtractAttr(body, k, v)) inh[0][k] = v;
            }
        }
    }

    auto resolve = [&](const char* key) -> std::string {
        for (int i = (int)inh.size() - 1; i >= 0; i--) {
            auto it = inh[i].find(key);
            if (it != inh[i].end() && !it->second.empty()) return it->second;
        }
        return "";
    };
    auto ownOpacity = [](const std::string& body) -> float {
        std::string v; float f = 1.f;
        if (svgExtractAttr(body, "opacity", v) && svgFirstNum(v, f)) return f;
        return 1.f;
    };
    auto parsePaint = [&](const std::string& fillStr, float fillOp, float op,
                          uint8_t outCol[4], std::string& refOut) -> bool {
        // 返回 false=不可见(none/透明)
        refOut.clear();
        std::string gid = svgUrlId(fillStr);
        if (!gid.empty()) {
            auto it = grads.find(gid);
            if (it != grads.end() && !it->second.empty()) {
                int r = 0, g = 0, b = 0, a = 0;
                for (const auto& s : it->second) { r += s.col[0]; g += s.col[1]; b += s.col[2]; a += s.col[3]; }
                int n = (int)it->second.size();
                outCol[0] = (uint8_t)(r / n); outCol[1] = (uint8_t)(g / n);
                outCol[2] = (uint8_t)(b / n);
                outCol[3] = (uint8_t)((float)(a / n) / 255.f * fillOp * op * 255.f + 0.5f);
                refOut = fillStr;
                return outCol[3] > 0;
            }
            outCol[0] = outCol[1] = outCol[2] = 0; outCol[3] = (uint8_t)(fillOp * op * 255.f + 0.5f);   // 引用无效→黑(SVG 兜底)
            refOut = fillStr;
            return true;
        }
        if (fillStr == "none" || fillStr.empty()) {
            if (fillStr.empty()) { outCol[0] = outCol[1] = outCol[2] = 0; outCol[3] = (uint8_t)(fillOp * op * 255.f + 0.5f); return outCol[3] > 0; }
            return false;                                   // fill=none 文本不可见
        }
        unsigned c = nsvg__parseColor(fillStr.c_str());
        // nsvg__parseColor 只打包 RGB(byte0=r, NSVG_RGB), alpha 由 fill-opacity/opacity
        // 决定(nanosvg 侧在 shape->fill.color 才 |= opacity<<24) → 此处透明度取合成链
        outCol[0] = (uint8_t)(c & 0xff); outCol[1] = (uint8_t)((c >> 8) & 0xff);
        outCol[2] = (uint8_t)((c >> 16) & 0xff);
        outCol[3] = (uint8_t)(fillOp * op * 255.f + 0.5f);
        return outCol[3] > 0;
    };

    // ---- <text> 内容递归游标(tspan 嵌套/续段并入/实体解码) ----
    int penDocShape = 0;   // 当前 text 元素入文档时的 shape 计数(闭包捕获快照)
    std::string curTextRaw; // 当前 text 元素原文(签名/溯源旁路)
    std::string curTextId;  // 当前 text 元素 id(JS textContent 动态映射用, 空=无id)
    struct PenState { float x = 0.f, y = 0.f; int openItem = -1; };
    std::function<void(const std::string&, const float*, const std::map<std::string, std::string>&,
                       float, PenState&)> walkText =
        [&](const std::string& inner, const float chain[6],
            const std::map<std::string, std::string>& merged, float op, PenState& pen) {
            size_t p = 0;
            std::string preserve;
            auto mit = merged.find("xml:space");
            if (mit != merged.end()) preserve = mit->second;
            auto flushSeg = [&](std::string seg) {
                if (seg.empty()) return;
                if (pen.openItem >= 0) { out.textItems[pen.openItem].text += seg; return; }
                SvgTextItem it;
                float F[6]; memcpy(F, viewT, 24);
                float C[6]; memcpy(C, chain, 24);   // nsvg__xformMultiply(dst,src) 第二参非const, 做可变副本
                nsvg__xformMultiply(F, C);
                nsvg__xformPoint(&it.x, &it.y, pen.x, pen.y, F);
                float sc = svgXformScale(F);
                std::string v;
                auto get = [&](const char* k) -> std::string {
                    auto i2 = merged.find(k);
                    if (i2 != merged.end() && !i2->second.empty()) return i2->second;
                    return resolve(k);   // 容器/根继承链兜底(g 上的 font-*/fill 声明)
                };
                it.text = seg;
                it.fontFamily = svgFirstFamily(get("font-family"));
                float fs = 16.f; if (!svgParseLenPx(get("font-size"), fs)) fs = 16.f;
                it.fontSizePx = fs * sc;
                std::string wv = get("font-weight");
                if (wv == "bold") it.weight = 700;
                else if (wv == "bolder") it.weight = 900;
                else if (wv == "lighter") it.weight = 300;
                else if (!wv.empty()) it.weight = atoi(wv.c_str());
                std::string st = get("font-style");
                it.italic = (st == "italic" || st == "oblique") ? 1 : 0;
                std::string an = get("text-anchor");
                it.textAlign = an == "middle" ? 1 : (an == "end" ? 2 : 0);
                it.decoration = get("text-decoration");
                float ls = 0.f; if (svgParseLenPx(get("letter-spacing"), ls)) it.letterSpacingPx = ls * sc;
                std::string fillStr = get("fill");
                if (fillStr.empty()) fillStr = resolve("fill");
                float fillOp = 1.f;
                { std::string fo = get("fill-opacity"); if (fo.empty()) fo = resolve("fill-opacity"); if (!fo.empty()) svgFirstNum(fo, fillOp); }
                if (fillStr == "currentColor" || fillStr.empty()) {
                    std::string col = get("color"); if (col.empty()) col = resolve("color");
                    fillStr = col.empty() ? "black" : col;
                }
                if (!parsePaint(fillStr, fillOp, op, it.color, it.fillRef)) return;   // none/透明=不可见
                it.docShapeIdx = penDocShape;
                it.srcXml = curTextRaw;
                it.id = curTextId;
                out.textItems.push_back(std::move(it));
                pen.openItem = (int)out.textItems.size() - 1;
            };
            while (p < inner.size()) {
                size_t lt = inner.find('<', p);
                std::string raw = inner.substr(p, (lt == std::string::npos ? inner.size() : lt) - p);
                if (!raw.empty()) {
                    std::string dec = svgDecodeEntities(raw);
                    if (preserve != "preserve") dec = svgCollapseWs(dec);
                    if (!dec.empty()) flushSeg(dec);
                }
                if (lt == std::string::npos) break;
                if (inner.compare(lt, 4, "<!--") == 0) {
                    size_t e = inner.find("-->", lt + 4);
                    p = (e == std::string::npos) ? inner.size() : e + 3; continue;
                }
                size_t gt = svgTagEnd(inner, lt);
                if (gt == std::string::npos) break;
                std::string body = inner.substr(lt + 1, gt - lt - 1);
                bool selfClose = !body.empty() && body.back() == '/';
                if (selfClose) body.pop_back();
                std::string nm = body;
                size_t e = nm.find_first_of(" \t\r\n");
                if (e != std::string::npos) nm.resize(e);
                size_t endPos = gt + 1, closeAt = std::string::npos;
                if (!selfClose) {
                    closeAt = svgMatchClose(inner, gt + 1, nm);
                    endPos = (closeAt == std::string::npos) ? gt + 1 : inner.find('>', closeAt) + 1;
                }
                if (nm == "tspan") {
                    std::map<std::string, std::string> m2 = merged;
                    std::string v;
                    const char* keys[] = { "font-family", "font-size", "font-weight", "font-style",
                                           "text-anchor", "text-decoration", "letter-spacing",
                                           "fill", "fill-opacity", "color", "xml:space" };
                    for (const char* k : keys)
                        if (svgExtractAttr(body, k, v)) m2[k] = v;
                    bool positioned = false;
                    if (svgExtractAttr(body, "x", v)) { float f; if (svgFirstNum(v, f)) { pen.x = f; positioned = true; } }
                    if (svgExtractAttr(body, "dx", v)) { float f; if (svgFirstNum(v, f)) { pen.x += f; positioned = true; } }
                    if (svgExtractAttr(body, "y", v)) { float f; if (svgFirstNum(v, f)) { pen.y = f; positioned = true; } }
                    if (svgExtractAttr(body, "dy", v)) { float f; if (svgFirstNum(v, f)) { pen.y += f; positioned = true; } }
                    if (positioned) pen.openItem = -1;     // 新定位起新项(逐 tspan 独立项=绝对定位保真)
                    float op2 = op;
                    { std::string o; float f = 1.f; if (svgExtractAttr(body, "opacity", v) && svgFirstNum(v, f)) op2 = op * f; }
                    walkText(closeAt != std::string::npos ? inner.substr(gt + 1, closeAt - (gt + 1)) : std::string(),
                             chain, m2, op2, pen);   // 形参序: (inner, chain, mergedAttrs, opacityAcc, pen)
                } else if (nm == "tbreak") {
                    if (pen.openItem >= 0) out.textItems[pen.openItem].text += "\n";
                }   // 其余子元素(textPath/a/…)降级跳过(svg-todo §5)
                p = endPos;
            }
        };

    while (pos < text.size()) {
        size_t lt = text.find('<', pos);
        if (lt == std::string::npos) break;
        if (text.compare(lt, 4, "<!--") == 0) {
            size_t e = text.find("-->", lt + 4);
            pos = (e == std::string::npos) ? text.size() : e + 3; continue;
        }
        if (lt + 1 < text.size() && (text[lt + 1] == '?' || text[lt + 1] == '!')) {
            size_t e = text.find('>', lt + 2);
            pos = (e == std::string::npos) ? text.size() : e + 1; continue;
        }
        if (text.compare(lt, 2, "</") == 0) {
            size_t e = text.find('>', lt);
            if (e == std::string::npos) break;
            if (defsDepth > 0) defsDepth--;
            if (inh.size() > 1) { inh.pop_back(); opAcc.pop_back(); xfStack.resize(xfStack.size() - 6); }
            pos = e + 1; continue;
        }
        size_t gt = svgTagEnd(text, lt);
        if (gt == std::string::npos) break;
        std::string body = text.substr(lt + 1, gt - lt - 1);
        bool selfClose = !body.empty() && body.back() == '/';
        if (selfClose) body.pop_back();
        std::string nm = body;
        size_t e = nm.find_first_of(" \t\r\n");
        if (e != std::string::npos) nm.resize(e);
        size_t endPos = gt + 1, closeAt = std::string::npos;
        if (!selfClose) {
            closeAt = svgMatchClose(text, gt + 1, nm);
            if (closeAt != std::string::npos) endPos = text.find('>', closeAt) + 1;
        }
        std::string idv, disp, v;
        svgExtractAttr(body, "id", idv);
        svgExtractAttr(body, "display", disp);

        if (nm == "defs") {                      // 走进 defs(gradient/clipPath 在内提取; </defs> 出栈配平)
            defsDepth++;
            if (!selfClose) {
                inh.push_back(std::map<std::string, std::string>());
                opAcc.push_back(opAcc.back());
                for (int i = 0; i < 6; i++) xfStack.push_back(xfStack[xfStack.size() - 6 + i]);
            }
            pos = gt + 1; continue;
        }

        if (nm == "linearGradient" || nm == "radialGradient") {
            // stop 表(文本渐变填充引用解析用); 整支消费(stop 子元素就地解析)
            if (!idv.empty()) {
                std::string inner = closeAt != std::string::npos ? text.substr(gt + 1, closeAt - (gt + 1)) : std::string();
                std::vector<SvgStop> stops;
                size_t q = 0;
                while (q < inner.size()) {
                    size_t s0 = inner.find("<stop", q);
                    if (s0 == std::string::npos) break;
                    size_t s1 = svgTagEnd(inner, s0);
                    if (s1 == std::string::npos) break;
                    std::string sb = inner.substr(s0 + 5, s1 - s0 - 5);
                    SvgStop st; float off = 0.f;
                    if (svgExtractAttr(sb, "offset", v)) {
                        if (v.find('%') != std::string::npos) off = (float)(atof(v.c_str()) / 100.0);
                        else svgFirstNum(v, off);
                    }
                    st.off = off;
                    std::string scol;
                    if (svgExtractAttr(sb, "stop-color", v)) scol = v; else scol = "black";
                    unsigned cc = nsvg__parseColor(scol.c_str());
                    st.col[0] = (uint8_t)(cc & 0xff); st.col[1] = (uint8_t)((cc >> 8) & 0xff);
                    st.col[2] = (uint8_t)((cc >> 16) & 0xff);
                    float so = 1.f; if (svgExtractAttr(sb, "stop-opacity", v)) svgFirstNum(v, so);
                    st.col[3] = (uint8_t)(so * 255.f + 0.5f);
                    stops.push_back(st);
                    q = s1 + 1;
                }
                grads[idv] = std::move(stops);
            }
            pos = endPos; continue;
        }
        if (nm == "clipPath") {
            if (!idv.empty()) {
                SvgClipDefLite cd;
                cd.id = idv;
                cd.inner = closeAt != std::string::npos ? text.substr(gt + 1, closeAt - (gt + 1)) : std::string();
                svgExtractAttr(body, "clipPathUnits", cd.units);
                svgExtractAttr(body, "transform", cd.xform);
                cd.raw = text.substr(lt, endPos - lt);
                out.clipDefs.push_back(std::move(cd));
            }
            pos = endPos; continue;
        }

        if (defsDepth > 0) { pos = endPos; continue; }     // defs 其余内容不渲染

        if (nm == "text" && disp != "none" && resolve("display") != "none") {
            std::map<std::string, std::string> merged;
            const char* keys[] = { "font-family", "font-size", "font-weight", "font-style",
                                   "text-anchor", "text-decoration", "letter-spacing",
                                   "fill", "fill-opacity", "color", "xml:space" };
            for (const char* k : keys)
                if (svgExtractAttr(body, k, v)) merged[k] = v;
            float chain[6]; memcpy(chain, &xfStack[xfStack.size() - 6], 24);   // (#3290) 栈顶
            std::string ownT;
            if (svgExtractAttr(body, "transform", ownT)) { float M[6]; nsvg__parseTransform(M, ownT.c_str()); nsvg__xformMultiply(chain, M); }
            float op = opAcc.back() * ownOpacity(body);
            PenState pen;
            if (svgExtractAttr(body, "x", v)) svgFirstNum(v, pen.x);
            if (svgExtractAttr(body, "y", v)) svgFirstNum(v, pen.y);
            penDocShape = (int)shapeCount;
            curTextRaw = text.substr(lt, endPos - lt);
            curTextId = idv;
            walkText(closeAt != std::string::npos ? text.substr(gt + 1, closeAt - (gt + 1)) : std::string(),
                     chain, merged, op, pen);
            pos = endPos; continue;
        }

        if (nm == "image" && disp != "none" && resolve("display") != "none") {
            SvgImageItem im;
            im.srcXml = text.substr(lt, endPos - lt);
            im.docShapeIdx = (int)shapeCount;
            std::string hrefv;
            svgExtractAttr(body, "xlink:href", hrefv);
            if (hrefv.empty()) svgExtractAttr(body, "href", hrefv);
            im.href = hrefv;
            float ux = 0.f, uy = 0.f, uw = -1.f, uh = -1.f;
            if (svgExtractAttr(body, "x", v)) svgFirstNum(v, ux);
            if (svgExtractAttr(body, "y", v)) svgFirstNum(v, uy);
            if (svgExtractAttr(body, "width", v)) svgFirstNum(v, uw);
            if (svgExtractAttr(body, "height", v)) svgFirstNum(v, uh);
            std::vector<uint8_t> bytes;
            bool dec = false;
            if (hrefv.compare(0, 5, "data:") == 0) {
                size_t comma = hrefv.find(',');
                if (comma != std::string::npos) {
                    std::string meta = hrefv.substr(0, comma), data = hrefv.substr(comma + 1);
                    if (meta.find("base64") != std::string::npos) dec = svgB64Decode(data, bytes);
                    else { std::string u = svgPctDec(data); bytes.assign(u.begin(), u.end()); dec = !bytes.empty(); }
                }
            } else if (!hrefv.empty()) {
                std::string path = svgPctDec(hrefv);
                if (!baseDir.empty() && path.find("://") == std::string::npos && path[0] != '/')
                    path = baseDir + "/" + path;
                bytes = readFileBytes(path);
                dec = !bytes.empty();
            }
            PixelData pd = dec ? decodeMemory(bytes.data(), bytes.size(), 0) : PixelData{};
            if (pd.pixels && pd.w > 0 && pd.h > 0) {
                if (uw <= 0) uw = (float)pd.w;
                if (uh <= 0) uh = (float)pd.h;
                float chain[6]; memcpy(chain, &xfStack[xfStack.size() - 6], 24);   // (#3290) 栈顶
                std::string ownT;
                if (svgExtractAttr(body, "transform", ownT)) { float M[6]; nsvg__parseTransform(M, ownT.c_str()); nsvg__xformMultiply(chain, M); }
                float F[6]; memcpy(F, viewT, 24); nsvg__xformMultiply(F, chain);
                // 四角变换取包围盒(旋转近似)
                float minX = 1e30f, maxX = -1e30f, minY = 1e30f, maxY = -1e30f;
                float cx[2] = { ux, ux + uw }, cy[2] = { uy, uy + uh };
                for (int i = 0; i < 2; i++) for (int j = 0; j < 2; j++) {
                    float px, py; nsvg__xformPoint(&px, &py, cx[i], cy[j], F);
                    minX = nsvg__minf(minX, px); maxX = nsvg__maxf(maxX, px);
                    minY = nsvg__minf(minY, py); maxY = nsvg__maxf(maxY, py);
                }
                float W = maxX - minX, H = maxY - minY;
                std::string par; svgExtractAttr(body, "preserveAspectRatio", par);
                float dw = W, dh = H, dx = minX, dy = minY;
                if (!par.empty() && par != "none") {
                    float s = par.find("slice") != std::string::npos
                        ? nsvg__maxf(W / (float)pd.w, H / (float)pd.h)
                        : nsvg__minf(W / (float)pd.w, H / (float)pd.h);
                    dw = (float)pd.w * s; dh = (float)pd.h * s;
                    dx = minX + (W - dw) * 0.5f; dy = minY + (H - dh) * 0.5f;   // xMidYMid
                }
                if (dw >= 1 && dh >= 1 && dw <= 4096 && dh <= 4096) {
                    svgResampleRGBA(pd.pixels->data(), pd.w, pd.h, im.rgba, (int)(dw + 0.5f), (int)(dh + 0.5f));
                    im.pw = (int)(dw + 0.5f); im.ph = (int)(dh + 0.5f);
                    im.x = dx; im.y = dy; im.w = dw; im.h = dh;
                    im.opacity = opAcc.back() * ownOpacity(body);
                    out.imageItems.push_back(std::move(im));
                }
            }
            pos = endPos; continue;
        }

        if (svgIsShapeTag(nm)) { shapeCount++; pos = endPos; continue; }   // (#3363) 含隐藏(prescan口径一致)

        // 其余容器(g/svg/a/use…): 入栈(闭合出栈), transform/opacity 累积
        if (!selfClose) {
            float child[6]; memcpy(child, &xfStack[xfStack.size() - 6], 24);
            std::string ts;
            if (svgExtractAttr(body, "transform", ts)) { float M[6]; nsvg__parseTransform(M, ts.c_str()); nsvg__xformMultiply(child, M); }
            std::map<std::string, std::string> frame;
            const char* keys[] = { "font-family", "font-size", "font-weight", "font-style",
                                   "text-anchor", "text-decoration", "letter-spacing",
                                   "fill", "fill-opacity", "color", "display" };
            for (const char* k : keys)
                if (svgExtractAttr(body, k, v)) frame[k] = v;
            inh.push_back(std::move(frame));
            opAcc.push_back(opAcc.back() * ownOpacity(body));
            xfStack.insert(xfStack.end(), child, child + 6);
        }
        pos = selfClose ? endPos : gt + 1;     // 容器走进子内容(闭合标签出栈配平)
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
    bool forceSibling = false;      // (#3041) use 展开组非首条: 首曲线也标 sibling(组耦合)
    int clipRefIdx = -1;            // (#3041) 引用 clipPath 展开实例序
};

// (#3042 S3) SMIL 时间/轨道解析迁移至 svg_anim.h(svganim::parseSmilTrack,
// 显示求值/编辑/导出共用同一解析口径); 本节预扫描仍负责 animRaw 收集。
} // namespace

// (#3041) 渲染模型重写 + 内存解析: use 解引用展开/非渲染容器剥离后的文本喂 nanosvg
// (rewText==srcText 时沿原图零代价; 重写解析失败保守保留原图)
static NSVGimage* nsvgParseSvgRewritten(const std::string& path, std::string& srcText,
                                        std::string& rewText, bool& rewritten) {
    NSVGimage* image = nsvgParseSvgSource(path, &srcText);
    if (!image) return nullptr;
    rewText = svgRewriteRender(srcText);
    rewritten = (rewText != srcText);
    if (rewritten) {
        std::vector<char> buf(rewText.size() + 1);
        memcpy(buf.data(), rewText.c_str(), rewText.size() + 1);
        NSVGimage* rew = nsvgParse(buf.data(), "px", 96.0f);
        if (rew) { nsvgDelete(image); image = rew; }
        else rewritten = false;
    }
    return image;
}

// (#3085 F11) 光栅底图剥离**受几何动画影响**的 shape(SMIL): animateTransform/
// animateMotion 一律属几何动画; animate/set 仅 attributeName ∈ {d,x,y,width,height,
// cx,cy,r,rx,ry,points,transform} 才算 — href 目标或最近非动画祖先元素加
// display="none" 使 nanosvg 光栅不画(曲线几何/T token 仍吃原文, 叠加层与编辑不丢
// 内容)。只带动画渐变/颜色(stop-color/fill-opacity)的 shape 保留在底图: 同几何位置
// 双画几乎无视觉差, 缩略图/快预览内容完整。语义与 .fcc compositeFcp
// (includeVecPix=false)一致 = 底图静态内容 / 叠加层动画内容, 根除"位移后原位置留
// 旧像素"残影(风主#15482)。CSS @keyframes 不在剥离范围(罕见, 由叠加层求值)。
static std::string svgStripAnimatedShapes(const std::string& text) {
    if (text.find("<animate") == std::string::npos &&
        text.find("<set") == std::string::npos) return text;   // 无 SMIL = 零代价
    static const char* const kGeoAttrs[] = {
        "d", "x", "y", "width", "height", "cx", "cy", "r", "rx", "ry",
        "points", "transform" };
    struct StackItem { std::string name; size_t gt; std::string id; };
    std::vector<StackItem> stack;
    std::vector<std::pair<size_t, std::string>> opens;   // (开标签 '>' 位置, id)
    std::set<std::string> hideIds;
    std::set<size_t> at;                                 // 待插入位置的开标签 '>'
    auto isAnimTag = [](const std::string& n) {
        return n == "animate" || n == "set" || n == "animateTransform" ||
               n == "animateMotion";
    };
    size_t pos = 0;
    while (pos < text.size()) {
        size_t lt = text.find('<', pos);
        if (lt == std::string::npos) break;
        if (text.compare(lt, 4, "<!--") == 0) {
            size_t e = text.find("-->", lt);
            pos = (e == std::string::npos) ? text.size() : e + 3;
            continue;
        }
        if (text[lt + 1] == '?' || text[lt + 1] == '!') {
            size_t e = text.find('>', lt);
            pos = (e == std::string::npos) ? text.size() : e + 1;
            continue;
        }
        size_t gt = text.find('>', lt);
        if (gt == std::string::npos) break;
        if (text[lt + 1] == '/') {
            if (!stack.empty()) stack.pop_back();
            pos = gt + 1;
            continue;
        }
        size_t ns = lt + 1, ne = ns;
        while (ne < gt && !isspace((unsigned char)text[ne]) && text[ne] != '/') ne++;
        const std::string name = text.substr(ns, ne - ns);
        const std::string body = text.substr(ns, gt - ns);
        std::string id;
        {
            size_t p = body.find("id=\"");
            if (p != std::string::npos) {
                size_t e2 = body.find('"', p + 4);
                if (e2 != std::string::npos) id = body.substr(p + 4, e2 - p - 4);
            }
        }
        if (isAnimTag(name)) {
            bool geo = (name == "animateTransform" || name == "animateMotion");
            if (!geo) {
                std::string attr;
                size_t ap = body.find("attributeName=\"");
                if (ap != std::string::npos) {
                    size_t e2 = body.find('"', ap + 15);
                    if (e2 != std::string::npos) attr = body.substr(ap + 15, e2 - ap - 15);
                }
                for (const char* g : kGeoAttrs)
                    if (attr == g) { geo = true; break; }
            }
            if (geo) {
                size_t hp = body.find("href=\"#");
                if (hp != std::string::npos) {
                    size_t e2 = body.find('"', hp + 7);
                    if (e2 != std::string::npos) hideIds.insert(body.substr(hp + 7, e2 - hp - 7));
                } else {
                    for (size_t i = stack.size(); i-- > 0;) {   // 最近非动画祖先
                        if (isAnimTag(stack[i].name)) continue;
                        at.insert(stack[i].gt);
                        break;
                    }
                }
            }
        } else {
            opens.push_back({gt, id});
        }
        const bool selfClose = !body.empty() && body.back() == '/';
        if (!selfClose) stack.push_back({name, gt, id});   // 动画元素也入栈保持配对
        pos = gt + 1;
    }
    for (const auto& o : opens)
        if (!o.second.empty() && hideIds.count(o.second)) at.insert(o.first);
    if (at.empty()) return text;
    std::string out = text;
    for (size_t p : at) {   // 升序逐个插入(累加已插入偏移)
        const size_t g = p + (out.size() - text.size());
        const size_t tagStart = out.rfind('<', g);
        if (tagStart == std::string::npos || out.compare(tagStart, 4, "<!--") == 0) continue;
        if (out.substr(tagStart, g - tagStart).find("display=") != std::string::npos) continue;
        out.insert(g, " display=\"none\"");
    }
    return out;
}

PixelData decodeSVG(const std::string& path, bool stripAnimated) {
    PixelData result;
    std::string srcText, rewText;   // (#3037) 源文本(旁路载体); (#3041) 重写渲染文本(喂 nanosvg/预扫描)
    bool rewritten = false;
    NSVGimage* image = nsvgParseSvgRewritten(path, srcText, rewText, rewritten);
    if (!image) {
        LOGW("[解码] SVG 解析失败: %s\n", path.c_str());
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
    // (#3085 F11) 主画面底图=剥离动画 shape 后的光栅(动画内容唯一由矢量叠加层求值
    // 渲染, 与 .fcc compositeFcp(includeVecPix=false)同口径 → 无残影/双画);
    // 无动画或剥离解析失败则用原图(零代价/保守回退)。曲线几何与 T token 仍取原文。
    NSVGimage* rastImg = image;
    NSVGimage* stripImg = nullptr;
    if (stripAnimated) {
        const std::string stripped = svgStripAnimatedShapes(rewText);
        if (stripped != rewText) {
            size_t n = 0, q = 0;
            while ((q = stripped.find(" display=\"none\"", q)) != std::string::npos) { n++; q += 1; }
            LOGD("[解码] (#3085) SVG底图剥离动画shape=%zu处: %s\n", n, path.c_str());
            std::vector<char> buf(stripped.size() + 1);
            memcpy(buf.data(), stripped.c_str(), stripped.size() + 1);
            stripImg = nsvgParse(buf.data(), "px", 96.0f);
            if (stripImg) rastImg = stripImg;
        }
    }
    nsvgRasterize(rast, rastImg, 0, 0, 1.0f, pixels->data(), w, h, w * 4);
    if (stripImg) nsvgDelete(stripImg);

    // (#15263风主令) 看图模式 SVG=矢量渲染(无极放大): 同一次解析顺带导出矢量几何并
    // 登记虚拟FCP图层集(单一矢量曲线层)，看图侧据此走与 .fcc 矢量层完全相同的
    // GPU 叠加链(按显示比例重光栅化)。像素档保留: 缩略图/回退/合成底图仍需要。
    SvgVectorDoc vdoc;
    {   // (#3041) 先扫描(clipDefs/text/image), 提取阶段据 clipDefs 展开引用曲线。
        // 看图侧: image 入像素图层(svgCacheViewerLayers); text 无 FCP 文本通道=
        // 显示降级(svg-todo §5); clip 曲线映射蒙版语义看图不裁剪(同编辑侧降级记 todo)
        float viewT[6];
        svgViewXform(rewText, image->width, image->height, viewT);
        std::string baseDir;
        fs::path pp(path);
        if (pp.has_parent_path()) baseDir = pp.parent_path().string();
        svgScanTextImages(rewText, baseDir, viewT, vdoc);
    }
    SvgGroupRanges grpRanges;
    bool srcHasJs = js::available() &&
                    srcText.find("<script") != std::string::npos;
    svgExtractVectors(image, vdoc, rewText, &grpRanges, srcHasJs);
    svgScanJsPayload(srcText, vdoc, grpRanges);   // (#3363) 内嵌JS脚本+DOM快照(原文口径; 供J token)
    svgCacheViewerLayers(path, vdoc);

    nsvgDeleteRasterizer(rast);
    nsvgDelete(image);

    result.pixels = pixels;
    result.w = w;
    result.h = h;
    LOGI("[解码] SVG: %dx%d text=%zu img=%zu\n", w, h, vdoc.textItems.size(), vdoc.imageItems.size());
    return result;
}

// ============================================================================
// SVG 矢量几何导出（#3003风主令 msg#15259）
// nanosvg 几何（三次贝塞尔 + fill/stroke paint）→ 可编辑矢量曲线集：编辑模式据此
// 建矢量图层（锚点/样式），而不是编辑 nsvgRasterize 后的像素。坐标系与 decodeSVG
// 一致（SVG px @96dpi，path->pts 解析时已套用 transform）。
// ============================================================================
// (#3406) nanosvg color 打包: byte0=r,1=g,2=b,3=a(该 paint 自身 opacity);
// shape opacity 另乘。全局导出(JS动态层GPU化renderer.cpp同源复用)。
void svgUnpackColor(unsigned int c, float shapeOpacity, uint8_t out[4]) {
    out[0] = (uint8_t)(c & 0xff);
    out[1] = (uint8_t)((c >> 8) & 0xff);
    out[2] = (uint8_t)((c >> 16) & 0xff);
    float a = (float)((c >> 24) & 0xff) / 255.0f * shapeOpacity;
    out[3] = (uint8_t)(a * 255.0f + 0.5f);
}

// (#3406) NSVGpath 贝塞尔→固定密度折线(xy对): dyn层GPU化anchors同源口径。
// 全局导出(原为内部#3042等弧长重采样辅助, JS动态层#3406复用)。
void svgFlattenFixedSegs(NSVGpath* pa, int kPerSeg, std::vector<float>& flat) {
    flat.clear();
    int nseg = (pa->npts - 1) / 3;
    if (nseg < 1 || kPerSeg < 1) return;
    float px = pa->pts[0], py = pa->pts[1];
    flat.push_back(px); flat.push_back(py);   // 子路径起点
    for (int i = 0; i < nseg; i++) {
        const float* q = pa->pts + 2 + i * 6;
        float c1x = q[0], c1y = q[1], c2x = q[2], c2y = q[3], ex = q[4], ey = q[5];
        for (int s = 1; s <= kPerSeg; s++) {
            float u = (float)s / (float)kPerSeg, v = 1.f - u;
            float b0 = v * v * v, b1 = 3.f * v * v * u,
                  b2 = 3.f * v * u * u, b3 = u * u * u;
            flat.push_back(b0 * px + b1 * c1x + b2 * c2x + b3 * ex);
            flat.push_back(b0 * py + b1 * c1y + b2 * c2y + b3 * ey);
        }
        px = ex; py = ey;
    }
}

namespace {
constexpr double kSvgFlatTolPx = 0.25;    // 细分容差: 控制点到弦的垂距(px)
constexpr int    kSvgFlatDepth = 12;      // 细分递归上限
constexpr size_t kSvgMaxPts    = 8192;    // 单曲线锚点预算(防病态超长路径)
constexpr double kSvgCornerCos = 0.866;   // 尖角判定阈值(两切线夹角>30°)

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

// (#3041) clipPath 引用展开: mini-svg 解析(沿用主文档 root svg 视口属性 → 与曲线档
// 同坐标口径), 引用元素累积坐标链(user space)外包 clipPath 自身 transform。
// clipPathUnits=objectBoundingBox: 以引用 shape 画布包围盒为基准(近似: NSVG bounds
// 已含全部变换, 与规范"元素自身用户空间 bbox"在带 transform 时略偏, svg-todo §5)。
static void svgClipGeom(const SvgClipDefLite& cd, const float chain[6],
                        const float shapeBounds[4], int iw, int ih,
                        const std::string& srcText, std::vector<SvgVecCurve>& curves) {
    std::string mini;
    if (cd.units == "objectBoundingBox") {
        mini = "<svg width=\"" + std::to_string(iw) + "\" height=\"" + std::to_string(ih) +
               "\" viewBox=\"0 0 " + std::to_string(iw) + " " + std::to_string(ih) + "\">";
        char tb[128];
        snprintf(tb, sizeof tb, "<g transform=\"translate(%g,%g) scale(%g,%g)\">",
                 shapeBounds[0], shapeBounds[1],
                 shapeBounds[2] - shapeBounds[0], shapeBounds[3] - shapeBounds[1]);
        mini += tb;
    } else {
        std::string rootAttrs;
        size_t lt = srcText.find("<svg");
        if (lt != std::string::npos) {
            size_t gt = svgTagEnd(srcText, lt);
            if (gt != std::string::npos) rootAttrs = srcText.substr(lt + 4, gt - lt - 4);
        }
        mini = "<svg" + rootAttrs + "><g transform=\"" + svgMatrixStr(chain) + "\">";
    }
    if (!cd.xform.empty()) mini += "<g transform=\"" + cd.xform + "\">";
    mini += cd.inner;
    if (!cd.xform.empty()) mini += "</g>";
    mini += "</g></svg>";
    std::vector<char> buf(mini.size() + 1);
    memcpy(buf.data(), mini.c_str(), mini.size() + 1);
    NSVGimage* img = nsvgParse(buf.data(), "px", 96.0f);
    if (!img) return;
    for (NSVGshape* s = img->shapes; s != NULL; s = s->next) {
        if (!(s->flags & NSVG_FLAGS_VISIBLE)) continue;
        for (NSVGpath* p = s->paths; p != NULL; p = p->next) {
            int nseg = (p->npts - 1) / 3;              // nanosvg: pts=点数(1+3N), 段步长6浮点
            if (nseg < 1) continue;
            std::vector<SvgVecPt> pts;
            pts.push_back({p->pts[0], p->pts[1]});
            float px = p->pts[0], py = p->pts[1];
            for (int i = 0; i < nseg; i++) {
                const float* q = p->pts + 2 + i * 6;   // c1,c2,end(与 svgExtractVectors 同布局)
                float ex = q[4], ey = q[5];
                if (q[0] == px && q[1] == py && q[2] == ex && q[3] == ey)
                    pts.push_back({ex, ey});           // 直线段
                else
                    svgFlattenBezier(px, py, q[0], q[1], q[2], q[3], ex, ey, kSvgFlatDepth, pts);
                px = ex; py = ey;
            }
            if (pts.size() < 3) continue;
            SvgVecCurve c{};
            c.pts = std::move(pts);
            c.closed = p->closed != 0;
            c.hasFill = true;                                   // 蒙版覆盖范围=填充语义
            c.fillCol0[0] = c.fillCol0[1] = c.fillCol0[2] = c.fillCol0[3] = 255;
            memcpy(c.fillCol1, c.fillCol0, 4);
            curves.push_back(std::move(c));
        }
    }
    nsvgDelete(img);
}

// (#3158) NSVGpath → 展平锚点表 — svgExtractVectors 与几何动画物化共用同一
// 管线(段表直线/尖角判定 + 贝塞尔细分 + 闭合角重复锚点), 保证 d 动画关键帧
// 锚点结构与基础锚点逐位一致(帧间可 lerp)。
static bool svgPathAnchorPts(NSVGpath* pa, std::vector<SvgVecPt>& pts) {
    pts.clear();
    // nanosvg: pts 点数 = 1 + N*3 (N=三次贝塞尔段数，每段 c1/c2/end 三点)，
    // 浮点步长 6；旧式 (npts-2)/6 只处理了约一半段 → 几何大面积丢失。
    int nseg = (pa->npts - 1) / 3;
    if (nseg < 1) return false;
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
    if (segs.empty()) return false;
    pts.reserve(segs.size() * 2 + 2);
    pts.push_back({segs[0].p[0], segs[0].p[1]});
    // (#15264) 统一走 Catmull-Rom: 尖角处重复锚点即精确尖角，共线锚点即精确直边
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
    return !pts.empty();
}

// (#3158根修) 固定参数采样: 每三次贝塞尔段按等u间隔采 kPerSeg 点(u=1/k..1, 含段
// 终点), 无角点重复/无弧长自适应/无退化段跳过 → 点数仅由命令结构决定(段数×kPerSeg+1)。
// SMIL d-morphing 要求关键帧命令结构相同→段数相同→各帧点数恒同→evalTrackGeo
// 逐点lerp恒成立; 贝塞尔对控制点线性, 等u采样与lerp可交换→逐点lerp=原始控制点
// 逐坐标插值后再采样=精确还原SMIL语义。段终点(喙囊尖端/腿端点等特征点)落在采样
// 网格边界→坐标全帧精确保持, 不再随各帧弧长分布重排漂移(旧弧长重采样根因)。
static constexpr int kSvgGeoFlatPerSeg = 10;   // 每三次段采样数(密度与自适应展平相当)
// (#3406) svgFlattenFixedSegs已上移为全局导出(此namespace{内定义删除)

// (#3158) 元素开标签属性替换/追加(引号感知; 找 key="v"→替换值, 无→标签尾插入)
static std::string svgSetAttr(const std::string& elem, const char* key, const std::string& val) {
    const size_t kl = strlen(key);
    size_t p = 0;
    while ((p = elem.find(key, p)) != std::string::npos) {
        if (p > 0 && elem[p-1] != ' ' && elem[p-1] != '\t' &&
            elem[p-1] != '\n' && elem[p-1] != '\r') { p += kl; continue; }
        size_t q = p + kl;
        while (q < elem.size() && (elem[q] == ' ' || elem[q] == '\t')) q++;
        if (q < elem.size() && elem[q] == '=') {
            q++;
            if (q < elem.size() && (elem[q] == '"' || elem[q] == '\'')) {
                char quote = elem[q];
                size_t e = elem.find(quote, q + 1);
                if (e == std::string::npos) break;
                return elem.substr(0, q + 1) + val + elem.substr(e);
            }
        }
        p += kl;
    }
    // 无该属性: 在开标签尾 '>'(或自闭合 '/>') 前插入
    size_t gt = elem.find('>');
    if (gt == std::string::npos) return elem;
    size_t ins = gt;
    if (ins > 0 && elem[ins - 1] == '/') ins--;
    return elem.substr(0, ins) + " " + key + "=\"" + val + "\"" + elem.substr(ins);
}
// (#3158) 几何属性动画轨道物化: 每关键帧把宿主元素原文的目标属性替换为帧值,
// 经微型 SVG(根 svg 属性 + g=宿主累积变换 X, 宿主 transform 置恒等/opacity=1)
// → nsvgParse → 展平锚点(画布 px, 与基础锚点同域同管线) → 子路径表集合;
// 首帧表与目标曲线基础锚点按点数+均方差标定子路径映射。物化失败(解析失败/
// 无 path/标定失败) → geoKeys 空 = 轨道退化为无几何动画(保基础值)。
// (#3196) peers=同宿主其余几何标量轨道(cx/cy/r/x/y/width/height/rx/ry/x1…y2),
// 每关键帧同步注入其求值(t=begin+u*dur) → 物化帧=SMIL 多轨组合位置(单轨注入
// 时无静态值的属性缺省 0, 会把脚掌等双轨驱动元素甩到画布边缘)。
static void svgMaterializeGeoTrack(svganim::Track& tr, const std::string& srcText,
                                    const std::string& hostRaw, const float hostXf[6],
                                    const std::vector<SvgVecCurve>& curves,
                                    const std::vector<const svganim::Track*>& peers) {
    tr.geoKeys.clear();
    tr.geoSubOf.clear();
    if (tr.attribute.empty() || tr.keys.empty() || hostRaw.empty()) return;
    if (tr.targetCurves.empty()) return;
    // 根 svg 开标签(属性原文; viewBox/宽高与主解析输入一致 → 缩放矩阵 S 一致,
    // 微型解析输出与基础锚点同画布 px 域)
    std::string rootAttrs;
    {
        size_t lt = srcText.find("<svg");
        if (lt != std::string::npos) {
            size_t gt = svgTagEnd(srcText, lt);
            if (gt != std::string::npos) rootAttrs = srcText.substr(lt + 4, gt - lt - 4);
        }
    }
    if (rootAttrs.empty()) return;
    const char* geoAttrs[] = { "d", "x", "y", "width", "height", "rx", "ry",
                               "cx", "cy", "r", "x1", "x2", "y1", "y2", "points" };
    bool isGeo = false;
    for (const char* ga : geoAttrs)
        if (tr.attribute == ga) { isGeo = true; break; }
    if (!isGeo) return;
    // 逐关键帧解析(单帧值→元素属性; 帧值含空格逗号合法)。双表:
    // calib表=自适应展平(svgPathAnchorPts 与基础锚点同管线, 点数一致→标定用);
    // 存储表=固定参数采样(#3158根修): SMIL d-morphing 要求命令结构相同→段数相同→
    // 每段固定 kSvgGeoFlatPerSeg 采样→各帧点数恒同→evalTrackGeo 逐点lerp恒成立
    // (=原始控制点逐坐标插值, 精确还原SMIL语义); 特征点(段终点)落采样网格边界
    // →坐标全帧精确保持。旧弧长重采样按各帧自身弧长分布取点→同一特征点各帧弧长
    // 分数不同→索引漂移→lerp变形(喙囊尖端变形/腿端点脱离脚蹼根因), 已移除。
    std::vector<std::vector<std::vector<float>>> calibFrames;
    for (const auto& k : tr.keys) {
        std::string raw = svgSetAttr(hostRaw, tr.attribute.c_str(), k.value);
        // (#3196) 同宿主同伴几何轨道同步注入: SMIL 多几何属性动画(cx/cy/r/…)
        // 各轨独立求值后组合(浏览器语义; s2.svg 脚掌 ellipse 无静态 cx/cy, 双
        // animate 驱动)。物化帧只注入自身属性时其余属性取宿主静态值, 无静态值
        // = SVG 几何缺省 0 → cx 轨物化帧 y=0(顶部中央幽灵椭圆)。此处把同宿主
        // 其余几何标量轨道在该关键帧时刻(t=begin+u*dur 首周期)的求值注入, 帧
        // = 组合语义; 渲染端"首生效轨"的帧已含同伴值, 完整还原 SMIL 组合位置。
        for (const svganim::Track* peer : peers) {
            if (!peer || peer->attribute.empty() || peer->attribute == tr.attribute) continue;
            svganim::Value v;
            double tI = (double)tr.begin + (double)k.t * (double)tr.dur;
            // (#3278) 帧末 k.t=1 → tI=dur 恰落周期边界, trackTiming 回绕取下周期
            // 首帧值; 物化帧应为周期内 u→1⁻ 极限(末帧值) — 否则 peer 末帧取首帧
            // 值(速度线 x2 恒首值 1420 → 线长 120 拉伸 1620 = 底部白线过长根因)。
            // ε 内缩与渲染 lerp(u∈[0,1)) 口径一致(discrete 同取倒数帧)。
            if (k.t >= 1.0 && tr.dur > 0.f) tI -= (double)tr.dur * 1e-9;
            if (svganim::evalTrack(*peer, tI, v) && v.kind == svganim::Value::Num) {
                char nb[48];
                snprintf(nb, sizeof(nb), "%.6g", (double)v.num);
                raw = svgSetAttr(raw, peer->attribute.c_str(), nb);
            }
        }
        raw = svgSetAttr(raw, "transform", "matrix(1,0,0,1,0,0)");   // X 已含宿主自身 transform
        raw = svgSetAttr(raw, "opacity", "1");                        // 保证 shape 可见
        std::string mini = "<svg" + rootAttrs + "><g transform=\"" +
                           svgMatrixStr(hostXf) + "\">" + raw + "</g></svg>";
        std::vector<char> buf(mini.size() + 1);
        memcpy(buf.data(), mini.c_str(), mini.size() + 1);
        NSVGimage* img = nsvgParse(buf.data(), "px", 96.0f);
        std::vector<std::vector<float>> frame, calib;   // 子路径 → flat xy(画布 px)
        if (img) {
            for (NSVGshape* s = img->shapes; s != NULL; s = s->next) {
                if (!(s->flags & NSVG_FLAGS_VISIBLE)) continue;
                for (NSVGpath* p2 = s->paths; p2 != NULL; p2 = p2->next) {
                    std::vector<SvgVecPt> pts;
                    if (!svgPathAnchorPts(p2, pts)) continue;   // 双表同跳(子路径表平行)
                    std::vector<float> flat;
                    flat.reserve(pts.size() * 2);
                    for (const auto& q2 : pts) { flat.push_back(q2.x); flat.push_back(q2.y); }
                    calib.push_back(std::move(flat));
                    std::vector<float> fx;
                    svgFlattenFixedSegs(p2, kSvgGeoFlatPerSeg, fx);
                    frame.push_back(std::move(fx));
                }
                break;   // fill/stroke 拆分的双 shape 共享 path, 取首个即可
            }
            nsvgDelete(img);
        }
        calibFrames.push_back(std::move(calib));
        tr.geoKeys.push_back(std::move(frame));
    }
    if (tr.geoKeys.empty()) return;
    // 目标曲线 ↔ 子路径标定: 首帧calib表与曲线基础锚点点数一致 + 均方差最小。
    // fill/stroke 拆分对锚点同表 → 两曲线标定到同一子路径(几何同步替换)。
    const auto& base = calibFrames[0];
    for (size_t t = 0; t < tr.targetCurves.size(); t++) {
        int ci = tr.targetCurves[t];
        int best = -1;
        if (ci >= 0 && ci < (int)curves.size()) {
            const auto& pts = curves[ci].pts;
            const size_t n = pts.size();
            float bestErr = 0.f;
            for (size_t j = 0; j < base.size(); j++) {
                if (base[j].size() != n * 2) continue;
                double acc = 0;
                for (size_t q = 0; q < n; q++) {
                    double dx = base[j][q*2] - pts[q].x, dy = base[j][q*2+1] - pts[q].y;
                    acc += dx * dx + dy * dy;
                }
                float err = (float)(acc / std::max<size_t>(n, 1));
                if (best < 0 || err < bestErr) { best = (int)j; bestErr = err; }
            }
        }
        tr.geoSubOf.push_back(best);
    }
}

// 从已解析的 NSVGimage 提取可编辑矢量曲线（锚点 px + fill/stroke 样式）；不改几何。
// (#3037 #15372) srcText: SVG 源文本 — 预扫描形状元素原文与 shapes 配对(id优先/
// 顺序兜底), 填充 SVG 原生语义旁路字段(多stop渐变/焦点/spread/fillRule/cap/join/
// miter/paintOrder/dash/元素原文), 供 fcc 持久化与导出无损还原。
static void svgExtractVectors(NSVGimage* image, SvgVectorDoc& out, const std::string& srcText,
                              SvgGroupRanges* groupRanges, bool srcHasJs) {
    out.width = out.height = 0;
    out.curves.clear();
    out.clipRefs.clear();     // (#3041) clipPath 引用展开实例(clipDefs 由扫描器先行收集)
    std::map<std::string, int> clipInst;   // (#3041) clipId+坐标链[+oBB bounds] → 共享蒙版实例序
    if (!image) return;
    // (#3363根修) srcHasJs 由调用点按**文档级原文**(srcText)判定传入 — 本函数
    // 收到的是渲染重写文本(rewText), script 已被剥离, 本地 find("<script") 恒空。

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
    svgPreScanShapes(srcText, srcElems, &animRaw, groupRanges);
    // (#3182④) filter defs 辉光扫描(feGaussianBlur stdDeviation; shape filter引用解析)
    std::map<std::string, float> filterBlurs;
    svgScanFilterBlurs(srcText, filterBlurs);
    // (#3182①) filter defs 毛绒扫描(feTurbulence+feDisplacementMap)
    std::map<std::string, std::tuple<float, float, int, int>> filterFurs;
    // (#3358) feTurbulence 内嵌 baseFrequency 动画轨(水面涟漪), 随扫描提取
    std::vector<svganim::Track> furAnimTracks;
    svgScanFilterFur(srcText, filterFurs, &furAnimTracks);
    // (#3199) filter defs feDropShadow 组投影扫描(组级 filter 引用解析)
    std::map<std::string, SvgDropShadowParams> filterShadows;
    svgScanFilterShadow(srcText, filterShadows);
    std::vector<NSVGshape*> visShapes;
    for (NSVGshape* s = image->shapes; s != NULL; s = s->next) {
        // (#3363) display:none 形状亦入列(JS 文档隐藏元素产曲线, srcHasJs 门控
        // 见提取循环) — 与 srcElems(prescan 恒收集)/提取循环三方口径一致, 防
        // pass2 文档序配对错位。可见性语义由渲染侧 dispNone 标记承接(e 快照
        // display 属性级联推导), 不再由配对域过滤表达。
        visShapes.push_back(s);
    }
    // (#3041) 配对携带扩展信息(use 组耦合/clip 引用/文档序); firstShapeIdx=最早配对序
    struct SvgShapePair {
        std::string raw, useRaw;
        bool useFirst = false;
        std::string clipId;
        float clipChain[6] = {1, 0, 0, 1, 0, 0};
        std::string groups;      // (#3042) 祖先容器 id 链(动画组级目标)
        std::string frameChain;  // (#3430) 祖先帧槽位链(含匿名容器; 同组判定)
        int docShapeIdx = -1;    // (#3042) 预扫描文档序(CSS "@shapeN" 目标)
        std::string shadowFilter;  // (#3199) 最近带 filter 祖先引用 id(组投影)
        int shadowFrame = -1;      // (#3199) 该祖先帧槽位(组实例 id)
    };
    std::vector<SvgShapePair> pairForShape(visShapes.size());
    std::vector<char> used(srcElems.size(), 0);
    out.firstShapeIdx = -1;
    auto takePair = [&](size_t i, size_t j) {
        pairForShape[i].raw = srcElems[j].raw;
        pairForShape[i].useRaw = srcElems[j].useRaw;
        pairForShape[i].useFirst = srcElems[j].useFirst;
        pairForShape[i].clipId = srcElems[j].clipId;
        memcpy(pairForShape[i].clipChain, srcElems[j].clipChain, 24);
        pairForShape[i].groups = srcElems[j].groups;
        pairForShape[i].frameChain = srcElems[j].frameChain;   // (#3430)
        pairForShape[i].docShapeIdx = srcElems[j].docShapeIdx;
        pairForShape[i].shadowFilter = srcElems[j].shadowFilter;   // (#3199)
        pairForShape[i].shadowFrame = srcElems[j].shadowFrame;
        used[j] = 1;
        if (out.firstShapeIdx < 0 || srcElems[j].docShapeIdx < out.firstShapeIdx)
            out.firstShapeIdx = srcElems[j].docShapeIdx;
    };
    for (size_t i = 0; i < visShapes.size(); i++) {           // pass1: id 精确配对
        const char* sid = visShapes[i]->id;
        if (!sid[0]) continue;
        for (size_t j = 0; j < srcElems.size(); j++) {
            if (!used[j] && srcElems[j].id == sid) { takePair(i, j); break; }
        }
    }
    size_t scanCursor = 0;                                    // pass2: 文档序兜底
    for (size_t i = 0; i < visShapes.size(); i++) {
        if (!pairForShape[i].raw.empty()) continue;
        while (scanCursor < srcElems.size() && used[scanCursor]) scanCursor++;
        if (scanCursor < srcElems.size()) { takePair(i, scanCursor); scanCursor++; }
    }

    // (#3037 #15385) SMIL 动画结构化提取: shape 内嵌动画随该元素原文(srcXml)
    // 保真, 独立元素经 href/父 id 关联目标; 原文入 rawXml(导出还原权威来源)。
    // (#3042 S3) shape 内嵌动画轨道补提取(预扫描跳过 shape 子级, 此处按元素
    // 原文扫描入表, parentId=自身 id/无 id 由包含判定解析) + CSS animation/
    // @keyframes 子解析器(同表统一, isCss 标记) + targetCurves 目标解析。
    out.anims.clear();
    for (const auto& a : animRaw) {
        out.anims.push_back(svganim::parseSmilTrack(a.raw, a.href, a.parentId));
    }
    for (const auto& se : srcElems) {
        svganim::extractEmbeddedTracks(se.raw, se.id, out.anims);
    }
    svganim::parseCssAnimations(srcText, out.anims);
    // (#3358) filter defs 内 feTurbulence 的内嵌动画轨(水面涟漪 baseFrequency)
    // 并入轨道集: attribute 独占(furFreq), 追加序不影响其他轨的文档序合成。
    for (auto& t : furAnimTracks) out.anims.push_back(std::move(t));

    int visIdx = -1;
    std::vector<int> curveVisIdx;   // (#3158) 曲线序 → 配对 shape 序(fill/stroke 双曲线同序)
    // (#3430) 同组sibling比较: 前一产曲线shape+帧链+opacity(同父组同样式→并集渲染)
    NSVGshape* prevSh = nullptr;
    float prevOp = 0.f;
    std::string prevFrameChain;
    // (#3363根修) JS文档隐藏元素产曲线: op=0+文档含script(JS可动态显示) →
    // 照常产曲线(paint alpha烘焙op=1, #3353 SMIL同款机制)。JS首轮强制设组
    // opacity建合成轨(sr2 cOp=-1初值) → base.op=0时ovr.op绝对驱动显隐。
    // js::available()门控: 插件缺失=纯静态降级, 维持不产(不闪现隐藏元素)。
    // srcHasJs 由调用点按文档级原文判定(rewText 已剥离 script 无法本地判)。
    for (NSVGshape* sh = image->shapes; sh != NULL; sh = sh->next) {
        // (#3363) display:none 形状: srcHasJs(JS文档) 照常产曲线 — 显隐由渲染侧
        // display 合成轨接管(e 快照 dispNone 推导 + ovr.display 驱动); 静态文档
        // 维持不产(插件缺失降级不闪现)。visIdx 照常递增(配对域=全 shape 序,
        // 与 visShapes/srcElems 三方一致)。
        const bool dispNoneShape = !(sh->flags & NSVG_FLAGS_VISIBLE);
        if (dispNoneShape && !srcHasJs) continue;
        float op = nsvg__clampf(sh->opacity, 0.0f, 1.0f);
        visIdx++;
        // (#3353) opacity=0 且内嵌 opacity 动画的形状: 烘焙 paint 原 alpha(op=1),
        // 由动画绝对驱动显现(opMult=ovr.op); 无 opacity 动画者维持 op=0 →
        // alpha=0 → hasFill/hasStroke=false → 不产曲线(静态不可见语义不变)。
        if (op <= 0.0f && visIdx >= 0 && visIdx < (int)pairForShape.size() &&
            (svgHasOpacityAnim(pairForShape[visIdx].raw) || srcHasJs))
            op = 1.0f;

        // (#3430) 同组同样式 sibling 判定: 前一产曲线 shape 同祖先帧链(含匿名容器)+
        // 同实心填充色+同描边+双方 op=1 → forceSibling(SVG组语义=并集剪影按组opacity
        // 单次渲染; 逐shape over混合致重叠区增亮暴露椭圆边界)。op<1 不标(逐shape独立
        // 合成才是正确语义); 渐变填充保守不标(几何逐shape异, svgFillStyleEq自会拒链)。
        bool groupSib = false;
        if (prevSh && op == 1.0f && prevOp == 1.0f &&
            sh->fill.type == NSVG_PAINT_COLOR && prevSh->fill.type == NSVG_PAINT_COLOR &&
            sh->fill.color == prevSh->fill.color &&
            sh->stroke.type == prevSh->stroke.type &&
            (sh->stroke.type != NSVG_PAINT_COLOR ||
             (sh->stroke.color == prevSh->stroke.color && sh->strokeWidth == prevSh->strokeWidth)) &&
            visIdx >= 0 && visIdx < (int)pairForShape.size() &&
            pairForShape[visIdx].frameChain == prevFrameChain)
            groupSib = true;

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
        bool useCoupled = false;   // (#3430) use展开耦合(动画同源扩展精确判定)
        if (visIdx >= 0 && visIdx < (int)pairForShape.size()) {
            const SvgShapePair& pr = pairForShape[visIdx];
            if (!pr.useRaw.empty()) {                   // (#3041) use 展开副本: srcXml 指向原 use 元素
                bp.srcXml = pr.useFirst ? pr.useRaw : "";
                bp.forceSibling = !pr.useFirst;         // 组内非首曲线与前序同源(导出按原文还原耦合去重)
                useCoupled = true;
            } else {
                bp.srcXml = pr.raw;
            }
            if (!pr.clipId.empty()) {                   // (#3041) clipPath 引用展开(curve-mask 链映射数据)
                for (const auto& cd : out.clipDefs) {
                    if (cd.id == pr.clipId) {
                        // 同一 clipPath + 同一引用坐标链 = 同一蒙版实例(共享, 不再每条曲线
                        // 复制一层); objectBoundingBox 几何随引用元素 bounds → 按 bounds 区分
                        std::string key = pr.clipId + "|";
                        for (int i = 0; i < 6; i++) key += std::to_string(pr.clipChain[i]) + ",";
                        if (cd.units == "objectBoundingBox")
                            for (int i = 0; i < 4; i++) key += std::to_string(sh->bounds[i]) + ",";
                        auto found = clipInst.find(key);
                        if (found != clipInst.end()) { bp.clipRefIdx = found->second; break; }
                        SvgClipRef cr;
                        cr.clipId = pr.clipId;
                        cr.rawDef = cd.raw;
                        svgClipGeom(cd, pr.clipChain, sh->bounds, w, h, srcText, cr.curves);
                        bp.clipRefIdx = (int)out.clipRefs.size();
                        clipInst[key] = bp.clipRefIdx;
                        out.clipRefs.push_back(std::move(cr));
                        break;
                    }
                }
            }
        }
        if (groupSib) bp.forceSibling = true;   // (#3430) 同组同样式→sibling链(并集渲染)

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
            if (firstCurve) { c.srcXml = bp.srcXml; c.siblingOfPrev = bp.forceSibling; firstCurve = false; }
            else { c.siblingOfPrev = true; }   // 同源第二曲线(导出还原去重标记)
            c.useSib = useCoupled && bp.forceSibling;   // (#3430) use展开耦合(动画扩展精确判定)
            c.clipRefIdx = bp.clipRefIdx;      // (#3041) 引用 clipPath 展开实例
            // (#3042) 动画目标解析辅助字段(同源两曲线共享 shape 级身份)
            if (visIdx >= 0 && visIdx < (int)pairForShape.size()) {
                c.groups = pairForShape[visIdx].groups;
                c.docShapeIdx = pairForShape[visIdx].docShapeIdx;
            }
            // (#3182④/#3353) filter 引用→辉光σ(feGaussianBlur)/毛绒(feTurbulence+feDisplacementMap)。
            // 双通道: 形状级(c.srcXml filter 属性)优先, 祖先组级(pr.shadowFilter=最近带
            // filter 祖先)兜底 — s6 furFilter 挂在组上(子形状无 filter 属性)需组级生效。
            // 毛绒检测不再被 glow 滤镜存在性门控(fur-only/water-only 滤镜亦须生效)。
            {
                std::string gid;
                if (!c.srcXml.empty()) {
                    std::string fv;
                    if (svgExtractAttr(c.srcXml, "filter", fv) && !fv.empty())
                        gid = svgUrlId(fv);
                }
                if (gid.empty() && visIdx >= 0 && visIdx < (int)pairForShape.size())
                    gid = pairForShape[visIdx].shadowFilter;   // 祖先组级 filter 引用
                if (!gid.empty()) {
                    if (!filterBlurs.empty()) {
                        auto it = filterBlurs.find(gid);
                        if (it != filterBlurs.end()) c.glowSigma = it->second;
                    }
                    if (!filterFurs.empty()) {
                        auto itf = filterFurs.find(gid);
                        if (itf != filterFurs.end()) {
                            c.furScale = std::get<0>(itf->second);
                            c.furFreq = std::get<1>(itf->second);
                            c.furOct = std::get<2>(itf->second);
                            c.furSeed = std::get<3>(itf->second);
                        }
                    }
                }
            }
            // (#3199) 祖先容器 filter 引用→feDropShadow 组投影(元素自身 filter
            // 优先已由 shadowFilter 取最近祖先实现; path 级 filter 引用 shadow
            // 滤镜的场景同表可查)。组实例 id = 祖先帧槽位(匿名组唯一)。
            if (visIdx >= 0 && visIdx < (int)pairForShape.size()) {
                const SvgShapePair& pr = pairForShape[(size_t)visIdx];
                if (!pr.shadowFilter.empty()) {
                    auto its = filterShadows.find(pr.shadowFilter);
                    if (its != filterShadows.end()) {
                        c.shadowSigma = its->second.sigma;
                        c.shadowDx = its->second.dx;
                        c.shadowDy = its->second.dy;
                        memcpy(c.shadowCol, its->second.col, 4);
                        c.shadowGroup = pr.shadowFrame >= 0 ? pr.shadowFrame + 1 : 0;
                    }
                }
                // (#3199) 元素自身 filter 直接引用 feDropShadow(组级之外单元素投影)
                if (c.shadowGroup == 0 && !c.srcXml.empty() && !filterShadows.empty()) {
                    std::string fv2;
                    if (svgExtractAttr(c.srcXml, "filter", fv2) && !fv2.empty()) {
                        auto its2 = filterShadows.find(svgUrlId(fv2));
                        if (its2 != filterShadows.end()) {
                            c.shadowSigma = its2->second.sigma;
                            c.shadowDx = its2->second.dx;
                            c.shadowDy = its2->second.dy;
                            memcpy(c.shadowCol, its2->second.col, 4);
                            c.shadowGroup =
                                (pr.shadowFrame >= 0 ? pr.shadowFrame : pr.docShapeIdx) + 1;
                        }
                    }
                }
            }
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
                        // (#3037/#3904) 焦点旁路: nanosvg grad->fx/fy=规范参数域焦点偏移
                        // (fx-cx)/r(局部bbox域, 与shapeXform无关); 中心径向恒0 → 不触发。
                        // 经 inv(参数→用户px) 映射得焦点全局px(与锚点同空间)。
                        float fox = g->fx;
                        float foy = g->fy;
                        if (std::abs(fox) > 1e-4f || std::abs(foy) > 1e-4f) {
                            bp.hasFx = true;
                            nsvg__xformPoint(&bp.fxPx, &bp.fyPx, fox, foy, inv);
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
                    LOGD("[svgvec] 渐变填充 mode=%d g0=(%.2f,%.2f) g1=(%.2f,%.2f) "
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
        prevSh = sh; prevOp = op;   // (#3430) 产曲线shape参与同组sibling比较
        if (visIdx >= 0 && visIdx < (int)pairForShape.size())
            prevFrameChain = pairForShape[visIdx].frameChain;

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
            std::vector<SvgVecPt> pts;
            if (!svgPathAnchorPts(pa, pts)) continue;

            // SVG 语义(#15263 与原图完全一致): 未 'Z' 的子路径**填充时隐式闭合**
            // (thunder.svg 全是无 Z 的填充路径 — 当作开放曲线会整片不渲染)。
            // 填充与描边拆为两条曲线: 填充曲线恒闭合; 描边曲线按真实闭合态
            // (SVG 描边不画闭合弦)，次序=先填充后描边(与SVG绘制次序一致)。

            // 几何 = SVG 真值, 不做任何外扩补丁。旧 #15264"相邻填充交界深灰锯齿/
            // #15276/#15291 黑色线框"的真实根因是渲染侧两处缺陷, 与几何无关:
            // ① 无描边形状沿用 strokeWidth=1 → 沿每个填充轮廓描 1px 黑边(#15276);
            // ② 矢量RT按 straight 约定二次乘 alpha → AA 带 cov² 暗化(#15290)。
            // 二者修后"内缩≈1px"观感消失; 外扩补丁会让轮廓随放大按比例变肥, 废除。

            // (#3182⑤) 零面积填充不生成 fill 拆分曲线: 未 'Z' 的 2 点开放线段
            // (line/单段折线)填充=零面积(SVG 规范 line 不可填充, nanosvg 默认
            // 黑 fill 照搬会生成垃圾曲线)。该曲线 pts=2+closed=1 会被渲染端
            // parseFccCurvesAttr(闭合<3)过滤 → sibling 链撕断: 同 shape 的
            // stroke 曲线(sibling=1)失去组首并入前一组 → bandEdges 并集错用
            // 他 shape 样式(s2.svg 速度线白带被画成中线黄 dash 实测)。
            const bool zeroAreaFill = (pa->closed == 0 && pts.size() < 3);
            if (hasFill && !zeroAreaFill) {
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
                curveVisIdx.push_back(visIdx);     // (#3158) 曲线→shape 序(轨道宿主反查)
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
                curveVisIdx.push_back(visIdx);     // (#3158) 曲线→shape 序(轨道宿主反查)
                out.curves.push_back(std::move(c));
            }
        }
    }

    // (#3042 S3) 动画目标解析: targetCurves = 包含(内嵌动画原文∈srcXml) →
    // id精确(srcXml id属性) → "@shapeN"(CSS无id元素按预扫描文档序) → 祖先组
    // (groups 空格分词精确匹配)。同源拆分对(fill/stroke)随首条命中扩展 sibling。
    {
        auto xmlHasId = [](const std::string& xml, const std::string& id) {
            std::string v;
            return !xml.empty() && !id.empty() && svgExtractAttr(xml, "id", v) && v == id;
        };
        auto groupsHas = [](const std::string& groups, const std::string& id) {
            size_t p = 0;
            while (p <= groups.size()) {
                auto q = groups.find(' ', p);
                std::string tok = (q == std::string::npos) ? groups.substr(p) : groups.substr(p, q - p);
                if (tok == id) return true;
                if (q == std::string::npos) break;
                p = q + 1;
            }
            return false;
        };
         for (size_t ai = 0; ai < out.anims.size(); ai++) {
             auto& tr = out.anims[ai];
             tr.targetCurves.clear();
             // ① 内嵌动画: (#3065) 宿主元素原文精确配对(同值多轨道子串匹配
             // 歧义→全曲线命中→物化倍增, t2.svg 4轨道同值=4倍位移实测);
             // hostElem 空或精确未命中(use 展开副本等)→子串兜底(原①语义)
             if (!tr.hostElem.empty()) {
                 for (size_t i = 0; i < out.curves.size(); i++)
                     if (out.curves[i].srcXml == tr.hostElem)
                         tr.targetCurves.push_back((int)i);
             }
             if (tr.targetCurves.empty() && !tr.hostElem.empty()) {
                 for (size_t i = 0; i < out.curves.size(); i++) {
                     const auto& c = out.curves[i];
                     if (!c.srcXml.empty() && !tr.rawXml.empty() &&
                         c.srcXml.find(tr.rawXml) != std::string::npos)
                         tr.targetCurves.push_back((int)i);
                 }
             }
             if (tr.targetCurves.empty() && tr.hostElem.empty()) {
                 for (size_t i = 0; i < out.curves.size(); i++) {
                     const auto& c = out.curves[i];
                     if (!c.srcXml.empty() && !tr.rawXml.empty() &&
                         c.srcXml.find(tr.rawXml) != std::string::npos)
                         tr.targetCurves.push_back((int)i);
                 }
             }
             // ② id 精确(href/父id/CSS元素id)
             if (tr.targetCurves.empty() && !tr.targetId.empty()) {
                 for (size_t i = 0; i < out.curves.size(); i++)
                     if (xmlHasId(out.curves[i].srcXml, tr.targetId)) tr.targetCurves.push_back((int)i);
             }
              // ②' (#3065 F4) 渐变 stop 轨道: targetId=gradient id →
              // 引用该渐变的 path(fill="url(#gid)")=宿主曲线
              if (tr.targetCurves.empty() && !tr.targetId.empty() &&
                  (tr.attribute == "fill-g1" || tr.attribute == "fill-g2"
                   || tr.attribute == "fill-gpos")) {
                  const std::string url = "fill=\"url(#" + tr.targetId + ")\"";
                  for (size_t i = 0; i < out.curves.size(); i++)
                      if (out.curves[i].srcXml.find(url) != std::string::npos)
                          tr.targetCurves.push_back((int)i);
              }
              // ②'' (#3358) feTurbulence 噪声频率轨(水面涟漪): targetId=filter id
              // → 引用该 filter 的曲线=宿主。双通道与滤镜参数应用(形状级
              // filter="url(#fid)" / 祖先组 shadowFilter)同口径; 同源拆分对由
              // 后续 sibling 扩展补齐。
              if (tr.targetCurves.empty() && !tr.targetId.empty() &&
                  tr.attribute == "baseFrequency") {
                  for (size_t i = 0; i < out.curves.size(); i++) {
                      std::string gid, fv;
                      if (!out.curves[i].srcXml.empty() &&
                          svgExtractAttr(out.curves[i].srcXml, "filter", fv) &&
                          !fv.empty())
                          gid = svgUrlId(fv);
                      if (gid.empty()) {
                          int vi = (i < curveVisIdx.size()) ? curveVisIdx[i] : -1;
                          if (vi >= 0 && vi < (int)pairForShape.size())
                              gid = pairForShape[vi].shadowFilter;
                      }
                      if (!gid.empty() && gid == tr.targetId)
                          tr.targetCurves.push_back((int)i);
                  }
              }
            // ③ "@shapeN"(CSS 扫描对无 id 元素的文档序合成目标)
            if (tr.targetCurves.empty() && tr.targetId.size() >= 7 &&
                tr.targetId.compare(0, 6, "@shape") == 0) {
                int want = atoi(tr.targetId.c_str() + 6);
                for (size_t i = 0; i < out.curves.size(); i++)
                    if (out.curves[i].docShapeIdx == want) tr.targetCurves.push_back((int)i);
            }
             // ④ 祖先组(目标=容器 id, 组内全部曲线)
             if (tr.targetCurves.empty() && !tr.targetId.empty()) {
                 for (size_t i = 0; i < out.curves.size(); i++)
                     if (groupsHas(out.curves[i].groups, tr.targetId)) tr.targetCurves.push_back((int)i);
             }
             // ⑤ (#3158) 宿主容器形状区间(无 id 容器的组级动画): SMIL 语义=动画
             // 目标是父元素(影响其全部子孙 shape)。预扫描记录宿主帧 shape 区间
             // (云/头颈/翅膀/曲柄子组/链条组/use 展开副本内辐条组等无 id 容器)。
             if (tr.targetCurves.empty() && ai < (int)animRaw.size() &&
                 !animRaw[ai].shapeIdx.empty()) {
                 for (size_t i = 0; i < out.curves.size(); i++) {
                     int dsi = out.curves[i].docShapeIdx;
                     if (std::find(animRaw[ai].shapeIdx.begin(), animRaw[ai].shapeIdx.end(), dsi)
                         != animRaw[ai].shapeIdx.end())
                         tr.targetCurves.push_back((int)i);
                 }
             }
              // 同源拆分对扩展: 命中曲线的 sibling 后继(填充+描边同 shape 双曲线)
             // (#3430) 扩展精确判定: 仅真同源耦合扩展(同shape填充/描边拆分对=docShapeIdx
             // 相同 / use展开副本=useSib); #3430同组sibling(异shape)不扩展 — 防单shape
             // 动画误传至同组后续shape(组级动画经宿主区间已覆盖全组员, 无需扩展)。
             if (!tr.targetCurves.empty()) {
                 auto sibCoupled = [&](size_t i) {
                     return out.curves[i].siblingOfPrev &&
                            (out.curves[i].docShapeIdx == out.curves[i - 1].docShapeIdx ||
                             out.curves[i].useSib);
                 };
                 std::vector<int> ext;
                 for (size_t i = 0; i < out.curves.size(); i++) {
                     bool hit = std::find(tr.targetCurves.begin(), tr.targetCurves.end(), (int)i)
                                != tr.targetCurves.end();
                     if (hit && i + 1 < out.curves.size() && sibCoupled(i + 1))
                         ext.push_back((int)i + 1);
                 }
                for (int e : ext)
                    if (std::find(tr.targetCurves.begin(), tr.targetCurves.end(), e) == tr.targetCurves.end())
                        tr.targetCurves.push_back(e);
                std::sort(tr.targetCurves.begin(), tr.targetCurves.end());
                // (#3278) sibling 链传递扩展: ext 加入的成员同属耦合组(use 展开
                // 多 shape 组/同 shape 多子路径), 其后继 sibling 亦为组员 — 非传递
                // 扩展使第 3+ 成员(松树 use 组下层三角)漏入 targetCurves, 拆组
                // 渲染(#3278 组样式拆分)后该曲线无轨道=静止原地不随树移动根因。
                {
                    bool grew = true;
                    while (grew) {
                        grew = false;
                        for (size_t i = 0; i + 1 < out.curves.size(); i++) {
                            bool hit = std::find(tr.targetCurves.begin(), tr.targetCurves.end(), (int)i)
                                       != tr.targetCurves.end();
                             if (hit && sibCoupled(i + 1) &&
                                 std::find(tr.targetCurves.begin(), tr.targetCurves.end(), (int)i + 1)
                                     == tr.targetCurves.end()) {
                                tr.targetCurves.push_back((int)i + 1);
                                grew = true;
                            }
                        }
                    }
                    std::sort(tr.targetCurves.begin(), tr.targetCurves.end());
                }
             }
         }
          // (#3158) transform 轨道物化域修正 hostL/hostR 与几何轨道锚点物化:
          //   基础锚点=画布 px=p·selfT·ancestor·S(nanosvg selfT最内层先应用,
          //   S=svgViewXform)。SMIL 动画作用于宿主局部域(selfT 被 M 替换/叠加):
          //     replace → 新锚点=p·M·ancestor·S → M_c=A⁻¹·selfT⁻¹·M·A (hostL=selfT·A, hostR=A)
          //     sum    → 新锚点=p·selfT·M·ancestor·S → M_c=A⁻¹·M·A (hostL=A, hostR=A)
          //   A=ancestor·S(祖先链累积×viewBox)。祖先共轭把旋转/缩放搬运到元素中心
          //   (旧 hostR=S 漏祖先相消→绕画布原点翻滚)。
          //   selfT: 独立轨道宿主=父容器(parent⁻¹·hostXf 分离); 内嵌轨道宿主=
          //   shape(原文 transform 属性)。
         //   几何轨道(d/r/x1…) → 关键帧锚点表(画布 px) + 目标曲线↔子路径标定。
         {
             float S[6];
             svgViewXform(srcText, image->width, image->height, S);
             auto isXformAttr = [](const std::string& a) {
                 return a == "translate" || a == "scale" || a == "rotate" ||
                        a == "skewX" || a == "skewY" || a == "transform" ||
                        a == "css-transform";
             };
             const char* geoAttrs[] = { "d", "x", "y", "width", "height", "rx", "ry",
                                        "cx", "cy", "r", "x1", "x2", "y1", "y2", "points" };
             auto isGeoAttr = [&](const std::string& a) {
                 for (const char* ga : geoAttrs) if (a == ga) return true;
                 return false;
             };
             // 曲线 → 宿主 shape 序 → clipChain(内嵌轨道宿主变换)
             auto curveHostXf = [&](int ci, float out[6]) -> bool {
                 if (ci < 0 || ci >= (int)curveVisIdx.size()) return false;
                 int vi = curveVisIdx[ci];
                 if (vi < 0 || vi >= (int)pairForShape.size()) return false;
                 memcpy(out, pairForShape[vi].clipChain, 24);
                 return true;
             };
             for (size_t ai = 0; ai < out.anims.size(); ai++) {
                 auto& tr = out.anims[ai];
                  if (tr.keys.empty() && !tr.isMotion) continue;   // (#3332) motion 轨无 keys
                   float selfT[6] = {1.f, 0.f, 0.f, 1.f, 0.f, 0.f};
                   float P[6] = {1.f, 0.f, 0.f, 1.f, 0.f, 0.f};   // (#3332) 祖先链·viewBox(S·parentXf 列向量域)
                   bool hasHost = false;
                   bool useHost = false;
                   float useXf[6] = {1.f, 0.f, 0.f, 1.f, 0.f, 0.f};
                   if (ai < (int)animRaw.size()) {           // 独立轨道: 宿主=父容器
                       float invP[6];
                       nsvg__xformInverse(invP, animRaw[ai].parentXf);
                       memcpy(selfT, invP, 24);
                       nsvg__xformMultiply(selfT, animRaw[ai].hostXf);   // selfT=parent⁻¹·host
                       // (#3332根修) 烘焙锚点 p_base=S·parentXf·selfT·p(nanosvg 探针实证:
                       // S 最外、selfT 最内先应用)。P=S·parentXf; 旧 A=parentXf·S 序反。
                       memcpy(P, S, 24);
                       nsvg__xformMultiply(P, animRaw[ai].parentXf);     // P=S·parentXf
                       useHost = animRaw[ai].useHost;
                       memcpy(useXf, animRaw[ai].useXf, 24);
                       hasHost = true;
                   } else if (!tr.hostElem.empty()) {        // 内嵌轨道: 宿主=shape
                       std::string tstr;
                       if (svgExtractAttr(tr.hostElem, "transform", tstr) && !tstr.empty())
                           nsvg__parseTransform(selfT, tstr.c_str());
                       // 内嵌轨道: clipChain=parent_cum·selfT → P=S·clipChain·selfT⁻¹=S·祖先链。
                       float clip[6];
                       if (curveHostXf(tr.targetCurves.empty() ? -1 : tr.targetCurves[0], clip)) {
                           float invSelf[6];
                           nsvg__xformInverse(invSelf, selfT);
                           memcpy(P, S, 24);
                           nsvg__xformMultiply(P, clip);      // P=S·clipChain
                           nsvg__xformMultiply(P, invSelf);   // P=S·clipChain·selfT⁻¹
                       } else {
                           memcpy(P, S, 24);                 // 无目标曲线→祖先不可得(轨不应用)
                       }
                       hasHost = true;
                   }
                    if (hasHost && !tr.isCss && (isXformAttr(tr.attribute) || tr.isMotion)) {
                        // (#3332根修) 域修正公式(列向量域, out=hostL·M·hostR⁻¹):
                        // Q=P·transform属性成分。普通宿主 Q=P·selfT(=S·frameXf 全烘焙);
                        // use 宿主 Q=P·U(x/y 与 viewBox 缩放在 transform 属性作用域外,
                        // replace/sum 仅作用 U, #3278 语义保持)。
                        //   replace: X=P·M·Q⁻¹(selfT 被 M 替换) → hostL=P, hostR=Q
                        //   sum:     X=Q·M·Q⁻¹(全烘焙共轭→绕元素局部原点旋转) → hostL=hostR=Q
                        // 旧式 hostL=hostR=A 漏 selfT 共轭→selfT≠I 时 rotate 绕画布
                        // 原点乱飞(r.svg 车轮 additive=sum 根因; #3290 仅修 selfT=I 情形)。
                        float Q[6];
                        memcpy(Q, P, 24);
                        nsvg__xformMultiply(Q, useHost ? useXf : selfT);
                        if (tr.additive == 1) {
                            memcpy(tr.hostL, Q, 24);
                            memcpy(tr.hostR, Q, 24);
                        } else {
                            memcpy(tr.hostL, P, 24);
                            memcpy(tr.hostR, Q, 24);
                        }
                        tr.hasDom = true;
                    }
                    if (!tr.isCss && isGeoAttr(tr.attribute) && !tr.hostElem.empty()) {
                       float XG[6] = {1.f, 0.f, 0.f, 1.f, 0.f, 0.f};
                       if (curveHostXf(tr.targetCurves.empty() ? -1 : tr.targetCurves[0], XG)) {
                          // (#3196) 同宿主几何标量轨道同伴表: 物化帧组合注入
                          // (hostElem 相等=同一宿主元素原文, 指针安全: anims 后续
                          // 只写字段不 resize)
                          std::vector<const svganim::Track*> peers;
                          for (const auto& t2 : out.anims) {
                              if (&t2 == &tr) continue;
                              if (t2.isCss || t2.hostElem.empty() || t2.hostElem != tr.hostElem) continue;
                              if (t2.attribute.empty() || t2.keys.empty() || !isGeoAttr(t2.attribute)) continue;
                              peers.push_back(&t2);
                          }
                          svgMaterializeGeoTrack(tr, srcText, tr.hostElem, XG, out.curves, peers);
                      }
                  }
              }
          }
         // (#3158) 轨道装载摘要(诊断): 轨道数/目标命中/域修正/几何物化
         {
             int nTrk = 0, nHit = 0, nDom = 0, nGeo = 0, nGeoPts = 0;
              for (const auto& tr : out.anims) {
                  if (tr.keys.empty() && !tr.isMotion) continue;   // (#3332) motion 轨无 keys
                  nTrk++;
                 if (!tr.targetCurves.empty()) nHit++;
                 if (tr.hasDom) nDom++;
                 if (!tr.geoKeys.empty()) {
                     nGeo++;
                     for (const auto& fr : tr.geoKeys)
                         for (const auto& sub : fr) nGeoPts += (int)sub.size() / 2;
                 }
             }
               LOGD("[svganim] 轨道=%d 目标命中=%d 域修正=%d 几何物化=%d(锚点Σ=%d) 曲线=%zu\n",
                       nTrk, nHit, nDom, nGeo, nGeoPts, out.curves.size());
          }
      }
 }

// ============================================================================
// (#3363) <script> 内容 + DOM 元素快照提取 — SVG 内嵌 JS 脚本支持
// ============================================================================
// 脚本收集: <script> 文本子节点(文档序; CDATA 剥壳或 XML 实体解码二选一;
//   type 缺省/JS MIME 型收; 外部 href 引用跳过 — JS 沙箱无文件 IO)。
// 元素快照: 全部带 id 的开始标签(含根 <svg>)属性表(值已实体解码, 浏览器
//   getAttribute 语义) → elementsJson(JS 数组字面量; dump ensure_ascii →
//   U+2028/29 亦 JS 安全)。供 QuickJS 插件异步执行消费; 插件缺失时旁路
//   保留(载体/导出不受影响)。
// (#3363根修) 组元素"ci"(后代曲线索引表): 区间取svgPreScan(rewText口径)的
//   带id容器帧区间[groupRanges]→曲线.docShapeIdx命中 — use展开/隐藏shape
//   与曲线域同口径。原快照自计数(原文口径, use不展开)错位废弃。
static void svgScanJsPayload(const std::string& text, SvgVectorDoc& out,
                             const SvgGroupRanges& groupRanges) {
    out.scripts.clear();
    out.elementsJson.clear();
    nlohmann::json elems = nlohmann::json::array();
    // (#3426) 无id带class容器合成id计数(~cN, 文档序): 与svgPreScanShapes同规则对齐。
    int classSynthN = 0;
    // 属性遍历: name="v" / name='v' / name=v(引号值内'>'已由 svgTagEnd 保证不截断标签)
    auto eachAttr = [](const std::string& body, auto&& fn) {
        size_t i = body.find_first_of(" \t\r\n");
        if (i == std::string::npos) return;
        for (;;) {
            i = body.find_first_not_of(" \t\r\n", i);
            if (i == std::string::npos) return;
            const size_t n0 = i;
            while (i < body.size() && (isalnum((unsigned char)body[i]) ||
                   body[i] == '-' || body[i] == ':' || body[i] == '_' || body[i] == '.'))
                i++;
            const std::string name = body.substr(n0, i - n0);
            if (name.empty() || i >= body.size() || body[i] != '=') {   // 无值/畸形属性
                i = body.find_first_of(" \t\r\n", i);
                if (i == std::string::npos) return;
                continue;
            }
            i++;    // 跳过 '='
            if (i >= body.size()) return;
            std::string val;
            if (body[i] == '"' || body[i] == '\'') {
                const size_t ve = body.find(body[i], i + 1);
                if (ve == std::string::npos) return;
                val = body.substr(i + 1, ve - i - 1);
                i = ve + 1;
            } else {
                size_t ve = body.find_first_of(" \t\r\n", i);
                if (ve == std::string::npos) ve = body.size();
                val = body.substr(i, ve - i);
                i = ve;
            }
            fn(name, val);
        }
    };
    auto isJsMime = [](const std::string& t) {
        std::string s;
        for (char c : t) {
            char lc = (char)tolower((unsigned char)c);
            if (lc != ' ' && lc != '\t' && lc != '\r' && lc != '\n') s += lc;
        }
        return s.empty() || s == "text/javascript" || s == "application/javascript" ||
               s == "application/x-javascript" || s == "text/ecmascript" ||
               s == "application/ecmascript" || s == "module" || s == "text/jscript";
    };
    size_t p = 0;
    // (#3363) 全元素id归属栈: 任意非自闭合开始标签入栈(tag,id) — 带id元素的
    // "p"=最近带id祖先(JS组级属性→后代叶映射); stop/feTurbulence等defs内元素
    // 的"p"=所属带iddefs容器(linearGradient/filter), 供宿主渐变stop色与毛绒
    // 噪声频率轨的目标解析。形状标签SVG实践全自闭合不入栈。
    std::vector<std::pair<std::string, std::string>> openIdStack;
    while (p < text.size()) {
        const size_t lt = text.find('<', p);
        if (lt == std::string::npos) break;
        const size_t gt = svgTagEnd(text, lt);
        if (gt == std::string::npos) break;
        p = gt + 1;
        std::string body = text.substr(lt + 1, gt - lt - 1);
        // 结束标签/声明/注释: 跳过(结束标签弹层级栈到同名容器)
        if (!body.empty() && (body[0] == '/' || body[0] == '?' || body[0] == '!')) {
            if (body[0] == '/') {
                std::string nm = body.substr(1);
                size_t e2 = nm.find_first_of(" \t\r\n");
                if (e2 != std::string::npos) nm.resize(e2);
                // (#3363 defs归属) 全元素栈配平: 尾部同名tag弹出(良构XML精确匹配;
                // 中间未闭合畸形项连带弹出兜底)
                for (size_t i = openIdStack.size(); i-- > 0; ) {
                    if (openIdStack[i].first == nm) {
                        openIdStack.resize(i);
                        break;
                    }
                }
            }
            continue;
        }
        const bool selfClose = !body.empty() && body.back() == '/';
        if (selfClose) body.pop_back();
        const size_t sp = body.find_first_of(" \t\r\n");
        const std::string tag = body.substr(0, sp == std::string::npos ? body.size() : sp);
        if (tag.empty()) continue;
        // (#3390动态渲染) 渐变defs原文捕获: 动态元素(JS createElementNS)fill引用
        // url(#id)时, 宿主mini-SVG需完整defs原文 — <stop>无id不入e快照(3166),
        // 故此处原文截取(自闭合=开标签自身; 配对=至</tag>闭合)存out.gradDefs,
        // 经J token "g"字段随脚本/快照一并进curves。
        if (tag == "linearGradient" || tag == "radialGradient") {
            size_t endGt = gt;
            if (!selfClose) {
                const std::string closeTag = "</" + tag;
                const size_t close = text.find(closeTag, gt + 1);
                if (close != std::string::npos) {
                    const size_t cg = text.find('>', close);
                    if (cg != std::string::npos) endGt = cg;
                }
            }
            out.gradDefs.push_back(text.substr(lt, endGt + 1 - lt));
        }
        if (tag == "script") {
            std::string type, href;
            eachAttr(body, [&](const std::string& n, const std::string& v) {
                if (n == "type") type = v;
                else if (n == "href" || n == "xlink:href") href = v;
            });
            if (!href.empty()) {
                LOGD("[svgjs] 外部脚本引用跳过: %s\n", href.c_str());
                continue;
            }
            if (!isJsMime(type) || selfClose) continue;
            const size_t close = text.find("</script", gt + 1);
            if (close == std::string::npos) break;
            const size_t closeGt = text.find('>', close);
            std::string content = text.substr(gt + 1, close - gt - 1);
            {   // 前后空白剥除
                const size_t b = content.find_first_not_of(" \t\r\n");
                const size_t e = content.find_last_not_of(" \t\r\n");
                content = (b == std::string::npos) ? std::string() : content.substr(b, e - b + 1);
            }
            if (content.size() > 9 && content.find("<![CDATA[") != std::string::npos) {
                // (#3390根修) CDATA剥壳容忍前导注释标记: sr.svg类文件用
                // `<script>//<![CDATA[` 风格(浏览器同口径 — `//`为JS行注释),
                // 旧代码compare(0,9)要求CDATA紧贴开头→检测失败→不剥壳→
                // 尾部裸"]]> "进脚本=SyntaxError ']' → 整个脚本废弃(动画死/
                // 动态控件无)。改为定位首个"<![CDATA["与末个"]]>"之间取内容;
                // 残留孤行"//"为JS注释无害。无"]]>"配对则仅剥前缀(容忍开放)。
                const size_t cb = content.find("<![CDATA[");
                const size_t endC = content.rfind("]]>");
                if (endC != std::string::npos && endC > cb)
                    content = content.substr(cb + 9, endC - cb - 9);
                else
                    content = content.substr(cb + 9);
            } else {
                content = svgDecodeEntities(content);
            }
            if (!content.empty()) out.scripts.push_back(std::move(content));
            p = (closeGt == std::string::npos) ? text.size() : closeGt + 1;
            continue;
        }
        // 元素快照: 带 id 的开始标签(属性值实体解码)
        std::string id;
        eachAttr(body, [&](const std::string& n, const std::string& v) {
            if (n == "id" && id.empty()) id = svgDecodeEntities(v);
        });
        // (#3426) 无id带class的g/svg/a容器 → 合成id ~cN入快照(文档序计数, 与
        // svgPreScanShapes同规则对齐): querySelectorAll(.class)可选中, setAttribute
        // 变更经ci(groupRanges)映射到组内后代曲线(云opacity/transform轨生效)。
        if (id.empty() && !selfClose && (tag == "g" || tag == "svg" || tag == "a")) {
            std::string cls;
            eachAttr(body, [&](const std::string& n, const std::string& v) {
                if (n == "class" && cls.empty()) cls = svgDecodeEntities(v);
            });
            if (!cls.empty()) {
                char sbuf[16];
                snprintf(sbuf, sizeof sbuf, "~c%d", classSynthN);
                ++classSynthN;
                id = sbuf;
            }
        }
        if (id.empty()) continue;   // (#3363根修) 无id不入快照(组ci已由groupRanges承载)
        nlohmann::json attrs = nlohmann::json::object();
        eachAttr(body, [&](const std::string& n, const std::string& v) {
            if (n != "id") attrs[n] = svgDecodeEntities(v);
        });
        std::string pid;   // (#3363) 最近带id祖先(全元素栈: defs内元素=所属defs容器id)
        for (size_t i = openIdStack.size(); i-- > 0; )
            if (!openIdStack[i].second.empty()) { pid = openIdStack[i].second; break; }
        nlohmann::json je = {{"id", id}, {"tag", tag}, {"p", pid}, {"attrs", std::move(attrs)}};
        if (!selfClose)   // (#3363 defs归属) 非自闭合元素入全元素栈(id可空占位)
            openIdStack.push_back({tag, id});
        elems.push_back(std::move(je));
    }
    // (#3363根修) 组元素"ci"=后代曲线索引表: 区间取svgPreScan(rewText口径, use
    // 展开与曲线docShapeIdx域一致)的带id容器帧区间[groupRanges]→曲线命中——
    // 覆盖组内无id叶(仅带id叶的p链映射不足)。原快照自计数(原文口径, use不
    // 展开)与曲线域错位(28个use展开偏移→按钮组区间全空→+/−无命中)已废弃。
    if (!out.curves.empty() && !elems.empty()) {
        std::map<int, std::vector<int>> shapeToCurves;
        for (size_t ci = 0; ci < out.curves.size(); ci++) {
            int dsi = out.curves[ci].docShapeIdx;
            if (dsi >= 0) shapeToCurves[dsi].push_back((int)ci);
        }
        for (auto& je : elems) {
            std::string gid = je.value("id", std::string());
            if (gid.empty()) continue;
            int s0 = -1, s1 = -1;
            for (const auto& gr : groupRanges)
                if (gr.first == gid) { s0 = gr.second.first; s1 = gr.second.second; break; }
            if (s0 < 0 || s1 <= s0) continue;
            std::set<int> uniq;
            for (int s = s0; s < s1; s++) {
                auto it = shapeToCurves.find(s);
                if (it != shapeToCurves.end())
                    for (int ci : it->second) uniq.insert(ci);
            }
            if (!uniq.empty())
                je["ci"] = std::vector<int>(uniq.begin(), uniq.end());
        }
    }
    if (!elems.empty())
        out.elementsJson = elems.dump(-1, ' ', true);   // ensure_ascii=JS 安全字面量
    if (!out.scripts.empty())
        LOGI("[svgjs] 内嵌脚本=%zu 带id元素=%zu\n", out.scripts.size(), elems.size());
}


bool decodeSvgVectors(const std::string& path, SvgVectorDoc& out) {
    std::string srcText, rewText;   // (#3037) 源文本=文档级原文(未编辑逐字节还原); (#3041) 重写文本喂解析/配对/扫描
    bool rewritten = false;
    NSVGimage* image = nsvgParseSvgRewritten(path, srcText, rewText, rewritten);
    if (!image) {
        LOGW("[解码] SVG 矢量解析失败: %s\n", path.c_str());
        out.width = out.height = 0;
        out.curves.clear(); out.textItems.clear(); out.imageItems.clear();
        out.clipDefs.clear(); out.clipRefs.clear();
        return false;
    }
    {   // (#3041) 先扫描(clipDefs/text/image), 提取阶段据 clipDefs 展开引用曲线
        float viewT[6];
        svgViewXform(rewText, image->width, image->height, viewT);
        std::string baseDir;
        fs::path pp(path);
        if (pp.has_parent_path()) baseDir = pp.parent_path().string();
        svgScanTextImages(rewText, baseDir, viewT, out);
    }
    SvgGroupRanges grpRanges;
    bool srcHasJs = js::available() &&
                    srcText.find("<script") != std::string::npos;
    svgExtractVectors(image, out, rewText, &grpRanges, srcHasJs);
    svgScanJsPayload(srcText, out, grpRanges);   // (#3363) 内嵌JS脚本+DOM快照(原文口径, sourceXml move前)
    out.sourceXml = std::move(srcText);
    nsvgDelete(image);
    if (out.curves.empty() && out.textItems.empty() && out.imageItems.empty()) {
        LOGW("[解码] SVG 无可见内容: %s\n", path.c_str());
        return false;
    }
    LOGI("[解码] SVG 矢量: %dx%d curves=%zu text=%zu img=%zu clip=%zu (%s)\n",
             out.width, out.height, out.curves.size(), out.textItems.size(),
             out.imageItems.size(), out.clipRefs.size(), path.c_str());
    return true;
}

// (#15263风主令) 看图模式 SVG=矢量渲染(无极放大): 矢量几何登记为虚拟FCP图层集
// (单一矢量曲线层: canvas=SVG px、锚点归一化、fcc_vstyle样式串+A2逐曲线token)。
// renderer 据此走与 .fcc 矢量层完全相同的链路 — 曲线层不参与像素合成(底图透明)，
// 内容经 vectorDisplaySuperSample/ensureVectorDisplayRTShared 按显示比例纯GPU重
// 光栅化叠加 → 任意放大清晰。像素档保留(缩略图/导出/GPU未就绪回退)。
static void svgCacheViewerLayers(const std::string& path, const SvgVectorDoc& doc) {
    if (doc.width <= 0 || doc.height <= 0) return;
    if (doc.curves.empty() && doc.imageItems.empty()) return;   // (#3041) 纯位图 SVG 也登记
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
    // (#3158) doc.curves 序 → 载体 vd 序映射: parseFccCurvesAttr 会过滤
    // pts 不足的段(闭合<3/开放<2, 如零面积直线 fill 拆分) — T token 的
    // targetCurves 若保持 doc 序将与 vd 序错位(动画作用到错误曲线)。
    std::vector<int> docToVd;
    docToVd.reserve(doc.curves.size());
    {
        int vdN = 0;
        for (const auto& c : doc.curves) {
            bool valid = c.pts.size() >= (c.closed ? 3u : 2u);
            docToVd.push_back(valid ? vdN++ : -1);
        }
    }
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
        st.glowSigma = c.glowSigma;   // (#3182④) 辉光σ透传(段26序列化)
        st.furScale = c.furScale;     // (#3182①) 毛绒振幅透传(段27/28序列化)
        st.furFreq = c.furFreq;
        st.furOct = c.furOct;         // (#3196) numOctaves透传(段29序列化)
        st.furSeed = c.furSeed;       // (#3199) seed透传(段31序列化)
        st.shadowSigma = c.shadowSigma;   // (#3199) feDropShadow透传(段30序列化)
        st.shadowDx = c.shadowDx;
        st.shadowDy = c.shadowDy;
        memcpy(st.shadowCol, c.shadowCol, 4);
        st.shadowGroup = c.shadowGroup;
        if (!vstyleStr.empty()) vstyleStr += "|";
        vstyleStr += fcp::formatFccVStyle(st);
        curvesStr += ";" + fcp::encodeVStyleToken(st);   // A2(#2859): 逐曲线自携样式
        if (!c.srcXml.empty())
            curvesStr += ";" + fcp::encodeSvgSrcToken(c.srcXml);   // (#3037) D: SVG源元素原文
    }
    // (#3037 #15385) SMIL/CSS 动画文档级承载: curvesStr 尾 'T' token
    // (svganim::encodeAnimPayload: 全轨道表含 shape 内嵌/独立/独立CSS,
    // "#fccanim" 映射行携带 targetCurves/flags/cssName, S3 显示求值与
    // .fcc 往返的权威单源)。srcXml 只作基础值/导出原文, 不再重复内嵌解析。
    // 解析器按前缀分派, T 对曲线/样式捕获透明(无逗号=非点token跳过)。
    {
        std::vector<svganim::Track> all;
        for (const auto& a : doc.anims) {
            if (a.rawXml.empty()) continue;
            svganim::Track tr = a;
            // (#3158) doc序→vd序重映射(解析过滤段对齐; geoSubOf 平行同步)
            tr.targetCurves.clear();
            tr.geoSubOf.clear();
            for (size_t k = 0; k < a.targetCurves.size(); k++) {
                int ci = a.targetCurves[k];
                int vi = (ci >= 0 && ci < (int)docToVd.size()) ? docToVd[ci] : -1;
                if (vi >= 0) {
                    tr.targetCurves.push_back(vi);
                    if (k < a.geoSubOf.size()) tr.geoSubOf.push_back(a.geoSubOf[k]);
                }
            }
            all.push_back(std::move(tr));
        }
        std::string animsTok = svganim::encodeAnimPayload(all);
        if (!animsTok.empty()) curvesStr += ";" + fcp::encodeSvgSrcToken(animsTok, 'T');
    }
    {   // (#3363) 内嵌JS脚本文档级承载: curvesStr 尾 'J' token(JSON载荷:
        // {"e":元素快照数组, "s":[脚本]}), 与 D/T 同族百分编码无逗号。
        // 看图侧 svganim::extractJsToken 提取 → QuickJS 插件(可选)异步执行;
        // 插件缺失时 token 旁路保留(往返/导出不受影响)。
        if (!doc.scripts.empty()) {
            nlohmann::json js;
            js["s"] = doc.scripts;
            js["e"] = nlohmann::json::parse(doc.elementsJson.empty() ? "[]" : doc.elementsJson,
                                             nullptr, false);
            // (#3390动态渲染) 渐变defs原文随J token进curves — 宿主物化动态元素
            // (mini-SVG)时嵌入defs, 动态fill=url(#id)引用可解析。
            if (!doc.gradDefs.empty()) js["g"] = doc.gradDefs;
            std::string jsTok = js.dump(-1, ' ', true);
            if (!jsTok.empty()) curvesStr += ";" + fcp::encodeSvgSrcToken(jsTok, 'J');
        }
    }
    {   // (#3380) SVG文字文档级承载: curvesStr 尾 'X' token(JSON载荷:
        // {"t":[{id,x,y,w,h,text,font,size,weight,italic,align,ls,color}]}), 锚点归一化
        // (同 editorLoadSvgVector 口径: y=框顶=基线−0.8em)+字号/字距画布px。看图侧提取→
        // fccedit::TextItem→bakeTextItems烘焙→矢量叠加链之上渲染; JS textContent 动态重烘焙。
        if (!doc.textItems.empty()) {
            nlohmann::json tj;
            auto& arr = tj["t"] = nlohmann::json::array();
            for (const SvgTextItem& t : doc.textItems) {
                if (t.text.empty() || t.color[3] == 0) continue;   // 空/透明不可见
                nlohmann::json e;
                e["id"] = t.id;
                e["x"] = (double)(t.x / iw);
                e["y"] = (double)((t.y - 0.8f * t.fontSizePx) / ih);
                e["w"] = 0.0;
                e["h"] = (double)(1.25f * t.fontSizePx / ih);
                e["text"] = t.text;
                e["font"] = t.fontFamily;
                e["size"] = (double)t.fontSizePx;
                e["weight"] = t.weight;
                e["italic"] = t.italic;
                e["align"] = t.textAlign;
                e["ls"] = (double)t.letterSpacingPx;
                e["color"] = {t.color[0], t.color[1], t.color[2], t.color[3]};
                arr.push_back(std::move(e));
            }
            std::string txtTok = tj.dump(-1, ' ', true);
            if (!txtTok.empty()) curvesStr += ";" + fcp::encodeSvgSrcToken(txtTok, 'X');
        }
    }
    {   // (#3158 诊断) 载体段计数(定位 doc.curves→curvesStr 丢段)
        size_t segs = 1;
        for (char c : curvesStr) if (c == '|') segs++;
        LOGD("[svganim] 载体: doc曲线=%zu 载体段=%zu curves=%zuB vstyles=%zuB\n",
                 doc.curves.size(), segs, curvesStr.size(), vstyleStr.size());
    }
    raw.curves = std::move(curvesStr);
    raw.vstyles = std::move(vstyleStr);
    std::vector<fcp::FcpLayerRaw> layers;
    // (#3041 S2b) image 像素层登记(GPU 合成链直出, 解码已内嵌化)。文档序先于首个
    // shape 的=背景置底, 其余盖在曲线层之上; clip mask 曲线层看图不参与(降级 todo)
    auto mkImgLayer = [](const SvgImageItem& im) {
        fcp::FcpLayerRaw il;
        il.w = im.pw; il.h = im.ph;
        il.offX = (int)(im.x + 0.5f); il.offY = (int)(im.y + 0.5f);
        il.opacity = im.opacity; il.visible = true;
        il.fccType = "normal";
        il.rgba = im.rgba;
        return il;
    };
    for (const SvgImageItem& im : doc.imageItems) {
        if (im.rgba.empty()) continue;
        if (doc.firstShapeIdx < 0 || im.docShapeIdx < doc.firstShapeIdx)
            layers.push_back(mkImgLayer(im));
    }
    if (!raw.curves.empty()) layers.push_back(std::move(raw));
    for (const SvgImageItem& im : doc.imageItems) {
        if (im.rgba.empty()) continue;
        if (doc.firstShapeIdx >= 0 && im.docShapeIdx >= doc.firstShapeIdx)
            layers.push_back(mkImgLayer(im));
    }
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

// (#3383风主令) 头尺寸探测(零像素解码): 快显cap=fit屏幕显示尺寸的原图口径用。
// WIC系统编解码器优先(jpg/png/webp/tiff/heif/ico等, 64KB头缓冲覆盖JPEG EXIF
// 后的SOF段, 截断流GetFrame头解析照常); 失败回退stbi_info(png/jpg/bmp/gif/
// webp/tga/pnm/psd≈)。跨线程安全: WIC工厂thread_local(#3383同款), stbi无状态。
bool probeImageHeaderSize(const std::string& path, int& outW, int& outH) {
    outW = outH = 0;
    std::vector<unsigned char> bytes;
    {   // 前64KB头(整档不读; 64KB覆盖JPEG EXIF后的SOF段)
        std::ifstream f(utf8ToPath(path), std::ios::binary);
        if (!f) return false;
        bytes.resize(65536);
        f.read(reinterpret_cast<char*>(bytes.data()), (std::streamsize)bytes.size());
        bytes.resize((size_t)f.gcount());
        if (bytes.empty()) return false;
    }
#ifdef _WIN32
    {
        IWICImagingFactory* factory = getDecoderWICFactory();
        if (factory) {
            IWICStream* stream = nullptr;
            IWICBitmapDecoder* dec = nullptr;
            IWICBitmapFrameDecode* frame = nullptr;
            UINT w = 0, h = 0;
            if (SUCCEEDED(factory->CreateStream(&stream)) && stream &&
                SUCCEEDED(stream->InitializeFromMemory(bytes.data(),
                                                       (DWORD)bytes.size())) &&
                SUCCEEDED(factory->CreateDecoderFromStream(
                    stream, nullptr, WICDecodeMetadataCacheOnDemand, &dec)) &&
                dec && SUCCEEDED(dec->GetFrame(0, &frame)) && frame &&
                SUCCEEDED(frame->GetSize(&w, &h)) && w > 0 && h < 65536 &&
                h > 0 && w < 65536) {
                outW = (int)w;
                outH = (int)h;
            }
            if (frame) frame->Release();
            if (dec) dec->Release();
            if (stream) stream->Release();
            if (outW > 0) return true;
        }
    }
#endif
    int comp = 0;
    if (stbi_info_from_memory(bytes.data(), (int)bytes.size(), &outW, &outH, &comp) &&
        outW > 0 && outH > 0)
        return true;
    outW = outH = 0;
    return false;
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
        LOGW("[解码] ICO 加载失败: %s 错误=%lu\n", path.c_str(), GetLastError());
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
        LOGI("[解码] ICO: %dx%d\n", result.w, result.h);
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
            LOGW("[解码] AVIF: %s\n", err.c_str());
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
        LOGW("[解码] WebM: %s\n", err.c_str());
        return result;
    }
    int w = 0, h = 0;
    webmc::probeSize(data, size, w, h);
    // probeSize失败 → 用解码帧自带尺寸(原先归零后把已解出的首帧丢弃)
    if (w <= 0 || h <= 0) {
        w = frames[0].w;
        h = frames[0].h;
        LOGW("[解码] WebM: probeSize失败, 用首帧尺寸 %dx%d\n", w, h);
    }
    if (w <= 0 || h <= 0) return result;
    result.pixels = std::make_shared<std::vector<uint8_t>>(std::move(frames[0].rgba));
    result.w = w;
    result.h = h;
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
        LOGW("[解码] WebP: 非法文件头 %s\n", path.c_str());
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
                    LOGD("[解码] WebP(animated frame1): %dx%d (%s)\n", w, h, path.c_str());
                }
                WebPDemuxReleaseIterator(&iter);
            }
            WebPDemuxDelete(demux);
            if (result.pixels) return result;
        }
        LOGW("[解码] WebP: 解码失败 %s\n", path.c_str());
        return result;
    }

    auto pixels = std::make_shared<std::vector<uint8_t>>(rgba, rgba + (size_t)w * h * 4);
    WebPFree(rgba);

    result.pixels = pixels;
    result.w = w;
    result.h = h;
    result.origW = w;
    result.origH = h;
    LOGI("[解码] WebP: %dx%d (%s)\n", w, h, path.c_str());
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
    LOGI("[解码] WIC: %dx%d (%s)\n", w, h, path.c_str());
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
            LOGD("[解码] WIC缩略图预算钳制: maxDim %d -> %d (orig %dx%d, budget %.1f MB)\n",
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
                LOGI("[解码] WIC全分辨率: %dx%d (%s)\n", origW, origH, path.c_str());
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
        LOGW("[解码DCT] QueryInterface 失败 hr=0x%08x (orig %ux%u) (%s)\n",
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
        LOGW("[解码DCT] GetClosestSize 失败 hr=0x%08x (%s)\n",
                 (unsigned)hr, path.c_str());
        pTransform->Release(); pFrame->Release(); pDecoder->Release(); stream->Release();
        return result;
    }
    if (targetW < 1 || targetH < 1 || targetW > 65535 || targetH > 65535) {
        LOGW("[解码DCT] GetClosestSize 非法尺寸 %ux%u (%s)\n",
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
        LOGW("[解码DCT] codec不支持DCT缩放(原样返回 %ux%u, req %d), "
                 "回退stb降采样 (%s)\n",
                 (unsigned)targetW, (unsigned)targetH, maxDim, path.c_str());
        pTransform->Release(); pFrame->Release(); pDecoder->Release(); stream->Release();
        return result;
    }
    LOGD("[解码DCT] %ux%u -> %ux%u (req %d) [step1 ok] (%s)\n",
             origW, origH, targetW, targetH, maxDim, path.c_str());

    // 查询解码器原生支持的像素格式 (JPEG 通常是 24bpp BGR 或 32bpp BGRX).
    // 不强制 RGBA — IWICBitmapSourceTransform::CopyPixels 的像素格式转换支持
    // 因 codec 而异, 强制传 RGBA 常导致 WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT 失败 →
    // 之前会回退 stb 全量解码 (慢 1-2 秒). 现在用原生格式 CopyPixels 再自己转 RGBA.
    WICPixelFormatGUID nativeFormat = GUID_WICPixelFormat32bppRGBA;
    hr = pTransform->GetClosestPixelFormat(&nativeFormat);
    if (FAILED(hr)) {
        LOGW("[解码] WIC GetClosestPixelFormat 失败 hr=0x%08x, 回退stb (%s)\n",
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

    LOGD("[解码DCT] CopyPixels: fmt=%s bpp=%d %ux%u [step2 ok] (%s)\n",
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
        LOGW("[解码DCT] CopyPixels(原生)失败 hr=0x%08x, 尝试RGBA (%s)\n",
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
            LOGW("[解码DCT] CopyPixels(RGBA)也失败 hr=0x%08x, 回退stb (%s)\n",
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
            LOGD("[解码] WIC DCT单色检测命中 R[%u..%u] G[%u..%u] B[%u..%u] "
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
    LOGI("[解码] WIC DCT缩放: %dx%d (orig %dx%d, 缩放比 1/%.2f) (%s)\n",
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
    LOGI("[解码] PCX: %dx%d (%s)\n", w, h, path.c_str());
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
    LOGI("[解码] Cursor: %dx%d (%s, %zu帧)\n", img.width, img.height, path.c_str(), frames.size());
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
            LOGI("[解码] Plugin thumb %dx%d (maxDim=%d, orig %dx%d%s) (%s)\n",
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
        LOGI("[解码] Plugin page %d: %dx%d (%s)\n", page, w, h, realPath.c_str());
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
        LOGI("[解码] Plugin: %dx%d (%s)\n", w, h, realPath.c_str());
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
    boxfilter::scale(pd.pixels->data(), pd.w, pd.h, out->data(), targetW, targetH);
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
            LOGI("[解码] AVIF(memory): %dx%d\n", r.w, r.h);
            return applyMaxDim(std::move(r), maxDim);
        }
    }

    // 2.6 WebM(AV1) (mkvparser+libaom 首帧 → 静态显示; 动画由mpv)
    {
        PixelData r = decodeWebMFirstFrameFromMemory(data, size);
        if (r.pixels) {
            LOGI("[解码] WebM(memory): %dx%d\n", r.w, r.h);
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
            LOGI("[解码] PSD(memory): %dx%d\n", w, h);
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
            LOGI("[解码] RAW(memory): %dx%d\n", r.w, r.h);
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
                                uint64_t fcpGen, bool includeVecPix) {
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
        // (#3085 F11) fcpEffects=false = 看图主画面链(含预加载先行图) → 底图剥离
        // SMIL 动画 shape; true = 缩略图/封面等无 GPU 叠加场景 → 保留全部形状
        result = decodeSVG(path, !fcpEffects);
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
            LOGI("[解码] AVIF: %dx%d (%s)\n", r.w, r.h, path.c_str());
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
                LOGI("[解码] PSD: %dx%d (%s)\n", w, h, path.c_str());
                return applyMaxDim(std::move(result), maxDim);
            }
        }
        // psd_sdk失败 → 落到下方stb/WIC通用路径兜底
    }
    // RAW: LibRaw 数码底片解码（maxDim 传入启用 half_size 缩略图加速）
    if (isRawExt(ext)) {
        PixelData r = decodeRawFile(path, maxDim);
        if (r.pixels) {
            LOGI("[解码] RAW: %dx%d (原 %dx%d) (%s)\n", r.w, r.h,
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
            // (#15378风主令) 缩略图口径(fcpEffects=true: 预览条/--gen-thumb/保存
            // 后重建)加密保护: 整档加密 → 恒为「fcc应用图标+左下角黄色小锁」占位
            // 图(未解锁/解锁后均如此); 图层加密 → 下方合成排除加密图层。
            // 看图主画面链(fcpEffects=false)不受影响。
            if (fcpEffects && thumbguard::fccEncKind(physPath) == 1) {
                std::vector<uint8_t> prgba;
                int pw = 0, ph = 0;
                if (thumbguard::makeLockedPlaceholder(maxDim > 0 ? maxDim : 256,
                                                       prgba, pw, ph)) {
                    result.pixels = std::make_shared<std::vector<uint8_t>>(std::move(prgba));
                    result.w = pw; result.h = ph;
                    result.origW = pw; result.origH = ph;
                    LOGD("[解码] (#15378) 加密fcc占位缩略图: %dx%d (%s)\n",
                             pw, ph, path.c_str());
                    return result;   // 已按 maxDim 产出, 不再走 applyMaxDim
                }
                // 占位失败(图标缺失) → 回退常规解码(整档未解锁时解析失败=空)
            }
            fcp::FcpDocument doc;
            // (#3002) page>=0 = 逐页条目 → 只解析该页+公共层
            if (fcp::parseFcp(fdata_ptr, fdata_size, doc, true, false, page,
                                physPath,      // (#3038) 加密条目按会话路径解密
                                fcpGen)) {     // (#3045④) 落代中止(视图切换)
                // (#15378风主令) 图层加密: 缩略图口径不得包含加密图层(槽解锁与
                // 否均排除 — 像素与CPU效果链一并剔除); 过滤档不入图层缓存(主
                // 画面全量解码自行登记完整集, 预览条不得覆盖)
                bool encFiltered = false;
                if (fcpEffects) {
                    for (const auto& l : doc.layers)
                        if (l.encSlot > 0 || l.encLocked) { encFiltered = true; break; }
                    if (encFiltered) {
                        doc.layers.erase(std::remove_if(
                                             doc.layers.begin(), doc.layers.end(),
                                             [](const fcp::FcpLayerInfo& l) {
                                                 return l.encSlot > 0 || l.encLocked;
                                             }),
                                         doc.layers.end());
                    }
                }
                std::vector<uint8_t> composited;
                // fcpEffects: 缩略图/封面等无GPU产出需CPU效果链起效(#2790);
                // 看图侧=false(原始像素, GPU逐层起效 #2746)
                // includeVecPix: 看图链(quick/hi-res)矢量不烘焙(#3404, GPU叠加层
                // 唯一渲染AA); 无GPU宿主(缩略图/封面)保持true
                if (fcp::compositeFcp(doc, composited, fcpEffects, includeVecPix)) {
                    // 图层原始像素+未应用调色参数数值登记(#2746):
                    // 看图侧渲染主线程用它们走GPU shader逐层起效(合成不做效果计算)
                    if (!encFiltered) fcp::cacheFcpLayers(path, doc);
                    result.pixels = std::make_shared<std::vector<uint8_t>>(std::move(composited));
                    result.w = doc.canvasW; result.h = doc.canvasH;
                    result.origW = doc.canvasW; result.origH = doc.canvasH;
                    return applyMaxDim(std::move(result), maxDim);
                }
            }
            // fcp是fcc自有格式, 专用解析失败=文件损坏(如层数据无效),
            // (#3045④) 落代中止(视图切换)≠损坏: 静默退出, 不刷损坏日志
            if (fcpGen != 0 && fcpGen < fcp::fcpParseGenCurrent()) {
                LOGW("[解码] (#3045) fcp解析中止(已切走): %s\n", path.c_str());
                return result;
            }
            // .fcc 损坏 = 格式错误: 直接失败(loadFailed跳过), 不走下方ora容错 —
            // 宽松ora合成器会产出1x1空画布"成功"→用户看到"切换不显示"
            LOGW("[解码] fcp文件损坏, 解码失败: %s\n", path.c_str());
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
                    LOGI("[解码] ora(带效果合成): %dx%d (%s)\n", result.w, result.h, path.c_str());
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
        LOGW("[解码] WIC DCT失败, 回退stb box-filter maxDim=%d (%s)\n",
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
            LOGD("[解码] 预算钳制: maxDim %d -> %d (orig %dx%d, budget %.1f MB)\n",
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
            LOGD("[解码] 降采样 -> %dx%d (%s)\n", w, h, path.c_str());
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
        result = decodeSVG(path, true);   // (#3085) 主画面底图剥离动画 shape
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
    // WebM(AV1): 首帧静态解码(门面直连插件, 不依赖插件宿主 — CLI转换路径无宿主)
    if (ext == ".webm") {
        auto fdata_webm = readFileBytes(path);
        PixelData r = decodeWebMFirstFrameFromMemory(fdata_webm.data(), fdata_webm.size());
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
        if (rgbaData) LOGI("[解码] stb: %dx%d (%s)\n", w, h, path.c_str());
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
            LOGI("[解码] WIC: %dx%d (%s)\n", ww, hh, path.c_str());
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
PixelData decodeFileQuick(const std::string& path, int maxDim, bool standaloneFx) {
    (void)standaloneFx;   // (#3404) 保留兼容参数(已无效): 快显矢量不烘焙,
                          // GPU叠加层AA唯一渲染; 详见.fcc分支注释。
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
        LOGW("[解码] WIC DCT失败, 回退stb box-filter maxDim=%d (%s)\n", maxDim, path.c_str());
    }
#endif

    // (#3404) .fcc 快显: 恒走全量合成(见下), 不再秒开容器缩略图 — 256px
    // 缩略图含保存期烘焙矢量, 上屏即低清(#3383)且与GPU矢量叠加双画(α翻倍)。
    // 合成同批登记层缓存(层像素+矢量曲线), renderer的GPU矢量叠加层立即
    // AA渲染(#3389超采样+Lanczos3), 从首帧起笔迹无锯齿、无缺笔迹窗口。
    // ⑥与.fcc_cache/{name}.jpg盘缓存(shellext/thumb_gen专用, 看图显示不读)
    // 零交集无冲突。
    // 页键#pN先拆分: "x.fcc#p0"整体extension=".fcc#p0"不判为fcc, 须按真实路径判;
    // 非首页经pageFilter全量解码(decodeFileDownsampled内部处理)。
    std::string physPathFcc;
    int pageFcc = -1;
    splitSourcePageKey(path, physPathFcc, pageFcc);
    std::string extReal = utf8ToPath(physPathFcc).extension().string();
    std::transform(extReal.begin(), extReal.end(), extReal.begin(), ::tolower);
    if (extReal == ".fcc") {
        // (#3036加密体验) 全加密档主槽未解锁: 统一旁路全部快速解码调用方
        // (warpboot首图/WARP期换图、texture_cache quick线程、preloader) —
        // 缩略图条目同样加密锁定, 免无谓尝试与"fcp文件损坏"误导日志;
        // 密码弹框由 showImage gate / main_dx11 启动前移 gate 驱动, 解锁后照常解码。
        if (fcp::crypto::needsPassword(physPathFcc)) return empty;
        // (#3404) 看图快显链矢量笔迹恒由renderer GPU叠加层AA渲染(#3085口径):
        // 容器缩略图(恒256px, 含保存期烘焙矢量像素)不再直接上屏 — 256px上屏
        // 即低清(#3383), 且烘焙矢量与GPU矢量叠加双画(α翻倍)。恒走全量合成:
        // fcpEffects=true(quick期CPU效果链起效, 调色快显不回退),
        // includeVecPix=false(矢量不烘焙; 层缓存同批登记, GPU叠加层立即
        // AA渲染, 无缺笔迹窗口; 合成耗时=画布线性, 小画布毫秒级)。
        return decodeFileDownsampled(path, maxDim, true, 0, false);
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
        if (!webmc::decodeWebMFrames(fdata.data(), fdata.size(), wf, &werr) || wf.empty()) {
            // 失败原因必须外传(原先静默返回, CLI无诊断可查)
            LOGW("[decoder] webm帧解码失败: %s (%s)\n",
                 werr.empty() ? "无帧" : werr.c_str(), path.c_str());
            return false;
        }
        for (auto& f : wf) {
            if (f.w <= 0 || f.h <= 0) continue;
            AnimFrameData fd;
            fd.w = f.w; fd.h = f.h;
            fd.delay = f.durationSec > 0 ? f.durationSec : 0.1;
            fd.rgba = std::move(f.rgba);
            outFrames.push_back(std::move(fd));
        }
        if (!werr.empty())
            LOGD("[decoder] webm帧解码: %s (%zu帧)\n", werr.c_str(), outFrames.size());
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
            LOGW("[解码] AVIF动画失败: %s (%s)\n", err.c_str(), path.c_str());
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
            LOGW("[解码] WebM动画失败: %s (%s)\n", err.c_str(), path.c_str());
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
