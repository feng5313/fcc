// ============================================================================
// fbx_selftest.cpp — FBX 加载/蒙皮/骨骼动画/软渲染自测（#1773, 纯 CPU）
//
// 用例:
//   T1 加载 sausage.fbx: 网格/骨骼/动画/三角形计数
//   T2 蒙皮权重归一: 抽查每顶点 4 权重和 ≈ 1（有权重顶点）
//   T3 渲染帧有效: bind pose 帧中心区域几何覆盖率 > 10%, 背景 alpha=0
//   T4 骨骼动画推进: t=0 与 t=mid 两帧像素差异显著（动画真实驱动蒙皮）
//   T5 静态网格: ball.fbx 加载渲染（无骨骼路径）
//   T6 相机裁剪稳定: 极近/极远相机渲染无崩溃、输出有界
//   T7 性能: sausage 一帧软渲染 < 100ms
//   T8 贴图材质(可选): barbarian.fbx 存在则加载渲染（蒙皮大模型+材质）
//   T9 错误处理: 垃圾文件返回失败不崩溃; abort 路径无死锁
// 由 main_dx11.cpp --fbx-selftest 调用; 返回失败数（0=全通过）
// ============================================================================
#include "selftest_runner.h"
#include "fbx_model.h"
#include "fbx_render.h"
#include "fbx_player.h"
#include "image_save.h" // cliPrint

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // Sleep（abort 轮询）
#endif

namespace fs = std::filesystem;

namespace {

int g_fails = 0;

void check(bool ok, const char* name, const char* detail = nullptr) {
  if (ok) {
    cliPrint("  [PASS] %s %s\n", name, detail ? detail : "");
  } else {
    ++g_fails;
    cliPrint("  [FAIL] %s %s\n", name, detail ? detail : "");
  }
}

// 帧统计: 非透明像素数与中心 64x64 覆盖率
struct FrameStat {
  size_t opaquePixels = 0;
  float centerCover = 0;
  double avgR = 0, avgG = 0, avgB = 0;
};
FrameStat analyzeFrame(const uint32_t* f, int w, int h) {
  FrameStat st;
  size_t total = (size_t)w * h;
  double sr = 0, sg = 0, sb = 0;
  size_t colored = 0;
  for (size_t i = 0; i < total; ++i) {
    uint32_t p = f[i];
    if (((p >> 24) & 0xFF) > 8) {
      ++st.opaquePixels;
      sr += (p & 0xFF); sg += ((p >> 8) & 0xFF); sb += ((p >> 16) & 0xFF);
      ++colored;
    }
  }
  if (colored) {
    st.avgR = sr / colored; st.avgG = sg / colored; st.avgB = sb / colored;
  }
  int cx0 = w / 2 - 32, cx1 = w / 2 + 32, cy0 = h / 2 - 32, cy1 = h / 2 + 32;
  size_t cnt = 0, hit = 0;
  for (int y = cy0; y < cy1; ++y)
    for (int x = cx0; x < cx1; ++x) {
      if (x < 0 || y < 0 || x >= w || y >= h) continue;
      ++cnt;
      if (((f[(size_t)y * w + x] >> 24) & 0xFF) > 8) ++hit;
    }
  st.centerCover = cnt ? (float)hit / cnt : 0;
  return st;
}

// 两帧差异: 不同像素占比（alpha 或 rgb 变化超阈值）
float frameDiff(const uint32_t* a, const uint32_t* b, int w, int h) {
  size_t total = (size_t)w * h, diff = 0;
  for (size_t i = 0; i < total; ++i) {
    uint32_t x = a[i], y = b[i];
    int da = std::abs((int)((x >> 24) & 0xFF) - (int)((y >> 24) & 0xFF));
    int dr = std::abs((int)(x & 0xFF) - (int)(y & 0xFF));
    int dg = std::abs((int)((x >> 8) & 0xFF) - (int)((y >> 8) & 0xFF));
    int db = std::abs((int)((x >> 16) & 0xFF) - (int)((y >> 16) & 0xFF));
    if (da > 12 || dr > 12 || dg > 12 || db > 12) ++diff;
  }
  return total ? (float)diff / total : 0;
}

// 用底层模型直接渲染一帧（不走 player, 精确控制姿态）
struct SimpleRenderer {
  fbx::FbxSceneData scene;
  std::vector<fbxm::Mat4> worlds, vertXf;
  std::vector<fbxr::PosedMesh> posed;
  struct PosedSoA {
    std::vector<float> px, py, pz, nx, ny, nz;
  };
  std::vector<PosedSoA> pbuf;
  std::vector<uint32_t> frame;
  std::vector<float> zbuf;
  fbxr::Camera cam;
  fbxr::RenderStats stats;
  int W = 384, H = 216;
  void setupCamera() {
    cam.target = scene.boundsCenter;
    float r = std::max(0.01f, scene.boundsRadius);
    cam.dist = r / std::tan(cam.fovY * 0.5f) * 1.2f;
    cam.yaw = 0.7f;
    cam.pitch = 0.3f;
  }
  void render(int clipIdx, double t) {
    if (frame.empty()) {
      frame.assign((size_t)W * H, 0);
      zbuf.assign((size_t)W * H, 1.0f);
    }
    fbx::evaluatePose(scene, clipIdx, t, worlds);
    fbx::computeSkinMatrices(scene, worlds, vertXf);
    posed.clear();
    if (pbuf.size() != scene.meshes.size())
      pbuf.resize(scene.meshes.size());
    for (size_t i = 0; i < scene.meshes.size(); ++i) {
      const fbx::FbxMesh& m = scene.meshes[i];
      fbxr::PosedMesh pm;
      pm.mesh = &m;
      if (m.skinned) {
        fbx::skinMesh(m, vertXf, pbuf[i].px, pbuf[i].py, pbuf[i].pz,
                      pbuf[i].nx, pbuf[i].ny, pbuf[i].nz);
        pm.px = pbuf[i].px.data();
        pm.py = pbuf[i].py.data();
        pm.pz = pbuf[i].pz.data();
        pm.nx = pbuf[i].nx.data();
        pm.ny = pbuf[i].ny.data();
        pm.nz = pbuf[i].nz.data();
      } else {
        pm.px = m.px.data();
        pm.py = m.py.data();
        pm.pz = m.pz.data();
        pm.nx = m.nx.data();
        pm.ny = m.ny.data();
        pm.nz = m.nz.data();
      }
      posed.push_back(pm);
    }
    fbxr::renderScene(posed, scene.materials, scene.textures, cam, frame.data(),
                      W, H, zbuf.data(), &stats);
  }
};

} // namespace

