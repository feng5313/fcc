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
# ============================================================================

if(NOT DEFINED FCC_EXE OR NOT DEFINED FCC_CACHE_DIR)
    message(FATAL_ERROR "run_gen_shader_cache.cmake: FCC_EXE and FCC_CACHE_DIR must be passed via -D")
endif()

execute_process(
    COMMAND "${FCC_EXE}" --gen-shader-cache "${FCC_CACHE_DIR}"
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE  _err
    # no RESULT_VARIABLE: child exit code is IGNORED (#1708 fault tolerance;
    # COMMAND_ERROR_IS_ANY is unavailable in some CMake 4.x point releases)
)

# Surface child output for diagnosis (stdout on success, stderr always)
if(_out)
    message(STATUS "${_out}")
endif()
if(_err)
    message(WARNING "gen-shader-cache stderr:\n${_err}")
endif()
