#pragma once
// ============================================================================
// fcc MPV Plugin API — C interface for video playback
// Plugin DLL (fcc_mpv_plugin.dll) implements these functions.
// Main app loads them via LoadLibrary + GetProcAddress.
// ============================================================================
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Opaque handle = pointer to internal VideoPlayer instance
typedef struct VideoPluginHandle VideoPluginHandle;

// ---- Lifecycle ----
// Multiple VideoPluginHandle instances may coexist. Only the "active" handle
// is used by cover/lyrics host hooks; load_file / vp_activate select it.
VideoPluginHandle* vp_create();
void vp_activate(VideoPluginHandle* handle);
void vp_destroy(VideoPluginHandle* handle);

// Initialize mpv + render context (call once after create, GL context must be current for OpenGL mode)
bool vp_init(VideoPluginHandle* handle, bool useDx11);
void vp_shutdown(VideoPluginHandle* handle);

// ---- File operations ----
bool vp_load_file(VideoPluginHandle* handle, const char* path, double startTime, bool startPaused);
// 仅当预读槽 Ready 时晋升；绝不在调用线程做 cold load（供 UI/导航用）
bool vp_try_promote(VideoPluginHandle* handle, const char* path, double startTime, bool startPaused);
// Prefetch next/prev media on standby instances (async). Pool is hard-capped;
// each slot only demuxes a small window around the resume/playhead position.
void vp_prefetch(VideoPluginHandle* handle, const char* path, double startTime);
// Drop pending queue entries only (keeps in-flight Loading / Ready slots).
// Used when re-focusing on ±1 neighbors after navigate.
void vp_prefetch_clear(VideoPluginHandle* handle);
// 释放仍打开 path 的预读/播放实例（删除文件前必须调用，否则句柄未放干净易崩）
void vp_release_path(VideoPluginHandle* handle, const char* path);

// Refresh neighbor prefetch focus after a current-video change.
// Atomically:
//   1. Drops all pending prefetch queue entries.
//   2. Records `keepPaths` as the new "current focus set" (typically
//      {current, current±1}). Any in-flight Loading slot whose path is NOT
//      in this set is marked stale via loadId bump, so the worker's
//      in-progress loadFile will be discarded (slot returned to Idle)
//      instead of being promoted to Ready. This prevents a distant
//      prefetch started before a filmstrip jump from blocking the ±1
//      neighbors of the new current file from loading in time.
//      Slots that are Ready, or Loading a still-relevant path, are
//      preserved.
//   keepPaths may be NULL (treated as empty set).
void vp_prefetch_focus(VideoPluginHandle* handle,
                       const char* const* keepPaths, int keepCount);

// (#2608) 查询：池内是否有 Loading 槽正在装载 path（含挂起未提交）。
// 供宿主在预读在途时延长耐心——避免冷加载与预读双核并发装载同一文件
// （双开 wasapi 在慢音频机上互相拖垮播放时钟）。
bool vp_is_prefetching(VideoPluginHandle* handle, const char* path);

// ---- Rendering ----
// Render to OpenGL FBO (returns true if a new frame was rendered)
bool vp_render_to_fbo(VideoPluginHandle* handle, unsigned int fbo, int w, int h);
// Render to software pixel buffer (DX11 mode)
bool vp_render_to_sw(VideoPluginHandle* handle, uint8_t* outPixels, int w, int h);
/// 零拷贝: 获取渲染线程槽位像素指针(主线程持锁期间渲染线程避让)。
bool vp_acquire_new_sw(VideoPluginHandle* handle, const uint8_t** outPixels, int* outW, int* outH);
void vp_release_sw(VideoPluginHandle* handle);
// Peek/copy latest ready SW frame (works while paused; ignores "unconsumed" flag).
// outPixels==nullptr: only fills *outW/*outH. Otherwise requires matching size.
bool vp_copy_latest_sw(VideoPluginHandle* handle, uint8_t* outPixels, int* outW, int* outH);
bool vp_gpu_path_active(VideoPluginHandle* handle);
bool vp_acquire_gpu_frame(VideoPluginHandle* handle, void** outD3dTex, int* outW, int* outH);
void vp_release_gpu_frame(VideoPluginHandle* handle);
// (#2654) 新帧发布唤醒事件句柄(auto-reset Windows HANDLE; 未初始化/非Windows=NULL)。
// 主循环节流等待它 —— 解码帧到达即醒，满帧率根修。
void* vp_frame_event(VideoPluginHandle* handle);
// (#2654) 是否有已发布未被消费的帧(与 acquire_* 版本门同语义) — 主循环"有货即渲染"。
bool vp_has_new_frame(VideoPluginHandle* handle);

