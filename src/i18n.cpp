// ============================================================================
// icc i18n — Multi-language implementation
// ============================================================================
#include "i18n.h"
#include "log.h"

#include <nlohmann/json.hpp>
#include <fstream>
#include <filesystem>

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

I18n& I18n::instance() {
    static I18n inst;
    return inst;
}

I18n::I18n() {
    initDefaults();
}

void I18n::initDefaults() {
    // Built-in default translations for 5 languages
    // Keys are the Chinese text (serves as both key and zh_CN fallback)

    // ---- 简体中文 (zh_CN) — keys ARE the Chinese text, so identity mapping ----
    {
        LanguageData& ld = m_languages["zh_CN"];
        ld.code = "zh_CN";
        ld.name = "简体中文";
    }

    // Helper macro for concise translation tables
    // ---- English (en_US) ----
    {
        LanguageData& ld = m_languages["en_US"];
        ld.code = "en_US";
        ld.name = "English";
        auto& t = ld.translations;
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
        t["无图片可保存"] = "No image to save";
        t["解码失败"] = "Decode failed";
        t["驻留模式: 开"] = "Resident: On";
        t["驻留模式: 关"] = "Resident: Off";
        t["滚轮: 缩放"] = "Wheel: Zoom";
        t["滚轮: 切换"] = "Wheel: Switch";
        // Common UI
        t["设置"] = "Settings";
        t["关闭"] = "Close";
        t["确定"] = "OK";
        t["取消"] = "Cancel";
        t["应用"] = "Apply";
        t["重置"] = "Reset";
        t["语言"] = "Language";
        t["显示"] = "Display";
        t["缩放"] = "Zoom";
        t["阴影"] = "Shadow";
        t["交互"] = "Interaction";
        t["窗口"] = "Window";
        t["插件"] = "Plugins";
        t["视频"] = "Video";
        t["柔体"] = "Soft body";
        t["布料"] = "Cloth";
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
        t["适应窗口"] = "Fit to Window";
        t["实际像素 1:1"] = "Actual Pixels 1:1";
        t["视频控制"] = "Video Controls";
        t["播放"] = "Play";
        t["暂停"] = "Pause";
        t["后退 5秒"] = "Rewind 5s";
        t["前进 5秒"] = "Forward 5s";
        t["加速"] = "Speed Up";
        t["减速"] = "Slow Down";
        t["驻留模式"] = "Resident Mode";
        t["退出驻留模式"] = "Exit Resident Mode";
        t["隐藏软体编辑"] = "Hide Soft Body Edit";
        t["软体编辑"] = "Soft Body Edit";
        t["视频截帧"] = "Video Frame Capture";
        t["留空=用户图片目录"] = "Empty = user Pictures folder";
        t["浏览..."] = "Browse...";
        t["复制文件"] = "Copy File";
        t["另存为..."] = "Save As...";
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
        t["柔体开关"] = "Soft body";
        t["重力加速度"] = "Gravity";
        t["物理帧率"] = "Physics FPS";
        t["物理缩放"] = "Physics scale";
        t["柔体质量"] = "Soft body mass";
        t["柔体网格"] = "Soft body mesh";
        t["约束迭代"] = "Constraint iter";
        t["阻尼比"] = "Damping";
        t["刚度"] = "Stiffness";
        t["弹簧刚度"] = "Spring K";
        t["穹顶高度"] = "Dome height";
        t["碰撞迭代"] = "Collision iter";
        t["柔体初始与交互"] = "Soft body impulse & interaction";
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
        t["布料开关"] = "Cloth";
        t["布料网格"] = "Cloth mesh";
        t["布料质量"] = "Cloth mass";
        t["布料阻尼"] = "Cloth damping";
        t["布料刚度"] = "Cloth stiffness";
        t["布料弹簧"] = "Cloth spring";
        t["布料拖拽惯性"] = "Cloth drag inertia";
        t["布料初始与交互"] = "Cloth impulse & interaction";
        t["布料初始冲量"] = "Cloth initial impulse";
        t["布料最大拉伸"] = "Cloth max stretch";
        t["布料右键单击冲量"] = "Cloth RMB click impulse";
        t["布料右键冲量半径"] = "Cloth RMB impulse radius";
        t["布料右键拖拽截断"] = "Cloth RMB drag break";
        t["布料右键拖拽半径"] = "Cloth RMB drag radius";
        t["布料右键拖拽力度"] = "Cloth RMB drag strength";
        t["微风开关"] = "Wind";
        t["间隔最小(秒)"] = "Interval min (s)";
        t["间隔最大(秒)"] = "Interval max (s)";
        t["力度最小"] = "Force min";
        t["力度最大"] = "Force max";
        t["持续时间(秒)"] = "Duration (s)";
        t["方向"] = "Direction";
        t["插件开关"] = "Plugin switches";
        t["MPV视频插件"] = "MPV video plugin";
        t["OpenCV SR插件"] = "OpenCV SR plugin";
        t["已加载插件"] = "Loaded plugins";
        t["  无"] = "  None";
        t["插件由独立DLL提供，放于exe同目录plugins子目录"] = "Plugins are separate DLLs in the plugins subdirectory";
        t["插件API参考 v1"] = "Plugin API Reference v1";
        t["供第三方开发者参考 —— 纯DLL插件，无需icc头文件"] = "For third-party developers — pure DLL plugins, no icc headers needed";
        t["入口函数"] = "Entry Point";
        t["插件分类"] = "Plugin Categories";
        t["宿主回调"] = "Host Callbacks";
        t["视频插件接口"] = "Video Plugin Interface";
        t["图像处理插件接口"] = "Image Processing Plugin Interface";
        t["最小示例插件"] = "Minimal Example Plugin";
        t["设置改变即时生效，Esc关闭"] = "Changes apply instantly, Esc to close";
        t["垂直同步"] = "V-Sync";
        t["始终置顶"] = "Always on top";
        // Keybind categories
        t["鼠标"] = "Mouse";
        // Keybind action descriptions
        t["导航到下一张图片（方向键右）"] = "Navigate to next image (Right arrow)";
        t["导航到上一张图片（方向键左）"] = "Navigate to previous image (Left arrow)";
        t["放大图片（方向键上）"] = "Zoom in (Up arrow)";
        t["缩小图片（方向键下）"] = "Zoom out (Down arrow)";
        t["微调图片位置向左（Alt+方向键左）"] = "Nudge image left (Alt+Left)";
        t["微调图片位置向右（Alt+方向键右）"] = "Nudge image right (Alt+Right)";
        t["微调图片位置向上（Alt+方向键上）"] = "Nudge image up (Alt+Up)";
        t["微调图片位置向下（Alt+方向键下）"] = "Nudge image down (Alt+Down)";
        t["视频后退5秒（Shift+方向键左）"] = "Seek video back 5s (Shift+Left)";
        t["视频前进5秒（Shift+方向键右）"] = "Seek video forward 5s (Shift+Right)";
        t["视频加速10%（Shift+方向键上）"] = "Video speed +10% (Shift+Up)";
        t["视频减速10%（Shift+方向键下）"] = "Video speed -10% (Shift+Down)";
        t["顺时针旋转90度（R键）"] = "Rotate 90° clockwise (R)";
        t["逆时针旋转90度（Shift+R）"] = "Rotate 90° counter-clockwise (Shift+R)";
        t["顺时针微调10度（Ctrl+Alt+方向键右）"] = "Rotate +10° fine (Ctrl+Alt+Right)";
        t["逆时针微调10度（Ctrl+Alt+方向键左）"] = "Rotate -10° fine (Ctrl+Alt+Left)";
        t["顺时针旋转90度-Ctrl方向键右（Ctrl+方向键右）"] = "Rotate 90° clockwise (Ctrl+Right)";
        t["逆时针旋转90度-Ctrl方向键左（Ctrl+方向键左）"] = "Rotate 90° counter-clockwise (Ctrl+Left)";
        t["另存为/格式转换（Ctrl+S）"] = "Save as / convert format (Ctrl+S)";
        t["复制曲线/文件到剪贴板（Ctrl+C）"] = "Copy curve/file to clipboard (Ctrl+C)";
        t["剪切曲线（Ctrl+X）"] = "Cut curve (Ctrl+X)";
        t["粘贴曲线（Ctrl+V）"] = "Paste curve (Ctrl+V)";
        t["撤销操作（Ctrl+Z）"] = "Undo (Ctrl+Z)";
        t["重做操作（Ctrl+Y 或 Shift+Ctrl+Z）"] = "Redo (Ctrl+Y or Shift+Ctrl+Z)";
        t["删除选中曲线（D键）"] = "Delete selected curve (D)";
        t["删除所有曲线（Shift+D）"] = "Delete all curves (Shift+D)";
        t["移动当前文件到回收站（Delete键）"] = "Move file to recycle bin (Delete)";
        t["切换曲线覆盖层显示（B键）"] = "Toggle curve overlay (B)";
        t["切换微风效果（W键）"] = "Toggle wind effect (W)";
        t["切换柔体物理开关"] = "Toggle soft body physics";
        t["切换布料物理开关"] = "Toggle cloth physics";
        t["柔体: 开"] = "Soft body: On";
        t["柔体: 关"] = "Soft body: Off";
        t["布料: 开"] = "Cloth: On";
        t["布料: 关"] = "Cloth: Off";
        t["视频截帧保存到图片目录（F11）"] = "Save video frame to Pictures (F11)";
        t["视频暂停/播放切换（空格键）"] = "Video play/pause toggle (Space)";
        t["拖拽整条曲线而非单个控制点（Alt+左键拖拽）"] = "Drag entire curve instead of single point (Alt+LMB drag)";
        t["对柔体/布料施加深度冲击（Shift+右键单击）"] = "Apply depth impulse to soft body/cloth (Shift+RMB click)";
        t["媒体键：播放/暂停"] = "Media key: Play/Pause";
        t["媒体键：后退5秒"] = "Media key: Seek back 5s";
        t["媒体键：前进5秒"] = "Media key: Seek forward 5s";
        t["媒体键：音量增大"] = "Media key: Volume up";
        t["媒体键：音量减小"] = "Media key: Volume down";
        t["媒体键：静音切换"] = "Media key: Toggle mute";
        t["切换驻留模式（S键）"] = "Toggle resident mode (S)";
        t["退出程序（Esc/Enter/Q）"] = "Exit program (Esc/Enter/Q)";
        t["打开/关闭设置界面（F10固定）"] = "Open/close settings (F10 fixed)";
        t["打开键鼠设置界面（F1固定）"] = "Open/close keybind settings (F1 fixed)";
        t["冲突"] = "Conflict";
        t["共享按键"] = "Shared key";
        t["滚轮上"] = "Wheel Up";
        t["滚轮下"] = "Wheel Down";
        t["左键"] = "LMB";
        t["右键"] = "RMB";
        t["中键"] = "MMB";
        t["新绑定会自动替换同按键的旧绑定"] = "One key can trigger multiple actions";
        // renderer.cpp + video_control_panel.cpp
        t[" [视频]"] = " [Video]";
        t[" [动图]"] = " [GIF]";
        t["  音量:%d%%"] = "  Vol:%d%%";
        t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1fs (%d%%)";
        t["  速度:%.0f%%"] = "  Speed:%.0f%%";
        t["  EDSR:处理中..."] = "  EDSR:Processing...";
        t[" [驻留]"] = " [Resident]";
        t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:驻留  R:旋转  B:显隐  D:删除  Esc:退出"] = "Wheel:Zoom  L/R:Navigate  RMB:Draw  LMB:Drag  S:Resident  R:Rotate  B:Toggle  D:Delete  Esc:Exit";
        t["爱看看 v1.0"] = "icc v1.0";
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
        LanguageData& ld = m_languages["ja_JP"];
        ld.code = "ja_JP";
        ld.name = "日本語";
        auto& t = ld.translations;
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
        t["无图片可保存"] = "保存する画像がありません";
        t["解码失败"] = "デコード失敗";
        t["驻留模式: 开"] = "常駐: オン";
        t["驻留模式: 关"] = "常駐: オフ";
        t["滚轮: 缩放"] = "ホイール: ズーム";
        t["滚轮: 切换"] = "ホイール: 切替";
        t["设置"] = "設定";
        t["关闭"] = "閉じる";
        t["语言"] = "言語";
        t["显示"] = "表示";
        t["缩放"] = "ズーム";
        t["阴影"] = "影";
        t["交互"] = "操作";
        t["窗口"] = "ウィンドウ";
        t["插件"] = "プラグイン";
        t["视频"] = "動画";
        t["柔体"] = "ソフト";
        t["布料"] = "クロス";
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
        t["适应窗口"] = "ウィンドウに合わせる";
        t["实际像素 1:1"] = "実際のサイズ 1:1";
        t["视频控制"] = "動画コントロール";
        t["播放"] = "再生";
        t["暂停"] = "一時停止";
        t["后退 5秒"] = "5秒戻る";
        t["前进 5秒"] = "5秒進む";
        t["加速"] = "速度アップ";
        t["减速"] = "速度ダウン";
        t["驻留模式"] = "常駐モード";
        t["退出驻留模式"] = "常駐モード終了";
        t["隐藏软体编辑"] = "ソフトボディ編集を隠す";
        t["软体编辑"] = "ソフトボディ編集";
        t["视频截帧"] = "動画フレーム保存";
        t["留空=用户图片目录"] = "空=ユーザーピクチャフォルダ";
        t["浏览..."] = "参照...";
        t["复制文件"] = "ファイルをコピー";
        t["另存为..."] = "名前を付けて保存...";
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
        t["柔体开关"] = "ソフトボディ";
        t["重力加速度"] = "重力";
        t["物理帧率"] = "物理FPS";
        t["物理缩放"] = "物理スケール";
        t["柔体质量"] = "ソフト質量";
        t["柔体网格"] = "ソフトメッシュ";
        t["约束迭代"] = "制約迭代";
        t["阻尼比"] = "ダンピング";
        t["刚度"] = "剛性";
        t["弹簧刚度"] = "スプリングK";
        t["穹顶高度"] = "ドーム高さ";
        t["碰撞迭代"] = "衝突迭代";
        t["柔体初始与交互"] = "ソフトボディ初期・相互作用";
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
        t["布料开关"] = "クロス";
        t["布料网格"] = "クロスメッシュ";
        t["布料质量"] = "クロス質量";
        t["布料阻尼"] = "クロスダンピング";
        t["布料刚度"] = "クロス剛性";
        t["布料弹簧"] = "クロススプリング";
        t["布料拖拽惯性"] = "クロスドラッグ慣性";
        t["布料初始与交互"] = "クロス初期・相互作用";
        t["布料初始冲量"] = "クロス初期インパルス";
        t["布料最大拉伸"] = "クロス最大伸び";
        t["布料右键单击冲量"] = "クロス右クリックインパルス";
        t["布料右键冲量半径"] = "クロス右クリックインパルス半径";
        t["布料右键拖拽截断"] = "クロス右ドラッグ切断";
        t["布料右键拖拽半径"] = "クロス右ドラッグ半径";
        t["布料右键拖拽力度"] = "クロス右ドラッグ強度";
        t["微风开关"] = "風";
        t["间隔最小(秒)"] = "間隔最小(秒)";
        t["间隔最大(秒)"] = "間隔最大(秒)";
        t["力度最小"] = "力 最小";
        t["力度最大"] = "力 最大";
        t["持续时间(秒)"] = "持続時間(秒)";
        t["方向"] = "方向";
        t["插件开关"] = "プラグイン切替";
        t["MPV视频插件"] = "MPV動画プラグイン";
        t["OpenCV SR插件"] = "OpenCV SRプラグイン";
        t["已加载插件"] = "読込済みプラグイン";
        t["  无"] = "  なし";
        t["插件由独立DLL提供，放于exe同目录plugins子目录"] = "プラグインは独立DLLで、pluginsサブディレクトリに配置";
        t["插件API参考 v1"] = "プラグインAPIリファレンス v1";
        t["供第三方开发者参考 —— 纯DLL插件，无需icc头文件"] = "サードパーティ開発者向け — 純粋DLL、iccヘッダ不要";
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
        t["导航到下一张图片（方向键右）"] = "次の画像へ（→）";
        t["导航到上一张图片（方向键左）"] = "前の画像へ（←）";
        t["放大图片（方向键上）"] = "拡大（↑）";
        t["缩小图片（方向键下）"] = "縮小（↓）";
        t["退出程序（Esc/Enter/Q）"] = "プログラム終了（Esc/Enter/Q）";
        t["打开/关闭设置界面（F10固定）"] = "設定画面を開く/閉じる（F10固定）";
        t["打开键鼠设置界面（F1固定）"] = "キー/マウス設定を開く/閉じる（F1固定）";
        t["切换驻留模式（S键）"] = "常駐モード切替（S）";
        t["冲突"] = "競合";
        t["共享按键"] = "共有キー";
        t["滚轮上"] = "ホイール上";
        t["滚轮下"] = "ホイール下";
        t["左键"] = "左クリック";
        t["右键"] = "右クリック";
        t["中键"] = "中クリック";
        t["新绑定会自动替换同按键的旧绑定"] = "1つのキーで複数のアクションをトリガー可能";
        t["垂直同步"] = "垂直同期";
        t["始终置顶"] = "常に最前面";
        t["移动当前文件到回收站（Delete键）"] = "ファイルをごみ箱へ（Delete）";
        t["粘贴曲线（Ctrl+V）"] = "カーブ貼付（Ctrl+V）";
        t["视频减速10%（Shift+方向键下）"] = "動画減速10%（Shift+↓）";
        t["视频前进5秒（Shift+方向键右）"] = "動画5秒早送り（Shift+→）";
        t["视频加速10%（Shift+方向键上）"] = "動画加速10%（Shift+↑）";
        t["视频后退5秒（Shift+方向键左）"] = "動画5秒戻し（Shift+←）";
        t["视频截帧保存到图片目录（F11）"] = "動画frame保存（F11）";
        t["视频暂停/播放切换（空格键）"] = "動画一時停止/再生（Space）";
        t["逆时针微调10度（Ctrl+Alt+方向键左）"] = "反時計微調10°（Ctrl+Alt+←）";
        t["逆时针旋转90度-Ctrl方向键左（Ctrl+方向键左）"] = "反時計90°（Ctrl+←）";
        t["逆时针旋转90度（Shift+R）"] = "反時計90°（Shift+R）";
        t["重做操作（Ctrl+Y 或 Shift+Ctrl+Z）"] = "やり直し（Ctrl+Y / Shift+Ctrl+Z）";
        t["重置"] = "リセット";
        t["顺时针微调10度（Ctrl+Alt+方向键右）"] = "時計微調10°（Ctrl+Alt+→）";
        t["顺时针旋转90度-Ctrl方向键右（Ctrl+方向键右）"] = "時計90°（Ctrl+→）";
        t["顺时针旋转90度（R键）"] = "時計90°（R）";
        t["撤销操作（Ctrl+Z）"] = "元に戻す（Ctrl+Z）";
        t["拖拽整条曲线而非单个控制点（Alt+左键拖拽）"] = "カーブ全体ドラッグ（Alt+左）";
        t["确定"] = "OK";
        t["取消"] = "キャンセル";
        t["应用"] = "適用";
        t["另存为/格式转换（Ctrl+S）"] = "名前を付けて保存（Ctrl+S）";
        t["复制曲线/文件到剪贴板（Ctrl+C）"] = "カーブ/ファイルcopy（Ctrl+C）";
        t["媒体键：前进5秒"] = "メディア: 5秒早送り";
        t["媒体键：后退5秒"] = "メディア: 5秒戻し";
        t["媒体键：播放/暂停"] = "メディア: 再生/一時停止";
        t["媒体键：静音切换"] = "メディア: ミュート切替";
        t["媒体键：音量减小"] = "メディア: 音量下げる";
        t["媒体键：音量增大"] = "メディア: 音量上げる";
        t["对柔体/布料施加深度冲击（Shift+右键单击）"] = "ソフト/クロス深度impulse（Shift+右click）";
        t["布料: 关"] = "クロス: オフ";
        t["布料: 开"] = "クロス: オン";
        t["微调图片位置向上（Alt+方向键上）"] = "位置微調上（Alt+↑）";
        t["微调图片位置向下（Alt+方向键下）"] = "位置微調下（Alt+↓）";
        t["微调图片位置向右（Alt+方向键右）"] = "位置微調右（Alt+→）";
        t["微调图片位置向左（Alt+方向键左）"] = "位置微調左（Alt+←）";
        t["柔体: 关"] = "ソフト: オフ";
        t["柔体: 开"] = "ソフト: オン";
        t["切换布料物理开关"] = "クロス物理切替";
        t["切换微风效果（W键）"] = "風効果切替（W）";
        t["切换曲线覆盖层显示（B键）"] = "カーブoverlay切替（B）";
        t["切换柔体物理开关"] = "ソフト物理切替";
        t["删除所有曲线（Shift+D）"] = "全カーブ削除（Shift+D）";
        t["删除选中曲线（D键）"] = "カーブ削除（D）";
        t["剪切曲线（Ctrl+X）"] = "カーブ切取（Ctrl+X）";
        // renderer + video panel
        t[" [视频]"] = " [動画]";
        t[" [动图]"] = " [GIF]";
        t["  音量:%d%%"] = "  音量:%d%%";
        t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1f秒 (%d%%)";
        t["  速度:%.0f%%"] = "  速度:%.0f%%";
        t["  EDSR:处理中..."] = "  EDSR:処理中...";
        t[" [驻留]"] = " [常駐]";
        t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:驻留  R:旋转  B:显隐  D:删除  Esc:退出"] = "ホイール:ズーム  ←→:ナビ  右:曲線  左:ドラッグ  S:常駐  R:回転  B:表示  D:削除  Esc:終了";
        t["爱看看 v1.0"] = "icc v1.0";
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
        LanguageData& ld = m_languages["fr_FR"];
        ld.code = "fr_FR";
        ld.name = "Français";
        auto& t = ld.translations;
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
        t["无图片可保存"] = "Aucune image à enregistrer";
        t["解码失败"] = "Échec du décodage";
        t["驻留模式: 开"] = "Résident: Activé";
        t["驻留模式: 关"] = "Résident: Désactivé";
        t["设置"] = "Paramètres";
        t["关闭"] = "Fermer";
        t["语言"] = "Langue";
        t["显示"] = "Affichage";
        t["缩放"] = "Zoom";
        t["阴影"] = "Ombre";
        t["交互"] = "Interaction";
        t["窗口"] = "Fenêtre";
        t["插件"] = "Plugins";
        t["视频"] = "Vidéo";
        t["柔体"] = "Corps mou";
        t["布料"] = "Tissu";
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
        t["适应窗口"] = "Ajuster à la fenêtre";
        t["实际像素 1:1"] = "Pixels réels 1:1";
        t["视频控制"] = "Contrôles vidéo";
        t["播放"] = "Lire";
        t["暂停"] = "Pause";
        t["后退 5秒"] = "Reculer 5s";
        t["前进 5秒"] = "Avancer 5s";
        t["加速"] = "Accélérer";
        t["减速"] = "Ralentir";
        t["驻留模式"] = "Mode résident";
        t["退出驻留模式"] = "Quitter le mode résident";
        t["隐藏软体编辑"] = "Masquer l'édition corps mou";
        t["软体编辑"] = "Édition corps mou";
        t["视频截帧"] = "Capture d'image vidéo";
        t["留空=用户图片目录"] = "Vide = dossier Images utilisateur";
        t["浏览..."] = "Parcourir...";
        t["复制文件"] = "Copier le fichier";
        t["另存为..."] = "Enregistrer sous...";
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
        t["新绑定会自动替换同按键的旧绑定"] = "Une touche peut déclencher plusieurs actions";
        t["阴影开关"] = "Ombre";
        t["预加载数量"] = "Préchargement";
        t["柔体开关"] = "Corps mou";
        t["重力加速度"] = "Gravité";
        t["物理帧率"] = "FPS physique";
        t["物理缩放"] = "Échelle physique";
        t["柔体质量"] = "Masse corps mou";
        t["柔体网格"] = "Maillage corps mou";
        t["约束迭代"] = "Itér. contrainte";
        t["阻尼比"] = "Amortissement";
        t["刚度"] = "Rigidité";
        t["弹簧刚度"] = "Raideur ressort";
        t["穹顶高度"] = "Hauteur dôme";
        t["碰撞迭代"] = "Itér. collision";
        t["柔体初始与交互"] = "Corps mou: impulsion & interaction";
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
        t["布料开关"] = "Tissu";
        t["布料网格"] = "Maillage tissu";
        t["布料质量"] = "Masse tissu";
        t["布料阻尼"] = "Amortissement tissu";
        t["布料刚度"] = "Rigidité tissu";
        t["布料弹簧"] = "Ressort tissu";
        t["布料拖拽惯性"] = "Inertie glisser tissu";
        t["布料初始与交互"] = "Tissu: impulsion & interaction";
        t["布料初始冲量"] = "Impulsion initiale tissu";
        t["布料最大拉伸"] = "Étirement max tissu";
        t["布料右键单击冲量"] = "Impulsion clic droit tissu";
        t["布料右键冲量半径"] = "Rayon impulsion droite tissu";
        t["布料右键拖拽截断"] = "Rupture glisser droit tissu";
        t["布料右键拖拽半径"] = "Rayon glisser droit tissu";
        t["布料右键拖拽力度"] = "Force glisser droit tissu";
        t["微风开关"] = "Vent";
        t["方向"] = "Direction";
        t["已加载插件"] = "Plugins chargés";
        t["  无"] = "  Aucun";
        t["设置改变即时生效，Esc关闭"] = "Changements immédiats, Esc pour fermer";
        // Keybind — Settings category
        t["打开/关闭设置界面（F10固定）"] = "Ouvrir/fermer les paramètres (F10 fixe)";
        t["打开键鼠设置界面（F1固定）"] = "Ouvrir/fermer les paramètres clavier/souris (F1 fixe)";
        t["插件API参考 v1"] = "Référence API Plugins v1";
        t["供第三方开发者参考 —— 纯DLL插件，无需icc头文件"] = "Pour développeurs tiers — DLL pure, sans en-têtes icc";
        t["入口函数"] = "Point d'entrée";
        t["插件分类"] = "Catégories de plugins";
        t["宿主回调"] = "Callbacks hôte";
        t["视频插件接口"] = "Interface plugin vidéo";
        t["图像处理插件接口"] = "Interface plugin traitement d'image";
        t["最小示例插件"] = "Exemple minimal";
        t["Ctrl缩放速度"] = "Vitesse zoom Ctrl";
        t["JPEG质量"] = "Qualite JPEG";
        t["MPV视频插件"] = "Plugin video MPV";
        t["OpenCV SR插件"] = "Plugin OpenCV SR";
        t["不透明度"] = "Opacite";
        t["信息栏时长(ms)"] = "Duree barre info(ms)";
        t["动画时长"] = "Duree anim.";
        t["力度最大"] = "Force max";
        t["力度最小"] = "Force min";
        t["扩散范围"] = "Etalement";
        t["持续时间(秒)"] = "Duree(s)";
        t["垂直同步"] = "Sync. vertic.";
        t["始终置顶"] = "Toujours dessus";
        t["最小缩放"] = "Zoom min";
        t["模糊半径"] = "Rayon flou";
        t["滚轮: 切换"] = "Molette: Commuter";
        t["滚轮: 缩放"] = "Molette: Zoom";
        t["滚轮步进"] = "Pas molette";
        t["点击阈值(ms)"] = "Seuil clic(ms)";
        t["移动当前文件到回收站（Delete键）"] = "Corbeille (Suppr)";
        t["粘贴曲线（Ctrl+V）"] = "Coller courbe (Ctrl+V)";
        t["缩小图片（方向键下）"] = "Dezoomer (Bas)";
        t["缩放速度"] = "Vitesse zoom";
        t["网格细分"] = "Subdivision maillage";
        t["视频减速10%（Shift+方向键下）"] = "Ralentir 10% (Shift+Bas)";
        t["视频前进5秒（Shift+方向键右）"] = "Avancer 5s (Shift+Droite)";
        t["视频加速10%（Shift+方向键上）"] = "Accelerer 10% (Shift+Haut)";
        t["视频后退5秒（Shift+方向键左）"] = "Reculer 5s (Shift+Gauche)";
        t["视频截帧保存到图片目录（F11）"] = "Capturer image video (F11)";
        t["视频暂停/播放切换（空格键）"] = "Pause/lecture video (Espace)";
        t["边距比例"] = "Ratio marge";
        t["连续切图速率"] = "Vitesse repet.";
        t["退出程序（Esc/Enter/Q）"] = "Quitter (Esc/Entree/Q)";
        t["逆时针微调10度（Ctrl+Alt+方向键左）"] = "Affiner anti-hor. 10° (Ctrl+Alt+G.)";
        t["逆时针旋转90度-Ctrl方向键左（Ctrl+方向键左）"] = "Rot. anti-hor. 90° (Ctrl+G.)";
        t["逆时针旋转90度（Shift+R）"] = "Rot. anti-hor. 90° (Shift+R)";
        t["重做操作（Ctrl+Y 或 Shift+Ctrl+Z）"] = "Refaire (Ctrl+Y/Shift+Ctrl+Z)";
        t["重置"] = "Reinit.";
        t["键盘步进"] = "Pas clavier";
        t["长按延迟(秒)"] = "Delai appui(s)";
        t["间隔最大(秒)"] = "Intervalle max(s)";
        t["间隔最小(秒)"] = "Intervalle min(s)";
        t["面板高度"] = "Hauteur panneau";
        t["顺时针微调10度（Ctrl+Alt+方向键右）"] = "Affiner hor. 10° (Ctrl+Alt+D.)";
        t["顺时针旋转90度-Ctrl方向键右（Ctrl+方向键右）"] = "Rot. hor. 90° (Ctrl+D.)";
        t["顺时针旋转90度（R键）"] = "Rot. hor. 90° (R)";
        t["鼠标"] = "Souris";
        t["插件开关"] = "Commutateurs plugin";
        t["插件由独立DLL提供，放于exe同目录plugins子目录"] = "Plugins DLL indep. sous-dossier plugins";
        t["撤销操作（Ctrl+Z）"] = "Annuler (Ctrl+Z)";
        t["放大图片（方向键上）"] = "Zoomer (Haut)";
        t["拖拽整条曲线而非单个控制点（Alt+左键拖拽）"] = "Glisser courbe entiere (Alt+G.)";
        t["拖拽阈值"] = "Seuil glisser";
        t["确定"] = "OK";
        t["取消"] = "Annuler";
        t["应用"] = "Appliquer";
        t["另存为/格式转换（Ctrl+S）"] = "Enregistrer sous (Ctrl+S)";
        t["复制曲线/文件到剪贴板（Ctrl+C）"] = "Copier courbe/fichier (Ctrl+C)";
        t["媒体键：前进5秒"] = "Media: +5s";
        t["媒体键：后退5秒"] = "Media: -5s";
        t["媒体键：播放/暂停"] = "Media: Lecture/Pause";
        t["媒体键：静音切换"] = "Media: Muet";
        t["媒体键：音量减小"] = "Media: Vol-";
        t["媒体键：音量增大"] = "Media: Vol+";
        t["对柔体/布料施加深度冲击（Shift+右键单击）"] = "Impulsion profondeur (Shift+Clic droit)";
        t["导航到上一张图片（方向键左）"] = "Image precedente (Gauche)";
        t["导航到下一张图片（方向键右）"] = "Image suivante (Droite)";
        t["布料: 关"] = "Tissu: Off";
        t["布料: 开"] = "Tissu: On";
        t["微调图片位置向上（Alt+方向键上）"] = "Ajuster haut (Alt+Haut)";
        t["微调图片位置向下（Alt+方向键下）"] = "Ajuster bas (Alt+Bas)";
        t["微调图片位置向右（Alt+方向键右）"] = "Ajuster droite (Alt+Droite)";
        t["微调图片位置向左（Alt+方向键左）"] = "Ajuster gauche (Alt+Gauche)";
        t["柔体: 关"] = "Corps mou: Off";
        t["柔体: 开"] = "Corps mou: On";
        t["切换布料物理开关"] = "Basculer tissu";
        t["切换微风效果（W键）"] = "Basculer vent (W)";
        t["切换曲线覆盖层显示（B键）"] = "Basculer courbes (B)";
        t["切换柔体物理开关"] = "Basculer corps mou";
        t["切换驻留模式（S键）"] = "Mode resident (S)";
        t["删除所有曲线（Shift+D）"] = "Suppr. toutes courbes (Shift+D)";
        t["删除选中曲线（D键）"] = "Suppr. courbe (D)";
        t["剪切曲线（Ctrl+X）"] = "Couper courbe (Ctrl+X)";
        // renderer + video panel
        t[" [视频]"] = " [Vidéo]";
        t[" [动图]"] = " [GIF]";
        t["  音量:%d%%"] = "  Vol:%d%%";
        t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1fs (%d%%)";
        t["  速度:%.0f%%"] = "  Vitesse:%.0f%%";
        t["  EDSR:处理中..."] = "  EDSR:Traitement...";
        t[" [驻留]"] = " [Résident]";
        t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:驻留  R:旋转  B:显隐  D:删除  Esc:退出"] = "Molette:Zoom  ←→:Navig  D:Courbe  G:Glisser  S:Résident  R:Rotation  B:Afficher  D:Suppr  Esc:Quitter";
        t["爱看看 v1.0"] = "icc v1.0";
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
        LanguageData& ld = m_languages["de_DE"];
        ld.code = "de_DE";
        ld.name = "Deutsch";
        auto& t = ld.translations;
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
        t["无图片可保存"] = "Kein Bild zu speichern";
        t["解码失败"] = "Dekodierung fehlgeschlagen";
        t["驻留模式: 开"] = "Verweilmodus: An";
        t["驻留模式: 关"] = "Verweilmodus: Aus";
        t["设置"] = "Einstellungen";
        t["关闭"] = "Schließen";
        t["语言"] = "Sprache";
        t["显示"] = "Anzeige";
        t["缩放"] = "Zoom";
        t["阴影"] = "Schatten";
        t["交互"] = "Interaktion";
        t["窗口"] = "Fenster";
        t["插件"] = "Plugins";
        t["视频"] = "Video";
        t["柔体"] = "Weichkörper";
        t["布料"] = "Stoff";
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
        t["适应窗口"] = "An Fenster anpassen";
        t["实际像素 1:1"] = "Tatsächliche Pixel 1:1";
        t["视频控制"] = "Video-Steuerelemente";
        t["播放"] = "Wiedergabe";
        t["暂停"] = "Pause";
        t["后退 5秒"] = "5s zurück";
        t["前进 5秒"] = "5s vorwärts";
        t["加速"] = "Schneller";
        t["减速"] = "Langsamer";
        t["驻留模式"] = "Resident-Modus";
        t["退出驻留模式"] = "Resident-Modus beenden";
        t["隐藏软体编辑"] = "Weichkörperbearbeitung ausblenden";
        t["软体编辑"] = "Weichkörperbearbeitung";
        t["视频截帧"] = "Videobild speichern";
        t["留空=用户图片目录"] = "Leer = Benutzer-Bilderordner";
        t["浏览..."] = "Durchsuchen...";
        t["复制文件"] = "Datei kopieren";
        t["另存为..."] = "Speichern unter...";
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
        t["新绑定会自动替换同按键的旧绑定"] = "Eine Taste kann mehrere Aktionen auslösen";
        t["阴影开关"] = "Schatten";
        t["预加载数量"] = "Vorladen";
        t["柔体开关"] = "Weichkörper";
        t["重力加速度"] = "Schwerkraft";
        t["物理帧率"] = "Physik FPS";
        t["物理缩放"] = "Physik-Skala";
        t["柔体质量"] = "Weichkörpermasse";
        t["柔体网格"] = "Weichkörper-Netz";
        t["约束迭代"] = "Einschränkung Iter.";
        t["阻尼比"] = "Dämpfung";
        t["刚度"] = "Steifigkeit";
        t["弹簧刚度"] = "Federkonstante";
        t["穹顶高度"] = "Kuppelhöhe";
        t["碰撞迭代"] = "Kollision Iter.";
        t["柔体初始与交互"] = "Weichkörper: Impuls & Interaktion";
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
        t["布料开关"] = "Stoff";
        t["布料网格"] = "Stoff-Netz";
        t["布料质量"] = "Stoffmasse";
        t["布料阻尼"] = "Stoffdämpfung";
        t["布料刚度"] = "Stoffsteifigkeit";
        t["布料弹簧"] = "Stofffeder";
        t["布料拖拽惯性"] = "Stoff-Ziehträgheit";
        t["布料初始与交互"] = "Stoff: Impuls & Interaktion";
        t["布料初始冲量"] = "Stoff-Anfangsimpuls";
        t["布料最大拉伸"] = "Stoff-Max. Dehnung";
        t["布料右键单击冲量"] = "Stoff-RKT-Klickimpuls";
        t["布料右键冲量半径"] = "Stoff-RKT-Impulsradius";
        t["布料右键拖拽截断"] = "Stoff-RKT-Ziehabbruch";
        t["布料右键拖拽半径"] = "Stoff-RKT-Ziehradius";
        t["布料右键拖拽力度"] = "Stoff-RKT-Ziehkraft";
        t["微风开关"] = "Wind";
        t["方向"] = "Richtung";
        t["已加载插件"] = "Geladene Plugins";
        t["  无"] = "  Keine";
        t["设置改变即时生效，Esc关闭"] = "Änderungen sofort, Esc zum Schließen";
        // Keybind — Settings category
        t["打开/关闭设置界面（F10固定）"] = "Einstellungen öffnen/schließen (F10 fest)";
        t["打开键鼠设置界面（F1固定）"] = "Tasten/Maus-Einstellungen öffnen/schließen (F1 fest)";
        t["插件API参考 v1"] = "Plugin-API-Referenz v1";
        t["供第三方开发者参考 —— 纯DLL插件，无需icc头文件"] = "Für Drittentwickler — reine DLL, keine icc-Header nötig";
        t["入口函数"] = "Einstiegspunkt";
        t["插件分类"] = "Plugin-Kategorien";
        t["宿主回调"] = "Host-Callbacks";
        t["视频插件接口"] = "Video-Plugin-Schnittstelle";
        t["图像处理插件接口"] = "Bildverarbeitungs-Plugin-Schnittstelle";
        t["最小示例插件"] = "Minimalbeispiel";
        t["Ctrl缩放速度"] = "Ctrl-Zoomgeschw.";
        t["JPEG质量"] = "JPEG-Qualitaet";
        t["MPV视频插件"] = "MPV-Video-Plugin";
        t["OpenCV SR插件"] = "OpenCV SR-Plugin";
        t["不透明度"] = "Deckkraft";
        t["信息栏时长(ms)"] = "Infobd. dauer(ms)";
        t["动画时长"] = "Anim. dauer";
        t["力度最大"] = "Kraft max";
        t["力度最小"] = "Kraft min";
        t["扩散范围"] = "Ausbreitung";
        t["持续时间(秒)"] = "Dauer(s)";
        t["垂直同步"] = "V-Sync";
        t["始终置顶"] = "Immer oben";
        t["最小缩放"] = "Min. Zoom";
        t["模糊半径"] = "Unschaerferadius";
        t["滚轮: 切换"] = "Rad: Wechseln";
        t["滚轮: 缩放"] = "Rad: Zoom";
        t["滚轮步进"] = "Rad-Schritt";
        t["点击阈值(ms)"] = "Klick-Schwelle(ms)";
        t["移动当前文件到回收站（Delete键）"] = "Papierkorb (Entf)";
        t["粘贴曲线（Ctrl+V）"] = "Kurve einfuegen (Ctrl+V)";
        t["缩小图片（方向键下）"] = "Verkleinern (Runter)";
        t["缩放速度"] = "Zoomgeschw.";
        t["网格细分"] = "Netz-Unterteil.";
        t["视频减速10%（Shift+方向键下）"] = "Video -10% (Shift+Runter)";
        t["视频前进5秒（Shift+方向键右）"] = "Video +5s (Shift+Rechts)";
        t["视频加速10%（Shift+方向键上）"] = "Video +10% (Shift+Hoch)";
        t["视频后退5秒（Shift+方向键左）"] = "Video -5s (Shift+Links)";
        t["视频截帧保存到图片目录（F11）"] = "Videoframe speichern (F11)";
        t["视频暂停/播放切换（空格键）"] = "Video Pause/Play (Leertaste)";
        t["边距比例"] = "Rand-Verh.";
        t["连续切图速率"] = "Wiederholrate";
        t["退出程序（Esc/Enter/Q）"] = "Beenden (Esc/Enter/Q)";
        t["逆时针微调10度（Ctrl+Alt+方向键左）"] = "Gegen-UZ fein 10° (Ctrl+Alt+Links)";
        t["逆时针旋转90度-Ctrl方向键左（Ctrl+方向键左）"] = "Gegen-UZ 90° (Ctrl+Links)";
        t["逆时针旋转90度（Shift+R）"] = "Gegen-UZ 90° (Shift+R)";
        t["重做操作（Ctrl+Y 或 Shift+Ctrl+Z）"] = "Wiederh. (Ctrl+Y/Shift+Ctrl+Z)";
        t["重置"] = "Zuruecksetzen";
        t["键盘步进"] = "Tast.-Schritt";
        t["长按延迟(秒)"] = "Halteverz.(s)";
        t["间隔最大(秒)"] = "Intervall max(s)";
        t["间隔最小(秒)"] = "Intervall min(s)";
        t["面板高度"] = "Panelhoehe";
        t["顺时针微调10度（Ctrl+Alt+方向键右）"] = "UZ fein 10° (Ctrl+Alt+Rechts)";
        t["顺时针旋转90度-Ctrl方向键右（Ctrl+方向键右）"] = "UZ 90° (Ctrl+Rechts)";
        t["顺时针旋转90度（R键）"] = "UZ 90° (R)";
        t["鼠标"] = "Maus";
        t["插件开关"] = "Plugin-Schalter";
        t["插件由独立DLL提供，放于exe同目录plugins子目录"] = "Plugins separate DLLs im plugins Unterordner";
        t["撤销操作（Ctrl+Z）"] = "Rueckgaengig (Ctrl+Z)";
        t["放大图片（方向键上）"] = "Vergroessern (Hoch)";
        t["拖拽整条曲线而非单个控制点（Alt+左键拖拽）"] = "Ganze Kurve ziehen (Alt+Links)";
        t["拖拽阈值"] = "Zieh-Schwelle";
        t["确定"] = "OK";
        t["取消"] = "Abbrechen";
        t["应用"] = "Anwenden";
        t["另存为/格式转换（Ctrl+S）"] = "Speichern unter (Ctrl+S)";
        t["复制曲线/文件到剪贴板（Ctrl+C）"] = "Kurve/Datei kopieren (Ctrl+C)";
        t["媒体键：前进5秒"] = "Media: +5s";
        t["媒体键：后退5秒"] = "Media: -5s";
        t["媒体键：播放/暂停"] = "Media: Play/Pause";
        t["媒体键：静音切换"] = "Media: Stumm";
        t["媒体键：音量减小"] = "Media: Leiser";
        t["媒体键：音量增大"] = "Media: Lauter";
        t["对柔体/布料施加深度冲击（Shift+右键单击）"] = "Tiefenimpuls (Shift+RKT)";
        t["导航到上一张图片（方向键左）"] = "Vorheriges Bild (Links)";
        t["导航到下一张图片（方向键右）"] = "Naechstes Bild (Rechts)";
        t["布料: 关"] = "Stoff: Aus";
        t["布料: 开"] = "Stoff: Ein";
        t["微调图片位置向上（Alt+方向键上）"] = "Pos. fein hoch (Alt+Hoch)";
        t["微调图片位置向下（Alt+方向键下）"] = "Pos. fein runter (Alt+Runter)";
        t["微调图片位置向右（Alt+方向键右）"] = "Pos. fein rechts (Alt+Rechts)";
        t["微调图片位置向左（Alt+方向键左）"] = "Pos. fein links (Alt+Links)";
        t["柔体: 关"] = "Weichk.: Aus";
        t["柔体: 开"] = "Weichk.: Ein";
        t["切换布料物理开关"] = "Stoff umschalten";
        t["切换微风效果（W键）"] = "Wind umschalten (W)";
        t["切换曲线覆盖层显示（B键）"] = "Kurven-Overlay umsch. (B)";
        t["切换柔体物理开关"] = "Weichkoerper umsch.";
        t["切换驻留模式（S键）"] = "Verweilmodus (S)";
        t["删除所有曲线（Shift+D）"] = "Alle Kurven loesch. (Shift+D)";
        t["删除选中曲线（D键）"] = "Kurve loesch. (D)";
        t["剪切曲线（Ctrl+X）"] = "Kurve ausschneiden (Ctrl+X)";
        // renderer + video panel
        t[" [视频]"] = " [Video]";
        t[" [动图]"] = " [GIF]";
        t["  音量:%d%%"] = "  Lautst:%d%%";
        t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1fs (%d%%)";
        t["  速度:%.0f%%"] = "  Tempo:%.0f%%";
        t["  EDSR:处理中..."] = "  EDSR:Verarbeitung...";
        t[" [驻留]"] = " [Verweilend]";
        t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:驻留  R:旋转  B:显隐  D:删除  Esc:退出"] = "Rad:Zoom  ←→:Navig  RMT:Kurve  LMT:Ziehen  S:Verweilen  R:Rotieren  B:Anzeigen  D:Löschen  Esc:Ende";
        t["爱看看 v1.0"] = "icc v1.0";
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
        LanguageData& ld = m_languages["es_ES"];
        ld.code = "es_ES";
        ld.name = "Español";
        auto& t = ld.translations;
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
        t["无图片可保存"] = "Sin imagen para guardar";
        t["解码失败"] = "Decodificación fallida";
        t["驻留模式: 开"] = "Residente: On";
        t["驻留模式: 关"] = "Residente: Off";
        t["设置"] = "Configuración";
        t["关闭"] = "Cerrar";
        t["语言"] = "Idioma";
        t["显示"] = "Pantalla";
        t["缩放"] = "Zoom";
        t["阴影"] = "Sombra";
        t["交互"] = "Interacción";
        t["窗口"] = "Ventana";
        t["插件"] = "Plugins";
        t["视频"] = "Video";
        t["柔体"] = "Cuerpo blando";
        t["布料"] = "Tela";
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
        t["适应窗口"] = "Ajustar a ventana";
        t["实际像素 1:1"] = "Píxeles reales 1:1";
        t["视频控制"] = "Controles de vídeo";
        t["播放"] = "Reproducir";
        t["暂停"] = "Pausa";
        t["后退 5秒"] = "Retroceder 5s";
        t["前进 5秒"] = "Avanzar 5s";
        t["加速"] = "Acelerar";
        t["减速"] = "Ralentizar";
        t["驻留模式"] = "Modo residente";
        t["退出驻留模式"] = "Salir del modo residente";
        t["隐藏软体编辑"] = "Ocultar edición cuerpo blando";
        t["软体编辑"] = "Edición cuerpo blando";
        t["视频截帧"] = "Captura de fotograma";
        t["留空=用户图片目录"] = "Vacío = carpeta Imágenes";
        t["浏览..."] = "Examinar...";
        t["复制文件"] = "Copiar archivo";
        t["另存为..."] = "Guardar como...";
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
        t["新绑定会自动替换同按键的旧绑定"] = "Una tecla puede activar múltiples acciones";
        t["阴影开关"] = "Sombra";
        t["预加载数量"] = "Precarga";
        t["柔体开关"] = "Cuerpo blando";
        t["重力加速度"] = "Gravedad";
        t["物理帧率"] = "FPS física";
        t["物理缩放"] = "Escala física";
        t["柔体质量"] = "Masa cuerpo blando";
        t["柔体网格"] = "Malla cuerpo blando";
        t["约束迭代"] = "Iter. restricción";
        t["阻尼比"] = "Amortiguación";
        t["刚度"] = "Rigidez";
        t["弹簧刚度"] = "Constante resorte";
        t["穹顶高度"] = "Altura cúpula";
        t["碰撞迭代"] = "Iter. colisión";
        t["柔体初始与交互"] = "Cuerpo blando: impulso e interacción";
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
        t["布料开关"] = "Tela";
        t["布料网格"] = "Malla tela";
        t["布料质量"] = "Masa tela";
        t["布料阻尼"] = "Amortiguación tela";
        t["布料刚度"] = "Rigidez tela";
        t["布料弹簧"] = "Resorte tela";
        t["布料拖拽惯性"] = "Inercia arrastre tela";
        t["布料初始与交互"] = "Tela: impulso e interacción";
        t["布料初始冲量"] = "Impulso inicial tela";
        t["布料最大拉伸"] = "Estiramiento máx. tela";
        t["布料右键单击冲量"] = "Impulso clic der. tela";
        t["布料右键冲量半径"] = "Radio impulso der. tela";
        t["布料右键拖拽截断"] = "Corte arrastre der. tela";
        t["布料右键拖拽半径"] = "Radio arrastre der. tela";
        t["布料右键拖拽力度"] = "Fuerza arrastre der. tela";
        t["微风开关"] = "Viento";
        t["方向"] = "Dirección";
        t["已加载插件"] = "Plugins cargados";
        t["  无"] = "  Ninguno";
        t["设置改变即时生效，Esc关闭"] = "Cambios al instante, Esc para cerrar";
        // Keybind — Settings category
        t["打开/关闭设置界面（F10固定）"] = "Abrir/cerrar ajustes (F10 fijo)";
        t["打开键鼠设置界面（F1固定）"] = "Abrir/cerrar ajustes de teclado/ratón (F1 fijo)";
        t["插件API参考 v1"] = "Referencia API de Plugins v1";
        t["供第三方开发者参考 —— 纯DLL插件，无需icc头文件"] = "Para desarrolladores — DLL pura, sin cabeceras icc";
        t["入口函数"] = "Punto de entrada";
        t["插件分类"] = "Categorías de plugins";
        t["宿主回调"] = "Callbacks del host";
        t["视频插件接口"] = "Interfaz plugin de video";
        t["图像处理插件接口"] = "Interfaz plugin de procesamiento";
        t["最小示例插件"] = "Ejemplo mínimo";
        t["Ctrl缩放速度"] = "Velocidad zoom Ctrl";
        t["JPEG质量"] = "Calidad JPEG";
        t["MPV视频插件"] = "Plugin de video MPV";
        t["OpenCV SR插件"] = "Plugin OpenCV SR";
        t["不透明度"] = "Opacidad";
        t["信息栏时长(ms)"] = "Dur. barra info(ms)";
        t["动画时长"] = "Duracion anim.";
        t["力度最大"] = "Fuerza max.";
        t["力度最小"] = "Fuerza min.";
        t["扩散范围"] = "Dispersion";
        t["持续时间(秒)"] = "Duracion(s)";
        t["垂直同步"] = "Sincron. vert.";
        t["始终置顶"] = "Siempre arriba";
        t["最小缩放"] = "Zoom min.";
        t["模糊半径"] = "Radio desenfoque";
        t["滚轮: 切换"] = "Rueda: Cambiar";
        t["滚轮: 缩放"] = "Rueda: Zoom";
        t["滚轮步进"] = "Paso rueda";
        t["点击阈值(ms)"] = "Umbral clic(ms)";
        t["移动当前文件到回收站（Delete键）"] = "Papelera (Supr)";
        t["粘贴曲线（Ctrl+V）"] = "Pegar curva (Ctrl+V)";
        t["缩小图片（方向键下）"] = "Reducir (Abajo)";
        t["缩放速度"] = "Velocidad zoom";
        t["网格细分"] = "Subdiv. malla";
        t["视频减速10%（Shift+方向键下）"] = "Video -10% (Shift+Abajo)";
        t["视频前进5秒（Shift+方向键右）"] = "Video +5s (Shift+Der.)";
        t["视频加速10%（Shift+方向键上）"] = "Video +10% (Shift+Arr.)";
        t["视频后退5秒（Shift+方向键左）"] = "Video -5s (Shift+Izq.)";
        t["视频截帧保存到图片目录（F11）"] = "Capturar frame video (F11)";
        t["视频暂停/播放切换（空格键）"] = "Pausa/repr. video (Espacio)";
        t["边距比例"] = "Ratio margen";
        t["连续切图速率"] = "Velocidad repet.";
        t["退出程序（Esc/Enter/Q）"] = "Salir (Esc/Enter/Q)";
        t["逆时针微调10度（Ctrl+Alt+方向键左）"] = "Antihor. fino 10° (Ctrl+Alt+Izq.)";
        t["逆时针旋转90度-Ctrl方向键左（Ctrl+方向键左）"] = "Rot. antihor. 90° (Ctrl+Izq.)";
        t["逆时针旋转90度（Shift+R）"] = "Rot. antihor. 90° (Shift+R)";
        t["重做操作（Ctrl+Y 或 Shift+Ctrl+Z）"] = "Rehacer (Ctrl+Y/Shift+Ctrl+Z)";
        t["重置"] = "Reiniciar";
        t["键盘步进"] = "Paso teclado";
        t["长按延迟(秒)"] = "Retraso mant.(s)";
        t["间隔最大(秒)"] = "Intervalo max.(s)";
        t["间隔最小(秒)"] = "Intervalo min.(s)";
        t["面板高度"] = "Altura panel";
        t["顺时针微调10度（Ctrl+Alt+方向键右）"] = "Hor. fino 10° (Ctrl+Alt+Der.)";
        t["顺时针旋转90度-Ctrl方向键右（Ctrl+方向键右）"] = "Rot. hor. 90° (Ctrl+Der.)";
        t["顺时针旋转90度（R键）"] = "Rot. hor. 90° (R)";
        t["鼠标"] = "Raton";
        t["插件开关"] = "Interruptores plugin";
        t["插件由独立DLL提供，放于exe同目录plugins子目录"] = "Plugins DLL independ. subcarpeta plugins";
        t["撤销操作（Ctrl+Z）"] = "Deshacer (Ctrl+Z)";
        t["放大图片（方向键上）"] = "Ampliar (Arriba)";
        t["拖拽整条曲线而非单个控制点（Alt+左键拖拽）"] = "Arrastrar curva (Alt+Clic izq.)";
        t["拖拽阈值"] = "Umbral arrastre";
        t["确定"] = "OK";
        t["取消"] = "Cancelar";
        t["应用"] = "Aplicar";
        t["另存为/格式转换（Ctrl+S）"] = "Guardar como (Ctrl+S)";
        t["复制曲线/文件到剪贴板（Ctrl+C）"] = "Copiar curva/archivo (Ctrl+C)";
        t["媒体键：前进5秒"] = "Media: +5s";
        t["媒体键：后退5秒"] = "Media: -5s";
        t["媒体键：播放/暂停"] = "Media: Reproducir/Pausa";
        t["媒体键：静音切换"] = "Media: Silencio";
        t["媒体键：音量减小"] = "Media: Vol-";
        t["媒体键：音量增大"] = "Media: Vol+";
        t["对柔体/布料施加深度冲击（Shift+右键单击）"] = "Impulso profundidad (Shift+Clic der.)";
        t["导航到上一张图片（方向键左）"] = "Imagen anterior (Izquierda)";
        t["导航到下一张图片（方向键右）"] = "Imagen siguiente (Derecha)";
        t["布料: 关"] = "Tela: No";
        t["布料: 开"] = "Tela: Si";
        t["微调图片位置向上（Alt+方向键上）"] = "Ajustar arriba (Alt+Arr.)";
        t["微调图片位置向下（Alt+方向键下）"] = "Ajustar abajo (Alt+Abajo)";
        t["微调图片位置向右（Alt+方向键右）"] = "Ajustar der. (Alt+Der.)";
        t["微调图片位置向左（Alt+方向键左）"] = "Ajustar izq. (Alt+Izq.)";
        t["柔体: 关"] = "Cuerpo blando: No";
        t["柔体: 开"] = "Cuerpo blando: Si";
        t["切换布料物理开关"] = "Alternar tela";
        t["切换微风效果（W键）"] = "Alternar viento (W)";
        t["切换曲线覆盖层显示（B键）"] = "Alternar curvas (B)";
        t["切换柔体物理开关"] = "Alternar cuerpo blando";
        t["切换驻留模式（S键）"] = "Modo residente (S)";
        t["删除所有曲线（Shift+D）"] = "Eliminar todas curvas (Shift+D)";
        t["删除选中曲线（D键）"] = "Eliminar curva (D)";
        t["剪切曲线（Ctrl+X）"] = "Cortar curva (Ctrl+X)";
        // renderer + video panel
        t[" [视频]"] = " [Vídeo]";
        t[" [动图]"] = " [GIF]";
        t["  音量:%d%%"] = "  Vol:%d%%";
        t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1fs (%d%%)";
        t["  速度:%.0f%%"] = "  Veloc:%.0f%%";
        t["  EDSR:处理中..."] = "  EDSR:Procesando...";
        t[" [驻留]"] = " [Residente]";
        t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:驻留  R:旋转  B:显隐  D:删除  Esc:退出"] = "Rueda:Zoom  ←→:Naveg  Der:Curva  Izq:Arrastrar  S:Residente  R:Rotar  B:Mostrar  D:Borrar  Esc:Salir";
        t["爱看看 v1.0"] = "icc v1.0";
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

    // ---- 繁體中文 (zh_TW) ----
    {
        LanguageData& ld = m_languages["zh_TW"];
        ld.code = "zh_TW";
        ld.name = "繁體中文";
        auto& t = ld.translations;
        t["已保存"] = "已儲存";
        t["已复制曲线"] = "已複製曲線";
        t["已剪切曲线"] = "已剪下曲線";
        t["已粘贴曲线"] = "已貼上曲線";
        t["重做"] = "重做";
        t["撤销"] = "復原";
        t["软体编辑"] = "軟體編輯";
        t["右键拖拽"] = "右鍵拖曳";
        t["微风开"] = "微風: 開";
        t["微风关"] = "微風: 關";
        t["曲线已删除"] = "曲線已刪除";
        t["所有曲线已删除"] = "所有曲線已刪除";
        t["暂停"] = "暫停";
        t["播放"] = "播放";
        t["静音"] = "靜音";
        t["删除失败"] = "刪除失敗";
        t["不支持视频格式转换"] = "不支援影片格式轉換";
        t["无曲线可复制"] = "無曲線可複製";
        t["剪贴板为空"] = "剪貼簿為空";
        t["无曲线可剪切"] = "無曲線可剪下";
        t["已添加圆形"] = "已新增圓形";
        t["已添加曲线"] = "已新增曲線";
        t["无图片可保存"] = "無圖片可儲存";
        t["解码失败"] = "解碼失敗";
        t["驻留模式: 开"] = "駐留模式: 開";
        t["驻留模式: 关"] = "駐留模式: 關";
        t["设置"] = "設定";
        t["关闭"] = "關閉";
        t["语言"] = "語言";
        t["显示"] = "顯示";
        t["缩放"] = "縮放";
        t["阴影"] = "陰影";
        t["交互"] = "互動";
        t["窗口"] = "視窗";
        t["插件"] = "外掛";
        t["视频"] = "影片";
        t["柔体"] = "軟體";
        t["布料"] = "布料";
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
        t["视图变换"] = "檢視變換";
        t["顺时针旋转90°"] = "順時針旋轉90°";
        t["逆时针旋转90°"] = "逆時針旋轉90°";
        t["放大"] = "放大";
        t["缩小"] = "縮小";
        t["适应窗口"] = "適應視窗";
        t["实际像素 1:1"] = "實際像素 1:1";
        t["视频控制"] = "影片控制";
        t["播放"] = "播放";
        t["暂停"] = "暫停";
        t["后退 5秒"] = "後退 5秒";
        t["前进 5秒"] = "前進 5秒";
        t["加速"] = "加速";
        t["减速"] = "減速";
        t["驻留模式"] = "常駐模式";
        t["退出驻留模式"] = "退出常駐模式";
        t["隐藏软体编辑"] = "隱藏軟體編輯";
        t["软体编辑"] = "軟體編輯";
        t["视频截帧"] = "視訊截幀";
        t["留空=用户图片目录"] = "留空=使用者圖片目錄";
        t["浏览..."] = "瀏覽...";
        t["复制文件"] = "複製檔案";
        t["另存为..."] = "另存為...";
        t["删除文件"] = "刪除檔案";
        t["已复制"] = "已複製";
        t["已删除"] = "已刪除";
        t["柔体: 开"] = "軟體: 開";
        t["柔体: 关"] = "軟體: 關";
        t["布料: 开"] = "布料: 開";
        t["布料: 关"] = "布料: 關";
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
        t["阴影开关"] = "陰影";
        t["预加载数量"] = "預載入數量";
        t["柔体开关"] = "軟體";
        t["重力加速度"] = "重力加速度";
        t["物理帧率"] = "物理幀率";
        t["物理缩放"] = "物理縮放";
        t["柔体质量"] = "軟體質量";
        t["柔体网格"] = "軟體網格";
        t["约束迭代"] = "約束迭代";
        t["阻尼比"] = "阻尼比";
        t["刚度"] = "剛度";
        t["弹簧刚度"] = "彈簧剛度";
        t["穹顶高度"] = "穹頂高度";
        t["碰撞迭代"] = "碰撞迭代";
        t["柔体初始与交互"] = "軟體初始與互動";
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
        t["布料开关"] = "布料";
        t["布料网格"] = "布料網格";
        t["布料质量"] = "布料質量";
        t["布料阻尼"] = "布料阻尼";
        t["布料刚度"] = "布料剛度";
        t["布料弹簧"] = "布料彈簧";
        t["布料拖拽惯性"] = "布料拖曳慣性";
        t["布料初始与交互"] = "布料初始與互動";
        t["布料初始冲量"] = "布料初始衝量";
        t["布料最大拉伸"] = "布料最大拉伸";
        t["布料右键单击冲量"] = "布料右鍵點擊衝量";
        t["布料右键冲量半径"] = "布料右鍵衝量半徑";
        t["布料右键拖拽截断"] = "布料右鍵拖曳截斷";
        t["布料右键拖拽半径"] = "布料右鍵拖曳半徑";
        t["布料右键拖拽力度"] = "布料右鍵拖曳力度";
        t["微风开关"] = "微風";
        t["方向"] = "方向";
        t["已加载插件"] = "已載入外掛";
        t["  无"] = "  無";
        t["设置改变即时生效，Esc关闭"] = "設定即時生效，Esc關閉";
        // Keybind — Settings category
        t["打开/关闭设置界面（F10固定）"] = "開啟/關閉設定介面（F10固定）";
        t["打开键鼠设置界面（F1固定）"] = "開啟鍵鼠設定介面（F1固定）";
        t["插件API参考 v1"] = "外掛API參考 v1";
        t["供第三方开发者参考 —— 纯DLL插件，无需icc头文件"] = "供第三方開發者參考 — 純DLL外掛，無需icc標頭檔";
        t["入口函数"] = "進入點";
        t["插件分类"] = "外掛分類";
        t["宿主回调"] = "宿主回呼";
        t["视频插件接口"] = "視訊外掛介面";
        t["图像处理插件接口"] = "影像處理外掛介面";
        t["最小示例插件"] = "最小範例外掛";
        t["Ctrl缩放速度"] = "Ctrl縮放速度";
        t["JPEG质量"] = "JPEG品質";
        t["MPV视频插件"] = "MPV影片外掛";
        t["OpenCV SR插件"] = "OpenCV SR外掛";
        t["不透明度"] = "不透明度";
        t["信息栏时长(ms)"] = "資訊列時長(ms)";
        t["动画时长"] = "動畫時長";
        t["力度最大"] = "力度最大";
        t["力度最小"] = "力度最小";
        t["扩散范围"] = "擴散範圍";
        t["持续时间(秒)"] = "持續時間(秒)";
        t["垂直同步"] = "垂直同步";
        t["始终置顶"] = "始終置頂";
        t["最小缩放"] = "最小縮放";
        t["模糊半径"] = "模糊半徑";
        t["滚轮: 切换"] = "滾輪: 切換";
        t["滚轮: 缩放"] = "滾輪: 縮放";
        t["滚轮步进"] = "滾輪步進";
        t["点击阈值(ms)"] = "點擊閾值(ms)";
        t["移动当前文件到回收站（Delete键）"] = "移動檔案到資源回收筒（Delete鍵）";
        t["粘贴曲线（Ctrl+V）"] = "貼上曲線（Ctrl+V）";
        t["缩小图片（方向键下）"] = "縮小圖片（方向鍵下）";
        t["缩放速度"] = "縮放速度";
        t["网格细分"] = "網格細分";
        t["视频减速10%（Shift+方向键下）"] = "影片減速10%（Shift+方向鍵下）";
        t["视频前进5秒（Shift+方向键右）"] = "影片前進5秒（Shift+方向鍵右）";
        t["视频加速10%（Shift+方向键上）"] = "影片加速10%（Shift+方向鍵上）";
        t["视频后退5秒（Shift+方向键左）"] = "影片後退5秒（Shift+方向鍵左）";
        t["视频截帧保存到图片目录（F11）"] = "影片截幀儲存（F11）";
        t["视频暂停/播放切换（空格键）"] = "影片暫停/播放（空格鍵）";
        t["边距比例"] = "邊距比例";
        t["连续切图速率"] = "連續切圖速率";
        t["退出程序（Esc/Enter/Q）"] = "退出程式（Esc/Enter/Q）";
        t["逆时针微调10度（Ctrl+Alt+方向键左）"] = "逆時針微調10度（Ctrl+Alt+方向鍵左）";
        t["逆时针旋转90度-Ctrl方向键左（Ctrl+方向键左）"] = "逆時針旋轉90度（Ctrl+方向鍵左）";
        t["逆时针旋转90度（Shift+R）"] = "逆時針旋轉90度（Shift+R）";
        t["重做操作（Ctrl+Y 或 Shift+Ctrl+Z）"] = "重做操作（Ctrl+Y 或 Shift+Ctrl+Z）";
        t["重置"] = "重設";
        t["键盘步进"] = "鍵盤步進";
        t["长按延迟(秒)"] = "長按延遲(秒)";
        t["间隔最大(秒)"] = "間隔最大(秒)";
        t["间隔最小(秒)"] = "間隔最小(秒)";
        t["面板高度"] = "面板高度";
        t["顺时针微调10度（Ctrl+Alt+方向键右）"] = "順時針微調10度（Ctrl+Alt+方向鍵右）";
        t["顺时针旋转90度-Ctrl方向键右（Ctrl+方向键右）"] = "順時針旋轉90度（Ctrl+方向鍵右）";
        t["顺时针旋转90度（R键）"] = "順時針旋轉90度（R鍵）";
        t["鼠标"] = "滑鼠";
        t["插件开关"] = "外掛開關";
        t["插件由独立DLL提供，放于exe同目录plugins子目录"] = "外掛由獨立DLL提供，放於exe同目錄plugins子目錄";
        t["撤销操作（Ctrl+Z）"] = "復原操作（Ctrl+Z）";
        t["放大图片（方向键上）"] = "放大圖片（方向鍵上）";
        t["拖拽整条曲线而非单个控制点（Alt+左键拖拽）"] = "拖曳整條曲線而非單個控制點（Alt+左鍵拖曳）";
        t["拖拽阈值"] = "拖曳閾值";
        t["确定"] = "確定";
        t["取消"] = "取消";
        t["应用"] = "套用";
        t["另存为/格式转换（Ctrl+S）"] = "另存為/格式轉換（Ctrl+S）";
        t["复制曲线/文件到剪贴板（Ctrl+C）"] = "複製曲線/檔案到剪貼簿（Ctrl+C）";
        t["媒体键：前进5秒"] = "媒體鍵：前進5秒";
        t["媒体键：后退5秒"] = "媒體鍵：後退5秒";
        t["媒体键：播放/暂停"] = "媒體鍵：播放/暫停";
        t["媒体键：静音切换"] = "媒體鍵：靜音切換";
        t["媒体键：音量减小"] = "媒體鍵：音量減小";
        t["媒体键：音量增大"] = "媒體鍵：音量增大";
        t["对柔体/布料施加深度冲击（Shift+右键单击）"] = "對軟體/布料施加深度衝擊（Shift+右鍵點擊）";
        t["导航到上一张图片（方向键左）"] = "導航到上一張圖片（方向鍵左）";
        t["导航到下一张图片（方向键右）"] = "導航到下一張圖片（方向鍵右）";
        t["微调图片位置向上（Alt+方向键上）"] = "微調圖片位置向上（Alt+方向鍵上）";
        t["微调图片位置向下（Alt+方向键下）"] = "微調圖片位置向下（Alt+方向鍵下）";
        t["微调图片位置向右（Alt+方向键右）"] = "微調圖片位置向右（Alt+方向鍵右）";
        t["微调图片位置向左（Alt+方向键左）"] = "微調圖片位置向左（Alt+方向鍵左）";
        t["切换布料物理开关"] = "切換布料物理開關";
        t["切换微风效果（W键）"] = "切換微風效果（W鍵）";
        t["切换曲线覆盖层显示（B键）"] = "切換曲線覆蓋層顯示（B鍵）";
        t["切换柔体物理开关"] = "切換軟體物理開關";
        t["切换驻留模式（S键）"] = "切換駐留模式（S鍵）";
        t["删除所有曲线（Shift+D）"] = "刪除所有曲線（Shift+D）";
        t["删除选中曲线（D键）"] = "刪除選中曲線（D鍵）";
        t["剪切曲线（Ctrl+X）"] = "剪下曲線（Ctrl+X）";
        // renderer + video panel
        t[" [视频]"] = " [影片]";
        t[" [动图]"] = " [動圖]";
        t["  音量:%d%%"] = "  音量:%d%%";
        t["  %.1f/%.1f秒 (%d%%)"] = "  %.1f/%.1f秒 (%d%%)";
        t["  速度:%.0f%%"] = "  速度:%.0f%%";
        t["  EDSR:处理中..."] = "  EDSR:處理中...";
        t[" [驻留]"] = " [駐留]";
        t["滚轮:缩放  左右:导航  右键:画曲线  左键:控制点  S:驻留  R:旋转  B:显隐  D:删除  Esc:退出"] = "滾輪:縮放  左右:導航  右鍵:畫曲線  左鍵:控制點  S:駐留  R:旋轉  B:顯隱  D:刪除  Esc:退出";
        t["爱看看 v1.0"] = "icc v1.0";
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
    m_availableList.push_back({"zh_TW", "繁體中文"});
    m_availableList.push_back({"ja_JP", "日本語"});
    m_availableList.push_back({"fr_FR", "Français"});
    m_availableList.push_back({"de_DE", "Deutsch"});
    m_availableList.push_back({"es_ES", "Español"});
}

void I18n::init() {
    m_currentCode = "en_US";  // fallback default

#ifdef _WIN32
    // Detect system language on first run (no language.json yet)
    // Use GetUserDefaultUILanguage() to get the user's UI language preference
    LANGID uiLang = GetUserDefaultUILanguage();
    DWORD primary = PRIMARYLANGID(uiLang);
    switch (primary) {
        case LANG_CHINESE: {
            // Sub-language distinguishes simplified vs traditional
            DWORD sub = SUBLANGID(uiLang);
            if (sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG ||
                sub == SUBLANG_CHINESE_MACAU || sub == SUBLANG_CHINESE_SINGAPORE) {
                // Singapore uses simplified; HK/Macau use traditional
                if (sub == SUBLANG_CHINESE_SINGAPORE)
                    m_currentCode = "zh_CN";
                else
                    m_currentCode = "zh_TW";
            } else {
                m_currentCode = "zh_CN";  // Simplified Chinese (default for PRC)
            }
            break;
        }
        case LANG_JAPANESE: m_currentCode = "ja_JP"; break;
        case LANG_FRENCH:   m_currentCode = "fr_FR"; break;
        case LANG_GERMAN:   m_currentCode = "de_DE"; break;
        case LANG_SPANISH:  m_currentCode = "es_ES"; break;
        default:            m_currentCode = "en_US"; break;
    }

    // Ensure language.json exists in exe directory
    char exePath[MAX_PATH];
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
        char* s = strrchr(exePath, '\\');
        if (s) {
            *s = '\0';
            std::string jsonPath = std::string(exePath) + "\\language.json";
            m_jsonPath = jsonPath;
            if (!std::filesystem::exists(jsonPath)) {
                // First run: write default language.json with detected language
                dbgPrint("[i18n] Detected system language: %s\n", m_currentCode.c_str());
                save(jsonPath);
            } else {
                // Load user customizations (merges over built-in defaults)
                load(jsonPath);
            }
        }
    }
#endif
}

void I18n::load(const std::string& path) {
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
        // Language selection is stored ONLY in icc.json (by settingsInit).
        // language.json stores custom translations only.

        // Load custom languages (merge over defaults)
        if (j.contains("languages") && j["languages"].is_object()) {
            for (auto& [code, langData] : j["languages"].items()) {
                if (code == "zh_CN") continue;  // zh_CN is always identity

                LanguageData& ld = m_languages[code];
                ld.code = code;
                if (langData.contains("name"))
                    ld.name = langData["name"].get<std::string>();
                if (langData.contains("translations") && langData["translations"].is_object()) {
                    for (auto& [key, val] : langData["translations"].items()) {
                        ld.translations[key] = val.get<std::string>();
                    }
                }

                // Add to available list if not present
                bool found = false;
                for (auto& p : m_availableList) {
                    if (p.first == code) { found = true; break; }
                }
                if (!found) {
                    m_availableList.push_back({code, ld.name});
                }
            }
        }
    } catch (const std::exception& e) {
        dbgPrint("[i18n] Failed to load language.json: %s\n", e.what());
    }
}

