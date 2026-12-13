#pragma once
// ============================================================================
// fcc — 渲染管线：MVP 构建、3D 网格渲染、ImGui 帧
// ============================================================================

#include "render_backend.h"

#include <atomic>


/// 构建用于 FBO 空间的图像渲染正交 MVP 矩阵
/// (左右翻转不经此函数 — 翻转渲染完成的FB, 见 dx11FlipFrameH)
void buildImageMVP_FBO(render::Mat4& mvp, float baseW, float baseH,
                       float scale, float rotDeg, float offX, float offY,
                       float fboW, float fboH, float shadowPx);

/// 使用 3D 网格着色器渲染当前图像（在 ImGui::Render 之前调用）
// (#2847) 返回true=本帧确有可见内容(图片/编辑场景/退出交接)绘制, 可Present
bool renderImage3D_Dynamic(int winX, int winY, int fboW, int fboH);

/// 每帧更新: 时间、缩放/旋转动画、FPS（不含 ImGui）
void updateViewerFrameLogic();

/// (#2957) 重置看图模式 .fcc 画布旋转/翻转标记评估状态(下次
/// updateViewerFrameLogic 重新评估): 编辑器进入时清零 v.rotation 后调用 —
/// 退出编辑器后文档标记重新并入(方向不丢), 账目剥离弃用改权威源重算。
void viewerResetCanvasOrientEval();

/// 渲染 ImGui 帧：图像交互区域、信息栏、提示文字、控制面板
/// 高帧率下可由主循环降频调用（交互时仍应每帧调用）
void renderFrame();

/// 是否重建 ImGui（与显示帧解耦）。默认上限 120fps，且不超过主循环 FPS。
bool shouldRebuildImGui(double now, double minIntervalSec = 1.0 / 120.0);

/// 信息栏右上角"退出"按钮的屏幕矩形（仅当信息栏可见时有效）。
/// 由 renderFrame() 写入，由 input_handler.cpp 在鼠标点击时读取。
/// 字段：x1,y1,x2,y2；valid 表示本帧是否实际渲染了按钮。
struct InfoBarCloseBtnRect { float x1=0, y1=0, x2=0, y2=0; bool valid=false; };
extern InfoBarCloseBtnRect g_infoBarCloseBtn;

/// 信息栏右上角"最小化"按钮的屏幕矩形
struct InfoBarMinBtnRect { float x1=0, y1=0, x2=0, y2=0; bool valid=false; };
extern InfoBarMinBtnRect g_infoBarMinBtn;

/// 信息栏可点击文字区域（滚轮模式、速退模式）
struct InfoBarClickRect { float x1=0, y1=0, x2=0, y2=0; bool valid=false; };
extern InfoBarClickRect g_infoBarWheelModeBtn;   // 滚轮模式文字
extern InfoBarClickRect g_infoBarHideBtn;        // 隐藏开关文字（顶置左侧）
extern InfoBarClickRect g_infoBarTopMostBtn;     // 顶置开关文字（滚轮模式右侧）
extern InfoBarClickRect g_infoBarResidentBtn;    // 速退模式文字
extern InfoBarClickRect g_infoBarFpsBtn;         // FPS 文字（可点击切换模式）
extern InfoBarClickRect g_infoBarFxBtn;          // 特效级别文字（FPS左侧）
extern InfoBarClickRect g_infoBarMultiInstBtn;   // 多实例开关（速退模式右侧）
extern InfoBarClickRect g_infoBarAboutBtn;       // #10882: 应用名+版本号 → 关于页
/// 信息栏文件名左侧导航三按钮（左切换/播放暂停/右切换，样式参照音乐控制面板）
/// 播放/暂停按钮：媒体模式=播放暂停；图片模式=幻灯片开关
extern InfoBarClickRect g_infoBarPrevBtn;        // 左切换（上一张）
extern InfoBarClickRect g_infoBarPlayBtn;        // 播放/暂停（媒体||幻灯片）
extern InfoBarClickRect g_infoBarNextBtn;        // 右切换（下一张）

