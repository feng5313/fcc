cmake_minimum_required(VERSION 3.14)
project(icc LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Default build type: Release with debug info
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()
message(STATUS "Build type: ${CMAKE_BUILD_TYPE}")

# Add debug symbols for backward crash reporting
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "${CMAKE_CXX_FLAGS_RELWITHDEBINFO} -g -O2")
set(CMAKE_C_FLAGS_RELWITHDEBINFO "${CMAKE_C_FLAGS_RELWITHDEBINFO} -g -O2")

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
    set(RC_TEMPLATE "${CMAKE_CURRENT_SOURCE_DIR}/res/resource.rc.in")
    set(RC_OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/resource.rc")
    configure_file("${RC_TEMPLATE}" "${RC_OUTPUT}" @ONLY)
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
    src/backward.cpp
)

if(ICC_USE_DX11 AND WIN32)
    target_sources(icc PRIVATE src/main_dx11.cpp src/render_backend_dx11.cpp src/dx11_context.cpp src/log.cpp src/gl_helpers.cpp)
else()
    target_sources(icc PRIVATE src/main.cpp src/log.cpp src/render_backend_opengl.cpp src/gl_helpers.cpp)
endif()

if(WIN32)
    target_sources(icc PRIVATE src/platform_win32.cpp)
endif()

if(WIN32)
    target_sources(icc PRIVATE "${RC_OUTPUT}")
endif()

target_include_directories(icc PRIVATE src 3rd)
# GLFW 头文件始终包含（即使 DX11 模式也需要 GLFWwindow 类型定义）
target_include_directories(icc PRIVATE 3rd/glfw/include)
target_link_libraries(icc PRIVATE imgui)
if(NOT (ICC_USE_DX11 AND WIN32))
    target_link_libraries(icc PRIVATE glfw)
endif()
target_link_libraries(icc PRIVATE dbghelp)

if(ICC_COMPILE_DEFS)
    target_compile_definitions(icc PRIVATE ${ICC_COMPILE_DEFS})
endif()

# OpenCV (MinGW-built C++ SDK)
set(OPENCV_MINGW_DIR "D:/work/opencv/opencv/sources/build_mingw")
set(OPENCV_INCLUDE_DIR "D:/work/opencv/opencv/sources/include")
set(OPENCV_LIB_DIR "${OPENCV_MINGW_DIR}/lib")
set(OPENCV_BIN_DIR "${OPENCV_MINGW_DIR}/bin")

if(EXISTS "${OPENCV_LIB_DIR}/libopencv_imgcodecs4110.dll.a")
    set(OPENCV_SRC_DIR "D:/work/opencv/opencv/sources")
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
    # Copy DLLs next to exe
    add_custom_command(TARGET icc POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${OPENCV_BIN_DIR}/libopencv_core4110.dll" $<TARGET_FILE_DIR:icc>)
    add_custom_command(TARGET icc POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${OPENCV_BIN_DIR}/libopencv_imgproc4110.dll" $<TARGET_FILE_DIR:icc>)
    add_custom_command(TARGET icc POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${OPENCV_BIN_DIR}/libopencv_imgcodecs4110.dll" $<TARGET_FILE_DIR:icc>)
    add_custom_command(TARGET icc POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${OPENCV_BIN_DIR}/libopencv_dnn4110.dll" $<TARGET_FILE_DIR:icc>)
    message(STATUS "OpenCV (MinGW): ${OPENCV_MINGW_DIR} (with DNN)")
else()
    message(STATUS "OpenCV NOT found")
endif()

if(WIN32)
    if(NOT MSVC)
        target_link_options(icc PRIVATE -mwindows)
    endif()
    target_link_libraries(icc PRIVATE dwmapi gdi32 user32 ws2_32 psapi)
    if(ICC_USE_DX11)
        # DX11 后端：不需要 OpenGL，链接 D3D11/DXGI/DComp
        target_link_libraries(icc PRIVATE d3d11 dxgi dcomp)
        target_link_libraries(icc PRIVATE d3dcompiler)
        message(STATUS "链接: d3d11 dxgi dcomp")
    else()
        find_package(OpenGL REQUIRED)
        if(OPENGL_FOUND)
            target_link_libraries(icc PRIVATE ${OPENGL_gl_LIBRARY})
        endif()
    endif()
endif()

# libmpv
set(MPV_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rd/mpv")
if(EXISTS "${MPV_DIR}/include/mpv/client.h")
    target_include_directories(icc PRIVATE "${MPV_DIR}/include")
    target_link_directories(icc PRIVATE "${MPV_DIR}/lib")
    target_link_libraries(icc PRIVATE "${MPV_DIR}/lib/libmpv.dll.a")
    # Copy DLL next to exe
    add_custom_command(TARGET icc POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${MPV_DIR}/dll/libmpv-2.dll" $<TARGET_FILE_DIR:icc>)
    message(STATUS "libmpv: ${MPV_DIR}")
else()
    message(FATAL_ERROR "libmpv not found in 3rd/mpv/ - run setup or clone the dev package")
endif()
