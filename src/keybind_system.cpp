// ============================================================================
// fcc Key/Mouse Binding System Implementation
// ============================================================================
#include "keybind_system.h"
#include "i18n.h"
#include "settings_ui.h"
#include "ui_tooltip.h"  // uiTip: 悬浮提示自动换行(#2829)
#include "ui_theme.h"
#include "log.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <imgui.h>
#include <nlohmann/json.hpp>
#include <set>

// GLFW key codes (same values cross-platform)
#ifndef GLFW_KEY_ESCAPE
#define GLFW_KEY_SPACE 32
#define GLFW_KEY_APOSTROPHE 39
#define GLFW_KEY_COMMA 44
#define GLFW_KEY_MINUS 45
#define GLFW_KEY_PERIOD 46
#define GLFW_KEY_SLASH 47
#define GLFW_KEY_0 48
#define GLFW_KEY_1 49
#define GLFW_KEY_2 50
#define GLFW_KEY_3 51
#define GLFW_KEY_4 52
#define GLFW_KEY_5 53
#define GLFW_KEY_6 54
#define GLFW_KEY_7 55
#define GLFW_KEY_8 56
#define GLFW_KEY_9 57
#define GLFW_KEY_SEMICOLON 59
#define GLFW_KEY_EQUAL 61
#define GLFW_KEY_A 65
#define GLFW_KEY_B 66
#define GLFW_KEY_C 67
#define GLFW_KEY_D 68
#define GLFW_KEY_E 69
#define GLFW_KEY_F 70
#define GLFW_KEY_G 71
#define GLFW_KEY_H 72
#define GLFW_KEY_I 73
#define GLFW_KEY_J 74
#define GLFW_KEY_K 75
#define GLFW_KEY_L 76
#define GLFW_KEY_M 77
#define GLFW_KEY_N 78
#define GLFW_KEY_O 79
#define GLFW_KEY_P 80
#define GLFW_KEY_Q 81
#define GLFW_KEY_R 82
#define GLFW_KEY_S 83
#define GLFW_KEY_T 84
#define GLFW_KEY_U 85
#define GLFW_KEY_V 86
#define GLFW_KEY_W 87
#define GLFW_KEY_X 88
#define GLFW_KEY_Y 89
#define GLFW_KEY_Z 90
#define GLFW_KEY_LEFT_BRACKET 91
#define GLFW_KEY_BACKSLASH 92
#define GLFW_KEY_RIGHT_BRACKET 93
#define GLFW_KEY_GRAVE_ACCENT 96
#define GLFW_KEY_ESCAPE 256
#define GLFW_KEY_ENTER 257
#define GLFW_KEY_TAB 258
#define GLFW_KEY_BACKSPACE 259
#define GLFW_KEY_INSERT 260
#define GLFW_KEY_DELETE 261
#define GLFW_KEY_RIGHT 262
#define GLFW_KEY_LEFT 263
#define GLFW_KEY_DOWN 264
#define GLFW_KEY_UP 265
#define GLFW_KEY_PAGE_UP 266
#define GLFW_KEY_PAGE_DOWN 267
#define GLFW_KEY_HOME 268
#define GLFW_KEY_END 269
#define GLFW_KEY_CAPS_LOCK 280
#define GLFW_KEY_SCROLL_LOCK 281
#define GLFW_KEY_NUM_LOCK 282
#define GLFW_KEY_PRINT_SCREEN 283
#define GLFW_KEY_PAUSE 284
#define GLFW_KEY_F1 290
#define GLFW_KEY_F2 291
#define GLFW_KEY_F3 292
#define GLFW_KEY_F4 293
#define GLFW_KEY_F5 294
#define GLFW_KEY_F6 295
#define GLFW_KEY_F7 296
#define GLFW_KEY_F8 297
#define GLFW_KEY_F9 298
#define GLFW_KEY_F10 299
#define GLFW_KEY_F11 300
#define GLFW_KEY_F12 301
#define GLFW_KEY_LEFT_SHIFT 340
#define GLFW_KEY_LEFT_CONTROL 341
#define GLFW_KEY_LEFT_ALT 342
#define GLFW_KEY_RIGHT_SHIFT 344
#define GLFW_KEY_RIGHT_CONTROL 345
#define GLFW_KEY_RIGHT_ALT 346
#endif

using json = nlohmann::json;

KeyBindSystem &KeyBindSystem::instance() {
  static KeyBindSystem inst;
  return inst;
}

KeyBindSystem::KeyBindSystem() { initDefaults(); }

