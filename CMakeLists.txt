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

# VS_VERSION_INFO FILEVERSION 格式 (major,minor,build,0) — 供主程序 rc 与安装器 rc 使用
string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$" _rcv "${FCC_VERSION}")
if(_rcv)
    set(FCC_VERSION_RC "${CMAKE_MATCH_1},${CMAKE_MATCH_2},${CMAKE_MATCH_3},0")
else()
    set(FCC_VERSION_RC "1,0,0,0")
endif()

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
    # #1637: Release 生成 MAP 文件（无PDB时用RVA定位静态函数，诊断崩溃用）
    add_link_options("$<$<CONFIG:Release>:/MAP>" "$<$<CONFIG:Release>:/MAPINFO:EXPORTS>" "$<$<CONFIG:Release>:/MAPINFO:LINES>")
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

# ---- libwebp (via submodule) ----
# 独立 WebP 解码/编码，不依赖 Windows WIC 编解码器
set(WEBP_BUILD_ANIM_UTILS OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_CWEBP OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_DWEBP OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_GIF2WEBP OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_IMG2WEBP OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_VWEBP OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_WEBPINFO OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_WEBPMUX OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_LIBWEBPMUX ON CACHE BOOL "" FORCE)
set(WEBP_BUILD_EXTRAS OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_FUZZTEST OFF CACHE BOOL "" FORCE)
set(CMAKE_POLICY_VERSION_MINIMUM 3.16)
add_subdirectory(3rd/libwebp)
# 强制 libwebp 使用与主项目一致的 MSVC 运行时 (/MT)
if(MSVC)
    set_target_properties(webp PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
    set_target_properties(webpdecoder PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
    set_target_properties(webputils PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
    set_target_properties(webpencode PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
    set_target_properties(sharpyuv PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
    set_target_properties(webpdemux PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
    set_target_properties(libwebpmux PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# ---- libavif (via submodule) ----
# AVIF/AV1 图片编解码核心；编码器/解码器使用本地 libaom
# (3rd/libavif/ext/aom，由 LocalAom.cmake 经 FetchContent 构建为静态库)
# 注意: BUILD_SHARED_LIBS 必须在 add_subdirectory 之前以普通变量设为 OFF，
# 否则 libavif 的 option(BUILD_SHARED_LIBS ... ON) 会覆盖为 DLL 构建
set(BUILD_SHARED_LIBS OFF)
set(AVIF_CODEC_AOM "LOCAL" CACHE STRING "" FORCE)
set(AVIF_CODEC_AOM_DECODE ON CACHE BOOL "" FORCE)
set(AVIF_CODEC_AOM_ENCODE ON CACHE BOOL "" FORCE)
set(AVIF_LIBYUV OFF CACHE STRING "" FORCE)
set(AVIF_LIBSHARPYUV OFF CACHE STRING "" FORCE)
set(AVIF_ZLIBPNG OFF CACHE STRING "" FORCE)
set(AVIF_JPEG OFF CACHE STRING "" FORCE)
set(AVIF_BUILD_APPS OFF CACHE BOOL "" FORCE)
set(AVIF_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(AVIF_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)

# ============================================================================
# libaom 预构建（FCC_AOM_PREBUILT，默认 ON）
# ----------------------------------------------------------------------------
# 目的: libaom (~330 obj) 只编译一次，缓存在 3rd/libavif/ext/aom/build.libavif/，
#   libavif 的 LocalAom.cmake 检测到 aom.lib 后走 IMPORTED 分支，主构建树不再
#   包含 aom 的 330 个源文件 → 日常迭代 / 重 configure / build.bat install 时
#   第三方库零重编。
#
# 机制:
#   - build.bat 负责一次性 bootstrap（可见输出、流式日志）:
#       缺 build.libavif/aom.lib 时在 build.libavif/build 子树里 configure+build
#   - 本文件创建 ExternalProject_Add(libaom_prebuilt) 管理该子树:
#       构建时 cmake --build --config $<CONFIG> --target aom 增量补建当前配置
#       （配置切换只编译缺失配置的 obj，其余配置 obj 原样保留），
#       deploy 步骤 copy_if_different 同步 aom.lib（内容不变不触碰 mtime）。
#   - aom.lib 缺失（用户绕过 build.bat 直接 cmake）: 打印 WARNING 回退
#     LocalAom.cmake 的 FetchContent 内嵌构建（慢但正确，下次 build.bat 自愈）。
#
# 预构建子树 cmake 缓存与主树隔离（独立 CMakeCache.txt），aom 的全局
# CACHE FORCE 副作用不再污染主树 → 原 token 剔除块退化为防御性 no-op。
# ============================================================================
option(FCC_AOM_PREBUILT "Prebuild libaom once into ext/aom/build.libavif and consume via IMPORTED lib" ON)

if(FCC_AOM_PREBUILT)
    set(AOM_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rd/libavif/ext/aom")
    set(AOM_PREBUILT_DIR "${AOM_SRC_DIR}/build.libavif")   # LocalAom.cmake 检测 aom.lib 的固定路径
    set(AOM_SUBBUILD_DIR "${AOM_PREBUILT_DIR}/build")      # aom 独立构建树（缓存隔离）
    set(AOM_LIB "${AOM_PREBUILT_DIR}/aom.lib")

    if(NOT EXISTS "${AOM_SRC_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "libaom source not found at ${AOM_SRC_DIR} (build.bat 会自动 clone)")
    endif()

    # libaom 预构建选项（与原 FetchContent 内嵌路径一致；值不得含分号）。
    # build.bat 的 bootstrap 块维护同一份参数；不一致时 ExternalProject 的
    # configure 会以此处为准 FORCE 覆盖子树缓存并触发一次 aom 全量重编后自愈。
    # #1656: /utf-8 让 cl 按 UTF-8 读 aom 源码（部分源文件含非 ASCII 字符，
    # 在 GBK(936) 代码页下触发 C4819 中文警告 → chcp 65001 控制台/日志乱码）。
    set(FCC_AOM_CACHE_ARGS
        -DCMAKE_C_FLAGS:STRING=/utf-8
        -DCONFIG_AV1_DECODER:BOOL=1
        -DCONFIG_AV1_ENCODER:BOOL=1
        -DCONFIG_PIC:BOOL=1
        -DCONFIG_WEBM_IO:BOOL=0
        -DCONFIG_LIBYUV:BOOL=1
        -DENABLE_DOCS:BOOL=0
        -DENABLE_EXAMPLES:BOOL=0
        -DENABLE_TESTS:BOOL=0
        -DENABLE_TESTDATA:BOOL=0
        -DENABLE_TOOLS:BOOL=0
    )
    if(MSVC)
        list(APPEND FCC_AOM_CACHE_ARGS -DCMAKE_MSVC_RUNTIME_LIBRARY:STRING=MultiThreaded)
    endif()

    if(EXISTS "${AOM_LIB}")
        # aom.pc（LocalAom.cmake IMPORTED 分支用 pkg_check_modules 读取；剔除 aom
        # 本体后取依赖库，MSVC 下 aom 无外部依赖 → 最小 pc 即可）
        file(WRITE "${AOM_PREBUILT_DIR}/aom.pc"
"prefix=${AOM_PREBUILT_DIR}
exec_prefix=\${prefix}
libdir=\${prefix}
includedir=${AOM_SRC_DIR}

Name: aom
Description: Alliance for Open Media AV1 codec (fcc prebuilt)
Version: 3.14.1
Requires:
Libs: -L\${libdir} -laom
Libs.private:
Cflags: -I\${includedir}
")
        include(ExternalProject)
        # #1591: BUILD_ALWAYS FALSE — aom.lib 部署后内层 MSBuild 不再每次启动
        #   （此前每次构建都嵌套跑一次 aom MSBuild：中文横幅/MSB8028 经多层管道
        #   转码必乱码，且拖慢日常构建）。
        # #1656: VS2026 MSBuild 无视 VSLANG=1033 仍输出中文（UTF-8 消息在
        #   chcp 65001 的 build.bat 管道/日志里被按 GBK 读 → 大量乱码）。治本：
        #   /nologo 去中文横幅 + /p:IgnoreWarnIntDirSharingDetected=true 官方
        #   开关抑制 MSB8028（aom 每目标独立 IntDir 下 *.tlog/lastbuildstate
        #   误报，实测无害）+ 子树 CFLAGS=/utf-8 根除 cl C4819 中文警告。
        #   配置切换时 deploy 步骤的 copy_if_different 会更新 aom.lib → stamp 失效
        #   → 内层自动增量补建缺失配置，行为保持自愈。
        ExternalProject_Add(libaom_prebuilt
            SOURCE_DIR "${AOM_SRC_DIR}"
            BINARY_DIR "${AOM_SUBBUILD_DIR}"
            STAMP_DIR   "${AOM_PREBUILT_DIR}/stamp"
            EXCLUDE_FROM_ALL
            DOWNLOAD_COMMAND ""
            UPDATE_COMMAND ""
            INSTALL_COMMAND ""
            CMAKE_CACHE_ARGS ${FCC_AOM_CACHE_ARGS}
            BUILD_COMMAND "${CMAKE_COMMAND}" --build . --config $<CONFIG> --target aom -- /nologo /m /p:TrackFileAccess=false /p:IgnoreWarnIntDirSharingDetected=true
            BUILD_ALWAYS FALSE
        )
        # deploy: 把当前配置的 aom.lib 同步到 build.libavif/aom.lib。
        # copy_if_different 内容不变时不触碰 mtime → 主构建树零重编；
        # ALWAYS=TRUE + BUILD_ALWAYS 使配置切换时新配置的库被同步过来。
        ExternalProject_Add_Step(libaom_prebuilt deploy
            BYPRODUCTS "${AOM_LIB}"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "<BINARY_DIR>/$<CONFIG>/aom.lib" "${AOM_LIB}"
            DEPENDEES build
            ALWAYS TRUE
        )
        message(STATUS "libaom: prebuilt lib (${AOM_LIB})")
    else()
        message(WARNING
            "FCC_AOM_PREBUILT=ON 但 ${AOM_LIB} 不存在。\n"
            "  请先运行一次 build.bat 完成 libaom 一次性预构建（~2-4 分钟）。\n"
            "  本次 configure 将回退到 FetchContent 内嵌构建（慢，下次自动切换为预构建）。")
    endif()
endif()

# CMake 4.x: aom 等旧版 cmake_minimum_required(<3.10) 兼容下限
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
add_subdirectory(3rd/libavif)
if(FCC_AOM_PREBUILT AND TARGET avif_static AND TARGET libaom_prebuilt)
    # aom 库由 avif_static(lib.exe 合并) 消费；deploy 必须先于合并
    add_dependencies(avif_static libaom_prebuilt)
endif()
# aom 的 add_compiler_flag_if_supported 以 CACHE FORCE 向全局
# CMAKE_C/CXX_FLAGS_<CONFIG> 追加 -D_WIN32_WINNT=0x0601 等 token
# （LocalAom.cmake 只恢复 CMAKE_C_FLAGS/CMAKE_CXX_FLAGS 基础变量，
#  <CONFIG> 变体残留；且跨 configure 累积 append）。
# _WIN32_WINNT=0x0601(Win7) 会让主工程 dcomp.h/xaudio2.h 编译失败。
# → 此处从全局 flags 剔除 aom 注入的全部 token（幂等，多次 configure 安全）
set(_AOM_INJECTED_TOKENS -D_WIN32_WINNT=0x0601 -D_CRT_SECURE_NO_WARNINGS /std:c11 /std:c++17 /W3 /wd4996 /MP)
foreach(_fsv CMAKE_C_FLAGS CMAKE_CXX_FLAGS CMAKE_EXE_LINKER_FLAGS)
    foreach(_fsc DEBUG RELEASE MINSIZEREL RELWITHDEBINFO)
        separate_arguments(_fcc_tmp NATIVE_COMMAND "${${_fsv}_${_fsc}}")
        list(REMOVE_ITEM _fcc_tmp ${_AOM_INJECTED_TOKENS})
        list(REMOVE_DUPLICATES _fcc_tmp)
        string(JOIN " " _fcc_joined ${_fcc_tmp})
        set(${_fsv}_${_fsc} "${_fcc_joined}" CACHE STRING "" FORCE)
        unset(_fcc_tmp)
        unset(_fcc_joined)
    endforeach()
endforeach()
unset(_AOM_INJECTED_TOKENS)
# fcc 全局 add_compile_options(/utf-8 /W1 ...) 在 add_subdirectory 时已初始化进
# libavif 目标属性（目录属性修改只影响之后创建的目标，对已有目标无效）：
# - /utf-8 与 libavif 自带 /source-charset:utf-8 冲突 (cl D8016 硬错误)
# - /W1 与 libavif avif_enable_warnings 的 /W4 叠加 (D9025 噪音)
# → 直接从 avif_obj 目标 COMPILE_OPTIONS 移除（libavif 的 genex 项不受影响）
get_target_property(_avif_obj_opts avif_obj COMPILE_OPTIONS)
if(_avif_obj_opts)
    list(REMOVE_ITEM _avif_obj_opts "/utf-8" "/W1")
    set_target_properties(avif_obj PROPERTIES COMPILE_OPTIONS "${_avif_obj_opts}")
endif()
unset(_avif_obj_opts)
unset(BUILD_SHARED_LIBS)
unset(CMAKE_POLICY_VERSION_MINIMUM)
if(MSVC)
    # 强制 libavif(静态合并库) 使用与主项目一致的 MSVC 运行时 (/MT)
    set_target_properties(avif_static PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
# #1764: avif_static 只作为打包形态目标保留(libavif 的 install 规则引用它)。
# 它的 lib.exe 合并步骤是 PostBuildEvent — MSBuild 命令行构建每次必跑并重写
# avif.lib, 曾导致链接它的 fcc_webm_plugin 每次构建都真实重链接。
# 插件现直链 avif + aom(见 plugin_cmake.cmake), 默认构建不再需要 avif_static。
set_target_properties(avif_static PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- AnimatedGIF (bitbank2, via submodule) ----
# 纯 C++ GIF 解码库，支持逐帧动画播放
add_library(animated_gif STATIC 3rd/AnimatedGIF/src/AnimatedGIF.cpp)
target_include_directories(animated_gif PUBLIC 3rd/AnimatedGIF/src)
if(MSVC)
    # __LINUX__ 必须是 PUBLIC：GIFIMAGE 结构体大小依赖 MAX_WIDTH，
    # 而 MAX_WIDTH 取决于 __LINUX__（2048 vs 480）。
    # 库和使用者必须看到相同的结构体布局，否则 ABI 不一致。
    target_compile_definitions(animated_gif PUBLIC __LINUX__)
    target_compile_options(animated_gif PRIVATE /utf-8 /W1)
    set_target_properties(animated_gif PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
    # AnimatedGIF 使用 GCC 内置 __builtin_bswap16，MSVC 用 _byteswap_ushort 兼容
    # 通过 PUBLIC 传播 /FI 确保所有引用 AnimatedGIF.h 的编译单元都有兼容定义
    target_compile_options(animated_gif PUBLIC
        "/FI${CMAKE_CURRENT_SOURCE_DIR}/src/animated_gif_msvc_compat.h")
endif()

# ---- libwebm (via submodule) ----
# WebM(Matroska) 容器 muxer/demuxer (mkvmuxer/mkvparser), C++11 纯标准库。
# 上游 CMakeLists 会构建 sample 工具/装全局编译选项(gnu++11/宏) — 这里
# 直接把所需源文件编进主工程(与 animated_gif 同策略), 零全局副作用:
#   mkvmuxer.cc/mkvmuxerutil.cc/mkvwriter.cc   → WebM 封装(AV1 track)
#   mkvparser.cc/mkvreader.cc                  → WebM 解封装(回读/探测)
#   common/webmids.h(头文件依赖)
# libaom(aom_codec_av1_cx/dx) 符号经 avif_static 静态合并库链接, 无需显式声明
add_library(libwebm STATIC
    3rd/libwebm/mkvmuxer/mkvmuxer.cc
    3rd/libwebm/mkvmuxer/mkvmuxerutil.cc
    3rd/libwebm/mkvmuxer/mkvwriter.cc
    3rd/libwebm/mkvparser/mkvparser.cc
    3rd/libwebm/mkvparser/mkvreader.cc
)
target_include_directories(libwebm PUBLIC 3rd/libwebm)
if(MSVC)
    target_compile_options(libwebm PRIVATE /utf-8 /W1)
    set_target_properties(libwebm PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# ---- Clipper2 (#1702: 线框合并/去重的多边形布尔运算) ----
# AngusJohnson/Clipper2 v2.0.1 (zlib License) — union/difference/intersection
# 仅取 boolean 引擎所需源文件(offset/rectclip为clipper.h聚合头依赖), 无全局副作用
add_library(clipper2 STATIC
    3rd/clipper2/clipper2/clipper.engine.cpp
    3rd/clipper2/clipper2/clipper.offset.cpp
    3rd/clipper2/clipper2/clipper.rectclip.cpp
)
target_include_directories(clipper2 PUBLIC 3rd/clipper2)
if(MSVC)
    target_compile_options(clipper2 PRIVATE /utf-8 /W1)
    set_target_properties(clipper2 PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# ---- ufbx (FBX 解析, MIT/Public Domain, 单文件C库) ----
# https://github.com/ufbx/ufbx — 二进制/ASCII FBX: 网格/蒙皮/骨骼/动画/内嵌纹理
add_library(ufbx STATIC 3rd/ufbx/ufbx.c)
target_include_directories(ufbx PUBLIC 3rd/ufbx)
if(MSVC)
    target_compile_options(ufbx PRIVATE /utf-8 /W1)
    set_target_properties(ufbx PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# ---- fastgltf (#1951: glb/glTF 解析, MIT, C++17) ----
# submodule 3rd/fastgltf (pin f89e438 = v0.9.0+patch); simdjson v4.6.2 单头由
# build.bat 下载到 3rd/fastgltf/deps/simdjson (缺失时降级: 不定义
# FCC_HAS_FASTGLTF, loadGltfScene 返回错误, fbx 查看不受影响)。
# 直接编库源码(与其上游 CMakeLists 等价), 零全局副作用(同 ufbx 策略)。
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/3rd/fastgltf/src/fastgltf.cpp"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/3rd/fastgltf/deps/simdjson/simdjson.cpp")
    add_library(fastgltf STATIC
        3rd/fastgltf/src/fastgltf.cpp
        3rd/fastgltf/src/base64.cpp
        3rd/fastgltf/src/io.cpp
        3rd/fastgltf/deps/simdjson/simdjson.cpp
    )
    target_include_directories(fastgltf PUBLIC
        3rd/fastgltf/include
        3rd/fastgltf/deps/simdjson
    )
    if(MSVC)
        target_compile_options(fastgltf PRIVATE /utf-8 /W1)
        set_target_properties(fastgltf PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
    endif()
    message(STATUS "fastgltf: glb/glTF 模型支持已启用")
else()
    message(WARNING "3rd/fastgltf 或 deps/simdjson 缺失 — glb/glTF 支持降级(运行 build.bat 自动获取)")
endif()

# ---- libopus (#1567: WebM A_OPUS 音轨编码) ----
# 由 build.bat 克隆到 3rd/opus (v1.5.2); 缺失时降级: 不定义 FCC_HAS_OPUS,
# webm 音轨编码接口返回失败(编译照常通过)。
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_DOCS OFF CACHE BOOL "" FORCE)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/3rd/opus/CMakeLists.txt")
    set(CMAKE_POLICY_VERSION_MINIMUM 3.16)
    add_subdirectory(3rd/opus)
    unset(CMAKE_POLICY_VERSION_MINIMUM)
    if(MSVC)
        # OPUS_STATIC_RUNTIME=ON → MultiThreaded(/MT) 与主工程一致
        set_target_properties(opus PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
    endif()
    message(STATUS "libopus: WebM A_OPUS 音轨编码已启用")
else()
    message(WARNING "3rd/opus 不存在 — WebM 音轨编码降级(运行 build.bat 自动克隆 libopus)")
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
# 通过 git submodule 管理（与 glfw/imgui/json/luajit 一致），避免 FetchContent 联网依赖
set(FT_DISABLE_HARFBUZZ ON CACHE BOOL "" FORCE)
set(FT_DISABLE_BZIP2 ON CACHE BOOL "" FORCE)
set(FT_DISABLE_BROTLI ON CACHE BOOL "" FORCE)
set(FT_DISABLE_PNG ON CACHE BOOL "" FORCE)
set(FT_DISABLE_ZLIB ON CACHE BOOL "" FORCE)
# FreeType VER-2-13-2 仍声明 cmake_minimum < 3.10；抬高策略下限消除 Deprecation Warning
set(CMAKE_POLICY_VERSION_MINIMUM 3.10)
add_subdirectory(3rd/freetype)
# 强制 FreeType 使用与主项目一致的 MSVC 运行时 (/MT)
if(MSVC)
    set_target_properties(freetype PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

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

# ---- Auto-generate build/fcc_metadata.h from res/.fcc_cache/fcc.jpg.fcc.json ----
# 内嵌 fcc.jpg 元数据: 每次 .fcc.json 更新时自动重新生成 C 字符串头文件
set(FCC_META_SRC "${CMAKE_CURRENT_SOURCE_DIR}/res/.fcc_cache/fcc.jpg.fcc.json")
set(FCC_META_HDR "${CMAKE_CURRENT_BINARY_DIR}/fcc_metadata.h")
if(EXISTS "${FCC_META_SRC}")
    add_custom_command(
        OUTPUT "${FCC_META_HDR}"
        COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_fcc_metadata.py" --output "${FCC_META_HDR}"
        DEPENDS "${FCC_META_SRC}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Regenerating fcc_metadata.h from res/.fcc_cache/fcc.jpg.fcc.json"
        VERBATIM
    )
    # configure阶段首次运行，确保 fcc_metadata.h 存在
    execute_process(
        COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_fcc_metadata.py" --output "${FCC_META_HDR}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        RESULT_VARIABLE FCC_META_GEN_RESULT
    )
    if(NOT FCC_META_GEN_RESULT EQUAL 0)
        message(WARNING "Failed to generate build/fcc_metadata.h")
    endif()
    # build阶段：.fcc.json 变化时自动重新生成
    add_custom_target(fcc_metadata_header ALL
        DEPENDS "${FCC_META_HDR}"
        SOURCES "${FCC_META_SRC}"
    )
endif()

# ---- Auto-generate build/firework_mp3.h from res/sounds/firework/*.mp3 ----
# 源文件必须在仓库中 (与 fcc.jpg 同理); 缺失则占位编译但烟花无声
set(FW_MP3_DIR "${CMAKE_CURRENT_SOURCE_DIR}/res/sounds/firework")
set(FW_MP3_HDR "${CMAKE_CURRENT_BINARY_DIR}/firework_mp3.h")
set(FW_MP3_SRCS
    "${FW_MP3_DIR}/up1.mp3" "${FW_MP3_DIR}/up2.mp3" "${FW_MP3_DIR}/up3.mp3"
    "${FW_MP3_DIR}/light_boom1.mp3" "${FW_MP3_DIR}/light_boom2.mp3" "${FW_MP3_DIR}/light_boom3.mp3"
    "${FW_MP3_DIR}/heavy_boom1.mp3" "${FW_MP3_DIR}/heavy_boom2.mp3"
    "${FW_MP3_DIR}/crackle1.mp3" "${FW_MP3_DIR}/crackle2.mp3"
)
if(EXISTS "${FW_MP3_DIR}/up1.mp3")
    # configure 阶段始终重新生成, 避免旧 placeholder 残留导致内嵌 count=0
    execute_process(
        COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_firework_mp3.py" --output "${FW_MP3_HDR}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        RESULT_VARIABLE FW_MP3_GEN_RESULT
        ERROR_VARIABLE FW_MP3_GEN_ERR
    )
    if(NOT FW_MP3_GEN_RESULT EQUAL 0)
        message(WARNING "Failed to generate build/firework_mp3.h: ${FW_MP3_GEN_ERR}")
    else()
        message(STATUS "firework_mp3.h: embedded from res/sounds/firework/*.mp3")
    endif()
    add_custom_command(
        OUTPUT "${FW_MP3_HDR}"
        COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_firework_mp3.py" --output "${FW_MP3_HDR}"
        DEPENDS ${FW_MP3_SRCS} "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_firework_mp3.py"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Regenerating firework_mp3.h from res/sounds/firework/*.mp3"
        VERBATIM
    )
    add_custom_target(firework_mp3_header ALL
        DEPENDS "${FW_MP3_HDR}"
        SOURCES ${FW_MP3_SRCS}
    )
else()
    # mp3 源文件不存在: 占位头文件保证能编过，运行时无烟花音效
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
    message(WARNING "firework_mp3.h: PLACEHOLDER (no res/sounds/firework/*.mp3) — firework SFX silent")
endif()

# ---- Auto-generate build/insect_wing_data.h from res/textures/翅膀PNG ----
set(INSECT_WING_HDR "${CMAKE_CURRENT_BINARY_DIR}/insect_wing_data.h")
set(INSECT_WING_GEN "${CMAKE_CURRENT_SOURCE_DIR}/res/gen_insect_wings.py")
set(INSECT_WING_DIR "${CMAKE_CURRENT_SOURCE_DIR}/res/textures")
# 依赖整个目录(脚本自动扫描中文名PNG)
if(EXISTS "${INSECT_WING_DIR}")
    execute_process(
        COMMAND python "${INSECT_WING_GEN}" --output "${INSECT_WING_HDR}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        RESULT_VARIABLE INSECT_WING_GEN_RESULT
    )
    if(NOT INSECT_WING_GEN_RESULT EQUAL 0)
        message(WARNING "Failed to generate build/insect_wing_data.h")
    else()
        message(STATUS "insect_wing_data.h: embedded from res/textures/*.png")
    endif()
    # 与 fcc.jpg/firework_mp3 同理: DEPENDS 显式列出每个PNG源文件
    # 中文文件名在CMake/MSBuild中可能编码异常 → 用相对路径+WORKING_DIRECTORY
    set(INSECT_WING_PNGS
        "${INSECT_WING_DIR}/凤蝶上翅.png" "${INSECT_WING_DIR}/凤蝶下翅.png"
        "${INSECT_WING_DIR}/粉蝶上翅.png" "${INSECT_WING_DIR}/粉蝶下翅.png"
        "${INSECT_WING_DIR}/斑蝶上翅.png" "${INSECT_WING_DIR}/斑蝶下翅.png"
    )
    add_custom_command(
        OUTPUT "${INSECT_WING_HDR}"
        COMMAND python "${INSECT_WING_GEN}" --output "${INSECT_WING_HDR}"
        DEPENDS "${INSECT_WING_GEN}" ${INSECT_WING_PNGS}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Regenerating insect_wing_data.h from res/textures/翅膀PNG"
        VERBATIM
    )
    add_custom_target(insect_wing_header ALL
        DEPENDS "${INSECT_WING_HDR}"
        SOURCES "${INSECT_WING_GEN}"
    )
endif()

# ============================================================================
# 付费体系 P2/P3（docs/pay.md §8 / §4.4）：构建加密 + 防篡改
#   * paycrypt: host 工具（仅 WIN32，构建期使用，不进安装包 staging）
#   * 密钥分片还原: A=本文件 _rs_cache_ca / B=build.bat PAY_SHARD_B(经 -D 注入)
#     / C=paycrypt 内嵌 / D=src/pay/pay_stub.h kResCacheSalt4 / E=.enc 文件头
#     → 32B 主密钥；decrypt/verify/genint 均从这 5 处装配（防单点改）
#   * FCC_PAY_SEAL=OFF（默认，开发期）: src/pay 明文直编；genint --plain
#     对明文算哈希（master 取 pay_core.cpp 内嵌 rcs_k0/k1），pay_integrity
#     常量表+函数指针抽查照常生成。上线前 seal 后切 ON 走密文链路。
#   * FCC_PAY_SEAL=ON: 解密产物落 ${CMAKE_CURRENT_BINARY_DIR}/pay/（不入库）;
#     .enc 校验失败时 decrypt 输出降级产物（构建可过、运行期静默失效形态）
#   * pay_integrity.cpp 由 genint 生成: 明文/密文 SHA-256 常量表 + pay 函数
#     指针表（运行期学习基线抽查）+ 表自 HMAC(HKDF(master,"res"))
# ============================================================================
if(WIN32)
    set(_rs_cache_ca "0x24,0x46,0x12,0x07,0x99,0x35,0x4b,0x8a,0xa8,0xac,0x7d,0x34,0x3a,0xe2,0x97,0x71,0x0b,0xdd,0x39,0xa8,0x08,0xe4,0xbe,0x30,0x20,0x9f,0x5c,0x6b,0xa1,0x2c,0x5b,0xa3")
    set(PAY_SHARD_B "" CACHE STRING "pay build resource cache seed b")
    # 回退: ZERO_CHECK 增量重配置不经过 build.bat 的 -D, 但继承其进程环境变量
    if(NOT PAY_SHARD_B AND DEFINED ENV{PAY_SHARD_B})
        set(PAY_SHARD_B "$ENV{PAY_SHARD_B}" CACHE STRING "pay build resource cache seed b" FORCE)
    endif()
    if(NOT PAY_SHARD_B)
        message(FATAL_ERROR "PAY_SHARD_B is empty - build through build.bat (it injects the resource cache seed via -D)")
    endif()

    add_executable(paycrypt tools/paycrypt.cpp)
    if(MSVC)
        set_target_properties(paycrypt PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
        target_compile_options(paycrypt PRIVATE /utf-8 /W3)
    endif()
    target_link_libraries(paycrypt PRIVATE bcrypt)

    set(PAY_DEC_DIR "${CMAKE_CURRENT_BINARY_DIR}/pay")
    file(MAKE_DIRECTORY "${PAY_DEC_DIR}")
    set(PAY_STUB_H "${CMAKE_CURRENT_SOURCE_DIR}/src/pay/pay_stub.h")
    set(PAY_ENC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/pay")

    # 风主令（2026-09-13）：正式上线 github.com/baowuchen/fcc 前付费源码不加密
    # ——开发期明文直编入库（src/pay/*.cpp/.h + pay_stub.h）。
    #   FCC_PAY_SEAL=OFF（默认）: fcc 直编 src/pay 8 明文（P4 增 pay_channel.cpp，
    #     pay_channel.h 为明文薄壳头不入密文清单）；pay_integrity 常量表
    #     由 genint --plain 对明文算哈希（master 取 pay_core.cpp 内嵌 rcs_k0/k1，
    #     不依赖 secrets/ 与 .enc，任意机器可构建）。
    #   FCC_PAY_SEAL=ON（上线前 seal 流程，docs/pay.md §4.4.1）:
    #     decryptset 解密编译 + genint 密文哈希表（现链路原样保留）。
    option(FCC_PAY_SEAL "Seal pay sources via paycrypt decryptset (pre-release)" OFF)

    set(PAY_PLAIN_FILES
        src/pay/pay_core.cpp src/pay/pay_crypto.cpp src/pay/pay_ui.cpp
        src/pay/pay_core.h src/pay/pay_crypto.h src/pay/pay_state_fmt.h
        src/pay/pay_ui.h
        src/pay/pay_channel.cpp)

    if(FCC_PAY_SEAL)
        add_custom_command(
            OUTPUT "${PAY_DEC_DIR}/pay_core.cpp" "${PAY_DEC_DIR}/pay_crypto.cpp"
                   "${PAY_DEC_DIR}/pay_core.h" "${PAY_DEC_DIR}/pay_crypto.h"
                   "${PAY_DEC_DIR}/pay_state_fmt.h"
                   "${PAY_DEC_DIR}/pay_ui.cpp" "${PAY_DEC_DIR}/pay_ui.h"
                   "${PAY_DEC_DIR}/pay_channel.cpp"
            COMMAND "$<TARGET_FILE:paycrypt>" decryptset --indir "${PAY_ENC_DIR}" --outdir "${PAY_DEC_DIR}" -a "${_rs_cache_ca}" -b "${PAY_SHARD_B}" --stub "${PAY_STUB_H}"
            DEPENDS "${PAY_ENC_DIR}/pay_core.cpp.enc" "${PAY_ENC_DIR}/pay_crypto.cpp.enc"
                    "${PAY_ENC_DIR}/pay_core.h.enc" "${PAY_ENC_DIR}/pay_crypto.h.enc"
                    "${PAY_ENC_DIR}/pay_state_fmt.h.enc"
                    "${PAY_ENC_DIR}/pay_ui.cpp.enc" "${PAY_ENC_DIR}/pay_ui.h.enc"
                    "${PAY_ENC_DIR}/pay_channel.cpp.enc"
                    tools/paycrypt.cpp "${PAY_STUB_H}" paycrypt
            COMMENT "ResCache sync (pay sources)"
            VERBATIM
        )

        add_custom_command(
            OUTPUT "${PAY_DEC_DIR}/pay_integrity.cpp"
            COMMAND "$<TARGET_FILE:paycrypt>" genint --decd "${PAY_DEC_DIR}" --encd "${PAY_ENC_DIR}" -a "${_rs_cache_ca}" -b "${PAY_SHARD_B}" --stub "${PAY_STUB_H}" --out "${PAY_DEC_DIR}/pay_integrity.cpp"
            DEPENDS "${PAY_DEC_DIR}/pay_core.cpp" "${PAY_DEC_DIR}/pay_crypto.cpp"
                    "${PAY_DEC_DIR}/pay_core.h" "${PAY_DEC_DIR}/pay_crypto.h"
                    "${PAY_DEC_DIR}/pay_state_fmt.h"
                    "${PAY_DEC_DIR}/pay_ui.cpp" "${PAY_DEC_DIR}/pay_ui.h"
                    "${PAY_DEC_DIR}/pay_channel.cpp"
                    "${PAY_ENC_DIR}/pay_core.cpp.enc" "${PAY_ENC_DIR}/pay_crypto.cpp.enc"
                    "${PAY_ENC_DIR}/pay_core.h.enc" "${PAY_ENC_DIR}/pay_crypto.h.enc"
                    "${PAY_ENC_DIR}/pay_state_fmt.h.enc"
                    "${PAY_ENC_DIR}/pay_ui.cpp.enc" "${PAY_ENC_DIR}/pay_ui.h.enc"
                    "${PAY_ENC_DIR}/pay_channel.cpp.enc"
                    paycrypt
            COMMENT "ResCache table (pay integrity)"
            VERBATIM
        )
        set(PAY_FCC_SRC ${PAY_DEC_DIR}/pay_core.cpp ${PAY_DEC_DIR}/pay_crypto.cpp
                        ${PAY_DEC_DIR}/pay_ui.cpp
                        ${PAY_DEC_DIR}/pay_channel.cpp)
    else()
        add_custom_command(
            OUTPUT "${PAY_DEC_DIR}/pay_integrity.cpp"
            COMMAND "$<TARGET_FILE:paycrypt>" genint --plain --decd "${PAY_ENC_DIR}" --encd "${PAY_ENC_DIR}" --out "${PAY_DEC_DIR}/pay_integrity.cpp"
            DEPENDS ${PAY_PLAIN_FILES} tools/paycrypt.cpp "${PAY_STUB_H}" paycrypt
            COMMENT "ResCache table (pay integrity, plain-dev)"
            VERBATIM
        )
        set(PAY_FCC_SRC src/pay/pay_core.cpp src/pay/pay_crypto.cpp src/pay/pay_ui.cpp
                        src/pay/pay_channel.cpp)
    endif()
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
    # #1624: avif编解码剥离插件 — 主体保留门面(facade转发)
    src/avif_codec.cpp
    # #1624: webm编解码剥离插件 — 主体保留门面(facade/player转发)
    src/webm_facade.cpp
    src/image_save.cpp
    src/image_transform.cpp
    src/fcp_format.cpp
    src/texture_cache.cpp
    src/gif_player.cpp
    src/webp_player.cpp
    src/fcp_anim_player.cpp
    src/cursor_format.cpp
    src/cursor_player.cpp
    src/webm_player.cpp
    src/fbx_model.cpp      # #1773: FBX 解析/蒙皮/动画烘焙（ufbx）
    src/gltf_model.cpp     # #1951: glb/glTF 解析(fastgltf) → FbxSceneData
    src/gpu_scene/gpu_scene.cpp  # #1876: 通用GPU场景渲染架构 (粒子+FBX统一, 纯GPU)
    src/fbx_player.cpp     # #1773: FBX 模型查看播放器
    src/preloader.cpp
    src/image_ops.cpp
    src/image_bgm.cpp     # #8523: 图片背景音乐播放(MF+XAudio2流式循环)
    # #7817: 弱GPU自适应画质(帧率驱动特效降级)
    src/adaptive_quality.cpp
    src/renderer.cpp
    # #8986: 热重载报错独立窗口(共享TU — renderer/fcc_rpc/main_dx11两套后端构建均链接;
    # 报错源hot_reload.cpp仅DX11编译)
    src/hot_reload_error.cpp
    src/input_handler.cpp
    src/input_events.cpp
    src/mouse_sampler.cpp
    src/curve.cpp
    src/softbody.cpp
    src/softbody_render.cpp
    src/image_meta.cpp
    src/config.cpp
    src/image_list.cpp
    src/video_control_panel.cpp
    src/music_control_panel.cpp
    src/text_encoding.cpp       # #1603: 文本编码自动检测（CUE/LRC）
    src/str_convert.cpp         # #1631 Q2: 宽窄/路径编码转换全局唯一定义
    src/plugins/plugin_host.cpp
    # #1815: 远程调试 — Env全局状态单例 + 通用RPC分发 + HTTP debug-server
    src/env.cpp
    src/fcc_rpc.cpp
    src/debug_server.cpp
    src/main_dispatch.cpp       # #1815: 主线程任务分发(fbx等rpc域的主线程路由)
    src/fbx_rpc.cpp            # #1815: fbx rpc域(Lua加载/控制FBX+网格快照喂粒子)
    src/model_rpc.cpp          # #1877: model rpc域(模型浏览/单模型动画获取/单模型渲染, 指针+png双形态)
    src/overlay_rpc.cpp        # #1826: 属性线框rpc域(Lua添加/修改线框及物理参数)
    src/media_rpc.cpp          # #1863: media/VR rpc域(立体模式/视角远程驱动, 自动化验证)
    # #1626: 声浪/声场系统从 mpv 插件剥离到主体 — 不再依赖插件
    src/airwave.cpp
    src/airwave_panel.cpp
    src/system_audio_capture.cpp
    src/i18n.cpp
    src/settings_ui.cpp
    # P7 版本兼容管理（docs/pay.md §4.7）：fcc.json/.fcc.json/FCP/Lua 版本迁移链
    # （明文白名单纯迁移框架，无金额语义；纯逻辑仅依赖 nlohmann/json）
    src/compat.cpp
    src/keybind_system.cpp
    src/file_association.cpp
    src/font_registry.cpp
    src/photo_editor/editor.cpp
    src/photo_editor/editor_paint.cpp
    src/photo_editor/editor_history.cpp
    src/photo_editor/editor_save_dialog.cpp
    src/photo_editor/editor_ui.cpp
    src/color_popup.cpp
    # #1954: --gen-thumb 无头缩略图生成（资源管理器 Shell 扩展后端）
    src/thumb_gen_cli.cpp
)

if(WIN32)
    target_sources(fcc PRIVATE src/desktop_wallpaper.cpp src/screenshot_tool.cpp)
endif()

# ============================================================================
# 付费体系 P2（docs/pay.md §8 P2 / §4.4）：net_http 明文 + pay 密文解密编译
#   * net_http: WinHTTP 薄封装 — 纯传输，明文白名单（§3.1）
#   * pay_core / pay_crypto: ${PAY_DEC_DIR} 下构建期解密产物（上方 P2 块生成）；
#     pay_integrity.cpp = genint 产物（哈希常量表 + pay 函数指针表 + 表自 HMAC）
#   * bcrypt(CNG)/winhttp(传输)/advapi32(注册表) 均系统 DLL，零第三方依赖
#   * updater(P5, §4.5): 自动更新 — 明文白名单（纯下载与静默安装）；
#     version.dll 动态加载读 exe 版本号，零新增链接依赖
#   * crash_report(P6, §4.6): 崩溃捕获/报告/issue 提交/加星检测 — 明文白名单
#     （奖励落账经 pay_stub 由密文内核判定）；crypt32=DPAPI token 加密
# ============================================================================
if(WIN32)
    target_sources(fcc PRIVATE
        src/net/net_http.cpp
        src/updater.cpp
        src/crash_report.cpp
        ${PAY_FCC_SRC}
        ${PAY_DEC_DIR}/pay_integrity.cpp)
    target_include_directories(fcc PRIVATE ${PAY_DEC_DIR} src/pay)
    target_link_libraries(fcc PRIVATE bcrypt winhttp advapi32 crypt32)
endif()

# 确保 fcc 编译前 fcc_jpg.h / fcc_metadata.h / firework_mp3.h 已重新生成
if(TARGET fcc_jpg_header)
    add_dependencies(fcc fcc_jpg_header)
endif()
if(TARGET fcc_metadata_header)
    add_dependencies(fcc fcc_metadata_header)
endif()
if(TARGET firework_mp3_header)
    add_dependencies(fcc firework_mp3_header)
endif()
if(TARGET insect_wing_header)
    add_dependencies(fcc insect_wing_header)
endif()

# MSVC: WIN32子系统需要WinMain入口，但代码用main()
# 设置入口点为mainCRTStartup
if(MSVC)
    set_target_properties(fcc PROPERTIES LINK_FLAGS "/ENTRY:mainCRTStartup /STACK:8388608")
endif()

# ============================================================================
# #1923: map.hash — fcc.map 的 SHA-256 前 8 字节 hex16 指纹文件
# (scripts/gen_map_hash.cmake 生成)。链接后产出于 exe 旁；installer 打包
# 安装它(map 本体留构建机)；崩溃报告(crashrep)读它记录 map_hash 行 →
# 符号化端据此确定所用 fcc.map 与崩溃实例是同一次链接产物。
# stamp 模式(#1764): DEPENDS fcc → 重链接才重算, 增量构建零开销。
# MinGW 无 /MAP(无 fcc.map) → 脚本写空指纹文件, 语义=无 map 可校验。
# ============================================================================
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/map.hash.stamp"
    COMMAND ${CMAKE_COMMAND} -DFCC_EXE=$<TARGET_FILE:fcc>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/scripts/gen_map_hash.cmake
    COMMAND ${CMAKE_COMMAND} -E touch
            "${CMAKE_CURRENT_BINARY_DIR}/map.hash.stamp"
    DEPENDS fcc
    COMMENT "Generating map.hash (fcc.map fingerprint for crash symbolization)"
    VERBATIM
)
add_custom_target(fcc_map_hash ALL
    DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/map.hash.stamp")

# ============================================================================
# 运行期资产: 生成所有cache (shader + atlas + perlin + mesh) (#7658删除worley)
# #1631 B4: 增量重建 — HLSL(FNV-1a内容寻址)/GL(SHA-1源码+驱动指纹)/
# atlas(MAGIC+VERSION+布局)/perlin(FCPL v1)/mesh(FCMS v3) 全部自带失效校验，
# 命中即跳过重编，源码变更按内容精确失效。不再 rm -rf .cache 全量重建。
# #1632: shader 源码外部化 — 仅安装 staging 复制 res/shaders → 安装布局
# shaders/ (运行期加载+热重载)。
# #1778(风主指示"只有安装文件才复制"): 开发树**零复制** — exe 旁不再复制
# shaders/res, 运行期直读项目根 res/: shader_manager locateRoot 项目
# res/shaders 优先候选(#1784: 鱼群已全程序化, 无外部素材回退候选)。
# cache 预热步骤保留(源码同样直读项目res)。
# #1764: 由 TARGET POST_BUILD 改为 OUTPUT stamp + DEPENDS(fcc + shader源) 的
# custom_target — MSBuild 命令行构建中 PostBuildEvent/POST_BUILD 每次必跑
# (即使零变更也会重跑 cache 生成); stamp 形式可被增量判定,
# fcc.exe 与 shaders 均未变时整步跳过。fcc 变更(重链接)后仍自动刷新。
if(FCC_USE_DX11 AND WIN32)
    # #1771: CONFIGURE_DEPENDS — 新增/删除 shader 文件时构建期自动重跑
    # configure 重展开 GLOB。R20 新增 cs_defrag.glsl 后因无此项, GLOB 清单
    # 冻结在旧 configure 结果 → installer staging 逐文件复制漏掉新文件 →
    # 安装目录缺 shader → 运行期 strlen(nullptr) 崩溃(0xC0000005)。
    file(GLOB_RECURSE FCC_RUNTIME_SHADER_FILES CONFIGURE_DEPENDS
         "${CMAKE_CURRENT_SOURCE_DIR}/res/shaders/*")
    # #1784(鱼群重构): 鱼群FBX素材GLOB DEPENDS块删除 — 鱼mesh/皮肤已全程序化
    # (fish_mesh_data.h头文件+generateFishSkinVariant), 无外部素材依赖。
    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/fcc_runtime_cache.stamp"
        # #1708: gen-shader-cache 容错 — cache是预热产物(运行期会按需现场编
        # 译), 与其他构建/实例并发时GPU/GL上下文资源竞争可致其偶发崩溃退2;
        # 失败不应阻塞构建(fcc.exe/插件已链接完成), 真实错误仍打印到stderr可诊断。
        # #8319: 不得用 cmd /c "... & exit /b 0" 包装 — 引号嵌套易碎(#1708曾改
        # 用 %env% 传参规避), 而 MSBuild CustomBuild 会把 %XX 按URL转义解码
        # ("%FCC_CACHE_DIR%" 的 %FC → 字节0xFC 'ü' → "'üC_CACHE_DIR%' 不是内
        # 部或外部命令")。cmake -P 包装同时避开 cmd 引号与 % 两层坑。
        COMMAND ${CMAKE_COMMAND}
                -DFCC_EXE=$<TARGET_FILE:fcc>
                -DFCC_CACHE_DIR=$<TARGET_FILE_DIR:fcc>/.cache/shader_cache
                -P ${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_gen_shader_cache.cmake
        COMMAND ${CMAKE_COMMAND} -E touch
                "${CMAKE_CURRENT_BINARY_DIR}/fcc_runtime_cache.stamp"
        DEPENDS fcc ${FCC_RUNTIME_SHADER_FILES}
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:fcc>"
        # ASCII-only comment (#1591): MSBuild pipes child stdout as raw bytes;
        # localized text breaks when the console code page is not UTF-8.
        COMMENT "Ensure .cache (shader/atlas/perlin/mesh, incremental, sources from project res/)..."
        VERBATIM
    )
    # ALL: 默认构建流程(build.bat)包含; install 模式单遍只建 installer 依赖
    # 闭包, staging 自带 shader 收集, 安装后运行期按需生成 cache, 无需此步。
    add_custom_target(fcc_runtime_cache ALL
        DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/fcc_runtime_cache.stamp")
endif()

# backward.cpp: MinGW 用，MSVC 用自己的 SEH 处理
if(NOT MSVC)
    target_sources(fcc PRIVATE src/backward.cpp)
endif()

if(FCC_USE_DX11 AND WIN32)
    target_sources(fcc PRIVATE src/main_dx11.cpp src/render_backend_dx11.cpp src/dx11_context.cpp src/dx11_ripples.cpp src/dx11_sway.cpp src/dx11_ornament.cpp src/fx_curve_mask.cpp src/sway_recog_gpu.cpp src/log.cpp src/gl_helpers.cpp src/gl_shader_cache.cpp src/shader_manager.cpp src/hot_reload.cpp src/softbody_gpu_dx11.cpp src/particle_dx_interop.cpp src/self_installer.cpp)
else()
    target_sources(fcc PRIVATE src/main.cpp src/log.cpp src/render_backend_opengl.cpp src/gl_helpers.cpp src/gl_shader_cache.cpp src/shader_manager.cpp)
endif()

# ---- 粒子系统 + 程序化贴图系统 ----
target_sources(fcc PRIVATE
    src/particle/procedural_textures.cpp
    src/particle/procedural_textures2.cpp
    src/particle/procedural_textures3.cpp
    src/particle/procedural_textures4.cpp
    src/particle/procedural_textures5.cpp
    src/particle/particle_system.cpp
    src/particle/particle_system_opengl.cpp
    src/particle/particle_textures.cpp
    src/particle/particle_ui.cpp
    src/particle/particle_mesh.cpp
    src/particle/particle_collision.cpp
    src/particle/firework_sfx.cpp
    src/particle/insect_config.cpp
    src/particle/particle_registry.cpp  # #1815: 动态变体注册表+particle rpc域
    src/particle/m2p_cache.cpp  # #1873(风主#8774): model_to_particle磁盘缓存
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
# Clipper2: 多边形布尔运算 (#1702 线框合并/去重)
target_link_libraries(fcc PRIVATE clipper2)
# AnimatedGIF: GIF 动画解码/播放
target_link_libraries(fcc PRIVATE animated_gif)
# ufbx: FBX 解析（网格/蒙皮/骨骼动画, #1773）
target_link_libraries(fcc PRIVATE ufbx)
# fastgltf: glb/glTF 解析（#1951）; 缺失时降级（gltf_model.cpp 编译 stub）
if(TARGET fastgltf)
    target_link_libraries(fcc PRIVATE fastgltf)
    target_compile_definitions(fcc PRIVATE FCC_HAS_FASTGLTF=1)
endif()
# libwebp: WebP 解码/编码
target_link_libraries(fcc PRIVATE webp webpdecoder webputils webpencode sharpyuv webpdemux libwebpmux)
# libavif: AVIF 解码/编码 — #1624 已整体剥离进 fcc_webm_plugin.dll
# (avif_static = avif+aom 静态合并库, ~9MB; 主体断链, 仅插件链接)
# libwebm: WebM(Matroska) 容器 muxer/demuxer — #1624: 仅webm插件链接(主体不链)
# libopus: WebM A_OPUS 音轨编码 (#1567) — #1624: 仅webm插件链接
# 始终链接 GLFW — DX11 模式需要隐藏 OpenGL 上下文用于粒子系统渲染
target_link_libraries(fcc PRIVATE glfw)

if(FCC_COMPILE_DEFS)
    target_compile_definitions(fcc PRIVATE ${FCC_COMPILE_DEFS})
endif()

# ============================================================================
# Windows 系统库
# ============================================================================
if(WIN32)
    target_link_libraries(fcc PRIVATE gdi32 user32 psapi comdlg32 windowscodecs ole32 winmm)

    if(NOT MSVC)
        target_link_libraries(fcc PRIVATE dbghelp)
        target_link_options(fcc PRIVATE -mwindows)
    endif()

    if(FCC_USE_DX11)
        target_link_libraries(fcc PRIVATE d3d11 dxgi dcomp d3dcompiler ole32 oleaut32 shlwapi shell32)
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
# fcc_cli: 命令行代理（CONSOLE 子系统）
#   与 fcc.exe 同目录，将命令行参数传递给 fcc.exe，
#   通过管道捕获 stdout/stderr 并转发到控制台。
# ============================================================================
add_executable(fcc_cli src/fcc_cli.cpp)
if(MSVC)
    set_target_properties(fcc_cli PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
    target_compile_options(fcc_cli PRIVATE /utf-8 /W1 /O2)
endif()

# ============================================================================
# FccThumb.dll: Windows 资源管理器缩略图 Shell 扩展 (#1954)
#   IThumbnailProvider COM 组件 — 读 <dir>\.fcc_cache 缩略图缓存, miss 时
#   派生同目录 fcc.exe --gen-thumb 无头生成。仅依赖系统库（WIC/COM）,
#   静态 CRT, 保持 explorer 进程内零第三方依赖。
# ============================================================================
if(WIN32)
    add_library(FccThumb SHARED
        src/shellext/fcc_thumb_ext.cpp
        src/shellext/fcc_thumb_ext.def)
    if(MSVC)
        set_target_properties(FccThumb PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
        target_compile_options(FccThumb PRIVATE /utf-8 /W3 /O2)
    endif()
    target_link_libraries(FccThumb PRIVATE
        ole32 oleaut32 user32 gdi32 advapi32 shell32 shlwapi)
endif()

# ============================================================================
# Plugin DLLs (fcc_mpv_plugin.dll)
# Main exe does NOT link libmpv directly — it loads the plugin at runtime.
# ============================================================================
include(src/plugins/plugin_cmake.cmake)

# ============================================================================
# Standalone Installer EXE (#1637 自安装单文件)
#   cmake --build . --target installer  或  build.bat install
# ============================================================================
# 新方式(#1637): fcc.exe 本身即安装程序 — 先把全部需安装文件收集到
# staging 目录(等价已安装布局), 再执行 staging\fcc.exe --installer 生成
# 单文件 fcc-setup-{ver}-x64.exe(文件不压缩附加尾部+文件表)。见
# src/self_installer.cpp。
# 旧独立安装器(installer/fcc_installer.cpp, GDI+向导)已删除 — 功能由
# fcc.exe 内置向导(src/self_installer_gui.inc)完全替代。
# 卸载器(src/fcc_uninstaller.cpp, ~100KB)仍独立构建: staging\uninstall.exe
# 随 --installer 打包, 安装向导提取后注册控制面板卸载项。
# ============================================================================
# Installer targets are ALWAYS defined (#8301): custom targets cost nothing
# unless built, so there is no need to gate them behind a configure-time cache
# flag. Gating via -DFCC_BUILD_INSTALLER=ON/OFF forced a FULL reconfigure
# (incl. libwebp SIMD try_compile detection) on every build<->install switch
# even though libwebp has zero dependency on installer mode. Packing now
# happens only via: cmake --build . --target installer
string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$" _iv "${FCC_VERSION}")
    set(FCC_VERSION_MAJOR ${CMAKE_MATCH_1})
    set(FCC_VERSION_MINOR ${CMAKE_MATCH_2})
    set(FCC_VERSION_BUILD ${CMAKE_MATCH_3})
    if(NOT FCC_VERSION_MAJOR)
        set(FCC_VERSION_MAJOR 1)
        set(FCC_VERSION_MINOR 0)
        set(FCC_VERSION_BUILD 0)
    endif()

    set(INSTALLER_STAGING_DIR "${CMAKE_CURRENT_BINARY_DIR}/installer_staging")
    set(INSTALLER_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}")

    # 1. Collect all files into staging directory (= 已安装布局)
    # #1797(+#1771教训根治): shader staging 复制从"configure期GLOB逐文件清单"改为
    # build期目录镜像(remove+copy_directory)。旧法GLOB在configure期展开固化,
    # 新增文件/子目录(如common/)未触发reconfigure时清单冻结 → staging漏拷 →
    # 安装版缺shader运行期崩溃(CONFIGURE_DEPENDS在VS generator上实测检测不可靠)。
    # GLOB仍保留 → 仅用于 DEPENDS 增量触发(修改现有shader必重收集; 纯新增文件
    # 且不改任何现有文件的场景依赖reconfigure, 实践中同批变更必涉旧文件)。
    # remove+copy_directory = 精确镜像: 漏拷与staging残留(已删shader)一并根治。
    file(GLOB_RECURSE FCC_INSTALLER_SHADERS
         RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/res/shaders"
         "${CMAKE_CURRENT_SOURCE_DIR}/res/shaders/*")
    list(SORT FCC_INSTALLER_SHADERS)
    set(INSTALLER_SHADER_COMMANDS
        COMMAND ${CMAKE_COMMAND} -E remove_directory "${INSTALLER_STAGING_DIR}/shaders"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_CURRENT_SOURCE_DIR}/res/shaders"
                "${INSTALLER_STAGING_DIR}/shaders")
    set(FCC_INSTALLER_SHADER_FILES "")   # 绝对路径列表 → staging DEPENDS
    foreach(_sh IN LISTS FCC_INSTALLER_SHADERS)
        list(APPEND FCC_INSTALLER_SHADER_FILES
             "${CMAKE_CURRENT_SOURCE_DIR}/res/shaders/${_sh}")
    endforeach()
    # #1797 A2: i18n 翻译外置 res/i18n/*.json — staging 目录镜像(同 shaders
    # remove+copy_directory 方式, 根治漏拷与残留); 运行期 exe 定位 <exe>\i18n
    file(GLOB_RECURSE FCC_INSTALLER_I18N
         RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/res/i18n"
         "${CMAKE_CURRENT_SOURCE_DIR}/res/i18n/*")
    list(SORT FCC_INSTALLER_I18N)
    set(INSTALLER_I18N_COMMANDS
        COMMAND ${CMAKE_COMMAND} -E remove_directory "${INSTALLER_STAGING_DIR}/i18n"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_CURRENT_SOURCE_DIR}/res/i18n"
                "${INSTALLER_STAGING_DIR}/i18n")
    set(FCC_INSTALLER_I18N_FILES "")     # 绝对路径列表 → staging DEPENDS
    foreach(_ij IN LISTS FCC_INSTALLER_I18N)
        list(APPEND FCC_INSTALLER_I18N_FILES
             "${CMAKE_CURRENT_SOURCE_DIR}/res/i18n/${_ij}")
    endforeach()
    # #1822: lua脚本staging依赖跟踪 — 旧DEPENDS只列目标+shader+i18n, lua修改
    # 不触发staging重收集(风主#8445实测"安装后报纸毫无变化": staging陈旧12:21
    # 的旧lua被打包安装); 与shader/i18n同构补文件级DEPENDS
    set(FCC_INSTALLER_LUA_FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/lua/explorer.lua"
        "${CMAKE_CURRENT_SOURCE_DIR}/lua/lrc_download.lua"
        "${CMAKE_CURRENT_SOURCE_DIR}/lua/particle-papers.lua")
    # #1916(风主#8833): 扩展包不再纳入安装器 — 旧#1873R8镜像逻辑已移除,
    # 安装包不带extensions目录(扩展仅随开发构建build\Release本体部署)。
    add_custom_command(
        OUTPUT "${INSTALLER_STAGING_DIR}/fcc.exe.stamp"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${INSTALLER_STAGING_DIR}/plugins"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${INSTALLER_STAGING_DIR}/lua"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${INSTALLER_STAGING_DIR}/shaders"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${INSTALLER_STAGING_DIR}/i18n"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:fcc>" "${INSTALLER_STAGING_DIR}/fcc.exe"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:fcc_cli>" "${INSTALLER_STAGING_DIR}/fcc_cli.exe"
        # #1954: 资源管理器缩略图 Shell 扩展（随安装分发, installThread 注册）
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:FccThumb>" "${INSTALLER_STAGING_DIR}/FccThumb.dll"
        # #1923: map.hash(fcc.map 指纹)随安装包分发 — 崩溃报告读取它记录
        # map_hash 行, 符号化端据此确定 MAP 正确(map 本体不进包)。
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE_DIR:fcc>/map.hash" "${INSTALLER_STAGING_DIR}/map.hash"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/res/fcc.ico" "${INSTALLER_STAGING_DIR}/fcc.ico"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" "${INSTALLER_STAGING_DIR}/LICENSE"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:fcc_mpv_plugin>" "${INSTALLER_STAGING_DIR}/plugins/fcc_mpv_plugin.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:fcc_webm_plugin>" "${INSTALLER_STAGING_DIR}/plugins/fcc_webm_plugin.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/3rd/mpv/dll/libmpv-2.dll" "${INSTALLER_STAGING_DIR}/plugins/libmpv-2.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:fcc_lua_plugin>" "${INSTALLER_STAGING_DIR}/plugins/fcc_lua_plugin.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/lua/explorer.lua" "${INSTALLER_STAGING_DIR}/lua/explorer.lua"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/lua/lrc_download.lua" "${INSTALLER_STAGING_DIR}/lua/lrc_download.lua"
        # #1815: 纸片粒子类别重构(10变体, 面板联动+程序化贴图+每变体Shader参数)
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/lua/particle-papers.lua" "${INSTALLER_STAGING_DIR}/lua/particle-papers.lua"
        ${INSTALLER_SHADER_COMMANDS}
        ${INSTALLER_I18N_COMMANDS}
        COMMAND ${CMAKE_COMMAND} -E touch "${INSTALLER_STAGING_DIR}/fcc.exe.stamp"
        DEPENDS fcc fcc_cli FccThumb fcc_mpv_plugin fcc_lua_plugin fcc_webm_plugin
        DEPENDS fcc_map_hash
        DEPENDS ${FCC_INSTALLER_SHADER_FILES}
        DEPENDS ${FCC_INSTALLER_I18N_FILES}
        DEPENDS ${FCC_INSTALLER_LUA_FILES}
        COMMENT "Collecting files for installer staging"
        VERBATIM
    )

    # 2. Build minimal uninstaller (~100KB, icon+version embedded, no file
    #    resources) → staging\uninstall.exe (--installer 打包时一并收集)
    add_custom_command(
        OUTPUT "${INSTALLER_STAGING_DIR}/uninstall.exe"
        COMMAND ${CMAKE_COMMAND}
            -DFCC_APP_ICON_SRC=${CMAKE_CURRENT_SOURCE_DIR}/src/fcc_app_icon.rc.in
            -DFCC_UNINST_RC=${CMAKE_CURRENT_BINARY_DIR}/fcc_uninst_icon.rc
            -DFCC_VERSION=${FCC_VERSION}
            -DFCC_VERSION_RC=${FCC_VERSION_RC}
            -DFCC_SRC_ROOT=${CMAKE_CURRENT_SOURCE_DIR}
            -DFCC_RC=${CMAKE_RC_COMPILER}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/src/gen_icon_rc.cmake
        COMMAND "${CMAKE_C_COMPILER}"
            /nologo /O2 /MT /W3 /utf-8 /D_CRT_SECURE_NO_WARNINGS /D_UNICODE /DUNICODE
            /DFCC_APP_VERSION=L\"${FCC_VERSION_MAJOR}.${FCC_VERSION_MINOR}.${FCC_VERSION_BUILD}\"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/fcc_uninstaller.cpp"
            "${CMAKE_CURRENT_BINARY_DIR}/fcc_uninst_icon.res"
            /link /out:"${INSTALLER_STAGING_DIR}/uninstall.exe"
            /SUBSYSTEM:WINDOWS
            user32.lib shell32.lib ole32.lib advapi32.lib
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/fcc_uninstaller.cpp"
        COMMENT "Building uninstaller EXE"
        VERBATIM
    )

    # 3. Generate single-file installer: staging\fcc.exe --installer <output>
    set(INSTALLER_FILE_NAME "fcc-setup-${FCC_VERSION_MAJOR}.${FCC_VERSION_MINOR}.${FCC_VERSION_BUILD}-x64.exe")
    set(INSTALLER_OUTPUT_FILE "${INSTALLER_OUTPUT_DIR}/${INSTALLER_FILE_NAME}")
    add_custom_target(installer
        DEPENDS "${INSTALLER_STAGING_DIR}/fcc.exe.stamp"
        DEPENDS "${INSTALLER_STAGING_DIR}/uninstall.exe"
        COMMAND "${INSTALLER_STAGING_DIR}/fcc.exe"
                --installer "${INSTALLER_OUTPUT_FILE}"
        COMMENT "Generating self-contained installer: ${INSTALLER_FILE_NAME}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
        VERBATIM
    )
    # #1764: 默认构建(ALL_BUILD)排除打包步骤 — add_custom_target 默认进 ALL,
    # 曾致每次普通 build.bat 都重跑 133MB 打包; 仅 build.bat install 的
    # "cmake --build --target installer" 显式触发。注: 本机 CMake 4.3.3 的
    # add_custom_target 不识别 EXCLUDE_FROM_ALL 关键字(词元会泄漏进生成的
    # .rule 命令 → MSB8066), 故用 set_property 属性形式。
    set_property(TARGET installer PROPERTY EXCLUDE_FROM_ALL TRUE)

    message(STATUS "Installer target: cmake --build . --target installer → ${INSTALLER_FILE_NAME}")

