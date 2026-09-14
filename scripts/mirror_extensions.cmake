# ============================================================================
# mirror_extensions.cmake — #1873R8(风主#8774): 扩展部署树镜像进installer staging
#
# 用法: cmake -DMIRROR_SRC=<src> -DMIRROR_DST=<dst> -P mirror_extensions.cmake
#   语义(目录镜像, 同shaders的remove+copy方式):
#     · DST先整体删除(根治残留: 已删扩展文件不再被打包);
#     · SRC存在 → 逐文件复制(排除 .git/ 开发期版本库, 安装包不带仓库元数据);
#     · SRC缺席(全新检出未部署扩展) → 清DST后正常返回, 不报错不打包。
#   增量触发: CMakeLists侧 GLOB 文件清单进 staging collect 的 DEPENDS
#   (同shaders政策 — 纯新增文件依赖reconfigure, 已有文件修改必触发)。
# ============================================================================
if(NOT DEFINED MIRROR_SRC OR NOT DEFINED MIRROR_DST)
    message(FATAL_ERROR "mirror_extensions: MIRROR_SRC/MIRROR_DST required")
endif()

file(REMOVE_RECURSE "${MIRROR_DST}")

if(NOT EXISTS "${MIRROR_SRC}")
    message(STATUS "mirror_extensions: SRC缺席, 清DST后跳过: ${MIRROR_SRC}")
    return()
endif()

set(_n 0)
file(GLOB_RECURSE _files RELATIVE "${MIRROR_SRC}" "${MIRROR_SRC}/*")
foreach(_f IN LISTS _files)
    # 排除开发期版本库(.git目录内全部文件; LIST_DIRECTORIES裸目录条目同拦)
    if(_f MATCHES "^\\.git(/|$)")
        continue()
    endif()
    if(IS_DIRECTORY "${MIRROR_SRC}/${_f}")
        continue()
    endif()
    get_filename_component(_d "${_f}" DIRECTORY)
    if(NOT _d STREQUAL "")
        file(MAKE_DIRECTORY "${MIRROR_DST}/${_d}")
    else()
        file(MAKE_DIRECTORY "${MIRROR_DST}")
    endif()
    file(COPY_FILE "${MIRROR_SRC}/${_f}" "${MIRROR_DST}/${_f}" ONLY_IF_DIFFERENT)
    math(EXPR _n "${_n}+1")
endforeach()
message(STATUS "mirror_extensions: ${MIRROR_SRC} -> ${MIRROR_DST} (${_n} files)")