// ---- State queries ----
bool vp_is_ready(VideoPluginHandle* handle);
bool vp_has_video(VideoPluginHandle* handle);
bool vp_has_audio(VideoPluginHandle* handle);
bool vp_first_frame_ready(VideoPluginHandle* handle);
bool vp_file_changed(VideoPluginHandle* handle);
int  vp_frame_w(VideoPluginHandle* handle);
int  vp_frame_h(VideoPluginHandle* handle);
// mpv estimated-vf-fps — 视频实际渲染帧率估计（0=尚无估计）
double vp_estimated_vf_fps(VideoPluginHandle* handle);
// (#2665) wid嵌入模式状态 — 宿主按插件上报尺寸自更新视频显示矩形
bool vp_wid_embed(VideoPluginHandle* handle);
// (#2665无缝切换) wid呈现接管 = 嵌入且装载完成 — 宿主呈现链交接据此门控
bool vp_wid_ready(VideoPluginHandle* handle);
// (#2665 P1b) wid旋转/翻转直通(GPU着色器零帧率代价, 支持任意角; 非wid模式no-op)
void vp_set_transform(VideoPluginHandle* handle, double deg, bool flipH);
// (#2665根修) wid视频窗跟随 — 主线程每帧Present后调用(插件内矩形去抖+层序维护);
// 非wid/老DLL no-op。旧版由插件泵线程调用=跨线程序列化(拖动掉3Hz)已废弃。
void vp_wid_sync(VideoPluginHandle* handle);
// (#2665风主令) 硬件直通开关(进程级默认, 无handle) — 宿主config下发;
// 下次 video init(initBegin)据此裁定是否wid嵌入。切换后需重载播放实例生效。
void vp_set_direct_default(bool on);
// (#2665根修) 直通切换=重建播放器走首航路径 — 运行时libmpv↔gpu切换已被帧序列
// 证实输出链中毒(只出首帧后冻结), 主线程shutdown+init+保位置重载(1-2s)。
void vp_rebuild_player(VideoPluginHandle* handle, bool on);
// 内容帧率(#2654): container-fps优先(稳定不含掉帧), 容器未知/异常值时
// 回落estimated-vf-fps。主循环mediaMode节流封顶取值源 — 解码抖动期
// 显示帧率不被锁到解码低谷。
double vp_content_fps(VideoPluginHandle* handle);

// ---- Controls ----
void vp_set_volume(VideoPluginHandle* handle, int vol);
int  vp_volume(VideoPluginHandle* handle);
void vp_seek(VideoPluginHandle* handle, double seconds);
void vp_seek_relative(VideoPluginHandle* handle, double delta);
void vp_set_speed(VideoPluginHandle* handle, double speed);
double vp_speed(VideoPluginHandle* handle);
void vp_toggle_pause(VideoPluginHandle* handle);
void vp_set_paused(VideoPluginHandle* handle, bool paused);
bool vp_is_paused(VideoPluginHandle* handle);
double vp_duration(VideoPluginHandle* handle);
double vp_position(VideoPluginHandle* handle);
void vp_set_loop(VideoPluginHandle* handle, bool loop);
bool vp_loop(VideoPluginHandle* handle);
bool vp_eof_reached(VideoPluginHandle* handle);
// Stop playback and release the open file handle (mpv "stop").
void vp_stop(VideoPluginHandle* handle);

// ---- Track list ----
int  vp_track_count(VideoPluginHandle* handle);
bool vp_track_info(VideoPluginHandle* handle, int idx,
                   char* type, int type_sz, int* id,
                   char* title, int title_sz, char* lang, int lang_sz, bool* selected);
