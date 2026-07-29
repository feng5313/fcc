// fcc Installer — Standalone EXE. No MSI/Windows Installer dependency.
// Install to %LOCALAPPDATA%\fcc, perUser, with uninstall support.
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>
#include <gdiplus.h>
#include <string>
#ifndef FCC_APP_VERSION
#define FCC_APP_VERSION L"1.0.0"
#endif
#define APP_NAME L"Flow See See"
#pragma comment(lib,"shell32.lib")
#pragma comment(lib,"ole32.lib")
#pragma comment(lib,"advapi32.lib")
#pragma comment(lib,"gdiplus.lib")
#pragma comment(linker,"\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

// === Embedded files (RCDATA resources, see CMakeLists.txt) ===
struct EF { const wchar_t* rn; const wchar_t* tp; };
static const EF G_F[] = {
    {L"FILE_fcc_exe",L"fcc.exe"},{L"FILE_fcc_ico",L"fcc.ico"},
    {L"FILE_mpv_plugin",L"plugins\\fcc_mpv_plugin.dll"},
    {L"FILE_libmpv",L"plugins\\libmpv-2.dll"},
    {L"FILE_lua_plugin",L"plugins\\fcc_lua_plugin.dll"},
    {L"FILE_explorer_lua",L"scripts\\explorer.lua"},
    {L"FILE_lrc_lua",L"scripts\\lrc.lua"},
};
static const int G_FC = 7;
static const wchar_t* UNK = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\fcc";

// === Path helpers ===
static std::wstring AppDataDir(){wchar_t p[MAX_PATH];SHGetFolderPathW(0,CSIDL_LOCAL_APPDATA,0,0,p);return std::wstring(p)+L"\\fcc";}
static std::wstring DesktopDir(){wchar_t p[MAX_PATH];SHGetFolderPathW(0,CSIDL_DESKTOPDIRECTORY,0,0,p);return std::wstring(p);}
static std::wstring StartMenuDir(){wchar_t p[MAX_PATH];SHGetFolderPathW(0,CSIDL_PROGRAMS,0,0,p);return std::wstring(p)+L"\\fcc";}
static bool MkDirR(const std::wstring&d){DWORD a=GetFileAttributesW(d.c_str());if(a!=INVALID_FILE_ATTRIBUTES&&(a&FILE_ATTRIBUTE_DIRECTORY))return true;size_t pos=d.find_last_of(L'\\');if(pos!=std::wstring::npos&&pos>3&&!MkDirR(d.substr(0,pos)))return false;return CreateDirectoryW(d.c_str(),0)!=0;}
static void RmDirR(const std::wstring&d){std::wstring pat=d+L"\\*";WIN32_FIND_DATAW fd;HANDLE h=FindFirstFileW(pat.c_str(),&fd);if(h==INVALID_HANDLE_VALUE)return;do{if(!wcscmp(fd.cFileName,L".")||!wcscmp(fd.cFileName,L".."))continue;std::wstring f=d+L"\\"+fd.cFileName;if(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)RmDirR(f);else DeleteFileW(f.c_str());}while(FindNextFileW(h,&fd));FindClose(h);RemoveDirectoryW(d.c_str());}
static bool RunCmd(const std::wstring&exe,const std::wstring&params){SHELLEXECUTEINFOW si{};si.cbSize=sizeof(si);si.fMask=SEE_MASK_NOCLOSEPROCESS|SEE_MASK_NOASYNC|SEE_MASK_FLAG_NO_UI;si.lpVerb=L"open";si.lpFile=exe.c_str();si.lpParameters=params.c_str();si.nShow=SW_HIDE;if(!ShellExecuteExW(&si)||!si.hProcess)return false;WaitForSingleObject(si.hProcess,120000);CloseHandle(si.hProcess);return true;}
static bool MkLnk(const std::wstring&tgt,const std::wstring&lnk,const std::wstring&ico){IShellLinkW*sl=0;IPersistFile*pf=0;bool ok=false;CoInitialize(0);if(SUCCEEDED(CoCreateInstance(CLSID_ShellLink,0,CLSCTX_INPROC_SERVER,IID_IShellLinkW,(void**)&sl))){sl->SetPath(tgt.c_str());std::wstring wd=tgt.substr(0,tgt.find_last_of(L'\\'));sl->SetWorkingDirectory(wd.c_str());if(!ico.empty())sl->SetIconLocation(ico.c_str(),0);if(SUCCEEDED(sl->QueryInterface(IID_IPersistFile,(void**)&pf))){if(SUCCEEDED(pf->Save(lnk.c_str(),TRUE)))ok=true;pf->Release();}sl->Release();}CoUninitialize();return ok;}

