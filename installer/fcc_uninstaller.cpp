// fcc Uninstaller — Minimal standalone EXE (~100KB).
// Embedded as RCDATA in installer, extracted at install time.
// No embedded files, no GDI+, no wizard UI — just uninstall logic + confirmation dialog.
// Localized: Chinese locale → Chinese UI, otherwise English.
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
static const wchar_t* AppName(){return IsZh()?L"\u98ce\u5439\u5439":L"Flow See See";}
struct L10n{const wchar_t* zh;const wchar_t* en;};
static const wchar_t* L(const L10n&s){return IsZh()?s.zh:s.en;}
static const L10n
    S_UnConf ={L"\u786e\u5b9a\u8981\u5378\u8f7d\u5417\uff1f\n\n\u5c06\u5220\u9664\u6240\u6709\u6587\u4ef6\u3001\u5feb\u6377\u65b9\u5f0f\u548c\u6587\u4ef6\u5173\u8054\u3002",
                L"Are you sure you want to uninstall?\n\nAll files, shortcuts and file associations will be removed."},
    S_UnTitle={L"\u5378\u8f7d",  L"Uninstall"},
    S_UnOK   ={L"\u5df2\u6210\u529f\u5378\u8f7d\u3002", L"has been successfully uninstalled."};

static const wchar_t* UNK=L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\fcc";

// === Path helpers ===
static std::wstring AppDataDir(){wchar_t p[MAX_PATH];SHGetFolderPathW(0,CSIDL_LOCAL_APPDATA,0,0,p);return std::wstring(p)+L"\\fcc";}
static std::wstring DesktopDir(){wchar_t p[MAX_PATH];SHGetFolderPathW(0,CSIDL_DESKTOPDIRECTORY,0,0,p);return std::wstring(p);}
static std::wstring StartMenuDir(){wchar_t p[MAX_PATH];SHGetFolderPathW(0,CSIDL_PROGRAMS,0,0,p);return std::wstring(p)+L"\\fcc";}
static void RmDirR(const std::wstring&d){std::wstring pat=d+L"\\*";WIN32_FIND_DATAW fd;HANDLE h=FindFirstFileW(pat.c_str(),&fd);if(h==INVALID_HANDLE_VALUE)return;do{if(!wcscmp(fd.cFileName,L".")||!wcscmp(fd.cFileName,L".."))continue;std::wstring f=d+L"\\"+fd.cFileName;if(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)RmDirR(f);else DeleteFileW(f.c_str());}while(FindNextFileW(h,&fd));FindClose(h);RemoveDirectoryW(d.c_str());}
static bool RunCmd(const std::wstring&exe,const std::wstring&params){SHELLEXECUTEINFOW si{};si.cbSize=sizeof(si);si.fMask=SEE_MASK_NOCLOSEPROCESS|SEE_MASK_NOASYNC|SEE_MASK_FLAG_NO_UI;si.lpVerb=L"open";si.lpFile=exe.c_str();si.lpParameters=params.c_str();si.nShow=SW_HIDE;if(!ShellExecuteExW(&si)||!si.hProcess)return false;WaitForSingleObject(si.hProcess,120000);CloseHandle(si.hProcess);return true;}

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
// Force-delete directory recursively with retries
static void ForceRmDir(const std::wstring&d){
    for(int attempt=0;attempt<10;attempt++){
        std::wstring pat=d+L"\\*";WIN32_FIND_DATAW fd;
        HANDLE h=FindFirstFileW(pat.c_str(),&fd);
        if(h==INVALID_HANDLE_VALUE){
            // Directory gone or doesn't exist
            if(GetFileAttributesW(d.c_str())==INVALID_FILE_ATTRIBUTES)return;
            RemoveDirectoryW(d.c_str());
            if(GetFileAttributesW(d.c_str())==INVALID_FILE_ATTRIBUTES)return;
            Sleep(500);continue;
        }
        do{
            if(!wcscmp(fd.cFileName,L".")||!wcscmp(fd.cFileName,L".."))continue;
            std::wstring f=d+L"\\"+fd.cFileName;
            if(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)
                ForceRmDir(f);
            else
                ForceDeleteFile(f);
        }while(FindNextFileW(h,&fd));
        FindClose(h);
        RemoveDirectoryW(d.c_str());
        if(GetFileAttributesW(d.c_str())==INVALID_FILE_ATTRIBUTES)return;
        Sleep(500);
    }
    // Final fallback: schedule directory tree for reboot deletion
    MoveFileExW(d.c_str(),0,MOVEFILE_DELAY_UNTIL_REBOOT);
}

