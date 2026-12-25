#pragma once

#include <string>

namespace u9r {

struct Config {
  // false = forward everything to real_glide (nGlide), used for parity checks.
  bool use_d3d11 = true;
  std::wstring real_glide = L"glide2x_nglide.dll";
  // Texture memory reported per TMU (grTexMaxAddress). u9.exe splits it into fixed slots per texture
  // size class (0x5ab9e0); 4 MB (Voodoo2) gives 16 slots per class and the game re-uploads textures
  // every frame in detailed scenes. Above 32 the node pool (2048) is replaced (texture_slots), max 256.
  int texture_memory_mb = 128;

  bool borderless = true;  // Borderless window covering the monitor; false keeps the game's window size.
  // false: sync interval 0 + tearing, cadence from the emulated Voodoo refresh (stock nGlide, best on
  // VRR displays); true: sync interval 1.
  bool vsync = false;
  int fps_limit = 0;  // 0 = the refresh rate the game requests from Glide (60 Hz for u9.exe).
  // [Timing] Game timestep from a high-resolution clock, sampled once per frame (see game_timing).
  bool precise_timestep = true;

  // [Graphics]
  // Sharp: hard-edged texels like Nearest, but texel edges are blended over one screen pixel and
  // minification is bilinear with mip blending (shaders.h sharp_uv), so fine stripes do not crawl when
  // the camera moves; Nearest crawls even up close (tavern stairs, M8).
  enum class Filter { Game, Nearest, Sharp, Bilinear, Anisotropic };
  int msaa = 4;            // Samples per pixel for the 3D scene: 1, 2, 4 or 8.
  int internal_scale = 1;  // SSAA: the 3D scene renders at N x the output size (1..4) and is box-filtered down.
  // [Graphics] RenderScale: 3D scene at this percent of the output size (50..100), scaled up with a
  // Catmull-Rom filter; the UI layer stays at output size. Ignored with InternalScale > 1.
  int render_scale = 100;
  // [Graphics] Taa: temporal anti-aliasing (taa.cpp), sub-pixel jitter + reprojected history. Meant
  // to replace MSAA / InternalScale (MSAA=1, InternalScale=1); needs SeparateUI so the HUD is not jittered.
  bool taa = true;
  float taa_history = 0.94f;  // [Graphics] TaaHistory: history weight on a still image (0.5..0.97; up to 0.08 less in motion).
  bool journal_live = true;   // [Post] JournalLive: the live (paused) world behind the open journal instead of its capture.
  float journal_blur = 5.0f;  // [Post] JournalBlur: blur radius behind an open book, the same everywhere, pixels at 1080p (0 = off).
  float journal_dim = 0.15f;  // [Post] JournalDim: darkening of the world behind the journal (0..1).
  float taa_sharpen = 0.5f;  // [Graphics] TaaSharpen: contrast-adaptive sharpening of the TAA result (0 = off..1).
  // Hor+ widescreen: the game's viewport width follows the display aspect at the 4:3 vertical FOV.
  bool widescreen = true;
  bool separate_ui = true; // HUD/UI in its own non-antialiased layer at output resolution.
  Filter world_filter = Filter::Sharp;
  Filter ui_filter = Filter::Sharp;
  int anisotropy = 16;
  // [Graphics] VoodooDepth: quantize W-buffer depth like the Voodoo's 16-bit W (4.12 float) so
  // near-coplanar decals tie and the later draw wins instead of z-fighting by view angle.
  bool voodoo_depth = true;
  float world_lod_bias = 0.0f;  // Added to the game's LOD bias for 3D textures; negative = sharper.

