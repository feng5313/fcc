#pragma once
// ============================================================================
// fbx_player.h — FBX 模型查看播放器（#1773; #1876 GPU化）
//
// 接口与 GifPlayer/WebmPlayer 一致（主循环/面板统一使用模式）:
//   loadAsync 异步加载(后台线程 ufbx 解析+动画烘焙+贴图解码)
//   update(dt) 推进骨骼动画/自动旋转 → GPU渲染新帧(异步收集)
//   getFrameRGBA/getWidth/getHeight 供主循环上传纹理
//
// #1876: 渲染走通用GPU渲染架构 gpuscene (纯GPU, 专用GL线程) —
//   顶点/蒙皮/材质 SSBO + GPU骨骼蒙皮 + 共享PBR着色核 + PBO异步回读。
//   CPU软光栅已删除, 无CPU回退。
//
// 播放控制对齐视频面板: pause/speed/loop/seek/stepFrame/duration/position
// 模型查看: 轨道相机自动旋转 + selectAnim 多剪辑切换 + orbitDrag 拖拽旋转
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
  /// #2300 非阻塞取消: 在飞加载世代闩锁自弃; 空闲等价 unload() — 调用后
  /// isLoaded()==false (切图离开FBX即释放, 面板随观看模式切换)
  void abortLoad();
  bool isLoading() const;

  /// 每帧调用: 推进动画/旋转, 需要时GPU渲染新帧; 返回是否有新帧待上传
  /// (#1876: GPU异步管线 — steady态每update收集上一帧, 1帧交付延迟)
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
  /// #1873(风主"固定角度对齐参考图"): 相机绝对定位 — 无模型时为 no-op。
  /// dist<=0 保持; yaw/pitch 任意弧度; fovYDeg<=0 保持。已加载时立即重渲染。
  void setCam(float dist, float yaw, float pitch, float fovYDeg);
  /// 当前相机状态 (dist, yaw, pitch, fovYDeg)
  void getCam(float out[4]) const;
  /// #1873: 视点目标绝对定位 (世界坐标; 解算视角用)
  void setCamTarget(float x, float y, float z);
  void getCamTarget(float out[3]) const;
  /// 游戏式按键移动(#1951, WASD 参照游戏惯例):
  /// dir 0=前(W,拉近) 1=后(S,拉远) 2=右(D) 3=左(A);
  /// down=true 按下开始持续移动(update 每帧按 dt 推进), false 抬起停止。
  /// 无模型 no-op。
  void setKeyMove(int dir, bool down);

  /// 软渲染统计（调试/自测; GPU提交+回读耗时）
  double lastRenderMs() const;

  // ---- #2319 GPU直通显示 (架构统一基准: 主设备内联渲染+adopt直通, 风主令#10922) ----
  // 架构: 主设备模式 — gpuscene(setMainDevice)在g_dx11上主线程直渲(renderMain),
  // 自持RT的SRV经dx11AdoptExternalSrv登记进池(与粒子系统RT直通合成同构),
  // viewer按texId直采合成 — 零CPU像素零CopyResource零fence。
  // 主设备不可用(无DX11)→回退旧CPU帧路径(getFrameRGBA+dx11UpdateTexture,
  // 行为零变化), 两条路 update() 返回true语义一致(有新帧待上屏)。
  /// 主设备直渲就绪(场景已加载且g_dx11设备可用); false=CPU回退路径
  bool displayReady() const;
  /// adopt登记进池的显示纹理id(0=未建立)。归player注销(external只摘登记),
  /// viewer持有并消费; 由consumeDisplayFrame()建立/重建(RT重建时re-adopt)。
  unsigned displayTexId() const;
  /// update()返回true后主线程调用: 维护adopt登记(指针稳定=零开销)。
  /// true=本帧有新渲染内容(需重绘); false=未就绪(保留旧画面, 下帧自然重试)。
  bool consumeDisplayFrame();

  /// #1815: 网格快照(粒子特效用) — bind pose 合并网格 → 8分量顶点流
  /// verts8: 每顶点(x,y,z,u,v,nx,ny,nz)平面数组; 顶点已归一化到[-0.5,0.5]域
  /// (世界包围球中心/半径), 法线保留local方向; maxTris=均匀抽样上限(0=全量)
  /// 顶点流即三角形流(顺序直通, lua端可直接喂 particle.set_mesh)
  bool meshSnapshot(std::vector<float>& verts8, int maxTris = 0) const;

  /// #1873(风主): PBR 参数 — 与粒子系统鱼群/昆虫 fs_particle_mesh.glsl 对齐
  /// (自定义颜色/各向异性/法向贴图/光照和环境光/水下波纹开关)。覆盖式设置。
  void setPbrParams(const fbxr::RenderPbrParams& p);
  const fbxr::RenderPbrParams& pbrParams() const;

  /// #1873(风主): 通用色度键素材适配参数 — 无 alpha 通道的纯色幕贴图由脚本
  /// 按素材声明 key 色列表; 通用默认 off(忠实贴图数据)。
  /// 已加载场景时立即重处理(key+dilate+mip 重建)并重渲染。
  void setTextureKeys(const fbx::FbxTextureKeyParams& p);
  fbx::FbxTextureKeyParams textureKeyParams() const;
  /// 原子设置 key 参数 + UV 集索引(RPC 单调用)
  void texKeysSet(const fbx::FbxTextureKeyParams& p, int uvSet);
  /// #1873(风主): 多 UV 集素材的集索引选择(-1=默认第0套; load 时生效)。
  void setUvSet(int idx);
  int uvSet() const;

  /// #1873(风主): 清屏色 RPC — ARGB (默认 0xFF000000 黑底; 参考图对齐/嵌入合成用)
  void setClearColor(uint32_t argb);
  uint32_t getClearColor() const;

  /// #2055(风主): 3D查看器渲染调节 —
  /// 背景亮度(0~1 灰度清屏色) / 光照强度(0~2, pbr.lightStr) /
  /// AA 超采样(1=关 2/4=SSAA 渲染后box下采样)。已加载时立即重渲。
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
// #1876: 渲染走通用GPU渲染架构 gpuscene (纯GPU, 与查看器同管线同观感)。
// - 加载(ufbx 解析+烘焙+贴图) → 首帧姿态(有动画取 clip0 t=0, 与查看器打开
//   首帧一致; 无动画 bind pose) → GPU渲染一帧 → 下采样输出
// - 相机取景与查看器 consumeScene 同参（AABB 宽高双拟合 + 1.18 余量 +
//   yaw=0.7/pitch=0.32/fovY=40°）, 16:9 黑底不透明（0xFF000000）
// - ≤10万三角形 2x 超采样 + 2x2 box 下采样抗锯齿; 大模型 1x（成本保护）
// - outRgba: RGBA8 预乘 alpha, 行主序 top-to-bottom; 输出高 = maxDim(96~256),
//   宽 = 高*16/9（预览条 cell aspect 正确且 < MAX_ASPECT=2.5）
// - abortFlag: 置位时中止加载返回 false（thumbWorker 退出响应）
// - 线程安全: 多线程并发调用安全（GL线程FIFO串行, 各自独立场景/SceneGpu）
// ============================================================================
bool renderFbxThumbnail(const std::string& pathUtf8, int maxDim,
                        std::vector<uint8_t>& outRgba, int& outW, int& outH,
                        const std::atomic<bool>* abortFlag = nullptr);

