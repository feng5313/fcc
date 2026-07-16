cmake_minimum_required(VERSION 3.15)

# 在 project() 之前启用 CMP0091，使 MSVC 运行时库由抽象变量控制
cmake_policy(SET CMP0091 NEW)

project(icc LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 构建信息：ICC_BUILD_TYPE / ICC_BUILD_DATE / ICC_BUILD_TIME 现已由
# icc_version_gen.cpp 提供（见文件末尾 configure_file + target_sources），
# 不再使用全局 add_compile_definitions 以避免全量重编译。

# ============================================================================
# 版本号自动递增：从 icc.ini 读取版本，递增编译号，写回，注入编译定义
# 格式: major.minor.build (如 1.2.12)
# 规则: 每次编译 build+1，build 达到 99 时归 1 并 minor+1
# ============================================================================
set(ICC_INI "${CMAKE_CURRENT_SOURCE_DIR}/icc.ini")
if(EXISTS "${ICC_INI}")
    file(READ "${ICC_INI}" _ini_content)
    string(REGEX MATCH "app_version[ \t]*=[ \t]*([0-9]+)\\.([0-9]+)\\.([0-9]+)" _ver_match "${_ini_content}")
    if(_ver_match)
        set(_ver_major ${CMAKE_MATCH_1})
        set(_ver_minor ${CMAKE_MATCH_2})
        set(_ver_build ${CMAKE_MATCH_3})
        math(EXPR _ver_new_build "${_ver_build} + 1")
        if(_ver_new_build GREATER 99)
            set(_ver_new_build 1)
            math(EXPR _ver_minor "${_ver_minor} + 1")
        endif()
        set(ICC_VERSION "${_ver_major}.${_ver_minor}.${_ver_new_build}")
        # 写回 icc.ini
        string(REGEX REPLACE "app_version[ \t]*=[ \t]*[0-9]+\\.[0-9]+\\.[0-9]+"
               "app_version = ${ICC_VERSION}" _ini_updated "${_ini_content}")
        file(WRITE "${ICC_INI}" "${_ini_updated}")
        message(STATUS "版本号: ${_ver_major}.${_ver_minor}.${_ver_build} -> ${ICC_VERSION}")
    else()
        set(ICC_VERSION "1.2.12")
        message(WARNING "无法从 icc.ini 解析版本号，使用默认 ${ICC_VERSION}")
    endif()
else()
    set(ICC_VERSION "1.2.12")
    message(WARNING "icc.ini 不存在，使用默认版本号 ${ICC_VERSION}")
endif()
# 生成版本信息源文件（仅此文件受版本变化影响，避免全量重编译）
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/icc_version_gen.cpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/icc_version_gen.cpp"
    @ONLY
)

# Default build type: Release with debug info
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()
message(STATUS "Build type: ${CMAKE_BUILD_TYPE}")

# ---- 编译器检测 ----
if(MSVC)
    message(STATUS "编译器: MSVC ${MSVC_VERSION}")
    # MSVC 特有设置
    add_compile_options(/utf-8 /W1 /bigobj /Zc:__cplusplus /MP /EHa)
    # 防止 Windows.h 定义 min/max 宏干扰 std::min/std::max
    add_compile_definitions(NOMINMAX)
    # Release 优化 + 调试符号（生成 PDB 供崩溃调用栈解析）
    set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} /O2 /Zi")
    set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "${CMAKE_CXX_FLAGS_RELWITHDEBINFO} /O2 /Zi")
    # 确保 linker 生成 PDB 文件（MSVC RelWithDebInfo 默认生成，显式指定以确保）
    set(CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO "${CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO} /DEBUG")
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
option(ICC_USE_DX11 "使用 DX11 + DirectComposition 后端（仅 Windows）" OFF)

