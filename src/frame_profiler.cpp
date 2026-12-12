#include "frame_profiler.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace routeb {

namespace {

constexpr size_t kMaxTopSpikes = 16;
constexpr size_t kMaxGameplayTopSpikes = 12;
constexpr double kGameplaySpikeMaxMs = 200.0;
constexpr size_t kFrameSampleWindow = 16384;
constexpr size_t kAuxKindCount = static_cast<size_t>(AuxSceneKind::Count);

struct FrameAccum {
    uint64_t main_scene_ticks = 0;
    uint64_t aux_scene_ticks = 0;
    uint64_t aux_kind_ticks[kAuxKindCount]{};
    uint32_t aux_kind_calls[kAuxKindCount]{};
    uint64_t orig_setpass_ticks = 0;
    uint64_t plugin_setpass_ticks = 0;
    uint64_t cb_ticks = 0;
    uint64_t dxbc_ticks = 0;
    uint64_t ff_gen_ticks = 0;
    uint64_t post_cpu_ticks = 0;
    uint64_t ogre_log_ticks = 0;
    uint32_t aux_scene_calls = 0;
    uint32_t setpass_calls = 0;
    uint32_t cb_calls = 0;
    uint32_t dxbc_calls = 0;
    uint32_t dxbc_misses = 0;
    uint32_t ff_gen_calls = 0;
    uint32_t ogre_log_calls = 0;
};

SRWLOCK g_prof_lock = SRWLOCK_INIT;
double g_ticks_to_ms = 0.0;
bool g_qpf_inited = false;
double g_spike_threshold_ms = 22.0;
bool g_live_spike_log = false;

uint64_t g_prev_present_ticks = 0;
uint64_t g_last_live_log_ms = 0;
uint32_t g_live_logs_emitted = 0;

// Active frame accumulators (single render thread hot path; reset on present).
std::atomic<uint64_t> g_cur_main_scene_ticks{0};
std::atomic<uint64_t> g_cur_aux_scene_ticks{0};
std::array<std::atomic<uint64_t>, kAuxKindCount> g_cur_aux_kind_ticks{};
std::array<std::atomic<uint32_t>, kAuxKindCount> g_cur_aux_kind_calls{};
std::atomic<uint64_t> g_cur_orig_setpass_ticks{0};
std::atomic<uint64_t> g_cur_plugin_setpass_ticks{0};
std::atomic<uint64_t> g_cur_cb_ticks{0};
std::atomic<uint64_t> g_cur_dxbc_ticks{0};
std::atomic<uint64_t> g_cur_ff_gen_ticks{0};
std::atomic<uint64_t> g_cur_post_cpu_ticks{0};
std::atomic<uint64_t> g_cur_ogre_log_ticks{0};
std::atomic<uint32_t> g_cur_aux_scene_calls{0};
std::atomic<uint32_t> g_cur_setpass_calls{0};
std::atomic<uint32_t> g_cur_cb_calls{0};
std::atomic<uint32_t> g_cur_dxbc_calls{0};
std::atomic<uint32_t> g_cur_dxbc_misses{0};
std::atomic<uint32_t> g_cur_ff_gen_calls{0};
std::atomic<uint32_t> g_cur_ogre_log_calls{0};

// Aggregate history protected by g_prof_lock.
uint64_t g_total_frames = 0;
uint64_t g_frames_gt_20 = 0;
uint64_t g_frames_gt_33 = 0;
uint64_t g_frames_gt_50 = 0;
uint64_t g_frames_gt_100 = 0;
double g_sum_frame_ms = 0.0;
double g_sum_main_scene_ms = 0.0;
double g_sum_aux_scene_ms = 0.0;
std::array<double, kAuxKindCount> g_sum_aux_kind_ms{};
std::array<uint64_t, kAuxKindCount> g_sum_aux_kind_calls{};
double g_sum_orig_setpass_ms = 0.0;
double g_sum_plugin_setpass_ms = 0.0;
double g_sum_cb_ms = 0.0;
double g_sum_dxbc_ms = 0.0;
double g_sum_ff_gen_ms = 0.0;
double g_sum_post_cpu_ms = 0.0;
double g_sum_swap_wait_ms = 0.0;
double g_sum_ogre_log_ms = 0.0;
double g_sum_other_cpu_ms = 0.0;
double g_max_frame_ms = 0.0;

std::array<float, kFrameSampleWindow> g_recent_frame_ms{};
size_t g_recent_count = 0;
size_t g_recent_cursor = 0;

std::array<FrameSpikeRecord, kMaxTopSpikes> g_top_spikes{};
size_t g_top_spike_count = 0;
std::array<FrameSpikeRecord, kMaxGameplayTopSpikes> g_gameplay_top_spikes{};
size_t g_gameplay_top_spike_count = 0;

void EnsureQpfInited() {
    if (g_qpf_inited) {
        return;
    }
    LARGE_INTEGER freq{};
    if (::QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        g_ticks_to_ms = 1000.0 / static_cast<double>(freq.QuadPart);
    } else {
        g_ticks_to_ms = 0.0;
    }

    char buf[32]{};
    if (::GetEnvironmentVariableA("TL2_PERF_SPIKE_MS", buf, static_cast<DWORD>(sizeof(buf))) > 0) {
        const double v = std::atof(buf);
        if (v >= 5.0 && v <= 5000.0) {
            g_spike_threshold_ms = v;
        }
    }
    buf[0] = '\0';
    if (::GetEnvironmentVariableA("TL2_PERF_LIVE_SPIKE", buf, static_cast<DWORD>(sizeof(buf))) > 0) {
        g_live_spike_log = (buf[0] == '1');
    }
    g_qpf_inited = true;
}

FrameAccum ConsumeFrameAccum() {
    FrameAccum a{};
    a.main_scene_ticks = g_cur_main_scene_ticks.exchange(0, std::memory_order_relaxed);
    a.aux_scene_ticks = g_cur_aux_scene_ticks.exchange(0, std::memory_order_relaxed);
    for (size_t i = 0; i < kAuxKindCount; ++i) {
        a.aux_kind_ticks[i] = g_cur_aux_kind_ticks[i].exchange(0, std::memory_order_relaxed);
        a.aux_kind_calls[i] = g_cur_aux_kind_calls[i].exchange(0, std::memory_order_relaxed);
    }
    a.orig_setpass_ticks = g_cur_orig_setpass_ticks.exchange(0, std::memory_order_relaxed);
    a.plugin_setpass_ticks = g_cur_plugin_setpass_ticks.exchange(0, std::memory_order_relaxed);
    a.cb_ticks = g_cur_cb_ticks.exchange(0, std::memory_order_relaxed);
    a.dxbc_ticks = g_cur_dxbc_ticks.exchange(0, std::memory_order_relaxed);
    a.ff_gen_ticks = g_cur_ff_gen_ticks.exchange(0, std::memory_order_relaxed);
    a.post_cpu_ticks = g_cur_post_cpu_ticks.exchange(0, std::memory_order_relaxed);
    a.ogre_log_ticks = g_cur_ogre_log_ticks.exchange(0, std::memory_order_relaxed);
    a.aux_scene_calls = g_cur_aux_scene_calls.exchange(0, std::memory_order_relaxed);
    a.setpass_calls = g_cur_setpass_calls.exchange(0, std::memory_order_relaxed);
    a.cb_calls = g_cur_cb_calls.exchange(0, std::memory_order_relaxed);
    a.dxbc_calls = g_cur_dxbc_calls.exchange(0, std::memory_order_relaxed);
    a.dxbc_misses = g_cur_dxbc_misses.exchange(0, std::memory_order_relaxed);
    a.ff_gen_calls = g_cur_ff_gen_calls.exchange(0, std::memory_order_relaxed);
    a.ogre_log_calls = g_cur_ogre_log_calls.exchange(0, std::memory_order_relaxed);
    return a;
}

void InsertTopSpikeLocked(const FrameSpikeRecord& rec) {
    if (g_top_spike_count < kMaxTopSpikes) {
        g_top_spikes[g_top_spike_count++] = rec;
    } else {
        size_t min_idx = 0;
        for (size_t i = 1; i < kMaxTopSpikes; ++i) {
            if (g_top_spikes[i].frame_ms < g_top_spikes[min_idx].frame_ms) {
                min_idx = i;
            }
        }
        if (rec.frame_ms > g_top_spikes[min_idx].frame_ms) {
            g_top_spikes[min_idx] = rec;
        }
    }

    if (rec.frame_ms < kGameplaySpikeMaxMs) {
        if (g_gameplay_top_spike_count < kMaxGameplayTopSpikes) {
            g_gameplay_top_spikes[g_gameplay_top_spike_count++] = rec;
        } else {
            size_t min_idx = 0;
            for (size_t i = 1; i < kMaxGameplayTopSpikes; ++i) {
                if (g_gameplay_top_spikes[i].frame_ms < g_gameplay_top_spikes[min_idx].frame_ms) {
                    min_idx = i;
                }
            }
            if (rec.frame_ms > g_gameplay_top_spikes[min_idx].frame_ms) {
                g_gameplay_top_spikes[min_idx] = rec;
            }
        }
    }
}

}  // namespace

