#pragma once

#include "image_list.h"
#include "imgui.h"
#include "config.h"
#include "tip_dismiss.h"   // tipDismissed/tipTextHash: toast「不再提示」(#2836)
#include <cstring>         // strlen: tipKey 身份哈希 (#2893)
#include <string>
#include <vector>
#include <unordered_map>
#include "curve.h"
#include "gif_player.h"
#include "webp_player.h"
#include "cursor_player.h"
#include "fcp_anim_player.h"
#include "webm_player.h"
#include "fbx_player.h"

enum class WheelMode { Zoom, Switch };

// 信息栏隐藏时鼠标贴近屏幕顶部边缘才触发显示 —
// 边缘触发条高度(像素)。与 platform_win32.cpp 命中区域顶部触发条同高
// (保证该条内鼠标可被检测)，renderer 悬停触发与 input_handler 贴顶唤醒共用。
constexpr float kInfoBarTopEdgeH = 8.0f;
// 信息栏本体高度(像素)：信息栏已显示时鼠标悬停其上保持显示的判定高度。
// (#2581) 超大字体自适应：渲染帧按主字体行高更新(下限32)，背景/热区共用，
// 确保大字号文字完整落在信息栏背景内。默认32(渲染帧未更新前)。
extern float g_infoBarH;

// toast字体色 — 默认蓝(信息); 热重载成功绿/失败橙
// (Material 300系列, 与原蓝LightBlue300同系, 黑底可读)。RGBA打包同IM_COL32。
constexpr ImU32 kToastColDefault    = IM_COL32(79, 195, 247, 255);   // 蓝
constexpr ImU32 kToastColReloadOk   = IM_COL32(129, 199, 132, 255);  // 绿
constexpr ImU32 kToastColReloadFail = IM_COL32(255, 183, 77, 255);   // 橙

struct ViewerState {
    // 图像列表
    ImageList images;

    // 显示
    float scale = 1.0f;
    float targetScale = 1.0f;
    float baseW = 0;       // 基准显示宽度（scale=1 时）
    float baseH = 0;       // 基准显示高度
    float offsetX = 0;     // 拖拽偏移 X
    float offsetY = 0;     // 拖拽偏移 Y
    float targetOffsetX = 0; // 平滑移动目标偏移 X（Alt+方向键）
    float targetOffsetY = 0; // 平滑移动目标偏移 Y
    bool offsetAnimating = false; // Alt+方向键平滑移动中
    int rotation = 0;      // 0, 90, 180, 270
    bool flipH = false;    // 左右翻转(显示级镜像, 每图持久化到.fcc.json; 编辑器模式忽略)

    // 每张图的旋转角度（键 = 绝对文件路径）
    std::unordered_map<std::string, int> imageRotations;
    int fixedRotation = -1; // -1 = 未设置，0/90/180/270 = 固定

    // 交互
    WheelMode wheelMode = WheelMode::Zoom;
    bool isDragging = false;
    bool hasDragged = false;
    double mouseDownTime = 0;
    double dragStartX = 0, dragStartY = 0;
    double dragOffX = 0, dragOffY = 0;
    bool mouseOnImage = false;
    bool mouseWasOnImage = false;
    double lastMouseX = 0, lastMouseY = 0;

    // 屏幕尺寸
    float screenW = 0;
    float screenH = 0;

    // 缩放动画
    bool zoomAnimating = false;
    float zoomAnimStartScale = 1.0f;
    float zoomAnimStartTime = 0;
    // 累积滚轮缩放：多帧逼近目标缩放
    float zoomVelocity = 0;  // 当前每帧缩放增量
    double zoomAnimMouseX = 0, zoomAnimMouseY = 0;

    // 旋转动画（平滑插值）
    bool rotAnimating = false;
    float rotAnimTarget = 0;
    float rotAnimStartRot = 0;
    float rotAnimStartTime = 0;

    // 信息栏
    bool infoBarVisible = false;
    double infoBarHideTime = 0;
    double currentTime = 0; // 当前时间（秒）

    // 图片隐藏模式 — 图片右上角最小化按钮触发：
    // 隐藏图片与图片阴影（全屏粒子 overlay 不受影响），主窗口该区域
    // 命中/渲染一并裁掉（鼠标穿透）。点击任务栏 fcc 图标或信息栏恢复。
    // 编辑器/桌面壁纸模式激活时自动取消（见 updateViewerFrameLogic）。
    bool imageHidden = false;