// === Extract ===
static bool Extract(HMODULE hM,const EF&ef,const std::wstring&dst){HRSRC hr=FindResourceW(hM,ef.rn,RT_RCDATA);if(!hr)return false;HGLOBAL hm=LoadResource(hM,hr);if(!hm)return false;DWORD sz=SizeofResource(hM,hr);void*d=LockResource(hm);if(!d||!sz)return false;std::wstring f=dst+L"\\"+ef.tp;size_t pos=f.find_last_of(L'\\');if(pos!=std::wstring::npos)MkDirR(f.substr(0,pos));HANDLE hf=CreateFileW(f.c_str(),GENERIC_WRITE,0,0,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,0);if(hf==INVALID_HANDLE_VALUE)return false;DWORD wr=0;WriteFile(hf,d,sz,&wr,0);CloseHandle(hf);return wr==sz;}

// === Install/Uninstall ===
struct IOpts{bool sc,as,dk;};
static bool DoInstall(HMODULE hM,const std::wstring&dir,const IOpts&o){
    if(!MkDirR(dir))return false;
    for(int i=0;i<G_FC;i++)if(!Extract(hM,G_F[i],dir))return false;
    std::wstring exe=dir+L"\\fcc.exe";
    if(o.sc){MkDirR(dir+L"\\shader_cache");RunCmd(exe,L"--gen-shader-cache \""+dir+L"\\shader_cache\"");}
    if(o.as)RunCmd(exe,L"--associate_file_types");
    std::wstring ico=dir+L"\\fcc.ico",sm=StartMenuDir();MkDirR(sm);
    std::wstring lnkName=APP_NAME L" " FCC_APP_VERSION;
    MkLnk(exe,sm+L"\\"+lnkName+L".lnk",ico);
    if(o.dk)MkLnk(exe,DesktopDir()+L"\\"+lnkName+L".lnk",ico);
    // Copy self as uninstaller
    wchar_t selfPath[MAX_PATH]; GetModuleFileNameW(0,selfPath,MAX_PATH);
    std::wstring unExe=dir+L"\\uninstall.exe";
    CopyFileW(selfPath,unExe.c_str(),FALSE);
    HKEY k;RegCreateKeyExW(HKEY_CURRENT_USER,UNK,0,0,0,KEY_WRITE,0,&k,0);
    std::wstring un=L"\""+unExe+L"\" --uninstall",di=exe+L",0";
    std::wstring dn=APP_NAME L" " FCC_APP_VERSION;
    RegSetValueExW(k,L"DisplayName",0,REG_SZ,(BYTE*)dn.c_str(),(dn.size()+1)*2);
    RegSetValueExW(k,L"UninstallString",0,REG_SZ,(BYTE*)un.c_str(),(un.size()+1)*2);
    RegSetValueExW(k,L"InstallLocation",0,REG_SZ,(BYTE*)dir.c_str(),(dir.size()+1)*2);
    RegSetValueExW(k,L"DisplayIcon",0,REG_SZ,(BYTE*)di.c_str(),(di.size()+1)*2);
    RegSetValueExW(k,L"Publisher",0,REG_SZ,(BYTE*)L"fcc",8);
    DWORD one=1;RegSetValueExW(k,L"NoModify",0,REG_DWORD,(BYTE*)&one,4);RegSetValueExW(k,L"NoRepair",0,REG_DWORD,(BYTE*)&one,4);
    RegCloseKey(k);return true;}
