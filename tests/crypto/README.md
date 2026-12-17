# tests/crypto — (#3038) fcc 加密体系单元测试

独立 `main`，不引 gtest、不接 CMake 主目标（同 `tests/compat`、`tests/pay`、
`tests/i18n` 模式）。只链被测最小闭包：`src/fcp_crypto.cpp` +
`3rd/argon2/src/*`（Argon2id 参考实现子集）+ bcrypt（CNG AES-256-GCM）。
工作产物全部位于 `build_pay_tests\crypto_work\`（`build_*` 已 gitignore）。

## 编译运行（MSVC 环境，仓库根目录执行）

```bat
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsall.bat" x64
mkdir build_pay_tests\crypto 2>nul
cl /nologo /std:c++17 /utf-8 /W3 /EHsc /O2 /MT /D_CRT_SECURE_NO_WARNINGS ^
   /DARGON2_NO_THREADS /Isrc /I3rd /I3rd\argon2 /I3rd\argon2\src ^
   tests\crypto\crypto_tests.cpp src\fcp_crypto.cpp ^
   3rd\argon2\src\argon2.c 3rd\argon2\src\core.c 3rd\argon2\src\ref.c ^
   3rd\argon2\src\encoding.c 3rd\argon2\src\blake2\blake2b.c ^
   /Fe:build_pay_tests\crypto_tests.exe /Fo:build_pay_tests\crypto\ /link bcrypt.lib

build_pay_tests\crypto_tests.exe
```

退出码 0=全过，1=有失败；末行打印 `crypto tests: N passed, M failed`。
zip_reader.h 的 DEFLATE 分支引用 stb_image 解压符号，本测试条目恒 STORED，
测试文件内提供空实现满足链接（真实工程由 image_decoder 的 STB_IMAGE_IMPLEMENTATION 提供）。

## 附加模式：E2E 加密档生成

```bat
build_pay_tests\crypto_tests.exe --make-fixture <明文.fcc> <输出.fcc> <密码>
```
把明文 `.fcc` 的全部条目以 `FCE1(slot0)` 重写为全加密容器（`security.bin`
明文头，KDF 降档 t=1/m=1MiB/p=1 以便秒级验证），供真实 `FanSeeSee.exe` 冒烟：
打开该档必须弹密码输入框（看图与编辑器载入路径同口径）。

## 覆盖矩阵

| 组 | 内容 |
|----|------|
| T1 GCM | AES-256-GCM 往返；AAD 参与认证（不一致必拒）；密文/标签篡改检测；错误密钥拒绝；**空明文往返**（CNG 输入/输出指针占位）；`randBytes` 非零且互异 |
| T2 Argon2id | 同参数确定性；密码敏感；salt 敏感；**空密码拒绝**（防"无密码加密"错觉） |
| T3 security.bin | `buildSecurity`/`parseSecurity` 往返逐字段一致（flags/KDF 参数/主槽 salt-nonce-tag/多槽 id-salt-nonce-tag）；`hasMaster`/`findSlot`/`allocSlot`；空/短/坏魔数/截断拒绝 |
| T4 FCE1 负载 | `encryptEntryPayload` 长度=头部+密文+标签；`isEncryptedPayload` 魔数探测与明文不误判；`payloadSlot` 槽号；正确密钥解密无损；缺槽密钥报 `outMissingKey`（弹密码框依据）；错误密钥=认证失败而非缺密钥；篡改拒绝；`plainEntryBytes` 非加密条目透传 |
| T5 会话+容器 | 自建 ZIP(STORED) 容器写 `security.bin`+加密条目；清会话后 `loadDocSecurity` 从磁盘探测（fullEnc/槽表/KDF 参数）；`needsPassword` 仅 fullEnc 未解锁为真；错误密码失败并给出可 i18n 错误串；正确密码解锁→条目解密→`needsPassword` 复位；图层槽未解锁不产出明文、解锁后可解；`markSaved` 后重探测按 salt 保留密钥（免重输）；`transferSession` 另存为免重输；`removeSlotPassword(0)` 复位 fullEnc；无 `security.bin` 容器 false / 非 .fcc 扩展名零开销 |

## verifier 语义（关键契约，勿改回）

`verifier = GCM(key, vNonce, AAD="FCC-VERIFY", 明文=空)` 的 16 字节标签：
密码正确性 = 用派生密钥能否通过该标签认证一次空数据解密。
早期实现把"已知明文"当作密文送进解密（GCM 密文≠明文）→ 正确密码也恒判
"密码错误"，本测试 T5 抓到该根因。AAD 做域分隔，防止与条目负载标签互用。

## 未覆盖（设计取舍）

`buildFcpEntries`/`parseFcp` 的容器级加密写读、`writeFcpSecurityEntry` 与
工具面板交互依赖 avif/webp 编解码与 ImGui，属集成层：真实 `FanSeeSee.exe`
冒烟（`--exit-sec 5` + debug-server 截图）覆盖，输入用上文 `--make-fixture`
产物。
