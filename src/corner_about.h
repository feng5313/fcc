#pragma once
// ============================================================================
// corner_about.h — 看图模式图片左下角「风吹吹 + 版本号」关于徽标 (#3078 #15550)
//
// 鼠标移入图片内容矩形左下角触发区(徽标外扩 kZonePad) → 显示应用名+版本号
// (文案/配色与顶部信息栏 #10882 同源: zh_CN=风吹吹 / 其他=FCC, 蓝色小一号版本);
// 点击 → 设置窗口「关于」标签页。鼠标离开自动淡出隐藏。
//
// 常态显示(#15557 风主令): 无文件参数启动(内嵌 fcc.jpg)/安装程序版/分享程序
// 三种场景按钮常驻显示(不依赖悬停); 左下角有提示时自动隐藏, 提示消失后恢复。
//
// 同位让位: busy 忙碌提示(#2103 热重载/编译/加载…)与看门狗卡死提示(#9707)
// 占用同一角落时徽标不显示(提示优先, 鼠标离开后提示照常恢复)。
// 底部媒体控制面板(#15870 风主令: 音乐/动画[内置动画复用视频面板]/视频)显示
// 期间徽标让位不显示(与光标位置无关, 防遮挡面板), 面板淡出后自动恢复。
//
// 帧唤醒: 静止场景主循环跳过渲染(脏标志门), 悬停检测必须走输入路径
// updateHover(同图片右上角按钮 imgCornerHovered 语义); 淡出由 tickFade 续帧。
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "imgui.h"  // ImDrawList/ImU32 — 三处「风吹吹+版本」统一式样绘制入口(#15559)

namespace cornerabout {

struct HitRect { float x1 = 0, y1 = 0, x2 = 0, y2 = 0; bool valid = false; };

/// 应用名/版本号文案(同信息栏 #10882: zh_CN=风吹吹 / 其他=FCC, FCC_VERSION_STR)。
const char* appName();
const char* version();

/// 悬浮特效(#15559 #3441): 进入悬浮沿在8种特效中均匀随机选一, 悬浮期保持。
/// Rainbow=逐字换色流动 / Wave=逐字垂直起伏 / Blink=逐字错相闪烁 / Jump=逐字跳跃 /
/// Shake=伪随机抖动 / ScaleWave=逐字小幅缩放波浪 / Queue=逐字排队(右入左出淡入淡出) / Twinkle=随机星闪。
enum class HoverEff : unsigned char { None = 0, Rainbow, Wave, Blink, Jump, Shake,
                                     ScaleWave, Queue, Twinkle };
constexpr int kHoverEffCount = 8;   // 可选特效数(枚举值1..kHoverEffCount)

/// 调用点身份 — 各自独立保持本次悬浮的随机特效选择。
enum Slot : int { kSlotCorner = 0, kSlotMusic = 1, kSlotVideo = 2, kSlotSettings = 3,
                  kSlotInfoBar = 4, kSlotCount = 5 };

/// 进入悬浮沿随机选特效(悬浮期保持, 离开复位) — 自排版调用点(设置「关于」页)复用。
HoverEff hoverEff(int slot, bool hovering);

/// 单段文字统一式样绘制(#15561): bold=粗体(偏移1px重绘, 同信息栏); eff=悬浮动态特效;
/// 返回绘制结束 x。y=顶对齐坐标; baseCol 为无特效时的字色; effT=进入沿本地秒(Queue零点)。
float drawTextRun(ImDrawList* dl, double t, double effT, float x, float y, float px, const char* s,
                  ImU32 baseCol, float alpha, bool bold, HoverEff eff, int& idx);

/// 「风吹吹 + 版本号」统一式样绘制: 应用名绿(80,220,80)粗体 + 版本号蓝(80,160,255)
/// 小一号垂直居中; hovering 时呈现随机选定特效的动态效果。
/// x,y=应用名左上角; namePx/verPx=字号; alpha=整体不透明度(0..1); 返回绘制结束 x。
float drawNameVersion(ImDrawList* dl, double t, float x, float y, float namePx, float verPx,
                      float alpha, bool hovering, int slot);

/// 应用名行高(字号 namePx) — 调用点垂直居中口径与 drawNameVersion 一致。
float nameLineHeight(float namePx);

/// 输入路径每帧调用: 刷新悬停态(uiBlocked=光标落在任意 UI 面板窗口上)。
/// 返回鼠标是否在触发区内(调用方据此置 needsUpdate 唤醒渲染)。
bool updateHover(const POINT& cursor, bool uiBlocked);

/// 渲染帧逻辑每帧调用: 推进淡入/淡出(动画未完成期间持续置 needsUpdate)。
void tickFade();

/// renderer 调用: 悬停期在图片内容矩形左下角绘制徽标并发布命中矩形。
void draw();

/// 命中矩形 — 仅徽标实际绘制的那一帧有效(与显示像素严格一致)。
const HitRect& hitRect();

}  // namespace cornerabout
