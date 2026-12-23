#pragma once
// ============================================================================
// fcc — 图像显示操作：导航、缩放、旋转
// ============================================================================
#include <string>
#include "fcp_format.h"   // FcpMetadataItem(帧音频条目)

/// 显示指定索引的图像（处理视频、静态图、异步加载、预加载触发）
void showImage(int idx);

/// 尝试完成延迟的视频初始化（MPV插件异步加载完成后调用，每帧调用一次）
void tryCompletePendingVideo();

/// (#2431) 启动媒体先行预热 — 首文件是音乐/视频时: main极早期(argv扫描后)
/// 即kick本线程(不等主线程后续启动段), 内部自等插件就绪+守恒点放行:
/// mpv init+loadfile(暂停态)+SW rc软解首帧全程不等设备, 设备就绪后
/// showImage→tryPromote 命中活跃槽同文件秒切起播。
void bootMediaWarmup(const std::string& path, double startTime);
/// (#2431) 守恒点登记 — main早期登记放行事件与允许标志; 原先行判定点
/// (壁纸/嵌入/设备已建等守卫评估后) SetEvent 放行, 拒绝时线程静默退出。
void bootMediaWarmupSetGate(void* gateEvent, const bool* allowFlag);

/// (#3423/#3452/#3494) 启动期视频提前起播 — DX11段(等设备)之前、预热 gate
/// 放行之前主线程调用一次: media::init(幂等) + 直接 loadFile 起播。
/// 直通模式vid窗由mpv插件线程独立渲染(DComp合成), 视频画面不依赖主D3D
/// 设备; mpv 装载/vo 初始化与宿主设备创建并行, 预热线程见标志让位。
/// 返回false(插件未就绪/装载失败)=主流程 showImage 常规路径照常兜底, 无副作用。
bool earlyPromoteBootVideo(const std::string& path);

/// (#3742) 邻居视频预读补触发 — 列表异步扫描/排序结果刚应用(pollAsyncSort)而当前项
/// 为视频/音乐时调用: showImage 可能早于列表就绪执行, 其尾部的 prefetchNeighborMedia
/// 因列表空而落空, 此处补一次。内部条件不足(非媒体/首图未就位/列表<=1)时静默返回。
void prefetchVideoNeighbors();

/// 排队删除当前文件（Del/菜单）；由 processPendingDelete 在帧头执行
void requestDeleteCurrentFile();
/// 消费 pendingDeletePath：releasePath → 回收站 → removeAt → deferredNavigateAbs
void processPendingDelete();

// ============================================================================
// 文件操作（右键菜单"文件操作"二级菜单与快捷键共用入口）
// ============================================================================
/// 复制当前文件到剪贴板(HDROP+路径文本) — 菜单/快捷键 copy_file; 含toast
void copyCurrentFileToClipboard();
/// 剪切当前文件(Preferred DropEffect=移动, 资源管理器粘贴=移动) — cut_file
void cutCurrentFileToClipboard();
/// 复制当前文件路径文本到剪贴板 — copy_file_path
void copyCurrentFilePathToClipboard();
/// 资源管理器中打开并选中当前文件 — open_file_location
/// force=false(热键路径)时若元数据文本编辑面板持有键盘焦点则让路(#15445:
/// Ctrl+F 归面板查找); 右键菜单点击传 force=true(明确意图)。
void openCurrentFileLocation(bool force = false);
/// 消费 pendingRenamePath/Stem(重命名对话框确认后排队):
/// releasePath → 磁盘改名 → .fcc_cache sidecar迁移 → 列表/缓存键更新 → 重载
void processPendingRename();

/// 导航到上一张/下一张图像（循环环绕）
void showImageSkipSmall(int direction);

/// 跳到第一张 / 最后一张
void showImageFirst();
void showImageLast();

/// 按列表长度的 1/10 跳转（direction: -1 往前 / +1 往后；到端点停止不环绕）
void showImagePage(int direction);

/// 音乐模式下切换封面图片（右键菜单调用）
/// 非音乐模式或无封面时无操作
void navigateMusicCover(int direction);

/// 音乐模式下根据封面类型同步 overlay key（封面加载完成后调用）
/// DIRECTORY_FILE 封面使用图片实际路径，与图片模式共享线框数据
void syncMusicOverlayKey();

// 缩放操作
void smoothZoomTo(float newTarget);
void applyZoomFactor(float factor);
void zoomAtMouse(float factor, double mouseX, double mouseY);
void getZoomAnchor(double& outX, double& outY);