// ============================================================================
// Default actions and bindings
// ============================================================================
// 默认动作表(#3399重构: 抽为静态函数, initDefaults与类别恢复共用同一来源)
static std::vector<ActionDef> defaultActionDefs() {
  // Define all actions with descriptions
  return {
      // Navigation
      {"next_image", "导航到下一张图片", "导航", false},
      {"prev_image", "导航到上一张图片", "导航", false},
      {"first_image", "导航到第一张图片", "导航", false},
      {"last_image", "导航到最后一张图片", "导航", false},
      {"page_up_image", "往前跳转列表的1/10", "导航", false},
      {"page_down_image", "往后跳转列表的1/10", "导航", false},
      {"zoom_in", "放大图片", "导航", false},
      {"zoom_out", "缩小图片", "导航", false},
      {"nudge_left", "微调图片位置向左", "导航", false},
      {"nudge_right", "微调图片位置向右", "导航", false},
      {"nudge_up", "微调图片位置向上", "导航", false},
      {"nudge_down", "微调图片位置向下", "导航", false},
      {"video_seek_back", "视频后退5秒", "导航", false},
      {"video_seek_fwd", "视频前进5秒", "导航", false},
      {"video_speed_up", "视频加速10%", "导航", false},
      {"video_speed_dn", "视频减速10%", "导航", false},

      // View
      {"rotate_right", "顺时针旋转90度", "视图", false},
      {"rotate_left", "逆时针旋转90度", "视图", false},
      {"rotate_cw_fine", "顺时针微调10度", "视图", false},
      {"rotate_ccw_fine", "逆时针微调10度", "视图", false},
      {"rotate_cw_1", "顺时针旋转1度", "视图", false},
      {"original_size", "原始尺寸显示", "视图", false},
      // (#2665风主令) 硬件直通开/关(仅视频; 右键菜单「视频控制」最后一项同内核)
      {"toggle_hw_direct", "硬件直通", "视图", false},

      // 3D查看器 (模型查看: W/S缩放 A/D平移; 3D模式禁用其默认占用的微风W/速退S)
      {"fbx_zoom_in", "3D模型拉近", "3D查看器", false},
      {"fbx_zoom_out", "3D模型拉远", "3D查看器", false},
      {"fbx_pan_left", "3D视角左移", "3D查看器", false},
      {"fbx_pan_right", "3D视角右移", "3D查看器", false},

      // Editing
      {"save_image", "另存为/格式转换", "编辑", false},
      {"save_to_metadata", "保存到文件元数据", "编辑", false},
      {"copy_curve", "复制线框到剪贴板", "编辑", false},
      {"cut_curve", "剪切曲线", "编辑", false},
      {"paste_curve", "粘贴曲线", "编辑", false},
      {"undo", "撤销操作", "编辑", false},
      {"redo", "重做操作", "编辑", false},
      {"delete_curve", "删除选中曲线", "编辑", false},
      {"delete_ctrl_point", "删除控制点", "编辑", false},
      {"duplicate_ctrl_point", "添加控制点", "编辑", false},
      {"sever_curve", "截断线框", "编辑", false},
      {"auto_fit_contour", "自动匹配轮廓", "编辑", false},
      {"merge_overlapping_curves", "线框合并", "编辑", false},
      {"dedup_overlapping_curves", "线框去重", "编辑", false},
      {"separate_curve", "分离线框为独立图层", "编辑", false},
      {"delete_all_curves", "删除所有曲线", "编辑", true},
      {"desktop_wallpaper_clone", "设为桌面背景-克隆", "显示", true},
      {"desktop_wallpaper_fit", "设为桌面背景-适应", "显示", true},
      {"desktop_wallpaper_stretch", "设为桌面背景-拉伸", "显示", true},
      {"desktop_wallpaper_cancel", "取消桌面背景", "显示", true},
      {"edit_curve_physics", "鼠标在控制点上时开关线框设置", "编辑", false},
      {"open_image_physics", "打开/关闭图片参数", "编辑", false},
      {"edit_image", "编辑图片", "编辑", false},
      {"editor_select_all", "全选", "编辑", false},
      {"editor_deselect", "取消选区", "编辑", false},
      {"editor_delete_sel", "删除选区像素", "编辑", false},
      {"editor_invert_sel", "反选", "编辑", false},
      {"editor_invert_curve", "反相线框", "编辑", false},
      {"editor_tool_brush", "画笔", "编辑", false},
      {"editor_tool_eraser", "橡皮擦", "编辑", false},
      {"editor_tool_fill", "填充", "编辑", false},
      {"editor_tool_gradient", "渐变填充", "编辑", false},   // (#2820/#14020) 工具栏hover提示来源
      {"editor_tool_eyedropper", "取色器", "编辑", false},
      {"editor_tool_magic", "魔术棒", "编辑", false},
      {"editor_tool_move", "图层编辑", "编辑", false},
      {"editor_tool_hand", "平移", "编辑", false},
      {"editor_preview", "预览模式", "编辑", false},
      {"editor_rename_layer", "图层改名", "编辑", false},
      // (#2820/#14000风主令) 矢量线框层内遮盖次序调整(默认Tab/Shift+Tab, 可自定义)
      {"editor_curve_forward", "线框上移一层", "编辑", false},
      {"editor_curve_backward", "线框下移一层", "编辑", false},
      // (#2957) 画布旋转/翻转(文档级标记, 渲染GPU侧变换, 数据不旋转)
      {"editor_canvas_rotate", "旋转画布90°", "编辑", false},
      {"editor_canvas_flip_h", "水平翻转画布", "编辑", false},
      {"editor_canvas_flip_v", "垂直翻转画布", "编辑", false},
      {"editor_canvas_orient_reset", "画布旋转/翻转复位", "编辑", false},
      {"editor_exit", "退出编辑器", "编辑", false},

      // 文件操作 (右键菜单"文件操作"二级菜单与快捷键共用)
      {"open_file", "打开文件", "文件", false},
      {"open_as_layer", "打开为图层", "文件", false},
      {"copy_file", "复制文件到剪贴板", "文件", false},
      {"cut_file", "剪切文件到剪贴板", "文件", false},
      {"delete_file", "移动当前文件到回收站", "文件", false},
      {"rename_file", "重命名当前文件", "文件", false},
      {"copy_file_path", "复制文件路径", "文件", false},
      {"open_file_location", "打开文件位置", "文件", false},

      // Display
      {"toggle_overlay", "切换曲线覆盖层显示", "显示", false},
      {"toggle_flip_h", "切换左右翻转", "显示", false},
      // #12484 图片隐藏开关(右键菜单"图片显示→隐藏"/信息栏开关同源)
      {"toggle_image_hidden", "图片隐藏开关", "显示", false},
      {"toggle_wind", "切换微风效果", "显示", false},
      {"toggle_softbody", "切换局部物理开关", "显示", false},
      {"toggle_cloth", "切换全图动感开关", "显示", false},
      {"toggle_fullscreen", "切换全屏", "显示", false},
      {"toggle_particle_panel", "切换粒子效果面板", "显示", false},
      {"toggle_perf_panel", "切换性能面板", "显示", false},
      {"force_hot_reload", "强制扫描热重载", "显示", false},
      {"screenshot", "截屏", "显示", false},
      {"toggle_capture_panel", "截屏录屏设置面板", "显示", false},
      {"make_share_program", "制作分享程序", "显示", false},
      {"toggle_recording", "录屏", "显示", false},
      {"start_recording", "开始录屏", "显示", false},
      {"stop_recording", "停止录屏", "显示", false},
      {"screenshot_fullscreen", "全屏截屏", "显示", false},
      {"toggle_pause", "视频暂停/播放切换", "显示", false},
      {"toggle_constellations",
       "全星座显示", "显示", false},

      // Mouse actions
      // (#3399) 鼠标功能触发项: 设置按键后, 对应鼠标功能即由该按键触发
      // (SendInput在当前光标位置合成, 与真实鼠标同一管线; 每项可多个绑定)
      {"mouse_left_click", "左键单击", "鼠标", false},
      {"mouse_left_doubleclick", "左键双击", "鼠标", false},
      {"mouse_left_longpress", "左键长按", "鼠标", false},
      {"mouse_right_doubleclick", "右键双击", "鼠标", false},
      {"mouse_right_longpress", "右键长按", "鼠标", false},
      // (#3489) drag_whole_curve(Alt+左键拖整条线框)已改为长按手势启动,
      // 不再是键鼠绑定, action 移除(老配置绑定由 loadFromJson 迁移清理)

      // Media keys (merged into navigation/display actions)
      {"volume_up", "媒体键：音量增大", "媒体", false},
      {"volume_down", "媒体键：音量减小", "媒体", false},
      {"volume_mute", "媒体键：静音切换", "媒体", false},

      // Window
      {"resident_mode", "切换速退模式", "窗口", false},
      {"close_popup", "关闭弹出窗口", "窗口",
       false},
      {"exit", "退出程序", "窗口", false},
      {"open_install_dir", "用系统文件管理器打开安装目录", "窗口", false},

      // Settings (FIXED — cannot be rebound)
      {"toggle_settings", "打开/关闭设置界面", "设置", false},
      {"toggle_keybind_settings", "打开/关闭键鼠设置界面", "设置", true},

      // Extensions management (no default binding)
      {"open_extensions_settings", "打开设置「扩展」页", "设置",
       false},
      {"open_about_settings", "打开设置「关于」页", "设置", false},

      // Pay dialog（无默认绑定；键位绑定与 debug-server 自动化入口）。
      // hidden=true: 键鼠设置UI不显示付费分类（#2629风主令）；action注册
      // 保留 — debug-server ui.trigger 自动化与既有用户绑定仍可达。
      {"open_pay_dialog", "打开付费或捐赠对话框", "付费", false, true},
      {"pay_confirm", "付费对话框：确认支付", "付费", false, true},
      {"pay_check", "付费对话框：我已完成支付", "付费", false,
       true},
      {"pay_cancel", "付费对话框：取消支付", "付费", false,
       true},
      {"pay_close", "付费对话框：关闭", "付费", false, true},

      // Updater（无默认绑定；debug-server 自动化入口，语义同关于页按钮；
      // hidden 同付费动作 #2629 模式 — 键位设置 UI 不显示）
      {"check_update", "手动检查更新", "更新", false,
       true},
      {"update_download", "下载并安装最新版本", "更新",
       false, true},
      {"update_install", "重启以安装已就绪的更新", "更新",
       false, true},

      // Debug / AI (热键可改; debug-server开启时同步开启日志文件)
      {"toggle_debug_server", "启动/关闭调试服务 debug-server", "调试",
       false},
      {"toggle_llm_chat", "打开/关闭AI助手窗口", "调试",
       false},
  };
}

