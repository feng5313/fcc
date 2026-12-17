#pragma once
// ============================================================================
// fcc 3D 渲染后端抽象层
// - 1024×1024 细分的网格四边形，支持变形
// - 后端无关：DX11 已实现（当前唯一后端，#10086 GL 链清除），GLES 3.0 / Vulkan（将来）
// - 渲染/交互分离，支持多平台
// ============================================================================

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace render {

// ============================================================================
// 不透明句柄
// ============================================================================
using TexHandle = uint32_t;  // 0 = 无效
using MeshHandle = uint32_t; // 0 = 无效

inline constexpr TexHandle INVALID_TEX = 0;
inline constexpr MeshHandle INVALID_MESH = 0;

// ============================================================================
// 4x4 列主序矩阵（与 GLSL 约定一致）
// ============================================================================
using Mat4 = float[16];

inline void mat4Identity(Mat4 &m) {
  for (int i = 0; i < 16; ++i)
    m[i] = 0.0f;
  m[0] = m[5] = m[10] = m[15] = 1.0f;
}

// 两个 4x4 矩阵相乘：out = a * b（列主序）
inline void mat4Mul(Mat4 &out, const Mat4 &a, const Mat4 &b) {
  Mat4 tmp;
  for (int i = 0; i < 4; ++i) {
    for (int j = 0; j < 4; ++j) {
      float sum = 0;
      for (int k = 0; k < 4; ++k)
        sum += a[i + k * 4] * b[k + j * 4];
      tmp[i + j * 4] = sum;
    }
  }
  for (int i = 0; i < 16; ++i)
    out[i] = tmp[i];
}

// ============================================================================
// 纹理缓存条目
// ============================================================================
struct CachedTex {
  TexHandle handle = INVALID_TEX;
  int w = 0;
  int h = 0;
};

// ============================================================================
// 逐顶点变形数据（用于未来的扭曲效果）
// ============================================================================
struct DeformVertex {
  float dx, dy; // NDC 空间中的位移偏移
};

// ============================================================================
// 后端配置
// ============================================================================
struct BackendConfig {
  int screenW = 1920;
  int screenH = 1080;
  int meshDivisions = 1024;
  bool debug = false;
};

// ============================================================================
// 抽象渲染后端
// ============================================================================
class Backend {
public:
  virtual ~Backend() = default;

  // ---- 生命周期 ----
  virtual bool init(void *nativeWindow, const BackendConfig &cfg) = 0;
  virtual void shutdown() = 0;
  virtual void resize(int w, int h) = 0;

  // ---- 帧 ----
  virtual void beginFrame() = 0;
  virtual void endFrame() = 0;
  virtual void clear(float r, float g, float b, float a) = 0;
  // 清除当前绑定的渲染目标 (beginPaintTarget后使用, clear只清除backbuffer)
  virtual void clearCurrentTarget(float r, float g, float b, float a) = 0;

  // ---- 纹理 ----
  virtual TexHandle createTexture(const uint8_t *rgba, int w, int h) = 0;
  // 创建流式纹理（DYNAMIC usage + Map/DISCARD更新），适合频繁更新的视频帧
  virtual TexHandle createStreamingTexture(int w, int h) = 0;
  // 创建可局部更新的纹理（DEFAULT usage, 支持updateTextureSubData的box更新）
  // 用于编辑器图层: 初始内容为全0
  virtual TexHandle createStagingTexture(int w, int h) = 0;

  // (#2743) F16半精度合成RT(R16G16B16A16_FLOAT, SRV+RT):
  // premul合成链(copySelection/merge合成核心)专用。8bit RT存premul
  // 回读除法unpremul在低alpha边缘放大量化误差→淡黑边; F16保持精度。
  // 初始内容未定义(调用方必须clear后再绘制)。不可用时返回INVALID_TEX。
  virtual TexHandle createStagingTextureF16(int w, int h) {
    (void)w; (void)h; return INVALID_TEX;
  }
  // (#3191) 单通道float覆盖RT(R32_FLOAT, SRV+UAV): polygonCoveragePass的
  // compute逐行精确光栅化输出目标(含fillRule resolve的最终coverage),
  // vectorShadePass直读R通道(采样端格式无关)。初始内容未定义(每次
  // coverage pass先ClearUAV)。不可用时返回INVALID_TEX(调用方回退RGBA8)。
  virtual TexHandle createStagingTextureR32F(int w, int h) {
    (void)w; (void)h; return INVALID_TEX;
  }
  // 创建无初始数据的空纹理（内容未定义，仅作分块上传目标，
  // 上传完成前不得采样上屏）。不可用时返回 INVALID_TEX（调用方回退同步上传）。
  virtual TexHandle createEmptyTexture(int w, int h) { (void)w; (void)h; return INVALID_TEX; }
  // ---- (#2351) worker 线程上传（主线程零大拷贝）----
  // Intel 实测：主线程/共享 runtime 锁路径 Map 写 16-40MB = 40-146ms/张。
  // 终局架构=worker 专属设备（同 adapter、专属提交队列，与 mpv/gpu_scene
  // worker 同构）：CPU memcpy+DMA copy 全在 worker 私有队列完成，主线程只
  // 收养共享句柄（µs）。GL/无独立设备后端返回 false（调用方回退同步上传）。
  virtual bool uploadSupportsWorkerThread() { return false; }
  // worker 线程执行：建纹理+写入像素，返回跨设备共享句柄（不透明）；
  // 失败返回 nullptr。
  virtual void* workerUploadCreate(const uint8_t* rgba, int w, int h) {
      (void)rgba; (void)w; (void)h; return nullptr;
  }
  // 主线程执行：收养共享句柄（OpenSharedResource+建 SRV+入池），返回句柄。
  virtual TexHandle adoptWorkerTexture(void* sharedHandle) {
      (void)sharedHandle; return INVALID_TEX;
  }
  // 未收养的共享条目丢弃：D3D11 legacy shared handle 随设备生命周期，
  // 无独立释放语义；留给后端实现（默认 no-op）。
  virtual void releaseWorkerHandle(void* sharedHandle) { (void)sharedHandle; }

  // 创建简单四边形网格(4顶点6索引, stride=5: x,y,z,u,v)
  // 用于编辑器2D图层渲染, 避免使用512×512变形网格的巨大开销
  virtual MeshHandle createQuadMesh() = 0;
  virtual void destroyTexture(TexHandle id) = 0;
  virtual void getTextureSize(TexHandle id, int &w, int &h) = 0;
  // 更新已有纹理的像素数据（视频帧更新用，避免反复创建/销毁）
  virtual void updateTextureData(TexHandle id, const uint8_t *rgba, int w,
                                 int h) = 0;
  // 局部更新纹理子区域（脏矩形优化: 只更新修改的像素区域）
  // offsetX/Y = 子区域在纹理中的偏移, subW/subH = 子区域大小
  virtual void updateTextureSubData(TexHandle id, const uint8_t *rgba,
                                    int offsetX, int offsetY,
                                    int subW, int subH) = 0;

  // ---- 网格 ----
  virtual MeshHandle createMesh() = 0;
  // 指定细分数创建网格(自适应画质降/恢复柔体渲染网格密度用)
  virtual MeshHandle createMeshDiv(int div) = 0;
  virtual void destroyMesh(MeshHandle id) = 0;
  // 更新图片网格的顶点数据（stride=5: x,y,z,u,v），用于布料变形
  virtual void updateMeshVertices(MeshHandle mesh, const float *vertices,
                                  int vertexCount) = 0;
  // 获取网格的顶点数和细分数
  virtual int getMeshVertexCount(MeshHandle mesh) = 0;
  virtual int getMeshDivisions(MeshHandle mesh) = 0;
  // 设置布料曲线数据（GPU着色器用）：每条曲线= cx,cy,radiusX,radiusY
  // velX/velY = 拖拽速度（触发果冻晃动）
  virtual void setSoftBodyCurves(const float *curveData, int numCurves,
                                 float time, float velX, float velY) = 0;
  // 设置布料物理参数（从配置文件传入）
  virtual void setSoftBodyParams(float domeRatio, float bulge, float dampRate,
                                 float omega, float gravity, float wobble) = 0;

  // 绑定GPU变形缓冲 (compute shader输出), vertex shader从中读取顶点位置
  // srv=nullptr时禁用变形, 使用原始VBO顶点位置
  virtual void setDeformBuffer(void *srv, int vertexCount) = 0;

  // ---- 渲染 ----
  // 设置强制不透明模式（音乐模式用：忽略纹理alpha，黑色区域不透明）
  virtual void setForceOpaque(bool v) = 0;
  virtual void setTexFlipY(bool v) { (void)v; }
  // 设置最近邻过滤（像素点对点, 编辑器>=100%缩放时使用）
  virtual void setNearestFilter(bool v) = 0;
  // 设置纹理寻址模式: false=CLAMP(默认), true=WRAP(平铺, 用于棋盘格背景)
  virtual void setTileMode(bool v) = 0;
  // 棋盘格模式: 在GPU shader中直接绘制棋盘格, 不需要纹理
  // scaleX/Y = UV乘以该值后取整, 控制格子密度
  virtual void setCheckerMode(bool v, float scaleX = 64.0f, float scaleY = 64.0f) = 0;

  // 混合模式: 控制renderMesh的GPU alpha blend
  // 0=Normal(默认, premul alpha: src*1 + dst*(1-srcA))
  // 1=EraseMultiply(橡皮擦: dst *= (1-srcA), src贡献为0)
  virtual void setBlendMode(int mode) = 0;
  virtual int getBlendMode() = 0;

  // ---- VR 立体重投影 (equirect 贴球 + 透视相机, 正规VR眼镜渲染管线) ----
  // projMode: 0=关 1=equirect180(VR180标准) 2=equirect(360°全景)
  // yawDeg/pitchDeg: 相机视角(度); tanHalfFov=tan(输出水平FOV/2)
  // eyeHalfRad: (旧鱼眼半角参数, 已弃占位); winAspect: 输出窗口 高/宽
  // outProj: 输出投影 0=透视rectilinear 1=圆柱cylindrical(转动畸变恒定)
  // 默认空实现(后端不支持时 VR 模式退化为平面显示)。
  virtual void setVrViewParams(int projMode, float yawDeg, float pitchDeg,
                               float tanHalfFov, float eyeHalfRad,
                               float winAspect, float outProj = 0.0f) {
    (void)projMode; (void)yawDeg; (void)pitchDeg;
    (void)tanHalfFov; (void)eyeHalfRad; (void)winAspect; (void)outProj;
  }
  // 使用纹理、MVP 矩阵、alpha 渲染网格。
  // 阴影 uniform 控制 UV [0,1] 外部的柔和阴影渲染。
  // premulSample=1: straight纹理在premul域插值采样(逐texel rgb*a再加权),
  // 任意缩放时透明邻域不再把半透明边缘压暗 — 矢量图线框显示暗边根治(#2847)
  // premulSample=2: 纹理本身已是premul(矢量显示RT由vectorShadePass的SRC_ALPHA
  // 混合写入=premul域), 硬件插值直接输出不再乘alpha — 二次乘a使AA带cov²暗化
  // =透明底上每条填充边界出现灰/黑线框(#3003风主令#15276/#15290)
  // uvRect=(scaleU,scaleV,offU,offV) (#2878风主令·所有模式共用渲染代码):
  // 顶点UV仿射变换 — 同一张画布子区域矢量RT可贴到整图UV域的物理变形网格
  // (WARP/mesh路径), 使四模式命中同一张RT逐位一致; nullptr=恒等(原语义)
  virtual void renderMesh(MeshHandle mesh, TexHandle tex, const Mat4 &mvp,
                          float alpha = 1.0f, float shadowSpreadUvX = 0.0f,
                          float shadowSpreadUvY = 0.0f,
                          float shadowOpacity = 0.0f,
                          int premulSample = 0,
                          const float* uvRect = nullptr) = 0;

  // ---- GPU反色光标 (直接在backbuffer上反色绘制) ----
  // 在屏幕坐标(sx,sy)处绘制反色光标环, radius=屏幕像素半径
  // shape=0:圆形 1:斜条 2:喷枪 3:粉笔
  // blendState: dst = src * (1-dst) → src=白色时 dst=1-dst (反色)
  // shader内clip丢弃环以外的像素, 只反色轮廓带
  // 返回true=本帧确实绘制(目标RT有效); false=被跳过(shader族缺席/目标RT无效等),
  // 调用方据此决定是否让出系统箭头(#2972 光标可见性不变量)
  virtual bool drawInvertCursor(float sx, float sy, float radius, int shape) = 0;

  // ---- 帧缓冲输出 ----
  virtual void readPixels(uint8_t *buffer, int w, int h) = 0;
  virtual void getFramebufferSize(int &w, int &h) = 0;

  // ---- 编辑器GPU画笔 (render-to-texture) ----
  // 开始渲染到指定纹理 (作为render target)
  virtual bool beginPaintTarget(TexHandle tex) = 0;
  // 结束渲染到纹理, 恢复后台缓冲
  virtual void endPaintTarget() = 0;
  // 渲染多个笔刷dab (Krita-style stamp) 到当前paint target
  // dabX/dabY = dab中心坐标数组 (纹素坐标), dabCount = dab数量
  // radius/hardness/opacity = 笔刷参数
  // r,g,b = 颜色 (0-1)
  // blendMode = 0=绘画(alpha blend), 1=擦除(erase blend)
  // texW/texH = 纹理尺寸
  // selTex = 选区纹理句柄 (INVALID_TEX=无选区限制)
  // channelMask = 通道写入过滤位掩码 bit0=R bit1=G bit2=B bit3=A (0xF=全通道)
  // deterministicSeed(#2878) = true: 颗粒种子确定性 — 矢量渲染重渲与增量
  // 渲染结果恒等(绘画中=完成后一致根保障); false(默认)=时序种子(像素笔迹
  // 行为, 与旧版逐位一致)
  // 确定性种子分形:
  //   喷枪(shape==2): per-dab位置哈希(重叠dab颗粒互补=连续喷涂)
  //   粉笔(shape==3): strokeSeed>=0时整笔画共用(重叠不互补=颗粒感, 同像素
  //   模式per-stroke语义; 由调用方按笔画身份算好传入, 如首锚点坐标哈希);
  //   strokeSeed<0(默认)回退per-dab位置哈希
  virtual void paintDabs(const float* dabX, const float* dabY, int dabCount,
                         float radius, float hardness, float opacity,
                         float r, float g, float b,
                         int blendMode, int texW, int texH,
                         TexHandle selTex = INVALID_TEX,
                         int shape = 0,
                         int channelMask = 0xF,
                         bool deterministicSeed = false,
                         float strokeSeed = -1.f) = 0;
  // (#2678) 渐变填充: 单quad覆盖整个paint target, per-pixel按位置计算t
  // (0=线性 1=径向 2=角度), 颜色=c1→c2插值(含alpha), 预乘src-over混合。
  // 坐标=图层像素坐标; 着色器未就绪返回false(调用方回退CPU路径)。
  virtual bool paintGradient(float x0, float y0, float x1, float y1,
                             float c1r, float c1g, float c1b, float c1a,
                             float c2r, float c2g, float c2b, float c2a,
                             int type, int texW, int texH,
                             TexHandle selTex = INVALID_TEX,
                             int channelMask = 0xF) {
    (void)x0; (void)y0; (void)x1; (void)y1; (void)c1r; (void)c1g; (void)c1b; (void)c1a;
    (void)c2r; (void)c2g; (void)c2b; (void)c2a; (void)type; (void)texW; (void)texH;
    (void)selTex; (void)channelMask;
    return false;
  }
  // 从GPU纹理回读到CPU缓冲
  // (#2740) 按纹理格式决定像素字节宽: RGBA=4字节(RGBA8), R8_UNORM=1字节
  // (单通道蒙版回读, out缓冲须按1字节/像素预留)
  virtual void readbackTexture(TexHandle tex, uint8_t *out,
                               int offsetX, int offsetY,
                               int subW, int subH) = 0;

  // (#2743) 从F16合成RT回读并float域精确unpremul成straight RGBA8:
  // 消灭"8bit premul RT→CPU除法还原straight"的有损转换——8bit预乘值
  // 量化误差±0.5经除以a后放大为±0.5/a(低alpha边缘=淡黑边); F16(10bit
  // 尾数)在float域除法后误差<1/8LSB, byte round后≤1LSB。
  // tex必须为R16G16B16A16_FLOAT且内容为premul(rgb*=a)。
  // a=0像素输出rgb=0; a=255(1.0)精确直通。
  virtual void readbackTextureF16Unpremul(TexHandle tex, uint8_t *out,
                                          int offsetX, int offsetY,
                                          int subW, int subH) {
    (void)tex; (void)out; (void)offsetX; (void)offsetY; (void)subW; (void)subH;
  }

  // (#2743) 粘贴apply: 画布空间premul srcRT(F16)按mvp重采样(premul域
  // bilinear无黑边)→float域精确unpremul→blendOver公式(straight over含
  // 除法, 与老CPU粘贴editor.h blendOver(strength=1)同语义, 含channelMask
  // 通道掩码/仅A亮度调制/A不勾强制不透明)→Replace直写层RT(straight约定)。
  // dst层RT快照snapTex由调用方copyTexture提供(读写同纹理禁止)。
  // mvp=层像素uv→画布uv(与applyEraseClipPass的mvp同构造, 见
  // editor_paint.cpp buildLocalEraseMVP)。返回false=shader未就绪(调用方重试)。
  // alphaPrepared: 画笔已在采样前处理亮度转A/强制不透明，只需恢复未勾选的RGB。
  virtual bool pasteApplyPass(TexHandle dstRT, TexHandle snapTex,
                              TexHandle srcRT, const Mat4 &mvp,
                              int channelMask = 0xF, bool alphaPrepared = false) {
    (void)dstRT; (void)snapTex; (void)srcRT; (void)mvp; (void)channelMask;
    (void)alphaPrepared;
    return false;
  }

  // (#2678) ---- 异步GPU→CPU回读: 主线程零阻塞 ----
  // 大纹理(4K画布131MB)同步Map在Intel UM驱动上阻塞1s+ → 主线程冻结。
  // 协议: 主线程beginAsyncReadback发起(仅记录GPU命令,立即返回) →
  // 每帧pollAsyncReadback非阻塞轮询(GPU拷贝完成时Map并返回像素指针,
  // 映射保持) → 消费者(可为后台线程)读完后主线程endAsyncReadback释放。
  // 句柄opaque虚基类; 同一时间可多个在飞。
  struct AsyncReadback { virtual ~AsyncReadback() = default; };
  virtual AsyncReadback *beginAsyncReadback(TexHandle tex,
                                            int x, int y, int w, int h) = 0;
  // true=完成且已Map: outPtr/outRowPitch有效(行距可能>width*4,逐行取);
  // false=仍在飞, 下帧再问。失败(设备丢失等)也返回true且outPtr=nullptr。
  virtual bool pollAsyncReadback(AsyncReadback *rb,
                                 const uint8_t *&outPtr, int &outRowPitch) = 0;
  // Unmap+释放句柄。调用后outPtr失效(消费者必须已读完)。
  virtual void endAsyncReadback(AsyncReadback *rb) = 0;

  // (#2678) ---- 光栅化scissor: 限制renderMesh像素写入区域 ----
  // 保留模式脏矩形渲染核心: scissor外的片元被GPU硬件丢弃,
  // 画笔只重画改动区域而非全屏。坐标=当前RT左上原点像素; w<=0||h<=0=关闭。
  virtual void setScissorRect(int x, int y, int w, int h) = 0;

  // ---- GPU调光调色/滤镜 (全屏quad render-to-texture) ----
  // GPU调整参数: 所有调光调色和滤镜参数打包为256字节constant buffer
  // 操作: 从srcTex采样 → GPU shader处理 → 写入dstTex
  // 模糊需要单独的applyBlurPass (separable gaussian, 两pass H+V)
  struct AdjustParams {
    // HDR
    float hdrExposure, hdrHighlight, hdrShadow;     // 0-2
    // 亮度/对比度
    float bcBrightness, bcContrast;                 // 5-6 (-100~100)
    // HSL
    float hslHue, hslSaturation, hslLightness;      // 7-9
    // 色阶
    float levelsBlack, levelsWhite, levelsGamma;    // 10-12
    // 色彩平衡
    float cbTemp, cbTint;                           // 13-14
    // 锐化
    float sharpenAmount;                            // 15
    // 噪点
    float noiseAmount;                              // 16
    // 暗角
    float vignetteAmount, vignetteSize;             // 17-18
    // 图像尺寸 (用于暗角计算)
    float imgW, imgH;                               // 19-20
    // 风格化滤镜
    float filmAmount, vintageAmount;                // 21-22 (胶片/复古效果强度0~1)
    float scratchSeed;                              // 23 (复古划痕随机种子)
    // padding to 256 bytes (16 floats * 4 = 64 bytes per row, need 4 rows)
    float _pad[8];                                  // pad (总大小与旧版一致)
  };

  // 美颜参数: 单独的constant buffer结构 (与调色参数分离)
  struct BeautyParams {
    float smooth;        // 磨皮强度 0~1
    float whiten;        // 美白强度 0~1
    float redden;        // 红润强度 0~1
    float sharpen;       // 细节锐化 0~1
    float eyeBrighten;   // 亮眼 0~1
    float imgW, imgH;    // 图像尺寸
    float _pad, _pad2;   // pad to 32 bytes (8 floats)
  };
  // 点调整: HDR/亮度对比度/HSL/色阶/色彩平衡/锐化/噪点/暗角 (无模糊)
  virtual void applyAdjustments(TexHandle srcTex, TexHandle dstTex,
                                int w, int h, const AdjustParams& params) = 0;
  // Separable高斯模糊pass: direction=0=水平, 1=垂直
  // bbox: (#3204) 限域(RT像素, nullptr=全槽) — shadow/glow blur只写bbox+pad域
  // (#3208) premulIn=true: 输入RT已premul域(矢量链RT, vectorShadePass
  // SRC_ALPHA blend写入), rgb不再乘a、输出保持premul域; false=straight旧口径
  virtual void applyBlurPass(TexHandle srcTex, TexHandle dstTex,
                             int w, int h, float radius, int direction,
                             const int bbox[4] = nullptr,
                             bool premulIn = false) = 0;
  // ---- GPU高质量重采样 (#2531 画布缩放原图) ----
  // Lanczos3可分离单轴pass (res/shaders/hlsl/render/resize_ps.hlsl):
  // dir: 0=水平(srcLen→dstLen, dstTex尺寸=dstLen×源高) 1=垂直(同理)
  // premulIn=输入预乘alpha(首pass), unpremulOut=输出反预乘(末pass)
  // 返回false=shader未就绪(已kick后台编译, 调用方稍后重试)
  virtual bool applyResizePass(TexHandle srcTex, TexHandle dstTex,
                               int srcLen, int dstLen, int dir,
                               bool premulIn, bool unpremulOut) = 0;
  // 从srcTex拷贝到dstTex (尺寸必须相同)
  virtual void copyTexture(TexHandle dstTex, TexHandle srcTex) = 0;

  // ---- (#2735任务4) GPU线框像素变形: MLS相似逆映射重采样单pass ----
  // dstTex=目标图层纹理(RT), snapTex=会话起始快照(已premulTexture预乘化;
  // 底/面均采样自快照, 每帧整帧重算零累积)。
  // 蒙版/逆映射全在shader内(CPU零逐像素零上传); scissor由调用方控制。
  // 返回false=shader未就绪(已kick后台编译, 调用方稍后重试), 无CPU回退。
  struct WarpParams {
    const float *srcAnchors; // 旧锚点画布像素 [x0,y0,...] (MLS的Q)
    const float *dstAnchors; // 新锚点画布像素 (MLS的P)
    const float *polyOld;    // 旧线框多边形采样点(画布像素, 闭合)
    const float *polyNew;    // 新线框多边形采样点
    int anchorCount;         // 锚点数(≥3, 无上限 — StructuredBuffer上传)
    int polyCount;           // 多边形采样点数(≥3, 无上限)
    float feather;           // 蒙版羽化(像素)
    int useSim;              // 1=全锚点一致相似快路径(sim*有效)
    float simCSx, simCSy, simCDx, simCDy;
    float simK, simCosA, simSinA;
    float l2c[6], c2l[6];    // 图层本地↔画布仿射(行主序2x3)
    int texW, texH;          // 图层纹理尺寸
    int sx, sy, sw, sh;      // scissor(图层本地像素, ≤0=全纹理)
    int mode;                // 0=浮动副本(只放变形内容) 1=结束合并(底+面落位)
  };
  virtual bool paintWarp(TexHandle dstTex, TexHandle snapTex,
                         const WarpParams &p) {
    (void)dstTex; (void)snapTex; (void)p;
    return false;
  }
  // (#2735任务4) 快照预乘化: dstTex := srcTex的预乘alpha版本(w/h=纹理尺寸,
  // 两纹理同尺寸)。warp重采样在预乘域做bilinear, 半透明边缘颜色纯净
  // (AA只衰减alpha)。返回false=shader未就绪(调用方回退直乘快照)。
  virtual bool premulTexture(TexHandle dstTex, TexHandle srcTex, int w, int h) {
    (void)dstTex; (void)srcTex; (void)w; (void)h;
    return false;
  }

  // ---- (#2737) 编辑器GPU pass基础 (纯GPU化Wave1) ----
  // 单通道蒙版RT纹理: R8_UNORM(SRV+RTV, 初始内容全0)。格式选型: 源alpha/选区
  // 均为8bit精度, alpha提取与MAX并集在R8上零损失; R16_FLOAT仅羽化/浮点累积
  // 超出8bit精度才有意义且带宽翻倍 — 蒙版管线当前全为8bit源头, R8最优。
  virtual TexHandle createMaskTexture(int w, int h) {
    (void)w; (void)h; return INVALID_TEX;
  }
  // ① 擦除裁剪pass: 调制dst的alpha (straight-alpha管线, RGB保持原值不
  // 变——乘RGB会产生预乘语义的边缘黑边)。clip=强度纹理(单通道
  // createMaskTexture产物, 画布空间, 1=完全擦除; 采样单通道取R, RGBA取A
  // 自动判定)。mvp空=clip按dst的uv直接采样(画布空间一致);
  // mvp非空=dst像素NDC(y向上)经矩阵映射clip采样uv(已变换图层对齐画布蒙版,
  // 列主序同renderMesh: p=mul(mvp,ndc), uv=p.xy/w*0.5+0.5)。
  // straightAlpha=true(默认): dst.a*=(1-clip), RGB不动 — straight存储的
  // 图层纹理。false: dst.rgb和a同乘(1-clip) — 预乘存储的RT(renderMesh
  // 管线产物, 预乘空间擦除需rgb同步缩放保持预乘一致性)。
  virtual void applyEraseClipPass(TexHandle dst, TexHandle clipTex,
                                  const Mat4 *mvp = nullptr,
                                  bool straightAlpha = true) {
    (void)dst; (void)clipTex; (void)mvp; (void)straightAlpha;
  }
  // ② 纹理合成pass: src以over合成绘制到dstRT的(ox,oy)像素
  // 偏移处(1:1纹素对齐, 越界discard)。clipTex可空, 非空时clip调制src的alpha
  // (按dstRT的uv采样, 通道判定同①)。channelMask=通道写入位掩码(bit0=R bit1=G
  // bit2=B bit3=A, 同paintDabs: 0x7=rgb 0x8=a 0xF=rgba)。
  // (#3208) srcPremul: 0=straight源(画笔dab链), 保持旧straight over公式;
  // 1=premul源(矢量链RT: fur/shadow/glow, vectorShadePass SRC_ALPHA blend写入),
  // 走premul over直出; (#3383) 2=premul源+straight dst(像素层)→straight输出
  // (像素模式烧录: vectorTex premul合成进straight像素层)
  virtual void compositeTexPass(TexHandle dstRT, TexHandle srcTex,
                                TexHandle clipTex, int ox, int oy,
                                int channelMask = 0xF,
                                const int bbox[4] = nullptr,
                                int srcPremul = 0) {
    (void)dstRT; (void)srcTex; (void)clipTex; (void)ox; (void)oy;
    (void)channelMask; (void)bbox; (void)srcPremul;
  }
  // (#14072-7/#2878) 边线区域挖除: dst.a *= (1-M), RGB保持(straight存储RGB
  // 不可乘(1-s), #2734黑边)。(#2878)覆盖mask M=saturate(src.a/opacity):
  // 边线主体(a≥opacity)填充全挖(不论是否半透明完全遮盖渐变填充#14489),
  // dab抗锯齿软边按a/opacity比例保留填充(AA区与填充融合#14497), 未覆盖处
  // (a=0颗粒间隙)填充保留(#14490)。
  // (#2878九轮) 边线与填充的premul加法合成(挖除+合成一步, 黑缝根修):
  // doErase=true=闭合填充曲线(M=边线覆盖挖除让位+加法补回, AA零谷);
  // false=非闭合纯加法叠加。见erase_tex_ps.hlsl
  virtual void eraseTexPass(TexHandle dstRT, TexHandle srcTex, float opacity,
                            bool doErase = true) {
    (void)dstRT; (void)srcTex; (void)opacity;
  }
  // (#2852) 矢量反相挖孔: dst(premul RGBA)整体×(1-cov.r) — covTex=
  // polygonCoveragePass产物(R=解析AA覆盖, A恒1); 与eraseTexPass(src.a=
  // 边线承载RT的dab覆盖alpha)通道语义不同。premul整体缩放(含RGB)=挖孔区域
  // 完全透明, 与位图模式maskCombinePass(…,2)差集挖孔同语义。
  virtual void eraseCovTexPass(TexHandle dstRT, TexHandle covTex) {
    (void)dstRT; (void)covTex;
  }
  // ③ 蒙版并集pass: dst = max(dst, invert ? 1-src : src) — D3D11_BLEND_OP_MAX
  // 硬件混合实现, 幂等可重复调用累积并集(多选区合并, 无读写竞争)。
  // dst=单通道蒙版RT(或RGBA时仅写A通道, 选区.a约定); srcMask采样同①自动判定。
  // (#2740) mvp非空: dst像素NDC(y向上)经矩阵映射src采样uv(变换感知图层蒙版
  // 对齐画布空间, 语义同applyEraseClipPass的mvp); 映射出src范围[0,1]的像素
  // 不贡献并集(层外=0)。mvp空=按dst的uv直接采样(尺寸对齐1:1)。
  virtual void maskUnionPass(TexHandle dstRT, TexHandle srcMaskTex,
                             bool invert = false,
                             const Mat4* mvp = nullptr) {
    (void)dstRT; (void)srcMaskTex; (void)invert; (void)mvp;
  }
  // (#2849) 蒙版组合pass(矢量线框覆盖位图纯GPU化): mode 1=并集(dst=max(dst,
  // invert?1-src:src), 硬件MAX混合同maskUnionPass) 2=挖孔(dst*=(1-src), 硬件
  // 混合 SrcBlend=DEST_COLOR — 反相曲线从累积蒙版挖孔)。与maskUnionPass的
  // 区别: 无mvp(画布空间1:1对齐)且返回就绪状态(调用方下帧重试, 不静默丢曲线)。
  // src采样通道自动判定(单通道.r/RGBA.a); dst=单通道蒙版RT(或RGBA仅写A)。
  virtual bool maskCombinePass(TexHandle dstRT, TexHandle srcTex, int mode,
                               bool invert = false) {
    (void)dstRT; (void)srcTex; (void)mode; (void)invert;
    return false;
  }
  // ④ alpha提取pass: 提取src的alpha写入单通道dstRT(像素图层→蒙版转换)。
  // src(RGBA)与dst(createMaskTexture产物)尺寸须一致。
  virtual void alphaToMaskPass(TexHandle srcTex, TexHandle dstRT) {
    (void)srcTex; (void)dstRT;
  }

  // ⑤ (#2749) 调色范围合成pass: dst = lerp(base, filtered, mask强度)。
  // base=调色前基线(层空间), filtered=调光调色/滤镜/美颜管线结果(层空间),
  // base=INVALID_TEX 时裁剪预乘笔迹：透明底，选区按画布像素点采样。
  // mask=画布空间单通道蒙版RT(线框/蒙版图层并集; createMaskTexture产物或RGBA-A)。
  // mvp=dst(层像素)uv→画布uv采样矩阵(null=按dst uv直通采样, 画布对齐层时)。
  // dst必须与base/filtered为不同纹理(读写无竞争)。返回false=GPU不可用(已kick后台编译)。
  virtual bool adjustMaskBlendPass(TexHandle dstRT, TexHandle baseTex,
                                   TexHandle filteredTex, TexHandle maskTex,
                                   const Mat4* mvp = nullptr) {
    (void)dstRT; (void)baseTex; (void)filteredTex; (void)maskTex; (void)mvp;
    return false;
  }

  // ---- (#2741①) 洪水填充GPU pass (纯GPU化Wave3) ----
  // compute shader scanline span队列传播(容差匹配, CPU零逐像素)。
  // layerTex=层纹理(apply写入目标RT); 匹配采样/旧值读经内部srcCopy副本。
  // fill=填充色(0-255), channelMask同paintDabs; clipTex可空(A通道强度,
  // 与选区纹理同格式)。contig=false=全图匹配模式(无传播)。
  // outBBox[4]=实际填充包围盒(minX,minY,maxX,maxY, 像素; maxX<minX=空)。
  // 返回false=GPU不可用(shader未就绪已kick后台/资源失败/传播溢出上限) —
  // 调用方报错返回, 禁止CPU逐像素回退(红线)。
  virtual bool floodFillPass(TexHandle layerTex, int w, int h,
                             int sx, int sy, float tol, bool contig,
                             const uint8_t fill[4], int channelMask,
                             TexHandle clipTex, int outBBox[4]) {
    (void)layerTex; (void)w; (void)h; (void)sx; (void)sy; (void)tol;
    (void)contig; (void)fill; (void)channelMask; (void)clipTex; (void)outBBox;
    return false;
  }

  // ---- (#2741②) 文字字形GPU pass (纯GPU化Wave3) ----
  // 字形图集quads合成直写dstRT(blendOver公式, dst旧值取自srcTex采样,
  // channelMask特殊语义同paintDabs)。verts=每字形4顶点×5float
  // (px,py,图集uvx,uvy,0), triangle strip, brush族VS/IL复用(pos=层像素
  // 坐标, 1:1纹素对齐point采样)。atlasTex=字形alpha图集(A通道);
  // srcTex=层旧值副本(copyTexture); clipTex可空(层uv采样, A=强度)。
  virtual void textGlyphPass(TexHandle dstRT, TexHandle srcTex,
                             TexHandle atlasTex, TexHandle clipTex,
                             const float* verts, int quadCount,
                             int layerW, int layerH,
                             float cr, float cg, float cb, float ca,
                             int channelMask) {
    (void)dstRT; (void)srcTex; (void)atlasTex; (void)clipTex; (void)verts;
    (void)quadCount; (void)layerW; (void)layerH;
    (void)cr; (void)cg; (void)cb; (void)ca; (void)channelMask;
  }

  // ---- (#2741④) 多边形解析覆盖光栅化pass (纯GPU化Wave3) ----
  // 精确梯形面积闭式积分+绕组累积(与CPU版rasterizePolygonCoverage同数学,
  // #2531高质量alpha抗锯齿), 直写dstRT(RGBA8, R通道=coverage 0~1)。
  // (#3191) dstRT=R32F(createStagingTextureR32F产物)时走compute逐行精确
  // 光栅化(poly_coverage_cs.hlsl): O(bbox行×边数+bbox像素)替代旧逐像素PS
  // O(bbox像素×边数), 输出含fillRule resolve的最终coverage(vectorShadePass
  // 直读零resolve pass); RGBA8 dstRT保持旧PS逐像素路径(含W>3840超宽回退)。
  // edges=(px,py,qx,qy)×edgeCount, 经StructuredBuffer上传, 无边数上限;
  // bbox=多边形包围盒(RT像素坐标, scissor限制光栅区域)。
  // (#3040③) fillRule: 0=nonzero绕组数(默认, |winding|口径, 旧调用零变化),
  // 1=evenodd奇偶(缠绕数mod2, SVG子路径方向无关挖孔)。
  // 返回false=shader未就绪(已kick后台); dstRT内容未定义需调用方清零。
  // (#3092) xform: 6 floats (a,b,c,d,e,f) — 边端点在画布px域, PS积分前施加
  // x'=a*x+c*y+e, y'=b*x+d*y+f (动画仿射+区域映射复合矩阵, 纯GPU动画播放);
  // nullptr=边已RT像素坐标(旧调用零变化)。
  virtual bool polygonCoveragePass(TexHandle dstRT, int w, int h,
                                   const float* edges, int edgeCount,
                                   const int bbox[4], int fillRule = 0,
                                   const float* xform = nullptr) {
    (void)dstRT; (void)w; (void)h; (void)edges; (void)edgeCount; (void)bbox;
    (void)fillRule; (void)xform;
    return false;
  }

  // ---- (#2820/#13997) 矢量线框上色pass (纯GPU矢量渲染) ----
  // covTex=polygonCoveragePass产物(R=覆盖率, 解析AA), 按样式(纯色/线性/径向/
  // 角度渐变, 两端色各带alpha)premul over 累加写dstRT — 每条曲线一次调用,
  // 调用次序=遮盖次序。bbox=scissor限制区域(RT像素坐标, 含端点)。
  // (#3040①) SVG多stop扩展: nstops>=2时线性/径向走stop表插值(stopPos/
  // stopCol, spread折叠pad/reflect/repeat, 径向焦点fx,fy), 角度模式与
  // nstops<=1保持双端lerp旧口径(fcc自绘零回归)。
  // 返回false=shader未就绪(已kick后台编译)。
  struct VectorShadeParams {
    float col0[4];                      // 起始色 straight rgba 0~1
    float col1[4];                      // 终止色 straight rgba 0~1
    float gx0 = 0, gy0 = 0, gx1 = 0, gy1 = 0;  // 渐变控制点(RT像素坐标)
    float mode = 0;                     // 0=线性 1=径向 2=角度
    float hasGrad = 0;                  // 0=单色(col0) 1=渐变
    float opacity = 1;                  // 整体不透明度(图层opacity)
    int   spread = 0;                   // (#3040①) 0=pad 1=reflect 2=repeat(线性/径向)
    int   nstops = 0;                   // (#3040①) stop表长度(0/1=双端, 2..16)
    int   hasFocus = 0;                 // (#3040①) 径向焦点有效(fx,fy≠圆心)
    float fx = 0, fy = 0;               // (#3040①) 径向焦点(RT像素坐标)
    // (#3406) covTex子域映射(bbox级cov缓存): [0]=bbMinX,[1]=bbMinY(RT像素),
    // [2]=bbW,[3]=bbH(子域像素宽高); [2]/[3]<=0.5=全域哨兵(共享cov RT原口径)。
    // 渐变几何gx/gy/fx/fy仍为RT像素域(SV_POSITION) — 子域仅影响cov采样坐标。
    float covXf[4] = {0, 0, 0, 0};
    float stopPos[16] = {};             // (#3040①) stop偏移(升序)
    float stopCol[64] = {};             // (#3040①) stop色 straight rgba×16
  };
  virtual bool vectorShadePass(TexHandle dstRT, TexHandle covTex, int w, int h,
                               const VectorShadeParams& p, const int bbox[4]) {
    (void)dstRT; (void)covTex; (void)w; (void)h; (void)p; (void)bbox;
    return false;
  }

  // ---- (#3199) SVG feDisplacementMap 像素域位移pass (fur毛绒密度根修) ----
  // src(straight RGBA位图, 形状已光栅化)按 feTurbulence 噪声场逐像素位移重采样
  // 写dst(1:1同尺寸, 不透明替换): uv = p + scale·(noise(p·freq)-0.5)。噪声 =
  // value noise fBm(shader与CPU几何兜底furValueNoise2逐位同式同seed); 坐标 =
  // filter userSpace — (#3204) SMIL transform改变引用元素user space=噪声场随组
  // 旋转/缩放(directive: 精确还原svg动画数据本身含义), 调用方传动画仿射的逆
  // (画布px域): u = invA·(p/ss + origin) + invT, q = u·freq。
  struct SvgDisplaceParams {
    float freqOverSs = 0.f;             // baseFrequency/ss(RT像素域噪声频率)
    float amp = 0.f;                    // scale×ss(RT像素域位移振幅)
    float seed = 0.f;                   // feTurbulence seed
    int octaves = 2;                    // numOctaves(1..5)
    float noiseBiasX = 0.f, noiseBiasY = 0.f;  // 恒等仿射: origin×freq(userSpace窗口偏置)
    // (#3204) 动画仿射逆 2x2+平移(画布px域; 无动画=恒等零平移):
    float invA0 = 1.f, invA1 = 0.f, invA2 = 0.f, invA3 = 1.f;
    float invBiasX = 0.f, invBiasY = 0.f;      // (A·origin+t)×freq 预折算
  };
  // bbox: (#3204) scissor限域(RT像素; nullptr=全槽) — fur位移只在形状bbox+pad
  // 内可见, 限域省全槽pass开销。返回false=shader未就绪(已kick后台编译, 调用方
  // 当帧走几何域兜底)。
  virtual bool svgDisplacePass(TexHandle srcTex, TexHandle dstTex,
                               int w, int h, const SvgDisplaceParams& p,
                               const int bbox[4] = nullptr) {
    (void)srcTex; (void)dstTex; (void)w; (void)h; (void)p; (void)bbox;
    return false;
  }

  // ---- (#2741④) 通用滤镜pass (纯GPU化Wave3) ----
  // 替代已删的CPU逐像素滤镜(editor_rpc filter端点/看图模式兼容路径):
  // mode 0=invert 1=grayscale 2=sepia 3=emboss 4=edgeDetect 5=motionBlur
  // (p0=radius, p1=angleDeg 仅mode5用)。srcTex=层旧值副本(straight),
  // clipTex=选区可空(A=强度, 层uv采样)。输出=filtered×sel+dst×(1-sel)
  // 直写dstRT(四通道mix, 与旧CPU applyToSelection/convolve语义一致)。
  virtual void filterMiscPass(TexHandle dstRT, TexHandle srcTex,
                              TexHandle clipTex, int w, int h, int mode,
                              float p0, float p1) {
    (void)dstRT; (void)srcTex; (void)clipTex; (void)w; (void)h;
    (void)mode; (void)p0; (void)p1;
  }

  // ---- GPU 美颜 (多pass: bilateral smooth + color adjust) ----
  // 美颜bilateral磨皮pass: 边缘保持平滑
  virtual void applyBeautySmooth(TexHandle srcTex, TexHandle dstTex,
                                  int w, int h, float strength) = 0;
  // 美颜调色pass: 美白/红润/锐化/亮眼 (在磨皮后应用)
  virtual void applyBeautyAdjust(TexHandle srcTex, TexHandle dstTex,
                                  int w, int h, const BeautyParams& params) = 0;

  // ---- ImGui 集成 ----
  virtual void imguiNewFrame() = 0;
  virtual void imguiRenderDrawData() = 0;
};

// 工厂函数
Backend *createBackend();
void destroyBackend(Backend *backend);

/// 预编译 image VS/PS（内部用）
int precompileBuiltinShaders();
/// render 组热重载 — 释放后端全部shader对象并立即重建主管线
void dx11ReloadRenderShaders();

// ---- 全局后端实例 ----
// 由 main 创建，各渲染消费者共享。抽象指针，不绑定任何具体后端。
extern Backend *g_backend;

// GL后端模式下 shader 热重载桥接 (render_backend_opengl.cpp 实现;
// main.cpp GL 模式回调中使用, 避免 main.cpp 直接依赖具体后端类型)
void glBackendReloadShadersForHotReload();
// 粒子系统 program 热重载桥接 (main.cpp GL 模式; 粒子系统已持 context)
void glParticlesReloadForHotReload();

} // namespace render

/// 预编译 image + overlay HLSL → 磁盘 shader cache（无需 D3D 设备）。返回成功数。
/// coreOnly=true 只编核心 7 条(内置2+overlay3+cursor2) — 核心子集
/// (gen =core 调试用): hold/镜像3条与照片编辑器7条为运行期惰性集
/// (#2126/#2235 后台编译链兜底), 首次使用时现编(内容寻址缓存)。
int dx11PrecompileRenderShaders(bool coreOnly = false);
