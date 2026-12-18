// ============================================================================
// editor_save_dialog.cpp — 编辑器保存对话框 (Vista+ IFileSaveDialog)
//
// 需求:
// 1. 默认文件名不带扩展名 — 对话框按所选文件类型自动追加扩展名
// 2. 用户在文件名框输入扩展名时自动切换到对应的文件类型
//    (如输入 "a.png" → 类型下拉自动跳到 PNG)
// 3. 不支持未知扩展名: 输入未支持扩展名/无扩展名 → 返回 UnsupportedExt,
//    由调用方提示错误(不猜测、不兜底)
//
// 返回: 用户确认=Ok (outPath=完整路径(带扩展名), outFilterIndex=1基类型索引,
//       已按输入扩展名归一化 — 含WebP动画/合并模式判定)
//       取消=Cancelled / 扩展名不支持=UnsupportedExt(outPath=原始输入)
// preferredExt: 首选类型(文档自身格式, PDF 等插件可写回格式编辑工程时为 ".pdf"),
//       未命中/为空 → 默认 FCC 多层(语义不变)
// ============================================================================
#include "editor.h"
#include "../watchdog.h"  // ModalDialogGuard: 模态对话框期间代打主线程心跳(防误报"卡死")
#include "../plugins/plugin_host.h"  // editProviderFormats(): 插件可写回源格式(PDF 等)
#include "../platform_win32.h"       // g_hwnd: 对话框owner(顶置模式不被主窗盖住)

#ifdef _WIN32
#include <windows.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <objbase.h>
#include <algorithm>
#include <cctype>
#include <cwctype>
#include <string>
#include <vector>

