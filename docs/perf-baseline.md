# fcc 四场景性能基线（perf baseline）

refine2 §4 项13（事务 #3188）：`/perf/{idle,locks,threads,wake,gpu}` 五端点（debug_server.cpp，G-6 #3111 设施）的**首批基线数据归档**。本基线是后续一切性能改动（refine2 §4 项14~17）的准入对比条件：每项行为改动须附改动前后同口径对比。

- 基线锚点：分支 `refine2/p2a` @ `e18260641`（main 基 e18260641），fcc v0.35.002 Release（build 2026-12-10 02:41:31）
- 采集日期：2026-12-10
- 采集方式：debug-server RPC/HTTP 驱动（零键鼠操控），每场景稳定后抓取五端点

## 1. 环境

| 项 | 值 |
|---|---|
| CPU | AMD EPYC（Zen3，Family 25 Model 1）48C/96T，基频 ~2.65GHz |
| GPU | NVIDIA（驱动线程 nvwgf2umx.dll） |
| 屏幕 | 3840×2160（viewer.scale=1.0） |
| 窗口形态 | 前台可见 vsync 锁定（presentedFps≈61，四场景同形态；对比前后必须同形态，见 §5） |
| 测试素材 | temp/perf_baseline_imgs/ 10 张 2560×1440 JPEG（噪声+色块纹理，质量90，各 ~220KB；PIL 生成，脚本 temp/gen_perf_imgs.py） |

## 2. 五端点语义速查

| 端点 | 口径 |
|---|---|
| `GET /perf/idle?seconds=12` | 合成基线一次取全：procCpu（全机%/单核%）+ threads + locks（**窗口增量**与竞争率）+ gpu（pass计数）+ frame（presented/loop/lastFrameAge）+ wake（两类延迟分布）。mask 位段 1=cpu 2=threads 4=locks 8=gpu 16=frame 32=wake |
| `GET /perf/gpu` | gpuprof pass 级聚合，3s 滚动窗口：totalMs/frames/ageSec/idleNoRender + passes[{label,ms,hits,hitsPerSec}]。**gpuprof 每4帧采1帧**；`ageSec>1`(idleNoRender=true)=窗口不滚动=无渲染 |
| `GET /perf/locks[?reset=1&window_ms=]` | texture 域全部锁计时快照。独立端点=**进程启动以来累计**（acquires 总数）；/perf/idle 内嵌=窗口增量（acquiresPerSec）。跨场景对比用窗口增量口径 |
| `GET /perf/threads?sample_ms=1000` | 逐线程 CPU 增量（GetThreadTimes）：sumCpuUs/threadCount/top[{tid,role,module,cpuPctCore}] |
| `GET\|POST /perf/wake?source=sync\|screenshot&n=20` | 唤醒延迟探针：sync=mainThreadSync 空任务（主循环 pump 消费）；screenshot=抓帧请求（休眠门唤醒项→首帧 tick）。返回 latency{min/p50Ms/p95Ms/maxMs/avgMs,n}/timeouts |

## 3. 四场景定义

| 场景 | 定义 | 驱动方式（RPC，零键鼠） |
|---|---|---|
| A 空闲态 | viewer 显示测试图，无面板/无粒子/无编辑器，稳定后采集 | `POST /action/editor_exit` + `POST /rpc/particle/clear` 清场 → 静置 3s → `/perf/idle?seconds=12` + 五端点 |
| B 翻页浏览 | 目录浏览模式连续翻页（20 次 next_image @0.8s 间隔，共 ~16.2s），idle 窗口与翻页并行覆盖翻页负载 | `POST /rpc/ui/trigger {"action":"next_image"}` ×20；翻页前 `GET /perf/locks?reset=1` 清零取增量 |
| C 编辑器进出 | `edit_image` 进入编辑器稳定 6s 后采集（编辑器开启态）；另做 5 次进出往返（edit_image+editor_exit @2s 节奏，共 20.2s）取锁累计增量 | `POST /action/edit_image` / `POST /action/editor_exit` |
| D 粒子全开 | 纯 RPC 路径（不开面板）：轮询 `/rpc/particle/info` 至 ready（RPC 访问自动 kick 粒子初始化），加 3 个高负载发射器 type∈{0,8,16}×emitRate=500/s×maxParticles=20000，稳态 ~13818 活粒子后采集 | `POST /rpc/particle/emitters.add {"type":t,"emitRate":500,"maxParticles":20000}` |

