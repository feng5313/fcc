// fcc Installer — Standalone EXE. No MSI/Windows Installer dependency.
// Install to %LOCALAPPDATA%\fcc, perUser, with uninstall support.
// Localized: Chinese locale → "风吹吹" + Chinese UI, otherwise "Fan See See" + English UI.
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <windowsx.h>
#include <shlobj.h>
#include <shellapi.h>
#include <gdiplus.h>
#include <tlhelp32.h>
#include <string>
#include <cstdlib>
#ifndef FCC_APP_VERSION
#define FCC_APP_VERSION L"1.0.0"
#endif
#pragma comment(lib,"shell32.lib")
#pragma comment(lib,"ole32.lib")
#pragma comment(lib,"advapi32.lib")
#pragma comment(lib,"gdiplus.lib")
#pragma comment(linker,"\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

// === Localization ===
static bool IsZh(){
    return PRIMARYLANGID(GetUserDefaultUILanguage())==LANG_CHINESE;
}
// All UI strings: {Chinese, English}
struct L10n{
    const wchar_t* zh;
    const wchar_t* en;
};
// Helper: pick the right string
static const wchar_t* L(const L10n&s){return IsZh()?s.zh:s.en;}
// Application name
static const wchar_t* AppName(){return IsZh()?L"\u98ce\u5439\u5439":L"Fan See See";}
// All strings defined once
static const L10n
    S_BtnPrev   ={L"< \u4e0a\u4e00\u6b65(&B)",                 L"< &Back"},
    S_BtnNext   ={L"\u4e0b\u4e00\u6b65(&N)>",                   L"&Next >"},
    S_BtnCancel ={L"\u53d6\u6d88",                              L"Cancel"},
    S_BtnInstall={L"\u5b89\u88c5(&I)",                          L"&Install"},
    S_BtnFinish ={L"\u5b8c\u6210(&F)",                          L"&Finish"},
    S_WelTitle  ={L"\u6b22\u8fce\u5b89\u88c5",                  L"Welcome to install"},
    S_WelDesc   ={L"\u672c\u5411\u5bfc\u5c06\u5bfc\u60a8\u5b8c\u6210\u5b89\u88c5\u3002\u70b9\u51fb\u201c\u4e0b\u4e00\u6b65\u201d\u7ee7\u7eed\u3002",
                   L"This wizard will guide you through the installation. Click \"Next\" to continue."},
    S_LicTitle  ={L"\u8bb8\u53ef\u534f\u8bae",                  L"License Agreement"},
    S_LicAccept ={L"\u6211\u63a5\u53d7\u8bb8\u53ef\u534f\u8bae\u4e2d\u7684\u6761\u6b3e(&A)",
                   L"I &accept the terms in the License Agreement"},
    S_OptTitle  ={L"\u5b89\u88c5\u9009\u9879",                  L"Installation Options"},
    S_Opt1      ={L"\u9884\u751f\u6210\u7f13\u5b58\uff08\u52a0\u901f\u9996\u6b21\u542f\u52a8\uff09",
                   L"Pre-generate caches (faster first launch)"},
    S_Opt2      ={L"\u5173\u8054\u5a92\u4f53\u6587\u4ef6\u7c7b\u578b",  L"Associate media file types"},
    S_Opt3      ={L"\u521b\u5efa\u684c\u9762\u5feb\u6377\u65b9\u5f0f",  L"Create desktop shortcut"},
    S_Opt4      ={L"\u6ce8\u518c\u5c4f\u5e55\u622a\u56fe\u5168\u5c40\u5feb\u6377\u952e Ctrl+Alt+X",
                   L"Register screenshot hotkey Ctrl+Alt+X"},
    S_OptSelAll ={L"\u5168\u9009",  L"Select All"},
    S_OptSelNone={L"\u5168\u4e0d\u9009", L"Select None"},
    S_OptFileAssoc={L"\u9009\u62e9\u8981\u5173\u8054\u7684\u6587\u4ef6\u7c7b\u578b\uff08\u9ed8\u8ba4\u5168\u9009\uff09",
                    L"Select file types to associate (all selected by default)"},
    S_InstMsg   ={L"\u6b63\u5728\u5b89\u88c5...",               L"Installing..."},
    S_DoneMsg   ={L"\u5b89\u88c5\u5b8c\u6210\uff01",             L"Installation complete!"},
    S_DoneDesc  ={L"\u5df2\u6210\u529f\u5b89\u88c5\u5230\u60a8\u7684\u8ba1\u7b97\u673a\u3002",
                   L"has been successfully installed on your computer."},
    S_InstErr   ={L"\u65e0\u6cd5\u63d0\u53d6\u5b89\u88c5\u6587\u4ef6\u3002", L"Failed to extract installation files."},
    S_InstErrT  ={L"\u5b89\u88c5\u9519\u8bef",                   L"Installation Error"},
    S_SetupTitle={L"\u5b89\u88c5\u7a0b\u5e8f",                   L"Setup"},
    S_KillTitle ={L"\u7a0b\u5e8f\u6b63\u5728\u8fd0\u884c",         L"Application Running"},
    S_KillAsk   ={L"\u68c0\u6d4b\u5230 fcc.exe \u6b63\u5728\u8fd0\u884c\u3002\u8986\u76d6\u5b89\u88c5\u9700\u8981\u5148\u5173\u95ed\u8be5\u7a0b\u5e8f\u3002\n\n\u662f\u5426\u7ed3\u675f\u8fdb\u7a0b\u5e76\u7ee7\u7eed\u5b89\u88c5\uff1f",
                   L"fcc.exe is currently running. Overwrite install requires closing it first.\n\nEnd the process and continue installation?"};

