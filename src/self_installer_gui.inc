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
    const char* optLibmpv;      // 下载视频解码组件
    const char* optLibmpvTip;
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
        _("下载视频解码组件（libmpv，约120MB）"),
        _("视频播放/缩略图所需的 libmpv-2.dll（超过分发体积限制，安装时联网下载；跳过后可在 设置→扩展 页一键下载）"),
        _("图片格式"), _("视频格式"), _("音乐格式"),
        _("全选"), _("全不选"), _("安装"), _("取消"),
        _("用户协议"), _("同意并继续"), _("退出"), _("退出"),
        _("正在安装..."),
        {_("提取文件"), _("注册缩略图扩展"), _("生成缓存"),
         _("关联文件类型"), _("快捷方式与注册表"), _("安装完成！")},
        _("安装完成！"), _("已成功安装到你的计算机。"), _("安装失败")};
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
    float margin = dpii(12);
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

    // 点击进入安装向导(左键): 每次都从用户协议页开始(
    // 取消后再次点击必须重新弹用户协议, 不因已同意过而跳页)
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
    bool libmpv = true;    // 安装末尾联网下载 libmpv-2.dll(视频组件)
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
    bool done = false;
    bool ok = false;
    std::string error;              // 失败信息
    std::string warn;               // 非致命警告(如 libmpv 下载失败)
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

// (#10359) libmpv 下载取消标志: UI按钮/停滞看门狗置位, 下载链消费。
// 定义于 installThread 之前(其 libmpv 段引用)。
static std::atomic<bool> g_libmpvCancel{false};

// 关联扩展名列表复用 file_association.h 的 getImageExts() 等,
// 不再自持重复数组。

// 安装目录: 用户自定义(优先), 否则 %LOCALAPPDATA%\fcc。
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
        return std::wstring(p) + L"\\fcc";
    wchar_t wt[MAX_PATH];
    GetTempPathW(MAX_PATH, wt);
    return std::wstring(wt) + L"fcc";
}

// 定向杀安装目录内的 fcc.exe(完整路径匹配)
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
                if (_wcsicmp(pe.szExeFile, L"fcc.exe") != 0 || pe.th32ProcessID == myPid)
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
static int runFccExeLogged(const std::wstring& dir, const std::wstring& params,
                           const wchar_t* logPath, InstallState* watch = nullptr,
                           float watchFrom = 0.f, float watchTo = 1.f,
                           DWORD totalTimeoutMs = 900000);
// (#2219) 进度更新(定义见下; gen watch 轮询在 runFccExeLogged 内调用)
static void setProg(InstallState& st, float p, const char* step,
                    float frac = -1, const char* detail = nullptr,
                    const char* hint = nullptr);
// (#2219) gen 子进程 GENPROG stage → 本地化详情文案(n/m 可选计数后缀)
static std::string genStageDetail(const char* stage, int n, int m);

// 运行安装目录 fcc.exe <params>, 返回退出码(-1=启动失败)
static int runFccExe(const std::wstring& dir, const std::wstring& params) {
    return runFccExeLogged(dir, params, nullptr);
}

