
# ============================================================================
# Plugin DLLs: icc_sr_plugin.dll + icc_mpv_plugin.dll
# ============================================================================

# ---- Shared plugin variables ----
set(OPENCV_INCLUDE_DIR "D:/work/opencv/opencv/sources/include")
set(OPENCV_SRC_DIR "D:/work/opencv/opencv/sources")
set(MPV_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rd/mpv")
set(CUDA_LIB_DIR "C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v12.9/lib/x64")

# ============================================================================
# icc_mpv_plugin.dll — Video playback via libmpv
# ============================================================================
set(MPV_PLUGIN_SOURCES
    src/plugins/video_player.cpp
    src/plugins/mpv_plugin_impl.cpp
    src/log.cpp
)
add_library(icc_mpv_plugin SHARED ${MPV_PLUGIN_SOURCES})
target_include_directories(icc_mpv_plugin PRIVATE src 3rd 3rd/mpv/include)
set_target_properties(icc_mpv_plugin PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)

if(MSVC)
    target_compile_options(icc_mpv_plugin PRIVATE /utf-8 /W1 /bigobj)
    add_compile_definitions(NOMINMAX)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
endif()

# Link libmpv
if(EXISTS "${MPV_DIR}/include/mpv/client.h")
    if(MSVC)
        if(EXISTS "${MPV_DIR}/lib/mpv.lib")
            target_link_directories(icc_mpv_plugin PRIVATE "${MPV_DIR}/lib")
            target_link_libraries(icc_mpv_plugin PRIVATE mpv)
        elseif(EXISTS "${MPV_DIR}/lib/libmpv.lib")
            target_link_directories(icc_mpv_plugin PRIVATE "${MPV_DIR}/lib")
            target_link_libraries(icc_mpv_plugin PRIVATE libmpv)
        else()
            target_link_libraries(icc_mpv_plugin PRIVATE "${MPV_DIR}/dll/libmpv-2.dll")
        endif()
    else()
        target_link_directories(icc_mpv_plugin PRIVATE "${MPV_DIR}/lib")
        target_link_libraries(icc_mpv_plugin PRIVATE "${MPV_DIR}/lib/libmpv.dll.a")
    endif()
    message(STATUS "icc_mpv_plugin: libmpv linked")
endif()

if(WIN32)
    target_link_libraries(icc_mpv_plugin PRIVATE dwmapi gdi32 user32 ws2_32)
    if(NOT ICC_USE_DX11)
        find_package(OpenGL REQUIRED)
        if(OPENGL_FOUND)
            target_link_libraries(icc_mpv_plugin PRIVATE ${OPENGL_gl_LIBRARY})
        endif()
    endif()
endif()

# Copy MPV plugin DLL next to exe
add_custom_command(TARGET icc_mpv_plugin POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
    $<TARGET_FILE:icc_mpv_plugin> $<TARGET_FILE_DIR:icc>)

# Copy libmpv-2.dll for the plugin (runtime dependency)
if(EXISTS "${MPV_DIR}/dll/libmpv-2.dll")
    add_custom_command(TARGET icc_mpv_plugin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${MPV_DIR}/dll/libmpv-2.dll" $<TARGET_FILE_DIR:icc>)
endif()

# ============================================================================
# icc_sr_plugin.dll — EDSR super-resolution via OpenCV DNN (+CUDA)
# Only built when ICC_BUILD_SR_PLUGIN=ON (requires OpenCV)
# ============================================================================
if(ICC_BUILD_SR_PLUGIN)
    set(SR_PLUGIN_SOURCES
        src/sr_engine.cpp
        src/plugins/sr_plugin_impl.cpp
        src/log.cpp
    )
    add_library(icc_sr_plugin SHARED ${SR_PLUGIN_SOURCES})
    set_target_properties(icc_sr_plugin PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
    target_compile_definitions(icc_sr_plugin PRIVATE ICC_HAS_OPENCV)
    target_include_directories(icc_sr_plugin PRIVATE src 3rd)

    if(MSVC)
        target_compile_options(icc_sr_plugin PRIVATE /utf-8 /W1 /bigobj)
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
        add_compile_definitions(NOMINMAX)
    endif()

    # Link OpenCV (CUDA preferred)
    if(MSVC)
        set(OPENCV_CUDA_DIR "D:/work/opencv/opencv/sources/build_cuda")
        set(OPENCV_CUDA_LIB_DIR "${OPENCV_CUDA_DIR}/lib/Release")
        set(OPENCV_CUDA_BIN_DIR "${OPENCV_CUDA_DIR}/bin/Release")
        set(OPENCV_MSVC_DIR "D:/work/opencv/opencv/sources/build_msvc")
        set(OPENCV_MSVC_LIB_DIR "${OPENCV_MSVC_DIR}/lib/Release")

        if(EXISTS "${OPENCV_CUDA_LIB_DIR}/opencv_dnn4110.lib")
            set(OPENCV_USE_CUDA TRUE)
            set(OPENCV_DIR ${OPENCV_CUDA_DIR})
            set(OPENCV_LIB_DIR ${OPENCV_CUDA_LIB_DIR})
            set(OPENCV_BIN_DIR ${OPENCV_CUDA_BIN_DIR})
            message(STATUS "icc_sr_plugin: OpenCV (CUDA) ${OPENCV_CUDA_DIR}")
        elseif(EXISTS "${OPENCV_MSVC_LIB_DIR}/opencv_imgcodecs4110.lib")
            set(OPENCV_USE_CUDA FALSE)
            set(OPENCV_DIR ${OPENCV_MSVC_DIR})
            set(OPENCV_LIB_DIR ${OPENCV_MSVC_LIB_DIR})
            message(STATUS "icc_sr_plugin: OpenCV (CPU) ${OPENCV_MSVC_DIR}")
        else()
            set(OPENCV_DIR "")
            message(WARNING "icc_sr_plugin: OpenCV not found")
        endif()

        if(OPENCV_DIR)
            target_include_directories(icc_sr_plugin PRIVATE
                "${OPENCV_INCLUDE_DIR}"
                "${OPENCV_SRC_DIR}/modules/core/include"
                "${OPENCV_SRC_DIR}/modules/imgproc/include"
                "${OPENCV_SRC_DIR}/modules/imgcodecs/include"
                "${OPENCV_SRC_DIR}/modules/dnn/include"
                "${OPENCV_DIR}"
            )
            target_link_directories(icc_sr_plugin PRIVATE "${OPENCV_LIB_DIR}")
            target_link_libraries(icc_sr_plugin PRIVATE
                opencv_dnn4110 opencv_imgcodecs4110 opencv_imgproc4110 opencv_core4110
            )
            if(OPENCV_USE_CUDA)
                target_link_libraries(icc_sr_plugin PRIVATE
                    opencv_cudev4110 opencv_cudaarithm4110 opencv_cudawarping4110
                )
                target_compile_definitions(icc_sr_plugin PRIVATE ICC_OPENCV_CUDA=1)
                target_link_directories(icc_sr_plugin PRIVATE "${CUDA_LIB_DIR}")
                target_link_libraries(icc_sr_plugin PRIVATE
                    cudart cudnn64_9 cublas cufft
                    nppc nppial nppicc nppidei nppif nppig nppim nppist nppisu nppitc npps
                )
            endif()
        endif()
    endif()

    # Copy SR plugin DLL next to exe
    add_custom_command(TARGET icc_sr_plugin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:icc_sr_plugin> $<TARGET_FILE_DIR:icc>)

    # Copy OpenCV DLLs for SR plugin
    if(MSVC AND OPENCV_DIR)
        if(OPENCV_USE_CUDA)
            set(CUDA_BIN_DIR "C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v12.9/bin")
            foreach(_dll cudnn64_9 cudnn_cnn64_9 cudnn_engines_precompiled64_9 cudnn_engines_runtime_compiled64_9 cudnn_graph64_9 cudnn_heuristic64_9 cudnn_ops64_9 cudnn_adv64_9 cudart64_12 cublas64_12 cufft64_11 nppc64_12)
                add_custom_command(TARGET icc_sr_plugin POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${CUDA_BIN_DIR}/${_dll}.dll" $<TARGET_FILE_DIR:icc>)
            endforeach()
            foreach(_mod core imgproc imgcodecs dnn cudev cudaarithm cudawarping)
                add_custom_command(TARGET icc_sr_plugin POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${OPENCV_BIN_DIR}/opencv_${_mod}4110.dll" $<TARGET_FILE_DIR:icc>)
            endforeach()
        else()
            foreach(_mod core imgproc imgcodecs dnn)
                add_custom_command(TARGET icc_sr_plugin POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${OPENCV_BIN_DIR}/opencv_${_mod}4110.dll" $<TARGET_FILE_DIR:icc>)
            endforeach()
        endif()
    endif()
endif()