  // [Post] Fog: the game's table fog (still per fragment in ps_main) gains height falloff (density
  // halves every FogHeight world units above the camera, 0 = flat) and fades geometry fully into fog
  // from FogEdge x far, hiding the far-plane edge.
  bool post_fog = true;
  // [Post] SkyFog: distant fogged geometry takes the color of the sky behind it (0..1); Scattering:
  // sunlit aerial haze, strongest toward the sun (0..2); GodRays: light shafts from the sun (0..2);
  // Bloom: glow around bright parts of the scene (0..2) above BloomThreshold (0..1).
  float sky_fog = 1.0f;
  float scattering = 0.4f;
  float god_rays = 0.6f;
  float bloom = 0.6f;
  float bloom_threshold = 0.65f;
  // [Post] BloomMode: 1 = 13-tap mip chain with tent upsampling (wide, no flicker), 0 = the old two-level blur.
  int bloom_mode = 1;
  float fog_height = 3000.0f;
  // [Post] ActorShadows: sun shadows of characters from a shadow map (0..1 darkening, 0 = off and the
  // game's blob shadow stays); ShadowDistance: actors within this distance of the camera cast them;
  // ShadowSoftness: filter radius in shadow-map texels; ShadowMapSize: 1024..8192 (read at startup).
  float actor_shadows = 0.55f;
  float shadow_distance = 2000.0f;
  float shadow_softness = 1.5f;
  // [Post] ShadowSunAngle: angular diameter of the sun in degrees for contact-hardening shadows (PCSS:
  // sharp where the caster touches the receiver, penumbra growing with the gap); 0.53 is the real sun.
  // 0 = the fixed ShadowSoftness filter.
  float shadow_sun_angle = 0.53f;
  // [Post] ActorSelfShadow: on characters, occluders closer than this (world units toward the sun) are
  // ignored, i.e. no shadow of the body on itself, and no facing shade (0 = both as on scenery).
  float actor_self_shadow = 60.0f;
  // A/B switches for the effects-review fixes (2026-11-14): FxMask (translucent effects skip shadow/AO),
  // ShadowKeepCasters (off-screen casters kept; 0 = 10-second age), SunFacingFar (terrain facing shade
  // past the shadow range), ShadowFogAware (darken only the surface part of fogged pixels).
  // Defaults are the pre-volumetric behavior (0dedcf8), which the user confirmed as working.
  bool fx_mask = true;
  int shadow_map_size = 2048;
  float fog_edge = 0.85f;
  // [Post] SSAO: ambient occlusion from the depth buffer (u9.exe only has per-vertex lighting), over
  // SsaoRadius world units, faded out toward SsaoDistance; SsaoDebug shows the AO term alone.
  bool ssao = true;
  float ssao_radius = 100.0f;
  float ssao_intensity = 1.0f;
  float ssao_distance = 8000.0f;
  bool ssao_debug = false;
  // [Post] SsaoHalfRes: occlusion computed at half the scene resolution and upsampled by depth (AO is
  // low-frequency and blurred anyway); SsaoMaxScreen caps the radius on screen (fraction of the height).
  bool ssao_half_res = false;
  int ssao_mode = 3;  // [Post] SsaoMode: 0 classic, 1 gtao, 2 hbao (NVIDIA HBAO+), 3 xegtao (Intel XeGTAO); 2-3 full resolution.
  // [Post] XeGtaoQuality 0..3 (low, medium, high, ultra: 1/2/3/9 slices) and XeGtaoDenoise passes (0..3).
  int xegtao_quality = 2;
  int xegtao_denoise = 1;
  // [Post] XeGtaoThin: thin-occluder compensation (0..1; 0 = everything solid behind its silhouette,
  // which darkened the sides of the characters' legs); XeGtaoPower: final AO curve (XeGTAO default 2.2).
  float xegtao_thin = 0.7f;
  float xegtao_power = 2.2f;
  // [Post] XeGtaoHistory: weight of XeGTAO's own temporal history with TAA on (0 = off; 0.98 ~ 50 frames,
  // close to XeGTAO's 64-frame noise cycle).
  float xegtao_history = 0.98f;
  float ssao_thickness = 0.7f;  // [Post] SsaoThickness: GTAO thin-occluder compensation (0 = off, 0..4).  // [Post] SsaoMode: gtao (1, horizon-based) or classic (0, hemisphere kernel).
  float ssao_max_screen = 0.5f;
  // [Post] GlobalIllumination: one screen-space diffuse bounce (0 = off, up to 3), gathered over
  // GiRadius world units and faded out toward GiDistance.
  float gi = 1.0f;
  float gi_radius = 400.0f;
  float gi_distance = 8000.0f;
  float gi_sky = 0.5f;  // GiSky: weight of the light from samples that reach the open sky (0..2).
  bool gi_water = true;  // [Post] GiWater: water surfaces receive bounce light (never occlude or emit it).
  // [Post] GiMode: 1 bitmask (visibility-bitmask horizon scan, Therrien et al. 2023, as Blender EEVEE's
  // fast GI; half resolution, own temporal history), 0 classic (12-sample gather at 1/4 resolution).
  int gi_mode = 1;
  // [Post] ShadowFadeStart/End: sun shadows fade out as the gap between caster and receiver along the
  // sun ray grows from start to end (world units; end <= start = no fade).
  float shadow_fade_start = 250.0f, shadow_fade_end = 600.0f;
  // [Post] WaterLook: 2 = near (translucent) water drawn into its own targets (the scene keeps the bed
  // and everything under it) and shaded in the composite: absorption by the real depth, refraction,
  // shore foam; 1 = same targets with the game's own blend (A/B); 0 = the game's blend into the scene.
  int water_look = 2;
  float water_clarity = 1.0f;  // [Post] WaterClarity: absorption scale (lower = clearer water).
  int shore_soft = 1;
  // [Post] GiBlend: multiply (bounce scales the lit color in linear light, keeps contrast) or screen.
  bool gi_blend_multiply = true;  // [Post] ShoreSoft: the water fades into its bed near its screen edge (0 = off).
  float gi_thickness = 60.0f;  // [Post] GiThickness: assumed depth of what the bitmask scan sees (world units).
  float gi_history = 0.9f;     // [Post] GiHistory: weight of the bitmask GI's temporal history with TAA on (0 = off).
  float gi_emissive = 4.0f;  // [Post] GiEmissive: how strongly spells, flames and glows light their surroundings (0 = off).
  bool shadow_on_water = true;  // [Post] ShadowOnWater: water surfaces receive sun cast shadows.
  // [Post] InteriorShadow: indoors, interior surfaces are fully in shadow (no sun through openings).
  bool interior_shadow = false;
  // [Post] IndoorLamps: night lights (house lamps) keep their night range by day while the camera is in an
  // interior (night_lights.cpp); the game gives them zero range from 7:30 to 16:30.
  // [Post] ContactShadows: short screen-space rays toward the sun for detail the shadow map misses
  // (feet, props, folds); ContactShadowLength: ray length in world units.
  bool contact_shadows = false;  // Off by default: the 48-px ray cap thins them near the camera, uncapped they break up (user 2026-11-20).
  float contact_shadow_length = 120.0f;
  bool indoor_lamps = false;
  // [Post] SwampLayer: the swamp's mud layer (water mode 0x16) drawn opaque at every distance (1) instead of
  // the game's per-triangle alpha near the camera (0), whose edge showed as a sawtooth line (gpu_water.cpp).
  bool swamp_layer = true;
  // [Post] PointLights: the game's torches, candles and spells lighting shadowed surfaces per pixel
  // (0 = off, 1 = the game's own intensity, up to 3).
  float point_lights = 1.0f;
  // [Post] Tonemap: bloom and rays added in linear light over the inverse of a tone curve (identity up
  // to ToneKnee, a soft shoulder above), so highlights roll off instead of clipping; Exposure scales it.
  bool tonemap = true;
  float exposure = 1.0f;
  float tone_knee = 0.5f;
  // [Post] Reflections: screen-space reflections on water (0 = off, up to 2), rays up to
  // ReflectionDistance world units, the captured sky where they miss; SunGlint: sun highlight (0..4).
  float reflections = 1.0f;
  float reflection_distance = 3000.0f;
  float sun_glint = 1.0f;
  // [Post] PlanarReflections: the water plane nearest the camera reflects the frame's resident geometry
  // drawn mirrored (parts off screen or hidden included); other water keeps the screen-space rays.
  bool planar_reflections = true;
  float underwater_ssao = 0.0f;  // [Post] UnderwaterSsao: SSAO strength while the camera is under water (0..1).
  // [Post] UnderwaterLook: while the camera is under water, light absorbed with distance
  // (UnderwaterAbsorption, red first) and sun caustics on the ground (UnderwaterCaustics); 0 turns each off.
  bool underwater_look = true;
  float underwater_absorption = 1.0f;
  float underwater_caustics = 1.0f;
  // [Post] UnderwaterShafts: sun shafts under water from the same caustic light (strength, 0 = off).
  float underwater_shafts = 1.0f;
  // [Post] WaterRipples: rings spreading on the water where characters wade or swim (strength, 0 = off).
  float water_ripples = 1.0f;
  // [Post] RainRipples: raindrop rings on the water while it rains (strength, 0 = off); storms also
  // raise the wind waves.
  float rain_ripples = 1.0f;
  // [Post] ForceStorm: test aid, keeps the storm on the Avatar at this intensity (0..1; -1 = the game's
  // own weather). Writes the weather object like SkySweepKey (sky_sweep.cpp); reload a save afterwards.
  float force_storm = -1.0f;
  // [Post] ReflectionScale: SSR and planar reflection targets at 1/n of the render target (1 or 2);
  // at 2 (the old fixed half) the reflections looked low resolution (user 2026-11-19).
  int reflection_scale = 1;
  // [Post] UnderwaterBubbles: air bubbles rising from the Avatar while fully under water (0 = off).
  float underwater_bubbles = 1.0f;
  // [Post] UnderwaterVisibility: view distance fully hazed under water (0 = absorption only); kept
  // inside the object fade-in distance so objects never appear in plain view.
  // [Post] UnderwaterSurface: the water surface seen from below: 0 = none (open water), 1 = Snell's
  // window and Fresnel, 2 = also what stands above the water inside the window.
  int underwater_surface = 2;
  float underwater_visibility = 3500.0f;  // 2500 read as too murky (user 2026-11-19).
  bool trace_post = false;  // [Debug] TracePost: GPU time of the post passes in the log.
  // [Debug] InterpVerify (M17): 1 = replay the tick's world draws at its own camera and diff with the
  // engine's scene; 2 = replay at the previous tick's camera and diff with the previous engine scene.
  int interp_verify = 0;
  bool trace_anim = false;  // [Debug] TraceAnim: texture-frame animation rates (anim.cpp).
  // [Graphics] AnimationRateFix: texture-frame animations (spells, fire, water) at their nominal
  // 15 fps instead of 12.5 (anim.cpp).
  bool animation_rate_fix = true;
  // [Debug] InterpShow: -1 off; 0..100 = show the replay at that interpolation percent between the
  // previous and the current tick instead of the engine-drawn scene (one frame per tick).
  int interp_show = -1;
  bool interp_probe = false;  // [Debug] InterpProbe: GPU cost of re-rendering the resident scene (M17).
  bool trace_lighting = false;  // [Debug] TraceLighting: game vertex relights per second (lighting_budget.cpp).
  // Hotkeys stay off F1-F12 (the HUD item slots) and off everything bound in the game's keymaps
  // (Default.kmp, KEYMAP.NEW): keypad * / -, Scroll Lock, Insert, Home, End are free.
  int post_key = 0;  // [Post] ToggleKey: post-processing on/off (A/B comparisons); off by default (user 2026-11-30).
  int ssao_debug_key = 0;  // [Post] SsaoDebugKey: cycle the post debug views (0x6F = keypad /); off by default.

