cmake_minimum_required(VERSION 3.15)

# 在 project() 之前启用 CMP0091，使 MSVC 运行时库由抽象变量控制
cmake_policy(SET CMP0091 NEW)
# CMP0141: 用 MSVC_DEBUG_INFORMATION_FORMAT 控制 /Zi；须在 project()/目标创建前设置
if(POLICY CMP0141)
    cmake_policy(SET CMP0141 NEW)
endif()
# Release/MinSizeRel 不生成 PDB；仅 Debug/RelWithDebInfo 生成
set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<$<CONFIG:Debug,RelWithDebInfo>:ProgramDatabase>")

project(fcc LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 构建信息：FCC_BUILD_TYPE / FCC_BUILD_DATE / FCC_BUILD_TIME 现已由
# fcc_version_gen.cpp 提供（见文件末尾 configure_file + target_sources），
# 不再使用全局 add_compile_definitions 以避免全量重编译。

# ============================================================================
# 版本号自动递增：从 VERSION 文件读取版本，递增编译号，写回
# 格式: major.minor.build (如 1.3.31)
# 规则: 每次编译 build+1，build 达到 99 时归 1 并 minor+1
# ============================================================================
set(FCC_VERSION_FILE "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
if(EXISTS "${FCC_VERSION_FILE}")
    file(READ "${FCC_VERSION_FILE}" _ver_raw)
    string(STRIP "${_ver_raw}" _ver_raw)
    string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$" _ver_match "${_ver_raw}")
    if(_ver_match)
        set(_ver_major ${CMAKE_MATCH_1})
        set(_ver_minor ${CMAKE_MATCH_2})
        set(_ver_build ${CMAKE_MATCH_3})
        math(EXPR _ver_new_build "${_ver_build} + 1")
        if(_ver_new_build GREATER 99)
            set(_ver_new_build 1)
            math(EXPR _ver_minor "${_ver_minor} + 1")
        endif()
        set(FCC_VERSION "${_ver_major}.${_ver_minor}.${_ver_new_build}")
        file(WRITE "${FCC_VERSION_FILE}" "${FCC_VERSION}\n")
        message(STATUS "版本号: ${_ver_major}.${_ver_minor}.${_ver_build} -> ${FCC_VERSION}")
    else()
        set(FCC_VERSION "1.3.31")
        message(WARNING "无法从 VERSION 文件解析版本号，使用默认 ${FCC_VERSION}")
    endif()
else()
    set(FCC_VERSION "1.3.31")
    message(WARNING "VERSION 文件不存在，使用默认版本号 ${FCC_VERSION}")
endif()
# 生成版本信息源文件（仅此文件受版本变化影响，避免全量重编译）
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/fcc_version_gen.cpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/fcc_version_gen.cpp"
    @ONLY
)

# Default / requested build type
# 注意: Visual Studio 多配置生成器下真正参与编译的是 --config；
# 但仍写入 CACHE，避免残留的 RelWithDebInfo 误导日志/单配置生成器。
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
# 允许命令行 -DCMAKE_BUILD_TYPE=xxx 覆盖缓存中的旧值
set(CMAKE_BUILD_TYPE "${CMAKE_BUILD_TYPE}" CACHE STRING "Build type" FORCE)
message(STATUS "Build type: ${CMAKE_BUILD_TYPE}")

# ---- 编译器检测 ----
if(MSVC)
    message(STATUS "编译器: MSVC ${MSVC_VERSION}")
    # MSVC 特有设置
    add_compile_options(/utf-8 /W1 /bigobj /Zc:__cplusplus /MP /EHa)
    # 防止 Windows.h 定义 min/max 宏干扰 std::min/std::max
    add_compile_definitions(NOMINMAX)
    # RelWithDebInfo: 优化 + PDB；Release: 明确禁止 PDB
    set(CMAKE_CXX_FLAGS_RELEASE "/O2 /Ob2 /DNDEBUG" CACHE STRING "Release CXX flags" FORCE)
    set(CMAKE_C_FLAGS_RELEASE "/O2 /Ob2 /DNDEBUG" CACHE STRING "Release C flags" FORCE)
    string(REGEX REPLACE "/Z[iI7]" "" _cxx_rwdi "${CMAKE_CXX_FLAGS_RELWITHDEBINFO}")
    set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "${_cxx_rwdi} /O2 /Zi" CACHE STRING "RelWithDebInfo CXX flags" FORCE)
    set(CMAKE_EXE_LINKER_FLAGS_RELEASE "/INCREMENTAL:NO /DEBUG:NONE" CACHE STRING "Release exe link flags" FORCE)
    set(CMAKE_SHARED_LINKER_FLAGS_RELEASE "/INCREMENTAL:NO /DEBUG:NONE" CACHE STRING "Release shared link flags" FORCE)
    set(CMAKE_MODULE_LINKER_FLAGS_RELEASE "/INCREMENTAL:NO /DEBUG:NONE" CACHE STRING "Release module link flags" FORCE)
    set(CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO "${CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO} /DEBUG" CACHE STRING "" FORCE)
    set(CMAKE_SHARED_LINKER_FLAGS_RELWITHDEBINFO "${CMAKE_SHARED_LINKER_FLAGS_RELWITHDEBINFO} /DEBUG" CACHE STRING "" FORCE)
    add_link_options("$<$<CONFIG:Release>:/DEBUG:NONE>")
    # 静态链接 CRT (/MT) — 不依赖 vcruntime/msvcp DLL
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
    # stb_image 的 DEFLATE/PNG 解码器在栈上有固定大小缓冲区，
    # MSVC /GS 安全cookie在某些解码路径中误报栈损坏。
    # 对包含 stb_image 实现的源文件禁用 /GS。
    set_source_files_properties(src/image_decoder.cpp PROPERTIES COMPILE_FLAGS "/GS-")