void ResetFrameProfiler() {
    EnsureQpfInited();
    (void)ConsumeFrameAccum();
    ::AcquireSRWLockExclusive(&g_prof_lock);
    g_prev_present_ticks = 0;
    g_last_live_log_ms = 0;
    g_live_logs_emitted = 0;
    g_total_frames = 0;
    g_frames_gt_20 = 0;
    g_frames_gt_33 = 0;
    g_frames_gt_50 = 0;
    g_frames_gt_100 = 0;
    g_sum_frame_ms = 0.0;
    g_sum_main_scene_ms = 0.0;
    g_sum_aux_scene_ms = 0.0;
    g_sum_aux_kind_ms.fill(0.0);
    g_sum_aux_kind_calls.fill(0);
    g_sum_orig_setpass_ms = 0.0;
    g_sum_plugin_setpass_ms = 0.0;
    g_sum_cb_ms = 0.0;
    g_sum_dxbc_ms = 0.0;
    g_sum_ff_gen_ms = 0.0;
    g_sum_post_cpu_ms = 0.0;
    g_sum_swap_wait_ms = 0.0;
    g_sum_ogre_log_ms = 0.0;
    g_sum_other_cpu_ms = 0.0;
    g_max_frame_ms = 0.0;
    g_recent_count = 0;
    g_recent_cursor = 0;
    g_top_spike_count = 0;
    g_gameplay_top_spike_count = 0;
    ::ReleaseSRWLockExclusive(&g_prof_lock);
}

