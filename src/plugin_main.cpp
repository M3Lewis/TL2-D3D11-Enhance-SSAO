#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "cegui_explicit_shader.h"
#include "config_panel.h"
#include "dxbc_cache.h"
#include "engine_perf_settings.h"
#include "fixed_func_manual_uniforms.h"
#include "frame_profiler.h"
#include "game_time_weather.h"
#include "hlsl_cbuffer_fastpath.h"
#include "hook_utils.h"
#include "live_perf_probe.h"
#include "phase3_scene_pipeline.h"
#include "render_hook_manager.h"

namespace {

FILE* g_log = nullptr;
bool g_phase1_installed = false;
PVOID g_veh_handle = nullptr;
std::atomic<bool> g_crash_logged{false};
std::atomic<bool> g_stats_logged{false};
std::atomic<bool> g_cleaned_up{false};
std::atomic<int> g_cxx_throw_logged{0};

constexpr char kSymFindNamedConstDef[] =
    "?_findNamedConstantDefinition@GpuProgramParameters@Ogre@@QEBAPEBUGpuConstantDefinition@2@AEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@_N@Z";
constexpr std::uintptr_t kFindNamedConstSpan = 0x220;

// Exported Ogre::Root::~Root & MemoryDataStream symbols in OgreMain.dll (resolved via GetProcAddress).
constexpr char kSymRootDtor[]      = "??1Root@Ogre@@QEAA@XZ";
constexpr char kSymMemStreamRead[] = "?read@MemoryDataStream@Ogre@@UEAA_KPEAX_K@Z";
constexpr char kSymMemStreamSeek[] = "?seek@MemoryDataStream@Ogre@@UEAAX_K@Z";
constexpr char kSymMemStreamSkip[] = "?skip@MemoryDataStream@Ogre@@UEAAXJ@Z";

constexpr std::uint8_t kExpectedRootDtor[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20};
constexpr std::uint8_t kExpectedMemStreamRead[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xF9, 0x4C, 0x8B, 0xCA};
constexpr std::uint8_t kExpectedMemStreamSeek[16] = {
    0x48, 0x03, 0x51, 0x38, 0x48, 0x89, 0x51, 0x40, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC};
constexpr std::uint8_t kExpectedMemStreamSkip[16] = {
    0x48, 0x63, 0xC2, 0x48, 0x01, 0x41, 0x40, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC};

using RootDtorFn = void(__fastcall*)(void*);
routeb::Detour64 g_detour_root_dtor;
RootDtorFn g_orig_root_dtor = nullptr;

routeb::Detour64 g_detour_mem_read;
routeb::Detour64 g_detour_mem_seek;
routeb::Detour64 g_detour_mem_skip;
void* g_orig_mem_read = nullptr;
void* g_orig_mem_seek = nullptr;
void* g_orig_mem_skip = nullptr;
std::atomic<std::uint64_t> g_mem_stream_clamps{0};

std::size_t __fastcall HookMemoryStreamRead(void* self, void* buf, std::size_t count) {
    if (!self || !buf || count == 0) {
        return 0;
    }
    auto* bytes = static_cast<std::uint8_t*>(self);
    const auto data = *reinterpret_cast<const std::uintptr_t*>(bytes + 0x38);
    const auto pos = *reinterpret_cast<const std::uintptr_t*>(bytes + 0x40);
    const auto end = *reinterpret_cast<const std::uintptr_t*>(bytes + 0x48);
    if (pos < data || pos >= end) {
        if (pos < data || pos > end) {
            g_mem_stream_clamps.fetch_add(1, std::memory_order_relaxed);
        }
        return 0;
    }
    const std::size_t avail = static_cast<std::size_t>(end - pos);
    const std::size_t to_copy = (count < avail) ? count : avail;
    std::memcpy(buf, reinterpret_cast<const void*>(pos), to_copy);
    *reinterpret_cast<std::uintptr_t*>(bytes + 0x40) = pos + to_copy;
    return to_copy;
}

void __fastcall HookMemoryStreamSeek(void* self, std::size_t offset) {
    if (!self) {
        return;
    }
    auto* bytes = static_cast<std::uint8_t*>(self);
    const auto data = *reinterpret_cast<const std::uintptr_t*>(bytes + 0x38);
    const auto end = *reinterpret_cast<const std::uintptr_t*>(bytes + 0x48);
    const std::size_t max_off = (end >= data) ? static_cast<std::size_t>(end - data) : 0;
    std::size_t clamped = offset;
    if (clamped > max_off) {
        clamped = max_off;
        g_mem_stream_clamps.fetch_add(1, std::memory_order_relaxed);
    }
    *reinterpret_cast<std::uintptr_t*>(bytes + 0x40) = data + clamped;
}

void __fastcall HookMemoryStreamSkip(void* self, long count) {
    if (!self) {
        return;
    }
    auto* bytes = static_cast<std::uint8_t*>(self);
    const auto data = *reinterpret_cast<const std::uintptr_t*>(bytes + 0x38);
    const auto pos = *reinterpret_cast<const std::uintptr_t*>(bytes + 0x40);
    const auto end = *reinterpret_cast<const std::uintptr_t*>(bytes + 0x48);
    if (end < data) {
        *reinterpret_cast<std::uintptr_t*>(bytes + 0x40) = end;
        g_mem_stream_clamps.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const std::int64_t delta = static_cast<std::int64_t>(count);
    std::uintptr_t new_pos = pos;
    if (delta >= 0) {
        const auto forward = static_cast<std::uintptr_t>(delta);
        if (pos >= end || forward > end - pos) {
            new_pos = end;
            if (forward > 0 || pos > end) {
                g_mem_stream_clamps.fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            new_pos = pos + forward;
        }
    } else {
        const auto back = static_cast<std::uintptr_t>(-delta);
        if (pos <= data || back > pos - data) {
            new_pos = data;
            g_mem_stream_clamps.fetch_add(1, std::memory_order_relaxed);
        } else {
            new_pos = pos - back;
        }
    }
    *reinterpret_cast<std::uintptr_t*>(bytes + 0x40) = new_pos;
}

void LogLine(const char* fmt, ...) {
    if (!g_log) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    std::vfprintf(g_log, fmt, args);
    va_end(args);
    std::fputc('\n', g_log);
    std::fflush(g_log);
}

void LogAllStats() {
    if (!g_log) {
        return;
    }
    const auto dxbc = routeb::GetDxbcCacheStats();
    const auto fp = routeb::GetFastPathStats();
    LogLine(
        "[RouteB][Phase1][Stats] DXBC hits=%llu (ramHits=%llu) misses=%llu bypassed=%llu writeErr=%llu",
        static_cast<unsigned long long>(dxbc.hits),
        static_cast<unsigned long long>(dxbc.ram_hits),
        static_cast<unsigned long long>(dxbc.misses),
        static_cast<unsigned long long>(dxbc.bypassed),
        static_cast<unsigned long long>(dxbc.write_errors));
    LogLine(
        "[RouteB][Phase1][Stats] CB fastHits=%llu (shadowSkip=%llu) fallback=%llu (nullCb=%llu nullP=%llu uninit=%llu bounds=%llu mapFail=%llu) | FFParam hits=%llu misses=%llu skippedMissing=%llu p3Fwd=%llu",
        static_cast<unsigned long long>(fp.cb_fast_hits),
        static_cast<unsigned long long>(fp.cb_shadow_skips),
        static_cast<unsigned long long>(fp.cb_fallback_calls),
        static_cast<unsigned long long>(fp.cb_fb_null_cb),
        static_cast<unsigned long long>(fp.cb_fb_null_params),
        static_cast<unsigned long long>(fp.cb_fb_uninit),
        static_cast<unsigned long long>(fp.cb_fb_bounds),
        static_cast<unsigned long long>(fp.cb_fb_map_fail),
        static_cast<unsigned long long>(fp.ff_param_hits),
        static_cast<unsigned long long>(fp.ff_param_misses),
        static_cast<unsigned long long>(fp.ff_param_skipped_missing),
        static_cast<unsigned long long>(fp.p3_param_forwards));
    const auto ffman = routeb::GetFixedFuncManualStats();
    LogLine(
        "[RouteB][FFManual][Stats] hooked=%d normLookups=%llu uniqueShaders=%llu paramUpdates=%llu",
        ffman.hooked ? 1 : 0,
        static_cast<unsigned long long>(ffman.normalized_lookups),
        static_cast<unsigned long long>(ffman.unique_manual_shaders),
        static_cast<unsigned long long>(ffman.param_updates));
    const auto cegui = routeb::GetCeguiShaderStats();
    LogLine(
        "[RouteB][Phase2][Stats] CEGUI hooked=%d ready=%d calls=%llu explicitBinds=%llu skips=%llu",
        cegui.hooked ? 1 : 0,
        cegui.shaders_ready ? 1 : 0,
        static_cast<unsigned long long>(cegui.hook_calls),
        static_cast<unsigned long long>(cegui.explicit_binds),
        static_cast<unsigned long long>(cegui.fallback_skips));
    const auto p3 = routeb::GetPhase3Stats();
    LogLine(
        "[RouteB][Phase3][Stats] Scene hooked=%d samplerHook=%d samplerCalls=%llu samplerAF=%llu shared=%d setPass=%llu passCache=%llu/%llu diffOpaque=%llu diffAlpha=%llu skinned=%llu light=%llu rim2D=%llu rimCube=%llu rim3Cube=%llu vsInject=%llu vsVColFix=%llu ffSync=%llu p1SoftPatch=%llu p1SoftBind=%llu",
        p3.hooked ? 1 : 0,
        p3.sampler_hooked ? 1 : 0,
        static_cast<unsigned long long>(p3.sampler_hook_calls),
        static_cast<unsigned long long>(p3.sampler_af_upgrades),
        p3.shared_params_ready ? 1 : 0,
        static_cast<unsigned long long>(p3.setpass_calls),
        static_cast<unsigned long long>(p3.pass_cache_hits),
        static_cast<unsigned long long>(p3.pass_cache_misses),
        static_cast<unsigned long long>(p3.diffpass_opaque_binds),
        static_cast<unsigned long long>(p3.diffpass_alpha_binds),
        static_cast<unsigned long long>(p3.skinned_diff_binds),
        static_cast<unsigned long long>(p3.lightpass_binds),
        static_cast<unsigned long long>(p3.rimlit_2d_binds),
        static_cast<unsigned long long>(p3.rimlit_cube_binds),
        static_cast<unsigned long long>(p3.rimlit_3cube_binds),
        static_cast<unsigned long long>(p3.vs_texcoord_injections),
        static_cast<unsigned long long>(p3.vs_missing_vcol_fixes),
        static_cast<unsigned long long>(p3.ff_explicit_syncs),
        static_cast<unsigned long long>(p3.p1_soft_shader_patches),
        static_cast<unsigned long long>(p3.p1_soft_particle_binds));
    routeb::LogPhase3PassDiagnostics(LogLine);
    routeb::LogRouteCSurveySummary(LogLine);
    routeb::LogFrameProfilerSummary(LogLine);
    LogLine(
        "[RouteB][OgreFix] MemoryDataStream readHook=%d seekHook=%d skipHook=%d boundsClamps=%llu",
        g_detour_mem_read.IsInstalled() ? 1 : 0,
        g_detour_mem_seek.IsInstalled() ? 1 : 0,
        g_detour_mem_skip.IsInstalled() ? 1 : 0,
        static_cast<unsigned long long>(g_mem_stream_clamps.load(std::memory_order_relaxed)));
}

bool TryFormatModuleOffset(std::uintptr_t addr, char* buf, std::size_t buf_len) {
    if (!addr || !buf || buf_len == 0) {
        return false;
    }
    HMODULE mod = nullptr;
    if (!::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(addr),
            &mod) ||
        !mod) {
        return false;
    }
    wchar_t mod_path[MAX_PATH]{};
    const DWORD len = ::GetModuleFileNameW(mod, mod_path, MAX_PATH);
    if (len == 0) {
        return false;
    }
    const wchar_t* base_name = mod_path;
    for (const wchar_t* p = mod_path; *p != L'\0'; ++p) {
        if (*p == L'\\' || *p == L'/') {
            base_name = p + 1;
        }
    }
    const std::uintptr_t rva = addr - reinterpret_cast<std::uintptr_t>(mod);
    std::snprintf(buf, buf_len, "%ls+0x%llx", base_name, static_cast<unsigned long long>(rva));
    return true;
}

LONG CALLBACK OnVectoredException(EXCEPTION_POINTERS* info) {
    if (!info || !info->ExceptionRecord || !g_log) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if (code == 0xE06D7363UL) {
        if (const HMODULE ogre_mod = ::GetModuleHandleW(L"OgreMain.dll")) {
            const auto find_start = reinterpret_cast<std::uintptr_t>(
                ::GetProcAddress(ogre_mod, kSymFindNamedConstDef));
            if (find_start != 0) {
                void* frames[16]{};
                const USHORT nframes = ::RtlCaptureStackBackTrace(0, 16, frames, nullptr);
                bool from_find_named = false;
                for (USHORT i = 0; i < nframes; ++i) {
                    const auto addr = reinterpret_cast<std::uintptr_t>(frames[i]);
                    if (addr >= find_start && addr < find_start + kFindNamedConstSpan) {
                        from_find_named = true;
                        break;
                    }
                }
                if (from_find_named && g_cxx_throw_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
                const auto p3 = routeb::GetPhase3Stats();
                LogLine("[RouteB][CXX] _findNamedConstantDefinition threw 0xE06D7363 (frames=%u, setPass=%llu, skinned=%llu, diffA=%llu)",
                        static_cast<unsigned>(nframes),
                        static_cast<unsigned long long>(p3.setpass_calls),
                        static_cast<unsigned long long>(p3.skinned_diff_binds),
                        static_cast<unsigned long long>(p3.diffpass_alpha_binds));
                char loc_buf[160]{};
                for (USHORT i = 0; i < nframes; ++i) {
                    const auto addr = reinterpret_cast<std::uintptr_t>(frames[i]);
                    if (!TryFormatModuleOffset(addr, loc_buf, sizeof(loc_buf))) {
                        std::snprintf(loc_buf, sizeof(loc_buf), "0x%llx", static_cast<unsigned long long>(addr));
                    }
                    LogLine("[RouteB][CXX]   frame[%u] = %s", static_cast<unsigned>(i), loc_buf);
                }
                }
            }
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (code != EXCEPTION_ACCESS_VIOLATION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
        code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_STACK_OVERFLOW &&
        code != EXCEPTION_ARRAY_BOUNDS_EXCEEDED) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (g_crash_logged.exchange(true, std::memory_order_acq_rel)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const auto fault_addr = reinterpret_cast<std::uintptr_t>(info->ExceptionRecord->ExceptionAddress);
    char loc_buf[160]{};
    if (!TryFormatModuleOffset(fault_addr, loc_buf, sizeof(loc_buf))) {
        std::snprintf(loc_buf, sizeof(loc_buf), "0x%llx", static_cast<unsigned long long>(fault_addr));
    }
    LogLine("[RouteB][CRASH] Exception 0x%08lx at %s (0x%llx)",
            static_cast<unsigned long>(code),
            loc_buf,
            static_cast<unsigned long long>(fault_addr));
    if (code == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2) {
        LogLine("[RouteB][CRASH] AV AccessType=%llu TargetAddr=0x%llx",
                static_cast<unsigned long long>(info->ExceptionRecord->ExceptionInformation[0]),
                static_cast<unsigned long long>(info->ExceptionRecord->ExceptionInformation[1]));
    }

#ifdef _M_AMD64
    if (info->ContextRecord) {
        const CONTEXT* c = info->ContextRecord;
        LogLine("[RouteB][CRASH] RAX=0x%llx RCX=0x%llx RDX=0x%llx RBX=0x%llx",
                c->Rax, c->Rcx, c->Rdx, c->Rbx);
        LogLine("[RouteB][CRASH] RSP=0x%llx RBP=0x%llx RSI=0x%llx RDI=0x%llx R8=0x%llx R9=0x%llx",
                c->Rsp, c->Rbp, c->Rsi, c->Rdi, c->R8, c->R9);

        const auto* stack_slots = reinterpret_cast<const std::uintptr_t*>(c->Rsp);
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(stack_slots, &mbi, sizeof(mbi)) == sizeof(mbi) &&
            mbi.State == MEM_COMMIT &&
            (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE))) {
            const std::uintptr_t region_end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
            for (std::size_t i = 0; i < 64; ++i) {
                const std::uintptr_t slot_addr = reinterpret_cast<std::uintptr_t>(&stack_slots[i]);
                if (slot_addr + sizeof(std::uintptr_t) > region_end) {
                    break;
                }
                const std::uintptr_t val = stack_slots[i];
                if (TryFormatModuleOffset(val, loc_buf, sizeof(loc_buf))) {
                    LogLine("[RouteB][CRASH] [RSP+0x%03zx] = %s", i * sizeof(std::uintptr_t), loc_buf);
                }
            }
        }
    }
#endif
    LogAllStats();
    return EXCEPTION_CONTINUE_SEARCH;
}

void InstallCrashLogger() {
    if (!g_veh_handle) {
        g_crash_logged.store(false, std::memory_order_relaxed);
        g_veh_handle = ::AddVectoredExceptionHandler(1, &OnVectoredException);
    }
}

void RemoveCrashLogger() {
    if (g_veh_handle) {
        ::RemoveVectoredExceptionHandler(g_veh_handle);
        g_veh_handle = nullptr;
    }
}

void* ValidateModulePe(const wchar_t* module_name, bool* out_matched) {
    *out_matched = false;
    HMODULE mod = ::GetModuleHandleW(module_name);
    if (!mod) {
        LogLine("[RouteB] Module not loaded yet: %ls", module_name);
        return nullptr;
    }

    const auto base = reinterpret_cast<std::uintptr_t>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        LogLine("[RouteB] Invalid DOS header on %ls", module_name);
        return nullptr;
    }

    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        LogLine("[RouteB] Invalid NT header on %ls", module_name);
        return nullptr;
    }

    if (nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) {
        LogLine("[RouteB] %ls is not 64-bit AMD64 (Machine=0x%04x)", module_name, nt->FileHeader.Machine);
        return nullptr;
    }

    const std::uint32_t ts = nt->FileHeader.TimeDateStamp;
    const std::uint32_t img_size = nt->OptionalHeader.SizeOfImage;
    *out_matched = true;

    LogLine(
        "[RouteB] %ls base=0x%llx TimeDateStamp=0x%08x SizeOfImage=0x%x (x64 validated)",
        module_name,
        static_cast<unsigned long long>(base),
        ts,
        img_size);

    return reinterpret_cast<void*>(base);
}

void CleanupHooksAndResources() {
    if (g_cleaned_up.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!g_stats_logged.exchange(true, std::memory_order_acq_rel)) {
        LogAllStats();
    }
    routeb::SetPhase3PassObserver(nullptr);
    routeb::ShutdownLiveEngineSettings();
    routeb::RemoveRouteCAoPipeline();
    routeb::RemovePhase3ScenePipeline();
    routeb::RemoveCeguiExplicitShaderHook();
    routeb::RemovePhase1FastPaths();
    routeb::RemoveDxbcCacheHook();
    g_detour_mem_skip.Remove();
    g_detour_mem_seek.Remove();
    g_detour_mem_read.Remove();
    g_orig_mem_skip = nullptr;
    g_orig_mem_seek = nullptr;
    g_orig_mem_read = nullptr;
    g_phase1_installed = false;
}

bool InstallMemoryStreamGuards(void* ogre_base) {
    if (!ogre_base) {
        return false;
    }
    struct StreamGuardSpec {
        const char* symbol;
        const std::uint8_t* expected;
        std::size_t len;
        void* hook;
        routeb::Detour64* detour;
        void** orig_slot;
        const char* label;
    };
    const StreamGuardSpec specs[] = {
        {kSymMemStreamRead, kExpectedMemStreamRead, sizeof(kExpectedMemStreamRead),
         reinterpret_cast<void*>(&HookMemoryStreamRead), &g_detour_mem_read, &g_orig_mem_read, "read"},
        {kSymMemStreamSeek, kExpectedMemStreamSeek, sizeof(kExpectedMemStreamSeek),
         reinterpret_cast<void*>(&HookMemoryStreamSeek), &g_detour_mem_seek, &g_orig_mem_seek, "seek"},
        {kSymMemStreamSkip, kExpectedMemStreamSkip, sizeof(kExpectedMemStreamSkip),
         reinterpret_cast<void*>(&HookMemoryStreamSkip), &g_detour_mem_skip, &g_orig_mem_skip, "skip"},
    };
    bool all_ok = true;
    auto* ogre_mod = static_cast<HMODULE>(ogre_base);
    for (const auto& s : specs) {
        if (s.detour->IsInstalled()) {
            continue;
        }
        void* target = reinterpret_cast<void*>(::GetProcAddress(ogre_mod, s.symbol));
        if (!target || !s.detour->Install(target, s.expected, s.len, s.hook, s.orig_slot)) {
            LogLine("[RouteB][OgreFix] WARNING: Failed to detour MemoryDataStream::%s (addr=%p).",
                    s.label, target);
            all_ok = false;
        }
    }
    return all_ok;
}

void __fastcall HookRootDtor(void* root_self) {
    // Release all retained Ogre SharedPtr<HighLevelGpuProgram/GpuSharedParameters> before ~Root deletes ResourceManagers.
    CleanupHooksAndResources();
    if (g_orig_root_dtor) {
        g_orig_root_dtor(root_self);
    }
}

void InstallRootShutdownHook(void* ogre_base) {
    if (!ogre_base || g_detour_root_dtor.IsInstalled()) {
        return;
    }
    void* orig = nullptr;
    void* target = reinterpret_cast<void*>(::GetProcAddress(static_cast<HMODULE>(ogre_base), kSymRootDtor));
    if (target && g_detour_root_dtor.Install(
            target,
            kExpectedRootDtor,
            sizeof(kExpectedRootDtor),
            reinterpret_cast<void*>(&HookRootDtor),
            &orig)) {
        g_orig_root_dtor = reinterpret_cast<RootDtorFn>(orig);
    } else {
        LogLine("[RouteB] WARNING: Failed to detour Ogre::Root::~Root (addr=%p).", target);
    }
}

}  // namespace