    // 幻灯片模式（信息栏播放/暂停按钮开启，图片模式专用）
    // 运行时状态不持久化；每 slideshowInterval 秒自动切下一张。
    // 切到视频/音乐或进入编辑器时由 tick 自动停止（见 updateViewerFrameLogic）
    bool slideshowActive = false;
    double slideshowNextTime = 0; // 下一次切图时间（秒，时间源同 currentTime）

    // 提示文字（Toast）
    std::string toastText;
    // (#2893) 当前 toast 身份哈希（稳定 tipKey 或全文），showToast 时计算,
    // renderer 链接登记/点击屏蔽共用 — 动态文本(重载失败等)身份不随内容漂移
    uint64_t toastTipHash = 0;
    double toastHideTime = 0;
    float toastX = 0, toastY = 0;  // toast锚点(跟随鼠标或#2868固定锚点/拖动实时位置)
    // (#2868) toast 拖动状态 — WndProc 按下沿吞消息置位, input_handler 每帧推进
    bool toastDragging = false;          // 拖动中(挂起挽留, 不淡出)
    float toastGrabDX = 0, toastGrabDY = 0;   // 按下点→锚点偏移(拖动保持相对位置不跳变)
    double toastDragMoveDist = 0;        // 拖动累计位移(释放时>dragThreshold才持久化锚点, 防纯点击误固定)
    // (#2868风主令) 悬停挽留挂起态: toastHideTime一次性设定持续计时不顺延,
    // 计时到但鼠标悬停盒内/拖动中 → 挂起(全亮不消失); 鼠标离开 → 立刻消失。
    // renderer 每帧更新(inBox || toastDragging), 各alive判定(命中区/盒命中/
    // needsRefresh/拖动)均纳入挂起态。
    bool toastHoverHold = false;
    ImU32 toastColor = kToastColDefault;   // 字体色(成功绿/失败橙)

    // (#2876) hover 提示通道 — 实现改用 toast 面板（风主令）：在 hover 触发时
    // 鼠标旁弹出、显示后不跟随鼠标、可拖动(不持久化锚点, 新提示重弹鼠标旁)、
    // 带「不再提示」超链接、可在设置「提示引导」开关。生命周期：悬停期间同
    // 文本逐帧刷新仅延长时长(位置不动)；离开 hover 目标不立刻消失, 按
    // 「弹出提示时长」定时消失。与 toast 通道独立(位置不用 toast 固定锚点)。
    std::string hoverTipText;
    // (#2893) 当前 hover 提示身份哈希（稳定 tipKey 或全文），语义同 toastTipHash
    uint64_t hoverTipHash = 0;
    double hoverTipHideTime = 0;
    float hoverTipX = 0, hoverTipY = 0;  // 弹出锚点(触发时鼠标位置, 拖动中实时更新)
    bool hoverTipHoverHold = false;      // 悬停面板内/拖动中挂起(定时到不消失)
    bool hoverTipDragging = false;       // 拖动中(WndProc按下沿置位, input_handler推进)
    float hoverTipGrabDX = 0, hoverTipGrabDY = 0;   // 按下点→锚点偏移(拖动不跳变)
    // (#2876) 会话抑制(防消失后同文本重弹闪烁): 悬停连续期间(uiTip 调用帧间隔
    // ≤3)本会话已显示过的文本; 定时消失后同文本不再弹, 鼠标离开目标(调用中断)
    // 会话结束, 再悬停重新弹。
    std::string hoverTipSessionText;
    int hoverTipLastCallFrame = -1000;   // 上次 showHoverTip 的 ImGui 帧号

    // 退出标志
    bool shouldExit = false;
    double startTime = 0; // 程序启动时间（用于保护期）
    bool exitArmed = false; // 保护期结束后生效
    bool lmbWasDown = false;

    // 插件全屏UI激活（如explorer浏览器）：阻止鼠标移出退出逻辑
    bool pluginFullscreenUI = false;

