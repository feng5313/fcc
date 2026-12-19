#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

// 均衡器频段数量（ISO 标准十频段）
#define EQ_BAND_COUNT 10

struct FccConfig {
    // 图像显示
    int preloadCount = 20;   // 后台预加载数量
    // CPU 选核 (fcc.json "display.cpu_affinity")："48-63,70" 等 LP 规格；空/"all"=不限制。
    // 与钉核计算池共存时把 fcc 线程钉到空闲核；--cpu-affinity 命令行覆盖。
    std::string cpuAffinity;
    // CUDA 可见设备 (fcc.json "display.cuda_visible_devices")："1" / "0,1" 等；空=不限制。
    // 非空时在 mpv 硬解/DLSS 等任何 CUDA 上下文创建前导出为 CUDA_VISIBLE_DEVICES，
    // 把 fcc 进程的 CUDA 工作固定到指定卡（如与推理计算服务共卡时避开 GPU0）；--cuda-visible-devices 覆盖。
    std::string cudaVisibleDevices;
    float fitMargin = 0.1f;  // 适配屏幕时的边距比例（0.1 = 90% 屏幕）

    // 缩放
    float minScale = 0.001f;
    float zoomSpeedFactor = 1.03f;    // 滚轮缩放速度倍率
    float wheelZoomFactor = 1.15f;    // 滚轮缩放步进
    float keyboardZoomFactor = 1.2f;  // 键盘缩放步进
    float ctrlZoomSpeed = 0.2f;       // 按住Ctrl时缩放速度（正常速度的百分比）

    // 阴影
    bool shadowEnabled = true;  // 图片周围阴影开关（默认开）
    float shadowBlur = 28.0f;
    float shadowOpacity = 0.36f;
    float shadowSpread = 24.0f;

    // VR 重投影输出水平FOV(度) — 观看偏好参数(屏幕尺寸/观看距离因人而异):
    // 小FOV=透视自然畸变小但视野窄; 大FOV=视野大但 rectilinear 边缘拉伸感强。
    // 业界VR播放器(SKYBOX/DeoVR)屏幕模式均提供此调节(60~150°)。
    // 默认130°: 离线模拟实测 90/110°主体占比过大(近距VR源), 140°边缘现广角感。
    float vrFovDeg = 130.0f;
    // VR 输出投影 — 0=透视rectilinear(静止直线平直, 转动主体偏离中心
    // 时 1/cos² 拉伸), 1=圆柱cylindrical(lon/lat与像素线性对应, 转动任意位置
    // 畸变恒定, 水平直线略弯)。默认圆柱: 治"转动视角畸变严重"。
    int vrOutProj = 1;

    // 交互
    int clickThresholdMs = 500;   // 点击检测阈值（毫秒）
    float dragThreshold = 3.0f;   // 拖拽检测阈值（像素）
    float keyRepeatRate = 20.0f;  // 连续切图速率（张/秒）
    // (#16994) 长按判定阈值（秒）: 按住超过此值且未移动判定为长按
    // (右键长按/锚点长按整体拖动线框/键盘长按切图启动延迟/通用长按共用)
    float longPressHoldSec = 0.5f;

    // UI
    int infoBarDurationMs = 1000;    // 信息栏可见持续时间（毫秒）
    float zoomAnimDuration = 0.15f;  // 平滑缩放动画时长（秒）
    float toastDuration = 1.0f;      // Toast/悬浮提示 显示时长（秒）
    int toastWidth = 360;            // Toast/悬浮提示 文本最大宽度（像素），超宽自动换行 #2829
    bool toastDisabled = false;      // (#14327) 全局禁用所有 toast 提示（「提示引导」首行「禁用」勾选框）
    // (#2868) toast 固定锚点 — 拖动过 toast 后所有提示改在该位置弹出
    // (客户区坐标, 弹出/渲染时仍按屏幕边界钳制); 无效=默认跟随鼠标弹出。
    // 双击 toast 或设置面板「重置提示位置」恢复跟随鼠标。
    bool toastAnchorValid = false;
    float toastAnchorX = 0, toastAnchorY = 0;
    // 幻灯片模式切图间隔（秒，信息栏播放/暂停按钮开启）
    float slideshowInterval = 3.0f;
    // 后台加载提示(图片左下角黑边黄字)。第2类(插件/扩展/预加载图片/视频/
    // 缩略图)受此开关控制(默认关); 第1类(热重载/编译Shader)恒显示不受影响。
    bool busyIndicatorExtras = false;

