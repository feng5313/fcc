// ============================================================================
// self_installer_gui.inc — 安装入口 + 安装向导
// 由 self_installer.cpp 尾部 #include, 位于其 selfinst 命名空间内
// (namespace 开/闭均由宿主文件管理)。
//
// 安装程序版与普通版功能完全一致 — 主界面照常显示 fcc.jpg
// 与全部粒子/物理/水波/声浪特效, 仅在右下角叠加"安装"悬浮按钮
// (installOverlayButton, renderer.cpp renderFrame 内调用)。
// 点击按钮 → 主窗口内全屏覆盖式安装向导(选项→安装中→完成,
// 无欢迎页/无许可页), 安装在后台线程执行, 完成后显示结果。
//
// 所有依赖头已在 self_installer.cpp 顶部(命名空间外)包含 — imgui.h 声明
// 全局 operator new, 不可出现在命名空间内。
// ============================================================================

bool g_installerMode = false;
bool g_shareMode = false;    // #2410 分享程序(尾部 share/ 媒体重定向启动)
bool g_shareMusic = false;   // #2410 分享内容为音乐(加载 mpv 插件)

// ============================================================================
// 本地化(中文键经 I18n _() 翻译 — 任意语言即时跟随)
// 注意: 返回【值类型】每帧构造(非 static 引用), 语言切换下一帧即生效。
// installThread 等后台线程不持有本结构(步骤文案用 id, 显示时翻译)。
// ============================================================================
struct GuiL10n {
    const char* install;        // 安装
    const char* clickInstall;   // 点击安装
    const char* options;        // 安装选项
    const char* optCache;       // 预生成缓存
    const char* optCacheTip;
    const char* optAssoc;       // 关联文件类型
    const char* optDesktop;     // 桌面快捷方式
    const char* optThumbExt;    // 资源管理器缩略图总开关
    const char* optThumbExtTip;
    const char* optThumbExtUac;  // 勾选后需管理员权限(UAC)提示行
    const char* optDir;         // 安装目录
    const char* browse;         // 浏览...
    const char* catImage;
    const char* catVideo;
    const char* catMusic;
    const char* selAll;
    const char* selNone;
    const char* btnInstall;
    const char* btnCancel;
    const char* licTitle;
    const char* licAgree;
    const char* licDecline;
    const char* btnExit;
    const char* installing;
    const char* step[6];        // 提取/缩略图注册(UAC)/缓存/关联/快捷方式/完成
    const char* done;
    const char* doneDesc;
    const char* failed;
    const char* cleanCache;     // (#2573) 完成页清理勾选框(设备创建>300ms才显示)
};
static GuiL10n guiL10n() {
    return GuiL10n{
        _("安装"), _("点击安装"), _("安装选项"),
        _("预生成缓存（加速首次启动）"),
        _("安装后预编译 HLSL/GL 着色器缓存与粒子贴图缓存"),
        _("关联媒体文件类型"), _("创建桌面快捷方式"),
        _("资源管理器缩略图"),
        _("在 Windows 文件资源管理器中显示 fcc 支持格式（图像/视频/音乐/3D 模型）的缩略图"),
        _("安装时会弹出管理员权限确认（UAC）"),
        _("安装目录"), _("浏览..."),
        _("图片格式"), _("视频格式"), _("音乐格式"),
        _("全选"), _("全不选"), _("安装"), _("取消"),
        _("开源许可"), _("同意并继续"), _("退出"), _("退出"),
        _("正在安装..."),
        {_("提取文件"), _("注册缩略图扩展"), _("生成缓存"),
         _("关联文件类型"), _("快捷方式与注册表"), _("安装完成！")},
        _("安装完成！"), _("已成功安装到你的计算机。"), _("安装失败"),
        _("清理显卡着色器缓存")};
}

// ============================================================================
// 主界面右下角"安装"悬浮入口 + 主窗口内安装向导页面(同帧渲染)
// 由 renderer.cpp renderFrame 在主 ##fcc 窗口内每帧调用:
//   - g_wizardActive=false: 右下角"安装"文字(歌词式 DrawList 直绘,
//     参考 renderMusicLyrics 的 AddText+阴影环方式,
//     不用 ImGui::Button — ##fcc 窗口 NoInputs, Button 收不到点击)
//   - hover 显示"点击安装"提示(下一帧检测鼠标停留)
//   - 点击(左键单击) → g_wizardActive=true 进入全屏安装向导
//   - 向导选项→安装中→完成; 安装在后台线程执行
// 完全复用主窗口 ImGui/DX11 管线, 零设备冲突。
// ============================================================================
static int g_wizardPage = 0;   // 0=License 1=Options 2=Installing 3=Done
static bool g_wizardActive = false;
static int g_wizSerial = 0;    // 向导打开计数(每次进入向导++; 居中跟随重置用)
static bool g_licenseAgreed = false;  // (保留字段; 每次进入向导仍从许可页开始)

// "安装"入口按钮屏幕矩形(歌词式: 每帧由 installOverlayButton 写入,
// platform_win32.cpp updateWindowHitRegion / processWin32Input 消费)
static float g_entryX1 = 0, g_entryY1 = 0, g_entryX2 = 0, g_entryY2 = 0;
static bool g_entryValid = false;

// 前向声明(定义在本文件后部; 参数类型在下方完整定义)
struct InstallOpts;
struct InstallState;
static void drawWizardOverlay(const GuiL10n& L, float cw, float chh);

// #11852: 向导覆盖层是否激活(main_dx11 #2540 内容矩形 uiBusy 判定消费 —
// 向导窗口大于图片区时必须扩全屏, 否则 UPLW/小 backbuffer 裁掉向导)。
bool wizardOverlayActive() { return g_wizardActive; }

// #11852(风主令): 安装程序启动直接进入安装向导(开源许可页) — 不停留
// 在 fcc.jpg 主界面等待用户点击右下角安装入口。分享程序模式(#2410)
// 保留原行为(演示意图, 右下角入口照常)。
void installerAutoOpenWizard() {
    if (!g_installerMode || g_shareMode) return;
    g_wizardActive = true;
    // (#3442调试钩子) FCC_WIZ_PROMPT=1 → 直达选项页并自动弹"硬件性能不足"框,
    // 免鼠标点击复现弹框闪烁(VM无input工具)。
    static int s_wizPromptEnv = -1;
    if (s_wizPromptEnv < 0) {
        const char* e = getenv("FCC_WIZ_PROMPT");
        s_wizPromptEnv = (e && e[0] == '1') ? 1 : 0;
    }
    g_wizardPage = s_wizPromptEnv ? 1 : 0;
    ++g_wizSerial;
    LOGI("[installer] 启动直接进入安装向导-%s页(#11852)\n",
         s_wizPromptEnv ? "选项(自动弹框)" : "开源许可");
}

void installOverlayButton() {
    if (!g_installerMode) { g_entryValid = false; return; }
    static bool s_shareEntryHidden = false;  // 进程生命周期(不落盘)
    if (g_shareMode && s_shareEntryHidden) { g_entryValid = false; return; }
    if (!g_viewer.embeddedDisplay && !g_shareMode) { g_entryValid = false; return; }
    const GuiL10n& L = guiL10n();
    ImGuiIO& io = ImGui::GetIO();
    float cw = io.DisplaySize.x, chh = io.DisplaySize.y;
    if (g_wizardActive) { g_entryValid = false; return; }

    // ── 图片右下角"安装"文字入口(歌词式 DrawList 直绘) ──
    // 规格: 默认字体, 16像素, 白色, hover 变黄色。点击进入安装向导。
    ImFont* font = ImGui::GetFont();
    if (!font) { g_entryValid = false; return; }
    float fontSize = dpi(16.0f);                  // 16像素(默认字体)
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    float padX = fontSize * 0.35f, padY = fontSize * 0.25f;
    float margin = (float)dpii(12);
    // "安装"显示在【图片】右下角(非屏幕右下角)!
    // 与歌词/控制面板同定位方式: g_viewer.displayQuadAABB 取图片
    // 旋转 AABB, 文字贴图片右下角内侧(跟随拖动/缩放)。
    float imgX, imgY, imgW, imgH;
    g_viewer.displayQuadAABB(imgX, imgY, imgW, imgH);
    float anchorX2 = (imgW > 0 && imgH > 0) ? (imgX + imgW) : cw;
    float anchorY2 = (imgW > 0 && imgH > 0) ? (imgY + imgH) : chh;
    // 文字尺寸
    ImVec2 ts = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, L.install);
    // ── #2410 分享程序: "安装"右侧"X"(隐藏入口, 同字号同阴影风格) ──
    // 点击 X → 本次运行隐藏"安装"与"X"(干净显示媒体, 不持久化)。
    const char* xText = "X";
    ImVec2 xs = g_shareMode
                    ? font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, xText)
                    : ImVec2(0, 0);
    float gap = fontSize * 0.55f;  // "安装"与 X 的视觉间隙
    // (#11329) "安装"+X 作为整体组合贴图片右下角内侧:
    // 组合右缘(=X 右侧)对齐图片右缘-margin, 整体不因追加 X 而左偏。
    float comboW = ts.x + padX * 2.0f;
    if (g_shareMode) comboW += gap + xs.x + padX * 2.0f;
    float needW = comboW + margin;
    float needH = ts.y + padY * 2.0f + margin;
    // 图片太小放不下时回退屏幕右下角
    float bx2, by2;   // bx2 = 组合右缘
    if (imgW >= needW && imgH >= needH) {
        bx2 = anchorX2 - margin;
        by2 = anchorY2 - margin;
    } else {
        bx2 = cw - dpii(28);
        by2 = chh - dpii(28);
    }
    // 从右往左布局: X 贴组合右缘, "安装"位于 X 左侧(gap 分隔)
    float xBx1 = 0, xBx2 = 0;
    if (g_shareMode) {
        xBx2 = bx2;
        xBx1 = xBx2 - xs.x - padX * 2.0f;
    }
    float bx1 = bx2 - comboW;  // "安装"命中矩形左缘
    float by1 = by2 - ts.y - padY * 2.0f;
    float tx = bx1 + padX;
    float ty = by1 + padY;

    // hover 检测(屏幕坐标矩形; 供点击判定) — 安装/X 各自精确判定。
    // (#风主令) X 渐进披露: 默认只显示"安装", 鼠标移入组合区(安装/间隙/X
    // 占位整体)才显示 X — 干净展示媒体; 判定取组合整体矩形, 保证鼠标从
    // "安装"移向 X 途中(间隙)不消失、X 可稳定点击。
    bool hovCombo = g_shareMode &&
                    io.MousePos.x >= bx1 && io.MousePos.x < bx2 &&
                    io.MousePos.y >= by1 && io.MousePos.y < by2;
    bool showX = hovCombo;
    bool hovX = showX &&
                io.MousePos.x >= xBx1 && io.MousePos.x < xBx2 &&
                io.MousePos.y >= by1 && io.MousePos.y < by2;
    bool hovInstall = io.MousePos.x >= bx1 &&
                      io.MousePos.x < (g_shareMode ? xBx1 : bx2) &&
                      io.MousePos.y >= by1 && io.MousePos.y < by2 && !hovX;

    // 文字: 白色(hover 变黄色) + 黑色阴影(歌词方式保证任何背景可见)
    ImU32 textCol = hovInstall ? IM_COL32(255, 220, 0, 255)     // hover 黄色
                               : IM_COL32(255, 255, 255, 255);  // 白色
    ImU32 shadowCol = IM_COL32(0, 0, 0, 220);
    for (int dx = -1; dx <= 1; dx++) {
        for (int dy = -1; dy <= 1; dy++) {
            if (dx == 0 && dy == 0) continue;
            dl->AddText(font, fontSize, ImVec2(tx + (float)dx, ty + (float)dy),
                        shadowCol, L.install);
        }
    }
    dl->AddText(font, fontSize, ImVec2(tx, ty), textCol, L.install);
    // (#风主令) X 仅在鼠标移入组合区时绘制(showX 渐进披露)
    if (showX) {
        ImU32 xCol = hovX ? IM_COL32(255, 220, 0, 255)
                          : IM_COL32(255, 255, 255, 255);
        ImVec2 xt(xBx1 + padX, ty);
        for (int dx = -1; dx <= 1; dx++) {
            for (int dy = -1; dy <= 1; dy++) {
                if (dx == 0 && dy == 0) continue;
                dl->AddText(font, fontSize,
                            ImVec2(xt.x + (float)dx, xt.y + (float)dy),
                            shadowCol, xText);
            }
        }
        dl->AddText(font, fontSize, xt, xCol, xText);
    }

    // 点击进入安装向导(左键): 每次都从开源许可页开始(
    // 取消后再次点击必须重新弹许可页, 不因已同意过而跳页)
    if (hovInstall && io.MouseClicked[0]) {
        g_wizardActive = true;
        g_wizardPage = 0;
        ++g_wizSerial;
    }
    // #2410 点击 X → 隐藏"安装"+"X"(仅本次运行, s_shareEntryHidden 不落盘)
    if (hovX && io.MouseClicked[0])
        s_shareEntryHidden = true;

    // 记录矩形供命中区域/点击检测(歌词 g_lyricsDisplay* 同模式)
    g_entryX1 = bx1; g_entryY1 = by1; g_entryX2 = bx2; g_entryY2 = by2;
    g_entryValid = true;
}

// ============================================================================
// 安装动作状态(后台线程执行)
// ============================================================================
struct InstallOpts {
    bool cache = true;
    bool assoc = true;
    bool desktop = true;
    bool thumbExt = true;  // 资源管理器缩略图总开关(不做按格式选择)
    // (#2583) libmpv-2.dll 已打包进安装程序尾部(提取阶段落盘 plugins/),
    // 无联网下载选项; 残缺包兜底由 设置→扩展 页一键下载承担。
    // 自定义安装目录(UTF-8); 空 = 默认 %LOCALAPPDATA%\fcc
    std::string customDir;
    // #2344/#2361 默认特效级别:
    //   -1 = 自动捕获(安装末尾取自动调节收敛后的当前档, 用户既有配置保留)
    //    0 = 无(检测无特效: 默认档保持无, 走无GPU流程+写硬件性能不足锁)
    //   fxUnlock (#2361): 勾选"开启特效"=解锁允许用户运行期自行切换档位(默认
    //    档保持无, 不默认写低档); 切到非无档后aq统一口径真跑该档特效(慢=代价)。
    int fxQuality = -1;
    bool fxUnlock = false;
    // 关联选择由 renderFileAssociationSection 即时写注册表,
    // 安装线程从注册表读取并刷新到安装后 exe, 不再单独收集 exts。
};

struct InstallState {
    std::mutex mtx;
    float progress = 0;             // 0..1
    std::string step;               // 当前步骤文案(UTF-8)
    double tStep0 = 0;              // (#2219) 当前步骤开始时刻(nowSec 秒)
    float stepFrac = -1;            // (#2219) 步骤内完成度 0..1; <0=未知(不确定段)
    std::string detail;             // (#2219) 步骤内详情(如 编译着色器 45/91)
    std::string hint;               // (#2219) 补充提示行(UAC/预计时长等)
    std::string bgUac;              // (#11703) 缩略图注册(UAC)独立线程并行状态行
                                    // (中文键id, 显示时翻译; 非空=线程执行中)
    bool done = false;
    bool ok = false;
    std::string error;              // 失败信息
    InstallState() = default;
    InstallState(const InstallState&) {}
    InstallState& operator=(const InstallState&) { return *this; }
};

// (#2219) 安装线程与 UI 共享时钟源(steady; /S 静默场景无 ImGui 上下文)
static double nowSec() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// ============================================================================
// (#2424) 安装耗时记录 + 进度权重 — 精确到文件级别
// ============================================================================
// 产物(%TEMP%\fcc_installer\):
//   install_timing.log  文本, 追加 — 人类可读, 每次安装一节(逐文件/逐阶段/
//                       逐 shader 行)
//   install_timing.bin  二进制, 覆盖 — 最新一次安装; makeInstaller 检测
//                       存在后原样打包进安装程序尾部条目 ".timing"
// 用途: ①下次安装(同机)按实测耗时加权进度条 ②打包机记录随安装程序分发,
//      新机首次安装即有接近真实的进度权重 ③诊断耗时分布。
// GUI/静默均记录(需求明确静默场景; GUI 记录供本机重装/打包复用)。
// 记录线程: 全部在安装线程(含 runFccExeLogged 监视轮询), 无并发写。
// magic 见 self_installer.h kInstTimingMagic(与 makeInstaller 共用)。

// 阶段名(进度权重表键, 与 installThread 安装阶段一一对应)
// (#2583) libmpv 阶段废除 — dll 打包进尾部, 提取阶段一并落盘。
static const char* const kPhaseNames[] = {"extract", "shellext", "cache",
                                          "assoc", "shortcut"};
enum InstPhase {
    PH_EXTRACT = 0, PH_SHELLEXT, PH_CACHE, PH_ASSOC, PH_SHORTCUT,
    PH_COUNT
};

struct TimingEntry {
    uint8_t kind = 0;        // 0=phase 1=extract文件 2=gen阶段 3=shader
    std::string name;
    uint32_t ms = 0;
    uint32_t aux = 0;        // extract: 文件KB; shader: 1=缓存HIT
};

struct InstTiming {
    FILE* txt = nullptr;
    std::vector<TimingEntry> entries;
    std::string binPath;    // %TEMP%\fcc_installer\install_timing.bin
    std::string dirBin;     // (#11420) <安装目录>\install_timing.bin —
                            // 随安装布局落盘, 重打包安装程序/分享程序时
                            // 再被打包(sweep 自动收集)并被新安装器利用
    bool active = false;
    int formHit = 0, formMiss = 0;   // (#风主令·合并保留) 本次安装 shader
                                     // 形态: 全 HIT=缓存型(gen 秒级, stage
                                     // /phase 秒级失真) — finish 合并时
                                     // 该形态不覆盖老冷编译实测

    void begin(const char* mode, const std::string& dirU8) {
        std::string root = installerTempRoot();
        if (root.empty()) return;
        binPath = root + "/install_timing.bin";
        std::error_code ec;
        fs::path lp = fcc::utf8ToPath(root + "/install_timing.log");
        fs::create_directories(lp.parent_path(), ec);
        FILE* f = nullptr;
        if (_wfopen_s(&f, lp.c_str(), L"a") != 0 || !f) {
            // 他人以“只读共享”持有该文件时 CRT 追加打开会 EACCES(errno=13) —
            // 退到 Win32 打开(显式 READ|WRITE|DELETE 共享)再包成 FILE*
            f = nullptr;
            HANDLE hLog = CreateFileW(lp.c_str(), FILE_APPEND_DATA,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hLog != INVALID_HANDLE_VALUE) {
                int fd = _open_osfhandle(reinterpret_cast<intptr_t>(hLog), _O_APPEND | _O_TEXT);
                if (fd >= 0) f = _fdopen(fd, "a");
                else CloseHandle(hLog);
            }
            if (!f)
                LOGW("[selfinst] install_timing.log 打开失败(errno=%d)，本次仅落 bin\n", errno);
        }
        txt = f;
        char ts[32] = {};
        time_t now = time(nullptr);
        struct tm lt {};
        localtime_s(&lt, &now);
        strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &lt);
        if (txt) {
            fprintf(txt, "# fcc install timing v1 %s ver=%s mode=%s dir=%s\n",
                    ts, FCC_VERSION_STR, mode, dirU8.c_str());
            fflush(txt);
        }
        active = true;
    }

    void rec(uint8_t kind, const std::string& name, double ms, uint32_t aux) {
        if (!active) return;
        if (ms < 0) ms = 0;
        if (ms > 4200000000.0) ms = 4200000000.0;
        TimingEntry e;
        e.kind = kind;
        e.name = name;
        e.ms = (uint32_t)(ms + 0.5);
        e.aux = aux;
        entries.push_back(e);
        if (txt) {
            static const char* const kKindTag[] = {"phase", "file", "stage",
                                                   "shader"};
            const char* hitTag = (kind == 3 && aux) ? " HIT" : "";
            // 单位=毫秒(ms 整数); 旧版误把 秒.十分秒 标成 "ms"(诊断误导:
            // 'phase assoc 0.5 ms' 实为 0.5 秒)
            fprintf(txt, "%s %s %u ms%s\n", kKindTag[kind & 3],
                    name.c_str(), e.ms, hitTag);
            fflush(txt);
        }
    }

    void phase(int ph, double ms) {
        if (ph >= 0 && ph < PH_COUNT) rec(0, kPhaseNames[ph], ms, 0);
    }
    void extractFile(const std::string& rel, uint64_t bytes, double ms) {
        rec(1, rel, ms, (uint32_t)(bytes / 1024));
    }
    void genStage(const std::string& stage, double ms) { rec(2, stage, ms, 0); }
    void shader(const std::string& id, double ms, bool hit) {
        // (#风主令·合并保留) 形态统计内聚于此 — 全 HIT(缓存型)安装的
        // stage/phase 秒级值不得覆盖老冷编译实测
        if (hit) ++formHit; else ++formMiss;
        rec(3, id, ms, hit ? 1u : 0u);
    }

    // 二进制(最新一次安装): FCITMG01 头 + 逐条目(见 parseTimingBin 注释)
    // (#风主令·合并保留) 生成耗时记录不删除老记录 — 同名条目逐文件更新,
    // 没有实际编译的不更新也不删除, 留着备用(下次安装/打包机分发的进度
    // 参考)。合并规则:
    //   kind3 shader: 本次 MISS(实际编译)→更新; HIT(缓存命中未编译)→保留
    //                旧值; 旧有本次无 → 保留
    //   kind0/2 phase/stage: 本次缓存型(formMiss==0, gen 秒级全 HIT)→保留
    //                旧实测; 有实际编译活动 → 更新
    //   kind1 extract: 文件复制每次都发生 → 更新
    //   本次新键 → 追加。同键唯一(旧序+新键尾插), parse 端按名聚合无重复。
    // 旧 bin 优先安装目录副本(同机同目录最可靠), 兜底 TEMP。
    void finish() {
        if (!active) return;
        active = false;
        // ---- 载入旧 bin ----
        std::vector<uint8_t> oldBin;
        for (int src = 0; oldBin.empty() && src < 2; src++) {
            const std::string& p = src == 0 ? dirBin : binPath;
            if (p.empty()) continue;
            std::ifstream f(fcc::utf8ToPath(p), std::ios::binary);
            if (!f) continue;
            f.seekg(0, std::ios::end);
            auto sz = f.tellg();
            if (sz >= 25 && sz < (std::streamoff)(1 << 20)) {
                f.seekg(0);
                oldBin.resize((size_t)sz);
                f.read((char*)oldBin.data(), (std::streamsize)sz);
            }
        }
        using TKey = std::pair<uint8_t, std::string>;
        std::map<TKey, TimingEntry> merged;
        std::vector<TKey> order;
        if (oldBin.size() >= 25 &&
            memcmp(oldBin.data(), kInstTimingMagic, 8) == 0) {
            uint32_t oldCnt = rdU32(oldBin.data() + 8);
            uint8_t oldVerLen = oldBin[24];
            if (oldVerLen <= 63 &&
                25 + (size_t)oldVerLen <= oldBin.size()) {
                const uint8_t* q = oldBin.data() + 25 + oldVerLen;
                const uint8_t* end = oldBin.data() + oldBin.size();
                for (uint32_t i = 0; i < oldCnt && q + 2 <= end; i++) {
                    uint8_t kind = *q++;
                    uint8_t nameLen = *q++;
                    if ((size_t)nameLen + 8 > (size_t)(end - q)) break;
                    TimingEntry e;
                    e.kind = kind;
                    e.name.assign((const char*)q, nameLen);
                    q += nameLen;
                    e.ms = rdU32(q); q += 4;
                    e.aux = rdU32(q); q += 4;
                    TKey key{kind, e.name};
                    if (merged.emplace(key, e).second)
                        order.push_back(key);
                }
                if (!order.empty())
                    LOGD("[selfinst] timing 合并: 旧 bin %zu 条(保留"
                             "未重编项)\n", order.size());
            }
        }
        // ---- 本次条目覆盖/追加 ----
        for (auto& e : entries) {
            TKey key{e.kind, e.name};
            const bool cacheFormNoCompile =
                (e.kind == 3 && e.aux != 0) ||
                ((e.kind == 0 || e.kind == 2) && formMiss == 0);
            auto it = merged.find(key);
            if (it == merged.end()) {
                merged.emplace(key, e);
                order.push_back(key);
            } else if (!cacheFormNoCompile) {
                it->second = e;
            }
        }
        std::vector<TimingEntry> finalEntries;
        finalEntries.reserve(order.size());
        for (auto& k : order) finalEntries.push_back(merged[k]);
        // ---- 序列化(基于合并结果) ----
        std::vector<uint8_t> out;
        const std::string ver = FCC_VERSION_STR;
        size_t need = 25 + ver.size() + 8;
        for (auto& e : finalEntries) need += 2 + e.name.size() + 8;
        out.reserve(need);
        out.insert(out.end(), kInstTimingMagic, kInstTimingMagic + 8);
        uint8_t b4[4], b8[8];
        wrU32(b4, (uint32_t)finalEntries.size());
        out.insert(out.end(), b4, b4 + 4);
        uint32_t totalMs = 0;
        for (auto& e : finalEntries)
            if (e.kind == 0 && e.name == "total") totalMs = e.ms;
        wrU32(b4, totalMs);
        out.insert(out.end(), b4, b4 + 4);
        wrU64(b8, (uint64_t)time(nullptr));
        out.insert(out.end(), b8, b8 + 8);
        out.push_back((uint8_t)ver.size());
        out.insert(out.end(), ver.begin(), ver.end());
        for (auto& e : finalEntries) {
            out.push_back(e.kind);
            out.push_back((uint8_t)e.name.size());
            out.insert(out.end(), e.name.begin(), e.name.end());
            wrU32(b4, e.ms);
            out.insert(out.end(), b4, b4 + 4);
            wrU32(b4, e.aux);
            out.insert(out.end(), b4, b4 + 4);
        }
        if (!binPath.empty()) {
            FILE* f = nullptr;
            fs::path bp = fcc::utf8ToPath(binPath);
            if (_wfopen_s(&f, bp.c_str(), L"wb") == 0 && f) {
                fwrite(out.data(), 1, out.size(), f);
                fclose(f);
            }
        }
        // (#11420) 安装目录副本: 常规文件落盘 — 已安装布局重打包/分享程序
        // 制作时被 makeInstaller 全量收集再次打包, 新安装器开箱即用
        if (!dirBin.empty()) {
            FILE* f = nullptr;
            fs::path bp = fcc::utf8ToPath(dirBin);
            if (_wfopen_s(&f, bp.c_str(), L"wb") == 0 && f) {
                fwrite(out.data(), 1, out.size(), f);
                fclose(f);
            }
        }
        if (txt) {
            fclose(txt);
            txt = nullptr;
        }
    }
};