    // Deferred navigation (set by plugin thread, consumed by main loop)
    // Avoids blocking render thread with synchronous showImage during filmstrip click
    std::atomic<int> deferredNavigateDelta{0};
    // Deferred absolute navigation target (set by remove_file_from_list etc.)
    // -1 = no request, >=0 = show this absolute index. Takes priority over delta.
    std::atomic<int> deferredNavigateAbs{-1};
    // Del 只排队路径，主循环帧头再 stop/删文件/导航，避免按键回调里撞 mpv 渲染线程
    std::string pendingDeletePath;
    // 文件改名(F2/菜单): 对话框确认后排队, 主循环帧头 processPendingRename 消费
    std::string pendingRenamePath;   // 旧路径(绝对, UTF-8)
    std::string pendingRenameStem;   // 新文件名主干(不含扩展名)

    // 速退模式关闭（=驻留）：鼠标在图片区域外透传给桌面，不被新fcc进程杀死
    // 桌面背景模式（fcc_desktop_mode）：同样受保护，且不被音乐模式实例杀死
    bool residentMode = false;
    // 进入线框编辑前保存的驻留模式状态，退出时恢复
    bool savedResidentMode = false;

    // 用于纹理的图像源
    std::string currentSource;
    ImTextureID textureId = 0;
    // textureId 归属动画播放器（GIF/WebP/Cursor/FCP handler 创建的 viewer 独占纹理）。
    // 销毁/替换时必须走 dx11DestroyTexture/glDeleteTextures；
    // false = 纹理归 g_textureCache / renderVideoFrame(s_videoTex) 所有，
    // 动画 handler 禁止直接销毁（否则误杀缓存/视频流式纹理 → 切回后无画面）
    bool textureIsAnimOwned = false;

    // 尺寸已加载标志
    bool dimsLoaded = false;
    int currentNaturalW = 0;     // 原始图像宽度（降采样前）
    int currentNaturalH = 0;     // 原始图像高度（降采样前）
    int currentTexW = 0;          // 纹理实际宽度（降采样后）
    int currentTexH = 0;          // 纹理实际高度（降采样后）
    bool imageDownsampled = false; // 当前纹理是否被降采样
    bool firstFit = true; // 启动首图：100%或全屏适应
    bool embeddedDisplay = false; // 无参数启动：内嵌图片按配置宽度显示

    // 变更标志，触发重绘
    bool needsUpdate = true;
    // 粒子系统懒加载：无粒子的首图不初始化；按P或切到带粒子的图时再请求
    bool requestParticleInit = false;
    bool requestParticlePanel = false; // init完成后打开面板

    // 异步图像加载
    std::string pendingImagePath;   // 后台解码中的路径
    int pendingImageIdx = -1;       // 保留字段（不再使用，pending handler直接更新纹理）
    double pendingImageStartTime = 0; // 后台任务开始时间（超时回退用）
    unsigned int placeholderTexId = 0;  // 黑色占位纹理

    // 隐藏光标
    bool cursorHidden = false;
    double cursorHiddenTime = 0;

    // FPS 跟踪
    double fps = 0.0;
    double fpsMin = 0.0;   // 窗口内最差帧率 (1/最大帧间隔, 卡顿真实读数)
    double fpsUpdateTime = 0;
    int frameCount = 0;

    // 视频播放器（已移除——播放由MPV插件处理）
    // mediaInitialized: 标记插件video handle是否已init
    bool mediaInitialized = false;
    bool isVideo = false;
    bool isAnimatedGif = false;
    bool isMusic = false;  // 音乐播放模式

    // VR 视角（度, 渲染端 GPU shader 透视相机; 右键拖动更新, 换视频重置）
    float vrYaw = 0.0f;
    float vrPitch = 0.0f;

    // 内置 GIF 动画播放器（不依赖 mpv）
    GifPlayer gifPlayer;
    bool gifFrameDirty = false;  // GIF 帧已更新，需要重新上传纹理
    bool pendingGifLoad = false; // GIF 异步加载中
    std::string pendingGifPath;

    // 内置 Animated WebP 播放器
    WebpPlayer webpPlayer;
    bool webpFrameDirty = false;
    bool pendingWebpLoad = false;
    std::string pendingWebpPath;

    // 内置 Animated Cursor (.ani/.cur/.xcur) 播放器
    CursorPlayer cursorPlayer;
    bool cursorFrameDirty = false;
    bool pendingCursorLoad = false;
    std::string pendingCursorPath;

