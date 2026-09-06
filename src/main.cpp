// ============================================================================
// fcc — 极简图片浏览工具（GL/跨平台入口，DX11 模式见 main_dx11.cpp）
// 架构：ImGui + GLFW/OpenGL 渲染到 FBO，逐像素合成，各平台呈现：
//   Windows: UpdateLayeredWindow（可靠的逐像素 Alpha）
//   Linux/macOS: GLFW_TRANSPARENT_FRAMEBUFFER（原生透明）
//
// 入口点：参数解析 → 初始化 → 主循环 → 清理
// 所有子系统逻辑委托给模块化组件。
// ============================================================================
#include "backward.hpp"

#include "config.h"
#include "curve.h"
#include "fcc_version.h"
#include "image_list.h"
#include "media_api.h"
#include "render_backend.h"
#include "shader_manager.h"  // #1632: shader 外部化+热重载
#include "dx11_context.h" // DX11 Present (FCC_USE_DX11模式)
#include "particle/particle_ui.h"
#include "softbody.h"
#include "softbody_render.h"
#include "viewer.h"

#include "file_association.h"
#include "gl_helpers.h"
#include "image_ops.h"
#include "input_handler.h"
#include "mouse_sampler.h"  // #7641 统一鼠标位置采样/平滑（固定频率, 帧率无关）
#include "log.h"
#include "preloader.h"
#include "renderer.h"
#include "ui_theme.h"
#include "settings_ui.h"
#include "file_write_guard.h"
#include "test_runner.h"
#include "texture_cache.h"
#ifdef _WIN32
#include "desktop_wallpaper.h"
#include "platform_win32.h"
#endif

// 粒子系统
#include "particle/particle_ui.h"

// 内嵌图片数据 (res/fcc.jpg)
#include "fcc_jpg.h"

#ifdef _WIN32
#include "platform_win32.h"
#endif

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include "imgui_impl_opengl3_loader.h"

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include <GLFW/glfw3.h>
#ifdef _WIN32
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

namespace fs = std::filesystem;

// 全局查看器状态（在此定义，在 viewer.h 中声明为 extern）
ViewerState g_viewer;

#include "plugins/plugin_host.h"

// ============================================================================
// 视频纹理管理的前向声明（主循环本地使用）
// ============================================================================
#ifdef _WIN32
// 视频 FBO 与 GL 常量
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
#endif

// ============================================================================
// 主函数
// ============================================================================
int main(int argc, char **argv) {
  backward::SignalHandling sh;

  // Windows 高 DPI：须在任何窗口创建之前启用
#ifdef _WIN32
  enableDpiAwareness();
#endif

  // === 全局随机数种子: 高精度时间初始化 ===
  // 确保每次启动FCC时，所有用到rand()的地方都产生不同的随机序列
  {
    auto now = std::chrono::high_resolution_clock::now();
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                  now.time_since_epoch())
                  .count();
    srand((unsigned int)(ns & 0xFFFFFFFFu));
  }

#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);
  killExistingInstance();

  // Windows: Unicode 安全的 UTF-8 参数替换 argv
  auto utf8Argv = getUtf8Argv();
  int realArgc = (int)utf8Argv.size();
  std::vector<char *> argvPtrs;
  for (auto &s : utf8Argv)
    argvPtrs.push_back(s.data());
  argvPtrs.push_back(nullptr);
  argv = argvPtrs.data();
  argc = realArgc;
