// fcc Uninstaller — Minimal standalone EXE (~100KB).
// Embedded as RCDATA in installer, extracted at install time.
// No embedded files, no GDI+, no wizard UI — just uninstall logic + confirmation dialog.
// Localized: Chinese locale → Chinese UI, otherwise English.
//
// POLICY: uninstall only removes files that the installer put down (kInstallFiles,
// kept in sync with installer's G_F[] extraction manifest). User-generated data
// (fcc.json settings, .wallpaper backups, scripts.txt, any user files) is kept;
// the install directory is removed only when it becomes empty.
// #1648: install dir = uninstall.exe 自身所在目录(#7795 自定义安装目录支持),
// 不再硬编码 %LOCALAPPDATA%\fcc。
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <string>
#include <vector>
#ifndef FCC_APP_VERSION
#define FCC_APP_VERSION L"1.0.0"
#endif
#pragma comment(lib,"shell32.lib")
#pragma comment(lib,"ole32.lib")
#pragma comment(lib,"advapi32.lib")
#pragma comment(linker,"\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

// === Localization ===
static bool IsZh(){return PRIMARYLANGID(GetUserDefaultUILanguage())==LANG_CHINESE;}
static const wchar_t* AppName(){return IsZh()?L"\u98ce\u5439\u5439":L"Fan See See";}
struct L10n{const wchar_t* zh;const wchar_t* en;};
static const wchar_t* L(const L10n&s){return IsZh()?s.zh:s.en;}
static const L10n
    S_UnConf ={L"\u786e\u5b9a\u8981\u5378\u8f7d\u5417\uff1f\n\n\u5c06\u5220\u9664\u5b89\u88c5\u7684\u7a0b\u5e8f\u6587\u4ef6\u3001\u7f13\u5b58\u3001\u5feb\u6377\u65b9\u5f0f\u548c\u6587\u4ef6\u5173\u8054\u3002",
                L"Are you sure you want to uninstall?\n\nInstalled program files, cache, shortcuts and file associations will be removed."},
    S_UnTitle={L"\u5378\u8f7d",  L"Uninstall"};
    // #1648: S_UnOK/S_UnKept 已随"卸载成功提示窗"一并移除(静默卸载)

static const wchar_t* UNK=L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\fcc";
static const wchar_t* CFGK=L"Software\\fcc";

