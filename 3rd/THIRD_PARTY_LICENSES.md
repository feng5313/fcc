# Third-Party Licenses / 第三方许可

Fan See See (fcc) bundles or links the following third-party components.
Their licenses permit both noncommercial and commercial redistribution;
each component remains licensed under its own terms, which are reproduced
in the `LICENSE*` / `COPYING*` file inside its source directory (`3rd/`).

Entries marked `D:/work/ref` are algorithmic reference clones kept outside
the repository: they are neither vendored nor redistributed by fcc, and are
listed here for attribution only.

Fan See See (fcc) 捆绑或链接以下第三方组件。这些组件的许可均允许非商业与商业
再分发；各组件仍按其自身条款授权，原文见其源码目录（`3rd/`）内的
`LICENSE*` / `COPYING*` 文件。

标注 `D:/work/ref` 的条目仅作算法参考，仓库位于项目之外，fcc 不捆绑也不再分发，
列出仅为致谢归属。

| Component | Directory | License | Notes |
|---|---|---|---|
| [GLFW](https://www.glfw.org) | `3rd/glfw` | zlib/libpng | Window/context creation |
| [Dear ImGui](https://github.com/ocornut/imgui) | `3rd/imgui` | MIT | UI framework |
| [nlohmann/json](https://github.com/nlohmann/json) | `3rd/json` | MIT | JSON parsing |
| [LuaJIT](https://github.com/LuaJIT/LuaJIT) | `3rd/luajit` | MIT | Scripting engine |
| [FreeType](https://freetype.org) | `3rd/freetype` | FreeType License (BSD-style) | Font rasterization |
| [AnimatedGIF](https://github.com/bitbank2/AnimatedGIF) | `3rd/AnimatedGIF` | Apache-2.0 | GIF animation decoding |
| [libwebp](https://chromium.googlesource.com/webm/libwebp) | `3rd/libwebp` | BSD-3-Clause | WebP codec |
| [libavif](https://github.com/AOMediaCodec/libavif) | `3rd/libavif` | BSD-2-Clause | AVIF container |
| [libaom](https://aomedia.googlesource.com/aom) | `3rd/libavif/ext/aom` | BSD-2-Clause + patent grant | AV1 codec |
| [libwebm](https://chromium.googlesource.com/webm/libwebm) | `3rd/libwebm` | BSD-3-Clause | WebM container |
| [libopus](https://github.com/xiph/opus) | `3rd/opus` | BSD-3-Clause + royalty-free patent grant | Opus audio codec: WebM A_OPUS track encoding, linked by the webm plugin (#1567) |
| [ufbx](https://github.com/ufbx/ufbx) | `3rd/ufbx` | MIT / Public Domain (dual) | FBX format parsing: mesh/skin/skeleton/animation (#1773) |
| [fastgltf](https://github.com/spnda/fastgltf) | `3rd/fastgltf` | MIT | glTF/GLB format parsing: mesh/skin/skeleton/animation (#1951) |
| [simdjson](https://github.com/simdjson/simdjson) | `3rd/fastgltf/deps/simdjson` | Apache-2.0 | JSON parsing backend required by fastgltf (#1951) |
| [Clipper2](https://github.com/AngusJohnson/Clipper2) | `3rd/clipper2` | zlib/libpng | Polygon boolean ops (wireframe merge/dedup, #1702) |
| [LibRaw](https://www.libraw.org) | `3rd/LibRaw` | LGPL-2.1-or-later OR CDDL-1.0 (dual; LGPL-2.1 elected) | RAW camera-sensor image decoding (CRW/CR2/CR3, NEF/NRW, ARW/SRF/SR2, DNG, RAF, ORF, RW2, PEF, X3F, IIQ ...). Built from the unmodified official source set (`Makefile.am` `lib_libraw_a_SOURCES`) and statically linked; LGPL-2.1 relinking obligation is satisfied by the source-available nature of fcc (full sources of app + library obtainable from the repository, rebuildable with a modified LibRaw) |
| [psd_sdk](https://github.com/MolecularMatters/psd_sdk) | `3rd/psd_sdk` | BSD-2-Clause | PSD/PSB file format |
| [fireworks](https://github.com/Lallassu/fireworks) | `src/particle` (ported, not vendored) | MIT | GPU firework particle system reference, ported from the WebGL/ThreeJS original (`fireworks.js`); firework sound clips in `res/sounds/firework/` come from the repo's `sounds/` directory |
| [GodotOceanWaves](https://github.com/2Retr0/GodotOceanWaves) | `src/` (ported, not vendored) | MIT | FFT ocean-wave field (JONSWAP/TMA spectrum, clipmap grid, displacement/foam): ported to DX11 compute in `src/dx11_ocean_fft.cpp` / `src/dx11_ocean_grid.*` (#2100) |
| [godot-volumetric-cloud-demo-v2](https://github.com/clayjohn/godot-volumetric-cloud-demo-v2) | `src/` (ported, not vendored) | MIT (Godot contributors; atmosphere shader © Fernando García Liñán) | Volumetric cloud reference: large/small-scale cloud-noise 3D textures regenerated on CPU in `src/dx11_sky.cpp` (#2100) |
| [SunshineClouds2](https://github.com/Bonkahe/SunshineClouds2) | `D:/work/ref` (reference clone, not shipped) | MIT © 2025 David House | Volumetric-cloud compositor addon reference: multi-scale noise set (large/medium/small/extra-large, curl noise, blue-noise dither, height gradient) and brush-painted cloud density; informs the sky/cloud pipeline (`res/shaders/hlsl/sky/ps_clouds.hlsl`) and the cloud-interaction brush tool. Nothing vendored |
| [godot4-oceanfft](https://github.com/tessarakkt/godot4-oceanfft) | `D:/work/ref` (reference clone, not shipped) | MIT © 2022 Tessa Avery, © 2021 Achal Pandey | Tessendorf FFT ocean waves + buoyancy in Godot 4 compute shaders; consulted as reference for the FFT wave field and the wave-surface buoyancy sampling used by particles/bodies (`src/dx11_ocean_fft.*`, #2412 / #10284). Nothing vendored |
| [Godot-Foam-Water](https://github.com/antzGames/Godot-Foam-Water) | `D:/work/ref` (reference clone, not shipped) | MIT © 2025 Antz | Screen-space foam water shader reference for the ocean foam/shoreline chain (`res/shaders/hlsl/ocean/ocean_shared.inc.hlsl`). Nothing vendored |
| [godot-3d-planet-generator](https://github.com/remijean/godot-3d-planet-generator) | `D:/work/ref` (reference clone, not shipped) | MIT © 2023 Rémi (naejimer) | Planet body / cloud / atmosphere generation shader reference for the sky planet rendering (`src/dx11_sky.cpp` `kPlanets`, `res/shaders/hlsl/sky/ps_sky.hlsl`). Nothing vendored |
| [mpv / libmpv](https://mpv.io) | `3rd/mpv` (binary) | LGPL-2.1-or-later (GPL-2.0-or-later build options) | Video/audio playback engine. Distributed as a separate `libmpv-2.dll`, loaded at runtime by the mpv plugin (`plugins/fcc_mpv_plugin.dll`); the main application does not link against it. |
| [stb](https://github.com/nothings/stb) | header-only, vendored in `src/` | MIT / Public Domain | `stb_image`, `stb_image_write`, etc. |
| [miniz](https://github.com/richgel999/miniz) | `3rd/miniz` | MIT | Deflate for the installer payload ZIP and self-extracting stub |
| [phc-winner-argon2](https://github.com/P-H-C/phc-winner-argon2) | `3rd/argon2` | CC0-1.0 / Apache-2.0 (dual, CC0 elected) | Argon2id password-based key derivation for the .fcc encryption system (#3038); vendored reference subset (argon2.c/core.c/ref.c/encoding.c/blake2), single-threaded build |
| [backward-cpp](https://github.com/bombela/backward-cpp) | `src/backward.hpp` | MIT | Stack traces |
| [nanosvg](https://github.com/memononen/nanosvg) | header-only, vendored | zlib/libpng | SVG parsing |
| [argparse](https://github.com/p-ranav/argparse) | header-only, vendored | MIT | CLI parsing |
| ONNX Runtime (EDSR super-resolution, optional) | external plugin DLL | MIT | Loaded only if present |
| OpenCV (plugin, optional) | external plugin DLL | Apache-2.0 | Loaded only if present |
| [Python](https://www.python.org) (embedded bridge, optional) | external | PSF License | Loaded only if present |

Trademark notice: third-party names and logos are the property of their
respective owners and are used here for identification only.

商标说明：第三方名称与标识为各自所有者的财产，此处仅用于标识目的。