// ── 耗时权重(进度条精确化数据源) ────────────────────────────────────────
struct TimingWeights {
    bool valid = false;
    bool fileLevel = false;   // 版本匹配 → 文件/阶段级权重可用
    std::string ver;
    double phaseMs[PH_COUNT] = {};
    std::map<std::string, double> extractMs;   // 文件 rel → ms
    std::map<std::string, double> stageMs;     // gen stage → ms
    std::map<std::string, double> shaderMs;    // (#2494) shader rel → 实测ms
                                             //   (kind3 逐条, 打包机/上次实测)
    int shMiss = 0, shHit = 0;   // (#2424) kind3 形态: MISS=冷编译型/HIT=缓存型
    bool stageTrusted = false;   // (#2494) stage级可信: 冷编实测或内置基线
};

// 二进制 → 权重。格式(LE): 0..7 magic | u32 entryCount | u32 totalMs |
// u64 unixMs | u8 verLen | ver | 条目×n(u8 kind, u8 nameLen, name,
// u32 ms, u32 aux)。损坏返回 false。
static bool parseTimingBin(const uint8_t* p, size_t n, TimingWeights& w) {
    if (n < 25 || memcmp(p, kInstTimingMagic, 8) != 0) return false;
    uint32_t cnt = rdU32(p + 8);
    uint8_t verLen = p[24];
    if (verLen > 63 || 25 + (size_t)verLen > n) return false;
    w.ver.assign((const char*)p + 25, verLen);
    w.fileLevel = (w.ver == FCC_VERSION_STR);
    const uint8_t* q = p + 25 + verLen;
    const uint8_t* end = p + n;
    for (uint32_t i = 0; i < cnt; i++) {
        if (q + 2 > end) return false;
        uint8_t kind = *q++;
        uint8_t nameLen = *q++;
        if ((size_t)nameLen + 8 > (size_t)(end - q)) return false;
        std::string name((const char*)q, nameLen);
        q += nameLen;
        uint32_t ms = rdU32(q);
        q += 4;
        uint32_t aux = rdU32(q);
        q += 4;
        (void)aux;
        if (kind == 0) {
            for (int k = 0; k < PH_COUNT; k++)
                if (name == kPhaseNames[k]) w.phaseMs[k] += (double)ms;
        } else if (kind == 1) {
            w.extractMs[name] += (double)ms;
        } else if (kind == 2) {
            w.stageMs[name] += (double)ms;
        } else if (kind == 3) {
            // (#2424) 形态统计: aux=1 缓存HIT。冷编译型(MISS主体)的 stage
            // 耗时分布才对首装有校直价值; 缓存型(HIT极速)分布失真。
            if (aux) w.shHit++;
            else w.shMiss++;
            if (!name.empty() && !aux)
                w.shaderMs[name] = (double)ms;   // (#2494) 逐条实测(冷编译)
        }
    }
    double total = 0;
    for (int k = 0; k < PH_COUNT; k++) total += w.phaseMs[k];
    w.valid = total > 0;
    return w.valid;
}

// 默认权重(无任何记录时的经验值, 毫秒): 提取秒级, 缓存生成分钟级主体
static void defaultTimingWeights(TimingWeights& w) {
    w.valid = true;
    w.fileLevel = false;
    w.phaseMs[PH_EXTRACT] = 20000;
    w.phaseMs[PH_SHELLEXT] = 2500;
    w.phaseMs[PH_CACHE] = 150000;
    w.phaseMs[PH_ASSOC] = 2500;
    w.phaseMs[PH_SHORTCUT] = 800;
    // (#2494风主令) stage 级不设硬编码 — 进度推进数据必须来自耗时记录实测
    // (gen 侧逐 shader 真实计时入 bin, 打包机跑全量 gen 时产生随包分发;
    // 本机下次安装用上次实测)。无任何实测 = 无 stage 级预估(恒等)。
}

// 权重加载链(#11420): ①目标安装目录 install_timing.bin(同机同目录上次
// 安装 — 最准) ②尾部条目 install_timing.bin(打包机/重打包实测) ③本机
// %TEMP% 记录 ④内置默认。版本匹配者优先(文件/阶段级可用)。
static TimingWeights loadTimingWeights(const std::string& installDirU8) {
    TimingWeights cand[3];
    bool have[3] = {false, false, false};   // 0=目标目录 1=尾部 2=TEMP
    {
        std::vector<uint8_t> b;
        if (!installDirU8.empty()) {
            std::ifstream f(fcc::utf8ToPath(installDirU8 +
                                            "/install_timing.bin"),
                            std::ios::binary);
            if (f) {
                f.seekg(0, std::ios::end);
                auto sz = f.tellg();
                if (sz > 0 && sz < (std::streamoff)(1 << 20)) {
                    f.seekg(0);
                    b.resize((size_t)sz);
                    f.read((char*)b.data(), (std::streamsize)sz);
                    have[0] = parseTimingBin(b.data(), b.size(), cand[0]);
                }
            }
        }
    }
    {
        std::vector<uint8_t> b;
        if (readFile("install_timing.bin", b))
            have[1] = parseTimingBin(b.data(), b.size(), cand[1]);
    }
    {
        std::string root = installerTempRoot();
        if (!root.empty()) {
            std::ifstream f(fcc::utf8ToPath(root + "/install_timing.bin"),
                            std::ios::binary);
            if (f) {
                f.seekg(0, std::ios::end);
                auto sz = f.tellg();
                if (sz > 0 && sz < (std::streamoff)(1 << 20)) {
                    f.seekg(0);
                    std::vector<uint8_t> b((size_t)sz);
                    f.read((char*)b.data(), (std::streamsize)sz);
                    have[2] = parseTimingBin(b.data(), b.size(), cand[2]);
                }
            }
        }
    }
    TimingWeights w;
    if (have[0] && cand[0].fileLevel) w = cand[0];
    else if (have[2] && cand[2].fileLevel) w = cand[2];
    else if (have[1] && cand[1].fileLevel) w = cand[1];
    else if (have[0]) w = cand[0];
    else if (have[2]) w = cand[2];
    else if (have[1]) w = cand[1];
    // (#2494风主令) 无任何实测 → 内置默认仅 phase 级(经验值, 无stage硬编码)。
    // stage/shader 级进度推进必须有实测数据(gen 侧逐条真实计时, 打包机跑完整
    // installer gen 产生随包分发; 本机上次安装下次用)。
    if (!w.valid) defaultTimingWeights(w);
    else if (!w.fileLevel) {
        // 版本不匹配: 只信 phase 级 — 文件/阶段表清空防误配
        w.extractMs.clear();
        w.stageMs.clear();
    } else {
        w.stageTrusted = true;   // 版本匹配实测: stage/shader 级可用
    }
    return w;
}

// 阶段进度区间: 按权重归一(跳过的阶段权重置 0), 最小可见区间 0.4% 保序
// (旧版固定点 extract 0.05..0.65 / shellext 0.40 倒退 / cache 0.45 的
// 失衡与回退全部消除)。
struct PhasePlan {
    float b[PH_COUNT] = {}, e[PH_COUNT] = {};
};
static PhasePlan planPhases(const TimingWeights& w, bool hasCache) {
    double wt[PH_COUNT];
    for (int k = 0; k < PH_COUNT; k++) {
        // (#11703风主令) PH_SHELLEXT(UAC)独立线程并行执行, 不占主线进度区间
        bool skip = (k == PH_CACHE && !hasCache) || (k == PH_SHELLEXT);
        wt[k] = skip ? 0.0 : (w.phaseMs[k] > 1.0 ? w.phaseMs[k] : 1.0);
    }
    double total = 0;
    for (int k = 0; k < PH_COUNT; k++) total += wt[k];
    PhasePlan pl;
    float acc = 0.0f;
    for (int k = 0; k < PH_COUNT; k++) {
        float span = wt[k] <= 0.0 ? 0.0f : (float)(wt[k] / total);
        if (wt[k] > 0.0 && span < 0.004f) span = 0.004f;
        pl.b[k] = acc;
        pl.e[k] = acc + span;
        acc = pl.e[k];
    }
    if (acc > 1.0f) {   // 最小区间叠加溢出 → 整体缩放归一
        float sc = 1.0f / acc;
        for (int k = 0; k < PH_COUNT; k++) {
            pl.b[k] *= sc;
            pl.e[k] *= sc;
        }
    }
    return pl;
}

// ── gen 子进度按实测阶段耗时 warp ───────────────────────────────────────
// 子进程 GENPROG frac 在编译段按计数/泵段按已耗时爬升, 与真实剩余时间有
// 偏差; 有实测 stage ms 时把阶段边界映射到累计耗时比例 — 缓存段内进度与
// 真实耗时对齐。无权重(anchors<2)时恒等。
struct GenFracWarp {
    struct Anchor { double frac, cum; };
    std::vector<Anchor> anchors;
    double total = 0;
    // (#2494) 原始段表(stage边界frac+实测ms) — timeAdvance 实测耗时驱动用
    struct Seg { double f0, f1, ms; };
    std::vector<Seg> segs;
    // (#2494风主令) 逐 shader 实测表(rel→ms, 耗时记录数据非硬编码/非插值):
    // 打包机跑完整 installer gen 时逐条真实计时入 bin 随包分发; 本机上次
    // 安装数据下次用。大 shader 编译静默期按此预估推进(超预估贴住不超前)。
    std::map<std::string, double> shaderMs;
    // (#2539) stage 原始实测表 + 形态标志 — GenSegDrive 预算模式数据源:
    // 冷编译型(missForm)的段实测总时长可信; 缓存型(HIT)值秒级失真(贴段末
    // 停住根因)不外借。构造放宽: 无条件复制(shaderMs/stageMs 与 stageMs
    // 空/形态门槛解耦 — 版本不匹配时 loadTimingWeights 清 stageMs 保留
    // shaderMs, 同机重装的单文件参考仍可用)。
    std::map<std::string, double> stageMsAll;
    bool missForm = false;
    explicit GenFracWarp(const TimingWeights* w) {
        if (!w) return;
        shaderMs = w->shaderMs;   // 逐条实测(可信, 与形态无关)
        stageMsAll = w->stageMs;
        missForm = w->shMiss >= 10;
        if (w->stageMs.empty()) return;
        // (#2424) 形态门槛: 仅冷编译型实测(以 MISS 为主体)可校直 —
        // 缓存型(HIT极速)的 stage 分布对首装失真: 早期 frac 直接映射到
        // 段末(实测"编译着色器一开始就跳99%"的根因之一)。
        if (!missForm) {
            LOGD("[selfinst] timing 为缓存型(HIT=%d MISS=%d), "
                     "GenFracWarp warp 禁用(恒等映射; 编译段由 GenSegDrive "
                     "文件级耗时驱动接管)\n",
                     w->shHit, w->shMiss);
            // (#2494) segs 段表保留(timeAdvance 用: 段预算=Σ该段条目实测,
            // stage行ms本身即该段实测总时长, 形态门槛对"从锚点按段预算推进"
            // 不成立 — 推进只会滞后/贴段末等锚点, 不会超前虚进)。
            buildSegs(w, /*anchors=*/nullptr);
            return;
        }
        buildSegs(w, &anchors);
    }
    // 子进程阶段边界 frac — 与 gen_warmup_dx11.cpp genProgress 调用点
    // / main_dx11.cpp genCompileNotify 段区间同步维护。每段生效耗时下限 =
    // 原始总耗时 1.5% — 防单段 0 占比使相邻锚点重合(其内 frac 全瞬移到段末)。
    void buildSegs(const TimingWeights* w, std::vector<Anchor>* anch) {
        static const struct { const char* stage; double frac; } kB[] = {
            {"setup_config", 0.005},  {"setup_shaders", 0.010},
            {"setup_plugins", 0.050}, {"setup_device", 0.055},
            {"hlsl", 0.06},           {"particle_hlsl", 0.42},
            {"jit_flush", 0.46},      {"pump_init", 0.53},
            {"pump_lazy", 0.57},      {"pump_converge", 0.58},
            {"pump_normal", 0.78},    {"pump_settle", 0.82},
            {"inject_compile", 0.855}, {"save_cache", 0.86},
            {"snapshot", 0.95},       {"done", 1.0},
        };
        std::vector<std::pair<double, double>> segsRaw;
        double rawSum = 0;
        for (auto& s : kB) {
            auto it = w->stageMs.find(s.stage);
            if (it == w->stageMs.end()) continue;
            segsRaw.push_back({s.frac, it->second});
            rawSum += it->second;
        }
        double floorMs = rawSum * 0.015;
        double cum = 0;
        if (anch) anch->push_back({0.0, 0.0});
        for (size_t i = 0; i < segsRaw.size(); i++) {
            double ms = segsRaw[i].second > floorMs ? segsRaw[i].second
                                                    : floorMs;
            double f0 = segsRaw[i].first;
            double f1 = i + 1 < segsRaw.size() ? segsRaw[i + 1].first : 1.0;
            segs.push_back({f0, f1, ms});   // (#2494) 段表保留
            cum += ms;
            if (anch) anch->push_back({f0, cum});
        }
        if (anch && anch->size() >= 2 && cum > 0) {
            if (anch->back().frac < 1.0) anch->push_back({1.0, cum});
            total = cum;
        } else if (anch) {
            anch->clear();   // 无有效锚点: warp 恒等(segs 仍可驱动推进)
        }
    }
    double warp(double frac) const {
        if (anchors.size() < 2) return frac;
        if (frac <= 0.0) return 0.0;
        for (size_t i = 1; i < anchors.size(); i++) {
            if (frac <= anchors[i].frac) {
                const Anchor& a0 = anchors[i - 1];
                const Anchor& a1 = anchors[i];
                double t = (frac - a0.frac) / (a1.frac - a0.frac + 1e-12);
                return (a0.cum + (a1.cum - a0.cum) * t) / total;
            }
        }
        return 1.0;
    }
    // (#2494) 实测耗时驱动: 锚点 frac 所在段内, 按 已耗时/该段实测ms 把
    // frac 从段起点向段末推进(≤1 → 停段末等下一锚点)。无段数据=false。
    // 首锚前的 setup 段(frac<segs[0].f0)按首段比例回推。真实数据预估,
    // 非虚构 — 大 shader 编译期(子进程无输出)进度按上次实测时长前进。
    bool timeAdvance(double anchorFrac, double elapsedMs,
                     double& outFrac) const {
        if (segs.empty()) return false;
        for (size_t i = 0; i < segs.size(); i++) {
            if (anchorFrac < segs[i].f1 || i + 1 == segs.size()) {
                const Seg& s = segs[i];
                if (!(s.ms > 0.0) || s.f1 <= s.f0) return false;
                double t = elapsedMs / s.ms;
                if (t > 1.0) t = 1.0;
                double f = s.f0 + (s.f1 - s.f0) * t;
                if (f < anchorFrac) f = anchorFrac;   // 锚点已超前: 不回退
                outFrac = f;
                return true;
            }
        }
        return false;
    }
    // (#2539) 段实测预算查询 — GenSegDrive 预算模式数据源。仅冷编译型
    // (missForm)外借: 缓存型(HIT)值秒级失真, 装上会让进度贴段末停住。
    double stageBudgetMs(const char* stage) const {
        if (!stage || !missForm) return 0.0;
        auto it = stageMsAll.find(stage);
        return it != stageMsAll.end() ? it->second : 0.0;
    }
};

// (#2424) gen 完备性戳 — build.bat :install_prewarm 据此跳过重复的二次
// gen(安装器 gen 已成功=缓存完备, 无条件二次 gen 是纯重复工作)。
// (#2579) stamp 携带版本: 旧格式裸"1"跨版本升级时误跳过预热 = 新版本
// shader(如新注入变体)从未预编, 冷编译全部堆积到安装期(实测注入版
// 114s 卡死)与首跑。build.bat 侧比对 stamp 版本与本次 setup EXE 版本。
static void writeGenStamp(bool ok) {
    std::string root = installerTempRoot();
    if (root.empty()) return;
    FILE* f = nullptr;
    fs::path p = fcc::utf8ToPath(root + "/last_gen_ok");
    if (_wfopen_s(&f, p.c_str(), L"wb") == 0 && f) {
        fprintf(f, "%d %s\n", ok ? 1 : 0, FCC_VERSION_STR);
        fclose(f);
    }
}


// 关联扩展名列表复用 file_association.h 的 getImageExts() 等,
// 不再自持重复数组。

// 安装目录: 用户自定义(优先), 否则 %LOCALAPPDATA%\FanSeeSee。
// 参数 customDir 为 UTF-8(空=默认); 安装线程传启动时选项副本,
// UI 输入框后续修改不影响进行中的安装。
static std::wstring installDirW(const std::string& customDir = {}) {
    if (!customDir.empty()) {
        fs::path p = fcc::utf8ToPath(customDir);
        std::error_code ec;
        // 合法性: 绝对路径且父目录存在(根目录如 D:\ parent 为空 → 已存在)
        if (p.is_absolute() &&
            (p.parent_path().empty() || fs::exists(p.parent_path(), ec)))
            return p.wstring();
        // 非法输入回退默认(输入框下方有即时校验提示)
    }
    wchar_t p[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, p)))
        return std::wstring(p) + L"\\FanSeeSee";
    wchar_t wt[MAX_PATH];
    GetTempPathW(MAX_PATH, wt);
    return std::wstring(wt) + L"FanSeeSee";
}

// 定向杀安装目录内的主程序(完整路径匹配)。
// (#3494) 映像名匹配 FanSeeSee.exe(新主程序) + fcc.exe(旧版主程序 / 新命令行代理):
// 代理是主程序的父进程(Job Object 连带), 升级安装时一并终止, 防旧版占用目标文件。
static void killOldInDir(const std::wstring& dir) {
    DWORD myPid = GetCurrentProcessId();
    std::wstring want = dir;
    while (!want.empty() && want.back() == L'\\') want.pop_back();
    for (auto& c : want) if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
    if (want.empty()) return;
    for (int attempt = 0; attempt < 3; attempt++) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return;
        PROCESSENTRY32W pe{}; pe.dwSize = sizeof(pe);
        bool found = false;
        if (Process32FirstW(snap, &pe)) {
            do {
                if ((_wcsicmp(pe.szExeFile, appname::kMainExeW) != 0 &&
                     _wcsicmp(pe.szExeFile, appname::kLegacyMainExeW) != 0) ||
                    pe.th32ProcessID == myPid)
                    continue;
                HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION |
                                           PROCESS_TERMINATE | SYNCHRONIZE,
                                       FALSE, pe.th32ProcessID);
                if (!h) continue;
                wchar_t path[MAX_PATH]{};
                DWORD sz = MAX_PATH;
                std::wstring exePath;
                if (QueryFullProcessImageNameW(h, 0, path, &sz)) {
                    exePath = path;
                    size_t p = exePath.find_last_of(L'\\');
                    if (p != std::wstring::npos) exePath.resize(p);
                    for (auto& c : exePath) if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
                }
                if (exePath == want) {
                    found = true;
                    TerminateProcess(h, 0);
                    WaitForSingleObject(h, 3000);
                }
                CloseHandle(h);
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
        if (!found) return;
        Sleep(300);
    }
}

// 定向终止持有 FccThumb.dll 的 dllhost.exe(资源管理器缩略图 COM
// 代理)。DLL 被其加载时安装器无法覆盖/卸载器无法删除。按完整模块路径
// 匹配, 不误伤其他 shell 扩展的 dllhost。
static void killDllhostHolding(const std::wstring& dllPath) {
    std::wstring want = dllPath;
    for (auto& c : want)
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"dllhost.exe") != 0) continue;
            HANDLE msnap =
                CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pe.th32ProcessID);
            if (msnap == INVALID_HANDLE_VALUE) continue;
            MODULEENTRY32W me{};
            me.dwSize = sizeof(me);
            bool hit = false;
            if (Module32FirstW(msnap, &me)) {
                do {
                    std::wstring m = me.szExePath;
                    for (auto& c : m)
                        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
                    if (m == want) {
                        hit = true;
                        break;
                    }
                } while (Module32NextW(msnap, &me));
            }
            CloseHandle(msnap);
            if (hit) {
                if (HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE,
                                           pe.th32ProcessID)) {
                    TerminateProcess(h, 0);
                    WaitForSingleObject(h, 3000);
                    CloseHandle(h);
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
}

// (#2361) 清扫历史改名腾位残留(*.fccold / *.fccoldN — 旧件当时仍被
// 映射删不掉而遗留)。尽力删, 失败(仍被占用)静默留待下轮。
static void sweepFccold(const fs::path& dir) {
    std::error_code ec;
    for (auto& it : fs::directory_iterator(dir, ec)) {
        std::error_code ec2;
        if (!it.is_regular_file(ec2)) continue;
        std::wstring name = it.path().filename().wstring();
        size_t pos = name.rfind(L".fccold");
        // 仅匹配尾部 ".fccold" / ".fccold<1位>"（防误删正名含该串的文件）
        if (pos != std::wstring::npos &&
            (pos == name.size() - 7 || pos == name.size() - 8))
            DeleteFileW(it.path().wstring().c_str());
    }
}

// (#2361) 被占用文件健壮落盘: 直接写 → (FccThumb.dll: 杀 dllhost) 重试
// → 改名腾位。背景: FccThumb.dll 注册了旧式 IExtractImage 契约键, win10
// 资源管理器部分视图会**进程内**加载它 → ofstream CREATE_ALWAYS 撞共享
// 冲突, 杀 dllhost 对 explorer 持有无效(实测重试必败); 系统加载器打开
// DLL 带 FILE_SHARE_DELETE → 改名可腾位: 旧件改名 .fccold(仍被映射无
// 碍, 资源管理器下次激活自然装载新件), 新件写原名, 旧件即删(删不掉留
// 待 sweepFccold)。write 落盘动作由调用方提供(重试间可重算内容)。
static bool robustWrite(const fs::path& dst, bool isThumbDll,
                        const std::function<bool(const fs::path&)>& write,
                        DWORD* lastErr = nullptr) {
    std::error_code ec;
    if (write(dst)) return true;
    if (isThumbDll && fs::exists(dst, ec))
        killDllhostHolding(dst.wstring());   // dllhost COM 代理持有: 定向终止
    for (int i = 0; i < 3; i++) {            // 进程终止/杀软扫描等瞬态占用
        Sleep(300);
        if (write(dst)) return true;
        if (lastErr) *lastErr = GetLastError();
    }
    if (!fs::exists(dst, ec)) return false;  // 非占用问题(磁盘/目录), 改名无用
    for (int n = 1; n <= 3; n++) {           // 改名腾位(对 explorer 持有有效)
        std::wstring old = dst.wstring() + L".fccold";
        if (n > 1) old += std::to_wstring(n);
        if (!MoveFileExW(dst.wstring().c_str(), old.c_str(),
                         MOVEFILE_REPLACE_EXISTING)) {
            if (lastErr) *lastErr = GetLastError();
            continue;                        // 旧 .fccold 也被占 → 换名再试
        }
        if (write(dst)) {
            DeleteFileW(old.c_str());        // 多半已无人持有; 失败留下轮清扫
            return true;
        }
        if (lastErr) *lastErr = GetLastError();
        MoveFileExW(old.c_str(), dst.wstring().c_str(),
                    MOVEFILE_REPLACE_EXISTING);   // 回滚保原名
        return false;
    }
    return false;
}

