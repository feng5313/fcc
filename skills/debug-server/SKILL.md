---
name: debug-server
description: fcc 内置 HTTP 远程调试服务。启动 fcc --debug-server 后, 可通过 curl/HTTP 或 fcc.lua 脚本实时控制与查询运行中的 FanSeeSee.exe(主程序, 原名 fcc.exe; 命令行代理 fcc.exe, 原名 fcc.exe)：调用所有模式所有UI功能(toggle_settings/粒子面板/编辑器工具/视频控制等82个action)、添加修改属性线框(地面/水面/天空/布料/挂饰/人脸/树林/草地)、添加粒子发射器与改参数、加载控制FBX模型动画、读写193个config配置、渲染帧截图、性能度量基线(/perf/gpu pass聚合、/perf/locks 锁竞争、/perf/threads 逐线程CPU、/perf/wake 唤醒延迟、/perf/idle 空闲基线)。支持 fcc.exe --lua "lua代码" 单命令直接执行lua(本地启动脚本/远程--host)。触发词: debug-server、fcc调试、远程控制fcc、UI自动化测试、线框自动化、粒子调试、fcc.action、fcc --lua、性能基线、gpuprof、空闲CPU、锁竞争、唤醒延迟。
---

# fcc debug-server 调试技能

## 启动

```bat
:: 服务端(被调试方): 端口缺省 8620，用daemon工具运行避免阻塞流程！
:: (#3494) 主程序 FanSeeSee.exe(原 fcc.exe); 命令行代理 fcc.exe(原 fcc.exe, 控制台包装)
FanSeeSee.exe <图片或目录> --debug-server [port] --no-exit

:: 客户端(跨机远程执行lua): 把代码发往远程 debug-server, 打印结果即退出
fcc.exe --host 192.168.1.5[:8620] --lua <lua代码字符串|script.lua>
fcc.exe --host 127.0.0.1:8620 --lua "print('hi'); return fcc.env_get('app.version')"
```

- 自动测试须加 `--exit-sec 5`（5秒自动退出）；交互调试用 `--no-exit`。
- 绑定全部网卡，`--host` 可跨机访问；仅显式传 `--debug-server` 时启动。

## --lua 参数（本地启动脚本 / 远程执行）

`--lua <lua代码字符串|script.lua>` 先检测参数是否为**存在的文件路径**：
是文件→读入执行；非文件→**原样作为 lua 代码字符串**执行。

```bat
:: 1. 单命令直接运行lua代码串(无图=显示内嵌fcc.jpg) — 启动脚本语义
fcc.exe --lua "print('hello'); return 6*7"

:: 2. 带图片: lua 作为启动脚本, 打印结果后查看器保持运行(不退出!)
fcc.exe D:\pics\a.jpg --lua "fcc.show_toast('hi')"

:: 3. lua 文件(相对路径按调用者 cwd 解析 — 代理 fcc.exe 透传 FCC_CLI_CWD)
fcc.exe --lua scripts\setup.lua

:: 4. 一次性求值后自动关闭窗口: 代码里调 fcc.exit()
fcc.exe --lua "print(1+1); fcc.exit()"

:: 5. 远程操作 debug-server(纯客户端, 不开窗口, 打印远程结果即退出)
fcc.exe --host 127.0.0.1:8620 --lua "return fcc.env_get('app.version')"
```

**退出语义（#1835 风主钦定）**：
- 本地 `--lua` = 启动脚本：lua 结果打印到 console 后**查看器保持运行**
  （命令行参数带图则显示该图，无图显示内嵌 fcc.jpg）。
- 主动退出：lua 代码调 `fcc.exit()`；或 `--exit-sec N` 定时退出；
  或直接关窗。`--host` 客户端模式纯求值、打印即退出（退出码：成功0/lua错误1/连接失败1）。
- 图片路径无效且带 `--lua`：回退内嵌图继续执行 lua（console 有提示）。

## HTTP 端点 (全部 JSON 带 CORS；响应 Connection: close)