void I18n::save(const std::string& path) const {
    try {
        json j;
        // NOTE: current_language is intentionally NOT written to language.json.
        // Language selection is stored ONLY in icc.json.
        // language.json stores custom translations only.
        j["languages"] = json::object();

        for (auto& [code, ld] : m_languages) {
            if (code == "zh_CN") continue;  // Don't save identity language

            json langObj;
            langObj["name"] = ld.name;
            langObj["translations"] = json::object();
            for (auto& [key, val] : ld.translations) {
                langObj["translations"][key] = val;
            }
            j["languages"][code] = langObj;
        }

        std::ofstream ofs(path);
        ofs << j.dump(2);
        ofs.close();
    } catch (const std::exception& e) {
        dbgPrint("[i18n] Failed to save language.json: %s\n", e.what());
    }
}

void I18n::setLanguage(const std::string& code) {
    if (m_languages.count(code)) {
        m_currentCode = code;
    }
}

void I18n::setLanguage(Language lang) {
    switch (lang) {
        case Language::en_US: m_currentCode = "en_US"; break;
        case Language::zh_CN: m_currentCode = "zh_CN"; break;
        case Language::zh_TW: m_currentCode = "zh_TW"; break;
        case Language::ja_JP: m_currentCode = "ja_JP"; break;
        case Language::fr_FR: m_currentCode = "fr_FR"; break;
        case Language::de_DE: m_currentCode = "de_DE"; break;
        case Language::es_ES: m_currentCode = "es_ES"; break;
        default: m_currentCode = "en_US"; break;
    }
}

std::string I18n::currentLanguageName() const {
    for (auto& p : m_availableList) {
        if (p.first == m_currentCode) return p.second;
    }
    return m_currentCode;
}

const std::vector<std::pair<std::string, std::string>>& I18n::availableLanguages() const {
    return m_availableList;
}

const char* I18n::tr(const char* key) const {
    if (!key) return "";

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

std::string I18n::trs(const std::string& key) const {
    return std::string(tr(key.c_str()));
}

void I18n::addLanguage(const std::string& code, const std::string& name) {
    LanguageData& ld = m_languages[code];
    ld.code = code;
    ld.name = name;
    m_availableList.push_back({code, name});
}

void I18n::setTranslation(const std::string& langCode, const std::string& key, const std::string& value) {
    m_languages[langCode].translations[key] = value;
}

bool I18n::hasTranslation(const std::string& key) const {
    auto it = m_languages.find(m_currentCode);
    if (it == m_languages.end()) return false;
    return it->second.translations.count(key) > 0;
}
