#include <windows.h>

#include "core/config.h"
#include "core/crash_log.h"
#include "core/log.h"
#include "core/version.h"
#include "glide2x/activation_budget.h"
#include "glide2x/actor_height.h"
#include "glide2x/camera_patch.h"
#include "glide2x/collision_fast.h"
#include "glide2x/cpu_patches.h"
#include "glide2x/draw_distance.h"
#include "glide2x/frame_trace.h"
#include "glide2x/input_inject.h"
#include "glide2x/anim.h"
#include "glide2x/game_timing.h"
#include "glide2x/lighting_budget.h"
#include "glide2x/memory_log.h"
#include "glide2x/night_lights.h"
#include "glide2x/npc_placement.h"
#include "glide2x/sail_guard.h"
#include "glide2x/bind_ritual.h"
#include "glide2x/cell_cache.h"
#include "glide2x/object_fade.h"
#include "glide2x/journal_live.h"
#include "glide2x/sound_pump.h"
#include "glide2x/respawn.h"
#include "glide2x/rest_trace.h"
#include "glide2x/shield.h"
#include "glide2x/mesh_path.h"
#include "glide2x/camera_shake.h"
#include "glide2x/combat_load.h"
#include "glide2x/damage_numbers.h"
#include "glide2x/quest_log.h"
#include "glide2x/quest_trace.h"
#include "glide2x/hit_trace.h"
#include "glide2x/orb_target.h"
#include "glide2x/music.h"
#include "glide2x/strafe.h"
#include "glide2x/follow_trace.h"
#include "glide2x/pop_trace.h"
#include "glide2x/proxy.h"
#include "glide2x/resource_spin.h"
#include "glide2x/texture_slots.h"
#include "glide2x/world_probe.h"
#include "glide2x/gpu_water.h"
#include "glide2x/interior_view.h"

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
  switch (reason) {
    case DLL_PROCESS_ATTACH:
      DisableThreadLibraryCalls(module);
      u9r::glide::set_module(module);
      u9r::log::init();
      u9r::crash_log::install();
      u9r::memory_log::install();
      {
        // PE timestamp: tools/logcheck.py symbolizes faults only when it matches the build's PDB.
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const uint8_t*>(module) + dos->e_lfanew);
        U9R_LOG("U9 Revival " U9R_VERSION " glide2x loaded (build %08lx, trace=%d)", static_cast<unsigned long>(nt->FileHeader.TimeDateStamp),
                u9r::config().trace_glide);
      }
      u9r::actor_height::install();
      u9r::npc_placement::install();
      u9r::sail_guard::install();
      u9r::bind_ritual::install();
      u9r::camera::install();
      u9r::draw_distance::install();
      u9r::texture_slots::install();
      u9r::cpu_patches::install();
      u9r::game_timing::install();
      u9r::mesh_path::install();
      u9r::lighting_budget::install();
      u9r::night_lights::install();
      u9r::anim::install();
      u9r::collision_fast::install();
      u9r::sound_pump::install();
      u9r::cell_cache::install();
      u9r::object_fade::install();
      u9r::journal_live::install();
      u9r::gpu_water::install();
      u9r::interior_view::install();
      u9r::resource_spin::install();
      u9r::activation_budget::install();
      if (u9r::config().benchmark == 2) u9r::input_inject::install();
      u9r::pop_trace::install();
      u9r::follow_trace::install();
      u9r::camera_shake::install();
      u9r::combat_load::install();
      u9r::shield::install();
      u9r::respawn::install();
      u9r::rest_trace::install();
      u9r::damage_numbers::install();
      u9r::strafe::install();
      u9r::quest_log::install();
      u9r::quest_trace::install();
      u9r::hit_trace::install();
      u9r::orb_target::install();
      u9r::music::install();
      u9r::world_probe::install();
      u9r::frame_trace::install();
      break;
    case DLL_PROCESS_DETACH:
      u9r::pop_trace::shutdown();
      u9r::follow_trace::shutdown();
      u9r::frame_trace::shutdown();
      u9r::log::shutdown();
      break;
  }
  return TRUE;
}