// 默认绑定表(#3399重构: 抽为静态函数, initDefaults与类别恢复共用同一来源)
static std::vector<KeyBinding> defaultBindings() {
  // Default bindings
  return {
      // Navigation
      {BindInputType::Keyboard, GLFW_KEY_RIGHT, BIND_MOD_NONE, "next_image",
       "→"},
      {BindInputType::Keyboard, GLFW_KEY_LEFT, BIND_MOD_NONE, "prev_image",
       "←"},
      {BindInputType::Keyboard, GLFW_KEY_HOME, BIND_MOD_NONE, "first_image",
       "Home"},
      {BindInputType::Keyboard, GLFW_KEY_END, BIND_MOD_NONE, "last_image",
       "End"},
      {BindInputType::Keyboard, GLFW_KEY_PAGE_UP, BIND_MOD_NONE, "page_up_image",
       "PageUp"},
      {BindInputType::Keyboard, GLFW_KEY_PAGE_DOWN, BIND_MOD_NONE,
       "page_down_image", "PageDown"},
      {BindInputType::Keyboard, GLFW_KEY_UP, BIND_MOD_NONE, "zoom_in", "↑"},
      {BindInputType::Keyboard, GLFW_KEY_DOWN, BIND_MOD_NONE, "zoom_out", "↓"},
      {BindInputType::Keyboard, GLFW_KEY_LEFT, BIND_MOD_ALT, "nudge_left",
       "Alt+←"},
      {BindInputType::Keyboard, GLFW_KEY_RIGHT, BIND_MOD_ALT, "nudge_right",
       "Alt+→"},
      {BindInputType::Keyboard, GLFW_KEY_UP, BIND_MOD_ALT, "nudge_up", "Alt+↑"},
      {BindInputType::Keyboard, GLFW_KEY_DOWN, BIND_MOD_ALT, "nudge_down",
       "Alt+↓"},
      {BindInputType::Wheel, FCC_WHEEL_UP, BIND_MOD_NONE, "zoom_in", "滚轮上"},
      {BindInputType::Wheel, FCC_WHEEL_DOWN, BIND_MOD_NONE, "zoom_out",
       "滚轮下"},
      {BindInputType::Wheel, FCC_WHEEL_UP, BIND_MOD_CTRL, "prev_image",
       "Ctrl+滚轮上"},
      {BindInputType::Wheel, FCC_WHEEL_DOWN, BIND_MOD_CTRL, "next_image",
       "Ctrl+滚轮下"},
      {BindInputType::Wheel, FCC_WHEEL_UP, BIND_MOD_SHIFT, "volume_up",
       "Shift+滚轮上"},
      {BindInputType::Wheel, FCC_WHEEL_DOWN, BIND_MOD_SHIFT, "volume_down",
       "Shift+滚轮下"},
      {BindInputType::Wheel, FCC_WHEEL_UP, BIND_MOD_ALT, "video_seek_back",
       "Alt+滚轮上"},
      {BindInputType::Wheel, FCC_WHEEL_DOWN, BIND_MOD_ALT, "video_seek_fwd",
       "Alt+滚轮下"},
      {BindInputType::Keyboard, GLFW_KEY_LEFT, BIND_MOD_SHIFT,
       "video_seek_back", "Shift+←"},
      {BindInputType::Keyboard, GLFW_KEY_RIGHT, BIND_MOD_SHIFT,
       "video_seek_fwd", "Shift+→"},
      {BindInputType::Keyboard, GLFW_KEY_UP, BIND_MOD_SHIFT, "video_speed_up",
       "Shift+↑"},
      {BindInputType::Keyboard, GLFW_KEY_DOWN, BIND_MOD_SHIFT, "video_speed_dn",
       "Shift+↓"},

      // View
      {BindInputType::Keyboard, GLFW_KEY_R, BIND_MOD_NONE, "rotate_right", "R"},
      {BindInputType::Keyboard, GLFW_KEY_R, BIND_MOD_SHIFT, "rotate_cw_1",
       "Shift+R"},
      {BindInputType::Keyboard, GLFW_KEY_RIGHT, BIND_MOD_CTRL | BIND_MOD_ALT,
       "rotate_cw_fine", "Ctrl+Alt+→"},
      {BindInputType::Keyboard, GLFW_KEY_LEFT, BIND_MOD_CTRL | BIND_MOD_ALT,
       "rotate_ccw_fine", "Ctrl+Alt+←"},
      {BindInputType::Keyboard, GLFW_KEY_RIGHT, BIND_MOD_CTRL, "rotate_right",
       "Ctrl+→"},
      {BindInputType::Keyboard, GLFW_KEY_LEFT, BIND_MOD_CTRL, "rotate_left",
       "Ctrl+←"},
      // 原始尺寸默认Y(O让位给"打开文件"open_file)
      {BindInputType::Keyboard, GLFW_KEY_Y, BIND_MOD_NONE, "original_size",
       "Y"},

      // Editing
      {BindInputType::Keyboard, GLFW_KEY_S, BIND_MOD_CTRL, "save_image",
       "Ctrl+S"},
      {BindInputType::Keyboard, GLFW_KEY_S, BIND_MOD_CTRL | BIND_MOD_SHIFT,
       "save_to_metadata", "Ctrl+Shift+S"},
      {BindInputType::Keyboard, GLFW_KEY_C, BIND_MOD_CTRL, "copy_curve",
       "Ctrl+C"},
      {BindInputType::Keyboard, GLFW_KEY_X, BIND_MOD_CTRL, "cut_curve",
       "Ctrl+X"},
      {BindInputType::Keyboard, GLFW_KEY_V, BIND_MOD_CTRL, "paste_curve",
       "Ctrl+V"},
      {BindInputType::Keyboard, GLFW_KEY_Z, BIND_MOD_CTRL, "undo", "Ctrl+Z"},
      {BindInputType::Keyboard, GLFW_KEY_Y, BIND_MOD_CTRL, "redo", "Ctrl+Y"},
      {BindInputType::Keyboard, GLFW_KEY_D, BIND_MOD_SHIFT, "delete_curve", "Shift+D"},
      // 删除全部线框不设默认键, 由右键菜单"删除全部线框"操作
      {BindInputType::Keyboard, GLFW_KEY_E, BIND_MOD_NONE, "edit_curve_physics",
       "E"},
      {BindInputType::Keyboard, GLFW_KEY_T, BIND_MOD_NONE, "open_image_physics",
       "T"},
      {BindInputType::Keyboard, GLFW_KEY_E, BIND_MOD_CTRL, "edit_image",
       "Ctrl+E"},
      {BindInputType::Keyboard, GLFW_KEY_A, BIND_MOD_CTRL, "editor_select_all",
       "Ctrl+A"},
      {BindInputType::Keyboard, GLFW_KEY_D, BIND_MOD_CTRL, "editor_deselect",
       "Ctrl+D"},
      {BindInputType::Keyboard, GLFW_KEY_D, BIND_MOD_NONE, "delete_ctrl_point",
       "D"},
      {BindInputType::Keyboard, GLFW_KEY_A, BIND_MOD_NONE,
       "duplicate_ctrl_point", "A"},
      {BindInputType::Keyboard, GLFW_KEY_J, BIND_MOD_NONE, "sever_curve", "J"},
      {BindInputType::Keyboard, GLFW_KEY_A, BIND_MOD_SHIFT, "auto_fit_contour",
       "Shift+A"},
      {BindInputType::Keyboard, GLFW_KEY_H, BIND_MOD_NONE,
       "merge_overlapping_curves", "H"},
      {BindInputType::Keyboard, GLFW_KEY_X, BIND_MOD_NONE,
       "dedup_overlapping_curves", "X"},
      {BindInputType::Keyboard, GLFW_KEY_S, BIND_MOD_SHIFT,
       "separate_curve", "Shift+S"},
      {BindInputType::Keyboard, GLFW_KEY_DELETE, BIND_MOD_NONE, "editor_delete_sel",
       "Del"},
      {BindInputType::Keyboard, GLFW_KEY_I, BIND_MOD_CTRL | BIND_MOD_SHIFT, "editor_invert_sel",
       "Ctrl+Shift+I"},
      {BindInputType::Keyboard, GLFW_KEY_ESCAPE, BIND_MOD_NONE, "editor_exit",
       "Esc"},
      // 编辑器工具切换
      {BindInputType::Keyboard, GLFW_KEY_B, BIND_MOD_NONE, "editor_tool_brush",
       "B"},
      {BindInputType::Keyboard, GLFW_KEY_E, BIND_MOD_NONE, "editor_tool_eraser",
       "E"},
      {BindInputType::Keyboard, GLFW_KEY_F, BIND_MOD_NONE, "editor_tool_fill",
       "F"},
      {BindInputType::Keyboard, GLFW_KEY_G, BIND_MOD_NONE, "editor_tool_gradient",
       "G"},
      {BindInputType::Keyboard, GLFW_KEY_T, BIND_MOD_NONE, "editor_invert_curve",
       "T"},
      {BindInputType::Keyboard, GLFW_KEY_I, BIND_MOD_NONE, "editor_tool_eyedropper",
       "I"},
      {BindInputType::Keyboard, GLFW_KEY_W, BIND_MOD_NONE, "editor_tool_magic",
       "W"},
      {BindInputType::Keyboard, GLFW_KEY_M, BIND_MOD_NONE, "editor_tool_move",
       "M"},
      {BindInputType::Keyboard, GLFW_KEY_H, BIND_MOD_NONE, "editor_tool_hand",
       "H"},
      {BindInputType::Keyboard, GLFW_KEY_V, BIND_MOD_NONE, "editor_preview",
       "V"},
       {BindInputType::Keyboard, GLFW_KEY_F2, BIND_MOD_NONE, "editor_rename_layer",
        "F2"},
       // (#2820/#14000风主令) 矢量线框层内遮盖次序: Tab上移 / Shift+Tab下移
       {BindInputType::Keyboard, GLFW_KEY_TAB, BIND_MOD_NONE, "editor_curve_forward",
        "Tab"},
       {BindInputType::Keyboard, GLFW_KEY_TAB, BIND_MOD_SHIFT, "editor_curve_backward",
        "Shift+Tab"},
       // (#2957) 画布旋转(文档级标记): R键 — 看图旋转rotate_right编辑器内
       // 已让位(isEditorActive时return), 编辑器内R=画布旋转, 看图内R=看图旋转
       {BindInputType::Keyboard, GLFW_KEY_R, BIND_MOD_NONE, "editor_canvas_rotate",
        "R"},
       // 画布翻转/复位: Shift+H/V=水平/垂直翻转, Shift+R=复位(均可改绑)
       {BindInputType::Keyboard, GLFW_KEY_H, BIND_MOD_SHIFT, "editor_canvas_flip_h",
        "Shift+H"},
       {BindInputType::Keyboard, GLFW_KEY_V, BIND_MOD_SHIFT, "editor_canvas_flip_v",
        "Shift+V"},
       {BindInputType::Keyboard, GLFW_KEY_R, BIND_MOD_SHIFT,
        "editor_canvas_orient_reset", "Shift+R"},


      // 文件操作 (右键菜单"文件操作"二级菜单共用入口)
      {BindInputType::Keyboard, GLFW_KEY_O, BIND_MOD_NONE, "open_file",
       "O"},
      {BindInputType::Keyboard, GLFW_KEY_O, BIND_MOD_SHIFT, "open_as_layer",
       "Shift+O"},
      {BindInputType::Keyboard, GLFW_KEY_C, BIND_MOD_CTRL, "copy_file",
       "Ctrl+C"},
      {BindInputType::Keyboard, GLFW_KEY_X, BIND_MOD_CTRL, "cut_file",
       "Ctrl+X"},
      {BindInputType::Keyboard, GLFW_KEY_DELETE, BIND_MOD_NONE, "delete_file",
       "Del"},
      {BindInputType::Keyboard, GLFW_KEY_F2, BIND_MOD_NONE, "rename_file",
       "F2"},
      {BindInputType::Keyboard, GLFW_KEY_C, BIND_MOD_SHIFT, "copy_file_path",
       "Shift+C"},
      {BindInputType::Keyboard, GLFW_KEY_F, BIND_MOD_CTRL, "open_file_location",
       "Ctrl+F"},

      // Display
      {BindInputType::Keyboard, GLFW_KEY_B, BIND_MOD_NONE, "toggle_overlay",
       "B"},
      // #12484 图片隐藏开关 — 默认H(键鼠设置可改绑); 同键H按上下文让位:
      // 编辑器=平移工具(editor_tool_hand), 悬停控制点=线框合并(merge_overlapping_curves)
      {BindInputType::Keyboard, GLFW_KEY_H, BIND_MOD_NONE, "toggle_image_hidden",
       "H"},
      // (微风无默认键, 可经键鼠设置自定义或右键菜单)
      {BindInputType::Keyboard, GLFW_KEY_F, BIND_MOD_NONE, "toggle_fullscreen",
       "F"},
      {BindInputType::Keyboard, GLFW_KEY_P, BIND_MOD_NONE,
       "toggle_particle_panel", "P"},
      {BindInputType::Keyboard, GLFW_KEY_P, BIND_MOD_CTRL, "toggle_perf_panel",
       "Ctrl+P"},
      {BindInputType::Keyboard, GLFW_KEY_L, BIND_MOD_CTRL, "force_hot_reload",
       "Ctrl+L"},
      {BindInputType::Keyboard, GLFW_KEY_F11, BIND_MOD_NONE, "screenshot",
       "F11"},
      {BindInputType::Keyboard, GLFW_KEY_F8, BIND_MOD_NONE, "toggle_recording",
       "F8"},
      // start/stop_recording 无默认绑定(自动化/键鼠UI可绑; toggle 已覆盖人工场景)
      {BindInputType::Keyboard, GLFW_KEY_X, BIND_MOD_CTRL | BIND_MOD_ALT,
       "screenshot_fullscreen", "Ctrl+Alt+X"},
      {BindInputType::Keyboard, GLFW_KEY_F9, BIND_MOD_NONE, "toggle_capture_panel",
       "F9"},
      {BindInputType::Keyboard, GLFW_KEY_SPACE, BIND_MOD_NONE, "toggle_pause",
       "Space"},
      {BindInputType::Keyboard, GLFW_KEY_C, BIND_MOD_ALT, "toggle_constellations",
       "Alt+C"},

      // Media keys (merged: MediaPlay→toggle_pause, MediaPrev→video_seek_back,
      // MediaNext→video_seek_fwd)
      {BindInputType::Keyboard, FCC_KEY_MEDIA_PLAY_PAUSE, BIND_MOD_NONE,
       "toggle_pause", "MediaPlay"},
      {BindInputType::Keyboard, FCC_KEY_MEDIA_PREV_TRACK, BIND_MOD_NONE,
       "video_seek_back", "MediaPrev"},
      {BindInputType::Keyboard, FCC_KEY_MEDIA_NEXT_TRACK, BIND_MOD_NONE,
       "video_seek_fwd", "MediaNext"},
      {BindInputType::Keyboard, FCC_KEY_VOLUME_UP, BIND_MOD_NONE, "volume_up",
       "VolUp"},
      {BindInputType::Keyboard, FCC_KEY_VOLUME_DOWN, BIND_MOD_NONE,
       "volume_down", "VolDown"},
      {BindInputType::Keyboard, FCC_KEY_VOLUME_MUTE, BIND_MOD_NONE,
       "volume_mute", "VolMute"},

      // Window
      // (速退模式默认键Shift+Q; 与线框去重X共用时悬停控制点让位去重)
      {BindInputType::Keyboard, GLFW_KEY_Q, BIND_MOD_SHIFT, "resident_mode",
       "Shift+Q"},
      {BindInputType::Keyboard, GLFW_KEY_ESCAPE, BIND_MOD_NONE, "close_popup",
       "Esc"},
      {BindInputType::Keyboard, GLFW_KEY_ESCAPE, BIND_MOD_NONE, "exit", "Esc"},
      {BindInputType::Keyboard, GLFW_KEY_Q, BIND_MOD_NONE, "exit", "Q"},
      // 打开安装目录(与关于页按钮共用入口 openInstallDir)
      {BindInputType::Keyboard, GLFW_KEY_O, BIND_MOD_CTRL | BIND_MOD_SHIFT,
       "open_install_dir", "Ctrl+Shift+O"},

      // 3D查看器
      {BindInputType::Keyboard, GLFW_KEY_W, BIND_MOD_NONE, "fbx_zoom_in", "W"},
      {BindInputType::Keyboard, GLFW_KEY_S, BIND_MOD_NONE, "fbx_zoom_out",
       "S"},
      {BindInputType::Keyboard, GLFW_KEY_A, BIND_MOD_NONE, "fbx_pan_left",
       "A"},
      {BindInputType::Keyboard, GLFW_KEY_D, BIND_MOD_NONE, "fbx_pan_right",
       "D"},

      // Settings — FIXED
      {BindInputType::Keyboard, GLFW_KEY_F1, BIND_MOD_NONE,
       "toggle_keybind_settings", "F1 (固定)"},

      // Settings 默认键(可改绑): F10 (#10882: 录屏F8/设置F10互换, F9=截屏录屏面板)
      {BindInputType::Keyboard, GLFW_KEY_F10, BIND_MOD_NONE, "toggle_settings",
       "F10"},

      // #2410 制作分享程序(默认 Alt+S, 可在键鼠设置改绑)
      {BindInputType::Keyboard, GLFW_KEY_S, BIND_MOD_ALT, "make_share_program",
       "Alt+S"},

      // Debug / AI
      {BindInputType::Keyboard, GLFW_KEY_F5, BIND_MOD_NONE,
       "toggle_debug_server", "F5"},
      // AI助手窗口开关默认 Ctrl+I (风主#12490; Ctrl+I无占用, L键随之释放)
      {BindInputType::Keyboard, GLFW_KEY_I, BIND_MOD_CTRL, "toggle_llm_chat",
       "Ctrl+I"},
  };
}