// fcc.exe 为 GUI子系统程序, 安装器 CreateProcess 不传 std 句柄时其
// stdout/stderr(含 [gl_shader_cache] compile error 详细日志)会丢弃;
// 退出码被忽略则坏 shader 静默安装。
// logPath 非空: 重定向子进程 stdout/stderr 到该文件供事后诊断。
// watch 非空(#2219): 等待期间增量读日志, 解析最后一条
// "GENPROG <frac> <stage> [n m]" 行, frac 映射到 [watchFrom, watchTo]
// 更新进度/步骤内完成度/详情。
static int runFccExeLogged(const std::wstring& dir, const std::wstring& params,
                           const wchar_t* logPath, InstallState* watch,
                           float watchFrom, float watchTo,
                           DWORD totalTimeoutMs) {
    if (!logPath) watch = nullptr;   // watch 依赖日志文件可读
    std::wstring exe = dir + L"\\fcc.exe";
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
        bool truncated = false;   // 尾部窗口截断过(首行可能残缺需跳过)
        char buf[8193];
        bool stalled = false;
        while (waitedMs < kGenTimeoutMs) {
            DWORD w = WaitForSingleObject(pi.hProcess, 250);
            if (w == WAIT_OBJECT_0) break;
            waitedMs += 250;
            ULONGLONG nowTick = GetTickCount64();
            // (#2220v3) 停滞判死统一检查点(日志未建/读失败/无新增均计入)
            if (nowTick - lastGrowTick > kGenStallMs) { stalled = true; break; }
            if (nowTick - lastReadTick < 400) continue;
            lastReadTick = nowTick;
            // 增量读: 子进程持写句柄, 父进程以共享读+写打开(ifstream 同理)
            HANDLE hR = CreateFileW(logPath, GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hR == INVALID_HANDLE_VALUE) continue;
            LARGE_INTEGER fsz{}, off{};
            if (!GetFileSizeEx(hR, &fsz)) { CloseHandle(hR); continue; }
            if (fsz.QuadPart <= readOff) {   // 无新增量
                CloseHandle(hR);
                continue;
            }
            lastGrowTick = nowTick;
            LONGLONG avail = fsz.QuadPart - readOff;
            if (avail > (LONGLONG)(sizeof(buf) - 1)) {
                // 只保留尾部窗口(错误 infoLog 可能很长)
                off.QuadPart = fsz.QuadPart - (LONGLONG)(sizeof(buf) - 1);
                SetFilePointerEx(hR, off, nullptr, FILE_BEGIN);
                avail = sizeof(buf) - 1;
                readOff = off.QuadPart;
                truncated = true;
            }
            DWORD rd = 0;
            ReadFile(hR, buf, (DWORD)avail, &rd, nullptr);
            CloseHandle(hR);
            if (rd == 0) continue;
            readOff += rd;
            buf[rd] = '\0';
            // 从后往前找最后一个行首完整的 GENPROG 行
            const char* hit = nullptr;
            for (const char* p = buf + (rd >= 8 ? rd - 8 : 0); p >= buf; --p) {
                if (strncmp(p, "GENPROG", 7) != 0) continue;
                if (p == buf && truncated) continue;   // 窗口起点残行
                if (p > buf && p[-1] != '\n') continue;  // 非行首
                hit = p;
                break;
            }
            if (!hit) continue;
            double frac = -1;
            char stage[32] = {};
            int n = -1, m = -1;
            if (sscanf(hit, "GENPROG %lf %31s %d %d", &frac, stage, &n,
                       &m) < 2 || frac < 0)
                continue;
            float p2 = watchFrom + (watchTo - watchFrom) * (float)frac;
            std::string det = genStageDetail(stage, n, m);
            setProg(*watch, p2, nullptr, (float)frac,
                    det.empty() ? nullptr : det.c_str());
        }
        if (stalled) {
            TerminateProcess(pi.hProcess, 2);
            WaitForSingleObject(pi.hProcess, 5000);
            dbgPrint("[selfinst] gen cache child stalled (no log output "
                     "120s), terminated\n");
            // step=nullptr 保持当前步骤(缓存生成), 仅更新提示文案
            if (watch)
                setProg(*watch, 0.74f, nullptr, -1, nullptr,
                        _("着色器预编译停滞，已跳过（首次运行时自动编译）"));
        } else if (waitedMs >= kGenTimeoutMs) {
            TerminateProcess(pi.hProcess, 2);
            WaitForSingleObject(pi.hProcess, 5000);
            dbgPrint("[selfinst] gen cache child timed out (900s), terminated\n");
        }
    } else if (WaitForSingleObject(pi.hProcess, totalTimeoutMs) == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 2);
        WaitForSingleObject(pi.hProcess, 5000);
        dbgPrint("[selfinst] gen cache child timed out (%lums), terminated\n",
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
    st.progress = p;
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
// 去后缀真名落盘(如 fcc.map.lz → fcc.map)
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

// 注册/反注册资源管理器缩略图 Shell 扩展 FccThumb.dll
//   共享实现在 file_association.cpp (设置窗口走同一入口):
//   提升 regsvr32(HKLM 优先) → 拒绝 UAC/失败回退进程内(HKCU)。
static bool registerShellExt(const fs::path& dir, bool register_) {
    std::string dirU8 = fcc::pathToUtf8(dir);
    return register_ ? registerShellThumbExt(dirU8)
                     : unregisterShellThumbExt(dirU8);
}

// ============================================================================
// (#2220) 无显卡/不支持DX11检测 — 该类机器未强制开启特效时跳过 shader 缓存生成。
// 适用对象: VM/BasicRender(ven=0x1414) 或 FL11 硬件设备建不起来
// (仅DX10老GPU/驱动缺失/d3d11.dll不存在)。这类机器运行期特效默认无
// (g_fastRenderMode基准旁路) → 预编译缓存无收益; 且VM上
// gen 实测 6 分钟+(53 shader编译 120s, epyc 同活仅 10s), 曾被用户视为
// "生成缓存界面卡死"(更叠加 WARP 楔死主线程 readback → UI Not Responding)。
// (#2361) 勾选"开启特效"=默认档保持无+仅解锁切换权 → 同样跳过(用户运行期
// 切到非无档后由磁盘内容寻址缓存承接冷编译)。
// (#2361风主钦定19:57修订) 勾选"开启特效"(fxUnlock)时不再跳过 — 授权档
// 特效真跑(softbody/粒子等), shader缓存收益真实; 运行期冷编译在WARP上
// 更慢更卡, 安装时预编译(VM上6分钟+, 进度可见非卡死)体验更优。
// ============================================================================
// 探测结果进程内缓存(一次安装只判一次; -1=未探测 0=有GPU+DX11 1=无)
#ifdef FCC_USE_DX11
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
        dbgPrint("[selfinst] 无显卡/不支持DX11检出(全枚举无真实硬件适配器或FL11设备不可建)\n");
    s_noGpuNoDx11 = noGpu ? 1 : 0;
    return noGpu;
}
#else   // GL 构建: 无 BasicRender/FL11 概念, 恒走缓存生成
static bool noGpuNoDx11() { return false; }
#endif  // FCC_USE_DX11

// (#2344) 安装程序"自动检测结果为无特效"判定:
//  自动调节已降至无档(1秒平均帧率<36, 连"低"档都撑不住)
//  → 点击安装时先弹"硬件性能不足"确认框(开启特效勾选, 默认不勾)。
// (#2425) 旧条件①noGpuNoDx11(VM/老卡)与②mode==None(安装器 fx 起步档,
//  旧版非NVIDIA一刀切起步无)已移除: ①是机器实况而非安装期性能信号
//  (VM 低档 2D 水波/天空轻特效完全可跑, 风主钦定 win10 特效也可接受;
//  重特效由运行期快速渲染模式旁路), ②是本程序自己设的起步值(自证循
//  环=非NVIDIA 机器必弹框默认关特效+写锁的"毫无效果"根因)。仅保留
//  ③实测降档 — 安装器 aq 起步低档, autoFx==0 只能由 tick 真实降档产生。
static bool installFxNoneDetected() {
    int m = aq::mode();
    if (m == (int)aq::Mode::None) return true;
    if (m == (int)aq::Mode::Auto && aq::autoFx() == (int)aq::Mode::None)
        return true;
    return false;
}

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
        dbgPrint("[selfinst] GPU信息检测失败(忽略)\n");
    }
}