场景 D 口径注记：发射器参数键名以 `rpcMakeEmitter`（particle_registry.cpp）为准——`emitRate`/`maxParticles`；**旧键名 `rate`/`max` 会被静默忽略落回默认 30/800**。粒子系统未初始化时 RPC 报 "not ready"，轮询重试即可（无需开面板）。

## 4. 采集命令（可复现）

```bat
:: 0) 生成测试图(一次性) + 启动调试服务
python temp\gen_perf_imgs.py
build\Release\fcc.exe temp\perf_baseline_imgs --debug-server 8620 --no-exit

:: A 空闲态: 清场后静置, 合成基线一次取全 + 五端点
curl -X POST http://127.0.0.1:8620/action/editor_exit
curl -X POST http://127.0.0.1:8620/rpc/particle/clear
curl "http://127.0.0.1:8620/perf/idle?seconds=12" -o idle_idle.json
curl "http://127.0.0.1:8620/perf/gpu" -o idle_gpu.json
curl "http://127.0.0.1:8620/perf/locks" -o idle_locks.json
curl "http://127.0.0.1:8620/perf/threads?sample_ms=1000" -o idle_threads.json
curl "http://127.0.0.1:8620/perf/wake?source=sync&n=20" -o idle_wake_sync.json
curl "http://127.0.0.1:8620/perf/wake?source=screenshot&n=10" -o idle_wake_shot.json

:: B 翻页浏览: 锁清零 → 后台 20 次 next_image@0.8s, 主线程采 12s idle 窗口
curl "http://127.0.0.1:8620/perf/locks?reset=1"
:: (循环) curl -X POST http://127.0.0.1:8620/rpc/ui/trigger -d "{\"action\":\"next_image\"}"  间隔 0.8s ×20
curl "http://127.0.0.1:8620/perf/idle?seconds=12" -o page_idle.json
:: 翻页结束后再抓五端点(locks 累计含翻页期增量)

:: C 编辑器进出: 进入稳定 6s → idle 窗口+五端点; 锁清零 → 5 次往返 → 锁增量
curl -X POST http://127.0.0.1:8620/action/edit_image
curl "http://127.0.0.1:8620/perf/idle?seconds=12" -o editor_open_idle.json
curl "http://127.0.0.1:8620/perf/locks?reset=1"
:: (循环×5) curl -X POST .../action/editor_exit; sleep 2; curl -X POST .../action/edit_image; sleep 2
curl "http://127.0.0.1:8620/perf/locks" -o editor_toggle_locks.json

:: D 粒子全开: 轮询 ready → 3 发射器 → 稳态 10s → idle 窗口+五端点
curl "http://127.0.0.1:8620/rpc/particle/info"   :: 轮询至 ready=true
curl -X POST http://127.0.0.1:8620/rpc/particle/emitters.add -d "{\"type\":0,\"emitRate\":500,\"maxParticles\":20000}"
curl -X POST http://127.0.0.1:8620/rpc/particle/emitters.add -d "{\"type\":8,\"emitRate\":500,\"maxParticles\":20000}"
curl -X POST http://127.0.0.1:8620/rpc/particle/emitters.add -d "{\"type\":16,\"emitRate\":500,\"maxParticles\":20000}"
curl "http://127.0.0.1:8620/perf/idle?seconds=12" -o particle_idle.json
```

完整自动化脚本：`temp/collect_perf.py`（四场景顺序驱动+落盘）、`temp/summarize_full.py`（汇总+NaN 扫描）、`temp/make_doc_tables.py`（本文档表格生成）。原始 JSON 在 `temp/perf_baseline_raw/`。