// License text (PolyForm Noncommercial 1.0.0 — noncommercial use free,
// commercial use requires a paid commercial license. Bilingual zh+en.)
// Full legal text: https://polyformproject.org/licenses/noncommercial/1.0.0
static const wchar_t* LICENSE_TEXT=
    L"Fan See See (fcc / \u98ce\u5439\u5439)\r\n"
    L"Copyright (c) 2024-2026 Feng\r\n\r\n"
    L"Licenses under the PolyForm Noncommercial License 1.0.0 (PolyForm-NC).\r\n"
    L"Noncommercial use is free forever, including use, modification and\r\n"
    L"redistribution. Commercial use requires a separate commercial license.\r\n"
    L"Full terms: https://polyformproject.org/licenses/noncommercial/1.0.0\r\n\r\n"
    L"# PolyForm Noncommercial License 1.0.0\r\n\r\n"
    L"## Acceptance\r\n"
    L"In order to get any license under these terms, you must agree to them\r\n"
    L"as both strict obligations and conditions to all your licenses.\r\n\r\n"
    L"## Copyright License\r\n"
    L"The licensor grants you a copyright license for the software to do\r\n"
    L"everything you might do with the software that would otherwise infringe\r\n"
    L"the licensor's copyright in it for any permitted purpose. However, you\r\n"
    L"may only distribute the software according to Distribution License and\r\n"
    L"make changes or new works based on the software according to Changes\r\n"
    L"and New Works License.\r\n\r\n"
    L"## Distribution License\r\n"
    L"The licensor grants you an additional copyright license to distribute\r\n"
    L"copies of the software. Your license to distribute covers distributing\r\n"
    L"the software with changes and new works permitted by Changes and New\r\n"
    L"Works License.\r\n\r\n"
    L"## Notices\r\n"
    L"You must ensure that anyone who gets a copy of any part of the software\r\n"
    L"from you also gets a copy of these terms or the URL for them above, as\r\n"
    L"well as copies of any plain-text lines beginning with `Required Notice:`\r\n"
    L"that the licensor provided with the software.\r\n\r\n"
    L"## Changes and New Works License\r\n"
    L"The licensor grants you an additional copyright license to make changes\r\n"
    L"or new works based on the software for any permitted purpose.\r\n\r\n"
    L"## Patent License\r\n"
    L"The licensor grants you a patent license for the software that covers\r\n"
    L"patent claims the licensor can license, or becomes able to license,\r\n"
    L"that you would infringe by using the software.\r\n\r\n"
    L"## Noncommercial Purposes\r\n"
    L"Any noncommercial purpose is a permitted purpose.\r\n\r\n"
    L"## Personal Uses\r\n"
    L"Personal use for research, experiment, and testing for the benefit of\r\n"
    L"public knowledge, personal study, private entertainment, hobby projects,\r\n"
    L"amateur pursuits, or religious observance, without any anticipated\r\n"
    L"commercial application, is use for a permitted purpose.\r\n\r\n"
    L"## Noncommercial Organizations\r\n"
    L"Use by any charitable organization, educational institution, public\r\n"
    L"research organization, public safety or health organization,\r\n"
    L"environmental protection organization, or government institution is\r\n"
    L"use for a permitted purpose regardless of the source of funding or\r\n"
    L"obligations resulting from the funding.\r\n\r\n"
    L"## Fair Use\r\n"
    L"You may have \"fair use\" rights for the software under the law. These\r\n"
    L"terms do not limit them.\r\n\r\n"
    L"## No Other Rights\r\n"
    L"These terms do not allow you to sublicense or transfer any of your\r\n"
    L"licenses to anyone else, or prevent the licensor from granting licenses\r\n"
    L"to anyone else. These terms do not imply any other licenses.\r\n\r\n"
    L"## Patent Defense\r\n"
    L"If you make any written claim that the software infringes or contributes\r\n"
    L"to infringement of any patent, your patent license for the software\r\n"
    L"granted under these terms ends immediately. If your company makes such a\r\n"
    L"claim, your patent license ends immediately for work on behalf of your\r\n"
    L"company.\r\n\r\n"
    L"## Violations\r\n"
    L"The first time you are notified in writing that you have violated any of\r\n"
    L"these terms, or done anything with the software not covered by your\r\n"
    L"licenses, your licenses can nonetheless continue if you come into full\r\n"
    L"compliance with these terms, and take practical steps to correct past\r\n"
    L"violations, within 32 days of receiving notice. Otherwise, all your\r\n"
    L"licenses end immediately.\r\n\r\n"
    L"## No Liability\r\n"
    L"***As far as the law allows, the software comes as is, without any\r\n"
    L"warranty or condition, and the licensor will not be liable to you for\r\n"
    L"any damages arising out of these terms or the use or nature of the\r\n"
    L"software, under any kind of legal claim.***\r\n\r\n"
    L"## Definitions\r\n"
    L"The licensor is the individual or entity offering these terms, and the\r\n"
    L"software is the software the licensor makes available under these terms.\r\n"
    L"You refers to the individual or entity agreeing to these terms. Your\r\n"
    L"company is any legal entity, sole proprietorship, or other kind of\r\n"
    L"organization that you work for, plus all organizations that have control\r\n"
    L"over, are under the control of, or are under common control with that\r\n"
    L"organization. Control means ownership of substantially all the assets of\r\n"
    L"an entity, or the power to direct its management and policies by vote,\r\n"
    L"contract, or otherwise. Control can be direct or indirect. Your licenses\r\n"
    L"are all the licenses granted to you for the software under these terms.\r\n"
    L"Use means anything you do with the software requiring one of your\r\n"
    L"licenses.\r\n\r\n"
    L"========================================\r\n\r\n"
    L"\u98ce\u5439\u5439 (Fan See See / fcc)\r\n"
    L"\u7248\u6743\u6240\u6709 (c) 2024-2026 Feng\r\n\r\n"
    L"\u672c\u8f6f\u4ef6\u4f9d\u636e PolyForm Noncommercial 1.0.0 \u534f\u8bae\u6388\u6743\uff1a\r\n"
    L"\u975e\u5546\u4e1a\u7528\u9014\uff08\u4e2a\u4eba\u5b66\u4e60/\u7231\u597d/\u79d1\u7814/\u6559\u80b2/\u6148\u5584/\u516c\u5171\u673a\u6784\uff09"
    L"\u6c38\u4e45\u514d\u8d39\uff0c\u5305\u62ec\u4f7f\u7528\u3001\u4fee\u6539\u548c\u518d\u5206\u53d1\u7684\u6743\u5229\uff1b\r\n"
    L"\u5546\u4e1a\u7528\u9014\uff08\u4f9b\u516c\u53f8\u4f7f\u7528\u6216\u4ee5\u8425\u5229\u4e3a\u76ee\u7684\u7684\u4f7f\u7528\uff09"
    L"\u9700\u53e6\u884c\u8d2d\u4e70\u5546\u4e1a\u6388\u6743\u3002\r\n"
    L"\u5b8c\u6574\u6761\u6b3e\uff1ahttps://polyformproject.org/licenses/noncommercial/1.0.0\r\n"
    L"\u8be5\u4e2d\u6587\u6982\u8ff0\u4ec5\u4e3a\u4fbf\u5229\u9605\u8bfb\uff0c\u5177\u6709\u6cd5\u5f8b\u6548\u529b\u7684\u6761\u6b3e\u4ee5\u4e0a\u65b9\u82f1\u6587\u539f\u6587\u4e3a\u51c6\u3002\r\n"
    L"\u672c\u8f6f\u4ef6\u6309\u201c\u539f\u6837\u201d\u63d0\u4f9b\uff0c\u4e0d\u63d0\u4f9b\u4efb\u4f55\u4fdd\u8bc1\u3002";

