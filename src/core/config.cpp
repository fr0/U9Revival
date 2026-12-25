#include "core/config.h"

#include <windows.h>

#include <algorithm>
#include <cwchar>

namespace u9r {
namespace {

void ini_path(wchar_t (&path)[MAX_PATH]) {
  GetModuleFileNameW(nullptr, path, MAX_PATH);
  wchar_t* slash = wcsrchr(path, L'\\');
  if (!slash) return;
  const size_t room = MAX_PATH - (slash + 1 - path);
  // One-time migration from the pre-rename name (U9Remaster); MoveFile fails harmlessly once done.
  wchar_t old_path[MAX_PATH];
  wcscpy_s(old_path, path);
  wcscpy_s(old_path + (slash + 1 - path), room, L"u9remaster.ini");
  wcscpy_s(slash + 1, room, L"u9revival.ini");
  MoveFileW(old_path, path);
}

// Graphics presets were removed (M22): every effect reads its own key. An INI still naming one (`[Post]
// Preset` Low / Medium / High, or 1-3) gets that preset's values written into the keys it controlled
// and the key deleted, so the image does not change. The launcher does the same (options.cpp).
void migrate_preset(const wchar_t* path) {
  wchar_t buf[32];
  GetPrivateProfileStringW(L"Post", L"Preset", L"", buf, 32, path);
  if (!buf[0]) return;
  int p = 0;
  const wchar_t* names[] = {L"Custom", L"Low", L"Medium", L"High"};
  for (int i = 0; i < 4; ++i)
    if (_wcsicmp(buf, names[i]) == 0) p = i;
  if (buf[0] >= L'0' && buf[0] <= L'3' && !buf[1]) p = buf[0] - L'0';
  if (p > 0) {
    const bool low = p == 1, high = p == 3;
    WritePrivateProfileStringW(L"Post", L"SSAO", low ? L"0" : L"1", path);
    WritePrivateProfileStringW(L"Post", L"SsaoHalfRes", high ? L"0" : L"1", path);
    WritePrivateProfileStringW(L"Post", L"GlobalIllumination", high ? L"1.5" : L"0", path);
    WritePrivateProfileStringW(L"Post", L"Reflections", low ? L"0" : L"1", path);
    WritePrivateProfileStringW(L"Post", L"UnderwaterCaustics", low ? L"0" : L"1", path);
    WritePrivateProfileStringW(L"Post", L"UnderwaterShafts", low ? L"0" : L"1", path);
  }
  WritePrivateProfileStringW(L"Post", L"Preset", nullptr, path);
}

// [Post] tuning values, re-read in game by reload_post_config.
// A key code ("0x2D" or "45"); out of range keeps the default. 0 = none.
int read_key(const wchar_t* section, const wchar_t* key, int def, const wchar_t* path, int max = 0x7ff) {
  wchar_t buf[32];
  GetPrivateProfileStringW(section, key, L"", buf, 32, path);
  if (!buf[0]) return def;
  const long v = wcstol(buf, nullptr, 0);
  return v >= 0 && v <= max ? int(v) : def;
}

void load_post(Config& c, const wchar_t* path) {
  wchar_t buf[MAX_PATH];
  // [Graphics] key, but re-read with the post tuning so it can be adjusted in game.
  GetPrivateProfileStringW(L"Graphics", L"TaaSharpen", L"0.5", buf, MAX_PATH, path);
  c.taa_sharpen = std::clamp(float(_wtof(buf)), 0.0f, 1.0f);
  c.journal_live = GetPrivateProfileIntW(L"Post", L"JournalLive", 1, path) != 0;
  GetPrivateProfileStringW(L"Post", L"JournalBlur", L"5", buf, MAX_PATH, path);
  c.journal_blur = std::clamp(float(_wtof(buf)), 0.0f, 32.0f);
  GetPrivateProfileStringW(L"Post", L"JournalDim", L"0.15", buf, MAX_PATH, path);
  c.journal_dim = std::clamp(float(_wtof(buf)), 0.0f, 1.0f);
  GetPrivateProfileStringW(L"Post", L"FogHeight", L"3000", buf, MAX_PATH, path);
  c.fog_height = std::max(float(_wtof(buf)), 0.0f);
  GetPrivateProfileStringW(L"Post", L"FogEdge", L"0.85", buf, MAX_PATH, path);
  c.fog_edge = std::clamp(float(_wtof(buf)), 0.0f, 1.0f);
  GetPrivateProfileStringW(L"Post", L"SsaoMode", L"xegtao", buf, MAX_PATH, path);
  c.ssao_mode = _wcsicmp(buf, L"classic") == 0 || _wcsicmp(buf, L"0") == 0 ? 0
                : _wcsicmp(buf, L"hbao") == 0                             ? 2
                : _wcsicmp(buf, L"xegtao") == 0                           ? 3
                                                                          : 1;
  c.xegtao_quality = std::clamp(int(GetPrivateProfileIntW(L"Post", L"XeGtaoQuality", 2, path)), 0, 3);
  c.xegtao_denoise = std::clamp(int(GetPrivateProfileIntW(L"Post", L"XeGtaoDenoise", 1, path)), 0, 3);
  GetPrivateProfileStringW(L"Post", L"XeGtaoThin", L"0.7", buf, MAX_PATH, path);
  c.xegtao_thin = std::clamp(float(_wtof(buf)), 0.0f, 1.0f);
  GetPrivateProfileStringW(L"Post", L"XeGtaoPower", L"2.2", buf, MAX_PATH, path);
  c.xegtao_power = std::clamp(float(_wtof(buf)), 0.5f, 4.0f);
  GetPrivateProfileStringW(L"Post", L"XeGtaoHistory", L"0.98", buf, MAX_PATH, path);
  c.xegtao_history = std::clamp(float(_wtof(buf)), 0.0f, 0.98f);
  GetPrivateProfileStringW(L"Post", L"SsaoThickness", L"0.7", buf, MAX_PATH, path);
  c.ssao_thickness = std::clamp(float(_wtof(buf)), 0.0f, 4.0f);
  GetPrivateProfileStringW(L"Post", L"SsaoRadius", L"100", buf, MAX_PATH, path);
  c.ssao_radius = std::clamp(float(_wtof(buf)), 1.0f, 1000.0f);
  GetPrivateProfileStringW(L"Post", L"SsaoIntensity", L"1", buf, MAX_PATH, path);
  c.ssao_intensity = std::clamp(float(_wtof(buf)), 0.0f, 1.0f);
  GetPrivateProfileStringW(L"Post", L"SsaoDistance", L"8000", buf, MAX_PATH, path);
  c.ssao_distance = std::max(float(_wtof(buf)), 1.0f);
  c.ssao_half_res = GetPrivateProfileIntW(L"Post", L"SsaoHalfRes", 0, path) != 0;
  GetPrivateProfileStringW(L"Post", L"SkyFog", L"1", buf, MAX_PATH, path);
  c.sky_fog = std::clamp(float(_wtof(buf)), 0.0f, 1.0f);
  GetPrivateProfileStringW(L"Post", L"Scattering", L"0.4", buf, MAX_PATH, path);
  c.scattering = std::clamp(float(_wtof(buf)), 0.0f, 2.0f);
  GetPrivateProfileStringW(L"Post", L"GodRays", L"0.6", buf, MAX_PATH, path);
  c.god_rays = std::clamp(float(_wtof(buf)), 0.0f, 2.0f);
  GetPrivateProfileStringW(L"Post", L"ActorShadows", L"0.7", buf, MAX_PATH, path);
  c.actor_shadows = std::clamp(float(_wtof(buf)), 0.0f, 1.0f);
  GetPrivateProfileStringW(L"Post", L"ShadowDistance", L"3500", buf, MAX_PATH, path);
  c.shadow_distance = std::clamp(float(_wtof(buf)), 200.0f, 8000.0f);
  GetPrivateProfileStringW(L"Post", L"ShadowFadeStart", L"250", buf, MAX_PATH, path);
  c.shadow_fade_start = std::clamp(float(_wtof(buf)), 0.0f, 16000.0f);
  GetPrivateProfileStringW(L"Post", L"ShadowFadeEnd", L"600", buf, MAX_PATH, path);
  c.shadow_fade_end = std::clamp(float(_wtof(buf)), 0.0f, 16000.0f);
  GetPrivateProfileStringW(L"Post", L"ShadowSoftness", L"3", buf, MAX_PATH, path);
  c.shadow_softness = std::clamp(float(_wtof(buf)), 0.0f, 8.0f);
  GetPrivateProfileStringW(L"Post", L"ShadowSunAngle", L"0.53", buf, MAX_PATH, path);
  c.shadow_sun_angle = std::clamp(float(_wtof(buf)), 0.0f, 10.0f);
  GetPrivateProfileStringW(L"Post", L"ActorSelfShadow", L"60", buf, MAX_PATH, path);
  c.actor_self_shadow = std::clamp(float(_wtof(buf)), 0.0f, 500.0f);
  c.fx_mask = GetPrivateProfileIntW(L"Post", L"FxMask", 1, path) != 0;
  GetPrivateProfileStringW(L"Post", L"Bloom", L"0.6", buf, MAX_PATH, path);
  c.bloom = std::clamp(float(_wtof(buf)), 0.0f, 2.0f);
  GetPrivateProfileStringW(L"Post", L"BloomThreshold", L"0.65", buf, MAX_PATH, path);
  c.bloom_threshold = std::clamp(float(_wtof(buf)), 0.0f, 0.99f);
  c.bloom_mode = GetPrivateProfileIntW(L"Post", L"BloomMode", 1, path) != 0 ? 1 : 0;
  GetPrivateProfileStringW(L"Post", L"SsaoMaxScreen", L"0.5", buf, MAX_PATH, path);
  c.ssao_max_screen = std::clamp(float(_wtof(buf)), 0.01f, 1.0f);
  GetPrivateProfileStringW(L"Post", L"GlobalIllumination", L"1.5", buf, MAX_PATH, path);
  c.gi = std::clamp(float(_wtof(buf)), 0.0f, 3.0f);
  GetPrivateProfileStringW(L"Post", L"GiRadius", L"1400", buf, MAX_PATH, path);
  c.gi_radius = std::clamp(float(_wtof(buf)), 10.0f, 4000.0f);
  GetPrivateProfileStringW(L"Post", L"GiDistance", L"8000", buf, MAX_PATH, path);
  c.gi_distance = std::clamp(float(_wtof(buf)), 100.0f, 100000.0f);
  c.gi_water = GetPrivateProfileIntW(L"Post", L"GiWater", 1, path) != 0;
  c.water_look = std::clamp(int(GetPrivateProfileIntW(L"Post", L"WaterLook", 2, path)), 0, 2);
  c.shore_soft = GetPrivateProfileIntW(L"Post", L"ShoreSoft", 1, path) != 0 ? 1 : 0;
  GetPrivateProfileStringW(L"Post", L"GiBlend", L"multiply", buf, MAX_PATH, path);
  c.gi_blend_multiply = _wcsicmp(buf, L"screen") != 0;
  GetPrivateProfileStringW(L"Post", L"WaterClarity", L"1", buf, MAX_PATH, path);
  c.water_clarity = std::clamp(float(_wtof(buf)), 0.05f, 10.0f);
  GetPrivateProfileStringW(L"Post", L"GiMode", L"bitmask", buf, MAX_PATH, path);
  c.gi_mode = _wcsicmp(buf, L"classic") == 0 ? 0 : 1;
  GetPrivateProfileStringW(L"Post", L"GiThickness", L"60", buf, MAX_PATH, path);
  c.gi_thickness = std::clamp(float(_wtof(buf)), 1.0f, 1000.0f);
  GetPrivateProfileStringW(L"Post", L"GiHistory", L"0.9", buf, MAX_PATH, path);
  c.gi_history = std::clamp(float(_wtof(buf)), 0.0f, 0.98f);
  GetPrivateProfileStringW(L"Post", L"GiEmissive", L"10", buf, MAX_PATH, path);
  c.gi_emissive = std::clamp(float(_wtof(buf)), 0.0f, 16.0f);
  c.shadow_on_water = GetPrivateProfileIntW(L"Post", L"ShadowOnWater", 1, path) != 0;
  c.interior_shadow = GetPrivateProfileIntW(L"Post", L"InteriorShadow", 0, path) != 0;
  c.contact_shadows = GetPrivateProfileIntW(L"Post", L"ContactShadows", 0, path) != 0;
  GetPrivateProfileStringW(L"Post", L"ContactShadowLength", L"120", buf, MAX_PATH, path);
  c.contact_shadow_length = std::clamp(float(_wtof(buf)), 5.0f, 300.0f);
  c.indoor_lamps = GetPrivateProfileIntW(L"Post", L"IndoorLamps", 0, path) != 0;
  c.swamp_layer = GetPrivateProfileIntW(L"Post", L"SwampLayer", 1, path) != 0;
  GetPrivateProfileStringW(L"Post", L"PointLights", L"0", buf, MAX_PATH, path);
  c.point_lights = std::clamp(float(_wtof(buf)), 0.0f, 3.0f);
  GetPrivateProfileStringW(L"Post", L"GiSky", L"0.5", buf, MAX_PATH, path);
  c.gi_sky = std::clamp(float(_wtof(buf)), 0.0f, 2.0f);
  c.tonemap = GetPrivateProfileIntW(L"Post", L"Tonemap", 1, path) != 0;
  GetPrivateProfileStringW(L"Post", L"Exposure", L"1", buf, MAX_PATH, path);
  c.exposure = std::clamp(float(_wtof(buf)), 0.25f, 4.0f);
  GetPrivateProfileStringW(L"Post", L"ToneKnee", L"0.5", buf, MAX_PATH, path);
  c.tone_knee = std::clamp(float(_wtof(buf)), 0.1f, 0.9f);
  GetPrivateProfileStringW(L"Post", L"Reflections", L"1", buf, MAX_PATH, path);
  c.reflections = std::clamp(float(_wtof(buf)), 0.0f, 2.0f);
  GetPrivateProfileStringW(L"Post", L"ReflectionDistance", L"3000", buf, MAX_PATH, path);
  c.reflection_distance = std::clamp(float(_wtof(buf)), 100.0f, 20000.0f);
  GetPrivateProfileStringW(L"Post", L"SunGlint", L"1", buf, MAX_PATH, path);
  c.sun_glint = std::clamp(float(_wtof(buf)), 0.0f, 4.0f);
  c.planar_reflections = GetPrivateProfileIntW(L"Post", L"PlanarReflections", 1, path) != 0;
  GetPrivateProfileStringW(L"Post", L"UnderwaterSsao", L"0", buf, MAX_PATH, path);
  c.underwater_ssao = std::clamp(float(_wtof(buf)), 0.0f, 1.0f);
  c.underwater_look = GetPrivateProfileIntW(L"Post", L"UnderwaterLook", 1, path) != 0;
  GetPrivateProfileStringW(L"Post", L"UnderwaterAbsorption", L"1", buf, MAX_PATH, path);
  c.underwater_absorption = std::clamp(float(_wtof(buf)), 0.0f, 4.0f);
  GetPrivateProfileStringW(L"Post", L"UnderwaterCaustics", L"1", buf, MAX_PATH, path);
  c.underwater_caustics = std::clamp(float(_wtof(buf)), 0.0f, 3.0f);
  GetPrivateProfileStringW(L"Post", L"UnderwaterShafts", L"1", buf, MAX_PATH, path);
  c.underwater_shafts = std::clamp(float(_wtof(buf)), 0.0f, 3.0f);
  c.reflection_scale = std::clamp(int(GetPrivateProfileIntW(L"Post", L"ReflectionScale", 1, path)), 1, 2);
  GetPrivateProfileStringW(L"Post", L"WaterRipples", L"1", buf, MAX_PATH, path);
  c.water_ripples = std::clamp(float(_wtof(buf)), 0.0f, 3.0f);
  GetPrivateProfileStringW(L"Post", L"RainRipples", L"1", buf, MAX_PATH, path);
  c.rain_ripples = std::clamp(float(_wtof(buf)), 0.0f, 3.0f);
  GetPrivateProfileStringW(L"Post", L"ForceStorm", L"-1", buf, MAX_PATH, path);
  c.force_storm = std::clamp(float(_wtof(buf)), -1.0f, 1.0f);
  GetPrivateProfileStringW(L"Post", L"UnderwaterBubbles", L"1", buf, MAX_PATH, path);
  c.underwater_bubbles = std::clamp(float(_wtof(buf)), 0.0f, 3.0f);
  GetPrivateProfileStringW(L"Post", L"UnderwaterVisibility", L"3500", buf, MAX_PATH, path);
  c.underwater_visibility = std::clamp(float(_wtof(buf)), 0.0f, 20000.0f);
  c.underwater_surface = std::clamp(int(GetPrivateProfileIntW(L"Post", L"UnderwaterSurface", 2, path)), 0, 2);
}

Config load() {
  wchar_t path[MAX_PATH];
  ini_path(path);
  migrate_preset(path);

  Config c;
  c.trace_glide = GetPrivateProfileIntW(L"Debug", L"TraceGlide", c.trace_glide, path) != 0;
  {
    const int level = GetPrivateProfileIntW(L"Debug", L"TraceInput", c.trace_input ? 1 : 0, path);
    c.trace_input = level != 0;
    c.trace_input_cursor = level >= 2;
  }
  c.trace_present = GetPrivateProfileIntW(L"Debug", L"TracePresent", c.trace_present, path) != 0;
  c.trace_camera = GetPrivateProfileIntW(L"Debug", L"TraceCamera", c.trace_camera, path) != 0;
  c.trace_frames = GetPrivateProfileIntW(L"Debug", L"TraceFrames", c.trace_frames, path) != 0;
  c.trace_post = GetPrivateProfileIntW(L"Debug", L"TracePost", c.trace_post, path) != 0;
  c.animation_rate_fix = GetPrivateProfileIntW(L"Graphics", L"AnimationRateFix", c.animation_rate_fix, path) != 0;
  c.trace_anim = GetPrivateProfileIntW(L"Debug", L"TraceAnim", c.trace_anim, path) != 0;
  c.interp_verify = GetPrivateProfileIntW(L"Debug", L"InterpVerify", c.interp_verify, path);
  c.interp_show = std::clamp(int(GetPrivateProfileIntW(L"Debug", L"InterpShow", c.interp_show, path)), -1, 100);
  c.interp_probe = GetPrivateProfileIntW(L"Debug", L"InterpProbe", c.interp_probe, path) != 0;
  c.trace_lighting = GetPrivateProfileIntW(L"Debug", L"TraceLighting", c.trace_lighting, path) != 0;
  c.trace_interval_s = GetPrivateProfileIntW(L"Debug", L"TraceIntervalSeconds", 5, path);
  if (c.trace_interval_s < 1) c.trace_interval_s = 1;
  c.interior_follows_avatar = GetPrivateProfileIntW(L"World", L"InteriorFollowsAvatar", c.interior_follows_avatar, path) != 0;
  c.trace_spaces = GetPrivateProfileIntW(L"Debug", L"TraceSpaces", 0, path) != 0;
  c.trace_startup_s = std::clamp(int(GetPrivateProfileIntW(L"Debug", L"TraceStartup", 0, path)), 0, 300);
  c.trace_sample_after_ms = std::max(0, int(GetPrivateProfileIntW(L"Debug", L"TraceSampleAfterMs", 20, path)));

  wchar_t buf[MAX_PATH];
  GetPrivateProfileStringW(L"Glide", L"Renderer", L"d3d11", buf, MAX_PATH, path);
  c.use_d3d11 = _wcsicmp(buf, L"passthrough") != 0;
  GetPrivateProfileStringW(L"Glide", L"RealDll", c.real_glide.c_str(), buf, MAX_PATH, path);
  c.real_glide = buf;
  c.texture_memory_mb = std::clamp<int>(GetPrivateProfileIntW(L"Glide", L"TextureMemoryMB", c.texture_memory_mb, path), 2, 256);

  c.borderless = GetPrivateProfileIntW(L"Display", L"Borderless", c.borderless, path) != 0;
  c.vsync = GetPrivateProfileIntW(L"Display", L"VSync", c.vsync, path) != 0;
  c.fps_limit = GetPrivateProfileIntW(L"Display", L"FpsLimit", c.fps_limit, path);
  c.precise_timestep = GetPrivateProfileIntW(L"Timing", L"PreciseTimestep", c.precise_timestep, path) != 0;
  c.msaa = GetPrivateProfileIntW(L"Graphics", L"MSAA", c.msaa, path);
  if (c.msaa != 1 && c.msaa != 2 && c.msaa != 4 && c.msaa != 8) c.msaa = 1;
  c.internal_scale = std::clamp<int>(GetPrivateProfileIntW(L"Graphics", L"InternalScale", c.internal_scale, path), 1, 4);
  c.render_scale = std::clamp<int>(GetPrivateProfileIntW(L"Graphics", L"RenderScale", c.render_scale, path), 50, 100);
  c.taa = GetPrivateProfileIntW(L"Graphics", L"Taa", c.taa, path) != 0;
  GetPrivateProfileStringW(L"Graphics", L"TaaHistory", L"0.94", buf, MAX_PATH, path);
  c.taa_history = std::clamp(float(_wtof(buf)), 0.5f, 0.97f);
  c.widescreen = GetPrivateProfileIntW(L"Graphics", L"Widescreen", c.widescreen, path) != 0;
  c.separate_ui = GetPrivateProfileIntW(L"Graphics", L"SeparateUI", c.separate_ui, path) != 0;
  auto filter = [&](const wchar_t* key) {
    GetPrivateProfileStringW(L"Graphics", key, L"sharp", buf, MAX_PATH, path);
    if (_wcsicmp(buf, L"nearest") == 0) return Config::Filter::Nearest;
    if (_wcsicmp(buf, L"sharp") == 0) return Config::Filter::Sharp;
    if (_wcsicmp(buf, L"bilinear") == 0) return Config::Filter::Bilinear;
    if (_wcsicmp(buf, L"anisotropic") == 0) return Config::Filter::Anisotropic;
    return Config::Filter::Game;
  };
  c.world_filter = filter(L"WorldFilter");
  c.ui_filter = filter(L"UIFilter");
  c.voodoo_depth = GetPrivateProfileIntW(L"Graphics", L"VoodooDepth", c.voodoo_depth, path) != 0;
  c.anisotropy = std::clamp<int>(GetPrivateProfileIntW(L"Graphics", L"Anisotropy", c.anisotropy, path), 1, 16);
  GetPrivateProfileStringW(L"Graphics", L"WorldLodBias", L"0", buf, MAX_PATH, path);
  c.world_lod_bias = std::clamp(float(_wtof(buf)), -4.0f, 4.0f);
  c.draw_distance = std::clamp<int>(GetPrivateProfileIntW(L"World", L"DrawDistance", c.draw_distance, path), 0, 1000000);
  c.object_distance = std::clamp<int>(GetPrivateProfileIntW(L"World", L"ObjectDistance", c.object_distance, path), 0, 1000000);
  c.dungeon_distance = std::clamp<int>(int(GetPrivateProfileIntW(L"World", L"DungeonDistance", c.dungeon_distance, path)), -1, 1000000);
  c.lods_from_avatar = GetPrivateProfileIntW(L"World", L"LODsFromAvatar", c.lods_from_avatar, path) != 0;
  c.object_cull_size = std::max(0, int(GetPrivateProfileIntW(L"World", L"ObjectCullSize", c.object_cull_size, path)));
  c.portal_range = std::max(0, int(GetPrivateProfileIntW(L"World", L"PortalRange", c.portal_range, path)));
  c.fast_ftol = GetPrivateProfileIntW(L"Performance", L"FastFtol", c.fast_ftol, path) != 0;  c.mesh_fast_path = GetPrivateProfileIntW(L"Performance", L"MeshFastPath", c.mesh_fast_path, path) != 0;
  c.gpu_water = GetPrivateProfileIntW(L"Performance", L"GpuWater", c.gpu_water, path) != 0;
  c.gpu_meshes = GetPrivateProfileIntW(L"Performance", L"GpuMeshes", c.gpu_meshes, path) != 0;
  c.texture_arrays = GetPrivateProfileIntW(L"Performance", L"TextureArrays", c.texture_arrays, path) != 0;
  c.cell_unload_budget = std::max(0, int(GetPrivateProfileIntW(L"Performance", L"CellUnloadBudget", c.cell_unload_budget, path)));
  c.cell_keep_seconds = std::clamp(int(GetPrivateProfileIntW(L"Performance", L"CellKeepSeconds", c.cell_keep_seconds, path)), 0, 300);
  c.cell_keep_max = std::clamp(int(GetPrivateProfileIntW(L"Performance", L"CellKeepMax", c.cell_keep_max, path)), 0, 1000);
  c.lighting_budget = std::max(0, int(GetPrivateProfileIntW(L"Performance", L"LightingBudget", c.lighting_budget, path)));
  c.collision_shortcut = GetPrivateProfileIntW(L"Performance", L"CollisionShortcut", c.collision_shortcut, path) != 0;
  c.sound_pump_ms = std::max(0, int(GetPrivateProfileIntW(L"Performance", L"SoundPumpMs", c.sound_pump_ms, path)));
  c.shadow_map_size = std::clamp<int>(GetPrivateProfileIntW(L"Post", L"ShadowMapSize", c.shadow_map_size, path), 1024, 8192);
  c.fade_in_ms = std::clamp<int>(GetPrivateProfileIntW(L"World", L"FadeInMs", c.fade_in_ms, path), 0, 5000);
  c.resource_spin_us = std::max(0, int(GetPrivateProfileIntW(L"Performance", L"ResourceSpinUs", c.resource_spin_us, path)));
  c.crash_dump = std::clamp<int>(GetPrivateProfileIntW(L"Debug", L"CrashDump", c.crash_dump, path), 0, 2);
  c.dump_key = read_key(L"Debug", L"DumpKey", c.dump_key, path);
  c.collision_debug_key = GetPrivateProfileIntW(L"Debug", L"CollisionDebugKey", c.collision_debug_key, path) & 0x7ff;
  c.npc_placement_fix = GetPrivateProfileIntW(L"Game", L"NpcPlacementFix", c.npc_placement_fix, path) != 0;
  c.prisoner_fix = GetPrivateProfileIntW(L"Game", L"PrisonerFix", c.prisoner_fix ? 1 : 0, path) != 0;
  c.sail_crash_guard = GetPrivateProfileIntW(L"Game", L"SailCrashGuard", c.sail_crash_guard, path) != 0;
  c.bind_ritual_range_fix = GetPrivateProfileIntW(L"Game", L"BindRitualRangeFix", c.bind_ritual_range_fix, path) != 0;
  c.area_music_hold_ms = std::clamp(int(GetPrivateProfileIntW(L"Game", L"AreaMusicHoldMs", c.area_music_hold_ms, path)), 0, 60000);
  c.parry_window_ms = std::clamp(int(GetPrivateProfileIntW(L"Game", L"ParryWindowMs", c.parry_window_ms, path)), 0, 2000);
  c.respawn_chance = std::clamp(int(GetPrivateProfileIntW(L"World", L"RespawnChance", c.respawn_chance, path)), 0, 1000);
  c.damage_numbers = GetPrivateProfileIntW(L"Overlay", L"DamageNumbers", c.damage_numbers, path) != 0;
  c.orb_target_fix = GetPrivateProfileIntW(L"Game", L"OrbTargetFix", c.orb_target_fix, path) != 0;
  c.reequip_shield = GetPrivateProfileIntW(L"Game", L"ReequipShield", c.reequip_shield, path) != 0;
  c.block_absorb = GetPrivateProfileIntW(L"Game", L"BlockAbsorb", c.block_absorb, path) != 0;
  c.block_bonus = std::clamp(int(GetPrivateProfileIntW(L"Game", L"BlockBonus", c.block_bonus, path)), 0, 100);
  c.area_music_resume_s = std::clamp(int(GetPrivateProfileIntW(L"Game", L"AreaMusicResumeSeconds", c.area_music_resume_s, path)), 0, 600);
  c.collision_debug_rise = std::clamp<int>(GetPrivateProfileIntW(L"Debug", L"CollisionDebugRise", c.collision_debug_rise, path), 0, 100000);
  c.trace_avatar_move = GetPrivateProfileIntW(L"Debug", L"TraceAvatarMove", 0, path) != 0;
  c.trace_npc = std::clamp<int>(GetPrivateProfileIntW(L"Debug", L"TraceNpc", c.trace_npc, path), 0, 0x1fff);
  c.trace_actor_height = std::clamp<int>(GetPrivateProfileIntW(L"Debug", L"TraceActorHeight", c.trace_actor_height, path), 0, 100000);
  c.actor_check_s = std::clamp<int>(GetPrivateProfileIntW(L"Debug", L"ActorCheck", c.actor_check_s, path), 0, 3600);
  c.memory_map = GetPrivateProfileIntW(L"Debug", L"MemoryMap", c.memory_map, path) != 0;
  c.memory_log_s = std::clamp<int>(GetPrivateProfileIntW(L"Debug", L"MemoryLog", c.memory_log_s, path), 0, 3600);
  c.trace_cursor = GetPrivateProfileIntW(L"Debug", L"TraceCursor", c.trace_cursor, path) != 0;
  c.trace_rest = GetPrivateProfileIntW(L"Debug", L"TraceRest", c.trace_rest, path) != 0;
  c.trace_hits = GetPrivateProfileIntW(L"Debug", L"TraceHits", c.trace_hits, path) != 0;
  c.trace_quest = GetPrivateProfileIntW(L"Debug", L"TraceQuest", c.trace_quest, path) != 0;
  c.trace_music = GetPrivateProfileIntW(L"Debug", L"TraceMusic", c.trace_music, path) != 0;
  c.trace_journal = GetPrivateProfileIntW(L"Debug", L"TraceJournal", c.trace_journal, path) != 0;
  c.trace_conversation = GetPrivateProfileIntW(L"Debug", L"TraceConversation", c.trace_conversation, path) != 0;
  c.verify_collision = GetPrivateProfileIntW(L"Debug", L"VerifyCollision", c.verify_collision, path) != 0;
  c.verify_mesh_path = GetPrivateProfileIntW(L"Debug", L"VerifyMeshPath", c.verify_mesh_path, path) != 0;
  c.watch_camera_clip = GetPrivateProfileIntW(L"Debug", L"WatchCameraClip", 0, path) != 0;
  c.trace_pops = GetPrivateProfileIntW(L"Debug", L"TracePops", c.trace_pops, path) != 0;
  c.trace_world_gpu = GetPrivateProfileIntW(L"Debug", L"TraceWorldGpu", c.trace_world_gpu, path) != 0;
  c.trace_shadows = GetPrivateProfileIntW(L"Debug", L"TraceShadows", c.trace_shadows, path) != 0;
  c.trace_set_group = GetPrivateProfileIntW(L"Debug", L"TraceSetGroup", c.trace_set_group, path) != 0;
  c.far_shake_fix = GetPrivateProfileIntW(L"World", L"FarShakeFix", c.far_shake_fix, path) != 0;
  c.trace_follow =GetPrivateProfileIntW(L"Debug", L"TraceFollow", c.trace_follow, path) != 0;
  c.benchmark = GetPrivateProfileIntW(L"Debug", L"Benchmark", c.benchmark, path);
  if (c.benchmark) c.trace_frames = true;
  GetPrivateProfileStringW(L"World", L"LodDistanceScale", L"100", buf, MAX_PATH, path);
  c.lod_distance_scale = std::clamp(float(_wtof(buf)), 0.0f, 1000.0f);
  GetPrivateProfileStringW(L"World", L"TerrainLodScale", L"100", buf, MAX_PATH, path);
  c.terrain_lod_scale = std::clamp(float(_wtof(buf)), 0.0f, 1000.0f);
  GetPrivateProfileStringW(L"World", L"FogScale", L"0", buf, MAX_PATH, path);
  c.fog_scale = std::max(float(_wtof(buf)), 0.0f);
  if (c.fog_scale == 0.0f) c.fog_scale = c.draw_distance > 0 ? std::max(c.draw_distance / 5000.0f, 1.0f) : 1.0f;
  if (c.lod_distance_scale == 0.0f) c.lod_distance_scale = c.fog_scale;
  if (c.terrain_lod_scale == 0.0f) c.terrain_lod_scale = c.lod_distance_scale;
  c.post_fog = GetPrivateProfileIntW(L"Post", L"Fog", c.post_fog, path) != 0;
  c.ssao = GetPrivateProfileIntW(L"Post", L"SSAO", c.ssao, path) != 0;
  load_post(c, path);
  c.ssao_debug = GetPrivateProfileIntW(L"Post", L"SsaoDebug", c.ssao_debug, path) != 0;
  c.ssao_debug_key = read_key(L"Post", L"SsaoDebugKey", c.ssao_debug_key, path);
  c.post_key = read_key(L"Post", L"ToggleKey", c.post_key, path);
  c.overlay = GetPrivateProfileIntW(L"Overlay", L"Visible", c.overlay, path) != 0;
  c.overlay_key = read_key(L"Overlay", L"ToggleKey", c.overlay_key, path);
  c.quest_log_key = read_key(L"QuestLog", L"ToggleKey", c.quest_log_key, path);
  c.quick_save_key = read_key(L"Game", L"QuickSaveKey", c.quick_save_key, path);
  c.quick_load_key = read_key(L"Game", L"QuickLoadKey", c.quick_load_key, path);
  c.screenshot_key = read_key(L"Debug", L"ScreenshotKey", c.screenshot_key, path);
  c.frame_dump_key = read_key(L"Debug", L"FrameDumpKey", c.frame_dump_key, path);
  GetPrivateProfileStringW(L"Debug", L"MeshFastPathKey", L"0", buf, MAX_PATH, path);
  if (int key = int(wcstol(buf, nullptr, 0)); key >= 0 && key < 256) c.mesh_path_key = key;
  GetPrivateProfileStringW(L"Debug", L"GpuWaterKey", L"0", buf, MAX_PATH, path);
  if (int key = int(wcstol(buf, nullptr, 0)); key >= 0 && key < 256) c.gpu_water_key = key;
  c.renderdoc = GetPrivateProfileIntW(L"Debug", L"RenderDoc", 0, path) != 0;
  GetPrivateProfileStringW(L"Debug", L"SkySweepKey", L"0", buf, MAX_PATH, path);
  if (int key = int(wcstol(buf, nullptr, 0)); key >= 0 && key < 256) c.sky_sweep_key = key;
  GetPrivateProfileStringW(L"Debug", L"TextureArrayKey", L"0", buf, MAX_PATH, path);
  if (int key = int(wcstol(buf, nullptr, 0)); key >= 0 && key < 256) c.texture_array_key = key;
  c.frame_dump_frames = std::clamp<int>(GetPrivateProfileIntW(L"Debug", L"FrameDumpFrames", 1, path), 1, 120);
  c.frame_probe = GetPrivateProfileIntW(L"Debug", L"FrameProbe", c.frame_probe, path) != 0;
  c.frame_dump_px = std::clamp<int>(GetPrivateProfileIntW(L"Debug", L"FrameDumpPixelX", c.frame_dump_px, path), 0, 999);
  c.frame_dump_py = std::clamp<int>(GetPrivateProfileIntW(L"Debug", L"FrameDumpPixelY", c.frame_dump_py, path), 0, 999);
  c.frame_dump_rows = std::clamp<int>(GetPrivateProfileIntW(L"Debug", L"FrameDumpPixelRows", c.frame_dump_rows, path), 1, 512);

  c.virtual_cursor = GetPrivateProfileIntW(L"Input", L"VirtualCursor", c.virtual_cursor, path) != 0;
  c.smooth_mouse_look = GetPrivateProfileIntW(L"Input", L"SmoothMouseLook", c.smooth_mouse_look, path) != 0;
  c.right_click_block = GetPrivateProfileIntW(L"Input", L"RightClickBlock", c.right_click_block, path) != 0;
  c.diagonal_movement = GetPrivateProfileIntW(L"Input", L"DiagonalMovement", c.diagonal_movement, path) != 0;
  for (int i = 0; i < 12; ++i) {
    wchar_t name[16];
    swprintf_s(name, L"BeltKey%d", i + 1);
    c.belt_keys[i] = read_key(L"Input", name, 0, path, 0xfff);
  }
  GetPrivateProfileStringW(L"Input", L"MouseScale", L"0.33", buf, MAX_PATH, path);
  c.mouse_scale = _wtof(buf);
  if (c.mouse_scale <= 0.0) c.mouse_scale = 0.33;
  return c;
}

Config& mutable_config() {
  static Config c = load();
  return c;
}

}  // namespace

const Config& config() { return mutable_config(); }

void reload_post_config() {
  wchar_t path[MAX_PATH];
  ini_path(path);
  Config& c = mutable_config();
  c.ssao = GetPrivateProfileIntW(L"Post", L"SSAO", 1, path) != 0;
  load_post(c, path);
}

} // namespace u9r