else()
    message(STATUS "编译器: MinGW/GCC")
    # Add debug symbols for backward crash reporting
    set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "${CMAKE_CXX_FLAGS_RELWITHDEBINFO} -g -O2")
    set(CMAKE_C_FLAGS_RELWITHDEBINFO "${CMAKE_C_FLAGS_RELWITHDEBINFO} -g -O2")
endif()

# GLFW
set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(3rd/glfw)

# ---- nlohmann/json (header-only, via submodule) ----
set(JSON_BuildTests OFF CACHE INTERNAL "")
set(JSON_Install OFF CACHE INTERNAL "")
set(JSON_MultipleHeaders OFF CACHE INTERNAL "")
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
add_subdirectory(3rd/json)
# 强制 json 库使用与主项目一致的 MSVC 运行时
if(MSVC)
    set_target_properties(nlohmann_json PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# ---- 渲染后端选择 ----
option(FCC_USE_DX11 "使用 DX11 + DirectComposition 后端（仅 Windows）" OFF)

# ImGui
set(IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/3rd/imgui)
if(FCC_USE_DX11 AND WIN32)
    set(IMGUI_BACKEND_SOURCES
        ${IMGUI_DIR}/imgui.cpp
        ${IMGUI_DIR}/imgui_draw.cpp
        ${IMGUI_DIR}/imgui_tables.cpp
        ${IMGUI_DIR}/imgui_widgets.cpp
        ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp
        ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
        # 粒子系统使用OpenGL渲染，需要 imgui_impl_opengl3 提供GL函数
        ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp
    )
    set(IMGUI_BACKEND_INCLUDES
        ${IMGUI_DIR}
        ${IMGUI_DIR}/backends
    )
    message(STATUS "ImGui 后端: DX11 + Win32")
else()
    set(IMGUI_BACKEND_SOURCES
        ${IMGUI_DIR}/imgui.cpp
        ${IMGUI_DIR}/imgui_draw.cpp
        ${IMGUI_DIR}/imgui_tables.cpp
        ${IMGUI_DIR}/imgui_widgets.cpp
        ${IMGUI_DIR}/backends/imgui_impl_glfw.cpp
        ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp
    )
    set(IMGUI_BACKEND_INCLUDES
        ${IMGUI_DIR}
        ${IMGUI_DIR}/backends
        ${CMAKE_CURRENT_SOURCE_DIR}/3rd/glfw/include
    )
    message(STATUS "ImGui 后端: GLFW + OpenGL3")
endif()
add_library(imgui STATIC ${IMGUI_BACKEND_SOURCES})
target_include_directories(imgui PUBLIC ${IMGUI_BACKEND_INCLUDES})
if(MSVC)
    target_compile_options(imgui PRIVATE /utf-8 /W1)
endif()

# ---- FreeType (for pixel-perfect font rendering) ----
include(FetchContent)
FetchContent_Declare(
    freetype
    GIT_REPOSITORY https://github.com/freetype/freetype.git
    GIT_TAG        VER-2-13-2
    GIT_SHALLOW    TRUE
)
set(FT_DISABLE_HARFBUZZ ON CACHE BOOL "" FORCE)
set(FT_DISABLE_BZIP2 ON CACHE BOOL "" FORCE)
set(FT_DISABLE_BROTLI ON CACHE BOOL "" FORCE)
set(FT_DISABLE_PNG ON CACHE BOOL "" FORCE)
set(FT_DISABLE_ZLIB ON CACHE BOOL "" FORCE)
# FreeType VER-2-13-2 仍声明 cmake_minimum < 3.10；抬高策略下限消除 Deprecation Warning
set(CMAKE_POLICY_VERSION_MINIMUM 3.10)
FetchContent_MakeAvailable(freetype)

# Add imgui_freetype to imgui lib
target_sources(imgui PRIVATE ${IMGUI_DIR}/misc/freetype/imgui_freetype.cpp)
target_include_directories(imgui PUBLIC ${IMGUI_DIR}/misc/freetype)
target_compile_definitions(imgui PUBLIC IMGUI_ENABLE_FREETYPE)
target_link_libraries(imgui PUBLIC freetype)

# ---- Auto-generate build/fcc_jpg.h from res/fcc.jpg (不进 git) ----
# 嵌入式 fcc.jpg: 每次 res/fcc.jpg 更新时自动重新生成 C 数组头文件
set(FCC_JPG_SRC "${CMAKE_CURRENT_SOURCE_DIR}/res/fcc.jpg")
set(FCC_JPG_HDR "${CMAKE_CURRENT_BINARY_DIR}/fcc_jpg.h")
if(EXISTS "${FCC_JPG_SRC}")
    add_custom_command(
        OUTPUT "${FCC_JPG_HDR}"
        COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_fcc_jpg.py" --output "${FCC_JPG_HDR}"
        DEPENDS "${FCC_JPG_SRC}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Regenerating fcc_jpg.h in build dir from res/fcc.jpg"
        VERBATIM
    )
    # configure阶段首次运行，确保 fcc_jpg.h 存在
    execute_process(
        COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_fcc_jpg.py" --output "${FCC_JPG_HDR}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        RESULT_VARIABLE FCC_JPG_GEN_RESULT
    )
    if(NOT FCC_JPG_GEN_RESULT EQUAL 0)
        message(WARNING "Failed to generate build/fcc_jpg.h")
    endif()
    # build阶段：res/fcc.jpg 变化时自动重新生成
    add_custom_target(fcc_jpg_header ALL
        DEPENDS "${FCC_JPG_HDR}"
        SOURCES "${FCC_JPG_SRC}"
    )
endif()

# ---- Auto-generate build/firework_mp3.h from res/sounds/firework/*.mp3 ----
set(FW_MP3_DIR "${CMAKE_CURRENT_SOURCE_DIR}/res/sounds/firework")
set(FW_MP3_HDR "${CMAKE_CURRENT_BINARY_DIR}/firework_mp3.h")
set(FW_MP3_SRCS
    "${FW_MP3_DIR}/up1.mp3" "${FW_MP3_DIR}/up2.mp3" "${FW_MP3_DIR}/up3.mp3"
    "${FW_MP3_DIR}/light_boom1.mp3" "${FW_MP3_DIR}/light_boom2.mp3" "${FW_MP3_DIR}/light_boom3.mp3"
    "${FW_MP3_DIR}/heavy_boom1.mp3" "${FW_MP3_DIR}/heavy_boom2.mp3"
    "${FW_MP3_DIR}/crackle1.mp3" "${FW_MP3_DIR}/crackle2.mp3"
)
if(EXISTS "${FW_MP3_DIR}/up1.mp3")
    add_custom_command(
        OUTPUT "${FW_MP3_HDR}"
        COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_firework_mp3.py" --output "${FW_MP3_HDR}"
        DEPENDS ${FW_MP3_SRCS} "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_firework_mp3.py"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Regenerating firework_mp3.h from res/sounds/firework/*.mp3"
        VERBATIM
    )
    execute_process(
        COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_firework_mp3.py" --output "${FW_MP3_HDR}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        RESULT_VARIABLE FW_MP3_GEN_RESULT
    )
    if(NOT FW_MP3_GEN_RESULT EQUAL 0)
        message(WARNING "Failed to generate build/firework_mp3.h")
    endif()
    add_custom_target(firework_mp3_header ALL
        DEPENDS "${FW_MP3_HDR}"
        SOURCES ${FW_MP3_SRCS}
    )
else()
    # mp3 源文件不存在（如新 worktree 或 CI 环境）: 生成空占位头文件
    # 使编译能通过，程序运行时只是没有烟花音效
    file(WRITE "${FW_MP3_HDR}"
"// Auto-generated placeholder: firework mp3 sources not available\n"
"// Place .mp3 files in res/sounds/firework/ and reconfigure to enable sounds\n"
"#pragma once\n"
"#include <cstddef>\n"
"\n"
"struct FireworkEmbeddedMp3 {\n"
"    const char* name;\n"
"    const char* bank;\n"
"    int index;\n"
"    const unsigned char* mp3;\n"
"    size_t mp3Size;\n"
"};\n"
"\n"
"static const FireworkEmbeddedMp3* g_firework_mp3_table = nullptr;\n"
"static constexpr size_t g_firework_mp3_count = 0;\n"
    )
    message(STATUS "firework_mp3.h: placeholder generated (no mp3 sources found)")
endif()

# fcc executable
# Resource file (icon + version info)
if(WIN32)
    # Convert res/images.png → fcc.ico (NEVER modifies images.png)
    set(ICO_PNG "${CMAKE_CURRENT_SOURCE_DIR}/res/images.png")
    set(ICO_DST "${CMAKE_CURRENT_BINARY_DIR}/fcc.ico")
    if(EXISTS "${ICO_PNG}")
        execute_process(
            COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_icon.py"
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            RESULT_VARIABLE ICO_RESULT
        )
        if(NOT ICO_RESULT EQUAL 0)
            message(WARNING "Failed to convert images.png to fcc.ico")
        endif()
    else()
        message(STATUS "res/images.png not found, using existing fcc.ico if available")
    endif()
    # 始终将 fcc.ico 复制到 build 目录，并设置 RC 模板变量
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/res/fcc.ico")
        configure_file("${CMAKE_CURRENT_SOURCE_DIR}/res/fcc.ico" "${ICO_DST}" COPYONLY)
        set(FCC_ICO_FULL_PATH "${ICO_DST}")
    endif()
    if(MSVC)
        # MSVC: use .rc file with RC compiler
        set(RC_FILE "${CMAKE_CURRENT_SOURCE_DIR}/res/resource_msvc.rc")
        if(NOT EXISTS "${RC_FILE}")
            # Generate a simple rc file for MSVC
            set(RC_FILE "${CMAKE_CURRENT_BINARY_DIR}/resource.rc")
            configure_file("${CMAKE_CURRENT_SOURCE_DIR}/res/resource.rc.in" "${RC_FILE}" @ONLY)
        endif()
    else()
        set(RC_TEMPLATE "${CMAKE_CURRENT_SOURCE_DIR}/res/resource.rc.in")
        set(RC_OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/resource.rc")
        configure_file("${RC_TEMPLATE}" "${RC_OUTPUT}" @ONLY)
    endif()
endif()

# ---- fcc 源文件 ----
if(FCC_USE_DX11 AND WIN32)
    set(FCC_RENDER_BACKEND_SRC src/render_backend_dx11.cpp src/dx11_context.cpp)
    set(FCC_COMPILE_DEFS FCC_USE_DX11)
    message(STATUS "fcc 渲染后端: DX11 + DirectComposition")
else()
    set(FCC_RENDER_BACKEND_SRC src/render_backend_opengl.cpp src/gl_helpers.cpp)
    set(FCC_COMPILE_DEFS "")
    message(STATUS "fcc 渲染后端: OpenGL + UpdateLayeredWindow")
endif()

add_executable(fcc WIN32
    src/image_decoder.cpp
    src/image_save.cpp
    src/texture_cache.cpp
    src/preloader.cpp
    src/image_ops.cpp
    src/renderer.cpp
    src/input_handler.cpp
    src/curve.cpp
    src/softbody.cpp
    src/softbody_render.cpp
    src/image_meta.cpp
    src/config.cpp
    src/image_list.cpp
    src/video_control_panel.cpp
    src/music_control_panel.cpp
    src/plugins/plugin_host.cpp
    src/i18n.cpp
    src/settings_ui.cpp
    src/keybind_system.cpp
    src/file_association.cpp
    src/font_registry.cpp
)

# 确保 fcc 编译前 fcc_jpg.h / firework_mp3.h 已重新生成
if(TARGET fcc_jpg_header)
    add_dependencies(fcc fcc_jpg_header)
endif()
if(TARGET firework_mp3_header)
    add_dependencies(fcc firework_mp3_header)
endif()

# MSVC: WIN32子系统需要WinMain入口，但代码用main()
# 设置入口点为mainCRTStartup
if(MSVC)
    set_target_properties(fcc PROPERTIES LINK_FLAGS "/ENTRY:mainCRTStartup /STACK:8388608")
endif()

# backward.cpp: MinGW 用，MSVC 用自己的 SEH 处理
if(NOT MSVC)
    target_sources(fcc PRIVATE src/backward.cpp)
endif()

if(FCC_USE_DX11 AND WIN32)
    target_sources(fcc PRIVATE src/main_dx11.cpp src/render_backend_dx11.cpp src/dx11_context.cpp src/dx11_ripples.cpp src/fx_curve_mask.cpp src/log.cpp src/gl_helpers.cpp src/softbody_gpu_dx11.cpp src/particle_dx_interop.cpp)
else()
    target_sources(fcc PRIVATE src/main.cpp src/log.cpp src/render_backend_opengl.cpp src/gl_helpers.cpp)
endif()

# ---- 粒子系统 + 程序化贴图系统 ----
target_sources(fcc PRIVATE
    src/particle/procedural_textures.cpp
    src/particle/procedural_textures2.cpp
    src/particle/procedural_textures3.cpp
    src/particle/procedural_textures4.cpp
    src/particle/particle_system.cpp
    src/particle/particle_system_opengl.cpp
    src/particle/particle_textures.cpp
    src/particle/particle_ui.cpp
    src/particle/particle_mesh.cpp
    src/particle/particle_collision.cpp
    src/particle/firework_sfx.cpp
)
message(STATUS "粒子系统: 已启用 (纯GPU Compute Shader + 程序化贴图)")

if(WIN32)
    target_sources(fcc PRIVATE src/platform_win32.cpp)
endif()

if(WIN32)
    if(MSVC AND EXISTS "${RC_FILE}")
        target_sources(fcc PRIVATE "${RC_FILE}")
    elseif(EXISTS "${RC_OUTPUT}")
        target_sources(fcc PRIVATE "${RC_OUTPUT}")
    endif()
endif()

target_include_directories(fcc PRIVATE src src/plugins src/particle 3rd)
# build 目录: fcc_jpg.h (自动生成) 及其他 configure_file 产物
target_include_directories(fcc PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
# 版本信息源文件（configure_file 生成，版本变更时仅重编译此文件）
target_sources(fcc PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/fcc_version_gen.cpp")
# GLFW 头文件始终包含（即使 DX11 模式也需要 GLFWwindow 类型定义）
target_include_directories(fcc PRIVATE 3rd/glfw/include)
target_link_libraries(fcc PRIVATE imgui nlohmann_json::nlohmann_json)
# 始终链接 GLFW — DX11 模式需要隐藏 OpenGL 上下文用于粒子系统渲染
target_link_libraries(fcc PRIVATE glfw)

if(FCC_COMPILE_DEFS)
    target_compile_definitions(fcc PRIVATE ${FCC_COMPILE_DEFS})
endif()

# ============================================================================
# Windows 系统库
# ============================================================================
if(WIN32)
    target_link_libraries(fcc PRIVATE gdi32 user32 psapi comdlg32)
    
    if(NOT MSVC)
        target_link_libraries(fcc PRIVATE dbghelp)
        target_link_options(fcc PRIVATE -mwindows)
    endif()

    if(FCC_USE_DX11)
        target_link_libraries(fcc PRIVATE d3d11 dxgi dcomp d3dcompiler ole32)
        message(STATUS "链接: d3d11 dxgi dcomp")
        
        # DELAYLOAD: 延迟加载低频DLL — 首次调用时才加载,不阻塞启动
        # comdlg32.dll: 仅GetSaveFileNameW(用户保存图片时)
        # psapi.dll 被 backward.hpp 和 texture_cache.cpp 直接使用,
        #   且代码中有 #pragma comment(lib,"psapi.lib") 强制直接链接,
        #   无法延迟加载,故直接链接。
        if(MSVC)
            target_link_options(fcc PRIVATE 
                "/DELAYLOAD:comdlg32.dll"
            )
            target_link_libraries(fcc PRIVATE delayimp)
            message(STATUS "DELAYLOAD: comdlg32.dll")
        endif()
    else()
        find_package(OpenGL REQUIRED)
        if(OPENGL_FOUND)
            target_link_libraries(fcc PRIVATE ${OPENGL_gl_LIBRARY})
        endif()
    endif()
endif()

# ============================================================================
# Plugin DLLs (fcc_mpv_plugin.dll)
# Main exe does NOT link libmpv directly — it loads the plugin at runtime.
# ============================================================================
include(src/plugins/plugin_cmake.cmake)

# ============================================================================
# MSI Installer 打包 (WiX v3.14)
#   cmake --build . --target msi  或  build.bat msi
#
# 流程:
#   1. 依赖 fcc / fcc_mpv_plugin / fcc_lua_plugin 目标
#   2. 收集构建产物到 staging/ 目录
#   3. configure_file: installer/fcc.wxs.in → fcc.wxs
#   4. candle.exe 编译 fcc.wxs → fcc.wixobj
#   5. light.exe 链接 → fcc-{version}-x64.msi
# ============================================================================
option(FCC_BUILD_MSI "Build MSI installer package (requires WiX Toolset)" OFF)

if(FCC_BUILD_MSI)

    # 查找 WiX Toolset
    find_program(WIX_CANDLE
        NAMES candle
        PATHS
        "C:/Program Files (x86)/WiX Toolset v3.14/bin"
        "C:/Program Files/WiX Toolset v3.14/bin"
        "C:/Program Files (x86)/WiX Toolset 3.14/bin"
        "C:/Program Files/WiX Toolset 3.14/bin"
    )
    find_program(WIX_LIGHT
        NAMES light
        PATHS
        "C:/Program Files (x86)/WiX Toolset v3.14/bin"
        "C:/Program Files/WiX Toolset v3.14/bin"
        "C:/Program Files (x86)/WiX Toolset 3.14/bin"
        "C:/Program Files/WiX Toolset 3.14/bin"
    )
    get_filename_component(WIX_BIN_DIR "${WIX_CANDLE}" DIRECTORY)
    set(WIX_UI_EXTENSION "${WIX_BIN_DIR}/WixUIExtension.dll")
    set(WIX_UTIL_EXTENSION "${WIX_BIN_DIR}/WixUtilExtension.dll")

    if(NOT WIX_CANDLE OR NOT WIX_LIGHT)
        message(FATAL_ERROR "WiX Toolset not found. Install WiX v3.14 or set WIX_CANDLE/WIX_LIGHT manually.")
    endif()
    message(STATUS "WiX candle: ${WIX_CANDLE}")
    message(STATUS "WiX light:  ${WIX_LIGHT}")

    # 解析版本号 (已在文件开头解析 FCC_VERSION)
    string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$" _msi_ver "${FCC_VERSION}")
    set(FCC_VERSION_MAJOR ${CMAKE_MATCH_1})
    set(FCC_VERSION_MINOR ${CMAKE_MATCH_2})
    set(FCC_VERSION_BUILD ${CMAKE_MATCH_3})
    if(NOT FCC_VERSION_MAJOR)
        set(FCC_VERSION_MAJOR 1)
        set(FCC_VERSION_MINOR 0)
        set(FCC_VERSION_BUILD 0)
    endif()

    # UpgradeCode: 固定不变，用于 MajorUpgrade 识别同一产品的不同版本
    set(FCC_UPGRADE_CODE "8C7B6A3F-2D5E-4F1A-9B8C-3E6D7A5F4C2B")

    # staging 目录: 收集所有需要打包的文件
    set(MSI_STAGING_DIR "${CMAKE_CURRENT_BINARY_DIR}/msi_staging")
    set(MSI_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}")

    # 配置 WiX 源文件
    set(MSI_WXS_FILE "${CMAKE_CURRENT_BINARY_DIR}/fcc.wxs")
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/installer/fcc.wxs.in"
        "${MSI_WXS_FILE}"
        @ONLY
    )

    # 拷贝资源文件到 staging (fcc.ico)
    set(MSI_STAGING_FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/res/fcc.ico"
    )

    # 收集脚本文件
    file(GLOB MSI_SCRIPT_FILES "${CMAKE_CURRENT_SOURCE_DIR}/scripts/*.lua")

    # 自定义命令: 收集文件到 staging
    add_custom_command(
        OUTPUT "${MSI_STAGING_DIR}/fcc.exe.stamp"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${MSI_STAGING_DIR}/plugins"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${MSI_STAGING_DIR}/scripts"

        # 主程序
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:fcc>" "${MSI_STAGING_DIR}/fcc.exe"

        # 图标
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/res/fcc.ico" "${MSI_STAGING_DIR}/fcc.ico"

        # MPV 插件
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:fcc_mpv_plugin>" "${MSI_STAGING_DIR}/plugins/fcc_mpv_plugin.dll"

        # libmpv-2.dll (在 plugins 目录)
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/3rd/mpv/dll/libmpv-2.dll"
            "${MSI_STAGING_DIR}/plugins/libmpv-2.dll"

        # Lua 插件
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:fcc_lua_plugin>" "${MSI_STAGING_DIR}/plugins/fcc_lua_plugin.dll"

        # Lua 脚本
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/explorer.lua"
            "${MSI_STAGING_DIR}/scripts/explorer.lua"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/lrc.lua"
            "${MSI_STAGING_DIR}/scripts/lrc.lua"

        # 许可协议 RTF
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/installer/License.rtf"
            "${MSI_STAGING_DIR}/License.rtf"

        # 写入 stamp 文件
        COMMAND ${CMAKE_COMMAND} -E touch "${MSI_STAGING_DIR}/fcc.exe.stamp"

        DEPENDS fcc fcc_mpv_plugin fcc_lua_plugin
        COMMENT "Collecting build artifacts for MSI staging"
        VERBATIM
    )

    # MSI 文件名包含版本号
    set(MSI_FILE_NAME "fcc-${FCC_VERSION_MAJOR}.${FCC_VERSION_MINOR}.${FCC_VERSION_BUILD}-x64.msi")
    set(MSI_OUTPUT_FILE "${MSI_OUTPUT_DIR}/${MSI_FILE_NAME}")

    # candle + light
    add_custom_target(msi
        DEPENDS "${MSI_STAGING_DIR}/fcc.exe.stamp"

        # candle: 编译 .wxs → .wixobj
        COMMAND "${WIX_CANDLE}"
            -nologo
            -arch x64
            -dSTAGING_DIR="${MSI_STAGING_DIR}"
            -dFCC_VERSION_MAJOR=${FCC_VERSION_MAJOR}
            -dFCC_VERSION_MINOR=${FCC_VERSION_MINOR}
            -dFCC_VERSION_BUILD=${FCC_VERSION_BUILD}
            -out "${CMAKE_CURRENT_BINARY_DIR}/fcc.wixobj"
            "${MSI_WXS_FILE}"

        # light: 链接 .wixobj → .msi (with localization + UI + util extensions)
        # Suppress ICE38/64/91: components install to user AppData dir in perMachine scope
        COMMAND "${WIX_LIGHT}"
            -nologo
            -ext "${WIX_UI_EXTENSION}"
            -ext "${WIX_UTIL_EXTENSION}"
            -cultures:zh-CN
            -loc "${CMAKE_CURRENT_SOURCE_DIR}/installer/zh-CN.wxl"
            -sice:ICE38
            -sice:ICE64
            -sice:ICE91
            -out "${MSI_OUTPUT_FILE}"
            "${CMAKE_CURRENT_BINARY_DIR}/fcc.wixobj"

        # 清理临时文件
        COMMAND ${CMAKE_COMMAND} -E remove "${CMAKE_CURRENT_BINARY_DIR}/fcc.wixpdb"

        COMMENT "Building MSI installer: ${MSI_FILE_NAME}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
        VERBATIM
    )

    message(STATUS "MSI target: cmake --build . --target msi → ${MSI_FILE_NAME}")

endif()