// === Embedded files (RCDATA resources, see CMakeLists.txt) ===
struct EF { const wchar_t* rn; const wchar_t* tp; };
// #1632: shaders (40) — 与 CMakeLists RCDATA 生成规则一致:
//   FILE_sh_<rel with / and . → _>, 提取到 <dir>\shaders\<rel>
static const EF G_SH[] = {
    {L"FILE_sh_dx11_hold_ps_hlsl",L"shaders\\dx11\\hold_ps.hlsl"},
    {L"FILE_sh_dx11_hold_vs_hlsl",L"shaders\\dx11\\hold_vs.hlsl"},
    {L"FILE_sh_gl_backend_fs_glsl",L"shaders\\gl\\backend_fs.glsl"},
    {L"FILE_sh_gl_backend_vs_glsl",L"shaders\\gl\\backend_vs.glsl"},
    {L"FILE_sh_particle_cs_bb_sort_glsl",L"shaders\\particle\\cs_bb_sort.glsl"},
    {L"FILE_sh_particle_cs_compact_glsl",L"shaders\\particle\\cs_compact.glsl"},
    {L"FILE_sh_particle_cs_emit_glsl",L"shaders\\particle\\cs_emit.glsl"},
    {L"FILE_sh_particle_cs_fill_sentinel_glsl",L"shaders\\particle\\cs_fill_sentinel.glsl"},
    {L"FILE_sh_particle_cs_mesh_sort_glsl",L"shaders\\particle\\cs_mesh_sort.glsl"},
    {L"FILE_sh_particle_cs_physics_glsl",L"shaders\\particle\\cs_physics.glsl"},
    {L"FILE_sh_particle_fs_fullscreen_rain_glsl",L"shaders\\particle\\fs_fullscreen_rain.glsl"},
    {L"FILE_sh_particle_fs_particle_glsl",L"shaders\\particle\\fs_particle.glsl"},
    {L"FILE_sh_particle_fs_particle_mesh_glsl",L"shaders\\particle\\fs_particle_mesh.glsl"},
    {L"FILE_sh_particle_vs_fullscreen_rain_glsl",L"shaders\\particle\\vs_fullscreen_rain.glsl"},
    {L"FILE_sh_particle_vs_particle_glsl",L"shaders\\particle\\vs_particle.glsl"},
    {L"FILE_sh_particle_vs_particle_mesh_glsl",L"shaders\\particle\\vs_particle_mesh.glsl"},
    {L"FILE_sh_render_adjust_ps_hlsl",L"shaders\\render\\adjust_ps.hlsl"},
    {L"FILE_sh_render_adjust_vs_hlsl",L"shaders\\render\\adjust_vs.hlsl"},
    {L"FILE_sh_render_beauty_adjust_ps_hlsl",L"shaders\\render\\beauty_adjust_ps.hlsl"},
    {L"FILE_sh_render_beauty_smooth_ps_hlsl",L"shaders\\render\\beauty_smooth_ps.hlsl"},
    {L"FILE_sh_render_blur_ps_hlsl",L"shaders\\render\\blur_ps.hlsl"},
    {L"FILE_sh_render_brush_ps_hlsl",L"shaders\\render\\brush_ps.hlsl"},
    {L"FILE_sh_render_brush_vs_hlsl",L"shaders\\render\\brush_vs.hlsl"},
    {L"FILE_sh_render_cursor_ps_hlsl",L"shaders\\render\\cursor_ps.hlsl"},
    {L"FILE_sh_render_cursor_vs_hlsl",L"shaders\\render\\cursor_vs.hlsl"},
    {L"FILE_sh_render_overlay_ps_hlsl",L"shaders\\render\\overlay_ps.hlsl"},
    {L"FILE_sh_render_overlay_vs_hlsl",L"shaders\\render\\overlay_vs.hlsl"},
    {L"FILE_sh_render_overlay_vs_flip_hlsl",L"shaders\\render\\overlay_vs_flip.hlsl"},
    {L"FILE_sh_render_ps_hlsl",L"shaders\\render\\ps.hlsl"},
    {L"FILE_sh_render_vs_hlsl",L"shaders\\render\\vs.hlsl"},
    {L"FILE_sh_ripples_ps_drop_hlsl",L"shaders\\ripples\\ps_drop.hlsl"},
    {L"FILE_sh_ripples_ps_render_hlsl",L"shaders\\ripples\\ps_render.hlsl"},
    {L"FILE_sh_ripples_ps_update_hlsl",L"shaders\\ripples\\ps_update.hlsl"},
    {L"FILE_sh_ripples_vs_top_left_hlsl",L"shaders\\ripples\\vs_top_left.hlsl"},
    {L"FILE_sh_softbody_cs_bind_rigid_accum_hlsl",L"shaders\\softbody\\cs_bind_rigid_accum.hlsl"},
    {L"FILE_sh_softbody_cs_bind_rigid_apply_hlsl",L"shaders\\softbody\\cs_bind_rigid_apply.hlsl"},
    {L"FILE_sh_softbody_cs_pbd_hlsl",L"shaders\\softbody\\cs_pbd.hlsl"},
    {L"FILE_sh_softbody_cs_render_hlsl",L"shaders\\softbody\\cs_render.hlsl"},
    {L"FILE_sh_softbody_cs_render_bilinear_hlsl",L"shaders\\softbody\\cs_render_bilinear.hlsl"},
    {L"FILE_sh_softbody_cs_verlet_hlsl",L"shaders\\softbody\\cs_verlet.hlsl"},
};
static const EF G_F[] = {
    {L"FILE_fcc_exe",L"fcc.exe"},{L"FILE_fcc_cli",L"fcc_cli.exe"},
    {L"FILE_fcc_ico",L"fcc.ico"},
    {L"FILE_uninstaller",L"uninstall.exe"},
    {L"FILE_mpv_plugin",L"plugins\\fcc_mpv_plugin.dll"},
    {L"FILE_libmpv",L"plugins\\libmpv-2.dll"},
    {L"FILE_webm_plugin",L"plugins\\fcc_webm_plugin.dll"},
    {L"FILE_lua_plugin",L"plugins\\fcc_lua_plugin.dll"},
    {L"FILE_explorer_lua",L"lua\\explorer.lua"},
    {L"FILE_lrc_download_lua",L"lua\\lrc_download.lua"},
};
static const int G_FC = 10;
static const wchar_t* UNK = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\fcc";

// === Path helpers ===
static std::wstring AppDataDir(){wchar_t p[MAX_PATH];SHGetFolderPathW(0,CSIDL_LOCAL_APPDATA,0,0,p);return std::wstring(p)+L"\\fcc";}
static std::wstring DesktopDir(){wchar_t p[MAX_PATH];SHGetFolderPathW(0,CSIDL_DESKTOPDIRECTORY,0,0,p);return std::wstring(p);}
static std::wstring StartMenuDir(){wchar_t p[MAX_PATH];SHGetFolderPathW(0,CSIDL_PROGRAMS,0,0,p);return std::wstring(p)+L"\\fcc";}
static bool MkDirR(const std::wstring&d){DWORD a=GetFileAttributesW(d.c_str());if(a!=INVALID_FILE_ATTRIBUTES&&(a&FILE_ATTRIBUTE_DIRECTORY))return true;size_t pos=d.find_last_of(L'\\');if(pos!=std::wstring::npos&&pos>3&&!MkDirR(d.substr(0,pos)))return false;return CreateDirectoryW(d.c_str(),0)!=0;}
static void RmDirR(const std::wstring&d){std::wstring pat=d+L"\\*";WIN32_FIND_DATAW fd;HANDLE h=FindFirstFileW(pat.c_str(),&fd);if(h==INVALID_HANDLE_VALUE)return;do{if(!wcscmp(fd.cFileName,L".")||!wcscmp(fd.cFileName,L".."))continue;std::wstring f=d+L"\\"+fd.cFileName;if(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)RmDirR(f);else DeleteFileW(f.c_str());}while(FindNextFileW(h,&fd));FindClose(h);RemoveDirectoryW(d.c_str());}
// CreateProcessW — returns the real process handle so WaitForSingleObject works correctly.
// (ShellExecuteExW may return an intermediate shell-launcher handle on modern Windows,
//  causing WaitForSingleObject to return before fcc.exe actually exits.)
// Returns the child process exit code; -1 on create failure; -2 on wait timeout.
static int RunCmd(const std::wstring&exe,const std::wstring&params){
    std::wstring exeDir=exe.substr(0,exe.find_last_of(L'\\'));
    std::wstring cmd=L"\""+exe+L"\" "+params;
    STARTUPINFOW si{};si.cb=sizeof(si);si.dwFlags=STARTF_USESHOWWINDOW;si.wShowWindow=SW_HIDE;
    PROCESS_INFORMATION pi{};
    if(!CreateProcessW(nullptr,&cmd[0],nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,exeDir.c_str(),&si,&pi))return -1;
    DWORD wr=WaitForSingleObject(pi.hProcess,180000);
    int rc=-2;
    if(wr==WAIT_OBJECT_0){DWORD code=0;GetExitCodeProcess(pi.hProcess,&code);rc=(int)code;}
    CloseHandle(pi.hProcess);CloseHandle(pi.hThread);return rc;}