uint64_t ProfilerNowTicks() {
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return static_cast<uint64_t>(li.QuadPart);
}

double ProfilerTicksToMs(uint64_t ticks) {
    EnsureQpfInited();
    return static_cast<double>(ticks) * g_ticks_to_ms;
}

void ProfilerAddMainSceneTicks(uint64_t ticks) {
    g_cur_main_scene_ticks.fetch_add(ticks, std::memory_order_relaxed);
}

void ProfilerAddAuxSceneTicks(uint64_t ticks, AuxSceneKind kind) {
    g_cur_aux_scene_ticks.fetch_add(ticks, std::memory_order_relaxed);
    g_cur_aux_scene_calls.fetch_add(1, std::memory_order_relaxed);
    const size_t idx = static_cast<size_t>(kind);
    if (idx < kAuxKindCount) {
        g_cur_aux_kind_ticks[idx].fetch_add(ticks, std::memory_order_relaxed);
        g_cur_aux_kind_calls[idx].fetch_add(1, std::memory_order_relaxed);
    }
}

void ProfilerAddSetPassTicks(uint64_t total_ticks, uint64_t orig_ticks) {
    const uint64_t plugin_ticks = (total_ticks >= orig_ticks) ? (total_ticks - orig_ticks) : 0ULL;
    g_cur_orig_setpass_ticks.fetch_add(orig_ticks, std::memory_order_relaxed);
    g_cur_plugin_setpass_ticks.fetch_add(plugin_ticks, std::memory_order_relaxed);
    g_cur_setpass_calls.fetch_add(1, std::memory_order_relaxed);
}

void ProfilerAddCbTicks(uint64_t ticks) {
    g_cur_cb_ticks.fetch_add(ticks, std::memory_order_relaxed);
    g_cur_cb_calls.fetch_add(1, std::memory_order_relaxed);
}

void ProfilerAddDxbcTicks(uint64_t ticks, bool is_compile_miss) {
    g_cur_dxbc_ticks.fetch_add(ticks, std::memory_order_relaxed);
    g_cur_dxbc_calls.fetch_add(1, std::memory_order_relaxed);
    if (is_compile_miss) {
        g_cur_dxbc_misses.fetch_add(1, std::memory_order_relaxed);
    }
}