// 前向声明: runFccExe 转发到带日志落盘的实现(定义见下)
// (#2235) totalTimeoutMs: 总超时(重试轮次用短预算, 首次默认900s)
// (#2424) timing: 耗时记录(GENFILE 逐 shader + GENPROG 阶段转移计时);
//       warp: 子进度按实测阶段耗时校直(空=恒等)。
static int runFccExeLogged(const std::wstring& dir, const std::wstring& params,
                           const wchar_t* logPath, InstallState* watch = nullptr,
                           float watchFrom = 0.f, float watchTo = 1.f,
                           DWORD totalTimeoutMs = 900000,
                           InstTiming* timing = nullptr,
                           const GenFracWarp* warp = nullptr);
// (#2219) 进度更新(定义见下; gen watch 轮询在 runFccExeLogged 内调用)
static void setProg(InstallState& st, float p, const char* step,
                    float frac = -1, const char* detail = nullptr,
                    const char* hint = nullptr);
// (#2219) gen 子进程 GENPROG stage → 本地化详情文案(n/m 可选计数后缀)
static std::string genStageDetail(const char* stage, int n, int m);

// 运行安装目录 FanSeeSee.exe <params>, 返回退出码(-1=启动失败)
static int runFccExe(const std::wstring& dir, const std::wstring& params) {
    return runFccExeLogged(dir, params, nullptr);
}

// 主程序为 GUI子系统程序, 安装器 CreateProcess 不传 std 句柄时其
// stdout/stderr(含 [gl_shader_cache] compile error 详细日志)会丢弃;
// 退出码被忽略则坏 shader 静默安装。
// logPath 非空: 重定向子进程 stdout/stderr 到该文件供事后诊断。
// watch 非空(#2219): 等待期间增量读日志, 解析最后一条
// "GENPROG <frac> <stage> [n m]" 行, frac(经 warp 校直)映射到
// [watchFrom, watchTo] 更新进度/步骤内完成度/详情。
// (#2424) 同时解析 "GENFILE <id> <target> <ms> <HIT|MISS>" 行:
// timing 记录逐 shader 耗时(文件级), 编译段详情附加当前 shader 文件;
// GENPROG 阶段转移计时入 timing(genStage)。
static int runFccExeLogged(const std::wstring& dir, const std::wstring& params,
                           const wchar_t* logPath, InstallState* watch,
                           float watchFrom, float watchTo,
                           DWORD totalTimeoutMs, InstTiming* timing,
                           const GenFracWarp* warp) {
    if (!logPath) {   // watch/timing 依赖日志文件可读
        watch = nullptr;
        timing = nullptr;
    }
    std::wstring exe = dir + L"\\" + appname::kMainExeW;
    std::wstring cmd = L"\"" + exe + L"\" " + params;
    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    HANDLE hLog = nullptr;
    if (logPath) {
        // 父目录可能被上方 remove_all 清除 — CreateFileW 不建目录, 先重建
        const wchar_t* slash = wcsrchr(logPath, L'\\');
        if (slash) {
            std::wstring parent(logPath, slash - logPath);
            CreateDirectoryW(parent.c_str(), nullptr);
        }
        hLog = CreateFileW(logPath, GENERIC_WRITE, FILE_SHARE_READ,
                           nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hLog != INVALID_HANDLE_VALUE) {
            // 句柄默认不可继承: 必须显式标记+CreateProcess(bInheritHandles
            // =TRUE), 否则 GUI 子进程(fcc.exe)拿不到 std 句柄=输出仍丢弃
            SetHandleInformation(hLog, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
            si.dwFlags |= STARTF_USESTDHANDLES;
            si.hStdOutput = hLog;
            si.hStdError  = hLog;
            si.hStdInput  = nullptr;
        } else {
            hLog = nullptr;   // 落盘失败不阻塞安装
        }
    }
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi)) {
        if (hLog) CloseHandle(hLog);
        return -1;
    }
    // #2126: 900s(15min) — 冷驱动缓存的安装期gen要编译全部GL程序变体
    // (含扩展注入版, 大shader单程序冷编译可达数十秒), 旧300s会把gen
    // 中途遗弃(预热不完整=首跑冷编译)。超时必须终止子进程: 残留的gen
    // 进程会与用户首跑抢NV驱动GPU初始化锁(互踢卡顿)。
    if (watch) {
        // (#2219) gen 进度监视: 轮询增量读日志尾部 → 解析最后 GENPROG 行
        // (#2220v3) 停滞保险丝: gen 各阶段均有周期性输出(setup_plugins/
        // pump 段每 ~1s 一行 GENPROG, 编译段每条即时; 单条冷编译上限数十秒),
        // 日志无新增字节 = 子进程楔死(VM 软件渲染时序下 WARP 暖机曾
        // 实测无输出卡死) → 终止子进程降级继续安装(缓存缺失=首跑现编#1708,
        // 不致命)。900s 总超时保留兜底。
        // (#2235) 阈值 120s→180s + gen 侧 GENHEARTBEAT 心跳线程(30s/行):
        // 高负载机器单条大 shader(600KB 级粒子 cs)合法慢编译可 >120s 无任何
        // 输出 — 曾被误杀成半热缓存(粒子段 38 条编到 15), 装完首跑全量冷编
        // 译粒子+扩展注入 shader。心跳喂养下本保险丝只对真楔死生效。
        const DWORD kGenTimeoutMs = totalTimeoutMs;   // (#2235) 可配(重试短预算)
        const DWORD kGenStallMs = 180000;     // 日志停滞判死阈值
        DWORD waitedMs = 0;
        ULONGLONG lastReadTick = 0;
        ULONGLONG lastGrowTick = GetTickCount64();   // 日志最近一次增长
        LONGLONG readOff = 0;
        char buf[8193];
        bool stalled = false;
        // (#2424) GENPROG 阶段转移计时 + GENFILE 去重键 + 编译段当前文件
        std::string lastStage, lastFileKey, lastGenFile;
        double lastStageT0 = nowSec();
        // (#2494) 当前文件活跃状态: START 事件置 live + t0 → 编译长段
        // (单条大 shader 冷编数十秒无完成事件)期间周期刷新"已 Ns"计时,
        // 消除进度条/文件路径完全静止的卡死观感; 完成事件清 live。
        double lastGenFileT0 = 0;
        bool lastGenFileLive = false;
        double lastDetailRef = 0;
        // (#2494) 实测耗时驱动进度: 大 shader 编译期子进程无 GENPROG 输出,
        // 上次安装(或打包机随包分发)的 install_timing 实测已知该段真实
        // 时长 → 锚点(最近 GENPROG)之后按 已耗时/段实测预算 推进 — 进度条
        // 反映真实预估时间而非虚构插值; 超预算即贴段末等下一锚点(不超前)。
        double uiFrac = -1.0;
        double tAnchor = 0;   // 最近一次 GENPROG 锚点时刻
        // (#2424) GENPROG 最近一次有效负载(GENFILE 即时上报时复用) +
        // 本机形态统计(HIT/MISS — 全 HIT=缓存型, warp 无意义且失真)
        double lastFrac = -1.0;
        int lastN = -1, lastM = -1;
        int nHit = 0, nMiss = 0;
        bool warpOff = false;
        // (#2424) detail 组装: stage 文案(计数) + 正在处理的文件相对路径
        // (lastGenFile 非空即附 — 编译段/泵期注入重建段均有 GENFILE 流)
        // (#2494) 活跃文件追加已耗时(START 后计时) — 编译长段 UI 可见活性。
        auto genDet = [&]() {
            std::string d = genStageDetail(lastStage.c_str(), lastN, lastM);
            if (!lastGenFile.empty()) {
                if (!d.empty()) d += " · ";
                d += lastGenFile;
            }
            if (lastGenFileLive && lastGenFileT0 > 0) {
                char tb[40];
                snprintf(tb, sizeof(tb), " (%.0fs)",
                         (double)(nowSec() - lastGenFileT0));
                d += tb;
            }
            return d;
        };
        // (#2539风主令) 编译段文件级耗时驱动: 每处理完一个文件按耗时参考
        // (timing 实测优先, 本会话实际 ms 兜底)更新进度 — 计数线性 frac
        // (前期狂奔/末尾大 shader 纹丝不动)与缓存型段预算(贴段末停住)的
        // 彻底替代。非编译段(pump/save 等)保留 warp/timeAdvance 机制。
        GenSegDrive segDrv;
        // timing 单文件实测查询(0=无)
        auto fileRefMs = [&](const char* fid) -> double {
            if (!warp || !fid || !fid[0]) return 0.0;
            auto it = warp->shaderMs.find(fid);
            return it != warp->shaderMs.end() ? it->second : 0.0;
        };
        // 编译段进度上报(absFracAt 映射总进度; stepFrac=段内耗时比例)
        auto pushSeg = [&]() {
            if (!watch || !segDrv.live) return;
            double f = segDrv.absFracAt(nowSec());
            if (f < 0) return;
            float p2 = watchFrom + (watchTo - watchFrom) * (float)f;
            std::string det = genDet();
            setProg(*watch, p2, nullptr, (float)segDrv.fracAt(nowSec()),
                    det.empty() ? nullptr : det.c_str());
        };
        // (#风主令·纹丝不动修复) 半行拼接: 读时机撞上子进程并发写入时,
        // 尾部半行(无换行符)曾被当完整行解析 — 残缺 stage 名("hl"/
        // "setup_shade" 实测样本)污染 timing 实测与阶段计时。残留行
        // pendLine 下轮 prepend 拼接; 8KB 窗口跳转(丢弃中间内容)时作废。
        std::string pendLine;
        // (#2494) GENFILE 行处理器: 逐 shader 耗时记录(文件级, 去重键防
        // 窗口重扫重复入账) + 编译段详情显示当前文件; key 变化 → **立即**
        // 上报 detail(不等下一条 GENPROG — 泵期注入重建段 GENPROG 稀疏时
        // 文件名不再停更; 进度值沿用最近 frac)。
        auto handleGenfileLine = [&](const char* gf) {
            char fid[160], ftgt[24], fhit[8];
            double fms = 0;
            if (sscanf_s(gf, "GENFILE %159s %23s %lf %7s", fid,
                         (unsigned)sizeof(fid), ftgt, (unsigned)sizeof(ftgt),
                         &fms, fhit, (unsigned)sizeof(fhit)) == 4) {
                // (#2494) START 行(编译开始事件): 仅更新显示(文件
                // 切换+计时起点), 不入 timing 耗时记录、不计入
                // HIT/MISS 形态统计(ms=-1 假数据会污染实测权重)。
                const bool isStart = strcmp(fhit, "START") == 0;
                char key[224];
                snprintf(key, sizeof(key), "%s|%s|%.1f", fid, ftgt,
                         fms);
                if (lastFileKey != key) {
                    lastFileKey = key;
                    lastGenFile = fid;
                    lastGenFileT0 = nowSec();
                    lastGenFileLive = isStart;
                    if (isStart) {
                        // (#2539) 编译开始: 计时起点 + 单条实测预估入驱动
                        segDrv.onStart(nowSec(), fileRefMs(fid));
                        // 立即上报 detail(不等完成 — 编译中的文件
                        // 才是"正在处理"的文件), 进度沿用耗时驱动值
                        if (segDrv.live) {
                            pushSeg();
                        } else if (watch && lastFrac >= 0.0) {
                            double wf = (!warpOff && warp)
                                            ? warp->warp(lastFrac)
                                            : lastFrac;
                            float p2 = watchFrom +
                                       (watchTo - watchFrom) *
                                           (float)wf;
                            std::string det = genDet();
                            setProg(*watch, p2, nullptr, -1,
                                    det.empty() ? nullptr
                                                : det.c_str());
                        }
                    } else {
                        bool hit = strcmp(fhit, "HIT") == 0;
                        if (hit) ++nHit; else ++nMiss;
                        if (timing)
                            timing->shader(fid, fms, hit);
                        // (#2424) 本机形态降级: 样本充足仍零 MISS =
                        // 缓存已就绪(升级安装/会话复用) — 编译秒级完成,
                        // warp(编译型实测)分布完全失真 → 停用校直
                        // (#2539) 编译段进度不再依赖 warp — GenSegDrive
                        // 观测驱动天然免疫形态, warpOff 仅约束非编译段
                        if (!warpOff && nHit + nMiss >= 16 &&
                            nMiss == 0) {
                            warpOff = true;
                            LOGD("[selfinst] gen 全 HIT(%d 条), "
                                     "warp 停用(缓存型安装)\n",
                                     nHit);
                        }
                        // (#2539风主令) 每处理完一个文件 → 按耗时参考
                        // 更新进度(实测优先, 本条实际 ms 兜底) — 编译段
                        // 进度条逐文件前进的锚点
                        if (segDrv.live) {
                            segDrv.onDone(fileRefMs(fid), fms);
                            LOGD("[selfinst] seg+1: %s ref=%.0fms "
                                     "act=%.1fms n=%d/%d "
                                     "frac=%.4f\n",
                                     fid, fileRefMs(fid), fms, segDrv.n,
                                     segDrv.m, segDrv.fracAt(nowSec()));
                            pushSeg();
                        } else if (watch && lastFrac >= 0.0) {
                            double wf = (!warpOff && warp)
                                            ? warp->warp(lastFrac)
                                            : lastFrac;
                            float p2 = watchFrom +
                                       (watchTo - watchFrom) *
                                           (float)wf;
                            std::string det = genDet();
                            setProg(*watch, p2, nullptr, -1,
                                    det.empty() ? nullptr
                                                : det.c_str());
                        }
                    }
                }
            }
        };
        // (#2494) GENPROG 行处理器: 阶段转移计时入账 + segDrv 段接管/校准
        auto handleGenprogLine = [&](const char* hp) {
            double frac = -1;
            char stage[32] = {};
            int n = -1, m = -1;
            if (sscanf_s(hp, "GENPROG %lf %31s %d %d", &frac, stage,
                         (unsigned)sizeof(stage), &n, &m) < 2 || frac < 0)
                return;
            // (#2424) 阶段转移 → 实测阶段耗时入账
            if (lastStage != stage) {
                double nowS = nowSec();
                if (timing && !lastStage.empty())
                    timing->genStage(lastStage,
                                     (nowS - lastStageT0) * 1000.0);
                lastStage = stage;
                lastStageT0 = nowS;
                // (#2539) 段转移: 编译段交文件级耗时驱动接管。预算仅
                // 冷编译型实测可信(stageBudgetMs 内部形态把关 — 缓存型
                // HIT 秒级值装上会贴段末停住)。
                double b = 0, sp = 0;
                bool cs = genCompileSegRange(stage, b, sp);
                segDrv.onStage(cs, b, sp, m,
                               warp ? warp->stageBudgetMs(stage) : 0.0);
            } else if (segDrv.live) {
                segDrv.calibrate(n, m);   // n 唯一计数通道(见其注释)
            }
            lastFrac = frac;
            lastN = n;
            lastM = m;
            tAnchor = nowSec();   // (#2494) 锚点时刻(实测耗时驱动从此起算)
            uiFrac = frac;
            if (segDrv.live) {
                // (#2539) 编译段: 进度由文件耗时参考驱动, 计数 frac 弃用
                // (计数线性 = "小文件先编完前期狂奔, 末尾大 shader 编译
                // 数十秒无输出纹丝不动"的根因)
                pushSeg();
                return;
            }
            // (#2424) 子 frac 按实测阶段耗时校直 → 段内进度与真实耗时对齐
            double wf = (!warpOff && warp) ? warp->warp(frac) : frac;
            float p2 = watchFrom + (watchTo - watchFrom) * (float)wf;
            std::string det = genDet();
            setProg(*watch, p2, nullptr, (float)wf,
                    det.empty() ? nullptr : det.c_str());
        };

        // (#风主令·纹丝不动+数据完整性修复) 增量读+解析: 返回读取字节数
        // (0=无新增, -1=打开失败)。三级丢失根因与修复:
        //   ① 原版从未增量定位 — 每轮新句柄指针=0 从文件头重复读, readOff
        //      仅作"有新增"判据(实测 188 条编译事件 timing 仅记 37 条)。
        //      → SetFilePointerEx(readOff) 真增量 + 单轮 8KB + 调用方连续
        //      追赶(永不跳窗 — 旧版跳尾部窗口另丢中间内容)。
        //   ② 半行撕裂(读撞子进程写, 残缺 stage 名"hl"/"setup_shade") →
        //      pendLine 残留行下轮 prepend, 只解析完整行。
        //   ③ 子进程退出即 break 丢日志尾部(pump_normal/save_cache/
        //      snapshot/done 未读=假不完备重试根因) → 退出后 drain 读尽。
        auto readAndParse = [&]() -> int {
            // 增量读: 子进程持写句柄, 父进程以共享读+写打开(ifstream 同理)
            HANDLE hR = CreateFileW(logPath, GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hR == INVALID_HANDLE_VALUE) return -1;
            LARGE_INTEGER fsz{};
            if (!GetFileSizeEx(hR, &fsz)) { CloseHandle(hR); return -1; }
            if (fsz.QuadPart <= readOff) { CloseHandle(hR); return 0; }
            LONGLONG avail = fsz.QuadPart - readOff;
            // 单轮 8KB 上限, readOff 连续推进(积压由调用方立即追赶) —
            // 永不跳窗: 跳尾部窗口=丢中间内容(timing 断链的形态学来源)
            if (avail > (LONGLONG)(sizeof(buf) - 1))
                avail = (LONGLONG)(sizeof(buf) - 1);
            LARGE_INTEGER off{};
            off.QuadPart = readOff;
            SetFilePointerEx(hR, off, nullptr, FILE_BEGIN);  // 真增量定位
            DWORD rd = 0;
            ReadFile(hR, buf, (DWORD)avail, &rd, nullptr);
            CloseHandle(hR);
            if (rd == 0) return 0;
            readOff += rd;
            std::string chunk;
            chunk.swap(pendLine);       // 上轮残留半行 prepend
            chunk.append(buf, rd);
            size_t lastNl = chunk.rfind('\n');
            if (lastNl == std::string::npos) {
                pendLine.swap(chunk);   // 整块无换行: 留待下轮拼接
                return (int)rd;
            }
            pendLine.assign(chunk, lastNl + 1, chunk.size() - lastNl - 1);
            chunk.resize(lastNl + 1);
            // (#2494风主令) 逐行全量处理(旧版每轮询只取最后一条 GENFILE/
            // GENPROG — 编译突发一次 poll 进多行, 实测数据大面积丢失:
            // 实测链断裂=进度无数据可驱动=纹丝不动根因)。readOff 连续+
            // pendLine 拼接保证行界, 每条完整行分派两个处理器。
            const char* line = chunk.c_str();
            while (*line) {
                const char* nl = strchr(line, '\n');
                size_t llen = nl ? (size_t)(nl - line) : strlen(line);
                if (llen > 0) {
                    if (strncmp(line, "GENFILE", 7) == 0) {
                        std::string ln(line, llen);
                        handleGenfileLine(ln.c_str());
                    } else if (strncmp(line, "GENPROG", 7) == 0) {
                        std::string ln(line, llen);
                        handleGenprogLine(ln.c_str());
                    }
                }
                if (!nl) break;
                line = nl + 1;
            }
            return (int)rd;
        };
        while (waitedMs < kGenTimeoutMs) {
            DWORD w = WaitForSingleObject(pi.hProcess, 250);
            if (w == WAIT_OBJECT_0) {
                // (#风主令·纹丝不动修复) 子进程已终止: 日志文件不再增长,
                // 读尽尾部再收尾 — done 行/pump 后段进度/timing 全部入账
                // (200×8KB=1.6MB 读窗上限, 正常日志一两轮读尽, 防御死循环)
                for (int i = 0; i < 200 && readAndParse() > 0; i++) {}
                break;
            }
            waitedMs += 250;
            ULONGLONG nowTick = GetTickCount64();
            // (#2220v3) 停滞判死统一检查点(日志未建/读失败/无新增均计入)
            if (nowTick - lastGrowTick > kGenStallMs) { stalled = true; break; }
            if (nowTick - lastReadTick < 400) continue;
            lastReadTick = nowTick;
            int got = readAndParse();
            if (got > 0) {
                lastGrowTick = nowTick;
                // 积压追赶: 单轮 8KB 不够时立即再读(不等下个 400ms 节拍)
                // — 编译突发期日志增速远超轮询, 追不上=重演跳窗丢中间
                for (int i = 0; i < 64 && readAndParse() > 0; i++) {}
                continue;
            }
            if (got != 0) continue;   // -1 打开失败: 下轮重试
            // 无新增量 — (#2494/#2539) 无输出期活性推进: 编译段由文件耗时
            // 驱动(当前条已耗时计入, 单条实测封顶不超前); 非编译段按上次
            // 实测的段耗时, 锚点后 已耗时/段预算 推进(超预算贴段末等
            // 锚点, 不超前)。同时刷新 detail 已耗时。
            if (lastFrac >= 0.0 &&
                nowSec() - lastDetailRef >= 1.0) {
                lastDetailRef = nowSec();
                if (segDrv.live) {
                    // (#2539) 编译段活性: 大 shader 单条冷编数十秒无
                    // 输出 — 按耗时参考推进, 进度条不再纹丝不动
                    pushSeg();
                } else {
                    double f = lastFrac;
                    if (!warpOff && warp) {
                        double el = (nowSec() - tAnchor) * 1000.0;
                        warp->timeAdvance(lastFrac, el, f);
                    }
                    if (f > uiFrac || uiFrac < 0) uiFrac = f;
                    if (watch) {
                        double wf = (!warpOff && warp)
                                        ? warp->warp(uiFrac)
                                        : uiFrac;
                        float p2 = watchFrom +
                                   (watchTo - watchFrom) * (float)wf;
                        std::string det = genDet();
                        setProg(*watch, p2, nullptr, -1,
                                det.empty() ? nullptr : det.c_str());
                    }
                }
            }
        }

        // (#2424) 末段阶段耗时入账(进程退出/停滞收尾)
        if (timing && !lastStage.empty())
            timing->genStage(lastStage, (nowSec() - lastStageT0) * 1000.0);
        if (stalled) {
            TerminateProcess(pi.hProcess, 2);
            WaitForSingleObject(pi.hProcess, 5000);
            LOGW("[selfinst] gen cache child stalled (no log output "
                     "120s), terminated\n");
            // step=nullptr 保持当前步骤(缓存生成), 仅更新提示文案
            // (#2424) 停滞兜底进度=段末(旧硬编码 0.74 是固定区间时代
            // 残留 — 权重化区间下会回跳, 且已被 setProg 单调保护吸收)
            if (watch)
                setProg(*watch, watchTo, nullptr, -1, nullptr,
                        _("着色器预编译停滞，已跳过（首次运行时自动编译）"));
        } else if (waitedMs >= kGenTimeoutMs) {
            TerminateProcess(pi.hProcess, 2);
            WaitForSingleObject(pi.hProcess, 5000);
            LOGW("[selfinst] gen cache child timed out (900s), terminated\n");
        }
    } else if (WaitForSingleObject(pi.hProcess, totalTimeoutMs) == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 2);
        WaitForSingleObject(pi.hProcess, 5000);
        LOGW("[selfinst] gen cache child timed out (%lums), terminated\n",
                 (unsigned long)totalTimeoutMs);
    }
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    if (hLog) CloseHandle(hLog);
    return (int)code;
}

// (#2235) gen 完备性判定: 成功跑完的 gen 日志必含终态行 "GENPROG 1.0000
// done"(main_dx11 gen 全路径出口统一打印, 含无 GPU 容错路径)。缺失 = 中途
// 崩溃/被停滞保险丝或总超时终止 = 粒子域(含全部扩展注入版)未编完 — 半热
// 缓存是静默故障(旧版当作成功装完, 首跑现场冷编译全部本地扩展 shader,
// 即用户报告的 bug), 必须识别后增量重试。
static bool genLogReachedDone(const std::wstring& logPath) {
    std::ifstream tf(fs::path(logPath), std::ios::binary);
    if (!tf) return false;
    std::ostringstream ss;
    ss << tf.rdbuf();
    return ss.str().find("GENPROG 1.0000 done") != std::string::npos;
}

