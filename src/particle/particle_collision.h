#pragma once
// ============================================================================
// particle_collision.h — GPU碰撞检测系统
//
// 三层碰撞检测:
//   1. 窗口边界: CPU通过 GetWindowRect 获取窗口位置/大小 → 传入GPU uniform
//   2. 背景像素边界: GPU读取已渲染FBO的alpha通道作为碰撞纹理
//      → compute shader采样alpha判断粒子是否碰到图像区域
//      (类似像素分析识别线框的机制)
//   3. 地面+边界框: 基础碰撞平面
//
// 工作流程:
//   每帧:
//     CPU: GetWindowRect → 更新windowBounds uniform
//     CPU: 将FBO颜色纹理绑定到compute shader (作为sampler)
//     GPU: physics CS采样碰撞纹理, alpha>阈值=碰撞
//     GPU: 碰撞响应: 反弹+能量损失+滑动
// ============================================================================
#include "particle_system.h"
#include <cstdint>

namespace particles {

// ============================================================================
// 碰撞纹理管理
// ============================================================================
class CollisionSystem {
public:
    CollisionSystem() = default;
    ~CollisionSystem();

    // 初始化 (需要GL上下文)
    bool init(int fboW, int fboH);
    void shutdown();

    // 每帧调用: 从当前FBO拷贝alpha通道到碰撞纹理
    // 在图像渲染完成后、粒子物理步进前调用
    void captureFromFBO(uint32_t fbo, int fboW, int fboH);

    // 设置窗口边界 (CPU端调用 GetWindowRect 后传入)
    void setWindowBounds(int winX, int winY, int winW, int winH) {
        winX_ = winX; winY_ = winY; winW_ = winW; winH_ = winH;
    }

    // 获取碰撞纹理句柄 (供compute shader绑定)
    uint32_t getCollisionTexture() const { return collisionTex_; }
    uint32_t getCollisionTextureUnit() const { return 4; } // t4 slot

    // 碰撞参数
    float alphaThreshold = 0.1f;  // alpha > 此值=实体
    float bounceFactor = 0.3f;    // 碰撞反弹系数
    float frictionFactor = 0.7f;  // 碰撞后切向摩擦

    bool isReady() const { return collisionTex_ != 0; }

private:
    uint32_t collisionTex_ = 0; // GL_R8 纹理, 存储alpha碰撞图
    int texW_ = 0, texH_ = 0;

    // 窗口边界 (屏幕坐标)
    int winX_ = 0, winY_ = 0, winW_ = 1920, winH_ = 1080;
};

// 全局碰撞系统
extern CollisionSystem* g_collisionSystem;

bool initCollisionSystem(int fboW, int fboH);
void shutdownCollisionSystem();

} // namespace particles
