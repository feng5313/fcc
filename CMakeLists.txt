# #2913 序4: 3.15 → 3.16 —— target_precompile_headers 自 3.16 引入。
# (docs/refine1.md §2-4 提到「两处 :1 与 :318」，实测项目内只有本处一条命令，
#  :318 是注释行；第三方子模块自带的 minimum_required 不受影响。)
cmake_minimum_required(VERSION 3.16)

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
# 版本号自动递增：从 build/VERSION 文件读取版本，递增编译号，写回
# 格式: major.minor.build (如 1.3.31)
# 规则: 每次编译 build+1，build 达到 99 时归 1 并 minor+1
# build/VERSION 不存在时: 从 git tag 取最新 d.dd.dd 版本号写入 seed，
# 经统一递增逻辑 +1 后使用（即首次构建 = 最新 tag + 1）
# (#2281: 2026-10-20 L1-revert 1.33.55)
# ============================================================================
# NOTE(#2366): message() 文案必须保持纯 ASCII！MSBuild ZERO_CHECK 管道转发
# cmake re-run 输出时按 GBK(936) 解码 UTF-8 中文(乱码+吞换行)，该转码无法
# 配置；ASCII 在任何代码页/管道组合下无损 — 延续 #1656 构建输出 ASCII-safe 路线。
# ============================================================================
# (#2579) 版本文件从裸 "VERSION" 改名 "fcc_build_version.txt": /I 含 build
# 目录, nlohmann/json.hpp 的 __has_include(<version>) 会命中 build/VERSION
# (NTFS 大小写不敏感) → STL <version> 头被顶掉 → "0.35.3" 文本当 C++ 解析
# → C2059 语法错误, 全部含 json 的 TU 重编即炸。旧文件迁移保版本号不跳变。
set(FCC_VERSION_FILE "${CMAKE_CURRENT_SOURCE_DIR}/build/fcc_build_version.txt")
if(NOT EXISTS "${FCC_VERSION_FILE}")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/build/VERSION")
        file(READ "${CMAKE_CURRENT_SOURCE_DIR}/build/VERSION" _legacy_ver)
        string(STRIP "${_legacy_ver}" _legacy_ver)
        if(_legacy_ver MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
            file(WRITE "${FCC_VERSION_FILE}" "${_legacy_ver}\n")
            message(STATUS "Version: migrated legacy build/VERSION -> fcc_build_version.txt (${_legacy_ver})")
        endif()
        file(REMOVE "${CMAKE_CURRENT_SOURCE_DIR}/build/VERSION")
    endif()
endif()
if(NOT EXISTS "${FCC_VERSION_FILE}")
    # 首次构建或 build 目录被清理: 用 git tag 最新 d.d.d 版本号初始化 seed
    execute_process(
        COMMAND git tag --sort=-v:refname
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _git_tags
        ERROR_QUIET
    )
    string(REPLACE "\n" ";" _tag_list "${_git_tags}")
    foreach(_tag IN LISTS _tag_list)
        string(STRIP "${_tag}" _tag)
        if(_tag MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
            file(WRITE "${FCC_VERSION_FILE}" "${_tag}\n")
            message(STATUS "Version: seeded build/fcc_build_version.txt from git tag ${_tag}")
            break()
        endif()
    endforeach()
endif()
if(EXISTS "${FCC_VERSION_FILE}")
    file(READ "${FCC_VERSION_FILE}" _ver_raw)
    string(STRIP "${_ver_raw}" _ver_raw)
    string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$" _ver_match "${_ver_raw}")
    if(_ver_match)
        set(_ver_raw_major "${CMAKE_MATCH_1}")
        set(_ver_raw_minor "${CMAKE_MATCH_2}")
        set(_ver_raw_build "${CMAKE_MATCH_3}")
        # 去前导零：文件中 build 段为 3 位零填充（如 "066"），防 math() 八进制歧义
        # （REGEX REPLACE 会覆写 CMAKE_MATCH_*，须先转存再替换）
        string(REGEX REPLACE "^0+([0-9])" "\\1" _ver_major "${_ver_raw_major}")
        string(REGEX REPLACE "^0+([0-9])" "\\1" _ver_minor "${_ver_raw_minor}")
        string(REGEX REPLACE "^0+([0-9])" "\\1" _ver_build "${_ver_raw_build}")
        math(EXPR _ver_new_build "${_ver_build} + 1")
        if(_ver_new_build GREATER 999)
            set(_ver_new_build 1)
            math(EXPR _ver_minor "${_ver_minor} + 1")
        endif()
        # build 段固定 3 位零填充（001..999）：版本串/文件名字典序 = 数值序
        if(_ver_new_build LESS 10)
            set(_ver_build_3 "00${_ver_new_build}")
        elseif(_ver_new_build LESS 100)
            set(_ver_build_3 "0${_ver_new_build}")
        else()
            set(_ver_build_3 "${_ver_new_build}")
        endif()
        set(FCC_VERSION "${_ver_major}.${_ver_minor}.${_ver_build_3}")
        file(WRITE "${FCC_VERSION_FILE}" "${FCC_VERSION}\n")
        message(STATUS "Version: ${_ver_major}.${_ver_minor}.${_ver_build} -> ${FCC_VERSION}")
    else()
        set(FCC_VERSION "1.3.031")
        message(WARNING "Cannot parse build/VERSION file, using default ${FCC_VERSION}")
    endif()
else()
    set(FCC_VERSION "1.3.031")
    message(WARNING "build/VERSION missing and no usable git tag, using default ${FCC_VERSION}")
endif()

# 可复现构建 (#3319 refine3 项22h): SOURCE_DATE_EPOCH 设定 → UTC 日期/时间串
# 替代 __DATE__/__TIME__ (未设定=空串, 运行时回退 __DATE__/__TIME__)
set(FCC_BUILD_DATE_STR "")
set(FCC_BUILD_TIME_STR "")
if(DEFINED ENV{SOURCE_DATE_EPOCH})
    set(_sde $ENV{SOURCE_DATE_EPOCH})
    math(EXPR _days "${_sde} / 86400")
    math(EXPR _secs "${_sde} % 86400")
    math(EXPR _hh "${_secs} / 3600")
    math(EXPR _mm "(${_secs} % 3600) / 60")
    math(EXPR _ss "${_secs} % 60")
    # civil_from_days (Hinnant, epoch>=0)
    math(EXPR _z "${_days} + 719468")
    math(EXPR _era "${_z} / 146097")
    math(EXPR _doe "${_z} - ${_era} * 146097")
    math(EXPR _yoe "${_doe} / 365")
    math(EXPR _yoe2 "${_yoe} - ${_yoe} / 4 + ${_yoe} / 100 - ${_yoe} / 400")
    math(EXPR _year "${_yoe2} + ${_era} * 400")
    math(EXPR _doy "${_doe} - (365 * ${_yoe2} + ${_yoe2} / 4 - ${_yoe2} / 100 + ${_yoe2} / 400)")
    math(EXPR _mp "${(_doy * 5 + 3) / 153}")
    math(EXPR _day "${_doy} - (153 * ${_mp} + 2) / 5 + 1")
    math(EXPR _month "${_mp} + 3 - 12 * (${_mp} / 10)")
    set(_months "Jan Feb Mar Apr May Jun Jul Aug Sep Oct Nov Dec")
    math(EXPR _li "${_month} - 1")
    list(GET _months ${_li} _mon)
    set(FCC_BUILD_DATE_STR "${_mon} ${_day} ${_year}")
    if(_hh LESS 10)
        set(_hh "0${_hh}")
    endif()
    if(_mm LESS 10)
        set(_mm "0${_mm}")
    endif()
    if(_ss LESS 10)
        set(_ss "0${_ss}")
    endif()
    set(FCC_BUILD_TIME_STR "${_hh}:${_mm}:${_ss}")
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
    set(_rc_a "${CMAKE_MATCH_1}")
    set(_rc_b "${CMAKE_MATCH_2}")
    set(_rc_c "${CMAKE_MATCH_3}")
    # rc.exe 按 C 常量解析数值字段：前导零会被当八进制（"067"=55），须去零
    string(REGEX REPLACE "^0+([0-9])" "\\1" _rc_major "${_rc_a}")
    string(REGEX REPLACE "^0+([0-9])" "\\1" _rc_minor "${_rc_b}")
    string(REGEX REPLACE "^0+([0-9])" "\\1" _rc_build "${_rc_c}")
    set(FCC_VERSION_RC "${_rc_major},${_rc_minor},${_rc_build},0")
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
    message(STATUS "Compiler: MSVC ${MSVC_VERSION}")
    # MSVC 特有设置
    # #2913 序3(docs/refine1.md §2-3): /W1 → /W3。目录级 flag 会被此后每个
    # add_subdirectory/add_library 目标继承，第三方与工具目标在文件末尾用
    # fcc_pin_warning_level() 统一钉回各自级别（避免 /W3+/W1 叠加 D9025）。
    add_compile_options(/utf-8 /W3 /bigobj /Zc:__cplusplus /MP /EHa)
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
    # #1637: Release 生成 MAP 文件（无PDB时用RVA定位静态函数，诊断崩溃用）。
    # #2230: /MAP 移至 fcc/fcc_cli 的 target_link_options（见 target 定义处，
    # 中间路径+链接成功后落位方案）— 此前目录级 /MAP 直写 exe 旁 map：
    # MSVC 链接器先写 map 后写 exe，exe 被运行中实例锁定时 LNK1168 失败、
    # 但 map 已被新内容覆盖 → 旧 exe 配新 map = exe↔map 指纹失配。
    # 其余 target 的 map 无符号化消费者，不再生成。
    add_link_options("$<$<CONFIG:Release>:/DEBUG:NONE>")
    # 静态链接 CRT (/MT) — 不依赖 vcruntime/msvcp DLL
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
    # stb_image 的 DEFLATE/PNG 解码器在栈上有固定大小缓冲区，
    # MSVC /GS 安全cookie在某些解码路径中误报栈损坏。
    # 对包含 stb 实现的源文件禁用 /GS。
    set_source_files_properties(src/image_decoder.cpp PROPERTIES COMPILE_FLAGS "/GS-")
    # stb_vorbis 同理 (#2077 audio域)
    set_source_files_properties(src/sfx_file.cpp PROPERTIES COMPILE_FLAGS "/GS-")
    # /GS- 源文件与 PCH(/GS) 编译选项不一致 → C4652; 这两个 TU 跳过 PCH
    # (均显式包含自身依赖, 不依赖强制包含)。
    set_source_files_properties(src/image_decoder.cpp src/sfx_file.cpp
        PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
else()
    message(STATUS "Compiler: MinGW/GCC")
    # Add debug symbols for backward crash reporting
    set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "${CMAKE_CXX_FLAGS_RELWITHDEBINFO} -g -O2")
    set(CMAKE_C_FLAGS_RELWITHDEBINFO "${CMAKE_C_FLAGS_RELWITHDEBINFO} -g -O2")
endif()

# ============================================================================
# #2913 序3(docs/refine1.md §2-3): 警告级别钉回工具
# ----------------------------------------------------------------------------
# 目录级 add_compile_options(/W3) 在目标创建时固化进其 COMPILE_OPTIONS；此后
# target_compile_options(/W1) 只是追加，cl 命令行同时出现 /W3+/W1 → 实测每个
# TU 输出一行 "cl: 命令行 warning D9025: 正在重写/W3(用/W1)"，污染第三方输出。
# 本函数直接改写目标 COMPILE_OPTIONS：剔除继承的 /Wn 后钉入唯一级别，零覆盖冲突。
# ============================================================================
function(fcc_pin_warning_level _level)
    if(NOT MSVC)
        return()
    endif()
    foreach(_targ ${ARGN})
        if(NOT TARGET ${_targ})
            continue()
        endif()
        get_target_property(_opts ${_targ} COMPILE_OPTIONS)
        if(NOT _opts)
            set(_opts "")
        endif()
        list(REMOVE_ITEM _opts "/W1" "/W2" "/W3" "/W4")
        list(APPEND _opts "${_level}")
        set_target_properties(${_targ} PROPERTIES COMPILE_OPTIONS "${_opts}")
    endforeach()
endfunction()

# DX11唯一后端(#10086 GL链清除) — FCC_USE_DX11宏恒定义(共享代码#ifdef
# 消费); 旧GL构建分支/GLFW依赖已随GL源文件一并移除
set(FCC_USE_DX11 ON)

# ============================================================================
# #2913 序5(docs/refine1.md §2-5): UNITY_BUILD 试跑开关（默认 OFF）
# ----------------------------------------------------------------------------
# unity 把多个 TU 拼成批文件（CMAKE_UNITY_BUILD_BATCH_SIZE，默认 8），削减前端
# 重复解析。收益必须与 PCH 分开计量：PCH(序4)已开启，unity 的增量以
# 「PCH 轮 vs PCH+unity 轮」全量时长对比（实测数据见 commit message）。
# CMAKE_UNITY_BUILD 必须在任何 add_subdirectory/add_library 之前设置 —— 它只
# 初始化此后新建目标的 UNITY_BUILD 属性。
# 环境变量覆盖沿用 #2221 FCC_GITHUB 惯例（ZERO_CHECK 增量重配置继承进程环境，
# 无需绕过 build.bat 直接调 cmake -D）。
# ============================================================================
if(DEFINED ENV{FCC_UNITY_BUILD})
    # cmd `set X=ON && ...` 会把尾随空格带进环境变量 → CMake boolish 解析
    # "ON " 不成立，必须 STRIP+TOUPPER 后再写缓存（实测踩坑）。
    set(_fcc_ub "$ENV{FCC_UNITY_BUILD}")
    string(STRIP "${_fcc_ub}" _fcc_ub)
    string(TOUPPER "${_fcc_ub}" _fcc_ub)
    set(FCC_UNITY_BUILD "${_fcc_ub}" CACHE BOOL "Unity build (docs/refine1.md §2-5)" FORCE)
else()
    option(FCC_UNITY_BUILD "Unity build: batch TUs into unity blobs (docs/refine1.md §2-5)" OFF)
endif()
if(DEFINED ENV{FCC_UNITY_BUILD_FCC})
    set(_fcc_ubf "$ENV{FCC_UNITY_BUILD_FCC}")
    string(STRIP "${_fcc_ubf}" _fcc_ubf)
    string(TOUPPER "${_fcc_ubf}" _fcc_ubf)
    set(FCC_UNITY_BUILD_FCC "${_fcc_ubf}" CACHE BOOL "fcc 目标参与 unity(逐文件排除替代目标级排除)" FORCE)
else()
    option(FCC_UNITY_BUILD_FCC "仅 fcc 参与 unity(其余第三方/工具目标排除；实测第三方合并 TU 报 683 error)" OFF)
endif()
set(CMAKE_UNITY_BUILD "${FCC_UNITY_BUILD}")
message(STATUS "UNITY_BUILD: ${FCC_UNITY_BUILD} (fcc 参与=${FCC_UNITY_BUILD_FCC})")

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
#   - scripts/prebuild_aom.bat <config>（build.bat 调用）拥有子树的 configure+build：
#       按当前配置增量补建（子树保留各配置 obj 目录，切换配置只编缺失的那份），
#       产物 copy_if_different 部署为 build.libavif/aom.lib；缓存新鲜度由
#       build.libavif/prebuild.marker 记录（<config>;<args>;<aom rev>），不符才重建。
#   - 本文件不再创建 ExternalProject（#2686）：EP 步骤的 CustomBuild 以
#       custominfo/cfgcmd/cache-<cfg>.cmake 为输入，每次主 configure 都重写这些文件
#       （mtime 刷新）→ download/update/patch/configure stamp 级联失效 → 内层 aom
#       MSBuild 重跑，输出几十行重复的 "Building Custom Rule .../ext/aom/CMakeLists.txt"
#       （VS 生成器把这条规则挂到 aom 的每个目标项目）并重生成 rtcd、重链 aom.lib。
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
    set(AOM_LIB "${AOM_PREBUILT_DIR}/aom.lib")

    if(NOT EXISTS "${AOM_SRC_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "libaom source not found at ${AOM_SRC_DIR} (build.bat clones it automatically)")
    endif()

    # 预构建参数唯一来源是 scripts/prebuild_aom.bat（marker 记录其指纹，不符才重建）。
    # /utf-8 (#1656): cl 按 UTF-8 读 aom 源码（部分源文件含非 ASCII，GBK(936) 代码页下
    # 触发 C4819 中文警告 → 日志乱码）；运行时统一 MultiThreaded(/MT)。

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
        # 失效汇编器自愈归 scripts/prebuild_aom.bat（子树只由它 configure）：
        # 在此就地剔除 cache 条目会留下悬空注释行 → CMake cache 解析错误（#2686）。
        # 缓存一致性提示：marker 首段是 prebuild_aom.bat 记录的预构建配置。不符时
        # （绕过 build.bat 直接 cmake 换配置）库仍可链接（各配置都是 /MT），仅提示重建。
        if(EXISTS "${AOM_PREBUILT_DIR}/prebuild.marker")
            file(READ "${AOM_PREBUILT_DIR}/prebuild.marker" _aom_mark)
            string(STRIP "${_aom_mark}" _aom_mark)
            string(REGEX REPLACE "^([^;]*);.*" "\\1" _aom_mark_cfg "${_aom_mark}")
            string(TOUPPER "${_aom_mark_cfg}" _aom_mark_cfg)
            string(TOUPPER "${CMAKE_BUILD_TYPE}" _fcc_cfg)
            if(NOT "${_fcc_cfg}" STREQUAL "" AND NOT "${_aom_mark_cfg}" STREQUAL "${_fcc_cfg}")
                message(WARNING "libaom prebuilt lib is for ${_aom_mark_cfg}, current config is ${CMAKE_BUILD_TYPE} - run build.bat ${CMAKE_BUILD_TYPE} to rebuild it")
            endif()
            unset(_aom_mark)
            unset(_aom_mark_cfg)
            unset(_fcc_cfg)
        endif()
        message(STATUS "libaom: prebuilt lib (${AOM_LIB})")
    else()
        message(WARNING
            "FCC_AOM_PREBUILT=ON but ${AOM_LIB} does not exist.\n"
            "  Run build.bat once to complete the one-time libaom prebuild (~2-4 min).\n"
            "  This configure falls back to the FetchContent in-tree build (slow; switches to the prebuilt lib on the next build.bat run).")
    endif()
endif()

# CMake 4.x: aom 等旧版 cmake_minimum_required(<3.10) 兼容下限
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
add_subdirectory(3rd/libavif)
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
# fcc 全局 add_compile_options(/utf-8 /W3 ...) 在 add_subdirectory 时已初始化进
# libavif 目标属性（目录属性修改只影响之后创建的目标，对已有目标无效）：
# - /utf-8 与 libavif 自带 /source-charset:utf-8 冲突 (cl D8016 硬错误)
# - 继承的 /Wn 与 libavif avif_enable_warnings 的 INTERFACE /W4 叠加 (D9025 噪音)
# → 直接从 avif_obj 目标 COMPILE_OPTIONS 移除（不追加自有级别，维持上游 /W4；
#   libavif 的 genex 项不受影响）
get_target_property(_avif_obj_opts avif_obj COMPILE_OPTIONS)
if(_avif_obj_opts)
    list(REMOVE_ITEM _avif_obj_opts "/utf-8" "/W1" "/W2" "/W3" "/W4")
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

# ---- psd_sdk (MolecularMatters, via submodule) ----
# PSD/PSB 解析库(纯C++11): 头部/图层/合成图/蒙版, RAW/RLE/ZIP压缩全支持。
# 排除两处避免冲突:
#   Psdminiz.cpp     — 自带miniz v1.15与工程内3rd/miniz全局符号(tinfl_*)冲突,
#                      psd_sdk仅用 tinfl_decompress_mem_to_mem, 直接复用工程内
#                      miniz(miniz_tinfl.c)的同名符号, 零冗余零冲突
#   PsdNativeFile_Linux.cpp — Win32构建不需要(Linux原生文件IO)
add_library(psd_sdk STATIC
    3rd/psd_sdk/src/Psd/PsdAllocator.cpp
    3rd/psd_sdk/src/Psd/PsdBlendMode.cpp
    3rd/psd_sdk/src/Psd/PsdColorMode.cpp
    3rd/psd_sdk/src/Psd/PsdDecompressRle.cpp
    3rd/psd_sdk/src/Psd/PsdExport.cpp
    3rd/psd_sdk/src/Psd/PsdFile.cpp
    3rd/psd_sdk/src/Psd/PsdFixedSizeString.cpp
    3rd/psd_sdk/src/Psd/PsdInterleave.cpp
    3rd/psd_sdk/src/Psd/PsdLayerCanvasCopy.cpp
    3rd/psd_sdk/src/Psd/PsdMallocAllocator.cpp
    3rd/psd_sdk/src/Psd/PsdMemoryFile.cpp
    3rd/psd_sdk/src/Psd/PsdNativeFile.cpp
    3rd/psd_sdk/src/Psd/PsdParseColorModeDataSection.cpp
    3rd/psd_sdk/src/Psd/PsdParseDocument.cpp
    3rd/psd_sdk/src/Psd/PsdParseImageDataSection.cpp
    3rd/psd_sdk/src/Psd/PsdParseImageResourcesSection.cpp
    3rd/psd_sdk/src/Psd/PsdParseLayerMaskSection.cpp
    3rd/psd_sdk/src/Psd/PsdPch.cpp
    3rd/psd_sdk/src/Psd/PsdStringUtil.cpp
    3rd/psd_sdk/src/Psd/PsdSyncFileReader.cpp
    3rd/psd_sdk/src/Psd/PsdSyncFileWriter.cpp
)
target_include_directories(psd_sdk PUBLIC 3rd/psd_sdk/src/Psd)
if(MSVC)
    target_compile_options(psd_sdk PRIVATE /utf-8 /W1)
    set_target_properties(psd_sdk PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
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

# ---- LibRaw (RAW 数码底片解码, LGPL-2.1 OR CDDL-1.0, via submodule) ----
# 上游官方仓库不带 CMake 支持(README.cmake: 用户贡献的 CMake 已移至独立仓库),
# 故按 animated_gif/libwebm/clipper2 同策略直接编译其官方源集
# (Makefile.am 的 lib_libraw_a_SOURCES 全集), 不修改其任何代码。
# 缺省配置(不定义 USE_JPEG/USE_ZLIB/USE_LCMS2/USE_DNGSDK/USE_RAWSPEED)
# 使用内建 JPEG 解码器, 零外部依赖; integration/* 两个 glue 编译为空桩。
add_library(libraw STATIC
    3rd/LibRaw/src/libraw_c_api.cpp
    3rd/LibRaw/src/libraw_datastream.cpp
    3rd/LibRaw/src/decoders/canon_600.cpp
    3rd/LibRaw/src/decoders/crx.cpp
    3rd/LibRaw/src/decoders/pana8.cpp
    3rd/LibRaw/src/decoders/decoders_dcraw.cpp
    3rd/LibRaw/src/decoders/sonycc.cpp
    3rd/LibRaw/src/decoders/sony_arw6.cpp
    3rd/LibRaw/src/decompressors/losslessjpeg.cpp
    3rd/LibRaw/src/decoders/decoders_libraw_dcrdefs.cpp
    3rd/LibRaw/src/decoders/olympus14.cpp
    3rd/LibRaw/src/decoders/decoders_libraw.cpp
    3rd/LibRaw/src/decoders/dng.cpp
    3rd/LibRaw/src/decoders/fp_dng.cpp
    3rd/LibRaw/src/decoders/fuji_compressed.cpp
    3rd/LibRaw/src/decoders/generic.cpp
    3rd/LibRaw/src/decoders/kodak_decoders.cpp
    3rd/LibRaw/src/decoders/load_mfbacks.cpp
    3rd/LibRaw/src/decoders/smal.cpp
    3rd/LibRaw/src/decoders/unpack_thumb.cpp
    3rd/LibRaw/src/decoders/unpack.cpp
    3rd/LibRaw/src/demosaic/aahd_demosaic.cpp
    3rd/LibRaw/src/demosaic/ahd_demosaic.cpp
    3rd/LibRaw/src/demosaic/dcb_demosaic.cpp
    3rd/LibRaw/src/demosaic/dht_demosaic.cpp
    3rd/LibRaw/src/demosaic/misc_demosaic.cpp
    3rd/LibRaw/src/demosaic/xtrans_demosaic.cpp
    3rd/LibRaw/src/integration/dngsdk_glue.cpp
    3rd/LibRaw/src/integration/rawspeed_glue.cpp
    3rd/LibRaw/src/metadata/adobepano.cpp
    3rd/LibRaw/src/metadata/canon.cpp
    3rd/LibRaw/src/metadata/ciff.cpp
    3rd/LibRaw/src/metadata/cr3_parser.cpp
    3rd/LibRaw/src/metadata/epson.cpp
    3rd/LibRaw/src/metadata/exif_gps.cpp
    3rd/LibRaw/src/metadata/fuji.cpp
    3rd/LibRaw/src/metadata/identify_tools.cpp
    3rd/LibRaw/src/metadata/identify.cpp
    3rd/LibRaw/src/metadata/kodak.cpp
    3rd/LibRaw/src/metadata/leica.cpp
    3rd/LibRaw/src/metadata/makernotes.cpp
    3rd/LibRaw/src/metadata/mediumformat.cpp
    3rd/LibRaw/src/metadata/minolta.cpp
    3rd/LibRaw/src/metadata/misc_parsers.cpp
    3rd/LibRaw/src/metadata/nikon.cpp
    3rd/LibRaw/src/metadata/normalize_model.cpp
    3rd/LibRaw/src/metadata/olympus.cpp
    3rd/LibRaw/src/metadata/hasselblad_model.cpp
    3rd/LibRaw/src/metadata/p1.cpp
    3rd/LibRaw/src/metadata/pentax.cpp
    3rd/LibRaw/src/metadata/samsung.cpp
    3rd/LibRaw/src/metadata/sony.cpp
    3rd/LibRaw/src/metadata/tiff.cpp
    3rd/LibRaw/src/postprocessing/aspect_ratio.cpp
    3rd/LibRaw/src/postprocessing/dcraw_process.cpp
    3rd/LibRaw/src/postprocessing/mem_image.cpp
    3rd/LibRaw/src/postprocessing/postprocessing_aux.cpp
    3rd/LibRaw/src/postprocessing/postprocessing_utils_dcrdefs.cpp
    3rd/LibRaw/src/postprocessing/postprocessing_utils.cpp
    3rd/LibRaw/src/preprocessing/ext_preprocess.cpp
    3rd/LibRaw/src/preprocessing/raw2image.cpp
    3rd/LibRaw/src/preprocessing/subtract_black.cpp
    3rd/LibRaw/src/tables/cameralist.cpp
    3rd/LibRaw/src/tables/colorconst.cpp
    3rd/LibRaw/src/tables/colordata.cpp
    3rd/LibRaw/src/tables/wblists.cpp
    3rd/LibRaw/src/utils/curves.cpp
    3rd/LibRaw/src/utils/decoder_info.cpp
    3rd/LibRaw/src/utils/init_close_utils.cpp
    3rd/LibRaw/src/utils/open.cpp
    3rd/LibRaw/src/utils/phaseone_processing.cpp
    3rd/LibRaw/src/utils/read_utils.cpp
    3rd/LibRaw/src/utils/thumb_utils.cpp
    3rd/LibRaw/src/utils/utils_dcraw.cpp
    3rd/LibRaw/src/utils/utils_libraw.cpp
    3rd/LibRaw/src/write/apply_profile.cpp
    3rd/LibRaw/src/write/file_write.cpp
    3rd/LibRaw/src/write/tiff_writer.cpp
    3rd/LibRaw/src/x3f/x3f_parse_process.cpp
    3rd/LibRaw/src/x3f/x3f_utils_patched.cpp
)
target_include_directories(libraw PUBLIC 3rd/LibRaw)
# libraw.h 在 MSVC 下自动定义 LIBRAW_WIN32_DLLDEFS(DllDef=dllimport/dllexport);
# 静态链接须用其文档化开关 LIBRAW_NODLL(DllDef=空), PUBLIC 使消费方一致
target_compile_definitions(libraw PUBLIC LIBRAW_NODLL)
if(MSVC)
    target_compile_options(libraw PRIVATE /utf-8 /W1)
    set_target_properties(libraw PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# ---- ufbx (FBX 解析, MIT/Public Domain, 单文件C库) ----
# https://github.com/ufbx/ufbx — 二进制/ASCII FBX: 网格/蒙皮/骨骼/动画/内嵌纹理
add_library(ufbx STATIC 3rd/ufbx/ufbx.c)
target_include_directories(ufbx PUBLIC 3rd/ufbx)
if(MSVC)
    target_compile_options(ufbx PRIVATE /utf-8 /W1)
    set_target_properties(ufbx PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# ---- argon2 (#3038: Argon2id 密钥派生, CC0/Apache-2.0, phc-winner 参考实现) ----
# vendor 子集(参考版 fill_segment, 免 AVX intrinsics 依赖): 单线程宏去线程代码。
add_library(argon2 STATIC
    3rd/argon2/src/argon2.c
    3rd/argon2/src/core.c
    3rd/argon2/src/ref.c
    3rd/argon2/src/encoding.c
    3rd/argon2/src/blake2/blake2b.c)
target_include_directories(argon2 PUBLIC 3rd/argon2 3rd/argon2/src)
target_compile_definitions(argon2 PRIVATE ARGON2_NO_THREADS)
if(MSVC)
    target_compile_options(argon2 PRIVATE /utf-8 /W1)
    set_target_properties(argon2 PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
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
    message(STATUS "fastgltf: glb/glTF model support enabled")
else()
    message(WARNING "3rd/fastgltf or deps/simdjson missing - glb/glTF support degraded (run build.bat to fetch automatically)")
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
    message(STATUS "libopus: WebM A_OPUS audio track encoding enabled")
else()
    message(WARNING "3rd/opus missing - WebM audio track encoding degraded (run build.bat to clone libopus automatically)")
endif()

# ---- 渲染后端(DX11唯一, #10086 GL链清除) ----
set(IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/3rd/imgui)
set(IMGUI_BACKEND_SOURCES
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    # F#2173: DX11构建零OpenGL — 仅dx11+win32后端
    ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp
    ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
)
set(IMGUI_BACKEND_INCLUDES
    ${IMGUI_DIR}
    ${IMGUI_DIR}/backends
)
message(STATUS "ImGui backend: DX11 + Win32")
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
target_compile_definitions(imgui PUBLIC IMGUI_ENABLE_FREETYPE IMGUI_USE_WCHAR32)
target_link_libraries(imgui PUBLIC freetype)

# res/ 运行期直读(开发树向上探测)或经 fpk/res.fpk(安装包), 不再生成嵌入头文件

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

    # #2413(风主令): Release 运行期自校验封印工具 — 在 PE 图像段末尾追加
    # MD5 封印块(seal, POST_BUILD 调用, 非 Release 配置参数门控跳过) /
    # 校验(check)。运行期校验代码见 src/self_seal.h, 链路:
    # fcc/fcc_cli/installer_stub/卸载器 封印 → stub 字节嵌入 fcc.exe →
    # makeInstaller 按基础 exe 大小透传 → 安装程序/分享程序携有效封印。
    add_executable(selfseal tools/selfseal.cpp)
    if(MSVC)
        set_target_properties(selfseal PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
        target_compile_options(selfseal PRIVATE /utf-8 /W3)
    endif()
    target_include_directories(selfseal PRIVATE src)
    target_link_libraries(selfseal PRIVATE bcrypt)

    set(PAY_DEC_DIR "${CMAKE_CURRENT_BINARY_DIR}/pay")
    file(MAKE_DIRECTORY "${PAY_DEC_DIR}")
    set(PAY_STUB_H "${CMAKE_CURRENT_SOURCE_DIR}/src/pay/pay_stub.h")
    set(PAY_ENC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/pay")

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
        src/pay/pay_channel.cpp
        src/pay/pay_site.cpp)

    if(FCC_PAY_SEAL)
        add_custom_command(
            OUTPUT "${PAY_DEC_DIR}/pay_core.cpp" "${PAY_DEC_DIR}/pay_crypto.cpp"
                   "${PAY_DEC_DIR}/pay_core.h" "${PAY_DEC_DIR}/pay_crypto.h"
                   "${PAY_DEC_DIR}/pay_state_fmt.h"
                   "${PAY_DEC_DIR}/pay_ui.cpp" "${PAY_DEC_DIR}/pay_ui.h"
                   "${PAY_DEC_DIR}/pay_channel.cpp"
                   "${PAY_DEC_DIR}/pay_creds_master.cpp"
                   "${PAY_DEC_DIR}/pay_site.cpp"
            COMMAND "$<TARGET_FILE:paycrypt>" decryptset --indir "${PAY_ENC_DIR}" --outdir "${PAY_DEC_DIR}" -a "${_rs_cache_ca}" -b "${PAY_SHARD_B}" --stub "${PAY_STUB_H}"
            DEPENDS "${PAY_ENC_DIR}/pay_core.cpp.enc" "${PAY_ENC_DIR}/pay_crypto.cpp.enc"
                    "${PAY_ENC_DIR}/pay_core.h.enc" "${PAY_ENC_DIR}/pay_crypto.h.enc"
                    "${PAY_ENC_DIR}/pay_state_fmt.h.enc"
                    "${PAY_ENC_DIR}/pay_ui.cpp.enc" "${PAY_ENC_DIR}/pay_ui.h.enc"
                    "${PAY_ENC_DIR}/pay_channel.cpp.enc"
                    "${PAY_ENC_DIR}/pay_creds_master.cpp.enc"
                    "${PAY_ENC_DIR}/pay_site.cpp.enc"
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
                        ${PAY_DEC_DIR}/pay_channel.cpp
                        ${PAY_DEC_DIR}/pay_creds_master.cpp
                        ${PAY_DEC_DIR}/pay_site.cpp)
    else()
        add_custom_command(
            OUTPUT "${PAY_DEC_DIR}/pay_integrity.cpp"
            COMMAND "$<TARGET_FILE:paycrypt>" genint --plain --decd "${PAY_ENC_DIR}" --encd "${PAY_ENC_DIR}" --out "${PAY_DEC_DIR}/pay_integrity.cpp"
            DEPENDS ${PAY_PLAIN_FILES} tools/paycrypt.cpp "${PAY_STUB_H}" paycrypt
            COMMENT "ResCache table (pay integrity, plain-dev)"
            VERBATIM
        )
        set(PAY_FCC_SRC src/pay/pay_core.cpp src/pay/pay_crypto.cpp src/pay/pay_ui.cpp
                        src/pay/pay_channel.cpp src/pay/pay_creds_master.cpp
                        src/pay/pay_site.cpp)
    endif()
endif()

# fcc executable
# Resource file (icon + version info)
if(WIN32)
    # Convert res/fcc.png or res/images.png → res/fcc.ico
    set(ICO_PNG "${CMAKE_CURRENT_SOURCE_DIR}/res/fcc.png")
    if(NOT EXISTS "${ICO_PNG}")
        set(ICO_PNG "${CMAKE_CURRENT_SOURCE_DIR}/res/images.png")
    endif()
    set(ICO_DST "${CMAKE_CURRENT_BINARY_DIR}/fcc.ico")
    if(EXISTS "${ICO_PNG}")
        execute_process(
            COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/scripts/gen_icon.py"
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            RESULT_VARIABLE ICO_RESULT
        )
        if(NOT ICO_RESULT EQUAL 0)
            message(WARNING "Failed to convert png to fcc.ico")
        endif()
    else()
        message(STATUS "res/fcc.png and res/images.png not found, using existing fcc.ico if available")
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

# ---- fcc 源文件(DX11唯一后端, #10086 GL链清除) ----
set(FCC_RENDER_BACKEND_SRC src/render_backend_dx11.cpp src/dx11_context.cpp)
set(FCC_COMPILE_DEFS FCC_USE_DX11)
# GitHub 版功能开关(#2221/风主令#10362): 付费或捐赠/反馈与贡献/加星区块及明文侧
# 付费挂载点仅在定义宏 GITHUB 时编译。真源=本文件默认值(改它即生效): option() 不
# 刷新已存在的缓存条目(#2221实测坑: 默认值改ON后旧build目录仍编出OFF版), 故用
# FORCE 写缓存; 需临时反向覆盖时走环境变量 FCC_GITHUB=OFF/ON(同 PAY_SHARD_B 注入方式)。
set(FCC_GITHUB_DESC "GitHub edition: pay system and its UI mounts")
if(DEFINED ENV{FCC_GITHUB})
    set(FCC_GITHUB "$ENV{FCC_GITHUB}" CACHE BOOL "${FCC_GITHUB_DESC}" FORCE)
else()
    set(FCC_GITHUB ON CACHE BOOL "${FCC_GITHUB_DESC}" FORCE)
endif()
if(FCC_GITHUB)
    list(APPEND FCC_COMPILE_DEFS GITHUB)
endif()
message(STATUS "FCC_GITHUB(GITHUB macro) = ${FCC_GITHUB}")
# #2163: gpu_scene DX11化 — 纯D3D11实现(专用设备worker线程)
set(FCC_GPU_SCENE_SRC src/gpu_scene/gpu_scene_dx11.cpp)
message(STATUS "fcc render backend: DX11 + DirectComposition")

add_executable(fcc WIN32
    src/wake_registry.cpp   # 序16: 唤醒源注册表(主循环休眠门数据驱动判定)
    src/cpu_affinity.cpp
    src/cuda_device.cpp
    src/image_decoder.cpp
    # RAW 数码底片解码(LibRaw 封装: CR3/NEF/ARW/DNG/RAF...)
    src/raw_codec.cpp
    # #1624: avif编解码剥离插件 — 主体保留门面(facade转发)
    src/avif_codec.cpp
    # #1624: webm编解码剥离插件 — 主体保留门面(facade/player转发)
    src/webm_facade.cpp
    # #3001: videoenc插件离线帧序列编码门面(编辑模式动画另存 MP4/H.264)
    src/videoenc_facade.cpp
    src/image_save.cpp
    src/image_transform.cpp
    src/fcp_format.cpp
    src/fcp_crypto.cpp   # (#3038) 加密体系: AES-256-GCM(CNG)+Argon2id+security.bin+会话
    src/fcp_password_ui.cpp   # (#3038) 共享密码模态框(看图gate/编辑器解锁设定共用)
    src/psd_codec.cpp      # PSD/PSB 解码(psd_sdk: 图层/蒙版/16-32位, fcc图层转换)
    src/texture_cache.cpp
    src/gif_player.cpp
    src/webp_player.cpp
    src/fcp_anim_player.cpp
    src/cursor_format.cpp
    src/cursor_player.cpp
    src/webm_player.cpp
    src/fbx_model.cpp      # #1773: FBX 解析/蒙皮/动画烘焙（ufbx）
    src/gltf_model.cpp     # #1951: glb/glTF 解析(fastgltf) → FbxSceneData
    ${FCC_GPU_SCENE_SRC}   # #1876: 通用GPU场景渲染架构 (粒子+FBX统一, 纯GPU; #2163 DX11分支用gpu_scene_dx11.cpp)
    src/fbx_player.cpp     # #1773: FBX 模型查看播放器
    src/model_ibl.cpp      # /*[S4#2566]*/ 模型IBL环境立方图bake(天空解析辐射→cubemap+mip链)
    src/preloader.cpp
    src/busy_indicator.cpp   # #2103: 后台忙碌提示(图片左下角黑边黄字)
    src/corner_about.cpp     # #3078 #15550: 图片左下角「风吹吹+版本」关于徽标(hover显示/点击→设置关于页)
    src/image_ops.cpp
    src/image_bgm.cpp     # #8523: 图片背景音乐播放(MF+XAudio2流式循环)
    # #7817: 弱GPU自适应画质(帧率驱动特效降级)
    src/adaptive_quality.cpp
    # #3443: 动态模式(静态/节能/动态 — 特效更新频率策略)
    src/dyn_mode.cpp
    src/renderer.cpp
    # #8986: 热重载报错独立窗口(共享TU — renderer/fcc_rpc/main_dx11两套后端构建均链接;
    # 报错源hot_reload.cpp仅DX11编译)
    src/hot_reload_error.cpp
    src/input_handler.cpp
    src/input_events.cpp
    src/input_core.cpp     # (#3049) 统一事件系统核心: 设备/原子事件/手势状态机/查询/注入
    src/input_win32.cpp    # (#3049) Win32消息→input_core接线(WndProc/原始滚轮/笔触摸上报)
    src/pointer_input.cpp    # WM_POINTER统一触摸/压感笔输入(手势+鼠标合成+压感)
    src/mouse_sampler.cpp
    src/curve.cpp
    src/fx_cpu.cpp     # (#2790) 调色/滤镜/美颜 + 线框覆盖光栅化 CPU 移植(无GPU合成: 缩略图/内嵌缩略图)
    src/clipboard_util.cpp   # 系统剪贴板统一工具(跨fcc进程线框/图像复制粘贴)
    src/contour_fit_gpu.cpp # 自动匹配轮廓 纯GPU管线(D3D11 Compute; GL后端桩)
    src/softbody.cpp
    src/softbody_render.cpp
    src/image_meta.cpp
    src/file_meta.cpp   # #2778 jpg/png标准元数据(EXIF/XMP/COM/tEXt)读写
    src/config.cpp
    src/image_list.cpp
    src/video_control_panel.cpp
    src/music_control_panel.cpp
    src/text_encoding.cpp       # #1603: 文本编码自动检测（CUE/LRC）
    src/str_convert.cpp         # #1631 Q2: 宽窄/路径编码转换全局唯一定义
    src/fpk.cpp                 # 非压缩 zip 资源包(.fpk) 扫描/映射/读取
    src/plugins/plugin_host.cpp
    # libmpv-2.dll(117MB>git限制不入库, build.bat 经 fetch_libmpv.bat 下载到
    # 3rd/mpv/)打包进安装程序尾部 ZIP — 安装即有, 向导不再联网下载
    src/plugins/mpv_fetch.cpp
    # #1815: 远程调试 — Env全局状态单例 + 通用RPC分发 + HTTP debug-server
    src/env.cpp
    src/fcc_rpc.cpp
    src/debug_server.cpp
    src/main_dispatch.cpp       # #1815: 主线程任务分发(fbx等rpc域的主线程路由)
    src/fbx_rpc.cpp            # #1815: fbx rpc域(Lua加载/控制FBX+网格快照喂粒子)
    src/model_rpc.cpp          # #1877: model rpc域(模型浏览/单模型动画获取/单模型渲染, 指针+png双形态)
    src/overlay_rpc.cpp        # #1826: 属性线框rpc域(Lua添加/修改线框及物理参数)
    src/editor_rpc.cpp         # 照片编辑器rpc域(画布/画笔/图元/图层/调色/滤镜 全API化)
    src/llm/llm_client.cpp     # OpenAI兼容API客户端(SSE流式/多模态/工具调用)
    src/llm/llm_agent.cpp      # AI助手agent(工具循环: fcc_rpc/screenshot/lua)
    src/llm/llm_ui.cpp         # AI助手交互窗口(L键)
    src/media_rpc.cpp          # #1863: media/VR rpc域(立体模式/视角远程驱动, 自动化验证)
    src/video_rpc.cpp          # 视频播放控制rpc域(seek/暂停/音量/速度/info含SW降尺度诊断)
    src/net_rpc.cpp            # net rpc域(TCP/WebSocket客户端+TCP服务端: 联机/实时流底座)
    src/cursor_cross.cpp       # #2299: 十字定位光标(cursor rpc域+渲染, 大模型精准定位)
    # #1626: 声浪/声场系统从 mpv 插件剥离到主体 — 不再依赖插件
     src/airwave.cpp
     src/airwave_panel.cpp
     # #2603: 统一浮动面板吸附管理器 (所有ImGui弹出面板 显示/移动/吸附/跟随)
     src/panel_snap.cpp
    # #2100: 天气系统 (动态天空/体积云/昼夜/海洋) — 共享状态+专业面板
    src/weather_system.cpp
    src/weather_panel.cpp
    src/system_audio_capture.cpp
     src/i18n.cpp
     src/settings_ui.cpp
      # #2679: 统一滑动条控件(布局/步进/归整一份实现, 各面板转发)
      src/ui_slider.cpp
     # #2304: 截屏录屏 — 硬件编码插件懒加载门面(录屏状态机/截图)
     src/capture_recorder.cpp
     src/capture_panel.cpp
     # #2410: 制作/运行分享程序(安装程序尾部 share/ 挂载媒体+特效)
     src/share_program.cpp
    # P7 版本兼容管理（docs/pay.md §4.7）：fcc.json/.fcc.json/FCP/Lua 版本迁移链
    # （明文白名单纯迁移框架，无金额语义；纯逻辑仅依赖 nlohmann/json）
    src/compat.cpp
    src/svg_geom.cpp   # (#3037 #15372) centripetal CR→SVG贝塞尔精确转换(SVG对等导出链, 纯数学零依赖)
    src/svg_anim.cpp   # (#3042 #15385) SMIL/CSS动画解析与求值核心(解码/看图/编辑/导出共用, 纯std零重依赖)
    src/js_facade.cpp   # (#3363) QuickJS插件懒加载门面(SVG内嵌js脚本/JS求值, 缺插件降级)
    src/keybind_system.cpp
    src/file_association.cpp
    src/font_registry.cpp
    src/photo_editor/editor.cpp
    src/photo_editor/editor_paint.cpp
    src/photo_editor/editor_vector.cpp
    src/photo_editor/vector_cpu_raster.cpp   # (#3389) 矢量线框层CPU重光栅化(快显/旧档混色根修)
    src/photo_editor/editor_text.cpp   # (#2947) 文本图层实现(#2944注册入构建, 否则editor.obj链接缺符号)
    src/photo_editor/editor_history.cpp
    src/photo_editor/editor_save_dialog.cpp
    src/photo_editor/editor_ui.cpp
    src/photo_editor/code_editor.cpp   # (#15387) 元数据文本条目语法高亮编辑器(lua/json)
    src/photo_editor/editor_crypto.cpp   # (#3038) 图层加密面板动作(refine2 §3项6 crypto子域自editor.cpp拆分)
    src/photo_editor/editor_stratum.cpp   # (#15106/#15112 stratum + #2944 惰性页背景) 派生资源管线(refine2 §3项6 stratum子域自editor.cpp拆分)
    src/photo_editor/editor_text_ui.cpp   # (#2952 R4/#15106) 文本背景同步+烘焙谓词UI子系统(refine2 §3项6 text子域自editor.cpp拆分, 方案b不污染纯库editor_text.cpp)
    src/photo_editor/editor_svganim.cpp   # (#3042/#3054/#3055/#3063/#3085) SVG SMIL/CSS动画帧物化与轨道合成(refine2 §3项6 svgAnim子域自editor.cpp拆分, 方案b不污染纯库svg_anim.cpp且避让#3158热区)
    src/color_popup.cpp
    # 插件/扩展单独付费(独立于src/pay主体通道; 注册表记录+声明表+付费对话框)
    src/ext_pay.cpp
    # #1954: --gen-thumb 无头缩略图生成（资源管理器 Shell 扩展后端）
    src/thumb_gen_cli.cpp
    # (#15378) 加密 .fcc 缩略图保护(占位图/加密层排除, 预览条与系统缩略图共用)
    src/thumb_guard.cpp
    src/tip_dismiss.cpp    # #2836: toast「不再提示」链接(屏蔽持久化/点击命中)
)

if(WIN32)
    target_sources(fcc PRIVATE src/desktop_wallpaper.cpp src/screenshot_tool.cpp)
    # UserChoiceLatest hash (Win11 24H2+) — vendored MIT impl + wrapper (src/ucl_hash/VENDOR.md)
    target_sources(fcc PRIVATE
        src/ucl_hash/ucl_hash_api.cpp
        src/ucl_hash/HashCodec.cpp
        src/ucl_hash/HashTables.cpp)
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
        # #13745: 愿望树 UI（关于页区块）— 明文白名单，数据/网络在 pay_site
        src/wish_ui.cpp
        src/crash_report.cpp
        # #9707/#9710: 线程心跳/卡死看门狗 — 零性能损失(relaxed原子心跳)
        src/watchdog.cpp
        src/watchdog_ui.cpp
        # #2059: 插件/扩展市场 — 设置「扩展」页 GitHub 搜索 + 仓库 zip 下载安装
        src/plugin_market.cpp
        ${PAY_FCC_SRC}
        ${PAY_DEC_DIR}/pay_integrity.cpp)
    target_include_directories(fcc PRIVATE ${PAY_DEC_DIR} src/pay)
    target_link_libraries(fcc PRIVATE bcrypt winhttp advapi32 crypt32)
endif()

# MSVC: WIN32子系统需要WinMain入口，但代码用main()
# 设置入口点为mainCRTStartup
if(MSVC)
    set_target_properties(fcc PROPERTIES LINK_FLAGS "/ENTRY:mainCRTStartup /STACK:8388608")
endif()
# (#3494) 产物名 FanSeeSee.exe(原 fcc.exe): Windows AppHelp 按映像名在 sysmain.sdb 中匹配到
# 同名第三方兼容条目, 令进程内 D3D11CreateDevice 慢 16 倍(xin 实测 2136ms vs 改名 70ms)。
# target 名保持 fcc/$<TARGET_FILE:..> 引用不受影响; 产物名单一事实源见 src/app_names.h。
set_target_properties(fcc PROPERTIES OUTPUT_NAME "FanSeeSee")

# ============================================================================
# #1637/#2230: fcc 链接器 map — 构建目录中间路径，链接成功后由
# gen_map_hash.cmake（下方 stamp，DEPENDS fcc）拷到 exe 旁再算指纹。
# /MAP 中间路径：MSVC 链接器先写 map 后写 exe，exe 被运行中实例锁定时
# LNK1168 失败、但直写模式下的 exe 旁 map 已被新内容覆盖 → 旧 exe 配新
# map = 崩溃报告 map_hash 指纹失配。exe/map/map.hash 三件套只在完整构建
# 成功时一起更新。Release 与 RelWithDebInfo 均生成（后者报告 map_hash
# 不再为空，符号化链路全通）。不用 POST_BUILD：MSBuild 批处理层对
# genex 分号列表的引号转义有坑（参数粘连），stamp command 由 CMake 以
# 正规 argv 调用且为项目既有惯例（#1764）。
# ============================================================================
if(MSVC)
    target_link_options(fcc PRIVATE
        "$<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:/MAP:${CMAKE_CURRENT_BINARY_DIR}/fcc.link$<CONFIG>.map>"
        "$<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:/MAPINFO:EXPORTS>"
        "$<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:/MAPINFO:LINES>")
    # #3108: CI符号化后备 — 环境变量 FCC_RELEASE_PDB=1(仅CI build job设置,
    # 本地默认零影响)给Release链接加 /DEBUG 产 fcc.pdb, CI 把 exe+PDB+map
    # +map.hash 一起上传 artifact: CI构建分发的exe崩溃后, 报告 map_hash
    # 可在对应 artifact 中取回 map/PDB 符号化(本地开发目录靠 crash/maps
    # 归档链, CI 构建无本地目录 → artifact 是唯一后备)。
    if("$ENV{FCC_RELEASE_PDB}" STREQUAL "1")
        target_link_options(fcc PRIVATE "$<$<CONFIG:Release>:/DEBUG>")
    endif()
endif()

# ============================================================================
# #1923: map.hash — 主程序 map(FanSeeSee.map) 的 SHA-256 前 8 字节 hex16 指纹文件
# (scripts/gen_map_hash.cmake 生成, map 名跟随 exe 名)。链接后产出于 exe 旁；installer 打包
# 安装它；崩溃报告(crashrep)读它记录 map_hash 行 →
# 符号化端据此确定所用 FanSeeSee.map 与崩溃实例是同一次链接产物。
# map 本体由 makeInstaller 压缩(FanSeeSee.map.lz, LZMS)进包, 安装时解压还原。
# stamp 模式(#1764): DEPENDS fcc → 重链接才重算, 增量构建零开销。
# #2230: FCC_LINK_MAP=链接器中间 map → 脚本先拷到 exe 旁再算指纹（exe↔map
# 只在链接成功后一起落位，见上方 fcc target_link_options 注释）。
# MinGW 无 /MAP(无 FanSeeSee.map) → 脚本写空指纹文件, 语义=无 map 可校验。
# ============================================================================
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/map.hash.stamp"
    COMMAND ${CMAKE_COMMAND} -DFCC_EXE=$<TARGET_FILE:fcc>
            -DFCC_LINK_MAP=${CMAKE_CURRENT_BINARY_DIR}/fcc.link$<CONFIG>.map
            -P ${CMAKE_CURRENT_SOURCE_DIR}/scripts/gen_map_hash.cmake
    COMMAND ${CMAKE_COMMAND} -E touch
            "${CMAKE_CURRENT_BINARY_DIR}/map.hash.stamp"
    DEPENDS fcc
    COMMENT "Generating map.hash (FanSeeSee.map fingerprint for crash symbolization)"
    VERBATIM
)
add_custom_target(fcc_map_hash ALL
    DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/map.hash.stamp")

# #2230: 命令行代理 fcc.exe(原 fcc_cli.exe) 的 map 落位（同款原子性：链接成功后从中间路径
# 拷到 exe 旁 fcc.map, 供 scripts/crash_to_callstack.py 按模块 stem 自动匹配符号化）。不走
# gen_map_hash.cmake — 它写 exe 旁 map.hash，代理与主程序同目录会互相覆盖指纹；
# 代理无崩溃报告链路（未编入 crash_report.cpp），只需 map 本体。
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/fcc_cli.map.stamp"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_BINARY_DIR}/fcc_cli.link$<CONFIG>.map"
            "$<TARGET_FILE_DIR:fcc_cli>/$<TARGET_FILE_BASE_NAME:fcc_cli>.map"
    COMMAND ${CMAKE_COMMAND} -E touch
            "${CMAKE_CURRENT_BINARY_DIR}/fcc_cli.map.stamp"
    DEPENDS fcc_cli
    COMMENT "Placing fcc.exe(cli).map (post-link, atomic with exe)"
    VERBATIM
)
add_custom_target(fcc_cli_map_place ALL
    DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/fcc_cli.map.stamp")

# ============================================================================
# 运行期资产: 生成所有cache (shader + atlas + perlin + mesh) (#7658删除worley)
# #1631 B4: 增量重建 — HLSL(FNV-1a内容寻址)/GL(SHA-1源码+驱动指纹)/
# atlas(MAGIC+VERSION+布局)/perlin(FCPL v1)/mesh(FCMS v3) 全部自带失效校验，
# 命中即跳过重编，源码变更按内容精确失效。不再 rm -rf .cache 全量重建。
# #1632: shader 源码外部化 — 安装包打进 fpk/res.fpk (虚拟路径 res/shaders/)。
# 开发树零复制, 运行期直读项目根 res/shaders。
# cache 预热步骤保留(源码同样直读项目res)。
# #1764: 由 TARGET POST_BUILD 改为 OUTPUT stamp + DEPENDS(fcc + shader源) 的
# custom_target — MSBuild 命令行构建中 PostBuildEvent/POST_BUILD 每次必跑
# (即使零变更也会重跑 cache 生成); stamp 形式可被增量判定,
# fcc.exe 与 shaders 均未变时整步跳过。fcc 变更(重链接)后仍自动刷新。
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
    # 闭包; 安装后运行期按需生成 cache, 无需此步。
    add_custom_target(fcc_runtime_cache ALL
        DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/fcc_runtime_cache.stamp")

# backward.cpp: MinGW 用，MSVC 用自己的 SEH 处理
if(NOT MSVC)
    target_sources(fcc PRIVATE src/backward.cpp)
endif()

# ---- fcc 主源(渲染/主循环/设备, DX11唯一 #10086) ----
# #3114: main_startup.cpp = mainImpl 启动段纯搬运拆出(docs/refine1.md §6)
#        main_frame_input.cpp / main_frame_diag.cpp = 主循环消息泵+输入/帧时序诊断段拆出
# #3313: main_frame_pre.cpp = 主循环帧头/pre/plugin段拆出(refine3项19第6弹)
#        main_frame_media.cpp = 媒体pending/动画tick/FBX查看器段拆出
#        main_frame_ui.cpp = UI交互休眠门/导航/ImGui建帧/物理段拆出
target_sources(fcc PRIVATE src/main_dx11.cpp src/main_startup.cpp src/main_frame_input.cpp src/main_frame_diag.cpp src/main_frame_pre.cpp src/main_frame_media.cpp src/main_frame_ui.cpp src/gen_warmup_dx11.cpp src/render_backend_dx11.cpp src/dx11_context.cpp src/scene_snapshot.cpp src/dx11_slot_audit.cpp src/warp_boot.cpp src/gpu_profiler.cpp src/lock_stats.cpp src/dx11_ripples.cpp src/dx11_sky.cpp src/dx11_ocean.cpp src/dx11_ocean_fft.cpp src/dx11_ocean_grid.cpp src/dx11_worley.cpp src/dx11_sway.cpp src/dx11_ornament.cpp src/fx_curve_mask.cpp src/sway_recog_gpu.cpp src/log.cpp src/shader_manager.cpp src/hot_reload.cpp src/softbody_gpu_dx11.cpp src/self_installer.cpp)

# ============================================================================
# #2913 序5(docs/refine1.md §2-5): fcc 的 unity 排除面
# ----------------------------------------------------------------------------
# 这些源把 .cpp/.inc 当实现体 #include —— unity 拼 TU 后其 static/文件作用域
# 符号重定义：dx11_sky.cpp(711/840/844/849/853/858 六个 .inc)、
# dx11_ocean_fft.cpp(38+46 同一 .inc 两次)、self_installer.cpp:1795、
# ucl_hash/HashTables.cpp:3。
# 默认形态按 §2-5 字面要求把所在目标(fcc)整体排除出 unity；
# FCC_UNITY_BUILD_FCC=ON 时改为逐文件排除，其余 fcc TU 仍参与 unity（对照实测
# 与重定义结论见 commit message）。
# ============================================================================
set_source_files_properties(
    src/dx11_sky.cpp src/dx11_ocean_fft.cpp src/self_installer.cpp
    src/ucl_hash/HashTables.cpp PROPERTIES SKIP_UNITY_BUILD_INCLUSION TRUE)
if(FCC_UNITY_BUILD AND NOT FCC_UNITY_BUILD_FCC)
    set_target_properties(fcc PROPERTIES UNITY_BUILD FALSE)
endif()

# ---- 引擎核心 L2/L3 (refine-plan P0: Object/ClassDB/Node/WorldTree/RPC) ----
target_sources(fcc PRIVATE
    src/engine/object.cpp       # 对象基类: 属性反射 + Signal(深度限8)
    src/engine/class_db.cpp     # 类注册表(闭包工厂, fcc.node:create 底层)
    src/engine/node.cpp         # 场景树节点(deferred结构变更/寻址/dirty传播)
    src/engine/world_tree.cpp   # 单根场景图 "/world" + stepFrame 分相
    src/engine/engine_rpc.cpp   # JSON RPC 通道 + Env 桥(host ABI v46/lua/debug-server)
    src/engine/ui_node.cpp      # P1: UiNode + 8类控件(retained树+immediate绘制)
)

# ---- 粒子系统 + 程序化贴图系统 ----
target_sources(fcc PRIVATE
    src/cache_paths.cpp
    src/particle/procedural_textures.cpp
    src/particle/procedural_textures2.cpp
    src/particle/procedural_textures3.cpp
    src/particle/procedural_textures4.cpp
    src/particle/procedural_textures5.cpp
    src/particle/procedural_textures6.cpp  # #2605: 器物10变体程序化纹理
    src/particle/procedural_textures7.cpp  # #2662: 器物10变体专用结构化法线贴图
    src/particle/procedural_meshes2.cpp
    src/particle/procedural_meshes3.cpp
    src/particle/procedural_meshes4.cpp  # #2605: 器物10种程序化3D mesh
    src/particle/particle_system.cpp
    src/particle/particle_textures.cpp
    src/particle/particle_ui.cpp
    src/particle/particle_mesh.cpp
    src/particle/particle_artifacts.cpp  # #2605: 器物类型注册bootstrap+密度活接
    src/particle/skin_gpu.cpp
    src/particle/mesh_cut_gpu.cpp  # #2605风主#12343: GPU mesh任意切割独立模块
    src/particle/particle_collision.cpp
    src/particle/firework_sfx.cpp
    src/particle/insect_config.cpp
    src/particle/particle_registry.cpp  # #1815: 动态变体注册表+particle rpc域
    src/particle/particle_scene_models.cpp  # #2772: 导入3D模型统一管线资产(gpu_scene)
    src/particle/particle_import.cpp  # #2432: 特效面板导入向导(fbx/glb→动态粒子类型)
    src/ui_automation.cpp  # 通用ImGui UI自动化(debug-server ui.query/input)
    src/particle/m2p_cache.cpp  # #1873(风主#8774): model_to_particle磁盘缓存
    src/particle/lua_pipeline.cpp  # #2077: Lua自注册渲染/计算管线(xgl域)
    src/sfx_file.cpp  # #2077: 通用文件音频播放(WAV/OGG/MID→XAudio2+midiOut, audio域)
    src/plugins/midi_parser.cpp  # #9602: SMF解析(sfx_file MIDI播放; 与mpv插件各编译一份)
)
# 粒子系统后端: DX11计算管线实现(#10086 GL参考实现已随GL链移除)
target_sources(fcc PRIVATE
    src/particle/particle_system_dx11.cpp
    src/particle/particle_system_dx11_render.cpp  # E(#2171): render/雨/水波/FXAA/诊断
)
message(STATUS "Particle system: enabled (pure GPU compute shader + procedural textures)")

if(WIN32)
    target_sources(fcc PRIVATE src/platform_win32.cpp)
    target_sources(fcc PRIVATE src/tray_icon.cpp)   # (#3415) 系统托盘+桌面快捷方式
    target_sources(fcc PRIVATE src/autostart.cpp)   # (#16627) 登录自启动注册(HKCU/HKLM+UAC提权)
endif()

if(WIN32)
    if(MSVC AND EXISTS "${RC_FILE}")
        target_sources(fcc PRIVATE "${RC_FILE}")
    elseif(EXISTS "${RC_OUTPUT}")
        target_sources(fcc PRIVATE "${RC_OUTPUT}")
    endif()
endif()

target_include_directories(fcc PRIVATE src src/plugins src/particle 3rd)
# build 目录: configure_file 产物 (version / rc)
target_include_directories(fcc PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
# 版本信息源文件（configure_file 生成，版本变更时仅重编译此文件）
target_sources(fcc PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/fcc_version_gen.cpp")

# ============================================================================
# #2913 序4(docs/refine1.md §2-4): 预编译头 PCH
# ----------------------------------------------------------------------------
# src/fcc_pch.h 覆盖 windows.h(122 文件直含)/imgui.h(42)/nlohmann/json.hpp(43)/
# d3d11.h(18) 等重头 — fcc 的 C++ TU 各解析一遍，PCH 后只编译一次。
# · CMake 生成 cmake_pch.cxx(/Yc) 并给每个 TU 注入 /Yu + /FI cmake_pch.hxx。
# · miniz .c（C 源）用 COMPILE_LANGUAGE genex 排除：PCH 含 C++ only 头。
# · installer_stub/fcc_cli/插件不启用（TU 数少，且 stub 要求零依赖最小体积）。
# ============================================================================
target_precompile_headers(fcc PRIVATE $<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/src/fcc_pch.h>)

# 安装包外壳 + ZIP (miniz raw DEFLATE)。外壳 exe 收成字节数组链进 fcc,
# makeInstaller 写出 [stub][ZIP]。miniz 的 zip 容器不用, 只编 deflate/inflate。
if(WIN32)
    set(_fcc_miniz_srcs
        3rd/miniz/miniz.c
        3rd/miniz/miniz_tdef.c
        3rd/miniz/miniz_tinfl.c)
    set_source_files_properties(${_fcc_miniz_srcs} PROPERTIES
        COMPILE_DEFINITIONS "MINIZ_NO_ARCHIVE_APIS;MINIZ_NO_STDIO;MINIZ_NO_TIME;MINIZ_NO_ZLIB_COMPATIBLE_NAMES")
    add_executable(installer_stub WIN32
        src/installer_stub.cpp
        src/setup_zip.cpp
        ${_fcc_miniz_srcs})
    target_include_directories(installer_stub PRIVATE src 3rd)
    # #2523: GetFileVersionInfoExW (MSIX 引导器版本对比)
    target_link_libraries(installer_stub PRIVATE version)
    if(RC_FILE AND EXISTS "${RC_FILE}")
        target_sources(installer_stub PRIVATE "${RC_FILE}")
    endif()
    set_property(TARGET installer_stub PROPERTY EXCLUDE_FROM_ALL TRUE)
    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/installer_stub_bytes.cpp"
        COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/scripts/gen_stub_bytes.py"
                "$<TARGET_FILE:installer_stub>"
                "${CMAKE_CURRENT_BINARY_DIR}/installer_stub_bytes.cpp"
        DEPENDS installer_stub "${CMAKE_CURRENT_SOURCE_DIR}/scripts/gen_stub_bytes.py"
        COMMENT "Embedding installer stub bytes"
        VERBATIM)
    # #2413(风主令): stub 先封印再嵌入 — 目标级依赖保证 POST_BUILD 封印
    # 先于 gen_stub_bytes 执行; 运行期 stub 自校验(安装/分享程序外壳)。
    add_dependencies(installer_stub selfseal)
    target_compile_definitions(installer_stub PRIVATE $<$<CONFIG:Release>:FCC_SELF_SEAL=1>)
    add_custom_command(TARGET installer_stub POST_BUILD
        COMMAND "$<TARGET_FILE:selfseal>" seal "$<TARGET_FILE:installer_stub>" $<CONFIG>
        COMMENT "Self-sealing installer_stub.exe (MD5, $<CONFIG>)"
        VERBATIM)
    target_sources(fcc PRIVATE
        src/setup_zip.cpp
        ${_fcc_miniz_srcs}
        "${CMAKE_CURRENT_BINARY_DIR}/installer_stub_bytes.cpp")
endif()
target_link_libraries(fcc PRIVATE imgui nlohmann_json::nlohmann_json)
# Clipper2: 多边形布尔运算 (#1702 线框合并/去重)
target_link_libraries(fcc PRIVATE clipper2)
# AnimatedGIF: GIF 动画解码/播放
target_link_libraries(fcc PRIVATE animated_gif)
# LibRaw: RAW 数码底片解码(CR3/NEF/ARW/DNG/RAF..., LGPL-2.1, 静态链接未修改源码)
target_link_libraries(fcc PRIVATE libraw)
target_link_libraries(fcc PRIVATE psd_sdk)
# ufbx: FBX 解析（网格/蒙皮/骨骼动画, #1773）
target_link_libraries(fcc PRIVATE ufbx)
# (#3038) Argon2id 密钥派生 (#3038加密体系)
target_link_libraries(fcc PRIVATE argon2)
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

    target_link_libraries(fcc PRIVATE d3d11 dxgi dcomp d3dcompiler ole32 oleaut32 shlwapi shell32)
    message(STATUS "Link libs: d3d11 dxgi dcomp")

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
endif()

# #2413(风主令): Release 运行期自校验 — fcc.exe 链接后封印(MD5 代码段)。
# stub(installer_stub) 先于本目标封印并嵌入(gen_stub_bytes 目标级依赖
# 保证 POST_BUILD 先跑); FCC_SELF_SEAL 仅 Release 定义 → Debug/RelWithDebInfo
# 不封印不校验。
add_dependencies(fcc selfseal)
target_compile_definitions(fcc PRIVATE $<$<CONFIG:Release>:FCC_SELF_SEAL=1>)
# 经典CRT API(getenv/sscanf/fopen/strtok/swscanf)为项目有意使用(边界自管),
# 与测试目标/aom/installer既有策略一致, 消除C4996弃用噪声。
target_compile_definitions(fcc PRIVATE _CRT_SECURE_NO_WARNINGS)
add_custom_command(TARGET fcc POST_BUILD
    COMMAND "$<TARGET_FILE:selfseal>" seal "$<TARGET_FILE:fcc>" $<CONFIG>
    COMMENT "Self-sealing fcc.exe (MD5, $<CONFIG>)"
    VERBATIM)

# ============================================================================
# fcc_cli: 命令行代理（CONSOLE 子系统）
#   与 FanSeeSee.exe 同目录，将命令行参数传递给 FanSeeSee.exe，
#   通过管道捕获 stdout/stderr 并转发到控制台。
#   (#3494) 产物名 fcc.exe(原 fcc_cli.exe): 主程序改名为 FanSeeSee.exe 后,
#   命令行入口沿用 fcc 命令习惯(风主令)。
# ============================================================================
add_executable(fcc_cli src/fcc_cli.cpp)
set_target_properties(fcc_cli PROPERTIES OUTPUT_NAME "fcc")
if(MSVC)
    set_target_properties(fcc_cli PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
    target_compile_options(fcc_cli PRIVATE /utf-8 /W1 /O2)
    # #2230: 同 fcc — map 走构建目录中间路径（crash_to_callstack.py 对
    # 代理帧的符号化依赖 exe 旁 fcc.map, 由下方 fcc_cli_map_place
    # stamp 拷贝落位）
    target_link_options(fcc_cli PRIVATE
        "$<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:/MAP:${CMAKE_CURRENT_BINARY_DIR}/fcc_cli.link$<CONFIG>.map>"
        "$<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:/MAPINFO:EXPORTS>"
        "$<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:/MAPINFO:LINES>")
endif()

# #2413(风主令): 命令行代理链接后封印 + Release 运行期自校验
add_dependencies(fcc_cli selfseal)
target_compile_definitions(fcc_cli PRIVATE $<$<CONFIG:Release>:FCC_SELF_SEAL=1>)
add_custom_command(TARGET fcc_cli POST_BUILD
    COMMAND "$<TARGET_FILE:selfseal>" seal "$<TARGET_FILE:fcc_cli>" $<CONFIG>
    COMMENT "Self-sealing fcc.exe (cli proxy, MD5, $<CONFIG>)"
    VERBATIM)

# ============================================================================
# FccThumb.dll: Windows 资源管理器缩略图 Shell 扩展 (#1954)
#   IThumbnailProvider COM 组件 — 读 <dir>\.fcc_cache 缩略图缓存, miss 时
#   派生同目录 FanSeeSee.exe --gen-thumb 无头生成。仅依赖系统库（WIC/COM）,
#   静态 CRT, 保持 explorer 进程内零第三方依赖。
# ============================================================================
if(WIN32)
    add_library(FccThumb SHARED
        src/shellext/fcc_thumb_ext.cpp
        src/shellext/fcc_thumb_ext.def)
    if(MSVC)
        set_target_properties(FccThumb PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
        target_compile_options(FccThumb PRIVATE /utf-8 /W3 /O2)
        target_compile_definitions(FccThumb PRIVATE _CRT_SECURE_NO_WARNINGS)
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
# #2913 序3(docs/refine1.md §2-3): 第三方/工具目标警告级别钉回
# ----------------------------------------------------------------------------
# 必须在全部 add_subdirectory/add_library 之后执行（目录级 flag 只在目标创建时
# 生效，事后只能改目标属性）。与 §2-3 清单的实测偏差：
#   · nlohmann_json(:186) = INTERFACE header-only，零编译 TU → 不钉 /W1；
#     若加 INTERFACE /W1 会把链接方(fcc/插件)全部降回 /W1，反而抵消升档。
#   · libavif(:320) = avif_obj(OBJECT)/avif，上游经 avif_enable_warnings
#     INTERFACE /W4 → 只剔除继承项不追加（见上方 avif_obj 块），维持原行为。
#   · libwebp/opus/freetype 上游零自带警告 flag → 纯继承目标，逐个钉回 /W1。
#   · fcc_cli(/W1)、paycrypt(/W3)、selfseal(/W3)、FccThumb(/W3)、mpv/lua/webm/
#     videoenc/dlss 插件(/W1) 保持原显式级别，此处统一规范化以消除 D9025。
#   · json/imgui 等第三方头在 fcc TU 内的 /W3 噪声属 §9 G-5 存量清点范畴，
#     不为其降级主目标也不强行 /wd。
# ============================================================================
fcc_pin_warning_level(/W1
    animated_gif libwebm psd_sdk clipper2 libraw ufbx fastgltf imgui quickjs
    sharpyuv webpdecode webpdspdecode webputilsdecode webpencode webpdsp
    webputils webp webpdecoder webpdemux libwebpmux cpufeatures-webp
    opus freetype
    fcc_cli fcc_mpv_plugin fcc_lua_plugin fcc_webm_plugin
    fcc_videoenc_plugin fcc_dlss_plugin)
fcc_pin_warning_level(/W3 paycrypt selfseal FccThumb)

# ============================================================================
# #2913 序5: 「只让 fcc 参与 unity」形态（FCC_UNITY_BUILD=ON + FCC_UNITY_BUILD_FCC=ON）
# ----------------------------------------------------------------------------
# 实测 unity ON 时第三方/工具目标合并 TU 即报 683 error（LibRaw 跨 TU 宏与成员
# 访问崩坏、avif_obj 的 libyuv Abs C2084 重定义），而 fcc 目标本体在逐文件排除
# (.inc include 源) 后零错误 → 本形态把非 fcc 目标全部排除出 unity，让收益可测。
# ============================================================================
if(FCC_UNITY_BUILD AND FCC_UNITY_BUILD_FCC)
    set(_fcc_non_fcc_targets
        animated_gif clipper2 fastgltf freetype imgui libraw libwebm psd_sdk ufbx
        opus avif avif_obj avif_static sharpyuv webp webpdecoder webpdecode
        webpdemux webpdsp webpdspdecode webpencode webputils webputilsdecode
        libwebpmux cpufeatures-webp FccThumb fcc_cli paycrypt selfseal installer_stub
        fcc_mpv_plugin fcc_lua_plugin fcc_webm_plugin fcc_videoenc_plugin fcc_dlss_plugin)
    foreach(_t ${_fcc_non_fcc_targets})
        if(TARGET ${_t})
            set_property(TARGET ${_t} PROPERTY UNITY_BUILD FALSE)
        endif()
    endforeach()
    unset(_fcc_non_fcc_targets)
endif()

# ============================================================================
# Standalone Installer EXE (#1637 自安装单文件)
#   cmake --build . --target installer  或  build.bat install
# ============================================================================
# 新方式(#1637): fcc.exe 本身即安装程序 — 先把全部需安装文件收集到
# staging 目录(等价已安装布局), 再执行 staging\fcc.exe --installer 生成
# 单文件 fcc-setup-{ver}-x64.exe: 外壳 + ZIP(基础 exe DEFLATE, 资源尾部再 ZIP)。
# 见 src/self_installer.cpp / src/installer_stub.cpp。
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
# #2346: 不得用 if(NOT FCC_VERSION_MAJOR) 判失败 — major 为 "0" 时 (如 0.33.77)
# CMake if() 把 "0" 当 FALSE, NOT 后为 TRUE, 错误回退 1.0.0 → fcc-setup-1.0.0。
# 以正则匹配结果 _iv 判断。
if(_iv)
    set(FCC_VERSION_MAJOR ${CMAKE_MATCH_1})
    set(FCC_VERSION_MINOR ${CMAKE_MATCH_2})
    set(FCC_VERSION_BUILD ${CMAKE_MATCH_3})
else()
    set(FCC_VERSION_MAJOR 1)
    set(FCC_VERSION_MINOR 0)
    set(FCC_VERSION_BUILD 0)
endif()

    set(INSTALLER_STAGING_DIR "${CMAKE_CURRENT_BINARY_DIR}/installer_staging")
    set(INSTALLER_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}")

    # 1. Collect all files into staging directory (= 已安装布局)
    # shaders/i18n/sounds/textures/fcc.jpg/.fcc_cache 打成 fpk/res.fpk,
    # 不再散落复制. GLOB 仅作 DEPENDS 增量触发.
    # #2194: CONFIGURE_DEPENDS (同#1771) — 无此项时GLOB冻结在旧configure结果,
    # res文件删除(ps_fxaa.hlsl)后仍写进DEPENDS → MSBuild报MSB8064且增量判定失效.
    file(GLOB_RECURSE FCC_INSTALLER_RES_FILES CONFIGURE_DEPENDS
         "${CMAKE_CURRENT_SOURCE_DIR}/res/*")
    set(FCC_INSTALLER_RES_DEPS "")
    foreach(_rf IN LISTS FCC_INSTALLER_RES_FILES)
        get_filename_component(_rn "${_rf}" NAME)
        get_filename_component(_re "${_rf}" EXT)
        string(TOLOWER "${_rn}" _rn_l)
        string(TOLOWER "${_re}" _re_l)
        if(_rn_l STREQUAL "fcc.ora" OR _rn_l STREQUAL "fcc.png" OR
           _rn_l STREQUAL "images.png" OR _rn_l STREQUAL "fcc.ico" OR
           _rn_l STREQUAL "resource_msvc.rc" OR _rn_l STREQUAL "resource.rc.in")
            continue()
        endif()
        if(_re_l STREQUAL ".py" OR _re_l STREQUAL ".ora" OR _re_l STREQUAL ".rc")
            continue()
        endif()
        list(APPEND FCC_INSTALLER_RES_DEPS "${_rf}")
    endforeach()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/res/.fcc_cache/fcc.jpg.fcc.json")
        list(APPEND FCC_INSTALLER_RES_DEPS
             "${CMAKE_CURRENT_SOURCE_DIR}/res/.fcc_cache/fcc.jpg.fcc.json")
    endif()
    # #1822: lua脚本staging依赖跟踪 — 旧DEPENDS只列目标+shader+i18n, lua修改
    # 不触发staging重收集(风主#8445实测"安装后报纸毫无变化": staging陈旧12:21
    # 的旧lua被打包安装); 与 res.fpk 同构补文件级DEPENDS
    set(FCC_INSTALLER_LUA_FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/lua/explorer.lua"
        "${CMAKE_CURRENT_SOURCE_DIR}/lua/weather.lua")
    # #2133: DLSS 插件默认不编译不打包 — 仅 FCC_BUILD_DLSS_PLUGIN=ON 时
    # staging 复制; 默认时清理增量staging可能残留的旧 DLL(防进安装包)。
    set(FCC_DLSS_STAGING_CMD
        COMMAND ${CMAKE_COMMAND} -E rm -f "${INSTALLER_STAGING_DIR}/plugins/fcc_dlss_plugin.dll")
    set(FCC_INSTALLER_TARGET_DEPS fcc fcc_cli FccThumb fcc_mpv_plugin fcc_lua_plugin fcc_webm_plugin fcc_videoenc_plugin)
    if(TARGET fcc_dlss_plugin)
        set(FCC_DLSS_STAGING_CMD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:fcc_dlss_plugin>" "${INSTALLER_STAGING_DIR}/plugins/fcc_dlss_plugin.dll")
        list(APPEND FCC_INSTALLER_TARGET_DEPS fcc_dlss_plugin)
    endif()
    # #3363: QuickJS JS 桥插件 — 3rd/quickjs submodule 存在时默认构建随包;
    # 缺 submodule 目标不存在: staging 清残留不打包(自愈, 同 DLSS 口径)
    set(FCC_JS_STAGING_CMD
        COMMAND ${CMAKE_COMMAND} -E rm -f "${INSTALLER_STAGING_DIR}/plugins/fcc_js_plugin.dll")
    if(TARGET fcc_js_plugin)
        set(FCC_JS_STAGING_CMD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:fcc_js_plugin>" "${INSTALLER_STAGING_DIR}/plugins/fcc_js_plugin.dll")
        list(APPEND FCC_INSTALLER_TARGET_DEPS fcc_js_plugin)
    endif()
    # #1916(风主#8833): 扩展包不再纳入安装器 — 旧#1873R8镜像逻辑已移除,
    # 安装包不带extensions目录(扩展仅随开发构建build\Release本体部署)。
    add_custom_command(
        OUTPUT "${INSTALLER_STAGING_DIR}/FanSeeSee.exe.stamp"
        # #2020(风主"res整个目录不应额外打包, res.fpk已包含全部"): 清理旧
        # 逐文件复制时代(#1632前)残留的 staging 目录 — shaders/i18n 死文件
        # 会被 --installer 全量收集与 fpk/res.fpk 双重打包(且为已失效旧
        # 结构路径)。staging 增量收集从不自清, 此处每次打包自愈。
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${INSTALLER_STAGING_DIR}/shaders"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${INSTALLER_STAGING_DIR}/i18n"
        # (#3494) 改名前旧产物残留(增量收集不自清): 旧代理 fcc_cli.exe 及其 map
        COMMAND ${CMAKE_COMMAND} -E rm -f "${INSTALLER_STAGING_DIR}/fcc_cli.exe"
        COMMAND ${CMAKE_COMMAND} -E rm -f "${INSTALLER_STAGING_DIR}/fcc_cli.map"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${INSTALLER_STAGING_DIR}/plugins"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${INSTALLER_STAGING_DIR}/lua"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${INSTALLER_STAGING_DIR}/fpk"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${INSTALLER_STAGING_DIR}/include"
        # (#3494) 主程序 FanSeeSee.exe + 命令行代理 fcc.exe(产物名见 target OUTPUT_NAME)
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:fcc>" "${INSTALLER_STAGING_DIR}/$<TARGET_FILE_NAME:fcc>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:fcc_cli>" "${INSTALLER_STAGING_DIR}/$<TARGET_FILE_NAME:fcc_cli>"
        # #1954: 资源管理器缩略图 Shell 扩展（随安装分发, installThread 注册）
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:FccThumb>" "${INSTALLER_STAGING_DIR}/FccThumb.dll"
        # #1923: map.hash(FanSeeSee.map 指纹)随安装包分发 — 崩溃报告读取它记录
        # map_hash 行, 符号化端据此确定 MAP 正确。
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE_DIR:fcc>/map.hash" "${INSTALLER_STAGING_DIR}/map.hash"
        # #9662: FanSeeSee.map(Release 符号表)staging 收集 — makeInstaller 打包时
        # 压缩为 .lz(LZMS ~8.4%), 安装时解压还原到安装目录, 供崩溃
        # 报告符号化为人类可读调用栈(crashrep::symbolizeText)。
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE_DIR:fcc>/$<TARGET_FILE_BASE_NAME:fcc>.map"
                "${INSTALLER_STAGING_DIR}/$<TARGET_FILE_BASE_NAME:fcc>.map"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/res/fcc.ico" "${INSTALLER_STAGING_DIR}/fcc.ico"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" "${INSTALLER_STAGING_DIR}/LICENSE"
        # README/第三方许可清单 随安装器分发(关于页第三方许可按钮运行期读取
        # <exe>/THIRD_PARTY_LICENSES.md, 不编译进 exe 防文档漂移)
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/README.md" "${INSTALLER_STAGING_DIR}/README.md"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/3rd/THIRD_PARTY_LICENSES.md" "${INSTALLER_STAGING_DIR}/THIRD_PARTY_LICENSES.md"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:fcc_mpv_plugin>" "${INSTALLER_STAGING_DIR}/plugins/fcc_mpv_plugin.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:fcc_webm_plugin>" "${INSTALLER_STAGING_DIR}/plugins/fcc_webm_plugin.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:fcc_videoenc_plugin>" "${INSTALLER_STAGING_DIR}/plugins/fcc_videoenc_plugin.dll"
        # libmpv-2.dll 打包进安装程序(尾部 ZIP 压缩) — 安装即提取到 plugins/,
        # 向导不再联网下载; 源=3rd/mpv(build.bat fetch_libmpv.bat 保证存在,
        # 缺失则 fetch 已失败中止构建, 此处直接报错不出残缺包)
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/3rd/mpv/libmpv-2.dll"
                "${INSTALLER_STAGING_DIR}/plugins/libmpv-2.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:fcc_lua_plugin>" "${INSTALLER_STAGING_DIR}/plugins/fcc_lua_plugin.dll"
        ${FCC_JS_STAGING_CMD}   # #3363: fcc_js_plugin.dll(QuickJS, 目标存在=复制/缺失=清残留)
        # #2100/#2133: DLSS/DLAA 插件 — 默认(FCC_BUILD_DLSS_PLUGIN=OFF)
        # 清理staging残留不打包; 显式开启时复制(见 FCC_DLSS_STAGING_CMD)
        ${FCC_DLSS_STAGING_CMD}
        # #2059: 插件API头文件随安装器分发(include/fcc_plugin_api.h) — 设置
        # 「扩展」页插件API文本运行期读取, 不再编译进 exe(消除文档漂移)
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/src/plugins/fcc_plugin_api.h"
                "${INSTALLER_STAGING_DIR}/include/fcc_plugin_api.h"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/lua/explorer.lua" "${INSTALLER_STAGING_DIR}/lua/explorer.lua"
        # #3432: 歌词下载已迁外部扩展 fcc-extension-lrc-download(本地扩展/市场安装),
        # 清理staging残留的旧内置脚本(增量收集不自清)
        COMMAND ${CMAKE_COMMAND} -E rm -f "${INSTALLER_STAGING_DIR}/lua/lrc_download.lua"
        # #2549: 纸片粒子已C++/HLSL原生实现, 清理staging残留的旧papers脚本
        # (staging增量收集不自清, 不删则死文件随安装包分发且被auto-load执行)
        COMMAND ${CMAKE_COMMAND} -E rm -f "${INSTALLER_STAGING_DIR}/lua/particle-papers.lua"
        # #2133: 实时天气预报扩展(open-meteo 驱动天气系统实时模拟)
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/lua/weather.lua" "${INSTALLER_STAGING_DIR}/lua/weather.lua"
        COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/scripts/pack_fpk.py"
                "${CMAKE_CURRENT_SOURCE_DIR}/res"
                "${INSTALLER_STAGING_DIR}/fpk/res.fpk"
        COMMAND ${CMAKE_COMMAND} -E touch "${INSTALLER_STAGING_DIR}/FanSeeSee.exe.stamp"
        DEPENDS ${FCC_INSTALLER_TARGET_DEPS}
        DEPENDS fcc_map_hash
        DEPENDS fcc_cli_map_place
        DEPENDS ${FCC_INSTALLER_RES_DEPS}
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/plugins/fcc_plugin_api.h"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/README.md"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/3rd/THIRD_PARTY_LICENSES.md"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/3rd/mpv/libmpv-2.dll"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/scripts/pack_fpk.py"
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
            /nologo /O2 /MT /W3 /utf-8 /EHsc /D_CRT_SECURE_NO_WARNINGS /D_UNICODE /DUNICODE
            /DFCC_SELF_SEAL
            /I"${CMAKE_CURRENT_SOURCE_DIR}/src"
            /DFCC_APP_VERSION=L\"${FCC_VERSION_MAJOR}.${FCC_VERSION_MINOR}.${FCC_VERSION_BUILD}\"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/fcc_uninstaller.cpp"
            "${CMAKE_CURRENT_BINARY_DIR}/fcc_uninst_icon.res"
            /link /out:"${INSTALLER_STAGING_DIR}/uninstall.exe"
            /SUBSYSTEM:WINDOWS
            user32.lib shell32.lib ole32.lib advapi32.lib runtimeobject.lib
        # #2413(风主令): 卸载器仅随安装包(Release 产物)构建 — 恒封印+自校验
        COMMAND "$<TARGET_FILE:selfseal>" seal "${INSTALLER_STAGING_DIR}/uninstall.exe" Release
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/fcc_uninstaller.cpp" selfseal
        COMMENT "Building uninstaller EXE"
        VERBATIM
    )

    # 3. Generate single-file installer: staging\fcc.exe --installer <output>
    set(INSTALLER_FILE_NAME "fcc-setup-${FCC_VERSION_MAJOR}.${FCC_VERSION_MINOR}.${FCC_VERSION_BUILD}-x64.exe")
    set(INSTALLER_OUTPUT_FILE "${INSTALLER_OUTPUT_DIR}/${INSTALLER_FILE_NAME}")
    add_custom_target(installer
        DEPENDS "${INSTALLER_STAGING_DIR}/FanSeeSee.exe.stamp"
        DEPENDS "${INSTALLER_STAGING_DIR}/uninstall.exe"
        # #2523: pack via scripts/pack_installer.bat — pre-signs every
        # payload executable and signs the embedded base exe (via the
        # FCC_SIGN_INNER_CMD hook) before generating the setup EXE, so all
        # shipped executables carry an Authenticode signature.
        COMMAND cmd /c "${CMAKE_CURRENT_SOURCE_DIR}/scripts/pack_installer.bat"
                "${INSTALLER_STAGING_DIR}" "${INSTALLER_OUTPUT_FILE}"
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

    message(STATUS "Installer target: cmake --build . --target installer -> ${INSTALLER_FILE_NAME}")

# 2281-P2 / #2677 version bump reconfigure trigger
# The version auto-increment at the top of this file runs at CONFIGURE time.
# Incremental builds skip configure (build.bat) and VS ZERO_CHECK only
# re-runs cmake when CMakeLists.txt itself changed - daily commits do not
# always touch it, so installer packing could reuse a stale version forever.
# Fix: build.bat (installer route) touches this trigger file BEFORE its
# configure step; ZERO_CHECK tracks it via CMAKE_CONFIGURE_DEPENDS, re-runs
# cmake and bumps the version before the installer target builds. The touch
# precedes configure in build.bat so a forced full configure does not bump
# twice. Plain non-installer builds never touch it (no pointless bumps).
set(FCC_VERSION_BUMP_TRIGGER "${CMAKE_CURRENT_BINARY_DIR}/version_bump_trigger")
if(NOT EXISTS "${FCC_VERSION_BUMP_TRIGGER}")
    file(TOUCH "${FCC_VERSION_BUMP_TRIGGER}")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${FCC_VERSION_BUMP_TRIGGER}")

# ============================================================================
# 单元测试目标 (#3107 优化1) — enable_testing/add_test，CI test job 的真实入口
# ----------------------------------------------------------------------------
# 各测试组均为独立 main、纯 CPU（脱 GPU）套件：只链被测 TU，不链 fcc 本体、
# 不引 gtest（#3170 起共 9 个编译型测试 exe + i18n_audit 脚本检查 = 10 项 CTest）。
#   本地: ctest --test-dir build -C Release
#   构建: build.bat（ALL 目标含测试 exe）或 cmake --build . --target fcc_tests
# exe 落在 build/<config>/ 下（仓库根内），i18n 懒加载经祖先探测/cwd 找到
# res/i18n；WORKING_DIRECTORY 设为源码根，测试产物 build_pay_tests/i18n_work
# 与手工 cl 路线同构。
# ============================================================================
enable_testing()

add_executable(fcc_i18n_tests tests/i18n/i18n_tests.cpp src/i18n.cpp)
target_include_directories(fcc_i18n_tests PRIVATE src "${CMAKE_CURRENT_SOURCE_DIR}/3rd/json/single_include")
add_executable(fcc_engine_tests
    tests/engine/engine_tests.cpp
    src/engine/object.cpp
    src/engine/class_db.cpp
    src/engine/node.cpp
    src/engine/world_tree.cpp)
target_include_directories(fcc_engine_tests PRIVATE src src/engine "${CMAKE_CURRENT_SOURCE_DIR}/3rd/json/single_include")

if(MSVC)
    target_compile_definitions(fcc_i18n_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_definitions(fcc_engine_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# #3170 (refine2 P0-3): tests/ 其余 7 组纯 CPU 单测接线 — 各组独立 main、只链
# 被测 TU（TU 清单见各组 README），不链 fcc 本体、不引 gtest。工作目录均从 exe
# 位置或 __FILE__ 派生（build/<config>/*_work、build_pay_tests/*_work），与 cwd
# 无关；WORKING_DIRECTORY 统一源码根，与 i18n/engine 同构。tests/pay 组不纳入
# （LICENSE 保护区）。crypto 组复用既有 argon2 静态库目标（:624，免重复编译）。
add_executable(fcc_compat_tests tests/compat/compat_tests.cpp src/compat.cpp src/svg_geom.cpp)
target_include_directories(fcc_compat_tests PRIVATE src "${CMAKE_CURRENT_SOURCE_DIR}/3rd/json/single_include")

add_executable(fcc_crash_tests tests/crash/crash_tests.cpp src/crash_report.cpp src/net/net_http.cpp)
target_include_directories(fcc_crash_tests PRIVATE src "${CMAKE_CURRENT_SOURCE_DIR}/3rd/json/single_include")
target_compile_definitions(fcc_crash_tests PRIVATE CRASH_TESTS CRASH_CORE_ONLY)

add_executable(fcc_crypto_tests tests/crypto/crypto_tests.cpp src/fcp_crypto.cpp)
target_include_directories(fcc_crypto_tests PRIVATE src "${CMAKE_CURRENT_SOURCE_DIR}/3rd")
target_link_libraries(fcc_crypto_tests PRIVATE argon2 bcrypt)

add_executable(fcc_log_tests tests/log/log_tests.cpp src/log.cpp)
target_include_directories(fcc_log_tests PRIVATE src)
target_compile_definitions(fcc_log_tests PRIVATE LOG_TESTS)

add_executable(fcc_selfinst_tests tests/selfinst/gen_seg_drive_tests.cpp)
target_include_directories(fcc_selfinst_tests PRIVATE src)

add_executable(fcc_updater_tests tests/updater/updater_tests.cpp src/updater.cpp src/net/net_http.cpp src/str_convert.cpp)
target_include_directories(fcc_updater_tests PRIVATE src "${CMAKE_CURRENT_SOURCE_DIR}/3rd/json/single_include")
target_compile_definitions(fcc_updater_tests PRIVATE UPDATER_TESTS UPDATER_CORE_ONLY)

add_executable(fcc_viewer_geom_tests tests/viewer_geom/viewer_geom_tests.cpp)
target_include_directories(fcc_viewer_geom_tests PRIVATE src)

# (#3358) svg_anim 动画轨道核心单测: feTurbulence 内嵌 baseFrequency 动画轨
# (水面涟漪) 提取→求值→覆盖→样式应用 全链程序化验证(svg_anim.cpp 自足依赖)
add_executable(fcc_svg_anim_tests tests/svg_anim/svg_anim_tests.cpp src/svg_anim.cpp)
target_include_directories(fcc_svg_anim_tests PRIVATE src)

if(MSVC)
    target_compile_definitions(fcc_compat_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_definitions(fcc_crash_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_definitions(fcc_crypto_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_definitions(fcc_log_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_definitions(fcc_selfinst_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_definitions(fcc_updater_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_definitions(fcc_viewer_geom_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_definitions(fcc_svg_anim_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

add_test(NAME i18n_parity COMMAND fcc_i18n_tests)
add_test(NAME engine_core COMMAND fcc_engine_tests)
add_test(NAME compat COMMAND fcc_compat_tests)
add_test(NAME crash COMMAND fcc_crash_tests)
add_test(NAME crypto COMMAND fcc_crypto_tests)
add_test(NAME log COMMAND fcc_log_tests)
add_test(NAME selfinst COMMAND fcc_selfinst_tests)
add_test(NAME updater COMMAND fcc_updater_tests)
add_test(NAME viewer_geom COMMAND fcc_viewer_geom_tests)
add_test(NAME svg_anim COMMAND fcc_svg_anim_tests)
set_tests_properties(i18n_parity engine_core compat crash crypto log selfinst updater viewer_geom svg_anim
    PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")

# 伞目标：一次构建全部测试 exe（供 CI/本地显式 --target fcc_tests）
add_custom_target(fcc_tests DEPENDS
    fcc_i18n_tests fcc_engine_tests
    fcc_compat_tests fcc_crash_tests fcc_crypto_tests fcc_log_tests
    fcc_selfinst_tests fcc_updater_tests fcc_viewer_geom_tests fcc_svg_anim_tests)

# #3110 优化5: i18n 键完整性审计纳入 CTest（防再漂移，enable_testing已由#3107启用）
# ----------------------------------------------------------------------------
# 独立检查脚本 scripts/i18n_audit.py（无需编译产物，纯资源校验）；插件子命令版
# = fcc lua scripts/i18n_audit.lua（走 PluginHost::tryCommand，不碰 main_dx11.cpp
# argparse 热区）。ctest -R i18n_audit 即守门；CI 见 .github/workflows/ci.yml。
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME i18n_audit
        COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/scripts/i18n_audit.py"
                --root "${CMAKE_CURRENT_SOURCE_DIR}" --limit 0)
    set_tests_properties(i18n_audit PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        FAIL_REGULAR_EXPRESSION "FAIL:")
endif()
