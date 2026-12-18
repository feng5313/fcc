// fcc Uninstaller — Minimal standalone EXE (~100KB).
// Embedded as RCDATA in installer, extracted at install time.
// No embedded files, no GDI+, no wizard UI — just uninstall logic + confirmation dialog.
// Localized: 6 official languages (zh_CN/en_US/ja_JP/fr_FR/de_DE/es_ES),
// language chain mirrors the main app (fcc.json "language" → system UI language).
//
// POLICY: uninstall only removes files that the installer put down (kInstallFiles,
// kept in sync with installer's G_F[] extraction manifest). User-generated data
// (fcc.json settings, .wallpaper backups, scripts.txt, any user files) is kept —
// including market-downloaded extensions/plugins (#2624风主令) and the entire
// HKCU\Software\FanSeeSee key (config + pay domain + po_* order records);
// the install directory is removed only when it becomes empty.
// #2624: additionally removes the MSIX wrapper package (fcc app entry) when the
// installer stub recorded its family name (HKCU\Software\FanSeeSee\msix_family).
// install dir = uninstall.exe 自身所在目录(支持自定义安装目录)。
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <winstring.h>    // HSTRING (#2624: MSIX 包装包联动移除)
#include <roapi.h>        // RoGetActivationFactory
#include <inspectable.h>  // IInspectable
#include <string>
#include <vector>

#ifdef FCC_SELF_SEAL
#include "self_seal.h"  // #2413(风主令): Release 运行期自校验
#include "app_names.h"  // #3494: 主程序产物名(零依赖 constexpr)
#endif
#ifndef FCC_APP_VERSION
#define FCC_APP_VERSION L"1.0.0"
#endif
#pragma comment(lib,"shell32.lib")
#pragma comment(lib,"ole32.lib")
#pragma comment(lib,"advapi32.lib")
#pragma comment(lib,"runtimeobject.lib")  // #2624: WinRT C-ABI(RoGetActivationFactory/WindowsCreateString)
#pragma comment(linker,"\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

// === Localization — 6官方语言(与主程序 i18n.h Language 枚举/官方json一致) ===
// 语言链与主程序一致: 安装目录 fcc.json "language"(用户在设置界面选择,
// main_startup.cpp 启动读取)优先 → 否则 GetUserDefaultUILanguage() 按
// PRIMARYLANGID 映射(与 i18n.cpp I18n::init() 同款)。卸载器保持极简
// (不引JSON库): fcc.json "language" 用轻量字段探测(仿
// JsonDesktopWallpaperEnabled), 文案全部内置6语言表。
enum {LNG_EN=0,LNG_ZH,LNG_JA,LNG_FR,LNG_DE,LNG_ES};
static int g_lang=LNG_EN;
struct L10n{const wchar_t* v[6];};  // [en,zh,ja,fr,de,es] — 与 LNG_* 序一致
static const wchar_t* L(const L10n&s){return s.v[g_lang];}
static const L10n
    S_AppName ={{L"Fan See See",L"\u98ce\u5439\u5439",L"Fan See See",L"Fan See See",L"Fan See See",L"Fan See See"}},
    S_UnConf  ={{L"Are you sure you want to uninstall?\n\nInstalled program files, cache, shortcuts and file associations will be removed.",
                 L"\u786e\u5b9a\u8981\u5378\u8f7d\u5417\uff1f\n\n\u5c06\u5220\u9664\u5b89\u88c5\u7684\u7a0b\u5e8f\u6587\u4ef6\u3001\u7f13\u5b58\u3001\u5feb\u6377\u65b9\u5f0f\u548c\u6587\u4ef6\u5173\u8054\u3002",
                 L"アンインストールしてもよろしいですか？\n\nインストールされたプログラムファイル、キャッシュ、ショートカット、ファイルの関連付けが削除されます。",
                 L"Voulez-vous vraiment désinstaller ?\n\nLes fichiers du programme installés, le cache, les raccourcis et les associations de fichiers seront supprimés.",
                 L"Möchten Sie wirklich deinstallieren?\n\nInstallierte Programmdateien, Cache, Verknüpfungen und Dateizuordnungen werden entfernt.",
                 L"¿Seguro que desea desinstalar?\n\nSe eliminarán los archivos del programa instalados, la caché, los accesos directos y las asociaciones de archivos."}},
    S_UnTitle ={{L"Uninstall",L"\u5378\u8f7d",L"アンインストール",L"Désinstaller",L"Deinstallieren",L"Desinstalar"}},
    S_Msix    ={{L"\n\nThe fcc app (MSIX installer) will also be removed.",
                 L"\n\n将同时移除 fcc 应用（MSIX 安装程序）。",
                 L"\n\nfcc アプリ（MSIX インストーラー）も削除されます。",
                 L"\n\nL'application fcc (installateur MSIX) sera également supprimée.",
                 L"\n\nDie fcc-App (MSIX-Installer) wird ebenfalls entfernt.",
                 L"\n\nLa aplicación fcc (instalador MSIX) también se eliminará."}},
    S_SealFail={{L"Integrity check failed: uninstaller corrupted or tampered, reinstall before uninstalling",
                 L"文件校验失败: 卸载程序已损坏或被篡改, 请重新安装后再卸载",
                 L"整合性チェックに失敗しました: アンインストーラーが破損または改ざされています。再インストールしてからアンインストールしてください",
                 L"Échec de la vérification d'intégrité : le désinstalleur est corrompu ou altéré, réinstallez avant de désinstaller",
                 L"Integritätsprüfung fehlgeschlagen: Deinstallationsprogramm beschädigt oder manipuliert, bitte neu installieren",
                 L"Error de verificación de integridad: el desinstalador está dañado o alterado, reinstale antes de desinstalar"}};
    // (静默卸载: 无成功提示文案)

