
# ============================================================================
# Plugin DLLs: fcc_mpv_plugin.dll
# ============================================================================

# ---- Shared plugin variables ----
set(MPV_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rd/mpv")

# ============================================================================
# fcc_mpv_plugin.dll — Video playback via libmpv
# ============================================================================
set(MPV_PLUGIN_SOURCES
    src/plugins/video_player.cpp
    src/wake_registry.cpp   # 序14: DLL内唤醒事件实现(video_player core/MIDI/swLatch等待)
    src/plugins/video_gpu_dx11.cpp
    src/plugins/mpv_plugin_impl.cpp
    src/plugins/music_cover.cpp
    src/plugins/music_lyrics.cpp
    src/plugins/tag_writer.cpp
    src/plugins/tag_reader.cpp
    src/plugins/midi_parser.cpp
    src/image_meta.cpp
    src/log.cpp
    src/text_encoding.cpp   # LRC/内嵌歌词编码自动检测（系统ANSI+UTF-8）
    src/str_convert.cpp     # 宽窄/路径编码转换（music_cover pathToUtf8）
)
add_library(fcc_mpv_plugin SHARED ${MPV_PLUGIN_SOURCES})
target_include_directories(fcc_mpv_plugin PRIVATE src 3rd 3rd/mpv/include)
# 图片解码完全由主体 API 提供 (host decode_image_file / decode_image_memory):
# 插件不再编译 fcp_format.cpp，也不再链接 libwebp（无任何使用点）。
set_target_properties(fcc_mpv_plugin PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)

if(MSVC)
    target_compile_options(fcc_mpv_plugin PRIVATE /utf-8 /W1 /bigobj)
    add_compile_definitions(NOMINMAX)
    # 与主程序一致: /MT。勿改 CMAKE_MSVC_RUNTIME_LIBRARY 全局（会污染后续 target）
    set_target_properties(fcc_mpv_plugin PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# Link libmpv
# SDK结构与上游dev包zip一致: 根目录 libmpv.dll.a(MinGW短导入库)+libmpv-2.dll;
# x64无符号修饰, MSVC link.exe可直接链接.dll.a, 无需lib.exe从.def生成mpv.lib
if(EXISTS "${MPV_DIR}/include/mpv/client.h")
    if(EXISTS "${MPV_DIR}/libmpv.dll.a")
        target_link_libraries(fcc_mpv_plugin PRIVATE "${MPV_DIR}/libmpv.dll.a")
    elseif(MSVC AND EXISTS "${MPV_DIR}/lib/mpv.lib")
        # 旧布局兼容(已废弃)
        target_link_directories(fcc_mpv_plugin PRIVATE "${MPV_DIR}/lib")
        target_link_libraries(fcc_mpv_plugin PRIVATE mpv)
    else()
        message(FATAL_ERROR "Cannot link libmpv: ${MPV_DIR}/libmpv.dll.a not found (run scripts/fetch_libmpv.bat? that fetches only the dll; libmpv.dll.a comes with the 3rd/mpv submodule)")
    endif()
    message(STATUS "fcc_mpv_plugin: libmpv linked")
endif()

if(WIN32)
    target_link_libraries(fcc_mpv_plugin PRIVATE dwmapi gdi32 user32 ws2_32 windowscodecs ole32 winmm opengl32 d3d11 dxgi dxguid)
endif()

# Set plugin DLL output directory to plugins/ subfolder (NOT Release root)
set(PLUGIN_OUT_DIR "$<TARGET_FILE_DIR:fcc>/plugins")

set_target_properties(fcc_mpv_plugin PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${PLUGIN_OUT_DIR}
    LIBRARY_OUTPUT_DIRECTORY ${PLUGIN_OUT_DIR})

# Copy libmpv-2.dll to plugins/ directory (runtime dependency for mpv plugin)
if(EXISTS "${MPV_DIR}/libmpv-2.dll")
    add_custom_command(TARGET fcc_mpv_plugin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${PLUGIN_OUT_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${MPV_DIR}/libmpv-2.dll" "${PLUGIN_OUT_DIR}/")
endif()

# ============================================================================
# fcc_lua_plugin.dll — LuaJIT scripting bridge
# ============================================================================
set(LUAJIT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rd/luajit")
set(LUAJIT_SRC_DIR "${LUAJIT_DIR}/src")

# Check that LuaJIT has been compiled (lua51.lib must exist)
set(LUAJIT_LIB "${LUAJIT_SRC_DIR}/lua51.lib")
if(EXISTS "${LUAJIT_LIB}")

    set(LUA_PLUGIN_SOURCES
        src/plugins/lua_plugin.cpp
        src/str_convert.cpp     # 宽窄/路径编码转换
        src/compat.cpp          # -- fcc-api: 版本声明解析（纯迁移框架）
    )
    add_library(fcc_lua_plugin SHARED ${LUA_PLUGIN_SOURCES})
    target_include_directories(fcc_lua_plugin PRIVATE
        src src/plugins 3rd "${LUAJIT_SRC_DIR}" 3rd/json/single_include)
    set_target_properties(fcc_lua_plugin PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)

    if(MSVC)
        target_compile_options(fcc_lua_plugin PRIVATE /utf-8 /W1 /bigobj /EHa)
        add_compile_definitions(NOMINMAX)
        # LuaJIT static (msvcbuild.bat static) 使用 /MT(LIBCMT)；须与之匹配，否则 LNK4098
        set_target_properties(fcc_lua_plugin PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded")
    endif()

    # Link LuaJIT static library
    target_link_libraries(fcc_lua_plugin PRIVATE "${LUAJIT_LIB}")

    # Link WinINet for HTTP functions
    if(WIN32)
        target_link_libraries(fcc_lua_plugin PRIVATE wininet)
    endif()

    message(STATUS "fcc_lua_plugin: LuaJIT linked")

    # Set plugin DLL output directory to plugins/ subfolder
    set_target_properties(fcc_lua_plugin PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${PLUGIN_OUT_DIR}
        LIBRARY_OUTPUT_DIRECTORY ${PLUGIN_OUT_DIR})

    # Copy Lua scripts to lua/ directory
    # #2194: CONFIGURE_DEPENDS(同CMakeLists#1771) — 此GLOB结果生成POST_BUILD复制
    # 规则, 无此项时新增/删除lua脚本要等全新configure才生效(复制清单冻结).
    file(GLOB LUA_SCRIPTS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/lua/*.lua")
    if(LUA_SCRIPTS)
        add_custom_command(TARGET fcc_lua_plugin POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:fcc>/lua")
        foreach(SCRIPT ${LUA_SCRIPTS})
            add_custom_command(TARGET fcc_lua_plugin POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${SCRIPT}" "$<TARGET_FILE_DIR:fcc>/lua/")
        endforeach()
    endif()

else()
    message(WARNING "LuaJIT lua51.lib not found at ${LUAJIT_LIB} — fcc_lua_plugin will not be built. Run msvcbuild.bat static in 3rd/luajit/src first.")
endif()

# ============================================================================
# fcc_webm_plugin.dll — WebM(AV1)+AVIF 编解码/播放器插件
# webm_codec + audio_codec + avif_codec
# (avif_hw_mf 硬件管线复用编译) 链接: libwebm + opus + avif + aom(直链)
# 主体经 webm_facade/avif_codec 门面懒加载(fcc_webm_get_api), 缺插件安全降级。
# ============================================================================
set(WEBM_PLUGIN_SOURCES
    src/plugins/webm/webm_plugin.cpp
    src/plugins/webm/webm_codec.cpp
    src/plugins/webm/audio_codec.cpp
    src/avif_codec_impl.cpp  # AVIF软编软解(libaom)本体(仅插件编译;
                             # 主体 avif_codec.cpp=门面, 同接口转发本插件)
    src/avif_hw_mf.cpp       # MF AV1 硬编硬解管线 — 与主体复用同一源
    src/log.cpp
)
add_library(fcc_webm_plugin SHARED ${WEBM_PLUGIN_SOURCES})
target_include_directories(fcc_webm_plugin PRIVATE
    src src/plugins src/plugins/webm 3rd 3rd/libwebm
    3rd/libavif/include)   # avif/avif.h(avif_codec.cpp 用)
# aom 公共头(aom_config.h): 从 aom target 传播(预构建/内嵌两模式)
get_target_property(_wv_aom_inc aom INTERFACE_INCLUDE_DIRECTORIES)
target_include_directories(fcc_webm_plugin PRIVATE ${_wv_aom_inc})

if(MSVC)
    target_compile_options(fcc_webm_plugin PRIVATE /utf-8 /W1 /bigobj /EHa)
    add_compile_definitions(NOMINMAX)
    # 与主体一致 /MT — avif/aom 预构建库也是 /MT
    set_target_properties(fcc_webm_plugin PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# libwebm 容器 + libopus 音轨 + libavif(AVIF本体) + libaom(AV1编解码)
target_link_libraries(fcc_webm_plugin PRIVATE libwebm)
if(TARGET opus)
    target_link_libraries(fcc_webm_plugin PRIVATE opus)
    target_compile_definitions(fcc_webm_plugin PRIVATE FCC_HAS_OPUS)
else()
    message(WARNING "3rd/opus 缺失 — fcc_webm_plugin 音轨编码降级(运行 build.bat 自动克隆)")
endif()
# 直链 avif(avif_internal.lib, 真实增量) + aom(IMPORTED 预构建库)。
# 不链 avif_static — 其 lib.exe 合并是 PostBuildEvent, MSBuild 命令行构建
# 每次必跑并重写 avif.lib(mtime 提升) → 本插件每次都被判定过期而真实重链接。
# avif+aom 两库内容不变时 mtime 稳定 → 插件链接增量判定生效, 零重链。
target_link_libraries(fcc_webm_plugin PRIVATE avif aom)

# MF 硬编(MFTEnumEx/MFT): avif_hw_mf.cpp #pragma comment 自带, Win系统库兜底
if(WIN32)
    target_link_libraries(fcc_webm_plugin PRIVATE mfplat mfuuid mfreadwrite
                          ole32 d3d11 dxgi runtimeobject)
endif()

# 导出符号: 显式导出(fcc_webm_api.h FCC_WEBM_EXPORT + 链接器/export指令),
# 关闭全导出避免CRT符号泄漏
target_compile_definitions(fcc_webm_plugin PRIVATE FCC_WEBM_PLUGIN_BUILD)
set_target_properties(fcc_webm_plugin PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS OFF)

# 输出到 plugins/ 子目录
set_target_properties(fcc_webm_plugin PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${PLUGIN_OUT_DIR}
    LIBRARY_OUTPUT_DIRECTORY ${PLUGIN_OUT_DIR})

# ============================================================================
# fcc_videoenc_plugin.dll — 硬件视频编码/录屏插件 (#2304)
# H.264/HEVC/AV1 硬件 MF MFT(H.264 无硬编回退系统软编; HEVC/AV1 仅硬件)
# + WASAPI 进程音频 + MP4(IMFSinkWriter+AAC) / WebM(libwebm mkvmuxer+Opus, #2978)。
# 主体经 capture_recorder 门面懒加载(fcc_videoenc_get_api), 缺插件安全降级。
# ============================================================================
set(VIDEOENC_PLUGIN_SOURCES
    src/plugins/videoenc/videoenc_plugin.cpp
    src/plugins/videoenc/mf_video_encoder.cpp
    src/plugins/videoenc/mp4_sink.cpp
    src/plugins/videoenc/webm_sink.cpp
    src/plugins/videoenc/wasapi_capture.cpp
    src/plugins/videoenc/recorder_session.cpp
    src/plugins/videoenc/offline_encode.cpp  # #3001: 离线帧序列编码(动画导出MP4)
    src/log.cpp
)
add_library(fcc_videoenc_plugin SHARED ${VIDEOENC_PLUGIN_SOURCES})
target_include_directories(fcc_videoenc_plugin PRIVATE
    src src/plugins src/plugins/videoenc 3rd/libwebm 3rd/opus/include)
if(MSVC)
    target_compile_options(fcc_videoenc_plugin PRIVATE /utf-8 /W1 /bigobj /EHa)
    # 与主体一致 /MT
    set_target_properties(fcc_videoenc_plugin PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
# WebM 容器(#2978): libwebm muxer; 音轨编码 libopus(缺失时降级:
# WebmSink init 显式失败, 不静默丢音轨)。主体不链二者(#1624), 仅本插件链。
target_link_libraries(fcc_videoenc_plugin PRIVATE libwebm)
if(TARGET opus)
    target_link_libraries(fcc_videoenc_plugin PRIVATE opus)
    target_compile_definitions(fcc_videoenc_plugin PRIVATE FCC_HAS_OPUS)
endif()
# MF 硬编/封装 + WASAPI(MF 库由源内 #pragma comment 兜底, 此处显式声明)
# mmdevapi = ActivateAudioInterfaceAsync(进程 loopback 激活)
if(WIN32)
    # d3d11/dxgi = #2978 AV1 硬件编码器 DXGI manager(adapter 探测)
    target_link_libraries(fcc_videoenc_plugin PRIVATE mfplat mfuuid
          mfreadwrite ole32 mmdevapi runtimeobject d3d11 dxgi)
endif()
target_compile_definitions(fcc_videoenc_plugin PRIVATE FCC_VIDEOENC_PLUGIN_BUILD)
set_target_properties(fcc_videoenc_plugin PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS OFF)
set_target_properties(fcc_videoenc_plugin PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${PLUGIN_OUT_DIR}
    LIBRARY_OUTPUT_DIRECTORY ${PLUGIN_OUT_DIR})

# ============================================================================
# fcc_dlss_plugin.dll — NVIDIA DLSS/DLAA AI抗锯齿 (#2100)
# dlss.dll 由用户自备(NVIDIA 许可禁止再分发), 运行时探测加载;
# 无 dlss.dll 时插件常驻不激活(内置 FXAA 不受影响)。
# #2133: 默认不编译不打包(安装器亦不含) — 显式开启:
#   cmake .. -DFCC_BUILD_DLSS_PLUGIN=ON (build.bat 传 FCC_DLSS=1 自动追加)
# ============================================================================
option(FCC_BUILD_DLSS_PLUGIN "Build fcc_dlss_plugin.dll (NVIDIA DLSS/DLAA, not packaged into installer)" OFF)
if(FCC_BUILD_DLSS_PLUGIN)
    add_library(fcc_dlss_plugin SHARED src/plugins/dlss/dlss_plugin.cpp)
    target_include_directories(fcc_dlss_plugin PRIVATE src src/plugins)
    if(MSVC)
        target_compile_options(fcc_dlss_plugin PRIVATE /utf-8 /W1)
        set_target_properties(fcc_dlss_plugin PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded")
    endif()
    if(WIN32)
        target_link_libraries(fcc_dlss_plugin PRIVATE d3d11 dxgi user32)
    endif()
    set_target_properties(fcc_dlss_plugin PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${PLUGIN_OUT_DIR}
        LIBRARY_OUTPUT_DIRECTORY ${PLUGIN_OUT_DIR})
    message(STATUS "fcc_dlss_plugin: ENABLED (installer still excludes it)")
else()
    message(STATUS "fcc_dlss_plugin: disabled by default (FCC_BUILD_DLSS_PLUGIN=OFF)")
endif()

# ============================================================================
# quickjs 静态库 — QuickJS-ng (submodule 3rd/quickjs) 核心 C 源直编
# 不 add_subdirectory 上游工程(自带 qjs 可执行目标等无关内容), 仅编
# 4 个核心源(与上游 CMakeLists qjs_sources 同清单), C11 /MT /W1。
# ============================================================================
set(QUICKJS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rd/quickjs")
if(EXISTS "${QUICKJS_DIR}/quickjs.c")
    add_library(quickjs STATIC
        "${QUICKJS_DIR}/quickjs.c"
        "${QUICKJS_DIR}/libregexp.c"
        "${QUICKJS_DIR}/libunicode.c"
        "${QUICKJS_DIR}/dtoa.c")
    target_include_directories(quickjs PUBLIC "${QUICKJS_DIR}")
    target_compile_definitions(quickjs PRIVATE
        WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0601 NOMINMAX)
    if(MSVC)
        target_compile_options(quickjs PRIVATE /utf-8)
        set_target_properties(quickjs PROPERTIES
            C_STANDARD 11
            C_STANDARD_REQUIRED ON
            MSVC_RUNTIME_LIBRARY "MultiThreaded")
    endif()
    fcc_pin_warning_level(/W1 quickjs)   # 第三方: 钉/W1

    # ========================================================================
    # fcc_js_plugin.dll — QuickJS JavaScript 桥插件 (#3363)
    # 内置默认构建; 宿主扫描线程异步加载 + 主体 js_facade 懒加载
    # (fcc_js_get_api), SVG 内嵌 <script> 支持与通用 JS 脚本执行。
    # ========================================================================
    add_library(fcc_js_plugin SHARED
        src/plugins/js/js_plugin.cpp)   # 日志走宿主 FccHostApi.log(lua插件同口径, 无需log.cpp)
    target_include_directories(fcc_js_plugin PRIVATE
        src src/plugins src/plugins/js
        3rd/json/single_include)   # <nlohmann/json.hpp> RPC args解析
    target_compile_definitions(fcc_js_plugin PRIVATE FCC_JS_PLUGIN_BUILD)
    target_link_libraries(fcc_js_plugin PRIVATE quickjs)
    if(MSVC)
        target_compile_options(fcc_js_plugin PRIVATE /utf-8 /W1 /bigobj)
        set_target_properties(fcc_js_plugin PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded")
    endif()
    # 显式导出(fcc_plugin_get_api/fcc_js_get_api), 关闭全导出避免CRT符号泄漏
    set_target_properties(fcc_js_plugin PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS OFF)
    set_target_properties(fcc_js_plugin PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${PLUGIN_OUT_DIR}
        LIBRARY_OUTPUT_DIRECTORY ${PLUGIN_OUT_DIR})
    message(STATUS "fcc_js_plugin: QuickJS-ng linked")
else()
    message(WARNING "3rd/quickjs 缺失 — fcc_js_plugin 将不构建 (git submodule update --init)")
endif()