// ============================================================================
// (#2655) 启动 shader 预热 — GUI 冷缓存启动卡死根修(xin Intel UHD620 实测)
// 老 iGPU 驱动对粒子等大 shader 的 DXBC→ISA 编译在 Create/dispatch 同步执行
// 且单条可达数十秒(实测 cs_phys_fish 55.6s, 全量冷编十余分钟); 主线程每帧
// UPLW staging 回读/Present 须等 GPU 队列排空的这些编译 → 窗口 Not
// Responding、UI 永不显示。对策: shader_cache 无 gen 完成清单(gen_keys.txt)
// 时后台派生本 exe --gen-shader-cache 子进程全量预编(内容寻址增量, 含驱动
// JIT 收取), 期间 aq::warmPending() 特效全禁旁路(图片+UI先出), 编完自动恢复。
// 与安装期 PH_CACHE 共用缓存目录与 ShInstall 目录锁(#2235并发语义); 会话
// 预热成果经 FCC_SHADER_CACHE_EXTRA_SEARCH(#2424)被安装步骤搬运复用。
// force=true: 忽略清单判据(运行期 miss 风暴兜底 — 升级后部分条目冷编)。
// ============================================================================
// (#3435) 启动预热线程存活标志 — installThread 等待其收尾的完成信号。
// 不能用 aq::warmPending 等待: 本段 gen 期也置 warmPending(让 GPU), 自置
// 后条件恒真死锁; 预热线程收尾序 = 先 setWarmPending(false) 再清本标志,
// 等待方观察本标志即安全接管 GPU 让路权。
static std::atomic<bool> s_startupWarmRunning{false};
static bool warmThreadRunning() {
    return s_startupWarmRunning.load(std::memory_order_acquire);
}

void startupShaderWarm(bool force) {
    std::string cacheRoot = fccCacheDir();
    if (cacheRoot.empty()) return;
    std::error_code ec;
    fs::path scDir = fcc::utf8ToPath(cacheRoot) / L"shader_cache";
    if (!force && fs::exists(scDir / L"gen_keys.txt", ec)) return;
    bool idle = false;
    if (!s_startupWarmRunning.compare_exchange_strong(idle, true)) return;
    std::string exeDir = fccExeDir();
    if (exeDir.empty()) { s_startupWarmRunning.store(false); return; }
    aq::setWarmPending(true);
    std::wstring scDirW = fcc::utf8ToWide(fcc::pathToUtf8(scDir));
    fs::create_directories(scDir, ec);
    std::wstring genLog = scDirW + L"\\gen_startup.txt";
    std::wstring exeDirW = fcc::utf8ToWide(exeDir);
    // 预算与安装期同款(#2532/#2235): 真GPU 首轮15min/重试5min×3(增量续编);
    // HLSL 语法错误(rc=3)重试无意义 → 降级运行期按需编译(#1708语义)
    std::thread([exeDirW, scDirW, genLog] {
        FccDirMutexGuard warmLock("ShInstall", 60000);
        if (!warmLock.h) {
            LOGD("[selfinst] startup warm: 另一实例正在预热(ShInstall), 跳过\n");
            aq::setWarmPending(false);
            s_startupWarmRunning.store(false, std::memory_order_release);
            return;
        }
        bool done = false;
        for (int attempt = 1; attempt <= 3 && !done; ++attempt) {
            int rc = runFccExeLogged(exeDirW,
                                     L"--gen-shader-cache \"" + scDirW + L"\"",
                                     genLog.c_str(), nullptr, 0.f, 1.f,
                                     attempt == 1 ? 900000 : 300000,
                                     nullptr, nullptr);
            if (rc == 3) break;
            done = genLogReachedDone(genLog);
            LOGD("[selfinst] startup warm attempt %d rc=%d done=%d\n",
                     attempt, rc, (int)done);
        }
        aq::setWarmPending(false);
        s_startupWarmRunning.store(false, std::memory_order_release);
    }).detach();
}

// ============================================================================
// (#2758) 扩展资源后台预生成 — 扩展安装/添加/启停/atlas cache 失效触发
// ----------------------------------------------------------------------------
// 与 startupShaderWarm 共用 gen 子进程链(runFccExeLogged+genLogReachedDone)与
// ShInstall 目录锁; 差异:
//   * 触发语义: 扩展集内容变化(下载安装/本地添加/开关切换)或自愈(atlas cache
//     加载失败=布局不符/缺失) — 全量链内容寻址增量(已编条目秒级 HIT), 新增的
//     只有本次扩展的数据: 扩展 lua 在子进程内重跑(m2p 贴图 .tex 落盘+法线槽
//     泵 bake+注入版编译) → atlas/mesh/shader cache 全部落盘 → 下一跑零解码。
//   * 无 aq::warmPending 特效抑制门: 触发时用户正在使用应用(如刚装好鱼扩展
//     观看效果), 不应禁特效; 子进程独立设备/进程, 不阻塞宿主 Present。
//   * 排队合并: 触发风暴(连续装多包/切多开关)合并为末态一轮(重复触发只置
//     queued 标志); 与 startupShaderWarm 的并发由 ShInstall 锁串行(等待 900s
//     = 首轮全量冷编预算, 等不到=放弃本轮, 留给下次触发/自愈)。
//   * 守卫: gen/CLI 类子进程自身调用 no-op(防递归派生); 安装器模式(--installer
//     //S)由安装流程自身的 gen 步骤覆盖, 不重复。
// ============================================================================
static std::atomic<bool> s_extWarmRunning{false};
static std::atomic<bool> s_extWarmQueued{false};

static bool selfIsGenLikeProcess() {
    std::wstring cl = GetCommandLineW();
    auto has = [&cl](const wchar_t* a) {
        return cl.find(a) != std::wstring::npos;
    };
    return has(L"--gen-shader-cache") || has(L"--shader_cache") ||
           has(L"--gen-gl-shader-cache") || has(L"--gen-thumb") ||
           has(L"--installer") || has(L"/S") ||
           has(L"--screenshot") || has(L"--i18n-dump");
    // ("-S"/"/S" 安装器进程由下方 g_installerMode 守卫兜底; 不子串匹配"-S"
    //  — 图片路径(如 "...-S..." 文件名)误命中会让整个特性静默失效一整个会话)
}

void extWarmSchedule(const char* reason) {
    if (selfIsGenLikeProcess()) return;   // gen/安装器/CLI 子进程: no-op
    if (g_installerMode) return;          // 安装向导进程: 安装流程自带 gen 步骤
    s_extWarmQueued.store(true, std::memory_order_release);
    bool idle = false;
    if (!s_extWarmRunning.compare_exchange_strong(idle, true)) return;
    std::thread([rsn = std::string(reason ? reason : "")] {
        do {
            s_extWarmQueued.store(false, std::memory_order_release);
            std::string cacheRoot = fccCacheDir();
            std::string exeDir = fccExeDir();
            if (cacheRoot.empty() || exeDir.empty()) break;
            // 先让宿主主循环 settingsTick 把本次变更(localDirs 注册/扩展开关)
            // 落盘 fcc.json(500ms 节流合并) — 子进程从磁盘读配置装载扩展集;
            // 同时给宿主内热装载的扩展一个先跑窗口, 错峰双份 CPU 尖峰
            Sleep(3000);
            std::error_code ec;
            fs::path scDir = fcc::utf8ToPath(cacheRoot) / L"shader_cache";
            fs::create_directories(scDir, ec);
            std::wstring scDirW = fcc::utf8ToWide(fcc::pathToUtf8(scDir));
            std::wstring genLog = scDirW + L"\\gen_ext.txt";
            std::wstring exeDirW = fcc::utf8ToWide(exeDir);
            // 与安装期 PH_CACHE/启动期 warm 互斥(900s=首轮冷编预算, 分支内
            // 注释见 startupShaderWarm); 等锁失败=另一实例在预热, 放弃本轮
            FccDirMutexGuard warmLock("ShInstall", 900000);
            if (!warmLock.h) {
                LOGD("[selfinst] ext warm(%s): ShInstall 锁忙, 跳过本轮"
                         "(下次触发/自愈兜底)\n",
                         rsn.c_str());
                break;
            }
            LOGI("[selfinst] ext warm(%s): gen 子进程后台预生成开始\n",
                     rsn.c_str());
            // 预算与安装期同款(#2532/#2235): 首轮 15min / 重试 5min×2(增量);
            // rc=3(HLSL 语法错误)重试无意义 → 降级运行期按需编译(#1708语义)
            for (int attempt = 1; attempt <= 3; ++attempt) {
                int rc = runFccExeLogged(exeDirW,
                                         L"--gen-shader-cache \"" + scDirW +
                                             L"\"",
                                         genLog.c_str(), nullptr, 0.f, 1.f,
                                         attempt == 1 ? 900000 : 300000,
                                         nullptr, nullptr);
                bool done = genLogReachedDone(genLog);
                LOGD("[selfinst] ext warm attempt %d rc=%d done=%d\n",
                         attempt, rc, (int)done);
                if (rc == 3) break;
                if (done) break;
            }
        } while (s_extWarmQueued.load(std::memory_order_acquire));
        s_extWarmRunning.store(false, std::memory_order_release);
        // (acquire↔store 窗口内的新触发由下次触发/启动自愈兜底, 不丢数据)
    }).detach();
}

// 快捷方式
static bool mkLnk(const std::wstring& tgt, const std::wstring& lnk,
                  const std::wstring& ico) {
    IShellLinkW* sl = nullptr; IPersistFile* pf = nullptr; bool ok = false;
    CoInitialize(nullptr);
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_IShellLinkW, (void**)&sl))) {
        sl->SetPath(tgt.c_str());
        std::wstring wd = tgt.substr(0, tgt.find_last_of(L'\\'));
        sl->SetWorkingDirectory(wd.c_str());
        if (!ico.empty()) sl->SetIconLocation(ico.c_str(), 0);
        if (SUCCEEDED(sl->QueryInterface(IID_IPersistFile, (void**)&pf))) {
            if (SUCCEEDED(pf->Save(lnk.c_str(), TRUE))) ok = true;
            pf->Release();
        }
        sl->Release();
    }
    CoUninitialize();
    return ok;
}

static void setProg(InstallState& st, float p, const char* step,
                    float frac, const char* detail, const char* hint) {
    std::lock_guard<std::mutex> lk(st.mtx);
    // 步骤切换 → 重置步骤内状态(计时/完成度/详情); step=nullptr=保持当前步骤
    if (step && st.step != step) {
        st.step = step;
        st.tStep0 = nowSec();
        st.stepFrac = -1;
        st.detail.clear();
        st.hint.clear();
    }
    // (#2424) 进度全局单调不回退 — gen 不完备增量重试(第二次子进程
    // GENPROG 从 0.005 重新爬)、停滞分支值等一切来源的回跳全部吸收;
    // 重开安装(2066 行)在锁内直接清零不走本函数。frac/detail/hint 仍
    // 照常更新(信息通道不受单调限制)。
    if (p > st.progress) st.progress = p;
    if (frac >= 0) st.stepFrac = frac;
    if (detail) st.detail = detail;
    if (hint) st.hint = hint;
}

// (#2219) gen 子进程 GENPROG stage id → 本地化详情文案。
// stage 表与 gen_warmup_dx11.cpp genProgress 调用点/main_dx11.cpp
// genCompileProgress 同步维护(子进程与安装器恒同版本发布)。
static std::string genStageDetail(const char* stage, int n, int m) {
    const char* zh = nullptr;
    // (#2263) setup_config 实为装载程序自身 fcc.json(扩展开关+localDirs,
    // 保证预编译装载集与运行期一致), 文案严禁出现"读取用户配置"等易被
    // 误解为读取用户隐私的表述 — 用中性"初始化"。
    if (!strcmp(stage, "setup_config"))       zh = "初始化";
    else if (!strcmp(stage, "setup_shaders")) zh = "装载着色器源";
    else if (!strcmp(stage, "setup_plugins")) zh = "装载扩展脚本";
    else if (!strcmp(stage, "setup_device"))  zh = "初始化图形设备";
    else if (!strcmp(stage, "hlsl"))          zh = "编译着色器";
    else if (!strcmp(stage, "particle_hlsl")) zh = "编译粒子着色器";
    else if (!strcmp(stage, "jit_flush"))     zh = "优化着色器（显卡驱动）";
    else if (!strcmp(stage, "pump_init"))     zh = "初始化粒子系统";
    else if (!strcmp(stage, "pump_lazy"))     zh = "构建粒子渲染程序";
    else if (!strcmp(stage, "pump_converge")) zh = "等待扩展脚本收敛";
    else if (!strcmp(stage, "pump_normal"))   zh = "生成法线槽数据";
    else if (!strcmp(stage, "pump_settle"))   zh = "最终收敛检查";
    else if (!strcmp(stage, "save_cache"))    zh = "保存缓存文件";
    else if (!strcmp(stage, "snapshot"))      zh = "写入着色器快照";
    else if (!strcmp(stage, "done"))          zh = "完成";
    if (!zh) return {};   // 未知 stage(异常/未来版本) → 不显示详情
    std::string s = _(zh);
    if (n >= 0 && m > 0) {
        char cnt[40];
        snprintf(cnt, sizeof(cnt), " %d/%d", n, m);
        s += cnt;
    }
    return s;
}

// 提取单个尾文件到目录
// ".lz" 条目 = LZMS 压缩 blob(见 self_installer.cpp 头部注释), 解压后按
// 去后缀真名落盘(如 FanSeeSee.map.lz → FanSeeSee.map)
// (#2361) 落盘统一走 robustWrite: 被占用(FccThumb.dll 被 explorer/dllhost
// 加载)时改名腾位兜底, 重试间 lz 重解压幂等。
static bool extractOne(const State& s, const Entry& e, const fs::path& dir,
                       std::error_code& ec, DWORD* lastErr = nullptr) {
    fs::path dst = dir / fcc::utf8ToPath(entryDiskName(e.name));
    fs::create_directories(dst.parent_path(), ec);
    if (ec) return false;
    auto write = [&](const fs::path& p) {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        if (isLzEntryName(e.name)) {
            std::vector<uint8_t> out;
            if (!lzDecompressBlob(s.payload.data() + (size_t)e.offset,
                                  (size_t)e.size, out))
                return false;
            f.write((const char*)out.data(), (std::streamsize)out.size());
        } else {
            f.write((const char*)s.payload.data() + e.offset,
                    (std::streamsize)e.size);
        }
        return f.good();
    };
    bool thumb =
        _wcsicmp(dst.filename().c_str(), L"FccThumb.dll") == 0;
    return robustWrite(dst, thumb, write, lastErr);
}

// (#2480) 安装携带 fcc.json 落盘策略: 目标无既有配置=直接写包内原文;
// 已有=受控合并 — 磁盘版(接收方用户配置)为底, 仅并入包内 particle.imports
// 中磁盘缺失 ident 的导入记录与配套导入预设按钮(particle.custom_presets
// 按 selectedTypeName 去重) — 升级/覆盖安装不冲掉接收方自己的配置, 分享
// 程序携带的导入粒子特效完整到达(模型副本已随 res/import/<ident>/ 提取;
// 运行期 tickImports 对 imports 记录自动补建预设按钮兜底)。
// 两字段均为 JSON 字符串(settings 序列化), 解包→按 key 并集→回包。
static bool extractFccJsonMerged(const State& s, const Entry& e,
                                 const fs::path& dst, DWORD* lastErr) {
    std::vector<uint8_t> raw(
        s.payload.data() + (size_t)e.offset,
        s.payload.data() + (size_t)e.offset + (size_t)e.size);
    nlohmann::json inc = nlohmann::json::object();
    bool incOk = false;
    try {
        nlohmann::json parsed = nlohmann::json::parse(raw);
        if (parsed.is_object()) { inc = parsed; incOk = true; }
    } catch (...) {   // 包内损坏 → 原样落盘(与运行期容错读一致)
        LOGW("[安装] 分享包fcc.json损坏, 原样落盘\n");
    }
    std::error_code ec;
    bool merged = false;
    nlohmann::json base = nlohmann::json::object();
    if (incOk && fs::exists(dst, ec)) {
        try {
            std::ifstream in(dst, std::ios::binary);
            nlohmann::json parsed = nlohmann::json::parse(in);
            if (parsed.is_object()) { base = parsed; merged = true; }
        } catch (...) {   // 既有配置损坏 → 覆盖重建
            LOGW("[安装] 既有fcc.json损坏, 覆盖重建\n");
        }
    }
    if (merged) {
        // particle 节下字符串型 JSON 数组字段并集: inc 条目按 keyFn 补入
        auto mergeStrArray = [&](const char* field,
                                 const auto& keyOf /*(json el)->string*/) {
            try {
                if (!inc.contains("particle") ||
                    !inc["particle"].is_object() ||
                    !inc["particle"].contains(field) ||
                    !inc["particle"][field].is_string())
                    return;
                nlohmann::json incArr = nlohmann::json::parse(
                    inc["particle"][field].get<std::string>());
                if (!incArr.is_array()) return;
                nlohmann::json baseArr = nlohmann::json::array();
                if (base.contains("particle") &&
                    base["particle"].is_object() &&
                    base["particle"].contains(field) &&
                    base["particle"][field].is_string()) {
                    nlohmann::json bp = nlohmann::json::parse(
                        base["particle"][field].get<std::string>());
                    if (bp.is_array()) baseArr = bp;
                }
                std::set<std::string> have;
                for (const auto& el : baseArr) {
                    std::string k = keyOf(el);
                    if (!k.empty()) have.insert(k);
                }
                bool added = false;
                for (const auto& el : incArr) {
                    std::string k = keyOf(el);
                    if (k.empty() || have.count(k)) continue;  // 磁盘优先
                    baseArr.push_back(el);
                    added = true;
                }
                if (added) {
                    if (!base.contains("particle") ||
                        !base["particle"].is_object())
                        base["particle"] = nlohmann::json::object();
                    base["particle"][field] = baseArr.dump();
                }
            } catch (...) {
                LOGW("[安装] fcc.json字段合并异常(%s, 磁盘版保留)\n", field);
            }
        };
        // 导入记录按 ident; 导入预设按钮按 selectedTypeName(仅导入预设,
        // 普通自定义预设非分享主体且可能与接收方同名 — 磁盘版全保留)
        mergeStrArray("imports", [](const nlohmann::json& el) {
            return el.value("ident", std::string());
        });
        mergeStrArray("custom_presets", [](const nlohmann::json& el) {
            return el.value("selectedTypeName", std::string());
        });
    }
    auto write = [&](const fs::path& p) {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        if (merged) {
            std::string out = base.dump(2) + "\n";
            f.write(out.data(), (std::streamsize)out.size());
        } else {
            f.write((const char*)raw.data(), (std::streamsize)raw.size());
        }
        return f.good();
    };
    return robustWrite(dst, false, write, lastErr);
}

// 注册/反注册资源管理器缩略图 Shell 扩展 FccThumb.dll
//   共享实现在 file_association.cpp (设置窗口走同一入口):
//   提升 regsvr32(HKLM 优先) → 拒绝 UAC/失败回退进程内(HKCU)。
static bool registerShellExt(const fs::path& dir, bool register_) {
    std::string dirU8 = fcc::pathToUtf8(dir);
    return register_ ? registerShellThumbExt(dirU8)
                     : unregisterShellThumbExt(dirU8);
}

// ============================================================================
// (#2220) 无显卡/不支持DX11检测 — VM/BasicRender(ven=0x1414) 或 FL11 硬件
// 设备建不起来(仅DX10老GPU/驱动缺失/d3d11.dll不存在)。
// 现用途: /S 静默无UI兜底(安装末尾默认档=低档而非无, #2425)。
// (#2494) 不再作为跳过 shader 预编译的理由: VM 轻特效可跑(#2425 钦定,
// 特效会运行 = 预编译有收益), gen HLSL 纯编译无需 GPU(无 GPU 自动跳过
// 暖机链), WARP 上运行期冷编译更慢 — 装时编好才是正解。
// ============================================================================
// 探测结果进程内缓存(一次安装只判一次; -1=未探测 0=有GPU+DX11 1=无)
static int s_noGpuNoDx11 = -1;
static bool noGpuNoDx11() {
    if (s_noGpuNoDx11 >= 0) return s_noGpuNoDx11 == 1;
    bool noGpu = false;
    // ① (#2220v3) 全枚举裁定无真实硬件适配器(VM/BasicRender/Hyper-V视频/
    //    枚举异常瞬态) — 与运行期 dx11IsBasicRenderDriver 同源加固, 覆盖
    //    适配器0枚举瞬态误放行(实测 VM 会话切换下曾发生 → gen 跑进 WARP
    //    暖机链楔死)。
    IDXGIAdapter1* hw = dx11FindRealHardwareAdapter();
    if (!hw) {
        noGpu = true;
    } else {
        // ② FL11 硬件设备探测(一次性, 毫秒级) — 在①枚举到的**该真实适配器**
        // 上建(DRIVER_TYPE_UNKNOWN+显式适配器, 不经 D3D 默认路由), 覆盖
        // "不支持dx11"(仅DX10老GPU/driver缺失/d3d11.dll不存在)。
        HMODULE d3d = LoadLibraryW(L"d3d11.dll");
        if (!d3d) {
            noGpu = true;
        } else {
            typedef HRESULT(WINAPI * PFN_CreateDevT)(
                IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
                const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**,
                D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
            auto pCreate =
                (PFN_CreateDevT)GetProcAddress(d3d, "D3D11CreateDevice");
            if (!pCreate) {
                noGpu = true;
            } else {
                const D3D_FEATURE_LEVEL fl11 = D3D_FEATURE_LEVEL_11_0;
                D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_9_1;
                ID3D11Device* dev = nullptr;
                ID3D11DeviceContext* devCtx = nullptr;
                if (FAILED(pCreate(hw, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   0, &fl11, 1, D3D11_SDK_VERSION, &dev, &got,
                                   &devCtx)) || !dev) {
                    noGpu = true;
                } else {
                    // (#2220v3.1) FL11 建成 ≠ 渲染能完成: VM 瞬态假适配器
                    // 建设备 S_OK 但命令永不完成(实测同机同包两次安装一次
                    // 误放行) → 渲染探针 3s 有界验证, 失败同样判无显卡。
                    if (!dx11ProbeDeviceRenderable(dev, devCtx))
                        noGpu = true;
                }
                if (dev) dev->Release();
                if (devCtx) devCtx->Release();
            }
            FreeLibrary(d3d);
        }
        hw->Release();
    }
    if (noGpu)
        LOGW("[selfinst] 无显卡/不支持DX11检出(全枚举无真实硬件适配器或FL11设备不可建)\n");
    s_noGpuNoDx11 = noGpu ? 1 : 0;
    return noGpu;
}

// (#2344/#2494/#2706/#13622→#3443/#16781风主令) 安装程序不再判断低性能
// 硬件是否开启特效 — 特效固定安装开启, "硬件性能不足"弹框/确认框/锁已全删。

// (#2354风主05:02令) 安装时GPU检测持久化 — 枚举DXGI首个真硬件适配器写入
// fcc.json "gpu" 节(vendor_id/name/dedicated_vram/is_software/detected_at)。
// 检测µs级(纯DXGI枚举, 动态加载零链接依赖); 运行期适配器判定保持进程内
// static缓存(设备创建需先于配置加载, 不依赖json), 此持久化供诊断与未来
// GPU分档逻辑零枚举直读。
static void writeGpuInfoTo(nlohmann::json &j) {
    try {
        if (j.contains("gpu") && j["gpu"].is_object() &&
            j["gpu"].value("vendor_id", 0) != 0)
            return;   // 既有GPU信息保留(适配器拓扑装机不变, 幂等)
        typedef HRESULT(WINAPI * PFN_CreateDXGIFactory1)(REFIID, void **);
        HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
        if (!dxgi) dxgi = LoadLibraryW(L"dxgi.dll");
        PFN_CreateDXGIFactory1 pCreate =
            dxgi ? (PFN_CreateDXGIFactory1)GetProcAddress(dxgi,
                                                          "CreateDXGIFactory1")
                 : nullptr;
        if (!pCreate) return;
        IDXGIFactory1 *factory = nullptr;
        if (FAILED(pCreate(__uuidof(IDXGIFactory1), (void **)&factory)) ||
            !factory)
            return;
        for (UINT i = 0;; i++) {
            IDXGIAdapter1 *ad = nullptr;
            if (FAILED(factory->EnumAdapters1(i, &ad)) || !ad) break;
            DXGI_ADAPTER_DESC1 d = {};
            bool software =
                SUCCEEDED(ad->GetDesc1(&d)) &&
                (d.VendorId == 0x1414 ||
                 wcsstr(d.Description, L"Basic Render Driver") != nullptr ||
                 wcsstr(d.Description, L"Hyper-V") != nullptr);
            if (!software && SUCCEEDED(ad->GetDesc1(&d))) {
                char name[128] = {};
                WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name,
                                    (int)sizeof(name), nullptr, nullptr);
                j["gpu"] = {{"vendor_id", d.VendorId},
                            {"name", name},
                            {"dedicated_vram",
                             (unsigned long long)d.DedicatedVideoMemory},
                            {"is_software", false},
                            {"detected_at",
                             (unsigned long long)time(nullptr)}};
            }
            ad->Release();
            if (j.contains("gpu")) break;   // 首个真硬件适配器即主GPU
        }
        factory->Release();
    } catch (...) {
        LOGW("[selfinst] GPU信息检测失败(忽略)\n");
    }
}
// (#16991) Intel UHD630及以下集显判定 — 安装期动态模式定档用。
// 命名规则: UHD/HD Graphics NNN 纯数字≤630=弱档(630/620/610/4600/4000...);
// >630(7xx/730/770)=强于630档不强制; 无数字(HD Graphics/Iris Pro)=老代弱档;
// Iris Xe/Arc(Gen11+独显)=强档不强制; G系列(Ice Lake G1/G4/G7)≈630档=弱档。
static bool gpuIsWeakIntelIgpu(int vendorId, const wchar_t* desc) {
    if (vendorId != 0x8086 || !desc) return false;
    if (wcsstr(desc, L"Arc") || wcsstr(desc, L"Iris Xe")) return false;
    const wchar_t* g = wcsstr(desc, L"Graphics");
    if (g) {
        g += 8;
        while (*g == L' ') g++;
        if (*g >= L'0' && *g <= L'9') {   // 纯数字编号: >630=强档
            int num = 0;
            while (*g >= L'0' && *g <= L'9') { num = num * 10 + (*g - L'0'); g++; }
            if (num > 630) return false;
        }
    }
    return true;   // Intel集显弱档(HD/无编号/Iris非Xe/UHD≤630/G系列)
}

