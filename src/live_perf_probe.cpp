#include "live_perf_probe.h"

#include "hook_utils.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace routeb {
namespace {

struct PeSectionSpan {
    char name[9]{};
    uintptr_t va = 0;
    size_t size = 0;
    DWORD chars = 0;
};

using FnGetSettings = void*(__fastcall*)();
using FnGetFloat = float(__fastcall*)(void* settings, uint32_t id);
using FnSetFloat = bool(__fastcall*)(void* settings, uint32_t id, float val);
using FnGetInt = int32_t(__fastcall*)(void* settings, uint32_t id);
using FnSetInt = bool(__fastcall*)(void* settings, uint32_t id, int32_t val);

using FnSetGlobalFloat = void(__fastcall*)(float val);
using FnSetMaxParticles = void(__fastcall*)(void* particle_mgr, int32_t max_particles);

// Pure register-push + stack-alloc prologue (17 bytes, zero RIP-relative operands):
// push rbx/rbp/rsi/rdi/r12/r13/r14/r15; sub rsp, 28h
constexpr uint8_t kSetMaxParticlesPrologue[17] = {
    0x40, 0x53, 0x55, 0x56, 0x57,
    0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x83, 0xEC, 0x28};

struct LiveCSettingsRuntime {
    std::mutex mutex;
    LiveEngineSettingsStatus status{};
    int retry_count = 0;

    FnGetSettings fn_get_settings = nullptr;
    FnGetFloat fn_get_float = nullptr;
    FnSetFloat fn_set_float = nullptr;
    FnGetInt fn_get_int = nullptr;
    FnSetInt fn_set_int = nullptr;

    // Real runtime consumers (CSettings::notifyListeners has NO listeners registered for particle keys).
    FnSetGlobalFloat fn_set_particle_emit_scale = nullptr;  // takes 0.0f..1.0f
    float* p_global_emit_scale = nullptr;
    FnSetGlobalFloat fn_set_particle_fps = nullptr;         // takes fps (e.g. 30..100)
    float* p_global_particle_fps = nullptr;
    int32_t off_pmgr_max_particles = -1;

    uint32_t id_particle_fps = 0xFFFFFFFFU;
    uint32_t id_particle_emit_pct = 0xFFFFFFFFU;
    uint32_t id_anim_fps = 0xFFFFFFFFU;
    uint32_t id_max_particles = 0xFFFFFFFFU;
    uint32_t id_destroy_corpse = 0xFFFFFFFFU;
};

LiveCSettingsRuntime g_live;
Detour64 g_detour_set_max_particles;
FnSetMaxParticles g_orig_set_max_particles = nullptr;
std::atomic<void*> g_captured_particle_mgr{nullptr};
std::atomic<LivePerfProbeLogFn> g_capture_logger{nullptr};
std::atomic<bool> g_capture_logged{false};

void __fastcall HookSetMaxParticles(void* particle_mgr, int32_t max_particles) {
    if (particle_mgr) {
        g_captured_particle_mgr.store(particle_mgr, std::memory_order_release);
        if (!g_capture_logged.exchange(true, std::memory_order_acq_rel)) {
            LivePerfProbeLogFn log = g_capture_logger.load(std::memory_order_acquire);
            if (log) {
                log("[RouteB][LiveSettings] Captured ParticleMgr=%p (initial maxP=%d).",
                    particle_mgr, max_particles);
            }
        }
    }
    if (g_orig_set_max_particles) {
        g_orig_set_max_particles(particle_mgr, max_particles);
    }
}

bool IsProbeEnvEnabled() {
    char buf[16] = {};
    const DWORD n = ::GetEnvironmentVariableA("TL2_PROBE_LIVE_PERF", buf, static_cast<DWORD>(sizeof(buf)));
    return n > 0 && buf[0] == '1';
}

bool IsReadableRange(uintptr_t addr, size_t len) {
    if (!addr || len == 0) return false;
    uintptr_t cur = addr;
    const uintptr_t end = addr + len;
    if (end < addr) return false;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) != sizeof(mbi)) {
            return false;
        }
        if (mbi.State != MEM_COMMIT) {
            return false;
        }
        const DWORD p = mbi.Protect & 0xFFU;
        const bool readable =
            (p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY ||
             p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY);
        if (!readable || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
            return false;
        }
        const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (region_end <= cur) return false;
        cur = region_end;
    }
    return true;
}

bool MatchMasked(const uint8_t* actual, const uint8_t* pat, const char* mask, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        if (mask[i] != '?' && actual[i] != pat[i]) {
            return false;
        }
    }
    return true;
}

uintptr_t DecodeRel32Target(uintptr_t next_rip, const uint8_t* disp_bytes) {
    int32_t rel = 0;
    std::memcpy(&rel, disp_bytes, sizeof(rel));
    return static_cast<uintptr_t>(static_cast<int64_t>(next_rip) + static_cast<int64_t>(rel));
}

bool LooksLikeGetSettingPrologue(const uint8_t* code, bool expect_float) {
    static constexpr uint8_t kPat[] = {
        0x48, 0x8B, 0xC1, 0x3B, 0x91, 0x00, 0x00, 0x00, 0x00, 0x72};
    static constexpr char kMask[] = "xxxxx????x";
    if (!MatchMasked(code, kPat, kMask, sizeof(kPat))) {
        return false;
    }
    if (expect_float) {
        return code[11] == 0xF3 && code[12] == 0x0F && code[13] == 0x10 && code[14] == 0x05;
    }
    return code[11] == 0xB8 && code[12] == 0xFF && code[13] == 0xFF &&
           code[14] == 0xFF && code[15] == 0xFF && code[16] == 0xC3;
}