# ImGui
set(IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/3rd/imgui)
if(ICC_USE_DX11 AND WIN32)
    set(IMGUI_BACKEND_SOURCES
        ${IMGUI_DIR}/imgui.cpp
        ${IMGUI_DIR}/imgui_draw.cpp
        ${IMGUI_DIR}/imgui_tables.cpp
        ${IMGUI_DIR}/imgui_widgets.cpp
        ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp
        ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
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
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
FetchContent_MakeAvailable(freetype)

# Add imgui_freetype to imgui lib
target_sources(imgui PRIVATE ${IMGUI_DIR}/misc/freetype/imgui_freetype.cpp)
target_include_directories(imgui PUBLIC ${IMGUI_DIR}/misc/freetype)
target_compile_definitions(imgui PUBLIC IMGUI_ENABLE_FREETYPE)
target_link_libraries(imgui PUBLIC freetype)

# ---- Auto-generate src/icc_jpg.h from res/icc.jpg ----
# 嵌入式 icc.jpg: 每次 res/icc.jpg 更新时自动重新生成 C 数组头文件
set(ICC_JPG_SRC "${CMAKE_CURRENT_SOURCE_DIR}/res/icc.jpg")
set(ICC_JPG_HDR "${CMAKE_CURRENT_SOURCE_DIR}/src/icc_jpg.h")
if(EXISTS "${ICC_JPG_SRC}")
    add_custom_command(
        OUTPUT "${ICC_JPG_HDR}"
        COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_icc_jpg.py"
        DEPENDS "${ICC_JPG_SRC}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Regenerating src/icc_jpg.h from res/icc.jpg"
        VERBATIM
    )
    # configure阶段首次运行，确保 icc_jpg.h 存在
    execute_process(
        COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_icc_jpg.py"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        RESULT_VARIABLE ICC_JPG_GEN_RESULT
    )
    if(NOT ICC_JPG_GEN_RESULT EQUAL 0)
        message(WARNING "Failed to generate src/icc_jpg.h")
    endif()
    # build阶段：res/icc.jpg 变化时自动重新生成
    add_custom_target(icc_jpg_header ALL
        DEPENDS "${ICC_JPG_HDR}"
        SOURCES "${ICC_JPG_SRC}"
    )
endif()

# icc executable
# Resource file (icon + version info)
if(WIN32)
    # Convert res/images.png → icc.ico (NEVER modifies images.png)
    set(ICO_PNG "${CMAKE_CURRENT_SOURCE_DIR}/res/images.png")
    set(ICO_DST "${CMAKE_CURRENT_BINARY_DIR}/icc.ico")
    if(EXISTS "${ICO_PNG}")
        execute_process(
            COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_icon.py"
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            RESULT_VARIABLE ICO_RESULT
        )
        if(NOT ICO_RESULT EQUAL 0)
            message(WARNING "Failed to convert images.png to icc.ico")
        endif()
    else()
        message(STATUS "res/images.png not found, using existing icc.ico if available")
    endif()
    # 始终将 icc.ico 复制到 build 目录，并设置 RC 模板变量
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/res/icc.ico")
        configure_file("${CMAKE_CURRENT_SOURCE_DIR}/res/icc.ico" "${ICO_DST}" COPYONLY)
        set(ICC_ICO_FULL_PATH "${ICO_DST}")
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

# ---- icc 源文件 ----
if(ICC_USE_DX11 AND WIN32)
    set(ICC_RENDER_BACKEND_SRC src/render_backend_dx11.cpp src/dx11_context.cpp)
    set(ICC_COMPILE_DEFS ICC_USE_DX11)
    message(STATUS "icc 渲染后端: DX11 + DirectComposition")
else()
    set(ICC_RENDER_BACKEND_SRC src/render_backend_opengl.cpp src/gl_helpers.cpp)
    set(ICC_COMPILE_DEFS "")
    message(STATUS "icc 渲染后端: OpenGL + UpdateLayeredWindow")
endif()

add_executable(icc WIN32
    src/image_decoder.cpp
    src/image_save.cpp
    src/texture_cache.cpp
    src/preloader.cpp
    src/image_ops.cpp
    src/renderer.cpp
    src/input_handler.cpp
    src/test_runner.cpp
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
)

# 确保 icc 编译前 icc_jpg.h 已从 res/icc.jpg 重新生成
if(TARGET icc_jpg_header)
    add_dependencies(icc icc_jpg_header)
endif()

# MSVC: WIN32子系统需要WinMain入口，但代码用main()
# 设置入口点为mainCRTStartup
if(MSVC)
    set_target_properties(icc PROPERTIES LINK_FLAGS "/ENTRY:mainCRTStartup /STACK:8388608")
endif()

# backward.cpp: MinGW 用，MSVC 用自己的 SEH 处理
if(NOT MSVC)
    target_sources(icc PRIVATE src/backward.cpp)
endif()

if(ICC_USE_DX11 AND WIN32)
    target_sources(icc PRIVATE src/main_dx11.cpp src/render_backend_dx11.cpp src/dx11_context.cpp src/log.cpp src/gl_helpers.cpp src/softbody_gpu_dx11.cpp)
else()
    target_sources(icc PRIVATE src/main.cpp src/log.cpp src/render_backend_opengl.cpp src/gl_helpers.cpp)
endif()

if(WIN32)
    target_sources(icc PRIVATE src/platform_win32.cpp)
endif()

if(WIN32)
    if(MSVC AND EXISTS "${RC_FILE}")
        target_sources(icc PRIVATE "${RC_FILE}")
    elseif(EXISTS "${RC_OUTPUT}")
        target_sources(icc PRIVATE "${RC_OUTPUT}")
    endif()
endif()

target_include_directories(icc PRIVATE src src/plugins 3rd)
# 版本信息源文件（configure_file 生成，版本变更时仅重编译此文件）
target_sources(icc PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/icc_version_gen.cpp")
# GLFW 头文件始终包含（即使 DX11 模式也需要 GLFWwindow 类型定义）
target_include_directories(icc PRIVATE 3rd/glfw/include)
target_link_libraries(icc PRIVATE imgui nlohmann_json::nlohmann_json)
if(NOT (ICC_USE_DX11 AND WIN32))
    target_link_libraries(icc PRIVATE glfw)
endif()

if(ICC_COMPILE_DEFS)
    target_compile_definitions(icc PRIVATE ${ICC_COMPILE_DEFS})
endif()

# ============================================================================
# Windows 系统库
# ============================================================================
if(WIN32)
    target_link_libraries(icc PRIVATE gdi32 user32 psapi comdlg32)
    
    if(NOT MSVC)
        target_link_libraries(icc PRIVATE dbghelp)
        target_link_options(icc PRIVATE -mwindows)
    endif()

    if(ICC_USE_DX11)
        target_link_libraries(icc PRIVATE d3d11 dxgi dcomp d3dcompiler)
        message(STATUS "链接: d3d11 dxgi dcomp")
        
        # DELAYLOAD: 延迟加载低频DLL — 首次调用时才加载,不阻塞启动
        # comdlg32.dll: 仅GetSaveFileNameW(用户保存图片时)
        # psapi.dll 被 backward.hpp 和 texture_cache.cpp 直接使用,
        #   且代码中有 #pragma comment(lib,"psapi.lib") 强制直接链接,
        #   无法延迟加载,故直接链接。
        if(MSVC)
            target_link_options(icc PRIVATE 
                "/DELAYLOAD:comdlg32.dll"
            )
            target_link_libraries(icc PRIVATE delayimp)
            message(STATUS "DELAYLOAD: comdlg32.dll")
        endif()
    else()
        find_package(OpenGL REQUIRED)
        if(OPENGL_FOUND)
            target_link_libraries(icc PRIVATE ${OPENGL_gl_LIBRARY})
        endif()
    endif()
endif()

# ============================================================================
# Plugin DLLs (icc_mpv_plugin.dll)
# Main exe does NOT link libmpv directly — it loads the plugin at runtime.
# ============================================================================
include(src/plugins/plugin_cmake.cmake)