    // 窗口
    bool alwaysOnTop = false;  // 窗口始终置顶
    // FPS 模式（可点击循环切换，持久化到 fcc.json）
    //   0 = 垂直同步 (vsync=true,  maxFps=1000哨兵不限)  FPS绿色
    //   1 = 自定义FPS上限 (vsync=false, maxFps=customFpsCap) FPS蓝色
    //   2 = 无限制   (vsync=false, maxFps=1000哨兵不限)  FPS橙色
    int fpsMode = 1;
    // 自定义FPS上限（fpsMode=1 用），10~300
    int customFpsCap = 120;
    // 特效级别 (信息栏开关, 持久化)
    //   0=无(特效全禁) 1=低 2=中 3=高(全开) 4=自动(帧率驱动, 默认)
    int fxQuality = 4;
    // 硬件性能不足标志 (#2344): 安装程序自动检测为无特效且用户未强制开启时
    // 写入。安装后禁用信息栏/设置窗口的特效级别调节(提示"特效未安装")。
    // 运行期只读, 不由应用自身修改。
    bool fxHwInsufficient = false;
    // 动态模式 (#3443): 特效更新频率策略。特效级别已固定为高(#3443),
    // 本字段接管原特效级别的设置位(设置窗滑条/信息栏点击切换)。
    //   0=静态: 所有特效不动态更新, 仅必要时更新(参数变化/图片缩放100ms稳定);
    //           粒子跳过淡入直接显示; 昼夜循环每5秒更新一次; FPS模式强制垂直同步
    //   1=节能: 海洋/云层/星空不动态更新, 仅必要时更新; 昼夜循环每1秒更新一次;
    //           FPS模式强制垂直同步
    //   2=动态: 正常更新(默认)
    // 安装时按实测帧率定默认: <30静态 / 30~60节能 / >60动态。
    int dynamicMode = 2;
    // 抗锯齿级别 (设置-显示页滑条, 持久化) — 控制粒子RT FXAA
    //   0=关闭(默认) 1=标准 2=高 3=超高 (粒子FXAA为单级实现, >0 即开)
    int antiAliasLevel = 0;
    // 以下字段由 fpsMode 派生，不再独立持久化（保留供设置面板兼容）
    bool vsync = false;              // 垂直同步（由 fpsMode 派生）
    int maxFps = 120;                // 最大帧率（由 fpsMode 派生；>=1000=不限哨兵）
    float cursorHideDelay = 10.0f;   // 鼠标静止后自动隐藏延迟（秒，10.0=不隐藏）
    int settingsWindowWidth = 800;   // 设置窗口宽度（像素）
    int settingsWindowHeight = 800;  // 设置窗口高度（像素）

    // 小图跳过阈值（跳过小于当前图 50% 的图片）
    float smallImageSkipRatio = 0.36f;

    // 贝塞尔曲线覆盖层
    int bezierControlPoints = 8;       // 每条曲线的控制点数量
    float bezierHandleRadius = 10.0f;  // 控制点抓取半径（屏幕像素）

    // 右键绘制参数（线框编辑模式）
    float sbRmbDrawMinDiameter = 8.0f;  // 右键绘制最小直径(像素): 形状最大边界尺寸小于此值则忽略
    float sbRmbDrawArcTimeMax = 5.0f;   // 弧线判定最大用时(秒): 绘制耗时超过此值不判为弧线
    float sbRmbDrawArcTurnbackDeg = 200.0f;  // 弧线掉头角度阈值(度):
                                             // 累计转角超过此值则掉头比例>10%, 不判为弧线
    float sbRmbDrawArcSagittaRatio =
        10.0f;  // 弧线弦高比阈值: 弦长/最大弦高>此值转为圆形, 否则转为椭圆

    // 物理
    float gravityFactor = 0.05f;  // 重力系数: sbGravity * gravityFactor = 实际参与计算的重力
    float forceFactor = 0.001f;   // 力度系数: 力/冲量/阻尼参数 * forceFactor = 实际值
    float sbGravity = 9.8f;       // 重力加速度(m/s²): 固定9.8
    int physicsFps = 90;          // 物理引擎固定迭代帧率(与显示帧率无关)
    // 鼠标位置「读取+更新到GPU」的统一固定频率(默认90Hz, 设置窗口可配置)。
    // 由 mousesample 固定步长累加器驱动, 帧率无关。与 physicsFps 完全独立(不耦合),
    // 即便默认同为90Hz也是两个独立旋钮: 鼠标更新节奏 ≠ 物理迭代节奏。
    int mouseFps = 90;
    float sbScale = 0.27f;     // 物理缩放: 1 NDC = 此值米
    float sbMass = 16.0f;      // 布料总质量(kg): 单质点质量 = |sbMass| / physDiv²
                               // 负值=浮力效果(重力反转, 粒子向上飘浮)
    float sbMinMass = 0.001f;  // 弹簧固有质量(kg): 粒子质量最小值，防止零质量导致数值不稳定
    int sbMeshDivisions = 256;
    int meshDivisions = 512;      // 渲染网格细分数(物理网格≤256由bilinear插值)
    // (#2899实测) 渲染网格 512→128(64²物理场2×奈奎斯特)无帧率收益: img3d段
    // 0.5ms 为 PS 像素成本(全屏图片采样+阴影), 顶点成本在 2080Ti 上不可测。
    // 维持 512: deform 曲率逼近平滑(画质优先), 顶点 fetch 成本可忽略。
    int sbIterations = 4;         // PBD距离约束迭代
    float sbDamping = 60.0f;      // 阻尼比zeta(无量纲, 0=无阻尼/永振荡, 1000=临界阻尼,
                                  // >1000=过阻尼) 实际zeta = sbDamping * forceFactor(0.001) 5=振荡,
                                  // 160=果冻感, 300=较快恢复(1-2秒), 1000=临界(不振荡), 1600=重阻尼
    float sbPokeStrength = 9.0f;  // 戳刺力度(m)
    float sbStiffness = 0.5f;     // PBD约束刚度(0~1): 保持相邻间距
    float sbSpringK = 12.0f;      // 位置弹簧刚度(N/m): rest=原图=重力平衡
    float sbInitialImpulse = 0.0f;   // 初始冲量(米): prevY偏移, 模拟重力释放
    float sbDragInfluence = 0.4f;    // 拖拽惯性(m/s²)
    float sbNestingMassMult = 3.0f;  // 嵌套曲线质量倍率: 每嵌套层内框质量乘以此值
    float sbDomeHeight = 0.02f;      // 布料穹顶中心高度(米): 线框范围内布料凸出程度

