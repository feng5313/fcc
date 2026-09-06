# ============================================================================
# gen-shader-cache fault-tolerant POST_BUILD wrapper (#8319 / #1708)
#
# Why a cmake -P wrapper instead of a direct COMMAND?
#  - #1708: cache prewarming MUST NOT break the build - concurrent GPU/GL
#    context races can crash fcc.exe (exit 2); runtime recompiles on demand,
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
#  旧版把子进程 stderr 原样 message(WARNING) 进控制台 — fcc.exe 的中文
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

execute_process(
    COMMAND "${FCC_EXE}" --gen-shader-cache "${FCC_CACHE_DIR}"
    OUTPUT_FILE "${FCC_CACHE_DIR}/gen_log.txt"
    ERROR_FILE  "${FCC_CACHE_DIR}/gen_err.txt"
    # no RESULT_VARIABLE: child exit code is IGNORED (#1708 fault tolerance;
    # COMMAND_ERROR_IS_ANY is unavailable in some CMake 4.x point releases)
)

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