// ============================================================================
// #1877(风主): 单模型/全场景离屏渲染 — 模型浏览API(model.render)核心。
// 独立于 FbxPlayer 实例, 直接消费 FbxSceneData(来自场景缓存), 走与查看器/
// 缩略图同一 gpuscene GPU管线(纯GPU, 同步mode0一帧出图)。
//   s            场景(调用线程只读共享安全)
//   meshIdx      -1=全部网格; >=0=单网格(蒙皮矩阵表保持全场景索引有效)
//   clipIdx/time 姿态: -1=bind pose; >=0=动画剪辑+时间(秒)蒙皮评估
//   cam          相机(调用方可预置 yaw/pitch/fovY); camAuto=true 时按
//                (过滤后)网格世界包围自动取景(target/dist, 宽高双拟合+1.18
//                余量, 与查看器consumeScene同参)
//   camOut       非null=回填实际使用相机(含自动取景结果)
//   outPixels    RGBA8(预乘alpha, 顶行在前) w*h
// 线程: 任意线程(GL工作经servicePostWait路由gpuscene专用GL线程, SceneGpu
// 建/毁均在GL线程内)。
// ============================================================================
bool renderFbxSceneOffline(const fbx::FbxSceneData& s, int meshIdx,
                           int clipIdx, double time,
                           gpuscene::OrbitCamera cam, bool camAuto,
                           const gpuscene::PbrParams& pbr,
                           uint32_t clearColorArgb, int outW, int outH,
                           std::vector<uint32_t>& outPixels,
                           gpuscene::OrbitCamera* camOut = nullptr);
