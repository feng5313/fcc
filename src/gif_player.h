#pragma once
// ============================================================================
// gif_player.h — 基于 AnimatedGIF (bitbank2) 的 GIF 动画播放器
//
// 功能：
//   - 从文件加载 GIF，预解码所有帧到内存
//   - 支持异步加载（后台线程预解码，主线程零阻塞）
//   - 按帧延迟自动推进
//   - 提供 RGBA 帧数据供主线程上传 GPU 纹理
// ============================================================================
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class GifPlayer {
public:
    GifPlayer();
    ~GifPlayer();

    /// 异步加载 GIF（启动后台线程预解码）
    /// 立即返回，通过 isLoaded() 轮询完成状态
    bool loadAsync(const std::string& path);

    /// 同步加载（阻塞，仅在特殊场景使用）
    bool load(const std::string& path);

    /// 内部加载实现（不调 unload，由 load/loadAsync 负责）
    bool loadImpl(const std::string& path);

    void unload();

    /// #1550 非阻塞取消：在飞异步加载→置中止标志(工作线程在下一检查点退出,
    /// 毫秒级)立即返回, 绝不 future.wait() 卡主线程; 已加载→等同 unload。
    /// 切换离开动画时用; 状态清理由工作线程退出时/下次 loadAsync 完成。
    void abortLoad();

    /// 是否正在加载中
    bool isLoading() const;

    /// 每帧调用：根据时间推进动画
    bool update(double dtSeconds);

    // ------------------------------------------------------------------
    // #7422: 播放控制(看图模式视频面板接管)
    // ------------------------------------------------------------------
    void setPaused(bool p);
    bool isPaused() const;
    void setSpeed(double s);          // 0.25~4.0
    double getSpeed() const;
    void setLoop(bool on);            // false=播到末帧暂停
    bool isLooped() const;
    double duration() const;          // 总时长(秒)
    double position() const;          // 当前位置(秒)
    void seek(double tSeconds);       // 定位(秒)
    void stepFrame(int dir);          // ±1帧(帧边界对齐)
    int currentFrame() const;         // 当前帧序(0基)
    int totalFrames() const;          // 总帧数

    const uint8_t* getFrameRGBA() const;
    int getWidth() const;
    int getHeight() const;
    bool isAnimated() const;
    bool isLoaded() const;
    void reset();

    /// 获取所有帧的 RGBA 数据指针（用于格式转换）
    /// 返回帧数；outFrames 填充每帧指针，outDelays 填充每帧延迟(ms)
    /// 指针在 unload 前有效
    int getAllFrames(std::vector<const uint8_t*>& outFrames,
                     std::vector<int>& outDelays) const;

    struct Impl;
private:
    std::unique_ptr<Impl> m_impl;
};
