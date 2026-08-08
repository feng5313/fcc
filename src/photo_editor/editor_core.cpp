// ============================================================================
// fcc Photo Editor — Core Implementation
// ============================================================================
#include "editor_core.h"
#include "editor_history.h"

#include "../render_backend.h"
#include "../log.h"
#include "../viewer.h"
#include "../config.h"
#include "../image_decoder.h"
#include "stb_image_write.h"

#ifdef _WIN32
#include <windows.h>
#include <commdlg.h>
#endif

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>

namespace fs = std::filesystem;

namespace editor {

// ============================================================================
// 全局实例
// ============================================================================
static EditorContext g_editorCtx;
static std::unique_ptr<HistoryManager> g_history;

EditorContext& editorCtx() { return g_editorCtx; }

// ============================================================================
// Selection
// ============================================================================
void Selection::reset(int canvasW, int canvasH) {
    w = canvasW;
    h = canvasH;
    mask.assign((size_t)w * h, 0);
    isEmpty = true;
}

void Selection::clear() {
    std::fill(mask.begin(), mask.end(), 0);
    isEmpty = true;
}

void Selection::selectAll(int canvasW, int canvasH) {
    if ((int)mask.size() != (size_t)canvasW * canvasH || w != canvasW || h != canvasH) {
        reset(canvasW, canvasH);
    }
    std::fill(mask.begin(), mask.end(), 255);
    isEmpty = false;
}

float Selection::strengthAt(int x, int y) const {
    if (x < 0 || x >= w || y < 0 || y >= h) return 0.0f;
    return mask[(size_t)y * w + x] / 255.0f;
}

// ============================================================================
// Layer
// ============================================================================
Layer::Layer(const std::string& n, int width, int height)
    : name(n), w(width), h(height) {
    resize(width, height);
}

Layer::~Layer() {
    releaseTexture();
}

void Layer::resize(int width, int height) {
    w = width;
    h = height;
    pixels.resize((size_t)w * h * 4, 0);
    texDirty = true;
}

void Layer::loadFromRGBA(const uint8_t* rgba, int width, int height) {
    w = width;
    h = height;
    pixels.resize((size_t)w * h * 4);
    if (rgba) {
        std::memcpy(pixels.data(), rgba, (size_t)w * h * 4);
    } else {
        std::fill(pixels.begin(), pixels.end(), 0);
    }
    texDirty = true;
}

uint8_t* Layer::rowPtr(int y) {
    if (y < 0 || y >= h) return nullptr;
    return pixels.data() + (size_t)y * w * 4;
}

const uint8_t* Layer::rowPtr(int y) const {
    if (y < 0 || y >= h) return nullptr;
    return pixels.data() + (size_t)y * w * 4;
}

void Layer::uploadTexture() {
    if (!render::g_backend) return;
    if (texHandle) {
        render::g_backend->updateTextureData(texHandle, pixels.data(), w, h);
    } else {
        // 使用 streaming texture 以支持高频更新 (画笔拖动时每帧更新)
        texHandle = render::g_backend->createStreamingTexture(w, h);
        if (texHandle) {
            render::g_backend->updateTextureData(texHandle, pixels.data(), w, h);
        }
    }
    texDirty = false;
}

void Layer::releaseTexture() {
    if (texHandle && render::g_backend) {
        render::g_backend->destroyTexture(texHandle);
        texHandle = 0;
    }
    texDirty = true;
}

std::unique_ptr<Layer> Layer::clone() const {
    auto copy = std::make_unique<Layer>(name, w, h);
    std::memcpy(copy->pixels.data(), pixels.data(), pixels.size());
    copy->visible = visible;
    copy->opacity = opacity;
    copy->blendMode = blendMode;
    copy->offsetX = offsetX;
    copy->offsetY = offsetY;
    copy->texDirty = true;
    return copy;
}

// ============================================================================
// 图像合成
// ============================================================================

// 单像素混合 — 支持完整混合模式
static inline void blendPixel(uint8_t* dst, const uint8_t* src, int blendMode, float layerOpacity) {
    float sa = (src[3] / 255.0f) * layerOpacity;
    if (sa <= 0.0f) return;
    float da = dst[3] / 255.0f;
    float outA = sa + da * (1.0f - sa);
    if (outA < 1e-6f) { dst[0]=dst[1]=dst[2]=dst[3]=0; return; }
    float invOutA = 1.0f / outA;

    for (int c = 0; c < 3; c++) {
        float s = src[c] / 255.0f;
        float d = dst[c] / 255.0f;
        float blended;
        switch (blendMode) {
            case BlendNormal:      blended = s; break;
            case BlendMultiply:    blended = s * d; break;
            case BlendScreen:      blended = s + d - s * d; break;
            case BlendOverlay:     blended = d < 0.5f ? 2*s*d : 1 - 2*(1-s)*(1-d); break;
            case BlendDarken:      blended = std::min(s, d); break;
            case BlendLighten:     blended = std::max(s, d); break;
            case BlendColorDodge:  blended = d <= 0 ? 0 : (s >= 1 ? 1 : std::min(1.0f, d/(1-s))); break;
            case BlendColorBurn:   blended = s >= 1 ? 1 : (d <= 0 ? 0 : std::max(0.0f, 1-(1-d)/s)); break;
            case BlendSoftLight:   blended = s < 0.5f ? 2*s*d + d*(1-2*s)*d : 2*d*(1-s) + d*(2*s-1)*(1-d); break;
            case BlendHardLight:   blended = s < 0.5f ? 2*s*d : 1 - 2*(1-s)*(1-d); break;
            case BlendDifference:  blended = std::abs(s - d); break;
            case BlendExclusion:   blended = s + d - 2*s*d; break;
            default:               blended = s; break;
        }
        float val = blended * sa + d * da * (1.0f - sa);
        dst[c] = (uint8_t)std::clamp(val * invOutA * 255.0f, 0.0f, 255.0f);
    }
    dst[3] = (uint8_t)std::clamp(outA * 255.0f, 0.0f, 255.0f);
}

void compositeLayers(const std::vector<std::unique_ptr<Layer>>& layers,
                     int canvasW, int canvasH,
                     uint8_t* outRGBA) {
    // 清零输出
    std::memset(outRGBA, 0, (size_t)canvasW * canvasH * 4);
    
    for (auto& layer : layers) {
        if (!layer || !layer->visible || layer->opacity <= 0.0f) continue;
        if (layer->w <= 0 || layer->h <= 0) continue;
        
        int offX = (int)layer->offsetX;
        int offY = (int)layer->offsetY;
        
        // 计算重叠区域, 避免逐像素边界检查
        int startX = std::max(0, -offX);
        int endX = std::min(layer->w, canvasW - offX);
        int startY = std::max(0, -offY);
        int endY = std::min(layer->h, canvasH - offY);
        
        for (int y = startY; y < endY; y++) {
            int cy = y + offY;
            const uint8_t* srcRow = layer->rowPtr(y);
            uint8_t* dstRow = outRGBA + (size_t)cy * canvasW * 4;
            for (int x = startX; x < endX; x++) {
                int cx = x + offX;
                blendPixel(dstRow + cx * 4, srcRow + x * 4, layer->blendMode, layer->opacity);
            }
        }
    }
}

// ============================================================================
// EditorContext 方法
// ============================================================================
Layer* EditorContext::activeLayer() {
    if (activeLayerIdx < 0 || activeLayerIdx >= (int)layers.size()) return nullptr;
    return layers[activeLayerIdx].get();
}

Layer* EditorContext::backgroundLayer() {
    if (layers.empty()) return nullptr;
    return layers[0].get();
}

Layer* EditorContext::addLayer(const std::string& name, int w, int h) {
    if (w <= 0) w = canvasW;
    if (h <= 0) h = canvasH;
    auto layer = std::make_unique<Layer>(name, w, h);
    Layer* ptr = layer.get();
    layers.push_back(std::move(layer));
    activeLayerIdx = (int)layers.size() - 1;
    markDirty();
    return ptr;
}

Layer* EditorContext::addLayerFromRGBA(const std::string& name, const uint8_t* rgba, int w, int h) {
    auto layer = std::make_unique<Layer>(name, w, h);
    if (rgba) std::memcpy(layer->pixels.data(), rgba, (size_t)w * h * 4);
    Layer* ptr = layer.get();
    layers.push_back(std::move(layer));
    activeLayerIdx = (int)layers.size() - 1;
    markDirty();
    return ptr;
}

void EditorContext::deleteLayer(int idx) {
    if (idx < 0 || idx >= (int)layers.size()) return;
    if (layers.size() <= 1) return; // 至少保留一个图层
    layers.erase(layers.begin() + idx);
    if (activeLayerIdx >= (int)layers.size())
        activeLayerIdx = (int)layers.size() - 1;
    markDirty();
}

Layer* EditorContext::duplicateLayer(int idx) {
    if (idx < 0 || idx >= (int)layers.size()) return nullptr;
    auto copy = layers[idx]->clone();
    copy->name = layers[idx]->name + " copy";
    Layer* ptr = copy.get();
    layers.insert(layers.begin() + idx + 1, std::move(copy));
    activeLayerIdx = idx + 1;
    markDirty();
    return ptr;
}

void EditorContext::mergeVisible() {
    // 合成所有可见图层到一个新图层
    std::vector<uint8_t> composite((size_t)canvasW * canvasH * 4, 0);
    compositeLayers(layers, canvasW, canvasH, composite.data());
    
    // 删除所有图层
    layers.clear();
    
    // 创建新的合并图层
    auto layer = std::make_unique<Layer>("Merged", canvasW, canvasH);
    std::memcpy(layer->pixels.data(), composite.data(), composite.size());
    layer->texDirty = true;
    layers.push_back(std::move(layer));
    activeLayerIdx = 0;
    markDirty();
}

void EditorContext::mergeDown(int idx) {
    if (idx <= 0 || idx >= (int)layers.size()) return;
    Layer* top = layers[idx].get();
    Layer* bottom = layers[idx - 1].get();
    
    int offX = (int)top->offsetX;
    int offY = (int)top->offsetY;
    int startX = std::max(0, -offX);
    int endX = std::min(top->w, bottom->w - offX);
    int startY = std::max(0, -offY);
    int endY = std::min(top->h, bottom->h - offY);
    
    for (int y = startY; y < endY; y++) {
        int cy = y + offY;
        uint8_t* dstRow = bottom->rowPtr(cy);
        const uint8_t* srcRow = top->rowPtr(y);
        for (int x = startX; x < endX; x++) {
            int cx = x + offX;
            blendPixel(dstRow + cx * 4, srcRow + x * 4, top->blendMode, top->opacity);
        }
    }
    bottom->texDirty = true;
    
    // 删除 top
    layers.erase(layers.begin() + idx);
    if (activeLayerIdx >= idx) activeLayerIdx = idx - 1;
    markDirty();
}

void EditorContext::moveLayer(int fromIdx, int toIdx) {
    if (fromIdx < 0 || fromIdx >= (int)layers.size()) return;
    if (toIdx < 0 || toIdx >= (int)layers.size()) return;
    if (fromIdx == toIdx) return;
    auto layer = std::move(layers[fromIdx]);
    layers.erase(layers.begin() + fromIdx);
    layers.insert(layers.begin() + toIdx, std::move(layer));
    activeLayerIdx = toIdx;
    markDirty();
}

void EditorContext::markDirty() {
    backupDirty = true;
    compositeDirty = true;
}

float EditorContext::screenW_val() const {
    return g_viewer.screenW;
}

float EditorContext::screenH_val() const {
    return g_viewer.screenH;
}

static uint32_t s_compositeTex = 0;
static int s_compositeTexW = 0, s_compositeTexH = 0;

uint32_t EditorContext::getCompositeTexture() {
    if (canvasW <= 0 || canvasH <= 0) return 0;
    if (!render::g_backend) return 0;
    
    // 优化：单图层且无偏移时直接用图层自身纹理
    if (layers.size() == 1 && layers[0]->offsetX == 0 && layers[0]->offsetY == 0) {
        Layer* l = layers[0].get();
        if (l->texDirty) l->uploadTexture();
        return l->texHandle;
    }
    
    // 多图层：仅在脏时重新合成
    if (!compositeDirty && s_compositeTex && s_compositeTexW == canvasW && s_compositeTexH == canvasH) {
        // 检查所有图层纹理是否需要更新
        bool anyDirty = false;
        for (auto& l : layers) {
            if (l->texDirty) { l->uploadTexture(); anyDirty = true; }
        }
        if (!anyDirty) return s_compositeTex;
    }
    
    // 合成所有图层
    static std::vector<uint8_t> compositeBuf;
    compositeBuf.assign((size_t)canvasW * canvasH * 4, 0);
    compositeLayers(layers, canvasW, canvasH, compositeBuf.data());
    
    // 上传到GPU
    if (s_compositeTex && s_compositeTexW == canvasW && s_compositeTexH == canvasH) {
        render::g_backend->updateTextureData(s_compositeTex, compositeBuf.data(), canvasW, canvasH);
    } else {
        if (s_compositeTex) render::g_backend->destroyTexture(s_compositeTex);
        s_compositeTex = render::g_backend->createTexture(compositeBuf.data(), canvasW, canvasH);
        s_compositeTexW = canvasW;
        s_compositeTexH = canvasH;
    }
    compositeDirty = false;
    return s_compositeTex;
}

void EditorContext::screenToCanvas(float screenX, float screenY, float& canvasX, float& canvasY) const {
    // 画布在屏幕上的中心
    float dispW = canvasW * viewScale;
    float dispH = canvasH * viewScale;
    float cx = ImGui::GetIO().DisplaySize.x * 0.5f + viewOffsetX;
    float cy = ImGui::GetIO().DisplaySize.y * 0.5f + viewOffsetY;
    
    // 屏幕坐标 → 画布坐标（考虑缩放，不考虑旋转）
    canvasX = (screenX - cx + dispW * 0.5f) / viewScale;
    canvasY = (screenY - cy + dispH * 0.5f) / viewScale;
}

void EditorContext::canvasToScreen(float canvasX, float canvasY, float& screenX, float& screenY) const {
    float dispW = canvasW * viewScale;
    float dispH = canvasH * viewScale;
    float cx = ImGui::GetIO().DisplaySize.x * 0.5f + viewOffsetX;
    float cy = ImGui::GetIO().DisplaySize.y * 0.5f + viewOffsetY;
    
    screenX = canvasX * viewScale + cx - dispW * 0.5f;
    screenY = canvasY * viewScale + cy - dispH * 0.5f;
}

void EditorContext::getCanvasScreenRect(float& x, float& y, float& w, float& h) const {
    w = canvasW * viewScale;
    h = canvasH * viewScale;
    x = ImGui::GetIO().DisplaySize.x * 0.5f + viewOffsetX - w * 0.5f;
    y = ImGui::GetIO().DisplaySize.y * 0.5f + viewOffsetY - h * 0.5f;
}

void EditorContext::initCanvas(int w, int h) {
    canvasW = w;
    canvasH = h;
    viewScale = std::min(ImGui::GetIO().DisplaySize.x / w, ImGui::GetIO().DisplaySize.y / h) * 0.8f;
    if (viewScale > 1.0f) viewScale = 1.0f; // 小图默认100%
    viewOffsetX = 0;
    viewOffsetY = 0;
    viewRotation = 0;
    selection.reset(w, h);
    currentTool = Tool::Brush;
}

void EditorContext::loadFromRGBA(const uint8_t* rgba, int w, int h, const std::string& sourcePath) {
    layers.clear();
    sourceImagePath = sourcePath;
    initCanvas(w, h);
    
    // 创建背景图层（原始图片）
    auto bg = std::make_unique<Layer>("Background", w, h);
    std::memcpy(bg->pixels.data(), rgba, (size_t)w * h * 4);
    bg->texDirty = true;
    layers.push_back(std::move(bg));
    activeLayerIdx = 0;
    
    compositeDirty = true;
    // 延迟快照：不在这里pushHistorySnapshot（大图会卡），
    // 在enterEditor完成后异步建立首个快照
}

// ============================================================================
// 历史/Undo-Redo 实现
// ============================================================================
void pushHistorySnapshot() {
    if (!g_history) g_history = std::make_unique<HistoryManager>();
    g_history->pushSnapshot(g_editorCtx);
}

bool undoHistory() {
    if (!g_history) return false;
    return g_history->undo(g_editorCtx);
}

bool redoHistory() {
    if (!g_history) return false;
    return g_history->redo(g_editorCtx);
}

bool canUndo() { return g_history && g_history->canUndo(); }
bool canRedo() { return g_history && g_history->canRedo(); }

// ============================================================================
// 编辑器生命周期
// ============================================================================
static uint8_t* s_editorPixelBuf = nullptr; // 备用像素缓冲

bool enterEditor(const std::string& sourcePath) {
    auto& ctx = g_editorCtx;
    
    if (sourcePath.empty() || sourcePath == "__embedded__") {
        dbgPrint("[editor] 无有效图片路径\n");
        return false;
    }
    
    // 延迟解码：只记录路径，标记active，在ensureEditorInitialized中实际解码
    ctx.sourceImagePath = sourcePath;
    ctx.active = true;
    ctx.inputMode = InputMode::MouseTouch;
    ctx.pendingImagePath = sourcePath; // 待加载路径
    
    dbgPrint("[editor] 进入编辑模式(延迟加载): %s\n", sourcePath.c_str());
    return true;
}

bool ensureEditorInitialized() {
    auto& ctx = g_editorCtx;
    if (ctx.pendingImagePath.empty()) return true; // 无需初始化
    
    std::string path = ctx.pendingImagePath;
    ctx.pendingImagePath.clear();
    
    // 同步解码（此时已在主循环中，不会阻塞右键菜单）
    // 大图降采样：超过2048px的图片降采样到2048，保证编辑流畅
    int maxDim = 2048;
    PixelData pd = decodeFileDownsampled(path, maxDim);
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
        dbgPrint("[editor] 无法解码图片: %s\n", path.c_str());
        ctx.active = false;
        return false;
    }
    