// (#16991) 枚举DXGI首个真硬件适配器判定弱Intel集显(µs级, 与writeGpuInfoTo同口径)。
static bool detectWeakIntelIgpu() {
    try {
        typedef HRESULT(WINAPI * PFN_CreateDXGIFactory1)(REFIID, void **);
        HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
        if (!dxgi) dxgi = LoadLibraryW(L"dxgi.dll");
        PFN_CreateDXGIFactory1 pCreate = dxgi
            ? (PFN_CreateDXGIFactory1)GetProcAddress(dxgi, "CreateDXGIFactory1")
            : nullptr;
        if (!pCreate) return false;
        IDXGIFactory1 *factory = nullptr;
        if (FAILED(pCreate(__uuidof(IDXGIFactory1), (void **)&factory)) || !factory)
            return false;
        bool weak = false;
        for (UINT i = 0;; i++) {
            IDXGIAdapter1 *ad = nullptr;
            if (FAILED(factory->EnumAdapters1(i, &ad)) || !ad) break;
            DXGI_ADAPTER_DESC1 d = {};
            bool software = SUCCEEDED(ad->GetDesc1(&d)) &&
                (d.VendorId == 0x1414 ||
                 wcsstr(d.Description, L"Basic Render Driver") != nullptr ||
                 wcsstr(d.Description, L"Hyper-V") != nullptr);
            if (!software && SUCCEEDED(ad->GetDesc1(&d))) {
                weak = gpuIsWeakIntelIgpu((int)d.VendorId, d.Description);
                ad->Release();
                break;   // 首个真硬件适配器即主GPU
            }
            ad->Release();
        }
        factory->Release();
        return weak;
    } catch (...) {
        return false;
    }
}

// (#2220/#2344/#16781风主令) 安装默认特效持久化 — 幂等合并进 <dir>\fcc.json。
// 特效固定为高(#3443: 任何逻辑不得更改特效级别), 安装程序不再判断低性能
// 硬件是否开启特效(#16781) — 硬件性能不足锁恒解除(存量锁一并清除)。
static void writeDefaultFxQuality(const fs::path& dir) {
    try {
        fs::path p = dir / "fcc.json";
        nlohmann::json j = nlohmann::json::object();
        std::error_code ec;
        if (fs::exists(p, ec)) {
            std::ifstream in(p, std::ios::binary);
            if (in) {
                try {
                    nlohmann::json parsed = nlohmann::json::parse(in);
                    if (parsed.is_object()) j = parsed;
                } catch (...) {
                    // 损坏配置: 保留最小对象重建(与运行期容错读一致)
                    LOGW("[安装] fcc.json损坏, 最小对象重建\n");
                }
            }
        }
        // "window"节点损坏(非对象)时重建为空对象 — value()/contains()对
        // 非对象节点会抛异常, 保留其余顶层键
        if (!j.contains("window") || !j["window"].is_object())
            j["window"] = nlohmann::json::object();
        j["window"]["fx_quality"] = 3;   // 特效固定高(#3443)
        j["window"]["fx_hw_insufficient"] = false;   // (#16781) 不判断硬件, 存量锁清除
        writeGpuInfoTo(j);   // (#2354) GPU信息持久化(风主05:02令)
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        if (out) {
            out << j.dump(2) << "\n";
            LOGI("[selfinst] 默认特效级别=高(固定开启)已写入 %s\n",
                     fcc::pathToUtf8(p).c_str());
        }
    } catch (...) {
        LOGW("[selfinst] fcc.json 默认特效级别写入失败(忽略)\n");
    }
}

// #3443 动态模式默认档持久化 — 幂等合并进 <dir>\fcc.json "window"节点。
// 安装期实测帧率定档(<30静态/30~60节能/>60动态); 用户既有 dynamic_mode
// 保留(键已存在不覆盖, 升级安装尊重用户选择)。
static void writeDefaultDynamicMode(const fs::path& dir, int dynMode) {
    try {
        fs::path p = dir / "fcc.json";
        nlohmann::json j = nlohmann::json::object();
        std::error_code ec;
        if (fs::exists(p, ec)) {
            std::ifstream in(p, std::ios::binary);
            if (in) {
                try {
                    nlohmann::json parsed = nlohmann::json::parse(in);
                    if (parsed.is_object()) j = parsed;
                } catch (...) {
                    // 损坏配置: 保留最小对象重建(与运行期容错读一致)
                    LOGW("[安装] fcc.json损坏, 最小对象重建\n");
                }
            }
        }
        if (!j.contains("window") || !j["window"].is_object())
            j["window"] = nlohmann::json::object();
        // (#16783风主令) 每次安装都按当次实测帧率重新定档覆盖(硬件升级/
        // 重装自动修正), 不保留旧键
        j["window"]["dynamic_mode"] = dynMode;
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        if (out) {
            out << j.dump(2) << "\n";
            LOGI("[selfinst] 默认动态模式=%d 已写入 %s\n", dynMode,
                 fcc::pathToUtf8(p).c_str());
        }
    } catch (...) {
        LOGW("[selfinst] fcc.json 默认动态模式写入失败(忽略)\n");
    }
}


// #2624: uninstall_manifest.txt 用户域哨兵行 — 哨兵之前=安装包文件
// (卸载删除), 之后=用户域内容(市场插件/扩展, 卸载保留)。系统侧补录
// (libmpv 按需下载/install_timing)必须插在哨兵之前。
const char* kManifestSentinel = "#user-content";
void appendBeforeManifestSentinel(const std::string& manifestPathUtf8,
                                  const std::string& line) {
    fs::path mf = fcc::utf8ToPath(manifestPathUtf8);
    std::error_code ec;
    if (!fs::exists(mf, ec)) return;
    // 读回全部行 → 剥离既有哨兵 → 追加补录行 → 哨兵复位末尾
    std::string body;
    {
        std::ifstream in(mf, std::ios::binary);
        std::string l;
        while (std::getline(in, l)) {
            if (!l.empty() && l.back() == '\r') l.pop_back();
            if (l == kManifestSentinel) continue;
            body += l;
            body += '\n';
        }
    }
    body += line;
    body += '\n';
    std::ofstream out(mf, std::ios::binary | std::ios::trunc);
    out << body << kManifestSentinel << "\n";
}