void KeyBindSystem::initDefaults() {
  m_actions = defaultActionDefs();
  m_bindings = defaultBindings();
}

// (#3399) 恢复某类别默认绑定: 清除该类别动作的全部绑定(固定绑定保留),
// 再按默认表重新添加。插件注册动作不在默认表 → 不受影响。
void KeyBindSystem::restoreCategoryDefaults(const std::string &category) {
  std::set<std::string> catActions;
  for (auto &a : defaultActionDefs())
    if (a.category == category)
      catActions.insert(a.name);
  if (catActions.empty())
    return;

  m_bindings.erase(
      std::remove_if(m_bindings.begin(), m_bindings.end(),
                     [&](const KeyBinding &b) {
                       return catActions.count(b.action) != 0 &&
                              !isFixedBinding(b.action);
                     }),
      m_bindings.end());

  for (auto &b : defaultBindings()) {
    if (catActions.count(b.action) != 0 && !isFixedBinding(b.action))
      m_bindings.push_back(b);
  }
  settingsSave();
}

void KeyBindSystem::init() {
  // Re-initialize defaults (clears any loaded state)
  m_bindings.clear();
  m_actions.clear();
  initDefaults();
}

// ============================================================================
// JSON persistence
// ============================================================================
void KeyBindSystem::loadFromJson(const std::string &jsonPath) {
  if (!std::filesystem::exists(jsonPath))
    return;
  try {
    std::ifstream ifs(jsonPath);
    json j;
    ifs >> j;
    if (!j.contains("keybindings"))
      return;

    // Load user bindings from JSON
    std::vector<KeyBinding> loaded;
    for (auto &el : j["keybindings"]) {
      KeyBinding b;
      b.inputType = (BindInputType)el["type"].get<int>();
      b.key = el["key"].get<int>();
      b.modifiers = el.value("mods", 0);
      b.action = el["action"].get<std::string>();
      b.description = el.value("description", "");
      loaded.push_back(b);
    }
    if (!loaded.empty()) {
      // Merge strategy: Keep fixed bindings always.
      // For non-fixed: start with defaults, then overlay user's JSON bindings.
      // User JSON completely replaces defaults for actions that user has
      // customized, but defaults are kept for actions not mentioned in JSON.

      // Step 1: Collect which actions the user has defined in JSON
      std::set<std::string> userActions;
      for (auto &b : loaded) {
        userActions.insert(b.action);
      }

      // Step 2: Start with fixed + default bindings for actions NOT in JSON
      std::vector<KeyBinding> merged;
      for (auto &b : m_bindings) {
        if (isFixedBinding(b.action)) {
          merged.push_back(b); // Always keep fixed
        } else if (userActions.find(b.action) == userActions.end()) {
          merged.push_back(b); // Keep default for actions not in JSON
        }
        // Actions in JSON will be added from loaded below
      }

      // Step 3: Add all user-loaded bindings
      for (auto &b : loaded) {
        merged.push_back(b);
      }

      // Step 3.5: (#3489) 一次性清理 drag_whole_curve 孤儿绑定
      // 线框整体拖动已改为长按手势启动(非键鼠绑定), action 已删除:
      // 老配置中的该绑定(旧默认 Alt+左键 或用户自定义)无任何功能,
      // 移除防止其占用修饰键组合造成键位冲突误判
      {
        size_t before = merged.size();
        merged.erase(
            std::remove_if(merged.begin(), merged.end(),
                           [](const KeyBinding &b) {
                             return b.action == "drag_whole_curve";
                           }),
            merged.end());
        if (merged.size() != before)
          dbgPrint("[键鼠] 已清理 drag_whole_curve 孤儿绑定(功能改为长按手势)\n");
      }

      // Step 4: One-time migration for changed default keybindings
      // 旧默认组合(2026-08前): delete_curve=D, delete_ctrl_point=Ctrl+D,
      // duplicate_ctrl_point=Ctrl+Shift+D
      // 新默认组合: delete_curve=Shift+D, delete_ctrl_point=D,
      // duplicate_ctrl_point=A
      // 若用户JSON中这三个action仍是旧默认组合(未自定义过), 整组迁移到新默认
      // 任一被自定义则视为用户有意修改, 保持用户配置不动
      {
        auto findLoaded = [&](const std::string &action) -> const KeyBinding * {
          for (auto &b : merged) {
            if (b.action == action && b.inputType == BindInputType::Keyboard)
              return &b;
          }
          return nullptr;
        };
        // 便捷构造: 键盘绑定
        auto kb = [](int key, int mods, const char *action,
                     const char *desc) -> KeyBinding {
          return {BindInputType::Keyboard, key, mods, action, desc};
        };
        const KeyBinding *oldDelCurve = findLoaded("delete_curve");
        const KeyBinding *oldDelPt = findLoaded("delete_ctrl_point");
        const KeyBinding *oldDupPt = findLoaded("duplicate_ctrl_point");
        bool delCurveOldDefault = oldDelCurve && oldDelCurve->key == GLFW_KEY_D &&
                                  oldDelCurve->modifiers == BIND_MOD_NONE;
        bool delPtOldDefault = oldDelPt && oldDelPt->key == GLFW_KEY_D &&
                               oldDelPt->modifiers == BIND_MOD_CTRL;
        bool dupPtOldDefault = oldDupPt && oldDupPt->key == GLFW_KEY_D &&
                               oldDupPt->modifiers ==
                                   (BIND_MOD_CTRL | BIND_MOD_SHIFT);
        if (delCurveOldDefault && delPtOldDefault && dupPtOldDefault) {
          // 移除三个旧默认绑定
          merged.erase(std::remove_if(merged.begin(), merged.end(),
                                      [](const KeyBinding &b) {
                                        return b.inputType ==
                                                   BindInputType::Keyboard &&
                                               (b.action == "delete_curve" ||
                                                b.action ==
                                                    "delete_ctrl_point" ||
                                                b.action ==
                                                    "duplicate_ctrl_point");
                                      }),
                       merged.end());
          // 加入新默认绑定
          merged.push_back(
              kb(GLFW_KEY_D, BIND_MOD_SHIFT, "delete_curve", "Shift+D"));
          merged.push_back(
              kb(GLFW_KEY_D, BIND_MOD_NONE, "delete_ctrl_point", "D"));
          merged.push_back(
              kb(GLFW_KEY_A, BIND_MOD_NONE, "duplicate_ctrl_point", "A"));
          dbgPrint("[键鼠] 已迁移旧默认键位: 删除线框D→Shift+D, "
                   "删除控制点Ctrl+D→D, 添加控制点Ctrl+Shift+D→A\n");
        }
      }

      // 一次性迁移: resident_mode 旧默认X → 新默认Shift+Q
      // 仅当JSON中仍是旧默认(未自定义)时移除, 让新默认生效;
      // 已自定义成其他键则保持用户配置不动
      {
        const KeyBinding *oldResident = nullptr;
        for (auto &b : merged) {
          if (b.action == "resident_mode" &&
              b.inputType == BindInputType::Keyboard) {
            oldResident = &b;
            break;
          }
        }
        if (oldResident && oldResident->key == GLFW_KEY_X &&
            oldResident->modifiers == BIND_MOD_NONE) {
          merged.erase(std::remove_if(merged.begin(), merged.end(),
                                      [](const KeyBinding &b) {
                                        return b.action == "resident_mode";
                                      }),
                       merged.end());
          merged.push_back({BindInputType::Keyboard, GLFW_KEY_Q, BIND_MOD_SHIFT,
                            "resident_mode", "Shift+Q"});
          dbgPrint("[键鼠] 已迁移旧默认键位: 速退切换X→Shift+Q\n");
        }
      }

      // 一次性迁移(#10882): settings 旧默认F9/F8→新默认F10, recording 旧默认
      // F10→新默认F8(互换)。仅当两项均仍是旧默认(未自定义)时整组迁移;
      // 任一被自定义则视为用户有意修改, 保持用户配置不动
      {
        const KeyBinding *oldSettings = nullptr;
        const KeyBinding *oldRec = nullptr;
        for (auto &b : merged) {
          if (b.inputType != BindInputType::Keyboard) continue;
          if (b.action == "toggle_settings" && !oldSettings) oldSettings = &b;
          if (b.action == "toggle_recording" && !oldRec) oldRec = &b;
        }
        bool settingsOldDefault =
            oldSettings && oldSettings->modifiers == BIND_MOD_NONE &&
            (oldSettings->key == GLFW_KEY_F9 || oldSettings->key == GLFW_KEY_F8);
        bool recOldDefault =
            oldRec && oldRec->modifiers == BIND_MOD_NONE &&
            oldRec->key == GLFW_KEY_F10;
        if (settingsOldDefault && recOldDefault) {
          merged.erase(std::remove_if(merged.begin(), merged.end(),
                                      [](const KeyBinding &b) {
                                        return b.action == "toggle_settings" ||
                                               b.action == "toggle_recording";
                                      }),
                       merged.end());
          merged.push_back(KeyBinding{BindInputType::Keyboard, GLFW_KEY_F10,
                                      BIND_MOD_NONE, "toggle_settings", "F10"});
          merged.push_back(KeyBinding{BindInputType::Keyboard, GLFW_KEY_F8,
                                      BIND_MOD_NONE, "toggle_recording", "F8"});
          dbgPrint("[键鼠] 已迁移旧默认键位: 设置→F10, 录屏→F8 (F9=截屏录屏面板)\n");
        }
      }

      // 一次性迁移: original_size 旧默认O → 新默认Y (O让位给"打开文件")
      // 仅当JSON中仍是旧默认(未自定义)时移除, 让新默认生效;
      // 已自定义成其他键则保持用户配置不动
      {
        const KeyBinding *oldOrig = nullptr;
        for (auto &b : merged) {
          if (b.action == "original_size" &&
              b.inputType == BindInputType::Keyboard) {
            oldOrig = &b;
            break;
          }
        }
        if (oldOrig && oldOrig->key == GLFW_KEY_O &&
            oldOrig->modifiers == BIND_MOD_NONE) {
          merged.erase(std::remove_if(merged.begin(), merged.end(),
                                      [](const KeyBinding &b) {
                                        return b.action == "original_size";
                                      }),
                       merged.end());
          merged.push_back({BindInputType::Keyboard, GLFW_KEY_Y, BIND_MOD_NONE,
                            "original_size", "Y"});
          dbgPrint("[键鼠] 已迁移旧默认键位: 原始尺寸O→Y (O=打开文件)\n");
        }
      }

      m_bindings = merged;
    }
  } catch (const std::exception &e) {
    LOGW("[键鼠] loadFromJson 键位配置加载失败(用默认键位): %s\n", e.what());
  } catch (...) {
    LOGW("[键鼠] loadFromJson 键位配置未知异常(用默认键位)\n");
  }
}