// (#2220/#2344) 安装默认特效级别持久化 — 幂等合并进 <dir>\fcc.json
// (window.fx_quality + window.fx_hw_insufficient; 用户既有配置原样保留;
// 损坏/缺失则重建最小对象)。
//   fx: 0=无 1=低 2=中 3=高 4=自动
//   overwrite: true=无条件覆盖既有 fx_quality(向导"硬件性能不足"确认框的
//              显式用户选择/静默无GPU兜底);
//              false=自动捕获(取安装全程aq收敛档), 绝不解除既有弱机锁 —
//              既往 fx_hw_insufficient=true 或 fx_quality=0(=用户已存的
//              特效无)存在时保持 fx=0+锁=true(#2354/#11081: aq在iGPU上
//              收敛>0会把用户fx=0+锁true改写漂移成fx>0+false,弱机下次
//              启动静默回落DComp=交互卡顿回潮)。硬件改善后需解锁:用户在
//              向导显式勾选开启特效(overwrite=true)或运行期手动改档。
// 硬件性能不足锁 = (最终生效 fx == 0) 且未解锁(#2361): 安装后运行期禁用
// 信息栏/设置窗口的特效级别切换(提示"硬件性能不足，特效不可用"); 硬件改善后
// 重装自动解锁。向导勾选"开启特效"= unlock — 默认档保持无(0), 仅解锁允许
// 用户运行期自行切换(风主钦定: 不是默认写低档)。
static void writeDefaultFxQuality(const fs::path& dir, int fx, bool overwrite,
                                  bool unlock = false) {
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
                }
            }
        }
        // "window"节点损坏(非对象)时重建为空对象 — value()/contains()对
        // 非对象节点会抛异常, 保留其余顶层键
        if (!j.contains("window") || !j["window"].is_object())
            j["window"] = nlohmann::json::object();
        const bool hadFx = j["window"].contains("fx_quality");
        const bool staleFxNone = hadFx && j["window"].value("fx_quality", fx) == 0;
        const bool staleHw =
            j["window"].value("fx_hw_insufficient", false) || staleFxNone;
        if (!overwrite && staleHw) {
            // 弱机锁保全: 自动捕获(aq收敛值)不得解锁/改档 — 钉死 fx=0
            fx = 0;
            overwrite = true;
        }
        if (!hadFx || overwrite) j["window"]["fx_quality"] = fx;
        const int effFx = j["window"].value("fx_quality", fx);
        j["window"]["fx_hw_insufficient"] = (effFx == 0) && !unlock;
        writeGpuInfoTo(j);   // (#2354) GPU信息持久化(风主05:02令)
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        if (out) {
            out << j.dump(2) << "\n";
            dbgPrint("[selfinst] 默认特效级别=%d%s已写入 %s\n", effFx,
                     effFx == 0 ? "(硬件性能不足) " : "",
                     fcc::pathToUtf8(p).c_str());
        }
    } catch (...) {
        dbgPrint("[selfinst] fcc.json 默认特效级别写入失败(忽略)\n");
    }
}