void vp_set_sid(VideoPluginHandle* handle, int id);
int  vp_get_sid(VideoPluginHandle* handle);
void vp_set_aid(VideoPluginHandle* handle, int id);
int  vp_get_aid(VideoPluginHandle* handle);

// ---- Audio channels ----
int  vp_audio_channels(VideoPluginHandle* handle);
void vp_set_audio_channels(VideoPluginHandle* handle, const char* mode);
void vp_audio_channel_mode(VideoPluginHandle* handle, char* buf, int buf_sz);

// ---- Audio balance (stereo pan) ----
// balance: -1.0 (full left) ~ +1.0 (full right), 0.0 = center
void vp_set_audio_balance(VideoPluginHandle* handle, float balance);
// Returns current balance (-1.0 ~ +1.0), 0.0 if unavailable
float vp_get_audio_balance(VideoPluginHandle* handle);

// ---- Equalizer (multi-band) ----
// Set firequalizer audio filter with given frequency bands and gains.
// freqs: array of center frequencies in Hz (e.g. 31, 62, 125, ...)
// gains: array of gains in dB (-20 ~ +20, 0 = flat)
// count: number of bands (max 16)
// Passing count=0 clears the equalizer filter.
void vp_set_equalizer(VideoPluginHandle* handle, const float* freqs, const float* gains, int count);

// ---- VR stereo mode (video filter chain) ----
// 把 VR 分屏视频还原为单眼画面（正规VR播放方式: mpv vf 立体分离 stereo3d）。
// mode: 0=关闭 1/3/5=SBS(平面/鱼眼/全景) 2/4/6=TB — 立体分离在插件,
// 反畸变重映射与视角旋转在 fcc 渲染端 GPU shader(正规VR眼镜管线)。
// 滤镜输出帧=单眼画面, 帧尺寸随之变化(主体按新尺寸自动适配)。
void vp_set_stereo_mode(VideoPluginHandle* handle, int mode);

// ---- Music cover browsing ----
// Build cover list for a music file. Returns total count (item 0 = mpv default).
int  vp_music_cover_build(VideoPluginHandle* handle, const char* musicPath);
// Navigate to next/prev cover, returns new index.
int  vp_music_cover_navigate(VideoPluginHandle* handle, int direction);
// Get current cover RGBA pixels (decoded). Returns false if current is mpv default.
// Pixels valid until next navigate/build call. Caller must NOT free.
bool vp_music_cover_get_pixels(VideoPluginHandle* handle, const uint8_t** outPx, int* outW, int* outH);
// Current index and count
int  vp_music_cover_index(VideoPluginHandle* handle);
int  vp_music_cover_count(VideoPluginHandle* handle);
// Current label (fills buf)
void vp_music_cover_label(VideoPluginHandle* handle, char* buf, int buf_sz);
// Get current cover's source file path (for DIRECTORY_FILE items only).
// Returns true and fills buf if current cover is an external directory file.
// Returns false for EMBEDDED or DEFAULT items.
bool vp_music_cover_source_path(VideoPluginHandle* handle, char* buf, int buf_sz);
// Reset cover browser
void vp_music_cover_reset(VideoPluginHandle* handle);

// Get current cover's raw encoded bytes (JPEG/PNG/etc).
// Only valid for EMBEDDED items (covers extracted from music files or fcc.jpg).
// Returns false for DIRECTORY_FILE or DEFAULT items.
// Data valid until next navigate/build/reset. Caller must NOT free.
bool vp_music_cover_raw_data(VideoPluginHandle* handle, const uint8_t** outData, int* outSize);

// Select cover by index (for popup-based selection).
void vp_music_cover_select(VideoPluginHandle* handle, int idx);
// Get source type of item at index: 0=DEFAULT, 1=EMBEDDED, 2=DIRECTORY_FILE
int  vp_music_cover_item_source(VideoPluginHandle* handle, int idx);
// Get label of item at index (fills buf).
void vp_music_cover_item_label(VideoPluginHandle* handle, int idx, char* buf, int buf_sz);
// Load an external file as cover (adds to list, selects it, triggers display update).
// Returns false if file cannot be decoded.
bool vp_music_cover_load_file(VideoPluginHandle* handle, const char* path);
// Set "none" mode: when true, song switches keep fcc.jpg (no cover auto-restore).
void vp_music_cover_set_none_mode(VideoPluginHandle* handle, bool enabled);
// Get current "none" mode state.
bool vp_music_cover_get_none_mode(VideoPluginHandle* handle);