static bool MkLnk(const std::wstring&tgt,const std::wstring&lnk,const std::wstring&ico){IShellLinkW*sl=0;IPersistFile*pf=0;bool ok=false;CoInitialize(0);if(SUCCEEDED(CoCreateInstance(CLSID_ShellLink,0,CLSCTX_INPROC_SERVER,IID_IShellLinkW,(void**)&sl))){sl->SetPath(tgt.c_str());std::wstring wd=tgt.substr(0,tgt.find_last_of(L'\\'));sl->SetWorkingDirectory(wd.c_str());if(!ico.empty())sl->SetIconLocation(ico.c_str(),0);if(SUCCEEDED(sl->QueryInterface(IID_IPersistFile,(void**)&pf))){if(SUCCEEDED(pf->Save(lnk.c_str(),TRUE)))ok=true;pf->Release();}sl->Release();}CoUninitialize();return ok;}
static bool IsFccRunning(){
    DWORD myPid=GetCurrentProcessId();
    HANDLE snap=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);
    if(snap==INVALID_HANDLE_VALUE)return false;
    PROCESSENTRY32W pe{};pe.dwSize=sizeof(pe);bool found=false;
    if(Process32FirstW(snap,&pe)){
        do{if(_wcsicmp(pe.szExeFile,L"fcc.exe")==0&&pe.th32ProcessID!=myPid){found=true;break;}}
        while(Process32NextW(snap,&pe));
    }
    CloseHandle(snap);return found;}
// 定向杀: 只终止运行于安装目标目录的 fcc.exe (按完整路径匹配, 忽略大小写)。
// 其他目录的 fcc.exe (例如构建目录、开发实例、别的用户安装) 一律不动。
static void KillFccInDir(const std::wstring&dir){
    DWORD myPid=GetCurrentProcessId();
    std::wstring want=dir;{
        // 归一化: 去尾部反斜杠 + 小写
        while(!want.empty()&&want.back()==L'\\')want.pop_back();
        for(auto&c:want)if(c>=L'A'&&c<=L'Z')c=(wchar_t)(c-L'A'+L'a');
    }
    if(want.empty())return;
    bool killed=false;
    for(int attempt=0;attempt<3;attempt++){
        HANDLE snap=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);
        if(snap==INVALID_HANDLE_VALUE)return;
        PROCESSENTRY32W pe{};pe.dwSize=sizeof(pe);bool found=false;
        if(Process32FirstW(snap,&pe)){
            do{
                if(_wcsicmp(pe.szExeFile,L"fcc.exe")!=0||pe.th32ProcessID==myPid)continue;
                // 取进程可执行文件完整路径
                HANDLE h=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|PROCESS_TERMINATE|SYNCHRONIZE,FALSE,pe.th32ProcessID);
                if(!h)continue;
                wchar_t path[MAX_PATH]{};DWORD sz=MAX_PATH;
                std::wstring exePath;
                if(QueryFullProcessImageNameW(h,0,path,&sz)){
                    exePath=path;
                    // 去文件名 → 只留目录
                    size_t p=exePath.find_last_of(L'\\');
                    if(p!=std::wstring::npos)exePath.resize(p);
                    for(auto&c:exePath)if(c>=L'A'&&c<=L'Z')c=(wchar_t)(c-L'A'+L'a');
                }
                if(exePath==want){
                    found=true;
                    TerminateProcess(h,0);WaitForSingleObject(h,3000);killed=true;
                }
                CloseHandle(h);
            }while(Process32NextW(snap,&pe));
        }
        CloseHandle(snap);
        if(!found)return;
        Sleep(400);
    }
    (void)killed;
}

// 覆盖安装前：检测是否启用了桌面背景模式（杀进程后需恢复）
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
// 安装完成后恢复桌面背景进程（不等待，用 CreateProcessW 保证可靠启动）
// ShellExecuteExW 可能被 SmartScreen/壳进程拦截或返回中间句柄，CreateProcessW 最可靠。
static void RestartDesktopWallpaper(const std::wstring& dir){
    std::wstring exe=dir+L"\\fcc.exe";
    if(GetFileAttributesW(exe.c_str())==INVALID_FILE_ATTRIBUTES)return;
    std::wstring cmd=L"\""+exe+L"\" --desktop-wallpaper";
    STARTUPINFOW si{};si.cb=sizeof(si);si.dwFlags=STARTF_USESHOWWINDOW;si.wShowWindow=SW_HIDE;
    PROCESS_INFORMATION pi{};
    if(CreateProcessW(nullptr,&cmd[0],nullptr,nullptr,FALSE,
                      CREATE_NEW_PROCESS_GROUP|DETACHED_PROCESS,
                      nullptr,dir.c_str(),&si,&pi)){
        CloseHandle(pi.hProcess);CloseHandle(pi.hThread);
    }
}
// Remove prior shortcuts (exact name + legacy "Name version.lnk") for both locales.
static void DelLnksByPrefix(const std::wstring&dir,const wchar_t*prefix){
    std::wstring pat=dir+L"\\"+prefix+L"*.lnk";WIN32_FIND_DATAW fd;HANDLE h=FindFirstFileW(pat.c_str(),&fd);
    if(h==INVALID_HANDLE_VALUE)return;
    do{DeleteFileW((dir+L"\\"+fd.cFileName).c_str());}while(FindNextFileW(h,&fd));
    FindClose(h);}
static void CleanOldShortcuts(){
    static const wchar_t* names[]={L"\u98ce\u5439\u5439",L"Fan See See"};
    std::wstring desk=DesktopDir(),sm=StartMenuDir();
    for(int i=0;i<2;i++){
        DeleteFileW((desk+L"\\"+names[i]+L".lnk").c_str());
        DeleteFileW((sm+L"\\"+names[i]+L".lnk").c_str());
        // legacy versioned shortcuts: "Name 1.2.3.lnk"
        std::wstring pref=std::wstring(names[i])+L" ";
        DelLnksByPrefix(desk,pref.c_str());DelLnksByPrefix(sm,pref.c_str());
    }
}

// === File association extension definitions ===
struct ExtCat{const wchar_t* name;const char*const* exts;int count;};
static const char* const kImgExts[]={"jpg","jpeg","png","gif","webp","avif","bmp","tga","tif","tiff","ico","svg","pcx","cur","ani","xcur","ora","fcc"};
static const char* const kVidExts[]={"mp4","mkv","avi","mov","wmv","flv","webm","m4v","mpg","mpeg","ts","m2ts","3gp","vob","ogv","mts"};
static const char* const kMusExts[]={"mp3","flac","wav","ogg","oga","m4a","aac","opus","wma","ape","mka","aiff","aif","amr","mid","midi","ac3","dts","alac","caf","cue"};
static const int kNumImg=sizeof(kImgExts)/sizeof(kImgExts[0]);
static const int kNumVid=sizeof(kVidExts)/sizeof(kVidExts[0]);
static const int kNumMus=sizeof(kMusExts)/sizeof(kMusExts[0]);
static const int kTotalExts=kNumImg+kNumVid+kNumMus;
// Per-extension selection state (default all true)
static bool g_extSel[sizeof(kImgExts)/sizeof(kImgExts[0])+sizeof(kVidExts)/sizeof(kVidExts[0])+sizeof(kMusExts)/sizeof(kMusExts[0])];
static bool g_extSelInit=false;
static void InitExtSel(){if(!g_extSelInit){for(int i=0;i<kTotalExts;i++)g_extSel[i]=true;g_extSelInit=true;}}
// Category labels for UI
static struct ExtCatDef{const wchar_t* zh;const wchar_t* en;const char*const* exts;int count;}g_cats[]={
    {L"\u56fe\u7247\u683c\u5f0f",L"Image Formats",kImgExts,kNumImg},
    {L"\u89c6\u9891\u683c\u5f0f",L"Video Formats",kVidExts,kNumVid},
    {L"\u97f3\u4e50\u683c\u5f0f",L"Music Formats",kMusExts,kNumMus},
};
static const int kNumCats=3;

// Build comma-separated extension list from selected checkboxes (ASCII→wstring)
static std::wstring BuildSelectedExtsList(){
    std::wstring result;
    bool first=true;
    int offset=0;
    for(int ci=0;ci<kNumCats;ci++){
        for(int ei=0;ei<g_cats[ci].count;ei++){
            int idx=offset+ei;
            if(g_extSel[idx]){
                if(!first)result+=L",";
                const char*e=g_cats[ci].exts[ei];
                for(int j=0;e[j];j++)result+=(wchar_t)e[j];
                first=false;
            }
        }
        offset+=g_cats[ci].count;
    }
    return result;
}