## 5. 基线数值

### 四场景核心指标

| 指标 | A 空闲态 | B 翻页浏览 | C 编辑器开启 | D 粒子全开 |
|---|---|---|---|---|
| procCpu 单核 % | 1.11 | 1.33 | 1.08 | **9.26** |
| procCpu 全机 % | 0.017 | 0.021 | 0.017 | **0.145** |
| threads sumCpuUs（1s 窗口） | 9376 | 12500 | 14063 | **18750** |
| 线程数 | 95 | 95 | 95 | **111** |
| presentedFps | 61.21 | 61.20 | **32.63** | 61.03 |
| loopFps | 61.16 | 61.22 | **947.42** | 61.17 |
| lastFrameAgeSec | 0.0159 | 0.0106 | 0.0018 | 0.0189 |
| gpu totalMs（3s 窗口） | 1.755 | 1.805 | 1.299 | **3.638** |
| gpu frames / idleNoRender | 46 / true | 46 / true | 25 / true | 46 / **false** |
| locks acquires/s（12s 窗口增量） | 399 | 418 | **3327** | 322 |
| locks blocked（12s 窗口增量） | 233 | 311 | **3062** | 222 |
| locks maxWaitUs | **192** | 9 | 9 | 1 |
| locks maxHoldUs | **2151** | 272 | 272 | 308 |
| wake sync p50/p95/max ms | 16.33 / 16.35 / 16.37 | 16.33 / 16.49 / 16.50 | **1.01 / 1.05 / 1.16** | 16.33 / 16.41 / 16.49 |
| wake sync n / timeouts | 20 / 0 | 20 / 0 | 20 / 0 | 20 / 0 |
| wake screenshot p50/p95 ms | 32.73 / 32.87 | 32.73 / 32.88 | **8.40 / 9.33** | 32.96 / 37.21 |
| wake screenshot n / timeouts | 10 / 0 | 10 / 0 | 10 / 0 | 10 / 0 |

### gpu passes（/perf/gpu，3s 窗口）

`ms`=段均值；`hits`/`hitsPerSec`=采样帧到达计数（gpuprof 每4帧采1帧）。**跨版本对比用 totalMs+hits，勿用单段 ms**——前驱 label 被跳过时该段值=从帧首累计的绝对时间（如 sky/ocean 禁用时 img3d 段含累计），不可当段差读。

| pass | A 空闲态 | B 翻页浏览 | C 编辑器开启 | D 粒子全开 |
|---|---|---|---|---|
| img3d | ms=0.906 h=46 h/s=15.3 | ms=0.858 h=46 h/s=15.3 | ms=0.396 h=25 h/s=8.2 | ms=0.106 h=46 h/s=15.3 |
| skmarch | ms=0.000 h=0 | ms=0.000 h=0 | ms=0.000 h=0 | ms=0.000 h=0 |
| skcomp | ms=0.000 h=0 | ms=0.000 h=0 | ms=0.000 h=0 | ms=0.000 h=0 |
| sky | ms=0.906 h=46 h/s=15.3 | ms=0.858 h=46 h/s=15.3 | ms=0.396 h=25 h/s=8.2 | ms=0.106 h=46 h/s=15.3 |
| ripple | ms=0.000 h=46 h/s=15.3 | ms=0.000 h=46 h/s=15.3 | ms=0.000 h=25 h/s=8.2 | ms=0.047 h=46 h/s=15.3 |
| occap | ms=0.000 h=0 | ms=0.000 h=0 | ms=0.000 h=0 | ms=0.000 h=0 |
| ocfft | ms=0.000 h=0 | ms=0.000 h=0 | ms=0.000 h=0 | ms=0.000 h=0 |
| ocps | ms=0.000 h=0 | ms=0.000 h=0 | ms=0.000 h=0 | ms=0.000 h=0 |
| ocean | ms=0.906 h=46 h/s=15.3 | ms=0.858 h=46 h/s=15.3 | ms=0.396 h=25 h/s=8.2 | ms=0.154 h=46 h/s=15.3 |
| swayorn | ms=0.000 h=46 h/s=15.3 | ms=0.000 h=46 h/s=15.3 | ms=0.000 h=25 h/s=8.2 | ms=0.000 h=46 h/s=15.3 |
| pupd | ms=0.000 h=0 | ms=0.000 h=0 | ms=0.000 h=0 | ms=0.000 **h=9** h/s=3.0 |
| prnd | ms=0.000 h=0 | ms=0.000 h=0 | ms=0.000 h=0 | **ms=0.267** h=9 h/s=3.0 |
| part | ms=0.000 h=0 | ms=0.000 h=0 | ms=0.000 h=0 | **ms=3.036** h=9 h/s=3.0 |
| composite | ms=1.755 h=46 h/s=15.3 | ms=1.805 h=46 h/s=15.3 | ms=1.299 h=25 h/s=8.2 | ms=0.304 h=46 h/s=15.3 |
| ui | ms=0.000 h=46 h/s=15.3 | ms=0.000 h=46 h/s=15.3 | ms=0.000 h=25 h/s=8.2 | ms=0.000 h=46 h/s=15.3 |