// Resolve a thumbnail for an arbitrary music file without touching the playback
// cover singleton. Priority: embedded cover → .fcc.json saved label → fcc.jpg.
// On success: *outPx is malloc'd RGBA (caller must free), dimensions filled.
// savedLabel may be null/empty.
bool vp_music_cover_thumbnail(const char* musicPath, const char* savedLabel, int maxDim,
                              uint8_t** outPx, int* outW, int* outH,
                              int* outOrigW, int* outOrigH);

// Probe media duration via a temporary independent libmpv instance (demux-only).
// Does not touch any playback VideoPlayer. Thread-safe across concurrent probes.
// Returns seconds, or <0 on failure. Never spawns external processes.
double vp_probe_duration(const char* path);

// Extract one video frame for filmstrip thumbs via temporary SW libmpv.
// Never spawns ffmpeg/ffprobe. Caller must free(*outPx) on success.
bool vp_video_thumbnail(const char* path, int maxDim,
                        uint8_t** outPx, int* outW, int* outH,
                        int* outOrigW, int* outOrigH);
bool vp_video_thumbnail_at(const char* path, int maxDim, double seekSec,
                           uint8_t** outPx, int* outW, int* outH,
                           int* outOrigW, int* outOrigH);

// ---- Music lyrics ----
// Build lyrics for a music file (tries LRC file then embedded metadata)
bool vp_music_lyrics_build(VideoPluginHandle* handle, const char* musicPath);
// Whether lyrics are available for current song
bool vp_music_lyrics_has(VideoPluginHandle* handle);
// Whether lyrics are synchronized (have timestamps)
bool vp_music_lyrics_synced(VideoPluginHandle* handle);
// Number of lyric lines
int  vp_music_lyrics_count(VideoPluginHandle* handle);
// Get current lyric line text for playback position (fills buf)
void vp_music_lyrics_current_line(VideoPluginHandle* handle, double pos, char* buf, int buf_sz);
// Get lyric line at offset from current position (0=current, 1=next, -1=prev)
void vp_music_lyrics_line_at_offset(VideoPluginHandle* handle, double pos, int offset, char* buf, int buf_sz);

// ---- Music lyrics multi-source ----
// Total source count (includes "No Lyrics" as item 0)
int  vp_music_lyrics_source_count(VideoPluginHandle* handle);
// Get source label by index (0="No Lyrics", 1+=actual sources)
void vp_music_lyrics_source_label(VideoPluginHandle* handle, int idx, char* buf, int buf_sz);
// Get currently selected source index
int  vp_music_lyrics_selected_source(VideoPluginHandle* handle);
// Select a source (0=No Lyrics, 1+=actual sources)
void vp_music_lyrics_select_source(VideoPluginHandle* handle, int idx);

// ---- Save lyrics embedded into music file ----
// Writes LRC text into the music file's metadata tags.
// For MP3: writes ID3v2 USLT (Unsynchronized lyrics) frame.
// For FLAC/OGG: writes Vorbis comment LYRICS field.
// musicPath: path to the music file (UTF-8)
// lrcText: LRC formatted lyrics text (UTF-8)
// Returns true on success.
bool vp_music_lyrics_save_embedded(const char* musicPath, const char* lrcText);

// ---- Save cover art embedded into music file ----
// Saves the currently displayed cover image (with injected .fcc.json metadata)
// into the music file's tag (MP3: ID3v2 APIC, FLAC: PICTURE block).
// The cover's overlay data (curves/physics/rotation) is embedded into the image
// bytes via image_meta before writing.
// musicPath: path to the music file (UTF-8)
// Returns true on success.
bool vp_music_cover_save_embedded(const char* musicPath);

#ifdef __cplusplus
}
#endif
