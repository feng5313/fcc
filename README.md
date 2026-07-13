# icc — 极简图片浏览工具

轻量、透明、物理有趣的图片浏览器。基于 C++17 + ImGui，支持 DX11/OpenGL 双渲染后端，集成 stb_image 图像解码和 mpv 视频播放。

## 特性

### 核心功能
- **透明窗口**：无边框透明窗口，图片悬浮于桌面之上，鼠标可穿透到桌面
- **极速浏览**：多线程预加载，大图降采样，导航零延迟
- **视频播放**：集成 mpv，支持 MP4/MKV/AVI/MOV 等格式，切换时自动续播
- **图片格式**：JPEG/PNG/GIF/WebP/BMP/TGA/TIFF/ICO/SVG/PCX（stb_image 解码，罕见格式通过 ffmpeg）
- **大图降采样**：box-filter 区域平均，自动适配 GPU 纹理尺寸限制

### 柔体物理引擎
- **Verlet 积分 + PBD 约束**：质点-弹簧模型，SI 单位物理参数
- **固定步长迭代**：`physics_fps=90`，不受显示帧率波动影响
- **曲线柔体**：在图片上绘制贝塞尔曲线，曲线区域内图片产生 3D 果冻变形
- **全图布料模式**：无曲线时整张图片作为布料柔体（`cloth_enabled` 开关，默认关）
- **交互变形**：右键戳刺、拖拽质点，Shift+左键施加冲量

### 渲染架构
- **后端分离**：抽象层 `render::Backend` 统一接口
  - **DX11 后端**：D3D11 + DirectComposition 透明窗口，GPU 全管线，零 CPU 回读
  - **OpenGL 后端**：GLFW + UpdateLayeredWindow，逐像素 Alpha 合成
  - 预留 GLES 3.0 / Vulkan 接口
- **网格变形**：256×256 细分网格，GPU 着色器 MVP 变换，逐顶点柔体位移

## 构建

### 依赖
- **编译器**：MinGW-w64 (GCC 13+) 或 MSVC
- **CMake** 3.14+
- **Git submodule**：ImGui、GLFW（克隆时自动拉取）
- **libmpv**：开发包放置于 `3rd/mpv/`

### 编译步骤
```bash
# 克隆（含 submodule）
git clone --recursive <repo>
cd icc

# DX11 模式（推荐，Windows 10+）
mkdir build && cd build
cmake .. -DICC_USE_DX11=ON -G "MinGW Makefiles"
cmake --build . -j --target icc

# OpenGL 模式
cmake .. -G "MinGW Makefiles"
cmake --build . -j --target icc
```

### 目录结构
```
icc/
├── 3rd/                    # 第三方库 (git submodule)
│   ├── imgui/              # Dear ImGui
│   ├── glfw/               # GLFW (OpenGL 模式)
│   └── mpv/                # libmpv 开发包
├── src/
│   ├── main_dx11.cpp       # DX11 入口：DComp 透明窗口主循环
│   ├── main.cpp            # OpenGL 入口：GLFW 透明窗口主循环
│   ├── config.h/.cpp       # ini 配置 + 热重载
│   ├── viewer.h            # 全局查看器状态
│   ├── renderer.cpp        # 渲染管线 (3D 网格, 阴影, 信息栏)
│   ├── render_backend.h    # 渲染后端抽象层
│   ├── render_backend_dx11.cpp   # DX11 后端实现
│   ├── render_backend_opengl.cpp # OpenGL 后端实现
│   ├── dx11_context.cpp/.h # D3D11 设备 / SwapChain / Present / VSync
│   ├── input_handler.cpp   # 键盘 / 鼠标 / 滚轮输入处理
│   ├── image_list.h/.cpp   # 图片列表管理 (排序/导航/删除)
│   ├── image_decoder.cpp   # 图像解码 (stb_image) + 降采样
│   ├── image_ops.cpp       # 显示/旋转/缩放操作
│   ├── image_meta.cpp/.h   # 元数据读写 (旋转+Curve)
│   ├── texture_cache.cpp   # GPU 纹理缓存
│   ├── preloader.cpp       # 多线程后台预加载
│   ├── softbody.cpp/.h     # 柔体物理 (Verlet+PBD)
│   ├── softbody_render.cpp # 柔体渲染集成
│   ├── curve.cpp/.h        # 贝塞尔曲线编辑
│   ├── video_player.cpp/.h # mpv 视频播放
│   ├── platform_win32.cpp  # 窗口创建/鼠标穿透/驻留模式
│   ├── test_runner.cpp     # 自动化测试框架
│   └── log.cpp             # 统一日志
├── res/                    # 图标/资源
├── icc.ini                 # 配置文件
├── CMakeLists.txt
└── README.md
```

