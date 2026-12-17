# ============================================================================
# gen-shader-cache fault-tolerant POST_BUILD wrapper (#8319 / #1708)
#
# Why a cmake -P wrapper instead of a direct COMMAND?
#  - #1708: cache prewarming MUST NOT break the build - concurrent GPU/GL
#    context races can crash FanSeeSee.exe (exit 2); runtime recompiles on demand,
#    so a failed prewarm is cosmetic, not fatal. -> COMMAND_ERROR_IS_ANY.
#  - #8319: wrapping via `cmd /c "... & exit /b 0"` is unusable in MSBuild
#    CustomBuild lines: quoted paths break cmd /c quote nesting (#1708 tried
#    %-env indirection to dodge that), and MSBuild percent-DECODES "%XX"
#    sequences ("%FCC_CACHE_DIR%": %FC is valid hex -> byte 0xFC 'ü' ->
#    "'üC_CACHE_DIR%' is not recognized"). This script uses neither cmd.exe
#    quoting nor % characters - generator-proof.
#
# Invoked from CMakeLists.txt POST_BUILD as:
#   cmake -DFCC_EXE=<target file> -DFCC_CACHE_DIR=<dir> -P <this script>
#
# #1784R3 (风主 "build.bat 报错且乱码" 根治):
#  旧版把子进程 stderr 原样 message(WARNING) 进控制台 — 主程序的中文
#  日志(dbgPrint)本来就写 stderr, UTF-8 中文经 GBK 控制台显示=乱码;
#  且正常运行日志被贴上 "CMake Warning" 标签 = 看似构建报错。
#  新版: 子进程 stdout/stderr 全部落文件(事后可诊断, 控制台零污染);
#  成功=单行 ASCII STATUS; 仅当缓存目录仍为空(真失败)时 ASCII WARNING
#  (#1708 容错语义保留: 预热失败不阻塞构建, 运行期按需现编)。
# ============================================================================

if(NOT DEFINED FCC_EXE OR NOT DEFINED FCC_CACHE_DIR)
    message(FATAL_ERROR "run_gen_shader_cache.cmake: FCC_EXE and FCC_CACHE_DIR must be passed via -D")
endif()

file(MAKE_DIRECTORY "${FCC_CACHE_DIR}")

# #1869(风主"静默安装不需要手动操作, 不是让你不打印错误!"): fcc退出码语义
#   0 = 成功 | 2 = GPU上下文资源竞争偶发崩溃(#1708容错, 不阻塞构建) |
#   3 = 真实shader编译/链接错误(errorCount>0) — 后者必须阻塞构建!
# 此前子进程退出码被完全忽略(#1708旧注释), 坏shader被静默发布。
execute_process(
    COMMAND "${FCC_EXE}" --gen-shader-cache "${FCC_CACHE_DIR}"
    RESULT_VARIABLE _genRv
    OUTPUT_FILE "${FCC_CACHE_DIR}/gen_log.txt"
    ERROR_FILE  "${FCC_CACHE_DIR}/gen_err.txt"
    # COMMAND_ERROR_IS_ANY unavailable in some CMake 4.x point releases —
    # 改用 RESULT_VARIABLE 手工分派(2容错/3致命/其他=崩溃视同2容错)
)
if(_genRv EQUAL 3)
    message(FATAL_ERROR
        "gen-shader-cache: shader compile/link error(s) detected (exit 3)!\n"
        "See ${FCC_CACHE_DIR}/gen_err.txt and gen_log.txt for driver infoLogs.\n"
        "Fix the shader source before building/installing.")
elseif(NOT _genRv EQUAL 0)
    # 2=资源竞争崩溃, 其他非零=意外崩溃 — #1708容错语义保留(运行期按需现编)
    message(STATUS "gen-shader-cache crashed (exit ${_genRv}) - tolerated (#1708); runtime recompiles on demand")
endif()

# Success check: cache dir must contain produced cache files (gl/ subdir or
# top-level artifacts). Empty dir = genuine prewarm failure -> ASCII-only
# warning (runtime recompiles on demand; never fatal, never mojibake).
file(GLOB _cacheTop "${FCC_CACHE_DIR}/*")
list(FILTER _cacheTop EXCLUDE REGEX "gen_log\\.txt$|gen_err\\.txt$")
if(_cacheTop)
    message(STATUS "shader cache prewarmed -> ${FCC_CACHE_DIR} (child log: gen_log.txt, gen_err.txt)")
else()
    message(WARNING "gen-shader-cache produced no cache files - runtime will compile on demand; see ${FCC_CACHE_DIR}/gen_err.txt")
endif()
