# tests/pay — 付费体系单元测试（P1/P3/P4）+ P2 篡改演练手册

单测：独立 `main`，不引 gtest，不接入 CMake 主目标。P3 起（风主令 2026-09-13）
付费源码**开发期明文直编 `src/pay/`**（上线 github 前才 seal 加密，开关
`FCC_PAY_SEAL` 见 CMakeLists.txt）；`secrets/plaintext/`
保留为 seal 用明文主档（不入库，剥注释后）。**密封后单测从 secrets/plaintext
源编译**（配方 `build_pay_tests\run_tests_secrets.bat`；pay_tests.cpp include 走
include 路径解析：开发 `/Isrc\pay`，密封 `/Isecrets\plaintext`）。
`/DPAY_TESTS` 暴露 `setClockForTest` / `setPathsForTest` 等测试钩子（交付版不含；
同时禁用 P2 运行期抽查线程，避免测试进程出现后台线程）。

## 单测编译运行（MSVC 环境下，仓库根目录执行）

```bat
rem 需要 MSVC 环境（VS 开发人员命令提示符，或先 call vcvarsall.bat x64）
rem pay_ui.cpp 以 -DPAY_UI_CORE_ONLY 编入（纯逻辑：金额格式化/事件驱动通道
rem 状态机/方案金额；ImGui/Env/i18n 渲染段被编译期裁掉）
rem P4 起加入 pay_channel.cpp + net/net_http.cpp（网关注入/延迟/浏览器钩子
rem 隔离网络；net_http 仅链接不实际调用）
rem #2625 起加入 pay_site.cpp（站点上传/查询; HttpFn 注入隔离网络）
mkdir build_pay_tests 2>nul
cl /nologo /std:c++17 /utf-8 /W3 /EHsc /O2 /MT /DPAY_TESTS /DPAY_UI_CORE_ONLY /D_CRT_SECURE_NO_WARNINGS ^
   /Isrc /Isrc\pay /I3rd\json\single_include ^
   tests\pay\pay_tests.cpp src\pay\pay_core.cpp src\pay\pay_crypto.cpp src\pay\pay_ui.cpp ^
   src\pay\pay_channel.cpp src\pay\pay_creds_master.cpp src\pay\pay_site.cpp src\net\net_http.cpp ^
   /Fe:build_pay_tests\pay_tests.exe /Fo:build_pay_tests\ ^
   /link bcrypt.lib advapi32.lib winhttp.lib ws2_32.lib

build_pay_tests\pay_tests.exe
```

## QR 编码器交叉验证（开发期一次性，P4）

`build_pay_tests\qr_xcheck.py` + `qr_dump.cpp`：本项目手写 byte-mode QR 编码器
（v1~v10、容错 L/M）与 **python qrcode 8.2 参考库**强制同 version/EC/mask
逐模块比对（16 用例全一致）。重跑方式见脚本头部；需 `pip install qrcode`。

```bat
cl /nologo /std:c++17 /utf-8 /W3 /EHsc /O2 /MT /DPAY_TESTS /DPAY_UI_CORE_ONLY /Isrc ^
   build_pay_tests\qr_dump.cpp src\pay\pay_channel.cpp src\pay\pay_crypto.cpp ^
   src\pay\pay_ui.cpp src\pay\pay_core.cpp src\net\net_http.cpp ^
   /Fe:build_pay_tests\qr_dump.exe /Fo:build_pay_tests\ /Isrc\pay /I3rd\json\single_include ^
   /link bcrypt.lib advapi32.lib winhttp.lib
python build_pay_tests\qr_xcheck.py
```

## 开发期 / 上线前 seal 双模式切换（FCC_PAY_SEAL）

| 模式 | 触发 | 行为 |
|------|------|------|
| `OFF`（默认，开发期） | `build.bat <cfg>` | fcc 直编 `src/pay/` 10 明文；`paycrypt genint --plain` 对明文算哈希生成 `pay_integrity.cpp`（master 取 `pay_core.cpp` 内嵌 rcs_k0/k1，不依赖 secrets/） |
| `ON`（上线前 seal） | `build.bat` 探测到 `.enc` 自动注入 | decryptset 解密编译 + genint 密文哈希表（P2 原链路）；任一枚完整性失败→整集降级（静默失效，构建保持绿） |

