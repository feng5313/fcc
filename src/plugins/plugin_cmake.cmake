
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
    src/plugins/video_gpu_dx11.cpp
    src/plugins/mpv_plugin_impl.cpp
    src/plugins/music_cover.cpp
    src/plugins/music_lyrics.cpp
    src/plugins/tag_writer.cpp
    src/plugins/tag_reader.cpp
    src/plugins/midi_parser.cpp
    src/image_meta.cpp
    src/log.cpp
    src/text_encoding.cpp   # #1603: LRC/内嵌歌词编码自动检测（系统ANSI+UTF-8）
    src/str_convert.cpp     # #1631 Q2: 宽窄/路径编码转换（music_cover pathToUtf8）
)
# #1626: airwave.cpp / system_audio_capture.cpp 已剥离到主体(fcc target) —
# 声浪/声场效果不再依赖本插件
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
if(EXISTS "${MPV_DIR}/include/mpv/client.h")
    if(MSVC)
        if(EXISTS "${MPV_DIR}/lib/mpv.lib")
            target_link_directories(fcc_mpv_plugin PRIVATE "${MPV_DIR}/lib")
            target_link_libraries(fcc_mpv_plugin PRIVATE mpv)
        elseif(EXISTS "${MPV_DIR}/lib/libmpv.lib")
            target_link_directories(fcc_mpv_plugin PRIVATE "${MPV_DIR}/lib")
            target_link_libraries(fcc_mpv_plugin PRIVATE libmpv)
        else()
            # No pre-built .lib import library; try to generate one from .def
            set(MPV_DEF_FILE "${MPV_DIR}/lib/libmpv-2.def")
            set(MPV_IMP_LIB "${MPV_DIR}/lib/mpv.lib")
            if(EXISTS "${MPV_DEF_FILE}")
                # Find lib.exe from the VS toolchain
                if(NOT DEFINED CMAKE_LINKER)
                    get_filename_component(_linker_dir "${CMAKE_LINKER}" DIRECTORY)
                else()
                    set(_linker_dir "")
                endif()
                find_program(LIB_EXE NAMES lib HINTS "${_linker_dir}" PATHS
                    "C:/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/MSVC"
                    PATH_SUFFIXES "bin/Hostx64/x64" "bin/Hostx86/x64"
                    NO_DEFAULT_PATH)
                if(LIB_EXE)
                    execute_process(
                        COMMAND "${LIB_EXE}" "/DEF:${MPV_DEF_FILE}" "/OUT:${MPV_IMP_LIB}" "/MACHINE:X64"
                        RESULT_VARIABLE LIB_RESULT
                        OUTPUT_VARIABLE LIB_OUTPUT
                        ERROR_VARIABLE LIB_ERROR
                    )
                endif()
            endif()
            if(EXISTS "${MPV_IMP_LIB}")
                target_link_libraries(fcc_mpv_plugin PRIVATE "${MPV_IMP_LIB}")
            else()
                message(FATAL_ERROR "Cannot link libmpv: no .lib found. Run: lib.exe /DEF:libmpv-2.def /OUT:mpv.lib /MACHINE:X64 in ${MPV_DIR}/lib")
            endif()
        endif()
    else()
        target_link_directories(fcc_mpv_plugin PRIVATE "${MPV_DIR}/lib")
        target_link_libraries(fcc_mpv_plugin PRIVATE "${MPV_DIR}/lib/libmpv.dll.a")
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
if(EXISTS "${MPV_DIR}/dll/libmpv-2.dll")
    add_custom_command(TARGET fcc_mpv_plugin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${PLUGIN_OUT_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${MPV_DIR}/dll/libmpv-2.dll" "${PLUGIN_OUT_DIR}/")
endif()

# ============================================================================
# fcc_python_plugin.dll — Python scripting bridge (CPython embedding)
# Disabled by default to speed up builds. Enable with -DFCC_BUILD_PYTHON_PLUGIN=ON
# ============================================================================
option(FCC_BUILD_PYTHON_PLUGIN "Build Python scripting bridge plugin (requires CPython)" OFF)

if(FCC_BUILD_PYTHON_PLUGIN)

# Find CPython installation
set(PYTHON_SEARCH_DIRS
    "C:/Python3"
    "C:/Python312"
    "C:/Python311"
    "$ENV{LOCALAPPDATA}/Programs/Python/Python312"
    "$ENV{LOCALAPPDATA}/Programs/Python/Python311"
)

set(PYTHON_FOUND FALSE)
foreach(PY_DIR ${PYTHON_SEARCH_DIRS})
    if(EXISTS "${PY_DIR}/Include/Python.h" AND EXISTS "${PY_DIR}/libs/python3.lib")
        set(PYTHON_HOME "${PY_DIR}")
        set(PYTHON_FOUND TRUE)
        message(STATUS "Python found: ${PYTHON_HOME}")
        break()
    endif()
endforeach()

if(NOT PYTHON_FOUND)
    # Try to find via python executable
    execute_process(
        COMMAND python -c "import sysconfig; print(sysconfig.get_paths()['include'])"
        OUTPUT_VARIABLE PY_INCLUDE_DIR
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE PY_RESULT
    )
    if(PY_RESULT EQUAL 0 AND EXISTS "${PY_INCLUDE_DIR}/Python.h")
        execute_process(
            COMMAND python -c "import sysconfig; print(sysconfig.get_config_var('base'))"
            OUTPUT_VARIABLE PY_BASE_DIR
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )
        set(PYTHON_HOME "${PY_BASE_DIR}")
        set(PYTHON_FOUND TRUE)
        message(STATUS "Python found via python executable: ${PYTHON_HOME}")
    endif()
endif()

if(PYTHON_FOUND)
    set(PYTHON_PLUGIN_SOURCES
        src/plugins/python_plugin.cpp
        src/str_convert.cpp     # #1631 Q2: 宽窄/路径编码转换
    )
    add_library(fcc_python_plugin SHARED ${PYTHON_PLUGIN_SOURCES})
    target_include_directories(fcc_python_plugin PRIVATE
        src src/plugins 3rd "${PYTHON_HOME}/Include")
    set_target_properties(fcc_python_plugin PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)

    if(MSVC)
        target_compile_options(fcc_python_plugin PRIVATE /utf-8 /W1 /bigobj /EHa)
        add_compile_definitions(NOMINMAX)
        # Python plugin uses /MD (MultiThreadedDLL) to match CPython runtime
        set_target_properties(fcc_python_plugin PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
    endif()

    # Link against CPython (static link — DLL resolves at LoadLibrary time)
    target_link_directories(fcc_python_plugin PRIVATE "${PYTHON_HOME}/libs")
    if(EXISTS "${PYTHON_HOME}/libs/python312.lib")
        target_link_libraries(fcc_python_plugin PRIVATE python312)
    elseif(EXISTS "${PYTHON_HOME}/libs/python311.lib")
        target_link_libraries(fcc_python_plugin PRIVATE python311)
    else()
        target_link_libraries(fcc_python_plugin PRIVATE python3)
    endif()

    message(STATUS "fcc_python_plugin: CPython linked")

    # Copy plugin DLL to plugins/ directory (NOT next to exe — host scans both)
    add_custom_command(TARGET fcc_python_plugin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:fcc_python_plugin> "$<TARGET_FILE_DIR:fcc>/plugins/")

    # ---- Bundle Python runtime into plugins/python/ ----
    # This makes the plugin self-contained (no external Python installation needed).
    # Directory structure:
    #   plugins/python/
    #     python312.dll, python3.dll     — CPython runtime
    #     python312.zip                  — Standard library (frozen)
    #     Lib/site-packages/             — User extensions (Pillow, numpy, etc.)
    set(PY_PLUGIN_DIR "$<TARGET_FILE_DIR:fcc>/plugins/python")
    add_custom_command(TARGET fcc_python_plugin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${PY_PLUGIN_DIR}")

    # Copy Python DLLs
    foreach(PY_DLL python3.dll python312.dll python311.dll)
        if(EXISTS "${PYTHON_HOME}/${PY_DLL}")
            add_custom_command(TARGET fcc_python_plugin POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${PYTHON_HOME}/${PY_DLL}" "${PY_PLUGIN_DIR}")
        endif()
    endforeach()

    # Copy C extension modules (.pyd) and their dependency DLLs from DLLs/ directory
    # These are needed by pip (networking: _socket, _ssl, _hashlib, select, ctypes, etc.)
    if(EXISTS "${PYTHON_HOME}/DLLs")
        file(GLOB PY_PYD_FILES "${PYTHON_HOME}/DLLs/*.pyd")
        foreach(PYD ${PY_PYD_FILES})
            add_custom_command(TARGET fcc_python_plugin POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${PYD}" "${PY_PLUGIN_DIR}")
        endforeach()
        # Copy native dependency DLLs (libffi, sqlite3, etc.)
        file(GLOB PY_NATIVE_DLLS "${PYTHON_HOME}/DLLs/*.dll")
        foreach(NATIVE_DLL ${PY_NATIVE_DLLS})
            add_custom_command(TARGET fcc_python_plugin POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${NATIVE_DLL}" "${PY_PLUGIN_DIR}")
        endforeach()
    endif()

    # Create python312.zip (frozen standard library) if not already present
    # This contains essential .py modules from Lib/ excluding tests, turtle, etc.
    set(PY_ZIP "${PY_PLUGIN_DIR}/python312.zip")
    set(PY_STDLIB_SOURCE "${PYTHON_HOME}/Lib")
    # Use a Python script to create the zip (filters out unnecessary modules)
    set(PY_ZIP_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_pystdlib_zip.py")
    add_custom_command(TARGET fcc_python_plugin POST_BUILD
        COMMAND python "${PY_ZIP_SCRIPT}" "${PY_STDLIB_SOURCE}" "${PY_PLUGIN_DIR}/python312.zip"
        COMMENT "Bundling Python stdlib → python312.zip")

    # Create Lib/site-packages directory for user extensions
    add_custom_command(TARGET fcc_python_plugin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
        "${PY_PLUGIN_DIR}/Lib/site-packages")

    # Create scripts directory and copy all example scripts
    file(GLOB PY_SCRIPTS "${CMAKE_CURRENT_SOURCE_DIR}/scripts/*.py")
    add_custom_command(TARGET fcc_python_plugin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
        "$<TARGET_FILE_DIR:fcc>/scripts")
    foreach(SCRIPT ${PY_SCRIPTS})
        add_custom_command(TARGET fcc_python_plugin POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${SCRIPT}" "$<TARGET_FILE_DIR:fcc>/scripts/")
    endforeach()
else()
    message(WARNING "CPython not found — fcc_python_plugin will not be built")
endif()

else()
    message(STATUS "FCC_BUILD_PYTHON_PLUGIN is OFF — skipping Python plugin build")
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
        src/str_convert.cpp     # #1631 Q2: 宽窄/路径编码转换
    )
    add_library(fcc_lua_plugin SHARED ${LUA_PLUGIN_SOURCES})
    target_include_directories(fcc_lua_plugin PRIVATE
        src src/plugins 3rd "${LUAJIT_SRC_DIR}")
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
    file(GLOB LUA_SCRIPTS "${CMAKE_CURRENT_SOURCE_DIR}/lua/*.lua")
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
# fcc_webm_plugin.dll — WebM(AV1)+AVIF 编解码/播放器插件 (事务#1624)
# 自主体剥离: webm_codec + audio_codec + selftest + avif_codec + avif_selftest
# (avif_hw_mf 硬件管线复用编译) 链接: libwebm + opus + avif + aom(#1764直链)
# 主体经 webm_facade/avif_codec 门面懒加载(fcc_webm_get_api), 缺插件安全降级。
# ============================================================================
set(WEBM_PLUGIN_SOURCES
    src/plugins/webm/webm_plugin.cpp
    src/plugins/webm/webm_codec.cpp
    src/plugins/webm/audio_codec.cpp
    src/plugins/webm/webm_selftest.cpp
    src/str_convert.cpp          # #1631 Q2: 宽窄/路径编码转换(webm_selftest)
    src/avif_codec_impl.cpp  # #1624: AVIF软编软解(libaom)本体(仅插件编译;
                             # 主体 avif_codec.cpp=门面, 同接口转发本插件)
    src/avif_hw_mf.cpp       # MF AV1 硬编硬解管线 — 与主体复用同一源
    src/avif_selftest.cpp    # #1624: --avif-selftest 本体(avifSelftestCore)
    src/log.cpp
)
add_library(fcc_webm_plugin SHARED ${WEBM_PLUGIN_SOURCES})
target_include_directories(fcc_webm_plugin PRIVATE
    src src/plugins src/plugins/webm 3rd 3rd/libwebm
    3rd/libavif/include)   # #1624: avif/avif.h(avif_codec.cpp 用)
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
# #1764: 直链 avif(avif_internal.lib, 真实增量) + aom(IMPORTED 预构建库)。
# 不再链 avif_static — 其 lib.exe 合并是 PostBuildEvent, MSBuild 命令行构建
# 每次必跑并重写 avif.lib(mtime 提升) → 本插件每次都被判定过期而真实重链接。
# avif+aom 两库内容不变时 mtime 稳定 → 插件链接增量判定生效, 零重链。
target_link_libraries(fcc_webm_plugin PRIVATE avif aom)
if(TARGET libaom_prebuilt)
    # aom.lib 由 deploy 步骤(copy_if_different)同步, 链接前必须完成
    add_dependencies(fcc_webm_plugin libaom_prebuilt)
endif()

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