  // [World] Overrides Options.ini Far/Middle/DungeonClippingPlaneDistance (world units); 0 keeps them.
  int draw_distance = 8000;
  // [World] MiddleClippingPlaneDistance override: objects without the "far" flag (0x55fb40) clip here.
  // Their per-object CPU work dominates long views. 0 = draw_distance.
  int object_distance = 4000;
  // [World] DungeonDistance: DungeonClippingPlaneDistance override; -1 = DrawDistance, 0 = keep
  // Options.ini (the game's sliders leave it at 2000).
  int dungeon_distance = 0;
  // Stretches the game's fog with distance. The game builds its fog table in fixed world units
  // (full at ~5000 regardless of the far plane); 0 = auto: draw_distance / 5000, the game's
  // own top preset, so the fog keeps closing in at the far plane.
  float fog_scale = 0.0f;
  // [World] LodDistanceScale: multiplies the distance at which buildings/objects switch to coarser
  // models (Options.ini LODScale, read with atoi into camera +0x224), tuned for u9.exe's 2000-5000
  // view. 0 = auto: fog_scale (the draw distance factor); 1 = stock. Cheap: x4 kept mesh time.
  float lod_distance_scale = 0.0f;
  // [World] TerrainLodScale: same for terrain cells (0x52bef0: levels at 3072/5120/6144 from the
  // camera). Expensive: full-detail terrain goes through u9.exe's per-triangle path (x4: +25 ms per
  // frame at CellRadius 20, user walk M8); 1 = stock, 0 = LodDistanceScale.
  float terrain_lod_scale = 1.0f;
  // Options.ini LODsFromAvatar override: model LODs follow the Avatar's distance instead of the
  // orbiting camera's, so buildings stop switching models while the Avatar stands still.
  bool lods_from_avatar = true;
  // Options.ini MaxObjCullSize override: beyond CullStartDist, objects whose projected radius
  // (radius * 500 / camera distance, 480-line pixels) is below this are not drawn (0x55fb40). The
  // stock 10 culls ~60 px wide objects at 1440p; 3 drew 43k instead of 26k tris in town. 0 = keep.
  int object_cull_size = 2;
  // Options.ini MaximumPortalRange override: interior spaces (and objects in them, e.g. doors) are
  // drawn only while the camera is this close to one of their portals (0x53c254). 0 = auto: the
  // stock value times fog_scale (the draw distance factor), so doors stop popping as the camera orbits.
  int portal_range = 700;
  // [Performance] CellUnloadBudget: at most this many active map cells are deactivated per frame when
  // they leave the visible set; the rest stay active a few frames longer and go in later frames
  // (cell_cache.cpp). 0 = stock (all at once: 140-230 cells, 15-60 ms on a camera cut).
  int cell_unload_budget = 16;
  // [Performance] CellKeepSeconds / CellKeepMax: leaving cells stay active this long out of view, at most
  // CellKeepMax of them (cell_cache.cpp); 0 = deactivate as soon as the budget allows.
  int cell_keep_seconds = 20;  // User 2026-12-01: no magenta, dialog spikes gone (RE_NOTES §17).
  int cell_keep_max = 48;
  // [Performance] Replace the CRT __ftol (0x710e40, two fldcw per call, ~18% of render time at long
  // draw distances) with SSE3 fisttp. Same truncation and result.
  bool fast_ftol = true;
  // [Performance] MeshFastPath: opaque mesh triangles that need no near-plane clipping go straight to
  // the D3D11 renderer instead of through u9.exe's per-triangle rasterizer path (0x5624e0).
  bool mesh_fast_path = true;
  // [Performance] GpuWater: the water pass 0x560680 (every terrain cell, per triangle on the CPU) runs
  // in a vertex shader over cell geometry kept on the GPU (gpu_water.cpp); near translucent water stays
  // on the engine path.
  bool gpu_water = true;
  // [Performance] GpuMeshes: fast-path meshes wholly in front of the near plane draw from geometry kept
  // on the GPU (gpu_mesh.cpp, vs_res) instead of per-triangle CPU work; needs MeshFastPath (F7 toggles both).
  bool gpu_meshes = true;
  // [Performance] TextureArrays: GPU-resident batches that differ only in their TMU0 texture (same
  // size) sample it from a texture array slice and stay one draw (F8 toggles).
  bool texture_arrays = true;
  // [Performance] LightingBudget: per-frame cap, in the engine's own relight units (0x4d8d10's return,
  // ~0.5 ms per 1000), for relighting geometry that was already lit; the rest waits for the next
  // frames. 0 = stock behavior (a global light change relights ~1000 meshes in one 20-40 ms frame).
  int lighting_budget = 4000;
  // [Performance] CollisionShortcut: shorten collision endpoint walks of objects re-entering the
  // world far from their place (collision_fast.cpp); same contacts as u9.exe.
  bool collision_shortcut = true;
  // [Performance] SoundPumpMs: minimum ms between the extra sound manager updates u9.exe runs after
  // each map cell (de)activation (sound_pump.cpp); 0 = stock (one per cell, ~200 in a camera cut).
  int sound_pump_ms = 4;
  // [World] FadeInMs: objects that start being drawn while wholly inside the screen (newly streamed
  // cells, size/far/portal transitions) fade in with a dither over this many ms instead of popping;
  // objects entering from the screen edges and camera cuts are not faded; visible LOD switches crossfade
  // over the same time (object_fade.cpp). 0 = off (stock pops).
  int fade_in_ms = 300;
  // [World] FarShakeFix: creatures farther than 3000 units from the Avatar request a camera shake with a
  // negative magnitude that u9.exe turns into a full-strength one; with DrawDistance they are awake and
  // shake the camera for seconds (camera_shake.cpp). 1 = ignore those requests.
  bool far_shake_fix = true;
  // [Performance] ResourceSpinUs: microseconds a synchronous resource request and the resource
  // worker poll their events before blocking (resource_spin.cpp). 0 = stock (two thread wake-ups
  // per request, ~3500 requests on a dialog camera switch).
  int resource_spin_us = 200;