#endif

  // ---- 解析命令行 ----
  std::string pathArg;
  bool debugMode = false, testAll = false;
  bool shotMode = false, testDragMode = false, logPositions = false,
       noExit = false;
  bool desktopWallpaperCli = false;
  std::string shotOut;

  if (argc < 2) {
    // 无参数运行: 使用内嵌fcc.jpg
    dbgPrint("[fcc] 无参数运行，加载内嵌图片\n");
    pathArg = "__embedded__";
  }
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--debug") == 0 || strcmp(argv[i], "--log") == 0)
      debugMode = true;
    else if (strcmp(argv[i], "--test-all") == 0)
      testAll = true;
    else if (strcmp(argv[i], "--test-drag") == 0) {
      testAll = true;
      testDragMode = true;
    } else if (strcmp(argv[i], "--log-positions") == 0) {
      logPositions = true;
      noExit = true;
    } else if (strcmp(argv[i], "--no-exit") == 0) {
      noExit = true;
    } else if (strcmp(argv[i], "--cpu") == 0) {
      setForceCPUSoftBody(true);
    } else if (strcmp(argv[i], "--desktop-wallpaper") == 0) {
      desktopWallpaperCli = true;
    } else if (strcmp(argv[i], "--shot") == 0) {
      shotMode = true;
      if (i + 1 < argc && argv[i + 1][0] != '-')
        shotOut = argv[++i];
    } else
      pathArg = argv[i];
  }
  if (pathArg.empty()) {
    // 无路径参数(如仅--debug): 使用内嵌fcc.jpg
    dbgPrint("[fcc] 未指定路径，加载内嵌图片\n");
    pathArg = "__embedded__";
  }

  setTestFlags(testAll, testDragMode, logPositions, noExit);

  // 启用调试日志 (#1591: 仅显式 --debug/--log/--test-all 时开启)
  if (debugMode || testAll)
    setDebugEnabled(true, "");
  else
    setDebugEnabled(false, "");

  // ---- 配置：尽早加载（桌面背景恢复需要 path） ----
  {
    wchar_t exePathBufW[MAX_PATH];
    GetModuleFileNameW(nullptr, exePathBufW, MAX_PATH);
    fs::path exeDirW(exePathBufW);
    exeDirW = exeDirW.parent_path();
    // Convert to UTF-8
    std::wstring ws = exeDirW.wstring();
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string exeDir;
    if (len > 0) {
      exeDir.resize(len - 1);
      WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, exeDir.data(), len, nullptr, nullptr);
    }
    settingsInit(exeDir);
  }
#ifdef _WIN32
  if (desktopWallpaperPrepareStartup(desktopWallpaperCli, pathArg)) {
    dbgPrint("[fcc] 桌面背景模式启动\n");
  }
#endif

  // ---- 内嵌图片: 无参数运行时加载 fcc.jpg ----
  if (pathArg == "__embedded__") {
    // 写入临时文件
    char tmpDir[MAX_PATH];
    GetTempPathA(MAX_PATH, tmpDir);
    std::string embeddedPath = std::string(tmpDir) + "fcc_embedded.jpg";
    FILE* f = fopen(embeddedPath.c_str(), "wb");
    if (f) {
      fwrite(fcc_jpg_data, 1, fcc_jpg_size, f);
      fclose(f);
      pathArg = embeddedPath;
      dbgPrint("[fcc] 内嵌图片写入: %s (%zu bytes)\n", embeddedPath.c_str(), fcc_jpg_size);
    } else {
      dbgPrint("[fcc] 无法写入临时文件\n");
      return 1;
    }
  }

  // 音乐文件：设置独占模式（不添加图片/视频到列表）
  bool inputIsMusic = ImageList::isMusicFile(utf8ToPath(pathArg));
  ImageList::setMusicOnly(inputIsMusic);
  ImageList::setIncludeMusic(inputIsMusic);

  // ---- 图像列表 ----
  // Windows: UTF-8路径字符串需要正确转换为fs::path
#ifdef _WIN32
  {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, pathArg.c_str(), -1, nullptr, 0);
    std::wstring wpath(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, pathArg.c_str(), -1, wpath.data(), wlen);
    if (wlen > 0 && wpath.back() == L'\0')
      wpath.pop_back();
    g_viewer.images.build(fs::path(wpath));
  }
#else
  g_viewer.images.build(fs::path(pathArg));