    // 布料间碰撞 (参考softbodies project)
    int sbCollisionIterations = 3;  // 碰撞迭代次数: 0=禁用, 2-4推荐

    // 布料物理全局开关
    bool sbEnabled = true;  // 布料物理全局开关(默认开): false=禁用所有布料物理

    // 全图布料模式 (无曲线时: 整张图片作为全图布料)
    // 独立于曲线布料参数, 模拟真实全图布料物理
    bool clothEnabled = true;       // 全图布料开关(默认开)
    int sbClothMeshDivisions = 64;  // 全图布料物理网格细分数(64=64×64=4096质点)
    float sbClothMass = 10.0f;      // 全图布料总质量(kg): 单质点质量 = sbClothMass /
                                    // (sbClothMeshDivisions²)
    float sbClothDamping = 500.0f;  // 全图布料阻尼比zeta(无量纲, 0=无阻尼/永振荡, 1000=临界阻尼)
                                    // 实际zeta = sbClothDamping * forceFactor(0.001)
                                    // 5=振荡, 160=果冻感, 300=较快恢复(1-2秒), 500=快速恢复(0.3秒),
                                    // 1000=临界(不振荡)
    float sbClothSpringK = 15.0f;   // 全图布料弹簧刚度(N/m): 回弹力
    float sbClothStiffness = 0.95f;      // 全图布料PBD约束刚度(0~1): 保持网格形状
    float sbClothDragInfluence = 3.0f;   // 全图布料拖拽惯性: 拖动时内部质点滞后程度
    float sbClothInitialImpulse = 2.0f;  // 全图布料初始冲量(米): 打开时轻微晃动

    // 全图布料模式右键拖拽参数 (独立于曲线模式)
    float sbClothRmbDragBreak = 0.0562f;     // 全图布料右键拖拽截断距离(米)
    float sbClothRmbDragRadius = 0.12f;      // 全图布料右键拖拽影响半径(米)
    float sbClothRmbDragStrength = 0.99f;    // 全图布料右键拖拽力度(0~1)
    float sbClothRmbImpulse = 8.0f;          // 全图布料右键单击冲量(米)
    float sbClothRmbImpulseRadius = 0.036f;  // 全图布料右键单击影响半径(米)
    float sbMaxStretch = 1.16f;              // 布料质点间最大拉伸倍率(相邻距离最多拉长此倍)
    float sbClothMaxStretch = 1.15f;         // 全图布料质点间最大拉伸倍率

    // 右键交互
    float sbRmbImpulse = 28.0f;         // 右键单击冲量(米): 中心最大位移
    float sbRmbImpulseRadius = 0.016f;  // 右键单击影响半径(米)
    float sbRmbDragBreak = 0.260f;      // 右键拖拽截断距离(米): 超过则释放
    float sbRmbDragRadius = 0.03f;      // 右键拖拽影响半径(米)
    float sbRmbDragStrength = 1.2f;     // 右键拖拽力度(0~1): 每步追上目标
    // (#16994) rmbHoldDuration已并入交互节longPressHoldSec统一长按判定阈值

    // 内嵌图片显示宽度（无参数启动时，fcc.jpg 的显示宽度，像素；高度按宽高比自适应）
    int embeddedDisplayWidth = 1000;

    // 图片另存为
    int jpegQuality = 95;  // JPEG 保存质量（1-100，默认95）

    // 视频控制面板高度（像素，鼠标悬停底部时显示）
    int videoPanelHeight = 32;
    // 视频面板自动隐藏（false=默认始终显示，true=鼠标悬停时才显示）
    bool videoPanelAutoHide = false;