void ProfilerAddFfGenTicks(uint64_t ticks) {
    g_cur_ff_gen_ticks.fetch_add(ticks, std::memory_order_relaxed);
    g_cur_ff_gen_calls.fetch_add(1, std::memory_order_relaxed);
}

void ProfilerAddPostCpuTicks(uint64_t ticks) {
    g_cur_post_cpu_ticks.fetch_add(ticks, std::memory_order_relaxed);
}

void ProfilerAddOgreLogTicks(uint64_t ticks) {
    g_cur_ogre_log_ticks.fetch_add(ticks, std::memory_order_relaxed);
    g_cur_ogre_log_calls.fetch_add(1, std::memory_order_relaxed);
}

void ProfilerOnFramePresented(uint64_t swap_wait_ticks, ProfilerLogFn live_logger) {
    EnsureQpfInited();
    const uint64_t now = ProfilerNowTicks();
    const FrameAccum a = ConsumeFrameAccum();

    bool emit_live = false;
    FrameSpikeRecord rec{};

    ::AcquireSRWLockExclusive(&g_prof_lock);
    if (g_prev_present_ticks == 0 || now <= g_prev_present_ticks) {
        g_prev_present_ticks = now;
        ::ReleaseSRWLockExclusive(&g_prof_lock);
        return;
    }

    const double frame_ms = static_cast<double>(now - g_prev_present_ticks) * g_ticks_to_ms;
    g_prev_present_ticks = now;

    // Ignore absurdly long stalls (> 15s, e.g. Alt+Tab / minimized / modal dialog) so stats stay meaningful.
    if (frame_ms > 15000.0) {
        ::ReleaseSRWLockExclusive(&g_prof_lock);
        return;
    }

    const double main_ms = static_cast<double>(a.main_scene_ticks) * g_ticks_to_ms;
    const double aux_ms = static_cast<double>(a.aux_scene_ticks) * g_ticks_to_ms;
    const double orig_sp_ms = static_cast<double>(a.orig_setpass_ticks) * g_ticks_to_ms;
    const double plug_sp_ms = static_cast<double>(a.plugin_setpass_ticks) * g_ticks_to_ms;
    const double cb_ms = static_cast<double>(a.cb_ticks) * g_ticks_to_ms;
    const double dxbc_ms = static_cast<double>(a.dxbc_ticks) * g_ticks_to_ms;
    const double ff_gen_ms = static_cast<double>(a.ff_gen_ticks) * g_ticks_to_ms;
    const double post_ms = static_cast<double>(a.post_cpu_ticks) * g_ticks_to_ms;
    const double swap_ms = static_cast<double>(swap_wait_ticks) * g_ticks_to_ms;
    const double log_ms = static_cast<double>(a.ogre_log_ticks) * g_ticks_to_ms;
    // RenderScene already includes setPass/CB/DXBC/FFGen/Post inside render; subtract top-level buckets for GameLogic+IO.
    const double accounted_top_ms = main_ms + aux_ms + swap_ms;
    const double other_ms = (frame_ms > accounted_top_ms) ? (frame_ms - accounted_top_ms) : 0.0;

    ++g_total_frames;
    if (frame_ms > 20.0) ++g_frames_gt_20;
    if (frame_ms > 33.333) ++g_frames_gt_33;
    if (frame_ms > 50.0) ++g_frames_gt_50;
    if (frame_ms > 100.0) ++g_frames_gt_100;
    if (frame_ms > g_max_frame_ms) g_max_frame_ms = frame_ms;

    g_sum_frame_ms += frame_ms;
    g_sum_main_scene_ms += main_ms;
    g_sum_aux_scene_ms += aux_ms;
    for (size_t i = 0; i < kAuxKindCount; ++i) {
        g_sum_aux_kind_ms[i] += static_cast<double>(a.aux_kind_ticks[i]) * g_ticks_to_ms;
        g_sum_aux_kind_calls[i] += a.aux_kind_calls[i];
    }
    g_sum_orig_setpass_ms += orig_sp_ms;
    g_sum_plugin_setpass_ms += plug_sp_ms;
    g_sum_cb_ms += cb_ms;
    g_sum_dxbc_ms += dxbc_ms;
    g_sum_ff_gen_ms += ff_gen_ms;
    g_sum_post_cpu_ms += post_ms;
    g_sum_swap_wait_ms += swap_ms;
    g_sum_ogre_log_ms += log_ms;
    g_sum_other_cpu_ms += other_ms;

    g_recent_frame_ms[g_recent_cursor] = static_cast<float>(frame_ms);
    g_recent_cursor = (g_recent_cursor + 1) % kFrameSampleWindow;
    if (g_recent_count < kFrameSampleWindow) {
        ++g_recent_count;
    }

    if (frame_ms >= g_spike_threshold_ms) {
        rec.frame_index = g_total_frames;
        rec.frame_ms = frame_ms;
        rec.main_scene_ms = main_ms;
        rec.aux_scene_ms = aux_ms;
        rec.orig_setpass_ms = orig_sp_ms;
        rec.plugin_setpass_ms = plug_sp_ms;
        rec.cb_ms = cb_ms;
        rec.dxbc_ms = dxbc_ms;
        rec.ff_gen_ms = ff_gen_ms;
        rec.post_cpu_ms = post_ms;
        rec.swap_wait_ms = swap_ms;
        rec.ogre_log_ms = log_ms;
        rec.other_cpu_ms = other_ms;
        rec.aux_scene_calls = a.aux_scene_calls;
        rec.setpass_calls = a.setpass_calls;
        rec.cb_calls = a.cb_calls;
        rec.dxbc_calls = a.dxbc_calls;
        rec.dxbc_misses = a.dxbc_misses;
        rec.ff_gen_calls = a.ff_gen_calls;
        rec.ogre_log_calls = a.ogre_log_calls;
        InsertTopSpikeLocked(rec);

        if (g_live_spike_log && live_logger && g_live_logs_emitted < 40) {
            const uint64_t tick_ms = ::GetTickCount64();
            if (tick_ms - g_last_live_log_ms >= 2000ULL) {
                g_last_live_log_ms = tick_ms;
                ++g_live_logs_emitted;
                emit_live = true;
            }
        }
    }
    ::ReleaseSRWLockExclusive(&g_prof_lock);

    if (emit_live && live_logger) {
        live_logger(
            "[Perf][Spike #%llu] total=%.2fms | logicIO=%.2fms mainRS=%.2fms auxRS=%.2fms(%u) swap=%.2fms | "
            "setPass(orig=%.2f plug=%.2f n=%u) cb=%.2f(%u) dxbc=%.2f(%u/m=%u) ffGen=%.2f(%u) post=%.2f log=%.2f(%u)",
            static_cast<unsigned long long>(rec.frame_index),
            rec.frame_ms,
            rec.other_cpu_ms,
            rec.main_scene_ms,
            rec.aux_scene_ms,
            rec.aux_scene_calls,
            rec.swap_wait_ms,
            rec.orig_setpass_ms,
            rec.plugin_setpass_ms,
            rec.setpass_calls,
            rec.cb_ms,
            rec.cb_calls,
            rec.dxbc_ms,
            rec.dxbc_calls,
            rec.dxbc_misses,
            rec.ff_gen_ms,
            rec.ff_gen_calls,
            rec.post_cpu_ms,
            rec.ogre_log_ms,
            rec.ogre_log_calls);
    }
}