// === Install manifest: exactly what the installer extracts (keep in sync with installer staging) ===
// #1786R3: 内置清单仅为【旧版安装(无 manifest 文件)】的回退; 新版安装会
// 在安装目录生成 uninstall_manifest.txt(与安装包尾部 100% 同步), 卸载
// 优先按它删除 — 根治本清单漂移(曾漏 ornament/sway/新 particle shader
// 共 8 个文件: 漏删残留 + 陈旧异步 cleanup 与后续重装竞争误删新装文件
// → 安装版 shaders/softbody 缺失 → 运行期 strlen(nullptr) 崩溃)。
static const wchar_t* kInstallFiles[]={
    // 仅安装程序提取的文件。fcc.json/language.json 等运行期自动生成文件
    // (含用户配置)一律不删 — #1648: 禁止乱删非安装文件。
    L"fcc.exe",L"fcc.ico",L"uninstall.exe",L"LICENSE",L"fcc_cli.exe",L"FccThumb.dll",
    L"plugins\\fcc_mpv_plugin.dll",L"plugins\\libmpv-2.dll",L"plugins\\fcc_lua_plugin.dll",
    L"plugins\\fcc_webm_plugin.dll",
    L"lua\\explorer.lua",L"lua\\lrc_download.lua",
    L"fpk\\res.fpk",
    // #1632: shaders (安装器 G_SH[] 全量 — 48个文件)
    L"shaders\\dx11\\hold_ps.hlsl",L"shaders\\dx11\\hold_vs.hlsl",
    L"shaders\\gl\\backend_fs.glsl",L"shaders\\gl\\backend_vs.glsl",
    L"shaders\\particle\\cs_bb_sort.glsl",L"shaders\\particle\\cs_compact.glsl",
    L"shaders\\particle\\cs_emit.glsl",L"shaders\\particle\\cs_fill_sentinel.glsl",
    L"shaders\\particle\\cs_mesh_sort.glsl",L"shaders\\particle\\cs_physics.glsl",
    L"shaders\\particle\\fs_fullscreen_rain.glsl",L"shaders\\particle\\fs_particle.glsl",
    L"shaders\\particle\\fs_particle_mesh.glsl",L"shaders\\particle\\vs_fullscreen_rain.glsl",
    L"shaders\\particle\\vs_particle.glsl",L"shaders\\particle\\vs_particle_mesh.glsl",
    // #1786R3 补齐: particle 新增(#1771 cs_defrag + ripple 三件套)
    L"shaders\\particle\\cs_defrag.glsl",L"shaders\\particle\\fs_ripple_drop.glsl",
    L"shaders\\particle\\fs_ripple_render.glsl",L"shaders\\particle\\fs_ripple_update.glsl",
    L"shaders\\render\\adjust_ps.hlsl",L"shaders\\render\\adjust_vs.hlsl",
    L"shaders\\render\\beauty_adjust_ps.hlsl",L"shaders\\render\\beauty_smooth_ps.hlsl",
    L"shaders\\render\\blur_ps.hlsl",L"shaders\\render\\brush_ps.hlsl",
    L"shaders\\render\\brush_vs.hlsl",L"shaders\\render\\cursor_ps.hlsl",
    L"shaders\\render\\cursor_vs.hlsl",L"shaders\\render\\overlay_ps.hlsl",
    L"shaders\\render\\overlay_vs.hlsl",L"shaders\\render\\overlay_vs_flip.hlsl",
    L"shaders\\render\\ps.hlsl",L"shaders\\render\\vs.hlsl",
    L"shaders\\ripples\\ps_drop.hlsl",L"shaders\\ripples\\ps_render.hlsl",
    L"shaders\\ripples\\ps_update.hlsl",L"shaders\\ripples\\vs_top_left.hlsl",
    L"shaders\\softbody\\cs_bind_rigid_accum.hlsl",L"shaders\\softbody\\cs_bind_rigid_apply.hlsl",
    L"shaders\\softbody\\cs_pbd.hlsl",L"shaders\\softbody\\cs_render.hlsl",
    L"shaders\\softbody\\cs_render_bilinear.hlsl",L"shaders\\softbody\\cs_verlet.hlsl",
    // #1786R3 补齐: ornament/sway(此前整个缺失)
    L"shaders\\ornament\\ps_ornament.hlsl",
    L"shaders\\sway\\cs_recog_a.hlsl",L"shaders\\sway\\cs_recog_b.hlsl",
    L"shaders\\sway\\ps_sway.hlsl",
    // #1797 A2: i18n 翻译外置(官方 6 语言 JSON)
    L"i18n\\zh_CN.json",L"i18n\\en_US.json",L"i18n\\ja_JP.json",
    L"i18n\\fr_FR.json",L"i18n\\de_DE.json",L"i18n\\es_ES.json",
};

// === Path helpers ===
// #1648: AppDataDir 已移除 — 安装目录 = uninstall.exe 自身所在目录(DoUninstall 内取)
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

// #1954: 定向终止持有 FccThumb.dll 的 dllhost.exe(缩略图 COM 代理; 注销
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

