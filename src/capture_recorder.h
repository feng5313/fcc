// ============================================================================
// capture_recorder.h — 截屏录屏宿主门面 (#2304)
//
// 懒加载 fcc_videoenc_plugin.dll(仅硬件编码 H.264/HEVC, 无软件回退):
//   截图 — 视频模式沿用 input_handler::saveVideoFrame(原截帧), 非视频模式
//          本模块抓取图片显示区域(env viewer.imgRect 同源, #2304 风主指示)。
//   录屏 — 主循环 Present 前完整帧时点按配置帧率回读全屏并裁剪图片显示区域
//          提交插件编码(MP4+AAC); 区域尺寸随缩放变化, 插件缩放回开始锁定
//          基准(#10869)。"包含UI"勾选决定回读源(不含UI=sceneTex / 含UI=ImGui落地的RT),
//          "全屏"勾选决定截屏录屏FB=全屏或图片区域(#10879)。
//   面板 — 状态在本模块, 渲染实现在 capture_panel.cpp(B3)。
//
// 线程契约(#2304 B0 实测):
//   create/submit/面板/开关 = 主线程(宿主为 STA, 已初始化 COM — 调用线程
//   未初始化 COM 时 MF 对象调用会 AV); FB 尺寸录制期间可变, 按当前尺寸如实
//   提交, 由插件回缩放至开始录制时锁定的分辨率(#10869)。
//   stop_session 阻塞(排空+封装~秒级) → 后台线程执行(该线程自初始化 COM),
//   完成后主线程 tickPoll() toast 结果, 避免 UI 冻结。
// ============================================================================
#pragma once
#include <cstdint>
#include <string>

namespace capture {

// 懒加载插件; false=插件缺失/ABI 不符 → 录屏不可用(截图不受影响)
bool pluginAvailable();

// 硬件编码器探测(面板显示/录制前预检): 0=H.264 1=HEVC
bool hwAvailable(int codec);
std::string hwEncoderName(int codec);   // 无硬件编码器返回空串

// ── 截图: 非视频模式截取渲染 FB(视频模式由 dispatchUIAction 走原截帧) ──
// 请求入口(仅置位+唤醒渲染); 实际回读延迟到 tickRecording 同一 Present 前
// 完整帧时点执行(含UI回读契约, #10881)。isScreenshotPending 供 rpc 等待。
void screenshotFB();
bool isScreenshotPending();

// ── 缩略图 GPU 采集(#13677) ──
// 调光调色/滤镜/美颜(sidecar)、粒子、线框 overlay 只存在于 GPU 合成帧，CPU 解码
// 缩略图看不到。特效持久化(面板 saveToJson / saveAdjustDataForPath)后调用本请求，
// 在 Present 前完整帧时点按当前画面回读→裁剪图片区→缩到 ≤256 → 写 .fcc_cache jpg。
// "正在看这张图"之外(编辑器模式/其他图/视频)回退：删缓存 + 交预览线程异步重建。
void requestThumbnailUpdate(const std::string& pathUtf8, bool force = false);
bool isThumbnailCapturePending();

// 序16: 注册本域唤醒源（采集防抖期/回读挂起须醒着）— 主循环进帧前调用一次。
void captureRegisterWakeSources();

// ── 录屏状态机(菜单/F8/dispatchUIAction/远程 action 统一入口) ──
bool isRecording();
bool isStopping();  // 后台收尾中(面板据此锁定配置)
void startRecording();    // 已录制则忽略
void stopRecording();     // 未录制则忽略; 收尾在后台线程执行
void toggleRecording();   // 未录制→开始; 录制中→结束
double recordingElapsedSec();
long long recordingFrames();

// 主循环每帧调用(doRender 分支内, Present 之前的完整帧时点):
// 到帧率网格点则回读+提交; 达最大时长自动停止(#10865)
void tickRecording();

// 主循环调用: 后台收尾完成后取回结果并 toast
void tickPoll();

// ── 面板(#10865 追加项: 目录/格式/质量/分辨率/帧率/编码/录制UI/最大时长/音频)
bool isPanelOpen();
void togglePanel();
void renderPanel();       // 实现在 capture_panel.cpp; 每帧调用(指示器独立绘制)

// ── 状态/路径查询(rpc/自动化; 均主线程调用) ──
std::string defaultSaveDir();        // 默认保存目录(用户图片目录)
std::string lastScreenshotPath();    // 最近一次截图输出路径(空=无)
void noteLastShotPath(const std::string& utf8);  // 记录(视频截帧共用)

// 退出时若仍在录制: 同步收尾(进程要走了, 不再走后台线程)
void shutdownIfRecording();

}  // namespace capture
