"""
幻灯片播放 — 展示定时器和文件导航控制
按 S 键启动/停止自动翻页幻灯片
间隔3秒切换下一张图片
"""
import icc
import threading
import time

_playing = False
_thread = None
_interval = 3.0  # 秒

def slideshow_loop():
    while _playing:
        time.sleep(_interval)
        if not _playing:
            break
        icc.navigate_file(1)
        icc.log("[slideshow] next")

def on_input(event_type, key, x, y, mods, userdata):
    global _playing, _thread
    if event_type == 0 and key == ord('S'):
        _playing = not _playing
        if _playing:
            icc.show_toast(f"幻灯片开始 ({_interval}秒/张)")
            _thread = threading.Thread(target=slideshow_loop, daemon=True)
            _thread.start()
        else:
            icc.show_toast("幻灯片停止")
        icc.log(f"[slideshow] playing={_playing}")
        return True
    return False

icc.on_input(on_input)
icc.log("[slideshow] 已加载：按S键开始/停止幻灯片")
