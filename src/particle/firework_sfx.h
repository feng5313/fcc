#pragma once
// 烟花音效: vfs 读 res/sounds/firework/*.mp3, 首次播放前异步解码 PCM
namespace particles {

// 仅触发异步初始化, 立即返回
bool initFireworkSfx();
void shutdownFireworkSfx();

// 首次需要时踢异步初始化 (可重复调用)
void fireworkSfxEnsureAsync();

// 面板总音量 (0~1), 乘到各 clip 相对音量上
void fireworkSfxSetMasterVolume(float volume);
float fireworkSfxGetMasterVolume();

// 播放(#2077: 经audio域空间化, 声像/衰减随(x,y)声源位置; 粒子世界系)
void fireworkSfxPlayMortar(float volume = 1.0f, float x = 0.0f, float y = 0.0f);
void fireworkSfxPlayLightBoom(float volume = 1.0f, float x = 0.0f, float y = 0.0f);
void fireworkSfxPlayHeavyBoom(float volume = 1.0f, float x = 0.0f, float y = 0.0f);
void fireworkSfxPlayCrackle(float volume = 0.12f, float x = 0.0f, float y = 0.0f);

void fireworkSfxConsumeEvents(unsigned mortar, unsigned lightBoom,
                              unsigned heavyBoom, unsigned crackle,
                              float x = 0.0f, float y = 0.0f);

} // namespace particles
