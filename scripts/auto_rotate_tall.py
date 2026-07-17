"""
自动旋转大图 — 展示viewer控制和on_update事件
长图(宽>高*3)自动旋转90度方便查看
"""
import icc

_done = {}

def on_img(source, w, h):
    if not source or source in _done:
        return
    _done[source] = True

    # 长图自动旋转
    if w > h * 3:
        icc.viewer_set_rotation(90)
        icc.show_toast("长图已旋转90°")
        icc.log(f"[auto_rotate] {source} {w}x{h} -> rotated 90")
    else:
        icc.viewer_set_rotation(0)

icc.on_image_loaded(on_img)
icc.log("[auto_rotate] 已加载：长图自动旋转")