  bool overlay = false;       // Frame-time overlay visible at start.
  // Hotkey codes (overlay, post toggle, screenshot, dump): VK | Shift 0x100 | Alt 0x200 |
  // Ctrl 0x400, the game's keymap form; held with exactly those modifiers (core/hotkey.h). Set by the
  // launcher's Controls tab, which keeps them off the game's bindings.
  // [Overlay] ToggleKey (Shift+Insert): frame stats on / off.
  // Defaults use Shift (user 2026-11-30): Shift+Insert/Home/End/Scroll Lock/Pause are bound in
  // neither game keymap, while Ctrl+Insert/Home/End are the game's zoom_reset/camera_in/camera_out.
  int overlay_key = 0x12d;  // Shift+Insert
  int quest_log_key = 0x124;  // [QuestLog] ToggleKey (Shift+Home): quest list and journal (quest_log.cpp); 0 = off.
  int quick_save_key = 0x174;  // [Game] QuickSaveKey (Shift+F5; F1-F12 alone are the belt): quick_save.cpp; 0 = off.
  int quick_load_key = 0x178;  // [Game] QuickLoadKey (Shift+F9); 0 = off.
  int screenshot_key = 0x191;  // [Debug] ScreenshotKey (Shift+Scroll Lock): full-monitor capture to u9r_shots.
  int frame_dump_key = 0;  // [Debug] FrameDumpKey: log every draw batch of the next frame (0x6D = keypad -); off.
  int frame_dump_frames = 1;  // Consecutive frames per F10 press.
  // [Debug] FrameDumpPixelX/Y: the pixel traced after every dump batch, in permille of the screen
  // (from the top left); default the lower middle.
  int frame_dump_px = 500, frame_dump_py = 650;
  // [Debug] FrameDumpPixelRows: trace a column of this many pixels down from there (> 1: written to
  // <game>\u9r_dump_column_N.csv, changes only, plus the post composite at the end).
  int frame_dump_rows = 1;
  bool frame_probe = false;   // [Debug] FrameProbe: F10 dumps also write triangles + images to u9r_probe_N.bin.
  int mesh_path_key = 0;      // Toggle MeshFastPath in game (A/B comparisons); 0 = none.
  int gpu_water_key = 0;      // Toggle GpuWater in game; 0 = none.
  bool renderdoc = false;     // [Debug] RenderDoc: load RenderDoc's x86 hook before the D3D11 device.
  int sky_sweep_key = 0;      // [Debug] SkySweepKey: map the sky by time and weather (sky_sweep.cpp); 0 = none.
  int texture_array_key = 0;  // Toggle TextureArrays in game (A/B: the image must not change); 0 = none.

