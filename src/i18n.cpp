// ============================================================================
// fcc i18n — Multi-language implementation
// ============================================================================
#include "i18n.h"
#include "log.h"

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using json = nlohmann::json;

I18n &I18n::instance() {
  static I18n inst;
  return inst;
}

I18n::I18n() { initDefaults(); }

void I18n::initDefaults() {
  // Built-in default translations for 5 languages
  // Keys are the Chinese text (serves as both key and zh_CN fallback)

  // ---- 简体中文 (zh_CN) — keys ARE the Chinese text, so identity mapping ----
  {
    LanguageData &ld = m_languages["zh_CN"];
    ld.code = "zh_CN";
    ld.name = "简体中文";
    // Non-Chinese keys need explicit zh_CN translations
    auto &t = ld.translations;
    t["ON"] = "开";
    t["OFF"] = "关";
    t["OK"] = "正常";
    t["FAIL"] = "失败";
    t["视图变换"] = "旋转缩放";
    // 布料→布料 (zh_CN only)
    t["布料"] = "布料";
    t["布料开关"] = "布料模拟";
    t["布料: 开"] = "布料: 开";
    t["布料: 关"] = "布料: 关";
    t["布料质量"] = "布料质量";
    t["布料网格"] = "布料网格";
    t["布料初始与交互"] = "布料初始与交互";
    t["切换布料物理开关"] = "切换布料物理开关";
    // 全图布料→全图布料 (zh_CN only)
    t["全图布料"] = "全图布料";
    t["全图布料开关"] = "全图布料";
    t["全图布料: 开"] = "全图布料: 开";
    t["全图布料: 关"] = "全图布料: 关";
    t["全图布料网格"] = "全图布料网格";
    t["全图布料质量"] = "全图布料质量";
    t["全图布料阻尼"] = "全图布料阻尼";
    t["全图布料刚度"] = "全图布料刚度";
    t["全图布料弹簧"] = "全图布料弹簧";
    t["全图布料拖拽惯性"] = "全图布料拖拽惯性";
    t["全图布料初始与交互"] = "全图布料初始与交互";
    t["全图布料初始冲量"] = "全图布料初始冲量";
    t["全图布料最大拉伸"] = "全图布料最大拉伸";
    t["全图布料右键单击冲量"] = "全图布料右键单击冲量";
    t["全图布料右键冲量半径"] = "全图布料右键冲量半径";
    t["全图布料右键拖拽截断"] = "全图布料右键拖拽截断";
    t["全图布料右键拖拽半径"] = "全图布料右键拖拽半径";
    t["全图布料右键拖拽力度"] = "全图布料右键拖拽力度";
    t["切换全图布料物理开关"] = "切换全图布料物理开关";
    // 软体编辑→线框编辑 (zh_CN)
    t["线框编辑"] = "线框编辑";
    t["隐藏线框编辑"] = "隐藏线框编辑";
    t["恢复默认"] = "恢复默认";
    t["关于"] = "关于";
    t["软件简介"] = "软件简介";
    t["主要特性"] = "主要特性";
    t["版权声明"] = "版权声明";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频"
      "播放"
      "等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] =
        "风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视"
        "频播"
        "放等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。";
    t["高性能图片浏览，后台预加载"] = "高性能图片浏览，后台预加载";
    t["布料物理引擎，果冻质感交互"] = "布料物理引擎，果冻质感交互";
    t["全图布料模拟，真实拖拽惯性"] = "全图布料模拟，真实拖拽惯性";
    t["微风效果，随机力模拟自然风"] = "微风效果，随机力模拟自然风";
    t["MPV视频播放，支持字幕/音轨/声道"] = "MPV视频播放，支持字幕/音轨/声道";
    t["多语言界面（中/英/日/法/德/西/繁）"] =
        "多语言界面（中/英/日/法/德/西/繁）";
    t["插件系统，纯DLL第三方扩展"] = "插件系统，纯DLL第三方扩展";
    t["文件关联，支持图片和视频格式"] = "文件关联，支持图片和视频格式";
    t["版权所有 © 2024-2026 风吹吹 (Flow See See)。保留所有权利。"] =
        "版权所有 © 2024-2026 风吹吹 (Flow See See)。保留所有权利。";
    t["本软件使用以下开源库：ImGui、GLFW、FreeType、nlohmann/"
      "json、mpv（LGPLv2.1+）。感谢开源社区的贡献。"] =
        "本软件使用以下开源库：ImGui、GLFW、FreeType、nlohmann/"
        "json、mpv（LGPLv2.1+）。感谢开源社区的贡献。";
    t["本软件按\"原样\"提供，不附带任何明示或暗示的担保。作者不对因使用本软件而"
      "产生的任何直接或间接损失承担责任。"] =
        "本软件按\"原样\"提供，不附带任何明示或暗示的担保。作者不对因使用本软件"
        "而产生的任何直接或间接损失承担责任。";
    t["版本: %s  编译时间: %s %s"] = "版本: %s  编译时间: %s %s";
    // 右键菜单：曲线→线框 (zh_CN only)
    t["复制曲线"] = "复制线框";
    t["剪切曲线"] = "剪切线框";
    t["粘贴曲线"] = "粘贴线框";
    t["删除曲线"] = "删除线框";
    t["删除选中曲线"] = "删除选中线框";
    t["删除所有曲线"] = "删除所有线框";
    t["鼠标在控制点上时打开局部物体参数"] = "鼠标在控制点上时打开局部物体参数";
    t["打开全图物理参数"] = "打开全图物理参数";
    t["已复制曲线"] = "已复制线框";
    t["已剪切曲线"] = "已剪切线框";
    t["已粘贴曲线"] = "已粘贴线框";
    t["曲线已删除"] = "线框已删除";
    t["所有曲线已删除"] = "所有线框已删除";
    t["无曲线可复制"] = "无线框可复制";
    t["无曲线可剪切"] = "无线框可剪切";
    // 物理参数面板 (zh_CN)
    t["物理参数"] = "物理参数";
    t["全图物理参数"] = "全图物理参数";
    t["当前图片"] = "当前图片";
    t["重置为全局默认"] = "重置为全局默认";
    t["清除本图参数"] = "清除本图参数";
    t["右键交互"] = "右键交互";
    // 线框独立物理参数窗口
    t["线框物理参数"] = "线框物理参数";
    t["局部物体参数"] = "局部物体参数";
    t["线框"] = "线框";
    t["启用独立物理参数"] = "启用独立物理参数";
    t["质量系数"] = "质量系数";
    t["阻尼"] = "阻尼";
    t["距离刚度"] = "距离刚度";
    t["清除"] = "清除";
    t["未启用独立参数，使用全局/本图设置"] = "未启用独立参数，使用全局/本图设置";
  }

  // Helper macro for concise translation tables
  // ---- English (en_US) ----
  {
    LanguageData &ld = m_languages["en_US"];
    ld.code = "en_US";
    ld.name = "English";
    auto &t = ld.translations;
    // Toasts
    t["已保存"] = "Saved";
    t["已复制曲线"] = "Curve copied";
    t["已剪切曲线"] = "Curve cut";
    t["已粘贴曲线"] = "Curve pasted";
    t["重做"] = "Redo";
    t["撤销"] = "Undo";
    t["软体编辑"] = "Soft body edit";
    t["右键拖拽"] = "Right-drag";
    t["微风开"] = "Wind: On";
    t["微风关"] = "Wind: Off";
    t["曲线已删除"] = "Curve deleted";
    t["所有曲线已删除"] = "All curves deleted";
    t["暂停"] = "Pause";
    t["播放"] = "Play";
    t["静音"] = "Muted";
    t["删除失败"] = "Delete failed";
    t["不支持视频格式转换"] = "Video conversion not supported";
    t["无曲线可复制"] = "No curve to copy";
    t["剪贴板为空"] = "Clipboard empty";
    t["无曲线可剪切"] = "No curve to cut";
    t["已添加圆形"] = "Circle added";
    t["已添加曲线"] = "Curve added";
    // 物理参数面板
    t["物理参数"] = "Physics Parameters";
    t["全图物理参数"] = "Global Physics";
    t["当前图片"] = "Current image";
    t["重置为全局默认"] = "Reset to global default";
    t["清除本图参数"] = "Clear per-image params";
    t["右键交互"] = "Right-click interaction";
    // 线框独立物理参数窗口
    t["线框物理参数"] = "Curve Physics";
    t["局部物体参数"] = "Local Object Params";
    t["线框"] = "Curve";
    t["启用独立物理参数"] = "Enable independent physics";
    t["质量系数"] = "Mass factor";
    t["阻尼"] = "Damping";
    t["距离刚度"] = "Distance stiffness";
    t["清除"] = "Clear";
    t["未启用独立参数，使用全局/本图设置"] = "Independent params disabled, using global/per-image settings";
    t["无图片可保存"] = "No image to save";
    t["解码失败"] = "Decode failed";
    t["驻留模式: 开"] = "Resident: On";
    t["驻留模式: 关"] = "Resident: Off";
    t["滚轮缩放"] = "Wheel: Zoom";
    t["滚轮切换"] = "Wheel: Switch";
    // Common UI
    t["设置"] = "Settings";
    t["关闭"] = "Close";
    t["确定"] = "OK";
    t["取消"] = "Cancel";
    t["应用"] = "Apply";
    t["重置"] = "Reset";
    t["语言"] = "Language";
    t["显示"] = "Display";
    t["常规"] = "General";
    t["文件关联"] = "File Association";
    t["关联图片文件"] = "Associate image files";
    t["启动时自动注册图片关联"] = "Auto-register image association on startup";
    t["关联视频文件"] = "Associate video files";
    t["启动时自动注册视频关联"] = "Auto-register video association on startup";
    t["缩放"] = "Zoom";
    t["阴影"] = "Shadow";
    t["交互"] = "Interaction";
    t["窗口"] = "Window";
    t["插件"] = "Plugins";
    t["视频"] = "Video";
    t["布料"] = "Soft body";
    t["全图布料"] = "Cloth";
    t["物理"] = "Physics";
    t["微风"] = "Wind";
    t["导航"] = "Navigation";
    t["视图"] = "View";
    t["编辑"] = "Edit";
    t["媒体"] = "Media";
    t["退出程序"] = "Exit";
    t["下一张"] = "Next";
    t["上一张"] = "Previous";
    t["旋转90度"] = "Rotate 90°";
    t["键鼠设置"] = "Key/Mouse";
    // Context menu items
    t["视图变换"] = "Transform";
    t["顺时针旋转90°"] = "Rotate CW 90°";
    t["逆时针旋转90°"] = "Rotate CCW 90°";
    t["放大"] = "Zoom In";
    t["缩小"] = "Zoom Out";
    t["切换全屏"] = "Toggle Fullscreen";
    t["原始尺寸"] = "Original Size";
    t["视频控制"] = "Video Controls";
    t["播放"] = "Play";
    t["暂停"] = "Pause";
    t["后退 5秒"] = "Rewind 5s";
    t["前进 5秒"] = "Forward 5s";
    t["加速"] = "Speed Up";
    t["减速"] = "Slow Down";
    t["驻留模式"] = "Resident Mode";
    t["退出驻留模式"] = "Exit Resident Mode";
    t["隐藏线框编辑"] = "Hide Wireframe Edit";
    t["线框编辑"] = "Wireframe Edit";
    t["视频截帧"] = "Video Frame Capture";
    t["留空=用户图片目录"] = "Empty = user Pictures folder";
    t["浏览..."] = "Browse...";
    t["复制文件"] = "Copy File";
    t["格式转换"] = "Convert Format";
    t["ON"] = "ON";
    t["OFF"] = "OFF";
    t["OK"] = "OK";
    t["FAIL"] = "FAIL";
    t["删除文件"] = "Delete File";
    t["已复制"] = "Copied";
    t["已删除"] = "Deleted";
    t["设置"] = "Settings";
    t["添加"] = "Add";
    t["删除"] = "Remove";
    t["按键中...(Esc取消)"] = "Press key... (Esc to cancel)";
    // Settings labels
    t["阴影开关"] = "Shadow";
    t["预加载数量"] = "Preload count";
    t["边距比例"] = "Fit margin";
    t["网格细分"] = "Mesh divisions";
    t["模糊半径"] = "Blur radius";
    t["不透明度"] = "Opacity";
    t["扩散范围"] = "Spread";
    t["信息栏时长(ms)"] = "Info bar (ms)";
    t["最小缩放"] = "Min scale";
    t["缩放速度"] = "Zoom speed";
    t["滚轮步进"] = "Wheel step";
    t["键盘步进"] = "Keyboard step";
    t["Ctrl缩放速度"] = "Ctrl zoom speed";
    t["动画时长"] = "Anim duration";
    t["点击阈值(ms)"] = "Click threshold (ms)";
    t["拖拽阈值"] = "Drag threshold";
    t["长按延迟(秒)"] = "Hold delay (s)";
    t["连续切图速率"] = "Repeat rate";
    t["JPEG质量"] = "JPEG quality";
    t["面板高度"] = "Panel height";
    t["弹出提示时长(秒)"] = "Toast duration(s)";
    t["歌词显示"] = "Lyrics display";
    t["歌词字号"] = "Lyrics font size";
    t["歌词字体"] = "Lyrics font";
    t["歌词颜色"] = "Lyrics color";
    t["阴影颜色"] = "Shadow color";
    t["布料开关"] = "Soft body";
    t["重力加速度"] = "Gravity";
    t["物理帧率"] = "Physics FPS";
    t["物理缩放"] = "Physics scale";
    t["布料质量"] = "Soft body mass";
    t["布料网格"] = "Soft body mesh";
    t["约束迭代"] = "Constraint iter";
    t["阻尼比"] = "Damping";
    t["刚度"] = "Stiffness";
    t["弹簧刚度"] = "Spring K";
    t["穹顶高度"] = "Dome height";
    t["碰撞迭代"] = "Collision iter";
    t["布料初始与交互"] = "Soft body impulse & interaction";
    t["初始冲量"] = "Initial impulse";
    t["戳刺力度"] = "Poke strength";
    t["拖拽惯性"] = "Drag inertia";
    t["嵌套质量倍率"] = "Nested mass mult";
    t["最大拉伸"] = "Max stretch";
    t["右键单击冲量"] = "RMB click impulse";
    t["右键冲量半径"] = "RMB impulse radius";
    t["右键拖拽截断"] = "RMB drag break";
    t["右键拖拽半径"] = "RMB drag radius";
    t["右键拖拽力度"] = "RMB drag strength";
    t["全图布料开关"] = "Cloth";
    t["全图布料网格"] = "Cloth mesh";
    t["全图布料质量"] = "Cloth mass";
    t["全图布料阻尼"] = "Cloth damping";
    t["全图布料刚度"] = "Cloth stiffness";
    t["全图布料弹簧"] = "Cloth spring";
    t["全图布料拖拽惯性"] = "Cloth drag inertia";
    t["全图布料初始与交互"] = "Cloth impulse & interaction";
    t["全图布料初始冲量"] = "Cloth initial impulse";
    t["全图布料最大拉伸"] = "Cloth max stretch";
    t["全图布料右键单击冲量"] = "Cloth RMB click impulse";
    t["全图布料右键冲量半径"] = "Cloth RMB impulse radius";
    t["全图布料右键拖拽截断"] = "Cloth RMB drag break";
    t["全图布料右键拖拽半径"] = "Cloth RMB drag radius";
    t["全图布料右键拖拽力度"] = "Cloth RMB drag strength";
    t["微风开关"] = "Wind";
    t["间隔最小(秒)"] = "Interval min (s)";
    t["间隔最大(秒)"] = "Interval max (s)";
    t["力度最小"] = "Force min";
    t["力度最大"] = "Force max";
    t["持续时间(秒)"] = "Duration (s)";
    t["方向"] = "Direction";
    t["波纹波长"] = "Ripple wavelength";
    t["波纹频率"] = "Ripple frequency";
    t["插件开关"] = "Plugin switches";
    t["MPV视频插件"] = "MPV video plugin";
    t["插件设置已更改，重启程序后生效"] =
        "Plugin settings changed. Restart to take effect.";
    t["OpenCV SR插件"] = "OpenCV SR plugin";
    t["已加载插件"] = "Loaded plugins";
    t["  无"] = "  None";
    t["插件由独立DLL提供，放于exe同目录plugins子目录"] =
        "Plugins are separate DLLs in the plugins subdirectory";
    t["插件API参考 v1"] = "Plugin API Reference v1";
    t["供第三方开发者参考 —— 纯DLL插件，无需fcc头文件"] =
        "For third-party developers — pure DLL plugins";
    t["入口函数"] = "Entry Point";
    t["插件分类"] = "Plugin Categories";
    t["宿主回调"] = "Host Callbacks";
    t["视频插件接口"] = "Video Plugin Interface";
    t["图像处理插件接口"] = "Image Processing Plugin Interface";
    t["最小示例插件"] = "Minimal Example Plugin";
    t["设置改变即时生效，Esc关闭"] = "Changes apply instantly, Esc to close";
    t["垂直同步"] = "V-Sync";
    t["信息栏显示FPS"] = "Show FPS in info bar";
    t["最大帧率(200=不限)"] = "Max FPS (200=unlimited)";
    t["鼠标隐藏延迟(秒,最大=不隐藏)"] = "Cursor hide delay(s,max=never)";
    t["小图跳过阈值"] = "Small img skip ratio";
    t["右键长按判定(秒)"] = "RMB hold duration(s)";
    t["贝塞尔控制点数"] = "Bezier control pts";
    t["控制点半径"] = "Handle radius";
    t["驻留长按(秒)"] = "Resident hold(s)";
    t["长按上限(秒)"] = "Long press max(s)";
    t["贝塞尔曲线"] = "Bezier Curve";
    t["恢复默认"] = "Restore Defaults";
    t["关于"] = "About";
    t["软件简介"] = "Overview";
    t["主要特性"] = "Key Features";
    t["版权声明"] = "Copyright";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频"
      "播放"
      "等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] =
        "Flow See See is a high-performance image viewer featuring soft body physics, "
        "cloth simulation, wind effects, and video playback. Built on ImGui "
        "and DirectX 11 for a smooth interactive experience.";
    t["高性能图片浏览，后台预加载"] =
        "High-performance image browsing with background preloading";
    t["布料物理引擎，果冻质感交互"] =
        "Soft body physics engine with jelly-like interaction";
    t["全图布料模拟，真实拖拽惯性"] =
        "Full-image cloth simulation with realistic drag inertia";
    t["微风效果，随机力模拟自然风"] =
        "Wind effect with random force simulating natural breeze";
    t["MPV视频播放，支持字幕/音轨/声道"] =
        "MPV video playback with subtitle/audio/channel support";
    t["多语言界面（中/英/日/法/德/西/繁）"] =
        "Multilingual UI (CN/EN/JP/FR/DE/ES/TW)";
    t["插件系统，纯DLL第三方扩展"] =
        "Plugin system with pure DLL third-party extensions";
    t["文件关联，支持图片和视频格式"] =
        "File association for image and video formats";
    t["版权所有 © 2024-2026 风吹吹 (Flow See See)。保留所有权利。"] =
        "Copyright © 2024-2026 Flow See See. All rights reserved.";
    t["本软件使用以下开源库：ImGui、GLFW、FreeType、nlohmann/"
      "json、mpv（LGPLv2.1+）。感谢开源社区的贡献。"] =
        "This software uses the following open-source libraries: ImGui, GLFW, "
        "FreeType, nlohmann/json, mpv (LGPLv2.1+). Thanks to the open-source "
        "community.";
    t["本软件按\"原样\"提供，不附带任何明示或暗示的担保。作者不对因使用本软件而"
      "产生的任何直接或间接损失承担责任。"] =
        "This software is provided \"as is\" without any express or implied "
        "warranty. The author shall not be liable for any direct or indirect "
        "damages arising from the use of this software.";
    t["版本: %s  编译时间: %s %s"] = "Version: %s  Built: %s %s";
    // Keybind categories
    t["鼠标"] = "Mouse";
    // Keybind action descriptions
    t["导航到下一张图片"] = "Navigate to next image";
    t["导航到上一张图片"] = "Navigate to previous image";
    t["音乐模式下一张封面"] = "Next music cover";
    t["音乐模式上一张封面"] = "Previous music cover";
    t["音乐封面"] = "Music Cover";
    t["放大图片"] = "Zoom in";
    t["缩小图片"] = "Zoom out";
    t["微调图片位置向左"] = "Nudge image left";
    t["微调图片位置向右"] = "Nudge image right";
    t["微调图片位置向上"] = "Nudge image up";
    t["微调图片位置向下"] = "Nudge image down";
    t["视频后退5秒"] = "Seek video back 5s";
    t["视频前进5秒"] = "Seek video forward 5s";
    t["视频加速10%"] = "Video speed +10%";
    t["视频减速10%"] = "Video speed -10%";
    t["顺时针旋转90度"] = "Rotate 90° clockwise (R)";
    t["逆时针旋转90度"] = "Rotate 90° counter-clockwise";
    t["顺时针微调10度"] = "Rotate +10° fine";
    t["逆时针微调10度"] = "Rotate -10° fine";
    t["顺时针旋转90度-Ctrl方向键右"] = "Rotate 90° clockwise";
    t["逆时针旋转90度-Ctrl方向键左"] = "Rotate 90° counter-clockwise";
    t["另存为/格式转换"] = "Save as / convert format";
    t["复制曲线/文件到剪贴板"] = "Copy curve/file to clipboard";
    t["复制曲线"] = "Copy curve";
    t["剪切曲线"] = "Cut curve";
    t["粘贴曲线"] = "Paste curve";
    t["撤销操作"] = "Undo";
    t["重做操作"] = "Redo";
    t["删除选中曲线"] = "Delete selected curve (D)";
    t["删除曲线"] = "Delete Curve";
    t["删除所有曲线"] = "Delete all curves";
    t["鼠标在控制点上时打开局部物体参数"] = "Open local object params (hover over control point)";
    t["打开全图物理参数"] = "Open global physics params";
    t["移动当前文件到回收站"] = "Move file to recycle bin (Delete)";
    t["切换曲线覆盖层显示"] = "Toggle curve overlay (B)";
    t["切换微风效果"] = "Toggle wind effect (W)";
    t["切换布料物理开关"] = "Toggle soft body physics";
    t["切换全图布料物理开关"] = "Toggle cloth physics";
    t["布料: 开"] = "Soft body: On";
    t["布料: 关"] = "Soft body: Off";
    t["全图布料: 开"] = "Cloth: On";
    t["全图布料: 关"] = "Cloth: Off";
    t["视频截帧保存到图片目录"] = "Save video frame to Pictures";
    t["视频暂停/播放切换"] = "Video play/pause toggle (Space)";
    t["拖拽整条曲线而非单个控制点"] =
        "Drag entire curve instead of single point";
    t["对布料/全图布料施加深度冲击"] = "Apply depth impulse to soft body/cloth";
    t["右键拖拽布料/全图布料质点"] = "RMB drag soft body/cloth particles";
    t["媒体键：播放/暂停"] = "Media key: Play/Pause";
    t["媒体键：后退5秒"] = "Media key: Seek back 5s";
    t["媒体键：前进5秒"] = "Media key: Seek forward 5s";
    t["媒体键：音量增大"] = "Media key: Volume up";
    t["媒体键：音量减小"] = "Media key: Volume down";
    t["媒体键：静音切换"] = "Media key: Toggle mute";
    t["切换驻留模式"] = "Toggle resident mode (S)";
    t["退出程序"] = "Exit program";
    t["打开/关闭设置界面"] = "Open/close settings";
    t["打开键鼠设置界面"] = "Open/close keybind settings";
    t["冲突"] = "Conflict";
    t["共享按键"] = "Shared key";
    t["滚轮上"] = "Wheel Up";
    t["滚轮下"] = "Wheel Down";
    t["左键"] = "LMB";
    t["右键"] = "RMB";
    t["中键"] = "MMB";
    t["新绑定会自动替换同按键的旧绑定"] =
        "One key can trigger multiple actions";
    // Keybind help — fixed operations
    t["以下操作无法在键鼠设置中修改"] =
        "The following operations cannot be modified in keybind settings";
    t["左键拖拽: 拖拽图片平移（始终绑定左键，不可修改）"] =
        "LMB drag: Pan image (always bound to LMB, cannot be changed)";
    t["右键绘制曲线: "
      "线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] =
        "RMB draw: Drag to draw Bezier curves when wireframe visible (always "
        "bound to RMB)";
    t["右键长按: "
      "线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] =
        "RMB long-press: Toggle wireframe visibility (always bound to RMB)";
    t["曲线拖拽时滚轮: "
      "拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] =
        "Wheel during curve drag: Scale curve size while dragging "
        "(context-only, cannot be changed)";
    t["F1: 固定打开键鼠设置界面（不可修改）"] =
        "F1: Open keybind settings (fixed)";
    t["F10: 固定打开设置界面（不可修改）"] = "F10: Open settings (fixed)";
    t["Esc: 设置窗口打开时关闭窗口，否则退出程序（不可修改）"] =
        "Esc: Close settings window if open, otherwise exit (fixed)";
    // renderer.cpp + video_control_panel.cpp
    t[" [视频]"] = " [Video]";
    t[" [动图]"] = " [GIF]";
    t["  音量:%d%%"] = "  Vol:%d%%";
    t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1fs (%d%%)";
    t["  速度:%.0f%%"] = "  Speed:%.0f%%";
    t["  EDSR:处理中..."] = "  EDSR:Processing...";
    t[" [驻留]"] = " [Resident]";
    t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:驻留  R:旋转  B:显隐  "
      "D:删除  Esc:退出"] =
        "Wheel:Zoom  L/R:Navigate  RMB:Draw  LMB:Drag  S:Resident  R:Rotate  "
        "B:Toggle  D:Delete  Esc:Exit";
    t["风吹吹 v1.0"] = "Flow See See v1.0";
    t["音量: %d%%"] = "Vol: %d%%";
    t["字幕: 关闭"] = "Sub: Off";
    t["字幕: 未知"] = "Sub: Unknown";
    t["字幕: %s"] = "Sub: %s";
    t["字幕: [%s]"] = "Sub: [%s]";
    t["字幕: #%d"] = "Sub: #%d";
    t["配音: %s"] = "Audio: %s";
    t["配音: [%s]"] = "Audio: [%s]";
    t["配音: #%d"] = "Audio: #%d";
    t["配音: 默认"] = "Audio: Default";
    t["声道: 5.1环绕"] = "Ch: 5.1 Surround";
    t["声道: 7.1环绕"] = "Ch: 7.1 Surround";
    t["声道: 立体声"] = "Ch: Stereo";
    t["关闭字幕"] = "Subtitles Off";
    t["多声道 5.1"] = "Multich 5.1";
    t["立体声 2.0"] = "Stereo 2.0";
  }

  // ---- 日本語 (ja_JP) ----
  {
    LanguageData &ld = m_languages["ja_JP"];
    ld.code = "ja_JP";
    ld.name = "日本語";
    auto &t = ld.translations;
    t["已保存"] = "保存しました";
    t["已复制曲线"] = "曲線をコピー";
    t["已剪切曲线"] = "曲線を切り取り";
    t["已粘贴曲线"] = "曲線を貼り付け";
    t["重做"] = "やり直し";
    t["撤销"] = "元に戻す";
    t["软体编辑"] = "ソフト編集";
    t["右键拖拽"] = "右ドラッグ";
    t["微风开"] = "風: オン";
    t["微风关"] = "風: オフ";
    t["曲线已删除"] = "曲線を削除しました";
    t["所有曲线已删除"] = "全曲線を削除しました";
    t["暂停"] = "一時停止";
    t["播放"] = "再生";
    t["静音"] = "ミュート";
    t["删除失败"] = "削除失敗";
    t["不支持视频格式转换"] = "動画変換は未対応です";
    t["无曲线可复制"] = "コピーする曲線がありません";
    t["剪贴板为空"] = "クリップボードが空です";
    t["无曲线可剪切"] = "切り取る曲線がありません";
    t["已添加圆形"] = "円を追加しました";
    t["已添加曲线"] = "曲線を追加しました";
    // 物理参数面板
    t["物理参数"] = "物理パラメータ";
    t["全图物理参数"] = "全体物理パラメータ";
    t["当前图片"] = "現在の画像";
    t["重置为全局默认"] = "グローバル既定値にリセット";
    t["清除本图参数"] = "この画像のパラメータをクリア";
    t["右键交互"] = "右クリック操作";
    // 线框独立物理参数窗口
    t["线框物理参数"] = "曲線物理パラメータ";
    t["局部物体参数"] = "ローカル物体パラメータ";
    t["线框"] = "曲線";
    t["启用独立物理参数"] = "独立物理パラメータを有効化";
    t["质量系数"] = "質量係数";
    t["阻尼"] = "ダンピング";
    t["距离刚度"] = "距離剛性";
    t["清除"] = "クリア";
    t["未启用独立参数，使用全局/本图设置"] = "独立パラメータ無効、グローバル/画像設定を使用";
    t["无图片可保存"] = "保存する画像がありません";
    t["解码失败"] = "デコード失敗";
    t["驻留模式: 开"] = "常駐: オン";
    t["驻留模式: 关"] = "常駐: オフ";
    t["滚轮缩放"] = "ホイール: ズーム";
    t["滚轮切换"] = "ホイール: 切替";
    t["设置"] = "設定";
    t["关闭"] = "閉じる";
    t["语言"] = "言語";
    t["显示"] = "表示";
    t["常规"] = "全般";
    t["文件关联"] = "ファイル関連付け";
    t["关联图片文件"] = "画像ファイルを関連付ける";
    t["启动时自动注册图片关联"] = "起動時に画像の関連付けを自動登録";
    t["关联视频文件"] = "動画ファイルを関連付ける";
    t["启动时自动注册视频关联"] = "起動時に動画の関連付けを自動登録";
    t["缩放"] = "ズーム";
    t["阴影"] = "影";
    t["交互"] = "操作";
    t["窗口"] = "ウィンドウ";
    t["插件"] = "プラグイン";
    t["视频"] = "動画";
    t["布料"] = "ソフト";
    t["全图布料"] = "クロス";
    t["物理"] = "物理";
    t["微风"] = "風";
    t["导航"] = "ナビ";
    t["视图"] = "ビュー";
    t["编辑"] = "編集";
    t["媒体"] = "メディア";
    t["退出程序"] = "終了";
    t["下一张"] = "次の画像";
    t["上一张"] = "前の画像";
    t["旋转90度"] = "90°回転";
    t["键鼠设置"] = "キー/マウス";
    t["视图变换"] = "変換";
    t["顺时针旋转90°"] = "時計回り90°";
    t["逆时针旋转90°"] = "反時計回り90°";
    t["放大"] = "拡大";
    t["缩小"] = "縮小";
    t["切换全屏"] = "フルスクリーン切替";
    t["原始尺寸"] = "元のサイズ";
    t["视频控制"] = "動画コントロール";
    t["播放"] = "再生";
    t["暂停"] = "一時停止";
    t["后退 5秒"] = "5秒戻る";
    t["前进 5秒"] = "5秒進む";
    t["加速"] = "速度アップ";
    t["减速"] = "速度ダウン";
    t["驻留模式"] = "常駐モード";
    t["退出驻留模式"] = "常駐モード終了";
    t["隐藏线框编辑"] = "ワイヤーフレーム編集を隠す";
    t["线框编辑"] = "ワイヤーフレーム編集";
    t["视频截帧"] = "動画フレーム保存";
    t["留空=用户图片目录"] = "空=ユーザーピクチャフォルダ";
    t["浏览..."] = "参照...";
    t["复制文件"] = "ファイルをコピー";
    t["格式转换"] = "フォーマット変換";
    t["ON"] = "オン";
    t["OFF"] = "オフ";
    t["OK"] = "正常";
    t["FAIL"] = "失敗";
    t["删除文件"] = "ファイルを削除";
    t["已复制"] = "コピーしました";
    t["已删除"] = "削除しました";
    t["设置"] = "設定";
    t["添加"] = "追加";
    t["删除"] = "削除";
    t["按键中...(Esc取消)"] = "キー入力待ち... (Escで取消)";
    t["阴影开关"] = "影";
    t["预加载数量"] = "プリロード数";
    t["边距比例"] = "フィット余白";
    t["网格细分"] = "メッシュ分割";
    t["模糊半径"] = "ぼかし半径";
    t["不透明度"] = "不透明度";
    t["扩散范围"] = "拡散範囲";
    t["信息栏时长(ms)"] = "情報バー(ms)";
    t["最小缩放"] = "最小ズーム";
    t["缩放速度"] = "ズーム速度";
    t["滚轮步进"] = "ホイール幅";
    t["键盘步进"] = "キー幅";
    t["Ctrl缩放速度"] = "Ctrl ズーム速度";
    t["动画时长"] = "アニメ時間";
    t["点击阈值(ms)"] = "クリック閾値(ms)";
    t["拖拽阈值"] = "ドラッグ閾値";
    t["长按延迟(秒)"] = "長押し遅延(秒)";
    t["连续切图速率"] = "連続切替速率";
    t["JPEG质量"] = "JPEG品質";
    t["面板高度"] = "パネル高さ";
    t["弹出提示时长(秒)"] = "トースト時間(秒)";
    t["歌词显示"] = "歌詞表示";
    t["歌词字号"] = "歌詞フォントサイズ";
    t["歌词字体"] = "歌詞フォント";
    t["歌词颜色"] = "歌詞の色";
    t["阴影颜色"] = "影の色";
    t["布料开关"] = "ソフトボディ";
    t["重力加速度"] = "重力";
    t["物理帧率"] = "物理FPS";
    t["物理缩放"] = "物理スケール";
    t["布料质量"] = "ソフト質量";
    t["布料网格"] = "ソフトメッシュ";
    t["约束迭代"] = "制約迭代";
    t["阻尼比"] = "ダンピング";
    t["刚度"] = "剛性";
    t["弹簧刚度"] = "スプリングK";
    t["穹顶高度"] = "ドーム高さ";
    t["碰撞迭代"] = "衝突迭代";
    t["布料初始与交互"] = "ソフトボディ初期・相互作用";
    t["初始冲量"] = "初期インパルス";
    t["戳刺力度"] = "ポーク強度";
    t["拖拽惯性"] = "ドラッグ慣性";
    t["嵌套质量倍率"] = "ネスト質量倍率";
    t["最大拉伸"] = "最大伸び";
    t["右键单击冲量"] = "右クリックインパルス";
    t["右键冲量半径"] = "右クリックインパルス半径";
    t["右键拖拽截断"] = "右ドラッグ切断";
    t["右键拖拽半径"] = "右ドラッグ半径";
    t["右键拖拽力度"] = "右ドラッグ強度";
    t["全图布料开关"] = "クロス";
    t["全图布料网格"] = "クロスメッシュ";
    t["全图布料质量"] = "クロス質量";
    t["全图布料阻尼"] = "クロスダンピング";
    t["全图布料刚度"] = "クロス剛性";
    t["全图布料弹簧"] = "クロススプリング";
    t["全图布料拖拽惯性"] = "クロスドラッグ慣性";
    t["全图布料初始与交互"] = "クロス初期・相互作用";
    t["全图布料初始冲量"] = "クロス初期インパルス";
    t["全图布料最大拉伸"] = "クロス最大伸び";
    t["全图布料右键单击冲量"] = "クロス右クリックインパルス";
    t["全图布料右键冲量半径"] = "クロス右クリックインパルス半径";
    t["全图布料右键拖拽截断"] = "クロス右ドラッグ切断";
    t["全图布料右键拖拽半径"] = "クロス右ドラッグ半径";
    t["全图布料右键拖拽力度"] = "クロス右ドラッグ強度";
    t["微风开关"] = "風";
    t["间隔最小(秒)"] = "間隔最小(秒)";
    t["间隔最大(秒)"] = "間隔最大(秒)";
    t["力度最小"] = "力 最小";
    t["力度最大"] = "力 最大";
    t["持续时间(秒)"] = "持続時間(秒)";
    t["方向"] = "方向";
    t["波纹波长"] = "波紋波長";
    t["波纹频率"] = "波紋周波数";
    t["插件开关"] = "プラグイン切替";
    t["MPV视频插件"] = "MPV動画プラグイン";
    t["插件设置已更改，重启程序后生效"] =
        "プラグイン設定が変更されました。再起動後に反映されます。";
    t["OpenCV SR插件"] = "OpenCV SRプラグイン";
    t["已加载插件"] = "読込済みプラグイン";
    t["  无"] = "  なし";
    t["插件由独立DLL提供，放于exe同目录plugins子目录"] =
        "プラグインは独立DLLで、pluginsサブディレクトリに配置";
    t["插件API参考 v1"] = "プラグインAPIリファレンス v1";
    t["供第三方开发者参考 —— 纯DLL插件，无需fcc头文件"] =
        "サードパーティ開発者向け — 純粋DLL、fccヘッダ不要";
    t["入口函数"] = "エントリポイント";
    t["插件分类"] = "プラグイン分類";
    t["宿主回调"] = "ホストコールバック";
    t["视频插件接口"] = "動画プラグインインターフェース";
    t["图像处理插件接口"] = "画像処理プラグインインターフェース";
    t["最小示例插件"] = "最小サンプルプラグイン";
    t["设置改变即时生效，Esc关闭"] = "変更は即時反映、Escで閉じる";
    // Keybind categories
    t["鼠标"] = "マウス";
    // Keybind action descriptions
    t["导航到下一张图片"] = "次の画像へ";
    t["导航到上一张图片"] = "前の画像へ";
    t["音乐模式下一张封面"] = "次の音楽カバ";
    t["音乐模式上一张封面"] = "前の音楽カバ";
    t["音乐封面"] = "音楽カバー";
    t["放大图片"] = "拡大";
    t["缩小图片"] = "縮小";
    t["退出程序"] = "プログラム終了";
    t["打开/关闭设置界面"] = "設定画面を開く/閉じる";
    t["打开键鼠设置界面"] = "キー/マウス設定を開く/閉じる";
    t["切换驻留模式"] = "常駐モード切替";
    t["冲突"] = "競合";
    t["共享按键"] = "共有キー";
    t["滚轮上"] = "ホイール上";
    t["滚轮下"] = "ホイール下";
    t["左键"] = "左クリック";
    t["右键"] = "右クリック";
    t["中键"] = "中クリック";
    t["新绑定会自动替换同按键的旧绑定"] =
        "1つのキーで複数のアクションをトリガー可能";
    t["以下操作无法在键鼠设置中修改"] = "以下の操作はキー設定で変更できません";
    t["左键拖拽: 拖拽图片平移（始终绑定左键，不可修改）"] =
        "左ドラッグ: 画像パン（左クリック固定）";
    t["右键绘制曲线: "
      "线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] =
        "右ドラッグ: ワイヤーフレーム表示時に曲線描画（右クリック固定）";
    t["右键长按: "
      "线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] =
        "右長押し: ワイヤーフレーム表示切替（右クリック固定）";
    t["曲线拖拽时滚轮: "
      "拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] =
        "曲線ドラッグ中ホイール: 曲線サイズ変更（コンテキストのみ）";
    t["F1: 固定打开键鼠设置界面（不可修改）"] = "F1: キー設定を開く（固定）";
    t["F10: 固定打开设置界面（不可修改）"] = "F10: 設定を開く（固定）";
    t["Esc: 设置窗口打开时关闭窗口，否则退出程序（不可修改）"] =
        "Esc: 設定画面を閉じる/プログラム終了（固定）";
    t["垂直同步"] = "垂直同期";
    t["信息栏显示FPS"] = "情報バーにFPS表示";
    t["最大帧率(200=不限)"] = "最大FPS(200=無制限)";
    t["默认驻留模式"] = "デフォルト常駐モード";
    t["最大帧率(200=不限)"] = "最大FPS(200=無制限)";
    t["鼠标隐藏延迟(秒,最大=不隐藏)"] = "カーソル非表示遅延(秒,最大=非表示)";
    t["小图跳过阈值"] = "小画像スキップ比";
    t["右键长按判定(秒)"] = "右長押し判定(秒)";
    t["贝塞尔控制点数"] = "ベジェ制御点数";
    t["控制点半径"] = "制御点半径";
    t["驻留长按(秒)"] = "常駐長押し(秒)";
    t["长按上限(秒)"] = "長押し上限(秒)";
    t["贝塞尔曲线"] = "ベジェ曲線";
    t["恢复默认"] = "初期値に戻す";
    t["关于"] = "バージョン情報";
    t["软件简介"] = "ソフトウェア概要";
    t["主要特性"] = "主な機能";
    t["版权声明"] = "著作権";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频"
      "播放"
      "等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] =
        "Flow See Seeは高性能画像ビューアーで、ソフトボディ物理、クロスシミュレーション"
        "、風効果、動画再生などの高度な機能を備えています。ImGuiとDirectX "
        "11に基づき、スムーズな操作性を提供します。";
    t["高性能图片浏览，后台预加载"] =
        "高性能画像閲覧、バックグラウンドプリロード";
    t["布料物理引擎，果冻质感交互"] =
        "ソフトボディ物理エンジン、ゼリー質感インタラクション";
    t["全图布料模拟，真实拖拽惯性"] =
        "全画像クロスシミュレーション、リアルなドラッグ慣性";
    t["微风效果，随机力模拟自然风"] =
        "風効果、ランダム力で自然風をシミュレート";
    t["MPV视频播放，支持字幕/音轨/声道"] =
        "MPV動画再生、字幕/音声トラック/チャンネル対応";
    t["多语言界面（中/英/日/法/德/西/繁）"] =
        "多言語UI（中/英/日/仏/独/西/繁）";
    t["插件系统，纯DLL第三方扩展"] =
        "プラグインシステム、純DLLサードパーティ拡張";
    t["文件关联，支持图片和视频格式"] = "ファイル関連付け、画像・動画形式対応";
    t["版权所有 © 2024-2026 风吹吹 (Flow See See)。保留所有权利。"] =
        "Copyright © 2024-2026 Flow See See. All rights reserved.";
    t["本软件使用以下开源库：ImGui、GLFW、FreeType、nlohmann/"
      "json、mpv（LGPLv2.1+）。感谢开源社区的贡献。"] =
        "本ソフトウェアは以下のオープンソースライブラリを使用しています：ImGui"
        "、GLFW、FreeType、nlohmann/"
        "json、mpv（LGPLv2.1+）。オープンソースコミュニティに感謝します。";
    t["本软件按\"原样\"提供，不附带任何明示或暗示的担保。作者不对因使用本软件而"
      "产生的任何直接或间接损失承担责任。"] =
        "本ソフトウェアは「現状のまま」提供され、明示または黙示の保証はありませ"
        "ん。本ソフトウェアの使用から生じる直接的または間接的損害について、作者"
        "は一切の責任を負いません。";
    t["版本: %s  编译时间: %s %s"] = "バージョン: %s  ビルド日時: %s %s";
    t["移动当前文件到回收站"] = "ファイルをごみ箱へ";
    t["粘贴曲线"] = "カーブ貼付";
    t["视频减速10%"] = "動画減速10%";
    t["视频前进5秒"] = "動画5秒早送り";
    t["视频加速10%"] = "動画加速10%";
    t["视频后退5秒"] = "動画5秒戻し";
    t["视频截帧保存到图片目录"] = "動画frame保存";
    t["视频暂停/播放切换"] = "動画一時停止/再生";
    t["逆时针微调10度"] = "反時計微調10°";
    t["逆时针旋转90度-Ctrl方向键左"] = "反時計90°";
    t["逆时针旋转90度"] = "反時計90°";
    t["重做操作"] = "やり直し";
    t["重置"] = "リセット";
    t["顺时针微调10度"] = "時計微調10°";
    t["顺时针旋转90度-Ctrl方向键右"] = "時計90°";
    t["顺时针旋转90度"] = "時計90°";
    t["撤销操作"] = "元に戻す";
    t["拖拽整条曲线而非单个控制点"] = "カーブ全体ドラッグ";
    t["确定"] = "OK";
    t["取消"] = "キャンセル";
    t["应用"] = "適用";
    t["另存为/格式转换"] = "名前を付けて保存";
    t["复制曲线/文件到剪贴板"] = "カーブ/ファイルcopy";
    t["复制曲线"] = "カーブコピー";
    t["媒体键：前进5秒"] = "メディア: 5秒早送り";
    t["媒体键：后退5秒"] = "メディア: 5秒戻し";
    t["媒体键：播放/暂停"] = "メディア: 再生/一時停止";
    t["媒体键：静音切换"] = "メディア: ミュート切替";
    t["媒体键：音量减小"] = "メディア: 音量下げる";
    t["媒体键：音量增大"] = "メディア: 音量上げる";
    t["对布料/全图布料施加深度冲击"] = "ソフト/クロス深度impulse";
    t["右键拖拽布料/全图布料质点"] = "右ドラッグでソフト/クロス質点操作";
    t["全图布料: 关"] = "クロス: オフ";
    t["全图布料: 开"] = "クロス: オン";
    t["微调图片位置向上"] = "位置微調上";
    t["微调图片位置向下"] = "位置微調下";
    t["微调图片位置向右"] = "位置微調右";
    t["微调图片位置向左"] = "位置微調左";
    t["布料: 关"] = "ソフト: オフ";
    t["布料: 开"] = "ソフト: オン";
    t["切换全图布料物理开关"] = "クロス物理切替";
    t["切换微风效果"] = "風効果切替";
    t["切换曲线覆盖层显示"] = "カーブoverlay切替";
    t["切换布料物理开关"] = "ソフト物理切替";
    t["删除所有曲线"] = "全カーブ削除";
    t["鼠标在控制点上时打开局部物体参数"] = "制御点上でローカル物体パラメータを開く";
    t["打开全图物理参数"] = "全体物理パラメータを開く";
    t["删除选中曲线"] = "カーブ削除";
    t["删除曲线"] = "カーブ削除";
    t["剪切曲线"] = "カーブ切取";
    // renderer + video panel
    t[" [视频]"] = " [動画]";
    t[" [动图]"] = " [GIF]";
    t["  音量:%d%%"] = "  音量:%d%%";
    t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1f秒 (%d%%)";
    t["  速度:%.0f%%"] = "  速度:%.0f%%";
    t["  EDSR:处理中..."] = "  EDSR:処理中...";
    t[" [驻留]"] = " [常駐]";
    t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:驻留  R:旋转  B:显隐  "
      "D:删除  Esc:退出"] = "ホイール:ズーム  ←→:ナビ  右:曲線  左:ドラッグ  "
                            "S:常駐  R:回転  B:表示  D:削除  Esc:終了";
    t["风吹吹 v1.0"] = "Flow See See v1.0";
    t["音量: %d%%"] = "音量: %d%%";
    t["字幕: 关闭"] = "字幕: オフ";
    t["字幕: 未知"] = "字幕: 不明";
    t["字幕: %s"] = "字幕: %s";
    t["字幕: [%s]"] = "字幕: [%s]";
    t["字幕: #%d"] = "字幕: #%d";
    t["配音: %s"] = "音声: %s";
    t["配音: [%s]"] = "音声: [%s]";
    t["配音: #%d"] = "音声: #%d";
    t["配音: 默认"] = "音声: デフォルト";
    t["声道: 5.1环绕"] = "チャンネル: 5.1サラウンド";
    t["声道: 7.1环绕"] = "チャンネル: 7.1サラウンド";
    t["声道: 立体声"] = "チャンネル: ステレオ";
    t["关闭字幕"] = "字幕オフ";
    t["多声道 5.1"] = "マルチチャンネル 5.1";
    t["立体声 2.0"] = "ステレオ 2.0";
  }
  {
    LanguageData &ld = m_languages["fr_FR"];
    ld.code = "fr_FR";
    ld.name = "Français";
    auto &t = ld.translations;
    t["已保存"] = "Enregistré";
    t["已复制曲线"] = "Courbe copiée";
    t["已剪切曲线"] = "Courbe coupée";
    t["已粘贴曲线"] = "Courbe collée";
    t["重做"] = "Refaire";
    t["撤销"] = "Annuler";
    t["软体编辑"] = "Édition corps mou";
    t["右键拖拽"] = "Glisser droit";
    t["微风开"] = "Vent: Activé";
    t["微风关"] = "Vent: Désactivé";
    t["曲线已删除"] = "Courbe supprimée";
    t["所有曲线已删除"] = "Toutes les courbes supprimées";
    t["暂停"] = "Pause";
    t["播放"] = "Lecture";
    t["静音"] = "Muet";
    t["删除失败"] = "Échec de suppression";
    t["不支持视频格式转换"] = "Conversion vidéo non supportée";
    t["无曲线可复制"] = "Aucune courbe à copier";
    t["剪贴板为空"] = "Presse-papiers vide";
    t["无曲线可剪切"] = "Aucune courbe à couper";
    t["已添加圆形"] = "Cercle ajouté";
    t["已添加曲线"] = "Courbe ajoutée";
    // Panneau de paramètres physiques
    t["物理参数"] = "Paramètres physiques";
    t["全图物理参数"] = "Paramètres physiques globaux";
    t["当前图片"] = "Image actuelle";
    t["重置为全局默认"] = "Réinitialiser aux valeurs globales";
    t["清除本图参数"] = "Effacer les paramètres de cette image";
    t["右键交互"] = "Interaction clic droit";
    // 线框独立物理参数窗口
    t["线框物理参数"] = "Physique de courbe";
    t["局部物体参数"] = "Paramètres objet local";
    t["线框"] = "Courbe";
    t["启用独立物理参数"] = "Activer physique indépendante";
    t["质量系数"] = "Facteur de masse";
    t["阻尼"] = "Amortissement";
    t["距离刚度"] = "Rigidité distance";
    t["清除"] = "Effacer";
    t["未启用独立参数，使用全局/本图设置"] = "Paramètres indépendants désactivés, utilisation des paramètres globaux/image";
    t["无图片可保存"] = "Aucune image à enregistrer";
    t["解码失败"] = "Échec du décodage";
    t["驻留模式: 开"] = "Résident: Activé";
    t["驻留模式: 关"] = "Résident: Désactivé";
    t["设置"] = "Paramètres";
    t["关闭"] = "Fermer";
    t["语言"] = "Langue";
    t["显示"] = "Affichage";
    t["常规"] = "Général";
    t["文件关联"] = "Association de fichiers";
    t["关联图片文件"] = "Associer les fichiers image";
    t["启动时自动注册图片关联"] =
        "Enregistrer l'association image au démarrage";
    t["关联视频文件"] = "Associer les fichiers vidéo";
    t["启动时自动注册视频关联"] =
        "Enregistrer l'association vidéo au démarrage";
    t["缩放"] = "Zoom";
    t["阴影"] = "Ombre";
    t["交互"] = "Interaction";
    t["窗口"] = "Fenêtre";
    t["插件"] = "Plugins";
    t["视频"] = "Vidéo";
    t["布料"] = "Corps mou";
    t["全图布料"] = "Tissu";
    t["物理"] = "Physique";
    t["微风"] = "Vent";
    t["导航"] = "Navigation";
    t["视图"] = "Vue";
    t["编辑"] = "Édition";
    t["媒体"] = "Média";
    t["退出程序"] = "Quitter";
    t["下一张"] = "Suivant";
    t["上一张"] = "Précédent";
    t["旋转90度"] = "Rotation 90°";
    t["键鼠设置"] = "Clavier/Souris";
    t["视图变换"] = "Transformation";
    t["顺时针旋转90°"] = "Rotation horaire 90°";
    t["逆时针旋转90°"] = "Rotation anti-horaire 90°";
    t["放大"] = "Agrandir";
    t["缩小"] = "Réduire";
    t["切换全屏"] = "Plein écran";
    t["原始尺寸"] = "Taille d'origine";
    t["视频控制"] = "Contrôles vidéo";
    t["播放"] = "Lire";
    t["暂停"] = "Pause";
    t["后退 5秒"] = "Reculer 5s";
    t["前进 5秒"] = "Avancer 5s";
    t["加速"] = "Accélérer";
    t["减速"] = "Ralentir";
    t["驻留模式"] = "Mode résident";
    t["退出驻留模式"] = "Quitter le mode résident";
    t["隐藏线框编辑"] = "Masquer l'édition fil de fer";
    t["线框编辑"] = "Édition fil de fer";
    t["视频截帧"] = "Capture d'image vidéo";
    t["留空=用户图片目录"] = "Vide = dossier Images utilisateur";
    t["浏览..."] = "Parcourir...";
    t["复制文件"] = "Copier le fichier";
    t["格式转换"] = "Convertir le format";
    t["ON"] = "Oui";
    t["OFF"] = "Non";
    t["OK"] = "OK";
    t["FAIL"] = "Échec";
    t["删除文件"] = "Supprimer le fichier";
    t["已复制"] = "Copié";
    t["已删除"] = "Supprimé";
    t["设置"] = "Paramètres";
    t["添加"] = "Ajouter";
    t["删除"] = "Supprimer";
    t["按键中...(Esc取消)"] = "Appuyez... (Esc pour annuler)";
    t["冲突"] = "Conflit";
    t["共享按键"] = "Touche partagée";
    t["滚轮上"] = "Molette haut";
    t["滚轮下"] = "Molette bas";
    t["左键"] = "Clic gauche";
    t["右键"] = "Clic droit";
    t["中键"] = "Clic milieu";
    t["新绑定会自动替换同按键的旧绑定"] =
        "Une touche peut déclencher plusieurs actions";
    t["以下操作无法在键鼠设置中修改"] =
        "Les opérations suivantes ne peuvent pas être modifiées";
    t["左键拖拽: 拖拽图片平移（始终绑定左键，不可修改）"] =
        "Glisser G.: Panoramique (toujours clic gauche)";
    t["右键绘制曲线: "
      "线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] =
        "Glisser D.: Dessiner courbes quand fil de fer visible (toujours clic "
        "droit)";
    t["右键长按: "
      "线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] =
        "Appui long D.: Basculer fil de fer (toujours clic droit)";
    t["曲线拖拽时滚轮: "
      "拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] =
        "Molette pendant glisser courbe: Échelle courbe (contexte uniquement)";
    t["F1: 固定打开键鼠设置界面（不可修改）"] =
        "F1: Ouvrir paramètres clavier/souris (fixe)";
    t["F10: 固定打开设置界面（不可修改）"] = "F10: Ouvrir paramètres (fixe)";
    t["Esc: 设置窗口打开时关闭窗口，否则退出程序（不可修改）"] =
        "Esc: Fermer paramètres ou quitter (fixe)";
    t["阴影开关"] = "Ombre";
    t["预加载数量"] = "Préchargement";
    t["布料开关"] = "Corps mou";
    t["重力加速度"] = "Gravité";
    t["物理帧率"] = "FPS physique";
    t["物理缩放"] = "Échelle physique";
    t["布料质量"] = "Masse corps mou";
    t["布料网格"] = "Maillage corps mou";
    t["约束迭代"] = "Itér. contrainte";
    t["阻尼比"] = "Amortissement";
    t["刚度"] = "Rigidité";
    t["弹簧刚度"] = "Raideur ressort";
    t["穹顶高度"] = "Hauteur dôme";
    t["碰撞迭代"] = "Itér. collision";
    t["布料初始与交互"] = "Corps mou: impulsion & interaction";
    t["初始冲量"] = "Impulsion initiale";
    t["戳刺力度"] = "Force de poussée";
    t["拖拽惯性"] = "Inertie de glissement";
    t["嵌套质量倍率"] = "Mult. masse imbriquée";
    t["最大拉伸"] = "Étirement max";
    t["右键单击冲量"] = "Impulsion clic droit";
    t["右键冲量半径"] = "Rayon impulsion droite";
    t["右键拖拽截断"] = "Rupture glisser droit";
    t["右键拖拽半径"] = "Rayon glisser droit";
    t["右键拖拽力度"] = "Force glisser droit";
    t["全图布料开关"] = "Tissu";
    t["全图布料网格"] = "Maillage tissu";
    t["全图布料质量"] = "Masse tissu";
    t["全图布料阻尼"] = "Amortissement tissu";
    t["全图布料刚度"] = "Rigidité tissu";
    t["全图布料弹簧"] = "Ressort tissu";
    t["全图布料拖拽惯性"] = "Inertie glisser tissu";
    t["全图布料初始与交互"] = "Tissu: impulsion & interaction";
    t["全图布料初始冲量"] = "Impulsion initiale tissu";
    t["全图布料最大拉伸"] = "Étirement max tissu";
    t["全图布料右键单击冲量"] = "Impulsion clic droit tissu";
    t["全图布料右键冲量半径"] = "Rayon impulsion droite tissu";
    t["全图布料右键拖拽截断"] = "Rupture glisser droit tissu";
    t["全图布料右键拖拽半径"] = "Rayon glisser droit tissu";
    t["全图布料右键拖拽力度"] = "Force glisser droit tissu";
    t["微风开关"] = "Vent";
    t["方向"] = "Direction";
    t["波纹波长"] = "Longueur d'onde d'ondulation";
    t["波纹频率"] = "Fréquence d'ondulation";
    t["已加载插件"] = "Plugins chargés";
    t["  无"] = "  Aucun";
    t["设置改变即时生效，Esc关闭"] = "Changements immédiats, Esc pour fermer";
    // Keybind — Settings category
    t["打开/关闭设置界面"] = "Ouvrir/fermer les paramètres";
    t["打开键鼠设置界面"] = "Ouvrir/fermer les paramètres clavier/souris";
    t["插件API参考 v1"] = "Référence API Plugins v1";
    t["供第三方开发者参考 —— 纯DLL插件，无需fcc头文件"] =
        "Pour développeurs tiers — DLL pure, sans en-têtes fcc";
    t["入口函数"] = "Point d'entrée";
    t["插件分类"] = "Catégories de plugins";
    t["宿主回调"] = "Callbacks hôte";
    t["视频插件接口"] = "Interface plugin vidéo";
    t["图像处理插件接口"] = "Interface plugin traitement d'image";
    t["最小示例插件"] = "Exemple minimal";
    t["Ctrl缩放速度"] = "Vitesse zoom Ctrl";
    t["JPEG质量"] = "Qualite JPEG";
    t["MPV视频插件"] = "Plugin video MPV";
    t["插件设置已更改，重启程序后生效"] =
        "Les parametres des plugins ont change. Redemarrez pour appliquer.";
    t["OpenCV SR插件"] = "Plugin OpenCV SR";
    t["不透明度"] = "Opacite";
    t["信息栏时长(ms)"] = "Duree barre info(ms)";
    t["动画时长"] = "Duree anim.";
    t["力度最大"] = "Force max";
    t["力度最小"] = "Force min";
    t["扩散范围"] = "Etalement";
    t["持续时间(秒)"] = "Duree(s)";
    t["垂直同步"] = "Sync. vertic.";
    t["信息栏显示FPS"] = "FPS dans barre info";
    t["默认驻留模式"] = "Mode résident par défaut";
    t["最大帧率(200=不限)"] = "FPS max(200=illimité)";
    t["鼠标隐藏延迟(秒,最大=不隐藏)"] = "Délai masquage souris(s,max=jamais)";
    t["小图跳过阈值"] = "Seuil img petite";
    t["右键长按判定(秒)"] = "Maintien clic droit(s)";
    t["贝塞尔控制点数"] = "Points Bézier";
    t["控制点半径"] = "Rayon poignée";
    t["驻留长按(秒)"] = "Maintien résident(s)";
    t["长按上限(秒)"] = "Maintien max(s)";
    t["贝塞尔曲线"] = "Courbe de Bézier";
    t["恢复默认"] = "Restaurer par défaut";
    t["关于"] = "À propos";
    t["软件简介"] = "Aperçu";
    t["主要特性"] = "Fonctionnalités";
    t["版权声明"] = "Droits d'auteur";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频"
      "播放"
      "等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] =
        "Flow See See est une visionneuse d'images haute performance avec physique de "
        "corps mou, simulation de tissu, effets de vent et lecture vidéo. Basé "
        "sur ImGui et DirectX 11 pour une expérience interactive fluide.";
    t["高性能图片浏览，后台预加载"] =
        "Navigation d'images haute performance, préchargement en arrière-plan";
    t["布料物理引擎，果冻质感交互"] =
        "Moteur physique corps mou, interaction type gelée";
    t["全图布料模拟，真实拖拽惯性"] =
        "Simulation de tissu pleine image, inertie de glissement réaliste";
    t["微风效果，随机力模拟自然风"] =
        "Effet de vent, force aléatoire simulant brise naturelle";
    t["MPV视频播放，支持字幕/音轨/声道"] =
        "Lecture vidéo MPV, support sous-titres/pistes audio/canaux";
    t["多语言界面（中/英/日/法/德/西/繁）"] =
        "Interface multilingue (CN/EN/JP/FR/DE/ES/TW)";
    t["插件系统，纯DLL第三方扩展"] =
        "Système de plugins, extensions DLL pures tierces";
    t["文件关联，支持图片和视频格式"] =
        "Association de fichiers, formats image et vidéo";
    t["版权所有 © 2024-2026 风吹吹 (Flow See See)。保留所有权利。"] =
        "Copyright © 2024-2026 Flow See See. Tous droits réservés.";
    t["本软件使用以下开源库：ImGui、GLFW、FreeType、nlohmann/"
      "json、mpv（LGPLv2.1+）。感谢开源社区的贡献。"] =
        "Ce logiciel utilise les bibliothèques open-source suivantes : ImGui, "
        "GLFW, FreeType, nlohmann/json, mpv (LGPLv2.1+). Merci à la communauté "
        "open-source.";
    t["本软件按\"原样\"提供，不附带任何明示或暗示的担保。作者不对因使用本软件而"
      "产生的任何直接或间接损失承担责任。"] =
        "Ce logiciel est fourni « tel quel » sans aucune garantie expresse ou "
        "implicite. L'auteur ne peut être tenu responsable de tout dommage "
        "direct ou indirect résultant de l'utilisation de ce logiciel.";
    t["版本: %s  编译时间: %s %s"] = "Version : %s  Compilation : %s %s";
    t["最小缩放"] = "Zoom min";
    t["模糊半径"] = "Rayon flou";
    t["滚轮切换"] = "Molette: Commuter";
    t["滚轮缩放"] = "Molette: Zoom";
    t["滚轮步进"] = "Pas molette";
    t["点击阈值(ms)"] = "Seuil clic(ms)";
    t["移动当前文件到回收站"] = "Corbeille (Suppr)";
    t["粘贴曲线"] = "Coller courbe";
    t["缩小图片"] = "Dezoomer (Bas)";
    t["缩放速度"] = "Vitesse zoom";
    t["网格细分"] = "Subdivision maillage";
    t["视频减速10%"] = "Ralentir 10%";
    t["视频前进5秒"] = "Avancer 5s";
    t["视频加速10%"] = "Accelerer 10%";
    t["视频后退5秒"] = "Reculer 5s";
    t["视频截帧保存到图片目录"] = "Capturer image video";
    t["视频暂停/播放切换"] = "Pause/lecture video (Espace)";
    t["边距比例"] = "Ratio marge";
    t["连续切图速率"] = "Vitesse repet.";
    t["退出程序"] = "Quitter";
    t["逆时针微调10度"] = "Affiner anti-hor. 10°";
    t["逆时针旋转90度-Ctrl方向键左"] = "Rot. anti-hor. 90°";
    t["逆时针旋转90度"] = "Rot. anti-hor. 90°";
    t["重做操作"] = "Refaire";
    t["重置"] = "Reinit.";
    t["键盘步进"] = "Pas clavier";
    t["长按延迟(秒)"] = "Delai appui(s)";
    t["间隔最大(秒)"] = "Intervalle max(s)";
    t["间隔最小(秒)"] = "Intervalle min(s)";
    t["面板高度"] = "Hauteur panneau";
    t["弹出提示时长(秒)"] = "Durée toast(s)";
    t["歌词显示"] = "Paroles";
    t["歌词字号"] = "Taille police paroles";
    t["歌词字体"] = "Police paroles";
    t["歌词颜色"] = "Couleur paroles";
    t["阴影颜色"] = "Couleur ombre";
    t["顺时针微调10度"] = "Affiner hor. 10°";
    t["顺时针旋转90度-Ctrl方向键右"] = "Rot. hor. 90°";
    t["顺时针旋转90度"] = "Rot. hor. 90° (R)";
    t["鼠标"] = "Souris";
    t["插件开关"] = "Commutateurs plugin";
    t["插件由独立DLL提供，放于exe同目录plugins子目录"] =
        "Plugins DLL indep. sous-dossier plugins";
    t["撤销操作"] = "Annuler";
    t["放大图片"] = "Zoomer (Haut)";
    t["拖拽整条曲线而非单个控制点"] = "Glisser courbe entiere";
    t["拖拽阈值"] = "Seuil glisser";
    t["确定"] = "OK";
    t["取消"] = "Annuler";
    t["应用"] = "Appliquer";
    t["另存为/格式转换"] = "Enregistrer sous";
    t["复制曲线/文件到剪贴板"] = "Copier courbe/fichier";
    t["复制曲线"] = "Copier courbe";
    t["媒体键：前进5秒"] = "Media: +5s";
    t["媒体键：后退5秒"] = "Media: -5s";
    t["媒体键：播放/暂停"] = "Media: Lecture/Pause";
    t["媒体键：静音切换"] = "Media: Muet";
    t["媒体键：音量减小"] = "Media: Vol-";
    t["媒体键：音量增大"] = "Media: Vol+";
    t["对布料/全图布料施加深度冲击"] = "Impulsion profondeur";
    t["右键拖拽布料/全图布料质点"] = "Glisser D. pour manipuler particules";
    t["导航到上一张图片"] = "Image precedente (Gauche)";
    t["音乐模式下一张封面"] = "Pochette suivante";
    t["音乐模式上一张封面"] = "Pochette precedente";
    t["音乐封面"] = "Pochettes";
    t["导航到下一张图片"] = "Image suivante (Droite)";
    t["全图布料: 关"] = "Tissu: Off";
    t["全图布料: 开"] = "Tissu: On";
    t["微调图片位置向上"] = "Ajuster haut";
    t["微调图片位置向下"] = "Ajuster bas";
    t["微调图片位置向右"] = "Ajuster droite";
    t["微调图片位置向左"] = "Ajuster gauche";
    t["布料: 关"] = "Corps mou: Off";
    t["布料: 开"] = "Corps mou: On";
    t["切换全图布料物理开关"] = "Basculer tissu";
    t["切换微风效果"] = "Basculer vent (W)";
    t["切换曲线覆盖层显示"] = "Basculer courbes (B)";
    t["切换布料物理开关"] = "Basculer corps mou";
    t["切换驻留模式"] = "Mode resident (S)";
    t["删除所有曲线"] = "Suppr. toutes courbes";
    t["鼠标在控制点上时打开局部物体参数"] = "Ouvrir paramètres objet local (sur point de contrôle)";
    t["打开全图物理参数"] = "Ouvrir paramètres physiques globaux";
    t["删除选中曲线"] = "Suppr. courbe (D)";
    t["删除曲线"] = "Supprimer courbe";
    t["剪切曲线"] = "Couper courbe";
    // renderer + video panel
    t[" [视频]"] = " [Vidéo]";
    t[" [动图]"] = " [GIF]";
    t["  音量:%d%%"] = "  Vol:%d%%";
    t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1fs (%d%%)";
    t["  速度:%.0f%%"] = "  Vitesse:%.0f%%";
    t["  EDSR:处理中..."] = "  EDSR:Traitement...";
    t[" [驻留]"] = " [Résident]";
    t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:驻留  R:旋转  B:显隐  "
      "D:删除  Esc:退出"] =
        "Molette:Zoom  ←→:Navig  D:Courbe  G:Glisser  S:Résident  R:Rotation  "
        "B:Afficher  D:Suppr  Esc:Quitter";
    t["风吹吹 v1.0"] = "Flow See See v1.0";
    t["音量: %d%%"] = "Vol: %d%%";
    t["字幕: 关闭"] = "Sous-titres: Désactivés";
    t["字幕: 未知"] = "Sous-titres: Inconnu";
    t["字幕: %s"] = "Sous-titres: %s";
    t["字幕: [%s]"] = "Sous-titres: [%s]";
    t["字幕: #%d"] = "Sous-titres: #%d";
    t["配音: %s"] = "Audio: %s";
    t["配音: [%s]"] = "Audio: [%s]";
    t["配音: #%d"] = "Audio: #%d";
    t["配音: 默认"] = "Audio: Défaut";
    t["声道: 5.1环绕"] = "Canaux: 5.1 Surround";
    t["声道: 7.1环绕"] = "Canaux: 7.1 Surround";
    t["声道: 立体声"] = "Canaux: Stéréo";
    t["关闭字幕"] = "Sous-titres Désactivés";
    t["多声道 5.1"] = "Multicanal 5.1";
    t["立体声 2.0"] = "Stéréo 2.0";
  }

  // ---- Deutsch (de_DE) ----
  {
    LanguageData &ld = m_languages["de_DE"];
    ld.code = "de_DE";
    ld.name = "Deutsch";
    auto &t = ld.translations;
    t["已保存"] = "Gespeichert";
    t["已复制曲线"] = "Kurve kopiert";
    t["已剪切曲线"] = "Kurve ausgeschnitten";
    t["已粘贴曲线"] = "Kurve eingefügt";
    t["重做"] = "Wiederholen";
    t["撤销"] = "Rückgängig";
    t["软体编辑"] = "Weichkörper-Bearbeitung";
    t["右键拖拽"] = "Rechtsziehen";
    t["微风开"] = "Wind: An";
    t["微风关"] = "Wind: Aus";
    t["曲线已删除"] = "Kurve gelöscht";
    t["所有曲线已删除"] = "Alle Kurven gelöscht";
    t["暂停"] = "Pause";
    t["播放"] = "Wiedergabe";
    t["静音"] = "Stumm";
    t["删除失败"] = "Löschen fehlgeschlagen";
    t["不支持视频格式转换"] = "Videokonvertierung nicht unterstützt";
    t["无曲线可复制"] = "Keine Kurve zu kopieren";
    t["剪贴板为空"] = "Zwischenablage leer";
    t["无曲线可剪切"] = "Keine Kurve auszuschneiden";
    t["已添加圆形"] = "Kreis hinzugefügt";
    t["已添加曲线"] = "Kurve hinzugefügt";
    // Physik-Parameter Panel
    t["物理参数"] = "Physikparameter";
    t["全图物理参数"] = "Globale Physikparameter";
    t["当前图片"] = "Aktuelles Bild";
    t["重置为全局默认"] = "Auf globale Standardwerte zurücksetzen";
    t["清除本图参数"] = "Bildspezifische Parameter löschen";
    t["右键交互"] = "Rechtsklick-Interaktion";
    // 线框独立物理参数窗口
    t["线框物理参数"] = "Kurvenphysik";
    t["局部物体参数"] = "Lokale Objektparameter";
    t["线框"] = "Kurve";
    t["启用独立物理参数"] = "Unabhängige Physik aktivieren";
    t["质量系数"] = "Massenfaktor";
    t["阻尼"] = "Dämpfung";
    t["距离刚度"] = "Abstandssteifigkeit";
    t["清除"] = "Löschen";
    t["未启用独立参数，使用全局/本图设置"] = "Unabhängige Parameter deaktiviert, globale/bildspezifische Einstellungen verwendet";
    t["无图片可保存"] = "Kein Bild zu speichern";
    t["解码失败"] = "Dekodierung fehlgeschlagen";
    t["驻留模式: 开"] = "Verweilmodus: An";
    t["驻留模式: 关"] = "Verweilmodus: Aus";
    t["设置"] = "Einstellungen";
    t["关闭"] = "Schließen";
    t["语言"] = "Sprache";
    t["显示"] = "Anzeige";
    t["常规"] = "Allgemein";
    t["文件关联"] = "Dateizuordnung";
    t["关联图片文件"] = "Bilddateien zuordnen";
    t["启动时自动注册图片关联"] =
        "Bildzuordnung beim Start automatisch registrieren";
    t["关联视频文件"] = "Videodateien zuordnen";
    t["启动时自动注册视频关联"] =
        "Videozuordnung beim Start automatisch registrieren";
    t["缩放"] = "Zoom";
    t["阴影"] = "Schatten";
    t["交互"] = "Interaktion";
    t["窗口"] = "Fenster";
    t["插件"] = "Plugins";
    t["视频"] = "Video";
    t["布料"] = "Weichkörper";
    t["全图布料"] = "Stoff";
    t["物理"] = "Physik";
    t["微风"] = "Wind";
    t["导航"] = "Navigation";
    t["视图"] = "Ansicht";
    t["编辑"] = "Bearbeiten";
    t["媒体"] = "Medien";
    t["退出程序"] = "Beenden";
    t["下一张"] = "Weiter";
    t["上一张"] = "Zurück";
    t["旋转90度"] = "90° drehen";
    t["键鼠设置"] = "Taste/Maus";
    t["视图变换"] = "Transformation";
    t["顺时针旋转90°"] = "Im Uhrzeigersinn 90°";
    t["逆时针旋转90°"] = "Gegen Uhrzeiger 90°";
    t["放大"] = "Vergrößern";
    t["缩小"] = "Verkleinern";
    t["切换全屏"] = "Vollbild umschalten";
    t["原始尺寸"] = "Originalgröße";
    t["视频控制"] = "Video-Steuerelemente";
    t["播放"] = "Wiedergabe";
    t["暂停"] = "Pause";
    t["后退 5秒"] = "5s zurück";
    t["前进 5秒"] = "5s vorwärts";
    t["加速"] = "Schneller";
    t["减速"] = "Langsamer";
    t["驻留模式"] = "Resident-Modus";
    t["退出驻留模式"] = "Resident-Modus beenden";
    t["隐藏线框编辑"] = "Drahtgitterbearbeitung ausblenden";
    t["线框编辑"] = "Drahtgitterbearbeitung";
    t["视频截帧"] = "Videobild speichern";
    t["留空=用户图片目录"] = "Leer = Benutzer-Bilderordner";
    t["浏览..."] = "Durchsuchen...";
    t["复制文件"] = "Datei kopieren";
    t["格式转换"] = "Format konvertieren";
    t["ON"] = "An";
    t["OFF"] = "Aus";
    t["OK"] = "OK";
    t["FAIL"] = "Fehler";
    t["删除文件"] = "Datei löschen";
    t["已复制"] = "Kopiert";
    t["已删除"] = "Gelöscht";
    t["设置"] = "Einstellungen";
    t["添加"] = "Hinzufügen";
    t["删除"] = "Entfernen";
    t["按键中...(Esc取消)"] = "Taste drücken... (Esc zum Abbrechen)";
    t["冲突"] = "Konflikt";
    t["共享按键"] = "Geteilte Taste";
    t["滚轮上"] = "Rad auf";
    t["滚轮下"] = "Rad ab";
    t["左键"] = "Links";
    t["右键"] = "Rechts";
    t["中键"] = "Mitte";
    t["新绑定会自动替换同按键的旧绑定"] =
        "Eine Taste kann mehrere Aktionen auslösen";
    t["以下操作无法在键鼠设置中修改"] =
        "Folgende Vorgänge können nicht geändert werden";
    t["左键拖拽: 拖拽图片平移（始终绑定左键，不可修改）"] =
        "Links ziehen: Bild verschieben (immer Linksklick)";
    t["右键绘制曲线: "
      "线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] =
        "Rechts ziehen: Kurven zeichnen wenn Drahtgitter sichtbar (immer "
        "Rechtsklick)";
    t["右键长按: "
      "线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] =
        "Rechts lang: Drahtgitter umschalten (immer Rechtsklick)";
    t["曲线拖拽时滚轮: "
      "拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] =
        "Rad beim Kurvenziehen: Kurvenskalierung (nur Kontext)";
    t["F1: 固定打开键鼠设置界面（不可修改）"] =
        "F1: Tasten/Maus-Einstellungen öffnen (fest)";
    t["F10: 固定打开设置界面（不可修改）"] = "F10: Einstellungen öffnen (fest)";
    t["Esc: 设置窗口打开时关闭窗口，否则退出程序（不可修改）"] =
        "Esc: Einstellungen schließen oder beenden (fest)";
    t["阴影开关"] = "Schatten";
    t["预加载数量"] = "Vorladen";
    t["布料开关"] = "Weichkörper";
    t["重力加速度"] = "Schwerkraft";
    t["物理帧率"] = "Physik FPS";
    t["物理缩放"] = "Physik-Skala";
    t["布料质量"] = "Weichkörpermasse";
    t["布料网格"] = "Weichkörper-Netz";
    t["约束迭代"] = "Einschränkung Iter.";
    t["阻尼比"] = "Dämpfung";
    t["刚度"] = "Steifigkeit";
    t["弹簧刚度"] = "Federkonstante";
    t["穹顶高度"] = "Kuppelhöhe";
    t["碰撞迭代"] = "Kollision Iter.";
    t["布料初始与交互"] = "Weichkörper: Impuls & Interaktion";
    t["初始冲量"] = "Anfangsimpuls";
    t["戳刺力度"] = "Poke-Stärke";
    t["拖拽惯性"] = "Zieh-Trägheit";
    t["嵌套质量倍率"] = "Verschachtelte Massenmult.";
    t["最大拉伸"] = "Max. Dehnung";
    t["右键单击冲量"] = "RKT-Klickimpuls";
    t["右键冲量半径"] = "RKT-Impulsradius";
    t["右键拖拽截断"] = "RKT-Ziehabbruch";
    t["右键拖拽半径"] = "RKT-Ziehradius";
    t["右键拖拽力度"] = "RKT-Ziehkraft";
    t["全图布料开关"] = "Stoff";
    t["全图布料网格"] = "Stoff-Netz";
    t["全图布料质量"] = "Stoffmasse";
    t["全图布料阻尼"] = "Stoffdämpfung";
    t["全图布料刚度"] = "Stoffsteifigkeit";
    t["全图布料弹簧"] = "Stofffeder";
    t["全图布料拖拽惯性"] = "Stoff-Ziehträgheit";
    t["全图布料初始与交互"] = "Stoff: Impuls & Interaktion";
    t["全图布料初始冲量"] = "Stoff-Anfangsimpuls";
    t["全图布料最大拉伸"] = "Stoff-Max. Dehnung";
    t["全图布料右键单击冲量"] = "Stoff-RKT-Klickimpuls";
    t["全图布料右键冲量半径"] = "Stoff-RKT-Impulsradius";
    t["全图布料右键拖拽截断"] = "Stoff-RKT-Ziehabbruch";
    t["全图布料右键拖拽半径"] = "Stoff-RKT-Ziehradius";
    t["全图布料右键拖拽力度"] = "Stoff-RKT-Ziehkraft";
    t["微风开关"] = "Wind";
    t["方向"] = "Richtung";
    t["波纹波长"] = "Ripple-Wellenlänge";
    t["波纹频率"] = "Ripple-Frequenz";
    t["已加载插件"] = "Geladene Plugins";
    t["  无"] = "  Keine";
    t["设置改变即时生效，Esc关闭"] = "Änderungen sofort, Esc zum Schließen";
    // Keybind — Settings category
    t["打开/关闭设置界面"] = "Einstellungen öffnen/schließen";
    t["打开键鼠设置界面"] = "Tasten/Maus-Einstellungen öffnen/schließen";
    t["插件API参考 v1"] = "Plugin-API-Referenz v1";
    t["供第三方开发者参考 —— 纯DLL插件，无需fcc头文件"] =
        "Für Drittentwickler — reine DLL, keine fcc-Header nötig";
    t["入口函数"] = "Einstiegspunkt";
    t["插件分类"] = "Plugin-Kategorien";
    t["宿主回调"] = "Host-Callbacks";
    t["视频插件接口"] = "Video-Plugin-Schnittstelle";
    t["图像处理插件接口"] = "Bildverarbeitungs-Plugin-Schnittstelle";
    t["最小示例插件"] = "Minimalbeispiel";
    t["Ctrl缩放速度"] = "Ctrl-Zoomgeschw.";
    t["JPEG质量"] = "JPEG-Qualitaet";
    t["MPV视频插件"] = "MPV-Video-Plugin";
    t["插件设置已更改，重启程序后生效"] =
        "Plugin-Einstellungen geaendert. Neustart erforderlich.";
    t["OpenCV SR插件"] = "OpenCV SR-Plugin";
    t["不透明度"] = "Deckkraft";
    t["信息栏时长(ms)"] = "Infobd. dauer(ms)";
    t["动画时长"] = "Anim. dauer";
    t["力度最大"] = "Kraft max";
    t["力度最小"] = "Kraft min";
    t["扩散范围"] = "Ausbreitung";
    t["持续时间(秒)"] = "Dauer(s)";
    t["垂直同步"] = "V-Sync";
    t["信息栏显示FPS"] = "FPS in Infoleiste";
    t["最大帧率(200=不限)"] = "Max FPS(200=unbegrenzt)";
    t["默认驻留模式"] = "Standard-Verweilmodus";
    t["鼠标隐藏延迟(秒,最大=不隐藏)"] = "Maus ausblenden Verz.(s,max=nie)";
    t["小图跳过阈值"] = "Kleinbild überspringen";
    t["右键长按判定(秒)"] = "RMT Haltedauer(s)";
    t["贝塞尔控制点数"] = "Bézier-Punkte";
    t["控制点半径"] = "Griffradius";
    t["驻留长按(秒)"] = "Verweil-Haltedauer(s)";
    t["长按上限(秒)"] = "Max Haltedauer(s)";
    t["贝塞尔曲线"] = "Bézier-Kurve";
    t["恢复默认"] = "Standard wiederherstellen";
    t["关于"] = "Über";
    t["软件简介"] = "Überblick";
    t["主要特性"] = "Hauptfunktionen";
    t["版权声明"] = "Urheberrecht";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频"
      "播放"
      "等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] =
        "Flow See See ist ein hochleistungs Bildbetrachter mit Weichkörperphysik, "
        "Stoffsimulation, Windeffekten und Videowiedergabe. Basiert auf ImGui "
        "und DirectX 11 für ein flüssiges interaktives Erlebnis.";
    t["高性能图片浏览，后台预加载"] =
        "Hochleistungs-Bildbetrachtung, Hintergrund-Vorladen";
    t["布料物理引擎，果冻质感交互"] =
        "Weichkörper-Physikengine, Gelee-artige Interaktion";
    t["全图布料模拟，真实拖拽惯性"] =
        "Vollbild-Stoffsimulation, realistische Ziehträgheit";
    t["微风效果，随机力模拟自然风"] =
        "Windeffekt, Zufallskraft simuliert natürliche Brise";
    t["MPV视频播放，支持字幕/音轨/声道"] =
        "MPV-Videowiedergabe, Untertitel/Audiospuren/Kanäle";
    t["多语言界面（中/英/日/法/德/西/繁）"] =
        "Mehrsprachige UI (CN/EN/JP/FR/DE/ES/TW)";
    t["插件系统，纯DLL第三方扩展"] =
        "Plugin-System, reine DLL-Erweiterungen von Drittanbietern";
    t["文件关联，支持图片和视频格式"] =
        "Dateizuordnung, Bild- und Videoformate";
    t["版权所有 © 2024-2026 风吹吹 (Flow See See)。保留所有权利。"] =
        "Copyright © 2024-2026 Flow See See. Alle Rechte vorbehalten.";
    t["本软件使用以下开源库：ImGui、GLFW、FreeType、nlohmann/"
      "json、mpv（LGPLv2.1+）。感谢开源社区的贡献。"] =
        "Diese Software verwendet folgende Open-Source-Bibliotheken: ImGui, "
        "GLFW, FreeType, nlohmann/json, mpv (LGPLv2.1+). Dank an die "
        "Open-Source-Community.";
    t["本软件按\"原样\"提供，不附带任何明示或暗示的担保。作者不对因使用本软件而"
      "产生的任何直接或间接损失承担责任。"] =
        "Diese Software wird \"wie besehen\" ohne ausdrückliche oder "
        "stillschweigende Garantie bereitgestellt. Der Autor haftet nicht für "
        "direkte oder indirekte Schäden aus der Nutzung dieser Software.";
    t["版本: %s  编译时间: %s %s"] = "Version: %s  Build: %s %s";
    t["最小缩放"] = "Min. Zoom";
    t["模糊半径"] = "Unschaerferadius";
    t["滚轮切换"] = "Rad: Wechseln";
    t["滚轮缩放"] = "Rad: Zoom";
    t["滚轮步进"] = "Rad-Schritt";
    t["点击阈值(ms)"] = "Klick-Schwelle(ms)";
    t["移动当前文件到回收站"] = "Papierkorb (Entf)";
    t["粘贴曲线"] = "Kurve einfuegen";
    t["缩小图片"] = "Verkleinern (Runter)";
    t["缩放速度"] = "Zoomgeschw.";
    t["网格细分"] = "Netz-Unterteil.";
    t["视频减速10%"] = "Video -10%";
    t["视频前进5秒"] = "Video +5s";
    t["视频加速10%"] = "Video +10%";
    t["视频后退5秒"] = "Video -5s";
    t["视频截帧保存到图片目录"] = "Videoframe speichern";
    t["视频暂停/播放切换"] = "Video Pause/Play (Leertaste)";
    t["边距比例"] = "Rand-Verh.";
    t["连续切图速率"] = "Wiederholrate";
    t["退出程序"] = "Beenden";
    t["逆时针微调10度"] = "Gegen-UZ fein 10°";
    t["逆时针旋转90度-Ctrl方向键左"] = "Gegen-UZ 90°";
    t["逆时针旋转90度"] = "Gegen-UZ 90°";
    t["重做操作"] = "Wiederh.";
    t["重置"] = "Zuruecksetzen";
    t["键盘步进"] = "Tast.-Schritt";
    t["长按延迟(秒)"] = "Halteverz.(s)";
    t["间隔最大(秒)"] = "Intervall max(s)";
    t["间隔最小(秒)"] = "Intervall min(s)";
    t["面板高度"] = "Panelhoehe";
    t["弹出提示时长(秒)"] = "Toast-Dauer(s)";
    t["歌词显示"] = "Liedtext";
    t["歌词字号"] = "Liedtext Schriftgr.";
    t["歌词字体"] = "Liedtext Schriftart";
    t["歌词颜色"] = "Liedtext Farbe";
    t["阴影颜色"] = "Schatten Farbe";
    t["顺时针微调10度"] = "UZ fein 10°";
    t["顺时针旋转90度-Ctrl方向键右"] = "UZ 90°";
    t["顺时针旋转90度"] = "UZ 90° (R)";
    t["鼠标"] = "Maus";
    t["插件开关"] = "Plugin-Schalter";
    t["插件由独立DLL提供，放于exe同目录plugins子目录"] =
        "Plugins separate DLLs im plugins Unterordner";
    t["撤销操作"] = "Rueckgaengig";
    t["放大图片"] = "Vergroessern (Hoch)";
    t["拖拽整条曲线而非单个控制点"] = "Ganze Kurve ziehen";
    t["拖拽阈值"] = "Zieh-Schwelle";
    t["确定"] = "OK";
    t["取消"] = "Abbrechen";
    t["应用"] = "Anwenden";
    t["另存为/格式转换"] = "Speichern unter";
    t["复制曲线/文件到剪贴板"] = "Kurve/Datei kopieren";
    t["复制曲线"] = "Kurve kopieren";
    t["媒体键：前进5秒"] = "Media: +5s";
    t["媒体键：后退5秒"] = "Media: -5s";
    t["媒体键：播放/暂停"] = "Media: Play/Pause";
    t["媒体键：静音切换"] = "Media: Stumm";
    t["媒体键：音量减小"] = "Media: Leiser";
    t["媒体键：音量增大"] = "Media: Lauter";
    t["对布料/全图布料施加深度冲击"] = "Tiefenimpuls";
    t["右键拖拽布料/全图布料质点"] = "Rechts ziehen: Partikel manipulieren";
    t["导航到上一张图片"] = "Vorheriges Bild (Links)";
    t["音乐模式下一张封面"] = "Naechstes Cover";
    t["音乐模式上一张封面"] = "Vorheriges Cover";
    t["音乐封面"] = "Cover";
    t["导航到下一张图片"] = "Naechstes Bild (Rechts)";
    t["全图布料: 关"] = "Stoff: Aus";
    t["全图布料: 开"] = "Stoff: Ein";
    t["微调图片位置向上"] = "Pos. fein hoch";
    t["微调图片位置向下"] = "Pos. fein runter";
    t["微调图片位置向右"] = "Pos. fein rechts";
    t["微调图片位置向左"] = "Pos. fein links";
    t["布料: 关"] = "Weichk.: Aus";
    t["布料: 开"] = "Weichk.: Ein";
    t["切换全图布料物理开关"] = "Stoff umschalten";
    t["切换微风效果"] = "Wind umschalten (W)";
    t["切换曲线覆盖层显示"] = "Kurven-Overlay umsch. (B)";
    t["切换布料物理开关"] = "Weichkoerper umsch.";
    t["切换驻留模式"] = "Verweilmodus (S)";
    t["删除所有曲线"] = "Alle Kurven loesch.";
    t["鼠标在控制点上时打开局部物体参数"] = "Lokale Objektparameter öffnen (auf Kontrollpunkt)";
    t["打开全图物理参数"] = "Globale Physikparameter öffnen";
    t["删除选中曲线"] = "Kurve loesch. (D)";
    t["删除曲线"] = "Kurve löschen";
    t["剪切曲线"] = "Kurve ausschneiden";
    // renderer + video panel
    t[" [视频]"] = " [Video]";
    t[" [动图]"] = " [GIF]";
    t["  音量:%d%%"] = "  Lautst:%d%%";
    t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1fs (%d%%)";
    t["  速度:%.0f%%"] = "  Tempo:%.0f%%";
    t["  EDSR:处理中..."] = "  EDSR:Verarbeitung...";
    t[" [驻留]"] = " [Verweilend]";
    t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:驻留  R:旋转  B:显隐  "
      "D:删除  Esc:退出"] =
        "Rad:Zoom  ←→:Navig  RMT:Kurve  LMT:Ziehen  S:Verweilen  R:Rotieren  "
        "B:Anzeigen  D:Löschen  Esc:Ende";
    t["风吹吹 v1.0"] = "Flow See See v1.0";
    t["音量: %d%%"] = "Lautst: %d%%";
    t["字幕: 关闭"] = "Untertitel: Aus";
    t["字幕: 未知"] = "Untertitel: Unbekannt";
    t["字幕: %s"] = "Untertitel: %s";
    t["字幕: [%s]"] = "Untertitel: [%s]";
    t["字幕: #%d"] = "Untertitel: #%d";
    t["配音: %s"] = "Audio: %s";
    t["配音: [%s]"] = "Audio: [%s]";
    t["配音: #%d"] = "Audio: #%d";
    t["配音: 默认"] = "Audio: Standard";
    t["声道: 5.1环绕"] = "Kanäle: 5.1 Surround";
    t["声道: 7.1环绕"] = "Kanäle: 7.1 Surround";
    t["声道: 立体声"] = "Kanäle: Stereo";
    t["关闭字幕"] = "Untertitel Aus";
    t["多声道 5.1"] = "Mehrkanal 5.1";
    t["立体声 2.0"] = "Stereo 2.0";
  }

  // ---- Español (es_ES) ----
  {
    LanguageData &ld = m_languages["es_ES"];
    ld.code = "es_ES";
    ld.name = "Español";
    auto &t = ld.translations;
    t["已保存"] = "Guardado";
    t["已复制曲线"] = "Curva copiada";
    t["已剪切曲线"] = "Curva cortada";
    t["已粘贴曲线"] = "Curva pegada";
    t["重做"] = "Rehacer";
    t["撤销"] = "Deshacer";
    t["软体编辑"] = "Edición cuerpo blando";
    t["右键拖拽"] = "Arrastrar derecho";
    t["微风开"] = "Viento: On";
    t["微风关"] = "Viento: Off";
    t["曲线已删除"] = "Curva eliminada";
    t["所有曲线已删除"] = "Todas las curvas eliminadas";
    t["暂停"] = "Pausa";
    t["播放"] = "Reproducir";
    t["静音"] = "Silenciado";
    t["删除失败"] = "Error al eliminar";
    t["不支持视频格式转换"] = "Conversión de video no soportada";
    t["无曲线可复制"] = "Sin curva para copiar";
    t["剪贴板为空"] = "Portapapeles vacío";
    t["无曲线可剪切"] = "Sin curva para cortar";
    t["已添加圆形"] = "Círculo añadido";
    t["已添加曲线"] = "Curva añadida";
    // Panel de parámetros físicos
    t["物理参数"] = "Parámetros físicos";
    t["全图物理参数"] = "Parámetros físicos globales";
    t["当前图片"] = "Imagen actual";
    t["重置为全局默认"] = "Restablecer a valores globales";
    t["清除本图参数"] = "Borrar parámetros de esta imagen";
    t["右键交互"] = "Interacción clic derecho";
    // 线框独立物理参数窗口
    t["线框物理参数"] = "Física de curva";
    t["局部物体参数"] = "Parámetros de objeto local";
    t["线框"] = "Curva";
    t["启用独立物理参数"] = "Activar física independiente";
    t["质量系数"] = "Factor de masa";
    t["阻尼"] = "Amortiguación";
    t["距离刚度"] = "Rigidez de distancia";
    t["清除"] = "Borrar";
    t["未启用独立参数，使用全局/本图设置"] = "Parámetros independientes desactivados, usando ajustes globales/imagen";
    t["无图片可保存"] = "Sin imagen para guardar";
    t["解码失败"] = "Decodificación fallida";
    t["驻留模式: 开"] = "Residente: On";
    t["驻留模式: 关"] = "Residente: Off";
    t["设置"] = "Configuración";
    t["关闭"] = "Cerrar";
    t["语言"] = "Idioma";
    t["显示"] = "Pantalla";
    t["常规"] = "General";
    t["文件关联"] = "Asociación de archivos";
    t["关联图片文件"] = "Asociar archivos de imagen";
    t["启动时自动注册图片关联"] = "Registrar asociación de imagen al inicio";
    t["关联视频文件"] = "Asociar archivos de vídeo";
    t["启动时自动注册视频关联"] = "Registrar asociación de vídeo al inicio";
    t["缩放"] = "Zoom";
    t["阴影"] = "Sombra";
    t["交互"] = "Interacción";
    t["窗口"] = "Ventana";
    t["插件"] = "Plugins";
    t["视频"] = "Video";
    t["布料"] = "Cuerpo blando";
    t["全图布料"] = "Tela";
    t["物理"] = "Física";
    t["微风"] = "Viento";
    t["导航"] = "Navegación";
    t["视图"] = "Vista";
    t["编辑"] = "Editar";
    t["媒体"] = "Media";
    t["退出程序"] = "Salir";
    t["下一张"] = "Siguiente";
    t["上一张"] = "Anterior";
    t["旋转90度"] = "Rotar 90°";
    t["键鼠设置"] = "Teclado/Ratón";
    t["视图变换"] = "Transformar";
    t["顺时针旋转90°"] = "Rotar horario 90°";
    t["逆时针旋转90°"] = "Rotar antihorario 90°";
    t["放大"] = "Ampliar";
    t["缩小"] = "Reducir";
    t["切换全屏"] = "Pantalla completa";
    t["原始尺寸"] = "Tamaño original";
    t["视频控制"] = "Controles de vídeo";
    t["播放"] = "Reproducir";
    t["暂停"] = "Pausa";
    t["后退 5秒"] = "Retroceder 5s";
    t["前进 5秒"] = "Avanzar 5s";
    t["加速"] = "Acelerar";
    t["减速"] = "Ralentizar";
    t["驻留模式"] = "Modo residente";
    t["退出驻留模式"] = "Salir del modo residente";
    t["隐藏线框编辑"] = "Ocultar edición wireframe";
    t["线框编辑"] = "Edición wireframe";
    t["视频截帧"] = "Captura de fotograma";
    t["留空=用户图片目录"] = "Vacío = carpeta Imágenes";
    t["浏览..."] = "Examinar...";
    t["复制文件"] = "Copiar archivo";
    t["格式转换"] = "Convertir formato";
    t["ON"] = "Sí";
    t["OFF"] = "No";
    t["OK"] = "OK";
    t["FAIL"] = "Fallo";
    t["删除文件"] = "Eliminar archivo";
    t["已复制"] = "Copiado";
    t["已删除"] = "Eliminado";
    t["设置"] = "Ajustes";
    t["添加"] = "Añadir";
    t["删除"] = "Quitar";
    t["按键中...(Esc取消)"] = "Pulsa tecla... (Esc cancela)";
    t["冲突"] = "Conflicto";
    t["共享按键"] = "Tecla compartida";
    t["滚轮上"] = "Rueda arriba";
    t["滚轮下"] = "Rueda abajo";
    t["左键"] = "Clic izquierdo";
    t["右键"] = "Clic derecho";
    t["中键"] = "Clic medio";
    t["新绑定会自动替换同按键的旧绑定"] =
        "Una tecla puede activar múltiples acciones";
    t["以下操作无法在键鼠设置中修改"] =
        "Las siguientes operaciones no se pueden modificar";
    t["左键拖拽: 拖拽图片平移（始终绑定左键，不可修改）"] =
        "Arrastrar izq.: Panorámica (siempre clic izq.)";
    t["右键绘制曲线: "
      "线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] =
        "Arrastrar der.: Dibujar curvas con wireframe visible (siempre clic "
        "der.)";
    t["右键长按: "
      "线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] =
        "Pulsación larga der.: Alternar wireframe (siempre clic der.)";
    t["曲线拖拽时滚轮: "
      "拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] =
        "Rueda al arrastrar curva: Escalar curva (solo contexto)";
    t["F1: 固定打开键鼠设置界面（不可修改）"] =
        "F1: Abrir ajustes de teclado/ratón (fijo)";
    t["F10: 固定打开设置界面（不可修改）"] = "F10: Abrir ajustes (fijo)";
    t["Esc: 设置窗口打开时关闭窗口，否则退出程序（不可修改）"] =
        "Esc: Cerrar ajustes o salir (fijo)";
    t["阴影开关"] = "Sombra";
    t["预加载数量"] = "Precarga";
    t["布料开关"] = "Cuerpo blando";
    t["重力加速度"] = "Gravedad";
    t["物理帧率"] = "FPS física";
    t["物理缩放"] = "Escala física";
    t["布料质量"] = "Masa cuerpo blando";
    t["布料网格"] = "Malla cuerpo blando";
    t["约束迭代"] = "Iter. restrfcción";
    t["阻尼比"] = "Amortiguación";
    t["刚度"] = "Rigidez";
    t["弹簧刚度"] = "Constante resorte";
    t["穹顶高度"] = "Altura cúpula";
    t["碰撞迭代"] = "Iter. colisión";
    t["布料初始与交互"] = "Cuerpo blando: impulso e interacción";
    t["初始冲量"] = "Impulso inicial";
    t["戳刺力度"] = "Fuerza de empuje";
    t["拖拽惯性"] = "Inercia de arrastre";
    t["嵌套质量倍率"] = "Mult. masa anidada";
    t["最大拉伸"] = "Estiramiento máx.";
    t["右键单击冲量"] = "Impulso clic der.";
    t["右键冲量半径"] = "Radio impulso der.";
    t["右键拖拽截断"] = "Corte arrastre der.";
    t["右键拖拽半径"] = "Radio arrastre der.";
    t["右键拖拽力度"] = "Fuerza arrastre der.";
    t["全图布料开关"] = "Tela";
    t["全图布料网格"] = "Malla tela";
    t["全图布料质量"] = "Masa tela";
    t["全图布料阻尼"] = "Amortiguación tela";
    t["全图布料刚度"] = "Rigidez tela";
    t["全图布料弹簧"] = "Resorte tela";
    t["全图布料拖拽惯性"] = "Inercia arrastre tela";
    t["全图布料初始与交互"] = "Tela: impulso e interacción";
    t["全图布料初始冲量"] = "Impulso inicial tela";
    t["全图布料最大拉伸"] = "Estiramiento máx. tela";
    t["全图布料右键单击冲量"] = "Impulso clic der. tela";
    t["全图布料右键冲量半径"] = "Radio impulso der. tela";
    t["全图布料右键拖拽截断"] = "Corte arrastre der. tela";
    t["全图布料右键拖拽半径"] = "Radio arrastre der. tela";
    t["全图布料右键拖拽力度"] = "Fuerza arrastre der. tela";
    t["微风开关"] = "Viento";
    t["方向"] = "Dirección";
    t["波纹波长"] = "Longitud de onda de onda";
    t["波纹频率"] = "Frecuencia de onda";
    t["已加载插件"] = "Plugins cargados";
    t["  无"] = "  Ninguno";
    t["设置改变即时生效，Esc关闭"] = "Cambios al instante, Esc para cerrar";
    // Keybind — Settings category
    t["打开/关闭设置界面"] = "Abrir/cerrar ajustes";
    t["打开键鼠设置界面"] = "Abrir/cerrar ajustes de teclado/ratón";
    t["插件API参考 v1"] = "Referencia API de Plugins v1";
    t["供第三方开发者参考 —— 纯DLL插件，无需fcc头文件"] =
        "Para desarrolladores — DLL pura, sin cabeceras fcc";
    t["入口函数"] = "Punto de entrada";
    t["插件分类"] = "Categorías de plugins";
    t["宿主回调"] = "Callbacks del host";
    t["视频插件接口"] = "Interfaz plugin de video";
    t["图像处理插件接口"] = "Interfaz plugin de procesamiento";
    t["最小示例插件"] = "Ejemplo mínimo";
    t["Ctrl缩放速度"] = "Velocidad zoom Ctrl";
    t["JPEG质量"] = "Calidad JPEG";
    t["MPV视频插件"] = "Plugin de video MPV";
    t["插件设置已更改，重启程序后生效"] =
        "Configuracion de plugins cambiada. Reinicie para aplicar.";
    t["OpenCV SR插件"] = "Plugin OpenCV SR";
    t["不透明度"] = "Opacidad";
    t["信息栏时长(ms)"] = "Dur. barra info(ms)";
    t["动画时长"] = "Duracion anim.";
    t["力度最大"] = "Fuerza max.";
    t["力度最小"] = "Fuerza min.";
    t["扩散范围"] = "Dispersion";
    t["持续时间(秒)"] = "Duracion(s)";
    t["垂直同步"] = "Sincron. vert.";
    t["最大帧率(200=不限)"] = "FPS máx(200=sin límite)";
    t["信息栏显示FPS"] = "FPS en barra info";
    t["默认驻留模式"] = "Modo residente por defecto";
    t["鼠标隐藏延迟(秒,最大=不隐藏)"] = "Retraso ocultar cursor(s,máx=nunca)";
    t["小图跳过阈值"] = "Umbral img pequeña";
    t["右键长按判定(秒)"] = "Mantener clic der.(s)";
    t["贝塞尔控制点数"] = "Puntos Bézier";
    t["控制点半径"] = "Radio manija";
    t["驻留长按(秒)"] = "Mantener residente(s)";
    t["长按上限(秒)"] = "Mantener máx.(s)";
    t["贝塞尔曲线"] = "Curva Bézier";
    t["恢复默认"] = "Restaurar predeterminado";
    t["关于"] = "Acerca de";
    t["软件简介"] = "Descripción";
    t["主要特性"] = "Características";
    t["版权声明"] = "Derechos de autor";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频"
      "播放"
      "等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] =
        "Flow See See es un visor de imágenes de alto rendimiento con física de cuerpo "
        "blando, simulación de tela, efectos de viento y reproducción de "
        "vídeo. Basado en ImGui y DirectX 11 para una experiencia interactiva "
        "fluida.";
    t["高性能图片浏览，后台预加载"] =
        "Navegación de imágenes de alto rendimiento, precarga en segundo plano";
    t["布料物理引擎，果冻质感交互"] =
        "Motor de física de cuerpo blando, interacción tipo gelatina";
    t["全图布料模拟，真实拖拽惯性"] =
        "Simulación de tela de imagen completa, inercia de arrastre realista";
    t["微风效果，随机力模拟自然风"] =
        "Efecto de viento, fuerza aleatoria simulando brisa natural";
    t["MPV视频播放，支持字幕/音轨/声道"] =
        "Reproducción de vídeo MPV, soporte de subtítulos/pistas/canales";
    t["多语言界面（中/英/日/法/德/西/繁）"] =
        "IU multilingüe (CN/EN/JP/FR/DE/ES/TW)";
    t["插件系统，纯DLL第三方扩展"] =
        "Sistema de plugins, extensiones DLL puras de terceros";
    t["文件关联，支持图片和视频格式"] =
        "Asociación de archivos, formatos de imagen y vídeo";
    t["版权所有 © 2024-2026 风吹吹 (Flow See See)。保留所有权利。"] =
        "Copyright © 2024-2026 Flow See See. Todos los derechos reservados.";
    t["本软件使用以下开源库：ImGui、GLFW、FreeType、nlohmann/"
      "json、mpv（LGPLv2.1+）。感谢开源社区的贡献。"] =
        "Este software usa las siguientes bibliotecas de código abierto: "
        "ImGui, GLFW, FreeType, nlohmann/json, mpv (LGPLv2.1+). Gracias a la "
        "comunidad de código abierto.";
    t["本软件按\"原样\"提供，不附带任何明示或暗示的担保。作者不对因使用本软件而"
      "产生的任何直接或间接损失承担责任。"] =
        "Este software se proporciona \"tal cual\" sin garantía expresa o "
        "implícita. El autor no se responsabiliza de daños directos o "
        "indirectos derivados del uso de este software.";
    t["版本: %s  编译时间: %s %s"] = "Versión: %s  Compilación: %s %s";
    t["最小缩放"] = "Zoom min.";
    t["模糊半径"] = "Radio desenfoque";
    t["滚轮切换"] = "Rueda: Cambiar";
    t["滚轮缩放"] = "Rueda: Zoom";
    t["滚轮步进"] = "Paso rueda";
    t["点击阈值(ms)"] = "Umbral clic(ms)";
    t["移动当前文件到回收站"] = "Papelera (Supr)";
    t["粘贴曲线"] = "Pegar curva";
    t["缩小图片"] = "Reducir (Abajo)";
    t["缩放速度"] = "Velocidad zoom";
    t["网格细分"] = "Subdiv. malla";
    t["视频减速10%"] = "Video -10%";
    t["视频前进5秒"] = "Video +5s";
    t["视频加速10%"] = "Video +10%";
    t["视频后退5秒"] = "Video -5s";
    t["视频截帧保存到图片目录"] = "Capturar frame video";
    t["视频暂停/播放切换"] = "Pausa/repr. video (Espacio)";
    t["边距比例"] = "Ratio margen";
    t["连续切图速率"] = "Velocidad repet.";
    t["退出程序"] = "Salir";
    t["逆时针微调10度"] = "Antihor. fino 10°";
    t["逆时针旋转90度-Ctrl方向键左"] = "Rot. antihor. 90°";
    t["逆时针旋转90度"] = "Rot. antihor. 90°";
    t["重做操作"] = "Rehacer";
    t["重置"] = "Reiniciar";
    t["键盘步进"] = "Paso teclado";
    t["长按延迟(秒)"] = "Retraso mant.(s)";
    t["间隔最大(秒)"] = "Intervalo max.(s)";
    t["间隔最小(秒)"] = "Intervalo min.(s)";
    t["面板高度"] = "Altura panel";
    t["弹出提示时长(秒)"] = "Dur. notificación(s)";
    t["歌词显示"] = "Letras";
    t["歌词字号"] = "Tamaño fuente letras";
    t["歌词字体"] = "Fuente letras";
    t["歌词颜色"] = "Color letras";
    t["阴影颜色"] = "Color sombra";
    t["顺时针微调10度"] = "Hor. fino 10°";
    t["顺时针旋转90度-Ctrl方向键右"] = "Rot. hor. 90°";
    t["顺时针旋转90度"] = "Rot. hor. 90° (R)";
    t["鼠标"] = "Raton";
    t["插件开关"] = "Interruptores plugin";
    t["插件由独立DLL提供，放于exe同目录plugins子目录"] =
        "Plugins DLL independ. subcarpeta plugins";
    t["撤销操作"] = "Deshacer";
    t["放大图片"] = "Ampliar (Arriba)";
    t["拖拽整条曲线而非单个控制点"] = "Arrastrar curva";
    t["拖拽阈值"] = "Umbral arrastre";
    t["确定"] = "OK";
    t["取消"] = "Cancelar";
    t["应用"] = "Aplicar";
    t["另存为/格式转换"] = "Guardar como";
    t["复制曲线/文件到剪贴板"] = "Copiar curva/archivo";
    t["复制曲线"] = "Copiar curva";
    t["媒体键：前进5秒"] = "Media: +5s";
    t["媒体键：后退5秒"] = "Media: -5s";
    t["媒体键：播放/暂停"] = "Media: Reproducir/Pausa";
    t["媒体键：静音切换"] = "Media: Silencio";
    t["媒体键：音量减小"] = "Media: Vol-";
    t["媒体键：音量增大"] = "Media: Vol+";
    t["对布料/全图布料施加深度冲击"] = "Impulso profundidad";
    t["右键拖拽布料/全图布料质点"] = "Arrastrar der. para manipular partículas";
    t["导航到上一张图片"] = "Imagen anterior (Izquierda)";
    t["音乐模式下一张封面"] = "Portada siguiente";
    t["音乐模式上一张封面"] = "Portada anterior";
    t["音乐封面"] = "Portadas";
    t["导航到下一张图片"] = "Imagen siguiente (Derecha)";
    t["全图布料: 关"] = "Tela: No";
    t["全图布料: 开"] = "Tela: Si";
    t["微调图片位置向上"] = "Ajustar arriba";
    t["微调图片位置向下"] = "Ajustar abajo";
    t["微调图片位置向右"] = "Ajustar der.";
    t["微调图片位置向左"] = "Ajustar izq.";
    t["布料: 关"] = "Cuerpo blando: No";
    t["布料: 开"] = "Cuerpo blando: Si";
    t["切换全图布料物理开关"] = "Alternar tela";
    t["切换微风效果"] = "Alternar viento (W)";
    t["切换曲线覆盖层显示"] = "Alternar curvas (B)";
    t["切换布料物理开关"] = "Alternar cuerpo blando";
    t["切换驻留模式"] = "Modo residente (S)";
    t["删除所有曲线"] = "Eliminar todas curvas";
    t["鼠标在控制点上时打开局部物体参数"] = "Abrir parámetros de objeto local (sobre punto de control)";
    t["打开全图物理参数"] = "Abrir parámetros físicos globales";
    t["删除选中曲线"] = "Eliminar curva (D)";
    t["删除曲线"] = "Eliminar curva";
    t["剪切曲线"] = "Cortar curva";
    // renderer + video panel
    t[" [视频]"] = " [Vídeo]";
    t[" [动图]"] = " [GIF]";
    t["  音量:%d%%"] = "  Vol:%d%%";
    t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1fs (%d%%)";
    t["  速度:%.0f%%"] = "  Veloc:%.0f%%";
    t["  EDSR:处理中..."] = "  EDSR:Procesando...";
    t[" [驻留]"] = " [Residente]";
    t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:驻留  R:旋转  B:显隐  "
      "D:删除  Esc:退出"] =
        "Rueda:Zoom  ←→:Naveg  Der:Curva  Izq:Arrastrar  S:Residente  R:Rotar  "
        "B:Mostrar  D:Borrar  Esc:Salir";
    t["风吹吹 v1.0"] = "Flow See See v1.0";
    t["音量: %d%%"] = "Vol: %d%%";
    t["字幕: 关闭"] = "Subtítulos: No";
    t["字幕: 未知"] = "Subtítulos: Desconocido";
    t["字幕: %s"] = "Subtítulos: %s";
    t["字幕: [%s]"] = "Subtítulos: [%s]";
    t["字幕: #%d"] = "Subtítulos: #%d";
    t["配音: %s"] = "Audio: %s";
    t["配音: [%s]"] = "Audio: [%s]";
    t["配音: #%d"] = "Audio: #%d";
    t["配音: 默认"] = "Audio: Predeterminado";
    t["声道: 5.1环绕"] = "Canales: 5.1 Surround";
    t["声道: 7.1环绕"] = "Canales: 7.1 Surround";
    t["声道: 立体声"] = "Canales: Estéreo";
    t["关闭字幕"] = "Subtítulos Desactivados";
    t["多声道 5.1"] = "Multicanal 5.1";
    t["立体声 2.0"] = "Estéreo 2.0";
  }

  // ---- 繁體中文 (zh_HK) ----
  {
    LanguageData &ld = m_languages["zh_HK"];
    ld.code = "zh_HK";
    ld.name = "繁體中文";
    auto &t = ld.translations;
    t["已保存"] = "已儲存";
    t["已复制曲线"] = "已複製線框";
    t["已剪切曲线"] = "已剪下線框";
    t["已粘贴曲线"] = "已貼上線框";
    t["重做"] = "重做";
    t["撤销"] = "復原";
    t["线框编辑"] = "線框編輯";
    t["右键拖拽"] = "右鍵拖曳";
    t["微风开"] = "微風: 開";
    t["微风关"] = "微風: 關";
    t["曲线已删除"] = "線框已刪除";
    t["所有曲线已删除"] = "所有線框已刪除";
    t["暂停"] = "暫停";
    t["播放"] = "播放";
    t["静音"] = "靜音";
    t["删除失败"] = "刪除失敗";
    t["不支持视频格式转换"] = "不支援影片格式轉換";
    t["无曲线可复制"] = "無線框可複製";
    t["剪贴板为空"] = "剪貼簿為空";
    t["无曲线可剪切"] = "無線框可剪下";
    t["已添加圆形"] = "已新增圓形";
    t["已添加曲线"] = "已新增曲線";
    // 物理參數面板
    t["物理参数"] = "物理參數";
    t["全图物理参数"] = "全圖物理參數";
    t["当前图片"] = "目前圖片";
    t["重置为全局默认"] = "重設為全域預設";
    t["清除本图参数"] = "清除本圖參數";
    t["右键交互"] = "右鍵互動";
    // 線框獨立物理參數視窗
    t["线框物理参数"] = "線框物理參數";
    t["局部物体参数"] = "局部物件參數";
    t["线框"] = "線框";
    t["启用独立物理参数"] = "啟用獨立物理參數";
    t["质量系数"] = "質量係數";
    t["阻尼"] = "阻尼";
    t["距离刚度"] = "距離剛度";
    t["清除"] = "清除";
    t["未启用独立参数，使用全局/本图设置"] = "未啟用獨立參數，使用全域/本圖設定";
    t["无图片可保存"] = "無圖片可儲存";
    t["解码失败"] = "解碼失敗";
    t["驻留模式: 开"] = "駐留模式: 開";
    t["驻留模式: 关"] = "駐留模式: 關";
    t["设置"] = "設定";
    t["关闭"] = "關閉";
    t["语言"] = "語言";
    t["显示"] = "顯示";
    t["常规"] = "一般";
    t["文件关联"] = "檔案關聯";
    t["关联图片文件"] = "關聯圖片檔案";
    t["启动时自动注册图片关联"] = "啟動時自動註冊圖片關聯";
    t["关联视频文件"] = "關聯影片檔案";
    t["启动时自动注册视频关联"] = "啟動時自動註冊影片關聯";
    t["缩放"] = "縮放";
    t["阴影"] = "陰影";
    t["交互"] = "互動";
    t["窗口"] = "視窗";
    t["插件"] = "外掛";
    t["视频"] = "影片";
    t["布料"] = "布料";
    t["全图布料"] = "全圖布料";
    t["物理"] = "物理";
    t["微风"] = "微風";
    t["导航"] = "導航";
    t["视图"] = "檢視";
    t["编辑"] = "編輯";
    t["媒体"] = "媒體";
    t["退出程序"] = "結束";
    t["下一张"] = "下一張";
    t["上一张"] = "上一張";
    t["旋转90度"] = "旋轉90度";
    t["键鼠设置"] = "鍵鼠設定";
    t["视图变换"] = "旋轉縮放";
    t["顺时针旋转90°"] = "順時針旋轉90°";
    t["逆时针旋转90°"] = "逆時針旋轉90°";
    t["放大"] = "放大";
    t["缩小"] = "縮小";
    t["切换全屏"] = "切換全螢幕";
    t["原始尺寸"] = "原始尺寸";
    t["视频控制"] = "影片控制";
    t["播放"] = "播放";
    t["暂停"] = "暫停";
    t["后退 5秒"] = "後退 5秒";
    t["前进 5秒"] = "前進 5秒";
    t["加速"] = "加速";
    t["减速"] = "減速";
    t["驻留模式"] = "常駐模式";
    t["退出驻留模式"] = "退出常駐模式";
    t["隐藏线框编辑"] = "隱藏線框編輯";
    t["线框编辑"] = "線框編輯";
    t["视频截帧"] = "視訊截幀";
    t["留空=用户图片目录"] = "留空=使用者圖片目錄";
    t["浏览..."] = "瀏覽...";
    t["复制文件"] = "複製檔案";
    t["格式转换"] = "格式轉換";
    t["ON"] = "開";
    t["OFF"] = "關";
    t["OK"] = "正常";
    t["FAIL"] = "失敗";
    t["删除文件"] = "刪除檔案";
    t["已复制"] = "已複製";
    t["已删除"] = "已刪除";
    t["布料: 开"] = "布料: 開";
    t["布料: 关"] = "布料: 關";
    t["全图布料: 开"] = "全圖布料: 開";
    t["全图布料: 关"] = "全圖布料: 關";
    t["设置"] = "設定";
    t["添加"] = "新增";
    t["删除"] = "刪除";
    t["按键中...(Esc取消)"] = "按鍵中...(Esc取消)";
    t["冲突"] = "衝突";
    t["共享按键"] = "共用按鍵";
    t["滚轮上"] = "滾輪上";
    t["滚轮下"] = "滾輪下";
    t["左键"] = "左鍵";
    t["右键"] = "右鍵";
    t["中键"] = "中鍵";
    t["新绑定会自动替换同按键的旧绑定"] = "一個按鍵可觸發多個功能";
    t["以下操作无法在键鼠设置中修改"] = "以下操作無法在鍵鼠設定中修改";
    t["左键拖拽: 拖拽图片平移（始终绑定左键，不可修改）"] =
        "左鍵拖曳: 拖曳圖片平移（始終綁定左鍵）";
    t["右键绘制曲线: "
      "线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] =
        "右鍵繪製曲線: 線框可見時右鍵拖曳繪製貝茲曲線（始終綁定右鍵）";
    t["右键长按: "
      "线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] =
        "右鍵長按: 線框可見時右鍵長按切換線框顯示/隱藏（始終綁定右鍵）";
    t["曲线拖拽时滚轮: "
      "拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] =
        "曲線拖曳時滾輪: 拖曳曲線過程中滾輪縮放曲線大小（上下文觸發）";
    t["F1: 固定打开键鼠设置界面（不可修改）"] =
        "F1: 固定開啟鍵鼠設定介面（不可修改）";
    t["F10: 固定打开设置界面（不可修改）"] =
        "F10: 固定開啟設定介面（不可修改）";
    t["Esc: 设置窗口打开时关闭窗口，否则退出程序（不可修改）"] =
        "Esc: 設定視窗開啟時關閉視窗，否則結束程式（不可修改）";
    t["阴影开关"] = "陰影";
    t["预加载数量"] = "預載入數量";
    t["布料开关"] = "布料模擬";
    t["重力加速度"] = "重力加速度";
    t["物理帧率"] = "物理幀率";
    t["物理缩放"] = "物理縮放";
    t["布料质量"] = "布料質量";
    t["布料网格"] = "布料網格";
    t["约束迭代"] = "約束迭代";
    t["阻尼比"] = "阻尼比";
    t["刚度"] = "剛度";
    t["弹簧刚度"] = "彈簧剛度";
    t["穹顶高度"] = "穹頂高度";
    t["碰撞迭代"] = "碰撞迭代";
    t["布料初始与交互"] = "布料初始與互動";
    t["初始冲量"] = "初始衝量";
    t["戳刺力度"] = "戳刺力度";
    t["拖拽惯性"] = "拖曳慣性";
    t["嵌套质量倍率"] = "巢狀質量倍率";
    t["最大拉伸"] = "最大拉伸";
    t["右键单击冲量"] = "右鍵點擊衝量";
    t["右键冲量半径"] = "右鍵衝量半徑";
    t["右键拖拽截断"] = "右鍵拖曳截斷";
    t["右键拖拽半径"] = "右鍵拖曳半徑";
    t["右键拖拽力度"] = "右鍵拖曳力度";
    t["全图布料开关"] = "全圖布料";
    t["全图布料网格"] = "全圖布料網格";
    t["全图布料质量"] = "全圖布料質量";
    t["全图布料阻尼"] = "全圖布料阻尼";
    t["全图布料刚度"] = "全圖布料剛度";
    t["全图布料弹簧"] = "全圖布料彈簧";
    t["全图布料拖拽惯性"] = "全圖布料拖曳慣性";
    t["全图布料初始与交互"] = "全圖布料初始與互動";
    t["全图布料初始冲量"] = "全圖布料初始衝量";
    t["全图布料最大拉伸"] = "全圖布料最大拉伸";
    t["全图布料右键单击冲量"] = "全圖布料右鍵點擊衝量";
    t["全图布料右键冲量半径"] = "全圖布料右鍵衝量半徑";
    t["全图布料右键拖拽截断"] = "全圖布料右鍵拖曳截斷";
    t["全图布料右键拖拽半径"] = "全圖布料右鍵拖曳半徑";
    t["全图布料右键拖拽力度"] = "全圖布料右鍵拖曳力度";
    t["微风开关"] = "微風";
    t["方向"] = "方向";
    t["波纹波长"] = "波紋波長";
    t["波纹频率"] = "波紋頻率";
    t["已加载插件"] = "已載入外掛";
    t["  无"] = "  無";
    t["设置改变即时生效，Esc关闭"] = "設定即時生效，Esc關閉";
    // Keybind — Settings category
    t["打开/关闭设置界面"] = "開啟/關閉設定介面";
    t["打开键鼠设置界面"] = "開啟鍵鼠設定介面";
    t["插件API参考 v1"] = "外掛API參考 v1";
    t["供第三方开发者参考 —— 纯DLL插件，无需fcc头文件"] =
        "供第三方開發者參考 — 純DLL外掛，無需fcc標頭檔";
    t["入口函数"] = "進入點";
    t["插件分类"] = "外掛分類";
    t["宿主回调"] = "宿主回呼";
    t["视频插件接口"] = "視訊外掛介面";
    t["图像处理插件接口"] = "影像處理外掛介面";
    t["最小示例插件"] = "最小範例外掛";
    t["Ctrl缩放速度"] = "Ctrl縮放速度";
    t["JPEG质量"] = "JPEG品質";
    t["MPV视频插件"] = "MPV影片外掛";
    t["插件设置已更改，重启程序后生效"] = "外掛設定已變更，重新啟動程式後生效";
    t["OpenCV SR插件"] = "OpenCV SR外掛";
    t["不透明度"] = "不透明度";
    t["信息栏时长(ms)"] = "資訊列時長(ms)";
    t["动画时长"] = "動畫時長";
    t["力度最大"] = "力度最大";
    t["力度最小"] = "力度最小";
    t["扩散范围"] = "擴散範圍";
    t["持续时间(秒)"] = "持續時間(秒)";
    t["最大帧率(200=不限)"] = "最大幀率(200=不限)";
    t["垂直同步"] = "垂直同步";
    t["信息栏显示FPS"] = "資訊列顯示FPS";
    t["默认驻留模式"] = "預設駐留模式";
    t["鼠标隐藏延迟(秒,最大=不隐藏)"] = "滑鼠隱藏延遲(秒,最大=不隱藏)";
    t["小图跳过阈值"] = "小圖跳過閾值";
    t["右键长按判定(秒)"] = "右鍵長按判定(秒)";
    t["贝塞尔控制点数"] = "貝茲控制點數";
    t["控制点半径"] = "控制點半徑";
    t["驻留长按(秒)"] = "駐留長按(秒)";
    t["长按上限(秒)"] = "長按上限(秒)";
    t["贝塞尔曲线"] = "貝茲曲線";
    t["恢复默认"] = "恢復預設";
    t["关于"] = "關於";
    t["软件简介"] = "軟體簡介";
    t["主要特性"] = "主要特性";
    t["版权声明"] = "版權聲明";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频"
      "播放"
      "等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] =
        "風吹吹是一款高效能圖片檢視器，支援柔體物理、全图布料模擬、微風效果、影"
        "片播"
        "放等進階功能。基於ImGui和DirectX 11渲染，提供流暢的互動體驗。";
    t["高性能图片浏览，后台预加载"] = "高效能圖片瀏覽，背景預載入";
    t["布料物理引擎，果冻质感交互"] = "柔體物理引擎，果凍質感互動";
    t["全图布料模拟，真实拖拽惯性"] = "全圖布料模擬，真實拖曳慣性";
    t["微风效果，随机力模拟自然风"] = "微風效果，隨機力模擬自然風";
    t["MPV视频播放，支持字幕/音轨/声道"] = "MPV影片播放，支援字幕/音軌/聲道";
    t["多语言界面（中/英/日/法/德/西/繁）"] =
        "多語言介面（中/英/日/法/德/西/繁）";
    t["插件系统，纯DLL第三方扩展"] = "外掛系統，純DLL第三方擴充";
    t["文件关联，支持图片和视频格式"] = "檔案關聯，支援圖片和影片格式";
    t["版权所有 © 2024-2026 风吹吹 (Flow See See)。保留所有权利。"] =
        "版權所有 © 2024-2026 風吹吹 (Flow See See)。保留所有權利。";
    t["本软件使用以下开源库：ImGui、GLFW、FreeType、nlohmann/"
      "json、mpv（LGPLv2.1+）。感谢开源社区的贡献。"] =
        "本軟體使用以下開源庫：ImGui、GLFW、FreeType、nlohmann/"
        "json、mpv（LGPLv2.1+）。感謝開源社群的貢獻。";
    t["本软件按\"原样\"提供，不附带任何明示或暗示的担保。作者不对因使用本软件而"
      "产生的任何直接或间接损失承担责任。"] =
        "本軟體按「原樣」提供，不附帶任何明示或暗示的擔保。作者不對因使用本軟體"
        "而產生的任何直接或間接損失承擔責任。";
    t["版本: %s  编译时间: %s %s"] = "版本: %s  編譯時間: %s %s";
    t["最小缩放"] = "最小縮放";
    t["模糊半径"] = "模糊半徑";
    t["滚轮切换"] = "滾輪切換";
    t["滚轮缩放"] = "滾輪縮放";
    t["滚轮步进"] = "滾輪步進";
    t["点击阈值(ms)"] = "點擊閾值(ms)";
    t["移动当前文件到回收站"] = "移動檔案到資源回收筒";
    t["粘贴曲线"] = "貼上線框";
    t["缩小图片"] = "縮小圖片";
    t["缩放速度"] = "縮放速度";
    t["网格细分"] = "網格細分";
    t["视频减速10%"] = "影片減速10%";
    t["视频前进5秒"] = "影片前進5秒";
    t["视频加速10%"] = "影片加速10%";
    t["视频后退5秒"] = "影片後退5秒";
    t["视频截帧保存到图片目录"] = "影片截幀儲存";
    t["视频暂停/播放切换"] = "影片暫停/播放";
    t["边距比例"] = "邊距比例";
    t["连续切图速率"] = "連續切圖速率";
    t["退出程序"] = "退出程式";
    t["逆时针微调10度"] = "逆時針微調10度";
    t["逆时针旋转90度-Ctrl方向键左"] = "逆時針旋轉90度";
    t["逆时针旋转90度"] = "逆時針旋轉90度";
    t["重做操作"] = "重做操作";
    t["重置"] = "重設";
    t["键盘步进"] = "鍵盤步進";
    t["长按延迟(秒)"] = "長按延遲(秒)";
    t["间隔最大(秒)"] = "間隔最大(秒)";
    t["间隔最小(秒)"] = "間隔最小(秒)";
    t["面板高度"] = "面板高度";
    t["弹出提示时长(秒)"] = "彈出提示時長(秒)";
    t["歌词显示"] = "歌詞顯示";
    t["歌词字号"] = "歌詞字號";
    t["歌词字体"] = "歌詞字體";
    t["歌词颜色"] = "歌詞顏色";
    t["阴影颜色"] = "陰影顏色";
    t["顺时针微调10度"] = "順時針微調10度";
    t["顺时针旋转90度-Ctrl方向键右"] = "順時針旋轉90度";
    t["顺时针旋转90度"] = "順時針旋轉90度";
    t["鼠标"] = "滑鼠";
    t["插件开关"] = "外掛開關";
    t["插件由独立DLL提供，放于exe同目录plugins子目录"] =
        "外掛由獨立DLL提供，放於exe同目錄plugins子目錄";
    t["撤销操作"] = "復原操作";
    t["放大图片"] = "放大圖片";
    t["拖拽整条曲线而非单个控制点"] = "拖曳整條曲線而非單個控制點";
    t["拖拽阈值"] = "拖曳閾值";
    t["确定"] = "確定";
    t["取消"] = "取消";
    t["应用"] = "套用";
    t["另存为/格式转换"] = "另存為/格式轉換";
    t["复制曲线/文件到剪贴板"] = "複製曲線/檔案到剪貼簿";
    t["复制曲线"] = "複製線框";
    t["媒体键：前进5秒"] = "媒體鍵：前進5秒";
    t["媒体键：后退5秒"] = "媒體鍵：後退5秒";
    t["媒体键：播放/暂停"] = "媒體鍵：播放/暫停";
    t["媒体键：静音切换"] = "媒體鍵：靜音切換";
    t["媒体键：音量减小"] = "媒體鍵：音量減小";
    t["媒体键：音量增大"] = "媒體鍵：音量增大";
    t["对布料/全图布料施加深度冲击"] = "對布料/全圖布料施加深度衝擊";
    t["右键拖拽布料/全图布料质点"] = "右鍵拖曳操作布料/全圖布料質點";
    t["导航到上一张图片"] = "導航到上一張圖片";
    t["音乐模式下一张封面"] = "音樂模式下一張封面";
    t["音乐模式上一张封面"] = "音樂模式上一張封面";
    t["音乐封面"] = "音樂封面";
    t["导航到下一张图片"] = "導航到下一張圖片";
    t["微调图片位置向上"] = "微調圖片位置向上";
    t["微调图片位置向下"] = "微調圖片位置向下";
    t["微调图片位置向右"] = "微調圖片位置向右";
    t["微调图片位置向左"] = "微調圖片位置向左";
    t["切换全图布料物理开关"] = "切換全圖布料物理開關";
    t["切换微风效果"] = "切換微風效果";
    t["切换曲线覆盖层显示"] = "切換曲線覆蓋層顯示";
    t["切换布料物理开关"] = "切換布料物理開關";
    t["切换驻留模式"] = "切換駐留模式";
    t["删除所有曲线"] = "刪除所有線框";
    t["鼠标在控制点上时打开局部物体参数"] = "滑鼠在控制點上時開啟局部物件參數";
    t["打开全图物理参数"] = "開啟全圖物理參數";
    t["删除选中曲线"] = "刪除選中線框";
    t["删除曲线"] = "刪除線框";
    t["剪切曲线"] = "剪下線框";
    // renderer + video panel
    t[" [视频]"] = " [影片]";
    t[" [动图]"] = " [動圖]";
    t["  音量:%d%%"] = "  音量:%d%%";
    t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1f秒 (%d%%)";
    t["  速度:%.0f%%"] = "  速度:%.0f%%";
    t["  EDSR:处理中..."] = "  EDSR:處理中...";
    t[" [驻留]"] = " [駐留]";
    t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:驻留  R:旋转  B:显隐  "
      "D:删除  Esc:退出"] = "滾輪:縮放  左右:導航  右鍵:畫曲線  左鍵:控制點  "
                            "S:駐留  R:旋轉  B:顯隱  D:刪除  Esc:退出";
    t["风吹吹 v1.0"] = "Flow See See v1.0";
    t["音量: %d%%"] = "音量: %d%%";
    t["字幕: 关闭"] = "字幕: 關閉";
    t["字幕: 未知"] = "字幕: 未知";
    t["字幕: %s"] = "字幕: %s";
    t["字幕: [%s]"] = "字幕: [%s]";
    t["字幕: #%d"] = "字幕: #%d";
    t["配音: %s"] = "配音: %s";
    t["配音: [%s]"] = "配音: [%s]";
    t["配音: #%d"] = "配音: #%d";
    t["配音: 默认"] = "配音: 預設";
    t["声道: 5.1环绕"] = "聲道: 5.1環繞";
    t["声道: 7.1环绕"] = "聲道: 7.1環繞";
    t["声道: 立体声"] = "聲道: 立體聲";
    t["关闭字幕"] = "關閉字幕";
    t["多声道 5.1"] = "多聲道 5.1";
    t["立体声 2.0"] = "立體聲 2.0";
  }

  // Build available list — English first (default)
  m_availableList.clear();
  m_availableList.push_back({"en_US", "English"});
  m_availableList.push_back({"zh_CN", "简体中文"});
  m_availableList.push_back({"zh_HK", "繁體中文"});
  m_availableList.push_back({"ja_JP", "日本語"});
  m_availableList.push_back({"fr_FR", "Français"});
  m_availableList.push_back({"de_DE", "Deutsch"});
  m_availableList.push_back({"es_ES", "Español"});
}

void I18n::init() {
  m_currentCode = "en_US"; // fallback default

#ifdef _WIN32
  LANGID uiLang = GetUserDefaultUILanguage();
  DWORD primary = PRIMARYLANGID(uiLang);
  DWORD sub = SUBLANGID(uiLang);
  switch (primary) {
  case LANG_CHINESE: {
    if (sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG ||
        sub == SUBLANG_CHINESE_MACAU || sub == SUBLANG_CHINESE_SINGAPORE) {
      if (sub == SUBLANG_CHINESE_SINGAPORE)
        m_currentCode = "zh_CN";
      else
        m_currentCode = "zh_HK";
    } else {
      m_currentCode = "zh_CN";
    }
    break;
  }
  case LANG_JAPANESE:
    m_currentCode = "ja_JP";
    break;
  case LANG_FRENCH:
    m_currentCode = "fr_FR";
    break;
  case LANG_GERMAN:
    m_currentCode = "de_DE";
    break;
  case LANG_SPANISH:
    m_currentCode = "es_ES";
    break;
  default:
    m_currentCode = "en_US";
    break;
  }
  char exePath[MAX_PATH];
  if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
    char *s = strrchr(exePath, '\\');
    if (s) {
      *s = '\0';
      std::string jsonPath = std::string(exePath) + "\\language.json";
      m_jsonPath = jsonPath;
      if (!std::filesystem::exists(jsonPath)) {
        save(jsonPath);
      } else {
        load(jsonPath);
      }
    }
  }
#endif
}

void I18n::load(const std::string &path) {
  m_jsonPath = path;
  if (!std::filesystem::exists(path)) {
    save(path);
    return;
  }
  try {
    std::ifstream ifs(path);
    json j;
    ifs >> j;
    ifs.close();

    // NOTE: current_language is intentionally NOT read from language.json.
    // Language selection is stored ONLY in fcc.json (by settingsInit).
    // language.json stores custom translations only.

    // Load custom languages (merge over defaults)
    if (j.contains("languages") && j["languages"].is_object()) {
      for (auto &[code, langData] : j["languages"].items()) {
        if (code == "zh_CN")
          continue; // zh_CN is always identity

        LanguageData &ld = m_languages[code];
        ld.code = code;
        if (langData.contains("name"))
          ld.name = langData["name"].get<std::string>();
        if (langData.contains("translations") &&
            langData["translations"].is_object()) {
          for (auto &[key, val] : langData["translations"].items()) {
            ld.translations[key] = val.get<std::string>();
          }
        }

        // Add to available list if not present
        bool found = false;
        for (auto &p : m_availableList) {
          if (p.first == code) {
            found = true;
            break;
          }
        }
        if (!found) {
          m_availableList.push_back({code, ld.name});
        }
      }
    }
  } catch (const std::exception &e) {
    dbgPrint("[i18n] Failed to load language.json: %s\n", e.what());
  }
}

void I18n::save(const std::string &path) const {
  try {
    json j;
    // NOTE: current_language is intentionally NOT written to language.json.
    // Language selection is stored ONLY in fcc.json.
    // language.json stores custom translations only.
    j["languages"] = json::object();

    for (auto &[code, ld] : m_languages) {
      if (code == "zh_CN")
        continue; // Don't save identity language

      json langObj;
      langObj["name"] = ld.name;
      langObj["translations"] = json::object();
      for (auto &[key, val] : ld.translations) {
        langObj["translations"][key] = val;
      }
      j["languages"][code] = langObj;
    }

    std::ofstream ofs(path);
    ofs << j.dump(2);
    ofs.close();
  } catch (const std::exception &e) {
    dbgPrint("[i18n] Failed to save language.json: %s\n", e.what());
  }
}

void I18n::setLanguage(const std::string &code) {
  if (m_languages.count(code)) {
    m_currentCode = code;
  }
}

void I18n::setLanguage(Language lang) {
  switch (lang) {
  case Language::en_US:
    m_currentCode = "en_US";
    break;
  case Language::zh_CN:
    m_currentCode = "zh_CN";
    break;
  case Language::zh_HK:
    m_currentCode = "zh_HK";
    break;
  case Language::ja_JP:
    m_currentCode = "ja_JP";
    break;
  case Language::fr_FR:
    m_currentCode = "fr_FR";
    break;
  case Language::de_DE:
    m_currentCode = "de_DE";
    break;
  case Language::es_ES:
    m_currentCode = "es_ES";
    break;
  default:
    m_currentCode = "en_US";
    break;
  }
}

std::string I18n::currentLanguageName() const {
  for (auto &p : m_availableList) {
    if (p.first == m_currentCode)
      return p.second;
  }
  return m_currentCode;
}

const std::vector<std::pair<std::string, std::string>> &
I18n::availableLanguages() const {
  return m_availableList;
}

const char *I18n::tr(const char *key) const {
  if (!key)
    return "";

  // Current language lookup
  auto it = m_languages.find(m_currentCode);
  if (it != m_languages.end()) {
    auto tit = it->second.translations.find(key);
    if (tit != it->second.translations.end())
      return tit->second.c_str();
  }

  // Fallback: key itself is Chinese text, serves as final fallback
  return key;
}

std::string I18n::trs(const std::string &key) const {
  return std::string(tr(key.c_str()));
}

void I18n::addLanguage(const std::string &code, const std::string &name) {
  LanguageData &ld = m_languages[code];
  ld.code = code;
  ld.name = name;
  m_availableList.push_back({code, name});
}

void I18n::setTranslation(const std::string &langCode, const std::string &key,
                          const std::string &value) {
  m_languages[langCode].translations[key] = value;
}

bool I18n::hasTranslation(const std::string &key) const {
  auto it = m_languages.find(m_currentCode);
  if (it == m_languages.end())
    return false;
  return it->second.translations.count(key) > 0;
}
