#pragma once
// ============================================================================
// fcp_anim_player.h — FCP 动画播放器 (看图模式 GPU 纹理更新)
//
// 加载 fcp 动画文件 (mimetype=image/x-fcp + fcc_anim=1):
//   - 帧序列 = 图层顺序(bottom-up)中的动画帧图层(isAnimationFrame)
//   - 非动画帧图层不参与播放
//   - 帧时长 = 图层 fcc_frame_dur; 帧插值 = fcc_frame_interp (0=none 1=linear 2=fade)
//
// 帧插值:
//   none  : 帧时间到直接切换
//   linear: 与下一帧像素线性混合 (crossfade的全色线性)
//   fade  : 与下一帧 alpha 淡入混合
//
// 接口与 WebpPlayer/GifPlayer 一致 (loadAsync/isLoading/update/getFrameRGBA...)
// 另有 loadFromSources: 编辑器预览模式从内存图层直接构建帧序列(不落盘)
// ============================================================================
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "fcp_format.h"   // 帧级元数据条目(FcpMetadataItem)

class FcpAnimPlayer {
public:
    FcpAnimPlayer();
    ~FcpAnimPlayer();

    /// 异步加载 (后台线程预解码所有帧, 主线程零阻塞)
    bool loadAsync(const std::string& path);
    /// 是否仍在后台加载中
    bool isLoading() const;

    bool load(const std::string& path);
    /// 内部加载实现（不调 unload，由 load/loadAsync 负责前置清理;
    /// 后台线程使用, 避免load→unload等待自身future死锁）
    bool loadImpl(const std::string& path);
    void unload();

    /// 快速检查: fcp文件且为动画模式 (读stack.xml, 不解码像素)
    static bool isAnimatedFile(const std::string& path);
    /// (#3075 问题1) 动画类型: 0=非动画 1=位图帧动画(本播放器像素 lerp 路径)
    /// 2=矢量帧动画(全部动画帧层=SVG旁路矢量曲线; 看图走 overlay 矢量求值
    /// 渲染=attachVectorFrameAnimTracks 轨道, 不经本播放器)
    static int animKindFile(const std::string& path);
    /// 位图帧动画判定(#3075): 走本播放器的充要条件(kind==1)
    static bool isBitmapFrameAnimFile(const std::string& path);

    bool isLoaded() const;
    bool isAnimated() const;
    int getFrameCount() const;
    /// 渐进加载: 首帧已就绪(可显示)但后台仍在补解剩余帧
    bool isProgressiveLoading() const;
    /// 渐进结果应用(主线程每帧调用; 全帧就绪时替换帧序列+写缓存)
    void pollProgressive();

    /// 推进动画; 返回true=当前帧变化(需重传纹理)
    bool update(double dtSeconds);
    /// 重置到第一帧
    void reset();
    /// 从指定帧序开始播放 (0基; 用于预览模式从选中帧起播)
    void startFromFrame(int frameIdx);

    // ------------------------------------------------------------------
    // 播放控制(视频面板接管动画+内嵌音频)
    // ------------------------------------------------------------------
    /// 暂停/恢复 (update不推进时间; 面板/空格键调用)
    void setPaused(bool p);
    bool isPaused() const;
    /// 倍速 (update时间按倍率推进; 面板倍率选择)
    void setSpeed(double s);
    double getSpeed() const;
    /// 循环开关 (关=播到时间轴末尾暂停)
    void setLoop(bool on);
    bool isLooped() const;
    /// 时间轴总时长(秒; subset非空时为子集时长)
    double duration() const;
    /// 当前播放头位置(秒, 时间轴内取模)
    double position() const;
    /// 绝对时间定位(秒; 触发目标帧元数据: 音频换曲+歌词更新)
    void seek(double tSeconds);
    /// 相对当前帧步进(dir=±1; 帧边界对齐)
    void stepFrame(int dir);
    /// 当前显示帧序(主循环帧跟踪, 面板seek/stepFrame暂停态触发纹理重传)
    int currentFrame() const;

    const uint8_t* getFrameRGBA() const;
    int getWidth() const;   // 画布宽
    int getHeight() const;  // 画布高

    // ------------------------------------------------------------------
    // 帧级元数据(播放到该帧时audio播/text歌词)
    // ------------------------------------------------------------------
    /// 取走待播放的帧音频条目(update在帧切换时置入; 主循环消费后clear)
    /// 返回true=有条目待播(outAudio填充条目副本)
    bool takeFrameAudio(fcp::FcpMetadataItem& outAudio);
    /// 当前歌词文本(帧text条目, 保持到下一帧文本代替; 空=无歌词)
    /// 主循环每帧读取用于渲染
    std::string frameLyrics() const;
    /// 是否存在帧级元数据(音频或文本) — 无则主循环跳过消费逻辑
    bool hasFrameMetadata() const;
    /// 预览模式从编辑器图层直接注入帧元数据(loadFromSources配套)
    void setFrameMetas(std::vector<std::vector<fcp::FcpMetadataItem>> metas);

    /// 仅播放指定帧子集 (空=全部帧; 预览模式多选只播选中帧)
    void setPlaySubset(const std::vector<int>& frameIndices);

    /// (#3067 F5) 有限循环次数: n<=0或-1=无限(默认); n>0=播满n轮后自动暂停
    /// 并回到基态(帧0) — 与SMIL fill=remove(播完动画效果移除回底层值)及编辑
    /// 装载链口径一致。fcc文件加载时自动取首帧层frameRepeat, 预览模式由调用方注入。
    void setRepeatCount(int n);

    // ------------------------------------------------------------------
    // 内存帧源 (编辑器预览模式): 背景层 + 动画帧层, 避免落盘往返
    // ------------------------------------------------------------------
    struct MemLayer {
        const uint8_t* rgba = nullptr; // 画布大小 RGBA
        double durationSec = 0.1;      // 本帧时长
        int interp = 0;                // 与下一帧插值
        float spline[4] = { 0.f, 0.f, 1.f, 1.f };   // (#3067 F5) 样条keySplines(interp==3)
    };
    /// bg = 非动画帧可见图层合成(画布大小); frames = 动画帧层(画布大小)
    /// 帧画面 = bg + 帧 over; 拷贝像素, 调用后源缓冲可释放
    bool loadFromSources(const uint8_t* bg, int canvasW, int canvasH,
                         const std::vector<MemLayer>& frames);

private:
    struct Impl;
    struct ImplDeleter { void operator()(Impl* p); };
    std::unique_ptr<Impl, ImplDeleter> m_impl;
};