// 后台安装线程(silent: /S 静默标记 — 仅耗时记录 mode 字段用)
static void installThread(InstallOpts o, InstallState* stPtr, bool silent) {
    InstallState& st = *stPtr;
    LOGI("[selfinst] 安装线程启动\n");
    // (#12413 风主令) 安装遥测: install 事件（异步尽力; 服务端 PK 幂等,
    // 重复安装/升级同日只计一次, 不阻塞安装流程）
    {
        std::string langCode = I18n::instance().currentLanguageCode();
        pay::site::telemetrySendAsync("install", FCC_VERSION_STR, langCode.c_str());
    }
    struct Fin {
        ~Fin() { LOGI("[selfinst] 安装线程结束\n"); }
    } fin;
    const State& s = ensureDetected();
    // 步骤文案存【中文键id】(字面量), UI 显示时经 _() 按当前语言翻译
    // → 安装过程中切换语言, 进度页步骤文案即时跟随。
    static const char* const kStepExtract = "提取文件";
    static const char* const kStepShellExt = "注册缩略图扩展";  // 全流程唯一弹UAC的步骤
    static const char* const kStepCache = "生成缓存";
    static const char* const kStepAssoc = "关联文件类型";
    static const char* const kStepShortcut = "快捷方式与注册表";
    static const char* const kStepDone = "安装完成！";
    std::wstring dirW = installDirW(o.customDir);  // 启动时选项快照
    fs::path dir(dirW);

    // (#2424) 耗时记录: 全程 RAII — 早退路径也落盘(部分记录优于无);
    // (#11420) 双写 %TEMP% 与 <安装目录>\install_timing.bin(随安装布局
    // 重打包/分享程序再次打包利用)
    const double instT0 = nowSec();
    InstTiming timing;
    timing.begin(silent ? "silent" : "gui", fcc::pathToUtf8(dir));
    timing.dirBin = fcc::pathToUtf8(dir / "install_timing.bin");
    struct TimingFin {
        InstTiming& t;
        double t0;
        ~TimingFin() {
            t.rec(0, "total", (nowSec() - t0) * 1000.0, 0);
            t.finish();
        }
    } timingFin{timing, instT0};

    // (#2424) 进度权重: 目标目录/尾部条目/TEMP 实测记录 → 内置默认;
    // 据此规划各阶段进度区间(消除旧版固定点倒退与失衡)。
    TimingWeights weights = loadTimingWeights(fcc::pathToUtf8(dir));
    // (#2494) 缓存生成判定对齐 #2425 钦定: 仅"确认无特效"跳过。无 GPU
    // (VM)不再作为跳过理由 — VM 低档轻特效完全可跑(特效会运行 = 预编译
    // 有真实收益; 运行期 WARP 上冷编译更慢更卡), 且 HLSL 预编译纯 CPU
    // 无需 GPU(gen 子进程无 GPU 自动跳过暖机链, 纯编译照常)。"装的时候
    // 不编译、跑的时候现编译"的矛盾正是 VM 安装秒过/每次运行冷编译的
    // 根因。fxNoneFlow = "硬件性能不足"确认框中未勾"开启特效"(用户
    // 显式接受无特效 → 特效不运行 → 预编译无收益)。
    const bool fxNoneFlow = (o.fxQuality == 0) && !o.fxUnlock;
    const bool hasCacheExec = o.cache && !fxNoneFlow;
    const PhasePlan plan = planPhases(weights, hasCacheExec);
    LOGD("[selfinst] 进度权重: %s级(%s) extract=%.0f shellext=%.0f "
             "cache=%.0f assoc=%.0f shortcut=%.0f ms\n",
             weights.fileLevel ? "文件" : "阶段", weights.ver.c_str(),
             weights.phaseMs[PH_EXTRACT], weights.phaseMs[PH_SHELLEXT],
             weights.phaseMs[PH_CACHE], weights.phaseMs[PH_ASSOC],
             weights.phaseMs[PH_SHORTCUT]);

    // 0. 定向杀旧实例(仅安装目录内 — 禁止乱杀其他目录的主程序)
    killOldInDir(dirW);
    // (#2361) 清扫历史改名腾位残留(.fccold — 上次安装时被占用旧件)
    sweepFccold(dir);

    // 1. 建目录
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        std::lock_guard<std::mutex> lk(st.mtx);
        st.error = _("错误: 无法创建安装目录: ") + fcc::pathToUtf8(dir);
        st.done = true; st.ok = false;
        return;
    }

    // 2. 提取: 基础 exe → FanSeeSee.exe(无尾部 → 安装后为已安装版); 其余按表
    //    (#2424) 子进度按实测权重(未知文件按字节×统一比率), 详情显示
    //    正在处理的文件相对路径; 每文件计时入耗时记录(文件级)。
    setProg(st, plan.b[PH_EXTRACT], kStepExtract);
    const double exPhT0 = nowSec();   // (#2424) 提取阶段实测总时长
    std::vector<const Entry*> inst;
    for (const auto& e : s.entries)
        if (!isShareEntryName(e.name))   // #2410 分享数据不安装
            inst.push_back(&e);
    // 权重: 实测每文件 ms(键=落盘名, 版本匹配时), 未知按字节×比率
    // (比率=已知ms/已知字节; 全未知用阶段默认总ms/总字节)
    std::vector<double> wEnt;
    double wKnownMs = 0;
    uint64_t wKnownB = 0, wUnknownB = 0;
    for (const auto* e : inst) {
        uint64_t sz = entryDiskSize(s, *e);
        if (weights.extractMs.count(entryDiskName(e->name))) {
            wKnownMs += weights.extractMs[entryDiskName(e->name)];
            wKnownB += sz;
        } else {
            wUnknownB += sz;
        }
    }
    const uint64_t exeSz = s.baseExeSize;
    const std::string exeDiskName(appname::kMainExeA);   // #3494 基础 exe 落盘名
    const bool exeKnown = weights.extractMs.count(exeDiskName) > 0;
    if (exeKnown) {
        wKnownMs += weights.extractMs[exeDiskName];
        wKnownB += exeSz;
    } else {
        wUnknownB += exeSz;
    }
    double alpha = wKnownB > 0 ? wKnownMs / (double)wKnownB : 0.0;
    if (!(alpha > 0.0)) {
        double defTot = weights.phaseMs[PH_EXTRACT] > 1.0
                            ? weights.phaseMs[PH_EXTRACT]
                            : 1.0;
        alpha = defTot / (double)(wKnownB + wUnknownB + 1);
    }
    double wTotal = exeKnown ? weights.extractMs[exeDiskName]
                             : alpha * (double)exeSz;
    for (const auto* e : inst) {
        std::string dn = entryDiskName(e->name);
        double w = weights.extractMs.count(dn) ? weights.extractMs[dn]
                                               : alpha * (double)entryDiskSize(s, *e);
        wEnt.push_back(w);
        wTotal += w;
    }
    const float exSpan = plan.e[PH_EXTRACT] - plan.b[PH_EXTRACT];
    const int totalFiles = (int)inst.size() + 1;
    int filesDone = 0;
    double wDone = 0;
    {
        std::vector<uint8_t> exe;
        if (!readSelfExe(exe)) {
            std::lock_guard<std::mutex> lk(st.mtx);
            st.error = _("错误: 无法读取自身 exe");
            st.done = true; st.ok = false; return;
        }
        if (s.baseExeSize == 0 || s.baseExeSize > exe.size()) {
            std::lock_guard<std::mutex> lk(st.mtx);
            st.error = _("错误: 基础 exe 大小非法");
            st.done = true; st.ok = false; return;
        }
        // (#2361) 健壮落盘: killOldInDir 杀不掉的极端占用(句柄泄漏/杀软
        // 扫描)由 robustWrite 重试+改名腾位兜底
        auto writeExe = [&](const fs::path& p) {
            std::ofstream f(p, std::ios::binary | std::ios::trunc);
            if (!f) return false;
            f.write((const char*)exe.data(), (std::streamsize)s.baseExeSize);
            return f.good();
        };
        DWORD werr = 0;
        double tf0 = nowSec();
        if (!robustWrite(dir / appname::kMainExeW, false, writeExe, &werr)) {
            std::lock_guard<std::mutex> lk(st.mtx);
            char tail[40];
            snprintf(tail, sizeof(tail), " (err=%lu)", werr);
            st.error = std::string(_("错误: 无法写入主程序 FanSeeSee.exe (目标可能被占用)")) + tail;
            st.done = true; st.ok = false; return;
        }
        timing.extractFile(exeDiskName.c_str(), s.baseExeSize, (nowSec() - tf0) * 1000.0);
        wDone += exeKnown ? weights.extractMs[exeDiskName] : alpha * (double)exeSz;
        ++filesDone;
        char d[128];
        snprintf(d, sizeof(d), "%s %d/%d · %s", _("已提取"), filesDone,
                 totalFiles, appname::kMainExeA);
        setProg(st, plan.b[PH_EXTRACT] + exSpan * (float)(wDone / wTotal),
                kStepExtract, (float)(wDone / wTotal), d);
    }
    for (size_t i = 0; i < inst.size(); i++) {
        const Entry& e = *inst[i];
        DWORD werr = 0;
        double tf0 = nowSec();
        // (#2480) fcc.json: 受控合并落盘(接收方既有配置优先, 导入特效
        // 并集并入) — 大小与包内原文可合法不同
        bool ok = entryDiskName(e.name) == "fcc.json"
                      ? extractFccJsonMerged(s, e, dir / L"fcc.json", &werr)
                      : extractOne(s, e, dir, ec, &werr);
        if (!ok) {
            // (#2361) FccThumb.dll 被 explorer(进程内)/dllhost 持有的兜底
            // 已内聚在 extractOne→robustWrite(杀 dllhost+重试+改名腾位);
            // 到这里 = 全部手段失败, 附错误码便于诊断。
            std::lock_guard<std::mutex> lk(st.mtx);
            char tail[40];
            snprintf(tail, sizeof(tail), " (err=%lu)", werr);
            st.error = _("错误: 提取失败: ") + e.name + tail;
            st.done = true; st.ok = false; return;
        }
        std::string dn = entryDiskName(e.name);
        timing.extractFile(dn, entryDiskSize(s, e), (nowSec() - tf0) * 1000.0);
        wDone += wEnt[i];
        ++filesDone;
        char d[512];
        snprintf(d, sizeof(d), "%s %d/%d · %s", _("已提取"), filesDone,
                 totalFiles, dn.c_str());
        setProg(st, plan.b[PH_EXTRACT] + exSpan * (float)(wDone / wTotal),
                kStepExtract, (float)(wDone / wTotal), d);
    }
    timing.phase(PH_EXTRACT, (nowSec() - exPhT0) * 1000.0);

    // 写安装清单文件 — 卸载器优先按本清单删除(文件与安装包尾部
    // 100% 同步), 无清单时回退内置 kInstallFiles(内置清单易与实际
    // 文件集漂移 — 漏删残留或误删新装文件)。
    // .lz 条目按解压后真名记录(卸载器删的是落盘文件)。
    // #2410: share/* 分享数据不落盘, 不入卸载清单。
    // #2480: fcc.json = 用户配置, 卸载器永不删(不入清单; 装后用户改的
    // 配置/新导入记录都在里面)。
    // #2624: 末尾哨兵行 — 哨兵后追加的均为用户域内容(市场插件/扩展),
    // 卸载器一律保留; 系统侧补录(libmpv 按需下载/install_timing)必须
    // 插在哨兵之前(appendBeforeManifestSentinel)。
    {
        std::ofstream mf(dir / "uninstall_manifest.txt",
                         std::ios::binary | std::ios::trunc);
        for (const auto& e : s.entries)
            if (!isShareEntryName(e.name) &&
                entryDiskName(e.name) != "fcc.json")
                mf << entryDiskName(e.name) << "\n";
        mf << kManifestSentinel << "\n";
    }
    // 提取完整性校验 — 逐文件存在性+大小比对(防并发删除/杀软
    // 隔离等一切外部干扰)。缺失时明确失败, 不静默"安装完成"。
    // (.lz 条目比对解压后原始大小)
    // (#2480) fcc.json 受控合并落盘 → 大小合法变化, 只校验存在。
    for (const auto& e : s.entries) {
        if (isShareEntryName(e.name)) continue;  // #2410 分享数据未落盘
        std::error_code ec2;
        fs::path p = dir / fcc::utf8ToPath(entryDiskName(e.name));
        bool bad;
        if (entryDiskName(e.name) == "fcc.json")
            bad = !fs::exists(p, ec2);
        else
            bad = !fs::exists(p, ec2) ||
                  (uint64_t)fs::file_size(p, ec2) != entryDiskSize(s, e);
        if (bad) {
            std::lock_guard<std::mutex> lk(st.mtx);
            st.error = _("错误: 安装后校验失败(文件缺失或大小不符): ") +
                       entryDiskName(e.name);
            st.done = true; st.ok = false;
            return;
        }
    }

    // 出厂图旧磁盘编辑层清理: 用户编辑出厂 fcc.jpg 的 sidecar 落在
    // {install}/res/.fcc_cache (vfs 磁盘优先), 会遮蔽升级后 fpk/res.fpk
    // 内的新出厂参数 → 升级即刷新。res/ 其余内容由该编辑层产生(出厂
    // 资源全在 fpk), 仅清理编辑层子目录; (#2480) res/import/ = 导入
    // 粒子模型副本(包内条目本次已重新提取, 接收方装后新导入的文件不在
    // 包内) — 必须保留。
    fs::remove_all(dir / "res" / ".fcc_cache", ec);

    // (#2560) 旧布局磁盘残留清理 — fpk 布局(包内无 res/、shaders/ 磁盘
    // 条目, 资源全由 fpk/res.fpk 承载)时: 安装目录磁盘 res/shaders、
    // res/i18n、shaders/ 是旧版部署/调试残缺快照残留, 会与包内新版逐
    // 文件混杂(磁盘优先+VFS回退 → 旧宿主+新include → 安装期 gen 编译
    // 失败, xin UHD620 vs_particle_mesh undeclared paperFlatW 实例)。
    // 升级安装即清; res/import/(#2480 导入粒子模型副本)=用户数据保留。
    // 与 shader_manager locateRoot 的已安装布局 VFS-only 兜底成对。
    {
        bool pkgHasResDisk = false;
        for (const auto& e : s.entries) {
            if (e.name.compare(0, 4, "res/") == 0 ||
                e.name.compare(0, 8, "shaders/") == 0) {
                pkgHasResDisk = true;
                break;
            }
        }
        if (!pkgHasResDisk) {
            std::error_code rmEc;
            for (const wchar_t* sub : {L"shaders", L"i18n"}) {
                fs::path p = dir / "res" / sub;
                if (fs::exists(p, rmEc)) {
                    fs::remove_all(p, rmEc);
                    LOGD("[selfinst] 旧布局残留清理: res/%ls\n", sub);
                }
            }
            fs::path shDir = dir / "shaders";
            if (fs::exists(shDir, rmEc)) {
                fs::remove_all(shDir, rmEc);
                LOGD("[selfinst] 旧布局残留清理: shaders/\n");
            }
        }
    }

    // #2133: DLSS 插件默认不再打包 — 卸载旧版安装残留(不在新包清单内,
    // 宿主 plugins/*.dll 自动加载会复活陈旧插件)。需要者经
    // -DFCC_BUILD_DLSS_PLUGIN=ON 自行构建放置(升级安装会再清一次)。
    fs::remove(dir / "plugins" / "fcc_dlss_plugin.dll", ec);

    // (#3494) 改名迁移: 主程序 fcc.exe→FanSeeSee.exe, 代理 fcc_cli.exe→fcc.exe。
    // 旧版安装目录里的旧代理/旧主程序符号表(新主程序符号表为 FanSeeSee.map)已无
    // 用处, 覆盖安装后不留垃圾; 被占用删不掉的下次安装再清(幂等)。
    for (const wchar_t* legacy : {appname::kLegacyCliExeW, L"fcc_cli.map", L"fcc.map"}) {
        std::error_code lec;
        fs::path p = dir / legacy;
        if (fs::exists(p, lec)) {
            fs::remove(p, lec);
            if (lec) LOGW("[selfinst] 旧版产物清理失败(占用?): %ls\n", legacy);
            else     LOGI("[selfinst] 已清理改名前旧产物: %ls\n", legacy);
        }
    }

    if (!fpk::writeIndexAt(fcc::pathToUtf8(dir)))
        LOGW("[selfinst] fpk 映射表生成失败\n");


    // 3. 资源管理器缩略图 Shell 扩展 —— 全流程【唯一】可能弹 UAC 的动作
    //    (非提升进程经 runas 自身副本调 regsvr32 写 HKLM; Win11 24H2 per-user
    //    COM 激活无效, 提升注册是正路, 拒绝 UAC 才回退进程内 HKCU)。
    //    总开关, 不做按格式选择; 独立于"关联文件类型"(缩略图显示非侵入,
    //    无打开方式语义); 取消勾选 → 主动注销, 不残留。
    //    #10254: 必须紧跟提取(FccThumb.dll 落盘是硬前置)发起 —— 用户在点击安装
    //    后数秒内被询问一次, 不再"装到几分钟末尾才冒出无法预期的弹窗"。
    //    (#11703风主令) UAC 应答时长不可控 → 独立线程执行, 不阻塞缓存预编译/
    //    关联/快捷方式等耗时步骤; 进度主线驱动(planPhases 中权重归零), 本阶段
    //    仅并行状态行(bgUac); 收尾 join, 耗时主线程按墙钟记账(InstTiming 非
    //    线程安全)。取消勾选且注册表无登记 → 无物可注销, 跳过(不做无谓弹窗)。
    std::thread shellExtTh;
    double shellExtExecMs = 0;   // (#3435) 线程内实际执行时长(join 后入账)
    bool shellExtRun = false;
    struct ShellExtJoin {
        std::thread* th;
        ~ShellExtJoin() {
            if (th && th->joinable()) th->join();
        }
    } shellExtJoin{&shellExtTh};
    // (#3435风主令) 覆盖安装幂等: 勾选注册但注册表 InprocServer32 已指向
    // 本安装目录 FccThumb.dll(同 CLSID 同路径 — dll 覆盖更新不改变 COM
    // 注册信息) → 跳过注册, 不重复弹 UAC; 未注册/换目录(指向别处)才真正
    // 发起。取消勾选仍注销(残留清理), 注销判定不含路径(旧目录注册一并清)。
    if (o.thumbExt && isShellThumbExtRegistered(fcc::pathToUtf8(dir))) {
        LOGD("[selfinst] 缩略图扩展已注册(同目录) → 覆盖安装幂等跳过, 不弹 UAC\n");
    } else if (o.thumbExt || isShellThumbExtRegistered()) {
        shellExtRun = true;
        setProg(st, plan.b[PH_SHELLEXT], kStepShellExt, -1, nullptr,
                _("注册时如弹出系统权限确认(UAC)窗口，请点击“是”"));
        {
            std::lock_guard<std::mutex> lk(st.mtx);
            st.bgUac = "正在等待缩略图注册的权限确认（UAC）…";  // 中文键id, UI显示时翻译
        }
        std::string dirU8 = fcc::pathToUtf8(dir);
        // (#3435风主令) 记账=线程内实际执行时长(发起→注册返回), 不再计
        // "发起→安装末尾 join"墙钟 — 后者含主线 cache 15min(UAC 异步并行
        // 不阻塞编译), timing log 里 shellext 913s 纯口径误导。join(RAII
        // 或收尾汇合)提供 happens-before, 直接引用捕获即可。
        shellExtTh = std::thread([this_st = &st, dirU8, reg = o.thumbExt,
                                  &shellExtExecMs]() {
            double t0 = nowSec();
            registerShellExt(fcc::utf8ToPath(dirU8), reg);
            shellExtExecMs = (nowSec() - t0) * 1000.0;
            std::lock_guard<std::mutex> lk(this_st->mtx);
            this_st->bgUac.clear();  // 完成(结果不强制报告, 静默同前)
        });
    }

    // 4. 预生成缓存
    // (#2494) 唯一跳过场景 = "硬件性能不足"确认框未勾"开启特效"
    // (fxNoneFlow: 用户显式接受无特效 → 特效不运行 → 预编译无收益)。
    // 旧"无显卡/不支持DX11 跳过"已随 #2425 钦定废止: VM 轻特效可跑,
    // gen 纯编译无需 GPU, 无 GPU 机器照常预编译(装完零冷编译)。
    if (o.cache && !hasCacheExec) {
        LOGD("[selfinst] 特效未开启(用户确认) → 跳过shader缓存生成\n");
        double tCache0 = nowSec();
        setProg(st, plan.b[PH_CACHE], kStepCache, -1, nullptr,
                _("未开启特效，已跳过着色器预编译"));
        timing.phase(PH_CACHE, (nowSec() - tCache0) * 1000.0);
    }
    if (hasCacheExec) {
        double tCache0 = nowSec();
        setProg(st, plan.b[PH_CACHE], kStepCache, -1, nullptr,
                _("首次安装需预编译全部着色器，约需 1~5 分钟（视机器性能与显卡驱动缓存而定），请耐心等待…"));
        // (#3435风主令·根修) gen 期主进程特效全禁让 GPU: gen 子进程的驱动
        // JIT(串行 Create*)与主进程特效渲染跨进程争抢 iGPU 驱动锁 — 主线程
        // 每帧 UPLW/Present 等 GPU 队列排空 → 进度 UI 整窗冻结(xin UHD630
        // 实测 7 分钟进度条钉死 3%, #2655 同机理)。向导安装中页无需特效,
        // 复用 warmPending 特效全禁旁路(图片+UI 照常出, gen 独占 GPU →
        // JIT 提速); RAII 兜底覆盖 grc==3 早退等全部出口。
        // 顺序: 先等启动预热收尾(warmPending 由预热线程管理 — 它收尾的
        // setWarmPending(false) 会清标志, 故接管让路权必须在等待之后),
        // 等待期周期刷新 detail 消除死等无反馈观感。
        {
            double tWait0 = nowSec();
            double lastWaitRef = 0;
            while (warmThreadRunning()) {
                Sleep(250);
                if (nowSec() - lastWaitRef >= 1.0) {
                    lastWaitRef = nowSec();
                    char d[96];
                    snprintf(d, sizeof(d), "%s %.0fs",
                             _("正在后台预热着色器缓存"), nowSec() - tWait0);
                    setProg(st, plan.b[PH_CACHE], nullptr, -1, d);
                }
            }
        }
        aq::setWarmPending(true);
        struct WarmPendingGuard {
            ~WarmPendingGuard() { aq::setWarmPending(false); }
        } warmGuard;
        // (#2655) 会话启动预热(gen 子进程)已收尾(上方等待): 双 gen 不再
        // 并发争抢驱动编译锁; 预热产物经 FCC_SHADER_CACHE_EXTRA_SEARCH
        // 被本步搬运复用(内容寻址全 HIT 秒过, 完备性校验/增量重试照常)。
        // ShInstall 锁语义(#2235)兜住其余并发。
        // (#2235) 缓存步骤整体套安装级目录锁: 双安装并发时, 一方的
        // 清理会波及另一方 gen 刚落盘的缓存条目。与 gen 子进程的 ShBuild
        // 锁(编译粒度持锁)不同名不互斥; 等不到锁 = 另一安装实例正在做
        // 同一件事 → 跳过本步。
        FccDirMutexGuard installCacheLock("ShInstall", 60000);
        if (installCacheLock.h) {
        // (#2424) 内容寻址缓存保留: 键=FNV-1a(源字节+entry+target), 源
        // 未变的条目直接磁盘 HIT — 升级安装从"全部重编(分钟级)"降为
        // "仅编变更项(秒级)"; 损坏条目由嵌入 hash 校验自动 miss 重编。
        // 旧版整目录 remove_all 是升级安装慢的主因; 改为 gen 成功后按
        // mtime GC 陈旧条目(本次写的新鲜条目保留)。
        // (#2424) 复用安装器 GUI 会话已编条目: gen 子进程额外搜索安装
        // 程序运行期临时缓存(FCC_SHADER_CACHE_EXTRA_SEARCH) — 会话特效
        // 已编的 shader 直接搬运, 消除"会话编一遍、gen 再编一遍"的重复
        // 编译。
        {
            std::string sesCache;
            std::string root = installerTempRoot();
            if (!root.empty()) {
                fs::path sc = fcc::utf8ToPath(root) / L".cache" /
                              L"shader_cache";
                std::error_code sec;
                if (fs::exists(sc, sec)) sesCache = fcc::pathToUtf8(sc);
            }
            if (!sesCache.empty())
                SetEnvironmentVariableW(L"FCC_SHADER_CACHE_EXTRA_SEARCH",
                                        fcc::utf8ToWide(sesCache).c_str());
            else
                SetEnvironmentVariableW(L"FCC_SHADER_CACHE_EXTRA_SEARCH",
                                        nullptr);
        }
        // 编译错误必须暴露: stderr落盘gen_install.txt +
        // 退出码3(shader编译错误, fcc端errorCount计数) → 报错终止安装。
        std::wstring genLog = dirW + L"\\.cache\\shader_cache\\gen_install.txt";
        fs::create_directories(fs::path(dir) / ".cache" / "shader_cache", ec);
        // (#2424) GC 基线: gen 开始前时刻(本次写的条目 mtime ≥ 此值保留)
        const auto gcBefore = fs::file_time_type::clock::now();
        // (#11678) GC 清单语义: 旧 mtime 整删会假杀运行期编译的激活集
        // 变体键(场景物种组合 → 过滤版源码=独立键, 每台机器按实际用过的
        // 场景有限集累积) → 重装后首跑又现场冷编译。gen 出口写 gen_keys.txt
        // (本次全部落盘键); GC 只删"在上次清单且不在本次清单"的旧版本陈旧
        // 键 — 运行期变体键不在任何清单, 永不误删。先取gen前旧清单。
        std::set<std::string> gcOldKeys;
        {
            std::ifstream mf(fs::path(dirW + L"\\.cache\\shader_cache\\gen_keys.txt"),
                             std::ios::binary);
            std::string ln;
            while (mf && std::getline(mf, ln)) {
                if (!ln.empty() && ln.back() == '\r') ln.pop_back();
                if (!ln.empty()) gcOldKeys.insert(ln);
            }
        }
        // (#2219) watch 模式: 轮询 gen_install.txt 的 GENPROG/GENFILE 行 →
        // 进度映射缓存段区间(经 GenFracWarp 按实测阶段耗时校直)
        // (#2235) 完备性校验+增量重试(≤3次): gen 中途崩溃/被停滞保险丝或
        // 超时终止时退出码非3且无终态行 — 旧版静默放行半热缓存, 首跑现场
        // 冷编译全部粒子+本地扩展注入 shader(用户可见"初次运行重新编译")。
        // 缓存内容寻址=重试增量(已编条目秒级HIT); 重试用短总预算(5min)。
        // (#2539) 无条件传 weights: 版本不匹配时 loadTimingWeights 已清
        // stageMs(anchors/segs 自然为空=warp 恒等), 但保留的 shaderMs
        // (shader 耗时跨版本稳定)仍供 GenSegDrive 文件级参考 — 旧写法
        // fileLevel 判空会把单文件实测一并丢弃
        GenFracWarp fracWarp(&weights);
        // (#2532) 无GPU(WARP)预算加大: 暖机泵不再整体跳过(修复#11854 安装
        // 不全), 软件光栅上编译+泵+建对象显著慢于真GPU — 首轮 30min/重试
        // 10min; 心跳保险丝(180s)与增量重试(缓存内容寻址)既有机制照常兜
        // 底真楔死。
        // (#3435) 真GPU 首轮 15→25min/重试 5→10min: 老iGPU(UHD630级)驱动
        // JIT 全量冷编实测 909s(D3DCompile 94s+串行 JIT ~785s), 旧 900s
        // 预算第 900s 整杀掉即将完成的 gen(xin 铁证: attempt2 全 HIT 秒过
        // 收尾=纯浪费一轮进程重启+全量扫描)。超时是上限非等待, 快机提前
        // 完成零影响; 停滞保险丝(180s 日志无新增)保证真楔死仍被及早终止。
        const DWORD genBudget1 = noGpuNoDx11() ? 1800000 : 1500000;
        const DWORD genBudgetR = noGpuNoDx11() ? 600000 : 600000;
        int grc = 0;
        bool genComplete = false;
        for (int attempt = 1; attempt <= 3 && !genComplete; ++attempt) {
            grc = runFccExeLogged(
                dirW, L"--gen-shader-cache \"" + dirW + L"\\.cache\\shader_cache\"",
                genLog.c_str(), &st, plan.b[PH_CACHE], plan.e[PH_CACHE],
                attempt == 1 ? genBudget1 : genBudgetR, &timing, &fracWarp);
            if (grc == 3) break;   // HLSL 语法错误 → 下方致命路径
            genComplete = genLogReachedDone(genLog);
            if (!genComplete) {
                LOGW("[selfinst] gen cache incomplete (attempt %d/3 rc=%d)"
                         "%s\n", attempt, grc,
                         attempt < 3 ? ", retrying (incremental)" : "");
                if (attempt < 3)
                    setProg(st, plan.b[PH_CACHE], kStepCache, 0.0f, nullptr,
                            _("着色器预编译未完成，正在重试（增量续编）…"));
            }
        }
        if (grc == 3) {
            // 读取gen_install.txt内容(路径转字符串≠读文件)
            std::string tail;
            {
                std::ifstream tf(fs::path(dir) / ".cache" / "shader_cache" /
                                     "gen_install.txt",
                                 std::ios::binary);
                if (tf) {
                    std::ostringstream ss;
                    ss << tf.rdbuf();
                    tail = ss.str();
                }
            }
            // 摘要: 抓"FAILED"起的错误段(含失败计数+last error驱动infoLog,
            // 每行截断; GUI面板/静默控制台均可读; 上限500字符防刷屏)
            std::string summary;
            {
                size_t p = tail.find("GL shader cache FAILED");
                if (p == std::string::npos) p = tail.find("compile error");
                if (p != std::string::npos) {
                    summary = tail.substr(p);
                    if (summary.size() > 500) summary.resize(500);
                }
            }
            std::lock_guard<std::mutex> lk(st.mtx);
            // 相对名gen_install.txt用户在任意工作目录下无法定位,
            // 直接给出绝对路径
            st.error = _("错误: shader 预编译失败(HLSL 语法错误), 安装中止 — 详见: ") +
                       fcc::pathToUtf8(fs::path(dir) / ".cache" / "shader_cache" /
                                       "gen_install.txt") +
                       ":\n" + summary;
            st.done = true; st.ok = false;
            return;
        }
        if (!genComplete) {
            // 重试耗尽仍不完备: 半热缓存静默装出=首跑冷编粒子+扩展shader,
            // 必须明示降级语义(#1708 运行期按需编译, 不致命)
            setProg(st, plan.e[PH_CACHE], kStepCache, -1, nullptr,
                    _("着色器预编译未完成，首次运行时将自动补全（略慢）"));
        } else {
            // (#2424) 缓存 GC: 删除陈旧 *.bin; (#11678) 判定收敛为清单驱动:
            // 只删"上次 gen 清单内有 && 本次清单没有 && mtime<gen开始"的条目
            // = 旧版本源码的陈旧键(键已不被引用, 只占空间)。本次 gen 新写/
            // 复用的键在本次清单内保留; 运行期编译的激活集变体键(场景物种
            // 组合, 不在任何 gen 清单)永不误删 — 否则重装后首跑又现场冷编译。
            // 不完备时不 GC(旧条目仍是有效回退缓存)。
            std::set<std::string> gcNewKeys;
            {
                std::ifstream mf(
                    fs::path(dirW + L"\\.cache\\shader_cache\\gen_keys.txt"),
                    std::ios::binary);
                std::string ln;
                while (mf && std::getline(mf, ln)) {
                    if (!ln.empty() && ln.back() == '\r') ln.pop_back();
                    if (!ln.empty()) gcNewKeys.insert(ln);
                }
            }
            int gc = 0;
            std::error_code gec;
            for (auto& gIt : fs::directory_iterator(
                     fs::path(dir) / ".cache" / "shader_cache", gec)) {
                if (gec) break;
                if (!gIt.is_regular_file(gec)) continue;
                auto nm = gIt.path().filename().generic_string();
                if (nm.size() < 4 ||
                    nm.compare(nm.size() - 4, 4, ".bin") != 0)
                    continue;
                auto mt = gIt.last_write_time(gec);
                if (gec || mt >= gcBefore) continue;
                // (#11678) 非旧版本陈旧键(运行期变体/未知来源)一律保留
                if (!gcOldKeys.count(nm) || gcNewKeys.count(nm)) continue;
                std::error_code gec2;
                if (fs::remove(gIt.path(), gec2)) ++gc;
            }
            if (gc)
                LOGD("[selfinst] shader 缓存 GC: 删除 %d 个旧版本陈旧条目"
                         " (old=%d new=%d, 运行期变体键保留)\n",
                         gc, (int)gcOldKeys.size(), (int)gcNewKeys.size());
        }
        // (#2424) 完备性戳 — build.bat :install_prewarm 据此跳过重复的二次
        // gen; 附加搜索 env 清理(仅 gen 子进程消费)
        writeGenStamp(genComplete);
        SetEnvironmentVariableW(L"FCC_SHADER_CACHE_EXTRA_SEARCH", nullptr);
        timing.phase(PH_CACHE, (nowSec() - tCache0) * 1000.0);
        setProg(st, plan.e[PH_CACHE], nullptr, -1, nullptr, nullptr);
        } else {
            writeGenStamp(false);
            setProg(st, plan.e[PH_CACHE], kStepCache, -1, nullptr,
                    _("另一安装实例正在生成缓存，本步骤已跳过"));
            timing.phase(PH_CACHE, (nowSec() - tCache0) * 1000.0);
        }
    }

    // 5. 关联文件类型: 勾选即设置全部支持类型为默认打开方式
    //    "关联文件类型"选项语义 = "设为默认查看器": 勾选走无参
    //    --associate_file_types(fcc 内部 = image+video+music 全部注册);
    //    卸载侧 --unassociate_file_types 全清, 语义对称。
    //    取消勾选不得残留关联(auto_associate=0 + 主动清)。
    //    HKCU 关联(HKLM 尝试无权限静默失败) — 不弹 UAC。
    //    (#11703风主令) libmpv 不可用(安装目录无 dll — 残缺包兜底场景)→
    //    仅注册图片组(CLI 支持 =csv 选择性注册; fcc 无 libmpv 打不开视频/
    //    音乐, UI 关联区块此时也不显示这两组); 可用(尾部提取的 dll)→
    //    三组全注册。
    {
        double tAssoc0 = nowSec();
        setProg(st, plan.b[PH_ASSOC], kStepAssoc, -1, _("正在注册文件关联..."));
        // (#2747) 缩略图 UAC 提升副本(内调 regsvr32 + SHChangeNotify(ASSOCCHANGED))
        // 与本批关联写入并发时，Explorer 关联监视器会把正在写的项自愈回系统默认
        // → 闭环残余假阳性 → 弹「设置→默认应用」。批量写入前等有界时间让该广播
        // 落地；UAC 迟迟不应答也照常继续（闭环逐轮递增沉降 + 二次复查兜住瞬态）。
        if (shellExtRun) {
            for (int i = 0; i < 40; i++) {   // 最多等 ~2s
                bool busy;
                {
                    std::lock_guard<std::mutex> lk(st.mtx);
                    busy = !st.bgUac.empty();
                }
                if (!busy)
                    break;
                Sleep(50);
            }
        }
        // 子进程 stdout/stderr 落盘：安装期关联是否真执行、残余几项、是否弹设置页可查
        std::wstring assocLog = fcc::utf8ToWide(installerTempRoot() + "/assoc.log");
        int rcAuto = runFccExeLogged(dirW,
                                     std::wstring(L"--set-auto-associate=") + (o.assoc ? L"1" : L"0"),
                                     assocLog.c_str());
        LOGD("[selfinst] --set-auto-associate rc=%d (%.0fms)\n", rcAuto,
                 (nowSec() - tAssoc0) * 1000.0);
        if (o.assoc) {
            // 提取已完成: 包内含 libmpv-2.dll → plugins/ 下必然在位
            const bool vmOn = mpvfetch::dllPresentIn(
                fcc::pathToUtf8(dir / "plugins"));
            double t1 = nowSec();
            int rcAssoc = -1;
            if (vmOn) {
                rcAssoc = runFccExeLogged(dirW, L"--associate_file_types", assocLog.c_str());
            } else {
                std::wstring arg = L"--associate_file_types=";
                bool first = true;
                for (const auto& e : getImageExts()) {  // ".jpg" → "jpg"
                    if (!first) arg += L',';
                    first = false;
                    std::string s = (!e.empty() && e[0] == '.') ? e.substr(1) : e;
                    arg += fcc::utf8ToWide(s);
                }
                rcAssoc = runFccExeLogged(dirW, arg, assocLog.c_str());
            }
            LOGD("[selfinst] --associate_file_types rc=%d (%.0fms)\n", rcAssoc,
                     (nowSec() - t1) * 1000.0);
        } else {
            double t1 = nowSec();
            int rcUn = runFccExeLogged(dirW, L"--unassociate_file_types", assocLog.c_str());
            LOGD("[selfinst] --unassociate_file_types rc=%d (%.0fms)\n", rcUn,
                     (nowSec() - t1) * 1000.0);
        }
        timing.phase(PH_ASSOC, (nowSec() - tAssoc0) * 1000.0);
        setProg(st, plan.e[PH_ASSOC], nullptr, -1, nullptr, nullptr);
    }

    // 6. 快捷方式 + 卸载注册表(不写 Software\FanSeeSee 热键注册表 —
    //    热键默认配置由 fcc 首启自身处理)
    {
        double tSc0 = nowSec();
        setProg(st, plan.b[PH_SHORTCUT], kStepShortcut, -1,
                _("正在创建快捷方式与卸载信息..."));
        // 图标: 优先安装目录 fcc.ico, 不存在则用主程序
        std::wstring ico = dirW + L"\\fcc.ico";
        if (GetFileAttributesW(ico.c_str()) == INVALID_FILE_ATTRIBUTES)
            ico = dirW + L"\\" + appname::kMainExeW;
        std::wstring exe = dirW + L"\\" + appname::kMainExeW;
        bool isZh = I18n::instance().currentLanguageCode() == "zh_CN";
        const wchar_t* appName = isZh ? L"\u98ce\u5439\u5439" : L"Fan See See";
        // 桌面快捷方式
        wchar_t deskW[MAX_PATH];
        if (o.desktop && SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY,
                                                    nullptr, 0, deskW)))
            mkLnk(exe, std::wstring(deskW) + L"\\" + appName + L".lnk", ico);
        // 开始菜单
        wchar_t smW[MAX_PATH];
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROGRAMS, nullptr, 0, smW))) {
            std::wstring smDir = std::wstring(smW) + L"\\fcc";
            CreateDirectoryW(smDir.c_str(), nullptr);
            mkLnk(exe, smDir + L"\\" + appName + L".lnk", ico);
        }
        // 卸载注册表(仅当安装了 uninstall.exe)
        if (GetFileAttributesW((dirW + L"\\uninstall.exe").c_str()) !=
            INVALID_FILE_ATTRIBUTES) {
            HKEY k;
            RegCreateKeyExW(HKEY_CURRENT_USER,
                            L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\FanSeeSee",
                            0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr);
            std::wstring unExe = dirW + L"\\uninstall.exe";
            std::wstring un = L"\"" + unExe + L"\" --uninstall";
            std::wstring di = exe + L",0";
            std::wstring ver = fcc::utf8ToWide(FCC_VERSION_STR);
            std::wstring dn = std::wstring(appName) + L" " + ver;
            RegSetValueExW(k, L"DisplayName", 0, REG_SZ, (BYTE*)dn.c_str(),
                           (DWORD)((dn.size() + 1) * 2));
            RegSetValueExW(k, L"UninstallString", 0, REG_SZ, (BYTE*)un.c_str(),
                           (DWORD)((un.size() + 1) * 2));
            RegSetValueExW(k, L"InstallLocation", 0, REG_SZ, (BYTE*)dirW.c_str(),
                           (DWORD)((dirW.size() + 1) * 2));
            RegSetValueExW(k, L"DisplayIcon", 0, REG_SZ, (BYTE*)di.c_str(),
                           (DWORD)((di.size() + 1) * 2));
            RegSetValueExW(k, L"Publisher", 0, REG_SZ, (BYTE*)L"Feng", 10);
            DWORD one = 1;
            RegSetValueExW(k, L"NoModify", 0, REG_DWORD, (BYTE*)&one, 4);
            RegSetValueExW(k, L"NoRepair", 0, REG_DWORD, (BYTE*)&one, 4);
            RegCloseKey(k);
        }
        timing.phase(PH_SHORTCUT, (nowSec() - tSc0) * 1000.0);
        setProg(st, plan.e[PH_SHORTCUT], nullptr, -1, nullptr, nullptr);
    }


    // (#11703风主令) 缩略图注册(UAC)独立线程收尾汇合。
    // (#3435) 记账=线程内实际执行时长(见发起处注释 — 墙钟口径曾把主线
    // cache 的 15min 计入 shellext, 误呈"与编译同级瓶颈")。
    if (shellExtRun) {
        shellExtTh.join();
        timing.phase(PH_SHELLEXT, shellExtExecMs);
    }

    // 8. #3443 特效级别固定高 + 动态模式默认档持久化 — 幂等合并进 <dir>\fcc.json
    // 特效级别不再由安装器设定(固定高 fx=3, 任何逻辑不改级别); 动态模式按安装期
    // 实测帧率定档: <30静态 / 30~60节能 / >60动态(aq安装期采集窗口均值)。
    // (#16783风主令) 每次安装都重新定档(帧率变化/硬件升级后重装自动修正)。
    {
        writeDefaultFxQuality(dir); // 特效固定高+固定开启(#16781)
        // 动态模式默认档: 安装期实测帧率均值(aq::installerAvgFps) → 档位映射
        const double instFps = aq::installerAvgFps();
        int dynMode;
        if (instFps <= 0.0)       dynMode = 2;  // 无数据 → 动态(正常)
        else if (instFps < 30.0)  dynMode = 0;  // <30 静态
        else if (instFps <= 60.0) dynMode = 1;  // 30~60 节能
        else                      dynMode = 2;  // >60 动态
        // (#16991) Intel UHD630及以下集显: 强制节能档封顶。安装期实测帧率
        // 在弱iGPU上可能虚高(轻场景/瞬时), fps定档无法识别弱卡 → 按GPU型号
        // 兜底: 弱Intel集显 dynMode>1(动态)一律压到节能(静态档保留)。
        if (detectWeakIntelIgpu() && dynMode > 1) {
            dynMode = 1;
            LOGI("[selfinst] 检出Intel UHD630及以下集显 → 动态模式强制节能档\n");
        }
        LOGI("[selfinst] 动态模式定档: 安装期实测帧率=%.1ffps → 档位=%d"
             "(0静态/1节能/2动态)\n", instFps, dynMode);
        writeDefaultDynamicMode(dir, dynMode);
    }

    // (#11420) 耗时记录将随 TimingFin 落 <dir>\install_timing.bin —
    // 本次安装未从尾部提取过该文件则补录卸载清单(提取过的已在清单内;
    // #2624 补录插入哨兵之前 — 包域文件, 卸载需删除)
    if (!hasTailFile("install_timing.bin")) {
        std::error_code mec;
        if (fs::exists(dir / "uninstall_manifest.txt", mec))
            appendBeforeManifestSentinel(
                fcc::pathToUtf8(dir / "uninstall_manifest.txt"),
                "install_timing.bin");
    }

    setProg(st, 1.0f, kStepDone);
    // (#12413 风主令) 安装成功遥测: install_ok 事件（异步尽力, 服务端幂等）
    {
        std::string langCode = I18n::instance().currentLanguageCode();
        pay::site::telemetrySendAsync("install_ok", FCC_VERSION_STR, langCode.c_str());
    }
    // (#2800 风主令) 分享程序安装上报: 本安装器尾部 manifest 携带分享者令牌
    // （可逆加密，禁 ident 明文）→ 上报一次成功分享（服务端安装者全局唯一
    // 终身去重防刷）。官方安装包无 share/ 条目，readFile 失败即 no-op。
    {
        std::vector<uint8_t> mf;
        if (selfinst::readFile("share/manifest.json", mf)) {
            try {
                auto man = nlohmann::json::parse(mf.begin(), mf.end());
                std::string sharerTok = man.is_object()
                    ? man.value("sharer", std::string()) : std::string();
                if (!sharerTok.empty())
                    pay::site::shareReportAsync(sharerTok.c_str());
            } catch (...) {
                LOGW("[安装] share/manifest.json损坏, 跳过分享上报\n");
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        st.done = true;
        st.ok = true;
    }
}

// ============================================================================
// 安装向导窗口(g_wizardActive 时由 selfInstWizardHook 在 ##fcc End 后绘制)
// ============================================================================
// 安装向导窗口(g_wizardActive 时由 selfInstWizardHook 在 ##fcc End 后绘制)
// 标准 ImGui 窗口; 页面: 0=License(开源许可) 1=Options(选项) 2=Installing 3=Done
// 纯流式布局(参照声浪面板方式):
//   - 无 SetCursorScreenPos/PushClipRect 手动坐标, 控件全部自动对齐
//   - 窗口宽度按实测文本自适应(CalcTextSize), 不依赖固定像素
//   - 窗口名"###SelfInstWizard"不在 platform_win32.cpp:473 排除表 →
//     窗口矩形自动并入命中区域(hitRgn), input_handler 拖拽豁免同款生效;
//     窗口之外鼠标事件照常穿透到桌面(不做全屏拦截)!
// ============================================================================
static InstallOpts g_opts;
static InstallState g_inst;
static std::thread g_installTh;

// (#2573) 完成页"清理显卡着色器缓存"勾选框(默认勾选)。仅当本进程设备创建
// 耗时>300ms才显示 — NV驱动设备创建时按映像名加载/校验per-app缓存分区,
// 多年积累才有此代价(改名实验: 同探针名=fcc.exe~1540ms vs 新名178ms);
// 新机快=无积累可清, 不打扰。静默安装默认行为一致(执行cleanGpuDriverCache)。
static bool g_cleanGpuCache = true;
static bool cleanCacheRowShow() {
    return g_fccDevCreateMs > 300.0;  // 全局声明在self_installer.cpp(命名空间外)
}

// (#10358) 视频/音乐关联选项的可用性 — 包内自带 libmpv-2.dll(#2583 打包
// 进尾部, 安装提取后必有)或目标安装目录已有(升级安装)。目录无 dll 的
// 残缺包(兜底场景)隐藏视频/音乐组。每 0.5s 一次磁盘检查(改目录即时跟随)。
static bool wizardVideoMusicAvail() {
    if (hasTailFile("plugins/libmpv-2.dll")) return true;
    static double s_lastChk = -10.0;
    static bool s_cached = false;
    double now = ImGui::GetTime();
    if (now - s_lastChk >= 0.5) {
        s_lastChk = now;
        std::error_code ec;
        s_cached = fs::exists(fs::path(installDirW(g_opts.customDir)) /
                                  L"plugins" / L"libmpv-2.dll",
                              ec) &&
                   !ec;
    }
    return s_cached;
}

// (#11703风主令) libmpv 可用 → 视频/音乐文件关联默认全部勾选:
// 与逐条勾选同一"即时写注册表"单一真值机制(安装线程按注册表刷新到安装后
// exe)。on=整组注册(interactive=false — 默认勾选不弹系统设置引导页);
// off=仅解除当前指向 fcc.* 的项(不动其他应用关联)。
static void wizardVmAssocSetAll(bool on) {
    if (on) {
        const std::string exePath = getFccExePath();
        registerVideoFileAssociationsAsync(exePath, false);
        registerMusicFileAssociationsAsync(exePath, false);
    } else {
        for (const auto& e : getVideoExts())
            if (isExtAssociatedWithFcc(e)) unregisterOneExtension(e);
        for (const auto& e : getMusicExts())
            if (isExtAssociatedWithFcc(e)) unregisterOneExtension(e);
    }
}


static void wizardCloseWizard() {
    g_wizardActive = false;
    g_wizardPage = 0;
    // 安装线程若仍在跑(用户取消/装完关闭), detach 让其后台完成:
    // 只写安装目录文件, 不引用本UI状态, 进程退出时自然回收。
    if (g_installTh.joinable())
        g_installTh.detach();
}

// (#2344) 启动安装 — 选项页[安装]按钮 / 硬件性能不足确认框[继续安装]
// 共用: 进入安装中页 + 重置状态 + 后台线程执行
static void startWizardInstall() {
    g_wizardPage = 2;
    // 逐字段重置(operator= 为空实现)
    {
        std::lock_guard<std::mutex> lk(g_inst.mtx);
        g_inst.progress = 0;
        g_inst.step.clear();
        g_inst.tStep0 = 0;
        g_inst.stepFrac = -1;
        g_inst.detail.clear();
        g_inst.hint.clear();
        g_inst.bgUac.clear();
        g_inst.done = false;
        g_inst.ok = false;
        g_inst.error.clear();
    }
    g_installTh = std::thread(installThread, g_opts, &g_inst, false);
}

// 开源许可页文本(显示【完整 LICENSE 文件内容】而非内置概要,
// 带滚动条的只读文本框展示)。
// 数据源(与 makeInstaller 打包源同构):
//   ①安装程序版: 自身尾部文件表中的 LICENSE(必然存在 — CMake installer
//     staging 复制 LICENSE, --installer 打包收集)
//   ②磁盘 exe 目录的 LICENSE(开发树回退: 向上最多3级查找仓库根,
//     与 self_installer.cpp makeInstaller 的回退逻辑一致)
//   ③全部失败: 内置概要文本兜底(保证协议页永远有内容可显示)。
// 进程内首次调用惰性加载一次, 后续直接返回缓存。
// 非中文语言同样显示完整原文(LICENSE 本身即中英双语全文, 无需翻译)。

// 静默安装(/S 参数 — install.bat 静默装到 %LOCALAPPDATA%\FanSeeSee):
// 与 GUI 向导共用 installThread(默认全选项), 同步等待完成。
// 返回 0=成功, 1=非安装版, 2=安装失败。console 输出结果(静默场景可见)。
int silentInstall(bool fxUnlock) {
    if (!isInstallerMode()) {
        cliPrint("%s", _("错误: /S 静默安装仅适用于安装程序版\n"));
        return 1;
    }
    InstallOpts opts;  // cache/assoc/desktop/hotkey 全默认开
    // (#2354风主令) /FX = 向导"硬件性能不足"框勾选"开启特效"的命令行等效
    // (与 GUI 1839-1840 完全同语义: 默认档保持无 + 解锁运行期切换权)
    if (fxUnlock) {
        opts.fxQuality = 0;
        opts.fxUnlock = true;
    }
    InstallState st;
    std::thread th(installThread, opts, &st, true);
    th.join();
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        if (!st.ok) {
            cliPrint("%s", st.error.c_str());
            return 2;
        }
    }
    cliPrint("%s", _("安装完成！\n"));
    // (#2573风主令·自锁根修) 静默场景同门槛; 清理前先关本进程D3D设备
    // (在世则驱动持有本映像名条目=白清, 17:52实测跳过自有条目)
    if (cleanCacheRowShow())
        cleanGpuDriverCacheAfterDeviceRelease();
    return 0;
}