void KeyBindSystem::saveToJson(const std::string &jsonPath) {
  // Read existing json, merge keybindings
  json j;
  if (std::filesystem::exists(jsonPath)) {
    try {
      std::ifstream ifs(jsonPath);
      ifs >> j;
    } catch (...) {
      j = json::object();
    }
  }
  json arr = json::array();
  for (auto &b : m_bindings) {
    if (isFixedBinding(b.action))
      continue; // Don't save fixed bindings
    json el;
    el["type"] = (int)b.inputType;
    el["key"] = b.key;
    el["mods"] = b.modifiers;
    el["action"] = b.action;
    el["description"] = b.description;
    arr.push_back(el);
  }
  j["keybindings"] = arr;
  try {
    std::ofstream ofs(jsonPath);
    ofs << j.dump(2);
  } catch (const std::exception &e) {
    LOGW("[键鼠] saveToJson 写盘异常 %s: %s\n", jsonPath.c_str(), e.what());
  } catch (...) {
    LOGW("[键鼠] saveToJson 写盘未知异常 %s\n", jsonPath.c_str());
  }
}

// ============================================================================
// Action lookup
// ============================================================================
// (#3399) 手势触发项action名 — 仅由鼠标手势订阅触发, 不经键盘分发。
// 否则按键(如Enter)同时绑定手势项与其功能时, 按键会经手势项重复触发该功能
// (双重触发→预览条闪烁)。
static bool isGestureTriggerActionName(const std::string &name) {
  return name == "mouse_left_click" || name == "mouse_left_doubleclick" ||
         name == "mouse_left_longpress" || name == "mouse_right_doubleclick" ||
         name == "mouse_right_longpress";
}