namespace editor {

// ---------------------------------------------------------------------------
// 文件类型表: 原生类型索引(1基)与保存分发/webp模式判定约定恒定不变
//  1=FCC多层  2=AVIF  3=ORA  4=WebP动画  5=WebP合并  6=WebM  7=MP4(H.264)
//  8=PNG  9=JPEG  10=BMP  11=TGA  12=ICO  13=ANI  14=SVG  15=GIF
//  (#3001) MP4(H.264)插入 WebM 之后 → PNG..ANI 索引后移一位, kMap 同步
//  (#3080) GIF追加末尾(不影响既有索引) — 编辑打开gif后可原地/另存回gif
//  插件可写回源格式(PDF 等, PluginHost::editProviderFormats)接在其后, All 恒末尾
// ---------------------------------------------------------------------------
struct SaveFileType {
    std::wstring label;   // 类型下拉显示名
    std::wstring spec;    // 扩展名通配
    std::wstring defExt;  // 该类型默认扩展名(带点, All=空)
};

// 原生表( wchar_t 字面量, 打开对话框时拷入 s_types )
static const struct { const wchar_t* label; const wchar_t* spec; const wchar_t* defExt; }
    kNativeTypes[] = {
    {L"FCC\u591a\u5c42(\u9ad8\u538b\u7f29)",  L"*.fcc",        L".fcc"},
    {L"AVIF(\u9ad8\u538b\u7f29)",             L"*.avif",       L".avif"},
    {L"OpenRaster(\u591a\u5c42)",             L"*.ora",        L".ora"},
    {L"WebP\u52a8\u753b(\u56fe\u5c42\u4f5c\u4e3a\u5e27)", L"*.webp", L".webp"},
    {L"WebP(\u5408\u5e76\u56fe\u5c42)",       L"*.webp",       L".webp"},
    {L"WebM\u89c6\u9891(\u56fe\u5c42\u4f5c\u4e3a\u5e27)", L"*.webm", L".webm"},
    {L"MP4\u89c6\u9891(H.264,\u56fe\u5c42\u4f5c\u4e3a\u5e27)", L"*.mp4", L".mp4"},
    {L"PNG",                                   L"*.png",        L".png"},
    {L"JPEG",                                  L"*.jpg;*.jpeg", L".jpg"},
    {L"BMP",                                   L"*.bmp",        L".bmp"},
    {L"TGA",                                   L"*.tga",        L".tga"},
    {L"ICO(\u591a\u5206\u8fa8\u7387)",        L"*.ico",        L".ico"},
    {L"ANI(\u52a8\u753b)",                     L"*.ani",        L".ani"},
    {L"SVG(\u77e2\u91cf)",                     L"*.svg",        L".svg"},
    {L"GIF\u52a8\u753b(\u56fe\u5c42\u4f5c\u4e3a\u5e27)", L"*.gif", L".gif"},
};
static constexpr int kNumNativeTypes =
    sizeof(kNativeTypes) / sizeof(kNativeTypes[0]);

// 本次对话框的完整类型表(原生 + 插件可写回格式 + All): 模态期只读,
// SetFileTypes 的 wchar_t* 与 timer/结果归一化查表共用同一存储
static std::vector<SaveFileType> s_types;

// 构建类型表: 插件登记且具备 save_back_to_source 的格式追加为可另存类型
// (显示名=扩展名大写, 宿主零格式知识); preferredExt(带点,可空)→初始类型索引
static int buildSaveTypes(const std::string& preferredExt) {
    s_types.clear();
    for (int i = 0; i < kNumNativeTypes; i++)
        s_types.push_back({kNativeTypes[i].label, kNativeTypes[i].spec,
                           kNativeTypes[i].defExt});
    for (const auto& pf : PluginHost::instance().editProviderFormats()) {
        if (pf.ext.size() < 2 || pf.ext[0] != '.') continue;   // ".pdf"
        std::wstring ext(pf.ext.begin(), pf.ext.end());        // ascii 扩展名
        std::wstring up = ext;
        for (auto& c : up) c = std::towupper(c);
        bool dup = false;
        for (auto& t : s_types)
            if (_wcsicmp(t.defExt.c_str(), ext.c_str()) == 0) { dup = true; break; }
        if (dup) continue;   // 原生已覆盖(如插件重复登记 .png)
        s_types.push_back({std::move(up), L"*." + ext.substr(1), std::move(ext)});
    }
    s_types.push_back({L"All", L"*.*", L""});
    int prefIdx = -1;
    if (!preferredExt.empty()) {
        std::string e = preferredExt;
        if (e[0] != '.') e = "." + e;
        std::transform(e.begin(), e.end(), e.begin(), ::tolower);
        std::wstring we(e.begin(), e.end());
        for (size_t i = 0; i < s_types.size(); i++)
            if (_wcsicmp(s_types[i].defExt.c_str(), we.c_str()) == 0) {
                prefIdx = (int)i; break;
            }
    }
    return prefIdx;
}

// 输入扩展名(带点) → 文件类型索引(0基), 未知返回-1
// .jpeg 同归 JPEG; .webp 归动画类型(显式输入扩展名时多层意图按动画处理,
// 与"扩展名无索引信息"的既有语义一致)
static int saveFileTypeFromExt(const wchar_t* ext) {
    static const struct { const wchar_t* ext; int typeIdx; } kMap[] = {
        {L".fcc",  0}, {L".avif", 1}, {L".ora",  2}, {L".webp", 3},
        {L".webm", 5}, {L".mp4",  6}, {L".png",  7}, {L".jpg",  8},
        {L".jpeg", 8}, {L".bmp",  9}, {L".tga", 10}, {L".ico", 11},
        {L".ani", 12}, {L".svg", 13}, {L".gif", 14},
    };
    for (auto& m : kMap)
        if (_wcsicmp(ext, m.ext) == 0) return m.typeIdx;
    for (size_t i = kNumNativeTypes; i < s_types.size(); i++)
        if (_wcsicmp(ext, s_types[i].defExt.c_str()) == 0) return (int)i;
    return -1;
}

// ---------------------------------------------------------------------------
// 实时扩展名→类型切换: IFileDialogEvents 无文件名编辑事件,
// 用线程定时器轮询 GetFileName(模态对话框消息泵分发 WM_TIMER)
// ---------------------------------------------------------------------------
static IFileDialog* s_activeSaveDlg = nullptr;

static void CALLBACK saveDlgTimerProc(HWND, UINT, UINT_PTR, DWORD) {
    if (!s_activeSaveDlg) return;
    // Vista+ IFileDialog::GetFileName(LPWSTR*): 系统分配缓冲, 用后必须CoTaskMemFree
    PWSTR name = nullptr;
    if (FAILED(s_activeSaveDlg->GetFileName(&name))) return;
    std::wstring wname(name ? name : L"");
    CoTaskMemFree(name);
    auto dot = wname.find_last_of(L'.');
    if (dot == std::wstring::npos || dot + 1 >= wname.size()) return;
    int typeIdx = saveFileTypeFromExt(wname.c_str() + dot);
    if (typeIdx < 0) return;
    UINT cur = 0;
    s_activeSaveDlg->GetFileTypeIndex(&cur);
    if (cur != (UINT)(typeIdx + 1))
        s_activeSaveDlg->SetFileTypeIndex((UINT)(typeIdx + 1));
}

// UTF-8 → UTF-16
static std::wstring utf8ToWideStr(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (len <= 1) return {};
    std::wstring w(len - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), len);
    return w;
}
// UTF-16 → UTF-8
static std::string wideToStr(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string s(len - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), len, nullptr, nullptr);
    return s;
}