// Cleanup mode: running from %TEMP%, delete install dir entirely, then self-delete.
static void DoCleanup(const std::wstring&dir){
    // Wait briefly for the original uninstaller to exit and release file locks
    Sleep(500);
    // Delete everything in the install directory
    RmDirR(dir);
    // Self-delete: schedule this temp exe for deletion on next reboot
    wchar_t self[MAX_PATH];GetModuleFileNameW(0,self,MAX_PATH);
    MoveFileExW(self,0,MOVEFILE_DELAY_UNTIL_REBOOT);
    // Best-effort immediate self-delete via rename-on-reboot already scheduled.
    // Also try direct delete (works if OS hasn't locked us)
    DeleteFileW(self);
}
static bool DoUninstall(){
    std::wstring dir=AppDataDir(),exe=dir+L"\\fcc.exe";
    // 1. Unassociate file types
    RunCmd(exe,L"--unassociate_file_types");
    // 2. Delete shortcuts
    std::wstring sm=StartMenuDir();
    std::wstring lnkName=APP_NAME L" " FCC_APP_VERSION;
    DeleteFileW((sm+L"\\"+lnkName+L".lnk").c_str());RemoveDirectoryW(sm.c_str());
    DeleteFileW((DesktopDir()+L"\\"+lnkName+L".lnk").c_str());
    // 3. Delete registry entry
    RegDeleteTreeW(HKEY_CURRENT_USER,UNK);
    // 4. Delete install files (except uninstall.exe itself which is running)
    RmDirR(dir+L"\\plugins");RmDirR(dir+L"\\scripts");RmDirR(dir+L"\\shader_cache");
    DeleteFileW((dir+L"\\fcc.exe").c_str());
    DeleteFileW((dir+L"\\fcc.ico").c_str());
    // 5. Copy self to temp and launch cleanup from there (no cmd.exe, no window flash)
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

// === Wizard UI ===
enum Pg{PG_WEL,PG_LIC,PG_OPT,PG_INS,PG_DONE};
static struct{HFONT hF,hTF,hBF;Pg pg=PG_WEL;bool licOk=false;IOpts opts{1,1,1};HMODULE hM;HWND hW;HICON hIco;
    Gdiplus::GdiplusStartupInput gdiSI;ULONG_PTR gdiToken;Gdiplus::Image* img=0;}UI;
// Load fcc.jpg from RCDATA resource into Gdiplus::Image
static void LoadWelcomeImage(){
    HRSRC hR=FindResourceW(UI.hM,L"FILE_fcc_jpg",RT_RCDATA);
    if(!hR)return;DWORD sz=SizeofResource(UI.hM,hR);HGLOBAL hG=LoadResource(UI.hM,hR);void*d=LockResource(hG);
    HGLOBAL hCopy=GlobalAlloc(GMEM_MOVEABLE,sz);void*p=GlobalLock(hCopy);memcpy(p,d,sz);GlobalUnlock(hCopy);
    IStream* stream=0;CreateStreamOnHGlobal(hCopy,TRUE,&stream);
    UI.img=new Gdiplus::Image(stream);
    stream->Release();}
static void UpdBtns(){bool ins=UI.pg==PG_INS;bool done=UI.pg==PG_DONE;
    ShowWindow(GetDlgItem(UI.hW,101),(done||ins)?SW_HIDE:SW_SHOW);
    EnableWindow(GetDlgItem(UI.hW,101),UI.pg>PG_WEL&&!ins&&!done);
    ShowWindow(GetDlgItem(UI.hW,103),(done||ins)?SW_HIDE:SW_SHOW);
    EnableWindow(GetDlgItem(UI.hW,103),!ins&&!done);
    ShowWindow(GetDlgItem(UI.hW,102),SW_SHOW);
    EnableWindow(GetDlgItem(UI.hW,102),done||(UI.pg==PG_LIC?UI.licOk:UI.pg<PG_INS&&!ins));
    SetWindowTextW(GetDlgItem(UI.hW,102),UI.pg==PG_OPT?L"\u5b89\u88c5(&I)":done?L"\u5b8c\u6210(&F)":L"\u4e0b\u4e00\u6b65(&N)>");}
static void ClearPage(HWND hD){HWND c=GetWindow(hD,GW_CHILD);while(c){HWND n=GetWindow(c,GW_HWNDNEXT);if(GetDlgCtrlID(c)>=200)DestroyWindow(c);c=n;}}
static void MakePage(HWND hD){
    ClearPage(hD);
    if(UI.pg==PG_WEL){
        HWND t=CreateWindowW(L"STATIC",L"\u6b22\u8fce\u5b89\u88c5 " APP_NAME L" " FCC_APP_VERSION,WS_CHILD|WS_VISIBLE|SS_LEFT,20,15,560,40,hD,(HMENU)500,UI.hM,0);SendMessageW(t,WM_SETFONT,(WPARAM)UI.hTF,1);
        HWND d=CreateWindowW(L"STATIC",L"\u672c\u5411\u5bfc\u5c06\u5bfc\u60a8\u5b8c\u6210 " APP_NAME L" " FCC_APP_VERSION L" \u7684\u5b89\u88c5\u3002\u70b9\u51fb\u201c\u4e0b\u4e00\u6b65\u201d\u7ee7\u7eed\u3002",WS_CHILD|WS_VISIBLE|SS_LEFT,20,60,560,30,hD,(HMENU)501,UI.hM,0);SendMessageW(d,WM_SETFONT,(WPARAM)UI.hF,1);
        // fcc.jpg drawn directly in WM_PAINT at fixed coords (no child control)
    }else if(UI.pg==PG_LIC){
        HWND t=CreateWindowW(L"STATIC",L"\u8bb8\u53ef\u534f\u8bae",WS_CHILD|WS_VISIBLE,20,15,500,30,hD,(HMENU)500,UI.hM,0);SendMessageW(t,WM_SETFONT,(WPARAM)UI.hTF,1);
        HWND e=CreateWindowExW(WS_EX_CLIENTEDGE,L"EDIT",L"",WS_CHILD|WS_VISIBLE|WS_VSCROLL|ES_MULTILINE|ES_READONLY,20,55,580,260,hD,(HMENU)201,UI.hM,0);SendMessageW(e,WM_SETFONT,(WPARAM)UI.hF,1);
        const wchar_t* lic=L"MIT License\r\n\r\nCopyright (c) 2024-2026 Flow See See\r\n\r\nPermission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the \"Software\"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following conditions:\r\n\r\nThe above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.\r\n\r\nTHE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND.\r\n\r\n========================================\r\n\r\nMIT \u5f00\u6e90\u534f\u8bae\r\n\r\n\u7248\u6743\u6240\u6709 (c) 2024-2026 Flow See See\r\n\r\n\u514d\u8d39\u6388\u4e88\u4efb\u4f55\u4eba\u83b7\u53d6\u672c\u8f6f\u4ef6\u526f\u672c\u5e76\u81ea\u7531\u5904\u7406\uff0c\u4ec5\u9700\u4fdd\u7559\u7248\u6743\u58f0\u660e\u3002\r\n\u672c\u8f6f\u4ef6\u6309\u201c\u539f\u6837\u201d\u63d0\u4f9b\uff0c\u4e0d\u63d0\u4f9b\u4efb\u4f55\u4fdd\u8bc1\u3002";
        SetWindowTextW(e,lic);
        HWND c=CreateWindowW(L"BUTTON",L"\u6211\u63a5\u53d7\u8bb8\u53ef\u534f\u8bae\u4e2d\u7684\u6761\u6b3e(&A)",WS_CHILD|WS_VISIBLE|BS_AUTOCHECKBOX,20,325,400,30,hD,(HMENU)202,UI.hM,0);SendMessageW(c,WM_SETFONT,(WPARAM)UI.hF,1);SendMessageW(c,BM_SETCHECK,UI.licOk?BST_CHECKED:BST_UNCHECKED,0);
    }else if(UI.pg==PG_OPT){
        HWND t=CreateWindowW(L"STATIC",L"\u5b89\u88c5\u9009\u9879",WS_CHILD|WS_VISIBLE,20,15,500,30,hD,(HMENU)500,UI.hM,0);SendMessageW(t,WM_SETFONT,(WPARAM)UI.hTF,1);
        const wchar_t*ots[3]={L"\u751f\u6210\u7740\u8272\u5668\u7f13\u5b58\uff08\u52a0\u901f\u9996\u6b21\u542f\u52a8\uff09",L"\u5173\u8054\u5a92\u4f53\u6587\u4ef6\u7c7b\u578b\uff08jpg/png/mp3/mp4\u7b49\uff09",L"\u521b\u5efa\u684c\u9762\u5feb\u6377\u65b9\u5f0f"};
        bool*vals[3]={&UI.opts.sc,&UI.opts.as,&UI.opts.dk};
        for(int i=0;i<3;i++){HWND b=CreateWindowW(L"BUTTON",ots[i],WS_CHILD|WS_VISIBLE|BS_AUTOCHECKBOX,25,70+i*42,550,30,hD,(HMENU)(301+i),UI.hM,0);SendMessageW(b,WM_SETFONT,(WPARAM)UI.hF,1);SendMessageW(b,BM_SETCHECK,*vals[i]?BST_CHECKED:BST_UNCHECKED,0);}
    }else if(UI.pg==PG_INS){
        HWND t=CreateWindowW(L"STATIC",L"\u6b63\u5728\u5b89\u88c5...",WS_CHILD|WS_VISIBLE|SS_CENTER,20,160,580,40,hD,(HMENU)400,UI.hM,0);SendMessageW(t,WM_SETFONT,(WPARAM)UI.hTF,1);
    }else{HWND t=CreateWindowW(L"STATIC",APP_NAME L" " FCC_APP_VERSION L" \u5b89\u88c5\u5b8c\u6210\uff01",WS_CHILD|WS_VISIBLE|SS_CENTER,20,140,580,40,hD,(HMENU)400,UI.hM,0);SendMessageW(t,WM_SETFONT,(WPARAM)UI.hTF,1);
        HWND d=CreateWindowW(L"STATIC",APP_NAME L" " FCC_APP_VERSION L" \u5df2\u6210\u529f\u5b89\u88c5\u5230\u60a8\u7684\u8ba1\u7b97\u673a\u3002",WS_CHILD|WS_VISIBLE|SS_CENTER,20,195,580,30,hD,(HMENU)401,UI.hM,0);SendMessageW(d,WM_SETFONT,(WPARAM)UI.hF,1);}
    UpdBtns();
    // Force synchronous full repaint to erase any previously drawn content (e.g. welcome image)
    InvalidateRect(hD,0,TRUE);
    UpdateWindow(hD);}
static LRESULT CALLBACK WndProc(HWND hW,UINT msg,WPARAM wp,LPARAM lp){
    switch(msg){
    case WM_CREATE:{
        UI.hW=hW;UI.hM=((LPCREATESTRUCT)lp)->hInstance;
        // GDI+ init for JPEG loading
        Gdiplus::GdiplusStartup(&UI.gdiToken,&UI.gdiSI,0);
        // DPI-aware fonts: use system DPI to scale
        HDC hdc=GetDC(0);int dpi=GetDeviceCaps(hdc,LOGPIXELSY);ReleaseDC(0,hdc);
        int fs=MulDiv(18,dpi,96); // body font
        int ts=MulDiv(28,dpi,96); // title font
        int bs=MulDiv(16,dpi,96); // button font
        UI.hF=CreateFontW(fs,0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Microsoft YaHei UI");
        UI.hTF=CreateFontW(ts,0,0,0,FW_BOLD,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Microsoft YaHei UI");
        UI.hBF=CreateFontW(bs,0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Microsoft YaHei UI");
        // Load welcome image (fcc.jpg) from RCDATA
        LoadWelcomeImage();
        // Load icon from RCDATA resource
        HRSRC hR=FindResourceW(UI.hM,L"FILE_fcc_ico",RT_RCDATA);
        if(hR){HGLOBAL hG=LoadResource(UI.hM,hR);DWORD sz=SizeofResource(UI.hM,hR);void*d=LockResource(hG);
            // Write to temp file for LoadImage
            wchar_t tmpIco[MAX_PATH];GetTempPathW(MAX_PATH,tmpIco);wcscat_s(tmpIco,L"fcc_inst_ico.ico");
            HANDLE hf=CreateFileW(tmpIco,GENERIC_WRITE,0,0,CREATE_ALWAYS,0,0);
            if(hf!=INVALID_HANDLE_VALUE){DWORD wr;WriteFile(hf,d,sz,&wr,0);CloseHandle(hf);
                UI.hIco=(HICON)LoadImageW(0,tmpIco,IMAGE_ICON,MulDiv(48,dpi,96),MulDiv(48,dpi,96),LR_LOADFROMFILE);
                DeleteFileW(tmpIco);}
        }
        if(UI.hIco){SendMessageW(hW,WM_SETICON,ICON_BIG,(LPARAM)UI.hIco);SendMessageW(hW,WM_SETICON,ICON_SMALL,(LPARAM)UI.hIco);}
        // Button positions scaled by DPI
        int bx=MulDiv(410,dpi,96),by=MulDiv(420,dpi,96),bw=MulDiv(105,dpi,96),bh=MulDiv(36,dpi,96);
        CreateWindowW(L"BUTTON",L"< \u4e0a\u4e00\u6b65(&B)",WS_CHILD|WS_VISIBLE,bx,by,bw,bh,hW,(HMENU)101,UI.hM,0);
        CreateWindowW(L"BUTTON",L"\u4e0b\u4e00\u6b65(&N)>",WS_CHILD|WS_VISIBLE,bx+bw+10,by,bw,bh,hW,(HMENU)102,UI.hM,0);
        CreateWindowW(L"BUTTON",L"\u53d6\u6d88",WS_CHILD|WS_VISIBLE,bx+(bw+10)*2,by,bw,bh,hW,(HMENU)103,UI.hM,0);
        for(int id=101;id<=103;id++)SendMessageW(GetDlgItem(hW,id),WM_SETFONT,(WPARAM)UI.hBF,1);
        MakePage(hW);break;}
    case WM_COMMAND:{
        int id=LOWORD(wp),code=HIWORD(wp);
        if(id==103){PostQuitMessage(0);return 0;}
        if(id==101){if(UI.pg>PG_WEL){UI.pg=(Pg)(UI.pg-1);MakePage(hW);}return 0;}
        if(id==102){
            if(UI.pg==PG_DONE){PostQuitMessage(0);return 0;}
            if(UI.pg==PG_LIC){if(!UI.licOk)return 0;}
            if(UI.pg==PG_OPT){UI.opts.sc=SendMessageW(GetDlgItem(hW,301),BM_GETCHECK,0,0)==BST_CHECKED;UI.opts.as=SendMessageW(GetDlgItem(hW,302),BM_GETCHECK,0,0)==BST_CHECKED;UI.opts.dk=SendMessageW(GetDlgItem(hW,303),BM_GETCHECK,0,0)==BST_CHECKED;}
            UI.pg=(Pg)(UI.pg+1);MakePage(hW);
            if(UI.pg==PG_INS){bool ok=DoInstall(UI.hM,AppDataDir(),UI.opts);UI.pg=PG_DONE;MakePage(hW);if(!ok)MessageBoxW(hW,L"\u65e0\u6cd5\u63d0\u53d6\u5b89\u88c5\u6587\u4ef6\u3002",L"fcc \u5b89\u88c5\u9519\u8bef",MB_ICONERROR);}
            return 0;}
        if(id==202&&code==BN_CLICKED){UI.licOk=SendMessageW((HWND)lp,BM_GETCHECK,0,0)==BST_CHECKED;UpdBtns();return 0;}
        break;}
    case WM_ERASEBKGND:{HDC hdc=(HDC)wp;RECT rc;GetClientRect(hW,&rc);FillRect(hdc,&rc,(HBRUSH)(COLOR_BTNFACE+1));return 1;}
    case WM_PAINT:{
        PAINTSTRUCT ps;HDC hdc=BeginPaint(hW,&ps);
        // Draw fcc.jpg on welcome page at fixed position
        if(UI.pg==PG_WEL&&UI.img){
            // Scale coordinates by DPI (base values are for 96 DPI)
            HDC sc=GetDC(0);int dpi=GetDeviceCaps(sc,LOGPIXELSY);ReleaseDC(0,sc);
            Gdiplus::Graphics g(hdc);
            int ix=MulDiv(20,dpi,96),iy=MulDiv(100,dpi,96),iw=MulDiv(560,dpi,96),ih=MulDiv(280,dpi,96);
            float sw=(float)UI.img->GetWidth(),sh=(float)UI.img->GetHeight();
            float sx=(float)iw/sw,sy=(float)ih/sh;
            float scale=(sx<sy)?sx:sy;
            int dw=(int)(sw*scale),dh=(int)(sh*scale);
            int dx=ix+(iw-dw)/2,dy=iy+(ih-dh)/2;
            g.DrawImage(UI.img,dx,dy,dw,dh);
        }
        EndPaint(hW,&ps);return 0;}
    case WM_CLOSE:PostQuitMessage(0);return 0;}
    return DefWindowProcW(hW,msg,wp,lp);}
int APIENTRY wWinMain(HINSTANCE hI,HINSTANCE,LPWSTR cmd,int){
    // Per-Monitor DPI awareness (Windows 10 1703+)
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if(wcsstr(cmd,L"--cleanup")){
        // Extract the directory argument after --cleanup
        const wchar_t*p=wcsstr(cmd,L"--cleanup");
        p+=9; // skip "--cleanup"
        while(*p==L' ')p++;
        std::wstring dir;
        if(*p==L'"'){p++;while(*p&&*p!=L'"')dir+=*p++;}
        else while(*p&&*p!=L' ')dir+=*p++;
        DoCleanup(dir);
        return 0;
    }
    if(wcsstr(cmd,L"--uninstall")){
        if(MessageBoxW(0,L"\u786e\u5b9a\u8981\u5378\u8f7d " APP_NAME L" " FCC_APP_VERSION L" \u5417\uff1f\n\n\u5c06\u5220\u9664\u6240\u6709\u6587\u4ef6\u3001\u5feb\u6377\u65b9\u5f0f\u548c\u6587\u4ef6\u5173\u8054\u3002",L"\u5378\u8f7d " APP_NAME,MB_YESNO|MB_ICONQUESTION)==IDYES){
            DoUninstall();MessageBoxW(0,APP_NAME L" " FCC_APP_VERSION L" \u5df2\u6210\u529f\u5378\u8f7d\u3002",L"\u5378\u8f7d " APP_NAME,MB_OK|MB_ICONINFORMATION);}return 0;}
    WNDCLASSW wc={};wc.lpfnWndProc=WndProc;wc.hInstance=hI;wc.hCursor=LoadCursor(0,IDC_ARROW);
    wc.hbrBackground=(HBRUSH)(COLOR_BTNFACE+1);wc.lpszClassName=L"fccInst";RegisterClassW(&wc);
    // Window size scaled by DPI
    HDC hdc=GetDC(0);int dpi=GetDeviceCaps(hdc,LOGPIXELSY);ReleaseDC(0,hdc);
    int ww=MulDiv(760,dpi,96),wh=MulDiv(520,dpi,96);
    HWND hW=CreateWindowExW(0,L"fccInst",APP_NAME L" " FCC_APP_VERSION L" \u5b89\u88c5\u7a0b\u5e8f",
        (WS_OVERLAPPEDWINDOW&~WS_THICKFRAME&~WS_MAXIMIZEBOX),CW_USEDEFAULT,CW_USEDEFAULT,ww,wh,0,0,hI,0);
    ShowWindow(hW,SW_SHOW);UpdateWindow(hW);MSG m;while(GetMessageW(&m,0,0,0)){if(!IsDialogMessageW(hW,&m)){TranslateMessage(&m);DispatchMessageW(&m);}}return 0;}