// === Extract ===
static bool Extract(HMODULE hM,const EF&ef,const std::wstring&dst){HRSRC hr=FindResourceW(hM,ef.rn,RT_RCDATA);if(!hr)return false;HGLOBAL hm=LoadResource(hM,hr);if(!hm)return false;DWORD sz=SizeofResource(hM,hr);void*d=LockResource(hm);if(!d||!sz)return false;std::wstring f=dst+L"\\"+ef.tp;size_t pos=f.find_last_of(L'\\');if(pos!=std::wstring::npos)MkDirR(f.substr(0,pos));HANDLE hf=CreateFileW(f.c_str(),GENERIC_WRITE,0,0,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,0);if(hf==INVALID_HANDLE_VALUE)return false;DWORD wr=0;WriteFile(hf,d,sz,&wr,0);CloseHandle(hf);return wr==sz;}

// === Install/Uninstall ===
struct IOpts{bool sc,as,dk,hk;};
// 校验 cache 生成产物: 3个 particle_*.cache (#7658已删除worley, 不再有particle_worley.cache)
// + shader_cache 目录下至少一个 .bin
static bool ShaderCacheComplete(const std::wstring&dir){
    static const wchar_t* kParts[]={L"particle_atlas.cache",L"particle_perlin.cache",
                                    L"particle_mesh.cache"};
    for(const wchar_t* p:kParts){
        std::wstring f=dir+L"\\.cache\\"+p;
        DWORD a=GetFileAttributesW(f.c_str());
        if(a==INVALID_FILE_ATTRIBUTES||(a&FILE_ATTRIBUTE_DIRECTORY))return false;
    }
    WIN32_FIND_DATAW fd;std::wstring pat=dir+L"\\.cache\\shader_cache\\*.bin";
    HANDLE h=FindFirstFileW(pat.c_str(),&fd);
    if(h==INVALID_HANDLE_VALUE)return false;
    FindClose(h);return true;
}
static bool DoInstall(HMODULE hM,const std::wstring&dir,const IOpts&o){
    if(!MkDirR(dir))return false;
    // 1) 先定向杀掉安装目标目录的 fcc.exe (只按完整路径匹配, 不杀其他路径实例)
    //    防止旧进程占用 fcc.exe/占住 .cache 导致覆盖失败或 cache 生成被吞
    KillFccInDir(dir);
    for(int i=0;i<G_FC;i++)if(!Extract(hM,G_F[i],dir))return false;
    // #1632: shaders (运行期加载+热重载, 装到 <dir>\shaders\)
    for(const EF&ef:G_SH)if(!Extract(hM,ef,dir))return false;
    std::wstring exe=dir+L"\\fcc.exe";
    if(o.sc){
        // 2) 删除老 cache → 3) 生成新 cache; 校验产物, 失败重试1次
        //    (旧版 RunCmd 不查退出码, gen 偶发失败会被静默吞掉 → 运行时首次水波卡3秒)
        for(int attempt=0;attempt<2;attempt++){
            RmDirR(dir+L"\\.cache");MkDirR(dir+L"\\.cache\\shader_cache");
            int rc=RunCmd(exe,L"--gen-shader-cache \""+dir+L"\\.cache\\shader_cache\"");
            if(rc==0&&ShaderCacheComplete(dir))break;
            // 重试前确保目录存在 (失败也保证空 shader_cache, 运行时可自编译)
            MkDirR(dir+L"\\.cache\\shader_cache");
        }
    }
    if(o.as){
        // 根据用户选择的扩展名列表进行关联
        std::wstring extList=BuildSelectedExtsList();
        if(!extList.empty())
            RunCmd(exe,L"--associate_file_types="+extList);
    }
    if(o.hk){
        // 注册截屏热键信息到注册表
        HKEY hk2;RegCreateKeyExW(HKEY_CURRENT_USER,L"Software\\fcc",0,0,0,KEY_WRITE,0,&hk2,0);
        DWORD vk=0x58,mods=0x03,en=1; // Win32: MOD_ALT(0x01)|MOD_CONTROL(0x02)=0x03 = Ctrl+Alt, 'X'=0x58
        RegSetValueExW(hk2,L"ScreenshotHotkeyVk",0,REG_DWORD,(BYTE*)&vk,4);
        RegSetValueExW(hk2,L"ScreenshotHotkeyMods",0,REG_DWORD,(BYTE*)&mods,4);
        RegSetValueExW(hk2,L"ScreenshotEnabled",0,REG_DWORD,(BYTE*)&en,4);
        RegCloseKey(hk2);
    }
    std::wstring ico=dir+L"\\fcc.ico",sm=StartMenuDir();MkDirR(sm);
    CleanOldShortcuts(); // overwrite install: drop old desktop/start-menu icons first
    std::wstring lnkName=AppName(); // no version in shortcut name
    MkLnk(exe,sm+L"\\"+lnkName+L".lnk",ico);
    if(o.dk)MkLnk(exe,DesktopDir()+L"\\"+lnkName+L".lnk",ico);
    // uninstall.exe is extracted as part of G_F[] (FILE_uninstaller)
    HKEY k;RegCreateKeyExW(HKEY_CURRENT_USER,UNK,0,0,0,KEY_WRITE,0,&k,0);
    std::wstring unExe=dir+L"\\uninstall.exe";
    std::wstring un=L"\""+unExe+L"\" --uninstall",di=exe+L",0";
    std::wstring dn=std::wstring(AppName())+L" "+FCC_APP_VERSION;
    RegSetValueExW(k,L"DisplayName",0,REG_SZ,(BYTE*)dn.c_str(),(DWORD)((dn.size()+1)*2));
    RegSetValueExW(k,L"UninstallString",0,REG_SZ,(BYTE*)un.c_str(),(DWORD)((un.size()+1)*2));
    RegSetValueExW(k,L"InstallLocation",0,REG_SZ,(BYTE*)dir.c_str(),(DWORD)((dir.size()+1)*2));
    RegSetValueExW(k,L"DisplayIcon",0,REG_SZ,(BYTE*)di.c_str(),(DWORD)((di.size()+1)*2));
    RegSetValueExW(k,L"Publisher",0,REG_SZ,(BYTE*)L"Feng",10);
    DWORD one=1;RegSetValueExW(k,L"NoModify",0,REG_DWORD,(BYTE*)&one,4);RegSetValueExW(k,L"NoRepair",0,REG_DWORD,(BYTE*)&one,4);
    RegCloseKey(k);return true;}

// === Wizard UI ===
enum Pg{PG_WEL,PG_LIC,PG_OPT,PG_INS,PG_DONE};
static struct{HFONT hF,hTF,hBF,hSF;Pg pg=PG_WEL;bool licOk=false;IOpts opts{1,1,1,1};HMODULE hM;HWND hW;HICON hIco;
    HWND scrollHwnd=nullptr;int scrollContentH=0;int scrollMaxPos=0;int scrollCurPos=0;
    Gdiplus::GdiplusStartupInput gdiSI;ULONG_PTR gdiToken;Gdiplus::Image* img=0;}UI;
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
    SetWindowTextW(GetDlgItem(UI.hW,102),UI.pg==PG_OPT?L(S_BtnInstall):done?L(S_BtnFinish):L(S_BtnNext));}