// 后台安装线程
static void installThread(InstallOpts o, InstallState* stPtr) {
    InstallState& st = *stPtr;
    dbgPrint("[selfinst] 安装线程启动\n");
    struct Fin {
        ~Fin() { dbgPrint("[selfinst] 安装线程结束\n"); }
    } fin;
    const State& s = ensureDetected();
    // 步骤文案存【中文键id】(字面量), UI 显示时经 _() 按当前语言翻译
    // → 安装过程中切换语言, 进度页步骤文案即时跟随。
    static const char* const kStepExtract = "提取文件";
    static const char* const kStepShellExt = "注册缩略图扩展";  // 全流程唯一弹UAC的步骤
    static const char* const kStepCache = "生成缓存";
    static const char* const kStepAssoc = "关联文件类型";
    static const char* const kStepShortcut = "快捷方式与注册表";
    static const char* const kStepLibmpv = "下载视频组件";
    static const char* const kStepDone = "安装完成！";
    std::wstring dirW = installDirW(o.customDir);  // 启动时选项快照
    fs::path dir(dirW);

    // 0. 定向杀旧实例(仅安装目录内 — 禁止乱杀其他目录的 fcc.exe)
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

    // 2. 提取: 基础 exe → fcc.exe(无尾部 → 安装后为已安装版); 其余按表
    setProg(st, 0.02f, kStepExtract);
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
        if (!robustWrite(dir / "fcc.exe", false, writeExe, &werr)) {
            std::lock_guard<std::mutex> lk(st.mtx);
            char tail[40];
            snprintf(tail, sizeof(tail), " (err=%lu)", werr);
            st.error = std::string(_("错误: 无法写入 fcc.exe (目标可能被占用)")) + tail;
            st.done = true; st.ok = false; return;
        }
    }
    int idx = 0;
    // #2410: share/* 分享挂载数据不属于安装闭包 — 不提取到安装目录
    int installEntryCount = 0;
    for (const auto& e : s.entries)
        if (!isShareEntryName(e.name)) installEntryCount++;
    for (const auto& e : s.entries) {
        if (isShareEntryName(e.name)) continue;  // #2410 分享数据不安装
        DWORD werr = 0;
        if (!extractOne(s, e, dir, ec, &werr)) {
            // (#2361) FccThumb.dll 被 explorer(进程内)/dllhost 持有的兜底
            // 已内聚在 extractOne→robustWrite(杀 dllhost+重试+改名腾位);
            // 到这里 = 全部手段失败, 附错误码便于诊断。
            std::lock_guard<std::mutex> lk(st.mtx);
            char tail[40];
            snprintf(tail, sizeof(tail), " (err=%lu)", werr);
            st.error = _("错误: 提取失败: ") + e.name + tail;
            st.done = true; st.ok = false; return;
        }
        ++idx;
        {
            char d[80];
            snprintf(d, sizeof(d), "%s %d/%d", _("已提取"),
                     idx, installEntryCount);
            setProg(st, 0.05f + 0.60f * (float)idx / (float)installEntryCount,
                    kStepExtract,
                    (float)idx / (float)installEntryCount, d);
        }
    }

    // 写安装清单文件 — 卸载器优先按本清单删除(文件与安装包尾部
    // 100% 同步), 无清单时回退内置 kInstallFiles(内置清单易与实际
    // 文件集漂移 — 漏删残留或误删新装文件)。
    // .lz 条目按解压后真名记录(卸载器删的是落盘文件)。
    // #2410: share/* 分享数据不落盘, 不入卸载清单。
    {
        std::ofstream mf(dir / "uninstall_manifest.txt",
                         std::ios::binary | std::ios::trunc);
        for (const auto& e : s.entries)
            if (!isShareEntryName(e.name))
                mf << entryDiskName(e.name) << "\n";
    }
    // 提取完整性校验 — 逐文件存在性+大小比对(防并发删除/杀软
    // 隔离等一切外部干扰)。缺失时明确失败, 不静默"安装完成"。
    // (.lz 条目比对解压后原始大小)
    for (const auto& e : s.entries) {
        if (isShareEntryName(e.name)) continue;  // #2410 分享数据未落盘
        std::error_code ec2;
        fs::path p = dir / fcc::utf8ToPath(entryDiskName(e.name));
        if (!fs::exists(p, ec2) ||
            (uint64_t)fs::file_size(p, ec2) != entryDiskSize(s, e)) {
            std::lock_guard<std::mutex> lk(st.mtx);
            st.error = _("错误: 安装后校验失败(文件缺失或大小不符): ") +
                       entryDiskName(e.name);
            st.done = true; st.ok = false;
            return;
        }
    }

    // 出厂图旧磁盘编辑层清理: 用户编辑出厂 fcc.jpg 的 sidecar 落在
    // {install}/res/.fcc_cache (vfs 磁盘优先), 会遮蔽升级后 fpk/res.fpk
    // 内的新出厂参数 → 升级即刷新。res/ 仅由该编辑层产生(出厂资源全在
    // fpk), 整目录删除安全。
    fs::remove_all(dir / "res", ec);

    // #2133: DLSS 插件默认不再打包 — 卸载旧版安装残留(不在新包清单内,
    // 宿主 plugins/*.dll 自动加载会复活陈旧插件)。需要者经
    // -DFCC_BUILD_DLSS_PLUGIN=ON 自行构建放置(升级安装会再清一次)。
    fs::remove(dir / "plugins" / "fcc_dlss_plugin.dll", ec);

    if (!fpk::writeIndexAt(fcc::pathToUtf8(dir)))
        dbgPrint("[selfinst] fpk 映射表生成失败\n");

    // 3. 资源管理器缩略图 Shell 扩展 —— 全流程【唯一】可能弹 UAC 的动作
    //    (非提升进程经 runas 自身副本调 regsvr32 写 HKLM; Win11 24H2 per-user
    //    COM 激活无效, 提升注册是正路, 拒绝 UAC 才回退进程内 HKCU)。
    //    总开关, 不做按格式选择; 独立于"关联文件类型"(缩略图显示非侵入,
    //    无打开方式语义); 取消勾选 → 主动注销, 不残留。
    //    #10254: 该步骤必须紧跟提取(FccThumb.dll 落盘是硬前置)、排在一切耗时
    //    步骤(缓存预编译数分钟/网络下载)之前 —— 用户在点击安装后数秒内被询问
    //    一次, 处理后安装无人值守跑完, 不再"装到几分钟末尾才冒出无法预期的弹窗"。
    //    取消勾选且注册表无登记 → 无物可注销, 跳过(不做无谓弹窗)。
    if (o.thumbExt || isShellThumbExtRegistered()) {
        setProg(st, 0.40f, kStepShellExt, -1, nullptr,
                _("注册时如弹出系统权限确认(UAC)窗口，请点击“是”"));
        registerShellExt(dir, o.thumbExt);
    }

    // 4. 预生成缓存
    // (#2220/#2344) 无显卡/不支持DX11, 或 特效级别=无(检测无特效且未强制
    // 开启): 运行期特效全禁, 特效shader永不执行 → 预编译缓存无收益; 且VM上
    // gen实测6分钟+(53 shader编译120s, epyc同活10s), 曾被用户视为"生成缓存
    // 界面卡死" → 跳过, 进度平滑带过(默认特效级别写入统一在安装末尾)。
    // (#2361风主钦定19:57) 勾选"开启特效"(fxUnlock)=用户显式授权特效档 →
    // 不再跳过: 走正常流程生成shader缓存(授权档特效真跑, 运行期冷编译在
    // WARP上更慢更卡, 安装时预编译体验更优)。
    const bool fxNoneFlow = (o.fxQuality == 0) && !o.fxUnlock;
    if (o.cache && !o.fxUnlock && (noGpuNoDx11() || fxNoneFlow)) {
        dbgPrint("[selfinst] 无特效(无显卡/不支持DX11 或 检测无特效) → 跳过shader缓存生成\n");
        setProg(st, 0.74f, kStepCache, -1, nullptr,
                _("硬件性能不足，已自动跳过着色器预编译"));
    }
    if (o.cache && (o.fxUnlock || (!noGpuNoDx11() && !fxNoneFlow))) {
        setProg(st, 0.45f, kStepCache, -1, nullptr,
                _("首次安装需预编译全部着色器，约需 1~5 分钟（视机器性能与显卡驱动缓存而定），请耐心等待…"));
        // (#2235) 缓存步骤整体套安装级目录锁: 双安装并发时, 一方的
        // remove_all 会把另一方 gen 刚落盘的缓存条目清掉(实测形态: gen 日志
        // 有进度但 .bin 文件消失)。与 gen 子进程的 ShBuild 锁(编译粒度持锁)
        // 不同名不互斥; 等不到锁 = 另一安装实例正在做同一件事 → 跳过本步。
        FccDirMutexGuard installCacheLock("ShInstall", 60000);
        if (installCacheLock.h) {
        // 先删旧版缓存 — 旧条目按旧源码SHA1键控永远不会再命中, 残留只
        // 占空间且语义陈旧; 清空后 gen-shader-cache 按当前源码全新编译,
        // 安装版首次运行即最新shader
        fs::remove_all(dir / ".cache" / "shader_cache", ec);
        // 编译错误必须暴露: stderr落盘gen_install.txt +
        // 退出码3(shader编译错误, fcc端errorCount计数) → 报错终止安装。
        std::wstring genLog = dirW + L"\\.cache\\shader_cache\\gen_install.txt";
        // runFccExeLogged 的 CreateFileW 不会建父目录 — 上方 remove_all 已
        // 删整个 shader_cache, 不重建则句柄创建失败=输出无重定向(容错继续
        // 但摘要恒空)。显式重建目录(gen按当前源码全新编译)。
        fs::create_directories(fs::path(dir) / ".cache" / "shader_cache", ec);
        // (#2219) watch 模式: 轮询 gen_install.txt 的 GENPROG 行 →
        // 进度映射 0.45..0.744 区间(下一固定点 assoc=0.75)
        // (#2235) 完备性校验+增量重试(≤3次): gen 中途崩溃/被停滞保险丝或
        // 超时终止时退出码非3且无终态行 — 旧版静默放行半热缓存, 首跑现场
        // 冷编译全部粒子+本地扩展注入 shader(用户可见"初次运行重新编译")。
        // 缓存内容寻址=重试增量(已编条目秒级HIT); 重试用短总预算(5min)。
        int grc = 0;
        bool genComplete = false;
        for (int attempt = 1; attempt <= 3 && !genComplete; ++attempt) {
            grc = runFccExeLogged(
                dirW, L"--gen-shader-cache \"" + dirW + L"\\.cache\\shader_cache\"",
                genLog.c_str(), &st, 0.45f, 0.744f,
                attempt == 1 ? 900000 : 300000);
            if (grc == 3) break;   // HLSL 语法错误 → 下方致命路径
            genComplete = genLogReachedDone(genLog);
            if (!genComplete) {
                dbgPrint("[selfinst] gen cache incomplete (attempt %d/3 rc=%d)"
                         "%s\n", attempt, grc,
                         attempt < 3 ? ", retrying (incremental)" : "");
                if (attempt < 3)
                    setProg(st, 0.45f, kStepCache, -1, nullptr,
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
            setProg(st, 0.74f, kStepCache, -1, nullptr,
                    _("着色器预编译未完成，首次运行时将自动补全（略慢）"));
        }
        } else {
            setProg(st, 0.74f, kStepCache, -1, nullptr,
                    _("另一安装实例正在生成缓存，本步骤已跳过"));
        }
    }

    // 5. 关联文件类型: 勾选即设置全部支持类型为默认打开方式
    //    "关联文件类型"选项语义 = "设为默认查看器": 勾选走无参
    //    --associate_file_types(fcc 内部 = image+video+music 全部注册);
    //    卸载侧 --unassociate_file_types 全清, 语义对称。
    //    取消勾选不得残留关联(auto_associate=0 + 主动清)。
    //    HKCU 关联(HKLM 尝试无权限静默失败) — 不弹 UAC。
    setProg(st, 0.75f, kStepAssoc, -1, _("正在注册文件关联..."));
    runFccExe(dirW,
              std::wstring(L"--set-auto-associate=") + (o.assoc ? L"1" : L"0"));
    if (o.assoc) {
        runFccExe(dirW, L"--associate_file_types");
    } else {
        runFccExe(dirW, L"--unassociate_file_types");
    }

    // 6. 快捷方式 + 卸载注册表(不写 Software\FlowSeeSee 热键注册表 —
    //    热键默认配置由 fcc 首启自身处理)
    setProg(st, 0.85f, kStepShortcut, -1, _("正在创建快捷方式与卸载信息..."));
    {
        // 图标: 优先安装目录 fcc.ico, 不存在则用 fcc.exe
        std::wstring ico = dirW + L"\\fcc.ico";
        if (GetFileAttributesW(ico.c_str()) == INVALID_FILE_ATTRIBUTES)
            ico = dirW + L"\\fcc.exe";
        std::wstring exe = dirW + L"\\fcc.exe";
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
                            L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\fcc",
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
    }

    // 7. 按需下载 libmpv-2.dll(视频组件; 失败仅警告不中止 — 插件页可补下)
    if (o.libmpv && !mpvfetch::dllPresentIn(fcc::pathToUtf8(dir / "plugins"))) {
        setProg(st, 0.92f, kStepLibmpv, -1, nullptr,
                _("正在下载视频解码组件(libmpv)，大小约 120MB…"));
        g_libmpvCancel.store(false, std::memory_order_relaxed);
        std::string err;
        // (#2219) 下载进度回调: 映射 0.92..0.97; 200ms 节流更新。
        // (#10359) 停滞看门狗: 10s 无字节进展 → 置取消标志。
        // 状态用 mutable 值捕获(每次安装新建 lambda 归零)。
        auto dlProg = [&st, lastTick = 0ULL, lastGot = 0ULL,
                       gotTick = 0ULL](uint64_t got, uint64_t total) mutable {
            ULONGLONG nowTick = GetTickCount64();
            // 停滞检测: 字节数距上次增长超 10s → 取消(#10359)
            if (got != lastGot) {
                lastGot = got;
                gotTick = nowTick;
            } else if (gotTick != 0 && nowTick - gotTick > 10000) {
                g_libmpvCancel.store(true, std::memory_order_relaxed);
                dbgPrint("[selfinst] libmpv download stalled >10s, cancel\n");
            }
            if (nowTick - lastTick < 200 && (total == 0 || got < total))
                return;
            lastTick = nowTick;
            char d[96];
            if (total > 0) {
                snprintf(d, sizeof(d), "%s %.1f / %.1f MB", _("已下载"),
                         got / 1048576.0, total / 1048576.0);
            } else {
                snprintf(d, sizeof(d), "%s %.1f MB", _("已下载"),
                         got / 1048576.0);
            }
            float f = total > 0 ? (float)((double)got / (double)total) : -1.0f;
            setProg(st, 0.92f + 0.05f * (f >= 0 ? f : 0.0f), nullptr, f, d);
        };
        mpvfetch::FetchResult fr = mpvfetch::fetchTo(
            fcc::pathToUtf8(dir / "plugins"), &err, dlProg, &g_libmpvCancel);
        const bool cancelled =
            g_libmpvCancel.load(std::memory_order_relaxed);
        g_libmpvCancel.store(false, std::memory_order_relaxed);
        if (fr == mpvfetch::FetchResult::Fail) {
            std::lock_guard<std::mutex> lk(st.mtx);
            // (#10359) 取消与网络失败分开提示; 两者都不中止安装
            // (#10404) 取消(用户按钮/停滞看门狗)不拼 err — 取消是主动
            // 行为非网络错误, "已取消…稍后补下"语义完整, 再挂"(下载失败,
            // 检查网络后再试)"是愚蠢的多余提示
            st.warn = cancelled
                ? std::string(_("已取消视频组件下载 — 稍后可在 设置→扩展 页一键下载"))
                : std::string(_("警告: 视频组件 libmpv 下载失败, 视频播放暂不可用 — 稍后可在 设置→扩展 页一键下载")) +
                      " (" + err + ")";
        } else {
            // PendingRestart(目标dll被占, 已存.new重启换名)安装场景极罕见,
            // 同样补录清单; 下载的 dll 不在安装包尾部表内 — 补进卸载清单
            std::ofstream mf(dir / "uninstall_manifest.txt",
                             std::ios::binary | std::ios::app);
            mf << "plugins/libmpv-2.dll\n";
        }
    }

    // 8. #2344 默认特效级别持久化 — 幂等合并进 <dir>\fcc.json
    //  - 检测流程值(点击安装时"硬件性能不足"确认框决定): 无条件覆盖
    //    (勾选开启特效=无+解锁切换权 / 未勾选=无+硬件性能不足锁)
    //  - 自动捕获: 取安装全程自动调节收敛后的档位(安装程序从低特效起步
    //    试探, 来回调节时已固定于低档); 用户既有 fx_quality 保留(升级安装
    //    不覆盖用户选择), 既往硬件性能不足锁按本次结果刷新
    {
        int fx = o.fxQuality;
        bool overwrite = (fx >= 0);
        if (fx < 0) {
            if (noGpuNoDx11()) {
                fx = 1;          // (#2425) /S 静默无UI兜底: 低档(2D水波/天空
                                 // 轻特效可跑; 旧#2220"无显卡=无特效"一刀切
                                 // =VM"毫无效果"根因之一; 重特效运行期旁路)
                overwrite = true;
            } else {
                fx = aq::autoFx();  // 自动模式=收敛档; 固定档=该档
            }
        }
        if (fx < 0 || fx > 4) fx = 4;
        writeDefaultFxQuality(dir, fx, overwrite, o.fxUnlock);
    }

    setProg(st, 1.0f, kStepDone);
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
// 标准 ImGui 窗口; 页面: 0=License(用户协议) 1=Options(选项) 2=Installing 3=Done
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
static bool g_fxForceEnable = false;  // #2344 "开启特效"勾选框(默认不勾)

// (#10358) 视频/音乐关联选项的可用性 — 勾选"下载视频解码组件"(安装后有
// libmpv)或安装目录已有 libmpv-2.dll。每 0.5s 一次磁盘检查(勾选即时生效)。
static bool wizardVideoMusicAvail() {
    if (g_opts.libmpv) return true;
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

// (#10404) 目标安装目录已有 libmpv-2.dll → 隐藏"下载视频解码组件"选项
// (安装逻辑 installThread 已判存在跳过下载, 选项无意义)。0.5s 磁盘检查
// 缓存(目录输入框可编辑, 改目录即时跟随)。
static bool wizardLibmpvAlreadyPresent() {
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
        g_inst.done = false;
        g_inst.ok = false;
        g_inst.error.clear();
        g_inst.warn.clear();
    }
    g_installTh = std::thread(installThread, g_opts, &g_inst);
}

// 用户协议页文本(显示【完整 LICENSE 文件内容】而非内置概要,
// 带滚动条的只读文本框展示)。
// 数据源(与 makeInstaller 打包源同构):
//   ①安装程序版: 自身尾部文件表中的 LICENSE(必然存在 — CMake installer
//     staging 复制 LICENSE, --installer 打包收集)
//   ②磁盘 exe 目录的 LICENSE(开发树回退: 向上最多3级查找仓库根,
//     与 self_installer.cpp makeInstaller 的回退逻辑一致)
//   ③全部失败: 内置概要文本兜底(保证协议页永远有内容可显示)。
// 进程内首次调用惰性加载一次, 后续直接返回缓存。
// 非中文语言同样显示完整原文(LICENSE 本身即中英双语全文, 无需翻译)。

// 静默安装(/S 参数 — install.bat 静默装到 %LOCALAPPDATA%\fcc):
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
    std::thread th(installThread, opts, &st);
    th.join();
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        if (!st.ok) {
            cliPrint("%s", st.error.c_str());
            return 2;
        }
    }
    cliPrint("%s", _("安装完成！\n"));
    return 0;
}