| 端点 | 说明 |
|---|---|
| `GET /` \| `GET\|POST /help[?pretty=1]` | **#1911 帮助**: 全部HTTP端点+RPC域(每域全部op)+说明+lua API概览+客户端用法; HTTP无参数默认返回help; `?pretty=1` 2空格缩进(浏览器友好) |
| `GET /health` | 存活/版本/exeDir/uptime |
| `GET /actions` | 全部可调用UI动作清单(内置77+插件, 含desc/category) |
| `POST /action/<name>` | **同步触发**UI动作(主线程执行完才返回, 测试友好) |
| `GET /env?prefix=` / `GET /env/<name>` | Env 全量/单字段读取 |
| `POST /env/<name>` body=JSON值 | 写字段(热改, 同设置面板路径) |
| `POST /lua?timeout=ms` body=lua代码 | 异步执行lua → `{ok, output}`(print+返回值) |
| `POST /rpc/<domain>/<op>` body=JSON参数 | 通用RPC(GET亦可用于只读查询) |
| `POST /reload_error[?title=&label=&toast=]` body=错误文本或JSON | #2027 直发热重载报错: 追加到报错窗口(自动弹出并滚动到最新条目); body=原始多行文本 或 JSON `{text,title,label,toast}` |
| `POST /reload_info[?label=&toast=1]` body=JSON | #2027 直发热重载成功报告: 仅报错窗口已打开时追加(关闭时静默丢弃) |
| `GET\|POST /restart` | **#1873 重启进程**: 默认按原命令行重启; `?args=`或body `{"args":...}` 换新参数。2s延迟后start新实例+旧进程正常清理退出(workdir保留; 响应`{ok,restarting,delay_s,workdir,launch}`) |
| `GET /screenshot?x=&y=&w=&h=[&layer=all\|imgui][&fmt=bmp]` | 渲染帧区域抓取PNG/BMP。**默认源=sceneTex(不含ImGui UI层!)**; `?layer=all`=swapchain后备缓冲全帧(**含全部ImGui UI层**, 验证overlay/toast/面板必用, #2219)。详见下方"截图端点详解" |
| `GET\|POST /fs_screenshot?x=&y=&w=&h=[&fmt=bmp]` | 全屏粒子(FS)层区域抓取(#1873)。⚠️FS层DComp独立合成不进swapchain, **`/screenshot`(含layer=all)抓不到** — 验证全屏粒子唯一正确端点, 详见下方"关键陷阱#3068" |
| `GET\|POST /model_render?src=...` | **#1877 单模型渲染PNG直出**(GET query或POST JSON body; 参数同`model.render`, 见下) |
| `GET /perf/gpu` | **#3111 G-6 gpuprof pass聚合**: `{totalMs, frames, windowSec, ageSec, idleNoRender, passes:[{label, ms, hits, hitsPerSec}]}` — pass执行帧计数+3s窗口均值; `ageSec>1`=当前无渲染(空闲) |
| `GET /perf/locks[?reset=1&window_ms=]` | **#3111 锁竞争度**(texture域全部锁): 每锁`{acquires, blocked(获取等待>0次数), waitUs, maxWaitUs, holdUs, maxHoldUs, tryFails}` — 累计口径, `reset=1`清零后配`window_ms`采窗口增量 |
| `GET /perf/threads?sample_ms=1000` | **#3111 逐线程CPU**(GetThreadTimes): `{top:[{tid, role(main/worker), cpuUs, cpuPctCore, module, exeOffset, startAddr}]}` — 空闲态"谁在烧CPU"归因; `module`标注驱动/插件线程, `exeOffset`可用fcc.map符号化 |
| `GET\|POST /perf/wake?source=sync\|screenshot&n=20` | **#3111 唤醒延迟探针**: sync=mainThreadSync空任务(投递→主循环pump消费), screenshot=抓帧请求(休眠门唤醒项→首帧tick) → `{latency:{min/p50/p95/max/avgMs}, timeouts}` |
| `GET /perf/idle[?seconds=10&mask=63]` | **#3111 空闲态合成基线一次取全**: procCpu(全机%/单核%)+threads+locks(窗口增量+竞争率)+gpu(pass计数)+frame(presented/loop/lastFrameAge)+wake(两类延迟分布); mask位段`1=cpu 2=threads 4=locks 8=gpu 16=frame 32=wake`可分段 |

## 截图端点详解 (⚠️三个数据源, 验证UI层必看)

fcc 画面由**三个独立合成层**组成, 对应三个截图端点, 用错=内容缺失:

| 端点 | 数据源 | 含ImGui UI? | 坐标域 |
|---|---|---|---|
| `/screenshot` (默认) | sceneTex 场景纹理 | ❌ **不含** | sceneTex渲染分辨率 |
| `/screenshot?layer=all` (或`imgui`) | swapchain后备缓冲 | ✅ **含全部UI层**(#2219) | 窗口客户区像素 |
| `/fs_screenshot` | FS全屏粒子层回读缓冲(#1873) | ❌(粒子层自身) | FS层渲染分辨率 |

**关键陷阱 (#2663实测教训 + #3068追记)**:
- 验证 ImGui 绘制内容 (前景overlay/Toast/面板/自定义标记) **必须加 `?layer=all`** —
  默认 sceneTex 源静默丢掉全部 ImGui 层, 画面"看起来正常"但 UI 元素永远不出现,
  极易误判为代码 bug (实际是截图参数错)。
- **验证全屏粒子(FS发射器内容: 鱼缸/全屏鱼群/雨雪等发射位置=全屏的粒子)
  必须 `/fs_screenshot` — `/screenshot` 连 `?layer=all` 都永远看不到 FS 层!**
  (#3068实测: FS层经 DComp 独立合成呈现, 不进 swapchain 后备缓冲;
  用 layer=all 对比开/关发射器两帧恒无差异, 极易误判"粒子没渲染"。
  用户肉眼/F11截屏(勾选全屏, 走captureRequestFsFrame合成)看到的内容
  ≠ /screenshot 能抓到的内容。)
- `/fs_screenshot` 回读语义: 每次请求驱动下一帧 staging 回读(seqlock桥,
  ≤150ms); FS pass 未激活(无FS发射器/视频播放期阻塞)时超时回退最近一帧 —
  判定"FS层无内容"前先 `POST /rpc/particle/fs_list` 确认FS发射器在场。
- FS层存在性验证法(#3068): 开发射器抓一张 `/fs_screenshot`, 关发射器
  (或 kill_type)再抓一张, 两图做亮像素/分网格 diff 统计(如python PIL
  统计 r+g+b 阈值计数与 320px 网格差异) — 有内容=diff显著且网格分布广;
  逐像素/肉眼判图不可靠(小目标+大面积透明背景)。
- **x/y/w/h 显式传参即覆盖默认区域**; `?x=0&y=0&w=0&h=0` 是显式空矩形 → 503
  "capture failed"。要默认图像区裁剪就**完全省略**这四个参数 (缺省=viewer.imgRect;
  `/fs_screenshot` 缺省=FS层全幅)。
- `?layer=all` 缺省同样裁剪图像显示区 (含其上UI层); 要全屏加显式 x=0&y=0&w=<客户区宽>&h=<客户区高>。
- 响应头 `X-Capture-W`/`X-Capture-H` = 实际输出像素, 可核对区域是否被钳制。
- 坐标域可能不同口径: sceneTex 渲染分辨率 ≠ 客户区像素 (缩放渲染时); layer=all 恒为客户区像素。

```bat
:: 例: 验证 ImGui 前景 overlay (默认图像区+全部UI层)
curl "http://127.0.0.1:8621/screenshot?layer=all" -o ui.png
:: 例: 全屏含UI (客户区全帧; 宽高按 /health 机器分辨率或 viewer.screenW/H)
curl "http://127.0.0.1:8621/screenshot?layer=all&x=0&y=0&w=3840&h=2160" -o full.png
:: 例: 仅场景内容(无UI)的图像区 — 与 layer=all 对比定位UI层问题
curl "http://127.0.0.1:8621/screenshot" -o scene.png
:: 例: 验证全屏粒子层(FS鱼缸等) — 唯一正确端点 (#3068)
curl "http://127.0.0.1:8621/fs_screenshot" -o fs.png
```

## RPC 域

| domain | op | 要点 |
|---|---|---|
| `app` | info / exit / screenshot / i18n | exit=安全异步退出(置shouldExit走正常清理) |
| `env` | get/set/list/dump | `config.*` 193字段全热改; 字段名=JSON桥扁平化(**config.cloth.enabled**, 非camelCase); `viewer.*` `app.*` 只读 |
| `ui` | actions / trigger / trigger_sync / reload_error / reload_info | **所有模式所有UI功能**: trigger异步(下一帧), trigger_sync同步(默认500ms超时)。动作=键盘keybind action, 与真实按键完全同路径; **#2027 `reload_error{text,title?,label?,toast?}`/`reload_info{text?,label?,toast?}`**=直发热重载报错/成功报告到报错窗口(追加不覆盖+自动滚到最新; 同HTTP `/reload_error`) |
| `overlay` | kinds/list/add/remove/clear/set_kind/set_inverted/set_points/set_physics | **属性线框**; points=归一化坐标`[[x,y]...]`(0,1²左上原点); kind接受int或`"cloth"/"water"/"sky"/"ground"/"prop"/"ornament"/"face"/"forest"/"grass"`; rect=true→4角点矩形; 修改自动触发布料rebuild |
| `particle` | info/select_type/select_variant/emitters.add/remove/clear/set_params/set_pixels/set_mesh/ensure_slots/kill_type/world_info/mesh_info | 粒子系统owner线程路由已内置; #1873 新增 world_info(RT+世界像素域)/mesh_info(mesh元数据快照); #1964 新增 set_mouse_debug/get_mouse_debug(uMouse鼠标状态覆盖: {x,y,attract,scatter,frames}每粒子update消耗1帧, 耗尽恢复真实鼠标; E2E鼠标交互注入)与 set_emit_mode(发射位置程序化切换0~5, 走面板滑条同链, 需面板打开) |
| `fbx` | load/unload/info/pause/speed/loop/seek/anim/orbit/auto_rotate/mesh_snapshot/mesh_groups/mesh_verts/mesh_release | load=加入列表并显示; viewer类op走mainThreadSync主线程执行; **#1873 mesh组3op=独立场景不碰viewer**: `mesh_groups{path[,tex_dirs]}` worker线程解析(~1s)+缓存→成员清单`[{name,node,nverts,tris,tex,u:[min,max],v:[min,max],uvXf}]`+textures`[{name,w,h}]`; `mesh_verts{path,idx[,max_tris]}`→单成员b64顶点流(8float/顶点 xyz+uv+normal, geometryToWorld后); `mesh_release{path}`释放缓存。贴图搜索已内置: exe/res\\textures+fbxDir/textures+fbxDir/../textures(tile域UV自动规范化v-=1, uvXf网格跳过) |
| `model` | fbx_load/fbx_list/fbx_model/fbx_anim/render/buf_release/fbx_release | **#1877 模型浏览/渲染域**(独立场景缓存, 与fbx.mesh_groups共用): 详见下方"model域详解(#1877)" |

## lua API (POST /lua、--lua 或 --host)

```lua
-- UI动作(所有模式所有UI功能)
fcc.action('toggle_particle_panel')            -- 异步触发
fcc.action_sync('toggle_settings', 1000)       -- 同步(执行完才返回)
local acts = fcc.actions()                     -- {{name=,desc=,category=},...}

-- 通用RPC直通(所有域)
fcc.rpc('overlay','add',{kind='cloth',rect=true,
        points={{0.3,0.3},{0.7,0.3},{0.7,0.7},{0.3,0.7}}})
fcc.rpc('particle','emitters.add',{type=0,rate=30,max=200})
fcc.rpc('fbx','load',{path='D:/x/model.fbx'})

-- Env 参数读写
fcc.env_set('config.cloth.enabled', false)
local v = fcc.env_get('viewer.scale')

-- 主动安全退出 fcc(#1835): 置 shouldExit 走正常清理(配置落盘/资源回收)
fcc.exit()

-- 其它: fcc.config_get/set, fcc.show_toast, fcc.viewer_*(), fcc.video_*(),
-- fcc.http_get/post, fcc.json_decode/encode, fcc.on_update(cb), fcc.draw_text...
```

## 典型工作流

```bat
:: 1. 列出全部UI动作
curl http://127.0.0.1:8621/actions

:: 2. 打开粒子面板(同步) → 截图确认
curl -X POST http://127.0.0.1:8621/action/toggle_particle_panel
curl http://127.0.0.1:8621/screenshot -o shot.png

:: 3. 加布料线框+查列表
curl -X POST http://127.0.0.1:8621/rpc/overlay/add ^
  -d "{\"kind\":\"cloth\",\"rect\":true,\"points\":[[0.3,0.3],[0.7,0.3],[0.7,0.7],[0.3,0.7]]}"
curl http://127.0.0.1:8621/rpc/overlay/list

:: 4. 单命令远程求值(代理 fcc.exe 不开窗口, 结果即命令输出)
fcc.exe --host 127.0.0.1:8621 --lua "print(#fcc.actions()); return 'ok'"

:: 5. #1873 重启进程(换端口/换参数) — 2s后新实例接管, curl会先收到ok再断连
curl "http://127.0.0.1:8620/restart?args=--debug-server+8621+--no-exit"

:: 6. #1873 fbx独立解析→粒子mesh(不弹查看器窗口)
curl -X POST http://127.0.0.1:8620/rpc/fbx/mesh_groups -d "{\"path\":\"res/models/fish.fbx\"}"
```

## model域详解 (#1877 模型浏览/渲染)

模型资产浏览/预览渲染 API。场景走**独立解析缓存**(与`fbx.mesh_groups`共用,
不碰查看器viewer); 渲染走 #1876 通用纯GPU管线(gpuscene, fbx与粒子模型同一
PBR着色观感)。**返回形态: 插件/lua(进程内)返回指针**(JSON整型`ptr`, LuaJIT
`ffi.cast`直读零拷贝; 缓冲registry LRU保留8个, `buf_release{id}`显式释放);
**远程HTTP加 `out:"b64"`** 返回base64/png_b64; `/model_render` HTTP端点直出
PNG图片。

### ops (fcc.rpc('model', op, args) 或 POST /rpc/model/<op>)

| op | args | 返回要点 |
|---|---|---|
| `fbx_load` | `{path[,tex_dirs]}` | 解析+缓存+全量清单(幂等): `stats{meshes,nodes,bones,materials,textures,anims,tris,verts}` `meshes[{idx,name,node,material,skinned,weighted,nverts,tris,bounds,u,v}]` `anims[{idx,name,duration,fps,frames}]` `materials[{idx,base_color,roughness,texture}]` `textures[{idx,name,w,h,has_alpha}]` |
| `fbx_list` | `{path}` | 同上(未缓存自动加载) |
| `fbx_model` | `{path,mesh[,max_tris][,verts=true][,out]}` | 单模型: meta+`material`(base_color/roughness/texture)+贴图+世界空间bind pose顶点流(8f/顶点: x,y,z,u,v,nx,ny,nz; geometryToWorld已乘)。ptr形态: `verts{ptr,size,nverts,id,fmt="f32x8"}`+`texture_data{ptr,w,h,fmt="rgba8",lifetime="scene_cache"}`(⚠场景缓存释放后失效); b64形态: `verts_b64`+`texture_png_b64` |
| `fbx_anim` | `{path,anim[,stride=1][,out]}` | 单动画: meta+`animated_nodes[{node,name,parent,bind_t,bind_q,bind_s}]`(任意帧local TRS≠bind的节点)+`meshes[{idx,name,why=skinned|node}]`(受影响模型)+关键帧流`keys{ptr,floats,frames,nodes,stride,fmt="f32x10"}`(每帧×每动画节点10f: txyz qxqyqzqw sxyz; `frame_t`=各帧秒) |
| `render` | 见下 | 渲染单模型 → ptr形态`fb{ptr,size,w,h,id,fmt="rgba8_premul"}` / b64形态`png_b64` / `path_out`写PNG文件 |
| `buf_release` | `{id}` | 释放指针缓冲 |
| `fbx_release` | `{path}` | 释放场景缓存 |

### render 参数 (GET /model_render 同名query参数; POST body=JSON)

```js
{
  src: "fbx"|"particle",       // fbx: path[,mesh=-1全部|>=0单网格][,anim=-1bind|>=0剪辑][,t=秒]
                                // particle: type(0..16或动态注册类型)[,variant]
  // ── src=particle 专属参数(#2482) ──
  // sizeMul: 粒子大小倍率(默认1=真实尺寸, 最大20; bbox自动取景会归一化
  //        适配画幅, sizeMul用于形状/透视差异观察)
  // viewAngle|view_angle: 查看视角 0=俯视…0.5=平视…1=仰视(同面板视角滑条;
  //        缺省=克隆实际场景同type发射器的视角)
  // settle: 出生稳态等待秒(默认0.9, 0~5) — 出生缩放/alpha渐入0.66s过后
  //        才是实际场景稳态观感; 昆虫翅膀扇动相位随机, 需要特定开合形态
  //        时可多调几次或调此参数
  // zoom: 输出缩放比例(默认1=适配画幅; <1=粒子缩小留白, >1=放大居中裁剪)
  // pose: display=标准展示姿态(翅膀平展/头正对相机, 昆虫物种全生效;
  //        项目通用展示机制) | 缺省fly=实际飞行姿态(翅膀扇动)
  // 清晰度保障(#2482): 源RT像素不足时自动放大emitter重渲染(mesh缩放
  // 形状不变) + 区域滤波重采样(缩小=box/放大=双线性) — 输出像素密度
  // 充足; viewAngle=俯仰视角控制。透明底RGBA PNG
  // 例: 蝴蝶展平翅面图 → src=particle&type=16&variant=1&pose=display&viewAngle=0.15&w=512&h=512
  // particle渲染=FS真实粒子管线: 参数基底克隆实际场景同type发射器
  // (vfx/光照/各向异性/法线/颜色等) + 主系统渲染状态(视角/图片平均色环境光/
  // 天气光照)同步 → 与实际场景渲染效果一致; 固定透明底RGBA PNG
  // 视角: yaw/pitch弧度(默认0.7/0.32), dist(<=0或缺省=自动取景宽高双拟合+1.18余量),
  //        fov度(默认40)
  // target: [x,y,z]数组(POST) 或 "x,y,z"字符串(GET query形态; #1877修复不再被静默忽略)
  // 光照(与fbx.pbr字段一致): light:[roll,pitch度]|"roll,pitch"|light_roll/light_pitch/light_str,
  //        env_ambient:[r,g,b]|"r,g,b", aniso_color同, env_ambient_coef, metallic, spec_scale,
  //        aniso_strength, normal_map, alpha_cutoff, ...
  // clear:[r,g,b(,a)]|"r,g,b(,a)"或clear_argb(默认黑不透明; a<255→RGBA PNG可透明合成)
  w: 512, h: 512,              // 8..2048
  out: "b64", fmt: "png",      // png输出(lua默认ptr)
  path_out: "D:/x.png"         // 写文件
}
```

注(#1877): 自动取景(dist缺省)按过滤后网格的**真实渲染包围**精确取景 — 与GPU
VS蒙皮逐项同构的CPU计算, 静态/动画/蒙皮场景均瞄得准(GET形态mesh=N单网格
渲染不再落空)。
注: `src="particle"` 要求粒子owner路由已激活(查看器粒子面板开过一次或先
`fcc.action_sync('toggle_particle_panel')`), 未激活时报
`particle owner route not active yet (retry)`。
注(#1877): model域场景缓存键=路径canonical归一 — 相对/绝对路径等价
(`fish.fbx` ≡ `D:/x/fish.fbx`, fbx_model/fbx_anim 不再因路径写法miss)。

### lua 指针直读示例 (LuaJIT ffi)

```lua
local ffi = require("ffi")
local r = fcc.rpc('model','render',{src='fbx', path='D:/models/fish.fbx', w=256, h=256})
-- r.fb.ptr = FB地址; r.fb.size = w*h*4 (rgba8预乘)
local px = ffi.cast("const uint8_t*", r.fb.ptr)
local v = fcc.rpc('model','fbx_model',{path='D:/models/fish.fbx', mesh=0, verts=false})
fcc.rpc('model','buf_release',{id=r.fb.id})   -- 用完释放(可选, LRU自动)
```

### 典型工作流

```bat
:: 浏览fbx模型资产
curl -X POST http://127.0.0.1:8620/rpc/model/fbx_load -d "{\"path\":\"D:/models/fish.fbx\"}"
curl -X POST http://127.0.0.1:8620/rpc/model/fbx_anim -d "{\"path\":\"D:/models/fish.fbx\",\"anim\":0}"

:: 渲染单模型PNG (fbx第3个mesh, 俯视, 光照右上)
curl "http://127.0.0.1:8620/model_render?src=fbx&path=D:/models/fish.fbx&mesh=3&pitch=1.2&light_roll=40&light_pitch=30" -o m.png

:: 渲染粒子系统模型 (锦鲤变体2)
curl "http://127.0.0.1:8620/model_render?src=particle&type=6&variant=2" -o fish.png
```

## 性能度量端点 /perf/*（G-6 度量基线, #3111）

用途: **性能改动的准入条件**(refine1 §5-2/§5-6/§9 G-6) — 空闲态 CPU%/gpuprof pass
计数/锁竞争度/唤醒延迟的**改动前基线与回归对比**。全部只读现有设施
(gpuprof mark/lock_stats/GetProcessTimes), 不动渲染热区。

```bat
:: 全量空闲基线(12s窗口) — 一次取数
curl "http://127.0.0.1:8620/perf/idle?seconds=12" -o idle.json
:: 只取 gpuprof pass 聚合 / 锁竞争 / 逐线程CPU / 唤醒延迟
curl "http://127.0.0.1:8620/perf/gpu"
curl "http://127.0.0.1:8620/perf/locks?reset=1&window_ms=5000"
curl "http://127.0.0.1:8620/perf/threads?sample_ms=1000"
curl "http://127.0.0.1:8620/perf/wake?source=sync&n=30"
:: 分段采集: mask 位段 1=cpu 2=threads 4=locks 8=gpu 16=frame 32=wake
curl "http://127.0.0.1:8620/perf/idle?seconds=10&mask=42"
```

**口径与陷阱(实测)**:
- `passes[].hits` = 该 pass 打点**到达**的采样帧数(每4帧采1, 3s窗口);
  `ms` = 相邻 label 段 GPU 时间均值 — **前驱 label 被跳过时(如特效禁用后
  skcomp/ocps/prnd 恒0)该段值=从帧首累计的绝对时间**, 不可当段差读;
  跨版本对比用 `totalMs + hits`, 不要用单段 ms。
- `ageSec>1`(`idleNoRender=true`) = gpuprof 窗口停止滚动 = 当前无渲染(真空闲)。
- `/perf/locks` 是**进程启动以来累计**; 前后对比用两次快照差分, 或
  `?reset=1&window_ms=N` 清零后采窗口。
- 空闲态帧率有两种形态, **对比前后必须同形态**(看 presentedFps):
  前台可见 vsync 锁定(≈120fps, 单核CPU≈1.4%) vs 被遮挡/壁纸模式解除
  (presented≈715, 单核≈4.7-5.4%)。壁纸模式用 `--desktop-wallpaper` 复现。
- `/perf/threads` 的 `module`=线程入口所属模块(nvwgf2umx.dll=NVIDIA驱动线程,
  fcc_lua_plugin.dll=lua插件worker), `exeOffset`→用 `build/Release/fcc.map`
  符号化(参考 temp/g6_baseline/sym.py); fcc 自有 worker 线程空闲 CPU≈0
  (§5-3 Sleep事件化的靶点判定依据)。
- 采集脚本与基线报告模板: `temp/g6_baseline/collect.py`(自动起 fcc
  --debug-server+--exit-sec, 产 baseline_<tag>.json/.md); 冒烟
  `temp/g6_baseline/smoke.py`(--exit-sec 5)。

## 注意事项

- **线程模型**: HTTP线程→mainThreadSync/队列→主线程执行UI操作; 不会阻塞渲染; 主循环卡顿时 trigger_sync 超时报错不挂死。
- trigger/trigger_sync 的动作语义=按下其键盘绑定, 含编辑器模式过滤等全部行为; 编程调用不受 WantTextInput 打字保护限制。
- /lua 执行环境=LuaJIT worker线程, 可并发多任务(结果按 taskid 路由); `?timeout` 缺省15s上限120s。
- screenshot 只截 fcc 自渲染内容(非屏幕DC), 默认抓图片区域, 带 x/y/w/h 抓任意渲染区(像素=渲染分辨率); **默认不含ImGui UI层, 验证UI内容必须 `?layer=all`** (详见上方"截图端点详解")。#1839起默认返回PNG(RGB24), `?fmt=bmp`为兼容24bpp BMP; 编码在HTTP连接线程, 渲染线程仅做像素转储。
- 安全边界: 调试模式显式开启; `fcc.exit()` / `fcc.rpc('app','exit')` / `ui.trigger('exit')` / exit action 会真实退出程序。
- 相对路径 lua 文件: fcc.exe 把子进程 cwd 固定为 exe 目录, 但会通过 `FCC_CLI_CWD` 环境变量透传调用者 cwd — 相对路径先按进程 cwd 探测、未命中按调用者 cwd 解析。
- 如果发现本技能或API不够好用，应该主动完善而非放弃！
