// fix_assoc.c - Clean up broken icc file association registry entries
// Compile: gcc -o fix_assoc fix_assoc.c -ladvapi32
// Run: fix_assoc.exe
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <stdio.h>

#pragma comment(lib, "advapi32.lib")

static PSID getCurrentUserSid() {
    HANDLE hToken = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) return NULL;
    DWORD len = 0;
    GetTokenInformation(hToken, TokenUser, NULL, 0, &len);
    if (len == 0) { CloseHandle(hToken); return NULL; }
    BYTE* buf = (BYTE*)malloc(len);
    if (!GetTokenInformation(hToken, TokenUser, buf, len, &len)) {
        free(buf); CloseHandle(hToken); return NULL;
    }
    CloseHandle(hToken);
    TOKEN_USER* tu = (TOKEN_USER*)buf;
    DWORD sidLen = GetLengthSid(tu->User.Sid);
    PSID result = (PSID)malloc(sidLen);
    CopySid(sidLen, result, tu->User.Sid);
    free(buf);
    return result;
}

static void setFullControlDacl(HKEY hKey, PSID userSid) {
    SECURITY_DESCRIPTOR sd;
    InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    EXPLICIT_ACCESS_W ea;
    memset(&ea, 0, sizeof(ea));
    ea.grfAccessPermissions = KEY_ALL_ACCESS;
    ea.grfAccessMode = SET_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName = (LPWSTR)userSid;
    PACL dacl = NULL;
    SetEntriesInAclW(1, &ea, NULL, &dacl);
    SetSecurityDescriptorDacl(&sd, TRUE, dacl, FALSE);
    RegSetKeySecurity(hKey, DACL_SECURITY_INFORMATION, &sd);
    LocalFree(dacl);
}

static BOOL unlockAndDeleteUserChoice(const wchar_t* ext, PSID userSid) {
    wchar_t ucPath[512];
    wsprintfW(ucPath, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\%s\\UserChoice", ext);

    // Phase 0: WRITE_DAC - reset DACL
    {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath, 0, WRITE_DAC | READ_CONTROL, &hKey) == ERROR_SUCCESS) {
            setFullControlDacl(hKey, userSid);
            RegCloseKey(hKey);
        }
    }
    // Phase 1: WRITE_OWNER - take ownership
    {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath, 0, WRITE_OWNER | READ_CONTROL, &hKey) == ERROR_SUCCESS) {
            SECURITY_DESCRIPTOR sd;
            InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
            SetSecurityDescriptorOwner(&sd, userSid, FALSE);
            RegSetKeySecurity(hKey, OWNER_SECURITY_INFORMATION, &sd);
            RegCloseKey(hKey);
        }
    }
    // Phase 2: WRITE_DAC again (now as owner)
    {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath, 0, WRITE_DAC | READ_CONTROL, &hKey) == ERROR_SUCCESS) {
            setFullControlDacl(hKey, userSid);
            RegCloseKey(hKey);
        } else {
            // Try with WRITE_DAC + KEY_READ (owner implicit)
            if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath, 0, WRITE_DAC, &hKey) == ERROR_SUCCESS) {
                setFullControlDacl(hKey, userSid);
                RegCloseKey(hKey);
            }
        }
    }
    // Phase 3: Delete UserChoice key
    {
        wchar_t parentPath[512];
        wsprintfW(parentPath, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\%s", ext);
        HKEY hParent;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, parentPath, 0, DELETE | KEY_READ, &hParent) == ERROR_SUCCESS) {
            LONG r = RegDeleteKeyW(hParent, L"UserChoice");
            RegCloseKey(hParent);
            return (r == ERROR_SUCCESS);
        }
        // Alternative: open parent with full access
        if (RegOpenKeyExW(HKEY_CURRENT_USER, parentPath, 0, KEY_ALL_ACCESS, &hParent) == ERROR_SUCCESS) {
            LONG r = RegDeleteKeyW(hParent, L"UserChoice");
            RegCloseKey(hParent);
            return (r == ERROR_SUCCESS);
        }
    }
    return FALSE;
}

