// =====================================================================================
// net_http.cpp — WinHTTP 薄封装实现（明文通用设施）
// =====================================================================================
// 实现说明：
//   * 同步 WinHTTP：Open→CrackUrl→Connect→OpenRequest→Send→Receive→Read 循环。
//   * 超时通过 WinHttpSetTimeouts 一次设置（resolve/connect/send/receive）。
//   * UA = "fcc/<FCC_VERSION_STR>"（GitHub API 要求带 UA；更新检查同）。
//   * 不解读任何响应内容语义 —— 只搬运字节。
//   * 同步调用仅限 worker 线程，主线程（渲染线程）禁用（阻塞会卡帧）。
// =====================================================================================
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <winhttp.h>

#include <cstring>

#include "net_http.h"
#include "../fcc_version.h"

#pragma comment(lib, "winhttp.lib")

namespace net {

// ---- 内部：窄字符串(UTF-8) → 宽字符串 ----
static std::wstring toWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (len <= 0) return std::wstring();
    std::wstring w(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], len);
    return w;
}

// ---- 内部：读响应体（ReceiveResponse 之后调用，循环直到 EOF） ----
// cancel 非空时每个分块间检查，置位即中止（err=ERROR_CANCELLED）。
static bool readBody(HINTERNET hRequest, std::string& out,
                     const std::atomic<bool>* cancel) {
    out.clear();
    for (;;) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            SetLastError(ERROR_CANCELLED);
            return false;
        }
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hRequest, &avail)) return false;
        if (avail == 0) return true;  // EOF
        if (out.size() + avail > 512u * 1024 * 1024) return false;  // 512MB 防失控
        size_t old = out.size();
        out.resize(old + avail);
        DWORD read = 0;
        if (!WinHttpReadData(hRequest, &out[old], avail, &read)) return false;
        out.resize(old + read);
        if (read == 0) return true;
    }
}

// ---- 内部：追加请求头（Content-Type 等） ----
static void addHeaders(HINTERNET hRequest, const HttpHeaders& headers) {
    for (const auto& kv : headers) {
        if (kv.first.empty()) continue;
        std::wstring line = toWide(kv.first) + L": " + toWide(kv.second) + L"\r\n";
        WinHttpAddRequestHeaders(hRequest, line.c_str(), (DWORD)-1,
                                 WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    }
}

// ---- 内部：一次同步请求（GET/POST 通用；body 为空 = GET） ----
static HttpResult requestOnce(const std::string& method, const std::string& url,
                              const std::string& body, const HttpHeaders& headers,
                              uint32_t timeoutMs,
                              const std::atomic<bool>* cancel = nullptr) {
    HttpResult rv;

    if (cancel && cancel->load(std::memory_order_relaxed)) {
        rv.err = ERROR_CANCELLED;
        return rv;
    }

    // UA: fcc/<ver>
    wchar_t ua[64];
    swprintf_s(ua, L"fcc/%hs", FCC_VERSION_STR);

    HINTERNET hSession = WinHttpOpen(ua, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { rv.err = GetLastError(); return rv; }

    // 超时：resolve=5s, connect=5s, send/receive=timeoutMs
    WinHttpSetTimeouts(hSession, 5000, 5000, (int)timeoutMs, (int)timeoutMs);

    std::wstring wurl = toWide(url);
    URL_COMPONENTSW uc = {};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {}, path[2048] = {}, extra[2048] = {};
    uc.lpszHostName = host;   uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;    uc.dwUrlPathLength = 2048;
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 2048;   // ?query（并入 UrlPath）
    if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0, &uc)) {
        rv.err = GetLastError();
        WinHttpCloseHandle(hSession);
        return rv;
    }
    std::wstring fullPath = path;
    if (uc.dwExtraInfoLength > 0) fullPath += extra;
    if (fullPath.empty()) fullPath = L"/";

    HINTERNET hConnect = WinHttpConnect(hSession, host,
                                        (INTERNET_PORT)uc.nPort, 0);
    if (!hConnect) { rv.err = GetLastError(); WinHttpCloseHandle(hSession); return rv; }

    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, toWide(method).c_str(),
                                            fullPath.c_str(), nullptr,
                                            WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) {
        rv.err = GetLastError();
        WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession);
        return rv;
    }

    // 请求头：调用方自定义 + Content-Type 缺省
    HttpHeaders hdrs = headers;
    bool hasCt = false;
    for (auto& kv : hdrs)
        if (_stricmp(kv.first.c_str(), "Content-Type") == 0) hasCt = true;
    if (!hasCt && !body.empty() && method == "POST")
        hdrs.emplace_back("Content-Type", "application/json");
    addHeaders(hRequest, hdrs);

    const char* pBody = body.empty() ? nullptr : body.data();
    BOOL sent = WinHttpSendRequest(hRequest,
                                   WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                   (LPVOID)pBody, (DWORD)body.size(),
                                   (DWORD)body.size(), 0);
    if (sent && WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD status = 0, sz = sizeof(status);
        if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                                WINHTTP_NO_HEADER_INDEX)) {
            rv.status = status;
            if (!readBody(hRequest, rv.body, cancel)) {
                rv.err = GetLastError();
                rv.status = 0;
            }
        } else {
            rv.err = GetLastError();
        }
    } else {
        rv.err = GetLastError();
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return rv;
}