#endif
  if (g_viewer.images.empty()) {
    dbgPrint("未找到图片\n");
    return 1;
  }
  dbgPrint("[fcc] 输入=%s 索引=%d 来源=%s\n", pathArg.c_str(),
           g_viewer.images.currentIndex(),
           g_viewer.images.source(g_viewer.images.currentIndex()).c_str());

  // 加载覆盖层状态（旋转 + 来自 .fcc.json 的曲线）
  g_overlay.rotations = &g_viewer.imageRotations;
  g_overlay.setCurrentImage(
      g_viewer.images.source(g_viewer.images.currentIndex()));

  // ---- GLFW 窗口（隐藏窗口 + GL 上下文）----
  if (!glfwInit())
    return -1;

  GLFWmonitor *monitor = glfwGetPrimaryMonitor();
  const GLFWvidmode *mode = glfwGetVideoMode(monitor);

#ifdef _WIN32
  glfwWindowHint(GLFW_TRANSPARENT_FRAMEBUFFER, GLFW_FALSE);
#else
  glfwWindowHint(GLFW_TRANSPARENT_FRAMEBUFFER, GLFW_TRUE);
#endif
  glfwWindowHint(GLFW_DECORATED, GLFW_FALSE);
  glfwWindowHint(GLFW_FLOATING, GLFW_TRUE);
  glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);
  glfwWindowHint(GLFW_ALPHA_BITS, 8);
  glfwWindowHint(GLFW_RED_BITS, mode->redBits);
  glfwWindowHint(GLFW_GREEN_BITS, mode->greenBits);
  glfwWindowHint(GLFW_BLUE_BITS, mode->blueBits);
  glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);

  g_window = glfwCreateWindow(64, 64, "fcc", nullptr, nullptr);
  if (!g_window) {
    glfwTerminate();
    return -1;
  }

#ifdef _WIN32
  // 立即从任务栏隐藏 GLFW 窗口
  {
    HWND glfwHwnd = glfwGetWin32Window(g_window);
    if (glfwHwnd) {
      LONG_PTR ex = GetWindowLongPtr(glfwHwnd, GWL_EXSTYLE);
      SetWindowLongPtr(glfwHwnd, GWL_EXSTYLE, ex | WS_EX_TOOLWINDOW);
      SetWindowPos(glfwHwnd, nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                       SWP_FRAMECHANGED);
    }
  }
#endif
  glfwMakeContextCurrent(g_window);
  glfwSwapInterval(g_config.vsync ? 1 : 0);
  initFBOFuncs();

  int fbW = mode->width, fbH = mode->height;
  g_viewer.screenW = (float)fbW;
  g_viewer.screenH = (float)fbH;

  // ---- ImGui ----
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO &io = ImGui::GetIO();
  io.IniFilename = nullptr;
  // 保存 ImGui 默认（Dark）主题样式快照 — "恢复默认"将恢复此样式
  saveDefaultUITheme();
