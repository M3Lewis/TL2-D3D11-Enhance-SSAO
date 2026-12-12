#pragma once

#include <cstdint>

namespace routeb {

using LogFn = void (*)(const char* fmt, ...);

struct FastPathStats {
    uint64_t cb_fast_hits = 0;
    uint64_t cb_shadow_skips = 0;
    uint64_t cb_fallback_calls = 0;
    uint64_t cb_fb_null_cb = 0;
    uint64_t cb_fb_null_params = 0;
    uint64_t cb_fb_uninit = 0;
    uint64_t cb_fb_bounds = 0;
    uint64_t cb_fb_map_fail = 0;
    uint64_t ff_param_hits = 0;
    uint64_t ff_param_misses = 0;
    uint64_t ff_param_skipped_missing = 0;
    uint64_t p3_param_forwards = 0;
};

bool InstallPhase1FastPaths(void* d3d11_base, void* ogre_main_base, LogFn logger);
void RemovePhase1FastPaths();
FastPathStats GetFastPathStats();

void SetActiveExplicitPsForwardTarget(uintptr_t explicit_ps_params);
bool WriteExplicitPsNamedFloat4(uintptr_t params, const char* name, const float v[4]);
bool WriteExplicitPsNamedFloat(uintptr_t params, const char* name, float v);
bool WriteCachedFloatParamByMsvcStr(uintptr_t params, const void* msvc_str, const float* src, size_t size);
int32_t ResolveFloatParamByteOffset(uintptr_t params, const char* name);
void WriteFloatParamAtByteOffset(uintptr_t params, int32_t byte_offset, const void* src, size_t size);
void ResetExplicitPsLightingScratch(uintptr_t params);
void ResetCapturedDirectionalLight();
bool GetCapturedDirectionalLight(float out_dir[3], float* out_lum);

}  // namespace routeb
