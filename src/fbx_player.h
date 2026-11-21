#pragma once
// ============================================================================
// fbx_player.h — 3D 模型查看器（#2343 粒子系统架构重构）
//
// 渲染完全复用粒子系统的 3D模型显示架构（风主令#11009/#11010）:
//   加载: loadFbxScene(ufbx/fastgltf) → FbxSceneData（后台线程, 状态机保留）
//   注入: register_type(静态mesh域 behavior=17, hidden) + 全局归一化多材质
//         变体 mesh(commitFbxVariants) + 材质贴图(atlas槽: 贴图/纯色1x1)
//         + setMeshDepthMode(真深度遮挡) + 隐形emitter(光照参数载体)
//   显示: 钉住粒子(snapshotBatch: 每材质组1粒子, fx=(yaw,pitch)轨道姿态)
//         → vs/fs_particle_mesh 粒子管线渲染 → 粒子RT直通叠加;
//         背景=view取黑底纹理(1x1 clearColor)当图片显示。
//   原gpuscene专用渲染管线(主设备直渲/adopt/帧双缓冲/PBO回读)已删除;
//   缩略图/离屏渲染(renderFbxThumbnail/renderFbxSceneOffline)保留worker路径。
//
// 骨骼动画: GPU 插值 + 线性混合蒙皮 (顶点留在绑定空间)。
// 播放控制驱动查看器时钟; 粒子模型经 skeletal 标志走同一条路径。
// 模型查看: 轨道相机自动旋转 + orbitDrag拖拽 + WASD移动 + 黑底/光照调节。
// ============================================================================
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "fbx_model.h"
#include "fbx_render.h"

class FbxPlayer {
public:
  FbxPlayer();
  ~FbxPlayer();

  /// 异步加载 FBX（立即返回, isLoaded() 轮询完成）
  bool loadAsync(const std::string& pathUtf8);
  /// 同步加载（阻塞, 仅 selftest/CLI 场景）
  bool load(const std::string& pathUtf8);
  void unload();
  /// 非阻塞取消: 在飞加载世代闩锁自弃; 空闲等价 unload() — 调用后
  /// isLoaded()==false (切图离开FBX即释放, 面板随观看模式切换)
  void abortLoad();
  bool isLoading() const;

  /// 最近一次加载失败原因(空=无/未失败) — #2517: 解析器诊断(loadError)透传,
  /// UI层失败分支据此toast明示原因。unload()清零。
  std::string loadErrorMessage() const;

  /// 每帧调用(主线程): 粒子系统就绪后注入模型; 推进自动旋转并重发钉住
  /// 粒子姿态。返回=背景纹理新建/变化(viewer需更新textureId)。
  bool update(double dtSeconds);

  /// 背景纹理id(1x1 clearColor, 归player注销, viewer按texId消费显示)。
  /// 注入完成后非0; 0=未就绪。
  unsigned backgroundTexId() const;
  /// 逻辑显示尺寸(黑底图 16:9; images.setDimensions 消费)
  int getWidth() const;
  int getHeight() const;
  bool isAnimated() const;   // 场景含 ≥1 动画剪辑
  bool isLoaded() const;
  /// (#2517) 本会话是否走 WARP 轻量离屏渲染(gpu_scene PBR)而非粒子管线 —
  /// 主循环据此跳过粒子系统 kick(粒子链在WARP上首帧要付15s+巨型shader JIT)
  bool isWarpSceneMode() const;
  void reset();

  // ---- 播放控制 (当前剪辑; 暂停时仍可 seek) ----
  void setPaused(bool p);
  bool isPaused() const;
  void setSpeed(double s);          // 0.25~4.0
  double getSpeed() const;
  void setLoop(bool on);
  bool isLooped() const;
  double duration() const;          // 当前剪辑时长(秒)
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
  void selectAnim(int i);
  int currentAnim() const;

  // ---- 相机 ----
  void setAutoRotate(bool on);
  bool isAutoRotate() const;
  /// 拖拽旋转（dx/dy 像素 → yaw/pitch 增量 → 重发模型粒子姿态）
  void orbitDrag(float dx, float dy);
  /// 相机绝对定位 — 无模型时为 no-op。
  /// dist<=0 保持; yaw/pitch 任意弧度; fovYDeg<=0 保持(正交显示, 仅取景
  /// 比例参考)。已注入时立即重发。
  void setCam(float dist, float yaw, float pitch, float fovYDeg);
  /// 当前相机状态 (dist, yaw, pitch, fovYDeg)
  void getCam(float out[4]) const;
  /// 视点目标绝对定位 (模型归一化域坐标; 解算视角用)
  void setCamTarget(float x, float y, float z);
  void getCamTarget(float out[3]) const;
  /// 视点平移增量原值 (归一化域, 未换算世界坐标) — warpSubmit同款映射用
  void getCamTargetDelta(float out[3]) const;
  /// 游戏式按键移动(WASD 参照游戏惯例):
  /// dir 0=前(W,拉近) 1=后(S,拉远) 2=右(D) 3=左(A);
  /// down=true 按下开始持续移动(update 每帧按 dt 推进), false 抬起停止。
  /// 无模型 no-op。
  void setKeyMove(int dir, bool down);

  /// 渲染耗时（粒子管线下无独立渲染账 — 恒0, 调试API保留）
  double lastRenderMs() const;