    // 内置 FCP 动画播放器 (.fcc 动画模式)
    FcpAnimPlayer fcpPlayer;
    bool fcpFrameDirty = false;
    bool pendingFcpLoad = false;
    std::string pendingFcpPath;

    // 内置 WebM(AV1) 动画播放器 (.webm AV1)
    WebmPlayer webmPlayer;
    bool webmFrameDirty = false;
    bool pendingWebmLoad = false;
    std::string pendingWebmPath;

    // 内置 FBX 模型播放器 (.fbx 3D模型/骨骼动画)
    FbxPlayer fbxPlayer;
    bool pendingFbxLoad = false;
    std::string pendingFbxPath;

    // fcp音频元数据播放状态(看图模式/编辑器预览模式自动播放)
    // fcpAudioActive=当前有fcp内嵌音频在媒体管线播放(空格键暂停/恢复)
    bool fcpAudioActive = false;
    bool fcpAudioPausedByUser = false;  // 用户主动暂停过(切图回来不自动恢复播)
    std::string fcpAudioPendingPath;    // mpv插件未就绪时的待播放路径(每帧重试)
    // fcp音频控制面板模式 — true=动画fcp(视频面板控制), false=非动画fcp(音乐面板控制)
    // 由tryAutoPlayFcpAudio按fcp动画状态置位; 面板显示判定用
    bool fcpAudioAnimMode = false;

    // 延迟视频初始化（等待MPV插件异步加载完成）
    bool pendingVideoInit = false;
    std::string pendingVideoPath;
    double pendingVideoStartTime = -1.0;
    bool pendingVideoIsVideo = false;
    bool pendingVideoIsGif = false;
    int videoVolume = 50;
    int mutedVolumeBackup = -1;  // 静音前的音量，取消静音时恢复
    bool videoFullscreen = false;       // 双击切换全屏视频（displayMode==1时为true）
    int displayMode = 0;               // 双击三态：0=当前尺寸, 1=全屏, 2=原始尺寸
    bool musicFullscreen = false;      // 音乐模式全屏标志（F键/菜单切换，双击不触发）
    // 按视频文件记住播放位置，切换时可续播
    std::unordered_map<std::string, double> videoPositions;
    double lastClickTime = 0;           // 双击检测用
    float savedScale = 1.0f;            // 全屏恢复时保存的状态
    float savedOffsetX = 0;
    float savedOffsetY = 0;

    void reset() {
        scale = 1.0f;
        targetScale = 1.0f;
        offsetX = 0;
        offsetY = 0;
        targetOffsetX = 0;
        targetOffsetY = 0;
        offsetAnimating = false;
        rotation = 0;
        flipH = false;
        isDragging = false;
        hasDragged = false;
        wheelMode = WheelMode::Zoom;
        zoomAnimating = false;
        dimsLoaded = false;
        currentNaturalW = 0;
        currentNaturalH = 0;
        currentTexW = 0;
        currentTexH = 0;
        imageDownsampled = false;
    }

    // (#3072①) 上次确定 base 时的屏幕尺寸 — 同图重复装载幂等判据之一
    float baseScreenW = 0, baseScreenH = 0;