上线前 seal 步骤（流水线 `tools\payseal\`，全程只用仓库内材料+明文主档）：
① `secrets/plaintext/` 明文主档（剥注释版）→ `python tools\payseal\seal.py`
（derive→strip→encrypt×10[落点交叉校验]→verify×10→roundtrip×10 逐字节；
密钥档 `secrets/pay_master.key` 可由 `tools\payseal\derive_master_key.py`
从仓库落点+内嵌 master 重建，幂等）
② `src/pay/` 删明文只留 `*.enc` + 薄壳 `pay_stub.h`/`pay_channel.h`/`pay_site.h`
③ `build.bat`（自动 `FCC_PAY_SEAL=ON`）全量构建 + 篡改演练（见下；演练②已废）
④ 提交 `.enc`。`build.bat` 的 `PAY_SHARD_B` 注入两模式均无害保留。

- 产物全部落在 `build_pay_tests/`（已被 `.gitignore` 的 `build_*/` 覆盖）。
- 测试使用独立注册表键 `HKCU\Software\fcc_pay_tests` 与 `build_pay_tests\r2_pay.dat` /
  `r3_pay.dat`，**绝不触碰**真实 `HKCU\Software\FanSeeSee` 与 `%LOCALAPPDATA%\fcc\pay.dat`。
- 退出码 0=全过，1=有失败；末行打印 `pay tests: N passed, M failed`。

## P2 工具链（构建加密）

```bat
build_pay_tests\build_paycrypt.bat   :: cl 直编 tools/paycrypt.exe（host 工具）
python tools\payseal\seal.py         :: 密封流水线（derive→strip→encrypt×10→verify×10→roundtrip×10）
python tools\payseal\strip_comments.py :: 剥注释生成 secrets/plaintext 主档（幂等）
python tools\payseal\derive_master_key.py :: 从仓库落点+内嵌master重建密钥档（幂等）
build_pay_tests\paycrypt.exe verify --in src\pay\pay_core.cpp.enc ^
    -a "<CMakeLists _rs_cache_ca 值>" -b "<build.bat PAY_SHARD_B 值>" --stub src\pay\pay_stub.h
```

密钥落点：A=CMakeLists `_rs_cache_ca` / B=build.bat `PAY_SHARD_B` / C=paycrypt 内嵌 /
D=pay_stub.h `kResCacheSalt4[8]` / E=`.enc` 头。全部在仓库内可复原
（诚实声明：提高门槛而非绝对防护）。**密钥明文只存 `secrets/`（不入库、不入日志）。**

## 篡改演练（P2 验收）

预期三态：篡改版 = **无 UI、无 stdout、不退出、CPU<1%**（静默失效循环）；正常版不受影响。
演练观测工具：`build_tamper_test\{findpid,pidpath,winenum,cpudelta}.py`（按确切路径定位进程/
枚举可见窗口/测 10s CPU 增量；`wmic` 在新系统已移除，勿依赖）。演练产物只放
`build_tamper_test/`（`build_*` gitignore 覆盖），演练后清理二进制产物（helper 脚本保留备复跑）。

### 演练①  密文篡改（改 .enc 1 字节 → 重编 → 静默失效）

```bat
cd /d <仓库根>
mkdir build_tamper_test 2>nul
copy src\pay\pay_core.cpp.enc build_tamper_test\pay_core.cpp.enc.bak

rem 翻转密文区 1 字节（偏移 100 落在 GCM 密文区；任何翻转必破 tag）
python -c "p=r'src\pay\pay_core.cpp.enc';d=bytearray(open(p,'rb').read());d[100]^=0xff;open(p,'wb').write(d)"

