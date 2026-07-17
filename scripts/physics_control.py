"""
物理效果控制 — 展示physics API控制能力
按 P 键切换物理开关，按 R 键重置物理
on_update回调监控物理状态
"""
import icc

_last_enabled = None
_frame_count = 0

def on_update(time):
    global _last_enabled, _frame_count
    _frame_count += 1

    enabled = icc.physics_is_enabled()
    if enabled != _last_enabled:
        _last_enabled = enabled
        if enabled:
            params = icc.physics_get_params()
            icc.log(f"[physics] 已启用 g={params[0]:.1f} mass={params[1]:.1f} "
                    f"damp={params[2]:.2f} stiff={params[3]:.1f} springK={params[4]:.1f}")
            pc = icc.physics_get_particle_count()
            icc.show_toast(f"物理引擎 ON ({pc}质点)")

            # poke一下展示physics_poke
            icc.physics_poke(0.5, 0.5, 2.0)
            icc.log("[physics] poke center (0.5, 0.5, 2.0)")
        else:
            icc.show_toast("物理引擎 OFF")

def on_input(event_type, key, x, y, mods, userdata):
    # event_type: 0=key_down
    if event_type == 0:
        if key == ord('P'):
            cur = icc.physics_is_enabled()
            icc.physics_set_enabled(not cur)
            return True
        if key == ord('R'):
            icc.physics_reset()
            icc.show_toast("物理已重置")
            icc.log("[physics] reset")
            return True
    return False

icc.on_update(on_update)
icc.on_input(on_input)
icc.log("[physics_ctrl] 已加载：按P切换物理，按R重置")