SaveDialogResult editorSaveDialog(const std::string& defaultNameNoExt, // 默认文件名(不带扩展名)
                                  const std::string& initialDir,       // 初始目录(空=系统默认)
                                  std::string& outPath,                // [out] 完整路径(带扩展名)
                                  int& outFilterIndex,                 // [out] 类型索引(1基,已归一化)
                                  const std::string& preferredExt) {   // 首选类型扩展名(空=FCC)
    // COM: S_FALSE=线程已初始化(同样需要配对Uninit); RPC_E_CHANGED_MODE=跳过Uninit
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool needUninit = SUCCEEDED(hrInit);

    IFileSaveDialog* dlg = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IFileSaveDialog, (void**)&dlg);
    if (FAILED(hr) || !dlg) {
        if (needUninit) CoUninitialize();
        return SaveDialogResult::Cancelled;
    }

    // 类型表每次打开重建: 插件登记/卸载即时反映(版本变化无需额外失效标记 —
    // 对话框非模态常驻, 打开瞬间取快照即可)
    int prefIdx = buildSaveTypes(preferredExt);
    std::vector<COMDLG_FILTERSPEC> specs(s_types.size());
    for (size_t i = 0; i < s_types.size(); i++) {
        specs[i].pszName = s_types[i].label.c_str();
        specs[i].pszSpec = s_types[i].spec.c_str();
    }
    dlg->SetFileTypes((UINT)s_types.size(), specs.data());
    // 默认类型: 首选(文档自身格式, 如 PDF 编辑工程)未命中则 FCC 多层
    dlg->SetFileTypeIndex(prefIdx >= 0 ? (UINT)(prefIdx + 1) : 1);
    // 默认文件名(无扩展名): 对话框按当前类型自动追加扩展名
    std::wstring defW = utf8ToWideStr(defaultNameNoExt.empty() ? "image" : defaultNameNoExt);
    dlg->SetFileName(defW.c_str());
    dlg->SetOptions(FOS_OVERWRITEPROMPT | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM);

    if (!initialDir.empty()) {
        std::wstring dirW = utf8ToWideStr(initialDir);
        if (!dirW.empty()) {
            // SHCreateItemFromParsingName(shobjidl.h/shell32): 直接由路径解析建IShellItem
            IShellItem* item = nullptr;
            if (SHCreateItemFromParsingName(dirW.c_str(), nullptr, IID_IShellItem,
                                            (void**)&item) == S_OK && item) {
                dlg->SetDefaultFolder(item);
                item->Release();
            }
        }
    }

    // 实时扩展名→类型切换
    s_activeSaveDlg = dlg;
    UINT_PTR timer = SetTimer(nullptr, 0, 150, saveDlgTimerProc);

    // 模态期间帧循环暂停: 守卫代打主线程心跳(用户慢慢选路径不误报"卡死")
    watchdog::ModalDialogGuard modalGuard;
    OwnedDialogTopmostGuard topmostGuard;  // 对话框后主窗 band 被迁移则恢复
    // owner=主窗: 顶置模式下对话框共享topmost band不被主窗盖住
    bool confirmed = SUCCEEDED(dlg->Show(g_hwnd));

    if (timer) KillTimer(nullptr, timer);
    s_activeSaveDlg = nullptr;

    SaveDialogResult result = SaveDialogResult::Cancelled;
    if (confirmed) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                std::wstring w(path);
                UINT idx = 0;
                dlg->GetFileTypeIndex(&idx);
                // 有效类型索引? (用户点了保存但路径无扩展名时对话框可能返回原样)
                auto dot = w.find_last_of(L'.');
                auto slash = w.find_last_of(L"/\\");
                bool hasExt = (dot != std::wstring::npos) &&
                              (slash == std::wstring::npos || dot > slash);
                if (!hasExt) {
                    // 无扩展名: 按当前类型补默认扩展名(All类型无默认→视为不支持)
                    if (idx >= 1 && idx <= (UINT)s_types.size() &&
                        !s_types[idx - 1].defExt.empty()) {
                        w += s_types[idx - 1].defExt;
                        outPath = wideToStr(w);
                        outFilterIndex = (int)idx;
                        result = SaveDialogResult::Ok;
                    } else {
                        outPath = wideToStr(w);
                        result = SaveDialogResult::UnsupportedExt; // 无扩展名且All类型
                    }
                } else {
                    // 有扩展名: 必须是支持的扩展名(输入扩展名时类型已实时切换,
                    // 类型索引即扩展名对应格式; 拒绝未知扩展名)
                    int typeIdx = saveFileTypeFromExt(w.c_str() + dot);
                    if (typeIdx < 0) {
                        outPath = wideToStr(w);
                        result = SaveDialogResult::UnsupportedExt;
                    } else {
                        outPath = wideToStr(w);
                        outFilterIndex = typeIdx + 1;
                        result = SaveDialogResult::Ok;
                    }
                }
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dlg->Release();
    if (needUninit) CoUninitialize();
    return result;
}

} // namespace editor
#endif // _WIN32