    // (#2665风主令) 硬件直通 — mpv在插件vid窗内GPU直呈(硬解零拷贝), 宿主只挖洞;
    // 右键菜单"视频控制"最后一项开关, 低性能硬件(集显级/无卡)默认开。
    // 直通期仅支持90°整数倍旋转, 不支持任意角旋转与左右翻转。
    bool hwDirect = false;

    // 音乐控制面板自动隐藏（false=默认不隐藏）
    bool musicPanelAutoHide = false;
    bool musicInfoBar = true;          // 音乐模式显示信息栏（默认显示）
    int musicCoverWidth = 1000;        // 音乐模式封面显示宽度（像素）
    bool musicCoverForceNone = false;  // 音乐封面"无"模式：切歌时始终使用内嵌fcc.jpg

    // UI字体设置（影响除歌词外的所有UI文本）
    std::string uiFontName;  // 界面字体Family名称（空=默认字体）
    int uiFontSize = 15;     // 界面字号（0=使用默认15px）

    // 歌词显示设置
    int lyricsFontSize = 18;     // 歌词字号（像素）
    std::string lyricsFontName;  // 歌词字体Family名称（空=默认字体）
    int lyricsColorR = 255;      // 歌词前景色 R (0-255)
    int lyricsColorG = 215;      // 歌词前景色 G
    int lyricsColorB = 0;        // 歌词前景色 B
    int lyricsShadowR = 0;       // 歌词阴影色 R
    int lyricsShadowG = 0;       // 歌词阴影色 G
    int lyricsShadowB = 0;       // 歌词阴影色 B

    // 视频/音乐音量（持久化到 fcc.json）
    int mediaVolume = 50;

    // 音频会话音量自愈(#2154): Windows音量混合器记忆的本应用会话音量<100%
    // 时播放期间自动恢复, 使输出音量完全由fcc自身音量控制决定
    bool audioSessionHeal = true;

    // 均衡器设置（持久化到 fcc.json）
    float audioBalance = 0.0f;  // 声道平衡: -1.0=全左, 0.0=居中, +1.0=全右
    // EQ 增益 (dB, -20~+20, 0=平坦), 对应 EQ_BAND_FREQS
    float eqGains[EQ_BAND_COUNT] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

    // 速退模式 (切换入口: Shift+Q/信息栏"速退"按钮, 左键长按不触发切换)
    // (#16995) 长按判定上限(秒): 按住超过此值不再判定为长按(长按状态结束)
    float longPressMaxDuration = 2.0f;
    bool defaultResidentMode =
        false;  // 默认速退模式：true=启动时速退开启(residentMode=false)，false=启动时速退关闭(residentMode=true)
    // 允许多开 — 新实例以驻留(速退关)模式启动时不终止已有实例；
    // 速退模式只允许单实例：新实例速退开启时照常替换旧实例
    bool allowMultiInstance = false;
    int defaultWheelMode = 0;  // 默认滚轮模式：0=Zoom(缩放), 1=Switch(切图)
    // 安全 — 插件/RPC/Lua 真实文件IO白名单总开关(#3367)：false=仅目录/json/lrc/
    // fcc关联媒体扩展名(内置+插件注册)，true=放开任意路径(用户自行承担风险)
    bool allowAnyFileIO = false;

    // EDSR 超分辨率放大
    bool srEnabled = true;                    // 超分辨率开关（默认开）
    std::string srGpuDevice = "RTX 2080 Ti";  // EDSR使用的GPU设备名
    float srTriggerZoomFullscreen = 1.5f;     // 超过全屏时的最小SR触发比例（停止操作300ms后）
    float srTriggerZoomSmall = 2.0f;          // 未超全屏时的最小SR触发比例（停止操作300ms后）
    int srIdleMs = 300;                       // 停止缩放/拖动后的等待时间（毫秒）
    std::string srModelPath = "3rd/models/EDSR_x4.onnx";  // EDSR ONNX模型路径
    int srTileSize = 128;                                 // 分块推理大小（像素）
    int srTileOverlap = 16;                               // 分块重叠大小（像素，避免拼接缝）
    int srMemoryPct = 80;                                 // SR缓存内存预算（系统内存百分比）
    int srScaleFactor = 4;                                // EDSR放大倍数（4=EDSR_x4）

