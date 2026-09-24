#pragma once
// ============================================================================
// hot_reload_error.h — #8986(风主) 热重载报错独立窗口
//
// 需求: 热重载报错弹独立imgui**只读文本框**窗口(鼠标可框选复制) — 贴图片
// 左侧显示(参考性能面板布局: 独立可拖拽/可缩放窗口, 弹出时定位), 带清除/
// 关闭按钮。多次报错**追加到文本框尾部不覆盖**(仅"清除"按钮清空), 内容
// 超出自动滚动条, 追加时自动滚到底部, 全UI支持i18n。
//
// 放置独立共享TU(区别于hot_reload.cpp仅DX11编译): renderer.cpp/main_dx11.cpp/
// fcc_rpc.cpp 在GL/DX11两套构建均链接本模块。
//
// 报错来源:
//   - shader组后台编译失败 (hot_reload.cpp cycleDone)
//   - extensions lua重跑pcall错误 (extScan生成代码 → fcc.rpc('ui','reload_error'))
//   - debug-server 直发: HTTP POST /reload_error (body=错误文本或JSON) /
//     POST /rpc/ui/reload_error (自动化测试/人工触发, #2027)
// ============================================================================
#include <string>

namespace hotreload {

/// 任意线程: 报错追加到窗口文本框尾部(不覆盖)。title=来源标签(文件名等,
/// 调用方负责i18n), text=完整错误多行文本。窗口关闭时重新弹出并定位图片
/// 左侧; 已打开时仅追加+滚动到底部。线程安全(mutex保护状态; 唤醒渲染经
/// mainThreadPost)。
void reportError(const std::string& title, const std::string& text);

/// #1958(风主"热重载成功且报错窗口开着要报告成功"): 状态报告追加 — 仅
/// 窗口**已打开**时追加(成功不主动弹窗: 无失败历史时弹出=打扰), 关闭状态
/// 静默丢弃。返回是否实际追加(测试/诊断用)。线程安全。
bool reportInfo(const std::string& title, const std::string& text);

/// 主线程每帧调用(renderer.cpp 设置类窗口块): 渲染报错窗口。
void renderErrorWindow();

/// 窗口是否打开(主循环休眠门控 uiActive 判定用)。
bool isErrorWindowOpen();

/// #9078(风主): 屏幕坐标是否在报错窗口矩形内。主线程调用(processMouse
/// 在渲染前执行, 读上一帧渲染记录的rect, 与popup/插件窗口rect检查同时效);
/// 窗口未开/未渲染过返回false。用于"仅鼠标在窗口内抑制图片交互"。
bool isPointOnWindow(float x, float y);

/// #9097(风主): 报错窗口是否处于激活态 — ImGui焦点窗口为本窗或其子窗
/// (点击文本框/按钮/标题栏、滚轮滚动产生), 或本窗右键菜单popup打开中。
/// 主线程调用(渲染帧记录, input_handler键盘路径读, 同主线程无锁)。
bool isErrorWindowFocused();

/// #9097(风主): Ctrl+C 实际复制报错文本 — 有选区复制选区, 无选区复制全部
/// (与右键菜单"复制"同语义)。主线程调用(input_handler键盘路径)。
void copyShortcut();

/// #9097(风主): Ctrl+A 实际全选报错文本 — 文本框未激活时下一帧先激活再
/// 全选。主线程调用(input_handler键盘路径)。
void selectAllShortcut();

} // namespace hotreload
