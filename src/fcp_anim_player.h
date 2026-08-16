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

    bool isLoaded() const;
    bool isAnimated() const;
    int getFrameCount() const;
    /// 渐进加载(#7272): 首帧已就绪(可显示)但后台仍在补解剩余帧
    bool isProgressiveLoading() const;
    /// 渐进结果应用(主线程每帧调用; 全帧就绪时替换帧序列+写缓存)
    void pollProgressive();

    /// 推进动画; 返回true=当前帧变化(需重传纹理)
    bool update(double dtSeconds);
    /// 重置到第一帧
    void reset();
    /// 从指定帧序开始播放 (0基; 用于预览模式从选中帧起播)
    void startFromFrame(int frameIdx);

    const uint8_t* getFrameRGBA() const;
    int getWidth() const;   // 画布宽
    int getHeight() const;  // 画布高

    /// 仅播放指定帧子集 (空=全部帧; 预览模式多选只播选中帧)
    void setPlaySubset(const std::vector<int>& frameIndices);

    // ------------------------------------------------------------------
    // 内存帧源 (编辑器预览模式): 背景层 + 动画帧层, 避免落盘往返
    // ------------------------------------------------------------------
    struct MemLayer {
        const uint8_t* rgba = nullptr; // 画布大小 RGBA
        double durationSec = 0.1;      // 本帧时长
        int interp = 0;                // 与下一帧插值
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