// PolyForm Noncommercial 1.0.0 全文（LICENSE 文件缺失时的内置兜底；与仓库 LICENSE 一致）
static const char* kMitLicenseText =
    "PolyForm Noncommercial License 1.0.0\n"
    "<https://polyformproject.org/licenses/noncommercial/1.0.0>\n"
    "\n"
    "## Acceptance\n"
    "\n"
    "In order to get any license under these terms, you must agree to them as\n"
    "both strict obligations and conditions to all your licenses.\n"
    "\n"
    "## Copyright License\n"
    "\n"
    "The licensor grants you a copyright license for the software to do\n"
    "everything you might do with the software that would otherwise infringe\n"
    "the licensor's copyright in it for any permitted purpose. However, you\n"
    "may only distribute the software according to Distribution License and\n"
    "make changes or new works based on the software according to Changes and\n"
    "New Works License.\n"
    "\n"
    "## Distribution License\n"
    "\n"
    "The licensor grants you an additional copyright license to distribute\n"
    "copies of the software. Your license to distribute covers distributing\n"
    "the software with changes and new works permitted by Changes and New\n"
    "Works License.\n"
    "\n"
    "## Notices\n"
    "\n"
    "You must ensure that anyone who gets a copy of any part of the software\n"
    "from you also gets a copy of these terms or the URL for them above, as\n"
    "well as copies of any plain-text lines beginning with `Required Notice:`\n"
    "that the licensor provided with the software. For example:\n"
    "\n"
    "    Required Notice: Copyright Yoyodyne, Inc. (http://example.com)\n"
    "\n"
    "## Changes and New Works License\n"
    "\n"
    "The licensor grants you an additional copyright license to make changes\n"
    "and new works based on the software for any permitted purpose.\n"
    "\n"
    "## Patent License\n"
    "\n"
    "The licensor grants you a patent license for the software that covers\n"
    "patent claims the licensor can license, or becomes able to license, that\n"
    "you would infringe by using the software.\n"
    "\n"
    "## Noncommercial Purposes\n"
    "\n"
    "Any noncommercial purpose is a permitted purpose.\n"
    "\n"
    "## Personal Uses\n"
    "\n"
    "Personal use for research, experiment, and testing for the benefit of\n"
    "public knowledge, personal study, private entertainment, hobby projects,\n"
    "amateur pursuits, or religious observance, without any anticipated\n"
    "commercial application, is use for a permitted purpose.\n"
    "\n"
    "## Noncommercial Organizations\n"
    "\n"
    "Use by any charitable organization, educational institution, public\n"
    "research organization, public safety or health organization,\n"
    "environmental protection organization, or government institution is use\n"
    "for a permitted purpose regardless of the source of funding or\n"
    "obligations resulting from the funding.\n"
    "\n"
    "## Fair Use\n"
    "\n"
    "You may have \"fair use\" rights for the software under the law. These\n"
    "terms do not limit them.\n"
    "\n"
    "## No Other Rights\n"
    "\n"
    "These terms do not allow you to sublicense or transfer any of your\n"
    "licenses to anyone else, or prevent the licensor from granting licenses\n"
    "to anyone else. These terms do not imply any other licenses.\n"
    "\n"
    "## Patent Defense\n"
    "\n"
    "If you make any written claim that the software infringes or contributes\n"
    "to infringement of any patent, your patent license for the software\n"
    "granted under these terms ends immediately. If your company makes such a\n"
    "claim, your patent license ends immediately for work on behalf of your\n"
    "company.\n"
    "\n"
    "## Violations\n"
    "\n"
    "The first time you are notified in writing that you have violated any of\n"
    "these terms, or done anything with the software not covered by your\n"
    "licenses, your licenses can nonetheless continue if you come into full\n"
    "compliance with these terms, and take practical steps to correct past\n"
    "violations, within 32 days of receiving notice. Otherwise, all your\n"
    "licenses end immediately.\n"
    "\n"
    "## No Liability\n"
    "\n"
    "***As far as the law allows, the software comes as is, without any\n"
    "warranty or condition, and the licensor will not be liable to you for\n"
    "any damages arising out of these terms or the use or nature of the\n"
    "software, under any kind of legal claim.***\n"
    "\n"
    "## Definitions\n"
    "\n"
    "The **licensor** is the individual or entity offering these terms, and\n"
    "the **software** is the software the licensor makes available under\n"
    "these terms. **You** refers to the individual or entity agreeing to\n"
    "these terms. **Your company** is any legal entity, sole proprietorship,\n"
    "or other kind of organization that you work for, plus all organizations\n"
    "that have control over, are under the control of, or are under common\n"
    "control with that organization. **Control** means ownership of\n"
    "substantially all the assets of an entity, or the power to direct its\n"
    "management and policies by vote, contract, or otherwise. Control can be\n"
    "direct or indirect. **Your licenses** are all the licenses granted to\n"
    "you for the software under these terms.\n";

// (#16312/#16316 风主令) 开源许可(PolyForm Noncommercial)完整标准 i18n — 安装/分享向导许可页与
// 设置 About 页共用。许可为英文标准文本，各语言原样展示完整 LICENSE 全文
// （开源界通行做法：许可条款以英文原文为准，不做翻译以避免法律歧义）。
// LICENSE 文件本体即 PolyForm Noncommercial 全文（含中英导读）。
const std::string& userAgreementText() {
    static std::string s_text;
    static std::string s_lang;   // 组装语言(空=未组装)
    const std::string lang = I18n::instance().currentLanguageCode();
    if (!s_text.empty() && s_lang == lang) return s_text;
    s_lang = lang;
    // LICENSE 全文: 安装程序版自身尾部文件表 → 磁盘 exe 旁+向上6级
    // (开发树 build\Release → 仓库根) → 内置 PolyForm Noncommercial 全文兜底
    std::string licFull;
    {
        std::vector<uint8_t> data;
        if (readFile("LICENSE", data) && !data.empty())
            licFull.assign((const char*)data.data(), data.size());
    }
    if (licFull.empty()) {
        std::vector<uint8_t> data;
        wchar_t wexe[MAX_PATH * 4];
        DWORD n = GetModuleFileNameW(nullptr, wexe, MAX_PATH * 4);
        if (n > 0 && n < MAX_PATH * 4) {
            fs::path q = fs::path(wexe).parent_path();
            std::error_code ec;
            for (int up = 0; up < 6; up++) {
                fs::path cand = q / "LICENSE";
                if (fs::exists(cand, ec) && fs::is_regular_file(cand, ec)) {
                    std::ifstream f(cand, std::ios::binary | std::ios::ate);
                    if (f) {
                        auto sz = f.tellg();
                        if (sz > 0 && sz < (std::streamoff)(16 << 20)) {
                            f.seekg(0);
                            data.resize((size_t)sz);
                            f.read((char*)data.data(), (std::streamsize)sz);
                            if (f.good() || f.eof())
                                licFull.assign((const char*)data.data(),
                                               data.size());
                        }
                    }
                }
                q = q.parent_path();
            }
        }
    }
    if (licFull.empty()) licFull = kMitLicenseText;
    s_text = licFull;
    LOGD("[wiz] license 组装: lang=%s licFull=%zu\n", lang.c_str(), s_text.size());
    return s_text;
}

static const char* licenseText() {
    return userAgreementText().c_str();
}

// (#2219) 旋转弧 spinner — DrawList 分段直绘尾部渐隐, 不依赖字体 glyph。
static void drawSpinner(ImDrawList* dl, const ImVec2& c, float radius,
                        float thickness, double t) {
    const int segs = 12;
    const float sweep = 2.3f;   // 弧总张角(弧度)
    float a0 = (float)fmod(t * 3.6, 6.2831853);
    for (int i = 0; i < segs; i++) {
        float f0 = (float)i / segs, f1 = (float)(i + 1) / segs;
        float fade = 1.0f - f0;   // 头亮尾暗(方向感)
        dl->PathArcTo(c, radius, a0 + sweep * f0, a0 + sweep * f1, 8);
        dl->PathStroke(IM_COL32(120, 175, 255, (int)(235 * fade)), 0,
                       thickness);
    }
}

// (#2219) 秒 → "mm:ss" / "h:mm:ss"(已用时长显示)
static void fmtDur(char* buf, size_t n, double sec) {
    if (sec < 0) sec = 0;
    int total = (int)(sec + 0.5);
    if (total >= 3600)
        snprintf(buf, n, "%d:%02d:%02d", total / 3600, (total / 60) % 60,
                 total % 60);
    else
        snprintf(buf, n, "%02d:%02d", total / 60, total % 60);
}

// (#2219) 预计剩余时长文案: <60s 按秒, 否则按分钟(保守向上取整)
static std::string fmtEta(double sec) {
    if (sec < 0) sec = 0;
    char buf[96];
    if (sec < 60.0)
        snprintf(buf, sizeof(buf), _("预计还需约 %d 秒"), (int)(sec + 0.9));
    else
        snprintf(buf, sizeof(buf), _("预计还需约 %d 分钟"),
                 (int)(sec / 60.0 + 0.9));
    return buf;
}

// 弹性推底 + 底部【居中】按钮行: 所有页按钮统一底部居中。
// grow = 按钮行总宽(含间距); 调用前 cursor 已在内容流末尾。
// 弹簧: availH-btnH-ItemSpacing.y(Dummy 项后 ImGui 自动加一次 ItemSpacing,
// 不扣除会恒定溢出4px), 水平居中。
static void wizardBottomButtons(float btnH, float rowW) {
    ImGuiStyle& st = ImGui::GetStyle();
    float availH = ImGui::GetContentRegionAvail().y - st.ItemSpacing.y;
    if (availH > btnH)
        ImGui::Dummy(ImVec2(0, availH - btnH));  // 弹性弹簧: 推到底部
    float avail = ImGui::GetContentRegionAvail().x;
    if (rowW < avail)
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - rowW) * 0.5f);
}