static void cleanProgIdFromClasses(const wchar_t* ext, const wchar_t* progIds[], int nProgIds) {
    wchar_t extClassPath[256];
    wsprintfW(extClassPath, L"Software\\Classes\\%s", ext);

    // Clear default value if it points to icc
    HKEY hExt;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, extClassPath, 0, KEY_WRITE | KEY_READ, &hExt) == ERROR_SUCCESS) {
        wchar_t curVal[256] = {};
        DWORD valLen = sizeof(curVal);
        DWORD type = 0;
        if (RegQueryValueExW(hExt, NULL, NULL, &type, (BYTE*)curVal, &valLen) == ERROR_SUCCESS) {
            for (int i = 0; i < nProgIds; i++) {
                if (_wcsicmp(curVal, progIds[i]) == 0) {
                    RegDeleteValueW(hExt, NULL);
                    break;
                }
            }
        }
        RegCloseKey(hExt);
    }

    // Remove OpenWithProgIDs entries (Classes)
    wchar_t owpPath[256];
    wsprintfW(owpPath, L"Software\\Classes\\%s\\OpenWithProgIDs", ext);
    HKEY hOWP;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, owpPath, 0, KEY_WRITE | KEY_READ, &hOWP) == ERROR_SUCCESS) {
        for (int i = 0; i < nProgIds; i++) {
            RegDeleteValueW(hOWP, progIds[i]);
        }
        RegCloseKey(hOWP);
    }

    // Remove FileExts\ext\OpenWithProgids entries (note: no capital P in this path)
    wchar_t feOwpPath[512];
    wsprintfW(feOwpPath, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\%s\\OpenWithProgids", ext);
    HKEY hFEOWP;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, feOwpPath, 0, KEY_WRITE | KEY_READ, &hFEOWP) == ERROR_SUCCESS) {
        for (int i = 0; i < nProgIds; i++) {
            RegDeleteValueW(hFEOWP, progIds[i]);
        }
        RegCloseKey(hFEOWP);
    }

    // Remove FileExts\ext\OpenWithList icc.exe entries (values are single letters a, b, c...)
    wchar_t owlPath[512];
    wsprintfW(owlPath, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\%s\\OpenWithList", ext);
    HKEY hOWL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, owlPath, 0, KEY_WRITE | KEY_READ, &hOWL) == ERROR_SUCCESS) {
        // Enumerate all values, delete any whose data is icc.exe
        DWORD index = 0;
        wchar_t valName[256];
        DWORD nameLen;
        BYTE data[512];
        DWORD dataLen;
        DWORD type;
        while (1) {
            nameLen = 256;
            dataLen = sizeof(data);
            LONG r = RegEnumValueW(hOWL, index, valName, &nameLen, NULL, &type, data, &dataLen);
            if (r != ERROR_SUCCESS) break;
            // Check if value data contains "icc.exe" (case-insensitive)
            if (dataLen >= sizeof(wchar_t) * 8) {  // at least "icc.exe" = 7 chars + null
                wchar_t* strData = (wchar_t*)data;
                strData[dataLen / sizeof(wchar_t) - 1] = 0;  // ensure null-term
                if (_wcsicmp(strData, L"icc.exe") == 0) {
                    RegDeleteValueW(hOWL, valName);
                    // Don't increment index since we deleted, re-check same index
                } else {
                    index++;
                }
            } else {
                index++;
            }
        }
        RegCloseKey(hOWL);
    }
}