/// 原始尺寸显示(100%缩放, 1像素=1屏幕像素, 超屏不缩小; displayMode→2)
/// 右键菜单"图片显示"子菜单与 original_size 快捷键(默认Y)共用入口
void showOriginalSize();

/// 全屏显示模式三态循环：当前尺寸(0) → 全屏(1) → 原始尺寸(2) → 当前尺寸(0)
/// F键(toggle_fullscreen)与右键菜单"切换全屏"共用入口。
/// 音乐模式：baseW/baseH 直接落位到每帧宽度自愈的目标(musicCoverTargetWidth)，
/// 全屏/原始尺寸居中(offset归零)，恢复模式回到保存的缩放与位置。
void cycleDisplayMode();

/// 音乐模式封面目标显示宽度（displayMode 感知，各封面尺寸自愈点共用：
/// main_dx11.cpp syncDisplayOverrideToViewer/covAnimAdoptFrame、
/// renderer.cpp applyMusicCoverSize）：
/// displayMode==2 原始尺寸: 1:1 像素（texW，可超屏）
/// displayMode==1 全屏: 等比适配屏幕（contain，旋转由渲染MVP处理）
/// displayMode==0: 配置宽度 musicCoverDisplayWidth()（受屏宽上限约束）
float musicCoverTargetWidth(int texW, int texH);

/// 切换滚轮模式（缩放↔切图）
void toggleWheelMode();

/// (#2665风主令) 硬件直通开/关 — 右键菜单「视频控制」最后一项与键位action
/// toggle_hw_direct 共用内核: config下发插件(initBegin裁定wid嵌入)+保位置重载
void toggleHardwareDirect();

/// 退出全屏/原始尺寸模式，切换到"当前尺寸"模式（displayMode→0）
/// 保存当前位置和缩放作为恢复点。在拖拽/缩放交互时调用。
void breakDisplayMode();

// 旋转操作
void smoothRotateTo(float newRot);
void rotateBy90(float delta);
void rotateBy(float delta);  // 任意角度旋转（不做90度snap）

/// 左右翻转切换 — 图片/动画/视频显示级水平镜像,
/// 持久化到 .fcc_cache/<名>.fcc.json 的 "flipH"; 编辑器模式忽略(看图显示概念)
void toggleFlipH();

// ============================================================================
// 图片隐藏开关（看图/音乐模式）— 菜单/信息栏/右上角按钮/快捷键共用内核
// ============================================================================
/// 看图/音乐模式判定 — 图片类内容显示上下文(静态图/内置动画/音乐封面);
/// 排除编辑器、mpv视频、3D模型查看器、桌面壁纸(图片即壁纸不可隐藏)
bool imageDisplayModeActive();
/// 设置图片隐藏状态: 隐藏图片与阴影, 信息栏保留作恢复入口;
/// 本图"设置"覆盖(settingsActive)存在时同步写回并持久化(同图片参数窗口勾选框);
/// 隐藏时关闭设置类窗口(渲染被跳过, 防自动恢复抵消)。与当前态相同则无操作
void setImageHidden(bool to);
/// 隐藏/显示切换 — 右键菜单"图片显示→隐藏"与 toggle_image_hidden 快捷键(默认H)共用入口
void toggleImageHidden();

// ============================================================================
// fcp音频元数据自动播放
// ============================================================================
/// 尝试自动播放.fcc内嵌音频元数据(看图模式/编辑器预览模式显示fcp后调用)
/// fcp无音频条目/非fcp/无mpv插件时静默返回false
bool imageOpsTryAutoPlayFcpAudio(const std::string& fcpPath);
/// 停止fcp音频播放并清理临时文件(切图/退出预览/退出程序时调用)
void imageOpsStopFcpAudio();
/// fcp音频播放中→空格键暂停/恢复(返回true=已处理)
bool imageOpsToggleFcpAudioPause();
/// 主循环每帧调用: mpv插件就绪后重试挂起的fcp音频自动播放
void imageOpsPollFcpAudio();
/// 播放动画帧级音频条目(帧切换换曲; 不循环, 下一帧条目接替)
bool imageOpsPlayFrameAudio(const fcp::FcpMetadataItem& audio);
/// 空格键暂停/恢复内置动画(GIF/WebP/ANI看图模式; 返回true=已处理)
bool imageOpsToggleAnimPause();