std::vector<std::string> KeyBindSystem::findActions(BindInputType type, int key,
                                                    int modifiers) const {
  std::vector<std::string> result;
  for (auto &b : m_bindings) {
    if (b.inputType == type && b.key == key && b.modifiers == modifiers) {
      // (#3399) 手势触发项不经键盘分发(按键只触发其自身绑定的功能, 防重复触发)
      if (type == BindInputType::Keyboard && isGestureTriggerActionName(b.action))
        continue;
      // Avoid duplicate action names
      if (std::find(result.begin(), result.end(), b.action) == result.end()) {
        result.push_back(b.action);
      }
    }
  }
  return result;
}

std::string KeyBindSystem::findAction(BindInputType type, int key,
                                      int modifiers) const {
  auto actions = findActions(type, key, modifiers);
  return actions.empty() ? "" : actions[0];
}

int KeyBindSystem::countActionsForKey(BindInputType type, int key,
                                      int modifiers) const {
  return (int)findActions(type, key, modifiers).size();
}

std::string KeyBindSystem::shortcutForAction(const std::string &action) const {
  for (auto &b : m_bindings) {
    if (b.action == action)
      return formatBinding(b);
  }
  return "";
}

std::string KeyBindSystem::shortcutForLabel(const std::string &label) const {
  // Find action(s) whose description matches label, then find their binding
  for (auto &b : m_bindings) {
    for (auto &a : m_actions) {
      if (a.name == b.action && a.description == label)
        return formatBinding(b);
    }
  }
  return "";
}

void KeyBindSystem::addBinding(const KeyBinding &b) { m_bindings.push_back(b); }

void KeyBindSystem::removeBinding(int index) {
  if (index >= 0 && index < (int)m_bindings.size()) {
    if (!isFixedBinding(m_bindings[index].action)) {
      m_bindings.erase(m_bindings.begin() + index);
    }
  }
}

void KeyBindSystem::clearBindingsForAction(const std::string &action) {
  if (isFixedBinding(action))
    return;
  m_bindings.erase(
      std::remove_if(m_bindings.begin(), m_bindings.end(),
                     [&](const KeyBinding &b) { return b.action == action; }),
      m_bindings.end());
}

bool KeyBindSystem::isFixedBinding(const std::string &action) const {
  for (auto &a : m_actions) {
    if (a.name == action)
      return a.fixedBinding;
  }
  return false;
}

std::string
KeyBindSystem::checkConflict(BindInputType type, int key, int modifiers,
                             const std::string &excludeAction) const {
  for (auto &b : m_bindings) {
    if (b.inputType == type && b.key == key && b.modifiers == modifiers &&
        b.action != excludeAction) {
      return b.action;
    }
  }
  return "";
}

// ============================================================================
// Formatting
// ============================================================================
std::string KeyBindSystem::formatBinding(const KeyBinding &b) {
  std::string s;
  if (b.modifiers & BIND_MOD_CTRL)
    s += "Ctrl+";
  if (b.modifiers & BIND_MOD_SHIFT)
    s += "Shift+";
  if (b.modifiers & BIND_MOD_ALT)
    s += "Alt+";
  // 拉丁语系各成分之间要空格, 中文直接连读("左键双击")
  const char *sep =
      I18n::instance().currentLanguageCode().compare(0, 2, "zh") == 0 ? "" : " ";
  if (b.inputType == BindInputType::Keyboard) {
    s += keyName(b.key);
  } else if (b.inputType == BindInputType::Mouse) {
    s += mouseButtonName(b.key);
  } else if (b.inputType == BindInputType::Wheel) {
    s += (b.key == FCC_WHEEL_UP) ? _("滚轮上") : _("滚轮下");
  } else if (b.inputType == BindInputType::Gesture) {
    s += mouseButtonName(FCC_GESTURE_BTN(b.key));
    s += sep;
    s += gestureName(FCC_GESTURE_OF(b.key));
  } else if (b.inputType == BindInputType::Pen ||
             b.inputType == BindInputType::Touch) {
    s += inputTypeName(b.inputType);
    s += sep;
    s += gestureName(FCC_GESTURE_OF(b.key));
  } else if (b.inputType == BindInputType::Gamepad) {
    s += inputTypeName(b.inputType);
    s += sep;
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", b.key);
    s += buf;
  }
  return s;
}