static void ClearPage(HWND hD){UI.scrollHwnd=nullptr;HWND c=GetWindow(hD,GW_CHILD);while(c){HWND n=GetWindow(c,GW_HWNDNEXT);if(GetDlgCtrlID(c)>=200)DestroyWindow(c);c=n;}}
static void MakePage(HWND hD){
    ClearPage(hD);
    std::wstring an=std::wstring(AppName())+L" "+FCC_APP_VERSION;
    if(UI.pg==PG_WEL){
        std::wstring wt=std::wstring(L(S_WelTitle))+L" "+an;
        HWND t=CreateWindowW(L"STATIC",wt.c_str(),WS_CHILD|WS_VISIBLE|SS_LEFT,20,15,560,40,hD,(HMENU)(INT_PTR)500,UI.hM,0);SendMessageW(t,WM_SETFONT,(WPARAM)UI.hTF,1);
        HWND d=CreateWindowW(L"STATIC",L(S_WelDesc),WS_CHILD|WS_VISIBLE|SS_LEFT,20,60,560,30,hD,(HMENU)(INT_PTR)501,UI.hM,0);SendMessageW(d,WM_SETFONT,(WPARAM)UI.hF,1);
    }else if(UI.pg==PG_LIC){
        HWND t=CreateWindowW(L"STATIC",L(S_LicTitle),WS_CHILD|WS_VISIBLE,20,15,500,30,hD,(HMENU)(INT_PTR)500,UI.hM,0);SendMessageW(t,WM_SETFONT,(WPARAM)UI.hTF,1);
        HWND e=CreateWindowExW(WS_EX_CLIENTEDGE,L"EDIT",L"",WS_CHILD|WS_VISIBLE|WS_VSCROLL|ES_MULTILINE|ES_READONLY,20,55,580,260,hD,(HMENU)(INT_PTR)201,UI.hM,0);SendMessageW(e,WM_SETFONT,(WPARAM)UI.hF,1);
        SetWindowTextW(e,LICENSE_TEXT);
        HWND c=CreateWindowW(L"BUTTON",L(S_LicAccept),WS_CHILD|WS_VISIBLE|BS_AUTOCHECKBOX,20,325,400,30,hD,(HMENU)(INT_PTR)202,UI.hM,0);SendMessageW(c,WM_SETFONT,(WPARAM)UI.hF,1);SendMessageW(c,BM_SETCHECK,UI.licOk?BST_CHECKED:BST_UNCHECKED,0);
    }else if(UI.pg==PG_OPT){
        InitExtSel();
        HWND t=CreateWindowW(L"STATIC",L(S_OptTitle),WS_CHILD|WS_VISIBLE,20,15,500,30,hD,(HMENU)(INT_PTR)500,UI.hM,0);SendMessageW(t,WM_SETFONT,(WPARAM)UI.hTF,1);
        // 3 install options
        const wchar_t*ots[3]={L(S_Opt1),L(S_Opt3),L(S_Opt4)};
        bool*vals[3]={&UI.opts.sc,&UI.opts.dk,&UI.opts.hk};
        for(int i=0;i<3;i++){HWND b=CreateWindowW(L"BUTTON",ots[i],WS_CHILD|WS_VISIBLE|BS_AUTOCHECKBOX,25,55+i*28,550,24,hD,(HMENU)(INT_PTR)(301+i),UI.hM,0);SendMessageW(b,WM_SETFONT,(WPARAM)UI.hF,1);SendMessageW(b,BM_SETCHECK,*vals[i]?BST_CHECKED:BST_UNCHECKED,0);}
        // File association section header + Select All/None buttons
        HWND fa=CreateWindowW(L"STATIC",L(S_OptFileAssoc),WS_CHILD|WS_VISIBLE,25,145,380,22,hD,(HMENU)(INT_PTR)520,UI.hM,0);SendMessageW(fa,WM_SETFONT,(WPARAM)UI.hF,1);
        HWND sa=CreateWindowW(L"BUTTON",L(S_OptSelAll),WS_CHILD|WS_VISIBLE,415,144,80,24,hD,(HMENU)(INT_PTR)530,UI.hM,0);SendMessageW(sa,WM_SETFONT,(WPARAM)UI.hF,1);
        HWND sn=CreateWindowW(L"BUTTON",L(S_OptSelNone),WS_CHILD|WS_VISIBLE,500,144,80,24,hD,(HMENU)(INT_PTR)531,UI.hM,0);SendMessageW(sn,WM_SETFONT,(WPARAM)UI.hF,1);
        // File association checkboxes — horizontal flow with auto-wrap
        // Each category: header line, then checkboxes flow left-to-right, wrapping as needed
        int startX=25, startY=175;
        int maxRight=575;   // right boundary (window content width ~555)
        int cbW=65, cbH=22;  // checkbox width/height
        int gapX=5, gapY=4;  // horizontal/vertical gap
        int curX=startX, curY=startY;
        int ctrlIdBase=600;
        int globalIdx=0;
        for(int ci=0;ci<kNumCats;ci++){
            // Category header — always starts on its own line
            if(curX>startX){curX=startX;curY+=cbH+gapY;}
            const wchar_t* catName=IsZh()?g_cats[ci].zh:g_cats[ci].en;
            HWND ch=CreateWindowW(L"STATIC",catName,WS_CHILD|WS_VISIBLE|SS_LEFT,curX,curY,120,cbH,hD,(HMENU)(INT_PTR)(ctrlIdBase+ci*100),UI.hM,0);
            SendMessageW(ch,WM_SETFONT,(WPARAM)UI.hSF,1);
            curY+=cbH+gapY;
            curX=startX;
            // Extension checkboxes — flow horizontally, wrap when exceeding maxRight
            for(int ei=0;ei<g_cats[ci].count;ei++){
                if(curX+cbW>maxRight){curX=startX;curY+=cbH+gapY;}
                std::wstring label=L".";
                const char*e=g_cats[ci].exts[ei];
                for(int j=0;e[j];j++)label+=(wchar_t)e[j];
                int itemId=ctrlIdBase+ci*100+10+ei;
                HWND cb=CreateWindowW(L"BUTTON",label.c_str(),WS_CHILD|WS_VISIBLE|BS_AUTOCHECKBOX,curX,curY,cbW,cbH,hD,(HMENU)(INT_PTR)itemId,UI.hM,0);
                SendMessageW(cb,WM_SETFONT,(WPARAM)UI.hF,1);
                SendMessageW(cb,BM_SETCHECK,g_extSel[globalIdx]?BST_CHECKED:BST_UNCHECKED,0);
                globalIdx++;
                curX+=cbW+gapX;
            }
            curX=startX;curY+=cbH+gapY+4; // extra gap after each category
        }
        UI.scrollHwnd=hD; // checkbox parent is now main window
    }else if(UI.pg==PG_INS){
        HWND t=CreateWindowW(L"STATIC",L(S_InstMsg),WS_CHILD|WS_VISIBLE|SS_CENTER,20,160,580,40,hD,(HMENU)(INT_PTR)400,UI.hM,0);SendMessageW(t,WM_SETFONT,(WPARAM)UI.hTF,1);
    }else{
        std::wstring dt=an+L" "+L(S_DoneMsg);
        HWND t=CreateWindowW(L"STATIC",dt.c_str(),WS_CHILD|WS_VISIBLE|SS_CENTER,20,140,580,40,hD,(HMENU)(INT_PTR)400,UI.hM,0);SendMessageW(t,WM_SETFONT,(WPARAM)UI.hTF,1);
        std::wstring dd=an+L" "+L(S_DoneDesc);
        HWND d=CreateWindowW(L"STATIC",dd.c_str(),WS_CHILD|WS_VISIBLE|SS_CENTER,20,195,580,30,hD,(HMENU)(INT_PTR)401,UI.hM,0);SendMessageW(d,WM_SETFONT,(WPARAM)UI.hF,1);}
    UpdBtns();
    InvalidateRect(hD,0,TRUE);
    UpdateWindow(hD);}
