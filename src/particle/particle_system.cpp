// ============================================================================
// particle_system.cpp — 粒子系统公共代码 + 默认参数
// ============================================================================
#include "particle_system.h"

namespace particles {

// 全局实例
ParticleSystem* g_particleSystem = nullptr;

bool initParticleSystem(int maxParticles) {
    if (g_particleSystem) return true;
    g_particleSystem = new ParticleSystem();
    if (!g_particleSystem->init(maxParticles)) {
        delete g_particleSystem;
        g_particleSystem = nullptr;
        return false;
    }
    return true;
}

void shutdownParticleSystem() {
    if (g_particleSystem) {
        g_particleSystem->shutdown();
        delete g_particleSystem;
        g_particleSystem = nullptr;
    }
}

// ============================================================================
// 默认物理参数 (每种粒子类型)
// ============================================================================
TypeParams getDefaultParams(ParticleType type) {
    // 速度参数使用像素空间(与compute shader中gravity等一致)
    TypeParams p;
    switch (type) {
        case ParticleType::Leaf:
            p.gravity = 2.0f;       // 缓慢下落(仅用于speedBase参考)
            p.drag = 1.5f;
            p.windFactor = 2.5f;
            p.sizeBase = 35.0f;
            p.sizeVariance = 12.0f;
            p.lifeBase = 12.0f;
            p.lifeVariance = 5.0f;
            p.speedBase = 15.0f;     // px/s 轻微初始速度
            p.speedVariance = 10.0f;
            p.rotationSpeed = 2.0f;
            p.turbulenceFactor = 1.5f;
            p.textureIndex = 0; // TEX_LEAF1 (emit shader随机+0~5)
            break;
        case ParticleType::Petal:
            p.gravity = 1.5f;
            p.drag = 2.0f;
            p.windFactor = 3.0f;
            p.sizeBase = 28.0f;
            p.sizeVariance = 10.0f;
            p.lifeBase = 15.0f;
            p.lifeVariance = 5.0f;
            p.speedBase = 8.0f;
            p.speedVariance = 5.0f;
            p.rotationSpeed = 3.0f;
            p.turbulenceFactor = 2.0f;
            p.textureIndex = 6; // TEX_PETAL1 (emit shader随机+0~5)
            break;
        case ParticleType::Dandelion:
            p.gravity = 0.5f;
            p.drag = 3.0f;
            p.windFactor = 5.0f;
            p.sizeBase = 18.0f;
            p.sizeVariance = 6.0f;
            p.lifeBase = 20.0f;
            p.lifeVariance = 10.0f;
            p.speedBase = 3.0f;
            p.speedVariance = 2.0f;
            p.rotationSpeed = 1.0f;
            p.turbulenceFactor = 3.0f;
            p.textureIndex = 20; // TEX_DANDELION
            break;
        case ParticleType::Paper:
            p.gravity = 3.0f;
            p.drag = 1.0f;
            p.windFactor = 2.0f;
            p.sizeBase = 40.0f;
            p.sizeVariance = 15.0f;
            p.lifeBase = 10.0f;
            p.lifeVariance = 3.0f;
            p.speedBase = 30.0f;
            p.speedVariance = 15.0f;
            p.rotationSpeed = 4.0f;
            p.turbulenceFactor = 1.0f;
            p.textureIndex = 12; // TEX_PAPER1 (emit shader随机+0~5)
            break;
        case ParticleType::Spark:
            p.gravity = 5.0f;
            p.drag = 0.3f;
            p.windFactor = 0.5f;
            p.sizeBase = 4.0f;
            p.sizeVariance = 2.0f;
            p.lifeBase = 2.0f;
            p.lifeVariance = 1.0f;
            p.speedBase = 150.0f;     // px/s 高速飞溅
            p.speedVariance = 80.0f;
            p.glowIntensity = 1.0f;
            p.buoyancy = -1.0f;
            p.textureIndex = 25; // TEX_SPARK
            break;
        case ParticleType::Firefly:
            p.gravity = 0.0f;
            p.drag = 0.5f;
            p.windFactor = 0.3f;
            p.sizeBase = 6.0f;
            p.sizeVariance = 2.0f;
            p.lifeBase = 30.0f;
            p.lifeVariance = 10.0f;
            p.speedBase = 15.0f;
            p.speedVariance = 10.0f;
            p.rotationSpeed = 0.0f;
            p.glowIntensity = 1.0f;
            p.turbulenceFactor = 2.0f;
            p.textureIndex = 25; // TEX_SPARK (Firefly uses spark texture)
            break;
        case ParticleType::Snow:
            p.gravity = 1.0f;
            p.drag = 0.8f;
            p.windFactor = 1.5f;
            p.sizeBase = 16.0f;
            p.sizeVariance = 8.0f;
            p.lifeBase = 15.0f;
            p.lifeVariance = 5.0f;
            p.speedBase = 10.0f;
            p.speedVariance = 5.0f;
            p.rotationSpeed = 1.0f;
            p.turbulenceFactor = 1.2f;
            p.textureIndex = 19; // TEX_SNOWFLAKE
            break;
        case ParticleType::Rain:
            p.gravity = 15.0f;
            p.drag = 0.1f;
            p.windFactor = 0.5f;
            p.sizeBase = 2.0f;
            p.sizeVariance = 1.0f;
            p.lifeBase = 3.0f;
            p.lifeVariance = 1.0f;
            p.speedBase = 80.0f;     // px/s 快速下落
            p.speedVariance = 30.0f;
            p.rotationSpeed = 0.0f;
            p.turbulenceFactor = 0.2f;
            p.textureIndex = 21; // TEX_RAIN
            break;
        case ParticleType::Hail:
            p.gravity = 20.0f;
            p.drag = 0.2f;
            p.windFactor = 0.3f;
            p.sizeBase = 8.0f;
            p.sizeVariance = 3.0f;
            p.lifeBase = 4.0f;
            p.lifeVariance = 1.0f;
            p.speedBase = 80.0f;
            p.speedVariance = 40.0f;
            p.bounceFactor = 0.5f;
            p.textureIndex = 23; // TEX_ICE (Hail uses ice texture)
            break;
        case ParticleType::Lightning:
            p.gravity = 0.0f;
            p.drag = 0.0f;
            p.windFactor = 0.0f;
            p.sizeBase = 30.0f;
            p.sizeVariance = 10.0f;
            p.lifeBase = 0.3f;
            p.lifeVariance = 0.1f;
            p.speedBase = 0.0f;
            p.rotationSpeed = 0.0f;
            p.glowIntensity = 2.0f;
            p.textureIndex = 22; // TEX_LIGHTNING
            break;
        case ParticleType::Fire:
            p.gravity = -3.0f;
            p.drag = 1.0f;
            p.windFactor = 1.0f;
            p.sizeBase = 15.0f;
            p.sizeVariance = 8.0f;
            p.lifeBase = 2.0f;
            p.lifeVariance = 1.0f;
            p.speedBase = 40.0f;     // px/s 上升
            p.speedVariance = 20.0f;
            p.buoyancy = 3.0f;
            p.rotationSpeed = 5.0f;
            p.turbulenceFactor = 2.5f;
            p.glowIntensity = 0.8f;
            p.textureIndex = 18; // TEX_FIRE
            break;
        case ParticleType::Steam:
            p.gravity = -1.0f;
            p.drag = 2.0f;
            p.windFactor = 1.5f;
            p.sizeBase = 30.0f;
            p.sizeVariance = 10.0f;
            p.lifeBase = 5.0f;
            p.lifeVariance = 2.0f;
            p.speedBase = 20.0f;
            p.speedVariance = 10.0f;
            p.buoyancy = 2.0f;
            p.rotationSpeed = 0.5f;
            p.turbulenceFactor = 2.0f;
            p.textureIndex = 24; // TEX_STEAM
            break;
        case ParticleType::Smoke:
            p.gravity = -0.5f;
            p.drag = 1.5f;
            p.windFactor = 2.0f;
            p.sizeBase = 25.0f;
            p.sizeVariance = 10.0f;
            p.lifeBase = 8.0f;
            p.lifeVariance = 3.0f;
            p.speedBase = 15.0f;
            p.speedVariance = 8.0f;
            p.buoyancy = 1.5f;
            p.rotationSpeed = 0.3f;
            p.turbulenceFactor = 1.5f;
            p.textureIndex = 26; // TEX_SMOKE
            break;
        case ParticleType::Firework:
            p.gravity = 5.0f;
            p.drag = 0.3f;
            p.windFactor = 0.5f;
            p.sizeBase = 5.0f;
            p.sizeVariance = 3.0f;
            p.lifeBase = 3.0f;
            p.lifeVariance = 1.0f;
            p.speedBase = 250.0f;    // px/s 爆炸初速
            p.speedVariance = 100.0f;
            p.glowIntensity = 1.5f;
            p.rotationSpeed = 0.0f;
            p.textureIndex = 25; // TEX_SPARK (Firework uses spark texture)
            break;
        default:
            break;
    }
    return p;
}

} // namespace particles