bool LooksLikeSetFloatPrologue(const uint8_t* code) {
    static constexpr uint8_t kPat[] = {
        0x48, 0x83, 0xEC, 0x28, 0x4C, 0x8B, 0xC1, 0x3B, 0x91, 0x00, 0x00, 0x00, 0x00,
        0x72, 0x07, 0x32, 0xC0, 0x48, 0x83, 0xC4, 0x28, 0xC3,
        0x49, 0x8B, 0x80, 0x00, 0x00, 0x00, 0x00, 0x8B, 0xCA, 0xF3, 0x0F, 0x11, 0x14, 0x88};
    static constexpr char kMask[] = "xxxxxxxxx????xxxxxxxxxxxx????xxxxxxx";
    return MatchMasked(code, kPat, kMask, sizeof(kPat));
}

bool LooksLikeSetIntPrologue(const uint8_t* code) {
    static constexpr uint8_t kPat[] = {
        0x48, 0x83, 0xEC, 0x28, 0x4C, 0x8B, 0xC9, 0x3B, 0x91, 0x00, 0x00, 0x00, 0x00,
        0x72, 0x07, 0x32, 0xC0, 0x48, 0x83, 0xC4, 0x28, 0xC3,
        0x49, 0x8B, 0x81, 0x00, 0x00, 0x00, 0x00, 0x8B, 0xCA, 0x44, 0x89, 0x04, 0x88};
    static constexpr char kMask[] = "xxxxxxxxx????xxxxxxxxxxxx????xxxxxx";
    return MatchMasked(code, kPat, kMask, sizeof(kPat));
}

bool LooksLikeSetParticleEmitScale(const uint8_t* code, uintptr_t fn_va, float** out_global_ptr) {
    if (code[0] != 0xF3 || code[1] != 0x0F || code[2] != 0x11 || code[3] != 0x05 || code[8] != 0xC3) {
        return false;
    }
    const uintptr_t glob_va = DecodeRel32Target(fn_va + 8, code + 4);
    if (!IsReadableRange(glob_va, sizeof(float))) {
        return false;
    }
    if (out_global_ptr) {
        *out_global_ptr = reinterpret_cast<float*>(glob_va);
    }
    return true;
}

bool LooksLikeSetParticleFps(const uint8_t* code, uintptr_t fn_va, float** out_global_ptr) {
    static constexpr uint8_t kPat[] = {
        0x48, 0x83, 0xEC, 0x38, 0x0F, 0x29, 0x74, 0x24, 0x20,
        0x0F, 0x57, 0xC9, 0x0F, 0x28, 0xF0, 0x0F, 0x2F, 0xF1};
    if (std::memcmp(code, kPat, sizeof(kPat)) != 0) {
        return false;
    }
    float* found_glob = nullptr;
    for (size_t i = sizeof(kPat); i + 8 <= 88; ++i) {
        if (code[i] == 0xF3 && code[i + 1] == 0x0F && code[i + 2] == 0x11 && code[i + 3] == 0x35) {
            const uintptr_t glob_va = DecodeRel32Target(fn_va + i + 8, code + i + 4);
            if (IsReadableRange(glob_va, sizeof(float))) {
                found_glob = reinterpret_cast<float*>(glob_va);
            }
            break;
        }
    }
    if (out_global_ptr) {
        *out_global_ptr = found_glob;
    }
    return true;
}

bool LooksLikeSetMaxParticles(const uint8_t* code, int32_t* out_maxp_off) {
    static constexpr uint8_t kPat[] = {
        0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
        0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0xF1, 0x8B, 0x81, 0x00, 0x00, 0x00, 0x00, 0x3B, 0xD0};
    static constexpr char kMask[] = "xxxxxxxxxxxxxxxxxxxxxx????xx";
    if (!MatchMasked(code, kPat, kMask, sizeof(kPat))) {
        return false;
    }
    int32_t off = 0;
    std::memcpy(&off, code + 22, sizeof(off));
    if (off <= 0 || off > 0x4000) {
        return false;
    }
    if (out_maxp_off) {
        *out_maxp_off = off;
    }
    return true;
}

bool CollectMainExeSections(uintptr_t* out_base, std::vector<PeSectionSpan>* out_sections) {
    if (!out_base || !out_sections) return false;
    out_sections->clear();
    HMODULE exe_mod = ::GetModuleHandleW(nullptr);
    if (!exe_mod) return false;

    const auto base = reinterpret_cast<uintptr_t>(exe_mod);
    if (!IsReadableRange(base, sizeof(IMAGE_DOS_HEADER))) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return false;

    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (!IsReadableRange(reinterpret_cast<uintptr_t>(nt), sizeof(IMAGE_NT_HEADERS64)) ||
        nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return false;
    }

    const auto* sec = IMAGE_FIRST_SECTION(nt);
    const WORD num_sec = nt->FileHeader.NumberOfSections;
    out_sections->reserve(num_sec);
    for (WORD i = 0; i < num_sec; ++i) {
        PeSectionSpan sp{};
        std::memcpy(sp.name, sec[i].Name, 8);
        sp.name[8] = '\0';
        sp.va = base + sec[i].VirtualAddress;
        sp.size = sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
        sp.chars = sec[i].Characteristics;
        out_sections->push_back(sp);
    }
    *out_base = base;
    return true;
}