FrameProfilerSummary GetFrameProfilerSummary() {
    FrameProfilerSummary s{};
    std::vector<float> samples;

    ::AcquireSRWLockShared(&g_prof_lock);
    s.total_frames = g_total_frames;
    s.frames_gt_20ms = g_frames_gt_20;
    s.frames_gt_33ms = g_frames_gt_33;
    s.frames_gt_50ms = g_frames_gt_50;
    s.frames_gt_100ms = g_frames_gt_100;
    s.max_ms = g_max_frame_ms;
    if (g_total_frames > 0) {
        const double inv = 1.0 / static_cast<double>(g_total_frames);
        s.avg_frame_ms = g_sum_frame_ms * inv;
        s.avg_fps = (s.avg_frame_ms > 1e-6) ? (1000.0 / s.avg_frame_ms) : 0.0;
        s.avg_main_scene_ms = g_sum_main_scene_ms * inv;
        s.avg_aux_scene_ms = g_sum_aux_scene_ms * inv;
        s.avg_orig_setpass_ms = g_sum_orig_setpass_ms * inv;
        s.avg_plugin_setpass_ms = g_sum_plugin_setpass_ms * inv;
        s.avg_cb_ms = g_sum_cb_ms * inv;
        s.avg_dxbc_ms = g_sum_dxbc_ms * inv;
        s.avg_ff_gen_ms = g_sum_ff_gen_ms * inv;
        s.avg_post_cpu_ms = g_sum_post_cpu_ms * inv;
        s.avg_swap_wait_ms = g_sum_swap_wait_ms * inv;
        s.avg_ogre_log_ms = g_sum_ogre_log_ms * inv;
        s.avg_other_cpu_ms = g_sum_other_cpu_ms * inv;
    }
    if (g_recent_count > 0) {
        samples.assign(g_recent_frame_ms.begin(), g_recent_frame_ms.begin() + static_cast<ptrdiff_t>(g_recent_count));
    }
    ::ReleaseSRWLockShared(&g_prof_lock);

    if (!samples.empty()) {
        std::sort(samples.begin(), samples.end());
        const auto pick = [&](double pct) -> double {
            const size_t idx = (std::min)(
                samples.size() - 1,
                static_cast<size_t>(std::floor(pct * static_cast<double>(samples.size() - 1))));
            return static_cast<double>(samples[idx]);
        };
        s.p50_ms = pick(0.50);
        s.p95_ms = pick(0.95);
        s.p99_ms = pick(0.99);

        // 1% low FPS = 1000 / mean(worst 1% frame times).
        const size_t top1_count = (std::max)(static_cast<size_t>(1), samples.size() / 100);
        double worst_sum = 0.0;
        for (size_t i = samples.size() - top1_count; i < samples.size(); ++i) {
            worst_sum += static_cast<double>(samples[i]);
        }
        const double worst_avg = worst_sum / static_cast<double>(top1_count);
        s.low1_fps = (worst_avg > 1e-6) ? (1000.0 / worst_avg) : 0.0;
    }
    return s;
}