零值 pass 语义：skmarch/skcomp/occap/ocfft/ocps（天空/海洋/遮挡特性未启用，h=0）；ui/swayorn（h>0 但 ms=0，无独立 GPU 打点或低于计时分辨率）。pupd/prnd/part 仅粒子场景有 hits（粒子模拟每 ~5 帧执行一次，采样后 h/s≈3.0）。

### texture 域锁明细（A 空闲态 12s 窗口增量）

| 锁 | acquires/s | blocked | waitUs | maxWaitUs | holdUs | maxHoldUs | tryFails |
|---|---|---|---|---|---|---|---|
| texture.g_textureMutex | 266 | 137 | 137 | **192** | 336 | **2151** | 0 |
| texture.g_texMutex3D | 0 | 0 | 0 | 1 | 0 | 0 | 0 |
| texture.g_pixelMutex | 0 | 0 | 0 | 0 | 0 | **318** | 0 |
| texture.s_chunkMu | 66 | 66 | 66 | 1 | 71 | 4 | 0 |
| texture.g_decodingMutex | 0 | 0 | 0 | 1 | 0 | 2 | 0 |
| texture.g_hiResInFlightMutex | 0 | 0 | 0 | 1 | 0 | 1 | 0 |
| texture.g_quickInFlightMutex | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| texture.g_pendingHiResMutex | 66 | 30 | 30 | 1 | 49 | 40 | 0 |
| texture.g_zoomFailMx | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| lua.g_luaRenderMutex | 0 | 0 | 0 | 0 | 0 | 0 | 0 |

### 编辑器 5 次进出往返的锁累计增量（locks reset 后，20.2s）

总计: acquires=**18775** blocked=**1319** maxWaitUs=1 maxHoldUs=562

| 锁 | acquires | blocked | waitUs | maxWaitUs | holdUs | maxHoldUs |
|---|---|---|---|---|---|---|
| texture.g_textureMutex | 7782 | 521 | 521 | 1 | 2312 | 29 |
| texture.g_texMutex3D | 18 | 1 | 1 | 1 | 12 | 2 |
| texture.g_pixelMutex | 77 | 7 | 7 | 1 | **5022** | **562** |
| texture.s_chunkMu | 5464 | 550 | 550 | 1 | 589 | 2 |
| texture.g_decodingMutex | 24 | 9 | 9 | 1 | 37 | 3 |
| texture.g_hiResInFlightMutex | 12 | 0 | 0 | 0 | 8 | 1 |
| texture.g_quickInFlightMutex | 12 | 1 | 1 | 1 | 8 | 1 |
| texture.g_pendingHiResMutex | 5386 | 230 | 230 | 1 | 488 | 27 |
| texture.g_zoomFailMx | 0 | 0 | 0 | 0 | 0 | 0 |
| lua.g_luaRenderMutex | 0 | 0 | 0 | 0 | 0 | 0 |

