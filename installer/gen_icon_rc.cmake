# Generate version+icon .rc/.res for installer & uninstaller EXEs.
# Invoked by the `installer` custom target via `cmake -P`:
#   -DFCC_APP_ICON_SRC=<template .rc.in>
#   -DFCC_SETUP_RC=<output .rc for installer>
#   -DFCC_UNINST_RC=<output .rc for uninstaller>
#   -DFCC_VERSION=1.28.99
#   -DFCC_VERSION_RC=1,28,99,0
#   -DFCC_SRC_ROOT=<absolute source root, for the icon path>
# Template placeholders: @FCC_VERSION@ @FCC_VERSION_RC@ @FCC_SRC_ROOT@
# plus FileDescription/OriginalFilename strings post-replaced per variant.
# Always regenerated: version bumps must reach the EXEs on every install build.
configure_file("${FCC_APP_ICON_SRC}" "${FCC_SETUP_RC}"  @ONLY)
configure_file("${FCC_APP_ICON_SRC}" "${FCC_UNINST_RC}" @ONLY)
# Uninstaller variant: tweak description / original filename (EN + ZH blocks)
file(READ "${FCC_UNINST_RC}" _u)
string(REPLACE "Fan See See Setup" "Fan See See Uninstaller" _u "${_u}")
string(REPLACE "风吹吹安装程序"     "风吹吹卸载程序"            _u "${_u}")
string(REPLACE "fcc-setup"          "fcc-uninstall"            _u "${_u}")
file(WRITE "${FCC_UNINST_RC}" "${_u}")
# Compile both .rc → .res with rc.exe (0 = success).
# Note 1: `cmake -P` script mode has no VS env on PATH — use the absolute
#         RC compiler path passed in from CMakeLists (CMAKE_RC_COMPILER).
# Note 2: pass an explicit "<name>.res" to /fo — rc.exe writes exactly that
#         path (no magic extension handling needed).
string(REGEX REPLACE "\\.rc$" ".res" _setup_res  "${FCC_SETUP_RC}")
string(REGEX REPLACE "\\.rc$" ".res" _uninst_res "${FCC_UNINST_RC}")
execute_process(COMMAND "${FCC_RC}" /nologo /fo "${_setup_res}"  "${FCC_SETUP_RC}"
                RESULT_VARIABLE _r1)
execute_process(COMMAND "${FCC_RC}" /nologo /fo "${_uninst_res}" "${FCC_UNINST_RC}"
                RESULT_VARIABLE _r2)
if(NOT _r1 EQUAL 0 OR NOT _r2 EQUAL 0)
    message(FATAL_ERROR "rc.exe failed for installer icon/version resources "
                        "(setup=${_r1} uninst=${_r2})")
endif()
