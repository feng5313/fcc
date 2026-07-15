
# ============================================================================
# Plugin DLLs: icc_mpv_plugin.dll
# ============================================================================

# ---- Shared plugin variables ----
set(MPV_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rd/mpv")

# ============================================================================
# icc_mpv_plugin.dll — Video playback via libmpv
# ============================================================================
set(MPV_PLUGIN_SOURCES
    src/plugins/video_player.cpp
    src/plugins/mpv_plugin_impl.cpp
    src/plugins/music_cover.cpp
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