#ifdef _WIN32
  {
    ImGuiStyle &style = ImGui::GetStyle();
    if (dpiScale() != 1.0f)
      style.ScaleAllSizes(dpiScale());
  }
  {
    const wchar_t *fontPaths[] = {
        L"C:\\Windows\\Fonts\\msyh.ttc",
        L"C:\\Windows\\Fonts\\simhei.ttf",
        L"C:\\Windows\\Fonts\\simsun.ttc",
    };
    bool fontLoaded = false;
    for (auto fp : fontPaths) {
      if (GetFileAttributesW(fp) != INVALID_FILE_ATTRIBUTES) {
        char utf8Path[MAX_PATH];
        WideCharToMultiByte(CP_UTF8, 0, fp, -1, utf8Path, MAX_PATH, nullptr,
                            nullptr);
        ImFontConfig cfg;
        cfg.OversampleH = 2;
        cfg.OversampleV = 1;
        io.Fonts->AddFontFromFileTTF(
            utf8Path, 18.0f, &cfg,
            io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
        fontLoaded = true;
        break;
      }
    }
    if (!fontLoaded)
      io.Fonts->AddFontDefault();
  }
#else
  io.Fonts->AddFontDefault();
#endif
  ImGui_ImplGlfw_InitForOpenGL(g_window, true);
  ImGui_ImplOpenGL3_Init();
#ifdef _WIN32
  setupFccImeHandling();
#endif

  // 查询 GPU 最大纹理尺寸（必须在 GL 函数加载后）
  {
    GLint maxTexSize = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexSize);
    if (maxTexSize > 0)
      g_maxTextureSize = maxTexSize;
    dbgPrint("[fcc] GL_MAX_TEXTURE_SIZE = %d\n", g_maxTextureSize);
  }

  // ---- 3D 渲染后端 ----
  render::g_backend = render::createBackend();
  render::BackendConfig beCfg;
  beCfg.screenW = fbW;
  beCfg.screenH = fbH;
  beCfg.meshDivisions = 256;
  beCfg.debug = false;
  if (!render::g_backend->init(g_window, beCfg)) {
    dbgPrint("3D 渲染后端初始化失败\n");
    return -1;
  }
  g_mesh = render::g_backend->createMesh();
  dbgPrint("[fcc] 3D 后端初始化 %dx%d 网格=%d\n", fbW, fbH,
           beCfg.meshDivisions);

  // ---- 粒子系统初始化 ----
  if (particles::initParticleUI(fbW, fbH)) {
    dbgPrint("[fcc] 粒子系统初始化成功\n");
  } else {
    dbgPrint("[fcc] 粒子系统初始化失败（不影响主功能）\n");
  }

  // ---- 加载插件 DLL ----
  plugins().setCommandLine(argc, argv);
  plugins().load(g_config.mpvPluginEnabled);

  // ---- Windows 分层窗口 ----
#ifdef _WIN32
  // 加载图标
  HICON hIcon =
      (HICON)LoadImageW(GetModuleHandle(nullptr), MAKEINTRESOURCEW(101),
                        IMAGE_ICON, 32, 32, LR_SHARED);
  if (!hIcon)
    hIcon = (HICON)LoadImageW(GetModuleHandle(nullptr), MAKEINTRESOURCEW(101),
                              IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED);
  registerWindowClass(hIcon);

  if (!createLayeredWindow(fbW, fbH)) {
    dbgPrint("创建分层窗口失败\n");
    stopPreloader();
    return 1;
  }
  if (desktopWallpaperIsActive())
    SetPropW(g_hwnd, L"fcc_desktop_mode", (HANDLE)1);
  ShowWindow(g_hwnd, SW_SHOWNORMAL);
  // 应用 always_on_top 配置（统一入口；配置为 false 时把创建时的
  // WS_EX_TOPMOST 降级为 NOTOPMOST。原先 GLFW 后端缺失此步导致永不降级 #1623）
  applyAlwaysOnTop();
  hideGlfwWindow(g_window);

  // 注册原始鼠标滚轮输入
  RAWINPUTDEVICE rid = {};
  rid.usUsagePage = 0x01;
  rid.usUsage = 0x02;
  rid.dwFlags = RIDEV_INPUTSINK;
  rid.hwndTarget = g_hwnd;
  if (!RegisterRawInputDevices(&rid, 1, sizeof(rid)))
    dbgPrint("[fcc] RegisterRawInputDevices 失败: %lu\n", GetLastError());
#endif

  // ---- FBO ----
  if (!ensureFBO(fbW, fbH)) {
    dbgPrint("创建 FBO 失败\n");
    stopPreloader();
    return 1;
  }

  // ---- 输入回调 ----
  registerInputCallbacks();

  // 应用速退模式（在 config.load 之后生效）
  // defaultResidentMode=true → 速退开启(residentMode=false)
  // defaultResidentMode=false → 速退关闭/驻留(residentMode=true)
  // 音乐文件始终驻留(速退关闭)
  if (inputIsMusic || !g_config.defaultResidentMode) {
    applyResidentMode(true);
  }

  // 应用持久化的滚轮模式（音乐模式强制缩放）
  if (!inputIsMusic && g_config.defaultWheelMode == 1 &&
      g_viewer.images.size() > 1) {
    g_viewer.wheelMode = WheelMode::Switch;
  }