void LogFrameProfilerSummary(ProfilerLogFn logger) {
    if (!logger) {
        return;
    }
    const FrameProfilerSummary s = GetFrameProfilerSummary();
    if (s.total_frames == 0) {
        return;
    }

    logger(
        "[Perf][Summary] frames=%llu avgFps=%.1f 1%%Low=%.1f | frameMs avg=%.2f p50=%.2f p95=%.2f p99=%.2f max=%.2f | "
        "spikes(>20ms=%llu >33ms=%llu >50ms=%llu >100ms=%llu)",
        static_cast<unsigned long long>(s.total_frames),
        s.avg_fps,
        s.low1_fps,
        s.avg_frame_ms,
        s.p50_ms,
        s.p95_ms,
        s.p99_ms,
        s.max_ms,
        static_cast<unsigned long long>(s.frames_gt_20ms),
        static_cast<unsigned long long>(s.frames_gt_33ms),
        static_cast<unsigned long long>(s.frames_gt_50ms),
        static_cast<unsigned long long>(s.frames_gt_100ms));
    logger(
        "[Perf][AvgBreakdown] logicIO=%.2fms mainRS=%.2fms auxRS=%.2fms swap=%.2fms | "
        "inRS: setPass(orig=%.2f plug=%.2f) cb=%.2f dxbc=%.2f ffGen=%.2f postCpu=%.2f ogreLog=%.2f",
        s.avg_other_cpu_ms,
        s.avg_main_scene_ms,
        s.avg_aux_scene_ms,
        s.avg_swap_wait_ms,
        s.avg_orig_setpass_ms,
        s.avg_plugin_setpass_ms,
        s.avg_cb_ms,
        s.avg_dxbc_ms,
        s.avg_ff_gen_ms,
        s.avg_post_cpu_ms,
        s.avg_ogre_log_ms);

    std::vector<FrameSpikeRecord> spikes;
    std::vector<FrameSpikeRecord> gameplay_spikes;
    std::array<double, kAuxKindCount> aux_kind_ms{};
    std::array<uint64_t, kAuxKindCount> aux_kind_calls{};
    ::AcquireSRWLockShared(&g_prof_lock);
    spikes.assign(g_top_spikes.begin(), g_top_spikes.begin() + static_cast<ptrdiff_t>(g_top_spike_count));
    gameplay_spikes.assign(
        g_gameplay_top_spikes.begin(),
        g_gameplay_top_spikes.begin() + static_cast<ptrdiff_t>(g_gameplay_top_spike_count));
    aux_kind_ms = g_sum_aux_kind_ms;
    aux_kind_calls = g_sum_aux_kind_calls;
    ::ReleaseSRWLockShared(&g_prof_lock);

    const double inv_frames = 1.0 / static_cast<double>(s.total_frames);
    logger(
        "[Perf][AuxBreakdown] projShadow=%.2fms(%.2f/f) projLight=%.2fms(%.2f/f) compRt=%.2fms(%.2f/f) other=%.2fms(%.2f/f)",
        aux_kind_ms[static_cast<size_t>(AuxSceneKind::ProjectorShadow)] * inv_frames,
        static_cast<double>(aux_kind_calls[static_cast<size_t>(AuxSceneKind::ProjectorShadow)]) * inv_frames,
        aux_kind_ms[static_cast<size_t>(AuxSceneKind::ProjectorLight)] * inv_frames,
        static_cast<double>(aux_kind_calls[static_cast<size_t>(AuxSceneKind::ProjectorLight)]) * inv_frames,
        aux_kind_ms[static_cast<size_t>(AuxSceneKind::CompositorRt)] * inv_frames,
        static_cast<double>(aux_kind_calls[static_cast<size_t>(AuxSceneKind::CompositorRt)]) * inv_frames,
        aux_kind_ms[static_cast<size_t>(AuxSceneKind::OtherAux)] * inv_frames,
        static_cast<double>(aux_kind_calls[static_cast<size_t>(AuxSceneKind::OtherAux)]) * inv_frames);

    std::sort(spikes.begin(), spikes.end(), [](const FrameSpikeRecord& a, const FrameSpikeRecord& b) {
        return a.frame_ms > b.frame_ms;
    });

    for (size_t i = 0; i < spikes.size(); ++i) {
        const auto& r = spikes[i];
        logger(
            "[Perf][TopSpike #%zu] frame=%llu total=%.2fms | logicIO=%.2fms mainRS=%.2fms auxRS=%.2fms(%u) swap=%.2fms | "
            "setPass(orig=%.2f plug=%.2f n=%u) cb=%.2f(%u) dxbc=%.2f(%u/m=%u) ffGen=%.2f(%u) post=%.2f log=%.2f(%u)",
            i + 1,
            static_cast<unsigned long long>(r.frame_index),
            r.frame_ms,
            r.other_cpu_ms,
            r.main_scene_ms,
            r.aux_scene_ms,
            r.aux_scene_calls,
            r.swap_wait_ms,
            r.orig_setpass_ms,
            r.plugin_setpass_ms,
            r.setpass_calls,
            r.cb_ms,
            r.cb_calls,
            r.dxbc_ms,
            r.dxbc_calls,
            r.dxbc_misses,
            r.ff_gen_ms,
            r.ff_gen_calls,
            r.post_cpu_ms,
            r.ogre_log_ms,
            r.ogre_log_calls);
    }

    std::sort(gameplay_spikes.begin(), gameplay_spikes.end(), [](const FrameSpikeRecord& a, const FrameSpikeRecord& b) {
        return a.frame_ms > b.frame_ms;
    });
    for (size_t i = 0; i < gameplay_spikes.size(); ++i) {
        const auto& r = gameplay_spikes[i];
        logger(
            "[Perf][GameplaySpike #%zu] frame=%llu total=%.2fms | logicIO=%.2fms mainRS=%.2fms auxRS=%.2fms(%u) swap=%.2fms | "
            "setPass(orig=%.2f plug=%.2f n=%u) cb=%.2f(%u) dxbc=%.2f(%u/m=%u) ffGen=%.2f(%u) post=%.2f log=%.2f(%u)",
            i + 1,
            static_cast<unsigned long long>(r.frame_index),
            r.frame_ms,
            r.other_cpu_ms,
            r.main_scene_ms,
            r.aux_scene_ms,
            r.aux_scene_calls,
            r.swap_wait_ms,
            r.orig_setpass_ms,
            r.plugin_setpass_ms,
            r.setpass_calls,
            r.cb_ms,
            r.cb_calls,
            r.dxbc_ms,
            r.dxbc_calls,
            r.dxbc_misses,
            r.ff_gen_ms,
            r.ff_gen_calls,
            r.post_cpu_ms,
            r.ogre_log_ms,
            r.ogre_log_calls);
    }
}

}  // namespace routeb
