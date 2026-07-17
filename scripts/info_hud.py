"""
图片信息HUD — 展示系统信息、配置读写、剪贴板操作
按 I 键显示当前图片信息toast并复制到剪贴板
按 W 键切换窗口置顶
"""
import icc

def on_input(event_type, key, x, y, mods, userdata):
    if event_type != 0:
        return False

    # I键：显示信息+复制路径
    if key == ord('I'):
        src = icc.viewer_get_current_source() or "无"
        w, h = icc.viewer_get_image_size()
        sw, sh = icc.viewer_get_screen_size()
        scale = icc.viewer_get_scale()
        rot = icc.viewer_get_rotation()
        idx = icc.get_current_file_index()
        total = icc.get_file_count()
        ver = icc.get_icc_version()

        info = f"{src} | {w}x{h} | scale={scale:.2f} rot={rot} | {idx+1}/{total} | icc {ver}"
        icc.show_toast(info)
        icc.clipboard_copy_text(src)
        icc.log(f"[info] {info}")
        return True

    # W键：窗口置顶
    if key == ord('W'):
        # 读当前状态
        always_top = icc.config_get("always_on_top", type="bool")
        new_val = not always_top
        icc.config_set("always_on_top", new_val)
        icc.window_set_always_on_top(new_val)
        icc.show_toast(f"窗口置顶: {'ON' if new_val else 'OFF'}")
        icc.log(f"[window] always_on_top={new_val}")
        return True

    # C键：复制图片路径到剪贴板
    if key == ord('C'):
        src = icc.viewer_get_current_source()
        if src:
            icc.clipboard_copy_text(src)
            icc.show_toast(f"已复制: {src}")
        return True

    return False

icc.on_input(on_input)
icc.log("[info_hud] 已加载：I=图片信息 C=复制路径 W=窗口置顶")