  // ---- #1815: 网格快照(粒子特效用) — bind pose 合并网格 → 8分量顶点流
  /// verts8: 每顶点(x,y,z,u,v,nx,ny,nz)平面数组; 顶点已归一化到[-0.5,0.5]域
  /// (世界包围球中心/半径), 法线保留local方向; maxTris=均匀抽样上限(0=全量)
  /// 顶点流即三角形流(顺序直通, lua端可直接喂 particle.set_mesh)
  bool meshSnapshot(std::vector<float>& verts8, int maxTris = 0) const;

  /// PBR 参数 — 映射粒子系统光照(per-type表+隐形emitter: 光源角/强度/
  /// 环境光系数/各向异性/法线贴图)。覆盖式设置。
  void setPbrParams(const fbxr::RenderPbrParams& p);
  const fbxr::RenderPbrParams& pbrParams() const;

  /// 通用色度键素材适配参数 — 无 alpha 通道的纯色幕贴图由脚本
  /// 按素材声明 key 色列表; 通用默认 off(忠实贴图数据)。
  /// 已加载场景时立即重处理(key+dilate)并重发; 变更在下一次 load 生效。
  void setTextureKeys(const fbx::FbxTextureKeyParams& p);
  fbx::FbxTextureKeyParams textureKeyParams() const;
  /// 原子设置 key 参数 + UV 集索引(RPC 单调用)
  void texKeysSet(const fbx::FbxTextureKeyParams& p, int uvSet);
  /// 多 UV 集素材的集索引选择(-1=默认第0套; load 时生效)。
  void setUvSet(int idx);
  int uvSet() const;

  /// 清屏色 RPC — ARGB (黑底图颜色; 默认 0xFF000000 黑底)
  void setClearColor(uint32_t argb);
  uint32_t getClearColor() const;

  /// 3D查看器渲染调节 —
  /// 背景亮度(0~1 灰度清屏色) / 光照强度(0~2, 映射光源强度) /
  /// AA 超采样(1=关/2/4 — 直渲warpSubmit消费, 超采样+box下采样)。
  /// 面板参数仅会话内有效, 不持久化(#2806风主令)。
  void setBgBrightness(float b);
  float getBgBrightness() const;
  void setLightIntensity(float s);
  float getLightIntensity() const;
  void setAaScale(int ss);
  int getAaScale() const;

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};

// ============================================================================
// #1833: FBX 离屏缩略图渲染（独立于 FbxPlayer 实例, 供缩略图后台线程调用）
//
// 渲染走 gpuscene worker 离屏路径(纯GPU, 与查看器解耦 — 查看器已迁粒子
// 架构, 本路径仅服务缩略图出像素)。
// - 加载(ufbx 解析+烘焙+贴图) → 首帧姿态(有动画取 clip0 t=0; 无动画 bind
//   pose) → GPU渲染一帧 → 下采样输出
// - 相机取景: AABB 宽高双拟合 + 1.18 余量 + yaw=0.7/pitch=0.32/fovY=40°,
//   16:9 黑底不透明（0xFF000000）
// - ≤10万三角形 2x 超采样 + 2x2 box 下采样抗锯齿; 大模型 1x（成本保护）
// - outRgba: RGBA8 预乘 alpha, 行主序 top-to-bottom; 输出高 = maxDim(96~256),
//   宽 = 高*16/9（预览条 cell aspect 正确且 < MAX_ASPECT=2.5）
// - abortFlag: 置位时中止加载返回 false（thumbWorker 退出响应）
// - 线程安全: 多线程并发调用安全（worker线程FIFO串行, 各自独立场景/SceneGpu）
// ============================================================================
bool renderFbxThumbnail(const std::string& pathUtf8, int maxDim,
                        std::vector<uint8_t>& outRgba, int& outW, int& outH,
                        const std::atomic<bool>* abortFlag = nullptr);

// ============================================================================
// #1877(风主): 单模型/全场景离屏渲染 — 模型浏览API(model.render)核心。
// 独立于 FbxPlayer 实例, 直接消费 FbxSceneData(来自场景缓存), 走 gpuscene
// worker离屏管线(纯GPU, 同步mode0一帧出图)。
//   s            场景(调用线程只读共享安全)
//   meshIdx      -1=全部网格; >=0=单网格(蒙皮矩阵表保持全场景索引有效)
//   clipIdx/time 姿态: -1=bind pose; >=0=动画剪辑+时间(秒)蒙皮评估
//   cam          相机(调用方可预置 yaw/pitch/fovY); camAuto=true 时按
//                (过滤后)网格世界包围自动取景(target/dist, 宽高双拟合+1.18
//                余量, 与缩略图同参)
//   camOut       非null=回填实际使用相机(含自动取景结果)
//   outPixels    RGBA8(预乘alpha, 顶行在前) w*h
// 线程: 任意线程(GL工作经servicePostWait路由worker线程, SceneGpu
// 建/毁均在worker线程内)。
// ============================================================================
bool renderFbxSceneOffline(const fbx::FbxSceneData& s, int meshIdx,
                           int clipIdx, double time,
                           gpuscene::OrbitCamera cam, bool camAuto,
                           const gpuscene::PbrParams& pbr,
                           uint32_t clearColorArgb, int outW, int outH,
                            std::vector<uint32_t>& outPixels,
                            gpuscene::OrbitCamera* camOut = nullptr);