// 轻量探测 fcc.json "language":"xx_XX" — 不引JSON解析(保持卸载器
// 极简), 仅匹配6官方语言代码; 遍历全部"language"出现处(防嵌套无关
// 字段在前遮挡顶层值), 皆非官方code(custom)/缺文件 → -1 回退系统语言。
static int JsonLang(const std::wstring& jsonPath){
    HANDLE hf=CreateFileW(jsonPath.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    if(hf==INVALID_HANDLE_VALUE)return -1;
    DWORD sz=GetFileSize(hf,nullptr);
    if(sz==0||sz>4*1024*1024){CloseHandle(hf);return -1;}
    std::string data(sz,'\0');DWORD rd=0;
    BOOL ok=ReadFile(hf,&data[0],sz,&rd,nullptr);CloseHandle(hf);
    if(!ok||rd==0)return -1;
    data.resize(rd);
    size_t pos=0;
    for(;;){
        size_t p=data.find("\"language\"",pos);
        if(p==std::string::npos)return -1;
        pos=p+10;
        size_t c=data.find(':',p);
        if(c==std::string::npos||c>p+40)continue;  // 窗口防跨字段误匹配
        size_t i=c+1;
        while(i<data.size()&&(data[i]==' '||data[i]=='\t'||data[i]=='\r'||data[i]=='\n'))i++;
        if(i>=data.size()||data[i]!='"')continue;
        size_t e=data.find('"',i+1);
        if(e==std::string::npos)continue;
        std::string code=data.substr(i+1,e-i-1);
        if(code=="en_US")return LNG_EN;
        if(code=="zh_CN")return LNG_ZH;
        if(code=="ja_JP")return LNG_JA;
        if(code=="fr_FR")return LNG_FR;
        if(code=="de_DE")return LNG_DE;
        if(code=="es_ES")return LNG_ES;
        // 非官方code(如custom) — 继续找下一个"language"(顶层值可能在后)
    }
}

// 一次性检测(所有UI文案之前调用; --cleanup/--thumb-ext-unregister 等
// 无UI分支不依赖语言, 检测失败静默回退英文)。
static void DetectLang(){
    wchar_t self[MAX_PATH]{};
    if(GetModuleFileNameW(0,self,MAX_PATH)){
        std::wstring d(self);
        size_t p=d.find_last_of(L'\\');
        if(p!=std::wstring::npos){
            int j=JsonLang(d.substr(0,p)+L"\\fcc.json");
            if(j>=0){g_lang=j;return;}
        }
    }
    switch(PRIMARYLANGID(GetUserDefaultUILanguage())){
    case LANG_CHINESE: g_lang=LNG_ZH;break;
    case LANG_JAPANESE:g_lang=LNG_JA;break;
    case LANG_FRENCH:  g_lang=LNG_FR;break;
    case LANG_GERMAN:  g_lang=LNG_DE;break;
    case LANG_SPANISH: g_lang=LNG_ES;break;
    default:           g_lang=LNG_EN;break;
    }
}

static const wchar_t* UNK=L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\FanSeeSee";
static const wchar_t* CFGK=L"Software\\FanSeeSee";

// === Install manifest: exactly what the installer extracts (keep in sync with installer staging) ===
// 内置清单仅为【旧版安装(无 manifest 文件)】的回退; 新版安装会
// 在安装目录生成 uninstall_manifest.txt(与安装包尾部 100% 同步), 卸载
// 优先按它删除。
// shaders 段整体不含 — 安装版 shaders 已打包进 fpk\res.fpk(vfs 虚拟路径,
// 清单含该文件); 安装目录 shaders/ 子目录若存在必为用户自定义文件,
// 卸载器一律不碰(DeleteInstallFiles/RemoveEmptyDirs 均无任何 shaders 条目)。
static const wchar_t* kInstallFiles[]={
    // 仅安装程序提取的文件。fcc.json 等运行期自动生成文件
    // (含用户配置)一律不删 — 禁止乱删非安装文件。
    // (#2624) 本清单仅作两处兜底: ①无 manifest 的旧版安装回退删除表;
    // ②旧版 manifest(无哨兵)中 plugins\ 用户插件的内置白名单。
    // 新版清单由安装器写入并以哨兵行精确分区 — 不再依赖本表同步。
    // (#3494) 改名: 主程序 FanSeeSee.exe + 符号表 FanSeeSee.map; 命令行代理 fcc.exe;
    // 旧版产物 fcc_cli.exe/fcc_cli.map/fcc.map(旧主程序符号表)一并列入, 卸载旧版安装残留。
    L"FanSeeSee.exe",L"FanSeeSee.map",L"fcc.exe",L"fcc.map",L"fcc.ico",L"uninstall.exe",L"LICENSE",
    L"fcc_cli.exe",L"fcc_cli.map",L"map.hash",L"FccThumb.dll",
    L"plugins\\fcc_mpv_plugin.dll",L"plugins\\libmpv-2.dll",L"plugins\\fcc_lua_plugin.dll",
    L"plugins\\fcc_webm_plugin.dll",L"plugins\\fcc_videoenc_plugin.dll",
    L"lua\\explorer.lua",
    L"fpk\\res.fpk",
    // i18n 翻译外置(官方 6 语言 JSON)
    L"i18n\\zh_CN.json",L"i18n\\en_US.json",L"i18n\\ja_JP.json",
    L"i18n\\fr_FR.json",L"i18n\\de_DE.json",L"i18n\\es_ES.json",
};

// (#2624风主令) 用户下载内容不随卸载删除: 市场安装的扩展(extensions\*)
// 与插件(plugins\ 下非内置)。新版清单以哨兵行精确分区(见 LoadManifest),
// 本过滤仅兜底旧版清单(市场产物曾被追加, 无哨兵可辨)。
static bool IsUserContentRel(const std::wstring& rel){
    if(_wcsnicmp(rel.c_str(),L"extensions\\",11)==0)return true;
    if(_wcsnicmp(rel.c_str(),L"plugins\\",8)==0){
        for(const wchar_t* f:kInstallFiles)
            if(_wcsicmp(rel.c_str(),f)==0)return false;  // 内置白名单
        return true;
    }
    return false;
}

// === Path helpers ===
// 安装目录 = uninstall.exe 自身所在目录(DoUninstall 内取)
static std::wstring DesktopDir(){wchar_t p[MAX_PATH];SHGetFolderPathW(0,CSIDL_DESKTOPDIRECTORY,0,0,p);return std::wstring(p);}
static std::wstring StartMenuDir(){wchar_t p[MAX_PATH];SHGetFolderPathW(0,CSIDL_PROGRAMS,0,0,p);return std::wstring(p)+L"\\fcc";}

// CreateProcessW — wait for the real process (ShellExecuteExW may return an
// intermediate shell-launcher handle on modern Windows, breaking the wait).
static bool RunCmd(const std::wstring&exe,const std::wstring&params){
    std::wstring exeDir=exe.substr(0,exe.find_last_of(L'\\'));
    std::wstring cmd=L"\""+exe+L"\" "+params;
    STARTUPINFOW si{};si.cb=sizeof(si);si.dwFlags=STARTF_USESHOWWINDOW;si.wShowWindow=SW_HIDE;
    PROCESS_INFORMATION pi{};
    if(!CreateProcessW(nullptr,&cmd[0],nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,exeDir.c_str(),&si,&pi))return false;
    WaitForSingleObject(pi.hProcess,120000);
    CloseHandle(pi.hProcess);CloseHandle(pi.hThread);return true;}

// 定向终止持有 FccThumb.dll 的 dllhost.exe(缩略图 COM 代理; 注销
// 后不立即卸载模块) → 否则步骤4删除失败残留。完整模块路径匹配, 不误伤
// 其他 shell 扩展的 dllhost。
static void KillDllhostHolding(const std::wstring&dllPath){
    std::wstring want=dllPath;
    for(auto&c:want)if(c>=L'A'&&c<=L'Z')c=(wchar_t)(c-L'A'+L'a');
    HANDLE snap=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);
    if(snap==INVALID_HANDLE_VALUE)return;
    PROCESSENTRY32W pe{};pe.dwSize=sizeof(pe);
    if(Process32FirstW(snap,&pe)){
        do{
            if(_wcsicmp(pe.szExeFile,L"dllhost.exe")!=0)continue;
            HANDLE ms=CreateToolhelp32Snapshot(TH32CS_SNAPMODULE,pe.th32ProcessID);
            if(ms==INVALID_HANDLE_VALUE)continue;
            MODULEENTRY32W me{};me.dwSize=sizeof(me);
            bool hit=false;
            if(Module32FirstW(ms,&me)){
                do{
                    std::wstring m=me.szExePath;
                    for(auto&c:m)if(c>=L'A'&&c<=L'Z')c=(wchar_t)(c-L'A'+L'a');
                    if(m==want){hit=true;break;}
                }while(Module32NextW(ms,&me));
            }
            CloseHandle(ms);
            if(hit){
                if(HANDLE h=OpenProcess(PROCESS_TERMINATE|SYNCHRONIZE,FALSE,pe.th32ProcessID)){
                    TerminateProcess(h,0);WaitForSingleObject(h,3000);CloseHandle(h);
                }
            }
        }while(Process32NextW(snap,&pe));
    }
    CloseHandle(snap);
}