build.bat            :: 探测 .enc 自动 FCC_PAY_SEAL=ON
rem 构建日志出现: decryptset INTEGRITY FAIL -> full degraded set + genint degraded minimal
rem 注意: 后置 "Ensure .cache" 步骤会运行僵尸 FanSeeSee.exe 永不退出 → 构建卡住。
rem       按确切路径定位杀掉该子进程后构建继续（cache 步骤容错 #1708）：
python build_tamper_test\findpid.py <仓库根>\build\Release\FanSeeSee.exe
rem   （输出 PID；务必先 python pidpath.py <PID> 核对路径=本 worktree，机主其他 FanSeeSee.exe 严禁误杀）
taskkill /f /pid <PID>

copy build\Release\FanSeeSee.exe build_tamper_test\fcc_tampered_enc.exe

copy /y build_tamper_test\pay_core.cpp.enc.bak src\pay\pay_core.cpp.enc   :: 还原密文
python -c "import os;os.utime(r'src\pay\pay_core.cpp.enc')"               :: 关键: bump mtime(copy 保留旧时间戳会被增量构建跳过!)
build.bat            :: 还原正常版（无 INTEGRITY/degraded 输出 + build\pay\pay_core.cpp≈42KB）

rem 观察篡改版：无窗口 / 无 stdout / 不退出（--exit-sec 到点也不退）/ CPU≈0
cd build_tamper_test
start /b fcc_tampered_enc.exe --exit-sec 8 > out.txt 2>&1
ping -n 25 127.0.0.1 >nul
python findpid.py %CD%\fcc_tampered_enc.exe
python winenum.py <PID>        :: visible_windows=0
python cpudelta.py <PID>       :: avg_percent≈0.00%（实测 0.00%）
type out.txt                   :: 应为空（无 stdout）
taskkill /f /pid <PID>
```

### 演练②  运行期标志强制置位（**已废**：`--res-check-now` 现归 updater 白名单参数，
pay 运行期测试钩子已随 PAY_TESTS 退役，2026-11-08）

```bat
build_RelWithDebInfo\RelWithDebInfo\FanSeeSee.exe --res-check-now --exit-sec 40
rem 预期：启动 ~2s 内全部窗口销毁（winenum visible_windows=0）、进程保持存活
rem       不退出（--exit-sec 检查在主线程渲染循环，被重定向后永不执行；实测 115s+ 存活）、
rem       CPU≈0.16%；观测后 taskkill /f /pid <PID>（先 findpid+pidpath 核对路径）
```

### 演练③  正常版回归（不受影响）

```bat
build\Release\FanSeeSee.exe --exit-sec 5     :: 正常显示、5 秒自动退出 exit=0（实测 2026-11-08 ✓）
```

### 清理

```bat
del /q build_tamper_test\*.exe build_tamper_test\*.bak build_tamper_test\*.txt 2>nul
git status     :: 核对 src/pay 仅余 *.enc + 薄壳（pay_stub.h/pay_channel.h/pay_site.h），无密钥/明文泄漏
```

## 覆盖矩阵（单测）

| 组 | 内容 |
|----|------|
| crypto vectors | SHA-256("abc")、HMAC-SHA256 RFC4231 TC2、HKDF RFC5869 TC1、AES-256-GCM 往返/篡改检测/错误密钥 |
| hwid stability | 同机两次派生一致（不比对具体值） |
| billing vectors | 整年阶梯：364/365/729/730/1095 天边界（满 N 年 = N×1800，无上限；不满年 0） |
| payments | 仅年付（固定 1800）：捐赠（账期<365 支付）→ 随机倍率（内部 2~5）跨度 ≤730 天=暂停计费、>730 天=本机本账户永久停止计费；满年正常 anchor+=365；多周期多次付费链 + 持久化重启校验 |
| arbitration | R1 密文/MAC 破坏→R2 仲裁恢复同步；三副本全毁→首装新态 |
| counter rollback | 写回旧 counter 副本→仲裁拒收并重同步 |
| uninstall event | unl 写入后删除期 daysUsed 停止增长；重装恢复增长 |
| clock rollback | 回拨后 days/owe 只增不减（lastRun 峰值） |
| chFail | 395 天（13 个月）badge 门槛 + 提醒延迟 30 天 + 冷却 30 天（无费用冲抵） |
| donation pause freeze | 暂停期内账期冻结（pauseFrom 基准）；期满豁免暂停跨度（anchor 补足）后恢复计费追缴；永久停止（permFree）不恢复 |
| qr encoder (P4) | RS 官方向量 KAT（qrcode 库锚定）；独立解码器往返 v1~v10 L/M（format BCH/双副本、去掩码、zigzag、多块去交织、RS 校验、byte 载荷还原）；finder/timing/dark 结构；容量上限拒绝 |
| rsa/der (P4) | CNG 生成 RSA-2048→RSA3 导出→自建 PKCS#8→解析→自签自验；数据/签名篡改拒绝；DER 截断/错标三态；SPKI/PKCS#8 构造-解析往返 |
| alipay channel (P4) | 事件驱动拆分（start 出码/check 单次真实 query/pollEvent 恒 Pending）：注入网关矩阵——成功链（precreate→查无×2=Unknown→TRADE_SUCCESS 验签 Ok）/start 即终（HTTP≠2xx、传输超时、验签失败）/check 故障（传输超时、500、业务异常、TRADE_CLOSED）；查无交易=Unknown 留页不落账；stop 幂等；订单号唯一；pay_ui 集成=按钮检测落账+单次故障即刻豁免（chFail） |
| paypal mock | FCC_PAY_MOCK_PAYPAL 端到端：start Pending（不开浏览器不监听回环）→ check=模拟即时回跳 → mock 网关 PDT 回显（tx=invoice→SUCCESS 18.00）落账；approveUrl 含 webscr、invoice 为 FCC 前缀 |
| paypal hosted (PDT) | 事件驱动：无 pdt token start 诚实 Fail（setNoDefaultPdtForTest；零网关零浏览器）；webscr URL（return=127.0.0.1 回跳口+rm=1+invoice）；真实回环监听捕获 tx（测试 Winsock 直连注入 kick）→ pollEvent 即刻 cmd=_notify-synch 官方验真四重校验（Completed/mc_gross/mc_currency/invoice）；FAIL/金额不符/invoice 不符/HTTP 500→Fail；无事件 pollEvent 恒 Pending、按钮 check 诚实 Unknown 绝不凭空落账；stop 幂等；浏览器打开失败→Fail；creds JSON 覆盖按钮+token；零配置内嵌默认按钮+默认 PDT 令牌生效（defpdt） |
| pay_ui state machine | 桩注入 ChannelApi 七场景：start 即时 Fail/Timeout→单次故障豁免；注入 Ok→立即落账；check 按钮（置标志→pump 消费）Unknown→留页提示；pollEvent 事件→即刻落账；取消按钮=检测一次未确认→api.stop+关闭；取消但已付（check Ok）→照常落账 |
| order ledger (#11336/#11343/#11348/#11350) | 通道 start 登记持久化 → 启动补检测 settle/detach/keep（含幂等、故障保持 pending）；UI 主动落账后补检测跳过；**PayPal 重启补账**：Transaction Search 按 invoice 回查——Processed+金额币种相符才落账，Denied/Returned/Voided→失联，Pending/查无/OAuth 故障→保持 pending 下次再查，无 REST app 凭据→诚实跳过零调用；**线程纪律（风主令#11343）**：账本注册表 I/O 只在后台/工作线程（启动延迟线程 ledgerRefresh→redetect），渲染线程只读内存快照 ledgerSnapshot（变更增量 upsert 即时可见）；**绑定（风主令#11350）**：记录绑本机硬件ID+账户名摘要（POR2，不兼容旧记录），他机/他账户记录一律读不出 |
| pay site (#2625) | 设备标识规范锚定 sha256(小写账户名+hw16hex)=64小写hex、同参恒定、账户变化即变；仅已结算单上传（pending 剔除）、POST/GET 形态与 URL 断言；本地日配额上传/查询各2次/日（第3次本地拦截零网络）；传输失败(0)回滚不计次；服务器429→quota_hit；查询 count/paid_at 解析；落账异步钩子在测试态禁用（确定性） |