/// 图片区域右上角"最小化/关闭"按钮的屏幕矩形（鼠标悬浮显示时有效）。
/// 由 renderFrame() 写入，由 input_handler.cpp 在鼠标点击时读取。
struct ImgCornerBtnRect { float x1=0, y1=0, x2=0, y2=0; bool valid=false; };
extern ImgCornerBtnRect g_imgCornerMinBtn;
extern ImgCornerBtnRect g_imgCornerCloseBtn;

/// Toast 提示框的屏幕矩形（显示期间有效）。
/// 由 renderFrame() 按实测文本尺寸(CalcTextSize)+屏幕钳制写入最终矩形，
/// 由 updateWindowHitRegion 并入窗口可见区域 — Toast 落在图片/面板之外
/// 时不再因估算矩形过小而被窗口裁剪截断。
extern InfoBarClickRect g_toastRect;

/// (#2876) hover 提示面板(toast 同款实现)的屏幕矩形（显示期间有效）。
/// 语义同 g_toastRect：renderFrame() 写入实测矩形，updateWindowHitRegion
/// 并入窗口可见区域，WndProc/input_handler 据此命中拖动。
extern InfoBarClickRect g_hoverTipRect;

/// 图片区域右上角按钮几何（renderer/input_handler 共用，保证触发区一致）
struct ImgCornerBtnGeom {
    float zoneX1=0, zoneY1=0, zoneX2=0, zoneY2=0; // 悬停触发区（按钮条+外扩边距）
    float btnSize=24.0f;                          // 按钮边长（小图自适应缩小）
    float stripR=0, stripT=0;                     // 按钮条右缘/顶缘（屏幕坐标，已钳制）
    bool available=false;                         // 已加载图片且非编辑器/桌面壁纸模式
};
/// 计算图片右上角按钮几何（旋转感知 AABB，钳制到屏幕内）
ImgCornerBtnGeom computeImgCornerBtnGeom();
/// 鼠标当前是否处于图片右上角按钮触发区（信息栏可见/顶部悬停条不算）
bool imgCornerHovered();
/// (#2678) 右上角按钮悬浮淡入/淡出动画进行中(静态场景签名门查询)。
bool imgCornerFadeAnimating();

/// 渲染视频帧到 GL 纹理（管理暂存/显示纹理交换）
void renderVideoFrame();

/// 释放 renderVideoFrame 持有的视频显示纹理（切离视频到动画/图片时
/// 由 showImage 调用）。否则视频纹理被动画纹理覆盖引用后永久泄漏，
/// 且切回视频时 s_videoTexSource 未变导致复用死纹理（无画面）。
void releaseVideoDisplayTexture();

/// (#3405) 切换文档时从内存销毁看图侧矢量帧动画上下文（s_vfa 层集/轨道
/// 表 + svganim 时钟/帧表/active），由 showImage 调用：动画面板判定立即
/// 失效（面板关闭），旧帧画面不残留；同文档重载必走键变重建恢复全新状态。
void clearVectorFrameAnim();

/// 获取最近一次成功解码的视频/GIF SW 帧（RGBA），用于截帧/桌面背景。
/// 不依赖 renderToSW 的“未消费新帧”语义，暂停时也可取到最后一帧。
bool getLastVideoSWFrame(const uint8_t** outPixels, int* outW, int* outH);

// (#2654) 视频帧消费门 — consumeVideoFrameFlag(): 本次主循环迭代是否消费到
// 新视频/动图帧(取后即清); videoPacingGateActive(): 播放中且最近有新帧到达
// 的"节拍门"生效期。两者用于让无新帧的迭代不 Present, 消除超速重复Present
// 把未上屏的解码帧丢弃(实测 presented=61/s 而 shown=58~59/s 的不满帧率来源)。
bool consumeVideoFrameFlag();
bool videoPacingGateActive();

// renderer 模块拥有的全局变量
// g_backend 在 render_backend.h，由所有渲染消费者共享
extern render::MeshHandle g_mesh;
// #9621: 视频首帧已上屏信号（renderVideoFrame 首帧上传点置位，进程 lifetime
// 恒 true）— main_dx11 粒子worker启动让路用：视频模式下粒子GL等首帧再开跑，
// 避免视频rc(lite-GL+GL探测)/mpv装载与粒子GL链在NV驱动锁上串行互踢。
extern std::atomic<bool> g_videoFirstFrameShown;
// DX11 模式：没有 GLFW 窗口