// 定向杀【安装目录内】的 fcc.exe(完整路径匹配) —
// 禁止乱杀其他目录的 fcc.exe(可能是用户正在使用的另一份)。
static void KillFccInDir(const std::wstring&dir){
    DWORD myPid=GetCurrentProcessId();
    std::wstring want=dir;
    while(!want.empty()&&want.back()==L'\\')want.pop_back();
    if(want.empty())return;
    for(auto&c:want)if(c>=L'A'&&c<=L'Z')c=(wchar_t)(c-L'A'+L'a');
    for(int attempt=0;attempt<3;attempt++){
        HANDLE snap=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);
        if(snap==INVALID_HANDLE_VALUE)return;
        PROCESSENTRY32W pe{};pe.dwSize=sizeof(pe);
        bool found=false;
        if(Process32FirstW(snap,&pe)){
            do{
                // (#3494) 主程序 FanSeeSee.exe + 代理/旧主程序 fcc.exe, 限安装目录内
                if((_wcsicmp(pe.szExeFile,L"FanSeeSee.exe")!=0&&_wcsicmp(pe.szExeFile,L"fcc.exe")!=0)||pe.th32ProcessID==myPid)continue;
                HANDLE h=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|PROCESS_TERMINATE|SYNCHRONIZE,FALSE,pe.th32ProcessID);
                if(!h)continue;
                wchar_t path[MAX_PATH]{};
                DWORD sz=MAX_PATH;
                std::wstring exeDir;
                if(QueryFullProcessImageNameW(h,0,path,&sz)){
                    exeDir=path;
                    size_t p=exeDir.find_last_of(L'\\');
                    if(p!=std::wstring::npos)exeDir.resize(p);
                    for(auto&c:exeDir)if(c>=L'A'&&c<=L'Z')c=(wchar_t)(c-L'A'+L'a');
                }
                if(exeDir==want){  // 只杀安装目录内的实例
                    found=true;
                    TerminateProcess(h,0);WaitForSingleObject(h,3000);
                }
                CloseHandle(h);
            }while(Process32NextW(snap,&pe));
        }
        CloseHandle(snap);
        if(!found)return;
        Sleep(400);
    }
}

// Simple recursive delete (for fcc-managed cache trees: .cache/.wallpaper)
static void RmDirR(const std::wstring&d){
    std::wstring pat=d+L"\\*";WIN32_FIND_DATAW fd;
    HANDLE h=FindFirstFileW(pat.c_str(),&fd);
    if(h==INVALID_HANDLE_VALUE)return;
    do{
        if(!wcscmp(fd.cFileName,L".")||!wcscmp(fd.cFileName,L".."))continue;
        std::wstring f=d+L"\\"+fd.cFileName;
        if(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)RmDirR(f);
        else DeleteFileW(f.c_str());
    }while(FindNextFileW(h,&fd));
    FindClose(h);
    RemoveDirectoryW(d.c_str());
}

// Force-delete a single file with retries
// t0 = 卸载时刻(100ns)。仅删除 mtime < t0 的文件 — 异步
// cleanup(fcc_cleanup.exe)与紧随其后的重装并发时, 无脑删清单文件会误删
// 刚装好的新文件。mtime >= t0 视为并发新装, 一律跳过。
static void ForceDeleteFile(const std::wstring&path,ULONGLONG t0=0){
    // 不存在的文件秒过 — 对不存在文件盲跑 10×300ms 重试会让 cleanup
    // 长期滞留后台(放大与重装的竞争窗口)。
    if(GetFileAttributesW(path.c_str())==INVALID_FILE_ATTRIBUTES)return;
    if(t0){
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if(GetFileAttributesExW(path.c_str(),GetFileExInfoStandard,&fa)){
            ULARGE_INTEGER ul;
            ul.HighPart=fa.ftLastWriteTime.dwHighDateTime;
            ul.LowPart=fa.ftLastWriteTime.dwLowDateTime;
            if(ul.QuadPart>=t0)return;  // 新于卸载时刻: 并发新装, 绝不动
        }
    }
    for(int i=0;i<10;i++){
        if(DeleteFileW(path.c_str()))return;
        // Try clearing read-only attribute
        SetFileAttributesW(path.c_str(),FILE_ATTRIBUTE_NORMAL);
        if(DeleteFileW(path.c_str()))return;
        Sleep(300);
    }
    // Schedule for deletion on next reboot as fallback
    MoveFileExW(path.c_str(),0,MOVEFILE_DELAY_UNTIL_REBOOT);
}