int main() {
    const wchar_t* imageExts[] = {
        L".jpg", L".jpeg", L".png", L".gif", L".webp", L".bmp", L".tga",
        L".tif", L".tiff", L".ico", L".svg", L".pcx"
    };
    const wchar_t* videoExts[] = {
        L".mp4", L".mkv", L".avi", L".mov", L".wmv", L".flv", L".webm",
        L".m4v", L".mpg", L".mpeg", L".ts", L".m2ts", L".3gp", L".vob", L".ogv", L".mts"
    };
    const wchar_t* musicExts[] = {
        L".mp3", L".flac", L".wav", L".ogg", L".oga", L".m4a", L".aac", L".opus",
        L".wma", L".ape", L".mka", L".aiff", L".aif", L".amr", L".mid", L".midi",
        L".ac3", L".dts", L".alac", L".caf"
    };
    const wchar_t* progIds[] = { L"icc.image", L"icc.video", L"icc.music" };
    int nProgIds = 3;

    // Merge all extensions
    const wchar_t* allExts[48];
    int nExts = 0;
    for (int i = 0; i < 12; i++) allExts[nExts++] = imageExts[i];
    for (int i = 0; i < 16; i++) allExts[nExts++] = videoExts[i];
    for (int i = 0; i < 20; i++) allExts[nExts++] = musicExts[i];

    printf("=== icc file association cleanup ===\n\n");

    PSID userSid = getCurrentUserSid();
    if (!userSid) {
        printf("ERROR: Cannot get current user SID\n");
        return 1;
    }

    // Step 1: Unlock and delete UserChoice keys
    printf("[1/4] Unlocking and deleting UserChoice keys...\n");
    int cleaned = 0;
    for (int i = 0; i < nExts; i++) {
        // Check if UserChoice exists and points to icc
        wchar_t ucPath[512];
        wsprintfW(ucPath, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\%s\\UserChoice", allExts[i]);

        HKEY hCheck;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath, 0, KEY_READ, &hCheck) == ERROR_SUCCESS) {
            wchar_t progid[256] = {};
            DWORD len = sizeof(progid);
            DWORD type = 0;
            BOOL isIcc = FALSE;
            if (RegQueryValueExW(hCheck, L"Progid", NULL, &type, (BYTE*)progid, &len) == ERROR_SUCCESS) {
                for (int j = 0; j < nProgIds; j++) {
                    if (_wcsicmp(progid, progIds[j]) == 0) { isIcc = TRUE; break; }
                }
            }
            RegCloseKey(hCheck);

            if (isIcc) {
                printf("  %S -> %S ... ", allExts[i], progid);
                if (unlockAndDeleteUserChoice(allExts[i], userSid)) {
                    printf("DELETED\n");
                    cleaned++;
                } else {
                    printf("FAILED\n");
                }
            }
        }
    }
    printf("  Cleaned %d UserChoice keys\n\n", cleaned);

    // Step 2: Clean Classes mappings
    printf("[2/4] Cleaning Classes mappings and OpenWithProgIDs...\n");
    for (int i = 0; i < nExts; i++) {
        cleanProgIdFromClasses(allExts[i], progIds, nProgIds);
    }
    printf("  Done\n\n");

    // Step 3: Delete ProgID registrations
    printf("[3/4] Deleting ProgID registrations...\n");
    for (int i = 0; i < nProgIds; i++) {
        wchar_t progIdPath[256];
        wsprintfW(progIdPath, L"Software\\Classes\\%s", progIds[i]);
        LONG r = RegDeleteTreeW(HKEY_CURRENT_USER, progIdPath);
        if (r == ERROR_SUCCESS) printf("  Deleted %S\n", progIds[i]);
        else printf("  %S: not found or error (%ld)\n", progIds[i], r);
    }
    printf("\n");

    // Step 4: Delete Classes\Applications\icc.exe
    printf("[4/4] Deleting Classes\\Applications\\icc.exe...\n");
    {
        LONG r = RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\Applications\\icc.exe");
        if (r == ERROR_SUCCESS) printf("  Deleted Applications\\icc.exe\n");
        else printf("  Applications\\icc.exe: not found or error (%ld)\n", r);
    }
    printf("\n");

    // Notify shell
    typedef void(WINAPI* PFN_SHChangeNotify)(LONG, UINT, LPCVOID, LPCVOID);
    HMODULE hShell32 = LoadLibraryW(L"shell32.dll");
    if (hShell32) {
        auto pfn = (PFN_SHChangeNotify)GetProcAddress(hShell32, "SHChangeNotify");
        if (pfn) pfn(0x08000000, 0x0000, NULL, NULL);
        FreeLibrary(hShell32);
    }

    free(userSid);
    printf("=== Done! Shell notified. ===\n");
    printf("If icons still flicker, restart explorer.exe or re-login.\n");
    return 0;
}
