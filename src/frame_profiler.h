#pragma once

#include <cstdint>

namespace routeb {

using ProfilerLogFn = void (*)(const char* fmt, ...);

struct FrameSpikeRecord {
    uint64_t frame_index = 0;
    double frame_ms = 0.0;
    double main_scene_ms = 0.0;
    double aux_scene_ms = 0.0;
    double orig_setpass_ms = 0.0;
    double plugin_setpass_ms = 0.0;
    double cb_ms = 0.0;
    double dxbc_ms = 0.0;
    double ff_gen_ms = 0.0;
    double post_cpu_ms = 0.0;
    double swap_wait_ms = 0.0;
    double ogre_log_ms = 0.0;
    double other_cpu_ms = 0.0;
    uint32_t aux_scene_calls = 0;
    uint32_t setpass_calls = 0;
    uint32_t cb_calls = 0;
    uint32_t dxbc_calls = 0;
    uint32_t dxbc_misses = 0;
    uint32_t ff_gen_calls = 0;
    uint32_t ogre_log_calls = 0;
};

struct FrameProfilerSummary {
    uint64_t total_frames = 0;
    uint64_t frames_gt_20ms = 0;
    uint64_t frames_gt_33ms = 0;
    uint64_t frames_gt_50ms = 0;
    uint64_t frames_gt_100ms = 0;
    double avg_frame_ms = 0.0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    double max_ms = 0.0;
    double low1_fps = 0.0;
    double avg_fps = 0.0;
    double avg_main_scene_ms = 0.0;
    double avg_aux_scene_ms = 0.0;
    double avg_orig_setpass_ms = 0.0;
    double avg_plugin_setpass_ms = 0.0;
    double avg_cb_ms = 0.0;
    double avg_dxbc_ms = 0.0;
    double avg_ff_gen_ms = 0.0;
    double avg_post_cpu_ms = 0.0;
    double avg_swap_wait_ms = 0.0;
    double avg_ogre_log_ms = 0.0;
    double avg_other_cpu_ms = 0.0;
};

enum class AuxSceneKind : uint8_t {
    ProjectorShadow = 0,
    ProjectorLight = 1,
    CompositorRt = 2,
    OtherAux = 3,
    Count = 4,
};

void ResetFrameProfiler();
uint64_t ProfilerNowTicks();
double ProfilerTicksToMs(uint64_t ticks);

void ProfilerAddMainSceneTicks(uint64_t ticks);
void ProfilerAddAuxSceneTicks(uint64_t ticks, AuxSceneKind kind = AuxSceneKind::OtherAux);
void ProfilerAddSetPassTicks(uint64_t total_ticks, uint64_t orig_ticks);
void ProfilerAddCbTicks(uint64_t ticks);
void ProfilerAddDxbcTicks(uint64_t ticks, bool is_compile_miss);
void ProfilerAddFfGenTicks(uint64_t ticks);
void ProfilerAddPostCpuTicks(uint64_t ticks);
void ProfilerAddOgreLogTicks(uint64_t ticks);

// Called right after swapBuffers completes on the main window.
void ProfilerOnFramePresented(uint64_t swap_wait_ticks, ProfilerLogFn live_logger);

FrameProfilerSummary GetFrameProfilerSummary();
void LogFrameProfilerSummary(ProfilerLogFn logger);

}  // namespace routeb