// #1648/#7794: 定向杀【安装目录内】的 fcc.exe(完整路径匹配) —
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
                if(_wcsicmp(pe.szExeFile,L"fcc.exe")!=0||pe.th32ProcessID==myPid)continue;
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
// #1786R3: t0 = 卸载时刻(100ns)。仅删除 mtime < t0 的文件 — 异步
// cleanup(fcc_cleanup.exe)与紧随其后的重装并发时, 旧代码无脑删清单文件
// 会误删刚装好的新文件(实测: shaders/softbody 被删 → 安装版运行
// strlen(nullptr) 崩溃)。mtime >= t0 视为并发新装, 一律跳过。
static void ForceDeleteFile(const std::wstring&path,ULONGLONG t0=0){
    // #1786R3: 不存在的文件秒过 — 旧代码对不存在文件也盲跑 10×300ms
    // 重试(cleanup pass2 全是不存在文件 → 58 个×3 秒≈3 分钟! cleanup 长期
    // 滞留后台, 恰是"卸载后立即重装被误删"的竞争窗口放大器)。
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

// === #1786R3: 动态安装清单 ===
// 新版安装器在安装目录生成 uninstall_manifest.txt(UTF-8, 每行一个相对
// 路径, 与安装包尾部文件表 100% 同步)。存在则优先按它删除(文件增删随
// 安装包自动同步, 不再依赖内置清单手工维护); 不存在(旧版安装)回退
// kInstallFiles。返回是否成功加载。
static const wchar_t* kManifestName=L"uninstall_manifest.txt";
static bool LoadManifest(const std::wstring&dir,std::vector<std::wstring>&out){
    HANDLE h=CreateFileW((dir+L"\\"+kManifestName).c_str(),
        GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    if(h==INVALID_HANDLE_VALUE)return false;
    std::string data;
    char buf[4096];DWORD rd;
    while(ReadFile(h,buf,sizeof(buf),&rd,nullptr)&&rd>0)data.append(buf,rd);
    CloseHandle(h);
    std::string cur;
    for(size_t i=0;i<=data.size();i++){
        if(i==data.size()||data[i]=='\n'||data[i]=='\r'){
            if(!cur.empty()){
                int wl=MultiByteToWideChar(CP_UTF8,0,cur.c_str(),(int)cur.size(),nullptr,0);
                if(wl>0){
                    std::wstring w(wl,0);
                    MultiByteToWideChar(CP_UTF8,0,cur.c_str(),(int)cur.size(),&w[0],wl);
                    for(auto&c:w)if(c==L'/')c=L'\\';
                    out.push_back(w);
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
// #1786R3: manifest 优先; t0 时间戳防并发新装误删(见 ForceDeleteFile)。
static void DeleteInstallFiles(const std::wstring&dir,bool skipUninstaller=false,ULONGLONG t0=0){
    std::vector<std::wstring> files;
    if(!LoadManifest(dir,files)){
        files.assign(kInstallFiles,kInstallFiles+sizeof(kInstallFiles)/sizeof(kInstallFiles[0]));
    }
    for(const std::wstring&rel:files){
        if(skipUninstaller&&rel==L"uninstall.exe")continue;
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

// Remove leftover install subdirectories (plugins/lua/shaders) only when empty,
// then the install root itself only when empty.
// #1648: 顺序必须【先深层后浅层】(shaders\dx11 先于 shaders) — 若先判
// shaders 空, 其子目录尚未删, 非空跳过; 子目录删完后不再复查 → 空壳残留。
// (.cache 由 RmDirR 在 DoUninstall 递归删除)
static void RemoveEmptyDirs(const std::wstring&dir){
    static const wchar_t* subdirs[]={
        // #1632: shader 子目录 (MkDirR 创建的嵌套) — 深层在前
        // #1786R3: 补 ornament/sway(此前缺失, 卸载后空壳残留)
        L"shaders\\dx11",L"shaders\\gl",L"shaders\\particle",
        L"shaders\\render",L"shaders\\ripples",L"shaders\\softbody",
        L"shaders\\ornament",L"shaders\\sway",
        L"plugins",L"lua",L"i18n",L"shaders"};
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

// #1894 P2 (docs/pay.md 4.1.3): 清理 HKCU\Software\fcc 但保留付费域数据 —
// R1 = 值 "pay"(加密 PayState 副本, 卸载只经 fcc.exe --pay-uninstall-event 更新
// 不删除, 保证重装计时继承/删除期不计费)。付费域子键(pay/pay_upd)同样保留;
// 其余子键逐个 RegDeleteTreeW, 其余值(热键/关联迁移态等无付费语义)逐个删除。
static bool IsPayName(const wchar_t* n){
    return wcscmp(n,L"pay")==0||wcscmp(n,L"pay_upd")==0;
}
static void CleanAppKeyKeepPay(){
    HKEY k=nullptr;
    if(RegOpenKeyExW(HKEY_CURRENT_USER,CFGK,0,KEY_READ|KEY_WRITE,&k)!=ERROR_SUCCESS)return;
    // 1) 子键: 先收集非付费域名称再删(枚举中直删索引会漂移, 收集后删最稳)
    std::vector<std::wstring> subs;
    for(DWORD i=0;;i++){
        wchar_t name[256];DWORD nlen=256;
        if(RegEnumKeyExW(k,i,name,&nlen,nullptr,nullptr,nullptr,nullptr)!=ERROR_SUCCESS)break;
        name[255]=0;
        if(IsPayName(name))continue;
        subs.push_back(name);
    }
    for(size_t i=0;i<subs.size();i++)RegDeleteTreeW(k,subs[i].c_str());
    // 2) 值: 保留 "pay"; 其余(明文无付费语义的配置卫生项)删除
    std::vector<std::wstring> vals;
    for(DWORD i=0;;i++){
        wchar_t name[512];DWORD nlen=512;
        if(RegEnumValueW(k,i,name,&nlen,nullptr,nullptr,nullptr,nullptr)!=ERROR_SUCCESS)break;
        name[511]=0;
        if(wcscmp(name,L"pay")==0)continue;
        vals.push_back(name);
    }
    for(size_t i=0;i<vals.size();i++)RegDeleteValueW(k,vals[i].c_str());
    RegCloseKey(k);
}

// === Cleanup: running from %TEMP%, finish manifest deletion, self-delete on reboot ===
// #1648: 去除最后的成功提示窗口 — 静默退出。
// #1786R3: t0=卸载时刻下传 — cleanup 是异步 fire-and-forget, 与紧随其后的
// 重装并发时只删 mtime<t0 的旧文件, 刚装好的新文件绝不动。
static void DoCleanup(const std::wstring&dir,ULONGLONG t0){
    // Wait for uninstaller to fully exit and release all file locks
    Sleep(1000);
    // Second pass over the install manifest (uninstall.exe deletes itself in pass 1 → locked)
    // #1786R3: t0=0(解析异常, 见 wWinMain)时放弃删除 — fail-safe, 绝不误删
    if(t0)DeleteInstallFiles(dir,false,t0);
    // Drop install dirs only when empty (user files keep them alive on purpose)
    RemoveEmptyDirs(dir);
    // Schedule self for deletion on next reboot
    wchar_t self[MAX_PATH];GetModuleFileNameW(0,self,MAX_PATH);
    MoveFileExW(self,0,MOVEFILE_DELAY_UNTIL_REBOOT);
    DeleteFileW(self);
}

static bool DoUninstall(){
    // #1648/#7795: 安装目录 = uninstall.exe 自身所在目录(支持自定义安装目录;
    // 控制面板卸载项的 UninstallString 即安装目录内 uninstall.exe)。
    wchar_t selfP[MAX_PATH];
    if(!GetModuleFileNameW(0,selfP,MAX_PATH))return false;
    std::wstring dir(selfP);
    size_t lastSlash=dir.find_last_of(L'\\');
    if(lastSlash==std::wstring::npos)return false;
    dir.resize(lastSlash);
    std::wstring exe=dir+L"\\fcc.exe";
    // #1786R3: 卸载时刻 T0 — 全部删除只针对 mtime<T0 的文件(防异步 cleanup
    // 与后续重装竞争误删刚装好的新文件, 详见 ForceDeleteFile)。
    ULONGLONG t0=0;{
        FILETIME ft;GetSystemTimeAsFileTime(&ft);
        ULARGE_INTEGER u;u.HighPart=ft.dwHighDateTime;u.LowPart=ft.dwLowDateTime;
        t0=u.QuadPart;
    }
    // 0. Kill running fcc.exe in install dir first (incl. resident) so files can be deleted
    //    (#7794: 只杀安装目录内的实例, 不碰其他目录的 fcc.exe)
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
    (void)wallpaperRestored;  // #1648: .wallpaper 不再删除(只删安装文件+.cache)
    // 1. Unassociate file types
    RunCmd(exe,L"--unassociate_file_types");
    KillFccInDir(dir); // unassociate may briefly spawn fcc.exe
    // 1b. #1954: 反注册资源管理器缩略图 Shell 扩展 FccThumb.dll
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
    // 3. Delete registry entries (uninstall entry + app config: hotkey/assoc-migration state)
    // #1894 P2 (docs/pay.md 4.1.3): R1 付费状态副本(HKCU\Software\fcc 值 "pay")
    // 永不删除 — 删除会破坏重装计时继承(删除期不计费)。逐子键删除 +
    // 逐值删除但跳过 "pay" 值与 "pay"/"pay_upd" 子键(付费域键全部保留)。
    RegDeleteTreeW(HKEY_CURRENT_USER,UNK);
    CleanAppKeyKeepPay();
    // 4. Delete installed files ONLY (fcc.json 等运行期生成文件不删),
    //    empty dirs handled by cleanup
    DeleteInstallFiles(dir,true,t0);
    // 4b. fcc-managed cache tree (no user data): pre-generated caches are
    //     disposable → 递归删除 .cache。#1648: 禁止删除任何其他目录/文件。
    RmDirR(dir+L"\\.cache");
    // 5. Copy self to temp and launch cleanup from there
    wchar_t selfPath[MAX_PATH];GetModuleFileNameW(0,selfPath,MAX_PATH);
    wchar_t tmpDir[MAX_PATH];GetTempPathW(MAX_PATH,tmpDir);
    std::wstring tmpExe=std::wstring(tmpDir)+L"fcc_cleanup.exe";
    CopyFileW(selfPath,tmpExe.c_str(),FALSE);
    // #1786R3: T0 以十六进制下传 cleanup(异步 pass 只删旧文件, 并发新装绝不动)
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
    // #1954: --thumb-ext-unregister "<dll>" — 提升副本模式(DoUninstall 内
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
            if(*p==L'"')p++;   // #1786R3: 跳过闭引号 — 漏此步则 T0 解析停在 '"' 上, wcstoull 失败返 0 → 无保护模式误删并发新装文件(实测!)
        }
        else while(*p&&*p!=L' ')dir+=*p++;
        // #1786R3: 可选十六进制 T0 参数(卸载时刻); 缺省/解析失败=0。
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
    // #1786R3: /S(-S) 静默卸载 — 对称安装器 /S 惯例; 自动化部署/无人值守
    // 场景(无交互会话中 MessageBox 创建失败直接返回, 卸载永远无法执行)。
    bool silent=false;
    for(const wchar_t*q=cmd;q&&*q;q++){
        if((*q==L'/'||*q==L'-')&&(q[1]==L's'||q[1]==L'S')&&
           (q[2]==0||q[2]==L' ')){silent=true;break;}
    }
    if(silent){DoUninstall();return 0;}
    std::wstring an=std::wstring(AppName())+L" "+FCC_APP_VERSION;
    std::wstring ut=std::wstring(L(S_UnTitle))+L" "+AppName();
    std::wstring uc=an+L"\n"+L(S_UnConf);
    if(MessageBoxW(0,uc.c_str(),ut.c_str(),MB_YESNO|MB_ICONQUESTION)==IDYES){
        DoUninstall();
        // NOTE: Do NOT show success MessageBox here!
        // The uninstaller process must exit ASAP so cleanup.exe can delete uninstall.exe.
        // (#1648: cleanup 也不再弹窗 — 全程静默)
    }
    return 0;
}