// 兜底概要(仅 LICENSE 文件完全缺失时显示; 正常场景都能读到全文):
static const char* kLicZh =
    "Fan See See (fcc / 风吹吹)  Copyright (c) 2024-2026 Feng\n"
    "\n"
    "《用户协议》(后付费原则) 摘要:\n"
    "  · 本软件源码开放, 但非免费软件。\n"
    "  · 任何人均可获取源码自行编译运行, 但不得分发源码或编译产物。\n"
    "  · 您需自行承担运行本软件的一切风险; 不得使用软件内未提供的\n"
    "    沟通方式打扰作者。\n"
    "  · 连续使用满一年且满意, 请为这一年付费。\n"
    "  · 不满意可不付费, 但不应继续使用。\n"
    "\n"
    "完整条款: https://github.com/nicengi/fcc/blob/main/LICENSE\n"
    "安装目录中的 LICENSE 文件包含完整协议文本。";
static const char* kLicEn =
    "Fan See See (fcc)  Copyright (c) 2024-2026 Feng\n"
    "\n"
    "User Agreement (post-payment principle) summary:\n"
    "  * The software is source-available, but not free software.\n"
    "  * Anyone may obtain the source, build and run it personally;\n"
    "    redistribution of source or builds is not permitted.\n"
    "  * You run this software entirely at your own risk; do not\n"
    "    contact the author via channels not provided in the software.\n"
    "  * If satisfied after one full year of use, please pay for it.\n"
    "  * If not satisfied, you need not pay — but should stop using it.\n"
    "\n"
    "Full terms: https://github.com/nicengi/fcc/blob/main/LICENSE\n"
    "The LICENSE file in the install folder contains full terms.";

