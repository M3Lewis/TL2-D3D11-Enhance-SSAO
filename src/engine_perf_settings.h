#pragma once

#include <string>

namespace routeb {

// Native Torchlight II engine settings persisted in local_settings.txt
// (and optionally synced to matching existing keys in settings.txt).
// Most keys are read by Torchlight2.exe at startup and require a game restart.
struct EnginePerfSettings {
    int particle_emit_pct = 100;       // PARTICLE_EMIT_PCT :100.000000 (10..100)
    int max_particles = 5000;          // MAX_PARTICLES :5000 (500..10000)
    int particle_fps = 60;             // PARTICLEFPS :60.000000 (30 / 60 / 100)
    int animation_fps = 60;            // ANIMATION_FPS :60.000000 (30 / 60 / 100)
    bool allow_hw_skinning = true;     // ALLOW HWSKINNING :1
    bool destroy_dead_corpse = false;  // DESTROY DEAD CORPSE :0
    int shadow_resolution = 1024;      // SHADOWRESOLUTION :1024 (512 / 1024)
    int max_fps = 0;                   // MAX_FPS / MAX_RENDER_FPS (0=Keep existing, else 60/120/144/240)

    bool operator==(const EnginePerfSettings& other) const = default;
};

struct EnginePerfLoadResult {
    bool file_found = false;
    bool loaded_ok = false;
    bool has_backup = false;
    int matched_keys = 0;
    std::wstring resolved_path;
};

struct EnginePerfSaveResult {
    bool ok = false;
    bool created_backup = false;
    int updated_files = 0;
    std::wstring resolved_path;
};

// Built-in engine performance presets:
//   0 = Vanilla defaults
//   1 = Balanced (recommended sweet-spot for horde stability)
//   2 = Max FPS (aggressive particle/animation/shadow reduction)
EnginePerfSettings MakeEnginePerfPreset(int preset_index);
EnginePerfSettings SanitizeEnginePerfSettings(const EnginePerfSettings& raw);

// Resolves <Documents>\My Games\Runic Games\Torchlight 2\local_settings.txt (Win7 compatible).
// When path_override is non-empty, returns it directly (used for isolated unit tests).
std::wstring ResolveDefaultEngineSettingsPath(const wchar_t* path_override = nullptr);
std::wstring GetEngineSettingsBackupPath(const std::wstring& settings_path);

// Reads local_settings.txt without modifying it. Missing keys stay at vanilla/default values.
EnginePerfLoadResult LoadEnginePerfSettings(
    EnginePerfSettings* out_settings,
    const wchar_t* path_override = nullptr);

// Atomically updates target keys in local_settings.txt (preserving encoding, BOM, line endings,
// and all unrelated lines). Also creates a one-time .routeb_orig.bak backup before the first edit,
// and updates matching pre-existing keys in sibling settings.txt / save\*\settings.txt files.
// When register_exit_guard is true, registers an atexit guard that re-applies the saved settings
// if Torchlight2.exe overwrites local_settings.txt with stale in-memory CSettings during shutdown.
EnginePerfSaveResult SaveEnginePerfSettings(
    const EnginePerfSettings& settings,
    const wchar_t* path_override = nullptr,
    bool register_exit_guard = true);

// Restores local_settings.txt from its one-time .routeb_orig.bak backup and clears pending exit guard.
bool RestoreEnginePerfBackup(
    std::wstring* out_path = nullptr,
    const wchar_t* path_override = nullptr);

bool HasEnginePerfBackup(const wchar_t* path_override = nullptr);

// Re-applies pending user-saved settings if the game overwrote local_settings.txt during shutdown.
// Safe to call multiple times; no-op unless SaveEnginePerfSettings armed the exit guard.
bool ReapplyPendingEnginePerfSettingsIfNeeded();
void ClearPendingEnginePerfExitGuard();

}  // namespace routeb
