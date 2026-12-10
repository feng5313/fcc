// ============================================================================
// fcc Photo Editor — Core Implementation
// editor.cpp: 生命周期 + 图层管理 + 合成
//
// 架构原则:
// - 仅通过 render::Backend 抽象层操作GPU (跨平台: DX11/OpenGL/Vulkan)
// - 不直接调用任何DX11/OpenGL API
// - CPU合成: 仅在脏(dirty)时执行, 缓存到streaming texture
// - 单图层优化: 直接用图层自身纹理, 零合成开销
// ============================================================================
#include "crt_safe.h"
#include "editor.h"
#include "editor_paint.h"
#include "editor_history.h"
#include "editor_ui.h"
#include "editor_text.h"   // (#15112) fccedit::textItemUnedited: stratum keep 偏离判定
#include "../render_backend.h"
#include "../renderer.h"
#include "../log.h"
#include "../i18n.h"
#include "../viewer.h"
#include "../config.h"
#include "../image_decoder.h"
#include "../image_ops.h"
#include "../cursor_format.h"
#include "../image_transform.h"   // (#3079) resizeRGBA: ICO多分辨率缩放
#include "../image_save.h"        // (#3080) encodeGifBytes: 编辑模式另存为 GIF(共用看图链编码器)
#include "../file_meta.h"   // (#2778) jpg/png标准元数据(EXIF/XMP/COM/tEXt)读写
#include "../watchdog.h"  // selfBudget(同步解码预算窗口)
#include "stb_image.h"
#include "vendored_stb_write.h"
#include "zip_reader.h"
#include "../fcp_format.h"
#include "../fcp_crypto.h"       // (#3038) 条目解密/会话/安全头(载入保存联动)
#include "../fcp_password_ui.h"  // (#3038) 打开加密工程弹密码框
#include "../compat.h"     // kFcpFormatVersion / stackXmlFccVersion / fcpReadOnly
#include "../avif_codec.h"
#include "../psd_codec.h"   // PSD/PSB 图层级加载(psd_sdk)
#include "../platform_time.h"
#include "../settings_ui.h"
#include "../texture_cache.h"
#include "../dx11_context.h"   // (#3025) dx11HoldFrameInvalidate: 退出编辑失效旧hold帧
#include "../softbody_render.h"
#include "../video_control_panel.h"
#include "../music_control_panel.h"
#include "../curve.h"
#include "../svg_geom.h"   // (#3037 #15372) CR→SVG贝塞尔精确转换(对等导出链)
#include "../adaptive_quality.h"   // (#2678) aq::shadowOff: 场景纹理阴影环
#include "../font_registry.h"      // (#2951) startFontScan: 编辑器进入时保证字体注册表可用
#include "../cache_paths.h" // fccEnsureHiddenDir: .fcc_cache 目录隐藏
#include "../thumb_gen_cli.h"      // (#13677) 保存后强制重建磁盘缩略图缓存
#include "../thumb_guard.h"        // (#15378) 加密fcc缩略图占位/加密层排除(保存钩子)
#include "../plugins/plugin_host.h" // (#13677) 应用内预览条缩略图缓存失效+重排
#include "../image_list.h"          // (#13677) 视频/音乐判定(其缩略图交预览线程异步重建)
#include "../capture_recorder.h"    // (#13677) 特效持久化后按 GPU 合成帧采集缩略图
#include "../keybind_system.h"
#include "../input_core.h"   // (#3049) 统一输入模块: 光标真值查询
#include "../particle/particle_ui.h"
#include <deque>
#include <mutex>
#include <atomic>
#include <thread>
#include <chrono>   // (#2678风主令) 底图补齐分块上传的帧预算计时
#include "../main_dispatch.h"   // (#2678F) fcc::mainThreadPost(后台解码完成唤醒主循环)

// WebP animated encoding
#include "webp/encode.h"
#include "webp/mux.h"
// WebM(AV1) video encoding (插件门面: webmc/audioc)
#include "../webm_facade.h"
// MP4(H.264)/HEVC 离线帧序列编码(插件门面: venc, #3001)
#include "../videoenc_facade.h"
#include "../plugins/fcc_videoenc_api.h"   // FCC_VCODEC_H264

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"

#ifdef _WIN32
#include <windows.h>
#include <commdlg.h>
#endif

#include <algorithm>
#include <cmath>   // (#3055) S4 帧差异仿射求解: atan2/hypot/cos/sin
#include <map>     // (#3055) S4 素材帧序列/宿主轨道注入表
#include <set>     // (#3055) S4 帧宿主层集合
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <atomic>
#include <mutex>
#include <nlohmann/json.hpp>

// stbi_write_png_to_mem 声明 (stb_image_write.h中可能没有暴露)
extern "C" unsigned char* stbi_write_png_to_mem(const unsigned char* pixels, int stride_bytes, int x, int y, int n, int* out_len);

// (#13677) 保存/持久化后的缩略图刷新（定义在下方 fs 别名之后，ZIP/字节写入器先调用）
static void editorRefreshThumbnail(const std::string& pathUtf8);
static void editorInvalidateThumbnailCache(const std::string& pathUtf8);

// ============================================================================
// 最小化ZIP写入器 (STORED模式, 无压缩)
// 用于OpenRaster(.ora)多层格式保存
// ============================================================================
struct ZipEntry {
    std::string name;
    std::vector<uint8_t> data;
    uint32_t crc32_val;
};

static uint32_t computeCRC32(const uint8_t* data, size_t len) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xEDB88320 ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    }
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < len; i++)
        crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFF;
}

static void writeU16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(v & 0xFF);
    out.push_back((v >> 8) & 0xFF);
}
static void writeU32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(v & 0xFF);
    out.push_back((v >> 8) & 0xFF);
    out.push_back((v >> 16) & 0xFF);
    out.push_back((v >> 24) & 0xFF);
}

// 写入ZIP文件 (STORED模式)
static bool writeZipFile(const std::string& path, const std::vector<ZipEntry>& entries) {
    FILE* f = nullptr;
    #ifdef _WIN32
    std::wstring wpath; wpath.resize(MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0) - 1);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), (int)wpath.size() + 1);
    f = fcc::wfopen(wpath.c_str(), L"wb");
    #else
    f = fcc::fileOpen(path.c_str(), "wb");
    #endif
    if (!f) return false;

    struct CentralDirEntry {
        std::string name;
        uint32_t crc, size;
        uint32_t localHeaderOffset;
    };
    std::vector<CentralDirEntry> centralDir;
    uint32_t offset = 0;

    for (const auto& e : entries) {
        // Local file header
        std::vector<uint8_t> hdr;
        writeU32(hdr, 0x04034b50);  // signature
        writeU16(hdr, 20);          // version needed
        writeU16(hdr, 0);           // flags
        writeU16(hdr, 0);           // compression: STORED
        writeU16(hdr, 0);           // mod time
        writeU16(hdr, 0);           // mod date
        writeU32(hdr, e.crc32_val);
        writeU32(hdr, (uint32_t)e.data.size());
        writeU32(hdr, (uint32_t)e.data.size());
        writeU16(hdr, (uint16_t)e.name.size());
        writeU16(hdr, 0);           // extra len
        fwrite(hdr.data(), 1, hdr.size(), f);
        fwrite(e.name.data(), 1, e.name.size(), f);
        fwrite(e.data.data(), 1, e.data.size(), f);

        centralDir.push_back({e.name, e.crc32_val, (uint32_t)e.data.size(), offset});
        offset += (uint32_t)(hdr.size() + e.name.size() + e.data.size());
    }

    // Central directory
    uint32_t cdStart = offset;
    for (const auto& c : centralDir) {
        std::vector<uint8_t> cd;
        writeU32(cd, 0x02014b50);   // central dir signature
        writeU16(cd, 20);           // version made by
        writeU16(cd, 20);           // version needed
        writeU16(cd, 0);            // flags
        writeU16(cd, 0);            // compression
        writeU16(cd, 0);            // mod time
        writeU16(cd, 0);            // mod date
        writeU32(cd, c.crc);
        writeU32(cd, c.size);
        writeU32(cd, c.size);
        writeU16(cd, (uint16_t)c.name.size());
        writeU16(cd, 0);            // extra len
        writeU16(cd, 0);            // comment len
        writeU16(cd, 0);            // disk number
        writeU16(cd, 0);            // internal attrs
        writeU32(cd, 0);            // external attrs
        writeU32(cd, c.localHeaderOffset);
        fwrite(cd.data(), 1, cd.size(), f);
        fwrite(c.name.data(), 1, c.name.size(), f);
    }
    uint32_t cdEnd = cdStart;
    for (const auto& c : centralDir) {
        cdEnd += (uint32_t)(46 + c.name.size());
    }

    // End of central directory
    std::vector<uint8_t> eocd;
    writeU32(eocd, 0x06054b50);
    writeU16(eocd, 0);              // disk number
    writeU16(eocd, 0);              // disk with CD
    writeU16(eocd, (uint16_t)centralDir.size());
    writeU16(eocd, (uint16_t)centralDir.size());
    writeU32(eocd, cdEnd - cdStart);
    writeU32(eocd, cdStart);
    writeU16(eocd, 0);              // comment len
    fwrite(eocd.data(), 1, eocd.size(), f);
    fclose(f);
    // (#13677) .fcc/.ora 落盘后强制重建缩略图（含图层特效），Explorer/预览条即时反映
    editorRefreshThumbnail(path);
    return true;
}

#include <unordered_map>
namespace fs = std::filesystem;

// ============================================================================
// (#2830风主令) 保存成功后缩略图刷新 = 从FB(GPU合成帧)直写, 走既有GPU采集
// 管线(requestThumbnailUpdate→CopyResource异步回读→裁剪图片区→缩256→
// writeThumbCache: jpg+touch+stamp+预览条失效)。矢量线框/粒子/特效只在
// 渲染帧里, 此前CPU重解码regenThumbFile链完全看不到 → 缩略图无矢量信息。
// 请求可来自保存工作线程(writeZipFile/editorWriteBytes钩子), 主循环
// Present前完整帧时点消费; force绕过#2797编辑器静默守卫。
// ============================================================================
static void editorRefreshThumbnail(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return;
    fs::path p = utf8ToPath(pathUtf8);
    // 视频/音乐抽帧需 mpv（插件线程亲和，同步等待会拖长保存）→ 删旧缓存后交给
    // 应用内预览线程异步重建（资源管理器缓存 miss 时自行派生 --gen-thumb）
    if (ImageList::isVideoFile(p) || ImageList::isMusicFile(p)) {
        editorInvalidateThumbnailCache(pathUtf8);
        return;
    }
    // (#15378/#15441风主令) 加密fcc: 保存后立刻同步重建缩略图 — GPU采集被
    // 加密guard拒绝(帧含解密内容), CPU链产出「图标+锁占位图」或「排除加密层
    // 的合成」(毫秒~秒级, 保存线程内), regen含 touch+stamp → Explorer 立即
    // 失效重取; 预览条重入队即时反映
    if (thumbguard::fccEncKind(pathUtf8) != 0) {
        thumbgen::regenThumbFile(pathUtf8);
        pluginsDropThumbnailCache(pathUtf8);
        return;
    }
    capture::requestThumbnailUpdate(pathUtf8, true);
}

// 特效参数只写 sidecar（源文件 mtime 不变）时旧缩略图不会自动失效 → 删除磁盘
// 缓存并让预览线程按当前数据（含特效）重建
static void editorInvalidateThumbnailCache(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return;
    thumbgen::invalidateThumbFile(pathUtf8);
    pluginsDropThumbnailCache(pathUtf8);
}

namespace editor {

static EditorContext g_ctx;
static std::unordered_map<Layer*, std::string> g_layerNames;

// fs::path → UTF-8（MSVC 下 path.string() 是 ACP，中文路径须走 wide 中转）
static std::string editorPathToUtf8(const fs::path& p) {
#ifdef _WIN32
    std::wstring ws = p.wstring();
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return p.string();
    std::string s(len - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, s.data(), len, nullptr, nullptr);
    return s;
#else
    return p.string();
#endif
}

EditorContext& editorCtx() { return g_ctx; }

// 图层多选辅助函数
std::vector<int> EditorContext::getSelectedIndices() const {
    if (multiSelectIndices.empty()) {
        if (activeLayerIdx >= 0 && activeLayerIdx < (int)layers.size())
            return {activeLayerIdx};
        return {};
    }
    // 防御: 过滤失效索引(undo/结构变更残留), 保证返回索引全部有效
    std::vector<int> out;
    for (int i : multiSelectIndices)
        if (i >= 0 && i < (int)layers.size()) out.push_back(i);
    return out;
}

// layers移除removedIdx层后修正多选索引: 移除该索引, 其上方索引下移
void EditorContext::fixupSelectionAfterRemoval(int removedIdx) {
    std::set<int> fixed;
    for (int i : multiSelectIndices) {
        if (i == removedIdx) continue;
        fixed.insert(i > removedIdx ? i - 1 : i);
    }
    multiSelectIndices = std::move(fixed);
}

// (#2745) 在insertIdx处插入count层后: 该索引及其上方的多选索引整体上移count
// (addLayerAt这类"清空重选"路径不需要; 导入/插入不改变既有选中的路径必须调用)
void EditorContext::fixupSelectionAfterInsert(int insertIdx, int count) {
    if (count <= 0 || multiSelectIndices.empty()) return;
    std::set<int> fixed;
    for (int i : multiSelectIndices)
        fixed.insert(i >= insertIdx ? i + count : i);
    multiSelectIndices = std::move(fixed);
}

// (#2745) 图层重排(from→to)后重映射: erase(from)+insert(to)对索引的位移等于以下映射
void EditorContext::fixupSelectionAfterMove(int from, int to) {
    if (from == to) return;
    auto mapIdx = [from, to](int i) -> int {
        if (i == from) return to;
        if (from < to) return (i > from && i <= to) ? i - 1 : i;   // 下移: 区间内整体上移
        return (i >= to && i < from) ? i + 1 : i;                  // 上移: 区间内整体下移
    };
    if (!multiSelectIndices.empty()) {
        std::set<int> fixed;
        for (int i : multiSelectIndices) fixed.insert(mapIdx(i));
        multiSelectIndices = std::move(fixed);
    }
    activeLayerIdx = mapIdx(activeLayerIdx);
}

// (#2745) 选中状态自愈: UI显示与"实际选中集"必须始终一致
bool EditorContext::sanitizeSelection() {
    bool changed = false;
    const int n = (int)layers.size();
    // ① 剔除越界索引(结构变更/文档切换残留)
    if (!multiSelectIndices.empty()) {
        std::set<int> fixed;
        for (int i : multiSelectIndices) {
            if (i >= 0 && i < n) fixed.insert(i);
            else changed = true;
        }
        if (fixed.size() != multiSelectIndices.size()) {
            multiSelectIndices = std::move(fixed);
            changed = true;
        }
    }
    if (n <= 0) {   // 无图层: 索引归零(空集合语义)
        if (activeLayerIdx != 0) { activeLayerIdx = 0; changed = true; }
        return changed;
    }
    if (multiSelectIndices.empty()) {
        // ② 单选语义: activeLayerIdx必须有效
        if (activeLayerIdx < 0) { activeLayerIdx = 0; changed = true; }
        else if (activeLayerIdx >= n) { activeLayerIdx = n - 1; changed = true; }
        return changed;
    }
    // ③ 多选语义: 集合为准, activeLayerIdx必须落在集合内
    if (!multiSelectIndices.count(activeLayerIdx)) {
        int pick = *multiSelectIndices.begin();   // 取最接近旧active的集合成员
        int bestDist = -1;
        for (int i : multiSelectIndices) {
            int d = i > activeLayerIdx ? i - activeLayerIdx : activeLayerIdx - i;
            if (bestDist < 0 || d < bestDist) { bestDist = d; pick = i; }
        }
        activeLayerIdx = pick;
        changed = true;
    }
    return changed;
}

// (#2745) 文档级图层重建: 图层容器+选中状态一起重置
// (#15184) 组级显示状态(groupHidden)随文档重置 — 组键空间(帧/页号)随文档变化
void EditorContext::clearLayersForDocument() {
    layers.clear();
    multiSelectIndices.clear();
    activeLayerIdx = 0;
    groupHidden.clear();
    // (#3042 S3) SVG 动画轨道表随文档重置(防跨文档污染: T token/显示求值/导出)
    svgAnims.clear();
    svgAnimsSig = 0;
    svgAnimTime = 0;
    svgAnimPlaying = false;
    svgAnimSel = -1;
    svgAnimFrames = false;   // (#3054 S3) 帧物化标志随文档复位
    svgAnimPlayTracks.clear();   // (#3063 F2) 播放装载态随文档复位
}

bool EditorContext::isLayerSelected(int idx) const {
    if (multiSelectIndices.count(idx)) return true;
    return multiSelectIndices.empty() && idx == activeLayerIdx;
}

bool EditorContext::anySelectedLocked() const {
    auto indices = getSelectedIndices();
    for (int i : indices) {
        if (i >= 0 && i < (int)layers.size() && layers[i]->locked)
            return true;
    }
    return false;
}

// 绘制目标集: 选中且未锁定的像素图层(栈序自底向上), 不自动新建图层 (需求#2734-4/5)
// (#2756风主令#13500) visible=叠加显示语义, 不再作为可编辑性门槛: 隐藏像素图层一样可编辑
std::vector<Layer*> EditorContext::collectPaintTargets() {
    std::vector<Layer*> out;
    auto sel = getSelectedIndices();
    std::vector<int> idxs(sel.begin(), sel.end());
    std::sort(idxs.begin(), idxs.end());
    for (int i : idxs) {
        if (i < 0 || i >= (int)layers.size()) continue;
        Layer* l = layers[i].get();
        if (!l || l->locked || l->isMaskLayer || l->isCurveLayer) continue;
        out.push_back(l);
    }
    return out;
}

// 只读目标集: 选中的所有像素图层(含锁定/隐藏, 复制不改像素) (需求#2734-9)
std::vector<Layer*> EditorContext::collectSelectedPixelLayers() {
    std::vector<Layer*> out;
    auto sel = getSelectedIndices();
    std::vector<int> idxs(sel.begin(), sel.end());
    std::sort(idxs.begin(), idxs.end());
    for (int i : idxs) {
        if (i < 0 || i >= (int)layers.size()) continue;
        Layer* l = layers[i].get();
        if (!l || l->isMaskLayer || l->isCurveLayer) continue;
        out.push_back(l);
    }
    return out;
}

// 画笔/橡皮目标集 (#2750-4): 有选中未锁定像素图层时同collectPaintTargets;
// 否则回退到选中且未锁定的蒙版图层(内容=完整RGBA像素, 直接涂改; 多选则同时修改)。
// (#2756风主令#13500) 可见性不影响可编辑性: 隐藏蒙版图层一样可涂改。
// 线框图层不作为目标(其以范围方式参与)。
std::vector<Layer*> EditorContext::collectBrushTargets() {
    std::vector<Layer*> out = collectPaintTargets();
    if (!out.empty()) return out;
    auto sel = getSelectedIndices();
    std::vector<int> idxs(sel.begin(), sel.end());
    std::sort(idxs.begin(), idxs.end());
    for (int i : idxs) {
        if (i < 0 || i >= (int)layers.size()) continue;
        Layer* l = layers[i].get();
        if (!l || l->locked || !l->isMaskLayer || l->isCurveLayer) continue;
        out.push_back(l);
    }
    return out;
}

// 范围蒙版(#2740 GPU化): 选中线框/蒙版图层并集改由editor_paint.cpp的
// buildRangeMaskRT生成(maskUnionPass MAX累积进R8画布空间RT, 变换感知
// 完整仿射), CPU全画布union/min循环已删除。

// ══════ 调色参数序列化 (需求#2746: 图层数据fcc_adjust属性) ══════
// 紧凑序列化: "k=v,k=v" 只写非默认字段; 空串=默认
static std::string encodeAdjustAttr(const EditorAdjustData& a) {
    char buf[64];
    std::string out;
    auto add = [&](const char* k, float v) {
        snprintf(buf, sizeof buf, "%s%s=%.6g", out.empty() ? "" : ",", k, v);
        out += buf;
    };
    if (a.hdr_exposure) add("he", a.hdr_exposure);
    if (a.hdr_highlight) add("hh", a.hdr_highlight);
    if (a.hdr_shadow) add("hs", a.hdr_shadow);
    if (a.bc_brightness) add("bb", a.bc_brightness);
    if (a.bc_contrast) add("bc", a.bc_contrast);
    if (a.hsl_hue) add("sh", a.hsl_hue);
    if (a.hsl_saturation) add("ss", a.hsl_saturation);
    if (a.hsl_lightness) add("sl", a.hsl_lightness);
    if (a.levels_black) add("lb", a.levels_black);
    if (a.levels_white != 255) add("lw", a.levels_white);
    if (a.levels_gamma != 1.f) add("lg", a.levels_gamma);
    if (a.cb_temp) add("ct", a.cb_temp);
    if (a.cb_tint) add("ci", a.cb_tint);
    if (a.blur_radius) add("br", a.blur_radius);
    if (a.sharpen_amount) add("sa", a.sharpen_amount);
    if (a.noise_amount) add("na", a.noise_amount);
    if (a.vignette_amount) add("va", a.vignette_amount);
    if (a.vignette_size != 1.f) add("vs", a.vignette_size);
    if (a.film_amount) add("fa", a.film_amount);
    if (a.vintage_amount) add("vk", a.vintage_amount);
    if (a.scratch_seed > 0) add("sd", a.scratch_seed);
    if (a.beauty_smooth) add("ys", a.beauty_smooth);
    if (a.beauty_whiten) add("yw", a.beauty_whiten);
    if (a.beauty_redden) add("yr", a.beauty_redden);
    if (a.beauty_sharpen) add("yp", a.beauty_sharpen);
    if (a.beauty_eye_brighten) add("ye", a.beauty_eye_brighten);
    return out;
}
static void decodeAdjustAttr(const std::string& s, EditorAdjustData& a) {
    if (s.empty()) return;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t eq = s.find('=', pos);
        if (eq == std::string::npos) break;
        std::string k = s.substr(pos, eq - pos);
        size_t comma = s.find(',', eq);
        std::string v = s.substr(eq + 1, (comma == std::string::npos ? s.size() : comma) - eq - 1);
        float f = (float)atof(v.c_str());
        if      (k == "he") a.hdr_exposure = f;
        else if (k == "hh") a.hdr_highlight = f;
        else if (k == "hs") a.hdr_shadow = f;
        else if (k == "bb") a.bc_brightness = f;
        else if (k == "bc") a.bc_contrast = f;
        else if (k == "sh") a.hsl_hue = f;
        else if (k == "ss") a.hsl_saturation = f;
        else if (k == "sl") a.hsl_lightness = f;
        else if (k == "lb") a.levels_black = f;
        else if (k == "lw") a.levels_white = f;
        else if (k == "lg") a.levels_gamma = f;
        else if (k == "ct") a.cb_temp = f;
        else if (k == "ci") a.cb_tint = f;
        else if (k == "br") a.blur_radius = f;
        else if (k == "sa") a.sharpen_amount = f;
        else if (k == "na") a.noise_amount = f;
        else if (k == "va") a.vignette_amount = f;
        else if (k == "vs") a.vignette_size = f;
        else if (k == "fa") a.film_amount = f;
        else if (k == "vk") a.vintage_amount = f;
        else if (k == "sd") a.scratch_seed = f;
        else if (k == "ys") a.beauty_smooth = f;
        else if (k == "yw") a.beauty_whiten = f;
        else if (k == "yr") a.beauty_redden = f;
        else if (k == "yp") a.beauty_sharpen = f;
        else if (k == "ye") a.beauty_eye_brighten = f;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    a.hasData = !a.isDefault();
}

// (#2749) 范围链接序列化 (stack.xml属性 fcc_adjust_mask="id,id,..."; histId)
static std::string encodeMaskLinksAttr(const EditorAdjustData& a) {
    std::string out;
    for (uint32_t id : a.maskLinks) {
        if (!id) continue;
        if (!out.empty()) out += ",";
        out += std::to_string(id);
    }
    return out;
}
static void decodeMaskLinksAttr(const std::string& s, EditorAdjustData& a) {
    a.maskLinks.clear();
    size_t pos = 0;
    while (pos < s.size()) {
        size_t comma = s.find(',', pos);
        std::string v = s.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        uint32_t id = (uint32_t)strtoul(v.c_str(), nullptr, 10);
        if (id) a.maskLinks.push_back(id);
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
}

// ============================================================================
// 编辑器专用简单四边形网格 (4顶点6索引)
// 替代512×512物理变形网格: 编辑器渲染平面2D图层不需要26万顶点
// ============================================================================
render::MeshHandle g_editorMesh = render::INVALID_MESH;

void initEditorMesh() {
    if (g_editorMesh != render::INVALID_MESH || !render::g_backend) return;
    g_editorMesh = render::g_backend->createQuadMesh();
}

void releaseEditorMesh() {
    if (g_editorMesh != render::INVALID_MESH && render::g_backend) {
        render::g_backend->destroyMesh(g_editorMesh);
        g_editorMesh = render::INVALID_MESH;
    }
}

// ============================================================================
// Layer 实现
// ============================================================================
// 全局唯一histId分配器: 0保留为无效值
static uint32_t s_nextHistId = 1;
uint32_t allocLayerHistId() { return s_nextHistId++; }

// (#2749) 加载恢复持久化histId后抬高基线, 避免后续新层与恢复id冲突
void bumpLayerHistIdBase(uint32_t id) {
    if (id && id >= s_nextHistId) s_nextHistId = id + 1;
}

Layer::Layer(const std::string& n, int width, int height)
    : name(n), w(width), h(height) {
    pixels.resize((size_t)w * h * 4, 0);
    histId = allocLayerHistId();
}

Layer::~Layer() = default;

void Layer::assignNewHistId() {
    histId = allocLayerHistId();
    resetChangeRect();
}

void Layer::uploadTexture() {
    if (!render::g_backend) return;
    // (#2678风主令·进入即时) 底图补齐在飞期只有GPU画布纹理、无CPU像素：
    // 不上传（全量上传会覆掉已拉伸显示的/已GPU描边的内容）
    if (pixels.empty()) { texDirty = false; return; }
    // 线框图层: 不上传像素纹理到GPU, 只有eraseMask有意义
    // eraseMask(=蒙版覆盖强度)用于: 编辑范围限制(maskUnionPass)、线框显示
    // (#2750) 蒙版图层=完整RGBA像素层, 走下方常规像素上传路径
    if (isCurveLayer) {
        if (maskTexDirty) uploadMaskTexture();
        texDirty = false;
        return;
    }
    // 普通图层/蒙版图层: 优先使用脏矩形局部上传, 无脏矩形则全量上传
    bool didUpload = false;
    if (texHandle) {
        if (dirtyRectValid) {
            // 局部更新: 只上传脏矩形区域
            int subW = dirtyMaxX - dirtyMinX + 1;
            int subH = dirtyMaxY - dirtyMinY + 1;
            if (subW > 0 && subH > 0) {
                static thread_local std::vector<uint8_t> subBuf;
                subBuf.resize((size_t)subW * subH * 4);
                for (int y = 0; y < subH; y++) {
                    const uint8_t* src = pixels.data() + (size_t)(y + dirtyMinY) * w * 4 + (size_t)dirtyMinX * 4;
                    memcpy(subBuf.data() + (size_t)y * subW * 4, src, (size_t)subW * 4);
                }
                render::g_backend->updateTextureSubData(texHandle, subBuf.data(),
                    dirtyMinX, dirtyMinY, subW, subH);
                didUpload = true;
            }
            dirtyRectValid = false;
        } else if (texDirty) {
            // 无脏矩形但标记为dirty (颜色调整/滤镜等全量修改): 全量上传
            render::g_backend->updateTextureData(texHandle, pixels.data(), w, h);
            didUpload = true;
        }
    } else {
        texHandle = render::g_backend->createStagingTexture(w, h);
        if (texHandle) {
            render::g_backend->updateTextureData(texHandle, pixels.data(), w, h);
            didUpload = true;
        }
        dirtyRectValid = false;
    }
    // (#2750) 蒙版层像素内容代数: 消费方(调色范围/显示)实时重渲信号
    if (isMaskLayer && didUpload) ++maskRev;
    texDirty = false;
    // (#2951 根修) GPU纹理内容代数变化 ⇒ 场景必须重画: 图层面板缩略图行
    // (editor_ui.cpp:7695)等 UI 侧上传会吃掉 texDirty 却不置场景脏区, 渲染循环
    // 的 `if(!sceneDirtyValid) return` 于是恒跳过 → sceneTex 停在旧帧
    // (风主实测"键入文字不上屏": CPU像素/纹理已是新内容, 屏幕不更新)
    if (didUpload && g_ctx.active) {
        g_ctx.markSceneDirtyFull();
        g_ctx.compositeDirty = true;   // getCompositeTexture(导出/备份)缓存同步失效
    }
}

void Layer::uploadMaskTexture() {
    if (!render::g_backend || !hasEraseMask()) return;
    // (#2750) 蒙版图层内容=完整RGBA像素(texHandle), eraseMask纹理仅线框图层使用
    if (isMaskLayer) { maskTexDirty = false; return; }
    if (maskTexDirty) ++maskRev;   // (#2749) 蒙版内容代数: 消费方(调色范围)实时重渲信号
    // mask纹理: 将eraseMask转换为RGBA (R=0,G=0,B=0, A=eraseMask值)
    // 用途: ①编辑范围限制(蒙版不透明部分=画笔/擦除/粘贴生效范围, maskUnionPass)
    //       ②线框图层范围显示
    if (!maskTexHandle) {
        maskTexHandle = render::g_backend->createStagingTexture(w, h);
        // 新建纹理内容未定(大尺寸不预置全0)：首上传必须全量，不能只传脏矩形
        maskDirtyRectValid = false;
    }
    if (maskTexHandle) {
        // 局部更新: 只上传mask脏矩形区域
        if (maskDirtyRectValid) {
            int subW = maskDirtyMaxX - maskDirtyMinX + 1;
            int subH = maskDirtyMaxY - maskDirtyMinY + 1;
            if (subW > 0 && subH > 0) {
                static thread_local std::vector<uint8_t> subBuf;
                subBuf.resize((size_t)subW * subH * 4);
                for (int y = 0; y < subH; y++) {
                    const uint8_t* src = eraseMask.data() + (size_t)(y + maskDirtyMinY) * w + (size_t)maskDirtyMinX;
                    uint8_t* dst = subBuf.data() + (size_t)y * subW * 4;
                    for (int x = 0; x < subW; x++) {
                        dst[x*4+0] = 0;
                        dst[x*4+1] = 0;
                        dst[x*4+2] = 0;
                        dst[x*4+3] = src[x]; // alpha = erase strength
                    }
                }
                render::g_backend->updateTextureSubData(maskTexHandle, subBuf.data(),
                    maskDirtyMinX, maskDirtyMinY, subW, subH);
            }
            maskDirtyRectValid = false;
        } else {
            // 全量上传 (初始化/clone/restore等)
            static thread_local std::vector<uint8_t> maskRGBA;
            maskRGBA.resize((size_t)w * h * 4);
            for (size_t i = 0; i < (size_t)w * h; i++) {
                maskRGBA[i*4+0] = 0;
                maskRGBA[i*4+1] = 0;
                maskRGBA[i*4+2] = 0;
                maskRGBA[i*4+3] = eraseMask[i]; // alpha = erase strength
            }
            render::g_backend->updateTextureData(maskTexHandle, maskRGBA.data(), w, h);
        }
    }
    maskTexDirty = false;
}

void Layer::releaseTexture() {
    if (texHandle && render::g_backend) {
        render::g_backend->destroyTexture(texHandle);
        texHandle = 0;
    }
    if (maskTexHandle && render::g_backend)
        render::g_backend->destroyTexture(maskTexHandle);
    maskTexHandle = 0;
    releaseLayerVectorTexture(*this);   // (#2820) 矢量内容RT随纹理一起释放
    texDirty = true;
    maskTexDirty = true;
    dirtyRectValid = false;
    maskDirtyRectValid = false;
}

// ============================================================================
// GPU高质量重采样 (#2531 画布缩放原图)
// Lanczos3可分离重采样(resize_ps.hlsl): 缩小方向渐进减半(单pass比≤2,
// 核半径有界), 预乘alpha边缘正确, 抗振铃钳制; 中间纹理RGBA8(源即8位,
// 精度足够)。返回: 1=成功 0=shader未就绪(已kick,重试) -1=硬失败
// ============================================================================
static int gpuResizeTextureChain(const uint8_t* src, int sw, int sh,
                                 int dw, int dh, bool isMask,
                                 std::vector<uint8_t>& out) {
    auto* B = render::g_backend;
    if (!B || !src || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return -1;
    size_t srcBpp = isMask ? 1 : 4;
    if (sw == dw && sh == dh) {
        out.assign(src, src + (size_t)sw * sh * srcBpp);
        return 1;
    }

    // 源上传 (mask: 展开r=g=b=v,a=255 — 走纯数据通道, 无预乘)
    std::vector<uint8_t> maskExpand;
    const uint8_t* upload = src;
    if (isMask) {
        maskExpand.resize((size_t)sw * sh * 4);
        for (size_t i = 0; i < (size_t)sw * sh; i++) {
            uint8_t v = src[i];
            maskExpand[i * 4 + 0] = v;
            maskExpand[i * 4 + 1] = v;
            maskExpand[i * 4 + 2] = v;
            maskExpand[i * 4 + 3] = 255;
        }
        upload = maskExpand.data();
    }
    render::TexHandle tex = B->createStagingTexture(sw, sh);
    if (!tex) return -1;
    B->updateTextureData(tex, upload, sw, sh);

    // 轴步进序列: 缩小先渐进减半(每步比=2), 末步比≤2 → 单pass核半径≤6
    auto buildSteps = [](int from, int to) {
        std::vector<int> lens{from};
        while (lens.back() > to * 2)
            lens.push_back(std::max(to, lens.back() / 2));
        if (lens.back() != to) lens.push_back(to);
        return lens;
    };
    const auto stepsH = buildSteps(sw, dw);
    const auto stepsV = buildSteps(sh, dh);
    struct Pass { bool vertical; int from, to; };
    std::vector<Pass> passes;
    for (size_t i = 1; i < stepsH.size(); i++)
        passes.push_back({false, stepsH[i - 1], stepsH[i]});
    for (size_t i = 1; i < stepsV.size(); i++)
        passes.push_back({true, stepsV[i - 1], stepsV[i]});

    int curW = sw, curH = sh;
    bool first = true;
    for (size_t pi = 0; pi < passes.size(); pi++) {
        const auto& P = passes[pi];
        int outW = P.vertical ? curW : P.to;
        int outH = P.vertical ? P.to : curH;
        render::TexHandle dst = B->createStagingTexture(outW, outH);
        if (!dst) {
            B->destroyTexture(tex);
            return -1;
        }
        bool premulIn = !isMask && first;                 // 首pass预乘
        bool unpremulOut = !isMask && (pi + 1 == passes.size()); // 末pass反预乘
        if (!B->applyResizePass(tex, dst, P.from, P.to, P.vertical ? 1 : 0,
                                premulIn, unpremulOut)) {
            B->destroyTexture(dst);
            B->destroyTexture(tex);
            return 0; // shader后台编译中, 调用方重试
        }
        B->destroyTexture(tex);
        tex = dst;
        curW = outW;
        curH = outH;
        first = false;
    }

    // 回读 (mask: R通道打包回单字节)
    int rc = 1;
    if (isMask) {
        std::vector<uint8_t> rgba((size_t)dw * dh * 4);
        B->readbackTexture(tex, rgba.data(), 0, 0, dw, dh);
        out.resize((size_t)dw * dh);
        for (size_t i = 0; i < (size_t)dw * dh; i++) out[i] = rgba[i * 4];
    } else {
        out.resize((size_t)dw * dh * 4);
        B->readbackTexture(tex, out.data(), 0, 0, dw, dh);
    }
    B->destroyTexture(tex);
    return rc;
}

int editorGpuResizeRGBA(const uint8_t* src, int sw, int sh,
                        int dw, int dh, std::vector<uint8_t>& out) {
    return gpuResizeTextureChain(src, sw, sh, dw, dh, false, out);
}

int editorGpuResizeMask(const uint8_t* src, int sw, int sh,
                        int dw, int dh, std::vector<uint8_t>& out) {
    return gpuResizeTextureChain(src, sw, sh, dw, dh, true, out);
}

std::unique_ptr<Layer> Layer::clone() const {
    auto c = std::make_unique<Layer>(name, w, h);
    std::memcpy(c->pixels.data(), pixels.data(), pixels.size());
    c->eraseMask = eraseMask;
    c->visible = visible; c->opacity = opacity;
    c->blendMode = blendMode; c->offsetX = offsetX; c->offsetY = offsetY;
    c->fccOffX = fccOffX; c->fccOffY = fccOffY;   // (#3046) offset偏移随复制保留
    c->rotation = rotation; c->scaleX = scaleX; c->scaleY = scaleY;
    c->isMaskLayer = isMaskLayer; c->isCurveLayer = isCurveLayer;
    c->isTextMask = isTextMask;
    c->frameDelay = frameDelay;
    c->isAnimationFrame = isAnimationFrame;
    c->frameInterp = frameInterp;
    // (#3067 F5) SMIL参数集随复制保留; frame帧归宿(#2974帧组身份)一并补上
    // (F4遗留: 复制帧图层曾丢帧归宿 → 副本脱离帧组)
    memcpy(c->frameSpline, frameSpline, sizeof c->frameSpline);
    c->frameRepeat = frameRepeat;
    c->frameAdditive = frameAdditive;
    c->frame = frame;
    c->frameMetadata = frameMetadata;   // 复制图层携带帧级元数据
    c->isImported = isImported;         // 复制保留导入标记
    c->page = page;                     // (#2944/#14960) 复制保留页面归宿(名称前缀已含页id)
    c->isTextLayer = isTextLayer;       // (#2947) 文本层身份+可编辑项随复制保留
    c->textItems = textItems;
    c->curveAnchors = curveAnchors;
    c->curveIsRect = curveIsRect;
    c->curveInverted = curveInverted;
    c->isVectorLayer = isVectorLayer;       // (#2820) 矢量图标记随复制保留
    c->curveStyles = curveStyles;
    c->curveOpen = curveOpen;
    c->adjust = adjust;             // 复制图层携带调色参数 (需求#2734-6)
    c->texDirty = true; c->maskTexDirty = hasEraseMask();
    c->dirtyRectValid = false;
    c->maskDirtyRectValid = false;
    // clone(复制图层)产生独立副本 → 分配新histId。
    // (undo/redo不经clone; merge另有显式继承逻辑)
    c->histId = allocLayerHistId();
    c->resetChangeRect(); // 复制内容未变
    return c;
}

// (#2739) 层变换后RT空间覆盖包围盒 — 定义于本文件后部(undo增量保守上界)
static void layerCoverBBox(const Layer* l, float dx, float dy,
                           int rtW, int rtH, int& x0, int& y0, int& x1, int& y1);

// (#2739) 纯GPU合成核心 — 定义于本文件后部(buildLayerRelMVP旁)。
// layers从下到上renderMesh(Normal premul-over / mask层Erase, 含offset/rotation/scale
// MVP)合成到rtW×rtH临时RT → 单次readback+unpremul写出straight RGBA到outRGBA。
// subset非空时仅合成成员(跳过visible检查); orgX/orgY=RT原点的画布坐标(层偏移相对基准)。
// baseTex有效时作为RT铺底(merge系结果层纹理); 无效时clear全透明(画布合成)。
// includeMasks: 蒙版图层参与合成(蒙版合并用, #2750); 默认false=蒙版层不参与输出像素。
static bool editorGpuCompositeCore(const std::vector<std::unique_ptr<Layer>>& layers,
                                   const std::vector<Layer*>* subset,
                                   render::TexHandle baseTex, int rtW, int rtH,
                                   float orgX, float orgY, uint8_t* outRGBA,
                                   bool includeMasks = false);

// ============================================================================
// (#2739) GPU图层合成 — editorGpuCompositeCore单次调用(导出/备份/截图/魔术棒路径)。
// 语义与renderEditorLayers显示路径同数学(所见即所得): 混合模式层按Normal合成、
// 蒙版层不参与输出像素(#2734语义纠正: 蒙版只限编辑范围)、普通层eraseMask不参与、
// pixels为空的GPU后备底图直接用其GPU纹理参与合成。旧CPU逐像素blend路径已删除(#2739红线)。
// ============================================================================
void compositeLayers(const std::vector<std::unique_ptr<Layer>>& layers,
                     int canvasW, int canvasH, uint8_t* outRGBA,
                     const std::vector<Layer*>* subset) {
    // GPU调色后bg->pixels可能不同步, 先回读同步(undo快照/结果层pixels基线正确性)
    editorSyncGpuPixels();
    std::memset(outRGBA, 0, (size_t)canvasW * canvasH * 4);
    if (!editorGpuCompositeCore(layers, subset, render::INVALID_TEX,
                                canvasW, canvasH, 0.f, 0.f, outRGBA))
        dbgPrint("[editor] compositeLayers: GPU合成不可用(后端/RT), 输出保持透明\n");
}

// ============================================================================
// (#2944/#14960) 图层页归宿辅助 — fcc 主体通用能力(不特化 pdf)
// Layer.page = 0-based 页号(>=源文档页数 = 「插入的新页」); 名称前缀 "P{n+1} "
// 与之一致; 编辑显示只显示当前归宿页(选中首页)的图层, visible 不受影响
// (可见性仍是用户写回语义 → 全部页图层照常序列化/写回)。
// ============================================================================
std::string layerPagePrefix(int page) {
    return page >= 0 ? "P" + std::to_string(page + 1) + " " : std::string();
}

int layerPageFromName(const std::string& name) {
    if (name.size() < 3 || name[0] != 'P') return -1;
    size_t k = 1;
    while (k < name.size() && name[k] >= '0' && name[k] <= '9') k++;
    if (k <= 1 || k >= name.size() || name[k] != ' ') return -1;
    int id = std::atoi(name.c_str() + 1) - 1;
    return id >= 0 ? id : -1;
}

std::string layerNameStripPage(const std::string& name) {
    if (layerPageFromName(name) < 0) return name;
    size_t k = 1;
    while (k < name.size() && name[k] >= '0' && name[k] <= '9') k++;
    return name.substr(k + 1);   // 跳过 "P<数字> "
}

// (#15074) 剥全部连续页前缀: 历史双前缀残留("P56 P57 文本", 单层 strip 会维持
// 叠加态) 在重命名路径(setLayerPage/rename/renumber/新建)一律清到底
std::string layerNameStripAllPages(const std::string& name) {
    std::string r = name;
    while (layerPageFromName(r) >= 0) r = layerNameStripPage(r);
    return r;
}

bool layerNameHasPage(const std::string& name, int page) {
    return layerPageFromName(name) == page;
}

void setLayerPage(EditorContext& ctx, Layer* l, int page) {
    if (!l) return;
    int selfIdx = -1;
    for (int i = 0; i < (int)ctx.layers.size(); i++)
        if (ctx.layers[i].get() == l) { selfIdx = i; break; }
    l->page = page;
    std::string want = layerPagePrefix(page) + layerNameStripAllPages(l->name);
    if (want != l->name) l->name = ctx.ensureUniqueName(want, selfIdx);
}

int EditorContext::currentEditPage() const {
    // 规则#14960: 「当前选中的第一个页面」= 最上层(最大下标)选中图层的归宿页;
    // 无有效选中层(其 page>=0) → 活动层 → pdfEditPage
    int bestIdx = -1;
    for (int i : multiSelectIndices)
        if (i >= 0 && i < (int)layers.size() && layers[i] && layers[i]->page >= 0)
            bestIdx = std::max(bestIdx, i);
    if (bestIdx >= 0) return layers[bestIdx]->page;
    if (activeLayerIdx >= 0 && activeLayerIdx < (int)layers.size() &&
        layers[activeLayerIdx] && layers[activeLayerIdx]->page >= 0)
        return layers[activeLayerIdx]->page;
    return pdfEditPage;
}

// (#15073) 页面结构生效: 页归属文档或普通文档已有 page>=0 层(曾启用页面分层)
bool EditorContext::hasPageStructure() const {
    if (pdfEditPage >= 0) return true;
    for (auto& l : layers)
        if (l && l->page >= 0) return true;
    return false;
}

// (#15235风主令) 组级显示状态变更唯一入口: 只改组级集合(不写子层 visible),
// 变化即失效场景纹理与合成缓存 — 旧版组眼睛只改集合不置脏, 场景键检不出
// (图层内容签名不含组态) → "切换组可见性毫无效果"。
void EditorContext::setGroupShown(int key, bool shown) {
    if (key < 0) return;
    const bool wantHidden = !shown;
    if ((groupHidden.count(key) > 0) == wantHidden) return;
    if (wantHidden) groupHidden.insert(key);
    else            groupHidden.erase(key);
    compositeDirty = true;
    markSceneDirtyFull();
    g_viewer.needsUpdate = true;
}

bool EditorContext::toggleGroupShown(int key) {
    const bool shown = groupHidden.count(key) > 0;   // 隐藏态 → 切为显示
    setGroupShown(key, shown);
    return shown;
}

// (#15073/#15184) 显示页切换联动(组级独显): 目标页组显示, 其他页组隐藏(默认
// 独显; 用户手动点亮其他组眼睛=移出 groupHidden, 保持多组同显直到下一次
// 显示页切换重新独显)。只改组级 groupHidden(组键=页号), 不写子层 visible。
void EditorContext::setDisplayPageExclusive(int page) {
    if (page < 0) return;
    std::set<int> all;   // 全部页组键(page>=0 或派生 pdfEditPage)
    for (auto& l : layers) {
        if (!l) continue;
        const int g = l->page >= 0 ? l->page : pdfEditPage;
        if (g >= 0) all.insert(g);
    }
    // (#15184风主令"页面图层默认不可见") 页归属工程: 全部源页(含懒加载未到
    // 的 0 层页)都进入组键空间 — 面板页行眼睛默认只亮当前页, 其余灭(点击
    // 才显示); 普通页面分层工程(无源页数)仍按层页归组
    if (pageMode())
        for (int g = 0; g < pdfSourcePages; g++) all.insert(g);
    for (int g : all) setGroupShown(g, g == page);
}

int EditorContext::allocInsertedPageId() const {
    int m = pdfSourcePages;
    for (auto& l : layers) if (l && l->page >= m) m = l->page + 1;
    return m;   // >= pdfSourcePages → 与真实页号永不重叠(写回据此新建页)
}

// (#15007-3) 全局页重编号: 页归属文档的移动/新增/删除图层后调用(undo/redo
// 恢复后亦调, 自愈锚点链)。按图层栈序(=文档序)把页组连续化:
//  - 真实页(0..pdfSourcePages-1) id/顺序不动(惰性背景/写回签名表引用稳定);
//  - 插入页(>=pdfSourcePages)按栈序首次出现重新连续编号(pdfSourcePages,+1,...),
//    消除删除产生的 id 空洞; 锚表中已无图层的插入页条目随之清除;
//  - 全部图层 page 重映射, 名字 P 前缀按新 id 重建(剥离旧前缀防叠加);
//  - insertedAnchors 整体重建: 每个插入页锚 = 栈序中其后首个真实页 id
//    (无 → lastReal+1, 越界 → -1 末尾)。真实页原序 + 插入页按 id 升序插到
//    锚前(写回布局算法) ⇒ 精确复现栈序文档序(锚=真实页 id, 升序处理时恒已就位);
//  - 幂等: 新 id 全等旧 id 且锚点链一致 → 不写不动(防多余改名/锚重置)。
// (#2952 D3/R4) 全页 want 轻量对账(结构钩子): 每页 sync — want==applied 立即
// 返回(幂等零开销); 有变化页发起 #bgrm(收割时该页文本层自动 rebake)。
// 消费方=renumberPages 各路径尾部(结构/undo/redo 全走该钩子)。
void EditorContext::bgSyncAllPages() {
    if (pdfSourcePages <= 0) return;
    for (int pg = 0; pg < pdfSourcePages; pg++)
        editorTextBgSync(pg, editorPageBgWant(pg));
}

// (#15040/D6) 显示序号命名: 按栈序给页组编 ordinal(首见次序 1..N), 层名前缀
// P{ordinal} — 插入新页(当前编辑页组顶之后, 见 addLayerOnNewPage)后其栈序
// 后方全部页组显示序号顺移+1(如当前页 P3 → 新页 P4、原 P4 组→P5…);
// 内部 l->page(写回布局/惰性背景请求/锚点链引用)不动。幂等: 全部层
// 前缀已=期望 ordinal → 零写。
void EditorContext::renamePagesByOrdinal() {
    std::map<int, int> ordinalOf;   // 页 id → 显示序号(1-based)
    if (pdfSourcePages > 0) {
        // (#15109/#15040) PDF 文档: 前缀固定=页号(id+1, 真实页与插入页同一口径, 与
        // setLayerPage/addLayerOnNewPage 一致, 永不随栈序/懒加载先后漂移)。原按栈序
        // ordinal 编号与 id 口径互相振荡(跨页多选先访问 P70→追加到栈尾→全表改名)
        // =风主#15099"跨页多选/拖动所有id彻底混乱"。
        for (auto& l : layers) {
            if (!l) continue;
            const int p = l->page >= 0 ? l->page : pdfEditPage;
            if (p >= 0 && !ordinalOf.count(p)) ordinalOf[p] = p + 1;
        }
    } else {
        int ord = 0;
        for (auto& l : layers) {
            if (!l) continue;
            int p = l->page >= 0 ? l->page : pdfEditPage;
            if (p < 0 || ordinalOf.count(p)) continue;
            ordinalOf[p] = ++ord;
        }
    }
    bool need = false;
    for (auto& l : layers) {
        if (!l) continue;
        int p = l->page >= 0 ? l->page : pdfEditPage;
        auto o = ordinalOf.find(p);
        if (o == ordinalOf.end()) continue;
        const std::string want = "P" + std::to_string(o->second) + " ";
        if (l->name.compare(0, want.size(), want) != 0) { need = true; break; }
    }
    if (!need) return;
    for (auto& l : layers) {
        if (!l) continue;
        int p = l->page >= 0 ? l->page : pdfEditPage;
        auto o = ordinalOf.find(p);
        if (o == ordinalOf.end()) continue;
        l->name = "P" + std::to_string(o->second) + " " + layerNameStripAllPages(l->name);
    }
    for (int i = 0; i < (int)layers.size(); i++)
        if (layers[i]) layers[i]->name = ensureUniqueName(layers[i]->name, i);
    dbgPrint("[editor] (#15040) 页显示序号重命名: %zu 页组\n", ordinalOf.size());
}

void EditorContext::renumberPages() {
    // (#15073) 页归属文档或已启用页面结构的普通工程(存在 page>=0 层);
    // 普通工程 pdfSourcePages=0 → 全部页组=插入页语义(id 从 0 连续分配)
    if (pdfSourcePages < 0) return;
    // (#2960/#15065) 有层页集差分: 真实页由"有非派生层"变为"无层"(用户删除该页全部
    // 图层)→ 记入 pageFragEmptied, 懒加载不得再从源 PDF 提取回原始内容; 层重新
    // 出现(undo/合并/新建)则撤销标记。结构钩子全覆盖(delete/undo/redo/移动)。
    if (pdfSourcePages > 0) {
        std::set<int> present;
        for (auto& l : layers) {
            if (!l || l->pageBgStratum) continue;
            int p = l->page >= 0 ? l->page : pdfEditPage;
            if (p >= 0 && p < pdfSourcePages) present.insert(p);
        }
        for (int p : pagesPresentPrev) if (!present.count(p)) pageFragEmptied.insert(p);
        std::set<int> revive;   // 迭代中 erase 会使当前迭代器失效 → 先收集再删
        for (int p : pageFragEmptied) if (present.count(p)) revive.insert(p);
        for (int p : revive) pageFragEmptied.erase(p);
        pagesPresentPrev = std::move(present);
    }
    bool anyPage = pdfEditPage >= 0;
    if (!anyPage)
        for (auto& l : layers)
            if (l && l->page >= 0) { anyPage = true; break; }
    if (!anyPage) return;
    std::map<int, int> remap;            // 旧插入页 id → 新 id(栈序首见分配)
    std::map<int, int> newAnchorOfOld;   // 旧插入页 id → 重建锚(真实页 id 或 -1)
    std::vector<int> pending;            // 待定锚的插入页组(旧 id, 首见序)
    int next = pdfSourcePages;
    int lastReal = -1;                   // 栈序中最后见过的真实页
    for (auto& l : layers) {
        if (!l) continue;
        int p = l->page >= 0 ? l->page : pdfEditPage;
        if (p < 0) continue;
        if (p < pdfSourcePages) {        // 真实页组: 结算 pending 组的锚
            for (int old : pending) newAnchorOfOld[old] = p;
            pending.clear();
            lastReal = p;
        } else if (!remap.count(p)) {    // 插入页组首见: 分配新 id
            remap[p] = next++;
            pending.push_back(p);
        }
    }
    for (int old : pending)              // 尾部插入页组: 锚=下一真实页/末尾
        newAnchorOfOld[old] = (lastReal + 1 < pdfSourcePages) ? lastReal + 1 : -1;
    if (remap.empty()) {                 // 无插入页: 清残留锚表即可
        if (!insertedAnchors.empty()) insertedAnchors.clear();
        bgSyncAllPages();   // (#2952 D3/R4) 结构钩子: 全页 want 轻量对账(幂等)
        renamePagesByOrdinal();   // (#15040/D6) 显示序号命名(页组顺序仍可能变)
        return;
    }
    // 幂等检查: id 全等 + 锚点链(键为旧 id, 幂等时新旧 id 相同)一致 → 不动
    bool idSame = true;
    for (auto& kv : remap) if (kv.first != kv.second) { idSame = false; break; }
    if (idSame && newAnchorOfOld.size() == insertedAnchors.size()) {
        bool anchorSame = true;
        for (auto& kv : newAnchorOfOld) {
            auto it = insertedAnchors.find(kv.first);
            if (it == insertedAnchors.end() || it->second != kv.second) {
                anchorSame = false; break;
            }
        }
        if (anchorSame) {
            bgSyncAllPages();   // (#2952 D3/R4) 幂等跳过改名, 结构钩子仍对账
            renamePagesByOrdinal();   // (#15040/D6) id未变但栈序可能变(页组移动)
            return;
        }
    }
    // 锚点重建: 键换新 id(锚=真实页 id/-1 无需映射)
    std::map<int, int> rebuilt;
    for (auto& kv : newAnchorOfOld) rebuilt[remap[kv.first]] = kv.second;
    insertedAnchors = std::move(rebuilt);
    // 图层 page/名字 P 前缀按新 id 重建
    for (auto& l : layers) {
        if (!l) continue;
        int p = l->page >= 0 ? l->page : pdfEditPage;
        auto r = remap.find(p);
        if (r == remap.end()) continue;
        l->page = r->second;
        l->name = layerPagePrefix(r->second) + layerNameStripAllPages(l->name);
    }
    // 同页基名冲突兜底(P 前缀重排后唯一性)
    for (int i = 0; i < (int)layers.size(); i++)
        if (layers[i]) layers[i]->name = ensureUniqueName(layers[i]->name, i);
    renamePagesByOrdinal();   // (#15040/D6) 显示序号命名(栈序 ordinal, 内部 id 不动)
    bgSyncAllPages();   // (#2952 D3/R4) 结构钩子: 重编号后全页 want 对账
    dbgPrint("[editor] (#15007) 页重编号: %zu 插入页连续化, 真实页 %d\n",
             remap.size(), pdfSourcePages);
}

// (#15080-2) 整页组块移动: 该页全部层(须栈内连续段)与紧邻上/下方异页段整体
// 交换(页组作为块移动), 活动层/多选索引随段平移, renumberPages 自动连续化
// 页id+重命名。返回false=已在边界/相邻无其他页段(调用方toast不静默)。
bool EditorContext::movePage(int page, bool up) {
    std::vector<int> idxs;
    for (int i = 0; i < (int)layers.size(); i++) {
        Layer* l = layers[i].get();
        if (!l) continue;
        const int p = l->page >= 0 ? l->page : pdfEditPage;
        if (p == page) idxs.push_back(i);
    }
    if (idxs.empty()) return false;
    const int lo = idxs.front(), hi = idxs.back();
    if (hi - lo + 1 != (int)idxs.size()) {
        dbgPrint("[editor] (#15080) 页段不连续(page=%d), 放弃块移动\n", page);
        return false;   // 页内层与外页穿插: 块移动无定义(先 DragDrop 精细重排)
    }
    const int n = (int)layers.size();
    auto pageOf = [&](int i) -> int {
        Layer* l = layers[i].get();
        return l ? (l->page >= 0 ? l->page : pdfEditPage) : -1;
    };
    // 段旋转: rotate(first=p1s, middle=p2s, last=p2e+1) → [p2..][p1..]。
    // (#15080风主令) 面板页序=文档序(上面页号小, 页行从上到下=P1..P4), 层栈
    // idx大=画布上方但面板下方 — 视觉上移=页序号减小方向=栈内idx更小侧:
    // 与紧邻下方栈段交换, 本页段移到其前; 视觉下移=栈内idx更大侧(与紧邻上方
    // 栈段交换, 本页段移到其后)。
    int p1s = 0, p1e = 0, p2s = 0, p2e = 0;
    if (up) {
        if (lo <= 0) return false;                        // 已是面板最上页(页序1)
        const int np = pageOf(lo - 1);
        if (np < 0 || np == page) return false;           // 下方紧邻非异页段
        p2s = lo; p2e = hi;                               // p2=本页段(旋转后移到前)
        p1e = lo - 1;
        p1s = lo - 1;
        while (p1s - 1 >= 0 && pageOf(p1s - 1) == np) p1s--;
    } else {
        if (hi + 1 >= n) return false;                    // 已是面板最下页
        const int np = pageOf(hi + 1);
        if (np < 0 || np == page) return false;           // 上方紧邻非异页段
        p1s = lo; p1e = hi;                               // p1=本页段(旋转后移到后)
        p2s = hi + 1;
        p2e = hi + 1;
        while (p2e + 1 < n && pageOf(p2e + 1) == np) p2e++;
    }
    std::rotate(layers.begin() + p1s, layers.begin() + p2s, layers.begin() + p2e + 1);
    // 索引重映射(活动层/多选随段平移, 保持页组选中态)
    const int len2 = p2e - p2s + 1;
    auto remap = [&](int i) -> int {
        if (i >= p2s && i <= p2e) return p1s + (i - p2s);
        if (i >= p1s && i <= p1e) return p1s + len2 + (i - p1s);
        return i;
    };
    // 索引修正: 活动层 + 多选集(索引语义)随段平移
    activeLayerIdx = remap(activeLayerIdx);
    if (activeLayerIdx < 0 || activeLayerIdx >= n) activeLayerIdx = n - 1;
    {
        std::set<int> ns;
        for (int i : multiSelectIndices) {
            int r = remap(i);
            if (r >= 0 && r < n) ns.insert(r);
        }
        multiSelectIndices = std::move(ns);
    }
    sanitizeSelection();
    renumberPages();
    markDirty();
    compositeDirty = true;
    markSceneDirtyFull();
    dbgPrint("[editor] (#15080) 整页移动: page=%d %s\n", page, up ? "up" : "down");
    return true;
}

// ============================================================================
// (#2974) 帧图层(动画帧组)管理 — 与页面图层机制同构
// 帧组=frame相同的层集合(栈内连续段, 段序=帧号序); 非帧层(frame<0)=公共背景层,
// 动画模式渲染/播放/导出恒垫底合成(与 FcpAnimPlayer 背景+帧叠加语义一致)。
// ============================================================================
int EditorContext::currentEditFrame() const {
    // 最上层选中图层的帧归宿 → 活动层帧归宿 → animFrameCur(与 currentEditPage 同构)
    for (int i = (int)layers.size() - 1; i >= 0; i--) {
        const Layer* l = layers[i].get();
        if (l && isLayerSelected(i) && l->frame >= 0) return l->frame;
    }
    if (activeLayerIdx >= 0 && activeLayerIdx < (int)layers.size()) {
        const Layer* l = layers[activeLayerIdx].get();
        if (l && l->frame >= 0) return l->frame;
    }
    return animFrameCur;
}

std::vector<int> EditorContext::frameLayerIndices(int frame) const {
    std::vector<int> idxs;
    for (int i = 0; i < (int)layers.size(); i++) {
        const Layer* l = layers[i].get();
        if (l && l->frame == frame) idxs.push_back(i);
    }
    return idxs;
}

int EditorContext::animFrameCount() const {
    int mx = -1;
    for (const auto& l : layers)
        if (l && l->frame > mx) mx = l->frame;
    return mx + 1;   // 帧号连续化后 = 0..mx
}

std::vector<float> EditorContext::animFrameDurations() const {
    // 帧时长=帧组首层(栈序最早)的frameDelay(>0), 缺省1/animFps — 与帧序列
    // 烘焙/导出口径一致(collectLayersAsFrames"帧时长=组首层")
    const int n = animFrameCount();
    const float defDur = 1.f / (animFps > 0 ? (float)animFps : 12.f);
    std::vector<float> d((size_t)std::max(n, 0), defDur);
    std::vector<char> seen((size_t)std::max(n, 0), 0);
    for (const auto& l : layers) {   // 栈序: 每帧组首层先到
        if (!l || l->frame < 0 || l->frame >= n || seen[l->frame]) continue;
        seen[l->frame] = 1;
        if (l->frameDelay > 0.f) d[l->frame] = l->frameDelay;
    }
    return d;
}

void EditorContext::setDisplayFrameExclusive(int frame) {
    if (frame < 0) return;
    animFrameCur = frame;
    // (#15184风主令) 组级独显: 只改 groupHidden(组键=帧号), 不写子层 visible
    // (帧组隐藏=编辑画布整组不渲染; 层visible/动画标记=用户独立状态)。
    // 公共背景层(frame<0)不属任何帧组, 恒显示(同旧语义不动)。
    std::set<int> all;   // 全部帧组键
    for (const auto& l : layers)
        if (l && l->frame >= 0) all.insert(l->frame);
    for (int g : all) setGroupShown(g, g == frame);
}

void EditorContext::renumberFrames() {
    // 按栈序(底部→顶部)把帧组连续化: 帧段(同号连续层)依次重编 0..N-1;
    // 非帧层(frame<0)不参与不动(公共背景层可穿插); 帧组被背景层拆开=拆成两帧
    // (同 renumberPages 的穿插页拆分语义, 用户拖动可再整理)。幂等。
    int next = 0;
    int cur = -1;
    bool changed = false;
    for (auto& l : layers) {
        if (!l || l->frame < 0) { cur = -1; continue; }
        if (cur < 0 || l->frame != cur) { cur = next++; }
        if (l->frame != cur) { l->frame = cur; changed = true; }
    }
    // animFrameCur 随动: 越界收拢
    const int n = animFrameCount();
    if (animFrameCur >= n) animFrameCur = n - 1;
    if (animFrameCur < 0 && n > 0) animFrameCur = 0;
    if (changed) {
        compositeDirty = true;
        markSceneDirtyFull();
    }
}

bool EditorContext::moveFrame(int frame, bool up) {
    if (frame < 0) return false;
    std::vector<int> idxs;
    for (int i = 0; i < (int)layers.size(); i++) {
        Layer* l = layers[i].get();
        if (l && l->frame == frame) idxs.push_back(i);
    }
    if (idxs.empty()) return false;
    const int lo = idxs.front(), hi = idxs.back();
    if (hi - lo + 1 != (int)idxs.size()) {
        dbgPrint("[editor] (#2974) 帧段不连续(frame=%d), 放弃块移动\n", frame);
        return false;
    }
    const int n = (int)layers.size();
    auto frameOf = [&](int i) -> int {
        Layer* l = layers[i].get();
        return l ? l->frame : -1;
    };
    // 段旋转(同 movePage): 面板上移=栈内 idx 更小侧与紧邻段交换。紧邻段=异帧段
    // (另一帧组或公共背景层段均可 — 背景层动画模式渲染恒垫底, 栈内位置不改变
    // 画面, 移动只调时间轴/面板顺序)。
    int p1s = 0, p1e = 0, p2s = 0, p2e = 0;
    if (up) {
        if (lo <= 0) return false;
        const int np = frameOf(lo - 1);
        if (np == frame) return false;           // 下方紧邻同帧段(段不连续已排除)
        p2s = lo; p2e = hi;
        p1e = lo - 1;
        p1s = lo - 1;
        while (p1s - 1 >= 0 && frameOf(p1s - 1) == np) p1s--;
    } else {
        if (hi + 1 >= n) return false;
        const int np = frameOf(hi + 1);
        if (np == frame) return false;
        p1s = lo; p1e = hi;
        p2s = hi + 1;
        p2e = hi + 1;
        while (p2e + 1 < n && frameOf(p2e + 1) == np) p2e++;
    }
    std::rotate(layers.begin() + p1s, layers.begin() + p2s, layers.begin() + p2e + 1);
    const int len2 = p2e - p2s + 1;
    auto remap = [&](int i) -> int {
        if (i >= p2s && i <= p2e) return p1s + (i - p2s);
        if (i >= p1s && i <= p1e) return p1s + len2 + (i - p1s);
        return i;
    };
    activeLayerIdx = remap(activeLayerIdx);
    if (activeLayerIdx < 0 || activeLayerIdx >= n) activeLayerIdx = n - 1;
    {
        std::set<int> ns;
        for (int i : multiSelectIndices) {
            int r = remap(i);
            if (r >= 0 && r < n) ns.insert(r);
        }
        multiSelectIndices = std::move(ns);
    }
    sanitizeSelection();
    renumberFrames();
    markDirty();
    compositeDirty = true;
    markSceneDirtyFull();
    dbgPrint("[editor] (#2974) 整帧移动: frame=%d %s\n", frame, up ? "up" : "down");
    return true;
}

// (#2974风主令#15170/#15172) Ctrl+新建图层(动画模式)=新建帧图层组 — 与页面分层
// addLayerOnNewPage 同构: 新层插入当前帧组上方(栈中组底之后), renumberFrames 按
// 栈序归一为新帧号(当前帧+1, 原后续帧顺移); 独显联动切到新帧。不触碰 page 字段
// (模式切换=改名语义, 两种归宿结构等价)。
// (#3052 S1-继承核心) 有上一帧(cur>=0)时: 新帧组=上一帧组每层按栈序物化副本
// (clone源层数据+新histId+inheritId=源层histId+frame=新帧号+isAnimationFrame+
// 名称ensureUniqueName) — 新帧=完整帧副本且逐层继承上帧(改上帧素材→未修改层
// 跟随; 逐层独立对账故链式天然支持); 无帧(cur<0)保持单层行为。
Layer* EditorContext::addLayerOnNewFrame(const std::string& name, int w, int h) {
    if (w <= 0) w = canvasW;
    if (h <= 0) h = canvasH;
    const int cur = currentEditFrame();
    if (cur >= 0) {
        std::vector<int> grp = frameLayerIndices(cur);   // 栈序(升序)
        if (!grp.empty()) {
            // (#2974风主令#15159-2) 插入点上方帧段号整体+1: renumberFrames 按栈序
            // 连续化时新帧(cur+1)与原上邻帧(原cur+1,已+1)段号不同 → 新层=独立新帧组。
            for (auto& l : layers)
                if (l && l->frame > cur) l->frame += 1;
            const int groupTop = grp.back();   // cur帧组最顶层(最大下标) → 副本插其上方
            int pos = groupTop + 1;
            Layer* first = nullptr;
            for (int si : grp) {
                Layer* src = (si >= 0 && si < (int)layers.size()) ? layers[si].get() : nullptr;
                if (!src) continue;
                auto nl = src->clone();         // 物化副本(内容全量+新histId, 不带frame/继承态)
                nl->inheritId = src->histId;    // 继承源层(快照对0=首sync初始化不拷贝)
                nl->frame = cur + 1;            // 新帧号(下方=cur帧, 上方帧已+1, renumber归一不变)
                nl->isAnimationFrame = true;
                nl->name = ensureUniqueName(src->name, -1);
                if (!first) first = nl.get();
                layers.insert(layers.begin() + pos, std::move(nl));
                pos++;
            }
            if (first) {
                activeLayerIdx = pos - 1;   // 新帧组顶层
                multiSelectIndices.clear();   // 新建即单选新层
                sanitizeSelection();
                renumberFrames();
                const int nfr = layers[activeLayerIdx] ? layers[activeLayerIdx]->frame : -1;
                if (nfr >= 0) setDisplayFrameExclusive(nfr);   // 独显新帧(面板/画布同步切组)
                markDirty();
                compositeDirty = true;
                markSceneDirtyFull();
                dbgPrint("[editor] (#3052) Ctrl新建→继承帧组: 源帧=%d 层数=%zu 新帧=%d 栈位=%d\n",
                         cur, grp.size(), nfr, activeLayerIdx);
                return first;
            }
        }
    }
    // (#2974风主令#15159-2) 插入点上方帧段号整体+1: renumberFrames 按栈序连续化时
    // 新帧(cur+1)与原上邻帧(原cur+1,已+1)段号不同 → 新层=独立新帧组。原版段号
    // 碰撞(新层分得cur+1,原上邻帧同为cur+1)被段合并吞进上邻帧组="在下一帧添加了
    // 子图层"实测铁证。栈序=帧序(每帧renumber归一)故 frame>cur 恒位于插入点上方。
    for (auto& l : layers)
        if (l && l->frame > cur) l->frame += 1;
    int groupTop = -1;   // cur 帧组最顶层(最大下标) → 新层插其上方(页Ctrl新建同口径)
    for (int i = 0; i < (int)layers.size(); i++) {
        auto& l = layers[i];
        if (l && cur >= 0 && l->frame == cur) groupTop = i;
    }
    int pos = groupTop >= 0 ? groupTop + 1
                            : std::min(activeLayerIdx + 1, (int)layers.size());
    auto newLayer = std::make_unique<Layer>(ensureUniqueName(name, -1), w, h);
    newLayer->isAnimationFrame = true;
    newLayer->frame = cur + 1;   // 新帧号(下方=cur帧, 上方帧已+1, renumber归一不变)
    Layer* ptr = newLayer.get();
    layers.insert(layers.begin() + pos, std::move(newLayer));
    activeLayerIdx = pos;
    multiSelectIndices.clear();   // 新建即单选新层
    sanitizeSelection();
    renumberFrames();
    const int nfr = layers[pos] ? layers[pos]->frame : -1;
    if (nfr >= 0) setDisplayFrameExclusive(nfr);   // 独显新帧(面板/画布同步切组)
    markDirty();
    dbgPrint("[editor] (#2974) Ctrl新建→插入新帧 frame=%d 栈位置=%d\n", nfr, pos);
    return ptr;
}

bool layerOnDisplayPage(const EditorContext& ctx, const Layer* l) {
    if (!l || !ctx.pageMode()) return true;
    int cur = ctx.currentEditPage();
    if (cur < 0) return true;
    return l->page >= 0 ? l->page == cur : ctx.pdfEditPage == cur;
}

// (#15235) 组键唯一口径 — 面板分组与画布显示过滤必须同源(旧版两处各自推导:
// 面板 grpKeyOf 按 hasPageStructure, 本谓词按 pageMode, 普通页面分层工程组眼睛
// 写了 groupHidden 却恒 return true = 整组隐藏不生效)。
int EditorContext::groupKeyOf(const Layer& l) const {
    if (animMode) return l.frame;
    return l.page >= 0 ? l.page : pdfEditPage;
}

// (#15184/#15235风主令) 组级显示过滤: 该层所属组(帧号/页号, groupKeyOf 口径)被
// groupHidden 隐藏 → **整组**不参与编辑画布渲染(子图层一律不上屏)。公共背景层
// (组键<0: 动画模式 frame<0 / 无页归属普通层)恒显示。组的点击/选中/独显/眼睛只
// 改组级集合, 不递归改子层 visible — 层 visible 与组显示正交:
// 渲染 = 层visible && 组显示。
bool groupOnDisplay(const EditorContext& ctx, const Layer* l) {
    if (!l) return false;
    const int g = ctx.groupKeyOf(*l);
    if (g < 0) return true;              // 无组归属(公共背景/普通工程层)
    return ctx.groupHidden.count(g) == 0;
}
// (#15106/#15112 严格分层) PDF 对象层**恒自渲染**: 背景层=残底(整页−全部已分层
// 对象), 不再承载任何已分层内容; 层像素=该层对象的 PDFium 分层渲染(#bs stratum,
// 未编辑基线)或自身数据渲染(编辑后)。基线字段仍服务写回未编辑判定与 sig。
bool pdfObjSkipRender(const Layer* l) {
    (void)l;
    return false;
}

// (#2952 R4 单一显示谓词状态机) 会话背景同步(见 editor.h 声明): wantRm=该页被
// 编辑提取项的顶层 TEXT objIndex(升序去重)。与已生效集不同 → 单飞发起
// "#bgrm<page>:<csv>" 请求替换背景(该页原文减去被编辑项); 收割成功才置生效集。
// want==applied → 零请求(画面=背景∪烘焙, 稳定); 同一 want 失败一次即停重试
// (防拖拽逐帧风暴), want 变化则清备忘重来。
void editorTextBgSync(int page, const std::vector<int>& wantRmIn) {
    auto& ctx = g_ctx;
    if (page < 0 || page >= ctx.pdfSourcePages) return;
    std::vector<int> want = wantRmIn;
    std::sort(want.begin(), want.end());
    want.erase(std::unique(want.begin(), want.end()), want.end());
    auto itApplied = ctx.pageBgRmApplied.find(page);
    const std::vector<int> applied =
        itApplied != ctx.pageBgRmApplied.end() ? itApplied->second : std::vector<int>();
    if (want == applied) return;                       // 已一致: 无需请求
    uint64_t sig = 14695986419422450485ULL;
    for (int v : want) { sig ^= (uint64_t)(unsigned)v; sig *= 1099511628211ULL; }
    if (ctx.pageBgRmFailedSig[page] == sig) return;    // 同集已失败: 等 want 变化
    if (ctx.pdfEditSource.empty() || ctx.canvasW <= 0 || ctx.canvasH <= 0) return;
    if (ctx.pageBgReqPage >= 0) return;                // 单飞被占: 下次 rebake 重试
    std::string csv;
    for (size_t i = 0; i < want.size(); i++) { if (i) csv += ","; csv += std::to_string(want[i]); }
    std::string req = ctx.pdfEditSource + "#bgrm" + std::to_string(page) + ":" + csv;
    ctx.pageBgReqPage = page;
    ctx.pageBgReqTextless = true;   // 去文字版: 收割须替换既有背景层
    ctx.pageBgReqRm = std::move(want);
    ctx.pageBgResult.clear();
    ctx.pageBgDone.store(false);
    ctx.pageBgThread = std::thread([req, page, &ctx]() {
        char* res = PluginHost::instance().makeEditProjectForPath(req.c_str());
        std::string out;
        if (res) { out = res; free(res); }
        ctx.pageBgResult = out;                 // 先写
        ctx.pageBgDone.store(true);             // 后置(收割方据此读)
    });
    ctx.pageBgFailed.erase(page);   // (#2952) 会话请求覆盖"无背景"失败备忘(页可恢复)
    dbgPrint("[editor] (#2952) 会话背景删除集请求: P%d rm=%s\n", page + 1, csv.c_str());
}

// (#15106) 该页背景残底删除集(=缓存的 want; 空集返回 nullptr): 文本烘焙据此把被
// 剥出背景的对象项全部自渲染。背景尚未收割也照此烘焙(层=权威, 不留文字空洞)。
const std::vector<int>* editorTextBgApplied(int page) {
    auto& ctx = g_ctx;
    auto it = ctx.pageBgResidual.find(page);
    return it != ctx.pageBgResidual.end() && !it->second.empty() ? &it->second : nullptr;
}

// (#15106 严格分层) 背景=残底: 删除集 = 载入基线 ∪ 该页现有图层携带的全部对象序
// (文本项 srcRuns.objIndex ∪ 对象层 pdfObjIdx), 与可见性/编辑态无关 — 已分层的
// 内容一律不在背景里, 由各自图层渲染(页面图层与文件内部该页分层数据一一对应)。
// 结果缓存 pageBgResidual 供文本烘焙共用; 已删除项仍留在基线中(背景不得带回原文)。
std::vector<int> editorPageBgWant(int page) {
    auto& ctx = g_ctx;
    std::set<int> s;
    auto itB = ctx.pageBgObjBaseline.find(page);
    if (itB != ctx.pageBgObjBaseline.end())
        for (int v : itB->second) if (v >= 0) s.insert(v);
    for (const auto& ly : ctx.layers) {
        if (!ly || ly->page != page || ly->pageBgStratum) continue;
        if (ly->isTextLayer) {
            for (const auto& it : ly->textItems)
                for (const auto& r : it.srcRuns)
                    if (r.objIndex >= 0) s.insert(r.objIndex);
        } else {
            for (int v : ly->pdfObjIdx) if (v >= 0) s.insert(v);
        }
    }
    std::vector<int> want(s.begin(), s.end());   // set 已升序去重
    ctx.pageBgResidual[page] = want;
    return want;
}

// (#2952 D3/R4) 页级重同步: 统一 want 源 → editorTextBgSync + 该页全部文本层
// rebake(烘焙集含 bgApplied 过渡谓词) + 场景失效。结构/可见性钩子入口
// (layer.set/remove/add/duplicate/merge/undo/redo/眼睛 toggle 后调受影响页)。
void editorPageBgResync(int page) {
    auto& ctx = g_ctx;
    if (page < 0 || page >= ctx.pdfSourcePages) return;
    editorTextBgSync(page, editorPageBgWant(page));
    for (const auto& ly : ctx.layers) {
        if (!ly || !ly->isTextLayer || ly->page != page) continue;
        if (ly->textItems.empty() && ly->pixels.empty()) continue;
        editorTextRebakeLayer(ly.get());
    }
    ctx.markDirty();
    ctx.compositeDirty = true;
    ctx.markSceneDirtyFull();
    g_viewer.needsUpdate = true;
}

// (#2952 D1 聚焦预取) 点击文本项聚焦 → 后台预渲染"该项被编辑后"的 #bgrm PNG
// 到插件缓存(结果丢弃; 插件缓存按 rm 签名命名幂等)。首个键击 editorTextBgSync
// 发起同集请求时命中缓存 → 收割即时, 瞬态双叠窗口≈0。
void editorTextBgPrefetch(int page, const std::vector<int>& addRm) {
    auto& ctx = g_ctx;
    if (page < 0 || page >= ctx.pdfSourcePages || ctx.pdfEditSource.empty()) return;
    // (#15106 严格分层) 背景恒为残底(删除集=全部已分层对象, 与编辑项无关), 该 PNG
    // 已由 pollPageBackground/editorTextBgSync 请求并缓存 → 无需按项预取。
    (void)addRm;
    return;
}

// (#15065) 主动发起惰性页背景渲染请求(页行点击无层页: "需要显示时才加载")。
// pollPageBackground 只自动请求当前显示页 — 无层页无法成为显示页(鸡生蛋),
// 页行点击时主动请求; 收割建层后由 ctx.pendingDisplayPage 完成显示页切换。
static bool pageHasBackgroundLayer(const EditorContext& ctx, int page);   // 定义在后(惰性背景段)
void editorRequestPageBackground(EditorContext& ctx, int page) {
    if (page < 0 || page >= ctx.pdfSourcePages) return;
    if (ctx.pageBgReqPage >= 0) return;                  // 单飞被占: pendingDisplayPage 帧轮询兜底
    if (ctx.pageBgFailed.find(page) != ctx.pageBgFailed.end()) return;   // 失败备忘(防重试风暴)
    if (pageHasBackgroundLayer(ctx, page)) return;       // 背景层已在
    if (ctx.pdfEditSource.empty() || ctx.canvasW <= 0 || ctx.canvasH <= 0) return;
    std::string req;
    // (#15106 严格分层) 恒按残底删除集请求: 背景=整页−该页全部已分层对象;
    // 该页无可分层对象时才用 #bg 整页(无层可重复)。图层增量并入后 want 变化,
    // bgSyncAllPages/editorTextBgSync 自动改发 #bgrm 替换背景。
    std::vector<int> want = editorPageBgWant(page);
    if (!want.empty()) {
        std::string csv;
        for (size_t i = 0; i < want.size(); i++) {
            if (i) csv += ",";
            csv += std::to_string(want[i]);
        }
        req = ctx.pdfEditSource + "#bgrm" + std::to_string(page) + ":" + csv;
        ctx.pageBgReqRm = std::move(want);
    } else {
        req = ctx.pdfEditSource + "#bg" + std::to_string(page);
        ctx.pageBgReqRm.clear();
    }
    ctx.pageBgReqPage = page;
    ctx.pageBgReqTextless = !ctx.pageBgReqRm.empty();   // 残底版: 收割须替换既有背景层
    ctx.pageBgResult.clear();
    ctx.pageBgDone.store(false);
    ctx.pageBgThread = std::thread([req, page, &ctx]() {
        char* res = PluginHost::instance().makeEditProjectForPath(req.c_str());
        std::string out;
        if (res) { out = res; free(res); }
        ctx.pageBgResult = out;                 // 先写
        ctx.pageBgDone.store(true);             // 后置(收割方据此读)
    });
    dbgPrint("[editor] (#15065) 页行点击惰性背景请求: P%d\n", page + 1);
}

// (#14960 规则5·惰性资源) 非显示页图层不保留显示期 GPU/CPU 资源: 全页工程
// (PDF 72页=数百层)若每层都光栅化+上传, 逐帧 LRU 抖动会制造无界分配风暴。
// 释放后内容仍完整(pixels/curveAnchors/curveStyles 是数据源), 重新成为显示
// 页时由 uploadTexture/uploadMaskTexture/ensureLayer*VectorTexture 幂等重建。
void layerReleaseDisplayResources(Layer* l) {
    if (!l) return;
    auto* B = render::g_backend;
    if (B) {
        if (l->texHandle) { B->destroyTexture((render::TexHandle)l->texHandle); l->texHandle = 0; }
        if (l->maskTexHandle) { B->destroyTexture((render::TexHandle)l->maskTexHandle); l->maskTexHandle = 0; }
        // vectorTexHandle 由本层持有(保存口径RT), ensureLayerVectorTexture 重建
        if (l->vectorTexHandle) { B->destroyTexture((render::TexHandle)l->vectorTexHandle); l->vectorTexHandle = 0; }
    }
    // vectorDispTexHandle = #2878 进程级共享缓存弱引用 → 只断引用, 不销毁
    l->vectorDispTexHandle = 0; l->vectorDispTexW = 0; l->vectorDispTexH = 0;
    l->vectorDispSig = 0;
    l->vectorTexW = 0; l->vectorTexH = 0; l->vectorSig = 0;
    // eraseMask(CPU副本)由锚点重建; 清空后在飞异步回读按尺寸不符自动丢弃
    if (!l->eraseMask.empty()) std::vector<uint8_t>().swap(l->eraseMask);
    l->maskVecSig = 0;
    l->maskTexDirty = true;
    l->maskDirtyRectValid = false;
    l->texDirty = true;   // 再次显示时全量上传
    // (#15112 stratum) 分层渲染像素与纹理随页释放(派生数据, 切回由管线重请求)
    if (l->stratumTex) { B->destroyTexture((render::TexHandle)l->stratumTex); l->stratumTex = 0; }
    if (!l->stratumRgba.empty()) std::vector<uint8_t>().swap(l->stratumRgba);
    l->stratumTexDirty = false;
    // (#15112修) 像素不在位=内容签名失效 + 摘除已申请表条目 — 切回显示页时
    // editorStratumSync 重新入队(插件磁盘缓存按 keep 签名命中, 快路径);
    // 否则 applied==sig 恒跳过 → stratum 永不回填=该层未编辑文本消失。
    l->stratumContentSig = 0;
    // (#2983-R6) 派生集合同步复位(pristine/已载集/洞状态)
    std::vector<uint8_t>().swap(l->stratumPristine);
    std::vector<int>().swap(l->stratumKeepLoaded);
    l->stratumHoledSig = 0;
    l->stratumW = l->stratumH = 0;   // (#2983-R11) 渲染尺寸随释放复位
    g_ctx.stratumApplied.erase(l->histId);
}

// (#2944) 全层路径用完即弃: 备份/保存/预览合成等遍历全部图层的操作结束后,
// 释放非当前显示页图层刚建立的画布矢量RT与mask副本 → 静止驻留量=当前页层数,
// 与文档页数解耦(画布更大时同样成立); 重新成为显示页时按需幂等重建。
// (#15073/#15106/#15184) 多组同显: 释放范围=无显示意义(组隐藏或层不可见)的
// 非显示页(组显示的可见层所在页正在渲染/合成, 释放会造成逐帧"上传→释放"抖动)。
static void releaseNonDisplayLayers(EditorContext& ctx) {
    if (!ctx.pageMode()) return;
    int rel = 0;
    for (auto& l : ctx.layers) {
        if (!l || layerOnDisplayPage(ctx, l.get()) ||
            (l->visible && groupOnDisplay(ctx, l.get()))) continue;
        layerReleaseDisplayResources(l.get());
        rel++;
    }
    if (rel > 0) dbgPrint("[editor] (#2944) 全层路径收尾: 释放%d层非显示资源\n", rel);
}

// ============================================================ (#2944) 惰性页背景
// 全页工程仅入口页即时渲染背景位图, 其余页显示时向插件请求渲染(透明底 bg,
// 仅非矢量内容)→解码建 "P{N+1} PDF 背景" 层。派生数据: 切走清 pixels(fcp
// 保存对空像素层自动跳过 → .fcc 不含惰性背景); 失败页备忘防重试风暴。
static bool editorReadFileBytesUtf8(const std::string& path, std::vector<uint8_t>& out) {
    out.clear();
#ifdef _WIN32
    std::wstring w;
    w.resize((size_t)MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0) - 1);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, w.data(), (int)w.size() + 1);
    FILE* f = fcc::wfopen(w.c_str(), L"rb");
#else
    FILE* f = fcc::fileOpen(path.c_str(), "rb");
#endif
    if (!f) return false;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    fclose(f);
    return !out.empty();
}

// RGBA 双线性拉伸(透明底 bg 对齐画布; 与曲线层归一化口径一致)
static void resizeRgbaBilinear(const std::vector<uint8_t>& src, int sw, int sh,
                               std::vector<uint8_t>& dst, int dw, int dh) {
    dst.assign((size_t)dw * dh * 4, 0);
    for (int y = 0; y < dh; y++) {
        double fy = (dh <= 1) ? 0.0 : (double)y * (sh - 1) / (dh - 1);
        int y0 = (int)fy;
        int y1 = std::min(y0 + 1, sh - 1);
        double ty = fy - y0;
        for (int x = 0; x < dw; x++) {
            double fx = (dw <= 1) ? 0.0 : (double)x * (sw - 1) / (dw - 1);
            int x0 = (int)fx;
            int x1 = std::min(x0 + 1, sw - 1);
            double tx = fx - x0;
            for (int c = 0; c < 4; c++) {
                double v =
                    (1.0 - ty) * ((1.0 - tx) * (double)src[((size_t)y0 * sw + x0) * 4 + c] +
                                          tx * (double)src[((size_t)y0 * sw + x1) * 4 + c]) +
                    ty * ((1.0 - tx) * (double)src[((size_t)y1 * sw + x0) * 4 + c] +
                                tx * (double)src[((size_t)y1 * sw + x1) * 4 + c]);
                dst[((size_t)y * dw + x) * 4 + c] = (uint8_t)(v + 0.5);
            }
        }
    }
}

// 该页是否已有背景层: 惰性层(pageBgStratum, 含工程带入打标)须像素在位才算
// (空=pending, 触发惰性渲染补齐) — 仅名字匹配不算(bridge 提取的空壳槽层
// 名字恒匹配, 若不看像素会短路惰性请求 → 背景永不补齐)
// (#15040/D6) 名字匹配放宽为 name contains "PDF 背景"(页过滤 l->page==page
// 已先行): 显示序号 ordinal 命名后 P 前缀不再等于 page+1
static bool pageHasBackgroundLayer(const EditorContext& ctx, int page) {
    for (const auto& l : ctx.layers) {
        if (!l || l->page != page) continue;
        if (l->pageBgStratum) return !l->pixels.empty();
        if (l->name.find("PDF 背景") != std::string::npos)
            return !l->pixels.empty();   // 工程带入层同样须像素在位
    }
    return false;
}

// 文档切换/重载: 取消在飞请求(线程 join)+清失败备忘(新文档页号语义重置)
static void cancelPageBgRequest(EditorContext& ctx) {
    if (ctx.pageBgPrefetchThread.joinable()) {   // (#2952 D1) 预取线程收割
        ctx.pageBgPrefetchThread.join();
        ctx.pageBgPrefetchDone.store(false);
    }
    if (ctx.pageBgReqPage >= 0) {
        if (ctx.pageBgThread.joinable()) ctx.pageBgThread.join();
        ctx.pageBgReqPage = -1;
        ctx.pageBgReqTextless = false;   // (#2951) 在飞标记随请求作废
        ctx.pageBgReqRm.clear();         // (#2952) 在飞删除集随请求作废
        ctx.pageBgResult.clear();
        ctx.pageBgDone.store(false);
    }
    ctx.pageBgFailed.clear();
}

static void pollPageBackground(EditorContext& ctx) {
    if (!ctx.pageMode()) return;
    // ---- 收割完成的请求(线程先写结果后置 done; 渲染循环仅上传显示页层 →
    // 非显示层清 pixels 无上传竞态) ----
    if (ctx.pageBgReqPage >= 0 && ctx.pageBgDone.load()) {
        if (ctx.pageBgThread.joinable()) ctx.pageBgThread.join();
        int page = ctx.pageBgReqPage;
        std::string png = std::move(ctx.pageBgResult);
        ctx.pageBgResult.clear();
        ctx.pageBgReqPage = -1;
        ctx.pageBgDone.store(false);
        bool textless = ctx.pageBgReqTextless;   // (#2951/#2952) 收割去文字版(#bgnt/#bgrm)
        ctx.pageBgReqTextless = false;
        std::vector<int> reqRm = std::move(ctx.pageBgReqRm);   // (#2952) 请求删除集
        ctx.pageBgReqRm.clear();
        uint64_t rmSig = 14695986419422450485ULL;
        for (int v : reqRm) { rmSig ^= (uint64_t)(unsigned)v; rmSig *= 1099511628211ULL; }
        if (png.empty()) {
            ctx.pageBgFailed.insert(page);   // 插件渲染失败 → 备忘防重试风暴
            if (textless) ctx.pageBgRmFailedSig[page] = rmSig;   // (#2952) 同集不再重试
            dbgPrint("[editor] (#2944) 惰性背景渲染失败: P%d\n", page + 1);
        } else if (ctx.canvasW <= 0 || ctx.canvasH <= 0 ||
                   (!textless && pageHasBackgroundLayer(ctx, page))) {
            // 画布失效 / 常规请求且该页已建层 → 丢弃(缓存目录 PNG 幂等复用)
        } else {
            std::vector<uint8_t> fdata;
            int lw = 0, lh = 0;
            std::vector<uint8_t> rgba;
            if (editorReadFileBytesUtf8(png, fdata) &&
                fcp::decodeLayerRGBA(fdata.data(), fdata.size(), lw, lh, rgba) &&
                lw > 0 && lh > 0) {
                // 复用已清空的旧惰性层(切走释放 pixels 后切回), 否则新建
                // (#15040/D6) 名字匹配放宽 contains(页过滤先行, ordinal 命名)
                Layer* reuse = nullptr;
                for (auto& l : ctx.layers) {
                    if (!l || l->page != page) continue;
                    bool isBg = l->pageBgStratum ||
                                (l->name.find("PDF 背景") != std::string::npos);
                    // (#2951) 去文字版请求: 既有背景层(像素非空)整体替换;
                    // 常规请求: 仅复用切走清空后的空惰性层
                    if (isBg && (textless || l->pixels.empty())) { reuse = l.get(); break; }
                }
                if (reuse) {
                    reuse->w = ctx.canvasW;
                    reuse->h = ctx.canvasH;
                    if (lw == ctx.canvasW && lh == ctx.canvasH) {
                        // 整体替换(assign: 覆盖既有内容并重分配, 去文字版生效的关键)
                        reuse->pixels.assign(rgba.begin(), rgba.end());
                    } else {
                        resizeRgbaBilinear(rgba, lw, lh, reuse->pixels, ctx.canvasW, ctx.canvasH);
                    }
                    reuse->texDirty = true;
                    reuse->dirtyRectValid = false;
                    reuse->markFullChange();
                    ctx.compositeDirty = true;
                    ctx.markSceneDirtyFull();
                    g_viewer.needsUpdate = true;
                    if (textless) ctx.pageBgRmApplied[page] = reqRm;   // (#2952) 删除集生效
                    dbgPrint("[editor] (#%s) %s背景回填: P%d %dx%d\n",
                             textless ? "2952" : "2944", textless ? "去文字" : "惰性",
                             page + 1, lw, lh);
                } else {
                    std::string nm = ctx.ensureUniqueName(
                        "P" + std::to_string(page + 1) + " PDF 背景", -1);
                    auto l = std::make_unique<Layer>(nm, ctx.canvasW, ctx.canvasH);
                    if (lw == ctx.canvasW && lh == ctx.canvasH)
                        std::memcpy(l->pixels.data(), rgba.data(), rgba.size());
                    else
                        resizeRgbaBilinear(rgba, lw, lh, l->pixels, ctx.canvasW, ctx.canvasH);
                    l->page = page;
                    l->pageBgStratum = true;
                    l->texDirty = true;
                    // (#15112) 插入页组最底: 残底=不透明白底, 全部对象层在其上
                    // (无该页组→按页序插到更大页号组之前)
                    int pos = (int)ctx.layers.size();
                    for (int i = 0; i < (int)ctx.layers.size(); i++) {
                        const Layer* ly = ctx.layers[i].get();
                        if (!ly || ly->page != page) continue;
                        pos = i;   // 组首
                        break;
                    }
                    if (pos == (int)ctx.layers.size())
                        for (int i = 0; i < (int)ctx.layers.size(); i++) {
                            const Layer* ly = ctx.layers[i].get();
                            if (ly && ly->page > page) { pos = i; break; }
                        }
                    // (#15099-5/#15109) 该页原有层若已全部选中(整页/区间选中在先)→
                    // 新建的派生背景层同样入选中集, 消除"页面选中但背景行未选中"遗漏
                    bool pageAllSel = false, pageHad = false;
                    for (int i = 0; i < (int)ctx.layers.size(); i++) {
                        const Layer* ly = ctx.layers[i].get();
                        if (!ly || ly->page != page) continue;
                        if (!pageHad) { pageHad = true; pageAllSel = true; }
                        if (!ctx.multiSelectIndices.count(i)) pageAllSel = false;
                    }
                    ctx.layers.insert(ctx.layers.begin() + pos, std::move(l));
                    if (ctx.activeLayerIdx >= pos) ctx.activeLayerIdx++;
                    {   // set 元素不可变 → 重建映射(idx>=pos 整体 +1)
                        std::set<int> nsel;
                        for (int idx : ctx.multiSelectIndices)
                            nsel.insert(idx >= pos ? idx + 1 : idx);
                        if (pageAllSel) nsel.insert(pos);   // 派生层继承整页选中
                        ctx.multiSelectIndices = std::move(nsel);
                    }
                    ctx.compositeDirty = true;
                    ctx.sceneValid = false;
                    ctx.markSceneDirtyFull();
                    g_viewer.needsUpdate = true;
                    if (textless) ctx.pageBgRmApplied[page] = reqRm;   // (#2952) 删除集生效
                    dbgPrint("[editor] (#2944) 惰性背景建层: P%d %dx%d @%d\n",
                             page + 1, lw, lh, pos);
                }
                // (#2952 D3/R4) 去文字版收割成功: 该页文本层 rebake — 烘焙集与
                // 新背景对齐(bgApplied 内过渡项停烘焙, 恒等式即时成立无残帧)
                if (textless) {
                    for (auto& ly : ctx.layers) {
                        if (!ly || !ly->isTextLayer || ly->page != page) continue;
                        if (!ly->textItems.empty()) editorTextRebakeLayer(ly.get());
                    }
                }
            } else {
                ctx.pageBgFailed.insert(page);   // PNG 解码失败 → 备忘
            }
        }
    }
    // ---- 当前显示页缺背景且无在飞请求/失败备忘 → 后台发起(单飞) ----
    if (ctx.pageBgReqPage < 0 && !ctx.pdfEditSource.empty() &&
        ctx.canvasW > 0 && ctx.canvasH > 0) {
        int dp = ctx.currentEditPage();
        // (#15106) 残底兜底: 显示页残底集与已生效背景不一致(结构钩子曾被单飞占用/
        // 增量图层并入后 want 变化) → 补发 #bgrm 替换, 背景恒=整页−已分层对象
        if (dp >= 0 && dp < ctx.pdfSourcePages) {
            auto itRes = ctx.pageBgResidual.find(dp);
            if (itRes != ctx.pageBgResidual.end() && !itRes->second.empty())
                editorTextBgSync(dp, itRes->second);
        }
        if (ctx.pageBgReqPage < 0 && dp >= 0 && dp < ctx.pdfSourcePages &&
            ctx.pageBgFailed.find(dp) == ctx.pageBgFailed.end() &&
            !pageHasBackgroundLayer(ctx, dp)) {
            // (#15106) 恒按该页残底删除集(缓存)请求; 该页无分层对象才整页 #bg
            std::string req;
            auto resIt = ctx.pageBgResidual.find(dp);
            if (resIt != ctx.pageBgResidual.end() && !resIt->second.empty()) {
                std::string csv;
                for (size_t i = 0; i < resIt->second.size(); i++) {
                    if (i) csv += ",";
                    csv += std::to_string(resIt->second[i]);
                }
                req = ctx.pdfEditSource + "#bgrm" + std::to_string(dp) + ":" + csv;
                ctx.pageBgReqRm = resIt->second;
            } else {
                req = ctx.pdfEditSource + "#bg" + std::to_string(dp);
                ctx.pageBgReqRm.clear();
            }
            ctx.pageBgReqPage = dp;
            ctx.pageBgReqTextless = !ctx.pageBgReqRm.empty();
            ctx.pageBgResult.clear();
            ctx.pageBgDone.store(false);
            ctx.pageBgThread = std::thread([req, dp, &ctx]() {
                char* res = PluginHost::instance().makeEditProjectForPath(req.c_str());
                std::string out;
                if (res) { out = res; free(res); }
                ctx.pageBgResult = out;                 // 先写
                ctx.pageBgDone.store(true);             // 后置(收割方据此读)
            });
            dbgPrint("[editor] (#2944) 惰性背景请求: P%d\n", dp + 1);
        }
    }
}

// ============================================================ (#15106/#15112 stratum)
// 对象层分层渲染: 每个 PDF 对象层的像素 = 插件 #bs<page>:<keepCsv> 渲染(该层未
// 偏离基线对象集, 画布尺寸透明底 PNG) → 与整页渲染逐像素同源; 偏离基线对象由
// 层自身数据路径渲染。背景恒残底(#bgrm=全部已分层对象集), 合成画面=残底∪Σ层
// =整页渲染(#15106严格一一对应 + #15108与看图一致)。
// 像素为派生资源(stratumRgba/stratumTex): 不序列化、切页释放、切回重请求。

static uint64_t stratumKeepSig(const std::vector<int>& keep) {
    uint64_t sig = 14695986419422450485ULL;
    for (int v : keep) { sig ^= (uint64_t)(unsigned)v; sig *= 1099511628211ULL; }
    return sig;
}

// (#2983-R11) 编辑视图缩放档: 显示需求(画布×viewScale)超画布 → 量化档 M
// (256 步进, [画布长边, 8192]); viewScale≤1.05 → 0(画布档, 旧缓存兼容)。
// stratum 请求拼 "@M"(插件按 M 矢量重光栅化), 纹理按 M 尺寸 — 编辑模式
// 无极放大保持清晰(风主#15260)。sig 并入 M: 档变化=视为不新鲜=重请求。
static int editorStratumZoomM(const EditorContext& ctx) {
    if (ctx.viewScale <= 1.05f || ctx.canvasW <= 0 || ctx.canvasH <= 0) return 0;
    const int canv = std::max(ctx.canvasW, ctx.canvasH);
    int m = (int)((float)canv * ctx.viewScale + 255) / 256 * 256;
    if (m < canv) m = canv;
    if (m > 8192) m = 8192;
    return m;
}
static uint64_t stratumKeepSigM(const std::vector<int>& keep, int M) {
    uint64_t sig = stratumKeepSig(keep);
    if (M > 0) sig ^= (uint64_t)M * 0x9E3779B97F4A7C15ULL;
    return sig;
}

// 单层的未偏离基线对象集(stratum keep): 层携带对象 − 已偏离基线对象。
//   文本项: !textItemInkUnedited → 剔除该项 srcRuns.objIndex(bake 画已编辑项);
//   图像/矢量层: 整体偏离(像素编辑/摆放/矢量签名) → 空(全层走数据渲染)。
static void layerStratumKeep(const Layer& l, std::vector<int>& keep) {
    keep.clear();
    if (l.pageBgStratum) return;
    if (l.isTextLayer) {
        for (const auto& it : l.textItems) {
            if (!fccedit::textItemInkUnedited(it)) continue;   // (#2983-R8) 渲染墨迹口径
            for (const auto& r : it.srcRuns)
                if (r.objIndex >= 0) keep.push_back(r.objIndex);
        }
    } else if (l.pdfObjLayer) {
        bool deviated = false;
        if (l.pdfImage)
            deviated = l.pdfImgEdited ||
                       std::abs(l.offsetX - l.pdfImgBaseOffX) >= 0.5 ||
                       std::abs(l.offsetY - l.pdfImgBaseOffY) >= 0.5 ||
                       std::abs(l.scaleX - l.pdfImgBaseScaleX) >= 1e-4 ||
                       std::abs(l.scaleY - l.pdfImgBaseScaleY) >= 1e-4 ||
                       std::abs(l.rotation - l.pdfImgBaseRot) >= 1e-4;
        else if (l.isCurveLayer && l.isVectorLayer)
            deviated = layerVectorSignature(l) != l.pdfCurveBaseSig;
        if (!deviated)
            for (int v : l.pdfObjIdx)
                if (v >= 0) keep.push_back(v);
    }
    std::sort(keep.begin(), keep.end());
    keep.erase(std::unique(keep.begin(), keep.end()), keep.end());
}

// 该层参与分层渲染(载入自工程的 PDF 对象层/文本层; 派生背景槽层除外)
static bool layerIsStratumTarget(const Layer& l) {
    return (l.pdfObjLayer || l.isTextLayer) && !l.pageBgStratum;
}

// (#15112修/#2983-R6) stratum 像素可用性: 原样在位(contentSig==当前keepSig且未挖洞),
// 或已按当前 keep sig 从 pristine 挖洞重建(子集容差: keep 收缩=编辑项剔除, 其旧墨
// 已挖除+新文本烘焙叠加, 其余未编辑项仍由逐位一致的分层像素承载)。不新鲜(在途/
// 已释放/失败/keep增集超容差) → 数据路径兜底(文本=全量烘焙), 内容恒可见无双叠。
static bool layerStratumFresh(const Layer& l) {
    if (l.stratumContentSig == 0 || l.stratumRgba.empty()) return false;
    std::vector<int> keep;
    layerStratumKeep(l, keep);
    // (#2983-R13) 新鲜度=内容口径(keep 集 sig), M 档不参与: M 只是像素画质档,
    // 档变化(视图缩放/UI 布局稳定期/截屏渲染帧的 viewScale 跳变)期间旧档 stratum
    // 继续显示(放大采样略糊/缩小更清), 后台档升级收割后替换。旧实现把 M 并入
    // sig → 档抖动=不新鲜=全量 GDI 烘焙整层 → 文字字形在 PDFium↔GDI 间反复跳变
    // = 风主#15187 "编辑/拖动重影(双重渲染)"回归根因。
    const uint64_t sig = stratumKeepSig(keep);
    // holedSig==sig 优先: 已按当前 keep 从 pristine 重建(含撤销后 keep 回涨=还原无洞)
    if (l.stratumHoledSig == sig) return true;
    return sig == l.stratumContentSig;   // 原样在位(未挖洞)
}

// (#2983-R6/R8) 从 pristine 快照重建挖洞 stratum: 本层已编辑且旧对象在已载集中的项,
// 其**自身墨迹**清零(旧墨消失), 编辑项新文本由 bakeTextItems 叠加承载。每次 keep
// sig 变化全量重建 → 撤销项自动还原(不再被洞遮没), 无逐帧累积误差。
// (#2983-R8) 挖洞口径 = 该项原文的宿主墨迹掩码(3x3邻域), 而非原矩形框: 提取项
// bbox 在密集段落中相互交叠, 矩形挖洞会误伤相邻项笔画(半擦除=观感"文字大小异常
// 变化/渲染重影", 收割跳回=全层闪烁) — 掩码只清该项自己的墨。
static void stratumReholeFromPristine(Layer& l, EditorContext& ctx, uint64_t sig) {
    if (l.stratumPristine.size() != l.stratumRgba.size())
        l.stratumPristine = l.stratumRgba;
    l.stratumRgba = l.stratumPristine;
    // (#2983-R11) 挖洞坐标系=层 stratum 实际尺寸(@M 档=M 尺寸, 坐标归一化×M;
    // 掩码烘焙按同尺寸 → 墨迹掩码与像素坐标一致)
    const int W = l.stratumW > 0 ? l.stratumW : ctx.canvasW;
    const int H = l.stratumH > 0 ? l.stratumH : ctx.canvasH;
    if (W <= 0 || H <= 0) { l.stratumHoledSig = sig; l.stratumTexDirty = true; return; }
    static std::vector<uint8_t> s_holeMask;   // 复用(bakeTextItems 内部先 memset 清零)
    if (s_holeMask.size() != (size_t)W * H * 4)
        s_holeMask.assign((size_t)W * H * 4, 0);
    for (const auto& it : l.textItems) {
        if (it.srcRuns.empty() || fccedit::textItemInkUnedited(it)) continue;   // (#2983-R8) 墨迹口径
        bool inLoaded = false;
        for (const auto& r : it.srcRuns)
            if (std::find(l.stratumKeepLoaded.begin(), l.stratumKeepLoaded.end(),
                          r.objIndex) != l.stratumKeepLoaded.end()) { inLoaded = true; break; }
        if (!inLoaded) continue;   // 旧墨不在已载 stratum(本就不画): 无需洞
        // 该项原文墨迹掩码: 提取基线(原框/原文/原字号/原锚)烘焙一次
        {
            std::vector<fccedit::TextItem> tmp(1, it);
            tmp[0].x = it.srcX0; tmp[0].y = it.srcY0;
            tmp[0].w = it.srcW0; tmp[0].h = it.srcH0;
            tmp[0].text = it.baseText;        // 提取基线文本(=pristine 里的旧墨)
            tmp[0].originHash = 0;            // 强制烘焙(未编辑态会被 bakeTextItems 跳过)
            fccedit::bakeTextItems(tmp, s_holeMask.data(), W, H, nullptr);
        }
        const uint8_t* M = s_holeMask.data();
        int x0 = (int)(it.srcX0 * W) - 3;
        int y0 = (int)(it.srcY0 * H) - 3;
        int x1 = (int)std::ceil((it.srcX0 + it.srcW0) * W) + 3;
        int y1 = (int)std::ceil((it.srcY0 + it.srcH0) * H) + 3;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > W) x1 = W;
        if (y1 > H) y1 = H;
        for (int y = y0; y < y1; y++) {
            uint8_t* row = l.stratumRgba.data() + (size_t)y * W * 4;
            for (int x = x0; x < x1; x++) {
                bool ink = false;
                for (int dy = -1; dy <= 1 && !ink; dy++) {
                    const int yy = y + dy;
                    if (yy < 0 || yy >= H) continue;
                    for (int dx = -1; dx <= 1; dx++) {
                        const int xx = x + dx;
                        if (xx < 0 || xx >= W) continue;
                        if (M[((size_t)yy * W + xx) * 4 + 3] > 8) { ink = true; break; }
                    }
                }
                if (ink) std::memset(row + (size_t)x * 4, 0, 4);
            }
        }
    }
    l.stratumHoledSig = sig;
    l.stratumTexDirty = true;
}

// (#2983-R7) 子集容差挖洞(复用入口): 已载像素对象集 ⊇ 当前 keep → 从 pristine 重建
// 洞使旧 stratum 立即可用(编辑项由 bake 叠加), 免整层翻回宿主全量烘焙的闪烁/字号跳变。
// keep 增集超容差/无已载集/原样在位 → false(调用方走兜底)。成功即置脏并要求渲染帧。
// (#2983-R13) sig 参数=内容口径(stratumKeepSig, 无 M): 挖洞在当前档像素上进行
// (坐标 W/H=层 stratumW/H), 档变化不使挖洞失效。
static bool stratumTrySubsetHole(Layer& l, EditorContext& ctx, uint64_t sig) {
    if (!l.isTextLayer || l.stratumContentSig == 0 || l.stratumRgba.empty() ||
        l.stratumHoledSig == sig || l.stratumKeepLoaded.empty()) return false;
    if (sig == l.stratumContentSig && l.stratumHoledSig == 0) return false;
    std::vector<int> keep;
    layerStratumKeep(l, keep);
    std::set<int> loaded(l.stratumKeepLoaded.begin(), l.stratumKeepLoaded.end());
    for (int v : keep)
        if (!loaded.count(v)) return false;   // 增集超容差: 须插件重渲染
    stratumReholeFromPristine(l, ctx, sig);
    dbgPrint("[editor] (#2983-R7) subset-hole %s keep=%zu loaded=%zu\n",
             l.name.c_str(), keep.size(), loaded.size());
    ctx.compositeDirty = true;
    ctx.markSceneDirtyFull();
    g_viewer.needsUpdate = true;
    return true;
}

// (#15112修) 文本层逐层烘焙谓词(=bakeTextItems bgApplied 语义"须自渲染的对象"):
// stratum 像素**新鲜**(实际承载当前 keep 集)时 = 残底 − keep(未编辑项由分层
// 像素承载不烘焙防双叠); **不新鲜**(在途/已释放/失败/keep 已变) = 残底全集
// (全量自烘焙 — 内容恒可见, 不留文字空洞; stratum 收割后 rebake 回到分层
// 承载, 双叠窗口=0)。新建项(无 srcRuns) bakeTextItems 内部恒烘焙, 不受本集影响。
std::vector<int> editorTextBakeApplied(int page, Layer& l) {
    auto& ctx = g_ctx;
    auto itR = ctx.pageBgResidual.find(page);
    if (itR == ctx.pageBgResidual.end() || itR->second.empty()) return {};
    if (!layerStratumFresh(l)) {
        // (#2983-R7) 键入即烘焙之前先试子集容差挖洞: 否则本次烘焙看到"不新鲜"→
        // 全量自烘焙整层(未编辑项被宿主字体重排, 与 PDFium 有差)=风主#15187
        // "全文本图层闪烁+文字大小异常变化"的瞬态帧来源。挖洞成功后仅烘焙已编辑项。
        std::vector<int> keep0;
        layerStratumKeep(l, keep0);
        if (!stratumTrySubsetHole(l, ctx, stratumKeepSig(keep0)))   // (#2983-R13) 内容口径
            return itR->second;   // 真不可用(在途/失败/增集): 全量兜底
    }
    std::vector<int> keep;
    layerStratumKeep(l, keep);
    std::set<int> ks(keep.begin(), keep.end());
    std::vector<int> out;
    for (int v : itR->second)
        if (!ks.count(v)) out.push_back(v);
    return out;   // 已编辑/删除过渡项
}

// 图像/矢量层当前是否已整体偏离基线(→显示源切回数据渲染, stratum 不再绘制;
// 文本层项级叠加=stratum底+bake, 恒不替换)。与 layerStratumKeep 偏离口径一致。
static bool layerStratumReplaced(const Layer& l) {
    if (l.isTextLayer) return false;
    if (l.pdfImage)
        return l.pdfImgEdited ||
               std::abs(l.offsetX - l.pdfImgBaseOffX) >= 0.5 ||
               std::abs(l.offsetY - l.pdfImgBaseOffY) >= 0.5 ||
               std::abs(l.scaleX - l.pdfImgBaseScaleX) >= 1e-4 ||
               std::abs(l.scaleY - l.pdfImgBaseScaleY) >= 1e-4 ||
               std::abs(l.rotation - l.pdfImgBaseRot) >= 1e-4;
    if (l.isCurveLayer && l.isVectorLayer)
        return layerVectorSignature(l) != l.pdfCurveBaseSig;
    return false;
}

// 页级对账(显示页∪多页同显可见页): keepSig 与已申请表不一致 → 入队。
// applied 入队即置(在飞视作已申请; 收割前 keep 再变则可再次入队覆盖队列项)。
static void editorStratumSyncPage(EditorContext& ctx, int page) {
    if (ctx.pdfEditSource.empty() || ctx.canvasW <= 0 || ctx.canvasH <= 0) return;
    for (auto& l : ctx.layers) {
        if (!l || !layerIsStratumTarget(*l)) continue;
        const int lp = l->page >= 0 ? l->page : ctx.pdfEditPage;
        if (lp != page) continue;
        if (!layerOnDisplayPage(ctx, l.get()) &&
            !(ctx.hasPageStructure() && l->visible && groupOnDisplay(ctx, l.get())))
            continue;   // 非显示页不可见/组隐藏层不请求(#14960 资源纪律)
        std::vector<int> keep;
        layerStratumKeep(*l, keep);
        // (#2983-R11) 当前视图需求档(M=0=画布档): sig 并入 M → 放大档变化即触发
        // 重请求(@M 矢量重光栅化), 编辑模式无极放大保持清晰
        // (#2983-R13) sigM 只用于 applied/failed 请求对账(含档); 新鲜度与挖洞
        // 均为内容口径 → 档变化不触发全量烘焙。
        const int M = ctx.stratumCurM;
        uint64_t sig = stratumKeepSigM(keep, M);
        // (#2983-R6/#R7) 子集容差挖洞重建(在 applied 检查前!): 已载像素覆盖当前 keep
        // → 从 pristine 重建洞, 旧 stratum 立即可用(编辑项烘焙叠加), 免整层翻回全量
        // 烘焙的闪烁/字号跳变; 撤销使 keep 回涨同样还原。
        stratumTrySubsetHole(*l, ctx, stratumKeepSig(keep));   // (#2983-R13) 内容口径
        auto it = ctx.stratumApplied.find(l->histId);
        if (it != ctx.stratumApplied.end() && it->second == sig) continue;
        if (ctx.stratumFailed.find(sig) != ctx.stratumFailed.end()) continue;
        ctx.stratumApplied[l->histId] = sig;
        bool dup = false;
        for (auto& q : ctx.stratumQueue)
            if (q.first == l->histId) { q.second = std::move(keep); dup = true; break; }
        if (!dup) ctx.stratumQueue.emplace_back(l->histId, std::move(keep));
    }
}

// 每帧轻量对账: 显示页 + 多页同显(visible 非显示页)
static void editorStratumFocusPrefetch(EditorContext& ctx);   // (#2983-R8) 定义在后
void editorStratumSync() {
    auto& ctx = g_ctx;
    if (!ctx.pageMode()) return;
    // (#2983-R13) 档位迟滞: 升档立即(更清晰), 降档需 target 显著低于当前档
    // (≤0.85×cur)才降 — 吸收相邻档抖动(布局稳定期/截屏渲染帧的 viewScale 跳变
    // 实测 1792↔2048↔画布 1.5s 内 8 次请求/收割风暴); M 已不参与新鲜度, 迟滞
    // 仅为省插件渲染与纹理重建。
    {
        const int target = editorStratumZoomM(ctx);
        const int cur = ctx.stratumCurM;
        if (target > cur) ctx.stratumCurM = target;
        else if (!(cur > 0 && target > (int)((float)cur * 0.85f)))
            ctx.stratumCurM = target;
    }
    int dp = ctx.currentEditPage();
    if (dp >= 0) editorStratumSyncPage(ctx, dp);
    for (auto& l : ctx.layers) {   // 多页同显: visible 的非显示页层所在页
        if (!l || !l->visible || !layerIsStratumTarget(*l)) continue;
        const int lp = l->page >= 0 ? l->page : ctx.pdfEditPage;
        if (lp != dp && lp >= 0) editorStratumSyncPage(ctx, lp);
    }
    editorStratumFocusPrefetch(ctx);
}

// (#2983-R8) 聚焦预取: 焦点项尚未编辑时, 后台预渲染"该项被剔除后的层 stratum"
// (与真实键击后的请求同 URL → 同插件磁盘缓存键, 结果丢弃只暖缓存)。首键击 keep
// 收缩 → sync 发同集请求即磁盘命中 → 收割毫秒级到达, 冷渲染 200~800ms 的
// 近似帧窗口(挖洞帧)缩到 1~2 帧。风主#15187 "全文本图层闪烁/重影"的冷收割根治。
namespace {
std::atomic<bool> s_pfBusy{false};
uint32_t s_pfHist = 0;
int s_pfItem = -1;
uint64_t s_pfSig = 0;
}
static void editorStratumFocusPrefetch(EditorContext& ctx) {
    const int fl = ctx.textParams.focusLayer, fi = ctx.textParams.focusItem;
    if (fl < 0 || fl >= (int)ctx.layers.size() || fi < 0) { s_pfSig = 0; return; }
    Layer* l = ctx.layers[fl].get();
    if (!l || !l->isTextLayer || fi >= (int)l->textItems.size() ||
        ctx.pdfEditSource.empty() || !l->visible) { s_pfSig = 0; return; }
    if (!layerOnDisplayPage(ctx, l)) return;   // 非显示页不预取(#14960 资源纪律)
    const fccedit::TextItem& it = l->textItems[fi];
    if (it.srcRuns.empty() || !fccedit::textItemInkUnedited(it)) return;  // 已编辑: 管线自会请求
    std::vector<int> keep;
    layerStratumKeep(*l, keep);
    std::set<int> rm;
    for (const auto& r : it.srcRuns)
        if (r.objIndex >= 0) rm.insert(r.objIndex);
    std::vector<int> kp;
    for (int v : keep)
        if (!rm.count(v)) kp.push_back(v);
    // (#2983-R13) 预取键与真实请求同构(含 @M 档): 旧预取恒画布档 — 放大视图下
    // 真实键击请求(@M) miss 预取缓存 → 冷渲染 200~800ms 窗口 = 挖洞瞬态重影暴露。
    const int pfM = ctx.stratumCurM;
    const uint64_t sig = stratumKeepSigM(kp, pfM);
    if (s_pfHist == l->histId && s_pfItem == fi && s_pfSig == sig) return;   // 该状态已预取
    if (s_pfBusy.load()) return;   // 预取在飞: 下帧重试
    const int page = l->page >= 0 ? l->page : ctx.pdfEditPage;
    if (page < 0) return;
    std::string csv;
    for (size_t i = 0; i < kp.size(); i++) {
        if (i) csv += ",";
        csv += std::to_string(kp[i]);
    }
    std::string req = ctx.pdfEditSource + "#bs" + std::to_string(page) + ":" + csv;
    if (pfM > 0) req += "@" + std::to_string(pfM);
    s_pfHist = l->histId; s_pfItem = fi; s_pfSig = sig;
    s_pfBusy.store(true);
    fcc::threads::spawn("editor/stratum-prefetch", [req = std::move(req)]() {
        char* res = PluginHost::instance().makeEditProjectForPath(req.c_str());
        if (res) free(res);
        s_pfBusy.store(false);
    });   // #3115: 命名注册（插件渲染线程，卸载/退出前有界回收）
    dbgPrint("[editor] (#2983-R8) 聚焦预取 stratum: %s\n", csv.c_str());
}


// 换文档/退出编辑: 弃用管线立即复位(不等待在飞插件渲染)。
// (#2955) 旧版 join 等在飞单请求 — 插件 #bs 单次全文档解析+渲染可达数十秒,
// 退出=卡死根因。现改代际弃用: 已完成的立即 join, 在飞的 detach(worker
// 完成时比对代际, 已弃用则锁内丢弃结果不置 done; 结果互斥防 detach 后
// 与新 worker 并存期双写)。
void cancelStratumRequests() {
    auto& ctx = g_ctx;
    ctx.stratumEpoch.fetch_add(1);   // 弃用当前代际(在飞结果作废)
    if (ctx.stratumEntry) {
        if (ctx.stratumDone.load()) fcc::threads::joinBounded(ctx.stratumEntry, 1000);
        else {
            // 在飞：不等待（插件 #bs 全文档解析可达数十秒，旧版 join=退出卡死根因）。
            // #3115: 条目留在命名注册表 → 插件卸载/进程退出屏障统一有界回收，
            // 不再产生"无主线程在 DLL/已析构对象上继续执行"的悬垂。
            ctx.stratumEntry = nullptr;
        }
    }
    fcc::threads::pruneDone();   // #3115: 回收已完成条目（防弃用请求堆积）
    {
        std::lock_guard<std::mutex> lk(ctx.stratumResultMtx);
        ctx.stratumResult.clear();
    }
    ctx.stratumDone.store(false);
    ctx.stratumReqHist = 0;
    ctx.stratumReqKeep.clear();
    ctx.stratumReqM = 0;   // (#2983-R11)
    ctx.stratumCurM = 0;
    ctx.stratumQueue.clear();
    ctx.stratumFailed.clear();
    ctx.stratumApplied.clear();
}

// 每帧轮询: 收割(填 stratumRgba+纹理脏) + 单飞队列续跑。返回 true=有层像素更新
bool pollStratumRequests() {
    auto& ctx = g_ctx;
    bool changed = false;
    if (ctx.stratumReqHist > 0 && ctx.stratumDone.load()) {
        if (ctx.stratumEntry) {
            fcc::threads::joinBounded(ctx.stratumEntry, 1000);   // #3115: done已置 → 即时join
            ctx.stratumEntry = nullptr;
        }
        uint32_t hist = ctx.stratumReqHist;
        // (#2955) 结果互斥(detached 旧 worker 与新 worker 并存期防竞争)
        std::string png;
        {
            std::lock_guard<std::mutex> lk(ctx.stratumResultMtx);
            png = std::move(ctx.stratumResult);
            ctx.stratumResult.clear();
        }
        ctx.stratumReqHist = 0;
        ctx.stratumDone.store(false);
        Layer* l = nullptr;
        for (auto& ly : ctx.layers)
            if (ly && ly->histId == hist) { l = ly.get(); break; }
        if (!l || !layerIsStratumTarget(*l)) {
            // 层已删除/结构变化: 丢弃(下次 sync 按新 keepSig 对账)
        } else if (png.empty()) {
            dbgPrint("[editor] (#2983-R8诊断) stratum请求空结果: hist=%u keepN=%zu\n",
                     hist, ctx.stratumReqKeep.size());
            ctx.stratumFailed.insert(stratumKeepSigM(ctx.stratumReqKeep, ctx.stratumReqM));  // (#2983-R11)  // 同集不重试
        } else {
            std::vector<uint8_t> fdata;
            int lw = 0, lh = 0;
            std::vector<uint8_t> rgba;
            if (editorReadFileBytesUtf8(png, fdata) &&
                fcp::decodeLayerRGBA(fdata.data(), fdata.size(), lw, lh, rgba) &&
                lw > 0 && lh > 0) {
                // (#2983-R11) @M 档结果保持渲染尺寸(不缩到画布): 纹理按 M 尺寸
                // 创建, 渲染 MVP 仍按画布几何(UV 全图) → 放大视图采样清晰。
                if (ctx.stratumReqM > 0) {
                    l->stratumRgba.assign(rgba.begin(), rgba.end());
                    l->stratumW = lw;
                    l->stratumH = lh;
                } else if (lw == ctx.canvasW && lh == ctx.canvasH) {
                    l->stratumRgba.assign(rgba.begin(), rgba.end());
                    l->stratumW = l->stratumH = 0;
                } else {
                    // (#2983-R13) 画布档尺寸失配=插件渲染基准与画布不一致(如历史
                    // 缓存键不含基准命中旧口径), 重采样只是内容可见性兜底 — 变形
                    // 会静默错位, 必须留诊断痕迹(插件侧缓存键已并入渲染基准根治)。
                    dbgPrint("[editor] (#2983-R13) stratum尺寸失配: %dx%d → 画布%dx%d "
                             "(keep=%zu) 变形重采样兜底\n", lw, lh, ctx.canvasW,
                             ctx.canvasH, ctx.stratumReqKeep.size());
                    resizeRgbaBilinear(rgba, lw, lh, l->stratumRgba, ctx.canvasW, ctx.canvasH);
                    l->stratumW = l->stratumH = 0;
                }
                // (#15112修) 记录像素实际承载的 keep sig(新鲜度判定的数据源)
                // (#2983-R13) 内容口径(无 M): 像素档(stratumW/H)是画质属性, 收割
                // @M 档与画布档像素承载同一内容 → 新鲜度一致, 档升级静默替换。
                l->stratumContentSig = stratumKeepSig(ctx.stratumReqKeep);
                // (#2983-R8) pristine 保留策略: pristine=该层覆盖更全的原样渲染快照,
                // 供 keep 回涨(撤销/删尾部空白)时从快照逐位即时还原(免全量烘焙
                // 闪烁)。本次收割集 ⊇ 已载集 → 升级基准(pristine 作废, 下次挖洞
                // 从当前更全的精确渲染重取); 收割集为子集(键入收缩) → 保留旧快照。
                {
                    std::set<int> nw(ctx.stratumReqKeep.begin(), ctx.stratumReqKeep.end());
                    std::set<int> od(l->stratumKeepLoaded.begin(), l->stratumKeepLoaded.end());
                    bool nwCoversOd = true;
                    for (int v : od)
                        if (!nw.count(v)) { nwCoversOd = false; break; }
                    l->stratumHoledSig = 0;
                    if (l->stratumPristine.empty() || nwCoversOd) {
                        l->stratumKeepLoaded = ctx.stratumReqKeep;
                        std::vector<uint8_t>().swap(l->stratumPristine);
                    }
                }
                l->stratumTexDirty = true;
                ctx.compositeDirty = true;
                ctx.markSceneDirtyFull();
                g_viewer.needsUpdate = true;
                changed = true;
                // (#15112修) 文本层收割即 rebake: 不新鲜期烘焙的是全集(残底),
                // 新鲜后须停烘未编辑项(转由分层像素承载) — 否则收割帧起
                // stratum+全量烘焙双叠=文字变粗。rebake 谓词按新鲜度自动收敛。
                if (l->isTextLayer && !l->textItems.empty())
                    editorTextRebakeLayer(l);
                dbgPrint("[editor] (#15112) stratum收割: %dx%d → hist=%u\n", lw, lh, hist);
            } else {
                ctx.stratumFailed.insert(stratumKeepSigM(ctx.stratumReqKeep, ctx.stratumReqM));  // (#2983-R11)
            }
        }
    }
    if (ctx.stratumReqHist == 0 && !ctx.stratumQueue.empty() &&
        !ctx.pdfEditSource.empty()) {
        uint32_t hist = ctx.stratumQueue.front().first;
        std::vector<int> keep = std::move(ctx.stratumQueue.front().second);
        ctx.stratumQueue.erase(ctx.stratumQueue.begin());
        int page = -1;
        for (auto& ly : ctx.layers)
            if (ly && ly->histId == hist) {
                page = ly->page >= 0 ? ly->page : ctx.pdfEditPage;
                break;
            }
        if (page >= 0) {   // 层已消失 → 跳过该项
            std::string csv;
            for (size_t i = 0; i < keep.size(); i++) {
                if (i) csv += ",";
                csv += std::to_string(keep[i]);
            }
            std::string req = ctx.pdfEditSource + "#bs" + std::to_string(page) + ":" + csv;
            // (#2983-R11) 放大档矢量重光栅化: 用取队时的当前需求档(M 变化会经
            // sig 对账重新入队覆盖, 故此 M 即最新需求)
            const int reqM = ctx.stratumCurM;
            if (reqM > 0) req += "@" + std::to_string(reqM);
            ctx.stratumReqHist = hist;
            ctx.stratumReqKeep = std::move(keep);
            ctx.stratumReqM = reqM;
            ctx.stratumDone.store(false);
            // (#2955) 发起代际: worker 完成时锁内比对, 被 cancel 弃用则丢弃
            // 结果不置 done(detach 不等待插件渲染的退出安全语义)。
            uint64_t myEpoch = ctx.stratumEpoch.load();
            ctx.stratumEntry = fcc::threads::spawn("editor/stratum", [req, &ctx, myEpoch]() {
                char* res = PluginHost::instance().makeEditProjectForPath(req.c_str());
                std::string out;
                if (res) { out = res; free(res); }
                {
                    std::lock_guard<std::mutex> lk(ctx.stratumResultMtx);
                    if (ctx.stratumEpoch.load() == myEpoch) {   // 未被弃用
                        ctx.stratumResult = std::move(out);     // 先写
                        ctx.stratumDone.store(true);            // 后置(收割方据此读)
                    }
                    // 已弃用(退出/换文档): 结果丢弃
                }
            });
            dbgPrint("[editor] (#15112) stratum请求: P%d keep=%s%s\n", page + 1, csv.c_str(),
                     reqM > 0 ? (std::string("@") + std::to_string(reqM)).c_str() : "");  // (#2983-R11) M档
        }
    }
    return changed;
}


// (#14960) 前向声明(定义在保存段): 「插入的新页」锚点链 metadata 编解码
static std::string editorEncodeInsertAnchors(const std::map<int,int>& m);
static void editorDecodeInsertAnchors(const std::string& meta, std::map<int,int>& out);
static std::string editorSetMetaStrKey(const std::string& meta, const char* key,
                                       const std::string& value);

// ============================================================================
// (#2955) 多页工程惰性载入: 页图层按需解压
// 载入只解压入口(显示)页层像素, 其余页层保留 lazySrc(工程ZIP条目名)+空pixels;
// 展开页面/成为显示页时解压(同步, 页内层数有限)。解压后清 lazySrc(已加载)。
// ============================================================================
int EditorContext::lazyLoadPagePixels(int page) {
    if (!pageMode() || !projZip || layers.empty()) return 0;
    if (page < 0) page = currentEditPage();
    if (page < 0) return 0;
    auto entries = zipReadEntries(projZip->data(), projZip->size());
    int loaded = 0;
    for (auto& l : layers) {
        if (!l || l->lazySrc.empty()) continue;
        if ((l->page >= 0 ? l->page : pdfEditPage) != page) continue;
        int fi = zipFindFile(entries, l->lazySrc);
        if (fi < 0) {   // 条目丢失: 清标记防重试(保存走空层语义)
            l->lazySrc.clear();
            continue;
        }
        auto pngData = zipExtractFile(projZip->data(), projZip->size(), entries[fi]);
        int lw = 0, lh = 0;
        std::vector<uint8_t> rgbaVec;
        int srcComp = 0;
        if (pngData.empty() ||
            !fcp::decodeLayerRGBA(pngData.data(), pngData.size(), lw, lh, rgbaVec, &srcComp) ||
            lw <= 0 || lh <= 0 || rgbaVec.empty()) {
            l->lazySrc.clear();   // 解码失败: 防无限重试
            continue;
        }
        const uint8_t* rgba = rgbaVec.data();
        const bool isGrayPNG = (srcComp > 0 && srcComp <= 2);
        const int offX = (int)l->offsetX, offY = (int)l->offsetY;
        if (l->isCurveLayer) {
            // eraseMask 从PNG还原(锚点对账重建为兜底路径)
            l->initEraseMask();
            for (int y = 0; y < std::min(lh, canvasH); y++) {
                for (int x = 0; x < std::min(lw, canvasW); x++) {
                    int srcIdx = y * lw + x;
                    int dstIdx = (y + offY) * canvasW + (x + offX);
                    if (dstIdx >= 0 && dstIdx < canvasW * canvasH)
                        l->eraseMask[dstIdx] = isGrayPNG ? rgba[srcIdx * 4] : rgba[srcIdx * 4 + 3];
                }
            }
            l->maskTexDirty = true;
            l->invalidateMaskDirtyRect();
        } else if (l->pdfImage) {
            // 原生尺寸修正(占位画布尺寸→真实位图尺寸)
            l->w = lw;
            l->h = lh;
            l->pixels.assign((size_t)lw * lh * 4, 0);
            if (rgbaVec.size() >= (size_t)lw * lh * 4)
                std::memcpy(l->pixels.data(), rgba, (size_t)lw * lh * 4);
        } else if (l->isMaskLayer && isGrayPNG) {
            // 旧版灰度蒙版PNG: RGB=0, A=强度
            l->pixels.assign((size_t)canvasW * canvasH * 4, 0);
            for (int y = 0; y < std::min(lh, canvasH); y++) {
                for (int x = 0; x < std::min(lw, canvasW); x++) {
                    int srcIdx = y * lw + x;
                    int dstIdx = (y + offY) * canvasW + (x + offX);
                    if (dstIdx >= 0 && dstIdx < canvasW * canvasH) {
                        uint8_t* d = &l->pixels[(size_t)dstIdx * 4];
                        d[0] = 0; d[1] = 0; d[2] = 0;
                        d[3] = rgba[srcIdx * 4];
                    }
                }
            }
        } else if (lw == canvasW && lh == canvasH) {
            l->pixels.assign((size_t)canvasW * canvasH * 4, 0);
            std::memcpy(l->pixels.data(), rgba, (size_t)lw * lh * 4);
        } else {
            // 图层尺寸≠画布: 像素铺放(同载入路径)+偏移修正
            l->pixels.assign((size_t)canvasW * canvasH * 4, 0);
            int dstX0 = std::max(0, offX), dstY0 = std::max(0, offY);
            int dstX1 = std::min(canvasW, offX + lw), dstY1 = std::min(canvasH, offY + lh);
            int srcX0 = std::max(0, -offX), srcY0 = std::max(0, -offY);
            int copyW = dstX1 - dstX0, copyH = dstY1 - dstY0;
            for (int y = 0; y < copyH; y++) {
                std::memcpy(l->pixels.data() + (size_t)(dstY0 + y) * canvasW * 4 + (size_t)dstX0 * 4,
                            rgba + (size_t)(srcY0 + y) * lw * 4 + (size_t)srcX0 * 4,
                            (size_t)copyW * 4);
            }
            l->offsetX = 0;
            l->offsetY = 0;
        }
        l->lazySrc.clear();
        l->texDirty = true;
        loaded++;
    }
    if (loaded > 0) {
        compositeDirty = true;
        markSceneDirtyFull();
        g_viewer.needsUpdate = true;
        dbgPrint("[editor] (#2955) 惰性页解压: P%d %d层\n", page + 1, loaded);
    }
    return loaded;
}

// ============================================================================
// (#2955) 页面缩略图: 页行整体预览小图
// 页归属工程每个真实页后台逐页 decodeFileDownsampled(pdfEditSource#pN, 256)
// (整页原样渲染, 线程安全同 #bg 管线先例); 主线程收割建 GPU 纹理缓存。
// 插入页(>=源页数)不存在于源文档 → failed 占位(页号色块)。
// ============================================================================
void pollPageThumbs(EditorContext& ctx) {
    if (!ctx.pageMode()) return;
    // ---- 收割完成的提取(线程先写结果后置done; 主线程据此读) ----
    if (ctx.pageThumbDone.load()) {
        if (ctx.pageThumbThread.joinable()) ctx.pageThumbThread.join();
        ctx.pageThumbDone.store(false);
        for (size_t k = 0; k < ctx.pageThumbResults.size(); k++) {
            int pg = ctx.pageThumbResults[k].first;
            auto& px = ctx.pageThumbResults[k].second;
            int tw = 0, th = 0;
            if (k < ctx.pageThumbDims.size()) {
                tw = std::get<1>(ctx.pageThumbDims[k]);
                th = std::get<2>(ctx.pageThumbDims[k]);
            }
            auto& t = ctx.pageThumbs[pg];
            if (!px || tw <= 0 || th <= 0 ||
                px->size() < (size_t)tw * th * 4 || !render::g_backend) {
                t.failed = true;   // 提取失败: 占位页号, 不再重试
                continue;
            }
            if (t.tex) render::g_backend->destroyTexture(t.tex);
            t.tex = render::g_backend->createStreamingTexture(tw, th);
            if (t.tex) render::g_backend->updateTextureData(t.tex, px->data(), tw, th);
            t.w = tw;
            t.h = th;
        }
        ctx.pageThumbResults.clear();
        ctx.pageThumbDims.clear();
        g_viewer.needsUpdate = true;
    }
    // ---- 发起: 视口内页行(UI 每帧登记的需求集)且无在飞队列 → 单飞(串行逐页) ----
    // (#15136) 懒提取: 旧版对 0..pdfSourcePages 全量逐页提取(129 页文档×
    // ~200ms/页=后台几十秒队列), 退出/换文档 cleanupPageThumbs join 等完
    // = 按Q卡死几十秒根因; 需求集=面板绘制时 IsRectVisible(视口内)页行。
    if (ctx.pageThumbThread.joinable()) return;   // 在飞
    if (ctx.pdfEditSource.empty() || !ctx.projZip) return;
    std::vector<int> want;
    for (int pg : ctx.pageThumbWant) {
        if (pg < 0 || pg >= ctx.pdfSourcePages) continue;
        auto it = ctx.pageThumbs.find(pg);
        if (it == ctx.pageThumbs.end()) { want.push_back(pg); ctx.pageThumbs[pg] = {}; continue; }
        if (it->second.tex || it->second.failed || it->second.requested) continue;
        want.push_back(pg);
    }
    if (want.empty()) return;
    for (int pg : want) ctx.pageThumbs[pg].requested = true;
    std::string src = ctx.pdfEditSource;
    ctx.pageThumbResults.clear();
    ctx.pageThumbDims.clear();
    ctx.pageThumbDone.store(false);
    ctx.pageThumbThread = std::thread([src, want, &ctx]() {
        for (int pg : want) {
            if (ctx.pageThumbCancel.load()) break;   // (#15136) 页间协作取消(退出/换文档)
            PixelData pd = decodeFileDownsampled(src + "#p" + std::to_string(pg), 256);
            ctx.pageThumbResults.push_back({pg, std::move(pd.pixels)});
            ctx.pageThumbDims.push_back({pg, pd.w, pd.h});
        }
        ctx.pageThumbDone.store(true);   // 先写结果后置标志
    });
}

void cleanupPageThumbs(EditorContext& ctx) {
    // (#15136) 协作取消: 旧版 join 等完整队列(129 页文档几十秒)=按Q退出
    // 卡死根因; cancel 后线程在当前页提取完(≤~1页耗时)即退, join 立即返回。
    ctx.pageThumbCancel.store(true);
    if (ctx.pageThumbThread.joinable()) ctx.pageThumbThread.join();
    ctx.pageThumbCancel.store(false);
    ctx.pageThumbDone.store(false);
    ctx.pageThumbResults.clear();
    ctx.pageThumbDims.clear();
    ctx.pageThumbWant.clear();
    for (auto& kv : ctx.pageThumbs) {
        if (kv.second.tex && render::g_backend)
            render::g_backend->destroyTexture(kv.second.tex);
    }
    ctx.pageThumbs.clear();
}

// ============================================================================
// (#2974) 帧图层缩略图: 帧组画面预览(未展开帧组也显示)
// 帧画面=组内层 CPU 合成(发起时主线程拷贝像素快照 → 后台合成 256px →
// 主线程收割建纹理)。当前帧组=组内层 tex 直接用(实时); 失效=换文档/
// 保存后(invalidateFrameThumbs)。页缩略图机制同构(懒提取+协作取消)。
// ============================================================================
void pollFrameThumbs(EditorContext& ctx) {
    if (!ctx.animMode || ctx.animFrameCount() <= 0) return;
    // ---- 收割完成的合成(线程先写结果后置done; 主线程据此读) ----
    if (ctx.frameThumbDone.load()) {
        if (ctx.frameThumbThread.joinable()) ctx.frameThumbThread.join();
        ctx.frameThumbDone.store(false);
        for (size_t k = 0; k < ctx.frameThumbResults.size(); k++) {
            int fr = ctx.frameThumbResults[k].first;
            auto& px = ctx.frameThumbResults[k].second;
            int tw = 0, th = 0;
            if (k < ctx.frameThumbDims.size()) {
                tw = std::get<1>(ctx.frameThumbDims[k]);
                th = std::get<2>(ctx.frameThumbDims[k]);
            }
            auto& t = ctx.frameThumbs[fr];
            if (!px || tw <= 0 || th <= 0 ||
                px->size() < (size_t)tw * th * 4 || !render::g_backend) {
                t.failed = true;   // 合成失败: 占位帧号, 不再重试
                continue;
            }
            if (t.tex) render::g_backend->destroyTexture(t.tex);
            t.tex = render::g_backend->createStreamingTexture(tw, th);
            if (t.tex) render::g_backend->updateTextureData(t.tex, px->data(), tw, th);
            t.w = tw;
            t.h = th;
        }
        ctx.frameThumbResults.clear();
        ctx.frameThumbDims.clear();
        g_viewer.needsUpdate = true;
    }
    // ---- 发起: 视口内帧行(UI 每帧登记的需求集)且无在飞队列 → 单飞(串行逐帧) ----
    if (ctx.frameThumbThread.joinable()) return;   // 在飞
    std::vector<int> want;
    for (int fr : ctx.frameThumbWant) {
        if (fr < 0) continue;
        auto it = ctx.frameThumbs.find(fr);
        if (it == ctx.frameThumbs.end()) { want.push_back(fr); ctx.frameThumbs[fr] = {}; continue; }
        if (it->second.tex || it->second.failed || it->second.requested) continue;
        want.push_back(fr);
    }
    if (want.empty()) return;
    for (int fr : want) ctx.frameThumbs[fr].requested = true;
    // 主线程拷贝层像素快照(线程不碰 ctx.layers — 竞态隔离);
    // 惰性帧层 pixels 空=跳过(展开页解压后 invalidate 重建)
    struct FrameSnap {
        int w = 0, h = 0;
        float opacity = 1.f;
        int offX = 0, offY = 0;
        std::vector<uint8_t> px;
    };
    std::map<int, std::vector<FrameSnap>> snaps;
    for (int fr : want) {
        for (auto& l : ctx.layers) {
            // (#15159-3风主令) 帧缩略图=帧画面: 动画标记关闭层不参与(渲染开关语义)
            if (!l || l->frame != fr || l->isMaskLayer || l->isCurveLayer) continue;
            if (!l->isAnimationFrame) continue;
            if (l->w <= 0 || l->h <= 0 || l->pixels.size() < (size_t)l->w * l->h * 4) continue;
            FrameSnap s;
            s.w = l->w; s.h = l->h;
            s.opacity = l->opacity;
            s.offX = (int)l->effOffX(); s.offY = (int)l->effOffY();   // (#3046) 缩略图含offset平移
            s.px = l->pixels;   // 拷贝(合成源)
            snaps[fr].push_back(std::move(s));
        }
    }
    const int cw = ctx.canvasW, ch = ctx.canvasH;
    ctx.frameThumbResults.clear();
    ctx.frameThumbDims.clear();
    ctx.frameThumbDone.store(false);
    ctx.frameThumbThread = std::thread([snaps = std::move(snaps), cw, ch, &ctx]() {
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
        std::vector<uint8_t> canvas;   // 帧间复用(全画布合成底)
        for (auto& kv : snaps) {
            if (ctx.frameThumbCancel.load()) break;
            const int fr = kv.first;
            canvas.assign((size_t)cw * ch * 4, 0);
            // 组内层栈序 alpha over(左上对齐摆放, 缩略图近似: 忽略旋转缩放)
            for (const auto& s : kv.second) {
                const int sx0 = std::max(0, s.offX), sy0 = std::max(0, s.offY);
                const int sx1 = std::min(cw, s.offX + s.w), sy1 = std::min(ch, s.offY + s.h);
                for (int y = sy0; y < sy1; y++) {
                    const uint8_t* srow = s.px.data() + (size_t)(y - s.offY) * s.w * 4 + (size_t)sx0 * 4;
                    uint8_t* drow = canvas.data() + (size_t)y * cw * 4 + (size_t)sx0 * 4;
                    for (int x = 0; x < sx1 - sx0; x++) {
                        const uint8_t* sc = srow + x * 4;
                        uint8_t* d = drow + x * 4;
                        float sa = (sc[3] / 255.f) * s.opacity;
                        if (sa <= 0.f) continue;
                        float da = d[3] / 255.f;
                        float outA = sa + da * (1.f - sa);
                        if (outA < 1e-6f) continue;
                        float inv = 1.f / outA;
                        for (int c = 0; c < 3; c++)
                            d[c] = (uint8_t)std::clamp((sc[c] / 255.f * sa +
                                 d[c] / 255.f * da * (1.f - sa)) * inv * 255.f, 0.f, 255.f);
                        d[3] = (uint8_t)std::clamp(outA * 255.f, 0.f, 255.f);
                    }
                }
            }
            // box 降采样到 256 宽(高按画布纵横比)
            const int tw = 256;
            const int th = std::max(1, (int)((double)ch / std::max(1, cw) * tw + 0.5));
            auto out = std::make_shared<std::vector<uint8_t>>();
            out->resize((size_t)tw * th * 4);
            const double scX = (double)cw / tw, scY = (double)ch / th;
            for (int y = 0; y < th; y++) {
                const int y0 = (int)(y * scY), y1 = std::min(ch, (int)((y + 1) * scY));
                for (int x = 0; x < tw; x++) {
                    const int x0 = (int)(x * scX), x1 = std::min(cw, (int)((x + 1) * scX));
                    long r = 0, g = 0, b = 0, a = 0, n = 0;
                    for (int sy = y0; sy < y1; sy++) {
                        const uint8_t* row = canvas.data() + (size_t)sy * cw * 4;
                        for (int sx = x0; sx < x1; sx++) {
                            const uint8_t* p = row + (size_t)sx * 4;
                            r += p[0]; g += p[1]; b += p[2]; a += p[3]; n++;
                        }
                    }
                    uint8_t* d = out->data() + ((size_t)y * tw + x) * 4;
                    if (n > 0) {
                        d[0] = (uint8_t)(r / n); d[1] = (uint8_t)(g / n);
                        d[2] = (uint8_t)(b / n); d[3] = (uint8_t)(a / n);
                    } else {
                        d[0] = d[1] = d[2] = d[3] = 0;
                    }
                }
            }
            ctx.frameThumbResults.push_back({fr, std::move(out)});
            ctx.frameThumbDims.push_back({fr, tw, th});
        }
        ctx.frameThumbDone.store(true);   // 先写结果后置标志
    });
}

void cleanupFrameThumbs(EditorContext& ctx) {
    // 协作取消+join(线程单帧合成≤~10ms, 立即返回)
    ctx.frameThumbCancel.store(true);
    if (ctx.frameThumbThread.joinable()) ctx.frameThumbThread.join();
    ctx.frameThumbCancel.store(false);
    ctx.frameThumbDone.store(false);
    ctx.frameThumbResults.clear();
    ctx.frameThumbDims.clear();
    ctx.frameThumbWant.clear();
    for (auto& kv : ctx.frameThumbs) {
        if (kv.second.tex && render::g_backend)
            render::g_backend->destroyTexture(kv.second.tex);
    }
    ctx.frameThumbs.clear();
}

void invalidateFrameThumbs(EditorContext& ctx) {
    // 画面变化(保存/编辑会话后): 全部失效重建(销毁纹理→requested复位→
    // 下一帧视口内帧行重新登记需求重渲)
    for (auto& kv : ctx.frameThumbs) {
        if (kv.second.tex && render::g_backend)
            render::g_backend->destroyTexture(kv.second.tex);
        kv.second = {};
    }
}

// (#2955) 保存成功后(主线程): 惰性层 lazySrc 指向的条目在新工程里已换名
// (data/layerN 重新分配) → 重读新工程字节 + 解析 stack.xml 按 fcc_layer_id
// 重映射各层 lazySrc, 后续惰性解压/透传继续有效。
void refreshLazySources(EditorContext& ctx, const std::string& savedPath) {
    if (!ctx.projZip) return;
    auto invalidateAll = [&ctx] {
        for (auto& l : ctx.layers)
            if (l) l->lazySrc.clear();
        ctx.projZip.reset();
    };
    std::vector<uint8_t> fdata;
    if (!editorReadFileBytesUtf8(savedPath, fdata) || fdata.empty()) {
        invalidateAll();
        return;
    }
    auto entries = zipReadEntries(fdata.data(), fdata.size());
    int sIdx = zipFindFile(entries, "stack.xml");
    if (sIdx < 0) {
        invalidateAll();
        return;
    }
    auto xmlData = zipExtractFile(fdata.data(), fdata.size(), entries[sIdx]);
    std::string stackXml(xmlData.begin(), xmlData.end());
    // 解析 (fcc_layer_id → src) 对
    std::map<uint32_t, std::string> srcOf;
    size_t searchPos = 0;
    while (true) {
        auto layerPos = stackXml.find("<layer", searchPos);
        if (layerPos == std::string::npos) break;
        auto layerEnd = stackXml.find("/>", layerPos);
        if (layerEnd == std::string::npos) break;
        std::string layerTag = stackXml.substr(layerPos, layerEnd - layerPos + 2);
        searchPos = layerEnd + 2;
        std::string src;
        auto srcPos = layerTag.find("src=\"");
        if (srcPos != std::string::npos) {
            auto srcEnd = layerTag.find('"', srcPos + 5);
            src = layerTag.substr(srcPos + 5, srcEnd - srcPos - 5);
        }
        uint32_t layerId = 0;
        auto idPos = layerTag.find("fcc_layer_id=\"");
        if (idPos != std::string::npos)
            layerId = (uint32_t)strtoul(layerTag.c_str() + idPos + 14, nullptr, 10);
        if (layerId && !src.empty()) srcOf[layerId] = src;
    }
    ctx.projZip = std::make_shared<const std::vector<uint8_t>>(std::move(fdata));
    for (auto& l : ctx.layers) {
        if (!l || l->lazySrc.empty()) continue;
        auto it = srcOf.find(l->histId);
        if (it != srcOf.end()) l->lazySrc = it->second;
        else l->lazySrc.clear();   // 新工程无该层条目(结构已变) → 防错位透传
    }
    dbgPrint("[editor] (#2955) 惰性源重映射: %zu 层条目\n", srcOf.size());
}

// ============================================================================
// EditorContext 方法
// ============================================================================
// markDirty统一入口(宏展开自动携带调用方file:function)
void EditorContext::markDirtyFrom(const char* site) {
    compositeDirty = true;
    if (readOnlyMode) return;   // (#3038) 只读模式: 不置未保存标志(编辑输入入口已拦截并提示)
    if (!backupDirty) {
        backupDirty = true;
        ++dirtyCount;
        dbgPrint("[editor#7431] markDirty置脏 #%llu by %s\n", dirtyCount, site);
    }
}

Layer* EditorContext::activeLayer() {
    if (activeLayerIdx < 0 || activeLayerIdx >= (int)layers.size()) return nullptr;
    return layers[activeLayerIdx].get();
}

// (#2755/#13499) 唯一图层名: prefix+2位编号(现有同前缀最大编号+1, ≥10自然扩位)
// — 编号解析兼容旧1位名("线框1"); #13680 禁操作用语, 统一"线框02"式后缀
std::string EditorContext::uniqueLayerName(const std::string& prefix) const {
    std::set<std::string> used;
    // (#14960) 编号判定剥离 "P<n> " 页前缀(页归属文档层名带前缀, 编号仍全局唯一)
    for (auto& l : layers) if (l) used.insert(layerNameStripAllPages(l->name));
    const size_t plen = prefix.size();
    long maxId = 0;
    for (const auto& n : used) {
        if (n.size() <= plen || n.compare(0, plen, prefix) != 0) continue;
        bool digits = true;
        for (size_t k = plen; k < n.size(); k++)
            if (n[k] < '0' || n[k] > '9') { digits = false; break; }
        if (digits) maxId = std::max<long>(maxId, std::atol(n.c_str() + plen));
    }
    for (long id = maxId + 1; ; id++) {
        char tail[16];
        snprintf(tail, sizeof(tail), "%02ld", id);
        std::string n = prefix + tail;
        if (used.find(n) == used.end()) return n;
    }
    return prefix + std::to_string(maxId + 1);
}

// (#2755/#13499) 重名去重: name与既有图层(selfIdx自身除外)冲突时追加2位编号直到唯一
std::string EditorContext::ensureUniqueName(const std::string& name, int selfIdx) const {
    std::set<std::string> used;
    for (int i = 0; i < (int)layers.size(); i++)
        if (layers[i] && i != selfIdx) used.insert(layers[i]->name);
    if (used.find(name) == used.end()) return name;
    for (int k = 2; ; k++) {
        char tail[16];
        snprintf(tail, sizeof(tail), "%02d", k);
        std::string n = name + tail;
        if (used.find(n) == used.end()) return n;
    }
    return name;
}

Layer* EditorContext::addLayer(const std::string& name, int w, int h) {
    return addLayerAt(activeLayerIdx + 1, name, w, h);
}

// 插入到指定位置(idx为插入后新图层的位置), 并设为活动图层
// (#2755/#13499) 名称自动去重: 文档内禁止同名图层(导入/粘贴/文字等路径同样受保护)
Layer* EditorContext::addLayerAt(int idx, const std::string& name, int w, int h) {
    if (w <= 0) w = canvasW;
    if (h <= 0) h = canvasH;
    // (#2974) 动画模式: 新建图层归宿=当前帧组(帧内容层), 位置clamp帧组段内
    // (同页归属规则帧版; 非帧层=用户显式移出帧的公共背景层, 新建默认进帧)
    int fr = -1;
    if (animMode && !hasPageStructure()) {
        fr = currentEditFrame();
        if (fr < 0) fr = animFrameCount();   // 无帧层动画工程=新帧追加末尾
        if (fr < 0) fr = 0;
    }
    // (#14960 规则3) 页归属文档: 新建图层归宿 = 当前选中的第一个页面的 page,
    // 名称同步带 "P{n+1} " 前缀(剥离入参自带前缀防叠加)
    // (#15073) 普通工程已启用页面分层(层 page>=0)同规则: 归宿当前显示页
    int pg = (fr >= 0) ? -1 : (hasPageStructure() ? currentEditPage() : -1);
    std::string nm = layerPagePrefix(pg) + layerNameStripAllPages(name);
    auto newLayer = std::make_unique<Layer>(ensureUniqueName(nm, -1), w, h);
    newLayer->page = pg;
    if (fr >= 0) {
        newLayer->isAnimationFrame = true;
        newLayer->frame = fr;
    }
    Layer* ptr = newLayer.get();
    if (idx < 0 || idx > (int)layers.size()) idx = (int)layers.size();
    // (#2944 规则3·父#2923修订2) 插入位置=选中图层上方(同页内, 风主最终语义:
    // 非"页组顶部"): 多选取最上层选中层; 位置clamp在该页组范围内(选中层=组顶
    // 时新层恰成为新组顶), 防跨组破坏栈序=文档序。空组(该页暂无图层)→按页序
    // 定位(首个页号>pg 的层之前, 无则栈尾)。
    if (pg >= 0) {
        int selIdx = activeLayerIdx;
        for (int i : multiSelectIndices)
            if (i >= 0 && i < (int)layers.size() && layers[i] && layers[i]->page >= 0)
                selIdx = std::max(selIdx, i);
        if (selIdx < 0 || selIdx >= (int)layers.size()) selIdx = (int)layers.size() - 1;
        int groupBottom = -1, groupTop = -1;
        for (int i = 0; i < (int)layers.size(); i++) {
            if (!layers[i]) continue;
            int p = layers[i]->page >= 0 ? layers[i]->page : pdfEditPage;
            if (p == pg) { if (groupBottom < 0) groupBottom = i; groupTop = i; }
        }
        if (groupTop >= 0) {
            idx = std::clamp(selIdx + 1, groupBottom, groupTop + 1);
        } else {
            int pos = (int)layers.size();
            for (int i = 0; i < (int)layers.size(); i++) {
                if (!layers[i]) continue;
                int p = layers[i]->page >= 0 ? layers[i]->page : pdfEditPage;
                if (p > pg) { pos = i; break; }
            }
            idx = pos;
        }
    }
    if (fr >= 0) {
        // (#2974) 位置clamp帧组段内(页组规则帧版): 选中层上方, 不跨组破坏段序;
        // 空帧组(帧号尚无层, animFrameCount()扩张时)→按帧号序定位(首个帧号>fr
        // 的层之前, 无则栈尾)
        int selIdx = activeLayerIdx;
        for (int i : multiSelectIndices)
            if (i >= 0 && i < (int)layers.size() && layers[i] && layers[i]->frame >= 0)
                selIdx = std::max(selIdx, i);
        if (selIdx < 0 || selIdx >= (int)layers.size()) selIdx = (int)layers.size() - 1;
        int groupBottom = -1, groupTop = -1;
        for (int i = 0; i < (int)layers.size(); i++) {
            if (!layers[i]) continue;
            if (layers[i]->frame == fr) { if (groupBottom < 0) groupBottom = i; groupTop = i; }
        }
        if (groupTop >= 0) {
            idx = std::clamp(selIdx + 1, groupBottom, groupTop + 1);
        } else {
            int pos = (int)layers.size();
            for (int i = 0; i < (int)layers.size(); i++) {
                if (!layers[i]) continue;
                if (layers[i]->frame > fr) { pos = i; break; }
            }
            idx = pos;
        }
    }
    layers.insert(layers.begin() + idx, std::move(newLayer));
    activeLayerIdx = idx;
    multiSelectIndices.clear();   // 新建即单选新层
    sanitizeSelection();
    if (fr >= 0) {
        renumberFrames();      // (#2974) 帧组连续化(自愈残留)
        // 新层所在帧≠当前帧 → 切当前帧到新层帧组(用户在选中帧上作画语义)
        const int nfr = layers[idx] ? layers[idx]->frame : -1;
        if (nfr >= 0 && animFrameCur != nfr) setDisplayFrameExclusive(nfr);
    }
    else if (pg >= 0) renumberPages();  // (#15007-3) 新增后全局重编号(组内插入幂等, 自愈残留)
    markDirty();
    return ptr;
}

// (#14960规则4·#15013风主修订) Ctrl+新建图层: 新页位于选中页**上方**(图层栈
// 上方/文档序之后, 即"插入选中第一个页面上方的新页面"); 栈序=文档序升序 →
// 新层插到 cur 页图层组的**上方**(组顶之后, 即cur组与后一页组之间);
// 初始锚=cur(renumberPages 按栈序立即重建为"其后首个真实页", 语义自洽)。
// (#15073) 普通文档(无任何页面层): 启用页面分层 — 原有图层归第1页(page=0),
// 新层归第2页(page=1); 已有页面层(曾启用)按 max+1 分配新页id。
Layer* EditorContext::addLayerOnNewPage(const std::string& name, int w, int h) {
    if (!pageMode()) {
        // (#15073) 普通文档 Ctrl+新建 = 启用/扩展页面分层
        bool hasPages = false;
        int maxPage = -1;
        for (auto& l : layers)
            if (l && l->page >= 0) { hasPages = true; maxPage = std::max(maxPage, l->page); }
        int newId;
        if (!hasPages) {
            // 首次启用: 原有图层全部归第1页
            for (auto& l : layers)
                if (l && l->page < 0) setLayerPage(*this, l.get(), 0);
            newId = 1;   // 新层归第2页
        } else {
            newId = maxPage + 1;
        }
        if (w <= 0) w = canvasW;
        if (h <= 0) h = canvasH;
        std::string nm = layerPagePrefix(newId) + layerNameStripAllPages(name);
        auto newLayer = std::make_unique<Layer>(ensureUniqueName(nm, -1), w, h);
        newLayer->page = newId;
        Layer* ptr = newLayer.get();
        int pos = (int)layers.size();   // 栈尾(新页组, 现有层之上)
        layers.insert(layers.begin() + pos, std::move(newLayer));
        insertedAnchors[newId] = -1;   // 锚=文档末尾(普通工程无真实页, renumber按栈序重建)
        activeLayerIdx = pos;
        multiSelectIndices.clear();
        sanitizeSelection();
        renumberPages();   // (#15073) 页组连续化(普通工程: 插入页 id 从 0 起分配)
        setDisplayPageExclusive(newId);   // 显示页=新页 → 联动独显(第1页隐藏, 新层显示)
        markDirty();
        dbgPrint("[editor] (#15073) Ctrl新建→普通工程启用页面分层: 现有层归第1页, 新层 page=%d\n", newId);
        return ptr;
    }
    if (w <= 0) w = canvasW;
    if (h <= 0) h = canvasH;
    int cur = currentEditPage();
    if (cur < 0) cur = pdfEditPage;
    int newId = allocInsertedPageId();
    int groupTop = -1;   // cur 页图层组的最顶层(最大下标) → 新层插其上方(组顶之后)
    for (int i = 0; i < (int)layers.size(); i++) {
        auto& l = layers[i];
        if (!l) continue;
        int p = l->page >= 0 ? l->page : pdfEditPage;
        if (p == cur) groupTop = i;
    }
    int pos = groupTop >= 0 ? groupTop + 1 : std::min(activeLayerIdx + 1, (int)layers.size());
    std::string nm = layerPagePrefix(newId) + layerNameStripAllPages(name);
    auto newLayer = std::make_unique<Layer>(ensureUniqueName(nm, -1), w, h);
    newLayer->page = newId;
    Layer* ptr = newLayer.get();
    layers.insert(layers.begin() + pos, std::move(newLayer));
    insertedAnchors[newId] = cur;   // 初始锚(renumber按栈序重建: 新页上方后首个真实页)
    activeLayerIdx = pos;
    multiSelectIndices.clear();
    sanitizeSelection();
    renumberPages();   // (#15007-3) 新增插入页后全局重编号(幂等, id/锚/前缀统一)
    setDisplayPageExclusive(newId);   // (#15073) 新页=显示页, 联动独显
    markDirty();
    dbgPrint("[editor] (#14960) Ctrl新建→插入新页 id=%d 锚点=%d 栈位置=%d\n", newId, cur, pos);
    return ptr;
}

bool EditorContext::deleteLayer(int idx) {
    if (idx < 0 || idx >= (int)layers.size() || layers.size() <= 1) return false;
    // 锁定图层不可删除 (未锁定视为普通图层可删除; 原图不再默认锁定)
    if (layers[idx] && layers[idx]->locked) return false;
    // (#2749) 被未应用调色范围链接的线框/蒙版图层不可删除 (调用方弹toast)
    if (layerLinkedByAdjust(idx)) return false;
    int delPage = (layers[idx] && layers[idx]->page >= 0) ? layers[idx]->page : pdfEditPage;   // (#14960)
    layers.erase(layers.begin() + idx);
    if (activeLayerIdx >= (int)layers.size()) activeLayerIdx = (int)layers.size() - 1;
    fixupSelectionAfterRemoval(idx);   // 多选索引随删除同步
    sanitizeSelection();
    // (#14960 规则1) 删除后页归属自动更新: 当前显示页随选中/活动层重映射自动切换;
    // 某页已无图层 → 「插入的新页」id 释放(后续 Ctrl 新建复用), 真实页号不动
    // (写回按现存图层分组分发, 空组不产生任何页操作)。
    if (pageMode() && delPage >= 0) {
        bool any = false;
        for (auto& l : layers)
            if (l && (l->page >= 0 ? l->page : pdfEditPage) == delPage) { any = true; break; }
        if (!any && delPage >= pdfSourcePages)
            dbgPrint("[editor] (#14960) 插入页 id=%d 已无图层 → 可复用\n", delPage);
    }
    renumberPages();   // (#15007-3) 删除后全局重编号(页组连续化/锚重建/名前缀)
    markDirty();
    return true;
}

// (#14072-3风主令) 删除所有选中图层: 降序逐个删除(前面索引不受影响),
// 锁定/被调色范围链接的图层跳过并按原因收集名称供调用方toast;
// 始终至少保留一个图层(与deleteLayer同规则)。
int EditorContext::deleteSelectedLayers(std::vector<std::string>* refusedLocked,
                                        std::vector<std::string>* refusedLinked) {
    std::vector<int> sel = getSelectedIndices();
    int deleted = 0;
    for (auto it = sel.rbegin(); it != sel.rend(); ++it) {
        int i = *it;
        if (i < 0 || i >= (int)layers.size()) continue;
        if (layers.size() <= 1) break;                       // 保留最后一个图层
        Layer* l = layers[i].get();
        if (!l) continue;
        if (l->locked) {
            if (refusedLocked) refusedLocked->push_back(l->name);
            continue;
        }
        if (layerLinkedByAdjust(i)) {
            if (refusedLinked) refusedLinked->push_back(l->name);
            continue;
        }
        if (deleteLayer(i)) deleted++;
    }
    return deleted;
}

bool EditorContext::layerLinkedByAdjust(int idx) const {
    if (idx < 0 || idx >= (int)layers.size() || !layers[idx]) return false;
    uint32_t id = layers[idx]->histId;
    if (!id) return false;
    for (auto& l : layers) {
        if (!l || l->adjust.isDefault()) continue;   // 无未应用参数 → 无范围语义
        for (uint32_t lid : l->adjust.maskLinks)
            if (lid == id) return true;
    }
    return false;
}

void EditorContext::syncAdjustMaskLinks(const std::vector<Layer*>& targets) {
    std::vector<uint32_t> links;
    for (int i : getSelectedIndices()) {
        if (i < 0 || i >= (int)layers.size()) continue;
        Layer* ml = layers[i].get();
        if (ml && (ml->isMaskLayer || ml->isCurveLayer || ml->isTextLayer) && ml->histId) links.push_back(ml->histId);
    }
    for (Layer* tl : targets) {
        if (!tl) continue;
        if (tl->adjust.isDefault()) tl->adjust.maskLinks.clear();
        else tl->adjust.maskLinks = links;
    }
}

std::vector<Layer*> EditorContext::resolveAdjustMaskLayers(const EditorAdjustData& a) const {
    std::vector<Layer*> out;
    for (uint32_t lid : a.maskLinks) {
        for (auto& l : layers) {
            if (l && l->histId == lid && (l->isMaskLayer || l->isCurveLayer || l->isTextLayer)) {
                out.push_back(l.get());
                break;
            }
        }
    }
    return out;
}

Layer* EditorContext::findLayerByHistId(uint32_t histId) {
    if (!histId) return nullptr;
    for (auto& l : layers) if (l && l->histId == histId) return l.get();
    return nullptr;
}

// ============================================================================
// (#3052) 图层继承 — S1-继承核心(数据结构与每帧对账)
// 物化语义: 继承层持有上游内容副本; 每帧对账(参考#2921 maskVecSig幂等模式):
//   上游变(≠inheritSrcSig)且自身未变(==inheritOwnSig) → 跟随拷贝;
//   自身变 → 保留(修改后记录差异, 快照对不动=差异持续记录);
//   双方相等 → 恢复跟随(快照对刷新)。
// 摆放/外观组同语义独立对账(直接字段比较)。快照对0=未初始化(载入/新建/
// 物化只初始化不拷贝 — 数据已在层里)。链式继承(A→B→C)逐层独立对账。
// ============================================================================

// 内容签名: 文本层=textItems量化哈希; 矢量curve层=layerVectorSignature;
// 非矢量curve层=同源字段哈希(锚点/标志/样式); 其余(普通/蒙版/image)=
// 像素块哈希(svgStackSignature写法: w/h+pixels+eraseMask, 8字节步进FNV)
static uint64_t inheritLayerContentSig(const Layer& l) {
    if (l.isTextLayer) return textItemsQuantHash(l.textItems);
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](uint64_t v) { h ^= v; h *= 1099511628211ull; };
    auto mixF = [&mix](float f) { uint32_t b; memcpy(&b, &f, 4); mix(b); };
    if (l.isCurveLayer) {
        if (l.isVectorLayer) return layerVectorSignature(l);
        mix(l.curveAnchors.size());
        for (size_t ci = 0; ci < l.curveAnchors.size(); ci++) {
            const auto& pts = l.curveAnchors[ci];
            mix(pts.size());
            mix((ci < l.curveOpen.size()) && l.curveOpen[ci] ? 1u : 0u);
            mix((ci < l.curveIsRect.size()) && l.curveIsRect[ci] ? 2u : 0u);
            mix((ci < l.curveInverted.size()) && l.curveInverted[ci] ? 8u : 0u);
            for (const auto& p : pts) { mixF(p.x); mixF(p.y); mixF(p.pressure); }
            if (ci < l.curveStyles.size()) {
                const auto& s = l.curveStyles[ci];
                mixF(s.size); mixF(s.hardness); mixF(s.opacity);
                mix((uint32_t)s.shape);
                for (int k = 0; k < 4; k++) {
                    mix(s.color[k]); mix(s.gc1[k]); mix(s.gc2[k]);
                }
                mix(s.gradFill ? 4u : 0u);
                mix((uint32_t)s.gradMode);
                mixF(s.gx1); mixF(s.gy1); mixF(s.gx2); mixF(s.gy2);
                mix(s.prSz ? 1u : 0u); mix(s.prOp ? 1u : 0u);
            }
        }
        return h;
    }
    mix((uint64_t)l.w << 32 | (uint64_t)l.h);
    if (!l.pixels.empty()) {
        mix(l.pixels.size());
        for (size_t i = 0; i + 8 <= l.pixels.size(); i += 8) {
            uint64_t v; memcpy(&v, l.pixels.data() + i, 8); mix(v);
        }
    }
    if (!l.eraseMask.empty()) {
        mix(0x1DEA5ull);   // eraseMask段标记(与pixels区分)
        mix(l.eraseMask.size());
        for (size_t i = 0; i + 8 <= l.eraseMask.size(); i += 8) {
            uint64_t v; memcpy(&v, l.eraseMask.data() + i, 8); mix(v);
        }
    }
    return h;
}

// 摆放快照: [offsetX,offsetY,fccOffX,fccOffY,rotation,scaleX,scaleY]
static void inheritSnapXf(float dst[7], const Layer& l) {
    dst[0] = l.offsetX; dst[1] = l.offsetY;
    dst[2] = l.fccOffX; dst[3] = l.fccOffY;
    dst[4] = l.rotation; dst[5] = l.scaleX; dst[6] = l.scaleY;
}
// 外观位打包: (visible?1:0)<<16 | (int)(opacity*255)
static uint32_t inheritLookOf(const Layer& l) {
    int op = (int)(l.opacity * 255.f);
    if (op < 0) op = 0;
    if (op > 255) op = 255;
    return (l.visible ? 1u : 0u) << 16 | (uint32_t)op;
}

// 内容物化: 上游内容深拷贝进继承层(按层类型字段互斥, 统一拷贝语义等价;
// 保留自身归宿字段 frame/page/name/isAnimationFrame 等), 全量置脏
static void inheritCopyContent(Layer& dst, const Layer& src) {
    dst.w = src.w; dst.h = src.h;
    dst.pixels = src.pixels;
    dst.eraseMask = src.eraseMask;
    dst.textItems = src.textItems;
    dst.curveAnchors = src.curveAnchors;
    dst.curveStyles = src.curveStyles;
    dst.curveIsRect = src.curveIsRect;
    dst.curveInverted = src.curveInverted;
    dst.curveOpen = src.curveOpen;
    dst.texDirty = true;
    dst.maskTexDirty = dst.hasEraseMask();
    if (dst.isCurveLayer) {
        dst.maskVecSig = 0;      // 强制maskVecSig对账重建(锚点已换)
        dst.vectorSig = 0;       // 矢量RT内容重渲
        dst.vectorDispSig = 0;
    }
    dst.markFullChange();        // 全内容变化(历史保守矩形+强制全量上传)
}

bool editorLayerSetInherit(EditorContext& ctx, int layerIdx, uint32_t targetHistId) {
    if (layerIdx < 0 || layerIdx >= (int)ctx.layers.size()) return false;
    Layer* l = ctx.layers[layerIdx].get();
    if (!l || targetHistId == 0) return false;
    Layer* src = ctx.findLayerByHistId(targetHistId);
    if (!src || src == l) return false;   // 目标失联/自指
    inheritCopyContent(*l, *src);
    l->inheritId = targetHistId;
    // 快照对初始化=当前双方状态(内容已物化; 摆放/外观保留自身=差异态)
    l->inheritSrcSig = inheritLayerContentSig(*src);
    l->inheritOwnSig = inheritLayerContentSig(*l);
    inheritSnapXf(l->inheritSrcXf, *src);
    inheritSnapXf(l->inheritOwnXf, *l);
    l->inheritSrcLook = inheritLookOf(*src);
    l->inheritOwnLook = inheritLookOf(*l);
    return true;
}

void editorInheritSync(EditorContext& ctx) {
    bool any = false;
    for (auto& ul : ctx.layers)
        if (ul && ul->inheritId) { any = true; break; }
    if (!any) return;   // 无继承层零开销

    for (auto& ul : ctx.layers) {
        Layer* l = ul.get();
        if (!l || l->inheritId == 0) continue;
        Layer* src = ctx.findLayerByHistId(l->inheritId);
        if (!src) {
            // 目标失联(上游被删/被合并): 清继承(数据保留=已塌实化), 快照对置0
            dbgPrint("[editor] (#3052) 继承失联→清除: 层\"%s\" 目标histId=%u\n",
                     l->name.c_str(), l->inheritId);
            l->inheritId = 0;
            l->inheritSrcSig = l->inheritOwnSig = 0;
            l->inheritSrcLook = l->inheritOwnLook = 0;
            memset(l->inheritSrcXf, 0, sizeof(l->inheritSrcXf));
            memset(l->inheritOwnXf, 0, sizeof(l->inheritOwnXf));
            continue;
        }
        // 环防护: 沿链向上(链式A→B→C), 回到自身=环 / 深度>64 → 跳过本层本轮
        bool skip = false;
        {
            Layer* up = src;
            int depth = 0;
            while (up->inheritId != 0) {
                if (++depth > 64) { skip = true; break; }
                Layer* next = ctx.findLayerByHistId(up->inheritId);
                if (!next) break;
                if (next == l) { skip = true; break; }
                up = next;
            }
        }
        if (skip) continue;

        // ── 内容组 ──
        const uint64_t srcSig = inheritLayerContentSig(*src);
        const uint64_t ownSig = inheritLayerContentSig(*l);
        if (l->inheritSrcSig == 0 && l->inheritOwnSig == 0) {
            // 首次对账(载入/新建): 只初始化快照对不拷贝(数据已在层里)
            l->inheritSrcSig = srcSig;
            l->inheritOwnSig = ownSig;
            inheritSnapXf(l->inheritSrcXf, *src);
            inheritSnapXf(l->inheritOwnXf, *l);
            l->inheritSrcLook = inheritLookOf(*src);
            l->inheritOwnLook = inheritLookOf(*l);
            continue;
        }
        if (srcSig == ownSig) {
            // 双方相等 → 恢复跟随(快照对刷新)
            l->inheritSrcSig = srcSig;
            l->inheritOwnSig = ownSig;
        } else if (srcSig != l->inheritSrcSig && ownSig == l->inheritOwnSig) {
            // 上游变且自身未变 → 跟随拷贝
            inheritCopyContent(*l, *src);
            l->inheritSrcSig = l->inheritOwnSig = srcSig;
            dbgPrint("[editor] (#3052) 继承跟随: 层\"%s\"←上游histId=%u\n",
                     l->name.c_str(), l->inheritId);
            ctx.markSceneDirtyFull();
            ctx.markDirty();
            g_viewer.needsUpdate = true;
        }
        // else: 自身变 → 保留(快照对不动, 差异持续记录)

        // ── 摆放组(直接字段比较, 同语义) ──
        {
            float srcXf[7], ownXf[7];
            inheritSnapXf(srcXf, *src);
            inheritSnapXf(ownXf, *l);
            if (memcmp(srcXf, ownXf, sizeof(srcXf)) == 0) {
                memcpy(l->inheritSrcXf, srcXf, sizeof(srcXf));
                memcpy(l->inheritOwnXf, ownXf, sizeof(ownXf));
            } else if (memcmp(srcXf, l->inheritSrcXf, sizeof(srcXf)) != 0 &&
                       memcmp(ownXf, l->inheritOwnXf, sizeof(ownXf)) == 0) {
                l->offsetX = src->offsetX; l->offsetY = src->offsetY;
                l->fccOffX = src->fccOffX; l->fccOffY = src->fccOffY;
                l->rotation = src->rotation;
                l->scaleX = src->scaleX; l->scaleY = src->scaleY;
                memcpy(l->inheritSrcXf, srcXf, sizeof(srcXf));
                memcpy(l->inheritOwnXf, srcXf, sizeof(srcXf));
                ctx.markSceneDirtyFull();
                ctx.markDirty();
                g_viewer.needsUpdate = true;
            }
        }
        // ── 外观组(直接字段比较, 同语义) ──
        {
            const uint32_t srcLook = inheritLookOf(*src);
            const uint32_t ownLook = inheritLookOf(*l);
            if (srcLook == ownLook) {
                l->inheritSrcLook = srcLook;
                l->inheritOwnLook = ownLook;
            } else if (srcLook != l->inheritSrcLook &&
                       ownLook == l->inheritOwnLook) {
                l->visible = src->visible;
                l->opacity = src->opacity;
                l->inheritSrcLook = l->inheritOwnLook = srcLook;
                ctx.markSceneDirtyFull();
                ctx.markDirty();
                g_viewer.needsUpdate = true;
            }
        }
    }
}

Layer* EditorContext::duplicateLayer(int idx) {
    if (idx < 0 || idx >= (int)layers.size()) return nullptr;
    auto c = layers[idx]->clone();
    // (#2755/#13499) 复制命名沿用编号规则(剥掉尾部数字取前缀→"prefix<id>"), 禁止同名
    const std::string& src = layers[idx]->name;
    size_t t = src.size();
    while (t > 0 && src[t-1] >= '0' && src[t-1] <= '9') t--;
    std::string prefix = t > 0 ? src.substr(0, t) : src;
    c->name = uniqueLayerName(prefix);
    Layer* p = c.get();
    layers.insert(layers.begin() + idx + 1, std::move(c));
    fixupSelectionAfterInsert(idx + 1, 1);   // 多选索引随插入上移(#2745)
    activeLayerIdx = idx + 1;
    sanitizeSelection();
    markDirty();
    return p;
}

void EditorContext::mergeVisible() {
    // (#2739) GPU合成: 可见层(含mask擦除)→画布RT→单次回读unpremul写结果层pixels
    editorSyncGpuPixels();   // 源层pixels同步(被删层的undo快照基线)
    std::vector<uint8_t> buf((size_t)canvasW * canvasH * 4, 0);
    // (#14960) 页归属文档: "合并可见"只合并当前显示页的图层, 其他页图层原样保留 —
    // 与显示口径一致(跨页压扁会把全部页内容堆到一页写回, 属数据损失)
    std::vector<Layer*> subset;
    int curPage = -1;
    if (pageMode()) {
        curPage = currentEditPage();
        for (auto& l : layers)
            if (l && layerOnDisplayPage(*this, l.get())) subset.push_back(l.get());
    }
    if (!editorGpuCompositeCore(layers, subset.empty() ? nullptr : &subset, render::INVALID_TEX,
                                canvasW, canvasH, 0.f, 0.f, buf.data())) {
        dbgPrint("[editor] mergeVisible: GPU合成失败, 中止合并(无CPU逐像素回退 #2739红线)\n");
        return;   // 破坏性操作: 失败宁可不做, 不清层
    }
    if (curPage >= 0) {
        int groupBottom = -1;
        std::vector<int> kill;
        for (int i = 0; i < (int)layers.size(); i++) {
            auto& l = layers[i];
            if (!l) continue;
            int p = l->page >= 0 ? l->page : pdfEditPage;
            if (p == curPage) { if (groupBottom < 0) groupBottom = i; kill.push_back(i); }
        }
        for (auto it = kill.rbegin(); it != kill.rend(); ++it) layers.erase(layers.begin() + *it);
        std::string nm = ensureUniqueName(layerPagePrefix(curPage) + uniqueLayerName(_("图层")), -1);
        auto nl = std::make_unique<Layer>(nm, canvasW, canvasH);
        std::memcpy(nl->pixels.data(), buf.data(), buf.size());
        nl->markFullChange();
        nl->texDirty = true;
        nl->page = curPage;   // 合并结果归宿当前页(写回仍按 page 分发)
        int pos = groupBottom < 0 ? (int)layers.size() : std::min(groupBottom, (int)layers.size());
        layers.insert(layers.begin() + pos, std::move(nl));
        activeLayerIdx = pos;
    } else {
        layers.clear();
        auto l = std::make_unique<Layer>(uniqueLayerName(_("图层")), canvasW, canvasH);
        std::memcpy(l->pixels.data(), buf.data(), buf.size());
        l->markFullChange();          // undo增量: 全图合成结果(联动全量上传)
        l->texDirty = true;
        layers.push_back(std::move(l));
        activeLayerIdx = 0;
    }
    multiSelectIndices.clear();   // 图层重建: 多选全部失效
    sanitizeSelection();
    renumberPages();   // (#15007-3) 合并可见删除当前页全部层后全局重编号(幂等)
    g_viewer.needsUpdate = true;  // (#2739) GPU合成后显示实时刷新
    markDirty();
}

// 辅助: 合并两个mask图层 (半透明橡皮擦叠加: combined = 1-(1-a)*(1-b))
static void mergeMaskLayers(Layer* dst, const Layer* src){
    if(!dst||!src)return;
    if(!dst->hasEraseMask())dst->initEraseMask();
    if(!src->hasEraseMask())return;
    // (#3046) 有效偏移差(effOff含offset平移): mask合并按实际显示位置对齐
    int ox=(int)src->effOffX()-(int)dst->effOffX(), oy=(int)src->effOffY()-(int)dst->effOffY();
    int sx=std::max(0,-ox), ex=std::min(src->w, dst->w-ox);
    int sy=std::max(0,-oy), ey=std::min(src->h, dst->h-oy);
    // 精确变化区域 = 两个图层有效重叠区(src偏移映射到dst坐标)
    int cx0 = std::max(0, sx+ox), cy0 = std::max(0, sy+oy);
    int cx1 = std::min(dst->w-1, ex-1+ox), cy1 = std::min(dst->h-1, ey-1+oy);
    for(int y=sy;y<ey;y++){
        for(int x=sx;x<ex;x++){
            int di=(y+oy)*dst->w+(x+ox);
            int si=y*src->w+x;
            // 半透明橡皮擦叠加: combined = 1 - (1-a)*(1-b)
            { int a=dst->eraseMask[di], b=src->eraseMask[si];
              dst->eraseMask[di]=(uint8_t)(255-(255-a)*(255-b)/255); }
        }
    }
    if(cx0<=cx1&&cy0<=cy1) dst->markChangeRect(cx0,cy0,cx1,cy1);
    else dst->markFullChange();
    dst->texDirty=true;
    dst->maskTexDirty=true;
    dst->invalidateMaskDirtyRect(); // 全量修改: 强制下次全量上传
}

// 辅助: 合并两个curve图层 (eraseMask取最大值 + 合并所有曲线锚点)
static void mergeCurveLayers(Layer* dst, const Layer* src){
    if(!dst||!src)return;
    mergeMaskLayers(dst,src); // curve图层的mask也合并
    // 锚点/样式等逐条拼接(src层曲线追加到dst层尾=遮盖序在上)
    for(size_t ci=0;ci<src->curveAnchors.size();ci++){
        dst->curveAnchors.push_back(src->curveAnchors[ci]);
        if(ci<src->curveIsRect.size())dst->curveIsRect.push_back(src->curveIsRect[ci]);
        if(ci<src->curveInverted.size())dst->curveInverted.push_back(src->curveInverted[ci]);
        if(ci<src->curveOpen.size())dst->curveOpen.push_back(src->curveOpen[ci]);
        if(ci<src->curveStyles.size())dst->curveStyles.push_back(src->curveStyles[ci]);
    }
    // (#2820/#14009-5) 源层含矢量线框 → 合并结果为矢量图线框图层
    if(src->isVectorLayer)dst->isVectorLayer=true;
}

// (#2830) editor_ui共用: 曲线层合并(src曲线并入dst, mergeDown曲线分支同款)
void editorMergeCurveLayers(Layer* dst, const Layer* src){
    mergeCurveLayers(dst, src);
}

// (#2755/#13496) 合并选中的图层(右键菜单「合并图层」): 选中层按类型同类各合成一个图层
//   组0=普通像素 / 组1=蒙版 / 组2=线框正选 / 组3=线框反选; 每组>=2成员才合成,
//   结果落在组内最底部(最小原始索引)位置, 其余层的相对上下顺序不变。
//   独立保留原样: 未选中层 + 选中但豁免(隐藏/锁定/导入文件层/动画帧层)。
//   GPU合成失败 → 本组逐层原样保留(#2739红线: 无CPU逐像素回退)。
//   返回false=选中<2或无同类可合成(结构不变, 调用方toast不入历史)
bool EditorContext::mergeSelectedLayers() {
    sanitizeSelection();
    std::vector<int> sel = getSelectedIndices();      // 升序(多选为空时=活动层)
    if (sel.size() < 2) return false;
    // (#2944 规则5·父#2923) 图层自动合并不得跨页面: 选中集页归宿不一致 → 拒绝
    // (跨页合并会把多页内容压扁到一层, 页归宿语义丢失)。
    if (pageMode()) {
        int p0 = -1;
        for (int i : sel) {
            Layer* l = (i >= 0 && i < (int)layers.size()) ? layers[i].get() : nullptr;
            if (!l) continue;
            int p = l->page >= 0 ? l->page : pdfEditPage;
            if (p0 < 0) p0 = p;
            else if (p != p0) return false;
        }
    }
    editorSyncGpuPixels();   // (#2739) 被并层pixels同步(undo快照基线正确性)
    Layer* activePtr = (activeLayerIdx >= 0 && activeLayerIdx < (int)layers.size())
                       ? layers[activeLayerIdx].get() : nullptr;

    // 结果槽: order=原始位置(排序键), containsActive=含合并前活动层, fromSelection=来自选中集
    struct MSlot {
        int order = 0;
        bool containsActive = false;
        bool fromSelection = false;
        std::unique_ptr<Layer> layer;
    };
    std::vector<MSlot> slots;

    // 分类: 0=普通像素, 1=蒙版, 2=线框正选, 3=线框反选, 4=矢量图正选, 5=矢量图反选,
    // 6=文本层(#2947: textItems 拼接同类合并)
    // (#14072-6) 矢量图与普通线框不可跨类型合并(锚点语义+渲染管线不同)
    auto groupOf = [](const Layer* l) -> int {
        if (!l) return -1;
        if (l->isTextLayer) return 6;
        if (l->isCurveLayer) {
            if (l->isVectorLayer) return l->inverted ? 5 : 4;
            return l->inverted ? 3 : 2;
        }
        return l->isMaskLayer ? 1 : 0;
    };

    std::vector<std::pair<int, Layer*>> groups[7]; // sel升序收集 → 组内首个=最底部原始位置
    // (#2974) 帧组隔离判定(选中集级, 循环外): 选中集帧层 frame 集合 — 单一帧号
    // 且无背景层混选 → 帧层可参与合并(帧内合成, 结果归组); 跨帧组/混选 → 豁免
    int selFrameSingle = -2;   // -2=未见帧层, -1=跨帧混选, >=0=唯一帧号
    for (int si : sel) {
        Layer* sfl = (si >= 0 && si < (int)layers.size()) ? layers[si].get() : nullptr;
        if (!sfl || !sfl->isAnimationFrame || sfl->frame < 0) continue;
        if (selFrameSingle == -2) selFrameSingle = sfl->frame;
        else if (selFrameSingle != sfl->frame) { selFrameSingle = -1; break; }
    }
    if (selFrameSingle >= 0) for (int si : sel) {
        Layer* sfl = (si >= 0 && si < (int)layers.size()) ? layers[si].get() : nullptr;
        if (sfl && !sfl->isAnimationFrame) { selFrameSingle = -1; break; }   // 与背景层混选
    }
    const bool frameMergeOK = (selFrameSingle >= 0);
    for (int i : sel) {
        Layer* l = layers[i].get();
        if (!l) continue;
        // 豁免层: 结构必须原样保留(不参与同类合并)
        // (#14072-7) 可见性不再阻挡合并(风主令): 隐藏层同样参与合并;
        // 合并结果可见性=成员中任一可见
        if (l->locked || l->isImported || (l->isAnimationFrame && !frameMergeOK)) {
            slots.push_back({i, l == activePtr, true, std::move(layers[i])});
            continue;
        }
        int g = groupOf(l);
        if (g >= 0) groups[g].emplace_back(i, l);
    }

    bool merged = false;
    // 像素/蒙版组: GPU alpha-over合成(蒙版组includeMasks=true, #2750蒙版=完整RGBA口径)
    auto compositeGroup = [&](int type, std::vector<std::pair<int, Layer*>>& g) {
        if (g.empty()) return;
        bool ca = false;
        for (auto& m : g) if (m.second == activePtr) { ca = true; break; }
        bool anyVis = false;   // (#14072-7) 合并结果可见性=成员任一可见
        for (auto& m : g) if (m.second->visible) { anyVis = true; break; }
        const int order = g[0].first;
        if (g.size() == 1) { // 该类型只有一个成员: 无需合成, 原样保留
            slots.push_back({order, ca, true, std::move(layers[g[0].first])});
            return;
        }
        std::vector<std::unique_ptr<Layer>> pend;
        pend.reserve(g.size());
        for (auto& m : g) pend.push_back(std::move(layers[m.first]));
        const bool asMask = (type == 1);
        std::vector<uint8_t> buf((size_t)canvasW * canvasH * 4, 0);
        if (!editorGpuCompositeCore(pend, nullptr, render::INVALID_TEX,
                                    canvasW, canvasH, 0.f, 0.f, buf.data(), asMask)) {
            dbgPrint("[editor#2755] 合并图层: %s组GPU合成失败, 本组保持独立\n",
                     asMask ? "蒙版" : "像素");
            int oi = order;
            for (auto& ml : pend) slots.push_back({oi++, ml.get() == activePtr, true, std::move(ml)});
            return;
        }
        auto l = std::make_unique<Layer>(
            uniqueLayerName(asMask ? _("蒙版") : _("图层")), canvasW, canvasH);
        std::memcpy(l->pixels.data(), buf.data(), buf.size());
        if (asMask) l->isMaskLayer = true;   // (#2750) 蒙版层=完整RGBA像素+标记
        l->visible = anyVis;                 // (#14072-7) 结果可见性=成员任一可见
        l->texDirty = true;
        // undo增量: 继承首个源层身份 + 变化区=参与合并层的并集
        l->histId = pend[0]->histId;
        bool any = false; int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
        for (auto& ml : pend) {
            if (ml->changeRectValid) {
                any = true;
                x0 = std::min(x0, ml->changeMinX); y0 = std::min(y0, ml->changeMinY);
                x1 = std::max(x1, ml->changeMaxX); y1 = std::max(y1, ml->changeMaxY);
            } else {
                any = true; x0 = y0 = 0; x1 = canvasW - 1; y1 = canvasH - 1; break; // 有层未跟踪→保守全图
            }
        }
        if (any) l->markChangeRect(x0, y0, x1, y1);
        // (#14960) 合并结果归宿=组内最底部成员的页(名称前缀同步; 源层已move出槽)
        setLayerPage(*this, l.get(), pend[0] ? pend[0]->page : -1);
        // (#2974) 帧归宿继承: 单帧组内合并 → 结果归该帧组(帧属性继承首源层)
        if (frameMergeOK && pend[0] && pend[0]->isAnimationFrame) {
            l->isAnimationFrame = true;
            l->frame = selFrameSingle;
            l->frameDelay = pend[0]->frameDelay;
            l->frameInterp = pend[0]->frameInterp;
            memcpy(l->frameSpline, pend[0]->frameSpline, sizeof l->frameSpline);   // (#3067 F5)
            l->frameRepeat = pend[0]->frameRepeat;
            l->frameAdditive = pend[0]->frameAdditive;
            l->frameMetadata = pend[0]->frameMetadata;
        }
        // (#2944图像层) 成员含 PDF 图像层 → 结果为画布化像素层, 标记 pdfImage
        // (无基线 hash/矩阵) → 写回以自有图像对象重建, 内容不丢
        for (auto& ml : pend) {
            if (ml && ml->pdfImage) {
                l->pdfImage = true;
                l->pdfImgHash.clear();
                l->pdfImgMat.clear();
                l->pdfImgBaseOffX = l->pdfImgBaseOffY = 0;
                l->pdfImgBaseScaleX = l->pdfImgBaseScaleY = 1;
                break;
            }
        }
        slots.push_back({order, ca, true, std::move(l)});
        merged = true;
    };
    compositeGroup(0, groups[0]);
    compositeGroup(1, groups[1]);

    // 线框组: eraseMask取最大+锚点合并(无CPU/GPU像素合成开销); 正选/反选各成一个层
    // (#14072-6) 矢量图组(4/5)与普通线框组(2/3)各自独立合并, 互不跨类型
    auto curveGroup = [&](int type, std::vector<std::pair<int, Layer*>>& g) {
        if (g.empty()) return;
        bool ca = false;
        for (auto& m : g) if (m.second == activePtr) { ca = true; break; }
        bool anyVis = false;   // (#14072-7) 合并结果可见性=成员任一可见
        for (auto& m : g) if (m.second->visible) { anyVis = true; break; }
        const int order = g[0].first;
        if (g.size() == 1) { slots.push_back({order, ca, true, std::move(layers[g[0].first])}); return; }
        bool allText = true;
        for (auto& m : g) if (!m.second->isTextMask) { allText = false; break; }
        const bool inv = (type == 3 || type == 5);
        const bool vec = (type >= 4);
        // #13680 层名禁操作用语: "线框合并"→"线框NN"; 反选=基础名+序号+"(反选)"状态描述
        // (#14072-6) 矢量组命名"矢量图<id>"(i18n, 与建层/自立命名同语义)
        auto mc = std::make_unique<Layer>(
            vec ? nextVectorLayerName(*this, true)
                : (uniqueLayerName(allText ? _("文字蒙版") : _("线框")) +
                   (inv ? (std::string("(") + _("反选") + ")") : std::string())),
            canvasW, canvasH);
        mc->isCurveLayer = true;
        mc->isTextMask = allText && !vec;   // 矢量组恒非文字蒙版
        mc->isVectorLayer = vec;            // (#14072-6) 矢量组合并结果=矢量图层
        mc->inverted = inv;
        mc->visible = anyVis;               // (#14072-7) 结果可见性=成员任一可见
        mc->initEraseMask();
        // 源层move出槽(置空): 尾部"未选中层"循环按非空槽回收, 不置空会原样放回=旧层未删除
        std::vector<std::unique_ptr<Layer>> pend;
        pend.reserve(g.size());
        for (auto& m : g) pend.push_back(std::move(layers[m.first]));
        for (auto& p : pend) mergeCurveLayers(mc.get(), p.get()); // 源层随pend析构释放
        mc->texDirty = true; mc->maskTexDirty = true; mc->invalidateMaskDirtyRect();
        mc->histId = g[0].second->histId; // 继承首个源层身份(move后裸指针仍指向该层, pend存活期内有效)
        // (#14960) 合并结果归宿=组内最底部成员的页(名称前缀同步)
        setLayerPage(*this, mc.get(), g[0].second ? g[0].second->page : -1);
        // (#2974) 帧归宿继承(同compositeGroup)
        if (frameMergeOK && g[0].second && g[0].second->isAnimationFrame) {
            mc->isAnimationFrame = true;
            mc->frame = selFrameSingle;
            mc->frameDelay = g[0].second->frameDelay;
            mc->frameInterp = g[0].second->frameInterp;
            memcpy(mc->frameSpline, g[0].second->frameSpline, sizeof mc->frameSpline);   // (#3067 F5)
            mc->frameRepeat = g[0].second->frameRepeat;
            mc->frameAdditive = g[0].second->frameAdditive;
            mc->frameMetadata = g[0].second->frameMetadata;
        }
        slots.push_back({order, ca, true, std::move(mc)});
        merged = true;
    };
    curveGroup(2, groups[2]);
    curveGroup(3, groups[3]);
    curveGroup(4, groups[4]);   // (#14072-6) 矢量图正选组
    curveGroup(5, groups[5]);   // (#14072-6) 矢量图反选组

    // (#2947) 文本层组: textItems 底→顶拼接后重烘焙像素缓存(同类自动合并需求①)
    auto textGroup = [&](std::vector<std::pair<int, Layer*>>& g) {
        if (g.empty()) return;
        bool ca = false;
        for (auto& m : g) if (m.second == activePtr) { ca = true; break; }
        bool anyVis = false;
        for (auto& m : g) if (m.second->visible) { anyVis = true; break; }
        const int order = g[0].first;
        if (g.size() == 1) { slots.push_back({order, ca, true, std::move(layers[g[0].first])}); return; }
        auto ml = std::make_unique<Layer>(uniqueLayerName(_("文本图层")), canvasW, canvasH);
        ml->isTextLayer = true;
        ml->visible = anyVis;
        ml->pixels.assign((size_t)canvasW * canvasH * 4, 0);
        for (auto& m : g)
            for (const auto& it : m.second->textItems) ml->textItems.push_back(it);
        // (#15112) 逐层谓词: 残底−stratum keep(合并新层继承项未编辑→分层像素承载)
        const std::vector<int> bs = editorTextBakeApplied(
            g[0].second ? g[0].second->page : pdfEditPage, *ml);
        fccedit::bakeTextItems(ml->textItems, ml->pixels.data(), canvasW, canvasH,
                               bs.empty() ? nullptr : &bs);
        ml->texDirty = true;
        ml->histId = g[0].second->histId;                       // 继承首个源层身份
        ml->markChangeRect(0, 0, canvasW - 1, canvasH - 1);
        setLayerPage(*this, ml.get(), g[0].second ? g[0].second->page : -1);
        // (#2974) 帧归宿继承(同compositeGroup)
        if (frameMergeOK && g[0].second && g[0].second->isAnimationFrame) {
            ml->isAnimationFrame = true;
            ml->frame = selFrameSingle;
            ml->frameDelay = g[0].second->frameDelay;
            ml->frameInterp = g[0].second->frameInterp;
            memcpy(ml->frameSpline, g[0].second->frameSpline, sizeof ml->frameSpline);   // (#3067 F5)
            ml->frameRepeat = g[0].second->frameRepeat;
            ml->frameAdditive = g[0].second->frameAdditive;
            ml->frameMetadata = g[0].second->frameMetadata;
        }
        for (auto& m : g) layers[m.first].reset();              // 源层出槽
        slots.push_back({order, ca, true, std::move(ml)});
        merged = true;
    };
    textGroup(groups[6]);

    // 未选中层: 原样保留(位置不变); 已移走/被并的源层槽为空则跳过
    for (size_t i = 0; i < layers.size(); i++) {
        if (!layers[i]) continue;
        slots.push_back({(int)i, layers[i].get() == activePtr, false, std::move(layers[i])});
    }

    // 按原始顺序稳定排序还原图层位置
    std::stable_sort(slots.begin(), slots.end(),
        [](const MSlot& a, const MSlot& b) { return a.order < b.order; });

    std::vector<std::unique_ptr<Layer>> result;
    int newActiveIdx = -1;
    std::set<int> newSel;
    for (auto& s : slots) {
        int idx = (int)result.size();
        if (s.fromSelection) newSel.insert(idx);   // 选中集映射到合并后的结果层(仍可继续操作)
        if (s.containsActive && newActiveIdx < 0) newActiveIdx = idx;
        result.push_back(std::move(s.layer));
    }
    layers = std::move(result);
    multiSelectIndices = std::move(newSel);
    if (newActiveIdx >= 0) activeLayerIdx = newActiveIdx;
    sanitizeSelection();   // (#2745) 结构重排后选中/活动层一致性自愈
    if (!merged) return false;   // 无同类产物=结构未变: 调用方不入历史
    renumberPages();   // (#15007-3) 合并删除源层后全局重编号(幂等: 插入页组连续化/名前缀)
    g_viewer.needsUpdate = true; // (#2739) GPU合成后显示实时刷新
    markDirty();
    return true;
}

void EditorContext::mergeDown(int idx) {
    if (idx <= 0 || idx >= (int)layers.size()) return;
    Layer* top = layers[idx].get();
    if(!top) return;

    // curve图层: 跨图层向下寻找最近的同类型(正选/反选)curve图层合并
    if(top->isCurveLayer){
        // (#2944 规则5) 合并不得跨页面: 跨页目标层跳过(继续向下找同页同类)
        const int tp = top->page >= 0 ? top->page : pdfEditPage;
        for(int bot2=idx-1;bot2>0;bot2--){
            if(layers[bot2]&&layers[bot2]->isCurveLayer){
                Layer* botL=layers[bot2].get();
                // 跨页不合并(#2944 规则5)
                if(pageMode() && (botL->page >= 0 ? botL->page : pdfEditPage) != tp)
                    continue;
                // 正选和反选不可合并
                if(botL->inverted!=top->inverted) continue;
                // (#14072-6) 线框/矢量图不可跨类型合并(锚点语义+渲染管线不同)
                if(botL->isVectorLayer!=top->isVectorLayer) continue;
                mergeCurveLayers(botL,top);
                botL->texDirty=true;
                botL->maskTexDirty=true;
                botL->invalidateMaskDirtyRect();
                layers.erase(layers.begin()+idx);
                // 维持选中状态: 被合并的层→指向合并目标bot2, 上方的层→下移
                if(activeLayerIdx==idx) activeLayerIdx=bot2;
                else if(activeLayerIdx>idx) activeLayerIdx--;
                fixupSelectionAfterRemoval(idx);   // 多选索引随删除同步
                sanitizeSelection();
                markDirty();
                return;
            }
        }
        return; // 没有其他curve图层可合并
    }

    // (#2947) 文本层向下合并: 同页最近的文本层拼接 textItems 并重烘焙像素缓存
    if (top->isTextLayer) {
        const int tp = top->page >= 0 ? top->page : pdfEditPage;
        for (int bot2 = idx - 1; bot2 > 0; bot2--) {
            Layer* botL = layers[bot2].get();
            if (!botL || !botL->isTextLayer) continue;
            if (pageMode() && (botL->page >= 0 ? botL->page : pdfEditPage) != tp) continue;
            if (botL->locked || top->locked) return;
            int base = (int)botL->textItems.size();
            for (auto& it : top->textItems) botL->textItems.push_back(it);
            if (botL->w != canvasW || botL->h != canvasH) { botL->w = canvasW; botL->h = canvasH; }
            botL->pixels.assign((size_t)canvasW * canvasH * 4, 0);
            // (#15112) 逐层谓词: 残底−stratum keep
            const std::vector<int> bs = editorTextBakeApplied(tp, *botL);
            fccedit::bakeTextItems(botL->textItems, botL->pixels.data(), canvasW, canvasH,
                                   bs.empty() ? nullptr : &bs);
            botL->texDirty = true;
            botL->markFullChange();
            layers.erase(layers.begin() + idx);
            // 焦点项随合并映射(被并层的项落在目标层 base 之后)
            if (textParams.focusLayer == idx) { textParams.focusLayer = bot2; textParams.focusItem += base; }
            else if (textParams.focusLayer > idx) textParams.focusLayer--;
            if (activeLayerIdx == idx) activeLayerIdx = bot2;
            else if (activeLayerIdx > idx) activeLayerIdx--;
            fixupSelectionAfterRemoval(idx);
            sanitizeSelection();
            renumberPages();   // (#15007-3) 合并删除文本层后全局重编号(幂等)
            markDirty();
            return;
        }
        return;
    }

    Layer* bot = layers[idx-1].get();
    // 锁定图层不可合并
    if ((top->locked) || (bot->locked)) return;
    // 拒绝混合类型合并: mask层只能合并mask层, 普通层只能合并普通层
    if (top->isCurveLayer != bot->isCurveLayer) return;
    if (top->isMaskLayer != bot->isMaskLayer) return;
    // (#2944 规则5) 合并不得跨页面: 上下层页归宿不同 → 拒绝
    if (pageMode() && (top->page >= 0 ? top->page : pdfEditPage) !=
                      (bot->page >= 0 ? bot->page : pdfEditPage)) return;
    // (#3046) 相对有效偏移(effOff含offset平移; 与GPU合并路径orgX折算同口径)
    int ox = (int)(top->effOffX() - bot->effOffX()), oy = (int)(top->effOffY() - bot->effOffY());
    int sx = std::max(0,-ox), ex = std::min(top->w, bot->w-ox);
    int sy = std::max(0,-oy), ey = std::min(top->h, bot->h-oy);
    if (top->isCurveLayer && bot->isCurveLayer) {
        // curve图层合并: 半透明橡皮擦叠加 (combined = 1-(1-a)*(1-b))
        if (!bot->hasEraseMask()) bot->initEraseMask();
        for (int y = sy; y < ey; y++) {
            for (int x = sx; x < ex; x++) {
                int di = (y+oy)*bot->w+(x+ox);
                int si = y*top->w+x;
                // 半透明橡皮擦叠加: combined = 1 - (1-a)*(1-b)
                int a = bot->eraseMask[di], b = top->eraseMask[si];
                bot->eraseMask[di] = (uint8_t)(255-(255-a)*(255-b)/255);
            }
        }
        // curve图层: 合并所有曲线锚点
        for(const auto&curve:top->curveAnchors)bot->curveAnchors.push_back(curve);
        for(bool r:top->curveIsRect)bot->curveIsRect.push_back(r);
        for(bool i:top->curveInverted)bot->curveInverted.push_back(i);
        // undo增量: 变化区域=top层内容在bot坐标中的覆盖范围(精确)
        if (sx<=ex-1 && sy<=ey-1)
            bot->markChangeRect(sx+ox, sy+oy, ex-1+ox, ey-1+oy);
    } else {
        // 普通图层/蒙版图层合并(#2750: 蒙版层=完整RGBA像素): (#2739)GPU合成 —
        // RT=bot层空间, bot纹理铺底+top带MVP(含rotation/scale, 相对偏移=显示
        // 口径)Normal over, 单次回读unpremul写bot->pixels
        editorSyncGpuPixels();   // top层pixels同步(被删层的undo快照基线)
        if (bot->texDirty) { bot->uploadTexture(); markSceneDirtyFull(); }
        if (top->texDirty) { top->uploadTexture(); markSceneDirtyFull(); }
        if (bot->pixels.size() < (size_t)bot->w * bot->h * 4)
            bot->pixels.assign((size_t)bot->w * bot->h * 4, 0);   // GPU后备底图无CPU像素: 落点分配
        if (!bot->texHandle || !top->texHandle) {
            dbgPrint("[editor] mergeDown: 层纹理无效, 中止合并\n");
            return;
        }
        std::vector<Layer*> tops{top};
        if (!editorGpuCompositeCore(layers, &tops, (render::TexHandle)bot->texHandle,
                                    bot->w, bot->h, bot->effOffX(), bot->effOffY(),   // (#3046) RT原点=bot有效摆放
                                    bot->pixels.data(), bot->isMaskLayer)) {
            dbgPrint("[editor] mergeDown: GPU合成失败, 中止合并(无CPU逐像素回退 #2739红线)\n");
            return;   // 破坏性操作: 失败宁可不做, 不删层
        }
        // undo增量+上传区域: 无变换=平移矩形(同旧CPU精确口径); 变换层=保守bbox
        int bx0, by0, bx1, by1;
        layerCoverBBox(top, top->effOffX() - bot->effOffX(), top->effOffY() - bot->effOffY(),
                       bot->w, bot->h, bx0, by0, bx1, by1);
        if (bx0 <= bx1 && by0 <= by1) {
            bot->markChangeRect(bx0, by0, bx1, by1);
            bot->markDirtyRect(bx0, by0, bx1, by1);  // 上传区域同步(防局部上传残留)
        }
    }
    // (#2944图像层) top=PDF图像层并入普通bot → bot 标 pdfImage(无基线) → 写回重建
    // (bot 原为图像层则 markChangeRect 已置 pdfImgEdited; 原为画布层则此处转图像层)
    if (top->pdfImage && !bot->isCurveLayer && !bot->pdfImage) {
        bot->pdfImage = true;
        bot->pdfImgHash.clear();
        bot->pdfImgMat.clear();
        bot->pdfImgBaseOffX = bot->pdfImgBaseOffY = 0;
        bot->pdfImgBaseScaleX = bot->pdfImgBaseScaleY = 1;
    }
    bot->texDirty = true;
    if (bot->isCurveLayer) { bot->maskTexDirty = true; bot->invalidateMaskDirtyRect(); }
    layers.erase(layers.begin() + idx);
    // 维持选中状态: 被合并的层→指向合并目标idx-1, 上方的层→下移
    if(activeLayerIdx==idx) activeLayerIdx=idx-1;
    else if(activeLayerIdx>idx) activeLayerIdx--;
    fixupSelectionAfterRemoval(idx);   // 多选索引随删除同步
    sanitizeSelection();
    renumberPages();   // (#15007-3) 合并删除层后全局重编号(幂等: 页组连续化/名前缀)
    g_viewer.needsUpdate = true;       // (#2739) GPU合成后显示实时刷新
    markDirty();
}

void EditorContext::moveLayer(int from, int to, bool crossPage) {
    if (from<0||from>=(int)layers.size()||to<0||to>=(int)layers.size()||from==to) return;
    // 锁定图层不可移动位置 (未锁定视为普通图层可移动; 原图不再默认锁定)
    if (layers[from] && layers[from]->locked) return;
    if (layers[to] && layers[to]->locked) return;
    auto l = std::move(layers[from]);
    layers.erase(layers.begin()+from);
    layers.insert(layers.begin()+to, std::move(l));
    fixupSelectionAfterMove(from, to);   // (#2745) 重排后多选索引/活动层重映射
    activeLayerIdx = to;                 // 拖拽/上移下移: 活动层=被移动层
    // (#14960 规则1/2) 页归属随栈位置重算(通用, 不特化 pdf):
    //  - 落在同页图层组内 → 归宿不变
    //  - 跨出原页且原页还有别的图层(部分搬走) → 「新页面插入」=同页图层分离
    //  - 跨出原页且原页只剩它自己(整组搬走) → 跟随目标页(优先上邻组)
    if (pageMode()) {
        Layer* mv = layers[to].get();
        int p0 = mv && mv->page >= 0 ? mv->page : pdfEditPage;
        auto pageOf = [&](int i) -> int {
            if (i < 0 || i >= (int)layers.size() || !layers[i]) return -1;
            return layers[i]->page >= 0 ? layers[i]->page : pdfEditPage;
        };
        int up = pageOf(to + 1), down = pageOf(to - 1);
        if (crossPage) {
            // (#2944 规则2·父#2923修正) Ctrl+移动=真跨页重组(不产生新页): 归宿=
            // 目标图层的页面。目标图层(拖放/按键参照行)的insert后位置随方向:
            // from<to(上移: erase先执行使参照行降到to-1)→参照层=down(被越过层);
            // from>to(下移: insert把参照行挤到to+1)→参照层=up; 另一侧为防御兜底。
            // 目标页==原页时幂等无害(纯位置移动)。
            int target = (from < to) ? ((to - 1 >= 0) ? down : up)
                                     : ((to + 1 < (int)layers.size()) ? up : down);
            if (target >= 0 && mv)
                setLayerPage(*this, mv, target);
        } else if (up != p0 && down != p0) {
            int remain = 0;
            for (auto& ll : layers) if (ll && (ll->page >= 0 ? ll->page : pdfEditPage) == p0) remain++;
            int target = up >= 0 ? up : down;
            if (remain <= 1 && target >= 0) {
                setLayerPage(*this, mv, target);   // 整组搬走 → 跟随目标页(规则1)
            } else if (target != p0) {
                // 部分搬走 → 「新页面插入」同页分离(规则2): 新页文档位置=上邻页组之前,
                // 无上邻(搬到栈顶)→ 追加到文档末尾(anchor=-1)
                int newId = allocInsertedPageId();
                insertedAnchors[newId] = (up >= 0 ? up : -1);
                setLayerPage(*this, mv, newId);
            }
        } else if (mv && mv->page < 0) {
            setLayerPage(*this, mv, p0);   // 隐式归属显式化(与邻居同页)
        }
    }
    renumberPages();   // (#15007-3) 移动后全局重编号(页组连续化/锚重建/名前缀)
    sanitizeSelection();
    markDirty();
}

// 自动备份
#include "vendored_stb_write.h"
// (#2678) 异步备份全链状态 — editorPollAsyncOps每帧推进
static render::Backend::AsyncReadback* s_backupRB = nullptr;      // 回读在飞
static render::Backend::AsyncReadback* s_backupMapped = nullptr;  // 已Map等PNG完成
static std::string s_backupPath;
static int s_backupW = 0, s_backupH = 0;
static std::atomic<bool> s_backupPngDone{false};
static std::atomic<bool> s_backupBusy{false};   // 全链(合成→回读→PNG)占用
// ============================================================================
// (#2739) 纯GPU化Wave2 — 合成GPU pass基础设施
// renderMesh像素着色器输出premul(rgb*a, a)且blendState=ONE/INV_SRC_ALPHA,
// RT内容=预乘RGBA。
// (#2743) 合成RT改R16G16B16A16_FLOAT并回读float域精确unpremul:
// 旧8bit RT存premul→CPU除法还原straight在低alpha边缘放大量化误差
// (±0.5/a → 淡黑边); F16(10bit尾数)使unpremul后误差≤1LSB, 消灭有损转换。
// 擦除语义(#2734修正): erase blend对premul的rgb&a同乘(1-e) ≡ straight空间
// alpha-only调制(rgb_straight不变) — premul管线天然无擦除边缘黑边,
// 与#2742 GPU blend状态侧语义会师。
// ============================================================================

// 合成RT缓存: merge/composite共用, 尺寸变化时重建
// (主线程调用; 进程级资源同s_edShadowClearTex先例)
static render::TexHandle s_mergeRT = render::INVALID_TEX;
static int s_mergeRTW = 0, s_mergeRTH = 0;

// 层相对MVP: 层在RT空间的变换(dx,dy=层offset相对RT原点基准orgX/orgY的偏移,
// 含rotation/scale; 与renderEditorLayers显示路径同数学, edScale=1/viewRot=0)
static void buildLayerRelMVP(render::Mat4& mvp, const Layer* l,
                             float dx, float dy, int rtW, int rtH) {
    float anchorX = (dx + l->w * 0.5f - rtW * 0.5f);
    float anchorY = (dy + l->h * 0.5f - rtH * 0.5f);
    bool hasRot = std::abs(l->rotation) > 0.01f;
    bool hasScale = std::abs(l->scaleX - 1.f) > 0.01f || std::abs(l->scaleY - 1.f) > 0.01f;
    if (!hasRot && !hasScale) {
        buildImageMVP_FBO(mvp, (float)l->w, (float)l->h, 1.0f, 0.0f,
                          anchorX, anchorY, (float)rtW, (float)rtH, 0.0f);
        return;
    }
    // 组合变换(与renderEditorLayers显示路径同数学, viewRot=0/edScale=1)
    render::Mat4 ortho;
    for (int j = 0; j < 16; ++j) ortho[j] = 0.0f;
    ortho[0] = 2.0f / rtW;
    ortho[5] = -2.0f / rtH;
    ortho[10] = 1.0f;
    ortho[12] = -1.0f; ortho[13] = 1.0f; ortho[15] = 1.0f;
    render::Mat4 Tview;
    render::mat4Identity(Tview);
    Tview[12] = rtW * 0.5f + anchorX;
    Tview[13] = rtH * 0.5f + anchorY;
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

// 层变换后在RT空间的覆盖包围盒(与buildLayerRelMVP同数学, undo增量的保守上界):
// 无变换=平移矩形(与旧CPU版精确一致); 有变换=四角变换bbox
static void layerCoverBBox(const Layer* l, float dx, float dy,
                           int rtW, int rtH, int& x0, int& y0, int& x1, int& y1) {
    bool hasRot = std::abs(l->rotation) > 0.01f;
    bool hasScale = std::abs(l->scaleX - 1.f) > 0.01f || std::abs(l->scaleY - 1.f) > 0.01f;
    if (!hasRot && !hasScale) {
        int ox = (int)dx, oy = (int)dy;
        int sx = std::max(0, -ox), ex = std::min(l->w, rtW - ox);
        int sy = std::max(0, -oy), ey = std::min(l->h, rtH - oy);
        x0 = sx + ox; y0 = sy + oy; x1 = ex - 1 + ox; y1 = ey - 1 + oy;
        return;
    }
    float lcx = l->w * 0.5f, lcy = l->h * 0.5f;
    float rad = l->rotation * 3.14159265358979f / 180.f;
    float c = std::cos(rad), s = std::sin(rad);
    float corners[4][2] = {
        {-lcx * l->scaleX, -lcy * l->scaleY}, {lcx * l->scaleX, -lcy * l->scaleY},
        {lcx * l->scaleX, lcy * l->scaleY}, {-lcx * l->scaleX, lcy * l->scaleY}
    };
    float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
    for (int ci = 0; ci < 4; ci++) {
        float rx = corners[ci][0] * c - corners[ci][1] * s + dx + lcx;
        float ry = corners[ci][0] * s + corners[ci][1] * c + dy + lcy;
        minX = std::min(minX, rx); maxX = std::max(maxX, rx);
        minY = std::min(minY, ry); maxY = std::max(maxY, ry);
    }
    x0 = (int)std::floor(minX); y0 = (int)std::floor(minY);
    x1 = (int)std::ceil(maxX);  y1 = (int)std::ceil(maxY);
}

// (#2739) GPU合成核心 — 前向声明见compositeLayers处
static bool editorGpuCompositeCore(const std::vector<std::unique_ptr<Layer>>& layers,
                                   const std::vector<Layer*>* subset,
                                   render::TexHandle baseTex, int rtW, int rtH,
                                   float orgX, float orgY, uint8_t* outRGBA,
                                   bool includeMasks) {
    auto* B = render::g_backend;
    render::MeshHandle mesh = g_editorMesh;
    if (!B || mesh == render::INVALID_MESH || rtW <= 0 || rtH <= 0 || !outRGBA) return false;
    // RT获取/重建(尺寸变化时)。(#2743) F16合成RT: premul链保持精度,
    // 回读float域精确unpremul(消灭8bit+除法的低alpha边缘量化黑边)
    if (s_mergeRT == render::INVALID_TEX || s_mergeRTW != rtW || s_mergeRTH != rtH) {
        if (s_mergeRT != render::INVALID_TEX) B->destroyTexture(s_mergeRT);
        s_mergeRT = B->createStagingTextureF16(rtW, rtH);
        s_mergeRTW = rtW; s_mergeRTH = rtH;
    }
    if (s_mergeRT == render::INVALID_TEX) return false;
    // 铺底: (#2743) baseTex有效=premulTexture预乘直写(层纹理为straight,
    // 合成RT为premul — 旧copyTexture直拷把straight rgb当premul用,
    // mergeDown半透明底回读unpremul时RGB被错误除以a而变暗); 无效=clear全透明
    if (baseTex != render::INVALID_TEX)
        B->premulTexture(s_mergeRT, baseTex, rtW, rtH);
    // 逐层renderMesh(与renderEditorLayers显示路径同数学):
    // 普通层Normal(premul over×opacity), 蒙版层跳过(只限编辑范围, 不参与
    // 像素合成 — 见#2734风主14:53语义纠正); 混合模式层按Normal;
    // MVP含offset/rotation/scale(显示路径同口径, 所见即所得)
    if (!B->beginPaintTarget(s_mergeRT)) return false;
    if (baseTex == render::INVALID_TEX) B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
    B->setScissorRect(0, 0, 0, 0);   // 防外部scissor残留限制写入区域
    B->setDeformBuffer(nullptr, 0);
    B->setBlendMode(0);
    B->setNearestFilter(true);       // 与旧CPU版最近邻取样一致
    auto inSubset = [&](const Layer* l) -> bool {
        if (!subset) return true;
        for (auto* s : *subset) if (s == l) return true;
        return false;
    };
    // (#2974) 动画模式渲染序: 公共背景层(frame<0)恒垫底(栈序) → 帧组层(栈序)。
    // 栈内背景层位置不影响显示/导出画面(与 FcpAnimPlayer 播放"背景+帧叠加"
    // 同语义)。subset(mergeDown显式集)不重排(合并语义保持栈序)。
    std::vector<Layer*> renderOrder;
    const bool animBgFirst = (!subset && g_ctx.animMode && g_ctx.animFrameCount() > 0);
    if (animBgFirst) {
        for (auto& l : layers) if (l && l->frame < 0) renderOrder.push_back(l.get());
        for (auto& l : layers) if (l && l->frame >= 0) renderOrder.push_back(l.get());
    } else {
        for (auto& l : layers) if (l) renderOrder.push_back(l.get());
    }
    for (Layer* layer : renderOrder) {
        if (!layer) continue;
        if (!inSubset(layer)) continue;
        // (#15184) 组级显示过滤: 隐藏组不参与全层合成(subset=显式集不受限,
        // 同旧 visible 语义; 导出/备份"所见即所得"与编辑画布同口径)
        if (!subset && (!layer->visible || !groupOnDisplay(g_ctx, layer))) continue;
        if (layer->opacity <= 0.f || layer->w <= 0 || layer->h <= 0) continue;
        // (#2951 同源架构) 全层合成跳过未编辑 PDF 对象层(背景已含原内容);
        // subset=显式参与集(mergeDown 等), 不跳
        if (!subset && pdfObjSkipRender(layer)) continue;
        // (#15112 stratum) 未偏离且分层像素就绪且新鲜: 画布 1:1 PDFium 像素参与
        // 合成。图像/矢量层=唯一显示源(continue); 文本层=stratum底, bake 纹理续叠。
        // 不新鲜(在途/释放/keep已变)走数据渲染过渡 — 旧像素含已编辑项原文,
        // 继续绘制=与新烘焙文本双叠(视觉变粗), 不画=内容由数据路径承载。
        // subset(mergeDown 显式集)不介入(合并语义走数据渲染基线)。
        if (!subset && layerIsStratumTarget(*layer) &&
            !layerStratumReplaced(*layer) && layerStratumFresh(*layer) &&
            layer->stratumTex && layer->stratumTex != render::INVALID_TEX) {
            render::Mat4 stMvp;
            buildImageMVP_FBO(stMvp, (float)g_ctx.canvasW, (float)g_ctx.canvasH, 1.0f, 0.0f,
                              (float)(-orgX), (float)(-orgY), (float)rtW, (float)rtH, 0.0f);
            B->renderMesh(mesh, (render::TexHandle)layer->stratumTex,
                          stMvp, layer->opacity, 0, 0, 0);
            if (!layer->isTextLayer) continue;
        }
        // (#2820/#13999) 普通线框层不参与合成; 矢量图线框层以GPU矢量内容参与
        uint32_t vecTex = 0;
        if (layer->isCurveLayer) {
            if (!layer->isVectorLayer) continue;
            ensureLayerVectorTexture(*layer, g_ctx.canvasW, g_ctx.canvasH);
            vecTex = layer->vectorTexHandle;
            if (!vecTex) continue;
        }
        // (#2750) 蒙版层不参与像素合成(只限编辑范围); 蒙版合并时includeMasks=true
        if (layer->isMaskLayer && !includeMasks) continue;
        render::Mat4 mvp;
        buildLayerRelMVP(mvp, layer, layer->effOffX() - orgX, layer->effOffY() - orgY,   // (#3046) 有效偏移
                         rtW, rtH);
        // (#2678) 上传即内容变化: 消费texDirty必须同时置场景脏
        if (!vecTex) {
            if (layer->texDirty) { layer->uploadTexture(); g_ctx.markSceneDirtyFull(); }
            if (!layer->texHandle) continue;
        }
        // 矢量内容RT=premul域(vectorShadePass SRC_ALPHA累加写入), 必须按 premul 直出
        // 采样(premulSample=2, #3003): 旧 straight 约定再乘一次 a → 合成/导出的 AA 带
        // cov² 暗化, 与显示链(drawVectorLayerQuad 同改)不一致
        B->renderMesh(mesh, vecTex ? (render::TexHandle)vecTex
                                   : (render::TexHandle)layer->texHandle,
                      mvp, layer->opacity, 0, 0, 0, vecTex ? 2 : 0);
    }
    B->setNearestFilter(false);
    B->endPaintTarget();
    // 单次回读: F16 premul RT → float域精确unpremul → straight RGBA8 pixels
    // (#2743: 旧8bit回读+editorUnpremulRGBA整数除法在低alpha边缘放大量化误差)
    B->readbackTextureF16Unpremul(s_mergeRT, outRGBA, 0, 0, rtW, rtH);
    releaseNonDisplayLayers(g_ctx);   // (#2944) 全层合成用完即弃(非显示层画布RT不留驻)
    return true;
}

// 层MVP(无viewer变换, edScale=1) + 画布→RT全局缩放gsx/gy:
// 备份GPU合成(1:1)与主色提取小RT下采样共用 — gsx=gy=1时与buildLayerRelMVP
// 数学等价(quad尺寸/锚点/正交矩阵逐项一致)。
static void buildLayerScaledMVP(render::Mat4& mvp, const Layer* l,
                                float dx, float dy, float gsx, float gy,
                                int rtW, int rtH) {
    float lw = (float)l->w * gsx, lh = (float)l->h * gy;   // 缩放后层quad尺寸
    float anchorX = (dx + l->w * 0.5f) * gsx - rtW * 0.5f; // 层中心相对RT中心
    float anchorY = (dy + l->h * 0.5f) * gy - rtH * 0.5f;
    bool hasRot = std::abs(l->rotation) > 0.01f;
    bool hasScale = std::abs(l->scaleX - 1.f) > 0.01f || std::abs(l->scaleY - 1.f) > 0.01f;
    if (!hasRot && !hasScale) {
        buildImageMVP_FBO(mvp, lw, lh, 1.0f, 0.0f, anchorX, anchorY, (float)rtW, (float)rtH, 0.0f);
        return;
    }
    // 组合变换(与buildLayerRelMVP同数学, 尺寸/锚点已乘全局缩放)
    render::Mat4 ortho;
    for (int j = 0; j < 16; ++j) ortho[j] = 0.0f;
    ortho[0] = 2.0f / rtW;
    ortho[5] = -2.0f / rtH;
    ortho[10] = 1.0f;
    ortho[12] = -1.0f; ortho[13] = 1.0f; ortho[15] = 1.0f;
    render::Mat4 Tview;
    render::mat4Identity(Tview);
    Tview[12] = rtW * 0.5f + anchorX;
    Tview[13] = rtH * 0.5f + anchorY;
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
    Sview[0] = lw * 0.5f;
    Sview[5] = lh * 0.5f;
    Sview[10] = 1.0f; Sview[15] = 1.0f;
    render::Mat4 tmp1, tmp2, tmp3;
    render::mat4Mul(tmp1, Sview, Slayer);
    render::mat4Mul(tmp2, Rlayer, tmp1);
    render::mat4Mul(tmp3, Tview, tmp2);
    render::mat4Mul(mvp, ortho, tmp3);
}

// (#3021) 全层合成渲染到指定RT — 画布内容快照(无棋盘, 视图无关)。
// 备份链(画布1:1, nearest)与主色提取(小RT下采样, bilinear)共用:
// visible/显示页/PDF对象层/stratum/矢量(premulSample=2)/mask层口径与显示、
// 导出一致。前置: rt有效; mesh取g_editorMesh(缺则回退g_mesh, 同显示路径)。
// 返回false=mesh缺失/beginPaintTarget失败(调用方下帧重试)。
static bool editorRenderLayersToRT(render::TexHandle rt, int rtW, int rtH,
                                   float gsx, float gy, bool bilinear) {
    auto* B = render::g_backend;
    auto& ctx = g_ctx;
    if (!B || !rt) return false;
    render::MeshHandle mesh = g_editorMesh;
    if (mesh == render::INVALID_MESH) mesh = g_mesh;   // 安全回退(与显示路径同款)
    if (mesh == render::INVALID_MESH) return false;
    if (!B->beginPaintTarget(rt)) return false;
    B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
    B->setDeformBuffer(nullptr, 0);
    B->setBlendMode(0);
    B->setNearestFilter(!bilinear);
    for (auto& l : ctx.layers) {
        if (!l || !l->visible || l->opacity <= 0.f) continue;
        // (#2923) PDF多页工程: 合成内容=画布当前显示页, 与渲染过滤(layerOnDisplayPage)一致。
        if (!layerOnDisplayPage(ctx, l.get())) continue;
        // (#2951 同源架构) 跳过未编辑 PDF 对象层(与显示/导出一致)
        if (pdfObjSkipRender(l.get())) continue;
        // (#15112 stratum) 未偏离且分层像素就绪且新鲜: 画布1:1 PDFium 像素入合成
        // (图像/矢量=唯一源; 文本=stratum底+bake续叠); 不新鲜走数据渲染(防旧像素双叠)。
        if (layerIsStratumTarget(*l) && !layerStratumReplaced(*l) &&
            layerStratumFresh(*l) &&
            l->stratumTex && l->stratumTex != render::INVALID_TEX) {
            render::Mat4 stMvp;
            buildImageMVP_FBO(stMvp, (float)ctx.canvasW * gsx, (float)ctx.canvasH * gy, 1.0f,
                              0.0f, 0.0f, 0.0f, (float)rtW, (float)rtH, 0.0f);
            B->renderMesh(mesh, (render::TexHandle)l->stratumTex,
                          stMvp, l->opacity, 0, 0, 0);
            if (!l->isTextLayer) continue;
        }
        // (#2820/#13999) 矢量图线框层以GPU矢量内容参与合成; 普通线框层不参与
        uint32_t vecTex = 0;
        if (l->isCurveLayer) {
            if (!l->isVectorLayer) continue;
            ensureLayerVectorTexture(*l, ctx.canvasW, ctx.canvasH);
            vecTex = l->vectorTexHandle;
            if (!vecTex) continue;
        } else if (l->isMaskLayer) continue;   // mask层不参与输出像素
        render::Mat4 mvp;
        buildLayerScaledMVP(mvp, l.get(), (float)l->effOffX(), (float)l->effOffY(), gsx, gy, rtW, rtH);   // (#3046) 有效偏移
        // (#2678) 上传即内容变化: 消费texDirty必须同时置场景脏, 否则场景永不重建
        if (!vecTex) {
            if (l->texDirty) { l->uploadTexture(); ctx.markSceneDirtyFull(); }
            if (!l->texHandle) continue;
        }
        // 矢量内容RT=premul域(#3003, 与显示链同口径): premulSample=2 直出
        B->renderMesh(mesh,
                      vecTex ? (render::TexHandle)vecTex : (render::TexHandle)l->texHandle,
                      mvp, l->opacity, 0, 0, 0, vecTex ? 2 : 0);
    }
    B->setNearestFilter(false);
    B->endPaintTarget();
    releaseNonDisplayLayers(ctx);   // (#2944) 遍历全层后释放非显示层矢量RT(用完即弃)
    return true;
}

// ============================================================================
// (#3021) 画布主色(面积占比最大颜色)异步提取链
// 画笔标签页笔迹预览/预设/历史画笔图标底色: 棋盘格→画布主色(半透明主色=
// 棋盘格为底alpha混合, 见editor_ui.cpp drawDomColorBgUnder)。每次编辑操作后
// 更新: compositeDirty是全编辑器内容变更统一信号(markDirty+加载/保存/调色
// bake等约30处置位), 原唯一读者getCompositeTexture当前无调用方 → 本链自消费
// (读后置false); 若复活该函数须改为内容版本计数。
// 链路: 全层下采样合成(备份链同口径, 256²staging RT, bilinear, 无棋盘, 视图
// 无关) → beginAsyncReadback零阻塞 → poll完成CPU直方图: RGBA各4bit量化
// 65536桶, 最大计数桶内count平均RGBA=主色(straight)。
// 开销: GPU每层1 quad+64KB staging回读; CPU两遍65536样本+256KB直方图清零
// (<0.1ms); 每次编辑操作一次, 交互无感。
// ============================================================================
static const int kDomRTW = 256, kDomRTH = 256;
static struct {
    render::TexHandle rt = render::INVALID_TEX;    // 256²合成RT(持久, 跨会话复用)
    render::Backend::AsyncReadback* rb = nullptr;  // 在飞回读
    uint32_t rbGen = 0;                            // 回读发起时的会话号
    uint8_t col[4] = {0, 0, 0, 0};                 // 主色结果(straight RGBA)
    bool valid = false;                            // 结果可用
    int lastCanvasW = 0, lastCanvasH = 0;          // 已采样画布尺寸(变化→重采样)
} s_dom;
static uint32_t s_domGen = 0;   // 会话号(enterEditor++: 换画布旧结果作废)

// 直方图主色: 量化桶key含alpha(半透明色自身成桶可胜出); 最大桶内count平均
static void editorDomColorCompute(const uint8_t* ptr, int pitch) {
    static uint32_t cnt[1 << 16];
    memset(cnt, 0, sizeof(cnt));
    uint32_t best = 0, bestIdx = 0;
    for (int y = 0; y < kDomRTH; y++) {
        const uint8_t* row = ptr + (size_t)y * pitch;
        for (int x = 0; x < kDomRTW; x++) {
            const uint8_t* p = row + x * 4;
            uint32_t idx = ((uint32_t)(p[0] >> 4) << 12) | ((uint32_t)(p[1] >> 4) << 8) |
                           ((uint32_t)(p[2] >> 4) << 4) | (uint32_t)(p[3] >> 4);
            uint32_t c = ++cnt[idx];
            if (c > best) { best = c; bestIdx = idx; }
        }
    }
    if (!best) return;
    uint64_t sr = 0, sg = 0, sb = 0, sa = 0;   // 胜出桶内平均(straight RGBA)
    for (int y = 0; y < kDomRTH; y++) {
        const uint8_t* row = ptr + (size_t)y * pitch;
        for (int x = 0; x < kDomRTW; x++) {
            const uint8_t* p = row + x * 4;
            uint32_t idx = ((uint32_t)(p[0] >> 4) << 12) | ((uint32_t)(p[1] >> 4) << 8) |
                           ((uint32_t)(p[2] >> 4) << 4) | (uint32_t)(p[3] >> 4);
            if (idx != bestIdx) continue;
            sr += p[0]; sg += p[1]; sb += p[2]; sa += p[3];
        }
    }
    s_dom.col[0] = (uint8_t)(sr / best);
    s_dom.col[1] = (uint8_t)(sg / best);
    s_dom.col[2] = (uint8_t)(sb / best);
    s_dom.col[3] = (uint8_t)(sa / best);
    s_dom.valid = true;
}

// 每帧推进(editorPollAsyncOps调用): ①在飞回读完成→直方图落结果 ②内容变更
// (compositeDirty自消费)/画布换代/尚无结果(自愈兜底)→发起GPU合成+异步回读
static void editorPollDominantColor() {
    auto& ctx = g_ctx;
    auto* B = render::g_backend;
    if (!B) return;
    if (s_dom.rb) {   // ① 在飞回读(完成才推进; 未完成零开销)
        const uint8_t* ptr = nullptr; int pitch = 0;
        render::Backend::AsyncReadback* rb = s_dom.rb;
        if (!B->pollAsyncReadback(rb, ptr, pitch)) return;
        s_dom.rb = nullptr;
        if (ptr && s_dom.rbGen == s_domGen)   // 换会话后旧数据按代数丢弃
            editorDomColorCompute(ptr, pitch);
        B->endAsyncReadback(rb);
    }
    // ② 发起: 编辑器激活且有内容变更信号/画布尺寸变化/尚无结果
    if (s_dom.rb || !isEditorActive() || ctx.canvasW <= 0 || ctx.canvasH <= 0) return;
    if (!ctx.compositeDirty && ctx.canvasW == s_dom.lastCanvasW &&
        ctx.canvasH == s_dom.lastCanvasH && s_dom.valid)
        return;
    if (s_dom.rt == render::INVALID_TEX) {   // 256²RT一次创建, 跨会话复用
        s_dom.rt = B->createStagingTexture(kDomRTW, kDomRTH);
        if (s_dom.rt == render::INVALID_TEX) return;
    }
    // 全层下采样合成(bilinear: 下采样平均代表性优于nearest点采样)
    float gsx = (float)kDomRTW / (float)ctx.canvasW;
    float gy = (float)kDomRTH / (float)ctx.canvasH;
    if (!editorRenderLayersToRT(s_dom.rt, kDomRTW, kDomRTH, gsx, gy, true)) return;
    auto* rb = B->beginAsyncReadback(s_dom.rt, 0, 0, kDomRTW, kDomRTH);
    if (!rb) return;   // 失败→发起条件仍成立, 下帧重试
    s_dom.rb = rb;
    s_dom.rbGen = s_domGen;
    s_dom.lastCanvasW = ctx.canvasW;
    s_dom.lastCanvasH = ctx.canvasH;
    ctx.compositeDirty = false;   // 自消费(见本链头部注释)
}

bool editorDominantColor(uint8_t out[4]) {
    if (!s_dom.valid) return false;
    memcpy(out, s_dom.col, 4);
    return true;
}

void editorDominantColorReset() {
    ++s_domGen;
    s_dom.valid = false;
}

static void editorBackupWritePng(const char* ptr, int pitch, int w, int h,
                                 const std::string& pathUtf8);
void editorAutoBackup() {
    auto& ctx = g_ctx;
    if (!ctx.backupDirty || ctx.canvasW <= 0) return;
    double now = ImGui::GetTime();
    if (now - ctx.lastBackupTime < 30.0) return; // 30秒间隔
    if (s_backupBusy.load()) return;             // 上一份全链未完成
    if (!render::g_backend) return;
    std::string baseName = "untitled";
    // 备份目录: 图片所在目录的 .fcc_cache/（与视频/音乐封面缓存同位，不污染图片目录）。
    // 无源路径（新建画布）或取不到目录时回退系统 TEMP。
    std::string backupDir;
    if (!ctx.sourceImagePath.empty()) {
        auto slash = ctx.sourceImagePath.find_last_of("\\/");
        baseName = (slash != std::string::npos) ? ctx.sourceImagePath.substr(slash+1) : ctx.sourceImagePath;
        std::string parent = (slash != std::string::npos)
            ? ctx.sourceImagePath.substr(0, slash) : std::string();
        if (!parent.empty()) {
            std::error_code ec;
            fs::path cacheDir = utf8ToPath(parent) / ".fcc_cache";
            fccEnsureHiddenDir(cacheDir);
            if (!ec && fs::is_directory(cacheDir, ec))
                backupDir = editorPathToUtf8(cacheDir);
        }
    }
    if (backupDir.empty()) {
        char tmpDir[MAX_PATH];
#ifdef _WIN32
        GetTempPathA(MAX_PATH, tmpDir);
#else
        strcpy(tmpDir, "/tmp/");
#endif
        std::string d = std::string(tmpDir) + "fcc_editor_backup";
        std::error_code ec;
        std::filesystem::create_directories(d, ec);
        backupDir = d;
    }
    std::string backupPath = backupDir + "/" + baseName + ".backup.png";
    // 备份≠保存到目标文件: backupDirty(未保存修改标志)保持不动,
    // 仅记录时间/进度(需求#2746: 参数修改放置>30s后退出也必须提示保存)
    ctx.lastBackupTime = now;

    // (#2678) 备份全链异步化 — 旧路径主线程compositeLayers(compositeLayers内
    // editorSyncGpuPixels全画布GPU回读131MB + CPU合成memcpy)在UHD620实测冻结
    // 1.2~1.5s("auto-backup dispatched"同毫秒SLOW ui=1248/1459ms铁证)。
    // 新路径: ①GPU画布合成(图层renderMesh→canvasRT, 纯GPU ~ms) ②异步staging
    // 回读(主线程只发Copy命令, query轮询) ③Map后后台线程直接从mapped指针PNG
    // 编码(stride=RowPitch, 主线程零memcpy) ④完成后Unmap。
    if (!render::g_backend || g_editorMesh == render::INVALID_MESH) return;
    // ① GPU画布合成纹理(画布尺寸, 持久复用)
    if (ctx.gpuCompositeTex == 0 || ctx.gpuCompositeW != ctx.canvasW ||
        ctx.gpuCompositeH != ctx.canvasH) {
        if (ctx.gpuCompositeTex) render::g_backend->destroyTexture(ctx.gpuCompositeTex);
        ctx.gpuCompositeTex = render::g_backend->createStagingTexture(ctx.canvasW, ctx.canvasH);
        ctx.gpuCompositeW = ctx.canvasW;
        ctx.gpuCompositeH = ctx.canvasH;
    }
    render::MeshHandle mesh = g_editorMesh;
    if (!ctx.gpuCompositeTex || mesh == render::INVALID_MESH) return;
    // (#3021) 全层合成提取为共用函数(与画布主色提取链共享; 备份=画布1:1+nearest,
    // 过滤/口径/状态恢复全部保持原样)
    if (!editorRenderLayersToRT(ctx.gpuCompositeTex, ctx.canvasW, ctx.canvasH, 1.f, 1.f, false))
        return;
    // ② 异步回读(主线程零阻塞)
    auto* rb = render::g_backend->beginAsyncReadback(ctx.gpuCompositeTex, 0, 0,
                                                     ctx.canvasW, ctx.canvasH);
    if (!rb) { ctx.backupDirty = true; return; }   // 下轮30s重试
    s_backupRB = rb;
    s_backupPath = backupPath;
    s_backupW = ctx.canvasW; s_backupH = ctx.canvasH;
    s_backupBusy.store(true);
    dbgPrint("[editor] auto-backup dispatched(gpu): %s\n", backupPath.c_str());
}

// 备份PNG落盘(任意线程): 先写.tmp再原子替换, 避免半截文件被恢复
static void editorBackupWritePng(const char* ptr, int pitch, int w, int h,
                                 const std::string& pathUtf8) {
    std::string tmpPath = pathUtf8 + ".tmp";
    bool ok = false;
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, tmpPath.c_str(), -1, nullptr, 0);
    std::wstring wPath(wlen > 0 ? wlen - 1 : 0, L'\0');
    if (wlen > 1) MultiByteToWideChar(CP_UTF8, 0, tmpPath.c_str(), -1, wPath.data(), wlen);
    FILE* f = fcc::wfopen(wPath.c_str(), L"wb");
    if (f) {
        ok = true;
        stbi_write_png_to_func([](void* ctx2, void* data, int size) {
            fwrite(data, 1, size, (FILE*)ctx2);
        }, f, w, h, 4, ptr, pitch);
        fclose(f);
    }
    if (ok) {
        int wlen2 = MultiByteToWideChar(CP_UTF8, 0, pathUtf8.c_str(), -1, nullptr, 0);
        std::wstring wDst(wlen2 > 0 ? wlen2 - 1 : 0, L'\0');
        if (wlen2 > 1) MultiByteToWideChar(CP_UTF8, 0, pathUtf8.c_str(), -1, wDst.data(), wlen2);
        ok = MoveFileExW(wPath.c_str(), wDst.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    }
#else
    FILE* f = fcc::fileOpen(tmpPath.c_str(), "wb");
    if (f) {
        ok = true;
        stbi_write_png_to_func([](void* ctx2, void* data, int size) {
            fwrite(data, 1, size, (FILE*)ctx2);
        }, f, w, h, 4, ptr, pitch);
        fclose(f);
    }
    if (ok) ok = rename(tmpPath.c_str(), pathUtf8.c_str()) == 0;
#endif
    if (!ok) dbgPrint("[editor] auto-backup FAILED: %s\n", pathUtf8.c_str());
}

// (#2678) 每帧推进异步操作 — renderer.cpp主循环调用(编辑器激活与否都调,
// 保证退出编辑器后在飞回读也能收尾)
void editorPollAsyncOps() {
    auto* B = render::g_backend;
    if (!B) return;
    // 备份链: 在飞回读→Map→后台PNG→Unmap
    if (s_backupRB) {
        const uint8_t* ptr = nullptr; int pitch = 0;
        render::Backend::AsyncReadback* rb = s_backupRB;
        if (B->pollAsyncReadback(rb, ptr, pitch)) {
            s_backupRB = nullptr;
            if (ptr) {
                s_backupMapped = rb;
                s_backupPngDone.store(false);
                std::string path = s_backupPath;
                int w = s_backupW, h = s_backupH;
                fcc::threads::spawn("editor/backup-png", [ptr, pitch, w, h, path]() {
#ifdef _WIN32
                    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
                    editorBackupWritePng((const char*)ptr, pitch, w, h, path);
                    s_backupPngDone.store(true);
                    dbgPrint("[editor] auto-backup done: %s\n", path.c_str());
                });   // #3115: 命名注册（读回缓冲由 done 旗护释放，退出屏障兜底回收）
            } else {
                B->endAsyncReadback(rb);
                s_backupBusy.store(false);
            }
        }
    }
    if (s_backupMapped && s_backupPngDone.load()) {
        B->endAsyncReadback(s_backupMapped);
        s_backupMapped = nullptr;
        s_backupBusy.store(false);
    }
    // 笔画回读链(editor_ui.cpp实现): 应用像素+延迟pushHistory
    editorPollPendingStrokes();
    // (#2849) 曲线蒙版回读链(editor_paint.cpp实现): eraseMask/选区CPU副本落地
    editorPollCurveMaskReadbacks();
    // (#3021) 画布主色提取链: 在飞回读推进 + 编辑操作后发起重提取
    editorPollDominantColor();
}

// (#2678风主令) 编辑器视口几何 = viewer 唯一口径：画布显示尺寸 = baseW*scale，
// 偏移/旋转与 viewer 同步。此前 initCanvas 自定 min(screen/canvas)*0.8，与 GPU
// 绘制用的 edScale 不一致 → 进入编辑器画面先缩小(2592)后按看图尺寸(3240)绘制，
// 且画笔/选区命中映射(screenToCanvas)与像素落点错位。
void syncEditorViewFromViewer() {
    auto& ctx = g_ctx;
    auto& v = g_viewer;
    if (ctx.canvasW <= 0 || ctx.canvasH <= 0) return;
    // (#2951) 逐字段镜像看图几何(不做任何取整/等比微调): 看图底图quad恒以
    // (fbo/2+offset) 为中心、dispW×dispH 为宽高(边界可为半像素), 编辑器走同一
    // buildImageMVP_FBO → 同纹理同几何 = 进/退编辑画面逐像素相同。
    // 旧"显示高度取偶数+中心取整"对齐把 dispH 1125→1126(放大0.089%), 画布
    // 相对看图整体放大且边界整数化 → 冷路径进编辑字形边缘逐像素跳变(viewdiff
    // 实测0.045, 监督终验FAIL根因); quad覆盖问题由过滤口径(见renderEditorLayers)
    // 与看图同解决, 不再靠改几何。
    ctx.viewScale = (v.baseW > 0) ? v.scale * v.baseW / (float)ctx.canvasW
                                  : std::min(ImGui::GetIO().DisplaySize.x / ctx.canvasW,
                                             ImGui::GetIO().DisplaySize.y / ctx.canvasH);
    ctx.viewOffsetX = v.offsetX;
    ctx.viewOffsetY = v.offsetY;
    ctx.viewRotation = (float)v.rotation;
}

void EditorContext::initCanvas(int w, int h) {
    canvasW = w; canvasH = h;
    syncEditorViewFromViewer();   // 一步到位：与看图显示几何一致，无 0.8 缩、无缓动
    selection.reset(w, h);
    // (#2862) 启动程序后首次进入图片编辑默认激活画笔, 之后载入文档恢复默认平移
    static bool s_firstEditorOpen = true;
    currentTool = s_firstEditorOpen ? Tool::Brush : Tool::Hand;
    s_firstEditorOpen = false;
}

void EditorContext::loadFromRGBA(const uint8_t* rgba, int w, int h, const std::string& path) {
    clearLayersForDocument();   // (#2745) 换文档: 多选状态一并重置
    sourceImagePath = path;
    initCanvas(w, h);
    // 图层名=文件名(无扩展名)
    std::string layerName = _("背景");
    if (!path.empty()) {
        auto slash = path.find_last_of("\\/");
        std::string fn = (slash != std::string::npos) ? path.substr(slash+1) : path;
        auto dot = fn.find_last_of('.');
        if (dot != std::string::npos) fn = fn.substr(0, dot);
        if (!fn.empty()) layerName = fn;
    }
    auto bg = std::make_unique<Layer>(layerName, w, h);
    std::memcpy(bg->pixels.data(), rgba, (size_t)w*h*4);
    layers.push_back(std::move(bg));
    activeLayerIdx = 0;
    markDirty();
}

// (#2678F) 解码缓冲所有权接管: pd.pixels 唯一引用时 move 进图层像素(零拷贝),
// 大图(7008x4672=131MB)在弱机上 memcpy 也是秒级卡顿源
void EditorContext::loadFromPixelData(PixelData& pd, const std::string& path) {
    clearLayersForDocument();   // (#2745) 换文档: 多选状态一并重置
    sourceImagePath = path;
    initCanvas(pd.w, pd.h);
    std::string layerName = _("背景");
    if (!path.empty()) {
        auto slash = path.find_last_of("\\/");
        std::string fn = (slash != std::string::npos) ? path.substr(slash + 1) : path;
        auto dot = fn.find_last_of('.');
        if (dot != std::string::npos) fn = fn.substr(0, dot);
        if (!fn.empty()) layerName = fn;
    }
    auto bg = std::make_unique<Layer>(layerName, pd.w, pd.h);
    if (pd.pixels.use_count() == 1 && pd.pixels->size() >= (size_t)pd.w * pd.h * 4) {
        bg->pixels = std::move(*pd.pixels);   // 接管解码缓冲
    } else {
        std::memcpy(bg->pixels.data(), pd.pixels->data(), (size_t)pd.w * pd.h * 4);
    }
    layers.push_back(std::move(bg));
    activeLayerIdx = 0;
    markDirty();
}

// (#2957) 画布旋转/翻转显示链: D = T·R(viewerRot+canvasRot)·S·F(flip)
// 与渲染MVP(buildImageMVP_FBO右乘镜像矩阵)同一数学。
// 逆变换: F⁻¹(=F)·S⁻¹·R⁻¹·T⁻¹ — 屏幕点先减显示中心, 逆旋转, 除缩放,
// 逆翻转, 平移到画布左上原点。
static void edOrientInverse(float& px, float& py, float rotDeg, bool flipH, bool flipV) {
    if (std::abs(rotDeg) > 0.001f) {
        float rad = rotDeg * 3.14159265358979f / 180.f;
        float rc = std::cos(rad), rs = std::sin(rad);
        // 正向(buildImageMVP_FBO, 屏幕Y向下): x'=x·c-y·s, y'=x·s+y·c → 逆=转置
        float tx = px * rc + py * rs;
        float ty = -px * rs + py * rc;
        px = tx; py = ty;
    }
    if (flipH) px = -px;
    if (flipV) py = -py;
}
static void edOrientForward(float& px, float& py, float rotDeg, bool flipH, bool flipV) {
    if (flipH) px = -px;
    if (flipV) py = -py;
    if (std::abs(rotDeg) > 0.001f) {
        float rad = rotDeg * 3.14159265358979f / 180.f;
        float rc = std::cos(rad), rs = std::sin(rad);
        float tx = px * rc - py * rs;
        float ty = px * rs + py * rc;
        px = tx; py = ty;
    }
}

void EditorContext::screenToCanvas(float sx, float sy, float& cx, float& cy) const {
    float ox = ImGui::GetIO().DisplaySize.x * 0.5f + viewOffsetX;
    float oy = ImGui::GetIO().DisplaySize.y * 0.5f + viewOffsetY;
    float px = sx - ox, py = sy - oy;
    edOrientInverse(px, py, edViewRotDeg(), edViewFlipH(), edViewFlipV());
    cx = px / viewScale + canvasW * 0.5f;
    cy = py / viewScale + canvasH * 0.5f;
}

void EditorContext::canvasToScreen(float cx, float cy, float& sx, float& sy) const {
    float px = (cx - canvasW * 0.5f) * viewScale;
    float py = (cy - canvasH * 0.5f) * viewScale;
    edOrientForward(px, py, edViewRotDeg(), edViewFlipH(), edViewFlipV());
    float ox = ImGui::GetIO().DisplaySize.x * 0.5f + viewOffsetX;
    float oy = ImGui::GetIO().DisplaySize.y * 0.5f + viewOffsetY;
    sx = px + ox;
    sy = py + oy;
}

void EditorContext::getCanvasScreenRect(float& x, float& y, float& w, float& h) const {
    // 显示AABB(绕画布中心): 任意角旋转取包围盒(90°/270°=宽高互换), 翻转对称不影响
    float halfW = canvasW * viewScale * 0.5f;
    float halfH = canvasH * viewScale * 0.5f;
    float rad = edViewRotDeg() * 3.14159265358979f / 180.f;
    float c = std::fabs(std::cos(rad)), s = std::fabs(std::sin(rad));
    float bbW = halfW * c + halfH * s;
    float bbH = halfW * s + halfH * c;
    w = bbW * 2.0f; h = bbH * 2.0f;
    x = ImGui::GetIO().DisplaySize.x * 0.5f + viewOffsetX - bbW;
    y = ImGui::GetIO().DisplaySize.y * 0.5f + viewOffsetY - bbH;
}

// ============================================================================
// 合成纹理管理 — 通过render::Backend抽象层, 跨平台
// dirty时CPU合成一次, 上传streaming texture, 每帧零开销
// ============================================================================
static uint32_t s_compositeTex = 0;
static int s_compositeW = 0, s_compositeH = 0;

uint32_t getCompositeTexture() {
    auto& ctx = g_ctx;
    if (ctx.canvasW <= 0 || ctx.canvasH <= 0 || !render::g_backend) return 0;
    // (#2678风主令·进入即时) CPU合成需要全量底图像素：先等待后台补齐完成
    waitForEditorFullBase();

    // 单图层优化: 直接用图层自身纹理, 零合成开销
    // 但如果图层不可见, 返回一个透明纹理 (1x1)
    // (#3046) 判定改有效偏移: offset≠0时单层纹理不可直用(须走合成平移)
    if (ctx.layers.size() == 1 && ctx.layers[0]->effOffX() == 0 && ctx.layers[0]->effOffY() == 0) {
        Layer* l = ctx.layers[0].get();
        if(!l->visible){
            // 图层不可见: 返回透明纹理
            static uint32_t s_transparentTex=0;
            if(!s_transparentTex&&render::g_backend){
                s_transparentTex=render::g_backend->createStreamingTexture(1,1);
                uint8_t zero[4]={0,0,0,0};
                render::g_backend->updateTextureData(s_transparentTex,zero,1,1);
            }
            ctx.compositeDirty=false;
            return s_transparentTex;
        }
        if (l->texDirty) { l->uploadTexture(); ctx.markSceneDirtyFull(); }
        ctx.compositeDirty = false;
        return l->texHandle;
    }

    // 多图层: 检查是否需要重新合成
    bool anyDirty = ctx.compositeDirty;
    // (#14960 规则5/#15073/#15106) 页归属文档: 合成集=显示意义层(显示页∪组显示
    // 层=多组同显, 与渲染循环同口径)。(#15184) 组隐藏层不参与(组级显示, 层
    // visible 保留用户态); 未显示层不参与(矢量RT/合成仍与页数解耦)。
    std::vector<Layer*> subset;
    const bool pageDoc = ctx.pageMode();
    if (pageDoc) {
        for (auto& l : ctx.layers) {
            if (!l || !l->visible || !groupOnDisplay(ctx, l.get())) continue;
            if (l->texDirty) { l->uploadTexture(); anyDirty = true; ctx.markSceneDirtyFull(); }
            subset.push_back(l.get());
        }
    } else {
        for (auto& l : ctx.layers) {
            if (l->texDirty) { l->uploadTexture(); anyDirty = true; ctx.markSceneDirtyFull(); }
        }
    }

    if (!anyDirty && s_compositeTex && s_compositeW == ctx.canvasW && s_compositeH == ctx.canvasH)
        return s_compositeTex;

    // CPU合成 (仅在脏时)
    static std::vector<uint8_t> buf;
    buf.assign((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
    compositeLayers(ctx.layers, ctx.canvasW, ctx.canvasH, buf.data(),
                    pageDoc ? &subset : nullptr);
    if (pageDoc) releaseNonDisplayLayers(ctx);   // (#2944) 用完即弃(非显示层刚建的RT不留驻)

    // 上传到streaming texture (跨平台: DX11用Map/DISCARD, OpenGL用PBO)
    if (s_compositeTex && s_compositeW == ctx.canvasW && s_compositeH == ctx.canvasH) {
        render::g_backend->updateTextureData(s_compositeTex, buf.data(), ctx.canvasW, ctx.canvasH);
    } else {
        if (s_compositeTex) render::g_backend->destroyTexture(s_compositeTex);
        s_compositeTex = render::g_backend->createStreamingTexture(ctx.canvasW, ctx.canvasH);
        if (s_compositeTex)
            render::g_backend->updateTextureData(s_compositeTex, buf.data(), ctx.canvasW, ctx.canvasH);
        s_compositeW = ctx.canvasW; s_compositeH = ctx.canvasH;
    }

    ctx.compositeDirty = false;
    return s_compositeTex;
}

// ============================================================================
// 生命周期
// ============================================================================
// ---- (#2957) 画布旋转/翻转操作(文档级标记, 全页统一) ----
// 数据像素/矢量不动; 显示链(quad MVP)应用变换; 场景全量重画; markDirty
// (标记随 .fcc 保存, 未保存退出即丢弃)。
// 共轭化简: 用户看到 D=R(θ)·F, 新显示 = MirrorX/Y·D = R(-θ)·(Mirror·F)
// → flip操作: θ→-θ 且对应flip位取反; rotate: θ→θ+90 (旋转与旋转交换)。
// (#2957 #15079/#15082) orient变化后fit重算: 90°/270°显示宽高互换 →
// 溢出时缩到fitMargin内(与calcBaseSize同口径; 只缩不放=用户放大态不打断;
// 旋转绕画布中心, offset平移关系保持有效)。viewer口径: 编辑器每帧
// syncEditorViewFromViewer拉取v.scale — 改v.scale即改显示。
static void editorRefitAfterOrient() {
    // 统一口径(viewer.h refitScaleForOrient): rot90 按显示合成角(viewer旋转+画布
    // 标记)判定, 溢出缩到 fitMargin 可视区(只缩不放)
    int r = ((int)std::lround(g_ctx.edViewRotDeg()) % 360 + 360) % 360;
    g_viewer.refitScaleForOrient(r == 90 || r == 270);
}
static void editorCanvasOrientChanged() {
    auto& ctx = g_ctx;
    ctx.markSceneDirtyFull();   // 显示几何变化: 全量重画(场景键同步更新)
    ctx.markDirty();            // 标记持久化在 .fcc: 未保存变更
    pushHistorySnapshot();      // orient 变化可 undo(与面板按钮历史语义一致)
    g_viewer.needsUpdate = true;
    editorRefitAfterOrient();
    // toast: "画布 90°" + 翻转标记
    char buf[96];
    snprintf(buf, sizeof(buf), "%s %d°%s%s", _("画布"), ctx.canvasRot,
             ctx.canvasFlipH ? _(" 水平翻转") : "",
             ctx.canvasFlipV ? _(" 垂直翻转") : "");
    g_viewer.showToast(buf);
}
void editorCanvasRotateCW() {
    auto& ctx = g_ctx;
    if (!ctx.active) return;
    ctx.canvasRot = (ctx.canvasRot + 90) % 360;
    editorCanvasOrientChanged();
}
void editorCanvasFlipH() {
    auto& ctx = g_ctx;
    if (!ctx.active) return;
    ctx.canvasRot = ((360 - ctx.canvasRot) % 360);
    ctx.canvasFlipH = !ctx.canvasFlipH;
    editorCanvasOrientChanged();
}
void editorCanvasFlipV() {
    auto& ctx = g_ctx;
    if (!ctx.active) return;
    ctx.canvasRot = ((360 - ctx.canvasRot) % 360);
    ctx.canvasFlipV = !ctx.canvasFlipV;
    editorCanvasOrientChanged();
}
void editorCanvasResetOrient() {
    auto& ctx = g_ctx;
    if (!ctx.active) return;
    if (ctx.canvasOrientIsDefault()) return;
    ctx.canvasRot = 0;
    ctx.canvasFlipH = ctx.canvasFlipV = false;
    editorCanvasOrientChanged();
}

// (#2957) overlay几何折算(见editor.h注释): 编辑器画布方向→curve系参数
float editorOverlayRotDeg() {
    if (isEditorActive()) {
        auto& ctx = g_ctx;
        float phi = ctx.edViewRotDeg();
        const bool a = ctx.canvasFlipH, b = ctx.canvasFlipV;
        if (a && b) return phi + 180.f;             // F = diag(-1,-1) = R(180)
        if (a || b) return -(phi + (b ? 180.f : 0.f));  // MirrorX·T·R(θ)=T·R(-θ)·FH
        return phi;
    }
    return (float)g_viewer.rotation;
}
bool editorOverlayFlipH() {
    if (isEditorActive()) {
        auto& ctx = g_ctx;
        return ctx.canvasFlipH != ctx.canvasFlipV;  // 恰一个翻转→镜像参数
    }
    return g_viewer.flipHRendered();
}

bool enterEditor(const std::string& sourcePath) {
    auto& ctx = g_ctx;
    if (sourcePath.empty() || sourcePath == "__embedded__") return false;

    // (#3002风主令) 看图多页 .fcc 逐页条目(source = 物理路径 + "#pN")进编辑:
    // 工程是同一个物理文件 → 剥页键后再载入(否则 loadFcp 打不开带后缀路径),
    // 页号记为入口页(载入完成独显该页, PDF派生工程覆盖存档 pdf_page 走惰性提取)。
    std::string cleanPath;
    int entryPage = -1;
    splitSourcePageKey(sourcePath, cleanPath, entryPage);
    ctx.viewerEntryPage = entryPage;

    // 关闭所有其他弹出框/面板，避免与编辑器UI冲突
    closeSettings();
    closePhysicsParams();
    closeCurvePhysicsParams();
    closeAssocPrompt();
    g_contextMenuTriggered = false;
    g_contextMenuOnCtrlPt = false;
    forceHideVideoControlPanel();
    forceHideMusicControlPanel();
    // 退出线框编辑模式（保留水波等鼠标交互特效）
    if (g_overlay.visible) {
        g_overlay.visible = false;
        g_overlay.resetInteraction();
    }
    // 关闭插件全屏UI
    if (g_viewer.pluginFullscreenUI) {
        keybinds().executePluginAction("explorer_close");
        g_viewer.pluginFullscreenUI = false;
    }
    // 关闭粒子UI面板（仅关闭面板，不影响特效运行）
    if (particles::g_particleUI && particles::g_particleUI->isPanelOpen())
        particles::g_particleUI->toggleUI();
    // 关闭性能面板
    setPerfPanelVisible(false);
    // 关闭声浪面板
    g_config.airwavePanelOpen = false;

    // 编辑模式前回正图片旋转
    auto& v = g_viewer;
    if (std::abs(v.rotation) > 0.01f || std::abs(v.rotAnimTarget) > 0.01f) {
        v.rotation = 0;
        v.rotAnimTarget = 0;
    }
    // (#2957) 复位看图 .fcc 画布标记评估: 编辑器接管方向显示(退出后由
    // updateViewerFrameLogic 重新并入文档标记 — 方向不丢)
    viewerResetCanvasOrientEval();
    // (#2957) 新文档进入: 画布旋转/翻转标记复位(各加载路径按需从.fcc恢复)
    ctx.canvasRot = 0;
    ctx.canvasFlipH = ctx.canvasFlipV = false;
    // 如果编辑器已激活(上次崩溃/异常退出), 先清理
    if (ctx.active) {
        for (auto& l : ctx.layers) l->releaseTexture();
        ctx.clearLayersForDocument();   // (#2745) 残留会话清理: 选中状态一并复位
        if (s_compositeTex && render::g_backend) render::g_backend->destroyTexture(s_compositeTex);
        s_compositeTex = 0;
    }
    ctx.sourceImagePath = cleanPath;
    // (#2944) 新文档进入编辑: 页归属状态复位(fcp 载入分支按工程 metadata 重设)
    ctx.pdfEditPage = -1;
    ctx.pdfSourcePages = 0;
    ctx.insertedAnchors.clear();
    ctx.active = true;
    ctx.inputMode = InputMode::MouseTouch;
    ctx.pendingImagePath = cleanPath;
    ctx.baseFullPending = false;   // (#2678风主令·进入即时) 新图重置底图全量补齐状态
    editorDominantColorReset();    // (#3021) 新会话: 旧画布主色作废(在飞提取按代数丢弃)
    // 设置曲线override: 编辑器使用独立的曲线集, 与物体区域曲线分离
    editorEnterCurveMode();
    editorArmEnterDirtyClear();   // (#2830第九批风主令) 进入编辑模式清除dirty标记
    editorPresentGateReset();     // (#2983-R6) 新会话: 一步到位门控复位(进场回落占位)
    startFontScan();   // (#2951) 字体注册表保证可用(幂等; 文本编辑fontPath解析源)
    dbgPrint("[editor] enterEditor(deferred): %s\n", sourcePath.c_str());
    return true;
}

namespace {
// (#2678F) 编辑器进入全量解码任务 — decodeFileDownsampled(maxDim=0) 在弱机
// (xin UHD620/Celeron级)实测 19.3s 同步冻结主循环(看门狗 wd_ 报告+UI全停滞),
// 移至 worker 线程; 主循环照常泵(鼠标/面板不丢)。worker 只写自身 pd/done。
struct EditorDecodeJob {
    std::string path;
    std::atomic<bool> done{false};   // release/acquire 与 pd 写入配对
    PixelData pd;                    // done=true 后主线程取走
};
std::shared_ptr<EditorDecodeJob> s_editorDecode;   // 主线程持有(worker持自身副本)

// (#2678风主令·进入即时) 底图全量补齐的上传进度（目标=底图自有画布纹理，逐帧有界分块）
// s_baseUpgradePix: 解码产物跨帧持有（shared_ptr，无拷贝）。旧版把 pd 当每帧局部变量，
// 下一帧像素缓冲区已析构 → 重新起解码、上传永不推进（xin实测：解码重启风暴+pending=1）。
std::shared_ptr<std::vector<uint8_t>> s_baseUpgradePix;
int s_baseUpgradeNextRow = 0;
double s_baseUpgradeTotalMs = 0.0;   // 累计上传耗时(env/日志取证)

// 全量档后台解码启动：最低优先级 + 暂停邻图预加载（交互/显示优先，让路后台）
void startEditorFullDecode(const std::string& path) {
    const int maxDim = 0;   // 不降采样：编辑保存不允许改变分辨率
    auto job = std::make_shared<EditorDecodeJob>();
    job->path = path;
    s_editorDecode = job;
    s_baseUpgradePix.reset();   // 丢弃在飞/未消费的全量像素缓冲（131MB级，跨帧持有）
    s_baseUpgradeNextRow = 0;
    s_baseUpgradeTotalMs = 0.0;
    dbgPrint("[editor] 后台全量解码启动: %s\n", path.c_str());
    setPreloadPaused(true);   // (#2678F) 解码期暂停邻图预加载(完成时恢复)
    fcc::threads::spawn("editor/decode", [job, maxDim] {
        // 弱机(xin Celeron级)实测: 全量解码线程满优先级 → 主循环被饿死
        // (RPC 12s 不响应), 降最低优先级 + 暂停看图邻图预加载让出CPU
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#endif
        PixelData pd = decodeFileDownsampled(job->path, maxDim);
        job->pd = std::move(pd);
        job->done.store(true, std::memory_order_release);
        fcc::mainThreadPost([job] {
            // 仍是当前job才恢复(在飞期换图则旧job失效, 预加载由新job管理,
            // 此处不得提前恢复抢CPU)
            if (s_editorDecode == job) {
                setPreloadPaused(false);   // (#2678F) 解码落定→恢复预加载
                g_viewer.needsUpdate = true;
            }
        });
    });   // #3115: 命名注册（job shared_ptr 自持，退出屏障兜底回收）
}
}

// (#2955) 工程载入共用段1: curve层锚点/样式还原(stack.xml 层标签解析)。
// 正常路径与惰性层分支共用(lazyLoadPagePixels 解压时元数据已在层上)。
static void editorRestoreLayerCurveAnchors(Layer* l, const std::string& layerTag) {
    // (#2820/#13997) 矢量图标记 + 每线框样式串还原
    l->isVectorLayer = (layerTag.find("fcc_vector=\"1\"") != std::string::npos);
    std::string vstyleStr;
    auto vsAttr = layerTag.find("fcc_vstyle=\"");
    if (vsAttr != std::string::npos) {
        auto vsEnd = layerTag.find('"', vsAttr + 12);
        vstyleStr = layerTag.substr(vsAttr + 12, vsEnd - vsAttr - 12);
    }
    std::vector<fcp::FcpVectorStyle> vstyles;
    fcp::parseFccVStyleAttr(vstyleStr, vstyles);
    auto curvesAttr = layerTag.find("fcc_curves=\"");
    if (curvesAttr != std::string::npos) {
        // (#14715根修) "fcc_curves=\""=12字符: 旧+13吞掉首字符
        // (O:前缀被吞→open丢失→非闭合曲线加载成闭合线框;
        // 首锚x经atof容错":"仍解析对→锚点数不变纯丢open,
        // 看图侧extractAttr偏移正确=两模式渲染分裂)
        auto curvesEnd = layerTag.find('"', curvesAttr + 12);
        std::string curvesStr = layerTag.substr(curvesAttr + 12, curvesEnd - curvesAttr - 12);
        std::vector<std::vector<std::pair<float,float>>> parsedAnchors;
        std::vector<char> parsedRect, parsedInv, parsedOpen;
        std::vector<std::vector<float>> parsedPress;   // (#14519) 锚点压力
        std::vector<std::string> parsedToks;   // A2: 内嵌样式token
        std::vector<std::string> parsedSvgSrc;   // (#3039) D: SVG源元素旁路token
        fcp::parseFccCurvesAttr(curvesStr, parsedAnchors, parsedRect, parsedInv,
                                &parsedOpen, &parsedToks, &parsedPress, &parsedSvgSrc);
        for (size_t pi = 0; pi < parsedAnchors.size(); pi++) {
            std::vector<Layer::CurvePt> pts;
            pts.reserve(parsedAnchors[pi].size());
            for (size_t ai = 0; ai < parsedAnchors[pi].size(); ai++) {
                float pr = (pi < parsedPress.size() && ai < parsedPress[pi].size())
                               ? parsedPress[pi][ai] : 1.f;
                pts.push_back({parsedAnchors[pi][ai].first, parsedAnchors[pi][ai].second, pr});
            }
            l->curveAnchors.push_back(std::move(pts));
            l->curveIsRect.push_back(parsedRect[pi] != 0);
            l->curveInverted.push_back(parsedInv[pi] != 0);
            l->curveOpen.push_back(pi < parsedOpen.size() ? parsedOpen[pi] : 0);
            // A2(#2859): token优先(每曲线携带自己的样式),
            // 无token/解码失败回退fcc_vstyle位置配对(旧档)
            fcp::FcpVectorStyle fv;
            bool tokOk = pi < parsedToks.size() && !parsedToks[pi].empty() &&
                         fcp::decodeVStyleToken(parsedToks[pi], fv);
            if (!tokOk)
                fv = (pi < vstyles.size()) ? vstyles[pi] : fcp::FcpVectorStyle{};
            Layer::VectorStyle st;
            // (#2830) 边线=画笔参数结构
            st.size = fv.size;
            st.hardness = fv.hardness;
            st.opacity = fv.opacity;
            st.shape = fv.shape;
            st.gradFill = (fv.fill != 0);
            memcpy(st.color, fv.line, 4);
            memcpy(st.gc1, fv.c1, 4);
            memcpy(st.gc2, fv.c2, 4);
            st.gx1 = fv.p[0]; st.gy1 = fv.p[1];
            st.gx2 = fv.p[2]; st.gy2 = fv.p[3];
            st.gradMode = fv.mode;   // (#2858) 渐变模式
            st.prSz = fv.prSz != 0;   // (#14519) 压感调制
            st.prOp = fv.prOp != 0;
            // (#3039) SVG旁路A4段还原(.fcc持久化载体, 与保存侧/看图链同构):
            // fv.svg=0(非SVG来源)时以下字段为默认值, 透传无害
            st.svg = fv.svg;
            st.sibling = fv.sibling;
            st.fillRule = fv.fillRule; st.cap = fv.cap; st.join = fv.join;
            st.paintOrder = fv.paintOrder; st.spread = fv.spread; st.miter = fv.miter;
            st.fx = fv.fx; st.fy = fv.fy;
            st.nstops = fv.nstops;
            memcpy(st.stopPos, fv.stopPos, sizeof st.stopPos);
            memcpy(st.stopCol, fv.stopCol, sizeof st.stopCol);
            st.snstops = fv.snstops;
            memcpy(st.sstopPos, fv.sstopPos, sizeof st.sstopPos);
            memcpy(st.sstopCol, fv.sstopCol, sizeof st.sstopCol);
            memcpy(st.sgx, fv.sgx, sizeof st.sgx);
            st.smode = fv.smode;
            st.dashCount = fv.dashCount; st.dashOff = fv.dashOff;
            memcpy(st.dash, fv.dash, sizeof st.dash);
            if (pi < parsedSvgSrc.size() && !parsedSvgSrc[pi].empty())
                fcp::decodeSvgSrcToken(parsedSvgSrc[pi], st.srcXml);
            l->curveStyles.push_back(st);
        }
        // (#3042 S3) T token 动画轨道表还原(.fcc 载体, 保存侧 fillFcpLayerInfo
        // 写入矢量层 curves 尾): 文档级单表首个命中层装载(仅空时装载——
        // 惰性片段延后恢复不覆盖会话内已编辑表); 曲线序 .fcc 往返 1:1 无
        // skip, targetCurves 直用。解码后的表与 SVG 导入路径同构(editorLoadSvgVector)。
        if (l->isVectorLayer) {
            EditorContext& actx = editorCtx();
            if (actx.svgAnims.empty()) {
                std::string tok = svganim::extractAnimToken(curvesStr);
                if (!tok.empty()) {
                    actx.svgAnims = svganim::decodeAnimPayload(tok);
                    actx.svgAnimsSig = svganim::tracksSignature(actx.svgAnims);
                }
            }
        }
    }
}

// (#2955) 工程载入共用段2: 偏移/图像层属性赋值。
// lw/lh=源PNG尺寸(惰性分支=画布占位尺寸); 正常路径与惰性层分支共用。
// (#3046) fccOffX/fccOffY=stack.xml fcc_offX/fcc_offY(合成空间附加平移,
// 独立于摆放offX/offY画布化逻辑, 原样进Layer供渲染链折算)
static void editorApplyLayerPlacement(Layer* l, bool isPdfImage, int offX, int offY,
                                      float fccOffX, float fccOffY,
                                      float sx, float sy, float rot,
                                      const std::string& hash, const std::string& bbox,
                                      const std::string& mat, bool edited,
                                      int lw, int lh, int canvasW, int canvasH) {
    l->fccOffX = fccOffX;
    l->fccOffY = fccOffY;
    // 偏移处理:
    // - fcc格式(layer尺寸==画布尺寸): 像素直接memcpy, offX/offY是渲染偏移
    // - Krita格式(layer尺寸<画布尺寸): 像素已放置到(offX,offY), 渲染偏移应为0
    // - (#2944图像层) 原生尺寸: offX/offY=画布px摆放 + scale/rotation
    if (isPdfImage) {
        l->offsetX = (float)offX;
        l->offsetY = (float)offY;
        l->scaleX = sx > 0.f ? sx : 1.f;
        l->scaleY = sy > 0.f ? sy : 1.f;
        l->rotation = rot;
        l->pdfImage = true;
        l->pdfImgEdited = edited;
        l->pdfImgHash = hash;
        l->pdfImgMat = mat;
        // 基线摆放 "offX,offY,scaleX,scaleY"(写回检测移动/缩放)
        {
            double b[4] = {(double)offX, (double)offY, 1, 1};
            size_t q = 0, n = 0;
            while (q < bbox.size() && n < 4) {
                size_t comma = bbox.find(',', q);
                b[n] = std::atof(bbox.c_str() + q);
                n++;
                if (comma == std::string::npos) break;
                q = comma + 1;
            }
            l->pdfImgBaseOffX = b[0];
            l->pdfImgBaseOffY = b[1];
            l->pdfImgBaseScaleX = b[2] > 0 ? b[2] : 1;
            l->pdfImgBaseScaleY = b[3] > 0 ? b[3] : 1;
        }
    } else if (lw == canvasW && lh == canvasH) {
        l->offsetX = (float)offX;
        l->offsetY = (float)offY;
    } else {
        l->offsetX = 0;
        l->offsetY = 0;
    }
}

// ============================================================================
// (#2960/#15065) 增量页图层提取: 插件首次只提取入口页图层数据, 其余页首次需要
// 显示(页行展开/切为显示页)时向插件请求 "#pg<page>" → 该页图层片段 .fcc(不含
// "PDF 背景"层, 背景走 #bg 管线), 主线程收割解析建层插入该页段位置。
// ============================================================================
static bool pageHasExtractedContent(EditorContext& ctx, int page) {
    for (auto& l : ctx.layers) {
        if (!l || l->pageBgStratum) continue;   // 惰性背景=派生数据, 不算已提取
        if ((l->page >= 0 ? l->page : ctx.pdfEditPage) == page) return true;
    }
    return false;
}

// 单飞起线程: 队列头页 → makeEditProjectForPath(src+"#pgN") (插件内部缓存幂等)
static void editorStartPageFragRequest(EditorContext& ctx) {
    if (ctx.pageFragReqPage >= 0 || ctx.pageFragPending.empty()) return;
    int page = *ctx.pageFragPending.begin();
    ctx.pageFragPending.erase(ctx.pageFragPending.begin());
    ctx.pageFragReqPage = page;
    ctx.pageFragResult.clear();
    ctx.pageFragDone.store(false);
    std::string req = ctx.pdfEditSource + "#pg" + std::to_string(page);
    ctx.pageFragThread = std::thread([req, page, &ctx]() {
        char* res = PluginHost::instance().makeEditProjectForPath(req.c_str());
        std::string out;
        if (res) { out = res; free(res); }
        ctx.pageFragResult = out;             // 先写结果
        ctx.pageFragDone.store(true);         // 后置标志(收割方据此读)
    });
    dbgPrint("[editor] (#2960) 增量页图层提取请求: P%d\n", page + 1);
}

void editorRequestPageLayers(EditorContext& ctx, int page) {
    if (!ctx.pageMode() || page < 0 || page >= ctx.pdfSourcePages) return;
    if (ctx.pdfEditSource.empty() || ctx.canvasW <= 0 || ctx.canvasH <= 0) return;
    if (pageHasExtractedContent(ctx, page)) return;   // 已有该页层数据(全量工程/已提取)
    if (ctx.pageFragEmptied.count(page)) return;      // (#2960) 该页被用户清空: 不再提取回原文
    if (ctx.pageFragFailed.count(page) || ctx.pageFragReqPage == page) return;
    ctx.pageFragPending.insert(page);
    editorStartPageFragRequest(ctx);
}

// 换文档/退出: 等在飞线程收尾并复位管线(结果按 reqPage 丢弃, 不并入新文档)
void cancelPageFragRequest(EditorContext& ctx) {
    if (ctx.pageFragThread.joinable()) ctx.pageFragThread.join();
    ctx.pageFragDone.store(false);
    ctx.pageFragReqPage = -1;
    ctx.pageFragResult.clear();
    ctx.pageFragPending.clear();
    ctx.pageFragFailed.clear();
    ctx.pageFragEmptied.clear();
    ctx.pagesPresentPrev.clear();
}

// 片段并入层栈: bottom-up 逐层建 Layer(与全量载入同口径), 插在首个更大页层之前
// (保持页段连续, 位于该页惰性背景层之上); histId 由 Layer 构造自动分配全新身份,
// 片段内调色范围链接按 old→new 映射重写; 活动层/多选索引随插入平移。
static int editorMergePageFragment(EditorContext& ctx, int page, const std::string& fragPath) {
    fcp::FcpDocument doc;
    if (!fcp::loadFcp(fragPath, doc, false, true) || !doc.loaded) return 0;
    if (doc.canvasW != ctx.canvasW || doc.canvasH != ctx.canvasH)
        dbgPrint("[editor] (#2960) 片段画布不匹配 P%d %dx%d ≠ 工程 %dx%d\n",
                 page + 1, doc.canvasW, doc.canvasH, ctx.canvasW, ctx.canvasH);
    const int insertAt0 = [&]() {
        for (int i = 0; i < (int)ctx.layers.size(); i++) {
            Layer* l = ctx.layers[i].get();
            if (!l) continue;
            if ((l->page >= 0 ? l->page : ctx.pdfEditPage) > page) return i;
        }
        return (int)ctx.layers.size();
    }();
    int insertAt = insertAt0;
    std::map<uint32_t, uint32_t> idMap;
    int added = 0;
    for (auto& info : doc.layers) {   // bottom-up(与全量载入同序)
        if ((info.page >= 0 ? info.page : page) != page) continue;   // 防御: 只取该页
        const bool isCurve = (info.fccType == "curve" || info.fccType == "curve-text" ||
                              (info.fccType == "mask" && !info.curves.empty()));   // (#3041) curve-mask 链(修复既有缺口: 曲线蒙版 .fcc 往返丢锚点)
        const bool isText = (info.fccType == "text");
        auto l = std::make_unique<Layer>(ctx.ensureUniqueName(info.name, -1),
                                         info.image ? info.w : ctx.canvasW,
                                         info.image ? info.h : ctx.canvasH);
        l->opacity = info.opacity;
        l->visible = info.visible;
        l->locked = info.locked;
        l->page = page;                            // (#2944) 页面归宿
        l->inverted = info.inverted;               // (#2749) 反相
        decodeAdjustAttr(info.adjustStr, l->adjust);
        decodeMaskLinksAttr(info.adjustMaskStr, l->adjust);   // (#2749) 范围链接
        if (!info.objIdx.empty()) {   // (#2952 D3/R4) 对象锚点 csv → int 清单(与载入同口径)
            size_t q = 0;
            while (q < info.objIdx.size()) {
                size_t comma = info.objIdx.find(',', q);
                l->pdfObjIdx.push_back(std::atoi(info.objIdx.c_str() + q));
                if (comma == std::string::npos) break;
                q = comma + 1;
            }
        }
        l->pdfObjSegs = info.objSegs;   // (#2968) 合并curve层段表透传(插件写回段配对)
        idMap[info.layerId] = l->histId;
        if (isText) {
            // (#2947) textItems=数据源, pixels=烘焙缓存。(#15112修) 烘焙推迟到
            // 基线/残底 want 建立之后(循环内残底未建→谓词空集不烘焙=stratum
            // 在途期文字空洞); 见下方并入完成后统一烘焙。
            l->isTextLayer = true;
            if (!fccedit::parseTextItemsAttr(info.textboxes, l->textItems))
                l->textItems.clear();
        } else if (isCurve) {
            l->isCurveLayer = true;
            l->isTextMask = (info.fccType == "curve-text");
            if (info.fccType == "mask") l->isMaskLayer = true;   // (#3041) curve-mask 链: 片段合并路径也要置蒙版标志(与载入/导入路径同口径)
            l->initEraseMask();
            // 片段 eraseMask 已画布化(parseFcp), 尺寸不符时按小者铺放
            memcpy(l->eraseMask.data(), info.eraseMask.data(),
                   std::min(l->eraseMask.size(), info.eraseMask.size()));
            // 锚点/矢量样式: 合成属性串走载入同款还原函数(含 #14715 open 口径)
            std::string tag = "fcc_curves=\"" + info.curves + "\" fcc_vstyle=\"" +
                              info.vstyles + "\"" +
                              (info.vectorMode ? " fcc_vector=\"1\"" : "");
            editorRestoreLayerCurveAnchors(l.get(), tag);
            l->maskTexDirty = true;
            l->invalidateMaskDirtyRect();
        } else {
            if (info.fccType == "mask") l->isMaskLayer = true;
            memcpy(l->pixels.data(), info.rgba.data(),
                   std::min(l->pixels.size(), info.rgba.size()));
            editorApplyLayerPlacement(l.get(), info.image, info.offX, info.offY,
                                      info.fccOffX, info.fccOffY,   // (#3046)
                                      info.scaleX, info.scaleY, info.rotation,
                                      info.imgHash, info.imgBbox, info.imgMat,
                                      info.imgEdited, info.w, info.h,
                                      ctx.canvasW, ctx.canvasH);
        }
        l->texDirty = true;
        ctx.layers.insert(ctx.layers.begin() + insertAt++, std::move(l));
        added++;
    }
    if (added <= 0) return 0;
    // 片段内范围链接换新 histId(指向片段外的引用置0=不限制, 主工程该页原无层)
    for (int i = insertAt0; i < insertAt; i++) {
        Layer* l = ctx.layers[i].get();
        if (!l) continue;
        for (uint32_t& link : l->adjust.maskLinks) {
            auto it = idMap.find(link);
            link = (it != idMap.end()) ? it->second : 0;
        }
    }
    // (#15112) 片段并入层与全量载入同口径标记 PDF 对象层并记基线(矢量内容签名/
    // 图像摆放旋转基线): 未标记则该页对象层不参与 stratum 分层渲染, 画面缺其像素。
    for (int i = insertAt0; i < insertAt; i++) {
        Layer* l = ctx.layers[i].get();
        if (!l) continue;
        if (l->pdfImage) {
            l->pdfObjLayer = true;
            l->pdfImgBaseRot = l->rotation;
        } else if (l->isCurveLayer && l->isVectorLayer) {
            l->pdfObjLayer = true;
            l->pdfCurveBaseSig = layerVectorSignature(*l);
        }
    }
    // 索引平移(同背景建层口径): 活动层与多选集随插入点后移
    if (ctx.activeLayerIdx >= insertAt0) ctx.activeLayerIdx += added;
    std::set<int> nsel;
    for (int idx : ctx.multiSelectIndices) nsel.insert(idx >= insertAt0 ? idx + added : idx);
    ctx.multiSelectIndices = std::move(nsel);
    // (#2960) 并入层的对象序记入该页基线 → 增量页对象纳入统一 want 源(未编辑
    // 留背景, 层删除/隐藏后进删除集); 序号即使层被删除也保留在基线(原文不回带)。
    {
        auto& base = ctx.pageBgObjBaseline[page];
        std::set<int> s(base.begin(), base.end());
        for (int i = insertAt0; i < insertAt; i++) {
            Layer* l = ctx.layers[i].get();
            if (!l) continue;
            if (l->isTextLayer) {
                for (const auto& it : l->textItems)
                    for (const auto& r : it.srcRuns)
                        if (r.objIndex >= 0) s.insert(r.objIndex);
            } else {
                for (int v : l->pdfObjIdx) if (v >= 0) s.insert(v);
            }
        }
        base.assign(s.begin(), s.end());
    }
    // (#15112修) 残底 want 就绪后统一烘焙并入的文本层: stratum 在途/未请求
    // (不新鲜) → 谓词给全集=全量烘焙, 文字即时可见; stratum 收割后 rebake
    // 自动收敛到分层承载。旧序(层创建循环内烘焙)时残底未建 → 谓词空集
    // 不烘焙 → stratum 到达前整页文字不显示。
    editorPageBgWant(page);
    for (int i = insertAt0; i < insertAt; i++) {
        Layer* l = ctx.layers[i].get();
        if (!l || !l->isTextLayer || l->textItems.empty()) continue;
        l->pixels.assign((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
        const std::vector<int> bs = editorTextBakeApplied(page, *l);
        fccedit::bakeTextItems(l->textItems, l->pixels.data(), ctx.canvasW, ctx.canvasH,
                               bs.empty() ? nullptr : &bs);
        l->texDirty = true;
    }
    ctx.renumberPages();   // (#15007/#15040) 页组连续化+P前缀按ordinal重建+bg want对账
    // (#15136②) 懒加载页片段并入是"数据加载"而非用户编辑 — 不走 markDirty 置
    // backupDirty(同 #5252 全量底图并入先例): 切页即弹"未保存变更"确认框=风主
    // 按Q退出"卡死几十秒"根因(框弹了没人点, RPC/自动化无人消费)。
    // 保存判定仅认用户编辑(笔迹/调色/删除/移动等 markDirty 调用点)。
    ctx.compositeDirty = true;
    ctx.markSceneDirtyFull();
    g_viewer.needsUpdate = true;
    dbgPrint("[editor] (#2960) 增量页图层并入: P%d %d层(栈共%zu层)\n",
             page + 1, added, ctx.layers.size());
    return added;
}

bool pollPageLayers(EditorContext& ctx) {
    if (!ctx.pageMode()) return false;
    // 显示页无该页图层数据 → 统一入口补请求(切页/键盘导航/pending收割等全部路径)
    int dp = ctx.currentEditPage();
    if (dp >= 0 && dp < ctx.pdfSourcePages && !pageHasExtractedContent(ctx, dp))
        editorRequestPageLayers(ctx, dp);
    if (ctx.pageFragReqPage < 0 || !ctx.pageFragDone.load()) return false;
    const int page = ctx.pageFragReqPage;
    const std::string path = ctx.pageFragResult;
    if (ctx.pageFragThread.joinable()) ctx.pageFragThread.join();
    ctx.pageFragDone.store(false);
    ctx.pageFragReqPage = -1;
    const int added = path.empty() ? 0 : editorMergePageFragment(ctx, page, path);
    if (added <= 0) {
        ctx.pageFragFailed.insert(page);
        dbgPrint("[editor] (#2960) 增量页图层提取失败: P%d (%s)\n", page + 1,
                 path.empty() ? "插件无产出" : "片段无该页层");
    }
    editorStartPageFragRequest(ctx);   // 单飞队列续跑(Ctrl+Shift 连选多页)
    return added > 0;
}

// (#3037 #15372) 文档栈内容签名 — SVG 源旁路"未编辑"判定: 与导入时快照一致
// → 保存输出逐字节原文。覆盖全部可观测变更: 层数/画布/每层(矢量=
// layerVectorSignature, 像素=全字节块哈希)/opacity/offset/visible/文本项字段。
static uint64_t svgStackSignature(EditorContext& ctx) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](uint64_t v) { h ^= v; h *= 1099511628211ull; };
    auto mixF = [&mix](float f) { uint32_t b; memcpy(&b, &f, 4); mix(b); };
    mix((uint64_t)ctx.layers.size());
    mix((uint64_t)ctx.canvasW << 32 | (uint64_t)ctx.canvasH);
    for (auto& l : ctx.layers) {
        if (!l) { mix(0); continue; }
        if (l->isVectorLayer || l->isCurveLayer) {
            mix(layerVectorSignature(*l));
            // (#3039) SVG旁路字段入签名: A4字段/D token原文(srcXml)变更
            // (含锚点编辑置_dirty清空、渐变面板/旁路参数修改) → 签名变化
            // → 不再走"未编辑原文直出"通道(逐字节对等仅限真正未编辑)
            for (size_t ci = 0; ci < l->curveStyles.size(); ci++) {
                const auto& s = l->curveStyles[ci];
                if (!s.svg) continue;
                mix((uint64_t)0x3039);
                mix((uint64_t)s.sibling); mix((uint64_t)s.fillRule);
                mix((uint64_t)s.cap); mix((uint64_t)s.join);
                mix((uint64_t)s.paintOrder); mix((uint64_t)s.spread);
                mixF(s.miter); mixF(s.dashOff); mix((uint64_t)s.dashCount);
                for (int i = 0; i < s.dashCount; i++) mixF(s.dash[i]);
                mix((uint64_t)s.nstops); mix((uint64_t)s.snstops);
                for (int i = 0; i < s.nstops; i++) mixF(s.stopPos[i]);
                for (int i = 0; i < s.nstops * 4; i++) mix(s.stopCol[i]);
                for (int i = 0; i < s.snstops; i++) mixF(s.sstopPos[i]);
                for (int i = 0; i < s.snstops * 4; i++) mix(s.sstopCol[i]);
                mixF(s.fx); mixF(s.fy);
                for (int i = 0; i < 4; i++) mixF(s.sgx[i]);
                mix((uint64_t)s.smode);
                mix((uint64_t)s.srcXml.size());
                for (size_t k = 0; k < s.srcXml.size(); k++)
                    mix((uint64_t)(unsigned char)s.srcXml[k]);
            }
        }
        if (!l->pixels.empty()) {
            mix((uint64_t)l->pixels.size());
            for (size_t i = 0; i + 8 <= l->pixels.size(); i += 8) {
                uint64_t v; memcpy(&v, l->pixels.data() + i, 8); mix(v);
            }
        }
        if (l->isTextLayer) {
            mix((uint64_t)l->textItems.size());
            for (auto& it : l->textItems) {
                mixF(it.x); mixF(it.y); mixF(it.w); mixF(it.h);
                mixF((float)it.fontSizePx); mix((uint64_t)it.text.size());
                for (size_t k = 0; k < it.text.size(); k++) mix((uint64_t)(unsigned char)it.text[k]);
                for (int k = 0; k < 4; k++) mix(it.color[k]);
            }
        }
        mixF(l->opacity); mixF(l->offsetX); mixF(l->offsetY);
        mixF(l->fccOffX); mixF(l->fccOffY);   // (#3046) offset变化=栈变化(SVG未编辑判定)
        mix(l->visible ? 1 : 2);
        mix((uint64_t)l->name.size());
        for (size_t k = 0; k < l->name.size(); k++) mix((uint64_t)(unsigned char)l->name[k]);
    }
    return h;
}

// ============================================================================
// (#3054 S3) SVG SMIL/CSS 动画轨道 → 帧图层转换(导入时一次性物化) —
// "编辑SVG时, 自动创建帧图层, 子图层包含SVG所有矢量图和文本图层。一个帧图层
// 对应一个关键帧"(#3051 第3步):
//   a. 采样时刻 = 各有效轨道 keyTimes→绝对秒(begin+t*dur 单周期)并集+0, 去重;
//      ≥2 时刻才转换, 否则保持 legacy 轨道模式(动态求值显示)。
//   b. 逐时刻物化: svgAnimApplyToVectorData(编辑/看图唯一实现, 样式覆盖经
//      applyOverridesToStyle alpha 链除权乘算 + transform 锚点画布px域仿射 +
//      边线宽随缩放) — 求值输入 perCurve/base 与 ensureSvgAnimVectorDisplay
//      逐行同口径(含 srcXml 同源拆分对回溯), 每帧从原始基态求值(不叠加)。
//   c. 帧组: 帧0=原矢量层(就地物化 t_0, 层身份保持); 帧k≥1=深拷贝+新histId+
//      inheritId=帧k-1层histId(S1 继承链: 改继承子图层→未修改层跟随=关键帧联动
//      自动变化); frameDelay=时刻差(末帧=1/animFps 缺省)。文本/image/裁剪蒙版层
//      保持公共层(frame=-1)不动。
//   d~f. animMode 接管+帧0独显; svgAnims 清空(legacy 求值分支失效, S2 帧模式
//      时钟接管播放); svgSourceSig 按转换后新栈重算(未编辑基线: 保存 SVG 仍走
//      svgSourceRaw 字节级直出旁路, 未编辑往返原文自带 SMIL→重载再转换)。
// 失败(无矢量层/无有效时刻/无轨道命中曲线)→保留 legacy 轨道模式不转换。
// ============================================================================
static bool svgAnimToFrameLayers(EditorContext& ctx) {
    if (ctx.svgSourceRaw.empty() || ctx.svgAnims.empty()) return false;
    // SVG 来源矢量曲线层(导入=单一矢量层; 保守取首个 svg 旁路层)
    int vIdx = -1;
    for (int i = 0; i < (int)ctx.layers.size() && vIdx < 0; i++) {
        Layer* l = ctx.layers[i].get();
        if (!l || !l->isCurveLayer || !l->isVectorLayer || l->frame >= 0) continue;
        for (const auto& st : l->curveStyles)
            if (st.svg) { vIdx = i; break; }
    }
    if (vIdx < 0) return false;
    Layer* base = ctx.layers[vIdx].get();

    // a. 采样时刻: 有效轨道 keys.keyTimes → 绝对秒, 并集排序去重(近重合合并,
    // 防零时长帧)+并入 0。
    // (#3063 F2b) 帧轨道(#3055 S4 合成)末键=纯 hold(t≈1, 值=前键值; linear
    // keyTimes 须首 0 末 1 的末段保持约束), 不代表新帧→排除该采样时刻;
    // 真 SMIL 末键值变化仍采样。trackSpan=贡献时刻轨道的 begin+dur 最大值
    // (F2c 末帧时长=总时长−末采样时刻)。
    std::vector<double> times{0.0};
    double trackSpan = 0.0;
    // (#3085 F11-问题2修法D) 帧边界优先读导出标记 fcc-fr(=paced 预折算**前**的
    // 原始帧时刻串)。折算后 keyTimes=[0,1,1] 的并集推断只剩两端 → 中间帧边界
    // 丢失(帧时长 0/dur)=等速往返丢帧; 标记缺失(旧文件/外部 SVG)走原 keyTimes
    // 并集推断。标记值=轨道归一化时刻(×dur+begin 绝对秒)。
    {
        std::vector<double> frTimes;
        for (const auto& tr : ctx.svgAnims) {
            if (tr.keys.empty() || tr.dur <= 0.f) continue;
            trackSpan = std::max(trackSpan, (double)tr.begin + (double)tr.dur);
            const std::string* srcs[2] = {&tr.rawXml, &tr.hostElem};
            for (const std::string* src : srcs) {
                if (src->empty()) continue;
                size_t p = src->find("fcc-fr=\"");
                if (p == std::string::npos) continue;
                size_t e2 = src->find('"', p + 8);
                if (e2 == std::string::npos) break;
                const std::string fr = src->substr(p + 8, e2 - (p + 8));
                size_t q = 0;
                while (q <= fr.size()) {
                    size_t sc = fr.find(';', q);
                    std::string tok = (sc == std::string::npos) ? fr.substr(q)
                                                                : fr.substr(q, sc - q);
                    if (!tok.empty())
                        frTimes.push_back((double)tr.begin +
                                          std::atof(tok.c_str()) * (double)tr.dur);
                    if (sc == std::string::npos) break;
                    q = sc + 1;
                }
                break;
            }
        }
        if (!frTimes.empty()) {
            times = std::move(frTimes);
            times.push_back(0.0);   // 帧序列恒含 t=0(下方排序去重合并)
        } else {
    for (const auto& tr : ctx.svgAnims) {
        if (tr.keys.empty() || tr.dur <= 0.f) continue;
        const double span = (double)tr.begin + (double)tr.dur;
        for (size_t ki = 0; ki < tr.keys.size(); ++ki) {
            const auto& k = tr.keys[ki];
            if (ki > 0 && ki + 1 == tr.keys.size() &&
                std::abs((double)k.t - 1.0) < 1e-6 &&
                k.value == tr.keys[ki - 1].value)
                continue;   // 纯 hold 尾键=末帧值保持, 非 distinct 帧
            times.push_back((double)tr.begin + (double)k.t * (double)tr.dur);
            trackSpan = std::max(trackSpan, span);
        }
    }
        }
    }
    std::sort(times.begin(), times.end());
    {
        std::vector<double> uni;
        for (double t : times) {
            if (!uni.empty() && t - uni.back() < 1e-4) continue;
            uni.push_back(t);
        }
        times = std::move(uni);
    }
    if (times.size() < 2) return false;   // 单一时刻无可分帧 → legacy 轨道模式

    // b. 求值结构(与 ensureSvgAnimVectorDisplay 同口径): vd序↔Layer曲线序映射
    // (layerVectorData skip 口径) + perCurve(targetCurves 命中; 未命中轨道不参与
    // 物化) + base op 系(srcXml 回溯最近 svg 且非空)
    std::vector<int> vdSrc;
    for (size_t ci = 0; ci < base->curveAnchors.size(); ci++) {
        bool open = (ci < base->curveOpen.size()) && (base->curveOpen[ci] != 0);
        if (base->curveAnchors[ci].size() < (open ? 2u : 3u)) continue;
        vdSrc.push_back((int)ci);
    }
    const size_t n = vdSrc.size();
    std::vector<std::vector<const svganim::Track*>> perCurve(n);
    std::vector<svganim::Base> baseArr(n);
    bool anyHit = false;
    for (size_t i = 0; i < n; i++) {
        const int lc = vdSrc[i];
        if (lc < 0 || lc >= (int)base->curveStyles.size()) continue;
        for (const auto& tr : ctx.svgAnims)
            if (std::find(tr.targetCurves.begin(), tr.targetCurves.end(), lc)
                != tr.targetCurves.end())
                perCurve[i].push_back(&tr);
        if (!perCurve[i].empty()) anyHit = true;
        std::string sx = base->curveStyles[lc].srcXml;
        if (sx.empty()) {
            for (int k = lc - 1; k >= 0; k--)
                if (base->curveStyles[k].svg && !base->curveStyles[k].srcXml.empty()) {
                    sx = base->curveStyles[k].srcXml; break;
                }
        }
        svganim::baseFromXml(sx, baseArr[i]);
    }
    if (!anyHit) return false;   // 无轨道命中本层曲线(无可物化值) → legacy

    // c. 帧组: 帧0=原矢量层; 帧k≥1 先从原始基态克隆(逐帧求值输入恒为原始态,
    // 与 legacy 显示链从当前层状态求值在导入时点同源)
    const int nF = (int)times.size();
    const float defDur = 1.f / (ctx.animFps > 0 ? (float)ctx.animFps : 12.f);
    // (#3063 F2c) 末帧时长: 采纳时刻轨道总时长−末采样时刻(S4 帧轨道
    // begin=0/dur=帧总时长 D → 精确还原末帧 frameDelay); 差值过小或无
    // 依据→1/animFps 缺省(legacy 语义)
    float lastDur = defDur;
    if (trackSpan - times[nF - 1] > 0.01) lastDur = (float)(trackSpan - times[nF - 1]);
    std::vector<Layer*> frameLayer(nF, nullptr);
    frameLayer[0] = base;
    base->frame = 0;
    base->isAnimationFrame = true;
    base->frameDelay = (float)(times[1] - times[0]);
    int pos = vIdx + 1;   // 帧1..n-1 顺序插在帧0上方(帧段连续, clip/文本层上移)
    for (int k = 1; k < nF; k++) {
        auto nl = base->clone();                        // 深拷贝+新histId(clone内置)
        nl->pixels.clear();
        nl->pixels.shrink_to_fit();                     // 矢量层无像素语义(与导入同口径)
        nl->frame = k;
        nl->isAnimationFrame = true;
        nl->frameDelay = (k + 1 < nF) ? (float)(times[k + 1] - times[k]) : lastDur;
        nl->name = ctx.ensureUniqueName(base->name + " F" + std::to_string(k), -1);
        ctx.layers.insert(ctx.layers.begin() + pos, std::move(nl));
        frameLayer[k] = ctx.layers[pos].get();
        pos++;
    }
    for (int k = 1; k < nF; k++)   // 继承链: 帧←k-1帧(快照对0=首sync初始化不拷贝)
        frameLayer[k]->inheritId = frameLayer[k - 1]->histId;

    // (#3085 F11-问题2) 帧级插值还原: 导入的 SVG 帧轨道此前不设置 frameInterp
    // (恒 0=离散 → "等速插值变成离散")。口径: 轨道原文 fcc-interp 标记优先(我们
    // 导出 paced 预折算 linear 后的等速标记), 缺失按 calcMode 推断(paced=3→4等速,
    // spline→3样条, discrete→0, linear→1), 取命中本层曲线轨道的最大档。
    {
        auto calcToInterp = [](int cm) {
            if (cm == 3) return 4;   // paced(内部求值等速)→等速
            if (cm == 2) return 3;   // spline→样条
            if (cm == 1) return 0;   // discrete→离散
            return 1;                // linear→线性
        };
        int interpMax = 0;
        for (const auto& tr : ctx.svgAnims) {
            if (tr.keys.empty()) continue;
            bool hit = false;
            for (size_t i = 0; i < n && !hit; i++)
                if (std::find(tr.targetCurves.begin(), tr.targetCurves.end(), vdSrc[i])
                    != tr.targetCurves.end()) hit = true;
            if (!hit) continue;
            int iv = -1;
            {
                const std::string* srcs[2] = {&tr.rawXml, &tr.hostElem};
                for (const std::string* src : srcs) {
                    if (!src->empty()) {
                        size_t p = src->find("fcc-interp=\"");
                        if (p != std::string::npos) {
                            size_t e2 = src->find('"', p + 12);
                            if (e2 != std::string::npos)
                                iv = std::atoi(src->substr(p + 12, e2 - (p + 12)).c_str());
                            break;
                        }
                    }
                }
            }
            if (iv < 0 || iv > 4) iv = calcToInterp(tr.keys[0].calcMode);
            interpMax = std::max(interpMax, iv);
        }
        for (int k = 0; k < nF; k++) frameLayer[k]->frameInterp = interpMax;
    }

    // b'. 逐时刻物化(每帧从自身原始基态求值 → 锚点/样式写回; 代码级断言:
    // 回读帧数据签名==求值签名, 写回映射零偏差)
    // (#3085 F11-问题2修法C) 帧物化=**路标值语义**: 求值强制 discrete(键值=帧值)。
    // 按轨道自身 calcMode 求值会在帧边界求出混合值(风主 t2.svg paced 轨在
    // t=0.1s 处=16.7% 混色≈原色 → "改色丢失"实测根因)。播放插值语义由
    // frameInterp 承担(求值器), 帧内存储值只取路标。副本轨道表(键 calcMode=1)。
    std::vector<svganim::Track> discTracks;
    {
        size_t need = 0;
        for (const auto& pc : perCurve) need += pc.size();
        discTracks.reserve(need);
    }
    std::vector<std::vector<const svganim::Track*>> perCurveD(n);
    for (size_t i = 0; i < n; i++) {
        for (const svganim::Track* tr : perCurve[i]) {
            discTracks.push_back(*tr);
            svganim::Track& dt = discTracks.back();
            for (auto& kk : dt.keys) kk.calcMode = 1;   // discrete=帧路标
            // (#3051 处理轮8) 新导出把等速折算成 linear+等价keyTimes(如[0,1,1]),
            // 帧边界(0.1667)落在段内 → 离散求值取到 keys[0](帧0值) = 帧k≥1 路
            // 标物化丢值(风主#15482 02:07: t2.svg新导出导入改色再丢)。物化副本
            // 按轨道自带 fcc-fr 帧边界标记(=折算前 keyTimes)还原键时刻: times[]
            // 与此同源解析(同 fr 值×dur), 离散求值精确命中帧路标键; 标记外的
            // 尾键(纯hold)恒 t=1 保 keyTimes 末值合法。
            {
                const std::string* srcs[2] = {&tr->rawXml, &tr->hostElem};
                for (const std::string* s : srcs) {
                    if (s->empty()) continue;
                    size_t p = s->find("fcc-fr=\"");
                    if (p == std::string::npos) continue;
                    size_t e = s->find('"', p + 8);
                    if (e == std::string::npos) continue;
                    const std::string v = s->substr(p + 8, e - (p + 8));
                    std::vector<float> fr;
                    size_t st = 0;
                    while (st <= v.size()) {
                        size_t sc = v.find(';', st);
                        std::string tk = v.substr(
                            st, (sc == std::string::npos ? v.size() : sc) - st);
                        if (!tk.empty()) fr.push_back((float)atof(tk.c_str()));
                        if (sc == std::string::npos) break;
                        st = sc + 1;
                    }
                    for (size_t ki = 0; ki < fr.size() && ki < dt.keys.size(); ki++)
                        if (fr[ki] >= 0.f && fr[ki] <= 1.f) dt.keys[ki].t = fr[ki];
                    if (!dt.keys.empty()) dt.keys.back().t = 1.f;
                    break;
                }
            }
            perCurveD[i].push_back(&dt);
        }
    }
    int verifyFail = 0;
    for (int k = 0; k < nF; k++) {
        Layer* l = frameLayer[k];
        VectorCurveData data;
        layerVectorData(*l, data);                      // 此刻各帧层=原始基态克隆
        svgAnimApplyToVectorData(perCurveD, baseArr, times[k], data,
                                 ctx.canvasW, ctx.canvasH, &vdSrc);
        const uint64_t want = vectorCurveDataSignature(data);
        for (size_t i = 0; i < data.anchors.size() && i < vdSrc.size(); i++)
            l->curveAnchors[vdSrc[i]] = data.anchors[i];
        for (size_t i = 0; i < data.styles.size() && i < vdSrc.size(); i++)
            l->curveStyles[vdSrc[i]] = data.styles[i];
        l->vectorSig = 0; l->vectorDispSig = 0; l->maskVecSig = 0;   // RT/mask 缓存失效
        l->markFullChange();
        VectorCurveData rd;                             // 回读断言(帧k画面==SMIL t_k)
        layerVectorData(*l, rd);
        if (rd.anchors.size() != data.anchors.size() ||
            vectorCurveDataSignature(rd) != want)
            verifyFail++;
    }

    // d. 动画模式接管: 帧段连续化(幂等)+帧0独显+当前帧0+选帧0组顶
    ctx.animMode = true;
    ctx.svgAnimFrames = true;
    ctx.renumberFrames();
    ctx.animFrameCur = 0;
    ctx.setDisplayFrameExclusive(0);
    ctx.activeLayerIdx = vIdx;                          // 帧0组顶(单层组=原矢量层)
    ctx.multiSelectIndices.clear();
    ctx.sanitizeSelection();
    // e. 轨道已物化: 清空轨道表(渲染链 11472 legacy 分支自然失效; SVG动画面板隐藏)
    ctx.svgAnims.clear();
    ctx.svgAnimsSig = svganim::tracksSignature(ctx.svgAnims);
    ctx.svgAnimTime = 0;
    ctx.svgAnimPlaying = false;
    ctx.svgAnimSel = -1;
    // f. 转换后新栈 = 未编辑基线(svgSourceRaw 字节级直出旁路保持)
    ctx.svgSourceSig = svgStackSignature(ctx);
    ctx.compositeDirty = true;
    ctx.markSceneDirtyFull();
    notifyLayersChanged();
    g_viewer.needsUpdate = true;
    dbgPrint("[editor] (#3054 S3) SVG动画→帧图层: 层\"%s\" 帧数=%d 时刻数=%zu "
             "帧时长=%.3fs~%.3fs %s\n",
             base->name.c_str(), nF, times.size(),
             (float)(times[1] - times[0]), frameLayer[nF - 1]->frameDelay,
             verifyFail ? "物化校验FAIL(回读签名≠求值签名)" : "物化校验PASS");
    return true;
}

// ============================================================================
// (#3003风主令 msg#15259) SVG 进入编辑 = 矢量图编辑(不是编辑渲染后的像素)
// decodeSvgVectors(nanosvg几何 + #3041 text/image/clip 独立扫描) → 图层集:
// 单一矢量曲线层(文档绘制序=图层内曲线遮盖序, 锚点归一化画布, fill/stroke 样式
// 映射) + imageItems→像素层(解码已内嵌化, offset摆放 scale=1) + textItems→文本层
// (复用 fcc_textboxes/editor_text, bakeTextItems 烘焙显示; 导出 X9 已对等往返)。
// clipPath 引用→curve-mask 链(isMaskLayer 曲线层; fcc 蒙版=编辑范围语义, 渲染裁剪
// 显示降级 svg-todo §5)。不建像素底图、不走显示档 blit 与全量像素补齐。
// overlay/蒙版经 notifyLayersChanged 以层=权威重建。
// ============================================================================
static bool editorLoadSvgVector(EditorContext& ctx, const std::string& path,
                                const SvgVectorDoc& doc) {
    if (doc.width <= 0 || doc.height <= 0) return false;
    if (doc.curves.empty() && doc.textItems.empty() && doc.imageItems.empty()) return false;   // (#3041) 纯text/image可编辑

    const float iw = (float)doc.width, ih = (float)doc.height;
    std::vector<std::vector<Layer::CurvePt>> anchors;
    std::vector<char> isRect, inverted, open;
    std::vector<Layer::VectorStyle> styles;
    std::vector<int> edCurveIdx;                 // (#3042) doc.curves序→编辑曲线层序(-1=skip)
    for (const SvgVecCurve& c : doc.curves) {
        std::vector<Layer::CurvePt> pts;
        pts.reserve(c.pts.size());
        for (const SvgVecPt& p : c.pts)
            pts.push_back({(float)(p.x / iw), (float)(p.y / ih), 1.f});
        if (pts.size() < (c.closed ? 3u : 2u)) { edCurveIdx.push_back(-1); continue; }   // 有效性(layerCurveValid口径)
        anchors.push_back(std::move(pts));
        isRect.push_back(c.polyline ? 1 : 0);   // 全直线→直角采样(尖角零偏差)
        inverted.push_back(c.hole ? 1 : 0);     // 嵌套子路径→反相挖孔
        open.push_back(c.closed ? 0 : 1);
        Layer::VectorStyle st{};
        st.shape = 0;                           // 圆头画笔(边线沿曲线打 dab)
        if (c.hasStroke) {
            st.size = c.strokeWidth;            // SVG 描边线宽(px, 已含 transform)
            st.hardness = 1.f;                  // 描边=硬边
            st.opacity = c.strokeOpacity;       // stroke-opacity×shape opacity
            memcpy(st.color, c.strokeCol, 4);
        } else {
            st.size = 0.f; st.opacity = 0.f;    // 无边线(仅填充)
        }
        st.gradFill = c.hasFill;                // 填充=双端色(纯色=两端同色)
        memcpy(st.gc1, c.fillCol0, 4);
        memcpy(st.gc2, c.fillCol1, 4);
        st.gradMode = c.fillMode;               // 0=线性 1=径向
        st.gx1 = (float)(c.gx0 / iw); st.gy1 = (float)(c.gy0 / ih);
        st.gx2 = (float)(c.gx1 / iw); st.gy2 = (float)(c.gy1 / ih);
        // (#3039) SVG语义旁路全量透传(A4段+D token): 与看图链 svgCacheViewerLayers
        // 同口径 → .fcc 持久化与导出重生成还原共用; 焦点/描边渐变端点归一化同锚点
        st.svg = 1;
        st.sibling = c.siblingOfPrev ? 1 : 0;
        st.fillRule = c.fillRule; st.cap = c.cap; st.join = c.join;
        st.miter = c.miter; st.paintOrder = c.paintOrder; st.spread = c.spread;
        st.fx = (c.fx <= -1e29f) ? -1e30f : c.fx / iw;   // 哨兵保持哨兵(归一化不破坏判定)
        st.fy = (c.fy <= -1e29f) ? -1e30f : c.fy / ih;
        int nst = (int)c.fillStops.size();
        if (nst > Layer::VectorStyle::kMaxStops) nst = Layer::VectorStyle::kMaxStops;
        st.nstops = nst;
        for (int i = 0; i < nst; i++) {
            st.stopPos[i] = c.fillStops[i].off;
            memcpy(st.stopCol + i * 4, c.fillStops[i].col, 4);
        }
        int snst = (int)c.strokeStops.size();
        if (snst > Layer::VectorStyle::kMaxStops) snst = Layer::VectorStyle::kMaxStops;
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
        st.srcXml = c.srcXml;
        st.glowSigma = c.glowSigma;   // (#3182④) 辉光σ透传(SVG导入)
        st.furScale = c.furScale;     // (#3182①) 毛绒参数透传(SVG导入)
        st.furFreq = c.furFreq;
        styles.push_back(st);
        edCurveIdx.push_back((int)styles.size() - 1);
    }
    if (anchors.empty() && doc.textItems.empty() && doc.imageItems.empty()) return false;   // (#3041) 纯text/image文档可载入

    // 文档态复位(与 ora/fcc 分支同口径: 上一文档可能是 PDF/多页工程)
    ctx.pdfEditPage = -1;
    ctx.pdfSourcePages = 0;
    ctx.pdfEditSource.clear();
    ctx.projZip.reset();
    cleanupPageThumbs(ctx);
    cleanupFrameThumbs(ctx);
    cancelPageBgRequest(ctx);
    cancelPageFragRequest(ctx);
    cancelStratumRequests();
    ctx.pageBgRmApplied.clear();
    ctx.pageBgRmFailedSig.clear();
    ctx.pendingDisplayPage = -1;
    ctx.pendingSelectPages.clear();
    ctx.pendingSelectExclusive = false;

    ctx.clearLayersForDocument();   // (#2745) 换文档: 多选状态一并重置
    ctx.sourceImagePath = path;
    ctx.initCanvas(doc.width, doc.height);

    // 层名 = 文件名去扩展名(与像素进入路径一致)
    std::string layerName = _("背景");
    const size_t npos = std::string::npos;
    auto slash = path.find_last_of("\\/");
    std::string fn = (slash != npos) ? path.substr(slash + 1) : path;
    auto dot = fn.find_last_of('.');
    if (dot != npos) fn = fn.substr(0, dot);
    if (!fn.empty()) layerName = fn;

    // (#3041) 层序: image(文档序先于首曲线)置底 → 曲线层+clip-mask链 → image(其余)
    // → 文本层(全在曲线前=置底, 否则置顶; 混合记近似 svg-todo §5)
    bool curveBelowText = true;
    if (doc.firstShapeIdx >= 0)
        for (const auto& t : doc.textItems)
            if (t.docShapeIdx >= doc.firstShapeIdx) { curveBelowText = false; break; }
    for (const SvgImageItem& im : doc.imageItems) {          // 背景 image 像素层(先于首曲线)
        if (im.rgba.empty()) continue;
        if (doc.firstShapeIdx >= 0 && im.docShapeIdx >= doc.firstShapeIdx) continue;
        auto il = std::make_unique<Layer>(layerName, im.pw, im.ph);
        if (il->pixels.size() >= im.rgba.size()) memcpy(il->pixels.data(), im.rgba.data(), im.rgba.size());
        il->offsetX = im.x; il->offsetY = im.y;              // 解码已按目标矩形重采样(scale=1 直摆)
        il->opacity = im.opacity;
        il->texDirty = true;
        ctx.layers.push_back(std::move(il));
    }
    if (!anchors.empty()) {   // (#3041) 纯 text/image 文档无曲线层
    auto l = std::make_unique<Layer>(layerName, doc.width, doc.height);
    l->isCurveLayer = true;
    l->isVectorLayer = true;                         // (#2820) GPU矢量渲染参与合成
    l->pixels.clear(); l->pixels.shrink_to_fit();    // 矢量层无像素语义(省内存)
    l->initEraseMask();
    l->curveAnchors = std::move(anchors);
    l->curveIsRect.assign(isRect.begin(), isRect.end());
    l->curveInverted.assign(inverted.begin(), inverted.end());
    l->curveOpen = std::move(open);
    l->curveStyles = std::move(styles);

    ctx.layers.push_back(std::move(l));

    // (#3041 ④) clipPath → fcc curve-mask 链: 引用元素坐标链实例化后的蒙版曲线层,
    // 紧随被裁曲线层(栈序在上)。fcc 蒙版=编辑范围语义(渲染不裁剪显示=降级, svg-todo
    // §5); 未编辑往返由曲线 srcXml(clip-path 属性原文)+文档级 sourceXml 保真。
    for (const SvgClipRef& cr : doc.clipRefs) {
        if (cr.curves.empty()) continue;
        auto ml = std::make_unique<Layer>(_("裁剪") + std::string(":") + cr.clipId,
                                          doc.width, doc.height);
        ml->isCurveLayer = true;
        ml->isMaskLayer = true;                              // curve-mask 链标记(fcc_type="mask")
        ml->pixels.clear(); ml->pixels.shrink_to_fit();
        ml->initEraseMask();
        for (const SvgVecCurve& c : cr.curves) {
            std::vector<Layer::CurvePt> pts;
            pts.reserve(c.pts.size());
            for (const SvgVecPt& p : c.pts)
                pts.push_back({(float)(p.x / iw), (float)(p.y / ih), 1.f});
            if (pts.size() < 3) continue;                    // 有效性(闭合蒙版曲线)
            ml->curveAnchors.push_back(std::move(pts));
            ml->curveIsRect.push_back(0);
            ml->curveInverted.push_back(0);
            ml->curveOpen.push_back(0);
            Layer::VectorStyle st{};
            st.gradFill = true;                              // 蒙版覆盖范围=白填充
            st.gc1[0] = st.gc1[1] = st.gc1[2] = st.gc1[3] = 255;
            memcpy(st.gc2, st.gc1, 4);
            ml->curveStyles.push_back(st);
        }
        if (!ml->curveAnchors.empty()) ctx.layers.push_back(std::move(ml));
    }
    }   // 曲线层/蒙版链 endif

    for (const SvgImageItem& im : doc.imageItems) {          // 顶层 image 像素层(其余文档序)
        if (im.rgba.empty()) continue;
        if (doc.firstShapeIdx >= 0 && im.docShapeIdx < doc.firstShapeIdx) continue;
        if (doc.firstShapeIdx < 0) continue;                 // 无曲线: 全部已在背景批入栈
        auto il = std::make_unique<Layer>(layerName, im.pw, im.ph);
        if (il->pixels.size() >= im.rgba.size()) memcpy(il->pixels.data(), im.rgba.data(), im.rgba.size());
        il->offsetX = im.x; il->offsetY = im.y;
        il->opacity = im.opacity;
        il->texDirty = true;
        ctx.layers.push_back(std::move(il));
    }

    if (!doc.textItems.empty()) {                            // (#3041 ①) 文本层(复用 fcc_textboxes)
        auto tl = std::make_unique<Layer>(_("文本"), ctx.canvasW, ctx.canvasH);
        tl->isTextLayer = true;
        for (const SvgTextItem& t : doc.textItems) {
            fccedit::TextItem ti;
            ti.x = t.x / iw;                                 // 锚点归一(text-anchor 语义位)
            ti.y = (t.y - 0.8f * t.fontSizePx) / ih;         // 框顶=基线−0.8em(textItemBaselinePx 新建项口径)
            ti.w = 0.f; ti.h = 1.25f * t.fontSizePx / ih;
            ti.text = t.text;
            ti.fontFamily = t.fontFamily;
            ti.fontSizePx = t.fontSizePx;
            ti.italic = t.italic;
            ti.bold = t.weight >= 600 ? 1 : 0;
            ti.weight = t.weight;
            ti.letterSpacingPx = t.letterSpacingPx;
            ti.textAlign = t.textAlign;                      // text-anchor↔textAlign(start/middle/end)
            ti.wrapMode = 1;                                 // SVG 绝对定位=不换行(溢出延伸)
            memcpy(ti.color, t.color, 4);
            tl->textItems.push_back(std::move(ti));
        }
        fccedit::bakeTextItems(tl->textItems, tl->pixels.data(), ctx.canvasW, ctx.canvasH, nullptr);
        tl->texDirty = true;
        if (curveBelowText) ctx.layers.insert(ctx.layers.begin(), std::move(tl));   // 全部先于曲线→底
        else ctx.layers.push_back(std::move(tl));                                   // 混合/后置→顶(近似)
    }

    ctx.activeLayerIdx = 0;
    ctx.baseFullPending = false;   // 矢量文档无像素底图可补齐
    ctx.compositeDirty = true;
    notifyLayersChanged();         // 层=权威: overlay锚点可编辑 + 蒙版重建
    // (#3037 #15372) 记录源文档原文+栈签名快照: 未编辑保存 SVG=逐字节对等输出
    ctx.svgSourceRaw = doc.sourceXml;
    ctx.svgSourceSig = svgStackSignature(ctx);
    // (#3042 S3) 动画轨道表装载: targetCurves doc.curves序 → 编辑曲线层序
    // 重映射(skip/无效曲线丢弃); 签名快照=编辑检测基准(导出重生成判定)。
    // 轨道 targetCurves 全空(无编辑层目标)仍保留(导出往返/编辑可重选目标)。
    ctx.svgAnims.clear();
    for (const auto& a : doc.anims) {
        svganim::Track tr = a;                     // 保留 rawXml/keys/timing 全字段
        tr.targetCurves.clear();
        for (int ci : a.targetCurves) {
            int ec = (ci >= 0 && ci < (int)edCurveIdx.size()) ? edCurveIdx[ci] : -1;
            if (ec >= 0) tr.targetCurves.push_back(ec);
        }
        // (#3158) 几何子路径映射与 targetCurves 平行同步重映射(drop 同步 drop)
        tr.geoSubOf.clear();
        for (size_t k = 0; k < a.targetCurves.size() && k < a.geoSubOf.size(); k++) {
            int ci = a.targetCurves[k];
            int ec = (ci >= 0 && ci < (int)edCurveIdx.size()) ? edCurveIdx[ci] : -1;
            if (ec >= 0) tr.geoSubOf.push_back(a.geoSubOf[k]);
        }
        ctx.svgAnims.push_back(std::move(tr));
    }
    ctx.svgAnimsSig = svganim::tracksSignature(ctx.svgAnims);
    ctx.svgAnimTime = 0;
    ctx.svgAnimPlaying = false;
    ctx.svgAnimSel = -1;
    dbgPrint("[editor] SVG矢量进入编辑: %dx%d curves=%zu text=%zu img=%zu clip=%zu anims=%zu (%s)\n",
             doc.width, doc.height, doc.curves.size(), doc.textItems.size(),
             doc.imageItems.size(), doc.clipRefs.size(), ctx.svgAnims.size(), path.c_str());
    // (#3054 S3) SMIL/CSS 动画轨道 → 帧图层物化转换(轨道装载完成后): 至少一轨
    // 道有有效 keys 且 ≥2 采样时刻才转换; 失败保持 legacy 轨道模式(动态求值)
    if (!svgAnimToFrameLayers(ctx))
        LOGD("[svganim] 编辑帧化未触发(保持legacy轨道求值): 轨道=%zu\n",
                 ctx.svgAnims.size());
    return true;
}


bool ensureEditorInitialized() {
    auto& ctx = g_ctx;
    if (ctx.pendingImagePath.empty()) return true;
    std::string path = ctx.pendingImagePath;
    // (#2678F) pendingImagePath 保持到初始化真正完成(全量解码在飞期逐帧重试),
    // 各成功分支以 finishInit() 清空; 旧版入口即清空=异步化后下帧直接漏加载。
    auto finishInit = [&ctx] { ctx.pendingImagePath.clear(); };
    // (#2778) 普通图(jpg/png)标准元数据(EXIF/XMP/COM/tEXt)读取 → 工具面板
    // "元数据"类别; fcp/ora有自己的manifest条目语义, supportsFileMeta排除。
    // 纯头部段解析(≤64MB文件上限, 主线程一次, 毫秒级)
    auto loadFileMetaIntoEditor = [&ctx](const std::string& p) {
        if (!file_meta::supportsFileMeta(p)) return;
        if (file_meta::readFileMeta(p, ctx.metadataItems, ctx.sourceExif))
            ctx.fileMetaLoaded = true;
    };
    // 新文件加载前清除上一文件的元数据条目(各加载路径按需重新导入)
    ctx.metadataItems.clear();
    ctx.metadataDirty = false;
    ctx.sourceExif.clear();      // (#2778) 标准文件元数据状态一并复位
    ctx.fileMetaLoaded = false;
    // 重置上一文件的 FCP 只读保护状态（各加载路径按需重新判定）
    ctx.fcpFileVersion = 0;
    ctx.fcpReadOnly = false;
    ctx.readOnlyMode = false;   // (#3038) 密码只读模式随文件重新判定

    // (#3044) 0字节图片文件(右键"新建..."创建的占位文件): 无像素可解码 →
    // 新建空白文档: 1920x1080 画布 + 单个纯白像素图层(置于各格式分支之前,
    // 任何扩展名的0字节文件都走此路径)
    {
        std::error_code szEc;
        if (fs::file_size(utf8ToPath(path), szEc) == 0 && !szEc) {
            constexpr int kW = 1920, kH = 1080;
            // 文档态复位(与.fcc载入分支同口径: 崩溃恢复残档不串页/不串ZIP)
            ctx.pdfEditPage = -1;
            ctx.pdfSourcePages = 0;
            ctx.pdfEditSource.clear();
            ctx.projZip.reset();
            cleanupPageThumbs(ctx);
            cleanupFrameThumbs(ctx);   // (#2974) 帧缩略图随文档切换清理
            cancelPageBgRequest(ctx);   // (#2944) 新文档: 取消在飞请求+清失败备忘
            cancelPageFragRequest(ctx); // (#2960) 新文档: 增量页图层提取管线复位
            cancelStratumRequests();    // (#15112) 新文档: stratum 管线复位
            ctx.pageBgRmApplied.clear();   // (#2952 R4) 新文档: 会话删除集态复位
            ctx.pageBgRmFailedSig.clear();
            ctx.pendingDisplayPage = -1;      // (#15065) 待切页复位
            ctx.pendingSelectPages.clear();   // (#2960/#15078) 待补选页复位
            ctx.pendingSelectExclusive = false;
            ctx.clearLayersForDocument();   // (#2745) 换文档: 多选状态一并重置
            ctx.sourceImagePath = path;
            ctx.initCanvas(kW, kH);
            ctx.animMode = false;   // 新文档非动画(防崩溃恢复残档串态)
            ctx.animFps = 12.0;
            ctx.animGlobalInterp = 0;
            // (#3044) 信息栏分辨率=画布尺寸: 0字节文件无解码, viewer 的
            // currentNatural 保持上一张图(如 embedded 出厂图4K)会误显旧值
            g_viewer.currentNaturalW = kW;
            g_viewer.currentNaturalH = kH;
            auto l = std::make_unique<Layer>(ctx.ensureUniqueName(_("背景"), -1),
                                             kW, kH);
            std::fill(l->pixels.begin(), l->pixels.end(), 0xFF);  // 纯白 RGBA
            l->texDirty = true;
            ctx.layers.push_back(std::move(l));
            ctx.activeLayerIdx = 0;
            ctx.compositeDirty = true;
            notifyLayersChanged();
            ctx.previewMode = false;   // 新文档重置预览模式
            clearHistory();
            pushHistorySnapshot();
            ctx.backupDirty = false;
            dbgPrint("[editor] 空白文档: %s 1920x1080 纯白图层\n", path.c_str());
            finishInit();
            return true;
        }
    }

    // 检测.ora格式: 从ZIP中解析stack.xml + 各层PNG
    {
        std::string ext = path;
        auto dot = ext.find_last_of('.');
        if (dot != std::string::npos) {
            ext = ext.substr(dot);
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        }
        if (ext == ".ora" || ext == ".fcc") {
            auto fdata = readFileBytes(path);
            if (!fdata.empty()) {
                auto entries = zipReadEntries(fdata.data(), fdata.size());
                // 读取stack.xml获取画布尺寸和图层信息
                int sIdx = zipFindFile(entries, "stack.xml");
                std::string stackXml;
                if (sIdx >= 0) {
                    // (#3038) FCE加密stack.xml经会话解密; 主槽无密钥 → 弹密码框并
                    // 本帧失败返回(pendingImagePath保留, ensureEditorInitialized逐帧
                    // 重试 → 解锁成功后自动完成载入)。
                    auto xmlRaw = zipExtractFile(fdata.data(), fdata.size(), entries[sIdx]);
                    std::vector<uint8_t> xmlPlain;
                    if (!fcp::crypto::plainEntryBytes(path, xmlRaw.data(), xmlRaw.size(), xmlPlain)) {
                        fcpui::openPwdDialog(path, _("打开加密的fcc工程"), 0, fcpui::PwdMode::Unlock);
                        return false;
                    }
                    stackXml.assign(xmlPlain.begin(), xmlPlain.end());
                }
                // 解析画布尺寸
                int canvasW = 0, canvasH = 0;
                {
                    auto pos = stackXml.find("w=\"");
                    if (pos != std::string::npos) canvasW = std::atoi(stackXml.c_str() + pos + 3);
                    pos = stackXml.find("h=\"");
                    if (pos != std::string::npos) canvasH = std::atoi(stackXml.c_str() + pos + 3);
                }
                if (canvasW > 0 && canvasH > 0) {
                    // (#2955) 页归属工程识别提前(层解析前): 惰性载入需要先知道入口页
                    // (当前显示页) — 非入口页层不解压像素(数据留工程 ZIP, lazySrc 记
                    // 条目名)。原识别段(层载入后)的重复部分删除, 后处理保留。
                    ctx.pdfEditPage = -1;
                    ctx.pdfSourcePages = 0;
                    ctx.pdfEditSource.clear();
                    ctx.projZip.reset();
                    cleanupPageThumbs(ctx);
                    cleanupFrameThumbs(ctx);   // (#2974) 帧缩略图随文档切换清理
                    cancelPageBgRequest(ctx);   // (#2944) 新文档: 取消在飞请求+清失败备忘
                    cancelPageFragRequest(ctx); // (#2960) 新文档: 增量页图层提取管线复位
                    cancelStratumRequests();    // (#15112) 新文档: stratum 管线复位
                    ctx.pageBgRmApplied.clear();   // (#2952 R4) 新文档: 会话删除集态复位
                    ctx.pageBgRmFailedSig.clear();
                    ctx.pendingDisplayPage = -1;      // (#15065) 待切页复位
                    ctx.pendingSelectPages.clear();   // (#2960/#15078) 待补选页复位
                    ctx.pendingSelectExclusive = false;
                    {
                        std::string meta = fcp::loadFcpMetadata(path);   // 轻量: 只解ZIP条目
                        if (meta.find("\"fcc_edit_source\"") != std::string::npos) {
                            int ep = 0, np = 0;
                            auto kp = meta.find("\"pdf_page\"");
                            if (kp != std::string::npos) {
                                auto kc = meta.find(':', kp + 10);
                                if (kc != std::string::npos) ep = std::atoi(meta.c_str() + kc + 1);
                            }
                            auto pp = meta.find("\"pdf_pages\"");
                            if (pp != std::string::npos) {
                                auto lb = meta.find('[', pp), rb = lb == std::string::npos ? lb : meta.find(']', lb);
                                if (lb != std::string::npos && rb != std::string::npos)
                                    for (size_t i = lb; i < rb; i++) if (meta[i] == '{') np++;
                            }
                            ctx.pdfEditPage = ep >= 0 ? ep : 0;
                            // (#3002风主令) 从看图逐页条目进入: 入口页=所看页(覆盖存档
                            // pdf_page — 惰性背景提取/独显页/新建归宿统一跟随入口页)
                            if (ctx.viewerEntryPage >= 0) ctx.pdfEditPage = ctx.viewerEntryPage;
                            ctx.pdfSourcePages = std::max(np, ctx.pdfEditPage + 1);
                            {
                                auto es = meta.find("\"fcc_edit_source\"");
                                auto c1 = meta.find(':', es + 17);
                                if (c1 != std::string::npos) {
                                    auto q1 = meta.find('"', c1);
                                    auto q2 = q1 == std::string::npos ? q1 : meta.find('"', q1 + 1);
                                    if (q1 != std::string::npos && q2 != std::string::npos)
                                        ctx.pdfEditSource = meta.substr(q1 + 1, q2 - q1 - 1);
                                }
                            }
                            editorDecodeInsertAnchors(meta, ctx.insertedAnchors);   // (#14960) 锚点链还原
                            // (#2955) 工程字节缓存: 惰性层按需解压(lazyLoadPagePixels)
                            // 与保存透传(fillFcpLayerInfo)的数据源
                            ctx.projZip = std::make_shared<const std::vector<uint8_t>>(fdata);
                        }
                    }
                    ctx.clearLayersForDocument();   // (#2745) 换文档: 多选状态一并重置
                    ctx.sourceImagePath = path;
                    ctx.initCanvas(canvasW, canvasH);
                    // fcp动画模式全局属性 (<image fcc_anim/fcc_fps/fcc_interp>)
                    ctx.animMode = false;
                    ctx.animFps = 12.0;
                    ctx.animGlobalInterp = 0;
                    // FCP 格式版本判定（仅 .fcc；.ora 无 fcc_version 语义）。
                    // 缺失=1 历史文件；高于本版 → 只读打开（写功能禁用+Toast）
                    if (ext == ".fcc") {
                        ctx.fcpFileVersion = compat::stackXmlFccVersion(stackXml);
                        if (compat::fcpReadOnly(ctx.fcpFileVersion)) {
                            ctx.fcpReadOnly = true;
                            dbgPrint("[editor] fcc 只读打开: %s fcc_version=%d > 本版 %d\n",
                                     path.c_str(), ctx.fcpFileVersion,
                                     compat::kFcpFormatVersion);
                            g_viewer.showToast(_("editor.fcp_newer_readonly"));
                        }
                        // (#3038) 只读模式标志(security.bin bit0, 明文头免密码读取):
                        // true=禁止一切修改与保存; 取消需主密码验证(平移标签页)。
                        {
                            fcp::crypto::DocSecurity sec;
                            if (fcp::crypto::loadDocSecurity(path, &sec) && sec.readOnly) {
                                ctx.readOnlyMode = true;
                                g_viewer.showToast(_("此文件处于只读模式（修改需先取消只读）"));
                            }
                        }
                    }
                    {
                        auto imgPos0 = stackXml.find("<image");
                        if (imgPos0 != std::string::npos) {
                            // (#2957) 画布旋转/翻转标记取512字节头(完整覆盖
                            // w/h/fcc_version/orient/fcc_anim属性串)
                            std::string imgHead = stackXml.substr(imgPos0, 512);
                            if (imgHead.find("fcc_anim=\"1\"") != std::string::npos) {
                                ctx.animMode = true;
                                auto fpsPos = imgHead.find("fcc_fps=\"");
                                if (fpsPos != std::string::npos) {
                                    double f = std::atof(imgHead.c_str() + fpsPos + 9);
                                    if (f > 0) ctx.animFps = f;
                                }
                                auto interpPos0 = imgHead.find("fcc_interp=\"");
                                if (interpPos0 != std::string::npos)
                                    ctx.animGlobalInterp = std::atoi(imgHead.c_str() + interpPos0 + 12);
                            }
                            // 画布旋转/翻转(缺失=默认0/无翻转; .ora无此属性零影响)
                            if (ext == ".fcc") {
                                auto rotPos = imgHead.find("fcc_canvas_rot=\"");
                                if (rotPos != std::string::npos)
                                    ctx.canvasRot = std::atoi(imgHead.c_str() + rotPos + 16);
                                ctx.canvasRot = ((ctx.canvasRot % 360) + 360) % 360;
                                ctx.canvasFlipH = imgHead.find("fcc_canvas_flip_h=\"1\"") != std::string::npos;
                                ctx.canvasFlipV = imgHead.find("fcc_canvas_flip_v=\"1\"") != std::string::npos;
                                // (#2957 #15082) 进入即带标记: fit重算(显示区域
                                // 完整 — viewer fit按未旋转口径, 互换后溢出修正)
                                editorRefitAfterOrient();
                            }
                        }
                    }
                    bool hasCroppedLayer = false; // 检测Krita等第三方格式(图层尺寸<画布)
                    // 动画帧序(fcc_anim_idx)→图层指针映射(帧级元数据分发用)
                    std::vector<Layer*> animIdxLayer;
                    // 按XML中的layer顺序加载各层
                    size_t searchPos = 0;
                    std::set<uint32_t> restoredIds;   // (#2749) 持久化histId去重(冲突则重新分配)
                    while (true) {
                        auto layerPos = stackXml.find("<layer", searchPos);
                        if (layerPos == std::string::npos) break;
                        auto layerEnd = stackXml.find("/>", layerPos);
                        if (layerEnd == std::string::npos) break;
                        std::string layerTag = stackXml.substr(layerPos, layerEnd - layerPos + 2);
                        searchPos = layerEnd + 2;
                        // 提取src
                        std::string src;
                        auto srcPos = layerTag.find("src=\"");
                        if (srcPos != std::string::npos) {
                            auto srcEnd = layerTag.find('"', srcPos + 5);
                            src = layerTag.substr(srcPos + 5, srcEnd - srcPos - 5);
                        }
                        // 提取name
                        std::string lname = _("图层");
                        auto namePos = layerTag.find("name=\"");
                        if (namePos != std::string::npos) {
                            auto nameEnd = layerTag.find('"', namePos + 6);
                            lname = layerTag.substr(namePos + 6, nameEnd - namePos - 6);
                        }
                        // 提取opacity
                        float opacity = 1.f;
                        auto opPos = layerTag.find("opacity=\"");
                        if (opPos != std::string::npos) opacity = (float)std::atof(layerTag.c_str() + opPos + 9);
                        // 提取visibility
                        bool visible = true;
                        if (layerTag.find("visibility=\"hidden\"") != std::string::npos) visible = false;
                        // 提取x,y offset (边界限定: 防止 y=" 误匹配 opacity="..." 尾部)
                        int offX = 0, offY = 0;
                        {
                            auto xPos = layerTag.find(" x=\"");
                            if (xPos == std::string::npos) xPos = layerTag.find("<x=\"");
                            if (xPos != std::string::npos) offX = std::atoi(layerTag.c_str() + xPos + 4);
                            auto yPos = layerTag.find(" y=\"");
                            if (yPos == std::string::npos) yPos = layerTag.find("<y=\"");
                            if (yPos != std::string::npos) offY = std::atoi(layerTag.c_str() + yPos + 4);
                        }
                        // (#3046) 图层 offset 偏移(fcc_offX/fcc_offY; 共用codec边界安全,
                        // 双缺失=默认0/0) — 合成空间附加平移, 与摆放offX/offY独立
                        float layerFccOffX = 0.f, layerFccOffY = 0.f;
                        compat::parseFccOffAttrs(layerTag, layerFccOffX, layerFccOffY);
                        // 提取fcc_type (mask/curve/curve-text/text/normal)
                        bool isMaskLayer = false, isCurveLayer = false;
                        bool isTextMask = false, isTextLayerAttr = false;
                        if (layerTag.find("fcc_type=\"mask\"") != std::string::npos) isMaskLayer = true;
                        if (layerTag.find("fcc_type=\"curve\"") != std::string::npos) isCurveLayer = true;
                        if (layerTag.find("fcc_type=\"curve-text\"") != std::string::npos) { isCurveLayer = true; isTextMask = true; }
                        // (#2947文本图层) fcc_type="text" + fcc_textboxes 属性串
                        // (pdftxt/editor_text 同构编码; 构建处 parse+烘焙)
                        if (layerTag.find("fcc_type=\"text\"") != std::string::npos) isTextLayerAttr = true;
                        std::string layerTextboxesAttr;
                        if (isTextLayerAttr) {
                            auto tp = layerTag.find("fcc_textboxes=\"");
                            if (tp != std::string::npos) {
                                auto e = layerTag.find('"', tp + 15);
                                layerTextboxesAttr = layerTag.substr(tp + 15, e - tp - 15);
                            }
                        }
                        // 提取fcc_locked (锁定状态: 0/1, 缺省=0)
                        bool layerLocked = false;
                        bool hasLockAttr = layerTag.find("fcc_locked=") != std::string::npos;
                        if (hasLockAttr && layerTag.find("fcc_locked=\"1\"") != std::string::npos) layerLocked = true;
                        // (#3038) 提取 fcc_enc 图层加密密钥槽(缺省=0未加密)
                        int layerEncSlot = 0;
                        {
                            auto ep = layerTag.find("fcc_enc=\"");
                            if (ep != std::string::npos)
                                layerEncSlot = std::atoi(layerTag.c_str() + ep + 9);
                        }
                        // (#2944) 提取 fcc_page (页面归宿 0-based; 属性缺失=-1 未标注)
                        int layerPageAttr = -1;
                        {
                            auto pp = layerTag.find("fcc_page=\"");
                            if (pp != std::string::npos)
                                layerPageAttr = std::atoi(layerTag.c_str() + pp + 10);
                        }
                        // (#2944图像层) fcc_img 自有标记 + 摆放缩放/旋转
                        // (PDF 图像对象独立像素层: 原生尺寸, 不画布化)
                        bool layerIsPdfImage = layerTag.find("fcc_img=\"1\"") != std::string::npos;
                        bool layerImgEdited = layerTag.find("fcc_img_edit=\"1\"") != std::string::npos;
                        std::string layerImgHash, layerImgBbox, layerImgMat;
                        float layerScaleX = 1.f, layerScaleY = 1.f, layerRotation = 0.f;
                        {
                            auto hPos = layerTag.find("fcc_img_h=\"");
                            if (hPos != std::string::npos) {
                                auto e = layerTag.find('"', hPos + 11);
                                layerImgHash = layerTag.substr(hPos + 11, e - hPos - 11);
                            }
                            auto bPos = layerTag.find("fcc_img_bbox=\"");
                            if (bPos != std::string::npos) {
                                auto e = layerTag.find('"', bPos + 14);
                                layerImgBbox = layerTag.substr(bPos + 14, e - bPos - 14);
                            }
                            auto mPos = layerTag.find("fcc_img_m=\"");
                            if (mPos != std::string::npos) {
                                auto e = layerTag.find('"', mPos + 11);
                                layerImgMat = layerTag.substr(mPos + 11, e - mPos - 11);
                            }
                            auto sxPos = layerTag.find("fcc_scale_x=\"");
                            if (sxPos != std::string::npos)
                                layerScaleX = (float)std::atof(layerTag.c_str() + sxPos + 13);
                            auto syPos = layerTag.find("fcc_scale_y=\"");
                            if (syPos != std::string::npos)
                                layerScaleY = (float)std::atof(layerTag.c_str() + syPos + 13);
                            auto rPos = layerTag.find("fcc_rotation=\"");
                            if (rPos != std::string::npos)
                                layerRotation = (float)std::atof(layerTag.c_str() + rPos + 14);
                        }
                        // (#2952 D3/R4) 对象层锚点 fcc_objidx="csv"(顶层对象序;
                        // (#2968) 合并层=组内全部对象序csv; fcc_objsegs=curve分段表)
                        std::vector<int> layerObjIdx;
                        std::string layerObjSegs;
                        {
                            auto oPos = layerTag.find("fcc_objidx=\"");
                            if (oPos != std::string::npos) {
                                auto oEnd = layerTag.find('"', oPos + 12);
                                if (oEnd != std::string::npos) {
                                    const std::string csv =
                                        layerTag.substr(oPos + 12, oEnd - oPos - 12);
                                    size_t q = 0;
                                    while (q < csv.size()) {
                                        size_t comma = csv.find(',', q);
                                        layerObjIdx.push_back(std::atoi(csv.c_str() + q));
                                        if (comma == std::string::npos) break;
                                        q = comma + 1;
                                    }
                                }
                            }
                            // (#2968) fcc_objsegs="objIdx:曲线数|..."(仅数字/:/|, 原样透传)
                            auto sPos = layerTag.find("fcc_objsegs=\"");
                            if (sPos != std::string::npos) {
                                auto sEnd = layerTag.find('"', sPos + 13);
                                if (sEnd != std::string::npos)
                                    layerObjSegs =
                                        layerTag.substr(sPos + 13, sEnd - sPos - 13);
                            }
                        }
                        // 提取fcc_adjust (调色参数, 需求#2746: 图层数据持久化)
                        std::string layerAdjustStr;
                        {
                            auto adjPos = layerTag.find("fcc_adjust=\"");
                            if (adjPos != std::string::npos) {
                                auto adjStart = adjPos + 12;
                                auto adjEnd = layerTag.find('"', adjStart);
                                if (adjEnd != std::string::npos)
                                    layerAdjustStr = layerTag.substr(adjStart, adjEnd - adjStart);
                            }
                        }
                        // (#2749) 提取图层身份与调色范围链接: fcc_layer_id / fcc_adjust_mask / fcc_mask_invert
                        uint32_t layerId = 0;
                        std::string layerMaskStr;
                        bool layerMaskInvert = false;
                        {
                            auto idPos = layerTag.find("fcc_layer_id=\"");
                            if (idPos != std::string::npos)
                                layerId = (uint32_t)strtoul(layerTag.c_str() + idPos + 14, nullptr, 10);
                            auto mPos = layerTag.find("fcc_adjust_mask=\"");
                            if (mPos != std::string::npos) {
                                auto mStart = mPos + 17;
                                auto mEnd = layerTag.find('"', mStart);
                                if (mEnd != std::string::npos)
                                    layerMaskStr = layerTag.substr(mStart, mEnd - mStart);
                            }
                            layerMaskInvert = layerTag.find("fcc_mask_invert=\"1\"") != std::string::npos;
                        }
                        // (#3052) 图层继承目标: fcc_inherit(上游层histId; 0/缺失=不继承)
                        uint32_t layerInheritId = 0;
                        {
                            auto inhPos = layerTag.find("fcc_inherit=\"");
                            if (inhPos != std::string::npos)
                                layerInheritId = (uint32_t)strtoul(
                                    layerTag.c_str() + inhPos + 13, nullptr, 10);
                        }
                        // 动画帧图层属性 (fcp动画模式)
                        bool layerIsAnimFrame = layerTag.find("fcc_anim_frame=\"1\"") != std::string::npos;
                        int layerAnimIdx = 0;
                        double layerFrameDur = 0.1;
                        int layerFrameInterp = 0;
                        // (#3067 F5) SMIL参数集(与fcp_format.cpp读侧同口径)
                        float layerFrameSpline[4] = { 0.f, 0.f, 1.f, 1.f };
                        int layerFrameRepeat = -1;
                        int layerFrameAdditive = 0;
                        if (layerIsAnimFrame) {
                            auto idxPos = layerTag.find("fcc_anim_idx=\"");
                            if (idxPos != std::string::npos)
                                layerAnimIdx = std::atoi(layerTag.c_str() + idxPos + 14);
                            auto durPos = layerTag.find("fcc_frame_dur=\"");
                            if (durPos != std::string::npos)
                                layerFrameDur = std::atoi(layerTag.c_str() + durPos + 15) / 1000.0;
                            if (layerFrameDur <= 0) layerFrameDur = 0.1;
                            auto interpPos = layerTag.find("fcc_frame_interp=\"");
                            if (interpPos != std::string::npos)
                                // (#3063 F2) 属性串长18(含引号), 旧偏移+19越过首字符
                                // → interp≥1 被读成0(帧级插值加载从未生效)
                                layerFrameInterp = std::atoi(layerTag.c_str() + interpPos + 18);
                            // 样条keySplines(空格/逗号容错, parseNums)
                            auto splPos = layerTag.find("fcc_frame_spline=\"");
                            if (splPos != std::string::npos) {
                                auto splEnd = layerTag.find('"', splPos + 18);
                                if (splEnd != std::string::npos) {
                                    std::string sv = layerTag.substr(splPos + 18,
                                                                     splEnd - splPos - 18);
                                    std::vector<float> ns;
                                    if (svganim::parseNums(sv, ns) && ns.size() == 4)
                                        memcpy(layerFrameSpline, ns.data(),
                                               sizeof layerFrameSpline);
                                }
                            }
                            auto repPos = layerTag.find("fcc_frame_repeat=\"");
                            if (repPos != std::string::npos)
                                layerFrameRepeat = std::atoi(layerTag.c_str() + repPos + 18);
                            if (layerFrameRepeat == 0) layerFrameRepeat = -1;   // 0非法→无限
                            auto addPos = layerTag.find("fcc_frame_additive=\"");
                            if (addPos != std::string::npos)
                                layerFrameAdditive =
                                    std::atoi(layerTag.c_str() + addPos + 20) ? 1 : 0;
                        } else {
                            // (#15159-3风主令) 动画标记关闭层: 帧归宿还原(帧图层分组
                            // 保留, 播放不渲染); 无属性=-1(公共背景层)
                            auto idxPos = layerTag.find("fcc_anim_idx=\"");
                            layerAnimIdx = idxPos != std::string::npos
                                               ? std::atoi(layerTag.c_str() + idxPos + 14)
                                               : -1;
                        }
                        // 从ZIP提取图像并解码（PNG→stb, WebP→libwebp, AVIF→libavif: FCC图层数据）
                        if (!src.empty()) {
                            // 动画帧: src指向共享序列(data/anim.avif), 惰性解码一次按idx取帧
                            // 缓存判别: 同一fdata缓冲=同一次加载(仿fcp_format.cpp tl_zipData)
                            static thread_local std::vector<avifc::AnimFrame> tl_editorAnimFrames;
                            static thread_local std::string tl_editorAnimSrc;
                            static thread_local const uint8_t* tl_editorAnimZip = nullptr;
                            static thread_local bool tl_editorAnimSeqLocked = false;  // (#3038) 序列条目FCE未解锁
                            if (layerIsAnimFrame) {
                                if (tl_editorAnimSrc != src || tl_editorAnimZip != fdata.data()) {
                                    int ai = zipFindFile(entries, src);
                                    tl_editorAnimFrames.clear();
                                    tl_editorAnimSrc.clear();
                                    tl_editorAnimZip = nullptr;
                                    tl_editorAnimSeqLocked = false;
                                    if (ai >= 0) {
                                        // (#3038) 序列条目解密: FCE且槽未解锁 → 置锁定标志
                                        // (整条序列引用层按锁定占位, 保存透传密文条目一次)
                                        auto abRaw = zipExtractFile(fdata.data(), fdata.size(), entries[ai]);
                                        std::vector<uint8_t> ab;
                                        std::vector<uint8_t> abPlain;
                                        if (fcp::crypto::plainEntryBytes(path, abRaw.data(), abRaw.size(), abPlain))
                                            ab = std::move(abPlain);
                                        else
                                            tl_editorAnimSeqLocked = true;
                                        std::string aerr;
                                        if (!ab.empty()) {
                                            // 序列解码缓存: 编辑/看图切换秒开(同一条目只软解一次)
                                            // anim.webp 序列(WebPAnimDecoder);
                                            // anim.avif(旧/回退)仍走avif管线
                                            bool seqDecoded = false;
                                            if (!avifc::seqDecodeCached(ab.data(), ab.size(),
                                                                        tl_editorAnimFrames)) {
                                                if (src == fcp::kAnimSeqEntry) {
                                                    std::vector<fcp::WebpAnimFrameLocal> wf;
                                                    if (fcp::decodeWebpAnimSequenceLocal(
                                                            ab.data(), ab.size(), wf, 0)) {
                                                        tl_editorAnimFrames.resize(wf.size());
                                                        for (size_t wi = 0; wi < wf.size(); wi++) {
                                                            tl_editorAnimFrames[wi].rgba = std::move(wf[wi].rgba);
                                                            tl_editorAnimFrames[wi].w = wf[wi].w;
                                                            tl_editorAnimFrames[wi].h = wf[wi].h;
                                                            tl_editorAnimFrames[wi].durationSec = wf[wi].durationSec;
                                                        }
                                                        seqDecoded = !tl_editorAnimFrames.empty();
                                                    }
                                                }
                                                if (!seqDecoded &&
                                                    avifc::decodeAnimFrames(ab.data(), ab.size(),
                                                                            tl_editorAnimFrames, &aerr)) {
                                                    avifc::seqCachePut(ab.data(), ab.size(),
                                                                       tl_editorAnimFrames);
                                                    seqDecoded = true;
                                                }
                                                if (!seqDecoded && aerr.empty())
                                                    aerr = "webp/avif序列解码均失败";
                                                if (!seqDecoded) {
                                                    dbgPrint("[editor] 动画序列解码失败: %s (%s)\n",
                                                             src.c_str(), aerr.c_str());
                                                }
                                            }
                                            if (!tl_editorAnimFrames.empty()) {
                                                tl_editorAnimSrc = src;
                                                tl_editorAnimZip = fdata.data();
                                            }
                                        }
                                    }
                                }
                                // (#3038) 序列条目加密未解锁 → 锁定占位层(🔒无像素,
                                // lazySrc=序列条目名→保存透传密文一次; 图层标签页输入
                                // 密码解锁后就地补像素)。帧组属性保留(分组显示/页归属)。
                                if (tl_editorAnimSeqLocked) {
                                    auto l = std::make_unique<Layer>(ctx.ensureUniqueName(lname, -1), canvasW, canvasH);
                                    l->cryptoLocked = true;
                                    l->encSlot = layerEncSlot;
                                    l->lazySrc = src;
                                    l->isAnimationFrame = true;
                                    l->frame = layerAnimIdx;
                                    l->frameDelay = (float)layerFrameDur;
                                    l->frameInterp = layerFrameInterp;
                                    memcpy(l->frameSpline, layerFrameSpline, sizeof l->frameSpline);   // (#3067 F5)
                                    l->frameRepeat = layerFrameRepeat;
                                    l->frameAdditive = layerFrameAdditive;
                                    l->opacity = opacity;
                                    l->visible = visible;
                                    l->locked = layerLocked;
                                    l->page = layerPageAttr;   // (#2944) 页面归宿还原
                                    ctx.layers.push_back(std::move(l));
                                    continue;
                                }
                                if (!tl_editorAnimFrames.empty() &&
                                    layerAnimIdx >= 0 &&
                                    layerAnimIdx < (int)tl_editorAnimFrames.size()) {
                                    auto& af = tl_editorAnimFrames[layerAnimIdx];
                                    auto l = std::make_unique<Layer>(ctx.ensureUniqueName(lname, -1), canvasW, canvasH);
                                    // 帧像素铺到画布(左上角对齐, 与动画展开加载一致)
                                    int cw = canvasW, ch = canvasH;
                                    int copyW = std::min(af.w, cw), copyH = std::min(af.h, ch);
                                    for (int y = 0; y < copyH; y++) {
                                        memcpy(l->pixels.data() + (size_t)y * cw * 4,
                                               af.rgba.data() + (size_t)y * af.w * 4,
                                               (size_t)copyW * 4);
                                    }
                                    l->isAnimationFrame = true;
                                    l->frame = layerAnimIdx;   // (#2974) 帧归宿=帧图层组
                                    l->frameDelay = (float)layerFrameDur;
                                    l->frameInterp = layerFrameInterp;
                                    memcpy(l->frameSpline, layerFrameSpline, sizeof l->frameSpline);   // (#3067 F5)
                                    l->frameRepeat = layerFrameRepeat;
                                    l->frameAdditive = layerFrameAdditive;
                                    l->opacity = opacity;
                                    l->visible = visible;
                                    l->locked = layerLocked;
                                    l->page = layerPageAttr;   // (#2944) 页面归宿还原
                                    // (#3052 S5) 矢量动画帧层: 曲线身份/数据还原(webp像素=
                                    // 栅格缓存, 锚点/样式从fcc_curves还原, 同惰性层分支)
                                    if (isCurveLayer) {
                                        l->isCurveLayer = true;
                                        l->isTextMask = isTextMask;
                                        editorRestoreLayerCurveAnchors(l.get(), layerTag);
                                    }
                                    decodeAdjustAttr(layerAdjustStr, l->adjust);
                                    decodeMaskLinksAttr(layerMaskStr, l->adjust);   // (#2749) 范围链接还原
                                    if (layerId && !restoredIds.count(layerId)) {
                                        l->histId = layerId;   // (#2749) 恢复持久化身份(链接锚点)
                                        restoredIds.insert(layerId);
                                        bumpLayerHistIdBase(layerId);
                                    } else restoredIds.insert(l->histId);                                    l->texDirty = true;
                                    l->inheritId = layerInheritId;   // (#3052) 继承还原(快照对0=首sync初始化不拷贝)
                                    // 记录帧序→图层(帧级元数据分发用)
                                    while ((int)animIdxLayer.size() <= layerAnimIdx) animIdxLayer.push_back(nullptr);
                                    animIdxLayer[layerAnimIdx] = l.get();
                                    ctx.layers.push_back(std::move(l));
                                    searchPos = layerEnd + 2;
                                    continue;
                                }
                                // 序列不可用: 回退单独编码路径(同src文件)
                            }
                            // (#2955) 惰性层: 页归属工程的非入口页层不解压像素 —
                            // 数据留工程 ZIP(ctx.projZip), lazySrc 记条目名; 展开页面
                            // (lazyLoadPagePixels)按需解压, 保存透传原始字节(fillFcpLayerInfo)。
                            // 动画帧层不惰性(共享序列展开); 文本层数据源=textboxes
                            // (pixels=烘焙缓存, 已有惰性bake机制), 均不需要 lazySrc。
                            {
                                const int layerHomePage =
                                    layerPageAttr >= 0 ? layerPageAttr : ctx.pdfEditPage;
                                const bool lazyLayer = ctx.pageMode() && !layerIsAnimFrame &&
                                                       !isTextLayerAttr &&
                                                       layerHomePage != ctx.pdfEditPage;
                                if (lazyLayer) {
                                    auto l = std::make_unique<Layer>(
                                        ctx.ensureUniqueName(lname, -1), canvasW, canvasH);
                                    if (isCurveLayer) {
                                        l->isCurveLayer = true;
                                        l->isTextMask = isTextMask;
                                        // eraseMask 留空: maskVecSig 对账(锚点在)按需重建
                                    } else {
                                        l->isMaskLayer = isMaskLayer;
                                    }
                                    if (isCurveLayer)
                                        editorRestoreLayerCurveAnchors(l.get(), layerTag);
                                    l->opacity = opacity;
                                    l->visible = visible;
                                    l->locked = layerLocked;
                                    l->page = layerPageAttr;   // (#2944) 页面归宿还原
                                    decodeAdjustAttr(layerAdjustStr, l->adjust);
                                    decodeMaskLinksAttr(layerMaskStr, l->adjust);  // (#2749) 范围链接还原
                                    if (layerMaskInvert) l->inverted = true;       // (#2749) 反相还原
                                    if (layerId && !restoredIds.count(layerId)) {
                                        l->histId = layerId;   // (#2749) 恢复持久化身份(链接锚点)
                                        restoredIds.insert(layerId);
                                        bumpLayerHistIdBase(layerId);
                                    } else restoredIds.insert(l->histId);
                                    l->inheritId = layerInheritId;   // (#3052) 继承还原(快照对0=首sync初始化不拷贝)
                                    // 惰性占位尺寸=画布(层规范); pdfImage 层真实尺寸
                                    // 在 lazyLoadPagePixels 解压时修正
                                    editorApplyLayerPlacement(l.get(), layerIsPdfImage, offX, offY,
                                                              layerFccOffX, layerFccOffY,   // (#3046)
                                                              layerScaleX, layerScaleY, layerRotation,
                                                              layerImgHash, layerImgBbox, layerImgMat,
                                                              layerImgEdited, canvasW, canvasH,
                                                              canvasW, canvasH);
                                    if (!layerObjIdx.empty())
                                        l->pdfObjIdx = std::move(layerObjIdx);
                                    l->pdfObjSegs = layerObjSegs;   // (#2968) 合并段表透传
                                    l->lazySrc = src;    // 惰性数据源(工程ZIP条目名)
                                    l->texDirty = false; // 无像素不上传
                                    std::vector<uint8_t>().swap(l->pixels);  // 惰性零像素驻留(解压时重建)
                                    ctx.layers.push_back(std::move(l));
                                    searchPos = layerEnd + 2;
                                    continue;
                                }
                            }
                            int fi = zipFindFile(entries, src);
                            if (fi >= 0) {
                                auto pngRaw = zipExtractFile(fdata.data(), fdata.size(), entries[fi]);
                                // (#3038) FCE加密条目经会话解密; 槽未解锁 → 锁定层占位
                                // (🔒无像素, lazySrc=密文条目名→保存透传不丢数据;
                                // 图层标签页输入密码解锁后就地补像素)
                                std::vector<uint8_t> pngPlain;
                                if (!fcp::crypto::plainEntryBytes(path, pngRaw.data(), pngRaw.size(), pngPlain)) {
                                    auto l = std::make_unique<Layer>(ctx.ensureUniqueName(lname, -1), canvasW, canvasH);
                                    l->cryptoLocked = true;
                                    l->encSlot = layerEncSlot;
                                    l->lazySrc = src;
                                    l->visible = visible;
                                    l->opacity = opacity;
                                    l->locked = layerLocked;
                                    if (layerPageAttr >= 0) l->page = layerPageAttr;
                                    l->offsetX = (float)offX; l->offsetY = (float)offY;
                                    l->fccOffX = layerFccOffX; l->fccOffY = layerFccOffY;   // (#3046) 锁定占位层保留offset(解锁后不丢)
                                    ctx.layers.push_back(std::move(l));
                                    continue;
                                }
                                auto& pngData = pngPlain;
                                if (!pngData.empty()) {
                                    int lw = 0, lh = 0;
                                    std::vector<uint8_t> rgbaVec;
                                    int srcComp = 0;
                                    unsigned char* rgba = nullptr;
                                    if (fcp::decodeLayerRGBA(pngData.data(), pngData.size(), lw, lh, rgbaVec, &srcComp))
                                        rgba = rgbaVec.data();
                                    if (rgba && lw > 0 && lh > 0) {
                                        // 检测Krita格式: 图层尺寸≠画布尺寸
                                        // (#2944图像层) fcc_img 层=合法原生尺寸(fcc容器
                                        // bottom-up 规范), 不算 Krita cropped(否则层序被反转)
                                        if ((lw != canvasW || lh != canvasH) && !layerIsPdfImage)
                                            hasCroppedLayer = true;
                                        // 灰度源(旧版ORA mask灰度PNG)检测: 原始通道数≤2
                                        bool isGrayPNG = (srcComp > 0 && srcComp <= 2);
                                        // (#2944图像层) 原生位图尺寸(像素不画布化, 摆放经offset/scale)
                                        auto l = std::make_unique<Layer>(
                                            ctx.ensureUniqueName(lname, -1),
                                            layerIsPdfImage ? lw : canvasW,
                                            layerIsPdfImage ? lh : canvasH);
                                        if (isTextLayerAttr) {
                                            // (#2947文本图层) pixels=烘焙渲染缓存(由
                                            // textItems重建, src像素不作显示依据);
                                            // 可编辑项+排版恢复后逐框烘焙(含特效)
                                            l->isTextLayer = true;
                                            if (!fccedit::parseTextItemsAttr(layerTextboxesAttr, l->textItems))
                                                l->textItems.clear();
                                            // (#2923) 惰性bake: 仅当前显示页烘焙(全页工程
                                            // 千余文本层全量烘焙=10GB+载入内存爆炸);
                                            // 非显示页 pixels 留空(textItems为数据源),
                                            // 切入该页时由 renderEditorLayers 按需重建
                                            if (l->page < 0 || !ctx.pageMode() ||
                                                ctx.currentEditPage() < 0 ||
                                                l->page == ctx.currentEditPage()) {
                                                // (#15112) 逐层谓词: 残底−stratum keep
                                                const std::vector<int> bs = editorTextBakeApplied(
                                                    l->page >= 0 ? l->page : ctx.pdfEditPage, *l);
                                                fccedit::bakeTextItems(l->textItems, l->pixels.data(), canvasW, canvasH,
                                                                       bs.empty() ? nullptr : &bs);
                                            }
                                            l->texDirty = true;
                                        } else if (isCurveLayer) {
                                            // curve图层: eraseMask从PNG提取
                                            // RGBA PNG: alpha通道=eraseMask值
                                            // 灰度PNG(旧版兼容): 灰度值(R通道)=eraseMask值
                                            l->isCurveLayer = true;
                                            l->isTextMask = isTextMask;
                                            l->initEraseMask();
                                            for (int y = 0; y < std::min(lh, canvasH); y++) {
                                                for (int x = 0; x < std::min(lw, canvasW); x++) {
                                                    int srcIdx = y * lw + x;
                                                    int dstIdx = (y + offY) * canvasW + (x + offX);
                                                    if (dstIdx >= 0 && dstIdx < canvasW * canvasH)
                                                        l->eraseMask[dstIdx] = isGrayPNG ? rgba[srcIdx * 4] : rgba[srcIdx * 4 + 3];
                                                }
                                            }
                                            l->maskTexDirty = true;
                                            l->invalidateMaskDirtyRect();
                                        } else {
                                            // 普通图层/蒙版图层(#2750: 蒙版层=完整RGBA像素): RGBA像素铺放
                                            l->isMaskLayer = isMaskLayer;
                                            if (isMaskLayer && isGrayPNG) {
                                                // 旧版灰度蒙版PNG(灰度值=强度):
                                                // 展开为RGB=0, A=强度
                                                for (int y = 0; y < std::min(lh, canvasH); y++) {
                                                    for (int x = 0; x < std::min(lw, canvasW); x++) {
                                                        int srcIdx = y * lw + x;
                                                        int dstIdx = (y + offY) * canvasW + (x + offX);
                                                        if (dstIdx >= 0 && dstIdx < canvasW * canvasH) {
                                                            uint8_t* d = &l->pixels[(size_t)dstIdx * 4];
                                                            d[0]=0; d[1]=0; d[2]=0;
                                                            d[3]=rgba[srcIdx * 4];
                                                        }
                                                    }
                                                }
                                            } else if (lw == canvasW && lh == canvasH) {
                                                std::memcpy(l->pixels.data(), rgba, (size_t)lw*lh*4);
                                            } else if (layerIsPdfImage) {
                                                // (#2944图像层) 原生像素直存(l 尺寸=lw×lh)
                                                if (rgbaVec.size() >= (size_t)lw * lh * 4)
                                                    std::memcpy(l->pixels.data(), rgba,
                                                                (size_t)lw * lh * 4);
                                            } else {
                                                // 图层尺寸≠画布尺寸(Krita等第三方工具):
                                                // 将图层PNG像素放置到画布坐标(offX, offY)处
                                                // 需正确处理负偏移和越界裁剪
                                                l->pixels.assign((size_t)canvasW * canvasH * 4, 0);
                                                int dstX0 = std::max(0, offX);
                                                int dstY0 = std::max(0, offY);
                                                int dstX1 = std::min(canvasW, offX + lw);
                                                int dstY1 = std::min(canvasH, offY + lh);
                                                int srcX0 = std::max(0, -offX);
                                                int srcY0 = std::max(0, -offY);
                                                int copyW = dstX1 - dstX0;
                                                int copyH = dstY1 - dstY0;
                                                for (int y = 0; y < copyH; y++) {
                                                    std::memcpy(
                                                        l->pixels.data() + (size_t)(dstY0 + y) * canvasW * 4 + (size_t)dstX0 * 4,
                                                        rgba + (size_t)(srcY0 + y) * lw * 4 + (size_t)srcX0 * 4,
                                                        (size_t)copyW * 4);
                                                }
                                            }
                                        }
                                        // 恢复curve锚点 (#2778 统一解析器;
                                        // #2955 抽共用函数, 惰性层分支同款)
                                        if (isCurveLayer)
                                            editorRestoreLayerCurveAnchors(l.get(), layerTag);
                                        l->opacity = opacity;
                                        l->visible = visible;
                                        l->locked = layerLocked;
                                        l->page = layerPageAttr;   // (#2944) 页面归宿还原
                                        decodeAdjustAttr(layerAdjustStr, l->adjust);   // 调色参数还原 (需求#2746)
                                        decodeMaskLinksAttr(layerMaskStr, l->adjust);  // (#2749) 范围链接还原
                                        if (layerMaskInvert) l->inverted = true;       // (#2749) 线框/蒙版反相还原
                                        if (layerId && !restoredIds.count(layerId)) {
                                            l->histId = layerId;   // (#2749) 恢复持久化身份(链接锚点)
                                            restoredIds.insert(layerId);
                                            bumpLayerHistIdBase(layerId);
                                        } else restoredIds.insert(l->histId);
                                        l->inheritId = layerInheritId;   // (#3052) 继承还原(快照对0=首sync初始化不拷贝)
                                        // 动画帧属性(单独编码回退路径)
                                        if (layerIsAnimFrame) {
                                            l->isAnimationFrame = true;
                                            l->frame = layerAnimIdx;   // (#2974) 帧归宿=帧图层组
                                            l->frameDelay = (float)layerFrameDur;
                                            l->frameInterp = layerFrameInterp;
                                            memcpy(l->frameSpline, layerFrameSpline, sizeof l->frameSpline);   // (#3067 F5)
                                            l->frameRepeat = layerFrameRepeat;
                                            l->frameAdditive = layerFrameAdditive;
                                            // 记录帧序→图层(帧级元数据分发用)
                                            while ((int)animIdxLayer.size() <= layerAnimIdx) animIdxLayer.push_back(nullptr);
                                            animIdxLayer[layerAnimIdx] = l.get();
                                        } else if (layerAnimIdx >= 0) {
                                            // (#15159-3风主令) 动画标记关闭层: 帧归宿
                                            // 还原(帧图层分组保留, 播放不渲染)
                                            l->frame = layerAnimIdx;
                                        }
                                        // 偏移处理(#2955 抽共用函数, 惰性层分支同款):
                                        // - fcc格式(layer尺寸==画布尺寸): offX/offY是渲染偏移
                                        // - Krita格式(layer尺寸<画布尺寸): 像素已放置, 渲染偏移0
                                        // - (#2944图像层) 原生尺寸: offX/offY=画布px摆放 + scale/rotation
                                        // - (#3046) fcc_offX/Y: 合成空间附加平移, 恒原样进Layer(不画布化)
                                        editorApplyLayerPlacement(l.get(), layerIsPdfImage, offX, offY,
                                                                  layerFccOffX, layerFccOffY,
                                                                  layerScaleX, layerScaleY, layerRotation,
                                                                  layerImgHash, layerImgBbox, layerImgMat,
                                                                  layerImgEdited, lw, lh, canvasW, canvasH);
                                        // (#2952 D3/R4) 对象层锚点(矢量/图像层;
                                        // 宿主保存/插件提取同源 fcc_objidx)
                                        if (!layerObjIdx.empty())
                                            l->pdfObjIdx = std::move(layerObjIdx);
                                        l->pdfObjSegs = layerObjSegs;   // (#2968) 合并段表透传
                                        l->texDirty = true;
                                        ctx.layers.push_back(std::move(l));
                                    }
                                }
                            }
                        }
                    }
                    if (ctx.layers.empty()) {
                        // 没有图层信息, 使用mergedimage.png作为单层
                        int miIdx = zipFindFile(entries, "mergedimage.png");
                        if (miIdx >= 0) {
                            auto pngData = zipExtractFile(fdata.data(), fdata.size(), entries[miIdx]);
                            int lw = 0, lh = 0;
                            std::vector<uint8_t> rgbaVec;
                            if (fcp::decodeLayerRGBA(pngData.data(), pngData.size(), lw, lh, rgbaVec) &&
                                lw > 0 && lh > 0) {
                                ctx.loadFromRGBA(rgbaVec.data(), lw, lh, path);
                            }
                        }
                    }
                    // (#2944) 页归属工程后处理: 识别已提前(见载入分支开头, #2955 惰性
                    // 载入需要入口页先于层解析)。此处: 未标注层(page<0)统一归属入口页
                    // 并同步 "P{n+1} "名称前缀 — 此后全部交互规则(移动/删除/新建)按
                    // page 运作。
                    {
                        if (ctx.pageMode()) {
                            for (auto& ly : ctx.layers)
                                setLayerPage(ctx, ly.get(), ly->page >= 0 ? ly->page : ctx.pdfEditPage);
                            // (#2951 同源架构) PDF 工程载入态 = 完整整页 PDFium
                            // 背景同源态 → 矢量/图像对象层记基线(未编辑跳过渲染判定
                            // pdfObjSkipRender 锚点); 用户新建层不经此路径=恒渲染
                            for (auto& ly : ctx.layers) {
                                if (!ly) continue;
                                if (ly->pdfImage) {
                                    ly->pdfObjLayer = true;
                                    ly->pdfImgBaseRot = ly->rotation;   // 提取摆放基线(恢复段已置)
                                } else if (ly->isCurveLayer && ly->isVectorLayer) {
                                    ly->pdfObjLayer = true;
                                    ly->pdfCurveBaseSig = layerVectorSignature(*ly);
                                }
                            }
                            // (#2952 D3/R4) 页级对象基线全集: 文本项 srcRuns.objIndex
                            // ∪ 对象层 pdfObjIdx 按页聚合(该页被提取成分层数据的全部顶层
                            // 对象)。(#15106) editorPageBgWant = 基线 ∪ 现层对象序 → 背景
                            // 恒为残底(整页−已分层内容), 可见性/编辑由图层自身承担。
                            ctx.pageBgObjBaseline.clear();
                            ctx.pageBgPrefetchSig.clear();
                            for (const auto& ly : ctx.layers) {
                                if (!ly) continue;
                                const int pg = ly->page;
                                if (pg < 0) continue;
                                auto& bl = ctx.pageBgObjBaseline[pg];
                                if (ly->isTextLayer) {
                                    for (const auto& it : ly->textItems)
                                        for (const auto& r : it.srcRuns)
                                            if (r.objIndex >= 0) bl.push_back(r.objIndex);
                                } else if (ly->pdfObjLayer) {
                                    for (int v : ly->pdfObjIdx)
                                        if (v >= 0) bl.push_back(v);
                                }
                            }
                            for (auto& kv : ctx.pageBgObjBaseline) {
                                std::sort(kv.second.begin(), kv.second.end());
                                kv.second.erase(std::unique(kv.second.begin(),
                                                           kv.second.end()),
                                                kv.second.end());
                            }
                            // (#15106 严格分层) 残底删除集缓存建立 + 文本层像素缓存复位:
                            // 背景恒=整页−已分层对象, 全部项由各层自渲染 → 清 pixels
                            // 让渲染管线按残底集重建(#2923惰性口径不变)
                            ctx.pageBgResidual.clear();
                            for (const auto& kv : ctx.pageBgObjBaseline) editorPageBgWant(kv.first);
                            for (auto& ly : ctx.layers) {
                                if (!ly || !ly->isTextLayer || ly->textItems.empty()) continue;
                                std::vector<uint8_t>().swap(ly->pixels);
                                ly->texDirty = true;
                            }
                            // (#2944) 工程带入的 "P{n} PDF 背景" 槽层统一按惰性
                            // 背景层管理(切页释放/切回渲染补齐可复用该层, 见
                            // pageHasBackgroundLayer/pollPageBackground 的 reuse 路径)
                            for (auto& ly : ctx.layers)
                                if (ly && ly->name.find("PDF 背景") != std::string::npos)
                                    ly->pageBgStratum = true;
                            // (#15112 残底归位) 带入 bg 槽位按插件"整页背景"语义排在
                            // [under对象]之后/over对象之前; 严格分层下不透明白残底必须
                            // 垫页组最底(全部对象层画其上, 否则 under 对象被盖=丢失)
                            for (int i = 0; i < (int)ctx.layers.size(); i++) {
                                Layer* ly = ctx.layers[i].get();
                                if (!ly || !ly->pageBgStratum) continue;
                                const int pg = ly->page >= 0 ? ly->page : ctx.pdfEditPage;
                                int first = i;
                                for (int k = 0; k < (int)ctx.layers.size(); k++) {
                                    Layer* o = ctx.layers[k].get();
                                    if (!o || o == ly) continue;
                                    if ((o->page >= 0 ? o->page : ctx.pdfEditPage) != pg) continue;
                                    if (k < first) first = k;
                                }
                                if (first < i) {
                                    auto bg = std::move(ctx.layers[i]);
                                    ctx.layers.erase(ctx.layers.begin() + i);
                                    ctx.layers.insert(ctx.layers.begin() + first, std::move(bg));
                                    i = first;   // 已落底, 从该位继续扫描
                                }
                            }
                            dbgPrint("[editor] (#2944) 页归属工程: %s entry=%d srcPages=%d layers=%zu inserted=%zu\n",
                                     path.c_str(), ctx.pdfEditPage, ctx.pdfSourcePages,
                                     ctx.layers.size(), ctx.insertedAnchors.size());
                        }
                    }
                    // 检测是否为第三方工具(Krita等)保存的ORA:
                    // Krita使用TOP-DOWN图层顺序(第一个=最顶层), 与OpenRaster规范相反(第一个=最底层)
                    // fcc自身保存的ORA使用bottom-up顺序且每层尺寸=画布尺寸
                    // 检测方法: 存在PNG尺寸≠画布尺寸的图层 = Krita格式, 需要反转图层顺序
                    bool isKritaFormat = hasCroppedLayer;
                    if (isKritaFormat && ctx.layers.size() > 1) {
                        std::reverse(ctx.layers.begin(), ctx.layers.end());
                        // Krita格式: 不要重命名/锁定0号图层(那是Krita的顶层,不是fcc原图)
                    } else {
                        // fcc格式: 0号原图图层命名=文件名(无扩展名)
                        if (!ctx.layers.empty()) {
                            std::string fn = path;
                            auto slash = fn.find_last_of("\\/");
                            if (slash != std::string::npos) fn = fn.substr(slash+1);
                            auto dot = fn.find_last_of('.');
                            if (dot != std::string::npos) fn = fn.substr(0, dot);
                            // (#2944) 页归属工程: 0号层名保留页前缀(命名须含页 id)
                            // (#2955) 页归属工程 0 号层名已含页前缀(stack.xml 权威:
                            // 插件提取层 "P{n} xxx"/用户保存层名)时不再覆盖为
                            // "P{page} {stem}" — 覆盖会丢用户层名+插件背景层标记名
                            // ("PDF 背景"字符串判定); 仅名字缺页前缀时补齐。
                            Layer* l0 = ctx.layers[0].get();
                            if (!(l0 && ctx.pageMode() &&
                                  layerPageFromName(l0->name) >= 0)) {
                                if (!fn.empty()) ctx.layers[0]->name =
                                    ctx.ensureUniqueName(
                                        layerPagePrefix(l0 ? l0->page : -1) + fn, 0);
                            }
                        }
                    }
                    ctx.activeLayerIdx = (int)ctx.layers.size() > 1 ? 1 : 0;
                    // (#14960) 页归属工程: 载入后当前页须为入口页 —— 默认活动层是 1 号层
                    // (归属第一页), 会把 currentEditPage/displayPage 拉回 P1; 改选入口页
                    // 图层组的最上层, 新建/移动等规则的归宿也随之一致
                    if (ctx.pageMode()) {
                        for (int i = (int)ctx.layers.size() - 1; i >= 0; i--) {
                            if (ctx.layers[i] && ctx.layers[i]->page == ctx.pdfEditPage) {
                                ctx.activeLayerIdx = i;
                                ctx.multiSelectIndices = {i};
                                break;
                            }
                        }
                        // (#15083风主令) 多页文件进编辑默认独显入口页: fcp持久化各层
                        // visible 可能全为 true → 自动展开集把所有页都展开=选中状态混乱。
                        // 载入完成即强制独显入口页(其他页层 hidden, 面板只展开入口页,
                        // 其余页折叠仅显缩略图), 与"默认只加载显示当前页"语义一致;
                        // 用户之后手动开多页 visible 保持不变(直到下次显示页切换)。
                        ctx.setDisplayPageExclusive(ctx.pdfEditPage);
                    } else if (ctx.viewerEntryPage >= 0 && ctx.hasPageStructure()) {
                        // (#3002风主令) 普通多页工程(无PDF源)从看图逐页条目进入:
                        // 与页归属工程同语义 —— 改选入口页图层组最上层 + 独显该页
                        // (否则进编辑画面=栈序首个页组, 与看图所见页不一致)
                        for (int i = (int)ctx.layers.size() - 1; i >= 0; i--) {
                            if (ctx.layers[i] && ctx.layers[i]->page == ctx.viewerEntryPage) {
                                ctx.activeLayerIdx = i;
                                ctx.multiSelectIndices = {i};
                                break;
                            }
                        }
                        ctx.setDisplayPageExclusive(ctx.viewerEntryPage);
                    }
                    ctx.compositeDirty = true;
                    dbgPrint("[editor] loaded ora: %s %dx%d %zu layers (krita=%d)\n", path.c_str(), canvasW, canvasH, ctx.layers.size(), isKritaFormat ? 1 : 0);
                    // (#2749) 剔除悬空范围链接(指向已不存在的线框/蒙版图层)
                    for (auto& ly : ctx.layers) {
                        if (ly->adjust.maskLinks.empty()) continue;
                        std::vector<uint32_t> keep;
                        for (uint32_t id : ly->adjust.maskLinks) {
                            Layer* ml = ctx.findLayerByHistId(id);
                            if (ml && (ml->isMaskLayer || ml->isCurveLayer || ml->isTextLayer)) keep.push_back(id);
                        }
                        ly->adjust.maskLinks = std::move(keep);
                    }
                    notifyLayersChanged(); // 重建overlay曲线
                    ctx.previewMode = false; // 新图重置预览模式
                    // 注: animMode/animFps/animGlobalInterp 已在分支开头按
                    // stack.xml <image> 属性设置(此处不重置, 否则覆盖fcp动画模式)
                    clearHistory();
                    pushHistorySnapshot();
                    ctx.backupDirty = false; // 加载完成, 无未保存变更
                    // 导入fcp用户元数据条目(文本/二进制/音频); 零像素解码轻量读取
                    // ora/普通图无manifest → loadFcpMetadataItems返回false, metadataItems保持空(向后兼容)
                    // 帧级条目(frame>=0)按fcc_anim_idx分发到动画帧图层frameMetadata;
                    // 文件级条目(frame<0)留ctx.metadataItems(工具面板"元数据"类别编辑)
                    ctx.metadataItems.clear();
                    ctx.metadataDirty = false;
                    {
                        std::vector<fcp::FcpMetadataItem> loadedItems;
                        if (fcp::loadFcpMetadataItems(path, loadedItems) && !loadedItems.empty()) {
                            std::vector<fcp::FcpMetadataItem> fileLevel;
                            fileLevel.reserve(loadedItems.size());
                            int frameItems = 0;
                            for (auto& it : loadedItems) {
                                if (it.frame < 0) { fileLevel.push_back(std::move(it)); continue; }
                                // A3(#2859): frame_layer(帧图层histId稳定身份)优先
                                // — 插帧/重排后仍精准归属; 未声明(旧档)走frame序号
                                Layer* tl = nullptr;
                                if (it.frameLayer > 0)
                                    tl = ctx.findLayerByHistId((uint32_t)it.frameLayer);
                                if (!tl && it.frame < (int)animIdxLayer.size())
                                    tl = animIdxLayer[it.frame];
                                if (tl) {
                                    tl->frameMetadata.push_back(std::move(it));
                                    frameItems++;
                                } else {
                                    fileLevel.push_back(std::move(it)); // 目标帧层缺失: 留文件级(不丢数据)
                                }
                            }
                            ctx.metadataItems = std::move(fileLevel);
                            dbgPrint("[editor] loaded fcp metadata: %s %zu file items, %d frame items\n",
                                     path.c_str(), ctx.metadataItems.size(), frameItems);
                        }
                    }

                    // (#2974) fcc动画工程: 帧号连续化(帧组=同fcc_anim_idx层集合) +
                    // 当前帧=0(排他显示首帧组; 编辑画面=帧0组+公共背景层)
                    if (ctx.animMode && ctx.animFrameCount() > 0) {
                        ctx.renumberFrames();
                        ctx.setDisplayFrameExclusive(0);
                    }

                    // (#15387) .fcc 内嵌启动脚本钩子: 打开文档(进编辑器)时执行文件级
                    // text 元数据条目 name=="startup.lua"(可多个, 按 manifest 序)。
                    // 经 lua 插件 worker 异步执行(plugins().luaExec), 宿主不等待;
                    // 脚本错误由 worker 双路降级(日志+结果队列), 不阻塞打开。
                    // 能力边界声明(#15387⑤): 内嵌脚本与 <exe>/lua/*.lua 插件脚本同级
                    // 权限 — LuaJIT 标准库全开(io/os 任意文件)、fcc.* 含宿主文件IO
                    // (VFS无路径白名单)与http; 付费体系仅经公共 rpc(extpay=购买流程,
                    // 不触密钥/凭证内部)。FCE加密条目无密钥不载入→不执行(锁定不跑)。
                    // 全局开关 g_config.luaEmbeddedScript(默认开; lua侧可查
                    // fcc.config_get_bool("luaEmbeddedScript"))。脚本可经
                    // fcc.rpc("editor",...) 操作文档(info/layer/meta/canvas等)。
                    if (fcp::isFccPath(path) && g_config.luaEmbeddedScript && !ctx.metadataItems.empty()) {
                        int scriptsRun = 0;
                        for (const auto& it : ctx.metadataItems) {
                            if (!it.isStartupScript()) continue;
                            std::string code = it.text();
                            if (code.empty()) continue;
                            if (plugins().luaExec(code.c_str()) > 0) scriptsRun++;
                        }
                        if (scriptsRun)
                            LOGI("[editor] startup.lua x%d executed on open: %s", scriptsRun, path.c_str());
                    }

                    finishInit();           // (#2678F) 初始化完成→清空pending
                    return true;
                }
            }
            // ora解析失败, 回退到普通解码
        }
    }

    // === 动画/多帧格式: 将所有帧展开为图层 ===
    {
        std::string ext = path;
        auto dotPos = ext.find_last_of('.');
        if (dotPos != std::string::npos) {
            ext = ext.substr(dotPos);
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        }
        bool isAnim = (ext == ".gif" || ext == ".webp" || ext == ".ani" || ext == ".ico" ||
                       ext == ".cur" || ext == ".fcc" || ext == ".webm");   // (#2974) webm同gif可进编辑
        if (isAnim) {
            std::vector<AnimFrameData> animFrames;
            if (decodeAnimatedFrames(path, animFrames) && !animFrames.empty()) {
                // 找到最大帧尺寸作为画布尺寸
                int maxW = 0, maxH = 0;
                for (auto& af : animFrames) {
                    if (af.w > maxW) maxW = af.w;
                    if (af.h > maxH) maxH = af.h;
                }
                ctx.clearLayersForDocument();   // (#2745) 换文档: 多选状态一并重置
                ctx.sourceImagePath = path;
                ctx.initCanvas(maxW, maxH);
                // 图层名=文件名(无扩展名)
                std::string layerName = _("帧");
                {
                    auto slash = path.find_last_of("\\/");
                    std::string fn = (slash != std::string::npos) ? path.substr(slash+1) : path;
                    auto dot = fn.find_last_of('.');
                    if (dot != std::string::npos) fn = fn.substr(0, dot);
                    if (!fn.empty()) layerName = fn;
                }
                bool singleFrame = (animFrames.size() == 1);
                for (size_t i = 0; i < animFrames.size(); i++) {
                    auto& af = animFrames[i];
                    std::string name;
                    if (singleFrame) {
                        name = layerName;
                    } else {
                        char nm[64];
                        snprintf(nm, sizeof(nm), "%s %02zu", _("帧"), i + 1);
                        name = nm;
                    }
                    auto l = std::make_unique<Layer>(ctx.ensureUniqueName(name, -1), af.w, af.h);
                    // 将帧像素复制到图层(帧尺寸可能小于画布, 放在左上角)
                    for (int y = 0; y < af.h; y++) {
                        const uint8_t* src = af.rgba.data() + (size_t)y * af.w * 4;
                        uint8_t* dst = l->pixels.data() + (size_t)y * af.w * 4;
                        memcpy(dst, src, (size_t)af.w * 4);
                    }
                    l->frameDelay = (float)af.delay;
                    l->isAnimationFrame = true;
                    l->frame = (int)i;   // (#2974) 每帧建帧图层组(内含实际动画帧图层)
                    l->texDirty = true;
                    ctx.layers.push_back(std::move(l));
                }
                // (#2974) 动画模式帧组初始化: 帧号连续化 + 当前帧=0(排他显示首帧)
                ctx.renumberFrames();
                ctx.setDisplayFrameExclusive(0);
                ctx.activeLayerIdx = 0;
                ctx.compositeDirty = true;
                dbgPrint("[editor] loaded animation: %s %dx%d %zu frames → layers\n",
                         path.c_str(), maxW, maxH, animFrames.size());
                notifyLayersChanged();
                ctx.previewMode = false; // 新图重置预览模式
                // 多帧动画: 自动开启动画模式(帧图层已标记isAnimationFrame)
                ctx.animMode = (animFrames.size() > 1);
                ctx.animFps = 12.0;
                ctx.animGlobalInterp = 0;
                clearHistory();
                pushHistorySnapshot();
                ctx.backupDirty = false;
                finishInit();   // (#2678F) 初始化完成→清空pending
                return true;
            }
            // 动画解码失败, 回退到普通解码
            dbgPrint("[editor] animation decode failed, fallback: %s\n", path.c_str());
        }
    }

    // PSD/PSB: psd_sdk 图层级加载(图层/透明度/可见性/像素蒙版 → 可编辑图层)
    {
        std::string ext = path;
        auto dotPos = ext.find_last_of('.');
        if (dotPos != std::string::npos) {
            ext = ext.substr(dotPos);
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        }
        if (ext == ".psd" || ext == ".psb") {
            auto fdata_psd = readFileBytes(path);
            psdc::PsdLayerDocument pdoc;
            if (psdc::loadPsdLayers(fdata_psd.data(), fdata_psd.size(), pdoc, nullptr) &&
                !pdoc.layers.empty()) {
                const int canvasW = pdoc.canvasW, canvasH = pdoc.canvasH;
                ctx.clearLayersForDocument();   // (#2745) 换文档: 多选状态一并重置
                ctx.sourceImagePath = path;
                ctx.initCanvas(canvasW, canvasH);
                for (const psdc::PsdLayerData& pl : pdoc.layers) {
                    auto l = std::make_unique<Layer>(
                        ctx.ensureUniqueName(pl.name.empty() ? "图层" : pl.name, -1),
                        canvasW, canvasH);
                    // 图层像素放置到画布缓冲(offX,offY); 负偏移/越界裁剪
                    const int dstX0 = pl.offX > 0 ? pl.offX : 0;
                    const int dstY0 = pl.offY > 0 ? pl.offY : 0;
                    const int srcX0 = pl.offX < 0 ? -pl.offX : 0;
                    const int srcY0 = pl.offY < 0 ? -pl.offY : 0;
                    const int copyW = std::min(pl.w - srcX0, canvasW - dstX0);
                    const int copyH = std::min(pl.h - srcY0, canvasH - dstY0);
                    if (copyW > 0 && copyH > 0) {
                        for (int row = 0; row < copyH; ++row) {
                            memcpy(l->pixels.data() +
                                       ((size_t)(dstY0 + row) * canvasW + dstX0) * 4,
                                   pl.rgba.data() + ((size_t)(srcY0 + row) * pl.w + srcX0) * 4,
                                   (size_t)copyW * 4);
                        }
                    }
                    l->opacity = pl.opacity;
                    l->visible = pl.visible;
                    l->texDirty = true;
                    ctx.layers.push_back(std::move(l));
                }
                ctx.activeLayerIdx = ctx.layers.size() > 1 ? 1 : 0;
                ctx.compositeDirty = true;
                dbgPrint("[editor] loaded psd: %s %dx%d %zu layers\n", path.c_str(), canvasW,
                         canvasH, pdoc.layers.size());
                notifyLayersChanged();
                ctx.previewMode = false; // 新图重置预览模式
                ctx.animMode = false;
                clearHistory();
                pushHistorySnapshot();
                ctx.backupDirty = false;
                finishInit();   // (#2678F) 初始化完成→清空pending
                return true;
            }
            // 图层解析失败(扁平PSD/不支持色彩模式) → 落到下方单层解码
        }
    }

    // (#3003风主令 msg#15259) SVG=矢量文档: 进入编辑必须转为**矢量图编辑**
    // (锚点曲线+填充/描边样式)，而不是编辑 nanosvg 光栅化后的像素。解析失败/
    // 无可见形状 → 落到下方像素路径兜底。
    {
        std::string extSvg = path;
        auto dotS = extSvg.find_last_of('.');
        if (dotS != std::string::npos) {
            extSvg = extSvg.substr(dotS);
            std::transform(extSvg.begin(), extSvg.end(), extSvg.begin(), ::tolower);
            if (extSvg == ".svg") {
                // 动画态先复位再载入(#3054 S3): SVG载入可转换出帧图层(动画轨道
                // 物化), 转换按新文档缺省fps取末帧时长并置animMode — 复位必须在
                // editorLoadSvgVector之前, 载入后复位会清掉转换结果
                ctx.previewMode = false;
                ctx.animMode = false;
                ctx.animFps = 12.0;
                ctx.animGlobalInterp = 0;
                SvgVectorDoc vd;
                if (decodeSvgVectors(path, vd) && editorLoadSvgVector(ctx, path, vd)) {
                    loadFileMetaIntoEditor(path);   // (#2778) svg无标准元数据=空操作
                    clearHistory();          // 矢量基线快照(undo回到载入态)
                    pushHistorySnapshot();
                    ctx.backupDirty = false;
                    finishInit();
                    return true;
                }
            }
        }
    }

    // (#2678风主令·进入即时) 进入编辑器**不等全量解码**：显示档像素(pixelCache)已
    // 解码且纹理已上屏(g_textureCache) → GPU 拉伸该纹理进画布尺寸的自有 RT 纹理，
    // 即时可看可画；全量分辨率后台解码 + 逐帧有界分块上传补齐(pollEditorFullUpgrade)。
    // "编辑保存不允许改变分辨率"由保存路径 waitForEditorFullBase() 保证。
    if (!ctx.basePixelsMissing()) {
        PixelData disp;
        if (pixelCacheGet(path, disp) && disp.pixels && disp.w > 0 && disp.h > 0) {
            TexCacheEntry gt = loadTextureFromCache(path);   // 主线程：已上传的显示档纹理
            if (gt.id && render::g_backend) {
                int cw = (disp.origW > 0 ? disp.origW : disp.w);
                int ch = (disp.origH > 0 ? disp.origH : disp.h);
                auto tCreate0 = std::chrono::steady_clock::now();
                render::TexHandle canvas = render::g_backend->createStagingTexture(cw, ch);
                double msCreate = std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now() - tCreate0).count();
                bool blitted = false;
                if (canvas != render::INVALID_TEX) {
                    initEditorMesh();   // 4顶点quad（避免512²变形网格开销）
                    if (g_editorMesh != render::INVALID_MESH &&
                        render::g_backend->beginPaintTarget(canvas)) {
                        auto tBlit0 = std::chrono::steady_clock::now();
                        render::g_backend->setDeformBuffer(nullptr, 0);
                        render::g_backend->setBlendMode(0);
                        render::g_backend->setForceOpaque(false);
                        render::g_backend->setNearestFilter(false);   // 显示档→画布线性拉伸
                        render::g_backend->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
                        render::Mat4 mvp;
                        buildImageMVP_FBO(mvp, (float)cw, (float)ch, 1.0f, 0.0f,
                                          0.0f, 0.0f, (float)cw, (float)ch, 0.0f);
                        render::g_backend->renderMesh(g_editorMesh,
                            (render::TexHandle)(uint32_t)gt.id, mvp, 1.f, 0, 0, 0);
                        render::g_backend->endPaintTarget();
                        blitted = true;
                        dbgPrint("[editor] 画布blit: %.1fms\n",
                                 std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now() - tBlit0).count());
                    } else {
                        render::g_backend->destroyTexture(canvas);
                    }
                }
                if (!blitted) {
                    dbgPrint("[editor] 即时进入失败(画布纹理%.0fms/blit) → 全量解码路径\n", msCreate);
                } else {
                    ctx.clearLayersForDocument();   // (#2745) 换文档: 多选状态一并重置
                    ctx.sourceImagePath = path;
                    ctx.initCanvas(cw, ch);
                    std::string layerName = _("背景");
                    const size_t npos = std::string::npos;  // (#2665代修C2275: 语义等价)
                    auto slash = path.find_last_of("\\/");
                    std::string fn = (slash != npos) ? path.substr(slash + 1) : path;
                    auto dot = fn.find_last_of('.');
                    if (dot != npos) fn = fn.substr(0, dot);
                    if (!fn.empty()) layerName = fn;
                    auto bg = std::make_unique<Layer>(layerName, cw, ch);
                    bg->pixels.clear();      // 补齐期无CPU像素（内容在GPU画布纹理，可看可画）
                    bg->texHandle = (uint32_t)canvas;   // 自有 SRV|RT 纹理（画笔可描边）
                    bg->texDirty = false;
                    ctx.layers.push_back(std::move(bg));
                    ctx.activeLayerIdx = 0;
                    ctx.baseFullPending = true;
                    ctx.previewMode = false;
                    ctx.animMode = false;
                    ctx.animFps = 12.0;
                    ctx.animGlobalInterp = 0;
                    loadFileMetaIntoEditor(path);   // (#2778) 标准元数据读取
                    startEditorFullDecode(path);   // 全量档后台解码（最低优先级让路）
                    clearHistory();                // 补齐前无基线可撤销；补齐完成后建初始快照
                    finishInit();
                    dbgPrint("[editor] 即时进入: 画布%dx%d纹理(%.0fms)←显示档%dx%d blit, 全量后台补齐 (%s)\n",
                             cw, ch, msCreate, disp.w, disp.h, path.c_str());
                    return true;
                }
            }
        }
    }

    // 显示档不可用（冷图/特殊格式）→ 异步全量解码路径（主循环不阻塞，逐帧重试）
    if (!s_editorDecode || s_editorDecode->path != path) {
        startEditorFullDecode(path);
        g_viewer.showToast(_("图片载入中…"));
        g_viewer.needsUpdate = true;
        return false;
    }
    if (!s_editorDecode->done.load(std::memory_order_acquire)) {
        g_viewer.needsUpdate = true;   // 解码在飞: 逐帧重试(主循环不阻塞)
        return false;
    }
    PixelData pd = std::move(s_editorDecode->pd);
    s_editorDecode.reset();
    setPreloadPaused(false);   // (#2678F) 消费即恢复(reset后worker的post判等失败不再恢复)
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
        dbgPrint("[editor] decode failed: %s\n", path.c_str());
        ctx.active = false;
        finishInit();   // (#2678F) 失败也清空(否则每帧无限重试解码)
        return false;
    }
    // 安全校验: 像素缓冲区大小必须匹配 w*h*4
    size_t expectedSize = (size_t)pd.w * pd.h * 4;
    if (pd.pixels->size() < expectedSize) {
        dbgPrint("[editor] decode buffer mismatch: %s got %zu expected %zu\n", path.c_str(), pd.pixels->size(), expectedSize);
        ctx.active = false;
        finishInit();   // (#2678F) 失败也清空
        return false;
    }
    dbgPrint("[editor] decoded: %s %dx%d\n", path.c_str(), pd.w, pd.h);
    // (#2678F) 落地阶段(图层像素接管 + GPU纹理上传)预算窗口 — 弱机秒级
    watchdog::selfBudget(6000);
    ctx.loadFromPixelData(pd, path);   // 唯一引用=move接管, 无拷贝
    // 加载完成后push初始快照, 确保能undo到最初状态
    ctx.previewMode = false;
    ctx.animMode = false;
    ctx.animFps = 12.0;
    ctx.animGlobalInterp = 0;
    loadFileMetaIntoEditor(path);   // (#2778) 标准元数据读取
    clearHistory();
    pushHistorySnapshot();
    ctx.backupDirty = false; // 加载完成, 无未保存变更
    finishInit();           // (#2678F) 初始化完成→清空pending
    return true;
}

// ============================================================================
// (#2678风主令·进入即时) 底图全量分辨率补齐 — 每帧有界推进（解码完成 → 画布尺寸
// 纹理分块上传 → 底图接管 CPU 像素与自有纹理）。单帧驱动拷贝≤32ms：弱机(Intel UM)
// 不冻结渲染帧，交互/显示始终优先于后台补齐。
// ============================================================================
void pollEditorFullUpgrade() {
    auto& ctx = g_ctx;
    if (!ctx.active || !ctx.baseFullPending) return;
    Layer* bg = ctx.layers.empty() ? nullptr : ctx.layers[0].get();
    if (!bg) {
        ctx.baseFullPending = false;
        s_baseUpgradePix.reset();
        s_baseUpgradeNextRow = 0;
        return;
    }

    // 阶段1：等全量解码（worker 最低优先级，让路交互/显示）；产物跨帧持有
    if (!s_baseUpgradePix) {
        if (!s_editorDecode || s_editorDecode->path != ctx.sourceImagePath) {
            startEditorFullDecode(ctx.sourceImagePath);
            g_viewer.needsUpdate = true;
            return;
        }
        if (!s_editorDecode->done.load(std::memory_order_acquire)) {
            g_viewer.needsUpdate = true;   // 解码在飞：逐帧轮询（主循环不阻塞）
            return;
        }
        PixelData pd = std::move(s_editorDecode->pd);
        s_editorDecode.reset();
        setPreloadPaused(false);   // 消费即恢复邻图预加载
        if (!pd.pixels || pd.w <= 0 || pd.h <= 0 || !render::g_backend) {
            ctx.baseFullPending = false;   // 失败：底图维持显示档拉伸内容（保存路径再兜底）
            dbgPrint("[editor] 全量补齐失败(解码/后端): %s\n", ctx.sourceImagePath.c_str());
            return;
        }
        // 上传目标 = 底图**自有画布纹理**（即时进入时创建，SRV|RT）：不再另建第二张
        // 全量纹理（xin 核显共享内存，131MB×2 + CPU 像素×2 直接把设备打死）
        if (bg->w != pd.w || bg->h != pd.h) {
            dbgPrint("[editor] 画布%dx%d≠全量档%dx%d → 以全量档重建底图纹理\n",
                     bg->w, bg->h, pd.w, pd.h);
            if (bg->texHandle) render::g_backend->destroyTexture((render::TexHandle)bg->texHandle);
            bg->w = pd.w; bg->h = pd.h;
            bg->pixels.clear();
            bg->texHandle = (uint32_t)render::g_backend->createStagingTexture(pd.w, pd.h);
            ctx.initCanvas(pd.w, pd.h);
            if (!bg->texHandle) { ctx.baseFullPending = false; return; }
        } else if (!bg->texHandle) {
            bg->texHandle = (uint32_t)render::g_backend->createStagingTexture(pd.w, pd.h);
            if (!bg->texHandle) { ctx.baseFullPending = false; return; }
        }
        s_baseUpgradePix = pd.pixels;   // 跨帧持有（shared_ptr，零拷贝）
        s_baseUpgradeNextRow = 0;
        s_baseUpgradeTotalMs = 0.0;
    }

    // 阶段2：分块直传（单帧≤32ms、单块≤4MB → 弱机不冻结渲染帧）
    const int w = bg->w, h = bg->h;
    const size_t rowBytes = (size_t)w * 4;
    const double kUpgradeFrameBudgetMs = 32.0;       // 单帧驱动拷贝上限
    const size_t kChunkBytes = 4u * 1024 * 1024;     // 单块上限4MB
    const uint8_t* src = s_baseUpgradePix->data();
    double spent = 0.0;
    while (s_baseUpgradeNextRow < h && spent < kUpgradeFrameBudgetMs) {
        int rows = (int)(kChunkBytes / rowBytes);
        if (rows > h - s_baseUpgradeNextRow) rows = h - s_baseUpgradeNextRow;
        if (rows < 1) rows = 1;
        auto t0 = std::chrono::steady_clock::now();
        render::g_backend->updateTextureSubData((render::TexHandle)bg->texHandle,
            src + (size_t)s_baseUpgradeNextRow * rowBytes,
            0, s_baseUpgradeNextRow, w, rows);
        double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count();
        spent += ms;
        s_baseUpgradeTotalMs += ms;
        s_baseUpgradeNextRow += rows;
    }
    if (s_baseUpgradeNextRow < h) {
        g_viewer.needsUpdate = true;   // 未传完：下帧续传
        return;
    }
    bg->pixels = std::move(*s_baseUpgradePix);   // 全量像素接管（无二次拷贝）
    s_baseUpgradePix.reset();
    bg->texDirty = false;
    bg->invalidateDirtyRect();
    s_baseUpgradeNextRow = 0;
    ctx.baseFullPending = false;
    // 补齐是#2678F自动流程而非用户修改: 仅置compositeDirty(多图层合成需
    // 纳入全量底图), 不走markDirty置backupDirty(否则无修改退出也弹保存
    // 确认#2824); 与冷图加载路径2746"加载完成清backupDirty"语义对齐。
    ctx.compositeDirty = true;
    clearHistory();          // 基线锚定全量底图（补齐窗口内的笔画并入基线）
    pushHistorySnapshot();
    g_viewer.needsUpdate = true;
    dbgPrint("[editor] 底图全量补齐完成: %dx%d 上传%.0fms (%s)\n",
             w, h, s_baseUpgradeTotalMs, ctx.sourceImagePath.c_str());
    s_baseUpgradeTotalMs = 0.0;
}

bool editorBaseFullyReady() {
    auto& ctx = g_ctx;
    return !ctx.baseFullPending && !ctx.basePixelsMissing();
}

// 保存前等待补齐完成（用户显式保存，有界阻塞；解码在 worker，上传由本线程推进）
void waitForEditorFullBase() {
    if (!editorCtx().active || editorBaseFullyReady()) return;
    watchdog::selfBudget(30000);
    int spins = 0;
    while (!editorBaseFullyReady()) {
        pollEditorFullUpgrade();
        if (editorBaseFullyReady()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
        if (++spins > 4000) break;   // 16s 兜底，防保存挂死
    }
}

// 前向声明: 异步保存状态定义在后面
static void waitForAsyncSave();
// 前向声明: 预览模式资源清理(定义在renderEditorLayers前)
static void cleanupPreviewResources();

// (#2834风主令) 退出编辑→看图无缝交接状态: 编辑器场景FB(棋盘+阴影+图层最终合成)
// 移交给 renderer, 每帧 1:1 覆盖上屏, 直到看图侧用编辑后数据重渲完成或超时。
static uint32_t s_exitHandoverTex = 0;
static int s_exitHandoverW = 0, s_exitHandoverH = 0;
static uint64_t s_exitHandoverGen = 0;   // .fcc图层缓存须≥此代数(退出后重新解码)
static int s_exitHandoverFrames = 0;

static void releaseExitHandover() {
    if (s_exitHandoverTex && render::g_backend)
        render::g_backend->destroyTexture((render::TexHandle)s_exitHandoverTex);
    s_exitHandoverTex = 0; s_exitHandoverW = 0; s_exitHandoverH = 0;
    s_exitHandoverGen = 0; s_exitHandoverFrames = 0;
    releaseEditorMesh();   // (#2834) 覆盖绘制要用, 交接结束才释放编辑器网格
}

uint64_t exitHandoverFcpGen() { return s_exitHandoverTex ? s_exitHandoverGen : 0; }

// (#2847) 退出编辑交接FB仍在持有(看图侧尚未用编辑后数据完成重渲): 主循环据此
// 放行画面门禁 — 交接期上屏内容=编辑器场景FB, 不依赖看图纹理/布料就绪
bool exitHandoverActive() { return s_exitHandoverTex != 0; }

bool drawExitHandoverFB(int winX, int winY, int fboW, int fboH, bool viewFresh) {
    if (!s_exitHandoverTex || !render::g_backend) return false;
    // backbuffer尺寸变化 / 图片隐藏模式 / 网格失效 / 超时 → 放弃交接
    if (fboW != s_exitHandoverW || fboH != s_exitHandoverH || g_viewer.imageHidden ||
        g_editorMesh == render::INVALID_MESH || ++s_exitHandoverFrames > 6) {
        releaseExitHandover();
        return false;
    }
    render::Mat4 mvp;
    buildImageMVP_FBO(mvp, (float)fboW, (float)fboH, 1.0f, 0.0f, 0.0f, 0.0f,
                      (float)fboW, (float)fboH, 0.0f);
    render::g_backend->setDeformBuffer(nullptr, 0);   // quad不受布料变形影响
    render::g_backend->setBlendMode(0);
    render::g_backend->setScissorRect(0, 0, 0, 0);
    render::g_backend->setNearestFilter(true);        // 1:1 点对点blit
    render::g_backend->renderMesh(g_editorMesh, (render::TexHandle)s_exitHandoverTex,
                                  mvp, 1.0f, 0, 0, 0);
    render::g_backend->setNearestFilter(false);
    if (viewFresh) releaseExitHandover();
    return true;   // (#2847) 本帧由交接画面覆盖 = 有可见内容
}

void exitEditor() {
    auto& ctx = g_ctx;
    // (#3044) 未保存退出且源文件仍是0字节("新建..."占位文件, 无内容可回看)
    // → 退出fcc; 保存成功后源文件已写入内容(非0字节), 条件自然不成立
    {
        std::error_code szEc;
        if (!ctx.sourceImagePath.empty() &&
            fs::file_size(utf8ToPath(ctx.sourceImagePath), szEc) == 0 && !szEc)
            g_viewer.shouldExit = true;
    }
    editorToolPrefsFlush();   // 工具参数(前景/背景色+画笔/橡皮/渐变)防抖期内退出 → 立即落盘 (#14297/#14298)
    waitForAsyncSave(); // 等待异步保存完成
    // (#2678) 在飞笔画异步回读必须先落地(pending持Layer*, 下方layers.clear()悬垂)
    editorFlushPendingStrokeReadbacks();
    // (#2878五轮) 交接帧不含编辑器UI: 强制重渲前清选中态(锚点/控制点标记
    // 按选中层绘制, 不清则交接帧携带编辑器标记覆盖看图画面=退出回看图
    // "最差包含所有错误"的一部分; 保存已完成(waitForAsyncSave), 清选中无副作用)
    ctx.activeLayerIdx = -1;
    ctx.multiSelectIndices.clear();
    // (#2834) 交接FB必须是最终编辑结果: 笔画回读落地后强制一次场景全量重画,
    // 否则覆盖上屏的是最后一次渲染帧(可能缺最新笔画/线框改动)
    if (ctx.compositeTexHandle && ctx.canvasW > 0 && ctx.canvasH > 0) {
        ctx.markSceneDirtyFull();
        renderEditorLayers(0, 0, ctx.compositeTexW, ctx.compositeTexH, false);
    }
    s_editorDecode.reset();  // (#2678F) 在飞解码丢弃(退出后不再落地; worker持副本自灭)
    setPreloadPaused(false); // (#2678F) 丢弃后worker的post判等失败不再恢复, 退出时无条件恢复
    // (#2678风主令·进入即时) 丢弃在飞的全量补齐：底图纹理为图层自有，
    // 由下方 releaseTexture 统一销毁（这里只复位游标）
    s_baseUpgradePix.reset();   // 丢弃在飞/未消费的全量像素缓冲（131MB级，跨帧持有）
    s_baseUpgradeNextRow = 0;
    s_baseUpgradeTotalMs = 0.0;
    ctx.baseFullPending = false;
    // 是否已保存(含无修改): 决定退出后能否延续编辑视图 —
    // 已保存: 原图文件=编辑结果(比例=退出时画布) ; 未保存丢弃: 原图=进入时原图(比例可能已不同)
    bool wasSaved = !ctx.backupDirty;
    ctx.previewMode = false; // 退出预览状态
    cleanupPreviewResources(); // 释放预览播放器/纹理
    imageOpsStopFcpAudio(); // 停止fcp音频播放+清理临时文件
    cleanupEditorUIResources(); // 释放选区GPU纹理等UI层资源
    for (auto& l : ctx.layers) l->releaseTexture();
    // (#15112) 退出编辑: stratum 派生纹理/像素一并释放(层随 clearLayers 销毁)
    if (render::g_backend)
        for (auto& l : ctx.layers) {
            if (l && l->stratumTex) {
                render::g_backend->destroyTexture((render::TexHandle)l->stratumTex);
                l->stratumTex = 0;
            }
        }
    ctx.clearLayersForDocument();   // (#2745) 退出编辑: 多选状态随图层一起复位
    cancelStratumRequests();       // (#15112) 退出编辑: stratum 管线复位
    ctx.pageBgRmApplied.clear();   // (#2952 R4) 退出编辑: 会话删除集态复位
    ctx.pageBgRmFailedSig.clear(); // (重新进入=完整同源背景, 未编辑项恢复同源显示)
    // (#2955) 页面缩略图纹理/线程与惰性工程ZIP缓存一并释放
    cleanupPageThumbs(ctx);
    cleanupFrameThumbs(ctx);   // (#2974) 帧缩略图纹理/线程一并释放
    ctx.projZip.reset();
    if (s_compositeTex && render::g_backend) render::g_backend->destroyTexture(s_compositeTex);
    s_compositeTex = 0;
    // (#2834风主令) 场景FB不销毁: 移交给 renderer 逐帧覆盖看图画面(无缝切换),
    // 直到看图侧用编辑后的数据完成重新渲染。editorMesh 随交接释放。
    releaseExitHandover();   // 清掉上一次未用完的交接
    if (ctx.compositeTexHandle && render::g_backend) {
        s_exitHandoverTex = ctx.compositeTexHandle;
        s_exitHandoverW = ctx.compositeTexW;
        s_exitHandoverH = ctx.compositeTexH;
        // .fcc 来源: 记录当前图层缓存登记代数, 看图侧须拿到退出后重新解码的条目
        std::string extLower = ctx.sourceImagePath;
        auto dot = extLower.find_last_of('.');
        if (dot != std::string::npos) {
            extLower = extLower.substr(dot + 1);
            std::transform(extLower.begin(), extLower.end(), extLower.begin(), ::tolower);
        }
        s_exitHandoverGen = (extLower == "fcc") ? fcp::fcpCacheGeneration() : 0;
        // releaseExitHandover 已释放编辑器四边形网格, 交接覆盖绘制需要它 → 重建
        initEditorMesh();
    } else {
        releaseEditorMesh();
    }
    ctx.compositeTexHandle = 0; ctx.compositeTexW = 0; ctx.compositeTexH = 0;
    // (#2678保留模式) 图层暂存/GPU画布合成纹理一并释放; 场景状态复位
    if (ctx.layersRTHandle && render::g_backend) render::g_backend->destroyTexture(ctx.layersRTHandle);
    ctx.layersRTHandle = 0; ctx.layersRTW = 0; ctx.layersRTH = 0;
    if (ctx.gpuCompositeTex && render::g_backend) render::g_backend->destroyTexture(ctx.gpuCompositeTex);
    ctx.gpuCompositeTex = 0; ctx.gpuCompositeW = 0; ctx.gpuCompositeH = 0;
    ctx.sceneValid = false; ctx.sceneDirtyValid = false;
    // (#2834) editorMesh 不在此释放: 交接FB覆盖绘制仍需它, 由 releaseExitHandover 释放
    ctx.active = false;
    ctx.backupDirty = false;
    // 清除曲线override, 恢复正常模式
    editorExitCurveMode();
    // 使当前图片的纹理缓存失效, 看图模式重新加载时应用最新的调光调色/滤镜参数
    if (!ctx.sourceImagePath.empty()) {
        // 先使纹理缓存失效(看图模式重新加载时应用最新的调光调色/滤镜参数)
        // (#15136②) 同步重解码改异步: ①退出链同步解码 25MB/129页 .fcc 秒级
        // 主线程冻结=按Q"卡死"观感之一; ②fcp 解码路径存在 UAF 崩溃(退出清理
        // 与解码竞态, 实测 SEH ACCESS_VIOLATION 栈=parseLayeredImpl), 移出
        // 退出链后解码发生在编辑器状态完全复位之后, 竞态窗口消除; ③画面无
        // 缝: 交接 FB(#2834) 逐帧覆盖看图画面直至新纹理就绪, 无黑屏间隙。
        // showImage 走正常异步 quick 解码管线(enqueueQuickDecode), 参数应用
        // 时序不变(isEditorActive()=false 在本函数已置)。
        // (#3025) 失效 hold 铺底帧: 编辑期不抓 hold(主循环门控 !isEditorActive),
        // 现存 hold=进入编辑前的旧看图画面。退出后交接FB放弃(超6帧/尺寸不符/
        // 无场景FB)时走 hold 铺底会把屏幕跳回"编辑前画面"再跳新画面(闪旧图)。
        // 失效后未就绪帧跳 Present=屏幕保持编辑器最后画面, 新纹理就绪后首帧
        // 直接上屏 = 无缝; hold 在新画面首帧渲染后按主循环门控自动重建。
        dx11HoldFrameInvalidate();
        invalidateTexture(ctx.sourceImagePath);
        // (#3002风主令) 多页 .fcc 逐页条目: 纹理缓存与FCP图层缓存按完整 source
        // (含 "#pN" 页键)键入 → 同文档全部页条目都要失效, 否则退出编辑后看图
        // 沿用编辑前纹理, #2834 交接代数检查永不满足(画面被交接FB长期覆盖)。
        {
            auto& vimg = g_viewer.images;
            const std::string& base = ctx.sourceImagePath;
            for (int i = 0, n = (int)vimg.size(); i < n; i++) {
                const std::string& s = vimg.source(i);
                if (s.size() > base.size() && s.compare(0, base.size(), base) == 0 &&
                    s[base.size()] == '#') {
                    invalidateTexture(s);
                    fcp::invalidateFcpLayerCache(s);
                }
            }
        }
        // 保存退出瞬间的viewer显示参数 (showImage/calcBaseSize会重算baseW/scale导致跳变)
        float exitScale = g_viewer.scale;
        float exitOffX = g_viewer.offsetX;
        float exitOffY = g_viewer.offsetY;
        float exitBaseW = g_viewer.baseW;
        float exitBaseH = g_viewer.baseH;
        // 保留旧纹理句柄避免黑屏, showImage内部会替换为新纹理
        g_viewer.currentSource.clear();
        // 退出编辑显示最新路径文件 — sourceImagePath可能已因"另存为"切换,
        // 在图片列表中定位该路径(找不到则保持当前索引, addFile已保证在列表内)
        {
            int n = (int)g_viewer.images.size();
            int targetIdx = g_viewer.images.currentIndex();
            for (int i = 0; i < n; i++) {
                if (g_viewer.images.source(i) == ctx.sourceImagePath) { targetIdx = i; break; }
            }
            showImage(targetIdx);
        }

        syncLastTextureId();
        // 恢复退出瞬间的显示参数 (保持图片位置/缩放不变)
        // 仅当已保存(原图文件=编辑结果, 比例=退出时画布)时恢复编辑视图;
        // 未保存丢弃时原图比例可能≠画布比例(如旋转90度后画布宽高互换),
        // 恢复会把原图塞进错误比例显示区 → 保留showImage按原图的fit适配
        float ratio = wasSaved ? (float)ctx.canvasW/(float)std::max(1,ctx.canvasH) : 0.f;
        bool ratioMatch = ratio>0 && std::abs(
            exitBaseW/std::max(1.f,exitBaseH) - ratio) < 0.02f;
        if (ratioMatch) {
            g_viewer.scale = exitScale;
            g_viewer.targetScale = exitScale;
            g_viewer.offsetX = exitOffX;
            g_viewer.offsetY = exitOffY;
            g_viewer.targetOffsetX = exitOffX;
            g_viewer.targetOffsetY = exitOffY;
            g_viewer.baseW = exitBaseW;
            g_viewer.baseH = exitBaseH;
        }
        g_viewer.zoomAnimating = false;
        g_viewer.offsetAnimating = false;
        g_viewer.needsUpdate = true;
    }
    dbgPrint("[editor] exited\n");
}

void forceExitEditor() {
    exitEditor();
}

bool editorHasUnsavedChanges() {
    return g_ctx.active && (g_ctx.backupDirty || g_ctx.metadataDirty); // 元数据变更也算未保存
}

// 导入图片文件作为图层（插入选中图层上方）
// 支持动画格式（GIF/WebP/ANI），每帧作为独立图层
bool editorImportLayers(const std::string& path) {
    auto& ctx = g_ctx;
    if (!ctx.active) return false;

    std::string ext = path;
    auto dotPos = ext.find_last_of('.');
    if (dotPos != std::string::npos) {
        ext = ext.substr(dotPos);
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    }

    // 图层名 = 文件名（无扩展名）
    std::string layerName = _("图层");
    {
        auto slash = path.find_last_of("\\/");
        std::string fn = (slash != std::string::npos) ? path.substr(slash+1) : path;
        auto dot = fn.find_last_of('.');
        if (dot != std::string::npos) fn = fn.substr(0, dot);
        if (!fn.empty()) layerName = fn;
    }

    // ── fcc文件: 导入其全部图层(保留图层结构; 动画序列帧已由loadFcp逐帧展开) ──
    // 语义 = stack.xml全部图层(普通/mask/curve/动画帧层)按序导入,
    // 而非仅解静态合成图
    if (ext == ".fcc") {
        fcp::FcpDocument doc;
        if (fcp::loadFcp(path, doc) && doc.loaded && !doc.layers.empty()) {
            int insertBase = ctx.activeLayerIdx + 1;
            if (insertBase > (int)ctx.layers.size()) insertBase = (int)ctx.layers.size();
            bool anyAnim = false;
            int inserted = 0;
            std::set<uint32_t> restoredIds;   // (#2749) 导入图层histId去重
            for (auto& fl : doc.layers) {
                bool hasPix = (fl.w > 0 && fl.h > 0 &&
                               fl.rgba.size() >= (size_t)fl.w * fl.h * 4);
                bool hasMask = (fl.w > 0 && fl.h > 0 &&
                                fl.eraseMask.size() >= (size_t)fl.w * fl.h);
                bool isCurveMask = (fl.fccType == "mask" && !fl.curves.empty());   // (#3041) curve-mask 链
                if (!hasPix && !hasMask && !isCurveMask) continue;
                auto l = std::make_unique<Layer>(
                    ctx.ensureUniqueName(fl.name.empty() ? layerName : fl.name, -1),
                    ctx.canvasW, ctx.canvasH);
                bool isMaskOrCurve = (fl.fccType == "mask" || fl.fccType == "curve" ||
                                      fl.fccType == "curve-text");
                // (#3046) 导入=画布化语义: 有效摆放(x/y摆放 + fcc_off平移)烘焙进像素位置
                const int imOffX = fl.offX + (int)std::lroundf(fl.fccOffX);
                const int imOffY = fl.offY + (int)std::lroundf(fl.fccOffY);
                // 图层像素铺到当前画布坐标(offX,offY), 出界裁剪(画布化语义)
                int dX0 = std::max(0, imOffX), dY0 = std::max(0, imOffY);
                int dX1 = std::min(ctx.canvasW, imOffX + fl.w);
                int dY1 = std::min(ctx.canvasH, imOffY + fl.h);
                if (fl.fccType == "text") {
                    // (#2947文本层) 导入/重载: textItems 恢复+重烘焙(像素缓存以
                    // textItems 为准, src 像素仅作无 textboxes 时的回退显示)
                    l->isTextLayer = true;
                    if (fccedit::parseTextItemsAttr(fl.textboxes, l->textItems)) {
                        // (#15112) 逐层谓词: 残底−stratum keep
                        const std::vector<int> bs = editorTextBakeApplied(
                            l->page >= 0 ? l->page : ctx.pdfEditPage, *l);
                        fccedit::bakeTextItems(l->textItems, l->pixels.data(), ctx.canvasW, ctx.canvasH,
                                               bs.empty() ? nullptr : &bs);
                        l->texDirty = true;
                    } else if (hasPix) {
                        for (int y = dY0; y < dY1; y++) {
                            memcpy(l->pixels.data() + (size_t)y * ctx.canvasW * 4 + (size_t)dX0 * 4,
                                   fl.rgba.data() + ((size_t)(y - imOffY) * fl.w + (size_t)dX0) * 4,
                                   (size_t)(dX1 - dX0) * 4);
                        }
                        l->texDirty = true;
                    }
                } else if (isCurveMask) {
                    // (#3041) clipPath 映射的曲线蒙版链: 锚点/样式走载入同款还原
                    l->isCurveLayer = true;
                    l->isMaskLayer = true;
                    l->initEraseMask();
                    std::string tag = "fcc_curves=\"" + fl.curves + "\" fcc_vstyle=\"" +
                                      fl.vstyles + "\"" +
                                      (fl.vectorMode ? " fcc_vector=\"1\"" : "");
                    editorRestoreLayerCurveAnchors(l.get(), tag);
                    l->maskTexDirty = true;
                    l->invalidateMaskDirtyRect();
                } else if (fl.fccType == "mask") {
                    // (#2750) 蒙版层=完整RGBA像素: 新版直接铺像素;
                    // 旧版文件只有eraseMask → 展开为RGB=0,A=强度
                    l->isMaskLayer = true;
                    if (hasPix) {
                        for (int y = dY0; y < dY1; y++) {
                            memcpy(l->pixels.data() + (size_t)y * ctx.canvasW * 4 + (size_t)dX0 * 4,
                                   fl.rgba.data() + ((size_t)(y - imOffY) * fl.w + (size_t)dX0) * 4,
                                   (size_t)(dX1 - dX0) * 4);
                        }
                        l->texDirty = true;
                    } else if (hasMask) {
                        for (int y = dY0; y < dY1; y++)
                            for (int x = dX0; x < dX1; x++) {
                                int sIdx = (y - imOffY) * fl.w + (x - imOffX);
                                int dIdx = y * ctx.canvasW + x;
                                uint8_t m = fl.eraseMask[sIdx];
                                uint8_t* d = &l->pixels[(size_t)dIdx * 4];
                                d[0]=0; d[1]=0; d[2]=0; d[3]=m;
                            }
                        l->texDirty = true;
                    }
                } else if ((fl.fccType == "curve" || fl.fccType == "curve-text") && hasMask) {
                    l->isCurveLayer = true;
                    l->isTextMask = (fl.fccType == "curve-text");
                    l->initEraseMask();
                    for (int y = dY0; y < dY1; y++)
                        for (int x = dX0; x < dX1; x++) {
                            int sIdx = (y - fl.offY) * fl.w + (x - fl.offX);
                            int dIdx = y * ctx.canvasW + x;
                            l->eraseMask[dIdx] = fl.eraseMask[sIdx];
                        }
                    l->maskTexDirty = true;
                    l->invalidateMaskDirtyRect();
                } else if (hasPix) {
                    for (int y = dY0; y < dY1; y++) {
                        memcpy(l->pixels.data() + (size_t)y * ctx.canvasW * 4 + (size_t)dX0 * 4,
                               fl.rgba.data() + ((size_t)(y - imOffY) * fl.w + (size_t)dX0) * 4,
                               (size_t)(dX1 - dX0) * 4);
                    }
                    l->texDirty = true;
                }
                // 保留fcp原始图层属性(可见性/锁定/透明度/动画帧属性)
                l->opacity = fl.opacity;
                l->visible = fl.visible;
                l->locked = fl.locked;
                l->isImported = true; // 导入层独立保留("合并图层"豁免)
                if (ctx.pageMode())
                    setLayerPage(ctx, l.get(), ctx.currentEditPage());   // (#14960) 导入层归宿当前页(名前缀同步)
                else
                    l->page = -1;
                // (#2749/#2746) 调色参数/范围链接/反相/图层身份随导入还原
                decodeAdjustAttr(fl.adjustStr, l->adjust);
                l->adjust.maskLinks = fl.maskLinks;
                if (isMaskOrCurve) l->inverted = fl.inverted;
                if (fl.layerId && !restoredIds.count(fl.layerId)) {
                    l->histId = fl.layerId;
                    restoredIds.insert(fl.layerId);
                    bumpLayerHistIdBase(fl.layerId);
                } else {
                    restoredIds.insert(l->histId);
                }
                // (#3052) 继承关系还原(histId同步还原故目标可解析; 快照对0=首sync
                // 重新初始化, 上游不在宿主文档→失联自动清继承)
                l->inheritId = fl.inheritId;
                if (fl.isAnimationFrame) {
                    l->isAnimationFrame = true;
                    l->frame = fl.animFrameIdx;   // (#2974) 帧归宿(导入后统一连续化)
                    l->frameDelay = (float)(fl.frameDurationSec > 0 ? fl.frameDurationSec : 0.1);
                    l->frameInterp = fl.frameInterp;
                    memcpy(l->frameSpline, fl.frameSpline, sizeof l->frameSpline);   // (#3067 F5)
                    l->frameRepeat = fl.frameRepeat;
                    l->frameAdditive = fl.frameAdditive;
                    // 导入帧级元数据条目(loadFcp已按fcc_anim_idx分发到层)
                    if (!fl.frameMetadata.empty())
                        l->frameMetadata = fl.frameMetadata;
                    anyAnim = true;
                }
                ctx.layers.insert(ctx.layers.begin() + insertBase + inserted, std::move(l));
                inserted++;
            }
            if (inserted > 0) {
                // (#2745) 插入后选中态复位为"单选首个导入层": 旧多选索引已因插入平移失效,
                // 保留会在导入后指向错误图层(复制/删除误命中旧选择)
                ctx.multiSelectIndices.clear();
                ctx.activeLayerIdx = insertBase; // 选中首个导入图层
                ctx.sanitizeSelection();
                // (#2974) 帧号连续化(导入帧段插入时间轴中部按栈序重编) + 当前帧=导入段
                if (anyAnim) {
                    ctx.renumberFrames();
                    if (ctx.layers[insertBase] && ctx.layers[insertBase]->frame >= 0)
                        ctx.setDisplayFrameExclusive(ctx.layers[insertBase]->frame);
                }
                if (anyAnim && !ctx.animMode) {
                    ctx.animMode = true; // 含动画帧层 → 开启动画模式
                    if (doc.anim.fps > 0) ctx.animFps = doc.anim.fps;
                }
                ctx.markDirty();
                notifyLayersChanged();
                pushHistorySnapshot();
                dbgPrint("[editor] import fcp layers: %s %d层 (anim=%d fps=%.1f)\n",
                         path.c_str(), inserted, anyAnim ? 1 : 0, ctx.animFps);
                return true;
            }
        }
        dbgPrint("[editor] import fcp layers failed: %s\n", path.c_str());
        return false;
    }

    // 动画格式：每帧作为一个图层
    bool isAnim = (ext == ".gif" || ext == ".webp" || ext == ".ani" || ext == ".ico" || ext == ".cur");
    if (isAnim) {
        std::vector<AnimFrameData> animFrames;
        if (decodeAnimatedFrames(path, animFrames) && !animFrames.empty()) {
            int insertBase = ctx.activeLayerIdx + 1;
            if (insertBase > (int)ctx.layers.size()) insertBase = (int)ctx.layers.size();
            bool singleFrame = (animFrames.size() == 1);
            for (size_t i = 0; i < animFrames.size(); i++) {
                auto& af = animFrames[i];
                std::string name;
                if (singleFrame) {
                    name = layerName;
                } else {
                    char nm[64];
                    snprintf(nm, sizeof(nm), "%s %s %02zu", layerName.c_str(), _("帧"), i + 1);
                    name = nm;
                }
                auto l = std::make_unique<Layer>(ctx.ensureUniqueName(name, -1), af.w, af.h);
                for (int y = 0; y < af.h; y++) {
                    const uint8_t* src = af.rgba.data() + (size_t)y * af.w * 4;
                    uint8_t* dst = l->pixels.data() + (size_t)y * af.w * 4;
                    memcpy(dst, src, (size_t)af.w * 4);
                }
                l->frameDelay = (float)af.delay;
                l->isAnimationFrame = true;
                l->frame = (int)i;   // (#2974) 帧归宿(插入后统一连续化)
                l->texDirty = true;
                l->isImported = true; // 导入层独立保留("合并图层"豁免)
                if (ctx.pageMode())
                    setLayerPage(ctx, l.get(), ctx.currentEditPage());   // (#14960) 导入层归宿当前页(名前缀同步)
                else
                    l->page = -1;
                // (#2974/#15184) 多帧动画导入: 层 visible 全部保持默认可见(用户单层
                // 状态), 编辑器"只显示首帧"由组级独显(setDisplayFrameExclusive→
                // groupHidden 其他帧组)实现; 播放/导出按动画标记全部参与
                ctx.layers.insert(ctx.layers.begin() + insertBase + (int)i, std::move(l));
            }
            // (#2745) 插入后选中态复位为"单选首个导入层"(同fcp导入), 防旧多选索引错位
            ctx.multiSelectIndices.clear();
            ctx.activeLayerIdx = insertBase; // 选中第一个新插入的图层
            ctx.sanitizeSelection();
            // (#2974) 帧号连续化(导入段插入时间轴中部, 重编按栈序) + 当前帧=导入段
            ctx.renumberFrames();
            if (ctx.layers[insertBase] && ctx.layers[insertBase]->frame >= 0)
                ctx.setDisplayFrameExclusive(ctx.layers[insertBase]->frame);
            // 多帧动画导入 → 自动开启动画模式(帧已标记isAnimationFrame)
            if (animFrames.size() > 1) {
                ctx.animMode = true;
                if (ctx.animFps <= 0) ctx.animFps = 12.0;
            }
            ctx.markDirty();
            notifyLayersChanged();
            pushHistorySnapshot();
            dbgPrint("[editor] import layers (animation): %s %zu frames (animMode=on)\n",
                     path.c_str(), animFrames.size());
            return true;
        }
        dbgPrint("[editor] animation decode failed, fallback: %s\n", path.c_str());
    }

    // 普通图片格式: maxDim=0 不降采样（导入图层保持原始分辨率）
    int maxDim = 0;
    watchdog::selfBudget(30000);  // 同步解码不可分片, 预算窗口
    PixelData pd = decodeFileDownsampled(path, maxDim);
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
        dbgPrint("[editor] import decode failed: %s\n", path.c_str());
        return false;
    }
    size_t expectedSize = (size_t)pd.w * pd.h * 4;
    if (pd.pixels->size() < expectedSize) {
        dbgPrint("[editor] import buffer mismatch: %s\n", path.c_str());
        return false;
    }
    auto l = std::make_unique<Layer>(ctx.ensureUniqueName(layerName, -1), pd.w, pd.h);
    memcpy(l->pixels.data(), pd.pixels->data(), expectedSize);
    l->texDirty = true;
    l->isImported = true; // 导入层独立保留("合并图层"豁免)
    if (ctx.animMode) {
        // (#2974) 动画模式: 导入层归当前帧组(帧内容); 无帧层时=首帧(用户在动画
        // 模式贴图即作画帧内容, 背景层需显式用"动画帧"开关移出)
        l->isAnimationFrame = true;
        l->frame = ctx.animFrameCur >= 0 ? ctx.animFrameCur : 0;
        if (ctx.animFrameCur < 0) ctx.animFrameCur = 0;
        ctx.renumberFrames();
    } else if (ctx.pageMode())
        setLayerPage(ctx, l.get(), ctx.currentEditPage());   // (#14960) 导入层归宿当前页(名前缀同步)
    else
        l->page = -1;
    int insertIdx = ctx.activeLayerIdx + 1;
    if (insertIdx > (int)ctx.layers.size()) insertIdx = (int)ctx.layers.size();
    ctx.layers.insert(ctx.layers.begin() + insertIdx, std::move(l));
    // (#2745) 插入后选中态复位为"单选新导入层"(旧多选索引已因插入平移失效)
    ctx.multiSelectIndices.clear();
    ctx.activeLayerIdx = insertIdx;
    ctx.sanitizeSelection();
    ctx.markDirty();
    notifyLayersChanged();
    pushHistorySnapshot();
    dbgPrint("[editor] import layer: %s %dx%d\n", path.c_str(), pd.w, pd.h);
    return true;
}

// ── 线程安全导入队列(主线程drain) ──
static std::mutex g_importQueueMtx;
static std::deque<std::string> g_importQueue;
void editorQueueImportPath(const std::string& path) {
    if (path.empty()) return;
    std::lock_guard<std::mutex> lk(g_importQueueMtx);
    g_importQueue.push_back(path);
}
void editorDrainImportQueue(int maxImports) {
    // 非编辑模式: 清空队列退出(上次会话残留/用户已退出)
    if (!g_ctx.active) {
        std::lock_guard<std::mutex> lk(g_importQueueMtx);
        if (!g_importQueue.empty()) {
            dbgPrint("[editor] import queue dropped: %zu path(s) (editor inactive)\n",
                     g_importQueue.size());
            g_importQueue.clear();
        }
        return;
    }
    for (int i = 0; i < maxImports; i++) {
        std::string path;
        {
            std::lock_guard<std::mutex> lk(g_importQueueMtx);
            if (g_importQueue.empty()) return;
            path = std::move(g_importQueue.front());
            g_importQueue.pop_front();
        }
        editorImportLayers(path); // 主线程: layers/snapshot操作无并发
    }
}

// ============================================================================
// 异步保存状态
// ============================================================================
struct AsyncSaveState {
    std::thread thread;
    std::atomic<float> progress{0.f};
    std::atomic<bool> active{false};
    std::atomic<bool> done{false};
    std::atomic<bool> success{false};
    std::atomic<unsigned long long> successCount{0};  // 成功保存累计(基线刷新时序解耦)
    std::mutex mtx;
    std::vector<ZipEntry> entries;
    std::string savePath;
    // (#15149) 另存为插件可写回格式(PDF 等)时的目标文件; savePath 仍=编辑工程
    // .fcc(数据载体)。空=本次保存无插件写回。
    std::string pluginTarget;
    // (#3001) 最近一次保存失败的诊断串(编码/封装失败原因; 成功=空)
    std::string lastError;
};
static AsyncSaveState g_asyncSave;

// 等待异步保存完成(由exitEditor调用)
static void waitForAsyncSave() {
    if (g_asyncSave.thread.joinable()) g_asyncSave.thread.join();
}

float editorGetSaveProgress() {
    if(g_asyncSave.done.load()) return 1.f;
    return g_asyncSave.progress.load();
}
bool editorIsSaving() {
    return g_asyncSave.active.load() && !g_asyncSave.done.load();
}
bool editorSaveSucceeded() {
    return g_asyncSave.done.load() && g_asyncSave.success.load();
}
// (#3001) 最近一次保存失败的诊断串(MP4/WebM 等编码/封装失败原因; 成功=空)
std::string editorLastSaveError() {
    std::lock_guard<std::mutex> lk(g_asyncSave.mtx);
    return g_asyncSave.lastError;
}
// 最近一次异步保存的目标路径(供保存完成后判定格式, 如fcp)
std::string editorLastSavePath() {
    std::lock_guard<std::mutex> lk(g_asyncSave.mtx);
    return g_asyncSave.savePath;
}
// (#15149) 最近一次异步保存的插件写回目标(另存为 PDF 等插件格式时非空)
std::string editorLastPluginWritebackTarget() {
    std::lock_guard<std::mutex> lk(g_asyncSave.mtx);
    return g_asyncSave.pluginTarget;
}
// 成功保存累计次数(退出检测解耦UI通知时序: 新成功保存→基线当场刷新)
unsigned long long editorSaveSuccessCount() {
    return g_asyncSave.successCount.load();
}

// (#2955) 保存成功后惰性源重映射(主线程每帧poll, renderEditorPanels调用):
// 异步 fcc 保存线程完成(done)后执行一次 — 重读新工程字节+按histId重映射
// 惰性层 lazySrc(新工程条目名), 后续惰性解压/透传继续有效。同步保存路径
// (editorSaveFcp)已在其内部直接调用 refreshLazySources。
void editorPollLazySourceRefresh() {
    auto& ctx = g_ctx;
    if (!ctx.projZip) return;   // 无惰性工程(普通文档)零开销
    static bool s_sawSaving = false;
    if (editorIsSaving()) { s_sawSaving = true; return; }
    if (!s_sawSaving) return;
    s_sawSaving = false;
    if (editorSaveSucceeded() && editorLastSaveWasFcp()) {
        std::string p = editorLastSavePath();
        if (!p.empty()) refreshLazySources(ctx, p);
    }
}

bool requestExitEditor() {
    // 异步保存进行中(如Ctrl+S保存fcp需webp压缩, 秒级)请求退出:
    // backupDirty尚未清(工作线程保存成功时才清) → 不可误判"有未保存变更"弹三按钮确认。
    // 进入"正在保存"等待对话框(进度+取消), 保存成功自动退出/失败留在编辑模式。
    if (editorIsSaving()) {        dbgPrint("[editor] #7431 保存进行中请求退出 → 等待保存完成(进度对话框)\n");
        editorBeginExitWaitSave();
        return true;
    }
    // 退出检测条件(任一满足即弹保存确认):
    //  1) 画布/图层有未保存变更(backupDirty) 或 元数据有未保存变更(metadataDirty)
    //  2) 目标文件(面板路径空则原始路径)在编辑期间被外部改变/删除(内容与基线不一致)
    // 弹窗前打印触发条件明细
    bool unsaved = editorHasUnsavedChanges();
    bool changed = editorTargetFileChanged();
    if (unsaved || changed) {
        dbgPrint("[editor#7431] 弹保存确认: unsaved=%d changed=%d backupDirty=%d metadataDirty=%d "
                 "saving=%d saveDone=%d saveOk=%d dirtyCnt=%llu src=%s panel=%s\n",
                 (int)unsaved, (int)changed, (int)g_ctx.backupDirty, (int)g_ctx.metadataDirty,
                 (int)editorIsSaving(), (int)g_asyncSave.done.load(), (int)g_asyncSave.success.load(),
                 g_ctx.dirtyCount,
                 g_ctx.sourceImagePath.c_str(), editorPanelSavePath().c_str());
        // 有未保存变更: 弹出保存确认对话框
        s_showSaveDialog = true;
        return true;
    }
    // 无变更: 直接退出, 不提示
    exitEditor();
    return true;
}

bool isEditorActive() { return g_ctx.active; }
bool editorLoadPending() {   // (#3036) 载入型密码框取消语义区分(renderer 收割)
    return g_ctx.active && !g_ctx.pendingImagePath.empty();
}
bool editorConsumesInput() { return g_ctx.active; }

// (#15140) 编辑器"活跃帧"判定(主循环 6515 建帧门): 任一为真 → renderFrame 每帧;
// 全假 = 静止 → 跳过建帧/渲染, 主循环降频到空转率(对齐看图静止语义)。
// 覆盖: 拖动/缩放平移动画、stratum/页缩略图/背景/保存/底图补齐在飞管线、呈现门控
// 未开(装配推进须帧)、待呈现的合成/纹理脏、列表手势(按压/惯性)、笔迹进行中、
// 鼠标移动(画笔光标环与面板 hover 需连续帧)。
// (#2983-R6) 缺项即"空闲休眠导致图片编辑区域不更新": 门控未开/底图补齐/合成脏时
// 跳帧 = poll 泵无人驱动、脏内容不上屏(旧版仅靠 0.5s 到期醒帧, 表现为数秒延迟)。
bool presentGateHolding();   // 定义在门控段(editorPresentGateReset 之后)

bool editorFrameNeeded() {
    auto& ctx = g_ctx;
    if (!ctx.active) return true;
    bool bDrag = g_viewer.isDragging || g_viewer.zoomAnimating || g_viewer.offsetAnimating;
    bool bPipeline = ctx.stratumReqHist != 0 || !ctx.stratumQueue.empty() ||
        ctx.pageThumbThread.joinable() || ctx.pageBgReqPage >= 0 ||
        editorIsSaving() || ctx.baseFullPending;
    bool bPending = presentGateHolding() || ctx.compositeDirty || !ctx.sceneValid;
    for (auto& l : ctx.layers)
        if (l && (l->texDirty || l->stratumTexDirty)) { bPending = true; break; }
    bool bGesture = editorGestureActive();
    bool bLive = false;
    for (auto& l : ctx.layers)
        if (l && l->vectorStrokeLive) { bLive = true; break; }
    bool bMouse = false;
    POINT pt;
    inputcore::cursor(&pt);  // (#3049) 统一光标真值(采样器同源)
    if (inputcore::cursorValid()) {
        static POINT s_lastPt = {LONG_MIN, LONG_MIN};
        if (pt.x != s_lastPt.x || pt.y != s_lastPt.y) {
            s_lastPt = pt;
            bMouse = true;
        }
    }
    return bDrag || bPipeline || bPending || bGesture || bLive || bMouse;
}

// 最近一次保存是否为fcc格式(按目标路径扩展名)
bool editorLastSaveWasFcp() {
    std::lock_guard<std::mutex> lk(g_asyncSave.mtx);
    auto& p = g_asyncSave.savePath;
    if (p.size() < 4) return false;
    char e0 = (char)tolower((unsigned char)p[p.size() - 4]);
    char e1 = (char)tolower((unsigned char)p[p.size() - 3]);
    char e2 = (char)tolower((unsigned char)p[p.size() - 2]);
    char e3 = (char)tolower((unsigned char)p[p.size() - 1]);
    return e0 == '.' && e1 == 'f' && e2 == 'c' && e3 == 'c';
}

// ============================================================================
// WebP保存模式: 0=自动 1=动画(图层作为帧) 2=合并(图层完全合并)
// ============================================================================
static int g_webpSaveMode = 0;
void editorSetWebpSaveMode(int mode) { g_webpSaveMode = mode; }
int editorGetWebpSaveMode() { return g_webpSaveMode; }



// ============================================================================
// FCC格式 (.fcc): 参照ora容器, 图层用webp压缩(q95带alpha), 嵌入.fcc.json元数据
// ============================================================================
// Layer* → FcpLayerInfo 快照（曲线锚点序列化与ORA一致）
// animSeqIdx: 动画帧图层在序列中的序号(-1=由调用方自己管理, 保留原值)
static void fillFcpLayerInfo(fcp::FcpLayerInfo& out, Layer* l, int animSeqIdx = -1) {
    if (!l) return;
    out.name = l->name;
    out.opacity = l->opacity;
    out.visible = l->visible;
    out.locked = l->locked;
    out.offX = (int)l->offsetX;
    out.offY = (int)l->offsetY;
    out.fccOffX = l->fccOffX;   // (#3046) offset偏移随层持久化(fcc_offX/fcc_offY)
    out.fccOffY = l->fccOffY;
    out.w = l->w;
    out.h = l->h;
    // (#3038) 图层加密槽/锁定态透传: 保存按槽加密该层条目; 锁定层经 lazySrc
    // 密文条目原样透传(序列引用层的 src 须保留条目名供 buildFcpEntries 识别)。
    out.encSlot = l->encSlot;
    out.encLocked = l->cryptoLocked;
    if (l->cryptoLocked && !l->lazySrc.empty()) out.src = l->lazySrc;
    // 动画帧属性 (动画模式)
    // (#15159-3风主令) 动画标记=渲染开关, 帧归宿独立持久化(标记关闭层保留分组归属)
    out.isAnimationFrame = l->isAnimationFrame;
    out.animFrameIdx = animSeqIdx;   // -1=公共背景层; >=0=帧组归属(与动画标记无关)
    out.frameDurationSec = l->frameDelay > 0 ? l->frameDelay : 0.1;
    out.frameInterp = l->frameInterp;
    // (#3067 F5) SMIL参数集持久化桥接
    memcpy(out.frameSpline, l->frameSpline, sizeof out.frameSpline);
    out.frameRepeat = l->frameRepeat;
    out.frameAdditive = l->frameAdditive;
    // 帧级元数据条目(动画帧图层专属; buildFcpEntries按animFrameIdx写manifest frame字段)
    if (l->isAnimationFrame && !l->frameMetadata.empty())
        out.frameMetadata = l->frameMetadata;
    if (l->isTextLayer) out.fccType = "text";            // (#2947) 文本层(优先于像素/curve判定)
    else if (l->isMaskLayer) out.fccType = "mask";
    else if (l->isCurveLayer && l->isTextMask) out.fccType = "curve-text";
    else if (l->isCurveLayer) out.fccType = "curve";
    else out.fccType = "normal";

    // (#2750) 蒙版图层=完整RGBA像素(强度=alpha); eraseMask仅线框图层持久化
    bool isCurveMask = l->isCurveLayer && l->hasEraseMask();
    if (isCurveMask) {
        out.eraseMask = l->eraseMask;
        // (#2820/#13999) 矢量图线框层同时持久化渲染像素(GPU矢量RT回读, 保存低频):
        // 供无GPU合成路径(缩略图/内嵌封面/合并导出)与老式回退使用
        if (l->isVectorLayer) {
            auto& actx = editorCtx();
            uint32_t rt = ensureLayerVectorTexture(*l, actx.canvasW, actx.canvasH);
            if (rt && render::g_backend && l->w > 0 && l->h > 0) {
                out.rgba.assign((size_t)l->w * l->h * 4, 0);
                render::g_backend->readbackTexture((render::TexHandle)rt,
                                                   out.rgba.data(), 0, 0, l->w, l->h);
            }
        }
    } else {
        if (l->pixels.size() >= (size_t)l->w * l->h * 4)
            out.rgba = l->pixels;
        else if (!l->lazySrc.empty()) {
            // (#2955) 惰性层透传: 图层数据未载入编辑器(多页工程非显示页) →
            // 源工程条目字节原样写入新工程(不重编码不丢数据)
            auto& actx = editorCtx();
            if (actx.projZip) {
                auto entries = zipReadEntries(actx.projZip->data(), actx.projZip->size());
                int fi = zipFindFile(entries, l->lazySrc);
                if (fi >= 0)
                    out.rawEntry = zipExtractFile(actx.projZip->data(),
                                                   actx.projZip->size(), entries[fi]);
            }
        }
    }
    // 调色参数随图层数据持久化(需求#2746): 未应用的参数写入fcc_adjust,
    // 加载/渲染识别并起效; "应用"按钮才把参数转化为像素直接变化
    out.adjustStr = encodeAdjustAttr(l->adjust);
    // (#2749) 图层身份 + 调色范围链接 + 线框/蒙版反相随图层数据持久化
    out.layerId = l->histId;
    out.inheritId = l->inheritId;   // (#3052) 继承目标(fcc_inherit; 0=不继承)
    out.adjustMaskStr = encodeMaskLinksAttr(l->adjust);
    out.inverted = l->inverted;
    // 曲线锚点序列化 (与ORA相同格式)
    if (l->isCurveLayer && !l->curveAnchors.empty()) {
        std::string cd, vs;
        for (size_t ci = 0; ci < l->curveAnchors.size(); ci++) {
            bool isRect = (ci < l->curveIsRect.size()) ? l->curveIsRect[ci] : false;
            bool isInverted = (ci < l->curveInverted.size()) ? l->curveInverted[ci] : false;
            bool isOpen = (ci < l->curveOpen.size()) && (l->curveOpen[ci] != 0);
            if (isRect) cd += "R:";
            if (isInverted) cd += "I:";
            if (isOpen) cd += "O:";   // (#2820/#13997) 非闭合曲线
            for (size_t ai = 0; ai < l->curveAnchors[ci].size(); ai++) {
                char cb[80];
                // (#14519) 压力≠1时写第3值(压感笔/喷枪叠加); 旧读器天然忽略
                float pr = l->curveAnchors[ci][ai].pressure;
                if (std::abs(pr - 1.f) > 0.001f)
                    snprintf(cb, sizeof(cb), "%s%.6f,%.6f,%.4f", (ci > 0 || ai > 0) ? ";" : "",
                             l->curveAnchors[ci][ai].x, l->curveAnchors[ci][ai].y, pr);
                else
                    snprintf(cb, sizeof(cb), "%s%.6f,%.6f", (ci > 0 || ai > 0) ? ";" : "",
                             l->curveAnchors[ci][ai].x, l->curveAnchors[ci][ai].y);
                cd += cb;
            }
            // (#2820) 每线框矢量样式(与曲线一一对应)
            fcp::FcpVectorStyle fv;
            if (ci < l->curveStyles.size()) {
                const auto& st = l->curveStyles[ci];
                // (#2830) 边线=画笔参数结构
                fv.size = st.size;
                fv.hardness = st.hardness;
                fv.opacity = st.opacity;
                fv.shape = st.shape;
                fv.fill = st.gradFill ? 1 : 0;
                memcpy(fv.line, st.color, 4);
                memcpy(fv.c1, st.gc1, 4);
                memcpy(fv.c2, st.gc2, 4);
                fv.p[0] = st.gx1; fv.p[1] = st.gy1; fv.p[2] = st.gx2; fv.p[3] = st.gy2;
                fv.mode = st.gradMode;   // (#2858) 渐变模式
                fv.prSz = st.prSz ? 1 : 0;   // (#14519) 压感调制
                fv.prOp = st.prOp ? 1 : 0;
                // (#3039) SVG旁路A4段对齐(FcpVectorStyle 12-25): 编辑层→.fcc
                // 持久化载体定稿, 与看图链 svgCacheViewerLayers 同格式
                fv.svg = st.svg;
                fv.sibling = st.sibling;
                fv.fillRule = st.fillRule; fv.cap = st.cap; fv.join = st.join;
                fv.paintOrder = st.paintOrder; fv.spread = st.spread; fv.miter = st.miter;
                fv.fx = st.fx; fv.fy = st.fy;
                fv.nstops = st.nstops < fcp::FcpVectorStyle::kMaxStops ? st.nstops
                                                                       : fcp::FcpVectorStyle::kMaxStops;
                memcpy(fv.stopPos, st.stopPos, sizeof fv.stopPos);
                memcpy(fv.stopCol, st.stopCol, sizeof fv.stopCol);
                fv.snstops = st.snstops < fcp::FcpVectorStyle::kMaxStops ? st.snstops
                                                                         : fcp::FcpVectorStyle::kMaxStops;
                memcpy(fv.sstopPos, st.sstopPos, sizeof fv.sstopPos);
                memcpy(fv.sstopCol, st.sstopCol, sizeof fv.sstopCol);
                memcpy(fv.sgx, st.sgx, sizeof fv.sgx);
                fv.smode = st.smode;
                fv.dashCount = st.dashCount; fv.dashOff = st.dashOff;
                memcpy(fv.dash, st.dash, sizeof fv.dash);
            }
            // fcc_vstyle位置配对漂移); token无逗号→旧版解析器静默跳过零破坏;
            // vstyle属性继续双写(旧版位置配对保持正确, 旧版重存亦不丢样式)
            if (!l->curveAnchors[ci].empty()) {
                cd += ";" + fcp::encodeVStyleToken(fv);
                // (#3039) D token: SVG源元素原文持久化(未编辑旁路; 锚点编辑
                // 置_dirty即清空, 见 Layer::svgBypassDirty) — 与看图链同格式
                if (ci < l->curveStyles.size() && l->curveStyles[ci].svg &&
                    !l->curveStyles[ci].srcXml.empty())
                    cd += ";" + fcp::encodeSvgSrcToken(l->curveStyles[ci].srcXml);
            }
            if (ci + 1 < l->curveAnchors.size()) cd += "|";
            if (ci > 0) vs += "|";
            vs += fcp::formatFccVStyle(fv);
        }
        out.curves = cd;
        // (#3042 S3) 文档级 SVG SMIL/CSS 动画表 T token 尾随(唯一矢量曲线层承载):
        // 全轨道含 shape 内嵌("#fccanim" 映射=本层曲线索引), 编辑过轨道输出
        // 重生成 SMIL — .fcc 往返与看图叠加共用同一权威动画表。
        if (!g_ctx.svgAnims.empty() && l->isVectorLayer) {
            std::string at = svganim::encodeAnimPayload(g_ctx.svgAnims);
            if (!at.empty()) out.curves += ";" + fcp::encodeSvgSrcToken(at, 'T');
        }
        out.vstyles = vs;
    }
    out.vectorMode = l->isVectorLayer;   // (#2820) 矢量图标记随图层数据持久化
    out.page = l->page;                  // (#2944) 页面归宿随图层数据持久化(fcc_page)
    // (#2944图像层) 摆放缩放/旋转 + 自有标记(基线 hash/基线摆放/原页矩阵/编辑标记)
    out.scaleX = l->scaleX;
    out.scaleY = l->scaleY;
    out.rotation = l->rotation;
    out.image = l->pdfImage;
    out.imgEdited = l->pdfImgEdited;
    out.imgHash = l->pdfImgHash;
    if (l->pdfImage) {
        char bbuf[128];
        snprintf(bbuf, sizeof bbuf, "%.2f,%.2f,%.6f,%.6f",
                 l->pdfImgBaseOffX, l->pdfImgBaseOffY,
                 l->pdfImgBaseScaleX, l->pdfImgBaseScaleY);
        out.imgBbox = bbuf;
    }
    out.imgMat = l->pdfImgMat;
    // (#2952 D3/R4) 对象层锚点持久化 fcc_objidx="csv"(矢量/图像层 — 重载后
    // 可见性/删除/编辑仍可翻译为背景删除集; 插件提取侧同源)
    if (!l->pdfObjIdx.empty()) {
        std::string csv;
        for (size_t i = 0; i < l->pdfObjIdx.size(); i++) {
            if (i) csv += ",";
            csv += std::to_string(l->pdfObjIdx[i]);
        }
        out.objIdx = std::move(csv);
    }
    out.objSegs = l->pdfObjSegs;   // (#2968) 合并curve层段表透传(丢失→写回降级整层重建)
    // (#2947文本层) 可编辑项序列化(fcc_textboxes, 与插件 pdf_text_format 逐字节
    // 同构); pixels=烘焙缓存走常规 rgba 持久化(重载时仍以 textItems 重烘焙)
    if (l->isTextLayer)
        out.textboxes = fccedit::encodeTextItemsAttr(l->textItems);
}


// (#2746) .fcc图层缓存同步: 按写入文件的图层状态(像素 + fcc_adjust参数数值)登记缓存。
// 看图侧GPU起效以此重算 — "应用"后像素已含效果且参数已清, 不再按旧参数重复叠加一次
static void editorSyncFcpLayerCacheFromInfos(const std::string& path, int canvasW, int canvasH,
                                             const std::vector<fcp::FcpLayerInfo>& infos) {
    std::vector<fcp::FcpLayerRaw> raws;
    raws.reserve(infos.size());
    for (const auto& info : infos) {
        fcp::FcpLayerRaw r;
        r.w = info.w; r.h = info.h;
        // (#3046) 有效摆放=x/y+fcc_off(与cacheFcpLayers同折算口径; 看图侧单偏移渲染)
        r.offX = info.offX + (int)std::lroundf(info.fccOffX);
        r.offY = info.offY + (int)std::lroundf(info.fccOffY);
        r.opacity = info.opacity; r.visible = info.visible;
        r.fccType = info.fccType; r.isAnimationFrame = info.isAnimationFrame;
        r.animFrameIdx = info.animFrameIdx;   // (#2974) 帧归宿(静态兜底显示=当前帧组口径一致)
        r.page = info.page;                   // (#15235) 页归宿(看图静态显示按当前页组过滤)
        if (info.rgba.size() >= (size_t)info.w * info.h * 4) r.rgba = info.rgba;
        r.adj = fcp::parseAdjustStr(info.adjustStr);
        // (#2749) 身份/范围链接/蒙版数据登记(看图侧范围合成一致起效)
        r.layerId = info.layerId;
        r.maskLinks = info.maskLinks;
        if (info.fccType == "mask" || info.fccType == "curve" || info.fccType == "curve-text")
            r.eraseMask = info.eraseMask;
        r.inverted = info.inverted;
        r.curves = info.curves;   // (#2778) 锚点串: 看图侧统一锚点实时光栅化
        r.vstyles = info.vstyles;         // (#2820) 矢量样式串
        r.vectorMode = info.vectorMode;   // (#2820) 矢量图标记
        // (#3085 F11 统一链) 帧参数登记(看图轻量装载复用编辑播放链)
        r.inheritId = info.inheritId;
        r.frameDurationSec = info.frameDurationSec;
        r.frameInterp = info.frameInterp;
        memcpy(r.frameSpline, info.frameSpline, sizeof r.frameSpline);
        r.frameRepeat = info.frameRepeat;
        r.frameAdditive = info.frameAdditive;
        raws.push_back(std::move(r));
    }
    // (#2957) 画布旋转/翻转标记随缓存登记(看图显示基线)
    fcp::FcpCanvasOrient co;
    co.rot = g_ctx.canvasRot;
    co.flipH = g_ctx.canvasFlipH;
    co.flipV = g_ctx.canvasFlipV;
    fcp::cacheFcpLayersRaw(path, canvasW, canvasH, std::move(raws), &co);
}

// 收集FCC元数据: 图片有效元数据(普通图=sidecar; #3036 .fcc源=容器".fcc.json"条目)
// fcp保存时嵌入容器元数据条目(.fcc.json) — 先刷新(含最新adjustData等)再读取,
// 保证嵌入的是当前会话最新数据
static std::string collectFcpMetadata() {
    auto& ctx = g_ctx;
    if (ctx.sourceImagePath.empty()) return "";
    return fcp::readEffectiveFccJson(ctx.sourceImagePath);
}

// ---- (#14960) 「插入的新页」锚点链: 工程 metadata 键 fcc_insert_pages ----
// 编码 "id:anchor,id:anchor..." (anchor=-1 → 追加末尾); 空表=不写键
static std::string editorEncodeInsertAnchors(const std::map<int,int>& m) {
    std::string s;
    for (auto& kv : m) {
        if (!s.empty()) s += ",";
        s += std::to_string(kv.first) + ":" + std::to_string(kv.second);
    }
    return s;
}
// 解码(容忍缺失/格式偏差; 未找到键则清空 out)
static void editorDecodeInsertAnchors(const std::string& meta, std::map<int,int>& out) {
    out.clear();
    auto k = meta.find("\"fcc_insert_pages\"");
    if (k == std::string::npos) return;
    auto c = meta.find(':', k + 18);
    if (c == std::string::npos) return;
    auto q1 = meta.find('"', c);
    if (q1 == std::string::npos) return;
    auto q2 = meta.find('"', q1 + 1);
    if (q2 == std::string::npos || q2 <= q1 + 1) return;
    std::string v = meta.substr(q1 + 1, q2 - q1 - 1);
    size_t p = 0;
    while (p < v.size()) {
        auto comma = v.find(',', p);
        std::string item = v.substr(p, comma == std::string::npos ? std::string::npos : comma - p);
        auto colon = item.find(':');
        if (colon != std::string::npos)
            out[std::atoi(item.c_str())] = std::atoi(item.c_str() + colon + 1);
        if (comma == std::string::npos) break;
        p = comma + 1;
    }
}
// JSON 对象串内增改字符串键(无对象→新建; 已有同名键整体替换)。仅用于本工程自有
// metadata 的少量扩展键, 与 compat::stampFcpMetadataFormatVersion 同风格字符串操作。
static std::string editorSetMetaStrKey(const std::string& meta, const char* key,
                                       const std::string& value) {
    std::string out = meta;
    auto lb = out.find('{');
    if (lb == std::string::npos) return "{\"" + std::string(key) + "\":\"" + value + "\"}";
    std::string pat = std::string("\"") + key + "\"";
    auto k = out.find(pat);
    if (k != std::string::npos) {
        auto c = out.find(':', k);
        auto rb = out.find('}', c);
        auto comma = out.find(',', c);
        size_t eraseFrom = k, eraseTo;
        if (comma == std::string::npos || (rb != std::string::npos && rb < comma)) {
            // 该键是对象最后一项 → 连其前面的逗号一起删
            auto prev = out.rfind(',', k);
            if (prev != std::string::npos && prev > lb) { eraseFrom = prev + 1; eraseTo = rb; }
            else eraseTo = rb;
        } else {
            eraseTo = comma + 1;   // 连分隔逗号一起删
        }
        out.erase(eraseFrom, eraseTo - eraseFrom);
    }
    lb = out.find('{');
    out.insert(lb + 1, "\"" + std::string(key) + "\":\"" + value + "\",");
    return out;
}

// FCC条目收集适配器: fcp::FcpOutEntry → editor::ZipEntry (复用writeZipFile)
static void fcpEntryToZip(fcp::FcpOutEntry entry, void* userData) {


    auto* entries = (std::vector<ZipEntry>*)userData;
    ZipEntry e;
    e.name = std::move(entry.name);
    e.data = std::move(entry.data);
    e.crc32_val = entry.crc32_val;
    entries->push_back(std::move(e));
}

// v47(#2938) 插件编辑源写回: 保存的 .fcc 工程内嵌 metadata 含
// fcc_edit_source 键(插件转换产出的工程) → 请求对应插件把编辑结果写回
// 原源文件(PDF 等)。宿主零插件格式知识 — 键不存在=普通工程零干预。
// 保存线程内调用: 插件内部自带串行锁(PDFium), PluginHost 只读容器安全。
static void editorPluginWritebackIfEditSource(const std::string& savedPath) {
    if (savedPath.size() < 5 ||
        _stricmp(savedPath.c_str() + savedPath.size() - 4, ".fcc") != 0)
        return;
    std::string meta = fcp::loadFcpMetadata(savedPath);   // 轻量: 只解ZIP条目
    if (meta.empty()) return;
    auto pos = meta.find("\"fcc_edit_source\"");
    if (pos == std::string::npos) return;
    auto colon = meta.find(':', pos);
    auto q1 = colon == std::string::npos ? std::string::npos : meta.find('\"', colon);
    auto q2 = q1 == std::string::npos ? std::string::npos : meta.find('\"', q1 + 1);
    if (q1 == std::string::npos || q2 == std::string::npos || q2 <= q1 + 1) return;
    std::string src = meta.substr(q1 + 1, q2 - q1 - 1);
    if (src.empty()) return;
    PluginHost::instance().saveBackToSource(src.c_str(), savedPath.c_str());
}

// ============================================================================
// P7 版本兼容: FCP 只读保护（写功能禁用）— docs/data-compatibility-refine.md §8
// 加载的 .fcc 格式版本高于本版(stack.xml fcc_version > kFcpFormatVersion)
// 时所有保存入口拒绝（含另存为 — 防止降级转写丢未来版本数据）。
// ============================================================================
static bool editorWriteBlockedByFcpVersion() {
    auto& ctx = g_ctx;
    if (!ctx.fcpReadOnly) return false;
    g_viewer.showToast(_("editor.fcp_newer_readonly"));
    dbgPrint("[editor] P7 只读保护: 拒绝保存 (fcc_version=%d > 本版 %d)\n",
             ctx.fcpFileVersion, compat::kFcpFormatVersion);
    return true;
}

// ============================================================================
// (#3038) 图层加密(#15382)面板动作 — 操作对象 = 当前选中图层集合
// 加密: 新建密钥槽(共享一条动画序列时整条序列条目一并加密); 解锁: 该槽密码
// 校验通过后解密补像素(数据仍受该槽保护, 保存重新按槽加密); 移除: 清槽标记。
// ============================================================================
namespace {
struct CryptoSeqCache {          // 序列条目一次解码多帧取用(避免逐层重解)
    std::vector<avifc::AnimFrame> frames;
    std::string name;
};

std::vector<Layer*> cryptoSelectedLayers(bool lockedOnly, bool unlockedOnly) {
    auto& ctx = g_ctx;
    std::vector<Layer*> out;
    for (int i : ctx.getSelectedIndices()) {
        if (i < 0 || i >= (int)ctx.layers.size() || !ctx.layers[i]) continue;
        Layer* l = ctx.layers[i].get();
        if (lockedOnly && !l->cryptoLocked) continue;
        if (unlockedOnly && (l->cryptoLocked || l->encSlot != 0)) continue;
        out.push_back(l);
    }
    return out;
}

// 锁定层解密补像素(fdata=工程字节, cache=序列缓存); false=解码/解密失败
bool cryptoFillOneLayer(const std::string& path, const std::vector<uint8_t>& fdata,
                        Layer* l, CryptoSeqCache& cache, std::string& err) {
    auto& ctx = g_ctx;
    if (!l || l->lazySrc.empty()) return false;
    auto entries = zipReadEntries(fdata.data(), fdata.size());
    int fi = zipFindFile(entries, l->lazySrc);
    if (fi < 0) { err = "工程条目不存在"; return false; }
    auto raw = zipExtractFile(fdata.data(), fdata.size(), entries[fi]);
    std::vector<uint8_t> plain;
    if (!fcp::crypto::plainEntryBytes(path, raw.data(), raw.size(), plain)) {
        err = "解密失败（需要密码）";
        return false;
    }
    const int cw = ctx.canvasW, ch = ctx.canvasH;
    if (l->isAnimationFrame) {
        if (cache.name != l->lazySrc) {
            cache.frames.clear();
            cache.name = l->lazySrc;
            if (!avifc::seqDecodeCached(plain.data(), plain.size(), cache.frames)) {
                std::vector<fcp::WebpAnimFrameLocal> wf;
                if (l->lazySrc == fcp::kAnimSeqEntry &&
                    fcp::decodeWebpAnimSequenceLocal(plain.data(), plain.size(), wf, 0)) {
                    cache.frames.resize(wf.size());
                    for (size_t wi = 0; wi < wf.size(); wi++) {
                        cache.frames[wi].rgba = std::move(wf[wi].rgba);
                        cache.frames[wi].w = wf[wi].w;
                        cache.frames[wi].h = wf[wi].h;
                        cache.frames[wi].durationSec = wf[wi].durationSec;
                    }
                } else {
                    std::string aerr;
                    if (avifc::decodeAnimFrames(plain.data(), plain.size(), cache.frames, &aerr))
                        avifc::seqCachePut(plain.data(), plain.size(), cache.frames);
                }
            }
        }
        int idx = l->frame;
        if (idx < 0 || idx >= (int)cache.frames.size()) { err = "动画帧解码失败"; return false; }
        auto& af = cache.frames[idx];
        std::fill(l->pixels.begin(), l->pixels.end(), 0);
        int copyW = std::min(af.w, cw), copyH = std::min(af.h, ch);
        for (int y = 0; y < copyH; y++)
            memcpy(l->pixels.data() + (size_t)y * cw * 4,
                   af.rgba.data() + (size_t)y * af.w * 4, (size_t)copyW * 4);
    } else {
        int lw = 0, lh = 0;
        std::vector<uint8_t> rgbaVec;
        int srcComp = 0;
        if (!fcp::decodeLayerRGBA(plain.data(), plain.size(), lw, lh, rgbaVec, &srcComp) ||
            lw <= 0 || lh <= 0) { err = "图层像素解码失败"; return false; }
        const uint8_t* rgba = rgbaVec.data();
        if (lw == cw && lh == ch) {
            memcpy(l->pixels.data(), rgba, (size_t)lw * lh * 4);
        } else {   // 条目尺寸≠画布: 按 offset 铺放(与载入口径一致)
            l->pixels.assign((size_t)cw * ch * 4, 0);
            const int ox = (int)l->offsetX, oy = (int)l->offsetY;
            int dstX0 = std::max(0, ox), dstY0 = std::max(0, oy);
            int dstX1 = std::min(cw, ox + lw), dstY1 = std::min(ch, oy + lh);
            int srcX0 = std::max(0, -ox), srcY0 = std::max(0, -oy);
            int cpW = dstX1 - dstX0, cpH = dstY1 - dstY0;
            for (int y = 0; y < cpH; y++)
                memcpy(l->pixels.data() + (size_t)(dstY0 + y) * cw * 4 + (size_t)dstX0 * 4,
                       rgba + (size_t)(srcY0 + y) * lw * 4 + (size_t)srcX0 * 4, (size_t)cpW * 4);
        }
    }
    l->cryptoLocked = false;
    l->lazySrc.clear();      // 像素已入内存: 保存按像素重建(再按槽加密)
    l->texDirty = true;
    return true;
}

// 未被任何图层引用的槽随移除动作清理(security.bin 槽表不残留)
void cryptoPruneUnusedSlots(const std::string& path) {
    fcp::crypto::DocSecurity sec;
    if (!fcp::crypto::getDocSecurity(path, sec)) return;
    std::set<int> used;
    for (auto& l : g_ctx.layers) if (l && l->encSlot > 0) used.insert(l->encSlot);
    std::vector<int> drop;
    for (auto& s : sec.slots) if (!used.count(s.id)) drop.push_back(s.id);
    for (int id : drop) fcp::crypto::removeSlotPassword(path, id);
}
}  // namespace

int editorCryptoEncryptSelected(const std::string& password, std::string& err) {
    auto& ctx = g_ctx;
    const std::string path = ctx.sourceImagePath;
    if (path.empty()) { err = "无工程文件"; return -1; }
    auto targets = cryptoSelectedLayers(false, true);
    if (targets.empty()) { err = "没有可加密的选中图层"; return -1; }
    int slot = -1;
    if (!fcp::crypto::setSlotPassword(path, -1, password, err, &slot)) return -1;
    bool animSeq = false;
    for (Layer* l : targets) { l->encSlot = slot; if (l->isAnimationFrame) animSeq = true; }
    ctx.backupDirty = true;   // 加密设定: 忽略只读门控直接置脏(保存按槽加密条目)
    dbgPrint("[editor] (#3038) 图层加密: slot=%d layers=%zu animSeq=%d\n",
             slot, targets.size(), (int)animSeq);
    return slot;
}

bool editorCryptoUnlockSelected(const std::string& password, std::string& err) {
    auto& ctx = g_ctx;
    const std::string path = ctx.sourceImagePath;
    if (path.empty()) { err = "无工程文件"; return false; }
    auto targets = cryptoSelectedLayers(true, false);
    if (targets.empty()) { err = "选中的图层未加密"; return false; }
    int slot = targets.front()->encSlot;
    if (!fcp::crypto::unlockPassword(path, password, slot, err)) return false;  // 同步派生≈0.3s
    auto fdata = readFileBytes(path);
    if (fdata.empty()) { err = "读取工程文件失败"; return false; }
    CryptoSeqCache cache;
    int done = 0;
    for (Layer* l : targets) {
        if (l->encSlot != slot) continue;      // 本次只处理该槽的层
        if (cryptoFillOneLayer(path, fdata, l, cache, err)) done++;
    }
    if (!done) { if (err.empty()) err = "解锁失败（像素解密未成功）"; return false; }
    ctx.compositeDirty = true;
    notifyLayersChanged();
    dbgPrint("[editor] (#3038) 图层解锁: slot=%d layers=%d\n", slot, done);
    return true;
}

bool editorCryptoRemoveSelected(std::string& err) {
    auto& ctx = g_ctx;
    const std::string path = ctx.sourceImagePath;
    if (path.empty()) { err = "无工程文件"; return false; }
    auto targets = cryptoSelectedLayers(false, false);
    if (targets.empty()) { err = "没有选中图层"; return false; }
    std::vector<uint8_t> fdata;
    CryptoSeqCache cache;
    for (Layer* l : targets) {
        if (l->cryptoLocked) {   // 锁定层先解出像素(该槽密钥须已在会话)
            if (!fcp::crypto::isSlotUnlocked(path, l->encSlot)) {
                err = "需要先解锁（输入密码）";
                return false;
            }
            if (fdata.empty()) fdata = readFileBytes(path);
            if (fdata.empty()) { err = "读取工程文件失败"; return false; }
            if (!cryptoFillOneLayer(path, fdata, l, cache, err)) return false;
        }
        l->encSlot = 0;
    }
    cryptoPruneUnusedSlots(path);
    ctx.backupDirty = true;      // 槽表变更须落盘(security.bin随保存重写)
    ctx.compositeDirty = true;
    dbgPrint("[editor] (#3038) 移除图层加密: layers=%zu\n", targets.size());
    return true;
}

// 选中集合的加密状态摘要(面板显示/按钮可用性): 
// 0=无选中/全未加密, 1=有未加密层, 2=有锁定层, 3=两者都有
int editorCryptoSelectionState() {
    auto targets = cryptoSelectedLayers(false, false);
    bool anyPlain = false, anyLocked = false;
    for (Layer* l : targets) {
        if (l->cryptoLocked) anyLocked = true;
        else if (l->encSlot > 0) {}   // 已加密且已解锁
        else anyPlain = true;
    }
    if (anyLocked && anyPlain) return 3;
    if (anyLocked) return 2;
    if (anyPlain) return 1;
    return 0;
}

// 保存为FCC格式（同步版本, 与editorSaveOpenRaster对应）
// pluginWriteback=false: 跳过"工程→原源文件"自动写回(#15149 另存为插件格式时由
// 调用方指定写回目标, 避免改动原文档)
static bool editorSaveFcp(const std::string& path, bool pluginWriteback = true) {
    auto& ctx = g_ctx;
    if (ctx.canvasW <= 0) return false;
    if (ctx.fcpReadOnly) { // 深度防御：入口守卫之外的兜底（新调用方不可绕过）
        dbgPrint("[editor] P7 只读保护: editorSaveFcp 拒绝 %s (fcc_version=%d)\n",
                 path.c_str(), ctx.fcpFileVersion);
        return false;
    }
    if (ctx.readOnlyMode) {   // (#3038) 密码只读模式: 一切保存拒绝(取消只读需主密码)
        dbgPrint("[editor] (#3038) 只读模式: editorSaveFcp 拒绝 %s\n", path.c_str());
        g_viewer.showToast(_("此文件处于只读模式（修改需先取消只读）"));
        return false;
    }
    std::vector<fcp::FcpLayerInfo> fl;
    fl.reserve(ctx.layers.size());
    // (#2974) 帧号连续化(帧组=同frame层集合, 栈序段重编; 编辑期残留自愈) —
    // fcc_anim_idx=帧号(帧组归属), buildFcpEntries按帧组打包
    if (ctx.animMode) ctx.renumberFrames();
    for (auto& l : ctx.layers) {
        fcp::FcpLayerInfo info;
        // (#15159-3风主令) 帧归宿传递不设动画标记门槛: 标记关闭层保留分组归属(重载恢复)
        fillFcpLayerInfo(info, l.get(), l && l->frame >= 0 ? l->frame : -1);
        fl.push_back(std::move(info));
    }
    releaseNonDisplayLayers(ctx);   // (#2944) 快照完成: 非显示层的矢量RT/mask副本即弃
    std::string meta = collectFcpMetadata();
    // (#14960) 「插入的新页」锚点链随工程 metadata 持久化(写回据此按位插页)
    if (ctx.pageMode() && !ctx.insertedAnchors.empty())
        meta = editorSetMetaStrKey(meta, "fcc_insert_pages",
                                   editorEncodeInsertAnchors(ctx.insertedAnchors));
    // (#3036) 撤销/重做历史条目随工程重建携带 — 工程zip全量重建, 容器内
    // ".fcc.history.json"条目不带上即丢失
    std::string hist;
    if (fcp::isFccPath(path))
        hist = fcp::loadFcpHistory(path);
    fcp::FcpAnimSettings anim;
    anim.enabled = ctx.animMode;
    anim.fps = ctx.animFps > 0 ? ctx.animFps : 12.0;
    anim.interpolation = ctx.animGlobalInterp;
    std::vector<ZipEntry> entries;
    // (#2957) 画布旋转/翻转标记(文档级, 全页统一)写stack.xml <image>根属性
    fcp::FcpCanvasOrient canvasOrient;
    canvasOrient.rot = ctx.canvasRot;
    canvasOrient.flipH = ctx.canvasFlipH;
    canvasOrient.flipV = ctx.canvasFlipV;
    // (#3038) 加密: 会话安全头按工程路径取(另存为时目标路径可能无会话),
    // 无主密钥的 fullEnc 档 buildFcpEntries 会拒绝(保存前必须先解锁)。
    std::string keyPath = ctx.sourceImagePath.empty() ? path : ctx.sourceImagePath;
    fcp::crypto::DocSecurity sec;
    const fcp::crypto::DocSecurity* secPtr = nullptr;
    if (fcp::crypto::getDocSecurity(keyPath, sec)) secPtr = &sec;
    // (#3038) 保存前置校验: 加密已启用但对应槽密钥缺失 → 弹密码框并放弃本次保存
    // (解锁后由保存按钮/退出保存流程重试, 绝不静默写出明文)
    if (secPtr) {
        uint8_t ck[fcp::crypto::kKeyLen];
        if (secPtr->fullEnc && !fcp::crypto::sessionKeyFor(keyPath, 0, ck)) {
            fcpui::openPwdDialog(keyPath, _("打开加密的fcc工程"), 0, fcpui::PwdMode::Unlock);
            g_viewer.showToast(_("请输入密码以保存加密内容"));
            return false;
        }
        for (auto& l : ctx.layers) {
            if (l && l->encSlot > 0 && !fcp::crypto::sessionKeyFor(keyPath, l->encSlot, ck)) {
                fcpui::openPwdDialog(keyPath, _("解锁图层加密"), l->encSlot, fcpui::PwdMode::Unlock);
                g_viewer.showToast(_("请输入图层密码以保存"));
                return false;
            }
        }
    }
    if (!fcp::buildFcpEntries(ctx.canvasW, ctx.canvasH, fl, meta, fcpEntryToZip, &entries,
                                ctx.globalQuality, nullptr, nullptr, &anim,
                                ctx.metadataItems,   // 用户元数据条目(文本/二进制/音频)
                                ctx.frameQuality,    // 动画帧序列质量
                                &canvasOrient,       // 画布旋转/翻转标记
                                hist,                // (#3036) 历史条目携带
                                secPtr, keyPath))    // (#3038) 加密策略+槽密钥会话
        return false;
    // (#3058) 与后台.fcc元数据落盘串行(路径写互斥)
    std::shared_ptr<std::mutex> fcpWm = fcp::fcpWriteMutexFor(path);
    std::lock_guard<std::mutex> fcpWl(*fcpWm);
    bool ok = writeZipFile(path, entries);
    // (#3038) 保存成功: 磁盘安全头与会话对齐(pending清); 另存为转移密钥
    if (ok) {
        fcp::crypto::markSaved(keyPath);   // 磁盘安全头与会话对齐(pending清)
        if (path != keyPath) fcp::crypto::transferSession(keyPath, path);   // 另存为免重输密码
    }
    // (#2746) 写入成功即同步看图侧图层起效数据(像素+参数数值), 防旧参数重复叠加
    if (ok) editorSyncFcpLayerCacheFromInfos(path, ctx.canvasW, ctx.canvasH, fl);
    // v47(#2938) 插件编辑源工程 → 写回原源文件
    if (ok && pluginWriteback) editorPluginWritebackIfEditSource(path);
    // (#2955) 保存成功: 惰性层 lazySrc 指向新工程条目名, 重读字节+重映射
    if (ok) refreshLazySources(ctx, path);
    // (#2974) 帧缩略图失效(帧画面可能变化, 视口内帧行自动重渲)
    if (ok) invalidateFrameThumbs(ctx);
    return ok;
}

// ---------------------------------------------------------------------------
// (#15149) 另存为插件可写回源格式(PDF 等, PluginHost::editProviderFormats)。
// 工程本身是 .fcc(编辑数据的唯一载体), 插件格式只是"文档视图": 落盘顺序 =
// ①工程 .fcc 保存(pluginWriteback=false, 不动原文档) → ②插件派生工程且目标≠编辑
// 源文档时先复制源文档到目标(未编辑页/原始对象原样保留) → ③插件按工程在目标上写回。
// (#15332) 原生工程(非插件文档派生, 无 fcc_edit_source)同样可另存为插件格式:
// 无底本可复制, 由插件按工程(图层页归宿 fcc_page + 画布尺寸)新建目标文档 —
// 宿主零格式知识, 是否"新建"完全由插件从工程 metadata 判定。
// ---------------------------------------------------------------------------

// 工程对应的插件源文档路径(空=普通工程, 无插件格式可写回)
static std::string editorPluginSourceDoc(const std::string& projPath) {
    if (!g_ctx.pdfEditSource.empty()) return g_ctx.pdfEditSource;
    if (projPath.size() < 5 ||
        _stricmp(projPath.c_str() + projPath.size() - 4, ".fcc") != 0) return "";
    std::string meta = fcp::loadFcpMetadata(projPath);   // 轻量: 只解ZIP条目
    auto pos = meta.find("\"fcc_edit_source\"");
    if (pos == std::string::npos) return "";
    auto colon = meta.find(':', pos);
    auto q1 = colon == std::string::npos ? std::string::npos : meta.find('\"', colon);
    auto q2 = q1 == std::string::npos ? std::string::npos : meta.find('\"', q1 + 1);
    if (q1 == std::string::npos || q2 == std::string::npos || q2 <= q1 + 1) return "";
    return meta.substr(q1 + 1, q2 - q1 - 1);
}

// 工程写回目标插件格式文件(有编辑源文档时复制底本 + save_back_to_source;
// #15332 无源文档的原生工程 = 不复制, 插件按工程新建目标文档)。
// 保存线程内调用安全(插件自带串行锁, PluginHost 容器只读)。
// errOut: 失败诊断(#3001 口径, 供"保存失败: <原因>" toast)。
static bool editorPluginWritebackToTarget(const std::string& targetPath,
                                          const std::string& projPath,
                                          std::string* errOut = nullptr) {
    std::string base = editorPluginSourceDoc(projPath);
    if (targetPath.empty() || projPath.empty()) return false;
    // 路径同一化(#2983-R7 同口径): metadata/插件产出的 base 常为 '/' 且大小写不同,
    // 原样比较必失配 → 目标被当成"另一路径"再把底本复制到自己(copy_file 同源同目标
    // 报错) → 同一目标重复另存失败。
    auto normPath = [](std::string s) {
        for (auto& c : s) { c = (char)tolower((unsigned char)c); if (c == '\\') c = '/'; }
        return s;
    };
    bool sameFile = false;
    if (!base.empty() && normPath(base) == normPath(targetPath)) sameFile = true;
    if (!sameFile && !base.empty()) {
        std::error_code ecEq;
        if (fs::equivalent(utf8ToPath(base), utf8ToPath(targetPath), ecEq)) sameFile = true;
    }
    if (!base.empty() && !sameFile) {
        // 另存为不同路径: 以原文档为底本(未编辑页字节级保留), 再写回编辑页
        std::error_code ec;
        fs::copy_file(utf8ToPath(base), utf8ToPath(targetPath),
                      fs::copy_options::overwrite_existing, ec);
        if (ec) {
            dbgPrint("[editor] #15149 底本复制失败 %s→%s: %s\n",
                     base.c_str(), targetPath.c_str(), ec.message().c_str());
            if (errOut) *errOut = "copy base failed: " + ec.message();
            return false;
        }
    }
    bool ok = PluginHost::instance().saveBackToSource(targetPath.c_str(),
                                                      projPath.c_str());
    if (!ok && errOut)
        *errOut = "插件写回失败: " + targetPath;   // 详情见插件 [pdf-bridge] 日志
    if (ok) editorRefreshThumbnail(targetPath);   // 文件已被插件改写 → 重建缩略图
    return ok;
}

// 路径扩展名是否插件可写回源格式(小写不带点入参)
static bool editorExtIsPluginProvider(const std::string& ext) {
    return !ext.empty() && PluginHost::instance().isEditProviderExt(ext);
}

// 同步"另存为插件格式"(editorSave/editorSaveToPath 分发用)
// (#15332) 不再要求工程为插件文档派生: 原生工程由插件按工程新建目标文档。
static bool editorSavePluginFormat(const std::string& targetPath) {
    // 工程路径: 编辑工程(.fcc)优先; 无工程(新建画布/非fcc源)→目标同名 .fcc
    std::string proj = g_ctx.sourceImagePath;
    if (proj.size() < 5 ||
        _stricmp(proj.c_str() + proj.size() - 4, ".fcc") != 0)
        proj = targetPath + ".fcc";
    if (!editorSaveFcp(proj, /*pluginWriteback=*/false)) return false;
    std::string err;
    if (!editorPluginWritebackToTarget(targetPath, proj, &err)) {
        dbgPrint("[editor] #15332 另存为插件格式失败 %s: %s\n",
                 targetPath.c_str(), err.c_str());
        return false;
    }
    return true;
}

// (#2957) 前向声明: 烘焙函数定义在下方(5651/5702), ORA/合并导出路径先引用
static void editorBakeCanvasOrient(std::vector<uint8_t>& rgba, int& w, int& h,
                                   int rot, bool flipH, bool flipV);
static void editorBakeNormPoint(float& nx, float& ny, int rot, bool flipH, bool flipV);

// 保存为OpenRaster(.ora)多层格式
static bool editorSaveOpenRaster(const std::string& path) {
    auto& ctx = g_ctx;
    if (ctx.canvasW <= 0) return false;
    // (#2955) ORA 无透传机制(逐层PNG重编码) → 惰性层先全部解压(数据完整性)
    if (ctx.pageMode() && ctx.projZip)
        for (int pg = 0; pg < ctx.pdfSourcePages + 64; pg++)
            if (ctx.lazyLoadPagePixels(pg) == 0 && pg >= ctx.pdfSourcePages) break;
    // (#2957) ORA标准不支持画布旋转/翻转标记 → 全层烘焙(像素+层位置重锚+
    // 矢量锚点/文本框归一化坐标变换); 变换只作用于导出副本, 内存数据不动
    const bool bakeO = !ctx.canvasOrientIsDefault();
    const int oCW = bakeO ? (ctx.edViewRotated90() ? ctx.canvasH : ctx.canvasW)
                          : ctx.canvasW;
    const int oCH = bakeO ? (ctx.edViewRotated90() ? ctx.canvasW : ctx.canvasH)
                          : ctx.canvasH;
    // 层位置重锚: 画布坐标连续变换(out=R∘F, 画布w×h→oCW×oCH):
    //   flipH: (x,y)→(w-x-w',y); flipV: (x,y)→(x,h-y-h'); 尺寸不变
    //   90°: 层w'×h'=h×w, (x,y)→(-y,x);  180°: 尺寸不变, (x,y)→(-x,-y)
    auto bakeLayerOrigin = [&](float x, float y, float w, float h,
                               float& ox, float& oy, float& ow, float& oh) {
        ox = x; oy = y; ow = w; oh = h;
        if (!bakeO) return;
        if (ctx.canvasFlipH) ox = (float)ctx.canvasW - ox - ow;
        if (ctx.canvasFlipV) oy = (float)ctx.canvasH - oy - oh;
        switch (ctx.canvasRot) {
            case 90:  { float nx = -oy, ny = ox; ox = nx; oy = ny; std::swap(ow, oh); break; }
            case 180: { ox = -ox; oy = -oy; break; }
            case 270: { float nx = oy, ny = -ox; ox = nx; oy = ny; std::swap(ow, oh); break; }
            default: break;
        }
    };
    // 设置最大PNG压缩级别
    stbi_write_png_compression_level = 9;
    std::vector<ZipEntry> entries;
    // mimetype (必须第一个)
    { std::string mt = "image/openraster"; ZipEntry e; e.name="mimetype"; e.data.assign(mt.begin(),mt.end()); e.crc32_val=computeCRC32(e.data.data(),e.data.size()); entries.push_back(e); }
    // 各层PNG + stack.xml
    std::string stackXml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    stackXml += "<image w=\"" + std::to_string(oCW) + "\" h=\"" + std::to_string(oCH) + "\">\n  <stack>\n";
    for (size_t i = 0; i < ctx.layers.size(); i++) {
        Layer* l = ctx.layers[i].get();
        if (!l) continue;
        int outLen = 0;
        unsigned char* pngData = nullptr;
        // (#2957) 烘焙副本: 像素/蒙版变换到导出几何(层自身坐标系旋转/翻转)
        std::vector<uint8_t> bakeBuf;
        int bakeW = l->w, bakeH = l->h;
        // 线框图层: 将eraseMask转为RGBA (R=0,G=0,B=0,A=eraseMask值)
        // 用RGBA而非灰度: 解码时stbi_load(4通道)直接得到正确的alpha=擦除强度
        // (#2750) 蒙版图层=完整RGBA像素, 直接写pixels PNG
        if (l->isCurveLayer && l->hasEraseMask()) {
            static thread_local std::vector<uint8_t> maskRGBA;
            maskRGBA.resize((size_t)l->w * l->h * 4);
            for (size_t mi = 0; mi < (size_t)l->w * l->h; mi++) {
                maskRGBA[mi*4+0] = 0;
                maskRGBA[mi*4+1] = 0;
                maskRGBA[mi*4+2] = 0;
                maskRGBA[mi*4+3] = l->eraseMask[mi];
            }
            bakeBuf = std::move(maskRGBA);
        } else {
            if (l->pixels.empty()) continue;
            bakeBuf = l->pixels;
        }
        if (bakeO) {
            // (#2955) 惰性层已解压(pixels非空); 90°时层像素尺寸互换
            int bw = l->w, bh = l->h;
            editorBakeCanvasOrient(bakeBuf, bw, bh, ctx.canvasRot,
                                    ctx.canvasFlipH, ctx.canvasFlipV);
            bakeW = bw; bakeH = bh;
        }
        pngData = stbi_write_png_to_mem(bakeBuf.data(), bakeW*4, bakeW, bakeH, 4, &outLen);
        if (!pngData) continue;
        std::string layerFile = "data/layer" + std::to_string(i) + ".png";
        { ZipEntry e; e.name=layerFile; e.data.assign(pngData,pngData+outLen); e.crc32_val=computeCRC32(e.data.data(),e.data.size()); entries.push_back(e); }
        free(pngData);
        // 层位置重锚(#2957): 导出坐标系(bake后的画布/层几何)
        // (#3046) ORA互操格式不识别fcc_off属性 → 有效偏移(effOff含平移)烘焙进x/y,
        // 与各层PNG像素/合成图所见一致(第三方工具直读正确摆放)
        float loX, loY, lw, lh;
        bakeLayerOrigin((float)l->effOffX(), (float)l->effOffY(), (float)bakeW, (float)bakeH,
                        loX, loY, lw, lh);
        // (#2957) 矢量锚点/文本框导出副本: 归一化坐标变换(内存数据不动)
        std::vector<std::vector<Layer::CurvePt>> bakeAnchors;
        if (bakeO && l->isCurveLayer && !l->curveAnchors.empty()) {
            bakeAnchors = l->curveAnchors;
            for (auto& c : bakeAnchors)
                for (auto& pt : c)
                    editorBakeNormPoint(pt.x, pt.y, ctx.canvasRot,
                                        ctx.canvasFlipH, ctx.canvasFlipV);
        }
        std::vector<fccedit::TextItem> bakeTexts;
        if (bakeO && l->isTextLayer && !l->textItems.empty()) {
            bakeTexts = l->textItems;
            for (auto& ti : bakeTexts) {
                // 文本框(x,y,w,h归一化): 4角变换取AABB(字号=画布像素不变)
                float x0 = ti.x, y0 = ti.y, x1 = ti.x + ti.w, y1 = ti.y + ti.h;
                editorBakeNormPoint(x0, y0, ctx.canvasRot, ctx.canvasFlipH, ctx.canvasFlipV);
                editorBakeNormPoint(x1, y1, ctx.canvasRot, ctx.canvasFlipH, ctx.canvasFlipV);
                ti.x = std::min(x0, x1); ti.y = std::min(y0, y1);
                ti.w = std::abs(x1 - x0);  ti.h = std::abs(y1 - y0);
            }
        }
        // 在stack.xml中标记图层类型
        std::string layerName = l->name;
        std::string layerType = "normal";
        if (l->isTextLayer) layerType = "text";            // (#2947) 文本层
        else if (l->isMaskLayer) layerType = "mask";
        else if (l->isCurveLayer && l->isTextMask) layerType = "curve-text";
        else if (l->isCurveLayer) layerType = "curve";
        stackXml += "    <layer src=\"" + layerFile + "\" name=\"" + layerName + "\"";
        stackXml += " fcc_type=\"" + layerType + "\"";
        if (l->isTextLayer)                                // (#2947) 可编辑项串
            stackXml += " fcc_textboxes=\"" + fccedit::encodeTextItemsAttr(
                bakeTexts.empty() ? l->textItems : bakeTexts) + "\"";
        if (!l->visible) stackXml += " visibility=\"hidden\"";
        stackXml += std::string(" fcc_locked=\"") + (l->locked ? "1" : "0") + "\"";
        // (#2749) 图层稳定身份(histId): 调色范围链接的锚点
        stackXml += std::string(" fcc_layer_id=\"") + std::to_string(l->histId) + "\"";
        if (l->inverted) stackXml += " fcc_mask_invert=\"1\"";   // (#2749) 线框/蒙版层反相
        // 调色参数随图层元数据持久化 (需求#2746) + 范围链接 (#2749)
        {
            std::string adjStr = encodeAdjustAttr(l->adjust);
            if (!adjStr.empty()) stackXml += " fcc_adjust=\"" + adjStr + "\"";
            std::string maskStr = encodeMaskLinksAttr(l->adjust);
            if (!maskStr.empty()) stackXml += " fcc_adjust_mask=\"" + maskStr + "\"";
        }
        // curve图层的锚点数据
        const auto& outAnchors = bakeAnchors.empty() ? l->curveAnchors : bakeAnchors;
        if (l->isCurveLayer && !outAnchors.empty()) {
            stackXml += " fcc_curves=\"";
            for (size_t ci = 0; ci < outAnchors.size(); ci++) {
                // 矩形线框曲线加 "R:" 前缀, 反相曲线加 "I:" 前缀
                bool isRect = (ci < l->curveIsRect.size()) ? l->curveIsRect[ci] : false;
                bool isInverted = (ci < l->curveInverted.size()) ? l->curveInverted[ci] : false;
                if (isRect) stackXml += "R:";
                if (isInverted) stackXml += "I:";
                for (size_t ai = 0; ai < outAnchors[ci].size(); ai++) {
                    char cb[80];
                    // (#14519) 压力≠1时写第3值(压感笔/喷枪叠加); 旧读器天然忽略
                    // (#2944) %.9g: float 十进制无损往返 — %.6f 对边界值(如 x=.895)
                    // 舍入改变还原方向 → PDF 写回页签名量化翻边界 → 未编辑页误重写
                    float pr = outAnchors[ci][ai].pressure;
                    if (std::abs(pr - 1.f) > 0.001f)
                        snprintf(cb,sizeof(cb),"%s%.9g,%.9g,%.9g", (ci>0||ai>0)?";":"",
                                 outAnchors[ci][ai].x, outAnchors[ci][ai].y, pr);
                    else
                        snprintf(cb,sizeof(cb),"%s%.9g,%.9g", (ci>0||ai>0)?";":"",
                                 outAnchors[ci][ai].x, outAnchors[ci][ai].y);
                    stackXml += cb;
                }
                if (ci + 1 < outAnchors.size()) stackXml += "|"; // 曲线间分隔
            }
            stackXml += "\"";
        }
        char buf[128];
        snprintf(buf,sizeof(buf)," opacity=\"%.2f\" x=\"%d\" y=\"%d\"/>\n",
                 l->opacity, (int)std::lround(loX), (int)std::lround(loY));
        stackXml += buf;
    }
    stackXml += "  </stack>\n</image>\n";
    { ZipEntry e; e.name="stack.xml"; e.data.assign(stackXml.begin(),stackXml.end()); e.crc32_val=computeCRC32(e.data.data(),e.data.size()); entries.push_back(e); }
    // 合成全画布图像 (复用于缩略图, 不再单独保存mergedimage.png以减小体积)
    std::vector<uint8_t> merged((size_t)ctx.canvasW*ctx.canvasH*4, 0);
    compositeLayers(ctx.layers, ctx.canvasW, ctx.canvasH, merged.data());
    releaseNonDisplayLayers(ctx);   // (#2944) 全层合成(缩略图复用)后释放非显示层RT
    int mW = ctx.canvasW, mH = ctx.canvasH;
    if (bakeO) editorBakeCanvasOrient(merged, mW, mH, ctx.canvasRot,
                                       ctx.canvasFlipH, ctx.canvasFlipV);   // (#2957)
    // thumbnail (从merged缩放, 复用已合成数据)
    { int tw=mW,th=mH; if(tw>256||th>256){float s=256.f/std::max(tw,th);tw=(int)(tw*s);th=(int)(th*s);}
      std::vector<uint8_t> thumb((size_t)tw*th*4,0);
      for(int y=0;y<th;y++){int sy=y*mH/th;for(int x=0;x<tw;x++){int sx=x*mW/tw;memcpy(thumb.data()+(y*tw+x)*4,merged.data()+(sy*mW+sx)*4,4);}}
      int outLen=0; unsigned char* pngData=stbi_write_png_to_mem(thumb.data(),tw*4,tw,th,4,&outLen);
      if(pngData){ ZipEntry e; e.name="Thumbnails/thumbnail.png"; e.data.assign(pngData,pngData+outLen); e.crc32_val=computeCRC32(e.data.data(),e.data.size()); entries.push_back(e); free(pngData);} }
    return writeZipFile(path, entries);
}

// ============================================================================
// 动画/多帧格式保存: 将图层作为帧
// ============================================================================

// (#2957) 画布旋转/翻转烘焙: 目标格式不支持标记(PNG/JPEG/AVIF等)时把
// 变换转换进像素(需求: 数据不动是.fcc标记语义; 导出像素格式=所见即所得)。
// 输出=显示画面: out = R(rot)∘F(flip)(in) — 与显示链同序(先翻转后旋转)。
// 像素映射(90°CW, src w×h → dst W=h,H=w): dst(h-1-y, x)=src(x,y);
// 180°: dst(w-1-x, h-1-y); 270°: dst(y, w-1-x)。翻转先作用(尺寸不变)。
static void editorBakeCanvasOrient(std::vector<uint8_t>& rgba, int& w, int& h,
                                    int rot, bool flipH, bool flipV) {
    if (rot == 0 && !flipH && !flipV) return;
    if (w <= 0 || h <= 0 || rgba.size() < (size_t)w * h * 4) return;
    rot = ((rot % 360) + 360) % 360;
    // 归一化到4个正交态: (flipH,flipV,rot) → (0/1,0/1,0/90/180/270)
    // 组合归约: 每步先应用当前像素索引变换, 直到全部清零
    std::vector<uint8_t> src = std::move(rgba);
    int sw = w, sh = h;
    const uint8_t* sp = src.data();
    std::vector<uint8_t> tmp;
    // 步进归约(最多4步): 先翻转(尺寸不变)再旋转
    auto applyFlip = [&](bool fh, bool fv) {
        if (!fh && !fv) return;
        tmp.assign((size_t)sw * sh * 4, 0);
        for (int y = 0; y < sh; y++)
            for (int x = 0; x < sw; x++) {
                int dx = fh ? sw - 1 - x : x;
                int dy = fv ? sh - 1 - y : y;
                memcpy(&tmp[(size_t)dy * sw * 4 + (size_t)dx * 4],
                       sp + ((size_t)y * sw + (size_t)x) * 4, 4);
            }
        src = std::move(tmp);
        sp = src.data();
    };
    auto applyRot = [&](int deg) {
        if (deg == 0) return;
        int dw = (deg == 180) ? sw : sh;
        int dh = (deg == 180) ? sh : sw;
        tmp.assign((size_t)dw * dh * 4, 0);
        for (int y = 0; y < sh; y++)
            for (int x = 0; x < sw; x++) {
                int dx, dy;
                if (deg == 90)  { dx = sh - 1 - y; dy = x; }         // CW: 左上→右上
                else if (deg == 270) { dx = y; dy = sw - 1 - x; }    // CCW: 左上→左下
                else { dx = sw - 1 - x; dy = sh - 1 - y; }           // 180
                memcpy(&tmp[(size_t)dy * dw * 4 + (size_t)dx * 4],
                       sp + ((size_t)y * sw + (size_t)x) * 4, 4);
            }
        src = std::move(tmp);
        sp = src.data();
        sw = dw; sh = dh;
    };
    applyFlip(flipH, flipV);
    applyRot(rot);
    rgba = std::move(src);
    w = sw; h = sh;
}

// (#2957) 归一化坐标点变换(画布旋转/翻转, ORA/文本框烘焙用):
// (nx,ny)∈[0,1]², 画布w×h → 旋转后画布W×H; 显示链同序(先F后R)
static void editorBakeNormPoint(float& nx, float& ny, int rot, bool flipH, bool flipV) {
    rot = ((rot % 360) + 360) % 360;
    if (flipH) nx = 1.f - nx;
    if (flipV) ny = 1.f - ny;
    // 旋转: 画布(w,h)归一化(nx,ny)→像素(nx*w,ny*h)→旋转→新画布归一化
    if (rot == 90)       { float t = 1.f - ny; ny = nx;   nx = t; }   // (nx,ny)→(1-ny,nx)
    else if (rot == 180) { nx = 1.f - nx; ny = 1.f - ny; }
    else if (rot == 270) { float t = nx; nx = ny; ny = 1.f - t; }     // (nx,ny)→(ny,1-nx)
}

// 收集每个普通图层(非mask/curve)的RGBA数据作为动画帧
// 返回每帧的合成RGBA + 帧延迟
static void buildPreviewBackground(std::vector<uint8_t>& bg);   // (#2974) 定义在下方, 帧组导出垫底
static void collectLayersAsFrames(std::vector<std::vector<uint8_t>>& framePixels,
                                   std::vector<int>& frameW, std::vector<int>& frameH,
                                   std::vector<float>& frameDelays,
                                   int onlyFrame = -1) {
    auto& ctx = g_ctx;
    // (#2974) 动画模式: 每个帧图层组渲染为1动画帧 — 组内层画布化快照后栈序
    // alpha over合成(帧画面=组内层集合), 可见背景层垫底(与预览播放同语义);
    // 帧时长=组首层。帧数=帧组数(时间轴序)。非动画工程保持旧语义(每普通图层1帧)。
    if (ctx.animMode && ctx.animFrameCount() > 0) {
        std::vector<uint8_t> bg;   // 可见背景(非帧层) — 播放语义垫底
        buildPreviewBackground(bg);
        const bool hasBg = !bg.empty();
        std::map<int, std::vector<int>> frameGroups;   // 帧号→层idx(栈序)
        for (size_t i = 0; i < ctx.layers.size(); i++) {
            const auto& l = ctx.layers[i];
            if (!l || !l->isAnimationFrame || l->frame < 0) continue;
            if (l->isMaskLayer || l->isCurveLayer) continue;
            if (l->pixels.empty() || l->w <= 0 || l->h <= 0) continue;
            frameGroups[l->frame].push_back((int)i);
        }
        bool any = false;
        for (const auto& kv : frameGroups) {          // 帧号升序=时间轴序
            if (onlyFrame >= 0 && kv.first != onlyFrame) continue;   // (#3079) 只收集指定帧组(ICO挑帧)
            std::vector<uint8_t> acc((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
            if (hasBg) memcpy(acc.data(), bg.data(), acc.size());
            const Layer* firstLayer = nullptr;
            for (int li : kv.second) {
                const auto& l = ctx.layers[li];
                if (!l) continue;
                if (!firstLayer) firstLayer = l.get();
                // 画布化快照(无变换快路径/变换逆映射) + 组内层级联over
                std::vector<uint8_t> snap((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
                float sc = l->scaleX;
                bool hasRot = std::abs(l->rotation) > 0.01f;
                if (std::abs(l->scaleY - l->scaleX) > 0.01f) sc = (l->scaleX + l->scaleY) * 0.5f;
                if (!hasRot && std::abs(sc - 1.0f) < 0.01f) {
                    int dX0 = std::max(0, (int)l->effOffX()), dY0 = std::max(0, (int)l->effOffY());   // (#3046) 有效偏移
                    int dX1 = std::min(ctx.canvasW, (int)l->effOffX() + l->w);
                    int dY1 = std::min(ctx.canvasH, (int)l->effOffY() + l->h);
                    for (int y = dY0; y < dY1; y++) {
                        const uint8_t* s = l->pixels.data() + (size_t)(y - (int)l->effOffY()) * l->w * 4 + (size_t)dX0 * 4;
                        uint8_t* d = snap.data() + (size_t)y * ctx.canvasW * 4 + (size_t)dX0 * 4;
                        memcpy(d, s, (size_t)(dX1 - dX0) * 4);
                    }
                } else {
                    float cxL = l->effOffX() + l->w * 0.5f, cyL = l->effOffY() + l->h * 0.5f;   // (#3046) 有效偏移
                    float cosR = std::cos(l->rotation * 3.14159265f / 180.f);
                    float sinR = std::sin(l->rotation * 3.14159265f / 180.f);
                    float inv = 1.0f / (std::abs(sc) < 1e-4f ? 1e-4f : sc);
                    for (int y = 0; y < ctx.canvasH; y++) {
                        uint8_t* d = snap.data() + (size_t)y * ctx.canvasW * 4;
                        for (int x = 0; x < ctx.canvasW; x++) {
                            float dx = x - cxL, dy = y - cyL;
                            float lx = (dx * cosR + dy * sinR) * inv + l->w * 0.5f;
                            float ly = (-dx * sinR + dy * cosR) * inv + l->h * 0.5f;
                            int sx = (int)(lx + 0.5f), sy = (int)(ly + 0.5f);
                            if (sx < 0 || sy < 0 || sx >= l->w || sy >= l->h) continue;
                            const uint8_t* s = l->pixels.data() + ((size_t)sy * l->w + sx) * 4;
                            d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
                        }
                    }
                }
                if (l->opacity > 0.f) {   // 全画布alpha over(带层透明度)
                    const size_t n = (size_t)ctx.canvasW * ctx.canvasH * 4;
                    for (size_t p = 0; p < n; p += 4) {
                        const uint8_t* s = snap.data() + p;
                        uint8_t* d = acc.data() + p;
                        float sa = (s[3] / 255.f) * l->opacity;
                        if (sa <= 0.f) continue;
                        float da = d[3] / 255.f;
                        float outA = sa + da * (1.f - sa);
                        if (outA < 1e-6f) continue;
                        float oinv = 1.f / outA;
                        for (int c = 0; c < 3; c++)
                            d[c] = (uint8_t)std::clamp((s[c] / 255.f * sa +
                                 d[c] / 255.f * da * (1.f - sa)) * oinv * 255.f, 0.f, 255.f);
                        d[3] = (uint8_t)std::clamp(outA * 255.f, 0.f, 255.f);
                    }
                }
            }
            if (!firstLayer) continue;   // 空组(容错)
            framePixels.push_back(std::move(acc));
            frameW.push_back(ctx.canvasW);
            frameH.push_back(ctx.canvasH);
            frameDelays.push_back(firstLayer->frameDelay > 0 ? firstLayer->frameDelay :
                                  (float)(1.0 / (ctx.animFps > 0 ? ctx.animFps : 12.0)));
            any = true;
        }
        if (any) {
            releaseNonDisplayLayers(ctx);   // (#2944) 合成后释放非显示层RT
            // (#2957) 帧序列烘焙画布方向(与旧路径统一, 所见即所得)
            for (size_t i = 0; i < framePixels.size(); i++) {
                int fw = frameW[i], fh = frameH[i];
                editorBakeCanvasOrient(framePixels[i], fw, fh, ctx.canvasRot,
                                        ctx.canvasFlipH, ctx.canvasFlipV);
                frameW[i] = fw;
                frameH[i] = fh;
            }
            return;
        }
        // 帧组全部无效 → 落到旧逻辑兜底
    }
    for (auto& l : ctx.layers) {
        if (!l || l->isMaskLayer || l->isCurveLayer) continue;
        // (#2955) 惰性层(未载入像素)不作为帧 — 空帧会破坏帧数/时长序列
        if (l->pixels.empty()) continue;
        framePixels.push_back(l->pixels);
        frameW.push_back(l->w);
        frameH.push_back(l->h);
        frameDelays.push_back(l->frameDelay > 0 ? l->frameDelay : 0.1f);
    }
    if (framePixels.empty() && !ctx.layers.empty()) {
        // 没有普通图层: 合成所有图层为单帧
        std::vector<uint8_t> buf((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
        compositeLayers(ctx.layers, ctx.canvasW, ctx.canvasH, buf.data());
        releaseNonDisplayLayers(ctx);   // (#2944) 全层合成单帧后释放非显示层RT
        int bw = ctx.canvasW, bh = ctx.canvasH;
        editorBakeCanvasOrient(buf, bw, bh, ctx.canvasRot,
                                ctx.canvasFlipH, ctx.canvasFlipV);   // (#2957)
        framePixels.push_back(std::move(buf));
        frameW.push_back(bw);
        frameH.push_back(bh);
        frameDelays.push_back(0.1f);
        return;
    }
    // (#2957) 帧序列烘焙: 目标格式(动画webp/webm/ani)不支持画布标记 →
    // 每帧像素转换(各层独立尺寸帧同样旋转/翻转, 所见即所得)
    for (size_t i = 0; i < framePixels.size(); i++) {
        int fw = frameW[i], fh = frameH[i];
        editorBakeCanvasOrient(framePixels[i], fw, fh, ctx.canvasRot,
                                ctx.canvasFlipH, ctx.canvasFlipV);
        frameW[i] = fw;
        frameH[i] = fh;
    }
}

// ============================================================================
// 通用格式异步保存 — 主线程快照(EditorSavePlan) + 工作线程纯数据编码
// 覆盖: avif静态/avif动画/webp动画/webp静态/webm/mp4/ani/gif/ico/png/jpg/jpeg/bmp/tga
// (FCC/ORA分支在editorSaveToPathAsync内各自专用快照, 保持不变)
// 所有执行器只访问Plan数据, 不触碰g_ctx/GPU/ImGui → 可在工作线程安全执行
// ============================================================================

// 前向声明(定义在本文件下方)
static bool editorSaveStaticWebP(const std::string& path,
                                 const std::vector<uint8_t>& rgba, int w, int h);

// Unicode安全写文件(_wfopen)
static bool editorWriteBytes(const std::string& path, const void* data, size_t size) {
    if (!data || size == 0) return false;
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring wpath(wlen > 0 ? wlen - 1 : 0, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    FILE* f = fcc::wfopen(wpath.c_str(), L"wb");
#else
    FILE* f = fcc::fileOpen(path.c_str(), "wb");
#endif
    if (!f) return false;
    bool ok = fwrite(data, 1, size, f) == size;
    fclose(f);
    // (#13677) avif/webp/webm/mp4/ani/ico 落盘后强制刷新缩略图缓存
    if (ok) editorRefreshThumbnail(path);
    return ok;
}

// WebM音频触发点收集(主线程, 从g_ctx快照; 帧序对齐frameStarts)
// - 帧级条目=帧起始时刻触发(循环时每周期重触发)
// - 文件级条目=时间轴0起播; 名以'*'开头=定义总时长(循环动画)
static std::vector<audioc::AudioTrig> collectWebMAudioTrigs(
        const std::vector<double>& frameStarts) {
    std::vector<audioc::AudioTrig> trigs;
    auto& ctx = g_ctx;
    if (!ctx.animMode) return trigs;
    int frameIdx = 0;
    for (auto& l : ctx.layers) {
        if (!l || l->isMaskLayer || l->isCurveLayer) continue; // 与帧收集一致
        double st = frameIdx < (int)frameStarts.size() ? frameStarts[frameIdx] : 0.0;
        frameIdx++;
        for (auto& fm : l->frameMetadata) {
            if (!fm.isAudio() || fm.data.empty()) continue;
            audioc::AudioTrig t;
            t.startSec = st;
            t.data = fm.data;
            t.name = fm.name;
            t.frameLevel = true; // 帧级: 循环时每周期重触发
            trigs.push_back(std::move(t));
        }
    }
    // 文件级条目: 时间轴0起播; 名以'*'开头=定义总时长(循环动画)
    for (auto& mi : ctx.metadataItems) {
        if (!mi.isAudio() || mi.data.empty()) continue;
        audioc::AudioTrig t;
        t.startSec = 0.0;
        t.data = mi.data;
        t.name = mi.name;
        t.frameLevel = false;
        t.loopDefining = !mi.name.empty() && mi.name[0] == '*';
        trigs.push_back(std::move(t));
    }
    return trigs;
}

// 保存计划快照: 主线程构建(深拷贝像素/收集设置), 之后主线程可自由编辑
struct EditorSavePlan {
    enum Kind { Static = 0, AVIF, AnimAVIF, AnimWebP, WebM, MP4, ANI, ICO, Gif, Stbi } kind = Stbi;
    std::string path;
    std::string ext;            // 小写扩展名(Stbi分发用)
    int canvasW = 0, canvasH = 0;
    // 静态合成(Static/AVIF/Stbi/ICO): 主线程compositeLayers(GPU回读须主线程)
    std::vector<uint8_t> composite;
    // 帧序列(AnimWebP/WebM/MP4/ANI): 各层原始像素(未画布化, 深拷贝)
    // (#3079) ICO动画文档只收集挑中的单帧组(内容分辨率最大)作为图标源
    std::vector<std::vector<uint8_t>> frames;
    std::vector<int> frameW, frameH;
    std::vector<float> frameDelays;
    // 参数快照
    int jpegQuality = 88;
    float globalQuality = 88.f;
    // 音轨触发点(主线程收集; WebM→Opus / MP4→PCM+AAC, 同一时间轴语义)
    std::vector<audioc::AudioTrig> audioTrigs;
};

// 主线程: 构建保存计划
static EditorSavePlan buildEditorSavePlan(const std::string& path, const std::string& ext) {
    auto& ctx = g_ctx;
    EditorSavePlan p;
    p.path = path;
    p.ext = ext;
    p.canvasW = ctx.canvasW;
    p.canvasH = ctx.canvasH;
    // 压缩质量统一取自ctx.globalQuality(工具面板"压缩质量"滑条, 0-100默认88):
    // 驱动jpg/avif(jpegQuality)与webm/fcc图层(globalQuality); 编码器内部clamp[1,100]
    float q = std::clamp(ctx.globalQuality, 0.f, 100.f);
    p.jpegQuality = (int)std::lround(q);
    p.globalQuality = q;

    if (ext == "avif") {
        // (#3080) 动画文档 → AVIF 序列(avifc::encodeAnimFrames, 与 CLI 动画源→
        // AVIF 同实现); 原先恒走单帧合成, 多帧文档存 avif 静默丢动画
        p.kind = (ctx.animFrameCount() > 1) ? EditorSavePlan::AnimAVIF
                                            : EditorSavePlan::AVIF;
    }
    else if (ext == "webp") {
        // 保存模式: 2=合并(静态) 1=动画(图层为帧) 0=自动(多普通层→动画)
        int normalLayers = 0;
        for (auto& l : ctx.layers)
            if (l && !l->isMaskLayer && !l->isCurveLayer) normalLayers++;
        if (g_webpSaveMode == 2) p.kind = EditorSavePlan::Static;
        else if (g_webpSaveMode == 1 || normalLayers > 1) p.kind = EditorSavePlan::AnimWebP;
        else p.kind = EditorSavePlan::Static;
    }
    else if (ext == "webm") p.kind = EditorSavePlan::WebM;
    else if (ext == "mp4") p.kind = EditorSavePlan::MP4;
    else if (ext == "ani") p.kind = EditorSavePlan::ANI;
    else if (ext == "gif") p.kind = EditorSavePlan::Gif;
    else if (ext == "ico") p.kind = EditorSavePlan::ICO;
    else p.kind = EditorSavePlan::Stbi; // png/jpg/jpeg/bmp/tga

    if (p.kind == EditorSavePlan::ICO) {
        // (#3079风主令) ICO=静态多分辨率图标, 源图自动缩放对齐各合规档。
        // 源选择: 动画文档(打开的gif/ani/多分辨率ico)取"内容分辨率最大"的
        // 帧组画面(打开多分辨率ico=各条目已展开为帧组层, 取最大条目即原图);
        // 普通文档/无有效帧组 → 全层合成(所见即所得, 与png/jpg保存同口径)。
        if (ctx.animMode && ctx.animFrameCount() > 0) {
            std::map<int, long long> frameArea;   // 帧号→组内最大层面积
            for (auto& l : ctx.layers) {
                if (!l || !l->isAnimationFrame || l->frame < 0) continue;
                if (l->isMaskLayer || l->isCurveLayer) continue;
                if (l->pixels.empty() || l->w <= 0 || l->h <= 0) continue;
                long long a = (long long)l->w * l->h;
                auto it = frameArea.find(l->frame);
                if (it == frameArea.end() || a > it->second)
                    frameArea[l->frame] = a;
            }
            int bestFrame = -1;
            long long bestArea = 0;
            for (auto& kv : frameArea)
                if (kv.second > bestArea) { bestArea = kv.second; bestFrame = kv.first; }
            if (bestFrame >= 0)
                collectLayersAsFrames(p.frames, p.frameW, p.frameH,
                                      p.frameDelays, bestFrame);
        }
        if (p.frames.empty()) {
            p.composite.assign((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
            compositeLayers(ctx.layers, ctx.canvasW, ctx.canvasH, p.composite.data());
            releaseNonDisplayLayers(ctx);   // (#2944) 静态合成(缩略图/预览)后释放非显示层RT
            // (#2957) 像素格式不支持画布标记 → 烘焙
            editorBakeCanvasOrient(p.composite, p.canvasW, p.canvasH, ctx.canvasRot,
                                    ctx.canvasFlipH, ctx.canvasFlipV);
        }
    }
    else if (p.kind == EditorSavePlan::Static || p.kind == EditorSavePlan::AVIF ||
             p.kind == EditorSavePlan::Stbi) {
        p.composite.assign((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
        compositeLayers(ctx.layers, ctx.canvasW, ctx.canvasH, p.composite.data());
        releaseNonDisplayLayers(ctx);   // (#2944) 静态合成(缩略图/预览)后释放非显示层RT
        // (#2957) 像素格式(png/jpg/avif/webp静态)不支持画布标记 → 烘焙
        editorBakeCanvasOrient(p.composite, p.canvasW, p.canvasH, ctx.canvasRot,
                                ctx.canvasFlipH, ctx.canvasFlipV);
    } else {
        collectLayersAsFrames(p.frames, p.frameW, p.frameH, p.frameDelays);
        if (p.kind == EditorSavePlan::WebM || p.kind == EditorSavePlan::MP4) {
            // 帧起始时间轴(与帧收集顺序一致) → 音频触发点快照
            std::vector<double> frameStarts(p.frames.size(), 0.0);
            double acc = 0.0;
            for (size_t i = 0; i < p.frames.size(); i++) {
                frameStarts[i] = acc;
                acc += p.frameDelays[i] > 0 ? p.frameDelays[i] : 0.1;
            }
            p.audioTrigs = collectWebMAudioTrigs(frameStarts);
        }
    }
    return p;
}

// 画布化staging(帧尺寸≠目标 → 左上角对齐透明填充) — webp/webm/mp4共用
// (staging持有堆缓冲, vector扩容搬运vector对象但不动堆缓冲本体, fptrs保持有效)
// targetW/H: 目标尺寸(MP4 需偶数/最小16), 0=画布尺寸
static void stageFramesToCanvas(const EditorSavePlan& p,
                                std::vector<const uint8_t*>& fptrs,
                                std::vector<double>& durs,
                                std::vector<std::vector<uint8_t>>& staging,
                                int targetW = 0, int targetH = 0) {
    const int TW = targetW > 0 ? targetW : p.canvasW;
    const int TH = targetH > 0 ? targetH : p.canvasH;
    fptrs.reserve(p.frames.size());
    durs.reserve(p.frames.size());
    for (size_t i = 0; i < p.frames.size(); i++) {
        if (p.frameW[i] == TW && p.frameH[i] == TH) {
            fptrs.push_back(p.frames[i].data());
        } else {
            std::vector<uint8_t> snap((size_t)TW * TH * 4, 0);
            for (int y = 0; y < std::min(p.frameH[i], TH); y++) {
                memcpy(snap.data() + (size_t)y * TW * 4,
                       p.frames[i].data() + (size_t)y * p.frameW[i] * 4,
                       (size_t)std::min(p.frameW[i], TW) * 4);
            }
            fptrs.push_back(snap.data());
            staging.push_back(std::move(snap));
        }
        durs.push_back(p.frameDelays[i] > 0 ? p.frameDelays[i] : 0.1);
    }
}

// 执行保存计划(纯数据, 可在任意线程调用; progress可选 0~1; errOut可选失败诊断)
static bool editorSaveExecPlan(EditorSavePlan plan,
                               void (*progress)(float, void*) = nullptr,
                               void* progressUser = nullptr,
                               std::string* errOut = nullptr) {
    auto report = [&](float f) { if (progress) progress(f, progressUser); };
    // 失败诊断(视频/编码类失败原因传回调用方, UI 提示具体错误)
    auto fail = [&](const std::string& msg) {
        dbgPrint("[editor] %s 保存失败: %s\n", plan.path.c_str(), msg.c_str());
        if (errOut) *errOut = msg;
        return false;
    };
    report(0.02f);
    const std::string& path = plan.path;
    const int W = plan.canvasW, H = plan.canvasH;

    switch (plan.kind) {
    case EditorSavePlan::Static:
        // WebP合并(静态): 无损保留alpha
        report(0.1f);
        {
            bool ok = editorSaveStaticWebP(path, plan.composite, W, H);
            report(0.98f);
            return ok;
        }
    case EditorSavePlan::AVIF: {
        int q = std::clamp(plan.jpegQuality, 1, 100); // 0(极端压缩)由编码器语义clamp
        report(0.1f);
        auto bytes = avifc::encodeRGBA(plan.composite.data(), W, H, q, false, 6);
        if (bytes.empty()) return false;
        report(0.9f);
        bool ok = editorWriteBytes(path, bytes.data(), bytes.size());
        report(0.98f);
        return ok;
    }
    case EditorSavePlan::AnimAVIF: {
        // (#3080) 动画文档 → AVIF 序列(跨帧压缩), 编码复用看图/CLI 链的
        // avifc::encodeAnimFrames; 帧尺寸≠画布由 stageFramesToCanvas 归一
        if (plan.frames.empty()) return fail(_("AVIF动画: 无帧数据"));
        std::vector<const uint8_t*> fptrs;
        std::vector<double> durs;
        std::vector<std::vector<uint8_t>> staging;
        stageFramesToCanvas(plan, fptrs, durs, staging);
        report(0.1f);
        int q = std::clamp(plan.jpegQuality, 1, 100);
        auto bytes = avifc::encodeAnimFrames(fptrs, durs, W, H, q, false, 6, 1);
        if (bytes.empty()) return fail(_("AVIF 序列编码失败"));
        report(0.9f);
        bool ok = editorWriteBytes(path, bytes.data(), bytes.size());
        report(0.98f);
        return ok;
    }
    case EditorSavePlan::AnimWebP: {
        if (plan.frames.empty()) return false;
        std::vector<const uint8_t*> fptrs;
        std::vector<double> durs;
        std::vector<std::vector<uint8_t>> staging;
        stageFramesToCanvas(plan, fptrs, durs, staging);
        report(0.08f);

        WebPAnimEncoderOptions encOptions;
        if (!WebPAnimEncoderOptionsInit(&encOptions)) return false;
        encOptions.minimize_size = 1; // 尽量减小文件
        WebPAnimEncoder* enc = WebPAnimEncoderNew(W, H, &encOptions);
        if (!enc) return false;

        int timestampMs = 0;
        for (size_t i = 0; i < fptrs.size(); i++) {
            WebPConfig config;
            WebPConfigInit(&config);
            config.lossless = 1; // 无损模式保留alpha
            config.quality = 90;
            WebPPicture pic;
            WebPPictureInit(&pic);
            pic.use_argb = 1;
            pic.width = W;
            pic.height = H;
            if (!WebPPictureAlloc(&pic)) break;
            WebPPictureImportRGBA(&pic, fptrs[i], W * 4);
            WebPAnimEncoderAdd(enc, &pic, timestampMs, &config);
            WebPPictureFree(&pic);
            timestampMs += (int)(durs[i] * 1000 + 0.5);
            report(0.08f + 0.8f * (float)(i + 1) / (float)fptrs.size());
        }
        WebPAnimEncoderAdd(enc, nullptr, timestampMs, nullptr); // 结束帧

        WebPData webpData;
        WebPDataInit(&webpData);
        bool ok = WebPAnimEncoderAssemble(enc, &webpData);
        WebPAnimEncoderDelete(enc);
        if (!ok || webpData.size == 0) { WebPDataClear(&webpData); return false; }
        report(0.95f);
        ok = editorWriteBytes(path, webpData.bytes, webpData.size);
        WebPDataClear(&webpData);
        report(0.98f);
        return ok;
    }
    case EditorSavePlan::WebM: {
        if (plan.frames.empty()) return false;
        std::vector<const uint8_t*> fptrs;
        std::vector<double> durs;
        std::vector<std::vector<uint8_t>> staging;
        stageFramesToCanvas(plan, fptrs, durs, staging);
        report(0.05f);

        // 时间轴(与帧收集/编码顺序一致)
        double timelineEnd = 0.0;
        for (double d : durs) timelineEnd += d;

        // 音轨: 触发点已在主线程快照; 此处解码+混音+Opus编码(纯CPU, 任意线程)
        webmc::WebMAudioPackets audioTrack;
        bool wantAudio = false;
        double audioTotalSec = 0.0;
        if (!plan.audioTrigs.empty()) {
            std::string aerr;
            double totalSec = 0.0;
            if (!audioc::mixAudioToOpusTrack(plan.audioTrigs, timelineEnd,
                                             audioTrack.packets, audioTrack.opusHead,
                                             totalSec, &aerr)) {
                dbgPrint("[editor] WebM保存失败(音轨): %s\n", aerr.c_str());
                return false;
            }
            audioTotalSec = totalSec;
            if (!audioTrack.packets.empty()) {
                wantAudio = true;
                dbgPrint("[editor] WebM音轨: %zu条音频 → %zu Opus包 (%.2fs, %s)\n",
                         plan.audioTrigs.size(), audioTrack.packets.size(), totalSec,
                         totalSec > timelineEnd + 1e-9 ? "动画循环" : "音轨截断");
            }
        }
        // 无有效音频包(如触发点全在时间轴外) → 退化为纯视频

        // 循环模式: 音轨总长>动画时长('*'文件级音频) → 编码器周期复用展开
        // (只编码基础帧序列, 编码量N倍降; 时间轴起点与帧收集/编码顺序一致)
        webmc::WebMEncodeLoop loopParam;
        const webmc::WebMEncodeLoop* loop = nullptr;
        if (wantAudio && audioTotalSec > timelineEnd + 1e-9) {
            loopParam.totalDurationSec = audioTotalSec;
            loop = &loopParam;
            dbgPrint("[editor] WebM循环: 动画%.2fs 周期复用展开 → %.2fs (对齐音轨)\n",
                     timelineEnd, audioTotalSec);
        }
        report(0.06f);

        std::vector<uint8_t> webmBytes;
        std::string err;
        if (!webmc::encodeAnimFramesToWebM(fptrs, durs, W, H,
                                           (int)plan.globalQuality, webmBytes, &err,
                                           wantAudio ? &audioTrack : nullptr, loop,
                                           progress, progressUser)) {
            dbgPrint("[editor] WebM保存失败: %s\n", err.c_str());
            return fail(err.empty() ? "WebM编码失败" : err);
        }
        report(0.97f);
        bool ok = editorWriteBytes(path, webmBytes.data(), webmBytes.size());
        report(0.99f);
        return ok;
    }
    case EditorSavePlan::MP4: {
        // MP4(H.264): 图层作为帧 → MF 编码 + MP4 封装(AAC 音轨), videoenc 插件落盘
        if (plan.frames.empty()) return fail(_("没有帧可导出(MP4需图层作为帧)"));
        // NV12/H.264 要求偶数尺寸且 ≥16: 画布向上取偶(多余边补透明 → 编码为黑)
        const int W2 = std::max(16, (W + 1) & ~1);
        const int H2 = std::max(16, (H + 1) & ~1);
        std::vector<const uint8_t*> fptrs;
        std::vector<double> durs;
        std::vector<std::vector<uint8_t>> staging;
        stageFramesToCanvas(plan, fptrs, durs, staging, W2, H2);

        double timelineEnd = 0.0;
        for (double d : durs) timelineEnd += d;

        // 音轨: 与 WebM 完全同一时间轴混音('*'文件级条目=循环定义总时长),
        // 输出 48k stereo PCM16 → float(MP4 封装器内建 AAC 编码)
        std::vector<float> pcmFloat;
        double audioTotalSec = 0.0;
        if (!plan.audioTrigs.empty()) {
            std::string aerr;
            std::vector<int16_t> pcm16;
            report(0.06f);
            if (!audioc::mixAudioToPcmTrack(plan.audioTrigs, timelineEnd, pcm16,
                                            audioTotalSec, &aerr))
                return fail(_("音轨混音失败: ") + aerr);
            pcmFloat.resize(pcm16.size());
            for (size_t i = 0; i < pcm16.size(); i++)
                pcmFloat[i] = (float)pcm16[i] / 32768.0f;
            if (!pcmFloat.empty())
                dbgPrint("[editor] MP4音轨: %zu条音频 → %.2fs (%s)\n",
                         plan.audioTrigs.size(), audioTotalSec,
                         audioTotalSec > timelineEnd + 1e-9 ? "动画循环" : "音轨截断");
        }
        // 循环展开: 音轨长于动画周期 → 帧序列周期重复覆盖音轨(与 WebM muxer
        // 周期复用同语义, H.264 逐样本重新编码)
        if (audioTotalSec > timelineEnd + 1e-9) {
            std::vector<const uint8_t*> ex;
            std::vector<double> exd;
            double acc = 0.0;
            while (acc < audioTotalSec) {
                for (size_t i = 0; i < fptrs.size() && acc < audioTotalSec; i++) {
                    ex.push_back(fptrs[i]);
                    exd.push_back(durs[i]);
                    acc += durs[i];
                }
            }
            dbgPrint("[editor] MP4循环: 动画%.2fs 展开 → %.2fs (%zu帧)\n",
                     timelineEnd, acc, ex.size());
            fptrs = std::move(ex);
            durs = std::move(exd);
        }
        report(0.10f);
        std::string err;
        if (!venc::encodeAnimFrames(fptrs, durs, W2, H2,
                                    std::clamp((int)std::lround(plan.globalQuality), 1, 100),
                                    FCC_VCODEC_H264, pcmFloat, 48000, path, &err,
                                    progress, progressUser))
            return fail(err.empty() ? _("MP4编码失败") : err);
        report(0.97f);
        editorRefreshThumbnail(path);   // 插件直接落盘(不经 editorWriteBytes)
        report(0.99f);
        return true;
    }
    case EditorSavePlan::ANI: {
        if (plan.frames.empty()) return false;
        std::vector<cursor::CursorFrame> cframes;
        cframes.reserve(plan.frames.size());
        for (size_t i = 0; i < plan.frames.size(); i++) {
            cursor::CursorFrame cf;
            cursor::CursorImage img;
            img.rgba = std::move(plan.frames[i]); // 帧数据移入(一次性消费)
            img.width = plan.frameW[i];
            img.height = plan.frameH[i];
            img.hotX = 0;
            img.hotY = 0;
            cf.images.push_back(std::move(img));
            cf.delay = plan.frameDelays[i] > 0 ? plan.frameDelays[i] : 0.1f;
            cframes.push_back(std::move(cf));
            report(0.1f + 0.7f * (float)(i + 1) / (float)plan.frames.size());
        }
        auto aniData = cursor::encodeANI(cframes);
        if (aniData.empty()) return false;
        report(0.9f);
        bool ok = editorWriteBytes(path, aniData.data(), aniData.size());
        report(0.98f);
        return ok;
    }

    case EditorSavePlan::Gif: {
        // (#3080) GIF: 图层作为帧(与 ANI/WebP动画 同口径); 帧尺寸≠画布 →
        // 左上角对齐透明填充。编码复用看图链 gifenc(encodeGifBytes), 不分叉实现。
        if (plan.frames.empty()) return fail(_("GIF: 无帧数据"));
        std::vector<std::vector<uint8_t>> px;
        std::vector<int> delaysMs;
        px.reserve(plan.frames.size());
        delaysMs.reserve(plan.frames.size());
        for (size_t i = 0; i < plan.frames.size(); i++) {
            if (plan.frameW[i] == W && plan.frameH[i] == H) {
                px.push_back(plan.frames[i]);
            } else {
                std::vector<uint8_t> snap((size_t)W * H * 4, 0);
                for (int y = 0; y < std::min(plan.frameH[i], H); y++)
                    memcpy(snap.data() + (size_t)y * W * 4,
                           plan.frames[i].data() + (size_t)y * plan.frameW[i] * 4,
                           (size_t)std::min(plan.frameW[i], W) * 4);
                px.push_back(std::move(snap));
            }
            delaysMs.push_back((int)((plan.frameDelays[i] > 0 ? plan.frameDelays[i] : 0.1f) * 1000 + 0.5));
            report(0.1f + 0.6f * (float)(i + 1) / (float)plan.frames.size());
        }
        auto bytes = encodeGifBytes(px, delaysMs, W, H);
        if (bytes.empty()) return fail(_("GIF 编码失败"));
        report(0.9f);
        bool ok = editorWriteBytes(path, bytes.data(), bytes.size());
        report(0.98f);
        return ok;
    }
    case EditorSavePlan::ICO: {
        // (#3079风主令) 合成图/挑中帧组 → 自动缩放对齐多分辨率档:
        // 合规档16/24/32/48/64/128/256(上限256), 只生成≤源长边的档(不放大,
        // 全档超源的极小图兜底最小档16放大); 非正方形源等比缩放长边对齐
        // 档位, 居中透明填充(ICO条目须正方形)。
        static const int kIcoSizes[] = {16, 24, 32, 48, 64, 128, 256};
        const std::vector<uint8_t>* srcPx = &plan.composite;
        int srcW = W, srcH = H;
        if (!plan.frames.empty()) {   // 动画文档挑中的帧组画面(单帧)
            srcPx = &plan.frames[0];
            srcW = plan.frameW[0];
            srcH = plan.frameH[0];
        }
        if (!srcPx || srcPx->empty() || srcW <= 0 || srcH <= 0)
            return fail(_("ICO源图为空"));
        const int longSide = std::max(srcW, srcH);
        std::vector<int> sizes;
        for (int s : kIcoSizes)
            if (s <= longSide) sizes.push_back(s);
        if (sizes.empty()) sizes.push_back(16);   // 极小图: 最小档兜底(放大)
        cursor::CursorFrame cf;
        cf.images.reserve(sizes.size());
        for (size_t i = 0; i < sizes.size(); i++) {
            const int s = sizes[i];
            double scale = (double)s / longSide;
            int sw = std::max(1, (int)(srcW * scale + 0.5));
            int sh = std::max(1, (int)(srcH * scale + 0.5));
            // 等比缩放(缩小=box-filter保真, 兜底放大=双线性) → 居中正方形
            auto scaled = resizeRGBA(srcPx->data(), srcW, srcH, sw, sh);
            if (scaled.empty()) return fail(_("ICO缩放失败"));
            std::vector<uint8_t> square((size_t)s * s * 4, 0);
            const int offX = (s - sw) / 2, offY = (s - sh) / 2;
            for (int y = 0; y < sh; y++)
                memcpy(square.data() + ((size_t)(offY + y) * s + offX) * 4,
                       scaled.data() + (size_t)y * sw * 4, (size_t)sw * 4);
            cursor::CursorImage img;
            img.rgba = std::move(square);
            img.width = img.height = s;
            img.hotX = 0;
            img.hotY = 0;
            img.nominal = s;
            cf.images.push_back(std::move(img));
            report(0.1f + 0.75f * (float)(i + 1) / (float)sizes.size());
        }
        auto icoData = cursor::encodeICO(cf);
        if (icoData.empty()) {
            return fail(_("ICO编码失败"));
        }
        report(0.9f);
        bool ok = editorWriteBytes(path, icoData.data(), icoData.size());
        report(0.98f);
        return ok;
    }
    case EditorSavePlan::Stbi:
    default: {
        int rc = 0;
        if (plan.ext == "png") rc = stbi_write_png(path.c_str(), W, H, 4, plan.composite.data(), W * 4);
        else if (plan.ext == "jpg" || plan.ext == "jpeg") rc = stbi_write_jpg(path.c_str(), W, H, 4, plan.composite.data(), plan.jpegQuality);
        else if (plan.ext == "bmp") rc = stbi_write_bmp(path.c_str(), W, H, 4, plan.composite.data());
        else if (plan.ext == "tga") rc = stbi_write_tga(path.c_str(), W, H, 4, plan.composite.data());
        else return false;
        report(0.98f);
        // (#2778) jpg/png重编码丢失原元数据段 → 保存后写回工具面板
        // "元数据"类别的标准元数据条目(EXIF/XMP/COM/tEXt);
        // 未读取过且无前缀条目 → 不动文件(零风险)
        // (metadataDirty不清: fcc自定义条目仍可能未随jpg保存, 保守保留提醒)
        if (rc != 0 && (plan.ext == "jpg" || plan.ext == "jpeg" || plan.ext == "png")) {
            auto& ctxFm = g_ctx;
            if (ctxFm.fileMetaLoaded || file_meta::itemsHaveFileMeta(path, ctxFm.metadataItems)) {
                if (!file_meta::writeFileMeta(path, ctxFm.sourceExif,
                                              ctxFm.metadataItems, ctxFm.fileMetaLoaded))
                    dbgPrint("[editor#2778] 文件元数据写回失败: %s\n", path.c_str());
            }
        }
        // (#13677) 元数据写回会改动源文件 mtime → 缩略图重建放在其后，保证缓存
        // mtime ≥ 源 mtime（Shell 扩展读取侧命中，不再派生 --gen-thumb）
        if (rc != 0) editorRefreshThumbnail(path);
        return rc != 0;
    }
    }
    return false;
}

// 保存为静态 WebP (单帧)
static bool editorSaveStaticWebP(const std::string& path,
                                  const std::vector<uint8_t>& rgba, int w, int h) {
    uint8_t* outData = nullptr;
    size_t outSize = WebPEncodeLosslessRGBA(rgba.data(), w, h, w * 4, &outData);
    if (!outData || outSize == 0) return false;

    bool wroteOk = false;
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring wpath(wlen > 0 ? wlen - 1 : 0, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    FILE* f = fcc::wfopen(wpath.c_str(), L"wb");
#else
    FILE* f = fcc::fileOpen(path.c_str(), "wb");
#endif
    if (f) {
        wroteOk = (fwrite(outData, 1, outSize, f) == outSize);
        fclose(f);
    }
    WebPFree(outData);
    return wroteOk;
}

// ============================================================================
// SVG 导出 (#15267风主令: 矢量图必须支持保存为 svg 格式)
// 画布图层→SVG(画家序=图层序, 与合成同一遮盖次序): 矢量曲线层→<path>(闭合=填充,
// 纯色/线性/径向渐变; 反相曲线并入上一条填充作奇偶挖孔子路径; 画笔样式→stroke
// 线宽=st.size/透明度=st.opacity), 像素层→data URI PNG内联(保真)。锚点归一化×画布
// =SVG px(#3003 SVG导入链细分为折线锚点, 容差0.25px → 导出偏差≤该容差)。
// ============================================================================
namespace {
std::string svgNum(float v) {
    if (std::abs(v) < 0.005f) v = 0.f;
    char buf[32];
    snprintf(buf, sizeof buf, "%.2f", (double)v);
    std::string s(buf);
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    if (s == "-0") s = "0";
    return s;
}
std::string svgHex(const uint8_t c[4]) {
    char buf[8];
    snprintf(buf, sizeof buf, "#%02X%02X%02X", c[0], c[1], c[2]);
    return std::string(buf);
}
const char kB64ch[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
std::string svgBase64(const std::vector<uint8_t>& in) {
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    for (size_t i = 0; i < in.size(); i += 3) {
        unsigned v = (unsigned)in[i] << 16;
        if (i + 1 < in.size()) v |= (unsigned)in[i+1] << 8;
        if (i + 2 < in.size()) v |= (unsigned)in[i+2];
        out.push_back(kB64ch[(v >> 18) & 63]);
        out.push_back(kB64ch[(v >> 12) & 63]);
        out.push_back(i + 1 < in.size() ? kB64ch[(v >> 6) & 63] : '=');
        out.push_back(i + 2 < in.size() ? kB64ch[v & 63] : '=');
    }
    return out;
}
void svgPathBody(std::string& out, const std::vector<Layer::CurvePt>& a,
                 float cw, float ch, bool close, bool isRect) {
    // (#3037 X1风主令) 线框→path: centripetal CR→三次贝塞尔精确转换(svg_geom,
    // 与 GPU 渲染采样逐位同几何; 旧版 M/L 折线化=放大失真根修)。isRect 4角
    // = rectCornerBezierAnchors 升级(直角贝塞尔角, 直边零偏差); isRect 非4角
    // = 直线段+中点结构(collinear C 控制点=直线, 与 sampleClosedCurve 同口径)。
    std::vector<svggeom::DPt> pts;
    pts.reserve(a.size() * (isRect ? 2 : 1));
    if (isRect && a.size() == 4) {
        std::vector<ImVec2> r4;
        for (const auto& p : a) r4.push_back({p.x, p.y});
        std::vector<ImVec2> up = rectCornerBezierAnchors(r4);
        for (const auto& p : up) pts.push_back({(double)p.x * cw, (double)p.y * ch});
    } else if (isRect && a.size() >= 2) {
        int n = (int)a.size();
        for (int i = 0; i < n; i++) {
            const auto& p = a[i];
            const auto& q = a[close ? (i + 1) % n : (i + 1 < n ? i + 1 : i)];
            pts.push_back({(double)p.x * cw, (double)p.y * ch});
            if (!close && i + 1 >= n) break;
            pts.push_back({(double)(p.x + q.x) * 0.5 * cw, (double)(p.y + q.y) * 0.5 * ch});
        }
    } else {
        for (const auto& p : a) pts.push_back({(double)p.x * cw, (double)p.y * ch});
    }
    out += svggeom::crAnchorsToSvgPath(pts, close, 1.0, 2);
}
struct SvgPathItem { std::string attrs, d; };

// XML 文本转义(&<>") — <text>/<tspan> 内容输出
static std::string svgXmlEsc(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default:  out += c; break;
        }
    }
    return out;
}

// ============================================================================
// (#3042 S3) 动画编辑导出(曲线未编辑=栈签名一致, 轨道被编辑) — svgSourceRaw
// 原位重生成: 编辑轨道 ①有目标曲线(srcXml⊂源文)→删旧原文+注入目标元素子级
// (嵌入形式; href 缺省=父元素, 多目标组动画=</svg>前 href 引用一次) ②无目标
// 但 rawXml 命中→原位替换(保文档位置) ③兜底→</svg>前注入 ④CSS 轨道→尽力
// 从 <style> 剥离原 @keyframes 块(花括号配平; 剥离后元素 animation 属性引用
// 不存在的名字=惰性无害)+SMIL 注入同①③。未编辑轨道零触碰(原文保真)。
// ============================================================================
static std::string svgAnimRegenInSource(const EditorContext& ctx) {
    std::string src = ctx.svgSourceRaw;
    if (src.empty()) return src;
    const Layer* vl = nullptr;   // 轨道曲线宿主(SVG来源矢量层)
    for (auto& lay : ctx.layers) {
        if (!lay || !lay->isVectorLayer || lay->curveStyles.empty()) continue;
        bool anySvg = false;
        for (auto& st : lay->curveStyles) if (st.svg) { anySvg = true; break; }
        if (anySvg) { vl = lay.get(); break; }
    }
    // 合成串去 href(嵌入子级形式: 目标=父元素, href 反而重定向)
    auto synthNoHref = [](const svganim::Track& tr) {
        std::string s = svganim::synthSmilElement(tr);
        if (!tr.targetId.empty()) {
            std::string h = " href=\"#" + tr.targetId + "\"";
            size_t p = s.find(h);
            if (p != std::string::npos) s.erase(p, h.size());
        }
        return s;
    };
    // ④ 剥离 <style> 的 @keyframes <name> {…}(花括号配平, 容忍未命中)
    auto stripKeyframes = [&src](const std::string& name) {
        if (name.empty()) return;
        size_t pos = 0;
        while ((pos = src.find("@keyframes", pos)) != std::string::npos) {
            size_t q = pos + 10;
            while (q < src.size() && (src[q] == ' ' || src[q] == '\t' || src[q] == '\n' || src[q] == '\r')) q++;
            if (src.compare(q, name.size(), name) != 0) { pos = q; continue; }
            size_t br = src.find('{', q);
            if (br == std::string::npos) return;
            int depth = 0;
            size_t e = br;
            for (; e < src.size(); e++) {
                if (src[e] == '{') depth++;
                else if (src[e] == '}') { depth--; if (!depth) break; }
            }
            if (e >= src.size()) return;
            src.erase(pos, e - pos + 1);   // 剥离后元素 animation 引用惰性化
        }
    };
    std::vector<std::string> tail;   // ③兜底/组动画 href 引用(</svg>前)
    for (const auto& tr : ctx.svgAnims) {
        if (!tr.edited || tr.keys.empty()) continue;   // 未编辑=原文保真
        std::string synth = svganim::synthSmilElement(tr);
        if (synth.empty()) continue;
        if (tr.isCss) stripKeyframes(tr.cssName);      // ④ CSS: 剥 @keyframes
        // ① 目标曲线(新目标): 删旧原文 + 嵌入注入
        if (vl && !tr.targetCurves.empty()) {
            int ci = tr.targetCurves[0];
            if (ci >= 0 && ci < (int)vl->curveStyles.size() &&
                !vl->curveStyles[ci].srcXml.empty()) {
                if (!tr.rawXml.empty() && !tr.isCss) {   // 旧原文删除(位置已失效)
                    size_t old = src.find(tr.rawXml);
                    if (old != std::string::npos) src.erase(old, tr.rawXml.size());
                }
                const std::string& sx = vl->curveStyles[ci].srcXml;
                size_t p = src.find(sx);
                if (p != std::string::npos) {
                    size_t gt = src.find('>', p);
                    if (gt != std::string::npos) {
                        std::string el = (tr.targetCurves.size() > 1)
                                             ? synth : synthNoHref(tr);   // 组动画保href
                        if (gt > 0 && src[gt - 1] == '/') {   // 自闭合 → 展开容器
                            size_t t0 = p + 1, te = t0;
                            while (te < src.size() && src[te] != ' ' && src[te] != '\t' &&
                                   src[te] != '\r' && src[te] != '\n' && src[te] != '/')
                                te++;
                            std::string tag = src.substr(t0, te - t0);
                            src.replace(gt - 1, 2, ">\n    " + el + "\n  </" + tag + ">");
                        } else {                             // 已是容器 → 头插
                            src.insert(gt + 1, "\n    " + el);
                        }
                        continue;   // 已放置
                    }
                }
            }
        }
        // ② 无目标但原文命中 → 原位替换(文档位置保真, href 自带重定向)
        if (!tr.rawXml.empty() && !tr.isCss) {
            size_t p = src.find(tr.rawXml);
            if (p != std::string::npos) {
                src.replace(p, tr.rawXml.size(), synth);
                continue;
            }
        }
        // ③ 兜底: </svg> 前(href 引用; 无 href=惰性轨道, 数据保真待重选目标)
        tail.push_back(synth);
    }
    if (!tail.empty()) {
        size_t e = src.rfind("</svg>");
        if (e == std::string::npos) {   // 无标准闭合: 追加在文末
            for (auto& s : tail) src += "\n" + s;
        } else {
            std::string ins;
            for (auto& s : tail) ins += "  " + s + "\n";
            src.insert(e, ins);
        }
    }
    return src;
}

// ════════════════════ S4 (#3055): 帧差异 → SMIL 合成 ════════════════════
// 帧图层动画保存 SVG: 逐素材(继承链追踪)对比各帧物化数据, 帧间差异合成
// SMIL 轨道注入宿主帧层(首个可见帧)元素子级; 非宿主帧层不重复发射 body
// (几何/样式只进轨道 values)。文本/图像层只做 opacity/translate 轨道,
// 其余属性差异只取宿主帧值(兼容口径)。

// 素材键: 沿继承链(inheritId)上行, 上游失联(被删)返回该 inheritId, 链头
// 返回其 histId; 同键=跨帧同一逻辑素材(编辑/删层后仍可追踪)。
// (#3085 F11 统一链) ctx 参数化: 编辑真实上下文与看图轻量构造上下文共用。
static uint32_t svgMaterialKeyOf(Layer* l, EditorContext& ctx) {
    Layer* cur = l;
    for (int guard = 0; cur && guard < 4096; ++guard) {   // 环保护
        if (cur->inheritId == 0) return cur->histId;
        Layer* p = ctx.findLayerByHistId(cur->inheritId);
        if (!p) return cur->inheritId;
        cur = p;
    }
    return cur ? cur->histId : 0;
}

// d 串命令字母序列(几何轨道同构判定: 段数/命令须逐帧一致)
static std::string svgFrameCmdSeq(const std::string& d) {
    std::string s;
    for (char c : d)
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) s += c;
    return s;
}

// 帧 k 锚点相对宿主帧锚点的 2x3 仿射最小二乘(像素域): pk ≈ M·p0,
// x' = m0·x + m1·y + m2, y' = m3·x + m4·y + m5。返回均方根残差(px),
// 点数<3 或法方程退化返回极大值(仿射不成立)。
static double svgSolveAffine(const std::vector<Layer::CurvePt>& a0,
                              const std::vector<Layer::CurvePt>& ak,
                              float cw, float ch, float m[6]) {
    m[0] = 1.f; m[1] = 0.f; m[2] = 0.f;
    m[3] = 0.f; m[4] = 1.f; m[5] = 0.f;
    size_t n = std::min(a0.size(), ak.size());
    if (n < 3) return 1e30;
    double S[6] = { 0, 0, 0, 0, 0, 0 };               // xx xy yy x y n
    double bx[3] = { 0, 0, 0 }, by[3] = { 0, 0, 0 };  // 两右端(x'/y')
    for (size_t i = 0; i < n; ++i) {
        double x = (double)a0[i].x * cw, y = (double)a0[i].y * ch;
        double xk = (double)ak[i].x * cw, yk = (double)ak[i].y * ch;
        S[0] += x * x; S[1] += x * y; S[2] += y * y; S[3] += x; S[4] += y;
        bx[0] += x * xk; bx[1] += y * xk; bx[2] += xk;
        by[0] += x * yk; by[1] += y * yk; by[2] += yk;
    }
    double A[3][5] = {   // 增广矩阵(x'/y' 右端并列, 高斯消元一次解两组)
        { S[0], S[1], S[3], bx[0], by[0] },
        { S[1], S[2], S[4], bx[1], by[1] },
        { S[3], S[4], (double)n, bx[2], by[2] },
    };
    for (int col = 0; col < 3; ++col) {
        int piv = col;
        for (int r = col + 1; r < 3; ++r)
            if (std::abs(A[r][col]) > std::abs(A[piv][col])) piv = r;
        if (std::abs(A[piv][col]) < 1e-12) return 1e30;   // 共线/退化
        if (piv != col) for (int c = 0; c < 5; ++c) std::swap(A[piv][c], A[col][c]);
        for (int r = 0; r < 3; ++r) {
            if (r == col) continue;
            double f = A[r][col] / A[col][col];
            for (int c = col; c < 5; ++c) A[r][c] -= f * A[col][c];
        }
    }
    double a = A[0][3] / A[0][0], b = A[1][3] / A[1][1], c = A[2][3] / A[2][2];
    double d = A[0][4] / A[0][0], e = A[1][4] / A[1][1], f = A[2][4] / A[2][2];
    m[0] = (float)a; m[1] = (float)b; m[2] = (float)c;
    m[3] = (float)d; m[4] = (float)e; m[5] = (float)f;
    double r2 = 0;
    for (size_t i = 0; i < n; ++i) {
        double x = (double)a0[i].x * cw, y = (double)a0[i].y * ch;
        double dx = a * x + b * y + c - (double)ak[i].x * cw;
        double dy = d * x + e * y + f - (double)ak[i].y * ch;
        r2 += dx * dx + dy * dy;
    }
    return std::sqrt(r2 / (double)n);
}

// (#3067 F5) 帧级插值(Layer.frameInterp枚举)→SMIL calcMode(svganim::Key):
// 0=离散→discrete(1) 1=线性→linear(0) 2=淡入→linear(0)(fcc扩展, 导出口径=
// 线性) 3=样条→spline(2, 带每段keySplines) 4=等速→paced(3)
static int frameInterpToCalcMode(int interp) {
    switch (interp) {
        case 0: return 1;
        case 3: return 2;
        case 4: return 3;
        default: return 0;
    }
}

// (#3067 F5) 帧轨道样式(素材级): 帧级插值/样条/循环/叠加聚合 — 插值取组内
// 帧层最大, 其余取首帧层(帧组同步值, 不一致取首帧层口径)
struct FrameTrackStyle {
    int calcMode = 0;            // SMIL calcMode(0线性 1离散 2样条 3等速)
    std::vector<float> spl;      // keySplines flat 4N(仅calcMode==2; 段k=帧k→k+1,
                                 // 缺帧段值恒等=任意缓动同值)
    int repeat = -1;             // repeatCount(-1=indefinite, 帧组首帧层)
    bool addValue = false;       // 帧级叠加(SMIL additive=sum, 仅值轨)
};

// 帧差异轨道构造: 逐帧 Key(t=T_k/D, value=v_k)+hold 末值(t=1; linear 轨道
// keyTimes 须首 0 末 1, 末段=末帧值保持)。离散属性(display)calcMode=discrete。
// (#3067 F5) st=素材帧轨道样式(calcMode/每段keySplines/循环次数/帧级叠加);
// additive=几何叠加语义(animateTransform 相对基变换, 与帧级叠加OR合成);
// targetCurves=曲线轨道的宿主层曲线序(空=非曲线轨道)。display/d/渐变虚轨
// (fill-g*)不受帧级叠加影响(显隐/路径/无Base基值无求和语义)。
static void svgMkFrameTrack(std::vector<svganim::Track>& out, const char* attr,
                            double D, const std::vector<double>& Tk,
                            std::vector<std::string> vals, const FrameTrackStyle& st,
                            bool additive, std::vector<int> targetCurves) {
    if (D < 1e-6 || vals.empty()) return;
    svganim::Track tr;
    tr.attribute = attr;
    tr.dur = (float)D;
    tr.repeatCount = st.repeat;            // (#3067 F5) 帧组循环(默认-1=现状无限)
    tr.edited = true;
    // 帧级叠加仅作用于可求和值轨(Base有基值, 求值器/浏览器SMIL同口径)
    bool sumOk = attr == std::string("fill") || attr == std::string("stroke") ||
                 attr == std::string("fill-opacity") || attr == std::string("stroke-opacity") ||
                 attr == std::string("opacity") || attr == std::string("stroke-width");
    tr.additive = (additive || (st.addValue && sumOk)) ? 1 : 0;
    tr.targetCurves = std::move(targetCurves);
    const size_t nseg = st.spl.size() / 4;   // 样条段表(段k=帧k→k+1)
    for (size_t k = 0; k < vals.size(); ++k) {
        svganim::Key ky;
        ky.t = (float)(Tk[k] / D);
        ky.value = std::move(vals[k]);
        ky.calcMode = st.calcMode;
        if (st.calcMode == 2 && k < nseg)
            memcpy(ky.spline, &st.spl[k * 4], sizeof ky.spline);
        tr.keys.push_back(ky);
    }
    svganim::Key hold;
    hold.t = 1.f;
    hold.value = tr.keys.back().value;
    hold.calcMode = st.calcMode;
    tr.keys.push_back(hold);
    out.push_back(std::move(tr));
}

// 帧差异 SMIL 合成主入口: 素材分组(继承链 materialKey)→逐素材逐属性轨道。
// frameHosts=各素材宿主层(首个可见帧层, 唯一 body 发射者); hostAnimChild=
// 文本/图像素材宿主层的轨道子级串(注入其 <g>/<image>); 返回曲线素材轨道
// (含 targetCurves, 由 animChildrenFor 嵌入宿主层 <path> 子级)。
// perHostTracks(#3063 F2 可选)=曲线素材轨道按宿主层分表副本(播放装载态
// 按宿主层求值, 避免跨宿主 targetCurves 序号误碰); nullptr=仅导出用。
static std::vector<svganim::Track> svgFrameDiffTracks(
    EditorContext& ctx,
    std::set<Layer*>& frameHosts, std::map<Layer*, std::string>& hostAnimChild,
    std::map<Layer*, std::vector<svganim::Track>>* perHostTracks = nullptr) {
    std::vector<svganim::Track> tracks;
    int N = (int)ctx.animFrameCount();
    if (N < 2) return tracks;                        // 单帧/无帧组=无动画
    const float cw = (float)ctx.canvasW, ch = (float)ctx.canvasH;
    auto durations = ctx.animFrameDurations();       // 各帧时长(秒)
    std::vector<double> Tk(N + 1, 0.0);              // 帧时刻=前 k 帧累计
    for (int k = 0; k < N; ++k)
        Tk[k + 1] = Tk[k] + (k < (int)durations.size() ? (double)durations[k]
                                                       : 1.0 / ctx.animFps);
    const double D = Tk[N];                          // 总时长
    if (D < 1e-6) return tracks;

    // 素材帧序列: materialKey 分组, 帧号→层(栈序首见)
    struct FrameMat {
        std::vector<Layer*> frames;                  // [k]=帧 k 层(空=缺失)
        int host = -1;                               // 宿主=首个可见帧
        int interp = 0;                              // (#3065 F4) 组内帧层插值(取最大,
                                                       // 装载判定同口径); 0=none→轨道 discrete
        int rep = -1;                                // (#3067 F5) 循环次数(帧组同步值,
                                                       // 不一致取首帧层)
        int addv = 0;                                // (#3067 F5) 叠加(同首帧层口径)
        std::vector<float> spl;                      // (#3067 F5) 每帧层keySplines flat 4N
    };
    std::map<uint32_t, FrameMat> mats;
    for (auto& l : ctx.layers) {
        if (!l || l->frame < 0) continue;
        int fk = std::min(l->frame, N - 1);
        uint32_t key = svgMaterialKeyOf(l.get(), ctx);
        if (!key) continue;
        auto& m = mats[key];
        if (m.frames.empty()) {
            m.frames.assign(N, nullptr);
            // (#3067 F5) 循环/叠加: 首帧层(素材首遇层)口径; 段表默认线性{0,0,1,1}
            m.rep = l->frameRepeat < 0 ? -1 : l->frameRepeat;
            m.addv = l->frameAdditive ? 1 : 0;
            m.spl.assign(4 * N, 0.f);
            for (int i = 2; i < 4 * N; i += 4) { m.spl[i] = 1.f; m.spl[i + 1] = 1.f; }
        }
        if (!m.frames[fk]) {
            m.frames[fk] = l.get();
            // (#3067 F5) 段k=帧k层keySplines(控制帧k→k+1缓动; 缺帧段值恒等
            // →任意缓动同值, 保持默认线性即可)
            memcpy(&m.spl[4 * fk], l->frameSpline, 4 * sizeof(float));
        }
        m.interp = std::max(m.interp, l->frameInterp);
    }
    auto layerVisible = [](Layer* l) { return l && l->visible && l->opacity > 0.f; };

    for (auto& kv : mats) {
        auto& m = kv.second;
        for (int k = 0; k < N; ++k)
            if (layerVisible(m.frames[k])) { m.host = k; break; }
        if (m.host < 0) continue;                    // 全帧隐藏=不导出
        Layer* hb = m.frames[m.host];                // 宿主层(基准帧状态)
        frameHosts.insert(hb);

        // 素材显隐: 帧 k 缺失/隐藏→none(有缺失才生成 display 轨道)
        std::vector<std::string> dv(N, "inline");
        bool anyHidden = false;
        for (int k = 0; k < N; ++k)
            if (!layerVisible(m.frames[k])) { dv[k] = "none"; anyHidden = true; }
        const size_t trBase = tracks.size();   // 素材轨道起点(F2a 恒值兜底用)
        // (#3067 F5) 素材帧轨道样式: 帧级插值(取最大)→calcMode(+样条段曲线),
        // 循环/叠加=帧组首帧层; display轨道恒离散且不受帧级叠加(显隐无求和语义)
        FrameTrackStyle st;
        st.calcMode = frameInterpToCalcMode(m.interp);
        if (st.calcMode == 2) st.spl = m.spl;
        st.repeat = m.rep;
        st.addValue = (m.addv != 0);
        FrameTrackStyle dst = st;
        dst.calcMode = 1;
        dst.addValue = false;

        if (hb->isCurveLayer && !hb->curveAnchors.empty()) {
            // ── 曲线素材: 逐曲线(宿主层曲线序为轴)属性+几何轨道 ──
            const int nc = (int)hb->curveAnchors.size();
            for (int ci = 0; ci < nc; ++ci) {
                if (hb->curveAnchors[ci].size() < 2) continue;
                // 挖孔曲线并入父填充路径=兼容口径只取宿主帧(帧差异不追踪)
                if (ci < (int)hb->curveInverted.size() && hb->curveInverted[ci]) continue;
                const auto& st0 = hb->curveStyles[ci];
                const bool open0 = ci < (int)hb->curveOpen.size() && hb->curveOpen[ci];
                auto frameLayer = [&](int k) -> Layer* {
                    Layer* lk = m.frames[k];
                    return (lk && lk->isCurveLayer && ci < (int)lk->curveStyles.size()
                            && ci < (int)lk->curveAnchors.size()) ? lk : nullptr;
                };
                // 纯色填充口径(与静态发射一致): gradFill 且 gc1==gc2
                auto solidFillOf = [](const Layer::VectorStyle& st) {
                    return st.gradFill && st.gc1[0] == st.gc2[0] && st.gc1[1] == st.gc2[1]
                        && st.gc1[2] == st.gc2[2];
                };
                // 逐帧属性值序列(缺失/无效帧沿用最近有效值, 基准=宿主帧)
                auto collectVals = [&](auto&& valOf, const std::string& hostVal) {
                    std::vector<std::string> vals(N);
                    std::string prev = hostVal;
                    for (int k = 0; k < N; ++k) {
                        if (k == m.host) { vals[k] = hostVal; prev = hostVal; continue; }
                        vals[k] = prev;
                        Layer* lk = frameLayer(k);
                        if (!lk) continue;
                        std::string v = valOf(*lk);
                        if (!v.empty()) { vals[k] = v; prev = v; }
                    }
                    return vals;
                };
                auto anyDiff = [&](const std::vector<std::string>& vals, int host) {
                    for (int k = 0; k < (int)vals.size(); ++k)
                        if (k != host && vals[k] != vals[host]) return true;
                    return false;
                };

                // (#3065 F4) 填充轨道: 纯色素材(组内全帧 gc1==gc2)=fill 单值轨(现状);
                // 渐变素材(组内任一帧 gc1≠gc2)=fill-g1/fill-g2 双轨+fill-gpos 端点轨
                // ——逐端插值=装载渐变(与看图帧插值对齐)+导出 stop 轨道; 混合帧
                // (纯↔渐)统一双轨(纯色帧=双端同值退化)。
                if (!open0 && st0.gradFill) {
                    bool anyGrad = !solidFillOf(st0);   // 组内渐变判定(宿主或任一帧)
                    for (int k = 0; k < N && !anyGrad; ++k) {
                        Layer* lk = frameLayer(k);
                        if (lk && !solidFillOf(lk->curveStyles[ci])) anyGrad = true;
                    }
                    if (anyGrad) {
                        auto vg1 = collectVals([&](Layer& lk) -> std::string {
                            const auto& st = lk.curveStyles[ci];
                            return st.gradFill ? svgHex(st.gc1) : std::string();
                        }, svgHex(st0.gc1));
                        auto vg2 = collectVals([&](Layer& lk) -> std::string {
                            const auto& st = lk.curveStyles[ci];
                            return st.gradFill ? svgHex(st.gc2) : std::string();
                        }, svgHex(st0.gc2));
                        if (anyDiff(vg1, m.host) || anyDiff(vg2, m.host)) {
                            svgMkFrameTrack(tracks, "fill-g1", D, Tk, std::move(vg1),
                                            st, false, { ci });
                            svgMkFrameTrack(tracks, "fill-g2", D, Tk, std::move(vg2),
                                            st, false, { ci });
                        }
                        const std::string hfo = svgNum(st0.gc1[3] / 255.f);
                        auto vfo = collectVals([&](Layer& lk) -> std::string {
                            const auto& st = lk.curveStyles[ci];
                            return st.gradFill ? svgNum(st.gc1[3] / 255.f) : std::string();
                        }, hfo);
                        if (anyDiff(vfo, m.host))
                            svgMkFrameTrack(tracks, "fill-opacity", D, Tk, std::move(vfo),
                                            st, false, { ci });
                        // 渐变端点(帧间 gpos 差; 纯色帧沿用最近有效值, 渲染无 gpos 语义)
                        auto gposOf = [](const Layer::VectorStyle& st) -> std::string {
                            char b[64];
                            snprintf(b, sizeof b, "%.4g,%.4g,%.4g,%.4g",
                                     st.gx1, st.gy1, st.gx2, st.gy2);
                            return b;
                        };
                        auto vgp = collectVals([&](Layer& lk) -> std::string {
                            const auto& st = lk.curveStyles[ci];
                            return st.gradFill ? gposOf(st) : std::string();
                        }, gposOf(st0));
                        if (anyDiff(vgp, m.host))
                            svgMkFrameTrack(tracks, "fill-gpos", D, Tk, std::move(vgp),
                                            st, false, { ci });
                    } else {
                        const std::string hf = svgHex(st0.gc1);
                        auto vf = collectVals([&](Layer& lk) -> std::string {
                            const auto& st = lk.curveStyles[ci];
                            return solidFillOf(st) ? svgHex(st.gc1) : std::string();
                        }, hf);
                        if (anyDiff(vf, m.host))
                            svgMkFrameTrack(tracks, "fill", D, Tk, std::move(vf),
                                            st, false, { ci });
                        const std::string hfo = svgNum(st0.gc1[3] / 255.f);
                        auto vfo = collectVals([&](Layer& lk) -> std::string {
                            const auto& st = lk.curveStyles[ci];
                            return solidFillOf(st) ? svgNum(st.gc1[3] / 255.f) : std::string();
                        }, hfo);
                        if (anyDiff(vfo, m.host))
                            svgMkFrameTrack(tracks, "fill-opacity", D, Tk, std::move(vfo),
                                            st, false, { ci });
                    }
                }
                // stroke 纯色(渐变描边素材=兼容口径只取宿主帧)
                if (st0.snstops <= 0) {
                    const std::string hs = svgHex(st0.color);
                    auto vst = collectVals([&](Layer& lk) -> std::string {
                        const auto& st = lk.curveStyles[ci];
                        return st.snstops > 0 ? std::string() : svgHex(st.color);
                    }, hs);
                    if (anyDiff(vst, m.host))
                        svgMkFrameTrack(tracks, "stroke", D, Tk, std::move(vst), st, false, { ci });
                }
                // stroke-opacity / stroke-width(与描边渐变兼容)
                {
                    const std::string ho = svgNum(st0.opacity);
                    auto vo = collectVals([&](Layer& lk) -> std::string {
                        return svgNum(lk.curveStyles[ci].opacity);
                    }, ho);
                    if (anyDiff(vo, m.host))
                        svgMkFrameTrack(tracks, "stroke-opacity", D, Tk, std::move(vo), st, false, { ci });
                    const std::string hw = svgNum(st0.size);
                    auto vw = collectVals([&](Layer& lk) -> std::string {
                        return svgNum(lk.curveStyles[ci].size);
                    }, hw);
                    if (anyDiff(vw, m.host))
                        svgMkFrameTrack(tracks, "stroke-width", D, Tk, std::move(vw), st, false, { ci });
                }

                // 锚点几何: 优先仿射(残差<0.5px)→animateTransform(纯平移/缩放/
                // 旋转单轨道优先, 复合=translate→rotate→scale 三条 additive);
                // 仿射不成立且各帧 d 串命令同构→animate d 轨道; 再失败跳过。
                const auto& a0 = hb->curveAnchors[ci];
                const bool rect0 = ci < (int)hb->curveIsRect.size() && hb->curveIsRect[ci];
                std::string dHost;
                svgPathBody(dHost, a0, cw, ch, !open0, rect0);
                const std::string seq0 = svgFrameCmdSeq(dHost);
                std::vector<float> aff(6 * N, 0.f);
                std::vector<std::string> dvals(N);
                bool affOk = true, dOk = true;
                {
                    float cur[6] = { 1.f, 0.f, 0.f, 0.f, 1.f, 0.f };
                    std::string dprev = dHost;
                    for (int k = 0; k < N; ++k) {
                        if (k == m.host) {
                            dvals[k] = dHost;
                            continue;
                        }
                        Layer* lk = frameLayer(k);
                        if (!lk) {   // 缺失帧: 沿用最近几何(display=none 遮蔽)
                            for (int i = 0; i < 6; ++i) aff[k * 6 + i] = cur[i];
                            dvals[k] = dprev;
                            continue;
                        }
                        const auto& ak = lk->curveAnchors[ci];
                        if (affOk) {
                            float mk[6];
                            if (svgSolveAffine(a0, ak, cw, ch, mk) < 0.5) {
                                for (int i = 0; i < 6; ++i) { aff[k * 6 + i] = mk[i]; cur[i] = mk[i]; }
                            } else affOk = false;
                        }
                        if (dOk) {
                            const bool rectk = ci < (int)lk->curveIsRect.size() && lk->curveIsRect[ci];
                            const bool openk = ci < (int)lk->curveOpen.size() && lk->curveOpen[ci];
                            if (rectk == rect0 && openk == open0) {
                                std::string d;
                                svgPathBody(d, ak, cw, ch, !openk, rectk);
                                if (svgFrameCmdSeq(d) == seq0) { dvals[k] = d; dprev = d; }
                                else dOk = false;
                            } else dOk = false;
                        }
                        if (!affOk && !dOk) break;
                    }
                    for (int i = 0; i < 6; ++i) aff[m.host * 6 + i] = (i == 0 || i == 4) ? 1.f : 0.f;
                }
                auto nearEq = [](float v, float r) { return std::abs(v - r) < 1e-3f; };
                if (affOk) {
                    bool anyXform = false;
                    for (int k = 0; k < N && !anyXform; ++k) {
                        const float* mk = &aff[k * 6];
                        anyXform = !(nearEq(mk[0], 1.f) && nearEq(mk[1], 0.f) && nearEq(mk[2], 0.f)
                                     && nearEq(mk[3], 0.f) && nearEq(mk[4], 1.f) && nearEq(mk[5], 0.f));
                    }
                    if (anyXform) {
                        bool allTrans = true, allRot = true, allUni = true;
                        for (int k = 0; k < N; ++k) {
                            const float* mk = &aff[k * 6];
                            allTrans &= nearEq(mk[0], 1.f) && nearEq(mk[1], 0.f) && nearEq(mk[3], 0.f)
                                        && nearEq(mk[4], 1.f);
                            allRot &= nearEq(mk[1], -mk[3]) && nearEq(mk[0], mk[4])
                                      && nearEq(mk[0] * mk[0] + mk[3] * mk[3], 1.f)
                                      && nearEq(mk[2], 0.f) && nearEq(mk[5], 0.f);
                            allUni &= nearEq(mk[1], 0.f) && nearEq(mk[3], 0.f) && nearEq(mk[0], mk[4])
                                      && nearEq(mk[2], 0.f) && nearEq(mk[5], 0.f);
                        }
                        std::vector<std::string> vals(N);
                            if (allTrans) {
                                for (int k = 0; k < N; ++k)
                                    vals[k] = svgNum(aff[k * 6 + 2]) + "," + svgNum(aff[k * 6 + 5]);
                                svgMkFrameTrack(tracks, "translate", D, Tk, std::move(vals), st, false, { ci });
                            } else if (allRot) {
                                for (int k = 0; k < N; ++k)
                                    vals[k] = svgNum(std::atan2(aff[k * 6 + 3], aff[k * 6 + 0])
                                                     * (float)(180.0 / 3.14159265358979323846));
                                svgMkFrameTrack(tracks, "rotate", D, Tk, std::move(vals), st, false, { ci });
                            } else if (allUni) {
                                for (int k = 0; k < N; ++k) vals[k] = svgNum(aff[k * 6 + 0]);
                                svgMkFrameTrack(tracks, "scale", D, Tk, std::move(vals), st, false, { ci });
                            } else {
                                // 复合: M=T(tx,ty)·R(θ)·S(sx,sy), 三条 additive(sum)
                                // 轨道(SMIL 文档序 post-multiplied: base×T×R×S)
                                std::vector<std::string> vt(N), vr(N), vs(N);
                                for (int k = 0; k < N; ++k) {
                                    const float* mk = &aff[k * 6];
                                    float theta = std::atan2(mk[3], mk[0]);
                                    float sx = std::hypot(mk[0], mk[3]);
                                    float sy = mk[4] * std::cos(theta) - mk[1] * std::sin(theta);
                                    vt[k] = svgNum(mk[2]) + "," + svgNum(mk[5]);
                                    vr[k] = svgNum(theta * (float)(180.0 / 3.14159265358979323846));
                                    vs[k] = svgNum(sx) + "," + svgNum(sy);
                                }
                                svgMkFrameTrack(tracks, "translate", D, Tk, std::move(vt), st, true, { ci });
                                svgMkFrameTrack(tracks, "rotate", D, Tk, std::move(vr), st, true, { ci });
                                svgMkFrameTrack(tracks, "scale", D, Tk, std::move(vs), st, true, { ci });
                            }
                        }
                } else if (dOk && anyDiff(dvals, m.host)) {
                    svgMkFrameTrack(tracks, "d", D, Tk, std::move(dvals), st, false, { ci });
                }
            // (#3085 F11-问题3, F10口径) 显隐轨道合并: 层级(独显/删除/缺失→none)
            // OR 素材级(该帧曲线填充与描边均不可见) → none。此前只按层级判定,
            // 素材显隐(alpha=0 物化帧)捕捉不到 → 静态发射素材恒可见 → 重载后
            // 光栅化/底图全部帧素材叠加残留重叠(风主#15482)。发射形态=SMIL 标准:
            // 静态 display="none"(emitPath) + animate display 恢复显示。
            {
                std::vector<std::string> cdv = dv;
                auto fillVisible = [](const Layer::VectorStyle& s) {
                    for (int q = 0; q < s.nstops && q < 16; q++)
                        if (s.stopCol[q * 4 + 3] > 0) return true;
                    return s.gc1[3] > 0 || s.gc2[3] > 0;
                };
                auto strokeVisible = [](const Layer::VectorStyle& s) {
                    return s.size > 0.f && s.opacity > 0.f;
                };
                for (int k = 0; k < N; ++k) {
                    if (cdv[k] == "none") continue;
                    Layer* lk = frameLayer(k);
                    const Layer::VectorStyle& sk = lk ? lk->curveStyles[ci] : st0;
                    if (!lk || (!fillVisible(sk) && !strokeVisible(sk))) cdv[k] = "none";
                }
                bool anyShow = false;
                for (int k = 0; k < N; ++k)
                    if (cdv[k] != "none") { anyShow = true; break; }
                if (anyShow)
                    svgMkFrameTrack(tracks, "display", D, Tk, std::move(cdv), dst, false, { ci });
            }
            }
            // (#3063 F2a) 无差异素材兜底: 全帧同值素材(含单帧素材组)无任何
            // 轨道→重载侧采样时刻并集缺帧时刻/无命中→帧结构丢失。选宿主层
            // 首条有效曲线的主属性生成恒值轨道(values 全同, keyTimes=帧时刻
            // 全覆盖; 求值=宿主帧原值零视觉变化)。
            if (tracks.size() == trBase) {
                for (int ci = 0; ci < nc && tracks.size() == trBase; ++ci) {
                    if (hb->curveAnchors[ci].size() < 2) continue;
                    if (ci < (int)hb->curveInverted.size() && hb->curveInverted[ci])
                        continue;
                    const auto& st0 = hb->curveStyles[ci];
                    const bool open0 = ci < (int)hb->curveOpen.size() && hb->curveOpen[ci];
                    if (st0.gradFill && st0.gc1[0] == st0.gc2[0] && st0.gc1[1] == st0.gc2[1]
                        && st0.gc1[2] == st0.gc2[2] && !open0) {
                        std::vector<std::string> vf(N, svgHex(st0.gc1));
                        svgMkFrameTrack(tracks, "fill", D, Tk, std::move(vf),
                                        st, false, { ci });
                    } else {
                        std::vector<std::string> vo(N, svgNum(st0.opacity));
                        svgMkFrameTrack(tracks, "stroke-opacity", D, Tk, std::move(vo),
                                        st, false, { ci });
                    }
                }
            }
        } else if (hb->isTextLayer || !hb->pixels.empty()) {
            // ── 文本/图像素材: opacity/translate 轨道(其余属性差异=兼容口径
            // 只取宿主帧值); opacity=replace 绝对值, translate=additive 相对
            // 宿主帧位移(基变换链含 rotate/scale 时 post-multiplied 保序)。
            std::vector<svganim::Track> own;
            {
                std::vector<std::string> vo(N);
                std::string prev = svgNum(hb->opacity);
                for (int k = 0; k < N; ++k) {
                    Layer* lk = m.frames[k];
                    vo[k] = (lk && layerVisible(lk)) ? svgNum(lk->opacity) : prev;
                    prev = vo[k];
                }
                for (int k = 0; k < (int)vo.size(); ++k)
                    if (k != m.host && vo[k] != vo[m.host]) {
                        svgMkFrameTrack(own, "opacity", D, Tk, std::move(vo), st, false, {});
                        break;
                    }
            }
            {
                std::vector<std::string> vt(N);
                float pdx = 0.f, pdy = 0.f;
                bool chTr = false;
                for (int k = 0; k < N; ++k) {
                    Layer* lk = m.frames[k];
                    if (lk && k != m.host) {
                        float dx = lk->effOffX() - hb->effOffX();
                        float dy = lk->effOffY() - hb->effOffY();
                        if (std::abs(dx) > 0.01f || std::abs(dy) > 0.01f) chTr = true;
                        if (layerVisible(lk)) { pdx = dx; pdy = dy; }
                    }
                    vt[k] = svgNum(pdx) + "," + svgNum(pdy);
                }
                if (chTr)
                    svgMkFrameTrack(own, "translate", D, Tk, std::move(vt), st, true, {});
            }
            if (anyHidden)
                svgMkFrameTrack(own, "display", D, Tk, dv, dst, false, {});
            std::string animCh;
            for (const auto& tr : own) animCh += "    " + svganim::synthSmilElement(tr) + "\n";
            if (!animCh.empty()) hostAnimChild[hb] = std::move(animCh);
        }
        // (#3063 F2) per-host 分表: 本素材循环内新增的曲线轨道(文本/图像走
        // own 不入 tracks)=该素材宿主层专属轨道副本(播放装载按宿主层求值)
        if (perHostTracks && tracks.size() > trBase)
            (*perHostTracks)[hb].assign(tracks.begin() + (long)trBase, tracks.end());
    }
    return tracks;
}
} // namespace

// 主线程构建当前文档SVG文本(只读图层数据; 异步保存由工作线程落盘)
static std::string editorBuildSvgDocument() {
    auto& ctx = g_ctx;
    const float cw = (float)ctx.canvasW, ch = (float)ctx.canvasH;

    // (#3037 #15372风主令) SVG 对等转换: 打开的 SVG 未经编辑(栈签名=导入快照)
    // → 逐字节输出源文档(含注释/原文顺序/动画等全部保真)。
    // (#3042 S3) 动画编辑解耦: 曲线未编辑但轨道被编辑(轨道表签名≠导入快照)
    // → svgSourceRaw 原位重生成动画元素(其余原文保真)。
    {
        bool animsEdited = !ctx.svgAnims.empty() &&
                           svganim::tracksSignature(ctx.svgAnims) != ctx.svgAnimsSig;
        if (!ctx.svgSourceRaw.empty() && svgStackSignature(ctx) == ctx.svgSourceSig) {
            if (!animsEdited) return ctx.svgSourceRaw;
            return svgAnimRegenInSource(ctx);
        }
    }

    std::string defs, body;
    int gid = 0;

    // ── S4 (#3055): 帧动画工程 → 帧差异 SMIL 合成 ──
    // SVG 动画工程(S3 转换, svgAnimFrames)或开启帧动画(animMode)且有帧组:
    // 未编辑旁路已在上方短路; 编辑过→全重生成 body, 帧间差异合成 SMIL 轨道
    // 注入宿主帧层元素子级, 非宿主帧层不重复发射(几何/样式只进轨道 values)。
    // 蒙版/调色/帧元数据/加密/音频本就不参与导出(只取兼容数据)。
    std::vector<svganim::Track> frameTracks;
    std::set<Layer*> frameHosts;
    std::map<Layer*, std::string> hostAnimChild;
    if ((ctx.svgAnimFrames || ctx.animMode) && ctx.animFrameCount() > 0)
        frameTracks = svgFrameDiffTracks(ctx, frameHosts, hostAnimChild);

    for (auto& l : ctx.layers) {
        if (!l || !l->visible || l->opacity <= 0.f) continue;
        // 帧差异素材的非宿主帧层: 几何/样式只进轨道 values, 不重复发射
        if (!frameHosts.empty() && l->frame >= 0 && !frameHosts.count(l.get()))
            continue;

        if (l->isCurveLayer && !l->curveAnchors.empty()) {
            std::vector<SvgPathItem> items;
            std::vector<int> itemCi;   // (#3042) item序→曲线ci(动画轨道目标映射)
            int lastFill = -1;
            for (size_t ci = 0; ci < l->curveAnchors.size(); ci++) {
                const auto& a = l->curveAnchors[ci];
                if (a.size() < 2) continue;
                bool open = ci < l->curveOpen.size() && l->curveOpen[ci];
                bool inv  = ci < l->curveInverted.size() && l->curveInverted[ci];
                bool rect = ci < l->curveIsRect.size() && l->curveIsRect[ci];
                const Layer::VectorStyle st = (ci < l->curveStyles.size())
                        ? l->curveStyles[ci] : Layer::VectorStyle{};
                const bool stroke = st.size > 0.01f && st.opacity > 0.01f;
                const bool fill = !open && st.gradFill && (st.gc1[3] > 0 || st.gc2[3] > 0);

                if (inv) {   // 反相闭合线框=挖孔 → 并入上一条填充路径(奇偶规则)
                    std::string hole;
                    svgPathBody(hole, a, cw, ch, true, rect);
                    if (lastFill >= 0) {
                        items[lastFill].d += " " + hole;
                        if (items[lastFill].attrs.find("fill-rule") == std::string::npos)
                            items[lastFill].attrs += " fill-rule=\"evenodd\"";
                    } else {
                        items.push_back({" fill=\"none\"", hole});
                        itemCi.push_back((int)ci);
                    }
                    continue;
                }

                std::string d, attrs;
                svgPathBody(d, a, cw, ch, !open, rect);
                // (#3065 F4) 帧差异渐变发射: 素材组渐变轨道(fill-g1/g2/fill-gpos)
                // 存在→path 填充=渐变结构(宿主帧参数; 纯色宿主=双stop同色退化),
                // fill-g1/g2→stop 的 stop-color 轨道(fcc-stop 标记=重载映射回
                // fill-g1/g2), fill-gpos→fcc-gpos 端点轨道(浏览器忽略, fcc往返)。
                auto animFromGradTrack = [](const svganim::Track& tr, const char* attrName,
                                            const char* extra) {
                    std::string vals, kts;
                    // (#3085 F11-问题2) paced 仅 animateMotion 合法(stop-color=
                    // animateColor 默认 discrete), 预折算 linear + 等速等价 keyTimes
                    const bool isPaced = !tr.keys.empty() && tr.keys[0].calcMode == 3;
                    const std::vector<float> ktLin =
                        isPaced ? svganim::pacedToLinearTimes(tr.keys) : std::vector<float>();
                    for (size_t i = 0; i < tr.keys.size(); i++) {
                        vals += (vals.empty() ? "" : ";") + tr.keys[i].value;
                        const float kt = (isPaced && i < ktLin.size()) ? ktLin[i]
                                                                       : tr.keys[i].t;
                        char ktBuf[24];
                        snprintf(ktBuf, sizeof ktBuf, "%.6g", (double)kt);
                        kts += (kts.empty() ? "" : ";") + std::string(ktBuf);
                    }
                    // (#3067 F5) calcMode/循环全口径(帧级interp→1=discrete 0=linear
                    // 2=spline带keySplines; 3=paced 预折算为 linear+等价 keyTimes,
                    // #3085: animate/animateTransform 禁 paced=非法值退化离散)
                    const int cm = tr.keys.empty() ? 0 : tr.keys[0].calcMode;
                    std::string s = std::string("<animate attributeName=\"") + attrName
                         + "\" values=\"" + vals + "\" keyTimes=\"" + kts + "\" dur=\""
                         + svgNum(tr.dur) + "s\" calcMode=\""
                         + (cm == 1 ? "discrete" : cm == 2 ? "spline" : "linear")
                         + "\"";
                    if (cm == 2) {   // keySplines(段k=帧k→k+1)
                        s += " keySplines=\"";
                        for (size_t i = 0; i + 1 < tr.keys.size(); i++) {
                            char sp[80];
                            snprintf(sp, sizeof sp, "%s%g %g %g %g", i ? "; " : "",
                                     tr.keys[i].spline[0], tr.keys[i].spline[1],
                                     tr.keys[i].spline[2], tr.keys[i].spline[3]);
                            s += sp;
                        }
                        s += "\"";
                    }
                    if (tr.repeatCount < 0) s += " repeatCount=\"indefinite\"";
                    else if (tr.repeatCount > 1)
                        s += " repeatCount=\"" + std::to_string(tr.repeatCount) + "\"";
                    if (isPaced) {   // (#3085 F11-问题2修法D) 等速标记+折算前帧边界
                        s += " fcc-interp=\"4\" fcc-fr=\"";
                        for (size_t i = 0; i < tr.keys.size(); i++) {
                            const auto& k = tr.keys[i];
                            const bool holdTail = (i > 0 && i + 1 == tr.keys.size() &&
                                                   std::abs((double)k.t - 1.0) < 1e-6 &&
                                                   k.value == tr.keys[i - 1].value);
                            if (holdTail) break;
                            char fb[24];
                            snprintf(fb, sizeof fb, "%s%.6g", i ? ";" : "", (double)k.t);
                            s += fb;
                        }
                        s += "\"";
                    }
                    s += std::string(extra) + "/>";
                    return s;
                };
                // (#3085 F11-问题3, F10口径) 素材显隐基值: fill-opacity 轨(含 ci)
                // 首个非 0 帧值=素材原色透明度。静态发射用基值——显隐帧的 alpha=0
                // (display 物化/素材本身隐)不得成为导出静态基态, 否则重载侧乘子链
                // (基态×帧值/基值)恒 0 = 该素材后续帧永不显示; 显隐由 display 轨
                // + fill-opacity 轨(帧绝对值)表达。-1=无轨/全 0(恒隐, 基态 0 正确)。
                auto matBaseFillOp = [&](int c) -> float {
                    for (const auto& tr : frameTracks) {
                        if (tr.attribute != "fill-opacity" || tr.keys.empty()) continue;
                        if (std::find(tr.targetCurves.begin(), tr.targetCurves.end(), c)
                            == tr.targetCurves.end()) continue;
                        for (const auto& kk : tr.keys) {
                            float v = (float)atof(kk.value.c_str());
                            if (v > 1e-3f) return v;
                        }
                        break;
                    }
                    return -1.f;
                };
                auto emitGradFrameTracks = [&](const Layer::VectorStyle& st,
                                               std::string& fillAttr) -> bool {
                    const svganim::Track* tg1 = nullptr;
                    const svganim::Track* tg2 = nullptr;
                    const svganim::Track* tgp = nullptr;
                    for (const auto& tr : frameTracks) {
                        if (tr.keys.empty()) continue;
                        if (std::find(tr.targetCurves.begin(), tr.targetCurves.end(), (int)ci)
                            == tr.targetCurves.end()) continue;
                        if (tr.attribute == "fill-g1") tg1 = &tr;
                        else if (tr.attribute == "fill-g2") tg2 = &tr;
                        else if (tr.attribute == "fill-gpos") tgp = &tr;
                    }
                    if (!tg1 && !tg2 && !tgp) return false;
                    const float ax = st.gx1 * cw, ay = st.gy1 * ch;
                    const float bx = st.gx2 * cw, by = st.gy2 * ch;
                    const std::string id = "g" + std::to_string(++gid);
                    std::string s0 = "<stop offset=\"0\" stop-color=\"" + svgHex(st.gc1) + "\"";
                    {   // (#3085 F11-问题3) 显隐物化(alpha=0)基态还原=素材原色透明度
                        float fo = st.gc1[3] / 255.f;
                        if (st.gc1[3] == 0) {
                            float mb = matBaseFillOp((int)ci);
                            if (mb >= 0.f) fo = mb;
                        }
                        if (fo < 0.999f) s0 += " stop-opacity=\"" + svgNum(fo) + "\"";
                    }
                    std::string s1 = "<stop offset=\"1\" stop-color=\"" + svgHex(st.gc2) + "\"";
                    {   // (#3085 F11-问题3) 显隐物化(alpha=0)基态还原
                        float fo = st.gc2[3] / 255.f;
                        if (st.gc2[3] == 0) {
                            float mb = matBaseFillOp((int)ci);
                            if (mb >= 0.f) fo = mb;
                        }
                        if (fo < 0.999f) s1 += " stop-opacity=\"" + svgNum(fo) + "\"";
                    }
                    s0 += tg1 ? ">" + animFromGradTrack(*tg1, "stop-color", " fcc-stop=\"0\"") + "</stop>" : "/>";
                    s1 += tg2 ? ">" + animFromGradTrack(*tg2, "stop-color", " fcc-stop=\"1\"") + "</stop>" : "/>";
                    defs += "    <linearGradient id=\"" + id + "\" gradientUnits=\"userSpaceOnUse\" x1="
                          + svgNum(ax) + " y1=" + svgNum(ay) + " x2=" + svgNum(bx)
                          + " y2=" + svgNum(by) + ">" + s0 + s1;
                    if (tgp) defs += animFromGradTrack(*tgp, "fcc-gpos", "");
                    defs += "</linearGradient>\n";
                    fillAttr = " fill=\"url(#" + id + ")\"";
                    return true;
                };
                if (fill) {
                    std::string gfill;
                    if (emitGradFrameTracks(st, gfill)) {
                        attrs += gfill;
                    } else {
                    const bool same = st.gc1[0]==st.gc2[0] && st.gc1[1]==st.gc2[1] &&
                                     st.gc1[2]==st.gc2[2] && st.gc1[3]==st.gc2[3];
                    if (same) {
                        attrs += " fill=\"" + svgHex(st.gc1) + "\"";
                        float fo = st.gc1[3] / 255.f;   // (#3085 F11-问题3) 基态还原
                        if (st.gc1[3] == 0) {
                            float mb = matBaseFillOp((int)ci);
                            if (mb >= 0.f) fo = mb;
                        }
                        if (fo < 0.999f) attrs += " fill-opacity=\"" + svgNum(fo) + "\"";
                    } else if (st.svg && st.nstops >= 2) {
                        // (#3039) SVG来源: A4旁路stop表全量还原(>2 stop色相转折
                        // 保真, =2与gc1/gc2等价); 径向焦点/spreadMethod一并还原
                        float ax = st.gx1*cw, ay = st.gy1*ch, bx = st.gx2*cw, by = st.gy2*ch;
                        std::string id = "g" + std::to_string(++gid);
                        std::string stops;
                        for (int i = 0; i < st.nstops && i < Layer::VectorStyle::kMaxStops; i++) {
                            char sb[112];
                            snprintf(sb, sizeof sb,
                                     "<stop offset=\"%.4g\" stop-color=\"#%02X%02X%02X\" stop-opacity=\"%.3f\"/>",
                                     st.stopPos[i], st.stopCol[i*4], st.stopCol[i*4+1],
                                     st.stopCol[i*4+2], st.stopCol[i*4+3] / 255.0);
                            stops += sb;
                        }
                        std::string spreadAttr;
                        if (st.spread == 1) spreadAttr = " spreadMethod=\"reflect\"";
                        else if (st.spread == 2) spreadAttr = " spreadMethod=\"repeat\"";
                        if (st.gradMode == 1) {
                            float r = std::sqrt((bx-ax)*(bx-ax) + (by-ay)*(by-ay));
                            defs += "    <radialGradient id=\"" + id + "\" gradientUnits=\"userSpaceOnUse\" cx="
                                  + svgNum(ax) + " cy=" + svgNum(ay) + " r=" + svgNum(r > 0.01f ? r : 1.f);
                            if (st.fx > -1e29f)   // (#3039) 径向焦点旁路还原(哨兵=无)
                                defs += " fx=" + svgNum(st.fx*cw) + " fy=" + svgNum(st.fy*ch);
                            defs += spreadAttr + ">" + stops + "</radialGradient>\n";
                        } else {   // 角度渐变无SVG对应 → 线性端点近似(stop表仍全量)
                            defs += "    <linearGradient id=\"" + id + "\" gradientUnits=\"userSpaceOnUse\" x1="
                                  + svgNum(ax) + " y1=" + svgNum(ay) + " x2=" + svgNum(bx) + " y2=" + svgNum(by)
                                  + spreadAttr + ">" + stops + "</linearGradient>\n";
                        }
                        attrs += " fill=\"url(#" + id + ")\"";
                    } else {
                        float ax = st.gx1*cw, ay = st.gy1*ch, bx = st.gx2*cw, by = st.gy2*ch;
                        std::string id = "g" + std::to_string(++gid);
                        char stop0[96], stop1[96];
                        snprintf(stop0, sizeof stop0, "<stop offset=\"0\" stop-color=\"%s\" stop-opacity=\"%.3f\"/>",
                                 svgHex(st.gc1).c_str(), st.gc1[3]/255.0);
                        snprintf(stop1, sizeof stop1, "<stop offset=\"1\" stop-color=\"%s\" stop-opacity=\"%.3f\"/>",
                                 svgHex(st.gc2).c_str(), st.gc2[3]/255.0);
                        if (st.gradMode == 1) {
                            float r = std::sqrt((bx-ax)*(bx-ax) + (by-ay)*(by-ay));
                            defs += "    <radialGradient id=\"" + id + "\" gradientUnits=\"userSpaceOnUse\" cx="
                                  + svgNum(ax) + " cy=" + svgNum(ay) + " r=" + svgNum(r > 0.01f ? r : 1.f) + ">"
                                  + stop0 + stop1 + "</radialGradient>\n";
                        } else {   // 角度渐变无SVG对应 → 线性端点近似
                            defs += "    <linearGradient id=\"" + id + "\" gradientUnits=\"userSpaceOnUse\" x1="
                                  + svgNum(ax) + " y1=" + svgNum(ay) + " x2=" + svgNum(bx) + " y2=" + svgNum(by) + ">"
                                  + stop0 + stop1 + "</linearGradient>\n";
                        }
                        attrs += " fill=\"url(#" + id + ")\"";
                    }
                    }
                    lastFill = (int)items.size();
                } else {
                    attrs += " fill=\"none\"";
                }
                if (stroke) {
                    // (#3039) SVG来源且描边渐变(snstops>0): stops表+端点(sgx)还原,
                    // 替换单色近似; fcc自绘曲线保持单色
                    if (st.svg && st.snstops > 0) {
                        float sAx = st.sgx[0]*cw, sAy = st.sgx[1]*ch;
                        float sBx = st.sgx[2]*cw, sBy = st.sgx[3]*ch;
                        std::string sid = "g" + std::to_string(++gid);
                        std::string sstops;
                        for (int i = 0; i < st.snstops && i < Layer::VectorStyle::kMaxStops; i++) {
                            char sb[112];
                            snprintf(sb, sizeof sb,
                                     "<stop offset=\"%.4g\" stop-color=\"#%02X%02X%02X\" stop-opacity=\"%.3f\"/>",
                                     st.sstopPos[i], st.sstopCol[i*4], st.sstopCol[i*4+1],
                                     st.sstopCol[i*4+2], st.sstopCol[i*4+3] / 255.0);
                            sstops += sb;
                        }
                        if (st.smode == 1) {
                            float r = std::sqrt((sBx-sAx)*(sBx-sAx) + (sBy-sAy)*(sBy-sAy));
                            defs += "    <radialGradient id=\"" + sid + "\" gradientUnits=\"userSpaceOnUse\" cx="
                                  + svgNum(sAx) + " cy=" + svgNum(sAy) + " r=" + svgNum(r > 0.01f ? r : 1.f)
                                  + ">" + sstops + "</radialGradient>\n";
                        } else {
                            defs += "    <linearGradient id=\"" + sid + "\" gradientUnits=\"userSpaceOnUse\" x1="
                                  + svgNum(sAx) + " y1=" + svgNum(sAy) + " x2=" + svgNum(sBx) + " y2=" + svgNum(sBy)
                                  + ">" + sstops + "</linearGradient>\n";
                        }
                        attrs += " stroke=\"url(#" + sid + ")\"";
                    } else {
                        attrs += " stroke=\"" + svgHex(st.color) + "\"";
                    }
                    attrs += " stroke-width=\"" + svgNum(st.size) + "\"";
                    if (st.opacity < 1.f) attrs += " stroke-opacity=\"" + svgNum(st.opacity) + "\"";
                    if (st.svg) {
                        // (#3039) cap/join/miter/dash 原值还原(SVG来源); fcc自绘
                        // 曲线保持 round 固定口径(边线=dab画笔模型)
                        static const char* kCapName[3] = {"butt", "round", "square"};
                        static const char* kJoinName[3] = {"miter", "round", "bevel"};
                        int capI = st.cap < 0 || st.cap > 2 ? 1 : st.cap;
                        int joinI = st.join < 0 || st.join > 2 ? 1 : st.join;
                        attrs += std::string(" stroke-linecap=\"") + kCapName[capI] + "\"";
                        attrs += std::string(" stroke-linejoin=\"") + kJoinName[joinI] + "\"";
                        if (joinI == 0 && std::abs(st.miter - 4.f) > 0.001f)
                            attrs += " stroke-miterlimit=\"" + svgNum(st.miter) + "\"";
                        if (st.dashCount > 0) {
                            std::string da;
                            for (int i = 0; i < st.dashCount && i < 8; i++)
                                da += (i ? " " : "") + svgNum(st.dash[i]);
                            attrs += " stroke-dasharray=\"" + da + "\"";
                            if (st.dashOff > 0.001f)
                                attrs += " stroke-dashoffset=\"" + svgNum(st.dashOff) + "\"";
                        }
                    } else {
                        attrs += " stroke-linecap=\"round\" stroke-linejoin=\"round\"";
                    }
                }
                // (#3039) SVG来源: fill-rule/paint-order 旁路还原
                if (st.svg && st.fillRule == 1 && fill)
                    attrs += " fill-rule=\"evenodd\"";
                // nanosvg默认paint-order编码(F,S,M)=0|2<<2|1<<4=24, 非默认才输出
                if (st.svg && st.paintOrder != 24 && (fill || stroke)) {
                    // nanosvg 3×2bit: 低位字段最先画; SVG paint-order=先列先画。
                    // fill+stroke拆分对(sibling)的次序=fill条在先(近似默认序),
                    // 属性值仍无损还原在首条上
                    static const char* kPoName[3] = {"fill", "markers", "stroke"};
                    std::string po;
                    for (int shift = 0; shift <= 4; shift += 2) {
                        int f = (st.paintOrder >> shift) & 3;
                        if (f > 2) f = 0;
                        if (!po.empty()) po += " ";
                        po += kPoName[f];
                    }
                    attrs += " paint-order=\"" + po + "\"";
                }
                items.push_back({attrs, d});
                itemCi.push_back((int)ci);
            }
            std::string gattr;
            if (l->opacity < 1.f) gattr += " opacity=\"" + svgNum(l->opacity) + "\"";
            // (#3046) 导出位置=有效偏移(effOff含offset平移, 所见即所得)
            if (std::abs(l->effOffX()) > 0.01f || std::abs(l->effOffY()) > 0.01f)
                gattr += " transform=\"translate(" + svgNum(l->effOffX()) + "," + svgNum(l->effOffY()) + ")\"";
            if (!items.empty()) {
                // (#3042 S3) SVG来源层动画轨道全量重生成(全重生成路径已丢弃
                // svgSourceRaw → ctx.svgAnims 为权威表): 目标本层曲线的轨道=
                // 子元素嵌入(SMIL 嵌入语义=父元素目标, 剥 href); 无曲线目标
                // 的轨道(组/文本元素动画)=文档级 href 引用。手绘层零掺入。
                bool svgOrigin = false;
                for (const auto& st : l->curveStyles) if (st.svg) { svgOrigin = true; break; }
                const std::string ind = gattr.empty() ? "  " : "    ";
                auto animChildrenFor = [&](int ci) -> std::string {
                    std::string s;
                    auto emitTr = [&](const svganim::Track& tr) {
                        if (tr.keys.empty() || ci < 0) return;
                        if (std::find(tr.targetCurves.begin(), tr.targetCurves.end(), ci)
                            == tr.targetCurves.end()) return;
                        std::string el = svganim::synthSmilElement(tr);
                        if (!tr.targetId.empty()) {   // 嵌入=父目标, 剥 href 重定向
                            std::string h = " href=\"#" + tr.targetId + "\"";
                            size_t hp = el.find(h);
                            if (hp != std::string::npos) el.erase(hp, h.size());
                        }
                        s += ind + "  " + el + "\n";
                    };
                    if (svgOrigin && !ctx.svgAnims.empty())
                        for (const auto& tr : ctx.svgAnims) emitTr(tr);
                    // S4 (#3055): 帧差异轨道(不限 SVG 来源, 纯 fcc 帧动画同样注入);
                    // (#3065 F4) fill-g* 渐变轨道已嵌宿主渐变结构 stop/gradient, 不进 path 子级
                    for (const auto& tr : frameTracks) {
                        if (tr.attribute.rfind("fill-g", 0) == 0) continue;
                        emitTr(tr);
                    }
                    return s;
                };
                auto emitPath = [&](size_t ii, const char* ind2) {
                    std::string ch = (ii < itemCi.size()) ? animChildrenFor(itemCi[ii]) : std::string();
                    if (ch.empty()) {
                        body += std::string(ind2) + "<path" + items[ii].attrs + " d=\"" + items[ii].d + "\"/>\n";
                    } else {
                        body += std::string(ind2) + "<path" + items[ii].attrs + " d=\"" + items[ii].d + "\">\n";
                        body += ch;
                        body += std::string(ind2) + "</path>\n";
                    }
                };
                if (gattr.empty()) {
                    for (size_t ii = 0; ii < items.size(); ii++) emitPath(ii, "  ");
                } else {
                    body += "  <g" + gattr + ">\n";
                    for (size_t ii = 0; ii < items.size(); ii++) emitPath(ii, "    ");
                    body += "  </g>\n";
                }
                if (svgOrigin && !ctx.svgAnims.empty()) {
                    for (const auto& tr : ctx.svgAnims) {
                        if (tr.keys.empty() || !tr.targetCurves.empty()) continue;
                        body += "  " + svganim::synthSmilElement(tr) + "\n";   // href 引用
                    }
                }
            }
            continue;
        }

        if (l->isTextLayer && !l->textItems.empty()) {
            // (#3037 X9风主令) 文本层→<text>: 排版行(it.lines=画布px定位)逐行
            // tspan, 字体/字号/粗细/斜体/字距/颜色+透明度映射; 阴影/加边为
            // fcc 特有(SVG 无对等属性, svg-todo X5 系)。图层 opacity/offset→g。
            std::string gattr;
            if (l->opacity < 1.f) gattr += " opacity=\"" + svgNum(l->opacity) + "\"";
            // (#3046) 导出位置=有效偏移(effOff含offset平移, 所见即所得)
            if (std::abs(l->effOffX()) > 0.01f || std::abs(l->effOffY()) > 0.01f)
                gattr += " transform=\"translate(" + svgNum(l->effOffX()) + "," + svgNum(l->effOffY()) + ")\"";
            // S4 (#3055): 素材帧差异轨道(opacity/translate/display)注入 <g> 子级;
            // 有轨道时恒包 <g>(gattr 空=裸 <g>)作宿主(多 textItem 须整层受控)
            const std::string* hostAnim = nullptr;
            {
                auto it = hostAnimChild.find(l.get());
                if (it != hostAnimChild.end()) hostAnim = &it->second;
            }
            const bool wrapG = !gattr.empty() || hostAnim != nullptr;
            if (wrapG) body += "  <g" + gattr + ">\n";
            std::string ind = wrapG ? "    " : "  ";
            if (hostAnim) body += *hostAnim;
            for (const auto& it : l->textItems) {
                std::string attrs = " font-family=\"" + svgXmlEsc(it.fontFamily.empty() ? "sans-serif" : it.fontFamily) +
                                    "\" font-size=\"" + svgNum(it.fontSizePx) + "\"";
                if (it.italic) attrs += " font-style=\"italic\"";
                int fw = it.bold ? std::max(700, it.weight) : it.weight;
                if (fw != 400) attrs += " font-weight=\"" + std::to_string(fw) + "\"";
                if (std::abs(it.letterSpacingPx) > 0.005f) attrs += " letter-spacing=\"" + svgNum(it.letterSpacingPx) + "\"";
                attrs += " fill=\"" + svgHex(it.color) + "\"";
                if (it.color[3] < 255) attrs += " fill-opacity=\"" + svgNum(it.color[3] / 255.f) + "\"";
                body += ind + "<text" + attrs + ">\n";
                if (!it.lines.empty()) {
                    for (const auto& ln : it.lines)
                        body += ind + "  <tspan x=\"" + svgNum(ln.x) + "\" y=\"" + svgNum(ln.y) + "\">"
                              + svgXmlEsc(ln.text) + "</tspan>\n";
                } else {
                    const char* anchor = it.textAlign == 1 ? "middle" : (it.textAlign == 2 ? "end" : "start");
                    body += ind + "  <tspan x=\"" + svgNum(it.x * cw) + "\" y=\"" +
                            svgNum(fccedit::textItemBaselinePx(it, ctx.canvasH)) + "\" text-anchor=\"" + anchor + "\">"
                            + svgXmlEsc(it.text) + "</tspan>\n";
                }
                body += ind + "</text>\n";
            }
            if (wrapG) body += "  </g>\n";
            continue;
        }

        if (!l->pixels.empty() && l->w > 0 && l->h > 0) {   // 像素层: PNG data URI内联
            std::vector<uint8_t> png;
            stbi_write_png_to_func([](void* c, void* data, int size) {
                auto* v = static_cast<std::vector<uint8_t>*>(c);
                v->insert(v->end(), (const uint8_t*)data, (const uint8_t*)data + size);
            }, &png, l->w, l->h, 4, l->pixels.data(), l->w * 4);
            if (!png.empty()) {
                // (#3037 X10) 翻转保真 + (#3039) 旋转保真: 旋转/翻转 → g transform
                // 变换链 T(off+c)·R·S·T(-c)(与 canvasToLayerLocal/渲染 MVP 同数学,
                // 绕图层中心旋转, 翻转并入 scale), image 置于局部原点原生尺寸;
                // 无变换(仅正缩放)保持 x/y=offset + width/height=缩放后尺寸(旧口径)
                bool fx = l->scaleX < 0.f, fy = l->scaleY < 0.f;
                bool rot = std::abs(l->rotation) > 0.01f;
                float wpx = (float)l->w * std::abs(l->scaleX), hpx = (float)l->h * std::abs(l->scaleY);
                std::string imgAttrs;
                if (rot || fx || fy) {
                    float cX = l->w * 0.5f, cY = l->h * 0.5f;
                    imgAttrs += " transform=\"translate(" + svgNum(l->effOffX() + cX) + "," +
                                svgNum(l->effOffY() + cY) + ")";
                    if (rot) imgAttrs += " rotate(" + svgNum(l->rotation) + ")";
                    if (fx || fy)
                        imgAttrs += " scale(" + std::string(fx ? "-1" : "1") + "," +
                                    std::string(fy ? "-1" : "1") + ")";
                    imgAttrs += " translate(" + svgNum(-cX) + "," + svgNum(-cY) + ")\"";
                    imgAttrs += " x=\"0\" y=\"0\" width=\"" + svgNum((float)l->w) +
                                "\" height=\"" + svgNum((float)l->h) + "\"";
                } else {
                    // (#3046) 无变换分支: x/y=有效偏移(所见即所得)
                    imgAttrs += " x=\"" + svgNum(l->effOffX()) + "\" y=\"" + svgNum(l->effOffY()) + "\"";
                    imgAttrs += " width=\"" + svgNum(wpx) + "\" height=\"" + svgNum(hpx) + "\"";
                }
                // S4 (#3055): 素材帧差异轨道(opacity/translate/display)注入 →
                // <image> 展开为容器(自闭合元素不可含子级)
                const std::string* hostAnim = nullptr;
                {
                    auto it = hostAnimChild.find(l.get());
                    if (it != hostAnimChild.end()) hostAnim = &it->second;
                }
                const std::string imgTail =
                    " opacity=\"" + svgNum(l->opacity) +
                    "\" href=\"data:image/png;base64," + svgBase64(png) + "\"";
                if (hostAnim)
                    body += "  <image" + imgTail + ">\n" + *hostAnim + "  </image>\n";
                else
                    body += "  <image" + imgTail + "/>\n";
            }
        }
    }

    std::string out;
    out += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    out += "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" + svgNum(cw) + "\" height=\"" +
           svgNum(ch) + "\" viewBox=\"0 0 " + svgNum(cw) + " " + svgNum(ch) + "\">\n";
    if (!defs.empty()) out += "  <defs>\n" + defs + "  </defs>\n";
    out += body;
    out += "</svg>\n";
    return out;
}

static bool editorSaveSvg(const std::string& path) {
    std::string svg = editorBuildSvgDocument();
    if (svg.empty()) return false;
    return editorWriteBytes(path, svg.data(), svg.size());
}

bool editorSave(bool saveAs) {
    auto& ctx = g_ctx;
    if (ctx.canvasW <= 0) return false;
    if (editorWriteBlockedByFcpVersion()) return false; // 高版本fcc只读保护
    // (#2678风主令·进入即时) 保存需要全量分辨率底图：等待后台补齐完成
    // （"编辑保存不允许改变分辨率"由此保证；进入编辑器本身已即时，不等解码）
    waitForEditorFullBase();

    // "保存"(非另存)时源格式不支持编码(tiff/psd/heic等) → 强制弹另存对话框默认fcp
    // (不能覆盖写原格式 — 编码器缺失会损坏源文件)
    if (!saveAs && !ctx.sourceImagePath.empty()) {
        std::string srcExt;
        auto sd = ctx.sourceImagePath.find_last_of('.');
        if (sd != std::string::npos) {
            srcExt = ctx.sourceImagePath.substr(sd + 1);
            std::transform(srcExt.begin(), srcExt.end(), srcExt.begin(), ::tolower);
        }
        static const char* const kEncodable[] = {
            "fcc", "ora", "avif", "webp", "webm", "mp4", "png", "jpg", "jpeg", "bmp", "tga", "ico", "ani", "svg", "gif"
        };
        bool encodable = false;
        for (const char* e : kEncodable) if (srcExt == e) { encodable = true; break; }
        if (!encodable) saveAs = true;
    }

    std::string outPath;
    if (saveAs || ctx.sourceImagePath.empty()) {
#ifdef _WIN32
        // Vista+ IFileSaveDialog — 默认文件名不带扩展名(按类型自动补),
        // 输入扩展名时自动切换类型, 拒绝未知扩展名
        std::string baseName;
        std::string initDir;
        if (!ctx.sourceImagePath.empty()) {
            auto slashPos = ctx.sourceImagePath.find_last_of("/\\");
            baseName = (slashPos != std::string::npos) ? ctx.sourceImagePath.substr(slashPos+1) : ctx.sourceImagePath;
            auto dotPos = baseName.find_last_of('.');
            if (dotPos != std::string::npos) baseName = baseName.substr(0, dotPos);
            // 默认目录=原文件目录
            initDir = (slashPos != std::string::npos) ? ctx.sourceImagePath.substr(0, slashPos) : "";
        }
        if (baseName.empty()) baseName = "image";
        if (initDir.empty()) initDir = fileDialogInitialDir(); // 无编辑对象回退当前查看图片目录
        int filterIndex = 0;
        auto r = editorSaveDialog(baseName, initDir, outPath, filterIndex);
        if (r == SaveDialogResult::UnsupportedExt) {
            // (#2893) 路径动态 → 稳定身份键
            g_viewer.showToast(_("不支持的扩展名: ") + outPath,
                               g_config.toastDuration, kToastColDefault,
                               "不支持的扩展名");
            return false;
        }
        if (r != SaveDialogResult::Ok) return false;
        // WebP模式由类型决定: 4=动画(图层为帧) 5=合并, 其它格式重置为自动
        if (filterIndex == 4) g_webpSaveMode = 1;
        else if (filterIndex == 5) g_webpSaveMode = 2;
        else g_webpSaveMode = 0;
#else
        outPath = ctx.sourceImagePath.empty() ? "edited.fcc" : ctx.sourceImagePath + "_edited.fcc";
#endif
    } else {
        outPath = ctx.sourceImagePath;
        // 覆盖前快照原文件 → 图片目录的 .fcc_cache/（不污染图片目录；中文路径安全）
        std::error_code ec;
        auto slashPos = outPath.find_last_of("\\/");
        std::string parent = (slashPos != std::string::npos) ? outPath.substr(0, slashPos) : std::string();
        std::string fname = (slashPos != std::string::npos) ? outPath.substr(slashPos+1) : outPath;
        if (!parent.empty()) {
            fs::path bakDir = utf8ToPath(parent) / ".fcc_cache";
            fccEnsureHiddenDir(bakDir);
            if (!ec && fs::is_directory(bakDir, ec)) {
                fs::copy_file(utf8ToPath(outPath), bakDir / utf8ToPath(fname + ".fcc_bak"),
                              fs::copy_options::overwrite_existing, ec);
            }
        }
    }

    std::string ext;
    auto dot = outPath.find_last_of('.');
    if (dot != std::string::npos) { ext = outPath.substr(dot+1); std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower); }

    // FCC多层格式 (AVIF压缩图层)
    if (ext == "fcc") {
        bool ok = editorSaveFcp(outPath);
        if (ok) { ctx.backupDirty = false; ctx.compositeDirty = true; }
        return ok;
    }
    // OpenRaster多层格式
    if (ext == "ora") {
        bool ok = editorSaveOpenRaster(outPath);
        if (ok) { ctx.backupDirty = false; ctx.compositeDirty = true; }
        return ok;
    }
    // (#15267风主令) SVG矢量格式(矢量层→path, 像素层→data URI)
    if (ext == "svg") {
        bool ok = editorSaveSvg(outPath);
        if (ok) { ctx.backupDirty = false; ctx.compositeDirty = true; }
        return ok;
    }

    // AVIF/webp/webm/mp4/ani/gif/ico/png/jpg/bmp/tga (avifc编码, 质量沿用jpegQuality映射)
    // — 通用Plan执行器
    if (ext == "avif" || ext == "webp" || ext == "webm" || ext == "mp4" ||
        ext == "ani" || ext == "gif" || ext == "ico" || ext == "png" || ext == "jpg" ||
        ext == "jpeg" || ext == "bmp" || ext == "tga") {
        // 与editorSaveToPath共享快照+执行单一代码路径
        EditorSavePlan plan = buildEditorSavePlan(outPath, ext);
        bool ok = editorSaveExecPlan(std::move(plan));
        if (ok) { ctx.backupDirty = false; ctx.compositeDirty = true; }
        return ok;
    }

    // (#15149) 插件可写回源格式(PDF 等): 工程落 .fcc + 写回目标文件
    if (editorExtIsPluginProvider(ext)) {
        bool ok = editorSavePluginFormat(outPath);
        if (ok) { ctx.backupDirty = false; ctx.compositeDirty = true; }
        return ok;
    }

    // 不支持编码的格式(或无扩展名) → 默认保存为fcc(多层无损结构)
    outPath += ".fcc";
    bool ok = editorSaveFcp(outPath);
    if (ok) { ctx.backupDirty = false; ctx.compositeDirty = true; }
    return ok;
}

// 保存到指定路径(不弹对话框) — 通用格式统一走快照执行器
// (同步语义, 供自测/外部直接调用; UI路径全部走editorSaveToPathAsync异步)
// (#2830第九批) 缩略图刷新正道=各落盘函数(writeZipFile@208/editorWriteBytes
// @3721等#13677)内editorRefreshThumbnail按已存文件重建; 不用requestThumbnail
// Update — 它在编辑器激活时直接return(#2797风主令), 退出瞬间GPU采集还会截到
// 过渡黑帧覆盖好缩略图。
bool editorSaveToPath(const std::string& path) {
    auto& ctx = g_ctx;
    if (ctx.canvasW <= 0 || path.empty()) return false;
    if (editorWriteBlockedByFcpVersion()) return false; // 高版本fcc只读保护

    std::string ext;
    auto dot = path.find_last_of('.');
    if (dot != std::string::npos) { ext = path.substr(dot+1); std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower); }

    // FCC/ORA: 专用多层快照保存器(同步实现, 内部自快照后编码)
    if (ext == "fcc") {
        bool ok = editorSaveFcp(path);
        if (ok) { ctx.backupDirty = false; ctx.compositeDirty = true; }
        return ok;
    }
    if (ext == "ora") {
        bool ok = editorSaveOpenRaster(path);
        if (ok) { ctx.backupDirty = false; ctx.compositeDirty = true; }
        return ok;
    }
    // (#15267风主令) SVG矢量格式
    if (ext == "svg") {
        bool ok = editorSaveSvg(path);
        if (ok) { ctx.backupDirty = false; ctx.compositeDirty = true; }
        return ok;
    }
    // (#15149) 插件可写回源格式(PDF 等): 工程落 .fcc + 写回目标文件
    if (editorExtIsPluginProvider(ext)) {
        bool ok = editorSavePluginFormat(path);
        if (ok) { ctx.backupDirty = false; ctx.compositeDirty = true; }
        return ok;
    }
    if (ext != "avif" && ext != "webp" && ext != "webm" && ext != "mp4" &&
        ext != "ani" && ext != "ico" && ext != "png" && ext != "jpg" &&
        ext != "jpeg" && ext != "bmp" && ext != "tga" && ext != "gif") {
        // 不支持编码的格式(或无扩展名) → 默认保存为fcc(多层无损结构)
        std::string p2 = path + ".fcc";
        bool ok = editorSaveFcp(p2);
        if (ok) { ctx.backupDirty = false; ctx.compositeDirty = true; }
        return ok;
    }
    // 通用格式: 主线程快照 + 同步执行(单一执行代码路径, 与异步共享)
    EditorSavePlan plan = buildEditorSavePlan(path, ext);
    bool ok = editorSaveExecPlan(std::move(plan));
    if (ok) { ctx.backupDirty = false; ctx.compositeDirty = true; }
    return ok;
}

// 异步保存: 主线程快照, 工作线程编码+写文件 (所有格式全部异步)
// 保存进行中再请求 → 忽略(不排队不等待, UI按钮已禁用, 此为快捷键/菜单兜底)
// (#15149) pluginTarget 非空: path=编辑工程 .fcc, 工程写完后把编辑结果写回该目标
// 插件格式文件(PDF 等; 目标≠编辑源文档时先复制底本) — "另存为 PDF"不改动原文档。
void editorSaveToPathAsync(const std::string& path,
                           const std::string& pluginTarget) {
    auto& ctx = g_ctx;
    if (ctx.canvasW <= 0 || path.empty()) return;
    if (editorWriteBlockedByFcpVersion()) return; // 高版本fcc只读保护
    // (#2678) 保存快照读layer->pixels — 在飞笔画异步回读先落地(最后笔画不丢)
    editorFlushPendingStrokeReadbacks();
    if (editorIsSaving()) {
        dbgPrint("[editor] #7647 保存进行中, 忽略新保存请求: %s\n", path.c_str());
        return;
    }
    // 上一轮已完成线程回收(joinable但done)
    if (g_asyncSave.thread.joinable()) { g_asyncSave.thread.join(); }

    std::string ext;
    auto dot = path.find_last_of('.');
    if (dot != std::string::npos) { ext = path.substr(dot+1); std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower); }

    // (#15149) 另存为插件可写回源格式(PDF 等): 落盘对象=编辑工程 .fcc,
    // 用户所选目标记入 wbTarget(工程写完后插件写回该目标; #15332 原生工程无
    // 编辑源文档 = 插件按工程新建目标, 不再有"非插件文档派生"拒绝)。
    std::string savePath = path;
    std::string wbTarget = pluginTarget;
    if (wbTarget.empty() && editorExtIsPluginProvider(ext)) {
        std::string proj = ctx.sourceImagePath;
        if (proj.size() < 5 ||
            _stricmp(proj.c_str() + proj.size() - 4, ".fcc") != 0)
            proj = path + ".fcc";   // 无 .fcc 工程(新建画布/非fcc源)→目标同名工程
        wbTarget = path;
        savePath = proj;
        ext = "fcc";
    } else if (ext != "ora" && ext != "fcc" && ext != "svg" &&
        ext != "avif" && ext != "webp" && ext != "webm" && ext != "mp4" &&
        ext != "ani" && ext != "ico" && ext != "png" && ext != "jpg" &&
        ext != "jpeg" && ext != "bmp" && ext != "tga" && ext != "gif") {
        editorSaveToPathAsync(path + ".fcc"); // 重入: 保存未启动, 安全
        return;
    }

    // 重置状态(格式确定后, savePath含可能的.fcc兜底修正)
    // (#2862) 历史画笔: 保存时画布当前使用的矢量画笔入FIFO队列(重入.fcc
    // 路径已在上分支提前return, 此处=实际开始保存, 只记录一次)
    editorBrushHistoryRecordSave();
    g_asyncSave.progress.store(0.f);
    g_asyncSave.active.store(true);
    g_asyncSave.done.store(false);
    g_asyncSave.success.store(false);
    {
        std::lock_guard<std::mutex> lk(g_asyncSave.mtx);
        g_asyncSave.entries.clear();
        g_asyncSave.savePath = savePath;
        g_asyncSave.pluginTarget = wbTarget;   // (#15149) 空=无插件写回
        g_asyncSave.lastError.clear();         // (#3001) 本次保存诊断复位
    }

    // (#15267风主令) SVG: 主线程快照图层数据构建文本, 工作线程只写文件
    // (无GPU合成/像素编码, 不进通用Plan链)
    if (ext == "svg") {
        std::string svgText = editorBuildSvgDocument();
        std::string threadPath = savePath;
        g_asyncSave.thread = std::thread([threadPath, svgText = std::move(svgText)]() {
            bool ok = !svgText.empty() &&
                      editorWriteBytes(threadPath, svgText.data(), svgText.size());
            if (!ok) {
                std::lock_guard<std::mutex> lk(g_asyncSave.mtx);
                g_asyncSave.lastError = "svg: empty document or write failed";
            }
            if (ok) {
                g_ctx.backupDirty = false;
                g_ctx.compositeDirty = true;
            }
            g_asyncSave.success.store(ok);
            if (ok) g_asyncSave.successCount.fetch_add(1);
            g_asyncSave.progress.store(1.f);
            g_asyncSave.done.store(true);
            g_asyncSave.active.store(false);
        });
        return;
    }

    // 通用格式(avif/webp/webm/mp4/ico/png/jpg/jpeg/bmp/tga):
    // 主线程快照Plan(GPU合成/像素深拷贝须主线程) → 工作线程纯数据编码
    if (ext != "ora" && ext != "fcc") {
        // 主线程构建快照(compositeLayers含GPU回读, 须主线程)
        EditorSavePlan plan = buildEditorSavePlan(savePath, ext);
        g_asyncSave.thread = std::thread([plan=std::move(plan)]() mutable {
            // COM/MTA: WebM硬编(MF AV1 MFT)与音频解码(MF)在工作线程需要COM;
            // 已初始化(RPC_E_CHANGED_MODE)时跳过配对Uninitialize
#ifdef _WIN32
            HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            bool comUninit = SUCCEEDED(hrCom);
#endif
            std::string serr;   // (#3001) 失败诊断(UI toast 用)
            bool ok = editorSaveExecPlan(std::move(plan),
                [](float p, void*) { g_asyncSave.progress.store(p); }, nullptr,
                &serr);
#ifdef _WIN32
            if (comUninit) CoUninitialize();
#endif
            if (!ok) {
                std::lock_guard<std::mutex> lk(g_asyncSave.mtx);
                g_asyncSave.lastError = serr;
            }
            if (ok) {
                g_ctx.backupDirty = false;
                g_ctx.compositeDirty = true;   // done前置位: 主线程done检测时不再复位
            }
            g_asyncSave.success.store(ok);
            if (ok) g_asyncSave.successCount.fetch_add(1);
            g_asyncSave.progress.store(1.f);
            g_asyncSave.done.store(true);
            g_asyncSave.active.store(false);
        });
        return;
    }

    // === FCC格式: 主线程快照FcpLayerInfo+元数据, 工作线程webp/png压缩+ZIP写入 ===
    if (ext == "fcc") {
        std::vector<fcp::FcpLayerInfo> fl;
        fl.reserve(ctx.layers.size());
        // (#2974) 帧号连续化(fcc_anim_idx=帧号/帧组归属, 同editorSaveFcp)
        if (ctx.animMode) ctx.renumberFrames();
        for (auto& l : ctx.layers) {
            if (!l) continue;
            fcp::FcpLayerInfo info;
            fillFcpLayerInfo(info, l.get(),
                             l->isAnimationFrame && l->frame >= 0 ? l->frame : -1);
            fl.push_back(std::move(info));
        }
        releaseNonDisplayLayers(ctx);   // (#2944) 主线程快照完成: 非显示层资源即弃
        std::string meta = collectFcpMetadata();
        // (#14960) 异步保存同样注入锚点链(主线程快照期完成)
        if (ctx.pageMode() && !ctx.insertedAnchors.empty())
            meta = editorSetMetaStrKey(meta, "fcc_insert_pages",
                                       editorEncodeInsertAnchors(ctx.insertedAnchors));
        // (#3036) 撤销/重做历史条目随工程重建携带(容器现有条目)
        std::string hist;
        if (fcp::isFccPath(savePath))
            hist = fcp::loadFcpHistory(savePath);
        int snapW = ctx.canvasW, snapH = ctx.canvasH;
        std::string threadPath = savePath;
        std::string wbTargetCap = wbTarget;   // (#15149) 非空=工程写完后另存为插件格式
        fcp::FcpAnimSettings snapAnim;
        snapAnim.enabled = ctx.animMode;
        snapAnim.fps = ctx.animFps > 0 ? ctx.animFps : 12.0;
        snapAnim.interpolation = ctx.animGlobalInterp;
        float snapGlobalQ = ctx.globalQuality;    // 全局/帧压缩质量
        float snapFrameQ = ctx.frameQuality;
        // (#2957) 画布旋转/翻转标记随线程快照(工作线程只读)
        fcp::FcpCanvasOrient snapOrient;
        snapOrient.rot = ctx.canvasRot;
        snapOrient.flipH = ctx.canvasFlipH;
        snapOrient.flipV = ctx.canvasFlipV;
        std::vector<fcp::FcpMetadataItem> snapMetaItems = ctx.metadataItems; // 主线程快照(工作线程只读)
        // (#3038) 加密: 会话安全头按工程路径取(另存为时目标路径可能无会话)。
        // 保存前置校验(密钥缺失→弹密码框放弃本次保存, 绝不静默写出明文),
        // 安全头与keyPath随快照入工作线程(buildFcpEntries按槽加密条目)。
        std::string keyPath = ctx.sourceImagePath.empty() ? savePath : ctx.sourceImagePath;
        fcp::crypto::DocSecurity secSnap;
        const bool hasSec = fcp::crypto::getDocSecurity(keyPath, secSnap);
        if (hasSec) {
            uint8_t ck[fcp::crypto::kKeyLen];
            if (secSnap.fullEnc && !fcp::crypto::sessionKeyFor(keyPath, 0, ck)) {
                g_asyncSave.active.store(false);   // 保存未启动: 复位占用态
                fcpui::openPwdDialog(keyPath, _("打开加密的fcc工程"), 0, fcpui::PwdMode::Unlock);
                g_viewer.showToast(_("请输入密码以保存加密内容"));
                return;
            }
            for (auto& l : ctx.layers) {
                if (l && l->encSlot > 0 && !fcp::crypto::sessionKeyFor(keyPath, l->encSlot, ck)) {
                    g_asyncSave.active.store(false);   // 保存未启动: 复位占用态
                    fcpui::openPwdDialog(keyPath, _("解锁图层加密"), l->encSlot, fcpui::PwdMode::Unlock);
                    g_viewer.showToast(_("请输入图层密码以保存"));
                    return;
                }
            }
        }
        g_asyncSave.thread = std::thread([threadPath, wbTargetCap, fl=std::move(fl), meta,
                                          hist=std::move(hist),
                                          snapW, snapH, snapAnim,
                                          snapMetaItems=std::move(snapMetaItems),
                                          snapGlobalQ, snapFrameQ, snapOrient,
                                          secSnap, hasSec, keyPath]() {
            std::vector<ZipEntry>& entries = g_asyncSave.entries;
            entries.clear();
            struct Ctx {
                std::vector<ZipEntry>* out;
                std::atomic<float>* progress;
            } c{&entries, &g_asyncSave.progress};
            bool built = fcp::buildFcpEntries(snapW, snapH, fl, meta, fcpEntryToZip, &entries,
                                              snapGlobalQ,
                                              [](float p, void* u) {
                                                  auto* cc = (Ctx*)u;
                                                  cc->progress->store(p);
                                              }, &c, &snapAnim, snapMetaItems, snapFrameQ,
                                              &snapOrient,   // (#2957) 画布旋转/翻转标记
                                              hist,          // (#3036) 历史条目携带
                                              hasSec ? &secSnap : nullptr,   // (#3038) 加密策略
                                              keyPath);                      // (#3038) 槽密钥会话
            // (#3058) 与后台.fcc元数据落盘串行(路径写互斥; threadPath工作线程写)
            std::shared_ptr<std::mutex> fcpWm = fcp::fcpWriteMutexFor(threadPath);
            std::lock_guard<std::mutex> fcpWl(*fcpWm);
            bool ok = built && writeZipFile(threadPath, entries);
            if (ok) {
                // (#3038) 保存成功: 磁盘安全头与会话对齐(pending清); 另存为转移密钥
                fcp::crypto::markSaved(keyPath);
                if (threadPath != keyPath) fcp::crypto::transferSession(keyPath, threadPath);
            }
            if (ok) {
                // (#2746) 同步看图侧图层起效数据(像素+参数数值) — 应用后像素已含效果、
                // 参数已清, 看图不再按旧参数重复叠加一次效果
                editorSyncFcpLayerCacheFromInfos(threadPath, snapW, snapH, fl);
                // 先清脏标志(在done置位前, 主线程见done=true时状态已一致)
                g_ctx.backupDirty = false;
                g_ctx.compositeDirty = true;
                g_ctx.metadataDirty = false; // 元数据已随文件持久化
                // v47(#2938) 插件编辑源工程 → 写回原源文件(PDF 等);
                // (#15149) wbTargetCap 非空=另存为插件格式 → (有源文档时复制底本)+
                // 写回该目标; #15332 失败原因入 lastError(toast "保存失败: <原因>")
                if (!wbTargetCap.empty()) {
                    std::string werr;
                    ok = editorPluginWritebackToTarget(wbTargetCap, threadPath, &werr);
                    if (!ok) {
                        std::lock_guard<std::mutex> lk(g_asyncSave.mtx);
                        g_asyncSave.lastError = werr;
                    }
                } else {
                    editorPluginWritebackIfEditSource(threadPath);
                }
            }
            g_asyncSave.success.store(ok);
            if (ok) g_asyncSave.successCount.fetch_add(1);
            g_asyncSave.progress.store(1.f);
            g_asyncSave.done.store(true);
            g_asyncSave.active.store(false);
        });
        return;
    }

    // === ORA格式: 主线程仅快照像素数据, 工作线程做PNG压缩+ZIP写入 ===
    // 快照: 深拷贝各层像素数据(避免工作线程访问期间主线程修改)
    // (#2955) ORA 无透传机制(逐层PNG重编码) → 惰性层先全部解压(数据完整性)
    if (ctx.pageMode() && ctx.projZip)
        for (int pg = 0; pg < ctx.pdfSourcePages + 64; pg++)
            if (ctx.lazyLoadPagePixels(pg) == 0 && pg >= ctx.pdfSourcePages) break;
    struct LayerSnapshot {
        std::vector<uint8_t> pixels;  // RGBA像素或mask数据
        bool isMaskOrCurve;
        bool isMaskLayer=false;
        bool isCurveLayer=false;
        bool isTextMask=false;
        bool locked=false; // 锁定状态(随图层持久化, 原图不再默认锁定)
        std::string name;
        bool visible;
        float opacity;
        int offsetX, offsetY;
        int w, h;
        std::string curveData; // 序列化的曲线锚点
        std::string adjustStr; // 序列化的调色参数 (需求#2746: 图层数据持久化)
        uint32_t layerId = 0;  // (#2749) 图层稳定身份(histId) — 范围链接锚点
        std::string adjustMaskStr; // (#2749) 调色范围链接(线框/蒙版图层histId列表)
        bool inverted = false; // (#2749) mask/curve层反相(fcc_mask_invert)
        bool isTextLayer = false;                                  // (#2947) 文本层身份
        std::vector<fccedit::TextItem> textItems;                  // (#2947) 可编辑项(fcc_textboxes)
    };
    std::vector<LayerSnapshot> layerSnapshots;
    // (#2957) ORA不支持画布标记 → 快照期全层烘焙(像素+层位置重锚+锚点/文本框
    // 归一化坐标变换); 工作线程直接消费已烘焙快照。内存编辑数据不动。
    const bool oraBake = !ctx.canvasOrientIsDefault();
    // 层位置重锚(连续数学, 画布w×h→旋转后oCW×oCH): flip先(x,y)→(w-x-w',y)/(x,h-y-h');
    // 90°: 层w'×h'=h×w, (x,y)→(-y,x); 180°: (x,y)→(-x,-y); 270°: (x,y)→(y,-x)
    const int oraCW = oraBake ? (ctx.edViewRotated90() ? ctx.canvasH : ctx.canvasW)
                              : ctx.canvasW;
    const int oraCH = oraBake ? (ctx.edViewRotated90() ? ctx.canvasW : ctx.canvasH)
                              : ctx.canvasH;
    auto oraBakeOrigin = [&](float x, float y, float w, float h,
                             float& ox, float& oy, float& ow, float& oh) {
        ox = x; oy = y; ow = w; oh = h;
        if (!oraBake) return;
        if (ctx.canvasFlipH) ox = (float)ctx.canvasW - ox - ow;
        if (ctx.canvasFlipV) oy = (float)ctx.canvasH - oy - oh;
        switch (ctx.canvasRot) {
            case 90:  { float nx = -oy, ny = ox; ox = nx; oy = ny; std::swap(ow, oh); break; }
            case 180: { ox = -ox; oy = -oy; break; }
            case 270: { float nx = oy, ny = -ox; ox = nx; oy = ny; std::swap(ow, oh); break; }
            default: break;
        }
    };
    for (size_t i = 0; i < ctx.layers.size(); i++) {
        Layer* l = ctx.layers[i].get();
        if (!l) continue;
        LayerSnapshot ls;
        // (#2750) 蒙版层=完整RGBA像素直接快照; eraseMask快照仅线框图层
        ls.isMaskOrCurve = l->isCurveLayer && l->hasEraseMask();
        ls.isMaskLayer = l->isMaskLayer;
        ls.isCurveLayer = l->isCurveLayer;
        ls.isTextMask = l->isTextMask;
        ls.isTextLayer = l->isTextLayer;   // (#2947) 文本层身份+可编辑项随快照持久化
        ls.textItems = l->textItems;
        if (ls.isMaskOrCurve) {
            // curve层: 快照eraseMask
            ls.pixels.resize((size_t)l->w * l->h * 4);
            for (size_t mi = 0; mi < (size_t)l->w * l->h; mi++) {
                ls.pixels[mi*4+0]=0; ls.pixels[mi*4+1]=0;
                ls.pixels[mi*4+2]=0; ls.pixels[mi*4+3]=l->eraseMask[mi];
            }
        } else {
            ls.pixels = l->pixels; // 深拷贝
        }
        // (#2957) 像素烘焙 + 层几何重锚
        // (#3046) ORA互操格式无fcc_off属性 → 有效偏移烘焙进层摆放(与显示一致)
        int pw = l->w, ph = l->h;
        float boX = (float)l->effOffX(), boY = (float)l->effOffY();
        if (oraBake) {
            editorBakeCanvasOrient(ls.pixels, pw, ph, ctx.canvasRot,
                                    ctx.canvasFlipH, ctx.canvasFlipV);
            float bw2, bh2;
            oraBakeOrigin(boX, boY, (float)pw, (float)ph, boX, boY, bw2, bh2);
            if (oraBake && ls.isTextLayer && !ls.textItems.empty()) {
                for (auto& ti : ls.textItems) {
                    float x0 = ti.x, y0 = ti.y, x1 = ti.x + ti.w, y1 = ti.y + ti.h;
                    editorBakeNormPoint(x0, y0, ctx.canvasRot, ctx.canvasFlipH, ctx.canvasFlipV);
                    editorBakeNormPoint(x1, y1, ctx.canvasRot, ctx.canvasFlipH, ctx.canvasFlipV);
                    ti.x = std::min(x0, x1); ti.y = std::min(y0, y1);
                    ti.w = std::abs(x1 - x0);  ti.h = std::abs(y1 - y0);
                }
            }
        }
        ls.name = l->name;
        ls.visible = l->visible;
        ls.locked = l->locked;
        ls.adjustStr = encodeAdjustAttr(l->adjust);   // 调色参数随图层元数据 (需求#2746)
        ls.layerId = l->histId;                       // (#2749) 图层身份
        ls.adjustMaskStr = encodeMaskLinksAttr(l->adjust);   // (#2749) 范围链接
        ls.inverted = l->inverted;                    // (#2749) 线框/蒙版反相
        ls.opacity = l->opacity;
        ls.offsetX = (int)std::lround(boX); ls.offsetY = (int)std::lround(boY);
        ls.w = pw; ls.h = ph;
        if (l->isCurveLayer && !l->curveAnchors.empty()) {
            // 序列化曲线锚点 (矩形线框曲线加 "R:" 前缀); (#2957)烘焙副本归一化变换
            std::string cd;
            for (size_t ci = 0; ci < l->curveAnchors.size(); ci++) {
                bool isRect = (ci < l->curveIsRect.size()) ? l->curveIsRect[ci] : false;
                bool isInverted = (ci < l->curveInverted.size()) ? l->curveInverted[ci] : false;
                if (isRect) cd += "R:";
                if (isInverted) cd += "I:";
                for (size_t ai = 0; ai < l->curveAnchors[ci].size(); ai++) {
                    char cb[80];
                    // (#14519) 压力≠1时写第3值(压感笔/喷枪叠加); 旧读器天然忽略
                    float ax = l->curveAnchors[ci][ai].x;
                    float ay = l->curveAnchors[ci][ai].y;
                    if (oraBake) editorBakeNormPoint(ax, ay, ctx.canvasRot,
                                                      ctx.canvasFlipH, ctx.canvasFlipV);
                    float pr = l->curveAnchors[ci][ai].pressure;
                    if (std::abs(pr - 1.f) > 0.001f)
                        snprintf(cb,sizeof(cb),"%s%.6f,%.6f,%.4f", (ci>0||ai>0)?";":"",
                                 ax, ay, pr);
                    else
                        snprintf(cb,sizeof(cb),"%s%.6f,%.6f", (ci>0||ai>0)?";":"",
                                 ax, ay);
                    cd += cb;
                }
                if (ci + 1 < l->curveAnchors.size()) cd += "|";
            }
            ls.curveData = cd;
        }
        layerSnapshots.push_back(std::move(ls));
    }
    int snapCanvasW = oraBake ? oraCW : ctx.canvasW;
    int snapCanvasH = oraBake ? oraCH : ctx.canvasH;

    // 启动工作线程: PNG压缩 + 缩略图 + ZIP写入
    std::string threadPath = path;
    g_asyncSave.thread = std::thread([threadPath, layerSnapshots=std::move(layerSnapshots), snapCanvasW, snapCanvasH]() {
        stbi_write_png_compression_level = 9;
        std::vector<ZipEntry>& entries = g_asyncSave.entries;
        entries.clear();

        // mimetype
        { std::string mt = "image/openraster"; ZipEntry e; e.name="mimetype"; e.data.assign(mt.begin(),mt.end()); e.crc32_val=computeCRC32(e.data.data(),e.data.size()); entries.push_back(e); }

        int totalLayers = (int)layerSnapshots.size() + 2;
        int layersDone = 0;

        // stack.xml 构建 + 各层PNG压缩
        std::string stackXml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
        stackXml += "<image w=\"" + std::to_string(snapCanvasW) + "\" h=\"" + std::to_string(snapCanvasH) + "\">\n  <stack>\n";

        for (size_t i = 0; i < layerSnapshots.size(); i++) {
            const auto& ls = layerSnapshots[i];
            int outLen = 0;
            unsigned char* pngData = stbi_write_png_to_mem(ls.pixels.data(), ls.w*4, ls.w, ls.h, 4, &outLen);
            if (!pngData) continue;
            std::string layerFile = "data/layer" + std::to_string(i) + ".png";
            { ZipEntry e; e.name=layerFile; e.data.assign(pngData,pngData+outLen); e.crc32_val=computeCRC32(e.data.data(),e.data.size()); entries.push_back(e); }
            free(pngData);

            std::string layerType = "normal";
            if (ls.isTextLayer) layerType = "text";       // (#2947) 文本层(快照保存)
            else if (ls.isMaskLayer) layerType = "mask";
            else if (ls.isCurveLayer && ls.isTextMask) layerType = "curve-text";
            else if (ls.isCurveLayer) layerType = "curve";
            stackXml += "    <layer src=\"" + layerFile + "\" name=\"" + ls.name + "\"";
            stackXml += " fcc_type=\"" + layerType + "\"";
            if (ls.isTextLayer)                           // (#2947) 可编辑项串随快照
                stackXml += " fcc_textboxes=\"" + fccedit::encodeTextItemsAttr(ls.textItems) + "\"";
            if (!ls.visible) stackXml += " visibility=\"hidden\"";
            stackXml += std::string(" fcc_locked=\"") + (ls.locked ? "1" : "0") + "\"";
            stackXml += std::string(" fcc_layer_id=\"") + std::to_string(ls.layerId) + "\"";  // (#2749)
            if (!ls.adjustStr.empty()) stackXml += " fcc_adjust=\"" + ls.adjustStr + "\"";
            if (!ls.adjustMaskStr.empty()) stackXml += " fcc_adjust_mask=\"" + ls.adjustMaskStr + "\"";  // (#2749)
            if (ls.inverted) stackXml += " fcc_mask_invert=\"1\"";   // (#2749) 线框/蒙版反相
            if (!ls.curveData.empty()) stackXml += " fcc_curves=\"" + ls.curveData + "\"";
            char buf[128];
            snprintf(buf,sizeof(buf)," opacity=\"%.2f\" x=\"%d\" y=\"%d\"/>\n", ls.opacity, ls.offsetX, ls.offsetY);
            stackXml += buf;
            layersDone++;
            g_asyncSave.progress.store((float)layersDone / totalLayers * 0.7f);
        }
        stackXml += "  </stack>\n</image>\n";
        { ZipEntry e; e.name="stack.xml"; e.data.assign(stackXml.begin(),stackXml.end()); e.crc32_val=computeCRC32(e.data.data(),e.data.size()); entries.push_back(e); }
        layersDone++;

        // 缩略图: 合成所有层 → 缩放到256px
        {
            std::vector<uint8_t> merged((size_t)snapCanvasW*snapCanvasH*4, 0);
            // 简单合成: 遍历所有层做alpha混合
            for (const auto& ls : layerSnapshots) {
                if (!ls.visible || ls.opacity <= 0.f) continue;
                int ox = ls.offsetX, oy = ls.offsetY;
                for (int y = 0; y < ls.h; y++) {
                    int cy = y + oy;
                    if (cy < 0 || cy >= snapCanvasH) continue;
                    for (int x = 0; x < ls.w; x++) {
                        int cx = x + ox;
                        if (cx < 0 || cx >= snapCanvasW) continue;
                        const uint8_t* s = ls.pixels.data() + ((size_t)y*ls.w+x)*4;
                        uint8_t* d = merged.data() + ((size_t)cy*snapCanvasW+cx)*4;
                        float sa = (s[3]/255.f) * ls.opacity;
                        float da = d[3]/255.f;
                        float outA = sa + da*(1-sa);
                        if (outA < 1e-6f) continue;
                        for (int c=0;c<3;c++) d[c] = (uint8_t)std::clamp((s[c]*sa + d[c]*da*(1-sa))/outA, 0.f, 255.f);
                        d[3] = (uint8_t)std::clamp(outA*255.f, 0.f, 255.f);
                    }
                }
            }
            int tw=snapCanvasW,th=snapCanvasH;
            if(tw>256||th>256){float s=256.f/std::max(tw,th);tw=(int)(tw*s);th=(int)(th*s);}
            std::vector<uint8_t> thumb((size_t)tw*th*4,0);
            for(int y=0;y<th;y++){int sy=y*snapCanvasH/th;for(int x=0;x<tw;x++){int sx=x*snapCanvasW/tw;memcpy(thumb.data()+(y*tw+x)*4,merged.data()+(sy*snapCanvasW+sx)*4,4);}}
            int outLen=0; unsigned char* thumbPng=stbi_write_png_to_mem(thumb.data(),tw*4,tw,th,4,&outLen);
            if(thumbPng){ ZipEntry e; e.name="Thumbnails/thumbnail.png"; e.data.assign(thumbPng,thumbPng+outLen); e.crc32_val=computeCRC32(e.data.data(),e.data.size()); entries.push_back(e); free(thumbPng);}
        }
        g_asyncSave.progress.store(0.8f);

        // ZIP写入
        bool ok = writeZipFile(threadPath, entries);
        if (ok) { g_ctx.backupDirty = false; g_ctx.compositeDirty = true; } // done前置位
        g_asyncSave.success.store(ok);
        if (ok) g_asyncSave.successCount.fetch_add(1);
        g_asyncSave.progress.store(1.f);
        g_asyncSave.done.store(true);
        g_asyncSave.active.store(false);
    });
}
// 替代CPU compositeLayers + 单次renderMesh
// 每个图层独立GPU纹理, 依次renderMesh, 利用GPU alpha blending合成
// ============================================================================

// ============================================================================
// 预览模式: 保留编辑状态/编辑面板, 用看图模式语义渲染fcp图片/动画
// (动画帧不叠加; 动画从选中的动画帧起播, 多选只播选中帧; v键/点击图片退出)
// ============================================================================
#include "../fcp_anim_player.h"
static FcpAnimPlayer s_previewPlayer;
// 预览显示帧跟踪(面板seek/stepFrame暂停态触发重绘; 进入预览时重置)
static int s_previewLastFrame = -1;
static uint32_t s_previewTex = 0;      // render::TexHandle, 0=未创建
static int s_previewTexW = 0, s_previewTexH = 0;
static double s_previewLastTime = 0.0;
static std::vector<uint8_t> s_previewStaticBg; // 静态预览背景缓存(进入时重建)

// 预览背景: 非动画帧可见图层合成(alpha over, 忽略curve层与旋转/缩放/偏移)
// 预览帧源使用画布坐标系, 编辑器的图层offset/rotation是显示变换不改变像素
static void buildPreviewBackground(std::vector<uint8_t>& bg) {
    auto& ctx = g_ctx;
    bg.assign((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
    for (auto& l : ctx.layers) {
        if (!l || !l->visible || l->opacity <= 0.f || l->isAnimationFrame) continue;
        // (#2820/#13999) 普通线框层不参与; 矢量图线框层用GPU矢量内容回读合成
        std::vector<uint8_t> vecPix;
        if (l->isCurveLayer) {
            if (!l->isVectorLayer) continue;
            uint32_t rt = ensureLayerVectorTexture(*l, ctx.canvasW, ctx.canvasH);
            if (!rt || !render::g_backend || l->w <= 0 || l->h <= 0) continue;
            vecPix.assign((size_t)l->w * l->h * 4, 0);
            render::g_backend->readbackTexture((render::TexHandle)rt, vecPix.data(),
                                               0, 0, l->w, l->h);
        } else if (l->isMaskLayer) continue;
        if (l->w <= 0 || l->h <= 0) continue;
        const uint8_t* src = vecPix.empty() ? l->pixels.data() : vecPix.data();
        if (vecPix.empty() && l->pixels.size() < (size_t)l->w * l->h * 4) continue;
        uint8_t* dst = bg.data();
        int cw = ctx.canvasW, ch = ctx.canvasH;
        for (int y = 0; y < l->h && y < ch; y++) {
            for (int x = 0; x < l->w && x < cw; x++) {
                const uint8_t* s = src + ((size_t)y * l->w + x) * 4;
                uint8_t* d = dst + ((size_t)y * cw + x) * 4;
                float sa = (s[3] / 255.f) * l->opacity;
                if (sa <= 0.f) continue;
                float da = d[3] / 255.f;
                float outA = sa + da * (1.f - sa);
                if (outA < 1e-6f) continue;
                float inv = 1.f / outA;
                for (int c = 0; c < 3; c++)
                    d[c] = (uint8_t)std::clamp((s[c] / 255.f * sa + d[c] / 255.f * da * (1.f - sa)) * inv * 255.f, 0.f, 255.f);
                d[3] = (uint8_t)std::clamp(outA * 255.f, 0.f, 255.f);
            }
        }
    }
    releaseNonDisplayLayers(ctx);   // (#2944) 预览背景合成遍历全层后释放非显示层RT
}

// 清理预览GPU资源 (退出预览/退出编辑器时)
static void cleanupPreviewResources() {
    if (s_previewTex && render::g_backend)
        render::g_backend->destroyTexture((render::TexHandle)s_previewTex);
    s_previewTex = 0;
    s_previewTexW = s_previewTexH = 0;
    s_previewStaticBg.clear(); // 静态背景缓存失效(下次进入重建)
    s_previewPlayer.unload();
    // (#2678保留模式) 预览期间compositeTex被预览帧覆盖 → 场景失效全量重画
    g_ctx.markSceneDirtyFull();
    g_ctx.sceneValid = false;
}

void editorEnterPreviewMode() {
    auto& ctx = g_ctx;
    if (!ctx.active || ctx.canvasW <= 0 || ctx.canvasH <= 0) return;
    // 已在预览模式: 重新起播
    if (ctx.previewMode) { s_previewPlayer.reset(); return; }

    // 收集动画帧图层(图层顺序)与选中集
    // 注: 不看图层visible — 动画导入的帧图层通常只留1帧可见,
    // visible是"编辑器叠加显示"语义; 预览/播放语义=所有动画帧都参与
    // 帧层分辨率/偏移可能与画布不同 → 先画布化快照(offX/offY放置)
    // (#2974) 按帧图层组收集: 帧画面=组内层栈序合成(每层画布化快照后over
    // 到组累积画布), 帧属性(dur/interp/元数据)=组首层; 旧工程组恰1层=原行为
    std::vector<std::vector<uint8_t>> frameStaging; // 画布化帧缓冲(保持所有权)
    std::vector<FcpAnimPlayer::MemLayer> frames;
    std::vector<int> animSeqOfIdx;      // 图层idx → 动画帧序号(-1=非动画帧)
    animSeqOfIdx.assign(ctx.layers.size(), -1);
    std::vector<uint8_t> bg;
    bool anyAnim = false;
    // (#2974) 全画布alpha over(组内层级联: dst=累积, src=层快照, opacity=层透明度)
    auto overRgba = [&](std::vector<uint8_t>& dst, const std::vector<uint8_t>& src, float opacity) {
        if (opacity <= 0.f) return;
        const size_t n = (size_t)ctx.canvasW * ctx.canvasH * 4;
        for (size_t p = 0; p < n; p += 4) {
            const uint8_t* s = src.data() + p;
            uint8_t* d = dst.data() + p;
            float sa = (s[3] / 255.f) * opacity;
            if (sa <= 0.f) continue;
            float da = d[3] / 255.f;
            float outA = sa + da * (1.f - sa);
            if (outA < 1e-6f) continue;
            float inv = 1.f / outA;
            for (int c = 0; c < 3; c++)
                d[c] = (uint8_t)std::clamp((s[c] / 255.f * sa +
                     d[c] / 255.f * da * (1.f - sa)) * inv * 255.f, 0.f, 255.f);
            d[3] = (uint8_t)std::clamp(outA * 255.f, 0.f, 255.f);
        }
    };
    {   // 帧号→组内层idx(栈序); 帧号升序=时间轴序
        std::map<int, std::vector<int>> frameGroups;
        for (size_t i = 0; i < ctx.layers.size(); i++) {
            auto& l = ctx.layers[i];
            if (!l || !l->isAnimationFrame || l->frame < 0) continue;
            if (l->w <= 0 || l->h <= 0 || l->pixels.size() < (size_t)l->w * l->h * 4) continue;
            frameGroups[l->frame].push_back((int)i);
        }
        for (auto& kv : frameGroups) {
            std::vector<uint8_t> acc((size_t)ctx.canvasW * ctx.canvasH * 4, 0); // 组累积(透明底)
            Layer* firstLayer = nullptr;
            for (int li : kv.second) {
                auto& l = ctx.layers[li];
                if (!l) continue;
                if (!firstLayer) firstLayer = l.get();
                // 画布化: 图层像素 → 画布大小快照(透明填充, 按offX/offY/缩放放置)
                std::vector<uint8_t> snap((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
                {
                    // 目标区域(图层变换后的画布范围, 与渲染变换一致: 中心缩放旋转)
                    float sc = l->scaleX;
                    bool hasRot = std::abs(l->rotation) > 0.01f;
                    if (std::abs(l->scaleY - l->scaleX) > 0.01f) sc = (l->scaleX + l->scaleY) * 0.5f;
                    if (!hasRot && std::abs(sc - 1.0f) < 0.01f) {
                        // 常见快路径: 无变换 → 有效偏移左上角放置
                        int dX0 = std::max(0, (int)l->effOffX()), dY0 = std::max(0, (int)l->effOffY());   // (#3046)
                        int dX1 = std::min(ctx.canvasW, (int)l->effOffX() + l->w);
                        int dY1 = std::min(ctx.canvasH, (int)l->effOffY() + l->h);
                        for (int y = dY0; y < dY1; y++) {
                            const uint8_t* s = l->pixels.data() + (size_t)(y - (int)l->effOffY()) * l->w * 4 + (size_t)dX0 * 4;
                            uint8_t* d = snap.data() + (size_t)y * ctx.canvasW * 4 + (size_t)dX0 * 4;
                            memcpy(d, s, (size_t)(dX1 - dX0) * 4);
                        }
                    } else {
                        // 变换帧: 逆映射采样(最近邻, 中心锚点)
                        float cxL = l->effOffX() + l->w * 0.5f, cyL = l->effOffY() + l->h * 0.5f;   // (#3046)
                        float cosR = std::cos(l->rotation * 3.14159265f / 180.f);
                        float sinR = std::sin(l->rotation * 3.14159265f / 180.f);
                        float inv = 1.0f / (std::abs(sc) < 1e-4f ? 1e-4f : sc);
                        for (int y = 0; y < ctx.canvasH; y++) {
                            uint8_t* d = snap.data() + (size_t)y * ctx.canvasW * 4;
                            for (int x = 0; x < ctx.canvasW; x++) {
                                float dx = x - cxL, dy = y - cyL;
                                // 逆旋转+逆缩放
                                float lx = (dx * cosR + dy * sinR) * inv + l->w * 0.5f;
                                float ly = (-dx * sinR + dy * cosR) * inv + l->h * 0.5f;
                                int sx = (int)(lx + 0.5f), sy = (int)(ly + 0.5f);
                                if (sx < 0 || sy < 0 || sx >= l->w || sy >= l->h) continue;
                                const uint8_t* s = l->pixels.data() + ((size_t)sy * l->w + sx) * 4;
                                d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
                            }
                        }
                    }
                }
                overRgba(acc, snap, l->opacity);   // (#2974) 组内层级联
                animSeqOfIdx[li] = (int)frames.size();   // 组内所有层→同帧序
            }
            if (!firstLayer) continue;   // 组内无有效层(容错)
            FcpAnimPlayer::MemLayer mf;
            frameStaging.push_back(std::move(acc)); // 组累积=帧rgba(保持所有权)
            mf.rgba = frameStaging.back().data();
            mf.durationSec = firstLayer->frameDelay > 0 ? firstLayer->frameDelay : 1.0 / (ctx.animFps > 0 ? ctx.animFps : 12.0);
            mf.interp = firstLayer->frameInterp;
            memcpy(mf.spline, firstLayer->frameSpline, sizeof mf.spline);   // (#3067 F5)
            frames.push_back(mf);
            anyAnim = true;
        }
    }
    if (!anyAnim) {
        // 无动画帧: 预览静态fcp图片(背景), 播放器留空
        s_previewPlayer.unload();
        if (s_previewTex && render::g_backend)
            render::g_backend->destroyTexture((render::TexHandle)s_previewTex);
        s_previewTex = 0; s_previewTexW = s_previewTexH = 0;
        buildPreviewBackground(s_previewStaticBg); // 渲染时直接用
        ctx.previewMode = true;
        s_previewLastTime = platformGetTime();
        dbgPrint("[editor] 预览模式(静态): 背景合成 %dx%d\n", ctx.canvasW, ctx.canvasH);
        g_viewer.needsUpdate = true;
        // 预览模式音频元数据自动播放(源文件fcp有audio条目时)
        // (内存帧场景无文件路径, 源路径非fcp时tryAutoPlay内部静默跳过)
        imageOpsTryAutoPlayFcpAudio(ctx.sourceImagePath);
        return;
    }

    s_previewStaticBg.clear();
    buildPreviewBackground(bg);
    if (!s_previewPlayer.loadFromSources(bg.data(), ctx.canvasW, ctx.canvasH, frames)) {
        dbgPrint("[editor] 预览模式: 帧序列构建失败\n");
        return;
    }
    // (#3067 F5) 有限循环次数: 帧组首帧层口径(与编辑装载链/导出一致); 像素
    // 播放器播满n轮自动暂停回基态
    {
        int docRepeat = -1;
        for (auto& l : ctx.layers)
            if (l && l->frame >= 0) { docRepeat = l->frameRepeat; break; }
        s_previewPlayer.setRepeatCount(docRepeat);
    }
    // 注入帧级元数据(动画帧图层的frameMetadata按时间轴序)
    // 播放时: 帧audio条目换播(imageOpsPlayFrameAudio), 帧text条目歌词
    {
        std::vector<std::vector<fcp::FcpMetadataItem>> previewMetas(frames.size());
        for (size_t i = 0; i < ctx.layers.size(); i++) {
            if (animSeqOfIdx[i] < 0 || animSeqOfIdx[i] >= (int)previewMetas.size()) continue;
            auto& l = ctx.layers[i];
            if (!l || l->frameMetadata.empty()) continue;
            for (auto& fm : l->frameMetadata)
                previewMetas[animSeqOfIdx[i]].push_back(fm);
        }
        s_previewPlayer.setFrameMetas(std::move(previewMetas));
    }

    // 起播策略: 选中图层中的动画帧; 多选→只播选中帧; 单选/无选中动画帧→从选中帧起播全部
    auto sel = ctx.getSelectedIndices();
    std::vector<int> selSeq; // 选中图层对应的动画帧序号
    for (int idx : sel)
        if (idx >= 0 && idx < (int)animSeqOfIdx.size() && animSeqOfIdx[idx] >= 0)
            selSeq.push_back(animSeqOfIdx[idx]);
    if (selSeq.size() > 1) {
        std::sort(selSeq.begin(), selSeq.end());
        selSeq.erase(std::unique(selSeq.begin(), selSeq.end()), selSeq.end());
        s_previewPlayer.setPlaySubset(selSeq);
        s_previewPlayer.startFromFrame(selSeq.front());
        dbgPrint("[editor] 预览模式(子集播放): %zu帧中%d帧\n",
                 (size_t)s_previewPlayer.getFrameCount(), (int)selSeq.size());
    } else {
        int start = selSeq.empty() ? 0 : selSeq.front();
        s_previewPlayer.startFromFrame(start);
        dbgPrint("[editor] 预览模式(全部播放): 从帧%d起\n", start);
    }
    ctx.previewMode = true;
    s_previewLastTime = platformGetTime();
    s_previewLastFrame = -1;   // 帧跟踪重置(进入预览首帧必刷新)
    g_viewer.needsUpdate = true;
    // 预览模式音频元数据自动播放(fcp源文件有audio条目时)
    imageOpsTryAutoPlayFcpAudio(ctx.sourceImagePath);
}

void editorExitPreviewMode() {
    auto& ctx = g_ctx;
    if (!ctx.previewMode) return;
    ctx.previewMode = false;
    cleanupPreviewResources();
    // 退出预览停止音频播放+清理临时文件
    imageOpsStopFcpAudio();
    g_viewer.needsUpdate = true;
    dbgPrint("[editor] 退出预览模式\n");
}

bool editorIsPreviewMode() { return g_ctx.previewMode; }

// (#3063 F2问题3) 卸载装载态: 清轨道表+按当前时间恢复帧组独显(帧层数据=
// 权威, 求值链只改显示未改层数据); svgAnimTime 保留(恢复播放续时/seek)。
static void editorSvgAnimUnloadPlayTracks() {
    auto& ctx = g_ctx;
    if (ctx.svgAnimPlayTracks.empty()) return;
    ctx.svgAnimPlayTracks.clear();
    if (ctx.animMode && ctx.animFrameCount() > 0) {
        std::vector<float> dur = ctx.animFrameDurations();
        double total = 0;
        for (float v : dur) total += v;
        if (total > 0 && ctx.svgAnimTime >= total)
            ctx.svgAnimTime = std::fmod(ctx.svgAnimTime, total);
        int fr = (int)dur.size() - 1;   // 兜底=尾帧(浮点容差)
        double acc = 0;
        for (int k = 0; k < (int)dur.size(); k++) {
            acc += dur[k];
            if (ctx.svgAnimTime < acc) { fr = k; break; }
        }
        ctx.setDisplayFrameExclusive(fr);
    }
    ctx.compositeDirty = true;
    ctx.markSceneDirtyFull();
}

// (#3063 F2问题3) 播放装载: 合成帧差异轨道(#3055 S4 同一数学, F2a 帧时刻
// 全覆盖=插值时刻完备)按宿主层分表装入 svgAnimPlayTracks → 渲染链对宿主层
// 连续求值(linear=颜色/transform/线宽线性插值, 帧时刻处逐位=帧k 画面);
// display 离散轨道映射为 opacity 0/1(求值链消费 opacity 不消费 display,
// discrete 保持=帧切换语义)。显示组=帧0组独显(宿主层=素材首可见帧层,
// 帧0可见时在帧0组; 素材帧0缺失→宿主层不在帧0组→播放中不可见[近似]);
// 文本/图像素材不装载求值(恒显, 近似)。每次起播重新合成(编辑/继承对账
// 后轨道数据即失效, 合成成本=轨道差分小开销)。
// (#3085 F11 统一链) 矢量帧动画轨道装载 — 编辑播放与看图**共用唯一实现**:
// ctx.layers=帧层集合(编辑真实层 / 看图侧 editorBuildFrameAnimCtx 轻量构造),
// svgFrameDiffTracks 生成轨道 + display→opacity 0/1 映射(求值链只消费 opacity)。
std::map<Layer*, std::vector<svganim::Track>> editorFrameAnimTracks(EditorContext& ctx) {
    std::set<Layer*> hosts;
    std::map<Layer*, std::string> hostAnimChild;
    std::map<Layer*, std::vector<svganim::Track>> perHost;
    svgFrameDiffTracks(ctx, hosts, hostAnimChild, &perHost);
    for (auto& kv : perHost)
        for (auto& tr : kv.second) {
            if (tr.attribute != "display") continue;
            tr.attribute = "opacity";
            for (auto& k : tr.keys)
                k.value = (k.value == "none") ? "0" : "1";
        }
    return perHost;
}

// (#3085 F11 统一链) 看图侧轻量矢量帧动画上下文构造: Fcp 缓存层→临时 Layer 集
// (只填矢量/帧字段, **不分配画布像素缓冲**; curves/vstyles 解析与看图
// viewerVectorData 同口径)。有效=含 ≥2 帧的矢量帧层。rawOf=Layer→缓存层索引
// (渲染取摆放)。编辑播放链(editorFrameAnimTracks/ensureSvgAnimVectorDisplay)
// 对构造集直接可用 — 一份求值代码两模式共用。
bool editorBuildFrameAnimCtx(const fcp::FcpLayerSet& ls, EditorContext& out,
                             std::map<const Layer*, int>& rawOf) {
    out.layers.clear();
    rawOf.clear();
    out.canvasW = ls.canvasW;
    out.canvasH = ls.canvasH;
    out.animMode = true;
    out.animFps = 12.0f;
    out.svgAnimFrames = true;
    int maxFrame = -1;
    for (size_t li = 0; li < ls.layers.size(); li++) {
        const auto& r = ls.layers[li];
        if (!r.isAnimationFrame || r.animFrameIdx < 0) continue;
        if ((r.fccType != "curve" && r.fccType != "curve-text") ||
            !r.vectorMode || r.curves.empty()) continue;
        if (r.animFrameIdx > maxFrame) maxFrame = r.animFrameIdx;
        auto nl = std::make_unique<Layer>("", 1, 1);
        nl->pixels.clear();
        nl->pixels.shrink_to_fit();
        nl->isCurveLayer = true;
        nl->isVectorLayer = true;
        if (r.fccType == "curve-text") nl->isTextMask = true;
        nl->histId = r.layerId;
        nl->inheritId = r.inheritId;
        nl->frame = r.animFrameIdx;
        nl->visible = r.visible;
        nl->opacity = r.opacity;
        nl->offsetX = (float)r.offX;
        nl->offsetY = (float)r.offY;
        nl->w = r.w > 0 ? r.w : ls.canvasW;
        nl->h = r.h > 0 ? r.h : ls.canvasH;
        nl->frameDelay = (float)r.frameDurationSec;
        nl->frameInterp = r.frameInterp;
        nl->frameRepeat = r.frameRepeat;
        nl->frameAdditive = r.frameAdditive;
        memcpy(nl->frameSpline, r.frameSpline, sizeof nl->frameSpline);
        std::vector<std::vector<std::pair<float, float>>> pa;
        std::vector<char> pr, pi, po;
        std::vector<std::string> ptoks;
        std::vector<std::vector<float>> ppress;
        std::vector<std::string> psrc;   // (#3085) D token SVG原文: base乘子链唯一来源
        fcp::parseFccCurvesAttr(r.curves, pa, pr, pi, &po, &ptoks, &ppress, &psrc);
        std::vector<fcp::FcpVectorStyle> vs;
        fcp::parseFccVStyleAttr(r.vstyles, vs);
        for (size_t ci = 0; ci < pa.size(); ci++) {
            const bool opc = ci < po.size() && po[ci];
            if (pa[ci].size() < (opc ? 2u : 3u)) continue;
            std::vector<Layer::CurvePt> cps;
            for (size_t k = 0; k < pa[ci].size(); k++) {
                float ppr = (ci < ppress.size() && k < ppress[ci].size())
                                ? ppress[ci][k] : 1.f;
                cps.push_back({pa[ci][k].first, pa[ci][k].second, ppr});
            }
            nl->curveAnchors.push_back(std::move(cps));
            nl->curveIsRect.push_back(ci < pr.size() ? pr[ci] : 0);
            nl->curveInverted.push_back(ci < pi.size() ? pi[ci] : 0);
            nl->curveOpen.push_back(opc ? 1 : 0);
            fcp::FcpVectorStyle fv;
            bool tokOk = ci < ptoks.size() && !ptoks[ci].empty() &&
                         fcp::decodeVStyleToken(ptoks[ci], fv);
            if (!tokOk && ci < vs.size()) fv = vs[ci];
            Layer::VectorStyle st{};
            st.size = fv.size; st.hardness = fv.hardness; st.opacity = fv.opacity;
            st.shape = fv.shape; st.gradFill = (fv.fill != 0);
            memcpy(st.color, fv.line, 4);
            memcpy(st.gc1, fv.c1, 4); memcpy(st.gc2, fv.c2, 4);
            st.gx1 = fv.p[0]; st.gy1 = fv.p[1]; st.gx2 = fv.p[2]; st.gy2 = fv.p[3];
            st.gradMode = fv.mode;
            st.prSz = fv.prSz != 0; st.prOp = fv.prOp != 0;
            st.svg = fv.svg; st.sibling = fv.sibling;
            st.fillRule = fv.fillRule; st.cap = fv.cap; st.join = fv.join;
            st.miter = fv.miter; st.paintOrder = fv.paintOrder; st.spread = fv.spread;
            st.fx = fv.fx; st.fy = fv.fy;
            st.nstops = fv.nstops;
            memcpy(st.stopPos, fv.stopPos, sizeof st.stopPos);
            memcpy(st.stopCol, fv.stopCol, sizeof st.stopCol);
            st.snstops = fv.snstops;
            memcpy(st.sstopPos, fv.sstopPos, sizeof st.sstopPos);
            memcpy(st.sstopCol, fv.sstopCol, sizeof st.sstopCol);
            memcpy(st.sgx, fv.sgx, sizeof st.sgx);
            st.smode = fv.smode;
            st.dashCount = fv.dashCount; st.dashOff = fv.dashOff;
            memcpy(st.dash, fv.dash, sizeof st.dash);
            // (#3085 统一链) SVG 原文透传(与编辑 parseFcc/看图 viewerVectorData 同
            // 口径): ensureSvgAnimVectorDisplay 的 base 乘子链(fillOp/strokeOp/op
            // 除权)唯一来源, 缺失=颜色/透明度求值失真
            if (ci < psrc.size() && !psrc[ci].empty()) {
                std::string sx;
                if (fcp::decodeSvgSrcToken(psrc[ci], sx)) st.srcXml = std::move(sx);
            }
            nl->curveStyles.push_back(st);
        }
        if (nl->curveAnchors.empty()) continue;
        rawOf[nl.get()] = (int)li;
        out.layers.push_back(std::move(nl));
    }
    return maxFrame >= 1 && !out.layers.empty();   // ≥2 帧矢量素材=帧动画
}

static void editorSvgAnimLoadPlayTracks() {
    auto& ctx = g_ctx;
    editorSvgAnimUnloadPlayTracks();          // 清旧装载(幂等)
    ctx.svgAnimPlayTracks = editorFrameAnimTracks(ctx);
    if (ctx.svgAnimPlayTracks.empty()) return;   // 无矢量宿主(纯像素帧)=帧组轮转
    ctx.setDisplayFrameExclusive(0);          // 显示=帧0组(宿主层大多在帧0组)
    ctx.compositeDirty = true;
    ctx.markSceneDirtyFull();
}

// (#3062 F1问题4) 播放/暂停统一入口: 帧动画文档=编辑画布帧轮转播放
// (svgAnimPlaying 切换, editorSvgAnimTick 帧分支按各帧时长推进);
// 非帧动画文档=看图模式预览兜底(原预览按钮语义)。
// (#3063 F2) 起播装载: 帧级插值 linear/fade→装载帧差异轨道连续求值;
// none→不装载走现有帧组轮转; 暂停→卸载恢复帧组显示。
void editorTogglePlayback() {
    auto& ctx = g_ctx;
    if (ctx.animMode && ctx.animFrameCount() > 0) {
        const bool starting = !ctx.svgAnimPlaying;
        ctx.svgAnimPlaying = !ctx.svgAnimPlaying;
        if (ctx.svgAnimPlaying) {
            // 帧级插值判定=起始帧矢量素材层 frameInterp(组内同值, 取最大)
            int interp = 0;
            for (auto& l : ctx.layers) {
                Layer* p = l.get();
                if (!p || p->frame < 0 || p->frame != ctx.animFrameCur) continue;
                if (!p->isCurveLayer || !p->isVectorLayer) continue;
                interp = std::max(interp, p->frameInterp);
            }
            if (interp != 0) editorSvgAnimLoadPlayTracks();
        } else {
            editorSvgAnimUnloadPlayTracks();  // 暂停/停止→恢复帧组显示
        }
        g_viewer.needsUpdate = true;
        return;
    }
    if (ctx.previewMode) editorExitPreviewMode();
    else editorEnterPreviewMode();
}

// (#3038) 只读模式(#15380)统一拦截: 提示节流(按住/连点不刷屏), 调用方放弃本次修改。
bool editorReadOnlyActive() { return g_ctx.active && g_ctx.readOnlyMode; }

bool editorReadOnlyBlocked() {
    if (!editorReadOnlyActive()) return false;
    static double s_lastToast = -1e9;
    double now = ImGui::GetTime();
    if (now - s_lastToast > 1.5) {
        s_lastToast = now;
        g_viewer.showToast(_("此文件处于只读模式（修改需先取消只读）"));
    }
    return true;
}

bool editorPreviewUpdate(double dtSeconds) {
    auto& ctx = g_ctx;
    if (!ctx.previewMode) return false;
    (void)dtSeconds;
    double now = platformGetTime();
    double dt = now - s_previewLastTime;
    s_previewLastTime = now;
    if (!s_previewPlayer.isLoaded()) return false;
    // 帧跟踪 — 面板seek/stepFrame(暂停态)也触发重绘(纹理更新在renderEditorLayers)
    bool changed = s_previewPlayer.update(dt);
    int curF = s_previewPlayer.currentFrame();
    if (curF != s_previewLastFrame) {
        s_previewLastFrame = curF;
        changed = true;
    }
    return changed;
}

// (#3042 S3) SVG SMIL/CSS 动画播放时钟(编辑器独立时钟): playing 且轨道表
// 非空 → ctx.svgAnimTime 前进返回 true(调用方置 needsUpdate → renderEditorLayers
// 的 ensureSvgAnimVectorDisplay 按新时间求值, 动画值变=sig变=RT逐帧重建)。
// 时间单调递增(求值侧按 begin/dur/repeat/end/freeze 语义自然截停)。
// (#3053 S2) 帧模式分支优先: animMode 且有帧组时 svgAnimTime 按各帧时长
// 累计映射当前帧号(帧k区间[T_k,T_k+1)), 帧号变化→setDisplayFrameExclusive
// (组级独显切帧=编辑画布播放); 超总时长模回=循环播放。暂停态面板 seek 改
// 时间同样映射(帧号变化触发一次重绘)。svgAnims 非空(legacy轨道模式)仍走
// 下方轨道求值分支。
// (#3067 F5) 有限循环(frameRepeat>0): 播满n轮→停播+回基态帧0(SMIL fill=remove
// 口径); 装载态累计钟直喂求值器(轮次由trackTiming repeatCount计)。
bool editorSvgAnimTick(double dt) {
    auto& ctx = g_ctx;
    if (ctx.animMode && ctx.animFrameCount() > 0) {
        if (ctx.svgAnimPlaying && dt > 0) ctx.svgAnimTime += dt;
        // (#3067 F5) 文档级有限循环: 首帧层frameRepeat口径(与导出repeatCount/
        // FcpAnimPlayer一致); 播满n轮→停止播放并回基态(帧0=SMIL fill=remove
        // 语义: 播完动画效果移除回底层值, 浏览器/编辑装载链/像素播放三链一致)
        int docRepeat = -1;
        for (auto& l : ctx.layers)
            if (l && l->frame >= 0) { docRepeat = l->frameRepeat; break; }
        std::vector<float> dur = ctx.animFrameDurations();
        double total = 0;
        for (float v : dur) total += v;
        if (docRepeat > 0 && total > 0 && ctx.svgAnimPlaying &&
            ctx.svgAnimTime >= total * docRepeat) {
            // 播完: 时间归零(=基态帧0)+停播; 装载态卸载(轨道inactive=回宿主
            // 基值, 与unloadRestore口径一致); 帧轮转态恢复帧0显示
            ctx.svgAnimTime = 0;
            ctx.svgAnimPlaying = false;
            if (!ctx.svgAnimPlayTracks.empty()) editorSvgAnimUnloadPlayTracks();
            else ctx.setDisplayFrameExclusive(0);
            ctx.compositeDirty = true;
            ctx.markSceneDirtyFull();
            return false;
        }
        // (#3063 F2) 播放装载态: 轨道求值链驱动画面(渲染链 svgAnimPlayTracks
        // 分支连续插值), 只推进时间, 不改显示组(帧0组独显保持);
        // 暂停态装载表已被卸载清空→走下方帧号映射(帧组独显恢复)
        if (ctx.svgAnimPlaying && !ctx.svgAnimPlayTracks.empty()) {
            // (#3067 F5) 有限循环: 累计时钟直喂求值器(trackTiming按repeatCount
            // 计轮次, activeDur=dur×n, 播满轨道inactive=回基值; 上方停播兜底);
            // 无限=单轮模回(现状)
            if (total > 0 && docRepeat <= 0 && ctx.svgAnimTime >= total)
                ctx.svgAnimTime = std::fmod(ctx.svgAnimTime, total);
            return true;   // 连续渲染=时钟真实速率(同轨道分支口径)
        }
        if (total <= 0) return false;
        // 帧轮转分支: 无限=模回(现状); 有限=累计钟不回绕(轮次由上方停播判定),
        // 帧号映射取循环内时间(fmod)
        if (docRepeat <= 0 && ctx.svgAnimTime >= total)
            ctx.svgAnimTime = std::fmod(ctx.svgAnimTime, total);
        const double tm = (docRepeat > 0)
                              ? std::fmod(std::max(0.0, ctx.svgAnimTime), total)
                              : ctx.svgAnimTime;
        int fr = (int)dur.size() - 1;   // 兜底=尾帧(浮点容差)
        double acc = 0;
        for (int k = 0; k < (int)dur.size(); k++) {
            acc += dur[k];
            if (tm < acc) { fr = k; break; }
        }
        const bool frChanged = (fr != ctx.animFrameCur);
        if (frChanged) ctx.setDisplayFrameExclusive(fr);
        // 播放中恒true: needsUpdate 恒真→不进编辑空转跳帧(连续渲染=时钟真实
        // 速率, 同SVG轨道分支口径); 暂停态仅帧号变化(含seek)才重绘
        return ctx.svgAnimPlaying || frChanged;
    }
    if (!ctx.svgAnimPlaying || ctx.svgAnims.empty() || dt <= 0) return false;
    ctx.svgAnimTime += dt;
    return true;
}

void editorPreviewHandleClick() {
    editorExitPreviewMode();
}

// 预览模式当前帧歌词(帧text元数据; 保持到下一帧文本代替)
std::string editorPreviewLyrics() {
    if (!g_ctx.previewMode) return "";
    return s_previewPlayer.frameLyrics();
}

// 预览模式帧音频消费(帧切换换曲; 主循环每帧调用)
void editorPreviewPollFrameAudio() {
    if (!g_ctx.previewMode) return;
    fcp::FcpMetadataItem audio;
    if (s_previewPlayer.takeFrameAudio(audio))
        imageOpsPlayFrameAudio(audio);
}

// 预览模式播放器访问(视频面板控制动画+内嵌音频)
FcpAnimPlayer* editorPreviewPlayer() {
    if (!g_ctx.previewMode) return nullptr;
    return s_previewPlayer.isLoaded() ? &s_previewPlayer : nullptr;
}


// (#2678保留模式) 画布区域脏标记(画布像素坐标→屏幕坐标并集)
// 画笔dab/局部编辑用; 视图有旋转/翻转时canvasToScreen映射不成立→全量(保守正确)
void EditorContext::markSceneDirtyCanvasRect(int cx0, int cy0, int cx1, int cy1) {
    if (std::abs(viewRotation) > 0.01f || canvasRot != 0 || canvasFlipH || canvasFlipV) {
        markSceneDirtyFull(); return;
    }
    float pad = 2.0f;   // 光栅化边缘余量
    float ax, ay, bx, by;
    canvasToScreen((float)cx0, (float)cy0, ax, ay);
    canvasToScreen((float)cx1, (float)cy1, bx, by);
    int sx0 = (int)std::floor(std::min(ax, bx) - pad);
    int sy0 = (int)std::floor(std::min(ay, by) - pad);
    int sx1 = (int)std::ceil(std::max(ax, bx) + pad);
    int sy1 = (int)std::ceil(std::max(ay, by) + pad);
    if (!sceneDirtyValid) {
        sceneDirtyX0 = sx0; sceneDirtyY0 = sy0;
        sceneDirtyX1 = sx1; sceneDirtyY1 = sy1;
        sceneDirtyValid = true;
    } else {
        sceneDirtyX0 = std::min(sceneDirtyX0, sx0);
        sceneDirtyY0 = std::min(sceneDirtyY0, sy0);
        sceneDirtyX1 = std::max(sceneDirtyX1, sx1);
        sceneDirtyY1 = std::max(sceneDirtyY1, sy1);
    }
}

// (#2678保留模式) scissored清零: erase blend(dst*=(1-srcA)) + 不透明白quad → dst全0
// (ClearRenderTargetView不受scissor限制, 局部清零必须走光栅化)
static render::TexHandle s_scissorClearTex = render::INVALID_TEX;
static void editorScissorClear(render::MeshHandle mesh, int fboW, int fboH) {
    if (s_scissorClearTex == render::INVALID_TEX) {
        s_scissorClearTex = render::g_backend->createStreamingTexture(1, 1);
        if (s_scissorClearTex == render::INVALID_TEX) return;
        const uint8_t white[4] = {255, 255, 255, 255};
        render::g_backend->updateTextureData(s_scissorClearTex, white, 1, 1);
    }
    render::Mat4 mvp;
    buildImageMVP_FBO(mvp, (float)fboW, (float)fboH, 1.0f, 0.0f, 0.0f, 0.0f,
                      (float)fboW, (float)fboH, 0.0f);
    render::g_backend->setBlendMode(1);
    render::g_backend->renderMesh(mesh, s_scissorClearTex, mvp, 1.0f, 0, 0, 0);
    render::g_backend->setBlendMode(0);
}

// (#2847风主令) 画布空间图层→屏幕显示MVP唯一实现(图片编辑/看图共用同一数学):
// viewer缩放/旋转/平移 + 图层自身offset/rotation/scale (渲染几何=画布左上锚定)
// edScale = 显示像素/画布像素(viewer口径下 = v.scale*baseW/canvasW)
void buildCanvasLayerShowMVP(render::Mat4& mvp, float lW, float lH,
                             float lOffX, float lOffY, float layerRot,
                             float layerSX, float layerSY,
                             int canvasW, int canvasH, int fboW, int fboH,
                             float edScale, float viewRot,
                             float viewOffX, float viewOffY) {
    float canvasAnchorX = (lOffX + lW * 0.5f - canvasW * 0.5f) * edScale;
    float canvasAnchorY = (lOffY + lH * 0.5f - canvasH * 0.5f) * edScale;
    float screenOffX = viewOffX + canvasAnchorX;
    float screenOffY = viewOffY + canvasAnchorY;
    bool hasLayerRot = std::abs(layerRot) > 0.01f;
    bool hasLayerScale = std::abs(layerSX - 1.f) > 0.01f || std::abs(layerSY - 1.f) > 0.01f;
    if (!hasLayerRot && !hasLayerScale) {
        buildImageMVP_FBO(mvp, lW, lH, edScale, viewRot,
                          screenOffX, screenOffY, (float)fboW, (float)fboH, 0.0f);
        return;
    }
    // 正交投影
    render::Mat4 ortho;
    for (int j = 0; j < 16; ++j) ortho[j] = 0.0f;
    ortho[0] = 2.0f / fboW;
    ortho[5] = -2.0f / fboH;
    ortho[10] = 1.0f;
    ortho[12] = -1.0f;
    ortho[13] = 1.0f;
    ortho[15] = 1.0f;
    // viewer平移 (屏幕中心 + viewer偏移 + 图层偏移)
    float dispW = lW * edScale;
    float dispH = lH * edScale;
    render::Mat4 Tview;
    render::mat4Identity(Tview);
    Tview[12] = fboW * 0.5f + screenOffX;
    Tview[13] = fboH * 0.5f + screenOffY;
    // viewer旋转
    float vrad = viewRot * 3.14159265358979f / 180.0f;
    float vrc = cosf(vrad), vrs = sinf(vrad);
    render::Mat4 Rview;
    for (int j = 0; j < 16; ++j) Rview[j] = 0.0f;
    Rview[0] = vrc;  Rview[1] = vrs;
    Rview[4] = -vrs; Rview[5] = vrc;
    Rview[10] = 1.0f; Rview[15] = 1.0f;
    // viewer缩放 (半尺寸)
    render::Mat4 Sview;
    for (int j = 0; j < 16; ++j) Sview[j] = 0.0f;
    Sview[0] = dispW * 0.5f;
    Sview[5] = dispH * 0.5f;
    Sview[10] = 1.0f; Sview[15] = 1.0f;
    // 图层缩放 (相对于画布中心)
    render::Mat4 Slayer;
    for (int j = 0; j < 16; ++j) Slayer[j] = 0.0f;
    Slayer[0] = std::max(layerSX, 0.001f);
    Slayer[5] = std::max(layerSY, 0.001f);
    Slayer[10] = 1.0f; Slayer[15] = 1.0f;
    // 图层旋转
    float lrad = layerRot * 3.14159265358979f / 180.0f;
    float lrc = cosf(lrad), lrs = sinf(lrad);
    render::Mat4 Rlayer;
    for (int j = 0; j < 16; ++j) Rlayer[j] = 0.0f;
    Rlayer[0] = lrc;  Rlayer[1] = lrs;
    Rlayer[4] = -lrs; Rlayer[5] = lrc;
    Rlayer[10] = 1.0f; Rlayer[15] = 1.0f;
    // MVP = ortho * Tview * Rview * Rlayer * Sview * Slayer
    // 变换顺序(应用于顶点): Slayer → Sview → Rlayer → Rview → Tview → ortho
    // 先Sview(图层宽高比)再Rlayer(旋转): 避免非均匀缩放拉伸旋转后的图像
    render::Mat4 tmp1, tmp2, tmp3;
    render::mat4Mul(tmp1, Sview, Slayer);
    render::mat4Mul(tmp2, Rlayer, tmp1);
    render::mat4Mul(tmp3, Rview, tmp2);
    render::Mat4 tmp4;
    render::mat4Mul(tmp4, Tview, tmp3);
    render::mat4Mul(mvp, ortho, tmp4);
}

// 显示用图层quad的屏幕MVP: viewer缩放/旋转/平移 + 图层自身offset/rotation/scale
// (渲染几何=画布左上锚定; 图层循环与(#2744)蒙版棋盘层绘制共用同一份数学)
static void buildEditorLayerShowMVP(render::Mat4& mvp, const Layer* l,
                                    int canvasW, int canvasH, int fboW, int fboH,
                                    float edScale, float viewRot,
                                    float viewOffX, float viewOffY) {
    buildCanvasLayerShowMVP(mvp, (float)l->w, (float)l->h, l->effOffX(), l->effOffY(),   // (#3046) 有效偏移
                            l->rotation, l->scaleX, l->scaleY,
                            canvasW, canvasH, fboW, fboH, edScale, viewRot,
                            viewOffX, viewOffY);
}

// ---- (#2983-R6) 一步到位呈现门控 ----
// 问题: 编辑模式进入/翻页时分层资源(背景#bgrm + 各层stratum)异步逐个到达, 合成
// 帧逐步变化; 到达瞬态存在"stratum + 全量烘焙兜底"并存的重影窗口。门控=显示页
// 装配完成前不产出编辑合成帧: 进场期(false)回落看图原图(=未编辑页最终外观,
// viewer 正在显示该页 → 天然完美占位), 翻页期(true 冻结)保留上一帧合成纹理;
// 装配完成的那一帧才首次呈现编辑合成 → 一步到位且无中间态可见。
// 超时兜底: 进场 8s / 翻页 1.5s(插件失败或首访慢时退化为原渐进路径, 永不无限等)。
// 前提: 每帧上方 poll 泵(背景/stratum 管线)先于门控运行 — 门控只挡"绘制呈现",
// 不挡装配推进(无死锁)。
namespace {
int    g_gatePage = -2;          // 门控作用页(-2=未初始化)
double g_gateT0 = 0.0;           // 本页门控起始时刻
bool   g_gateOpen = false;       // 本页已开闸(首次呈现完成, 本页后续帧恒直通)
bool   g_gateEverOpen = false;   // 会话内曾开闸(区分进场回落 vs 翻页冻结)
double r6Now() {
    return std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

void editorPresentGateReset() {
    g_gatePage = -2; g_gateOpen = false; g_gateEverOpen = false;
}

// (#2983-R6) 门控持有中: 页装配未完成且未开闸 → 必须逐帧驱动 renderEditorLayers
// (poll 泵 + 就绪判定)。画布未就绪时 renderEditorLayers 早退, 不计入(避免空转)。
bool presentGateHolding() {
    return g_ctx.active && g_ctx.hasPageStructure() && !g_gateOpen &&
           g_ctx.canvasW > 0 && g_ctx.canvasH > 0;
}

// 页装配完成判定: 背景层在位(或失败备忘=放行)且无在飞请求; 显示页各可见对象层
// (stratum keep 非空)stratum 新鲜。keep 空=偏离层走数据路径=即就绪; 普通像素层
// 无 stratum 亦就绪。
static bool pageAssemblyReady(EditorContext& ctx, int dp) {
    if (ctx.baseFullPending) return false;                   // (#2983-R6) 底图全量
    // 补齐(#2678)逐帧上传中: 图层纹理仍在锐化=外观未定, 必须一并等待
    // (#2983-R7) 残底背景只对**有 PDF 编辑源**的文档有意义: 普通页工程(.fcc/.ora
    // 无 pdfEditSource)永不产生 #bgrm 背景层 → bgMissing 恒成立 → 门控白等 8s
    // 超时(风主#15187 "打开 t.fcc 进入编辑页面渲染延迟几秒"根因)。
    if (!ctx.pdfEditSource.empty()) {
        if (ctx.pageBgReqPage == dp) return false;             // 背景请求在飞
        if (!pageHasBackgroundLayer(ctx, dp) &&
            ctx.pageBgFailed.find(dp) == ctx.pageBgFailed.end())
            return false;                                      // 缺背景未收割
    }
    for (auto& l : ctx.layers) {
        if (!l || !l->visible || !groupOnDisplay(ctx, l.get())) continue;
        if (!layerOnDisplayPage(ctx, l.get())) continue;
        if (l->pageBgStratum) continue;                        // 惰性背景层
        std::vector<int> keep;
        layerStratumKeep(*l, keep);
        if (keep.empty()) continue;                            // 数据路径层
        // (#2983-R6) 失败备忘层: sync 不再重请求(同集不重试), 该层已按数据路径
        // 兜底呈现=内容恒可见 → 视为就绪; 否则门控白等到 8s 超时(风主#15187
        // "进入编辑后图片编辑区域几秒不更新"根因之一)
        if (ctx.stratumFailed.count(stratumKeepSigM(keep, ctx.stratumCurM))) continue;  // (#2983-R11)
        if (!layerStratumFresh(*l)) return false;              // stratum 在途/未达
    }
    return true;
}

// (#2983-R7) 门控诊断: 首个未就绪项(定位装配耗时构成/卡点), 就绪返回 nullptr
static const char* pageAssemblyBlockReason(EditorContext& ctx, int dp) {
    if (ctx.baseFullPending) return "baseFullPending";
    if (!ctx.pdfEditSource.empty()) {
        if (ctx.pageBgReqPage == dp) return "bgReqInflight";
        if (!pageHasBackgroundLayer(ctx, dp) &&
            ctx.pageBgFailed.find(dp) == ctx.pageBgFailed.end())
            return "bgMissing";
    }
    for (auto& l : ctx.layers) {
        if (!l || !l->visible || !groupOnDisplay(ctx, l.get())) continue;
        if (!layerOnDisplayPage(ctx, l.get())) continue;
        if (l->pageBgStratum) continue;
        std::vector<int> keep;
        layerStratumKeep(*l, keep);
        if (keep.empty()) continue;
        if (ctx.stratumFailed.count(stratumKeepSigM(keep, ctx.stratumCurM))) continue;  // (#2983-R11)
        if (!layerStratumFresh(*l)) return l->name.c_str();
    }
    return nullptr;
}

// 进场回落看图原图的身份校验: viewer 当前纹理确属编辑源同文件且与画布同页尺寸
// (常规流程=看图页直接进编辑, 恒成立; RPC 换文件进入等场景不成立 → 立即开闸走
// 渐进, 避免错误占位画面)
static bool viewerFallbackValid(EditorContext& ctx) {
    auto& v = g_viewer;
    if (v.textureId == 0 || !v.dimsLoaded) return false;
    // (#2983-R7) 路径同一化比较: pdfEditSource 来自工程元数据/插件产出常为 '/' 且
    // 大小写不同, 直接 rfind 前缀判等必然失配 → 占位被判无效 → 门控立即开闸 =
    // 装配期渐进变化可见(风主#15187 "渲染逐步变化/延迟")
    auto norm = [](std::string s) {
        for (auto& c : s) { c = (char)tolower((unsigned char)c); if (c == '\\') c = '/'; }
        return s;
    };
    const std::string a = norm(v.currentSource), b = norm(ctx.pdfEditSource);
    if (a.rfind(b, 0) != 0) return false;
    return v.currentNaturalW == ctx.canvasW && v.currentNaturalH == ctx.canvasH;
}

bool renderEditorLayers(int winX, int winY, int fboW, int fboH, bool allowHold) {
    auto& ctx = g_ctx;
    if (!render::g_backend) return false;
    // 使用编辑器专用简单四边形网格(4顶点), 替代512x512物理变形网格(26万顶点)
    render::MeshHandle mesh = g_editorMesh;
    if (mesh == render::INVALID_MESH) return false;
    if (ctx.canvasW <= 0 || ctx.canvasH <= 0) return false;

    // (#2678风主令) 每帧同步视口几何：面板定位/命中映射与 GPU 绘制同口径
    syncEditorViewFromViewer();

    // (#2678风主令·进入即时) 每帧有界推进底图全量补齐（后台解码/分块上传让路交互）
    pollEditorFullUpgrade();

    auto& v = g_viewer;

    // (#14960 规则5) 页面结构工程: 当前显示页(选中首页)切换 → 可见图层集合整体变更,
    // 强制场景全量重建(选中变化本身不置脏, 否则画面停留在旧页图层组合)
    {
        static int s_lastDisplayPage = -2;   // 主线程唯一渲染路径调用
        int dp = ctx.hasPageStructure() ? ctx.currentEditPage() : -1;
        if (dp != s_lastDisplayPage) {
            s_lastDisplayPage = dp;
            ctx.sceneValid = false;
            ctx.compositeDirty = true;   // (#14960) 显示集变化: getCompositeTexture 缓存须重建
            // (#2944 规则5·惰性资源) 切页即释放非显示层显示期资源(全页工程的
            // GPU/mask 驻留量与页数解耦); maskVecSig=0 令每帧对账置脏 →
            // 新显示页图层的蒙版/矢量RT按需重建
            // (#15073/#15184) 多组同显: 组显示的可见层不释放(用户点亮其他组
            // 眼睛, 独显只改组级 groupHidden 不破坏层 visible)
            int rel = 0;
            for (auto& l : ctx.layers) {
                if (!l || (l->visible && groupOnDisplay(ctx, l.get()))) continue;
                if (layerOnDisplayPage(ctx, l.get())) continue;
                layerReleaseDisplayResources(l.get());
                // (#2944) 惰性背景层切走清 pixels(派生数据: fcp 保存自动跳过空
                // 像素层 → .fcc 不含惰性背景; 重显示时 poll 按需重请求回填)
                // (#2923) 文本层烘焙缓存同口径: textItems 为数据源, 切走清空,
                // 重显示时 renderEditorLayers 按需 bake 重建
                if ((l->pageBgStratum || l->isTextLayer) && !l->pixels.empty())
                    std::vector<uint8_t>().swap(l->pixels);
                rel++;
            }
            dbgPrint("[editor] (#2944) 显示页切换 → %d: 释放%d层非显示资源 (共%zu层)\n",
                     dp, rel, ctx.layers.size());
        }
    }
    // (#2944) 惰性页背景: 收割完成请求/为缺背景的显示页发起(每帧轻检查)
    pollPageBackground(ctx);
    // (#15106/#15112) stratum 管线: 每帧对账入队 + 收割(填像素/置脏)。
    // (#2955) 保存确认框打开期间冻结管线: 用户正在决定退出, 继续每帧泵
    // 队列=弹框渲染被插件管线拖慢(实测渲染帧 SLOW 508ms)+退出判定期
    // stratum 风暴续跑。取消退出 → 管线无损恢复(队列/在飞原样); 确认
    // 退出 → exitEditor 的 cancelStratumRequests 弃用在飞。
    if (!s_showSaveDialog) {
        editorStratumSync();
        pollStratumRequests();
    }

    // (#2983-R6) 一步到位门控: 上方 poll 泵照常推进装配; 显示页未就绪时本帧不
    // 产出编辑合成(renderer 据返回值回落看图原图/冻结上一帧), 就绪帧才首次呈现
    if (allowHold && ctx.hasPageStructure()) {
        int dp = ctx.currentEditPage();
        if (dp != g_gatePage) {
            g_gatePage = dp;
            g_gateT0 = r6Now();
            g_gateOpen = false;
        }
        if (!g_gateOpen) {
            bool enterHold = !g_gateEverOpen;   // 会话首次呈现(进场) vs 翻页冻结
            const double waited = r6Now() - g_gateT0;
            if (pageAssemblyReady(ctx, dp) || waited > (enterHold ? 8.0 : 1.5)) {
                g_gateOpen = true;
                g_gateEverOpen = true;
                // (#2983-R7) 开闸诊断: 等待时长 + 触发原因(就绪/超时) + 超时时的卡点
                dbgPrint("[editor] (#2983-R7) 门控开闸 P%d: %.0fms %s%s\n", dp,
                         waited * 1000.0,
                         (waited > (enterHold ? 8.0 : 1.5)) ? "超时兜底" : "装配完成",
                         (waited > (enterHold ? 8.0 : 1.5))
                             ? (std::string(" 卡点=") +
                                (pageAssemblyBlockReason(ctx, dp) ? pageAssemblyBlockReason(ctx, dp) : "?")).c_str()
                             : "");
            } else if (enterHold && viewerFallbackValid(ctx)) {
                static double s_holdLogT = 0.0;   // (#2983-R7) 持有期节流诊断(0.5s)
                if (r6Now() - s_holdLogT > 0.5) {
                    s_holdLogT = r6Now();
                    dbgPrint("[editor] (#2983-R7) 门控持有 P%d %.0fms 卡点=%s\n", dp,
                             waited * 1000.0,
                             pageAssemblyBlockReason(ctx, dp) ? pageAssemblyBlockReason(ctx, dp) : "?");
                }
                return false;   // 进场: 回落看图原图(=未编辑页最终外观占位)
            } else if (!enterHold && ctx.compositeTexHandle) {
                return true;    // 翻页: 冻结上一帧合成纹理
            } else if (enterHold) {
                g_gateOpen = true; g_gateEverOpen = true;  // 占位源无效(换文件进入): 立即开闸渐进
            } else {
                g_gateOpen = true; g_gateEverOpen = true;  // 无合成纹理可冻结: 开闸渐进
            }
        }
    }

    // 0. (#2678保留模式) 创建/重建场景纹理与图层透明暂存 (均backbuffer尺寸)
    // compositeTex=持久场景(棋盘+阴影+图层全合成驻留GPU);
    // layersRT=图层透明合成暂存(mask擦除语义: 图层须先在透明buffer合成再叠上棋盘)
    if (ctx.compositeTexHandle == 0 || ctx.compositeTexW != fboW || ctx.compositeTexH != fboH) {
        if (ctx.compositeTexHandle) render::g_backend->destroyTexture(ctx.compositeTexHandle);
        // createStagingTexture: 初始全0(透明), 支持作为render target
        ctx.compositeTexHandle = render::g_backend->createStagingTexture(fboW, fboH);
        ctx.compositeTexW = fboW;
        ctx.compositeTexH = fboH;
        ctx.sceneValid = false;
    }
    if (ctx.layersRTHandle == 0 || ctx.layersRTW != fboW || ctx.layersRTH != fboH) {
        if (ctx.layersRTHandle) render::g_backend->destroyTexture(ctx.layersRTHandle);
        ctx.layersRTHandle = render::g_backend->createStagingTexture(fboW, fboH);
        ctx.layersRTW = fboW;
        ctx.layersRTH = fboH;
        ctx.sceneValid = false;
    }
    if (!ctx.compositeTexHandle || !ctx.layersRTHandle) return false;

    // 0. 清除GPU变形buffer (布料物理效果可能残留, 会覆盖编辑器quad顶点位置)
    // 编辑器渲染的是平面2D图层, 不应有任何变形
    render::g_backend->setDeformBuffer(nullptr, 0);
    render::g_backend->setBlendMode(0);
    // 编辑器有效缩放: 与棋盘层共用 syncEditorViewFromViewer 的看图镜像口径
    float edScale = ctx.viewScale;
    // (#2957) 画布旋转/翻转显示几何: 显示链 D=T·R(viewerRot+canvasRot)·S·F(flip)
    // — 所有画布相关MVP(阴影/棋盘/图层/矢量/预览)统一经此口径, 与坐标三函数
    // (screenToCanvas等)同一数学。翻转=MVP右乘镜像矩阵(模型空间绕画布中心)。
    const float edViewRot = ctx.edViewRotDeg();
    const bool edFlipH = ctx.edViewFlipH(), edFlipV = ctx.edViewFlipV();
    auto edApplyFlip = [&edFlipH, &edFlipV](render::Mat4& mvp) {
        if (!edFlipH && !edFlipV) return;
        render::Mat4 F;
        render::mat4Identity(F);
        if (edFlipH) F[0] = -1.f;
        if (edFlipV) F[5] = -1.f;
        render::Mat4 tmp;
        render::mat4Mul(tmp, mvp, F);
        std::memcpy(mvp, tmp, sizeof(tmp));
    };
    // (#2878七轮·矢量图大小模式间统一) 矢量显示比=**浮点同式**(v.scale×
    // baseW/canvasW, 与看图drawVecOverlay的showScale逐位同值) — 编辑器
    // 底图用取整edScale(防闪烁), 矢量RT/quad/区域用浮点: 风主实测"看图
    // 矢量图被小幅放大vs编辑大小同WARP"=取整口径与浮点口径的模式间差
    float vecEdScale = (v.baseW > 0)
        ? v.scale * v.baseW / (float)std::max(1, ctx.canvasW) : edScale;
    // (#2951) 位图图层过滤与看图底图同口径: 看图主图quad从不设最近邻(恒线性),
    // 编辑器旧"≥100%或半整数倍=最近邻"使同一纹理在编辑态锐一档 → 进编辑整幅
    // 字形/边缘逐像素跳变(冷路径viewdiff实测0.045)。仅当texel与屏幕像素严格
    // 点对点(缩放=1且quad左上角落在整数像素界)时两种过滤同果, 才用最近邻。
    {
        float dispW2 = ctx.canvasW * edScale * 0.5f;
        float dispH2 = ctx.canvasH * edScale * 0.5f;
        float left = fboW * 0.5f + ctx.viewOffsetX - dispW2;
        float top = fboH * 0.5f + ctx.viewOffsetY - dispH2;
        // (#2957) 画布旋转/翻转下quad采样非轴对齐, 两种过滤不再同果 → 恒线性
        bool pointToPoint = std::abs(edScale - 1.0f) < 1e-4f &&
                            std::abs(left - std::round(left)) < 1e-3f &&
                            std::abs(top - std::round(top)) < 1e-3f &&
                            !ctx.edViewRotated90() &&
                            !ctx.canvasFlipH && !ctx.canvasFlipV;
        render::g_backend->setNearestFilter(pointToPoint);
    }

    // 1. 确保所有可见图层的纹理是最新的(仅上传dirty图层)
    // (#2678保留模式) 上传覆盖整层GPU纹理 → 全量重画(上传本身低频)
    // (#15184) 组级显示过滤: 隐藏组不触发矢量RT管线(组显示&&层visible)
    bool anyVecLayer = false;
    for (const auto& l : ctx.layers)
        if (l && l->visible && l->isCurveLayer && l->isVectorLayer &&
            layerOnDisplayPage(ctx, l.get()) && groupOnDisplay(ctx, l.get()))
            { anyVecLayer = true; break; }
    // (#2847) 矢量显示系数与区域(与看图共用唯一口径, slot=1): 系数按**目标**缩放
    // (targetScale*baseW/canvasW), 动画期沿用旧RT并在premul域插值显示 → 尺寸错位
    // 不产生暗边; RT覆盖画布**可见区域×显示像素比** → 任意放大都清晰且内存有界
    // (旧口径"画布×ss≤16.7M像素"护栏 = 放大到一定比例矢量不再变清晰的根因)。
    float edTargetScale = (v.baseW > 0)
        ? v.targetScale * v.baseW / (float)std::max(1, ctx.canvasW) : edScale;
    // (#2878) 手势标志=缩放/拖动/旋转/Alt平移任一动画: 动画期区域量化到固定
    // 网格→sig稳定零重渲(拖动平移旧版只看zoomAnimating→视口四角逐帧亚像素
    // 变化→RT逐帧重建churn); 静定后精确区域一次性重建
    bool vecGestureActive = v.zoomAnimating || v.isDragging ||
                             v.rotAnimating || v.offsetAnimating;
    float vecDispSS = anyVecLayer ? vectorDisplaySuperSample(edTargetScale, ctx.canvasW,
                                                              ctx.canvasH, vecGestureActive, 1) : 1.f;
    // 光栅系数封顶(与看图同一口径, 矢量浮点显示比): 不超过当前实际显示比
    const float vecRasterSS = vectorDisplayRasterScale(vecDispSS, vecEdScale);
    // 图层→光栅区域(画布对齐层=可见子区域; 变换层回退整幅画布+护栏系数);
    // false=画布完全移出视口(无可见矢量)
    auto vectorRegionFor = [&](const Layer& l, VectorDisplayRegion& reg) -> bool {
        if (vectorLayerCanvasAligned(l, ctx.canvasW, ctx.canvasH))
            // (#2957) 区域逆变换含画布旋转(90°可见区域=画布旋转后覆盖); 翻转绕
            // 画布中心对称, 不影响可见AABB(RT内容为画布坐标, 翻转只在显示MVP)
            return vectorDisplayRegion(ctx.canvasW, ctx.canvasH, vecRasterSS,
                                       ctx.edViewRotDeg(), ctx.viewOffsetX, ctx.viewOffsetY,
                                       fboW, fboH, reg, vecEdScale, vecGestureActive);
        const float sc = clampFullCanvasScale(vecRasterSS, ctx.canvasW, ctx.canvasH);
        reg.x0 = 0.f; reg.y0 = 0.f;
        reg.x1 = (float)ctx.canvasW; reg.y1 = (float)ctx.canvasH;
        reg.rasterScale = sc;
        reg.W = (int)std::lround(ctx.canvasW * (double)sc);
        reg.H = (int)std::lround(ctx.canvasH * (double)sc);
        return reg.W > 0 && reg.H > 0;
    };
    // (#2955) 惰性层解压兜底: 显示页数据未载入(载入只解压入口页/undo快照恢复/
    // 任何切入路径) → 按需同步解压。幂等(lazySrc 清空后零开销; 页内层数有限,
    // 单帧一次解压)。UI 展开页面路径(renderRightPanel)同入口, 双保险。
    // (#15073/#15184) visible 的非显示页层(多组同显=组显示)同需解压
    for (const auto& l : ctx.layers)
        if (l && !l->lazySrc.empty() &&
            (layerOnDisplayPage(ctx, l.get()) ||
             (l->visible && groupOnDisplay(ctx, l.get())))) {
            ctx.lazyLoadPagePixels(l->page >= 0 ? l->page : ctx.pdfEditPage);
            break;   // 单次调用解压该页全部惰性层
        }
    for (auto& l : ctx.layers) {
        // (#15184) 组级显示过滤: 隐藏组不参与光栅化/GPU上传(资源纪律)
        if (!l || !l->visible || !groupOnDisplay(ctx, l.get())) continue;
        // (#14960 规则5·惰性资源) 只有当前显示页图层参与光栅化/GPU上传 —
        // 全页工程每帧对数百层 ensure 会让共享矢量RT缓存(LRU=6)逐帧抖动,
        // 造成 create/destroy 风暴(retire积压无界 → RSS线性暴涨)
        // (#15073/#15184) 页面结构工程: 多组同显(组显示, groupHidden外)的层也
        // 参与(用户点亮其他组眼睛); 普通工程 layerOnDisplayPage 恒 true(不变)
        if (!layerOnDisplayPage(ctx, l.get()) &&
            !(ctx.hasPageStructure() && l->visible)) continue;
        // (#2951 同源架构) 未编辑 PDF 对象层不参与光栅化/上传(背景已含原内容)
        if (pdfObjSkipRender(l.get())) continue;
        // (#2923) 文本层惰性bake: 切入新显示页时 pixels 为空(载入/切页释放只
        // 保留当前页烘焙缓存), 此时按需重建再上传(textItems 为数据源)
        if (l->isTextLayer && l->pixels.empty() && !l->textItems.empty()) {
            l->pixels.assign((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
            // (#15112) 谓词=残底−该层 stratum keep: 未编辑项由分层像素承载不烘焙
            const std::vector<int> bs =
                editorTextBakeApplied(l->page >= 0 ? l->page : ctx.pdfEditPage, *l);
            fccedit::bakeTextItems(l->textItems, l->pixels.data(), ctx.canvasW, ctx.canvasH,
                                   bs.empty() ? nullptr : &bs);
            l->texDirty = true;
        }
        if (l->texDirty) { l->uploadTexture(); ctx.markSceneDirtyFull(); }
        // (#15112 stratum) 分层渲染像素纹理上传(派生资源, 与 texHandle 独立)
        // (#2983-R11) @M 档: 纹理按 stratum 实际渲染尺寸创建(M 档=放大重光栅化,
        // 渲染 MVP 仍画布几何 → 无极放大采样清晰)
        if (l->stratumTexDirty && !l->stratumRgba.empty()) {
            auto* B = render::g_backend;
            if (B) {
                const int sw = l->stratumW > 0 ? l->stratumW : ctx.canvasW;
                const int sh = l->stratumH > 0 ? l->stratumH : ctx.canvasH;
                if ((size_t)sw * sh * 4 > l->stratumRgba.size()) {   // 尺寸失配守卫
                    l->stratumTexDirty = false;
                } else {
                    if (l->stratumTex) B->destroyTexture((render::TexHandle)l->stratumTex);
                    l->stratumTex = B->createStreamingTexture(sw, sh);
                    if (l->stratumTex != render::INVALID_TEX)
                        B->updateTextureData((render::TexHandle)l->stratumTex,
                                             l->stratumRgba.data(), sw, sh);
                    l->stratumTexDirty = false;
                    ctx.markSceneDirtyFull();
                }
            }
        }
        if (l->isCurveLayer && l->maskTexDirty && l->hasEraseMask()) {
            l->uploadMaskTexture();
            ctx.markSceneDirtyFull();
        }
        // (#2820/#13999) 矢量图线框层: 内容签名变化即重建GPU矢量RT并全量重画
        // (#2847) 按共用区域口径重渲(区域/系数/内容变化即重建, 清晰渲染)
        // (#2878) 笔迹进行中(vectorStrokeLive): 跳过签名重建(锚点未填, 重渲=
        // 清空dispTex=增量笔迹不显示); 显示链直通vectorTex(画布1:1, 像素模式
        // 同架构), 收尾清标志后正常重建(幂等=零跳变)
        if (l->isCurveLayer && l->isVectorLayer && !l->vectorStrokeLive) {
            VectorDisplayRegion reg;
            if (!vectorRegionFor(*l, reg)) continue;
            uint64_t before = l->vectorDispSig;
            if (!ctx.svgAnims.empty())   // (#3042 S3) 动画层: 按时间轴位置求值显示
                ensureSvgAnimVectorDisplay(*l, ctx.canvasW, ctx.canvasH, reg,
                                           ctx.svgAnims, ctx.svgAnimTime);
            else if (!ctx.svgAnimPlayTracks.empty()) {
                // (#3063 F2) 播放装载态: 帧差异轨道按宿主层分表连续求值
                // (linear 插值=帧时刻间平滑过渡; 宿主层外帧层走普通显示=
                // 帧组独显下其余帧层已隐藏, 宿主层无轨道时同普通显示)
                auto it = ctx.svgAnimPlayTracks.find(l.get());
                if (it != ctx.svgAnimPlayTracks.end())
                    ensureSvgAnimVectorDisplay(*l, ctx.canvasW, ctx.canvasH, reg,
                                               it->second, ctx.svgAnimTime, true);
                else
                    ensureLayerVectorDisplayTexture(*l, ctx.canvasW, ctx.canvasH, reg);
            }
            else
                ensureLayerVectorDisplayTexture(*l, ctx.canvasW, ctx.canvasH, reg);
            if (before != l->vectorDispSig) ctx.markSceneDirtyFull();
        }
    }

    // 1.2 预览模式: 看图模式语义 — 动画帧不叠加, 动画播放预览纹理
    // 渲染 单张预览帧纹理(画布大小, 已含背景) 按画布MVP到compositeTex
    if (ctx.previewMode) {
        const uint8_t* prgba = nullptr;
        int pw = 0, ph = 0;
        if (s_previewPlayer.isLoaded()) {
            prgba = s_previewPlayer.getFrameRGBA();
            pw = s_previewPlayer.getWidth();
            ph = s_previewPlayer.getHeight();
        } else {
            // 静态预览: 从背景重建(非动画帧可见层) — 每次进入预览时重建
            if (s_previewStaticBg.empty()) {
                buildPreviewBackground(s_previewStaticBg);
            }
            if (!s_previewStaticBg.empty()) {
                prgba = s_previewStaticBg.data();
                pw = ctx.canvasW;
                ph = ctx.canvasH;
            }
        }
        if (!prgba || pw <= 0 || ph <= 0) return false;

        // 创建/更新预览流式纹理
        if (!s_previewTex || s_previewTexW != pw || s_previewTexH != ph) {
            if (s_previewTex) render::g_backend->destroyTexture((render::TexHandle)s_previewTex);
            s_previewTex = render::g_backend->createStreamingTexture(pw, ph);
            s_previewTexW = pw;
            s_previewTexH = ph;
        }
        if (!s_previewTex) return false;
        render::g_backend->updateTextureData((render::TexHandle)s_previewTex, prgba, pw, ph);

        if (!render::g_backend->beginPaintTarget(ctx.compositeTexHandle)) return false;
        render::g_backend->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
        render::Mat4 mvp;
        buildImageMVP_FBO(mvp, (float)pw, (float)ph, edScale, edViewRot,
                          v.offsetX, v.offsetY, (float)fboW, (float)fboH, 0.0f);
        edApplyFlip(mvp);   // (#2957) 画布翻转镜像
        render::g_backend->renderMesh(mesh, (render::TexHandle)s_previewTex, mvp, 1.f, 0, 0, 0);
        render::g_backend->endPaintTarget();
        return true;
    }

    // (#2678保留模式) 场景键: 视图/画布/结构/开关任一变化 → 全量重画。
    // 结构签名覆盖图层增删/排序/可见性/不透明度/变换/锁定/mask存在性 —
    // 与markDirty纪律解耦(漏调也能检出), 每帧哈希成本 ~层数×15ns。
    {
        uint64_t lsig = 1469598103934665603ull;
        auto mixf = [&lsig](float f) {
            uint32_t b; std::memcpy(&b, &f, 4); lsig ^= b; lsig *= 1099511628211ull;
        };
        for (auto& l : ctx.layers) {
            if (!l) continue;
            lsig ^= l->histId; lsig *= 1099511628211ull;
            lsig ^= (l->visible ? 1ull : 0ull) | (l->isMaskLayer ? 2ull : 0ull) |
                    (l->isCurveLayer ? 4ull : 0ull) | (l->locked ? 8ull : 0ull) |
                    (!l->eraseMask.empty() ? 16ull : 0ull) |
                    (l->isVectorLayer ? 32ull : 0ull) |   // (#2820) 矢量图标记
                    (pdfObjSkipRender(l.get()) ? 64ull : 0ull) |   // (#2951) 跳过态变化→场景重画
                    (groupOnDisplay(ctx, l.get()) ? 128ull : 0ull); // (#15235) 组显示态
            lsig *= 1099511628211ull;
            lsig ^= (uint64_t)l->blendMode; lsig *= 1099511628211ull;
            lsig ^= l->vectorSig; lsig *= 1099511628211ull;  // (#2820) 矢量内容变化→场景重画
            mixf(l->opacity); mixf(l->offsetX); mixf(l->offsetY);
            mixf(l->fccOffX); mixf(l->fccOffY);   // (#3046) offset变化→场景重画
            mixf(l->rotation); mixf(l->scaleX); mixf(l->scaleY);
        }
        float shadowPx = (imageShadowEnabled() && !aq::shadowOff())
                             ? (g_config.shadowBlur + g_config.shadowSpread) : 0.0f;
        if (!ctx.sceneValid ||
            ctx.sceneKeyScale != ctx.viewScale ||
            ctx.sceneKeyOffX != ctx.viewOffsetX || ctx.sceneKeyOffY != ctx.viewOffsetY ||
            ctx.sceneKeyRot != ctx.viewRotation ||
            ctx.sceneKeyCanvasRot != ctx.canvasRot ||
            ctx.sceneKeyFlipH != ctx.canvasFlipH || ctx.sceneKeyFlipV != ctx.canvasFlipV ||
            ctx.sceneKeyCanvasW != ctx.canvasW || ctx.sceneKeyCanvasH != ctx.canvasH ||
            ctx.sceneKeyFboW != fboW || ctx.sceneKeyFboH != fboH ||
            ctx.sceneKeyChecker != ctx.showCheckerBg ||
            ctx.sceneKeyShadow != shadowPx ||
            ctx.sceneKeyLayers != lsig) {
            ctx.markSceneDirtyFull();
            ctx.sceneKeyScale = ctx.viewScale;
            ctx.sceneKeyOffX = ctx.viewOffsetX; ctx.sceneKeyOffY = ctx.viewOffsetY;
            ctx.sceneKeyRot = ctx.viewRotation;
            ctx.sceneKeyCanvasRot = ctx.canvasRot;   // (#2957)
            ctx.sceneKeyFlipH = ctx.canvasFlipH; ctx.sceneKeyFlipV = ctx.canvasFlipV;
            ctx.sceneKeyCanvasW = ctx.canvasW; ctx.sceneKeyCanvasH = ctx.canvasH;
            ctx.sceneKeyFboW = fboW; ctx.sceneKeyFboH = fboH;
            ctx.sceneKeyChecker = ctx.showCheckerBg;
            ctx.sceneKeyShadow = shadowPx;
            ctx.sceneKeyLayers = lsig;
        }
    }

    // (#2678保留模式) 无脏区=场景静止: 零重画, renderer只把场景纹理blit上屏
    if (!ctx.sceneDirtyValid) return true;
    int dx0 = std::max(0, ctx.sceneDirtyX0), dy0 = std::max(0, ctx.sceneDirtyY0);
    int dx1 = std::min(fboW - 1, ctx.sceneDirtyX1), dy1 = std::min(fboH - 1, ctx.sceneDirtyY1);
    if (dx0 > dx1 || dy0 > dy1) {   // 脏区在屏外(画布移出视口): 丢弃
        ctx.sceneDirtyValid = false;
        return true;
    }
    int dscW = dx1 - dx0 + 1, dscH = dy1 - dy0 + 1;
    const bool fullRedraw = (dscW >= fboW && dscH >= fboH);

    // 1.5 pass A: 图层透明暂存(scissor=脏区; 全量时=整屏与旧clear等价)
    // mask erase只影响图层像素(使其变透明), 不影响棋盘格底色
    if (!render::g_backend->beginPaintTarget(ctx.layersRTHandle)) return false;
    if (!fullRedraw) {
        render::g_backend->setScissorRect(dx0, dy0, dscW, dscH);
        // scissored清零: erase blend + 不透明quad → dst *= (1-1) = 0
        // (ClearRenderTargetView不受scissor限制, 用quad清)
        editorScissorClear(mesh, fboW, fboH);
    } else {
        render::g_backend->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
    }

    // 2. 按序渲染每个可见图层(从底层到顶层)
    // 每个图层构建独立MVP: 基础viewer变换 + 图层自身offset/rotation/scale
    // buildImageMVP_FBO的offX/offY是屏幕空间偏移
    // 图层offset是画布像素坐标, 需乘以viewer scale转为屏幕空间
    for (size_t i = 0; i < ctx.layers.size(); i++) {
        auto& l = ctx.layers[i];
        if (!l || !l->visible || l->opacity <= 0.f) continue;
        // (#15184风主令) 组级显示过滤: 所属组(帧/页)被 groupHidden 隐藏 → 整组
        // 不渲染。旧独显=写子层 visible(破坏用户单层状态), 现组级集合与层visible
        // 正交: 渲染 = 层visible && 组显示; 多组同显=用户点亮其他组眼睛。
        if (!groupOnDisplay(ctx, l.get())) continue;
        // (#14960 规则5/#15073/#15099-1) 显示集=visible: 独显(setDisplayPageExclusive)已把
        // 其他页层置 visible=false, 故页归属过滤只需看 visible — 用户点亮其他页"可见"即
        // 参与上屏(多页同显)。原 `!layerOnDisplayPage → continue` 把点亮页整个丢掉,
        // 与资源循环(7989)/stratum同步(1740)/释放口径(1390)互相矛盾 = 眼睛点亮后
        // "展开了子图层但画面没有任何像素变化, 必须再点选中(切显示页)才渲染"(风主实测#15099-1)。
        // (#2951 同源架构) 未编辑 PDF 对象层跳过显示渲染: 完整整页背景已含
        // 原始内容(与看图同源), 剥离重建再叠加=重影/viewdiff(风主实测实锤)
        if (pdfObjSkipRender(l.get())) continue;

        // curve图层: 普通线框层不参与显示渲染(eraseMask只用于限制范围),
        // 矢量图线框层(#2820/#13999风主令)以纯GPU矢量内容RT参与合成
        uint32_t vecTex = 0;
        VectorDisplayRegion vecReg;
        bool vecRegionQuad = false;   // RT覆盖画布子区域 → quad取该区域
        if (l->isCurveLayer) {
            if (!l->isVectorLayer) continue;
            // (#15112 stratum) 未偏离基线且分层像素就绪且新鲜: PDFium 像素按画布 1:1
            // 上屏替代矢量 RT(与整页渲染同源); 笔迹进行中恒走 vectorTex 直通;
            // 不新鲜(在途/释放/偏离后回退)走数据渲染过渡
            if (!l->vectorStrokeLive && !layerStratumReplaced(*l) &&
                layerStratumFresh(*l) &&
                l->stratumTex && l->stratumTex != render::INVALID_TEX) {
                render::Mat4 stMvp;
                buildImageMVP_FBO(stMvp, (float)ctx.canvasW, (float)ctx.canvasH, edScale,
                                  edViewRot, (float)v.offsetX, (float)v.offsetY,
                                  (float)fboW, (float)fboH, 0.0f);
                edApplyFlip(stMvp);   // (#2957) 画布翻转镜像
                render::g_backend->renderMesh(mesh, (render::TexHandle)l->stratumTex,
                                              stMvp, l->opacity, 0, 0, 0, false);
                continue;
            }
            // (#2878) 进行中笔迹: 增量dab直画vectorTexHandle(画布1:1)直通显示
            // (像素模式同架构); 非进行中: 显示口径dispTex优先, 回退保存口径RT
            if (l->vectorStrokeLive)
                vecTex = l->vectorTexHandle;
            else {
                vecTex = l->vectorDispTexHandle;   // (#2847) 共用区域口径显示RT(上文已确保)
                if (!vecTex) vecTex = l->vectorTexHandle;
            }
            if (!vecTex) continue;
            VectorDisplayRegion reg;
            vecRegionQuad = vectorRegionFor(*l, reg) &&
                            vectorLayerCanvasAligned(*l, ctx.canvasW, ctx.canvasH) &&
                            vecTex == l->vectorDispTexHandle &&
                            l->vectorDispTexW == reg.W && l->vectorDispTexH == reg.H;
            if (vecRegionQuad) vecReg = reg;
            // (#2878十轮·风主令"所有模式共用渲染代码") 矢量内容上屏=唯一
            // 上屏函数drawVectorLayerQuad(看图/WARP/退出交接同一实现: quad
            // MVP数学+premul域插值采样); 显示比=vecEdScale浮点(与看图
            // showScale同式同值); 整层口径含层自身旋转/缩放
            editor::drawVectorLayerQuad(
                (render::TexHandle)vecTex, ctx.canvasW, ctx.canvasH,
                vecReg, vecRegionQuad, fboW, fboH, vecEdScale,
                edViewRot, (float)v.offsetX, (float)v.offsetY,
                (float)l->w, (float)l->h, l->effOffX(), l->effOffY(),   // (#3046) 有效偏移
                l->rotation, l->scaleX, l->scaleY,
                mesh, nullptr, nullptr, l->opacity,
                edFlipH, edFlipV);   // (#2957) 画布旋转+翻转
            continue;   // 矢量层无Ctrl变形浮动副本
        }

        // 构建图层专用MVP: 使用图层实际尺寸(l->w, l->h), 而非画布尺寸
        // 这样不同尺寸的图层(如粘贴的剪贴板图像)不会被拉伸到画布大小
        // 图层offset是画布像素坐标(左上角锚定, 与保存/预览/合成
        // 语义一致) — buildImageMVP_FBO把quad中心放屏幕中心+off, 需补
        // (图层左上角 - 画布左上角)的画布锚定修正, 否则offset=0的小图层
        // 显示在画布中央而预览/保存按左上角放置 → 位置不一致
        // (#2878十轮) 矢量层已在上文经drawVectorLayerQuad上屏并continue,
        // 此处仅像素图层(quad MVP=buildCanvasLayerShowMVP层变换数学)
        render::Mat4 mvp;
        buildEditorLayerShowMVP(mvp, l.get(), ctx.canvasW, ctx.canvasH, fboW, fboH,
                                edScale, edViewRot, v.offsetX, v.offsetY);
        edApplyFlip(mvp);   // (#2957) 画布翻转镜像

        // 蒙版图层: 不参与像素合成(#2734风主14:53语义纠正): 蒙版层只是编辑
        // 范围限制器, 绝不擦除/影响下方图层 → 自身可见表示由下方"蒙版棋盘格"
        // 循环统一绘制
        if (l->isMaskLayer) continue;
        // (#15112 stratum) 图像/文本层: 未偏离基线且分层像素就绪且新鲜 → PDFium
        // 像素按画布 1:1 上屏。图像层=唯一显示源(跳过摆放数据渲染, 修#15107错位);
        // 文本层=stratum底 + bake纹理叠加已编辑项(项级分层)。不新鲜帧走数据
        // 渲染过渡(stratum 收割后场景重画即切回同源像素): 文本=全量烘焙承载
        // (旧stratum含已编辑项原文, 继续画=双叠变粗, 不画=内容恒可见)。
        if (layerIsStratumTarget(*l) && !layerStratumReplaced(*l) &&
            layerStratumFresh(*l) &&
            l->stratumTex && l->stratumTex != render::INVALID_TEX) {
            render::Mat4 stMvp;
            buildImageMVP_FBO(stMvp, (float)ctx.canvasW, (float)ctx.canvasH, edScale,
                              edViewRot, (float)v.offsetX, (float)v.offsetY,
                              (float)fboW, (float)fboH, 0.0f);
            edApplyFlip(stMvp);   // (#2957) 画布翻转镜像
            render::g_backend->renderMesh(mesh, (render::TexHandle)l->stratumTex,
                                          stMvp, l->opacity, 0, 0, 0, false);
            if (!l->isTextLayer) continue;   // 图像层: stratum=唯一显示源
        } else if (l->isTextLayer) {
            // (#2983-R8诊断) 文本层走非stratum帧(只画bake=已编辑项): 状态翻转时记录
            // (供定位"全文本图层闪烁"类问题; 稳定重复态不刷屏)
            static std::unordered_map<uint32_t, uint64_t> s_lastNf;
            std::vector<int> keep;
            layerStratumKeep(*l, keep);
            const uint64_t st = stratumKeepSig(keep) ^ (l->stratumContentSig * 0x9E3779B97F4A7C15ULL) ^
                                (l->stratumHoledSig * 0xC2B2AE3D27D4EB4FULL) ^
                                ((uint64_t)l->stratumRgba.size() << 20) ^
                                ((uint64_t)l->stratumKeepLoaded.size() << 40) ^
                                ((uint64_t)(l->stratumTex ? 1 : 0) << 62);
            uint64_t& last = s_lastNf[l->histId];
            if (last != st) {
                last = st;
                dbgPrint("[editor] (#2983-R8) 非stratum帧: %s sig=%llx content=%llx holed=%llx "
                         "rgbaEmpty=%d loadedEmpty=%d tex=%d\n",
                         l->name.c_str(), (unsigned long long)stratumKeepSig(keep),
                         (unsigned long long)l->stratumContentSig,
                         (unsigned long long)l->stratumHoledSig,
                         (int)l->stratumRgba.empty(), (int)l->stratumKeepLoaded.empty(),
                         l->stratumTex ? 1 : 0);
            }
        }
        render::TexHandle showTex = (render::TexHandle)l->texHandle;
        if (!showTex || showTex == render::INVALID_TEX) continue;
        render::g_backend->renderMesh(mesh, showTex,
                                      mvp, l->opacity, 0, 0, 0, false);
        // (#2735任务4) Ctrl+线框变形浮动副本: 紧随目标图层上方实时显示
        // (编辑期间原图层纹理零写入, 松开Ctrl才单次合并落位)
        render::TexHandle warpFloat = editorWarpFloatTex(l.get());
        if (warpFloat != render::INVALID_TEX)
            render::g_backend->renderMesh(mesh, warpFloat,
                                           mvp, l->opacity, 0, 0, 0);
    }

    // (#2750-3) 蒙版图层画布表示: 直接显示蒙版层完整RGBA像素, 仅透明通道×0.3
    // (蒙版层=完整像素图层+标记, mesh PS=直通alpha×uAlpha预乘输出)
    // 绘制在全部图层合成之后: 范围指示若被上层图层遮挡即失去意义
    // (蒙版层不参与像素合成, 层序对显示无其他影响)
    for (size_t i = 0; i < ctx.layers.size(); i++) {
        auto& l = ctx.layers[i];
        if (!l || !l->isMaskLayer || !l->visible || l->opacity <= 0.f) continue;
        if (!layerOnDisplayPage(ctx, l.get())) continue;   // (#14960) 只显示当前页蒙版
        // (#2763) 调光调色/滤镜参数调节期间: 临时隐藏选中的蒙版层叠加显示
        if (ctx.adjustUIHideMask && ctx.isLayerSelected((int)i)) continue;
        if (l->pixels.empty()) continue;
        if (!l->texHandle || l->texDirty) { l->uploadTexture(); ctx.markSceneDirtyFull(); }
        if (!l->texHandle) continue;
        render::Mat4 maskMvp;
        buildEditorLayerShowMVP(maskMvp, l.get(), ctx.canvasW, ctx.canvasH, fboW, fboH,
                                edScale, edViewRot, v.offsetX, v.offsetY);
        edApplyFlip(maskMvp);   // (#2957) 画布翻转镜像
        render::g_backend->renderMesh(mesh, (render::TexHandle)l->texHandle,
                                      maskMvp, 0.3f * l->opacity, 0, 0, 0);
    }

    // 恢复渲染目标到backbuffer (pass A结束)
    if (!fullRedraw) render::g_backend->setScissorRect(0, 0, 0, 0);
    render::g_backend->endPaintTarget();

    // (#2678保留模式) pass B: 场景纹理(scissor=脏区): 清零+阴影环+棋盘+图层blit
    if (!render::g_backend->beginPaintTarget(ctx.compositeTexHandle)) return false;
    if (!fullRedraw) render::g_backend->setScissorRect(dx0, dy0, dscW, dscH);
    if (!fullRedraw) editorScissorClear(mesh, fboW, fboH);
    else render::g_backend->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
    {
        // ① 阴影环(画布外, 独立于棋盘格开关) — 与renderer.cpp旧路径同参数
        float shadowPx = ctx.sceneKeyShadow;
        float edScaleB = ctx.viewScale;
        float dispW2 = ctx.canvasW * edScaleB, dispH2 = ctx.canvasH * edScaleB;
        if (shadowPx > 0.0f) {
            static render::TexHandle s_edShadowClearTex = render::INVALID_TEX;
            if (s_edShadowClearTex == render::INVALID_TEX) {
                s_edShadowClearTex = render::g_backend->createStreamingTexture(1, 1);
                if (s_edShadowClearTex != render::INVALID_TEX) {
                    const uint8_t zero[4] = {0, 0, 0, 0};
                    render::g_backend->updateTextureData(s_edShadowClearTex, zero, 1, 1);
                }
            }
            if (s_edShadowClearTex != render::INVALID_TEX) {
                render::Mat4 shadowMvp;
                buildImageMVP_FBO(shadowMvp, (float)ctx.canvasW, (float)ctx.canvasH, edScaleB,
                                  edViewRot, v.offsetX, v.offsetY,
                                  (float)fboW, (float)fboH, shadowPx);
                edApplyFlip(shadowMvp);   // (#2957) 画布翻转镜像
                float padX = shadowPx / std::max(dispW2 + shadowPx * 2.0f, 1.0f);
                float padY = shadowPx / std::max(dispH2 + shadowPx * 2.0f, 1.0f);
                render::g_backend->setForceOpaque(false); // 内容区走纹理alpha=全透
                render::g_backend->renderMesh(mesh, s_edShadowClearTex,
                                              shadowMvp, 1.0f, padX, padY,
                                              g_config.shadowOpacity);
            }
        }
        // ② 棋盘格: quad严格=画布区域(与底图图层MVP参数完全一致)
        if (ctx.showCheckerBg) {
            render::Mat4 checkerMvp;
            buildImageMVP_FBO(checkerMvp, (float)ctx.canvasW, (float)ctx.canvasH, edScaleB,
                              edViewRot, v.offsetX, v.offsetY,
                              (float)fboW, (float)fboH, 0.0f);
            edApplyFlip(checkerMvp);   // (#2957) 画布翻转镜像
            float checkerScaleX = (float)ctx.canvasW / 8.0f;
            float checkerScaleY = (float)ctx.canvasH / 8.0f;
            render::g_backend->setForceOpaque(true);
            render::g_backend->setCheckerMode(true, checkerScaleX, checkerScaleY);
            // 棋盘格不需要真实纹理采样, 用任意有效纹理(layersRT即可)
            render::g_backend->renderMesh(mesh, (render::TexHandle)ctx.layersRTHandle,
                                          checkerMvp, 1.0f, 0, 0, 0);
            render::g_backend->setCheckerMode(false);
            render::g_backend->setForceOpaque(false);
        }
        // ③ 图层透明暂存alpha合成到场景(1:1 blit, 不再套viewer变换)
        {
            render::Mat4 blitMvp;
            buildImageMVP_FBO(blitMvp, (float)fboW, (float)fboH, 1.0f, 0.0f,
                              0.0f, 0.0f, (float)fboW, (float)fboH, 0.0f);
            render::g_backend->setBlendMode(0); // 正常alpha blend
            render::g_backend->setNearestFilter(true); // 1:1 blit, 像素点对点
            render::g_backend->renderMesh(mesh, (render::TexHandle)ctx.layersRTHandle,
                                          blitMvp, 1.0f, 0, 0, 0);
            render::g_backend->setNearestFilter(false);
        }
    }
    if (!fullRedraw) render::g_backend->setScissorRect(0, 0, 0, 0);
    render::g_backend->endPaintTarget();

    ctx.sceneDirtyValid = false;
    ctx.sceneValid = true;
    return true;
}

// ============================================================================
// 调光调色/滤镜 持久化到 .fcc.json
// ============================================================================
using json = nlohmann::json;

static std::string getDir(const std::string& path) {
    size_t pos = path.find_last_of("\\/");
    return (pos != std::string::npos) ? path.substr(0, pos) : "";
}
static std::string getFilename(const std::string& path) {
    size_t pos = path.find_last_of("\\/");
    return (pos != std::string::npos) ? path.substr(pos + 1) : path;
}
// 新格式拆分路径: {dir}/.fcc_cache/{filename}.fcc.json
static std::string getFccCacheJsonPath(const std::string& imagePath) {
    std::string dir = getDir(imagePath);
    std::string fname = getFilename(imagePath);
    std::string cacheDir = dir.empty() ? ".fcc_cache" : (dir + "/.fcc_cache");
    return cacheDir + "/" + fname + ".fcc.json";
}

static std::string getFccCacheDir(const std::string& imagePath) {
    std::string dir = getDir(imagePath);
    return dir.empty() ? ".fcc_cache" : (dir + "/.fcc_cache");
}

// Windows UTF-8 路径辅助: 打开 ifstream
static std::ifstream openUtf8Ifstream_ed(const std::string& path) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return std::ifstream();
    std::wstring wpath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    return std::ifstream(wpath);
#else
    return std::ifstream(path);
#endif
}

// Windows UTF-8 路径辅助: 打开 ofstream (先清除隐藏属性)
static std::ofstream openUtf8Ofstream_ed(const std::string& path) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return std::ofstream();
    std::wstring wpath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    SetFileAttributesW(wpath.c_str(), FILE_ATTRIBUTE_NORMAL);
    return std::ofstream(wpath);
#else
    return std::ofstream(path);
#endif
}

// 设置文件隐藏属性 (Windows)
static void setFileHidden_ed(const std::string& path) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen > 1) {
        std::wstring wpath(wlen - 1, 0);
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
        SetFileAttributesW(wpath.c_str(), FILE_ATTRIBUTE_HIDDEN);
    }
#else
    // no-op on non-Windows
#endif
}

// 序列化adjustData到JSON对象
static json adjustDataToJson(const EditorAdjustData& a) {
    json j;
    j["hdr_exposure"] = a.hdr_exposure;
    j["hdr_highlight"] = a.hdr_highlight;
    j["hdr_shadow"] = a.hdr_shadow;
    j["bc_brightness"] = a.bc_brightness;
    j["bc_contrast"] = a.bc_contrast;
    j["hsl_hue"] = a.hsl_hue;
    j["hsl_saturation"] = a.hsl_saturation;
    j["hsl_lightness"] = a.hsl_lightness;
    j["levels_black"] = a.levels_black;
    j["levels_white"] = a.levels_white;
    j["levels_gamma"] = a.levels_gamma;
    j["cb_temp"] = a.cb_temp;
    j["cb_tint"] = a.cb_tint;
    j["blur_radius"] = a.blur_radius;
    j["sharpen_amount"] = a.sharpen_amount;
    j["noise_amount"] = a.noise_amount;
    j["vignette_amount"] = a.vignette_amount;
    j["vignette_size"] = a.vignette_size;
    j["film_amount"] = a.film_amount;
    j["vintage_amount"] = a.vintage_amount;
    if (a.scratch_seed > 0.0f) j["scratch_seed"] = a.scratch_seed;
    // 美颜
    j["beauty_smooth"] = a.beauty_smooth;
    j["beauty_whiten"] = a.beauty_whiten;
    j["beauty_redden"] = a.beauty_redden;
    j["beauty_sharpen"] = a.beauty_sharpen;
    j["beauty_eye_brighten"] = a.beauty_eye_brighten;
    return j;
}

// 从JSON对象解析adjustData
static EditorAdjustData adjustDataFromJson(const json& j) {
    EditorAdjustData a;
    if (!j.is_object()) return a;
    auto getF = [&](const char* key, float def) -> float {
        return j.contains(key) ? j[key].get<float>() : def;
    };
    auto getI = [&](const char* key, int def) -> int {
        return j.contains(key) ? j[key].get<int>() : def;
    };
    a.hdr_exposure = getF("hdr_exposure", 0);
    a.hdr_highlight = getF("hdr_highlight", 0);
    a.hdr_shadow = getF("hdr_shadow", 0);
    a.bc_brightness = getF("bc_brightness", 0);
    a.bc_contrast = getF("bc_contrast", 0);
    a.hsl_hue = getF("hsl_hue", 0);
    a.hsl_saturation = getF("hsl_saturation", 0);
    a.hsl_lightness = getF("hsl_lightness", 0);
    a.levels_black = (float)getI("levels_black", 0);
    a.levels_white = (float)getI("levels_white", 255);
    a.levels_gamma = getF("levels_gamma", 1.0f);
    a.cb_temp = getF("cb_temp", 0);
    a.cb_tint = getF("cb_tint", 0);
    a.blur_radius = getF("blur_radius", 0);
    a.sharpen_amount = getF("sharpen_amount", 0);
    a.noise_amount = getF("noise_amount", 0);
    a.vignette_amount = getF("vignette_amount", 0);
    a.vignette_size = getF("vignette_size", 1);
    a.film_amount = getF("film_amount", 0);
    a.vintage_amount = getF("vintage_amount", 0);
    a.scratch_seed = getF("scratch_seed", 0);
    // 美颜
    a.beauty_smooth = getF("beauty_smooth", 0);
    a.beauty_whiten = getF("beauty_whiten", 0);
    a.beauty_redden = getF("beauty_redden", 0);
    a.beauty_sharpen = getF("beauty_sharpen", 0);
    a.beauty_eye_brighten = getF("beauty_eye_brighten", 0);
    a.hasData = !a.isDefault();
    return a;
}

// 保存指定图片的adjustData到{目录}/.fcc_cache/{文件名}.fcc.json
// (保留同文件内curves/physics等其他字段; 默认值时删除adjust字段)
// 成功写盘(含删除)时递增磁盘代数 → renderer强制重载(清除本图参数等即时生效)
static std::atomic<uint64_t> s_adjustDiskGen{0};
uint64_t adjustDiskGeneration() {
    return s_adjustDiskGen.load(std::memory_order_relaxed);
}
bool saveAdjustDataForPath(const std::string& imagePath, const EditorAdjustData& d) {
    if (imagePath.empty()) return false;

    // (#3036) .fcc工程: adjust节读改写容器内部".fcc.json"条目(不落.fcc_cache sidecar)
    if (fcp::isFccPath(imagePath)) {
        json imgObj;
        {
            std::string base = fcp::readEffectiveFccJson(imagePath);
            if (!base.empty()) {
                try { imgObj = json::parse(base); } catch (...) { imgObj = json::object(); }
            }
        }
        if (!imgObj.is_object()) imgObj = json::object();
        compat::migrateImageMeta(imgObj);   // P7读端升级(与容器读口径一致)

        if (d.isDefault()) {
            if (imgObj.contains("adjust"))
                imgObj.erase("adjust");
        } else {
            imgObj["adjust"] = adjustDataToJson(d);
        }
        // 全空对象(所有字段都删除) → 删除容器元数据条目; 否则整体写回
        bool ok = fcp::writeFcpMetadata(imagePath, imgObj.empty() ? std::string() : imgObj.dump(2));
        if (ok) {
            overlayInvalidateSidecarCache(imagePath);   // curve侧容器元数据缓存失效
            s_adjustDiskGen.fetch_add(1, std::memory_order_relaxed);
            capture::requestThumbnailUpdate(imagePath);
            dbgPrint("[editor] saveAdjustData: fcc container %s%s\n", imagePath.c_str(),
                     imgObj.empty() ? " (cleared)" : "");
        } else {
            dbgPrint("[editor] saveAdjustData: FAILED fcc container %s\n", imagePath.c_str());
        }
        return ok;
    }

    std::string cachePath = getFccCacheJsonPath(imagePath);
    std::string cacheDir = getFccCacheDir(imagePath);

    // 确保 .fcc_cache 目录存在(隐藏)
    fccEnsureHiddenDir(fs::u8path(cacheDir));

    // 读取现有拆分文件 (可能含其他字段如 curves/physics)
    json imgObj;
    {
        std::ifstream jf = openUtf8Ifstream_ed(cachePath);
        if (jf) {
            try { jf >> imgObj; } catch (...) { imgObj = json::object(); }
        }
    }
    if (!imgObj.is_object()) imgObj = json::object();
    // P7: 读端升级+写回落章——编辑器触碰过的 v0 旧档也补 meta_version
    // (与 curve.cpp sidecar 读口径一致; 失败原样保留不影响本函数合并写回)
    compat::migrateImageMeta(imgObj);

    if (d.isDefault()) {
        // 参数为默认值: 删除adjust字段
        if (imgObj.contains("adjust"))
            imgObj.erase("adjust");
    } else {
        imgObj["adjust"] = adjustDataToJson(d);
    }

    // 如果 imgObj 为空对象（所有字段都被删除），删除整个文件
    if (imgObj.empty()) {
        std::error_code rmEc;
        fs::remove(fs::u8path(cachePath), rmEc);
        overlayInvalidateSidecarCache(cachePath);   // (#2345) curve侧解析缓存失效
        dbgPrint("[editor] saveAdjustData: removed empty %s\n", cachePath.c_str());
        s_adjustDiskGen.fetch_add(1, std::memory_order_relaxed);
        // (#13677) 特效参数清零(还原)也是画面变化 → 缩略图按当前画面更新(GPU 合成帧)
        capture::requestThumbnailUpdate(imagePath);
        return true;
    }

    // 写文件
    std::ofstream f = openUtf8Ofstream_ed(cachePath);
    if (!f) {
        dbgPrint("[editor] saveAdjustData: FAILED to open %s\n", cachePath.c_str());
        return false;
    }
    f << imgObj.dump(2);
    f.close();
    setFileHidden_ed(cachePath);
    overlayInvalidateSidecarCache(cachePath);   // (#2345) curve侧解析缓存失效
    dbgPrint("[editor] saveAdjustData: %s\n", cachePath.c_str());
    s_adjustDiskGen.fetch_add(1, std::memory_order_relaxed);
    // (#13677) 调光调色/滤镜/美颜参数持久化（源文件未改写，mtime 不变）→ 按当前渲染帧
    // 采集缩略图（GPU 里还有粒子/线框等特效）；不在看图侧时回退删缓存+预览线程重建
    capture::requestThumbnailUpdate(imagePath);
    return true;
}

// ── 看图模式实时滤镜槽 (图片参数面板↔renderer) ──
// 面板拖动滑条时UI线程写槽, renderer每帧getLiveAdjust取新鲜数据(60fps实时
// 反馈, 拖动期间零磁盘I/O); 落盘由面板侧防抖, 清槽后renderer回退磁盘缓存。
// 路径归一化: 面板传g_overlay.currentImage('/'分隔符), renderer传entry.path
// ('\'分隔符), 裸字符串比较会miss → 统一'/' (与OverlayState::setCurrentImage
// 同款归一化, 保证两侧key一致)。
static std::string liveAdjKey(const std::string& imagePath) {
    std::string k = imagePath;
    for (char& c : k)
        if (c == '\\') c = '/';
    return k;
}

static std::mutex s_liveAdjMu;
static std::string s_liveAdjPath;          // 已归一化
static EditorAdjustData s_liveAdjData;
static bool s_liveAdjValid = false;

void setLiveAdjust(const std::string& imagePath, const EditorAdjustData& d) {
    std::lock_guard<std::mutex> lk(s_liveAdjMu);
    s_liveAdjPath = liveAdjKey(imagePath);
    s_liveAdjData = d;
    s_liveAdjValid = true;
}

void clearLiveAdjust() {
    std::lock_guard<std::mutex> lk(s_liveAdjMu);
    s_liveAdjValid = false;
    s_liveAdjPath.clear();
}

bool getLiveAdjust(const std::string& imagePath, EditorAdjustData& out) {
    std::lock_guard<std::mutex> lk(s_liveAdjMu);
    if (!s_liveAdjValid || s_liveAdjPath != liveAdjKey(imagePath))
        return false;
    out = s_liveAdjData;
    return true;
}

// 辅助: 从拆分文件读取单张图片的 adjust 字段
static json loadImageAdjustJson(const std::string& imagePath) {
    // (#3036) .fcc工程: 从容器内部".fcc.json"元数据条目读adjust(遗留sidecar
    // 更新时胜出; 轻量读ZIP条目, loadFcp全量解码28层AVIF秒级不可承受)
    if (fcp::isFccPath(imagePath)) {
        std::string meta = fcp::readEffectiveFccJson(imagePath);
        if (!meta.empty()) {
            try {
                json j = json::parse(meta);
                if (j.is_object() && j.contains("adjust"))
                    return j["adjust"];
            } catch (const json::exception& e) {
                LOGW("[editor] loadImageAdjustJson 容器元数据JSON损坏(%s): %s\n",
                     imagePath.c_str(), e.what());
            } catch (const std::exception& e) {
                LOGW("[editor] loadImageAdjustJson 异常(%s): %s\n",
                     imagePath.c_str(), e.what());
            } catch (...) {
                LOGW("[editor] loadImageAdjustJson 未知异常(%s, adjust取默认)\n",
                     imagePath.c_str());
            }
        }
        return json::object();
    }
    std::string cachePath = getFccCacheJsonPath(imagePath);
    std::ifstream jf = openUtf8Ifstream_ed(cachePath);
    if (!jf)
        return json::object();
    try {
        json j;
        jf >> j;
        if (j.is_object() && j.contains("adjust"))
            return j["adjust"];
    } catch (const json::exception& e) {
        LOGW("[editor] loadImageAdjustJson sidecarJSON损坏(%s): %s\n",
             imagePath.c_str(), e.what());
    } catch (const std::exception& e) {
        LOGW("[editor] loadImageAdjustJson sidecar异常(%s): %s\n",
             imagePath.c_str(), e.what());
    } catch (...) {
        LOGW("[editor] loadImageAdjustJson sidecar未知异常(%s, adjust取默认)\n",
             imagePath.c_str());
    }
    return json::object();
}

void editorLoadAdjustDataForPath(const std::string& imagePath, EditorAdjustData& out) {
    out = EditorAdjustData{}; // 默认值
    if (imagePath.empty()) return;

    json adjust = loadImageAdjustJson(imagePath);
    if (!adjust.empty()) {
        out = adjustDataFromJson(adjust);
    }
}

// 看图模式: 应用调整数据到像素 (已废弃, 保留供兼容)
// 划痕hash (与GPU iqhash一致): frac(sin(dot(p,A))+0.5*sin(dot(p.yx,B)))*C
static float scrHash(float x, float y) {
    float px = std::fmod(x, 1024.f), py = std::fmod(y, 1024.f);
    float v = std::sin(px * 127.1f + py * 311.7f) + 0.5f * std::sin(py * 269.5f + px * 183.3f);
    float fv = v * 43758.5453f;
    return fv - std::floor(fv);
}
// 从拆分文件读取adjustData, 应用到给定的RGBA像素缓冲区
void editorApplyAdjustToPixels(const std::string& imagePath, std::vector<uint8_t>& pixels, int w, int h) {
    if (imagePath.empty() || w <= 0 || h <= 0) return;

    json adjust = loadImageAdjustJson(imagePath);
    if (adjust.empty()) return;

    EditorAdjustData a = adjustDataFromJson(adjust);
    if (a.isDefault()) return;

    // 创建临时Layer, 应用所有调整
    Layer tmp("tmp", w, h);
    std::memcpy(tmp.pixels.data(), pixels.data(), pixels.size());
    Selection* sp = nullptr;

    if (a.hdr_exposure != 0 || a.hdr_highlight != 0 || a.hdr_shadow != 0)
        adjustHDR(&tmp, a.hdr_exposure, a.hdr_highlight, a.hdr_shadow, sp);
    if (a.bc_brightness != 0 || a.bc_contrast != 0)
        adjustBrightnessContrast(&tmp, a.bc_brightness, a.bc_contrast, sp);
    if (a.hsl_hue != 0 || a.hsl_saturation != 0 || a.hsl_lightness != 0)
        adjustHSL(&tmp, a.hsl_hue, a.hsl_saturation, a.hsl_lightness, sp);
    if (a.levels_black != 0 || a.levels_white != 255 || a.levels_gamma != 1.0f)
        adjustLevels(&tmp, (int)a.levels_black, (int)a.levels_white, a.levels_gamma, sp);
    if (a.cb_temp != 0 || a.cb_tint != 0)
        adjustColorBalance(&tmp, a.cb_temp, a.cb_tint, sp);
    if (a.blur_radius > 0.5f)
        gaussianBlur(&tmp, a.blur_radius, sp);
    if (a.sharpen_amount > 0.001f)
        sharpen(&tmp, a.sharpen_amount, sp);
    if (a.film_amount > 0.001f) {
        filmEffect(&tmp, a.film_amount, sp);   // 不带噪点/暗角/降饱和 — 由对应滑杆实现
    }
    if (a.vintage_amount > 0.001f) {
        vintageEffect(&tmp, a.vintage_amount, sp);
        // 复古随机损伤 (与GPU 6.7一致): 白色细小划痕 + 小霉斑 — 每图种子驱动
        {
            if (a.scratch_seed <= 0.0f) a.scratch_seed = (float)(rand() % 100000 + 1);
            float seed = a.scratch_seed;
            auto sstepf = [](float v) { v = std::clamp(v, 0.f, 1.f); return v * v * (3.f - 2.f * v); };
            // 白色细小划痕 (与GPU 6.7一致): 最多84条∝amt(按强度递减);
            // 短划(长3%~18%H∝amt按强度递减, 任意方向, 半宽0.5px)
            int nScr = (int)std::floor(std::clamp(a.vintage_amount, 0.f, 1.f) * 84.f + 0.001f);
            for (int i = 0; i < nScr; i++) {
                float fi = (float)i;
                float hx = scrHash(seed + fi * 17.31f, 3.7f);
                float hy = scrHash(seed + fi * 29.7f, 8.1f);
                float hl = scrHash(seed + fi * 41.9f, 5.3f);
                float ha = scrHash(seed + fi * 57.1f, 9.7f);
                float hb = scrHash(seed + fi * 73.3f, 2.9f);
                float ax = hx * w, ay = hy * h;
                float ang = ha * 6.2832f;
                float slen = (0.03f + 0.15f * hl) * h *
                            std::clamp(a.vintage_amount, 0.f, 1.f); // 长度∝amt(按强度递减)
                float bx = ax + std::cos(ang) * slen;
                float by = ay + std::sin(ang) * slen;
                float bax = bx - ax, bay = by - ay;
                float baba = std::max(bax * bax + bay * bay, 1e-3f);
                float bright = (0.06f + 0.16f * hb) * a.vintage_amount * 255.f;
                int x0 = std::max(0, (int)std::floor(std::min(ax, bx)) - 2);
                int x1 = std::min(w - 1, (int)std::ceil(std::max(ax, bx)) + 2);
                int y0 = std::max(0, (int)std::floor(std::min(ay, by)) - 2);
                int y1 = std::min(h - 1, (int)std::ceil(std::max(ay, by)) + 2);
                for (int y = y0; y <= y1; y++) {
                    uint8_t* row = tmp.pixels.data() + (size_t)y * w * 4;
                    for (int x = x0; x <= x1; x++) {
                        float pax = (float)x - ax, pay = (float)y - ay;
                        float t = std::clamp((pax * bax + pay * bay) / baba, 0.f, 1.f);
                        float dx = pax - bax * t, dy = pay - bay * t;
                        float d = std::sqrt(dx * dx + dy * dy);
                        if (d >= 0.5f) continue;
                        float addv = bright * (1.f - d / 0.5f);
                        row[x*4+0] = (uint8_t)std::clamp(row[x*4+0] + addv, 0.f, 255.f);
                        row[x*4+1] = (uint8_t)std::clamp(row[x*4+1] + addv, 0.f, 255.f);
                        row[x*4+2] = (uint8_t)std::clamp(row[x*4+2] + addv, 0.f, 255.f);
                    }
                }
            }
            int nSpot = (int)std::floor(std::clamp(a.vintage_amount, 0.f, 1.f) * 5.f + 0.001f);
            for (int j = 0; j < nSpot; j++) {
                float fj = (float)j;
                float cx = scrHash(seed * 1.13f + fj * 23.7f, 41.3f) * w;
                float cy = scrHash(seed * 1.13f + fj * 37.9f, 47.1f) * h;
                float cr = scrHash(seed * 1.13f + fj * 51.1f, 13.9f);
                float ct = scrHash(seed * 1.13f + fj * 67.3f, 19.3f);
                float rad = 1.5f + 4.5f * cr;
                int x0 = std::max(0, (int)(cx - rad * 1.3f) - 1);
                int x1 = std::min(w - 1, (int)(cx + rad * 1.3f) + 1);
                int y0 = std::max(0, (int)(cy - rad * 1.3f) - 1);
                int y1 = std::min(h - 1, (int)(cy + rad * 1.3f) + 1);
                for (int y = y0; y <= y1; y++) {
                    uint8_t* row = tmp.pixels.data() + (size_t)y * w * 4;
                    for (int x = x0; x <= x1; x++) {
                        float ir = 0.8f + 0.5f * scrHash((float)x * 0.9f + seed, (float)y * 0.9f);
                        float d = std::sqrt((float)(x - cx) * (x - cx) + (float)(y - cy) * (y - cy)) / (rad * ir);
                        float spot = sstepf((d - 1.0f) / -0.45f);
                        if (spot <= 0.001f) continue;
                        float lum = (0.299f * row[x*4] + 0.587f * row[x*4+1] + 0.114f * row[x*4+2]) / 255.f;
                        float mr, mg, mb;
                        if (ct < 0.5f) { mr = 0.32f * (0.4f + 0.8f * lum); mg = 0.27f * (0.4f + 0.8f * lum); mb = 0.19f * (0.4f + 0.8f * lum); }
                        else           { mr = 0.90f * (0.6f + 0.5f * lum); mg = 0.87f * (0.6f + 0.5f * lum); mb = 0.80f * (0.6f + 0.5f * lum); }
                        float kk = spot * 0.6f * a.vintage_amount;
                        row[x*4+0] = (uint8_t)std::clamp(row[x*4+0] + (mr * 255.f - row[x*4+0]) * kk, 0.f, 255.f);
                        row[x*4+1] = (uint8_t)std::clamp(row[x*4+1] + (mg * 255.f - row[x*4+1]) * kk, 0.f, 255.f);
                        row[x*4+2] = (uint8_t)std::clamp(row[x*4+2] + (mb * 255.f - row[x*4+2]) * kk, 0.f, 255.f);
                    }
                }
            }
        }
    }
    if (a.noise_amount > 0.001f)
        addNoise(&tmp, a.noise_amount, sp);
    if (a.vignette_amount > 0.001f)
        vignette(&tmp, a.vignette_amount, a.vignette_size, sp);

    std::memcpy(pixels.data(), tmp.pixels.data(), pixels.size());
    dbgPrint("[editor] applyAdjustToPixels: applied to %dx%d\n", w, h);
}

// ============================================================================
// 预设画笔持久化 (全局, 存在exe目录的fcc.json中)
// ============================================================================

void editorSaveBrushPresets(const std::vector<BrushPreset>& presets) {
    std::string jsonPath = ::settingsJsonPath();
    if (jsonPath.empty()) return;

    // 读取现有json
    json root;
    std::ifstream jf(jsonPath);
    if (jf) { try { jf >> root; } catch (...) { root = json::object(); } }
    if (!root.is_object()) root = json::object();

    json arr = json::array();
    for (const auto& p : presets) {
        json j;
        j["sz"] = p.sz;
        j["hd"] = p.hd;
        j["op"] = p.op;
        j["sh"] = p.sh;
        arr.push_back(j);
    }
    root["brush_presets"] = arr;

    std::ofstream f(jsonPath);
    if (f) f << root.dump(2);
    dbgPrint("[editor] saveBrushPresets: %zu presets to %s\n", presets.size(), jsonPath.c_str());
}

void editorLoadBrushPresets(std::vector<BrushPreset>& presets) {
    std::string jsonPath = ::settingsJsonPath();
    if (jsonPath.empty()) return;

    std::ifstream jf(jsonPath);
    if (!jf) return;
    json root;
    try { jf >> root; } catch (...) { return; }
    if (!root.is_object() || !root.contains("brush_presets")) return;
    auto& arr = root["brush_presets"];
    if (!arr.is_array()) return;

    presets.clear();
    for (const auto& j : arr) {
        BrushPreset p;
        p.sz = j.contains("sz") ? j["sz"].get<float>() : 5.f;
        p.hd = j.contains("hd") ? j["hd"].get<float>() : 0.9f;
        p.op = j.contains("op") ? j["op"].get<float>() : 1.f;
        int oldSh = j.contains("sh") ? j["sh"].get<int>() : 0;
        // 旧版8种形状(0圆 1方 2斜条 3粉笔 4喷枪 5星形 6纹理 7扁平)
        // → 新版4种形状(0圆 1斜条 2喷枪 3扁平) 兼容映射
        static const int kShapeMap[8]={0,0,1,0,2,0,0,3}; // 被删除的形状映射到圆形
        int sh=oldSh;
        if(oldSh>=0&&oldSh<8)sh=kShapeMap[oldSh];
        else if(oldSh<0||oldSh>3)sh=0;
        p.sh=sh;
        presets.push_back(p);
    }
    dbgPrint("[editor] loadBrushPresets: %zu presets from %s\n", presets.size(), jsonPath.c_str());
}

// ============================================================================
// 工具参数持久化 (前景/背景色 + 画笔/橡皮/渐变, 全局 fcc.json "editor_tools")
// (#14297/#14298风主令) — 写入走 settingsSetExtraJson(内存合并+置脏, 单一写者),
// 避免自行写整份 fcc.json 被 settingsSaveNow 全量写回覆盖; 读取按磁盘文件。
// ============================================================================

void editorSaveToolPrefs(const EditorToolPrefs& p) {
    json j;
    j["fg"] = json::array({p.fg[0], p.fg[1], p.fg[2], p.fg[3]});
    j["bg"] = json::array({p.bg[0], p.bg[1], p.bg[2], p.bg[3]});
    j["brush_size"] = p.brushSize;
    j["brush_hardness"] = p.brushHardness;
    j["brush_opacity"] = p.brushOpacity;
    j["brush_shape"] = p.brushShape;
    j["brush_smooth"] = p.brushSmooth;
    j["brush_vector"] = p.brushVector;
    j["cross_cursor"] = p.crossCursor;      // (#2963) 全局十字光标
    j["pixel_zoom"] = p.pixelZoom;          // (#2963) 全局像素放大
    j["eraser_size"] = p.eraserSize;
    j["eraser_hardness"] = p.eraserHardness;
    j["eraser_opacity"] = p.eraserOpacity;
    j["eraser_shape"] = p.eraserShape;
    j["gradient_type"] = p.gradientType;
    settingsSetExtraJson("editor_tools", j.dump());
}

bool editorLoadToolPrefs(EditorToolPrefs& p) {
    std::string jsonPath = ::settingsJsonPath();
    if (jsonPath.empty()) return false;

    std::ifstream jf(jsonPath);
    if (!jf) return false;
    json root;
    try { jf >> root; } catch (...) { return false; }
    if (!root.is_object() || !root.contains("editor_tools")) return false;
    const json& j = root["editor_tools"];
    if (!j.is_object()) return false;

    auto rgba = [&](const char* key, uint8_t out[4]) {
        if (j.contains(key) && j[key].is_array() && j[key].size() == 4)
            for (int i = 0; i < 4; i++)
                out[i] = (uint8_t)std::clamp(j[key][i].get<int>(), 0, 255);
    };
    rgba("fg", p.fg);
    rgba("bg", p.bg);
    auto getF = [&](const char* key, float def) {
        return j.contains(key) && j[key].is_number() ? j[key].get<float>() : def;
    };
    auto getI = [&](const char* key, int def) {
        return j.contains(key) && j[key].is_number() ? j[key].get<int>() : def;
    };
    auto getB = [&](const char* key, bool def) {
        return j.contains(key) && j[key].is_boolean() ? j[key].get<bool>() : def;
    };
    p.brushSize = getF("brush_size", p.brushSize);
    p.brushHardness = getF("brush_hardness", p.brushHardness);
    p.brushOpacity = getF("brush_opacity", p.brushOpacity);
    p.brushShape = getI("brush_shape", p.brushShape);
    p.brushSmooth = getB("brush_smooth", p.brushSmooth);
    p.brushVector = getB("brush_vector", p.brushVector);
    // (#2963) 全局光标选项; 兼容已写盘的旧键 brush_cross_cursor(同事务旧版)
    p.crossCursor = getB("cross_cursor", getB("brush_cross_cursor", p.crossCursor));
    p.pixelZoom = getB("pixel_zoom", p.pixelZoom);
    p.eraserSize = getF("eraser_size", p.eraserSize);
    p.eraserHardness = getF("eraser_hardness", p.eraserHardness);
    p.eraserOpacity = getF("eraser_opacity", p.eraserOpacity);
    p.eraserShape = getI("eraser_shape", p.eraserShape);
    p.gradientType = getI("gradient_type", p.gradientType);
    return true;
}

} // namespace editor