bool IsIdentChar(uint8_t c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

uintptr_t FindExactUtf16StringInSections(const std::vector<PeSectionSpan>& sections, const char* key) {
    const size_t klen = std::strlen(key);
    const size_t wbytes = (klen + 1) * 2;
    std::vector<uint8_t> needle(wbytes, 0);
    for (size_t k = 0; k < klen; ++k) {
        needle[k * 2] = static_cast<uint8_t>(key[k]);
        needle[k * 2 + 1] = 0;
    }
    for (const PeSectionSpan& sp : sections) {
        if ((sp.chars & IMAGE_SCN_MEM_READ) == 0 || (sp.chars & IMAGE_SCN_MEM_EXECUTE) != 0) continue;
        if (sp.size < wbytes || sp.size > 64ULL * 1024ULL * 1024ULL || !IsReadableRange(sp.va, sp.size)) continue;
        const auto* bytes = reinterpret_cast<const uint8_t*>(sp.va);
        for (size_t i = 0; i + wbytes <= sp.size; i += 2) {
            if (bytes[i] == needle[0] && bytes[i + 1] == 0 &&
                std::memcmp(bytes + i, needle.data(), wbytes) == 0) {
                const bool prev_ident = (i >= 2 && bytes[i - 1] == 0 && IsIdentChar(bytes[i - 2]));
                if (!prev_ident) {
                    return sp.va + i;
                }
            }
        }
    }
    return 0;
}

bool ReadCapturedParticleMgrMaxPGuarded(void* pmgr, int32_t off_maxp, int32_t* out_val) {
    if (!pmgr || off_maxp < 0 || !IsReadableRange(reinterpret_cast<uintptr_t>(pmgr),
                                                  static_cast<size_t>(off_maxp) + sizeof(int32_t))) {
        return false;
    }
    __try {
        const int32_t v = *reinterpret_cast<const int32_t*>(
            reinterpret_cast<const uint8_t*>(pmgr) + off_maxp);
        if (v < 100 || v > 100000) return false;
        if (out_val) *out_val = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ValidateLiveReadbackGuarded(
    FnGetSettings fn_get_settings,
    FnGetFloat fn_get_float,
    FnGetInt fn_get_int,
    uint32_t id_pfps,
    uint32_t id_pemit,
    uint32_t id_maxp,
    uint32_t id_corpse,
    float* out_pfps,
    float* out_pemit,
    int32_t* out_maxp,
    int32_t* out_corpse) {
    __try {
        void* settings = fn_get_settings();
        if (!settings || !IsReadableRange(reinterpret_cast<uintptr_t>(settings), 0x100)) {
            return false;
        }
        const float pfps = fn_get_float(settings, id_pfps);
        const float pemit = fn_get_float(settings, id_pemit);
        const int32_t maxp = fn_get_int(settings, id_maxp);
        const int32_t corpse = fn_get_int(settings, id_corpse);

        if (!std::isfinite(pfps) || pfps < 1.0f || pfps > 1000.0f) return false;
        if (!std::isfinite(pemit) || pemit < 0.0f || pemit > 500.0f) return false;
        if (maxp < 100 || maxp > 100000) return false;
        if (corpse != 0 && corpse != 1) return false;

        if (out_pfps) *out_pfps = pfps;
        if (out_pemit) *out_pemit = pemit;
        if (out_maxp) *out_maxp = maxp;
        if (out_corpse) *out_corpse = corpse;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct LiveApplyTrace {
    int applied = 0;
    float emit_before = -1.0f;
    float emit_after = -1.0f;
    int32_t maxp_before = -1;
    int32_t maxp_after = -1;
    float pfps_before = -1.0f;
    float pfps_after = -1.0f;
    bool pmgr_ok = false;
};

struct LiveRuntimeSnapshot {
    LiveEngineSettingsStatus status{};
    FnGetSettings fn_get_settings = nullptr;
    FnGetFloat fn_get_float = nullptr;
    FnSetFloat fn_set_float = nullptr;
    FnGetInt fn_get_int = nullptr;
    FnSetInt fn_set_int = nullptr;
    FnSetGlobalFloat fn_set_particle_emit_scale = nullptr;
    float* p_global_emit_scale = nullptr;
    FnSetGlobalFloat fn_set_particle_fps = nullptr;
    float* p_global_particle_fps = nullptr;
    FnSetMaxParticles fn_orig_set_max_particles = nullptr;
    int32_t off_pmgr_max_particles = -1;
    uint32_t id_particle_fps = 0xFFFFFFFFU;
    uint32_t id_particle_emit_pct = 0xFFFFFFFFU;
    uint32_t id_anim_fps = 0xFFFFFFFFU;
    uint32_t id_max_particles = 0xFFFFFFFFU;
    uint32_t id_destroy_corpse = 0xFFFFFFFFU;
};

void RefreshCapturedParticleMgrStatusLocked() {
    if (g_live.status.has_max_particles) return;
    if (!g_orig_set_max_particles || g_live.off_pmgr_max_particles < 0) return;
    void* pmgr = g_captured_particle_mgr.load(std::memory_order_acquire);
    int32_t val = -1;
    if (ReadCapturedParticleMgrMaxPGuarded(pmgr, g_live.off_pmgr_max_particles, &val)) {
        g_live.status.has_max_particles = true;
        g_live.status.ready = true;
    }
}

LiveRuntimeSnapshot CaptureRuntimeSnapshotLocked() {
    RefreshCapturedParticleMgrStatusLocked();
    LiveRuntimeSnapshot s{};
    s.status = g_live.status;
    s.fn_get_settings = g_live.fn_get_settings;
    s.fn_get_float = g_live.fn_get_float;
    s.fn_set_float = g_live.fn_set_float;
    s.fn_get_int = g_live.fn_get_int;
    s.fn_set_int = g_live.fn_set_int;
    s.fn_set_particle_emit_scale = g_live.fn_set_particle_emit_scale;
    s.p_global_emit_scale = g_live.p_global_emit_scale;
    s.fn_set_particle_fps = g_live.fn_set_particle_fps;
    s.p_global_particle_fps = g_live.p_global_particle_fps;
    s.fn_orig_set_max_particles = g_orig_set_max_particles;
    s.off_pmgr_max_particles = g_live.off_pmgr_max_particles;
    s.id_particle_fps = g_live.id_particle_fps;
    s.id_particle_emit_pct = g_live.id_particle_emit_pct;
    s.id_anim_fps = g_live.id_anim_fps;
    s.id_max_particles = g_live.id_max_particles;
    s.id_destroy_corpse = g_live.id_destroy_corpse;
    return s;
}

LiveApplyTrace ApplyLiveGuarded(const LiveRuntimeSnapshot& rt, const EnginePerfSettings& clean) {
    LiveApplyTrace tr{};
    __try {
        void* settings = rt.fn_get_settings();
        if (!settings || !IsReadableRange(reinterpret_cast<uintptr_t>(settings), 0x100)) {
            return tr;
        }

        // 1) PARTICLE_EMIT_PCT -> CSettings + SetGlobalParticleEmitScale(pct / 100.0f)
        rt.fn_set_float(settings, rt.id_particle_emit_pct, static_cast<float>(clean.particle_emit_pct));
        if (rt.status.has_particle_emit && rt.fn_set_particle_emit_scale) {
            if (rt.p_global_emit_scale) tr.emit_before = *rt.p_global_emit_scale;
            const float scale = (std::clamp)(static_cast<float>(clean.particle_emit_pct), 0.0f, 100.0f) / 100.0f;
            rt.fn_set_particle_emit_scale(scale);
            if (rt.p_global_emit_scale) tr.emit_after = *rt.p_global_emit_scale;
            ++tr.applied;
        }

        // 2) MAX_PARTICLES -> CSettings + ParticleMgr::setMaxParticles(captured_pmgr, max_particles)
        rt.fn_set_int(settings, rt.id_max_particles, static_cast<int32_t>(clean.max_particles));
        if (rt.status.has_max_particles && rt.fn_orig_set_max_particles && rt.off_pmgr_max_particles >= 0) {
            void* pmgr = g_captured_particle_mgr.load(std::memory_order_acquire);
            int32_t before = -1;
            if (ReadCapturedParticleMgrMaxPGuarded(pmgr, rt.off_pmgr_max_particles, &before)) {
                tr.maxp_before = before;
                rt.fn_orig_set_max_particles(pmgr, static_cast<int32_t>(clean.max_particles));
                int32_t after = -1;
                if (ReadCapturedParticleMgrMaxPGuarded(pmgr, rt.off_pmgr_max_particles, &after)) {
                    tr.maxp_after = after;
                }
                tr.pmgr_ok = true;
                ++tr.applied;
            }
        }

        // 3) PARTICLEFPS -> CSettings + SetGlobalParticleFPS(fps)
        rt.fn_set_float(settings, rt.id_particle_fps, static_cast<float>(clean.particle_fps));
        if (rt.status.has_particle_fps && rt.fn_set_particle_fps) {
            if (rt.p_global_particle_fps) tr.pfps_before = *rt.p_global_particle_fps;
            rt.fn_set_particle_fps(static_cast<float>(clean.particle_fps));
            if (rt.p_global_particle_fps) tr.pfps_after = *rt.p_global_particle_fps;
            ++tr.applied;
        }

        // Keep CSettings in sync for ANIMATION_FPS (no retail reader, preserves file consistency)
        if (rt.id_anim_fps < 512U) {
            rt.fn_set_float(settings, rt.id_anim_fps, static_cast<float>(clean.animation_fps));
        }

        // 4) DESTROY DEAD CORPSE -> CSettings (polled per-frame after vanilla corpse timer)
        if (rt.status.has_destroy_corpse &&
            rt.fn_set_int(settings, rt.id_destroy_corpse, clean.destroy_dead_corpse ? 1 : 0)) {
            ++tr.applied;
        }
        return tr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return tr;
    }
}

bool ReadLiveOverlayGuarded(
    const LiveRuntimeSnapshot& rt,
    float* out_emit_pct,
    int32_t* out_maxp,
    float* out_pfps,
    int32_t* out_corpse) {
    __try {
        float pfps = 0.0f, pemit = 0.0f;
        int32_t maxp = 0, corpse = 0;
        if (!ValidateLiveReadbackGuarded(
                rt.fn_get_settings, rt.fn_get_float, rt.fn_get_int,
                rt.id_particle_fps, rt.id_particle_emit_pct, rt.id_max_particles, rt.id_destroy_corpse,
                &pfps, &pemit, &maxp, &corpse)) {
            return false;
        }
        if (rt.p_global_emit_scale) {
            const float g_scale = *rt.p_global_emit_scale;
            if (std::isfinite(g_scale) && g_scale >= 0.0f && g_scale <= 1.05f) {
                pemit = g_scale * 100.0f;
            }
        }
        if (rt.p_global_particle_fps) {
            const float g_fps = *rt.p_global_particle_fps;
            if (std::isfinite(g_fps) && g_fps >= 1.0f && g_fps <= 1000.0f) {
                pfps = g_fps;
            }
        }
        if (rt.status.has_max_particles && rt.off_pmgr_max_particles >= 0) {
            void* pmgr = g_captured_particle_mgr.load(std::memory_order_acquire);
            int32_t pm_val = -1;
            if (ReadCapturedParticleMgrMaxPGuarded(pmgr, rt.off_pmgr_max_particles, &pm_val)) {
                maxp = pm_val;
            }
        }
        *out_emit_pct = pemit;
        *out_maxp = maxp;
        *out_pfps = pfps;
        *out_corpse = corpse;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ResolveLiveCSettingsInternal(LivePerfProbeLogFn log, bool* out_retryable) {
    if (out_retryable) *out_retryable = false;
    uintptr_t base = 0;
    std::vector<PeSectionSpan> sections;
    if (!CollectMainExeSections(&base, &sections)) {
        return false;
    }

    struct KeySpec {
        const char* name;
        uintptr_t str_va;
        uintptr_t id_va;
    };
    KeySpec keys[6] = {
        {"PARTICLEFPS", 0, 0},
        {"PARTICLE_EMIT_PCT", 0, 0},
        {"ANIMATION_FPS", 0, 0},
        {"MAX_PARTICLES", 0, 0},
        {"DESTROY DEAD CORPSE", 0, 0},
        {"ALLOW HWSKINNING", 0, 0},
    };
    for (auto& k : keys) {
        k.str_va = FindExactUtf16StringInSections(sections, k.name);
        if (k.str_va == 0) {
            return false;
        }
    }

    // Pass 1: resolve each key's SettingID global variable via LEA + 2nd CALL + `89 05 <disp32>`.
    for (const PeSectionSpan& sp : sections) {
        if ((sp.chars & IMAGE_SCN_MEM_EXECUTE) == 0 || sp.size < 32 ||
            sp.size > 96ULL * 1024ULL * 1024ULL || !IsReadableRange(sp.va, sp.size)) {
            continue;
        }
        const auto* code = reinterpret_cast<const uint8_t*>(sp.va);
        const size_t limit = sp.size - 7;
        for (size_t i = 0; i <= limit; ++i) {
            if ((code[i] != 0x48 && code[i] != 0x4C) || code[i + 1] != 0x8D) continue;
            if ((code[i + 2] & 0xC7U) != 0x05U) continue;
            const uintptr_t instr_va = sp.va + i;
            const uintptr_t target_va = DecodeRel32Target(instr_va + 7, code + i + 3);

            for (auto& k : keys) {
                if (target_va != k.str_va || k.id_va != 0) continue;
                const size_t post = (std::min)(sp.size - i, static_cast<size_t>(72));
                int call_idx = 0;
                for (size_t m = 7; m + 11 <= post && m < 64; ++m) {
                    if (code[i + m] != 0xE8) continue;
                    ++call_idx;
                    if (call_idx == 2 && code[i + m + 5] == 0x89 && code[i + m + 6] == 0x05) {
                        k.id_va = DecodeRel32Target(instr_va + m + 11, code + i + m + 7);
                        break;
                    }
                }
            }
        }
    }

    uint32_t resolved_ids[6] = {};
    for (size_t idx = 0; idx < 6; ++idx) {
        if (keys[idx].id_va == 0 || !IsReadableRange(keys[idx].id_va, 4)) {
            return false;
        }
        uint32_t id_val = 0xFFFFFFFFU;
        std::memcpy(&id_val, reinterpret_cast<const void*>(keys[idx].id_va), sizeof(id_val));
        if (id_val >= 512U) {
            if (out_retryable) *out_retryable = true;
            return false;
        }
        resolved_ids[idx] = id_val;
    }

    // Pass 2: resolve CSettings accessors AND real runtime particle setters.
    FnGetSettings fn_get_settings = nullptr;
    FnGetFloat fn_get_float = nullptr;
    FnSetFloat fn_set_float = nullptr;
    FnGetInt fn_get_int = nullptr;
    FnSetInt fn_set_int = nullptr;

    FnSetGlobalFloat fn_set_emit_scale = nullptr;
    float* p_emit_scale = nullptr;
    FnSetGlobalFloat fn_set_pfps = nullptr;
    float* p_pfps = nullptr;
    uintptr_t set_maxp_va = 0;
    int32_t off_pmgr_maxp = -1;

    for (const PeSectionSpan& sp : sections) {
        if ((sp.chars & IMAGE_SCN_MEM_EXECUTE) == 0 || sp.size < 32 ||
            sp.size > 96ULL * 1024ULL * 1024ULL || !IsReadableRange(sp.va, sp.size)) {
            continue;
        }
        const auto* code = reinterpret_cast<const uint8_t*>(sp.va);
        const size_t limit = sp.size - 6;
        for (size_t i = 5; i <= limit; ++i) {
            if (code[i] != 0x8B || (code[i + 1] & 0xC7U) != 0x05U) continue;
            const uintptr_t instr_va = sp.va + i;
            const uintptr_t target_va = DecodeRel32Target(instr_va + 6, code + i + 2);

            // 1) DESTROY DEAD CORPSE reader: `E8 <GetSettings>; 8B 15 <id>; 48 8B C8; E8 <getInt>`
            if (target_va == keys[4].id_va && (!fn_get_settings || !fn_get_int) &&
                code[i - 5] == 0xE8 && i + 14 <= sp.size &&
                code[i + 6] == 0x48 && code[i + 7] == 0x8B && code[i + 8] == 0xC8 && code[i + 9] == 0xE8) {
                const uintptr_t gs_va = DecodeRel32Target(instr_va, code + i - 4);
                const uintptr_t gi_va = DecodeRel32Target(instr_va + 14, code + i + 10);
                if (gs_va >= sp.va && gs_va + 16 <= sp.va + sp.size &&
                    gi_va >= sp.va && gi_va + 32 <= sp.va + sp.size &&
                    LooksLikeGetSettingPrologue(reinterpret_cast<const uint8_t*>(gi_va), false)) {
                    fn_get_settings = reinterpret_cast<FnGetSettings>(gs_va);
                    fn_get_int = reinterpret_cast<FnGetInt>(gi_va);
                }
            }

            // 2) PARTICLEFPS / PARTICLE_EMIT_PCT -> getFloat / setFloat + global runtime setters
            if (target_va == keys[0].id_va || target_va == keys[1].id_va) {
                const size_t post = (std::min)(sp.size - i, static_cast<size_t>(96));
                for (size_t m = 6; m + 5 <= post; ++m) {
                    if (code[i + m] != 0xE8) continue;
                    const uintptr_t callee_va = DecodeRel32Target(instr_va + m + 5, code + i + m + 1);
                    if (callee_va >= sp.va && callee_va + 48 <= sp.va + sp.size) {
                        const auto* cp = reinterpret_cast<const uint8_t*>(callee_va);
                        if (!fn_get_float && LooksLikeGetSettingPrologue(cp, true)) {
                            fn_get_float = reinterpret_cast<FnGetFloat>(callee_va);
                        } else if (!fn_set_float && LooksLikeSetFloatPrologue(cp)) {
                            fn_set_float = reinterpret_cast<FnSetFloat>(callee_va);
                        }
                    }
                    if (target_va == keys[0].id_va && !fn_set_pfps && m + 10 <= post && code[i + m + 5] == 0xE8) {
                        const uintptr_t fps_va = DecodeRel32Target(instr_va + m + 10, code + i + m + 6);
                        if (fps_va >= sp.va && fps_va + 88 <= sp.va + sp.size &&
                            LooksLikeSetParticleFps(reinterpret_cast<const uint8_t*>(fps_va), fps_va, &p_pfps)) {
                            fn_set_pfps = reinterpret_cast<FnSetGlobalFloat>(fps_va);
                        }
                    }
                    break;
                }

                // PARTICLE_EMIT_PCT init site: `divss xmm0, xmm2 (F3 0F 5E C2); call SetGlobalParticleEmitScale`
                if (target_va == keys[1].id_va && !fn_set_emit_scale) {
                    const size_t scan_end = (std::min)(sp.size - i, static_cast<size_t>(112));
                    for (size_t m = 12; m + 9 <= scan_end; ++m) {
                        if (code[i + m] == 0xF3 && code[i + m + 1] == 0x0F &&
                            code[i + m + 2] == 0x5E && code[i + m + 3] == 0xC2 &&
                            code[i + m + 4] == 0xE8) {
                            const uintptr_t emit_va = DecodeRel32Target(instr_va + m + 9, code + i + m + 5);
                            if (emit_va >= sp.va && emit_va + 16 <= sp.va + sp.size &&
                                LooksLikeSetParticleEmitScale(
                                    reinterpret_cast<const uint8_t*>(emit_va), emit_va, &p_emit_scale)) {
                                fn_set_emit_scale = reinterpret_cast<FnSetGlobalFloat>(emit_va);
                            }
                            break;
                        }
                    }
                }
            }

            // 3) MAX_PARTICLES init site -> ParticleMgr::setMaxParticles
            if (target_va == keys[3].id_va && set_maxp_va == 0 && i + 28 <= sp.size &&
                code[i + 6] == 0x48 && code[i + 7] == 0x8B && code[i + 8] == 0x8E &&
                code[i + 13] == 0xE8 && code[i + 18] == 0x8B && code[i + 19] == 0xD0 &&
                code[i + 20] == 0x48 && code[i + 21] == 0x8B && code[i + 22] == 0xCB &&
                code[i + 23] == 0xE8) {
                const uintptr_t cand_va = DecodeRel32Target(instr_va + 28, code + i + 24);
                int32_t field_off = -1;
                if (cand_va >= sp.va && cand_va + 48 <= sp.va + sp.size &&
                    LooksLikeSetMaxParticles(reinterpret_cast<const uint8_t*>(cand_va), &field_off)) {
                    set_maxp_va = cand_va;
                    off_pmgr_maxp = field_off;
                }
            }

            // 4) ALLOW HWSKINNING / MAX_PARTICLES writers -> setInt
            if ((target_va == keys[5].id_va || target_va == keys[3].id_va) && !fn_set_int) {
                const size_t post = (std::min)(sp.size - i, static_cast<size_t>(36));
                for (size_t m = 6; m + 5 <= post; ++m) {
                    if (code[i + m] != 0xE8) continue;
                    const uintptr_t callee_va = DecodeRel32Target(instr_va + m + 5, code + i + m + 1);
                    if (callee_va >= sp.va && callee_va + 48 <= sp.va + sp.size &&
                        LooksLikeSetIntPrologue(reinterpret_cast<const uint8_t*>(callee_va))) {
                        fn_set_int = reinterpret_cast<FnSetInt>(callee_va);
                    }
                    break;
                }
            }
        }
    }

    if (!fn_get_settings || !fn_get_float || !fn_set_float || !fn_get_int || !fn_set_int) {
        if (log) {
            log("[RouteB][LiveSettings] Dynamic resolve incomplete: getSet=%p getF=%p setF=%p getI=%p setI=%p",
                reinterpret_cast<void*>(fn_get_settings),
                reinterpret_cast<void*>(fn_get_float),
                reinterpret_cast<void*>(fn_set_float),
                reinterpret_cast<void*>(fn_get_int),
                reinterpret_cast<void*>(fn_set_int));
        }
        return false;
    }

    float cur_pfps = 0.0f, cur_pemit = 0.0f;
    int32_t cur_maxp = 0, cur_corpse = 0;
    if (!ValidateLiveReadbackGuarded(
            fn_get_settings, fn_get_float, fn_get_int,
            resolved_ids[0], resolved_ids[1], resolved_ids[3], resolved_ids[4],
            &cur_pfps, &cur_pemit, &cur_maxp, &cur_corpse)) {
        if (out_retryable) *out_retryable = true;
        if (log) {
            log("[RouteB][LiveSettings] Read-back validation not ready yet; will retry on panel open.");
        }
        return false;
    }

    bool emit_live_ok = false;
    float cur_emit_scale = -1.0f;
    if (fn_set_emit_scale && p_emit_scale) {
        cur_emit_scale = *p_emit_scale;
        emit_live_ok = std::isfinite(cur_emit_scale) && cur_emit_scale >= 0.0f && cur_emit_scale <= 1.05f;
    }

    bool pfps_live_ok = false;
    float cur_glob_pfps = -1.0f;
    if (fn_set_pfps) {
        if (p_pfps) {
            cur_glob_pfps = *p_pfps;
            pfps_live_ok = std::isfinite(cur_glob_pfps) &&
                           (cur_glob_pfps == 0.0f || (cur_glob_pfps >= 1.0f && cur_glob_pfps <= 1000.0f));
        } else {
            pfps_live_ok = true;
        }
    }

    // Install lightweight 17-byte capture detour on ParticleMgr::setMaxParticles before
    // the engine runs ParticleInitBlock (shortly after dllStartPlugin), capturing ParticleMgr*.
    bool maxp_hook_ok = g_detour_set_max_particles.IsInstalled();
    if (!maxp_hook_ok && set_maxp_va != 0 && off_pmgr_maxp >= 0) {
        if (log) {
            g_capture_logger.store(log, std::memory_order_release);
        }
        void* orig_trampoline = nullptr;
        if (g_detour_set_max_particles.Install(
                reinterpret_cast<void*>(set_maxp_va),
                kSetMaxParticlesPrologue,
                sizeof(kSetMaxParticlesPrologue),
                reinterpret_cast<void*>(&HookSetMaxParticles),
                &orig_trampoline)) {
            g_orig_set_max_particles = reinterpret_cast<FnSetMaxParticles>(orig_trampoline);
            maxp_hook_ok = true;
        }
    }

    g_live.fn_get_settings = fn_get_settings;
    g_live.fn_get_float = fn_get_float;
    g_live.fn_set_float = fn_set_float;
    g_live.fn_get_int = fn_get_int;
    g_live.fn_set_int = fn_set_int;

    g_live.fn_set_particle_emit_scale = emit_live_ok ? fn_set_emit_scale : nullptr;
    g_live.p_global_emit_scale = emit_live_ok ? p_emit_scale : nullptr;
    g_live.fn_set_particle_fps = pfps_live_ok ? fn_set_pfps : nullptr;
    g_live.p_global_particle_fps = pfps_live_ok ? p_pfps : nullptr;
    g_live.off_pmgr_max_particles = maxp_hook_ok ? off_pmgr_maxp : -1;

    g_live.id_particle_fps = resolved_ids[0];
    g_live.id_particle_emit_pct = resolved_ids[1];
    g_live.id_anim_fps = resolved_ids[2];
    g_live.id_max_particles = resolved_ids[3];
    g_live.id_destroy_corpse = resolved_ids[4];

    g_live.status.has_particle_emit = emit_live_ok;
    g_live.status.has_particle_fps = pfps_live_ok;
    g_live.status.has_destroy_corpse = true;
    g_live.status.has_max_particles = false;
    RefreshCapturedParticleMgrStatusLocked();
    g_live.status.ready = emit_live_ok || g_live.status.has_max_particles ||
                          pfps_live_ok || g_live.status.has_destroy_corpse;

    if (log) {
        log("[RouteB][LiveSettings] Ready: emit=%d(scale=%.2f/cfg=%.0f%%) maxPHook=%d(captured=%d/cfg=%d) pFps=%d(glob=%.1f/cfg=%.1f) corpse=1(cfg=%d)",
            emit_live_ok ? 1 : 0, cur_emit_scale, cur_pemit,
            maxp_hook_ok ? 1 : 0, g_live.status.has_max_particles ? 1 : 0, cur_maxp,
            pfps_live_ok ? 1 : 0, cur_glob_pfps, cur_pfps,
            cur_corpse);
    }
    return g_live.status.ready;
}

bool ResolveGuardedWrapper(LivePerfProbeLogFn log, bool* out_retryable) {
    __try {
        return ResolveLiveCSettingsInternal(log, out_retryable);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (out_retryable) *out_retryable = false;
        if (log) {
            log("[RouteB][LiveSettings] Exception during dynamic resolve; disabled safely.");
        }
        return false;
    }
}

}  // namespace

void RunLivePerfReadOnlyProbeIfEnabled(void* /*ogre_base*/, LivePerfProbeLogFn logger) {
    const bool ok = EnsureLiveEngineSettingsReady(logger);
    if (!logger || !IsProbeEnvEnabled()) {
        return;
    }
    const LiveEngineSettingsStatus st = GetLiveEngineSettingsStatus();
    logger("[RouteB][LivePerfProbe] Live runtime ready=%d (emit=%d maxP=%d pFps=%d corpse=%d)",
           ok ? 1 : 0,
           st.has_particle_emit ? 1 : 0,
           st.has_max_particles ? 1 : 0,
           st.has_particle_fps ? 1 : 0,
           st.has_destroy_corpse ? 1 : 0);
}

bool EnsureLiveEngineSettingsReady(LivePerfProbeLogFn logger) {
    std::lock_guard<std::mutex> lock(g_live.mutex);
    if (logger) {
        g_capture_logger.store(logger, std::memory_order_release);
    }
    if (g_live.status.initialized) {
        RefreshCapturedParticleMgrStatusLocked();
        return g_live.status.ready;
    }
    bool retryable = false;
    const bool ok = ResolveGuardedWrapper(logger, &retryable);
    if (ok || !retryable || ++g_live.retry_count >= 4) {
        g_live.status.initialized = true;
    }
    return ok;
}

void ShutdownLiveEngineSettings() {
    std::lock_guard<std::mutex> lock(g_live.mutex);
    g_detour_set_max_particles.Remove();
    g_orig_set_max_particles = nullptr;
    g_captured_particle_mgr.store(nullptr, std::memory_order_release);
    g_capture_logger.store(nullptr, std::memory_order_release);
    g_capture_logged.store(false, std::memory_order_release);
    g_live.status.has_max_particles = false;
}

LiveEngineSettingsStatus GetLiveEngineSettingsStatus() {
    std::lock_guard<std::mutex> lock(g_live.mutex);
    RefreshCapturedParticleMgrStatusLocked();
    return g_live.status;
}

bool ReadLiveEnginePerfSettings(EnginePerfSettings* inout_settings) {
    if (!inout_settings) return false;
    EnsureLiveEngineSettingsReady(nullptr);

    LiveRuntimeSnapshot rt{};
    {
        std::lock_guard<std::mutex> lock(g_live.mutex);
        if (!g_live.status.ready) return false;
        rt = CaptureRuntimeSnapshotLocked();
    }

    float pemit = 0.0f, pfps = 0.0f;
    int32_t maxp = 0, corpse = 0;
    if (!ReadLiveOverlayGuarded(rt, &pemit, &maxp, &pfps, &corpse)) {
        return false;
    }

    EnginePerfSettings merged = *inout_settings;
    merged.particle_emit_pct = static_cast<int>(std::lround(pemit));
    merged.max_particles = static_cast<int>(maxp);
    merged.particle_fps = static_cast<int>(std::lround(pfps));
    merged.destroy_dead_corpse = (corpse != 0);
    *inout_settings = SanitizeEnginePerfSettings(merged);
    return true;
}

int ApplyLiveEnginePerfSettings(const EnginePerfSettings& settings, LivePerfProbeLogFn logger) {
    EnsureLiveEngineSettingsReady(logger);

    LiveRuntimeSnapshot rt{};
    {
        std::lock_guard<std::mutex> lock(g_live.mutex);
        if (!g_live.status.ready) return 0;
        rt = CaptureRuntimeSnapshotLocked();
    }

    const EnginePerfSettings clean = SanitizeEnginePerfSettings(settings);
    const LiveApplyTrace tr = ApplyLiveGuarded(rt, clean);
    if (logger) {
        logger("[RouteB][LiveSettings] Applied %d live keys: emit=%d%%(%.2f->%.2f) maxP=%d(pmgr=%d %d->%d) pFps=%d(%.1f->%.1f) corpse=%d",
               tr.applied,
               clean.particle_emit_pct, tr.emit_before, tr.emit_after,
               clean.max_particles, tr.pmgr_ok ? 1 : 0, tr.maxp_before, tr.maxp_after,
               clean.particle_fps, tr.pfps_before, tr.pfps_after,
               clean.destroy_dead_corpse ? 1 : 0);
    }
    return tr.applied;
}

void ResetLiveEngineSettingsForTest() {
    ShutdownLiveEngineSettings();
    std::lock_guard<std::mutex> lock(g_live.mutex);
    g_live.status = LiveEngineSettingsStatus{};
    g_live.retry_count = 0;
    g_live.fn_get_settings = nullptr;
    g_live.fn_get_float = nullptr;
    g_live.fn_set_float = nullptr;
    g_live.fn_get_int = nullptr;
    g_live.fn_set_int = nullptr;
    g_live.fn_set_particle_emit_scale = nullptr;
    g_live.p_global_emit_scale = nullptr;
    g_live.fn_set_particle_fps = nullptr;
    g_live.p_global_particle_fps = nullptr;
    g_live.off_pmgr_max_particles = -1;
    g_live.id_particle_fps = 0xFFFFFFFFU;
    g_live.id_particle_emit_pct = 0xFFFFFFFFU;
    g_live.id_anim_fps = 0xFFFFFFFFU;
    g_live.id_max_particles = 0xFFFFFFFFU;
    g_live.id_destroy_corpse = 0xFFFFFFFFU;
}

}  // namespace routeb