extern "C" __declspec(dllexport) void dllStartPlugin() {
    g_crash_logged.store(false, std::memory_order_relaxed);
    g_stats_logged.store(false, std::memory_order_relaxed);
    g_cleaned_up.store(false, std::memory_order_relaxed);
    if (!g_log) {
        if (::GetFileAttributesA("TL2_RouteB_D3D11.log") != INVALID_FILE_ATTRIBUTES) {
            ::MoveFileExA("TL2_RouteB_D3D11.log", "TL2_RouteB_D3D11.prev.log", MOVEFILE_REPLACE_EXISTING);
        }
        ::fopen_s(&g_log, "TL2_RouteB_D3D11.log", "w");
    }
    InstallCrashLogger();
    LogLine("[RouteB][Phase1] dllStartPlugin() starting...");

    bool ok_d3d = false;
    bool ok_ogre = false;
    bool ok_gui = false;
    void* d3d_base = ValidateModulePe(L"RenderSystem_Direct3D11.dll", &ok_d3d);
    void* ogre_base = ValidateModulePe(L"OgreMain.dll", &ok_ogre);
    (void)ValidateModulePe(L"OgreGUIRenderer.dll", &ok_gui);

    if (ok_d3d && ok_ogre) {
        routeb::ResetFrameProfiler();
        g_mem_stream_clamps.store(0, std::memory_order_relaxed);
        InstallRootShutdownHook(ogre_base);
        const bool mem_guard_ok = InstallMemoryStreamGuards(ogre_base);
        const bool dxbc_ok = routeb::InstallDxbcCacheHook(d3d_base, &LogLine);
        const bool fp_ok = routeb::InstallPhase1FastPaths(d3d_base, ogre_base, &LogLine);
        const bool p2_ok = routeb::InstallCeguiExplicitShaderHook(d3d_base, ogre_base, &LogLine);
        const bool p3_ok = routeb::InstallPhase3ScenePipeline(d3d_base, ogre_base, &LogLine);
        const bool rc_ok = routeb::InstallRouteCAoPipeline(ogre_base, &LogLine);
        if (rc_ok) {
            routeb::SetPhase3PassObserver(&routeb::OnRouteCScenePassObserved);
        }
        routeb::RunLivePerfReadOnlyProbeIfEnabled(ogre_base, &LogLine);
        g_phase1_installed = dxbc_ok && fp_ok;
        LogLine("[RouteB][Phase1+2+3] Active status: dxbc_cache=%s fastpaths=%s cegui_shader=%s scene_p3=%s route_c=%s mem_guard=%s",
                dxbc_ok ? "ON" : "OFF",
                fp_ok ? "ON" : "OFF",
                p2_ok ? "ON" : "OFF",
                p3_ok ? "ON" : "OFF",
                rc_ok ? "ON" : "OFF",
                mem_guard_ok ? "ON" : "OFF");
    } else {
        LogLine("[RouteB][Phase1] PE mismatch or RenderSystem_Direct3D11 not loaded; Phase 1+2+3 disabled cleanly.");
    }
}

