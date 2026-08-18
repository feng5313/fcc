@echo off
cd /d D:\work\fcc\.peng\fix >nul 2>&1
git merge master --no-edit > D:\work\fcc\merge_result.txt 2>&1
echo EXITCODE=%ERRORLEVEL% >> D:\work\fcc\merge_result.txt
