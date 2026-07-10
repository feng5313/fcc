cmake_minimum_required(VERSION 3.14)
project(icc LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Default build type: Release with debug info
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()
message(STATUS "Build type: ${CMAKE_BUILD_TYPE}")

# ---- 编译器检测 ----
if(MSVC)
    message(STATUS "编译器: MSVC ${MSVC_VERSION}")
    # MSVC 特有设置
    add_compile_options(/utf-8)
    add_compile_options(/W1)
    add_compile_options(/bigobj)
    add_compile_options(/Zc:__cplusplus)
    # 防止 Windows.h 定义 min/max 宏干扰 std::min/std::max
    add_compile_definitions(NOMINMAX)
    # Release 优化
    set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} /O2")
    set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "${CMAKE_CXX_FLAGS_RELWITHDEBINFO} /O2 /Zi")
    # RelWithDebInfo 需要明确 /MD
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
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
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/res/icc.ico")
            configure_file("${CMAKE_CURRENT_SOURCE_DIR}/res/icc.ico" "${ICO_DST}" COPYONLY)
        endif()
    else()
        message(WARNING "res/images.png not found - place your icon PNG there and re-run cmake")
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
    src/video_player.cpp
    src/sr_engine.cpp
    src/sr_manager.cpp
)

# MSVC: WIN32子系统需要WinMain入口，但代码用main()
# 设置入口点为mainCRTStartup
if(MSVC)
    set_target_properties(icc PROPERTIES LINK_FLAGS "/ENTRY:mainCRTStartup")
endif()

# backward.cpp: MinGW 用，MSVC 用自己的 SEH 处理
if(NOT MSVC)
    target_sources(icc PRIVATE src/backward.cpp)
endif()

if(ICC_USE_DX11 AND WIN32)
    target_sources(icc PRIVATE src/main_dx11.cpp src/render_backend_dx11.cpp src/dx11_context.cpp src/log.cpp src/gl_helpers.cpp)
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

target_include_directories(icc PRIVATE src 3rd)
# GLFW 头文件始终包含（即使 DX11 模式也需要 GLFWwindow 类型定义）
target_include_directories(icc PRIVATE 3rd/glfw/include)
target_link_libraries(icc PRIVATE imgui)
if(NOT (ICC_USE_DX11 AND WIN32))
    target_link_libraries(icc PRIVATE glfw)
endif()

if(ICC_COMPILE_DEFS)
    target_compile_definitions(icc PRIVATE ${ICC_COMPILE_DEFS})
endif()

# ============================================================================
# OpenCV: 自动检测 CUDA 版 (MSVC) 或 MinGW 版
# ============================================================================
set(OPENCV_INCLUDE_DIR "D:/work/opencv/opencv/sources/include")
set(OPENCV_SRC_DIR "D:/work/opencv/opencv/sources")