    void calcBaseSize(int natW, int natH) {
        // (#3072①) 同图同屏重复装载幂等: quick→hi-res 升级二次收割时 firstFit 已消费,
        // 若再算会落到 fitMargin 分支 → DX 正式图比 WARP 先行图小一圈。displayMode!=0
        // (用户显式几何切换)与屏幕尺寸变化仍需重算。
        if (!firstFit && baseW > 0 && displayMode == 0 &&
            natW == currentNaturalW && natH == currentNaturalH &&
            (int)screenW == (int)baseScreenW && (int)screenH == (int)baseScreenH)
            return;
        if (firstFit) {
            // (#3072①) 原图尺寸未就绪(origW=0)不得消费 firstFit — 否则口径被空尺寸吃掉,
            // 真尺寸到货后只能走 fitMargin, 正式图小于 WARP 先行图
            if (natW <= 0 || natH <= 0) return;
            if (embeddedDisplay && g_config.embeddedDisplayWidth > 0) {
                // 无参数启动：按配置宽度等比缩放
                float ratio = (float)g_config.embeddedDisplayWidth / natW;
                baseW = (float)g_config.embeddedDisplayWidth;
                baseH = (float)natH * ratio;
            } else if (natW <= (int)screenW && natH <= (int)screenH) {
                // 启动首图：原始尺寸能放进屏幕则100%
                baseW = (float)natW;
                baseH = (float)natH;
            } else {
                // 否则全屏适应（无margin）
                float ratio = std::min(screenW / natW, screenH / natH);
                baseW = (float)natW * ratio;
                baseH = (float)natH * ratio;
            }
            firstFit = false;
            currentNaturalW = natW;
            currentNaturalH = natH;
            baseScreenW = screenW;
            baseScreenH = screenH;
            return;
        }
        float maxW = screenW * (1.0f - g_config.fitMargin * 2);
        float maxH = screenH * (1.0f - g_config.fitMargin * 2);
        float ratio = std::min(std::min(maxW / natW, maxH / natH), 1.0f);
        baseW = static_cast<float>(natW) * ratio;
        baseH = static_cast<float>(natH) * ratio;
        currentNaturalW = natW;
        currentNaturalH = natH;
        baseScreenW = screenW;
        baseScreenH = screenH;
    }

    // (#2957 #15079/#15082) 旋转后显示区域重fit: calcBaseSize按未旋转口径算
    // base, 90°/270°显示宽高互换后可能溢出裁切 → 缩到 fitMargin 可视区内。
    // 只缩不放(不打断用户放大态); 旋转绕画布中心, offset平移关系仍有效;
    // targetScale同步防缩放动画拉回。施加的系数记入 orientFitApplied, 换图时
    // clearOrientFit 还原 — 否则本图的溢出收缩会残留拖累后续图的显示尺寸。
    float orientFitApplied = 1.0f;
    void clearOrientFit() {
        if (orientFitApplied > 0.f && orientFitApplied != 1.0f) {
            scale /= orientFitApplied;
            targetScale = scale;
            needsUpdate = true;
            orientFitApplied = 1.0f;
        }
    }
    // rot90=显示是否为90°/270°(看图=v.isRotated90(); 编辑=viewer旋转+画布标记合成)
    void refitScaleForOrient(bool rot90) {
        if (baseW <= 0 || baseH <= 0) return;
        float dispW = rot90 ? baseH : baseW;
        float dispH = rot90 ? baseW : baseH;
        // (#3072①) 上限=屏幕(只裁真溢出): firstFit 口径本就是"全屏适应(无 margin)",
        // 这里再按 fitMargin 盒收缩会把 scale 压低 → DX 正式图小于 WARP 先行图;
        // fitMargin 只是换图 fit 的意图, 不是显示硬边界
        float maxW = screenW;
        float maxH = screenH;
        float scaleMax = std::min(maxW / dispW, maxH / dispH);
        if (scaleMax > 0.f && scale > scaleMax) {
            orientFitApplied *= scaleMax / scale;
            scale = scaleMax;
            targetScale = scale;
            needsUpdate = true;
        }
    }

    // 归一化旋转角度到 [0, 360)
    int normRotation() const { return ((rotation % 360) + 360) % 360; }
    // 翻转是否实际生效 — DX11走"翻转渲染完成的FB"(dx11FlipFrameH);
    // GL回退模式(非产品路径)无FB翻转管线, 恒false避免曲线单独镜像错乱
    bool flipHRendered() const { return flipH; }
    // 是否旋转了90°或270°（宽高互换）
    bool isRotated90() const { return (normRotation() % 180) == 90; }

    // 旋转感知的原始尺寸（90°/270°旋转时宽高互换）
    int effNatW() const { return isRotated90() ? currentNaturalH : currentNaturalW; }
    int effNatH() const { return isRotated90() ? currentNaturalW : currentNaturalH; }

    // 全屏适配：按旋转后尺寸算 ratio，但 baseW/baseH 保持未旋转维度
    void computeFullscreenSize(float& outBaseW, float& outBaseH) const {
        int eW = effNatW(), eH = effNatH();
        if (eW <= 0 || eH <= 0) return;
        float ratio = std::min(screenW / (float)eW, screenH / (float)eH);
        outBaseW = (float)currentNaturalW * ratio;
        outBaseH = (float)currentNaturalH * ratio;
    }

