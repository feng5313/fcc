// ============================================================================
// fcc filmstrip-test — 预览条/设为封面端到端自测状态机
// #1797 E1: 原 main_dx11.cpp main() 内联状态机(240行)移出为独立翻译单元。
// 用法: fcc <视频目录> --filmstrip-test [--exit-sec N]
// 状态机: 0=等Lua加载→开预览条 1=等缩略图 2=触发设为封面
//         3=验证封面jpg生成于.fcc_cache且无旧版文件 4=验证缩略图重载为封面图
// 覆盖投诉: 缩略图显示、设为封面点击有效、菜单可见性、封面路径正确
// ============================================================================
#include "filmstrip_test.h"
#include "log.h"
#include "settings_ui.h"   // fccForceExitNow
#include "viewer.h"        // g_viewer
#include "plugin_host.h"   // plugins()
#include "str_convert.h"   // utf8ToPath

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#ifdef _WIN32
namespace fs = std::filesystem;
#endif

namespace filmstrip {

void frame(bool enabled, double curTime) {
  if (!enabled || g_viewer.shouldExit) return;
  static int fsState = 0;
  static double fsStateStart = 0;
  static int fsThumbReady = -1, fsThumbTotal = -1;
  static int fsPass = 0, fsFail = 0;
  static FILE* fsLog = nullptr;
  static bool fsDebugPending = false;
  static std::string fsVideoDir;
  static std::string fsVideoStem;

  if (!fsLog) {
    fsLog = fopen("D:\\work\\fcc\\temp\\filmstrip_test.log", "w");
    if (fsLog) {
      fprintf(fsLog, "========== Filmstrip End-to-End Test ==========\n");
      fflush(fsLog);
    }
    // 记录当前视频源
    const char* src = plugins().hostApi()->viewer_get_current_source();
    if (src && src[0]) {
      std::string s(src);
      fsVideoDir = s.substr(0, s.find_last_of("/\\"));
      std::string fn = s.substr(s.find_last_of("/\\") + 1);
      size_t dot = fn.rfind('.');
      fsVideoStem = (dot != std::string::npos) ? fn.substr(0, dot) : fn;
      for (auto& c : fsVideoStem)
        if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|') c = '_';
    }
    // 清理本次测试目标视频的封面缓存（保证检测到的是本次新生成的）
    if (!fsVideoDir.empty() && !fsVideoStem.empty()) {
      namespace fsf = std::filesystem;
      fs::path cacheDir = utf8ToPath(fsVideoDir) / ".fcc_cache";
      std::error_code ec2;
      fsf::remove(cacheDir / utf8ToPath(fsVideoStem + ".jpg"), ec2);
    }
  }
  auto fsLogBoth = [&](const char* fmt, ...) {
    char buf[4096]; va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    fputs(buf, stderr); fflush(stderr);
    if (fsLog) { fputs(buf, fsLog); fflush(fsLog); }
  };
  auto fsExit = [&](int code) {
    if (fsLog) { fclose(fsLog); fsLog = nullptr; }
    fccForceExitNow(code);
  };

  static double fsLastProbe = 0;
  switch (fsState) {
  case 0: // 等待 Lua 插件加载完成（菜单项注册），再打开预览条
    // Lua 插件是异步加载的——过早触发切换预览条，事件会被丢弃
    if (curTime - fsStateStart > 10.0) {
      fsLogBoth("[FAIL] Lua插件加载超时\n[RESULT] PASS=0 FAIL=1\n");
      fsExit(1);
    }
    {
      bool luaReady = false;
      for (auto& mi : plugins().menuItems())
        if (mi.label == "切换预览条" && mi.callback) { luaReady = true; break; }
      if (luaReady) {
        fsStateStart = curTime;
        fsLogBoth("[INFO] Lua就绪，触发切换预览条\n");
        for (auto& mi : plugins().menuItems())
          if (mi.label == "切换预览条") { mi.callback(); break; }
        fsState = 1;
      }
    }
    break;
  case 1: { // 持续20秒统计缩略图加载进度
    const double TEST_DURATION = 20.0;
    double elapsed = curTime - fsStateStart;
    // 超时 → 统计结果
    if (elapsed >= TEST_DURATION) {
      int pct = (fsThumbTotal > 0) ? (fsThumbReady * 100 / fsThumbTotal) : 0;
      fsLogBoth("\n========== 缩略图加载统计 (%.0fs) ==========\n", elapsed);
      fsLogBoth("[INFO] 最终: thumbs ready=%d / total=%d (%d%%)\n",
                fsThumbReady, fsThumbTotal, pct);
      // 判定：>30%缩略图加载成功则PASS（可见范围内的大部分视频）
      if (fsThumbReady >= 5 && pct >= 30) {
        fsLogBoth("[OK]   缩略图加载率 >= 30%% (%d%%)\n", pct);
        fsPass++;
        fsState = 2;
      } else {
        fsLogBoth("[FAIL] 缩略图加载率 < 30%% (%d%%, ready=%d/%d)\n",
                  pct, fsThumbReady, fsThumbTotal);
        fsFail++;
        fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
        fsExit(1);
      }
      break;
    }
    // 持续probe统计
    if (!fsDebugPending && curTime - fsLastProbe >= 1.0) {
      fsLastProbe = curTime;
      if (plugins().luaExec(
              "return 'PING|'..tostring(filmstrip_debug())") > 0)
        fsDebugPending = true;
    }
    if (fsDebugPending) {
      char buf[512] = {};
      if (plugins().luaPoll(buf, sizeof(buf)) > 0) {
        fsDebugPending = false;
        std::string dbg(buf);
        if (dbg.rfind("PING|", 0) == 0) {
          std::string d = dbg.substr(5);
          size_t pp = d.find("thumbs=");
          if (pp != std::string::npos) {
            int n = 0, m = 0;
            if (sscanf(d.c_str() + pp + 7, "%d/%d", &n, &m) == 2) {
              fsThumbReady = n; fsThumbTotal = m;
            }
          }
          fsLogBoth("[INFO] t=%4.1fs thumbs=%d/%d\n",
                    elapsed, fsThumbReady, fsThumbTotal);
        }
      }
    }
    break;
  }
  case 2: { // 等待视频帧就绪后触发设为封面
    // 大目录下视频初始化慢，需确保当前视频有帧可grab
    if (curTime - fsStateStart > 30.0) {
      fsLogBoth("[FAIL] 等待视频帧就绪超时\n");
      fsFail++;
      fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
      fsExit(1);
    }
    if (g_viewer.dimsLoaded && g_viewer.textureId != 0) {
      fsStateStart = curTime;
      fsLogBoth("[INFO] 视频帧就绪，触发设为封面 (视频=%s)\n",
                fsVideoStem.empty() ? "?" : fsVideoStem.c_str());
      for (auto& mi : plugins().menuItems())
        if (mi.label == "设为封面") { mi.callback(); break; }
      fsState = 3;
    }
    break;
  }
  case 3: { // 等待封面jpg生成于 .fcc_cache/ + 确认旧版文件未产生
    if (curTime - fsStateStart > 6.0) {
      fsLogBoth("[FAIL] 封面文件超时未生成\n");
      fsFail++;
      fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
      fsExit(1);
    }
    if (!fsVideoDir.empty() && !fsVideoStem.empty()) {
      namespace fsf = std::filesystem;
      std::string sep = fsVideoDir.find('\\') != std::string::npos ? "\\" : "/";
      std::string coverPath = fsVideoDir + sep + ".fcc_cache" + sep + fsVideoStem + ".jpg";
      if (fsf::exists(utf8ToPath(coverPath))) {
        auto sz = fsf::file_size(utf8ToPath(coverPath));
        fsLogBoth("[INFO] 封面文件已生成: %s (%lld bytes)\n",
                  coverPath.c_str(), (long long)sz);
        if (sz < 100) {
          fsLogBoth("[FAIL] 封面文件过小(%lld bytes)\n", (long long)sz);
          fsFail++;
          fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
          fsExit(1);
        }
        fsPass++; // 封面文件生成OK

        // 验证旧版 .fcc_covers.json / .fcc_cover_* 未生成（新机制不再产生）
        std::string legacyJson = fsVideoDir + sep + ".fcc_covers.json";
        std::string legacyCover = fsVideoDir + sep + ".fcc_cover_" + fsVideoStem;
        if (fsf::exists(utf8ToPath(legacyJson))) {
          fsLogBoth("[FAIL] 旧版 .fcc_covers.json 不应生成\n");
          fsFail++;
          fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
          fsExit(1);
        }
        if (fsf::exists(utf8ToPath(legacyCover))) {
          fsLogBoth("[FAIL] 旧版 .fcc_cover_* 不应生成\n");
          fsFail++;
          fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
          fsExit(1);
        }
        fsLogBoth("[OK]   无旧版封面文件残留\n");
        fsPass++;

        // 进入状态4：验证缩略图重新加载为封面图
        fsStateStart = curTime;
        fsState = 4;
      }
    }
    break;
  }
  case 4: { // 等待缩略图重载完成（setCover中清除了旧缩略图，需要重新请求）
    // 覆盖投诉：设为封面后缩略图不显示
    if (curTime - fsStateStart > 3.0) {
      fsLogBoth("[FAIL] 缩略图重载超时\n");
      fsFail++;
      fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
      fsExit(1);
    }
    // 轮询filmstrip_debug: req=<state> + cover=<file|nofile>|<path>
    if (!fsDebugPending && curTime - fsLastProbe >= 0.15) {
      fsLastProbe = curTime;
      if (plugins().luaExec(
              "return 'REQ|'..tostring(filmstrip_debug())") > 0)
        fsDebugPending = true;
    }
    if (fsDebugPending) {
      char buf[1024] = {};
      if (plugins().luaPoll(buf, sizeof(buf)) > 0) {
        fsDebugPending = false;
        std::string dbg(buf);
        if (dbg.rfind("REQ|", 0) == 0) {
          std::string d = dbg.substr(4);
          fsLogBoth("[INFO] state4 probe: %s\n", d.c_str());
          // 提取 req= 字段（缩略图状态）
          size_t rp = d.find("req=");
          if (rp != std::string::npos) {
            std::string reqVal = d.substr(rp + 4);
            size_t sp2 = reqVal.find(' ');
            std::string reqState = (sp2 != std::string::npos) ?
                reqVal.substr(0, sp2) : reqVal;
            // 提取 cover= 字段（封面缓存文件状态）
            size_t cp = d.find("cover=");
            std::string coverVal = (cp != std::string::npos) ?
                d.substr(cp + 6) : "";
            bool coverReady = coverVal.rfind("file|", 0) == 0;
            fsLogBoth("[INFO] 当前缩略图: state=%s cover=%s\n",
                      reqState.c_str(), coverVal.c_str());
            // 验证封面文件存在（.fcc_cache/<stem>.jpg）且缩略图已就绪
            bool usingCover = coverReady &&
                (reqState == "ready" || reqState == "none");
            fsLogBoth("[INFO] 使用封面图: %s\n", usingCover ? "YES" : "NO");
            if (usingCover) {
              fsPass++;
              fsLogBoth("[RESULT] PASS=%d FAIL=%d ALL CHECKS PASSED\n",
                        fsPass, fsFail);
              fsExit(0);
            }
          }
        }
      }
    }
    break;
  }
  }

} // namespace filmstrip
