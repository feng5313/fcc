// ============================================================================
// icc — 渲染管线实现
// ============================================================================
#define IMGUI_DEFINE_MATH_OPERATORS
#include "renderer.h"
#include "viewer.h"
#include "config.h"
#include "curve.h"
#include "log.h"
#include "gl_helpers.h"

#include "plugins/plugin_host.h"
#include "video_control_panel.h"
#include "music_control_panel.h"
#include "settings_ui.h"
#include "i18n.h"
#include "icc_png.h"
#include "image_decoder.h"

#ifdef _WIN32
#include <windows.h>
static std::string pathFilenameToUtf8(const fs::path& p) {
    std::wstring ws = p.filename().wstring();
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return p.filename().string();
    std::string s(len - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, s.data(), len, nullptr, nullptr);
    return s;
}
#else
static std::string pathFilenameToUtf8(const fs::path& p) { return p.filename().string(); }
#endif

#include "imgui.h"
#include "imgui_internal.h"

#ifndef ICC_USE_DX11
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include "imgui_impl_opengl3_loader.h"
#endif

#include "platform_time.h"

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include <GLFW/glfw3.h>

// 视频 FBO 的 GL 常量
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif

// 本模块拥有的全局变量
// g_backend 已移至 render_backend.h 中声明
render::MeshHandle g_mesh = render::INVALID_MESH;
#ifndef ICC_USE_DX11
GLFWwindow* g_window = nullptr;
#endif

// ============================================================================
// MVP 构建
// ============================================================================
void buildImageMVP_FBO(render::Mat4& mvp, float baseW, float baseH,
                       float scale, float rotDeg, float offX, float offY,
                       float fboW, float fboH, float shadowPx) {
    float dispW = baseW * scale;
    float dispH = baseH * scale;

    // 正交投影（基础2D渲染）
    render::Mat4 ortho;
    for (int i = 0; i < 16; ++i) ortho[i] = 0.0f;
    ortho[0] = 2.0f / fboW;
    ortho[5] = -2.0f / fboH;
    ortho[10] = 1.0f;
    ortho[12] = -1.0f;
    ortho[13] = 1.0f;
    ortho[15] = 1.0f;

    render::Mat4 T;
    render::mat4Identity(T);
    T[12] = fboW * 0.5f + offX;
    T[13] = fboH * 0.5f + offY;

    float rad = rotDeg * 3.14159265358979f / 180.0f;
    float rc = cosf(rad), rs = sinf(rad);
    render::Mat4 R;
    for (int i = 0; i < 16; ++i) R[i] = 0.0f;
    R[0] = rc;  R[1] = rs;
    R[4] = -rs; R[5] = rc;
    R[10] = 1.0f; R[15] = 1.0f;

    render::Mat4 S;
    for (int i = 0; i < 16; ++i) S[i] = 0.0f;
    S[0] = (dispW + shadowPx * 2.0f) * 0.5f;
    S[5] = (dispH + shadowPx * 2.0f) * 0.5f;
    S[10] = 1.0f; S[15] = 1.0f;

    render::Mat4 tmp, tmp2;
    render::mat4Mul(tmp, R, S);
    render::mat4Mul(tmp2, T, tmp);
    render::mat4Mul(mvp, ortho, tmp2);
}