static void drawWizardOverlay(const GuiL10n& L, float cw, float chh) {
    // 安装完成检测(Installing → Done)
    if (g_wizardPage == 2) {
        std::lock_guard<std::mutex> lk(g_inst.mtx);
        if (g_inst.done) {
            g_wizardPage = 3;
            LOGI("[wiz] 安装结束: ok=%d err=%s\n", (int)g_inst.ok,
                     g_inst.ok ? "-" : g_inst.error.c_str());
        }
    }

    // ---- 窗口尺寸: 宽度/高度都按【当前页】实测内容自适应 ----
    // 窗口高度=内容高度 → 永不出现滚动条; 内容变化/语言切换即时跟随。
    // 高度策略: 页面切换时按内容精确计算(SetWindowSize+SetWindowPos 每次生效),
    // 非首帧用 ImGui::SetWindowSize 覆盖(NoResize 用户不可拖改, 无冲突)。
    ImGuiStyle& st = ImGui::GetStyle();
    float fontH = ImGui::GetTextLineHeight();
    float cbH = st.FramePadding.y * 2.0f + fontH;  // checkbox/按钮行高

    // 宽度: 最长文本x2 + 余量,
    // 上限屏幕。宽了关联区块每行扩展名翻倍 → 行数减半 → 选项页高度自然减半。
    float maxTextW = 0;
    for (const char* t : {L.licTitle, L.optCache, L.optAssoc, L.optDesktop,
                          L.optDir, L.btnInstall, L.btnCancel, L.licAgree,
                          L.installing}) {
        float w = ImGui::CalcTextSize(t).x;
        if (w > maxTextW) maxTextW = w;
    }
    float needW = (maxTextW + fontH * 1.5f /*勾选框*/ +
                   st.ItemInnerSpacing.x + dpii(160) /*关联区余量*/) * 2.0f +
                  st.WindowPadding.x * 2.0f;
    float pw = (std::min)(needW, cw - (float)dpii(32));
    float contentW = pw - st.WindowPadding.x * 2.0f;

    // 各页内容高度(精确, 逐行同源模拟; +titleH 标题栏, 宁多勿少防滚动条):
    float titleH = fontH + st.FramePadding.y * 2.0f;  // 窗口标题栏
    float btnH0 = cbH;                                 // 底部按钮行高
    // ---- 开源许可页: 完整 LICENSE 全文 → 带滚动条的只读文本框 ----
    // 固定高度 child 滚动区(渲染同款公式), 高度恒定可预期
    // (全文数百行, CalcTextSize 估高会把窗口撑到屏幕上限)。
    // 渲染占位 = titleH + winPadY*2 + fontH(标题) + Separator + ItemSpacing +
    //            licChildH(固定) + ItemSpacing + btnH + 安全余量
    const float licChildH = (float)dpii(300);  // 协议滚动区固定高
    float phLic = titleH + st.WindowPadding.y * 2.0f + fontH +
                  (st.FramePadding.y * 2.0f + st.ItemSpacing.y) /*Separator*/ +
                  st.ItemSpacing.y + licChildH + st.ItemSpacing.y +
                  btnH0 + fontH /*安全余量*/;
    // (#10358) 视频/音乐组可用性: 高度模拟与渲染传同一判定值(必须一致)
    bool vmAvail = wizardVideoMusicAvail();
    float assocH = g_opts.assoc
                       ? calcFileAssociationSectionHeight(contentW - 16.0f,
                                                          &vmAvail) +
                             st.ItemSpacing.y /*Separator*/ + fontH +
                             st.ItemSpacing.y /*"文件关联"标题*/ + dpii(16) /*余量*/
                       : 0;
    float phOpts = titleH + st.WindowPadding.y * 2.0f +
                   4 * (cbH + st.ItemSpacing.y) /*4个checkbox(含缩略图开关)*/ +
                   (st.ItemSpacing.y + st.FramePadding.y * 2.0f /*Separator*/ +
                    fontH + st.ItemSpacing.y /*安装目录标题*/ +
                    cbH + st.ItemSpacing.y /*输入行*/ +
                    fontH + st.ItemSpacing.y /*路径校验提示行(常驻防跳变)*/) +
                   (g_opts.assoc ? st.ItemSpacing.y + assocH : 0) +
                   btnH0 /*按钮行*/;
    // ---- 进度页高度: spinner标题行 + Dummy(10) + bar(18) + step + detail
    // + 已用/预计 + hint(可两行wrap) + bgUac — 渲染序列逐项同源; hint 按
    // 2 行估(宁多勿少, 矮了会出滚动条)。
    float spD = fontH * 1.5f;   // spinner 直径(与渲染处一致)
    float phMid = titleH + st.WindowPadding.y * 2.0f +
                  spD + st.ItemSpacing.y +
                  dpii(10) + st.ItemSpacing.y +
                  dpii(18) + st.ItemSpacing.y +
                  fontH + st.ItemSpacing.y /*step*/ +
                  fontH + st.ItemSpacing.y /*detail*/ +
                  fontH + st.ItemSpacing.y /*已用/预计*/ +
                  fontH * 2.0f + st.ItemSpacing.y /*hint(≤2行)*/ +
                  fontH + st.ItemSpacing.y /*bgUac(#11703)*/ +
                  cbH + dpii(8) /*余量*/;
    float phDone = titleH + st.WindowPadding.y * 2.0f +
                   ImGui::CalcTextSize(L.doneDesc, nullptr, false, contentW).y +
                   st.ItemSpacing.y + dpii(16) + cbH /*完成页(标题+描述一行合并)*/ +
                   (cleanCacheRowShow() ? st.ItemSpacing.y + cbH
                                        : 0.0f);  // (#2573) 清理勾选框行(仅显示时占高)
    // ---- 三窗口(开源许可/选项/进度/完成)统一尺寸位置 ----
    // 高度取各页【最大值】(选项页含关联区块最高) → 翻页时窗口大小位置完全
    // 不变(视觉上同一窗口翻页); 内容不足的页(进度/完成)已有垂直居中布局。
    float ph = (std::max)({phLic, phOpts, phMid, phDone});
    ph += dpii(12);  // 安全余量: 公式比渲染略少(圆整/间距累积) → 补足防溢出
    float phMax = chh - (float)dpii(32);
    if (ph > phMax) ph = phMax;
    ph = (std::max)(ph, (float)dpii(160));
    // 位置: 相对【图片】居中(图片会移动/缩放 → 每帧计算),
    // 用户拖动标题栏后尊重用户位置 — 检测逻辑见 Begin 之后的
    // SetWindowPos/SetWindowSize 块(声浪面板同款)。
    static float s_wizLastSetX = -1e9f, s_wizLastSetY = -1e9f;
    static bool s_wizUserMoved = false;
    static int s_wizPrevActiveFrame = -1;  // 向导上次活跃的 wizard-serial
    // 图片中心(每帧取当前 AABB; 无图片回退屏幕中心)
    float imgX, imgY, imgW, imgH;
    g_viewer.displayQuadAABB(imgX, imgY, imgW, imgH);
    float ctrX = (imgW > 0 && imgH > 0) ? imgX + imgW * 0.5f : cw * 0.5f;
    float ctrY = (imgW > 0 && imgH > 0) ? imgY + imgH * 0.5f : chh * 0.5f;
    ImVec2 winPos(ctrX - pw * 0.5f, ctrY - ph * 0.5f);
    // 边界夹取: 窗口完整保持在屏幕内
    if (winPos.x < dpii(8)) winPos.x = (float)dpii(8);
    if (winPos.y < dpii(8)) winPos.y = (float)dpii(8);
    if (winPos.x + pw > cw - dpii(8)) winPos.x = cw - pw - (float)dpii(8);
    if (winPos.y + ph > chh - dpii(8)) winPos.y = chh - ph - (float)dpii(8);
    ImGui::SetNextWindowPos(winPos, ImGuiCond_Appearing);
    ImGui::SetNextWindowSize(ImVec2(pw, ph), ImGuiCond_Always);
    ImGuiWindowFlags wflags = ImGuiWindowFlags_NoCollapse |
                              ImGuiWindowFlags_NoResize |
                              ImGuiWindowFlags_NoSavedSettings |
                              ImGuiWindowFlags_NoScrollbar;  // 外层永不滚动
    if (!ImGui::Begin(_("安装选项###SelfInstWizard"), nullptr, wflags)) {
        ImGui::End();
        return;
    }

    // ── 位置/尺寸管理(Begin 之后同帧 Set*, 声浪面板同款 → 100%生效) ──
    // SetNextWindowPos(Always) 帧间会被 ImGui 内部状态竞争覆盖(实测偏移);
    // Begin 后 SetWindowPos/SetWindowSize 直接写当前窗口, 无竞争。
    // 拖动检测: 记录上次设置位置, 实际≈上次 = 无人拖动 → 跟随图片居中;
    // 偏离>10px 或 ImGui 正在拖本窗口 → 用户接管, 不再覆盖。
    {
        ImGuiWindow* wizW = ImGui::GetCurrentWindow();
        if (g_wizSerial != s_wizPrevActiveFrame) {  // 新开向导 → 重置跟随
            s_wizPrevActiveFrame = g_wizSerial;
            s_wizUserMoved = false;
            s_wizLastSetX = -1e9f;
            s_wizLastSetY = -1e9f;
        }
        if (GImGui->MovingWindow == wizW) {
            s_wizUserMoved = true;
        } else if (!s_wizUserMoved) {
            // 仅当鼠标左键按住时才检测位置偏移(真拖动必按住左键;
            // 安装完成瞬间图片AABB跳变全屏一帧 → winPos 跟跳, 不按鼠标
            // 不算用户拖动, 下一帧恢复跟随, 不误停!)
            if (s_wizLastSetX > -1e8f && ImGui::IsMouseDown(0)) {
                float dx = wizW->Pos.x - s_wizLastSetX;
                float dy = wizW->Pos.y - s_wizLastSetY;
                if (dx * dx + dy * dy > 100.0f)  // >10px = 用户拖动
                    s_wizUserMoved = true;
            }
            if (!s_wizUserMoved) {
                ImGui::SetWindowPos(winPos);
                ImGui::SetWindowSize(ImVec2(pw, ph));
                s_wizLastSetX = winPos.x;
                s_wizLastSetY = winPos.y;
            }
        }
    }

    if (g_wizardPage == 0) {
        // ---- 开源许可页: 完整 LICENSE 全文, 带滚动条的只读文本框 ----
        ImGui::TextUnformatted(L.licTitle);
        ImGui::Separator();
        float btnH = st.FramePadding.y * 2.0f + fontH;
        // 只读滚动文本框: child + 边框 + 自动滚动条(ImGui 1.92 新式
        // BeginChild(名, 尺寸, ImGuiChildFlags_Borders); 1.90 老式第三参
        // bool border 已废除)。child 内 TextWrapPos 自适应换行; 全文数百行
        // 在框内滚动阅读, 不再撑高窗口。
        // 高度自适应窗口: 窗口高度由各页最大值决定(选项页含关联
        // 区块最高), 协议页 child 填满【标题下方→按钮行上方】的全部剩余
        // 空间 → 无空白, 文本框随窗口大小自适应; 极端矮窗下限 dpii(100)。
        float availH2 = ImGui::GetContentRegionAvail().y;
        float needBelow = btnH + st.ItemSpacing.y;  // 底部按钮行 + 间距
        float licChildH2 = availH2 - needBelow;
        if (licChildH2 < (float)dpii(100))
            licChildH2 = (float)dpii(100);
        if (ImGui::BeginChild("##license_fulltext",
                              ImVec2(0.0f, licChildH2),
                              ImGuiChildFlags_Borders)) {
            ImGui::PushTextWrapPos(0.0f);  // 0 = 按当前内容宽换行
            ImGui::TextUnformatted(licenseText());
            ImGui::PopTextWrapPos();
        }
        ImGui::EndChild();
        // 按钮行: 弹性推底 + 右对齐 [退出|同意并继续]
        float wExit = ImGui::CalcTextSize(L.licDecline).x + st.FramePadding.x * 2.0f;
        float wAgree = ImGui::CalcTextSize(L.licAgree).x + st.FramePadding.x * 2.0f;
        float minBtn = (float)dpii(110);
        wExit = (std::max)(wExit, (float)minBtn);
        wAgree = (std::max)(wAgree, (float)minBtn);
        wizardBottomButtons(btnH, wExit + wAgree + st.ItemSpacing.x);
        if (ImGui::Button(L.licDecline, ImVec2(wExit, btnH))) {
            wizardCloseWizard();  // 不同意 → 关闭向导回主界面
        }
        ImGui::SameLine();
        if (ImGui::Button(L.licAgree, ImVec2(wAgree, btnH))) {
            g_licenseAgreed = true;
            g_wizardPage = 1;  // 同意 → 选项页
        }
    } else if (g_wizardPage == 1) {
        // ---- 选项页(纯流式, 控件全部左对齐) ----
        // (#11703风主令) libmpv 可用(包内自带/目录已有) → 视频/音乐关联
        // 选项默认显示且默认全部勾选: 区块可见(vmAvail)时首次渲染执行一次
        // "全选"(即时写注册表=单一真值, 与逐条勾选同一机制; interactive=
        // false — 默认勾选不弹系统设置引导页; 安装线程按注册表刷新到安装后
        // exe)。会话内不重复, 用户后续手动改判保持。
        // (#2583) "下载视频解码组件"选项已废除 — dll 打包进尾部, 提取即有。
        static int s_vmDefSerial = -1;
        if (g_opts.assoc && vmAvail &&
            s_vmDefSerial != g_wizSerial) {
            s_vmDefSerial = g_wizSerial;
            wizardVmAssocSetAll(true);
        }
        ImGui::Checkbox(L.optCache, &g_opts.cache);
        if (ImGui::IsItemHovered()) uiTip("%s", L.optCacheTip);
        ImGui::Checkbox(L.optAssoc, &g_opts.assoc);
        ImGui::Checkbox(L.optDesktop, &g_opts.desktop);
        // 缩略图总开关(单开关, 不做按格式选择) — 唯一需要管理员权限的步骤,
        // #10254: 提示行明示"会弹 UAC", 用户在勾选时就预期到弹窗。
        ImGui::Checkbox(L.optThumbExt, &g_opts.thumbExt);
        if (ImGui::IsItemHovered())
            uiTip("%s\n%s", L.optThumbExtTip, L.optThumbExtUac);

        // ---- 安装目录: 输入框 + 浏览按钮 ----
        ImGui::Separator();
        ImGui::TextUnformatted(L.optDir);
        {
            float btnH2 = ImGui::GetFrameHeight();
            float wBrowse = ImGui::CalcTextSize(L.browse).x +
                            st.FramePadding.x * 2.0f + dpii(16);
            float inputW = ImGui::GetContentRegionAvail().x - wBrowse -
                           st.ItemSpacing.x;
            static char s_dirBuf[1024];
            if (s_dirBuf[0] == '\0') {
                std::wstring def = installDirW();
                std::string u8 = fcc::pathToUtf8(fs::path(def));
                snprintf(s_dirBuf, sizeof(s_dirBuf), "%s", u8.c_str());
            }
            ImGui::SetNextItemWidth(inputW);
            ImGui::InputText("###installdir", s_dirBuf, sizeof(s_dirBuf));
            bool dirOk = true;
            {
                fs::path ip = fcc::utf8ToPath(s_dirBuf);
                std::error_code ec2;
                // 合法: 绝对路径且父目录存在(根目录如 D:\ parent 为空 → 视为存在)
                if (!ip.empty() && !ip.is_absolute()) dirOk = false;
                if (dirOk && !ip.empty() && !ip.parent_path().empty() &&
                    !fs::exists(ip.parent_path(), ec2))
                    dirOk = false;
            }
            ImGui::SameLine();
            if (!dirOk && s_dirBuf[0])
                ImGui::TextDisabled("%s", _("路径无效，将使用默认目录"));
            if (ImGui::Button(L.browse, ImVec2(wBrowse, btnH2))) {
                // IFileDialog FOS_PICKFOLDERS 选目录(现代 Vista+ 方式)
                // COM: S_FALSE=线程已初始化(同样需配对Uninit);
                //      RPC_E_CHANGED_MODE=已按其他模式初始化 → 跳过Uninit
                HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                bool needUninit = SUCCEEDED(hrCo);
                // 模态期间帧循环暂停: 守卫代打主线程心跳(防误报"卡死")
                watchdog::ModalDialogGuard modalGuard;
                IFileOpenDialog* fd = nullptr;
                if (SUCCEEDED(CoCreateInstance(
                        CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                        IID_PPV_ARGS(&fd)))) {
                    DWORD opts = 0;
                    fd->GetOptions(&opts);
                    fd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM |
                                          FOS_PATHMUSTEXIST);
                    if (SUCCEEDED(fd->Show(g_hwnd))) {
                        IShellItem* sel = nullptr;
                        if (SUCCEEDED(fd->GetResult(&sel)) && sel) {
                            PWSTR p = nullptr;
                            if (SUCCEEDED(sel->GetDisplayName(
                                    SIGDN_FILESYSPATH, &p)) && p) {
                                std::string u8 = fcc::pathToUtf8(fs::path(p));
                                snprintf(s_dirBuf, sizeof(s_dirBuf), "%s",
                                         u8.c_str());
                                CoTaskMemFree(p);
                            }
                            sel->Release();
                        }
                    }
                    fd->Release();
                }
                if (needUninit) CoUninitialize();
            }
            // 输入框内容 → 安装选项(空=默认; 无效路径由 installDirW 回退)
            g_opts.customDir = s_dirBuf;
        }

        // ---- 文件关联: 复用设置窗口关联区块 ----
        // renderFileAssociationSection 首行是 SameLine(0,20) 的"自动"checkbox,
        // 需要一个前驱标题行(与设置窗口"文件关联"标题同构) → 对齐一致。
        // (#10358) 视频/音乐组随 libmpv 播放能力显隐(与上方高度模拟同判定)
        if (g_opts.assoc) {
            ImGui::Separator();
            ImGui::TextUnformatted(_("文件关联"));
            renderFileAssociationSection(nullptr, &vmAvail);  // configDirty=nullptr
        }

        // 底部按钮: 弹性推底 + 右对齐 [取消|安装], 文本自适应宽
        float btnH = st.FramePadding.y * 2.0f + fontH;
        float wCancel = (std::max)(ImGui::CalcTextSize(L.btnCancel).x +
                                       st.FramePadding.x * 2.0f, (float)dpii(110));
        float wInstall = (std::max)(ImGui::CalcTextSize(L.btnInstall).x +
                                        st.FramePadding.x * 2.0f, (float)dpii(110));
        wizardBottomButtons(btnH, wCancel + wInstall + st.ItemSpacing.x);
        if (ImGui::Button(L.btnCancel, ImVec2(wCancel, btnH))) {
            wizardCloseWizard();
        }
        ImGui::SameLine();
        if (ImGui::Button(L.btnInstall, ImVec2(wInstall, btnH))) {
            // (#3443/#16781风主令) 安装不再判断低性能硬件是否开启特效 —
            // 特效固定安装开启, 无"硬件性能不足"确认框
            g_opts.fxQuality = -1;  // 自动捕获(覆盖既往残留)
            startWizardInstall();
        }
    } else if (g_wizardPage == 2) {
        // ---- 安装中: spinner + 百分比 + 步骤 + 详情 + 已用/预计 + 提示
        float p = 0, stepFrac = -1;
        double tStep0 = 0;
        bool instDone = false;
        std::string step, detail, hint, bgUac;
        {
            std::lock_guard<std::mutex> lk(g_inst.mtx);
            p = g_inst.progress;
            step = g_inst.step;
            stepFrac = g_inst.stepFrac;
            tStep0 = g_inst.tStep0;
            detail = g_inst.detail;
            hint = g_inst.hint;
            bgUac = g_inst.bgUac;
            instDone = g_inst.done;
        }
        float availH = ImGui::GetContentRegionAvail().y;
        float spD = fontH * 1.5f;   // spinner 直径(标题行高)
        float blockH = spD + st.ItemSpacing.y + dpii(10) + st.ItemSpacing.y +
                       dpii(18) + st.ItemSpacing.y + fontH + st.ItemSpacing.y +
                       fontH + st.ItemSpacing.y + fontH + st.ItemSpacing.y +
                       fontH * 2.0f + st.ItemSpacing.y +
                       fontH + st.ItemSpacing.y /*bgUac(#11703)*/ +
                       cbH + dpii(8);   // hint(≤2行)+余量
        if (availH > blockH + dpii(24))
            ImGui::Dummy(ImVec2(0, (availH - blockH) * 0.5f));  // 垂直居中
        // 标题行居中: spinner 占位 + "正在安装..."(流式内合法对齐手段)
        float availW = ImGui::GetContentRegionAvail().x;
        float tw = ImGui::CalcTextSize(L.installing).x + spD + dpii(8);
        if (tw < availW)
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (availW - tw) * 0.5f);
        {
            ImVec2 sp0 = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(spD, spD));
            ImGui::SameLine(0, (float)dpii(8));
            // spinner 与文字垂直居中对齐
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (spD - fontH) * 0.5f);
            ImGui::TextUnformatted(L.installing);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            drawSpinner(dl,
                        ImVec2(sp0.x + spD * 0.5f, sp0.y + spD * 0.5f),
                        spD * 0.42f, dpi(2.0f), ImGui::GetTime());
        }
        ImGui::Dummy(ImVec2(0, (float)dpii(10)));
        // 进度条 + 百分比 overlay
        char pct[16];
        snprintf(pct, sizeof(pct), "%.0f%%", p * 100.0f);
        ImGui::ProgressBar(p, ImVec2(-1, (float)dpii(18)), pct);
        if (!step.empty())
            ImGui::TextDisabled("%s", _(step.c_str()));  // 显示时按当前语言翻译
        if (!detail.empty())
            ImGui::TextDisabled("%s", detail.c_str());
        // 已用时长 + 预计剩余(步骤内完成度已知且样本充足时线性外推, EWMA 平滑)
        {
            double elapsed = nowSec() - tStep0;
            if (elapsed < 0) elapsed = 0;
            // 步骤切换(或向导重开)重置平滑器
            static double s_etaSmooth = -1.0;
            static double s_etaT0 = -1.0;
            if (tStep0 != s_etaT0) {
                s_etaT0 = tStep0;
                s_etaSmooth = -1.0;
            }
            if (stepFrac >= 0.03f && elapsed > 6.0) {
                double rawEta = elapsed * (1.0 - (double)stepFrac) /
                                (double)stepFrac;
                s_etaSmooth = s_etaSmooth < 0
                                  ? rawEta
                                  : s_etaSmooth * 0.88 + rawEta * 0.12;
            }
            char el[16];
            fmtDur(el, sizeof(el), elapsed);
            char usedBuf[160];
            snprintf(usedBuf, sizeof(usedBuf), _("已用 %s"), el);
            std::string line = usedBuf;
            if (s_etaSmooth > 0) {
                line += " · ";
                line += fmtEta(s_etaSmooth);
            }
            ImGui::TextDisabled("%s", line.c_str());
        }
        if (!hint.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.62f, 0.62f, 0.62f, 1));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(hint.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }
        // (#11703风主令) 缩略图注册(UAC)独立线程并行状态行(中文键id, 显示时翻译)
        if (!bgUac.empty() && !instDone) {
            ImGui::TextDisabled("%s", _(bgUac.c_str()));
        }
    } else {
        // ---- 完成("退出"按钮退出程序) ----
        // 标题+描述合并一行: "安装完成！ 已成功安装到你的计算机。"
        float availH = ImGui::GetContentRegionAvail().y;
        const char* t = g_inst.ok ? L.done : L.failed;
        const char* desc = (!g_inst.ok && !g_inst.error.empty())
                               ? g_inst.error.c_str() : L.doneDesc;
        std::string line = std::string(t) + "  " + desc;
        float btnH = st.FramePadding.y * 2.0f + fontH;
        float lineH = ImGui::CalcTextSize(line.c_str(), nullptr, false,
                                          pw - st.WindowPadding.x * 2.0f).y;
        float blockH = lineH + dpii(16) + btnH;
        if (availH > blockH + dpii(24))
            ImGui::Dummy(ImVec2(0, (availH - blockH) * 0.5f));
        float availW = ImGui::GetContentRegionAvail().x;
        float tw = ImGui::CalcTextSize(line.c_str()).x;
        if (tw < availW)
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (availW - tw) * 0.5f);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(line.c_str());
        ImGui::PopTextWrapPos();
        // (#2573风主令·自锁根修) 清理移到主循环退出分支(设备已关)执行:
        // 本进程设备在世时驱动持有本映像名DXCache条目→设备未关前清理
        // 自有条目必失败。此处每帧刷新"退出时清理"意愿(勾选框可见+勾选),
        // 覆盖退出按钮/关窗/WM_CLOSE等全部退出路径。
        setGpuCacheCleanWish(cleanCacheRowShow() && g_cleanGpuCache);
        if (cleanCacheRowShow()) {
            float availWc = ImGui::GetContentRegionAvail().x;
            float cwBox = ImGui::CalcTextSize(L.cleanCache).x + cbH +
                          st.ItemInnerSpacing.x;
            if (cwBox < availWc)
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                                     (availWc - cwBox) * 0.5f);
            ImGui::Checkbox(L.cleanCache, &g_cleanGpuCache);
        }
        // 按钮行: 弹性推底 + 底部居中 [退出]
        float wExit = (std::max)(ImGui::CalcTextSize(L.btnExit).x +
                                     st.FramePadding.x * 2.0f, (float)dpii(140));
        wizardBottomButtons(btnH, wExit);
        if (ImGui::Button(L.btnExit, ImVec2(wExit, btnH))) {
            g_viewer.shouldExit = true;  // 退出整个程序(清理由主循环退出分支
                                         // 在设备关闭后执行, 见flushGpuCacheCleanOnExit)
        }
    }

    ImGui::End();   // 安装##selfinst 窗口结束(防 imgui Missing End)

    // 诊断探针(--debug 日志驱动验证): 每秒输出一次
    // 窗口矩形/内容高度/滚动溢出量 → 窗口自适应正确 = scroll<=0 且窗口内。
    {
        static double s_lastLog = -1.0;
        double now = ImGui::GetTime();
        if (now - s_lastLog >= 1.0) {
            s_lastLog = now;
            ImGuiWindow* w = nullptr;
            ImGuiContext& gctx = *GImGui;
            for (ImGuiWindow* win : gctx.Windows)
                if (strstr(win->Name, "###SelfInstWizard")) { w = win; break; }
            if (w) {
                float scrollMax = w->ScrollMax.y;   // >0 = 有滚动溢出!
                float contentH = w->ContentSize.y + w->WindowPadding.y * 2.0f;
                LOGD("[wiz] page=%d rect=(%.0f,%.0f %.0fx%.0f) contentH=%.0f "
                         "scrollMax=%.0f img=(%.0f,%.0f %.0fx%.0f) "
                         "disp=(%.0f,%.0f) hidden=%d skip=%d active=%d "
                         "clip=(%.0f,%.0f %.0fx%.0f) vtx=%d alpha=%.2f "
                         "totalVtx=%d frame=%llu%s\n",
                         g_wizardPage, w->Pos.x, w->Pos.y, w->Size.x, w->Size.y,
                         contentH, scrollMax,
                         imgX, imgY, imgW, imgH,
                         w->Ctx->IO.DisplaySize.x, w->Ctx->IO.DisplaySize.y,
                         (int)w->Hidden, (int)w->SkipItems, (int)w->Active,
                         w->ClipRect.Min.x, w->ClipRect.Min.y,
                         w->ClipRect.GetWidth(), w->ClipRect.GetHeight(),
                         w->DrawList->VtxBuffer.Size,
                         w->Ctx->Style.Colors[ImGuiCol_WindowBg].w,
                         ImGui::GetDrawData() ? ImGui::GetDrawData()->TotalVtxCount : -1,
                         (unsigned long long)ImGui::GetFrameCount(),
                         scrollMax > 0.5f ? " <-- OVERFLOW(滚动条!)" : " OK");
            }
        }
    }
}

// renderer.cpp 桥接(extern "C" 避免 C++ 名字修饰):
// - selfInstOverlayHook: 主循环任意位置安全调用(BackgroundDrawList 直绘入口文字)
// - selfInstWizardHook:  必须在 ##fcc End() 之后调用(向导是独立顶层
//   ImGui窗口, 需要交互 — 嵌在 NoInputs 父窗口内无法收鼠标)
extern "C" void selfInstOverlayHook() {
    installOverlayButton();
}
extern "C" void selfInstWizardHook() {
    if (!g_installerMode || !g_wizardActive) return;
    const GuiL10n& L = guiL10n();
    ImGuiIO& io = ImGui::GetIO();
    drawWizardOverlay(L, io.DisplaySize.x, io.DisplaySize.y);
}

// platform_win32.cpp updateWindowHitRegion 桥接: 返回"安装"入口文字的
// 屏幕矩形(并入 SetWindowRgn 命中区域 — DComp 窗口区域同时裁剪渲染,
// 不并入则文字区域鼠标穿透不可点)。无内容时返回 false。
// 向导窗口"###SelfInstWizard"是标准 ImGui 顶层窗口,
//  已由 platform_win32.cpp "插件UI窗口"循环自动并入命中区域、
//  input_handler.cpp 同款豁免图片拖拽 — 此处不返回全屏矩形,
//  保证窗口之外的鼠标事件照常穿透到桌面!)
extern "C" bool selfInstHitRect(float* px, float* py, float* pw, float* ph) {
    if (!g_installerMode) return false;
    // 右下角"安装"入口矩形: 直接用 installOverlayButton 每帧写入的
    // 实际渲染矩形(g_entry*, 歌词 g_lyricsDisplay* 同模式) —
    // 不再重复布局计算, 保证命中区域与显示像素完全一致。
    // (字体未就绪时 g_entryValid=false, 首帧跳过, 下一帧生效)
    if (!g_entryValid) return false;
    *px = g_entryX1; *py = g_entryY1;
    *pw = g_entryX2 - g_entryX1; *ph = g_entryY2 - g_entryY1;
    return *pw > 0.0f && *ph > 0.0f;
}
// (namespace selfinst 由宿主 self_installer.cpp 闭合)