static LRESULT CALLBACK WndProc(HWND hW,UINT msg,WPARAM wp,LPARAM lp){
    switch(msg){
    case WM_CREATE:{
        UI.hW=hW;UI.hM=((LPCREATESTRUCT)lp)->hInstance;
        Gdiplus::GdiplusStartup(&UI.gdiToken,&UI.gdiSI,0);
        HDC hdc=GetDC(0);int dpi=GetDeviceCaps(hdc,LOGPIXELSY);ReleaseDC(0,hdc);
        int fs=MulDiv(18,dpi,96),ts=MulDiv(28,dpi,96),bs=MulDiv(16,dpi,96),ss=MulDiv(20,dpi,96);
        UI.hF=CreateFontW(fs,0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Microsoft YaHei UI");
        UI.hTF=CreateFontW(ts,0,0,0,FW_BOLD,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Microsoft YaHei UI");
        UI.hBF=CreateFontW(bs,0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Microsoft YaHei UI");
        UI.hSF=CreateFontW(ss,0,0,0,FW_BOLD,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Microsoft YaHei UI");
        LoadWelcomeImage();
        HRSRC hR=FindResourceW(UI.hM,L"FILE_fcc_ico",RT_RCDATA);
        if(hR){HGLOBAL hG=LoadResource(UI.hM,hR);DWORD sz=SizeofResource(UI.hM,hR);void*d=LockResource(hG);
            wchar_t tmpIco[MAX_PATH];GetTempPathW(MAX_PATH,tmpIco);wcscat_s(tmpIco,L"fcc_inst_ico.ico");
            HANDLE hf=CreateFileW(tmpIco,GENERIC_WRITE,0,0,CREATE_ALWAYS,0,0);
            if(hf!=INVALID_HANDLE_VALUE){DWORD wr;WriteFile(hf,d,sz,&wr,0);CloseHandle(hf);
                UI.hIco=(HICON)LoadImageW(0,tmpIco,IMAGE_ICON,MulDiv(48,dpi,96),MulDiv(48,dpi,96),LR_LOADFROMFILE);
                DeleteFileW(tmpIco);}
        }
        if(UI.hIco){SendMessageW(hW,WM_SETICON,ICON_BIG,(LPARAM)UI.hIco);SendMessageW(hW,WM_SETICON,ICON_SMALL,(LPARAM)UI.hIco);}
        int bx=MulDiv(410,dpi,96),by=MulDiv(620,dpi,96),bw=MulDiv(105,dpi,96),bh=MulDiv(36,dpi,96);
        CreateWindowW(L"BUTTON",L(S_BtnPrev),WS_CHILD|WS_VISIBLE,bx,by,bw,bh,hW,(HMENU)(INT_PTR)101,UI.hM,0);
        CreateWindowW(L"BUTTON",L(S_BtnNext),WS_CHILD|WS_VISIBLE,bx+bw+10,by,bw,bh,hW,(HMENU)(INT_PTR)102,UI.hM,0);
        CreateWindowW(L"BUTTON",L(S_BtnCancel),WS_CHILD|WS_VISIBLE,bx+(bw+10)*2,by,bw,bh,hW,(HMENU)(INT_PTR)103,UI.hM,0);
        for(int id=101;id<=103;id++)SendMessageW(GetDlgItem(hW,id),WM_SETFONT,(WPARAM)UI.hBF,1);
        MakePage(hW);break;}
    case WM_COMMAND:{
        int id=LOWORD(wp),code=HIWORD(wp);
        if(id==103){PostQuitMessage(0);return 0;}
        if(id==101){if(UI.pg>PG_WEL){UI.pg=(Pg)(UI.pg-1);MakePage(hW);}return 0;}
        if(id==102){
            if(UI.pg==PG_DONE){PostQuitMessage(0);return 0;}
            if(UI.pg==PG_LIC){if(!UI.licOk)return 0;}
            if(UI.pg==PG_OPT){
                UI.opts.sc=SendMessageW(GetDlgItem(hW,301),BM_GETCHECK,0,0)==BST_CHECKED;
                UI.opts.dk=SendMessageW(GetDlgItem(hW,302),BM_GETCHECK,0,0)==BST_CHECKED;
                UI.opts.hk=SendMessageW(GetDlgItem(hW,303),BM_GETCHECK,0,0)==BST_CHECKED;
                // Read extension checkbox states from scrollable area
                UI.opts.as=false;
                int ctrlIdBase=600;
                int globalIdx=0;
                for(int ci=0;ci<kNumCats;ci++){
                    for(int ei=0;ei<g_cats[ci].count;ei++){
                        int itemId=ctrlIdBase+ci*100+10+ei;
                        HWND cb=GetDlgItem(UI.scrollHwnd,itemId);
                        if(cb){
                            g_extSel[globalIdx]=SendMessageW(cb,BM_GETCHECK,0,0)==BST_CHECKED;
                            if(g_extSel[globalIdx])UI.opts.as=true; // at least one selected
                        }
                        globalIdx++;
                    }
                }
            }
            UI.pg=(Pg)(UI.pg+1);MakePage(hW);
            if(UI.pg==PG_INS){
                std::wstring instDir=AppDataDir();
                bool restoreDesktop=ShouldRestoreDesktopWallpaper(instDir);
                if(IsFccRunning()){
                    if(MessageBoxW(hW,L(S_KillAsk),L(S_KillTitle),MB_YESNO|MB_ICONQUESTION)!=IDYES){
                        UI.pg=PG_OPT;MakePage(hW);return 0; // user declined — back to options
                    }
                    // 杀进程前再确认一次（运行中的桌面模式）
                    if(!restoreDesktop)restoreDesktop=ShouldRestoreDesktopWallpaper(instDir);
                    KillFccInDir(instDir); // 只杀安装目标目录的实例 (DoInstall 内还会再杀一次兜底)
                }
                bool ok=DoInstall(UI.hM,instDir,UI.opts);
                if(ok&&restoreDesktop)RestartDesktopWallpaper(instDir);
                UI.pg=PG_DONE;MakePage(hW);if(!ok)MessageBoxW(hW,L(S_InstErr),L(S_InstErrT),MB_ICONERROR);
            }
            return 0;}
        if(id==202&&code==BN_CLICKED){UI.licOk=SendMessageW((HWND)lp,BM_GETCHECK,0,0)==BST_CHECKED;UpdBtns();return 0;}
        // Select All / Select None buttons (file association page)
        if(id==530&&code==BN_CLICKED){
            int ctrlIdBase=600;int globalIdx=0;
            for(int ci=0;ci<kNumCats;ci++)for(int ei=0;ei<g_cats[ci].count;ei++){
                int itemId=ctrlIdBase+ci*100+10+ei;
                HWND cb=GetDlgItem(UI.scrollHwnd,itemId);
                if(cb)SendMessageW(cb,BM_SETCHECK,BST_CHECKED,0);
                g_extSel[globalIdx]=true;globalIdx++;
            }return 0;
        }
        if(id==531&&code==BN_CLICKED){
            int ctrlIdBase=600;int globalIdx=0;
            for(int ci=0;ci<kNumCats;ci++)for(int ei=0;ei<g_cats[ci].count;ei++){
                int itemId=ctrlIdBase+ci*100+10+ei;
                HWND cb=GetDlgItem(UI.scrollHwnd,itemId);
                if(cb)SendMessageW(cb,BM_SETCHECK,BST_UNCHECKED,0);
                g_extSel[globalIdx]=false;globalIdx++;
            }return 0;
        }
        break;}
    case WM_VSCROLL:{
        if(UI.pg!=PG_OPT||!UI.scrollHwnd||lp==0)break;
        // Find which scroll bar (the STATIC control with id 540)
        if((HWND)lp!=UI.scrollHwnd)break;
        int oldPos=UI.scrollCurPos;
        switch(LOWORD(wp)){
            case SB_LINEUP: UI.scrollCurPos-=20;break;
            case SB_LINEDOWN:UI.scrollCurPos+=20;break;
            case SB_PAGEUP: UI.scrollCurPos-=100;break;
            case SB_PAGEDOWN:UI.scrollCurPos+=100;break;
            case SB_THUMBTRACK:
            case SB_THUMBPOSITION:UI.scrollCurPos=HIWORD(wp);break;
        }
        if(UI.scrollCurPos<0)UI.scrollCurPos=0;
        if(UI.scrollCurPos>UI.scrollMaxPos)UI.scrollCurPos=UI.scrollMaxPos;
        if(UI.scrollCurPos!=oldPos){
            SetScrollPos(UI.scrollHwnd,SB_VERT,UI.scrollCurPos,TRUE);
            ScrollWindowEx(UI.scrollHwnd,0,oldPos-UI.scrollCurPos,nullptr,nullptr,nullptr,nullptr,SW_SCROLLCHILDREN|SW_INVALIDATE|SW_ERASE);
            UpdateWindow(UI.scrollHwnd);
        }
        return 0;}
    case WM_MOUSEWHEEL:{
        if(UI.pg==PG_OPT&&UI.scrollHwnd&&UI.scrollMaxPos>0){
            POINT pt;pt.x=GET_X_LPARAM(lp);pt.y=GET_Y_LPARAM(lp);
            HWND hover=WindowFromPoint(pt);
            if(hover==UI.scrollHwnd||IsChild(UI.scrollHwnd,hover)){
                int delta=GET_WHEEL_DELTA_WPARAM(wp);
                int scrollAmount=-(delta/WHEEL_DELTA)*40;
                int oldPos=UI.scrollCurPos;
                UI.scrollCurPos+=scrollAmount;
                if(UI.scrollCurPos<0)UI.scrollCurPos=0;
                if(UI.scrollCurPos>UI.scrollMaxPos)UI.scrollCurPos=UI.scrollMaxPos;
                if(UI.scrollCurPos!=oldPos){
                    SetScrollPos(UI.scrollHwnd,SB_VERT,UI.scrollCurPos,TRUE);
                    ScrollWindowEx(UI.scrollHwnd,0,oldPos-UI.scrollCurPos,nullptr,nullptr,nullptr,nullptr,SW_SCROLLCHILDREN|SW_INVALIDATE|SW_ERASE);
                    UpdateWindow(UI.scrollHwnd);
                }
                return 0;
            }
        }
        break;}
    case WM_ERASEBKGND:{HDC hdc=(HDC)wp;RECT rc;GetClientRect(hW,&rc);FillRect(hdc,&rc,(HBRUSH)(COLOR_BTNFACE+1));return 1;}
    case WM_PAINT:{
        PAINTSTRUCT ps;HDC hdc=BeginPaint(hW,&ps);
        if(UI.pg==PG_WEL&&UI.img){
            // Center image in the full client area (below the title text)
            RECT rc;GetClientRect(hW,&rc);
            int cw=rc.right,ch=rc.bottom;
            float sw=(float)UI.img->GetWidth(),sh=(float)UI.img->GetHeight();
            // Reserve top ~25% for title text, bottom ~15% for buttons
            int availY=(int)(ch*0.60);
            int startY=(int)(ch*0.25);
            float scale=((float)cw*0.85f/sw<availY/sh)?(float)cw*0.85f/sw:(float)availY/sh;
            int dw=(int)(sw*scale),dh=(int)(sh*scale);
            int dx=(cw-dw)/2,dy=startY+(availY-dh)/2;
            Gdiplus::Graphics g(hdc);
            g.DrawImage(UI.img,dx,dy,dw,dh);
        }
        EndPaint(hW,&ps);return 0;}
    case WM_CLOSE:PostQuitMessage(0);return 0;}
    return DefWindowProcW(hW,msg,wp,lp);}

// === Scrollable container window for file association checkboxes ===
static LRESULT CALLBACK ScrollWndProc(HWND hW,UINT msg,WPARAM wp,LPARAM lp){
    switch(msg){
    case WM_ERASEBKGND:{HDC hdc=(HDC)wp;RECT rc;GetClientRect(hW,&rc);FillRect(hdc,&rc,(HBRUSH)(COLOR_BTNFACE+1));return 1;}
    case WM_CTLCOLORBTN:
    case WM_CTLCOLORSTATIC:{
        HDC hdc=(HDC)wp;
        SetBkColor(hdc,GetSysColor(COLOR_BTNFACE));
        return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
    }
    case WM_COMMAND:
        // Forward command messages (button clicks) to parent
        SendMessageW(GetParent(hW),WM_COMMAND,wp,lp);
        return 0;
    }
    return DefWindowProcW(hW,msg,wp,lp);}

int APIENTRY wWinMain(HINSTANCE hI,HINSTANCE,LPWSTR cmd,int){
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // Silent install: /S /silent --silent (used by build.bat install)
    if(cmd&&*cmd){
        std::wstring c(cmd);
        for(auto&ch:c)if(ch>=L'A'&&ch<=L'Z')ch=(wchar_t)(ch-L'A'+L'a');
        bool silent=false;
        for(size_t i=0;i<c.size();){
            while(i<c.size()&&c[i]==L' ')i++;
            size_t j=i;while(j<c.size()&&c[j]!=L' ')j++;
            std::wstring tok=c.substr(i,j-i);
            if(tok==L"/s"||tok==L"-s"||tok==L"/silent"||tok==L"--silent"){silent=true;break;}
            i=j;
        }
        if(silent){
            InitExtSel(); // default: all extensions selected
            IOpts o{true,true,true,true}; // shader cache + file assoc + desktop shortcut + screenshot hotkey
            std::wstring instDir=AppDataDir();
            bool restoreDesktop=ShouldRestoreDesktopWallpaper(instDir);
            // silent: 不再全局杀 fcc.exe; DoInstall 内部会定向杀安装目标目录的实例
            bool ok=DoInstall(hI,instDir,o);
            if(ok&&restoreDesktop)RestartDesktopWallpaper(instDir);
            return ok?0:1;
        }
    }
    WNDCLASSW wc={};wc.lpfnWndProc=WndProc;wc.hInstance=hI;wc.hCursor=LoadCursor(0,IDC_ARROW);
    wc.hbrBackground=(HBRUSH)(COLOR_BTNFACE+1);wc.lpszClassName=L"fccInst";RegisterClassW(&wc);
    // Scrollable container window class for file association checkboxes
    WNDCLASSW wsc={};wsc.lpfnWndProc=ScrollWndProc;wsc.hInstance=hI;wsc.hCursor=LoadCursor(0,IDC_ARROW);
    wsc.hbrBackground=(HBRUSH)(COLOR_BTNFACE+1);wsc.lpszClassName=L"fccScroll";RegisterClassW(&wsc);
    HDC hdc=GetDC(0);int dpi=GetDeviceCaps(hdc,LOGPIXELSY);ReleaseDC(0,hdc);
    int ww=MulDiv(760,dpi,96),wh=MulDiv(700,dpi,96);
    // Center window on screen
    int sw=GetSystemMetrics(SM_CXSCREEN),sh=GetSystemMetrics(SM_CYSCREEN);
    int wx=(sw-ww)/2,wy=(sh-wh)/2;
    std::wstring wt=std::wstring(AppName())+L" "+FCC_APP_VERSION+L" "+L(S_SetupTitle);
    HWND hW=CreateWindowExW(0,L"fccInst",wt.c_str(),
        (WS_OVERLAPPEDWINDOW&~WS_THICKFRAME&~WS_MAXIMIZEBOX),wx,wy,ww,wh,0,0,hI,0);
    ShowWindow(hW,SW_SHOW);UpdateWindow(hW);MSG m;while(GetMessageW(&m,0,0,0)){if(!IsDialogMessageW(hW,&m)){TranslateMessage(&m);DispatchMessageW(&m);}}return 0;}