// ============================================================================
// 3D 图像渲染
// ============================================================================
void renderImage3D_Dynamic(int winX, int winY, int fboW, int fboH) {
    auto& v = g_viewer;
    if (!render::g_backend || g_mesh == render::INVALID_MESH) return;
    if (!v.dimsLoaded || v.baseW <= 0 || v.baseH <= 0) return;
    if (!v.textureId) return;

    // 音乐模式：GPU shader 强制不透明（黑色区域不透明，忽略纹理alpha）
    render::g_backend->setForceOpaque(v.isMusic);

    render::TexHandle tex = (render::TexHandle)(intptr_t)v.textureId;
    float shadowPx = g_config.shadowEnabled ? (g_config.shadowBlur + g_config.shadowSpread) : 0.0f;

    render::Mat4 mvp;
    buildImageMVP_FBO(mvp, v.baseW, v.baseH, v.scale, (float)v.rotation,
                      v.offsetX, v.offsetY, (float)fboW, (float)fboH, shadowPx);

    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float shadowPadX = shadowPx / std::max(dispW + shadowPx * 2.0f, 1.0f);
    float shadowPadY = shadowPx / std::max(dispH + shadowPx * 2.0f, 1.0f);

    render::g_backend->renderMesh(g_mesh, tex, mvp, 1.0f,
                          shadowPadX, shadowPadY,
                          g_config.shadowEnabled ? g_config.shadowOpacity : 0.0f);
}

// ============================================================================
// ImGui 帧渲染
// ============================================================================
static double getTimeNow() { return platformGetTime(); }