    // 微风 (Wind) — 恒定风+间歇风叠加为微风; 微风+声浪叠加为全局风力
    // 风速(米/秒)→风力(N)换算基准: 力 = 风速 × kWindForcePerMps × forceFactor
    // (满档36米/秒 ≈ 旧"风力"满档 3×力度最大1N×forceFactor, 量级衔接无缝)
    static constexpr float kWindForcePerMps = 0.1f;
    // 出厂预设 (#3027: 恒定风0.6→1.5 / 间歇风0.2→0.5; Legacy* 供旧 json 预设升级判定)
    static constexpr float kWindConstantDefault = 1.5f;
    static constexpr float kWindStrengthDefault = 0.5f;
    static constexpr float kWindConstantLegacyDefault = 0.6f;
    static constexpr float kWindStrengthLegacyDefault = 0.2f;
    bool windEnabled = true;       // 微风开关(默认开), 运行时键鼠设置可绑定切换(默认无键)
    float windIntervalMin = 0.0f;  // 间歇风: 随机间隔最小值(秒)
    float windIntervalMax = 0.1f;  // 间歇风: 随机间隔最大值(秒)
    float windForceMin = 0.0f;     // 间歇风: 随机力最小值(牛顿)
    float windForceMax = 0.1f;     // 间歇风: 随机力最大值(牛顿)
    float windDuration = 0.3f;     // 间歇风: 渐进渐消总时间(秒): 0→峰值→0的完整周期
    float windDirection =
        270.0f;  // 微风方向(恒定/间歇共用): 3D空间风向(与天空云风向同语义#11549) —
                // 0=北(+Z画面深处), 90=东(右), 顺时针; 默认270(西); -1=随机
    float windWavelength = 0.4f;  // 间歇风: 波纹波长(米), 正弦波空间周期, 值越大波纹越宽
    float windFrequency = 0.8f;   // 间歇风: 波纹频率(Hz), 波纹随时间移动的速度
    float windConstant = kWindConstantDefault;  // 恒定风0~36米/秒: 稳定持续风力(无包络/无间隔,
                                  // 方向=windDirection), 与间歇风叠加为微风 (#2486)
    float windStrength = kWindStrengthDefault;  // 间歇风0~36米/秒: 阵风档位, 乘在力度min/max
                                  // 随机域上 (#2486: 原"风力"0~3默认1, 改米/秒语义)
    float windTurbulence = 0.2f;  // 全局湍流强度0~2: 微风面板滑条, 粒子风场
                                  // 噪声调制的统一全局参数 (默认0.2)

    // 树林/草地随风摆动 — 识别=形态学几何, 摆动=树草共用弹簧
    // 位移∝windAmp 全程线性(稳态不触cap), cap 仅作阵风/惯性瞬态安全钳。
    float swayCapTree = 0.006f;         // 树摆动位移上限(UV): 瞬态钳≈30px@4K; 满风稳态≈12px
    float swayGrassAmpMult = 2.0f;      // 草摆动幅度上限 = 树上限 × 此倍数
    float swayGrassFreqMin = 0.5f;      // 草摆动频率下限(Hz); 风速<阈值时固定
    float swayGrassFreqMax = 2.0f;      // 草摆动频率上限(Hz)
    float swayGrassFreqWindLo = 3.0f;   // 风速<此值 → 草频率固定FreqMin
    float swayGrassFreqWindHi = 10.0f;  // 风速≥此值 → 草频率取FreqMax (线性段)
    // 树摆动频率按树高线性插值 (范围0.5~1Hz — 高树慢矮树快)
    float swayTreeFreqShort = 1.0f;  // 矮树摆动频率 (Hz) — 树高≈0 → 此值
    float swayTreeFreqTall = 0.5f;   // 高树摆动频率 (Hz) — 树高≥HeightRef → 此值
    float swayTreeFreqHeightRef =
        0.25f;                       // 树高(UV=rootY-vTop)线性段上界: 0→FreqShort, 此值→FreqTall
    float swayGrassBendVLen = 2.0f;  // 草纵向弯曲: 高度内波长数 (波长=高/此值; 需求: 波长=高/2)
    float swayGrassBendVAmp = 5.0f;  // 草纵向弯曲: 波幅 = 宽 / 此值 (需求: 波幅=宽/5)
    float swayGrassWaveHLen = 3.0f;  // 草横向伸缩水波: 宽度内波长数 (波长=宽/此值; 需求: 波长=宽/3)
    float swayGrassStretchAmp =
        0.12f;  // 草横向伸缩率幅 (伸缩式水波, 节点两侧像素拉伸/压缩, 无平移切割)
    float swayGrassWaveWindGain =
        1.6f;  // 草两向波动风幅门控增益 (幅度×saturate(windAmp×此值); 无风→波动静默)
    float swayGrassWaveHTimeMul =
        1.0f;  // 草横波时间频率倍率 (×grassFreq; 需求: 频率=摆动频率 → 恒1.0)
    float swayGrassBendVTimeMul = 1.0f;  // 草纵弯时间频率倍率 (×grassFreq)
    float swayGrassDriveGain = 2.0f;     // 草弹簧驱动增益 (轻质: 同风响应倍数)
    float swayTreeBendAmp = 0.80f;       // 树弹簧角→UV位移系数 (满风顶摆≈12px@4K)
    float swayGrassBendAmp = 12.0f;      // 草弹簧角→UV位移系数 (满风草梢≈28px@4K)
    // 识别 (sway_recog 贝塞尔直算 — UV 单位, 线框凸起=实体一一对应)
    float recogMinDepth = 0.006f;      // 最小凸起深度 (UV) — 去锚点抖动
    float recogBladeMaxW = 0.01f;      // 窄条判定: 宽 (UV) ≤ 此值 → 草叶
    float recogBladeMinDepth = 0.01f;  // 草叶最小凸起深 (UV)
    float recogEllCrownV = 0.55f;   // 椭圆树冠底 = 中心v + 此值×短半轴 (出界时垂直半径压到线框底)
    float recogRootSkewMax = 1.0f;  // 草根水平偏移上限 (×凸起宽)
    float recogTrunkTopRatio = 0.55f;  // 树干黄线顶 = peakV + 此值×(rootY−peakV) (0=峰点 1=线框底)