if(MSVC)
    # ---- MSVC: 优先使用 CUDA 版 OpenCV (DNN+CUDA)，否则回退 CPU 版 ----
    set(OPENCV_CUDA_DIR "D:/work/opencv/opencv/sources/build_cuda")
    set(OPENCV_CUDA_LIB_DIR "${OPENCV_CUDA_DIR}/lib/Release")
    set(OPENCV_CUDA_BIN_DIR "${OPENCV_CUDA_DIR}/bin/Release")
    set(OPENCV_MSVC_DIR "D:/work/opencv/opencv/sources/build_msvc")
    set(OPENCV_MSVC_LIB_DIR "${OPENCV_MSVC_DIR}/lib/Release")
    set(OPENCV_MSVC_BIN_DIR "${OPENCV_MSVC_DIR}/bin/Release")

    set(CUDA_LIB_DIR "C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v12.9/lib/x64")

    if(EXISTS "${OPENCV_CUDA_LIB_DIR}/opencv_dnn4110.lib" AND EXISTS "${OPENCV_CUDA_LIB_DIR}/opencv_cudaarithm4110.lib")
        # ===== CUDA 版 OpenCV (DNN+CUDA via cuda4dnn) =====
        set(OPENCV_USE_CUDA TRUE)
        set(OPENCV_DIR ${OPENCV_CUDA_DIR})
        set(OPENCV_LIB_DIR ${OPENCV_CUDA_LIB_DIR})
        set(OPENCV_BIN_DIR ${OPENCV_CUDA_BIN_DIR})
        message(STATUS "OpenCV (MSVC+CUDA): ${OPENCV_CUDA_DIR}")
    elseif(EXISTS "${OPENCV_MSVC_LIB_DIR}/opencv_imgcodecs4110.lib")
        # ===== CPU 版 OpenCV 回退 =====
        set(OPENCV_USE_CUDA FALSE)
        set(OPENCV_DIR ${OPENCV_MSVC_DIR})
        set(OPENCV_LIB_DIR ${OPENCV_MSVC_LIB_DIR})
        set(OPENCV_BIN_DIR ${OPENCV_MSVC_BIN_DIR})
        message(STATUS "OpenCV (MSVC CPU): ${OPENCV_MSVC_DIR}")
    else()
        set(OPENCV_USE_CUDA FALSE)
        set(OPENCV_DIR "")
        message(WARNING "OpenCV MSVC not found")
    endif()

    if(OPENCV_DIR)
        target_include_directories(icc PRIVATE
            "${OPENCV_INCLUDE_DIR}"
            "${OPENCV_SRC_DIR}/modules/core/include"
            "${OPENCV_SRC_DIR}/modules/imgproc/include"
            "${OPENCV_SRC_DIR}/modules/imgcodecs/include"
            "${OPENCV_SRC_DIR}/modules/dnn/include"
            "${OPENCV_DIR}"
        )
        target_link_directories(icc PRIVATE "${OPENCV_LIB_DIR}")
        target_link_libraries(icc PRIVATE
            opencv_dnn4110
            opencv_imgcodecs4110
            opencv_imgproc4110
            opencv_core4110
        )
        target_compile_definitions(icc PRIVATE ICC_HAS_OPENCV)

        if(OPENCV_USE_CUDA)
            # 链接 CUDA 模块
            target_link_libraries(icc PRIVATE
                opencv_cudev4110
                opencv_cudaarithm4110
                opencv_cudawarping4110
            )
            target_compile_definitions(icc PRIVATE ICC_OPENCV_CUDA=1)
            # CUDA 运行时库
            target_link_directories(icc PRIVATE "${CUDA_LIB_DIR}")
            target_link_libraries(icc PRIVATE
                cudart
                cudnn64_9
                cublas
                cufft
                nppc nppial nppicc nppidei nppif nppig nppim nppist nppisu nppitc npps
            )
            # 复制 CUDA DLLs
            set(CUDA_BIN_DIR "C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v12.9/bin")
            foreach(_dll cudnn64_9 cudnn_cnn64_9 cudnn_engines_precompiled64_9 cudnn_engines_runtime_compiled64_9 cudnn_graph64_9 cudnn_heuristic64_9 cudnn_ops64_9 cudnn_adv64_9 cudart64_12 cublas64_12 cufft64_11 nppc64_12)
                add_custom_command(TARGET icc POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${CUDA_BIN_DIR}/${_dll}.dll" $<TARGET_FILE_DIR:icc>)
            endforeach()
            # 复制 CUDA OpenCV DLLs
            foreach(_mod core imgproc imgcodecs dnn cudev cudaarithm cudawarping)
                add_custom_command(TARGET icc POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${OPENCV_BIN_DIR}/opencv_${_mod}4110.dll" $<TARGET_FILE_DIR:icc>)
            endforeach()
        else()
            # CPU 版: 仅复制基础 DLLs
            foreach(_mod core imgproc imgcodecs dnn)
                add_custom_command(TARGET icc POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${OPENCV_BIN_DIR}/opencv_${_mod}4110.dll" $<TARGET_FILE_DIR:icc>)
            endforeach()
        endif()
    endif()
else()
    # ---- MinGW: 使用 MinGW 版 OpenCV ----
    set(OPENCV_MINGW_DIR "D:/work/opencv/opencv/sources/build_mingw")
    set(OPENCV_LIB_DIR "${OPENCV_MINGW_DIR}/lib")
    set(OPENCV_BIN_DIR "${OPENCV_MINGW_DIR}/bin")
    
    if(EXISTS "${OPENCV_LIB_DIR}/libopencv_imgcodecs4110.dll.a")
        target_include_directories(icc PRIVATE
            "${OPENCV_INCLUDE_DIR}"
            "${OPENCV_SRC_DIR}/modules/core/include"
            "${OPENCV_SRC_DIR}/modules/imgproc/include"
            "${OPENCV_SRC_DIR}/modules/imgcodecs/include"
            "${OPENCV_SRC_DIR}/modules/dnn/include"
            "${OPENCV_MINGW_DIR}"
        )
        target_link_directories(icc PRIVATE "${OPENCV_LIB_DIR}")
        target_link_libraries(icc PRIVATE
            "${OPENCV_LIB_DIR}/libopencv_dnn4110.dll.a"
            "${OPENCV_LIB_DIR}/libopencv_imgcodecs4110.dll.a"
            "${OPENCV_LIB_DIR}/libopencv_imgproc4110.dll.a"
            "${OPENCV_LIB_DIR}/libopencv_core4110.dll.a"
        )
        target_compile_definitions(icc PRIVATE ICC_HAS_OPENCV)
        foreach(_mod core imgproc imgcodecs dnn)
            add_custom_command(TARGET icc POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${OPENCV_BIN_DIR}/libopencv_${_mod}4110.dll" $<TARGET_FILE_DIR:icc>)
        endforeach()
        message(STATUS "OpenCV (MinGW): ${OPENCV_MINGW_DIR} (with DNN)")
    else()
        message(STATUS "OpenCV NOT found")
    endif()
endif()

# ============================================================================
# Windows 系统库
# ============================================================================
if(WIN32)
    target_link_libraries(icc PRIVATE dwmapi gdi32 user32 ws2_32 psapi)
    
    if(NOT MSVC)
        target_link_libraries(icc PRIVATE dbghelp)
        target_link_options(icc PRIVATE -mwindows)
    endif()
    
    if(ICC_USE_DX11)
        target_link_libraries(icc PRIVATE d3d11 dxgi dcomp d3dcompiler)
        message(STATUS "链接: d3d11 dxgi dcomp")
    else()
        find_package(OpenGL REQUIRED)
        if(OPENGL_FOUND)
            target_link_libraries(icc PRIVATE ${OPENGL_gl_LIBRARY})
        endif()
    endif()
endif()

# ============================================================================
# libmpv
# ============================================================================
set(MPV_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rd/mpv")
if(EXISTS "${MPV_DIR}/include/mpv/client.h")
    target_include_directories(icc PRIVATE "${MPV_DIR}/include")
    
    if(MSVC)
        # MSVC: 使用 .lib（通过 gendef/dlltool 生成）
        if(EXISTS "${MPV_DIR}/lib/mpv.lib")
            target_link_directories(icc PRIVATE "${MPV_DIR}/lib")
            target_link_libraries(icc PRIVATE mpv)
            message(STATUS "libmpv: ${MPV_DIR}/lib/mpv.lib")
        elseif(EXISTS "${MPV_DIR}/lib/libmpv.lib")
            target_link_directories(icc PRIVATE "${MPV_DIR}/lib")
            target_link_libraries(icc PRIVATE libmpv)
        else()
            message(STATUS "libmpv: 尝试直接链接DLL（MSVC）")
            target_link_libraries(icc PRIVATE "${MPV_DIR}/dll/libmpv-2.dll")
        endif()
    else()
        target_link_directories(icc PRIVATE "${MPV_DIR}/lib")
        target_link_libraries(icc PRIVATE "${MPV_DIR}/lib/libmpv.dll.a")
    endif()
    
    # Copy DLL next to exe
    add_custom_command(TARGET icc POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${MPV_DIR}/dll/libmpv-2.dll" $<TARGET_FILE_DIR:icc>)
    message(STATUS "libmpv: ${MPV_DIR}")
else()
    message(FATAL_ERROR "libmpv not found in 3rd/mpv/")
endif()
