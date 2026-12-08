// cpu_affinity.cpp - CPU 选核实现：解析 LP 规格 -> 钉全部线程（含守护线程接管
// 新线程）-> worker 数按集合收缩。线程级 SetThreadGroupAffinity 可跨处理器组。
#include "cpu_affinity.h"

#include "log.h"
#include "worker_pool.h"   // #3115 命名线程生命周期（守护线程可停可join，不再无主）

#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#endif

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace cpuaff {

namespace {

std::mutex g_mu;
std::string g_override;                  // --cpu-affinity（CLI 优先）
std::atomic<int> g_count{0};             // 受控 LP 数（0 = 不限制）
std::atomic<bool> g_applied{false};

#ifdef _WIN32
std::atomic<WORD> g_group{0};
std::atomic<unsigned long long> g_mask{0};

// "48-63,70" -> {48..63,70}
std::vector<int> parseSpec(const std::string& spec) {
  std::vector<int> out;
  size_t i = 0;
  while (i < spec.size()) {
    while (i < spec.size() && (spec[i] == ',' || spec[i] == ' '))
      ++i;
    long a = -1;
    while (i < spec.size() && spec[i] >= '0' && spec[i] <= '9') {
      a = a < 0 ? 0 : a * 10;
      a += spec[i] - '0';
      ++i;
    }
    if (a < 0)
      break;                              // 非数字：停止
    long b = a;
    if (i < spec.size() && spec[i] == '-') {
      ++i;
      b = -1;
      while (i < spec.size() && spec[i] >= '0' && spec[i] <= '9') {
        b = b < 0 ? 0 : b * 10;
        b += spec[i] - '0';
        ++i;
      }
      if (b < 0)
        b = a;                            // "7-" -> 7
    }
    for (long c = a; c <= b && c < 4096; ++c)
      out.push_back((int)c);
  }
  return out;
}

bool pinThread(HANDLE h, WORD group, unsigned long long mask) {
  GROUP_AFFINITY want{};
  want.Mask = (KAFFINITY)mask;
  want.Group = group;
  return SetThreadGroupAffinity(h, &want, nullptr) != 0;
}

void pinAllThreads(WORD group, unsigned long long mask) {
  const DWORD pid = GetCurrentProcessId();
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snap == INVALID_HANDLE_VALUE)
    return;
  THREADENTRY32 te{};
  te.dwSize = sizeof(te);
  if (Thread32First(snap, &te)) {
    do {
      if (te.th32OwnerProcessID != pid)
        continue;
      HANDLE h = OpenThread(
          THREAD_QUERY_LIMITED_INFORMATION | THREAD_SET_LIMITED_INFORMATION,
          FALSE, te.th32ThreadID);
      if (!h)
        continue;
      GROUP_AFFINITY cur{};
      if (!GetThreadGroupAffinity(h, &cur) || cur.Group != group ||
          cur.Mask != (KAFFINITY)mask)
        pinThread(h, group, mask);
      CloseHandle(h);
    } while (Thread32Next(snap, &te));
  }
  CloseHandle(snap);
}

// #3115: 命名守护线程（旧版 for(++) + Sleep(2000) + detach = 永不结束的无主线程）。
// LoopThread 停旗可提前唤醒等待，退出屏障/析构有界 join。
fcc::threads::LoopThread s_affinityWatchdog;

void watchdogLoop(fcc::threads::LoopThread& self) {
  // 守护线程自己也钉进目标集合：永不偷池的核
  pinThread(GetCurrentThread(), g_group.load(), g_mask.load());
  for (;;) {
    std::unique_lock<std::mutex> lk(g_mu);   // 仅借锁做 cv 等待（等待期间释放）
    if (self.waitMs(lk, 2000)) return;       // 停止请求 → 退出
    lk.unlock();
    pinAllThreads(g_group.load(), g_mask.load());
  }
}
#endif

}  // namespace

void setOverride(const std::string& spec) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_override = spec;
}

int limit(int n) {
  const int c = g_count.load();
  if (c <= 0)
    return n;                             // 不限制
  return std::max(1, std::min(n, c));
}

#ifdef _WIN32
int apply(const std::string& jsonSpec) {
  std::string spec;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    spec = g_override.empty() ? jsonSpec : g_override;
  }
  if (g_applied.exchange(true))
    return g_count.load();                // 幂等
  if (spec.empty() || spec == "all" || spec == "none") {
    dbgPrint("[CPU亲和] 不限制线程核心\n");
    return 0;
  }
  std::vector<int> lps = parseSpec(spec);
  if (lps.empty()) {
    dbgPrint("[CPU亲和] 无效规格 '%s'，不限制\n", spec.c_str());
    return 0;
  }
  // 每次只钉一个组：线程不能同时在两组；规格跨组时取成员多的组
  std::map<int, std::vector<int>> byGroup;
  for (int lp : lps)
    byGroup[lp >> 6].push_back(lp);
  int best = byGroup.begin()->first;
  for (auto& kv : byGroup)
    if (kv.second.size() > byGroup[best].size())
      best = kv.first;
  WORD group = (WORD)best;
  unsigned long long mask = 0;
  for (int lp : byGroup[best])
    mask |= 1ull << (lp & 63);
  int ignored = (int)lps.size() - (int)byGroup[best].size();

  pinAllThreads(group, mask);
  g_group.store(group);
  g_mask.store(mask);
  g_count.store((int)byGroup[best].size());
  s_affinityWatchdog.start("cpu/affinity-watchdog", watchdogLoop);   // #3115 命名生命周期

  dbgPrint("[CPU亲和] 线程钉到 group%u LP %s (%d 核%s)\n", (unsigned)group,
           spec.c_str(), (int)byGroup[best].size(),
           ignored ? "，跨组规格被忽略" : "");
  return g_count.load();
}
#else
int apply(const std::string& jsonSpec) {
  (void)jsonSpec;
  return 0;
}
#endif

}  // namespace cpuaff
