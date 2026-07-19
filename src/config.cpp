#include "config.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

FccConfig g_config;

static std::string trim(const std::string &s) {
  size_t start = s.find_first_not_of(" \t\r\n");
  if (start == std::string::npos)
    return "";
  size_t end = s.find_last_not_of(" \t\r\n");
  return s.substr(start, end - start + 1);
}

static std::string toLower(const std::string &s) {
  std::string result = s;
  std::transform(
      result.begin(), result.end(), result.begin(),
      [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return result;
}

void FccConfig::load(const std::string &path) {
  std::ifstream file(path);
  if (!file.is_open())
    return;

  std::string line;
  std::string section;
  while (std::getline(file, line)) {
    line = trim(line);
    if (line.empty() || line[0] == ';' || line[0] == '#')
      continue;
    if (line[0] == '[') {
      size_t end = line.find(']');
      if (end != std::string::npos)
        section = toLower(trim(line.substr(1, end - 1)));
      continue;
    }
    size_t eq = line.find('=');
    if (eq == std::string::npos)
      continue;
    std::string key = toLower(trim(line.substr(0, eq)));
    std::string val = trim(line.substr(eq + 1));
    // 剥离行内注释: `key = value ; comment` → `value`
    size_t semi = val.find(';');
    if (semi != std::string::npos)
      val = trim(val.substr(0, semi));
    size_t hash = val.find('#');
    if (hash != std::string::npos)
      val = trim(val.substr(0, hash));

    auto match = [&](const char *k) { return key == k; };

    if (match("gravity_factor") || match("gravityfactor"))
      gravityFactor = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("force_factor") || match("forcefactor"))
      forceFactor = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("preload_count") || match("preloadcount"))
      preloadCount = std::max(0, std::atoi(val.c_str()));
    else if (match("fit_margin") || match("fitmargin"))
      fitMargin = std::clamp((float)std::atof(val.c_str()), 0.0f, 0.5f);
    else if (match("min_scale") || match("minscale"))
      minScale = std::max(0.0001f, (float)std::atof(val.c_str()));
    else if (match("zoom_speed_factor") || match("zoomspeedfactor"))
      zoomSpeedFactor = (float)std::atof(val.c_str());
    else if (match("wheel_zoom_factor") || match("wheelzoomfactor"))
      wheelZoomFactor = std::max(1.01f, (float)std::atof(val.c_str()));
    else if (match("keyboard_zoom_factor") || match("keyboardzoomfactor"))
      keyboardZoomFactor = std::max(1.01f, (float)std::atof(val.c_str()));
    else if (match("ctrl_zoom_speed") || match("ctrlzoomspeed"))
      ctrlZoomSpeed = std::clamp((float)std::atof(val.c_str()), 0.01f, 1.0f);
    else if (match("shadow_enabled") || match("shadowenabled"))
      shadowEnabled = (toLower(val) == "true" || val == "1");
    else if (match("shadow_blur") || match("shadowblur"))
      shadowBlur = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("shadow_opacity") || match("shadowopacity"))
      shadowOpacity = std::clamp((float)std::atof(val.c_str()), 0.0f, 1.0f);
    else if (match("shadow_spread") || match("shadowspread"))
      shadowSpread = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("click_threshold_ms") || match("clickthresholdms"))
      clickThresholdMs = std::max(50, std::atoi(val.c_str()));
    else if (match("drag_threshold") || match("dragthreshold"))
      dragThreshold = std::max(1.0f, (float)std::atof(val.c_str()));
    else if (match("key_hold_delay") || match("keyholddelay"))
      keyHoldDelay = std::clamp((float)std::atof(val.c_str()), 0.05f, 2.0f);
    else if (match("key_repeat_rate") || match("keyrepeatrate"))
      keyRepeatRate = std::clamp((float)std::atof(val.c_str()), 1.0f, 60.0f);
    else if (match("info_bar_duration_ms") || match("infobardurationms"))
      infoBarDurationMs = std::max(100, std::atoi(val.c_str()));
    else if (match("zoom_anim_duration") || match("zoomanimduration"))
      zoomAnimDuration = std::max(0.01f, (float)std::atof(val.c_str()));
    else if (match("toast_duration") || match("toastduration"))
      toastDuration = std::clamp((float)std::atof(val.c_str()), 0.5f, 10.0f);
    else if (match("always_on_top") || match("alwaysontop"))
      alwaysOnTop = (toLower(val) == "true" || val == "1");
    else if (match("vsync") || match("vsync"))
      vsync = (toLower(val) == "true" || val == "1");
    else if (match("show_fps") || match("showfps"))
      showFps = (toLower(val) == "true" || val == "1");
    else if (match("max_fps") || match("maxfps"))
      maxFps = std::clamp(std::atoi(val.c_str()), 0, 200);
    else if (match("small_image_skip_ratio") || match("smallimageskipratio"))
      smallImageSkipRatio =
          std::clamp((float)std::atof(val.c_str()), 0.0f, 1.0f);
    else if (match("bezier_control_points") || match("beziercontrolpoints"))
      bezierControlPoints = std::clamp(std::atoi(val.c_str()), 3, 64);
    else if (match("bezier_handle_radius") || match("bezierhandleradius"))
      bezierHandleRadius = std::max(4.0f, (float)std::atof(val.c_str()));
    else if (match("sb_gravity") || match("sbgravity"))
      sbGravity = (float)std::atof(val.c_str());
    else if (match("physics_fps") || match("physicsfps"))
      physicsFps = std::clamp(std::atoi(val.c_str()), 30, 300);
    else if (match("sb_scale") || match("sbscale"))
      sbScale = std::max(0.001f, (float)std::atof(val.c_str()));
    else if (match("sb_mass") || match("sbmass"))
      sbMass = (float)std::atof(val.c_str());
    else if (match("sb_min_mass") || match("sbminmass"))
      sbMinMass = std::max(1e-6f, (float)std::atof(val.c_str()));
    else if (match("sb_mesh_divisions") || match("sbmeshdivisions"))
      sbMeshDivisions = std::clamp(std::atoi(val.c_str()), 16, 512);
    else if (match("mesh_divisions") || match("meshdivisions"))
      meshDivisions = std::clamp(std::atoi(val.c_str()), 256, 4096);
    else if (match("sb_iterations") || match("sbiterations"))
      sbIterations = std::clamp(std::atoi(val.c_str()), 1, 32);
    else if (match("sb_damping") || match("sbdamping"))
      sbDamping = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("sb_drag_influence") || match("sbdraginfluence"))
      sbDragInfluence = (float)std::atof(val.c_str());
    else if (match("sb_nesting_mass_mult") || match("sbnestingmassmult"))
      sbNestingMassMult = std::max(1.0f, (float)std::atof(val.c_str()));
    else if (match("sb_poke_strength") || match("sbpokestrength"))
      sbPokeStrength = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("sb_stiffness") || match("sbstiffness"))
      sbStiffness = std::clamp((float)std::atof(val.c_str()), 0.0f, 1.0f);
    else if (match("sb_spring_k") || match("sbspringk"))
      sbSpringK = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("sb_initial_impulse") || match("sbinitialimpulse"))
      sbInitialImpulse = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("sb_dome_height") || match("sbdomeheight"))
      sbDomeHeight = std::clamp((float)std::atof(val.c_str()), 0.0f, 1.0f);
    else if (match("sb_collision_iterations") || match("sbcollisioniterations"))
      sbCollisionIterations = std::clamp(std::atoi(val.c_str()), 0, 16);
    // 布料物理全局开关
    else if (match("sb_enabled") || match("sbenabled"))
      sbEnabled = (toLower(val) == "true" || val == "1");
    // 布料模式参数
    else if (match("cloth_enabled") || match("clothenabled"))
      clothEnabled = (toLower(val) == "true" || val == "1");
    else if (match("sb_cloth_mesh_divisions") || match("sbclothmeshdivisions"))
      sbClothMeshDivisions = std::clamp(std::atoi(val.c_str()), 4, 128);
    else if (match("sb_cloth_mass") || match("sbclothmass"))
      sbClothMass = std::max(0.001f, (float)std::atof(val.c_str()));
    else if (match("sb_cloth_damping") || match("sbclothdamping"))
      sbClothDamping = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("sb_cloth_spring_k") || match("sbclothspringk"))
      sbClothSpringK = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("sb_cloth_stiffness") || match("sbclothstiffness"))
      sbClothStiffness = std::clamp((float)std::atof(val.c_str()), 0.0f, 1.0f);
    else if (match("sb_cloth_drag_influence") || match("sbclothdraginfluence"))
      sbClothDragInfluence = (float)std::atof(val.c_str());
    else if (match("sb_cloth_initial_impulse") ||
             match("sbclothinitialimpulse"))
      sbClothInitialImpulse = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("sb_cloth_rmb_drag_break") || match("sbclothrmbdragbreak"))
      sbClothRmbDragBreak = std::max(0.001f, (float)std::atof(val.c_str()));
    else if (match("sb_cloth_rmb_drag_radius") || match("sbclothrmbdragradius"))
      sbClothRmbDragRadius = std::max(0.01f, (float)std::atof(val.c_str()));
    else if (match("sb_cloth_rmb_drag_strength") ||
             match("sbclothrmbdragstrength"))
      sbClothRmbDragStrength =
          std::clamp((float)std::atof(val.c_str()), 0.01f, 1.0f);
    else if (match("sb_cloth_rmb_impulse") || match("sbclothrmbimpulse"))
      sbClothRmbImpulse = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("sb_cloth_rmb_impulse_radius") ||
             match("sbclothrmbimpulseradius"))
      sbClothRmbImpulseRadius = std::max(0.01f, (float)std::atof(val.c_str()));
    else if (match("sb_max_stretch") || match("sbmaxstretch"))
      sbMaxStretch = std::clamp((float)std::atof(val.c_str()), 1.0f, 10.0f);
    else if (match("sb_cloth_max_stretch") || match("sbclothmaxstretch"))
      sbClothMaxStretch =
          std::clamp((float)std::atof(val.c_str()), 1.0f, 10.0f);
    else if (match("sb_rmb_impulse") || match("sbrmbimpulse"))
      sbRmbImpulse = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("sb_rmb_impulse_radius") || match("sbrmbimpulseradius"))
      sbRmbImpulseRadius = std::max(0.01f, (float)std::atof(val.c_str()));
    else if (match("sb_rmb_drag_break") || match("sbrmbdragbreak"))
      sbRmbDragBreak = std::max(0.001f, (float)std::atof(val.c_str()));
    else if (match("sb_rmb_drag_radius") || match("sbrmbdragradius"))
      sbRmbDragRadius = std::max(0.01f, (float)std::atof(val.c_str()));
    else if (match("sb_rmb_drag_strength") || match("sbrmbdragstrength"))
      sbRmbDragStrength = std::max(0.01f, (float)std::atof(val.c_str()));
    else if (match("rmb_hold_duration") || match("rmbholdduration"))
      rmbHoldDuration = std::max(0.1f, (float)std::atof(val.c_str()));
    else if (match("resident_hold_duration") || match("residen-tholdduration"))
      residentHoldDuration = std::max(0.1f, (float)std::atof(val.c_str()));
    else if (match("default_resident_mode") || match("defaultresidentmode"))
      defaultResidentMode = (toLower(val) == "true" || val == "1");
    else if (match("long_press_max_duration") || match("longpressmaxduration"))
      longPressMaxDuration = std::max(0.5f, (float)std::atof(val.c_str()));
    // EDSR超分辨率配置
    else if (match("sr_enabled") || match("srenabled"))
      srEnabled = (toLower(val) == "true" || val == "1");
    else if (match("sr_gpu_device") || match("srgpudevice"))
      srGpuDevice = val;
    else if (match("sr_trigger_zoom") || match("srtriggerzoom"))
      srTriggerZoomFullscreen = std::max(1.01f, (float)std::atof(val.c_str()));
    else if (match("sr_trigger_zoom_fullscreen") ||
             match("srtriggerzoomfullscreen"))
      srTriggerZoomFullscreen = std::max(1.01f, (float)std::atof(val.c_str()));
    else if (match("sr_trigger_zoom_small") || match("srtriggerzoomsmall"))
      srTriggerZoomSmall = std::max(1.01f, (float)std::atof(val.c_str()));
    else if (match("sr_idle_ms") || match("sridlems"))
      srIdleMs = std::max(100, std::atoi(val.c_str()));
    else if (match("sr_model_path") || match("srmodelpath"))
      srModelPath = val;
    else if (match("sr_tile_size") || match("srtilesize"))
      srTileSize = std::clamp(std::atoi(val.c_str()), 32, 512);
    else if (match("sr_tile_overlap") || match("srtileoverlap"))
      srTileOverlap = std::clamp(std::atoi(val.c_str()), 4, 64);
    else if (match("sr_memory_pct") || match("srmemorypct"))
      srMemoryPct = std::clamp(std::atoi(val.c_str()), 20, 95);
    else if (match("sr_scale_factor") || match("srscalefactor"))
      srScaleFactor = std::clamp(std::atoi(val.c_str()), 2, 8);
    else if (match("opencv_plugin") || match("opencvplugin"))
      opencvPluginEnabled = (toLower(val) == "true" || val == "1");
    else if (match("mpv_plugin") || match("mpvplugin"))
      mpvPluginEnabled = (toLower(val) == "true" || val == "1");
    else if (match("debug"))
      debug = (toLower(val) == "true" || val == "1");
    // 微风 (Wind)
    else if (match("wind_enabled") || match("windenabled"))
      windEnabled = (toLower(val) == "true" || val == "1");
    else if (match("wind_interval_min") || match("windintervalmin"))
      windIntervalMin = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("wind_interval_max") || match("windintervalmax"))
      windIntervalMax =
          std::max(windIntervalMin, (float)std::atof(val.c_str()));
    else if (match("wind_force_min") || match("windforcemin"))
      windForceMin = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("wind_force_max") || match("windforcemax"))
      windForceMax = std::max(windForceMin, (float)std::atof(val.c_str()));
    else if (match("wind_duration") || match("windduration"))
      windDuration = std::max(0.1f, (float)std::atof(val.c_str()));
    else if (match("wind_direction") || match("winddirection"))
      windDirection = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("wind_wavelength") || match("windwavelength"))
      windWavelength = std::max(0.001f, (float)std::atof(val.c_str()));
    else if (match("wind_frequency") || match("windfrequency"))
      windFrequency = std::max(0.0f, (float)std::atof(val.c_str()));
    // 声浪 (AirWave) — 独立 if 避免嵌套过深 (MSVC C1061)
    if (match("airwave_enabled") || match("airwaveenabled"))
      { airwaveEnabled = (toLower(val) == "true" || val == "1"); return; }
    if (match("airwave_base_force") || match("airwavebaseforce"))
      { airwaveBaseForce = std::max(0.0f, (float)std::atof(val.c_str())); return; }
    if (match("airwave_volume") || match("airwavevolume"))
      { airwaveVolume = std::max(0.0f, (float)std::atof(val.c_str())); return; }
    if (match("airwave_duration") || match("airwaveduration"))
      { airwaveDuration = std::max(0.01f, (float)std::atof(val.c_str())); return; }
    if (match("airwave_wavelength") || match("airwavewavelength"))
      { airwaveWavelength = std::max(0.001f, (float)std::atof(val.c_str())); return; }
    if (match("airwave_frequency") || match("airwavefrequency"))
      { airwaveFrequency = std::max(0.0f, (float)std::atof(val.c_str())); return; }
    if (match("airwave_beat_mult") || match("airwavebeatmult"))
      { airwaveBeatMult = std::max(0.0f, (float)std::atof(val.c_str())); return; }
    if (match("airwave_bass_mult") || match("airwavebassmult"))
      { airwaveBassMult = std::max(0.0f, (float)std::atof(val.c_str())); return; }
    if (match("airwave_idle_mult") || match("airwaveidlemult"))
      { airwaveIdleMult = std::max(0.0f, (float)std::atof(val.c_str())); return; }
    if (match("airwave_direction") || match("airwavedirection"))
      { airwaveDirection = std::max(0.0f, (float)std::atof(val.c_str())); return; }
    if (match("airwave_cloth_boost") || match("airwaveclothboost"))
      { airwaveClothBoost = std::max(0.0f, (float)std::atof(val.c_str())); return; }
    if (match("jpeg_quality") || match("jpegquality"))
      jpegQuality = std::clamp(std::atoi(val.c_str()), 1, 100);
    else if (match("video_panel_height") || match("videopanelheight"))
      videoPanelHeight = std::clamp(std::atoi(val.c_str()), 24, 200);
    else if (match("music_panel_auto_hide") || match("musicpanelautohide"))
      musicPanelAutoHide = (toLower(val) == "true" || val == "1");
    else if (match("music_info_bar") || match("musicinfobar"))
      musicInfoBar = (toLower(val) == "true" || val == "1");
    else if (match("music_cover_width") || match("musfccoverwidth"))
      musicCoverWidth = std::max(100, std::atoi(val.c_str()));
    else if (match("music_cover_force_none") || match("musiccoverforcenone"))
      musicCoverForceNone = (toLower(val) == "true" || val == "1");
    else if (match("lyrics_font_size") || match("lyricsfontsize"))
      lyricsFontSize = std::clamp(std::atoi(val.c_str()), 10, 48);
    else if (match("lyrics_font_family") || match("lyricsfontfamily"))
      lyricsFontName = val;
    else if (match("lyrics_color_r") || match("lyricscolorr"))
      lyricsColorR = std::clamp(std::atoi(val.c_str()), 0, 255);
    else if (match("lyrics_color_g") || match("lyricscolorg"))
      lyricsColorG = std::clamp(std::atoi(val.c_str()), 0, 255);
    else if (match("lyrics_color_b") || match("lyricscolorb"))
      lyricsColorB = std::clamp(std::atoi(val.c_str()), 0, 255);
    else if (match("lyrics_shadow_r") || match("lyricsshadowr"))
      lyricsShadowR = std::clamp(std::atoi(val.c_str()), 0, 255);
    else if (match("lyrics_shadow_g") || match("lyricsshadowg"))
      lyricsShadowG = std::clamp(std::atoi(val.c_str()), 0, 255);
    else if (match("lyrics_shadow_b") || match("lyricsshadowb"))
      lyricsShadowB = std::clamp(std::atoi(val.c_str()), 0, 255);
    else if (match("embedded_display_width") || match("embeddeddisplaywidth"))
      embeddedDisplayWidth = std::max(100, std::atoi(val.c_str()));
    else if (match("media_volume") || match("mediavolume"))
      mediaVolume = std::clamp(std::atoi(val.c_str()), 0, 100);
    else if (match("cursor_hide_delay") || match("cursorhidedelay"))
      cursorHideDelay = std::max(0.0f, (float)std::atof(val.c_str()));
    else if (match("settings_window_width") || match("settingswindowwidth"))
      settingsWindowWidth = std::clamp(std::atoi(val.c_str()), 400, 4096);
    else if (match("settings_window_height") || match("settingswindowheight"))
      settingsWindowHeight = std::clamp(std::atoi(val.c_str()), 300, 4096);
    // 文件关联
    else if (match("associate_images") || match("associateimages"))
      associateImages = (toLower(val) == "true" || val == "1");
    else if (match("auto_associate_images") || match("autoassociateimages"))
      autoAssociateImages = (toLower(val) == "true" || val == "1");
    else if (match("associate_videos") || match("associatevideos"))
      associateVideos = (toLower(val) == "true" || val == "1");
    else if (match("auto_associate_videos") || match("autoassociatevideos"))
      autoAssociateVideos = (toLower(val) == "true" || val == "1");
    else if (match("associate_music") || match("associatemusic"))
      associateMusic = (toLower(val) == "true" || val == "1");
    else if (match("auto_associate_music") || match("autoassociatemusic"))
      autoAssociateMusic = (toLower(val) == "true" || val == "1");
  }
}

