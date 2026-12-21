# Torchlight II D3D11 Graphics & SSAO Enhancement Mod (2026 x64)

> 纯原生 64 位 Direct3D 11 现代管线与 SSAO / SSCS / 水面反射 (SSR) / SMAA / 手绘描边 / 3D 曲率提边 / 3D LUT 光影增强插件与中/英/俄三语安装器。  
> Native 64-bit Direct3D 11 engine plugin with SSAO, SSCS contact shadows, SSR water reflections, SMAA 1x, stylized silhouette ink, 3D curvature beveling, 3D LUT grading, weather/time control, and trilingual (ZH/EN/RU) in-game F8 configuration panel.

- **Author / 作者**: M3Lewis
- **Steam Workshop / 创意工坊**: [Item ID: 3840921717](https://steamcommunity.com/sharedfiles/filedetails/?id=3840921717)
- **Target Engine / 适用版本**: 2026 x64 D3D11 Torchlight II (`v1.27` Steam `public_beta` or modern 64-bit build)

---

## Features / 核心特性

1. **Native Direct3D 11 Engine Plugin (纯原生 64 位 C++ 底层注入)**:
   - Replaces third-party injectors (ReShade / ENB) with zero hitching, zero input lag, and no crash on shutdown.
   - Comprehensive overhaul of modern HLSL 4.0 shaders for current GPU architectures.
2. **PBR Lighting & Stylized GGX Specular (物理微表面高光与油画立体感)**:
   - Stylized GGX micro-surface lobe distribution replacing legacy Blinn-Phong: razor-sharp specular cores with soft, physically plausible long tails.
   - Dual-Hemisphere ambient sky light modulating cool sky bounce `(0.96, 1.00, 1.06)` and warm ground bounce `(1.06, 0.99, 0.93)` into dungeon crevices.
   - AgX-style highlight de-saturation preventing 8-bit SDR hard clipping and posterization on intense spell glows and lanterns.
3. **Screen-Space Ambient Occlusion (SSAO) & Contact Shadows (SSCS)**:
   - High-fidelity ambient occlusion in dungeon crevices, stone pavements, and character feet.
   - Sub-pixel Screen-Space Contact Shadows (SSCS) with non-linear distance falloff and normal bias correction.
4. **Adaptive SSR Reflections & Living Water (自适应步进水面反射与动态活水)**:
   - Coarse linear raymarching with binary search refinement, eliminating venetian blind ghosting artifacts.
   - Living Water dual sinusoidal traveling wave perturbation for lively water surfaces.
   - 2-Pass bilateral spatial resolve filter with roughness-aware blurring (sharp contact, diffused distant reflections).
   - Dynamic rain wetness linkage: terrain, armor, and stonework dynamically deepen albedo and gain specular sheen during rain.
5. **Soft Particles & Micro-Normals (屏幕空间软粒子与地表微法线)**:
   - Depth-buffer particle softening eliminating hard clipping seams between fire/glow effects and geometry.
   - Companion `_tl2n` / `_tl2s` auto-discovery for RimLit materials with physical diffuse/specular roll-off.
6. **SMAA 1x Ultra Anti-Aliasing (次世代超清抗锯齿)**:
   - Full implementation of official SMAA 1x with 45° diagonal detection (`SMAACalculateDiagWeights`), tailor-made for Torchlight II's isometric view.
   - Ultra preset with 32 straight / 16 diagonal search steps, relaxed corner rounding for curved geometry, and sub-pixel edge smoothing.
7. **Stylized Silhouette Ink & 3D Curvature Edge (手绘实体描边与 3D 曲率干刷提边)**:
   - Projective 2nd-order depth dual-source outline ink (`Fine Ink`, `Hand-Drawn`, `Comic Bold`) with 4 true-color ink tints and zero UI/particle bleed.
   - Zero-fetch 3D geometric curvature dry-brush bevel highlights, energy-preserving Specular AA, and dual-source concave crevice darkening.
8. **In-Game F8 Real-Time Configuration Panel ([F8] 游戏内实时控制台)**:
   - Press **`[F8]`** in-game anytime to open the compact `600 × 632` 3-tab interactive control panel.
   - **Tab 1 (`Presets & Core`)**: Built-in presets (`Full HD+` / `Dark Dungeon` / `Vanilla`) + **10 custom preset slots** (one-click load, `[Save]`, and `[×]` single-slot clear) right at the top, followed by 9 core render toggles with `0%–200%` sliders.
   - **Tab 2 (`Style · Ink · Weather`)**: Style Filter, 3D LUT, SMAA 1x, Stylized Ink, 3D Curvature Edge, Rain Wetness, and 24h Time-of-Day control.
   - **Tab 3 (`Engine · Perf`)**: Manages hidden `local_settings.txt` performance tuning with 3 quick presets (`Vanilla` / `Balanced (Rec.)` / `Max FPS`), **4 live zero-restart controls** (`PARTICLE_EMIT_PCT`, `MAX_PARTICLES`, `PARTICLEFPS`, `DESTROY DEAD CORPSE`), restart-required `SHADOWRESOLUTION` / `ALLOW HWSKINNING` / `MAX_FPS`, lossless UTF-16LE/BOM editing, one-time `.routeb_orig.bak` backup/restore, dual exit-guard protection, and an interactive hover help card.
   - Instant trilingual `[中]` / `[EN]` / `[RU]` UI toggle (auto-detects Chinese, Russian, or English OS language).
9. **Color Grading & 3D LUT (电影级色彩分级)**:
   - Built-in `Hob Vibrant` (high-saturation magical fantasy) and `Dark Film` (cinematic low-saturation).
   - Place any Adobe 3D `.cube` file named `TL2_CustomLUT.cube` in the game root directory to load external LUTs.
10. **Lossless Backup & 1-Click Restore (100% 无损安全备份与原版还原)**:
   - Standalone trilingual (`ZH`/`EN`/`RU`) installer `TL2_DX11_Enhance_SSAO_Setup.exe` (Windows 7 SP1 / 10 / 11 compatible, dated title bar) automatically backs up vanilla shaders and configs to `TL2_DX11_Enhance_Backup\`.
   - Click "Uninstall & Restore Vanilla" anytime to restore the game to 100% byte-for-byte vanilla state.

---

## Installation & Compatibility / 安装与使用指南

### 1. Steam Workshop Subscription / 创意工坊订阅安装
After subscribing to this MOD, please **launch the game once first**. The installer will be extracted to:
```
<My Documents>\My Games\Runic Games\Torchlight 2\TL2_DX11_Enhance_SSAO_Setup.exe
```

Run **`TL2_DX11_Enhance_SSAO_Setup.exe`** to **verify, install, or perform a one-click rollback**. Because Steam Workshop restricts direct `.exe` distribution, this MOD uses a dedicated subscription package to extract the installer into the above `Documents\My Games` directory.

> **中文说明**：  
> 订阅本 MOD 后，请**先启动一次游戏**。安装程序将被自动解压释放至：  
> `<我的文档>\My Games\Runic Games\Torchlight 2\TL2_DX11_Enhance_SSAO_Setup.exe`  
> 运行该安装器即可进行**环境验证、一键安装部署或一键无损还原**。由于 Steam 创意工坊限制直接分发 `.exe` 可执行文件，本 MOD 通过订阅包机制将安装器释放至上述文档目录。

### 2. Standalone / GitHub Manual Installation / 独立手动安装
If you downloaded the release package (`TL2_DX11_Enhance_SSAO_Setup_<YYYYMMDD>.exe`) or compiled from source (`bin\TL2_DX11_Enhance_SSAO_Setup.exe`):
1. Run **`TL2_DX11_Enhance_SSAO_Setup*.exe`**.
2. Click **Install / Update Enhancement (安装/更新增强)**.
3. The installer auto-detects your Torchlight II directory, creates a full backup, and deploys the plugin with one click.

---

## Directory Structure / 源码目录结构

```
tl2_d3d11_route_b/
├── src/                               # C++ Plugin Source Code (Plugin_TL2_DX11_Enhance_SSAO.dll)
│   ├── plugin_main.cpp                # DLL entry point, Ogre D3D11 hook initialization
│   ├── d3d11_post_types.h             # Common constants, CB definitions, and pipeline types
│   ├── d3d11_post_shaders.h/.cpp      # Embedded HLSL 4.0 shaders & compilation subsystem
│   ├── d3d11_post_renderer.h/.cpp     # D3D11 state guard, fullscreen triangle, ping-pong RTs & 3D LUT
│   ├── d3d11_ssao_pass.h/.cpp         # SSAO, SSCS contact shadows, bilateral blur & aerial perspective
│   ├── d3d11_ssr_pass.h/.cpp          # Screen-space reflections, bilateral resolve & living water
│   ├── d3d11_overlay_pass.h/.cpp      # Toast OSD overlay, config panel UI, & soft particle depth snapshot
│   ├── game_time_weather.h/.cpp       # SEH game memory level time scanner & dynamic rain weather controller
│   ├── render_hook_manager.h/.cpp     # OgreMain swapBuffers / _renderScene hooks & pass orchestrator
│   ├── config_panel.cpp               # In-game [F8] 3-tab interactive UI, presets & engine perf controls
│   ├── engine_perf_settings.h/.cpp    # Lossless UTF-16LE local_settings.txt editor, backup & exit guard
│   ├── live_perf_probe.h/.cpp         # Dynamic zero-RVA CSettings & ParticleMgr live hot-apply probes
│   ├── phase3_scene_pipeline.cpp      # Scene rendering interceptor & material override
│   ├── fixed_func_manual_uniforms.cpp # Uniform buffer binder
│   ├── hlsl_cbuffer_fastpath.cpp      # Fast-path constant buffer updater
│   └── route_c_*.h/.cpp               # Backward-compatibility shims for legacy callers
├── installer/                         # Standalone Setup Executable Source
│   ├── installer_main.cpp             # Win32 trilingual (ZH/EN/RU) setup GUI, PE version checker, backup/restore
│   └── assets/                        # Embedded resources (dialog backgrounds, icons)
├── shaders/                           # Modern HLSL 4.0 Shaders & Material Scripts
│   ├── hlsl4/                         # DiffPass_ps, SkinnedDiff_ps, RimLit_ps, Fxaa_ps, Bloom, SimpleUI
│   ├── shaders.program
│   ├── Phase3_Scene.program
│   └── RenderScale.material
├── scripts/                           # Build validation, environment check and helper scripts
├── tests/                             # Verification test suites (Phase 1/2/3, Route C, Shaders)
├── build.ps1                          # Builds Plugin_TL2_DX11_Enhance_SSAO.dll via MSVC cl.exe
└── build_installer.ps1                # Compiles TL2_DX11_Enhance_SSAO_Setup.exe with fxc & Win7 PE gatekeepers
```

---

## Building from Source / 编译构建指南

Prerequisites: Windows 10/11 x64, Visual Studio 2022 (MSVC v143) with C++ Desktop Development tools.

### 1. Build Plugin DLL
```powershell
.\build.ps1
# Output: bin\Plugin_TL2_DX11_Enhance_SSAO.dll
```

### 2. Build Standalone Installer
```powershell
.\build_installer.ps1
# Output: bin\TL2_DX11_Enhance_SSAO_Setup.exe
```

---

## Special Thanks / 特别鸣谢

- **mikuro**: For the exceptional open-source Torchlight II packing tools and reverse-engineering foundation for breaking the 2GB VFS limit.
- **THOUGHTCRIME**: Creator of the original Enhanced Retex mod, pioneering the texture remastering of Torchlight II.
