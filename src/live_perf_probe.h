#pragma once

#include "engine_perf_settings.h"

namespace routeb {

using LivePerfProbeLogFn = void (*)(const char* fmt, ...);

struct LiveEngineSettingsStatus {
    bool initialized = false;
    bool ready = false;
    bool has_particle_emit = false;
    bool has_max_particles = false;
    bool has_particle_fps = false;
    bool has_destroy_corpse = false;
};

// Optional read-only diagnostic probe log (gated by TL2_PROBE_LIVE_PERF=1).
void RunLivePerfReadOnlyProbeIfEnabled(void* ogre_base, LivePerfProbeLogFn logger);

// Resolves Torchlight2.exe CSettings + ParticleMgr runtime setters via UTF-16LE string xrefs
// and masked machine-code signatures (zero hardcoded RVAs or struct offsets), and installs
// the lightweight 17-byte capture detour on ParticleMgr::setMaxParticles so startup captures
// the live ParticleMgr* instance directly. Safe no-op in non-game/test processes.
bool EnsureLiveEngineSettingsReady(LivePerfProbeLogFn logger = nullptr);
void ShutdownLiveEngineSettings();
LiveEngineSettingsStatus GetLiveEngineSettingsStatus();

// Overlays current in-memory runtime values for live-supported keys onto inout_settings.
bool ReadLiveEnginePerfSettings(EnginePerfSettings* inout_settings);

// Applies the 4 live-supported keys directly to both CSettings and real runtime consumers:
//   - PARTICLE_EMIT_PCT   -> CSettings::setFloat + SetGlobalParticleEmitScale(pct / 100.0f)
//   - MAX_PARTICLES       -> CSettings::setInt   + ParticleMgr::setMaxParticles(pmgr, maxP)
//   - PARTICLEFPS         -> CSettings::setFloat + SetGlobalParticleFPS(fps)
//   - DESTROY DEAD CORPSE -> CSettings::setInt   (polled per-frame after vanilla corpse timer)
// Note: ANIMATION_FPS has zero readers in TL2 1.27 retail binary; SHADOWRESOLUTION /
// ALLOW HWSKINNING / MAX_FPS remain restart-only for safety.
// Returns number of live keys successfully applied (0 if unavailable).
int ApplyLiveEnginePerfSettings(
    const EnginePerfSettings& settings,
    LivePerfProbeLogFn logger = nullptr);

void ResetLiveEngineSettingsForTest();

}  // namespace routeb