  bool virtual_cursor = false;  // Remap the game's cursor to a game-resolution virtual cursor.
  double mouse_scale = 0.33;  // Virtual cursor pixels (game resolution) per raw mouse count.
  // [Input] SmoothMouseLook: mouse look turns by the exact cursor motion instead of whole 640x480 UI
  // units (3-4 screen pixels per step at 1440p), so slow turns no longer step.
  bool smooth_mouse_look = true;
  // [Input] DiagonalMovement: forward/backward and sidestep keys held together move diagonally.
  bool diagonal_movement = true;
  bool right_click_block = true;  // [Input] RightClickBlock: the right button raises the shield in combat mode (shield.cpp).
  // [Input] BeltKey1..12: extra key for each HUD belt slot (key code below, no modifiers), turned into
  // F1..F12 before the game reads it (window_input.cpp); 0 = only the F key.
  int belt_keys[12] = {};

  bool trace_glide = false;
  bool trace_input = false;
  bool trace_input_cursor = false;  // TraceInput=2: also every cursor read/warp and mouse move.
  bool trace_present = false;
  bool trace_camera = false;  // Log u9.exe camera viewport/FOV setup calls.
  bool trace_frames = false;  // Per-frame CSV of engine phases, waits and IO (u9r_frames.csv).
  int benchmark = 0;  // [Debug] Benchmark: unattended camera route, then exit (bench.cpp); forces TraceFrames.
  bool trace_follow = false;  // [Debug] TraceFollow: follow camera state per frame to u9r_follow.csv (follow_trace.cpp).
  bool trace_world_gpu = false;  // [Debug] TraceWorldGpu: geometry residency and water/draw cost (world_probe.cpp).
  bool trace_shadows = false;  // [Debug] TraceShadows: actor shadow map state every 2 s (shadows.cpp).
  bool trace_set_group = false;  // [Debug] TraceSetGroup: engine callers of the rasterizer set_group in frame dumps.
  bool watch_camera_clip = false;  // [Debug] WatchCameraClip: hardware write watch on the camera far/middle (draw_distance.cpp).
  bool trace_pops = false;  // [Debug] TracePops: object visibility/LOD transitions to u9r_pops.csv (pop_trace.cpp).
  int crash_dump = 1;  // [Debug] CrashDump: minidump on a fatal exception (0 off, 1 small, 2 full memory).
  int dump_key = 0x113;  // [Debug] DumpKey: full-memory snapshot of the live process (Shift+Pause); 0 = off.
  int collision_debug_key = 0;  // [Debug] CollisionDebugKey: engine collision log for the NPC nearest the Avatar (actor_height.cpp).
  // [Game] NpcPlacementFix: NPC moves to a destination accept ground only up to their walking step above it (npc_placement.cpp).
  bool npc_placement_fix = true;
  bool sail_crash_guard = true;
  bool prisoner_fix = true;  // [Game] PrisonerFix: Bane (Destard) is placed on open floor instead of inside a rock.
  // [Game] BindRitualRangeFix: no spell-binding ritual from an area activation or with the Avatar away (bind_ritual.cpp).
  bool bind_ritual_range_fix = true;
  int area_music_hold_ms = 45000;  // [Game] AreaMusicHoldMs: area music lingers after the last region (music.cpp).
  int parry_window_ms = 300;  // [Game] ParryWindowMs: hits this soon after raising the shield are always blocked; 0 = off.
  int block_bonus = 0;   // [Game] BlockBonus: percent points added to the number of the Avatar's shield (shield.cpp).
  int respawn_chance = 100;  // [World] RespawnChance: percent of the original chance of the monster generators (respawn.cpp).
  bool damage_numbers = true;  // [Overlay] DamageNumbers: damage dealt and taken by the Avatar (damage_numbers.cpp).
  bool orb_target_fix = true;  // [Game] OrbTargetFix: Deceit face block hit by the statue orb at high frame rates (orb_target.cpp).
  bool reequip_shield = true;  // [Game] ReequipShield: a shield taken off for a bow or two-handed weapon comes back (shield.cpp).
  bool block_absorb = true;  // [Game] BlockAbsorb: that number is the share of the damage taken, not the chance to stop it all.
  int area_music_resume_s = 120;  // [Game] AreaMusicResumeSeconds: re-entering resumes instead of restarting.
  int collision_debug_rise = 0;  // [Debug] CollisionDebugRise: first NPC rising >= N units becomes the collision debug actor.
  bool trace_avatar_move = false;  // [Debug] TraceAvatarMove: engine collision log and state changes for the Avatar (actor_height.cpp).
  int trace_npc = 0;  // [Debug] TraceNpc: NPC record number whose placements npc_placement.cpp logs in full; 0 = off.
  int trace_actor_height = 0;  // [Debug] TraceActorHeight: minimum NPC rise (world units) to log (actor_height.cpp); 0 = off.
  int actor_check_s = 0;  // [Debug] ActorCheck: seconds between actor consistency scans (actor_check.cpp); 0 = off.
  bool memory_map = false;  // [Debug] MemoryMap: address space by owner with each memory line (memory_log.cpp).
  int memory_log_s = 60;  // [Debug] MemoryLog: seconds between memory lines (memory_log.cpp); 0 = off.
  bool trace_cursor = false;  // [Debug] TraceCursor: free cursor, input mode and UI x range changes (camera_patch.cpp).
  bool trace_rest = false;  // [Debug] TraceRest: bed rest, heals of the Avatar, game time speed (rest_trace.cpp).
  bool trace_hits = false;  // [Debug] TraceHits: projectile hits on puzzle targets and their trigger scripts (hit_trace.cpp).
  bool trace_quest = false;  // [Debug] TraceQuest: Spirituality mantra prompt chain (quest_trace.cpp).
  bool trace_music = false;  // [Debug] TraceMusic: music requests, node list and combat music state (music.cpp).
  bool trace_journal = false;  // [Debug] TraceJournal: modal gump open/close, mouse and key events it gets (camera_patch.cpp).
  bool trace_conversation = false;  // [Debug] TraceConversation: conversation/freeze state changes (strafe.cpp).
  bool verify_collision = false;  // [Debug] VerifyCollision: CollisionShortcut checked against the stock swap (collision_fast.cpp).
  bool verify_mesh_path = false;  // Draw meshes the original way and log how the fast path would differ.
  double trace_interval_s = 5.0;
  // [World] InteriorFollowsAvatar: the Avatar's room is drawn while the camera is near him (interior_view.cpp).
  bool interior_follows_avatar = true;
  bool trace_spaces = false;  // [Debug] TraceSpaces: interior objects near the camera culled by the portal test (space_trace.cpp).
  int trace_startup_s = 0;  // [Debug] TraceStartup: sample the main thread for the first N s (frame_trace.cpp).
  int trace_sample_after_ms = 20;  // TraceFrames stack samples once a frame is this old; 0 = every frame.
};

// Loads u9revival.ini from the game directory; missing keys keep defaults.
const Config& config();
void reload_post_config();  // Re-reads the [Post] tuning values (fog/SSAO numbers) from the INI.

} // namespace u9r
