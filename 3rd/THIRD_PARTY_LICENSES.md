# Third-Party Licenses / 第三方许可

Fan See See (fcc) bundles or links the following third-party components.
Their licenses permit both noncommercial and commercial redistribution;
each component remains licensed under its own terms, which are reproduced
in the `LICENSE*` / `COPYING*` file inside its source directory (`3rd/`).

Entries marked `reference clone` are algorithmic reference clones kept outside
the repository: they are neither vendored nor redistributed by fcc, and are
listed here for attribution only.

Fan See See (fcc) 捆绑或链接以下第三方组件。这些组件的许可均允许非商业与商业
再分发；各组件仍按其自身条款授权，原文见其源码目录（`3rd/`）内的
`LICENSE*` / `COPYING*` 文件。

标注 `reference clone` 的条目仅作算法参考，仓库位于项目之外，fcc 不捆绑也不再分发，
列出仅为致谢归属。

| Component | Directory | License | Notes |
|---|---|---|---|
| [GLFW](https://www.glfw.org) | `3rd/glfw` | zlib/libpng | Window/context creation |
| [Dear ImGui](https://github.com/ocornut/imgui) | `3rd/imgui` | MIT | UI framework |
| [nlohmann/json](https://github.com/nlohmann/json) | `3rd/json` | MIT | JSON parsing |
| [LuaJIT](https://github.com/LuaJIT/LuaJIT) | `3rd/luajit` | MIT | Scripting engine (statically built by `msvcbuild.bat static`, linked by `fcc_lua_plugin.dll`). Embeds Lua 5.1/5.2 code (MIT, PUC-Rio) and dlmalloc (public domain) per upstream `COPYRIGHT` |
| [FreeType](https://freetype.org) | `3rd/freetype` | FreeType License (FTL) — FTL elected over GPL-2.0 dual option | Font rasterization (v2.13.2; `FT_DISABLE_*` all off, full FTL text in `3rd/freetype/docs/FTL.TXT`). FTL requires this attribution notice |
| [AnimatedGIF](https://github.com/bitbank2/AnimatedGIF) | `3rd/AnimatedGIF` | Apache-2.0 | GIF animation decoding (no upstream NOTICE file) |
| [libwebp](https://chromium.googlesource.com/webm/libwebp) | `3rd/libwebp` | BSD-3-Clause (+ WebM royalty-free patent grant, `3rd/libwebp/PATENTS`) | WebP codec (incl. `sharpyuv` subdirectory) |
| [libavif](https://github.com/AOMediaCodec/libavif) | `3rd/libavif` | BSD-2-Clause (©2019 Joe Drago; `src/obu.c` BSD-2 ©2018-2019 VideoLAN/dav1d) | AVIF container. fcc builds only `src/`+`include/` with `AVIF_LIBYUV/ZLIBPNG/JPEG/SHARPYUV/BUILD_APPS/TESTS/EXAMPLES=OFF` — `third_party/` (libyuv/iccjpeg) and `contrib/` are NOT compiled or distributed |
| [libaom](https://aomedia.googlesource.com/aom) | `3rd/libavif/ext/aom` | BSD-2-Clause + AOMedia patent grant (`LICENSE`/`PATENTS`) | AV1 codec (v3.14.1) |
| [libwebm](https://chromium.googlesource.com/webm/libwebm) | `3rd/libwebm` | BSD-3-Clause (©2010 Google) | WebM container |
| [libopus](https://github.com/xiph/opus) | `3rd/opus` | BSD-3-Clause + royalty-free patent grant | Opus audio codec (v1.5.2): WebM A_OPUS track encoding, linked by the webm plugin (#1567) |
| [ufbx](https://github.com/ufbx/ufbx) | `3rd/ufbx` | MIT / Public Domain (dual) | FBX format parsing: mesh/skin/skeleton/animation (#1773) |
| [fastgltf](https://github.com/spnda/fastgltf) | `3rd/fastgltf` | MIT | glTF/GLB format parsing: mesh/skin/skeleton/animation (#1951) |
| [simdjson](https://github.com/simdjson/simdjson) | `3rd/fastgltf/deps/simdjson` | Apache-2.0 (©2016- The simdjson authors) | JSON parsing backend required by fastgltf (#1951). The amalgamated files are fetched from the official simdjson single-header release and are not tracked by the fastgltf submodule; a local copy of the Apache-2.0 license is kept at `3rd/fastgltf/deps/simdjson/LICENSE` (same text as `3rd/AnimatedGIF/LICENSE`), and the full Apache-2.0 text is reproduced at the bottom of this document to satisfy Apache-2.0 §4(a) for binary distribution |
| [Clipper2](https://github.com/AngusJohnson/Clipper2) | `3rd/clipper2` | Boost Software License 1.0 | Polygon boolean ops (wireframe merge/dedup, #1702). Upstream migrated from zlib to BSL-1.0 in 2023; `3rd/clipper2/LICENSE` carries the BSL-1.0 text |
| [LibRaw](https://www.libraw.org) | `3rd/LibRaw` | LGPL-2.1-or-later OR CDDL-1.0 (dual; LGPL-2.1 elected) | RAW camera-sensor image decoding (CRW/CR2/CR3, NEF/NRW, ARW/SRF/SR2, DNG, RAF, ORF, RW2, PEF, X3F, IIQ ...). Built from the unmodified official source set (`Makefile.am` `lib_libraw_a_SOURCES`) and statically linked; LGPL-2.1 relinking obligation is satisfied by the source-available nature of fcc (full sources of app + library obtainable from the repository, rebuildable with a modified LibRaw) |
| [psd_sdk](https://github.com/MolecularMatters/psd_sdk) | `3rd/psd_sdk` | BSD-2-Clause (©2011-2020 Molecular Matters GmbH) | PSD/PSB file format |
| [UserChoiceLatestHash](https://github.com/cssxn/UserChoiceLatestHash) | `src/ucl_hash` (vendored) | MIT © 2026 cssxn | Windows `UserChoice` registry-hash implementation (file association). Upstream files vendored unmodified (`HashCommon.h`, `HashCodec.cpp`, `HashTables.cpp`, `UserChoiceLatestHashTables.inc`) with `LICENSE.upstream`/`VENDOR.md`; `ucl_hash_api.*` are fcc wrappers |
| [miniz](https://github.com/richgel999/miniz) | `3rd/miniz` | MIT (©RAD Game Tools, Valve Software, Rich Geldreich) | Deflate for the installer payload ZIP and self-extracting stub |
| [QuickJS-ng](https://github.com/quickjs-ng/quickjs) | `3rd/quickjs` | MIT | JavaScript引擎(#3363 SVG内嵌JS驱动),异步加载由 `plugins/fcc_js_plugin.dll` 静态链接 |
| [phc-winner-argon2](https://github.com/P-H-C/phc-winner-argon2) | `3rd/argon2` | CC0-1.0 / Apache-2.0 (dual, CC0 elected) | Argon2id password-based key derivation for the .fcc encryption system (#3038); vendored reference subset (argon2.c/core.c/ref.c/encoding.c/blake2), single-threaded build |
| [backward-cpp](https://github.com/bombela/backward-cpp) | `3rd/backward.hpp` | MIT (©2013 Google Inc.) | Stack traces. fcc-side implementation unit: `src/backward.cpp` (`BACKWARD_HAS_DBGHELP` on Windows) |
| [stb](https://github.com/nothings/stb) | `3rd/stb_image.h`, `3rd/stb_image_write.h`, `3rd/stb_vorbis.c` (header-only, vendored) | MIT / Public Domain | `stb_image` (v2.30), `stb_image_write`, `stb_vorbis` (v1.22); `stb_image`'s built-in zlib decoder also backs the OpenRaster ZIP reader (`3rd/zip_reader.h`, fcc-authored) |
| [nanosvg](https://github.com/memononen/nanosvg) | `3rd/nanosvg.h`, `3rd/nanosvgrast.h` (header-only, vendored) | zlib/libpng (©2013-14 Mikko Mononen) | SVG parsing; includes upstream's Anti-Grain Geometry 2.4 SVG-example heritage notice |
| [argparse](https://github.com/p-ranav/argparse) | `3rd/argparse.hpp` (header-only, vendored) | MIT (©2019-2022 Pranav Srinivas Kumar) | CLI parsing |
| [fireworks](https://github.com/Lallassu/fireworks) | `src/particle` (ported, not vendored) | MIT | GPU firework particle system reference, ported from the WebGL/ThreeJS original (`fireworks.js`); firework sound clips in `res/sounds/firework/` come from the repo's `sounds/` directory |
| [GodotOceanWaves](https://github.com/2Retr0/GodotOceanWaves) | `src/` (ported, not vendored) | MIT | FFT ocean-wave field (JONSWAP/TMA spectrum, clipmap grid, displacement/foam): ported to DX11 compute in `src/dx11_ocean_fft.cpp` / `src/dx11_ocean_grid.*` (#2100) |
| [godot-volumetric-cloud-demo-v2](https://github.com/clayjohn/godot-volumetric-cloud-demo-v2) | `src/` (ported, not vendored) | MIT (Godot contributors; atmosphere shader © Fernando García Liñán) | Volumetric cloud reference: large/small-scale cloud-noise 3D textures regenerated on CPU in `src/dx11_sky.cpp` (#2100) |
| [jquery.ripples](https://github.com/sirxemic/jquery.ripples) | `src/` (ported, not vendored) | MIT © 2017 Pim Schreurs | Image-area water-ripple height-field simulation (drop / update / render), ported from the WebGL/jQuery original to DX11 shaders in `src/dx11_ripples.*` and `res/shaders/hlsl/ripples/` |
| [SunshineClouds2](https://github.com/Bonkahe/SunshineClouds2) |  (reference clone, not shipped) | MIT © 2025 David House | Volumetric-cloud compositor addon reference: multi-scale noise set (large/medium/small/extra-large, curl noise, blue-noise dither, height gradient) and brush-painted cloud density; informs the sky/cloud pipeline (`res/shaders/hlsl/sky/ps_clouds.hlsl`) and the cloud-interaction brush tool. Nothing vendored |
| [godot4-oceanfft](https://github.com/tessarakkt/godot4-oceanfft) |  (reference clone, not shipped) | MIT © 2022 Tessa Avery, © 2021 Achal Pandey | Tessendorf FFT ocean waves + buoyancy in Godot 4 compute shaders; consulted as reference for the FFT wave field and the wave-surface buoyancy sampling used by particles/bodies (`src/dx11_ocean_fft.*`, #2412 / #10284). Nothing vendored |
| [Godot-Foam-Water](https://github.com/antzGames/Godot-Foam-Water) |  (reference clone, not shipped) | MIT © 2025 Antz | Screen-space foam water shader reference for the ocean foam/shoreline chain (`res/shaders/hlsl/ocean/ocean_shared.inc.hlsl`). Nothing vendored |
| [godot-3d-planet-generator](https://github.com/remijan/godot-3d-planet-generator) |  (reference clone, not shipped) | MIT © 2023 Rémi (naejimer) | Planet body / cloud / atmosphere generation shader reference for the sky planet rendering (`src/dx11_sky.cpp` `kPlanets`, `res/shaders/hlsl/sky/ps_sky.hlsl`). Nothing vendored |
| [mpv / libmpv](https://mpv.io) | `3rd/mpv` (binary SDK) | LGPL-2.1-or-later | Video/audio playback engine. Distributed as a separate `libmpv-2.dll`, loaded at runtime by the mpv plugin (`plugins/fcc_mpv_plugin.dll`); the main application does not link against it. Current binary: `libmpv-v0.41.0-dev-ga1bf4b655-...-x86_64-w64-mingw32-lgpl` (upstream mpv-player dev build, LGPL configuration; the `libbluray-*.jar` files in `3rd/mpv` are part of the upstream SDK archive and are NOT distributed). LGPL §5/§6 corresponding source for mpv and its bundled LGPL libraries (ffmpeg etc.) is obtainable from https://github.com/mpv-player/mpv (upstream of the vendored dev build) |
| Sky star catalog data | `src/sky_star_table.inc`, `src/sky_con_*.inc`, `src/sky_named_*.inc` (generated) | Public-domain factual data (see notes) | Star positions/magnitudes: Yale Bright Star Catalogue (BSC5, public-domain astronomical facts), extracted via `open-sky/stars.js`. Constellation names/abbreviations, star proper/Bayer names and B-V color indices: extracted from the [HYG Database](https://github.com/astronexus/HYG-Database) (CC BY-SA 4.0, © David Nash) — only factual measurement fields and IAU naming conventions are used; the underlying values originate from public-domain catalogs (Hipparcos / Yale BSC / Gliese). Constellation line segments (743 pairs, vertex-index form): from [d3-celestial](https://github.com/ofrohn/d3-celestial) (BSD-3-Clause © Olaf Frohn). B-V→RGB color mapping: values derived from [Mitchell Charity's blackbody color tables](http://www.vendian.org/mncharity/dir3/blackbody/) (standard colorimetry computations). Attribution given here for all sources; no HYG-specific creative expression is incorporated, so CC BY-SA share-alike obligations are not triggered |
| ONNX Runtime (EDSR super-resolution, optional) | external plugin DLL | MIT | Loaded only if present |
| OpenCV (plugin, optional) | external plugin DLL | Apache-2.0 | Loaded only if present |
| [Python](https://www.python.org) (embedded bridge, optional) | external | PSF License | Loaded only if present |
| [ripgrep](https://github.com/BurntSushi/ripgrep) | external (runtime download) | MIT © 2015 Andrew Gallant (dual MIT / Unlicense) | Optional code-search tool for the LLM agent (`src/llm/llm_agent.cpp`); downloaded from the official GitHub release (v14.1.1) into a temp dir when not present on PATH — not vendored or redistributed by fcc |

Trademark notice: third-party names and logos are the property of their
respective owners and are used here for identification only.

商标说明：第三方名称与标识为各自所有者的财产，此处仅用于标识目的。

---

## Apache License, Version 2.0 (full text) / Apache 许可证 2.0 版全文

Reproduced for AnimatedGIF (`3rd/AnimatedGIF`, identical to its `LICENSE`
file) and simdjson (`3rd/fastgltf/deps/simdjson`, same text kept at its
local `LICENSE` copy) as required by Apache-2.0 §4(a).

为 AnimatedGIF（`3rd/AnimatedGIF`，与其 `LICENSE` 文件一致）与 simdjson
（`3rd/fastgltf/deps/simdjson`，同文本亦存于其本地 `LICENSE` 副本）复制，
以满足 Apache-2.0 第 4(a) 条的要求。

                                 Apache License
                           Version 2.0, January 2004
                        http://www.apache.org/licenses/

   TERMS AND CONDITIONS FOR USE, REPRODUCTION, AND DISTRIBUTION

   1. Definitions.

      "License" shall mean the terms and conditions for use, reproduction,
      and distribution as defined by Sections 1 through 9 of this document.

      "Licensor" shall mean the copyright owner or entity authorized by
      the copyright owner that is granting the License.

      "Legal Entity" shall mean the union of the acting entity and all
      other entities that control, are controlled by, or are under common
      control with that entity. For the purposes of this definition,
      "control" means (i) the power, direct or indirect, to cause the
      direction or management of such entity, whether by contract or
      otherwise, or (ii) ownership of fifty percent (50%) or more of the
      outstanding shares, or (iii) beneficial ownership of such entity.

      "You" (or "Your") shall mean an individual or Legal Entity
      exercising permissions granted by this License.

      "Source" form shall mean the preferred form for making modifications,
      including but not limited to software source code, documentation
      source, and configuration files.

      "Object" form shall mean any form resulting from mechanical
      transformation and/or translation of a Source form, including but
      not limited to compiled object code, generated documentation,
      and conversions to other media types.

      "Work" shall mean the work of authorship, whether in Source or
      Object form, made available under the License, as indicated by a
      copyright notice that is included in or attached to the work
      (an example is provided in the Appendix below).

      "Derivative Works" shall mean any work, whether in Source or Object
      form, that is based on (or derived from) the Work and for which the
      editorial revisions, annotations, elaborations, or other modifications
      represent, as a whole, an original work of authorship. For the purposes
      of this License, Derivative Works shall not include works that remain
      separable from, or merely link (or bind by name) to the interfaces of,
      the Work and Derivative Works thereof.

      "Contribution" shall mean any work of authorship, including
      the original version of the Work and any modifications or additions
      to that Work or Derivative Works thereof, that is intentionally
      submitted to Licensor for inclusion in the Work by the copyright owner
      or by an individual or Legal Entity authorized to submit on behalf of
      the copyright owner. For the purposes of this definition, "submitted"
      means any form of electronic, verbal, or written communication sent
      to the Licensor or its representatives, including but not limited to
      communication on electronic mailing lists, source code control systems,
      and issue tracking systems that are managed by, or on behalf of, the
      Licensor for the purpose of discussing and improving the Work, but
      excluding communication that is conspicuously marked or otherwise
      designated in writing by the copyright owner as "Not a Contribution."

      "Contributor" shall mean Licensor and any individual or Legal Entity
      on behalf of whom a Contribution has been received by Licensor and
      subsequently incorporated within the Work.

   2. Grant of Copyright License. Subject to the terms and conditions of
      this License, each Contributor hereby grants to You a perpetual,
      worldwide, non-exclusive, no-charge, royalty-free, irrevocable
      copyright license to reproduce, prepare Derivative Works of,
      publicly display, publicly perform, sublicense, and distribute the
      Work and such Derivative Works in Source or Object form.

   3. Grant of Patent License. Subject to the terms and conditions of
      this License, each Contributor hereby grants to You a perpetual,
      worldwide, non-exclusive, no-charge, royalty-free, irrevocable
      (except as stated in this section) patent license to make, have made,
      use, offer to sell, sell, import, and otherwise transfer the Work,
      where such license applies only to those patent claims licensable
      by such Contributor that are necessarily infringed by their
      Contribution(s) alone or by combination of their Contribution(s)
      with the Work to which such Contribution(s) was submitted. If You
      institute patent litigation against any entity (including a
      cross-claim or counterclaim in a lawsuit) alleging that the Work
      or a Contribution incorporated within the Work constitutes direct
      or contributory patent infringement, then any patent licenses
      granted to You under this License for that Work shall terminate
      as of the date such litigation is filed.

   4. Redistribution. You may reproduce and distribute copies of the
      Work or Derivative Works thereof in any medium, with or without
      modifications, and in Source or Object form, provided that You
      meet the following conditions:

      (a) You must give any other recipients of the Work or
          Derivative Works a copy of this License; and

      (b) You must cause any modified files to carry prominent notices
          stating that You changed the files; and

      (c) You must retain, in the Source form of any Derivative Works
          that You distribute, all copyright, patent, trademark, and
          attribution notices from the Source form of the Work,
          excluding those notices that do not pertain to any part of
          the Derivative Works; and

      (d) If the Work includes a "NOTICE" text file as part of its
          distribution, then any Derivative Works that You distribute must
          include a readable copy of the attribution notices contained
          within such NOTICE file, excluding those notices that do not
          pertain to any part of the Derivative Works, in at least one
          of the following places: within a NOTICE text file distributed
          as part of the Derivative Works; within the Source form or
          documentation, if provided along with the Derivative Works; or,
          within a display generated by the Derivative Works, if and
          wherever such third-party notices normally appear. The contents
          of the NOTICE file are for informational purposes only and
          do not modify the License. You may add Your own attribution
          notices within Derivative Works that You distribute, alongside
          or as an addendum to the NOTICE text from the Work, provided
          that such additional attribution notices cannot be construed
          as modifying the License.

      You may add Your own copyright statement to Your modifications and
      may provide additional or different license terms and conditions
      for use, reproduction, or distribution of Your modifications, or
      for any such Derivative Works as a whole, provided Your use,
      reproduction, and distribution of the Work otherwise complies with
      the conditions stated in this License.

   5. Submission of Contributions. Unless You explicitly state otherwise,
      any Contribution intentionally submitted for inclusion in the Work
      by You to the Licensor shall be under the terms and conditions of
      this License, without any additional terms or conditions.
      Notwithstanding the above, nothing herein shall supersede or modify
      the terms of any separate license agreement you may have executed
      with Licensor regarding such Contributions.

   6. Trademarks. This License does not grant permission to use the trade
      names, trademarks, service marks, or product names of the Licensor,
      except as required for reasonable and customary use in describing the
      origin of the Work and reproducing the content of the NOTICE file.

   7. Disclaimer of Warranty. Unless required by applicable law or
      agreed to in writing, Licensor provides the Work (and each
      Contributor provides its Contributions) on an "AS IS" BASIS,
      WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or
      implied, including, without limitation, any warranties or conditions
      of TITLE, NON-INFRINGEMENT, MERCHANTABILITY, or FITNESS FOR A
      PARTICULAR PURPOSE. You are solely responsible for determining the
      appropriateness of using or redistributing the Work and assume any
      risks associated with Your exercise of permissions under this License.

   8. Limitation of Liability. In no event and under no legal theory,
      whether in tort (including negligence), contract, or otherwise,
      unless required by applicable law (such as deliberate and grossly
      negligent acts) or agreed to in writing, shall any Contributor be
      liable to You for damages, including any direct, indirect, special,
      incidental, or consequential damages of any character arising as a
      result of this License or out of the use or inability to use the
      Work (including but not limited to damages for loss of goodwill,
      work stoppage, computer failure or malfunction, or any and all
      other commercial damages or losses), even if such Contributor
      has been advised of the possibility of such damages.

   9. Accepting Warranty or Additional Liability. While redistributing
      the Work or Derivative Works thereof, You may choose to offer,
      and charge a fee for, acceptance of support, warranty, indemnity,
      or other liability obligations and/or rights consistent with this
      License. However, in accepting such obligations, You may act only
      on Your own behalf and on Your sole responsibility, not on behalf
      of any other Contributor, and only if You agree to indemnify,
      defend, and hold each Contributor harmless for any liability
      incurred by, or claims asserted against, such Contributor by reason
      of your accepting any such warranty or additional liability.

   END OF TERMS AND CONDITIONS

   Copyright 2020 BitBank Software, Inc. (AnimatedGIF)
   Copyright 2016- The simdjson authors (simdjson)

   Licensed under the Apache License, Version 2.0 (the "License");
   you may not use this file except in compliance with the License.
   You may obtain a copy of the License at

       http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing, software
   distributed under the License is distributed on an "AS IS" BASIS,
   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
   See the License for the specific language governing permissions and
   limitations under the License.
