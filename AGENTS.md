保持项目目录整洁，禁止在除了temp、build_* 目录以外的地方生成临时文件！
自动测试必须加--exit-sec 5 参数5秒自动退出！
禁止用 PowerShell Get-Content/Set-Content 无 -Encoding 参数读写含中文的文件（无BOM UTF-8 会被按GBK误读致乱码+JSON结构损坏，fcc.json 事故 2026-08-31）！读写一律显式 -Encoding UTF8，写回用 .NET UTF8Encoding($false) 无BOM！
PowerShell 脚本文件本身必须纯 ASCII（中文用 [char]0xXXXX 码点），否则 .ps1 源码同样被GBK误读解析失败！