// === Cleanup: running from %TEMP%, delete install dir, self-delete on reboot ===
static void DoCleanup(const std::wstring&dir){
    // Wait for uninstaller to fully exit and release all file locks
    Sleep(1000);
    // Force-delete the entire install directory with retries
    ForceRmDir(dir);
    // Show success message (uninstaller itself can't show it because it must exit ASAP)
    std::wstring an=std::wstring(AppName())+L" "+FCC_APP_VERSION;
    std::wstring ut=std::wstring(L(S_UnTitle))+L" "+AppName();
    std::wstring us=an+L" "+L(S_UnOK);
    MessageBoxW(0,us.c_str(),ut.c_str(),MB_OK|MB_ICONINFORMATION);
    // Schedule self for deletion on next reboot
    wchar_t self[MAX_PATH];GetModuleFileNameW(0,self,MAX_PATH);
    MoveFileExW(self,0,MOVEFILE_DELAY_UNTIL_REBOOT);
    DeleteFileW(self);
}

static bool DoUninstall(){
    std::wstring dir=AppDataDir(),exe=dir+L"\\fcc.exe";
    // 0. Kill running fcc.exe first (incl. resident) so files can be deleted
    KillFcc();
    // 1. Unassociate file types
    RunCmd(exe,L"--unassociate_file_types");
    KillFcc(); // unassociate may briefly spawn fcc.exe
    // 2. Delete shortcuts (current name + legacy versioned, both locales)
    static const wchar_t* names[]={L"\u98ce\u5439\u5439",L"Flow See See"};
    std::wstring sm=StartMenuDir(),desk=DesktopDir();
    for(int i=0;i<2;i++){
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
    // 3. Delete registry entry
    RegDeleteTreeW(HKEY_CURRENT_USER,UNK);
    // 4. Delete install files
    RmDirR(dir+L"\\plugins");RmDirR(dir+L"\\scripts");RmDirR(dir+L"\\.cache");RmDirR(dir+L"\\.wallpaper");
    DeleteFileW((dir+L"\\fcc.exe").c_str());
    DeleteFileW((dir+L"\\fcc.ico").c_str());
    // 5. Copy self to temp and launch cleanup from there
    wchar_t selfPath[MAX_PATH];GetModuleFileNameW(0,selfPath,MAX_PATH);
    wchar_t tmpDir[MAX_PATH];GetTempPathW(MAX_PATH,tmpDir);
    std::wstring tmpExe=std::wstring(tmpDir)+L"fcc_cleanup.exe";
    CopyFileW(selfPath,tmpExe.c_str(),FALSE);
    std::wstring cleanupCmd=L"\""+tmpExe+L"\" --cleanup \""+dir+L"\"";
    STARTUPINFOW si{};si.cb=sizeof(si);
    PROCESS_INFORMATION pi{};
    CreateProcessW(0,(LPWSTR)cleanupCmd.c_str(),0,0,FALSE,CREATE_NO_WINDOW,0,0,&si,&pi);
    if(pi.hProcess)CloseHandle(pi.hProcess);
    if(pi.hThread)CloseHandle(pi.hThread);
    return true;
}

int APIENTRY wWinMain(HINSTANCE hI,HINSTANCE,LPWSTR cmd,int){
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // --cleanup mode: delete install dir from temp, self-delete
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