## 使用

```bash
# 浏览单张图片
icc image.jpg

# 浏览目录
icc D:\Photos\

# 自动化测试
icc --auto-test image.jpg

# 截图模式
icc --shot output.png image.jpg
```

### 快捷键

| 按键 | 功能 |
|------|------|
| **方向键 ←/→** | 上一张/下一张（短按切一张，长按连续切换） |
| **方向键 ↑/↓** | 放大/缩小（短按一步，长按连续缩放） |
| **滚轮** | 鼠标位置缩放 / 切换图片（可切换模式） |
| **左键拖拽** | 移动图片 |
| **右键单击** | 戳刺柔体变形（线框隐藏时） |
| **右键拖拽** | 拖拽柔体质点 / 绘制曲线（线框可见时） |
| **右键长按** | 切换曲线线框显示 |
| **Ctrl+←/→** | 逆时针/顺时针旋转 90° |
| **R** | 顺时针旋转 90°（保存到元数据） |
| **B** | 切换贝塞尔曲线编辑模式 |
| **D** | 删除当前曲线 |
| **Ctrl+C** | 线框可见时复制曲线 / 否则复制文件到剪贴板 |
| **Ctrl+V** | 粘贴曲线到鼠标位置（线框可见时） |
| **Ctrl+X** | 剪切曲线（线框可见时） |
| **Ctrl+Z** | 撤销曲线编辑 |
| **Ctrl+Y / Ctrl+Shift+Z** | 重做曲线编辑 |
| **Del** | 移动当前文件到回收站 |
| **S** | 切换驻留模式 |
| **Alt+方向键** | 微调图片位置 |
| **Shift+←/→** | 视频快退/快进 5 秒 |
| **Shift+↑/↓** | 视频加速/减速 |
| **空格** | 视频暂停/播放 |
| **F11** | FBO 截图测试 |
| **ESC/Enter** | 退出 |

### 鼠标穿透
- 图片区域外：鼠标和键盘事件自动透传给桌面
- 图片区域内：接收所有交互事件
- 非置顶模式（`always_on_top=false`）：其他窗口在上面时不会误操作

## 配置 (icc.ini)

配置文件从上层目录优先读取，其次 exe 同目录。支持运行时热重载——修改 ini 保存后自动生效。

### 关键配置项

| 配置项 | 默认值 | 说明 |
|--------|--------|------|
| `always_on_top` | false | 窗口始终置顶 |
| `vsync` | true | 垂直同步（关=最高帧率） |
| `physics_fps` | 90 | 物理引擎固定迭代帧率 |
| `cloth_enabled` | false | 全图布料柔体开关 |
| `key_hold_delay` | 0.3 | 长按切图延迟（秒） |
| `key_repeat_rate` | 10 | 连续切图速率（张/秒） |
| `preload_count` | 20 | 后台预加载数量 |
| `small_image_skip_ratio` | 0.36 | 跳过小图阈值 |
| `sb_mesh_divisions` | 256 | 柔体网格细分度 |
| `sb_spring_k` | 2.8 | 柔体弹簧刚度 (N/m) |
| `sb_damping` | 0.002 | 柔体阻尼系数 |

完整参数及详细注释见 `icc.ini`。

## 元数据

图片旋转和曲线数据自动保存到文件元数据中：

| 格式 | 存储方式 |
|------|----------|
| JPEG | APP2 段 |
| PNG | tEXt chunk |
| 其他 | `.icc.json` sidecar 文件 |

## 技术要点

- **DirectComposition**：DX11 模式使用 `WS_EX_NOREDIRECTIONBITMAP` + DComp 实现透明窗口，GPU 全管线渲染
- **鼠标穿透**：`SetWindowRgn` 动态设置窗口命中区域为图片矩形，区域外自动穿透
- **VSync**：DComp 模式下 `Present(SyncInterval)` 不阻塞，使用 `IDXGIOutput::WaitForVBlank()` 实现硬件级垂直同步
- **物理固定步长**：累加器模式，显示帧率波动不影响物理模拟稳定性
- **崩溃报告**：集成 backward-cpp，自动捕获堆栈