    // 原始尺寸(100%)：1 像素 = 1 屏幕像素，超屏不缩小（可拖拽查看）
    void computeOriginalSize(float& outBaseW, float& outBaseH) const {
        if (currentNaturalW <= 0 || currentNaturalH <= 0) return;
        outBaseW = (float)currentNaturalW;
        outBaseH = (float)currentNaturalH;
    }

    // 获取图像边界矩形（屏幕坐标，缩放/旋转前）
    void imageRect(float& x, float& y, float& w, float& h) const {
        w = baseW;
        h = baseH;
        x = (screenW - baseW) * 0.5f;
        y = (screenH - baseH) * 0.5f;
    }

    // 获取图像实际屏幕中心（3D 网格渲染中心）
    void imageCenter(float& cx, float& cy) const {
        cx = screenW * 0.5f + offsetX;
        cy = screenH * 0.5f + offsetY;
    }

    // 检查点是否在（缩放后的）图像区域内
    bool isPointOnImage(float px, float py) const {
        // (#2665) 就绪判定与display-gate mediaReady对齐: wid直通视频宿主无纹理
        // (textureId恒0), 用dimsLoaded(插件上报尺寸=就绪); 图片路径两者均成立
        if (!dimsLoaded && !textureId) return false;
        float cx, cy;
        imageCenter(cx, cy);
        float halfW = baseW * scale * 0.5f;
        float halfH = baseH * scale * 0.5f;
        if (isRotated90()) { std::swap(halfW, halfH); }
        return px >= cx - halfW && px <= cx + halfW &&
               py >= cy - halfH && py <= cy + halfH;
    }

    // 获取图像屏幕边界框（含阴影），用于区域回读
    void getImageScreenBounds(int& outX, int& outY, int& outW, int& outH, float shadowPx) const {
        float cx = screenW * 0.5f + offsetX;
        float cy = screenH * 0.5f + offsetY;
        float dispW = baseW * scale + shadowPx * 2.0f;
        float dispH = baseH * scale + shadowPx * 2.0f;
        if (isRotated90()) { std::swap(dispW, dispH); }
        outX = std::max(0, (int)(cx - dispW * 0.5f));
        outY = std::max(0, (int)(cy - dispH * 0.5f));
        outW = std::min((int)screenW - outX, (int)(dispW + 1));
        outH = std::min((int)screenH - outY, (int)(dispH + 1));
        if (outW <= 0 || outH <= 0) { outX=0; outY=0; outW=(int)screenW; outH=(int)screenH; }
    }

    // 任意角度旋转下图像的屏幕轴对齐包围盒（AABB）
    // 渲染管线对 quad 先缩放后旋转（buildImageMVP_FBO：T*R*S），
    // 旋转矩形四角 = 中心 ± (±halfW,±halfH) 旋转 rotation 后的坐标，
    // AABB 即四角点的 min/max。支持非90°任意角度（微调旋转/旋转动画中）。
    void displayQuadAABB(float& outX, float& outY, float& outW, float& outH) const {
        float cx = screenW * 0.5f + offsetX;
        float cy = screenH * 0.5f + offsetY;
        float hw = baseW * scale * 0.5f;
        float hh = baseH * scale * 0.5f;
        if (baseW <= 0 || baseH <= 0) { outX = 0; outY = 0; outW = 0; outH = 0; return; }
        // 等效角度归一化到 (-180, 180]（cos/sin 周期性，直接用原始弧度亦可）
        float rad = (float)normRotation() * 3.14159265358979f / 180.0f;
        float c = std::cos(rad), s = std::sin(rad);
        // 旋转后的半宽/半高（旋转矩形 AABB 公式）
        float ehw = std::abs(c) * hw + std::abs(s) * hh;
        float ehh = std::abs(s) * hw + std::abs(c) * hh;
        outX = cx - ehw;
        outY = cy - ehh;
        outW = ehw * 2.0f;
        outH = ehh * 2.0f;
    }

