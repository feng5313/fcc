#pragma once
// ============================================================================
// share_program.h — 制作/运行分享程序 (#2410)
// ----------------------------------------------------------------------------
// 分享程序 = 安装程序(selfinst 尾部文件表闭包) + 尾部 "share/" 条目挂载的
// 当前媒体(图片/音乐)与 .fcc.json 特效数据:
//   share/manifest.json   {"format":1,"type":"image"|"music","media":名,
//                          "bgm":名?, "cover":名?}
//   share/media.fcc.json  原 sidecar({dir}/.fcc_cache/{名}.fcc.json)原文(可选)
//   share/<media>         图片或音乐文件本体(保留原文件名)
//   share/<bgm>           图片模式背景音乐(可选, 原文件名)
//   share/<cover>         音乐模式目录封面(可选, 原文件名; 内嵌封面自动提取)
//
// 运行(安装版+无参数+尾部含 share/manifest.json): startupDetect() 幂等提取到
// %TEMP%\fcc_share\<数据指纹>\ 并重定向启动媒体 → 图片/音乐+特效照常加载;
// 图片模式 bgm 的 settings.bgmPath 在提取时重写为提取目录本地绝对路径;
// 音乐模式需要 mpv 插件与 libmpv-2.dll(缺失时本次按演示图启动, 后台
// 下载完成后自动重启自身恢复播放)。
// ============================================================================
#include <string>

namespace shareprog {

// 安装版启动早期(main_dx11, 参数解析后): 检测尾部 share 数据并提取。
// 返回空串=非分享程序/数据非法/本次不重定向(libmpv 下载中按演示图启动);
// 否则返回媒体绝对路径(UTF-8, 正斜杠), 并置 selfinst::g_shareMode/g_shareMusic。
std::string startupDetect();

// 当前媒体是否可制作分享(右键菜单显示/快捷键响应共用判定):
// 视频模式(isVideo 且非音乐)、3D 模型查看(fbx/glb/gltf 加载中/已加载)、
// 内嵌出厂图(embedded:///#)与照片编辑器内均不可分享。
bool menuAvailable();

// 异步制作分享程序(主线程调用): 主线程快照当前媒体/bgm/封面/sidecar →
// 工作线程 另存为对话框 → 读文件 → selfinst::makeInstaller(extra=share/*
// 条目) → 结果经 tick() toast。进行中重复调用被忽略。
void makeAsync();

// 每帧消费(主线程, settingsTick 内调用): 制作进度/结果状态行、音乐组件
// (libmpv)下载进度、下载完成后自动重启分享程序。
void tick();

// (#11330风主令) 左下角状态行文本(busy_indicator 第1类消费, 替代toast):
// 制作进度("正在制作分享程序... N%")/结果("分享程序已生成: ..."等)、
// libmpv 下载进度。结果类文本限时自动消失; 返回空串=当前无状态。
std::string statusText();

// (#11319) 分享特效生成在飞计数(粒子init/布料warmup 冷缓存编译期):
// busy_indicator 第1类"正在生成特效..."数据源。Begin/End 配对(跨线程)。
void fxGenBegin();
void fxGenEnd();
bool fxGenerating();

}  // namespace shareprog