    // 挂饰摆动 (dx11_ornament 多段链物理; 倍率作用于类型基准: 穗kC=14/c=0.32, 链kC=40/c=0.45)
    float ornSwayAmp = 1.0f;   // 摆动幅度倍率 (乘微风/声浪驱动力幅)
    float ornSwayFlex = 1.0f;  // 柔性倍率 (乘段间曲率张力kC; 高=甩尾幅度大传播快)
    float ornSwayDamp = 1.0f;  // 阻尼倍率 (乘cDamp; 高=摆动收敛快, 低=余摆持久)

    // 声浪 (AirWave) — 音乐实时音频驱动的柔体力系统
    bool airwaveEnabled = true;       // 声浪开关(默认开)
    bool airwavePanelOpen = false;    // 声浪面板开关(默认关, 运行时不持久化)
    float airwaveBaseForce = 0.03f;   // 声浪基础力度(×forceFactor后为实际力基准)
    float airwaveVolume = 1.0f;       // 整体声浪力度系数(乘到所有力度上)
    float airwaveDuration = 0.16f;    // 声浪持续时间(秒): 力度从峰值衰减的时间常数
    float airwaveWavelength = 0.4f;   // 声浪波纹波长(米): 正弦波空间周期
    float airwaveFrequency = 2.0f;    // 声浪波纹频率(Hz): 波纹随时间移动的速度
    float airwaveBeatMult = 50.0f;    // 律动倍率(基础力度×此值)
    float airwaveBassMult = 100.0f;   // 重低音爆发力度倍率
    float airwaveIdleMult = 1.0f;     // 全图气动: 音乐模式默认1; 图片模式自动设置
                                      // (有线框/水波/粒子→0, 无特效→音乐1/非音乐0), 用户可面板改
    float airwaveDirection = 330.0f;  // 力度方向(事件力度): 3D空间风向(同云风向语义#11550) — 0=北(+Z画面深处), 90=东(右), 顺时针; -1=随机
    float airwaveAeroDirection = 300.0f;  // 气动方向(全图气动): 3D空间风向同上语义; -1=随机
    float airwaveClothBoost = 10.0f;  // 声浪对全图布料的力度倍率(仅影响布料粒子, 不影响线框柔体)
    bool airwaveSoundField = true;    // 声场模式开关(默认开): 事件驱动的空间声场冲击
    // 大音量重低音对 昆虫/飞鸟/鱼群 的驱散效果开关(默认关; 无UI, RPC airwave/disperse 控制)
    // 运行期开关: 不落盘(不进 fcc.json), 每次启动恒为关
    bool airwaveDisperse = false;
    // 注: 声浪分析统一使用系统音频模式(WASAPI Loopback捕获), 捕获窗口固定50ms,
    //     不分析MIDI产生物理冲击 (无需配置项)

    // 粒子系统风力叠加系数 (粒子受微风/声浪影响的强度)
    float particleBreezeScale = 20000.0f;   // 微风→粒子风力叠加系数
    float particleAirwaveScale = 15000.0f;  // 声浪→粒子风力叠加系数
    // 粒子自定义预设 (JSON字符串, 包含用户保存的预设和内置预设改名)
    std::string particleCustomPresets;
    // 导入模型粒子记录 (JSON数组串: ident/preset/path/density/merge/animMask/items)
    std::string particleImports;

    // 天气系统 (动态天空/体积云/昼夜/海洋) — 可调参数为 per-image
    // (.fcc_cache "weather"节); 此处仅全局 UI 状态与用户自定义预设
    bool weatherPanelOpen = false;     // 天气面板开关 (K键切换)
    std::string weatherCustomPresets;  // 用户自定义天气预设 (JSON串)
    // 实时天气 (#2133): lua/weather.lua 获取真实天气驱动天气系统模拟
    bool weatherLiveEnabled = false;      // 「实时天气」开关 (天气粒子区块下方)
    std::string weatherLiveLocation;      // 地址/城市 (空=IP自动检测并填入)
    float weatherLivePeriodMin = 30.0f;   // 更新周期 (分钟)

