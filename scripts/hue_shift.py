"""
实时色相旋转 — 展示每帧像素处理+display_override能力
按 H 键切换色相旋转动画
"""
import icc
import math

_active = False
_hue = 0.0
_last_source = None
_prev_w = 0
_prev_h = 0

def rotate_hue(pixels, w, h, angle):
    """快速色相旋转（近似HSV hue shift）"""
    data = bytearray(pixels)
    cos_a = math.cos(angle)
    sin_a = math.sin(angle) * 0.5

    for i in range(0, len(data), 4):
        r, g, b = data[i], data[i+1], data[i+2]
        # 简化色相旋转矩阵
        data[i] = max(0, min(255, int(r * (cos_a + (1-cos_a)/3) + g * ((1-cos_a)/3 - sin_a) + b * ((1-cos_a)/3 + sin_a))))
        data[i+1] = max(0, min(255, int(r * ((1-cos_a)/3 + sin_a) + g * (cos_a + (1-cos_a)/3) + b * ((1-cos_a)/3 - sin_a))))
        data[i+2] = max(0, min(255, int(r * ((1-cos_a)/3 - sin_a) + g * ((1-cos_a)/3 + sin_a) + b * (cos_a + (1-cos_a)/3))))

    return bytes(data)

def on_update(time):
    global _hue
    if not _active:
        return
    _hue += 0.05
    result = icc.get_original_pixels()
    if result:
        px, w, h = result
        rotated = rotate_hue(px, w, h, _hue)
        icc.set_display_override(rotated, w, h)

def on_input(event_type, key, x, y, mods, userdata):
    global _active
    if event_type == 0 and key == ord('H'):
        _active = not _active
        if _active:
            icc.show_toast("色相旋转 ON")
        else:
            icc.clear_display_override()
            icc.show_toast("色相旋转 OFF")
        icc.log(f"[hue_shift] active={_active}")
        return True
    return False

def on_img(source, w, h):
    # 图片切换时关闭色相动画（如正在运行）
    global _active
    if _active:
        icc.clear_display_override()
        _active = False

icc.on_update(on_update)
icc.on_input(on_input)
icc.on_image_loaded(on_img)
icc.log("[hue_shift] 已加载：按H键色相旋转动画")
