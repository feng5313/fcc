// mmap_file.h — Windows内存映射文件(只读) — 20G大文件零拷贝
// fcp是STORED ZIP: mmap整个文件后, zip条目直接以(pointer,len)视图使用,
// 无需读入内存; 播放管线按需窗口解码
#pragma once
#include <cstdint>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#endif

// 只读内存映射文件: RAII; 失败时ok()=false(回退readFileBytes)
class MappedFile {
public:
    MappedFile() = default;
    explicit MappedFile(const std::string& path) { open(path); }
    ~MappedFile() { close(); }
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
    MappedFile(MappedFile&& o) noexcept { steal(o); }
    MappedFile& operator=(MappedFile&& o) noexcept {
        if (this != &o) { close(); steal(o); }
        return *this;
    }

    bool open(const std::string& path) {
        close();
#ifdef _WIN32
        int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        if (wlen <= 1) return false;
        std::wstring wpath(wlen - 1, 0);
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
        // (#3058) FILE_SHARE_WRITE: 允许元数据原位更新写者与只读映射共存
        // (Windows保证映射视图与WriteFile一致性; 旧仅SHARE_READ导致写者打开失败)
        HANDLE f = CreateFileW(wpath.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                               nullptr);
        if (f == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER li{};
        if (!GetFileSizeEx(f, &li)) { CloseHandle(f); return false; }
        size_ = (size_t)li.QuadPart;
        if (size_ == 0) { CloseHandle(f); return true; } // 空文件: ok, data=null
        HANDLE map = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!map) { CloseHandle(f); return false; }
        void* p = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
        // map句柄可立即关(视图持有引用)
        CloseHandle(f);
        if (!p) { CloseHandle(map); return false; }
        data_ = (const uint8_t*)p;
        mapping_ = map;
        ok_ = true;
        return true;
#else
        int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) return false;
        struct stat st{};
        if (fstat(fd, &st) != 0) { ::close(fd); return false; }
        size_ = (size_t)st.st_size;
        if (size_ == 0) { ::close(fd); ok_ = true; return true; }
        void* p = mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
        ::close(fd);
        if (p == MAP_FAILED) return false;
        data_ = (const uint8_t*)p;
        ok_ = true;
        return true;
#endif
    }
    void close() {
#ifdef _WIN32
        if (data_) { UnmapViewOfFile(data_); data_ = nullptr; }
        if (mapping_) { CloseHandle(mapping_); mapping_ = nullptr; }
#else
        if (data_) { munmap((void*)data_, size_); data_ = nullptr; }
#endif
        size_ = 0;
        ok_ = false;
    }
    bool ok() const { return ok_; }
    const uint8_t* data() const { return data_; }
    size_t size() const { return size_; }

private:
    void steal(MappedFile& o) {
        data_ = o.data_; size_ = o.size_; ok_ = o.ok_;
#ifdef _WIN32
        mapping_ = o.mapping_;
        o.mapping_ = nullptr;
#endif
        o.data_ = nullptr; o.size_ = 0; o.ok_ = false;
    }
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    bool ok_ = false;
#ifdef _WIN32
    HANDLE mapping_ = nullptr;
#endif
    // 注: 跨模块传递MappedFile需move语义; 播放器按shared_ptr持有保生命周期
};
