"""
图像滤镜 — 展示像素操作和display_override能力
按 F 键循环切换滤镜：原图→反色→灰度→高对比→原图
"""
import icc

_filters = ["原图", "反色", "灰度", "高对比"]
_filter_idx = 0
_last_source = None

def apply_filter(pixels, w, h, mode):
    """对RGBA像素应用滤镜，返回新像素"""
    data = bytearray(pixels)
    n = len(data)

    if mode == "反色":
        for i in range(0, n, 4):
            data[i] = 255 - data[i]       # R
            data[i+1] = 255 - data[i+1]   # G
            data[i+2] = 255 - data[i+2]   # B
            # alpha不变

    elif mode == "灰度":
        for i in range(0, n, 4):
            gray = int(data[i] * 0.299 + data[i+1] * 0.587 + data[i+2] * 0.114)
            data[i] = data[i+1] = data[i+2] = gray

    elif mode == "高对比":
        contrast = 1.5
        for i in range(0, n, 4):
            for c in range(3):
                v = data[i+c] / 255.0
                v = (v - 0.5) * contrast + 0.5
                data[i+c] = max(0, min(255, int(v * 255)))

    return bytes(data)

def on_input(event_type, key, x, y, mods, userdata):
    global _filter_idx
    if event_type == 0 and key == ord('F'):
        _filter_idx = (_filter_idx + 1) % len(_filters)
        mode = _filters[_filter_idx]
        icc.show_toast(f"滤镜: {mode}")

        if mode == "原图":
            icc.clear_display_override()
        else:
            result = icc.get_original_pixels()
            if result:
                px, w, h = result
                filtered = apply_filter(px, w, h, mode)
                icc.set_display_override(filtered, w, h)
                icc.log(f"[filter] {mode} applied to {w}x{h}")
        return True
    return False

def on_img(source, w, h):
    # 图片切换时重置滤镜索引，但不主动clear override
    # (避免和其他脚本如upscale_small冲突)
    global _filter_idx
    if _filter_idx != 0:
        _filter_idx = 0
        icc.clear_display_override()

icc.on_input(on_input)
icc.on_image_loaded(on_img)
icc.log("[image_filter] 已加载：按F键循环滤镜")