    // UI 主题（默认黑底白字 + 蓝色系强调）
    // 含 Alpha 透明通道（0=全透明, 255=不透明），设置窗口可自选且生效
    int themeBgR = 0;        // 背景色 R (0-255)
    int themeBgG = 0;        // 背景色 G
    int themeBgB = 0;        // 背景色 B
    int themeBgA = 255;      // 背景色透明度 A (0-255)
    int themeTextR = 255;    // 文字色 R (0-255)
    int themeTextG = 255;    // 文字色 G
    int themeTextB = 255;    // 文字色 B
    int themeTextA = 255;    // 文字色透明度 A (0-255)
    int themeAccentR = 66;   // 强调色 R — 按钮/滑块/标签等控件色系 (默认亮蓝 #4296FA)
    int themeAccentG = 150;  // 强调色 G
    int themeAccentB = 250;  // 强调色 B
    int themeAccentA = 255;  // 强调色透明度 A (0-255)

    // 调试日志（默认关闭。仅 --debug/--log/--test-all/--auto-test 开启；
    // fcc.json 的 debug 字段不控制日志输出）
    bool debug = false;

    // 统一日志: 恒开启文件日志(%TEMP%\fcc_log.txt, 512MB上限)
    bool debugLogAlways = false;

    // 大模型 AI 助手 (OpenAI兼容 /v1/chat/completions; L键交互窗口)
    std::string llmApiUrl = "";   // API基础URL
    std::string llmModel = "";    // 模型名
    std::string llmApiKey = "";   // API密钥
    bool llmVision = true;        // 多模态: SCREENSHOT工具附截图(base64 PNG)
    bool llmReasoning = false;    // Qwen3思考模式(enable_thinking; on: temp=0.6/top_p=0.95)
    float llmTemperature = 0.6f;  // 采样温度(reasoning自动覆盖)
    int llmMaxSteps = 99999999;   // agent最大工具循环轮数(风主指示: 默认不设限)
    int llmMaxTokens = 30000;     // 单次请求max_tokens
    std::string llmWorkDir;       // agent工作目录(空=当前图片目录; read/write/grep/cmd相对路径基准)
    bool llmToolFile = true;      // 工具: read/write/grep(文件读写搜索)
    bool llmToolWeb = true;       // 工具: web_search(网页搜索)
    bool llmToolCmd = true;       // 工具: cmd(命令执行)
    std::vector<std::string> llmPromptHistory;  // AI助手提示词历史(最新在前; 上键弹列表)

    // 插件动态加载
    bool opencvPluginEnabled = true;  // OpenCV SR插件开关（默认开）
    bool mpvPluginEnabled = true;     // MPV视频插件开关（默认开）
    // 通用插件开关：key=DLL文件名(如"fcc_lua_plugin.dll"), value=启用
    std::map<std::string, bool> pluginSwitches;
    // 扩展包开关：key=包名(extensions/一级子目录名), value=启用
    // (lua插件加载扩展包时经 config_get_bool("extension_enabled:<pkg>") 查询)
    std::map<std::string, bool> extensionSwitches;
    // 用户添加的本地扩展/插件目录(#9320, 不复制不链接): 扫描器原生支持。
    // localExtensionDirs: 绝对路径, 包名=目录 basename, 扫描其顶层 *.lua
    // (lua插件经 Env "extensions.localDirs" 读取; 热重载快照同源)
    // localPluginDirs: 目录内根级 fcc_*.dll 被 plugin_host 扫描
    std::vector<std::string> localExtensionDirs;
    std::vector<std::string> localPluginDirs;

    // (#15387) .fcc 内嵌启动脚本开关: 打开文档(进编辑器)时自动执行文件级 text
    // 元数据条目 name=="startup.lua"(经 lua 插件 worker, 错误降级为日志)。
    // 能力边界: 内嵌脚本与 <exe>/lua/*.lua 插件脚本同级权限 — LuaJIT 标准库
    // 全开(io/os)、fcc.* 含宿主文件IO(VFS无白名单)/http; 关闭后不执行(条目
    // 仍可编辑/语法检查)。lua 侧可查 fcc.config_get_bool("luaEmbeddedScript")。
    bool luaEmbeddedScript = true;

