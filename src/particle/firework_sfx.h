#pragma once
// 烟花音效: 内嵌 MP3 (res/sounds/firework/*.mp3 → build/firework_mp3.h)
// 首次播放前异步解码为 PCM + XAudio2; 禁启动同步/禁内嵌 PCM
namespace particles {

// 兼容旧调用: 仅触发异步初始化, 立即返回
bool initFireworkSfx();
void shutdownFireworkSfx();

// 首次需要时踢异步初始化 (可重复调用)
void fireworkSfxEnsureAsync();

// 面板总音量 (0~1), 乘到各 clip 相对音量上
void fireworkSfxSetMasterVolume(float volume);
float fireworkSfxGetMasterVolume();

void fireworkSfxPlayMortar(float volume = 1.0f);
void fireworkSfxPlayLightBoom(float volume = 1.0f);
void fireworkSfxPlayHeavyBoom(float volume = 1.0f);
void fireworkSfxPlayCrackle(float volume = 0.12f);

void fireworkSfxConsumeEvents(unsigned mortar, unsigned lightBoom,
                              unsigned heavyBoom, unsigned crackle);

} // namespace particles