    void showToast(const std::string& text) {
        // (#2893) 单参转发: 时长默认/无色/全文身份(静态文本语义)
        showToast(text, g_config.toastDuration, kToastColDefault, nullptr);
    }
    void showToast(const std::string& text, double duration,
                   ImU32 color = kToastColDefault,   // 颜色参数
                   const char* tipKey = nullptr) {   // (#2893) 稳定身份键
        // (#14327) 全局禁用：不显示任何 toast 提示
        if (g_config.toastDisabled) return;
        // (#2893) 身份: tipKey 非空=稳定键哈希(动态文本类: 重载失败/已删除等
        // 拼接内容每次变化, 全文哈希导致「不再提示」屏蔽失效反复弹), 否则=全文
        // 哈希(静态文本语义不变)。登记/过滤/链接点击屏蔽三处共用同一身份。
        const uint64_t identity = tipKey
            ? tipTextHash(tipKey, strlen(tipKey))
            : tipTextHash(text.c_str(), text.size());
        // (#2860) 登记进「提示引导」已知清单（被屏蔽的也登记，供设置面板重新勾选
        // 启用）; 动态类显示文本=tipKey 源串（面板渲染时经 _() 翻译, 语言切换
        // 实时生效 #2893）
        tipKnownRegister(identity, tipKey ? tipKey : text.c_str(),
                         tipKey != nullptr);
        // (#2836) 已被用户「不再提示」屏蔽的 toast 不再弹出
        if (tipDismissed(identity)) return;
        toastText = text;
        toastTipHash = identity;   // renderer 链接登记/点击屏蔽共用此身份
        toastHideTime = currentTime + duration;
        toastHoverHold = false;   // (#2868) 新toast清残留挂起态
        // (#2868) 固定锚点优先(拖动过toast后所有提示在该位置弹出)
        toastX = g_config.toastAnchorValid ? g_config.toastAnchorX : (float)lastMouseX;
        toastY = g_config.toastAnchorValid ? g_config.toastAnchorY : (float)lastMouseY;
        toastColor = color;
        needsUpdate = true;
    }

    // (#2876) hover 提示(uiTip 统一入口, 实现=toast 面板)。独立于 toast 通道:
    // 弹出位置=hover 触发时鼠标位置(不用 toast 固定锚点), 拖动不写锚点配置。
    void showHoverTip(const std::string& text, const char* tipKey = nullptr) {
        // (#14327) 全局禁用：不显示任何提示引导
        if (g_config.toastDisabled) return;
        // (#2893) 身份: tipKey 稳定键哈希(动态文本)或全文哈希(静态文本),
        // 登记/过滤/链接点击屏蔽三处共用 — 语义同 showToast
        const uint64_t identity = tipKey
            ? tipTextHash(tipKey, strlen(tipKey))
            : tipTextHash(text.c_str(), text.size());
        // (#2860) 登记进「提示引导」已知清单（被屏蔽的也登记，供设置面板重新勾选
        // 启用）; 动态类显示文本=tipKey 源串（面板渲染时经 _() 翻译 #2893）
        tipKnownRegister(identity, tipKey ? tipKey : text.c_str(),
                         tipKey != nullptr);
        // (#2836) 已被用户「不再提示」屏蔽的 hover 提示不再弹出
        if (tipDismissed(identity)) return;
        // (#2876) 消失后同文本抑制(防闪烁): 定时消失后鼠标仍悬停目标、uiTip 逐帧
        // 再调用 → 若无抑制会当"新提示"再弹 → 弹了又消失 → 不断闪烁。
        // 抑制条件: 文本==本会话已显示过的文本(hoverTipSessionText)且调用连续
        // (帧间隔≤3, 即鼠标一直悬停); 调用中断>3 帧=鼠标离开过目标 → 会话结束,
        // 清会话文本 → 再次悬停同目标重新弹出(正常 hover 行为)。
        const int frame = ImGui::GetFrameCount();
        if (frame - hoverTipLastCallFrame > 3) hoverTipSessionText.clear();
        hoverTipLastCallFrame = frame;
        if (text == hoverTipSessionText) return;
        hoverTipSessionText = text;      // 会话首见文本(显示过即记, 含消失后)
        // 同文本已在显示(悬停期间逐帧调用): hideTime 一次性设定不刷新(风主令:
        // 弹出后按「弹出提示时长」定时消失, 悬停不动也到点消失), 位置不动。
        if (hoverTipText == text) return;
        hoverTipText = text;
        hoverTipHash = identity;   // renderer 链接登记/点击屏蔽共用此身份
        hoverTipHideTime = currentTime + g_config.toastDuration;
        hoverTipHoverHold = false;   // 新提示清残留挂起态
        hoverTipX = (float)lastMouseX;   // 弹出位置=hover 触发时鼠标位置
        hoverTipY = (float)lastMouseY;
        needsUpdate = true;
    }
    void hideHoverTip() {   // (#2876) 立即隐藏(「不再提示」点击等)
        hoverTipText.clear();
        hoverTipHideTime = 0;
        hoverTipHoverHold = false;
        needsUpdate = true;
        // (#2836) 同步失效「不再提示」链接命中区
        TipLinkRect inv;             // 默认 valid=false
        tipToastLinkRectSet(inv);
        tipToastCloseRectSet(TipCloseRect());   // (#2998) 红叉命中区同步失效
    }

