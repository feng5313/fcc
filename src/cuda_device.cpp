// cuda_device.cpp - 见 cuda_device.h。NVML 运行时动态加载（System32\nvml.dll，
// 驱动随附），无 NVIDIA 卡/驱动缺失时静默返回空表，不引入链接依赖。
// NVML 首次 init 在驱动繁忙时可能耗时数百 ms（实测不可接受于 UI 帧路径），
// 故枚举在一次性后台线程完成，list() 永不阻塞（未就绪=空表，就绪后自愈）。
#include "cuda_device.h"

#include <mutex>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

namespace cudadev {
namespace {

#ifdef _WIN32
// NVML 子集（稳定 ABI，签名照 NVML 头）
typedef int nvmlReturnT;
typedef void *nvmlDeviceT;
constexpr int kSuccess = 0;
constexpr int kNameLength = 80;

struct nvmlPaddedMemoryT {
  unsigned long long total;
  unsigned long long free;
  unsigned long long used;
};

nvmlReturnT (*p_nvmlInit)(void) = nullptr;
nvmlReturnT (*p_nvmlDeviceGetCount)(unsigned *) = nullptr;
nvmlReturnT (*p_nvmlDeviceGetHandleByIndex)(unsigned, nvmlDeviceT *) = nullptr;
nvmlReturnT (*p_nvmlDeviceGetName)(nvmlDeviceT, char *, unsigned) = nullptr;
nvmlReturnT (*p_nvmlDeviceGetMemoryInfo)(nvmlDeviceT, nvmlPaddedMemoryT *) = nullptr;

std::vector<Info> probe() {
  std::vector<Info> out;
  HMODULE h = LoadLibraryExA("nvml.dll", nullptr, 0);
  if (!h)  // System32 搜索路径命中; 失败=无驱动
    return out;
  p_nvmlInit = (nvmlReturnT (*)(void))GetProcAddress(h, "nvmlInit_v2");
  p_nvmlDeviceGetCount =
      (nvmlReturnT (*)(unsigned *))GetProcAddress(h, "nvmlDeviceGetCount_v2");
  p_nvmlDeviceGetHandleByIndex = (nvmlReturnT (*)(unsigned, nvmlDeviceT *))GetProcAddress(
      h, "nvmlDeviceGetHandleByIndex_v2");
  p_nvmlDeviceGetName = (nvmlReturnT (*)(nvmlDeviceT, char *, unsigned))GetProcAddress(
      h, "nvmlDeviceGetName");
  p_nvmlDeviceGetMemoryInfo = (nvmlReturnT (*)(nvmlDeviceT, nvmlPaddedMemoryT *))GetProcAddress(
      h, "nvmlDeviceGetMemoryInfo");
  if (!p_nvmlInit || !p_nvmlDeviceGetCount || !p_nvmlDeviceGetHandleByIndex ||
      !p_nvmlDeviceGetName)
    return out;
  if (p_nvmlInit() != kSuccess)
    return out;
  unsigned n = 0;
  if (p_nvmlDeviceGetCount(&n) != kSuccess)
    return out;
  for (unsigned i = 0; i < n; i++) {
    nvmlDeviceT d = nullptr;
    if (p_nvmlDeviceGetHandleByIndex(i, &d) != kSuccess || !d)
      continue;
    char name[kNameLength] = {};
    if (p_nvmlDeviceGetName(d, name, sizeof(name)) != kSuccess)
      continue;
    Info in;
    in.index = (int)i;
    std::string mem;
    if (p_nvmlDeviceGetMemoryInfo) {
      nvmlPaddedMemoryT m{};
      if (p_nvmlDeviceGetMemoryInfo(d, &m) == kSuccess)
        mem = " (" + std::to_string(m.total >> 20) + " MiB)";
    }
    in.name = "GPU" + std::to_string(i) + " - " + name + mem;
    out.push_back(in);
  }
  return out;
}
#endif  // _WIN32

std::mutex g_mu;
std::vector<Info> g_list;
bool g_launched = false;

}  // namespace

const std::vector<Info> &list() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_launched) {
    g_launched = true;
#ifdef _WIN32
    std::thread([]() {
      std::vector<Info> r = probe();  // 可能慢的路径全部在线程内
      std::lock_guard<std::mutex> lk2(g_mu);
      g_list = std::move(r);
    }).detach();
#endif
  }
  return g_list;  // 首帧=空(仅"不限制")，枚举完成后自动填充
}

}  // namespace cudadev