void renderFrame() {
    auto& v = g_viewer;
    v.currentTime = getTimeNow();

    // 缩放动画
    if (v.zoomAnimating && !v.isDragging) {
        float lerp = 0.4f;
        float diff = v.targetScale - v.scale;
        if (std::abs(diff) < 0.001f) {
            v.scale = v.targetScale;
            v.zoomAnimating = false;
        } else {
            v.scale += diff * lerp;
            float cx = v.screenW * 0.5f, cy = v.screenH * 0.5f;
            float mx = (float)v.zoomAnimMouseX, my = (float)v.zoomAnimMouseY;
            v.offsetX = mx - cx - (mx - cx - v.offsetX) * (1.0f + diff * lerp / v.scale);
            v.offsetY = my - cy - (my - cy - v.offsetY) * (1.0f + diff * lerp / v.scale);
        }
    } else if (v.isDragging && v.zoomAnimating) {
        v.zoomAnimating = false;
        v.scale = v.targetScale;
    }

    // 旋转动画
    if (v.rotAnimating) {
        float t = std::min((float)(v.currentTime - v.rotAnimStartTime) / g_config.zoomAnimDuration, 1.0f);
        float eased = 1.0f - std::pow(1.0f - t, 3);
        v.rotation = v.rotAnimStartRot + (v.rotAnimTarget - v.rotAnimStartRot) * eased;
        if (t >= 1.0f) { v.rotation = v.rotAnimTarget; v.rotAnimating = false; }
    }

    // Alt+方向键平滑移动插值
    if (v.offsetAnimating) {
        float lerp = 0.35f;
        float dx = v.targetOffsetX - v.offsetX;
        float dy = v.targetOffsetY - v.offsetY;
        if (std::abs(dx) < 0.5f && std::abs(dy) < 0.5f) {
            v.offsetX = v.targetOffsetX;
            v.offsetY = v.targetOffsetY;
            v.offsetAnimating = false;
        } else {
            v.offsetX += dx * lerp;
            v.offsetY += dy * lerp;
        }
        v.needsUpdate = true;
    }

    // 信息栏自动隐藏
    if (v.infoBarVisible && v.currentTime > v.infoBarHideTime)
        v.infoBarVisible = false;

    // FPS 计算
    v.frameCount++;
    if (v.currentTime - v.fpsUpdateTime >= 0.5) {
        v.fps = v.frameCount / (v.currentTime - v.fpsUpdateTime);
        v.fpsUpdateTime = v.currentTime;
        v.frameCount = 0;
    }

    // ImGui 帧
#ifdef ICC_USE_DX11
    extern void ImGui_ImplWin32_NewFrame();
    extern void ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui_ImplDX11_NewFrame();
#else
    ImGui_ImplOpenGL3_NewFrame();
#endif
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(v.screenW, v.screenH);
    io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
    io.MousePos = ImVec2(v.lastMouseX, v.lastMouseY);
    ImGui::NewFrame();

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground |
        ImGuiWindowFlags_NoBringToFrontOnFocus;

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(v.screenW, v.screenH));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##icc", nullptr, flags);

    if (v.dimsLoaded && v.baseW > 0 && v.baseH > 0 && v.textureId) {
        float imgX = (v.screenW - v.baseW) * 0.5f;
        float imgY = (v.screenH - v.baseH) * 0.5f;
        float dispW = v.baseW * v.scale;
        float dispH = v.baseH * v.scale;
        float cx = imgX + dispW * 0.5f + v.offsetX;
        float cy = imgY + dispH * 0.5f + v.offsetY;

        ImGui::SetCursorScreenPos(ImVec2(cx - dispW * 0.5f, cy - dispH * 0.5f));
        ImGui::InvisibleButton("##img", ImVec2(dispW, dispH));

        // 在图像上绘制贝塞尔曲线覆盖层（仅在visible时）
        if (g_overlay.visible) {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            float ocx = v.screenW * 0.5f + v.offsetX;
            float ocy = v.screenH * 0.5f + v.offsetY;
            drawOverlay(dl, ocx, ocy, dispW, dispH, (float)v.rotation,
                        (float)v.lastMouseX, (float)v.lastMouseY, g_config.bezierHandleRadius);
        }
    }

    // 信息栏
    if (v.infoBarVisible) {
        float alpha = 1.0f;
        float rem = (float)(v.infoBarHideTime - v.currentTime);
        if (rem < 0.3f) alpha = std::max(0.0f, rem / 0.3f);
        int idx = v.images.currentIndex();
        std::string fn = pathFilenameToUtf8(v.images.entry(idx).path);
        char info[512];
        const char* typeTag = "";
        char volStr[32] = "";
        if (v.isVideo) { typeTag = _(" [视频]"); }
        else if (v.isAnimatedGif) { typeTag = _(" [动图]"); }
        if ((v.isVideo || v.isAnimatedGif) && v.videoPlayer && v.videoPlayer->hasAudio()) {
            snprintf(volStr, sizeof(volStr), _("  音量:%d%%"), v.videoVolume);
        }
        char posStr[64] = "";
        if ((v.isVideo || v.isAnimatedGif) && v.videoPlayer) {
            double pos = v.videoPlayer->position();
            double dur = v.videoPlayer->duration();
            if (dur > 0) {
                int pct = (int)(pos / dur * 100);
                if (pct < 0) pct = 0; if (pct > 100) pct = 100;
                snprintf(posStr, sizeof(posStr), _("  %.1f/%.1f秒 (%d%%)"), pos, dur, pct);
            }
            double spd = v.videoPlayer->speed();
            if (std::abs(spd - 1.0) > 0.01) {
                char spdStr[32]; snprintf(spdStr, sizeof(spdStr), _("  速度:%.0f%%"), spd * 100);
                strcat(posStr, spdStr);
            }
        }
        // 计算实际缩放百分比：显示像素 / 原始像素 × 100
        // baseW = origW * fitRatio, 显示宽度 = baseW * scale
        // 所以实际缩放 = fitRatio * scale = (baseW / currentNaturalW) * scale
        int actualZoom = 0;
        if (v.currentNaturalW > 0 && v.baseW > 0) {
            actualZoom = (int)std::round((v.baseW / (float)v.currentNaturalW) * v.scale * 100.0f);
        } else {
            actualZoom = (int)std::round(v.scale * 100);
        }

        // 尺寸显示：原始尺寸，如果被降采样则标注纹理尺寸
        char dimStr[64];
        if (v.imageDownsampled && v.currentTexW > 0) {
            snprintf(dimStr, sizeof(dimStr), "%dx%d→%dx%d",
                     v.currentNaturalW, v.currentNaturalH, v.currentTexW, v.currentTexH);
        } else {
            snprintf(dimStr, sizeof(dimStr), "%dx%d",
                     v.currentNaturalW, v.currentNaturalH);
        }

        if (g_config.showFps) {
            snprintf(info, sizeof(info), "%d / %zu  %s%s  %s  %d%%  %.0f FPS%s%s",
                     idx + 1, v.images.size(), fn.c_str(), typeTag,
                     dimStr, actualZoom, v.fps, volStr, posStr);
        } else {
            snprintf(info, sizeof(info), "%d / %zu  %s%s  %s  %d%%%s%s",
                     idx + 1, v.images.size(), fn.c_str(), typeTag,
                     dimStr, actualZoom, volStr, posStr);
        }
        const char* resident = v.residentMode ? _(" [驻留]") : "";
        ImGui::GetWindowDrawList()->AddRectFilled(
            ImVec2(0, 0), ImVec2(v.screenW, 32),
            IM_COL32(0, 0, 0, (int)(180 * alpha)));
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 255, 255, (int)(255 * alpha)));

        // 应用名（中文爱看看/繁体愛看看/非中文icc，绿色，字体15）
        std::string code = I18n::instance().currentLanguageCode();
        const char* appName;
        if (code == "zh_CN") appName = "爱看看";
        else if (code == "zh_TW") appName = "愛看看";
        else appName = "icc";

        // 版本号（蓝色，字体12）
        const char* ver = "1.2.12";

        // 信息提示
        char center[800];
        snprintf(center, sizeof(center), "%s%s", info, resident);

        // 计算总宽度：appName + ver + 4空格 + center
        ImGui::PushFont(nullptr, 15.0f);
        float appW = ImGui::CalcTextSize(appName).x;
        ImGui::PopFont();
        ImGui::PushFont(nullptr, 12.0f);
        float verW = ImGui::CalcTextSize(ver).x;
        ImGui::PopFont();
        ImGui::PushFont(nullptr, 14.0f);
        float centerW = ImGui::CalcTextSize(center).x;
        ImGui::PopFont();
        float spacerW = ImGui::CalcTextSize("    ").x;
        float nameVerGap = ImGui::CalcTextSize(" ").x;
        float totalW = appW + nameVerGap + verW + spacerW + centerW;
        float startX = (v.screenW - totalW) * 0.5f;

        // 绘制：appName(绿15粗体) + ver(蓝12) + 4空格 + center(白14)
        float curX = startX;
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(80, 220, 80, (int)(255 * alpha)));
        ImGui::PushFont(nullptr, 15.0f);
        // 粗体：绘制两次偏移1px
        ImGui::SetCursorScreenPos(ImVec2(curX, 3));
        ImGui::TextUnformatted(appName);
        ImGui::SetCursorScreenPos(ImVec2(curX + 1, 3));
        ImGui::TextUnformatted(appName);
        ImGui::PopFont();
        ImGui::PopStyleColor();
        curX += appW + ImGui::CalcTextSize(" ").x;

        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(80, 160, 255, (int)(255 * alpha)));
        ImGui::PushFont(nullptr, 12.0f);
        ImGui::SetCursorScreenPos(ImVec2(curX, 5));
        ImGui::TextUnformatted(ver);
        ImGui::PopFont();
        ImGui::PopStyleColor();
        curX += verW + spacerW;

        ImGui::PushFont(nullptr, 14.0f);
        ImGui::SetCursorScreenPos(ImVec2(curX, 4));
        ImGui::TextUnformatted(center);
        ImGui::PopFont();

        ImGui::PopStyleColor();
    }

    // 提示文字（Toast）— 显示在鼠标光标上方
    if (!v.toastText.empty() && v.currentTime < v.toastHideTime) {
        float alpha = (v.toastHideTime - v.currentTime < 0.3f)
            ? (v.toastHideTime - v.currentTime) / 0.3f : 1.0f;
        ImVec2 ts = ImGui::CalcTextSize(v.toastText.c_str());
        float padX = 24.0f, padY = 12.0f;
        float boxW = ts.x + padX * 2.0f;
        float boxH = ts.y + padY * 2.0f;
        // 以toast弹出时的鼠标位置为中心水平居中，上方留20px间距
        float cx = v.toastX;
        float cy = v.toastY - 20.0f;
        // 钳制到屏幕边界
        float tpX = std::max(4.0f, std::min(cx - boxW * 0.5f, v.screenW - boxW - 4.0f));
        float tpY = std::max(4.0f, cy - boxH);
        ImVec2 tp(tpX, tpY);
        ImGui::GetWindowDrawList()->AddRectFilled(tp,
            ImVec2(tp.x + boxW, tp.y + boxH),
            IM_COL32(0, 0, 0, (int)(128 * alpha)), 8.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(79, 195, 247, (int)(255 * alpha)));
        ImGui::SetCursorScreenPos(ImVec2(tp.x + padX, tp.y + padY));
        ImGui::TextUnformatted(v.toastText.c_str());
        ImGui::PopStyleColor();
    }

    // 右键菜单（OpenPopup + BeginPopup + 菜单项必须全部在##icc End之前）
    extern void settingsTryOpenContextMenu();
    settingsTryOpenContextMenu();
    extern void renderContextMenu();
    renderContextMenu();

    // 插件UI绘制回调（在ImGui上下文中）
    plugins().broadcastUIDraw();

    ImGui::End();
    ImGui::PopStyleVar(2);

    // 视频控制面板（独立窗口，在##icc End之后创建，确保z-order在##icc之上）
    if (g_viewer.isMusic)
        renderMusicControlPanel();
    else
        renderVideoControlPanel();

    // 设置窗口
    renderSettingsWindow();

    // 音量持久化：运行时音量变化 → 异步保存到 icc.json（避免每帧写文件）
    if (g_viewer.videoVolume != g_config.mediaVolume) {
        g_config.mediaVolume = g_viewer.videoVolume;
        static double s_lastVolSaveTime = 0;
        if (g_viewer.currentTime - s_lastVolSaveTime > 1.0) { // 最多每秒保存一次
            s_lastVolSaveTime = g_viewer.currentTime;
            settingsSave();
        }
    }

    ImGui::Render();
}