    // 立即隐藏当前toast(如控制点悬浮提示被实际操作取代时, #2632)
    void hideToast() {
        toastText.clear();
        toastHideTime = 0;
        toastHoverHold = false;   // (#2868) 立即隐藏: 同步解除挂起(防过期清理被挽留)
        needsUpdate = true;
        // (#2836) 同步失效「不再提示」链接命中区（toast已隐藏，防幽灵命中）
        TipLinkRect inv;             // 默认 valid=false
        tipToastLinkRectSet(inv);
        tipToastCloseRectSet(TipCloseRect());   // (#2998) 红叉命中区同步失效
    }

    void showInfoBar() {
        // 音乐模式可通过配置关闭信息栏
        if (isMusic && !g_config.musicInfoBar) return;
        // (#2642) 低性能硬件(UPLW)缩放手势/拖动期间信息栏一律不显示
        // (冻结帧语义, 同拖动松手恢复): eval已关闭的在栏此处拦截一切再
        // 点亮(贴顶触发/缩放动画期强制显示/滚轮路径等全部入口), 停顿/
        // 松手后本函数恢复效力=信息栏按正常逻辑回归。
        extern bool dx11UplwBarChoked();
        if (dx11UplwBarChoked()) return;
        // 内嵌图片(embedded://fcc.jpg)虽然无EXIF，但信息栏应正常显示（图片模式）
        // (#15140) 仅状态翻转(隐藏→显示)才置needsUpdate: 已可见时本调用只
        // 刷新隐藏定时器, 画面零变化 — 旧版无条件置位被编辑器模式每帧
        // showInfoBar(renderer.cpp"信息栏持续显示")触发成 needsUpdate 恒
        // true 渲染自锁(静置期 147fps 无法降频根因)。
        if (!infoBarVisible) {
            infoBarVisible = true;
            needsUpdate = true;
        }
        infoBarHideTime = currentTime + g_config.infoBarDurationMs / 1000.0;
    }
};

extern ViewerState g_viewer;

// (#2957 #15089) 图片显示区域AABB — 单一权威口径(屏幕像素, 左上原点, 未clamp屏内)。
// 编辑器激活: 画布屏幕rect(含文档画布旋转/翻转标记 + 编辑视图变换);
// 看图态: viewer旋转包围盒。所有"显示区域"消费者共用 — F11截屏/录屏/缩略图裁切
// (capture_recorder)、viewer.imgRect(env)、窗口区域与命中区(platform_win32)、
// 面板吸附(panel_snap)。各处重复公式只读 v.rotation, 而编辑态标记在
// ctx.canvasRot(v.rotation 恒0) → 旋转文档按未旋转矩形裁切 = 画面/截图残缺。
// 定义在 renderer.cpp(需 editor.h)。false=无有效尺寸(未加载图片)。
bool viewerImageAreaScreen(float& l, float& t, float& r, float& b);

// 文件对话框初始目录 — 当前查看/编辑图片所在目录
// 编辑模式优先编辑对象路径(editorCtx().sourceImagePath), 否则看图当前图片。
// 返回UTF-8目录路径(带尾分隔符去除; 空=未知→对话框用系统默认)。
// 对话框常在独立线程打开, 调用方应在主线程先取得快照(本函数读全局状态)。
std::string fileDialogInitialDir();