// 完整 LICENSE 全文加载(惰性一次): 尾部文件 → exe目录 → 向上3级 → 概要兜底
static const std::string& licenseFullText() {
    static std::string s_text;
    static bool s_loaded = false;
    if (s_loaded) return s_text;
    s_loaded = true;
    // ① 安装程序版: 自身尾部文件表
    std::vector<uint8_t> data;
    if (readFile("LICENSE", data) && !data.empty()) {
        s_text.assign((const char*)data.data(), data.size());
        dbgPrint("[wiz] LICENSE 全文取自安装程序尾部 (%zu 字节)\n",
                 data.size());
        return s_text;
    }
    // ②磁盘: exe 目录 + 向上最多3级(开发树 build\Release → 仓库根)
    wchar_t wexe[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, wexe, MAX_PATH * 4);
    if (n > 0 && n < MAX_PATH * 4) {
        fs::path q = fs::path(wexe).parent_path();
        std::error_code ec;
        for (int up = 0; up <= 3; up++) {
            fs::path cand = q / "LICENSE";
            if (fs::exists(cand, ec) && fs::is_regular_file(cand, ec)) {
                std::ifstream f(cand, std::ios::binary | std::ios::ate);
                if (f) {
                    auto sz = f.tellg();
                    if (sz > 0 && sz < (std::streamoff)(16 << 20)) {
                        f.seekg(0);
                        data.resize((size_t)sz);
                        f.read((char*)data.data(), (std::streamsize)sz);
                        if (f.good() || f.eof()) {
                            s_text.assign((const char*)data.data(),
                                          data.size());
                            dbgPrint("[wiz] LICENSE 全文取自磁盘 %s (%lld 字节)\n",
                                     fcc::pathToUtf8(cand).c_str(),
                                     (long long)sz);
                            return s_text;
                        }
                        data.clear();
                    }
                }
            }
            q = q.parent_path();
        }
    }
    // ③兜底概要(中文界面中文/否则英文)
    dbgPrint("[wiz] LICENSE 文件未找到, 协议页显示内置概要兜底\n");
    s_text = I18n::instance().currentLanguageCode() == "zh_CN" ? kLicZh
                                                               : kLicEn;
    return s_text;
}