## 6. 判读注记（含异常记录，只记录不修复）

1. **帧率形态**：A/B/D presented≈61fps=前台可见 vsync 锁定形态；C 编辑器开启态 presented=32.63 但 loopFps=947——编辑器 ImGui UI 全速循环、呈现节流（半速 vsync）。对比前后必须同形态（遮挡解除/壁纸模式数值完全不同，见 debug-server 技能口径）。
2. **wake sync p50≈16.3ms**（A/B/D）≈1 帧 pump 周期（60Hz 休眠门），设计使然非异常；C 编辑器态 loop 全速 → p50=1.01ms。screenshot 探针 p50≈2×sync（32.7ms）同理解释。timeouts 全 0。
3. **idleNoRender=true**（A/B/C）：gpuprof 窗口不滚动=帧循环跳过重渲染（重复呈现上一帧），presentedFps 仍计呈现——两者不矛盾，是"空闲不渲染"语义。D 粒子场景 idleNoRender=false（粒子持续重渲染）。
4. **粒子 GPU 负载**：part pass ms=3.036 为 D 场景 GPU 大头（totalMs 3.638≈part+prnd+composite）；pupd（CPU 侧模拟）ms=0.000 低于计时分辨率。CPU 单核 9.26%≈空闲态 8.3 倍。
5. **编辑器锁竞争线索**（供 refine2 §4 项17 lock_stats 推广参考）：C 场景 locks acq/s=3327（空闲态 8.3 倍）、blocked=3062（**blocked/acquires≈92%**，高频短等待，maxWait 仅 9us）。编辑器进出往返单次成本：texture.g_textureMutex 1556 acq/次、s_chunkMu 1093 acq/次、g_pendingHiResMutex 1077 acq/次。
6. **空闲态锁线索**（供 §4 项15 evictTexturesLocked O(1) 化参考）：A 场景 g_textureMutex maxHold=2151us（单次持锁 2.15ms）、maxWait=192us；s_chunkMu/g_pendingHiResMutex 各 66 acq/s（轮询线程周期性触碰）。
7. **粒子面板 ImGui 重负载现象**（采集过程记录）：粒子面板开启+粒子全开时 presentedFps 掉到 18fps（vsync 半速以下），纯粒子管线（无面板）61fps——面板 ImGui 立即模式 UI 本身是重负载。此为现象记录，非本事务修复范围。
8. **进程实例口径**：A/B/C 同一进程会话采集（uptime ~3-5min），D 为重启后新进程（干净粒子态，uptime ~1min）。locks **累计值跨场景不可比**（进程寿命不同），跨场景对比一律用 /perf/idle 的窗口增量口径；D 场景累计值仅自身参考。
9. **发射器 id 复用陷阱**（采集过程记录）：`emitters.clear` 后重开粒子面板会经 slot 组机制混入面板默认发射器（rate=30/max=800），与 RPC 发射器并存造成负载混杂——场景 D 最终采用纯 RPC 路径（不开面板）规避。

## 7. 数据质量声明

- NaN/Inf 扫描：全部原始 JSON 递归扫描 **零命中**（summarize_full.py scan_nan）。
- procCpu.valid=true（四场景全部）；wake timeouts=0；无异常零值（零值 pass 语义见 §5 注记）。
- 数值合理性：wake sync p50≈帧周期、gpu frames≈fps×3s÷4、threads sumCpuUs 与 procCpu 单核% 互洽（9376us/1000ms≈0.94% vs 1.11%）——交叉验证通过。

## 8. 后续使用

- refine2 §4 项14（env 读放大）、项15（evictTexturesLocked）、项16（i18n tr()）、项17（Sleep/detach+lock_stats）：改动前后按 §4 同口径采集对比，重点指标=procCpu 单核%、locks blocked/maxHold、gpu totalMs、wake sync p50。
- 基线更新纪律：环境（CPU/屏幕/窗口形态）变化时须重采全四场景并标注新锚点。
