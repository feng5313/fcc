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
static const wchar_t* kInstallFiles[]={
    // 仅安装程序提取的文件。fcc.json/language.json 等运行期自动生成文件
    // (含用户配置)一律不删 — #1648: 禁止乱删非安装文件。
    L"fcc.exe",L"fcc.ico",L"uninstall.exe",L"LICENSE",L"fcc_cli.exe",
    L"plugins\\fcc_mpv_plugin.dll",L"plugins\\libmpv-2.dll",L"plugins\\fcc_lua_plugin.dll",
    L"plugins\\fcc_webm_plugin.dll",
    L"lua\\explorer.lua",L"lua\\lrc_download.lua",
    // #1632: shaders (安装器 G_SH[] 全量 — 40个文件)
    L"shaders\\dx11\\hold_ps.hlsl",L"shaders\\dx11\\hold_vs.hlsl",
    L"shaders\\gl\\backend_fs.glsl",L"shaders\\gl\\backend_vs.glsl",
    L"shaders\\particle\\cs_bb_sort.glsl",L"shaders\\particle\\cs_compact.glsl",
    L"shaders\\particle\\cs_emit.glsl",L"shaders\\particle\\cs_fill_sentinel.glsl",
    L"shaders\\particle\\cs_mesh_sort.glsl",L"shaders\\particle\\cs_physics.glsl",
    L"shaders\\particle\\fs_fullscreen_rain.glsl",L"shaders\\particle\\fs_particle.glsl",
    L"shaders\\particle\\fs_particle_mesh.glsl",L"shaders\\particle\\vs_fullscreen_rain.glsl",
    L"shaders\\particle\\vs_particle.glsl",L"shaders\\particle\\vs_particle_mesh.glsl",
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
static void ForceDeleteFile(const std::wstring&path){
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

// Delete only the installed files from the manifest (user files are preserved).
// skipUninstaller: uninstall.exe is locked while the uninstaller is still running
// from it — skip it on the first pass; the --cleanup pass deletes it after exit.
static void DeleteInstallFiles(const std::wstring&dir,bool skipUninstaller=false){
    for(const wchar_t* rel:kInstallFiles){
        if(skipUninstaller&&!wcscmp(rel,L"uninstall.exe"))continue;
        ForceDeleteFile(dir+L"\\"+rel);
    }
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
        L"shaders\\dx11",L"shaders\\gl",L"shaders\\particle",
        L"shaders\\render",L"shaders\\ripples",L"shaders\\softbody",
        L"plugins",L"lua",L"shaders"};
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

// === Cleanup: running from %TEMP%, finish manifest deletion, self-delete on reboot ===
// #1648: 去除最后的成功提示窗口 — 静默退出。
static void DoCleanup(const std::wstring&dir){
    // Wait for uninstaller to fully exit and release all file locks
    Sleep(1000);
    // Second pass over the install manifest (uninstall.exe deletes itself in pass 1 → locked)
    DeleteInstallFiles(dir);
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
    // 0. Kill running fcc.exe in install dir first (incl. resident) so files can be deleted
    //    (#7794: 只杀安装目录内的实例, 不碰其他目录的 fcc.exe)
    bool wallpaperOn=ShouldRestoreDesktopWallpaper(dir);
    KillFccInDir(dir);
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
    RegDeleteTreeW(HKEY_CURRENT_USER,UNK);
    RegDeleteTreeW(HKEY_CURRENT_USER,CFGK);
    // 4. Delete installed files ONLY (fcc.json 等运行期生成文件不删),
    //    empty dirs handled by cleanup
    DeleteInstallFiles(dir,true);
    // 4b. fcc-managed cache tree (no user data): pre-generated caches are
    //     disposable → 递归删除 .cache。#1648: 禁止删除任何其他目录/文件。
    RmDirR(dir+L"\\.cache");
    // 5. Copy self to temp and launch cleanup from there
    wchar_t selfPath[MAX_PATH];GetModuleFileNameW(0,selfPath,MAX_PATH);
    wchar_t tmpDir[MAX_PATH];GetTempPathW(MAX_PATH,tmpDir);
    std::wstring tmpExe=std::wstring(tmpDir)+L"fcc_cleanup.exe";
    CopyFileW(selfPath,tmpExe.c_str(),FALSE);
    std::wstring cleanupCmd=L"\""+tmpExe+L"\" --cleanup \""+dir+L"\"";
    STARTUPINFOW si{};si.cb=sizeof(si);
    PROCESS_INFORMATION pi={};
    CreateProcessW(0,(LPWSTR)cleanupCmd.c_str(),0,0,FALSE,CREATE_NO_WINDOW,0,0,&si,&pi);
    if(pi.hProcess)CloseHandle(pi.hProcess);
    if(pi.hThread)CloseHandle(pi.hThread);
    return true;
}

int APIENTRY wWinMain(HINSTANCE hI,HINSTANCE,LPWSTR cmd,int){
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // --cleanup mode: finish manifest deletion from temp, self-delete
    if(wcsstr(cmd,L"--cleanup")){
        const wchar_t*p=wcsstr(cmd,L"--cleanup");
        p+=9;while(*p==L' ')p++;
        std::wstring dir;
        if(*p==L'"'){p++;while(*p&&*p!=L'"')dir+=*p++;}
        else while(*p&&*p!=L' ')dir+=*p++;
        DoCleanup(dir);
        return 0;
    }
    // --uninstall mode: show confirmation, do uninstall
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
