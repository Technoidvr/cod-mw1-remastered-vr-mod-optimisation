# Changelog — OptiLord MWR

All notable changes in **OptiLord MWR** (maintained by **TechnoidVR**, based on **MWR VR Beta 11** by **[lesan0622](https://github.com/lesan0622/MWR-VR)** and **Overlord VR** by **[Aeka0](https://github.com/Aeka0/Overlord)**) are documented below.

---

## [0.1.0] — OptiLord MWR (Full Performance & Gameplay Port on MWR VR Beta 11)

### Compilation, Memory & D3D11 CPU Hot-Path Optimizations
- Enabled AVX2 speed optimization flags (`/O2 /Oi /Ot /Ob3 /Gw /arch:AVX2`) for Release x64 (`v145`).
- Added `lazy_storage.hpp` (`lazy_box`, `lazy_array`) to move large `thread_local` diagnostic/probe arrays out of per-thread TLS templates.
- Ported D3D11 backend hot-path optimizations: `watched_resources` seqlock table + `cache.foreign` negative cache + SRV stage masks in `engine_stereo_eye_resources.cpp`; COM validation cache & conditional draw-list census in `engine_stereo_owner_pass.cpp`; `validation_scope` in `engine_stereo_dynamic_arena.*`; lock-free target snapshots & post-bootstrap bypass in `engine_stereo_renderer.cpp`; zero-observer fast paths in `engine_stereo_resource_ops.cpp`; open-addressing pointer caches; single-`CommandList` spatial panel rendering; cached file sizes + mutex in `database.cpp`.
- Streamlined Lua/GSC scripts (`killfeed/__init__.lua`, `killfeed_ducking.gsc`, `vr_gameplay/__init__.lua`).

### OpenXR Head-Tracking Sync, DXVK Alignment & Pacing
- Ported staged `head_pose_bridge` handoff synced with `engine_stereo_bridge` (`stage_tracking_pose()`, `promote_staged_pose()`, `clear_staged_pose()`) so queued frames do not overwrite the active camera pose on minor FPS drops.
- Added elapsed-time guard (`>= max(50 ms, 4 * predictedDisplayPeriod)`) for `pending_presents >= 4` when `SyncInterval = 0`.
- Aligned OpenXR `try_arm_native()` copy-ring with `RGBA16F` when running DXVK/Vulkan, prioritized `R11G11B10_FLOAT` on native D3D11, added `XR_EXT_performance_settings`, lock-free `prepare_frame()` / `head_pose_bridge::is_enabled()`, `timeBeginPeriod(1)`, and avoided `ABOVE_NORMAL` process/thread elevation that could starve DXVK Vulkan workers.
- Ported conditional `map_patches.cpp` patching, `scheduler::loop()` phase staggering, O(1) `entity_index[4000]` lookup in `ladder_scene.cpp`, cached `Dvar_FindVar` checks, and `500 ms` stick locomotion hitch tolerance in `controller_locomotion.hpp`.

### GPU Performance & Launcher Settings (9 Languages)
- Exposed **`vr_renderScale`** (50%–120%), **`vr_sharpening`** (AMD FidelityFX CAS, 0%–100%), **`vr_hiddenAreaMesh`** (`XR_KHR_visibility_mask`), and preserved **`vr_scopeRenderMode`** (`on`, `thermal_only`, `off`) in Launcher → Basics → Performance across all 9 locales.

### VR Gameplay: Dual Shoulder Holsters, Trigger Zones & Multi-Zone Haptics
- Ported independent **`left_back` / `right_back`** shoulder holsters with **`vr_holsterBackWidth`** (0.10–0.40 m, default 0.20 m) across all 9 launcher locales while preserving `vr_pistolHolsterSide`, LIFO overflow order, and `air_support.cpp` AC-130 compatibility.
- Added 3-pass holster hit/draw resolution (`resolve_holster_hit`, `resolve_holster_draw`), `check_release()`, `trigger_reload_reach`, `world_interaction.cpp` retention hysteresis (`+0.35 m / +8°` alongside `riding::shift`), and distinct per-zone hover readiness haptics (`zone_readiness`).

### Installer & Diagnostics
- Updated `build_installer.py` and `Installer.cs` to ship `version.json`, manifest-tracked clean upgrades/uninstalls, and versioned `OptiLord-MWR-v0.1.0-Setup.exe` / `OptiLord-MWR-v0.1.0.zip`.
- Added A/B capture tools (`tools/compare_region_captures.py`, `pairs.csv` in `analyze_region_capture.py`, `LOD_TEST_FR.md`, `OPTIMISATIONS_OPTILORD.md`).