// ============================================================================
// 视频帧渲染（mpv → GL 纹理 via FBO）
// ============================================================================

// ── 音乐默认显示纹理 (嵌入式 icc.png → 1280×720) ──
#include "stb_image.h"

static render::TexHandle s_musicDefaultTex = render::INVALID_TEX;
static bool s_musicDefaultTried = false;

static void ensureMusicDefaultTexture() {
    if (s_musicDefaultTex != render::INVALID_TEX || s_musicDefaultTried) return;
    s_musicDefaultTried = true;
    if (!render::g_backend) return;

    int w, h, ch;
    stbi_uc* px = stbi_load_from_memory(icc_png_data, icc_png_size, &w, &h, &ch, 4);
    if (!px) return;

    const int dispW = 1280, dispH = 720;
    std::vector<uint8_t> buf(dispW * dispH * 4, 0); // 黑色背景

    // 按比例缩放并居中放置 icc.png
    float scale = std::min((float)dispW / w, (float)dispH / h);
    int sw = (int)(w * scale + 0.5f), sh = (int)(h * scale + 0.5f);
    int ox = (dispW - sw) / 2, oy = (dispH - sh) / 2;
    for (int y = 0; y < sh; y++) {
        int sy = std::min((int)(y / scale), h - 1);
        for (int x = 0; x < sw; x++) {
            int sx = std::min((int)(x / scale), w - 1);
            memcpy(&buf[(oy + y) * dispW * 4 + (ox + x) * 4],
                   &px[sy * w * 4 + sx * 4], 4);
        }
    }
    stbi_image_free(px);

    s_musicDefaultTex = render::g_backend->createTexture(buf.data(), dispW, dispH);
    dbgPrint("[音乐] 默认显示纹理已创建 (icc.png %dx%d → 1280x720)\n", w, h);
}