    // ── 截屏录屏(#2304) ──
    std::string captureSaveDir;         // 保存目录（空=用户图片目录; 视频截帧同用此目录 #10893）
    bool captureFullscreen = false;     // 截屏录屏FB=全屏(true)或图片区域(false)
    double videoRecScale = 1.0;         // 视频缩放比例0.1~2: 开始时图片区域分辨率×此值=最终编码分辨率
    int videoRecResPreset = 0;          // #10884: 分辨率预设高度(0=按比例用缩放条; 2160/1440/1080/720/480=锁定高度,宽按比例)
    int videoRecFps = 30;               // 帧率1~60(滑动条)
    int videoRecQuality = 88;           // 1-100(码率由质量推导), 默认88
    int videoRecCodec = 0;              // 0=H.264 1=HEVC 2=WEBM(AV1) (#2978; 均硬件编码器, H264无硬编时系统软编回退)
    bool captureIncludeUI = false;      // 截屏/录屏回读含UI(默认否=只录渲染FB)
    bool captureIncludeDesktop = false; // 截屏/录屏含桌面及其他应用(GDI BitBlt屏幕合成)
    int videoRecMaxDuration = 30;       // #10865: 最大时长5-600秒(超时自动停止)
    bool videoRecAudio = true;          // 录制音频(本进程loopback, 不可用回退系统)
    int videoRecAudioBitrate = 192;     // 音轨码率 kbps(128/192/256/320; MP4=AAC, WebM=Opus)
    // 文件关联
    bool associateImages = false;  // 图片文件关联开关（即时生效）
    bool associateVideos = false;  // 视频文件关联开关（即时生效，需MPV插件）
    bool associateMusic = false;   // 音乐文件关联开关（即时生效，需MPV插件）
    bool autoAssociate = true;     // 全自动关联：启动时补全未关联的支持类型（默认开）

    // 首次启动关联提示（"不再提示"标志，持久化到 fcc.json）
    bool assocPromptDismissed = false;

    // AV1扩展安装提示（编辑器保存fcp时检测"硬件支持但AV1 Video
    // Extension未装"提示安装；"不再提示"标志持久化）
    bool av1ExtPromptDismissed = false;

    // 桌面背景（fcc 桌面模式：进程受保护，登录后自动恢复）
    bool desktopWallpaperEnabled = false;
    std::string desktopWallpaperPath;  // 设为背景时的媒体路径
    int desktopWallpaperMode = 0;      // 0=Fit(适应), 1=Stretch(拉伸), 2=Clone(克隆)
    bool desktopWallpaperLive = true;  // false=系统壁纸模式(静态图无3D数据/特效无, 不驻留fcc) #2334
    // Clone 模式下用户自定义的缩放/位移（进程重启后恢复）
    float desktopWallpaperScale = 1.0f;
    float desktopWallpaperOffsetX = 0.0f;
    float desktopWallpaperOffsetY = 0.0f;
    // 桌面壁纸模式保存的音量（Clone=维持原音量, Fit/Stretch=0静音）
    int desktopWallpaperVolume = -1;  // -1=未设置
    // 启用前的系统壁纸（取消时恢复；勿存 TranscodedWallpaper / fcc 缓存）
    std::string desktopWallpaperPrevPath;
    std::string desktopWallpaperPrevStyle;
    std::string desktopWallpaperPrevTile;
    std::string desktopWallpaperPrevBackup;  // 本地备份文件路径
    std::string desktopWallpaperPrevBg;      // 桌面背景色 "R G B"（Fit 不满屏时用）

    // 截屏功能（全局热键触发，启动 fcc.exe --screenshot 子进程）
    bool screenshotEnabled = true;    // 截屏功能总开关
    int screenshotHotkeyVk = 0x58;    // 默认 'X' 键 (Ctrl+Alt+X)
    int screenshotHotkeyMods = 0x03;  // Win32: MOD_ALT(0x01) | MOD_CONTROL(0x02) = 0x03 = Ctrl+Alt
    bool screenshotRegisterGlobal = true;  // 是否注册全局热键（安装时可选）

    // 自动更新（docs/pay.md §4.5 / §5.2 P5；fcc.json "update" 节）
    bool updateRemindEnabled = true;  // 有新版本时提醒（Toast；默认开）
    bool updateAutoEnabled = true;    // 自动更新：后台静默下载，退出时安装（默认开，
                                      // VSCode 模型 #3550；compat v1→v2 迁移存量 false）
    long long updateLastCheckFt = 0;  // 上次检查尝试时刻（FILETIME，无论成败；
                                      // <24h 不再自动检查：一天最多一次 #12500；
                                      // 更新链失败的重试不受此节流 #3550）

    // 崩溃报告（docs/pay.md §4.6；fcc.json "crash" 节）
    // 禁用崩溃报告弹窗（默认勾选，#11606）：勾选 = 启动时不自动弹报告窗口，
    // 报告仍在本地记录/符号化；设置面板与崩溃窗「不再提示」复选框同一状态。
    bool crashSilent = true;
};

extern FccConfig g_config;

// 均衡器标准十频段中心频率 (Hz)
static const float EQ_BAND_FREQS[EQ_BAND_COUNT] = {31,   62,   125,  250,  500,
                                                   1000, 2000, 4000, 8000, 16000};
// 均衡器频段显示标签
static const char* EQ_BAND_LABELS[EQ_BAND_COUNT] = {"31", "62", "125", "250", "500",
                                                    "1k", "2k", "4k",  "8k",  "16k"};