// === 动态安装清单 ===
// 新版安装器在安装目录生成 uninstall_manifest.txt(UTF-8, 每行一个相对
// 路径, 与安装包尾部文件表 100% 同步), 末尾哨兵行 "#user-content" 分区:
// 哨兵前=安装包文件(卸载删除); 哨兵后=用户域内容(市场插件/扩展, 卸载
// 保留, #2624风主令)。存在则优先按它删除; 不存在(旧版安装)回退
// kInstallFiles + IsUserContentRel 兜底。返回是否成功加载;
// userFrom=out.size() 表示无哨兵(旧版清单), 否则 out[userFrom..] 为用户域。
static const wchar_t* kManifestName=L"uninstall_manifest.txt";
static const char* kManifestSentinelA="#user-content";  // 与安装器 kManifestSentinel 一致
static bool LoadManifest(const std::wstring&dir,std::vector<std::wstring>&out,size_t&userFrom){
    out.clear();
    userFrom=(size_t)-1;
    HANDLE h=CreateFileW((dir+L"\\"+kManifestName).c_str(),
        GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    if(h==INVALID_HANDLE_VALUE)return false;
    std::string data;
    char buf[4096];DWORD rd;
    while(ReadFile(h,buf,sizeof(buf),&rd,nullptr)&&rd>0)data.append(buf,rd);
    CloseHandle(h);
    std::string cur;
    bool afterSentinel=false;
    for(size_t i=0;i<=data.size();i++){
        if(i==data.size()||data[i]=='\n'||data[i]=='\r'){
            if(!cur.empty()){
                if(!afterSentinel&&cur==kManifestSentinelA){
                    afterSentinel=true;
                    userFrom=out.size();
                }else{
                    int wl=MultiByteToWideChar(CP_UTF8,0,cur.c_str(),(int)cur.size(),nullptr,0);
                    if(wl>0){
                        std::wstring w(wl,0);
                        MultiByteToWideChar(CP_UTF8,0,cur.c_str(),(int)cur.size(),&w[0],wl);
                        for(auto&c:w)if(c==L'/')c=L'\\';
                        out.push_back(w);
                    }
                }
                cur.clear();
            }
        }else cur+=data[i];
    }
    return !out.empty();
}

// Delete only the installed files from the manifest (user files are preserved).
// skipUninstaller: uninstall.exe is locked while the uninstaller is still running
// from it — skip it on the first pass; the --cleanup pass deletes it after exit.
// manifest 优先(哨兵分区: 用户域跳过); 无哨兵旧清单经 IsUserContentRel
// 兜底过滤; t0 时间戳防并发新装误删(见 ForceDeleteFile)。
// 安装版 shaders 已打包进 fpk/res.fpk(vfs 虚拟路径) — 卸载只删清单文件
// (含 fpk\res.fpk), **不碰安装目录 shaders/ 子目录**(可能存放用户自定义文件)。
static void DeleteInstallFiles(const std::wstring&dir,bool skipUninstaller=false,ULONGLONG t0=0){
    std::vector<std::wstring> files;
    size_t userFrom=(size_t)-1;
    if(!LoadManifest(dir,files,userFrom)){
        files.assign(kInstallFiles,kInstallFiles+sizeof(kInstallFiles)/sizeof(kInstallFiles[0]));
    }
    for(size_t i=0;i<files.size();i++){
        const std::wstring&rel=files[i];
        if(skipUninstaller&&rel==L"uninstall.exe")continue;
        if(userFrom!=(size_t)-1&&i>=userFrom)continue;  // 哨兵后=用户域内容
        if(IsUserContentRel(rel))continue;              // 旧版清单兜底
        ForceDeleteFile(dir+L"\\"+rel,t0);
    }
    // 清单文件自身也要删除(cleanup pass 2 / manifest 加载失败后残留)
    ForceDeleteFile(dir+L"\\"+kManifestName,t0);
}

// Directory contains no entries other than . / .. ?
static bool IsDirEmpty(const std::wstring&d){
    std::wstring pat=d+L"\\*";WIN32_FIND_DATAW fd;
    HANDLE h=FindFirstFileW(pat.c_str(),&fd);
    if(h==INVALID_HANDLE_VALUE)return true;
    bool empty=true;
    do{
        if(wcscmp(fd.cFileName,L".")&&wcscmp(fd.cFileName,L"..")){empty=false;break;}
    }while(FindNextFileW(h,&fd));
    FindClose(h);
    return empty;
}

// Remove leftover install subdirectories (plugins/lua/i18n/fpk/include)
// only when empty, then the install root itself only when empty.
// shaders 子目录条目全部不含 — 安装版 shaders 已打包进
// fpk/res.fpk, 安装目录 shaders/ 若存在必为用户自定义文件, 卸载器不碰。
// extensions/ 不含 — 市场扩展目录=用户内容(#2624), 永不删。
// (.cache 由 RmDirR 在 DoUninstall 递归删除)
static void RemoveEmptyDirs(const std::wstring&dir){
    static const wchar_t* subdirs[]={
        L"plugins",L"lua",L"i18n",L"fpk",L"include"};
    for(const wchar_t* s:subdirs){
        std::wstring d=dir+L"\\"+s;
        if(GetFileAttributesW(d.c_str())!=INVALID_FILE_ATTRIBUTES&&(GetFileAttributesW(d.c_str())&FILE_ATTRIBUTE_DIRECTORY)
            &&IsDirEmpty(d))
            RemoveDirectoryW(d.c_str());
    }
    if(IsDirEmpty(dir))RemoveDirectoryW(dir.c_str());
}

// === Desktop-wallpaper detection: uninstall must restore the previous system wallpaper ===
// (mirrors installer's ShouldRestoreDesktopWallpaper; uses fcc.json "desktop_wallpaper"
//  object, HKCU Run value, and the desktop pid file)
static bool JsonDesktopWallpaperEnabled(const std::wstring& jsonPath){
    HANDLE hf=CreateFileW(jsonPath.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    if(hf==INVALID_HANDLE_VALUE)return false;
    DWORD sz=GetFileSize(hf,nullptr);
    if(sz==0||sz>4*1024*1024){CloseHandle(hf);return false;}
    std::string data(sz,'\0');DWORD rd=0;
    BOOL ok=ReadFile(hf,&data[0],sz,&rd,nullptr);CloseHandle(hf);
    if(!ok||rd==0)return false;
    data.resize(rd);
    size_t p=data.find("\"desktop_wallpaper\"");
    if(p==std::string::npos)return false;
    size_t e=data.find("\"enabled\"",p);
    if(e==std::string::npos||e>p+500)return false;
    size_t c=data.find(':',e);
    if(c==std::string::npos)return false;
    size_t i=c+1;
    while(i<data.size()&&(data[i]==' '||data[i]=='\t'||data[i]=='\r'||data[i]=='\n'))i++;
    return data.compare(i,4,"true")==0;
}
static bool HasDesktopWallpaperRunKey(){
    HKEY key=nullptr;
    if(RegOpenKeyExW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",0,KEY_READ,&key)!=ERROR_SUCCESS)
        return false;
    wchar_t buf[1024]={};DWORD typ=0,cb=sizeof(buf);
    LONG er=RegQueryValueExW(key,L"fcc_desktop_wallpaper",nullptr,&typ,(LPBYTE)buf,&cb);
    RegCloseKey(key);
    return er==ERROR_SUCCESS&&buf[0]!=0;
}
static bool HasDesktopWallpaperPidFile(const std::wstring& dir){
    std::wstring path=dir+L"\\desktop_wallpaper.pid";
    HANDLE hf=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    if(hf==INVALID_HANDLE_VALUE)return false;
    char buf[32]={};DWORD rd=0;ReadFile(hf,buf,sizeof(buf)-1,&rd,nullptr);CloseHandle(hf);
    if(rd==0)return false;
    DWORD pid=(DWORD)strtoul(buf,nullptr,10);
    if(pid==0)return false;
    HANDLE h=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid);
    if(!h)return false;
    DWORD exitCode=0;bool alive=GetExitCodeProcess(h,&exitCode)&&exitCode==STILL_ACTIVE;
    CloseHandle(h);
    return alive;
}
static bool ShouldRestoreDesktopWallpaper(const std::wstring& dir){
    if(JsonDesktopWallpaperEnabled(dir+L"\\fcc.json"))return true;
    if(HasDesktopWallpaperRunKey())return true;
    if(HasDesktopWallpaperPidFile(dir))return true;
    return false;
}

// === #2624: MSIX 包装包联动移除 ===
// Windows 对 MSIX 卸载无公开钩子(系统应用界面卸载 MSIX 项只移除包本身),
// 由本卸载器联动: installer_stub 在包身份环境把包装包 FamilyName(版本无关)
// 记录到 HKCU\Software\FanSeeSee\msix_family — Publisher 随签名证书动态,
// 只能运行期实录; 卸载经典安装同时按 FamilyName 枚举并移除包装包, 使
// 两个卸载入口(uninstall.exe 直启 / 系统设置卸载项)都达成全清。
//
// WinRT PackageManager 最小 ABI 手工声明: COM 接口 vtable 一经发布不可变,
// 方法顺序与 SDK winrt/windows.management.deployment.h v1 契约一致
// (IPackageManager IID 9a7d4b65-5e8f-4fc7-a2e5-7f6925cb8b53)。迭代器与
// Package/PackageId 指针均由调用直接返回(免 QI, 无需参数化接口 IID)。
// WinRT 接口一律继承 IInspectable(vtable 含 GetIids/GetRuntimeClassName/
// GetTrustLevel 三槽位) — 手工声明基类必须同为 IInspectable, 槽位才对得上。
namespace msixabi {

enum AsyncStatus{Started=0,Completed=1,Canceled=2,Errored=3};

struct IIterator_Package;
struct IIterable_Package:IInspectable{  // First = 接口首个方法(槽位7)
    virtual HRESULT STDMETHODCALLTYPE First(IIterator_Package**) = 0;
};
struct IPackageId;
struct IPackage:IInspectable{           // get_Id = 接口首个方法(槽位7)
    virtual HRESULT STDMETHODCALLTYPE get_Id(IPackageId**) = 0;
};
struct IPackageId:IInspectable{         // get_FullName 为第 7 个方法(槽位13)
    virtual HRESULT STDMETHODCALLTYPE get_Name(HSTRING*) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Version(void*) = 0;      // PackageVersion 4×UINT32
    virtual HRESULT STDMETHODCALLTYPE get_Architecture(int*) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ResourceId(HSTRING*) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Publisher(HSTRING*) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_PublisherId(HSTRING*) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_FullName(HSTRING*) = 0;
};
struct IIterator_Package:IInspectable{
    virtual HRESULT STDMETHODCALLTYPE get_Current(IPackage**) = 0;   // 槽位7
    virtual HRESULT STDMETHODCALLTYPE MoveNext(boolean*) = 0;        // 槽位8
    virtual HRESULT STDMETHODCALLTYPE get_HasCurrent(boolean*) = 0;  // 槽位9
};
MIDL_INTERFACE("00000035-0000-0000-C000-000000000046")
IActivationFactory : IInspectable{
    virtual HRESULT STDMETHODCALLTYPE ActivateInstance(IInspectable**) = 0;
};
MIDL_INTERFACE("00000036-0000-0000-C000-000000000046")
IAsyncInfo : IInspectable{
    virtual HRESULT STDMETHODCALLTYPE get_Status(AsyncStatus*) = 0;   // 槽位7
    virtual HRESULT STDMETHODCALLTYPE get_ErrorCode(HRESULT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Id(unsigned int*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Cancel() = 0;
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};
// vtable 顺序=SDK ABI 头 v1; 未调用槽位取二进制等价的占位签名
MIDL_INTERFACE("9a7d4b65-5e8f-4fc7-a2e5-7f6925cb8b53")
IPackageManager : IInspectable{
    virtual HRESULT STDMETHODCALLTYPE AddPackageAsync(IUnknown*,IUnknown*,int,IUnknown**) = 0;
    virtual HRESULT STDMETHODCALLTYPE UpdatePackageAsync(IUnknown*,IUnknown*,int,IUnknown**) = 0;
    virtual HRESULT STDMETHODCALLTYPE RemovePackageAsync(HSTRING packageFullName,IUnknown** deploymentOperation) = 0;
    virtual HRESULT STDMETHODCALLTYPE StagePackageAsync(IUnknown*,IUnknown*,IUnknown**) = 0;
    virtual HRESULT STDMETHODCALLTYPE RegisterPackageAsync(IUnknown*,IUnknown*,int,IUnknown**) = 0;
    virtual HRESULT STDMETHODCALLTYPE FindPackages(IIterable_Package**) = 0;
    virtual HRESULT STDMETHODCALLTYPE FindPackagesByUserSecurityId(HSTRING,IIterable_Package**) = 0;
    virtual HRESULT STDMETHODCALLTYPE FindPackagesByNamePublisher(HSTRING,HSTRING,IIterable_Package**) = 0;
    virtual HRESULT STDMETHODCALLTYPE FindPackagesByUserSecurityIdNamePublisher(HSTRING,HSTRING,HSTRING,IIterable_Package**) = 0;
    virtual HRESULT STDMETHODCALLTYPE FindUsers(HSTRING,IUnknown**) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPackageState(HSTRING,int) = 0;
    virtual HRESULT STDMETHODCALLTYPE FindPackageByPackageFullName(HSTRING,IPackage**) = 0;
    virtual HRESULT STDMETHODCALLTYPE CleanupPackageForUserAsync(HSTRING,HSTRING,IUnknown**) = 0;
    virtual HRESULT STDMETHODCALLTYPE FindPackagesByPackageFamilyName(HSTRING packageFamilyName,IIterable_Package** packageCollection) = 0;
    virtual HRESULT STDMETHODCALLTYPE FindPackagesByUserSecurityIdPackageFamilyName(HSTRING,HSTRING,IIterable_Package**) = 0;
    virtual HRESULT STDMETHODCALLTYPE FindPackageByUserSecurityIdPackageFullName(HSTRING,HSTRING,IPackage**) = 0;
};

} // namespace msixabi

// 读 stub 实录的包装包 FamilyName(值不存在返回 false)
static bool RegReadMsixFamily(std::wstring& out){
    out.clear();
    HKEY k=nullptr;
    if(RegOpenKeyExW(HKEY_CURRENT_USER,CFGK,0,KEY_READ,&k)!=ERROR_SUCCESS)
        return false;
    wchar_t buf[256]={};
    DWORD cb=sizeof(buf),typ=0;
    bool ok=RegQueryValueExW(k,L"msix_family",nullptr,&typ,(LPBYTE)buf,&cb)==ERROR_SUCCESS
            &&typ==REG_SZ&&buf[0];
    RegCloseKey(k);
    if(ok)out=buf;
    return ok;
}

// 移除 FamilyName 名下全部包装包(当前用户域, 无需提权)。尽力而为静默容错:
// 包不存在=枚举为空 no-op; 包 in-use/移除失败跳过(重装可再走本流程)。
static void RemoveMsixWrapper(const std::wstring& family){
    if(family.empty())return;
    bool comInit=SUCCEEDED(CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED));
    const wchar_t* kCls=L"Windows.Management.Deployment.PackageManager";
    HSTRING hsFamily=nullptr,hsClass=nullptr;
    msixabi::IActivationFactory* factory=nullptr;
    IInspectable* inst=nullptr;
    msixabi::IPackageManager* pm=nullptr;
    msixabi::IIterable_Package* iterable=nullptr;
    if(WindowsCreateString(family.c_str(),(UINT32)family.size(),&hsFamily)==S_OK&&
       WindowsCreateString(kCls,(UINT32)wcslen(kCls),&hsClass)==S_OK&&
       RoGetActivationFactory(hsClass,__uuidof(msixabi::IActivationFactory),
                              (void**)&factory)==S_OK&&factory&&
       factory->ActivateInstance(&inst)==S_OK&&inst&&
       inst->QueryInterface(__uuidof(msixabi::IPackageManager),(void**)&pm)==S_OK&&pm&&
       pm->FindPackagesByPackageFamilyName(hsFamily,&iterable)==S_OK&&iterable){
        msixabi::IIterator_Package* it=nullptr;
        if(iterable->First(&it)==S_OK&&it){
            for(;;){
                boolean has=FALSE;
                if(it->get_HasCurrent(&has)!=S_OK||!has)break;
                msixabi::IPackage* pkg=nullptr;
                if(it->get_Current(&pkg)==S_OK&&pkg){
                    msixabi::IPackageId* pid=nullptr;
                    if(pkg->get_Id(&pid)==S_OK&&pid){
                        HSTRING full=nullptr;
                        if(pid->get_FullName(&full)==S_OK&&full){
                            IUnknown* op=nullptr;
                            if(pm->RemovePackageAsync(full,&op)==S_OK&&op){
                                // 部署由服务端执行, 进程退出会中断客户端代理 → 轮询等待(≤15s)
                                msixabi::IAsyncInfo* ai=nullptr;
                                if(op->QueryInterface(__uuidof(msixabi::IAsyncInfo),
                                                       (void**)&ai)==S_OK&&ai){
                                    for(int i=0;i<150;i++){
                                        msixabi::AsyncStatus st;
                                        if(ai->get_Status(&st)!=S_OK||
                                           st!=msixabi::Started)break;
                                        Sleep(100);
                                    }
                                    ai->Release();
                                }
                                op->Release();
                            }
                            WindowsDeleteString(full);
                        }
                        pid->Release();
                    }
                    pkg->Release();
                }
                boolean moved=FALSE;
                if(it->MoveNext(&moved)!=S_OK||!moved)break;
            }
            it->Release();
        }
    }
    if(iterable)iterable->Release();
    if(pm)pm->Release();
    if(inst)inst->Release();
    if(factory)factory->Release();
    if(hsClass)WindowsDeleteString(hsClass);
    if(hsFamily)WindowsDeleteString(hsFamily);
    if(comInit)CoUninitialize();
}

// === Cleanup: running from %TEMP%, finish manifest deletion, self-delete on reboot ===
// 静默退出, 无成功提示窗口。
// t0=卸载时刻下传 — cleanup 是异步 fire-and-forget, 与紧随其后的
// 重装并发时只删 mtime<t0 的旧文件, 刚装好的新文件绝不动。
static void DoCleanup(const std::wstring&dir,ULONGLONG t0){
    // Wait for uninstaller to fully exit and release all file locks
    Sleep(1000);
    // Second pass over the install manifest (uninstall.exe deletes itself in pass 1 → locked)
    // t0=0(解析异常, 见 wWinMain)时放弃删除 — fail-safe, 绝不误删
    if(t0)DeleteInstallFiles(dir,false,t0);
    // Drop install dirs only when empty (user files keep them alive on purpose)
    RemoveEmptyDirs(dir);
    // Schedule self for deletion on next reboot
    wchar_t self[MAX_PATH];GetModuleFileNameW(0,self,MAX_PATH);
    MoveFileExW(self,0,MOVEFILE_DELAY_UNTIL_REBOOT);
    DeleteFileW(self);
}

static bool DoUninstall(){
    // 安装目录 = uninstall.exe 自身所在目录(支持自定义安装目录;
    // 控制面板卸载项的 UninstallString 即安装目录内 uninstall.exe)。
    wchar_t selfP[MAX_PATH];
    if(!GetModuleFileNameW(0,selfP,MAX_PATH))return false;
    std::wstring dir(selfP);
    size_t lastSlash=dir.find_last_of(L'\\');
    if(lastSlash==std::wstring::npos)return false;
    dir.resize(lastSlash);
    std::wstring exe=dir+L"\\"+appname::kMainExeW;   // (#3494) 主程序(卸载联动 --autostart-off 等)
    // #2624: 先读 stub 实录的 MSIX FamilyName(步骤 3 会清该值), 卸载尾部
    // 据它联动移除 MSIX 包装包
    std::wstring msixFamily;
    RegReadMsixFamily(msixFamily);
    // 卸载时刻 T0 — 全部删除只针对 mtime<T0 的文件(防异步 cleanup
    // 与后续重装竞争误删刚装好的新文件, 详见 ForceDeleteFile)。
    ULONGLONG t0=0;{
        FILETIME ft;GetSystemTimeAsFileTime(&ft);
        ULARGE_INTEGER u;u.HighPart=ft.dwHighDateTime;u.LowPart=ft.dwLowDateTime;
        t0=u.QuadPart;
    }
    // 0. Kill running fcc.exe in install dir first (incl. resident) so files can be deleted
    //    (只杀安装目录内的实例, 不碰其他目录的 fcc.exe)
    bool wallpaperOn=ShouldRestoreDesktopWallpaper(dir);
    KillFccInDir(dir);
    // 0a. 付费计时卸载事件: fcc.exe 密文内核写 unl/counter 并同步三副本后退出
    //     (明文卸载器仅触发, 不含付费语义/加密栈; docs/pay.md §4.1.3)
    RunCmd(exe,L"--pay-uninstall-event");
    // 0b. Desktop-wallpaper mode was active: restore the previous system wallpaper
    //     (headless path inside fcc.exe), then make sure nothing respawned
    bool wallpaperRestored=false;
    if(wallpaperOn){
        wallpaperRestored=RunCmd(exe,L"--desktop-wallpaper-off");
        KillFccInDir(dir);
    }
    (void)wallpaperRestored;  // .wallpaper 不删除(只删安装文件+.cache)
    // 1. Unassociate file types
    RunCmd(exe,L"--unassociate_file_types");
    KillFccInDir(dir); // unassociate may briefly spawn fcc.exe
    // 1a. (#16629) 清除登录自启动项(HKCU必清+HKLM尽力; fcc.exe --autostart-off)
    RunCmd(exe,L"--autostart-off");
    KillFccInDir(dir); // autostart-off may briefly spawn fcc.exe
    // 1b. 反注册资源管理器缩略图 Shell 扩展 FccThumb.dll
    //     Win11 24H2 注册在 HKLM(需提升) → 以 runas 启动自身副本执行
    //     --thumb-ext-unregister(UAC 显示"风吹吹卸载程序", 副本内已提升
    //     调 regsvr32 /u, 无二次 UAC); 拒绝 UAC/失败 → 进程内
    //     DllUnregisterServer(DLL 双清 HKLM+HKCU, 无权限的 hive 清不掉
    //     但失败容错继续; 注册表残键无碍)
    {
        std::wstring thumbDll=dir+L"\\FccThumb.dll";
        bool elevated=false;
        wchar_t selfP[MAX_PATH];
        if(GetModuleFileNameW(0,selfP,MAX_PATH)){
            wchar_t*paramBuf=_wcsdup((L"--thumb-ext-unregister \""+thumbDll+L"\"").c_str());
            SHELLEXECUTEINFOW sei={};
            sei.cbSize=sizeof(sei);
            sei.fMask=SEE_MASK_NOCLOSEPROCESS;
            sei.lpVerb=L"runas";
            sei.lpFile=selfP;
            sei.lpParameters=paramBuf;
            sei.nShow=SW_HIDE;
            if(ShellExecuteExW(&sei)&&sei.hProcess){
                WaitForSingleObject(sei.hProcess,30000);
                DWORD code=STILL_ACTIVE;
                GetExitCodeProcess(sei.hProcess,&code);
                CloseHandle(sei.hProcess);
                elevated=(code==0);
            }
            free(paramBuf);
        }
        if(!elevated){
            HMODULE h=LoadLibraryW(thumbDll.c_str());
            if(h){
                typedef HRESULT(STDAPICALLTYPE *RegFn)();
                RegFn fn=(RegFn)GetProcAddress(h,"DllUnregisterServer");
                if(fn)fn();
                FreeLibrary(h);
            }
        }
        // dllhost 可能仍持有 FccThumb.dll(注销不卸载已加载模块) →
        // 定向终止, 否则步骤4 DeleteInstallFiles 删不掉而残留
        KillDllhostHolding(thumbDll);
    }
    // 2. Delete shortcuts (current name + legacy names incl. initial-version "fcc",
    //    both locales, plus legacy versioned "Name 1.2.3.lnk")
    static const wchar_t* names[]={L"\u98ce\u5439\u5439",L"Fan See See",L"fcc"};
    std::wstring sm=StartMenuDir(),desk=DesktopDir();
    for(int i=0;i<3;i++){
        DeleteFileW((desk+L"\\"+names[i]+L".lnk").c_str());
        DeleteFileW((sm+L"\\"+names[i]+L".lnk").c_str());
        std::wstring pat=std::wstring(names[i])+L" *.lnk";
        WIN32_FIND_DATAW fd;HANDLE h;
        h=FindFirstFileW((desk+L"\\"+pat).c_str(),&fd);
        if(h!=INVALID_HANDLE_VALUE){do{DeleteFileW((desk+L"\\"+fd.cFileName).c_str());}while(FindNextFileW(h,&fd));FindClose(h);}
        h=FindFirstFileW((sm+L"\\"+pat).c_str(),&fd);
        if(h!=INVALID_HANDLE_VALUE){do{DeleteFileW((sm+L"\\"+fd.cFileName).c_str());}while(FindNextFileW(h,&fd));FindClose(h);}
    }
    RemoveDirectoryW(sm.c_str());
    // 3. Delete registry entries — 仅卸载入口键。HKCU\Software\FanSeeSee
    //    整键保留(#2624风主令): 热键/关联迁移态等注册表配置 + 付费域
    //    (值 "pay" R1 副本, 子键 pay/pay_upd, po_<订单号> 订单记录)全部
    //    留给重装继承, 订单信息永不随卸载丢失。内部联动标记 msix_family
    //    为过期数据, 单独清除。
    RegDeleteTreeW(HKEY_CURRENT_USER,UNK);
    RegDeleteKeyValueW(HKEY_CURRENT_USER,CFGK,L"msix_family");
    // 4. Delete installed files ONLY (fcc.json 等运行期生成文件不删; 用户
    //    下载的扩展/插件保留 — IsUserContentRel), empty dirs handled by cleanup
    DeleteInstallFiles(dir,true,t0);
    // 4b. fcc-managed cache tree (no user data): pre-generated caches are
    //     disposable → 递归删除 .cache。禁止删除任何其他目录/文件。
    RmDirR(dir+L"\\.cache");
    // 4c. #2624: 联动移除 MSIX 包装包(fcc 应用/fcc 安装程序系统入口) —
    //     双卸载入口语义对称; 包装包不存在/移除失败静默容错
    RemoveMsixWrapper(msixFamily);
    // 5. Copy self to temp and launch cleanup from there
    wchar_t selfPath[MAX_PATH];GetModuleFileNameW(0,selfPath,MAX_PATH);
    wchar_t tmpDir[MAX_PATH];GetTempPathW(MAX_PATH,tmpDir);
    std::wstring tmpExe=std::wstring(tmpDir)+L"fcc_cleanup.exe";
    CopyFileW(selfPath,tmpExe.c_str(),FALSE);
    // T0 以十六进制下传 cleanup(异步 pass 只删旧文件, 并发新装绝不动)
    wchar_t t0buf[32];swprintf(t0buf,32,L"%016llx",(unsigned long long)t0);
    std::wstring cleanupCmd=L"\""+tmpExe+L"\" --cleanup \""+dir+L"\" "+t0buf;
    STARTUPINFOW si{};si.cb=sizeof(si);
    PROCESS_INFORMATION pi={};
    CreateProcessW(0,(LPWSTR)cleanupCmd.c_str(),0,0,FALSE,CREATE_NO_WINDOW,0,0,&si,&pi);
    if(pi.hProcess)CloseHandle(pi.hProcess);
    if(pi.hThread)CloseHandle(pi.hThread);
    return true;
}

int APIENTRY wWinMain(HINSTANCE hI,HINSTANCE,LPWSTR cmd,int){
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    DetectLang();  // i18n: 6语言检测(fcc.json优先), 所有UI文案之前
#ifdef FCC_SELF_SEAL
    // #2413(风主令): Release 运行期自校验 — 自身 PE 代码段 MD5 封印比对
    {
        const char* why = nullptr;
        if (!selfseal::verifySelfPath(nullptr, &why)) {
            // MB_TOPMOST: 其他fcc实例顶置时本消息框不被盖住(本进程尚无窗口)
            MessageBoxW(0, L(S_SealFail), L"fcc", MB_ICONERROR | MB_OK | MB_TOPMOST);
            return 1;
        }
    }
#endif
    // --thumb-ext-unregister "<dll>" — 提升副本模式(DoUninstall 内
    // 以 runas 启动自身, UAC 显示"风吹吹卸载程序"而非 regsvr32)。
    // 已提升, 直接调 regsvr32 /u(继承令牌, 无二次 UAC), 退出码=结果。
    if(wcsstr(cmd,L"--thumb-ext-unregister")){
        const wchar_t*p=wcsstr(cmd,L"--thumb-ext-unregister");
        p+=22;while(*p==L' ')p++;
        std::wstring dll;
        if(*p==L'"'){p++;while(*p&&*p!=L'"')dll+=*p++;}
        else while(*p&&*p!=L' ')dll+=*p++;
        // 仅接受 FccThumb.dll(防误注销任意 DLL)
        size_t s=dll.find_last_of(L"/\\");
        std::wstring base=(s!=std::wstring::npos)?dll.substr(s+1):dll;
        int code=1;
        if(_wcsicmp(base.c_str(),L"FccThumb.dll")==0&&!dll.empty()){
            std::wstring full=L"regsvr32.exe /s /u \""+dll+L"\"";
            STARTUPINFOW si{};si.cb=sizeof(si);
            si.dwFlags=STARTF_USESHOWWINDOW;si.wShowWindow=SW_HIDE;
            PROCESS_INFORMATION pi={};
            if(CreateProcessW(nullptr,&full[0],nullptr,nullptr,FALSE,
                CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi)){
                WaitForSingleObject(pi.hProcess,30000);
                DWORD ec=1;GetExitCodeProcess(pi.hProcess,&ec);
                CloseHandle(pi.hProcess);CloseHandle(pi.hThread);
                code=(ec==STILL_ACTIVE)?1:(int)ec;
            }
        }
        return code;
    }
    // --cleanup mode: finish manifest deletion from temp, self-delete
    if(wcsstr(cmd,L"--cleanup")){
        const wchar_t*p=wcsstr(cmd,L"--cleanup");
        p+=9;while(*p==L' ')p++;
        std::wstring dir;
        if(*p==L'"'){p++;while(*p&&*p!=L'"')dir+=*p++;
            if(*p==L'"')p++;   // 跳过闭引号 — 漏此步则 T0 解析失败返 0 → 无保护模式误删并发新装文件
        }
        else while(*p&&*p!=L' ')dir+=*p++;
        // 可选十六进制 T0 参数(卸载时刻); 缺省/解析失败=0。
        // fail-safe: T0 无效时【放弃删除】(只清空目录+自删) — cleanup 唯一
        // 调用方是本程序 DoUninstall(总是带 T0), t0=0 只可能是解析异常,
        // 宁可残留文件也绝不误删并发新装文件。
        while(*p==L' ')p++;
        ULONGLONG t0=0;
        if(*p)t0=wcstoull(p,nullptr,16);
        DoCleanup(dir,t0);
        return 0;
    }
    // --uninstall mode: show confirmation, do uninstall
    // /S(-S) 静默卸载 — 对称安装器 /S 惯例; 自动化部署/无人值守
    // 场景(无交互会话中 MessageBox 创建失败直接返回, 卸载永远无法执行)。
    bool silent=false;
    for(const wchar_t*q=cmd;q&&*q;q++){
        if((*q==L'/'||*q==L'-')&&(q[1]==L's'||q[1]==L'S')&&
           (q[2]==0||q[2]==L' ')){silent=true;break;}
    }
    if(silent){DoUninstall();return 0;}
    std::wstring an=std::wstring(L(S_AppName))+L" "+FCC_APP_VERSION;
    std::wstring ut=std::wstring(L(S_UnTitle))+L" "+L(S_AppName);
    std::wstring uc=an+L"\n"+L(S_UnConf);
    // #2624: 检测到 MSIX 包装包 → 提示联动移除 fcc 应用安装入口
    {
        std::wstring fam;
        if(RegReadMsixFamily(fam))
            uc+=L(S_Msix);
    }
    // MB_TOPMOST: 其他fcc实例顶置时本确认框不被盖住(本进程尚无窗口)
    if(MessageBoxW(0,uc.c_str(),ut.c_str(),MB_YESNO|MB_ICONQUESTION|MB_TOPMOST)==IDYES){
        DoUninstall();
        // NOTE: Do NOT show success MessageBox here!
        // The uninstaller process must exit ASAP so cleanup.exe can delete uninstall.exe.
        // (cleanup 也不弹窗 — 全程静默)
    }
    return 0;
}
