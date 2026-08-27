@echo off
rem #1699 快速增量构建: 只编 fcc 主程序 + 触发 shader cache
cd /d D:\work\fcc\.peng\fix\build_RelWithDebInfo
cmake --build . --config RelWithDebInfo --target fcc -- /nologo /m /p:IgnoreWarnIntDirSharingDetected=true
