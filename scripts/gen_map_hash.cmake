# ============================================================================
# gen_map_hash.cmake — #1923: 计算 fcc.map 的 SHA-256 前 8 字节 hex16，
# 写入 exe 旁 map.hash（约 17 字节，随安装包分发；map 本体由 makeInstaller
# 压缩为 fcc.map.lz 进包，安装时解压还原 — 指纹校验对象即解压后的 map）。
#
# 用法: cmake -DFCC_EXE=<fcc.exe 完整路径> -P gen_map_hash.cmake
#
# 数据流: 链接器 /MAP 产出 fcc.map → 本脚本算指纹 → map.hash 进安装包 →
# 安装后崩溃报告(crashrep)读取它记录 map_hash 行 → 符号化端
# (scripts/crash_to_callstack.py / app 内 symbolizeText) 据此确定所用
# fcc.map 与崩溃实例是同一次链接产物。
#
# #2198: 同时按指纹归档本构建专属 map → <exe目录>/crash/maps/<hash>.map。
# 开发目录并行构建高频重链（并行事务总有先后），崩溃到下次启动间常隔
# 一次重链 → 当前 fcc.map 已是新构建的 → 符号化端凭归档取回崩溃构建
# 自己的 map 精确符号化；运行期 pruneArchivedMaps 按 mtime 保留最新
# kKeepMaps(5) 份（风主定量）。归档为原样拷贝（27MB×5 ≈ 140MB 磁盘可承受）。
# ============================================================================
get_filename_component(_dir "${FCC_EXE}" DIRECTORY)
get_filename_component(_name "${FCC_EXE}" NAME_WE)
set(_map "${_dir}/${_name}.map")
set(_out "${_dir}/map.hash")
# #2230: exe↔map 配套铁律 — 链接器 map 只写构建目录中间路径(FCC_LINK_MAP)，
# 本脚本（DEPENDS fcc，仅链接成功后执行）把它拷到 exe 旁再算指纹归档：
# MSVC 链接器先写 map 后写 exe，此前 /MAP 直写 exe 旁，exe 被运行实例锁定
# 时 LNK1168 链接失败、但 map 已被新内容覆盖 → 旧 exe 配新 map = 崩溃报告
# map_hash 指纹失配。copy_if_different 内容相同零拷贝，不扰动 mtime
# （运行期归档裁剪按 mtime 排序）。
if(FCC_LINK_MAP AND EXISTS "${FCC_LINK_MAP}")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${FCC_LINK_MAP}" "${_map}"
        RESULT_VARIABLE _cp_rc)
    if(NOT _cp_rc EQUAL 0)
        message(FATAL_ERROR
                "gen_map_hash: copy '${FCC_LINK_MAP}' -> '${_map}' failed rc=${_cp_rc}")
    endif()
endif()
if(EXISTS "${_map}")
    file(SHA256 "${_map}" _h)
    string(SUBSTRING "${_h}" 0 16 _h16)
    string(TOLOWER "${_h16}" _h16)
    file(WRITE "${_out}" "${_h16}\n")
    # #2198 构建期归档：同指纹同名 → 重复构建天然幂等
    set(_mapsdir "${_dir}/crash/maps")
    file(MAKE_DIRECTORY "${_mapsdir}")
    configure_file("${_map}" "${_mapsdir}/${_h16}.map" COPYONLY)
    message(STATUS "map.hash: ${_h16} -> ${_out} (archived: crash/maps/${_h16}.map)")
else()
    # 无 map 的构建配置(如 RelWithDebInfo 走 PDB) → 空指纹 = 报告无 map_hash
    file(WRITE "${_out}" "")
    message(STATUS "map.hash: (no .map, empty) -> ${_out}")
endif()
