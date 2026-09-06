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

  // ---- 中文 (zh_CN) — keys ARE the Chinese text, so identity mapping ----
  {
    LanguageData &ld = m_languages["zh_CN"];
    ld.code = "zh_CN";
    ld.name = "中文";
    // Non-Chinese keys need explicit zh_CN translations
    auto &t = ld.translations;
    t["ON"] = "开";
    t["OFF"] = "关";
    t["OK"] = "正常";
    t["FAIL"] = "失败";
    t["视图变换"] = "旋转缩放";
    // 布料→布料 (zh_CN only)
    t["布料"] = "布料";
    t["布料开关"] = "局部物理";
    t["布料: 开"] = "布料: 开";
    t["布料: 关"] = "布料: 关";
    t["布料质量"] = "布料质量";
    t["布料网格"] = "布料网格";
    t["布料初始与交互"] = "布料初始与交互";
    t["切换布料物理开关"] = "切换布料物理开关";
    // 全图布料→全图布料 (zh_CN only)
    t["全图布料"] = "全图布料";
    t["全图布料开关"] = "全图动感";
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
    // 软体编辑→局部物体编辑 (zh_CN)
    t["局部物体编辑"] = "局部物体编辑";
    t["退出物体编辑"] = "退出物体编辑";
    t["物理模拟"] = "物理模拟";
    t["特效编辑"] = "特效编辑";
    t["退出特效编辑"] = "退出特效编辑";
    t["粒子系统编辑"] = "特效编辑";
    t["退出粒子编辑"] = "退出特效编辑";
    t["编辑图片"] = "编辑图片";
    t["打开..."] = "打开...";
    t["右键画线框"] = "右键画线框";
    t["已添加圆形"] = "已添加圆形";
    t["已添加椭圆"] = "已添加椭圆";
    t["已添加曲线"] = "已添加曲线";
    t["已添加矩形线框"] = "已添加矩形线框";
    t["恢复默认"] = "恢复默认";
    t["关于"] = "关于";
    t["关于 风吹吹"] = "关于 风吹吹";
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
    t["多语言界面（中/英/日/法/德/西）"] =
        "多语言界面（中/英/日/法/德/西）";
    t["插件系统，纯DLL第三方扩展"] = "插件系统，纯DLL第三方扩展";
    t["文件关联，支持图片和视频格式"] = "文件关联，支持图片和视频格式";
    t["版权所有 © 2024-2026 风吹吹 (Fan See See)。保留所有权利。"] =
        "版权所有 © 2024-2026 风吹吹 (Fan See See)。保留所有权利。";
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
    t["鼠标在控制点上时开关局部物体参数"] = "鼠标在控制点上时开关局部物体参数";
    t["打开/关闭全图物理参数"] = "打开/关闭全图物理参数";
    t["打开/关闭键鼠设置界面"] = "打开/关闭键鼠设置界面";
    t["已复制曲线"] = "已复制线框";
    t["已剪切曲线"] = "已剪切线框";
    t["已粘贴曲线"] = "已粘贴线框";
    t["曲线已删除"] = "线框已删除";
    t["所有曲线已删除"] = "所有线框已删除";
    t["无曲线可复制"] = "无线框可复制";
    // #1702: 线框合并/去重 (控制点右键菜单)
    t["线框合并"] = "线框合并";
    t["线框去重"] = "线框去重";
    t["线框已合并"] = "线框已合并";
    t["线框已去重"] = "线框已去重";
    t["无重叠线框"] = "无重叠线框";
    t["无曲线可剪切"] = "无线框可剪切";
    t["复制文件"] = "复制文件";
    t["格式转换"] = "格式转换";
    t["移入回收站"] = "移入回收站";
    // 保存到文件元数据
    t["保存到文件元数据"] = "保存到文件元数据";
    t["已保存到文件元数据"] = "已保存到文件元数据";
    t["保存失败"] = "保存失败";
    // 物理参数面板 (zh_CN)
    t["物理参数"] = "物理参数";
    t["全图物理参数"] = "全图物理参数";
    t["当前图片"] = "当前图片";
    t["重置为全局默认"] = "重置为全局默认";
    t["清除本图参数"] = "清除本图参数";
    t["右键交互"] = "右键交互";
    // 线框独立物理参数窗口
    t["线框物理参数"] = "线框物理参数";
    t["局部物体属性"] = "局部物体属性";
    t["局部物体参数"] = "局部物体参数";
    t["物体属性"] = "物体属性";
    t["物体属性-地面"] = "地面";
    t["物体属性-水面"] = "水面";
    t["物体属性-天空"] = "天空";
    t["物体属性-静物"] = "静物";
    t["物体属性-布料"] = "布料";
    t["物体属性-挂饰"] = "挂饰";
    t["物体属性-人脸"] = "人脸";
    t["物体属性-树林"] = "树林";
    t["物体属性-草地"] = "草地";
    t["透视效果"] = "透视效果";
    t["0=俯视; 1=立看水平面, 底角20°等腰三角(下大上小且扁)"] =
        "0=俯视; 1=立看水平面, 底角20°等腰三角且底边放大覆盖≥半图(下大上小且扁)";
    t["0=俯视; 1=立看水平面, 底角20°等腰三角且底边放大覆盖≥半图(下大上小且扁)"] =
        "0=俯视; 1=立看水平面, 底角20°等腰三角且底边放大覆盖≥半图(下大上小且扁)";
    t["线框"] = "线框";
    // #1695: 自动匹配轮廓 (zh_CN恒等)
    t["自动匹配轮廓"] = "自动匹配轮廓";
    t["已匹配轮廓"] = "已匹配轮廓";
    t["图像像素不可用"] = "图像像素不可用";
    t["自动匹配轮廓 #%d"] = "自动匹配轮廓 #%d";
    t["粒度"] = "粒度";
    t["匹配中..."] = "匹配中...";
    t["色相权重"] = "色相权重";
    t["饱和度权重"] = "饱和度权重";
    t["明度权重"] = "明度权重";
    t["色相差异计入轮廓判定的强度\n色相环距离对明暗变化稳定\n对症亮度相近但颜色不同的弱对比边界"] = "色相差异计入轮廓判定的强度\n色相环距离对明暗变化稳定\n对症亮度相近但颜色不同的弱对比边界";
    t["饱和度差异计入轮廓判定的强度\n区分浓色与淡色/灰白边界"] = "饱和度差异计入轮廓判定的强度\n区分浓色与淡色/灰白边界";
    t["明度(HSV的V)差异计入轮廓判定的强度\n与亮度容差互补的明暗维度"] = "明度(HSV的V)差异计入轮廓判定的强度\n与亮度容差互补的明暗维度";
    t["确认"] = "确认";
    t["与种子点颜色的相似度阈值\n值越大匹配范围越广"] = "与种子点颜色的相似度阈值\n值越大匹配范围越广";
    t["匹配区域边缘柔化半径(像素)\n值越大轮廓越平滑"] = "匹配区域边缘柔化半径(像素)\n值越大轮廓越平滑";
    t["以原线框为基准中心缩放并在偏移位置匹配轮廓\n0.50=原样匹配\n减小=向内收缩匹配(0=收缩至消失)\n增大=向外扩张匹配(1=扩张至全图)"] = "以原线框为基准中心缩放并在偏移位置匹配轮廓\n0.50=原样匹配\n减小=向内收缩匹配(0=收缩至消失)\n增大=向外扩张匹配(1=扩张至全图)";
    t["轮廓简化容差(像素)\n值越小控制点越多(细节丰富)\n值越大控制点越少(更平滑)"] = "轮廓简化容差(像素)\n值越小控制点越多(细节丰富)\n值越大控制点越少(更平滑)";
    t["匹配失败 — 调整容差或缩放参数"] = "匹配失败 — 调整容差或缩放参数";
    t["应用"] = "应用";
    t["恢复默认"] = "恢复默认";
    t["编辑器"] = "编辑器";
    t["看图"] = "看图";
    t["吸附"] = "吸附";
    t["控制点"] = "控制点";
    t["关闭"] = "关闭";
    t["启用独立物理参数"] = "启用独立物理参数";
    t["质量系数"] = "质量系数";
    t["阻尼"] = "阻尼";
    t["距离刚度"] = "距离刚度";
    t["清除"] = "清除";
    t["未启用独立参数，使用全局/本图设置"] = "未启用独立参数，使用全局/本图设置";
    // 音乐封面选择
    t["风吹吹"] = "风吹吹";
    t["内嵌"] = "内嵌";
    t["外部"] = "外部";
    t["加载..."] = "加载...";
    // 歌词
    t["显示歌词"] = "显示歌词";
    t["隐藏歌词"] = "隐藏歌词";
    t["无歌词"] = "无歌词";
    t["下载歌词"] = "下载歌词";
    t["保存为内嵌歌词"] = "保存为内嵌歌词";
    // CLI帮助(键"CLI_HELP"为非中文, zh需显式映射; 各CLI输出键=中文原文, 恒等回退无需列出)
    t["CLI_HELP"] =
        "fcc %s (%s) — 极简图片浏览工具\n\n"
        "用法:\n"
        "  fcc <图片路径|目录> [选项]\n"
        "  fcc convert <输入> <输出> [--quality N]   格式转换(扩展名决定格式,支持动画)\n"
        "  fcc resize <输入> <输出> <WxH|N%%|Wx|xH>   缩放(WxH=精确尺寸 N%%=等比 Wx/xH=单边)\n"
        "  fcc rotate <输入> <输出> <角度> [--bg #RRGGBB]  旋转(90整数倍无损/任意角度)\n"
        "  fcc python <command>     Python脚本/pip管理\n\n"
        "选项:\n"
        "  --convert <输出路径>    格式转换（无UI），扩展名决定格式\n"
        "  --quality <N>           JPEG/WebP 质量 1-100（默认95）\n"
        "  --gen-shader-cache [目录] 预编译本机 HLSL 缓存（安装/构建用）\n"
        "  --gen-gl-shader-cache [目录] 预编译 GL 粒子 shader 缓存（安装/构建用）\n"
        "  --shader_cache           生成着色器缓存到 exe 旁 .cache\\shader_cache 目录\n"
        "  --installer <target>     生成自解压安装程序（文件附加到 exe 尾部，不压缩）\n"
        "  --associate_file_types[=ext1,ext2,...]  关联媒体文件类型并退出（无参数=全部）\n"
        "  --unassociate_file_types 取消所有媒体文件类型关联并退出\n"
        "  --desktop-wallpaper-off  关闭桌面背景模式并恢复原系统壁纸后退出（卸载器用）\n"
        "  --shot <输出.png>       截图模式\n"
        "  --screenshot           屏幕截屏模式（全局热键触发）\n"
        "  --auto-test             自动化测试（昆虫粒子渲染验证）\n"
        "  --test-all              全量测试\n"
        "  --log-positions         记录位置\n"
        "  --no-exit               不自动退出\n"
        "  --cpu                   强制 CPU 柔体 (不限帧; 左上角显示证据)\n"
        "  --always-clothes        仅静止图+强制全图布料; 布料未就绪绝不显示平面图\n"
        "  -h, --help              显示帮助\n\n"
        "支持格式: PNG JPEG WebP BMP TIFF GIF TGA PCX AVIF WebM FCC CUR ANI XCUR ICO\n"
        "转换目标: PNG JPEG BMP TGA WebP AVIF WebM GIF FCC CUR ANI XCUR ICO\n";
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
    // Screenshot tool
    t["拖拽选择截屏区域    ESC 取消"] = "Drag to select    ESC to cancel";
    t["已复制到剪贴板"] = "Copied to clipboard";
    t["箭头"] = "Arrow";
    t["直线"] = "Line";
    t["矩形"] = "Rect";
    t["文字"] = "Text";
    t["输入文字"] = "Enter text";
    t["预设"] = "Preset";
    t["撤销 (Ctrl+Z)"] = "Undo (Ctrl+Z)";
    t["完成"] = "Done";
    t["标注"] = "Annotate";
    t["标注工具"] = "Annotation tools";
    t["重选"] = "Reset";
    t["重新选区"] = "Reset selection";
    t["保存"] = "Save";
    t["保存为文件"] = "Save to file";
    t["复制"] = "Copy";
    t["复制到剪贴板 (Enter)"] = "Copy to clipboard (Enter)";
    t["编辑"] = "Edit";
    t["打开系统编辑器"] = "Open in system editor";
    t["取消"] = "Cancel";
    t["取消 (ESC)"] = "Cancel (ESC)";
    t["输入标注文字:"] = "Enter annotation text:";
    // Screenshot tool - new features
    t["截屏帮助##shot_help"] = "Screenshot Help##shot_help";
    t["操作方式（帮助窗口不会被截取）"] = "Controls (help window is excluded from capture)";
    t["左键拖拽 — 矩形选择截屏区域"] = "Left drag - Rectangle select";
    t["Ctrl+左键点击 — 选择程序窗口区域"] = "Ctrl+Left click - Select window region";
    t["右键拖拽 — 画贝塞尔曲线选区"] = "Right drag - Draw Bezier curve selection";
    t["Ctrl+右键点击 — 魔术棒自动轮廓"] = "Ctrl+Right click - Magic wand auto contour";
    t["曲线内左键拖拽 — 移动曲线"] = "Left drag inside curve - Move curve";
    t["曲线内滚轮 — 缩放曲线(步进1px)"] = "Wheel inside curve - Scale curve (1px step)";
    t["控制点左键拖拽 — 移动控制点"] = "Left drag on handle - Move control point";
    t["控制点右键 — 菜单(复制/剪切/粘贴/删除/撤销/重做)"] = "Right click on handle - Menu (copy/cut/paste/delete/undo/redo)";
    t["按 H 键可再次打开此帮助"] = "Press H to reopen this help";
    t["复制线框"] = "Copy curve";
    t["剪切线框"] = "Cut curve";
    t["粘贴线框"] = "Paste curve";
    t["删除线框"] = "Delete curve";
    t["椭圆"] = "Ellipse";
    t["画笔"] = "Brush";
    t["颜色"] = "Color";
    t["选择颜色"] = "Select color";
    t["字体"] = "Font";
    t["大小"] = "Size";
    t["清空"] = "Clear";
    t["清空所有线框"] = "Clear all frames";
    t["左键拖拽 — 矩形线框"] = "Left drag - Rectangle frame";
    t["右键拖拽 — 画贝塞尔曲线线框"] = "Right drag - Bezier curve frame";
    t["线框内左键拖拽 — 移动线框"] = "Left drag inside frame - Move frame";
    t["线框内滚轮 — 缩放线框"] = "Wheel inside frame - Scale frame";
    t["线框内右键 — 菜单(复制/剪切/粘贴/删除/撤销/重做)"] = "Right click inside frame - Menu (copy/cut/paste/delete/undo/redo)";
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
    // #1702: 线框合并/去重 (控制点右键菜单)
    t["线框合并"] = "Merge Wireframes";
    t["线框去重"] = "Trim Overlaps";
    t["线框已合并"] = "Wireframes merged";
    t["线框已去重"] = "Overlaps trimmed";
    t["无重叠线框"] = "No overlapping wireframes";
    t["暂停"] = "Pause";
    t["播放"] = "Play";
    t["静音"] = "Muted";
    t["删除失败"] = "Delete failed";
    t["不支持视频格式转换"] = "Video conversion not supported";
    t["无曲线可复制"] = "No curve to copy";
    t["剪贴板为空"] = "Clipboard empty";
    t["无曲线可剪切"] = "No curve to cut";
    t["保存到文件元数据"] = "Save to file metadata";
    t["已保存到文件元数据"] = "Saved to file metadata";
    t["保存失败"] = "Save failed";
    t["已添加圆形"] = "Circle added";
    t["已添加曲线"] = "Curve added";
    t["已添加矩形线框"] = "Rectangle frame added";
    t["左键画线框"] = "LMB draw wireframe";
    t["矩形线框"] = "Rectangle frame";
    t["矩形线框 ( Ctrl )"] = "Rectangle frame ( Ctrl )";
    t["曲线精度"] = "Curve precision";
    t["开启后绘制矩形线框(4角直线边框)\n也可按住Ctrl键临时强制矩形线框"] = "Draw rectangle wireframe (4-corner straight edges)\nHold Ctrl to force rectangle mode temporarily";
    // 物理参数面板
    t["物理参数"] = "Physics Parameters";
    t["全图物理参数"] = "Global Physics";
    t["当前图片"] = "Current image";
    t["重置为全局默认"] = "Reset to global default";
    t["清除本图参数"] = "Clear per-image params";
    t["右键交互"] = "Right-click interaction";
    // 线框独立物理参数窗口
    t["线框物理参数"] = "Curve Physics";
    t["局部物体属性"] = "Local Object Properties";
    t["局部物体参数"] = "Local Object Params";
    t["物体属性"] = "Object Kind";
    t["物体属性-地面"] = "Ground";
    t["物体属性-水面"] = "Water";
    t["物体属性-天空"] = "Sky";
    t["物体属性-静物"] = "Prop";
    t["物体属性-布料"] = "Cloth";
    t["物体属性-挂饰"] = "Ornament";
    t["物体属性-人脸"] = "Face";
    t["物体属性-树林"] = "Forest";
    t["物体属性-草地"] = "Grass";
    t["透视效果"] = "Perspective";
    t["0=俯视; 1=立看水平面, 底角20°等腰三角(下大上小且扁)"] =
        "0=top-down; 1=side view, 20° triangle with enlarged base covering ≥half image";
    t["0=俯视; 1=立看水平面, 底角20°等腰三角且底边放大覆盖≥半图(下大上小且扁)"] =
        "0=top-down; 1=side view, 20° triangle with enlarged base covering ≥half image";
    t["线框"] = "Curve";
    t["启用独立物理参数"] = "Enable independent physics";
    t["质量系数"] = "Mass factor";
    t["阻尼"] = "Damping";
    t["距离刚度"] = "Distance stiffness";
    t["清除"] = "Clear";
    t["未启用独立参数，使用全局/本图设置"] = "Independent params disabled, using global/per-image settings";
    t["无图片可保存"] = "No image to save";
    t["解码失败"] = "Decode failed";
    t["速退模式: 关"] = "Quick Exit: Off";
    t["速退模式：鼠标离图即退出"] = "Quick Exit: Exit on mouse leave";
    t["滚轮缩放"] = "Wheel: Zoom";
    t["滚轮切换"] = "Wheel: Switch";
    t["顶置: 开"] = "Topmost: On";
    t["顶置: 关"] = "Topmost: Off";
    // #1782 幻灯片模式（信息栏播放/暂停按钮）
    t["幻灯片: 开"] = "Slideshow: On";
    t["幻灯片: 关"] = "Slideshow: Off";
    t["幻灯片"] = "Slideshow";
    t["幻灯片间隔(秒)"] = "Slideshow interval(s)";
    t["播放/暂停"] = "Play/Pause";
    // #7822 特效级别开关 (完整键, 避免与均衡器"中"=C等裸键冲突)
    t["特效:无"] = "FX:None";
    t["特效:低"] = "FX:Low";
    t["特效:中"] = "FX:Mid";
    t["特效:高"] = "FX:High";
    t["特效:自动"] = "FX:Auto";
    t["无GPU: 特效不可用"] = "No GPU: FX unavailable";
    t["当前:高"] = "Current: High";
    t["当前:中"] = "Current: Mid";
    t["当前:低"] = "Current: Low";
    t["当前:无"] = "Current: None";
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
    t["视频截帧"] = "Capture Frame";
    t["Windows桌面背景"] = "Windows Desktop Background";
    t["克隆"] = "Clone";
    t["适应"] = "Fit";
    t["拉伸"] = "Stretch";
    t["已设为 Windows 桌面背景"] = "Set as Windows Desktop Background";
    t["已取消 Windows 桌面背景"] = "Windows Desktop Background cleared";
    t["设为桌面背景失败"] = "Failed to set desktop background";
    t["无法设为桌面背景"] = "Cannot set as desktop background";
    t["退出程序"] = "Exit";
    t["下一张"] = "Next";
    t["上一张"] = "Previous";
    t["旋转90度"] = "Rotate 90°";
    t["键鼠设置"] = "Key/Mouse";
    // Context menu items
    t["视图变换"] = "Transform";
    t["平移/旋转/缩放(M)"] = "Transform(M)";
    t["顺时针旋转90°"] = "Rotate CW 90°";
    t["逆时针旋转90°"] = "Rotate CCW 90°";
    t["顺时针旋转1°"] = "Rotate CW 1°";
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
    t["速退模式"] = "Quick Exit Mode";
    t["关闭速退模式"] = "Disable Quick Exit";
    t["退出物体编辑"] = "Exit Object Edit";
    t["局部物体编辑"] = "Local Object Edit";
    t["物理模拟"] = "Physics";
    t["特效编辑"] = "Effects";
    t["退出特效编辑"] = "Exit Effects";
    t["粒子系统编辑"] = "Effects";
    t["退出粒子编辑"] = "Exit Effects";
    t["编辑图片"] = "Edit Image";
    t["打开..."] = "Open...";
    t["右键画线框"] = "Right-click to draw";
    t["已添加椭圆"] = "Ellipse added";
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
    t["移入回收站"] = "Move to Recycle Bin";
    t["已复制"] = "Copied";
    t["已删除"] = "Deleted";
    t["设置"] = "Settings";
    t["添加"] = "Add";
    t["删除"] = "Remove";
    t["按键中..."] = "Press key...";
    // Settings labels
    t["阴影开关"] = "Shadow";
    t["预加载数量"] = "Preload count";
    t["内嵌图片起始宽度"] = "Embedded image width";
    t["风吹吹默认显示宽度"] = "FCC default display width";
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
    t["界面字体"] = "UI font";
    t["界面字号"] = "UI font size";
    t["歌词颜色"] = "Lyrics color";
    t["阴影颜色"] = "Shadow color";
    t["布料开关"] = "Local Physics";
    t["重力加速度"] = "Gravity";
    t["物理帧率"] = "Physics FPS";
    t["鼠标更新频率"] = "Mouse Update FPS";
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
    t["全图布料开关"] = "Motion";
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
    t["声浪系统"] = "Sound wave system";
    t["声浪基础力度"] = "Sound wave base force";
    t["声浪力度系数"] = "Sound wave force factor";
    t["声浪持续时间"] = "Sound wave duration";
    t["声浪波纹波长"] = "Sound wave ripple wavelength";
    t["声浪波纹频率"] = "Sound wave ripple frequency";
    t["律动力度倍率"] = "Groove force multiplier";

    t["重低音力度倍率"] = "Bass force multiplier";
    t["全图气动倍率"] = "Full-image air drive multiplier";
    t["声浪效果"] = "Sound Wave Effect";
    t["声浪##airwave"] = "Airwave##airwave";
    t["全图气动"] = "Full-image air drive";
    t["恢复默认"] = "Reset to defaults";
    t["力度系数"] = "Force factor";
    t["持续时间"] = "Duration";
    t["波纹波长"] = "Ripple wavelength";
    t["方向"] = "Direction";
    t["低音能量"] = "Bass energy";
    t["声浪力度"] = "Sound wave force";
    t["综合强度"] = "Overall intensity";
    t["律动"] = "Groove";
    t["重低音"] = "Bass burst";
    t["声浪监控面板"] = "Sound wave monitor panel";
    t["声浪方向"] = "Sound wave direction";
    t["力度方向"] = "Force direction";
    t["气动方向"] = "Aero direction";
    t["律动力度"] = "Groove force";

    t["重低音力度"] = "Bass force";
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
    t["速退长按(秒)"] = "Quick exit hold(s)";
    t["长按上限(秒)"] = "Long press max(s)";
    t["贝塞尔曲线"] = "Bezier Curve";
    t["恢复默认"] = "Restore Defaults";
    t["关于"] = "About";
    t["关于 风吹吹"] = "About FCC";
    t["软件简介"] = "Overview";
    t["主要特性"] = "Key Features";
    t["版权声明"] = "Copyright";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频"
      "播放"
      "等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] =
        "Fan See See is a high-performance image viewer featuring soft body physics, "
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
    t["多语言界面（中/英/日/法/德/西）"] =
        "Multilingual UI (CN/EN/JP/FR/DE/ES)";
    t["插件系统，纯DLL第三方扩展"] =
        "Plugin system with pure DLL third-party extensions";
    t["文件关联，支持图片和视频格式"] =
        "File association for image and video formats";
    t["版权所有 © 2024-2026 风吹吹 (Fan See See)。保留所有权利。"] =
        "Copyright © 2024-2026 Fan See See. All rights reserved.";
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
    t["导航到第一张图片"] = "Jump to first image";
    t["导航到最后一张图片"] = "Jump to last image";
    t["往前跳转列表的1/10"] = "Jump backward by 1/10 of the list";
    t["往后跳转列表的1/10"] = "Jump forward by 1/10 of the list";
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
    t["顺时针旋转1度"] = "Rotate +1°";
    t["顺时针旋转90度-Ctrl方向键右"] = "Rotate 90° clockwise";
    t["逆时针旋转90度-Ctrl方向键左"] = "Rotate 90° counter-clockwise";
    t["另存为/格式转换"] = "Save as / convert format";
    t["复制曲线/文件到剪贴板"] = "Copy curve/file to clipboard";
    t["复制曲线"] = "Copy curve";
    t["剪切曲线"] = "Cut curve";
    t["粘贴曲线"] = "Paste curve";
    t["撤销操作"] = "Undo";
    t["重做操作"] = "Redo";
    t["删除选中曲线"] = "Delete selected curve (Shift+D)";
    t["删除曲线"] = "Delete Curve";
    t["删除控制点"] = "Delete control point";
    t["添加控制点"] = "Add control point";
    t["自动匹配轮廓"] = "Auto-fit contour";
    t["已匹配轮廓"] = "Contour matched";
    t["图像像素不可用"] = "Image pixels unavailable";
    t["自动匹配轮廓 #%d"] = "Auto-fit contour #%d";
    t["粒度"] = "Granularity";
    t["匹配中..."] = "Matching...";
    t["色相权重"] = "Hue weight";
    t["饱和度权重"] = "Saturation weight";
    t["明度权重"] = "Value weight";
    t["色相差异计入轮廓判定的强度\n色相环距离对明暗变化稳定\n对症亮度相近但颜色不同的弱对比边界"] = "Strength of hue difference in contour matching\nHue-ring distance is stable under lighting changes\nTargets weak-contrast edges (similar brightness, different color)";
    t["饱和度差异计入轮廓判定的强度\n区分浓色与淡色/灰白边界"] = "Strength of saturation difference in contour matching\nDistinguishes vivid vs pale / grayish-white edges";
    t["明度(HSV的V)差异计入轮廓判定的强度\n与亮度容差互补的明暗维度"] = "Strength of value (HSV V) difference in contour matching\nBrightness dimension complementing tolerance";
    t["确认"] = "Confirm";
    t["与种子点颜色的相似度阈值\n值越大匹配范围越广"] = "Color similarity threshold from seed point\nHigher = wider match range";
    t["匹配区域边缘柔化半径(像素)\n值越大轮廓越平滑"] = "Edge softening radius of matched region (px)\nHigher = smoother contour";
    t["以原线框为基准中心缩放并在偏移位置匹配轮廓\n0.50=原样匹配\n减小=向内收缩匹配(0=收缩至消失)\n增大=向外扩张匹配(1=扩张至全图)"] = "Center-scale the original frame and match the contour at the offset position\n0.50 = match as-is\nLower = contract inward (0 = shrink to nothing)\nHigher = expand outward (1 = expand to full image)";
    t["轮廓简化容差(像素)\n值越小控制点越多(细节丰富)\n值越大控制点越少(更平滑)"] = "Contour simplification tolerance (px)\nLower = more control points (more detail)\nHigher = fewer control points (smoother)";
    t["匹配失败 — 调整容差或缩放参数"] = "Match failed — adjust tolerance or scale";
    t["应用"] = "Apply";
    t["恢复默认"] = "Reset";
    t["编辑器"] = "Editor";
    t["看图"] = "Viewer";
    t["吸附"] = "snapped";
    t["控制点"] = "points";
    t["关闭"] = "Close";
    t["删除控制点(锚点)"] = "Delete control point (anchor)";
    t["添加控制点(锚点)"] = "Add control point (anchor)";
    t["控制点已删除"] = "Control point deleted";
    t["控制点已添加"] = "Control point added";
    t["无可重做"] = "Nothing to redo";
    t["精度"] = "Precision";
    t["控制轮廓曲率精度\n值越小→控制点越多(细节丰富)\n值越大→控制点越少(更平滑)"] = "Controls contour curvature precision\nLower = more control points (more detail)\nHigher = fewer control points (smoother)";
    t["删除所有曲线"] = "Delete all curves";
    t["鼠标在控制点上时开关局部物体参数"] = "Toggle local object params (hover over control point)";
    t["打开/关闭全图物理参数"] = "Open/close global physics params";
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
    t["切换速退模式"] = "Toggle quick exit (S)";
    t["退出程序"] = "Exit program";
    t["打开/关闭设置界面"] = "Open/close settings";
    t["打开/关闭键鼠设置界面"] = "Open/close keybind settings";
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
        "F1: Open/close keybind settings (fixed)";
    t["F10: 固定打开设置界面（不可修改）"] = "F10: Open settings (fixed)";
    t["Esc: 设置窗口打开时关闭窗口，否则退出程序（不可修改）"] =
        "Esc: Close settings window if open, otherwise exit (fixed)";
    t["Esc: 同时绑定「关闭弹出窗口」和「退出程序」。"
       "有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"] =
        "Esc: Dual-bound to 'Close popup' and 'Exit'. "
        "Closes popup if one is open, otherwise exits";
    t["关闭弹出窗口（设置/物理参数/粒子面板）"] =
        "Close popup (settings/physics/particle panel)";
    // renderer.cpp + video_control_panel.cpp
    t[" [视频]"] = " [Video]";
    t[" [动图]"] = " [GIF]";
    t["  音量:%d%%"] = "  Vol:%d%%";
    t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1fs (%d%%)";
    t["  速度:%.0f%%"] = "  Speed:%.0f%%";
    t["  EDSR:处理中..."] = "  EDSR:Processing...";

    t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:速退  R:旋转  B:显隐  "
      "D:删除  Esc:退出"] =
        "Wheel:Zoom  L/R:Navigate  RMB:Draw  LMB:Drag  S:Resident  R:Rotate  "
        "B:Toggle  D:Delete  Esc:Exit";
    t["风吹吹 v1.0"] = "Fan See See v1.0";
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
    // 均衡器
    t["声道平衡"] = "Channel Balance";
    t["左"] = "L";
    t["右"] = "R";
    t["中"] = "C";
    t["关闭字幕"] = "Subtitles Off";
    t["多声道 5.1"] = "Multich 5.1";
    t["立体声 2.0"] = "Stereo 2.0";
    // 音乐封面选择
    t["风吹吹"] = "Fan See See";
    t["内嵌"] = "Embedded";
    t["外部"] = "External";
    t["加载..."] = "Load...";
    // 歌词
    t["显示歌词"] = "Show Lyrics";
    t["隐藏歌词"] = "Hide Lyrics";
    t["无歌词"] = "No Lyrics";
    t["下载歌词"] = "Download Lyrics";
    t["保存为内嵌歌词"] = "Save as Embedded Lyrics";
    // ---- 粒子系统UI ----
    t["粒子效果"] = "Particles";
    t["激活"] = "Active";
    t["恢复默认"] = "Reset";
    t["暂无粒子配置"] = "No particle config";
    t["添加"] = "Add";
    t["新增"] = "New";
    t["删除"] = "Delete";
    t["配置 %d: %s"] = "Config %d: %s";
    t["确定"] = "OK";
    t["取消"] = "Cancel";
    t["改名"] = "Rename";
    t["自定义"] = "Custom";
    t["保存为预设"] = "Save Preset";
    t["环境参数"] = "Environment";
    t["风力"] = "Wind";
    t["风向"] = "Wind direction";
    t["湍流"] = "Turbulence";
    t["最大粒子数"] = "Max Particles";
    t["发射位置"] = "Emit Position";
    t["全图"] = "Full Area";
    t["顶部"] = "Top";
    t["底部"] = "Bottom";
    t["逆风侧"] = "Upwind";
    t["固定位置"] = "Fixed Pos";
    t["位置模式"] = "Pos Mode";
    t["位置X"] = "Pos X";
    t["位置Y"] = "Pos Y";
    t["粒子参数"] = "Particle Params";
    t["模型分类"] = "Model Class";
    t["默认"] = "Default";
    t["随机"] = "Random";
    t["变体1"] = "V1"; t["变体2"] = "V2"; t["变体3"] = "V3"; t["变体4"] = "V4"; t["变体5"] = "V5";
    t["变体6"] = "V6"; t["变体7"] = "V7"; t["变体8"] = "V8"; t["变体9"] = "V9"; t["变体10"] = "V10";
    t["发射形状"] = "Shape";
    t["重力"] = "Gravity";
    t["质量"] = "Mass";
    t["风感度"] = "Wind Factor";
    t["大小"] = "Size";
    t["寿命(秒)"] = "Life(s)";
    t["发射率(/秒)"] = "Emit/s";
    t["音效音量"] = "SFX Volume";
    t["烟花升空/爆炸/碎裂音效总音量"] = "Master volume for firework launch/boom/crackle SFX";
    t["颜色"] = "Color";
    t["外部风力叠加"] = "External Wind";
    t["微风系数"] = "Breeze";
    t["声浪系数"] = "Airwave";
    t["碰撞"] = "Collision";
    t["像素碰撞"] = "Pixel Collision";
    t["未命名"] = "Untitled";
    t["未知预设"] = "Unknown Preset";
    t["未知"] = "Unknown";
    t["自定义预设"] = "Custom Preset";
    // 粒子类型名
    t["落叶"] = "Leaf"; t["花瓣"] = "Petal"; t["蒲公英"] = "Dandelion";
    t["纸片"] = "Paper"; t["火星"] = "Spark"; t["飞鸟"] = "Bird";
    t["雪花"] = "Snow"; t["雨"] = "Rain"; t["冰雹"] = "Hail";
    t["闪电"] = "Lightning"; t["火焰"] = "Fire"; t["蒸汽"] = "Steam";
    t["云雾"] = "Cloud"; t["蒸汽/云雾"] = "Cloud";
    t["烟雾"] = "Smoke"; t["烟花"] = "Firework";
    t["水花"] = "Splash"; t["水波"] = "Ripple";
    t["昆虫"] = "Insect";
    t["标准"] = "Standard";
    // VFX panel labels
    t["特效参数"] = "VFX Params";
    t["雨痕长度"] = "Streak Length";
    t["水花强度"] = "Splash";
    t["蓬松度"] = "Fluffiness";
    t["闪光"] = "Sparkle";
    t["翻滚"] = "Tumble";
    t["分叉"] = "Branching";
    t["火焰强度"] = "Fire Intensity";
    t["湍流"] = "Turbulence";
    t["热度"] = "Heat";
    t["云雾密度"] = "Cloud Density";
    t["柔软度"] = "Softness";
    t["升腾"] = "Rise";
    t["烟雾密度"] = "Smoke Density";
    t["升腾速度"] = "Rise Speed";
    t["扩散速度"] = "Spread Speed";
    t["暗度"] = "Darkness";
    t["扩散"] = "Spread";
    t["强度"] = "Intensity";
    t["细节"] = "Detail";
    t["次级"] = "Secondary";
    // Particle model variant names
    t["柳叶"] = "Willow";
    t["枫叶"] = "Maple";
    t["竹叶"] = "Bamboo";
    t["梧桐叶"] = "Sycamore";
    t["常春藤"] = "Ivy";
    t["银杏叶"] = "Ginkgo";
    t["桑叶"] = "Mulberry";
    t["樱桃叶"] = "Cherry";
    t["橡树叶"] = "Oak";
    t["桦树叶"] = "Birch";
    t["玫瑰"] = "Rose";
    t["樱花"] = "CherryBlossom";
    t["桃花"] = "Peach";
    t["玉兰花"] = "Magnolia";
    t["茉莉花"] = "Jasmine";
    t["彼岸花"] = "SpiderLily";
    t["菊花"] = "Chrysanthemum";
    t["风信子"] = "Hyacinth";
    t["月见草"] = "EveningPrimrose";
    t["茶花"] = "Camellia";
    t["梅花"] = "PlumBlossom";
    t["腊梅"] = "Wintersweet";
    t["枝状晶"] = "Dendrite";
    t["扇形板"] = "SectorPlate";
    t["针柱晶"] = "Needle";
    t["星状板"] = "StellarPlate";
    t["卡通星"] = "CartoonStar";
    t["蓬松雪"] = "Fluffy";
    t["几何晶"] = "Geometric";
    t["符文晶"] = "RuneCrystal";
    t["螺旋冰"] = "SpiralIce";
    t["棱光莲"] = "PrismLotus";
    t["水蒸气01"] = "Steam01";
    t["水蒸气02"] = "Steam02";
    t["毒气01"] = "Toxic01";
    t["毒气02"] = "Toxic02";
    t["水汽白云"] = "VaporCloud";
    t["棉花白云"] = "CottonCloud";
    t["乌云01"] = "DarkCloud01";
    t["乌云02"] = "DarkCloud02";
    t["雾气01"] = "Mist01";
    t["雾气02"] = "Mist02";
    // 烟雾变体 (v58: 升腾系 3水蒸气/3热雾/4烟)
    t["沸腾水汽"] = "BoilingVapor";
    t["温泉水汽"] = "SpringSteam";
    t["蒸汽熨斗"] = "IronJet";
    t["桑拿热雾"] = "SaunaHaze";
    t["温泉热雾"] = "SpringHaze";
    t["火山酸雾"] = "VolcanicFume";
    t["炊烟袅袅"] = "ChimneySmoke";
    t["浓密黑烟"] = "ThickBlack";
    t["香炉青烟"] = "IncenseWisp";
    t["蜡烛余烟"] = "CandleWisp";
    // 昆虫变体
    t["闪蝶"] = "Morpho";
    t["凤蝶"] = "Swallowtail";
    t["粉蝶"] = "Cabbage";
    t["斑蝶"] = "Monarch";
    t["蜜蜂"] = "Honeybee";
    t["甲虫"] = "Beetle";
    t["蜻蜓"] = "Dragonfly";
    t["豆娘"] = "Damselfly";
    t["炫彩蝶"] = "GlowWing";
    t["小精灵"] = "Pixie";
    // #7926 火星发光模型变体
    t["光点"] = "GlowDot";
    t["星芒"] = "Star4";
    t["十字光"] = "Cross";
    t["螺旋屑"] = "Spiral";
    t["六角星"] = "HexStar";
    t["萤火虫"] = "Firefly";
    t["熔滴"] = "MeltDrop";
    t["电弧"] = "Arc";
    t["流星"] = "Meteor";
t["光斑"] = "GlowSpot";
    // #1679 飞鸟变体
    t["雀"] = "Sparrow";
    t["燕"] = "Swallow";
    t["鹰"] = "Eagle";
    t["雁"] = "Goose";
    t["鹤"] = "Crane";
    t["鸽群"] = "DoveFlock";
    t["雀群"] = "SparrowFlock";
    t["雁阵"] = "GooseV";
    t["海鸥"] = "Seagulls";
    t["火烈鸟"] = "Flamingos";
    t["圆砾"] = "Round";
    t["扁盘"] = "Disk";
    t["六棱"] = "Hex";
    t["菱晶"] = "Diamond";
    t["粗砾"] = "Cluster";
    t["细霰"] = "Graupel";
    t["巨块"] = "Chunk";
    t["纺锤"] = "Spindle";
    t["切面"] = "Facet";
    t["双晶"] = "Twin";
    t["云地直闪"] = "CloudGround";
    t["分叉云地"] = "ForkedCG";
    t["云间横闪"] = "CloudCloud";
    t["珠闪"] = "Bead";
    t["面闪"] = "Sheet";
    t["紫电"] = "Purple";
    t["青电"] = "Cyan";
    t["球闪"] = "Ball";
    t["多回击"] = "MultiStroke";
    t["蛛网闪"] = "Spider";
    t["篝火"] = "Campfire";
    t["火炬"] = "Torch";
    t["炉火"] = "Furnace";
    t["野火"] = "Wildfire";
    t["烛火"] = "Candle";
    t["喷枪火焰"] = "Blowtorch";
    t["白热核"] = "WhiteHot";
    t["余烬"] = "Embers";
    t["喷射火舌"] = "Jet";
    t["喷射方向"] = "Jet direction";
    t["火焰喷射方向; 12=向上. 根部沿此方向喷出, 尾部逐渐上飘 (喷枪火焰几乎不飘, 喷射火舌按强度维持方向)"] = "Flame jet direction; 12=up. Base ejects along this direction, tail drifts upward gradually (blowtorch flame barely drifts, jet flame holds direction by intensity)";
    t["地火丛"] = "Ground";
    t["金球绽放"] = "GoldSphere";
    t["闪烁半球"] = "FlashHemi";
    t["盘旋喷泉"] = "SpiralFountain";
    t["彩闪绽放"] = "ColorFlash";
    t["大椰树"] = "PalmTree";
    t["满天星"] = "StarrySky";
    t["橙盘旋"] = "OrangeSpiral";
    t["盘龙升天"] = "DragonRise";
    t["蓝球绽放"] = "BlueSphere";
    t["黄闪半球"] = "YellowHemi";
    // Particle panel extras (params/tooltips)
    t["烟花个数"] = "Firework Count";
    t["同时存在的烟花场数(升空至爆花消散); 爆星/曳尾不另占名额"] =
        "Concurrent firework shows (ascent until burst fades); stars/trails do not count";
    t["视角(俯→仰)"] = "View (Top→Up)";
    t["大小(随机上限)"] = "Size (Random Cap)";
    t["实际大小在 上限×30% ~ 上限 之间随机"] =
        "Actual size is random between 30% and 100% of the cap";
    t["爆星寿命系数(不影响crackle); 默认1"] =
        "Star lifetime scale (not crackle); default 1";
    t["下落速度(px/s)"] = "Fall Speed (px/s)";
    t["不透明度"] = "Opacity";
    t["飞行速度"] = "Fly Speed";
    t["1=原速, 2=默认(×2), 最大10"] = "1=base speed, 2=default (×2), max 10";
    t["分支概率"] = "Branch Chance";
    t["Branching — 中点处分叉概率, 默认0.80"] =
        "Branching — mid-point split chance, default 0.80";
    t["递归深度"] = "Recursion Depth";
    t["Detail — 中点位移递归层数, 默认7"] =
        "Detail — mid-point displace recursion depth, default 7";
    t["抖动幅度"] = "Jitter";
    t["Displacement — 中点垂直偏移, 默认100"] =
        "Displacement — mid-point vertical offset, default 100";
    t["线条粗细"] = "Line Width";
    t["Thickness — 电弧线宽, 默认2"] = "Thickness — arc line width, default 2";
    t["光晕颜色"] = "Glow Color";
    t["Glow Color — 电弧光晕色; 主颜色用下方色相 (Core Color)"] =
        "Glow Color — arc glow; use Hue below for core color";
    t["主颜色"] = "Core Color";
    t["密度"] = "Density";
    t["雨丝粗细"] = "Streak Width";
    t["水花大小"] = "Splash Size";
    t["水面远近"] = "Water Distance";
    t["折射幅度"] = "Refraction";
    t["涟漪强度"] = "Ripple Strength";
    t["晶透"] = "Clarity";
    t["晶面锐度"] = "Facet Sharpness";
    t["不规则度"] = "Irregularity";
    t["爆点亮度"] = "Burst Brightness";
    t["曳尾"] = "Trail";
    t["余烬闪烁"] = "Ember Sparkle";
    t["体积"] = "Volume";
    t["变化速度"] = "Change Speed";
    t["光照水平角度"] = "Light Roll";
    t["光照俯仰角度"] = "Light Pitch°";
    t["光照强度"] = "Light Intensity";
    t["环境光系数"] = "Ambient Coef";
    t["环境光=全图平均色×此系数, 0=暗, 0.8=默认, 1=亮"] =
        "Ambient = image average color × this coefficient; 0=dark, 0.8=default, 1=bright";
    t["光源水平旋转 0-360°: 0°=左亮, 90°=上亮, 180°=右亮, 270°=下亮"] =
        "Horizontal light rotation 0-360°: 0°=left lit, 90°=top lit, 180°=right lit, 270°=bottom lit";
    t["光照模式 0-360°: 0°=正面全亮, 90°=上方亮(方向光), 180°=逆光边缘亮, 270°=全暗"] =
        "Lighting mode 0-360°: 0°=front fully lit, 90°=top lit (directional), 180°=backlit edges, 270°=dark";
    t["0=纯环境光, 1=默认(方向光+环境光), 2=强方向光对比"] =
        "0=ambient only, 1=default (directional + ambient), 2=strong directional contrast";
    t["自定义颜色"] = "Custom Color";
    t["关闭时使用粒子默认颜色. 随机模型时颜色始终忽略"] =
        "Off = particle default colors. Always ignored in Random model";
    t["法线贴图"] = "Normal Map";
    t["星尘"] = "Stardust";
    t["各向异性"] = "Anisotropy";
    t["掠射角边缘散射光效. 关闭=无散射"] = "Grazing-angle edge scattering. Off = no scattering";
    t["翅膀频率"] = "Wing Freq";
    t["发光强度"] = "Glow";
    t["鼠标吸引"] = "Mouse Attract";
    t["翅膀扇动频率(Hz). 蝴蝶/仙子默认3, 甲虫20, 蜜蜂30"] =
        "Wing beat frequency (Hz). Butterfly/Fairy default 3, Beetle 20, Bee 30";
    t["昆虫自发光强度. 虚幻种类默认1.0, 其他种类默认0(设置后生效)"] =
        "Insect emissive intensity. Fantasy-species default 1.0, others default 0 (takes effect once set)";
    t["正值吸引(昆虫绕鼠标飞行), 负值驱散. 绝对值=影响半径(图片半宽的倍数)"] =
        "Positive attracts (insects orbit the cursor), negative repels. Absolute value = influence radius (× image half-width)";
    t["程序化生成的法线贴图, 影响高光和各向异性的方向性效果"] =
        "Procedurally generated normal map, affects highlights and anisotropic directionality";
    t["随机同时种类"] = "Max Random Types";
    t["随机模型时, 画面上同时存在的烟花种类上限"] =
        "Max concurrent firework types when model is Random";
    t["衰减速度"] = "Decay Speed";
    t["越大消失越快; 0=永不衰减, 0.80=默认, 顶格≈1秒平复"] =
        "Higher = fades faster; 0=never fades, 0.80=default, max ≈1s settle";
    t["升腾速度: 烟柱上升快慢(0~10, 默认2); 扩散速度: 烟团放大快慢"] =
        "Rise speed: how fast the smoke column rises (0-10, default 2); Spread speed: how fast the puff grows";
    t["透视效果"] = "Perspective";
    t["0=俯视圆波; 1=全图透视, 波纹压扁为宽8×高1 (不限制区域/高度)"] =
        "0=top-down circles; 1=full-image perspective, ripples squashed 8×1 (no area/height limit)";
    t["波纹速度"] = "Wave Speed";
    t["波纹传播速度倍率; 1=标准速度, 越大扩散越快"] =
        "Ripple propagation speed; 1=standard, higher=faster spread";
    t["全图水波不发射粒子; 在图上移动/点击产生水波"] =
        "Fullscreen ripples emit no particles; move/click on image to make waves";
    t["在图上移动/点击鼠标产生水波"] = "Move/click on the image to create ripples";
    t["内部平流: 0=冻结, 0.5=缓滚, 1.5=翻涌 (非粒子闪现)"] =
        "Internal advection: 0=frozen, 0.5=slow roll, 1.5=churn (not particle pop-in)";
    // Missing translations
    t["  未发现插件"] = "  No plugins found";
    t["交互与缩放"] = "Interaction & Zoom";
    t["全图布料增强"] = "Full-cloth Boost";
    t["全部"] = "All";
    t["自动"] = "Auto";
    t["启动时自动注册"] = "Auto-register at startup";
    t["设置文件关联"] = "Set File Association";
    t["(FCC)是灵动浏览图片、视频，聆听音乐的快捷软件。\n"
      "本软件需关联相关文件格式才能发挥最大作用，"
      "关联后你可以直接在文件管理器中快速用本软件打开图片、音乐、视频文件。"] =
        "(FCC) is a nimble app for browsing images and videos and enjoying music. "
        "Associate the relevant file formats to get the most out of it — "
        "once associated, you can quickly open image, music and video files "
        "in File Explorer with this program.";
    t["当前未加载媒体插件，仅可关联图片文件"] =
        "Media plugin not loaded; only image files can be associated";
    t["一键关联"] = "Associate All";
    t["打开设置"] = "Open Settings";
    t["下次再说"] = "Later";

    t["图片"] = "Image";
    t["多语言界面（中/英/日/法/德/西/繁）"] = "Multi-language UI (CN/EN/JP/FR/DE/ES/TW)";
    t["始终置顶"] = "Always on top";
    t["已启用"] = "Enabled";
    t["已禁用"] = "Disabled";
    t["恢复默认##bezier"] = "Reset to Default##bezier";
    t["恢复默认##cloth"] = "Reset to Default##cloth";
    t["恢复默认##cloth_inter"] = "Reset to Default##cloth_inter";
    t["恢复默认##display"] = "Reset to Default##display";
    t["恢复默认##fullcloth"] = "Reset to Default##fullcloth";
    t["恢复默认##fullcloth_inter"] = "Reset to Default##fullcloth_inter";
    t["恢复默认##interaction"] = "Reset to Default##interaction";
    t["恢复默认##media"] = "Reset to Default##media";
    t["恢复默认##wind"] = "Reset to Default##wind";
    t["等待物理就绪再显示首图"] = "Wait for physics ready before showing first image";
    t["视频截帧保存目录"] = "Video frame capture save directory";
    t["视频面板自动隐藏"] = "Auto-hide video panel";
    t["重启后生效"] = "Takes effect after restart";
    t["音乐"] = "Music";
    t["音乐模式禁止速退"] = "Quick-exit disabled in music mode";
    t["音乐模式禁止滚轮切换"] = "Wheel switching disabled in music mode";
    t["音乐视频"] = "Music & Video";
    t["音乐面板自动隐藏"] = "Auto-hide music panel";
    t["默认速退模式"] = "Default quick-exit mode";
    t["默认滚轮模式"] = "Default wheel mode";
    // Keybind binding display names
    t["Ctrl+滚轮上"] = "Ctrl+Wheel Up";
    t["Ctrl+滚轮下"] = "Ctrl+Wheel Down";
    t["Shift+滚轮上"] = "Shift+Wheel Up";
    t["Shift+滚轮下"] = "Shift+Wheel Down";
    t["Alt+滚轮上"] = "Alt+Wheel Up";
    t["Alt+滚轮下"] = "Alt+Wheel Down";
    t["Alt+左键"] = "Alt+LMB";
    t["Shift+右键"] = "Shift+RMB";
    t["F1 (固定)"] = "F1 (Fixed)";
    t["F10 (固定)"] = "F10 (Fixed)";
    // Keybind action descriptions & help texts
    t["切换全屏（同双击左键，三态循环）"] = "Toggle fullscreen (same as double-click LMB, tri-state cycle)";
    t["切换粒子效果面板"] = "Toggle particle effects panel";
    t["切换性能面板"] = "Toggle performance panel";
    t["性能面板"] = "Performance";
    t["帧率"] = "FPS";
    t["帧耗时"] = "Frame time";
    t["柔体后端"] = "Softbody backend";
    t["性能面板: 开"] = "Perf panel: ON";
    t["性能面板: 关"] = "Perf panel: OFF";
    t["快捷键可在键鼠设置中修改 (默认 Ctrl+P)"] =
        "Shortcut editable in Key/Mouse settings (default Ctrl+P)";
    t["线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] = "RMB drag to draw Bezier curve when overlay visible (always bound, fixed)";
    t["线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] = "RMB long-press toggles overlay visibility when visible (always bound, fixed)";
    t["拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] = "Wheel resizes curve during curve drag (context-triggered, fixed)";
    t["有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"] = "Closes popup if open, otherwise exits program";


    // --- Missing translations added (auto-generated) ---
    t["  [编辑] %s | %s:%dx%d | %s:%zu"] = "  [Edit] %s | %s:%dx%d | %s:%zu";
    t["Ctrl+左键点击 — 选择程序窗口"] = "Ctrl+LMB click — Select program window";
    t["ESC — 取消退出"] = "ESC — Cancel/Exit";
    t["Enter — 复制到剪贴板"] = "Enter — Copy to clipboard";
    t["FPS模式"] = "FPS Mode";
    t["Gamma"] = "Gamma";
    t["H — 开关帮助窗口"] = "H — Toggle help window";
    t["HDR"] = "HDR";
    t["不保存"] = "Don't Save";
    t["亮度"] = "Brightness";
    t["亮度/对比度"] = "Brightness/Contrast";
    t["亮眼"] = "Eye Brighten";
    t["作为蒙版"] = "As Mask";
    t["使用前景色"] = "Use Foreground";
    t["保存为内嵌封面"] = "Save as Embedded Cover";
    t["保存完成"] = "Save Complete";
    t["保存确认##EdSaveDlg"] = "Save Confirmation##EdSaveDlg";
    t["安装"] = "Install";
    t["点击安装"] = "Click to install";
    t["安装选项"] = "Install Options";
    t["预生成缓存（加速首次启动）"] = "Pre-generate caches (faster first launch)";
    t["安装后预编译 HLSL/GL 着色器缓存与粒子贴图缓存"] = "Precompile HLSL/GL shader caches and particle texture caches after install";
    t["关联媒体文件类型"] = "Associate media file types";
    t["创建桌面快捷方式"] = "Create desktop shortcut";
    t["注册截屏热键 Ctrl+Alt+X"] = "Register screenshot hotkey Ctrl+Alt+X";
    t["图片格式"] = "Image Formats";
    t["视频格式"] = "Video Formats";
    t["音乐格式"] = "Music Formats";
    t["全不选"] = "Select None";
    t["许可协议"] = "License Agreement";
    t["用户协议"] = "User Agreement";  // #7773 后付费用户协议(替代许可协议)
    t["同意并继续"] = "Agree and Continue";
    t["退出"] = "Exit";
    t["正在安装..."] = "Installing...";
    t["提取文件"] = "Extracting files";
    t["生成缓存"] = "Generating caches";
    t["关联文件类型"] = "Associating file types";
    t["快捷方式与注册表"] = "Shortcuts & registry";
    t["安装完成！"] = "Installation complete!";
    t["已成功安装到你的计算机。"] = "has been installed successfully.";
    t["安装失败"] = "Installation failed";
    t["安装选项###SelfInstWizard"] = "Install Options###SelfInstWizard";  // #1637 安装向导窗口标题
    t["保持宽高比"] = "Keep Aspect Ratio";
    t["全选"] = "Select All";
    t["删除mask"] = "Delete Mask";
    t["删除全部线框"] = "Delete All Wireframes";
    t["删除图层"] = "Delete Layer";
    t["前景色"] = "Foreground Color";
    t["前景色选择器"] = "FG Color Picker";
    t["剪切"] = "Cut";
    t["剪切mask"] = "Cut Mask";
    t["半径"] = "Radius";
    t["原图位置"] = "Original Position";
    t["反相"] = "Invert Color";
    t["反相（Shift）"] = "Invert (Shift)";
    t["反选"] = "Invert";
    t["取色"] = "Pick Color";
    t["取色器"] = "Eyedropper";
    t["取色器(I)"] = "Eyedropper (I)";
    t["另存为"] = "Save As";
    t["另存为..."] = "Save As...";
    t["可见"] = "Visible";
    t["右键功能"] = "Right-click Function";
    t["合并"] = "Merge";
    t["向下合并"] = "Merge Down";
    t["启用屏幕截屏全局热键"] = "Enable Screenshot Global Hotkey";
    t["喷枪"] = "Airbrush";
    t["噪点"] = "Noise";
    t["噪点量"] = "Noise Amount";
    t["图层"] = "Layer";
    t["图层##EdRight"] = "Layers##EdRight";
    t["图层已锁定"] = "Layer Locked";
    t["圆形"] = "Round";
    t["垂直翻转"] = "Flip Vertical";
    t["填充"] = "Fill";
    t["复制图层"] = "Duplicate Layer";
    t["复原"] = "Reset";
    t["套索"] = "Lasso";
    t["字号"] = "Font Size";
    t["容差"] = "Tolerance";
    t["宽度"] = "Width";
    t["对比度"] = "Contrast";
    t["局部物理参数"] = "Local Physics Params";
    t["屏幕截屏"] = "Screenshot";
    t["屏幕截屏全局热键"] = "Screenshot Global Hotkey";
    t["工具"] = "Tools";
    t["左键=前景色 右键=背景色"] = "LMB=FG  RMB=BG";
    t["左键拖动=移动图层\n滚轮=缩放图层(以鼠标位置为中心)\n滑动条=旋转图层"] = "LMB drag=Move layer\nWheel=Zoom (centered on cursor)\nSlider=Rotate";
    t["左键移动/滚轮缩放"] = "LMB Move/Wheel Zoom";
    t["左键移动/滚轮缩放/滑动条旋转"] = "LMB Move/Wheel Zoom/Slider Rotate";
    t["已剪切选区"] = "Selection Cut";
    t["已取消 桌面背景"] = "Desktop Background Removed";
    t["已复制选区"] = "Selection Copied";
    t["已粘贴"] = "Pasted";
    t["已粘贴剪贴板图像"] = "Pasted Clipboard Image";
    t["已设为 桌面背景"] = "Set as Desktop Background";
    t["帧"] = "Frame";
    t["帧率上限180"] = "FPS Cap 180";
    t["平移"] = "Pan";
    t["平移(H)"] = "Pan (H)";
    t["开启: 擦除效果作用于所有图层(含原图)\n关闭: 仅擦除画笔图层, 不影响原图"] = "ON: Erase affects all layers (incl. original)\nOFF: Erase brush layer only, no change to original";
    t["开启或按住Shift键时, 画出的线框带反相属性(橙色显示)\n反相线框从mask区域中挖孔\n图层内正相和反相线框可嵌套"] = "When Shift held, drawn wireframe has inverse property (orange)\nInverse wireframes cut holes from mask\nSame-type wireframes can nest within a layer";
    t["当前快捷键: Ctrl+Alt+X (默认)。按下热键启动屏幕截屏工具。"] = "Current: Ctrl+Alt+X (default). Press hotkey to start screenshot.";
    t["按下热键启动屏幕截屏工具。可自由组合修饰键和按键。"] = "Press the hotkey to start screenshot. Modifier keys and key can be freely combined.";
    t["当前截屏热键"] = "Current Screenshot Hotkey";
    t["恢复"] = "Restore";
    t["换画笔"] = "Change Brush";
    t["搜索字体..."] = "Search fonts...";
    t["擦除原图像素"] = "Erase Original Pixels";
    t["放置的文字作为蒙版图层\n功能同线框蒙版, 可反选\n同类蒙版自动合并"] = "Placed text becomes mask layer\nSame as wireframe mask, supports invert\nSame-type masks auto-merge";
    t["文字蒙版合并"] = "Text Mask Merge";
    t["文字蒙版合并(反选)"] = "Text Mask Merge (Invert)";
    t["斜条"] = "Diagonal";
    t["旋转图层"] = "Rotate Layer";
    t["无属性"] = "No Properties";
    t["无限制"] = "Unlimited";
    t["明度"] = "Lightness";
    t["是否保存对图片的修改？"] = "Save changes to image?";
    t["暗角"] = "Vignette";
    t["曝光"] = "Exposure";
    t["更改截屏热键键位"] = "Change Screenshot Hotkey";
    t["未锁定"] = "Unlocked";
    t["橡皮"] = "Eraser";
    t["橡皮擦"] = "Eraser";
    t["橡皮擦(E)"] = "Eraser (E)";
    t["橡皮擦mask"] = "Eraser Mask";
    t["橡皮擦合并"] = "Eraser Merge";
    t["水平翻转"] = "Flip Horizontal";
    t["油漆桶"] = "Fill";
    t["浏览"] = "Browse";
    t["添加图层"] = "Add Layer";
    t["渐变"] = "Gradient";
    t["渐变(G)"] = "Gradient (G)";
    t["滤镜"] = "Filters";
    t["点击设为编辑图层"] = "Click to set as edit layer";
    t["松开取消 / 拖动重排序"] = "Release to cancel / drag to reorder";
    t["画布"] = "Canvas";
    t["画布设置"] = "Canvas Settings";
    t["画布已应用: "] = "Canvas applied: ";
    t["画笔(B)"] = "Brush (B)";
    t["白场"] = "White Point";
    t["硬度"] = "Hardness";
    t["磨皮"] = "Smooth Skin";
    t["移动"] = "Move";
    t["笔刷形状"] = "Brush Shape";
    t["笔迹"] = "Stroke";
    t["类型"] = "Type";
    t["粉笔"] = "Chalk";
    t["粘贴"] = "Paste";
    t["粘贴(剪贴板)"] = "Paste (Clipboard)";
    t["红润"] = "Redden";
    t["线框(Q)"] = "Wireframe (Q)";
    t["线框内右键 — 菜单"] = "Wireframe RMB — Menu";
    t["缩放原图"] = "Scale Original";
    t["缩放图层"] = "Scale Layer";
    t["缩放步进"] = "Scale Step";
    t["美白"] = "Whiten";
    t["美颜"] = "Beauty";
    t["羽化"] = "Feather";
    t["背景"] = "Background";
    t["背景色"] = "Background Color";
    t["文字色"] = "Text Color";
    t["强调色"] = "Accent Color";
    t["背景色选择器"] = "BG Color Picker";
    t["自动合并"] = "Auto Merge";
    t["色彩平衡"] = "Color Balance";
    t["色温"] = "Temperature";
    t["色相"] = "Hue";
    t["色相/饱和度"] = "Hue/Saturation";
    t["色调"] = "Tint";
    t["色阶"] = "Levels";
    t["调光调色"] = "Light & Color";
    t["起始色=前景色, 终止色=背景色"] = "Start=FG, End=BG";
    t["连续"] = "Continuous";
    t["连续填充"] = "Contiguous Fill";
    t["退出编辑器"] = "Exit Editor";
    t["选区"] = "Selection";
    t["选择"] = "Select";
    t["选择按键:"] = "Select Key:";
    t["透明度"] = "Opacity";
    t["锁定"] = "Locked";
    t["锐化"] = "Sharpen";
    t["锐化量"] = "Sharpen Amount";
    t["隐藏"] = "Hidden";
    t["预设画笔"] = "Preset Brushes";
    t["饱和度"] = "Saturation";
    t["高光"] = "Highlight";
    t["高度"] = "Height";
    t["高斯模糊"] = "Gaussian Blur";
    t["魔术棒"] = "Magic Wand";
    t["魔术棒(W)"] = "Magic Wand (W)";
    t["黑场"] = "Black Point";

    // --- Phase 2: showToast keys ---
    t["保存失败: "] = "Save failed: ";
    t["保存失败（文件可能被占用）"] = "Save failed (file may be in use)";
    t["封面已保存到文件"] = "Cover saved to file";
    t["已删除: "] = "Deleted: ";
    t["已复制: "] = "Copied: ";
    t["无 .lrc 歌词文件，请先下载歌词"] = "No .lrc file, download lyrics first";
    t["歌词已保存到文件"] = "Lyrics saved to file";
    t["正在保存内嵌封面..."] = "Saving embedded cover...";
    t["正在保存歌词..."] = "Saving lyrics...";

    // --- Phase 2b: additional UI keys ---
    t["声浪"] = "Airwave";
    t["声场"] = "Sound Field";
    t["径向"] = "Radial";
    t["线性"] = "Linear";
    t["角度"] = "Angle";

    // --- CLI output (非log命令行输出) ---
    t["CLI_HELP"] =
        "fcc %s (%s) — lightweight image viewer\n\n"
        "Usage:\n"
        "  fcc <image path|directory> [options]\n"
        "  fcc convert <in> <out> [--quality N]   Convert format (extension picks format, animations supported)\n"
        "  fcc resize <in> <out> <WxH|N%%|Wx|xH>   Resize (WxH=exact N%%=percent Wx/xH=one side)\n"
        "  fcc rotate <in> <out> <deg> [--bg #RRGGBB]  Rotate (multiples of 90 lossless / arbitrary angle)\n"
        "  fcc python <command>     Python scripts / pip management\n\n"
        "Options:\n"
        "  --convert <output path>  Format conversion (no UI), extension picks format\n"
        "  --quality <N>            JPEG/WebP quality 1-100 (default 95)\n"
        "  --gen-shader-cache [dir] Precompile native HLSL cache (for install/build)\n"
        "  --gen-gl-shader-cache [dir] Precompile GL particle shader cache (for install/build)\n"
        "  --shader_cache           Build shader cache into .cache\\shader_cache next to exe\n"
        "  --installer <target>     Generate self-contained installer (files appended to exe, uncompressed)\n"
        "  --associate_file_types[=ext1,ext2,...]  Associate media file types and exit (no arg = all)\n"
        "  --unassociate_file_types Remove all media file associations and exit\n"
        "  --desktop-wallpaper-off  Disable desktop wallpaper mode and restore system wallpaper, then exit (for uninstaller)\n"
        "  --shot <output.png>      Screenshot mode\n"
        "  --screenshot             Screen capture mode (global hotkey)\n"
        "  --auto-test              Automated test (insect particle rendering)\n"
        "  --test-all               Full test suite\n"
        "  --log-positions          Log positions\n"
        "  --no-exit                Do not exit automatically\n"
        "  --cpu                    Force CPU soft body (no FPS cap; evidence shown top-left)\n"
        "  --always-clothes         Still images only + forced full-image cloth; never show flat image until cloth is ready\n"
        "  -h, --help               Show help\n\n"
        "Supported formats: PNG JPEG WebP BMP TIFF GIF TGA PCX AVIF WebM FCC CUR ANI XCUR ICO\n"
        "Conversion targets: PNG JPEG BMP TGA WebP AVIF WebM GIF FCC CUR ANI XCUR ICO\n";
    // --- CLI convert/resize/rotate subcommands (#1582) ---
    t["错误: 源文件不存在: %s\n"] = "Error: source file not found: %s\n";
    t["错误: 不支持编码此格式（仅 %s）: %s\n"] = "Error: unsupported output format (only %s): %s\n";
    t["转换: %s → %s\n"] = "Converting: %s → %s\n";
    t["错误: 帧变换失败\n"] = "Error: frame transform failed\n";
    t["  解码完成: %d帧 %dx%d\n"] = "  Decoded: %d frames %dx%d\n";
    t["  解码完成: %dx%d → %dx%d\n"] = "  Decoded: %dx%d → %dx%d\n";
    t["  解码完成: %dx%d\n"] = "  Decoded: %dx%d\n";
    t["  编码完成: %s (%lld bytes, %d帧GIF动画)\n"] = "  Encoded: %s (%lld bytes, %d-frame GIF animation)\n";
    t["错误: 解码失败: %s\n"] = "Error: decode failed: %s\n";
    t["错误: 无法创建文件\n"] = "Error: cannot create file\n";
    // #1637 自安装 --installer
    t["错误: 无法读取自身 exe\n"] = "Error: cannot read own exe\n";
    t["错误: 自身尾部基础 exe 大小非法\n"] = "Error: invalid base exe size in tail\n";
    t["错误: 无法确定 exe 路径\n"] = "Error: cannot determine exe path\n";
    t["错误: exe 目录下未找到任何可打包文件 (plugins/lua/shaders/fcc_cli.exe)\n"] =
        "Error: no packable files found next to exe (plugins/lua/shaders/fcc_cli.exe)\n";
    t["错误: 无法读取文件: %s\n"] = "Error: cannot read file: %s\n";
    t["错误: 无法获取大小: %s\n"] = "Error: cannot get size: %s\n";
    t["错误: 读取不完整: %s\n"] = "Error: incomplete read: %s\n";
    t["错误: 无法创建目标文件: %s\n"] = "Error: cannot create target file: %s\n";
    t["错误: 写入目标文件失败: %s\n"] = "Error: failed writing target file: %s\n";
    t["错误: --installer 需要指定目标路径\n"] = "Error: --installer requires a target path\n";
    t["安装程序已生成: %s\n基础 exe %llu 字节 + 附件 %llu 字节 (%zu 个文件)\n"] =
        "Installer generated: %s\nBase exe %llu bytes + payload %llu bytes (%zu files)\n";
    t["错误: 无法创建安装目录: %s"] = "Error: cannot create install dir: %s";
    t["错误: 无法写入 fcc.exe (目标可能被占用)"] = "Error: cannot write fcc.exe (target may be locked)";
    t["错误: 提取失败: %s"] = "Error: extract failed: %s";
    t["用法: fcc convert <输入> <输出> [--quality N]\n"] = "Usage: fcc convert <input> <output> [--quality N]\n";
    t["用法: fcc resize <输入> <输出> <WxH|N%%|Wx|xH>\n"] = "Usage: fcc resize <input> <output> <WxH|N%%|Wx|xH>\n";
    t["用法: fcc rotate <输入> <输出> <角度> [--bg #RRGGBB]\n"] = "Usage: fcc rotate <input> <output> <degrees> [--bg #RRGGBB]\n";
    t["错误: 参数不足\n"] = "Error: missing arguments\n";
    t["错误: --quality 取值范围 1-100\n"] = "Error: --quality must be 1-100\n";
    t["错误: 缺少尺寸参数\n"] = "Error: missing size argument\n";
    t["错误: 无效尺寸规格: %s\n"] = "Error: invalid size spec: %s\n";
    t["缩放: %s\n"] = "Resize: %s\n";
    t["错误: 无效角度: %s\n"] = "Error: invalid angle: %s\n";
    t["错误: 无效颜色(需 #RRGGBB): %s\n"] = "Error: invalid color (need #RRGGBB): %s\n";
    t["错误: 旋转角度不能为0\n"] = "Error: rotation angle cannot be 0\n";
    t["旋转: %.2f° (背景 #%02X%02X%02X)\n"] = "Rotate: %.2f° (background #%02X%02X%02X)\n";
    t["声浪/声场设置"] = "Airwave / Sound Field Settings";
    t["错误: 无法加载 d3dcompiler（需 d3dcompiler_47.dll）\n"] =
        "Error: cannot load d3dcompiler (d3dcompiler_47.dll required)\n";
    t["生成 shader cache → %s\n"] = "Building shader cache → %s\n";
    t["完成: render %d, softbody %d, ripples %d  (合计 %d/%d, %.0f ms)\n"] =
        "Done: render %d, softbody %d, ripples %d  (total %d/%d, %.0f ms)\n";
    t["生成 GL shader cache (粒子系统) → %s\\gl\\\n"] =
        "Building GL shader cache (particles) → %s\\gl\\\n";
    t["GL shader cache 完成: hits=%d misses=%d (%.0f ms)\n"] =
        "GL shader cache done: hits=%d misses=%d (%.0f ms)\n";
    t["GL shader cache 完成: hits=%d misses=%d\n"] =
        "GL shader cache done: hits=%d misses=%d\n";
    t["Atlas cache 已保存 → %s\n"] = "Atlas cache saved → %s\n";
    t["Worley cache 已保存 → %s\n"] = "Worley cache saved → %s\n";
    t["Perlin cache 已保存 → %s\n"] = "Perlin cache saved → %s\n";
    t["Mesh cache 已保存 → %s\n"] = "Mesh cache saved → %s\n";
    t["GL shader cache WARNING: 粒子系统初始化失败\n"] =
        "GL shader cache WARNING: particle system init failed\n";
    t["GL shader cache WARNING: imgl3wInit 失败\n"] =
        "GL shader cache WARNING: imgl3wInit failed\n";
    t["GL shader cache WARNING: 无法创建 GL 4.3 上下文\n"] =
        "GL shader cache WARNING: cannot create GL 4.3 context\n";
    t["错误: 未指定输出目录, 也无法确定默认 shader_cache 目录\n"] =
        "Error: no output directory specified, and default shader_cache dir unavailable\n";
    t["错误: glfwInit 失败\n"] = "Error: glfwInit failed\n";
    t["错误: 无法创建 GL 4.3 上下文\n"] = "Error: cannot create GL 4.3 context\n";
    t["错误: imgl3wInit 失败\n"] = "Error: imgl3wInit failed\n";
    t["注册文件类型关联...\n"] = "Registering file type associations...\n";
    t["文件类型关联完成\n"] = "File type associations registered\n";
    t["取消文件类型关联...\n"] = "Removing file type associations...\n";
    t["(FCC)是灵动浏览图片、视频，聆听音乐的快捷软件。\n本软件需关联相关文件格式才能发挥最大作用，关联后你可以直接在文件管理器中快速用本软件打开图片、音乐、视频文件。"] = "(FCC) es un ágil programa para explorar imágenes y vídeos y escuchar música.\nAsociar los tipos de archivo permite aprovecharlo al máximo: tras asociarlos podrás abrir imágenes, música y vídeos con este programa desde el Explorador.";
    t["AV1扩展安装完成, 重启软件后硬解生效"] = "Extensión AV1 instalada. Reinicia el programa para activar la decodificación por hardware";
    t["Esc: 同时绑定「关闭弹出窗口」和「退出程序」。有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"] = "Esc: está ligado tanto a «cerrar ventana emergente» como a «salir del programa». Cierra la ventana emergente si hay una abierta; si no, sale del programa";
    t["不再提示"] = "No mostrar de nuevo";
    t["主题颜色"] = "Color del tema";
    t["保存fcp时动画帧序列(anim.webp)压缩质量\n100=最高质量最大体积"] = "Calidad de compresión de la secuencia de fotogramas animados (anim.avif) al guardar fcp\n100 = mejor calidad, mayor tamaño";
    t["保存fcp时普通图层(avif/webp)压缩质量\n100=最高质量最大体积"] = "Calidad de compresión de las capas normales (avif/webp) al guardar fcp\n100 = mejor calidad, mayor tamaño";
    t["保存失败, 已保留编辑模式"] = "Error al guardar, se mantiene el modo de edición";
    t["元数据"] = "Metadatos";
    t["元数据已导入"] = "Metadatos importados";
    t["全局压缩质量"] = "Calidad de compresión global";
    t["全局插值"] = "Interpolación global";
    t["动画帧"] = "Fotograma animado";
    t["非动画帧"] = "Fotograma no animado";
    t["动画模式"] = "Modo animación";
    t["动画设置"] = "Ajustes de animación";
    t["右键名称导出到文件"] = "Clic derecho en un nombre para exportar a archivo";
    t["右键绘制曲线: 线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] = "Dibujar curvas con clic derecho: con el wireframe visible, arrastra con el botón derecho para dibujar una curva Bézier (siempre ligado al botón derecho, no modificable)";
    t["右键长按: 线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] = "Pulsación larga del clic derecho: con el wireframe visible, mantén pulsado el botón derecho para mostrar/ocultar (siempre ligado al botón derecho, no modificable)";
    t["名称"] = "Nombre";
    t["均衡器"] = "Ecualizador";
    t["安装AV1扩展"] = "Instalar extensión AV1";
    t["安装命令已执行, 窗口即将自动关闭…"] = "Comando de instalación ejecutado, la ventana se cerrará automáticamente…";
    t["导入文件"] = "Importar archivo";
    t["已选%zu个动画帧"] = "%zu fotogramas animados seleccionados";
    t["帧元数据导入失败: 图层已删除"] = "Fallo al importar metadatos del fotograma: capa eliminada";
    t["帧元数据已导入"] = "Metadatos del fotograma importados";
    t["帧压缩质量"] = "Calidad de compresión del fotograma";
    t["帧时长(秒)"] = "Duración del fotograma (s)";
    t["帮我安装"] = "Instalar por mí";
    t["所有帧的默认插值方式(帧自身可单独覆盖)"] = "Interpolación predeterminada para todos los fotogramas (cada uno puede anularla)";
    t["打开为图层..."] = "Abrir como capa...";
    t["插值(下一帧)"] = "Interpolación (siguiente fotograma)";
    t["文件"] = "Archivo";
    t["文本"] = "Texto";
    t["无"] = "Ninguno";
    t["淡入"] = "Fundido de entrada";
    t["无文件条目"] = "Sin entradas de archivo";
    t["无文本条目"] = "Sin entradas de texto";
    t["暂不安装"] = "Ahora no";
    t["曲线拖拽时滚轮: 拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] = "Rueda al arrastrar una curva: escala el tamaño de la curva durante el arrastre (contextual, no modificable)";
    t["未知曲目"] = "Pista desconocida";
    t["未选中动画帧图层"] = "No hay capa de fotograma animado seleccionada";
    t["本软件使用以下开源库：ImGui、GLFW、FreeType、nlohmann/json、mpv（LGPLv2.1+）。感谢开源社区的贡献。"] = "Este software utiliza las siguientes librerías de código abierto: ImGui, GLFW, FreeType, nlohmann/json, mpv (LGPLv2.1+). Gracias a la comunidad open source.";
    t["本软件按\"原样\"提供，不附带任何明示或暗示的担保。作者不对因使用本软件而产生的任何直接或间接损失承担责任。"] = "Este software se proporciona \"tal cual\", sin garantía expresa o implícita. El autor no se hace responsable de pérdidas directas o indirectas derivadas de su uso.";
    t["检测到显卡具备AV1硬件加速能力, 但系统未安装\"AV1 Video Extension\"组件, AVIF图片/fcp动画的硬件加速解码尚未激活(当前为软件解码, 动画加载较慢)。\n安装此微软官方免费组件后即可自动启用硬解, 大幅提速。"] = "Tu GPU admite aceleración AV1 por hardware, pero el componente \"AV1 Video Extension\" no está instalado. La decodificación por hardware de imágenes AVIF/animaciones fcp está inactiva (decodificación por software — las animaciones cargan más lento).\nInstala este componente oficial gratuito de Microsoft para activarla automáticamente y acelerar mucho la carga.";
    t["正在保存..."] = "Guardando...";
    t["正在通过 winget 安装 AV1 Video Extension…(约10-60秒)"] = "Instalando AV1 Video Extension con winget… (10–60 s aprox.)";
    t["添加文本"] = "Añadir texto";
    t["退出预览 (V)"] = "Salir de vista previa (V)";
    t["预览 (V)"] = "Vista previa (V)";
    t["预览模式: 看图模式显示fcp图片/动画\n动画帧不叠加, 从选中动画帧起播\n按V键或点击图片退出"] = "Modo vista previa: muestra imágenes/animaciones fcp en el visor\nLos fotogramas no se apilan; la reproducción empieza en el fotograma seleccionado\nPulsa V o haz clic en la imagen para salir";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频播放等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] = "Fan See See es un visor de imágenes de alto rendimiento con física de tela, simulación de tela en toda la imagen, efectos de brisa, reproducción de vídeo y otras funciones avanzadas. Basado en ImGui y DirectX 11 para una experiencia fluida.";
    t["不支持的扩展名: "] = "Unsupported extension: ";
    t["文件类型关联已取消\n"] = "File type associations removed\n";
    t["关闭桌面背景模式...\n"] = "Disabling desktop wallpaper mode...\n";
    t["桌面背景模式已关闭\n"] = "Desktop wallpaper mode disabled\n";
    t["粒子系统初始化: %s\n"] = "Particle system init: %s\n";
    t["详见 C:\\Tools\\fcc\\particle_shader_error.txt\n"] =
        "See C:\\Tools\\fcc\\particle_shader_error.txt for details\n";
    t["烟花 90 帧 update/render: OK\n"] = "Fireworks 90 frames update/render: OK\n";
    t["错误: %s\n"] = "Error: %s\n";
    t["错误: --edit-fcp-test 需要指定 .fcc 动画文件\n"] =
        "Error: --edit-fcp-test requires a .fcc animation file\n";
    t["错误: --convert 需要指定源图片路径\n"] =
        "Error: --convert requires a source image path\n";
    t["错误: --always-clothes 不支持音乐文件: %s\n"] =
        "Error: --always-clothes does not support music files: %s\n";
    t["错误: --always-clothes 不支持视频文件: %s\n"] =
        "Error: --always-clothes does not support video files: %s\n";
    t["错误: --always-clothes 不支持动图 GIF: %s\n"] =
        "Error: --always-clothes does not support animated GIF: %s\n";
    t["MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n"
      "请在设置中启用MPV插件后重启程序。\n"] =
        "MPV plugin unavailable (fcc_mpv_plugin.dll), cannot play media: %s\n"
        "Enable the MPV plugin in settings and restart.\n";
    t["MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n"] =
        "MPV plugin unavailable (fcc_mpv_plugin.dll), cannot play media: %s\n";
    t["错误: --always-clothes 未找到可做全图布料的静止图 "
      "(已排除视频/音乐/GIF): %s\n"] =
        "Error: --always-clothes found no still image eligible for full-image "
        "cloth (video/music/GIF excluded): %s\n";
    t["错误: --always-clothes 当前项无法做全图布料\n"] =
        "Error: --always-clothes: current item not eligible for full-image cloth\n";
    t["错误: 源文件不存在: %s\n"] = "Error: source file does not exist: %s\n";
    t["错误: 不支持编码此格式（仅 PNG/JPEG/BMP/TGA/WebP/AVIF/FCP/CUR/ANI/XCUR）: %s\n"] =
        "Error: unsupported output format (only PNG/JPEG/BMP/TGA/WebP/AVIF/FCP/CUR/ANI/XCUR): %s\n";
    t["转换: %s → %s\n"] = "Converting: %s → %s\n";
    t["错误: 解码失败: %s\n"] = "Error: decode failed: %s\n";
    t["  解码完成: %d帧 %dx%d\n"] = "  Decoded: %d frames %dx%d\n";
    t["错误: ANI 编码失败\n"] = "Error: ANI encode failed\n";
    t["错误: 无法创建文件\n"] = "Error: cannot create file\n";
    t["  编码完成: %s (%lld bytes, %d帧)\n"] = "  Encoded: %s (%lld bytes, %d frames)\n";
    t["警告: 动画帧提取失败，回退到单帧\n"] =
        "Warning: animation frame extraction failed, falling back to single frame\n";
    t["错误: Animated WebP 编码失败: %s\n"] = "Error: Animated WebP encode failed: %s\n";
    t["  编码完成: %s (%lld bytes, %d帧动画)\n"] =
        "  Encoded: %s (%lld bytes, %d-frame animation)\n";
    t["  编码完成: %s (%lld bytes, %d帧AVIF序列)\n"] =
        "  Encoded: %s (%lld bytes, %d-frame AVIF sequence)\n";
    t["错误: AVIF 序列编码失败\n"] = "Error: AVIF sequence encode failed\n";
    t["错误: FCP动画无有效帧层: %s\n"] =
        "Error: FCP animation has no valid frame layers: %s\n";
    t["  FCP解码完成: %d帧 %dx%d (fps=%.2f)\n"] =
        "  FCP decoded: %d frames %dx%d (fps=%.2f)\n";
    t["  音轨: %zu条音频 → %zu Opus包 (%.2fs, %s)\n"] =
        "  Audio: %zu clips → %zu Opus packets (%.2fs, %s)\n";
    t["动画循环"] = "animation looped";
    t["音轨截断"] = "audio truncated";
    t["  循环: 动画%.2fs 周期复用展开 → %.2fs (对齐音轨)\n"] =
        "  Loop: %.2fs animation tiled → %.2fs (aligned to audio)\n";
    t["错误: WebM 编码失败: %s\n"] = "Error: WebM encode failed: %s\n";
    t["警告: FCP解析失败或非动画, 回退通用路径\n"] =
        "Warning: FCP parse failed or not animated, falling back to generic path\n";
    t["  编码完成: %s (%lld bytes, %d帧%s, %s)\n"] =
        "  Encoded: %s (%lld bytes, %d frames%s, %s)\n";
    t["+Opus音轨"] = "+Opus audio";
    t["  编码完成: %s (%lld bytes, %d帧, %s)\n"] = "  Encoded: %s (%lld bytes, %d frames, %s)\n";
    t["错误: 解码失败: %s (pixels=%p w=%d h=%d)\n"] =
        "Error: decode failed: %s (pixels=%p w=%d h=%d)\n";
    t["  解码完成: %dx%d\n"] = "  Decoded: %dx%d\n";
    t["错误: %s: %s\n"] = "Error: %s: %s\n";
    t["  编码完成: %s (%lld bytes)\n"] = "  Encoded: %s (%lld bytes)\n";

    // --- CLI self-test output (自测输出) ---
    t["0.12s后R=%d应≈帧1(%d)"] = "R=%d after 0.12s should ≈ frame1(%d)";
    t["AV1硬件编码管线 (MF MFT + 自研AVIF muxer)"] = "AV1 hardware encode pipeline (MF MFT + custom AVIF muxer)";
    t["AV1硬件解码管线 (MF AV1 MFT)"] = "AV1 hardware decode pipeline (MF AV1 MFT)";
    t["AV双轨mux + audio track"] = "AV dual-track mux + audio track";
    t["AV双轨视频解码"] = "AV dual-track video decode";
    t["Opus包数应30"] = "Opus packet count should be 30";
    t["Opus包数应50"] = "Opus packet count should be 50";
    t["[avif-selftest] hw-decode: %zu帧, avgDiff(硬解vs原图)=%.2f, soft=%s\n"] = "[avif-selftest] hw-decode: %zu frames, avgDiff(hw vs original)=%.2f, soft=%s\n";
    t["[avif-selftest] hw-decode不可用, 跳过硬解用例(检测=%s)\n"] = "[avif-selftest] hw-decode unavailable, skipping hw test (detected=%s)\n";
    t["[avif-selftest] hw-enc init不可用(%s), 软编回退路径生效\n"] = "[avif-selftest] hw-enc init unavailable (%s), software encode fallback active\n";
    t["[avif-selftest] hw-enc: %zu字节 → 软解%d帧 avgDiff=%.2f\n"] = "[avif-selftest] hw-enc: %zu bytes → soft-decoded %d frames avgDiff=%.2f\n";
    t["[avif-selftest] hw-enc: 软解%zu帧(期望%d)\n"] = "[avif-selftest] hw-enc: soft-decoded %zu frames (expected %d)\n";
    t["[avif-selftest] hw-encode不可用, 跳过硬编用例\n"] = "[avif-selftest] hw-encode unavailable, skipping hw encode test\n";
    t["[avif-selftest] hw-enc容器: %zu字节, 软解失败: %s\n"] = "[avif-selftest] hw-enc container: %zu bytes, soft decode failed: %s\n";
    t["[avif-selftest] hw: %zu帧(期望%d)\n"] = "[avif-selftest] hw: %zu frames (expected %d)\n";
    t["[webm-selftest] 编码: %zu字节 (%s)\n"] = "[webm-selftest] encoded: %zu bytes (%s)\n";
    t["[webm-selftest] 音轨编码不可用: %s (跳过)\n"] = "[webm-selftest] audio track encoding unavailable: %s (skipped)\n";
    t["[webm-selftest] 首帧: avgDiff=%.2f maxDiff=%d\n"] = "[webm-selftest] first frame: avgDiff=%.2f maxDiff=%d\n";
    t["decodeAnimatedFrames(.fcc) 全帧导入"] = "decodeAnimatedFrames(.fcc) all frames imported";
    t["decodeAnimatedFrames(.fcc)帧数≠3"] = "decodeAnimatedFrames(.fcc) frame count ≠ 3";
    t["editor WebM循环('*'音频→帧序列循环5帧)"] = "editor WebM loop ('*' audio → frame sequence loops to 5 frames)";
    t["editor WebM端到端(帧级音频→A_OPUS音轨)"] = "editor WebM end-to-end (frame audio → A_OPUS track)";
    t["hasAudioMetadata()==false (音频条目丢失)"] = "hasAudioMetadata()==false (audio entry lost)";
    t["hasAudioTrack false (帧级音频未进webm)"] = "hasAudioTrack false (frame audio not in webm)";
    t["hw encode pipeline (环境无AV1 MFT能力, 已回退软编)"] = "hw encode pipeline (no AV1 MFT capability, fell back to software)";
    t["libavif无法解码自研muxer容器"] = "libavif cannot decode custom muxer container";
    t["metadata.json(.fcc.json)内容不符"] = "metadata.json(.fcc.json) content mismatch";
    t["multires anim frames (画布化序列保存+往返)"] = "multires anim frames (canvas-serialized save + roundtrip)";
    t["muxer循环复用展开(3帧0.6s→1.0s=5帧, 只编码3帧)"] = "muxer loop tiling (3 frames 0.6s→1.0s=5 frames, only 3 encoded)";
    t["saveFcpFile false (帧尺寸≠画布被拒)"] = "saveFcpFile false (frame size ≠ canvas rejected)";
    t["saveFcpFile(带元数据) false"] = "saveFcpFile(with metadata) false";
    t["saveFcpFile(带帧级元数据) false"] = "saveFcpFile(with frame metadata) false";
    t["saveFcpFile(无anim) false"] = "saveFcpFile(no anim) false";
    t["保存文件读取失败"] = "saved file read failed";
    t["元数据条目name/type/data不一致"] = "metadata entry name/type/data mismatch";
    t["动画帧层属性/单独编码错误"] = "anim frame layer attributes / standalone encode error";
    t["动画序列编码失败"] = "animation sequence encode failed";
    t["包数不符(应50)"] = "packet count mismatch (should be 50)";
    t["合成R=%d 期望≈%d"] = "composite R=%d expected ≈%d";
    t["子集0.15s后R=%d应≈帧2(%d)"] = "subset R=%d after 0.15s should ≈ frame2(%d)";
    t["子集帧数%d≠2"] = "subset frame count %d ≠ 2";
    t["子集循环未回帧0"] = "subset loop did not return to frame 0";
    t["尺寸/帧数不符"] = "size/frame count mismatch";
    t["尺寸不符"] = "size mismatch";
    t["帧内容不符"] = "frame content mismatch";
    t["帧层数/属性/src序列引用不符"] = "frame layer count/attributes/src sequence refs mismatch";
    t["帧数%d≠%d"] = "frame count %d ≠ %d";
    t["帧数不符"] = "frame count mismatch";
    t["帧数应5(复用展开)"] = "frame count should be 5 (loop tiling)";
    t["帧数应5(循环扩展)"] = "frame count should be 5 (loop extension)";
    t["帧时长不符"] = "frame duration mismatch";
    t["帧级元数据分发/往返不一致"] = "frame metadata distribution/roundtrip inconsistent";
    t["应判定为动画"] = "should be detected as animated";
    t["往返帧数不符"] = "roundtrip frame count mismatch";
    t["总长应=动画0.6s(截断)"] = "total length should = animation 0.6s (truncated)";
    t["总长应=音轨1.0s"] = "total length should = audio 1.0s";
    t["总长应=音轨1.0s(循环)"] = "total length should = audio 1.0s (loop)";
    t["插值R=%d 期望≈%.1f"] = "interpolated R=%d expected ≈%.1f";
    t["无元数据fcp应加载成功且items为空"] = "fcp without metadata should load with empty items";
    t["混音器循环+帧级重触发"] = "mixer loop + frame-level retrigger";
    t["混音器循环模式('*'音轨1.0s为准)"] = "mixer loop mode ('*' audio 1.0s as reference)";
    t["混音器截断模式(音频1.0s→0.6s截断)"] = "mixer truncate mode (audio 1.0s→0.6s truncated)";
    t["画布尺寸错误"] = "canvas size wrong";
    t["硬编往返平均漂移>=12"] = "hw encode roundtrip average drift >= 12";
    t["硬解像素漂移过大"] = "hw decode pixel drift too large";
    t["硬解帧数不符"] = "hw decode frame count mismatch";
    t["自研muxer输出非AVIF(ftyp校验失败)"] = "custom muxer output is not AVIF (ftyp check failed)";
    t["视频轨尺寸/帧数不符"] = "video track size/frame count mismatch";
    t["视频轨解码异常"] = "video track decode error";
    t["解码帧数不符"] = "decoded frame count mismatch";
    t["读取失败"] = "read failed";
    t["起播帧R=%d≠帧2(%d)"] = "start frame R=%d ≠ frame2(%d)";
    t["造测试fcp失败"] = "failed to create test fcp";
    t["静态合成R=%d应≈首帧(%d)"] = "static composite R=%d should ≈ first frame(%d)";
    t["非动画fcp误判为动画"] = "non-animated fcp wrongly detected as animated";
    t["首帧像素(%d,%d,%d)≠帧0"] = "first frame pixel (%d,%d,%d) ≠ frame0";
  }

  // ---- 日本語 (ja_JP) ----
  {
    LanguageData &ld = m_languages["ja_JP"];
    ld.code = "ja_JP";
    ld.name = "日本語";
    auto &t = ld.translations;
    t["已保存"] = "保存しました";
    t["输入文字"] = "テキストを入力";
    t["预设"] = "プリセット";
    t["字体"] = "フォント";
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
    t["保存到文件元数据"] = "ファイルメタデータに保存";
    t["已保存到文件元数据"] = "ファイルメタデータに保存しました";
    t["保存失败"] = "保存に失敗しました";
    t["已添加圆形"] = "円を追加しました";
    t["已添加曲线"] = "曲線を追加しました";
    t["已添加矩形线框"] = "矩形ワイヤーフレームを追加しました";
    t["左键画线框"] = "左ドラッグでワイヤーフレーム描画";
    t["矩形线框"] = "矩形ワイヤーフレーム";
    t["矩形线框 ( Ctrl )"] = "矩形ワイヤーフレーム ( Ctrl )";
    t["曲线精度"] = "曲線精度";
    t["开启后绘制矩形线框(4角直线边框)\n也可按住Ctrl键临时强制矩形线框"] = "矩形ワイヤーフレームを描画します(4角直線枠)\nCtrlキーで一時的に矩形モードを強制";
    // 物理参数面板
    t["物理参数"] = "物理パラメータ";
    t["全图物理参数"] = "全体物理パラメータ";
    t["当前图片"] = "現在の画像";
    t["重置为全局默认"] = "グローバル既定値にリセット";
    t["清除本图参数"] = "この画像のパラメータをクリア";
    t["右键交互"] = "右クリック操作";
    // 线框独立物理参数窗口
    t["线框物理参数"] = "曲線物理パラメータ";
    t["局部物体属性"] = "ローカル物体属性";
    t["局部物体参数"] = "ローカル物体パラメータ";
    t["物体属性"] = "物体の種類";
    t["物体属性-地面"] = "地面";
    t["物体属性-水面"] = "水面";
    t["物体属性-天空"] = "空";
    t["物体属性-静物"] = "静物";
    t["物体属性-布料"] = "布";
    t["物体属性-挂饰"] = "飾り";
    t["物体属性-人脸"] = "顔";
    t["物体属性-树林"] = "林";
    t["物体属性-草地"] = "草";
    t["透视效果"] = "透視効果";
    t["0=俯视; 1=立看水平面, 底角20°等腰三角(下大上小且扁)"] =
        "0=俯瞰; 1=水平面を立視、底角20°二等辺(下大上小・扁平)";
    t["线框"] = "曲線";
    t["启用独立物理参数"] = "独立物理パラメータを有効化";
    t["质量系数"] = "質量係数";
    t["阻尼"] = "ダンピング";
    t["距离刚度"] = "距離剛性";
    t["清除"] = "クリア";
    t["未启用独立参数，使用全局/本图设置"] = "独立パラメータ無効、グローバル/画像設定を使用";
    t["无图片可保存"] = "保存する画像がありません";
    t["解码失败"] = "デコード失敗";
    t["速退模式: 关"] = "常駐: オン";
    t["速退模式：鼠标离图即退出"] = "速退モード：マウス離脱で終了";
    t["滚轮缩放"] = "ホイール: ズーム";
    t["滚轮切换"] = "ホイール: 切替";
    t["顶置: 开"] = "最前面: オン";
    t["顶置: 关"] = "最前面: オフ";
    // #1782 幻灯片模式（信息栏播放/暂停按钮）
    t["幻灯片: 开"] = "スライドショー: オン";
    t["幻灯片: 关"] = "スライドショー: オフ";
    t["幻灯片"] = "スライドショー";
    t["幻灯片间隔(秒)"] = "スライドショー間隔(秒)";
    t["播放/暂停"] = "再生/一時停止";
    // #7822 特效级别开关
    t["特效:无"] = "エフェクト:なし";
    t["特效:低"] = "エフェクト:低";
    t["特效:中"] = "エフェクト:中";
    t["特效:高"] = "エフェクト:高";
    t["特效:自动"] = "エフェクト:自動";
    t["无GPU: 特效不可用"] = "GPUなし: エフェクト利用不可";
    t["当前:高"] = "現在: 高";
    t["当前:中"] = "現在: 中";
    t["当前:低"] = "現在: 低";
    t["当前:无"] = "現在: なし";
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
    t["平移/旋转/缩放(M)"] = "Transform(M)";
    t["顺时针旋转90°"] = "時計回り90°";
    t["逆时针旋转90°"] = "反時計回り90°";
    t["顺时针旋转1°"] = "時計回り1°";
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
    t["速退模式"] = "常駐モード";
    t["关闭速退模式"] = "常駐モード終了";
    t["退出物体编辑"] = "オブジェクト編集終了";
    t["局部物体编辑"] = "ローカルオブジェクト編集";
    t["物理模拟"] = "物理シミュレーション";
    t["特效编辑"] = "エフェクト編集";
    t["退出特效编辑"] = "エフェクト編集終了";
    t["粒子系统编辑"] = "エフェクト編集";
    t["退出粒子编辑"] = "エフェクト編集終了";
    t["编辑图片"] = "画像編集";
    t["打开..."] = "開く...";
    t["右键画线框"] = "右クリックで描画";
    t["已添加椭圆"] = "楕円を追加しました";
    t["视频截帧"] = "動画フレーム保存";
    t["Windows桌面背景"] = "Windowsデスクトップ背景";
    t["克隆"] = "クローン";
    t["适应"] = "フィット";
    t["拉伸"] = "ストレッチ";
    t["已设为 Windows 桌面背景"] = "Windowsデスクトップ背景に設定しました";
    t["已取消 Windows 桌面背景"] = "Windowsデスクトップ背景を解除しました";
    t["设为桌面背景失败"] = "デスクトップ背景の設定に失敗しました";
    t["无法设为桌面背景"] = "デスクトップ背景に設定できません";
    t["留空=用户图片目录"] = "空=ユーザーピクチャフォルダ";
    t["浏览..."] = "参照...";
    t["复制文件"] = "ファイルをコピー";
    t["格式转换"] = "フォーマット変換";
    t["ON"] = "オン";
    t["OFF"] = "オフ";
    t["OK"] = "正常";
    t["FAIL"] = "失敗";
    t["删除文件"] = "ファイルを削除";
    t["移入回收站"] = "ごみ箱に移動";
    t["已复制"] = "コピーしました";
    t["已删除"] = "削除しました";
    t["设置"] = "設定";
    t["添加"] = "追加";
    t["删除"] = "削除";
    t["按键中..."] = "キー入力待ち...";
    t["阴影开关"] = "影";
    t["预加载数量"] = "プリロード数";
    t["内嵌图片起始宽度"] = "内蔵画像の初期幅";
    t["风吹吹默认显示宽度"] = "FCCデフォルト表示幅";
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
    t["界面字体"] = "UIフォント";
    t["界面字号"] = "UIフォントサイズ";
    t["歌词颜色"] = "歌詞の色";
    t["阴影颜色"] = "影の色";
    t["布料开关"] = "ローカル物理";
    t["重力加速度"] = "重力";
    t["物理帧率"] = "物理FPS";
    t["鼠标更新频率"] = "マウス更新FPS";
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
    t["全图布料开关"] = "ダイナミック";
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
    t["声浪系统"] = "音波システム";
    t["声浪基础力度"] = "音波基礎力";
    t["声浪力度系数"] = "音波力係数";
    t["声浪持续时间"] = "音波持続時間";
    t["声浪波纹波长"] = "音波波紋波長";
    t["声浪波纹频率"] = "音波波紋周波数";
    t["律动力度倍率"] = "律動力倍率";

    t["重低音力度倍率"] = "重低音力倍率";
    t["全图气动倍率"] = "全面画像空気駆動倍率";
    t["声浪效果"] = "音波エフェクト";
    t["声浪##airwave"] = "音波##airwave";
    t["全图气动"] = "全面空気駆動";
    t["恢复默认"] = "デフォルトに戻す";
    t["力度系数"] = "力係数";
    t["持续时间"] = "持続時間";
    t["波纹波长"] = "波紋波長";
    t["方向"] = "方向";
    t["低音能量"] = "ベースエネルギー";
    t["声浪力度"] = "音波の力";
    t["综合强度"] = "総合強度";
    t["律动"] = "律動";
    t["重低音"] = "重低音";
    t["声浪监控面板"] = "音波モニターパネル";
    t["声浪方向"] = "音波方向";
    t["力度方向"] = "力方向";
    t["气动方向"] = "空気駆動方向";
    t["律动力度"] = "律動力";

    t["重低音力度"] = "重低音力";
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
    t["导航到第一张图片"] = "最初の画像へ";
    t["导航到最后一张图片"] = "最後の画像へ";
    t["往前跳转列表的1/10"] = "リストの1/10戻る";
    t["往后跳转列表的1/10"] = "リストの1/10進む";
    t["音乐模式下一张封面"] = "次の音楽カバ";
    t["音乐模式上一张封面"] = "前の音楽カバ";
    t["音乐封面"] = "音楽カバー";
    t["放大图片"] = "拡大";
    t["缩小图片"] = "縮小";
    t["退出程序"] = "プログラム終了";
    t["打开/关闭设置界面"] = "設定画面を開く/閉じる";
    t["打开/关闭键鼠设置界面"] = "キー/マウス設定を開く/閉じる";
    t["切换速退模式"] = "常駐モード切替";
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
    t["Esc: 同时绑定「关闭弹出窗口」和「退出程序」。"
       "有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"] =
        "Esc: ポップアップ閉じるとプログラム終了の両方に割り当て。"
        "ポップアップがある時は閉じるだけ、ない時は終了";
    t["关闭弹出窗口（设置/物理参数/粒子面板）"] =
        "ポップアップを閉じる（設定/物理パラメータ/粒子パネル）";
    t["垂直同步"] = "垂直同期";
    t["信息栏显示FPS"] = "情報バーにFPS表示";
    t["最大帧率(200=不限)"] = "最大FPS(200=無制限)";
    t["默认速退模式"] = "デフォルトクイックエグジット";
    t["默认滚轮模式"] = "デフォルトホイールモード";
    t["最大帧率(200=不限)"] = "最大FPS(200=無制限)";
    t["鼠标隐藏延迟(秒,最大=不隐藏)"] = "カーソル非表示遅延(秒,最大=非表示)";
    t["小图跳过阈值"] = "小画像スキップ比";
    t["右键长按判定(秒)"] = "右長押し判定(秒)";
    t["贝塞尔控制点数"] = "ベジェ制御点数";
    t["控制点半径"] = "制御点半径";
    t["速退长按(秒)"] = "常駐長押し(秒)";
    t["长按上限(秒)"] = "長押し上限(秒)";
    t["贝塞尔曲线"] = "ベジェ曲線";
    t["恢复默认"] = "初期値に戻す";
    t["关于"] = "バージョン情報";
    t["关于 风吹吹"] = "FCCについて";
    t["软件简介"] = "ソフトウェア概要";
    t["主要特性"] = "主な機能";
    t["版权声明"] = "著作権";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频"
      "播放"
      "等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] =
        "Fan See Seeは高性能画像ビューアーで、ソフトボディ物理、クロスシミュレーション"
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
    t["多语言界面（中/英/日/法/德/西）"] =
        "多言語UI（中/英/日/仏/独/西）";
    t["插件系统，纯DLL第三方扩展"] =
        "プラグインシステム、純DLLサードパーティ拡張";
    t["文件关联，支持图片和视频格式"] = "ファイル関連付け、画像・動画形式対応";
    t["版权所有 © 2024-2026 风吹吹 (Fan See See)。保留所有权利。"] =
        "Copyright © 2024-2026 Fan See See. All rights reserved.";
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
    t["顺时针旋转1度"] = "時計回り1度";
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
    t["鼠标在控制点上时开关局部物体参数"] = "制御点上でローカル物体パラメータを切替";
    t["打开/关闭全图物理参数"] = "全体物理パラメータを開く/閉じる";
    t["删除选中曲线"] = "カーブ削除";
    t["删除曲线"] = "カーブ削除";
    t["删除控制点"] = "制御点を削除";
    t["添加控制点"] = "制御点を追加";
    t["自动匹配轮廓"] = "輪郭に自動フィット";
    t["已匹配轮廓"] = "輪郭にフィットしました";
    t["图像像素不可用"] = "画像ピクセルを利用できません";
    t["自动匹配轮廓 #%d"] = "輪郭フィット #%d";
    t["粒度"] = "粒度";
    t["匹配中..."] = "マッチング中...";
    t["色相权重"] = "色相重み";
    t["饱和度权重"] = "彩度重み";
    t["明度权重"] = "明度重み";
    t["色相差异计入轮廓判定的强度\n色相环距离对明暗变化稳定\n对症亮度相近但颜色不同的弱对比边界"] = "輪郭マッチングに色相差を反映する強さ\n色相環距離は明暗変化に強い\n明るさが近く色だけが違う弱コントラスト境界に有効";
    t["饱和度差异计入轮廓判定的强度\n区分浓色与淡色/灰白边界"] = "輪郭マッチングに彩度差を反映する強さ\n濃色と淡色/灰白の境界を区別";
    t["明度(HSV的V)差异计入轮廓判定的强度\n与亮度容差互补的明暗维度"] = "輪郭マッチングに明度差(HSVのV)を反映する強さ\n許容差と相補する明暗の次元";
    t["确认"] = "確認";
    t["与种子点颜色的相似度阈值\n值越大匹配范围越广"] = "シード点との色類似度しきい値\n高い=一致範囲が広い";
    t["匹配区域边缘柔化半径(像素)\n值越大轮廓越平滑"] = "一致領域のエッジ柔化半径(px)\n高い=輪郭が滑らか";
    t["以原线框为基准中心缩放并在偏移位置匹配轮廓\n0.50=原样匹配\n减小=向内收缩匹配(0=收缩至消失)\n增大=向外扩张匹配(1=扩张至全图)"] = "元の線框を中心に拡大縮小し、オフセット位置で輪郭に一致\n0.50=そのまま一致\n小さく=内側に縮小(0=消滅まで収縮)\n大きく=外側に拡大(1=全画面まで拡大)";
    t["轮廓简化容差(像素)\n值越小控制点越多(细节丰富)\n值越大控制点越少(更平滑)"] = "輪郭単純化許容誤差(px)\n低い=制御点多(詳細)\n高い=制御点少(滑らか)";
    t["匹配失败 — 调整容差或缩放参数"] = "一致失敗 — 許容値またはズームを調整";
    t["应用"] = "適用";
    t["恢复默认"] = "デフォルト";
    t["编辑器"] = "エディタ";
    t["看图"] = "ビューア";
    t["吸附"] = "吸着";
    t["控制点"] = "制御点";
    t["关闭"] = "閉じる";
    t["删除控制点(锚点)"] = "制御点(アンカー)を削除";
    t["添加控制点(锚点)"] = "制御点(アンカー)を追加";
    t["控制点已删除"] = "制御点を削除しました";
    t["控制点已添加"] = "制御点を追加しました";
    t["无可重做"] = "やり直し不可";
    t["精度"] = "精度";
    t["控制轮廓曲率精度\n值越小→控制点越多(细节丰富)\n值越大→控制点越少(更平滑)"] = "輪郭曲率の精度\n低い=制御点多(詳細)\n高い=制御点少(滑らか)";
    t["剪切曲线"] = "カーブ切取";
    // renderer + video panel
    t[" [视频]"] = " [動画]";
    t[" [动图]"] = " [GIF]";
    t["  音量:%d%%"] = "  音量:%d%%";
    t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1f秒 (%d%%)";
    t["  速度:%.0f%%"] = "  速度:%.0f%%";
    t["  EDSR:处理中..."] = "  EDSR:処理中...";

    t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:速退  R:旋转  B:显隐  "
      "D:删除  Esc:退出"] = "ホイール:ズーム  ←→:ナビ  右:曲線  左:ドラッグ  "
                            "S:常駐  R:回転  B:表示  D:削除  Esc:終了";
    t["风吹吹 v1.0"] = "Fan See See v1.0";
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
    // 均衡器
    t["声道平衡"] = "チャンネルバランス";
    t["左"] = "左";
    t["右"] = "右";
    t["中"] = "中";
    t["关闭字幕"] = "字幕オフ";
    t["多声道 5.1"] = "マルチチャンネル 5.1";
    t["立体声 2.0"] = "ステレオ 2.0";
    t["立体声 2.0"] = "ステレオ 2.0";
    // 音乐封面选择
    t["风吹吹"] = "Fan See See";
    t["内嵌"] = "埋め込み";
    t["外部"] = "外部";
    t["加载..."] = "読み込み...";
    // 歌词
    t["显示歌词"] = "歌詞を表示";
    t["隐藏歌词"] = "歌詞を非表示";
    t["无歌词"] = "歌詞なし";
    t["下载歌词"] = "歌詞をダウンロード";
    t["保存为内嵌歌词"] = "埋め込み歌詞として保存";
    // Missing translations
    t["  未发现插件"] = "  プラグインが見つかりません";
    t["交互与缩放"] = "操作とズーム";
    t["全图布料增强"] = "全体布料ブースト";
    t["全部"] = "すべて";
    t["自动"] = "自動";
    t["启动时自动注册"] = "起動時に自動登録";
    t["设置文件关联"] = "ファイル関連付けの設定";
    t["(FCC)是灵动浏览图片、视频，聆听音乐的快捷软件。\n"
      "本软件需关联相关文件格式才能发挥最大作用，"
      "关联后你可以直接在文件管理器中快速用本软件打开图片、音乐、视频文件。"] =
        "(FCC)は画像や動画を軽快に閲覧し、音楽を楽しむ便利なソフトです。"
        "関連するファイル形式を関連付けることで本来の力を発揮します。"
        "関連付ければ、エクスプローラーから画像・音楽・動画ファイルを"
        "本ソフトで素早く開けるようになります。";
    t["当前未加载媒体插件，仅可关联图片文件"] =
        "メディアプラグインが読み込まれていないため、画像ファイルのみ関連付けできます";
    t["一键关联"] = "すべて関連付ける";
    t["打开设置"] = "設定を開く";
    t["下次再说"] = "後で";

    t["图片"] = "画像";
    t["多语言界面（中/英/日/法/德/西/繁）"] = "多言語インターフェース（中/英/日/仏/独/西/繁）";
    t["始终置顶"] = "常に最前面";
    t["已启用"] = "有効";
    t["已禁用"] = "無効";
    t["恢复默认##bezier"] = "デフォルトに戻す##bezier";
    t["恢复默认##cloth"] = "デフォルトに戻す##cloth";
    t["恢复默认##cloth_inter"] = "デフォルトに戻す##cloth_inter";
    t["恢复默认##display"] = "デフォルトに戻す##display";
    t["恢复默认##fullcloth"] = "デフォルトに戻す##fullcloth";
    t["恢复默认##fullcloth_inter"] = "デフォルトに戻す##fullcloth_inter";
    t["恢复默认##interaction"] = "デフォルトに戻す##interaction";
    t["恢复默认##media"] = "デフォルトに戻す##media";
    t["恢复默认##wind"] = "デフォルトに戻す##wind";
    t["等待物理就绪再显示首图"] = "物理エンジン準備完了後に最初の画像を表示";
    t["视频截帧保存目录"] = "動画フレーム保存ディレクトリ";
    t["视频面板自动隐藏"] = "動画パネル自動非表示";
    t["重启后生效"] = "再起動後に有効";
    t["音乐"] = "音楽";
    t["音乐模式禁止速退"] = "音楽モードでは速退不可";
    t["音乐模式禁止滚轮切换"] = "音楽モードではホイール切替不可";
    t["音乐视频"] = "音楽と動画";
    t["音乐面板自动隐藏"] = "音楽パネル自動非表示";
    // Keybind binding display names
    t["Ctrl+滚轮上"] = "Ctrl+ホイール上";
    t["Ctrl+滚轮下"] = "Ctrl+ホイール下";
    t["Shift+滚轮上"] = "Shift+ホイール上";
    t["Shift+滚轮下"] = "Shift+ホイール下";
    t["Alt+滚轮上"] = "Alt+ホイール上";
    t["Alt+滚轮下"] = "Alt+ホイール下";
    t["Alt+左键"] = "Alt+左クリック";
    t["Shift+右键"] = "Shift+右クリック";
    t["F1 (固定)"] = "F1 (固定)";
    t["F10 (固定)"] = "F10 (固定)";
    // Keybind action descriptions & help texts
    t["切换全屏（同双击左键，三态循环）"] = "全画面切替（左ダブルクリックと同じ、三状態切替）";
    t["切换粒子效果面板"] = "パーティクル効果パネルの切替";
    t["切换性能面板"] = "パフォーマンスパネル切替";
    t["性能面板"] = "パフォーマンス";
    t["帧率"] = "FPS";
    t["帧耗时"] = "フレーム時間";
    t["柔体后端"] = "ソフトボディ";
    t["性能面板: 开"] = "パフォーマンス: オン";
    t["性能面板: 关"] = "パフォーマンス: オフ";
    t["快捷键可在键鼠设置中修改 (默认 Ctrl+P)"] =
        "ショートカットはキー設定で変更可 (既定 Ctrl+P)";
    t["线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] = "オーバーレイ表示中に右ドラッグでベジェ曲線を描画（常に右クリック固定、変更不可）";
    t["线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] = "オーバーレイ表示中に右長押しで表示/非表示切替（常に右クリック固定、変更不可）";
    t["拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] = "曲線ドラッグ中にホイールでサイズ変更（コンテキスト発動、変更不可）";
    t["有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"] = "ポップアップがある場合は閉じる、ない場合はプログラム終了";
    // Particle panel
    t["粒子效果"] = "パーティクル効果";
    t["未命名"] = "無題";
    t["未知预设"] = "不明なプリセット";
    t["未知"] = "不明";
    t["自定义预设"] = "カスタムプリセット";
    t["自定义"] = "カスタム";
    t["暂无粒子配置"] = "パーティクル設定がありません";
    t["配置 %d: %s"] = "設定 %d: %s";
    t["环境参数"] = "環境パラメータ";
    t["风力"] = "風力";
    t["风向"] = "風向";
    t["湍流"] = "乱流";
    t["最大粒子数"] = "最大パーティクル数";
    t["发射位置"] = "発生位置";
    t["全图"] = "全体";
    t["顶部"] = "上部";
    t["底部"] = "下部";
    t["逆风侧"] = "風上側";
    t["固定位置"] = "固定位置";
    t["位置模式"] = "位置モード";
    t["位置X"] = "位置X";
    t["位置Y"] = "位置Y";
    t["粒子参数"] = "パーティクルパラメータ";
    t["默认"] = "デフォルト";
    t["随机"] = "ランダム";
    t["变体1"] = "バリアント1"; t["变体2"] = "バリアント2"; t["变体3"] = "バリアント3";
    t["变体4"] = "バリアント4"; t["变体5"] = "バリアント5"; t["变体6"] = "バリアント6";
    t["变体7"] = "バリアント7"; t["变体8"] = "バリアント8"; t["变体9"] = "バリアント9";
    t["变体10"] = "バリアント10";
    t["模型分类"] = "モデル分類";
    t["发射形状"] = "発生シェイプ";
    t["质量"] = "質量";
    t["风感度"] = "風感度";
    t["大小"] = "サイズ";
    t["寿命(秒)"] = "寿命(秒)";
    t["发射率(/秒)"] = "発生率(/秒)";
    t["音效音量"] = "効果音量";
    t["烟花升空/爆炸/碎裂音效总音量"] = "花火の打ち上げ/爆発/はぜ音の総音量";
    t["颜色"] = "カラー";
    t["外部风力叠加"] = "外部風力重畳";
    t["微风系数"] = "微風係数";
    t["声浪系数"] = "音響係数";
    t["碰撞"] = "衝突";
    t["像素碰撞"] = "ピクセル衝突";
    t["落叶"] = "落ち葉"; t["花瓣"] = "花びら"; t["蒲公英"] = "タンポポ";
    t["纸片"] = "紙切れ"; t["火星"] = "火花"; t["萤火虫"] = "蛍";
    t["雪花"] = "雪の結晶"; t["雨"] = "雨"; t["冰雹"] = "雹";
    t["闪电"] = "稲妻"; t["火焰"] = "炎"; t["蒸汽"] = "蒸気";
    t["云雾"] = "雲霧"; t["蒸汽/云雾"] = "雲霧";
    t["烟雾"] = "煙"; t["烟花"] = "花火";
    t["水花"] = "水しぶき"; t["水波"] = "波紋";
    t["昆虫"] = "昆虫";
    t["标准"] = "標準";
    // VFX panel labels
    t["特效参数"] = "エフェクト";
    t["雨痕长度"] = "雨筋の長さ";
    t["水花强度"] = "水しぶき";
    t["蓬松度"] = "ふわふわ";
    t["闪光"] = "きらめき";
    t["翻滚"] = "回転";
    t["分叉"] = "分岐";
    t["火焰强度"] = "炎の強さ";
    t["热度"] = "熱さ";
    t["云雾密度"] = "雲の密度";
    t["柔软度"] = "柔らかさ";
    t["升腾"] = "上昇";
    t["烟雾密度"] = "煙の密度";
    t["升腾速度"] = "上昇速度";
    t["扩散速度"] = "拡散速度";
    t["暗度"] = "暗さ";
    t["扩散"] = "拡散";
    t["强度"] = "強度";
    t["细节"] = "詳細";
    t["次级"] = "副次";
    // Particle model variant names
    t["柳叶"] = "柳葉";
    t["枫叶"] = "かえで";
    t["竹叶"] = "竹の葉";
    t["梧桐叶"] = "プラタナス";
    t["常春藤"] = "ツタ";
    t["银杏叶"] = "いちょう";
    t["桑叶"] = "桑の葉";
    t["樱桃叶"] = "桜の葉";
    t["橡树叶"] = "オーク";
    t["桦树叶"] = "白樺";
    t["玫瑰"] = "バラ";
    t["樱花"] = "桜";
    t["桃花"] = "桃";
    t["玉兰花"] = "モクレン";
    t["茉莉花"] = "ジャスミン";
    t["彼岸花"] = "彼岸花";
    t["菊花"] = "菊";
    t["风信子"] = "ヒヤシンス";
    t["月见草"] = "月見草";
    t["茶花"] = "椿";
    t["梅花"] = "梅";
    t["腊梅"] = "ロウバイ";
    t["枝状晶"] = "Dendrite";
    t["扇形板"] = "SectorPlate";
    t["针柱晶"] = "Needle";
    t["星状板"] = "StellarPlate";
    t["卡通星"] = "CartoonStar";
    t["蓬松雪"] = "Fluffy";
    t["几何晶"] = "Geometric";
    t["符文晶"] = "RuneCrystal";
    t["螺旋冰"] = "SpiralIce";
    t["棱光莲"] = "PrismLotus";
    t["水蒸气01"] = "Steam01";
    t["水蒸气02"] = "Steam02";
    t["毒气01"] = "Toxic01";
    t["毒气02"] = "Toxic02";
    t["水汽白云"] = "VaporCloud";
    t["棉花白云"] = "CottonCloud";
    t["乌云01"] = "DarkCloud01";
    t["乌云02"] = "DarkCloud02";
    t["雾气01"] = "Mist01";
    t["雾气02"] = "Mist02";
    // 烟雾変体 (v58: 上昇系 3水蒸気/3熱霧/4煙)
    t["沸腾水汽"] = "沸騰水蒸気";
    t["温泉水汽"] = "温泉水蒸気";
    t["蒸汽熨斗"] = "スチームアイロン";
    t["桑拿热雾"] = "サウナ熱霧";
    t["温泉热雾"] = "温泉熱霧";
    t["火山酸雾"] = "火山酸霧";
    t["炊烟袅袅"] = "炊煙";
    t["浓密黑烟"] = "黒煙";
    t["香炉青烟"] = "香炉の煙";
    t["蜡烛余烟"] = "蝋燭の残り煙";
    // 昆虫変体
    t["闪蝶"] = "モルフォ";
    t["凤蝶"] = "アゲハチョウ";
    t["粉蝶"] = "モンシロチョウ";
    t["斑蝶"] = "オオカバマダラ";
    t["蜜蜂"] = "ミツバチ";
    t["甲虫"] = "甲虫";
    t["蜻蜓"] = "トンボ";
    t["豆娘"] = "イトトンボ";
    t["炫彩蝶"] = "グローウィング";
    t["小精灵"] = "ピクシー";
    // #7926 火星发光模型変体
    t["光点"] = "光点";
    t["星芒"] = "星芒";
    t["十字光"] = "十字光";
    t["螺旋屑"] = "螺旋片";
    t["六角星"] = "六角星";
    t["萤火虫"] = "蛍";
    t["熔滴"] = "溶滴";
    t["电弧"] = "アーク";
    t["流星"] = "流星";
t["光斑"] = "光の玉";
    // #1679 飛鳥変体
    t["雀"] = "スズメ";
    t["燕"] = "ツバメ";
    t["鹰"] = "鷹";
    t["雁"] = "ガン";
    t["鹤"] = "鶴";
    t["鸽群"] = "鳩の群れ";
    t["雀群"] = "スズメの群れ";
    t["雁阵"] = "雁の隊列";
    t["海鸥"] = "カモメ";
    t["火烈鸟"] = "フラミンゴ";
    t["圆砾"] = "Round";
    t["扁盘"] = "Disk";
    t["六棱"] = "Hex";
    t["菱晶"] = "Diamond";
    t["粗砾"] = "Cluster";
    t["细霰"] = "Graupel";
    t["巨块"] = "Chunk";
    t["纺锤"] = "Spindle";
    t["切面"] = "Facet";
    t["双晶"] = "Twin";
    t["云地直闪"] = "雲対地";
    t["分叉云地"] = "分岐雲対地";
    t["云间横闪"] = "CloudCloud";
    t["珠闪"] = "Bead";
    t["面闪"] = "Sheet";
    t["紫电"] = "Purple";
    t["青电"] = "Cyan";
    t["球闪"] = "球電";
    t["多回击"] = "MultiStroke";
    t["蛛网闪"] = "Spider";
    t["篝火"] = "キャンプファイア";
    t["火炬"] = "トーチ";
    t["炉火"] = "炉火";
    t["野火"] = "野火";
    t["烛火"] = "Candle";
    t["喷枪火焰"] = "Blowtorch";
    t["白热核"] = "WhiteHot";
    t["余烬"] = "Embers";
    t["喷射火舌"] = "Jet";
    t["喷射方向"] = "噴射方向";
    t["火焰喷射方向; 12=向上. 根部沿此方向喷出, 尾部逐渐上飘 (喷枪火焰几乎不飘, 喷射火舌按强度维持方向)"] = "炎の噴射方向; 12=上向き. 根元はこの方向へ噴出し, 先端は次第上昇 (バーナーの炎はほぼ漂わず, 噴射炎は強度に応じて方向を維持)";
    t["地火丛"] = "Ground";
    t["金球绽放"] = "金球開花";
    t["闪烁半球"] = "点滅半球";
    t["盘旋喷泉"] = "旋回噴水";
    t["彩闪绽放"] = "彩閃開花";
    t["大椰树"] = "椰子の木";
    t["满天星"] = "満天の星";
    t["橙盘旋"] = "橙の旋回";
    t["盘龙升天"] = "盤龍昇天";
    t["蓝球绽放"] = "青球開花";
    t["黄闪半球"] = "黄閃半球";
    // Particle panel extras (params/tooltips)
    t["烟花个数"] = "花火の数";
    t["同时存在的烟花场数(升空至爆花消散); 爆星/曳尾不另占名额"] =
        "同時に存在できる花火の場数（上昇〜開花消散）; 星/尾は枠外";
    t["视角(俯→仰)"] = "視点(俯→仰)";
    t["大小(随机上限)"] = "サイズ(ランダム上限)";
    t["实际大小在 上限×30% ~ 上限 之间随机"] =
        "実際のサイズは上限の30%〜100%でランダム";
    t["爆星寿命系数(不影响crackle); 默认1"] =
        "開花星の寿命係数（crackle以外）; 既定1";
    t["下落速度(px/s)"] = "落下速度(px/s)";
    t["不透明度"] = "不透明度";
    t["飞行速度"] = "飛行速度";
    t["1=原速, 2=默认(×2), 最大10"] = "1=基準速度, 2=既定(×2), 最大10";
    t["分支概率"] = "分岐確率";
    t["Branching — 中点处分叉概率, 默认0.80"] =
        "Branching — 中点での分岐確率, 既定0.80";
    t["递归深度"] = "再帰深度";
    t["Detail — 中点位移递归层数, 默认7"] =
        "Detail — 中点変位の再帰層数, 既定7";
    t["抖动幅度"] = "揺れ幅";
    t["Displacement — 中点垂直偏移, 默认100"] =
        "Displacement — 中点の垂直オフセット, 既定100";
    t["线条粗细"] = "線の太さ";
    t["Thickness — 电弧线宽, 默认2"] = "Thickness — 電弧の線幅, 既定2";
    t["光晕颜色"] = "グロー色";
    t["Glow Color — 电弧光晕色; 主颜色用下方色相 (Core Color)"] =
        "Glow Color — 電弧のグロー; コア色は下の色相";
    t["主颜色"] = "メイン色";
    t["密度"] = "密度";
    t["雨丝粗细"] = "雨筋の太さ";
    t["水花大小"] = "水しぶきサイズ";
    t["水面远近"] = "水面の距離";
    t["折射幅度"] = "屈折量";
    t["涟漪强度"] = "波紋の強さ";
    t["晶透"] = "透明感";
    t["晶面锐度"] = "結晶面の鋭さ";
    t["不规则度"] = "不規則さ";
    t["爆点亮度"] = "開花の明るさ";
    t["曳尾"] = "尾";
    t["余烬闪烁"] = "残火のきらめき";
    t["体积"] = "ボリューム";
    t["变化速度"] = "変化速度";
    t["光照水平角度"] = "光の水平角";
    t["光照俯仰角度"] = "光の仰角";
    t["光照强度"] = "光の強さ";
    t["环境光系数"] = "環境光係数";
    t["环境光=全图平均色×此系数, 0=暗, 0.8=默认, 1=亮"] =
        "環境光=画像平均色×この係数; 0=暗い, 0.8=既定, 1=明るい";
    t["光源水平旋转 0-360°: 0°=左亮, 90°=上亮, 180°=右亮, 270°=下亮"] =
        "光の水平回転 0-360°: 0°=左明, 90°=上明, 180°=右明, 270°=下明";
    t["光照模式 0-360°: 0°=正面全亮, 90°=上方亮(方向光), 180°=逆光边缘亮, 270°=全暗"] =
        "光照モード 0-360°: 0°=正面全面明, 90°=上方明(方向光), 180°=逆光エッジ明, 270°=全暗";
    t["0=纯环境光, 1=默认(方向光+环境光), 2=强方向光对比"] =
        "0=環境光のみ, 1=既定(方向光+環境光), 2=強い方向光コントラスト";
    t["自定义颜色"] = "カスタム色";
    t["关闭时使用粒子默认颜色. 随机模型时颜色始终忽略"] =
        "オフ=パーティクル既定色. ランダムモデルでは常に無視";
    t["法线贴图"] = "ノーマルマップ";
    t["星尘"] = "星屑";
    t["各向异性"] = "異方性";
    t["掠射角边缘散射光效. 关闭=无散射"] = "浅い角度でのエッジ散乱. オフ=散乱なし";
    t["翅膀频率"] = "羽ばたき頻度";
    t["发光强度"] = "発光強度";
    t["鼠标吸引"] = "マウス引力";
    t["翅膀扇动频率(Hz). 蝴蝶/仙子默认3, 甲虫20, 蜜蜂30"] =
        "羽ばたき周波数(Hz). チョウ/フェアリー既定3, 甲虫20, ミツバチ30";
    t["昆虫自发光强度. 虚幻种类默认1.0, 其他种类默认0(设置后生效)"] =
        "昆虫の自己発光強度. アンリアル種は既定1.0, 他種は既定0（設定後有効）";
    t["正值吸引(昆虫绕鼠标飞行), 负值驱散. 绝对值=影响半径(图片半宽的倍数)"] =
        "正=吸引（昆虫がマウスの周りを飛ぶ）, 負=散らす. 絶対値=影響半径（画像半幅の倍数）";
    t["程序化生成的法线贴图, 影响高光和各向异性的方向性效果"] =
        "手続き生成ノーマルマップ, ハイライトと異方性の方向性に影響";
    t["随机同时种类"] = "ランダム同時種類";
    t["随机模型时, 画面上同时存在的烟花种类上限"] =
        "ランダムモデル時に同時表示できる花火種類の上限";
    t["衰减速度"] = "減衰速度";
    t["越大消失越快; 0=永不衰减, 0.80=默认, 顶格≈1秒平复"] =
        "大きいほど早く消える; 0=減衰なし, 0.80=既定, 最大≈1秒で収束";
    t["升腾速度: 烟柱上升快慢(0~10, 默认2); 扩散速度: 烟团放大快慢"] =
        "上昇速度: 煙柱の上昇の速さ(0〜10, 既定2); 拡散速度: 煙団の拡大の速さ";
    t["透视效果"] = "透視効果";
    t["0=俯视圆波; 1=全图透视, 波纹压扁为宽8×高1 (不限制区域/高度)"] =
        "0=俯瞰の円波; 1=全画面透視、波を8×1に圧縮（領域・高さ制限なし）";
    t["波纹速度"] = "波紋速度";
    t["波纹传播速度倍率; 1=标准速度, 越大扩散越快"] =
        "波紋伝播速度倍率; 1=標準, 大きいほど早く広がる";
    t["全图水波不发射粒子; 在图上移动/点击产生水波"] =
        "全画面波紋はパーティクルを出さない; 画像上で移動/クリックで波";
    t["在图上移动/点击鼠标产生水波"] = "画像上で移動/クリックして波紋を発生";
    t["内部平流: 0=冻结, 0.5=缓滚, 1.5=翻涌 (非粒子闪现)"] =
        "内部移流: 0=静止, 0.5=緩やか, 1.5=激しい（パーティクル点滅ではない）";
    t["激活"] = "有効";
    t["新增"] = "新規追加";
    t["改名"] = "名前変更";
    t["保存为预设"] = "プリセットとして保存";


    // --- Missing translations added (auto-generated) ---
    t["  [编辑] %s | %s:%dx%d | %s:%zu"] = "  [編集] %s | %s:%dx%d | %s:%zu";
    t["Ctrl+右键点击 — 魔术棒自动轮廓"] = "Ctrl+右クリック — マジックワンド自動輪郭";
    t["Ctrl+左键点击 — 选择程序窗口"] = "Ctrl+左クリック — プログラムウィンドウを選択";
    t["ESC — 取消退出"] = "ESC — キャンセル/終了";
    t["Enter — 复制到剪贴板"] = "Enter — クリップボードにコピー";
    t["FPS模式"] = "FPSモード";
    t["Gamma"] = "ガンマ";
    t["H — 开关帮助窗口"] = "H — ヘルプウィンドウ切替";
    t["HDR"] = "HDR";
    t["不保存"] = "保存しない";
    t["亮度"] = "明るさ";
    t["亮度/对比度"] = "明るさ/コントラスト";
    t["亮眼"] = "目の輝き";
    t["作为蒙版"] = "マスクとして";
    t["使用前景色"] = "前景色を使用";
    t["保存"] = "保存";
    t["保存为内嵌封面"] = "埋め込みカバーとして保存";
    t["保存为文件"] = "ファイルに保存";
    t["保存完成"] = "保存完了";
    t["保存确认##EdSaveDlg"] = "保存確認##EdSaveDlg";
    t["安装"] = "インストール";
    t["点击安装"] = "クリックしてインストール";
    t["安装选项"] = "インストール オプション";
    t["预生成缓存（加速首次启动）"] = "キャッシュを事前生成（初回起動を高速化）";
    t["安装后预编译 HLSL/GL 着色器缓存与粒子贴图缓存"] = "インストール後に HLSL/GL シェーダーキャッシュとパーティクルテクスチャキャッシュを事前コンパイル";
    t["关联媒体文件类型"] = "メディアファイルの種類を関連付け";
    t["创建桌面快捷方式"] = "デスクトップショートカットを作成";
    t["注册截屏热键 Ctrl+Alt+X"] = "スクリーンショットホットキー Ctrl+Alt+X を登録";
    t["图片格式"] = "画像形式";
    t["视频格式"] = "動画形式";
    t["音乐格式"] = "音楽形式";
    t["全不选"] = "すべて選択解除";
    t["许可协议"] = "ライセンス契約";
    t["用户协议"] = "利用規約";
    t["同意并继续"] = "同意して続行";
    t["退出"] = "終了";
    t["正在安装..."] = "インストール中...";
    t["提取文件"] = "ファイルを展開";
    t["生成缓存"] = "キャッシュを生成";
    t["关联文件类型"] = "ファイルの種類を関連付け";
    t["快捷方式与注册表"] = "ショートカットとレジストリ";
    t["安装完成！"] = "インストール完了！";
    t["已成功安装到你的计算机。"] = "は正常にインストールされました。";
    t["安装失败"] = "インストール失敗";
    t["安装选项###SelfInstWizard"] = "インストール オプション###SelfInstWizard";
    t["保持宽高比"] = "縦横比を保持";
    t["全选"] = "全選択";
    t["删除mask"] = "マスク削除";
    t["删除全部线框"] = "全ワイヤーフレーム削除";
    t["删除图层"] = "レイヤー削除";
    t["删除线框"] = "ワイヤーフレーム削除";
    t["前景色"] = "前景色";
    t["前景色选择器"] = "前景色選択";
    t["剪切"] = "切り取り";
    t["剪切mask"] = "マスク切り取り";
    t["剪切线框"] = "ワイヤーフレーム切り取り";
    t["半径"] = "半径";
    t["原图位置"] = "元画像の位置";
    t["反相"] = "色反転";
    t["反相（Shift）"] = "色反転（Shift）";
    t["反选"] = "反転";
    t["取消 (ESC)"] = "キャンセル (ESC)";
    t["取色"] = "色抽出";
    t["取色器"] = "スポイト";
    t["取色器(I)"] = "スポイト(I)";
    t["另存为"] = "名前を付けて保存";
    t["另存为..."] = "名前を付けて保存...";
    t["可见"] = "表示";
    t["右键功能"] = "右クリック機能";
    t["右键拖拽 — 画贝塞尔曲线线框"] = "右ドラッグ — ベジェワイヤーフレーム描画";
    t["合并"] = "統合";
    t["向下合并"] = "下に統合";
    t["启用屏幕截屏全局热键"] = "スクリーンショット全体ホットキーを有効化";
    t["喷枪"] = "エアブラシ";
    t["噪点"] = "ノイズ";
    t["噪点量"] = "ノイズ量";
    t["图层"] = "レイヤー";
    t["图层##EdRight"] = "レイヤー##EdRight";
    t["图层已锁定"] = "レイヤーロック中";
    t["圆形"] = "丸";
    t["垂直翻转"] = "上下反転";
    t["填充"] = "塗りつぶし";
    t["复制"] = "コピー";
    t["复制到剪贴板 (Enter)"] = "クリップボードにコピー (Enter)";
    t["复制图层"] = "レイヤー複製";
    t["复制线框"] = "ワイヤーフレームコピー";
    t["复原"] = "リセット";
    t["套索"] = "なげなわ";
    t["字号"] = "フォントサイズ";
    t["完成"] = "完了";
    t["容差"] = "許容値";
    t["宽度"] = "幅";
    t["对比度"] = "コントラスト";
    t["局部物理参数"] = "ローカル物理パラメータ";
    t["屏幕截屏"] = "スクリーンショット";
    t["屏幕截屏全局热键"] = "スクリーンショット全体ホットキー";
    t["工具"] = "ツール";
    t["左键=前景色 右键=背景色"] = "左=前景色 右=背景色";
    t["左键拖动=移动图层\n滚轮=缩放图层(以鼠标位置为中心)\n滑动条=旋转图层"] = "左ドラッグ=レイヤー移動\nホイール=ズーム(マウス中心)\nスライダー=回転";
    t["左键拖拽 — 矩形线框"] = "左ドラッグ — 矩形ワイヤーフレーム";
    t["左键移动/滚轮缩放"] = "左移動/ホイールズーム";
    t["左键移动/滚轮缩放/滑动条旋转"] = "左移動/ホイールズーム/スライダー回転";
    t["已剪切选区"] = "選択範囲切り取り";
    t["已取消 桌面背景"] = "デスクトップ背景を解除";
    t["已复制到剪贴板"] = "クリップボードにコピー";
    t["已复制选区"] = "選択範囲コピー";
    t["已粘贴"] = "貼り付け";
    t["已粘贴剪贴板图像"] = "クリップボード画像を貼り付け";
    t["已设为 桌面背景"] = "デスクトップ背景に設定";
    t["帧"] = "フレーム";
    t["帧率上限180"] = "FPS上限180";
    t["平移"] = "パン";
    t["平移(H)"] = "パン(H)";
    t["开启: 擦除效果作用于所有图层(含原图)\n关闭: 仅擦除画笔图层, 不影响原图"] = "オン: 消去効果が全レイヤー(元画像含む)に作用\nオフ: ブラシレイヤーのみ消去、元画像は変更なし";
    t["开启或按住Shift键时, 画出的线框带反相属性(橙色显示)\n反相线框从mask区域中挖孔\n图层内正相和反相线框可嵌套"] = "Shift押下時、描いたワイヤーフレームに反転属性(オレンジ表示)\n反転ワイヤーフレームはマスクから穴を掘る\n正反転ワイヤーフレームはレイヤー内でネスト可能";
    t["当前快捷键: Ctrl+Alt+X (默认)。按下热键启动屏幕截屏工具。"] = "現在: Ctrl+Alt+X(デフォルト)。ホットキーでスクリーンショット起動。";
    t["按下热键启动屏幕截屏工具。可自由组合修饰键和按键。"] = "ホットキーでスクリーンショット起動。修飾キーとキーは自由に組み合わせ可能。";
    t["当前截屏热键"] = "現在のスクリーンショットホットキー";
    t["恢复"] = "復元";
    t["打开系统编辑器"] = "システムエディタを開く";
    t["换画笔"] = "ブラシ変更";
    t["控制点左键拖拽 — 移动控制点"] = "制御点左ドラッグ — 制御点を移動";
    t["搜索字体..."] = "フォント検索...";
    t["撤销 (Ctrl+Z)"] = "元に戻す (Ctrl+Z)";
    t["擦除原图像素"] = "元画像ピクセルを消去";
    t["放置的文字作为蒙版图层\n功能同线框蒙版, 可反选\n同类蒙版自动合并"] = "配置したテキストはマスクレイヤー\nワイヤーフレームマスクと同等、反転可能\n同種マスクは自動統合";
    t["文字"] = "テキスト";
    t["文字蒙版合并"] = "テキストマスク統合";
    t["文字蒙版合并(反选)"] = "テキストマスク統合(反転)";
    t["斜条"] = "斜め";
    t["旋转图层"] = "レイヤー回転";
    t["无属性"] = "プロパティなし";
    t["无限制"] = "無制限";
    t["明度"] = "明度";
    t["是否保存对图片的修改？"] = "画像の変更を保存しますか？";
    t["暗角"] = "ビネット";
    t["曝光"] = "露出";
    t["更改截屏热键键位"] = "スクリーンショットホットキー変更";
    t["未锁定"] = "ロック解除";
    t["标注"] = "注釈";
    t["标注工具"] = "注釈ツール";
    t["椭圆"] = "楕円";
    t["橡皮"] = "消しゴム";
    t["橡皮擦"] = "消しゴム";
    t["橡皮擦(E)"] = "消しゴム(E)";
    t["橡皮擦mask"] = "消しゴムマスク";
    t["橡皮擦合并"] = "消しゴム統合";
    t["水平翻转"] = "左右反転";
    t["油漆桶"] = "バケツ塗り";
    t["浏览"] = "参照";
    t["添加图层"] = "レイヤー追加";
    t["渐变"] = "グラデーション";
    t["渐变(G)"] = "グラデーション(G)";
    t["滤镜"] = "フィルター";
    t["点击设为编辑图层"] = "クリックで編集レイヤーに設定";
    t["松开取消 / 拖动重排序"] = "離す=取消 / ドラッグ=並べ替え";
    t["画布"] = "キャンバス";
    t["画布设置"] = "キャンバス設定";
    t["画布已应用: "] = "キャンバス適用済み: ";
    t["画笔"] = "ブラシ";
    t["画笔(B)"] = "ブラシ(B)";
    t["白场"] = "白点";
    t["直线"] = "直線";
    t["矩形"] = "矩形";
    t["硬度"] = "硬さ";
    t["磨皮"] = "肌滑";
    t["移动"] = "移動";
    t["笔刷形状"] = "ブラシ形状";
    t["笔迹"] = "ストローク";
    t["箭头"] = "矢印";
    t["类型"] = "タイプ";
    t["粉笔"] = "チョーク";
    t["粘贴"] = "貼り付け";
    t["粘贴(剪贴板)"] = "貼り付け(クリップボード)";
    t["粘贴线框"] = "ワイヤーフレーム貼り付け";
    t["红润"] = "赤み";
    t["线框(Q)"] = "ワイヤーフレーム(Q)";
    t["线框内右键 — 菜单"] = "ワイヤーフレーム内右クリック — メニュー";
    t["线框内左键拖拽 — 移动线框"] = "ワイヤーフレーム内左ドラッグ — ワイヤーフレーム移動";
    t["线框内滚轮 — 缩放线框"] = "ワイヤーフレーム内ホイール — ズーム";
    t["线框合并"] = "ワイヤーフレーム統合";
    t["线框去重"] = "ワイヤーフレーム重なり除去";
    t["线框已合并"] = "ワイヤーフレームを統合しました";
    t["线框已去重"] = "重なりを除去しました";
    t["无重叠线框"] = "重なるワイヤーフレームなし";
    t["缩放原图"] = "元画像スケール";
    t["缩放图层"] = "レイヤースケール";
    t["缩放步进"] = "スケール刻み";
    t["美白"] = "美白";
    t["美颜"] = "美容";
    t["羽化"] = " feather";
    t["背景"] = "背景";
    t["背景色"] = "背景色";
    t["文字色"] = "文字色";
    t["强调色"] = "アクセントカラー";
    t["背景色选择器"] = "背景色選択";
    t["自动合并"] = "自動統合";
    t["色彩平衡"] = "カラーバランス";
    t["色温"] = "色温度";
    t["色相"] = "色相";
    t["色相/饱和度"] = "色相/彩度";
    t["色调"] = "色合い";
    t["色阶"] = "レベル";
    t["调光调色"] = "光と色";
    t["起始色=前景色, 终止色=背景色"] = "開始=前景色, 終了=背景色";
    t["输入标注文字:"] = "注釈テキスト入力:";
    t["连续"] = "連続";
    t["连续填充"] = "連続塗り";
    t["退出编辑器"] = "エディタ終了";
    t["选区"] = "選択範囲";
    t["选择"] = "選択";
    t["选择按键:"] = "キー選択:";
    t["选择颜色"] = "色選択";
    t["透明度"] = "不透明度";
    t["锁定"] = "ロック";
    t["锐化"] = "シャープ";
    t["锐化量"] = "シャープ量";
    t["隐藏"] = "非表示";
    t["预设画笔"] = "プリセットブラシ";
    t["饱和度"] = "彩度";
    t["高光"] = "ハイライト";
    t["高度"] = "高さ";
    t["高斯模糊"] = "ガウシアンぼかし";
    t["魔术棒"] = "マジックワンド";
    t["魔术棒(W)"] = "マジックワンド(W)";
    t["黑场"] = "黒点";

    // --- Phase 2: showToast keys ---
    t["保存失败: "] = "保存失敗: ";
    t["保存失败（文件可能被占用）"] = "保存失敗（ファイル使用中の可能性）";
    t["封面已保存到文件"] = "カバーをファイルに保存";
    t["已删除: "] = "削除: ";
    t["已复制: "] = "コピー: ";
    t["无 .lrc 歌词文件，请先下载歌词"] = ".lrcファイルがありません、先に歌詞をダウンロード";
    t["歌词已保存到文件"] = "歌詞をファイルに保存";
    t["正在保存内嵌封面..."] = "埋め込みカバーを保存中...";
    t["正在保存歌词..."] = "歌詞を保存中...";

    // --- Phase 2b: additional UI keys ---
    t["声浪"] = "音波";
    t["声场"] = "音場";
    t["径向"] = "放射";
    t["线性"] = "線形";
    t["角度"] = "角度";

    // --- CLI output (非log命令行输出) ---
    t["CLI_HELP"] =
        "fcc %s (%s) — 軽量画像ビューア\n" "\n" "使い方:\n" "  fcc <画像パス|ディレクトリ> [オプション]\n" "  fcc convert <入力> <出力> [--quality N]   フォーマット変換（拡張子で形式決定、アニメ対応）\n" "  fcc resize <入力> <出力> <WxH|N%%|Wx|xH>   リサイズ（WxH=寸法 N%%=倍率 Wx/xH=片側）\n" "  fcc rotate <入力> <出力> <角度> [--bg #RRGGBB]  回転（90°倍はロスレス / 任意角度）\n" "  fcc python <command>     Pythonスクリプト/pip管理\n" "\n" "オプション:\n" "  --convert <出力パス>    フォーマット変換（UIなし、拡張子で形式決定）\n" "  --quality <N>           JPEG/WebP品質 1-100（デフォルト95）\n" "  --gen-shader-cache [dir] ネイティブHLSLキャッシュ事前コンパイル（インストール/ビルド用）\n" "  --gen-gl-shader-cache [dir] GLパーティクルシェーダーキャッシュ事前コンパイル（インストール/ビルド用）\n" "  --shader_cache           exe横の.cache\\shader_cacheにキャッシュ生成\n" "  --installer <target>     自己解凍インストーラー生成（ファイルをexe末尾に追加、無圧縮）\n" "  --associate_file_types[=ext1,ext2,...]  メディアファイル関連付けして終了（引数なし=全部）\n" "  --unassociate_file_types すべてのメディア関連付けを解除して終了\n" "  --desktop-wallpaper-off  デスクトップ背景モード終了し元の壁紙に戻して終了（アンインストーラ用）\n" "  --shot <出力.png>       スクリーンショットモード\n" "  --screenshot            画面キャプチャモード（グローバルホットキー）\n" "  --auto-test             自動テスト（昆虫パーティクル描画検証）\n" "  --test-all              全テスト\n" "  --log-positions         位置を記録\n" "  --no-exit               自動終了しない\n" "  --cpu                   CPUソフトボディ強制 (FPS無制限; 証拠は左上に表示)\n" "  --always-clothes        静止画のみ+全面布料強制; 布料準備完了まで平面表示なし\n" "  -h, --help              ヘルプ表示\n" "\n" "対応形式: PNG JPEG WebP BMP TIFF GIF TGA PCX AVIF WebM FCC CUR ANI XCUR ICO\n" "変換先: PNG JPEG BMP TGA WebP AVIF WebM GIF FCC CUR ANI XCUR ICO\n";
    // --- CLI convert/resize/rotate subcommands (#1582) ---
    t["错误: 源文件不存在: %s\n"] = "エラー: ソースファイルが存在しません: %s\n";
    t["错误: 不支持编码此格式（仅 %s）: %s\n"] = "エラー: この形式はエンコード未対応（%s のみ）: %s\n";
    t["转换: %s → %s\n"] = "変換: %s → %s\n";
    t["错误: 帧变换失败\n"] = "エラー: フレーム変換に失敗\n";
    t["  解码完成: %d帧 %dx%d\n"] = "  デコード完了: %dフレーム %dx%d\n";
    t["  解码完成: %dx%d → %dx%d\n"] = "  デコード完了: %dx%d → %dx%d\n";
    t["  解码完成: %dx%d\n"] = "  デコード完了: %dx%d\n";
    t["  编码完成: %s (%lld bytes, %d帧GIF动画)\n"] = "  エンコード完了: %s (%lld bytes, %dフレームGIFアニメ)\n";
    t["错误: 解码失败: %s\n"] = "エラー: デコード失敗: %s\n";
    t["错误: 无法创建文件\n"] = "エラー: ファイルを作成できません\n";
    t["用法: fcc convert <输入> <输出> [--quality N]\n"] = "使い方: fcc convert <入力> <出力> [--quality N]\n";
    t["用法: fcc resize <输入> <输出> <WxH|N%%|Wx|xH>\n"] = "使い方: fcc resize <入力> <出力> <WxH|N%%|Wx|xH>\n";
    t["用法: fcc rotate <输入> <输出> <角度> [--bg #RRGGBB]\n"] = "使い方: fcc rotate <入力> <出力> <角度> [--bg #RRGGBB]\n";
    t["错误: 参数不足\n"] = "エラー: 引数が不足しています\n";
    t["错误: --quality 取值范围 1-100\n"] = "エラー: --quality は1-100の範囲で指定\n";
    t["错误: 缺少尺寸参数\n"] = "エラー: サイズ引数がありません\n";
    t["错误: 无效尺寸规格: %s\n"] = "エラー: 無効なサイズ指定: %s\n";
    t["缩放: %s\n"] = "リサイズ: %s\n";
    t["错误: 无效角度: %s\n"] = "エラー: 無効な角度: %s\n";
    t["错误: 无效颜色(需 #RRGGBB): %s\n"] = "エラー: 無効な色（#RRGGBB が必要）: %s\n";
    t["错误: 旋转角度不能为0\n"] = "エラー: 回転角度は0にできません\n";
    t["旋转: %.2f° (背景 #%02X%02X%02X)\n"] = "回転: %.2f° (背景 #%02X%02X%02X)\n";
    t["声浪/声场设置"] = "音波/音場設定";
    t["错误: 无法加载 d3dcompiler（需 d3dcompiler_47.dll）\n"] = "エラー: d3dcompilerをロードできません（d3dcompiler_47.dllが必要）\n";
    t["生成 shader cache → %s\n"] = "シェーダーキャッシュ生成 → %s\n";
    t["完成: render %d, softbody %d, ripples %d  (合计 %d/%d, %.0f ms)\n"] = "完了: render %d, softbody %d, ripples %d  (合計 %d/%d, %.0f ms)\n";
    t["生成 GL shader cache (粒子系统) → %s\\gl\\\n"] = "GLシェーダーキャッシュ生成 (パーティクル) → %s\\gl\\\n";
    t["GL shader cache 完成: hits=%d misses=%d (%.0f ms)\n"] = "GLシェーダーキャッシュ完了: hits=%d misses=%d (%.0f ms)\n";
    t["GL shader cache 完成: hits=%d misses=%d\n"] = "GLシェーダーキャッシュ完了: hits=%d misses=%d\n";
    t["Atlas cache 已保存 → %s\n"] = "Atlasキャッシュ保存済 → %s\n";
    t["Worley cache 已保存 → %s\n"] = "Worleyキャッシュ保存済 → %s\n";
    t["Perlin cache 已保存 → %s\n"] = "Perlinキャッシュ保存済 → %s\n";
    t["Mesh cache 已保存 → %s\n"] = "メッシュキャッシュ保存済 → %s\n";
    t["GL shader cache WARNING: 粒子系统初始化失败\n"] = "GLシェーダーキャッシュ警告: パーティクルシステム初期化失敗\n";
    t["GL shader cache WARNING: imgl3wInit 失败\n"] = "GLシェーダーキャッシュ警告: imgl3wInit失敗\n";
    t["GL shader cache WARNING: 无法创建 GL 4.3 上下文\n"] = "GLシェーダーキャッシュ警告: GL 4.3コンテキスト作成できず\n";
    t["错误: 未指定输出目录, 也无法确定默认 shader_cache 目录\n"] = "エラー: 出力ディレクトリ未指定、既定shader_cacheディレクトリも特定不可\n";
    t["错误: glfwInit 失败\n"] = "エラー: glfwInit失敗\n";
    t["错误: 无法创建 GL 4.3 上下文\n"] = "エラー: GL 4.3コンテキスト作成できず\n";
    t["错误: imgl3wInit 失败\n"] = "エラー: imgl3wInit失敗\n";
    t["注册文件类型关联...\n"] = "ファイル形式関連付けを登録中...\n";
    t["文件类型关联完成\n"] = "ファイル形式関連付け完了\n";
    t["取消文件类型关联...\n"] = "ファイル形式関連付けを解除中...\n";
    t["(FCC)是灵动浏览图片、视频，聆听音乐的快捷软件。\n本软件需关联相关文件格式才能发挥最大作用，关联后你可以直接在文件管理器中快速用本软件打开图片、音乐、视频文件。"] = "(FCC) ist ein flinkes Programm zum Ansehen von Bildern und Videos und zum Musikhören.\nDateizuordnungen erschließen den vollen Funktionsumfang – danach öffnen Sie Bilder, Musik und Videos direkt im Explorer mit diesem Programm.";
    t["AV1扩展安装完成, 重启软件后硬解生效"] = "AV1-Erweiterung installiert. Nach Neustart wird die Hardware-Dekodierung aktiv";
    t["Esc: 同时绑定「关闭弹出窗口」和「退出程序」。有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"] = "Esc: gleichzeitig mit „Popup schließen“ und „Programm beenden“ belegt. Schließt ein offenes Popup, sonst wird das Programm beendet";
    t["不再提示"] = "Nicht mehr anzeigen";
    t["主题颜色"] = "Themenfarbe";
    t["保存fcp时动画帧序列(anim.webp)压缩质量\n100=最高质量最大体积"] = "Kompressionsqualität der Animationsbildsequenz (anim.avif) beim Speichern von fcp\n100 = beste Qualität, größte Datei";
    t["保存fcp时普通图层(avif/webp)压缩质量\n100=最高质量最大体积"] = "Kompressionsqualität normaler Ebenen (avif/webp) beim Speichern von fcp\n100 = beste Qualität, größte Datei";
    t["保存失败, 已保留编辑模式"] = "Speichern fehlgeschlagen, Bearbeitungsmodus beibehalten";
    t["元数据"] = "Metadaten";
    t["元数据已导入"] = "Metadaten importiert";
    t["全局压缩质量"] = "Globale Kompressionsqualität";
    t["全局插值"] = "Globale Interpolation";
    t["动画帧"] = "Animationsbild";
    t["非动画帧"] = "Nicht-Animationsbild";
    t["动画模式"] = "Animationsmodus";
    t["动画设置"] = "Animationseinstellungen";
    t["右键名称导出到文件"] = "Rechtsklick auf einen Namen zum Exportieren in eine Datei";
    t["右键绘制曲线: 线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] = "Rechtsklick-Zeichnen von Kurven: bei sichtbarem Drahtgitter zeichnet Rechtsziehen eine Bézier-Kurve (immer rechte Maustaste, nicht änderbar)";
    t["右键长按: 线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] = "Rechte Taste lange drücken: bei sichtbarem Drahtgitter schaltet langes Drücken die Anzeige um (immer rechte Maustaste, nicht änderbar)";
    t["名称"] = "Name";
    t["均衡器"] = "Equalizer";
    t["安装AV1扩展"] = "AV1-Erweiterung installieren";
    t["安装命令已执行, 窗口即将自动关闭…"] = "Installationsbefehl gestartet, das Fenster schließt automatisch…";
    t["导入文件"] = "Datei importieren";
    t["已选%zu个动画帧"] = "%zu Animationsbilder ausgewählt";
    t["帧元数据导入失败: 图层已删除"] = "Import der Bild-Metadaten fehlgeschlagen: Ebene gelöscht";
    t["帧元数据已导入"] = "Bild-Metadaten importiert";
    t["帧压缩质量"] = "Bild-Kompressionsqualität";
    t["帧时长(秒)"] = "Bilddauer (Sek.)";
    t["帮我安装"] = "Für mich installieren";
    t["所有帧的默认插值方式(帧自身可单独覆盖)"] = "Standard-Interpolation für alle Bilder (pro Bild überschreibbar)";
    t["打开为图层..."] = "Als Ebene öffnen...";
    t["插值(下一帧)"] = "Interpolation (nächstes Bild)";
    t["文件"] = "Datei";
    t["文本"] = "Text";
    t["无"] = "Keine";
    t["淡入"] = "Einblenden";
    t["无文件条目"] = "Keine Dateieinträge";
    t["无文本条目"] = "Keine Texteinträge";
    t["暂不安装"] = "Später";
    t["曲线拖拽时滚轮: 拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] = "Mausrad beim Ziehen einer Kurve: verändert die Kurvengröße (kontextabhängig ausgelöst, nicht änderbar)";
    t["未知曲目"] = "Unbekannter Titel";
    t["未选中动画帧图层"] = "Keine Animationsbildebene ausgewählt";
    t["本软件使用以下开源库：ImGui、GLFW、FreeType、nlohmann/json、mpv（LGPLv2.1+）。感谢开源社区的贡献。"] = "Diese Software nutzt folgende Open-Source-Bibliotheken: ImGui, GLFW, FreeType, nlohmann/json, mpv (LGPLv2.1+). Dank an die Open-Source-Community.";
    t["本软件按\"原样\"提供，不附带任何明示或暗示的担保。作者不对因使用本软件而产生的任何直接或间接损失承担责任。"] = "Diese Software wird \"wie besehen\" bereitgestellt, ohne ausdrückliche oder stillschweigende Garantie. Der Autor haftet nicht für direkte oder indirekte Schäden aus der Nutzung.";
    t["检测到显卡具备AV1硬件加速能力, 但系统未安装\"AV1 Video Extension\"组件, AVIF图片/fcp动画的硬件加速解码尚未激活(当前为软件解码, 动画加载较慢)。\n安装此微软官方免费组件后即可自动启用硬解, 大幅提速。"] = "Ihre GPU unterstützt AV1-Hardwarebeschleunigung, aber die Komponente \"AV1 Video Extension\" ist nicht installiert. Die Hardware-Dekodierung von AVIF-Bildern/fcp-Animationen ist inaktiv (derzeit Software-Dekodierung — Animationen laden langsamer).\nInstallieren Sie diese kostenlose offizielle Microsoft-Komponente, um die Hardware-Dekodierung automatisch zu aktivieren — deutlich schneller.";
    t["正在保存..."] = "Speichern...";
    t["正在通过 winget 安装 AV1 Video Extension…(约10-60秒)"] = "AV1 Video Extension wird über winget installiert… (ca. 10–60 Sek.)";
    t["添加文本"] = "Text hinzufügen";
    t["退出预览 (V)"] = "Vorschau verlassen (V)";
    t["预览 (V)"] = "Vorschau (V)";
    t["预览模式: 看图模式显示fcp图片/动画\n动画帧不叠加, 从选中动画帧起播\n按V键或点击图片退出"] = "Vorschaumodus: zeigt fcp-Bilder/Animationen im Betrachtermodus\nBilder werden nicht gestapelt; Wiedergabe ab dem gewählten Bild\nMit V oder Klick auf das Bild beenden";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频播放等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] = "Fan See See ist ein leistungsstarker Bildbetrachter mit Stoffphysik, Ganzbild-Stoffsimulation, Brise-Effekten, Videowiedergabe und weiteren fortgeschrittenen Funktionen. Basiert auf ImGui und DirectX 11 für ein flüssiges Erlebnis.";
    t["不支持的扩展名: "] = "サポートされていない拡張子: ";
    t["文件类型关联已取消\n"] = "ファイル形式関連付けを解除しました\n";
    t["关闭桌面背景模式...\n"] = "デスクトップ背景モードを終了中...\n";
    t["桌面背景模式已关闭\n"] = "デスクトップ背景モードを終了しました\n";
    t["粒子系统初始化: %s\n"] = "パーティクルシステム初期化: %s\n";
    t["详见 C:\\Tools\\fcc\\particle_shader_error.txt\n"] = "詳細は C:\\Tools\\fcc\\particle_shader_error.txt\n";
    t["烟花 90 帧 update/render: OK\n"] = "花火90フレーム update/render: OK\n";
    t["错误: %s\n"] = "エラー: %s\n";
    t["错误: --edit-fcp-test 需要指定 .fcc 动画文件\n"] = "エラー: --edit-fcp-test には.fccアニメーションファイルの指定が必要\n";
    t["错误: --convert 需要指定源图片路径\n"] = "エラー: --convert には変換元画像パスの指定が必要\n";
    t["错误: --always-clothes 不支持音乐文件: %s\n"] = "エラー: --always-clothes 音楽ファイルは未対応: %s\n";
    t["错误: --always-clothes 不支持视频文件: %s\n"] = "エラー: --always-clothes 動画ファイルは未対応: %s\n";
    t["错误: --always-clothes 不支持动图 GIF: %s\n"] = "エラー: --always-clothes GIFアニメは未対応: %s\n";
    t["MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n请在设置中启用MPV插件后重启程序。\n"] = "MPVプラグイン利用不可 (fcc_mpv_plugin.dll)、メディア再生不可: %s\n設定でMPVプラグインを有効化して再起動してください。\n";
    t["MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n"] = "MPVプラグイン利用不可 (fcc_mpv_plugin.dll)、メディア再生不可: %s\n";
    t["错误: --always-clothes 未找到可做全图布料的静止图 (已排除视频/音乐/GIF): %s\n"] = "エラー: --always-clothes 全面布料可能な静止画が見つかりません (動画/音楽/GIF除外): %s\n";
    t["错误: --always-clothes 当前项无法做全图布料\n"] = "エラー: --always-clothes 現在の項目は全面布料不可\n";
    t["错误: 源文件不存在: %s\n"] = "エラー: ソースファイルが存在しません: %s\n";
    t["错误: 不支持编码此格式（仅 PNG/JPEG/BMP/TGA/WebP/AVIF/FCP/CUR/ANI/XCUR）: %s\n"] = "エラー: この形式はエンコード未対応（PNG/JPEG/BMP/TGA/WebP/AVIF/FCP/CUR/ANI/XCURのみ）: %s\n";
    t["转换: %s → %s\n"] = "変換: %s → %s\n";
    t["错误: 解码失败: %s\n"] = "エラー: デコード失敗: %s\n";
    t["  解码完成: %d帧 %dx%d\n"] = "  デコード完了: %dフレーム %dx%d\n";
    t["错误: ANI 编码失败\n"] = "エラー: ANIエンコード失敗\n";
    t["错误: 无法创建文件\n"] = "エラー: ファイル作成不可\n";
    t["  编码完成: %s (%lld bytes, %d帧)\n"] = "  エンコード完了: %s (%lld bytes, %dフレーム)\n";
    t["警告: 动画帧提取失败，回退到单帧\n"] = "警告: アニメーションフレーム抽出失敗、単一フレームにフォールバック\n";
    t["错误: Animated WebP 编码失败: %s\n"] = "エラー: Animated WebPエンコード失敗: %s\n";
    t["  编码完成: %s (%lld bytes, %d帧动画)\n"] = "  エンコード完了: %s (%lld bytes, %dフレームアニメ)\n";
    t["  编码完成: %s (%lld bytes, %d帧AVIF序列)\n"] = "  エンコード完了: %s (%lld bytes, %dフレームAVIFシーケンス)\n";
    t["错误: AVIF 序列编码失败\n"] = "エラー: AVIFシーケンスエンコード失敗\n";
    t["错误: FCP动画无有效帧层: %s\n"] = "エラー: FCPアニメに有効なフレームレイヤーなし: %s\n";
    t["  FCP解码完成: %d帧 %dx%d (fps=%.2f)\n"] = "  FCPデコード完了: %dフレーム %dx%d (fps=%.2f)\n";
    t["  音轨: %zu条音频 → %zu Opus包 (%.2fs, %s)\n"] = "  音声: %zu個 → %zu Opusパケット (%.2fs, %s)\n";
    t["动画循环"] = "アニメループ";
    t["音轨截断"] = "音声切り詰め";
    t["  循环: 动画%.2fs 周期复用展开 → %.2fs (对齐音轨)\n"] = "  ループ: %.2fsアニメを繰り返し展開 → %.2fs (音声に合わせ)\n";
    t["错误: WebM 编码失败: %s\n"] = "エラー: WebMエンコード失敗: %s\n";
    t["警告: FCP解析失败或非动画, 回退通用路径\n"] = "警告: FCP解析失敗または非アニメ、汎用パスにフォールバック\n";
    t["  编码完成: %s (%lld bytes, %d帧%s, %s)\n"] = "  エンコード完了: %s (%lld bytes, %dフレーム%s, %s)\n";
    t["+Opus音轨"] = "+Opus音声";
    t["  编码完成: %s (%lld bytes, %d帧, %s)\n"] = "  エンコード完了: %s (%lld bytes, %dフレーム, %s)\n";
    t["错误: 解码失败: %s (pixels=%p w=%d h=%d)\n"] = "エラー: デコード失敗: %s (pixels=%p w=%d h=%d)\n";
    t["  解码完成: %dx%d\n"] = "  デコード完了: %dx%d\n";
    t["错误: %s: %s\n"] = "エラー: %s: %s\n";
    t["  编码完成: %s (%lld bytes)\n"] = "  エンコード完了: %s (%lld bytes)\n";

    // --- CLI self-test output (自测输出) ---
    t["0.12s后R=%d应≈帧1(%d)"] = "0.12s後R=%dはフレーム1(%d)≈であるべき";
    t["AV1硬件编码管线 (MF MFT + 自研AVIF muxer)"] = "AV1ハードウェアエンコードパイプライン (MF MFT + 自作AVIF muxer)";
    t["AV1硬件解码管线 (MF AV1 MFT)"] = "AV1ハードウェアデコードパイプライン (MF AV1 MFT)";
    t["AV双轨mux + audio track"] = "AVデュアルトラックmux + 音声トラック";
    t["AV双轨视频解码"] = "AVデュアルトラック動画デコード";
    t["Opus包数应30"] = "Opusパケット数は30であるべき";
    t["Opus包数应50"] = "Opusパケット数は50であるべき";
    t["[avif-selftest] hw-decode: %zu帧, avgDiff(硬解vs原图)=%.2f, soft=%s\n"] = "[avif-selftest] hw-decode: %zuフレーム, avgDiff(HW vs 元画像)=%.2f, soft=%s\n";
    t["[avif-selftest] hw-decode不可用, 跳过硬解用例(检测=%s)\n"] = "[avif-selftest] hw-decode利用不可, HWテストをスキップ(検出=%s)\n";
    t["[avif-selftest] hw-enc init不可用(%s), 软编回退路径生效\n"] = "[avif-selftest] hw-enc init利用不可(%s), ソフトエンコードフォールバック有効\n";
    t["[avif-selftest] hw-enc: %zu字节 → 软解%d帧 avgDiff=%.2f\n"] = "[avif-selftest] hw-enc: %zuバイト → ソフトデコード%dフレーム avgDiff=%.2f\n";
    t["[avif-selftest] hw-enc: 软解%zu帧(期望%d)\n"] = "[avif-selftest] hw-enc: ソフトデコード%zuフレーム(期待%d)\n";
    t["[avif-selftest] hw-encode不可用, 跳过硬编用例\n"] = "[avif-selftest] hw-encode利用不可, HWエンコードテストをスキップ\n";
    t["[avif-selftest] hw-enc容器: %zu字节, 软解失败: %s\n"] = "[avif-selftest] hw-encコンテナ: %zuバイト, ソフトデコード失敗: %s\n";
    t["[avif-selftest] hw: %zu帧(期望%d)\n"] = "[avif-selftest] hw: %zuフレーム(期待%d)\n";
    t["[webm-selftest] 编码: %zu字节 (%s)\n"] = "[webm-selftest] エンコード: %zuバイト (%s)\n";
    t["[webm-selftest] 音轨编码不可用: %s (跳过)\n"] = "[webm-selftest] 音声トラックエンコード利用不可: %s (スキップ)\n";
    t["[webm-selftest] 首帧: avgDiff=%.2f maxDiff=%d\n"] = "[webm-selftest] 先頭フレーム: avgDiff=%.2f maxDiff=%d\n";
    t["decodeAnimatedFrames(.fcc) 全帧导入"] = "decodeAnimatedFrames(.fcc) 全フレーム取り込み";
    t["decodeAnimatedFrames(.fcc)帧数≠3"] = "decodeAnimatedFrames(.fcc) フレーム数≠3";
    t["editor WebM循环('*'音频→帧序列循环5帧)"] = "editor WebMループ('*'音声→フレーム列を5フレームにループ)";
    t["editor WebM端到端(帧级音频→A_OPUS音轨)"] = "editor WebMエンドツーエンド(フレーム音声→A_OPUSトラック)";
    t["hasAudioMetadata()==false (音频条目丢失)"] = "hasAudioMetadata()==false (音声エントリ消失)";
    t["hasAudioTrack false (帧级音频未进webm)"] = "hasAudioTrack false (フレーム音声がwebmに入っていない)";
    t["hw encode pipeline (环境无AV1 MFT能力, 已回退软编)"] = "hw encode pipeline (AV1 MFT能力なし, ソフトにフォールバック)";
    t["libavif无法解码自研muxer容器"] = "libavifが自作muxerコンテナをデコードできない";
    t["metadata.json(.fcc.json)内容不符"] = "metadata.json(.fcc.json)内容不一致";
    t["multires anim frames (画布化序列保存+往返)"] = "multires anim frames (キャンバス化シーケンス保存+往復)";
    t["muxer循环复用展开(3帧0.6s→1.0s=5帧, 只编码3帧)"] = "muxerループ再利用展開(3フレーム0.6s→1.0s=5フレーム, 3フレームのみエンコード)";
    t["saveFcpFile false (帧尺寸≠画布被拒)"] = "saveFcpFile false (フレームサイズ≠キャンバスで拒否)";
    t["saveFcpFile(带元数据) false"] = "saveFcpFile(メタデータ付き) false";
    t["saveFcpFile(带帧级元数据) false"] = "saveFcpFile(フレーム級メタデータ付き) false";
    t["saveFcpFile(无anim) false"] = "saveFcpFile(animなし) false";
    t["保存文件读取失败"] = "保存ファイル読み込み失敗";
    t["元数据条目name/type/data不一致"] = "メタデータエントリname/type/data不一致";
    t["动画帧层属性/单独编码错误"] = "アニメフレームレイヤー属性/単独エンコードエラー";
    t["动画序列编码失败"] = "アニメーションシーケンスエンコード失敗";
    t["包数不符(应50)"] = "パケット数不一致(50であるべき)";
    t["合成R=%d 期望≈%d"] = "合成R=%d 期待≈%d";
    t["子集0.15s后R=%d应≈帧2(%d)"] = "サブセット0.15s後R=%dはフレーム2(%d)≈であるべき";
    t["子集帧数%d≠2"] = "サブセットフレーム数%d≠2";
    t["子集循环未回帧0"] = "サブセットループがフレーム0に戻らない";
    t["尺寸/帧数不符"] = "サイズ/フレーム数不一致";
    t["尺寸不符"] = "サイズ不一致";
    t["帧内容不符"] = "フレーム内容不一致";
    t["帧层数/属性/src序列引用不符"] = "フレームレイヤー数/属性/srcシーケンス参照不一致";
    t["帧数%d≠%d"] = "フレーム数%d≠%d";
    t["帧数不符"] = "フレーム数不一致";
    t["帧数应5(复用展开)"] = "フレーム数は5であるべき(再利用展開)";
    t["帧数应5(循环扩展)"] = "フレーム数は5であるべき(ループ拡張)";
    t["帧时长不符"] = "フレーム長不一致";
    t["帧级元数据分发/往返不一致"] = "フレーム級メタデータ分配/往復不一致";
    t["应判定为动画"] = "アニメーションと判定されるべき";
    t["往返帧数不符"] = "往復フレーム数不一致";
    t["总长应=动画0.6s(截断)"] = "総長はアニメ0.6sであるべき(切り詰め)";
    t["总长应=音轨1.0s"] = "総長は音声1.0sであるべき";
    t["总长应=音轨1.0s(循环)"] = "総長は音声1.0sであるべき(ループ)";
    t["插值R=%d 期望≈%.1f"] = "補間R=%d 期待≈%.1f";
    t["无元数据fcp应加载成功且items为空"] = "メタデータなしfcpはロード成功かつitems空であるべき";
    t["混音器循环+帧级重触发"] = "ミキサーループ+フレーム級再トリガー";
    t["混音器循环模式('*'音轨1.0s为准)"] = "ミキサーループモード('*'音声1.0s基準)";
    t["混音器截断模式(音频1.0s→0.6s截断)"] = "ミキサー切り詰めモード(音声1.0s→0.6sに切り詰め)";
    t["画布尺寸错误"] = "キャンバスサイズ誤り";
    t["硬编往返平均漂移>=12"] = "HWエンコード往復平均ドリフト>=12";
    t["硬解像素漂移过大"] = "HWデコードのピクセルドリフト過大";
    t["硬解帧数不符"] = "HWデコードフレーム数不一致";
    t["自研muxer输出非AVIF(ftyp校验失败)"] = "自作muxer出力がAVIFでない(ftyp検証失敗)";
    t["视频轨尺寸/帧数不符"] = "動画トラックサイズ/フレーム数不一致";
    t["视频轨解码异常"] = "動画トラックデコード異常";
    t["解码帧数不符"] = "デコードフレーム数不一致";
    t["读取失败"] = "読み込み失敗";
    t["起播帧R=%d≠帧2(%d)"] = "開始フレームR=%d≠フレーム2(%d)";
    t["造测试fcp失败"] = "テストfcp作成失敗";
    t["静态合成R=%d应≈首帧(%d)"] = "静的合成R=%dは先頭フレーム(%d)≈であるべき";
    t["非动画fcp误判为动画"] = "非アニメfcpをアニメと誤判定";
    t["首帧像素(%d,%d,%d)≠帧0"] = "先頭フレームピクセル(%d,%d,%d)≠フレーム0";
  }
  {
    LanguageData &ld = m_languages["fr_FR"];
    ld.code = "fr_FR";
    ld.name = "Français";
    auto &t = ld.translations;
    t["已保存"] = "Enregistré";
    t["输入文字"] = "Saisir le texte";
    t["预设"] = "Préréglage";
    t["字体"] = "Police";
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
    t["保存到文件元数据"] = "Enregistrer dans les métadonnées";
    t["已保存到文件元数据"] = "Enregistré dans les métadonnées";
    t["保存失败"] = "Échec de l'enregistrement";
    t["已添加圆形"] = "Cercle ajouté";
    t["已添加曲线"] = "Courbe ajoutée";
    t["已添加矩形线框"] = "Cadre rectangulaire ajouté";
    t["左键画线框"] = "Glisser-gauche dessine une bordure";
    t["矩形线框"] = "Cadre rectangulaire";
    t["矩形线框 ( Ctrl )"] = "Cadre rectangulaire ( Ctrl )";
    t["曲线精度"] = "Précision de la courbe";
    t["开启后绘制矩形线框(4角直线边框)\n也可按住Ctrl键临时强制矩形线框"] = "Dessiner un cadre rectangulaire (4 angles droits)\nMaintenir Ctrl pour forcer temporairement le mode rectangle";
    // Panneau de paramètres physiques
    t["物理参数"] = "Paramètres physiques";
    t["全图物理参数"] = "Paramètres physiques globaux";
    t["当前图片"] = "Image actuelle";
    t["重置为全局默认"] = "Réinitialiser aux valeurs globales";
    t["清除本图参数"] = "Effacer les paramètres de cette image";
    t["右键交互"] = "Interaction clic droit";
    // 线框独立物理参数窗口
    t["线框物理参数"] = "Physique de courbe";
    t["局部物体属性"] = "Propriétés objet local";
    t["局部物体参数"] = "Paramètres objet local";
    t["物体属性"] = "Type d'objet";
    t["物体属性-地面"] = "Sol";
    t["物体属性-水面"] = "Eau";
    t["物体属性-天空"] = "Ciel";
    t["物体属性-静物"] = "Accessoire";
    t["物体属性-布料"] = "Tissu";
    t["物体属性-挂饰"] = "Ornement";
    t["物体属性-人脸"] = "Visage";
    t["物体属性-树林"] = "Forêt";
    t["物体属性-草地"] = "Herbe";
    t["透视效果"] = "Perspective";
    t["0=俯视; 1=立看水平面, 底角20°等腰三角(下大上小且扁)"] =
        "0=vue dessus; 1=plan d'eau, triangle 20° (proche grand, loin plat)";
    t["线框"] = "Courbe";
    t["启用独立物理参数"] = "Activer physique indépendante";
    t["质量系数"] = "Facteur de masse";
    t["阻尼"] = "Amortissement";
    t["距离刚度"] = "Rigidité distance";
    t["清除"] = "Effacer";
    t["未启用独立参数，使用全局/本图设置"] = "Paramètres indépendants désactivés, utilisation des paramètres globaux/image";
    t["无图片可保存"] = "Aucune image à enregistrer";
    t["解码失败"] = "Échec du décodage";
    t["速退模式: 关"] = "Résident: Activé";
    t["速退模式：鼠标离图即退出"] = "Sortie rapide : sortie au départ de la souris";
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
    t["平移/旋转/缩放(M)"] = "Transform(M)";
    t["顺时针旋转90°"] = "Rotation horaire 90°";
    t["逆时针旋转90°"] = "Rotation anti-horaire 90°";
    t["顺时针旋转1°"] = "Rotation horaire 1°";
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
    t["速退模式"] = "Mode résident";
    t["关闭速退模式"] = "Quitter le mode résident";
    t["退出物体编辑"] = "Quitter l'édition objet";
    t["局部物体编辑"] = "Édition objet local";
    t["物理模拟"] = "Simulation physique";
    t["特效编辑"] = "Édition effets";
    t["退出特效编辑"] = "Quitter l'édition effets";
    t["粒子系统编辑"] = "Édition effets";
    t["退出粒子编辑"] = "Quitter l'édition effets";
    t["编辑图片"] = "Éditer l'image";
    t["打开..."] = "Ouvrir...";
    t["右键画线框"] = "Clic droit pour dessiner";
    t["已添加椭圆"] = "Ellipse ajoutée";
    t["视频截帧"] = "Capture d'image vidéo";
    t["Windows桌面背景"] = "Fond d'écran Windows";
    t["克隆"] = "Cloner";
    t["适应"] = "Ajuster";
    t["拉伸"] = "Étirer";
    t["已设为 Windows 桌面背景"] = "Défini comme fond d'écran Windows";
    t["已取消 Windows 桌面背景"] = "Fond d'écran Windows annulé";
    t["设为桌面背景失败"] = "Échec de la définition du fond d'écran";
    t["无法设为桌面背景"] = "Impossible de définir comme fond d'écran";
    t["留空=用户图片目录"] = "Vide = dossier Images utilisateur";
    t["浏览..."] = "Parcourir...";
    t["复制文件"] = "Copier le fichier";
    t["格式转换"] = "Convertir le format";
    t["ON"] = "Oui";
    t["OFF"] = "Non";
    t["OK"] = "OK";
    t["FAIL"] = "Échec";
    t["删除文件"] = "Supprimer le fichier";
    t["移入回收站"] = "Déplacer vers la corbeille";
    t["已复制"] = "Copié";
    t["已删除"] = "Supprimé";
    t["设置"] = "Paramètres";
    t["添加"] = "Ajouter";
    t["删除"] = "Supprimer";
    t["按键中..."] = "Appuyez...";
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
    t["Esc: 同时绑定「关闭弹出窗口」和「退出程序」。"
       "有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"] =
        "Esc: Double liaison 'Fermer popup' et 'Quitter'. "
        "Ferme le popup s'il y en a un, sinon quitte";
    t["关闭弹出窗口（设置/物理参数/粒子面板）"] =
        "Fermer popup (paramètres/physique/particules)";
    t["阴影开关"] = "Ombre";
    t["预加载数量"] = "Préchargement";
    t["内嵌图片起始宽度"] = "Largeur image intégrée";
    t["风吹吹默认显示宽度"] = "Largeur d'affichage FCC";
    t["布料开关"] = "Physique locale";
    t["重力加速度"] = "Gravité";
    t["物理帧率"] = "FPS physique";
    t["鼠标更新频率"] = "FPS souris";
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
    t["全图布料开关"] = "Dynamique";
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
    t["声浪系统"] = "Système d'onde sonore";
    t["声浪基础力度"] = "Force de base sonore";
    t["声浪力度系数"] = "Coefficient de force sonore";
    t["声浪持续时间"] = "Durée d'onde sonore";
    t["声浪波纹波长"] = "Longueur d'onde d'ondulation sonore";
    t["声浪波纹频率"] = "Fréquence d'ondulation sonore";
    t["律动力度倍率"] = "Mult. force de groove";

    t["重低音力度倍率"] = "Mult. force de basses";
    t["全图气动倍率"] = "Mult. entraînement air global";
    t["声浪效果"] = "Effet d'onde sonore";
    t["声浪##airwave"] = "Onde sonore##airwave";
    t["全图气动"] = "Entraînement air global";
    t["恢复默认"] = "Réinitialiser";
    t["力度系数"] = "Coefficient de force";
    t["持续时间"] = "Durée";
    t["波纹波长"] = "Longueur d'onde d'ondulation";
    t["方向"] = "Direction";
    t["低音能量"] = "Énergie basses";
    t["声浪力度"] = "Force d'onde sonore";
    t["综合强度"] = "Intensité globale";
    t["律动"] = "Groove";
    t["重低音"] = "Explosion de basses";
    t["声浪监控面板"] = "Panneau de surveillance d'onde sonore";
    t["声浪方向"] = "Direction d'onde sonore";
    t["力度方向"] = "Direction de force";
    t["气动方向"] = "Direction aéro";
    t["律动力度"] = "Force de groove";

    t["重低音力度"] = "Force de basses";
    t["波纹频率"] = "Fréquence d'ondulation";
    t["已加载插件"] = "Plugins chargés";
    t["  无"] = "  Aucun";
    t["设置改变即时生效，Esc关闭"] = "Changements immédiats, Esc pour fermer";
    // Keybind — Settings category
    t["打开/关闭设置界面"] = "Ouvrir/fermer les paramètres";
    t["打开/关闭键鼠设置界面"] = "Ouvrir/fermer les paramètres clavier/souris";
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
    t["默认速退模式"] = "Mode résident par défaut";
    t["默认滚轮模式"] = "Mode molette par défaut";
    t["最大帧率(200=不限)"] = "FPS max(200=illimité)";
    t["鼠标隐藏延迟(秒,最大=不隐藏)"] = "Délai masquage souris(s,max=jamais)";
    t["小图跳过阈值"] = "Seuil img petite";
    t["右键长按判定(秒)"] = "Maintien clic droit(s)";
    t["贝塞尔控制点数"] = "Points Bézier";
    t["控制点半径"] = "Rayon poignée";
    t["速退长按(秒)"] = "Maintien résident(s)";
    t["长按上限(秒)"] = "Maintien max(s)";
    t["贝塞尔曲线"] = "Courbe de Bézier";
    t["恢复默认"] = "Restaurer par défaut";
    t["关于"] = "À propos";
    t["关于 风吹吹"] = "À propos de FCC";
    t["软件简介"] = "Aperçu";
    t["主要特性"] = "Fonctionnalités";
    t["版权声明"] = "Droits d'auteur";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频"
      "播放"
      "等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] =
        "Fan See See est une visionneuse d'images haute performance avec physique de "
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
    t["多语言界面（中/英/日/法/德/西）"] =
        "Interface multilingue (CN/EN/JP/FR/DE/ES)";
    t["插件系统，纯DLL第三方扩展"] =
        "Système de plugins, extensions DLL pures tierces";
    t["文件关联，支持图片和视频格式"] =
        "Association de fichiers, formats image et vidéo";
    t["版权所有 © 2024-2026 风吹吹 (Fan See See)。保留所有权利。"] =
        "Copyright © 2024-2026 Fan See See. Tous droits réservés.";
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
    t["顶置: 开"] = "Premier plan: Activé";
    t["顶置: 关"] = "Premier plan: Désactivé";
    // #1782 幻灯片模式（信息栏播放/暂停按钮）
    t["幻灯片: 开"] = "Diaporama: Activé";
    t["幻灯片: 关"] = "Diaporama: Désactivé";
    t["幻灯片"] = "Diaporama";
    t["幻灯片间隔(秒)"] = "Intervalle diaporama(s)";
    t["播放/暂停"] = "Lecture/Pause";
    // #7822 特效级别开关
    t["特效:无"] = "Effets : Aucun";
    t["特效:低"] = "Effets : Bas";
    t["特效:中"] = "Effets : Moyen";
    t["特效:高"] = "Effets : Haut";
    t["特效:自动"] = "Effets : Auto";
    t["无GPU: 特效不可用"] = "Pas de GPU : effets indisponibles";
    t["当前:高"] = "Actuel : Haut";
    t["当前:中"] = "Actuel : Moyen";
    t["当前:低"] = "Actuel : Bas";
    t["当前:无"] = "Actuel : Aucun";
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
    t["界面字体"] = "Police interface";
    t["界面字号"] = "Taille police interface";
    t["歌词颜色"] = "Couleur paroles";
    t["阴影颜色"] = "Couleur ombre";
    t["顺时针微调10度"] = "Affiner hor. 10°";
    t["顺时针旋转1度"] = "Rot. hor. 1°";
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
    t["导航到第一张图片"] = "Aller à la première image";
    t["导航到最后一张图片"] = "Aller à la dernière image";
    t["往前跳转列表的1/10"] = "Reculer de 1/10 de la liste";
    t["往后跳转列表的1/10"] = "Avancer de 1/10 de la liste";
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
    t["切换速退模式"] = "Toggle quick exit (S)";
    t["删除所有曲线"] = "Suppr. toutes courbes";
    t["鼠标在控制点上时开关局部物体参数"] = "Basculer paramètres objet local (sur point de contrôle)";
    t["打开/关闭全图物理参数"] = "Ouvrir/fermer paramètres physiques globaux";
    t["删除选中曲线"] = "Suppr. courbe (Shift+D)";
    t["删除曲线"] = "Supprimer courbe";
    t["删除控制点"] = "Supprimer point de contrôle";
    t["添加控制点"] = "Ajouter point de contrôle";
    t["自动匹配轮廓"] = "Ajuster au contour";
    t["已匹配轮廓"] = "Contour ajusté";
    t["图像像素不可用"] = "Pixels d'image indisponibles";
    t["自动匹配轮廓 #%d"] = "Ajustement contour #%d";
    t["粒度"] = "Granularité";
    t["匹配中..."] = "Correspondance...";
    t["色相权重"] = "Poids de teinte";
    t["饱和度权重"] = "Poids de saturation";
    t["明度权重"] = "Poids de valeur";
    t["色相差异计入轮廓判定的强度\n色相环距离对明暗变化稳定\n对症亮度相近但颜色不同的弱对比边界"] = "Intensité de la différence de teinte dans l'ajustement du contour\nLa distance sur le cercle chromatique est stable face aux changements de luminosité\nCible les contours à faible contraste (luminosité proche, couleur différente)";
    t["饱和度差异计入轮廓判定的强度\n区分浓色与淡色/灰白边界"] = "Intensité de la différence de saturation dans l'ajustement du contour\nDistingue les bords vifs/pâles et gris-blancs";
    t["明度(HSV的V)差异计入轮廓判定的强度\n与亮度容差互补的明暗维度"] = "Intensité de la différence de valeur (V de TSV) dans l'ajustement du contour\nDimension claire-sombre complémentaire à la tolérance";
    t["确认"] = "Confirmer";
    t["与种子点颜色的相似度阈值\n值越大匹配范围越广"] = "Seuil de similarité de couleur avec le point germe\nPlus haut = plage de correspondance plus large";
    t["匹配区域边缘柔化半径(像素)\n值越大轮廓越平滑"] = "Rayon d'adoucissement des bords de la zone (px)\nPlus haut = contour plus lisse";
    t["以原线框为基准中心缩放并在偏移位置匹配轮廓\n0.50=原样匹配\n减小=向内收缩匹配(0=收缩至消失)\n增大=向外扩张匹配(1=扩张至全图)"] = "Réduit/agrandit le cadre d'origine autour de son centre et adapte le contour à la position décalée\n0.50 = correspondance telle quelle\nRéduire = contraction vers l'intérieur (0 = jusqu'à disparaître)\nAugmenter = expansion vers l'extérieur (1 = jusqu'à l'image entière)";
    t["轮廓简化容差(像素)\n值越小控制点越多(细节丰富)\n值越大控制点越少(更平滑)"] = "Tolérance de simplification (px)\nBas = plus de points de contrôle (détail)\nHaut = moins de points (plus lisse)";
    t["匹配失败 — 调整容差或缩放参数"] = "Échec — ajustez la tolérance ou le zoom";
    t["应用"] = "Appliquer";
    t["恢复默认"] = "Défaut";
    t["编辑器"] = "Éditeur";
    t["看图"] = "Visionneuse";
    t["吸附"] = "accroché";
    t["控制点"] = "points";
    t["关闭"] = "Fermer";
    t["删除控制点(锚点)"] = "Supprimer point de contrôle (ancre)";
    t["添加控制点(锚点)"] = "Ajouter point de contrôle (ancre)";
    t["控制点已删除"] = "Point de contrôle supprimé";
    t["控制点已添加"] = "Point de contrôle ajouté";
    t["无可重做"] = "Rien à refaire";
    t["精度"] = "Précision";
    t["控制轮廓曲率精度\n值越小→控制点越多(细节丰富)\n值越大→控制点越少(更平滑)"] = "Précision de courbure du contour\nBas = plus de points (détail)\nHaut = moins de points (lisse)";
    t["剪切曲线"] = "Couper courbe";
    // renderer + video panel
    t[" [视频]"] = " [Vidéo]";
    t[" [动图]"] = " [GIF]";
    t["  音量:%d%%"] = "  Vol:%d%%";
    t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1fs (%d%%)";
    t["  速度:%.0f%%"] = "  Vitesse:%.0f%%";
    t["  EDSR:处理中..."] = "  EDSR:Traitement...";

    t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:速退  R:旋转  B:显隐  "
      "D:删除  Esc:退出"] =
        "Molette:Zoom  ←→:Navig  D:Courbe  G:Glisser  S:Résident  R:Rotation  "
        "B:Afficher  D:Suppr  Esc:Quitter";
    t["风吹吹 v1.0"] = "Fan See See v1.0";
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
    // 均衡器
    t["声道平衡"] = "Balance canaux";
    t["左"] = "G";
    t["右"] = "D";
    t["中"] = "C";
    t["关闭字幕"] = "Sous-titres Désactivés";
    t["多声道 5.1"] = "Multicanal 5.1";
    t["立体声 2.0"] = "Stéréo 2.0";
    t["立体声 2.0"] = "Stéréo 2.0";
    // 音乐封面选择
    t["风吹吹"] = "Fan See See";
    t["内嵌"] = "Intégré";
    t["外部"] = "Externe";
    t["加载..."] = "Charger...";
    // 歌词
    t["显示歌词"] = "Afficher paroles";
    t["隐藏歌词"] = "Masquer paroles";
    t["无歌词"] = "Pas de paroles";
    t["下载歌词"] = "Télécharger paroles";
    t["保存为内嵌歌词"] = "Enregistrer paroles intégrées";
    // Missing translations
    t["  未发现插件"] = "  Aucun plugin trouvé";
    t["交互与缩放"] = "Interaction et zoom";
    t["全图布料增强"] = "Boost tissu complet";
    t["全部"] = "Tout";
    t["自动"] = "Auto";
    t["启动时自动注册"] = "Enregistrer au démarrage";
    t["设置文件关联"] = "Configurer l'association de fichiers";
    t["(FCC)是灵动浏览图片、视频，聆听音乐的快捷软件。\n"
      "本软件需关联相关文件格式才能发挥最大作用，"
      "关联后你可以直接在文件管理器中快速用本软件打开图片、音乐、视频文件。"] =
        "(FCC) est une application agile pour parcourir images et vidéos et "
        "profiter de la musique. Associez les formats de fichiers concernés "
        "pour en tirer le meilleur — une fois associés, vous pourrez ouvrir "
        "rapidement vos fichiers image, musique et vidéo depuis l'Explorateur "
        "avec ce logiciel.";
    t["当前未加载媒体插件，仅可关联图片文件"] =
        "Plugin média non chargé ; seuls les fichiers image peuvent être associés";
    t["一键关联"] = "Tout associer";
    t["打开设置"] = "Ouvrir les paramètres";
    t["下次再说"] = "Plus tard";

    t["图片"] = "Image";
    t["多语言界面（中/英/日/法/德/西/繁）"] = "Interface multilingue (CN/EN/JP/FR/DE/ES/TW)";
    t["始终置顶"] = "Toujours au premier plan";
    t["已启用"] = "Activé";
    t["已禁用"] = "Désactivé";
    t["恢复默认##bezier"] = "Réinitialiser##bezier";
    t["恢复默认##cloth"] = "Réinitialiser##cloth";
    t["恢复默认##cloth_inter"] = "Réinitialiser##cloth_inter";
    t["恢复默认##display"] = "Réinitialiser##display";
    t["恢复默认##fullcloth"] = "Réinitialiser##fullcloth";
    t["恢复默认##fullcloth_inter"] = "Réinitialiser##fullcloth_inter";
    t["恢复默认##interaction"] = "Réinitialiser##interaction";
    t["恢复默认##media"] = "Réinitialiser##media";
    t["恢复默认##wind"] = "Réinitialiser##wind";
    t["等待物理就绪再显示首图"] = "Attendre la physique avant d'afficher la première image";
    t["视频截帧保存目录"] = "Répertoire de capture de frames vidéo";
    t["视频面板自动隐藏"] = "Masquer auto. le panneau vidéo";
    t["重启后生效"] = "Prend effet après redémarrage";
    t["音乐"] = "Musique";
    t["音乐模式禁止速退"] = "Sortie rapide désactivée en mode musique";
    t["音乐模式禁止滚轮切换"] = "Commutation par molette désactivée en mode musique";
    t["音乐视频"] = "Musique et vidéo";
    t["音乐面板自动隐藏"] = "Masquer auto. le panneau musique";
    // Keybind binding display names
    t["Ctrl+滚轮上"] = "Ctrl+Molette haut";
    t["Ctrl+滚轮下"] = "Ctrl+Molette bas";
    t["Shift+滚轮上"] = "Shift+Molette haut";
    t["Shift+滚轮下"] = "Shift+Molette bas";
    t["Alt+滚轮上"] = "Alt+Molette haut";
    t["Alt+滚轮下"] = "Alt+Molette bas";
    t["Alt+左键"] = "Alt+Clic gauche";
    t["Shift+右键"] = "Shift+Clic droit";
    t["F1 (固定)"] = "F1 (Fixe)";
    t["F10 (固定)"] = "F10 (Fixe)";
    // Keybind action descriptions & help texts
    t["切换全屏（同双击左键，三态循环）"] = "Basculer plein écran (double-clic gauche, cycle tri-état)";
    t["切换粒子效果面板"] = "Basculer le panneau d'effets de particules";
    t["切换性能面板"] = "Basculer le panneau de performances";
    t["性能面板"] = "Performances";
    t["帧率"] = "IPS";
    t["帧耗时"] = "Temps de frame";
    t["柔体后端"] = "Backend softbody";
    t["性能面板: 开"] = "Perf : ON";
    t["性能面板: 关"] = "Perf : OFF";
    t["快捷键可在键鼠设置中修改 (默认 Ctrl+P)"] =
        "Raccourci modifiable dans Réglages clavier/souris (défaut Ctrl+P)";
    t["线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] = "Glisser clic droit pour dessiner courbe Bézier si calque visible (fixe, non modifiable)";
    t["线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] = "Maintenir clic droit bascule la visibilité du calque (fixe, non modifiable)";
    t["拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] = "Molette redimensionne la courbe pendant le glissement (contextuel, non modifiable)";
    t["有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"] = "Ferme la fenêtre si ouverte, sinon quitte le programme";
    // Particle panel
    t["粒子效果"] = "Effets de particules";
    t["未命名"] = "Sans nom";
    t["未知预设"] = "Préréglage inconnu";
    t["未知"] = "Inconnu";
    t["自定义预设"] = "Préréglage personnalisé";
    t["自定义"] = "Personnalisé";
    t["暂无粒子配置"] = "Aucune configuration de particules";
    t["配置 %d: %s"] = "Config %d: %s";
    t["环境参数"] = "Paramètres d'environnement";
    t["风力"] = "Force du vent";
    t["风向"] = "Direction du vent";
    t["湍流"] = "Turbulence";
    t["最大粒子数"] = "Nombre max de particules";
    t["发射位置"] = "Position d'émission";
    t["全图"] = "Image entière";
    t["顶部"] = "Haut";
    t["底部"] = "Bas";
    t["逆风侧"] = "Côté au vent";
    t["固定位置"] = "Position fixe";
    t["位置模式"] = "Mode de position";
    t["位置X"] = "Position X";
    t["位置Y"] = "Position Y";
    t["粒子参数"] = "Paramètres de particules";
    t["默认"] = "Défaut";
    t["随机"] = "Aléatoire";
    t["变体1"] = "Variante1"; t["变体2"] = "Variante2"; t["变体3"] = "Variante3";
    t["变体4"] = "Variante4"; t["变体5"] = "Variante5"; t["变体6"] = "Variante6";
    t["变体7"] = "Variante7"; t["变体8"] = "Variante8"; t["变体9"] = "Variante9";
    t["变体10"] = "Variante10";
    t["模型分类"] = "Classe de modèle";
    t["发射形状"] = "Forme d'émission";
    t["质量"] = "Masse";
    t["风感度"] = "Sensibilité au vent";
    t["大小"] = "Taille";
    t["寿命(秒)"] = "Durée de vie(s)";
    t["发射率(/秒)"] = "Taux d'émission(/s)";
    t["音效音量"] = "Volume SFX";
    t["烟花升空/爆炸/碎裂音效总音量"] = "Volume maître des SFX de feu d'artifice";
    t["颜色"] = "Couleur";
    t["外部风力叠加"] = "Superposition du vent externe";
    t["微风系数"] = "Coefficient de brise";
    t["声浪系数"] = "Coefficient d'onde sonore";
    t["碰撞"] = "Collision";
    t["像素碰撞"] = "Collision par pixel";
    t["落叶"] = "Feuille"; t["花瓣"] = "Pétale"; t["蒲公英"] = "Pissenlit";
    t["纸片"] = "Papier"; t["火星"] = "Étincelle"; t["飞鸟"] = "Oiseau";
    t["雪花"] = "Flocon"; t["雨"] = "Pluie"; t["冰雹"] = "Grêle";
    t["闪电"] = "Éclair"; t["火焰"] = "Flamme"; t["蒸汽"] = "Vapeur";
    t["云雾"] = "Nuage"; t["蒸汽/云雾"] = "Nuage";
    t["烟雾"] = "Fumée"; t["烟花"] = "Feu d'artifice";
    t["水花"] = "Éclaboussure"; t["水波"] = "Ondulation";
    t["昆虫"] = "Insecte";
    t["标准"] = "Standard";
    // VFX panel labels
    t["特效参数"] = "Paramètres FX";
    t["雨痕长度"] = "Longueur traînée";
    t["水花强度"] = "Éclaboussure";
    t["蓬松度"] = "Moelleux";
    t["闪光"] = "Éclat";
    t["翻滚"] = "Tumbling";
    t["分叉"] = "Branches";
    t["火焰强度"] = "Intensité feu";
    t["热度"] = "Chaleur";
    t["云雾密度"] = "Densité nuage";
    t["柔软度"] = "Douceur";
    t["升腾"] = "Ascension";
    t["烟雾密度"] = "Densité fumée";
    t["升腾速度"] = "Vitesse d'ascension";
    t["扩散速度"] = "Vitesse d'expansion";
    t["暗度"] = "Obscurité";
    t["扩散"] = "Dispersion";
    t["强度"] = "Intensité";
    t["细节"] = "Détail";
    t["次级"] = "Secondaire";
    // Particle model variant names
    t["柳叶"] = "Saule";
    t["枫叶"] = "Érable";
    t["竹叶"] = "Bambou";
    t["梧桐叶"] = "Sycamore";
    t["常春藤"] = "Ivy";
    t["银杏叶"] = "Ginkgo";
    t["桑叶"] = "Mulberry";
    t["樱桃叶"] = "Cherry";
    t["橡树叶"] = "Oak";
    t["桦树叶"] = "Birch";
    t["玫瑰"] = "Rose";
    t["樱花"] = "Cerisier";
    t["桃花"] = "Pêcher";
    t["玉兰花"] = "Magnolia";
    t["茉莉花"] = "Jasmin";
    t["彼岸花"] = "SpiderLily";
    t["菊花"] = "Chrysanthemum";
    t["风信子"] = "Hyacinth";
    t["月见草"] = "EveningPrimrose";
    t["茶花"] = "Camellia";
    t["梅花"] = "PlumBlossom";
    t["腊梅"] = "Wintersweet";
    t["枝状晶"] = "Dendrite";
    t["扇形板"] = "SectorPlate";
    t["针柱晶"] = "Needle";
    t["星状板"] = "StellarPlate";
    t["卡通星"] = "CartoonStar";
    t["蓬松雪"] = "Fluffy";
    t["几何晶"] = "Geometric";
    t["符文晶"] = "RuneCrystal";
    t["螺旋冰"] = "SpiralIce";
    t["棱光莲"] = "PrismLotus";
    t["水蒸气01"] = "Steam01";
    t["水蒸气02"] = "Steam02";
    t["毒气01"] = "Toxic01";
    t["毒气02"] = "Toxic02";
    t["水汽白云"] = "VaporCloud";
    t["棉花白云"] = "CottonCloud";
    t["乌云01"] = "DarkCloud01";
    t["乌云02"] = "DarkCloud02";
    t["雾气01"] = "Mist01";
    t["雾气02"] = "Mist02";
    // Variantes fumée (v58)
    t["沸腾水汽"] = "Vapeur bouillante";
    t["温泉水汽"] = "Vapeur thermale";
    t["蒸汽熨斗"] = "Fer à vapeur";
    t["桑拿热雾"] = "Brume de sauna";
    t["温泉热雾"] = "Brume thermale";
    t["火山酸雾"] = "Fumée volcanique";
    t["炊烟袅袅"] = "Fumée de cheminée";
    t["浓密黑烟"] = "Fumée noire";
    t["香炉青烟"] = "Fumée d'encens";
    t["蜡烛余烟"] = "Fumée de bougie";
    // Variantes insectes
    t["闪蝶"] = "Morpho";
    t["凤蝶"] = "Papilion";
    t["粉蝶"] = "Piéride";
    t["斑蝶"] = "Monarque";
    t["蜜蜂"] = "Abeille";
    t["甲虫"] = "Scarabée";
    t["蜻蜓"] = "Libellule";
    t["豆娘"] = "Demoiselle";
    t["炫彩蝶"] = "Aile lumineuse";
    t["小精灵"] = "Pixie";
    // #7926 Variantes d'étincelles
    t["光点"] = "Point lumineux";
    t["星芒"] = "Étoile";
    t["十字光"] = "Croix";
    t["螺旋屑"] = "Spirale";
    t["六角星"] = "Étoile hexa";
    t["萤火虫"] = "Luciole";
    t["熔滴"] = "Goutte fondue";
    t["电弧"] = "Arc";
    t["流星"] = "Météore";
t["光斑"] = "Tache lumineuse";
    // #1679 Variantes d'oiseaux
    t["雀"] = "Moineau";
    t["燕"] = "Hirondelle";
    t["鹰"] = "Aigle";
    t["雁"] = "Oie";
    t["鹤"] = "Grue";
    t["鸽群"] = "Colombier";
    t["雀群"] = "Nuée de moineaux";
    t["雁阵"] = "V d'oies";
    t["海鸥"] = "Mouettes";
    t["火烈鸟"] = "Flamants";
    t["圆砾"] = "Round";
    t["扁盘"] = "Disk";
    t["六棱"] = "Hex";
    t["菱晶"] = "Diamond";
    t["粗砾"] = "Cluster";
    t["细霰"] = "Graupel";
    t["巨块"] = "Chunk";
    t["纺锤"] = "Spindle";
    t["切面"] = "Facet";
    t["双晶"] = "Twin";
    t["云地直闪"] = "CloudGround";
    t["分叉云地"] = "ForkedCG";
    t["云间横闪"] = "CloudCloud";
    t["珠闪"] = "Bead";
    t["面闪"] = "Sheet";
    t["紫电"] = "Purple";
    t["青电"] = "Cyan";
    t["球闪"] = "Ball";
    t["多回击"] = "MultiStroke";
    t["蛛网闪"] = "Spider";
    t["篝火"] = "Campfire";
    t["火炬"] = "Torch";
    t["炉火"] = "Furnace";
    t["野火"] = "Wildfire";
    t["烛火"] = "Candle";
    t["喷枪火焰"] = "Blowtorch";
    t["白热核"] = "WhiteHot";
    t["余烬"] = "Embers";
    t["喷射火舌"] = "Jet";
    t["喷射方向"] = "Direction du jet";
    t["火焰喷射方向; 12=向上. 根部沿此方向喷出, 尾部逐渐上飘 (喷枪火焰几乎不飘, 喷射火舌按强度维持方向)"] = "Direction du jet de flamme ; 12=haut. La base est éjectée dans cette direction, la queue s'élève progressivement (la flamme du chalumeau dérive à peine, le jet de flamme garde sa direction selon l'intensité)";
    t["地火丛"] = "Ground";
    t["金球绽放"] = "Sphère dorée";
    t["闪烁半球"] = "Hémisphère flash";
    t["盘旋喷泉"] = "Fontaine spirale";
    t["彩闪绽放"] = "Éclat coloré";
    t["大椰树"] = "Palmier";
    t["满天星"] = "Ciel étoilé";
    t["橙盘旋"] = "Spirale orange";
    t["盘龙升天"] = "Dragon ascendant";
    t["蓝球绽放"] = "Sphère bleue";
    t["黄闪半球"] = "Hémisphère jaune";
    // Particle panel extras (params/tooltips)
    t["烟花个数"] = "Nb. feux d'artifice";
    t["同时存在的烟花场数(升空至爆花消散); 爆星/曳尾不另占名额"] =
        "Spectacles simultanés (montée jusqu'à la fin de l'éclat); étoiles/traînées hors quota";
    t["视角(俯→仰)"] = "Vue (Haut→Ciel)";
    t["大小(随机上限)"] = "Taille (plafond aléatoire)";
    t["实际大小在 上限×30% ~ 上限 之间随机"] =
        "Taille réelle aléatoire entre 30% et 100% du plafond";
    t["爆星寿命系数(不影响crackle); 默认1"] =
        "Facteur de durée des étoiles (pas crackle); défaut 1";
    t["下落速度(px/s)"] = "Vitesse de chute (px/s)";
    t["不透明度"] = "Opacité";
    t["飞行速度"] = "Vitesse de vol";
    t["1=原速, 2=默认(×2), 最大10"] = "1=vitesse de base, 2=défaut (×2), max 10";
    t["分支概率"] = "Prob. de branche";
    t["Branching — 中点处分叉概率, 默认0.80"] =
        "Branching — proba. de fourche au milieu, défaut 0.80";
    t["递归深度"] = "Profondeur récursive";
    t["Detail — 中点位移递归层数, 默认7"] =
        "Detail — profondeur de déplacement du milieu, défaut 7";
    t["抖动幅度"] = "Amplitude de jitter";
    t["Displacement — 中点垂直偏移, 默认100"] =
        "Displacement — décalage vertical du milieu, défaut 100";
    t["线条粗细"] = "Épaisseur de trait";
    t["Thickness — 电弧线宽, 默认2"] = "Thickness — largeur d'arc, défaut 2";
    t["光晕颜色"] = "Couleur de lueur";
    t["Glow Color — 电弧光晕色; 主颜色用下方色相 (Core Color)"] =
        "Glow Color — lueur d'arc; teinte du cœur via Hue ci-dessous";
    t["主颜色"] = "Couleur principale";
    t["密度"] = "Densité";
    t["雨丝粗细"] = "Épaisseur des filets";
    t["水花大小"] = "Taille d'éclaboussure";
    t["水面远近"] = "Distance d'eau";
    t["折射幅度"] = "Réfraction";
    t["涟漪强度"] = "Force d'ondulation";
    t["晶透"] = "Clarté";
    t["晶面锐度"] = "Netteté des facettes";
    t["不规则度"] = "Irrégularité";
    t["爆点亮度"] = "Luminosité d'éclat";
    t["曳尾"] = "Traînée";
    t["余烬闪烁"] = "Scintillement de braise";
    t["体积"] = "Volume";
    t["变化速度"] = "Vitesse de changement";
    t["光照水平角度"] = "Azimut lumière";
    t["光照俯仰角度"] = "Inclinaison lumière";
    t["光照强度"] = "Intensité lumière";
    t["环境光系数"] = "Coef. ambiance";
    t["环境光=全图平均色×此系数, 0=暗, 0.8=默认, 1=亮"] =
        "Ambiance = couleur moyenne de l'image × ce coefficient; 0=sombre, 0.8=défaut, 1=clair";
    t["光源水平旋转 0-360°: 0°=左亮, 90°=上亮, 180°=右亮, 270°=下亮"] =
        "Rotation lumière 0-360°: 0°=gauche éclairé, 90°=haut, 180°=droite, 270°=bas";
    t["光照模式 0-360°: 0°=正面全亮, 90°=上方亮(方向光), 180°=逆光边缘亮, 270°=全暗"] =
        "Mode d'éclairage 0-360°: 0°=face entièrement éclairée, 90°=haut (directionnel), 180°=bords en contre-jour, 270°=sombre";
    t["0=纯环境光, 1=默认(方向光+环境光), 2=强方向光对比"] =
        "0=ambiance seule, 1=défaut (directionnel + ambiance), 2=fort contraste directionnel";
    t["自定义颜色"] = "Couleur personnalisée";
    t["关闭时使用粒子默认颜色. 随机模型时颜色始终忽略"] =
        "Désactivé = couleurs par défaut. Toujours ignoré en mode Aléatoire";
    t["法线贴图"] = "Normal map";
    t["星尘"] = "Poussière d'étoiles";
    t["各向异性"] = "Anisotropie";
    t["掠射角边缘散射光效. 关闭=无散射"] = "Diffusion au bord en incidence rasante. Désactivé = pas de diffusion";
    t["翅膀频率"] = "Fréq. battement";
    t["发光强度"] = "Lueur";
    t["鼠标吸引"] = "Attraction souris";
    t["翅膀扇动频率(Hz). 蝴蝶/仙子默认3, 甲虫20, 蜜蜂30"] =
        "Fréquence de battement (Hz). Papillon/Fée défaut 3, Scarabée 20, Abeille 30";
    t["昆虫自发光强度. 虚幻种类默认1.0, 其他种类默认0(设置后生效)"] =
        "Intensité émissive de l'insecte. Espèces fantastiques défaut 1.0, autres défaut 0 (actif une fois réglé)";
    t["正值吸引(昆虫绕鼠标飞行), 负值驱散. 绝对值=影响半径(图片半宽的倍数)"] =
        "Positif attire (les insectes tournent autour du curseur), négatif disperse. Valeur absolue = rayon d'influence (× demi-largeur d'image)";
    t["程序化生成的法线贴图, 影响高光和各向异性的方向性效果"] =
        "Normal map procédurale, affecte les reflets et la directionnalité anisotrope";
    t["随机同时种类"] = "Types aléatoires max";
    t["随机模型时, 画面上同时存在的烟花种类上限"] =
        "Nb. max de types de feux simultanés en mode Aléatoire";
    t["衰减速度"] = "Vitesse d'atténuation";
    t["越大消失越快; 0=永不衰减, 0.80=默认, 顶格≈1秒平复"] =
        "Plus haut = disparaît plus vite; 0=jamais, 0.80=défaut, max ≈1s";
    t["升腾速度: 烟柱上升快慢(0~10, 默认2); 扩散速度: 烟团放大快慢"] =
        "Ascension: vitesse de montée du panache (0-10, défaut 2); Dispersion: vitesse de grossissement du nuage";
    t["透视效果"] = "Perspective";
    t["0=俯视圆波; 1=全图透视, 波纹压扁为宽8×高1 (不限制区域/高度)"] =
        "0=cercles vue dessus; 1=perspective plein écran, ondulations 8×1 (sans limite de zone/hauteur)";
    t["波纹速度"] = "Vitesse des ondulations";
    t["波纹传播速度倍率; 1=标准速度, 越大扩散越快"] =
        "Vitesse de propagation; 1=standard, plus haut=plus rapide";
    t["全图水波不发射粒子; 在图上移动/点击产生水波"] =
        "Ondulations plein écran sans particules; bouger/cliquer sur l'image";
    t["在图上移动/点击鼠标产生水波"] = "Bouger/cliquer sur l'image pour créer des ondulations";
    t["内部平流: 0=冻结, 0.5=缓滚, 1.5=翻涌 (非粒子闪现)"] =
        "Advection interne: 0=figé, 0.5=lent, 1.5=tumulte (pas un clignotement de particules)";
    t["激活"] = "Activer";
    t["新增"] = "Ajouter";
    t["改名"] = "Renommer";
    t["保存为预设"] = "Enregistrer comme préréglage";


    // --- Missing translations added (auto-generated) ---
    t["  [编辑] %s | %s:%dx%d | %s:%zu"] = "  [Édition] %s | %s:%dx%d | %s:%zu";
    t["Ctrl+右键点击 — 魔术棒自动轮廓"] = "Ctrl+Clic droit — Baguette magique auto";
    t["Ctrl+左键点击 — 选择程序窗口"] = "Ctrl+Clic gauche — Sélectionner la fenêtre";
    t["ESC — 取消退出"] = "ESC — Annuler/Quitter";
    t["Enter — 复制到剪贴板"] = "Entrée — Copier vers le presse-papiers";
    t["FPS模式"] = "Mode FPS";
    t["Gamma"] = "Gamma";
    t["H — 开关帮助窗口"] = "H — Basculer l'aide";
    t["HDR"] = "HDR";
    t["不保存"] = "Ne pas enregistrer";
    t["亮度"] = "Luminosité";
    t["亮度/对比度"] = "Luminosité/Contraste";
    t["亮眼"] = "Éclat des yeux";
    t["作为蒙版"] = "Comme masque";
    t["使用前景色"] = "Utiliser couleur premier plan";
    t["保存"] = "Enregistrer";
    t["保存为内嵌封面"] = "Enregistrer comme pochette intégrée";
    t["保存为文件"] = "Enregistrer dans un fichier";
    t["保存完成"] = "Enregistrement terminé";
    t["保存确认##EdSaveDlg"] = "Confirmation##EdSaveDlg";
    t["安装"] = "Installer";
    t["点击安装"] = "Cliquer pour installer";
    t["安装选项"] = "Options d'installation";
    t["预生成缓存（加速首次启动）"] = "Prégénérer les caches (premier lancement plus rapide)";
    t["安装后预编译 HLSL/GL 着色器缓存与粒子贴图缓存"] = "Précompiler les caches de shaders HLSL/GL et de textures de particules après l'installation";
    t["关联媒体文件类型"] = "Associer les types de fichiers média";
    t["创建桌面快捷方式"] = "Créer un raccourci sur le bureau";
    t["注册截屏热键 Ctrl+Alt+X"] = "Enregistrer le raccourci de capture Ctrl+Alt+X";
    t["图片格式"] = "Formats d'image";
    t["视频格式"] = "Formats vidéo";
    t["音乐格式"] = "Formats musicaux";
    t["全不选"] = "Tout désélectionner";
    t["许可协议"] = "Contrat de licence";
    t["用户协议"] = "Contrat d'utilisation";
    t["同意并继续"] = "Accepter et continuer";
    t["退出"] = "Quitter";
    t["正在安装..."] = "Installation...";
    t["提取文件"] = "Extraction des fichiers";
    t["生成缓存"] = "Génération des caches";
    t["关联文件类型"] = "Association des types de fichiers";
    t["快捷方式与注册表"] = "Raccourcis et registre";
    t["安装完成！"] = "Installation terminée !";
    t["已成功安装到你的计算机。"] = "a été installé avec succès.";
    t["安装失败"] = "Échec de l'installation";
    t["安装选项###SelfInstWizard"] = "Options d'installation###SelfInstWizard";
    t["保持宽高比"] = "Conserver le ratio";
    t["全选"] = "Tout sélectionner";
    t["删除mask"] = "Supprimer le masque";
    t["删除全部线框"] = "Supprimer tous les cadres";
    t["删除图层"] = "Supprimer calque";
    t["删除线框"] = "Supprimer cadre";
    t["前景色"] = "Couleur premier plan";
    t["前景色选择器"] = "Sélecteur couleur premier plan";
    t["剪切"] = "Couper";
    t["剪切mask"] = "Couper le masque";
    t["剪切线框"] = "Couper cadre";
    t["半径"] = "Rayon";
    t["原图位置"] = "Position d'origine";
    t["反相"] = "Inverser";
    t["反相（Shift）"] = "Inverser (Shift)";
    t["反选"] = "Inverser";
    t["取消 (ESC)"] = "Annuler (ESC)";
    t["取色"] = "Pipette";
    t["取色器"] = "Pipette";
    t["取色器(I)"] = "Pipette (I)";
    t["另存为"] = "Enregistrer sous";
    t["另存为..."] = "Enregistrer sous...";
    t["可见"] = "Visible";
    t["右键功能"] = "Fonction clic droit";
    t["右键拖拽 — 画贝塞尔曲线线框"] = "Glisser droit — Dessiner cadre Bézier";
    t["合并"] = "Fusionner";
    t["向下合并"] = "Fusionner vers le bas";
    t["启用屏幕截屏全局热键"] = "Activer raccourci capture d'écran";
    t["喷枪"] = "Aérographe";
    t["噪点"] = "Bruit";
    t["噪点量"] = "Quantité de bruit";
    t["图层"] = "Calque";
    t["图层##EdRight"] = "Calques##EdRight";
    t["图层已锁定"] = "Calque verrouillé";
    t["圆形"] = "Rond";
    t["垂直翻转"] = "Miroir vertical";
    t["填充"] = "Remplir";
    t["复制"] = "Copier";
    t["复制到剪贴板 (Enter)"] = "Copier vers presse-papiers (Entrée)";
    t["复制图层"] = "Dupliquer calque";
    t["复制线框"] = "Copier cadre";
    t["复原"] = "Réinitialiser";
    t["套索"] = "Lasso";
    t["字号"] = "Taille de police";
    t["完成"] = "Terminé";
    t["容差"] = "Tolérance";
    t["宽度"] = "Largeur";
    t["对比度"] = "Contraste";
    t["局部物理参数"] = "Paramètres physique locale";
    t["屏幕截屏"] = "Capture d'écran";
    t["屏幕截屏全局热键"] = "Raccourci capture d'écran global";
    t["工具"] = "Outils";
    t["左键=前景色 右键=背景色"] = "Gauche=PP  Droit=AP";
    t["左键拖动=移动图层\n滚轮=缩放图层(以鼠标位置为中心)\n滑动条=旋转图层"] = "Glisser gauche=Déplacer calque\nMolette=Zoomer (centré curseur)\nGlisseur=Pivoter";
    t["左键拖拽 — 矩形线框"] = "Glisser gauche — Cadre rect.";
    t["左键移动/滚轮缩放"] = "Gauche déplacer/Molette zoom";
    t["左键移动/滚轮缩放/滑动条旋转"] = "Gauche dépl./Molette zoom/Glisser rot.";
    t["已剪切选区"] = "Sélection coupée";
    t["已取消 桌面背景"] = "Fond d'écran retiré";
    t["已复制到剪贴板"] = "Copié vers presse-papiers";
    t["已复制选区"] = "Sélection copiée";
    t["已粘贴"] = "Collé";
    t["已粘贴剪贴板图像"] = "Image presse-papiers collée";
    t["已设为 桌面背景"] = "Défini comme fond d'écran";
    t["帧"] = "Image";
    t["帧率上限180"] = "Limite FPS 180";
    t["平移"] = "Déplacer";
    t["平移(H)"] = "Déplacer (H)";
    t["开启: 擦除效果作用于所有图层(含原图)\n关闭: 仅擦除画笔图层, 不影响原图"] = "ON: Efface tous calques (incl. original)\nOFF: Seulement calque pinceau, sans modification original";
    t["开启或按住Shift键时, 画出的线框带反相属性(橙色显示)\n反相线框从mask区域中挖孔\n图层内正相和反相线框可嵌套"] = "Quand Shift maintenu, cadre a propriété inverse (orange)\nCadres inverses percent le masque\nCadres directs/inverses peuvent s'imbriquer";
    t["当前快捷键: Ctrl+Alt+X (默认)。按下热键启动屏幕截屏工具。"] = "Actuel: Ctrl+Alt+X (défaut). Appuyez pour capturer.";
    t["按下热键启动屏幕截屏工具。可自由组合修饰键和按键。"] = "Appuyez pour capturer. Touches modificatrices et touche librement combinables.";
    t["当前截屏热键"] = "Raccourci capture actuel";
    t["恢复"] = "Restaurer";
    t["打开系统编辑器"] = "Ouvrir éditeur système";
    t["换画笔"] = "Changer de pinceau";
    t["控制点左键拖拽 — 移动控制点"] = "Pt contrôle glisser gauche — Déplacer";
    t["搜索字体..."] = "Rechercher police...";
    t["撤销 (Ctrl+Z)"] = "Annuler (Ctrl+Z)";
    t["擦除原图像素"] = "Effacer pixels d'origine";
    t["放置的文字作为蒙版图层\n功能同线框蒙版, 可反选\n同类蒙版自动合并"] = "Texte placé devient calque masque\nIdentique au masque cadre, inversion possible\nMasques de même type fusionnent auto";
    t["文字"] = "Texte";
    t["文字蒙版合并"] = "Fusion masque texte";
    t["文字蒙版合并(反选)"] = "Fusion masque texte (inversé)";
    t["斜条"] = "Diagonal";
    t["旋转图层"] = "Pivoter le calque";
    t["无属性"] = "Pas de propriétés";
    t["无限制"] = "Illimité";
    t["明度"] = "Luminosité";
    t["是否保存对图片的修改？"] = "Enregistrer les modifications?";
    t["暗角"] = "Vignette";
    t["曝光"] = "Exposition";
    t["更改截屏热键键位"] = "Changer le raccourci capture";
    t["未锁定"] = "Déverrouillé";
    t["标注"] = "Annotation";
    t["标注工具"] = "Outil annotation";
    t["椭圆"] = "Ellipse";
    t["橡皮"] = "Gomme";
    t["橡皮擦"] = "Gomme";
    t["橡皮擦(E)"] = "Gomme (E)";
    t["橡皮擦mask"] = "Masque gomme";
    t["橡皮擦合并"] = "Fusion gomme";
    t["水平翻转"] = "Miroir horizontal";
    t["油漆桶"] = "Seau de remplissage";
    t["浏览"] = "Parcourir";
    t["添加图层"] = "Ajouter calque";
    t["渐变"] = "Dégradé";
    t["渐变(G)"] = "Dégradé (G)";
    t["滤镜"] = "Filtres";
    t["点击设为编辑图层"] = "Clic pour définir calque actif";
    t["松开取消 / 拖动重排序"] = "Relâcher = annuler / glisser = réordonner";
    t["画布"] = "Canevas";
    t["画布设置"] = "Paramètres du canevas";
    t["画布已应用: "] = "Canevas appliqué : ";
    t["画笔"] = "Pinceau";
    t["画笔(B)"] = "Pinceau (B)";
    t["白场"] = "Point blanc";
    t["直线"] = "Ligne";
    t["矩形"] = "Rectangle";
    t["硬度"] = "Dureté";
    t["磨皮"] = "Peau lisse";
    t["移动"] = "Déplacer";
    t["笔刷形状"] = "Forme du pinceau";
    t["笔迹"] = "Trait";
    t["箭头"] = "Flèche";
    t["类型"] = "Type";
    t["粉笔"] = "Craie";
    t["粘贴"] = "Coller";
    t["粘贴(剪贴板)"] = "Coller (presse-papiers)";
    t["粘贴线框"] = "Coller cadre";
    t["红润"] = "Rougeur";
    t["线框(Q)"] = "Cadre (Q)";
    t["线框内右键 — 菜单"] = "Cadre clic droit — Menu";
    t["线框内左键拖拽 — 移动线框"] = "Cadre glisser gauche — Déplacer cadre";
    t["线框内滚轮 — 缩放线框"] = "Cadre molette — Zoomer cadre";
    t["线框合并"] = "Fusion cadre";
    t["线框去重"] = "Supprimer les chevauchements";
    t["线框已合并"] = "Cadres fusionnés";
    t["线框已去重"] = "Chevauchements supprimés";
    t["无重叠线框"] = "Aucun cadre chevauchant";
    t["缩放原图"] = "Mettre original à l'échelle";
    t["缩放图层"] = "Mettre calque à l'échelle";
    t["缩放步进"] = "Pas de mise à l'échelle";
    t["美白"] = "Blanchiment";
    t["美颜"] = "Beauté";
    t["羽化"] = "Adoucir";
    t["背景"] = "Arrière-plan";
    t["背景色"] = "Couleur de fond";
    t["文字色"] = "Couleur du texte";
    t["强调色"] = "Couleur d'accent";
    t["背景色选择器"] = "Sélecteur couleur fond";
    t["自动合并"] = "Fusion auto";
    t["色彩平衡"] = "Équilibre des couleurs";
    t["色温"] = "Température";
    t["色相"] = "Teinte";
    t["色相/饱和度"] = "Teinte/Saturation";
    t["色调"] = "Teinte";
    t["色阶"] = "Niveaux";
    t["调光调色"] = "Lumière et couleur";
    t["起始色=前景色, 终止色=背景色"] = "Début=PP, Fin=AP";
    t["输入标注文字:"] = "Saisir annotation:";
    t["连续"] = "Continu";
    t["连续填充"] = "Remplissage continu";
    t["退出编辑器"] = "Quitter l'éditeur";
    t["选区"] = "Sélection";
    t["选择"] = "Sélectionner";
    t["选择按键:"] = "Sélectionner touche:";
    t["选择颜色"] = "Sélectionner couleur";
    t["透明度"] = "Opacité";
    t["锁定"] = "Verrouillé";
    t["锐化"] = "Netteté";
    t["锐化量"] = "Quantité de netteté";
    t["隐藏"] = "Masqué";
    t["预设画笔"] = "Brosses prédéfinies";
    t["饱和度"] = "Saturation";
    t["高光"] = "Hautes lumières";
    t["高度"] = "Hauteur";
    t["高斯模糊"] = "Flou gaussien";
    t["魔术棒"] = "Baguette magique";
    t["魔术棒(W)"] = "Baguette magique (W)";
    t["黑场"] = "Point noir";

    // --- Phase 2: showToast keys ---
    t["保存失败: "] = "Échec: ";
    t["保存失败（文件可能被占用）"] = "Échec (fichier peut-être utilisé)";
    t["封面已保存到文件"] = "Pochette enregistrée";
    t["已删除: "] = "Supprimé: ";
    t["已复制: "] = "Copié: ";
    t["无 .lrc 歌词文件，请先下载歌词"] = "Pas de .lrc, télécharger paroles d'abord";
    t["歌词已保存到文件"] = "Paroles enregistrées";
    t["正在保存内嵌封面..."] = "Sauvegarde pochette...";
    t["正在保存歌词..."] = "Sauvegarde paroles...";

    // --- Phase 2b: additional UI keys ---
    t["声浪"] = "Ondes";
    t["声场"] = "Champ sonore";
    t["径向"] = "Radial";
    t["线性"] = "Linéaire";
    t["角度"] = "Angle";

    // --- CLI output (非log命令行输出) ---
    t["CLI_HELP"] =
        "fcc %s (%s) — visionneuse d'images légère\n" "\n" "Utilisation :\n" "  fcc <chemin image|répertoire> [options]\n" "  fcc convert <entrée> <sortie> [--quality N]   Convertir le format (l'extension détermine le format, animations prises en charge)\n" "  fcc resize <entrée> <sortie> <WxH|N%%|Wx|xH>   Redimensionner (WxH=taille exacte N%%=pourcentage Wx/xH=un côté)\n" "  fcc rotate <entrée> <sortie> <angle> [--bg #RRGGBB]  Rotation (multiples de 90 sans perte / angle arbitraire)\n" "  fcc python <command>     Scripts Python / gestion pip\n" "\n" "Options :\n" "  --convert <sortie>      Conversion de format (sans UI), l'extension détermine le format\n" "  --quality <N>           Qualité JPEG/WebP 1-100 (défaut 95)\n" "  --gen-shader-cache [dir] Précompiler le cache HLSL natif (pour installation/build)\n" "  --gen-gl-shader-cache [dir] Précompiler le cache GL des shaders de particules (pour installation/build)\n" "  --shader_cache           Générer le cache dans .cache\\shader_cache à côté de l'exe\n" "  --installer <cible>      Générer un auto-installateur (fichiers ajoutés à l'exe, sans compression)\n" "  --associate_file_types[=ext1,ext2,...]  Associer les types de fichiers média puis quitter (sans argument = tous)\n" "  --unassociate_file_types Retirer toutes les associations de fichiers média puis quitter\n" "  --desktop-wallpaper-off  Désactiver le mode fond d'écran et restaurer le fond système, puis quitter (désinstalleur)\n" "  --shot <sortie.png>      Mode capture d'écran\n" "  --screenshot             Mode capture d'écran (raccourci global)\n" "  --auto-test              Test automatisé (rendu de particules d'insectes)\n" "  --test-all               Suite de tests complète\n" "  --log-positions          Journaliser les positions\n" "  --no-exit                Ne pas quitter automatiquement\n" "  --cpu                    Forcer le soft body CPU (sans limite FPS ; preuve en haut à gauche)\n" "  --always-clothes         Images fixes uniquement + tissu plein écran forcé ; jamais d'image plate avant que le tissu soit prêt\n" "  -h, --help               Afficher l'aide\n" "\n" "Formats pris en charge : PNG JPEG WebP BMP TIFF GIF TGA PCX AVIF WebM FCC CUR ANI XCUR ICO\n" "Cibles de conversion : PNG JPEG BMP TGA WebP AVIF WebM GIF FCC CUR ANI XCUR ICO\n";
    // --- CLI convert/resize/rotate subcommands (#1582) ---
    t["错误: 源文件不存在: %s\n"] = "Erreur : le fichier source n'existe pas : %s\n";
    t["错误: 不支持编码此格式（仅 %s）: %s\n"] = "Erreur : format de sortie non pris en charge (uniquement %s) : %s\n";
    t["转换: %s → %s\n"] = "Conversion : %s → %s\n";
    t["错误: 帧变换失败\n"] = "Erreur : échec de la transformation de l'image\n";
    t["  解码完成: %d帧 %dx%d\n"] = "  Décodé : %d images %dx%d\n";
    t["  解码完成: %dx%d → %dx%d\n"] = "  Décodé : %dx%d → %dx%d\n";
    t["  解码完成: %dx%d\n"] = "  Décodé : %dx%d\n";
    t["  编码完成: %s (%lld bytes, %d帧GIF动画)\n"] = "  Encodé : %s (%lld octets, animation GIF de %d images)\n";
    t["错误: 解码失败: %s\n"] = "Erreur : échec du décodage : %s\n";
    t["错误: 无法创建文件\n"] = "Erreur : impossible de créer le fichier\n";
    t["用法: fcc convert <输入> <输出> [--quality N]\n"] = "Usage : fcc convert <entrée> <sortie> [--quality N]\n";
    t["用法: fcc resize <输入> <输出> <WxH|N%%|Wx|xH>\n"] = "Usage : fcc resize <entrée> <sortie> <WxH|N%%|Wx|xH>\n";
    t["用法: fcc rotate <输入> <输出> <角度> [--bg #RRGGBB]\n"] = "Usage : fcc rotate <entrée> <sortie> <degrés> [--bg #RRGGBB]\n";
    t["错误: 参数不足\n"] = "Erreur : arguments insuffisants\n";
    t["错误: --quality 取值范围 1-100\n"] = "Erreur : --quality doit être entre 1 et 100\n";
    t["错误: 缺少尺寸参数\n"] = "Erreur : argument de taille manquant\n";
    t["错误: 无效尺寸规格: %s\n"] = "Erreur : spécification de taille invalide : %s\n";
    t["缩放: %s\n"] = "Redimensionnement : %s\n";
    t["错误: 无效角度: %s\n"] = "Erreur : angle invalide : %s\n";
    t["错误: 无效颜色(需 #RRGGBB): %s\n"] = "Erreur : couleur invalide (#RRGGBB requis) : %s\n";
    t["错误: 旋转角度不能为0\n"] = "Erreur : l'angle de rotation ne peut pas être 0\n";
    t["旋转: %.2f° (背景 #%02X%02X%02X)\n"] = "Rotation : %.2f° (fond #%02X%02X%02X)\n";
    t["声浪/声场设置"] = "Réglages onde sonore / champ sonore";
    t["错误: 无法加载 d3dcompiler（需 d3dcompiler_47.dll）\n"] = "Erreur : impossible de charger d3dcompiler (d3dcompiler_47.dll requis)\n";
    t["生成 shader cache → %s\n"] = "Génération du cache shader → %s\n";
    t["完成: render %d, softbody %d, ripples %d  (合计 %d/%d, %.0f ms)\n"] = "Terminé : render %d, softbody %d, ripples %d  (total %d/%d, %.0f ms)\n";
    t["生成 GL shader cache (粒子系统) → %s\\gl\\\n"] = "Génération du cache GL shader (particules) → %s\\gl\\\n";
    t["GL shader cache 完成: hits=%d misses=%d (%.0f ms)\n"] = "Cache GL shader terminé : hits=%d misses=%d (%.0f ms)\n";
    t["GL shader cache 完成: hits=%d misses=%d\n"] = "Cache GL shader terminé : hits=%d misses=%d\n";
    t["Atlas cache 已保存 → %s\n"] = "Cache Atlas enregistré → %s\n";
    t["Worley cache 已保存 → %s\n"] = "Cache Worley enregistré → %s\n";
    t["Perlin cache 已保存 → %s\n"] = "Cache Perlin enregistré → %s\n";
    t["Mesh cache 已保存 → %s\n"] = "Cache Mesh enregistré → %s\n";
    t["GL shader cache WARNING: 粒子系统初始化失败\n"] = "Cache GL shader ATTENTION : échec d'initialisation des particules\n";
    t["GL shader cache WARNING: imgl3wInit 失败\n"] = "Cache GL shader ATTENTION : échec imgl3wInit\n";
    t["GL shader cache WARNING: 无法创建 GL 4.3 上下文\n"] = "Cache GL shader ATTENTION : impossible de créer le contexte GL 4.3\n";
    t["错误: 未指定输出目录, 也无法确定默认 shader_cache 目录\n"] = "Erreur : aucun répertoire de sortie spécifié, répertoire shader_cache par défaut introuvable\n";
    t["错误: glfwInit 失败\n"] = "Erreur : échec glfwInit\n";
    t["错误: 无法创建 GL 4.3 上下文\n"] = "Erreur : impossible de créer le contexte GL 4.3\n";
    t["错误: imgl3wInit 失败\n"] = "Erreur : échec imgl3wInit\n";
    t["注册文件类型关联...\n"] = "Enregistrement des associations de fichiers...\n";
    t["文件类型关联完成\n"] = "Associations de fichiers enregistrées\n";
    t["取消文件类型关联...\n"] = "Suppression des associations de fichiers...\n";
    t["(FCC)是灵动浏览图片、视频，聆听音乐的快捷软件。\n本软件需关联相关文件格式才能发挥最大作用，关联后你可以直接在文件管理器中快速用本软件打开图片、音乐、视频文件。"] = "(FCC) est un logiciel agile pour parcourir images et vidéos et écouter de la musique.\nL'association des types de fichiers est nécessaire pour un usage optimal ; après association, ouvrez rapidement images, musiques et vidéos depuis l'Explorateur.";
    t["AV1扩展安装完成, 重启软件后硬解生效"] = "Extension AV1 installée. Redémarrez le logiciel pour activer le décodage matériel";
    t["Esc: 同时绑定「关闭弹出窗口」和「退出程序」。有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"] = "Échap : lié à la fois à « fermer la fenêtre contextuelle » et « quitter le programme ». Ferme la fenêtre si une est ouverte, sinon quitte le programme";
    t["不再提示"] = "Ne plus afficher";
    t["主题颜色"] = "Couleur du thème";
    t["保存fcp时动画帧序列(anim.webp)压缩质量\n100=最高质量最大体积"] = "Qualité de compression de la séquence d'images animées (anim.avif) à l'enregistrement fcp\n100 = meilleure qualité, taille maximale";
    t["保存fcp时普通图层(avif/webp)压缩质量\n100=最高质量最大体积"] = "Qualité de compression des calques normaux (avif/webp) à l'enregistrement fcp\n100 = meilleure qualité, taille maximale";
    t["保存失败, 已保留编辑模式"] = "Échec d'enregistrement, mode édition conservé";
    t["元数据"] = "Métadonnées";
    t["元数据已导入"] = "Métadonnées importées";
    t["全局压缩质量"] = "Qualité de compression globale";
    t["全局插值"] = "Interpolation globale";
    t["动画帧"] = "Image animée";
    t["非动画帧"] = "Image non animée";
    t["动画模式"] = "Mode animation";
    t["动画设置"] = "Réglages d'animation";
    t["右键名称导出到文件"] = "Clic droit sur un nom pour exporter vers un fichier";
    t["右键绘制曲线: 线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] = "Dessin de courbes au clic droit : quand le filaire est visible, glisser avec le bouton droit dessine une courbe de Bézier (toujours lié au bouton droit, non modifiable)";
    t["右键长按: 线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] = "Appui long clic droit : quand le filaire est visible, un appui long bascule son affichage (toujours lié au bouton droit, non modifiable)";
    t["名称"] = "Nom";
    t["均衡器"] = "Égaliseur";
    t["安装AV1扩展"] = "Installer l'extension AV1";
    t["安装命令已执行, 窗口即将自动关闭…"] = "Commande d'installation lancée, la fenêtre se fermera automatiquement…";
    t["导入文件"] = "Importer un fichier";
    t["已选%zu个动画帧"] = "%zu images animées sélectionnées";
    t["帧元数据导入失败: 图层已删除"] = "Échec d'import des métadonnées d'image : calque supprimé";
    t["帧元数据已导入"] = "Métadonnées d'image importées";
    t["帧压缩质量"] = "Qualité de compression d'image";
    t["帧时长(秒)"] = "Durée d'image (s)";
    t["帮我安装"] = "Installer pour moi";
    t["所有帧的默认插值方式(帧自身可单独覆盖)"] = "Interpolation par défaut pour toutes les images (chaque image peut être remplacée)";
    t["打开为图层..."] = "Ouvrir comme calque...";
    t["插值(下一帧)"] = "Interpolation (image suivante)";
    t["文件"] = "Fichier";
    t["文本"] = "Texte";
    t["无"] = "Aucun";
    t["淡入"] = "Fondu entrant";
    t["无文件条目"] = "Aucune entrée de fichier";
    t["无文本条目"] = "Aucune entrée de texte";
    t["暂不安装"] = "Pas maintenant";
    t["曲线拖拽时滚轮: 拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] = "Molette pendant le déplacement d'une courbe : la molette met la courbe à l'échelle (déclenché par contexte, non modifiable)";
    t["未知曲目"] = "Piste inconnue";
    t["未选中动画帧图层"] = "Aucun calque d'image animée sélectionné";
    t["本软件使用以下开源库：ImGui、GLFW、FreeType、nlohmann/json、mpv（LGPLv2.1+）。感谢开源社区的贡献。"] = "Ce logiciel utilise les bibliothèques open source suivantes : ImGui, GLFW, FreeType, nlohmann/json, mpv (LGPLv2.1+). Merci à la communauté open source.";
    t["本软件按\"原样\"提供，不附带任何明示或暗示的担保。作者不对因使用本软件而产生的任何直接或间接损失承担责任。"] = "Ce logiciel est fourni \"tel quel\", sans garantie expresse ou implicite. L'auteur n'est pas responsable des pertes directes ou indirectes résultant de son utilisation.";
    t["检测到显卡具备AV1硬件加速能力, 但系统未安装\"AV1 Video Extension\"组件, AVIF图片/fcp动画的硬件加速解码尚未激活(当前为软件解码, 动画加载较慢)。\n安装此微软官方免费组件后即可自动启用硬解, 大幅提速。"] = "Votre GPU prend en charge l'accélération AV1, mais le composant \"AV1 Video Extension\" n'est pas installé. Le décodage matériel des images AVIF/animations fcp est inactif (actuellement décodage logiciel — chargement plus lent).\nInstallez ce composant officiel gratuit de Microsoft pour activer automatiquement le décodage matériel, bien plus rapide.";
    t["正在保存..."] = "Enregistrement...";
    t["正在通过 winget 安装 AV1 Video Extension…(约10-60秒)"] = "Installation de AV1 Video Extension via winget… (10–60 s environ)";
    t["添加文本"] = "Ajouter du texte";
    t["退出预览 (V)"] = "Quitter l'aperçu (V)";
    t["预览 (V)"] = "Aperçu (V)";
    t["预览模式: 看图模式显示fcp图片/动画\n动画帧不叠加, 从选中动画帧起播\n按V键或点击图片退出"] = "Mode aperçu : affiche les images/animations fcp en mode visionneuse\nPas d'empilement des images ; lecture depuis l'image sélectionnée\nQuitter avec V ou un clic sur l'image";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频播放等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] = "Fan See See est une visionneuse d'images haute performance prenant en charge la physique du tissu, la simulation du tissu sur toute l'image, les effets de brise, la lecture vidéo et d'autres fonctions avancées. Basée sur ImGui et DirectX 11 pour une expérience fluide.";
    t["不支持的扩展名: "] = "Extension non prise en charge : ";
    t["文件类型关联已取消\n"] = "Associations de fichiers supprimées\n";
    t["关闭桌面背景模式...\n"] = "Désactivation du mode fond d'écran...\n";
    t["桌面背景模式已关闭\n"] = "Mode fond d'écran désactivé\n";
    t["粒子系统初始化: %s\n"] = "Initialisation particules : %s\n";
    t["详见 C:\\Tools\\fcc\\particle_shader_error.txt\n"] = "Voir C:\\Tools\\fcc\\particle_shader_error.txt\n";
    t["烟花 90 帧 update/render: OK\n"] = "Feux d'artifice 90 images update/render : OK\n";
    t["错误: %s\n"] = "Erreur : %s\n";
    t["错误: --edit-fcp-test 需要指定 .fcc 动画文件\n"] = "Erreur : --edit-fcp-test requiert un fichier animation .fcc\n";
    t["错误: --convert 需要指定源图片路径\n"] = "Erreur : --convert requiert un chemin d'image source\n";
    t["错误: --always-clothes 不支持音乐文件: %s\n"] = "Erreur : --always-clothes ne prend pas en charge les fichiers musicaux : %s\n";
    t["错误: --always-clothes 不支持视频文件: %s\n"] = "Erreur : --always-clothes ne prend pas en charge les fichiers vidéo : %s\n";
    t["错误: --always-clothes 不支持动图 GIF: %s\n"] = "Erreur : --always-clothes ne prend pas en charge les GIF animés : %s\n";
    t["MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n请在设置中启用MPV插件后重启程序。\n"] = "Plugin MPV indisponible (fcc_mpv_plugin.dll), lecture impossible : %s\nActivez le plugin MPV dans les paramètres puis redémarrez.\n";
    t["MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n"] = "Plugin MPV indisponible (fcc_mpv_plugin.dll), lecture impossible : %s\n";
    t["错误: --always-clothes 未找到可做全图布料的静止图 (已排除视频/音乐/GIF): %s\n"] = "Erreur : --always-clothes : aucune image fixe éligible pour le tissu plein écran (vidéo/musique/GIF exclus) : %s\n";
    t["错误: --always-clothes 当前项无法做全图布料\n"] = "Erreur : --always-clothes : l'élément actuel n'est pas éligible pour le tissu plein écran\n";
    t["错误: 源文件不存在: %s\n"] = "Erreur : le fichier source n'existe pas : %s\n";
    t["错误: 不支持编码此格式（仅 PNG/JPEG/BMP/TGA/WebP/AVIF/FCP/CUR/ANI/XCUR）: %s\n"] = "Erreur : format de sortie non pris en charge (uniquement PNG/JPEG/BMP/TGA/WebP/AVIF/FCP/CUR/ANI/XCUR) : %s\n";
    t["转换: %s → %s\n"] = "Conversion : %s → %s\n";
    t["错误: 解码失败: %s\n"] = "Erreur : échec du décodage : %s\n";
    t["  解码完成: %d帧 %dx%d\n"] = "  Décodé : %d images %dx%d\n";
    t["错误: ANI 编码失败\n"] = "Erreur : échec d'encodage ANI\n";
    t["错误: 无法创建文件\n"] = "Erreur : impossible de créer le fichier\n";
    t["  编码完成: %s (%lld bytes, %d帧)\n"] = "  Encodé : %s (%lld octets, %d images)\n";
    t["警告: 动画帧提取失败，回退到单帧\n"] = "Attention : échec d'extraction des images animées, retour à une seule image\n";
    t["错误: Animated WebP 编码失败: %s\n"] = "Erreur : échec d'encodage WebP animé : %s\n";
    t["  编码完成: %s (%lld bytes, %d帧动画)\n"] = "  Encodé : %s (%lld octets, animation %d images)\n";
    t["  编码完成: %s (%lld bytes, %d帧AVIF序列)\n"] = "  Encodé : %s (%lld octets, séquence AVIF %d images)\n";
    t["错误: AVIF 序列编码失败\n"] = "Erreur : échec d'encodage de séquence AVIF\n";
    t["错误: FCP动画无有效帧层: %s\n"] = "Erreur : l'animation FCP n'a aucune couche d'images valide : %s\n";
    t["  FCP解码完成: %d帧 %dx%d (fps=%.2f)\n"] = "  FCP décodé : %d images %dx%d (fps=%.2f)\n";
    t["  音轨: %zu条音频 → %zu Opus包 (%.2fs, %s)\n"] = "  Audio : %zu clips → %zu paquets Opus (%.2fs, %s)\n";
    t["动画循环"] = "animation bouclée";
    t["音轨截断"] = "audio tronqué";
    t["  循环: 动画%.2fs 周期复用展开 → %.2fs (对齐音轨)\n"] = "  Boucle : animation %.2fs répliquée → %.2fs (alignée sur l'audio)\n";
    t["错误: WebM 编码失败: %s\n"] = "Erreur : échec d'encodage WebM : %s\n";
    t["警告: FCP解析失败或非动画, 回退通用路径\n"] = "Attention : échec d'analyse FCP ou non animé, retour au chemin générique\n";
    t["  编码完成: %s (%lld bytes, %d帧%s, %s)\n"] = "  Encodé : %s (%lld octets, %d images%s, %s)\n";
    t["+Opus音轨"] = "+audio Opus";
    t["  编码完成: %s (%lld bytes, %d帧, %s)\n"] = "  Encodé : %s (%lld octets, %d images, %s)\n";
    t["错误: 解码失败: %s (pixels=%p w=%d h=%d)\n"] = "Erreur : échec du décodage : %s (pixels=%p w=%d h=%d)\n";
    t["  解码完成: %dx%d\n"] = "  Décodé : %dx%d\n";
    t["错误: %s: %s\n"] = "Erreur : %s : %s\n";
    t["  编码完成: %s (%lld bytes)\n"] = "  Encodé : %s (%lld octets)\n";

    // --- CLI self-test output (自测输出) ---
    t["0.12s后R=%d应≈帧1(%d)"] = "R=%d après 0.12s devrait ≈ image1(%d)";
    t["AV1硬件编码管线 (MF MFT + 自研AVIF muxer)"] = "Pipeline d'encodage matériel AV1 (MF MFT + muxer AVIF maison)";
    t["AV1硬件解码管线 (MF AV1 MFT)"] = "Pipeline de décodage matériel AV1 (MF AV1 MFT)";
    t["AV双轨mux + audio track"] = "Mux AV double piste + piste audio";
    t["AV双轨视频解码"] = "Décodage vidéo AV double piste";
    t["Opus包数应30"] = "Le nombre de paquets Opus devrait être 30";
    t["Opus包数应50"] = "Le nombre de paquets Opus devrait être 50";
    t["[avif-selftest] hw-decode: %zu帧, avgDiff(硬解vs原图)=%.2f, soft=%s\n"] = "[avif-selftest] hw-decode : %zu images, avgDiff(matériel vs original)=%.2f, soft=%s\n";
    t["[avif-selftest] hw-decode不可用, 跳过硬解用例(检测=%s)\n"] = "[avif-selftest] hw-decode indisponible, test matériel ignoré (détecté=%s)\n";
    t["[avif-selftest] hw-enc init不可用(%s), 软编回退路径生效\n"] = "[avif-selftest] init hw-enc indisponible (%s), repli sur encodage logiciel\n";
    t["[avif-selftest] hw-enc: %zu字节 → 软解%d帧 avgDiff=%.2f\n"] = "[avif-selftest] hw-enc : %zu octets → %d images décodées logiciel avgDiff=%.2f\n";
    t["[avif-selftest] hw-enc: 软解%zu帧(期望%d)\n"] = "[avif-selftest] hw-enc : %zu images décodées logiciel (attendu %d)\n";
    t["[avif-selftest] hw-encode不可用, 跳过硬编用例\n"] = "[avif-selftest] hw-encode indisponible, test d'encodage matériel ignoré\n";
    t["[avif-selftest] hw-enc容器: %zu字节, 软解失败: %s\n"] = "[avif-selftest] conteneur hw-enc : %zu octets, échec décodage logiciel : %s\n";
    t["[avif-selftest] hw: %zu帧(期望%d)\n"] = "[avif-selftest] hw : %zu images (attendu %d)\n";
    t["[webm-selftest] 编码: %zu字节 (%s)\n"] = "[webm-selftest] encodé : %zu octets (%s)\n";
    t["[webm-selftest] 音轨编码不可用: %s (跳过)\n"] = "[webm-selftest] encodage piste audio indisponible : %s (ignoré)\n";
    t["[webm-selftest] 首帧: avgDiff=%.2f maxDiff=%d\n"] = "[webm-selftest] première image : avgDiff=%.2f maxDiff=%d\n";
    t["decodeAnimatedFrames(.fcc) 全帧导入"] = "decodeAnimatedFrames(.fcc) toutes images importées";
    t["decodeAnimatedFrames(.fcc)帧数≠3"] = "decodeAnimatedFrames(.fcc) nombre d'images ≠ 3";
    t["editor WebM循环('*'音频→帧序列循环5帧)"] = "editor WebM boucle (audio '*' → séquence d'images bouclée à 5)";
    t["editor WebM端到端(帧级音频→A_OPUS音轨)"] = "editor WebM bout en bout (audio par image → piste A_OPUS)";
    t["hasAudioMetadata()==false (音频条目丢失)"] = "hasAudioMetadata()==false (entrée audio perdue)";
    t["hasAudioTrack false (帧级音频未进webm)"] = "hasAudioTrack false (audio par image absent du webm)";
    t["hw encode pipeline (环境无AV1 MFT能力, 已回退软编)"] = "pipeline d'encodage matériel (pas de capacité AV1 MFT, repli logiciel)";
    t["libavif无法解码自研muxer容器"] = "libavif ne peut pas décoder le conteneur du muxer maison";
    t["metadata.json(.fcc.json)内容不符"] = "metadata.json(.fcc.json) contenu non conforme";
    t["multires anim frames (画布化序列保存+往返)"] = "images anim multirésolution (sérialisation canevas + aller-retour)";
    t["muxer循环复用展开(3帧0.6s→1.0s=5帧, 只编码3帧)"] = "muxer boucle par réplication (3 images 0.6s→1.0s=5, seules 3 encodées)";
    t["saveFcpFile false (帧尺寸≠画布被拒)"] = "saveFcpFile false (taille image ≠ canevas rejeté)";
    t["saveFcpFile(带元数据) false"] = "saveFcpFile(avec métadonnées) false";
    t["saveFcpFile(带帧级元数据) false"] = "saveFcpFile(avec métadonnées d'image) false";
    t["saveFcpFile(无anim) false"] = "saveFcpFile(sans anim) false";
    t["保存文件读取失败"] = "échec de lecture du fichier enregistré";
    t["元数据条目name/type/data不一致"] = "entrées de métadonnées name/type/data non conformes";
    t["动画帧层属性/单独编码错误"] = "erreur attributs de couche d'image animée / encodage autonome";
    t["动画序列编码失败"] = "échec d'encodage de la séquence animée";
    t["包数不符(应50)"] = "nombre de paquets non conforme (devrait être 50)";
    t["合成R=%d 期望≈%d"] = "composé R=%d attendu ≈%d";
    t["子集0.15s后R=%d应≈帧2(%d)"] = "sous-ensemble R=%d après 0.15s devrait ≈ image2(%d)";
    t["子集帧数%d≠2"] = "nombre d'images du sous-ensemble %d ≠ 2";
    t["子集循环未回帧0"] = "la boucle du sous-ensemble n'est pas revenue à l'image 0";
    t["尺寸/帧数不符"] = "taille/nombre d'images non conformes";
    t["尺寸不符"] = "taille non conforme";
    t["帧内容不符"] = "contenu d'image non conforme";
    t["帧层数/属性/src序列引用不符"] = "nombre de couches/attributs/réfs séquence src non conformes";
    t["帧数%d≠%d"] = "nombre d'images %d ≠ %d";
    t["帧数不符"] = "nombre d'images non conforme";
    t["帧数应5(复用展开)"] = "nombre d'images devrait être 5 (réplication boucle)";
    t["帧数应5(循环扩展)"] = "nombre d'images devrait être 5 (extension boucle)";
    t["帧时长不符"] = "durée d'image non conforme";
    t["帧级元数据分发/往返不一致"] = "distribution/aller-retour des métadonnées d'image incohérent";
    t["应判定为动画"] = "devrait être détecté comme animé";
    t["往返帧数不符"] = "nombre d'images de l'aller-retour non conforme";
    t["总长应=动画0.6s(截断)"] = "longueur totale devrait = animation 0.6s (tronquée)";
    t["总长应=音轨1.0s"] = "longueur totale devrait = audio 1.0s";
    t["总长应=音轨1.0s(循环)"] = "longueur totale devrait = audio 1.0s (boucle)";
    t["插值R=%d 期望≈%.1f"] = "interpolé R=%d attendu ≈%.1f";
    t["无元数据fcp应加载成功且items为空"] = "fcp sans métadonnées devrait se charger avec items vide";
    t["混音器循环+帧级重触发"] = "boucle du mixeur + re-déclenchement par image";
    t["混音器循环模式('*'音轨1.0s为准)"] = "mode boucle du mixeur (audio '*' 1.0s comme référence)";
    t["混音器截断模式(音频1.0s→0.6s截断)"] = "mode troncature du mixeur (audio 1.0s→0.6s tronqué)";
    t["画布尺寸错误"] = "taille de canevas erronée";
    t["硬编往返平均漂移>=12"] = "dérive moyenne de l'aller-retour matériel >= 12";
    t["硬解像素漂移过大"] = "dérive de pixels du décodage matériel trop grande";
    t["硬解帧数不符"] = "nombre d'images du décodage matériel non conforme";
    t["自研muxer输出非AVIF(ftyp校验失败)"] = "la sortie du muxer maison n'est pas AVIF (échec vérif ftyp)";
    t["视频轨尺寸/帧数不符"] = "taille/nombre d'images de la piste vidéo non conformes";
    t["视频轨解码异常"] = "erreur de décodage de la piste vidéo";
    t["解码帧数不符"] = "nombre d'images décodées non conforme";
    t["读取失败"] = "échec de lecture";
    t["起播帧R=%d≠帧2(%d)"] = "image de départ R=%d ≠ image2(%d)";
    t["造测试fcp失败"] = "échec de création du fcp de test";
    t["静态合成R=%d应≈首帧(%d)"] = "composé statique R=%d devrait ≈ première image(%d)";
    t["非动画fcp误判为动画"] = "fcp non animé détecté à tort comme animé";
    t["首帧像素(%d,%d,%d)≠帧0"] = "pixel de première image (%d,%d,%d) ≠ image0";
  }

  // ---- Deutsch (de_DE) ----
  {
    LanguageData &ld = m_languages["de_DE"];
    ld.code = "de_DE";
    ld.name = "Deutsch";
    auto &t = ld.translations;
    t["已保存"] = "Gespeichert";
    t["输入文字"] = "Text eingeben";
    t["预设"] = "Voreinstellung";
    t["字体"] = "Schriftart";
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
    t["保存到文件元数据"] = "In Dateimetadaten speichern";
    t["已保存到文件元数据"] = "In Dateimetadaten gespeichert";
    t["保存失败"] = "Speichern fehlgeschlagen";
    t["已添加圆形"] = "Kreis hinzugefügt";
    t["已添加曲线"] = "Kurve hinzugefügt";
    t["已添加矩形线框"] = "Rechteckrahmen hinzugefügt";
    t["左键画线框"] = "Links ziehen zum Rahmen zeichnen";
    t["矩形线框"] = "Rechteckrahmen";
    t["矩形线框 ( Ctrl )"] = "Rechteckrahmen ( Ctrl )";
    t["曲线精度"] = "Kurvengenauigkeit";
    t["开启后绘制矩形线框(4角直线边框)\n也可按住Ctrl键临时强制矩形线框"] = "Rechteckrahmen zeichnen (4-Eck-Geraden)\nStrg halten für temporären Rechteckmodus";
    // Physik-Parameter Panel
    t["物理参数"] = "Physikparameter";
    t["全图物理参数"] = "Globale Physikparameter";
    t["当前图片"] = "Aktuelles Bild";
    t["重置为全局默认"] = "Auf globale Standardwerte zurücksetzen";
    t["清除本图参数"] = "Bildspezifische Parameter löschen";
    t["右键交互"] = "Rechtsklick-Interaktion";
    // 线框独立物理参数窗口
    t["线框物理参数"] = "Kurvenphysik";
    t["局部物体属性"] = "Lokale Objekteigenschaften";
    t["局部物体参数"] = "Lokale Objektparameter";
    t["物体属性"] = "Objektart";
    t["物体属性-地面"] = "Boden";
    t["物体属性-水面"] = "Wasser";
    t["物体属性-天空"] = "Himmel";
    t["物体属性-静物"] = "Requisite";
    t["物体属性-布料"] = "Stoff";
    t["物体属性-挂饰"] = "Schmuck";
    t["物体属性-人脸"] = "Gesicht";
    t["物体属性-树林"] = "Wald";
    t["物体属性-草地"] = "Gras";
    t["透视效果"] = "Perspektive";
    t["0=俯视; 1=立看水平面, 底角20°等腰三角(下大上小且扁)"] =
        "0=Draufsicht; 1=Wasserfläche, 20°-Dreieck (nah groß, fern flach)";
    t["线框"] = "Kurve";
    t["启用独立物理参数"] = "Unabhängige Physik aktivieren";
    t["质量系数"] = "Massenfaktor";
    t["阻尼"] = "Dämpfung";
    t["距离刚度"] = "Abstandssteifigkeit";
    t["清除"] = "Löschen";
    t["未启用独立参数，使用全局/本图设置"] = "Unabhängige Parameter deaktiviert, globale/bildspezifische Einstellungen verwendet";
    t["无图片可保存"] = "Kein Bild zu speichern";
    t["解码失败"] = "Dekodierung fehlgeschlagen";
    t["速退模式: 关"] = "Quick Exit: Off";
    t["速退模式：鼠标离图即退出"] = "Schnell-Beenden: Beenden beim Verlassen der Maus";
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
    t["平移/旋转/缩放(M)"] = "Transform(M)";
    t["顺时针旋转90°"] = "Im Uhrzeigersinn 90°";
    t["逆时针旋转90°"] = "Gegen Uhrzeiger 90°";
    t["顺时针旋转1°"] = "Im Uhrzeigersinn 1°";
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
    t["速退模式"] = "Quick Exit Mode";
    t["关闭速退模式"] = "Quick Exit Mode beenden";
    t["退出物体编辑"] = "Objektbearbeitung beenden";
    t["局部物体编辑"] = "Lokale Objektbearbeitung";
    t["物理模拟"] = "Physiksimulation";
    t["特效编辑"] = "Effekt-Bearbeitung";
    t["退出特效编辑"] = "Effekt-Bearbeitung beenden";
    t["粒子系统编辑"] = "Effekt-Bearbeitung";
    t["退出粒子编辑"] = "Effekt-Bearbeitung beenden";
    t["编辑图片"] = "Bild bearbeiten";
    t["打开..."] = "Öffnen...";
    t["右键画线框"] = "Rechtsklick zum Zeichnen";
    t["已添加椭圆"] = "Ellipse hinzugefügt";
    t["视频截帧"] = "Videobild speichern";
    t["Windows桌面背景"] = "Windows-Desktophintergrund";
    t["克隆"] = "Klonen";
    t["适应"] = "Anpassen";
    t["拉伸"] = "Strecken";
    t["已设为 Windows 桌面背景"] = "Als Windows-Desktophintergrund festgelegt";
    t["已取消 Windows 桌面背景"] = "Windows-Desktophintergrund entfernt";
    t["设为桌面背景失败"] = "Desktophintergrund konnte nicht festgelegt werden";
    t["无法设为桌面背景"] = "Kann nicht als Desktophintergrund festgelegt werden";
    t["留空=用户图片目录"] = "Leer = Benutzer-Bilderordner";
    t["浏览..."] = "Durchsuchen...";
    t["复制文件"] = "Datei kopieren";
    t["格式转换"] = "Format konvertieren";
    t["ON"] = "An";
    t["OFF"] = "Aus";
    t["OK"] = "OK";
    t["FAIL"] = "Fehler";
    t["删除文件"] = "Datei löschen";
    t["移入回收站"] = "In den Papierkorb verschieben";
    t["已复制"] = "Kopiert";
    t["已删除"] = "Gelöscht";
    t["设置"] = "Einstellungen";
    t["添加"] = "Hinzufügen";
    t["删除"] = "Entfernen";
    t["按键中..."] = "Taste drücken...";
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
    t["Esc: 同时绑定「关闭弹出窗口」和「退出程序」。"
       "有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"] =
        "Esc: Doppelbindung 'Popup schließen' und 'Beenden'. "
        "Schließt Popup falls offen, sonst beenden";
    t["关闭弹出窗口（设置/物理参数/粒子面板）"] =
        "Popup schließen (Einstellungen/Physik/Partikel)";
    t["阴影开关"] = "Schatten";
    t["预加载数量"] = "Vorladen";
    t["内嵌图片起始宽度"] = "Eingebettete Bildbreite";
    t["风吹吹默认显示宽度"] = "FCC-Anzeigebreite";
    t["布料开关"] = "Lokale Physik";
    t["重力加速度"] = "Schwerkraft";
    t["物理帧率"] = "Physik FPS";
    t["鼠标更新频率"] = "Maus-FPS";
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
    t["全图布料开关"] = "Dynamisch";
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
    t["声浪系统"] = "Schallwellensystem";
    t["声浪力度系数"] = "Schallwellen-Kraftkoeffizient";
    t["声浪基础力度"] = "Schallwellen-Basiskraft";
    t["声浪持续时间"] = "Schallwellendauer";
    t["声浪波纹波长"] = "Schallwellen-Ripple-Wellenlänge";
    t["声浪波纹频率"] = "Schallwellen-Ripple-Frequenz";
    t["律动力度倍率"] = "Groove-Kraftmultiplikator";

    t["重低音力度倍率"] = "Bass-Kraftmultiplikator";
    t["全图气动倍率"] = "Vollbild-Luftantrieb-Multiplikator";
    t["声浪效果"] = "Schallwellen-Effekt";
    t["声浪##airwave"] = "Schallwelle##airwave";
    t["全图气动"] = "Vollbild-Luftantrieb";
    t["恢复默认"] = "Auf Standard zurücksetzen";
    t["力度系数"] = "Kraftkoeffizient";
    t["持续时间"] = "Dauer";
    t["波纹波长"] = "Ripple-Wellenlänge";
    t["方向"] = "Richtung";
    t["低音能量"] = "Bass-Energie";
    t["声浪力度"] = "Schallwellenkraft";
    t["综合强度"] = "Gesamtintensität";
    t["律动"] = "Groove";
    t["重低音"] = "Bass-Ausbruch";
    t["声浪监控面板"] = "Schallwellen-Monitor-Panel";
    t["声浪方向"] = "Schallwellen-Richtung";
    t["力度方向"] = "Kraftrichtung";
    t["气动方向"] = "Luftantriebsrichtung";
    t["律动力度"] = "Groove-Kraft";

    t["重低音力度"] = "Bass-Kraft";
    t["波纹频率"] = "Ripple-Frequenz";
    t["已加载插件"] = "Geladene Plugins";
    t["  无"] = "  Keine";
    t["设置改变即时生效，Esc关闭"] = "Änderungen sofort, Esc zum Schließen";
    // Keybind — Settings category
    t["打开/关闭设置界面"] = "Einstellungen öffnen/schließen";
    t["打开/关闭键鼠设置界面"] = "Tasten/Maus-Einstellungen öffnen/schließen";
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
    t["默认速退模式"] = "Default quick exit mode";
    t["默认滚轮模式"] = "Standard-Radmodus";
    t["小图跳过阈值"] = "Kleinbild überspringen";
    t["右键长按判定(秒)"] = "RMT Haltedauer(s)";
    t["贝塞尔控制点数"] = "Bézier-Punkte";
    t["控制点半径"] = "Griffradius";
    t["速退长按(秒)"] = "Quick exit hold(s)";
    t["长按上限(秒)"] = "Max Haltedauer(s)";
    t["贝塞尔曲线"] = "Bézier-Kurve";
    t["恢复默认"] = "Standard wiederherstellen";
    t["关于"] = "Über";
    t["关于 风吹吹"] = "Über FCC";
    t["软件简介"] = "Überblick";
    t["主要特性"] = "Hauptfunktionen";
    t["版权声明"] = "Urheberrecht";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频"
      "播放"
      "等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] =
        "Fan See See ist ein hochleistungs Bildbetrachter mit Weichkörperphysik, "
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
    t["多语言界面（中/英/日/法/德/西）"] =
        "Mehrsprachige UI (CN/EN/JP/FR/DE/ES)";
    t["插件系统，纯DLL第三方扩展"] =
        "Plugin-System, reine DLL-Erweiterungen von Drittanbietern";
    t["文件关联，支持图片和视频格式"] =
        "Dateizuordnung, Bild- und Videoformate";
    t["版权所有 © 2024-2026 风吹吹 (Fan See See)。保留所有权利。"] =
        "Copyright © 2024-2026 Fan See See. Alle Rechte vorbehalten.";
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
    t["顶置: 开"] = "Oben: Ein";
    t["顶置: 关"] = "Oben: Aus";
    // #1782 幻灯片模式（信息栏播放/暂停按钮）
    t["幻灯片: 开"] = "Diashow: An";
    t["幻灯片: 关"] = "Diashow: Aus";
    t["幻灯片"] = "Diashow";
    t["幻灯片间隔(秒)"] = "Diashow-Intervall(s)";
    t["播放/暂停"] = "Wiedergabe/Pause";
    // #7822 特效级别开关
    t["特效:无"] = "Effekte: Aus";
    t["特效:低"] = "Effekte: Niedrig";
    t["特效:中"] = "Effekte: Mittel";
    t["特效:高"] = "Effekte: Hoch";
    t["特效:自动"] = "Effekte: Auto";
    t["当前:高"] = "Aktuell: Hoch";
    t["当前:中"] = "Aktuell: Mittel";
    t["当前:低"] = "Aktuell: Niedrig";
    t["当前:无"] = "Aktuell: Aus";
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
    t["界面字体"] = "UI Schriftart";
    t["界面字号"] = "UI Schriftgröße";
    t["歌词颜色"] = "Liedtext Farbe";
    t["阴影颜色"] = "Schatten Farbe";
    t["顺时针微调10度"] = "UZ fein 10°";
    t["顺时针旋转1度"] = "UZ 1°";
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
    t["导航到第一张图片"] = "Zum ersten Bild";
    t["导航到最后一张图片"] = "Zum letzten Bild";
    t["往前跳转列表的1/10"] = "1/10 der Liste zurück";
    t["往后跳转列表的1/10"] = "1/10 der Liste vor";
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
    t["切换速退模式"] = "Toggle quick exit (S)";
    t["删除所有曲线"] = "Alle Kurven loesch.";
    t["鼠标在控制点上时开关局部物体参数"] = "Lokale Objektparameter umschalten (auf Kontrollpunkt)";
    t["打开/关闭全图物理参数"] = "Globale Physikparameter öffnen/schließen";
    t["删除选中曲线"] = "Kurve loesch. (Shift+D)";
    t["删除曲线"] = "Kurve löschen";
    t["删除控制点"] = "Kontrollpunkt löschen";
    t["添加控制点"] = "Kontrollpunkt hinzufügen";
    t["自动匹配轮廓"] = "An Kontur anpassen";
    t["已匹配轮廓"] = "Kontur angepasst";
    t["图像像素不可用"] = "Bildpixel nicht verfügbar";
    t["自动匹配轮廓 #%d"] = "Konturanpassung #%d";
    t["粒度"] = "Granularität";
    t["匹配中..."] = "Matche...";
    t["色相权重"] = "Farbton-Gewichtung";
    t["饱和度权重"] = "Sättigungs-Gewichtung";
    t["明度权重"] = "Helligkeits-Gewichtung";
    t["色相差异计入轮廓判定的强度\n色相环距离对明暗变化稳定\n对症亮度相近但颜色不同的弱对比边界"] = "Stärke des Farbtonunterschieds bei der Konturanpassung\nFarbtonkreis-Abstand ist stabil bei Helligkeitsänderungen\nFür schwache Kontraste: ähnliche Helligkeit, andere Farbe";
    t["饱和度差异计入轮廓判定的强度\n区分浓色与淡色/灰白边界"] = "Stärke des Sättigungsunterschieds bei der Konturanpassung\nUnterscheidet kräftige/blasende und grau-weiße Kanten";
    t["明度(HSV的V)差异计入轮廓判定的强度\n与亮度容差互补的明暗维度"] = "Stärke des Helligkeitsunterschieds (V in HSV) bei der Konturanpassung\nHell-dunkel-Dimension, ergänzend zur Toleranz";
    t["确认"] = "Bestätigen";
    t["与种子点颜色的相似度阈值\n值越大匹配范围越广"] = "Farbähnlichkeitsschwelle zum Samenpunkt\nHöher = größerer Übereinstimmungsbereich";
    t["匹配区域边缘柔化半径(像素)\n值越大轮廓越平滑"] = "Weichzeichnungsradius der Bereichsränder (px)\nHöher = glattere Kontur";
    t["以原线框为基准中心缩放并在偏移位置匹配轮廓\n0.50=原样匹配\n减小=向内收缩匹配(0=收缩至消失)\n增大=向外扩张匹配(1=扩张至全图)"] = "Skaliert den Originalrahmen um dessen Mittelpunkt und passt die Kontur an der verschobenen Position an\n0.50 = unverändert anpassen\nKleiner = nach innen zusammenziehen (0 = bis zum Verschwinden)\nGrößer = nach außen erweitern (1 = bis zum ganzen Bild)";
    t["轮廓简化容差(像素)\n值越小控制点越多(细节丰富)\n值越大控制点越少(更平滑)"] = "Vereinfachungstoleranz (px)\nNiedrig = mehr Kontrollpunkte (Details)\nHoch = weniger Punkte (glatter)";
    t["匹配失败 — 调整容差或缩放参数"] = "Fehlgeschlagen — Toleranz oder Zoom anpassen";
    t["应用"] = "Anwenden";
    t["恢复默认"] = "Standard";
    t["编辑器"] = "Editor";
    t["看图"] = "Betrachter";
    t["吸附"] = "erfasst";
    t["控制点"] = "Punkte";
    t["关闭"] = "Schließen";
    t["删除控制点(锚点)"] = "Kontrollpunkt (Anker) löschen";
    t["添加控制点(锚点)"] = "Kontrollpunkt (Anker) hinzufügen";
    t["控制点已删除"] = "Kontrollpunkt gelöscht";
    t["控制点已添加"] = "Kontrollpunkt hinzugefügt";
    t["无可重做"] = "Nichts zu wiederholen";
    t["精度"] = "Präzision";
    t["控制轮廓曲率精度\n值越小→控制点越多(细节丰富)\n值越大→控制点越少(更平滑)"] = "Konturkrümmungspräzision\nNiedrig = mehr Kontrollpunkte (Detail)\nHoch = weniger Kontrollpunkte (glatt)";
    t["剪切曲线"] = "Kurve ausschneiden";
    // renderer + video panel
    t[" [视频]"] = " [Video]";
    t[" [动图]"] = " [GIF]";
    t["  音量:%d%%"] = "  Lautst:%d%%";
    t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1fs (%d%%)";
    t["  速度:%.0f%%"] = "  Tempo:%.0f%%";
    t["  EDSR:处理中..."] = "  EDSR:Verarbeitung...";

    t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:速退  R:旋转  B:显隐  "
      "D:删除  Esc:退出"] =
        "Rad:Zoom  ←→:Navig  RMT:Kurve  LMT:Ziehen  S:Verweilen  R:Rotieren  "
        "B:Anzeigen  D:Löschen  Esc:Ende";
    t["风吹吹 v1.0"] = "Fan See See v1.0";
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
    // Equalizer
    t["声道平衡"] = "Kanalbalance";
    t["左"] = "L";
    t["右"] = "R";
    t["中"] = "M";
    t["关闭字幕"] = "Untertitel Aus";
    t["多声道 5.1"] = "Mehrkanal 5.1";
    t["立体声 2.0"] = "Stereo 2.0";
    t["立体声 2.0"] = "Stereo 2.0";
    // 音乐封面选择
    t["风吹吹"] = "Fan See See";
    t["内嵌"] = "Eingebettet";
    t["外部"] = "Extern";
    t["加载..."] = "Laden...";
    // 歌词
    t["显示歌词"] = "Liedtext zeigen";
    t["隐藏歌词"] = "Liedtext verbergen";
    t["无歌词"] = "Kein Liedtext";
    t["下载歌词"] = "Liedtext herunterladen";
    t["保存为内嵌歌词"] = "Als eingebetteten Liedtext speichern";
    // Missing translations
    t["  未发现插件"] = "  Keine Plugins gefunden";
    t["交互与缩放"] = "Interaktion und Zoom";
    t["全图布料增强"] = "Gesamtgewebe-Boost";
    t["全部"] = "Alle";
    t["自动"] = "Auto";
    t["启动时自动注册"] = "Beim Start automatisch registrieren";
    t["设置文件关联"] = "Dateizuordnung einrichten";
    t["(FCC)是灵动浏览图片、视频，聆听音乐的快捷软件。\n"
      "本软件需关联相关文件格式才能发挥最大作用，"
      "关联后你可以直接在文件管理器中快速用本软件打开图片、音乐、视频文件。"] =
        "(FCC) ist eine flinke App zum Durchblättern von Bildern und Videos "
        "und zum Genießen von Musik. Ordnen Sie die entsprechenden Dateiformate "
        "zu, um das volle Potenzial auszuschöpfen — nach der Zuordnung können "
        "Sie Bild-, Musik- und Videodateien direkt im Explorer mit diesem "
        "Programm öffnen.";
    t["当前未加载媒体插件，仅可关联图片文件"] =
        "Medien-Plugin nicht geladen; nur Bilddateien können zugeordnet werden";
    t["一键关联"] = "Alle zuordnen";
    t["打开设置"] = "Einstellungen öffnen";
    t["下次再说"] = "Später";

    t["图片"] = "Bild";
    t["多语言界面（中/英/日/法/德/西/繁）"] = "Mehrsprachige Oberfläche (CN/EN/JP/FR/DE/ES/TW)";
    t["始终置顶"] = "Immer im Vordergrund";
    t["已启用"] = "Aktiviert";
    t["已禁用"] = "Deaktiviert";
    t["恢复默认##bezier"] = "Zurücksetzen##bezier";
    t["恢复默认##cloth"] = "Zurücksetzen##cloth";
    t["恢复默认##cloth_inter"] = "Zurücksetzen##cloth_inter";
    t["恢复默认##display"] = "Zurücksetzen##display";
    t["恢复默认##fullcloth"] = "Zurücksetzen##fullcloth";
    t["恢复默认##fullcloth_inter"] = "Zurücksetzen##fullcloth_inter";
    t["恢复默认##interaction"] = "Zurücksetzen##interaction";
    t["恢复默认##media"] = "Zurücksetzen##media";
    t["恢复默认##wind"] = "Zurücksetzen##wind";
    t["等待物理就绪再显示首图"] = "Auf Physik-Engine warten vor erstem Bild";
    t["视频截帧保存目录"] = "Verzeichnis für Video-Frame-Capture";
    t["视频面板自动隐藏"] = "Video-Panel automatisch ausblenden";
    t["重启后生效"] = "Wirkt nach Neustart";
    t["音乐"] = "Musik";
    t["音乐模式禁止速退"] = "Schnell-Beenden im Musikmodus deaktiviert";
    t["音乐模式禁止滚轮切换"] = "Radwechsel im Musikmodus deaktiviert";
    t["音乐视频"] = "Musik und Video";
    t["音乐面板自动隐藏"] = "Musik-Panel automatisch ausblenden";
    // Keybind binding display names
    t["Ctrl+滚轮上"] = "Ctrl+Rad auf";
    t["Ctrl+滚轮下"] = "Ctrl+Rad ab";
    t["Shift+滚轮上"] = "Shift+Rad auf";
    t["Shift+滚轮下"] = "Shift+Rad ab";
    t["Alt+滚轮上"] = "Alt+Rad auf";
    t["Alt+滚轮下"] = "Alt+Rad ab";
    t["Alt+左键"] = "Alt+Linke Maustaste";
    t["Shift+右键"] = "Shift+Rechte Maustaste";
    t["F1 (固定)"] = "F1 (Fix)";
    t["F10 (固定)"] = "F10 (Fix)";
    // Keybind action descriptions & help texts
    t["切换全屏（同双击左键，三态循环）"] = "Vollbild umschalten (Doppelkick links, Dreifach-Zustandszyklus)";
    t["切换粒子效果面板"] = "Partikel-Effekt-Panel umschalten";
    t["切换性能面板"] = "Leistungspanel umschalten";
    t["性能面板"] = "Leistung";
    t["帧率"] = "FPS";
    t["帧耗时"] = "Framezeit";
    t["柔体后端"] = "Softbody-Backend";
    t["性能面板: 开"] = "Perf: AN";
    t["性能面板: 关"] = "Perf: AUS";
    t["快捷键可在键鼠设置中修改 (默认 Ctrl+P)"] =
        "Shortcut in Tastatur/Maus-Einstellungen änderbar (Standard Ctrl+P)";
    t["线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] = "Rechts ziehen um Bézier-Kurve zu zeichnen wenn Overlay sichtbar (fest, nicht änderbar)";
    t["线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] = "Rechts gedrückt halten schaltet Overlay-Sichtbarkeit um (fest, nicht änderbar)";
    t["拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] = "Rad ändert Kurvengröße während Ziehen (kontextgesteuert, nicht änderbar)";
    t["有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"] = "Schließt Popup wenn offen, sonst Programm beenden";
    // Particle panel
    t["粒子效果"] = "Partikeleffekte";
    t["未命名"] = "Unbenannt";
    t["未知预设"] = "Unbekannte Voreinstellung";
    t["未知"] = "Unbekannt";
    t["自定义预设"] = "Benutzerdefinierte Voreinstellung";
    t["自定义"] = "Benutzerdefiniert";
    t["暂无粒子配置"] = "Keine Partikelkonfiguration";
    t["配置 %d: %s"] = "Konfig %d: %s";
    t["环境参数"] = "Umgebungsparameter";
    t["风力"] = "Windkraft";
    t["风向"] = "Windrichtung";
    t["湍流"] = "Turbulenz";
    t["最大粒子数"] = "Max. Partikelanzahl";
    t["发射位置"] = "Emissionsposition";
    t["全图"] = "Gesamtbild";
    t["顶部"] = "Oben";
    t["底部"] = "Unten";
    t["逆风侧"] = "Luvseite";
    t["固定位置"] = "Feste Position";
    t["位置模式"] = "Positionsmodus";
    t["位置X"] = "Position X";
    t["位置Y"] = "Position Y";
    t["粒子参数"] = "Partikelparameter";
    t["默认"] = "Standard";
    t["随机"] = "Zufällig";
    t["变体1"] = "Variante1"; t["变体2"] = "Variante2"; t["变体3"] = "Variante3";
    t["变体4"] = "Variante4"; t["变体5"] = "Variante5"; t["变体6"] = "Variante6";
    t["变体7"] = "Variante7"; t["变体8"] = "Variante8"; t["变体9"] = "Variante9";
    t["变体10"] = "Variante10";
    t["模型分类"] = "Modellklasse";
    t["发射形状"] = "Emissionsform";
    t["质量"] = "Masse";
    t["风感度"] = "Windempfindlichkeit";
    t["大小"] = "Größe";
    t["寿命(秒)"] = "Lebensdauer(s)";
    t["发射率(/秒)"] = "Emissionsrate(/s)";
    t["音效音量"] = "SFX-Lautstärke";
    t["烟花升空/爆炸/碎裂音效总音量"] = "Gesamtlautstärke für Feuerwerk-SFX";
    t["颜色"] = "Farbe";
    t["外部风力叠加"] = "Externe Windkraft-Überlagerung";
    t["微风系数"] = "Brisen-Koeffizient";
    t["声浪系数"] = "Schallwellen-Koeffizient";
    t["碰撞"] = "Kollision";
    t["像素碰撞"] = "Pixel-Kollision";
    t["落叶"] = "Blatt"; t["花瓣"] = "Blütenblatt"; t["蒲公英"] = "Löwenzahn";
    t["纸片"] = "Papier"; t["火星"] = "Funke"; t["萤火虫"] = "Glühwürmchen";
    t["雪花"] = "Schneeflocke"; t["雨"] = "Regen"; t["冰雹"] = "Hagel";
    t["闪电"] = "Blitz"; t["火焰"] = "Flamme"; t["蒸汽"] = "Dampf";
    t["云雾"] = "Wolke"; t["蒸汽/云雾"] = "Wolke";
    t["烟雾"] = "Rauch"; t["烟花"] = "Feuerwerk";
    t["水花"] = "Spritzer"; t["水波"] = "Welle";
    t["昆虫"] = "Insekt";
    t["标准"] = "Standard";
    // VFX panel labels
    t["特效参数"] = "VFX-Parameter";
    t["雨痕长度"] = "Streifenlänge";
    t["水花强度"] = "Spritzer";
    t["蓬松度"] = "Flauschigkeit";
    t["闪光"] = "Glitzern";
    t["翻滚"] = "Taumeln";
    t["分叉"] = "Verzweigung";
    t["火焰强度"] = "Feuerstärke";
    t["热度"] = "Hitze";
    t["云雾密度"] = "Wolken-Dichte";
    t["柔软度"] = "Weichheit";
    t["升腾"] = "Aufstieg";
    t["烟雾密度"] = "Rauchdichte";
    t["升腾速度"] = "Aufstiegsgeschwindigkeit";
    t["扩散速度"] = "Ausbreitungsgeschwindigkeit";
    t["暗度"] = "Dunkelheit";
    t["扩散"] = "Ausbreitung";
    t["强度"] = "Intensität";
    t["细节"] = "Detail";
    t["次级"] = "Sekundär";
    // Particle model variant names
    t["柳叶"] = "Weide";
    t["枫叶"] = "Ahorn";
    t["竹叶"] = "Bambus";
    t["梧桐叶"] = "Sycamore";
    t["常春藤"] = "Ivy";
    t["银杏叶"] = "Ginkgo";
    t["桑叶"] = "Mulberry";
    t["樱桃叶"] = "Cherry";
    t["橡树叶"] = "Oak";
    t["桦树叶"] = "Birch";
    t["玫瑰"] = "Rose";
    t["樱花"] = "Kirsche";
    t["桃花"] = "Pfirsich";
    t["玉兰花"] = "Magnolia";
    t["茉莉花"] = "Jasmin";
    t["彼岸花"] = "SpiderLily";
    t["菊花"] = "Chrysanthemum";
    t["风信子"] = "Hyacinth";
    t["月见草"] = "EveningPrimrose";
    t["茶花"] = "Camellia";
    t["梅花"] = "PlumBlossom";
    t["腊梅"] = "Wintersweet";
    t["枝状晶"] = "Dendrite";
    t["扇形板"] = "SectorPlate";
    t["针柱晶"] = "Needle";
    t["星状板"] = "StellarPlate";
    t["卡通星"] = "CartoonStar";
    t["蓬松雪"] = "Fluffy";
    t["几何晶"] = "Geometric";
    t["符文晶"] = "RuneCrystal";
    t["螺旋冰"] = "SpiralIce";
    t["棱光莲"] = "PrismLotus";
    t["水蒸气01"] = "Steam01";
    t["水蒸气02"] = "Steam02";
    t["毒气01"] = "Toxic01";
    t["毒气02"] = "Toxic02";
    t["水汽白云"] = "VaporCloud";
    t["棉花白云"] = "CottonCloud";
    t["乌云01"] = "DarkCloud01";
    t["乌云02"] = "DarkCloud02";
    t["雾气01"] = "Mist01";
    t["雾气02"] = "Mist02";
    // Rauch-Varianten (v58)
    t["沸腾水汽"] = "Siedender Dampf";
    t["温泉水汽"] = "Thermdampf";
    t["蒸汽熨斗"] = "Dampfbügeleisen";
    t["桑拿热雾"] = "Saunanebel";
    t["温泉热雾"] = "Thermalnebel";
    t["火山酸雾"] = "Vulkanschwaden";
    t["炊烟袅袅"] = "Kaminrauch";
    t["浓密黑烟"] = "Dichter Rauch";
    t["香炉青烟"] = "Weihrauchfaden";
    t["蜡烛余烟"] = "Kerzenrauch";
    // Insekten-Varianten
    t["闪蝶"] = "Morpho";
    t["凤蝶"] = "Schwalbenschwanz";
    t["粉蝶"] = "Kohlweißling";
    t["斑蝶"] = "Monarch";
    t["蜜蜂"] = "Honigbiene";
    t["甲虫"] = "Käfer";
    t["蜻蜓"] = "Libelle";
    t["豆娘"] = "Kleinlibelle";
    t["炫彩蝶"] = "Leuchtfalter";
    t["小精灵"] = "Pixie";
    // #7926 Funken-Varianten
    t["光点"] = "Lichtpunkt";
    t["星芒"] = "Stern";
    t["十字光"] = "Kreuz";
    t["螺旋屑"] = "Spirale";
    t["六角星"] = "Sechsstern";
    t["萤火虫"] = "Glühwürmchen";
    t["熔滴"] = "Schmelztropfen";
    t["电弧"] = "Lichtbogen";
    t["流星"] = "Meteor";
t["光斑"] = "Lichtfleck";
    // #1679 Vogel-Varianten
    t["雀"] = "Sperling";
    t["燕"] = "Schwalbe";
    t["鹰"] = "Adler";
    t["雁"] = "Gans";
    t["鹤"] = "Kranich";
    t["鸽群"] = "Taubenschwarm";
    t["雀群"] = "Sperlingsschwarm";
    t["雁阵"] = "Gänseformation";
    t["海鸥"] = "Möwen";
    t["火烈鸟"] = "Flamingos";
    t["圆砾"] = "Round";
    t["扁盘"] = "Disk";
    t["六棱"] = "Hex";
    t["菱晶"] = "Diamond";
    t["粗砾"] = "Cluster";
    t["细霰"] = "Graupel";
    t["巨块"] = "Chunk";
    t["纺锤"] = "Spindle";
    t["切面"] = "Facet";
    t["双晶"] = "Twin";
    t["云地直闪"] = "CloudGround";
    t["分叉云地"] = "ForkedCG";
    t["云间横闪"] = "CloudCloud";
    t["珠闪"] = "Bead";
    t["面闪"] = "Sheet";
    t["紫电"] = "Purple";
    t["青电"] = "Cyan";
    t["球闪"] = "Ball";
    t["多回击"] = "MultiStroke";
    t["蛛网闪"] = "Spider";
    t["篝火"] = "Campfire";
    t["火炬"] = "Torch";
    t["炉火"] = "Furnace";
    t["野火"] = "Wildfire";
    t["烛火"] = "Candle";
    t["喷枪火焰"] = "Blowtorch";
    t["白热核"] = "WhiteHot";
    t["余烬"] = "Embers";
    t["喷射火舌"] = "Jet";
    t["喷射方向"] = "Strahlrichtung";
    t["火焰喷射方向; 12=向上. 根部沿此方向喷出, 尾部逐渐上飘 (喷枪火焰几乎不飘, 喷射火舌按强度维持方向)"] = "Flammenstrahlrichtung; 12=oben. Der Fuß strömt in diese Richtung, das Ende steigt allmählich auf (Brennerflamme driftet kaum, der Flammenstrahl hält die Richtung je nach Intensität)";
    t["地火丛"] = "Ground";
    t["金球绽放"] = "Goldkugel";
    t["闪烁半球"] = "Blitz-Hemisphäre";
    t["盘旋喷泉"] = "Spiralbrunnen";
    t["彩闪绽放"] = "Farbblitz";
    t["大椰树"] = "Palme";
    t["满天星"] = "Sternenhimmel";
    t["橙盘旋"] = "Orange Spirale";
    t["盘龙升天"] = "Drachenaufstieg";
    t["蓝球绽放"] = "Blaue Kugel";
    t["黄闪半球"] = "Gelbe Hemisphäre";
    // Particle panel extras (params/tooltips)
    t["烟花个数"] = "Feuerwerk-Anzahl";
    t["同时存在的烟花场数(升空至爆花消散); 爆星/曳尾不另占名额"] =
        "Gleichzeitige Feuerwerk-Shows (Aufstieg bis Verblassen); Sterne/Schweife zählen nicht";
    t["视角(俯→仰)"] = "Ansicht (Oben→Hoch)";
    t["大小(随机上限)"] = "Größe (Zufalls-Cap)";
    t["实际大小在 上限×30% ~ 上限 之间随机"] =
        "Tatsächliche Größe zufällig zwischen 30% und 100% des Caps";
    t["爆星寿命系数(不影响crackle); 默认1"] =
        "Stern-Lebensdauer-Faktor (nicht Crackle); Standard 1";
    t["下落速度(px/s)"] = "Fallgeschwindigkeit (px/s)";
    t["不透明度"] = "Deckkraft";
    t["飞行速度"] = "Fluggeschwindigkeit";
    t["1=原速, 2=默认(×2), 最大10"] = "1=Basis, 2=Standard (×2), max 10";
    t["分支概率"] = "Verzweigungs-Chance";
    t["Branching — 中点处分叉概率, 默认0.80"] =
        "Branching — Mittelpunkt-Verzweigung, Standard 0.80";
    t["递归深度"] = "Rekursionstiefe";
    t["Detail — 中点位移递归层数, 默认7"] =
        "Detail — Mittelpunkt-Verschiebungstiefe, Standard 7";
    t["抖动幅度"] = "Zitteramplitude";
    t["Displacement — 中点垂直偏移, 默认100"] =
        "Displacement — vertikaler Mittelpunkt-Offset, Standard 100";
    t["线条粗细"] = "Linienstärke";
    t["Thickness — 电弧线宽, 默认2"] = "Thickness — Bogenbreite, Standard 2";
    t["光晕颜色"] = "Glow-Farbe";
    t["Glow Color — 电弧光晕色; 主颜色用下方色相 (Core Color)"] =
        "Glow Color — Bogenglow; Kernfarbe über Hue darunter";
    t["主颜色"] = "Hauptfarbe";
    t["密度"] = "Dichte";
    t["雨丝粗细"] = "Streifenbreite";
    t["水花大小"] = "Spritzergröße";
    t["水面远近"] = "Wasserabstand";
    t["折射幅度"] = "Brechung";
    t["涟漪强度"] = "Wellenstärke";
    t["晶透"] = "Klarheit";
    t["晶面锐度"] = "Facettschärfe";
    t["不规则度"] = "Unregelmäßigkeit";
    t["爆点亮度"] = "Burst-Helligkeit";
    t["曳尾"] = "Schweif";
    t["余烬闪烁"] = "Glut-Funkeln";
    t["体积"] = "Volumen";
    t["变化速度"] = "Änderungsgeschwindigkeit";
    t["光照水平角度"] = "Licht-Rollwinkel";
    t["光照俯仰角度"] = "Lichtneigung";
    t["光照强度"] = "Lichtintensität";
    t["环境光系数"] = "Umgebungslicht-Koeff.";
    t["环境光=全图平均色×此系数, 0=暗, 0.8=默认, 1=亮"] =
        "Umgebungslicht = Bild-Durchschnittsfarbe × dieser Koeffizient; 0=dunkel, 0.8=Standard, 1=hell";
    t["光源水平旋转 0-360°: 0°=左亮, 90°=上亮, 180°=右亮, 270°=下亮"] =
        "Horizontale Lichtdrehung 0-360°: 0°=links hell, 90°=oben, 180°=rechts, 270°=unten";
    t["光照模式 0-360°: 0°=正面全亮, 90°=上方亮(方向光), 180°=逆光边缘亮, 270°=全暗"] =
        "Beleuchtungsmodus 0-360°: 0°=Front voll beleuchtet, 90°=oben (gerichtet), 180°=Gegenlicht-Kanten, 270°=dunkel";
    t["0=纯环境光, 1=默认(方向光+环境光), 2=强方向光对比"] =
        "0=nur Umgebungslicht, 1=Standard (gerichtet + Umgebung), 2=starker Richtungskontrast";
    t["自定义颜色"] = "Benutzerdefinierte Farbe";
    t["关闭时使用粒子默认颜色. 随机模型时颜色始终忽略"] =
        "Aus = Partikel-Standardfarben. Im Zufallsmodus immer ignoriert";
    t["法线贴图"] = "Normal Map";
    t["星尘"] = "Sternenstaub";
    t["各向异性"] = "Anisotropie";
    t["掠射角边缘散射光效. 关闭=无散射"] = "Streuende Lichtkanten bei streifendem Einfall. Aus = keine Streuung";
    t["翅膀频率"] = "Flügelfrequenz";
    t["发光强度"] = "Leuchtstärke";
    t["鼠标吸引"] = "Mausanziehung";
    t["翅膀扇动频率(Hz). 蝴蝶/仙子默认3, 甲虫20, 蜜蜂30"] =
        "Flügelschlagfrequenz (Hz). Schmetterling/Elfen Standard 3, Käfer 20, Biene 30";
    t["昆虫自发光强度. 虚幻种类默认1.0, 其他种类默认0(设置后生效)"] =
        "Eigenleuchtdichte des Insekts. Fantasie-Arten Standard 1.0, andere Standard 0 (wirkt nach Einstellung)";
    t["正值吸引(昆虫绕鼠标飞行), 负值驱散. 绝对值=影响半径(图片半宽的倍数)"] =
        "Positiv zieht an (Insekten kreisen um den Cursor), negativ vertreibt. Absolutwert = Einflussradius (× halbe Bildbreite)";
    t["程序化生成的法线贴图, 影响高光和各向异性的方向性效果"] =
        "Prozedural erzeugte Normal Map, beeinflusst Glanzlichter und anisotrope Richtungsabhängigkeit";
    t["随机同时种类"] = "Max. Zufallstypen";
    t["随机模型时, 画面上同时存在的烟花种类上限"] =
        "Max. gleichzeitige Feuerwerk-Typen im Zufallsmodus";
    t["衰减速度"] = "Abklinggeschwindigkeit";
    t["越大消失越快; 0=永不衰减, 0.80=默认, 顶格≈1秒平复"] =
        "Höher = schneller weg; 0=nie, 0.80=Standard, Max ≈1s";
    t["升腾速度: 烟柱上升快慢(0~10, 默认2); 扩散速度: 烟团放大快慢"] =
        "Aufstieg: wie schnell die Rauchsäule steigt (0-10, Standard 2); Ausbreitung: wie schnell die Rauchwolke wächst";
    t["透视效果"] = "Perspektive";
    t["0=俯视圆波; 1=全图透视, 波纹压扁为宽8×高1 (不限制区域/高度)"] =
        "0=Kreise von oben; 1=Vollbild-Perspektive, Wellen 8×1 (ohne Bereichs-/Höhenlimit)";
    t["波纹速度"] = "Wellengeschwindigkeit";
    t["波纹传播速度倍率; 1=标准速度, 越大扩散越快"] =
        "Wellenausbreitungsgeschwindigkeit; 1=Standard, höher=schneller";
    t["全图水波不发射粒子; 在图上移动/点击产生水波"] =
        "Vollbild-Wellen ohne Partikel; Bewegen/Klicken auf dem Bild";
    t["在图上移动/点击鼠标产生水波"] = "Bewegen/Klicken auf dem Bild erzeugt Wellen";
    t["内部平流: 0=冻结, 0.5=缓滚, 1.5=翻涌 (非粒子闪现)"] =
        "Interne Advektion: 0=gefroren, 0.5=langsam, 1.5=wirbelnd (kein Partikel-Blinken)";
    t["激活"] = "Aktivieren";
    t["新增"] = "Hinzufügen";
    t["改名"] = "Umbenennen";
    t["保存为预设"] = "Als Voreinstellung speichern";


    // --- Missing translations added (auto-generated) ---
    t["  [编辑] %s | %s:%dx%d | %s:%zu"] = "  [Bearbeiten] %s | %s:%dx%d | %s:%zu";
    t["Ctrl+右键点击 — 魔术棒自动轮廓"] = "Ctrl+Rechtsklick — Zauberstab Auto-Kontur";
    t["Ctrl+左键点击 — 选择程序窗口"] = "Ctrl+Linksklick — Programmfenster wählen";
    t["ESC — 取消退出"] = "ESC — Abbrechen/Beenden";
    t["Enter — 复制到剪贴板"] = "Enter — In Zwischenablage kopieren";
    t["FPS模式"] = "FPS-Modus";
    t["Gamma"] = "Gamma";
    t["H — 开关帮助窗口"] = "H — Hilfe ein/aus";
    t["HDR"] = "HDR";
    t["不保存"] = "Nicht speichern";
    t["亮度"] = "Helligkeit";
    t["亮度/对比度"] = "Helligkeit/Kontrast";
    t["亮眼"] = "Augen aufhellen";
    t["作为蒙版"] = "Als Maske";
    t["使用前景色"] = "Vordergrund verwenden";
    t["保存"] = "Speichern";
    t["保存为内嵌封面"] = "Als eingebettetes Cover speichern";
    t["保存为文件"] = "In Datei speichern";
    t["保存完成"] = "Speichern abgeschlossen";
    t["保存确认##EdSaveDlg"] = "Speichern bestätigen##EdSaveDlg";
    t["安装"] = "Installieren";
    t["点击安装"] = "Zum Installieren klicken";
    t["安装选项"] = "Installationsoptionen";
    t["预生成缓存（加速首次启动）"] = "Caches vorab erstellen (schnellerer erster Start)";
    t["安装后预编译 HLSL/GL 着色器缓存与粒子贴图缓存"] = "HLSL/GL-Shader-Caches und Partikeltextur-Caches nach der Installation vorkompilieren";
    t["关联媒体文件类型"] = "Mediendateitypen zuordnen";
    t["创建桌面快捷方式"] = "Desktop-Verknüpfung erstellen";
    t["注册截屏热键 Ctrl+Alt+X"] = "Screenshot-Hotkey Strg+Alt+X registrieren";
    t["图片格式"] = "Bildformate";
    t["视频格式"] = "Videoformate";
    t["音乐格式"] = "Musikformate";
    t["全不选"] = "Alle abwählen";
    t["许可协议"] = "Lizenzvereinbarung";
    t["用户协议"] = "Nutzungsvereinbarung";
    t["同意并继续"] = "Zustimmen und fortfahren";
    t["退出"] = "Beenden";
    t["正在安装..."] = "Wird installiert...";
    t["提取文件"] = "Dateien werden entpackt";
    t["生成缓存"] = "Caches werden erstellt";
    t["关联文件类型"] = "Dateitypen werden zugeordnet";
    t["快捷方式与注册表"] = "Verknüpfungen und Registrierung";
    t["安装完成！"] = "Installation abgeschlossen!";
    t["已成功安装到你的计算机。"] = "wurde erfolgreich installiert.";
    t["安装失败"] = "Installation fehlgeschlagen";
    t["安装选项###SelfInstWizard"] = "Installationsoptionen###SelfInstWizard";
    t["保持宽高比"] = "Seitenverhältnis beibehalten";
    t["全选"] = "Alle auswählen";
    t["删除mask"] = "Maske löschen";
    t["删除全部线框"] = "Alle Drahtgitter löschen";
    t["删除图层"] = "Ebene löschen";
    t["删除线框"] = "Drahtgitter löschen";
    t["前景色"] = "Vordergrundfarbe";
    t["前景色选择器"] = "VG-Farbwähler";
    t["剪切"] = "Ausschneiden";
    t["剪切mask"] = "Maske ausschneiden";
    t["剪切线框"] = "Drahtgitter ausschneiden";
    t["半径"] = "Radius";
    t["原图位置"] = "Originalposition";
    t["反相"] = "Invertieren";
    t["反相（Shift）"] = "Invertieren (Shift)";
    t["反选"] = "Invertieren";
    t["取消 (ESC)"] = "Abbrechen (ESC)";
    t["取色"] = "Farbe aufnehmen";
    t["取色器"] = "Pipette";
    t["取色器(I)"] = "Pipette (I)";
    t["另存为"] = "Speichern unter";
    t["另存为..."] = "Speichern unter...";
    t["可见"] = "Sichtbar";
    t["右键功能"] = "Rechtsklick-Funktion";
    t["右键拖拽 — 画贝塞尔曲线线框"] = "Rechts ziehen — Bézier-Rahmen zeichnen";
    t["合并"] = "Zusammenführen";
    t["向下合并"] = "Nach unten zusammenführen";
    t["启用屏幕截屏全局热键"] = "Screenshot-Hotkey aktivieren";
    t["喷枪"] = "Airbrush";
    t["噪点"] = "Rauschen";
    t["噪点量"] = "Rauschmenge";
    t["图层"] = "Ebene";
    t["图层##EdRight"] = "Ebenen##EdRight";
    t["图层已锁定"] = "Ebene gesperrt";
    t["圆形"] = "Rund";
    t["垂直翻转"] = "Vertikal spiegeln";
    t["填充"] = "Füllen";
    t["复制"] = "Kopieren";
    t["复制到剪贴板 (Enter)"] = "In Zwischenablage kopieren (Enter)";
    t["复制图层"] = "Ebene duplizieren";
    t["复制线框"] = "Drahtgitter kopieren";
    t["复原"] = "Zurücksetzen";
    t["套索"] = "Lasso";
    t["字号"] = "Schriftgröße";
    t["完成"] = "Fertig";
    t["容差"] = "Toleranz";
    t["宽度"] = "Breite";
    t["对比度"] = "Kontrast";
    t["局部物理参数"] = "Lokale Physik-Parameter";
    t["屏幕截屏"] = "Screenshot";
    t["屏幕截屏全局热键"] = "Screenshot-Hotkey";
    t["工具"] = "Werkzeuge";
    t["左键=前景色 右键=背景色"] = "Links=VG  Rechts=HG";
    t["左键拖动=移动图层\n滚轮=缩放图层(以鼠标位置为中心)\n滑动条=旋转图层"] = "Links ziehen=Ebene bewegen\nRad=Zoomen (Maus-zentriert)\nSchieber=Drehen";
    t["左键拖拽 — 矩形线框"] = "Links ziehen — Rechteck-Rahmen";
    t["左键移动/滚轮缩放"] = "Links bewegen/Rad zoom";
    t["左键移动/滚轮缩放/滑动条旋转"] = "Links bew./Rad zoom/Schieber rot.";
    t["已剪切选区"] = "Auswahl ausgeschnitten";
    t["已取消 桌面背景"] = "Desktop-Hintergrund entfernt";
    t["已复制到剪贴板"] = "In Zwischenablage kopiert";
    t["已复制选区"] = "Auswahl kopiert";
    t["已粘贴"] = "Eingefügt";
    t["已粘贴剪贴板图像"] = "Zwischenablage-Bild eingefügt";
    t["已设为 桌面背景"] = "Als Desktop-Hintergrund gesetzt";
    t["帧"] = "Bild";
    t["帧率上限180"] = "FPS-Limit 180";
    t["平移"] = "Pan";
    t["平移(H)"] = "Pan (H)";
    t["开启: 擦除效果作用于所有图层(含原图)\n关闭: 仅擦除画笔图层, 不影响原图"] = "AN: Löschen wirkt auf alle Ebenen (inkl. Original)\nAUS: Nur Pinsel-Ebene, Original unverändert";
    t["开启或按住Shift键时, 画出的线框带反相属性(橙色显示)\n反相线框从mask区域中挖孔\n图层内正相和反相线框可嵌套"] = "Wenn Shift gedrückt, Rahmen hat inverse Eigenschaft (orange)\nInverse Rahmen stanzen Löcher in Maske\nDirekte/inverse Rahmen können verschachteln";
    t["当前快捷键: Ctrl+Alt+X (默认)。按下热键启动屏幕截屏工具。"] = "Aktuell: Ctrl+Alt+X (Standard). Hotkey startet Screenshot.";
    t["按下热键启动屏幕截屏工具。可自由组合修饰键和按键。"] = "Hotkey startet Screenshot. Modifikatoren und Taste frei kombinierbar.";
    t["当前截屏热键"] = "Aktueller Screenshot-Hotkey";
    t["恢复"] = "Wiederherstellen";
    t["打开系统编辑器"] = "System-Editor öffnen";
    t["换画笔"] = "Pinsel wechseln";
    t["控制点左键拖拽 — 移动控制点"] = "Kontrollpunkt links ziehen — Verschieben";
    t["搜索字体..."] = "Schriftart suchen...";
    t["撤销 (Ctrl+Z)"] = "Rückgängig (Ctrl+Z)";
    t["擦除原图像素"] = "Original-Pixel löschen";
    t["放置的文字作为蒙版图层\n功能同线框蒙版, 可反选\n同类蒙版自动合并"] = "Platzierter Text wird Maskenebene\nWie Drahtgitter-Maske, Invertieren möglich\nGleichartige Masken werden auto-zusammengeführt";
    t["文字"] = "Text";
    t["文字蒙版合并"] = "Textmaske zusammenführen";
    t["文字蒙版合并(反选)"] = "Textmaske zusammenführen (invertiert)";
    t["斜条"] = "Diagonal";
    t["旋转图层"] = "Ebene drehen";
    t["无属性"] = "Keine Eigenschaften";
    t["无限制"] = "Unbegrenzt";
    t["明度"] = "Helligkeit";
    t["是否保存对图片的修改？"] = "Änderungen speichern?";
    t["暗角"] = "Vignettierung";
    t["曝光"] = "Belichtung";
    t["更改截屏热键键位"] = "Screenshot-Hotkey ändern";
    t["未锁定"] = "Entsperrt";
    t["标注"] = "Anmerkung";
    t["标注工具"] = "Anmerkungswerkzeug";
    t["椭圆"] = "Ellipse";
    t["橡皮"] = "Radiergummi";
    t["橡皮擦"] = "Radiergummi";
    t["橡皮擦(E)"] = "Radiergummi (E)";
    t["橡皮擦mask"] = "Radiermaske";
    t["橡皮擦合并"] = "Radier zusammenführen";
    t["水平翻转"] = "Horizontal spiegeln";
    t["油漆桶"] = "Fülleimer";
    t["浏览"] = "Durchsuchen";
    t["添加图层"] = "Ebene hinzufügen";
    t["渐变"] = "Verlauf";
    t["渐变(G)"] = "Verlauf (G)";
    t["滤镜"] = "Filter";
    t["点击设为编辑图层"] = "Klick = aktive Ebene";
    t["松开取消 / 拖动重排序"] = "Loslassen = Abbrechen / Ziehen = sortieren";
    t["画布"] = "Leinwand";
    t["画布设置"] = "Leinwandeinstellungen";
    t["画布已应用: "] = "Leinwand angewendet: ";
    t["画笔"] = "Pinsel";
    t["画笔(B)"] = "Pinsel (B)";
    t["白场"] = "Weißpunkt";
    t["直线"] = "Linie";
    t["矩形"] = "Rechteck";
    t["硬度"] = "Härte";
    t["磨皮"] = "Hautglättung";
    t["移动"] = "Bewegen";
    t["笔刷形状"] = "Pinselform";
    t["笔迹"] = "Strich";
    t["箭头"] = "Pfeil";
    t["类型"] = "Typ";
    t["粉笔"] = "Kreide";
    t["粘贴"] = "Einfügen";
    t["粘贴(剪贴板)"] = "Einfügen (Zwischenablage)";
    t["粘贴线框"] = "Drahtgitter einfügen";
    t["红润"] = "Rötung";
    t["线框(Q)"] = "Drahtgitter (Q)";
    t["线框内右键 — 菜单"] = "Drahtgitter Rechts — Menü";
    t["线框内左键拖拽 — 移动线框"] = "Drahtgitter links ziehen — Bewegen";
    t["线框内滚轮 — 缩放线框"] = "Drahtgitter Rad — Zoomen";
    t["线框合并"] = "Drahtgitter zusammenführen";
    t["线框去重"] = "Überlappungen entfernen";
    t["线框已合并"] = "Drahtgitter zusammengeführt";
    t["线框已去重"] = "Überlappungen entfernt";
    t["无重叠线框"] = "Keine überlappenden Drahtgitter";
    t["缩放原图"] = "Original skalieren";
    t["缩放图层"] = "Ebene skalieren";
    t["缩放步进"] = "Skalierungsschritt";
    t["美白"] = "Aufhellen";
    t["美颜"] = "Verschönerung";
    t["羽化"] = "Feder";
    t["背景"] = "Hintergrund";
    t["背景色"] = "Hintergrundfarbe";
    t["文字色"] = "Textfarbe";
    t["强调色"] = "Akzentfarbe";
    t["背景色选择器"] = "HG-Farbwähler";
    t["自动合并"] = "Auto zusammenführen";
    t["色彩平衡"] = "Farbbalance";
    t["色温"] = "Farbtemperatur";
    t["色相"] = "Farbton";
    t["色相/饱和度"] = "Farbton/Sättigung";
    t["色调"] = "Farbton";
    t["色阶"] = "Tonwertkorrektur";
    t["调光调色"] = "Licht & Farbe";
    t["起始色=前景色, 终止色=背景色"] = "Start=VG, Ende=HG";
    t["输入标注文字:"] = "Anmerkungstext:";
    t["连续"] = "Fortlaufend";
    t["连续填充"] = "Zusammenhängend füllen";
    t["退出编辑器"] = "Editor beenden";
    t["选区"] = "Auswahl";
    t["选择"] = "Auswählen";
    t["选择按键:"] = "Taste wählen:";
    t["选择颜色"] = "Farbe wählen";
    t["透明度"] = "Deckkraft";
    t["锁定"] = "Gesperrt";
    t["锐化"] = "Schärfen";
    t["锐化量"] = "Schärfungsgrad";
    t["隐藏"] = "Versteckt";
    t["预设画笔"] = "Preset-Pinsel";
    t["饱和度"] = "Sättigung";
    t["高光"] = "Glanzlichter";
    t["高度"] = "Höhe";
    t["高斯模糊"] = "Gaußscher Weichzeichner";
    t["魔术棒"] = "Zauberstab";
    t["魔术棒(W)"] = "Zauberstab (W)";
    t["黑场"] = "Schwarzpunkt";
    t["鼠标隐藏延迟(秒,最大=不隐藏)"] = "Maus ausblenden Verzögerung (s, max=nie)";

    // --- Phase 2: showToast keys ---
    t["保存失败: "] = "Speichern fehl: ";
    t["保存失败（文件可能被占用）"] = "Speichern fehl. (Datei evtl. gesperrt)";
    t["封面已保存到文件"] = "Cover in Datei gespeichert";
    t["已删除: "] = "Gelöscht: ";
    t["已复制: "] = "Kopiert: ";
    t["无 .lrc 歌词文件，请先下载歌词"] = "Keine .lrc, erst Lyrics herunterladen";
    t["歌词已保存到文件"] = "Lyrics gespeichert";
    t["正在保存内嵌封面..."] = "Speile eingebettetes Cover...";
    t["正在保存歌词..."] = "Speichere Lyrics...";

    // --- Phase 2b: additional UI keys ---
    t["声浪"] = "Airwave";
    t["声场"] = "Schallfeld";
    t["径向"] = "Radial";
    t["线性"] = "Linear";
    t["角度"] = "Winkel";

    // --- CLI output (非log命令行输出) ---
    t["CLI_HELP"] =
        "fcc %s (%s) — schlanker Bildbetrachter\n" "\n" "Verwendung:\n" "  fcc <Bildpfad|Verzeichnis> [Optionen]\n" "  fcc convert <Eingabe> <Ausgabe> [--quality N]   Format konvertieren (Erweiterung bestimmt Format, Animationen unterstützt)\n" "  fcc resize <Eingabe> <Ausgabe> <WxH|N%%|Wx|xH>   Größe ändern (WxH=exakt N%%=Prozent Wx/xH=eine Seite)\n" "  fcc rotate <Eingabe> <Ausgabe> <Grad> [--bg #RRGGBB]  Drehen (Vielfache von 90 verlustfrei / beliebiger Winkel)\n" "  fcc python <command>     Python-Skripte / pip-Verwaltung\n" "\n" "Optionen:\n" "  --convert <Ausgabepfad>  Formatkonvertierung (ohne UI), Erweiterung bestimmt das Format\n" "  --quality <N>            JPEG/WebP-Qualität 1-100 (Standard 95)\n" "  --gen-shader-cache [dir] Nativen HLSL-Cache vorkompilieren (für Installation/Build)\n" "  --gen-gl-shader-cache [dir] GL-Partikel-Shader-Cache vorkompilieren (für Installation/Build)\n" "  --shader_cache           Shader-Cache in .cache\\shader_cache neben der exe erstellen\n" "  --installer <Ziel>       Selbstextrahierenden Installer erzeugen (Dateien an exe angehängt, unkomprimiert)\n" "  --associate_file_types[=ext1,ext2,...]  Mediendateitypen zuordnen und beenden (ohne Argument = alle)\n" "  --unassociate_file_types Alle Mediendateizuordnungen entfernen und beenden\n" "  --desktop-wallpaper-off  Desktop-Hintergrundmodus deaktivieren und Systemhintergrund wiederherstellen, dann beenden (Deinstaller)\n" "  --shot <Ausgabe.png>     Screenshot-Modus\n" "  --screenshot             Bildschirmaufnahmemodus (globaler Hotkey)\n" "  --auto-test              Automatisierter Test (Insekten-Partikel-Rendering)\n" "  --test-all               Vollständige Testsuite\n" "  --log-positions          Positionen protokollieren\n" "  --no-exit                Nicht automatisch beenden\n" "  --cpu                    CPU-Softbody erzwingen (ohne FPS-Limit; Nachweis oben links)\n" "  --always-clothes         Nur Standbilder + erzwungener Vollbild-Stoff; nie flaches Bild zeigen, bevor Stoff bereit ist\n" "  -h, --help               Hilfe anzeigen\n" "\n" "Unterstützte Formate: PNG JPEG WebP BMP TIFF GIF TGA PCX AVIF WebM FCC CUR ANI XCUR ICO\n" "Konvertierungsziele: PNG JPEG BMP TGA WebP AVIF WebM GIF FCC CUR ANI XCUR ICO\n";
    // --- CLI convert/resize/rotate subcommands (#1582) ---
    t["错误: 源文件不存在: %s\n"] = "Fehler: Quelldatei nicht gefunden: %s\n";
    t["错误: 不支持编码此格式（仅 %s）: %s\n"] = "Fehler: Ausgabeformat nicht unterstützt (nur %s): %s\n";
    t["转换: %s → %s\n"] = "Konvertiere: %s → %s\n";
    t["错误: 帧变换失败\n"] = "Fehler: Bildtransformation fehlgeschlagen\n";
    t["  解码完成: %d帧 %dx%d\n"] = "  Dekodiert: %d Bilder %dx%d\n";
    t["  解码完成: %dx%d → %dx%d\n"] = "  Dekodiert: %dx%d → %dx%d\n";
    t["  解码完成: %dx%d\n"] = "  Dekodiert: %dx%d\n";
    t["  编码完成: %s (%lld bytes, %d帧GIF动画)\n"] = "  Kodiert: %s (%lld Bytes, %d-Bilder-GIF-Animation)\n";
    t["错误: 解码失败: %s\n"] = "Fehler: Dekodieren fehlgeschlagen: %s\n";
    t["错误: 无法创建文件\n"] = "Fehler: Datei kann nicht erstellt werden\n";
    t["用法: fcc convert <输入> <输出> [--quality N]\n"] = "Verwendung: fcc convert <Eingabe> <Ausgabe> [--quality N]\n";
    t["用法: fcc resize <输入> <输出> <WxH|N%%|Wx|xH>\n"] = "Verwendung: fcc resize <Eingabe> <Ausgabe> <WxH|N%%|Wx|xH>\n";
    t["用法: fcc rotate <输入> <输出> <角度> [--bg #RRGGBB]\n"] = "Verwendung: fcc rotate <Eingabe> <Ausgabe> <Grad> [--bg #RRGGBB]\n";
    t["错误: 参数不足\n"] = "Fehler: unzureichende Argumente\n";
    t["错误: --quality 取值范围 1-100\n"] = "Fehler: --quality muss zwischen 1 und 100 liegen\n";
    t["错误: 缺少尺寸参数\n"] = "Fehler: Größenargument fehlt\n";
    t["错误: 无效尺寸规格: %s\n"] = "Fehler: ungültige Größenangabe: %s\n";
    t["缩放: %s\n"] = "Größe ändern: %s\n";
    t["错误: 无效角度: %s\n"] = "Fehler: ungültiger Winkel: %s\n";
    t["错误: 无效颜色(需 #RRGGBB): %s\n"] = "Fehler: ungültige Farbe (#RRGGBB erforderlich): %s\n";
    t["错误: 旋转角度不能为0\n"] = "Fehler: Rotationswinkel darf nicht 0 sein\n";
    t["旋转: %.2f° (背景 #%02X%02X%02X)\n"] = "Drehen: %.2f° (Hintergrund #%02X%02X%02X)\n";
    t["声浪/声场设置"] = "Schallwellen-/Schallfeld-Einstellungen";
    t["错误: 无法加载 d3dcompiler（需 d3dcompiler_47.dll）\n"] = "Fehler: d3dcompiler konnte nicht geladen werden (d3dcompiler_47.dll erforderlich)\n";
    t["生成 shader cache → %s\n"] = "Shader-Cache wird erstellt → %s\n";
    t["完成: render %d, softbody %d, ripples %d  (合计 %d/%d, %.0f ms)\n"] = "Fertig: render %d, softbody %d, ripples %d  (gesamt %d/%d, %.0f ms)\n";
    t["生成 GL shader cache (粒子系统) → %s\\gl\\\n"] = "GL-Shader-Cache wird erstellt (Partikel) → %s\\gl\\\n";
    t["GL shader cache 完成: hits=%d misses=%d (%.0f ms)\n"] = "GL-Shader-Cache fertig: hits=%d misses=%d (%.0f ms)\n";
    t["GL shader cache 完成: hits=%d misses=%d\n"] = "GL-Shader-Cache fertig: hits=%d misses=%d\n";
    t["Atlas cache 已保存 → %s\n"] = "Atlas-Cache gespeichert → %s\n";
    t["Worley cache 已保存 → %s\n"] = "Worley-Cache gespeichert → %s\n";
    t["Perlin cache 已保存 → %s\n"] = "Perlin-Cache gespeichert → %s\n";
    t["Mesh cache 已保存 → %s\n"] = "Mesh-Cache gespeichert → %s\n";
    t["GL shader cache WARNING: 粒子系统初始化失败\n"] = "GL-Shader-Cache WARNUNG: Partikelsystem-Initialisierung fehlgeschlagen\n";
    t["GL shader cache WARNING: imgl3wInit 失败\n"] = "GL-Shader-Cache WARNUNG: imgl3wInit fehlgeschlagen\n";
    t["GL shader cache WARNING: 无法创建 GL 4.3 上下文\n"] = "GL-Shader-Cache WARNUNG: GL-4.3-Kontext konnte nicht erstellt werden\n";
    t["错误: 未指定输出目录, 也无法确定默认 shader_cache 目录\n"] = "Fehler: kein Ausgabeverzeichnis angegeben, Standard-shader_cache-Verzeichnis nicht ermittelbar\n";
    t["错误: glfwInit 失败\n"] = "Fehler: glfwInit fehlgeschlagen\n";
    t["错误: 无法创建 GL 4.3 上下文\n"] = "Fehler: GL-4.3-Kontext konnte nicht erstellt werden\n";
    t["错误: imgl3wInit 失败\n"] = "Fehler: imgl3wInit fehlgeschlagen\n";
    t["注册文件类型关联...\n"] = "Dateizuordnungen werden registriert...\n";
    t["文件类型关联完成\n"] = "Dateizuordnungen registriert\n";
    t["取消文件类型关联...\n"] = "Dateizuordnungen werden entfernt...\n";
    t["(FCC)是灵动浏览图片、视频，聆听音乐的快捷软件。\n本软件需关联相关文件格式才能发挥最大作用，关联后你可以直接在文件管理器中快速用本软件打开图片、音乐、视频文件。"] = "(FCC)は画像・動画の閲覧や音楽再生を軽快に行うソフトです。\nファイル形式の関連付けを行うと効果を最大限に発揮し、エクスプローラーから画像・音楽・動画を直接本ソフトで開けます。";
    t["AV1扩展安装完成, 重启软件后硬解生效"] = "AV1拡張のインストール完了。再起動後にハードウェアデコードが有効になります";
    t["Esc: 同时绑定「关闭弹出窗口」和「退出程序」。有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"] = "Esc: 「ポップアップを閉じる」と「プログラム終了」の両方に割り当て。ポップアップがある場合は閉じるのみ、なければプログラムを終了します";
    t["不再提示"] = "次回から表示しない";
    t["主题颜色"] = "テーマカラー";
    t["保存fcp时动画帧序列(anim.webp)压缩质量\n100=最高质量最大体积"] = "fcp保存時のアニメーションフレーム列(anim.avif)圧縮品質\n100=最高品質・最大サイズ";
    t["保存fcp时普通图层(avif/webp)压缩质量\n100=最高质量最大体积"] = "fcp保存時の通常レイヤー(avif/webp)圧縮品質\n100=最高品質・最大サイズ";
    t["保存失败, 已保留编辑模式"] = "保存失敗、編集モードを維持しました";
    t["元数据"] = "メタデータ";
    t["元数据已导入"] = "メタデータを取り込みました";
    t["全局压缩质量"] = "全体圧縮品質";
    t["全局插值"] = "全体補間";
    t["动画帧"] = "アニメーションフレーム";
    t["非动画帧"] = "非アニメーションフレーム";
    t["动画模式"] = "アニメーションモード";
    t["动画设置"] = "アニメーション設定";
    t["右键名称导出到文件"] = "名前を右クリックでファイルへエクスポート";
    t["右键绘制曲线: 线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] = "右ドラッグで曲線描画: ワイヤーフレーム表示中は右ドラッグでベジェ曲線を描画（右ボタン固定、変更不可）";
    t["右键长按: 线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] = "右長押し: ワイヤーフレーム表示中は右長押しで表示/非表示を切替（右ボタン固定、変更不可）";
    t["名称"] = "名前";
    t["均衡器"] = "イコライザー";
    t["安装AV1扩展"] = "AV1拡張をインストール";
    t["安装命令已执行, 窗口即将自动关闭…"] = "インストールコマンドを実行しました。ウィンドウはまもなく自動で閉じます…";
    t["导入文件"] = "ファイルを取り込む";
    t["已选%zu个动画帧"] = "%zu個のフレームを選択中";
    t["帧元数据导入失败: 图层已删除"] = "フレームメタデータの取り込み失敗: レイヤーは削除済み";
    t["帧元数据已导入"] = "フレームメタデータを取り込みました";
    t["帧压缩质量"] = "フレーム圧縮品質";
    t["帧时长(秒)"] = "フレーム時間(秒)";
    t["帮我安装"] = "インストールする";
    t["所有帧的默认插值方式(帧自身可单独覆盖)"] = "全フレームの既定補間方式（フレーム単位で上書き可）";
    t["打开为图层..."] = "レイヤーとして開く...";
    t["插值(下一帧)"] = "補間(次フレーム)";
    t["文件"] = "ファイル";
    t["文本"] = "テキスト";
    t["无"] = "なし";
    t["淡入"] = "フェードイン";
    t["无文件条目"] = "ファイル項目なし";
    t["无文本条目"] = "テキスト項目なし";
    t["暂不安装"] = "後でインストール";
    t["曲线拖拽时滚轮: 拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] = "曲線ドラッグ中のホイール: ドラッグ中にホイールで曲線サイズを拡縮（状況トリガー、変更不可）";
    t["未知曲目"] = "不明な曲";
    t["未选中动画帧图层"] = "アニメーションフレームレイヤーが未選択";
    t["本软件使用以下开源库：ImGui、GLFW、FreeType、nlohmann/json、mpv（LGPLv2.1+）。感谢开源社区的贡献。"] = "本ソフトは以下のオープンソースライブラリを使用しています：ImGui、GLFW、FreeType、nlohmann/json、mpv（LGPLv2.1+）。OSSコミュニティに感謝します。";
    t["本软件按\"原样\"提供，不附带任何明示或暗示的担保。作者不对因使用本软件而产生的任何直接或间接损失承担责任。"] = "本ソフトは\"現状有姿\"で提供され、明示・黙示の保証はありません。使用により生じた直接的・間接的損害について作者は責任を負いません。";
    t["检测到显卡具备AV1硬件加速能力, 但系统未安装\"AV1 Video Extension\"组件, AVIF图片/fcp动画的硬件加速解码尚未激活(当前为软件解码, 动画加载较慢)。\n安装此微软官方免费组件后即可自动启用硬解, 大幅提速。"] = "GPUはAV1ハードウェア加速に対応していますが、システムに\"AV1 Video Extension\"コンポーネントが未インストールのため、AVIF画像/fcpアニメのハードウェアデコードが無効です（現在ソフトウェアデコード、アニメ読み込みは低速）。\nこのMicrosoft公式無料コンポーネントをインストールすると自動的に有効化され、大幅に高速化します。";
    t["正在保存..."] = "保存中...";
    t["正在通过 winget 安装 AV1 Video Extension…(约10-60秒)"] = "wingetでAV1 Video Extensionをインストール中…（約10〜60秒）";
    t["添加文本"] = "テキストを追加";
    t["退出预览 (V)"] = "プレビュー終了 (V)";
    t["预览 (V)"] = "プレビュー (V)";
    t["预览模式: 看图模式显示fcp图片/动画\n动画帧不叠加, 从选中动画帧起播\n按V键或点击图片退出"] = "プレビューモード: 閲覧モードでfcp画像/アニメを表示\nフレームは重ねず、選択フレームから再生\nVキーまたは画像クリックで終了";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频播放等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] = "風吹吹は高性能な画像ビューアです。布物理演算、画像全体の布シミュレーション、そよ風エフェクト、動画再生などの高度な機能を備え、ImGuiとDirectX 11による滑らかな操作体験を提供します。";
    t["不支持的扩展名: "] = "Nicht unterstützte Erweiterung: ";
    t["文件类型关联已取消\n"] = "Dateizuordnungen entfernt\n";
    t["关闭桌面背景模式...\n"] = "Desktop-Hintergrundmodus wird deaktiviert...\n";
    t["桌面背景模式已关闭\n"] = "Desktop-Hintergrundmodus deaktiviert\n";
    t["粒子系统初始化: %s\n"] = "Partikelsystem-Initialisierung: %s\n";
    t["详见 C:\\Tools\\fcc\\particle_shader_error.txt\n"] = "Siehe C:\\Tools\\fcc\\particle_shader_error.txt\n";
    t["烟花 90 帧 update/render: OK\n"] = "Feuerwerk 90 Bilder update/render: OK\n";
    t["错误: %s\n"] = "Fehler: %s\n";
    t["错误: --edit-fcp-test 需要指定 .fcc 动画文件\n"] = "Fehler: --edit-fcp-test erfordert eine .fcc-Animationsdatei\n";
    t["错误: --convert 需要指定源图片路径\n"] = "Fehler: --convert erfordert einen Quellbildpfad\n";
    t["错误: --always-clothes 不支持音乐文件: %s\n"] = "Fehler: --always-clothes unterstützt keine Musikdateien: %s\n";
    t["错误: --always-clothes 不支持视频文件: %s\n"] = "Fehler: --always-clothes unterstützt keine Videodateien: %s\n";
    t["错误: --always-clothes 不支持动图 GIF: %s\n"] = "Fehler: --always-clothes unterstützt keine animierten GIFs: %s\n";
    t["MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n请在设置中启用MPV插件后重启程序。\n"] = "MPV-Plugin nicht verfügbar (fcc_mpv_plugin.dll), Medienwiedergabe nicht möglich: %s\nAktivieren Sie das MPV-Plugin in den Einstellungen und starten Sie neu.\n";
    t["MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n"] = "MPV-Plugin nicht verfügbar (fcc_mpv_plugin.dll), Medienwiedergabe nicht möglich: %s\n";
    t["错误: --always-clothes 未找到可做全图布料的静止图 (已排除视频/音乐/GIF): %s\n"] = "Fehler: --always-clothes fand kein für Vollbild-Stoff geeignetes Standbild (Video/Musik/GIF ausgeschlossen): %s\n";
    t["错误: --always-clothes 当前项无法做全图布料\n"] = "Fehler: --always-clothes: aktuelles Element nicht für Vollbild-Stoff geeignet\n";
    t["错误: 源文件不存在: %s\n"] = "Fehler: Quelldatei existiert nicht: %s\n";
    t["错误: 不支持编码此格式（仅 PNG/JPEG/BMP/TGA/WebP/AVIF/FCP/CUR/ANI/XCUR）: %s\n"] = "Fehler: Ausgabeformat nicht unterstützt (nur PNG/JPEG/BMP/TGA/WebP/AVIF/FCP/CUR/ANI/XCUR): %s\n";
    t["转换: %s → %s\n"] = "Konvertierung: %s → %s\n";
    t["错误: 解码失败: %s\n"] = "Fehler: Dekodieren fehlgeschlagen: %s\n";
    t["  解码完成: %d帧 %dx%d\n"] = "  Dekodiert: %d Bilder %dx%d\n";
    t["错误: ANI 编码失败\n"] = "Fehler: ANI-Kodierung fehlgeschlagen\n";
    t["错误: 无法创建文件\n"] = "Fehler: Datei konnte nicht erstellt werden\n";
    t["  编码完成: %s (%lld bytes, %d帧)\n"] = "  Kodiert: %s (%lld Bytes, %d Bilder)\n";
    t["警告: 动画帧提取失败，回退到单帧\n"] = "Warnung: Extraktion der Animationsbilder fehlgeschlagen, Rückfall auf Einzelbild\n";
    t["错误: Animated WebP 编码失败: %s\n"] = "Fehler: Animated-WebP-Kodierung fehlgeschlagen: %s\n";
    t["  编码完成: %s (%lld bytes, %d帧动画)\n"] = "  Kodiert: %s (%lld Bytes, %d-Bilder-Animation)\n";
    t["  编码完成: %s (%lld bytes, %d帧AVIF序列)\n"] = "  Kodiert: %s (%lld Bytes, %d-Bilder-AVIF-Sequenz)\n";
    t["错误: AVIF 序列编码失败\n"] = "Fehler: AVIF-Sequenzkodierung fehlgeschlagen\n";
    t["错误: FCP动画无有效帧层: %s\n"] = "Fehler: FCP-Animation hat keine gültigen Bildebenen: %s\n";
    t["  FCP解码完成: %d帧 %dx%d (fps=%.2f)\n"] = "  FCP dekodiert: %d Bilder %dx%d (fps=%.2f)\n";
    t["  音轨: %zu条音频 → %zu Opus包 (%.2fs, %s)\n"] = "  Audio: %zu Clips → %zu Opus-Pakete (%.2fs, %s)\n";
    t["动画循环"] = "Animation geloopt";
    t["音轨截断"] = "Audio abgeschnitten";
    t["  循环: 动画%.2fs 周期复用展开 → %.2fs (对齐音轨)\n"] = "  Schleife: %.2fs Animation wiederholt → %.2fs (an Audio angepasst)\n";
    t["错误: WebM 编码失败: %s\n"] = "Fehler: WebM-Kodierung fehlgeschlagen: %s\n";
    t["警告: FCP解析失败或非动画, 回退通用路径\n"] = "Warnung: FCP-Analyse fehlgeschlagen oder nicht animiert, Rückfall auf generischen Pfad\n";
    t["  编码完成: %s (%lld bytes, %d帧%s, %s)\n"] = "  Kodiert: %s (%lld Bytes, %d Bilder%s, %s)\n";
    t["+Opus音轨"] = "+Opus-Audio";
    t["  编码完成: %s (%lld bytes, %d帧, %s)\n"] = "  Kodiert: %s (%lld Bytes, %d Bilder, %s)\n";
    t["错误: 解码失败: %s (pixels=%p w=%d h=%d)\n"] = "Fehler: Dekodieren fehlgeschlagen: %s (pixels=%p w=%d h=%d)\n";
    t["  解码完成: %dx%d\n"] = "  Dekodiert: %dx%d\n";
    t["错误: %s: %s\n"] = "Fehler: %s: %s\n";
    t["  编码完成: %s (%lld bytes)\n"] = "  Kodiert: %s (%lld Bytes)\n";

    // --- CLI self-test output (自测输出) ---
    t["0.12s后R=%d应≈帧1(%d)"] = "R=%d nach 0,12s sollte ≈ Bild1(%d) sein";
    t["AV1硬件编码管线 (MF MFT + 自研AVIF muxer)"] = "AV1-Hardware-Encodier-Pipeline (MF MFT + eigener AVIF-Muxer)";
    t["AV1硬件解码管线 (MF AV1 MFT)"] = "AV1-Hardware-Dekodier-Pipeline (MF AV1 MFT)";
    t["AV双轨mux + audio track"] = "AV-Dual-Track-Mux + Audiospur";
    t["AV双轨视频解码"] = "AV-Dual-Track-Videodekodierung";
    t["Opus包数应30"] = "Opus-Paketanzahl sollte 30 sein";
    t["Opus包数应50"] = "Opus-Paketanzahl sollte 50 sein";
    t["[avif-selftest] hw-decode: %zu帧, avgDiff(硬解vs原图)=%.2f, soft=%s\n"] = "[avif-selftest] hw-decode: %zu Bilder, avgDiff(HW vs Original)=%.2f, soft=%s\n";
    t["[avif-selftest] hw-decode不可用, 跳过硬解用例(检测=%s)\n"] = "[avif-selftest] hw-decode nicht verfügbar, HW-Test übersprungen (erkannt=%s)\n";
    t["[avif-selftest] hw-enc init不可用(%s), 软编回退路径生效\n"] = "[avif-selftest] hw-enc-Init nicht verfügbar (%s), Software-Encoder-Rückfall aktiv\n";
    t["[avif-selftest] hw-enc: %zu字节 → 软解%d帧 avgDiff=%.2f\n"] = "[avif-selftest] hw-enc: %zu Bytes → Software-dekodiert %d Bilder avgDiff=%.2f\n";
    t["[avif-selftest] hw-enc: 软解%zu帧(期望%d)\n"] = "[avif-selftest] hw-enc: Software-dekodiert %zu Bilder (erwartet %d)\n";
    t["[avif-selftest] hw-encode不可用, 跳过硬编用例\n"] = "[avif-selftest] hw-encode nicht verfügbar, HW-Encode-Test übersprungen\n";
    t["[avif-selftest] hw-enc容器: %zu字节, 软解失败: %s\n"] = "[avif-selftest] hw-enc-Container: %zu Bytes, Software-Dekodierung fehlgeschlagen: %s\n";
    t["[avif-selftest] hw: %zu帧(期望%d)\n"] = "[avif-selftest] hw: %zu Bilder (erwartet %d)\n";
    t["[webm-selftest] 编码: %zu字节 (%s)\n"] = "[webm-selftest] kodiert: %zu Bytes (%s)\n";
    t["[webm-selftest] 音轨编码不可用: %s (跳过)\n"] = "[webm-selftest] Audiospur-Kodierung nicht verfügbar: %s (übersprungen)\n";
    t["[webm-selftest] 首帧: avgDiff=%.2f maxDiff=%d\n"] = "[webm-selftest] erstes Bild: avgDiff=%.2f maxDiff=%d\n";
    t["decodeAnimatedFrames(.fcc) 全帧导入"] = "decodeAnimatedFrames(.fcc) alle Bilder importiert";
    t["decodeAnimatedFrames(.fcc)帧数≠3"] = "decodeAnimatedFrames(.fcc) Bildanzahl ≠ 3";
    t["editor WebM循环('*'音频→帧序列循环5帧)"] = "Editor WebM-Schleife ('*'-Audio → Bildfolge zu 5 Bildern geloopt)";
    t["editor WebM端到端(帧级音频→A_OPUS音轨)"] = "Editor WebM Ende-zu-Ende (Bild-Audio → A_OPUS-Spur)";
    t["hasAudioMetadata()==false (音频条目丢失)"] = "hasAudioMetadata()==false (Audioeintrag verloren)";
    t["hasAudioTrack false (帧级音频未进webm)"] = "hasAudioTrack false (Bild-Audio nicht im WebM)";
    t["hw encode pipeline (环境无AV1 MFT能力, 已回退软编)"] = "HW-Encode-Pipeline (keine AV1-MFT-Fähigkeit, Software-Rückfall)";
    t["libavif无法解码自研muxer容器"] = "libavif kann den eigenen Muxer-Container nicht dekodieren";
    t["metadata.json(.fcc.json)内容不符"] = "metadata.json(.fcc.json) Inhalt stimmt nicht überein";
    t["multires anim frames (画布化序列保存+往返)"] = "multires anim frames (Canvas-serialisierte Speicherung + Roundtrip)";
    t["muxer循环复用展开(3帧0.6s→1.0s=5帧, 只编码3帧)"] = "Muxer-Schleifen-Replikation (3 Bilder 0,6s→1,0s=5, nur 3 kodiert)";
    t["saveFcpFile false (帧尺寸≠画布被拒)"] = "saveFcpFile false (Bildgröße ≠ Canvas abgelehnt)";
    t["saveFcpFile(带元数据) false"] = "saveFcpFile(mit Metadaten) false";
    t["saveFcpFile(带帧级元数据) false"] = "saveFcpFile(mit Bild-Metadaten) false";
    t["saveFcpFile(无anim) false"] = "saveFcpFile(ohne anim) false";
    t["保存文件读取失败"] = "Lesen der gespeicherten Datei fehlgeschlagen";
    t["元数据条目name/type/data不一致"] = "Metadateneintrag Name/Typ/Daten stimmen nicht überein";
    t["动画帧层属性/单独编码错误"] = "Fehler bei Animations-Bildebenen-Attributen / Einzelkodierung";
    t["动画序列编码失败"] = "Animationssequenz-Kodierung fehlgeschlagen";
    t["包数不符(应50)"] = "Paketanzahl falsch (sollte 50 sein)";
    t["合成R=%d 期望≈%d"] = "Komposit R=%d erwartet ≈%d";
    t["子集0.15s后R=%d应≈帧2(%d)"] = "Subset R=%d nach 0,15s sollte ≈ Bild2(%d) sein";
    t["子集帧数%d≠2"] = "Subset-Bildanzahl %d ≠ 2";
    t["子集循环未回帧0"] = "Subset-Schleife kehrte nicht zu Bild 0 zurück";
    t["尺寸/帧数不符"] = "Größe/Bildanzahl stimmt nicht überein";
    t["尺寸不符"] = "Größe stimmt nicht überein";
    t["帧内容不符"] = "Bildinhalt stimmt nicht überein";
    t["帧层数/属性/src序列引用不符"] = "Bildebenen-Anzahl/Attribute/src-Sequenz-Referenzen falsch";
    t["帧数%d≠%d"] = "Bildanzahl %d ≠ %d";
    t["帧数不符"] = "Bildanzahl stimmt nicht überein";
    t["帧数应5(复用展开)"] = "Bildanzahl sollte 5 sein (Schleifen-Replikation)";
    t["帧数应5(循环扩展)"] = "Bildanzahl sollte 5 sein (Schleifen-Erweiterung)";
    t["帧时长不符"] = "Bilddauer stimmt nicht überein";
    t["帧级元数据分发/往返不一致"] = "Bild-Metadaten-Verteilung/Roundtrip inkonsistent";
    t["应判定为动画"] = "sollte als animiert erkannt werden";
    t["往返帧数不符"] = "Roundtrip-Bildanzahl stimmt nicht überein";
    t["总长应=动画0.6s(截断)"] = "Gesamtlänge sollte = Animation 0,6s sein (abgeschnitten)";
    t["总长应=音轨1.0s"] = "Gesamtlänge sollte = Audio 1,0s sein";
    t["总长应=音轨1.0s(循环)"] = "Gesamtlänge sollte = Audio 1,0s sein (Schleife)";
    t["插值R=%d 期望≈%.1f"] = "interpoliert R=%d erwartet ≈%.1f";
    t["无元数据fcp应加载成功且items为空"] = "fcp ohne Metadaten sollte mit leeren items laden";
    t["混音器循环+帧级重触发"] = "Mixer-Schleife + Bild-Level-Neuauslösung";
    t["混音器循环模式('*'音轨1.0s为准)"] = "Mixer-Schleifenmodus ('*'-Audio 1,0s als Referenz)";
    t["混音器截断模式(音频1.0s→0.6s截断)"] = "Mixer-Abschneidemodus (Audio 1,0s→0,6s abgeschnitten)";
    t["画布尺寸错误"] = "Canvas-Größe falsch";
    t["硬编往返平均漂移>=12"] = "HW-Encode-Roundtrip-Durchschnittsdrift >= 12";
    t["硬解像素漂移过大"] = "Pixel-Drift der HW-Dekodierung zu groß";
    t["硬解帧数不符"] = "HW-Dekodier-Bildanzahl stimmt nicht überein";
    t["自研muxer输出非AVIF(ftyp校验失败)"] = "eigene Muxer-Ausgabe ist kein AVIF (ftyp-Prüfung fehlgeschlagen)";
    t["视频轨尺寸/帧数不符"] = "Videospur-Größe/Bildanzahl stimmt nicht überein";
    t["视频轨解码异常"] = "Videospur-Dekodierfehler";
    t["解码帧数不符"] = "dekodierte Bildanzahl stimmt nicht überein";
    t["读取失败"] = "Lesen fehlgeschlagen";
    t["起播帧R=%d≠帧2(%d)"] = "Startbild R=%d ≠ Bild2(%d)";
    t["造测试fcp失败"] = "Test-fcp konnte nicht erstellt werden";
    t["静态合成R=%d应≈首帧(%d)"] = "statisches Komposit R=%d sollte ≈ erstes Bild(%d) sein";
    t["非动画fcp误判为动画"] = "nicht-animiertes fcp fälschlich als animiert erkannt";
    t["首帧像素(%d,%d,%d)≠帧0"] = "Pixel des ersten Bildes (%d,%d,%d) ≠ Bild0";
  }

  // ---- Español (es_ES) ----
  {
    LanguageData &ld = m_languages["es_ES"];
    ld.code = "es_ES";
    ld.name = "Español";
    auto &t = ld.translations;
    t["已保存"] = "Guardado";
    t["输入文字"] = "Ingresar texto";
    t["预设"] = "Preajuste";
    t["字体"] = "Fuente";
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
    t["保存到文件元数据"] = "Guardar en metadatos del archivo";
    t["已保存到文件元数据"] = "Guardado en metadatos del archivo";
    t["保存失败"] = "Error al guardar";
    t["已添加圆形"] = "Círculo añadido";
    t["已添加曲线"] = "Curva añadida";
    t["已添加矩形线框"] = "Marco rectangular añadido";
    t["左键画线框"] = "Arrastrar-izquierda dibuja marco";
    t["矩形线框"] = "Marco rectangular";
    t["矩形线框 ( Ctrl )"] = "Marco rectangular ( Ctrl )";
    t["曲线精度"] = "Precisión de curva";
    t["开启后绘制矩形线框(4角直线边框)\n也可按住Ctrl键临时强制矩形线框"] = "Dibujar marco rectangular (4 esquinas rectas)\nMantener Ctrl para forzar temporalmente modo rectángulo";
    // Panel de parámetros físicos
    t["物理参数"] = "Parámetros físicos";
    t["全图物理参数"] = "Parámetros físicos globales";
    t["当前图片"] = "Imagen actual";
    t["重置为全局默认"] = "Restablecer a valores globales";
    t["清除本图参数"] = "Borrar parámetros de esta imagen";
    t["右键交互"] = "Interacción clic derecho";
    // 线框独立物理参数窗口
    t["线框物理参数"] = "Física de curva";
    t["局部物体属性"] = "Propiedades de objeto local";
    t["局部物体参数"] = "Parámetros de objeto local";
    t["物体属性"] = "Tipo de objeto";
    t["物体属性-地面"] = "Suelo";
    t["物体属性-水面"] = "Agua";
    t["物体属性-天空"] = "Cielo";
    t["物体属性-静物"] = "Accesorio";
    t["物体属性-布料"] = "Tela";
    t["物体属性-挂饰"] = "Adorno";
    t["物体属性-人脸"] = "Rostro";
    t["物体属性-树林"] = "Bosque";
    t["物体属性-草地"] = "Hierba";
    t["透视效果"] = "Perspectiva";
    t["0=俯视; 1=立看水平面, 底角20°等腰三角(下大上小且扁)"] =
        "0=cenital; 1=plano de agua, triángulo 20° (cerca grande, lejos plano)";
    t["线框"] = "Curva";
    t["启用独立物理参数"] = "Activar física independiente";
    t["质量系数"] = "Factor de masa";
    t["阻尼"] = "Amortiguación";
    t["距离刚度"] = "Rigidez de distancia";
    t["清除"] = "Borrar";
    t["未启用独立参数，使用全局/本图设置"] = "Parámetros independientes desactivados, usando ajustes globales/imagen";
    t["无图片可保存"] = "Sin imagen para guardar";
    t["解码失败"] = "Decodificación fallida";
    t["速退模式: 关"] = "Quick Exit: Off";
    t["速退模式：鼠标离图即退出"] = "Salida rápida: Cerrar al retirar el ratón";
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
    t["平移/旋转/缩放(M)"] = "Transform(M)";
    t["顺时针旋转90°"] = "Rotar horario 90°";
    t["逆时针旋转90°"] = "Rotar antihorario 90°";
    t["顺时针旋转1°"] = "Rotar horario 1°";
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
    t["速退模式"] = "Quick Exit Mode";
    t["关闭速退模式"] = "Disable Quick Exit";
    t["退出物体编辑"] = "Salir edición objeto";
    t["局部物体编辑"] = "Edición objeto local";
    t["物理模拟"] = "Simulación física";
    t["特效编辑"] = "Edición de efectos";
    t["退出特效编辑"] = "Salir edición de efectos";
    t["粒子系统编辑"] = "Edición de efectos";
    t["退出粒子编辑"] = "Salir edición de efectos";
    t["编辑图片"] = "Editar imagen";
    t["打开..."] = "Abrir...";
    t["右键画线框"] = "Clic derecho para dibujar";
    t["已添加椭圆"] = "Elipse añadida";
    t["视频截帧"] = "Captura de fotograma";
    t["Windows桌面背景"] = "Fondo de escritorio de Windows";
    t["克隆"] = "Clonar";
    t["适应"] = "Ajustar";
    t["拉伸"] = "Estirar";
    t["已设为 Windows 桌面背景"] = "Establecido como fondo de escritorio de Windows";
    t["已取消 Windows 桌面背景"] = "Fondo de escritorio de Windows cancelado";
    t["设为桌面背景失败"] = "Error al establecer el fondo de escritorio";
    t["无法设为桌面背景"] = "No se puede establecer como fondo de escritorio";
    t["留空=用户图片目录"] = "Vacío = carpeta Imágenes";
    t["浏览..."] = "Examinar...";
    t["复制文件"] = "Copiar archivo";
    t["格式转换"] = "Convertir formato";
    t["ON"] = "Sí";
    t["OFF"] = "No";
    t["OK"] = "OK";
    t["FAIL"] = "Fallo";
    t["删除文件"] = "Eliminar archivo";
    t["移入回收站"] = "Mover a la papelera";
    t["已复制"] = "Copiado";
    t["已删除"] = "Eliminado";
    t["设置"] = "Ajustes";
    t["添加"] = "Añadir";
    t["删除"] = "Quitar";
    t["按键中..."] = "Pulsa tecla...";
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
    t["Esc: 同时绑定「关闭弹出窗口」和「退出程序」。"
       "有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"] =
        "Esc: Doble asignación 'Cerrar popup' y 'Salir'. "
        "Cierra popup si hay uno abierto, sino sale";
    t["关闭弹出窗口（设置/物理参数/粒子面板）"] =
        "Cerrar popup (ajustes/física/partículas)";
    t["阴影开关"] = "Sombra";
    t["预加载数量"] = "Precarga";
    t["内嵌图片起始宽度"] = "Anchura imagen integrada";
    t["风吹吹默认显示宽度"] = "Anchura de pantalla FCC";
    t["布料开关"] = "Física local";
    t["重力加速度"] = "Gravedad";
    t["物理帧率"] = "FPS física";
    t["鼠标更新频率"] = "FPS ratón";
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
    t["全图布料开关"] = "Dinámico";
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
    t["声浪系统"] = "Sistema de onda sonora";
    t["声浪力度系数"] = "Coeficiente de fuerza sonora";
    t["声浪基础力度"] = "Fuerza base de onda sonora";
    t["声浪持续时间"] = "Duración de onda sonora";
    t["声浪波纹波长"] = "Longitud de onda de ondulación sonora";
    t["声浪波纹频率"] = "Frecuencia de ondulación sonora";
    t["律动力度倍率"] = "Mult. fuerza de groove";

    t["重低音力度倍率"] = "Mult. fuerza de bajos";
    t["全图气动倍率"] = "Mult. impulso aéreo global";
    t["声浪效果"] = "Efecto de onda sonora";
    t["声浪##airwave"] = "Onda sonora##airwave";
    t["全图气动"] = "Impulso aéreo global";
    t["恢复默认"] = "Restablecer valores";
    t["力度系数"] = "Coeficiente de fuerza";
    t["持续时间"] = "Duración";
    t["波纹波长"] = "Longitud de onda de ondulación";
    t["方向"] = "Dirección";
    t["低音能量"] = "Energía de bajos";
    t["声浪力度"] = "Fuerza de onda sonora";
    t["综合强度"] = "Intensidad general";
    t["律动"] = "Groove";
    t["重低音"] = "Explosión de bajos";
    t["声浪监控面板"] = "Panel de monitoreo de onda sonora";
    t["声浪方向"] = "Dirección de onda sonora";
    t["力度方向"] = "Dirección de fuerza";
    t["气动方向"] = "Dirección aérea";
    t["律动力度"] = "Fuerza de groove";

    t["重低音力度"] = "Fuerza de bajos";
    t["波纹频率"] = "Frecuencia de ondulación";
    t["已加载插件"] = "Plugins cargados";
    t["  无"] = "  Ninguno";
    t["设置改变即时生效，Esc关闭"] = "Cambios al instante, Esc para cerrar";
    // Keybind — Settings category
    t["打开/关闭设置界面"] = "Abrir/cerrar ajustes";
    t["打开/关闭键鼠设置界面"] = "Abrir/cerrar ajustes de teclado/ratón";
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
    t["默认速退模式"] = "Default quick exit mode";
    t["默认滚轮模式"] = "Modo de rueda predeterminado";
    t["小图跳过阈值"] = "Umbral img pequeña";
    t["右键长按判定(秒)"] = "Mantener clic der.(s)";
    t["贝塞尔控制点数"] = "Puntos Bézier";
    t["控制点半径"] = "Radio manija";
    t["速退长按(秒)"] = "Quick exit hold(s)";
    t["长按上限(秒)"] = "Mantener máx.(s)";
    t["贝塞尔曲线"] = "Curva Bézier";
    t["恢复默认"] = "Restaurar predeterminado";
    t["关于"] = "Acerca de";
    t["关于 风吹吹"] = "Acerca de FCC";
    t["软件简介"] = "Descripción";
    t["主要特性"] = "Características";
    t["版权声明"] = "Derechos de autor";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频"
      "播放"
      "等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] =
        "Fan See See es un visor de imágenes de alto rendimiento con física de cuerpo "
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
    t["多语言界面（中/英/日/法/德/西）"] =
        "IU multilingüe (CN/EN/JP/FR/DE/ES)";
    t["插件系统，纯DLL第三方扩展"] =
        "Sistema de plugins, extensiones DLL puras de terceros";
    t["文件关联，支持图片和视频格式"] =
        "Asociación de archivos, formatos de imagen y vídeo";
    t["版权所有 © 2024-2026 风吹吹 (Fan See See)。保留所有权利。"] =
        "Copyright © 2024-2026 Fan See See. Todos los derechos reservados.";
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
    t["顶置: 开"] = "Fijo: Sí";
    t["顶置: 关"] = "Fijo: No";
    // #1782 幻灯片模式（信息栏播放/暂停按钮）
    t["幻灯片: 开"] = "Presentación: Activada";
    t["幻灯片: 关"] = "Presentación: Desactivada";
    t["幻灯片"] = "Presentación";
    t["幻灯片间隔(秒)"] = "Intervalo presentación(s)";
    t["播放/暂停"] = "Reproducir/Pausar";
    // #7822 特效级别开关
    t["特效:无"] = "Efectos: Ninguno";
    t["特效:低"] = "Efectos: Bajo";
    t["特效:中"] = "Efectos: Medio";
    t["特效:高"] = "Efectos: Alto";
    t["特效:自动"] = "Efectos: Auto";
    t["当前:高"] = "Actual: Alto";
    t["当前:中"] = "Actual: Medio";
    t["当前:低"] = "Actual: Bajo";
    t["当前:无"] = "Actual: Ninguno";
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
    t["界面字体"] = "Fuente interfaz";
    t["界面字号"] = "Tamaño fuente interfaz";
    t["歌词颜色"] = "Color letras";
    t["阴影颜色"] = "Color sombra";
    t["顺时针微调10度"] = "Hor. fino 10°";
    t["顺时针旋转1度"] = "Rot. hor. 1°";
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
    t["导航到第一张图片"] = "Ir a la primera imagen";
    t["导航到最后一张图片"] = "Ir a la última imagen";
    t["往前跳转列表的1/10"] = "Saltar atrás 1/10 de la lista";
    t["往后跳转列表的1/10"] = "Saltar adelante 1/10 de la lista";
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
    t["切换速退模式"] = "Toggle quick exit (S)";
    t["删除所有曲线"] = "Eliminar todas curvas";
    t["鼠标在控制点上时开关局部物体参数"] = "Alternar parámetros de objeto local (sobre punto de control)";
    t["打开/关闭全图物理参数"] = "Abrir/cerrar parámetros físicos globales";
    t["删除选中曲线"] = "Eliminar curva (Shift+D)";
    t["删除曲线"] = "Eliminar curva";
    t["删除控制点"] = "Eliminar punto de control";
    t["添加控制点"] = "Añadir punto de control";
    t["自动匹配轮廓"] = "Ajustar al contorno";
    t["已匹配轮廓"] = "Contorno ajustado";
    t["图像像素不可用"] = "Píxeles de imagen no disponibles";
    t["自动匹配轮廓 #%d"] = "Ajuste contorno #%d";
    t["粒度"] = "Granularidad";
    t["匹配中..."] = "Coincidencia...";
    t["色相权重"] = "Peso de tono";
    t["饱和度权重"] = "Peso de saturación";
    t["明度权重"] = "Peso de brillo";
    t["色相差异计入轮廓判定的强度\n色相环距离对明暗变化稳定\n对症亮度相近但颜色不同的弱对比边界"] = "Intensidad de la diferencia de tono en el ajuste del contorno\nLa distancia en el círculo cromático es estable ante cambios de brillo\nPara bordes de bajo contraste: brillo similar, color distinto";
    t["饱和度差异计入轮廓判定的强度\n区分浓色与淡色/灰白边界"] = "Intensidad de la diferencia de saturación en el ajuste del contorno\nDistingue bordes vivos/pálidos y gris-blanco";
    t["明度(HSV的V)差异计入轮廓判定的强度\n与亮度容差互补的明暗维度"] = "Intensidad de la diferencia de valor (V de HSV) en el ajuste del contorno\nDimensión claro-oscuro complementaria a la tolerancia";
    t["确认"] = "Confirmar";
    t["与种子点颜色的相似度阈值\n值越大匹配范围越广"] = "Umbral de similitud de color con el punto semilla\nMás alto = rango de coincidencia más amplio";
    t["匹配区域边缘柔化半径(像素)\n值越大轮廓越平滑"] = "Radio de suavizado de bordes de la zona (px)\nMás alto = contorno más suave";
    t["以原线框为基准中心缩放并在偏移位置匹配轮廓\n0.50=原样匹配\n减小=向内收缩匹配(0=收缩至消失)\n增大=向外扩张匹配(1=扩张至全图)"] = "Escala el marco original alrededor de su centro y ajusta el contorno en la posición desplazada\n0.50 = coincidir sin cambios\nReducir = contraer hacia adentro (0 = encoger hasta desaparecer)\nAumentar = expandir hacia afuera (1 = hasta la imagen completa)";
    t["轮廓简化容差(像素)\n值越小控制点越多(细节丰富)\n值越大控制点越少(更平滑)"] = "Tolerancia de simplificación (px)\nBajo = más puntos de control (detalle)\nAlto = menos puntos (más suave)";
    t["匹配失败 — 调整容差或缩放参数"] = "Fallo — ajusta la tolerancia o el zoom";
    t["应用"] = "Aplicar";
    t["恢复默认"] = "Predeterminado";
    t["编辑器"] = "Editor";
    t["看图"] = "Visor";
    t["吸附"] = "fijado";
    t["控制点"] = "puntos";
    t["关闭"] = "Cerrar";
    t["删除控制点(锚点)"] = "Eliminar punto de control (ancla)";
    t["添加控制点(锚点)"] = "Añadir punto de control (ancla)";
    t["控制点已删除"] = "Punto de control eliminado";
    t["控制点已添加"] = "Punto de control añadido";
    t["无可重做"] = "Nada que rehacer";
    t["精度"] = "Precisión";
    t["控制轮廓曲率精度\n值越小→控制点越多(细节丰富)\n值越大→控制点越少(更平滑)"] = "Precisión de curvatura del contorno\nBajo = más puntos (detalle)\nAlto = menos puntos (suave)";
    t["剪切曲线"] = "Cortar curva";
    // renderer + video panel
    t[" [视频]"] = " [Vídeo]";
    t[" [动图]"] = " [GIF]";
    t["  音量:%d%%"] = "  Vol:%d%%";
    t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1fs (%d%%)";
    t["  速度:%.0f%%"] = "  Veloc:%.0f%%";
    t["  EDSR:处理中..."] = "  EDSR:Procesando...";

    t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:速退  R:旋转  B:显隐  "
      "D:删除  Esc:退出"] =
        "Rueda:Zoom  ←→:Naveg  Der:Curva  Izq:Arrastrar  S:Residente  R:Rotar  "
        "B:Mostrar  D:Borrar  Esc:Salir";
    t["风吹吹 v1.0"] = "Fan See See v1.0";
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
    // Ecualizador
    t["声道平衡"] = "Balance de canales";
    t["左"] = "I";
    t["右"] = "D";
    t["中"] = "C";
    t["关闭字幕"] = "Subtítulos Desactivados";
    t["多声道 5.1"] = "Multicanal 5.1";
    t["立体声 2.0"] = "Estéreo 2.0";
    t["立体声 2.0"] = "Estéreo 2.0";
    // 音乐封面选择
    t["风吹吹"] = "Fan See See";
    t["内嵌"] = "Integrado";
    t["外部"] = "Externo";
    t["加载..."] = "Cargar...";
    // 歌词
    t["显示歌词"] = "Mostrar letra";
    t["隐藏歌词"] = "Ocultar letra";
    t["无歌词"] = "Sin letra";
    t["下载歌词"] = "Descargar letra";
    t["保存为内嵌歌词"] = "Guardar como letra incrustada";
    // Missing translations
    t["  未发现插件"] = "  No se encontraron plugins";
    t["交互与缩放"] = "Interacción y zoom";
    t["全图布料增强"] = "Refuerzo de tela completa";
    t["全部"] = "Todos";
    t["自动"] = "Auto";
    t["启动时自动注册"] = "Registrar automáticamente al iniciar";
    t["设置文件关联"] = "Configurar asociación de archivos";
    t["(FCC)是灵动浏览图片、视频，聆听音乐的快捷软件。\n"
      "本软件需关联相关文件格式才能发挥最大作用，"
      "关联后你可以直接在文件管理器中快速用本软件打开图片、音乐、视频文件。"] =
        "(FCC) es una aplicación ágil para explorar imágenes y vídeos y "
        "disfrutar de la música. Asocia los formatos de archivos correspondientes "
        "para sacarles el máximo provecho — una vez asociados, podrás abrir "
        "rápidamente archivos de imagen, música y vídeo en el Explorador con "
        "este programa.";
    t["当前未加载媒体插件，仅可关联图片文件"] =
        "Plugin de medios no cargado; solo se pueden asociar archivos de imagen";
    t["一键关联"] = "Asociar todo";
    t["打开设置"] = "Abrir ajustes";
    t["下次再说"] = "Más tarde";

    t["图片"] = "Imagen";
    t["多语言界面（中/英/日/法/德/西/繁）"] = "Interfaz multilingüe (CN/EN/JP/FR/DE/ES/TW)";
    t["始终置顶"] = "Siempre visible";
    t["已启用"] = "Activado";
    t["已禁用"] = "Desactivado";
    t["恢复默认##bezier"] = "Restablecer##bezier";
    t["恢复默认##cloth"] = "Restablecer##cloth";
    t["恢复默认##cloth_inter"] = "Restablecer##cloth_inter";
    t["恢复默认##display"] = "Restablecer##display";
    t["恢复默认##fullcloth"] = "Restablecer##fullcloth";
    t["恢复默认##fullcloth_inter"] = "Restablecer##fullcloth_inter";
    t["恢复默认##interaction"] = "Restablecer##interaction";
    t["恢复默认##media"] = "Restablecer##media";
    t["恢复默认##wind"] = "Restablecer##wind";
    t["等待物理就绪再显示首图"] = "Esperar física antes de mostrar primera imagen";
    t["视频截帧保存目录"] = "Directorio de captura de frames de video";
    t["视频面板自动隐藏"] = "Ocultar auto. panel de video";
    t["重启后生效"] = "Surte efecto tras reiniciar";
    t["音乐"] = "Música";
    t["音乐模式禁止速退"] = "Salida rápida desactivada en modo música";
    t["音乐模式禁止滚轮切换"] = "Cambio con rueda desactivado en modo música";
    t["音乐视频"] = "Música y video";
    t["音乐面板自动隐藏"] = "Ocultar auto. panel de música";
    // Keybind binding display names
    t["Ctrl+滚轮上"] = "Ctrl+Rueda arriba";
    t["Ctrl+滚轮下"] = "Ctrl+Rueda abajo";
    t["Shift+滚轮上"] = "Shift+Rueda arriba";
    t["Shift+滚轮下"] = "Shift+Rueda abajo";
    t["Alt+滚轮上"] = "Alt+Rueda arriba";
    t["Alt+滚轮下"] = "Alt+Rueda abajo";
    t["Alt+左键"] = "Alt+Clic izquierdo";
    t["Shift+右键"] = "Shift+Clic derecho";
    t["F1 (固定)"] = "F1 (Fijo)";
    t["F10 (固定)"] = "F10 (Fijo)";
    // Keybind action descriptions & help texts
    t["切换全屏（同双击左键，三态循环）"] = "Pantalla completa (doble clic izq., ciclo tri-estado)";
    t["切换粒子效果面板"] = "Mostrar/ocultar panel de partículas";
    t["切换性能面板"] = "Mostrar/ocultar panel de rendimiento";
    t["性能面板"] = "Rendimiento";
    t["帧率"] = "FPS";
    t["帧耗时"] = "Tiempo de frame";
    t["柔体后端"] = "Backend softbody";
    t["性能面板: 开"] = "Perf: ON";
    t["性能面板: 关"] = "Perf: OFF";
    t["快捷键可在键鼠设置中修改 (默认 Ctrl+P)"] =
        "Atajo editable en Ajustes teclado/ratón (por defecto Ctrl+P)";
    t["线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] = "Arrastrar clic derecho dibuja curva Bézier con overlay visible (fijo, no modificable)";
    t["线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] = "Mantener clic derecho alterna visibilidad del overlay (fijo, no modificable)";
    t["拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] = "Rueda redimensiona curva durante arrastre (contextual, no modificable)";
    t["有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"] = "Cierra ventana emergente si abierta, sino cierra el programa";
    // Particle panel
    t["粒子效果"] = "Efectos de partículas";
    t["未命名"] = "Sin nombre";
    t["未知预设"] = "Preset desconocido";
    t["未知"] = "Desconocido";
    t["自定义预设"] = "Preset personalizado";
    t["自定义"] = "Personalizado";
    t["暂无粒子配置"] = "Sin configuración de partículas";
    t["配置 %d: %s"] = "Config %d: %s";
    t["环境参数"] = "Parámetros de entorno";
    t["风力"] = "Fuerza del viento";
    t["风向"] = "Dirección del viento";
    t["湍流"] = "Turbulencia";
    t["最大粒子数"] = "Número máx. de partículas";
    t["发射位置"] = "Posición de emisión";
    t["全图"] = "Imagen completa";
    t["顶部"] = "Arriba";
    t["底部"] = "Abajo";
    t["逆风侧"] = "Lado contra el viento";
    t["固定位置"] = "Posición fija";
    t["位置模式"] = "Modo de posición";
    t["位置X"] = "Posición X";
    t["位置Y"] = "Posición Y";
    t["粒子参数"] = "Parámetros de partículas";
    t["默认"] = "Predeterminado";
    t["随机"] = "Aleatorio";
    t["变体1"] = "Variante1"; t["变体2"] = "Variante2"; t["变体3"] = "Variante3";
    t["变体4"] = "Variante4"; t["变体5"] = "Variante5"; t["变体6"] = "Variante6";
    t["变体7"] = "Variante7"; t["变体8"] = "Variante8"; t["变体9"] = "Variante9";
    t["变体10"] = "Variante10";
    t["模型分类"] = "Clase de modelo";
    t["发射形状"] = "Forma de emisión";
    t["质量"] = "Masa";
    t["风感度"] = "Sensibilidad al viento";
    t["大小"] = "Tamaño";
    t["寿命(秒)"] = "Vida útil(s)";
    t["发射率(/秒)"] = "Tasa de emisión(/s)";
    t["音效音量"] = "Volumen SFX";
    t["烟花升空/爆炸/碎裂音效总音量"] = "Volumen maestro de SFX de fuegos artificiales";
    t["颜色"] = "Color";
    t["外部风力叠加"] = "Superposición de viento externo";
    t["微风系数"] = "Coeficiente de brisa";
    t["声浪系数"] = "Coeficiente de onda sonora";
    t["碰撞"] = "Colisión";
    t["像素碰撞"] = "Colisión por píxel";
    t["落叶"] = "Hoja"; t["花瓣"] = "Pétalo"; t["蒲公英"] = "Diente de león";
    t["纸片"] = "Papel"; t["火星"] = "Chispa"; t["飞鸟"] = "Pájaro";
    t["雪花"] = "Copo"; t["雨"] = "Lluvia"; t["冰雹"] = "Granizo";
    t["闪电"] = "Relámpago"; t["火焰"] = "Llama"; t["蒸汽"] = "Vapor";
    t["云雾"] = "Nube"; t["蒸汽/云雾"] = "Nube";
    t["烟雾"] = "Humo"; t["烟花"] = "Fuegos artificiales";
    t["水花"] = "Salpicadura"; t["水波"] = "Onda";
    t["昆虫"] = "Insecto";
    t["标准"] = "Estándar";
    // VFX panel labels
    t["特效参数"] = "Parámetros VFX";
    t["雨痕长度"] = "Longitud racha";
    t["水花强度"] = "Salpicadura";
    t["蓬松度"] = "Esponjosidad";
    t["闪光"] = "Destello";
    t["翻滚"] = "Giro";
    t["分叉"] = "Ramificación";
    t["火焰强度"] = "Intensidad fuego";
    t["热度"] = "Calor";
    t["云雾密度"] = "Densidad nube";
    t["柔软度"] = "Suavidad";
    t["升腾"] = "Ascenso";
    t["烟雾密度"] = "Densidad humo";
    t["升腾速度"] = "Vel. de ascenso";
    t["扩散速度"] = "Velocidad de expansión";
    t["暗度"] = "Oscuridad";
    t["扩散"] = "Dispersión";
    t["强度"] = "Intensidad";
    t["细节"] = "Detalle";
    t["次级"] = "Secundario";
    // Particle model variant names
    t["柳叶"] = "Sauce";
    t["枫叶"] = "Arce";
    t["竹叶"] = "Bambú";
    t["梧桐叶"] = "Sycamore";
    t["常春藤"] = "Ivy";
    t["银杏叶"] = "Ginkgo";
    t["桑叶"] = "Mulberry";
    t["樱桃叶"] = "Cherry";
    t["橡树叶"] = "Oak";
    t["桦树叶"] = "Birch";
    t["玫瑰"] = "Rosa";
    t["樱花"] = "Cerezo";
    t["桃花"] = "Melocotón";
    t["玉兰花"] = "Magnolia";
    t["茉莉花"] = "Jazmín";
    t["彼岸花"] = "SpiderLily";
    t["菊花"] = "Chrysanthemum";
    t["风信子"] = "Hyacinth";
    t["月见草"] = "EveningPrimrose";
    t["茶花"] = "Camellia";
    t["梅花"] = "PlumBlossom";
    t["腊梅"] = "Wintersweet";
    t["枝状晶"] = "Dendrite";
    t["扇形板"] = "SectorPlate";
    t["针柱晶"] = "Needle";
    t["星状板"] = "StellarPlate";
    t["卡通星"] = "CartoonStar";
    t["蓬松雪"] = "Fluffy";
    t["几何晶"] = "Geometric";
    t["符文晶"] = "RuneCrystal";
    t["螺旋冰"] = "SpiralIce";
    t["棱光莲"] = "PrismLotus";
    t["水蒸气01"] = "Steam01";
    t["水蒸气02"] = "Steam02";
    t["毒气01"] = "Toxic01";
    t["毒气02"] = "Toxic02";
    t["水汽白云"] = "VaporCloud";
    t["棉花白云"] = "CottonCloud";
    t["乌云01"] = "DarkCloud01";
    t["乌云02"] = "DarkCloud02";
    t["雾气01"] = "Mist01";
    t["雾气02"] = "Mist02";
    // Variantes de humo (v58)
    t["沸腾水汽"] = "Vapor hirviente";
    t["温泉水汽"] = "Vapor termal";
    t["蒸汽熨斗"] = "Plancha de vapor";
    t["桑拿热雾"] = "Bruma de sauna";
    t["温泉热雾"] = "Bruma termal";
    t["火山酸雾"] = "Vaho volcánico";
    t["炊烟袅袅"] = "Humo de chimenea";
    t["浓密黑烟"] = "Humo negro";
    t["香炉青烟"] = "Humo de incienso";
    t["蜡烛余烟"] = "Humo de vela";
    // Variantes de insectos
    t["闪蝶"] = "Morpho";
    t["凤蝶"] = "Papilio";
    t["粉蝶"] = "Pieris";
    t["斑蝶"] = "Monarca";
    t["蜜蜂"] = "Abeja";
    t["甲虫"] = "Escarabajo";
    t["蜻蜓"] = "Libélula";
    t["豆娘"] = "Caballito del diablo";
    t["炫彩蝶"] = "Mariposa brillante";
    t["小精灵"] = "Pixie";
    // #7926 Variantes de chispas
    t["光点"] = "Punto de luz";
    t["星芒"] = "Estrella";
    t["十字光"] = "Cruz";
    t["螺旋屑"] = "Espiral";
    t["六角星"] = "Estrella hexa";
    t["萤火虫"] = "Luciérnaga";
    t["熔滴"] = "Gota fundida";
    t["电弧"] = "Arco";
    t["流星"] = "Meteoro";
t["光斑"] = "Mancha luminosa";
    // #1679 Variantes de aves
    t["雀"] = "Gorrión";
    t["燕"] = "Golondrina";
    t["鹰"] = "Águila";
    t["雁"] = "Ganso";
    t["鹤"] = "Grulla";
    t["鸽群"] = "Bandada de palomas";
    t["雀群"] = "Bandada de gorriones";
    t["雁阵"] = "V de gansos";
    t["海鸥"] = "Gaviotas";
    t["火烈鸟"] = "Flamencos";
    t["圆砾"] = "Round";
    t["扁盘"] = "Disk";
    t["六棱"] = "Hex";
    t["菱晶"] = "Diamond";
    t["粗砾"] = "Cluster";
    t["细霰"] = "Graupel";
    t["巨块"] = "Chunk";
    t["纺锤"] = "Spindle";
    t["切面"] = "Facet";
    t["双晶"] = "Twin";
    t["云地直闪"] = "CloudGround";
    t["分叉云地"] = "ForkedCG";
    t["云间横闪"] = "CloudCloud";
    t["珠闪"] = "Bead";
    t["面闪"] = "Sheet";
    t["紫电"] = "Purple";
    t["青电"] = "Cyan";
    t["球闪"] = "Ball";
    t["多回击"] = "MultiStroke";
    t["蛛网闪"] = "Spider";
    t["篝火"] = "Campfire";
    t["火炬"] = "Torch";
    t["炉火"] = "Furnace";
    t["野火"] = "Wildfire";
    t["烛火"] = "Candle";
    t["喷枪火焰"] = "Blowtorch";
    t["白热核"] = "WhiteHot";
    t["余烬"] = "Embers";
    t["喷射火舌"] = "Jet";
    t["喷射方向"] = "Dirección del chorro";
    t["火焰喷射方向; 12=向上. 根部沿此方向喷出, 尾部逐渐上飘 (喷枪火焰几乎不飘, 喷射火舌按强度维持方向)"] = "Dirección del chorro de llama; 12=arriba. La base se expulsa en esta dirección, la cola asciende gradualmente (la llama del soplete apenas deriva, el chorro de llama mantiene la dirección según la intensidad)";
    t["地火丛"] = "Ground";
    t["金球绽放"] = "Esfera dorada";
    t["闪烁半球"] = "Hemisferio flash";
    t["盘旋喷泉"] = "Fuente espiral";
    t["彩闪绽放"] = "Destello de color";
    t["大椰树"] = "Palmera";
    t["满天星"] = "Cielo estrellado";
    t["橙盘旋"] = "Espiral naranja";
    t["盘龙升天"] = "Dragón ascendente";
    t["蓝球绽放"] = "Esfera azul";
    t["黄闪半球"] = "Hemisferio amarillo";
    // Particle panel extras (params/tooltips)
    t["烟花个数"] = "Núm. fuegos";
    t["同时存在的烟花场数(升空至爆花消散); 爆星/曳尾不另占名额"] =
        "Espectáculos simultáneos (ascenso hasta que se apaga); estrellas/estelas no cuentan";
    t["视角(俯→仰)"] = "Vista (Cenital→Arriba)";
    t["大小(随机上限)"] = "Tamaño (tope aleatorio)";
    t["实际大小在 上限×30% ~ 上限 之间随机"] =
        "Tamaño real aleatorio entre 30% y 100% del tope";
    t["爆星寿命系数(不影响crackle); 默认1"] =
        "Factor de vida de estrellas (no crackle); por defecto 1";
    t["下落速度(px/s)"] = "Vel. de caída (px/s)";
    t["不透明度"] = "Opacidad";
    t["飞行速度"] = "Vel. de vuelo";
    t["1=原速, 2=默认(×2), 最大10"] = "1=base, 2=defecto (×2), máx. 10";
    t["分支概率"] = "Prob. de rama";
    t["Branching — 中点处分叉概率, 默认0.80"] =
        "Branching — probabilidad de bifurcación en el punto medio, defecto 0.80";
    t["递归深度"] = "Profundidad recursiva";
    t["Detail — 中点位移递归层数, 默认7"] =
        "Detail — profundidad de desplazamiento medio, defecto 7";
    t["抖动幅度"] = "Amplitud de temblor";
    t["Displacement — 中点垂直偏移, 默认100"] =
        "Displacement — desplazamiento vertical medio, defecto 100";
    t["线条粗细"] = "Grosor de línea";
    t["Thickness — 电弧线宽, 默认2"] = "Thickness — ancho del arco, defecto 2";
    t["光晕颜色"] = "Color de brillo";
    t["Glow Color — 电弧光晕色; 主颜色用下方色相 (Core Color)"] =
        "Glow Color — brillo del arco; color del núcleo con Hue abajo";
    t["主颜色"] = "Color principal";
    t["密度"] = "Densidad";
    t["雨丝粗细"] = "Grosor de racha";
    t["水花大小"] = "Tamaño de salpicadura";
    t["水面远近"] = "Distancia de agua";
    t["折射幅度"] = "Refracción";
    t["涟漪强度"] = "Fuerza de onda";
    t["晶透"] = "Claridad";
    t["晶面锐度"] = "Nitidez de faceta";
    t["不规则度"] = "Irregularidad";
    t["爆点亮度"] = "Brillo de estallido";
    t["曳尾"] = "Estela";
    t["余烬闪烁"] = "Destello de brasas";
    t["体积"] = "Volumen";
    t["变化速度"] = "Vel. de cambio";
    t["光照水平角度"] = "Azimut luz";
    t["光照俯仰角度"] = "Inclinación luz";
    t["光照强度"] = "Intensidad luz";
    t["环境光系数"] = "Coef. ambiente";
    t["环境光=全图平均色×此系数, 0=暗, 0.8=默认, 1=亮"] =
        "Ambiente = color medio de la imagen × este coeficiente; 0=oscuro, 0.8=defecto, 1=claro";
    t["光源水平旋转 0-360°: 0°=左亮, 90°=上亮, 180°=右亮, 270°=下亮"] =
        "Rotación de luz 0-360°: 0°=izquierda iluminada, 90°=arriba, 180°=derecha, 270°=abajo";
    t["光照模式 0-360°: 0°=正面全亮, 90°=上方亮(方向光), 180°=逆光边缘亮, 270°=全暗"] =
        "Modo de iluminación 0-360°: 0°=frente totalmente iluminado, 90°=arriba (direccional), 180°=bordes a contraluz, 270°=oscuro";
    t["0=纯环境光, 1=默认(方向光+环境光), 2=强方向光对比"] =
        "0=solo ambiente, 1=defecto (direccional + ambiente), 2=fuerte contraste direccional";
    t["自定义颜色"] = "Color personalizado";
    t["关闭时使用粒子默认颜色. 随机模型时颜色始终忽略"] =
        "Desactivado = colores por defecto. Siempre ignorado en modo Aleatorio";
    t["法线贴图"] = "Mapa normal";
    t["星尘"] = "Polvo de estrellas";
    t["各向异性"] = "Anisotropía";
    t["掠射角边缘散射光效. 关闭=无散射"] = "Dispersión de borde en ángulo rasante. Desactivado = sin dispersión";
    t["翅膀频率"] = "Freq. aleteo";
    t["发光强度"] = "Brillo";
    t["鼠标吸引"] = "Atracción ratón";
    t["翅膀扇动频率(Hz). 蝴蝶/仙子默认3, 甲虫20, 蜜蜂30"] =
        "Frecuencia de aleteo (Hz). Mariposa/Hada defecto 3, Escarabajo 20, Abeja 30";
    t["昆虫自发光强度. 虚幻种类默认1.0, 其他种类默认0(设置后生效)"] =
        "Intensidad emisiva del insecto. Especies de fantasía defecto 1.0, otras defecto 0 (surte efecto al ajustar)";
    t["正值吸引(昆虫绕鼠标飞行), 负值驱散. 绝对值=影响半径(图片半宽的倍数)"] =
        "Positivo atrae (los insectos orbitan el cursor), negativo dispersa. Valor absoluto = radio de influencia (× mitad de la anchura de imagen)";
    t["程序化生成的法线贴图, 影响高光和各向异性的方向性效果"] =
        "Mapa normal procedimental, afecta reflejos y direccionalidad anisotrópica";
    t["随机同时种类"] = "Tipos aleatorios máx.";
    t["随机模型时, 画面上同时存在的烟花种类上限"] =
        "Máx. tipos de fuegos simultáneos en modo Aleatorio";
    t["衰减速度"] = "Vel. de atenuación";
    t["越大消失越快; 0=永不衰减, 0.80=默认, 顶格≈1秒平复"] =
        "Mayor = desaparece antes; 0=nunca, 0.80=defecto, máx ≈1s";
    t["升腾速度: 烟柱上升快慢(0~10, 默认2); 扩散速度: 烟团放大快慢"] =
        "Ascenso: rapidez de subida de la columna de humo (0-10, defecto 2); Dispersión: rapidez de crecimiento del penacho";
    t["透视效果"] = "Perspectiva";
    t["0=俯视圆波; 1=全图透视, 波纹压扁为宽8×高1 (不限制区域/高度)"] =
        "0=círculos cenitales; 1=perspectiva a pantalla completa, ondas 8×1 (sin límite de zona/altura)";
    t["波纹速度"] = "Velocidad de ondas";
    t["波纹传播速度倍率; 1=标准速度, 越大扩散越快"] =
        "Velocidad de propagación; 1=estándar, mayor=más rápido";
    t["全图水波不发射粒子; 在图上移动/点击产生水波"] =
        "Ondas a pantalla completa sin partículas; mueve/clic en la imagen";
    t["在图上移动/点击鼠标产生水波"] = "Mueve/haz clic en la imagen para crear ondas";
    t["内部平流: 0=冻结, 0.5=缓滚, 1.5=翻涌 (非粒子闪现)"] =
        "Advección interna: 0=congelado, 0.5=lento, 1.5=agitado (no parpadeo de partículas)";
    t["激活"] = "Activar";
    t["新增"] = "Añadir";
    t["改名"] = "Renombrar";
    t["保存为预设"] = "Guardar como preset";


    // --- Missing translations added (auto-generated) ---
    t["  [编辑] %s | %s:%dx%d | %s:%zu"] = "  [Editar] %s | %s:%dx%d | %s:%zu";
    t["Ctrl+右键点击 — 魔术棒自动轮廓"] = "Ctrl+Clic derecho — Varita auto contorno";
    t["Ctrl+左键点击 — 选择程序窗口"] = "Ctrl+Clic izquierdo — Seleccionar ventana";
    t["ESC — 取消退出"] = "ESC — Cancelar/Salir";
    t["Enter — 复制到剪贴板"] = "Enter — Copiar al portapapeles";
    t["FPS模式"] = "Modo FPS";
    t["Gamma"] = "Gamma";
    t["H — 开关帮助窗口"] = "H — Alternar ayuda";
    t["HDR"] = "HDR";
    t["不保存"] = "No guardar";
    t["亮度"] = "Brillo";
    t["亮度/对比度"] = "Brillo/Contraste";
    t["亮眼"] = "Aclarar ojos";
    t["作为蒙版"] = "Como máscara";
    t["使用前景色"] = "Usar color frontal";
    t["保存"] = "Guardar";
    t["保存为内嵌封面"] = "Guardar como portada integrada";
    t["保存为文件"] = "Guardar a archivo";
    t["保存完成"] = "Guardado completo";
    t["保存确认##EdSaveDlg"] = "Confirmar guardado##EdSaveDlg";
    t["安装"] = "Instalar";
    t["点击安装"] = "Haz clic para instalar";
    t["安装选项"] = "Opciones de instalación";
    t["预生成缓存（加速首次启动）"] = "Pre-generar cachés (primer inicio más rápido)";
    t["安装后预编译 HLSL/GL 着色器缓存与粒子贴图缓存"] = "Precompilar cachés de shaders HLSL/GL y de texturas de partículas tras la instalación";
    t["关联媒体文件类型"] = "Asociar tipos de archivos multimedia";
    t["创建桌面快捷方式"] = "Crear acceso directo en el escritorio";
    t["注册截屏热键 Ctrl+Alt+X"] = "Registrar atajo de captura Ctrl+Alt+X";
    t["图片格式"] = "Formatos de imagen";
    t["视频格式"] = "Formatos de vídeo";
    t["音乐格式"] = "Formatos de música";
    t["全不选"] = "Deseleccionar todo";
    t["许可协议"] = "Acuerdo de licencia";
    t["用户协议"] = "Acuerdo de usuario";
    t["同意并继续"] = "Aceptar y continuar";
    t["退出"] = "Salir";
    t["正在安装..."] = "Instalando...";
    t["提取文件"] = "Extrayendo archivos";
    t["生成缓存"] = "Generando cachés";
    t["关联文件类型"] = "Asociando tipos de archivos";
    t["快捷方式与注册表"] = "Accesos directos y registro";
    t["安装完成！"] = "¡Instalación completada!";
    t["已成功安装到你的计算机。"] = "se ha instalado correctamente.";
    t["安装失败"] = "Error de instalación";
    t["安装选项###SelfInstWizard"] = "Opciones de instalación###SelfInstWizard";
    t["保持宽高比"] = "Mantener proporción";
    t["全选"] = "Seleccionar todo";
    t["删除mask"] = "Eliminar máscara";
    t["删除全部线框"] = "Eliminar todos los marcos";
    t["删除图层"] = "Eliminar capa";
    t["删除线框"] = "Eliminar marco";
    t["前景色"] = "Color frontal";
    t["前景色选择器"] = "Selector color frontal";
    t["剪切"] = "Cortar";
    t["剪切mask"] = "Cortar máscara";
    t["剪切线框"] = "Cortar marco";
    t["半径"] = "Radio";
    t["原图位置"] = "Posición original";
    t["反相"] = "Invertir";
    t["反相（Shift）"] = "Invertir (Shift)";
    t["反选"] = "Invertir";
    t["取消 (ESC)"] = "Cancelar (ESC)";
    t["取色"] = "Recoger color";
    t["取色器"] = "Cuentagotas";
    t["取色器(I)"] = "Cuentagotas (I)";
    t["另存为"] = "Guardar como";
    t["另存为..."] = "Guardar como...";
    t["可见"] = "Visible";
    t["右键功能"] = "Función clic derecho";
    t["右键拖拽 — 画贝塞尔曲线线框"] = "Arrastrar derecho — Dibujar marco Bézier";
    t["合并"] = "Combinar";
    t["向下合并"] = "Combinar hacia abajo";
    t["启用屏幕截屏全局热键"] = "Activar captura de pantalla";
    t["喷枪"] = "Aerógrafo";
    t["噪点"] = "Ruido";
    t["噪点量"] = "Cantidad de ruido";
    t["图层"] = "Capa";
    t["图层##EdRight"] = "Capas##EdRight";
    t["图层已锁定"] = "Capa bloqueada";
    t["圆形"] = "Redondo";
    t["垂直翻转"] = "Voltear vertical";
    t["填充"] = "Rellenar";
    t["复制"] = "Copiar";
    t["复制到剪贴板 (Enter)"] = "Copiar al portapapeles (Enter)";
    t["复制图层"] = "Duplicar capa";
    t["复制线框"] = "Copiar marco";
    t["复原"] = "Restablecer";
    t["套索"] = "Lazo";
    t["字号"] = "Tamaño de fuente";
    t["完成"] = "Listo";
    t["容差"] = "Tolerancia";
    t["宽度"] = "Ancho";
    t["对比度"] = "Contraste";
    t["局部物理参数"] = "Parámetros física local";
    t["屏幕截屏"] = "Captura de pantalla";
    t["屏幕截屏全局热键"] = "Captura de pantalla";
    t["工具"] = "Herramientas";
    t["左键=前景色 右键=背景色"] = "Izq=frente  Der=fondo";
    t["左键拖动=移动图层\n滚轮=缩放图层(以鼠标位置为中心)\n滑动条=旋转图层"] = "Izq arrastrar=Mover capa\nRueda=Zoom (centrado cursor)\nDeslizador=Rotar";
    t["左键拖拽 — 矩形线框"] = "Arrastrar izq — Marco rect";
    t["左键移动/滚轮缩放"] = "Izq mover/Rueda zoom";
    t["左键移动/滚轮缩放/滑动条旋转"] = "Izq mover/Rueda zoom/Deslizador rot.";
    t["已剪切选区"] = "Selección cortada";
    t["已取消 桌面背景"] = "Fondo de escritorio eliminado";
    t["已复制到剪贴板"] = "Copiado al portapapeles";
    t["已复制选区"] = "Selección copiada";
    t["已粘贴"] = "Pegado";
    t["已粘贴剪贴板图像"] = "Imagen portapapeles pegada";
    t["已设为 桌面背景"] = "Establecido como fondo de escritorio";
    t["帧"] = "Fotograma";
    t["帧率上限180"] = "Límite FPS 180";
    t["平移"] = "Pan";
    t["平移(H)"] = "Pan (H)";
    t["开启: 擦除效果作用于所有图层(含原图)\n关闭: 仅擦除画笔图层, 不影响原图"] = "ON: Borrar afecta todas capas (incl. original)\nOFF: Solo capa pincel, original sin cambios";
    t["开启或按住Shift键时, 画出的线框带反相属性(橙色显示)\n反相线框从mask区域中挖孔\n图层内正相和反相线框可嵌套"] = "Cuando Shift presionado, marco tiene propiedad inversa (naranja)\nMarcos inversos perforan la máscara\nMarcos directo/inverso se pueden anidar";
    t["当前快捷键: Ctrl+Alt+X (默认)。按下热键启动屏幕截屏工具。"] = "Actual: Ctrl+Alt+X (predet.). Pulse para capturar.";
    t["按下热键启动屏幕截屏工具。可自由组合修饰键和按键。"] = "Pulse para capturar. Modificadores y tecla libremente combinables.";
    t["当前截屏热键"] = "Hotkey de captura actual";
    t["恢复"] = "Restaurar";
    t["打开系统编辑器"] = "Abrir editor del sistema";
    t["换画笔"] = "Cambiar pincel";
    t["控制点左键拖拽 — 移动控制点"] = "Punto control arrastrar izq — Mover";
    t["搜索字体..."] = "Buscar fuente...";
    t["撤销 (Ctrl+Z)"] = "Deshacer (Ctrl+Z)";
    t["擦除原图像素"] = "Borrar píxeles originales";
    t["放置的文字作为蒙版图层\n功能同线框蒙版, 可反选\n同类蒙版自动合并"] = "Texto colocado se vuelve capa máscara\nIgual que máscara marco, soporta inversión\nMáscaras del mismo tipo se combinan auto";
    t["文字"] = "Texto";
    t["文字蒙版合并"] = "Combinar máscara texto";
    t["文字蒙版合并(反选)"] = "Combinar máscara texto (invertir)";
    t["斜条"] = "Diagonal";
    t["旋转图层"] = "Rotar capa";
    t["无属性"] = "Sin propiedades";
    t["无限制"] = "Ilimitado";
    t["明度"] = "Luminosidad";
    t["是否保存对图片的修改？"] = "¿Guardar cambios?";
    t["暗角"] = "Viñeta";
    t["曝光"] = "Exposición";
    t["更改截屏热键键位"] = "Cambiar hotkey captura";
    t["未锁定"] = "Desbloqueado";
    t["标注"] = "Anotación";
    t["标注工具"] = "Herramienta anotación";
    t["椭圆"] = "Elipse";
    t["橡皮"] = "Borrador";
    t["橡皮擦"] = "Borrador";
    t["橡皮擦(E)"] = "Borrador (E)";
    t["橡皮擦mask"] = "Máscara borrador";
    t["橡皮擦合并"] = "Borrador combinar";
    t["水平翻转"] = "Voltear horizontal";
    t["油漆桶"] = "Cubo de pintura";
    t["浏览"] = "Examinar";
    t["添加图层"] = "Añadir capa";
    t["渐变"] = "Degradado";
    t["渐变(G)"] = "Degradado (G)";
    t["滤镜"] = "Filtros";
    t["点击设为编辑图层"] = "Clic para capa activa";
    t["松开取消 / 拖动重排序"] = "Soltar = cancelar / arrastrar = reordenar";
    t["画布"] = "Lienzo";
    t["画布设置"] = "Ajustes de lienzo";
    t["画布已应用: "] = "Lienzo aplicado: ";
    t["画笔"] = "Pincel";
    t["画笔(B)"] = "Pincel (B)";
    t["白场"] = "Punto blanco";
    t["直线"] = "Línea";
    t["矩形"] = "Rectángulo";
    t["硬度"] = "Dureza";
    t["磨皮"] = "Piel suave";
    t["移动"] = "Mover";
    t["笔刷形状"] = "Forma de pincel";
    t["笔迹"] = "Trazo";
    t["箭头"] = "Flecha";
    t["类型"] = "Tipo";
    t["粉笔"] = "Tiza";
    t["粘贴"] = "Pegar";
    t["粘贴(剪贴板)"] = "Pegar (portapapeles)";
    t["粘贴线框"] = "Pegar marco";
    t["红润"] = "Enrojecer";
    t["线框(Q)"] = "Marco (Q)";
    t["线框内右键 — 菜单"] = "Marco clic der — Menú";
    t["线框内左键拖拽 — 移动线框"] = "Marco arrastrar izq — Mover marco";
    t["线框内滚轮 — 缩放线框"] = "Marco rueda — Zoom marco";
    t["线框合并"] = "Combinar marco";
    t["线框去重"] = "Recortar solapamientos";
    t["线框已合并"] = "Marcos combinados";
    t["线框已去重"] = "Solapamientos recortados";
    t["无重叠线框"] = "Sin marcos superpuestos";
    t["缩放原图"] = "Escalar original";
    t["缩放图层"] = "Escalar capa";
    t["缩放步进"] = "Paso de escala";
    t["美白"] = "Blanquear";
    t["美颜"] = "Belleza";
    t["羽化"] = "Difuminar";
    t["背景"] = "Fondo";
    t["背景色"] = "Color de fondo";
    t["文字色"] = "Color de texto";
    t["强调色"] = "Color de acento";
    t["背景色选择器"] = "Selector color fondo";
    t["自动合并"] = "Auto combinar";
    t["色彩平衡"] = "Balance de color";
    t["色温"] = "Temperatura";
    t["色相"] = "Tono";
    t["色相/饱和度"] = "Tono/Saturación";
    t["色调"] = "Tinte";
    t["色阶"] = "Niveles";
    t["调光调色"] = "Luz y color";
    t["起始色=前景色, 终止色=背景色"] = "Inicio=frente, Fin=fondo";
    t["输入标注文字:"] = "Ingresar anotación:";
    t["连续"] = "Continuo";
    t["连续填充"] = "Relleno continuo";
    t["退出编辑器"] = "Salir del editor";
    t["选区"] = "Selección";
    t["选择"] = "Seleccionar";
    t["选择按键:"] = "Seleccionar tecla:";
    t["选择颜色"] = "Seleccionar color";
    t["透明度"] = "Opacidad";
    t["锁定"] = "Bloqueado";
    t["锐化"] = "Enfocar";
    t["锐化量"] = "Cantidad de enfoque";
    t["隐藏"] = "Oculto";
    t["预设画笔"] = "Pinceles predefinidos";
    t["饱和度"] = "Saturación";
    t["高光"] = "Altas luces";
    t["高度"] = "Alto";
    t["高斯模糊"] = "Desenfoque gaussiano";
    t["魔术棒"] = "Varita mágica";
    t["魔术棒(W)"] = "Varita mágica (W)";
    t["黑场"] = "Punto negro";
    t["鼠标隐藏延迟(秒,最大=不隐藏)"] = "Retraso ocultar ratón (s, máx=nunca)";

    // --- Phase 2: showToast keys ---
    t["保存失败: "] = "Error al guardar: ";
    t["保存失败（文件可能被占用）"] = "Error (archivo en uso)";
    t["封面已保存到文件"] = "Portada guardada";
    t["已删除: "] = "Eliminado: ";
    t["已复制: "] = "Copiado: ";
    t["无 .lrc 歌词文件，请先下载歌词"] = "Sin .lrc, descarga letras primero";
    t["歌词已保存到文件"] = "Letras guardadas";
    t["正在保存内嵌封面..."] = "Guardando portada...";
    t["正在保存歌词..."] = "Guardando letras...";

    // --- Phase 2b: additional UI keys ---
    t["声浪"] = "Onda";
    t["声场"] = "Campo sonoro";
    t["径向"] = "Radial";
    t["线性"] = "Lineal";
    t["角度"] = "Ángulo";

    // --- CLI output (非log命令行输出) ---
    t["CLI_HELP"] =
        "fcc %s (%s) — visor de imágenes ligero\n" "\n" "Uso:\n" "  fcc <ruta de imagen|directorio> [opciones]\n" "  fcc convert <entrada> <salida> [--quality N]   Convertir formato (la extensión decide el formato, animaciones admitidas)\n" "  fcc resize <entrada> <salida> <WxH|N%%|Wx|xH>   Redimensionar (WxH=tamaño exacto N%%=porcentaje Wx/xH=un lado)\n" "  fcc rotate <entrada> <salida> <ángulo> [--bg #RRGGBB]  Rotar (múltiplos de 90 sin pérdida / ángulo arbitrario)\n" "  fcc python <command>     Scripts Python / gestión de pip\n" "\n" "Opciones:\n" "  --convert <salida>       Conversión de formato (sin UI), la extensión decide el formato\n" "  --quality <N>            Calidad JPEG/WebP 1-100 (por defecto 95)\n" "  --gen-shader-cache [dir] Precompilar caché HLSL nativa (para instalación/build)\n" "  --gen-gl-shader-cache [dir] Precompilar caché GL de shaders de partículas (para instalación/build)\n" "  --shader_cache           Generar caché en .cache\\shader_cache junto al exe\n" "  --installer <destino>    Generar autoinstalador (archivos añadidos al exe, sin compresión)\n" "  --associate_file_types[=ext1,ext2,...]  Asociar tipos de archivo multimedia y salir (sin argumento = todos)\n" "  --unassociate_file_types Quitar todas las asociaciones de archivos multimedia y salir\n" "  --desktop-wallpaper-off  Desactivar modo fondo de escritorio y restaurar el fondo del sistema, luego salir (desinstalador)\n" "  --shot <salida.png>      Modo captura\n" "  --screenshot             Modo captura de pantalla (atajo global)\n" "  --auto-test              Prueba automatizada (render de partículas de insectos)\n" "  --test-all               Suite completa de pruebas\n" "  --log-positions          Registrar posiciones\n" "  --no-exit                No salir automáticamente\n" "  --cpu                    Forzar soft body por CPU (sin límite de FPS; evidencia arriba a la izquierda)\n" "  --always-clothes         Solo imágenes fijas + tela de imagen completa forzada; nunca mostrar imagen plana hasta que la tela esté lista\n" "  -h, --help               Mostrar ayuda\n" "\n" "Formatos admitidos: PNG JPEG WebP BMP TIFF GIF TGA PCX AVIF WebM FCC CUR ANI XCUR ICO\n" "Destinos de conversión: PNG JPEG BMP TGA WebP AVIF WebM GIF FCC CUR ANI XCUR ICO\n";
    // --- CLI convert/resize/rotate subcommands (#1582) ---
    t["错误: 源文件不存在: %s\n"] = "Error: el archivo de origen no existe: %s\n";
    t["错误: 不支持编码此格式（仅 %s）: %s\n"] = "Error: formato de salida no admitido (solo %s): %s\n";
    t["转换: %s → %s\n"] = "Convirtiendo: %s → %s\n";
    t["错误: 帧变换失败\n"] = "Error: falló la transformación del fotograma\n";
    t["  解码完成: %d帧 %dx%d\n"] = "  Decodificado: %d fotogramas %dx%d\n";
    t["  解码完成: %dx%d → %dx%d\n"] = "  Decodificado: %dx%d → %dx%d\n";
    t["  解码完成: %dx%d\n"] = "  Decodificado: %dx%d\n";
    t["  编码完成: %s (%lld bytes, %d帧GIF动画)\n"] = "  Codificado: %s (%lld bytes, animación GIF de %d fotogramas)\n";
    t["错误: 解码失败: %s\n"] = "Error: fallo al decodificar: %s\n";
    t["错误: 无法创建文件\n"] = "Error: no se puede crear el archivo\n";
    t["用法: fcc convert <输入> <输出> [--quality N]\n"] = "Uso: fcc convert <entrada> <salida> [--quality N]\n";
    t["用法: fcc resize <输入> <输出> <WxH|N%%|Wx|xH>\n"] = "Uso: fcc resize <entrada> <salida> <WxH|N%%|Wx|xH>\n";
    t["用法: fcc rotate <输入> <输出> <角度> [--bg #RRGGBB]\n"] = "Uso: fcc rotate <entrada> <salida> <grados> [--bg #RRGGBB]\n";
    t["错误: 参数不足\n"] = "Error: faltan argumentos\n";
    t["错误: --quality 取值范围 1-100\n"] = "Error: --quality debe estar entre 1 y 100\n";
    t["错误: 缺少尺寸参数\n"] = "Error: falta el argumento de tamaño\n";
    t["错误: 无效尺寸规格: %s\n"] = "Error: especificación de tamaño no válida: %s\n";
    t["缩放: %s\n"] = "Redimensionar: %s\n";
    t["错误: 无效角度: %s\n"] = "Error: ángulo no válido: %s\n";
    t["错误: 无效颜色(需 #RRGGBB): %s\n"] = "Error: color no válido (se necesita #RRGGBB): %s\n";
    t["错误: 旋转角度不能为0\n"] = "Error: el ángulo de rotación no puede ser 0\n";
    t["旋转: %.2f° (背景 #%02X%02X%02X)\n"] = "Rotar: %.2f° (fondo #%02X%02X%02X)\n";
    t["声浪/声场设置"] = "Ajustes de onda sonora / campo sonoro";
    t["错误: 无法加载 d3dcompiler（需 d3dcompiler_47.dll）\n"] = "Error: no se pudo cargar d3dcompiler (se requiere d3dcompiler_47.dll)\n";
    t["生成 shader cache → %s\n"] = "Generando caché de shaders → %s\n";
    t["完成: render %d, softbody %d, ripples %d  (合计 %d/%d, %.0f ms)\n"] = "Hecho: render %d, softbody %d, ripples %d  (total %d/%d, %.0f ms)\n";
    t["生成 GL shader cache (粒子系统) → %s\\gl\\\n"] = "Generando caché GL de shaders (partículas) → %s\\gl\\\n";
    t["GL shader cache 完成: hits=%d misses=%d (%.0f ms)\n"] = "Caché GL de shaders lista: hits=%d misses=%d (%.0f ms)\n";
    t["GL shader cache 完成: hits=%d misses=%d\n"] = "Caché GL de shaders lista: hits=%d misses=%d\n";
    t["Atlas cache 已保存 → %s\n"] = "Caché Atlas guardada → %s\n";
    t["Worley cache 已保存 → %s\n"] = "Caché Worley guardada → %s\n";
    t["Perlin cache 已保存 → %s\n"] = "Caché Perlin guardada → %s\n";
    t["Mesh cache 已保存 → %s\n"] = "Caché Mesh guardada → %s\n";
    t["GL shader cache WARNING: 粒子系统初始化失败\n"] = "Caché GL de shaders AVISO: fallo al inicializar partículas\n";
    t["GL shader cache WARNING: imgl3wInit 失败\n"] = "Caché GL de shaders AVISO: fallo imgl3wInit\n";
    t["GL shader cache WARNING: 无法创建 GL 4.3 上下文\n"] = "Caché GL de shaders AVISO: no se pudo crear el contexto GL 4.3\n";
    t["错误: 未指定输出目录, 也无法确定默认 shader_cache 目录\n"] = "Error: no se especificó directorio de salida, directorio shader_cache predeterminado no disponible\n";
    t["错误: glfwInit 失败\n"] = "Error: fallo glfwInit\n";
    t["错误: 无法创建 GL 4.3 上下文\n"] = "Error: no se pudo crear el contexto GL 4.3\n";
    t["错误: imgl3wInit 失败\n"] = "Error: fallo imgl3wInit\n";
    t["注册文件类型关联...\n"] = "Registrando asociaciones de archivos...\n";
    t["文件类型关联完成\n"] = "Asociaciones de archivos registradas\n";
    t["取消文件类型关联...\n"] = "Quitando asociaciones de archivos...\n";
    t["(FCC)是灵动浏览图片、视频，聆听音乐的快捷软件。\n本软件需关联相关文件格式才能发挥最大作用，关联后你可以直接在文件管理器中快速用本软件打开图片、音乐、视频文件。"] = "(FCC) is a nimble app for browsing images and videos and listening to music.\nFile type associations unlock its full potential — after associating, you can open images, music and video files with this app directly from File Explorer.";
    t["AV1扩展安装完成, 重启软件后硬解生效"] = "AV1 extension installed. Restart the app to enable hardware decoding";
    t["Esc: 同时绑定「关闭弹出窗口」和「退出程序」。有弹出窗口时仅关闭窗口，无弹出窗口时退出程序"] = "Esc: bound to both \"close popup\" and \"exit program\". Closes the popup if one is open, otherwise exits the program";
    t["不再提示"] = "Don't show again";
    t["主题颜色"] = "Theme color";
    t["保存fcp时动画帧序列(anim.webp)压缩质量\n100=最高质量最大体积"] = "Compression quality of the animation frame sequence (anim.avif) when saving fcp\n100 = best quality, largest size";
    t["保存fcp时普通图层(avif/webp)压缩质量\n100=最高质量最大体积"] = "Compression quality of normal layers (avif/webp) when saving fcp\n100 = best quality, largest size";
    t["保存失败, 已保留编辑模式"] = "Save failed, edit mode kept";
    t["元数据"] = "Metadata";
    t["元数据已导入"] = "Metadata imported";
    t["全局压缩质量"] = "Global compression quality";
    t["全局插值"] = "Global interpolation";
    t["动画帧"] = "Animation frame";
    t["非动画帧"] = "Non-animation frame";
    t["动画模式"] = "Animation mode";
    t["动画设置"] = "Animation settings";
    t["右键名称导出到文件"] = "Right-click a name to export to file";
    t["右键绘制曲线: 线框可见时右键拖拽绘制贝塞尔曲线（始终绑定右键，不可修改）"] = "Right-click to draw curves: when the wireframe is visible, right-drag to draw a Bézier curve (always bound to the right button, not remappable)";
    t["右键长按: 线框可见时右键长按切换线框显示/隐藏（始终绑定右键，不可修改）"] = "Right-click long press: when the wireframe is visible, long-press the right button to toggle its visibility (always bound to the right button, not remappable)";
    t["名称"] = "Name";
    t["均衡器"] = "Equalizer";
    t["安装AV1扩展"] = "Install AV1 extension";
    t["安装命令已执行, 窗口即将自动关闭…"] = "Install command launched, the window will close automatically…";
    t["导入文件"] = "Import file";
    t["已选%zu个动画帧"] = "%zu animation frames selected";
    t["帧元数据导入失败: 图层已删除"] = "Frame metadata import failed: layer deleted";
    t["帧元数据已导入"] = "Frame metadata imported";
    t["帧压缩质量"] = "Frame compression quality";
    t["帧时长(秒)"] = "Frame duration (sec)";
    t["帮我安装"] = "Install for me";
    t["所有帧的默认插值方式(帧自身可单独覆盖)"] = "Default interpolation for all frames (each frame can override)";
    t["打开为图层..."] = "Open as layer...";
    t["插值(下一帧)"] = "Interpolation (next frame)";
    t["文件"] = "File";
    t["文本"] = "Text";
    t["无"] = "None";
    t["淡入"] = "Fade in";
    t["无文件条目"] = "No file entries";
    t["无文本条目"] = "No text entries";
    t["暂不安装"] = "Not now";
    t["曲线拖拽时滚轮: 拖拽曲线过程中滚轮缩放曲线大小（上下文触发，不可修改）"] = "Wheel while dragging a curve: scrolls to scale the curve during the drag (context-triggered, not remappable)";
    t["未知曲目"] = "Unknown track";
    t["未选中动画帧图层"] = "No animation frame layer selected";
    t["本软件使用以下开源库：ImGui、GLFW、FreeType、nlohmann/json、mpv（LGPLv2.1+）。感谢开源社区的贡献。"] = "This software uses the following open-source libraries: ImGui, GLFW, FreeType, nlohmann/json, mpv (LGPLv2.1+). Thanks to the open-source community.";
    t["本软件按\"原样\"提供，不附带任何明示或暗示的担保。作者不对因使用本软件而产生的任何直接或间接损失承担责任。"] = "This software is provided \"as is\", without any express or implied warranty. The author is not liable for any direct or indirect loss arising from its use.";
    t["检测到显卡具备AV1硬件加速能力, 但系统未安装\"AV1 Video Extension\"组件, AVIF图片/fcp动画的硬件加速解码尚未激活(当前为软件解码, 动画加载较慢)。\n安装此微软官方免费组件后即可自动启用硬解, 大幅提速。"] = "Your GPU supports AV1 hardware acceleration, but the \"AV1 Video Extension\" component is not installed. Hardware decoding of AVIF images/fcp animations is inactive (currently software decoding — animations load slower).\nInstall this free official Microsoft component to enable hardware decoding automatically for a big speedup.";
    t["正在保存..."] = "Saving...";
    t["正在通过 winget 安装 AV1 Video Extension…(约10-60秒)"] = "Installing AV1 Video Extension via winget… (about 10–60 s)";
    t["添加文本"] = "Add text";
    t["退出预览 (V)"] = "Exit preview (V)";
    t["预览 (V)"] = "Preview (V)";
    t["预览模式: 看图模式显示fcp图片/动画\n动画帧不叠加, 从选中动画帧起播\n按V键或点击图片退出"] = "Preview mode: shows fcp images/animations in viewer mode\nAnimation frames are not stacked; playback starts from the selected frame\nPress V or click the image to exit";
    t["风吹吹是一款高性能图片查看器，支持布料物理、全图布料模拟、微风效果、视频播放等高级功能。基于ImGui和DirectX 11渲染，提供流畅的交互体验。"] = "Fan See See is a high-performance image viewer supporting cloth physics, full-image cloth simulation, breeze effects, video playback and other advanced features. Built on ImGui and DirectX 11 for a smooth interactive experience.";
    t["不支持的扩展名: "] = "Extensión no admitida: ";
    t["文件类型关联已取消\n"] = "Asociaciones de archivos quitadas\n";
    t["关闭桌面背景模式...\n"] = "Desactivando modo fondo de escritorio...\n";
    t["桌面背景模式已关闭\n"] = "Modo fondo de escritorio desactivado\n";
    t["粒子系统初始化: %s\n"] = "Inicialización de partículas: %s\n";
    t["详见 C:\\Tools\\fcc\\particle_shader_error.txt\n"] = "Ver C:\\Tools\\fcc\\particle_shader_error.txt\n";
    t["烟花 90 帧 update/render: OK\n"] = "Fuegos artificiales 90 fotogramas update/render: OK\n";
    t["错误: %s\n"] = "Error: %s\n";
    t["错误: --edit-fcp-test 需要指定 .fcc 动画文件\n"] = "Error: --edit-fcp-test requiere un archivo de animación .fcc\n";
    t["错误: --convert 需要指定源图片路径\n"] = "Error: --convert requiere una ruta de imagen de origen\n";
    t["错误: --always-clothes 不支持音乐文件: %s\n"] = "Error: --always-clothes no admite archivos de música: %s\n";
    t["错误: --always-clothes 不支持视频文件: %s\n"] = "Error: --always-clothes no admite archivos de vídeo: %s\n";
    t["错误: --always-clothes 不支持动图 GIF: %s\n"] = "Error: --always-clothes no admite GIF animados: %s\n";
    t["MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n请在设置中启用MPV插件后重启程序。\n"] = "Plugin MPV no disponible (fcc_mpv_plugin.dll), no se pueden reproducir medios: %s\nActive el plugin MPV en los ajustes y reinicie.\n";
    t["MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n"] = "Plugin MPV no disponible (fcc_mpv_plugin.dll), no se pueden reproducir medios: %s\n";
    t["错误: --always-clothes 未找到可做全图布料的静止图 (已排除视频/音乐/GIF): %s\n"] = "Error: --always-clothes no encontró imagen fija apta para tela de imagen completa (vídeo/música/GIF excluidos): %s\n";
    t["错误: --always-clothes 当前项无法做全图布料\n"] = "Error: --always-clothes: el elemento actual no es apto para tela de imagen completa\n";
    t["错误: 源文件不存在: %s\n"] = "Error: el archivo de origen no existe: %s\n";
    t["错误: 不支持编码此格式（仅 PNG/JPEG/BMP/TGA/WebP/AVIF/FCP/CUR/ANI/XCUR）: %s\n"] = "Error: formato de salida no admitido (solo PNG/JPEG/BMP/TGA/WebP/AVIF/FCP/CUR/ANI/XCUR): %s\n";
    t["转换: %s → %s\n"] = "Convirtiendo: %s → %s\n";
    t["错误: 解码失败: %s\n"] = "Error: fallo al decodificar: %s\n";
    t["  解码完成: %d帧 %dx%d\n"] = "  Decodificado: %d fotogramas %dx%d\n";
    t["错误: ANI 编码失败\n"] = "Error: fallo de codificación ANI\n";
    t["错误: 无法创建文件\n"] = "Error: no se pudo crear el archivo\n";
    t["  编码完成: %s (%lld bytes, %d帧)\n"] = "  Codificado: %s (%lld bytes, %d fotogramas)\n";
    t["警告: 动画帧提取失败，回退到单帧\n"] = "Aviso: fallo al extraer fotogramas animados, se usa un solo fotograma\n";
    t["错误: Animated WebP 编码失败: %s\n"] = "Error: fallo de codificación WebP animado: %s\n";
    t["  编码完成: %s (%lld bytes, %d帧动画)\n"] = "  Codificado: %s (%lld bytes, animación de %d fotogramas)\n";
    t["  编码完成: %s (%lld bytes, %d帧AVIF序列)\n"] = "  Codificado: %s (%lld bytes, secuencia AVIF de %d fotogramas)\n";
    t["错误: AVIF 序列编码失败\n"] = "Error: fallo de codificación de secuencia AVIF\n";
    t["错误: FCP动画无有效帧层: %s\n"] = "Error: la animación FCP no tiene capas de fotogramas válidas: %s\n";
    t["  FCP解码完成: %d帧 %dx%d (fps=%.2f)\n"] = "  FCP decodificado: %d fotogramas %dx%d (fps=%.2f)\n";
    t["  音轨: %zu条音频 → %zu Opus包 (%.2fs, %s)\n"] = "  Audio: %zu clips → %zu paquetes Opus (%.2fs, %s)\n";
    t["动画循环"] = "animación en bucle";
    t["音轨截断"] = "audio truncado";
    t["  循环: 动画%.2fs 周期复用展开 → %.2fs (对齐音轨)\n"] = "  Bucle: animación %.2fs repetida → %.2fs (alineada al audio)\n";
    t["错误: WebM 编码失败: %s\n"] = "Error: fallo de codificación WebM: %s\n";
    t["警告: FCP解析失败或非动画, 回退通用路径\n"] = "Aviso: fallo al analizar FCP o no animado, se usa la ruta genérica\n";
    t["  编码完成: %s (%lld bytes, %d帧%s, %s)\n"] = "  Codificado: %s (%lld bytes, %d fotogramas%s, %s)\n";
    t["+Opus音轨"] = "+audio Opus";
    t["  编码完成: %s (%lld bytes, %d帧, %s)\n"] = "  Codificado: %s (%lld bytes, %d fotogramas, %s)\n";
    t["错误: 解码失败: %s (pixels=%p w=%d h=%d)\n"] = "Error: fallo al decodificar: %s (pixels=%p w=%d h=%d)\n";
    t["  解码完成: %dx%d\n"] = "  Decodificado: %dx%d\n";
    t["错误: %s: %s\n"] = "Error: %s: %s\n";
    t["  编码完成: %s (%lld bytes)\n"] = "  Codificado: %s (%lld bytes)\n";

    // --- CLI self-test output (自测输出) ---
    t["0.12s后R=%d应≈帧1(%d)"] = "R=%d tras 0.12s debería ≈ fotograma1(%d)";
    t["AV1硬件编码管线 (MF MFT + 自研AVIF muxer)"] = "Pipeline de codificación HW AV1 (MF MFT + muxer AVIF propio)";
    t["AV1硬件解码管线 (MF AV1 MFT)"] = "Pipeline de decodificación HW AV1 (MF AV1 MFT)";
    t["AV双轨mux + audio track"] = "Mux AV doble pista + pista de audio";
    t["AV双轨视频解码"] = "Decodificación de vídeo AV doble pista";
    t["Opus包数应30"] = "El número de paquetes Opus debería ser 30";
    t["Opus包数应50"] = "El número de paquetes Opus debería ser 50";
    t["[avif-selftest] hw-decode: %zu帧, avgDiff(硬解vs原图)=%.2f, soft=%s\n"] = "[avif-selftest] hw-decode: %zu fotogramas, avgDiff(HW vs original)=%.2f, soft=%s\n";
    t["[avif-selftest] hw-decode不可用, 跳过硬解用例(检测=%s)\n"] = "[avif-selftest] hw-decode no disponible, prueba HW omitida (detectado=%s)\n";
    t["[avif-selftest] hw-enc init不可用(%s), 软编回退路径生效\n"] = "[avif-selftest] init hw-enc no disponible (%s), repliegue a codificación por software\n";
    t["[avif-selftest] hw-enc: %zu字节 → 软解%d帧 avgDiff=%.2f\n"] = "[avif-selftest] hw-enc: %zu bytes → %d fotogramas decodificados por software avgDiff=%.2f\n";
    t["[avif-selftest] hw-enc: 软解%zu帧(期望%d)\n"] = "[avif-selftest] hw-enc: %zu fotogramas decodificados por software (esperado %d)\n";
    t["[avif-selftest] hw-encode不可用, 跳过硬编用例\n"] = "[avif-selftest] hw-encode no disponible, prueba de codificación HW omitida\n";
    t["[avif-selftest] hw-enc容器: %zu字节, 软解失败: %s\n"] = "[avif-selftest] contenedor hw-enc: %zu bytes, fallo de decodificación por software: %s\n";
    t["[avif-selftest] hw: %zu帧(期望%d)\n"] = "[avif-selftest] hw: %zu fotogramas (esperado %d)\n";
    t["[webm-selftest] 编码: %zu字节 (%s)\n"] = "[webm-selftest] codificado: %zu bytes (%s)\n";
    t["[webm-selftest] 音轨编码不可用: %s (跳过)\n"] = "[webm-selftest] codificación de pista de audio no disponible: %s (omitida)\n";
    t["[webm-selftest] 首帧: avgDiff=%.2f maxDiff=%d\n"] = "[webm-selftest] primer fotograma: avgDiff=%.2f maxDiff=%d\n";
    t["decodeAnimatedFrames(.fcc) 全帧导入"] = "decodeAnimatedFrames(.fcc) todos los fotogramas importados";
    t["decodeAnimatedFrames(.fcc)帧数≠3"] = "decodeAnimatedFrames(.fcc) número de fotogramas ≠ 3";
    t["editor WebM循环('*'音频→帧序列循环5帧)"] = "editor WebM bucle (audio '*' → secuencia en bucle de 5 fotogramas)";
    t["editor WebM端到端(帧级音频→A_OPUS音轨)"] = "editor WebM extremo a extremo (audio por fotograma → pista A_OPUS)";
    t["hasAudioMetadata()==false (音频条目丢失)"] = "hasAudioMetadata()==false (entrada de audio perdida)";
    t["hasAudioTrack false (帧级音频未进webm)"] = "hasAudioTrack false (audio por fotograma no está en el webm)";
    t["hw encode pipeline (环境无AV1 MFT能力, 已回退软编)"] = "pipeline de codificación HW (sin capacidad AV1 MFT, repliegue a software)";
    t["libavif无法解码自研muxer容器"] = "libavif no puede decodificar el contenedor del muxer propio";
    t["metadata.json(.fcc.json)内容不符"] = "metadata.json(.fcc.json) contenido no coincide";
    t["multires anim frames (画布化序列保存+往返)"] = "fotogramas anim multirresolución (guardado serializado a lienzo + ida y vuelta)";
    t["muxer循环复用展开(3帧0.6s→1.0s=5帧, 只编码3帧)"] = "muxer replicación en bucle (3 fotogramas 0.6s→1.0s=5, solo 3 codificados)";
    t["saveFcpFile false (帧尺寸≠画布被拒)"] = "saveFcpFile false (tamaño de fotograma ≠ lienzo rechazado)";
    t["saveFcpFile(带元数据) false"] = "saveFcpFile(con metadatos) false";
    t["saveFcpFile(带帧级元数据) false"] = "saveFcpFile(con metadatos de fotograma) false";
    t["saveFcpFile(无anim) false"] = "saveFcpFile(sin anim) false";
    t["保存文件读取失败"] = "fallo al leer el archivo guardado";
    t["元数据条目name/type/data不一致"] = "entrada de metadatos name/type/data no coincide";
    t["动画帧层属性/单独编码错误"] = "error de atributos de capa de fotograma animado / codificación independiente";
    t["动画序列编码失败"] = "fallo al codificar la secuencia animada";
    t["包数不符(应50)"] = "número de paquetes incorrecto (debería ser 50)";
    t["合成R=%d 期望≈%d"] = "compuesto R=%d esperado ≈%d";
    t["子集0.15s后R=%d应≈帧2(%d)"] = "subconjunto R=%d tras 0.15s debería ≈ fotograma2(%d)";
    t["子集帧数%d≠2"] = "número de fotogramas del subconjunto %d ≠ 2";
    t["子集循环未回帧0"] = "el bucle del subconjunto no volvió al fotograma 0";
    t["尺寸/帧数不符"] = "tamaño/número de fotogramas no coincide";
    t["尺寸不符"] = "el tamaño no coincide";
    t["帧内容不符"] = "contenido del fotograma no coincide";
    t["帧层数/属性/src序列引用不符"] = "número de capas/atributos/refs de secuencia src no coinciden";
    t["帧数%d≠%d"] = "número de fotogramas %d ≠ %d";
    t["帧数不符"] = "número de fotogramas no coincide";
    t["帧数应5(复用展开)"] = "número de fotogramas debería ser 5 (replicación en bucle)";
    t["帧数应5(循环扩展)"] = "número de fotogramas debería ser 5 (extensión en bucle)";
    t["帧时长不符"] = "duración de fotograma no coincide";
    t["帧级元数据分发/往返不一致"] = "distribución/ida y vuelta de metadatos de fotograma inconsistente";
    t["应判定为动画"] = "debería detectarse como animado";
    t["往返帧数不符"] = "número de fotogramas de ida y vuelta no coincide";
    t["总长应=动画0.6s(截断)"] = "longitud total debería = animación 0.6s (truncada)";
    t["总长应=音轨1.0s"] = "longitud total debería = audio 1.0s";
    t["总长应=音轨1.0s(循环)"] = "longitud total debería = audio 1.0s (bucle)";
    t["插值R=%d 期望≈%.1f"] = "interpolado R=%d esperado ≈%.1f";
    t["无元数据fcp应加载成功且items为空"] = "fcp sin metadatos debería cargarse con items vacío";
    t["混音器循环+帧级重触发"] = "bucle del mezclador + redisparo por fotograma";
    t["混音器循环模式('*'音轨1.0s为准)"] = "modo bucle del mezclador (audio '*' 1.0s como referencia)";
    t["混音器截断模式(音频1.0s→0.6s截断)"] = "modo truncado del mezclador (audio 1.0s→0.6s truncado)";
    t["画布尺寸错误"] = "tamaño de lienzo incorrecto";
    t["硬编往返平均漂移>=12"] = "deriva media de ida y vuelta por HW >= 12";
    t["硬解像素漂移过大"] = "deriva de píxeles de la decodificación HW demasiado grande";
    t["硬解帧数不符"] = "número de fotogramas de decodificación HW no coincide";
    t["自研muxer输出非AVIF(ftyp校验失败)"] = "la salida del muxer propio no es AVIF (verificación ftyp falló)";
    t["视频轨尺寸/帧数不符"] = "tamaño/número de fotogramas de la pista de vídeo no coincide";
    t["视频轨解码异常"] = "error de decodificación de la pista de vídeo";
    t["解码帧数不符"] = "número de fotogramas decodificados no coincide";
    t["读取失败"] = "fallo de lectura";
    t["起播帧R=%d≠帧2(%d)"] = "fotograma inicial R=%d ≠ fotograma2(%d)";
    t["造测试fcp失败"] = "fallo al crear el fcp de prueba";
    t["静态合成R=%d应≈首帧(%d)"] = "compuesto estático R=%d debería ≈ primer fotograma(%d)";
    t["非动画fcp误判为动画"] = "fcp no animado detectado erróneamente como animado";
    t["首帧像素(%d,%d,%d)≠帧0"] = "píxel del primer fotograma (%d,%d,%d) ≠ fotograma0";
  }


  // Build available list — English first (default)
  m_availableList.clear();
  m_availableList.push_back({"en_US", "English"});
  m_availableList.push_back({"zh_CN", "中文"});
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
  case LANG_CHINESE:
    m_currentCode = "zh_CN";
    break;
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
  // Use Wide API for exe path to support non-ASCII directories
  wchar_t exePathW[MAX_PATH];
  if (GetModuleFileNameW(nullptr, exePathW, MAX_PATH) > 0) {
    std::wstring ws(exePathW);
    size_t pos = ws.find_last_of(L'\\');
    if (pos != std::wstring::npos) {
      std::wstring dir = ws.substr(0, pos);
      std::wstring jsonPathW = dir + L"\\language.json";
      // Convert to UTF-8 for internal use
      int len = WideCharToMultiByte(CP_UTF8, 0, jsonPathW.c_str(), -1, nullptr, 0, nullptr, nullptr);
      if (len > 0) {
        std::string jsonPath(len - 1, 0);
        WideCharToMultiByte(CP_UTF8, 0, jsonPathW.c_str(), -1, jsonPath.data(), len, nullptr, nullptr);
        m_jsonPath = jsonPath;
        // Use wide path for filesystem::exists to avoid ACP issues
        DWORD attr = GetFileAttributesW(jsonPathW.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) {
          save(jsonPath);
        } else {
          load(jsonPath);
        }
      }
    }
  }
#endif
}

void I18n::load(const std::string &path) {
  m_jsonPath = path;
  // MSVC: fs::path(const std::string&) interprets as ACP, not UTF-8.
  // Use wide path for filesystem operations.
  std::wstring wpath;
#ifdef _WIN32
  {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen > 0) {
      wpath.resize(wlen - 1);
      MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    }
  }
  if (!wpath.empty() && GetFileAttributesW(wpath.c_str()) == INVALID_FILE_ATTRIBUTES) {
    save(path);
    return;
  }
#else
  if (!std::filesystem::exists(path)) {
    save(path);
    return;
  }
#endif
  try {
#ifdef _WIN32
    std::ifstream ifs(wpath);
#else
    std::ifstream ifs(path);
#endif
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

    std::ofstream ofs;
#ifdef _WIN32
    std::wstring wsav;
    {
      int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
      if (wlen > 0) {
        wsav.resize(wlen - 1);
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wsav.data(), wlen);
        ofs.open(wsav);
      }
    }
#else
    ofs.open(path);
#endif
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
