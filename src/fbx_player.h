#pragma once
// ============================================================================
// fbx_player.h — FBX 模型查看播放器（#1773）
//
// 接口与 GifPlayer/WebmPlayer 一致（主循环/面板统一使用模式）:
//   loadAsync 异步加载(后台线程 ufbx 解析+动画烘焙+贴图解码)
//   update(dt) 推进骨骼动画/自动旋转 → CPU 软渲染 RGBA 帧
//   getFrameRGBA/getWidth/getHeight 供主循环上传纹理
//
// 播放控制对齐视频面板: pause/speed/loop/seek/stepFrame/duration/position
// 模型查看: 轨道相机自动旋转 + selectAnim 多剪辑切换 + orbitDrag 拖拽旋转
// ============================================================================
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class FbxPlayer {
public:
  FbxPlayer();
  ~FbxPlayer();

  /// 异步加载 FBX（立即返回, isLoaded() 轮询完成）
  bool loadAsync(const std::string& pathUtf8);
  /// 同步加载（阻塞, 仅 selftest/CLI 场景）
  bool load(const std::string& pathUtf8);
  void unload();
  /// #1550 非阻塞取消（置中止标志, 工作线程检查点自清理）
  void abortLoad();
  bool isLoading() const;

  /// 每帧调用: 推进动画/旋转, 需要时软渲染新帧; 返回是否有新帧待上传
  bool update(double dtSeconds);

  const uint8_t* getFrameRGBA() const;
  int getWidth() const;
  int getHeight() const;
  bool isAnimated() const;   // 含 ≥1 个动画剪辑
  bool isLoaded() const;
  void reset();

  // ---- 播放控制（视频面板同款）----
  void setPaused(bool p);
  bool isPaused() const;
  void setSpeed(double s);          // 0.25~4.0
  double getSpeed() const;
  void setLoop(bool on);
  bool isLooped() const;
  double duration() const;          // 当前剪辑时长（秒）
  double position() const;
  void seek(double tSeconds);
  void stepFrame(int dir);          // ±1/30s
  int currentFrame() const;         // 0基 30fps 帧号
  int totalFrames() const;

  // ---- 模型信息（信息栏/面板显示）----
  int meshCount() const;
  int boneCount() const;
  int triangleCount() const;
  int vertexCount() const;
  int animCount() const;
  const char* animName(int i) const;
  void selectAnim(int i);           // -1 = bind pose
  int currentAnim() const;

  // ---- 相机 ----
  void setAutoRotate(bool on);
  bool isAutoRotate() const;
  /// 拖拽旋转（dx/dy 像素 → yaw/pitch 增量）
  void orbitDrag(float dx, float dy);

  /// 软渲染统计（调试/自测）
  double lastRenderMs() const;

  /// #1815: 网格快照(粒子特效用) — bind pose 合并网格 → 8分量顶点流
  /// verts8: 每顶点(x,y,z,u,v,nx,ny,nz)平面数组; 顶点已归一化到[-0.5,0.5]域
  /// (世界包围球中心/半径), 法线保留local方向; maxTris=均匀抽样上限(0=全量)
  /// 顶点流即三角形流(顺序直通, lua端可直接喂 particle.set_mesh)
  bool meshSnapshot(std::vector<float>& verts8, int maxTris = 0) const;

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};