HttpResult get(const std::string& url, const HttpHeaders& headers,
               uint32_t timeoutMs, const std::atomic<bool>* cancel) {
    return requestOnce("GET", url, std::string(), headers, timeoutMs, cancel);
}

HttpResult post(const std::string& url, const std::string& body,
                const HttpHeaders& headers, uint32_t timeoutMs) {
    return requestOnce("POST", url, body, headers, timeoutMs);
}

bool downloadToFile(const std::string& url, const std::wstring& destPath,
                    uint32_t timeoutMs) {
    wchar_t ua[64];
    swprintf_s(ua, L"fcc/%hs", FCC_VERSION_STR);

    HINTERNET hSession = WinHttpOpen(ua, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;
    WinHttpSetTimeouts(hSession, 5000, 5000, (int)timeoutMs, (int)timeoutMs);

    std::wstring wurl = toWide(url);
    URL_COMPONENTSW uc = {};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {}, path[2048] = {}, extra[2048] = {};
    uc.lpszHostName = host;   uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;    uc.dwUrlPathLength = 2048;
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 2048;
    bool ok = false;
    HANDLE hFile = INVALID_HANDLE_VALUE;
    HINTERNET hConnect = nullptr, hRequest = nullptr;

    if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0, &uc)) goto done;
    {
        std::wstring fullPath = path;
        if (uc.dwExtraInfoLength > 0) fullPath += extra;
        if (fullPath.empty()) fullPath = L"/";

        hConnect = WinHttpConnect(hSession, host, (INTERNET_PORT)uc.nPort, 0);
        if (!hConnect) goto done;
        DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
        hRequest = WinHttpOpenRequest(hConnect, L"GET", fullPath.c_str(), nullptr,
                                      WINHTTP_NO_REFERER,
                                      WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hRequest) goto done;

        if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(hRequest, nullptr))
            goto done;

        DWORD status = 0, sz = sizeof(status);
        if (!WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                                 WINHTTP_NO_HEADER_INDEX) ||
            status < 200 || status >= 300)
            goto done;

        // 先写 .part 临时文件，成功后原子改名（避免半截文件被当完整产物）
        std::wstring tmp = destPath + L".part";
        hFile = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) goto done;

        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hRequest, &avail)) goto done;
            if (avail == 0) break;
            char buf[64 * 1024];
            DWORD toRead = avail < sizeof(buf) ? avail : (DWORD)sizeof(buf);
            DWORD got = 0;
            if (!WinHttpReadData(hRequest, buf, toRead, &got) ) goto done;
            if (got == 0) break;
            DWORD written = 0;
            if (!WriteFile(hFile, buf, got, &written, nullptr) || written != got) goto done;
        }
        CloseHandle(hFile); hFile = INVALID_HANDLE_VALUE;
        if (!MoveFileExW(tmp.c_str(), destPath.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
            DeleteFileW(tmp.c_str());
            goto done;
        }
        ok = true;
    }
done:
    if (hFile != INVALID_HANDLE_VALUE) CloseHandle(hFile);
    if (hRequest) WinHttpCloseHandle(hRequest);
    if (hConnect) WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

} // namespace net