/// 设置音乐默认显示 (无封面时)
static void setMusicDefaultDisplay(ViewerState& v) {
    ensureMusicDefaultTexture();
    if (s_musicDefaultTex == render::INVALID_TEX) return;

    v.textureId = (ImTextureID)(uintptr_t)s_musicDefaultTex;
    if (v.currentNaturalW != 1280 || v.currentNaturalH != 720) {
        v.images.setDimensions(v.images.currentIndex(), 1280, 720);
        if (!v.videoFullscreen) v.calcBaseSize(1280, 720);
        v.currentTexW = 1280; v.currentTexH = 720;
        v.currentNaturalW = 1280; v.currentNaturalH = 720;
        v.imageDownsampled = false;
    }
    if (!v.dimsLoaded) { v.dimsLoaded = true; if (!v.isMusic) v.showInfoBar(); }
    v.needsUpdate = true;
}

#ifdef ICC_USE_DX11
// File-level music cover state (resettable by plugin via invalidateMusicCoverTexture)
static bool s_musicHasCover = false;

void invalidateMusicCoverTexture() {
    s_musicHasCover = false;
}

// DX11 模式: 软件渲染 + 纹理上传
void renderVideoFrame() {
    auto& v = g_viewer;
    if (!v.videoPlayer || (!v.isVideo && !v.isAnimatedGif && !v.isMusic)) return;

    int vw = v.videoPlayer->frameW();
    int vh = v.videoPlayer->frameH();

    // 渲染分辨率：使用帧原始尺寸（音乐封面也用原始分辨率，放大可见细节）
    int renderW, renderH;
    {
        int origW = vw > 0 ? vw : v.currentNaturalW;
        int origH = vh > 0 ? vh : v.currentNaturalH;
        renderW = origW; renderH = origH;
        if (origW <= 0 || origH <= 0) {
            renderW = 1280; renderH = 720;  // 临时尺寸用于处理事件
        }
    }

    // 安全上限：防止异常大的尺寸导致内存分配失败
    if (renderW > 8192 || renderH > 8192) {
        renderW = std::min(renderW, 8192);
        renderH = std::min(renderH, 8192);
    }

    // 软件渲染缓冲区
    static std::vector<uint8_t> s_swPixels;
    static render::TexHandle s_videoTex = render::INVALID_TEX;
    static int s_swW = 0, s_swH = 0;

    // 音乐模式特殊处理：封面帧只渲染一次，之后不再覆盖
    static std::string s_musicCoverSource;
    if (v.isMusic) {
        // 切歌时重置封面状态
        if (s_musicCoverSource != v.currentSource) {
            s_musicHasCover = false;
            s_musicCoverSource = v.currentSource;
        }
    } else {
        s_musicHasCover = false;
        s_musicCoverSource.clear();
    }

    size_t needSize = (size_t)renderW * renderH * 4;
    if (s_swPixels.size() < needSize) {
        try {
            s_swPixels.resize(needSize);
        } catch (const std::exception& e) {
            dbgPrint("[视频] SW缓冲区分配失败 %zux%u: %s\n", (size_t)renderW, (unsigned)renderH, e.what());
            return;
        }
    }

    bool frameRendered = false;
    try {
        frameRendered = v.videoPlayer->renderToSW(s_swPixels.data(), renderW, renderH);
    } catch (const std::exception& e) {
        dbgPrint("[视频] renderToSW 异常(已捕获): %s\n", e.what());
    } catch (...) {
        dbgPrint("[视频] renderToSW 未知异常(已捕获)\n");
    }

    if (v.isMusic && frameRendered) {
        s_musicHasCover = true;
    }

    if (frameRendered) {
        if (!render::g_backend) return;
        if (s_videoTex == render::INVALID_TEX || s_swW != renderW || s_swH != renderH) {
            if (s_videoTex != render::INVALID_TEX)
                render::g_backend->destroyTexture(s_videoTex);
            s_videoTex = render::g_backend->createTexture(s_swPixels.data(), renderW, renderH);
            s_swW = renderW; s_swH = renderH;
        } else {
            render::g_backend->updateTextureData(s_videoTex, s_swPixels.data(), renderW, renderH);
        }
        // 尺寸更新
        if (vw > 0 && vh > 0) {
            if (v.isMusic) {
                // 音乐模式：以1280x720为基准计算显示大小，保持封面长宽比
                if (vw != v.currentNaturalW || vh != v.currentNaturalH) {
                    v.calcBaseSize(1280, 720);  // 基准显示大小（同原始行为）
                    float coverAspect = (float)vw / (float)vh;
                    float refAspect = v.baseW / v.baseH;
                    if (coverAspect < refAspect)
                        v.baseW = v.baseH * coverAspect;  // 封面更窄→缩窄宽度
                    else
                        v.baseH = v.baseW / coverAspect;  // 封面更宽→缩高度
                    v.images.setDimensions(v.images.currentIndex(), vw, vh);
                    v.currentTexW = vw; v.currentTexH = vh;
                    v.currentNaturalW = vw; v.currentNaturalH = vh;
                    v.imageDownsampled = false;
                }
            } else if (vw != v.currentNaturalW || vh != v.currentNaturalH) {
                // 视频：用实际帧尺寸
                v.images.setDimensions(v.images.currentIndex(), vw, vh);
                if (!v.videoFullscreen)
                    v.calcBaseSize(vw, vh);
                v.currentTexW = vw; v.currentTexH = vh;
                v.currentNaturalW = vw; v.currentNaturalH = vh;
                v.imageDownsampled = false;
            }
        }
        v.textureId = (ImTextureID)(uintptr_t)s_videoTex;
        if (!v.dimsLoaded) {
            v.dimsLoaded = true;
            if (!v.isMusic) v.showInfoBar();
        }
        v.needsUpdate = true;
    } else if (v.isMusic && !s_musicHasCover) {
        // 音乐文件无封面（mpv 无视频帧）→ 显示内联 icc.png
        // 等待文件加载完成后再切换（duration > 0 表示已加载）
        if (v.videoPlayer->duration() > 0) {
            setMusicDefaultDisplay(v);
        }
    }
}
#else
static bool s_musicHasCoverGL = false;
void invalidateMusicCoverTexture() {
    s_musicHasCoverGL = false;
}
void renderVideoFrame() {
    auto& v = g_viewer;
    if (!v.videoPlayer || (!v.isVideo && !v.isAnimatedGif && !v.isMusic)) return;

    int vw = v.videoPlayer->frameW();
    int vh = v.videoPlayer->frameH();

    // 渲染分辨率：使用帧原始尺寸（音乐封面也用原始分辨率）
    int renderW, renderH;
    {
        renderW = vw > 0 ? vw : v.currentNaturalW;
        renderH = vh > 0 ? vh : v.currentNaturalH;
        if (renderW <= 0 || renderH <= 0) {
            renderW = 1280; renderH = 720;
        }
    }

    GLint prevViewport[4], prevTex2D, prevProg;
    GLint prevBlendSrcRGB, prevBlendDstRGB, prevBlendSrcA, prevBlendDstA;
    GLboolean prevBlend, prevScissor;
    glGetIntegerv(GL_VIEWPORT, prevViewport);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex2D);
    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
    glGetIntegerv(GL_BLEND_SRC_RGB, &prevBlendSrcRGB);
    glGetIntegerv(GL_BLEND_DST_RGB, &prevBlendDstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &prevBlendSrcA);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &prevBlendDstA);
    prevBlend = glIsEnabled(GL_BLEND);
    prevScissor = glIsEnabled(GL_SCISSOR_TEST);

    static unsigned int s_videoTex = 0;
    static unsigned int s_videoFbo = 0;
    static int s_videoW = 0, s_videoH = 0;

    bool needNew = (s_videoTex == 0) ||
                   (vw > 0 && vh > 0 && (s_videoW != renderW || s_videoH != renderH));
    unsigned int renderTex = s_videoTex;
    unsigned int renderFbo = s_videoFbo;
    unsigned int stagingTex = 0;
    unsigned int stagingFbo = 0;

    if (needNew) {
        glGenTextures(1, &stagingTex);
        glBindTexture(GL_TEXTURE_2D, stagingTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, renderW, renderH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);
        myGlGenFramebuffers(1, &stagingFbo);
        myGlBindFramebuffer(GL_FRAMEBUFFER, stagingFbo);
        myGlFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, stagingTex, 0);
        myGlBindFramebuffer(GL_FRAMEBUFFER, 0);
        renderTex = stagingTex; renderFbo = stagingFbo;
    }

    bool frameRendered = v.videoPlayer->renderToFBO(renderFbo, renderW, renderH);

    // 音乐模式特殊处理：封面帧只渲染一次，之后不再覆盖
    static std::string s_musicCoverSourceGL;
    if (v.isMusic) {
        if (s_musicCoverSourceGL != v.currentSource) {
            s_musicHasCoverGL = false;
            s_musicCoverSourceGL = v.currentSource;
        }
        if (frameRendered) s_musicHasCoverGL = true;
    } else {
        s_musicHasCoverGL = false;
        s_musicCoverSourceGL.clear();
    }

    if (frameRendered) {
        if (stagingTex != 0) {
            if (s_videoTex) glDeleteTextures(1, &s_videoTex);
            if (s_videoFbo) myGlDeleteFramebuffers(1, &s_videoFbo);
            s_videoTex = stagingTex; s_videoFbo = stagingFbo;
            s_videoW = renderW; s_videoH = renderH;
        }
        // 尺寸更新
        if (vw > 0 && vh > 0) {
            if (v.isMusic) {
                // 音乐模式：以1280x720为基准计算显示大小，保持封面长宽比
                if (vw != v.currentNaturalW || vh != v.currentNaturalH) {
                    v.calcBaseSize(1280, 720);
                    float coverAspect = (float)vw / (float)vh;
                    float refAspect = v.baseW / v.baseH;
                    if (coverAspect < refAspect)
                        v.baseW = v.baseH * coverAspect;
                    else
                        v.baseH = v.baseW / coverAspect;
                    v.images.setDimensions(v.images.currentIndex(), vw, vh);
                    v.currentTexW = vw; v.currentTexH = vh;
                    v.currentNaturalW = vw; v.currentNaturalH = vh;
                    v.imageDownsampled = false;
                }
            } else if (vw != v.currentNaturalW || vh != v.currentNaturalH) {
                // 视频：用实际帧尺寸
                v.images.setDimensions(v.images.currentIndex(), vw, vh);
                if (!v.videoFullscreen)
                    v.calcBaseSize(vw, vh);
                v.currentTexW = vw; v.currentTexH = vh;
                v.currentNaturalW = vw; v.currentNaturalH = vh;
                v.imageDownsampled = false;
            }
        }
        v.textureId = (ImTextureID)(intptr_t)s_videoTex;
        if (!v.dimsLoaded) {
            v.dimsLoaded = true;
            if (!v.isMusic) v.showInfoBar();
        }
        v.needsUpdate = true;
    } else {
        if (stagingTex) glDeleteTextures(1, &stagingTex);
        if (stagingFbo) myGlDeleteFramebuffers(1, &stagingFbo);
        // 音乐文件无封面 → 显示内联 icc.png
        if (v.isMusic && !s_musicHasCoverGL && v.videoPlayer->duration() > 0) {
            setMusicDefaultDisplay(v);
        }
    }

    glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
    glBindTexture(GL_TEXTURE_2D, prevTex2D);
    glUseProgram(prevProg);
    glBlendFuncSeparate(prevBlendSrcRGB, prevBlendDstRGB, prevBlendSrcA, prevBlendDstA);
    if (prevBlend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (prevScissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
}
#endif // ICC_USE_DX11
