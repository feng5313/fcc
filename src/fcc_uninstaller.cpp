// fcc Uninstaller — Minimal standalone EXE (~100KB).
// Embedded as RCDATA in installer, extracted at install time.
// No embedded files, no GDI+, no wizard UI — just uninstall logic + confirmation dialog.
// Localized: Chinese locale → Chinese UI, otherwise English.
//
// POLICY: uninstall only removes files that the installer put down (kInstallFiles,
// kept in sync with installer's G_F[] extraction manifest). User-generated data
// (fcc.json settings, .wallpaper backups, scripts.txt, any user files) is kept;
// the install directory is removed only when it becomes empty.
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
    S_UnConf ={L"\u786e\u5b9a\u8981\u5378\u8f7d\u5417\uff1f\n\n\u5c06\u5220\u9664\u5b89\u88c5\u7684\u7a0b\u5e8f\u6587\u4ef6\u3001\u5feb\u6377\u65b9\u5f0f\u548c\u6587\u4ef6\u5173\u8054\u3002\n\u4e2a\u4eba\u8bbe\u7f6e\u4e0e\u7528\u6237\u6587\u4ef6\u5c06\u4fdd\u7559\u3002",
                L"Are you sure you want to uninstall?\n\nInstalled program files, shortcuts and file associations will be removed.\nYour settings and personal files will be kept."},
    S_UnTitle={L"\u5378\u8f7d",  L"Uninstall"},
    S_UnOK   ={L"\u5df2\u6210\u529f\u5378\u8f7d\u3002", L"has been successfully uninstalled."},
    S_UnKept ={L"\u90e8\u5206\u7528\u6237\u6587\u4ef6\u4fdd\u7559\u5728\uff1a", L"Some user files were kept in:"};

static const wchar_t* UNK=L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\fcc";
static const wchar_t* CFGK=L"Software\\fcc";

// === Install manifest: exactly what the installer extracts (keep in sync with installer G_F[]+G_SH[]) ===
static const wchar_t* kInstallFiles[]={
    L"fcc.exe",L"fcc.ico",L"uninstall.exe",
    L"plugins\\fcc_mpv_plugin.dll",L"plugins\\libmpv-2.dll",L"plugins\\fcc_lua_plugin.dll",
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
static std::wstring AppDataDir(){wchar_t p[MAX_PATH];SHGetFolderPathW(0,CSIDL_LOCAL_APPDATA,0,0,p);return std::wstring(p)+L"\\fcc";}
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

// Force-kill all fcc.exe so install files are not locked (including resident instances).
static void KillFcc(){
    DWORD myPid=GetCurrentProcessId();
    for(int attempt=0;attempt<3;attempt++){
        HANDLE snap=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);
        if(snap==INVALID_HANDLE_VALUE)return;
        PROCESSENTRY32W pe{};pe.dwSize=sizeof(pe);
        bool found=false;
        if(Process32FirstW(snap,&pe)){
            do{
                if(_wcsicmp(pe.szExeFile,L"fcc.exe")!=0||pe.th32ProcessID==myPid)continue;
                found=true;
                HANDLE h=OpenProcess(PROCESS_TERMINATE|SYNCHRONIZE,FALSE,pe.th32ProcessID);
                if(h){TerminateProcess(h,0);WaitForSingleObject(h,3000);CloseHandle(h);}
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
// (.cache/.wallpaper are handled by RmDirR in DoUninstall when appropriate)
static void RemoveEmptyDirs(const std::wstring&dir){
    static const wchar_t* subdirs[]={L"plugins",L"lua",L"shaders",
        // #1632: shader 子目录 (MkDirR 创建的嵌套)
        L"shaders\\dx11",L"shaders\\gl",L"shaders\\particle",
        L"shaders\\render",L"shaders\\ripples",L"shaders\\softbody"};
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
static void DoCleanup(const std::wstring&dir){
    // Wait for uninstaller to fully exit and release all file locks
    Sleep(1000);
    // Second pass over the install manifest (uninstall.exe deletes itself in pass 1 → locked)
    DeleteInstallFiles(dir);
    // Drop install dirs only when empty (user files keep them alive on purpose)
    RemoveEmptyDirs(dir);
    // Show success message (uninstaller itself can't show it because it must exit ASAP)
    std::wstring an=std::wstring(AppName())+L" "+FCC_APP_VERSION;
    std::wstring ut=std::wstring(L(S_UnTitle))+L" "+AppName();
    std::wstring us=an+L" "+L(S_UnOK);
    if(GetFileAttributesW(dir.c_str())!=INVALID_FILE_ATTRIBUTES)
        us+=L"\n"+std::wstring(L(S_UnKept))+L"\n"+dir;
    MessageBoxW(0,us.c_str(),ut.c_str(),MB_OK|MB_ICONINFORMATION);
    // Schedule self for deletion on next reboot
    wchar_t self[MAX_PATH];GetModuleFileNameW(0,self,MAX_PATH);
    MoveFileExW(self,0,MOVEFILE_DELAY_UNTIL_REBOOT);
    DeleteFileW(self);
}

static bool DoUninstall(){
    std::wstring dir=AppDataDir(),exe=dir+L"\\fcc.exe";
    // 0. Kill running fcc.exe first (incl. resident) so files can be deleted
    bool wallpaperOn=ShouldRestoreDesktopWallpaper(dir);
    KillFcc();
    // 0b. Desktop-wallpaper mode was active: restore the previous system wallpaper
    //     (headless path inside fcc.exe), then make sure nothing respawned
    bool wallpaperRestored=false;
    if(wallpaperOn){
        wallpaperRestored=RunCmd(exe,L"--desktop-wallpaper-off");
        KillFcc();
    }
    // 1. Unassociate file types
    RunCmd(exe,L"--unassociate_file_types");
    KillFcc(); // unassociate may briefly spawn fcc.exe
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
    // 4. Delete installed files ONLY (user data preserved), empty dirs handled by cleanup
    DeleteInstallFiles(dir,true);
    // 4b. fcc-managed cache trees (no user data): pre-generated caches are
    //     disposable. .wallpaper holds the previous-wallpaper backup — remove it
    //     only when wallpaper restore already ran (backup was consumed), keep it
    //     otherwise so the user can still recover their original wallpaper file.
    if(wallpaperRestored)RmDirR(dir+L"\\.wallpaper");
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
        // Pass app name to cleanup so it can show the success message
        DoUninstall();
        // NOTE: Do NOT show success MessageBox here!
        // The uninstaller process must exit ASAP so cleanup.exe can delete uninstall.exe.
        // cleanup.exe will show the success message after deletion is confirmed.
    }
    return 0;
}