static const char* licenseText() {
    return licenseFullText().c_str();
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
            dbgPrint("[wiz] 安装结束: ok=%d err=%s\n", (int)g_inst.ok,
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
    // ---- 用户协议页: 完整 LICENSE 全文 → 带滚动条的只读文本框 ----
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
    // (#2219) 进度页高度: spinner标题行 + Dummy(10) + bar(18) + step + detail
    // + 已用/预计 + hint(可两行wrap) + 取消按钮行(#10359, 恒留位防窗口跳动)
    // — 渲染序列逐项同源; hint 按 2 行估(宁多勿少, 矮了会出滚动条)。
    float spD = fontH * 1.5f;   // spinner 直径(与渲染处一致)
    float phMid = titleH + st.WindowPadding.y * 2.0f +
                  spD + st.ItemSpacing.y +
                  dpii(10) + st.ItemSpacing.y +
                  dpii(18) + st.ItemSpacing.y +
                  fontH + st.ItemSpacing.y /*step*/ +
                  fontH + st.ItemSpacing.y /*detail*/ +
                  fontH + st.ItemSpacing.y /*已用/预计*/ +
                  fontH * 2.0f + st.ItemSpacing.y /*hint(≤2行)*/ +
                  cbH + dpii(8) /*取消按钮行+余量*/;
    float phDone = titleH + st.WindowPadding.y * 2.0f +
                   ImGui::CalcTextSize(L.doneDesc, nullptr, false, contentW).y +
                   st.ItemSpacing.y + dpii(16) + cbH /*完成页(标题+描述一行合并)*/;
    // ---- 三窗口(用户协议/选项/进度/完成)统一尺寸位置 ----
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
        // ---- 用户协议页: 完整 LICENSE 全文, 带滚动条的只读文本框 ----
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
        float minBtn = dpii(110);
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
        ImGui::Checkbox(L.optCache, &g_opts.cache);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L.optCacheTip);
        ImGui::Checkbox(L.optAssoc, &g_opts.assoc);
        ImGui::Checkbox(L.optDesktop, &g_opts.desktop);
        // 缩略图总开关(单开关, 不做按格式选择) — 唯一需要管理员权限的步骤,
        // #10254: 提示行明示"会弹 UAC", 用户在勾选时就预期到弹窗。
        ImGui::Checkbox(L.optThumbExt, &g_opts.thumbExt);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s\n%s", L.optThumbExtTip, L.optThumbExtUac);
        // 视频组件联网下载(默认开; dll超分发体积限制不打包)
        // (#10404) 目标目录已有 libmpv-2.dll → 隐藏选项(安装逻辑判存在
        // 不重下, 勾选框无意义); 视频/音乐关联选项经 dll 存在照常显示
        if (!wizardLibmpvAlreadyPresent()) {
            ImGui::Checkbox(L.optLibmpv, &g_opts.libmpv);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L.optLibmpvTip);
        }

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
            // #2344: 自动检测结果为无特效 → 先弹"硬件性能不足"确认框
            if (installFxNoneDetected()) {
                g_fxForceEnable = false;  // 勾选框默认不勾选
                ImGui::OpenPopup("##fx_hw_insufficient");
            } else {
                g_opts.fxQuality = -1;  // 非无特效: 自动捕获(覆盖既往残留)
                startWizardInstall();
            }
        }

        // ---- #2344/#2361 硬件性能不足确认框(自动检测结果=无特效) ----
        // 提示 + "开启特效"勾选框(默认不勾):
        //   勾选(#2361) → 默认档保持无+解锁: 允许用户运行期自行切换档位
        //              (信息栏点击/设置滑条, 从无到低/中/高; 切到非无档后
        //               真跑该档特效, 慢=代价; 风主钦定: 不是默认为低档)
        //   不勾选 → 特效级别=无+硬件性能不足锁, 按无GPU流程安装(跳过缓存
        //            生成, 安装后禁用信息栏/设置窗口的特效级别调节)
        {
            ImVec2 ctr = ImGui::GetMainViewport()->GetCenter();
            ImGui::SetNextWindowPos(ctr, ImGuiCond_Appearing,
                                    ImVec2(0.5f, 0.5f));
            if (ImGui::BeginPopupModal("##fx_hw_insufficient", nullptr,
                                       ImGuiWindowFlags_NoMove)) {
                ImGui::PushTextWrapPos(dpii(360));
                ImGui::TextUnformatted(
                    _("硬件性能不足，建议关闭特效。可强制开启，但体验会较差。"));
                ImGui::PopTextWrapPos();
                ImGui::Spacing();
                ImGui::Checkbox(_("开启特效"), &g_fxForceEnable);
                ImGui::Spacing();
                float btnH3 = ImGui::GetFrameHeight();
                float wCancel2 =
                    (std::max)(ImGui::CalcTextSize(L.btnCancel).x +
                                   st.FramePadding.x * 2.0f,
                               (float)dpii(110));
                const char* contLbl = _("继续安装");
                float wCont = (std::max)(
                    ImGui::CalcTextSize(contLbl).x + st.FramePadding.x * 2.0f,
                    (float)dpii(110));
                float rowW2 = wCancel2 + wCont + st.ItemSpacing.x;
                float availW2 = ImGui::GetContentRegionAvail().x;
                if (rowW2 < availW2)
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                                         (availW2 - rowW2) * 0.5f);
                if (ImGui::Button(L.btnCancel, ImVec2(wCancel2, btnH3))) {
                    ImGui::CloseCurrentPopup();  // 留在选项页
                }
                ImGui::SameLine();
                if (ImGui::Button(contLbl, ImVec2(wCont, btnH3))) {
                    // (#2361) 勾选=默认档保持无+解锁切换权; 不勾=无+硬件性能不足锁
                    g_opts.fxQuality = 0;
                    g_opts.fxUnlock = g_fxForceEnable;
                    ImGui::CloseCurrentPopup();
                    startWizardInstall();
                }
                ImGui::EndPopup();
            }
        }
    } else if (g_wizardPage == 2) {
        // ---- 安装中: spinner + 百分比 + 步骤 + 详情 + 已用/预计 + 提示
        float p = 0, stepFrac = -1;
        double tStep0 = 0;
        bool instDone = false;
        std::string step, detail, hint;
        {
            std::lock_guard<std::mutex> lk(g_inst.mtx);
            p = g_inst.progress;
            step = g_inst.step;
            stepFrac = g_inst.stepFrac;
            tStep0 = g_inst.tStep0;
            detail = g_inst.detail;
            hint = g_inst.hint;
            instDone = g_inst.done;
        }
        float availH = ImGui::GetContentRegionAvail().y;
        float spD = fontH * 1.5f;   // spinner 直径(标题行高)
        float blockH = spD + st.ItemSpacing.y + dpii(10) + st.ItemSpacing.y +
                       dpii(18) + st.ItemSpacing.y + fontH + st.ItemSpacing.y +
                       fontH + st.ItemSpacing.y + fontH + st.ItemSpacing.y +
                       fontH * 2.0f + st.ItemSpacing.y +
                       cbH + dpii(8);   // 末项=hint(≤2行)+取消按钮行(#10359)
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
            ImGui::SameLine(0, dpii(8));
            // spinner 与文字垂直居中对齐
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (spD - fontH) * 0.5f);
            ImGui::TextUnformatted(L.installing);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            drawSpinner(dl,
                        ImVec2(sp0.x + spD * 0.5f, sp0.y + spD * 0.5f),
                        spD * 0.42f, dpi(2.0f), ImGui::GetTime());
        }
        ImGui::Dummy(ImVec2(0, dpii(10)));
        // 进度条 + 百分比 overlay
        char pct[16];
        snprintf(pct, sizeof(pct), "%.0f%%", p * 100.0f);
        ImGui::ProgressBar(p, ImVec2(-1, dpii(18)), pct);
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
        // (#10359) libmpv 下载中: "取消下载"按钮(中止下载继续安装, 不算失败)
        if (step == "下载视频组件" && !instDone) {
            float bAvail = ImGui::GetContentRegionAvail().x;
            const char* bl = _("取消下载");
            float bw = ImGui::CalcTextSize(bl).x + st.FramePadding.x * 2.0f;
            if (bw < bAvail)
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                                     (bAvail - bw) * 0.5f);
            if (ImGui::Button(bl, ImVec2(bw, 0)))
                g_libmpvCancel.store(true, std::memory_order_relaxed);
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
        // 非致命警告(如 libmpv 下载失败) — 黄色, 不影响安装结果
        std::string warn;
        {
            std::lock_guard<std::mutex> lk(g_inst.mtx);
            warn = g_inst.warn;
        }
        if (g_inst.ok && !warn.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.8f, 0.3f, 1));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(warn.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }
        // 按钮行: 弹性推底 + 底部居中 [退出]
        float wExit = (std::max)(ImGui::CalcTextSize(L.btnExit).x +
                                     st.FramePadding.x * 2.0f, (float)dpii(140));
        wizardBottomButtons(btnH, wExit);
        if (ImGui::Button(L.btnExit, ImVec2(wExit, btnH))) {
            g_viewer.shouldExit = true;  // 退出整个程序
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
                dbgPrint("[wiz] page=%d rect=(%.0f,%.0f %.0fx%.0f) contentH=%.0f "
                         "scrollMax=%.0f img=(%.0f,%.0f %.0fx%.0f)%s\n",
                         g_wizardPage, w->Pos.x, w->Pos.y, w->Size.x, w->Size.y,
                         contentH, scrollMax,
                         imgX, imgY, imgW, imgH,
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