extern "C" __declspec(dllexport) void dllStopPlugin() {
    g_detour_root_dtor.Remove();
    g_orig_root_dtor = nullptr;
    CleanupHooksAndResources();
    if (routeb::ReapplyPendingEnginePerfSettingsIfNeeded()) {
        LogLine("[RouteB][EnginePerf] Re-applied pending local_settings.txt changes during shutdown.");
    }
    RemoveCrashLogger();

    LogLine("[RouteB][Phase1] dllStopPlugin() cleaned up.");
    if (g_log) {
        std::fclose(g_log);
        g_log = nullptr;
    }
}

extern "C" __declspec(dllexport) bool RouteB_VerifyRouteCShaders() {
    return routeb::VerifyPostShaders();
}

extern "C" __declspec(dllexport) bool RouteB_VerifyPostShaders() {
    return routeb::VerifyPostShaders();
}

extern "C" __declspec(dllexport) void RouteB_TriggerToastForTest() {
    routeb::TriggerRouteCToastForTest();
}

extern "C" __declspec(dllexport) int RouteB_RunConfigPanelSelfTest() {
    wchar_t temp_dir[MAX_PATH] = {};
    const DWORD n = ::GetTempPathW(MAX_PATH, temp_dir);
    if (n == 0 || n >= MAX_PATH) {
        return -1;
    }
    wchar_t ini_path[MAX_PATH] = {};
    swprintf_s(ini_path, L"%ls\\tl2_routeb_panel_selftest_%lu.ini", temp_dir, ::GetCurrentProcessId());
    ::DeleteFileW(ini_path);

    routeb::ResetConfigPanelStateForTest();
    if (!routeb::LoadVisualConfigAndPresets(ini_path)) {
        return 1;
    }

    // Mutate all toggles + filter + LUT, save into custom preset 10 (index 9).
    routeb::SetPhase3RuntimeEnhanceEnabled(true);
    routeb::SetF11VisualEnhanceEnabled(false);
    routeb::SetP0RimLitEnhanceEnabled(true);
    routeb::SetRouteCAoRuntimeEnabled(false);
    routeb::SetRouteCSscsRuntimeEnabled(false);
    routeb::SetP1SoftParticlesEnabled(true);
    routeb::SetP2AerialVignetteEnabled(false);
    routeb::SetP2SsrEnabled(false);
    routeb::SetPhase3IblWrapEnabled(true);
    routeb::SetP2FilterPreset(2);
    routeb::SetP2LutPreset(1);
    routeb::SetPhase3StrengthPct(-25);      // clamps to 0
    routeb::SetF11PointLightStrengthPct(135);
    routeb::SetP0RimLitStrengthPct(150);
    routeb::SetRouteCAoStrengthPct(85);
    routeb::SetRouteCSscsStrengthPct(120);
    routeb::SetP1SoftParticlesStrengthPct(160);
    routeb::SetP2AerialVignetteStrengthPct(75);
    routeb::SetP2SsrStrengthPct(250);       // clamps to 200
    routeb::SetP2FilterStrengthPct(115);
    routeb::SetP2LutStrengthPct(90);
    routeb::SetPhase3IblWrapStrengthPct(175);
    routeb::SetInkPreset(3);
    routeb::SetInkTintMode(2);
    routeb::SetInkSilhouettePct(135);       // clamps to 100
    routeb::SetInkWeightPct(260);           // clamps to 200
    routeb::SetPhase3CurvatureEnabled(true);
    routeb::SetPhase3CurvHighlightPct(235); // clamps to 200
    routeb::SetPhase3CurvCrevicePct(-15);   // clamps to 0
    routeb::SetWeatherRainEnabled(true);
    routeb::SetWeatherRainStrengthPct(145);
    if (routeb::GetUiLanguage() != routeb::DetectSystemDefaultUiLanguage()) {
        return 15;
    }
    routeb::SetUiLanguage(routeb::UiLanguage::EnUs);
    if (routeb::GetUiLanguage() != routeb::UiLanguage::EnUs) {
        return 16;
    }
    if (!routeb::SaveCustomPreset(9)) {
        return 2;
    }

    // Exercise Select All / Clear All helpers while keeping filter & LUT intact.
    if (!routeb::SetAllRenderTogglesEnabled(true)) {
        return 11;
    }
    const routeb::VisualConfig all_on = routeb::CaptureVisualConfigFromEngine();
    if (!all_on.phase3_enhance || !all_on.af_point_enhance || !all_on.p0_rimlit_enhance ||
        !all_on.ao_enabled || !all_on.p0_sscs_enabled || !all_on.p1_soft_particles ||
        !all_on.p2_aerial_vignette || !all_on.p2_ssr_enabled || !all_on.n5_ibl_wrap_enabled ||
        !all_on.curv_drybrush_enabled ||
        all_on.p2_filter_preset != 2 || all_on.p2_lut_preset != 1) {
        return 12;
    }
    if (!routeb::SetAllRenderTogglesEnabled(false)) {
        return 13;
    }
    const routeb::VisualConfig all_off = routeb::CaptureVisualConfigFromEngine();
    if (all_off.phase3_enhance || all_off.af_point_enhance || all_off.p0_rimlit_enhance ||
        all_off.ao_enabled || all_off.p0_sscs_enabled || all_off.p1_soft_particles ||
        all_off.p2_aerial_vignette || all_off.p2_ssr_enabled || all_off.n5_ibl_wrap_enabled ||
        all_off.curv_drybrush_enabled ||
        all_off.p2_filter_preset != 2 || all_off.p2_lut_preset != 1) {
        return 14;
    }

    // Switch to built-in "纯原版" (index 2).
    if (!routeb::ApplyBuiltinPreset(2)) {
        return 3;
    }
    const routeb::VisualConfig vanilla = routeb::CaptureVisualConfigFromEngine();
    if (vanilla.phase3_enhance || vanilla.af_point_enhance || vanilla.p0_rimlit_enhance ||
        vanilla.ao_enabled || vanilla.p0_sscs_enabled || vanilla.p1_soft_particles ||
        vanilla.p2_aerial_vignette || vanilla.p2_ssr_enabled || vanilla.n5_ibl_wrap_enabled ||
        vanilla.curv_drybrush_enabled ||
        vanilla.p2_filter_preset != 0 || vanilla.p2_lut_preset != 0 || vanilla.ink_preset != 0) {
        return 4;
    }

    // Apply saved preset 10 and verify exact state restored.
    if (!routeb::ApplyCustomPreset(9)) {
        return 5;
    }
    const routeb::VisualConfig applied = routeb::CaptureVisualConfigFromEngine();
    if (!applied.phase3_enhance || applied.af_point_enhance || !applied.p0_rimlit_enhance ||
        applied.ao_enabled || applied.p0_sscs_enabled || !applied.p1_soft_particles ||
        applied.p2_aerial_vignette || applied.p2_ssr_enabled || !applied.n5_ibl_wrap_enabled ||
        !applied.curv_drybrush_enabled ||
        applied.p2_filter_preset != 2 || applied.p2_lut_preset != 1 ||
        applied.phase3_strength != 0 || applied.af_point_strength != 135 ||
        applied.p0_rimlit_strength != 150 || applied.ao_strength != 85 ||
        applied.p0_sscs_strength != 120 || applied.p1_soft_strength != 160 ||
        applied.p2_aerial_strength != 75 || applied.p2_ssr_strength != 200 ||
        applied.p2_filter_strength != 115 || applied.p2_lut_strength != 90 ||
        applied.n5_ibl_wrap_strength != 175 ||
        applied.ink_preset != 3 || applied.ink_tint_mode != 2 ||
        applied.ink_silhouette_pct != 100 || applied.ink_weight_pct != 200 ||
        applied.curv_highlight_pct != 200 || applied.curv_crevice_pct != 0 ||
        !applied.weather_rain_enabled || applied.weather_rain_strength != 145) {
        return 6;
    }

    // Re-load from disk into a reset state and verify persistence of slot 10.
    routeb::ResetConfigPanelStateForTest();
    if (!routeb::LoadVisualConfigAndPresets(ini_path)) {
        return 7;
    }
    const routeb::VisualConfig reloaded = routeb::CaptureVisualConfigFromEngine();
    const routeb::PresetSlot slot9 = routeb::GetCustomPresetSlot(9);
    if (!(reloaded == applied) || !slot9.used || !(slot9.cfg == applied) ||
        routeb::GetUiLanguage() != routeb::UiLanguage::EnUs) {
        return 8;
    }

    // Verify clearing a single preset slot persists to disk without affecting other slots or active settings.
    if (!routeb::SaveCustomPreset(0)) {
        return 18;
    }
    if (!routeb::ClearCustomPreset(9) || routeb::ClearCustomPreset(9)) {
        return 19;
    }
    if (routeb::GetCustomPresetSlot(9).used || routeb::ApplyCustomPreset(9) ||
        !routeb::GetCustomPresetSlot(0).used || !(routeb::CaptureVisualConfigFromEngine() == applied)) {
        return 20;
    }
    routeb::ResetConfigPanelStateForTest();
    if (!routeb::LoadVisualConfigAndPresets(ini_path)) {
        return 21;
    }
    if (routeb::GetCustomPresetSlot(9).used || !routeb::GetCustomPresetSlot(0).used ||
        !(routeb::CaptureVisualConfigFromEngine() == applied)) {
        return 22;
    }
    if (routeb::ToggleUiLanguage() != routeb::UiLanguage::RuRu) {
        return 17;
    }
    if (!routeb::SaveVisualConfigAndPresets(ini_path)) {
        return 23;
    }
    routeb::ResetConfigPanelStateForTest();
    if (!routeb::LoadVisualConfigAndPresets(ini_path) ||
        routeb::GetUiLanguage() != routeb::UiLanguage::RuRu) {
        return 24;
    }
    if (routeb::ToggleUiLanguage() != routeb::UiLanguage::ZhCn ||
        routeb::ToggleUiLanguage() != routeb::UiLanguage::EnUs ||
        routeb::ToggleUiLanguage() != routeb::UiLanguage::RuRu) {
        return 25;
    }
    routeb::SetUiLanguage(routeb::UiLanguage::RuRu);
    if (routeb::GetUiLanguage() != routeb::UiLanguage::RuRu) {
        return 26;
    }

    routeb::ToggleConfigPanelOpen();
    if (!routeb::IsConfigPanelOpen()) {
        return 9;
    }
    routeb::SetConfigPanelOpen(false);
    if (routeb::IsConfigPanelOpen()) {
        return 10;
    }

    // --- EnginePerfSettings (Tab 3 local_settings.txt) isolated end-to-end tests ---
    {
        auto write_raw_file = [](const std::wstring& path, const void* data, size_t len) -> bool {
            HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                     CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) return false;
            DWORD written = 0;
            const BOOL ok = ::WriteFile(h, data, static_cast<DWORD>(len), &written, nullptr);
            ::CloseHandle(h);
            return ok != FALSE && written == len;
        };
        auto read_raw_file = [](const std::wstring& path, std::string* out) -> bool {
            HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) return false;
            LARGE_INTEGER sz{};
            if (!::GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > 1024 * 1024) {
                ::CloseHandle(h);
                return false;
            }
            out->resize(static_cast<size_t>(sz.QuadPart));
            DWORD got = 0;
            const BOOL ok = ::ReadFile(h, out->data(), static_cast<DWORD>(sz.QuadPart), &got, nullptr);
            ::CloseHandle(h);
            return ok != FALSE && got == static_cast<DWORD>(sz.QuadPart);
        };

        wchar_t perf_dir[MAX_PATH] = {};
        swprintf_s(perf_dir, L"%ls\\tl2_routeb_perf_test_%lu", temp_dir, ::GetCurrentProcessId());
        ::CreateDirectoryW(perf_dir, nullptr);
        const std::wstring save_root = std::wstring(perf_dir) + L"\\save";
        const std::wstring save_acct = save_root + L"\\76561198000000001";
        ::CreateDirectoryW(save_root.c_str(), nullptr);
        ::CreateDirectoryW(save_acct.c_str(), nullptr);

        const std::wstring local_txt = std::wstring(perf_dir) + L"\\local_settings.txt";
        const std::wstring root_settings_txt = std::wstring(perf_dir) + L"\\settings.txt";
        const std::wstring acct_settings_txt = save_acct + L"\\settings.txt";
        const std::wstring utf16_txt = std::wstring(perf_dir) + L"\\local_utf16.txt";

        auto cleanup_perf_temp = [&]() {
            routeb::ClearPendingEnginePerfExitGuard();
            ::DeleteFileW(local_txt.c_str());
            ::DeleteFileW(routeb::GetEngineSettingsBackupPath(local_txt).c_str());
            ::DeleteFileW(root_settings_txt.c_str());
            ::DeleteFileW(acct_settings_txt.c_str());
            ::DeleteFileW(utf16_txt.c_str());
            ::DeleteFileW(routeb::GetEngineSettingsBackupPath(utf16_txt).c_str());
            ::RemoveDirectoryW(save_acct.c_str());
            ::RemoveDirectoryW(save_root.c_str());
            ::RemoveDirectoryW(perf_dir);
        };

        // 1. Preset & sanitize invariance
        for (int p = 0; p < 3; ++p) {
            const routeb::EnginePerfSettings preset = routeb::MakeEnginePerfPreset(p);
            if (!(preset == routeb::SanitizeEnginePerfSettings(preset))) {
                cleanup_perf_temp();
                return 30 + p;
            }
        }

        // 2. UTF-8/ASCII load, patch, preserve unrelated keys + Keep MAX_FPS, sibling update, backup & restore
        const char kOrigLocal[] =
            "FULLSCREEN :1\r\n"
            "RES_WIDTH :1920\r\n"
            "ALLOW HWSKINNING :0\r\n"
            "SHADOWRESOLUTION :1024\r\n"
            "MAX_FPS :165\r\n"
            "MAX_RENDER_FPS :165\r\n"
            "PARTICLEFPS :100.000000\r\n"
            "MAX_PARTICLES :10000\r\n"
            "DESTROY DEAD CORPSE :0\r\n";
        const char kOrigSibling[] =
            "CONSOLE :1\r\n"
            "DESTROY DEAD CORPSE :0\r\n";
        if (!write_raw_file(local_txt, kOrigLocal, sizeof(kOrigLocal) - 1) ||
            !write_raw_file(acct_settings_txt, kOrigSibling, sizeof(kOrigSibling) - 1)) {
            cleanup_perf_temp();
            return 33;
        }

        routeb::EnginePerfSettings loaded{};
        const routeb::EnginePerfLoadResult load_res = routeb::LoadEnginePerfSettings(&loaded, local_txt.c_str());
        if (!load_res.file_found || !load_res.loaded_ok ||
            loaded.allow_hw_skinning || loaded.max_particles != 10000 ||
            loaded.particle_fps != 100 || loaded.destroy_dead_corpse || loaded.max_fps != 0) {
            cleanup_perf_temp();
            return 34;
        }

        // Save Max FPS preset (max_fps=0 Keep must preserve MAX_FPS :165 untouched!)
        const routeb::EnginePerfSettings max_fps_preset = routeb::MakeEnginePerfPreset(2);
        const routeb::EnginePerfSaveResult save_res =
            routeb::SaveEnginePerfSettings(max_fps_preset, local_txt.c_str(), false);
        if (!save_res.ok || !save_res.created_backup || save_res.updated_files != 2) {
            cleanup_perf_temp();
            return 35;
        }

        std::string patched_local;
        std::string patched_sibling;
        if (!read_raw_file(local_txt, &patched_local) || !read_raw_file(acct_settings_txt, &patched_sibling)) {
            cleanup_perf_temp();
            return 36;
        }
        if (patched_local.find("FULLSCREEN :1") == std::string::npos ||
            patched_local.find("RES_WIDTH :1920") == std::string::npos ||
            patched_local.find("MAX_FPS :165") == std::string::npos ||
            patched_local.find("MAX_RENDER_FPS :165") == std::string::npos ||
            patched_local.find("ALLOW HWSKINNING :1") == std::string::npos ||
            patched_local.find("SHADOWRESOLUTION :512") == std::string::npos ||
            patched_local.find("PARTICLEFPS :30.000000") == std::string::npos ||
            patched_local.find("ANIMATION_FPS :30.000000") == std::string::npos ||
            patched_local.find("MAX_PARTICLES :1500") == std::string::npos ||
            patched_local.find("PARTICLE_EMIT_PCT :35.000000") == std::string::npos ||
            patched_local.find("DESTROY DEAD CORPSE :1") == std::string::npos) {
            cleanup_perf_temp();
            return 37;
        }
        // Sibling settings.txt must update existing key DESTROY DEAD CORPSE without injecting absent keys.
        if (patched_sibling.find("CONSOLE :1") == std::string::npos ||
            patched_sibling.find("DESTROY DEAD CORPSE :1") == std::string::npos ||
            patched_sibling.find("PARTICLE_EMIT_PCT") != std::string::npos) {
            cleanup_perf_temp();
            return 38;
        }

        // 3. Simulate game exit overwriting local_settings.txt with stale values; exit guard must re-apply.
        const routeb::EnginePerfSettings balanced = routeb::MakeEnginePerfPreset(1);
        const routeb::EnginePerfSaveResult armed_save =
            routeb::SaveEnginePerfSettings(balanced, local_txt.c_str(), true);
        if (!armed_save.ok || armed_save.created_backup) {  // backup must NOT be overwritten on 2nd save
            cleanup_perf_temp();
            return 39;
        }
        if (!write_raw_file(local_txt, kOrigLocal, sizeof(kOrigLocal) - 1)) {
            cleanup_perf_temp();
            return 40;
        }
        if (!routeb::ReapplyPendingEnginePerfSettingsIfNeeded()) {
            cleanup_perf_temp();
            return 41;
        }
        routeb::EnginePerfSettings after_guard{};
        const routeb::EnginePerfLoadResult guard_load =
            routeb::LoadEnginePerfSettings(&after_guard, local_txt.c_str());
        if (!guard_load.loaded_ok || !(after_guard == balanced)) {
            cleanup_perf_temp();
            return 42;
        }

        // 4. Restore backup must recover original bytes exactly and disarm exit guard.
        if (!routeb::RestoreEnginePerfBackup(nullptr, local_txt.c_str())) {
            cleanup_perf_temp();
            return 43;
        }
        std::string restored_local;
        if (!read_raw_file(local_txt, &restored_local) ||
            restored_local != std::string(kOrigLocal, sizeof(kOrigLocal) - 1) ||
            routeb::ReapplyPendingEnginePerfSettingsIfNeeded()) {
            cleanup_perf_temp();
            return 44;
        }

        // 5. UTF-16LE BOM encoding round-trip preservation
        const std::wstring utf16_src =
            L"FULLSCREEN :1\r\nMAX_PARTICLES :10000\r\nPARTICLE_EMIT_PCT :100.000000\r\n";
        std::string utf16_bytes;
        utf16_bytes.push_back(static_cast<char>(0xFF));
        utf16_bytes.push_back(static_cast<char>(0xFE));
        for (wchar_t ch : utf16_src) {
            const uint16_t u = static_cast<uint16_t>(ch);
            utf16_bytes.push_back(static_cast<char>(u & 0xFF));
            utf16_bytes.push_back(static_cast<char>((u >> 8) & 0xFF));
        }
        if (!write_raw_file(utf16_txt, utf16_bytes.data(), utf16_bytes.size())) {
            cleanup_perf_temp();
            return 45;
        }
        routeb::EnginePerfSettings u16_cfg = routeb::MakeEnginePerfPreset(1);
        u16_cfg.max_fps = 120;
        const routeb::EnginePerfSaveResult u16_save =
            routeb::SaveEnginePerfSettings(u16_cfg, utf16_txt.c_str(), false);
        std::string u16_after_bytes;
        if (!u16_save.ok || !read_raw_file(utf16_txt, &u16_after_bytes) ||
            u16_after_bytes.size() < 4 ||
            static_cast<uint8_t>(u16_after_bytes[0]) != 0xFF ||
            static_cast<uint8_t>(u16_after_bytes[1]) != 0xFE) {
            cleanup_perf_temp();
            return 46;
        }
        routeb::EnginePerfSettings u16_reloaded{};
        const routeb::EnginePerfLoadResult u16_load =
            routeb::LoadEnginePerfSettings(&u16_reloaded, utf16_txt.c_str());
        if (!u16_load.loaded_ok || !(u16_reloaded == u16_cfg)) {
            cleanup_perf_temp();
            return 47;
        }

        // 6. Live CSettings resolver must safely report ready=false (no crash) in non-game test process.
        routeb::ResetLiveEngineSettingsForTest();
        if (routeb::EnsureLiveEngineSettingsReady(nullptr) ||
            routeb::ApplyLiveEnginePerfSettings(u16_cfg, nullptr) != 0) {
            cleanup_perf_temp();
            return 48;
        }

        cleanup_perf_temp();
    }

    routeb::ResetConfigPanelStateForTest();
    ::DeleteFileW(ini_path);
    return 0;
}

BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_DETACH) {
        RemoveCrashLogger();
        g_detour_root_dtor.Remove();
        g_orig_root_dtor = nullptr;
        CleanupHooksAndResources();
        if (g_log) {
            std::fclose(g_log);
            g_log = nullptr;
        }
    }
    return TRUE;
}
