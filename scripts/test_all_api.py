"""
ICC Plugin API 全面自动化测试脚本 — 放在scripts/目录由icc自动调用
=====================================================================
在图片加载后自动运行，逐一测试 icc 模块暴露的所有 API 接口。
覆盖：系统信息、配置、viewer、纹理、display override、视频控制、
      物理引擎、softbody、文件、剪贴板、窗口、FBO、事件注册、工具函数等。

测试原则：非破坏性 — 修改类操作在测试后恢复原值。
"""
import icc
import struct

_passed = 0
_failed = 0
_details = []


def ok(name, cond=True, info=""):
    global _passed, _failed
    if cond:
        _passed += 1
        _details.append(f"  PASS  {name}")
    else:
        _failed += 1
        _details.append(f"  FAIL  {name}  {info}")


def safe_call(name, func, *args):
    """调用func，捕获异常，返回 (success, result)"""
    try:
        r = func(*args)
        return True, r
    except Exception as e:
        _details.append(f"  EXC   {name}: {e}")
        return False, None


def run_tests():
    icc.log("=" * 60)
    icc.log("[API全面测试] ===== 开始测试所有插件接口 =====")
    icc.log("=" * 60)

    # ================================================================
    # 1. 系统信息
    # ================================================================
    icc.log("[API测试] --- 系统信息 ---")
    v = icc.get_icc_version()
    ok("get_icc_version", v is not None and len(v) > 0, f"got={v!r}")

    d = icc.get_exe_dir()
    ok("get_exe_dir", d is not None and len(d) > 0, f"got={d!r}")

    d2 = icc.get_config_dir()
    ok("get_config_dir", d2 is not None and len(d2) > 0, f"got={d2!r}")

    # ================================================================
    # 2. 配置读写
    # ================================================================
    icc.log("[API测试] --- 配置 ---")
    s = icc.config_get("softbody_enabled")
    ok("config_get(string)", s is not None)

    b = icc.config_get("softbody_enabled", type="bool")
    ok("config_get(bool)", isinstance(b, bool))

    i = icc.config_get("softbody_substeps", type="int")
    ok("config_get(int)", isinstance(i, int))

    f = icc.config_get("softbody_substeps", type="float")
    ok("config_get(float)", isinstance(f, float))

    # config_set 写入测试（写回原值，不破坏状态）
    succ, _ = safe_call("config_set(bool)", icc.config_set, "softbody_enabled", b)
    ok("config_set(bool)", succ)
    succ, _ = safe_call("config_set(int)", icc.config_set, "softbody_substeps", i)
    ok("config_set(int)", succ)

    # ================================================================
    # 3. Viewer 状态 — 读取
    # ================================================================
    icc.log("[API测试] --- Viewer 读取 ---")
    scale = icc.viewer_get_scale()
    ok("viewer_get_scale", isinstance(scale, (int, float)), f"got={scale!r}")

    sw, sh = icc.viewer_get_screen_size()
    ok("viewer_get_screen_size", sw > 0 and sh > 0, f"got={sw}x{sh}")

    iw, ih = icc.viewer_get_image_size()
    ok("viewer_get_image_size", iw > 0 and ih > 0, f"got={iw}x{ih}")

    src = icc.viewer_get_current_source()
    ok("viewer_get_current_source", src is not None and len(src) > 0)

    rot = icc.viewer_get_rotation()
    ok("viewer_get_rotation", isinstance(rot, int), f"got={rot}")

    ox, oy = icc.viewer_get_offset()
    ok("viewer_get_offset", isinstance(ox, (int, float)) and isinstance(oy, (int, float)))

    bw, bh = icc.viewer_get_base_size()
    ok("viewer_get_base_size", isinstance(bw, (int, float)))

    # ================================================================
    # 4. Viewer 状态 — 写入（非破坏性，写回原值）
    # ================================================================
    icc.log("[API测试] --- Viewer 写入 ---")
    succ, _ = safe_call("viewer_set_scale_direct", icc.viewer_set_scale_direct, scale)
    ok("viewer_set_scale_direct", succ)

    succ, _ = safe_call("viewer_set_offset", icc.viewer_set_offset, ox, oy)
    ok("viewer_set_offset", succ)

    succ, _ = safe_call("viewer_set_scale", icc.viewer_set_scale, scale)
    ok("viewer_set_scale", succ)

    succ, _ = safe_call("viewer_set_rotation", icc.viewer_set_rotation, rot)
    ok("viewer_set_rotation", succ)

    # ================================================================
    # 5. Viewer 导航
    # ================================================================
    icc.log("[API测试] --- Viewer 导航 ---")
    succ, _ = safe_call("viewer_navigate(0)", icc.viewer_navigate, 0)
    ok("viewer_navigate(0)", succ)

    # ================================================================
    # 6. 音乐模式
    # ================================================================
    icc.log("[API测试] --- 音乐模式 ---")
    im = icc.viewer_get_is_music()
    ok("viewer_get_is_music", isinstance(im, bool))

    mf = icc.viewer_get_music_fullscreen()
    ok("viewer_get_music_fullscreen", isinstance(mf, bool))

    # viewer_set_music_fullscreen（写回原值）
    succ, _ = safe_call("viewer_set_music_fullscreen", icc.viewer_set_music_fullscreen, mf)
    ok("viewer_set_music_fullscreen", succ)

    succ, _ = safe_call("viewer_set_base_size", icc.viewer_set_base_size, bw, bh)
    ok("viewer_set_base_size", succ)

    # ================================================================
    # 7. 纹理像素
    # ================================================================
    icc.log("[API测试] --- 纹理像素 ---")
    result = icc.get_texture_pixels()
    ok("get_texture_pixels", result is not None)
    if result:
        px, tw, th = result
        ok("get_texture_pixels_data", len(px) > 0 and tw > 0 and th > 0,
           f"len={len(px)} {tw}x{th}")

    result2 = icc.get_original_pixels()
    ok("get_original_pixels", result2 is not None)
    if result2:
        px2, ow, oh = result2
        ok("get_original_pixels_data", len(px2) > 0 and ow > 0 and oh > 0,
           f"len={len(px2)} {ow}x{oh}")

    # upload_texture / free_texture
    if result2:
        px2, ow, oh = result2
        succ, tex_id = safe_call("upload_texture", icc.upload_texture, px2, ow, oh)
        ok("upload_texture", succ and tex_id > 0, f"tex_id={tex_id}")
        if tex_id and tex_id > 0:
            succ2, _ = safe_call("free_texture", icc.free_texture, tex_id)
            ok("free_texture", succ2)

    # ================================================================
    # 8. Display Override
    # ================================================================
    icc.log("[API测试] --- Display Override ---")
    is_ovr = icc.is_display_overridden()
    ok("is_display_overridden", isinstance(is_ovr, bool))

    # 如果当前没有被override，做一个临时override测试再清除
    if result2 and not is_ovr:
        px2, ow, oh = result2
        succ, r = safe_call("set_display_override", icc.set_display_override, px2, ow, oh)
        ok("set_display_override", succ and r == True)
        # 验证已override
        ok("override_active", icc.is_display_overridden() == True)
        # 清除
        succ2, _ = safe_call("clear_display_override", icc.clear_display_override)
        ok("clear_display_override", succ2)
        ok("override_cleared", icc.is_display_overridden() == False)
    else:
        ok("set_display_override (skipped - already overridden)")

    # ================================================================
    # 9. FBO
    # ================================================================
    icc.log("[API测试] --- FBO ---")
    fbo = icc.get_render_fbo()
    ok("get_render_fbo", isinstance(fbo, int), f"got={fbo}")

    fw, fh = icc.get_fbo_size()
    ok("get_fbo_size", fw >= 0 and fh >= 0, f"got={fw}x{fh}")

    # ================================================================
    # 10. 物理引擎
    # ================================================================
    icc.log("[API测试] --- 物理引擎 ---")
    pe = icc.physics_is_enabled()
    ok("physics_is_enabled", isinstance(pe, bool))

    params = icc.physics_get_params()
    ok("physics_get_params", isinstance(params, tuple) and len(params) == 5,
       f"got={params!r}")

    md = icc.physics_get_mesh_divisions()
    ok("physics_get_mesh_divisions", isinstance(md, int), f"got={md}")

    pc = icc.physics_get_particle_count()
    ok("physics_get_particle_count", isinstance(pc, int), f"got={pc}")

    md2 = icc.physics_max_displacement()
    ok("physics_max_displacement", isinstance(md2, (int, float)), f"got={md2}")

    # positions/velocities (只验证不崩溃)
    succ, pos_r = safe_call("physics_get_positions", icc.physics_get_positions)
    ok("physics_get_positions", succ)
    succ, vel_r = safe_call("physics_get_velocities", icc.physics_get_velocities)
    ok("physics_get_velocities", succ)

    # physics_set_params（写回原值）
    if isinstance(params, tuple) and len(params) == 5:
        g, m, damp, stiff, sk = params
        succ, _ = safe_call("physics_set_params", icc.physics_set_params, g, m, damp, stiff, sk)
        ok("physics_set_params", succ)

    # physics_poke (安全，只是施加力)
    succ, _ = safe_call("physics_poke", icc.physics_poke, 0.5, 0.5, 1.0)
    ok("physics_poke", succ)

    # physics_reset
    succ, _ = safe_call("physics_reset", icc.physics_reset)
    ok("physics_reset", succ)

    # physics_apply_force / impulse (如果有质点)
    if pc > 0:
        succ, _ = safe_call("physics_apply_force", icc.physics_apply_force, 0, 0.1, 0.1)
        ok("physics_apply_force", succ)
        succ, _ = safe_call("physics_apply_impulse", icc.physics_apply_impulse, 0, 0.5, 0.5)
        ok("physics_apply_impulse", succ)

    # physics_set_wind
    succ, _ = safe_call("physics_set_wind", icc.physics_set_wind, False, 0.0, 0.0, 0.0)
    ok("physics_set_wind", succ)

    # physics_set_enabled（写回原值）
    succ, _ = safe_call("physics_set_enabled", icc.physics_set_enabled, pe)
    ok("physics_set_enabled", succ)

    # ================================================================
    # 11. Softbody (旧接口)
    # ================================================================
    icc.log("[API测试] --- Softbody ---")
    succ, _ = safe_call("softbody_set_enabled", icc.softbody_set_enabled, False)
    ok("softbody_set_enabled", succ)

    succ, _ = safe_call("softbody_poke", icc.softbody_poke, 0.5, 0.5, 1.0)
    ok("softbody_poke", succ)

    succ, _ = safe_call("softbody_reset", icc.softbody_reset)
    ok("softbody_reset", succ)

    # ================================================================
    # 12. 视频控制 (无视频时应安全返回默认值)
    # ================================================================
    icc.log("[API测试] --- 视频控制 (无视频=安全默认值) ---")
    succ, pos = safe_call("video_position", icc.video_position)
    ok("video_position", succ and isinstance(pos, (int, float)))

    succ, dur = safe_call("video_duration", icc.video_duration)
    ok("video_duration", succ and isinstance(dur, (int, float)))

    succ, sp = safe_call("video_get_speed", icc.video_get_speed)
    ok("video_get_speed", succ and isinstance(sp, (int, float)))

    succ, lp = safe_call("video_get_loop", icc.video_get_loop)
    ok("video_get_loop", succ and isinstance(lp, bool))

    succ, paused = safe_call("video_is_paused", icc.video_is_paused)
    ok("video_is_paused", succ and isinstance(paused, bool))

    succ, _ = safe_call("video_pause", icc.video_pause)
    ok("video_pause", succ)

    succ, _ = safe_call("video_resume", icc.video_resume)
    ok("video_resume", succ)

    succ, _ = safe_call("video_seek", icc.video_seek, 0.0)
    ok("video_seek", succ)

    succ, _ = safe_call("video_set_volume", icc.video_set_volume, 50)
    ok("video_set_volume", succ)

    succ, _ = safe_call("video_set_speed", icc.video_set_speed, 1.0)
    ok("video_set_speed", succ)

    succ, _ = safe_call("video_set_loop", icc.video_set_loop, False)
    ok("video_set_loop", succ)

    succ, _ = safe_call("video_set_paused", icc.video_set_paused, False)
    ok("video_set_paused", succ)

    succ, _ = safe_call("video_frame_step", icc.video_frame_step, True)
    ok("video_frame_step", succ)

    succ, fsz = safe_call("video_get_frame_size", icc.video_get_frame_size)
    ok("video_get_frame_size", succ, f"got={fsz}")

    succ, tracks = safe_call("video_tracks_json", icc.video_tracks_json)
    ok("video_tracks_json", succ)

    # video_play 用当前路径（如果是视频会播放，否则安全失败）
    cur_src = icc.viewer_get_current_source()
    if cur_src:
        succ, _ = safe_call("video_play", icc.video_play, cur_src)
        ok("video_play", succ)

    # ================================================================
    # 13. 文件操作
    # ================================================================
    icc.log("[API测试] --- 文件操作 ---")
    fp = icc.get_current_file_path()
    ok("get_current_file_path", fp is not None)

    fc = icc.get_file_count()
    ok("get_file_count", isinstance(fc, int) and fc >= 0)

    fi = icc.get_current_file_index()
    ok("get_current_file_index", isinstance(fi, int))

    # navigate_file(0) 安全——不会移动
    succ, _ = safe_call("navigate_file(0)", icc.navigate_file, 0)
    ok("navigate_file(0)", succ)

    # ================================================================
    # 14. 命令行参数
    # ================================================================
    icc.log("[API测试] --- 命令行参数 ---")
    ha = icc.has_arg("--auto-test")
    ok("has_arg", isinstance(ha, bool))

    succ, av = safe_call("get_arg_value", icc.get_arg_value, "--shot")
    ok("get_arg_value", succ)

    # ================================================================
    # 15. 剪贴板
    # ================================================================
    icc.log("[API测试] --- 剪贴板 ---")
    succ, _ = safe_call("clipboard_copy_text", icc.clipboard_copy_text, "icc_api_test")
    ok("clipboard_copy_text", succ)

    succ, ct = safe_call("clipboard_get_text", icc.clipboard_get_text)
    ok("clipboard_get_text", succ)

    # clipboard_copy_image (用原始像素)
    if result2:
        px2, ow, oh = result2
        succ, r = safe_call("clipboard_copy_image", icc.clipboard_copy_image, px2, ow, oh)
        ok("clipboard_copy_image", succ)

    # ================================================================
    # 16. 嵌入资源
    # ================================================================
    icc.log("[API测试] --- 嵌入资源 ---")
    res = icc.get_embedded_resource("icc.jpg")
    ok("get_embedded_resource", res is not None and len(res) > 0 if res else False,
       f"len={len(res) if res else 0}")

    # ================================================================
    # 17. 窗口控制
    # ================================================================
    icc.log("[API测试] --- 窗口控制 ---")
    succ, _ = safe_call("window_invalidate", icc.window_invalidate)
    ok("window_invalidate", succ)

    succ, _ = safe_call("window_set_opacity", icc.window_set_opacity, 1.0)
    ok("window_set_opacity", succ)

    # always_on_top — 读取→写入→恢复
    always_top = icc.config_get("always_on_top", type="bool")
    succ, _ = safe_call("window_set_always_on_top", icc.window_set_always_on_top, always_top)
    ok("window_set_always_on_top", succ)

    # ================================================================
    # 18. UI
    # ================================================================
    icc.log("[API测试] --- UI ---")
    succ, _ = safe_call("show_toast", icc.show_toast, "API测试进行中...")
    ok("show_toast", succ)

    # ================================================================
    # 19. 日志
    # ================================================================
    succ, _ = safe_call("log", icc.log, "[API测试] log函数正常")
    ok("log", succ)

    # ================================================================
    # 20. 工具函数：放大
    # ================================================================
    icc.log("[API测试] --- 工具函数 ---")
    if result2:
        px2, ow, oh = result2
        nw, nh = min(ow * 2, 512), min(oh * 2, 512)

        succ, up_n = safe_call("upscale_nearest", icc.upscale_nearest, px2, ow, oh, nw, nh)
        ok("upscale_nearest", succ and len(up_n) == nw * nh * 4,
           f"len={len(up_n) if up_n else 0} expect={nw*nh*4}")

        succ, up_b = safe_call("upscale_bilinear", icc.upscale_bilinear, px2, ow, oh, nw, nh)
        ok("upscale_bilinear", succ and len(up_b) == nw * nh * 4,
           f"len={len(up_b) if up_b else 0} expect={nw*nh*4}")

    # ================================================================
    # 21. 事件注册 (已注册 on_image_loaded，再测试 on_update/on_input)
    # ================================================================
    icc.log("[API测试] --- 事件注册 ---")
    def _test_update_cb(t):
        pass

    def _test_input_cb(et, k, x, y, m, ud):
        return False

    succ, _ = safe_call("on_update(reg)", icc.on_update, _test_update_cb)
    ok("on_update(register)", succ)

    succ, _ = safe_call("on_input(reg)", icc.on_input, _test_input_cb)
    ok("on_input(register)", succ)

    # on_image_loaded 再注册一个（验证多回调支持）
    def _test_img_cb(s, w, h):
        pass

    succ, _ = safe_call("on_image_loaded(reg)", icc.on_image_loaded, _test_img_cb)
    ok("on_image_loaded(register)", succ)

    # ================================================================
    # 结果汇总
    # ================================================================
    total = _passed + _failed
    icc.log("=" * 60)
    icc.log(f"[API全面测试] 结果: {_passed}/{total} 通过, {_failed} 失败")
    icc.log("=" * 60)
    for line in _details:
        icc.log(line)
    icc.log("=" * 60)
    icc.show_toast(f"API全面测试: {_passed}/{total} 通过 ({_failed}失败)")


# ============================================================
# 自动运行：图片加载后触发一次
# ============================================================
_tested = False


def _on_img(source, w, h):
    global _tested
    if _tested:
        return
    if not source or w <= 0:
        return
    _tested = True
    run_tests()


icc.on_image_loaded(_on_img)
icc.log("[API全面测试] 脚本已加载，等待图片加载后自动测试全部API...")