const char *KeyBindSystem::keyName(int glfwKey) {
  if (glfwKey >= GLFW_KEY_A && glfwKey <= GLFW_KEY_Z) {
    static char buf[2];
    buf[0] = (char)glfwKey;
    buf[1] = 0;
    return buf;
  }
  if (glfwKey >= GLFW_KEY_0 && glfwKey <= GLFW_KEY_9) {
    static char buf[2];
    buf[0] = (char)glfwKey;
    buf[1] = 0;
    return buf;
  }
  if (glfwKey >= GLFW_KEY_F1 && glfwKey <= GLFW_KEY_F12) {
    static char buf[8];
    snprintf(buf, sizeof(buf), "F%d", glfwKey - GLFW_KEY_F1 + 1);
    return buf;
  }
  switch (glfwKey) {
  case GLFW_KEY_SPACE:
    return "Space";
  case GLFW_KEY_ESCAPE:
    return "Esc";
  case GLFW_KEY_ENTER:
    return "Enter";
  case GLFW_KEY_TAB:
    return "Tab";
  case GLFW_KEY_BACKSPACE:
    return "Backspace";
  case GLFW_KEY_INSERT:
    return "Insert";
  case GLFW_KEY_DELETE:
    return "Delete";
  case GLFW_KEY_RIGHT:
    return "→";
  case GLFW_KEY_LEFT:
    return "←";
  case GLFW_KEY_DOWN:
    return "↓";
  case GLFW_KEY_UP:
    return "↑";
  case GLFW_KEY_PAGE_UP:
    return "PageUp";
  case GLFW_KEY_PAGE_DOWN:
    return "PageDown";
  case GLFW_KEY_HOME:
    return "Home";
  case GLFW_KEY_END:
    return "End";
  case GLFW_KEY_CAPS_LOCK:
    return "CapsLock";
  case FCC_KEY_MEDIA_PLAY_PAUSE:
    return "MediaPlay";
  case FCC_KEY_MEDIA_PREV_TRACK:
    return "MediaPrev";
  case FCC_KEY_MEDIA_NEXT_TRACK:
    return "MediaNext";
  case FCC_KEY_VOLUME_UP:
    return "VolUp";
  case FCC_KEY_VOLUME_DOWN:
    return "VolDown";
  case FCC_KEY_VOLUME_MUTE:
    return "VolMute";
  default:
    return "?";
  }
}

int KeyBindSystem::parseKey(const std::string &name) {
  if (name.empty())
    return 0;
  if (name.size() == 1) {
    char c = name[0];
    if (c >= 'A' && c <= 'Z')
      return c;
    if (c >= 'a' && c <= 'z')
      return c - 32;
    if (c >= '0' && c <= '9')
      return c;
  }
  if (name[0] == 'F' && name.size() <= 3) {
    int n = atoi(name.c_str() + 1);
    if (n >= 1 && n <= 12)
      return GLFW_KEY_F1 + n - 1;
  }
  if (name == "Space")
    return GLFW_KEY_SPACE;
  if (name == "Esc")
    return GLFW_KEY_ESCAPE;
  if (name == "Enter")
    return GLFW_KEY_ENTER;
  if (name == "Tab")
    return GLFW_KEY_TAB;
  if (name == "Home")
    return GLFW_KEY_HOME;
  if (name == "End")
    return GLFW_KEY_END;
  if (name == "PageUp")
    return GLFW_KEY_PAGE_UP;
  if (name == "PageDown")
    return GLFW_KEY_PAGE_DOWN;
  return 0;
}

const char *KeyBindSystem::mouseButtonName(int button) {
  switch (button) {
  case 0:
    return _("左键");
  case 1:
    return _("右键");
  case 2:
    return _("中键");
  case 3:
    return _("侧键1");
  case 4:
    return _("侧键2");
  default:
    return "?";
  }
}

int KeyBindSystem::parseMouseButton(const std::string &name) {
  if (name == "左键" || name == "LMB" || name == "Left")
    return 0;
  if (name == "右键" || name == "RMB" || name == "Right")
    return 1;
  if (name == "中键" || name == "MMB" || name == "Middle")
    return 2;
  if (name == "X1" || name == "Side1")
    return 3;
  if (name == "X2" || name == "Side2")
    return 4;
  return -1;
}

const char *KeyBindSystem::gestureName(int gestureCode) {
  switch (gestureCode) {
  case FCC_GESTURE_CLICK:
    return _("点击");
  case FCC_GESTURE_DOUBLECLICK:
    return _("双击");
  case FCC_GESTURE_LONGPRESS:
    return _("长按");
  case FCC_GESTURE_DRAG:
    return _("拖动");
  default:
    return "?";
  }
}

const char *KeyBindSystem::inputTypeName(BindInputType t) {
  switch (t) {
  case BindInputType::Keyboard:
    return _("键盘");
  case BindInputType::Mouse:
    return _("鼠标键");
  case BindInputType::Wheel:
    return _("滚轮");
  case BindInputType::Gesture:
    return _("鼠标手势");
  case BindInputType::Pen:
    return _("手写笔");
  case BindInputType::Touch:
    return _("触摸");
  case BindInputType::Gamepad:
    return _("手柄");
  default:
    return "?";
  }
}

std::string KeyBindSystem::modifierString(int mods) {
  std::string s;
  if (mods & BIND_MOD_CTRL)
    s += "Ctrl+";
  if (mods & BIND_MOD_SHIFT)
    s += "Shift+";
  if (mods & BIND_MOD_ALT)
    s += "Alt+";
  return s;
}

int KeyBindSystem::parseModifiers(const std::string &s) {
  int mods = 0;
  if (s.find("Ctrl") != std::string::npos)
    mods |= BIND_MOD_CTRL;
  if (s.find("Shift") != std::string::npos)
    mods |= BIND_MOD_SHIFT;
  if (s.find("Alt") != std::string::npos)
    mods |= BIND_MOD_ALT;
  return mods;
}

// ============================================================================
// Capture mode
// ============================================================================
void KeyBindSystem::startCapture(const std::string &action) {
  m_capturing = true;
  m_capturingAction = action;
}

void KeyBindSystem::cancelCapture() {
  m_capturing = false;
  m_capturingAction.clear();
}

void KeyBindSystem::onCaptureInput(BindInputType type, int key, int modifiers) {
  if (!m_capturing)
    return;
  // 限制同一操作最多3个绑定
  int count = 0;
  for (auto &b : m_bindings) {
    if (b.action == m_capturingAction)
      count++;
  }
  if (count >= 3) {
    m_capturing = false;
    m_capturingAction.clear();
    return;
  }
  KeyBinding b;
  b.inputType = type;
  b.key = key;
  b.modifiers = modifiers;
  b.action = m_capturingAction;
  b.description = formatBinding(b);

  // 检查是否已存在完全相同的绑定（相同type+key+mods+action），避免重复
  for (auto &existing : m_bindings) {
    if (existing.inputType == type && existing.key == key &&
        existing.modifiers == modifiers &&
        existing.action == m_capturingAction) {
      // 完全相同的绑定已存在，不重复添加
      m_capturing = false;
      m_capturingAction.clear();
      return;
    }
  }

  // 允许按键冲突：同一组合(type+key+mods)可以绑定到不同action
  // 多个action共享同一按键时，按键会同时触发所有绑定的操作
  addBinding(b);
  settingsSave();
  m_capturing = false;
  m_capturingAction.clear();
}