void FccConfig::save(const std::string &path) const {
  std::ofstream file(path);
  if (!file.is_open())
    return;
  file << "[fcc]\n";
  file << "gravity_factor = " << gravityFactor << "\n";
  file << "force_factor = " << forceFactor << "\n";
  file << "preload_count = " << preloadCount << "\n";
  file << "fit_margin = " << fitMargin << "\n";
  file << "min_scale = " << minScale << "\n";
  file << "zoom_speed_factor = " << zoomSpeedFactor << "\n";
  file << "wheel_zoom_factor = " << wheelZoomFactor << "\n";
  file << "keyboard_zoom_factor = " << keyboardZoomFactor << "\n";
  file << "ctrl_zoom_speed = " << ctrlZoomSpeed << "\n";
  file << "shadow_enabled = " << (shadowEnabled ? "true" : "false") << "\n";
  file << "shadow_blur = " << shadowBlur << "\n";
  file << "shadow_opacity = " << shadowOpacity << "\n";
  file << "shadow_spread = " << shadowSpread << "\n";
  file << "click_threshold_ms = " << clickThresholdMs << "\n";
  file << "drag_threshold = " << dragThreshold << "\n";
  file << "key_hold_delay = " << keyHoldDelay << "\n";
  file << "key_repeat_rate = " << keyRepeatRate << "\n";
  file << "info_bar_duration_ms = " << infoBarDurationMs << "\n";
  file << "zoom_anim_duration = " << zoomAnimDuration << "\n";
  file << "toast_duration = " << toastDuration << "\n";
  file << "always_on_top = " << (alwaysOnTop ? "true" : "false") << "\n";
  file << "vsync = " << (vsync ? "true" : "false") << "\n";
  file << "show_fps = " << (showFps ? "true" : "false") << "\n";
  file << "max_fps = " << maxFps << "\n";
  file << "small_image_skip_ratio = " << smallImageSkipRatio << "\n";
  file << "bezier_control_points = " << bezierControlPoints << "\n";
  file << "bezier_handle_radius = " << bezierHandleRadius << "\n";
  file << "sb_gravity = " << sbGravity << "\n";
  file << "physics_fps = " << physicsFps << "\n";
  file << "sb_scale = " << sbScale << "\n";
  file << "sb_mass = " << sbMass << "\n";
  file << "sb_min_mass = " << sbMinMass << "\n";
  file << "sb_mesh_divisions = " << sbMeshDivisions << "\n";
  file << "mesh_divisions = " << meshDivisions << "\n";
  file << "sb_iterations = " << sbIterations << "\n";
  file << "sb_damping = " << sbDamping << "\n";
  file << "sb_drag_influence = " << sbDragInfluence << "\n";
  file << "sb_nesting_mass_mult = " << sbNestingMassMult << "\n";
  file << "sb_poke_strength = " << sbPokeStrength << "\n";
  file << "sb_stiffness = " << sbStiffness << "\n";
  file << "sb_spring_k = " << sbSpringK << "\n";
  file << "sb_initial_impulse = " << sbInitialImpulse << "\n";
  file << "sb_dome_height = " << sbDomeHeight << "\n";
  file << "sb_collision_iterations = " << sbCollisionIterations << "\n";
  file << "sb_enabled = " << (sbEnabled ? "true" : "false") << "\n";
  file << "cloth_enabled = " << (clothEnabled ? "true" : "false") << "\n";
  file << "sb_cloth_mesh_divisions = " << sbClothMeshDivisions << "\n";
  file << "sb_cloth_mass = " << sbClothMass << "\n";
  file << "sb_cloth_damping = " << sbClothDamping << "\n";
  file << "sb_cloth_spring_k = " << sbClothSpringK << "\n";
  file << "sb_cloth_stiffness = " << sbClothStiffness << "\n";
  file << "sb_cloth_drag_influence = " << sbClothDragInfluence << "\n";
  file << "sb_cloth_initial_impulse = " << sbClothInitialImpulse << "\n";
  file << "sb_cloth_rmb_drag_break = " << sbClothRmbDragBreak << "\n";
  file << "sb_cloth_rmb_drag_radius = " << sbClothRmbDragRadius << "\n";
  file << "sb_cloth_rmb_drag_strength = " << sbClothRmbDragStrength << "\n";
  file << "sb_cloth_rmb_impulse = " << sbClothRmbImpulse << "\n";
  file << "sb_cloth_rmb_impulse_radius = " << sbClothRmbImpulseRadius << "\n";
  file << "sb_max_stretch = " << sbMaxStretch << "\n";
  file << "sb_cloth_max_stretch = " << sbClothMaxStretch << "\n";
  file << "sb_rmb_impulse = " << sbRmbImpulse << "\n";
  file << "sb_rmb_impulse_radius = " << sbRmbImpulseRadius << "\n";
  file << "sb_rmb_drag_break = " << sbRmbDragBreak << "\n";
  file << "sb_rmb_drag_radius = " << sbRmbDragRadius << "\n";
  file << "sb_rmb_drag_strength = " << sbRmbDragStrength << "\n";
  file << "rmb_hold_duration = " << rmbHoldDuration << "\n";
  file << "resident_hold_duration = " << residentHoldDuration << "\n";
  file << "long_press_max_duration = " << longPressMaxDuration << "\n";
  file << "default_resident_mode = " << (defaultResidentMode ? "true" : "false")
       << "\n";
  file << "sr_enabled = " << (srEnabled ? "true" : "false") << "\n";
  file << "sr_gpu_device = " << srGpuDevice << "\n";
  file << "sr_trigger_zoom_fullscreen = " << srTriggerZoomFullscreen << "\n";
  file << "sr_trigger_zoom_small = " << srTriggerZoomSmall << "\n";
  file << "sr_idle_ms = " << srIdleMs << "\n";
  file << "sr_model_path = " << srModelPath << "\n";
  file << "opencv_plugin = " << (opencvPluginEnabled ? "true" : "false")
       << "\n";
  file << "mpv_plugin = " << (mpvPluginEnabled ? "true" : "false") << "\n";
  file << "debug = " << (debug ? "true" : "false") << "\n";
  file << "wind_enabled = " << (windEnabled ? "true" : "false") << "\n";
  file << "wind_interval_min = " << windIntervalMin << "\n";
  file << "wind_interval_max = " << windIntervalMax << "\n";
  file << "wind_force_min = " << windForceMin << "\n";
  file << "wind_force_max = " << windForceMax << "\n";
  file << "wind_duration = " << windDuration << "\n";
  file << "wind_direction = " << windDirection << "\n";
  file << "wind_wavelength = " << windWavelength << "\n";
  file << "wind_frequency = " << windFrequency << "\n";
  file << "airwave_enabled = " << (airwaveEnabled ? "true" : "false") << "\n";
  file << "airwave_volume = " << airwaveVolume << "\n";
  file << "airwave_base_force = " << airwaveBaseForce << "\n";
  file << "airwave_duration = " << airwaveDuration << "\n";
  file << "airwave_wavelength = " << airwaveWavelength << "\n";
  file << "airwave_frequency = " << airwaveFrequency << "\n";
  file << "airwave_beat_mult = " << airwaveBeatMult << "\n";
  file << "airwave_bass_mult = " << airwaveBassMult << "\n";
  file << "airwave_idle_mult = " << airwaveIdleMult << "\n";
  file << "airwave_direction = " << airwaveDirection << "\n";
  file << "airwave_cloth_boost = " << airwaveClothBoost << "\n";
  file << "sr_tile_size = " << srTileSize << "\n";
  file << "sr_tile_overlap = " << srTileOverlap << "\n";
  file << "sr_memory_pct = " << srMemoryPct << "\n";
  file << "sr_scale_factor = " << srScaleFactor << "\n";
  file << "jpeg_quality = " << jpegQuality << "\n";
  file << "video_panel_height = " << videoPanelHeight << "\n";
  file << "music_panel_auto_hide = " << (musicPanelAutoHide ? "true" : "false")
       << "\n";
  file << "music_info_bar = " << (musicInfoBar ? "true" : "false") << "\n";
  file << "music_cover_width = " << musicCoverWidth << "\n";
  file << "music_cover_force_none = " << (musicCoverForceNone ? "true" : "false") << "\n";
  file << "lyrics_font_size = " << lyricsFontSize << "\n";
  file << "lyrics_font_family = " << lyricsFontName << "\n";
  file << "lyrics_color_r = " << lyricsColorR << "\n";
  file << "lyrics_color_g = " << lyricsColorG << "\n";
  file << "lyrics_color_b = " << lyricsColorB << "\n";
  file << "lyrics_shadow_r = " << lyricsShadowR << "\n";
  file << "lyrics_shadow_g = " << lyricsShadowG << "\n";
  file << "lyrics_shadow_b = " << lyricsShadowB << "\n";
  file << "embedded_display_width = " << embeddedDisplayWidth << "\n";
  file << "media_volume = " << mediaVolume << "\n";
  file << "cursor_hide_delay = " << cursorHideDelay << "\n";
  file << "settings_window_width = " << settingsWindowWidth << "\n";
  file << "settings_window_height = " << settingsWindowHeight << "\n";
  file << "associate_images = " << (associateImages ? "true" : "false") << "\n";
  file << "auto_associate_images = " << (autoAssociateImages ? "true" : "false")
       << "\n";
  file << "associate_videos = " << (associateVideos ? "true" : "false") << "\n";
  file << "auto_associate_videos = " << (autoAssociateVideos ? "true" : "false")
       << "\n";
  file << "associate_music = " << (associateMusic ? "true" : "false") << "\n";
  file << "auto_associate_music = " << (autoAssociateMusic ? "true" : "false")
       << "\n";
}

// ============================================================================
// 热重载
// ============================================================================
static time_t getFileMTime(const std::string &path) {
  struct stat st;
  if (stat(path.c_str(), &st) != 0)
    return 0;
  return st.st_mtime;
}

bool FccConfig::hotReload(const std::string &configPath) {
  static time_t s_lastMTime = 0;
  static std::string s_lastPath;
  static bool s_firstCall = true;

  if (s_firstCall || s_lastPath != configPath) {
    s_lastMTime = getFileMTime(configPath);
    s_lastPath = configPath;
    s_firstCall = false;
    return false;
  }

  time_t curMTime = getFileMTime(configPath);
  if (curMTime != s_lastMTime && curMTime != 0) {
    s_lastMTime = curMTime;
    load(configPath);
    return true;
  }
  return false;
}