#ifdef _WIN32
  if (desktopWallpaperIsActive())
    desktopWallpaperApplyWindow();
#endif

  // ---- 启动预加载器 + 加载第一张图片 ----
  startPreloader();
  showImage(g_viewer.images.currentIndex());
#ifdef _WIN32
  if (desktopWallpaperIsActive())
    desktopWallpaperApplyWindow();
#endif

  if (!g_viewer.dimsLoaded && g_viewer.pendingImagePath.empty() &&
      !g_viewer.isVideo && !g_viewer.isAnimatedGif) {
    dbgPrint("错误: 加载首张图片失败: %s\n", g_viewer.currentSource.c_str());
    stopPreloader();
    return 1;
  }

  g_viewer.startTime = glfwGetTime();
  g_viewer.currentTime = g_viewer.startTime;
  if (!inputIsMusic)
    g_viewer.showInfoBar();

  // ---- 文件关联：一次性清理旧版残留；「自动」开启时补全未关联类型 ----
  {
    std::string fccExe = getFccExePath();
    if (!fccExe.empty()) {
      cleanupLegacyAssociations();
      if (g_config.autoAssociate)
        ensureFileAssociations(fccExe, plugins().mpvAvailable());
    }
  }

  // ============================================================================
  // 主循环
  // ============================================================================
  dbgPrint("[fcc] 进入主循环: hwnd=%p IsWindow=%d dimsLoaded=%d\n",
           (void*)g_hwnd, g_hwnd?(int)IsWindow(g_hwnd):-1, (int)g_viewer.dimsLoaded);
  static double s_lastFrameTime = 0;
  static int s_frameCount = 0;
  // #1632: shader 热重载组注册 (GL后端模式; particles组由粒子系统自身MakeCurrent)
  {
    shaderMgr::init();
    shaderMgr::registerGroup("gl-backend", [](void*) {
      // GL后端 program 重建 (本线程已持有 GL context — main.cpp 主线程即 GL 线程)
      extern void glBackendReloadShadersForHotReload();
      glBackendReloadShadersForHotReload();
    }, nullptr);
    shaderMgr::registerGroup("particles", [](void*) {
      extern void glParticlesReloadForHotReload();
      glParticlesReloadForHotReload();
    }, nullptr);
  }
  while (!glfwWindowShouldClose(g_window)) {
    double frameStart = glfwGetTime();

#ifdef _WIN32
    // 在 glfwPollEvents 之前处理 WM_INPUT（GLFW 会吃掉 WM_INPUT 消息）
    processRawInput();
#endif

    glfwPollEvents();
    if (g_viewer.shouldExit)
      break;

    // #1632: shader 热重载检测 (内部节流500ms)
    shaderMgr::pollHotReload();

    if (g_viewer.images.pollAsyncSort())
      g_viewer.needsUpdate = true;

    double curTime = glfwGetTime();


#ifdef _WIN32
    processWin32Input(curTime);
    mousesample::update(curTime); // #7641 统一鼠标采样/平滑(固定频率,帧率无关,与物理帧率无关)
    // maybeDebugCvTest(curTime, debugMode);
    runAutoTest(curTime);

    // 延迟视频初始化（等待MPV插件异步加载完成后）
    tryCompletePendingVideo();

    // MPV加载状态检测：MPV失败时自动取消视频关联
    static int s_mpvAssocState = 0;
    if (s_mpvAssocState == 0) {
      if (plugins().mpvAvailable()) {
        s_mpvAssocState = 1;
      } else if (plugins().mpvFailed()) {
        s_mpvAssocState = 2;
        if (g_config.associateVideos) {
          g_config.associateVideos = false;
          unregisterVideoFileAssociationsAsync();
          settingsSave();
          dbgPrint("[关联] MPV插件加载失败，已自动取消视频关联\n");
        }
      }
    }

    // 插件 update 回调
    plugins().update(curTime);
#endif

    // 检查挂起的异步图像加载是否完成
    if (!g_viewer.pendingImagePath.empty()) {
      // 图片切换
      static std::string s_lastSource;
      if (s_lastSource != g_viewer.pendingImagePath &&
          s_lastSource != g_viewer.currentSource) {
        s_lastSource = g_viewer.pendingImagePath;
      }
      GLTexture tex = loadTexture(g_viewer.pendingImagePath);
      if (tex.id) {
        g_viewer.isVideo = false;
        g_viewer.isAnimatedGif = false;
        g_viewer.currentSource = g_viewer.pendingImagePath;
        g_viewer.pendingImagePath.clear();
        int idx = g_viewer.images.currentIndex();
        g_viewer.images.setDimensions(idx, tex.origW, tex.origH);
        g_viewer.images.entry(idx).loadFailed = false;
        g_viewer.calcBaseSize(tex.origW, tex.origH);
        g_viewer.dimsLoaded = true;
        // #1550: 静态纹理接管 — 旧动画独占纹理销毁(防泄漏), 新纹理归textureCache
        if (g_viewer.textureId && g_viewer.textureIsAnimOwned) {
            destroyAnimOwnedTexture((unsigned int)(intptr_t)g_viewer.textureId);
        }
        g_viewer.textureId = (ImTextureID)(intptr_t)tex.id;
        g_viewer.textureIsAnimOwned = false;
        g_viewer.currentTexW = tex.w;
        g_viewer.currentTexH = tex.h;
        g_viewer.imageDownsampled = tex.downsampled;
        g_viewer.needsUpdate = true;
        g_viewer.showInfoBar();
        dbgPrint("[异步] 挂起加载完成: %s %dx%d (原始 %dx%d)\n",
                 g_viewer.currentSource.c_str(), tex.w, tex.h, tex.origW,
                 tex.origH);
      }
    }

    // 渐进式加载：检查后台全分辨率解码是否完成，完成则替换当前纹理
    pollHiResUpgrade();

    // 脏标志优化：图像静止时跳过 GPU 管线
    {
      bool animating = g_viewer.zoomAnimating || g_viewer.rotAnimating ||
                       g_viewer.isDragging;
      bool overlayActive = g_overlay.isDrawing || g_overlay.isDraggingPoint ||
                           g_overlay.isDraggingCurve ||
                           g_overlay.hoverCurveIdx >= 0;
      bool hasVisibleCurves =
          hasSoftbodyCurves(g_overlay.currentCurves()); // 有布料线框才有柔体
      bool softBodyActive = hasVisibleCurves; // 布料活跃=有布料属性线框
      if (animating)
        g_viewer.showInfoBar();
      bool needsRefresh = g_viewer.infoBarVisible ||
                          (!g_viewer.toastText.empty() && glfwGetTime() < g_viewer.toastHideTime);
      bool videoActive =
          (g_viewer.mediaInitialized || g_viewer.pendingVideoInit) &&
          (g_viewer.isVideo || g_viewer.isAnimatedGif);
      bool pendingLoad = !g_viewer.pendingImagePath.empty();
      bool particleActive = (particles::g_particleUI &&
                             (particles::g_particleUI->isActive() ||
                              particles::g_particleUI->isPanelOpen()));
      // Lua/plugin draw callbacks need continuous rendering
      bool pluginUIActive = plugins().hasDrawCallbacks();
      if (!testAll && !g_viewer.needsUpdate && !animating && !overlayActive &&
          !hasVisibleCurves && !needsRefresh && !videoActive && !pendingLoad &&
          !softBodyActive && !particleActive && !pluginUIActive &&
          !g_viewer.slideshowActive) { // #1782: 幻灯片模式定时切图不可休眠
        std::this_thread::sleep_for(std::chrono::microseconds(500));
        continue;
      }
      g_viewer.needsUpdate = false;
    }

    // 视频：渲染 mpv 帧到纹理
    if (g_viewer.mediaInitialized &&
        (g_viewer.isVideo || g_viewer.isAnimatedGif)) {
      renderVideoFrame();
    }

    renderFrame();

    // 记录位置用于外部分析
    if (g_logPositions && g_viewer.dimsLoaded) {
      float cx, cy;
      g_viewer.imageCenter(cx, cy);
      dbgPrint("[POS] %.2f %.2f %.4f\n", cx, cy, glfwGetTime());
    }

    // 全屏 FBO 渲染
    if (!ensureFBO((int)g_viewer.screenW, (int)g_viewer.screenH)) {
      glfwPollEvents();
      continue;
    }

    myGlBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glViewport(0, 0, g_fboW, g_fboH);
    if (desktopWallpaperIsActive())
      glClearColor(0.0f, 0.0f, 0.0f, 1.0f); // 桌面背景：不满屏时黑底
    else
      glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    // 布料物理更新（在渲染图片之前，直接修改图片网格顶点）
    float frameDt = 0.0f;
    {
      frameDt = (float)(curTime - (s_lastFrameTime > 0 ? s_lastFrameTime : curTime));
      // 切图进行中 (新图纹理未就绪): 冻结物理, 避免对旧图施加冲击.
      if (frameDt > 0 && g_viewer.pendingImagePath.empty())
        updateSoftBody(frameDt);
      s_lastFrameTime = curTime;
    }

    renderImage3D_Dynamic(0, 0, g_fboW, g_fboH);

    // 粒子系统更新+渲染
    if (particles::g_particleUI) {
      // 设置碰撞FBO (捕获当前渲染的图像alpha作为碰撞边界)
      particles::g_particleUI->setCollisionFBO((uint32_t)g_fbo, g_fboW, g_fboH);
      if (frameDt > 0.0f && frameDt < 0.1f)
        particles::g_particleUI->updateAndRender(frameDt);
    }

    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

    auto pglFinish = (void (*)())glfwGetProcAddress("glFinish");
    if (pglFinish)
      pglFinish();
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, g_fboW, g_fboH, 0x80E1, GL_UNSIGNED_BYTE, g_pixelBuffer);
    myGlBindFramebuffer(GL_FRAMEBUFFER, 0);

    // 截图模式
    if (shotMode && g_viewer.dimsLoaded && g_pixelBuffer) {
      if (runShotMode(shotOut))
        g_viewer.shouldExit = true;
    }

    // 测试模式
    if (g_testDragMode && g_viewer.dimsLoaded)
      // runDragTest(curTime);
      // runTestAll(curTime);

    // 呈现
#ifdef _WIN32
    s_frameCount++;
    if (s_frameCount <= 3)
      dbgPrint("[fcc] 帧#%d: hwnd=%p IsWindow=%d present前\n", s_frameCount, (void*)g_hwnd, g_hwnd?(int)IsWindow(g_hwnd):-1);
    if (g_hwnd && IsWindow(g_hwnd)) {
#ifdef FCC_USE_DX11
      dx11Present();
#else
      presentLayeredWindow();
#endif
      if (!IsWindow(g_hwnd)) {
        dbgPrint("[fcc] 窗口在present后被销毁! 退出主循环\n");
        g_hwnd = nullptr;
        break;
      }
    } else {
      dbgPrint("[fcc] 窗口无效! g_hwnd=%p 退出主循环\n", (void*)g_hwnd);
      break;
    }
#else
    glfwSwapBuffers(g_window);
#endif

    std::this_thread::sleep_for(std::chrono::microseconds(500));
  }

  // ============================================================================
  // 退出：刷盘后立刻结束（不做资源清理）
  // ============================================================================
  fccForceExitNow(0, 400);
}