// ============================================================================
// ImGui tab rendering
// ============================================================================
void KeyBindSystem::renderTab() {
  // 内层滚动区域（内容超出时自动显示滚动条）
  ImGui::BeginChild("##keybind_scroll", ImVec2(0, 0), false);

  // (#3049 序3, #15416) 通用输入方式：捕获接受键盘/鼠标键/滚轮/鼠标手势/
  // 手写笔/触摸(手柄与传感器为预留接口)。点「添加」后按下或做出手势即绑定；
  // UI面板上的点击不参与捕获(那是操作控件本身)。
  ImGui::TextWrapped("%s", _("捕获输入方式：键盘按键 / 鼠标键 / 滚轮 / "
                             "点击·双击·长按·拖动等手势（面板上的点击不计）"));
  ImGui::Spacing();

  float contentW = ImGui::GetWindowContentRegionMax().x -
                   ImGui::GetWindowContentRegionMin().x;
  float descW = std::max(180.0f, contentW * 0.45f);

  // 使用Columns实现两栏自适应布局：左栏=描述，右栏=绑定+按钮
  // 右栏宽度自动=窗口内容宽度-descW，拖拽窗口时自动适应
  ImGui::Columns(2, "##keybind_cols", false);
  ImGui::SetColumnWidth(0, descW);

  std::string currentCategory;
  for (auto &act : m_actions) {
    if (act.hidden) continue;  // 隐藏action不渲染(#2629付费分类)
    if (act.category != currentCategory) {
      currentCategory = act.category;
      // 分类标题跨两栏
      ImGui::NextColumn();
      ImGui::NextColumn();
      ImGui::Separator();
      ImGui::TextColored(getAccentColor(), "%s",
                         _(currentCategory.c_str()));
      // (#3399) 本类别恢复默认(与设置各标签页「恢复默认」按钮同位置风格)
      ImGui::SameLine(0, 20);
      std::string restoreId =
          std::string(_("恢复默认##restore_")) + currentCategory;
      if (ImGui::SmallButton(restoreId.c_str()))
        restoreCategoryDefaults(currentCategory);
      ImGui::Separator();
      ImGui::NextColumn();
      ImGui::NextColumn();
    }

    ImGui::PushID(act.name.c_str());

    // 收集此action的所有绑定索引
    std::vector<int> bindIndices;
    for (int i = 0; i < (int)m_bindings.size(); i++) {
      if (m_bindings[i].action == act.name)
        bindIndices.push_back(i);
    }
    int bindCount = (int)bindIndices.size();

    // === 左栏：描述 ===
    ImGui::AlignTextToFramePadding();
    // 描述文字如果太长，截断到列宽
    std::string descTrunc = _(act.description.c_str());
    ImVec2 descSize =
        ImGui::CalcTextSize(descTrunc.c_str(), nullptr, false, descW - 8);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + descW - 8);
    ImGui::TextWrapped("%s", descTrunc.c_str());
    ImGui::PopTextWrapPos();

    // === 右栏：绑定列表 + 按钮 ===
    ImGui::NextColumn();

    bool gotoNext = false;

    if (bindCount > 0) {
      for (int bi = 0; bi < bindCount; bi++) {
        int i = bindIndices[bi];
        std::string label = formatBinding(m_bindings[i]);
        std::string conflict =
            checkConflict(m_bindings[i].inputType, m_bindings[i].key,
                          m_bindings[i].modifiers, act.name);

        if (act.fixedBinding) {
          ImGui::AlignTextToFramePadding();
          ImGui::TextDisabled("[%s]", label.c_str());
        } else if (!conflict.empty()) {
          ImGui::AlignTextToFramePadding();
          ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1), "%s", label.c_str());
          if (ImGui::IsItemHovered()) {
            std::string conflictDesc = conflict;
            for (auto &a : m_actions) {
              if (a.name == conflict) {
                conflictDesc = _(a.description.c_str());
                break;
              }
            }
            // (#2893) 冲突描述动态 → 稳定身份键「共享按键」(词表已有词条)
            uiTipKey("共享按键", "%s: %s", _("共享按键"), conflictDesc.c_str());
          }
        } else {
          ImGui::AlignTextToFramePadding();
          ImGui::TextUnformatted(label.c_str());
        }

        // 每个非固定绑定后面一个删除按钮
        if (!act.fixedBinding) {
          ImGui::SameLine(0, 6);
          ImGui::PushID(i);
          std::string delLabel =
              std::string(_("删除")) + "##del_" + std::to_string(i);
          if (ImGui::SmallButton(delLabel.c_str())) {
            removeBinding(i);
            settingsSave();
            ImGui::PopID();
            gotoNext = true;
            break;
          }
          ImGui::PopID();
        }
      }
    }

    if (gotoNext) {
      ImGui::NextColumn();
      ImGui::PopID();
      continue;
    }

    // 非固定操作：添加按钮（最多3个绑定）
    if (!act.fixedBinding) {
      if (m_capturing && m_capturingAction == act.name) {
        if (bindCount > 0)
          ImGui::SameLine(0, 8);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(1, 1, 0, 1), "%s", _("按键中..."));
        ImGui::SameLine(0, 4);
        if (ImGui::SmallButton(
                (std::string(_("取消")) + "##cancel_" + act.name).c_str())) {
          cancelCapture();
        }
      } else if (bindCount < 3) {
        if (bindCount > 0)
          ImGui::SameLine(0, 8);
        if (ImGui::SmallButton(
                (std::string(_("添加")) + "##add_" + act.name).c_str())) {
          startCapture(act.name);
        }
      }
    }

    ImGui::NextColumn();
    ImGui::PopID();
  }

  // 恢复单栏
  ImGui::Columns(1);
  ImGui::EndChild();

  // ========== 不可配置操作说明（help） ==========
  ImGui::Spacing();
  ImGui::Separator();
  ImGui::TextColored(getAccentColor(), "%s",
                     _("以下操作无法在键鼠设置中修改"));
  ImGui::Separator();

  // 使用Child确保固定区域可滚动
  ImGui::BeginChild("##help_area", ImVec2(0, 200), true);
  ImGui::TextWrapped("- %s",
                     _("左键拖拽: 拖拽图片平移（始终绑定左键，不可修改）"));
  ImGui::TextWrapped(
      "- %s", _("右键绘制曲线: "
                "线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"));
  ImGui::TextWrapped(
      "- %s", _("曲线拖拽时滚轮: "
                "拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"));
  ImGui::TextWrapped("- %s", _("F1: 固定打开键鼠设置界面（不可修改）"));
  ImGui::TextWrapped(
      "- %s", _("Esc: 同时绑定「关闭弹出窗口」和「退出程序」。"
                "有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"));
  ImGui::EndChild();
}

// ============================================================================
// Plugin action support
// ============================================================================
void KeyBindSystem::registerPluginAction(const std::string& actionId,
                                          const std::string& label,
                                          const std::string& category,
                                          void (*callback)(const char*, void*),
                                          void* userdata) {
  // Check if action already exists
  for (auto& a : m_actions) {
    if (a.name == actionId) {
      // Update callback
      m_pluginCallbacks[actionId] = {callback, userdata};
      dbgPrint("[键鼠] 插件动作已更新: %s\n", actionId.c_str());
      return;
    }
  }
  // Add new action
  m_actions.push_back({actionId, label, category, false});
  m_pluginCallbacks[actionId] = {callback, userdata};
  dbgPrint("[键鼠] 插件动作已注册: %s (%s)\n", actionId.c_str(), label.c_str());
}

void KeyBindSystem::registerPluginBinding(const std::string& actionId,
                                           BindInputType inputType, int key,
                                           int modifiers,
                                           const std::string& display) {
  // If user has already customized bindings for this action (loaded from JSON),
  // don't add the default binding
  bool hasExisting = false;
  for (auto& b : m_bindings) {
    if (b.action == actionId) {
      hasExisting = true;
      break;
    }
  }
  if (hasExisting) return;  // User has customized, respect their settings

  KeyBinding b{inputType, key, modifiers, actionId, display};
  m_bindings.push_back(b);
  dbgPrint("[键鼠] 插件绑定已注册: %s → %s\n", actionId.c_str(), display.c_str());
}

bool KeyBindSystem::executePluginAction(const std::string& actionId) {
  auto it = m_pluginCallbacks.find(actionId);
  if (it == m_pluginCallbacks.end() || !it->second.callback)
    return false;
  it->second.callback(actionId.c_str(), it->second.userdata);
  return true;
}

bool KeyBindSystem::isPluginAction(const std::string& actionId) const {
  bool found = m_pluginCallbacks.find(actionId) != m_pluginCallbacks.end();
  return found;
}