    dbgPrint("[editor] 解码完成: %s %dx%d (orig %dx%d)\n", path.c_str(), pd.w, pd.h, pd.origW, pd.origH);
    
    ctx.loadFromRGBA(pd.pixels->data(), pd.w, pd.h, path);
    
    // 建立首个历史快照
    if (g_history) g_history->clear();
    pushHistorySnapshot();
    
    dbgPrint("[editor] 编辑器初始化完成: %s %dx%d\n", path.c_str(), pd.w, pd.h);
    return true;
}

void exitEditor() {
    auto& ctx = g_editorCtx;
    
    // 释放图层纹理
    for (auto& layer : ctx.layers) {
        layer->releaseTexture();
    }
    ctx.layers.clear();
    
    // 释放合成纹理
    if (s_compositeTex && render::g_backend) {
        render::g_backend->destroyTexture(s_compositeTex);
        s_compositeTex = 0;
    }
    
    ctx.active = false;
    dbgPrint("[editor] 退出编辑模式\n");
}

bool isEditorActive() {
    return g_editorCtx.active;
}

bool editorConsumesInput() {
    return g_editorCtx.active;
}

bool editorSave(bool saveAs) {
    auto& ctx = g_editorCtx;
    if (ctx.canvasW <= 0 || ctx.canvasH <= 0) return false;

    // 合成所有图层
    std::vector<uint8_t> compositeBuf((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
    compositeLayers(ctx.layers, ctx.canvasW, ctx.canvasH, compositeBuf.data());

    std::string outPath;

    if (saveAs || ctx.sourceImagePath.empty()) {
        // 弹出 Win32 SaveAs 对话框
#ifdef _WIN32
        wchar_t szFile[MAX_PATH] = {};
        wcscpy_s(szFile, MAX_PATH, L"edited.png");
        OPENFILENAMEW ofn = {};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = nullptr;
        ofn.lpstrFilter = L"PNG\0*.png\0JPEG\0*.jpg\0BMP\0*.bmp\0All\0*.*\0";
        ofn.lpstrFile = szFile;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrDefExt = L"png";
        ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
        if (!GetSaveFileNameW(&ofn)) return false;

        std::wstring wsPath(szFile);
        int len = WideCharToMultiByte(CP_UTF8, 0, wsPath.c_str(), -1, nullptr, 0, nullptr, nullptr);
        outPath.resize(len > 0 ? len - 1 : 0);
        if (len > 0)
            WideCharToMultiByte(CP_UTF8, 0, wsPath.c_str(), -1, outPath.data(), len, nullptr, nullptr);
#else
        outPath = ctx.sourceImagePath.empty() ? "edited.png" : (ctx.sourceImagePath + "_edited.png");
#endif
    } else {
        // 覆盖原图
        outPath = ctx.sourceImagePath;
        // 备份原图
        std::string backupPath = outPath + ".fcc_bak";
        std::error_code ec;
        fs::copy_file(outPath, backupPath, fs::copy_options::overwrite_existing, ec);
    }

    // 检查扩展名确定格式
    std::string ext;
    auto dotPos = outPath.find_last_of('.');
    if (dotPos != std::string::npos) ext = outPath.substr(dotPos + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

    int rc = 0;
    if (ext == "png") {
        rc = stbi_write_png(outPath.c_str(), ctx.canvasW, ctx.canvasH, 4, compositeBuf.data(), ctx.canvasW * 4);
    } else if (ext == "jpg" || ext == "jpeg") {
        rc = stbi_write_jpg(outPath.c_str(), ctx.canvasW, ctx.canvasH, 4, compositeBuf.data(), g_config.jpegQuality);
    } else if (ext == "bmp") {
        rc = stbi_write_bmp(outPath.c_str(), ctx.canvasW, ctx.canvasH, 4, compositeBuf.data());
    } else {
        outPath += ".png";
        rc = stbi_write_png(outPath.c_str(), ctx.canvasW, ctx.canvasH, 4, compositeBuf.data(), ctx.canvasW * 4);
    }

    if (rc) {
        dbgPrint("[editor] 保存成功: %s\n", outPath.c_str());
        return true;
    }
    dbgPrint("[editor] 保存失败: %s\n", outPath.c_str());
    return false;
}

void editorCancel() {
    exitEditor();
}

} // namespace editor