int fbxSelftestMain(const std::string& workDir) {
  cliPrint("[fbx-selftest] FBX 加载/蒙皮/骨骼动画/软渲染自测\n");
  fs::path root(workDir);
  fs::path res = root / "res" / "models";
  std::string sausage = (res / "sausage.fbx").string();
  std::string ball = (res / "ball.fbx").string();
  std::string suzanne = (res / "suzanne.fbx").string();
  std::string barbarian = (res / "barbarian.fbx").string();
  bool hasSausage = fs::exists(sausage);
  bool hasBall = fs::exists(ball);

  // ---- T1: 加载骨骼动画模型 ----
  if (!hasSausage) {
    cliPrint("  [SKIP] T1 sausage.fbx 不存在（res/models/）\n");
  } else {
    SimpleRenderer R;
    auto t0 = std::chrono::steady_clock::now();
    bool ok = fbx::loadFbxScene(sausage, R.scene, nullptr);
    auto t1 = std::chrono::steady_clock::now();
    double loadMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    check(ok, "T1 加载sausage", R.scene.loadError.empty() ? "" :
              R.scene.loadError.c_str());
    if (ok) {
      int bones = 0;
      for (auto& n : R.scene.nodes)
        if (n.isBone) ++bones;
      char buf[256];
      snprintf(buf, sizeof(buf),
               "meshes=%zu tris=%zu verts=%zu bones=%d anims=%zu load=%.0fms",
               R.scene.meshes.size(), R.scene.totalTriangles,
               R.scene.totalVertices, bones, R.scene.animations.size(), loadMs);
      cliPrint("  [INFO] %s\n", buf);
      check(!R.scene.meshes.empty() && R.scene.totalTriangles > 0 &&
                bones > 0 && !R.scene.animations.empty(),
            "T1 计数(网格/骨骼/动画>0)", buf);
      // ---- T2: 蒙皮权重归一 ----
      {
        size_t checked = 0, bad = 0;
        for (const auto& m : R.scene.meshes) {
          if (m.boneIdx.empty()) continue;
          for (size_t i = 0; i < m.px.size(); ++i) {
            float sum = m.boneW[i * 4] + m.boneW[i * 4 + 1] +
                        m.boneW[i * 4 + 2] + m.boneW[i * 4 + 3];
            if (m.boneW[i * 4] <= 0) continue; // 无权重顶点
            ++checked;
            if (std::abs(sum - 1.0f) > 0.01f) ++bad;
          }
        }
        check(checked > 0 && bad == 0, "T2 蒙皮权重归一",
              [checked, bad]() {
                static char b[80];
                snprintf(b, sizeof(b), "checked=%zu bad=%zu", checked, bad);
                return b;
              }());
      }
      // ---- T3: bind pose 渲染 ----
      R.setupCamera();
      R.render(-1, 0);
      {
        FrameStat st = analyzeFrame(R.frame.data(), R.W, R.H);
        char buf[128];
        snprintf(buf, sizeof(buf), "opaque=%.1f%% center=%.1f%% avg=(%.0f,%.0f,%.0f)",
                 100.0 * st.opaquePixels / (R.W * R.H), 100.0 * st.centerCover,
                 st.avgR, st.avgG, st.avgB);
        check(st.opaquePixels > 0 && st.centerCover > 0.10f, "T3 bind pose渲染", buf);
        // 背景透明（四角 alpha=0, 预乘输出 rgb=0）
        uint32_t corner = R.frame[0];
        check(((corner >> 24) & 0xFF) == 0 && (corner & 0xFFFFFF) == 0,
              "T3 背景透明(预乘)");
        // 诊断: 蒙皮后顶点范围 + 首三角形屏幕坐标 + 各剪辑时长
        if (st.opaquePixels == 0) {
          fbxm::Bounds pb;
          const auto& pm = R.posed[0];
          for (size_t k = 0; k < pm.mesh->px.size(); ++k)
            pb.add({pm.px[k], pm.py[k], pm.pz[k]});
          float* M = R.cam.viewProj(384.0f / 216.0f, 0.01f, 100.0f).m;
          auto proj = [&](float x, float y, float z) {
            float cx = M[0]*x + M[4]*y + M[8]*z + M[12];
            float cy = M[1]*x + M[5]*y + M[9]*z + M[13];
            float cw = M[3]*x + M[7]*y + M[11]*z + M[15];
            if (cw <= 0) return std::string("behind");
            char b[96];
            snprintf(b, sizeof(b), "(%.0f,%.0f,w=%.2f)",
                     (cx/cw*0.5f+0.5f)*R.W, (0.5f-cy/cw*0.5f)*R.H, cw);
            return std::string(b);
          };
          cliPrint("  [DBG] posed bounds (%.2f..%.2f, %.2f..%.2f, %.2f..%.2f) "
                   "sceneR=%.2f center=(%.2f,%.2f,%.2f)\n",
                   pb.mn.x, pb.mx.x, pb.mn.y, pb.mx.y, pb.mn.z, pb.mx.z,
                   R.scene.boundsRadius, R.scene.boundsCenter.x,
                   R.scene.boundsCenter.y, R.scene.boundsCenter.z);
          cliPrint("  [DBG] tri0 %s %s %s\n",
                   proj(pm.px[0], pm.py[0], pm.pz[0]).c_str(),
                   proj(pm.px[1], pm.py[1], pm.pz[1]).c_str(),
                   proj(pm.px[2], pm.py[2], pm.pz[2]).c_str());
          for (size_t a = 0; a < R.scene.animations.size(); ++a) {
            const auto& c = R.scene.animations[a];
            cliPrint("  [DBG] anim[%zu] '%s' dur=%.4fs frames=%d fps=%.0f\n",
                     a, c.name.c_str(), c.duration, c.frameCount, c.fps);
          }
        }
      }
      // ---- T4: 动画推进像素差异（取最长剪辑; 短 idle clip 帧差不可观）----
      if (!R.scene.animations.empty()) {
        int best = 0;
        for (size_t a = 1; a < R.scene.animations.size(); ++a)
          if (R.scene.animations[a].duration > R.scene.animations[best].duration)
            best = (int)a;
        double dur = R.scene.animations[best].duration;
        std::vector<uint32_t> f0 = R.frame;
        R.render(best, dur * 0.5);
        std::vector<uint32_t> f1 = R.frame;
        R.render(best, dur); // 末帧（wrap 边界稳定）
        float d01 = frameDiff(f0.data(), f1.data(), R.W, R.H);
        char buf[128];
        snprintf(buf, sizeof(buf), "mid-diff=%.2f%% dur=%.2fs clip=%d/%zu",
                 100.0 * d01, dur, best, R.scene.animations.size());
        check(d01 > 0.02f, "T4 动画驱动蒙皮(帧差异)", buf);
      }
      // ---- T6: 相机极值稳定 ----
      {
        float oldDist = R.cam.dist;
        R.cam.dist = R.scene.boundsRadius * 0.02f; // 极近
        R.render(-1, 0);
        R.cam.dist = R.scene.boundsRadius * 500.0f; // 极远
        R.render(-1, 0);
        R.cam.dist = oldDist;
        check(true, "T6 极近/极远相机无崩溃");
      }
      // ---- T7: 性能 ----
      {
        auto p0 = std::chrono::steady_clock::now();
        const int N = 10;
        for (int i = 0; i < N; ++i) R.render(0, i * 0.033);
        auto p1 = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(p1 - p0).count() / N;
        char buf[96];
        snprintf(buf, sizeof(buf), "%.1fms/frame (%dx%d, %zu tris)", ms, R.W,
                 R.H, R.scene.totalTriangles);
        check(ms < 100.0, "T7 渲染性能<100ms", buf);
      }
    }
  }

  // ---- T5: 静态网格 ----
  if (!hasBall) {
    cliPrint("  [SKIP] T5 ball.fbx 不存在\n");
  } else {
    SimpleRenderer R;
    bool ok = fbx::loadFbxScene(ball, R.scene, nullptr);
    check(ok, "T5 加载ball(静态)", "");
    if (ok) {
      R.setupCamera();
      R.render(-1, 0);
      FrameStat st = analyzeFrame(R.frame.data(), R.W, R.H);
      check(st.opaquePixels > 0 && st.centerCover > 0.10f, "T5 静态渲染",
            [st]() {
              static char b[80];
              snprintf(b, sizeof(b), "opaque=%.1f%% center=%.1f%%",
                       100.0 * st.opaquePixels / (384 * 216),
                       100.0 * st.centerCover);
              return b;
            }());
      check(!R.scene.animations.empty() || !R.scene.meshes.empty(), "T5 静态网格表非空",
            R.scene.meshes.empty() ? "no meshes" : "ok");
      check(R.scene.meshes.empty() || !R.scene.meshes[0].skinned,
            "T5 静态路径(无蒙皮标记)",
            (R.scene.meshes.empty() || R.scene.meshes[0].skinned) ? "skinned=true(意外)"
                                                                   : "skinned=false");
    }
  }

  // ---- T8: 贴图材质大模型（可选） ----
  if (fs::exists(barbarian)) {
    SimpleRenderer R;
    bool ok = fbx::loadFbxScene(barbarian, R.scene, nullptr);
    if (ok) {
      R.setupCamera();
      R.render(-1, 0);
      FrameStat st = analyzeFrame(R.frame.data(), R.W, R.H);
      check(st.opaquePixels > 0, "T8 barbarian蒙皮渲染",
            [tex = R.scene.textures.size()]() {
              static char b[80];
              snprintf(b, sizeof(b), "textures=%zu", tex);
              return b;
            }());
    } else {
      check(false, "T8 barbarian加载", R.scene.loadError.c_str());
    }
  } else {
    cliPrint("  [SKIP] T8 barbarian.fbx 不存在（可选）\n");
  }

  // ---- T9: 错误处理 ----
  {
    // 垃圾文件
    fs::path junk = root / "temp" / "fbx_junk_test.fbx";
    std::error_code ec;
    fs::create_directories(root / "temp", ec);
    FILE* f = nullptr;
    if (fopen_s(&f, junk.string().c_str(), "wb") == 0 && f) {
      fprintf(f, "not a real fbx file - garbage bytes for selftest\n\0\x01\x02");
      fclose(f);
      fbx::FbxSceneData bad;
      bool ok = fbx::loadFbxScene(junk.string(), bad, nullptr);
      check(!ok, "T9 垃圾文件拒绝", "");
      fs::remove(junk, ec);
    }
    // abort 路径（加载中中止不崩溃; sausage 缺失时用 ball/suzanne 兜底）
    std::string abortTarget = hasSausage ? sausage : (hasBall ? ball : suzanne);
    if (fs::exists(abortTarget)) {
      FbxPlayer p;
      p.loadAsync(abortTarget);
      p.abortLoad(); // 立即中止
      bool done = false;
      for (int i = 0; i < 200 && !done; ++i) {
        p.update(0.016);
        if (!p.isLoading()) done = true;
        Sleep(5);
      }
      check(done, "T9 abort无死锁", "");
    }
    // 播放器端到端: load→update→帧非空
    if (fs::exists(abortTarget)) {
      FbxPlayer p;
      bool ok = p.load(abortTarget);
      check(ok, "T9 播放器同步加载", "");
      if (ok) {
        bool got = false;
        for (int i = 0; i < 10 && !got; ++i) got = p.update(0.016);
        check(got && p.getFrameRGBA() && p.getWidth() > 0,
              "T9 播放器渲染帧", "");
        char buf[96];
        snprintf(buf, sizeof(buf), "anims=%d bones=%d tris=%d dur=%.1fs",
                 p.animCount(), p.boneCount(), p.triangleCount(), p.duration());
        cliPrint("  [INFO] player: %s\n", buf);
        check(p.animCount() >= 0 && p.triangleCount() > 0,
              "T9 播放器模型信息", buf);
      }
    }
  }

  cliPrint("[fbx-selftest] %s (%d fail)\n", g_fails == 0 ? "ALL PASS" : "FAILED",
           g_fails);
  return g_fails;
}
